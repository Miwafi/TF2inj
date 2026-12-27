#include "extras.h"

#include "tf2_sdk.h"
#include "offsets.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "imgui.h"

namespace extras
{
    Settings g_settings;

namespace
{
    // CTFWeaponBase crit fields, via offsets.h: dwObservedCritChance is
    // verified against crit.hpp (2026-12-27); dwWeaponCritBucket is marked
    // UNVERIFIED there (no field in the new dump, carried over from the
    // 2026-12-12 datadesc scan) - the isfinite filter below keeps a wrong
    // read from poisoning the HUD.
    constexpr std::ptrdiff_t kCritBucket = tf2::offsets::dwWeaponCritBucket;
    constexpr std::ptrdiff_t kCritChance = tf2::offsets::dwObservedCritChance;

    template <typename T>
    bool ReadMem(std::uintptr_t address, T& out)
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

    struct Vec3
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };

    Vec3 operator+(const Vec3& a, const Vec3& b)
    {
        return Vec3{ a.x + b.x, a.y + b.y, a.z + b.z };
    }

    float Length(const Vec3& v)
    {
        return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    }

    bool Finite(const Vec3& v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
               std::fabs(v.x) < 32768.0f && std::fabs(v.y) < 32768.0f &&
               std::fabs(v.z) < 32768.0f;
    }


    // -------------------------------------------------------------------
    // Projectile tracers. The entity class is not resolvable without the
    // shifted networkable vfunc, so projectiles are recognised by the netvars
    // every projectile shares: no health, alive state, enemy team and a real
    // velocity. That covers rockets, grenades, arrows and flares.
    // -------------------------------------------------------------------
    struct Proj
    {
        int      index = 0;
        Vec3     origin;
        Vec3     vel;
        int      team = 0;
        ULONGLONG seen = 0;
    };
    constexpr int kMaxProj = 24;
    Proj g_proj[kMaxProj];
    int  g_projCount = 0;
    int  g_scanCursor = 64;

    constexpr int kScanFirst = 64;
    constexpr int kScanLast  = 2048;
    constexpr int kScanWindow = 192;

    void PushProj(const Proj& p)
    {
        for (int i = 0; i < g_projCount; ++i)
            if (g_proj[i].index == p.index)
            {
                g_proj[i] = p;
                return;
            }
        if (g_projCount < kMaxProj)
        {
            g_proj[g_projCount++] = p;
            return;
        }
        // Replace the oldest entry.
        int oldest = 0;
        for (int i = 1; i < kMaxProj; ++i)
            if (g_proj[i].seen < g_proj[oldest].seen)
                oldest = i;
        g_proj[oldest] = p;
    }

    void ScanProjectiles()
    {
        const int span = kScanLast - kScanFirst;
        for (int k = 0; k < kScanWindow; ++k)
        {
            const int idx = kScanFirst + ((g_scanCursor + k) % span);
            void* ent = tf2::GetClientEntity(idx);
            if (ent == nullptr)
                continue;
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(ent);
            int team = 0, health = 1, model = 0;
            unsigned char life = 0;
            Vec3 origin, vel;
            if (!ReadMem<int>(base + tf2::netvars::m_iTeamNum, team) ||
                !ReadMem<int>(base + tf2::netvars::m_iHealth, health) ||
                !ReadMem<unsigned char>(base + tf2::netvars::m_lifeState,
                                        life) ||
                !ReadMem<int>(base + tf2::netvars::m_nModelIndex, model) ||
                !ReadMem<Vec3>(base + tf2::netvars::m_vecOrigin, origin) ||
                !ReadMem<Vec3>(base + tf2::offsets::dwLocalVelocity, vel))
                continue;
            if ((team != tf2::kTeamRED && team != tf2::kTeamBLU) || health > 0 ||
                life != 0 || model == 0 || !Finite(origin) || !Finite(vel))
                continue;
            if (Length(vel) < 500.0f || Length(origin) < 1.0f)
                continue;

            Proj p;
            p.index = idx;
            p.origin = origin;
            p.vel = vel;
            p.team = team;
            p.seen = GetTickCount64();
            PushProj(p);
        }
        g_scanCursor = kScanFirst + ((g_scanCursor + kScanWindow) % span);
    }

