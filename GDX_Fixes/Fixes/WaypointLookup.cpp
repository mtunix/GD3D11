/*  WaypointLookup: zCWayNet::GetWaypoint by hash instead of a binary search over a linked list.

    What: GetWaypoint (G2 2.6 0x007B0330, G1 1.08k 0x00706730, the same code) binary-searches the waynet's sorted
    waypoint list, but the list is linked, so every probe walks it from the start: about log2(n) walks of n/2 nodes
    per call. It is detoured to a gtl::flat_hash_map from the name's case-insensitive FNV-1a key (as CIStringID) to
    the waypoint, built from the list on the first lookup after any change. A hit is confirmed with the engine's
    exact compare (bytes and length); no names are copied.

    Why it is exact: the index is only used when the list is strictly ascending under that compare and every
    waypoint's name equals its vob's name (GetWaypoint copies the vob's name in before comparing). Then the binary
    search finds a name if and only if it is in the list, and it is there once. Otherwise the engine's code runs.
    Every function that changes the list, a waypoint's name or its vob (list insert/delete, waynet unarchive,
    merge, vob dependencies, zCWaypoint::Init, zCObject::SetObjectName on a waypoint vob) marks the index stale;
    the hooks are in WaynetChanges.cpp, shared with NearestWaypoint.
    -GWAYPOINTVERIFY runs the engine's code next to every lookup and logs mismatches and the time of both.

    Why it helps: NPC routines, spawns and AI look waypoints up by name; in Khorinis (~2800 waypoints) a call
    costs the engine tens of microseconds, and save loads spend 13-16% of Gothic2.exe's own time here.  */
