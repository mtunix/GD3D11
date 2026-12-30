#ifndef NIGHT_SKY_HLSL
#define NIGHT_SKY_HLSL
// Procedural night sky over Gothic's star texture: twinkling stars, a faint Milky Way and now and then a shooting star.
// Shared by D3D11 (PS_Atmosphere) and D3D12 (D3D12/Sky.hlsl). dir = unit view direction; returns linear radiance.

uint NightSkyHash( uint3 v )
{
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
    return v.x ^ v.z;
}
// Four values in [0,1) out of one hash
float4 NightSkyRandom( uint3 v )
{
    uint h = NightSkyHash( v );
    uint k = ( h ^ ( h >> 15u ) ) * 747796405u + 2891336453u;
    return float4( h & 0xFFFFu, h >> 16u, k & 0xFFFFu, k >> 16u ) / 65536.0f;
}

float NightSkyNoise( float3 p )
{
    float3 cell = floor( p );
    float3 f = p - cell;
    f = f * f * ( 3.0f - 2.0f * f );
    uint3 c = uint3( int3( cell ) + 4096 );
    float4 low, high;
    low.x = NightSkyRandom( c ).x;                     low.y = NightSkyRandom( c + uint3( 1, 0, 0 ) ).x;
    low.z = NightSkyRandom( c + uint3( 0, 1, 0 ) ).x;  low.w = NightSkyRandom( c + uint3( 1, 1, 0 ) ).x;
    high.x = NightSkyRandom( c + uint3( 0, 0, 1 ) ).x; high.y = NightSkyRandom( c + uint3( 1, 0, 1 ) ).x;
    high.z = NightSkyRandom( c + uint3( 0, 1, 1 ) ).x; high.w = NightSkyRandom( c + uint3( 1, 1, 1 ) ).x;
    float4 z = lerp( low, high, f.z );
    float2 y = lerp( z.xy, z.zw, f.y );
    return lerp( y.x, y.y, f.x );
}

#ifndef NIGHT_SKY_BAND
#define NIGHT_SKY_BAND 0.013f   // the Milky Way's radiance
#endif
static const float3 kNightSkyBandAxis = float3( 0.5298f, 0.3532f, -0.7711f );   // the Milky Way's great circle is normal to it

// x = the band's glow, y = how much denser the stars are in it
float2 NightSkyBand( float3 dir )
{
    float d = dot( dir, kNightSkyBandAxis );
    float wide = max( exp( -d * d * 20.0f ) - 0.02f, 0.0f );   // reaches 0, or the cut would show as an edge
    [branch] if ( wide <= 0.0f ) return 0.0f;
    float clouds = NightSkyNoise( dir * 5.0f ) * 0.5f + NightSkyNoise( dir * 11.0f ) * 0.3f + NightSkyNoise( dir * 27.0f ) * 0.2f;
    // Dark dust lanes along the middle
    float dust = max( exp( -d * d * 90.0f ) - 0.02f, 0.0f );
    [branch] if ( dust > 0.0f )
        dust *= smoothstep( 0.42f, 0.68f, NightSkyNoise( dir * 7.0f + 31.0f ) * 0.6f + NightSkyNoise( dir * 19.0f + 7.0f ) * 0.4f );
    float glow = wide * smoothstep( 0.25f, 0.8f, clouds );
    return float2( glow * ( 1.0f - 0.75f * dust ), ( 0.2f * wide + 0.8f * glow ) * ( 1.0f - 0.9f * dust ) );
}

