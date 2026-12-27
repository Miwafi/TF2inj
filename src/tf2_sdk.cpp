#include "tf2_sdk.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstring>

#include "diag_log.h"

namespace tf2
{
namespace
{
    using CreateInterfaceFn = void* (*)(const char*, int*);

    CreateInterfaceFn GetCreateInterface(const char* moduleName)
    {
        HMODULE module = GetModuleHandleA(moduleName);
        if (module == nullptr)
            module = LoadLibraryA(moduleName);
        if (module == nullptr)
            return nullptr;
        return reinterpret_cast<CreateInterfaceFn>(
            reinterpret_cast<void*>(GetProcAddress(module, "CreateInterface")));
    }

    void* QueryInterface(const char* moduleName, const char* version)
    {
        CreateInterfaceFn fn = GetCreateInterface(moduleName);
        if (fn == nullptr)
            return nullptr;
        return fn(version, nullptr);
    }

    // x64 MSVC member-call helper: `this` travels in RCX, the rest follows
    // the normal calling convention. Vtable slot N lives at vtable[N].
    template <typename Ret, typename... Args>
    Ret CallVFunc(void* iface, unsigned index, Args... args)
    {
        void** vtable = *reinterpret_cast<void***>(iface);
        using Fn = Ret(__fastcall*)(void*, Args...);
        return reinterpret_cast<Fn>(vtable[index])(iface, args...);
    }

