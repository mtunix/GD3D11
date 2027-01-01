//--------------------------------------------------------------------------------------
// Volumetric light, generate: marches the half-resolution layer. Sun and moon through the shadow cascades,
// torches, lamps and spells through their shadow cubes. PS_PFX_VolumetricLightComposite adds it to the scene.
//--------------------------------------------------------------------------------------
#include <DS_Defines.h>
#include "DepthReconstruction.h"
#include "Heightfog.h"
#include "include/FogZoneSub.h"
#include "include/VolumetricPhase.hlsl"

#ifndef MAX_CSM_CASCADES
#define MAX_CSM_CASCADES 4
#endif

// DS_ScreenQuadConstantBuffer (ConstantBufferStructs.h)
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
	float4 SQ_MoonLight;
	float4 SQ_NightFill;
	float4 SQ_FarField;
	float4 SQ_FogSubCenterAmount[FOG_SUB_MAX];
	float4 SQ_FogSubInvRadiusInner[FOG_SUB_MAX];
};

// Mirror of VolumetricLightConstantBuffer (D3D11ShadowMap.cpp)
cbuffer VolumetricLightCB : register( b2 )
{
	float3 VL_SunLight;       // sun or moon times every gain except phase and curve, 0 = no sun term
	float VL_SunRange;        // cm, inside the cascades
	float VL_PhaseForward;
	float VL_PhaseSide;
	float VL_SunCurve;
	float VL_Scattering;      // haze per cm
	uint VL_SunSteps;
	uint VL_PointSteps;
	uint VL_LightCount;
	uint VL_NumTilesX;
	float VL_ClusterNearZ;    // as CS_LightCulling was dispatched with
	float VL_ClusterFarZ;
	float VL_PointStrength;
	float VL_DitherOffset;    // 0..1 inside one dither step, moves with TAA only
	float VL_FogHeight;       // height fog, VL_FogDensity 0 = none
	float VL_FogFalloff;
	float VL_FogDensity;
	float VL_FogZNear;
	float VL_FogZFar;
	float VL_MaxDepth;        // the light no longer changes behind this view depth
	uint2 VL_Resolution;
	uint VL_SubZones;         // a darkening fog zone is near
	float VL_SunOpenCut;      // share taken from air that is lit all the way, so beams stand out against open air
	float2 VL_Pad;
};

SamplerState SS_Linear : register( s0 );
SamplerComparisonState SS_Comp : register( s2 );
Texture2D TX_Depth : register( t2 );
#if SHADOW_ATLAS
Texture2D TX_ShadowmapAtlas : register( t3 );
#else
Texture2DArray TX_ShadowmapArray : register( t3 );
#endif
Texture2D TX_ShadowBlueNoise : register( t8 );   // ShadowSampling.h names it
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
	uint Glow;   // offset to the flame in 3 x 8 bits, 4 cm + 128; strength in 4 bits, share of the range (0.3 to 1) in 3, lantern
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

static const float kPointScattering = 1.0f / 80.0f;   // per cm
static const float kPointCore = 0.12f;                 // size of the bright core in light ranges
static const float kPointCoreMax = 60.0f;              // cm, so strong lights reach further without burning out
static const float kPointTail = 0.12f;                 // share of the wide faint halo around the core
static const float kLampBody = 20.0f;                  // cm, less than a wall
static const float kGlowSoften = 0.4f;                 // how far the glow's colour is pulled from red to orange
static const float kSunCompress = 4.0f;                // how early the sum levels off: beams show more, open air less
static const float kSunCeiling = 1.5f;                 // D3D11's scene is display-like: open air toward a low sun would wash it out

// Each parity of the checkerboard below holds evenly spread steps, so a depth edge gets a full set as well
static const float kBayer[16] = { 0, 1, 4, 5, 9, 8, 13, 12, 6, 7, 2, 3, 15, 14, 11, 10 };

// One tap of the finest cascade that holds the point. Nothing is known outside the cascades: no light there.
float SunVisibility( float3 origin[NUM_CSM_CASCADES], float3 dir[NUM_CSM_CASCADES], float t )
{
	const float halfSize = 0.5f - 1.5f / SQ_ShadowmapSize;
	int cascade = -1;
	float3 uvz = 0.0f;
	float edge = 0.0f;
	[unroll]
	for ( int c = NUM_CSM_CASCADES - 1; c >= 0; c-- )
	{
		const float3 p = origin[c] + dir[c] * t;
		const float2 d = abs( p.xy - 0.5f );
		const float inside = halfSize - max( d.x, d.y );
		if ( inside > 0.0f && p.z <= 1.0f )
		{
			cascade = c;
			uvz = p;
			edge = c == NUM_CSM_CASCADES - 1 ? saturate( inside * 20.0f ) : 1.0f;
		}
	}
	float visible = 0.0f;
	[branch]
	if ( cascade >= 0 )
		visible = SampleShadowMapCmp( uvz.xy, cascade, max( uvz.z, 0.0f ) ) * edge;
	return visible;
}

