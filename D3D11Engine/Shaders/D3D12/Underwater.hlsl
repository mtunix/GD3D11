//--------------------------------------------------------------------------------------
// Underwater screen effect (D3D12) — port of D3D11GraphicsEngine::DrawUnderwaterEffects.
//
// D3D11 implements this as a call into the generic blur post-FX with a custom final-copy shader:
//     PfxRenderer->BlurTexture( HDRBackBuffer, false, 0.10f, UNDERWATER_COLOR_MOD,
//                               PShaderID::PS_PFX_UnderwaterFinal );
// which expands to three passes (D3D11PFX_Blur::RenderBlur):
//     1. quarter-res horizontal Gaussian of the frame, multiplied by the colour mod  (PS_PFX_GaussBlur)
//     2. quarter-res vertical Gaussian,                 multiplied by the colour mod (PS_PFX_GaussBlur)
//     3. full-res copy back over the frame with a time-animated UV distortion        (PS_PFX_UnderwaterFinal)
// The blue tint therefore lands TWICE — B_ColorMod is written once into the blur CB and pass 2 never
// clears it — so the effective tint is UNDERWATER_COLOR_MOD^2 = (0.25, 0.49, 1.0). That is the shipped
// D3D11 look, so it is reproduced here rather than "fixed".
//
// Divergence from D3D11: the two blur passes are compute here (they write a UAV instead of rendering a
// quarter-res viewport into a pooled RTV), which keeps the effect off the RTV heap entirely. Only the
// final composite has to be a graphics pass, because it writes the swapchain/display target — which has
// no UAV. The maths of all three passes is unchanged.
//
// Both source textures are fetched bindlessly (SM6.6 ResourceDescriptorHeap) from root constants.
//--------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------
// Pass 1+2: separable Gaussian, quarter resolution
//--------------------------------------------------------------------------------------
cbuffer UnderwaterBlurCB : register( b0 )
{
    uint   BlurSrcIndex;       // SRV heap slot of the source (pass 1: the LDR frame copy; pass 2: pass 1's output)
    uint   BlurOutIndex;       // UAV heap slot of the destination
    float2 BlurTexelStep;      // (1/w, 0) horizontal, (0, 1/h) vertical — in DESTINATION (quarter-res) texels
    float4 BlurColorMod;       // UNDERWATER_COLOR_MOD, applied by both passes (see the file header)
    float2 BlurOutRes;         // destination size in texels
    float  BlurSize;           // D3D11's `scale` argument, 0.10 for the underwater call
    float  BlurPad;
};

SamplerState smpLinearClamp : register( s0 );

// Verbatim from Shaders/GaussBlur.h (DoBlurPass) — the same 13-tap kernel and weights the D3D11 blur uses.
static const float GAUSS_PixelKernel[13] =
{
    -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 6
};

static const float GAUSS_BlurWeights[13] =
{
    0.0048748912161282396,
    0.0146449825619271,
    0.03602084467215462,
    0.072537073483924,
    0.11959341596728278,
    0.16143422587153644,
    0.1784124116152771,
    0.16143422587153644,
    0.11959341596728278,
    0.072537073483924,
    0.03602084467215462,
    0.0146449825619271,
    0.0048748912161282396,
};

[numthreads( 8, 8, 1 )]
void CSBlur( uint3 tid : SV_DispatchThreadID )
{
    if ( any( tid.xy >= (uint2)BlurOutRes ) ) return;

    Texture2D<float4>   src = GD_HEAP( BlurSrcIndex );
    RWTexture2D<float4> dst = GD_HEAP( BlurOutIndex );

    // Pass 1's source is the FULL-res frame while the step is a QUARTER-res texel: that is D3D11's downscale,
    // which renders into a quarter-res viewport with the same 0..1 UVs and a quarter-res B_PixelSize.
    const float2 uv = ( tid.xy + 0.5f ) / BlurOutRes;

    float4 c = 0;
    [unroll] for ( int i = 0; i < 13; ++i )
    {
        const float2 t = uv + GAUSS_PixelKernel[i] * BlurTexelStep * BlurSize;
        c += src.SampleLevel( smpLinearClamp, saturate( t ), 0 ) * GAUSS_BlurWeights[i];
    }

    dst[tid.xy] = c * BlurColorMod;
}

