/*  MeshRaySSE: rays against the triangles of a mesh reject four triangle planes at once on SSE2 instead of one on x87.

    What: zCProgMeshProto::TraceRay (G2 2.6 0x005C81A0, G1 1.08k 0x005A6290, also in zCMeshSoftSkin's vtable) calls the
    engine's one-sided ray/triangle test (0x005C7BF0 / 0x005A5CE0) for every triangle of every submesh; there is no
    hierarchy. It is detoured to a port of the same loop that first tests the planes of four triangles together, drops
    the clear misses and hands all others to the engine's test, in the engine's order. Two-sided rays (flag 0x400) run
    the engine's loop: the only such ray found in the exes (G2 0x0061AD71, G1 0x005ED941) ignores vobs and never gets here.

    Why it is exact: hits, hit points and alphas still come from the engine's own test; ours only leaves out triangles
    that test is sure to refuse. It computes nd = normal * ray and num = distance - normal * origin, rounds both to 32
    bits and refuses unless both sign bits are set and !( num < nd ). We drop a triangle if nd, num or nd - num is above
        eps = 2^-18 * size + 1e-20,  size = sum over xyz of |normal| * ( |origin| + |ray| ), plus |distance|.
    Counting roundings (nd: 3 here, 4 there; num: 4 and 5; one for nd - num) at 2^-23 each, the worst of any x87
    precision and rounding mode, the two sides differ by at most 10 * 2^-23 * size; eps is 32 of those units. 1e-20
    covers underflow. No limit on coordinates or normal lengths is needed: a product that overflows makes size infinite,
    and compares with an infinite or NaN eps or a NaN value are false, so the triangle goes to the engine. (With SSE
    flush-to-zero or directed rounding, which nothing here sets, that holds for values up to 1e17.)
    -GMESHRAYVERIFY runs the engine's loop next to every ray and compares the whole report and the result.

    Why it helps: floor, water and ceiling searches, camera and character collision shoot rays of up to 1 km through
    meshes, ~400 triangles per ray on average. At the Khorinis market that was ~9% of the main thread; a prototype of this fix
    took 4 to 6.6% off the CPU time per frame there.  */
#include "../Fixes.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <emmintrin.h>

namespace Gdx::Fixes {
    namespace {
        // [0] zCProgMeshProto::TraceRay, [1] its one-sided triangle test (called, not hooked)
        constexpr Code kFunctions_G2[] = {
            { 0x005C81A0, "\x83\xEC\x20\x8B\x54\x24\x30\x53\x8B\xD9\x8B\x4C\x24\x30\x8B\xC1\x25\x00\x04\x00\x00"sv },
            { 0x005C7BF0, "\x83\xEC\x24\x53\x89\x4C\x24\x0C\x8B\x4C\x24\x2C\x55\x8B\xEA\x8B\x45\x1C\x0F\xB7\x0C\x48"sv },
        };
        constexpr Code kFunctions_G1[] = {
            { 0x005A6290, "\x83\xEC\x20\x8B\x54\x24\x30\x53\x8B\xD9\x8B\x4C\x24\x30\x8B\xC1\x25\x00\x04\x00\x00"sv },
            { 0x005A5CE0, "\x83\xEC\x24\x53\x89\x4C\x24\x0C\x8B\x4C\x24\x2C\x55\x8B\xEA\x8B\x45\x1C\x0F\xB7\x0C\x48"sv },
        };

        // The zTRACERAY_* flags the function looks at
        enum : int { WantNormal = 0x80, IgnoreTransparent = 0x100, TestWater = 0x200, TwoSided = 0x400, FirstHit = 0x1000 };

        struct Float3 { float x, y, z; };
        struct Plane { float distance; Float3 normal; };

        // zCProgMeshProto::zCSubMesh, the same in both games
        struct SubMesh {
            const char* material;
            const void* triangles;
            int numTriangles;
            char gap0C[0x10];
            const uint16_t* planeIndices;   // one per triangle
            int numPlaneIndices;
            const Plane* planes;
            int numPlanes;
            char gap2C[0x2C];
        };
        static_assert( offsetof( SubMesh, numTriangles ) == 0x08 && offsetof( SubMesh, planeIndices ) == 0x1C
            && offsetof( SubMesh, planes ) == 0x24 && offsetof( SubMesh, numPlanes ) == 0x28 && sizeof( SubMesh ) == 0x58 );

        // zTTraceRayReport; TraceRay leaves foundPoly and foundVertex alone, a miss also foundIntersection
        struct Report {
            int foundHit;
            void* foundPoly;
            void* foundVob;
            Float3 foundIntersection;
            Float3 foundPolyNormal;
            void* foundVertex;
        };
        static_assert( sizeof( Report ) == 0x28 );

