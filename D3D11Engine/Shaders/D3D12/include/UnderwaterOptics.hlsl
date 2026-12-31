#ifndef UNDERWATER_OPTICS_HLSL
#define UNDERWATER_OPTICS_HLSL
// Light through water for the diving view, shared by the screen pass (Underwater.hlsl) and the surface (Water.hlsl).

// Per world unit: GetOceanOptics' coastal day water seen from below (Shaders/include/WaterShading.hlsl), halved so that
// items on the bottom show at least as well as through the classic blur, 15 m away and at night too
static const float3 UNDERWATER_ABSORPTION = float3( 0.0031f, 0.00165f, 0.00108f ) * 0.29f;
static const float3 UNDERWATER_ABSORPTION_CLEAR = float3( 0.0024f, 0.00115f, 0.00062f ) * 0.29f;

float3 UnderwaterFog( float3 color, float3 scatter, float dist, float clarity )
{
    return lerp( scatter, color, exp( -lerp( UNDERWATER_ABSORPTION, UNDERWATER_ABSORPTION_CLEAR, clarity ) * dist ) );
}

// Deep water is brighter toward the surface; up = vertical part of the view direction
float3 UnderwaterScatter( float3 scatter, float up ) { return scatter * lerp( 0.35f, 1.65f, smoothstep( -1.0f, 1.0f, up ) ); }

#endif
