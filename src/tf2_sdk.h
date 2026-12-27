#pragma once

#include <cstddef>
#include <cstdint>

#include "offsets.h"   // tf2::netvars + tf2::offsets: every dump-derived value

// ---------------------------------------------------------------------------
// TF2 (Source engine 1, x64) minimal SDK for the teaching overlay.
//
// Unlike the CS2 build of this project, TF2 does not expose flat global
// pointers like dwLocalPlayer. Instead the two interfaces we need are
// resolved at runtime through each module's exported CreateInterface():
//   engine.dll  "VEngineClient014"     -> IVEngineClient
//   client.dll  "VClientEntityList003" -> IClientEntityList
//
// All memory offsets (netvars and module RVAs alike) live in offsets.h -
// update them there after a new tf2-dumper run.
// ---------------------------------------------------------------------------
namespace tf2
{
    // Teams (TF2)
    constexpr int kTeamUnassigned = 0;
    constexpr int kTeamSpectator  = 1;
    constexpr int kTeamRED        = 2;
    constexpr int kTeamBLU        = 3;

    // TFClassType
    enum TFClass
    {
        kClassUnknown   = 0,
        kClassScout     = 1,
        kClassSniper    = 2,
        kClassSoldier   = 3,
        kClassDemoman   = 4,
        kClassMedic    = 5,
        kClassHeavy     = 6,
        kClassPyro      = 7,
        kClassSpy       = 8,
        kClassEngineer  = 9,
    };

    const char* ClassName(int cls);   // "Scout" ... "Engineer", nullptr if unknown
    int         ClassBaseHealth(int cls); // base max HP per class, 0 if unknown