//--------------------------------------------------------------------------------------
// Pass 3: full-res composite — port of PS_PFX_UnderwaterFinal.hlsl
//--------------------------------------------------------------------------------------
cbuffer UnderwaterCompositeCB : register( b0 )
{
    uint  CompBlurIndex;         // SRV heap slot of the pass-2 (blurred, tinted) quarter-res image
    uint  CompDistortionIndex;   // SRV heap slot of distortion2.dds (falls back to the 1x1 white texture)
    float CompTime;              // RI_Time — GothicAPI::GetTimeSeconds()
    float CompPad;
};

SamplerState smpCompClamp : register( s0 );
SamplerState smpCompWrap  : register( s1 );   // the distortion UVs grow without bound with time — must wrap

struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    o.uv  = float2( ( vid << 1 ) & 2, vid & 2 );          // (0,0)(2,0)(0,2) — one triangle covering the screen
    o.pos = float4( o.uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

float4 PSComposite( VS_OUT i ) : SV_TARGET
{
    Texture2D<float4> blurred    = GD_HEAP( CompBlurIndex );
    Texture2D<float4> distortion = GD_HEAP( CompDistortionIndex );

    float2 uv = i.uv;

    // NOTE: D3D11's PS_PFX_UnderwaterFinal reads this "depth" out of TX_Distortion, not out of TX_Depth (which
    // it binds at t3 and then never samples). Since the value lands in [0,1] and is divided by 500 below, the
    // un-distortion lerp it drives is a ~0.2% effect, i.e. effectively inert. Mirrored as-is: substituting the
    // real depth buffer here would visibly change the effect away from the shipped D3D11 look.
    const float depth = distortion.Sample( smpCompWrap, uv ).r;

    // Two distortion vectors, scrolled at different rates and scales.
    uv += ( distortion.Sample( smpCompWrap, 0.2f * i.uv + CompTime * 0.005f ).xy * 2 - 1 ) * 0.004f;
    uv += ( distortion.Sample( smpCompWrap, 0.1f * i.uv * float2( -0.7f, 0.8f ) + CompTime * 0.01f ).xy * 2 - 1 ) * 0.006f;

    uv = saturate( uv );
    uv = lerp( uv, i.uv, depth / 500.0f );

    return float4( blurred.Sample( smpCompClamp, uv ).rgb, 1.0f );
}

//--------------------------------------------------------------------------------------
// Pass 3 with RendererSettings.UnderwaterView > 0 (no D3D11 counterpart): the water swallows light with distance.
// The blur passes run untinted then. Colours arrive tonemapped and sRGB-encoded (HDR output: above 1).
//--------------------------------------------------------------------------------------
#include "../include/SceneColorDither.hlsl"   // SceneDitherNoise
#include "include/ForwardPlusTypes.hlsl"   // NUM_CSM_CASCADES for ShadowCB
#define SHADOWCB_REGISTER b3               // only its rain camera
#include "include/ShadowCB.hlsl"

SamplerState SS_PointClamp : register( s2 );
#include "include/ViewerSkyVisibility.hlsl"
#include "include/UnderwaterOptics.hlsl"

cbuffer UnderwaterViewCB : register( b0 )
{
    uint   ViewBlurIndex;         // the blurred quarter-res image
    uint   ViewDistortionIndex;   // as CompDistortionIndex
    uint   ViewSceneIndex;        // the sharp finished image
    uint   ViewDepthIndex;        // scene depth at render resolution, reversed-Z (1 / view depth)
    // World-space ray through a pixel at view depth 1 = ndc.x * Right + ndc.y * Up + Forward
    float3 ViewRayRight;    float ViewTime;
    float3 ViewRayUp;       float ViewStrength;       // RendererSettings.UnderwaterView
    float3 ViewRayForward;  float ViewOutdoor;        // 0 in indoor worlds
    float3 ViewCameraPos;   float ViewCaustics;       // strength of the light ripples on the bottom, 0 without sun
    float3 ViewScatter;     float ViewClarity;        // linear colour of deep water under open sky now; 1 = clear tropical sea
    float2 ViewJitter;                                // the projection jitter the depth was drawn with, in UV
    float2 ViewSunSlope;                              // sun direction xz / y
};

static const float3 VIEW_CLASSIC_TINT = float3( 0.25f, 0.49f, 1.0f );   // UNDERWATER_COLOR_MOD squared (file header)
// Upward rays usually end at the surface. Where its mesh has no underside they cross at most this much water, vertically
static const float  VIEW_MAX_COLUMN = 600.0f;

float3 SrgbToLinear( float3 c ) { return select( c <= 0.04045f, c / 12.92f, pow( ( c + 0.055f ) / 1.055f, 2.4f ) ); }
float3 LinearToSrgb( float3 c ) { return select( c <= 0.0031308f, c * 12.92f, 1.055f * pow( c, 1.0f / 2.4f ) - 0.055f ); }

// Distance to the nearest of the drifting points of a jittered grid; largest on the web between the cells.
// The four nearest cells are enough while the points stay within 0.25 of their centres.
float ViewCellDistance( float2 p, float time )
{
    const float2 cell = floor( p - 0.5f );
    float nearest = 4.0f;
    [unroll] for ( int y = 0; y <= 1; ++y )
        [unroll] for ( int x = 0; x <= 1; ++x )
        {
            const float2 c = cell + float2( x, y );
            float3 h = frac( c.xyx * float3( 0.1031f, 0.1030f, 0.0973f ) );
            h += dot( h, h.yzx + 33.33f );
            const float2 d = c + 0.5f + 0.25f * sin( time + 6.2831853f * frac( ( h.xx + h.yz ) * h.zy ) ) - p;
            nearest = min( nearest, dot( d, d ) );
        }
    return sqrt( nearest );
}

// Sunlight focused by the waves: the webs of two layers where they meet. Averages about 1.
float ViewCausticWeb( float2 p, float time )
{
    p += 0.18f * sin( p.yx * 2.3f + float2( time, -time ) * 0.7f );   // bends the cells' straight edges
    const float web = min( ViewCellDistance( p, time ),
        ViewCellDistance( p * 0.83f + float2( 7.3f, 2.9f ) + time * 0.06f, time * 1.17f ) );
    return min( 0.74f + 12.5f * web * web * web * web, 3.5f );
}

// Light shafts under the waves: the sunlight's pattern is the same all along the sun's direction, so slices through it at
// a few distances show as streaks toward the sun. Averages about 1.
float ViewShafts( float3 dir, float dist, float time )
{
    float light = 0.0f, weight = 1e-3f;
    [unroll] for ( uint i = 0; i < 4; ++i )
    {
        const float at = 180.0f * exp2( (float)i );
        const float3 pos = ViewCameraPos + dir * at;
        const float cell = ViewCellDistance( ( pos.xz - ViewSunSlope * pos.y ) / ( 90.0f + 50.0f * i ) + 11.3f * i, time );
        const float w = smoothstep( at * 0.7f, at * 1.3f, dist );
        light += w * min( 0.45f + 4.5f * cell * cell * cell, 2.5f );
        weight += w;
    }
    return lerp( 1.0f, light / weight, saturate( weight ) );
}

struct VIEW_VS_OUT
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
    nointerpolation float skyVis : TEXCOORD1;   // the same for the whole frame
};

