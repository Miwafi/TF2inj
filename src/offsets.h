#pragma once

#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------------------
// Single consolidation point for EVERY memory offset the DLL uses.
//
// Update procedure after a new tf2-dumper run in output\:
//   1. netvars           <- output\client_dll.hpp  (field by field)
//   2. offsets::*RVA     <- offsets.hpp / game_events.hpp / hud.hpp
//   3. Entries marked UNVERIFIED have no dump coverage (hand-derived or
//      carried over); re-check them in a debugger. Each one fails safe at
//      runtime (SEH read / prologue check / slot validation), so a stale
//      value degrades that feature instead of crashing.
//
// Dump used below: tf2-dumper 2026-12-27 (output\*.hpp).
// ---------------------------------------------------------------------------
namespace tf2
{
    // ----- Netvars (client.dll), straight from output/client_dll.hpp ------
    namespace netvars
    {
        // CBaseEntity
        constexpr std::ptrdiff_t m_nModelIndex   = 0xCC; // -> IVModelInfoClient::GetModel
        constexpr std::ptrdiff_t m_iTeamNum      = 0xEC;
        constexpr std::ptrdiff_t m_CollisionMins = 0x278; // CCollisionProperty
        constexpr std::ptrdiff_t m_CollisionMaxs = 0x284;
        constexpr std::ptrdiff_t m_vecOrigin     = 0x458;
        constexpr std::ptrdiff_t m_flSimulationTime = 0xA8; // float, per snapshot

        // CBasePlayer
        constexpr std::ptrdiff_t m_iHealth       = 0xE4;
        constexpr std::ptrdiff_t m_lifeState     = 0xE1;  // int field, byte read
        constexpr std::ptrdiff_t m_fFlags        = 0x470;
        constexpr std::ptrdiff_t m_flStepSize    = 0x1380; // localdata, float
        constexpr std::ptrdiff_t m_iObserverMode = 0x164C;
        constexpr std::ptrdiff_t m_hObserverTarget = 0x1650; // int handle
        constexpr std::ptrdiff_t m_vecViewOffset = 0x154; // 3 floats, eye offset
        constexpr std::ptrdiff_t m_iFOV          = 0x15E0; // 0 = not zoomed
        constexpr std::ptrdiff_t m_iDefaultFOV   = 0x15EC; // fov_desired
        constexpr std::ptrdiff_t m_vecPunchAngle = 0x12BC; // m_Local, view punch

        // CBaseAnimating
        constexpr std::ptrdiff_t m_nHitboxSet    = 0x7D8; // 0 = default set

        // CTFPlayer
        constexpr std::ptrdiff_t m_iClass        = 0x1BB0; // m_PlayerClass.m_iClass
        constexpr std::ptrdiff_t m_angEyeAngles  = 0x23FC; // pitch (yaw at +4)
        // Local player's credited kill count (CTFPlayerSharedLocalData score
        // block). The SERVER only bumps this for kills it credits to us, so it
        // is the authoritative way to tell our kills from other players'.
        constexpr std::ptrdiff_t m_iScoreKills   = 0x1ED0; // int

        // CBaseCombatCharacter / CBaseCombatWeapon
        constexpr std::ptrdiff_t m_hActiveWeapon = 0x11D8; // int handle
        constexpr std::ptrdiff_t m_iItemDefinitionIndex = 0xD10;

        // CBasePlayer::m_Local - skybox3d params the client feeds the skybox
        // renderer with. m_Local.m_skybox3d.fog_* is what recolours the sky.
        constexpr std::ptrdiff_t m_skybox3d_fog_enable         = 0x13EC; // bool
        constexpr std::ptrdiff_t m_skybox3d_fog_colorPrimary   = 0x13BC; // color32
        constexpr std::ptrdiff_t m_skybox3d_fog_colorSecondary = 0x13C0; // color32
        constexpr std::ptrdiff_t m_skybox3d_fog_start          = 0x13CC; // float
        constexpr std::ptrdiff_t m_skybox3d_fog_end            = 0x13D0; // float
        constexpr std::ptrdiff_t m_PlayerFog_hCtrl             = 0x13F8; // handle

        // CFogController - world fog (environment tint)
        constexpr std::ptrdiff_t m_fog_enable               = 0x804; // bool
        constexpr std::ptrdiff_t m_fog_blend                = 0x805; // bool
        constexpr std::ptrdiff_t m_fog_radial               = 0x806; // bool
        constexpr std::ptrdiff_t m_fog_colorPrimary         = 0x7D4; // color32
        constexpr std::ptrdiff_t m_fog_colorSecondary       = 0x7D8; // color32
        constexpr std::ptrdiff_t m_fog_colorPrimaryLerpTo   = 0x7DC; // color32
        constexpr std::ptrdiff_t m_fog_colorSecondaryLerpTo = 0x7E0; // color32
        constexpr std::ptrdiff_t m_fog_start                = 0x7E4; // float
        constexpr std::ptrdiff_t m_fog_end                  = 0x7E8; // float
        constexpr std::ptrdiff_t m_fog_maxdensity           = 0x7F0; // float
    }