#include "NameLookup.h"
#include "WaynetChanges.h"

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;
        using namespace Waynet;

        constexpr Code kFunctions_G2[] = {
            { 0x007B0330, "\x83\xEC\x10\x53\x55"sv },                   // zCWayNet::GetWaypoint
        };
        constexpr Code kFunctions_G1[] = {
            { 0x00706730, "\x83\xEC\x10\x53\x55"sv },
        };

        // zCWaypoint: name zSTRING +0x5C, vob +0x70.
        std::string_view WaypointName( const void* wp ) { return Text( static_cast<const char*>( wp ) + 0x5C ); }
        const void* WaypointVob( const void* wp ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( wp ) + 0x70 ); }

        /** GetWaypoint's compare: bytes as unsigned, then the shorter name first. */
        int Compare( std::string_view a, std::string_view b ) {
            const int c = std::memcmp( a.data(), b.data(), std::min( a.size(), b.size() ) );
            return c ? c : a.size() < b.size() ? -1 : a.size() > b.size() ? 1 : 0;
        }

        using GetWaypointFn = void*( __fastcall* )( const void* net, const void* name );
        GetWaypointFn g_getWaypoint;
        bool g_verify = false;

        struct Index {
            const void* net = nullptr;
            uint32_t generation = 0;                          // Waynet::Generation() it was built for, 0 = stale
            bool usable = false;
            std::vector<const void*> waypoints;               // list order
            std::vector<uint32_t> next;                       // next waypoint with the same key, or ~0u
            gtl::flat_hash_map<uint32_t, uint32_t> first;     // key -> first waypoint
            gtl::flat_hash_set<const void*> vobs;             // waypoint vobs, for renames
        } g_index;

        struct Stats { uint32_t calls, hits, engine, builds, unusable; int64_t buildTicks; } g_stats{};
        struct VerifyStats { uint32_t calls, mismatches; int64_t oursTicks, engineTicks; } g_verifyStats{};

        void Build( const void* net ) {
            Timer timer;
            Index& ix = g_index;
            ix.net = net;
            ix.generation = Watch( net );
            ix.usable = false;
            ix.waypoints.clear();
            ix.next.clear();
            ix.first.clear();
            ix.vobs.clear();
            std::string_view previous;
            for ( const void* node = FirstNode( net ); node; node = NodeNext( node ) ) {
                const void* wp = NodeData( node );
                if ( !wp ) return;
                const std::string_view name = WaypointName( wp );
                if ( const void* vob = WaypointVob( wp ) ) {
                    if ( ObjectName( vob ) != name ) return;   // GetWaypoint would rename it first
                    ix.vobs.insert( vob );
                }
                if ( !ix.waypoints.empty() && Compare( previous, name ) >= 0 ) return;   // not strictly sorted
                previous = name;
                ix.waypoints.push_back( wp );
            }
            ix.next.assign( ix.waypoints.size(), ~0u );
            ix.first.reserve( ix.waypoints.size() );
            for ( uint32_t i = static_cast<uint32_t>( ix.waypoints.size() ); i-- > 0; ) {   // chains in list order
                auto [it, inserted] = ix.first.try_emplace( Key( WaypointName( ix.waypoints[i] ) ), i );
                if ( !inserted ) { ix.next[i] = it->second; it->second = i; }
            }
            ix.usable = true;
            ++g_stats.builds;
            g_stats.buildTicks += timer.Ticks();
        }

        /** The waypoint, or nullptr; false if the engine's code has to answer. */
        bool Find( const void* net, const void* nameString, void*& result ) {
            if ( !OnGameThread() ) return false;
            if ( g_index.net != net || g_index.generation != Generation() ) {
                Build( net );
                if ( !g_index.usable ) ++g_stats.unusable;
            }
            if ( !g_index.usable ) return false;
            const std::string_view name = Text( nameString );
            result = nullptr;
            if ( const auto it = g_index.first.find( Key( name ) ); it != g_index.first.end() ) {
                for ( uint32_t i = it->second; i != ~0u; i = g_index.next[i] ) {
                    if ( WaypointName( g_index.waypoints[i] ) == name ) { result = const_cast<void*>( g_index.waypoints[i] ); break; }
                }
            }
            return true;
        }

        void* __fastcall HookedGetWaypoint( const void* net, const void* name ) {
            ++g_stats.calls;
            void* result;
            if ( !Find( net, name, result ) ) { ++g_stats.engine; return g_getWaypoint( net, name ); }
            ++g_stats.hits;
            return result;
        }

        void* __fastcall VerifyGetWaypoint( const void* net, const void* name ) {
            const uint32_t n = ++g_verifyStats.calls;
            Timer engineTimer;
            void* theirs = g_getWaypoint( net, name );
            g_verifyStats.engineTicks += engineTimer.Ticks();
            Timer oursTimer;
            void* ours;
            const bool answered = Find( net, name, ours );
            g_verifyStats.oursTicks += oursTimer.Ticks();
            ++g_stats.calls;
            answered ? ++g_stats.hits : ++g_stats.engine;
            if ( answered && ours != theirs && ++g_verifyStats.mismatches <= 20 )
                Wrn( "WaypointLookup verify: '{}' -> engine {}, index {}", Text( name ), theirs, ours );
            if ( ( n & 0xFFF ) == 0 )
                Inf( "WaypointLookup verify: {} calls, {} mismatches; engine {:.1f} us/call, index {:.2f} us/call", n,
                    g_verifyStats.mismatches, TicksToMs( g_verifyStats.engineTicks ) * 1000 / n, TicksToMs( g_verifyStats.oursTicks ) * 1000 / n );
            return theirs;
        }

        void LogStats() {
            if ( !g_stats.calls ) return;
            Inf( "WaypointLookup: {} lookups ({} by index, {} by the engine), {} index builds ({:.1f} ms), {} unusable [waynet destroyed]",
                g_stats.calls, g_stats.hits, g_stats.engine, g_stats.builds, TicksToMs( g_stats.buildTicks ), g_stats.unusable );
            g_stats = {};
        }

        void RenameBefore( void* object ) {
            if ( !object || g_index.vobs.contains( object ) ) g_index.generation = 0;
        }
        void RenameAfter( void* ) {}

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            if ( FixResult r = ListenToRenames( game, { &RenameBefore, &RenameAfter } ); !r.Applied ) return r;
            if ( FixResult r = TrackChanges( game, &LogStats ); !r.Applied ) return r;
            g_verify = CommandLineHas( "-GWAYPOINTVERIFY" );
            g_getWaypoint = reinterpret_cast<GetWaypointFn>( f[0].Address );
            HookTransaction tx( "WaypointLookup" );
            tx.Attach( reinterpret_cast<void**>( &g_getWaypoint ),
                reinterpret_cast<void*>( g_verify ? &VerifyGetWaypoint : &HookedGetWaypoint ), f[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef WaypointLookup = {
        "WaypointLookup", "Waypoint lookups by name through a hash index instead of walking the list (exact)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
