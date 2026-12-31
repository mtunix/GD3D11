// Change tracking of the waynet for the waypoint lookups: every engine function that changes the waypoint list,
// a waypoint's name, vob or position starts a new generation. Renamed vobs: see NameLookup's SetObjectName hook.
#include "WaynetChanges.h"

namespace Gdx::Fixes::Waynet {
    namespace {
        constexpr Code kFunctions_G2[] = {
            { 0x007B4080, "\x53\x55\x56\x8B\xE9"sv },                   // zCListSort<zCWaypoint>::InsertSort
            { 0x007B4010, "\x57\x8B\xF9\x8B\x4F\x04"sv },               // zCListSort<zCWaypoint>::DeleteListDatas
            { 0x007B3FE0, "\x56\x57\x8B\xF9\x8B\x77\x08"sv },           // zCListSort<zCWaypoint>::~zCListSort
            { 0x007AD2B0, "\x51\x8B\x41\x30\x53"sv },                   // zCWayNet::DeleteWaypoint
            { 0x007ADF70, "\x6A\xFF\x68\x4F\xC6\x82\x00"sv },           // zCWayNet::MergeWaypoints
            { 0x007ACDB0, "\x6A\xFF\x68\x39\xC5\x82\x00"sv },           // zCWayNet::~zCWayNet
            { 0x007B2200, "\x6A\xFF\x68\xE4\xCA\x82\x00"sv },           // zCWayNet::Unarchive
            { 0x007B16F0, "\x6A\xFF\x68\x00\xCA\x82\x00"sv },           // zCWayNet::UnarchiveOldFormat
            { 0x007B0CF0, "\x64\xA1\x00\x00\x00\x00"sv },               // zCWayNet::RemoveUnusedWPVobs
            { 0x007ADCF0, "\x6A\xFF\x68\x11\xC6\x82\x00"sv },           // zCWayNet::CreateVobDependencies
            { 0x007AD8A0, "\x6A\xFF\x68\x7E\xC5\x82\x00"sv },           // zCWayNet::UpdateVobDependencies
            { 0x007ADAF0, "\x6A\xFF\x68\xBE\xC5\x82\x00"sv },           // zCWayNet::ClearVobDependencies
            { 0x007AF970, "\x83\xEC\x0C\x53\x56"sv },                   // zCWaypoint::Init(zCVobWaypoint*)
            { 0x007AF900, "\x83\xEC\x0C\x8B\x44\x24\x10"sv },           // zCWaypoint::Init(float, float, float)
            { 0x007AF8A0, "\x83\xEC\x0C\x8B\x54\x24\x10"sv },           // zCWaypoint::Init(zVEC3&)
            { 0x007AD7B0, "\x83\xEC\x1C\x55\x8B\x69\x30"sv },           // zCWayNet: all waypoints down to the ground
            { 0x007AFB40, "\x8B\x41\x70\x83\xEC\x0C"sv },               // zCWaypoint: position from its vob
            { 0x007B00A0, "\x83\xEC\x18\x53\x56"sv },                   // zCWaypoint: down to the ground
        };
        constexpr Code kFunctions_G1[] = {
            { 0x0070A400, "\x53\x55\x56\x57\x68\x3A\x02\x00\x00"sv },
            { 0x0070A390, "\x57\x8B\xF9\x8B\x4F\x04"sv },
            { 0x0070A360, "\x56\x57\x8B\xF9\x8B\x77\x08"sv },
            { 0x007036A0, "\x51\x8B\x41\x30\x53"sv },
            { 0x00704380, "\x6A\xFF\x68\x5F\x6A\x7C\x00"sv },
            { 0x007031A0, "\x6A\xFF\x68\x39\x69\x7C\x00"sv },
            { 0x00708530, "\x6A\xFF\x68\x34\x6E\x7C\x00"sv },
            { 0x00707A30, "\x6A\xFF\x68\x7E\x6D\x7C\x00"sv },
            { 0x00707140, "\x64\xA1\x00\x00\x00\x00"sv },
            { 0x007040E0, "\x6A\xFF\x68\x22\x6A\x7C\x00"sv },
            { 0x00703C90, "\x6A\xFF\x68\x7E\x69\x7C\x00"sv },
            { 0x00703EE0, "\x6A\xFF\x68\xBE\x69\x7C\x00"sv },
            { 0x00705D70, "\x83\xEC\x0C\x53\x56"sv },
            { 0x00705D00, "\x83\xEC\x0C\x8B\x44\x24\x10"sv },
            { 0x00705CA0, "\x83\xEC\x0C\x8B\x54\x24\x10"sv },
            { 0x00703BA0, "\x83\xEC\x1C\x55\x8B\x69\x30"sv },
            { 0x00705F40, "\x8B\x41\x70\x83\xEC\x0C"sv },
            { 0x007064A0, "\x83\xEC\x18\x53\x56"sv },
        };
        constexpr size_t kHooks = std::size( kFunctions_G2 );
        static_assert( std::size( kFunctions_G1 ) == kHooks );

