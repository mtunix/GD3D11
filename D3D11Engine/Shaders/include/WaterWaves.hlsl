#ifndef WATER_WAVES_HLSL
#define WATER_WAVES_HLSL
// Wave normals and the geometry reflection ray, shared by ShadeWater and the D3D12 ray-traced reflection pass
// (WaterRT.hlsl), which must trace exactly the ray the pixel shader later looks up. The includer defines
// WaterDistortion( float2 uv ).

static const float3 WATER_UP = float3( 0.0f, 1.0f, 0.0f );

static const float DIST_SMALL_SPEED  = -0.01f;
static const float DIST_SMALL_AMOUNT = 0.01f;
static const float DIST_SMALL_SCALE  = 0.3f;
static const float DIST_BIG_SCALE    = 0.1f;
static const float DIST_BIG_SPEED    = -0.005f;

static const float WATER_FLOW_FULL = 20.0f;   // world units per second from which the current replaces the drift

float WaterSmootherStep01( float t )
{
    t = saturate( t );
    return t * t * t * ( t * ( t * 6.0f - 15.0f ) + 10.0f );
}

static const float2 DIST_MIRROR = float2( -1, 0.7 );   // the second octave of each wave scale

// The current at a pixel; amount = 0 on calm water, where the ripples only drift
struct WaterCurrent { float2 velocity; float amount; float phase; };

// flow = world units per second, p = worldPos.xz / 1000
WaterCurrent WaterCurrentAt( float2 p, float2 flow )
{
    WaterCurrent c;
    c.velocity = flow * 0.001f;
    c.amount = 0.0f;
    c.phase = 0.0f;
    [branch] if ( any( flow != 0.0f ) )
    {
        c.amount = saturate( length( flow ) / WATER_FLOW_FULL );
        c.phase = 0.15f * ( sin( p.x * 1.1f ) + sin( p.y * 0.9f ) );   // so the surface does not fade everywhere at once
    }
    return c;
}

// The two octaves of a wave scale. In a current each rides along for one period, half a period apart, and only shows
// around its middle: the travel stays bounded, and the cross-fade costs no texture reads beyond the calm water's.
float3 WaterWaveOctaves( float2 p, float time, float scale, float speed, float mirrorSpeed, WaterCurrent current, float period )
{
    float2 pA = p;
    float2 pB = p;
    float2 driftTime = time;
    float2 weight = 1.0f;
    [branch] if ( current.amount > 0.0f )
    {
        float2 age = frac( time / period + current.phase + float2( 0.0f, 0.5f ) ) - 0.5f;
        float2 travel = age * period;
        pA -= current.velocity * travel.x;
        pB -= current.velocity * travel.y;
        driftTime -= travel * current.amount;
        // Normalized to the calm water's variance, so the ripples keep their strength through the fade
        weight = lerp( 1.0f, 1.0f - 2.0f * abs( age ), current.amount );
        weight *= 1.41421356f * rsqrt( dot( weight, weight ) );
    }
    float3 d = ( WaterDistortion( pA * scale + driftTime.x * speed ) * 2 - 1 ) * weight.x;
    d += ( WaterDistortion( pB * DIST_MIRROR * scale + driftTime.y * speed * mirrorSpeed ) * 2 - 1 ) * weight.y;
    return d * 0.5f;
}

// Wave distortion in [-1, 1]; worldTexCoord = worldPos.xz / 1000
float3 WaterSmallDistortion( float2 worldTexCoord, float time, WaterCurrent current )
{
    return WaterWaveOctaves( worldTexCoord, time, DIST_SMALL_SCALE, DIST_SMALL_SPEED, 2.0f, current, 3.5f );
}

float3 WaterBigDistortion( float2 worldTexCoord, float time, WaterCurrent current )
{
    return WaterWaveOctaves( worldTexCoord, time, DIST_BIG_SCALE, DIST_BIG_SPEED, 1.2f, current, 5.0f );
}

float3 WaterWaveNormal( float3 distortion ) { return normalize( distortion.xzy * float3( 1, 10, 1 ) ); }

// The ray SSR and ray tracing follow: the big waves, flattened toward the horizon
float3 WaterGeometryReflectionDir( float3 viewDirection, float3 wavesFres, float surfaceViewDistance )
{
    float normalSmooth = 0.34f + 0.18f * WaterSmootherStep01( ( surfaceViewDistance - 1500.0f ) / 12000.0f );
    return reflect( viewDirection, normalize( lerp( wavesFres, WATER_UP, normalSmooth ) ) );
}

#endif // WATER_WAVES_HLSL