    void DrawProjectiles(ImDrawList* draw, const void* localEnt)
    {
        const ULONGLONG now = GetTickCount64();
        for (int i = 0; i < g_projCount; ++i)
        {
            Proj& p = g_proj[i];
            // Refresh known projectiles every frame: the discovery scan only
            // visits each index every few frames, and a rocket moves too fast
            // for a 150 ms old origin.
            void* entity = tf2::GetClientEntity(p.index);
            if (entity != nullptr)
            {
                const std::uintptr_t base =
                    reinterpret_cast<std::uintptr_t>(entity);
                Vec3 origin, vel;
                int health = 1;
                if (ReadMem<Vec3>(base + tf2::netvars::m_vecOrigin, origin) &&
                    ReadMem<Vec3>(base + tf2::offsets::dwLocalVelocity, vel) &&
                    ReadMem<int>(base + tf2::netvars::m_iHealth, health) &&
                    health <= 0 && Finite(origin) && Finite(vel))
                {
                    p.origin = origin;
                    p.vel = vel;
                    p.seen = now;
                }
            }
            if (now - p.seen > 500)
                continue;
            Vec3 end = p.origin + Vec3{ p.vel.x * 1.2f, p.vel.y * 1.2f,
                                        p.vel.z * 1.2f };
            Vec3 delta{ end.x - p.origin.x, end.y - p.origin.y,
                        end.z - p.origin.z };
            const float len = Length(delta);
            if (len > 4000.0f)
            {
                const float scale = 4000.0f / len;
                end = p.origin + Vec3{ delta.x * scale, delta.y * scale,
                                       delta.z * scale };
            }
            const float start[3] = { p.origin.x, p.origin.y, p.origin.z };
            const float stop[3]  = { end.x, end.y, end.z };
            const float hullMin[3] = { -2.0f, -2.0f, -2.0f };
            const float hullMax[3] = { 2.0f, 2.0f, 2.0f };
            const void* ent = tf2::GetClientEntity(p.index);
            float fraction = tf2::TraceFraction(start, stop, hullMin, hullMax,
                                                localEnt, ent);
            if (!(fraction >= 0.0f && fraction <= 1.0f))
                fraction = 1.0f;

            tf2::Vector3 a, b;
            a.x = p.origin.x;
            a.y = p.origin.y;
            a.z = p.origin.z;
            b.x = p.origin.x + (end.x - p.origin.x) * fraction;
            b.y = p.origin.y + (end.y - p.origin.y) * fraction;
            b.z = p.origin.z + (end.z - p.origin.z) * fraction;
            float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f;
            if (!tf2::WorldToScreen(a, ax, ay) ||
                !tf2::WorldToScreen(b, bx, by))
                continue;
            const ImU32 color = (p.team == tf2::kTeamRED)
                                    ? IM_COL32(255, 90, 90, 210)
                                    : IM_COL32(90, 170, 255, 210);
            draw->AddLine(ImVec2(ax, ay), ImVec2(bx, by), color, 1.8f);
            draw->AddCircleFilled(ImVec2(ax, ay), 3.0f, color);
        }
    }

    // -------------------------------------------------------------------
    // Crit readout: the client-side predicted crit chance and the token
    // bucket of the held weapon (offsets from dump/crit.hpp).
    // -------------------------------------------------------------------
    void DrawCritHud()
    {
        const int localIndex = tf2::GetLocalPlayer();
        if (localIndex <= 0)
            return;
        void* player = tf2::GetClientEntity(localIndex);
        if (player == nullptr)
            return;
        int itemDef = 0;
        void* weapon = nullptr;
        if (!tf2::GetActiveWeapon(player, &itemDef, &weapon) ||
            weapon == nullptr)
            return;
        float chance = 0.0f, bucket = 0.0f;
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(weapon);
        const bool okChance = ReadMem<float>(base + kCritChance, chance);
        const bool okBucket = ReadMem<float>(base + kCritBucket, bucket);
        if (!okChance && !okBucket)
            return;
        if (!std::isfinite(chance))
            chance = 0.0f;
        if (!std::isfinite(bucket))
            bucket = 0.0f;
        if (chance < 0.0f)
            chance = 0.0f;
        if (chance > 1.0f)
            chance = 1.0f;

        char line1[64];
        char line2[64];
        std::snprintf(line1, sizeof(line1), "CRIT  %.1f%%", chance * 100.0f);
        std::snprintf(line2, sizeof(line2), "BUCKET  %.1f", bucket);

        ImDrawList* draw = ImGui::GetBackgroundDrawList();
        if (draw == nullptr)
            return;
        const ImVec2 pos(12.0f, 12.0f);
        draw->AddRectFilled(ImVec2(pos.x - 6, pos.y - 4),
                            ImVec2(pos.x + 132, pos.y + 34),
                            IM_COL32(0, 0, 0, 120), 3.0f);
        draw->AddText(ImVec2(pos.x, pos.y), IM_COL32(255, 220, 90, 235), line1);
        draw->AddText(ImVec2(pos.x, pos.y + 16.0f),
                      IM_COL32(200, 200, 200, 220), line2);
    }
} // namespace

    void Render()
    {
        if (!tf2::Init() || !tf2::IsInGame())
        {
            Shutdown();
            return;
        }
        const int localIndex = tf2::GetLocalPlayer();
        void* localEnt = localIndex > 0 ? tf2::GetClientEntity(localIndex)
                                        : nullptr;

        ImDrawList* draw = ImGui::GetBackgroundDrawList();
        if (draw == nullptr)
            return;

        if (g_settings.rocketLines)
        {
            ScanProjectiles();
            DrawProjectiles(draw, localEnt);
        }

        if (g_settings.critIndicator)
            DrawCritHud();
    }

    void Shutdown()
    {
        g_projCount = 0;
        g_scanCursor = 64;
    }
}