VIEW_VS_OUT VSView( uint vid : SV_VertexID )
{
    const VS_OUT tri = VSFullscreen( vid );
    VIEW_VS_OUT o;
    o.pos = tri.pos;
    o.uv = tri.uv;
    o.skyVis = ViewOutdoor * FogViewerSkyVisibility( ViewCameraPos );
    return o;
}

// Reversed-Z to view depth, up to where the water has swallowed everything
float4 ViewDepthOf( float4 raw ) { return min( rcp( max( raw, 1e-6f ) ), 16000.0f ); }

float3 ViewRay( float2 uv )
{
    const float2 ndc = uv * float2( 2.0f, -2.0f ) + float2( -1.0f, 1.0f );
    return ndc.x * ViewRayRight + ndc.y * ViewRayUp + ViewRayForward;
}

// How much the surface through a 2x2 quad of view depths faces up. Of each axis the flatter side counts, so that
// an edge crossing the quad does not tilt it.
float ViewFacingUp( float4 quad, float2 corner, float2 depthSize )
{
    const float3 ray = ViewRay( ( corner + 0.5f ) / depthSize - ViewJitter );
    const float3 stepX = ViewRayRight * ( 2.0f / depthSize.x );
    const float3 stepY = ViewRayUp * ( -2.0f / depthSize.y );
    const float3 p00 = ray * quad.w, p10 = ( ray + stepX ) * quad.z;
    const float3 p01 = ( ray + stepY ) * quad.x, p11 = ( ray + stepX + stepY ) * quad.y;
    const float3 alongX = abs( quad.z - quad.w ) < abs( quad.y - quad.x ) ? p10 - p00 : p11 - p01;
    const float3 alongY = abs( quad.x - quad.w ) < abs( quad.y - quad.z ) ? p01 - p00 : p11 - p10;
    const float3 n = cross( alongX, alongY );
    return -sign( dot( n, ray ) ) * n.y / max( length( n ), 1e-6f );   // turned toward the eye
}