        using TraceRayFn = int( __fastcall* )( const char* mesh, void*, const Float3* origin, const Float3* ray, int flags, Report* );
        using TriangleFn = int( __fastcall* )( const char* mesh, const SubMesh*, int triangle, const Float3* origin,
            const Float3* ray, Float3* hit, float* alpha );
        TraceRayFn g_traceRay;
        TriangleFn g_triangle;
        size_t g_materialFlags, g_materialAlphaFunc;   // offsets in zCMaterial that differ between the games

        /** The engine's choice of submeshes a ray sees at all. */
        bool IsTested( const SubMesh& sub, int flags ) {
            if ( sub.numPlanes <= 0 ) return false;
            const char* material = sub.material;
            if ( *reinterpret_cast<const int*>( material + 0x40 ) == 5 ) {   // matGroup: water
                if ( !( flags & TestWater ) ) return false;
            } else if ( flags & IgnoreTransparent ) {
                if ( material[g_materialAlphaFunc] != 1 ) return false;      // zRND_ALPHA_FUNC_NONE
                const char* texture = *reinterpret_cast<const char* const*>( material + 0x34 );
                if ( texture && ( texture[0x88] & 1 ) ) return false;        // hasAlpha
            }
            return !( material[g_materialFlags] & 0x10 );                    // noCollDet
        }

        /** A ray spread over four lanes, tested against four planes at a time. */
        class PlaneTest {
        public:
            PlaneTest( const Float3& o, const Float3& d )
                : ox( _mm_set1_ps( o.x ) ), oy( _mm_set1_ps( o.y ) ), oz( _mm_set1_ps( o.z ) ),
                  dx( _mm_set1_ps( d.x ) ), dy( _mm_set1_ps( d.y ) ), dz( _mm_set1_ps( d.z ) ),
                  sx( _mm_add_ps( Abs( ox ), Abs( dx ) ) ), sy( _mm_add_ps( Abs( oy ), Abs( dy ) ) ), sz( _mm_add_ps( Abs( oz ), Abs( dz ) ) ) {}

            /** Bit i is set unless the engine's test is sure to refuse planes[index[i]] (see the header). */
            unsigned MayHit( const Plane* planes, const uint16_t* index ) const {
                __m128 w = _mm_loadu_ps( &planes[index[0]].distance );
                __m128 x = _mm_loadu_ps( &planes[index[1]].distance );
                __m128 y = _mm_loadu_ps( &planes[index[2]].distance );
                __m128 z = _mm_loadu_ps( &planes[index[3]].distance );
                _MM_TRANSPOSE4_PS( w, x, y, z );   // now distances and normals
                const __m128 nd = Dot( x, y, z, dx, dy, dz );
                const __m128 num = _mm_sub_ps( w, Dot( x, y, z, ox, oy, oz ) );
                const __m128 size = _mm_add_ps( Dot( Abs( x ), Abs( y ), Abs( z ), sx, sy, sz ), Abs( w ) );
                const __m128 eps = _mm_add_ps( _mm_mul_ps( size, _mm_set1_ps( 0x1p-18f ) ), _mm_set1_ps( 1e-20f ) );
                // eps < value, false for NaN: such a triangle is kept
                const __m128 miss = _mm_or_ps( _mm_or_ps( _mm_cmplt_ps( eps, nd ), _mm_cmplt_ps( eps, num ) ),
                    _mm_cmplt_ps( eps, _mm_sub_ps( nd, num ) ) );
                return ~static_cast<unsigned>( _mm_movemask_ps( miss ) ) & 0xF;
            }

        private:
            static __m128 Abs( const __m128& v ) { return _mm_andnot_ps( _mm_set1_ps( -0.0f ), v ); }
            static __m128 Dot( const __m128& ax, const __m128& ay, const __m128& az, const __m128& bx, const __m128& by, const __m128& bz ) {
                return _mm_add_ps( _mm_add_ps( _mm_mul_ps( ax, bx ), _mm_mul_ps( ay, by ) ), _mm_mul_ps( az, bz ) );
            }
            __m128 ox, oy, oz, dx, dy, dz;
            __m128 sx, sy, sz;   // |origin| + |ray| per axis
        };