// One tap of both shadow tiers for a point in the air
float PointVisibility( TiledPointLight light, float3 wsPosition )
{
	float visible = 1.0f;
	const int staticSlot = ( light.ShadowCubeIndex & PLS_SHADOW_SLOT_MASK ) - 1;
	[branch]
	if ( staticSlot >= 0 )
	{
		const int dynSlot = ( ( light.ShadowCubeIndex >> PLS_SHADOW_SLOT_SHIFT ) & PLS_SHADOW_SLOT_MASK ) - 1;
		const float3 toPoint = wsPosition - light.PositionWorld;
		const float3 a = abs( toPoint );
		const float zView = max( max( a.x, max( a.y, a.z ) ), PLS_SHADOW_ZNEAR );
		const float zFar = light.ShadowRange * 2.0f;
		const float depth = ( zFar / ( zFar - PLS_SHADOW_ZNEAR ) ) * ( 1.0f - PLS_SHADOW_ZNEAR / zView ) - 0.001f;

		visible = TX_ShadowStaticCubeArray.SampleCmpLevelZero( SS_Comp, float4( toPoint, staticSlot ), depth );
		[branch]
		if ( dynSlot >= 0 )
			visible = min( visible, TX_ShadowDynCubeArray.SampleCmpLevelZero( SS_Comp, float4( toPoint, dynSlot ), depth ) );
	}
	return visible;
}

// What the height fog in front of distance t lets through. Its optical depth grows with the square of the distance.
float FogLeft( float t, float fogEnd, float invRayLength )
{
	const float s = t * invRayLength;
	return 1.0f - HEIGHTFOG_MAX_OPACITY * ( 1.0f - exp( -fogEnd * s * s ) );
}

float FogOpticalDepth( float3 cameraPos, float3 rayDir, float rayLength )
{
	HeightfogParams p;
	p.CameraPosition = cameraPos;
	p.FogHeight = VL_FogHeight;
	p.HeightFalloff = VL_FogFalloff;
	p.GlobalDensity = VL_FogDensity;
	p.WeightZNear = VL_FogZNear;
	p.WeightZFar = VL_FogZFar;
	const float3 toEnd = rayDir * rayLength;
	return -log( max( HeightfogTransmittance( p, toEnd - float3( 0.0f, VL_FogHeight, 0.0f ), cameraPos + toEnd ), 1e-6f ) );
}

// Sun or moon light in the air of this ray
float3 SunShafts( float3 cameraPos, float3 rayDir, float sceneDistance, float dither )
{
	const float rayLength = max( min( sceneDistance, VL_SunRange ), 1.0f );
	const float invRayLength = 1.0f / rayLength;

	// The cascades are orthographic: shadow map coordinates run linearly along the ray
	float3 origin[NUM_CSM_CASCADES];
	float3 dir[NUM_CSM_CASCADES];
	[unroll]
	for ( int c = 0; c < NUM_CSM_CASCADES; c++ )
	{
		origin[c] = mul( float4( cameraPos, 1.0f ), SQ_ShadowViewProj[c] ).xyz * float3( 0.5f, -0.5f, 1.0f ) + float3( 0.5f, 0.5f, 0.0f );
		dir[c] = mul( float4( rayDir, 0.0f ), SQ_ShadowViewProj[c] ).xyz * float3( 0.5f, -0.5f, 1.0f );
	}

	float fogEnd = 0.0f;
	[branch]
	if ( VL_FogDensity > 0.0f ) fogEnd = FogOpticalDepth( cameraPos, rayDir, rayLength );

	float light = 0.0f;
	const float invSteps = 1.0f / VL_SunSteps;
	[loop]
	for ( uint i = 0; i < VL_SunSteps; i++ )
	{
		const float s = ( i + dither ) * invSteps;   // steps grow with the distance
		const float t = s * s * rayLength;
		float visible = SunVisibility( origin, dir, t );
		[branch]
		if ( VL_SubZones && visible > 0.0f )
			visible *= FOG_SUB_LIGHT( SQ_FogSubCenterAmount, SQ_FogSubInvRadiusInner, cameraPos + rayDir * t );
		light += visible * s * exp( -t * VL_Scattering ) * FogLeft( t, fogEnd, invRayLength );
	}
	light *= 2.0f * rayLength * invSteps * VL_Scattering;

	const float phase = VolumetricPhase( dot( rayDir, SQ_LightDirectionWS ), VL_PhaseForward, VL_PhaseSide );
	const float lit = saturate( light * ( 1.0f + kSunCompress ) / ( 1.0f + kSunCompress * light ) );
	const float3 color = VL_SunLight * ( phase * pow( lit, VL_SunCurve ) * ( 1.0f - VL_SunOpenCut * lit ) );
	return color / ( 1.0f + kSunCeiling * max( color.r, max( color.g, color.b ) ) );
}

