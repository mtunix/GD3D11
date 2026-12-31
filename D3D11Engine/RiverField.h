#pragma once
#include <map>
#include <memory>

class GfxTexture;
struct WorldMeshSectionInfo;

/** The current of a world's rivers as a texture, baked from the world mesh by RiverFlow. The layout is RiverFlow::Field's;
    Shaders/include/RiverField.hlsl reads it. */
class RiverField {
public:
    ~RiverField();

    /** Null when nothing in the world flows, or the bake fails. */
    static std::unique_ptr<RiverField> Bake( const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections );

    GfxTexture* GetTexture() const { return Texture.get(); }

    /** RiverMapping in the shaders: xy = world xz of the field's corner, z = 1 / tile size in world units, w = strength. */
    DirectX::XMFLOAT4 GetMapping( float strength ) const { return { Corner.x, Corner.y, InvTileSize, strength }; }

    /** RiverAtlas in the shaders: xy = 1 / atlas size in texels, zw = directory size in tiles. */
    const DirectX::XMFLOAT4& GetAtlas() const { return Atlas; }

private:
    std::unique_ptr<GfxTexture> Texture;
    DirectX::XMFLOAT4 Atlas = {};
    DirectX::XMFLOAT2 Corner = {};
    float InvTileSize = 0.0f;
};
