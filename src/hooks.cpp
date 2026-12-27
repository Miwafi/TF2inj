#include "hooks.h"
#include "menu.h"
#include "esp.h"
#include "aim.h"
#include "extras.h"
#include "backstab.h"
#include "projectile.h"
#include "render.h"
#include "tf2_sdk.h"
#include "events.h"
#include "diag_log.h"

#include <windows.h>
#include <d3d9.h>
#include <intrin.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"

// Forward declaration copied from imgui_impl_win32.h (it is inside an #if 0 block there).
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace hooks
{
namespace
{

// ---------------------------------------------------------------------------
// VTable slot layout, counted from the Windows SDK d3d9.h declaration order:
//   IDirect3DDevice9    : IUnknown (0..2) + 116 methods  => slots 0..118
//   IDirect3DDevice9Ex  : + 15 methods                   => slots 119..133
// EndScene=42 / Reset=16 / Present=17 match the canonical D3D9 indices.
// NOTE: ResetEx is slot 132 (an earlier build guessed 44, which is Clear).
// ---------------------------------------------------------------------------
constexpr UINT kEndSceneIndex = 42;
constexpr UINT kResetIndex    = 16;
constexpr UINT kPresentIndex  = 17;
constexpr UINT kResetExIndex  = 132; // IDirect3DDevice9Ex only
constexpr UINT kBaseSlots     = 119; // IDirect3DDevice9 method count
constexpr UINT kExSlots       = 134; // + IDirect3DDevice9Ex method count

using EndSceneFn = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using ResetFn    = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using ResetExFn  = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);

EndSceneFn g_originalEndScene = nullptr;
ResetFn    g_originalReset    = nullptr;
ResetExFn  g_originalResetEx  = nullptr;

IDirect3DDevice9*   g_device        = nullptr;
HWND                g_gameWindow    = nullptr;
WNDPROC             g_originalWndProc = nullptr;

int  g_initAttempts = 0;
int  g_initError    = 0;
bool g_imguiReady   = false;
// Starts closed: the game keeps the mouse in SDL relative mode until the
// user opens the menu with INSERT (HandleToggle -> OnMenuOpen releases it).
// Starting open made the WndProc swallow input and fight the game's cursor
// from the very first frame (flicker + cursor stuck on the crosshair).
bool g_menuOpen     = false;
bool g_insertWasDown = false;
bool g_renderFaulted = false; // set after a SEH fault in the render block
volatile int g_renderStage = 0; // render-block stage marker (see hooks.h)

// Resolution-adaptive UI scale (see ComputeUiScale below). ESP and menu
// metrics derive from the font size, so rescaling the font rescales the
// whole overlay.
constexpr float kUiBaseScale       = 1.5f;  // look tuned at 1920x1080
constexpr int   kUiReferenceHeight = 1080;
int   g_uiBuiltHeight = 0;  // display height the current fonts/style target
float g_uiScale       = 0.0f;

bool        g_sdlReleased = false;
HMODULE     g_sdlModule   = nullptr;
void*       (*g_sdlGetFocus)()            = nullptr;
bool        (*g_sdlSetRel3)(void*, bool)  = nullptr;   // SDL3: per-window API
int         (*g_sdlSetRel2)(int)          = nullptr;   // SDL2: global API

// Diagnostics (read through hooks::GetDiag).
bool            g_d3d9Module  = false;
unsigned long   g_endSceneHits = 0;
unsigned long   g_resetHits    = 0;
unsigned long   g_resetExHits  = 0;

// Best-effort SDL mouse-uncapture while the menu is open. TF2 grabs the
// cursor with SDL relative mouse mode; releasing it makes the OS cursor
// usable even though we also swallow WM_INPUT below. Every symbol is
// resolved dynamically and the whole thing is a no-op when SDL is absent
// or its API moved on.
void ResolveSdl()
{
    if (g_sdlModule != nullptr)
        return;
    HMODULE sdl = GetModuleHandleA("SDL3.dll");
    if (sdl != nullptr)
    {
        g_sdlGetFocus = reinterpret_cast<void* (*)()>(
            reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_GetMouseFocus")));
        g_sdlSetRel3 = reinterpret_cast<bool (*)(void*, bool)>(
            reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_SetWindowRelativeMouseMode")));
    }
    else
    {
        sdl = GetModuleHandleA("SDL2.dll");
        if (sdl != nullptr)
        {
            g_sdlGetFocus = reinterpret_cast<void* (*)()>(
                reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_GetMouseFocus")));
            g_sdlSetRel2 = reinterpret_cast<int (*)(int)>(
                reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_SetRelativeMouseMode")));
        }
    }
    g_sdlModule = sdl;
}

void SetSdlRelativeMode(bool enabled)
{
    ResolveSdl();
    if (g_sdlGetFocus == nullptr)
        return;
    void* window = g_sdlGetFocus();
    if (window == nullptr)
        return;
    if (g_sdlSetRel3 != nullptr)
        g_sdlSetRel3(window, enabled);
    else if (g_sdlSetRel2 != nullptr)
        g_sdlSetRel2(enabled ? 1 : 0);
}

void OnMenuOpen()
{
    if (!g_sdlReleased)
    {
        SetSdlRelativeMode(false);
        g_sdlReleased = true;
    }
}

void OnMenuClose()
{
    if (g_sdlReleased)
    {
        SetSdlRelativeMode(true);
        g_sdlReleased = false;
    }
}

// ---------------------------------------------------------------------------
// Device signature caching + live-device vtable scanning.
//
// The implementation function pointers inside a device's heap vtable are
// shared by every device of the same class (plain/Ex x NULLREF/HAL driver
// type). We cache one signature per class from throwaway dummy devices and
// then look for the game's live device: a pointer stored somewhere in the
// loaded modules' writable data whose vtable matches the signature.
// ---------------------------------------------------------------------------
struct ImplSlots
{
    void* qi       = nullptr; // slot 0
    void* reset    = nullptr; // slot 16
    void* present  = nullptr; // slot 17
    void* endScene = nullptr; // slot 42
    void* resetEx  = nullptr; // slot 132 (Ex only)
    bool  isEx     = false;
    bool  valid    = false;
};

constexpr int kMaxImplSets  = 8;
constexpr int kMaxLiveDevices = 8;

ImplSlots g_implSets[kMaxImplSets];
int       g_implSetCount = 0;

void*     g_liveTables[kMaxLiveDevices] = {};
void*     g_liveOrigEndScene[kMaxLiveDevices] = {};
void*     g_liveOrigReset[kMaxLiveDevices] = {};
void*     g_liveOrigResetEx[kMaxLiveDevices] = {};
bool      g_liveIsEx[kMaxLiveDevices] = {};
int       g_liveCount = 0;

// Unload coordination: the watchdog and the render thread must stop touching
// this module before FreeLibraryAndExitThread runs.
volatile LONG g_stopWatchdog     = 0;
volatile LONG g_unloadRequested  = 0;
void*         g_mainThread       = nullptr;

void UninstallAndFree(); // defined after the CreateMove detour

// Hook thunks are defined further down; the scanner patches tables to them.
HRESULT STDMETHODCALLTYPE HookedEndScene(IDirect3DDevice9* device);
HRESULT STDMETHODCALLTYPE HookedReset(IDirect3DDevice9* device,
                                      D3DPRESENT_PARAMETERS* presentParams);
HRESULT STDMETHODCALLTYPE HookedResetEx(IDirect3DDevice9Ex* device,
                                        D3DPRESENT_PARAMETERS* presentParams,
                                        D3DDISPLAYMODEEX* fullscreenMode);

// Defined after the CreateMove section; retried per frame from EndScene.
void TryInstallClientModeHook();

// True if [address, address+size) is committed and readable. When
// privateOnly is set the memory must also be MEM_PRIVATE (heap) - module
// images (MEM_IMAGE) never contain device objects or their vtables.
bool IsReadableMemory(const void* address, SIZE_T size, bool privateOnly = false)
{
    const std::uint8_t* p   = static_cast<const std::uint8_t*>(address);
    const std::uint8_t* end = p + size;
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi))
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
            return false;
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                    PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                    PAGE_EXECUTE_WRITECOPY;
        if ((mbi.Protect & kReadable) == 0)
            return false;
        if (privateOnly && mbi.Type != MEM_PRIVATE)
            return false;
        p = static_cast<const std::uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

bool LooksLikePointer(std::uintptr_t value)
{
    return value >= 0x10000 && (value & 7) == 0 && value < 0x7FFFFFEFFFFull;
}

// Full signature check. Ex tables are verified including slot 132; plain
// tables additionally must NOT carry the Ex ResetEx pointer (d3d9 shares
// base implementations between both classes, so slots 0/16/17/42 alone
// cannot tell them apart).
bool MatchesSet(void** vt, const ImplSlots& set)
{
    if (!IsReadableMemory(vt, sizeof(void*) * (set.isEx ? kExSlots : kBaseSlots)))
        return false;
    if (vt[0] != set.qi ||
        vt[kResetIndex] != set.reset ||
        vt[kPresentIndex] != set.present ||
        vt[kEndSceneIndex] != set.endScene)
        return false;

    if (!set.isEx)
    {
        void* exSlot = nullptr;
        if (IsReadableMemory(&vt[kResetExIndex], sizeof(void*)))
            exSlot = vt[kResetExIndex];
        for (int i = 0; i < g_implSetCount; ++i)
        {
            if (g_implSets[i].valid && g_implSets[i].isEx &&
                exSlot == g_implSets[i].resetEx)
                return false;
        }
    }
    return true;
}

bool PatchVTableEntry(void** vtable, UINT index, void* hookFunction)
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;

    vtable[index] = hookFunction;

    DWORD ignored = 0;
    VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &ignored);
    return true;
}

// Patches one live device vtable. The originals are published BEFORE the
// entries flip so the very first hooked call always has a valid target.
bool PatchLiveTable(void** vt, const ImplSlots& set, const char* source)
{
    for (int i = 0; i < g_liveCount; ++i)
    {
        if (g_liveTables[i] == reinterpret_cast<void*>(vt))
            return false; // already hooked
    }

    // Never patch a device we cannot track: an untracked patch would keep
    // pointing into this module after UnpatchLiveTables / unload.
    if (g_liveCount >= kMaxLiveDevices)
    {
        static bool loggedFull = false;
        if (!loggedFull)
        {
            loggedFull = true;
            diaglog::Line("live device table full (%d) - refusing untracked "
                          "patch of %p", kMaxLiveDevices,
                          reinterpret_cast<void*>(vt));
        }
        return false;
    }

    EndSceneFn originalEndScene = reinterpret_cast<EndSceneFn>(vt[kEndSceneIndex]);
    ResetFn    originalReset    = reinterpret_cast<ResetFn>(vt[kResetIndex]);
    ResetExFn  originalResetEx  = set.isEx
        ? reinterpret_cast<ResetExFn>(vt[kResetExIndex]) : nullptr;

    g_originalEndScene = originalEndScene;
    g_originalReset    = originalReset;
    if (set.isEx)
        g_originalResetEx = originalResetEx;

    if (!PatchVTableEntry(vt, kEndSceneIndex, reinterpret_cast<void*>(&HookedEndScene)))
        return false;

    // A half-patched table would keep EndScene hooked without being tracked,
    // so roll the previous entries back if a later patch fails.
    if (!PatchVTableEntry(vt, kResetIndex, reinterpret_cast<void*>(&HookedReset)))
    {
        PatchVTableEntry(vt, kEndSceneIndex,
                         reinterpret_cast<void*>(originalEndScene));
        return false;
    }
    if (set.isEx &&
        !PatchVTableEntry(vt, kResetExIndex, reinterpret_cast<void*>(&HookedResetEx)))
    {
        PatchVTableEntry(vt, kResetIndex, reinterpret_cast<void*>(originalReset));
        PatchVTableEntry(vt, kEndSceneIndex,
                         reinterpret_cast<void*>(originalEndScene));
        return false;
    }

    if (g_liveCount < kMaxLiveDevices)
    {
        g_liveOrigEndScene[g_liveCount] =
            reinterpret_cast<void*>(originalEndScene);
        g_liveOrigReset[g_liveCount] = reinterpret_cast<void*>(originalReset);
        g_liveOrigResetEx[g_liveCount] =
            reinterpret_cast<void*>(originalResetEx);
        g_liveIsEx[g_liveCount] = set.isEx;
        g_liveTables[g_liveCount++] = reinterpret_cast<void*>(vt);
    }

    diaglog::Line("live device vtable patched @ %p (ex=%d, via %s)",
                  reinterpret_cast<void*>(vt), set.isEx ? 1 : 0, source);
    return true;
}

// Walks one module's writable sections. Candidate qwords are either device
// object pointers (heap object whose vtable matches) or the QI pointer
// itself (the vtable starts right there).
int ScanModuleForDevices(HMODULE module, const char* moduleName)
{
    const std::uint8_t* base = reinterpret_cast<const std::uint8_t*>(module);
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    const IMAGE_NT_HEADERS* nt =
        reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;
    const std::uint8_t* imageEnd = base + nt->OptionalHeader.SizeOfImage;

    int found = 0;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
    {
        if (!(section->Characteristics & IMAGE_SCN_MEM_WRITE))
            continue; // mutable device pointers can only live in writable data

        std::uintptr_t size = section->Misc.VirtualSize;
        if (size < section->SizeOfRawData)
            size = section->SizeOfRawData;
        if (size < sizeof(void*))
            continue;

        const std::uint8_t* p = base + section->VirtualAddress;
        const std::uint8_t* stop = p + size;
        if (stop > imageEnd)
            stop = imageEnd;
        stop -= sizeof(void*);

        for (; p <= stop; p += sizeof(void*))
        {
            const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(p);
            if (!LooksLikePointer(value))
                continue;

            // Fast path: the qword IS the QI implementation pointer, meaning
            // a device vtable starts at this exact address.
            bool qiHit = false;
            for (int s = 0; s < g_implSetCount; ++s)
            {
                if (g_implSets[s].valid && g_implSets[s].qi == reinterpret_cast<void*>(value))
                {
                    qiHit = true;
                    if (MatchesSet(reinterpret_cast<void**>(const_cast<std::uint8_t*>(p)),
                                   g_implSets[s]) &&
                        PatchLiveTable(reinterpret_cast<void**>(const_cast<std::uint8_t*>(p)),
                                       g_implSets[s], moduleName))
                        ++found;
                    break;
                }
            }
            if (qiHit)
                continue;

            // Regular path: the qword points at the device COM object.
            if (!IsReadableMemory(reinterpret_cast<const void*>(value), sizeof(void*), true))
                continue;
            void** vt = *reinterpret_cast<void***>(value);
            if (!LooksLikePointer(reinterpret_cast<std::uintptr_t>(vt)))
                continue;
            for (int s = 0; s < g_implSetCount; ++s)
            {
                if (g_implSets[s].valid && MatchesSet(vt, g_implSets[s]) &&
                    PatchLiveTable(vt, g_implSets[s], moduleName))
                {
                    ++found;
                    break;
                }
            }
        }
    }
    return found;
}

// Fallback when no module holds the device pointer: scan committed private
// memory for the vtable itself (its first entry is the cached QI pointer).
// One compare per qword, so a few hundred MB cost a few hundred ms.
int ScanHeapForDevices()
{
    int found = 0;
    std::uintptr_t address = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) &&
            !(mbi.Protect & PAGE_GUARD) &&
            mbi.RegionSize > kExSlots * sizeof(void*))
        {
            const std::uint8_t* p = static_cast<const std::uint8_t*>(mbi.BaseAddress);
            const std::uint8_t* stop = p + mbi.RegionSize - kExSlots * sizeof(void*);
            for (; p <= stop; p += sizeof(void*))
            {
                const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(p);
                if (!LooksLikePointer(value))
                    continue;
                bool qiHit = false;
                for (int s = 0; s < g_implSetCount; ++s)
                {
                    if (g_implSets[s].valid && g_implSets[s].qi == reinterpret_cast<void*>(value))
                    {
                        qiHit = true;
                        if (MatchesSet(reinterpret_cast<void**>(const_cast<std::uint8_t*>(p)),
                                       g_implSets[s]) &&
                            PatchLiveTable(reinterpret_cast<void**>(const_cast<std::uint8_t*>(p)),
                                           g_implSets[s], "heap"))
                            ++found;
                        break;
                    }
                }
                (void)qiHit;
            }
        }
        const std::uintptr_t next =
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= address)
            break; // address space wrapped
        address = next;
    }
    return found;
}

