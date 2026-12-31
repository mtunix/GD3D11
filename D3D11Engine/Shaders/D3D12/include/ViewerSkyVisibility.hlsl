// Sky visibility at the viewer, shared by HeightFog.hlsl, Underwater.hlsl and Water.hlsl.
// Needs ShadowCB or its RainShadowIndex and RainViewProj and a point-clamp sampler SS_PointClamp.
#ifndef VIEWER_SKY_VISIBILITY_HLSL
#define VIEWER_SKY_VISIBILITY_HLSL

// 1 = p lies under open sky, 0 = roofed, soft at the border. No comparison sampler here, so the compare is by hand.
float FogOpenAt( Texture2D occMap, float2 texel, float3 p, float zPerWorld )
{
    float4 clip = mul( float4( p, 1.0 ), RainViewProj );
    float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv > 1.0 ) || clip.z < 0.0 || clip.z > 1.0 ) return 1.0;
    // normal-Z occluder depth: open where the point lies at or in front of the nearest caster. Bilinear PCF by hand.
    float4 occ = occMap.GatherRed( SS_PointClamp, uv );   // (-,+) (+,+) (+,-) (-,-) texel order
    float4 open = step( clip.z - 30.0 * zPerWorld, occ );
    float2 f = frac( uv / texel - 0.5 );
    return lerp( lerp( open.w, open.z, f.x ), lerp( open.x, open.y, f.x ), f.y );
}

// How open the viewer's surroundings are: the camera and a ring around it, so that walking through a doorway
// fades over a few metres. 1 = open sky or no map.
float FogViewerSkyVisibility( float3 cameraPos )
{
    [branch]
    if ( RainShadowIndex == 0xFFFFFFFFu ) return 1.0;
    Texture2D occMap = GD_HEAP( RainShadowIndex );
    float w, h;
    occMap.GetDimensions( w, h );
    const float2 texel = float2( 1.0 / w, 1.0 / h );
    const float zPerWorld = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );

    float open = FogOpenAt( occMap, texel, cameraPos, zPerWorld );
    [unroll]
    for ( uint d = 0; d < 8; ++d )
    {
        float a = d * ( 3.14159265 / 4.0 );
        open += FogOpenAt( occMap, texel, cameraPos + float3( cos( a ), 0.0, sin( a ) ) * 300.0, zPerWorld );
    }
    return open / 9.0;
}

// 1 = open sky above p or no map, 0 = roofed
float SkyOpenAt( float3 p )
{
    [branch]
    if ( RainShadowIndex == 0xFFFFFFFFu ) return 1.0;
    Texture2D occMap = GD_HEAP( RainShadowIndex );
    float w, h;
    occMap.GetDimensions( w, h );
    return FogOpenAt( occMap, float2( 1.0 / w, 1.0 / h ), p, length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) ) );
}

#endif
