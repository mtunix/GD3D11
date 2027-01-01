// Volumetric light (D3D12Volumetric.cpp): a grid of froxels along the view rays, 8 or 16 px wide, logarithmic in depth.
//   CSSunVisibility  lit share of the air per froxel from the shadow cascades, accumulated over frames
//   CSLocalLights    light of the glowing lamps per froxel, integrated in closed form (no noise, no history)
//   CSIntegrate      both summed front to back through haze, mist and fog
//   PSComposite      the sum in front of every pixel, added to the scene
// The first two run one thread per SLAB_SLICES slices of a column, the sum one per column.

#include "include/AtmosphericScattering.hlsl"   // the Atmosphere cbuffer (b1) FogZones.hlsl needs; not read here
#include "include/ForwardPlusTypes.hlsl"
#include "include/PointShadowAtlas.hlsl"
#define SHADOWCB_REGISTER b3
#include "include/ShadowCB.hlsl"
#include "include/VolumetricLight.hlsl"
#include "../include/SceneColorDither.hlsl"

float3 FogZoneScatterGround( float3 worldPos, float3 color ) { return color; }
#define FOG_ZONE_CB_REGISTER b2
#define FOG_ZONE_BINDLESS_NOISE
#include "../include/FogZones.hlsl"             // the zones' ellipsoids; its wrapping s0 also samples the haze noise

// Mirror of VolumetricPassCB (D3D12Volumetric.cpp)
cbuffer VolumetricPassCB : register( b0 )
{
    float4x4 V_InvView;
    float4x4 V_PrevViewProj;                                                // last frame's, unjittered
    uint3  V_Grid;            uint  V_FroxelPx;
    float2 V_Resolution;      float2 V_TanHalfFov;
    float3 V_CameraPos;       float V_SliceScale;
    float3 V_Jitter;          float V_SliceCount;                           // jitter: this frame's offsets, 0..1
    float  V_HistoryBlend;    uint  V_HiZIndex;     uint  V_HiZMip;       uint V_NoiseIndex;      // blend 1 = no history
    uint   V_SunHistoryIndex; uint  V_SunOutIndex;  uint  V_LocalOutIndex;  uint V_VolumeOutIndex;
    uint   V_SunIndex;        uint  V_LocalIndex;   uint  V_ShadowMapIndex; uint V_ZoneCount;     // ~0 = not filled this frame
    uint   V_StaticCubes;     uint  V_DynCubes;     uint  V_LightGridStride; uint V_NumTilesX;
    float  V_ClusterNearZ;    float V_ClusterScale; uint  V_GlowOccupancy; float V_PixelSize;     // view width of a pixel at z = 1
    float4 V_Fog;                                                           // x = density, y = falloff, z = height, w = weight start
    float  V_FogWeightScale;  float V_LightScatter; float V_LightCeiling;  float V_CoreScale;
    float  V_CoreMax;         float V_UnshadowedRange; float V_MistGain;   float V_DensityMax;
    float3 V_NoiseOffset;     float V_NoiseScale;
    float  V_NoiseLow;        float V_NoiseHigh;    float V_NoiseFade;     float V_SunFalloff;
    float  V_SunCompress;     float V_MistMean;     float V_LightTail;  float V_GlowSoften;
    uint4  V_GlowMask[8];                                                   // lights with a glow, one bit per frame light
};

StructuredBuffer<GPULight> V_Lights    : register( t0 );
StructuredBuffer<uint>     V_LightGrid : register( t1 );
SamplerState               V_Clamp     : register( s1 );   // linear
SamplerComparisonState     V_ShadowCmp : register( s2 );

static const uint  V_NONE = 0xFFFFFFFFu;
static const float V_NO_HISTORY = -1000.0;   // survives filtering as a negative value
static const float V_LampBody = 20.0;         // cm
static const uint  SLAB_SLICES = 16;         // kSlabSlices (D3D12Volumetric.cpp); every level's slice count is a multiple

float3 ViewRay( float2 px ) { return float3( ( px / V_Resolution * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 ) ) * V_TanHalfFov, 1.0 ); }
float3 WorldRay( float2 px ) { return mul( float4( ViewRay( px ), 0.0 ), V_InvView ).xyz; }
float SliceDepth( float slice ) { return ( exp2( slice / V_SliceCount ) - 1.0 ) / V_SliceScale; }