// Re-verifies previously hooked tables, scans for new ones and returns the
// number of live device vtables currently hooked.
int PatchLiveDeviceVTables(bool allowHeapScan)
{
    // Prune entries whose device was destroyed meanwhile.
    int live = 0;
    for (int i = 0; i < g_liveCount; ++i)
    {
        void** vt = reinterpret_cast<void**>(g_liveTables[i]);
        if (IsReadableMemory(vt, sizeof(void*) * (kEndSceneIndex + 1)) &&
            vt[kEndSceneIndex] == reinterpret_cast<void*>(&HookedEndScene))
            g_liveTables[live++] = g_liveTables[i];
    }
    g_liveCount = live;

    int found = 0;
    const char* modules[] = {
        "shaderapidx9.dll", "materialsystem.dll", "client.dll",
        "engine.dll", "stdshader_dx9.dll", "vguimatsurface.dll", "d3d9.dll",
    };
    for (const char* name : modules)
    {
        const HMODULE m = GetModuleHandleA(name);
        if (m != nullptr)
            found += ScanModuleForDevices(m, name);
    }

    if (found == 0 && allowHeapScan && g_liveCount == 0)
        ScanHeapForDevices();

    return g_liveCount;
}

// Appends one implementation signature, ignoring duplicates and never growing
// past the fixed array. Install() runs on every retry and re-caches the dummy
// device signatures each time, so an unchecked g_implSets[g_implSetCount++]
// would eventually write past kMaxImplSets and corrupt adjacent globals.
bool StoreImplSet(const ImplSlots& set)
{
    if (!set.valid || g_implSetCount >= kMaxImplSets)
        return false;

    for (int i = 0; i < g_implSetCount; ++i)
    {
        const ImplSlots& cached = g_implSets[i];
        if (cached.valid && cached.isEx == set.isEx &&
            cached.qi == set.qi && cached.reset == set.reset &&
            cached.present == set.present && cached.endScene == set.endScene &&
            cached.resetEx == set.resetEx)
            return false; // identical signature already known
    }

    g_implSets[g_implSetCount++] = set;
    return true;
}

