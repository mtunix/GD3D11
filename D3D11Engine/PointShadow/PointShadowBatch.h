#pragma once
// Every point-light caster pass of a frame, drawn together. Queueing a pass collects its casters into storage all passes
// share; Flush then draws depth target by depth target (a cube, a face or a whole shared array), each with its casters
// type by type, so a target is bound once and shaders change at most three times in it.

#include "../pch.h"
#include "../ConstantBufferPool.h"
#include <functional>

class zCMaterial;
class zCTexture;

namespace PointShadowCasters {
    class CubeRenderScope;
    struct CasterPass;
}

/** One mesh draw of a caster, resolved once per point-light pass. */
struct CasterMeshDraw {
    ID3D11Buffer* VertexBuffer = nullptr;
    ID3D11Buffer* IndexBuffer = nullptr;   // null: non-indexed
    UINT Count = 0;
    UINT Offset = 0;
    zCTexture* AlphaTexture = nullptr;     // null: opaque, drawn without a pixel shader
    zCMaterial* Material = nullptr;        // for the alpha cutout's texAniMap scroll
};

/** A caster's constants in the frame's CB ring, shared by every target that draws it. */
struct PooledCB {
    ConstantBufferAllocation CB{};
    uint32_t Generation = 0;   // ConstantBufferPool::GetGeneration, which starts at 1
};

namespace PointShadowBatch {

    /** Drops everything queued. The queued draws point at meshes a later pass may release, so they never outlive
        one DrawPointlightShadows. */
    void Begin();

    /** Collects the pass's casters now; nothing draws until Flush. */
    void Queue( const PointShadowCasters::CubeRenderScope& scope, const PointShadowCasters::CasterPass& pass );

    /** Runs after every phase 0 draw and before the phase 1 ones, e.g. to composite a static aside cube. */
    void AtPhaseBoundary( std::move_only_function<void()> action );

    /** Draws everything queued, phase 0 first, then resets. */
    void Flush();

} // namespace PointShadowBatch