        int __fastcall TraceRay( const char* mesh, void*, const Float3* origin, const Float3* ray, int flags, Report* report ) {
            if ( flags & TwoSided ) return g_traceRay( mesh, nullptr, origin, ray, flags, report );
            report->foundHit = 0;
            report->foundVob = nullptr;
            const auto* subMeshes = *reinterpret_cast<const SubMesh* const*>( mesh + 0xA4 );
            const int numSubMeshes = *reinterpret_cast<const int*>( mesh + 0xA8 );
            const PlaneTest test( *origin, *ray );
            float best = 999.0f;
            const Plane* bestPlane = nullptr;

            // With FirstHit a hit ends only its submesh, as in the engine: the last submesh with a hit wins
            const auto traceSubMesh = [&]( const SubMesh& sub ) {
                const int count = sub.numTriangles;
                for ( int first = 0; first < count; first += 4 ) {
                    const uint16_t* index = sub.planeIndices + first;
                    unsigned lanes = 0xF;
                    uint16_t tail[4];
                    if ( const int left = count - first; left < 4 ) {   // repeat the last triangle, read nothing behind it
                        for ( int i = 0; i < 4; ++i ) tail[i] = index[std::min( i, left - 1 )];
                        index = tail;
                        lanes = ( 1u << left ) - 1;
                    }
                    for ( lanes &= test.MayHit( sub.planes, index ); lanes; lanes &= lanes - 1 ) {
                        const int lane = std::countr_zero( lanes );
                        Float3 hit;
                        float alpha;
                        if ( !g_triangle( mesh, &sub, first + lane, origin, ray, &hit, &alpha ) ) continue;
                        if ( !( flags & FirstHit ) ) {
                            if ( !( alpha < best ) ) continue;   // the first of equal hits stays
                            best = alpha;
                        }
                        bestPlane = &sub.planes[index[lane]];
                        report->foundIntersection = hit;
                        report->foundHit = 1;
                        if ( flags & FirstHit ) return;
                    }
                }
            };
            for ( int i = 0; i < numSubMeshes; ++i )
                if ( IsTested( subMeshes[i], flags ) ) traceSubMesh( subMeshes[i] );

            if ( report->foundHit && ( flags & WantNormal ) ) report->foundPolyNormal = bestPlane->normal;
            return report->foundHit;
        }

        struct VerifyStats { uint32_t rays, twoSided, hits, mismatches; int64_t oursTicks, engineTicks; } g_verifyStats{};

        int __fastcall VerifyTraceRay( const char* mesh, void*, const Float3* origin, const Float3* ray, int flags, Report* report ) {
            VerifyStats& stats = g_verifyStats;
            if ( flags & TwoSided ) {
                ++stats.twoSided;
                return g_traceRay( mesh, nullptr, origin, ray, flags, report );
            }
            const uint32_t n = ++stats.rays;
            Report ours = *report;   // with the caller's bytes in the fields that stay untouched
            int oursResult = 0, engineResult = 0;
            for ( uint32_t pass = 0; pass < 2; ++pass ) {   // alternate the order: the second one finds warm caches
                LARGE_INTEGER start, end;
                QueryPerformanceCounter( &start );
                if ( ( pass ^ n ) & 1 ) oursResult = TraceRay( mesh, nullptr, origin, ray, flags, &ours );
                else engineResult = g_traceRay( mesh, nullptr, origin, ray, flags, report );
                QueryPerformanceCounter( &end );
                ( ( pass ^ n ) & 1 ? stats.oursTicks : stats.engineTicks ) += end.QuadPart - start.QuadPart;
            }
            if ( engineResult ) ++stats.hits;
            if ( ( oursResult != engineResult || memcmp( &ours, report, sizeof( ours ) ) != 0 ) && ++stats.mismatches <= 20 )
                Wrn( "MeshRaySSE verify: mesh {}, flags 0x{:X}, origin {} {} {}, ray {} {} {}: engine {} at {} {} {}, ours {} at {} {} {}",
                    static_cast<const void*>( mesh ), flags, origin->x, origin->y, origin->z, ray->x, ray->y, ray->z,
                    engineResult, report->foundIntersection.x, report->foundIntersection.y, report->foundIntersection.z,
                    oursResult, ours.foundIntersection.x, ours.foundIntersection.y, ours.foundIntersection.z );
            if ( ( n & 0x3FFF ) == 0 ) {
                LARGE_INTEGER frequency;
                QueryPerformanceFrequency( &frequency );
                const double us = 1e6 / frequency.QuadPart / n;
                Inf( "MeshRaySSE verify: {} rays ({} hits, {} two-sided ones left to the engine), {} mismatches; engine {:.2f} us/ray, ours {:.2f} us/ray",
                    n, stats.hits, stats.twoSided, stats.mismatches, stats.engineTicks * us, stats.oursTicks * us );
            }
            return engineResult;
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            // Both must be the engine's: our plane test mirrors the second, and a hook on the first would be bypassed
            if ( FixResult check = CheckCode( f ); !check.Applied ) return check;
            g_materialFlags = game == GameG2_26 ? 0x70 : 0x6C;
            g_materialAlphaFunc = game == GameG2_26 ? 0x74 : 0x70;
            g_traceRay = reinterpret_cast<TraceRayFn>( f[0].Address );
            g_triangle = reinterpret_cast<TriangleFn>( f[1].Address );
            HookTransaction tx( "MeshRaySSE" );
            tx.Attach( reinterpret_cast<void**>( &g_traceRay ),
                reinterpret_cast<void*>( CommandLineHas( "-GMESHRAYVERIFY" ) ? &VerifyTraceRay : &TraceRay ), f[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef MeshRaySSE = {
        "MeshRaySSE", "Rays against meshes: four triangle planes at once on SSE2 before the engine's own test (exact)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
