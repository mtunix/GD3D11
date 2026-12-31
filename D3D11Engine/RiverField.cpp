#include "pch.h"
#include "RiverField.h"
#include "BaseGraphicsEngine.h"
#include "Engine.h"
#include "GfxTexture.h"
#include "RiverFlow.h"
#include "WorldTriangles.h"
#include <chrono>

using namespace DirectX;

namespace {
    bool IsRiverWater( const MeshKey& key ) {
        return key.Info && ( key.Info->IsWater() || key.Info->MaterialType == MaterialInfo::MT_WaterfallFoam );
    }

    RiverFlow::Vec3 ToVec3( const XMFLOAT3& p ) { return { p.x, p.y, p.z }; }

    /** World xz box of all water. */
    struct Bounds {
        XMFLOAT2 Min = { FLT_MAX, FLT_MAX };
        XMFLOAT2 Max = { -FLT_MAX, -FLT_MAX };

        bool Empty() const { return Min.x > Max.x; }
        void Add( const XMFLOAT3& p ) {
            Min.x = std::min( Min.x, p.x ); Min.y = std::min( Min.y, p.z );
            Max.x = std::max( Max.x, p.x ); Max.y = std::max( Max.y, p.z );
        }
        bool Misses( const XMFLOAT3& lo, const XMFLOAT3& hi ) const {
            return hi.x < Min.x || lo.x > Max.x || hi.z < Min.y || lo.z > Max.y;
        }
        bool Misses( const XMFLOAT3& a, const XMFLOAT3& b, const XMFLOAT3& c ) const {
            return ( a.x < Min.x && b.x < Min.x && c.x < Min.x ) || ( a.x > Max.x && b.x > Max.x && c.x > Max.x )
                || ( a.z < Min.y && b.z < Min.y && c.z < Min.y ) || ( a.z > Max.y && b.z > Max.y && c.z > Max.y );
        }
    };
}

RiverField::~RiverField() = default;

std::unique_ptr<RiverField> RiverField::Bake( const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections ) {
    ZoneScoped;
    const auto start = std::chrono::steady_clock::now();
    auto elapsedMs = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - start ).count();
    };

    Bounds water;
    WorldTriangles::ForEachMesh( sections, [&]( const MeshKey& key, const WorldMeshInfo& mesh ) {
        if ( !IsRiverWater( key ) ) return;
        WorldTriangles::ForEachTriangle( mesh, [&]( const XMFLOAT3& a, const XMFLOAT3& b, const XMFLOAT3& c, size_t ) {
            water.Add( a );
            water.Add( b );
            water.Add( c );
        } );
    } );
    if ( water.Empty() ) {
        Logging::Inf( "River field: no water in this world" );
        return nullptr;
    }

    std::unique_ptr<RiverFlow::Field> flow;
    try {
        RiverFlow::Baker baker( water.Min.x, water.Min.y, water.Max.x, water.Max.y );
        WorldTriangles::ForEachMesh( sections, [&]( const MeshKey& key, const WorldMeshInfo& mesh ) {
            if ( !IsRiverWater( key ) ) return;
            WorldTriangles::ForEachTriangle( mesh, [&]( const XMFLOAT3& a, const XMFLOAT3& b, const XMFLOAT3& c, size_t triangle ) {
                const XMFLOAT2 scroll = triangle < mesh.WaterScroll.size() ? mesh.WaterScroll[triangle] : XMFLOAT2( 0.0f, 0.0f );
                baker.AddWater( ToVec3( a ), ToVec3( b ), ToVec3( c ), scroll.x, scroll.y );
            } );
        } );
        WorldTriangles::ForEachMesh( sections, [&]( const MeshKey& key, const WorldMeshInfo& mesh ) {
            if ( WorldTriangles::ClassifyMesh( key ) != WorldTriangles::EKind::Ground ) return;
            if ( mesh.HasBoundingBox && water.Misses( mesh.BoundingBox.Min, mesh.BoundingBox.Max ) ) return;
            WorldTriangles::ForEachTriangle( mesh, [&]( const XMFLOAT3& a, const XMFLOAT3& b, const XMFLOAT3& c, size_t ) {
                if ( !water.Misses( a, b, c ) ) baker.AddGround( ToVec3( a ), ToVec3( b ), ToVec3( c ) );
            } );
        } );
        flow = baker.Solve();
        if ( baker.Problem() ) Logging::Wrn( "River field: {}, rivers have no current ({} ms)", baker.Problem(), elapsedMs() );
    } catch ( const std::exception& e ) {   // out of memory
        Logging::Wrn( "River field: {}, rivers have no current", e.what() );
        return nullptr;
    }
    if ( !flow || flow->Width <= 0 || flow->Height <= 0 || flow->Cell <= 0.0f ) {
        Logging::Inf( "River field: nothing flows in this world, {} ms", elapsedMs() );
        return nullptr;
    }

    auto field = std::make_unique<RiverField>();
    if ( Engine::GraphicsEngine->CreateTexture( field->Texture ) != XR_SUCCESS || !field->Texture
        || field->Texture->Init( INT2( flow->Width, flow->Height ), GfxTexture::TF_R16G16B16A16_FLOAT, 1, flow->Texels.data(), "RiverField" ) != XR_SUCCESS ) {
        Logging::Wrn( "River field: texture creation failed ({}x{})", flow->Width, flow->Height );
        return nullptr;
    }
    field->Texture->SetDebugName( "RiverField" );
    field->Atlas = XMFLOAT4( 1.0f / flow->Width, 1.0f / flow->Height, static_cast<float>( flow->GridWidth ), static_cast<float>( flow->GridHeight ) );
    field->Corner = XMFLOAT2( flow->MinX, flow->MinZ );
    field->InvTileSize = 1.0f / ( flow->Cell * RiverFlow::kTileCells );

    Logging::Inf( "River field: {}x{} texels of {:.0f} units, {} rivers, {} flowing cells in {} tiles, up to {:.0f} units/s, {} ms",
        flow->Width, flow->Height, flow->Cell, flow->Rivers, flow->FlowingCells, flow->Tiles, flow->MaxSpeed, elapsedMs() );
    return field;
}
