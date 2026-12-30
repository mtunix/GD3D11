//--------------------------------------------------------------------------------------
// Pixel Shader - Color look
// Copies the finished scene with the player's color look, in frames PS_PFX_HDR has no part in.
//--------------------------------------------------------------------------------------
#include <include/ColorLook.hlsl>

SamplerState SS_Linear : register( s0 );
Texture2D TX_Scene : register( t0 );

cbuffer ColorLookConstantBuffer : register( b0 )
{
    float4 CL_Look;    // include/ColorLook.hlsl: warmth, saturation, contrast, vignette
};

struct PS_INPUT
{
    float2 vTexcoord : TEXCOORD0;
    float3 vEyeRay   : TEXCOORD1;
    float4 vPosition : SV_POSITION;
};

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
    return float4( ColorLookDisplay( TX_Scene.Sample( SS_Linear, Input.vTexcoord ).rgb, Input.vTexcoord, CL_Look ), 1.0f );
}