// Slow swaying of the sharp image, in UV. Smooth waves: distortion2.dds is too noisy, its texels tear fine detail apart.
float2 ViewWobble( float2 uv, float time )
{
    const float2 p = uv * float2( length( ViewRayRight ) / length( ViewRayUp ), 1.0f );
    const float2 bend = 1.2f * sin( p.yx * float2( 5.3f, 4.1f ) + time * float2( 0.55f, -0.45f ) );
    const float2 w = sin( p.yx * float2( 13.0f, 11.0f ) + bend + time * float2( 1.1f, 0.9f ) )
        + 0.45f * sin( p.xy * float2( 9.0f, 7.0f ) + p.yx * float2( 24.0f, 21.0f ) - bend + time * float2( -1.7f, 1.4f ) );
    return w * float2( 0.0030f, 0.0040f );
}

// The blurred image, equally soft on screen at every resolution: its own blur is about 2 pixels wide, 0.0022 of the
// height at 900p, and less on larger screens.
float3 ViewSoft( Texture2D<float4> blurred, float2 uv )
{
    float2 size;
    blurred.GetDimensions( size.x, size.y );
    const float own = 0.5f / size.y;   // half a quarter-res texel
    const float2 r = sqrt( max( 0.0022f * 0.0022f - own * own, 0.0f ) ) * float2( size.y / size.x, 1.0f );
    return 0.25f * ( blurred.SampleLevel( smpCompClamp, uv + r, 0 ).rgb + blurred.SampleLevel( smpCompClamp, uv - r, 0 ).rgb
        + blurred.SampleLevel( smpCompClamp, uv + float2( r.x, -r.y ), 0 ).rgb
        + blurred.SampleLevel( smpCompClamp, uv + float2( -r.x, r.y ), 0 ).rgb );
}

