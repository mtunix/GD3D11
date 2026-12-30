#ifndef D3D12_SHORE_WETNESS_HLSL
#define D3D12_SHORE_WETNESS_HLSL
// Ground, rocks and piers are dark and glossy where the water has just been. Needs ShadowCB's shore block and `smp`.

#include "../../include/WaterFoamNoise.hlsl"

// Before the weather, so snow covers it. Changes albedo and roughness in place.
void ApplyShoreWetness( float3 wpos, inout float3 albedo, inout float3 orm )
{
    [branch] if ( ShoreLineIndex == 0 ) return;
    const float2 uv = ( wpos.xz - ShoreLineMapping.xy ) * ShoreLineMapping.zw;
    [branch] if ( any( uv < 0.0 ) || any( uv > 1.0 ) ) return;
    Texture2D shoreLine = GD_HEAP( ShoreLineIndex - 1 );
    const float3 shore = shoreLine.SampleLevel( smp, uv, 0 ).xyz;   // ShoreField.cpp: water height in two parts, signed distance
    const float height = wpos.y - ( shore.x + shore.y );
    [branch] if ( height > 90.0 || height < -70.0 || shore.z < -400.0 ) return;

    // How high and how far inland the splashes reach differs along the shore
    const float stretch = WaterFoamNoise( wpos.xz / 420.0 );
    const float reach = 14.0 + 42.0 * stretch + 18.0 * WaterFoamNoise( wpos.xz / 95.0 );
    float wet = 1.0 - smoothstep( reach * 0.35, reach, height );
    const float inland = lerp( 140.0, 360.0, stretch );
    wet *= 1.0 - smoothstep( 0.2 * inland, inland, -shore.z );
    wet *= smoothstep( -70.0, -5.0, height );   // below the surface the water's own colour takes over
    // Dry land below the level of water nearby is not under it
    wet *= lerp( 1.0, smoothstep( -200.0, 0.0, shore.z ), saturate( -height / 40.0 ) );
    wet *= ShoreWetness;

    const float lum = dot( albedo, 0.3333 );
    // Wet ground is darker and a little richer; in the rain ApplyWetAlbedo darkens it further
    albedo = lerp( albedo, max( lerp( lum.xxx, albedo, 1.15 ), 0.0 ) * lerp( 0.42, 0.56, SceneWetness ), wet );
    orm.g = lerp( orm.g, min( orm.g, 0.55 ), wet * smoothstep( 0.0, 12.0, height ) );
}
#endif
