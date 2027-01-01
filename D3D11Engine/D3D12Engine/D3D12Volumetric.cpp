// Volumetric light: the froxel grid's resources, constants and passes; see D3D12Volumetric.h and Volumetric.hlsl.
#include "../pch.h"
#include "D3D12Volumetric.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12PipelineState.h"
#include "D3D12RenderGraph.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GSky.h"
#include "../WorldObjects.h"
#include "../zCVobLight.h"
#include "../ConstantBufferStructs.h"

#include "D3D12EngineCommon.h"

// ---- The look. World units are cm, light is linear before exposure. ----
namespace {
    // What is left of the older effects while the shafts show the same light (the probes' fog glow: HeightFog.hlsl FogTerms)
    constexpr float kGodRayShare = 0.6f, kGlazeShare = 0.7f;

    // Grid
    constexpr float kFar = 16000.0f, kFarLow = 12000.0f;   // view depth the grid ends at
    constexpr float kCascadeShare = 0.9f;                  // ... and never more than this share of the shadow range
    constexpr float kDepthOctaves = 5.0f;                  // slice thickness grows 2^5-fold from the camera to the end
    constexpr UINT kMaxColumns = 80000;                    // more: 16 px froxels
    constexpr UINT kSliceCounts[] = { 0, 48, 64, 96, 128 };   // by E_VolumetricLight

    // Sun and moon: in-scattered light per unit of light intensity for fully lit air
    constexpr float kSunGainLow = 0.045f, kSunGainNoon = 0.008f;
    constexpr float kSunLowHeight = 0.15f, kSunNoonHeight = 0.7f;   // sine of the sun's height
    constexpr float kMoonGain = 0.14f;
    // Share taken from air that is lit all the way: that is haze the fog already shows, not a beam
    constexpr float kOpenCutLow = 0.5f, kOpenCutNoon = 0.65f, kOpenCutMoon = 0.75f;
    constexpr float kMoonPresent = 0.07f;       // moon intensity from which its shafts fully replace the older effects
    constexpr float kRainDim = 0.5f;            // share of the shafts that full rain takes
    constexpr float kPhaseForward = 0.4f;       // forward lobe ...
    constexpr float kPhaseSide = 0.4f;          // ... and the share that scatters evenly
    constexpr float kSunLength = 4500.0f;       // lit air counts with exp( -distance / length )
    constexpr float kSunCompress = 4.0f;        // how early the sum levels off: higher = beams show more, open air less
    constexpr float kSunCurve = 1.2f;
    constexpr float kHistoryBlend = 0.1f;       // share of the new frame
    constexpr UINT kDarkFrames = 60;            // an enclosed view has faded to black by then

    // Lamps
    constexpr float kLightScatter = 1.0f / 550.0f;   // share of a lamp's light the air scatters per cm
    constexpr float kLightTail = 0.12f;              // share of the wide faint halo around the core
    constexpr float kGlowSoften = 0.4f;              // how far the glow's colour is pulled from red to orange
    constexpr float kLightCeiling = 0.8f;            // brightest a single lamp's glow can get
    constexpr float kCoreScale = 0.12f, kCoreMax = 60.0f;   // bright core as a share of the range, and its limit
    constexpr float kUnshadowedRange = 0.35f;        // glow range of a lamp without a shadow cube
    constexpr float kPresenceEaseSeconds = 0.25f;    // time constant of UpdateLampPresence

    // Air: 1 = the base haze
    constexpr float kNoiseLow = 0.7f, kNoiseHigh = 1.3f;
    constexpr float kNoiseSize = 4500.0f;            // world units per repeat of the 64^3 noise
    constexpr float kNoiseFade = 8000.0f;            // distance where the haze is even again
    constexpr float kMistGain = 1.5f;                // extra density in the middle of a fog zone
    constexpr float kMistMean = 0.45f;               // mean of the mist's clumps, for what it swallows
    constexpr float kDensityMax = 2.5f;

    // History is dropped past these
    constexpr float kCutDistance = 500.0f, kCutTurn = 0.9f, kSunSnap = 0.9995f;

    constexpr UINT kThreads = 8;                     // [numthreads( 8, 8, 1 )]
    constexpr UINT kSlabSlices = 16;                 // SLAB_SLICES
    constexpr UINT kFrameDataOffset = 1024;          // VolumetricFrameCB behind VolumetricPassCB
    constexpr UINT kCbSize = 4096;                   // also stands in for an absent FogZoneCB