// Creates throwaway dummy devices of the given type purely to cache their
// implementation pointers. NULLREF needs no real hardware; the HAL variant
// is only used as a fallback signature source.
bool CacheImplSlots(D3DDEVTYPE deviceType, const char* tag)
{
    HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
    if (d3d9 == nullptr)
        d3d9 = LoadLibraryA("d3d9.dll");
    if (d3d9 == nullptr)
    {
        diaglog::Line("CacheImplSlots(%s): d3d9.dll not found", tag);
        return false;
    }
    g_d3d9Module = true;

    static bool windowClassReady = false;
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!windowClassReady)
    {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize        = sizeof(windowClass);
        windowClass.lpfnWndProc   = DefWindowProcW;
        windowClass.hInstance     = instance;
        windowClass.lpszClassName = L"TF2InjDummyWindow";
        RegisterClassExW(&windowClass);
        windowClassReady = true;
    }

    HWND dummyWindow = CreateWindowExW(
        0, L"TF2InjDummyWindow", L"TF2InjDummy",
        WS_OVERLAPPEDWINDOW, 0, 0, 100, 100,
        nullptr, nullptr, instance, nullptr);
    if (dummyWindow == nullptr)
        return false;

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed               = TRUE;
    pp.SwapEffect             = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat       = D3DFMT_UNKNOWN;
    pp.hDeviceWindow          = dummyWindow;
    pp.PresentationInterval   = D3DPRESENT_INTERVAL_DEFAULT;

    bool any = false;

    // --- Plain IDirect3DDevice9 ---
    using Direct3DCreate9Fn = IDirect3D9* (__stdcall*)(UINT);
    auto direct3DCreate9 = reinterpret_cast<Direct3DCreate9Fn>(
        reinterpret_cast<void*>(GetProcAddress(d3d9, "Direct3DCreate9")));
    if (direct3DCreate9 != nullptr)
    {
        IDirect3D9* d3d = direct3DCreate9(D3D_SDK_VERSION);
        if (d3d != nullptr)
        {
            IDirect3DDevice9* device = nullptr;
            HRESULT hr = d3d->CreateDevice(
                D3DADAPTER_DEFAULT, deviceType, dummyWindow,
                D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device);
            if (FAILED(hr))
            {
                hr = d3d->CreateDevice(
                    D3DADAPTER_DEFAULT, deviceType, dummyWindow,
                    D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &device);
            }
            if (SUCCEEDED(hr) && device != nullptr)
            {
                void** vt = *reinterpret_cast<void***>(device);
                ImplSlots set;
                set.isEx  = false;
                set.valid = IsReadableMemory(vt, sizeof(void*) * kBaseSlots);
                if (set.valid)
                {
                    set.qi       = vt[0];
                    set.reset    = vt[kResetIndex];
                    set.present  = vt[kPresentIndex];
                    set.endScene = vt[kEndSceneIndex];
                    any = true;
                    if (StoreImplSet(set))
                        diaglog::Line("%s plain impls cached (table @ %p): endscene %p present %p reset %p",
                                      tag, reinterpret_cast<void*>(vt),
                                      set.endScene, set.present, set.reset);
                }
                device->Release();
            }
            d3d->Release();
        }
    }

    // --- IDirect3DDevice9Ex (TF2 default: mat_d3d9ex 1) ---
    using Direct3DCreate9ExFn = HRESULT (__stdcall*)(UINT, IDirect3D9Ex**);
    auto direct3DCreate9Ex = reinterpret_cast<Direct3DCreate9ExFn>(
        reinterpret_cast<void*>(GetProcAddress(d3d9, "Direct3DCreate9Ex")));
    if (direct3DCreate9Ex != nullptr)
    {
        IDirect3D9Ex* d3dEx = nullptr;
        if (SUCCEEDED(direct3DCreate9Ex(D3D_SDK_VERSION, &d3dEx)) && d3dEx != nullptr)
        {
            IDirect3DDevice9Ex* deviceEx = nullptr;
            HRESULT hr = d3dEx->CreateDeviceEx(
                D3DADAPTER_DEFAULT, deviceType, dummyWindow,
                D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr, &deviceEx);
            if (FAILED(hr))
            {
                hr = d3dEx->CreateDeviceEx(
                    D3DADAPTER_DEFAULT, deviceType, dummyWindow,
                    D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, nullptr, &deviceEx);
            }
            if (SUCCEEDED(hr) && deviceEx != nullptr)
            {
                void** vt = *reinterpret_cast<void***>(deviceEx);
                ImplSlots set;
                set.isEx  = true;
                set.valid = IsReadableMemory(vt, sizeof(void*) * kExSlots);
                if (set.valid)
                {
                    set.qi       = vt[0];
                    set.reset    = vt[kResetIndex];
                    set.present  = vt[kPresentIndex];
                    set.endScene = vt[kEndSceneIndex];
                    set.resetEx  = vt[kResetExIndex];
                    any = true;
                    if (StoreImplSet(set))
                        diaglog::Line("%s d3d9ex impls cached (table @ %p): endscene %p present %p reset %p resetex %p",
                                      tag, reinterpret_cast<void*>(vt),
                                      set.endScene, set.present, set.reset, set.resetEx);
                }
                deviceEx->Release();
            }
            d3dEx->Release();
        }
    }

    DestroyWindow(dummyWindow);
    return any;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
