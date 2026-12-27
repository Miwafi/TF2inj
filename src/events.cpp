#include "events.h"

#include "tf2_sdk.h"
#include "offsets.h"
#include "diag_log.h"

#include <windows.h>
#include <cstdint>
#include <cstring>

// All offsets come from offsets.h (single consolidation point, dump
// 2026-12-27). dwPlayerResource there is marked UNVERIFIED - the new dump
// no longer lists the player-resource global; a wrong value fails SafeRead
// and degrades to the score fallback, so it cannot crash, but kills would
// lose their event attribution.
namespace events
{
namespace
{
    constexpr int            kMaxSlots          = 64;
    constexpr int            kQueueSize         = 8;

    template <typename T>
    bool SafeRead(std::uintptr_t address, T& out)
    {
        __try
        {
            out = *reinterpret_cast<const T*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    // --- Engine interfaces -------------------------------------------------
    // These declarations mirror the public Source SDK exactly. The engine
    // compiled its calls against the same header, so the vtable slot the
    // engine uses for FireGameEvent / GetInt matches ours. Only the methods we
    // actually call are exercised; the rest are here to keep the slot order.
    class IGameEvent
    {
    public:
        virtual ~IGameEvent() {}
        virtual const char* GetName() const = 0;
        virtual bool IsReliable() const = 0;
        virtual bool IsLocal() const = 0;
        virtual bool IsEmpty(const char* keyname = nullptr) = 0;
        virtual bool GetBool(const char* keyname, bool defaultValue = false) = 0;
        virtual int GetInt(const char* keyname, int defaultValue = 0) = 0;
        virtual float GetFloat(const char* keyname,
                               float defaultValue = 0.0f) = 0;
        virtual const char* GetString(const char* keyname,
                                      const char* defaultValue = "") = 0;
        virtual void SetBool(const char* keyname, bool value) = 0;
        virtual void SetInt(const char* keyname, int value) = 0;
        virtual void SetFloat(const char* keyname, float value) = 0;
        virtual void SetString(const char* keyname, const char* value) = 0;
    };

    class IGameEventListener2
    {
    public:
        virtual ~IGameEventListener2() {}
        virtual void FireGameEvent(IGameEvent* event) = 0;
        virtual int GetEventDebugID() { return 42; }
    };

    using AddListenerFn = bool(__fastcall*)(void*, IGameEventListener2*,
                                            const char*, bool);
    using RemoveListenerFn = void(__fastcall*)(void*, IGameEventListener2*);

    struct Diag g_diag;
    bool g_initTried = false;
    bool g_ready = false;
    bool g_mappingOk = false;   // userid -> entity mapping proven readable
    bool g_mappingLogged = false;
    void* g_manager = nullptr;
    HMODULE g_engine = nullptr;
    HMODULE g_client = nullptr;

    Kill g_queue[kQueueSize];
    int g_queueCount = 0;
    int g_hitQueue[kQueueSize];
    int g_hitCount = 0;

    // FireGameEvent runs on the engine's event thread while PollKill /
    // PollHit run on the render thread; both mutate the queues above, so
    // every access takes this lock (created lazily exactly once).
    INIT_ONCE g_queueLockOnce = INIT_ONCE_STATIC_INIT;
    CRITICAL_SECTION g_queueLock;

    BOOL CALLBACK InitQueueLock(PINIT_ONCE, PVOID, PVOID*)
    {
        InitializeCriticalSection(&g_queueLock);
        return TRUE;
    }

    void EnterQueueLock()
    {
        PVOID ignored = nullptr;
        InitOnceExecuteOnce(&g_queueLockOnce, InitQueueLock, nullptr, &ignored);
        EnterCriticalSection(&g_queueLock);
    }

    void* PlayerResource()
    {
        if (g_client == nullptr)
            return nullptr;
        void* resource = nullptr;
        if (!SafeRead<void*>(
                reinterpret_cast<std::uintptr_t>(g_client) + tf2::offsets::dwPlayerResource,
                resource))
            return nullptr;
        return resource;
    }

    int IndexForUserID(int userid)
    {
        if (userid <= 0)
            return -1;
        void* resource = PlayerResource();
        if (resource == nullptr)
            return -1;
        for (int i = 1; i <= kMaxSlots; ++i)
        {
            int value = 0;
            if (!SafeRead<int>(reinterpret_cast<std::uintptr_t>(resource) +
                                   tf2::offsets::dwUserIDArray + i * 4,
                               value))
                break;
            if (value == userid)
                return i;
        }
        return -1;
    }

    void PushKill(const Kill& kill)
    {
        EnterQueueLock();
        if (g_queueCount == kQueueSize)
        {
            for (int i = 1; i < kQueueSize; ++i)
                g_queue[i - 1] = g_queue[i];
            --g_queueCount;
        }
        g_queue[g_queueCount++] = kill;
        LeaveCriticalSection(&g_queueLock);
    }

    void PushHit(int victim)
    {
        if (victim <= 0)
            return;
        EnterQueueLock();
        if (g_hitCount == kQueueSize)
        {
            for (int i = 1; i < kQueueSize; ++i)
                g_hitQueue[i - 1] = g_hitQueue[i];
            --g_hitCount;
        }
        g_hitQueue[g_hitCount++] = victim;
        LeaveCriticalSection(&g_queueLock);
    }

    // Reads the local player's server-assigned userid from the player
    // resource. False until the local player exists and the layout is sane.
    bool LocalUserID(int& userid)
    {
        const int localIndex = tf2::GetLocalPlayer();
        if (localIndex <= 0)
            return false;
        void* resource = PlayerResource();
        if (resource == nullptr)
            return false;
        return SafeRead<int>(reinterpret_cast<std::uintptr_t>(resource) +
                                 tf2::offsets::dwUserIDArray + localIndex * 4,
                             userid) &&
               userid > 0;
    }

    bool AddressInModule(const void* address, HMODULE module)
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
               prot == PAGE_EXECUTE_READWRITE ||
               prot == PAGE_EXECUTE_WRITECOPY;
    }

    using CreateInterfaceFn = void* (*)(const char*, int*);
    void* QueryInterface(const char* moduleName, const char* version)
    {
        HMODULE module = GetModuleHandleA(moduleName);
        if (module == nullptr)
            module = LoadLibraryA(moduleName);
        if (module == nullptr)
            return nullptr;
        auto fn = reinterpret_cast<CreateInterfaceFn>(
            reinterpret_cast<void*>(GetProcAddress(module, "CreateInterface")));
        return fn != nullptr ? fn(version, nullptr) : nullptr;
    }

    class DeathListener final : public IGameEventListener2
    {
    public:
        void FireGameEvent(IGameEvent* event) override;
        int GetEventDebugID() override { return 0x4D494649; }
    };

    DeathListener g_listener;

    void DeathListener::FireGameEvent(IGameEvent* event)
    {
        __try
        {
            if (event == nullptr)
                return;
            const char* name = event->GetName();
            if (name == nullptr)
                return;
            const bool death = std::strcmp(name, "player_death") == 0;
            const bool hurt  = std::strcmp(name, "player_hurt") == 0;
            if (!death && !hurt)
                return;

            int localUid = 0;
            if (!LocalUserID(localUid))
                return;
            if (!g_mappingOk)
            {
                // The player-resource layout is confirmed readable. Until
                // this succeeds the caller keeps using the score fallback.
                g_mappingOk = true;
                g_diag.mapping = true;
                if (!g_mappingLogged)
                {
                    g_mappingLogged = true;
                    diaglog::Line(
                        "events: userid mapping verified (local uid %d)",
                        localUid);
                }
            }

            const int attackerUid = event->GetInt("attacker", 0);
            const int victimUid   = event->GetInt("userid", 0);
            if (attackerUid <= 0 || victimUid <= 0 || localUid != attackerUid)
                return;

            if (death)
            {
                ++g_diag.deaths;
                if (attackerUid == victimUid)
                    return; // suicide: never a credited kill
                Kill kill;
                kill.attacker = attackerUid;
                kill.victim   = IndexForUserID(victimUid);
                ++g_diag.kills;
                PushKill(kill);
            }
            else
            {
                const int victim = IndexForUserID(victimUid);
                // Self-damage (rocket jump, own grenade) is credited to us as
                // well; it is not a hit on an enemy.
                if (victim > 0 && victim != tf2::GetLocalPlayer())
                {
                    ++g_diag.hits;
                    PushHit(victim);
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (g_diag.faults++ == 0)
                diaglog::Line("events: fault while reading a game event");
        }
    }
} // namespace

    bool EnsureInit()
    {
        if (g_initTried)
            return g_ready;
        g_initTried = true;

        g_engine = GetModuleHandleA("engine.dll");
        g_client = GetModuleHandleA("client.dll");
        if (g_engine == nullptr || g_client == nullptr)
        {
            diaglog::Line("events: engine/client module missing");
            return false;
        }

        g_manager = QueryInterface("engine.dll", "GAMEEVENTSMANAGER002");
        if (g_manager == nullptr)
            g_manager = QueryInterface("engine.dll", "GAMEEVENTSMANAGER001");
        if (g_manager == nullptr)
        {
            diaglog::Line("events: IGameEventManager2 not found");
            return false;
        }

        const void* addAddress = reinterpret_cast<const void*>(
            reinterpret_cast<std::uintptr_t>(g_engine) + tf2::offsets::dwAddListener);
        if (!AddressInModule(addAddress, g_engine))
        {
            diaglog::Line("events: AddListener RVA outside engine.dll");
            return false;
        }

        bool installedDeath = false;
        bool installedHurt = false;
        __try
        {
            installedDeath = reinterpret_cast<AddListenerFn>(addAddress)(
                g_manager, &g_listener, "player_death", false);
            installedHurt = reinterpret_cast<AddListenerFn>(addAddress)(
                g_manager, &g_listener, "player_hurt", false);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            installedDeath = false;
            ++g_diag.faults;
        }

        // Kills are the primary path; the hit listener only feeds visuals, so
        // a failed second registration must not disable the kill fallback.
        g_ready = installedDeath;
        g_diag.ready = installedDeath;
        diaglog::Line("events: manager %p player_death %s, player_hurt %s",
                      g_manager, installedDeath ? "installed" : "failed",
                      installedHurt ? "installed" : "failed");
        return g_ready;
    }

    bool Ready()
    {
        // Only trust the event path once a real player-resource read has
        // confirmed the userid mapping; otherwise the caller's score fallback
        // stays in charge.
        return g_ready && g_mappingOk;
    }

    bool PollKill(Kill& out)
    {
        EnterQueueLock();
        if (g_queueCount == 0)
        {
            LeaveCriticalSection(&g_queueLock);
            return false;
        }
        out = g_queue[0];
        for (int i = 1; i < g_queueCount; ++i)
            g_queue[i - 1] = g_queue[i];
        --g_queueCount;
        LeaveCriticalSection(&g_queueLock);
        return true;
    }

    bool PollHit(int& victim)
    {
        EnterQueueLock();
        if (g_hitCount == 0)
        {
            LeaveCriticalSection(&g_queueLock);
            return false;
        }
        victim = g_hitQueue[0];
        for (int i = 1; i < g_hitCount; ++i)
            g_hitQueue[i - 1] = g_hitQueue[i];
        --g_hitCount;
        LeaveCriticalSection(&g_queueLock);
        return true;
    }

    void Shutdown()
    {
        if (g_manager == nullptr || g_engine == nullptr)
            return;
        const void* removeAddress = reinterpret_cast<const void*>(
            reinterpret_cast<std::uintptr_t>(g_engine) + tf2::offsets::dwRemoveListener);
        if (AddressInModule(removeAddress, g_engine))
        {
            __try
            {
                reinterpret_cast<RemoveListenerFn>(removeAddress)(
                    g_manager, &g_listener);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }
        g_manager = nullptr;
        g_ready = false;
        g_diag.ready = false;
    }
} // namespace events
