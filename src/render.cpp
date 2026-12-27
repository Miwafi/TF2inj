#include "render.h"

#include "hooks.h"
#include "menu.h"
#include "esp.h"
#include "aim.h"
#include "projectile.h"
#include "extras.h"
#include "diag_log.h"

#include <windows.h>

// ---------------------------------------------------------------------------
// Subscriber table. Registration happens once at Init (render thread); the
// entries are kept sorted by layer with a stable insertion sort so Run() can
// walk them linearly with no allocation.
//
// POD discipline: nothing here owns C++ objects, and the callbacks are plain
// function pointers, so the SEH frame in HookedEndScene stays valid (no
// unwinding through the bus).
// ---------------------------------------------------------------------------
namespace render
{
namespace
{
    constexpr int kMaxSubscribers = 16;

    struct Entry
    {
        DrawFn fn   = nullptr;
        int    layer = 0;
        int    stage = 0;   // hooks::RenderStage, 0 = keep current
        int    id    = 0;
        bool   used  = false;
    };

    Entry g_entries[kMaxSubscribers];
    int   g_nextId = 1;
    int   g_count  = 0;
    bool  g_initDone = false;

    INIT_ONCE g_lockOnce = INIT_ONCE_STATIC_INIT;
    CRITICAL_SECTION g_lock;

    BOOL CALLBACK InitLock(PINIT_ONCE, PVOID, PVOID*)
    {
        InitializeCriticalSection(&g_lock);
        return TRUE;
    }

    // --- Builtin pipeline callbacks ---------------------------------------
    void DrawPrepare()
    {
        // Config is read once; safe (and cheap) to call every frame.
        menu::LoadConfigOnce();
    }

    void DrawEsp()        { esp::Render(); }
    void DrawAim()        { aim::Render(); }
    void DrawProjectile() { projectile::Render(); }
    void DrawExtras()     { extras::Render(); }

    void DrawMenu()
    {
        // Always called so the window can fade out after INSERT or the close
        // button flips the flag; menu::Render returns early once the fade is
        // done. The flag lives in hooks (owned by the input path).
        menu::Render(hooks::MenuOpenPtr());
    }
} // namespace

    int Subscribe(int layer, DrawFn fn, int stage)
    {
        if (fn == nullptr)
            return -1;

        PVOID ignored = nullptr;
        InitOnceExecuteOnce(&g_lockOnce, InitLock, nullptr, &ignored);
        EnterCriticalSection(&g_lock);

        int result = -1;
        if (g_count < kMaxSubscribers)
        {
            // Insertion slot: first entry with a strictly greater layer, so
            // equal-layer subscribers keep registration order.
            int slot = 0;
            while (slot < g_count && g_entries[slot].layer <= layer)
                ++slot;

            Entry added;
            added.fn    = fn;
            added.layer = layer;
            added.stage = stage;
            added.id    = g_nextId++;
            added.used  = true;

            for (int i = g_count; i > slot; --i)
                g_entries[i] = g_entries[i - 1];
            g_entries[slot] = added;
            ++g_count;
            result = added.id;
        }

        LeaveCriticalSection(&g_lock);

        if (result < 0)
            diaglog::Line("render bus: subscriber table full (%d)",
                          kMaxSubscribers);
        return result;
    }

    bool Unsubscribe(int id)
    {
        if (id <= 0)
            return false;

        PVOID ignored = nullptr;
        InitOnceExecuteOnce(&g_lockOnce, InitLock, nullptr, &ignored);
        EnterCriticalSection(&g_lock);

        bool removed = false;
        for (int i = 0; i < g_count; ++i)
        {
            if (g_entries[i].used && g_entries[i].id == id)
            {
                for (int k = i; k < g_count - 1; ++k)
                    g_entries[k] = g_entries[k + 1];
                g_entries[g_count - 1] = Entry{};
                --g_count;
                removed = true;
                break;
            }
        }

        LeaveCriticalSection(&g_lock);
        return removed;
    }

    int Count()
    {
        PVOID ignored = nullptr;
        InitOnceExecuteOnce(&g_lockOnce, InitLock, nullptr, &ignored);
        EnterCriticalSection(&g_lock);
        const int count = g_count;
        LeaveCriticalSection(&g_lock);
        return count;
    }

    void Init()
    {
        if (g_initDone)
            return;
        g_initDone = true;

        Subscribe(kLayerPrepare, &DrawPrepare);
        Subscribe(kLayerWorld,   &DrawEsp,        hooks::kStageEsp);
        Subscribe(kLayerScreen,  &DrawAim,        hooks::kStageAim);
        Subscribe(kLayerScreen,  &DrawProjectile, hooks::kStageProjectile);
        Subscribe(kLayerOverlay, &DrawExtras,     hooks::kStageExtras);
        Subscribe(kLayerMenu,    &DrawMenu,       hooks::kStageMenu);

        diaglog::Line("render bus: %d builtin subscribers registered", Count());
    }

    void Run()
    {
        // Snapshot the table under the lock: Unsubscribe may in principle be
        // called from another thread, and drawing a callback that was just
        // removed would be a use-after-free of game state. The snapshot is a
        // fixed POD array, so the SEH frame in the caller stays valid.
        Entry snapshot[kMaxSubscribers];
        int snapshotCount = 0;
        {
            PVOID ignored = nullptr;
            InitOnceExecuteOnce(&g_lockOnce, InitLock, nullptr, &ignored);
            EnterCriticalSection(&g_lock);
            snapshotCount = g_count;
            for (int i = 0; i < g_count; ++i)
                snapshot[i] = g_entries[i];
            LeaveCriticalSection(&g_lock);
        }

        for (int i = 0; i < snapshotCount; ++i)
        {
            const Entry& e = snapshot[i];
            if (!e.used || e.fn == nullptr)
                continue;
            if (e.stage != 0)
                hooks::SetRenderStage(e.stage);
            e.fn();
        }
        hooks::SetRenderStage(hooks::kStageNone);
    }
} // namespace render
