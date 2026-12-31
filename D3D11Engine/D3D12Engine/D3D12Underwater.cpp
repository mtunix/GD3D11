// D3D12GraphicsEngine — underwater screen effect.
//
// Port of D3D11GraphicsEngine::DrawUnderwaterEffects, which is a single call into the generic blur post-FX
// with a custom final-copy shader:
//     PfxRenderer->BlurTexture( HDRBackBuffer, false, 0.10f, UNDERWATER_COLOR_MOD,
//                               PShaderID::PS_PFX_UnderwaterFinal );
// D3D11PFX_Blur::RenderBlur expands that into quarter-res Gaussian H -> quarter-res Gaussian V -> full-res
// copy back through PS_PFX_UnderwaterFinal (which animates the UVs from distortion2.dds). All of the maths
// lives in Shaders/D3D12/Underwater.hlsl, which also documents where it deliberately reproduces D3D11
// oddities (the doubled colour mod, the distortion-texture-as-depth read); this file is the host side.
//
// FRAME SLOT. D3D11 adds its "Draw UnderwaterFX" render-graph pass after the AA/sharpen passes and after
// PresentPending is set, i.e. on the finished image and before Gothic's own 2D UI/HUD phase — the HUD must
// stay sharp and untinted. RenderSharpen() is the equivalent point on this backend, so DrawUnderwaterEffects
// is called straight after it from OnStartWorldRendering.
//
// TRANSPARENCY TO THE REST OF THE CHAIN. Display target in, display target out, and every scratch resource is
// left in the resting state the next frame expects, so nothing downstream has to know the pass ran.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12Texture.h"
#include "D3D12RenderGraph.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../GSky.h"
#include "../WaterProfile.h"
#include <memory>

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    float Luma( const XMFLOAT3& c ) { return c.x * 0.2126f + c.y * 0.7152f + c.z * 0.0722f; }

    /** Multiplies c by tint and restores its brightness. */
    XMFLOAT3 TintKeepingLuma( const XMFLOAT3& c, const XMFLOAT3& tint ) {
        const XMFLOAT3 t( c.x * tint.x, c.y * tint.y, c.z * tint.z );
        const float scale = Luma( c ) / std::max( Luma( t ), 1e-6f );
        return XMFLOAT3( t.x * scale, t.y * scale, t.z * scale );
    }

    /** Hue of the light the dome sends into the water, relative to a clear noon in Khorinis (= white). */
    XMFLOAT3 SkyLightTint( GSky& sky ) {
        const float g = sky.GetAtmosphereCB().AC_g;
        const float mieG = std::copysign( std::min( std::fabs( g ), GSky::kHazeMieG ), g );
        XMVECTOR sum = XMVectorZero();
        constexpr int kAround = 6;
        for ( int i = 0; i <= kAround; ++i ) {   // the zenith, then a ring at 40 degrees
            const float az = i * ( XM_2PI / kAround );
            const XMFLOAT3 c = sky.EvaluateSkyRadiance( i == 0 ? XMFLOAT3( 0.0f, 1.0f, 0.0f )
                : XMFLOAT3( 0.77f * std::cos( az ), 0.64f, 0.77f * std::sin( az ) ), mieG );
            sum += XMLoadFloat3( &c );
        }
        XMFLOAT3 light;
        XMStoreFloat3( &light, sum );
        const float luma = Luma( light );
        if ( !( luma > 1e-4f ) ) return XMFLOAT3( 1.0f, 1.0f, 1.0f );

        constexpr XMFLOAT3 kNoon = { 0.72f, 1.022f, 1.60f };
        const float grey = 0.6f * std::clamp( sky.GetSunDimWeight( 0.0f ), 0.0f, 1.0f );   // clouds as in the sky light; rain has its own water colour
        auto channel = [&]( float c, float noon ) { return std::clamp( std::lerp( c / luma, 1.0f, grey ) / noon, 0.7f, 1.4f ); };   // a hint of the sky: Gothic 1's grey noon would turn the water olive
        return XMFLOAT3( channel( light.x, kNoon.x ), channel( light.y, kNoon.y ), channel( light.z, kNoon.z ) );
    }
}

/** Deep water seen from inside: the coastal scatter of GetOceanOptics (Shaders/include/WaterShading.hlsl), bluer by day and
    darker at night, when the water must not outshine the sky above it. The sea follows the ocean colour setting like its
    surface does, all water the colour of the sky as far as SkyCoupling lets it. */
