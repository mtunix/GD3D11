// Value noise for foam and shorelines, both renderers
#ifndef WATER_FOAM_NOISE_HLSL
#define WATER_FOAM_NOISE_HLSL

// PCG2D (Jarzynski & Olano) in [0, 1); integer math, so every GPU and both compilers agree
float2 WaterFoamHash( int2 cell )
{
    uint2 v = asuint( cell ) * 1664525u + 1013904223u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    return float2( v >> 8u ) * ( 1.0f / 16777216.0f );
}

float WaterFoamNoise( float2 p )
{
    float2 c = floor( p );
    float2 f = p - c;
    f = f * f * ( 3.0f - 2.0f * f );
    int2 i = int2( c );
    float a = WaterFoamHash( i ).x;
    float b = WaterFoamHash( i + int2( 1, 0 ) ).x;
    float d = WaterFoamHash( i + int2( 0, 1 ) ).x;
    float e = WaterFoamHash( i + int2( 1, 1 ) ).x;
    return lerp( lerp( a, b, f.x ), lerp( d, e, f.x ), f.y );
}

#endif