float Ign( float2 p ) { return frac( 52.9829189 * frac( dot( p, float2( 0.06711056, 0.00583715 ) ) ) ); }

// Slices of a column that lie in front of the farthest surface around it. The Hi-Z texel is two froxels wide; the
// 3x3 texels cover the composite's filter footprint, the extra slice the lookup between two boundaries.
uint ColumnSlices( uint2 cell )
{
    [branch] if ( V_HiZIndex == V_NONE ) return V_Grid.z;
    Texture2D<float> hiZ = GD_HEAP( V_HiZIndex );
    uint w, h, mips;
    hiZ.GetDimensions( V_HiZMip, w, h, mips );
    const int2 last = int2( w, h ) - 1;
    const int2 center = int2( cell >> 1 );
    float farthest = 1.0;
    [unroll] for ( int y = -1; y <= 1; ++y )
        [unroll] for ( int x = -1; x <= 1; ++x )
            farthest = min( farthest, hiZ.Load( int3( clamp( center + int2( x, y ), 0, last ), V_HiZMip ) ) );
    const float slice = VolumetricSlice( rcp( max( farthest, 1e-8 ) ), V_SliceScale, V_SliceCount );
    return min( V_Grid.z, (uint)min( slice, (float)V_Grid.z ) + 2u );
}

//--------------------------------------------------------------------------------------
// Sun or moon
//--------------------------------------------------------------------------------------
[numthreads( 8, 8, 1 )]
void CSSunVisibility( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= V_Grid.xy ) ) return;
    RWTexture3D<float> result = GD_HEAP( V_SunOutIndex );
    Texture2DArray<float> shadowMap = GD_HEAP( V_ShadowMapIndex );
    const uint first = id.z * SLAB_SLICES, end = min( first + SLAB_SLICES, V_Grid.z );
    const uint slices = ColumnSlices( id.xy );

    const float2 cell = float2( id.xy );
    const float3 noise = float3( Ign( cell.yx + 41.7 ), Ign( cell + 17.3 ), Ign( cell ) );
    // Past the screen edge the cascades hold no casters
    const float2 px = min( ( cell + frac( noise.xy + V_Jitter.xy ) ) * V_FroxelPx, V_Resolution - 0.5 );
    const float3 ray = WorldRay( px );

    // The cascades are orthographic: a ray stays a line in each of them
    float3 origin[NUM_CSM_CASCADES], along[NUM_CSM_CASCADES];
    int lastCascade = 0;
    [unroll] for ( int c = 0; c < NUM_CSM_CASCADES; ++c )
    {
        origin[c] = mul( float4( V_CameraPos, 1.0 ), CascadeViewProj[c] ).xyz * float3( 0.5, -0.5, 1.0 ) + float3( 0.5, 0.5, 0.0 );
        along[c] = mul( float4( ray, 0.0 ), CascadeViewProj[c] ).xyz * float3( 0.5, -0.5, 1.0 );
        if ( CascadeTexelWorld[c] > 0.0 ) lastCascade = c;
    }
    const float margin = 1.5 / ShadowMapSize;
    // The fade belongs to the last cascade; once it is skipped, the one before it ends the shadows
    const float farFade = CascadeTexelWorld[NUM_CSM_CASCADES - 1] > 0.0 ? FarCascadeFade : 0.0;

    // The froxel centres in last frame's clip space (w = its view depth)
    const float3 centerRay = WorldRay( ( cell + 0.5 ) * V_FroxelPx );
    const float4 prevOrigin = mul( float4( V_CameraPos, 1.0 ), V_PrevViewProj );
    const float4 prevAlong = mul( float4( centerRay, 0.0 ), V_PrevViewProj );
    const float2 gridUvScale = V_Resolution / ( float2( V_Grid.xy ) * V_FroxelPx );

    [loop] for ( uint i = first; i < end; ++i )
    {
        [branch] if ( i >= slices )
        {
            result[uint3( id.xy, i )] = V_NO_HISTORY;
            continue;
        }
        const float dither = frac( noise.z + V_Jitter.z + i * 0.61803399 );
        const float z = SliceDepth( i + dither );

        int sel = -1;
        float3 uvz = 0.0;
        float border = 0.0;
        bool stepped = false;
        const float blend = frac( dither * 7.0 + noise.x );
        [unroll] for ( int k = 0; k < NUM_CSM_CASCADES; ++k )
        {
            const float3 p = origin[k] + along[k] * z;
            const float2 e = min( p.xy, 1.0 - p.xy );
            const float b = min( e.x, e.y );
            if ( !( b > margin && p.z >= 0.0 && p.z <= 1.0 ) ) continue;
            // In the outer band the next cascade takes over with rising probability; the history averages it
            const bool next = sel >= 0 && k == sel + 1 && !stepped && blend < 1.0 - border / 0.12;
            if ( sel < 0 || next )
            {
                stepped = sel >= 0;
                sel = k;
                uvz = p;
                border = b;
            }
        }
        float lit = 0.0;
        [branch] if ( sel >= 0 )
        {
            lit = shadowMap.SampleCmpLevelZero( V_ShadowCmp, float3( uvz.xy, sel ), uvz.z - 0.000003 );
            if ( sel == lastCascade ) lit *= 1.0 - max( farFade, saturate( 1.0 - border / 0.12 ) );
        }

        [branch] if ( V_SunHistoryIndex == V_NONE ) lit *= V_HistoryBlend;   // the air was dark
        else if ( V_HistoryBlend < 1.0 )
        {
            Texture3D<float> history = GD_HEAP( V_SunHistoryIndex );
            const float4 prev = prevOrigin + prevAlong * SliceDepth( i + 0.5 );
            const float2 uv = ( prev.xy / max( prev.w, 1e-3 ) * float2( 0.5, -0.5 ) + 0.5 ) * gridUvScale;
            const float w = VolumetricSlice( max( prev.w, 0.0 ), V_SliceScale, V_SliceCount ) / V_Grid.z;
            [branch] if ( prev.w > 0.0 && w <= 1.0 && all( uv >= 0.0 ) && all( uv <= 1.0 ) )
            {
                const float old = history.SampleLevel( V_Clamp, float3( uv, w ), 0 );
                if ( old >= 0.0 ) lit = lerp( old, lit, V_HistoryBlend );
            }
        }
        result[uint3( id.xy, i )] = lit;
    }
}