    constexpr D3D12_RESOURCE_STATES kGridRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // Mirror of Volumetric.hlsl's cbuffer
    struct VolumetricPassCB {
        XMFLOAT4X4 InvView;
        XMFLOAT4X4 PrevViewProj;
        UINT Grid[3];             UINT FroxelPx;
        XMFLOAT2 Resolution;      XMFLOAT2 TanHalfFov;
        XMFLOAT3 CameraPos;       float SliceScale;
        XMFLOAT3 Jitter;          float SliceCount;
        float HistoryBlend;       UINT HiZIndex;      UINT HiZMip;          UINT NoiseIndex;
        UINT SunHistoryIndex;     UINT SunOutIndex;   UINT LocalOutIndex;   UINT VolumeOutIndex;
        UINT SunIndex;            UINT LocalIndex;    UINT ShadowMapIndex;  UINT ZoneCount;
        UINT StaticCubes;         UINT DynCubes;      UINT LightGridStride; UINT NumTilesX;
        float ClusterNearZ;       float ClusterScale; UINT GlowOccupancy;   float PixelSize;
        XMFLOAT4 Fog;
        float FogWeightScale;     float LightScatter; float LightCeiling;   float CoreScale;
        float CoreMax;            float UnshadowedRange; float MistGain;    float DensityMax;
        XMFLOAT3 NoiseOffset;     float NoiseScale;
        float NoiseLow;           float NoiseHigh;    float NoiseFade;      float SunFalloff;
        float SunCompress;        float MistMean;     float LightTail;  float GlowSoften;
        UINT GlowMask[32];
    };
    static_assert( sizeof( VolumetricPassCB ) == 496 && sizeof( VolumetricPassCB ) <= kFrameDataOffset, "VolumetricPassCB must match Volumetric.hlsl" );

    // Mirror of VolumetricFrameData (include/VolumetricLight.hlsl)
    struct VolumetricFrameCB {
        XMFLOAT2 InvViewport;     XMFLOAT2 JitterUv;
        XMFLOAT2 TanHalfFov;      XMFLOAT2 GridUvScale;
        XMFLOAT3 GridInvSize;     float SliceScale;
        XMFLOAT3 SunDirVS;        float SliceCount;
        XMFLOAT3 SunLight;        UINT VolumeIndex;
        float PhaseForward;       float PhaseSide;    float SunCurve;       float GridSlices;
        float SunOpenCut;         float Pad[3];
    };
    static_assert( sizeof( VolumetricFrameCB ) == 112, "VolumetricFrameCB must match include/VolumetricLight.hlsl" );
    static_assert( sizeof( FogZoneConstantBuffer ) <= kCbSize, "the stand-in for FogZoneCB is too small" );

    float SrgbToLinear( float c ) {
        c = std::clamp( c, 0.0f, 1.0f );
        return c <= 0.04045f ? c / 12.92f : std::pow( ( c + 0.055f ) / 1.055f, 2.4f );
    }

    float Smooth( float lo, float hi, float x ) {
        const float t = std::clamp( ( x - lo ) / ( hi - lo ), 0.0f, 1.0f );
        return t * t * ( 3.0f - 2.0f * t );
    }

    float Distance( const XMFLOAT3& a, const XMFLOAT3& b ) {
        return XMVectorGetX( XMVector3Length( XMVectorSubtract( XMLoadFloat3( &a ), XMLoadFloat3( &b ) ) ) );
    }

    const GothicRendererSettings& Settings() { return Engine::GAPI->GetRendererState().RendererSettings; }
}


bool D3D12Volumetric::Wanted() const {
    if ( Settings().VolumetricLevel() == GothicRendererSettings::VOLUMETRIC_LIGHT_OFF ) return false;
    const auto& p = m_E->m_Pipelines.Volumetric;
    return p.SunPSO && p.LocalPSO && p.IntegratePSO && p.CompositePSO;
}


bool D3D12Volumetric::WantsSun() const {
    const GothicRendererSettings& rs = Settings();
    return Wanted() && rs.EnableShadows && rs.VolumetricSunStrength > 0.0f
        && !Engine::GAPI->IsIndoorWorld() && !Engine::GAPI->IsUnderWater();
}


