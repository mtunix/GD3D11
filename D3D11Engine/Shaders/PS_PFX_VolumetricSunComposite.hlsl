//--------------------------------------------------------------------------------------
// PROTOTYPE: adds the half-resolution sun shafts to the scene and averages out their 4x4 dither
//--------------------------------------------------------------------------------------
#include "DepthReconstruction.h"

Texture2D TX_Shafts : register( t0 );   // PS_PFX_VolumetricSun
Texture2D TX_Depth : register( t2 );

struct PS_INPUT
{
	float2 vTexCoord : TEXCOORD0;
	float3 vEyeRay : TEXCOORD1;
	float4 vPosition : SV_POSITION;
};

float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	uint w, h;
	TX_Shafts.GetDimensions( w, h );
	const float depth = TX_Depth.Load( int3( Input.vPosition.xy, 0 ) ).r;
	const float viewZ = depth > 0.0f ? min( LinearizeDepthReverseZInfinite( depth ), 60000.0f ) : 60000.0f;

	// A 4 texel wide box at a fractional position covers every dither value with the same weight
	const float2 corner = Input.vPosition.xy * 0.5f - 2.0f;
	const int2 base = int2( floor( corner ) );
	const float2 f = corner - base;

	float4 sum = 0.0f;
	for ( int y = 0; y < 5; y++ )
	{
		for ( int x = 0; x < 5; x++ )
		{
			const float4 texel = TX_Shafts.Load( int3( clamp( base + int2( x, y ), 0, int2( w, h ) - 1 ), 0 ) );
			float weight = ( x == 0 ? 1.0f - f.x : x == 4 ? f.x : 1.0f ) * ( y == 0 ? 1.0f - f.y : y == 4 ? f.y : 1.0f );
			weight *= 0.0001f + saturate( 1.0f - abs( texel.a - viewZ ) / ( 0.1f * viewZ ) );
			sum += float4( texel.rgb, 1.0f ) * weight;
		}
	}
	return float4( sum.rgb / max( sum.a, 1e-6f ), 0.0f );
}
