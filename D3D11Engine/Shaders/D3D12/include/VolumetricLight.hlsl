// Lookup into the volumetric light grid (Volumetric.hlsl fills it, D3D12Volumetric.cpp drives it): the light scattered
// toward the camera by the air in front of a depth. Purely additive and not premultiplied by anything.
#ifndef D3D12_VOLUMETRIC_LIGHT_HLSL
#define D3D12_VOLUMETRIC_LIGHT_HLSL
#include "../../include/VolumetricPhase.hlsl"   // shared with D3D11

// Mirror of VolumetricFrameCB (D3D12Volumetric.cpp). Heap CBV, so no member may cross 16 bytes (HeapCheck.hlsl).
struct VolumetricFrameData {
    float2 InvViewport;      // 1 / render resolution
    float2 JitterUv;         // this frame's TAA jitter as HF_JitterOffset; the grid is unjittered
    float2 TanHalfFov;       // ndc -> view ray at z = 1
    float2 GridUvScale;      // screen uv -> grid uv (partial froxels at the right and bottom edge)
    float3 GridInvSize;      // 1 / grid size
    float  SliceScale;       // slice( z ) = log2( 1 + z * SliceScale ) * SliceCount
    float3 SunDirVS;         // toward the sun or moon, view space
    float  SliceCount;       // slices per doubling of 1 + z * SliceScale
    float3 SunLight;         // linear radiance times every gain except phase and curve; 0 = no sun term
    uint   VolumeIndex;      // SRV of the integrated grid: rgb = local lights, a = sun term 0..1
    float  PhaseForward;     // anisotropy of the forward lobe
    float  PhaseSide;        // share that scatters evenly
    float  SunCurve;         // exponent that thins the plain haze and keeps the beams
    float  GridSlices;       // number of slices
    float  SunOpenCut;       // share taken from air that is lit all the way, so beams stand out against open air
    float3 Pad;
};

// Slice boundary coordinate of a view depth: 0 at the camera, GridSlices at the grid's far end
float VolumetricSlice( float viewZ, float sliceScale, float sliceCount )
{
    return log2( 1.0 + viewZ * sliceScale ) * sliceCount;
}

// Grid coordinate of a screen position. Clamped to texel centres, so a wrapping sampler does as well.
float3 VolumetricUvw( VolumetricFrameData v, float2 uv, float slice )
{
    // Texel i holds the integral up to boundary i + 1
    const float3 uvw = float3( uv * v.GridUvScale, ( slice - 0.5 ) * v.GridInvSize.z );
    return clamp( uvw, 0.5 * v.GridInvSize, 1.0 - 0.5 * v.GridInvSize );
}

// Turns a grid sample into light along the view ray through uv (unjittered)
float3 VolumetricShade( VolumetricFrameData v, float2 uv, float4 grid )
{
    const float3 ray = float3( ( uv * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 ) ) * v.TanHalfFov, 1.0 );
    const float phase = VolumetricPhase( dot( ray, v.SunDirVS ) * rsqrt( dot( ray, ray ) ), v.PhaseForward, v.PhaseSide );
    const float lit = saturate( grid.a );
    return grid.rgb + v.SunLight * ( phase * pow( lit, v.SunCurve ) * ( 1.0 - v.SunOpenCut * lit ) );
}

VolumetricFrameData LoadVolumetricFrame( uint index )
{
    GD_HEAP_CB( VolumetricFrameData, cb, index );
    VolumetricFrameData v;
    v.InvViewport = cb.InvViewport;
    v.JitterUv = cb.JitterUv;
    v.TanHalfFov = cb.TanHalfFov;
    v.GridUvScale = cb.GridUvScale;
    v.GridInvSize = cb.GridInvSize;
    v.SliceScale = cb.SliceScale;
    v.SunDirVS = cb.SunDirVS;
    v.SliceCount = cb.SliceCount;
    v.SunLight = cb.SunLight;
    v.VolumeIndex = cb.VolumeIndex;
    v.PhaseForward = cb.PhaseForward;
    v.PhaseSide = cb.PhaseSide;
    v.SunCurve = cb.SunCurve;
    v.GridSlices = cb.GridSlices;
    v.SunOpenCut = cb.SunOpenCut;
    return v;
}

// Light in front of a surface, for everything drawn after the composite. index = TransparencyFrameData::VolumetricIndex,
// svpos = SV_Position (reversed Z, view depth = 1 / z), smp = any linear sampler, wrapping or not.
float3 VolumetricLight( uint index, float3 svpos, SamplerState smp )
{
    [branch] if ( index == 0xFFFFFFFFu ) return 0.0;
    const VolumetricFrameData v = LoadVolumetricFrame( index );
    const float2 uv = svpos.xy * v.InvViewport - v.JitterUv;
    const float slice = min( VolumetricSlice( rcp( max( svpos.z, 1e-8 ) ), v.SliceScale, v.SliceCount ), v.GridSlices );
    Texture3D<float4> grid = GD_HEAP( v.VolumeIndex );
    return VolumetricShade( v, uv, grid.SampleLevel( smp, VolumetricUvw( v, uv, slice ), 0 ) * min( slice, 1.0 ) );
}

#endif // D3D12_VOLUMETRIC_LIGHT_HLSL
