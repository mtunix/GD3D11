#ifndef WATER_WAVES_HLSL
#define WATER_WAVES_HLSL
// Wave normals and the geometry reflection ray, shared by ShadeWater and the D3D12 ray-traced reflection pass
// (WaterRT.hlsl), which must trace exactly the ray the pixel shader later looks up. The includer defines
// WaterDistortion( float2 uv ) and what RiverField.hlsl asks for.

#include "RiverField.hlsl"

static const float3 WATER_UP = float3( 0.0f, 1.0f, 0.0f );

static const float DIST_SMALL_SPEED  = -0.01f;
static const float DIST_SMALL_AMOUNT = 0.01f;
static const float DIST_SMALL_SCALE  = 0.3f;
static const float DIST_BIG_SCALE    = 0.1f;
static const float DIST_BIG_SPEED    = -0.005f;
static const float DIST_RIPPLE_SCALE = 0.95f;   // rivers only
static const float RIVER_TEXTURE_SCALE = 0.5f;  // of a river's water texture: a 20 m tile

float WaterSmootherStep01( float t )
{
    t = saturate( t );
    return t * t * t * ( t * ( t * 6.0f - 15.0f ) + 10.0f );
}

// Large-scale wave distortion in [-1, 1]; worldTexCoord = worldPos.xz / 1000
float3 WaterBigDistortion( float2 worldTexCoord, float time )
{
    float3 d = WaterDistortion( worldTexCoord * DIST_BIG_SCALE + time * DIST_BIG_SPEED ) * 2 - 1;
    d += WaterDistortion( worldTexCoord * float2( -1, 0.7 ) * DIST_BIG_SCALE + time * DIST_BIG_SPEED * 1.2 ) * 2 - 1;
    return d * 0.5f;
}

// Where the two drifting copies of a wave texture are looked up on a river; scale as DIST_*_SCALE
float2 WaterDriftUV0( WaterDrift drift, float2 worldTexCoord, float scale ) { return ( worldTexCoord - drift.back0 / 1000.0f ) * scale + drift.jump0; }
float2 WaterDriftUV1( WaterDrift drift, float2 worldTexCoord, float scale ) { return ( worldTexCoord - drift.back1 / 1000.0f ) * scale + drift.jump1; }

// Their mix in [-1, 1], as strong as the still water's two layers and rougher where the river is fast
float3 WaterDriftMix( WaterDrift drift, float3 copy0, float3 copy1 )
{
    float3 mixed = copy0 * drift.weight0 + copy1 * drift.weight1;
    mixed.xy *= drift.contrast * 0.72f * drift.chop;
    return mixed;
}

float3 WaterDriftWaves( WaterDrift drift, float2 worldTexCoord, float scale )
{
    return WaterDriftMix( drift, WaterDistortion( WaterDriftUV0( drift, worldTexCoord, scale ) ) * 2 - 1,
                                 WaterDistortion( WaterDriftUV1( drift, worldTexCoord, scale ) ) * 2 - 1 );
}

float3 WaterWaveNormal( float3 distortion ) { return normalize( distortion.xzy * float3( 1, 10, 1 ) ); }

// The ray SSR and ray tracing follow: the big waves, flattened toward the horizon
float3 WaterGeometryReflectionDir( float3 viewDirection, float3 wavesFres, float surfaceViewDistance )
{
    float normalSmooth = 0.34f + 0.18f * WaterSmootherStep01( ( surfaceViewDistance - 1500.0f ) / 12000.0f );
    return reflect( viewDirection, normalize( lerp( wavesFres, WATER_UP, normalSmooth ) ) );
}

#endif // WATER_WAVES_HLSL
