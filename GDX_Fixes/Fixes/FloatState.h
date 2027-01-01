#pragma once
/*  For ports of x87 code to SSE that must give the same bits.

    The game sets the x87 to 24 bits of precision at start (G2 0x005F9E70), so both round alike as long as a result
    fits the exponent range of a single. In Gothic 1 it mostly runs at 64 bits all the same. If SameRounding fails or
    SSE's sticky flags show a result outside that range, the engine's code must calculate. For a NaN only COMISS
    (_mm_comi*) sets a flag; plain float compares use UCOMISS.

    Compilers may move arithmetic past a read of the flags: keep it in a noinline function that returns or stores all
    it computes, and call Clear and Hit outside of it.  */
#include "../Fixes.h"

#include <emmintrin.h>

namespace Gdx::Fixes::FloatState {
    /** x87: 24 bits, to nearest. SSE: to nearest, denormals kept. */
    inline bool SameRounding() {
        unsigned short x87;
        __asm { fnstcw x87 }
        return ( x87 & 0x0F00 ) == 0 && ( _mm_getcsr() & ( _MM_ROUND_MASK | _MM_FLUSH_ZERO_MASK | 0x40 ) ) == 0;
    }

    constexpr unsigned kOutOfRange = _MM_EXCEPT_INVALID | _MM_EXCEPT_DIV_ZERO | _MM_EXCEPT_OVERFLOW | _MM_EXCEPT_UNDERFLOW;

    /** True if a result since Clear overflowed or lost bits as a denormal. */
    inline bool Hit() { return ( _mm_getcsr() & kOutOfRange ) != 0; }
    inline void Clear() {
        if ( const unsigned state = _mm_getcsr(); state & kOutOfRange ) _mm_setcsr( state & ~static_cast<unsigned>( _MM_EXCEPT_MASK ) );
    }
}