float4 PSView( VIEW_VS_OUT i ) : SV_TARGET
{
    Texture2D<float4> blurred    = GD_HEAP( ViewBlurIndex );
    Texture2D<float4> scene      = GD_HEAP( ViewSceneIndex );
    Texture2D<float>  depthTex   = GD_HEAP( ViewDepthIndex );

    // Weaker where there is little water in front of the surface
    const float2 wobble = ViewWobble( i.uv, ViewTime );
    const float straightDepth = ViewDepthOf( depthTex.SampleLevel( SS_PointClamp, i.uv + ViewJitter, 0 ) ).x;
    const float2 uv = saturate( i.uv + wobble * saturate( straightDepth / 400.0f ) );

    // Bilinear over distances, not depths: depths would pull the near side of an edge over the far one as a bright rim
    float2 depthSize;
    depthTex.GetDimensions( depthSize.x, depthSize.y );
    const float2 texel = ( uv + ViewJitter ) * depthSize - 0.5f;
    const float2 corner = floor( texel );
    const float2 f = texel - corner;
    // Gather order: (-,+) (+,+) (+,-) (-,-)
    const float4 quad = ViewDepthOf( depthTex.GatherRed( SS_PointClamp, ( corner + 1.0f ) / depthSize ) );
    const float viewDepth = lerp( lerp( quad.w, quad.z, f.x ), lerp( quad.x, quad.y, f.x ), f.y );

    const float3 ray = ViewRay( uv );
    const float rayLength = length( ray );
    const float up = ray.y / rayLength;
    const float dist = min( rayLength * viewDepth, VIEW_MAX_COLUMN / max( up, 1e-3f ) );

    // Water softens everything but what is right in front of the eye. Less so around 15 m, where items are only a few
    // pixels large, then more and more
    const float softness = max( 0.75f * saturate( dist / 200.0f ) * lerp( 1.0f, 0.4f, smoothstep( 300.0f, 1500.0f, dist ) ),
        0.85f * smoothstep( 600.0f, 4000.0f, dist ) );
    float3 color = SrgbToLinear( max( lerp( scene.SampleLevel( smpCompClamp, uv, 0 ).rgb, ViewSoft( blurred, uv ),
        softness ), 0.0f ) );

    // Light ripples: on what faces up, not far above the eye, under open sky; carried along the sun's direction
    const float3 fromEye = ray * ( dist / rayLength );
    const float fade = saturate( 1.0f - dist / 2500.0f );
    float ripples = ViewCaustics * fade * fade * saturate( 1.0f - fromEye.y / 300.0f );
    [branch] if ( ripples > 0.01f )
    {
        const float3 pos = ViewCameraPos + fromEye;
        ripples *= smoothstep( 0.2f, 0.8f, ViewFacingUp( quad, corner, depthSize ) ) * SkyOpenAt( pos );
        [branch] if ( ripples > 0.01f )
            color *= max( 1.0f + 1.8f * ripples * ( ViewCausticWeb( ( pos.xz - ViewSunSlope * pos.y ) / 70.0f, ViewTime * 0.9f ) - 1.0f ), 0.4f );
    }

    // Beer-Lambert, plus the daylight scattered in along the way, more of it from above
    float3 scatter = UnderwaterScatter( ViewScatter, up ) * lerp( 0.1f, 1.0f, i.skyVis );
    const float shafts = ViewCaustics * i.skyVis;
    [branch] if ( shafts > 0.01f )
        scatter *= lerp( 1.0f, ViewShafts( ray / rayLength, dist, ViewTime * 0.5f ), 0.7f * shafts );
    // Close things would look as clear as in air: up to 3 m more water for them, none from 10 m on, where items get hard to see
    const float veil = 350.0f * ( 1.0f - exp( -dist / 150.0f ) ) * ( 1.0f - smoothstep( 300.0f, 1000.0f, dist ) );
    color = LinearToSrgb( UnderwaterFog( color, scatter, dist + veil, ViewClarity ) );

    [branch] if ( ViewStrength < 1.0f )
    {
        // PSComposite's image
        Texture2D<float4> distortion = GD_HEAP( ViewDistortionIndex );
        float2 shift = ( distortion.SampleLevel( smpCompWrap, 0.2f * i.uv + ViewTime * 0.005f, 0 ).xy * 2 - 1 ) * 0.004f;
        shift += ( distortion.SampleLevel( smpCompWrap, 0.1f * i.uv * float2( -0.7f, 0.8f ) + ViewTime * 0.01f, 0 ).xy * 2 - 1 ) * 0.006f;
        const float3 classic = blurred.SampleLevel( smpCompClamp, saturate( i.uv + shift ), 0 ).rgb * VIEW_CLASSIC_TINT;
        color = lerp( classic, color, ViewStrength );
    }
    // The dark, smooth water bands in 8 bits
    return float4( color + ( SceneDitherNoise( uint2( i.pos.xy ) ) - 0.5f ) / 255.0f, 1.0f );
}