// Thin glow over the blue of the night turns a deep orange pink: lift the weaker channels, keep the luminance
float3 GlowColor( float3 color )
{
	const float3 luma = float3( 0.2126f, 0.7152f, 0.0722f );
	const float3 soft = sqrt( max( color, 0.0f ) );
	return lerp( color, soft * ( dot( color, luma ) / max( dot( soft, luma ), 1e-4f ) ), kGlowSoften );
}

// Glow of one light along the ray: a bright core^4 / ( core^2 + r^2 )^2 and a faint wide core^2 / ( core^2 + r^2 )
float3 PointGlow( TiledPointLight light, float3 cameraPos, float3 dir, float rayLength, float dither )
{
	const float3 offset = ( float3( light.Glow & 255, light.Glow >> 8 & 255, light.Glow >> 16 & 255 ) - 128.0f ) * 4.0f;
	const float strength = ( light.Glow >> 24 & 15 ) / 15.0f;
	const float offsetLength = length( offset );
	// The clusters hold the sphere around the light, so the glow around the flame has to stay inside it
	const float fullRange = light.Range * lerp( 0.3f, 1.0f, ( light.Glow >> 28 & 7 ) / 7.0f );
	const float range = max( fullRange - offsetLength, 1.0f );

	const float3 flame = light.PositionWorld + offset;
	const float3 toFlame = flame - cameraPos;
	const float closest = dot( toFlame, dir );
	const float h2 = max( dot( toFlame, toFlame ) - closest * closest, 0.0f );
	const float halfChord = sqrt( max( range * range - h2, 0.0f ) );
	const float tMin = max( closest - halfChord, 0.0f );
	const float tMax = min( closest + halfChord, rayLength );

	float3 result = 0.0f;
	[branch]
	if ( tMin < tMax && halfChord > 0.0f )
	{
		// Even steps of the angle at distance q carry an even share of the halo's integral
		const float core = clamp( fullRange * kPointCore, 1.0f, kPointCoreMax );
		const float core2 = core * core;
		const float q = sqrt( core2 + h2 );
		const float angleMin = atan( ( tMin - closest ) / q );
		const float angleStep = ( atan( ( tMax - closest ) / q ) - angleMin ) / VL_PointSteps;

		// A street lantern encloses its flame, and its light hangs in the post
		float hidden = 0.0f;
		[branch]
		if ( light.Glow >> 31 ) hidden = 1.0f - PointVisibility( light, flame );
		const float reach = min( offsetLength, 170.0f );

		float glow = 0.0f;
		[loop]
		for ( uint i = 0; i < VL_PointSteps; i++ )
		{
			const float x = q * tan( angleMin + ( i + dither ) * angleStep );
			const float r2 = h2 + x * x;
			const float r = sqrt( r2 );
			const float edge = saturate( 1.0f - r / range );
			// The lamp's own body must not cut the glow: near the flame, skip what stands just in front of the point
			float3 p = cameraPos + dir * ( closest + x );
			const float3 toLight = light.PositionWorld - p;
			p += toLight * min( kLampBody * ( 1.0f - smoothstep( kLampBody, kLampBody * 2.5f, r ) ) / max( length( toLight ), 1.0f ), 1.0f );
			float visible = PointVisibility( light, p );
			visible = lerp( visible, 1.0f, hidden * ( 1.0f - smoothstep( reach, reach * 2.5f + 1.0f, r ) ) );
			glow += edge * edge * ( kPointTail + ( 1.0f - kPointTail ) * core2 / ( core2 + r2 ) ) * visible;
		}
		glow *= angleStep * core2 / q * kPointScattering;
		result = GlowColor( light.Color.rgb ) * ( strength * glow / ( 1.0f + glow ) );   // soft ceiling

		// Fog in front of the lamp. The mist of fog zones is left out: its layer only knows the whole ray.
		[branch]
		if ( VL_FogDensity > 0.0f )
			result *= FogLeft( 1.0f, FogOpticalDepth( cameraPos, dir, clamp( closest, 0.0f, rayLength ) ), 1.0f );
	}
	return result;
}

