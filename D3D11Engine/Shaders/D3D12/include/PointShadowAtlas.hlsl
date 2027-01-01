// Lookup into the point-shadow atlases, shared by the lit passes (PBRLighting.hlsl) and the volumetric light.
#ifndef D3D12_POINT_SHADOW_ATLAS_HLSL
#define D3D12_POINT_SHADOW_ATLAS_HLSL
#include "GPULightShared.h"

// A direction from a cube's centre to its texel in the tier's atlas (GPULightShared.h): page uv in xy, page in z.
// Faces follow the D3D cube convention, which D3D12PointShadows' kFaceDir/kFaceUp render. The face texel is kept
// half a texel inside its tile, so the comparison sampler's 2x2 footprint never reads a neighbouring tile.
float3 PointShadowAtlasUv( float3 dir, uint slot, uint faceSize )
{
    const float3 a = abs( dir );
    uint face;
    float ma;
    float2 st;
    if ( a.x >= a.y && a.x >= a.z ) {
        face = dir.x >= 0.0 ? 0u : 1u;
        ma = a.x;
        st = float2( dir.x >= 0.0 ? -dir.z : dir.z, -dir.y );
    } else if ( a.y >= a.z ) {
        face = dir.y >= 0.0 ? 2u : 3u;
        ma = a.y;
        st = float2( dir.x, dir.y >= 0.0 ? dir.z : -dir.z );
    } else {
        face = dir.z >= 0.0 ? 4u : 5u;
        ma = a.z;
        st = float2( dir.z >= 0.0 ? dir.x : -dir.x, -dir.y );
    }
    const float fs = (float)faceSize;
    const float2 texel = clamp( ( st / ma * 0.5 + 0.5 ) * fs, 0.5, fs - 0.5 );
    const uint perRow = (uint)kPointShadowPageSize / faceSize;
    const uint cubesPerPage = perRow * perRow / 6u;
    const uint tile = ( slot % cubesPerPage ) * 6u + face;
    const float2 px = float2( tile % perRow, tile / perRow ) * fs + texel;
    return float3( px * ( 1.0 / kPointShadowPageSize ), (float)( slot / cubesPerPage ) );
}

// The casters' constant depth bias (100 steps of the D16 atlas), applied here: the unit of a pipeline DepthBias is up
// to the driver on Vulkan (AMD's is twice D3D12's). The casters keep only the slope-scaled part (CreatePointShadow).
static const float kPointShadowCasterBias = 100.0 / 65535.0;

#endif
