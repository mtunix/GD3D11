//--------------------------------------------------------------------------------------
// PROTOTYPE: volumetric light at half resolution: sun and moon through the shadow cascades, point lights
// through their shadow cubes
//--------------------------------------------------------------------------------------
#include <DS_Defines.h>
#include "DepthReconstruction.h"
#include <include/MathHelpers.hlsl>
#include <AtmosphericScattering.h>

#ifndef MAX_CSM_CASCADES
#define MAX_CSM_CASCADES 4
#endif

// Leading part of DS_ScreenQuadConstantBuffer (PS_DS_AtmosphericScattering.hlsl)
cbuffer DS_ScreenQuadConstantBuffer : register( b0 )
{
	float4 SQ_ProjParams;
	matrix SQ_InvView;
	matrix SQ_View;
	matrix SQ_RainViewProj;
	float3 SQ_LightDirectionVS;
	float SQ_ShadowmapSize;
	float3 SQ_LightDirectionWS;
	float SQ_SunSpecularEnabled;
	float4 SQ_LightColor;
	matrix SQ_ShadowViewProj[MAX_CSM_CASCADES];
	float SQ_ShadowStrength;
	float SQ_ShadowAOStrength;
	float SQ_WorldAOStrength;
	float SQ_ShadowSoftness;
	uint SQ_FrameIndex;
	float SQ_LightSize;
	float2 SQ_JitterOffset;
	float4 SQ_CascadeAtlasRect[MAX_CSM_CASCADES];
	float4 SQ_CascadeTexelSize;
	float4 SQ_WetSky;
	float4 SQ_MoonDir;
	float4 SQ_MoonLight;   // rgb = direct moonlight, w = 1 while the moon casts the shadows
};

cbuffer VolumetricSunCB : register( b2 )
{
	float VS_Intensity;        // sun and moon, 0 in indoor worlds
	float VS_PointIntensity;
	uint VS_LightCount;
	uint VS_NumTilesX;
	float VS_ClusterNearZ;     // as CS_LightCulling was dispatched with
	float VS_ClusterFarZ;
	float2 VS_Pad;
};

SamplerState SS_Linear : register( s0 );
SamplerComparisonState SS_Comp : register( s2 );
Texture2D TX_Depth : register( t2 );
#if SHADOW_ATLAS
Texture2D TX_ShadowmapAtlas : register( t3 );
#else
Texture2DArray TX_ShadowmapArray : register( t3 );
#endif
Texture2D TX_ShadowBlueNoise : register( t8 );
#include "ShadowSampling.h"
#include "include/PointLightShadows.h"

// Layout of CS_TiledShading.hlsl
struct TiledPointLight
{
	float3 PositionView;
	float Range;
	float4 Color;
	float3 PositionWorld;
	int ShadowCubeIndex;
	float ShadowRange;
	float WetCoatScale;
	float FarFieldFade;
	uint Flame;   // bit 30 = static fill light without a flame, bit 31 = offset to the flame in cm, 3 x 10 bits
};
#define NUM_Z_SLICES 16u
#define MASK_WORDS 16u
struct LightGrid
{
	uint WordOccupancy;
	uint Mask[MASK_WORDS];
};
StructuredBuffer<TiledPointLight> SB_Lights : register( t10 );
StructuredBuffer<LightGrid> SB_LightGrid : register( t11 );
TextureCubeArray TX_ShadowDynCubeArray : register( t12 );
TextureCubeArray TX_ShadowStaticCubeArray : register( t13 );

struct PS_INPUT
{
	float2 vTexCoord : TEXCOORD0;
	float3 vEyeRay : TEXCOORD1;
	float4 vPosition : SV_POSITION;
};

// Tuning
static const int kSteps = 40;
static const float kMaxDistance = 3500.0f;       // 35 m: light further away hides the beams
static const float kScattering = 1.0f / 3500.0f; // per cm
static const float kAnisotropy = 0.55f;          // glow towards the sun
static const float kSideLight = 0.35f;           // share that scatters evenly
static const float kStrength = 2.6f;
static const float3 kNoonColor = float3( 1.0f, 0.93f, 0.80f );
static const float3 kLowColor = float3( 1.0f, 0.74f, 0.48f );
static const int kPointSteps = 8;
static const float kPointStrength = 1.0f / 200.0f;   // per cm
static const float kPointCore = 0.12f;               // size of the bright core in light ranges
static const float kPointCoreMax = 60.0f;            // cm, so strong lights reach further without burning out
static const float kStaticCore = 0.5f;               // fill lights have no flame: wide and faint
static const float kStaticShare = 0.04f;

