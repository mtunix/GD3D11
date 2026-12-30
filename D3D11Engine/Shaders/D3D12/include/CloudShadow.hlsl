// Drifting cloud shadows: the share of direct sun or moon light that reaches a point, from the low clouds' 3D noise
// projected along the light. Needs ShadowCB (CloudShadow*, filled by UploadCloudShadowConstants).
#ifndef D3D12_CLOUDSHADOW_HLSL
#define D3D12_CLOUDSHADOW_HLSL

static const float kCloudShadowThreshold = 0.64;   // noise level where a cloud begins: shades about a fifth of the land

float CloudShadow( float3 wpos, SamplerState wrapSmp )
{
    [branch] if ( CloudShadowNoise == 0u ) return 1.0;
    // Where the light through this point crosses height 0
    const float2 p = wpos.xz - SunDirWS.xz * ( wpos.y / max( SunDirWS.y, 0.2 ) );
    // Two scales that drift at different speeds, so the patches change shape as they travel
    Texture3D noise = GD_HEAP( CloudShadowNoise - 1u );
    float broad = noise.SampleLevel( wrapSmp, float3( ( p + CloudShadowDrift ) / 60000.0, 0.0 ), 0.0 ).g;
    float fine = noise.SampleLevel( wrapSmp, float3( ( p + CloudShadowDrift * 1.5 ).yx / 26000.0 + float2( 0.37, 0.71 ), 0.5 ), 0.0 ).g;
    float cloud = smoothstep( kCloudShadowThreshold - 0.08, kCloudShadowThreshold + 0.10, broad * 0.6 + fine * 0.4 );
    return 1.0 - CloudShadowStrength * cloud;
}

#endif // D3D12_CLOUDSHADOW_HLSL
