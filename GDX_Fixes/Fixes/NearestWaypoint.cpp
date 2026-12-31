/*  NearestWaypoint: zCWayNet::GetNearestWaypoint over flat arrays instead of a walk over the waypoint list.

    What: GetNearestWaypoint (G2 2.6 0x007AD660, G1 1.08k 0x00703A50, the same code) walks the linked list of all
    waypoints and keeps the one with the smallest |dx| + |dy| + |dz|. It is detoured to an SSE pass over copies of the
    positions; the waypoints within a small margin of the minimum then go, in list order, through the engine's own
    loop, which picks the winner from their live positions.

    Why it is exact: the engine compares the unrounded x87 sum (strict <) with a best sum stored as a float. If r is
    the smallest sum rounded to float, only the waypoints whose sum rounds to r can win: the first of them always
    beats what came before, and after it the best sum stays r, which no waypoint outside this group is below. So the
    loop finds the same waypoint in the whole list as in any part that holds the group, in the same order. The margin (16 float
    ulps) is wider than the rounding differences between SSE and x87 at any x87 precision. No finite minimum, or more
    than 16 waypoints within the margin: the engine walks the whole list.
    The hooks in WaynetChanges.cpp mark the copies stale. For plugins that write a waypoint directly, the candidates
    and 32 more waypoints in turn are compared with the live list on every call, and any difference renews the copies:
    a waypoint moved away counts at once, one moved closer after at most ~90 calls in Khorinis.
    -GNEARESTWPVERIFY runs the engine's code next to every search and logs mismatches and the time of both.

    Why it helps: the script function AI_AlignToWP asks for the nearest waypoint again and again for NPCs that stand
    still; at the Khorinis market (~2800 waypoints) that was 3-4% of the frame's CPU time.  */
