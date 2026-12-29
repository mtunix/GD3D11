#include "pch.h"
#include "WindAnimation.h"
#include "ConstantBufferStructs.h"
#include "GothicAPI.h"
#include "Engine.h"
#include "GSky.h"
#include "zCSkyController_Outdoor.h"
#include "Shaders/include/WindGust.h"

// Read by GothicAPI::ProcessVobAnimation when it fills each vob instance's per-instance windStrenth
// (GothicAPI.cpp). Was previously a D3D11GraphicsEngine.cpp global; moved here so D3D12 shares it too.
float vobAnimation_WindStrength = 1.0f;

namespace {
    /** What the weather does to the wind. Strength is the average sway (1 = calm day), Gusts how uneven it is, Speed how
        fast the gusts travel (units/s), Storm how hard they grip the trees (from 1 on fully). */
    struct WindWeather {
        float Strength = 0.95f, Gusts = 0.4f, Speed = 1000.0f, Storm = 0.0f;
        void Toward( const WindWeather& to, float t ) {
            Strength = std::lerp( Strength, to.Strength, t );
            Gusts = std::lerp( Gusts, to.Gusts, t );
            Speed = std::lerp( Speed, to.Speed, t );
            Storm = std::lerp( Storm, to.Storm, t );
        }
    };
    constexpr WindWeather kOvercastWind = { 1.25f, 0.8f, 1150.0f };
    constexpr WindWeather kRainFrontWind = { 2.1f, 1.1f, 1500.0f };   // the last minutes before the rain
    constexpr WindWeather kRainWind = { 2.6f, 1.0f, 1500.0f };
    constexpr WindWeather kStormWind = { 3.1f, 1.15f, 1900.0f, 2.0f };
    constexpr WindWeather kSnowWind = { 1.6f, 0.7f, 1000.0f };
    constexpr float kRainFrontDays = 0.016f;   // about 1.5 real minutes
    constexpr float kWeatherSmoothSec = 5.0f;
    constexpr float kMaxRainSlant = 0.35f;     // tangent the gusts add to the falling rain

    WindWeather g_Weather;
    GustPower g_Frame = { 1.0f, 0.0f, 0.0f };
    float g_OffsetX = 0.0f, g_OffsetZ = 0.0f;
    float g_BreathClock = 0.0f;
    XMFLOAT2 g_RainSlant = { 0.0f, 0.0f };

    float Ramp( float x ) { return std::clamp( x, 0.0f, 1.0f ); }

    /** The weather's wind right now, unsmoothed. */
    WindWeather TargetWeather() {
        WindWeather w;
        // A calm day is mostly still, with a soft breath now and then
        const float breath = GustNoise( g_BreathClock, 0.5f, 63 );
        const float b = Ramp( ( breath - 0.45f ) / 0.35f );
        w.Strength += 0.25f * b;
        w.Gusts += 0.4f * b;
        zCSkyController_Outdoor* sky = Engine::GAPI->IsIndoorWorld() ? nullptr : Engine::GAPI->GetSceneSkyController();
        if ( !sky ) return w;

        w.Toward( kOvercastWind, Ramp( Engine::GAPI->GetSky()->GetOvercast() ) );
        const float wet = Ramp( Engine::GAPI->GetRainFXWeight() );
        const bool snow = sky->GetWeatherType() == zTWEATHER_SNOW;
        if ( Engine::GAPI->GetRendererState().RendererSettings.EnableRain && !snow ) {
            // Holds on until the rain itself, which starts as a drizzle, has taken over
            const float master = sky->GetMasterTime(), start = sky->GetTimeStartRain();
            if ( master < sky->GetTimeStopRain() ) w.Toward( kRainFrontWind, Ramp( ( master - start ) / kRainFrontDays + 1.0f ) );
        }
        w.Toward( snow ? kSnowWind : sky->GetRenderLighting() ? kStormWind : kRainWind, wet );
        return w;
    }

    /** Advances the gust field and packs it for WindGust.h's readers (Shaders/D3D12/include/VobWind.hlsl). */
    void UpdateGusts( VS_ExConstantBuffer_Wind& windBuff, float dt, float evenStrength ) {
        const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
        g_BreathClock = std::fmod( g_BreathClock + dt / 15.0f, 64.0f );
        g_Weather.Toward( TargetWeather(), 1.0f - std::exp( -dt / kWeatherSmoothSec ) );

        const float amount = std::clamp( settings.WindGusts, 0.0f, 2.0f );
        g_Frame.Strength = std::lerp( evenStrength, g_Weather.Strength, std::min( amount, 1.0f ) ) * settings.GlobalWindStrength;
        g_Frame.Amount = Engine::GAPI->IsIndoorWorld() ? 0.0f : g_Weather.Gusts * amount;
        g_Frame.Storm = Ramp( g_Weather.Storm );

        // The offset is summed up, not dir * time: the wind turns, and a turning product would sweep the whole field around
        XMFLOAT2 dir = { windBuff.windDir.x, windBuff.windDir.z };
        const float len = std::max( std::sqrt( dir.x * dir.x + dir.y * dir.y ), 1e-4f );
        dir = { dir.x / len, dir.y / len };
        auto wrap = []( float v ) { v = std::fmod( v, kGustPeriod ); return v < 0.0f ? v + kGustPeriod : v; };
        g_OffsetX = wrap( g_OffsetX + dir.x * g_Weather.Speed * dt );
        g_OffsetZ = wrap( g_OffsetZ + dir.y * g_Weather.Speed * dt );
        auto pack16 = []( float v ) { return static_cast<uint32_t>( v * ( 65536.0f / kGustPeriod ) + 0.5f ) & 0xFFFFu; };
        windBuff.gustOffset = pack16( g_OffsetX ) | ( pack16( g_OffsetZ ) << 16 );
        windBuff.gustPower = PackGustPower( g_Frame );

        const XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
        const float push = 0.11f * g_Frame.Strength * g_Frame.Amount * GustField( cam.x, cam.z, g_OffsetX, g_OffsetZ );
        const float slant = std::min( push, kMaxRainSlant ), ease = 1.0f - std::exp( -dt / 0.6f );
        g_RainSlant.x += ( dir.x * slant - g_RainSlant.x ) * ease;
        g_RainSlant.y += ( dir.y * slant - g_RainSlant.y ) * ease;
    }
}

