// Screen-space sun contact shadows without ray tracing (D3D12SunContact.cpp): a short march through the prepass depth
// toward the sun or moon. Writes how much of its light is left; the lit passes multiply that into the shadow map's result
// (LoadSunContact). RtShadows.hlsl's ContactBlocker is the same march next to rays; keep their blocker tests alike.

cbuffer SunContactCB : register( b0 )
{
    float2 ProjScale;    // Proj._11, _22
    float2 ProjZ;        // Proj._33, _34: viewZ = ProjZ.y / ( depth - ProjZ.x )
    float3 LightDirVS;   // toward the light, in view space
    float  MarchLength;  // world units
    uint2  Size;
    float  Range;        // view distance where the effect has faded out
    float  Strength;
    float  NoiseFrame;   // moves the pattern
    float  NoiseAmount;  // 0 = every pixel samples at the same steps
    float2 _pad;
};
Texture2D<float> DepthTex : register( t0 );
RWTexture2D<unorm float> OutMask  : register( u0 );

static const float kMaxSteps = 24.0;
static const float kThickness = 5.0;   // world units a surface is taken to be deep

float RawDepth( int2 px ) { return DepthTex.Load( int3( clamp( px, int2( 0, 0 ), int2( Size ) - 1 ), 0 ) ); }

float3 ViewPos( int2 px, float raw )
{
    const float2 ndc = ( float2( px ) + 0.5 ) / float2( Size ) * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 );
    const float z = ProjZ.y / ( raw - ProjZ.x );
    return float3( ndc / ProjScale * z, z );
}

// Each axis takes the neighbour nearer in depth, so silhouettes don't bend the normal
float3 ViewNormal( int2 px, float3 p )
{
    const float rl = RawDepth( px - int2( 1, 0 ) ), rr = RawDepth( px + int2( 1, 0 ) );
    const float ru = RawDepth( px - int2( 0, 1 ) ), rd = RawDepth( px + int2( 0, 1 ) );
    const float3 l = ViewPos( px - int2( 1, 0 ), max( rl, 1e-7 ) ), r = ViewPos( px + int2( 1, 0 ), max( rr, 1e-7 ) );
    const float3 u = ViewPos( px - int2( 0, 1 ), max( ru, 1e-7 ) ), d = ViewPos( px + int2( 0, 1 ), max( rd, 1e-7 ) );
    const float3 dx = abs( p.z - l.z ) < abs( r.z - p.z ) ? p - l : r - p;
    const float3 dy = abs( p.z - u.z ) < abs( d.z - p.z ) ? p - u : d - p;
    float3 n = cross( dy, dx );
    const float len = length( n );
    if ( !( len > 1e-8 ) ) return -normalize( p );
    n /= len;
    return dot( n, p ) > 0.0 ? -n : n;
}

float Noise( float2 p ) { return frac( 52.9829189 * frac( dot( p + 5.588238 * NoiseFrame, float2( 0.06711056, 0.00583715 ) ) ) ); }

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= Size ) ) return;
    const int2 px = int2( id.xy );
    const float raw = RawDepth( px );
    OutMask[id.xy] = 1.0;
    [branch] if ( raw <= 0.0 ) return;   // sky
    const float3 p = ViewPos( px, raw );
    [branch] if ( p.z > Range ) return;
    const float3 N = ViewNormal( px, p );
    [branch] if ( dot( N, LightDirVS ) <= -0.15 ) return;   // faces away; the margin is for normal maps leaning toward the light

    const float footprint = p.z * 2.0 / ( ProjScale.y * float( Size.y ) );   // world units per pixel here
    const float3 start = p + N * ( 0.5 + footprint * 2.0 );
    // About one sample per two pixels the ray crosses: fewer would step over thin branches and leave only noise
    const float3 end = start + LightDirVS * MarchLength;
    const float2 pixels = ( end.xy / max( end.z, 1.0 ) - start.xy / start.z ) * ProjScale * 0.5 * float2( Size );
    const uint steps = (uint)clamp( length( pixels ) * 0.5, 8.0, kMaxSteps );
    const float stepLen = MarchLength / float( steps );
    const float jitter = lerp( 0.5, Noise( float2( id.xy ) ), NoiseAmount );
    // At least as deep as one step goes, or the ray could pass through
    const float thickness = max( kThickness, abs( LightDirVS.z ) * stepLen ) + footprint;
    // Along the ray, clip position, w and depth are all linear in t
    const float2 clip0 = start.xy * ProjScale, clip1 = LightDirVS.xy * ProjScale;
    const float planeW = dot( N, start ) + footprint * 2.0 + 1.0;
    [loop] for ( uint i = 0u; i < steps; ++i )
    {
        const float t = ( float( i ) + jitter ) * stepLen;
        const float qz = start.z + LightDirVS.z * t;
        if ( qz <= 1.0 ) return;
        const float2 ndc = ( clip0 + clip1 * t ) / qz;
        if ( any( abs( ndc ) >= 1.0 ) ) return;
        const int2 s = int2( ( ndc * float2( 0.5, -0.5 ) + 0.5 ) * float2( Size ) );
        const float d = RawDepth( s );
        if ( d <= 0.0 ) continue;
        // Only a thin shell behind each surface blocks, or every caster would throw a second, offset shadow
        const float behind = qz - ProjZ.y / ( d - ProjZ.x );
        // The receiver's own plane can't stand between it and the light
        if ( behind > 0.5 && behind < thickness && dot( N, ViewPos( s, d ) ) >= planeW )
        {
            const float reach = 1.0 - smoothstep( 0.55, 1.0, t / MarchLength );
            const float fade = saturate( ( Range - p.z ) / ( Range * 0.35 ) );
            OutMask[id.xy] = 1.0 - saturate( Strength * reach * fade );
            return;
        }
    }
}
