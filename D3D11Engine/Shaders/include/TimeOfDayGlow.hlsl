#ifndef TIME_OF_DAY_GLOW_HLSL
#define TIME_OF_DAY_GLOW_HLSL

// Time-of-day haze glow toward a low sun (GSky::UpdateTimeOfDayGrade's SunGlow, 0 = off): a broad forward-
// scattering lobe plus a tighter halo, both in gamma space, added to the fog colour before it is composited.
float3 TimeOfDaySunGlow( float3 glow, float3 sunDir, float3 viewVec )
{
    [branch]
    if ( max( glow.r, max( glow.g, glow.b ) ) <= 0.0 )
        return 0.0;
    float mu = saturate( dot( normalize( viewVec ), sunDir ) );
    float mu2 = mu * mu, mu4 = mu2 * mu2, mu8 = mu4 * mu4;
    return glow * ( 0.55 * mu4 + 0.9 * mu8 * mu8 * mu8 );
}

#endif