static const float kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

float SunVisibility( float3 wsPosition )
{
	for ( int c = 0; c < NUM_CSM_CASCADES; c++ )
	{
		float4 shadowPos;
		float2 projCoords;
		float inBounds, blendFactor;
		GetCascadeUVAndBounds( wsPosition, c, shadowPos, projCoords, inBounds, blendFactor );
		if ( inBounds > 0.5f )
			return SampleShadowMapCmp( projCoords, c, shadowPos.z );
	}
	return 1.0f;
}

// One tap of both shadow tiers for a point in the air
float PointVisibility( TiledPointLight light, float3 wsPosition )
{
	const int staticSlot = ( light.ShadowCubeIndex & PLS_SHADOW_SLOT_MASK ) - 1;
	if ( staticSlot < 0 ) return 1.0f;
	const int dynSlot = ( ( light.ShadowCubeIndex >> PLS_SHADOW_SLOT_SHIFT ) & PLS_SHADOW_SLOT_MASK ) - 1;

	const float3 toPoint = wsPosition - light.PositionWorld;
	const float3 a = abs( toPoint );
	const float zView = max( max( a.x, max( a.y, a.z ) ), PLS_SHADOW_ZNEAR );
	const float zFar = light.ShadowRange * 2.0f;
	const float depth = ( zFar / ( zFar - PLS_SHADOW_ZNEAR ) ) * ( 1.0f - PLS_SHADOW_ZNEAR / zView ) - 0.001f;

	float visible = TX_ShadowStaticCubeArray.SampleCmpLevelZero( SS_Comp, float4( toPoint, staticSlot ), depth );
	[branch]
	if ( dynSlot >= 0 )
		visible = min( visible, TX_ShadowDynCubeArray.SampleCmpLevelZero( SS_Comp, float4( toPoint, dynSlot ), depth ) );
	return visible;
}

// Glow of one light along the ray. Steps are spread evenly over the angle seen from the light, so they gather around it.
float3 PointGlow( TiledPointLight light, float3 origin, float3 dir, float rayLength, float dither )
{
	const bool moved = light.Flame >> 31;
	const bool fill = !moved && light.Flame != 0;
	const float3 offset = moved ? float3( light.Flame & 1023, light.Flame >> 10 & 1023, light.Flame >> 20 & 1023 ) - 512.0f : 0.0f;
	const float offsetLength = length( offset );
	const float3 toLight = light.PositionWorld + offset - origin;
	const float closest = dot( toLight, dir );
	const float h2 = max( dot( toLight, toLight ) - closest * closest, 25.0f );
	const float range2 = light.Range * light.Range;
	if ( h2 >= range2 ) return 0.0f;
	const float halfChord = sqrt( range2 - h2 );
	const float tMin = max( closest - halfChord, 0.0f );
	const float tMax = min( closest + halfChord, rayLength );
	if ( tMin >= tMax ) return 0.0f;

	const float h = sqrt( h2 );
	const float angleMin = atan( ( tMin - closest ) / h );
	const float angleStep = ( atan( ( tMax - closest ) / h ) - angleMin ) / kPointSteps;
	const float core = fill ? light.Range * kStaticCore : min( light.Range * kPointCore, kPointCoreMax );
	const float core2 = core * core;

	float glow = 0.0f;
	for ( int i = 0; i < kPointSteps; i++ )
	{
		const float x = h * tan( angleMin + ( i + dither ) * angleStep );
		const float r2 = h2 + x * x;
		const float edge = saturate( 1.0f - sqrt( r2 ) / light.Range );
		const float falloff = edge * edge * core2 / ( core2 + r2 );
		float visible = PointVisibility( light, origin + dir * ( closest + x ) );
		// The shadow cube is seen from the light, not from the flame (street lamps: from inside the post), which would
		// black out the air around the flame
		if ( moved ) visible = lerp( 1.0f, visible, smoothstep( offsetLength, offsetLength * 2.5f + 1.0f, sqrt( r2 ) ) );
		glow += falloff * r2 / h * visible;
	}
	glow *= angleStep * kPointStrength * ( fill ? kStaticShare : 1.0f );
	return light.Color.rgb * glow / ( 1.0f + glow );   // soft ceiling
}

