// Keeps the sun or a weapon trail, many times white, from flooding the picture with bloom. Both renderers.
#ifndef BLOOM_LIMIT_HLSL
#define BLOOM_LIMIT_HLSL

// Glow up to the start stays as it is and then levels off toward the ceiling
static const float kGlowStart = 0.6f, kGlowCeiling = 1.25f;
float LimitGlow( float glow )
{
    const float range = kGlowCeiling - kGlowStart;
    return glow <= kGlowStart ? glow : kGlowCeiling - range * exp( ( kGlowStart - glow ) / range );
}

// The finished bloom: every level of the pyramid adds its share, so wide bright areas pile up again
float3 LimitGlowColor( float3 glow )
{
    const float peak = max( glow.r, max( glow.g, glow.b ) );
    return glow * ( LimitGlow( peak ) / max( peak, 1e-5f ) );
}
#endif
