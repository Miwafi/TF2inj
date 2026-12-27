#pragma once

#include <cstddef>

struct IDirect3DDevice9;

// IDirect3DDevice9 / IDirect3DDevice9Ex vtable hooks + ImGui DX9/Win32
// rendering bootstrap.
//
// Modern d3d9.dll does NOT keep its COM vtables in module-static memory:
// every device object receives its own heap-allocated copy of the vtable at
// creation time. Patching a dummy device's table therefore cannot reach the
// game's device. Instead we:
//   1. create throwaway dummy devices (plain + Ex) purely to CACHE the
//      implementation function pointers (QI / Reset / Present / EndScene /
//      ResetEx) - those are shared by every device of the same class;
//   2. scan the game modules' writable data for the LIVE device (object
//      pointer whose vtable matches the cached signature) and patch that
//      device's own vtable copy;
//   3. run a watchdog that re-scans every few seconds so devices rebuilt
//      after a reset get patched again automatically.
namespace hooks
{
    struct HookDiag
    {
        bool d3d9Module        = false;
        int  implCached        = 0;   // cached device signatures (plain/Ex x NULLREF/HAL)
        int  liveDevices       = 0;   // live device vtables currently hooked
        bool imguiReady        = false;
        int  initAttempts      = 0;
        int  initError         = 0;   // 0 ok, 1 swapchain, 2 hwnd, 3 win32,
                                      // 4 dx9 backend, 5 wndproc
        unsigned long endSceneHits  = 0;
        unsigned long resetHits     = 0;
        unsigned long resetExHits   = 0;
    };

    // Render-block stage markers: esp.cpp/menu.cpp tag the sub-step they are
    // executing so a SEH fault can be attributed to one pipeline stage.
    enum RenderStage
    {
        kStageNone           = 0,
        kStageDx9NewFrame    = 1,
        kStageWin32NewFrame  = 2,
        kStageCoreNewFrame   = 3,
        kStageEsp            = 4,  // whole esp::Render
        kStageMenu           = 5,
        kStageCoreRender     = 6,
        kStageRenderDrawData = 7,
        kStageAim            = 8,  // aimbot frame update
        kStageProjectile     = 9,  // projectile aimbot visuals
        kStageExtras         = 10, // extras::Render (crit HUD, rocket lines)
        kStageBadge          = 41, // esp sub-steps
        kStageEspImpl        = 42,
        kStageEspLog         = 43,
        kStageDebugOverlay   = 44,
        kStageMenuBegin      = 51, // menu sub-steps
        kStageMenuTabs       = 52,
        kStageMenuInfo       = 53,
        kStageMenuVisuals    = 54,
        kStageMenuEnd        = 55,
    };
    void SetRenderStage(int stage);

    // Resolves an address to "module.dll+0xoffset" for fault logs.
    void DescribeAddress(void* addr, char* out, std::size_t outBytes);

    // Caches D3D9 implementation pointers from dummy devices, then waits
    // (up to ~60 s) for the game's live device to appear and patches it.
    // Returns false only if no live device could be found in time.
    bool Install();

    // Re-patches rebuilt devices every few seconds. Never returns; call
    // only after Install() succeeded.
    void RunWatchdog();

    HookDiag GetDiag();

    // True while the menu is open (aimbot must stay passive).
    bool MenuOpen();

    // The menu-open flag storage, for render subscribers that must wire it
    // into ImGui windows (menu::Render takes a bool*).
    bool* MenuOpenPtr();

    // True when the CInput::CreateMove detour is installed. When false the
    // aimbot keeps steering from the render loop (one frame late).
    bool CreateMoveHookActive();

    // The live game device (nullptr until it was located). Used by the menu to
    // upload its icon textures.
    IDirect3DDevice9* Device();

    // Number of Reset/ResetEx calls seen so far. Resources created in the
    // default pool die on a reset, so the menu reloads its textures when this
    // changes.
    unsigned long ResetCount();

    // Requests a safe unload: the render thread restores every hook and a
    // deferred worker frees the module after a short grace period.
    void RequestUnload();

    // Registers the worker thread handle so the watchdog can be joined before
    // the module is freed.
    void SetMainThread(void* handle);
}
