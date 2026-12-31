#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

/** Works out where a world's rivers flow, from the water and ground geometry alone. Knows nothing of the engine, so
    the same file also builds into an offline test tool. Units: world units (cm) and seconds. */
namespace RiverFlow {
    /** Cells a side of an atlas tile, plus a border cell all around (RIVER_TILE_CELLS in RiverField.hlsl). */
    constexpr int kTileCells = 30;
    constexpr int kTileTexels = kTileCells + 2;

    struct Vec3 { float x, y, z; };

    /** RGBA16F atlas. Its first GridWidth * GridHeight texels are the directory: xy = first texel of a world tile, -1 = no current.
        A tile's texel: xy = current in world units per second (world xz), z = height of its water surface, w = white water 0..1. */
    struct Field {
        int Width = 0, Height = 0;            // atlas size in texels
        int GridWidth = 0, GridHeight = 0;    // directory size in tiles
        float MinX = 0.0f, MinZ = 0.0f;       // world corner of tile (0, 0)
        float Cell = 0.0f;                    // world units per texel
        std::vector<uint16_t> Texels;         // 4 half floats per texel
        // For the log
        int Rivers = 0, FlowingCells = 0, Tiles = 0;
        float MaxSpeed = 0.0f;
    };

    /** Order of use: the constructor with the bounds of all water, AddWater for every water triangle, AddGround for every
        opaque triangle, Solve. Everything is freed with the object. */
    class Baker {
    public:
        Baker( float minX, float minZ, float maxX, float maxZ );
        ~Baker();

        /** scrollX/Z: velocity of the material's scrolling texture over the ground (world units per second), 0 if it doesn't scroll. */
        void AddWater( const Vec3& a, const Vec3& b, const Vec3& c, float scrollX, float scrollZ );
        void AddGround( const Vec3& a, const Vec3& b, const Vec3& c );

        /** Null when nothing in the world flows. */
        std::unique_ptr<Field> Solve();
        /** Why Solve gave up, null if it didn't. */
        const char* Problem() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m;
    };
}