UnderwaterLook GetUnderwaterLook( bool sea ) {
    GSky* sky = Engine::GAPI->GetSky();
    const float sunHeight = sky ? sky->GetAtmosphereCB().AC_LightPos.y : 1.0f;
    const float night = std::clamp( ( 0.12f - sunHeight ) * 2.2f, 0.0f, 1.0f );
    const float rain = std::clamp( Engine::GAPI->GetRainFXWeight(), 0.0f, 1.0f );
    const OceanProfile ocean = GetOceanProfile();

    UnderwaterLook look = {};
    look.Clarity = sea ? ocean.Climate : 0.0f;
    const XMVECTOR clearDay = XMVectorLerp( XMVectorSet( 0.030f, 0.080f, 0.096f, 0.0f ), XMVectorSet( 0.018f, 0.129f, 0.184f, 0.0f ), look.Clarity );
    const XMVECTOR day = XMVectorLerp( clearDay, XMVectorSet( 0.046f, 0.068f, 0.074f, 0.0f ), rain );   // the surface's rain grey would fill the view with brown
    const XMVECTOR dark = XMVectorLerp( XMVectorSet( 0.003f, 0.008f, 0.016f, 0.0f ), XMVectorSet( 0.006f, 0.010f, 0.014f, 0.0f ), rain );
    XMStoreFloat3( &look.Scatter, XMVectorLerp( day, dark, night ) );

    // Both bring their own colours
    const float dayWeight = std::lerp( 1.0f, 0.35f, rain ) * std::lerp( 1.0f, 0.20f, night );   // as ShadeWater's regional tint
    if ( sea ) {
        // The surface is tinted in gamma space
        const float w = ocean.TintStrength * dayWeight;
        auto channel = [w]( float t ) { return std::pow( std::max( std::lerp( 1.0f, t, w ), 0.0f ), 2.2f ); };
        look.Scatter = TintKeepingLuma( look.Scatter, XMFLOAT3( channel( ocean.Tint.x ), channel( ocean.Tint.y ), channel( ocean.Tint.z ) ) );
    }
    const float skyWeight = sky ? 0.7f * sky->GetSkyCoupling() * dayWeight : 0.0f;
    if ( skyWeight > 0.0f ) {
        const XMFLOAT3 t = SkyLightTint( *sky );
        look.Scatter = TintKeepingLuma( look.Scatter, XMFLOAT3( std::lerp( 1.0f, t.x, skyWeight ), std::lerp( 1.0f, t.y, skyWeight ), std::lerp( 1.0f, t.z, skyWeight ) ) );
    }
    return look;
}

namespace {
    // D3D11GraphicsEngine.cpp's UNDERWATER_COLOR_MOD. Applied by BOTH blur passes, exactly as D3D11 does (its
    // blur CB carries B_ColorMod into the vertical pass unchanged), so the tint that reaches the screen is the
    // square of this — see the Underwater.hlsl header.
    constexpr float kUnderwaterColorMod[4] = { 0.5f, 0.7f, 1.0f, 1.0f };

    // D3D11's `scale` argument to BlurTexture. Note it is a fraction of a QUARTER-res texel, so most of the
    // softening comes from the 4x down/up sampling rather than from the kernel itself.
    constexpr float kUnderwaterBlurSize = 0.10f;

    // FP16 rather than the display format: it is the one format guaranteed to support typed UAV stores (the
    // R10G10B10A2 swapchain format is not), and it carries the HDR display target's range unclipped too.
    constexpr DXGI_FORMAT kUnderwaterBlurFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    constexpr D3D12_RESOURCE_STATES kUnderwaterDepthRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // b0 UnderwaterViewCB — see Shaders/D3D12/Underwater.hlsl.
    struct ViewConsts {
        uint32_t BlurIndex;
        uint32_t DistortionIndex;
        uint32_t SceneIndex;
        uint32_t DepthIndex;
        XMFLOAT3 RayRight;
        float    Time;
        XMFLOAT3 RayUp;
        float    Strength;
        XMFLOAT3 RayForward;
        float    Outdoor;
        XMFLOAT3 CameraPos;
        float    Caustics;
        XMFLOAT3 Scatter;
        float    Clarity;
        XMFLOAT2 Jitter;
        XMFLOAT2 SunSlope;
    };
    static_assert( sizeof( ViewConsts ) == 28 * sizeof( uint32_t ),
        "ViewConsts must match Underwater.hlsl's b0 UnderwaterViewCB and the 28 root constants pushed below" );

