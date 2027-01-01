// Phase function of the volumetric light, shared by D3D11 (PS_PFX_VolumetricLight.hlsl) and D3D12/Vulkan
// (D3D12/include/VolumetricLight.hlsl).
#ifndef VOLUMETRIC_PHASE_HLSL
#define VOLUMETRIC_PHASE_HLSL

// Forward lobe plus an even share, normalised so that an even medium is 1 (not 1 / 4 pi)
float VolumetricPhase( float cosSun, float g, float side )
{
    const float g2 = g * g;
    const float forward = ( 1.0 - g2 ) / pow( max( 1.0 + g2 - 2.0 * g * cosSun, 1e-4 ), 1.5 );
    return lerp( forward, 1.0, side );
}

#endif