// One layer of stars: a grid on the cube's faces, even in angle, with at most one star per cell. pixelAngle = radians per pixel.
float3 NightSkyStars( float3 dir, float time, float pixelAngle, float cells, float share, float brightness, uint seed )
{
    float3 a = abs( dir );
    uint face = a.x > a.y && a.x > a.z ? 0u : ( a.y > a.z ? 1u : 2u );
    float3 q = face == 0u ? dir.xyz : ( face == 1u ? dir.yzx : dir.zxy );
    float2 g = ( atan( q.yz / abs( q.x ) ) * ( 2.0f / 3.14159f ) + 0.5f ) * cells;
    float2 cell = floor( g );
    uint3 id = uint3( uint2( cell ), face * 2u + ( q.x > 0.0f ? 1u : 0u ) + seed );
    float4 r = NightSkyRandom( id );
    float present = saturate( ( share - r.w ) * 20.0f );   // soft, because share changes across a star
    [branch] if ( present <= 0.0f ) return 0.0f;

    // The star keeps off its cell's edge, so no neighbour has to be searched
    float2 starUv = tan( ( ( cell + 0.2f + 0.6f * r.xy ) / cells - 0.5f ) * ( 3.14159f / 2.0f ) );
    float3 s = float3( q.x > 0.0f ? 1.0f : -1.0f, starUv );
    float3 delta = q - normalize( s );
    float radius = max( pixelAngle * 0.85f, 0.0009f );   // a point, but not dimmer at high resolutions
    float core = exp( -dot( delta, delta ) / ( radius * radius ) );
    [branch] if ( core < 0.002f ) return 0.0f;

    float4 look = NightSkyRandom( id + 977u );
    float magnitude = 0.03f + pow( r.z, 9.0f );   // many faint ones, few bright ones
    float3 tint = lerp( float3( 1.0f, 0.78f, 0.58f ), float3( 0.68f, 0.80f, 1.0f ), look.x );
    tint = lerp( tint, 1.0f, 0.45f );
    // Twinkles through more air near the horizon
    float phase = look.y * 6.2832f;
    float shimmer = sin( time * ( 2.0f + 3.5f * look.z ) + phase ) * 0.6f + sin( time * ( 5.5f + 4.0f * look.w ) + phase * 2.3f ) * 0.4f;
    float twinkle = 1.0f + shimmer * lerp( 0.55f, 0.18f, saturate( dir.y * 1.4f ) );
    return tint * ( core * present * magnitude * twinkle * brightness );
}

// Time is cut into slots; about every third holds one shooting star that lasts under a second
float3 NightSkyShootingStar( float3 dir, float time, float pixelAngle )
{
    const float slotLength = 24.0f;
    float slot = floor( time / slotLength );
    float4 r = NightSkyRandom( uint3( uint( slot ), 17u, 4099u ) );
    float4 r2 = NightSkyRandom( uint3( uint( slot ), 71u, 8209u ) );
    float duration = 0.45f + 0.5f * r2.x;
    float t = ( time - slot * slotLength - r.y * ( slotLength - 1.0f ) ) / duration;
    [branch] if ( r.x > 0.36f || t <= 0.0f || t >= 1.0f ) return 0.0f;

    float azimuth = r.z * 6.2832f;
    float height = lerp( 0.35f, 0.85f, r.w );
    float3 start = float3( cos( azimuth ) * sqrt( 1.0f - height * height ), height, sin( azimuth ) * sqrt( 1.0f - height * height ) );
    float3 side = normalize( cross( start, float3( 0.0f, 1.0f, 0.0f ) ) );
    float3 travel = normalize( side * ( r2.y * 2.0f - 1.0f ) - float3( 0.0f, 1.0f, 0.0f ) * ( 0.35f + 0.5f * r2.z ) );
    travel = normalize( travel - start * dot( travel, start ) );
    float reach = 0.22f + 0.22f * r2.w;   // radians
    float headAt = t * reach;
    float tail = min( headAt, 0.13f );

    float along = atan2( dot( dir, travel ), dot( dir, start ) );
    float across = dot( dir, cross( start, travel ) );
    float behind = headAt - along;
    float width = pixelAngle * 1.1f;
    [branch] if ( behind < -3.0f * width || behind > tail || dot( dir, start ) <= 0.0f ) return 0.0f;
    float glow = exp( -across * across / ( width * width ) ) * saturate( 1.0f - behind / max( tail, 1e-4f ) );
    glow *= glow * saturate( 1.0f + behind / ( 3.0f * width ) );
    return float3( 0.85f, 0.93f, 1.0f ) * ( glow * 1.6f * sin( 3.1416f * t ) );
}

// amount: the setting times how dark and clear the night is, and how thin the clouds are here
float3 NightSky( float3 dir, float time, float pixelAngle, float amount )
{
    [branch] if ( amount <= 0.0f || dir.y <= 0.0f ) return 0.0f;
    float2 band = NightSkyBand( dir );
    float3 sky = float3( 0.62f, 0.72f, 1.0f ) * ( band.x * NIGHT_SKY_BAND );
    sky += NightSkyStars( dir, time, pixelAngle, 40.0f, 0.55f, 1.3f, 0u );
    sky += NightSkyStars( dir, time, pixelAngle, 110.0f, 0.13f + 0.44f * band.y, 0.28f, 64u );
    sky *= smoothstep( 0.0f, 0.30f, dir.y );   // the haze swallows the low ones
    sky += NightSkyShootingStar( dir, time, pixelAngle );
    return sky * amount;
}

#endif // NIGHT_SKY_HLSL