//--------------------------------------------------------------------------------------
// Lamps, torches, fires, spells
//--------------------------------------------------------------------------------------
// One tap of the light's cube and its overlay; biases of PBRLighting.hlsl SamplePointShadow
float AirPointShadow( GPULight light, float3 p )
{
    const int staticSlot = ( light.ShadowCubeIndex & kShadowSlotMask ) - 1;
    const int dynSlot = ( ( light.ShadowCubeIndex >> kShadowSlotShift ) & kShadowSlotMask ) - 1;
    const float3 d = p - light.ShadowOrigin;
    const float3 a = abs( d );
    const float axis = max( a.x, max( a.y, a.z ) );
    if ( staticSlot < 0 || axis < 1.0 ) return 1.0;
    const float n = 15.0;
    const float f = light.ShadowRange * 2.0;
    const float depth = f / ( f - n ) * ( 1.0 - n / max( axis, n ) ) - kPointShadowCasterBias;
    Texture2DArray<float> staticCubes = GD_HEAP( V_StaticCubes );
    float v = staticCubes.SampleCmpLevelZero( V_ShadowCmp, PointShadowAtlasUv( d, (uint)staticSlot, kPointShadowStaticFace ), depth - 0.002 );
    [branch] if ( dynSlot >= 0 )
    {
        Texture2DArray<float> dynCubes = GD_HEAP( V_DynCubes );
        v = min( v, dynCubes.SampleCmpLevelZero( V_ShadowCmp, PointShadowAtlasUv( d, (uint)dynSlot, kPointShadowDynFace ), depth - 0.001 ) );
    }
    return v;
}

// LightCull.hlsl SliceOfViewZ
uint ClusterSlice( float viewZ )
{
    const float t = log2( max( viewZ, V_ClusterNearZ ) / V_ClusterNearZ ) * V_ClusterScale;
    return (uint)clamp( floor( t ), 0.0, (float)( NUM_Z_SLICES - 1 ) );
}

