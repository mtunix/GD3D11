/*  BspRaySSE: rays against the polygons of a BSP leaf reject four planes at once on SSE2 instead of one per call.

    What: the nearest-hit loop of a leaf (G2 2.6 0x00531D30, G1 1.08k 0x0051F2A0) calls the one-sided ray/polygon test
    (0x005B9B20 / 0x00598060) for each polygon of the leaf or, in G2 for leaves of more than 500, for each one its
    octree collects. A port first tests the planes of four polygons together, drops the clear misses and hands the
    others to that test, in the engine's order. Two-sided rays (flag 0x400) run the engine's loop.

    Why it is exact: we only leave out polygons the test is sure to refuse at the plane (RayPlaneTest.h says why), where
    it writes nothing anyone reads. The ray is computed on x87 as the engine does. -GBSPRAYVERIFY runs both loops for
    every leaf and compares the result, the hit polygon and the hit point, also the scratch one of a miss.

    Why it helps: 13 to 37 thousand such tests per frame in Khorinis, about 90% of which fail at the plane.  */
#include "RayPlaneTest.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>

namespace Gdx::Fixes {
    namespace {
        using namespace RayTest;

        constexpr Code kFunctions_G2[] = {
            { 0x00531D30, "\x83\xEC\x28\x53\x55\x8B\xD9\x8B\x4B\x20\x33\xED\x3B\xCD\x56\x57\x89\x54\x24\x14\x0F\x84\xBE\x02"sv },
        };
        constexpr Code kFunctions_G1[] = {
            { 0x0051F2A0, "\x83\xEC\x28\x8B\x44\x24\x2C\xD9\x00\x53\x55\x8B\xEA\xD8\x65\x00\x8B\x1D\x78\x30\x87\x00\xD9\x40"sv },
        };
        constexpr CodeRange kReplaced_G2[] = {
            { 0x00531D30, 0x2E4, 0x154587AC },
        };
        constexpr CodeRange kReplaced_G1[] = {
            { 0x0051F2A0, 0x19E, 0x54716CAD },
        };
        // zCMeshOctreeNode: collects the polygons of the nodes the current ray meets
        constexpr Code kCalled_G2[] = {
            { 0x0053AFF0, "\x83\xEC\x18\x53\x55\x56\x8B\x74\x24\x28\x57\x8B\x7C\x24\x30\x8A"sv },
        };

        struct Polygon {               // zCPolygon, the same in both games
            const void* vertices;
            int polyNearIndex;
            Plane plane;
            const char* material;
            char gap1C[0x15];
            uint8_t flags;             // bits 0 and 1: portal
        };
        static_assert( offsetof( Polygon, plane ) == 0x08 && offsetof( Polygon, material ) == 0x18 && offsetof( Polygon, flags ) == 0x31 );

        struct Leaf {                  // zCBspLeaf
            char gap00[0x1C];
            Polygon* const* polygons;
            int numPolygons;
        };
        static_assert( offsetof( Leaf, polygons ) == 0x1C && offsetof( Leaf, numPolygons ) == 0x20 );

        struct PolygonArray { Polygon** data; int allocated, count; };   // zCArray

        struct Layout {
            uintptr_t polygonTest;
            const int* traceFlags;
            const int* ignorePortals;         // refuse polygons with flags & 3
            const int* ignoreWater;           // refuse material group 5
            const int* ignoreTransparent;     // refuse all but opaque materials
            const int* testNoCollDet;         // G2 only: accept materials without collision too
            const Polygon** hitPolygon;
            size_t materialFlags, materialAlphaFunc;
        };
        const Layout kLayoutG2 = { 0x005B9B20, reinterpret_cast<const int*>( 0x008D7E60 ), reinterpret_cast<const int*>( 0x008D4A0C ),
            reinterpret_cast<const int*>( 0x008D49E0 ), reinterpret_cast<const int*>( 0x008D4A3C ), reinterpret_cast<const int*>( 0x008D7E98 ),
            reinterpret_cast<const Polygon**>( 0x008D7E8C ), 0x70, 0x74 };
        constexpr int kNever = 0;
        const Layout kLayoutG1 = { 0x00598060, reinterpret_cast<const int*>( 0x00873078 ), reinterpret_cast<const int*>( 0x0086FC24 ),
            reinterpret_cast<const int*>( 0x0086FC04 ), reinterpret_cast<const int*>( 0x0086FC50 ), &kNever,
            reinterpret_cast<const Polygon**>( 0x00873084 ), 0x6C, 0x70 };