    /** Light ripples on the bottom: only with the sun up, weaker under clouds and in the rain. */
    void FillCaustics( ViewConsts& c ) {
        GSky* sky = Engine::GAPI->GetSky();
        if ( !sky || Engine::GAPI->IsIndoorWorld() ) return;
        const auto& sun = sky->GetAtmosphereCB().AC_LightPos;
        c.Caustics = std::clamp( ( sun.y - 0.05f ) * 4.0f, 0.0f, 1.0f )
            * ( 1.0f - std::clamp( sky->GetSunDimWeight( Engine::GAPI->GetRainFXWeight() ), 0.0f, 1.0f ) );
        const float y = std::max( sun.y, 0.3f );   // a low sun would smear the pattern along slopes
        c.SunSlope = XMFLOAT2( sun.x / y, sun.z / y );
    }

    /** The camera part of the constants. View and projection are column-vector matrices. */
    void FillCamera( ViewConsts& c ) {
        const XMFLOAT4X4& proj = Engine::GAPI->GetProjectionMatrix();
        XMFLOAT4X4 inv;
        XMStoreFloat4x4( &inv, XMMatrixInverse( nullptr, Engine::GAPI->GetViewMatrixXM() ) );
        c.RayRight = XMFLOAT3( inv._11 / proj._11, inv._21 / proj._11, inv._31 / proj._11 );
        c.RayUp = XMFLOAT3( inv._12 / proj._22, inv._22 / proj._22, inv._32 / proj._22 );
        c.RayForward = XMFLOAT3( inv._13, inv._23, inv._33 );
        c.CameraPos = Engine::GAPI->GetCameraPosition();
        c.Jitter = XMFLOAT2( proj._13 * 0.5f, -proj._23 * 0.5f );   // as RenderFogAndGodRays
    }
}

// b0 UnderwaterBlurCB — see Shaders/D3D12/Underwater.hlsl. Only the source/destination and the step direction
// change between the two blur passes. Lives on the heap (shared_ptr, not a stack local) because it is written
// and read across MULTIPLE pass callbacks that run later, deferred inside the shared graph's Execute() — see
// D3D12DoF.cpp's file header for why a plain stack local captured by reference can't be used here any more.
namespace {
    struct BlurConsts {
        uint32_t SrcIndex;
        uint32_t OutIndex;
        float    TexelStepX;
        float    TexelStepY;
        float    ColorMod[4];
        float    OutResX;
        float    OutResY;
        float    BlurSize;
        float    Pad;
    };
    static_assert( sizeof( BlurConsts ) == 12 * sizeof( uint32_t ),
        "BlurConsts must match Underwater.hlsl's b0 UnderwaterBlurCB and the 12 root constants pushed below" );
}

bool D3D12GraphicsEngine::WillRunUnderwaterFX() const {
    if ( !IsEyeUnderWater() ) return false;
    if ( !m_FrameOpen || !m_CmdList || !m_SwapChainReady || !m_LdrCopyReady ) return false;
    if ( !m_Pipelines.Underwater.BlurRootSig || !m_Pipelines.Underwater.BlurPSO
        || !m_Pipelines.Underwater.CompositeRootSig || !m_Pipelines.Underwater.CompositePSO )
        return false;
    return UnderwaterDistortionTexture() != nullptr;
}

/** distortion2.dds drives both UV offsets. If it failed to load, fall back to the 1x1 white texture: that
    degrades the animated distortion to a constant sub-pixel shift instead of dropping the blue blur too. */
const D3D12Texture* D3D12GraphicsEngine::UnderwaterDistortionTexture() const {
    if ( m_DistortionTexture && m_DistortionTexture->HasSRV() ) return m_DistortionTexture.get();
    if ( m_WhiteTexture && m_WhiteTexture->HasSRV() ) return m_WhiteTexture.get();
    return nullptr;
}

/** Registers the underwater passes on the shared per-frame graph: blur H, blur V (quarter-res), then the full-res
    composite over the display target. newImage = false: a kept image is shown again, its depth is gone. */
