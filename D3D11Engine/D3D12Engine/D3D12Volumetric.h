#pragma once
#include "../RHI/Rhi.h"
// Volumetric light for the D3D12/Vulkan backend (Shaders/D3D12/Volumetric.hlsl): sun and moon shafts through the shadow
// cascades and the glow of torches, lamps, fires and spells through their shadow cubes, in a grid of froxels that
// follows the camera. Filled once per frame after the shadow passes, added to the scene after fog and mist;
// everything blended later adds its own share through include/VolumetricLight.hlsl.
#include <d3d12.h>
#include <wrl/client.h>
#include <DirectXMath.h>
#include <cstdint>

class D3D12GraphicsEngine;
class D3D12RenderGraph;
struct GPULight;

class D3D12Volumetric {
public:
    void Attach( D3D12GraphicsEngine& engine ) { m_E = &engine; }

    /** Fills this frame's grid on the open command list. After FinishReadState, GenerateFogZones and the depth prepass. */
    void Generate();
    /** The fullscreen add; the last pass of the fog graph, also when nothing else of that graph runs. */
    void AddCompositePass( D3D12RenderGraph& graph );

    /** The setting is on and everything the feature needs exists: known before the frame's shadows are placed. */
    bool Wanted() const;
    /** Wanted, and a sun or moon could shine through the air: the near cascades must stay drawn. */
    bool WantsSun() const;
    /** The grid for the current size could not be created; Generate() tries again when the size changes. */
    bool GridFailed() const { return m_FailedGrid.Width != 0; }
    /** This frame's lights in buffer order, once they are final: remembers which of them glow. */
    void SetLights( const GPULight* lights, UINT count );
    /** Generate ran this frame. */
    bool Active() const { return m_FrameCbvSlot != UINT_MAX; }
    /** ... and holds sunlight or moonlight: god rays and the fog's glaze make room for it. */
    bool SunActive() const { return Active() && m_SunActive; }
    /** Heap CBV of VolumetricFrameData, UINT_MAX = off this frame. */
    UINT FrameCbvSlot() const { return m_FrameCbvSlot; }

    /** Drops the accumulated sun visibility and the eased lamp presence (world load, camera cut). */
    void ResetHistory() { m_HistoryValid = false; m_LampPresence = -1.0f; }
    void Release();

    // What is left of the effects that show the same light; 1 while this one is off
    float GodRayScale() const;
    float GlazeScale() const;
    /** 0..1, how far the lamps' glow replaces the fog's probe glow. Once per frame: eases toward the nearest lamps,
        whichever way the camera looks. */
    float UpdateLampPresence();

private:
    static constexpr UINT kMaxFrames = 3;   // >= D3D12GraphicsEngine::kBackBufferMax
    static constexpr UINT kGlowWords = 32;  // one bit per light of the cluster grid (MASK_WORDS)

    struct GridDesc {
        UINT Width = 0, Height = 0, Slices = 0, FroxelPx = 0;
        bool operator==( const GridDesc& ) const = default;
    };
    struct Volume {
        Microsoft::WRL::ComPtr<Rhi::Resource> Res;
        UINT Srv = UINT_MAX, Uav = UINT_MAX;
    };
    struct FrameCB {
        Microsoft::WRL::ComPtr<Rhi::Resource> Res;
        uint8_t* Mapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS Gpu = 0;
        UINT CbvSlot = UINT_MAX;   // VolumetricFrameData
    };

    bool EnsureResources( const GridDesc& grid );
    bool CreateVolume( Volume& volume, const GridDesc& grid, DXGI_FORMAT format, D3D12_RESOURCE_STATES state, const wchar_t* name );
    void ReleaseVolume( Volume& volume );
    DirectX::XMFLOAT3 SunRadiance();   // linear colour of the shafts, 0 = none; sets m_SunPresence

    D3D12GraphicsEngine* m_E = nullptr;
    UINT m_FrameCbvSlot = UINT_MAX;
    bool m_SunActive = false;
    bool m_HistoryValid = false;
    bool m_HistoryDark = false;        // the sun pass rested last frame: the history counts as 0 everywhere
    UINT m_DarkFrames = 0;             // frames the view has been enclosed, up to kDarkFrames

    GridDesc m_Grid, m_FailedGrid;     // created, and the one that could not be
    Volume m_Sun[2], m_Local, m_Volume;
    FrameCB m_FrameCB[kMaxFrames];
    UINT m_SunCurrent = 0;             // m_Sun written last

    uint32_t m_GlowMask[kGlowWords] = {};
    uint32_t m_GlowOccupancy = 0;      // bit w = m_GlowMask[w] has lights

    // 0..1, so that what shows the same light makes room gradually
    float m_SunPresence = 0.0f, m_LampPresence = -1.0f;   // lamps: below 0 = snap to the next target
    size_t m_LastPresenceFrame = 0;
    DirectX::XMFLOAT3 m_LastPresenceCamera = {};
    float m_SunOpenCut = 0.0f;   // this frame's VolumetricFrameData::SunOpenCut

    // What the accumulated sun visibility was made with
    size_t m_LastSunFrame = 0;
    uint32_t m_JitterFrame = 0;
    float m_LastSliceScale = 0.0f;
    DirectX::XMFLOAT3 m_LastSunDir = {}, m_LastCamera = {}, m_LastForward = {};
    DirectX::XMFLOAT4X4 m_LastViewProj = {};
};
