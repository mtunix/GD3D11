#pragma once
// Shared by the waypoint lookups (WaypointLookup, NearestWaypoint): waynet offsets and one set of change hooks.
#include "../Fixes.h"

namespace Gdx::Fixes::Waynet {
    // zCWayNet: wplist.next at +0x30 (nodes: data +4, next +8). The same in Gothic 1 and 2.
    inline const void* FirstNode( const void* net ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( net ) + 0x30 ); }
    inline const void* NodeData( const void* node ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( node ) + 4 ); }
    inline const void* NodeNext( const void* node ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( node ) + 8 ); }

    /** Hooks everything that changes a waynet once (its own transaction); onDestroyed runs after each ~zCWayNet. */
    FixResult TrackChanges( Game game, void( *onDestroyed )() );

    /** Changes with every change of the watched waynet, never 0. What was read from the net is valid for one value. */
    uint32_t Generation();
    /** Watches this waynet's list (one at a time; another net starts a new generation) and returns Generation(). */
    uint32_t Watch( const void* net );
}