    // A vtable slot that does not live in the owning module cannot be the
    // function we think it is, so refuse to call it at all.
    bool FunctionInModule(const void* address, const char* moduleName)
    {
        if (address == nullptr)
            return false;
        const HMODULE module = GetModuleHandleA(moduleName);
        if (module == nullptr)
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

    // IVEngineClient014 vtable indices (Source 1 / TF2 x64, public knowledge).
    constexpr unsigned kVGetScreenSize  = 5;
    constexpr unsigned kVGetPlayerInfo  = 8;
    constexpr unsigned kVGetLocalPlayer = 12;
    constexpr unsigned kVIsInGame       = 26;

    // IClientEntityList vtable indices.
    constexpr unsigned kEGetClientEntity = 3;

    // engine.dll SetViewAngles from offsets.h (dump 2026-12-27). Only ever
    // used after the address is found in the live engine vtable.
    constexpr std::uintptr_t kOffSetViewAngles = offsets::dwSetViewAngles;

    void* g_engine  = nullptr;
    void* g_entList = nullptr;

    // Tagged one-shot fault logging per vtable slot: a shifted slot must
    // show up as "vfunc slot N (...) SEH fault" in the log instead of a
    // mystery fault deep inside engine.dll.
    void LogVFuncFault(unsigned slot, const char* what)
    {
        static unsigned long long s_logged = 0;
        if (slot < 64)
        {
            if (s_logged & (1ULL << slot))
                return;
            s_logged |= (1ULL << slot);
        }
        diaglog::Line("vfunc slot %u (%s): SEH fault - slot shifted on x64",
                      slot, what);
    }
} // namespace

const char* ClassName(int cls)
{
    static const char* kNames[] = {
        nullptr, "Scout", "Sniper", "Soldier", "Demoman", "Medic",
        "Heavy", "Pyro", "Spy", "Engineer",
    };
    if (cls < 1 || cls > 9)
        return nullptr;
    return kNames[cls];
}

int ClassBaseHealth(int cls)
{
    static const int kBaseHP[] = {
        0, 125, 125, 200, 175, 150, 300, 175, 125, 125,
    };
    if (cls < 1 || cls > 9)
        return 0;
    return kBaseHP[cls];
}

bool Init()
{
    if (g_engine != nullptr && g_entList != nullptr)
        return true;

    if (g_engine == nullptr)
        g_engine = QueryInterface("engine.dll", "VEngineClient014");
    if (g_entList == nullptr)
        g_entList = QueryInterface("client.dll", "VClientEntityList003");

    return g_engine != nullptr && g_entList != nullptr;
}

int GetLocalPlayer()
{
    if (g_engine == nullptr)
        return -1;
    int idx = -1;
    __try
    {
        idx = CallVFunc<int>(g_engine, kVGetLocalPlayer);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LogVFuncFault(kVGetLocalPlayer, "GetLocalPlayer");
        return -1;
    }
    return idx;
}

bool IsInGame()
{
    if (g_engine == nullptr)
        return false;
    bool inGame = false;
    __try
    {
        inGame = CallVFunc<bool>(g_engine, kVIsInGame);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LogVFuncFault(kVIsInGame, "IsInGame");
        return false;
    }
    return inGame;
}

void GetScreenSize(int& w, int& h)
{
    w = 0;
    h = 0;
    if (g_engine == nullptr)
        return;
    __try
    {
        CallVFunc<void>(g_engine, kVGetScreenSize, &w, &h);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LogVFuncFault(kVGetScreenSize, "GetScreenSize");
        w = 0;
        h = 0;
    }
}

bool SetViewAngles(const float angles[3])
{
    if (g_engine == nullptr)
        return false;

    // Resolve once. The dump offset is trusted only if it appears verbatim in
    // the live engine interface vtable: that proves the function really is
    // the engine's SetViewAngles and yields the correct slot and `this`, so a
    // shifted vtable or a stale offset degrades to the mouse path instead of
    // calling into some unrelated function.
    static int slot = -2; // -2 = not resolved yet, -1 = unavailable
    if (slot == -2)
    {
        slot = -1;
        HMODULE eng = GetModuleHandleA("engine.dll");
        if (eng != nullptr)
        {
            const auto want = reinterpret_cast<void*>(
                reinterpret_cast<std::uintptr_t>(eng) + kOffSetViewAngles);
            void** vtable = *reinterpret_cast<void***>(g_engine);
            __try
            {
                for (int i = 0; i < 256; ++i)
                {
                    if (vtable[i] == want)
                    {
                        slot = i;
                        break;
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                slot = -1;
            }
        }
        diaglog::Line("SetViewAngles %s (engine.dll+0x%llX, slot %d)",
                      slot >= 0 ? "resolved" : "unavailable",
                      static_cast<unsigned long long>(kOffSetViewAngles),
                      slot);
    }
    if (slot < 0)
        return false;

    float copy[3] = { angles[0], angles[1], angles[2] };
    __try
    {
        CallVFunc<void>(g_engine, static_cast<unsigned>(slot), copy);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    return true;
}

namespace
{
    // hud.hpp CHudScope::paint, via offsets.h. FunctionInModule validates
    // the target before the byte write.
    constexpr std::uintptr_t kClientScopePaint = offsets::dwHudScopePaint;

    std::uint8_t g_scopePaintOriginal = 0;
    bool         g_scopePaintPatched  = false;

    bool WriteCodeByte(void* address, std::uint8_t value)
    {
        DWORD oldProtect = 0;
        if (!VirtualProtect(address, 1, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;
        *reinterpret_cast<std::uint8_t*>(address) = value;
        DWORD ignored = 0;
        VirtualProtect(address, 1, oldProtect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), address, 1);
        return true;
    }
}

bool SetScopeOverlaySuppressed(bool suppressed)
{
    HMODULE client = GetModuleHandleA("client.dll");
    if (client == nullptr)
        return false;

    auto* target = reinterpret_cast<std::uint8_t*>(
        reinterpret_cast<std::uintptr_t>(client) + kClientScopePaint);

    if (!suppressed)
    {
        if (!g_scopePaintPatched)
            return true;
        if (!WriteCodeByte(target, g_scopePaintOriginal))
            return false;
        g_scopePaintPatched = false;
        diaglog::Line("scope overlay restored");
        return true;
    }

    if (g_scopePaintPatched)
        return true;

    if (!FunctionInModule(target, "client.dll"))
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            diaglog::Line("scope overlay: client.dll+0x%llX is not executable",
                          static_cast<unsigned long long>(kClientScopePaint));
        }
        return false;
    }

    g_scopePaintOriginal = *target;
    if (g_scopePaintOriginal == 0xC3)
    {
        g_scopePaintPatched = true; // already a bare ret
        return true;
    }
    if (!WriteCodeByte(target, 0xC3)) // void Paint() -> immediate return
        return false;

    g_scopePaintPatched = true;
    diaglog::Line("scope overlay suppressed (client.dll+0x%llX, was 0x%02X)",
                  static_cast<unsigned long long>(kClientScopePaint),
                  g_scopePaintOriginal);
    return true;
}

namespace
{
    // Rounds 6..10 proved the classic vtable path is a dead end on TF2 x64:
    // slot 40 returns a NULL reference, unknown slots must never be called
    // (one blind probe killed the game), and static decoding of every
    // reference-getter stub in slots 27..160 found nothing - the real
    // WorldToScreenMatrix hides behind non-trivial interface forwarders.
    //
    // Final approach: build the view-projection matrix OURSELVES from
    // local-player netvars. Only already-verified vfuncs are called
    // (GetLocalPlayer 12, GetScreenSize 5, entity list slot 3); everything
    // else is plain memory reads that cannot crash the engine:
    //   eye    = m_vecOrigin + m_vecViewOffset
    //   angles = m_angEyeAngles (pitch, yaw; Source: positive pitch = down)
    //   fov    = m_iFOV while zoomed, else m_iDefaultFOV (fov_desired),
    //            else 90 if both look invalid
    // Source fov_desired is a horizontal 4:3 fov with hor+ widescreen:
    //   tanV = tan(fov/2) * 3/4, tanH = tanV * aspect.
    struct LocalEyeData
    {
        bool  valid   = false;
        float eye[3]  = {};
        float pitch   = 0.0f;
        float yaw     = 0.0f;
        float punch[3] = {};
        int   fov     = 90;
        bool  zoomed  = false;
        int   team    = 0;
        int   cls     = 0;
        int   health  = 0;
        // Camera-angle diagnostics: the networked copy versus the angles this
        // tick's CUserCmd ended up with.
        bool  liveUsed = false;
        float netPitch = 0.0f;
        float netYaw   = 0.0f;
    };

    // SEH-wrapped raw reads: the entity pointer can dangle across map
    // transitions, but a fault here just yields "no matrix this frame".
    LocalEyeData ReadLocalEyeData(int localIndex)
    {
        LocalEyeData d;
        __try
        {
            void* ent = GetClientEntity(localIndex);
            if (ent == nullptr)
                return d;
            const auto base = reinterpret_cast<std::uintptr_t>(ent);

            const float* origin =
                reinterpret_cast<const float*>(base + netvars::m_vecOrigin);
            const float* viewOff =
                reinterpret_cast<const float*>(base + netvars::m_vecViewOffset);
            const float* angles =
                reinterpret_cast<const float*>(base + netvars::m_angEyeAngles);
            const float* punch =
                reinterpret_cast<const float*>(base + netvars::m_vecPunchAngle);

            for (int i = 0; i < 3; ++i)
            {
                d.eye[i]   = origin[i] + viewOff[i];
                d.punch[i] = punch[i];
            }
            d.pitch  = angles[0];
            d.yaw    = angles[1];
            d.netPitch = angles[0];
            d.netYaw   = angles[1];

            // While dead / spectating the rendered camera follows
            // m_hObserverTarget, not the local corpse. Projecting from the
            // corpse made every ESP box stick to the view the player died
            // with - no updates, old positions - which is exactly the round
            // end behaviour. Use the followed entity's eye instead; freezecam
            // additionally looks back at the corpse, so its angles are
            // derived geometrically rather than read from the command.
            bool freezecam = false;
            {
                const std::uint8_t life = *reinterpret_cast<const std::uint8_t*>(
                    base + netvars::m_lifeState);
                const int hp = *reinterpret_cast<const int*>(
                    base + netvars::m_iHealth);
                const int obsMode = *reinterpret_cast<const int*>(
                    base + netvars::m_iObserverMode);
                const int obsTarget = *reinterpret_cast<const int*>(
                    base + netvars::m_hObserverTarget);
                if ((life != 0 || hp <= 0) && obsMode >= 1 && obsMode <= 5)
                {
                    // TF2 entity handles encode the slot in the low 11 bits
                    // (0x7FF mask), matching the other handle decoders here.
                    const int targetIndex = obsTarget & 0x7FF;
                    void* target = (targetIndex > 0 && targetIndex != localIndex)
                                       ? GetClientEntity(targetIndex)
                                       : nullptr;
                    if (target != nullptr)
                    {
                        const auto tb =
                            reinterpret_cast<std::uintptr_t>(target);
                        const float* tOrigin = reinterpret_cast<const float*>(
                            tb + netvars::m_vecOrigin);
                        const float* tOff = reinterpret_cast<const float*>(
                            tb + netvars::m_vecViewOffset);
                        float targetEye[3] = {};
                        for (int i = 0; i < 3; ++i)
                            targetEye[i] = tOrigin[i] + tOff[i];

                        if (obsMode == 2) // freezecam: killer looking at corpse
                        {
                            const float dx = d.eye[0] - targetEye[0];
                            const float dy = d.eye[1] - targetEye[1];
                            const float dz = d.eye[2] - targetEye[2];
                            const float flat = std::sqrt(dx * dx + dy * dy);
                            d.yaw = std::atan2(dy, dx) * 57.2957795f;
                            d.pitch = -std::atan2(dz, flat) * 57.2957795f;
                            freezecam = true;
                        }
                        for (int i = 0; i < 3; ++i)
                            d.eye[i] = targetEye[i];
                    }
                }
            }

            float livePitch = 0.0f, liveYaw = 0.0f;
            if (!freezecam && GetLiveViewAngles(livePitch, liveYaw))
            {
                // Prefer this tick's commanded view angles (captured by the
                // CreateMove detour) over the networked copy. m_angEyeAngles
                // trails the live camera by a round trip, so a matrix built
                // from it makes boxes, skeletons and aim points lag and jitter
                // whenever the view turns - and the aimbot turns it constantly.
                float dy = std::fabs(liveYaw - d.yaw);
                if (dy > 180.0f)
                    dy = 360.0f - dy;
                if (std::fabs(livePitch - d.pitch) < 90.0f && dy < 90.0f)
                {
                    d.pitch    = livePitch;
                    d.yaw      = liveYaw;
                    d.liveUsed = true;
                }
            }
            // m_iFOV holds the zoomed fov and is 0 otherwise, so it doubles
            // as the zoom flag; the unzoomed value is fov_desired
            // (m_iDefaultFOV), which the player may have set below 90.
            const int rawFov =
                *reinterpret_cast<const int*>(base + netvars::m_iFOV);
            const bool zoomed = rawFov >= 10 && rawFov <= 150;
            int fov = rawFov;
            if (!zoomed)
                fov = *reinterpret_cast<const int*>(
                    base + netvars::m_iDefaultFOV);
            d.fov    = fov;
            d.zoomed = zoomed;
            d.team   = *reinterpret_cast<const int*>(base + netvars::m_iTeamNum);
            d.cls    = *reinterpret_cast<const int*>(base + netvars::m_iClass);
            d.health =
                *reinterpret_cast<const int*>(base + netvars::m_iHealth);
            d.valid = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            d.valid = false;
        }

        // Throttled evidence trail: how often the live command angles could be
        // used for the camera and how far they sit from the networked copy. If
        // the overlay still jitters while this reports "live 0 / netvar N", the
        // missing piece is the CreateMove hook, not the projection.
        {
            static int s_live = 0, s_netvar = 0;
            static unsigned long long s_lastMs = 0;
            if (d.valid)
            {
                if (d.liveUsed) ++s_live;
                else            ++s_netvar;
            }
            const unsigned long long nowMs = GetTickCount64();
            if (s_lastMs == 0 || nowMs - s_lastMs >= 5000)
            {
                if (s_lastMs != 0)
                {
                    diaglog::Line(
                        "camera angles /5s: live %d, netvar %d "
                        "(net %.1f/%.1f, used %.1f/%.1f)",
                        s_live, s_netvar, d.netPitch, d.netYaw, d.pitch, d.yaw);
                }
                s_lastMs = nowMs;
                s_live = s_netvar = 0;
            }
        }
        return d;
    }

    // NOTE: no camera-angle filtering. A one-euro low-pass used to sit here
    // to hide the packet-rate stepping of m_angEyeAngles, but any filter in
    // the camera path delays the projection matrix relative to the frame the
    // engine actually rendered - boxes and aim points then trail the player
    // model. The angles are consumed exactly as the netvars deliver them.

    // Builds the esp-compatible row-major matrix:
    //   w  = row3 . p  (depth; w > 0 means "in front of the camera")
    //   xd = row0 . p  (xd/w = horizontal ndc), row0 = right / tanH
    //   yd = row1 . p  (yd/w = vertical ndc),   row1 = up    / tanV
    // which matches esp::ProjectPoint's sx = W/2*(1+x/w), sy = H/2*(1-y/w).
    bool BuildManualMatrix(VMatrix& out, LocalEyeData* dbg)
    {
        const int localIndex = GetLocalPlayer();
        if (localIndex <= 0)
            return false;
        const LocalEyeData d = ReadLocalEyeData(localIndex);
        if (dbg != nullptr)
            *dbg = d;
        if (!d.valid)
            return false;

        // Sanity gates: pre-spawn or garbage eye data must never become a
        // bogus matrix. (This grants the "no camera until the player has
        // spawned" behaviour for free.)
        // Render camera = eye angles + view punch: recoil/shake kicks the
        // camera away from the netvar eye angles while shooting or taking
        // a hit. Skip the matrix while punch data is garbage.
        float renderAngles[2] = { d.pitch + d.punch[0], d.yaw + d.punch[1] };
        if (!std::isfinite(renderAngles[0]) || !std::isfinite(renderAngles[1]) ||
            std::fabs(renderAngles[0]) > 89.9f ||
            std::fabs(renderAngles[1]) > 3600.0f)
            return false;
        // Networked angles are consumed unfiltered so the matrix describes
        // the same camera the engine rendered this frame (no trailing).
        const float pitch = renderAngles[0];
        const float yaw   = renderAngles[1];
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(d.eye[i]) || std::fabs(d.eye[i]) > 32768.0f)
                return false;

        const float fovDeg =
            (d.fov >= 10 && d.fov <= 150) ? static_cast<float>(d.fov) : 90.0f;
        int sw = 0, sh = 0;
        GetScreenSize(sw, sh);
        const float aspect = (sw > 0 && sh > 0)
            ? static_cast<float>(sw) / static_cast<float>(sh)
            : 16.0f / 9.0f;

        const float rad  = fovDeg * 3.14159265f / 180.0f;
        const float tanV = std::tan(rad * 0.5f) * 0.75f; // 4:3 horizontal fov
        const float tanH = tanV * aspect;

        const float rp = pitch * 3.14159265f / 180.0f;
        const float ry = yaw   * 3.14159265f / 180.0f;
        const float cp = std::cos(rp);
        const float sp = std::sin(rp);
        const float cy = std::cos(ry);
        const float sy = std::sin(ry);

        // AngleVectors basis with roll = 0.
        const float fwd[3]   = { cp * cy, cp * sy, -sp };
        const float right[3] = { sy, -cy, 0.0f };
        const float up[3]    = { sp * cy, sp * sy, cp };

        const float dotR = right[0] * d.eye[0] + right[1] * d.eye[1] +
                           right[2] * d.eye[2];
        const float dotU = up[0] * d.eye[0] + up[1] * d.eye[1] +
                           up[2] * d.eye[2];
        const float dotF = fwd[0] * d.eye[0] + fwd[1] * d.eye[1] +
                           fwd[2] * d.eye[2];

        VMatrix vm{};
        for (int i = 0; i < 3; ++i)
        {
            vm.m[0][i] = right[i] / tanH;
            vm.m[1][i] = up[i] / tanV;
            vm.m[2][i] = fwd[i];
            vm.m[3][i] = fwd[i];
        }
        vm.m[0][3] = -dotR / tanH;
        vm.m[1][3] = -dotU / tanV;
        vm.m[2][3] = -dotF;
        vm.m[3][3] = -dotF;
        out = vm;
        return true;
    }

    // One-shot success line + throttled failure lines. The success line also
    // proves entity slot 3 and the netvar offsets read sane data.
    void LogMatrixState(bool ok, const LocalEyeData& d)
    {
        static bool               s_okLogged = false;
        static unsigned long long s_lastMs   = 0;
        const unsigned long long  now        = GetTickCount64();
        if (s_lastMs != 0 && now - s_lastMs < 5000)
            return;
        s_lastMs = now;
        if (ok && !s_okLogged)
        {
            s_okLogged = true;
            diaglog::Line("manual view matrix live: pitch %.1f yaw %.1f "
                          "fov %d eye %.0f %.0f %.0f team %d class %d hp %d",
                          d.pitch, d.yaw, d.fov, d.eye[0], d.eye[1], d.eye[2],
                          d.team, d.cls, d.health);
        }
        else if (!ok)
        {
            diaglog::Line("manual view matrix: no usable local eye data yet");
        }
    }
} // namespace

bool WorldToScreenMatrix(VMatrix& out)
{
    if (g_engine == nullptr)
        return false;
    LocalEyeData dbg;
    const bool ok = BuildManualMatrix(out, &dbg);
    LogMatrixState(ok, dbg);
    return ok;
}

void* GetClientEntity(int index)
{
    if (g_entList == nullptr || index < 0)
        return nullptr;
    void* ent = nullptr;
    __try
    {
        ent = CallVFunc<void*>(g_entList, kEGetClientEntity, index);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LogVFuncFault(kEGetClientEntity, "GetClientEntity");
        return nullptr;
    }
    return ent;
}

// ---------------------------------------------------------------------------
// Studio hitbox centres.
//
// Real hitboxes need three pieces, none of which the engine exposes through
// netvars:
//   1. the model's studio header  -> C_BaseAnimating caches a CStudioHdr*
//      inside the entity; it is located by scanning the entity for a pointer
//      whose target carries the 'IDST' magic (see StudioHeaderForEntity).
//      IVModelInfoClient must NOT be called: on TF2 x64 its slot 0 corrupts
//      the engine heap (STATUS_HEAP_CORRUPTION, uncatchable).
//   2. the hitbox set inside it   -> static .mdl data, parsed once per model;
//   3. the world-space bone array -> C_BaseAnimating caches the pose the
//      renderer used; client.dll!dwBoneMatrix (offsets.h dwBoneMatrix)
//      publishes it.
// Everything is read-only and SEH-guarded: a shifted slot or a stale pointer
// makes the helper return false and the caller keeps its box approximation.
// ---------------------------------------------------------------------------
namespace
{
    constexpr std::uintptr_t kOffBoneMatrix = offsets::dwBoneMatrix; // client.dll, unverified - see offsets.h
    constexpr std::int32_t   kStudioId      = 0x54534449; // 'IDST'
    constexpr int            kMaxBones      = 128;   // MAXSTUDIOBONES
    constexpr int            kHitGroups     = 3;     // head, chest, stomach

    struct BoneMatrix
    {
        float m[3][4];
    };
    static_assert(sizeof(BoneMatrix) == 48, "matrix3x4_t is 12 floats");

    // Layout is identical to the 32-bit studiohdr_t: no pointers inside.
    struct StudioHdr
    {
        std::int32_t id;
        std::int32_t version;
        std::int32_t checksum;
        char         name[64];
        std::int32_t length;
        float        eyeposition[3];
        float        illumposition[3];
        float        hull_min[3];
        float        hull_max[3];
        float        view_bbmin[3];
        float        view_bbmax[3];
        std::int32_t flags;
        std::int32_t numbones;
        std::int32_t boneindex;
        std::int32_t numbonecontrollers;
        std::int32_t bonecontrollerindex;
        std::int32_t numhitboxsets;
        std::int32_t hitboxsetindex;
    };
    static_assert(offsetof(StudioHdr, numbones) == 0x9C, "studiohdr_t layout");
    static_assert(offsetof(StudioHdr, hitboxsetindex) == 0xB0, "studiohdr_t layout");

    struct StudioHitboxSet
    {
        std::int32_t sznameindex;
        std::int32_t numhitboxes;
        std::int32_t hitboxindex; // relative to the start of this set
    };

    struct StudioBbox
    {
        std::int32_t bone;
        std::int32_t group; // HITGROUP_HEAD=1, CHEST=2, STOMACH=3, ...
        float        mins[3];
        float        maxs[3];
        std::int32_t nameindex;
        std::int32_t unused[8]; // shipped TF2 models use 0x44-byte records
    };
    static_assert(sizeof(StudioBbox) == 0x44, "mstudiobbox_t layout");

    bool SafeReadI32(const void* address, std::int32_t* out)
    {
        __try
        {
            *out = *static_cast<const std::int32_t*>(address);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool SafeReadPtr(const void* address, std::uintptr_t* out)
    {
        __try
        {
            *out = *static_cast<const std::uintptr_t*>(address);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool SafeReadFloats(const void* address, float* out, int count)
    {
        __try
        {
            const float* src = static_cast<const float*>(address);
            for (int i = 0; i < count; ++i)
                out[i] = src[i];
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    // A player's bone 0 is the root of the skeleton: finite, unit-ish axes
    // and a sane translation. Zeros or an unrelated buffer fail this.
    bool LooksLikeBones(const BoneMatrix* bones)
    {
        if (bones == nullptr)
            return false;
        const auto addr = reinterpret_cast<std::uintptr_t>(bones);
        if (addr < 0x10000 || (addr & 3) != 0)
            return false;

        float m[12];
        if (!SafeReadFloats(bones, m, 12))
            return false;
        for (int i = 0; i < 12; ++i)
        {
            if (!std::isfinite(m[i]) || std::fabs(m[i]) > 32768.0f)
                return false;
        }
        const float lenX = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
        const float lenY = std::sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
        return lenX > 0.5f && lenX < 2.0f && lenY > 0.5f && lenY < 2.0f;
    }

    // dwBoneMatrix is a pointer in current builds, a CBoneAccessor (whose
    // first member is the same pointer) in some, and occasionally the inline
    // array. Try all three, in that order, and reject anything that does not
    // look like a skeleton.
    const BoneMatrix* ResolveBoneArray(std::uintptr_t entityBase)
    {
        std::uintptr_t field = 0;
        const bool readField =
            SafeReadPtr(reinterpret_cast<const void*>(entityBase + kOffBoneMatrix),
                        &field);

        if (readField && LooksLikeBones(reinterpret_cast<const BoneMatrix*>(field)))
            return reinterpret_cast<const BoneMatrix*>(field);

        std::uintptr_t inner = 0;
        if (readField && field >= 0x10000 && (field & 7) == 0 &&
            SafeReadPtr(reinterpret_cast<const void*>(field), &inner) &&
            LooksLikeBones(reinterpret_cast<const BoneMatrix*>(inner)))
            return reinterpret_cast<const BoneMatrix*>(inner);

        const auto* inlineBones =
            reinterpret_cast<const BoneMatrix*>(entityBase + kOffBoneMatrix);
        if (LooksLikeBones(inlineBones))
            return inlineBones;
        return nullptr;
    }

    // Resolves a CStudioHdr* (or a raw studiohdr_t*) to the raw header. Both
    // dereferences are SEH-guarded and the result must carry the 'IDST' magic
    // plus a sane bone / hitbox set count, so an unrelated pointer value is
    // simply rejected.
    const StudioHdr* TryStudioPointer(std::uintptr_t candidate)
    {
        if (candidate < 0x10000u || (candidate & 3u) != 0)
            return nullptr;

        const StudioHdr* found = nullptr;
        std::int32_t id = 0;
        if (SafeReadI32(reinterpret_cast<const void*>(candidate), &id) &&
            id == kStudioId)
        {
            found = reinterpret_cast<const StudioHdr*>(candidate);
        }
        else
        {
            std::uintptr_t inner = 0;
            if (!SafeReadPtr(reinterpret_cast<const void*>(candidate), &inner) ||
                inner < 0x10000u || (inner & 3u) != 0 ||
                !SafeReadI32(reinterpret_cast<const void*>(inner), &id) ||
                id != kStudioId)
                return nullptr;
            found = reinterpret_cast<const StudioHdr*>(inner);
        }

        if (found->numbones <= 0 || found->numbones > kMaxBones ||
            found->numhitboxsets <= 0)
            return nullptr;
        return found;
    }

    // Calling IVModelInfoClient::GetModel from here is unsafe on TF2 x64: the
    // engine.dll export does not line up with the Source 1 slot layout, and
    // invoking slot 0 corrupted the engine heap (c0000374). C_BaseAnimating
    // caches the model's CStudioHdr* itself, so locate that member once by
    // scanning the entity for a pointer that resolves to an 'IDST' header and
    // reuse the offset afterwards. No engine call is involved either way.
    constexpr std::uintptr_t kStudioScanLimit = 0x4000;

    std::uintptr_t g_studioOffset     = 0; // 0 = not located yet
    ULONGLONG      g_studioRescanTick = 0; // throttles repeated failed scans

    const StudioHdr* StudioHeaderForEntity(std::uintptr_t entityBase)
    {
        if (g_studioOffset != 0)
        {
            std::uintptr_t candidate = 0;
            if (SafeReadPtr(reinterpret_cast<const void*>(
                                entityBase + g_studioOffset), &candidate))
            {
                if (const StudioHdr* hdr = TryStudioPointer(candidate))
                    return hdr;
            }
            // Offset known but stale (map change / different entity class):
            // fall through to a throttled rescan.
        }

        const ULONGLONG now = GetTickCount64();
        if (g_studioRescanTick != 0 && now - g_studioRescanTick < 2000)
            return nullptr;
        g_studioRescanTick = now;

        for (std::uintptr_t off = 0; off < kStudioScanLimit;
             off += sizeof(void*))
        {
            std::uintptr_t candidate = 0;
            if (!SafeReadPtr(reinterpret_cast<const void*>(entityBase + off),
                             &candidate))
                continue;

            const StudioHdr* hdr = TryStudioPointer(candidate);
            if (hdr == nullptr)
                continue;

            g_studioOffset = off;
            diaglog::Line("studio header at entity+0x%llX (%d bones, %d sets)",
                          static_cast<unsigned long long>(off),
                          hdr->numbones, hdr->numhitboxsets);
            return hdr;
        }

        static bool s_logged = false;
        if (!s_logged)
        {
            s_logged = true;
            diaglog::Line("studio header not found in entity (scan 0x%llX)",
                          static_cast<unsigned long long>(kStudioScanLimit));
        }
        return nullptr;
    }

    struct HitboxCache
    {
        const StudioHdr* hdr = nullptr;
        int   set = 0;
        int   numbones = 0; // model bone count when built (cache identity)
        int   bone[kHitGroups] = { -1, -1, -1 };
        float center[kHitGroups][3] = {};
    };

    constexpr int kHitboxCacheSize = 16;
    HitboxCache g_hitboxCache[kHitboxCacheSize];
    int         g_hitboxCacheCount = 0;

    // Walks the static hitbox set once per (model, set) and keeps the three
    // centres in bone space plus the bone index each one is attached to.
    bool BuildHitboxCache(const StudioHdr* hdr, int hitboxSet, HitboxCache* out)
    {
        if (hdr == nullptr || out == nullptr)
            return false;

        int setIndex = hitboxSet;
        if (setIndex < 0 || setIndex >= hdr->numhitboxsets)
            setIndex = 0;

        const char* setBase = reinterpret_cast<const char*>(hdr) +
                              hdr->hitboxsetindex +
                              setIndex * static_cast<int>(sizeof(StudioHitboxSet));

        std::int32_t count = 0;
        std::int32_t offset = 0;
        if (!SafeReadI32(setBase + 4, &count) || !SafeReadI32(setBase + 8, &offset))
            return false;
        if (count <= 0 || count > 64)
            return false;

        out->hdr = hdr;
        out->set = setIndex;
        out->numbones = hdr->numbones;
        for (std::int32_t i = 0; i < count; ++i)
        {
            const auto* hb = reinterpret_cast<const StudioBbox*>(
                setBase + offset + i * static_cast<int>(sizeof(StudioBbox)));

            std::int32_t bone = -1, group = 0;
            float mins[3] = {};
            float maxs[3] = {};
            if (!SafeReadI32(&hb->bone, &bone) ||
                !SafeReadI32(&hb->group, &group) ||
                !SafeReadFloats(hb->mins, mins, 3) ||
                !SafeReadFloats(hb->maxs, maxs, 3))
                return false;

            int slot = -1;
            switch (group)
            {
                case 1: slot = 0; break; // HITGROUP_HEAD
                case 2: slot = 1; break; // HITGROUP_CHEST
                case 3: slot = 2; break; // HITGROUP_STOMACH
                default: break;
            }
            if (slot < 0 || out->bone[slot] >= 0)
                continue; // uninteresting group, or a better box already found
            if (bone < 0 || bone >= hdr->numbones || bone >= kMaxBones)
                continue;

            out->bone[slot] = bone;
            for (int k = 0; k < 3; ++k)
                out->center[slot][k] = (mins[k] + maxs[k]) * 0.5f;
        }
        return out->bone[0] >= 0;
    }

    // One-shot diagnostics for a hitbox set that did not parse, so a wrong
    // header offset or an unexpected record size shows up in the log instead
    // of silently falling back to the collision box.
    void LogHitboxFailure(const StudioHdr* hdr, int setIndex)
    {
        static const StudioHdr* s_hdr = nullptr;
        static int              s_set = -1;
        if (s_hdr == hdr && s_set == setIndex)
            return;
        s_hdr = hdr;
        s_set = setIndex;

        const char* setBase = reinterpret_cast<const char*>(hdr) +
                              hdr->hitboxsetindex +
                              setIndex * static_cast<int>(sizeof(StudioHitboxSet));
        std::int32_t count = 0, offset = 0;
        SafeReadI32(setBase + 4, &count);
        SafeReadI32(setBase + 8, &offset);
        diaglog::Line("hitbox parse failed (set %d/%d, data +0x%X, count %d, off 0x%X)",
                      setIndex, hdr->numhitboxsets, hdr->hitboxsetindex,
                      count, offset);

        const int dump = (count > 0 && count < 32) ? count : 0;
        for (int i = 0; i < dump; ++i)
        {
            const auto* hb = reinterpret_cast<const StudioBbox*>(
                setBase + offset + i * static_cast<int>(sizeof(StudioBbox)));
            std::int32_t bone = -1, group = -1;
            float mins[3] = {};
            float maxs[3] = {};
            SafeReadI32(&hb->bone, &bone);
            SafeReadI32(&hb->group, &group);
            SafeReadFloats(hb->mins, mins, 3);
            SafeReadFloats(hb->maxs, maxs, 3);
            diaglog::Line("  hb %d bone %d group %d mins %.1f %.1f %.1f maxs %.1f %.1f %.1f",
                          i, bone, group, mins[0], mins[1], mins[2],
                          maxs[0], maxs[1], maxs[2]);
        }
    }

    const HitboxCache* CachedHitboxes(const StudioHdr* hdr, int hitboxSet)
    {
        int setIndex = hitboxSet;
        if (setIndex < 0 || setIndex >= hdr->numhitboxsets)
            setIndex = 0;

        for (int i = 0; i < g_hitboxCacheCount; ++i)
        {
            // Keying on the raw hdr pointer alone can hit a stale entry after
            // the allocator reuses a freed model's address on a new map; the
            // bone count recorded at build time must still match.
            if (g_hitboxCache[i].hdr == hdr &&
                g_hitboxCache[i].set == setIndex &&
                g_hitboxCache[i].numbones == hdr->numbones)
                return &g_hitboxCache[i];
        }
        if (g_hitboxCacheCount >= kHitboxCacheSize)
            g_hitboxCacheCount = 0; // restart: entries from an old map are stale

        HitboxCache* entry = &g_hitboxCache[g_hitboxCacheCount];
        if (!BuildHitboxCache(hdr, setIndex, entry))
        {
            LogHitboxFailure(hdr, setIndex);
            return nullptr;
        }
        ++g_hitboxCacheCount;
        diaglog::Line("hitboxes cached (bones %d, set %d): head %d chest %d stomach %d",
                      hdr->numbones, setIndex,
                      entry->bone[0], entry->bone[1], entry->bone[2]);
        return entry;
    }

    // -----------------------------------------------------------------------
    // Full hitbox set: every group, kept in bone space. The renderer turns
    // each record into 8 world-space corners with that bone's cached matrix,
    // so this cache is shared by all players using the same model.
    // -----------------------------------------------------------------------
    constexpr int kMaxHitboxes = 64;

    struct FullHitboxCache
    {
        const StudioHdr* hdr = nullptr;
        int   set = 0;
        int   numbones = 0; // model bone count when built (cache identity)
        int   count = 0;
        int   bone[kMaxHitboxes] = {};
        int   group[kMaxHitboxes] = {};
        float mins[kMaxHitboxes][3] = {};
        float maxs[kMaxHitboxes][3] = {};
    };

    constexpr int kFullHitboxCacheSize = 8;
    FullHitboxCache g_fullHitboxCache[kFullHitboxCacheSize];
    int              g_fullHitboxCacheCount = 0;

    bool BuildFullHitboxCache(const StudioHdr* hdr, int hitboxSet,
                              FullHitboxCache* out)
    {
        if (hdr == nullptr || out == nullptr)
            return false;

        int setIndex = hitboxSet;
        if (setIndex < 0 || setIndex >= hdr->numhitboxsets)
            setIndex = 0;

        const char* setBase = reinterpret_cast<const char*>(hdr) +
                              hdr->hitboxsetindex +
                              setIndex * static_cast<int>(sizeof(StudioHitboxSet));

        std::int32_t count = 0;
        std::int32_t offset = 0;
        if (!SafeReadI32(setBase + 4, &count) || !SafeReadI32(setBase + 8, &offset))
            return false;
        if (count <= 0 || count > kMaxHitboxes)
            return false;

        out->hdr = hdr;
        out->set = setIndex;
        out->numbones = hdr->numbones;
        out->count = 0;

        for (std::int32_t i = 0; i < count; ++i)
        {
            const auto* hb = reinterpret_cast<const StudioBbox*>(
                setBase + offset + i * static_cast<int>(sizeof(StudioBbox)));

            std::int32_t bone = -1, group = 0;
            float mins[3] = {};
            float maxs[3] = {};
            if (!SafeReadI32(&hb->bone, &bone) ||
                !SafeReadI32(&hb->group, &group) ||
                !SafeReadFloats(hb->mins, mins, 3) ||
                !SafeReadFloats(hb->maxs, maxs, 3))
                return false;

            if (bone < 0 || bone >= hdr->numbones || bone >= kMaxBones)
                continue;

            const int slot = out->count++;
            out->bone[slot]  = bone;
            out->group[slot] = group;
            for (int k = 0; k < 3; ++k)
            {
                out->mins[slot][k] = mins[k];
                out->maxs[slot][k] = maxs[k];
            }
        }
        return out->count > 0;
    }

    const FullHitboxCache* CachedFullHitboxes(const StudioHdr* hdr, int hitboxSet)
    {
        if (hdr == nullptr)
            return nullptr;

        int setIndex = hitboxSet;
        if (setIndex < 0 || setIndex >= hdr->numhitboxsets)
            setIndex = 0;

        for (int i = 0; i < g_fullHitboxCacheCount; ++i)
        {
            if (g_fullHitboxCache[i].hdr == hdr &&
                g_fullHitboxCache[i].set == setIndex &&
                g_fullHitboxCache[i].numbones == hdr->numbones)
                return &g_fullHitboxCache[i];
        }
        if (g_fullHitboxCacheCount >= kFullHitboxCacheSize)
            g_fullHitboxCacheCount = 0; // drop stale models after a map change

        FullHitboxCache* entry = &g_fullHitboxCache[g_fullHitboxCacheCount];
        if (!BuildFullHitboxCache(hdr, setIndex, entry))
            return nullptr;
        ++g_fullHitboxCacheCount;
        diaglog::Line("full hitbox set cached (bones %d, set %d): %d boxes",
                      hdr->numbones, setIndex, entry->count);
        return entry;
    }
} // namespace

bool GetHitboxPoints(void* entity, HitboxPoints* out)
{
    if (entity == nullptr || out == nullptr)
        return false;
    *out = HitboxPoints{};

    const auto base = reinterpret_cast<std::uintptr_t>(entity);

    const StudioHdr* hdr = StudioHeaderForEntity(base);
    if (hdr == nullptr)
        return false;

    const BoneMatrix* bones = ResolveBoneArray(base);
    if (bones == nullptr)
    {
        static bool s_logged = false;
        if (!s_logged)
        {
            s_logged = true;
            diaglog::Line("bone array not found at entity+0x%llX",
                          static_cast<unsigned long long>(kOffBoneMatrix));
        }
        return false;
    }

    std::int32_t hitboxSet = 0;
    SafeReadI32(reinterpret_cast<const void*>(base + netvars::m_nHitboxSet),
                &hitboxSet);

    const HitboxCache* boxes = CachedHitboxes(hdr, hitboxSet);
    if (boxes == nullptr)
        return false;

    float world[kHitGroups][3] = {};
    for (int g = 0; g < kHitGroups; ++g)
    {
        const int bone = boxes->bone[g];
        if (bone < 0 || bone >= kMaxBones)
            continue;

        float m[12];
        if (!SafeReadFloats(reinterpret_cast<const void*>(&bones[bone]), m, 12))
            return false;

        const float* c = boxes->center[g];
        world[g][0] = m[0] * c[0] + m[1] * c[1] + m[2]  * c[2] + m[3];
        world[g][1] = m[4] * c[0] + m[5] * c[1] + m[6]  * c[2] + m[7];
        world[g][2] = m[8] * c[0] + m[9] * c[1] + m[10] * c[2] + m[11];
        if (!std::isfinite(world[g][0]) || !std::isfinite(world[g][1]) ||
            !std::isfinite(world[g][2]))
            return false;
    }

    // Head is what aiming needs; the rest degrade gracefully so a model with
    // an unusual hitbox set still yields a usable point.
    if (boxes->bone[0] < 0)
        return false;
    if (boxes->bone[1] < 0)
    {
        const int fallback = boxes->bone[2] >= 0 ? 2 : 0;
        for (int k = 0; k < 3; ++k)
            world[1][k] = world[fallback][k];
    }
    if (boxes->bone[2] < 0)
    {
        for (int k = 0; k < 3; ++k)
            world[2][k] = world[1][k];
    }

    for (int k = 0; k < 3; ++k)
    {
        out->head[k]   = world[0][k];
        out->chest[k]  = world[1][k];
        out->pelvis[k] = world[2][k];
    }
    out->valid = true;
    return true;
}

bool GetHitboxBoxes(void* entity, HitboxBox* out, int maxBoxes, int* outCount)
{
    if (outCount != nullptr)
        *outCount = 0;
    if (entity == nullptr || out == nullptr || maxBoxes <= 0)
        return false;

    const auto base = reinterpret_cast<std::uintptr_t>(entity);

    const StudioHdr* hdr = StudioHeaderForEntity(base);
    if (hdr == nullptr)
        return false;

    const BoneMatrix* bones = ResolveBoneArray(base);
    if (bones == nullptr)
        return false;

    std::int32_t hitboxSet = 0;
    SafeReadI32(reinterpret_cast<const void*>(base + netvars::m_nHitboxSet),
                &hitboxSet);

    const FullHitboxCache* boxes = CachedFullHitboxes(hdr, hitboxSet);
    if (boxes == nullptr)
        return false;

    int written = 0;
    for (int i = 0; i < boxes->count && written < maxBoxes; ++i)
    {
        const int bone = boxes->bone[i];
        if (bone < 0 || bone >= kMaxBones)
            continue;

        float m[12];
        if (!SafeReadFloats(reinterpret_cast<const void*>(&bones[bone]), m, 12))
            continue;

        HitboxBox& box = out[written];
        box.group = boxes->group[i];

        bool ok = true;
        for (int c = 0; c < 8 && ok; ++c)
        {
            const float p[3] = {
                (c & 1) ? boxes->maxs[i][0] : boxes->mins[i][0],
                (c & 2) ? boxes->maxs[i][1] : boxes->mins[i][1],
                (c & 4) ? boxes->maxs[i][2] : boxes->mins[i][2],
            };
            for (int k = 0; k < 3; ++k)
            {
                const float v = m[k * 4 + 0] * p[0] +
                                m[k * 4 + 1] * p[1] +
                                m[k * 4 + 2] * p[2] +
                                m[k * 4 + 3];
                if (!std::isfinite(v) || std::fabs(v) > 32768.0f)
                    ok = false;
                box.corners[c][k] = v;
            }
        }
        if (!ok)
            continue; // corrupt bone matrix: skip this box, keep the others
        ++written;
    }

    if (outCount != nullptr)
        *outCount = written;
    return written > 0;
}

// ---------------------------------------------------------------------------
// Skeleton: the .mdl bone table stores every bone's parent index and the
// cached bone matrices give its world translation for this frame, so drawing
// parent -> child lines needs no name lookup and no engine calls. The
// mstudiobone_t size has varied between branches: derive the stride from the
// two adjacent table offsets in the studio header and validate it by checking
// that every parent index lands inside the bone range.
// ---------------------------------------------------------------------------
namespace
{
    bool ValidateBoneStride(const StudioHdr* hdr, int stride)
    {
        if (hdr == nullptr || stride < 0x40 || stride > 0x200)
            return false;
        const char* bone = reinterpret_cast<const char*>(hdr) + hdr->boneindex;
        for (int i = 0; i < hdr->numbones; ++i, bone += stride)
        {
            std::int32_t parent = 0;
            if (!SafeReadI32(bone + 4, &parent))
                return false;
            if (parent < -1 || parent >= hdr->numbones)
                return false;
            if (i > 0 && parent < 0)
                return false; // only the first bone is a root
        }
        return true;
    }

    int BoneStrideForHeader(const StudioHdr* hdr)
    {
        struct Entry
        {
            const StudioHdr* hdr;
            int stride;
        };
        static Entry s_cache[16];
        static int   s_count = 0;
        for (int i = 0; i < s_count; ++i)
        {
            if (s_cache[i].hdr == hdr)
                return s_cache[i].stride;
        }

        int stride = 0;
        if (hdr->numbonecontrollers > 0 &&
            hdr->bonecontrollerindex > hdr->boneindex)
        {
            const int span = hdr->bonecontrollerindex - hdr->boneindex;
            if (span % hdr->numbones == 0)
                stride = span / hdr->numbones;
        }
        if (!ValidateBoneStride(hdr, stride))
            stride = ValidateBoneStride(hdr, 0xD8) ? 0xD8 : 0;

        if (s_count >= 16)
            s_count = 0; // drop entries from an old map
        s_cache[s_count].hdr = hdr;
        s_cache[s_count].stride = stride;
        ++s_count;
        diaglog::Line("bone stride 0x%X (%d bones)", stride, hdr->numbones);
        return stride;
    }
} // namespace

bool GetSkeleton(void* entity, Skeleton* out)
{
    if (entity == nullptr || out == nullptr)
        return false;
    *out = Skeleton{};

    const auto base = reinterpret_cast<std::uintptr_t>(entity);

    const StudioHdr* hdr = StudioHeaderForEntity(base);
    if (hdr == nullptr)
        return false;

    const int stride = BoneStrideForHeader(hdr);
    if (stride <= 0)
        return false;

    const BoneMatrix* bones = ResolveBoneArray(base);
    if (bones == nullptr)
        return false;

    const int count = hdr->numbones < kBoneLimit ? hdr->numbones : kBoneLimit;
    const char* bone = reinterpret_cast<const char*>(hdr) + hdr->boneindex;
    for (int i = 0; i < count; ++i, bone += stride)
    {
        std::int32_t parent = -1;
        if (!SafeReadI32(bone + 4, &parent))
            return false;

        float m[12];
        if (!SafeReadFloats(reinterpret_cast<const void*>(&bones[i]), m, 12))
            return false;

        out->parent[i] = parent;
        out->pos[i][0] = m[3];
        out->pos[i][1] = m[7];
        out->pos[i][2] = m[11];
    }
    out->count = count;
    return true;
}


bool WorldToScreen(const Vector3& world, float& sx, float& sy)
{
    VMatrix vm;
    if (!WorldToScreenMatrix(vm))
        return false;

    const float w = vm.m[3][0] * world.x + vm.m[3][1] * world.y +
                    vm.m[3][2] * world.z + vm.m[3][3];
    if (w < 0.001f)
        return false;

    const float x = vm.m[0][0] * world.x + vm.m[0][1] * world.y +
                    vm.m[0][2] * world.z + vm.m[0][3];
    const float y = vm.m[1][0] * world.x + vm.m[1][1] * world.y +
                    vm.m[1][2] * world.z + vm.m[1][3];

    int sw = 0, sh = 0;
    GetScreenSize(sw, sh);
    if (sw <= 0 || sh <= 0)
        return false;

    sx = (sw * 0.5f) * (1.0f + x / w);
    sy = (sh * 0.5f) * (1.0f - y / w);
    return true;
}

LocalEyeState GetLocalEyeState()
{
    LocalEyeState s;
    const int idx = GetLocalPlayer();
    if (idx <= 0)
        return s;
    const LocalEyeData d = ReadLocalEyeData(idx);
    if (!d.valid)
        return s;
    for (int i = 0; i < 3; ++i)
        s.eye[i] = d.eye[i];
    s.pitch  = d.pitch;
    s.yaw    = d.yaw;
    s.fov    = d.fov;
    s.zoomed = d.zoomed;
    s.team   = d.team;
    s.valid = true;
    return s;
}

namespace
{
    // CInput / CUserCmd layout, via offsets.h (runtime-validated: sequence
    // ownership + angle sanity gates reject a shifted layout before any
    // write). kCommandBackup is a game rule (MAX 90 buffered commands), not
    // a dump offset.
    constexpr std::ptrdiff_t kInputCommandArray = offsets::cusercmd::CommandArray;
    constexpr int            kCommandBackup     = 90;
    constexpr std::ptrdiff_t kCommandStride     = offsets::cusercmd::CommandStride;
    constexpr std::ptrdiff_t kCommandNumber     = offsets::cusercmd::CommandNumber;
    constexpr std::ptrdiff_t kCommandTickCount  = offsets::cusercmd::CommandTickCount;
    constexpr std::ptrdiff_t kCommandViewAngles = offsets::cusercmd::CommandViewAngles;
} // namespace

namespace
{
    // Valid only for the duration of one client-mode CreateMove call.
    unsigned char* g_directCmd = nullptr;
} // namespace

void SetDirectUserCmd(void* cmd)
{
    g_directCmd = static_cast<unsigned char*>(cmd);
}

void ClearDirectUserCmd()
{
    g_directCmd = nullptr;
}

int GetUserCmdNumber(void* cmd)
{
    if (cmd == nullptr)
        return -1;    const unsigned char* bytes = static_cast<const unsigned char*>(cmd);
    std::int32_t number = -1;
    if (!SafeReadI32(bytes + kCommandNumber, &number))
        return -1;
    // A plausible sequence keeps a bogus pointer from being treated as a
    // command: the engine's numbers are small and monotonically increasing.
    if (number < 0 || number > 0x7FFFFF)
        return -1;

    // The call site guarantees a CUserCmd*, but require the view angles next
    // to it to look like a QAngle too, so a shifted vtable slot degrades to
    // "no aim this tick" instead of writing into unrelated memory.
    float angles[3] = {};
    if (!SafeReadFloats(bytes + kCommandViewAngles, angles, 3))
        return -1;
    if (!std::isfinite(angles[0]) || !std::isfinite(angles[1]) ||
        std::fabs(angles[0]) > 90.0f || std::fabs(angles[1]) > 720.0f)
        return -1;
    return number;
}

bool ReadUserCmdAngles(void* cmd, float angles[3])
{
    if (cmd == nullptr || angles == nullptr)
        return false;
    const auto* bytes = static_cast<const unsigned char*>(cmd);
    float out[3] = {};
    if (!SafeReadFloats(bytes + kCommandViewAngles, out, 3))
        return false;
    if (!std::isfinite(out[0]) || !std::isfinite(out[1]) ||
        std::fabs(out[0]) > 90.0f || std::fabs(out[1]) > 720.0f)
        return false;
    angles[0] = out[0];
    angles[1] = out[1];
    angles[2] = out[2];
    return true;
}

bool WriteUserCmdAngles(void* input, int sequence, const float angles[3])
{
    if (angles == nullptr)
        return false;

    unsigned char* cmd = g_directCmd;
    if (cmd == nullptr)
    {
        if (input == nullptr)
            return false;

        std::uintptr_t array = 0;
        if (!SafeReadPtr(reinterpret_cast<const void*>(
                             reinterpret_cast<std::uintptr_t>(input) +
                             kInputCommandArray),
                         &array) ||
            array < 0x10000u)
            return false;

        int slot = sequence % kCommandBackup;
        if (slot < 0)
            slot += kCommandBackup;

        cmd = reinterpret_cast<unsigned char*>(
            array + static_cast<std::uintptr_t>(slot) * kCommandStride);
    }

    // Guard: only touch the slot if it really belongs to this sequence.
    std::int32_t number = 0;
    if (!SafeReadI32(cmd + kCommandNumber, &number) || number != sequence)
    {
        static bool s_logged = false;
        if (!s_logged)
        {
            s_logged = true;
            diaglog::Line("usercmd layout mismatch (seq %d, slot number %d)",
                          sequence, number);
        }
        return false;
    }

    float* dst = reinterpret_cast<float*>(cmd + kCommandViewAngles);
    __try
    {
        dst[0] = angles[0];
        dst[1] = angles[1];
        dst[2] = 0.0f;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    return true;
}

namespace
{
    float              g_livePitch = 0.0f;
    float              g_liveYaw   = 0.0f;
    unsigned long long g_liveTick  = 0; // GetTickCount64 of the capture

    // Walks to one CUserCmd slot, validating the command number so a changed
    // layout can never be read as an angle.
    bool ReadCmdAngles(void* input, int sequence, float angles[3])
    {
        if (angles == nullptr)
            return false;

        const unsigned char* cmd = g_directCmd;
        if (cmd == nullptr)
        {
            if (input == nullptr)
                return false;
            std::uintptr_t array = 0;
            if (!SafeReadPtr(reinterpret_cast<const void*>(
                                 reinterpret_cast<std::uintptr_t>(input) +
                                 kInputCommandArray),
                             &array) ||
                array < 0x10000u)
                return false;

            int slot = sequence % kCommandBackup;
            if (slot < 0)
                slot += kCommandBackup;
            cmd = reinterpret_cast<const unsigned char*>(
                array + static_cast<std::uintptr_t>(slot) * kCommandStride);
        }

        std::int32_t number = 0;
        if (!SafeReadI32(cmd + kCommandNumber, &number) || number != sequence)
            return false;
        return SafeReadFloats(cmd + kCommandViewAngles, angles, 3);
    }
} // namespace

void CacheUserCmdView(void* input, int sequence)
{
    float angles[3] = {};
    if (!ReadCmdAngles(input, sequence, angles))
        return;
    if (!std::isfinite(angles[0]) || !std::isfinite(angles[1]) ||
        std::fabs(angles[0]) > 89.9f || std::fabs(angles[1]) > 720.0f)
        return;
    g_livePitch = angles[0];
    g_liveYaw   = angles[1];
    g_liveTick  = GetTickCount64();
}

bool GetLiveViewAngles(float& pitch, float& yaw)
{
    if (g_liveTick == 0 || GetTickCount64() - g_liveTick > 250)
        return false;
    pitch = g_livePitch;
    yaw   = g_liveYaw;
    return true;
}

void CacheViewAngles(const float angles[3])
{
    if (angles == nullptr)
        return;
    if (!std::isfinite(angles[0]) || !std::isfinite(angles[1]))
        return;
    g_livePitch = angles[0];
    g_liveYaw   = angles[1];
    g_liveTick  = GetTickCount64();
}

// ---------------------------------------------------------------------------
// Visibility trace (IEngineTrace)
//
// The structs below mirror the Source 1 SDK layouts the engine itself uses:
// Ray_t is four Vectors + a matrix pointer + two bools, and the result is a
// CGameTrace (CBaseTrace plus hit entity/hitbox fields). The result buffer is
// deliberately oversized - the engine writes the full CGameTrace, so handing
// it a bare CBaseTrace would smash the caller's stack.
// ---------------------------------------------------------------------------
namespace
{
    // Ray_t / VectorAligned are 16-byte strided and 16-byte aligned on x64.
    // Packing the four vectors as float[3] shifted every later field by four
    // bytes, so the engine read m_pWorldAxisTransform / m_Extents as garbage
    // and faulted inside TraceRay.
    struct Ray_t
    {
        alignas(16) float start[4];       // xyz + pad
        alignas(16) float delta[4];       // xyz + pad
        alignas(16) float startOffset[4]; // xyz + pad
        alignas(16) float extents[4];     // xyz + pad
        const void*      worldAxisTransform;
        bool             isRay;
        bool             isSwept;
    };

    // CBaseTrace: fraction is read at 24 (plain Vector) or 32 (aligned).

    struct TraceFilter
    {
        void**      vtable;
        const void* skipA;
        const void* skipB;
    };

    bool __fastcall FilterShouldHitEntity(TraceFilter* self,
                                         const void* entity, int)
    {
        return entity != self->skipA && entity != self->skipB;
    }

    int __fastcall FilterGetTraceType(TraceFilter*)
    {
        return 0; // TRACE_EVERYTHING
    }

    void* g_filterVtable[2] = {
        reinterpret_cast<void*>(&FilterShouldHitEntity),
        reinterpret_cast<void*>(&FilterGetTraceType),
    };

    void* g_engineTrace  = nullptr;
    bool  g_engineTraceTried = false;

    void* ResolveEngineTrace()
    {
        static const char* kNames[] = {
            "EngineTraceClient004",
            "EngineTraceClient003",
            "EngineTraceServer003",
        };
        for (const char* name : kNames)
        {
            void* iface = QueryInterface("engine.dll", name);
            if (iface != nullptr)
                return iface;
        }
        return nullptr;
    }
} // namespace

namespace
{
    // MASK_BLOCKLOS (SOLID | WINDOW | GRATE | MOVEABLE) for visibility and
    // MASK_PLAYERSOLID (plus MONSTER/PLAYER bits) for projectile paths.
    constexpr unsigned kMaskBlockLos     = 0x400Bu;
    constexpr unsigned kMaskPlayersSolid = 0x600400Bu;

    // Distance from `p` to the segment s -> s+d. Returns FLT_MAX when the
    // projection is outside the segment or the point is more than 2 units off
    // it, so only a genuine endpoint can pass.
    float SegmentDistance(const float p[3], const float s[4],
                          const float d[4], float& tOut)
    {
        const double dd = double(d[0]) * d[0] + double(d[1]) * d[1] +
                          double(d[2]) * d[2];
        if (dd < 1e-6)
            return FLT_MAX;
        double t = (double(p[0] - s[0]) * d[0] +
                    double(p[1] - s[1]) * d[1] +
                    double(p[2] - s[2]) * d[2]) / dd;
        if (t < -0.05 || t > 1.05)
            return FLT_MAX;
        t = std::clamp(t, 0.0, 1.0);
        const double ex = double(s[0]) + double(d[0]) * t - p[0];
        const double ey = double(s[1]) + double(d[1]) * t - p[1];
        const double ez = double(s[2]) + double(d[2]) * t - p[2];
        const double dist = std::sqrt(ex * ex + ey * ey + ez * ez);
        if (dist > 2.0)
            return FLT_MAX;
        tOut = float(t);
        return float(dist);
    }

    // Shared trace. `extents` selects a swept hull; null means a ray. Returns
    // the fraction the engine reported, clamped to [0,1], and 1.0 whenever the
    // interface or result layout is not trustworthy (fail open).
    float TraceWithMask(const float start[3], const float end[3],
                        const float mins[3], const float maxs[3],
                        unsigned mask, const void* skipA, const void* skipB)
    {
        if (!g_engineTraceTried)
        {
            g_engineTraceTried = true;
            g_engineTrace = ResolveEngineTrace();
            diaglog::Line("IEngineTrace: %s",
                          g_engineTrace != nullptr ? "resolved" : "unavailable");
        }
        // Fail open: a missing interface must not blank out every player.
        if (g_engineTrace == nullptr || start == nullptr || end == nullptr)
            return 1.0f;

        Ray_t ray = {};
        const bool hull = mins != nullptr && maxs != nullptr;
        for (int i = 0; i < 3; ++i)
        {
            ray.start[i]       = start[i];
            ray.delta[i]       = end[i] - start[i];
            ray.startOffset[i] = 0.0f;
            if (hull)
            {
                // A swept box travels as its centre point with half extents.
                ray.start[i] += (maxs[i] + mins[i]) * 0.5f;
                ray.extents[i] = (maxs[i] - mins[i]) * 0.5f;
            }
            else
            {
                ray.extents[i] = 0.0f;
            }
        }
        ray.worldAxisTransform = nullptr;
        ray.isRay   = !hull;
        ray.isSwept = true;

        TraceFilter filter = { g_filterVtable, skipA, skipB };

        // CGameTrace is ~0xB8-0xC0 bytes in this build; only the geometry is
        // read. 512 leaves headroom in case a future build grows the struct,
        // so an oversized trace can never smash this stack frame. The buffer
        // is prefilled with 0xFF so that a slot which writes nothing is
        // distinguishable from a real trace (its fields would be
        // NaN / off-segment).
        alignas(16) unsigned char result[512];

        // Decode a written CGameTrace. The x64 build stores endpos at 12
        // (plain Vector) or 16 (16-byte aligned variant). The hit point must
        // lie ON the traced segment, so the candidate whose point is closest
        // to the segment wins and its projection is the fraction directly.
        // Returns false when neither candidate is on the segment, i.e. the
        // call did not write a trace at all.
        auto decode = [&ray](const unsigned char* buf, float& fraction) -> bool
        {
            float pPlain[3] = {};
            float pAligned[3] = {};
            std::memcpy(pPlain, buf + 12, sizeof(pPlain));
            std::memcpy(pAligned, buf + 16, sizeof(pAligned));

            float tPlain = 0.0f, tAligned = 0.0f;
            const float dPlain = SegmentDistance(pPlain, ray.start, ray.delta,
                                                 tPlain);
            const float dAligned = SegmentDistance(pAligned, ray.start,
                                                   ray.delta, tAligned);
            if (dPlain >= FLT_MAX && dAligned >= FLT_MAX)
                return false;
            fraction = std::clamp(dPlain <= dAligned ? tPlain : tAligned,
                                  0.0f, 1.0f);
            return true;
        };

        // 1 = trace written, 0 = slot wrote nothing usable, -1 = faulted.
        auto attempt = [&](int slot, float& fraction) -> int
        {
            std::memset(result, 0xFF, sizeof(result));
            __try
            {
                CallVFunc<void>(g_engineTrace, static_cast<unsigned>(slot),
                                &ray, mask, &filter,
                                reinterpret_cast<void*>(result));
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return -1;
            }
            return decode(result, fraction) ? 1 : 0;
        };

        static int s_slot = -1; // -1 resolving, -2 unusable, >=0 resolved

        if (s_slot == -2)
            return 1.0f;

        if (s_slot >= 0)
        {
            float fraction = 1.0f;
            const int r = attempt(s_slot, fraction);
            if (r == 1)
                return fraction;
            if (r == -1)
            {
                const int failed = s_slot;
                s_slot = -2;
                diaglog::Line("IEngineTrace: TraceRay slot %d faulted, "
                              "visibility disabled", failed);
            }
            return 1.0f;
        }

        // Resolve the vtable slot once. Source 2013 / CS:GO lineage declares
        // GetPointContents x3, ClipRayToEntity and ClipRayToCollideable before
        // TraceRay (slot 5); the Orange Box ordering puts it at 4. Slot 0 is
        // GetPointContents: calling it with a Ray_t makes it write through the
        // contents mask and fault, which is exactly how this check silently
        // disabled itself before. Each candidate runs under SEH and is only
        // accepted when it actually writes a CGameTrace.
        static const int kCandidates[] = { 5, 4, 6, 3 };
        for (int slot : kCandidates)
        {
            float fraction = 1.0f;
            if (attempt(slot, fraction) != 1)
                continue;
            s_slot = slot;
            diaglog::Line("IEngineTrace: TraceRay resolved at slot %d", slot);
            return fraction;
        }
        s_slot = -2;
        diaglog::Line("IEngineTrace: no usable TraceRay slot, visibility "
                      "disabled");
        return 1.0f;
    }
} // namespace

bool TraceVisible(const float start[3], const float end[3],
                  const void* skipA, const void* skipB)
{
    return TraceWithMask(start, end, nullptr, nullptr, kMaskBlockLos,
                         skipA, skipB) >= 0.999f;
}

float TraceFraction(const float start[3], const float end[3],
                    const float mins[3], const float maxs[3],
                    const void* skipA, const void* skipB)
{
    return TraceWithMask(start, end, mins, maxs, kMaskPlayersSolid,
                         skipA, skipB);
}

// ---------------------------------------------------------------------------
// Player names. The client entity carries no name netvar; the engine keeps
// them in its player_info_t list, reachable through IVEngineClient vfunc 8.
//
// The x64 build widened player_info_t: version and xuid are 64-bit, so every
// following field sits four bytes further than in the 32-bit layout and the
// whole struct is 0x158 bytes. The old probe passed a 32-bit-sized object, the
// engine wrote past it, and that memory corruption is what showed up as
// stutter/crashes. This wrapper owns the correct layout and only trusts the
// result after validating it, so a shifted slot degrades to "no name".
// ---------------------------------------------------------------------------
namespace
{
    // player_info_t is not identical across Source 1 builds. The classic
    // SDK 2013 layout starts with name[32] at offset 0; the newer CS:GO-lineage
    // layout puts 64-bit version/xuid first and name[128] at 0x10. Reading
    // only one of them returns a name for exactly the players whose name is
    // long enough to overlap that field (short names read as empty, i.e.
    // "P#slot") - the "only some names show up" symptom. Read the whole
    // struct and keep whichever offset yields a valid printable name.
    struct PlayerInfoRaw
    {
        unsigned char bytes[512];
    };

    // Copy a name out of one candidate field. A control byte means this is
    // not a name field at all (version/xuid are full of them), so abort
    // instead of concatenating binary garbage. TF2 colour codes (0x07 plus
    // six hex digits) are dropped rather than rejecting the whole name.
    size_t ExtractName(const unsigned char* p, size_t maxLen, char* out,
                       size_t outSize)
    {
        size_t n = 0;
        for (size_t i = 0; i < maxLen; ++i)
        {
            const unsigned char c = p[i];
            if (c == 0)
                break;
            if (c == 0x07)
            {
                size_t skip = 1;
                while (skip <= 6 && i + skip < maxLen &&
                       std::isxdigit(static_cast<unsigned char>(p[i + skip])))
                    ++skip;
                i += skip - 1;
                continue;
            }
            if (c < 0x20 || c == 0x7F)
                return 0;
            if (n + 1 < outSize)
                out[n++] = static_cast<char>(c);
        }
        out[n] = '\0';
        return n;
    }
}

bool GetPlayerIdentity(int index, char* name, size_t nameSize,
                       unsigned long long* xuid)
{
    if (g_engine == nullptr || index <= 0 || index > 64)
        return false;
    if ((name == nullptr || nameSize == 0) && xuid == nullptr)
        return false;

    PlayerInfoRaw raw = {};
    __try
    {
        CallVFunc<void>(g_engine, kVGetPlayerInfo, index, &raw);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LogVFuncFault(kVGetPlayerInfo, "GetPlayerInfo");
        return false;
    }

    char classic[40] = {};
    char modern[136] = {};
    const size_t classicLen =
        ExtractName(raw.bytes + 0x00, 32, classic, sizeof(classic));
    const size_t modernLen =
        ExtractName(raw.bytes + 0x10, 128, modern, sizeof(modern));

    // Whichever field produced the longer printable run is the real name:
    // under the classic layout the 0x10 read is the name's tail, and under
    // the newer layout the 0x00 read is version/xuid.
    const char* chosen = nullptr;
    if (modernLen > 0 && modernLen >= classicLen)
        chosen = modern;
    else if (classicLen > 0)
        chosen = classic;

    if (xuid != nullptr)
    {
        unsigned long long x = 0;
        std::memcpy(&x, raw.bytes + 0x08, sizeof(x));
        // Real SteamID64 values start at 76561197960265728; anything lower is
        // name bytes (classic layout) or a bot placeholder.
        if (x < 76561197960265728ull)
            x = 0;
        *xuid = x;
    }

    if (name != nullptr && nameSize != 0)
    {
        if (chosen == nullptr)
            return false;
        strncpy_s(name, nameSize, chosen, _TRUNCATE);
    }
    return true;
}

bool GetPlayerName(int index, char* out, size_t outSize)
{
    return GetPlayerIdentity(index, out, outSize, nullptr);
}

// ---------------------------------------------------------------------------
// Entity helpers used by features that run from CreateMove instead of the
// render loop (auto backstab). All reads go through the SEH-guarded helpers,
// so a dangling entity degrades to a default value instead of crashing.
// ---------------------------------------------------------------------------
int GetEntityClass(void* entity)
{
    if (entity == nullptr)
        return 0;
    std::int32_t cls = 0;
    if (!SafeReadI32(reinterpret_cast<const void*>(
                         reinterpret_cast<std::uintptr_t>(entity) +
                         netvars::m_iClass),
                     &cls))
        return 0;
    return cls;
}

bool GetEntityEyeAngles(void* entity, float& pitch, float& yaw)
{
    if (entity == nullptr)
        return false;
    float angles[2] = {};
    if (!SafeReadFloats(reinterpret_cast<const void*>(
                            reinterpret_cast<std::uintptr_t>(entity) +
                            netvars::m_angEyeAngles),
                        angles, 2))
        return false;
    if (!std::isfinite(angles[0]) || !std::isfinite(angles[1]))
        return false;
    pitch = angles[0];
    yaw   = angles[1];
    return true;
}

bool GetEntityFlags(void* entity, int* out)
{
    if (entity == nullptr || out == nullptr)
        return false;
    std::int32_t flags = 0;
    if (!SafeReadI32(reinterpret_cast<const void*>(
                         reinterpret_cast<std::uintptr_t>(entity) +
                         netvars::m_fFlags),
                     &flags))
        return false;
    *out = flags;
    return true;
}

float GetEntityStepSize(void* entity)
{
    if (entity == nullptr)
        return 0.0f;
    float step = 0.0f;
    if (!SafeReadFloats(reinterpret_cast<const void*>(
                            reinterpret_cast<std::uintptr_t>(entity) +
                            netvars::m_flStepSize),
                        &step, 1))
        return 0.0f;
    // 18 is the Source default; a missing/zero value must not disable the
    // ground check that the trajectory prediction depends on.
    if (!std::isfinite(step) || step < 1.0f || step > 64.0f)
        return 18.0f;
    return step;
}

bool GetUserCmdTickCount(void* input, int sequence, int& out)
{
    out = 0;

    const unsigned char* cmd = g_directCmd;
    if (cmd == nullptr)
    {
        if (input == nullptr)
            return false;

        std::uintptr_t array = 0;
        if (!SafeReadPtr(reinterpret_cast<const void*>(
                             reinterpret_cast<std::uintptr_t>(input) +
                             kInputCommandArray),
                         &array) ||
            array < 0x10000u)
            return false;

        int slot = sequence % kCommandBackup;
        if (slot < 0)
            slot += kCommandBackup;

        cmd = reinterpret_cast<const unsigned char*>(
            array + static_cast<std::uintptr_t>(slot) * kCommandStride);
    }

    // Same slot ownership guard as WriteUserCmdAngles: a shifted layout must
    // not turn some unrelated command into our clock.
    std::int32_t number = 0;
    if (!SafeReadI32(cmd + kCommandNumber, &number) || number != sequence)
        return false;

    std::int32_t tick = 0;
    if (!SafeReadI32(cmd + kCommandTickCount, &tick) ||
        tick <= 0 || tick > 100000000)
        return false;

    out = tick;
    return true;
}

bool GetEntitySimulationTime(void* entity, float& out)
{
    if (entity == nullptr)
        return false;
    float sim = 0.0f;
    if (!SafeReadFloats(reinterpret_cast<const void*>(
                            reinterpret_cast<std::uintptr_t>(entity) +
                            netvars::m_flSimulationTime),
                        &sim, 1))
        return false;
    if (!std::isfinite(sim) || sim < 0.0f)
        return false;
    out = sim;
    return true;
}

bool GetActiveWeapon(void* player, int* itemDefIndex, void** weaponOut)
{
    if (itemDefIndex != nullptr)
        *itemDefIndex = 0;
    if (weaponOut != nullptr)
        *weaponOut = nullptr;
    if (player == nullptr)
        return false;

    std::int32_t handle = 0;
    if (!SafeReadI32(reinterpret_cast<const void*>(
                         reinterpret_cast<std::uintptr_t>(player) +
                         netvars::m_hActiveWeapon),
                     &handle) ||
        handle == 0 || handle == -1)
        return false;

    // Source entity handles: the low 11 bits are the entity index
    // (NUM_ENT_ENTRY_BITS is 11 in the TF2 branch); the serial number starts
    // at bit 11, so masking 0xFFF would fold serial bit 0 into the index.
    const int index = handle & 0x7FF;
    if (index <= 0)
        return false;
    void* weapon = GetClientEntity(index);
    if (weapon == nullptr)
        return false;

    std::int32_t itemDef = 0;
    if (!SafeReadI32(reinterpret_cast<const void*>(
                         reinterpret_cast<std::uintptr_t>(weapon) +
                         netvars::m_iItemDefinitionIndex),
                     &itemDef) ||
        itemDef <= 0)
        return false;

    if (itemDefIndex != nullptr)
        *itemDefIndex = itemDef;
    if (weaponOut != nullptr)
        *weaponOut = weapon;
    return true;
}

} // namespace tf2