void D3D12GraphicsEngine::DrawUnderwaterEffects( D3D12RenderGraph& graph, bool newImage ) {
    m_WorldImageNeedsDepth = false;
    if ( !WillRunUnderwaterFX() ) return;

    // A raw pointer is fine to capture by value below: both candidates are persistent engine members, not
    // stack locals.
    const D3D12Texture* distortion = UnderwaterDistortionTexture();

    const INT2 blurSize = { std::max( 1, m_BackbufferResolution.x / 4 ), std::max( 1, m_BackbufferResolution.y / 4 ) };
    const UINT groupsX = ( static_cast<UINT>( blurSize.x ) + 7 ) / 8;
    const UINT groupsY = ( static_cast<UINT>( blurSize.y ) + 7 ) / 8;

    // The last pass is PSView then: it reads this frame's scene depth and wants the blur untinted.
    const float viewStrength = std::clamp( Engine::GAPI->GetRendererState().RendererSettings.UnderwaterView, 0.0f, 1.0f );
    const bool distanceView = newImage && viewStrength > 0.0f && m_Pipelines.Underwater.ViewPSO && m_DepthBuffer
        && m_DepthSrvSlot != UINT_MAX && m_ShadowCBGpu[m_FrameIndex] != 0;
    m_WorldImageNeedsDepth = distanceView;

    auto cb = std::make_shared<BlurConsts>();
    if ( distanceView ) std::fill( std::begin( cb->ColorMod ), std::end( cb->ColorMod ), 1.0f );
    else std::copy( std::begin( kUnderwaterColorMod ), std::end( kUnderwaterColorMod ), std::begin( cb->ColorMod ) );
    cb->OutResX = static_cast<float>( blurSize.x );
    cb->OutResY = static_cast<float>( blurSize.y );
    cb->BlurSize = kUnderwaterBlurSize;

    // Plain locals (not shared_ptr): a handle is only ever written once, synchronously, inside a pass's own
    // setup lambda — never during the deferred Execute() — so by-value capture in any later lambda already
    // sees the final value. See D3D12DoF.cpp's file header for the full explanation.
    RGResourceHandle blurHHandle = RG_INVALID_HANDLE;
    RGResourceHandle blurVHandle = RG_INVALID_HANDLE;
    auto blurVSrvSlot = std::make_shared<UINT>( UINT_MAX );   // resolved by Blur V; read by Composite further down

    // --- Open the display-chain step: a texture cannot be its own SRV and RTV, so the finished frame becomes
    // the blur's source and the composite further down renders into the next slot. ---
    auto step = std::make_shared<DisplayChainStep>();
    graph.AddPass( RG_PASS_NAME( "Underwater Begin" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
        pass.m_executeCallback = [this, step]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
            DX_ZONE( cmdList.Get(), "Underwater FX" );
            *step = BeginDisplayChainStep( cmdList );
            };
        } );

    // --- Horizontal, full-res frame -> blurH (this is also the 4x downscale). --- CreateTexture()'s state
    // param gets blurH into UNORDERED_ACCESS automatically; Blur V's Read() below transitions it to
    // shader-read afterward — neither needs a manual check/transition here.
    graph.AddPass( RG_PASS_NAME( "Underwater Blur H" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        blurHHandle = builder.CreateTexture( { static_cast<uint32_t>( blurSize.x ), static_cast<uint32_t>( blurSize.y ),
            static_cast<int>( kUnderwaterBlurFormat ), L"UnderwaterBlurH", 1u }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );

        pass.m_executeCallback = [this, cb, step, groupsX, groupsY, blurHHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
            D3D12RenderTarget* blurH = g.GetPhysicalTexture( blurHHandle );
            if ( !blurH || !step->Valid() ) return;   // no chain step means no source image to blur

            cb->SrcIndex = step->SrcSrvSlot;
            cb->OutIndex = blurH->GetUavSlot();
            cb->TexelStepX = 1.0f / blurH->GetWidth();
            cb->TexelStepY = 0.0f;
            cmdList.SetComputeRootSignature( m_Pipelines.Underwater.BlurRootSig.Get() );
            cmdList.SetPipelineState( m_Pipelines.Underwater.BlurPSO.Get() );
            cmdList.SetComputeRoot32BitConstants( 0, 12, cb.get(), 0 );
            cmdList.Dispatch( groupsX, groupsY, 1 );
            };
        } );

    // --- Vertical, blurH -> blurV. ---
    graph.AddPass( RG_PASS_NAME( "Underwater Blur V" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        builder.Read( blurHHandle, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
        blurVHandle = builder.CreateTexture( { static_cast<uint32_t>( blurSize.x ), static_cast<uint32_t>( blurSize.y ),
            static_cast<int>( kUnderwaterBlurFormat ), L"UnderwaterBlurV", 1u }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        // The composite pass further down reads this pass's result via blurVSrvSlot, a plain shared value —
        // not a graph Read(), so mark the side effect explicitly. Since nothing ever Read()s blurVHandle, its
        // final transition to PIXEL_SHADER_RESOURCE below stays manual too — there's no Read() to hang it off.
        builder.MarkExternalEffect();

        pass.m_executeCallback = [this, cb, groupsX, groupsY, blurVSrvSlot, blurHHandle, blurVHandle]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
            D3D12RenderTarget* blurH = g.GetPhysicalTexture( blurHHandle );
            D3D12RenderTarget* blurV = g.GetPhysicalTexture( blurVHandle );
            if ( !blurH || !blurV ) return;

            cb->SrcIndex = blurH->GetSrvSlot();
            cb->OutIndex = blurV->GetUavSlot();
            cb->TexelStepX = 0.0f;
            cb->TexelStepY = 1.0f / blurV->GetHeight();
            cmdList.SetComputeRootSignature( m_Pipelines.Underwater.BlurRootSig.Get() );
            cmdList.SetPipelineState( m_Pipelines.Underwater.BlurPSO.Get() );
            cmdList.SetComputeRoot32BitConstants( 0, 12, cb.get(), 0 );
            cmdList.Dispatch( groupsX, groupsY, 1 );

            cmdList.TransitionBarrier( blurV->GetResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
            blurV->State = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            *blurVSrvSlot = blurV->GetSrvSlot();
            };
        } );

    // --- Full-res distorted composite back over the display target. ---
    ViewConsts view = {};
    if ( distanceView ) {
        FillCamera( view );
        view.DistortionIndex = distortion->GetSrvSlot();
        view.Time = Engine::GAPI->GetTimeSeconds();
        view.Strength = viewStrength;
        view.DepthIndex = m_DepthSrvSlot;
        view.Outdoor = Engine::GAPI->IsIndoorWorld() ? 0.0f : 1.0f;
        const UnderwaterLook look = GetUnderwaterLook( m_DiveWaterIsSea );
        view.Scatter = look.Scatter;
        view.Clarity = look.Clarity;
        FillCaustics( view );
    }
    graph.AddPass( RG_PASS_NAME( "Underwater Composite" ), [&, distortion]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
        if ( distanceView ) builder.Read( ImportSceneDepth( graph ), kUnderwaterDepthRead );
        pass.m_executeCallback = [this, distortion, step, blurVSrvSlot, distanceView, view]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
            if ( !step->Valid() ) return;
            struct CompositeConsts {
                uint32_t BlurIndex;
                uint32_t DistortionIndex;
                float    Time;
                float    Pad;
            } comp = {};
            static_assert( sizeof( CompositeConsts ) == 4 * sizeof( uint32_t ),
                "CompositeConsts must match Underwater.hlsl's b0 UnderwaterCompositeCB and the 4 root constants below" );
            comp.BlurIndex = *blurVSrvSlot;
            comp.DistortionIndex = distortion->GetSrvSlot();
            comp.Time = Engine::GAPI->GetTimeSeconds();   // D3D11's RI_Time

            D3D12_CPU_DESCRIPTOR_HANDLE displayRtv = step->DstRtv;
            const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_BackbufferResolution.x ), static_cast<float>( m_BackbufferResolution.y ), 0.0f, 1.0f };
            const D3D12_RECT     sc = { 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y };
            cmdList.RSSetViewports( 1, &vp );
            cmdList.RSSetScissorRects( 1, &sc );
            cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
            cmdList.IASetVertexBuffers( 0, 0, nullptr );
            if ( distanceView ) {
                ViewConsts consts = view;
                consts.BlurIndex = *blurVSrvSlot;
                consts.SceneIndex = step->SrcSrvSlot;
                cmdList.SetGraphicsRootSignature( m_Pipelines.Underwater.ViewRootSig.Get() );
                cmdList.SetPipelineState( m_Pipelines.Underwater.ViewPSO.Get() );
                cmdList.SetGraphicsRoot32BitConstants( 0, 28, &consts, 0 );
                cmdList.SetGraphicsRootConstantBufferView( 1, m_ShadowCBGpu[m_FrameIndex] );
            } else {
                cmdList.SetGraphicsRootSignature( m_Pipelines.Underwater.CompositeRootSig.Get() );
                cmdList.SetPipelineState( m_Pipelines.Underwater.CompositePSO.Get() );
                cmdList.SetGraphicsRoot32BitConstants( 0, 4, &comp, 0 );
            }
            cmdList.OMSetRenderTargets( 1, &displayRtv, FALSE, nullptr );
            cmdList.DrawInstanced( 3, 1, 0, 0 );

            // Source scratch back to RENDER_TARGET. The blur pair needs no explicit reset -
            // D3D12RenderTarget::State is caller-maintained and self-correcting.
            EndDisplayChainStep( cmdList );
            };
        } );
}