        // G2: the array the octree collects into, and the guard bit of its static initialiser
        PolygonArray* const kCollected = reinterpret_cast<PolygonArray*>( 0x008D7E64 );
        const uint8_t* const kCollectedGuard = reinterpret_cast<const uint8_t*>( 0x008D49E8 );

        constexpr int kTwoSided = 0x400;
        constexpr float kNoHit = 9999.0f;

        using PolygonTestFn = int( __fastcall* )( const Polygon*, const Float3* origin, const Float3* ray, Float3* hit, float* alpha );
        using CollectFn = void( __fastcall* )( const void* octree, void*, PolygonArray*, const void* node );
        using NearestHitG2Fn = int( __fastcall* )( const Leaf*, const Float3* origin, const Float3* end, Float3* hit, const char* octree );
        using NearestHitG1Fn = int( __fastcall* )( const Leaf*, const Float3* origin, const Float3* end, Float3* hit );
        NearestHitG2Fn g_nearestHitG2;
        NearestHitG1Fn g_nearestHitG1;
        Layout g_layout;

        /** ray = ( end - origin ) * 1.001 as the engine rounds it: only z goes through memory in between. */
        void EngineRay( const Float3* origin, const Float3* end, Float3* ray ) {
            static const float kLonger = 1.001f;
            __asm {
                mov eax, end
                mov edx, origin
                mov ecx, ray
                fld dword ptr [eax]
                fsub dword ptr [edx]
                fmul kLonger
                fstp dword ptr [ecx]
                fld dword ptr [eax + 4]
                fsub dword ptr [edx + 4]
                fmul kLonger
                fstp dword ptr [ecx + 4]
                fld dword ptr [eax + 8]
                fsub dword ptr [edx + 8]
                fstp dword ptr [ecx + 8]
                fld dword ptr [ecx + 8]
                fmul kLonger
                fstp dword ptr [ecx + 8]
            }
        }

        /** The engine's filters for a hit polygon. */
        bool IsHittable( const Polygon& polygon ) {
            if ( *g_layout.ignorePortals && ( polygon.flags & 3 ) ) return false;
            const char* material = polygon.material;
            if ( *reinterpret_cast<const int*>( material + 0x40 ) == 5 ) {   // matGroup: water
                if ( *g_layout.ignoreWater ) return false;
            } else if ( *g_layout.ignoreTransparent ) {
                if ( material[g_layout.materialAlphaFunc] != 1 ) return false;   // zRND_ALPHA_FUNC_NONE
                const char* texture = *reinterpret_cast<const char* const*>( material + 0x34 );
                if ( texture && ( texture[0x88] & 1 ) ) return false;        // hasAlpha
            }
            return !( material[g_layout.materialFlags] & 0x10 ) || *g_layout.testNoCollDet;   // noCollDet
        }

