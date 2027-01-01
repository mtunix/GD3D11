/*  CollisionDebugText: the collision check of a moving vob no longer builds two debug strings that nobody reads.

    What: the check that zCVob::EndMovement runs (G2 2.6 0x0061F060, G1 1.08k 0x005F1AE0) builds "**ENTER**: " + the
    vob's name once and "numIter: " + the number in each of its up to three passes. Two jumps go around both blocks.

    Why it is exact: the blocks write only string locals and registers that are set again before anyone reads them, and
    the exception state (3) is the same behind them. Only the loop's back edge (G2 0x0061F39D, G1 0x005F1DFA) jumps in
    between, to the second block's start. In G1 that jump cuts a longer instruction in two, whose rest is never run.

    Why it helps: several heap allocations per moving vob and frame, about 1 to 1.5% of the main thread in Khorinis.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        constexpr BytePatch kSkip_G2[] = {
            { 0x0061F0E8, "\xE8\xE3\xAB\xF8\xFF"sv, "\xE9\xD1\x00\x00\x00"sv },   // CALL GetObjectName -> JMP 0x0061F1BE
            { 0x0061F113, "\x8D\x4C\x24\x2B\x51"sv, "\xE9\xA6\x00\x00\x00"sv },   // LEA ECX / PUSH ECX -> JMP 0x0061F1BE
        };
        constexpr BytePatch kSkip_G1[] = {
            { 0x005F1B6A, "\xE8\xF1\x85\xF9\xFF"sv, "\xE9\x82\x00\x00\x00"sv },   // CALL GetObjectName -> JMP 0x005F1BF1
            { 0x005F1B95, "\x56\x8D\x8C\x24\xA0"sv, "\xE9\x57\x00\x00\x00"sv },   // PUSH ESI / LEA ECX -> JMP 0x005F1BF1
        };
        // Where the jumps go: the test for the third pass
        constexpr Code kTarget_G2[] = {
            { 0x0061F1BE, "\x8B\x44\x24\x24\x83\xF8\x03"sv },
        };
        constexpr Code kTarget_G1[] = {
            { 0x005F1BF1, "\x83\xFE\x03\x0F\x8D"sv },
        };

        FixResult Install( Game game ) {
            if ( FixResult check = CheckCode( PerGame( game, kTarget_G2, kTarget_G1 ) ); !check.Applied ) return check;
            return ApplyBytePatches( PerGame( game, kSkip_G2, kSkip_G1 ) );
        }
    }

    extern const FixDef CollisionDebugText = {
        "CollisionDebugText", "Collision check of moving vobs: two debug strings that nobody reads are not built",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
