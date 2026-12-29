#pragma once
#include "pch.h"
#include <array>
#include <vector>

/** Lightning as a light (D3D12/Vulkan). Turns the flash and the bolts of Gothic's thunderstorm into strikes: a direction and
    a brightness that flickers and fades. Knows no renderer and no Gothic objects; GSky feeds it and hands its light out. */
class StormLightning {
public:
    /** A bolt Gothic draws this frame. bolt only tells it from the others, toBolt points from the camera to its middle. */
    void AddBolt( const void* bolt, const XMFLOAT3& toBolt );

    /** Once per frame, dt = 0 while the game time stands still. storm: a thunderstorm rages, flash: Gothic's own flash is on. */
    void Update( float dt, bool storm, bool flash );

    /** 0..1, what the clouds and the haze show, distant glows included. */
    float GetSkyLight() const { return std::min( m_Fast + m_Slow, 1.0f ); }
    const XMFLOAT3& GetSkyDirection() const { return m_SkyDirection; }

    /** 0..1, how much of a strike the land gets as scattered light. */
    float GetStrikeLight() const { return m_LightsLand ? GetSkyLight() : 0.0f; }

    /** 0..1, the strike's direct light: exactly 0 as soon as it would not show any more. */
    float GetDirectLight() const { return std::max( 0.0f, ( GetStrikeLight() - kDirectEnd ) / ( 1.0f - kDirectEnd ) ); }

    /** Direction toward the strike as a light for the land: higher up than the bolt, so the shadows stay on the ground. */
    const XMFLOAT3& GetLandDirection() const { return m_LandDirection; }

private:
    static constexpr float kDirectEnd = 0.07f;

    void Strike( const XMFLOAT3* toBolt );
    void DistantGlow();
    void Aim( float azimuth, float skyElevation, float landElevation );
    void Stroke( float power );

    /** At most three peaks in any second, whatever the storm does: more can trigger photosensitive epilepsy. */
    bool MayStroke() const { return m_PeakAge[0] >= 1.0f; }

    struct Pending { float Delay = 0.0f, Power = 0.0f; };   // a return stroke to come, Delay 0 = none

    float m_Fast = 0.0f, m_Slow = 0.0f;                     // the stroke itself and its afterglow
    bool m_LightsLand = false;                              // false for a glow inside distant clouds
    XMFLOAT3 m_SkyDirection = { 0.0f, 1.0f, 0.0f };
    XMFLOAT3 m_LandDirection = { 0.0f, 1.0f, 0.0f };
    Pending m_Return;
    std::array<float, 3> m_PeakAge = { 10.0f, 10.0f, 10.0f };   // seconds since the last peaks, see Stroke
    float m_SinceStrike = 10.0f;
    float m_FlashWait = 0.0f;                               // a flash still waiting for its bolt
    float m_NextGlow = 3.0f;
    bool m_LastFlash = false;
    std::vector<std::pair<const void*, XMFLOAT3>> m_Bolts;  // this frame's, Update clears them
    std::vector<const void*> m_LastBolts;
};
