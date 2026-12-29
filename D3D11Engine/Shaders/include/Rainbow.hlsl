// Rainbow.hlsl
// ---------------------------------------------------
// The rainbow in the scattering sky after rain, drawn by both renderers' sky domes. A bow is a circle around the point
// opposite the sun: the main one 41-42 degrees from it, red outside, and a barely visible second one at 50-53 degrees with
// the colours reversed. Kept pale on purpose, to suit Gothic's muted skies.
// How strong it is (rain, sun height, setting) comes from GSky::GetRainbowStrength. Plain SM5 HLSL.
// ---------------------------------------------------
#ifndef RAINBOW_HLSL
#define RAINBOW_HLSL

// One bow: a soft ring per colour channel. Red, green and blue overlap to orange, yellow and cyan in between.
float3 RainbowRing( float angle, float3 radii, float width )
{
    const float3 d = ( angle - radii ) / width;
    return exp( -d * d );
}

// sky = sky colour, viewDir and sunDir (toward the sun) normalised. The light scales with the sky's own brightness, so
// it fits dusk and noon. A gamma-space sky (D3D11) needs 1 / 2.2 of the strength for the same contrast.
float3 ApplyRainbow( float3 sky, float3 viewDir, float3 sunDir, float strength )
{
    [branch]
    if ( strength <= 0.0f )
        return sky;

    const float angle = degrees( acos( clamp( dot( viewDir, -sunDir ), -1.0f, 1.0f ) ) );
    [branch]
    if ( angle > 60.0f )
        return sky;

    float3 bow = RainbowRing( angle, float3( 42.4f, 41.4f, 40.4f ), 0.85f );
    bow += 0.12f * RainbowRing( angle, float3( 50.4f, 51.8f, 53.2f ), 1.5f );
    bow = lerp( bow, dot( bow, 1.0f / 3.0f ), 0.25f );   // washed out by the haze

    // Strongest near the horizon, where the rain still hangs; the top of the arc dissolves into the sky
    const float fade = strength * lerp( 1.0f, 0.5f, smoothstep( 0.0f, 0.4f, viewDir.y ) );
    const float inside = 0.06f * ( 1.0f - smoothstep( 38.0f, 42.0f, angle ) ) * smoothstep( 0.0f, 40.0f, angle );

    const float luma = dot( sky, float3( 0.2126f, 0.7152f, 0.0722f ) );
    return sky * ( 1.0f + inside * fade ) + bow * ( 1.1f * luma * fade );
}

#endif
