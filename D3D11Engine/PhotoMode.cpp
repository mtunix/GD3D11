#include "pch.h"
#include "PhotoMode.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "ImGuiShim.h"
#include "oCGame.h"
#include "zCCamera.h"
#include "zCTimer.h"
#include "zCVob.h"

using namespace DirectX;

namespace {
    constexpr float kSpeed = 600.0f;             // world units per second
    constexpr float kMouseDegrees = 0.06f;       // per pixel
    constexpr float kTurnSpeed = 60.0f;          // degrees per second, arrow keys
    constexpr float kStoppedClock = 1e-6f;       // zCTimer::factorMotion: every frame rounds to no game time

    bool g_Active = false;
    float g_Yaw = 0.0f, g_Pitch = 0.0f;          // radians
    float g_OldFactor = 1.0f;
    float g_FrameSeconds = 0.0f;
    XMFLOAT4X4 g_OldCamera;
    bool g_MouseCaptured = false;
    std::chrono::steady_clock::time_point g_LastUpdate;

    zCVob* CameraVob() {
        oCGame* game = oCGame::GetGame();
        return game && game->_zCSession_world ? game->_zCSession_camVob : nullptr;
    }

    bool Down( int key ) { return ( GetAsyncKeyState( key ) & 0x8000 ) != 0; }

    /** By its place on the keyboard, so W A S D stay together on every layout. */
    bool DownScan( UINT scanCode ) { return Down( MapVirtualKeyA( scanCode, MAPVK_VSC_TO_VK ) ); }

    bool SettingsOpen() { return Engine::ImGuiHandle && Engine::ImGuiHandle->GetBlockGameInput(); }

    /** Captured: the cursor is hidden and MouseDelta() keeps it in the middle of the window. */
    void CaptureMouse( bool capture ) {
        if ( capture == g_MouseCaptured ) return;
        if ( capture ) while ( ShowCursor( FALSE ) >= 0 );
        else while ( ShowCursor( TRUE ) < 0 );
        g_MouseCaptured = capture;
    }

    /** Pixels the mouse moved since the last call; it is put back into the middle of the window each time. */
    POINT MouseDelta( HWND window ) {
        RECT rect;
        POINT cursor;
        if ( !GetClientRect( window, &rect ) || !GetCursorPos( &cursor ) ) return {};
        POINT middle = { ( rect.left + rect.right ) / 2, ( rect.top + rect.bottom ) / 2 };
        ClientToScreen( window, &middle );
        SetCursorPos( middle.x, middle.y );
        const POINT delta = g_MouseCaptured ? POINT{ cursor.x - middle.x, cursor.y - middle.y } : POINT{};
        CaptureMouse( true );
        return delta;
    }
}

bool PhotoMode::IsActive() { return g_Active; }

bool PhotoMode::HidesUI() { return g_Active && !Engine::GAPI->IsInSavingLoadingState(); }

float PhotoMode::FrameSeconds( float gameSeconds ) { return g_Active ? g_FrameSeconds : gameSeconds; }

bool PhotoMode::Set( bool on ) {
#if defined(BUILD_SPACER) || defined(BUILD_SPACER_NET)
    return false;
#else
    if ( on == g_Active ) return true;
    zCVob* camera = CameraVob();
    zCTimer* timer = zCTimer::GetTimer();
    if ( on ) {
        if ( !camera || !timer || !oCGame::GetPlayer() ) return false;
        if ( GMPModeActive || Engine::GAPI->IsGamePaused() || Engine::GAPI->IsInSavingLoadingState() || !Engine::GAPI->DialogFinished()
            || SettingsOpen() ) return false;
        g_OldCamera = *camera->GetWorldMatrixPtr();   // column vectors: forward is the third column
        g_Yaw = atan2f( g_OldCamera._13, g_OldCamera._33 );
        g_Pitch = atan2f( -g_OldCamera._23, sqrtf( g_OldCamera._13 * g_OldCamera._13 + g_OldCamera._33 * g_OldCamera._33 ) );
        g_OldFactor = timer->factorMotion;
        g_FrameSeconds = 0.0f;
        g_LastUpdate = std::chrono::steady_clock::now();
        Engine::GAPI->SetEnableGothicInput( false );   // also puts the hero and Gothic's camera to sleep
    } else {
        if ( camera ) *camera->GetWorldMatrixPtr() = g_OldCamera;
        if ( timer ) timer->factorMotion = g_OldFactor;
        CaptureMouse( false );
        Engine::GAPI->SetEnableGothicInput( true );
    }
    g_Active = on;
    Logging::Inf( "Photo mode {}", on ? "on" : "off" );
    return true;
#endif
}

