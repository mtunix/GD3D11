/*  FarLoopingEffects: looping particle effects of oCVisualFX (glitter of items) stand still beyond 120 m.

    What: zCStaticPfxList::ProcessList (G2 2.6 0x005AD3F0, G1 1.08k 0x0058D650) runs once per frame after the world
    was drawn and updates the effects that were not drawn. It leaves plain looping effects alone, but those of
    oCVisualFX carry a flag (0x10) that forces the update at any distance. The call of zCParticleFX::UpdateParticleFX
    in that loop goes to our function, which skips it for a looping effect farther than 120 m from the camera.

    Why it is safe: a drawn effect never gets here, whatever the draw distance: the engine's Render and GD3D11 both
    update what they draw and mark it as drawn this frame. Effects that end are updated: oCVisualFX ends one by
    stopping its emitter and clearing the loop flag (G2 0x00496F84, G1 0x0048E31D), and counts life spans itself. So
    are effects that do more than look nice: colliding particles, an emitter that starts another one, a vob with
    collision (spells in flight). The effect's own clock stops with it, so it goes on where it stopped, without a
    burst, 20 m before it comes into GD3D11's default draw distance. Nothing is stored between frames.

    Why it helps: potions, scrolls and other items lying in the world glitter with about 30 particles each. At the
    market of Khorinis 180 such effects with 5500 particles were updated every frame, 8% of the frame's CPU time.
    Items of Gothic 1 don't glitter; there it only covers effects that scripts or mods leave running.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // CALL zCParticleFX::UpdateParticleFX in ProcessList
        constexpr Code kCallSite_G2[] = {
            { 0x005AD658, "\xE8\x03\x1B\x00\x00"sv },
        };
        constexpr Code kCallSite_G1[] = {
            { 0x0058D84F, "\xE8\xDC\x18\x00\x00"sv },
        };

        struct Layout {
            uintptr_t UpdateParticleFX;
            uintptr_t ActiveCam;                 // zCCamera::activeCam
            size_t CameraVob;                    // zCCamera: the vob it sits on
            size_t NumRateKeys;                  // zCParticleEmitter: number of ppsScaleKeys
            size_t DependentEmitter;             // zCParticleEmitter: the emitter named by ppsCreateEm
            size_t VobFlags;                     // zCVob
        };
        constexpr Layout kLayoutG2 = { 0x005AF160, 0x008D7F94, 0x920, 0x284, 0x288, 0x104 };
        constexpr Layout kLayoutG1 = { 0x0058F130, 0x00873240, 0x904, 0x250, 0x254, 0xE4 };

        // zCParticleFX, zCParticleEmitter and zCVob members at the same place in both games
        constexpr size_t kFxFirstParticle = 0x34, kFxEmitter = 0x54, kFxConnectedVob = 0x70, kFxFlags = 0x78;
        constexpr size_t kEmitterIsLooping = 0x18, kEmitterFlyCollDet = 0x164;
        constexpr size_t kVobPosX = 0x48, kVobPosY = 0x58, kVobPosZ = 0x68;

        constexpr uint8_t kFxDead = 0x04, kFxEmitterStopped = 0x08, kFxForceUpdates = 0x10;
        constexpr uint8_t kVobCollision = 0x40 | 0x80;   // collDetectionStatic, collDetectionDynamic
        constexpr float kDistance = 12000.0f;            // GD3D11 draws effects up to 10000 by default

        using UpdateFn = void( __fastcall* )( const char* fx );
        UpdateFn g_update;
        Layout g_layout;
        bool g_stats = false;
        uint32_t g_skipped = 0, g_updated = 0;

        template<class T> T At( const char* object, size_t offset ) {
            return *reinterpret_cast<const T*>( object + offset );
        }

        /** ProcessList has checked that the effect has a vob and the vob a world; an emitter is always set. */
        bool CanStandStill( const char* fx ) {
            if ( ( At<uint8_t>( fx, kFxFlags ) & ( kFxDead | kFxEmitterStopped | kFxForceUpdates ) ) != kFxForceUpdates ) return false;
            // Runs until it has particles, so it is never empty when it comes into view; without any it costs nothing
            if ( !At<const void*>( fx, kFxFirstParticle ) ) return false;

            // Without rate keys a looping emitter counts as finished as soon as it has no particles
            const char* emitter = At<const char*>( fx, kFxEmitter );
            if ( !At<int>( emitter, kEmitterIsLooping ) || At<int>( emitter, kEmitterFlyCollDet )
                || At<int>( emitter, g_layout.NumRateKeys ) <= 0 || At<const void*>( emitter, g_layout.DependentEmitter ) ) return false;

            const char* vob = At<const char*>( fx, kFxConnectedVob );
            if ( At<uint8_t>( vob, g_layout.VobFlags ) & kVobCollision ) return false;

            const char* camera = *reinterpret_cast<const char* const*>( g_layout.ActiveCam );
            const char* cameraVob = camera ? At<const char*>( camera, g_layout.CameraVob ) : nullptr;
            if ( !cameraVob ) return false;
            const float x = At<float>( vob, kVobPosX ) - At<float>( cameraVob, kVobPosX );
            const float y = At<float>( vob, kVobPosY ) - At<float>( cameraVob, kVobPosY );
            const float z = At<float>( vob, kVobPosZ ) - At<float>( cameraVob, kVobPosZ );
            return x * x + y * y + z * z > kDistance * kDistance;
        }

        void __fastcall UpdateUndrawn( const char* fx ) {
            const bool skip = CanStandStill( fx );
            if ( g_stats ) {
                ++( skip ? g_skipped : g_updated );
                if ( const uint32_t calls = g_skipped + g_updated; ( calls & ( calls - 1 ) ) == 0 )
                    Inf( "FarLoopingEffects: {} updates skipped, {} done", g_skipped, g_updated );
            }
            if ( !skip ) g_update( fx );
        }

        FixResult Install( Game game ) {
            const auto site = PerGame( game, kCallSite_G2, kCallSite_G1 );
            if ( FixResult check = CheckCode( site ); !check.Applied ) return check;
            g_layout = game == GameG2_26 ? kLayoutG2 : kLayoutG1;
            g_update = reinterpret_cast<UpdateFn>( g_layout.UpdateParticleFX );
            g_stats = CommandLineHas( "-GFAREFFECTSTATS" );
            WriteCall( site[0].Address, reinterpret_cast<const void*>( &UpdateUndrawn ) );
            return FixResult::Ok();
        }
    }

    extern const FixDef FarLoopingEffects = {
        "FarLoopingEffects", "Looping effects beyond 120 m that nobody sees (glitter of items lying in the world) are not updated",
        true, GameG2_26 | GameG1_108k, &Install, "-GNOFARLOOPINGEFFECTS" };
}
