#ifndef COLOR_LOOK_HLSL
#define COLOR_LOOK_HLSL
// The player's color look for the 3D scene, shared by PS_PFX_HDR and PS_PFX_ColorLook (D3D11) and Tonemap (D3D12/Vulkan).
// Neutral at look = ( 0, 1, 0, 0 ): x warmth -1..1, y saturation 0..2, z contrast -1..1, w vignette 0..1.

// On the linear, tone-mapped colour
float3 ColorLookLinear( float3 c, float2 uv, float4 look )
{
    const float3 lumaWeights = float3( 0.2126f, 0.7152f, 0.0722f );
    // Warmer or colder white, at the same luminance
    float3 white = exp2( float3( 0.30f, 0.02f, -0.45f ) * look.x );
    c *= white / dot( white, lumaWeights );
    c = max( lerp( dot( c, lumaWeights ).xxx, c, look.y ), 0.0f );
    // Follows the picture's shape: 0 in the middle, 1 in the corners
    float2 d = uv * 2.0f - 1.0f;
    float corner = smoothstep( 0.15f, 1.0f, dot( d, d ) * 0.5f );
    return c * ( 1.0f - 0.75f * look.w * corner );
}

// On the display-encoded colour: an S-curve that leaves black, white and a mid-dark grey where they are
float3 ColorLookContrast( float3 c, float4 look )
{
    const float pivot = 0.4f;
    float3 x = saturate( c );
    float power = exp2( look.z * 0.8f );
    float3 low = pivot * pow( x / pivot, power );
    float3 high = 1.0f - ( 1.0f - pivot ) * pow( ( 1.0f - x ) / ( 1.0f - pivot ), power );
    return float3( x.r < pivot ? low.r : high.r, x.g < pivot ? low.g : high.g, x.b < pivot ? low.b : high.b );
}

// Both on a display-encoded colour (gamma 2.2)
float3 ColorLookDisplay( float3 c, float2 uv, float4 look )
{
    const float3 lin = ColorLookLinear( pow( saturate( c ), 2.2f ), uv, look );
    return ColorLookContrast( pow( saturate( lin ), 1.0f / 2.2f ), look );
}
#endif // COLOR_LOOK_HLSL