// Thin glow over the blue of the night turns a deep orange pink: lift the weaker channels, keep the luminance
float3 GlowColor( float3 color )
{
    const float3 luma = float3( 0.2126, 0.7152, 0.0722 );
    const float3 soft = sqrt( max( color, 0.0 ) );
    return lerp( color, soft * ( dot( color, luma ) / max( dot( soft, luma ), 1e-4 ) ), V_GlowSoften );
}

// Light one lamp scatters toward the camera between the ray distances s0 and s1
float3 LampInSlice( GPULight light, float3 dir, float s0, float s1, float footprint )
{
    const int packed = light.GlowOffset;
    const bool lantern = ( packed >> 30 & 1 ) != 0;
    const float3 offset = packed == 0 ? 0.0 : float3( packed & 1023, ( packed >> 10 ) & 1023, ( packed >> 20 ) & 1023 ) - 512.0;
    const float offsetLength = length( offset );
    const float fullRange = max( light.ShadowRange, light.Range );
    // Without a cube the glow stays small, so none of it shows behind a wall. The cluster's sphere must hold it.
    const float range = ( light.ShadowCubeIndex & kShadowSlotMask ) != 0 ? light.Range : min( light.Range, fullRange * V_UnshadowedRange );
    const float glowRange = range - offsetLength;

    const float3 center = light.PositionWorld + offset - V_CameraPos;
    const float closest = dot( center, dir );
    const float h2 = max( dot( center, center ) - closest * closest, 0.0 );
    // The part of the slice inside the glow's sphere
    const float halfChord2 = glowRange * glowRange - h2;
    if ( glowRange <= 1.0 || halfChord2 <= 0.0 ) return 0.0;
    const float halfChord = sqrt( halfChord2 );
    const float x0 = max( s0 - closest, -halfChord ), x1 = min( s1 - closest, halfChord );
    if ( x0 >= x1 ) return 0.0;

    // Integral of a bright core^4 / ( core^2 + r^2 )^2 and a faint wide core^2 / ( core^2 + r^2 ), equal at the lamp.
    // A core thinner than a froxel is widened at the same energy.
    const float core = min( V_CoreScale * range, V_CoreMax );
    const float wide = max( core, footprint );
    const float q = sqrt( wide * wide + h2 );
    const float s = q * ( x1 - x0 ), c = q * q + x0 * x1;
    const float theta = atan2( s, c );
    const float tail = V_LightTail * core * core / q;
    const float bright = ( 1.0 - V_LightTail ) * core * core * core * wide / ( q * q * q );
    const float3 peak = GlowColor( light.Color.rgb ) * ( light.GlowStrength * V_LightScatter );
    // The whole ray through the lamp approaches the ceiling instead of clipping to a white disc
    const float ceiling = rcp( 1.0 + max( peak.r, max( peak.g, peak.b ) ) * ( tail + bright ) * 3.14159265 / V_LightCeiling );
    const float q2 = q * q;
    const float coreShare = theta + q * ( x1 / ( q2 + x1 * x1 ) - x0 / ( q2 + x0 * x0 ) );   // pi for the whole ray
    // The point that halves the slice's angle, and the falloff to the edge as the mean of both ends and that point
    const float t = s / max( abs( c ) + sqrt( s * s + c * c ), 1e-6 );
    const float tanHalf = c >= 0.0 ? t : rcp( max( t, 1e-4 ) );
    const float mid = clamp( q * ( x0 + q * tanHalf ) / max( q - x0 * tanHalf, 1e-4 ), x0, x1 );
    const float3 x2 = float3( x0 * x0, mid * mid, x1 * x1 );
    const float3 share = ( tail + 2.0 * bright * q2 / ( q2 + x2 ) ) * float3( 1.0, 4.0, 1.0 );
    const float3 edge = saturate( 1.0 - sqrt( h2 + x2 ) / glowRange );
    const float falloff = dot( share, edge * edge ) / ( share.x + share.y + share.z );
    const float weight = ( theta * tail + coreShare * bright ) * falloff * ceiling;
    if ( weight * max( peak.r, max( peak.g, peak.b ) ) < 1e-6 ) return 0.0;

    // Shadow never behind the lamp's nearest point: a wall right behind it would switch the whole slice
    const float tap = clamp( min( mid, 0.0 ), x0, x1 );
    float3 p = V_CameraPos + dir * ( closest + tap );
    // The lamp's own body must not cut the glow: near the flame, skip what stands up to 20 cm in front of the point.
    // That is less than a wall, so no glow shows behind one.
    const float r = sqrt( h2 + tap * tap );
    const float3 toLight = light.ShadowOrigin - p;
    p += toLight * min( V_LampBody * ( 1.0 - smoothstep( V_LampBody, V_LampBody * 2.5, r ) ) / max( length( toLight ), 1.0 ), 1.0 );
    float shadow = AirPointShadow( light, p );
    // A street lantern encloses its flame, and its light hangs in the post
    const float reach = min( offsetLength, 170.0 );
    [branch] if ( lantern && shadow < 1.0 && r < reach * 2.5 + 1.0 )
    {
        const float hidden = 1.0 - AirPointShadow( light, light.PositionWorld + offset );
        shadow = lerp( shadow, 1.0, hidden * ( 1.0 - smoothstep( reach, reach * 2.5 + 1.0, r ) ) );
    }
    return peak * ( weight * shadow );
}