        int TracePolygons( Polygon* const* polygons, int count, const Float3* origin, const Float3* end, Float3* hit ) {
            Float3 ray;
            EngineRay( origin, end, &ray );
            const RayPlaneTest test( *origin, ray );
            const auto polygonTest = reinterpret_cast<PolygonTestFn>( g_layout.polygonTest );
            float best = kNoHit;
            const Polygon* bestPolygon = nullptr;
            Float3 bestHit{};
            for ( int first = 0; first < count; first += 4 ) {
                Polygon* const* p = polygons + first;
                unsigned lanes = 0xF;
                Polygon* tail[4];
                if ( const int left = count - first; left < 4 ) {   // repeat the last polygon, read nothing behind it
                    for ( int i = 0; i < 4; ++i ) tail[i] = p[std::min( i, left - 1 )];
                    p = tail;
                    lanes = ( 1u << left ) - 1;
                } else if ( left >= 12 ) {   // polygons lie scattered in memory
                    for ( int i = 8; i < 12; ++i ) _mm_prefetch( reinterpret_cast<const char*>( &p[i]->plane ), _MM_HINT_T0 );
                }
                for ( lanes &= test.MayHit( &p[0]->plane, &p[1]->plane, &p[2]->plane, &p[3]->plane ); lanes; lanes &= lanes - 1 ) {
                    const Polygon* polygon = p[std::countr_zero( lanes )];
                    float alpha;
                    if ( !polygonTest( polygon, origin, &ray, hit, &alpha ) || !( alpha < best ) || !IsHittable( *polygon ) ) continue;
                    best = alpha;
                    bestPolygon = polygon;
                    bestHit = *hit;
                }
            }
            if ( !( best < kNoHit ) ) return FALSE;
            *g_layout.hitPolygon = bestPolygon;
            *hit = bestHit;
            return TRUE;
        }

        /** Two-sided rays, and a hit buffer over the ray's origin, which the engine would read back. */
        bool NeedsEngine( const Float3* origin, const Float3* hit ) {
            return ( *g_layout.traceFlags & kTwoSided )
                || reinterpret_cast<uintptr_t>( hit ) - reinterpret_cast<uintptr_t>( origin ) + 11 < 23;
        }

        int __fastcall NearestHitG2( const Leaf* leaf, const Float3* origin, const Float3* end, Float3* hit, const char* octree ) {
            if ( !leaf->numPolygons ) return FALSE;
            if ( NeedsEngine( origin, hit ) || ( octree && !( *kCollectedGuard & 1 ) ) ) return g_nearestHitG2( leaf, origin, end, hit, octree );
            if ( !octree ) return TracePolygons( leaf->polygons, leaf->numPolygons, origin, end, hit );
            kCollected->count = 0;
            reinterpret_cast<CollectFn>( kCalled_G2[0].Address )( octree, nullptr, kCollected, octree + 4 );
            return TracePolygons( kCollected->data, kCollected->count, origin, end, hit );
        }

        int __fastcall NearestHitG1( const Leaf* leaf, const Float3* origin, const Float3* end, Float3* hit ) {
            if ( NeedsEngine( origin, hit ) ) return g_nearestHitG1( leaf, origin, end, hit );
            return TracePolygons( leaf->polygons, leaf->numPolygons, origin, end, hit );
        }

        struct VerifyStats { uint32_t rays, octree, engineOnly, hits, mismatches; int64_t oursTicks, engineTicks; } g_verifyStats{};

        struct Outcome {
            int result;
            const Polygon* polygon;
            Float3 hit;
        };