void D3D12Volumetric::SetLights( const GPULight* lights, UINT count ) {
    memset( m_GlowMask, 0, sizeof( m_GlowMask ) );
    m_GlowOccupancy = 0;
    if ( !Wanted() ) return;
    count = std::min( count, kGlowWords * 32 );   // the cluster grid holds no more
    for ( UINT i = 0; i < count; ++i ) {
        if ( lights[i].GlowStrength <= 0.0f ) continue;
        m_GlowMask[i / 32] |= 1u << ( i % 32 );
        m_GlowOccupancy |= 1u << ( i / 32 );
    }
}


float D3D12Volumetric::UpdateLampPresence() {
    const GothicRendererSettings& rs = Settings();
    if ( !Wanted() || GridFailed() || !rs.EnableDynamicLighting || rs.VolumetricLightsStrength <= 0.0f ) return m_LampPresence = 0.0f;

    // Every light in reach: the frame's list only has those in view, and the haze would jump when the camera turns
    const XMFLOAT3 camera = Engine::GAPI->GetCameraPosition();
    float target = 0.0f;
    for ( const auto& [vob, info] : Engine::GAPI->GetVobLightMap() ) {
        if ( !info || !info->Vob || !info->InWorld || !info->Vob->IsEnabled() ) continue;
        if ( rs.DisableStaticPointlights && info->Vob->IsStatic() ) continue;
        const float distance = Distance( info->Vob->GetPositionWorld(), camera );
        if ( distance >= rs.VisualFXDrawRadius ) continue;
        info->UpdateFire();
        target = std::max( target, info->GetGlowStrength( distance, info->Vob->GetLightRange() ) * rs.VolumetricLightsStrength );
        if ( target >= 1.0f ) break;
    }
    target = std::min( target, 1.0f );

    const size_t frame = Engine::GAPI->GetFrameNumber();
    const bool snap = m_LampPresence < 0.0f || frame - m_LastPresenceFrame > 1 || Distance( camera, m_LastPresenceCamera ) > kCutDistance;
    m_LastPresenceFrame = frame;
    m_LastPresenceCamera = camera;
    const float time = Engine::GAPI->GetFrameTimeSec();   // 0 = paused
    m_LampPresence = snap || time <= 0.0f ? target : std::lerp( target, m_LampPresence, std::exp( -time / kPresenceEaseSeconds ) );
    return m_LampPresence;
}


float D3D12Volumetric::GodRayScale() const { return SunActive() ? 1.0f - ( 1.0f - kGodRayShare ) * m_SunPresence : 1.0f; }


float D3D12Volumetric::GlazeScale() const { return SunActive() ? 1.0f - ( 1.0f - kGlazeShare ) * m_SunPresence : 1.0f; }


XMFLOAT3 D3D12Volumetric::SunRadiance() {
    m_SunPresence = 0.0f;
    const D3D12ShadowMap::SunLight& light = m_E->m_ShadowMap.GetSunLight();
    GSky* sky = Engine::GAPI->GetSky();
    if ( !sky || light.Intensity <= 0.0f ) return XMFLOAT3( 0.0f, 0.0f, 0.0f );

    const float height = sky->GetAtmosphereCB().AC_LightPos.y;
    float gain = kMoonGain;
    m_SunOpenCut = kOpenCutMoon;
    m_SunPresence = std::min( 1.0f, light.Intensity / kMoonPresent );
    if ( height > 0.0f ) {
        // The light itself goes from full to nothing at the horizon; air has no grazing angle to hide that
        m_SunPresence = std::min( 1.0f, height * 10.0f );
        const float noon = Smooth( kSunLowHeight, kSunNoonHeight, height );
        gain = std::lerp( kSunGainLow, kSunGainNoon, noon ) * m_SunPresence;
        m_SunOpenCut = std::lerp( kOpenCutLow, kOpenCutNoon, noon );
    }
    const float rain = std::clamp( Engine::GAPI->GetRainFXWeight(), 0.0f, 1.0f );
    m_SunPresence *= std::min( 1.0f, Settings().VolumetricSunStrength ) * ( 1.0f - rain );   // dim shafts replace nothing
    gain *= light.Intensity * Settings().VolumetricSunStrength * ( 1.0f - kRainDim * rain );
    return XMFLOAT3( SrgbToLinear( light.Color.x ) * gain, SrgbToLinear( light.Color.y ) * gain, SrgbToLinear( light.Color.z ) * gain );
}