float3 PointLights( uint2 pixel, float viewZ, float3 origin, float3 dir, float rayLength, float dither )
{
	const uint tile = pixel.y / 16u * VS_NumTilesX + pixel.x / 16u;
	const float tz = log2( max( viewZ, VS_ClusterNearZ ) / VS_ClusterNearZ ) / log2( VS_ClusterFarZ / VS_ClusterNearZ );
	const uint lastSlice = (uint)clamp( floor( tz * NUM_Z_SLICES ), 0.0f, NUM_Z_SLICES - 1.0f );

	uint words = 0;
	uint s;
	[loop] for ( s = 0; s <= lastSlice; s++ ) words |= SB_LightGrid[tile * NUM_Z_SLICES + s].WordOccupancy;

	float3 sum = 0.0f;
	[loop] while ( words != 0 )
	{
		const uint w = firstbitlow( words );
		words &= words - 1;
		uint mask = 0;
		[loop] for ( s = 0; s <= lastSlice; s++ ) mask |= SB_LightGrid[tile * NUM_Z_SLICES + s].Mask[w];
		[loop] while ( mask != 0 )
		{
			const uint index = w * 32u + firstbitlow( mask );
			mask &= mask - 1;
			if ( index < VS_LightCount ) sum += PointGlow( SB_Lights[index], origin, dir, rayLength, dither );
		}
	}
	return sum;
}

// rgb = light scattered into the view ray, a = view depth for the upsampling
float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	const float depth = TX_Depth.Load( int3( int2( Input.vPosition.xy ) * 2, 0 ) ).r;
	const float3 vsRay = ReconstructVSPositionFromDepthReverseZInfinite( 1.0f, Input.vTexCoord - SQ_JitterOffset, SQ_ProjParams.xy );
	const float viewZ = depth > 0.0f ? min( LinearizeDepthReverseZInfinite( depth ), 60000.0f ) : 60000.0f;

	const float3 cameraPos = mul( float4( 0, 0, 0, 1 ), SQ_InvView ).xyz;
	const float3 rayDir = normalize( mul( float4( vsRay, 0 ), SQ_InvView ).xyz );
	const float sceneDistance = viewZ * length( vsRay );

	const int2 cell = int2( Input.vPosition.xy ) & 3;
	const float dither = ( kBayer[cell.y * 4 + cell.x] + 0.5f ) / 16.0f;

	float3 result = 0.0f;

	// Sun by day, moon by night
	const float sunHeight = normalize( AC_LightPos ).y;
	const bool moon = SQ_MoonLight.w > 0.5f;
	const float3 sunColor = SQ_LightColor.rgb * SQ_LightColor.a * lerp( kLowColor, kNoonColor, saturate( sunHeight * 2.0f ) ) * saturate( sunHeight * 10.0f );
	const float3 color = ( moon ? SQ_MoonLight.rgb : sunColor ) * VS_Intensity;
	[branch]
	if ( any( color > 0.0f ) )
	{
		const float rayLength = min( sceneDistance, kMaxDistance );
		float light = 0.0f;
		for ( int i = 0; i < kSteps; i++ )
		{
			const float s = ( i + dither ) / kSteps;   // steps grow with the distance
			const float t = s * s * rayLength;
			const float dt = 2.0f * s * rayLength / kSteps;
			light += SunVisibility( cameraPos + rayDir * t ) * exp( -t * kScattering ) * dt;
		}
		light = 1.2f * pow( saturate( light * kScattering ), 1.5f );   // thins the haze, keeps the beams

		const float cosSun = dot( rayDir, SQ_LightDirectionWS );
		const float g2 = kAnisotropy * kAnisotropy;
		const float forward = ( 1.0f - g2 ) / pow( abs( 1.0f + g2 - 2.0f * kAnisotropy * cosSun ), 1.5f );
		const float phase = lerp( forward, 1.0f, kSideLight ) * 0.0796f;   // 1 / 4 pi
		result += color * light * phase * kStrength;
	}

	[branch]
	if ( VS_LightCount > 0u && VS_PointIntensity > 0.0f )
		result += PointLights( uint2( Input.vPosition.xy ) * 2u, viewZ, cameraPos, rayDir, sceneDistance, dither ) * VS_PointIntensity;

	return float4( result, viewZ );
}