LRESULT CALLBACK HookedWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (g_imguiReady && g_menuOpen && hWnd == g_gameWindow)
    {
        // Feed every message to ImGui first.
        if (ImGui_ImplWin32_WndProcHandler(hWnd, message, wParam, lParam))
            return TRUE;

        // While the cursor/keyboard is over the menu, swallow raw mouse
        // (WM_INPUT drives TF2's camera through SDL) and keyboard messages
        // so the game does not react to menu interaction.
        const ImGuiIO& io = ImGui::GetIO();
        if (io.WantCaptureMouse &&
            (message == WM_INPUT ||
             (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST)))
        {
            return TRUE;
        }
        if (io.WantCaptureKeyboard &&
            message >= WM_KEYFIRST && message <= WM_KEYLAST)
        {
            return TRUE;
        }
    }

    if (g_originalWndProc != nullptr)
        return CallWindowProcW(g_originalWndProc, hWnd, message, wParam, lParam);

    return DefWindowProcW(hWnd, message, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Resolution-adaptive UI scaling. The look is tuned at 1920x1080 with a 1.5x
// base scale; on any other resolution the whole overlay scales proportionally
// with the display height. Fonts are rasterized at the scaled pixel size
// (crisp), and rebuilt when a device Reset reports a different resolution.
// ---------------------------------------------------------------------------
float ComputeUiScale(int displayHeight)
{
    if (displayHeight <= 0)
        return kUiBaseScale;
    const float s = kUiBaseScale *
                    static_cast<float>(displayHeight) /
                    static_cast<float>(kUiReferenceHeight);
    return std::clamp(s, 0.75f, 4.0f);
}

// Current display size: present-parameter backbuffer when set, otherwise the
// game window client rect (windowed resets carry 0 x 0 parameters).
bool GetDisplaySize(IDirect3DDevice9* device, int& w, int& h)
{
    w = 0;
    h = 0;
    if (device != nullptr)
    {
        IDirect3DSwapChain9* swapChain = nullptr;
        if (SUCCEEDED(device->GetSwapChain(0, &swapChain)) &&
            swapChain != nullptr)
        {
            D3DPRESENT_PARAMETERS pp{};
            if (SUCCEEDED(swapChain->GetPresentParameters(&pp)))
            {
                w = static_cast<int>(pp.BackBufferWidth);
                h = static_cast<int>(pp.BackBufferHeight);
            }
            swapChain->Release();
        }
    }
    if (h <= 0 && g_gameWindow != nullptr)
    {
        RECT rc{};
        if (GetClientRect(g_gameWindow, &rc))
        {
            w = static_cast<int>(rc.right - rc.left);
            h = static_cast<int>(rc.bottom - rc.top);
        }
    }
    return w > 0 && h > 0;
}

// (Re)builds the font atlas + style metrics for a UI scale. Safe mid-session:
// with RendererHasTextures the DX9 backend recreates font textures lazily on
// the next frame, so ClearFonts() needs no explicit texture invalidation.
void BuildUiAssets(float uiScale, int displayHeight)
{
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->ClearFonts();

    const float fontPixels = 13.0f * uiScale;
    const ImWchar* cjkRanges =
        io.Fonts->GetGlyphRangesChineseSimplifiedCommon();

    // Latin base font first; if it has no CJK coverage, merge a Chinese font
    // underneath it so the language switch can render either script.
    struct FontCandidate { const char* path; bool cjk; };
    const FontCandidate kFontCandidates[] = {
        { "C:\\Windows\\Fonts\\segoeui.ttf", false },
        { "C:\\Windows\\Fonts\\msyh.ttc",    true  },
    };
    const char* kCjkCandidates[] = {
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\simhei.ttf",
        "C:\\Windows\\Fonts\\simsun.ttc",
    };

    bool fontLoaded = false;
    bool hasCjk     = false;
    for (const FontCandidate& candidate : kFontCandidates)
    {
        if (GetFileAttributesA(candidate.path) == INVALID_FILE_ATTRIBUTES)
            continue;
        ImFontConfig cfg;
        cfg.OversampleH = 3;
        cfg.OversampleV = 2;
        cfg.PixelSnapH = false;
        if (io.Fonts->AddFontFromFileTTF(candidate.path, fontPixels, &cfg,
                                         candidate.cjk ? cjkRanges
                                                       : nullptr) != nullptr)
        {
            fontLoaded = true;
            hasCjk     = candidate.cjk;
            break;
        }
    }
    if (fontLoaded && !hasCjk)
    {
        for (const char* path : kCjkCandidates)
        {
            if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
                continue;
            ImFontConfig merge;
            merge.MergeMode   = true;
            merge.OversampleH = 3;
            merge.OversampleV = 2;
            merge.PixelSnapH  = false;
            if (io.Fonts->AddFontFromFileTTF(path, fontPixels, &merge,
                                             cjkRanges) != nullptr)
            {
                hasCjk = true;
                break;
            }
        }
    }
    if (!fontLoaded)
    {
        ImFontConfig fontConfig;
        fontConfig.SizePixels = fontPixels;
        io.Fonts->AddFontDefault(&fontConfig);
    }

    menu::ApplyTheme();
    ImGui::GetStyle().ScaleAllSizes(uiScale);

    g_uiScale       = uiScale;
    g_uiBuiltHeight = displayHeight;
    diaglog::Line("ui assets built: scale %.2f (font %.1f px, cjk %d) "
                  "for %d px height",
                  uiScale, fontPixels, hasCjk ? 1 : 0, displayHeight);
}

// Rebuilds UI assets when a Reset reports a resolution change. A 5%
// hysteresis keeps mode flips / alt-tab from triggering rebuilds.
void MaybeRebuildUiForResolution(int newHeight)
{
    if (!g_imguiReady || newHeight <= 0 || g_uiBuiltHeight <= 0)
        return;
    const int diff = newHeight > g_uiBuiltHeight
        ? newHeight - g_uiBuiltHeight
        : g_uiBuiltHeight - newHeight;
    if (diff * 20 < g_uiBuiltHeight)
        return;
    BuildUiAssets(ComputeUiScale(newHeight), newHeight);
}

// ---------------------------------------------------------------------------
// ImGui bootstrap (runs on the game's render thread, inside EndScene).
// Retries across frames because the first calls can land while the swapchain
// is still being set up; every failure reason is recorded in g_initError.
// ---------------------------------------------------------------------------
void CleanupPartialInit()
{
    if (g_gameWindow != nullptr && g_originalWndProc != nullptr)
    {
        SetWindowLongPtrW(g_gameWindow, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(g_originalWndProc));
        g_originalWndProc = nullptr;
    }
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_device) { g_device->Release(); g_device = nullptr; }
    g_gameWindow = nullptr;
}

bool TryInitializeImGui(IDirect3DDevice9* device)
{
    if (g_imguiReady)
        return true;
    if (g_initAttempts >= 60) // stop retrying after ~1s of frames
        return false;
    ++g_initAttempts;

    // The game window: present parameters carry the HWND the swapchain was
    // created with (SDL owns it).
    IDirect3DSwapChain9* swapChain = nullptr;
    if (FAILED(device->GetSwapChain(0, &swapChain)) || swapChain == nullptr)
    {
        g_initError = 1;
        diaglog::Line("init attempt %d: GetSwapChain failed", g_initAttempts);
        return false;
    }

    D3DPRESENT_PARAMETERS pp{};
    HWND window = nullptr;
    if (SUCCEEDED(swapChain->GetPresentParameters(&pp)))
        window = pp.hDeviceWindow;
    swapChain->Release();

    if (window == nullptr)
    {
        g_initError = 2;
        diaglog::Line("init attempt %d: no hDeviceWindow", g_initAttempts);
        return false;
    }
    diaglog::Line("init attempt %d: game window %p", g_initAttempts,
                  reinterpret_cast<void*>(window));

    g_device = device;
    g_device->AddRef();
    g_gameWindow = window;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // do not dump imgui.ini into the game directory

    // Resolution-adaptive UI scale: rasterize the UI font at a larger pixel
    // size (crisp, unlike io.FontGlobalScale which stretches the atlas
    // bitmap), then scale every style metric so controls grow with the text.
    int dispW = 0, dispH = 0;
    GetDisplaySize(device, dispW, dispH);
    BuildUiAssets(ComputeUiScale(dispH), dispH);

    if (!ImGui_ImplWin32_Init(g_gameWindow))
    {
        g_initError = 3;
        diaglog::Line("init attempt %d: ImGui_ImplWin32_Init failed", g_initAttempts);
        CleanupPartialInit();
        return false;
    }
    if (!ImGui_ImplDX9_Init(g_device))
    {
        g_initError = 4;
        diaglog::Line("init attempt %d: ImGui_ImplDX9_Init failed", g_initAttempts);
        CleanupPartialInit();
        return false;
    }

    g_originalWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_gameWindow, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(&HookedWndProc)));
    if (g_originalWndProc == nullptr)
    {
        g_initError = 5;
        diaglog::Line("init attempt %d: SetWindowLongPtr failed", g_initAttempts);
        CleanupPartialInit();
        return false;
    }

    g_initError = 0;
    g_imguiReady = true;
    diaglog::Line("ImGui ready after %d attempt(s)", g_initAttempts);
    return true;
}