[numthreads( 8, 8, 1 )]
void CSLocalLights( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= V_Grid.xy ) ) return;
    RWTexture3D<float3> result = GD_HEAP( V_LocalOutIndex );
    const uint first = id.z * SLAB_SLICES, end = min( first + SLAB_SLICES, V_Grid.z );
    const uint slices = min( end, ColumnSlices( id.xy ) );

    const float2 px = min( ( float2( id.xy ) + 0.5 ) * V_FroxelPx, V_Resolution - 0.5 );
    const float3 ray = WorldRay( px );
    const float rayLength = length( ray );
    const float3 dir = ray / rayLength;
    const uint2 tile = uint2( px ) / TILE_SIZE;
    const uint column = ( tile.y * V_NumTilesX + tile.x ) * NUM_Z_SLICES;
    const float halfWidth = 0.5 * V_FroxelPx * V_PixelSize;

    float z0 = SliceDepth( first );
    uint c0 = ClusterSlice( z0 );
    [loop] for ( uint i = first; i < end; ++i )
    {
        float3 sum = 0.0;
        [branch] if ( i < slices )
        {
            const float z1 = SliceDepth( i + 1.0 );
            const uint c1 = ClusterSlice( z1 );
            uint words = 0;
            uint c;
            [loop] for ( c = c0; c <= c1; ++c ) words |= V_LightGrid[( column + c ) * V_LightGridStride];
            words &= V_GlowOccupancy;
            [loop] while ( words != 0 )
            {
                const uint w = firstbitlow( words );
                words &= words - 1;
                uint bits = 0;
                [loop] for ( c = c0; c <= c1; ++c ) bits |= V_LightGrid[( column + c ) * V_LightGridStride + 1 + w];
                bits &= V_GlowMask[w >> 2][w & 3];
                [loop] while ( bits != 0 )
                {
                    const uint index = w * 32 + firstbitlow( bits );
                    bits &= bits - 1;
                    sum += LampInSlice( V_Lights[index], dir, z0 * rayLength, z1 * rayLength, halfWidth * z1 );
                }
            }
            z0 = z1;
            c0 = c1;
        }
        result[uint3( id.xy, i )] = sum;
    }
}

//--------------------------------------------------------------------------------------
// Integration
//--------------------------------------------------------------------------------------
// Alpha of the height fog at ray distance s; HeightFog.hlsl ComputeVolumetricFog in closed form
float HeightFogAlpha( float s, float rayY )
{
    const float w = saturate( ( s - V_Fog.w ) * V_FogWeightScale );
    const float y = rayY * s - V_Fog.z;
    const float len = sqrt( max( s * s - 2.0 * s * rayY * V_Fog.z + V_Fog.z * V_Fog.z, 0.0 ) );
    const float t = V_Fog.y * y * w;
    const float falloff = abs( t ) > 0.0001 ? ( 1.0 - exp( -t ) ) / t : 1.0;
    return 0.85 * saturate( 1.0 - exp( -V_Fog.x * w * len * exp( -V_Fog.y ) * falloff ) );
}

