#ifndef D3D12_VOBWIND_HLSL
#define D3D12_VOBWIND_HLSL
// Wind sway of instanced VOBs (flags/foliage), shared by Vob.hlsl (from its WindCB) and VisGBuffer.hlsl (which
// rebuilds the swayed triangle of a pixel, with the per-visual heights from the draw command).
#include "Wind.hlsl"

struct VobWindParams
{
    float3 Dir;
    float3 PlayerPos;
    float  MinHeight;   // the visual's bbox, the sway's height mask
    float  MaxHeight;
    float  Sway;        // sway strength of this instance, the frame's weather and the gust it stands in included
    float  Lean;
    float  Flutter;
    float  Size;
};

// One gust value per instance, taken at its origin. gustOffset/gustPower: WindCB, packed by UpdateWindAnimation.
VobWindParams MakeVobWind( float3 dir, float3 playerPos, float2 heights, uint gustOffset, uint gustPower, float2 iwind, float3x4 iworld )
{
    VobWindParams w;
    w.Dir = dir;
    w.PlayerPos = playerPos;
    w.MinHeight = heights.x;
    w.MaxHeight = heights.y;
    const GustPower power = UnpackGustPower( gustPower );
    w.Sway = iwind.x * power.Strength;
    w.Lean = 0;
    w.Flutter = 0;
    w.Size = 1;
    if ( iwind.x > 0 && power.Amount > 0 )
    {
        const float2 offset = float2( gustOffset & 0xFFFFu, gustOffset >> 16 ) * ( kGustPeriod / 65536.0 );
        const float height = max( w.MaxHeight - w.MinHeight, 0.001 );
        w.Size = GustSize( height, power );
        const float g = GustOnSize( GustField( iworld._14, iworld._34, offset.x, offset.y ), w.Size );
        w.Sway = GustSway( iwind.x, power, g, w.Size );
        w.Lean = GustLean( iwind.x, power, g, height, w.Size );
        w.Flutter = saturate( power.Amount * g );
    }
    return w;
}

float3 VobWindDisplaceEx( float3 pos, float2 iwind, float3x4 iworld, float time, bool smooth, VobWindParams w )
{
    float3 localPos = pos;

    // "Hero moves the bushes": push away from the player, height-masked + distance-falloff. Always evaluated at
    // the CURRENT player position even when `time` is WindPrevGlobalTime (no previous-frame player position is
    // tracked) — see VSDepthGBuf for why that's an acceptable, much smaller error than dropping tree sway motion.
    if ( iwind.y > 0 )
        localPos += ApplyHeroInfluenceEx( w.PlayerPos, localPos, w.MinHeight, w.MaxHeight, iworld, smooth );

    // Tree/flag/leaf sway.
    if ( iwind.x > 0 )
    {
        float heightRange = max( w.MaxHeight - w.MinHeight, 0.001 );
        float heightNorm  = saturate( ( pos.y - w.MinHeight ) / heightRange );
        localPos += ApplyTreeWindEx( pos, normalize( w.Dir ), heightNorm, time, iworld, w.MaxHeight, w.Sway, w.Lean, w.Flutter, w.Size, smooth );
    }

    return localPos;
}

float3 VobWindDisplace( float3 pos, float2 iwind, float3x4 iworld, float time, VobWindParams w )
{
    return VobWindDisplaceEx( pos, iwind, iworld, time, false, w );
}

// Object-space normal of the swayed surface: finite differences of the displacement field along an orthonormal
// tangent pair (no neighbour vertices needed). Probes use the smooth field (no per-vertex noise terms), eps in
// object units (~cm): <= 1/4 of the narrowest smooth feature (hero mask, 0.02 * bbox height) yet far above fp32 noise.
static const float kWindNormalEps = 0.25f;
float3 VobWindNormal( float3 pos, float3 nrm, float2 iwind, float3x4 iworld, float time, VobWindParams w )
{
    if ( iwind.x <= 0 && iwind.y <= 0 )
        return nrm;
    if ( dot( nrm, nrm ) < 1e-8 )
        return nrm;
    // Duff et al. branchless orthonormal basis
    const float sgn = nrm.z >= 0 ? 1.0 : -1.0;
    const float a = -1.0 / ( sgn + nrm.z );
    const float b = nrm.x * nrm.y * a;
    const float3 T = float3( 1.0 + sgn * nrm.x * nrm.x * a, sgn * b, -sgn * nrm.x );
    const float3 B = float3( b, sgn + nrm.y * nrm.y * a, -nrm.y );
    const float3 d0 = VobWindDisplaceEx( pos, iwind, iworld, time, true, w );
    const float3 dT = VobWindDisplaceEx( pos + kWindNormalEps * T, iwind, iworld, time, true, w ) - ( pos + kWindNormalEps * T ) - ( d0 - pos );
    const float3 dB = VobWindDisplaceEx( pos + kWindNormalEps * B, iwind, iworld, time, true, w ) - ( pos + kWindNormalEps * B ) - ( d0 - pos );
    float3 n = cross( T + dT * ( 1.0 / kWindNormalEps ), B + dB * ( 1.0 / kWindNormalEps ) );
    const float l2 = dot( n, n );
    if ( l2 < 1e-12 )
        return nrm;
    n *= rsqrt( l2 );
    return dot( n, nrm ) < 0 ? -n : n;
}

#endif // D3D12_VOBWIND_HLSL
