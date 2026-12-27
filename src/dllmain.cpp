#include <windows.h>

#include "hooks.h"
#include "diag_log.h"
#include "tf2_sdk.h"
#include "events.h"

static DWORD WINAPI MainThread(LPVOID /*parameter*/)
{
    diaglog::Init();
    diaglog::Line("worker thread started");

    // In case the DLL is injected before the renderer is ready, retry a few times.
    for (int attempt = 1; attempt <= 10; ++attempt)
    {
        if (hooks::Install())
        {
            diaglog::Line("hooks::Install succeeded on attempt %d", attempt);
            hooks::RunWatchdog(); // keeps rebuilt devices patched; never returns
        }
        diaglog::Line("hooks::Install failed (attempt %d)", attempt);
        Sleep(1000);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE moduleHandle, DWORD reason, LPVOID /*reserved*/)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(moduleHandle);

        HANDLE threadHandle = CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
        if (threadHandle != nullptr)
        {
            // Kept open (not closed) so the unload path can join the watchdog
            // before the module is freed.
            hooks::SetMainThread(threadHandle);
        }
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        // The engine keeps a pointer to our listener; drop it before the
        // module is unmapped or the next event would jump into freed code.
        events::Shutdown();

        // The scope patch lives in client.dll, which outlives this module:
        // put the original byte back so unloading cannot leave the HUD broken.
        tf2::SetScopeOverlaySuppressed(false);
    }
    return TRUE;
}