float WindSwayReach( float windStrenth, float height ) { return GustReach( windStrenth, g_Frame, height ); }

XMFLOAT2 GetGustRainSlant() { return g_RainSlant; }

/** Updates wind direction and set time for shader. Moved out of D3D11GraphicsEngine so D3D12 can drive the
 *  same global wind state for its instanced-VOB wind-sway shader (Vob.hlsl). Behavior is unchanged from the
 *  original D3D11GraphicsEngine::ApplyWindProps body. */
void UpdateWindAnimation( VS_ExConstantBuffer_Wind& windBuff ) {
    // Changing wind direction settings
    constexpr float CHANGE_INTERVAL_MIN = 10.0f; // seconds min
    constexpr float CHANGE_INTERVAL_MAX = 35.0f; // seconds max
    constexpr float BLEND_TIME_SEC = 5.0f; // (4 seconds to change direction)

    static XMVECTOR currentDir = XMVectorSet( 0.3f, 0.15f, 0.5f, 0.0f ); // base and current direction

    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    static XMVECTOR targetDir = currentDir;
    static float timeToNext = CHANGE_INTERVAL_MIN;

    float dt = Engine::GAPI->GetFrameTimeSec();
    timeToNext -= dt;

    // This code randomly creates wind direction in time
    if ( timeToNext <= 0.0f ) {
        XMVECTOR baseDir = XMVector3Normalize( currentDir );
        float baseYaw = atan2f( XMVectorGetZ( baseDir ), XMVectorGetX( baseDir ) );
        float basePitch = asinf( XMVectorGetY( baseDir ) );

        float azimuthOffset = -XM_PIDIV2 + (static_cast<float>(std::rand()) / RAND_MAX) * XM_PI; //random angle -pi/2 to pi/2
        // Bad weather comes from one direction
        if ( Engine::IsModernBackend() ) azimuthOffset *= 1.0f - 0.7f * Ramp( g_Weather.Strength - 1.25f ) * std::min( settings.WindGusts, 1.0f );
        float newYaw = baseYaw + azimuthOffset;

        XMVECTOR horiz = XMVectorSet( cosf( newYaw ), 0.0f, sinf( newYaw ), 0.0f );
        horiz = XMVector3Normalize( horiz );

        float sinPitch = sinf( basePitch );
        XMVECTOR newDir = XMVectorSet( XMVectorGetX( horiz ), sinPitch, XMVectorGetZ( horiz ), 0.0f );
        targetDir = XMVector3Normalize( newDir );
        timeToNext = CHANGE_INTERVAL_MIN + (static_cast<float>(std::rand()) / RAND_MAX) * (CHANGE_INTERVAL_MAX - CHANGE_INTERVAL_MIN);
    }

    float lerpT = dt / BLEND_TIME_SEC;

    // Smoothly turns wind's direction when it is changing
    currentDir = XMVector3Normalize( XMVectorLerp( currentDir, targetDir, lerpT ) );

    // Sets wind dir to const buffer
    XMStoreFloat3( reinterpret_cast<XMFLOAT3*>(&windBuff.windDir), currentDir );

    static float WindGlobalTime = 0.0f;

    // get rain weight
    float rainWeight = Engine::GAPI->GetRainFXWeight();

    // limit in 0..1 range
    rainWeight = std::max<float>( 0.0f, std::min<float>( 1.0f, rainWeight ) );

    // max multiplayers when rain is 1.0 (max)
    constexpr float rainMaxStrengthMultiplier = 2.75f;
    constexpr float rainMaxSpeedMultiplier = 2.15f;

    const float evenStrength = 1.0f + rainWeight * (rainMaxStrengthMultiplier - 1.0f);
    vobAnimation_WindStrength = evenStrength * settings.GlobalWindStrength;

    windBuff.prevGlobalTime = WindGlobalTime;
    WindGlobalTime += dt * (1.5f * (1.0f + rainWeight * (rainMaxSpeedMultiplier - 1.0f)));
    windBuff.globalTime = WindGlobalTime;

    if ( Engine::IsModernBackend() ) UpdateGusts( windBuff, dt, evenStrength );
}