void ShutdownImGui()
{
    if (!g_imguiReady)
        return;
    g_imguiReady = false;

    OnMenuClose();

    if (g_gameWindow != nullptr && g_originalWndProc != nullptr)
    {
        SetWindowLongPtrW(g_gameWindow, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(g_originalWndProc));
        g_originalWndProc = nullptr;
    }

    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    if (g_device) { g_device->Release(); g_device = nullptr; }
    g_gameWindow = nullptr;
}

void HandleToggle()
{
    const bool insertDown = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
    if (insertDown && !g_insertWasDown)
    {
        g_menuOpen = !g_menuOpen;
        if (g_menuOpen)
            OnMenuOpen();
        else
        {
            OnMenuClose();
            if (g_imguiReady)
                ImGui::GetIO().ClearEventsQueue(); // avoid stuck keys after closing
        }
    }
    g_insertWasDown = insertDown;
}

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------
// Resolves an address to "module.dll+0xoffset" so fault logs point at the
// owning module instead of a raw address. (Implementation lives in the
// anonymous namespace; the public wrapper below is what esp.cpp links to.)
void DescribeAddressImpl(void* addr, char* out, size_t outBytes)
{
    if (addr == nullptr)
    {
        _snprintf_s(out, outBytes, _TRUNCATE, "0x0");
        return;
    }
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(addr), &mod) &&
        mod != nullptr)
    {
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(mod, path, MAX_PATH) > 0)
        {
            const char* base = path;
            for (const char* p = path; *p; ++p)
                if (*p == '\\' || *p == '/')
                    base = p + 1;
            _snprintf_s(out, outBytes, _TRUNCATE, "%s+0x%tx", base,
                        static_cast<char*>(addr) - reinterpret_cast<char*>(mod));
            return;
        }
    }
    _snprintf_s(out, outBytes, _TRUNCATE, "%p", addr);
}

HRESULT STDMETHODCALLTYPE HookedEndScene(IDirect3DDevice9* device)
{
    ++g_endSceneHits;

    // Unload requested from the menu. Tear everything down on the render
    // thread (no other thread can be inside this module), hand this frame to
    // the original EndScene, and let the deferred free thread wait briefly
    // before calling FreeLibraryAndExitThread.
    if (InterlockedCompareExchange(&g_unloadRequested, 1, 1) == 1)
    {
        static LONG unloadOnce = 0;
        EndSceneFn original = g_originalEndScene;
        if (InterlockedCompareExchange(&unloadOnce, 1, 0) == 0)
            UninstallAndFree();
        return original != nullptr ? original(device) : D3D_OK;
    }

    if (g_endSceneHits == 1)
        diaglog::Line("EndScene hook live (first call)");

    // Injecting during a map load can land while the client-mode global is
    // still null, which used to leave the hook permanently uninstalled (and
    // silent aim degraded to the late command write). Retry per frame; the
    // install itself is a guarded vtable check, so this costs one branch.
    TryInstallClientModeHook();

    TryInitializeImGui(device);

    if (g_imguiReady && !g_renderFaulted)
    {
        HandleToggle();

        // SEH guard: a fault anywhere in the overlay must not take the game
        // down - log the code + stage + faulting addresses and disable
        // rendering for the rest of the session instead. Everything inside
        // is POD-only (no C++ unwinding).
        EXCEPTION_POINTERS* info = nullptr;
        unsigned long faultCode = 0;
        int faultStage = 0;
        __try
        {
            g_renderStage = kStageDx9NewFrame;
            ImGui_ImplDX9_NewFrame();

            g_renderStage = kStageWin32NewFrame;
            ImGui_ImplWin32_NewFrame();

            g_renderStage = kStageCoreNewFrame;
            ImGui::NewFrame();

            // The whole feature pipeline (ESP, aim visuals, projectile,
            // extras, menu) is dispatched through the render bus; hooks only
            // feed it one call per frame and stay out of the draw order.
            render::Init();
            render::Run();

            g_renderStage = kStageCoreRender;
            ImGui::Render();

            g_renderStage = kStageRenderDrawData;
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());

            g_renderStage = kStageNone;
        }
        __except ((info = GetExceptionInformation()),
                  (faultCode = info->ExceptionRecord->ExceptionCode),
                  (faultStage = g_renderStage),
                  EXCEPTION_EXECUTE_HANDLER)
        {
            g_renderFaulted = true;
            // For 0xC0000005: Information[0] = 0 read / 1 write / 8 execute
            // (DEP - an execute fault with bad=0 means a null function call),
            // Information[1] = the bad address that was accessed.
            ULONG_PTR op = info->ExceptionRecord->NumberParameters > 0
                ? info->ExceptionRecord->ExceptionInformation[0] : 0;
            ULONG_PTR bad = info->ExceptionRecord->NumberParameters > 1
                ? info->ExceptionRecord->ExceptionInformation[1] : 0;
            const char* opName = op == 1 ? "write"
                               : op == 8 ? "execute"
                               : "read";
            char where[96]    = {};
            char whereBad[96] = {};
            DescribeAddress(info->ExceptionRecord->ExceptionAddress,
                            where, sizeof(where));
            DescribeAddress(reinterpret_cast<void*>(bad),
                            whereBad, sizeof(whereBad));
            diaglog::Line("RENDER SEH FAULT 0x%08lX stage=%d at %s (%s bad=%s) - overlay disabled for session",
                          faultCode, faultStage, where, opName, whereBad);
        }
        g_renderStage = kStageNone;
    }

    if (g_originalEndScene == nullptr)
        return S_OK;
    return g_originalEndScene(device);
}

HRESULT STDMETHODCALLTYPE HookedReset(IDirect3DDevice9* device,
                                      D3DPRESENT_PARAMETERS* presentParams)
{
    ++g_resetHits;
    if (g_resetHits == 1)
        diaglog::Line("Reset hook live (first call)");

    if (g_imguiReady)
    {
        ImGui_ImplDX9_InvalidateDeviceObjects();
        // A Reset usually means a mode change: rescale the UI to the new
        // backbuffer height before the device comes back.
        MaybeRebuildUiForResolution(presentParams != nullptr
            ? static_cast<int>(presentParams->BackBufferHeight) : 0);
    }

    const HRESULT result = g_originalReset != nullptr
        ? g_originalReset(device, presentParams)
        : S_OK;

    if (g_imguiReady && SUCCEEDED(result))
    {
        // Windowed resets carry 0 x 0 backbuffer params: resolve the real
        // client size now.
        if (presentParams == nullptr || presentParams->BackBufferHeight == 0)
        {
            int w = 0, h = 0;
            if (GetDisplaySize(device, w, h))
                MaybeRebuildUiForResolution(h);
        }
        ImGui_ImplDX9_CreateDeviceObjects();
    }

    return result;
}

