#ifndef RIVER_FIELD_HLSL
#define RIVER_FIELD_HLSL
// The rivers' baked current (layout: RiverFlow::Field). The includer defines float4 RiverTexel( int2 ), a Load, and the
// constants RiverMapping and RiverAtlas as RiverField::GetMapping and GetAtlas return them.

static const float RIVER_TILE_CELLS = 30.0f;          // RiverFlow::kTileCells; one border cell around them
static const float RIVER_LEVEL_NEAR = 60.0f;          // world units off the river's surface where its current starts to fade
static const float RIVER_LEVEL_FAR = 120.0f;          // ... and is gone: water on another level

struct WaterRiver
{
    float2 velocity;   // world units per second (world xz), already times the strength
    float  white;      // white water 0..1
};

// Current at a point of the undisplaced water surface. Without a current it costs one Load.
WaterRiver WaterRiverAt( float3 worldPos )
{
    WaterRiver river;
    river.velocity = float2( 0.0f, 0.0f );
    river.white = 0.0f;
    [branch] if ( RiverMapping.w > 0.0f )
    {
        const float2 tilePos = ( worldPos.xz - RiverMapping.xy ) * RiverMapping.z;
        [branch] if ( all( tilePos >= 0.0f ) && all( tilePos < RiverAtlas.zw ) )
        {
            const uint2 tile = uint2( tilePos );
            const uint atlasWidth = uint( 1.0f / RiverAtlas.x + 0.5f );
            const uint index = tile.y * uint( RiverAtlas.z ) + tile.x;
            const float2 first = RiverTexel( int2( index % atlasWidth, index / atlasWidth ) ).xy;   // -1 = nothing flows here
            [branch] if ( first.x >= 0.0f )
            {
                // Bilinear over the texels at this height only, so the current reaches right up to a fall from both sides
                const float2 place = first + 0.5f + frac( tilePos ) * RIVER_TILE_CELLS;
                const int2 corner = int2( place );
                const float2 f = place - floor( place );
                const float4 t00 = RiverTexel( corner );
                const float4 t10 = RiverTexel( corner + int2( 1, 0 ) );
                const float4 t01 = RiverTexel( corner + int2( 0, 1 ) );
                const float4 t11 = RiverTexel( corner + int2( 1, 1 ) );
                const float4 offset = abs( worldPos.y - float4( t00.z, t10.z, t01.z, t11.z ) );
                const float4 weight = float4( ( 1.0f - f.x ) * ( 1.0f - f.y ), f.x * ( 1.0f - f.y ), ( 1.0f - f.x ) * f.y, f.x * f.y )
                                    * ( 1.0f - smoothstep( RIVER_LEVEL_NEAR, RIVER_LEVEL_FAR, offset ) );
                const float sum = dot( weight, 1.0f );
                const float3 current = t00.xyw * weight.x + t10.xyw * weight.y + t01.xyw * weight.z + t11.xyw * weight.w;
                const float norm = 1.0f / max( sum, 0.1f );
                river.velocity = current.xy * ( RiverMapping.w * norm );
                river.white = current.z * norm;
            }
        }
    }
    return river;
}

// How a pattern drifts with the current: two copies, half a cycle apart, each carried downstream and faded out before the
// uneven current has torn it. Look a copy up at world xz - back, plus its jump (a new part of the pattern every cycle).
struct WaterDrift
{
    float2 back0;     // world units
    float2 back1;
    float2 jump0;     // 0..1, in tiles of the pattern
    float2 jump1;
    float  weight0;   // of the two copies, sum 1
    float  weight1;
    float  contrast;  // for patterns around zero: keeps the mix as strong as one copy
    float  share;     // 0 = still water, 1 = the current carries everything
    float  chop;      // 1 = calm, more in fast and white water
};

static const float RIVER_DRIFT_PERIOD = 2.2f;   // seconds

WaterDrift WaterDriftAt( WaterRiver river, float2 xz, float time )
{
    WaterDrift d;
    // Places apart change copies at different times, so the river doesn't pulse as a whole. A steeper offset would falsify the speed
    const float cycle = time / RIVER_DRIFT_PERIOD + 0.35f * sin( xz.x * 0.0003f + 1.3f * sin( xz.y * 0.00025f ) );
    const float cycle1 = cycle + 0.5f;
    const float phase0 = frac( cycle );
    const float phase1 = frac( cycle1 );
    d.back0 = river.velocity * ( ( phase0 - 0.5f ) * RIVER_DRIFT_PERIOD );
    d.back1 = river.velocity * ( ( phase1 - 0.5f ) * RIVER_DRIFT_PERIOD );
    d.jump0 = frac( fmod( floor( cycle ), 1024.0f ) * float2( 0.7548777f, 0.5698403f ) );
    d.jump1 = frac( fmod( floor( cycle1 ), 1024.0f ) * float2( 0.7548777f, 0.5698403f ) + 0.5f );
    d.weight0 = 1.0f - abs( 2.0f * phase0 - 1.0f );
    d.weight1 = 1.0f - d.weight0;
    d.contrast = rsqrt( d.weight0 * d.weight0 + d.weight1 * d.weight1 );
    const float speed = length( river.velocity );
    d.share = smoothstep( 4.0f, 25.0f, speed );
    d.chop = 1.0f + 0.8f * smoothstep( 60.0f, 350.0f, speed ) + 0.8f * river.white * d.share;
    return d;
}

// Debug paint: color = direction, brightness = speed, white = white water, black = calm
float3 WaterRiverDebug( WaterRiver river )
{
    const float speed = length( river.velocity );
    const float2 dir = river.velocity / max( speed, 0.001f );
    const float3 color = saturate( 0.5f + 0.75f * float3( dir.x, dot( dir, float2( -0.5f, 0.866f ) ), dot( dir, float2( -0.5f, -0.866f ) ) ) );
    return lerp( color * saturate( speed / 300.0f ), float3( 1.0f, 1.0f, 1.0f ), saturate( river.white ) );
}

#endif // RIVER_FIELD_HLSL