    // ----- Module RVAs and non-netvar structure offsets --------------------
    namespace offsets
    {
        // --- client.dll ---------------------------------------------------
        // offsets.hpp dwCreateMove (2026-12-27). hooks.cpp additionally
        // verifies the stolen-prologue bytes at this address before patching.
        constexpr std::uintptr_t dwCreateMove = 0x2C1B60;

        // Global CInput*/IClientMode* pointer read right before the client
        // mode CreateMove call. UNVERIFIED: data-section pointer, no dump
        // coverage; must be re-derived in a debugger. A stale value fails
        // the executable-slot check and degrades to the CInput detour path.
        constexpr std::uintptr_t dwClientModeGlobal = 0x1133D38;

        // Return address inside CInput::CreateMove right after the client
        // mode call (call at CreateMove+0x307, return +6). DERIVED 2026-12-27
        // by shifting the old value with the dwCreateMove delta (+0xBF0);
        // verify in a debugger. A stale value makes the caller check fail and
        // silently skips the early aim write at those call sites.
        constexpr std::uintptr_t dwCreateMoveCallReturn = 0x2C1E6D;

        // hud.hpp CHudScope::paint (2026-12-27): scope overlay patch target.
        // FunctionInModule validates it before the byte write.
        constexpr std::uintptr_t dwHudScopePaint = 0x593CA0;

        // CBaseAnimating bone matrix accessor. UNVERIFIED (the dumper does
        // not emit it); ResolveBoneArray validates the candidate with a
        // 'looks like bones' check before use.
        constexpr std::ptrdiff_t dwBoneMatrix = 0xB80;

        // Global CPlayerResource* (scoreboard userid source). UNVERIFIED:
        // dropped from the 2026-12-27 players.hpp; carried over from
        // 2026-12-12. A wrong value fails SafeRead -> score fallback.
        constexpr std::uintptr_t dwPlayerResource = 0x107E098;

        // CPlayerResource::m_iUserID[65] first entry (datatable, verified
        // 2026-12-27); slot i lives at dwUserIDArray + i * 4.
        constexpr std::uintptr_t dwUserIDArray = 0x1640;

        // CTFWeaponBase crit fields. dwObservedCritChance verified against
        // crit.hpp 2026-12-27; dwWeaponCritBucket UNVERIFIED (no field there
        // in the new dump, carried over from the 2026-12-12 datadesc scan;
        // isfinite filtering contains a wrong read).
        constexpr std::ptrdiff_t dwWeaponCritBucket  = 0xFC4;
        constexpr std::ptrdiff_t dwObservedCritChance = 0x1080;

        // Velocity vector on CTFPlayer. UNVERIFIED datadesc scan (2026-12-12);
        // guarded by isfinite + |v| < 500 u/s sanity checks in extras.cpp.
        constexpr std::ptrdiff_t dwLocalVelocity = 0x178;

        // CInput / CUserCmd layout, read straight out of CInput::CreateMove
        // (`mov rax,[rsi+108h]` command array, 0x48-byte entries, sequence
        // % 90). Runtime-validated: sequence ownership + angle sanity gates
        // reject a shifted layout before any write.
        namespace cusercmd
        {
            constexpr std::ptrdiff_t CommandArray    = 0x108; // CInput command array
            constexpr std::ptrdiff_t CommandStride   = 0x48;  // per-entry stride
            constexpr std::ptrdiff_t CommandNumber   = 0x08;  // CUserCmd::command_number
            constexpr std::ptrdiff_t CommandTickCount = 0x0C; // CUserCmd::tick_count
            constexpr std::ptrdiff_t CommandViewAngles = 0x10; // CUserCmd::viewangles QAngle
        }

        // --- engine.dll ----------------------------------------------------
        // game_events.hpp (2026-12-27). AddListener/RemoveListener are only
        // called after AddressInModule validation.
        constexpr std::uintptr_t dwAddListener    = 0x196B70;
        constexpr std::uintptr_t dwRemoveListener = 0x1982B0;

        // offsets.hpp dwSetViewAngles (2026-12-27, unchanged). Only used
        // after the address is confirmed to be a slot of the live engine
        // interface vtable.
        constexpr std::uintptr_t dwSetViewAngles = 0x72FE0;
    }
}