// D3D9Ex devices rebuild through ResetEx, not Reset (slot 132 - see the
// slot table at the top of this file). TF2 (mat_d3d9ex 1) goes through here
// on map load / video changes - skipping this hook left ImGui's
// default-pool textures stale after the first reset (crash).
HRESULT STDMETHODCALLTYPE HookedResetEx(IDirect3DDevice9Ex* device,
                                        D3DPRESENT_PARAMETERS* presentParams,
                                        D3DDISPLAYMODEEX* fullscreenMode)
{
    ++g_resetExHits;
    if (g_resetExHits == 1)
        diaglog::Line("ResetEx hook live (first call)");

    if (g_imguiReady)
    {
        ImGui_ImplDX9_InvalidateDeviceObjects();
        // TF2 (mat_d3d9ex 1) lands here on video mode changes: rescale the
        // UI to the new backbuffer height before the device comes back.
        MaybeRebuildUiForResolution(presentParams != nullptr
            ? static_cast<int>(presentParams->BackBufferHeight) : 0);
    }

    const HRESULT result = g_originalResetEx != nullptr
        ? g_originalResetEx(device, presentParams, fullscreenMode)
        : S_OK;

    if (SUCCEEDED(result))
    {
        if (g_imguiReady)
        {
            // Windowed resets carry 0 x 0 backbuffer params: resolve the
            // real client size now.
            if (presentParams == nullptr || presentParams->BackBufferHeight == 0)
            {
                int w = 0, h = 0;
                if (GetDisplaySize(reinterpret_cast<IDirect3DDevice9*>(device), w, h))
                    MaybeRebuildUiForResolution(h);
            }
            ImGui_ImplDX9_CreateDeviceObjects();
        }
        else
            TryInitializeImGui(reinterpret_cast<IDirect3DDevice9*>(device));
    }

    return result;
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------
bool MenuOpen()
{
    return g_menuOpen;
}

bool* MenuOpenPtr()
{
    return &g_menuOpen;
}

IDirect3DDevice9* Device()
{
    return g_device;
}

unsigned long ResetCount()
{
    return g_resetHits + g_resetExHits;
}

void SetRenderStage(int stage)
{
    g_renderStage = stage;
}

void DescribeAddress(void* addr, char* out, size_t outBytes)
{
    DescribeAddressImpl(addr, out, outBytes);
}

namespace
{
    // CInput::CreateMove (client.dll+0x2C0F70, dump 2026-12-12) is the
    // once-per-tick function
    // that turns the tick's input into a CUserCmd. The first 12 bytes are
    // three movs plus "push rbp" (3+4+4+1, no rip-relative operand and no
    // branch), so they can be copied verbatim into a trampoline and replaced
    // with a 12-byte absolute jump. The prologue is compared against the bytes
    // this was written for before patching, so a game update degrades to
    // "hook not installed" instead of jumping into garbage.
    using CreateMoveFn = void (__fastcall*)(void*, int, float, bool);

    // Target from offsets.h (dump 2026-12-27); the stolen-prologue bytes
    // below are checked against the live target before patching, so a build
    // whose prologue differs degrades to "hook not installed" instead of
    // corrupting the function.
    constexpr std::uintptr_t kOffCreateMove        = tf2::offsets::dwCreateMove;
    constexpr std::size_t    kCreateMovePatchLen   = 12;

    const unsigned char kCreateMovePrologue[kCreateMovePatchLen] = {
        0x48, 0x8B, 0xC4,             // mov  rax, rsp
        0x48, 0x89, 0x58, 0x08,       // mov  [rax+8], rbx
        0x48, 0x89, 0x70, 0x18,       // mov  [rax+18h], rsi
        0x55,                         // push rbp
    };

    CreateMoveFn g_originalCreateMove = nullptr;
    bool         g_createMoveHooked   = false;

    // Refcount of game threads currently inside one of our CreateMove
    // detours. The unload path restores the patches first (no new entries
    // can begin), then waits for this to hit zero before the trampoline is
    // freed, so a mid-tick thread never executes freed code.
    volatile LONG g_insideCreateMove = 0;
    // Set once the client-mode CreateMove entry is intercepted: from then on
    // the per-tick features run there, inside CInput::CreateMove.
    bool         g_clientModeHooked   = false;
    // Silent aim writes the aim angles into the command (so the server gets
    // them) but must leave the camera where the player pointed. The engine
    // consumes cmd->viewangles inside CInput::CreateMove, so the pre-aim
    // angles captured in the client-mode hook are restored right after the
    // original CInput::CreateMove returns.
    float        g_silentRestoreAngles[3] = {};
    bool         g_silentRestorePending   = false;

    void HookedCreateMoveImpl(void* input, int sequence,
                              float frametime, bool active)
    {
        if (g_originalCreateMove != nullptr)
            g_originalCreateMove(input, sequence, frametime, active);

        // The client-mode hook already ran the per-tick features inside
        // CInput::CreateMove, before the command is copied and checksummed.
        // Running them here too would duplicate the work and arrive after the
        // engine consumed the angles.
        if (g_clientModeHooked)
        {
            // Silent aim: give the camera back to the player now that the
            // engine has consumed (and will transmit) the aimed command.
            if (g_silentRestorePending)
            {
                g_silentRestorePending = false;
                tf2::SetViewAngles(g_silentRestoreAngles);
            }
            return;
        }

        // Per-tick features are not wrapped by the render guard, so a bad read
        // in any of them would unwind into the engine's input loop and take the
        // game down. Swallow the fault and keep the tick.
        __try
        {
            // The projectile controller claims the tick when the active weapon
            // is in its generated table; the hitscan aim assist must then stay
            // out of the command or the two would overwrite each other.
            if (!projectile::OnCreateMove(input, sequence, frametime))
                aim::OnCreateMove(input, sequence, frametime);
            backstab::OnCreateMove(input, sequence);
            // Publish the angles this tick's command ended up with (including
            // the aimbot's write) so the overlay projects with the live camera
            // instead of the networked copy that trails it.
            tf2::CacheUserCmdView(input, sequence);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                diaglog::Line("CreateMove SEH fault - tick skipped");
            }
        }
    }

    // Public entry: marks the tick in progress so the unload path can wait
    // for this detour to finish before freeing the trampoline.
    void __fastcall HookedCreateMove(void* input, int sequence,
                                     float frametime, bool active)
    {
        InterlockedIncrement(&g_insideCreateMove);
        HookedCreateMoveImpl(input, sequence, frametime, active);
        InterlockedDecrement(&g_insideCreateMove);
    }

    void InstallCreateMoveHook()
    {
        HMODULE client = GetModuleHandleA("client.dll");
        if (client == nullptr)
        {
            diaglog::Line("CreateMove hook: client.dll not loaded");
            return;
        }

        auto* target = reinterpret_cast<unsigned char*>(client) + kOffCreateMove;
        if (std::memcmp(target, kCreateMovePrologue, kCreateMovePatchLen) != 0)
        {
            diaglog::Line("CreateMove hook: prologue mismatch at client.dll+0x%llX "
                          "(found %02X %02X %02X %02X %02X %02X %02X %02X "
                          "%02X %02X %02X %02X)",
                          static_cast<unsigned long long>(kOffCreateMove),
                          target[0], target[1], target[2], target[3],
                          target[4], target[5], target[6], target[7],
                          target[8], target[9], target[10], target[11]);
            return;
        }

        auto* trampoline = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE,
                         PAGE_EXECUTE_READWRITE));
        if (trampoline == nullptr)
        {
            diaglog::Line("CreateMove hook: VirtualAlloc failed");
            return;
        }

        std::memcpy(trampoline, target, kCreateMovePatchLen);
        // Jump back to the first instruction after the stolen prologue.
        unsigned char jumpBack[14] = { 0xFF, 0x25, 0, 0, 0, 0 };
        *reinterpret_cast<void**>(jumpBack + 6) = target + kCreateMovePatchLen;
        std::memcpy(trampoline + kCreateMovePatchLen, jumpBack,
                    sizeof(jumpBack));

        // "mov rax, imm64 ; jmp rax" is exactly 12 bytes, which fits the
        // stolen prologue; a "jmp [rip+0]" needs 14 and would cut into the
        // next instruction. rax is scratch at function entry (the original
        // prologue overwrites it anyway), so clobbering it is safe.
        unsigned char patch[kCreateMovePatchLen] = { 0x48, 0xB8 };
        *reinterpret_cast<void**>(patch + 2) =
            reinterpret_cast<void*>(&HookedCreateMove);
        patch[10] = 0xFF;
        patch[11] = 0xE0;

        DWORD oldProtect = 0;
        if (!VirtualProtect(target, kCreateMovePatchLen,
                            PAGE_EXECUTE_READWRITE, &oldProtect))
        {
            diaglog::Line("CreateMove hook: VirtualProtect failed");
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return;
        }
        std::memcpy(target, patch, kCreateMovePatchLen);
        VirtualProtect(target, kCreateMovePatchLen, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), target, kCreateMovePatchLen);

        g_originalCreateMove = reinterpret_cast<CreateMoveFn>(trampoline);
        g_createMoveHooked = true;
        diaglog::Line("CreateMove hook installed (client.dll+0x%llX)",
                      static_cast<unsigned long long>(kOffCreateMove));
    }

    // -----------------------------------------------------------------
    // Client-mode CreateMove, called from inside CInput::CreateMove at
    // client.dll+0x2C1277 as (this, input_sample_time, CUserCmd*).
    //
    // CInput::CreateMove only copies the finished command into the outgoing
    // move and seals its checksum *after* this returns. Angles written here
    // are therefore part of what the engine transmits, whereas a write after
    // the whole CInput::CreateMove detour lands after those steps and the
    // server never sees it (the overlay still reads the modified slot, which
    // is why only the ESP seemed to move).
    //
    // The interface pointer is the global loaded right before that call
    // (offsets.h dwClientModeGlobal) and the method is vtable slot
    // 0xA8/8 = 21. The vtable entry is swapped instead of patching a
    // prologue, so no instruction-length assumption is needed.
    //
    // dwClientModeGlobal is UNVERIFIED and dwCreateMoveCallReturn DERIVED
    // (see offsets.h): on the 2026-12-27 build verify both in a debugger.
    // If they are stale the client-mode hook fails its executable-slot
    // check and degrades safely to the CInput::CreateMove detour path
    // (silent aim becomes a late write).
    constexpr std::uintptr_t kOffClientModeGlobal = tf2::offsets::dwClientModeGlobal;
    constexpr unsigned       kClientModeSlot      = 21;
    // Return address inside CInput::CreateMove right after the client-mode
    // call. CInput::ExtraMouseSample invokes the same vtable slot with a
    // stack-local dummy command and then copies that command's angles
    // straight into the engine camera; writing aim angles there would move
    // the view without ever transmitting a shot.
    constexpr std::uintptr_t kCreateMoveCallReturn = tf2::offsets::dwCreateMoveCallReturn;

    using ClientModeCreateMoveFn = bool (__fastcall*)(void*, float, void*);
    ClientModeCreateMoveFn g_originalClientModeCreateMove = nullptr;
    void** g_clientModeVtable = nullptr;

    bool ExecutableInModule(const void* address, const HMODULE module)
    {
        if (address == nullptr || module == nullptr)
            return false;
        MEMORY_BASIC_INFORMATION info = {};
        if (VirtualQuery(address, &info, sizeof(info)) == 0)
            return false;
        if (info.State != MEM_COMMIT || info.AllocationBase != module)
            return false;
        const DWORD prot = info.Protect & 0xFF;
        return prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ ||
               prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    }

    // The original runs first so the game's own command edits are preserved,
    // then the aimbot overwrites the view angles (and its own button bits).
    bool HookedClientModeCreateMoveImpl(void* thisptr, float frametime,
                                        void* cmd)
    {
        const bool result =
            g_originalClientModeCreateMove != nullptr
                ? g_originalClientModeCreateMove(thisptr, frametime, cmd)
                : false;

        // Only CInput::CreateMove builds the command that is actually
        // transmitted and then sealed with its checksum. Every other caller
        // (ExtraMouseSample feeds a dummy command's angles to the engine
        // camera) must keep the player's own view: an aim write there has no
        // effect on the shot and only turns the camera.
        HMODULE clientModule = GetModuleHandleA("client.dll");
        const std::uintptr_t returnAddress =
            reinterpret_cast<std::uintptr_t>(_ReturnAddress());
        const bool fromCreateMove =
            clientModule != nullptr &&
            returnAddress == reinterpret_cast<std::uintptr_t>(clientModule) +
                                 kCreateMoveCallReturn;
        if (!fromCreateMove)
        {
            static bool loggedExtraCaller = false;
            if (!loggedExtraCaller && clientModule != nullptr)
            {
                loggedExtraCaller = true;
                diaglog::Line("client-mode CreateMove: caller client.dll+0x%llX "
                              "is not CInput::CreateMove - aim skipped there",
                              static_cast<unsigned long long>(
                                  returnAddress -
                                  reinterpret_cast<std::uintptr_t>(clientModule)));
            }
            return result;
        }

        __try
        {
            const int sequence = tf2::GetUserCmdNumber(cmd);
            if (sequence >= 0 && tf2::IsInGame())
            {
                // Remember where the player was actually looking before the
                // aimbot overwrites the command: silent aim restores exactly
                // these angles to the camera later this tick.
                float originalAngles[3] = {};
                const bool haveOriginal =
                    tf2::ReadUserCmdAngles(cmd, originalAngles);

                // The features normally walk CInput to find this same slot;
                // hand them the command while it is still mutable.
                tf2::SetDirectUserCmd(cmd);
                if (!projectile::OnCreateMove(nullptr, sequence, frametime))
                    aim::OnCreateMove(nullptr, sequence, frametime);
                backstab::OnCreateMove(nullptr, sequence);

                if (haveOriginal && aim::g_settings.silentAim)
                {
                    std::memcpy(g_silentRestoreAngles, originalAngles,
                                sizeof(g_silentRestoreAngles));
                    g_silentRestorePending = true;
                    // The overlay must project with the camera the player
                    // keeps, not the aimed command angles.
                    tf2::CacheViewAngles(originalAngles);
                }
                else
                {
                    // Publish the angles this tick's command ended up with
                    // (including the aimbot's write) so the overlay projects
                    // with the live camera.
                    tf2::CacheUserCmdView(nullptr, sequence);
                }
                tf2::ClearDirectUserCmd();
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            tf2::ClearDirectUserCmd();
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                diaglog::Line("client-mode CreateMove SEH fault - tick skipped");
            }
        }
        return result;
    }

    // Public entry: marks the tick in progress (same guard as the
    // CInput::CreateMove detour above) for the unload path.
    bool __fastcall HookedClientModeCreateMove(void* thisptr, float frametime,
                                               void* cmd)
    {
        InterlockedIncrement(&g_insideCreateMove);
        const bool result =
            HookedClientModeCreateMoveImpl(thisptr, frametime, cmd);
        InterlockedDecrement(&g_insideCreateMove);
        return result;
    }

    void InstallClientModeHook()
    {
        HMODULE client = GetModuleHandleA("client.dll");
        if (client == nullptr)
            return;

        void* iface = nullptr;
        void** vt = nullptr;
        void* fn = nullptr;
        __try
        {
            iface = *reinterpret_cast<void**>(
                reinterpret_cast<std::uintptr_t>(client) +
                kOffClientModeGlobal);
            if (iface != nullptr)
            {
                vt = *reinterpret_cast<void***>(iface);
                fn = vt[kClientModeSlot];
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            vt = nullptr;
        }

        if (vt == nullptr || fn == nullptr ||
            !ExecutableInModule(fn, client) ||
            *reinterpret_cast<const unsigned char*>(fn) == 0xCC)
        {
            diaglog::Line("client-mode CreateMove hook: slot %u unusable, "
                          "falling back to the late command write",
                          kClientModeSlot);
            return;
        }

        DWORD oldProtect = 0;
        if (!VirtualProtect(&vt[kClientModeSlot], sizeof(void*),
                            PAGE_READWRITE, &oldProtect))
        {
            diaglog::Line("client-mode CreateMove hook: VirtualProtect failed");
            return;
        }
        g_originalClientModeCreateMove =
            reinterpret_cast<ClientModeCreateMoveFn>(vt[kClientModeSlot]);
        vt[kClientModeSlot] =
            reinterpret_cast<void*>(&HookedClientModeCreateMove);
        DWORD ignored = 0;
        VirtualProtect(&vt[kClientModeSlot], sizeof(void*), oldProtect,
                       &ignored);

        g_clientModeVtable = vt;
        g_clientModeHooked = true;
        diaglog::Line("client-mode CreateMove hook installed (slot %u)",
                      kClientModeSlot);
    }

    // Per-frame retry entry point for HookedEndScene (see the comment there).
    void TryInstallClientModeHook()
    {
        if (!g_clientModeHooked)
            InstallClientModeHook();
    }

    void UninstallClientModeHook()
    {
        if (!g_clientModeHooked || g_clientModeVtable == nullptr)
            return;
        DWORD oldProtect = 0;
        if (VirtualProtect(&g_clientModeVtable[kClientModeSlot], sizeof(void*),
                           PAGE_READWRITE, &oldProtect))
        {
            if (g_clientModeVtable[kClientModeSlot] ==
                reinterpret_cast<void*>(&HookedClientModeCreateMove))
                g_clientModeVtable[kClientModeSlot] =
                    reinterpret_cast<void*>(g_originalClientModeCreateMove);
            DWORD ignored = 0;
            VirtualProtect(&g_clientModeVtable[kClientModeSlot], sizeof(void*),
                           oldProtect, &ignored);
        }
        g_clientModeVtable = nullptr;
        g_originalClientModeCreateMove = nullptr;
        g_clientModeHooked = false;
    }

    // Put the original vtable entries back. Each entry is only rewritten if it
    // still points at our thunk, so a third-party hook that landed on top of
    // ours is left alone.
    void UnpatchLiveTables()
    {
        for (int i = 0; i < g_liveCount; ++i)
        {
            auto* vt = static_cast<void**>(g_liveTables[i]);
            if (vt == nullptr)
                continue;
            if (vt[kEndSceneIndex] ==
                reinterpret_cast<void*>(&HookedEndScene))
                PatchVTableEntry(vt, kEndSceneIndex, g_liveOrigEndScene[i]);
            if (vt[kResetIndex] == reinterpret_cast<void*>(&HookedReset))
                PatchVTableEntry(vt, kResetIndex, g_liveOrigReset[i]);
            if (g_liveIsEx[i] &&
                vt[kResetExIndex] == reinterpret_cast<void*>(&HookedResetEx))
                PatchVTableEntry(vt, kResetExIndex, g_liveOrigResetEx[i]);
        }
        g_liveCount = 0;
    }

    void UnpatchCreateMove()
    {
        UninstallClientModeHook();

        if (!g_createMoveHooked)
            return;

        if (HMODULE client = GetModuleHandleA("client.dll"))
        {
            auto* target =
                reinterpret_cast<unsigned char*>(client) + kOffCreateMove;
            DWORD oldProtect = 0;
            if (VirtualProtect(target, kCreateMovePatchLen,
                               PAGE_EXECUTE_READWRITE, &oldProtect))
            {
                std::memcpy(target, kCreateMovePrologue, kCreateMovePatchLen);
                VirtualProtect(target, kCreateMovePatchLen, oldProtect,
                               &oldProtect);
                FlushInstructionCache(GetCurrentProcess(), target,
                                      kCreateMovePatchLen);
            }
        }

        // Both entry points are restored now, so no new tick can enter the
        // detours. Wait (bounded) for the tick currently in flight to leave
        // before the trampoline memory is released under it.
        for (int i = 0; i < 100 &&
             InterlockedCompareExchange(&g_insideCreateMove, 0, 0) != 0; ++i)
            Sleep(10);

        if (g_originalCreateMove != nullptr)
            VirtualFree(reinterpret_cast<void*>(g_originalCreateMove), 0,
                        MEM_RELEASE);
        g_originalCreateMove = nullptr;
        g_createMoveHooked = false;
    }

    DWORD WINAPI FreeSelfThread(void* /*unused*/)
    {
        // Grace period: the frame that requested the unload and any input tick
        // still inside the detours can finish before the image disappears.
        Sleep(600);

        HMODULE self = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&FreeSelfThread),
                               &self) && self != nullptr)
            FreeLibraryAndExitThread(self, 0);
        return 0;
    }

    void UninstallAndFree()
    {
        // The watchdog is the only long-lived worker; stop it and wait so it
        // cannot call back into a freed image.
        InterlockedExchange(&g_stopWatchdog, 1);
        if (g_mainThread != nullptr)
            WaitForSingleObject(static_cast<HANDLE>(g_mainThread), 7000);

        // Undo game-memory edits (skybox/fog tint, fov) before anything else.
        esp::RestoreWorldTint();
        esp::RestoreFov();

        // Release our GPU resources while the device is still valid, then tear
        // down ImGui (this also restores the game's window procedure).
        menu::ReleaseIcons();
        ShutdownImGui();

        // Restore every entry point that lives outside this module.
        UnpatchLiveTables();
        UnpatchCreateMove();
        tf2::SetScopeOverlaySuppressed(false);

        // Detach our game-event listener while we are NOT under the loader
        // lock: the engine's RemoveListener can take engine-internal locks,
        // and DllMain(PROCESS_DETACH) would hold the loader lock while doing
        // so (deadlock / crash risk). The detach-time call is kept as a
        // fallback and becomes a no-op once Shutdown() has run here.
        events::Shutdown();

        diaglog::Line("unload: all hooks restored");

        HANDLE thread = CreateThread(nullptr, 0, FreeSelfThread, nullptr, 0,
                                     nullptr);
        if (thread != nullptr)
            CloseHandle(thread);
    }
} // namespace