bool D3D12Volumetric::CreateVolume( Volume& volume, const GridDesc& grid, DXGI_FORMAT format, D3D12_RESOURCE_STATES state, const wchar_t* name ) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Width = grid.Width;
    desc.Height = grid.Height;
    desc.DepthOrArraySize = static_cast<UINT16>( grid.Slices );
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( m_E->m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &desc, state, nullptr,
        volume.Res.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) return false;
    volume.Res->SetName( name );

    volume.Srv = m_E->AllocateSrvSlot();
    volume.Uav = m_E->AllocateSrvSlot();
    if ( volume.Srv == UINT_MAX || volume.Uav == UINT_MAX ) return false;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture3D.MipLevels = 1;
    m_E->m_Rhi->CreateShaderResourceView( volume.Res.Get(), &srv, m_E->GetSrvCpuHandle( volume.Srv ) );

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
    uav.Texture3D.WSize = grid.Slices;
    m_E->m_Rhi->CreateUnorderedAccessView( volume.Res.Get(), nullptr, &uav, m_E->GetSrvCpuHandle( volume.Uav ) );
    return true;
}


void D3D12Volumetric::ReleaseVolume( Volume& volume ) {
    // Slots and texture go once the frames that used them have retired
    if ( volume.Uav != UINT_MAX ) m_E->QueueSrvResourceForRelease( volume.Uav, volume.Res );
    if ( volume.Srv != UINT_MAX ) m_E->QueueSrvResourceForRelease( volume.Srv, std::move( volume.Res ) );
    volume = {};
}


void D3D12Volumetric::Release() {
    for ( Volume* v : { &m_Sun[0], &m_Sun[1], &m_Local, &m_Volume } ) ReleaseVolume( *v );
    for ( FrameCB& cb : m_FrameCB ) {
        if ( cb.CbvSlot != UINT_MAX ) m_E->QueueSrvResourceForRelease( cb.CbvSlot, std::move( cb.Res ) );
        cb = {};
    }
    m_Grid = {};
    m_FrameCbvSlot = UINT_MAX;
    m_SunActive = false;
    m_HistoryValid = false;
}


bool D3D12Volumetric::EnsureResources( const GridDesc& grid ) {
    static_assert( D3D12GraphicsEngine::kBackBufferMax <= kMaxFrames, "a constant buffer per frame in flight" );
    if ( grid == m_Grid ) return true;
    if ( grid == m_FailedGrid ) return false;   // no retry every frame
    Release();

    const bool smallFloat = m_E->m_DeviceCapabilities.TypedUAVLoadAdditionalFormats;
    bool ok = CreateVolume( m_Sun[0], grid, DXGI_FORMAT_R16_FLOAT, kGridRead, L"VolumetricSun0" )
        && CreateVolume( m_Sun[1], grid, DXGI_FORMAT_R16_FLOAT, kGridRead, L"VolumetricSun1" )
        && CreateVolume( m_Local, grid, smallFloat ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, kGridRead, L"VolumetricLamps" )
        && CreateVolume( m_Volume, grid, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, L"VolumetricGrid" );

    D3D12_RESOURCE_DESC cbDesc = {};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = kCbSize;
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.Format = DXGI_FORMAT_UNKNOWN;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for ( UINT i = 0; ok && i < m_E->kBackBufferCount; ++i ) {
        FrameCB& cb = m_FrameCB[i];
        D3D12_RANGE noRead = { 0, 0 };
        void* mapped = nullptr;
        ok = SUCCEEDED( m_E->CreateGpuReadRing( cbDesc, cb.Res, GpuRing::Constants ) )
            && SUCCEEDED( cb.Res->Map( 0, &noRead, &mapped ) )
            && ( cb.CbvSlot = m_E->AllocateSrvSlot() ) != UINT_MAX;
        if ( !ok ) break;
        cb.Res->SetName( L"VolumetricCB" );
        cb.Mapped = static_cast<uint8_t*>( mapped );
        cb.Gpu = cb.Res->GetGPUVirtualAddress();
        const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = { cb.Gpu + kFrameDataOffset, 256 };
        m_E->m_Rhi->CreateConstantBufferView( &cbv, m_E->GetSrvCpuHandle( cb.CbvSlot ) );
    }
    if ( !ok ) {
        Logging::Wrn( "D3D12: failed to create the volumetric light grid ({}x{}x{}); volumetric light is off.", grid.Width, grid.Height, grid.Slices );
        Release();
        m_FailedGrid = grid;
        return false;
    }
    m_Grid = grid;
    m_FailedGrid = {};
    return true;
}