[numthreads( 8, 8, 1 )]
void CSIntegrate( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= V_Grid.xy ) ) return;
    RWTexture3D<float4> result = GD_HEAP( V_VolumeOutIndex );
    const uint slices = ColumnSlices( id.xy );
    const bool sunOn = V_SunIndex != V_NONE, localOn = V_LocalIndex != V_NONE, noiseOn = V_NoiseIndex != V_NONE;

    const float3 ray = WorldRay( min( ( float2( id.xy ) + 0.5 ) * V_FroxelPx, V_Resolution - 0.5 ) );
    const float rayLength = length( ray );
    const float3 dir = ray / rayLength;

    uint zones = 0;
    [branch] if ( V_ZoneCount != 0 )
    {
        [loop] for ( uint k = 0; k < min( FZ_Count, V_ZoneCount ); ++k )
        {
            const float2 hit = FogZoneIntersect( FZ_Zones[k], V_CameraPos, dir );
            if ( hit.y > max( hit.x, 0.0 ) ) zones |= 1u << k;
        }
    }
    const bool dimmed = sunOn && FogSubCenterAmount[0].w + FogSubCenterAmount[1].w + FogSubCenterAmount[2].w > 0.0;

    float3 local = 0.0;
    float sun = 0.0, mistThrough = 1.0, s0 = 0.0;
    float4 held = 0.0;
    uint i;
    [loop] for ( i = 0; i < slices; ++i )
    {
        const float s1 = SliceDepth( i + 1.0 ) * rayLength;
        const float s = SliceDepth( i + 0.5 ) * rayLength;
        const float3 p = V_CameraPos + dir * s;

        float3 lamp = 0.0;
        float lit = 0.0;
        [branch] if ( localOn )
        {
            Texture3D<float3> lamps = GD_HEAP( V_LocalIndex );
            lamp = lamps.Load( int4( id.xy, i, 0 ) );
        }
        [branch] if ( sunOn )
        {
            Texture3D<float> visibility = GD_HEAP( V_SunIndex );
            lit = max( visibility.Load( int4( id.xy, i, 0 ) ), 0.0 );
        }

        // The mist swallows light behind it, so it counts in dark air as well
        float mist = 0.0, mistLeft = 1.0;
        [branch] if ( zones != 0 )
        {
            float extinction = 0.0;
            uint bits = zones;
            [loop] while ( bits != 0 )
            {
                const FogZoneVolume zone = FZ_Zones[firstbitlow( bits )];
                bits &= bits - 1;
                // FogZoneDensity without its clumps
                const float r = length( ( p - zone.CenterSigma.xyz ) / zone.RadiusInner.xyz );
                const float amount = ( 1.0 - smoothstep( min( zone.RadiusInner.w, 0.9 ), 1.0, r ) )
                    * exp( -max( p.y - zone.Ground.x, 0.0 ) * zone.Ground.y ) * zone.ColorFade.w;
                mist += amount;
                extinction += amount * V_MistMean * zone.CenterSigma.w * ( 2.0 - zone.Ground.z );
            }
            const float halfThrough = exp( -extinction * 0.5 * ( s1 - s0 ) );
            mistLeft = 1.0 - ( 1.0 - mistThrough * halfThrough ) * FZ_InsideFade;
            mistThrough *= halfThrough * halfThrough;
        }

        [branch] if ( lit > 0.001 || any( lamp > 0.0 ) )
        {
            float density = 1.0;
            [branch] if ( noiseOn && s < V_NoiseFade )
            {
                Texture3D noise = GD_HEAP( V_NoiseIndex );
                const float n = noise.SampleLevel( FZ_NoiseSampler, p * V_NoiseScale + V_NoiseOffset, 0 ).r;
                density = lerp( lerp( V_NoiseLow, V_NoiseHigh, n ), 1.0, s / V_NoiseFade );
            }
            density = min( density + mist * V_MistGain, V_DensityMax );
            const float through = ( 1.0 - HeightFogAlpha( s, dir.y ) ) * mistLeft;

            local += lamp * ( density * through );
            [branch] if ( dimmed ) lit *= FOG_SUB_LIGHT( FogSubCenterAmount, FogSubInvRadiusInner, p );
            // The near air counts most; all of it lit sums to 1
            sun += lit * density * through * ( exp( -s0 * V_SunFalloff ) - exp( -s1 * V_SunFalloff ) );
            // Rises fast and levels off: a beam through dark air shows, a sunlit valley does not turn grey
            held = float4( local, saturate( sun * ( 1.0 + V_SunCompress ) / ( 1.0 + V_SunCompress * sun ) ) );
        }
        result[uint3( id.xy, i )] = held;
        s0 = s1;
    }
    // Lookups filter across the surface: nothing is added behind it
    [loop] for ( ; i < V_Grid.z; ++i ) result[uint3( id.xy, i )] = held;
}