bool CreateMoveHookActive()
{
    return g_createMoveHooked;
}

void RequestUnload()
{
    InterlockedExchange(&g_unloadRequested, 1);
}

void SetMainThread(void* handle)
{
    g_mainThread = handle;
}

bool Install()
{
    // The aimbot's per-tick angle write needs this detour; the render hook
    // below is independent of it.
    if (!g_createMoveHooked)
        InstallCreateMoveHook();

    // The earlier interception point is what makes silent aim reach the
    // server; without it the late write only feeds our own overlay.
    if (!g_clientModeHooked)
        InstallClientModeHook();

    // Signature source 1: NULLREF dummy devices (no GPU access needed).
    if (!CacheImplSlots(D3DDEVTYPE_NULLREF, "nullref"))
    {
        diaglog::Line("Install: could not cache NULLREF impl slots");
        return false;
    }

    // The game device usually already exists at injection time.
    int live = 0;
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        live = PatchLiveDeviceVTables(false);
        if (live > 0)
            break;
        Sleep(500);
    }

    // Signature source 2 (fallback): real HAL dummy devices, in case the
    // runtime builds different wrapper tables for them, plus a heap scan
    // in case no module holds the device pointer.
    if (live == 0 && CacheImplSlots(D3DDEVTYPE_HAL, "hal"))
    {
        for (int attempt = 0; attempt < 100; ++attempt)
        {
            live = PatchLiveDeviceVTables(true);
            if (live > 0)
                break;
            Sleep(500);
        }
    }

    if (live == 0)
    {
        diaglog::Line("Install: no live device vtable found (sigs=%d)",
                      g_implSetCount);
        return false;
    }

    diaglog::Line("hooks live: %d device vtable(s) patched", live);
    return true;
}

void RunWatchdog()
{
    // Devices rebuilt after a Reset / ResetEx get fresh heap vtables on
    // modern Windows - keep re-patching them forever. Sleep in slices so an
    // unload request is noticed within ~100 ms instead of one full period.
    for (;;)
    {
        for (int i = 0; i < 50; ++i)
        {
            if (InterlockedCompareExchange(&g_stopWatchdog, 0, 0) != 0)
                return;
            Sleep(100);
        }
        if (InterlockedCompareExchange(&g_stopWatchdog, 0, 0) != 0)
            return;
        PatchLiveDeviceVTables(false);
    }
}

HookDiag GetDiag()
{
    HookDiag d;
    d.d3d9Module   = g_d3d9Module;
    d.implCached   = g_implSetCount;
    d.liveDevices  = g_liveCount;
    d.imguiReady   = g_imguiReady;
    d.initAttempts = g_initAttempts;
    d.initError    = g_initError;
    d.endSceneHits = g_endSceneHits;
    d.resetHits    = g_resetHits;
    d.resetExHits  = g_resetExHits;
    return d;
}

} // namespace hooks