        void* g_originals[kHooks];
        const void* g_net = nullptr;   // the watched waynet
        uint32_t g_generation = 1;
        void( *g_onDestroyed[2] )();
        int g_onDestroyedCount = 0;
        bool g_hooked = false;

        void Changed() { if ( ++g_generation == 0 ) g_generation = 1; }

        // A new generation before and after the engine's code. The list hooks (slots 0-2) also run for A*'s open
        // list, so they only count for the watched waynet's wplist (+0x28).
        using Ptr = void*;
        template<size_t I, class... A> struct Thunk {
            static void* __fastcall Hook( void* self, void*, A... args ) {
                const bool counts = I > 2 || self == static_cast<const char*>( g_net ) + 0x28;
                if ( counts ) Changed();
                void* result = reinterpret_cast<void*( __thiscall* )( void*, A... )>( g_originals[I] )( self, args... );
                if ( counts ) Changed();
                if constexpr ( I == 5 ) for ( int i = 0; i < g_onDestroyedCount; ++i ) g_onDestroyed[i]();
                return result;   // EAX: MergeWaypoints returns its zSTRING result pointer
            }
        };
        void* const kDetours[kHooks] = {
            reinterpret_cast<void*>( &Thunk<0, Ptr>::Hook ),          // InsertSort(wp)
            reinterpret_cast<void*>( &Thunk<1>::Hook ),               // DeleteListDatas()
            reinterpret_cast<void*>( &Thunk<2>::Hook ),               // ~zCListSort()
            reinterpret_cast<void*>( &Thunk<3, Ptr>::Hook ),          // DeleteWaypoint(wp)
            reinterpret_cast<void*>( &Thunk<4, Ptr>::Hook ),          // MergeWaypoints() -> zSTRING (result ptr)
            reinterpret_cast<void*>( &Thunk<5>::Hook ),               // ~zCWayNet()
            reinterpret_cast<void*>( &Thunk<6, Ptr>::Hook ),          // Unarchive(archiver)
            reinterpret_cast<void*>( &Thunk<7, Ptr>::Hook ),          // UnarchiveOldFormat(archiver)
            reinterpret_cast<void*>( &Thunk<8>::Hook ),               // RemoveUnusedWPVobs()
            reinterpret_cast<void*>( &Thunk<9, Ptr>::Hook ),          // CreateVobDependencies(world)
            reinterpret_cast<void*>( &Thunk<10>::Hook ),              // UpdateVobDependencies()
            reinterpret_cast<void*>( &Thunk<11>::Hook ),              // ClearVobDependencies()
            reinterpret_cast<void*>( &Thunk<12, Ptr>::Hook ),         // Init(zCVobWaypoint*)
            reinterpret_cast<void*>( &Thunk<13, Ptr, Ptr, Ptr>::Hook ),   // Init(float, float, float)
            reinterpret_cast<void*>( &Thunk<14, Ptr>::Hook ),         // Init(zVEC3&)
            reinterpret_cast<void*>( &Thunk<15>::Hook ),              // all waypoints down to the ground
            reinterpret_cast<void*>( &Thunk<16>::Hook ),              // position from the vob
            reinterpret_cast<void*>( &Thunk<17, Ptr>::Hook ),         // down to the ground (world)
        };
    }

    uint32_t Generation() { return g_generation; }

    uint32_t Watch( const void* net ) {
        if ( net != g_net ) {
            g_net = net;
            Changed();
        }
        return g_generation;
    }

    FixResult TrackChanges( Game game, void( *onDestroyed )() ) {
        if ( !g_hooked ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            HookTransaction tx( "Waynet changes (waypoint lookups)" );
            for ( size_t i = 0; i < kHooks; ++i ) {
                g_originals[i] = reinterpret_cast<void*>( f[i].Address );
                tx.Attach( &g_originals[i], kDetours[i], f[i].Bytes );
            }
            if ( FixResult r = tx.Commit(); !r.Applied ) return r;
            g_hooked = true;
        }
        if ( g_onDestroyedCount == static_cast<int>( std::size( g_onDestroyed ) ) ) return FixResult::Skip( "too many waynet listeners" );
        g_onDestroyed[g_onDestroyedCount++] = onDestroyed;
        return FixResult::Ok();
    }
}