        /** Runs both loops from the same state; the engine's outcome stays. */
        template<class Ours, class Engine>
        int Verify( const Leaf* leaf, const Float3* origin, const Float3* end, Float3* hit, bool octree, const Ours& ours, const Engine& engine ) {
            VerifyStats& stats = g_verifyStats;
            if ( NeedsEngine( origin, hit ) ) {
                ++stats.engineOnly;
                return engine();
            }
            const uint32_t n = ++stats.rays;
            stats.octree += octree;
            const Outcome before = { 0, *g_layout.hitPolygon, *hit };
            Outcome outcome[2];
            for ( uint32_t pass = 0; pass < 2; ++pass ) {   // alternate the order: the second one finds warm caches
                const uint32_t isOurs = ( pass ^ n ) & 1;
                *g_layout.hitPolygon = before.polygon;
                *hit = before.hit;
                LARGE_INTEGER t0, t1;
                QueryPerformanceCounter( &t0 );
                const int result = isOurs ? ours() : engine();
                QueryPerformanceCounter( &t1 );
                ( isOurs ? stats.oursTicks : stats.engineTicks ) += t1.QuadPart - t0.QuadPart;
                outcome[isOurs] = { result, *g_layout.hitPolygon, *hit };
            }
            *g_layout.hitPolygon = outcome[0].polygon;
            *hit = outcome[0].hit;
            stats.hits += outcome[0].result != 0;
            if ( memcmp( &outcome[0], &outcome[1], sizeof( Outcome ) ) != 0 && ++stats.mismatches <= 20 )
                Wrn( "BspRaySSE verify: leaf {} ({} polygons), origin {} {} {}, end {} {} {}: engine {} {} at {} {} {}, ours {} {} at {} {} {}",
                    static_cast<const void*>( leaf ), leaf->numPolygons, origin->x, origin->y, origin->z, end->x, end->y, end->z,
                    outcome[0].result, static_cast<const void*>( outcome[0].polygon ), outcome[0].hit.x, outcome[0].hit.y, outcome[0].hit.z,
                    outcome[1].result, static_cast<const void*>( outcome[1].polygon ), outcome[1].hit.x, outcome[1].hit.y, outcome[1].hit.z );
            if ( ( n & 0xFFFF ) == 0 ) {
                LARGE_INTEGER frequency;
                QueryPerformanceFrequency( &frequency );
                const double us = 1e6 / frequency.QuadPart / n;
                Inf( "BspRaySSE verify: {} rays ({} hits, {} through an octree, {} more left to the engine), {} mismatches; engine {:.2f} us/ray, ours {:.2f} us/ray",
                    n, stats.hits, stats.octree, stats.engineOnly, stats.mismatches, stats.engineTicks * us, stats.oursTicks * us );
            }
            return outcome[0].result;
        }

        int __fastcall VerifyNearestHitG2( const Leaf* leaf, const Float3* origin, const Float3* end, Float3* hit, const char* octree ) {
            return Verify( leaf, origin, end, hit, octree != nullptr, [&] { return NearestHitG2( leaf, origin, end, hit, octree ); },
                [&] { return g_nearestHitG2( leaf, origin, end, hit, octree ); } );
        }

        int __fastcall VerifyNearestHitG1( const Leaf* leaf, const Float3* origin, const Float3* end, Float3* hit ) {
            return Verify( leaf, origin, end, hit, false, [&] { return NearestHitG1( leaf, origin, end, hit ); },
                [&] { return g_nearestHitG1( leaf, origin, end, hit ); } );
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            const bool g2 = game == GameG2_26, verify = CommandLineHas( "-GBSPRAYVERIFY" );
            // Both must be the engine's, the test may also be ours: we would bypass another module's patch or hook.
            // ddraw.dll hooks the G1 loop too, but only after it has loaded us.
            if ( FixResult check = CheckRanges( PerGame( game, kReplaced_G2, kReplaced_G1 ) ); !check.Applied ) return check;
            if ( !RayPolyTestIsKnown( game ) ) return FixResult::Skip( "another module changed or hooked the ray/polygon test" );
            if ( FixResult check = CheckCode( kCalled_G2 ); g2 && !check.Applied ) return check;
            g_layout = g2 ? kLayoutG2 : kLayoutG1;
            g_nearestHitG2 = reinterpret_cast<NearestHitG2Fn>( f[0].Address );
            g_nearestHitG1 = reinterpret_cast<NearestHitG1Fn>( f[0].Address );
            HookTransaction tx( "BspRaySSE" );
            if ( g2 ) tx.Attach( reinterpret_cast<void**>( &g_nearestHitG2 ), reinterpret_cast<void*>( verify ? &VerifyNearestHitG2 : &NearestHitG2 ), f[0].Bytes );
            else tx.Attach( reinterpret_cast<void**>( &g_nearestHitG1 ), reinterpret_cast<void*>( verify ? &VerifyNearestHitG1 : &NearestHitG1 ), f[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef BspRaySSE = {
        "BspRaySSE", "Rays against the world: four polygon planes at once on SSE2 before the engine's own test (exact)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
