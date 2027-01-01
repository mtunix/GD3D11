//--------------------------------------------------------------------------------------
// Volumetric light, composite: adds the half-resolution layer to the scene (ONE / ONE blend). A box of 4x4 texels
// averages out its 4x4 dither; at depth edges only texels at the pixel's own depth count.
//--------------------------------------------------------------------------------------
#include "DepthReconstruction.h"
#include <include/SceneColorDither.hlsl>   // R11G11B10 scene colour: soft glows band without it

cbuffer VolumetricCompositeCB : register( b0 )
{
	float VC_MaxDepth;     // VL_MaxDepth of the layer
	float VC_Scattering;   // haze per cm
	float2 VC_InvLayerSize;
};

SamplerState SS_Clamp : register( s0 );
Texture2D TX_Layer : register( t0 );   // rgb = light, a = view depth
Texture2D TX_Depth : register( t2 );

struct PS_INPUT
{
	float2 vTexCoord : TEXCOORD0;
	float3 vEyeRay : TEXCOORD1;
	float4 vPosition : SV_POSITION;
};

static const float kDepthTolerance = 0.1f;   // share of the view depth
static const float kFlatTolerance = 0.03f;

// Light at a depth edge: texels at this depth, or what the nearer part of the other rays can have gathered
float3 EdgeLight( int2 base, float2 f, float viewZ )
{
	uint w, h;
	TX_Layer.GetDimensions( w, h );
	const float haze = 1.0f - exp( -viewZ * VC_Scattering );
	float4 same = 0.0f;
	float4 other = 0.0f;
	[unroll]
	for ( int y = 0; y < 5; y++ )
	{
		[unroll]
		for ( int x = 0; x < 5; x++ )
		{
			const float4 texel = TX_Layer.Load( int3( clamp( base + int2( x, y ), 0, int2( w, h ) - 1 ), 0 ) );
			const float box = ( x == 0 ? 1.0f - f.x : x == 4 ? f.x : 1.0f ) * ( y == 0 ? 1.0f - f.y : y == 4 ? f.y : 1.0f );
			const float match = box * saturate( 2.0f - 2.0f * abs( texel.a - viewZ ) / ( kDepthTolerance * viewZ ) );
			same += float4( texel.rgb, 1.0f ) * match;
			other += float4( texel.rgb * min( 1.0f, haze / max( 1.0f - exp( -texel.a * VC_Scattering ), 1e-6f ) ), 1.0f ) * box;
		}
	}
	// The box weighs 16 in all: from two matching texels on they decide alone
	return lerp( other.rgb / other.a, same.rgb / max( same.a, 1e-6f ), saturate( same.a * 0.5f ) );
}

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	const float depth = TX_Depth.Load( int3( Input.vPosition.xy, 0 ) ).r;
	const float viewZ = depth > 0.0f ? min( LinearizeDepthReverseZInfinite( depth ), VC_MaxDepth ) : VC_MaxDepth;

	// Texel weights per axis are 1 - f, 1, 1, 1, f: three bilinear taps
	const float2 corner = Input.vPosition.xy * 0.5f - 2.0f;
	const float2 base = floor( corner );
	const float2 f = corner - base;
	const float2 tap[3] = { base + 0.5f + 1.0f / ( 2.0f - f ), base + 3.0f, base + 4.5f };
	const float2 weight[3] = { 2.0f - f, float2( 2.0f, 2.0f ), f };

	float3 light = 0.0f;
	float deviation = 0.0f;
	[unroll]
	for ( int y = 0; y < 3; y++ )
	{
		[unroll]
		for ( int x = 0; x < 3; x++ )
		{
			const float4 s = TX_Layer.SampleLevel( SS_Clamp, float2( tap[x].x, tap[y].y ) * VC_InvLayerSize, 0.0f );
			light += s.rgb * ( weight[x].x * weight[y].y );
			deviation = max( deviation, abs( s.a - viewZ ) );
		}
	}
	light /= 16.0f;
	[branch]
	if ( deviation > kFlatTolerance * viewZ )
		light = EdgeLight( int2( base ), f, viewZ );

	if ( !any( light > 0.0f ) ) discard;
	// The scene underneath is unknown, a dim one keeps the dither step large enough
	return float4( DitherSceneColorBlend( light, light + 0.06f, uint2( Input.vPosition.xy ) ), 0.0f );
}
