#pragma once

/** The engine's global zFILE_VDFS lock (s_criticalSection), which some setups (Archolos) leave NULL. */
namespace VdfsLock {
    /** Puts our lock there if the engine has none; safe to call again later (DLL load, before each world load). */
    void Install();

    /** False in the builds without a lock (Spacer, 1.12F): keep to zFILE_VDFS there. */
    bool Supported();

    /** Holds the lock, for calls that bypass zFILE_VDFS. */
    struct Scope {
        Scope();
        ~Scope();
        Scope( const Scope& ) = delete;
        Scope& operator=( const Scope& ) = delete;
    private:
        void* Held = nullptr;
    };

    /** Logs whose lock zFILE_VDFS ended up using; call once VDFS is initialized. */
    void LogState();
}
