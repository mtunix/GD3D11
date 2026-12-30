#pragma once

/** Photo mode (Shift+F11): the game stands still, menus and HUD are hidden and the camera flies freely.
    WASD moves, Q/E down and up, Shift faster, Alt slower, mouse or arrow keys look, Esc or Shift+F11 ends it. */
namespace PhotoMode {
    bool IsActive();
    /** False when it can't start now: no world, a menu or conversation is open, the game is paused, or multiplayer. */
    bool Set( bool on );
    /** The interface isn't drawn. False while the game loads, which shows its own picture. */
    bool HidesUI();
    /** For what follows the camera and not the game (exposure, fades): real seconds while photo mode has stopped the game's clock. */
    float FrameSeconds( float gameSeconds );
    /** Once per frame at BeginScene, before the world is drawn. */
    void Update();
    /** Moves by a camera-relative offset (right, up, forward; world units) and turns by degrees. */
    void Move( const XMFLOAT3& offset, float yawDegrees, float pitchDegrees );
    /** The world is being unloaded: ends photo mode without touching its camera and hero, which are going away. */
    void OnWorldUnload();
}