#include "NameLookup.h"
#include "WaynetChanges.h"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <emmintrin.h>

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;
        using namespace Waynet;

        constexpr Code kFunctions_G2[] = {
            { 0x007AD660, "\x83\xEC\x10\x56\x8B\x71\x30"sv },           // zCWayNet::GetNearestWaypoint(zVEC3&)
        };
        constexpr Code kFunctions_G1[] = {
            { 0x00703A50, "\x83\xEC\x10\x56\x8B\x71\x30"sv },
        };

        using GetNearestFn = void*( __fastcall* )( const void* net, const float* position );
        GetNearestFn g_getNearest;

        /** zCWaypoint's position (+0x44). */
        const float* Position( const void* wp ) { return reinterpret_cast<const float*>( static_cast<const char*>( wp ) + 0x44 ); }

        constexpr size_t kMaxCandidates = 16;
        constexpr size_t kChecksPerCall = 32;

        /** The part of a waynet and its list that the engine's loop reads. */
        struct ShortNode { const void* unused; const void* waypoint; const ShortNode* next; };
        struct ShortNet { const void* unused[12]; const ShortNode* first; };
        static_assert( offsetof( ShortNet, first ) == 0x30 && offsetof( ShortNode, waypoint ) == 4 && offsetof( ShortNode, next ) == 8 );

        /** The list as it was at the last build, in list order; x, y and z are padded to a multiple of 4. */
        struct Copies {
            const void* net = nullptr;
            uint32_t generation = 0;
            bool usable = false;
            size_t nextCheck = 0;
            std::vector<const void*> nodes, waypoints;
            std::vector<float> x, y, z;
        } g_copies;

        struct Stats { uint32_t calls, engine, builds, unhooked; int64_t buildTicks; } g_stats{};
        struct VerifyStats { uint32_t calls, mismatches; int64_t oursTicks, engineTicks; } g_verifyStats{};

        void Build( const void* net ) {
            Timer timer;
            Copies& c = g_copies;
            c.net = net;
            c.generation = Watch( net );
            c.usable = false;
            c.nextCheck = 0;
            c.nodes.clear();
            c.waypoints.clear();
            c.x.clear();
            c.y.clear();
            c.z.clear();
            for ( const void* node = FirstNode( net ); node; node = NodeNext( node ) ) {
                const void* wp = NodeData( node );
                if ( !wp ) return;
                c.nodes.push_back( node );
                c.waypoints.push_back( wp );
                c.x.push_back( Position( wp )[0] );
                c.y.push_back( Position( wp )[1] );
                c.z.push_back( Position( wp )[2] );
            }
            const size_t padded = ( c.nodes.size() + 3 ) & ~size_t( 3 );
            for ( auto* v : { &c.x, &c.y, &c.z } ) v->resize( padded, HUGE_VALF );
            c.usable = true;
            ++g_stats.builds;
            g_stats.buildTicks += timer.Ticks();
        }

        /** True if list entry i is still what was copied. */
        bool IsCurrent( size_t i ) {
            const Copies& c = g_copies;
            const void* next = i + 1 < c.nodes.size() ? c.nodes[i + 1] : nullptr;
            if ( NodeData( c.nodes[i] ) != c.waypoints[i] || NodeNext( c.nodes[i] ) != next ) return false;
            const float* p = Position( c.waypoints[i] );
            const auto same = []( float a, float b ) { return std::bit_cast<uint32_t>( a ) == std::bit_cast<uint32_t>( b ); };
            return same( p[0], c.x[i] ) && same( p[1], c.y[i] ) && same( p[2], c.z[i] );
        }

        /** Compares the list's start and the next few entries with the copies. */
        bool CheckSome( const void* net ) {
            Copies& c = g_copies;
            if ( FirstNode( net ) != ( c.nodes.empty() ? nullptr : c.nodes[0] ) ) return false;
            for ( size_t n = std::min( kChecksPerCall, c.nodes.size() ); n > 0; --n ) {
                if ( !IsCurrent( c.nextCheck ) ) return false;
                if ( ++c.nextCheck == c.nodes.size() ) c.nextCheck = 0;
            }
            return true;
        }

        /** Indices of the waypoints that can win, in list order; 0 if there are none or too many. */
        size_t Candidates( const float* position, size_t( &found )[kMaxCandidates] ) {
            const Copies& c = g_copies;
            const __m128 px = _mm_set1_ps( position[0] ), py = _mm_set1_ps( position[1] ), pz = _mm_set1_ps( position[2] );
            const __m128 absMask = _mm_castsi128_ps( _mm_set1_epi32( 0x7FFFFFFF ) );
            const float *x = c.x.data(), *y = c.y.data(), *z = c.z.data();
            const size_t size = c.x.size();
            const auto distances = [&]( size_t i ) {
                const __m128 dx = _mm_and_ps( _mm_sub_ps( _mm_loadu_ps( x + i ), px ), absMask );
                const __m128 dy = _mm_and_ps( _mm_sub_ps( _mm_loadu_ps( y + i ), py ), absMask );
                const __m128 dz = _mm_and_ps( _mm_sub_ps( _mm_loadu_ps( z + i ), pz ), absMask );
                return _mm_add_ps( _mm_add_ps( dz, dy ), dx );   // the engine's order
            };
            __m128 lowest = _mm_set1_ps( HUGE_VALF );
            for ( size_t i = 0; i < size; i += 4 ) lowest = _mm_min_ps( distances( i ), lowest );   // a NaN distance keeps lowest
            lowest = _mm_min_ps( lowest, _mm_movehl_ps( lowest, lowest ) );
            lowest = _mm_min_ss( lowest, _mm_shuffle_ps( lowest, lowest, 1 ) );
            const float minimum = _mm_cvtss_f32( lowest );
            if ( !( minimum < 1e30f ) ) return 0;
            // The constant covers flushed denormals
            const __m128 limit = _mm_set1_ps( minimum * ( 1.0f + 16 * FLT_EPSILON ) + 1e-30f );
            size_t count = 0;
            for ( size_t i = 0; i < size; i += 4 ) {
                for ( unsigned mask = _mm_movemask_ps( _mm_cmple_ps( distances( i ), limit ) ); mask; mask &= mask - 1 ) {
                    if ( count == kMaxCandidates ) return 0;
                    found[count++] = i + std::countr_zero( mask );
                }
            }
            return count;
        }

        /** The nearest waypoint; false if the engine's code has to walk the whole list. */
        bool Find( const void* net, const float* position, void*& result ) {
            if ( !OnGameThread() ) return false;
            Copies& c = g_copies;
            if ( c.net != net || c.generation != Generation() ) Build( net );
            else if ( c.usable && !CheckSome( net ) ) {
                ++g_stats.unhooked;
                Build( net );
            }
            for ( int attempt = 0; attempt < 2 && c.usable; ++attempt ) {
                size_t found[kMaxCandidates];
                const size_t count = Candidates( position, found );
                if ( !count ) return false;
                if ( std::all_of( found, found + count, IsCurrent ) ) {
                    ShortNode nodes[kMaxCandidates];
                    for ( size_t i = 0; i < count; ++i )
                        nodes[i] = { nullptr, c.waypoints[found[i]], i + 1 < count ? &nodes[i + 1] : nullptr };
                    const ShortNet shortNet = { {}, nodes };
                    result = g_getNearest( &shortNet, position );
                    return true;
                }
                ++g_stats.unhooked;
                Build( net );
            }
            return false;
        }

        void* __fastcall HookedGetNearest( const void* net, const float* position ) {
            ++g_stats.calls;
            void* result;
            if ( Find( net, position, result ) ) return result;
            ++g_stats.engine;
            return g_getNearest( net, position );
        }

        void* __fastcall VerifyGetNearest( const void* net, const float* position ) {
            const uint32_t n = ++g_verifyStats.calls;
            Timer engineTimer;
            void* theirs = g_getNearest( net, position );
            g_verifyStats.engineTicks += engineTimer.Ticks();
            Timer oursTimer;
            void* ours;
            const bool answered = Find( net, position, ours );
            g_verifyStats.oursTicks += oursTimer.Ticks();
            ++g_stats.calls;
            if ( !answered ) ++g_stats.engine;
            if ( answered && ours != theirs && ++g_verifyStats.mismatches <= 20 )
                Wrn( "NearestWaypoint verify: ({}, {}, {}) -> engine {}, arrays {}", position[0], position[1], position[2], theirs, ours );
            if ( ( n & 0xFFF ) == 0 )
                Inf( "NearestWaypoint verify: {} calls, {} mismatches; engine {:.2f} us/call, arrays {:.2f} us/call; {} whole-list walks, "
                    "{} array builds, {} for changes no hook saw", n, g_verifyStats.mismatches, TicksToMs( g_verifyStats.engineTicks ) * 1000 / n,
                    TicksToMs( g_verifyStats.oursTicks ) * 1000 / n, g_stats.engine, g_stats.builds, g_stats.unhooked );
            return theirs;
        }

        void LogStats() {
            if ( !g_stats.calls ) return;
            Inf( "NearestWaypoint: {} searches ({} by the engine), {} array builds ({:.1f} ms), {} for changes no hook saw [waynet destroyed]",
                g_stats.calls, g_stats.engine, g_stats.builds, TicksToMs( g_stats.buildTicks ), g_stats.unhooked );
            g_stats = {};
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            // Not chained onto another hook: that one would get our short list
            if ( FixResult r = CheckCode( f ); !r.Applied ) return r;
            if ( FixResult r = TrackChanges( game, &LogStats ); !r.Applied ) return r;
            g_getNearest = reinterpret_cast<GetNearestFn>( f[0].Address );
            HookTransaction tx( "NearestWaypoint" );
            tx.Attach( reinterpret_cast<void**>( &g_getNearest ),
                reinterpret_cast<void*>( CommandLineHas( "-GNEARESTWPVERIFY" ) ? &VerifyGetNearest : &HookedGetNearest ), f[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef NearestWaypoint = {
        "NearestWaypoint", "Nearest waypoint to a position from flat arrays instead of walking the list (exact)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