void PhotoMode::Move( const XMFLOAT3& offset, float yawDegrees, float pitchDegrees ) {
    zCVob* camera = CameraVob();
    if ( !g_Active || !camera ) return;
    constexpr float kMaxPitch = XM_PIDIV2 - 0.01f;
    g_Yaw = XMScalarModAngle( g_Yaw + XMConvertToRadians( yawDegrees ) );
    g_Pitch = std::clamp( g_Pitch + XMConvertToRadians( pitchDegrees ), -kMaxPitch, kMaxPitch );
    const XMMATRIX rotation = XMMatrixRotationRollPitchYaw( g_Pitch, g_Yaw, 0.0f );
    XMFLOAT4X4& m = *camera->GetWorldMatrixPtr();
    const XMVECTOR position = XMVectorSet( m._14, m._24, m._34, 1.0f ) + XMVector3TransformNormal( XMLoadFloat3( &offset ), rotation );
    XMStoreFloat4x4( &m, XMMatrixTranspose( rotation * XMMatrixTranslationFromVector( position ) ) );
    if ( zCCamera* view = zCCamera::GetCamera() ) {
        view->Activate();
        Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
    }
}

void PhotoMode::Update() {
    if ( !g_Active ) return;
    if ( Engine::GAPI->IsInSavingLoadingState() || !CameraVob() ) return;
    zCTimer::GetTimer()->factorMotion = kStoppedClock;

    const auto now = std::chrono::steady_clock::now();
    const float dt = g_FrameSeconds = std::min( std::chrono::duration<float>( now - g_LastUpdate ).count(), 0.1f );
    g_LastUpdate = now;

    XMFLOAT3 offset = {};
    float yaw = 0.0f, pitch = 0.0f;
    const HWND window = Engine::GAPI->GetOutputWindow();
    if ( GetForegroundWindow() == window && !SettingsOpen() ) {
        const float step = kSpeed * dt * ( Down( VK_SHIFT ) ? 5.0f : Down( VK_MENU ) ? 0.2f : 1.0f );
        constexpr UINT kQ = 0x10, kW = 0x11, kE = 0x12, kA = 0x1E, kS = 0x1F, kD = 0x20;
        const XMVECTOR direction = XMVectorSet( static_cast<float>( DownScan( kD ) - DownScan( kA ) ),
            static_cast<float>( DownScan( kE ) - DownScan( kQ ) ), static_cast<float>( DownScan( kW ) - DownScan( kS ) ), 0.0f );
        XMStoreFloat3( &offset, XMVector3Normalize( direction ) * step );   // the zero vector stays zero
        const POINT mouse = MouseDelta( window );
        yaw = mouse.x * kMouseDegrees + ( Down( VK_RIGHT ) - Down( VK_LEFT ) ) * kTurnSpeed * dt;
        pitch = mouse.y * kMouseDegrees + ( Down( VK_DOWN ) - Down( VK_UP ) ) * kTurnSpeed * dt;
    } else {
        CaptureMouse( false );
    }
    Move( offset, yaw, pitch );   // also without input: the view must follow the camera every frame
}

void PhotoMode::OnWorldUnload() {
    if ( !g_Active ) return;
    g_Active = false;
    if ( zCTimer* timer = zCTimer::GetTimer() ) timer->factorMotion = g_OldFactor;
    CaptureMouse( false );
    Engine::GAPI->SetEnableGothicInput( true, false );
}