//--------------------------------------------------------------------------------------
// Composite
//--------------------------------------------------------------------------------------
cbuffer VolumetricCompositeCB : register( b0 ) { uint VC_FrameIndex; uint VC_DepthIndex; uint VC_MsaaDepthIndex; uint VC_Pad; };

struct VS_OUT { float4 pos : SV_POSITION; };

VS_OUT VSMain( uint vid : SV_VertexID )
{
    VS_OUT o;
    o.pos = float4( float2( ( vid << 1 ) & 2, vid & 2 ) * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

// Cubic B-spline across the screen (four bilinear taps) and linear in depth: hides the froxel blocks
float4 SampleGridSmooth( VolumetricFrameData v, float2 uv, float slice )
{
    Texture3D<float4> grid = GD_HEAP( v.VolumeIndex );
    const float2 pos = uv * v.GridUvScale / v.GridInvSize.xy - 0.5;
    const float2 base = floor( pos ), f = pos - base, g = 1.0 - f;
    const float2 w0 = g * g * g / 6.0;
    const float2 w1 = ( 4.0 - 6.0 * f * f + 3.0 * f * f * f ) / 6.0;
    const float2 w3 = f * f * f / 6.0;
    const float2 low = w0 + w1, high = 1.0 - low;
    const float2 a = ( base - 0.5 + w1 / low ) * v.GridInvSize.xy;
    const float2 b = ( base + 1.5 + w3 / high ) * v.GridInvSize.xy;
    const float z = ( slice - 0.5 ) * v.GridInvSize.z;
    return low.y * ( low.x * grid.SampleLevel( V_Clamp, float3( a.x, a.y, z ), 0 ) + high.x * grid.SampleLevel( V_Clamp, float3( b.x, a.y, z ), 0 ) )
        + high.y * ( low.x * grid.SampleLevel( V_Clamp, float3( a.x, b.y, z ), 0 ) + high.x * grid.SampleLevel( V_Clamp, float3( b.x, b.y, z ), 0 ) );
}

// Light in front of a depth (reversed Z); the sky takes the whole grid
float3 LightInFront( VolumetricFrameData v, float2 uv, float depth )
{
    const float slice = min( VolumetricSlice( rcp( max( depth, 1e-8 ) ), v.SliceScale, v.SliceCount ), v.GridSlices );
    return VolumetricShade( v, uv, SampleGridSmooth( v, uv, slice ) * min( slice, 1.0 ) );
}

#ifdef GD_MSAA
#include "include/MsaaEdge.hlsl"
#endif

float4 PSComposite( VS_OUT i ) : SV_TARGET
{
    const int2 px = int2( i.pos.xy );
    Texture2D<float> depthTex = GD_HEAP( VC_DepthIndex );
    const float depth = depthTex.Load( int3( px, 0 ) );
    const VolumetricFrameData v = LoadVolumetricFrame( VC_FrameIndex );
    const float2 uv = i.pos.xy * v.InvViewport - v.JitterUv;
    float3 light;
#ifdef GD_MSAA
    // A pixel over several surfaces takes the mean of its samples
    float d[GD_MSAA];
    [branch] if ( MsaaEdgeDepths( VC_MsaaDepthIndex, px, depth, d ) )
    {
        light = 0.0;
        [loop] for ( uint s = 0; s < GD_MSAA; ++s ) light += LightInFront( v, uv, d[s] );
        light /= GD_MSAA;
    }
    else
#endif
    light = LightInFront( v, uv, depth );
    [branch] if ( max( light.r, max( light.g, light.b ) ) < 1e-5 ) return 0.0;
    // The scene behind is unknown here; it is brighter than the light in the air, the sky most
    return float4( DitherSceneColorBlend( light, light * ( depth <= 1e-7 ? 4.0 : 2.0 ), uint2( px ) ), 0.0 );
}