void D3D12Volumetric::Generate() {
    ZoneScopedN( "D3D12Volumetric::Generate" );
    m_FrameCbvSlot = UINT_MAX;
    m_SunActive = false;

    const GothicRendererSettings& rs = Settings();
    const int level = static_cast<int>( rs.VolumetricLevel() );
    if ( level == GothicRendererSettings::VOLUMETRIC_LIGHT_OFF ) {
        if ( m_Grid.Width ) Release();
        m_FailedGrid = {};
        return;
    }
    if ( !Wanted() || !m_E->m_FrameOpen || !m_E->m_CmdList ) return;

    const XMFLOAT3 sunLight = WantsSun() ? SunRadiance() : XMFLOAT3( 0.0f, 0.0f, 0.0f );
    const bool sun = std::max( { sunLight.x, sunLight.y, sunLight.z } ) > 0.0f && m_E->m_ShadowMap.GetSrvSlot() != UINT_MAX;
    const bool lights = rs.VolumetricLightsStrength > 0.0f && m_GlowOccupancy && m_E->m_FrameLightCount
        && m_E->m_LightGridInPixelState && m_E->m_LightGridBuffer
        && m_E->m_PointShadows.GetStaticSrvSlot() != UINT_MAX && m_E->m_PointShadows.GetDynSrvSlot() != UINT_MAX;
    if ( !sun ) m_HistoryValid = false;
    if ( !sun && !lights ) return;

    const UINT width = static_cast<UINT>( std::max( 1, m_E->m_Resolution.x ) ), height = static_cast<UINT>( std::max( 1, m_E->m_Resolution.y ) );
    auto cells = []( UINT pixels, UINT froxel ) { return ( pixels + froxel - 1 ) / froxel; };
    const bool low = level == GothicRendererSettings::VOLUMETRIC_LIGHT_LOW;
    const UINT froxel = low || cells( width, 8 ) * cells( height, 8 ) > kMaxColumns ? 16u : 8u;
    const GridDesc grid = { cells( width, froxel ), cells( height, froxel ), kSliceCounts[std::clamp( level, 1, 4 )], froxel };
    if ( !EnsureResources( grid ) ) return;

    // Changes the compute state, so before the passes below. Without the noise the haze is even.
    const bool noise = m_E->EnsureLowCloudNoise();

    const float cascadeRange = 8000.0f + 12000.0f * std::max( 0.1f, rs.WorldShadowRangeScale );   // D3D12ShadowMap's shadowFar
    const float gridFar = std::min( low ? kFarLow : kFar, cascadeRange * kCascadeShare );
    const float sliceScale = ( std::exp2( kDepthOctaves ) - 1.0f ) / gridFar;
    const float sliceCount = grid.Slices / kDepthOctaves;

    // Camera without the TAA jitter
    const XMMATRIX view = Engine::GAPI->GetViewMatrixXM();   // column vectors, stored row-major
    XMFLOAT4X4 proj = Engine::GAPI->GetProjectionMatrix();
    const XMFLOAT2 jitterUv = XMFLOAT2( proj._13 * 0.5f, -proj._23 * 0.5f );   // HF_JitterOffset
    const XMFLOAT2 tanHalfFov = XMFLOAT2( 1.0f / proj._11, 1.0f / proj._22 );
    proj._13 = proj._23 = 0.0f;
    XMFLOAT4X4 viewProj, viewRows;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &proj ), view ) );
    XMStoreFloat4x4( &viewRows, view );
    const XMFLOAT3 camera = Engine::GAPI->GetCameraPosition();
    const XMFLOAT3 forward = XMFLOAT3( viewRows._31, viewRows._32, viewRows._33 );
    const XMFLOAT3 sunDir = m_E->m_ShadowMap.GetSunDirWS();

    VolumetricPassCB cb = {};
    bool sunPass = sun, fromDark = false;
    if ( sun ) {
        auto dot = []( const XMFLOAT3& a, const XMFLOAT3& b ) { return a.x * b.x + a.y * b.y + a.z * b.z; };
        const XMFLOAT3 moved = XMFLOAT3( camera.x - m_LastCamera.x, camera.y - m_LastCamera.y, camera.z - m_LastCamera.z );
        const size_t frame = Engine::GAPI->GetFrameNumber();
        m_HistoryValid = m_HistoryValid && frame - m_LastSunFrame <= 1 && m_LastSliceScale == sliceScale
            && dot( sunDir, m_LastSunDir ) >= kSunSnap && dot( forward, m_LastForward ) >= kCutTurn
            && dot( moved, moved ) < kCutDistance * kCutDistance;
        // An enclosed view reads only shadow: the shafts fade with the history, then the pass rests until they fade back in
        m_DarkFrames = !m_E->m_ShadowMap.SunOccluded() ? 0u : m_HistoryValid ? std::min( m_DarkFrames + 1, kDarkFrames ) : kDarkFrames;
        sunPass = m_DarkFrames < kDarkFrames;
        fromDark = m_HistoryValid && m_HistoryDark;
        m_HistoryDark = !sunPass;
        cb.PrevViewProj = m_LastViewProj;
        cb.HistoryBlend = m_HistoryValid ? kHistoryBlend : 1.0f;
        m_LastSunFrame = frame;
        m_LastSliceScale = sliceScale;
        m_LastSunDir = sunDir;
        m_LastCamera = camera;
        m_LastForward = forward;
        m_LastViewProj = viewProj;
        m_SunCurrent ^= 1;
        // Additive recurrence with the plastic constant of three dimensions
        m_JitterFrame = ( m_JitterFrame + 1 ) % 1024;
        auto offset = [n = static_cast<float>( m_JitterFrame )]( float step ) { const float v = n * step; return v - std::floor( v ); };
        cb.Jitter = XMFLOAT3( offset( 0.8191725f ), offset( 0.6710436f ), offset( 0.5497005f ) );
    }
    const Volume& sunOut = m_Sun[m_SunCurrent];
    const Volume& sunHistory = m_Sun[m_SunCurrent ^ 1];

    XMStoreFloat4x4( &cb.InvView, XMMatrixInverse( nullptr, view ) );
    cb.Grid[0] = grid.Width;
    cb.Grid[1] = grid.Height;
    cb.Grid[2] = grid.Slices;
    cb.FroxelPx = froxel;
    cb.Resolution = XMFLOAT2( static_cast<float>( width ), static_cast<float>( height ) );
    cb.TanHalfFov = tanHalfFov;
    cb.CameraPos = camera;
    cb.SliceScale = sliceScale;
    cb.SliceCount = sliceCount;

    // The pyramid is only this frame's when a GPU cull built it; the mip whose texel is two froxels wide
    const UINT hiZMip = froxel == 16 ? 4u : 3u;
    const bool hiZ = m_E->m_HiZReady && m_E->m_HiZInSrvState && m_E->m_HiZSrvSlot != UINT_MAX && m_E->m_HiZMipCount > hiZMip
        && ( m_E->m_GpuWorldTwoPhase || m_E->m_GpuVobCullActive );
    cb.HiZIndex = hiZ ? m_E->m_HiZSrvSlot : UINT_MAX;
    cb.HiZMip = hiZMip;
    cb.NoiseIndex = noise ? m_E->m_LowCloudNoiseSrvSlot : UINT_MAX;
    cb.SunHistoryIndex = fromDark ? UINT_MAX : sunHistory.Srv;
    cb.SunOutIndex = sunOut.Uav;
    cb.LocalOutIndex = m_Local.Uav;
    cb.VolumeOutIndex = m_Volume.Uav;
    cb.SunIndex = sunPass ? sunOut.Srv : UINT_MAX;
    cb.LocalIndex = lights ? m_Local.Srv : UINT_MAX;
    cb.ShadowMapIndex = m_E->m_ShadowMap.GetSrvSlot();
    const bool zones = m_E->m_FogZoneLayerSrvSlot != UINT_MAX;   // FogZoneCB was written and has zones this frame
    cb.ZoneCount = zones ? kFogZoneMaxVolumes : 0u;

    // As DispatchLightCulling filled the grid
    cb.StaticCubes = m_E->m_PointShadows.GetStaticSrvSlot();
    cb.DynCubes = m_E->m_PointShadows.GetDynSrvSlot();
    cb.LightGridStride = m_E->LightGridStride();
    cb.NumTilesX = m_E->m_NumTilesX;
    cb.ClusterNearZ = Engine::GAPI->GetNearPlane();
    cb.ClusterScale = 16.0f / std::log2( m_E->LightGridFarZ() / cb.ClusterNearZ );   // NUM_Z_SLICES
    cb.GlowOccupancy = m_GlowOccupancy;
    memcpy( cb.GlowMask, m_GlowMask, sizeof( cb.GlowMask ) );
    cb.PixelSize = 2.0f * tanHalfFov.y / height;

    const HeightFogShape fog = MakeHeightFogShape();
    cb.Fog = XMFLOAT4( m_E->EvaluateHeightFogActive() ? fog.Density : 0.0f, fog.Falloff, fog.Height, fog.WeightZNear );
    cb.FogWeightScale = 1.0f / std::max( fog.WeightZFar - fog.WeightZNear, 1.0f );
    cb.LightScatter = kLightScatter * rs.VolumetricLightsStrength;
    cb.LightCeiling = kLightCeiling;
    cb.CoreScale = kCoreScale;
    cb.CoreMax = kCoreMax;
    cb.UnshadowedRange = kUnshadowedRange;
    cb.MistGain = kMistGain;
    cb.DensityMax = kDensityMax;
    {
        // The mist's wind (FogZones.hlsl), wrapped here so the offset stays small
        const float t = Engine::GAPI->GetTimeSeconds() * rs.FogZoneSpeed / kNoiseSize;
        auto wrap = []( float v ) { return v - std::floor( v ); };
        cb.NoiseOffset = XMFLOAT3( wrap( 52.0f * t ), 0.0f, wrap( 23.0f * t ) );
    }
    cb.NoiseScale = 1.0f / kNoiseSize;
    cb.NoiseLow = kNoiseLow;
    cb.NoiseHigh = kNoiseHigh;
    cb.NoiseFade = kNoiseFade;
    cb.SunFalloff = 1.0f / kSunLength;
    cb.SunCompress = kSunCompress;
    cb.MistMean = kMistMean;
    cb.LightTail = kLightTail;
    cb.GlowSoften = kGlowSoften;

    VolumetricFrameCB frameData = {};
    frameData.InvViewport = XMFLOAT2( 1.0f / width, 1.0f / height );
    frameData.JitterUv = jitterUv;
    frameData.TanHalfFov = tanHalfFov;
    frameData.GridUvScale = XMFLOAT2( static_cast<float>( width ) / ( grid.Width * froxel ), static_cast<float>( height ) / ( grid.Height * froxel ) );
    frameData.GridInvSize = XMFLOAT3( 1.0f / grid.Width, 1.0f / grid.Height, 1.0f / grid.Slices );
    frameData.SliceScale = sliceScale;
    frameData.SliceCount = sliceCount;
    XMStoreFloat3( &frameData.SunDirVS, XMVector3Normalize( XMVector3TransformNormal( XMLoadFloat3( &sunDir ), XMMatrixTranspose( view ) ) ) );
    frameData.SunLight = sun ? sunLight : XMFLOAT3( 0.0f, 0.0f, 0.0f );
    frameData.VolumeIndex = m_Volume.Srv;
    frameData.PhaseForward = kPhaseForward;
    frameData.PhaseSide = kPhaseSide;
    frameData.SunCurve = kSunCurve;
    frameData.SunOpenCut = m_SunOpenCut;
    frameData.GridSlices = static_cast<float>( grid.Slices );

    const FrameCB& frameCB = m_FrameCB[m_E->m_FrameIndex];
    memcpy( frameCB.Mapped, &cb, sizeof( cb ) );
    memcpy( frameCB.Mapped + kFrameDataOffset, &frameData, sizeof( frameData ) );

    D3D12CmdList& cmd = m_E->m_CmdList;
    const auto& pipes = m_E->m_Pipelines.Volumetric;
    const UINT gx = ( grid.Width + kThreads - 1 ) / kThreads, gy = ( grid.Height + kThreads - 1 ) / kThreads;
    const UINT slabs = ( grid.Slices + kSlabSlices - 1 ) / kSlabSlices;

    D3D12ResourceTransition barriers[3];
    UINT count = 0;
    barriers[count++] = { m_Volume.Res.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    if ( sunPass ) barriers[count++] = { sunOut.Res.Get(), kGridRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    if ( lights ) barriers[count++] = { m_Local.Res.Get(), kGridRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    cmd.TransitionBarriers( barriers, count );

    cmd.SetComputeRootSignature( pipes.GridRootSig.Get() );
    cmd.SetComputeRootConstantBufferView( 0, frameCB.Gpu );
    cmd.SetComputeRootConstantBufferView( 1, zones ? m_E->m_FogZoneCBGpu[m_E->m_FrameIndex] : frameCB.Gpu );
    cmd.SetComputeRootConstantBufferView( 2, m_E->m_ShadowCBGpu[m_E->m_FrameIndex] );
    if ( lights ) {
        cmd.SetComputeRootShaderResourceView( 3, m_E->m_LightBuffer[m_E->m_FrameIndex]->GetGPUVirtualAddress() );
        cmd.SetComputeRootShaderResourceView( 4, m_E->m_LightGridBuffer->GetGPUVirtualAddress() );
    }

    // Two textures of their own, so both passes overlap
    if ( sunPass ) {
        DX_ZONE( cmd.Get(), "Volumetric sun" );
        const D3D12GpuTimerScope timer( m_E->m_GpuTimers.get(), cmd, "volumetric sun" );
        cmd.SetPipelineState( pipes.SunPSO.Get() );
        cmd.Dispatch( gx, gy, slabs );
    }
    if ( lights ) {
        DX_ZONE( cmd.Get(), "Volumetric lights" );
        const D3D12GpuTimerScope timer( m_E->m_GpuTimers.get(), cmd, "volumetric lights" );
        cmd.SetPipelineState( pipes.LocalPSO.Get() );
        cmd.Dispatch( gx, gy, slabs );
    }
    count = 0;
    if ( sunPass ) barriers[count++] = { sunOut.Res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kGridRead };
    if ( lights ) barriers[count++] = { m_Local.Res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kGridRead };
    if ( count ) cmd.TransitionBarriers( barriers, count );
    {
        DX_ZONE( cmd.Get(), "Volumetric integrate" );
        const D3D12GpuTimerScope timer( m_E->m_GpuTimers.get(), cmd, "volumetric integrate" );
        cmd.SetPipelineState( pipes.IntegratePSO.Get() );
        cmd.Dispatch( gx, gy, 1 );
    }
    cmd.TransitionBarrier( m_Volume.Res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE );

    m_HistoryValid = sun;
    m_SunActive = sun;
    m_FrameCbvSlot = frameCB.CbvSlot;
}


void D3D12Volumetric::AddCompositePass( D3D12RenderGraph& graph ) {
    if ( !Active() || !m_E->m_SceneColor || !m_E->m_DepthBuffer || m_E->m_DepthSrvSlot == UINT_MAX ) return;

    // With MSAA the twin takes the light of every sample of an edge pixel
    const auto& pipes = m_E->m_MsaaSceneReady && m_E->m_MsaaPipelines->Volumetric.CompositePSO
        ? m_E->m_MsaaPipelines->Volumetric : m_E->m_Pipelines.Volumetric;
    const std::array<UINT, 4> consts = { m_FrameCbvSlot, m_E->m_DepthSrvSlot, m_E->m_MsaaDepthSrvSlot, 0u };
    graph.AddPass( RG_PASS_NAME( "Volumetric Composite" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        builder.Write( m_E->ImportSceneColor( graph ), D3D12_RESOURCE_STATE_RENDER_TARGET );
        builder.Read( m_E->ImportSceneDepth( graph ), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        pass.m_executeCallback = [e = m_E, consts, &pipes]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
            DX_ZONE( cmdList.Get(), "Volumetric composite" );
            const D3D12GpuTimerScope timer( e->m_GpuTimers.get(), cmdList, "volumetric composite" );

            const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( e->m_Resolution.x ), static_cast<float>( e->m_Resolution.y ), 0.0f, 1.0f };
            const D3D12_RECT     sc = { 0, 0, e->m_Resolution.x, e->m_Resolution.y };
            cmdList.RSSetViewports( 1, &vp );
            cmdList.RSSetScissorRects( 1, &sc );
            cmdList.OMSetRenderTargets( 1, &e->m_SceneColorRtv, FALSE, nullptr );   // depth is read as an SRV
            cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            cmdList.IASetVertexBuffers( 0, 0, nullptr );
            cmdList.SetPipelineState( pipes.CompositePSO.Get() );
            cmdList.SetGraphicsRootSignature( pipes.CompositeRootSig.Get() );
            cmdList.SetGraphicsRoot32BitConstants( 0, 4, consts.data(), 0 );
            cmdList.DrawInstanced( 3, 1, 0, 0 );
            };
        } );
}