    struct Vector3
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };

    struct VMatrix
    {
        float m[4][4];
    };

    // ---------------------------------------------------------------------
    // Interface access
    // ---------------------------------------------------------------------
    // Resolves IVEngineClient + IClientEntityList via CreateInterface.
    // Safe to call every frame; returns false while the game modules are
    // not loaded (e.g. during startup or on the main menu of tf2.exe).
    bool Init();

    // IVEngineClient (VEngineClient014) wrappers, by vfunc index.
    int   GetLocalPlayer();                          // vfunc 12
    bool  IsInGame();                                // vfunc 26
    void  GetScreenSize(int& w, int& h);             // vfunc 5
    bool  WorldToScreenMatrix(VMatrix& out);         // built from local netvars

    // Local camera state for aim math: eye world position, RAW networked
    // pitch/yaw (no punch, no smoothing), current fov, the zoom flag and team.
    struct LocalEyeState
    {
        bool  valid  = false;
        float eye[3] = {};
        float pitch  = 0.0f;
        float yaw    = 0.0f;
        int   fov    = 90;
        bool  zoomed = false; // scoped/zoomed: different look sensitivity
        int   team   = 0;
    };
    LocalEyeState GetLocalEyeState();

    // Writes the local view angles through the engine's own SetViewAngles.
    // angles = {pitch, yaw, roll}. The engine.dll offset is only used after
    // its address is confirmed to be a slot of the live engine interface
    // vtable, so a stale offset can never be called blindly. Returns false
    // when it cannot be resolved, or when the call faulted - callers then
    // fall back to relative mouse injection.
    bool SetViewAngles(const float angles[3]);

    // Removes the sniper scope mask by turning CHudScope::Paint into a bare
    // return (client.dll RVA from the hud dump). The rest of the HUD keeps
    // drawing; the original byte is restored when `suppressed` is false.
    // Returns false if client.dll or the patch target is unavailable.
    bool SetScopeOverlaySuppressed(bool suppressed);

    // Writes the view angles of one CUserCmd (client.dll CInput::CreateMove
    // gives us the CInput* and the command number). This is the authoritative
    // place to put an aimbot angle: the engine has already consumed the mouse
    // for this tick, so the command - and the camera that follows it - uses
    // exactly these values. Command number is verified before the write, so a
    // changed CUserCmd layout degrades to "returns false" instead of scribbling
    // on engine memory.
    bool WriteUserCmdAngles(void* input, int sequence, const float angles[3]);

    // The client-mode CreateMove hook already holds this tick's CUserCmd
    // pointer. CInput::CreateMove copies the command into the outgoing move
    // and computes its checksum after that hook returns, so writing there is
    // early enough for the engine to transmit the modified angles. While a
    // direct command is set, WriteUserCmdAngles / GetUserCmdTickCount /
    // CacheUserCmdView use it instead of walking CInput to the same slot.
    void SetDirectUserCmd(void* cmd);
    void ClearDirectUserCmd();
    int  GetUserCmdNumber(void* cmd); // -1 when the command is unreadable

    // Reads the view angles straight out of a CUserCmd using the same layout
    // as WriteUserCmdAngles. Used by silent aim to remember where the player
    // was actually looking before the aim angles were written.
    bool ReadUserCmdAngles(void* cmd, float angles[3]);

    // ----- Entity helpers outside the render path ------------------------
    // TFClass of one player entity (0 when the memory could not be read).
    int  GetEntityClass(void* entity);
    // Networked m_angEyeAngles (pitch, yaw) - the victim's facing direction
    // used by the backstab check.
    bool GetEntityEyeAngles(void* entity, float& pitch, float& yaw);

    // ----- Projectile helpers (read-only, SEH guarded) -------------------
    bool  GetEntityFlags(void* entity, int* out);
    float GetEntityStepSize(void* entity); // m_flStepSize, 0 when unreadable

    // Tick number of the CUserCmd for `sequence`, read from the command slot
    // layout validated in WriteUserCmdAngles. Returns false when the slot does
    // not belong to that sequence, so callers never derive a clock from
    // someone else's command.
    bool  GetUserCmdTickCount(void* input, int sequence, int& out);

    // Networked m_flSimulationTime of one entity, used together with the
    // command tick clock to estimate that entity's latency + interpolation
    // delay (both live in the same tick timeline).
    bool  GetEntitySimulationTime(void* entity, float& out);

    // Player name via IVEngineClient::GetPlayerInfo (vfunc 8). x64 widened
    // player_info_t (64-bit version/xuid), so a 32-bit-sized buffer is
    // overrun by the engine - the wrapper owns the matching x64 layout,
    // validates the returned string and returns false when the slot is not
    // usable on this build (callers then fall back to a slot label).
    bool  GetPlayerName(int index, char* out, size_t outSize);

    // Name plus SteamID from one player_info_t read. xuid is 0 for bots and
    // listen-server hosts. Either output may be null; the name is validated
    // the same way as GetPlayerName.
    bool  GetPlayerIdentity(int index, char* name, size_t nameSize,
                            unsigned long long* xuid);

    // Active weapon of one player: item definition index (the key into the
    // generated weapon table) and the weapon entity itself. False when the
    // handle is empty, the entity is not there, or the index is unreadable.
    bool  GetActiveWeapon(void* player, int* itemDefIndex, void** weaponOut);

    // ----- Live camera angles -------------------------------------------
    // Caches the view angles of the command the CreateMove detour just built
    // (after the aimbot's write). The networked m_angEyeAngles copy trails the
    // camera by a round trip, so projecting with it makes every overlay element
    // lag and jitter while the view rotates - the live command angles are what
    // the renderer actually uses this tick.
    void CacheUserCmdView(void* input, int sequence);

    // Publishes explicit angles as this tick's live camera angles. Silent aim
    // uses it to keep the overlay on the player's real view while the command
    // carries the aim angles.
    void CacheViewAngles(const float angles[3]);

    // Returns the cached angles while they are fresh; false means "no sample
    // this tick", and callers keep using the netvar copy.
    bool GetLiveViewAngles(float& pitch, float& yaw);

    // ----- Visibility ---------------------------------------------------
    // TraceRay through engine.dll's IEngineTrace ("EngineTraceClient004").
    // True when no solid brush/prop blocks the segment start -> end; skipA /
    // skipB are entity pointers the trace ignores (normally the local player
    // and the target itself). Fails open (returns true) when the interface
    // could not be resolved, so a missing trace never hides every player.
    bool TraceVisible(const float start[3], const float end[3],
                      const void* skipA, const void* skipB);

    // Same trace, but returns the hit fraction in [0,1] (1 = nothing in the
    // way). `mins`/`maxs` may be null for a ray, or a hull size for a swept
    // box (player movement prediction uses the standing hull). A layout
    // mismatch degrades to 1.0, i.e. "path clear", never to a false block.
    float TraceFraction(const float start[3], const float end[3],
                        const float mins[3], const float maxs[3],
                        const void* skipA, const void* skipB);

    // IClientEntityList (VClientEntityList003).
    void* GetClientEntity(int index);                // vfunc 3

    // ----- Studio hitbox centres (world space) ---------------------------
    // head/chest/pelvis are the centres of the model's own hitboxes, i.e. the
    // volumes the server actually tests, instead of points guessed from the
    // collision box. Built from the static .mdl hitbox set plus the entity's
    // cached world-space bone matrices (the pose the renderer used for this
    // frame). Returns false when any of that is unavailable, so callers keep
    // their collision-box fallback.
    struct HitboxPoints
    {
        bool  valid    = false;
        float head[3]  = {};
        float chest[3] = {};
        float pelvis[3] = {};
    };
    bool GetHitboxPoints(void* entity, HitboxPoints* out);

    // ----- Full hitbox set (hitbox ESP) ----------------------------------
    // Every box of the model's active hitbox set, already transformed into
    // world space with the frame's cached bone matrices. `group` is the
    // HITGROUP_* value (0 = generic). Returns false when the studio data or
    // bone array is unavailable, so the caller draws nothing.
    struct HitboxBox
    {
        int   group = 0;
        float corners[8][3] = {};
    };
    constexpr int kHitboxLimit = 64;
    bool GetHitboxBoxes(void* entity, HitboxBox* out, int maxBoxes,
                        int* outCount);

    // ----- Skeleton (bone positions + parent links) ----------------------
    // World-space translation of every bone in this frame's cached pose, plus
    // the parent index used to draw the bone graph. Only the .mdl bone table
    // (parent indices) and the bone matrices are read, so this is as safe as
    // GetHitboxPoints and fails the same way.
    constexpr int kBoneLimit = 128; // MAXSTUDIOBONES
    struct Skeleton
    {
        int   count = 0;
        int   parent[kBoneLimit] = {}; // -1 = root
        float pos[kBoneLimit][3] = {};
    };
    bool GetSkeleton(void* entity, Skeleton* out);

    // Convenience: full world -> screen transform. Note that ESP::Render
    // caches the matrix once per frame instead of using this per point.
    bool  WorldToScreen(const Vector3& world, float& sx, float& sy);
}