float3 PointLights( uint2 pixel, float viewZ, float3 cameraPos, float3 dir, float rayLength, float dither )
{
	const uint column = ( pixel.y / 16u * VL_NumTilesX + pixel.x / 16u ) * NUM_Z_SLICES;
	const float tz = log2( max( viewZ, VL_ClusterNearZ ) / VL_ClusterNearZ ) / log2( VL_ClusterFarZ / VL_ClusterNearZ );
	const uint lastSlice = (uint)clamp( floor( tz * NUM_Z_SLICES ), 0.0f, NUM_Z_SLICES - 1.0f );

	uint words = 0;
	uint s;
	[loop] for ( s = 0; s <= lastSlice; s++ ) words |= SB_LightGrid[column + s].WordOccupancy;

	float3 sum = 0.0f;
	[loop] while ( words != 0 )
	{
		const uint w = firstbitlow( words );
		words &= words - 1;
		uint mask = 0;
		[loop] for ( s = 0; s <= lastSlice; s++ ) mask |= SB_LightGrid[column + s].Mask[w];
		[loop] while ( mask != 0 )
		{
			const uint index = w * 32u + firstbitlow( mask );
			mask &= mask - 1;
			[branch]
			if ( index < VL_LightCount && ( SB_Lights[index].Glow >> 24 & 15 ) != 0 )
				sum += PointGlow( SB_Lights[index], cameraPos, dir, rayLength, dither );
		}
	}
	return sum;
}

float LoadViewDepth( uint2 pixel )
{
	const float depth = TX_Depth.Load( int3( min( pixel, VL_Resolution - 1u ), 0 ) ).r;
	return depth > 0.0f ? min( LinearizeDepthReverseZInfinite( depth ), VL_MaxDepth ) : VL_MaxDepth;
}

// rgb = light scattered into the view ray, a = view depth for the upsampling
float4 PSMain( PS_INPUT Input ) : SV_TARGET
{
	// Nearest and farthest of the four pixels in turn, so a thin object finds its own depth among the neighbours
	const uint2 texel = uint2( Input.vPosition.xy );
	const uint2 pixel = texel * 2u;
	const float4 z = float4( LoadViewDepth( pixel ), LoadViewDepth( pixel + uint2( 1, 0 ) ),
		LoadViewDepth( pixel + uint2( 0, 1 ) ), LoadViewDepth( pixel + uint2( 1, 1 ) ) );
	const bool nearest = ( ( texel.x ^ texel.y ) & 1u ) != 0;
	const float viewZ = nearest ? min( min( z.x, z.y ), min( z.z, z.w ) ) : max( max( z.x, z.y ), max( z.z, z.w ) );

	const float2 uv = float2( pixel + 1u ) / float2( VL_Resolution ) - SQ_JitterOffset;
	const float3 vsRay = float3( ReconstructNdcFromTexcoord( uv ) * SQ_ProjParams.xy, 1.0f );
	const float rayScale = length( vsRay );
	const float3 rayDir = mul( float4( vsRay, 0.0f ), SQ_InvView ).xyz / rayScale;
	const float3 cameraPos = mul( float4( 0.0f, 0.0f, 0.0f, 1.0f ), SQ_InvView ).xyz;
	const float sceneDistance = viewZ * rayScale;

	const uint2 cell = texel & 3u;
	const float dither = ( kBayer[cell.y * 4u + cell.x] + VL_DitherOffset ) / 16.0f;

	float3 result = 0.0f;
	[branch]
	if ( any( VL_SunLight > 0.0f ) )
		result += SunShafts( cameraPos, rayDir, sceneDistance, dither );
	[branch]
	if ( VL_LightCount > 0u )
		result += PointLights( pixel, viewZ, cameraPos, rayDir, sceneDistance, dither ) * VL_PointStrength;

	return float4( result, viewZ );
}
