#pragma once
#include "GothicAPI.h"
#include "WorldMeshSection.h"
#include "WorldObjects.h"
#include "zCMaterial.h"

/** Walks the world mesh's CPU triangles for the fields baked from it (ShoreField.cpp, RiverField.cpp). */
namespace WorldTriangles {
    enum class EKind { Skip, Water, Ground };

    inline EKind ClassifyMesh( const MeshKey& key ) {
        if ( !key.Info ) return EKind::Skip;
        if ( key.Info->IsWater() ) return EKind::Water;
        switch ( key.Info->MaterialType ) {
        case MaterialInfo::MT_Portal:
        case MaterialInfo::MT_WaterfallFoam:
        case MaterialInfo::MT_FullAlpha:
            return EKind::Skip;
        default:
            break;
        }
        if ( key.Material ) {
            const auto alphaFunc = key.Material->GetAlphaFunc();
            if ( alphaFunc > zRND_ALPHA_FUNC_NONE && alphaFunc != zRND_ALPHA_FUNC_TEST ) return EKind::Skip;
        }
        return EKind::Ground;
    }

    /** Calls visit( key, mesh ) for every world mesh. */
    template <typename Visit>
    void ForEachMesh( const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections, Visit&& visit ) {
        for ( const auto& [sx, row] : sections ) {
            for ( const auto& [sz, section] : row ) {
                for ( const auto& [key, mesh] : section.WorldMeshes ) {
                    if ( mesh ) visit( key, *mesh );
                }
            }
        }
    }

    /** Calls visit( a, b, c, triangle ) for every triangle of the mesh; triangle = its first index / 3. */
    template <typename Visit>
    void ForEachTriangle( const WorldMeshInfo& mesh, Visit&& visit ) {
        const std::vector<WorldVertexCPU>* cpu = mesh.GetCpuVertices();
        const size_t vertexCount = cpu ? cpu->size() : mesh.Vertices.size();
        auto position = [&]( VERTEX_INDEX i ) -> const XMFLOAT3& {
            return cpu ? ( *cpu )[i].Position : mesh.Vertices[i].Position;
        };
        for ( size_t i = 0; i + 2 < mesh.Indices.size(); i += 3 ) {
            const VERTEX_INDEX i0 = mesh.Indices[i], i1 = mesh.Indices[i + 1], i2 = mesh.Indices[i + 2];
            if ( i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount ) continue;
            visit( position( i0 ), position( i1 ), position( i2 ), i / 3 );
        }
    }
}
