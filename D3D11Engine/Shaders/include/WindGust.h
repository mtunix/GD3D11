// Wind gusts that travel over the land (D3D12/Vulkan): one noise field in world XZ that scrolls with the wind.
// Compiled as HLSL (D3D12/include/VobWind.hlsl) and as C++ (WindAnimation.cpp), so only scalar maths.
#ifndef WIND_GUST_H
#define WIND_GUST_H

static const float kGustPeriod     = 262144.0f;   // the field repeats after this many units (100 = 1 m)
static const float kGustCell       = 8192.0f;     // broad gusts, 32 cells a period
static const float kGustSmallCell  = 2048.0f;     // small ones, repeating after 64 cells; they scroll 1.5 times as fast
static const float kGustLull       = 0.5f;        // even sway -> sway between the gusts...
static const float kGustPeak       = 1.8f;        // ...and at the height of one
static const float kGustShake      = 0.45f;       // extra sway in a gust, also for the vobs the level designers left almost still
static const float kGustLean       = 0.14f;       // steady downwind bend, share of the height for short plants...
static const float kGustLeanHeight = 900.0f;      // ...levelling off at kGustLean * this for tall ones
static const float kGustFlutter    = 0.12f;       // extra fast branch wave, share of the sway
static const float kGustTreeHeight = 300.0f;      // above this a visual counts as a tree, see GustSize

inline float GustHash( int x, int z )
{
    unsigned int h = (unsigned int)x * 0x9E3779B1u ^ (unsigned int)z * 0x85EBCA77u;
    h = ( h ^ ( h >> 15 ) ) * 0x2C1B3C6Du;
    h = ( h ^ ( h >> 12 ) ) * 0x297A2D39u;
    return (float)( h >> 8 ) * ( 1.0f / 16777216.0f );
}

// Value noise 0..1 on an integer lattice that wraps at mask + 1 cells (a power of two).
inline float GustNoise( float x, float z, int mask )
{
    const float fx = floor( x ), fz = floor( z );
    const int x0 = (int)fx & mask, z0 = (int)fz & mask, x1 = ( x0 + 1 ) & mask, z1 = ( z0 + 1 ) & mask;
    float u = x - fx, v = z - fz;
    u = u * u * ( 3.0f - 2.0f * u );
    v = v * v * ( 3.0f - 2.0f * v );
    const float a = GustHash( x0, z0 ), b = GustHash( x1, z0 ), c = GustHash( x0, z1 ), d = GustHash( x1, z1 );
    return a + ( b - a ) * u + ( c - a + ( a - b - c + d ) * u ) * v;
}

// 0 = lull, 1 = the height of a gust. offX/offZ: how far the wind has carried the field, 0..kGustPeriod.
inline float GustField( float x, float z, float offX, float offZ )
{
    const float n = 0.7f * GustNoise( ( x - offX ) / kGustCell, ( z - offZ ) / kGustCell, 31 )
        + 0.3f * GustNoise( ( x - offX * 1.5f ) / kGustSmallCell, ( z - offZ * 1.5f ) / kGustSmallCell, 63 );
    float g = ( n - 0.36f ) / ( 0.70f - 0.36f );
    g = g < 0.0f ? 0.0f : g > 1.0f ? 1.0f : g;
    return g * g * ( 3.0f - 2.0f * g );
}

// The frame's wind: Strength of the even sway, Amount how gusty it is (0 = not at all), Storm how much of a thunderstorm.
struct GustPower { float Strength, Amount, Storm; };

// gustPower of the wind constants: Strength 0..64 in 16 bits, Amount 0..4 in 10, Storm 0..1 in 6
inline unsigned int PackGustPower( GustPower p )
{
    const float s = p.Strength * 1024.0f + 0.5f, a = p.Amount * 256.0f + 0.5f, t = p.Storm * 63.0f + 0.5f;
    return (unsigned int)( s < 65535.0f ? s : 65535.0f ) | (unsigned int)( a < 1023.0f ? a : 1023.0f ) << 16
        | (unsigned int)( t < 63.0f ? t : 63.0f ) << 26;
}

inline GustPower UnpackGustPower( unsigned int v )
{
    GustPower p;
    p.Strength = (float)( v & 0xFFFFu ) / 1024.0f;
    p.Amount = (float)( ( v >> 16 ) & 0x3FFu ) / 256.0f;
    p.Storm = (float)( v >> 26 ) / 63.0f;
    return p;
}

// Most trees have a windStrenth of 0.1, which hides any wind; gusts take them for at least this.
inline float GustPlantFactor( float windStrenth )
{
    return 0.5f + 0.5f * ( windStrenth < 1.0f ? windStrenth : 1.0f );
}

// 1 for grass and bushes; in a thunderstorm up to 3.5 for a tree, whose size hides a movement of the same length.
inline float GustSize( float height, GustPower p )
{
    const float tall = height / kGustTreeHeight - 1.0f;
    return 1.0f + p.Storm * ( tall < 0.0f ? 0.0f : tall > 2.5f ? 2.5f : tall );
}

// A tree gives way to a middling gust already.
inline float GustOnSize( float g, float size ) { return g + ( size - 1.0f ) * 0.15f * g * ( 1.0f - g ); }

// The branch wave's share of the sway; a tree's sway is slow, so its tips tremble more on top of it.
inline float GustFlutter( float size ) { return kGustFlutter * ( 0.6f + 0.4f * size ); }

// Sway strength of a vob at gust value g.
inline float GustSway( float windStrenth, GustPower p, float g, float size )
{
    const float f = 1.0f + p.Amount * ( kGustLull - 1.0f + ( kGustPeak - kGustLull ) * g );
    return p.Strength * ( windStrenth * ( f > 0.15f ? f : 0.15f ) + GustPlantFactor( windStrenth ) * p.Amount * g * kGustShake * size );
}

// How far downwind a gust bends the top (object units).
inline float GustLean( float windStrenth, GustPower p, float g, float height, float size )
{
    return GustPlantFactor( windStrenth ) * p.Strength * p.Amount * g * kGustLean * height / ( 1.0f + height / kGustLeanHeight )
        * ( 0.75f + 0.25f * size );
}

// How far the wind can move a vertex (object units): waves of up to 1.6 and the branch wave on kWindStrengthMult, plus the lean.
inline float GustReach( float windStrenth, GustPower p, float height )
{
    if ( windStrenth <= 0.0f ) return 0.0f;
    const float size = GustSize( height, p );
    return GustSway( windStrenth, p, 1.0f, size ) * 16.0f * ( 1.6f + GustFlutter( size ) ) + GustLean( windStrenth, p, 1.0f, height, size );
}

#endif
