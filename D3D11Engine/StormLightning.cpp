#include "pch.h"
#include "StormLightning.h"

namespace {
    constexpr float kFastFade = 0.055f, kSlowFade = 0.20f;  // seconds to fall to a third
    constexpr float kSlowShare = 0.35f;                     // afterglow's part of a stroke
    constexpr float kSameStrike = 0.45f;                    // Gothic's bolts and flash within this belong together...
    constexpr float kSameBolt = 0.82f;                      // ...unless a bolt is this far away from the light (cosine, 35 degrees)
    constexpr float kFlashWait = 0.05f;                     // the bolt may come a frame or two after the flash
    constexpr float kNearBolt = 30000.0f;                   // up to here a strike has its full power
    constexpr float kDegree = XM_PI / 180.0f;

    float Random( float lo, float hi ) { return lo + ( hi - lo ) * ( static_cast<float>( std::rand() ) / RAND_MAX ); }
}

void StormLightning::AddBolt( const void* bolt, const XMFLOAT3& toBolt ) { m_Bolts.emplace_back( bolt, toBolt ); }

void StormLightning::Aim( float azimuth, float skyElevation, float landElevation ) {
    auto direction = [azimuth]( float elevation ) {
        return XMFLOAT3( sinf( azimuth ) * cosf( elevation ), sinf( elevation ), cosf( azimuth ) * cosf( elevation ) );
    };
    m_SkyDirection = direction( skyElevation );
    m_LandDirection = direction( landElevation );
}

void StormLightning::Stroke( float power ) {
    if ( !MayStroke() ) return;
    m_PeakAge = { m_PeakAge[1], m_PeakAge[2], 0.0f };
    m_Fast = std::max( m_Fast, power * ( 1.0f - kSlowShare ) );
    m_Slow = std::max( m_Slow, power * kSlowShare );
}

void StormLightning::Strike( const XMFLOAT3* toBolt ) {
    float power = Random( 0.85f, 1.0f );
    // Without a bolt to look at, the light keeps its place while an earlier strike still shows
    if ( toBolt || GetDirectLight() <= 0.0f ) {
        float azimuth = Random( -XM_PI, XM_PI ), elevation = 20.0f * kDegree;
        if ( toBolt ) {
            const float flat = std::sqrt( toBolt->x * toBolt->x + toBolt->z * toBolt->z );
            azimuth = atan2f( toBolt->x, toBolt->z );
            elevation = atan2f( toBolt->y, std::max( flat, 1.0f ) );
            power *= std::clamp( kNearBolt / std::max( flat, 1.0f ), 0.6f, 1.0f );
        }
        Aim( azimuth, std::clamp( elevation, 8.0f * kDegree, 70.0f * kDegree ), std::clamp( elevation, 28.0f * kDegree, 60.0f * kDegree ) );
    }
    m_LightsLand = true;
    m_SinceStrike = 0.0f;
    m_FlashWait = 0.0f;
    m_NextGlow = Random( 2.0f, 7.0f );
    Stroke( power );
    // Only one, so that the next bolt still finds a free peak (MayStroke)
    m_Return = { Random( 0.10f, 0.17f ), power * Random( 0.5f, 0.8f ) };
}

void StormLightning::DistantGlow() {
    m_NextGlow = Random( 2.5f, 8.0f );
    if ( GetSkyLight() > 0.02f ) return;
    m_LightsLand = false;
    Aim( Random( -XM_PI, XM_PI ), Random( 8.0f, 20.0f ) * kDegree, 28.0f * kDegree );
    const float power = Random( 0.18f, 0.35f );
    Stroke( power );
    m_Return = { Random( 0.10f, 0.30f ), power * Random( 0.6f, 1.0f ) };
}

void StormLightning::Update( float dt, bool storm, bool flash ) {
    // The nearest of the new bolts
    const XMFLOAT3* newBolt = nullptr;
    auto distanceSq = []( const XMFLOAT3& v ) { return v.x * v.x + v.y * v.y + v.z * v.z; };
    for ( const auto& [bolt, toBolt] : m_Bolts )
        if ( std::ranges::find( m_LastBolts, bolt ) == m_LastBolts.end()
            && ( !newBolt || distanceSq( toBolt ) < distanceSq( *newBolt ) ) ) newBolt = &toBolt;

    if ( dt > 0.0f ) {
        dt = std::min( dt, 0.1f );
        m_Fast *= std::exp( -dt / kFastFade );
        m_Slow *= std::exp( -dt / kSlowFade );
        if ( m_Fast + m_Slow < 0.002f ) m_Fast = m_Slow = 0.0f;
        for ( float& age : m_PeakAge ) age += dt;
        m_SinceStrike += dt;

        if ( !storm ) {
            m_Return = {};
            m_FlashWait = 0.0f;
        } else {
            if ( m_Return.Delay > 0.0f && ( m_Return.Delay -= dt ) <= 0.0f ) {
                m_Return.Delay = 0.0f;
                Stroke( m_Return.Power );
            }
            const bool fresh = m_SinceStrike > kSameStrike;
            const bool elsewhere = newBolt && newBolt->x * m_SkyDirection.x + newBolt->y * m_SkyDirection.y
                + newBolt->z * m_SkyDirection.z < kSameBolt * std::sqrt( distanceSq( *newBolt ) );
            if ( newBolt && MayStroke() && ( fresh || elsewhere ) ) {
                Strike( newBolt );
            } else if ( fresh && m_FlashWait > 0.0f ) {
                if ( ( m_FlashWait -= dt ) <= 0.0f ) Strike( nullptr );
            } else if ( fresh && flash && !m_LastFlash ) {
                m_FlashWait = kFlashWait;
            }
            if ( ( m_NextGlow -= dt ) <= 0.0f ) DistantGlow();
        }
        m_LastFlash = flash;
    }

    m_LastBolts.clear();
    for ( const auto& bolt : m_Bolts ) m_LastBolts.push_back( bolt.first );
    m_Bolts.clear();
}
