#include "projectile.h"

#include "weapon_data.h"
#include "tf2_sdk.h"
#include "esp.h"
#include "aim.h"
#include "events.h"
#include "hooks.h"
#include "diag_log.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "imgui.h"

namespace projectile
{
    Settings g_settings;

namespace
{
    constexpr float kDeg2Rad      = 0.0174532925f;
    constexpr float kRad2Deg      = 57.2957795f;
    constexpr float kTickInterval = 1.0f / 66.6667f;
    constexpr float kSvGravity    = 800.0f;   // TF2 default
    constexpr float kDrag         = 0.029374f; // Aimbot.lua combined drag
    constexpr float kBlastRadius  = 150.0f;   // HU before splash scale
    constexpr float kMinDistance  = 100.0f;   // closer targets are skipped
    constexpr unsigned long long kBowChargeMs = 1000; // full Huntsman charge
    constexpr int   kMaxSlots     = 64;
    constexpr int   kMaxTicks     = 200;
    constexpr int   kMaxSamples   = 64;
    constexpr int   kMaxSegments  = 50;
    constexpr int   kMaxPath      = kMaxTicks * 2 + 4;
    constexpr int   kFlagOnGround = 1;        // FL_ONGROUND

    // Player hull used by the movement prediction (Aimbot.lua vHitbox).
    const float kHullMins[3] = { -22.0f, -22.0f, 0.0f };
    const float kHullMaxs[3] = {  22.0f,  22.0f, 80.0f };

    struct Vec3
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };

    inline Vec3 MakeVec(float x, float y, float z) { return Vec3{ x, y, z }; }
    inline Vec3 operator+(const Vec3& a, const Vec3& b) { return MakeVec(a.x + b.x, a.y + b.y, a.z + b.z); }
    inline Vec3 operator-(const Vec3& a, const Vec3& b) { return MakeVec(a.x - b.x, a.y - b.y, a.z - b.z); }
    inline Vec3 operator*(const Vec3& a, float s) { return MakeVec(a.x * s, a.y * s, a.z * s); }
    inline float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline float Length(const Vec3& a) { return std::sqrt(Dot(a, a)); }
    inline float Length2D(const Vec3& a) { return std::sqrt(a.x * a.x + a.y * a.y); }
    inline const float* F(const Vec3& v) { return &v.x; }

    inline Vec3 FromArray(const float p[3]) { return MakeVec(p[0], p[1], p[2]); }
    inline void ToArray(const Vec3& v, float p[3]) { p[0] = v.x; p[1] = v.y; p[2] = v.z; }

    float WrapDelta(float d)
    {
        while (d > 180.0f)  d -= 360.0f;
        while (d < -180.0f) d += 360.0f;
        return d;
    }

    // Source angles: yaw = atan2(y, x), positive pitch = looking down.
    void PositionAngles(const Vec3& from, const Vec3& to, float& pitch, float& yaw)
    {
        const Vec3 d = to - from;
        const float flat = Length2D(d);
        yaw   = std::atan2(d.y, d.x) * kRad2Deg;
        pitch = -std::atan2(d.z, flat) * kRad2Deg;
    }

    float AngleFov(float pitch, float yaw, const tf2::LocalEyeState& eye)
    {
        const float dy = WrapDelta(yaw - eye.yaw);
        const float dp = pitch - eye.pitch;
        return std::sqrt(dy * dy + dp * dp);
    }

    float RemapClamped(float v, float inMin, float inMax, float outMin,
                       float outMax)
    {
        if (inMax <= inMin)
            return outMax;
        const float t = std::clamp((v - inMin) / (inMax - inMin), 0.0f, 1.0f);
        return outMin + (outMax - outMin) * t;
    }

    int KeyVk(int idx)
    {
        switch (idx)
        {
            case 1:  return VK_SHIFT;
            case 2:  return VK_CONTROL;
            case 3:  return VK_CAPITAL;
            case 4:  return VK_XBUTTON1;
            case 5:  return VK_XBUTTON2;
            default: return VK_MENU; // ALT
        }
    }

    bool g_fireHeld = false;
    // True while the projectile controller is the one that pressed the mouse.
    // The other features (hitscan aim, backstab) keep their own synthetic
    // button state, so the projectile code must only release a click it owns.
    bool g_fireOwned = false;
    // True on the tick after a charge weapon press, so the next tick releases
    // it (bow/sticky fire on release, not on a held button).
    bool g_chargePressed = false;
    bool g_chargeActive = false;             // bow is being drawn
    unsigned long long g_chargeStartMs = 0;  // when the draw started

    void SetFire(bool down)
    {
        if (!down)
        {
            g_chargePressed = false;
            g_chargeActive = false;
        }
        if (g_fireHeld == down)
            return;
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        SendInput(1, &in, sizeof(in));
        g_fireHeld = down;
    }

    // -----------------------------------------------------------------------
    // Per-player prediction state (mirrors Aimbot.lua's lastPosition /
    // priorPrediction / hitChanceRecords tables, indexed by entity slot).
    // -----------------------------------------------------------------------
    struct Track
    {
        float root[3] = {};
        bool  rootValid = false;
        float prior[kMaxTicks][3] = {};
        bool  priorValid[kMaxTicks] = {};
        float samples[kMaxSamples] = {};
        int   sampleCount = 0;

        // Jitter damping state. The raw inputs (per-packet velocity
        // estimate, tick-quantised latency lead, solver output) all step by
        // several degrees/units between ticks; smoothing them per slot
        // keeps the aim steady without changing the underlying solution.
        float svel[3]     = {};  // EMA of the target velocity estimate
        bool  velValid    = false;
        bool  stationary  = false; // hysteresis latch for the speed gate
        float slead       = 0.0f;  // EMA of the latency lead
        bool  leadValid   = false;
        float smPitch     = 0.0f;  // EMA of the visible (non silent) output
        float smYaw       = 0.0f;
        bool  angValid    = false;
    };
    Track g_tracks[kMaxSlots + 1];

    // -----------------------------------------------------------------------
    // Strafe prediction (Aimbot.lua CalcStrafe + lnxLib's strafeAngle).
    //
    // The Lua original feeds the per-tick yaw delta of the enemy's estimated
    // velocity (clamped to +-5 degrees) into the prediction, so the path bends
    // the same way the enemy is currently turning instead of running straight
    // through the turn. The delta is sampled once per game tick from the
    // smoothed velocity; a sample older than a few ticks (target just
    // re-locked) is discarded so a long-unseen enemy cannot inject a bogus
    // turn rate.
    // -----------------------------------------------------------------------
    constexpr float kStrafeMaxDeg   = 5.0f;   // Lua math.clamp(delta, -5, 5)
    constexpr float kStrafeDecay    = 0.85f;  // per-tick damping of the turn
    constexpr float kStrafeStaleMs  = 100.0f; // 6 ticks at 66 tick
    constexpr float kStrafeMinSpeed = 25.0f;  // below this the yaw is noise
    constexpr float kMaxLeadSeconds = 0.2f;   // cap on latency compensation

    struct StrafeTrack
    {
        float lastYaw = 0.0f;
        float rate    = 0.0f;
        bool  valid   = false;
        unsigned long long lastMs = 0;
    };
    StrafeTrack g_strafe[kMaxSlots + 1];

    float UpdateStrafeRate(int index, const Vec3& vel)
    {
        if (index <= 0 || index > kMaxSlots)
            return 0.0f;
        const unsigned long long nowMs = GetTickCount64();
        StrafeTrack& st = g_strafe[index];
        if (st.valid && nowMs - st.lastMs > kStrafeStaleMs)
            st.valid = false;
        st.lastMs = nowMs;

        if (Length2D(vel) < kStrafeMinSpeed)
        {
            st.valid = false;
            st.rate = 0.0f;
            return 0.0f;
        }

        const float yaw = std::atan2(vel.y, vel.x) * kRad2Deg;
        const float raw = st.valid
            ? std::clamp(WrapDelta(yaw - st.lastYaw), -kStrafeMaxDeg,
                         kStrafeMaxDeg)
            : 0.0f;
        st.lastYaw = yaw;
        // Even the blended velocity estimate turns single-tick yaw deltas
        // into a few degrees of noise; averaging the rate halves the swing
        // of the predicted curve without visibly lagging a real strafe.
        st.rate = st.valid ? st.rate + (raw - st.rate) * 0.5f : raw;
        st.valid = true;
        return st.rate;
    }

    struct Solution
    {
        float pitch = 0.0f;
        float yaw   = 0.0f;
        float time  = 0.0f;
        Vec3  pos[kMaxSegments + 1] = {};
        int   count = 0;
    };

    // Visual state shared with Render (same thread as CreateMove/EndScene).
    float g_path[kMaxPath][3] = {};
    int   g_pathCount = 0;
    float g_projPath[kMaxSegments + 1][3] = {};
    int   g_projCount = 0;
    float g_hitPos[3] = {};
    bool  g_haveSolution = false;
    float g_hitChance = 0.0f;
    int   g_targetIndex = 0;
    unsigned long long g_lastActiveMs = 0;
    // Crosshair hint state (kHint*), written by OnCreateMove on the tick
    // thread and read by Render on the render thread; g_hintMs is the
    // freshness stamp (a stale state reads as kHintNone).
    CrosshairHint g_hintState = kHintNone;
    unsigned long long g_hintMs = 0;
    // Client tick time of the command being built this tick (seconds). Both
    // this and m_flSimulationTime live in the same tick timeline, so their
    // difference is the enemy's latency + interpolation delay. Zero when the
    // command slot could not be validated, which disables the lead.
    float g_cmdTickTime = 0.0f;

    int    g_dbgCalls = 0;
    int    g_dbgSolutions = 0;
    double g_dbgLastLog = 0.0;
    // Diagnostics for the periodic log: the velocity the solver believed and
    // whether the stationary fast path handled the target.
    float  g_dbgTargetSpeed = 0.0f;
    bool   g_dbgStationary = false;

    double NowSeconds()
    {
        static LARGE_INTEGER freq = {};
        if (freq.QuadPart == 0)
            QueryPerformanceFrequency(&freq);
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        return double(counter.QuadPart) / double(freq.QuadPart);
    }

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

    // Hit markers: one 1-second wireframe box per victim of OUR player_hurt
    // events (Aimbot.lua VisualizeHitPos). Shotguns emit one hurt event per
    // pellet, so the same victim only refreshes its existing entry.
    struct HitMark
    {
        int    victim = 0;
        Vec3   mins;
        Vec3   maxs;
        double time = 0.0;
    };
    constexpr int kMaxHitMarks = 4;
    HitMark g_hitMarks[kMaxHitMarks];
    int g_hitMarkCount = 0;

    void CollectHitMarks()
    {
        int victim = -1;
        while (events::PollHit(victim))
        {
            void* entity = tf2::GetClientEntity(victim);
            if (entity == nullptr)
                continue;
            const std::uintptr_t base =
                reinterpret_cast<std::uintptr_t>(entity);
            Vec3 origin, mins, maxs;
            if (!ReadMem<Vec3>(base + tf2::netvars::m_vecOrigin, origin) ||
                !ReadMem<Vec3>(base + tf2::netvars::m_CollisionMins, mins) ||
                !ReadMem<Vec3>(base + tf2::netvars::m_CollisionMaxs, maxs))
                continue;

            int slot = -1;
            for (int i = 0; i < g_hitMarkCount; ++i)
                if (g_hitMarks[i].victim == victim)
                    slot = i;
            if (slot < 0)
            {
                if (g_hitMarkCount == kMaxHitMarks)
                {
                    for (int i = 1; i < kMaxHitMarks; ++i)
                        g_hitMarks[i - 1] = g_hitMarks[i];
                    --g_hitMarkCount;
                }
                slot = g_hitMarkCount++;
            }

            HitMark& mark = g_hitMarks[slot];
            mark.victim = victim;
            mark.mins = origin + mins;
            mark.maxs = origin + maxs;
            mark.time = NowSeconds();
        }
    }

    void DrawHitMarks(ImDrawList* draw)
    {
        const double now = NowSeconds();
        int keep = 0;
        for (int i = 0; i < g_hitMarkCount; ++i)
            if (now - g_hitMarks[i].time <= 1.0)
                g_hitMarks[keep++] = g_hitMarks[i];
        g_hitMarkCount = keep;

        if (!g_settings.drawHitMarker)
            return;

        for (int i = 0; i < g_hitMarkCount; ++i)
        {
            const HitMark& mark = g_hitMarks[i];
            const Vec3 corners[8] = {
                MakeVec(mark.mins.x, mark.mins.y, mark.mins.z),
                MakeVec(mark.maxs.x, mark.mins.y, mark.mins.z),
                MakeVec(mark.maxs.x, mark.maxs.y, mark.mins.z),
                MakeVec(mark.mins.x, mark.maxs.y, mark.mins.z),
                MakeVec(mark.mins.x, mark.mins.y, mark.maxs.z),
                MakeVec(mark.maxs.x, mark.mins.y, mark.maxs.z),
                MakeVec(mark.maxs.x, mark.maxs.y, mark.maxs.z),
                MakeVec(mark.mins.x, mark.maxs.y, mark.maxs.z),
            };
            ImVec2 screen[8];
            bool ok[8] = {};
            for (int c = 0; c < 8; ++c)
            {
                tf2::Vector3 world;
                world.x = corners[c].x;
                world.y = corners[c].y;
                world.z = corners[c].z;
                float sx = 0.0f, sy = 0.0f;
                ok[c] = tf2::WorldToScreen(world, sx, sy);
                screen[c] = ImVec2(sx, sy);
            }
            static const int kEdges[12][2] = {
                { 0, 1 }, { 1, 2 }, { 2, 3 }, { 3, 0 },
                { 4, 5 }, { 5, 6 }, { 6, 7 }, { 7, 4 },
                { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 },
            };
            for (const auto& edge : kEdges)
                if (ok[edge[0]] && ok[edge[1]])
                    draw->AddLine(screen[edge[0]], screen[edge[1]],
                                  IM_COL32(255, 255, 255, 200), 1.2f);
        }
    }

    void ClearVisuals()
    {
        g_pathCount = 0;
        g_projCount = 0;
        g_haveSolution = false;
        g_hitChance = 0.0f;
        g_hintState = kHintNone;
    }

    float HitChancePercent(const Vec3& last, const Vec3& cur)
    {
        const float dh = std::sqrt((cur.x - last.x) * (cur.x - last.x) +
                                   (cur.y - last.y) * (cur.y - last.y));
        const float dv = std::fabs(cur.z - last.z);
        const float hf = std::min(dh / 12.0f, 1.0f);
        const float vf = std::min(dv / 45.0f, 1.0f);
        return (1.0f - (hf + vf) * 0.5f) * 100.0f;
    }

    float TrustFactor(int numRecords, int maxRecords, float growth)
    {
        if (maxRecords <= 0)
            return 0.0f;
        const double ratio = double(std::clamp(numRecords, 0, maxRecords)) /
                             double(maxRecords);
        const double g = double(std::max(growth, 0.001f));
        double trust = std::log(1.0 + ratio * (std::exp(g) - 1.0)) / g;
        trust = std::min(trust, 1.0);
        return float(std::floor(trust * 100.0 + 0.5) / 100.0);
    }

    void PushSample(Track& t, float v)
    {
        if (t.sampleCount < kMaxSamples)
        {
            t.samples[t.sampleCount++] = v;
            return;
        }
        std::memmove(t.samples, t.samples + 1,
                     sizeof(float) * (kMaxSamples - 1));
        t.samples[kMaxSamples - 1] = v;
    }

    // -----------------------------------------------------------------------
    // Trajectory solver (Aimbot.lua SolveProjectile).
    //   gravity == 0 -> straight line at `speed`
    //   gravity  > 0 -> low-arc ballistic solution with drag-scaled segments,
    //                   every segment traced so walls stop the shot.
    // -----------------------------------------------------------------------
    bool SolveProjectile(const Vec3& origin, const Vec3& dest, float speed,
                         float gravity, const void* localEnt,
                         const void* targetEnt, float maxTime, Solution& out)
    {
        out.count = 0;
        if (speed < 1.0f)
            return false;
        const Vec3 d = dest - origin;
        const float dist = Length(d);
        if (!std::isfinite(dist) || dist < 0.001f)
            return false;

        if (gravity <= 0.0f)
        {
            const float t = dist / speed;
            if (t > maxTime)
                return false;
            if (tf2::TraceFraction(F(origin), F(dest), nullptr, nullptr,
                                   localEnt, targetEnt) < 0.999f)
                return false;
            out.pitch = -std::asin(std::clamp(d.z / dist, -1.0f, 1.0f)) *
                        kRad2Deg;
            out.yaw = std::atan2(d.y, d.x) * kRad2Deg;
            out.time = t;
            out.pos[0] = origin;
            out.pos[1] = dest;
            out.count = 2;
            return true;
        }

        const float x = Length2D(d);
        if (x < 0.001f)
            return false;
        const float v2 = speed * speed;
        const float disc = v2 * v2 - gravity * (gravity * x * x +
                                                2.0f * d.z * v2);
        if (disc < 0.0f)
            return false;
        const float sq = std::sqrt(disc);
        const float pitchUp = std::atan((v2 - sq) / (gravity * x));
        const float yaw = std::atan2(d.y, d.x);
        const float t = x / (std::cos(pitchUp) * speed);
        if (!std::isfinite(t) || t <= 0.0f || t > maxTime)
            return false;

        const int segs = std::clamp(g_settings.projectileSegments, 1,
                                    kMaxSegments);
        const float segDur = t / float(segs);
        Vec3 cur = origin;
        out.pos[0] = origin;
        out.count = 1;
        for (int s = 1; s <= segs; ++s)
        {
            const float ts = float(s) * segDur;
            const float v = speed * std::exp(-kDrag * ts);
            const float h = v * std::cos(pitchUp) * ts;
            const float vz = v * std::sin(pitchUp) * ts -
                             0.5f * gravity * ts * ts;
            const Vec3 next = MakeVec(origin.x + h * std::cos(yaw),
                                      origin.y + h * std::sin(yaw),
                                      origin.z + vz);
            if (tf2::TraceFraction(F(cur), F(next), nullptr, nullptr,
                                   localEnt, targetEnt) < 0.999f)
                return false;
            cur = next;
            out.pos[out.count++] = next;
        }

        out.pitch = -pitchUp * kRad2Deg;
        out.yaw = yaw * kRad2Deg;
        out.time = t;
        return true;
    }

    bool IsExplosive(unsigned char kind)
    {
        return kind == projectile_data::kProjRocket ||
               kind == projectile_data::kProjPipebomb;
    }

    // Finds the point closest to `dest` that is still visible from the eye,
    // stepping sideways from the target inside the blast radius.
    bool FindSplashPoint(const Vec3& eye, const Vec3& dest,
                         const void* localEnt, const void* targetEnt,
                         float radius, int steps, Vec3& out)
    {
        const float dx = dest.x - eye.x;
        const float dy = dest.y - eye.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len < 1.0f)
            return false;
        // Horizontal perpendicular to the eye->target direction.
        const float px = -dy / len;
        const float py =  dx / len;

        const int count = std::clamp(steps, 2, 47);
        for (int s = 0; s < count; ++s)
        {
            const float dist = radius * float(s + 1) / float(count);
            for (int side = -1; side <= 1; side += 2)
            {
                const Vec3 p = MakeVec(dest.x + px * float(side) * dist,
                                       dest.y + py * float(side) * dist,
                                       dest.z);
                if (tf2::TraceFraction(F(eye), F(p), nullptr, nullptr,
                                       localEnt, targetEnt) >= 0.9f)
                {
                    out = p;
                    return true;
                }
            }
        }
        return false;
    }

    // Aimbot.lua GetAimPos: rockets/grenades aim at the feet, arrows at the
    // sniper's head and everything else at the body.
    Vec3 AimOffsetFor(const projectile_data::Entry& entry, int targetClass,
                      const esp::AimPoint& ap)
    {
        const Vec3 origin = FromArray(ap.origin);
        if (entry.kind == projectile_data::kProjRocket ||
            entry.kind == projectile_data::kProjPipebomb)
            return MakeVec(0.0f, 0.0f, 10.0f);
        if (entry.kind == projectile_data::kProjArrow &&
            targetClass == tf2::kClassSniper)
            return FromArray(ap.pos) - origin;
        return FromArray(ap.chest) - origin;
    }

    // Target lock state (see PickTarget). Reset whenever the controller loses
    // control of the weapon so a stale entity index can never be reused after
    // the player respawns or switches weapons.
    int g_lockedTarget = 0;
    int g_switchCandidate = 0;
    int g_switchTicks = 0;

    void ResetTargetLock()
    {
        g_lockedTarget = 0;
        g_switchCandidate = 0;
        g_switchTicks = 0;
        // Drop the smoothing state too: the next engagement must start from
        // fresh estimates, not from angles tracked before the pause.
        for (auto& t : g_tracks)
        {
            t.velValid = false;
            t.stationary = false;
            t.leadValid = false;
            t.angValid = false;
        }
    }

    // -----------------------------------------------------------------------
    // Target scoring (Aimbot.lua GetBestTarget): FOV, distance and visibility
    // are multiplied, the highest factor wins. Only that target is then run
    // through the full prediction, matching the original.
    //
    // Re-picking every tick is what made a second enemy steal the aim while
    // the view travelled to the lead point, so the first pick is locked:
    // the lock only breaks when the enemy dies / leaves a widened cone, or a
    // challenger beats it by a clear margin on several consecutive ticks.
    // -----------------------------------------------------------------------
    constexpr float kLockFovMargin   = 6.0f; // degrees past the FOV cone
    constexpr float kSwitchAdvantage = 1.6f; // challenger must be clearly better
    constexpr float kSwitchFovMargin = 3.0f; // or crosshair clearly moved onto it
    constexpr int   kSwitchTicks     = 3;

    int PickTarget(const tf2::LocalEyeState& eye, const Vec3& localOrigin,
                   const void* localEnt, float& bestFactor)
    {
        bestFactor = 0.0f;
        int best = 0;
        float lockFactor = -1.0f;
        float lockFov    = 0.0f;
        float bestFov    = 0.0f;
        const float fovLimit = std::max(g_settings.fovDeg, 0.5f);
        // Hoisted: GetLocalPlayer is a virtual engine call and this loop runs
        // for every entity slot on every tick.
        const int localIndex = tf2::GetLocalPlayer();

        for (int i = 1; i <= kMaxSlots; ++i)
        {
            if (i == localIndex)
                continue;
            void* entity = tf2::GetClientEntity(i);
            if (entity == nullptr)
                continue;
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(entity);
            // Scoring only needs the feet origin and team. The hitbox/bone
            // work inside GetPlayerAimPoint is far too expensive to run for
            // every slot here (it is only needed for the chosen target).
            int team = 0;
            if (!ReadMem<int>(base + tf2::netvars::m_iTeamNum, team) ||
                (team != tf2::kTeamRED && team != tf2::kTeamBLU) ||
                team == eye.team)
                continue;
            int health = 0;
            if (!ReadMem<int>(base + tf2::netvars::m_iHealth, health) ||
                health <= 0)
                continue;
            Vec3 target;
            if (!ReadMem<Vec3>(base + tf2::netvars::m_vecOrigin, target))
                continue;
            // Drop NaN/inf origins early instead of letting the factor
            // arithmetic silently reject them one comparison at a time.
            if (!std::isfinite(target.x) || !std::isfinite(target.y) ||
                !std::isfinite(target.z))
                continue;

            const float manhattan = std::fabs(target.x - localOrigin.x) +
                                    std::fabs(target.y - localOrigin.y) +
                                    std::fabs(target.z - localOrigin.z);

            float pitch = 0.0f, yaw = 0.0f;
            PositionAngles(localOrigin, target, pitch, yaw);
            const float fov = AngleFov(pitch, yaw, eye);
            const bool locked = g_settings.targetLock && i == g_lockedTarget;
            // The camera follows the solved lead angle when silent aim is off,
            // which can sit several degrees away from the enemy's current
            // position; the widened cone keeps the lock from dropping for that.
            const float cone = locked ? fovLimit + kLockFovMargin : fovLimit;
            if (fov > cone)
                continue;

            const float distanceFactor =
                RemapClamped(manhattan, 50.0f, 2500.0f, 1.0f, 0.09f);
            const float fovFactor = RemapClamped(fov, 0.0f, fovLimit, 1.0f,
                                                 0.7f);
            const Vec3 visFrom = localOrigin + MakeVec(0.0f, 0.0f, 75.0f);
            const Vec3 visTo   = target + MakeVec(0.0f, 0.0f, 75.0f);
            const bool visible =
                tf2::TraceVisible(F(visFrom), F(visTo), localEnt, entity);
            const float factor = fovFactor * (visible ? 1.0f : 0.5f) *
                                 distanceFactor;
            if (locked)
            {
                lockFactor = factor;
                lockFov    = fov;
            }
            if (factor > bestFactor)
            {
                bestFactor = factor;
                bestFov    = fov;
                best = i;
            }
        }

        if (!g_settings.targetLock)
        {
            g_lockedTarget = best;
            g_switchCandidate = 0;
            g_switchTicks = 0;
            return best;
        }

        // No lock yet, or the locked enemy died / left the widened cone.
        if (g_lockedTarget <= 0 || lockFactor < 0.0f)
        {
            g_lockedTarget = best;
            g_switchCandidate = 0;
            g_switchTicks = 0;
            return best;
        }

        if (best == g_lockedTarget)
        {
            g_switchCandidate = 0;
            g_switchTicks = 0;
            return g_lockedTarget;
        }

        // A challenger must be clearly better for several consecutive ticks;
        // one frame in which it is marginally closer cannot steal the lock.
        // The crosshair test matters with a wide FOV cone: there the score
        // ratio can never reach the advantage margin (the FOV factor bottoms
        // out at 0.7), so without it the aim stayed on the first enemy no
        // matter where the player looked.
        const bool crosshairMoved = bestFov + kSwitchFovMargin < lockFov;
        if (bestFactor > lockFactor * kSwitchAdvantage || crosshairMoved)
        {
            if (g_switchCandidate == best)
                ++g_switchTicks;
            else
            {
                g_switchCandidate = best;
                g_switchTicks = 1;
            }
            if (g_switchTicks >= kSwitchTicks)
            {
                g_lockedTarget = best;
                g_switchCandidate = 0;
                g_switchTicks = 0;
                return best;
            }
        }
        else
        {
            g_switchCandidate = 0;
            g_switchTicks = 0;
        }

        bestFactor = lockFactor;
        return g_lockedTarget;
    }

    // -----------------------------------------------------------------------
    // Full prediction + solve for one target (Aimbot.lua CheckProjectileTarget)
    // -----------------------------------------------------------------------
    bool ComputeAim(const projectile_data::Entry& entry, int index,
                    const esp::AimPoint& ap, const tf2::LocalEyeState& eye,
                    const Vec3& localOrigin, const void* localEnt,
                    void* targetEnt, Solution& out)
    {
        const int predTicks = std::clamp(g_settings.predTicks, 1, kMaxTicks);
        const float dt = kTickInterval;
        const float maxTime = float(predTicks) * dt;

        const Vec3 origin = FromArray(ap.origin);
        Vec3 vel = FromArray(ap.vel);
        if (!ap.hasVel)
            vel = MakeVec(0.0f, 0.0f, 0.0f);

        // Aimbot.lua: time = solution.time + latency + lerp. That extra gap is
        // the delay between the shot leaving us and the server resolving it
        // (the client's interpolation delay is already part of it). Computed
        // and smoothed below, after the per-slot track state is fetched.
        float lead = 0.0f;

        int flags = 0;
        // If the flag read itself fails, assume grounded: keeping the target
        // at its current height is far safer than free-falling it, which would
        // drag the whole aim point below the map.
        bool onGround = !tf2::GetEntityFlags(targetEnt, &flags) ||
                        (flags & kFlagOnGround) != 0;
        const float step = tf2::GetEntityStepSize(targetEnt);
        const Vec3 vStep = MakeVec(0.0f, 0.0f, step * 0.5f);

        const int targetClass = tf2::GetEntityClass(targetEnt);
        const Vec3 aimOffset = AimOffsetFor(entry, targetClass, ap);

        Track& track = g_tracks[index];
        // A respawn or teleport invalidates the prior predictions; leaving
        // them in would keep the trust factor high for a target that moved
        // hundreds of units between ticks.
        if (!track.rootValid ||
            Length(origin - FromArray(track.root)) > 256.0f)
        {
            track = Track{};
            ToArray(origin, track.root);
            track.rootValid = true;
        }

        // Velocity smoothing. The per-packet position delta carries on the
        // order of 50-150 u/s of noise, and the prediction amplifies it into
        // visible aim shake (predTicks * vel * dt). A light per-slot EMA
        // keeps the prediction steady; a target change of direction shows
        // up within ~3 ticks.
        if (ap.hasVel)
        {
            if (!track.velValid)
            {
                track.svel[0] = vel.x;
                track.svel[1] = vel.y;
                track.svel[2] = vel.z;
                track.velValid = true;
            }
            else
            {
                constexpr float kVelBlend = 0.35f;
                track.svel[0] += (vel.x - track.svel[0]) * kVelBlend;
                track.svel[1] += (vel.y - track.svel[1]) * kVelBlend;
                track.svel[2] += (vel.z - track.svel[2]) * kVelBlend;
            }
            vel = FromArray(track.svel);
        }
        else
        {
            track.velValid = false;
        }

        // Latency lead, smoothed: both inputs are tick-quantised, so the
        // raw value steps a whole tick whenever the command clock and the
        // entity's simulation time disagree in rounding phase - which at
        // 400 u/s is a visible ~6-unit jump of the aim point every other
        // tick.
        if (g_settings.leadComp && g_cmdTickTime > 0.0f)
        {
            float sim = 0.0f;
            if (tf2::GetEntitySimulationTime(targetEnt, sim))
            {
                const float raw = std::clamp(g_cmdTickTime - sim, 0.0f,
                                             kMaxLeadSeconds);
                if (!track.leadValid)
                {
                    track.slead = raw;
                    track.leadValid = true;
                }
                else
                {
                    track.slead += (raw - track.slead) * 0.3f;
                }
                lead = track.slead;
            }
        }
        else
        {
            track.leadValid = false;
        }

        Vec3 lastP = origin;
        Vec3 lastV = vel;
        // Aimbot.lua CalcStrafe: per-tick yaw delta of the enemy's velocity,
        // now fed from the smoothed estimate above so packet noise cannot
        // swing the predicted curve.
        const float strafeRate =
            g_settings.strafePredict ? UpdateStrafeRate(index, vel) : 0.0f;
        // Current turn rate applied to the predicted velocity (decays per tick).
        float rateNow = strafeRate;
        float totalHitChance = 0.0f;
        int   tickCount = 0;
        bool  found = false;
        Solution best;
        float bestChance = 0.0f;

        // A grounded target with no horizontal velocity occupies the same
        // predicted point on every tick. Solving (7 hull traces) and tracing
        // the wall up to 150 times per tick would repeat identical work; do
        // it once and let the loop only advance the tick gate.
        //
        // The speed gate carries hysteresis: the smoothed estimate hovers
        // around any fixed threshold, and a flip-flop between "frozen" and
        // "leading" prediction shakes the aim every other tick.
        const float targetSpeed = Length(vel);
        const bool stationary = onGround &&
            (track.stationary ? targetSpeed < 8.0f : targetSpeed < 4.0f);
        track.stationary = stationary;
        g_dbgTargetSpeed = targetSpeed;
        g_dbgStationary = stationary;
        Solution stationarySol;
        bool stationarySolved = false;
        if (stationary)
        {
            // Freeze the prediction completely: a residual velocity sample
            // must never slide the aim point off a target that is standing
            // still.
            lastV = MakeVec(0.0f, 0.0f, 0.0f);
            rateNow = 0.0f;

            const Vec3 fixed = origin + aimOffset;
            stationarySolved = SolveProjectile(
                FromArray(eye.eye), fixed, entry.speed, entry.gravity,
                localEnt, targetEnt, maxTime, stationarySol);
            if (!stationarySolved && g_settings.splashPrediction &&
                entry.gravity <= 0.0f && IsExplosive(entry.kind))
            {
                Vec3 splash;
                const float radius =
                    kBlastRadius * std::max(entry.splashScale, 0.1f);
                if (FindSplashPoint(FromArray(eye.eye), fixed, localEnt,
                                    targetEnt, radius,
                                    g_settings.splashAccuracy, splash))
                {
                    stationarySolved = SolveProjectile(
                        FromArray(eye.eye), splash, entry.speed, entry.gravity,
                        localEnt, targetEnt, maxTime, stationarySol);
                }
            }
        }

        for (int i = 1; i <= predTicks * 2; ++i)
        {
            // Rotate the predicted velocity in the horizontal plane by the
            // observed turn rate before advancing, so the path bends through
            // the enemy's strafe instead of continuing in a straight line.
            // The rate decays: an enemy mid-strafe usually straightens out
            // within a few ticks, and an undamped 5 deg/tick would spiral
            // 300 degrees over a full prediction.
            if (rateNow != 0.0f)
            {
                const float a = rateNow * kDeg2Rad;
                const float c = std::cos(a);
                const float s = std::sin(a);
                const float vx = lastV.x * c - lastV.y * s;
                const float vy = lastV.x * s + lastV.y * c;
                lastV.x = vx;
                lastV.y = vy;
                rateNow *= kStrafeDecay;
            }

            Vec3 pos = lastP + lastV * dt;
            Vec3 v = lastV;

            // Forward collision: stop the predicted body at the wall. A
            // stationary body cannot move into one, so the trace is skipped.
            if (!stationary)
            {
                const float wall = tf2::TraceFraction(
                    F(lastP + vStep), F(pos + vStep), kHullMins, kHullMaxs,
                    localEnt, targetEnt);
                if (wall < 1.0f)
                {
                    pos.x = lastP.x + (pos.x - lastP.x) * wall;
                    pos.y = lastP.y + (pos.y - lastP.y) * wall;
                }
            }

            // Grounded targets keep their current floor height. Pinning the
            // height is deliberate: every trace-based floor estimate carries a
            // layout/offset risk, and a single wrong tick compounds into
            // hundreds of units of downward drift over a full prediction. The
            // vertical velocity is zero while on the floor, exactly as the
            // engine treats a walking player. Airborne targets (flag cleared)
            // still arc under gravity.
            if (onGround)
            {
                pos.z = lastP.z;
                v.z = 0.0f;
            }
            else
            {
                v.z -= kSvGravity * dt;
            }

            lastP = pos;
            lastV = v;

            const Vec3 aimPoint = lastP + aimOffset;
            if (!stationary && g_pathCount < kMaxPath)
            {
                ToArray(aimPoint, g_path[g_pathCount]);
                ++g_pathCount;
            }

            if (i <= predTicks)
            {
                const int tick = predTicks - i;
                const Vec3 prior = track.priorValid[tick]
                    ? FromArray(track.prior[tick]) : aimPoint;
                ToArray(aimPoint, track.prior[tick]);
                track.priorValid[tick] = true;

                const float sample = HitChancePercent(prior, aimPoint);
                PushSample(track, sample);
                totalHitChance += sample;
                ++tickCount;
            }

            // Solve at most every second tick for moving targets: the extra
            // precision of an odd tick is below one tick of lead, and each
            // solve costs several hull traces.
            if (!found && (stationary || (i & 1) == 0))
            {
                Solution sol;
                bool solved;
                if (stationary)
                {
                    sol = stationarySol;
                    solved = stationarySolved;
                }
                else
                {
                    solved = SolveProjectile(
                        FromArray(eye.eye), aimPoint, entry.speed,
                        entry.gravity, localEnt, targetEnt, maxTime, sol);
                    if (!solved && g_settings.splashPrediction &&
                        entry.gravity <= 0.0f && IsExplosive(entry.kind))
                    {
                        Vec3 splash;
                        const float radius =
                            kBlastRadius * std::max(entry.splashScale, 0.1f);
                        if (FindSplashPoint(FromArray(eye.eye), aimPoint,
                                            localEnt, targetEnt, radius,
                                            g_settings.splashAccuracy, splash))
                        {
                            solved = SolveProjectile(
                                FromArray(eye.eye), splash, entry.speed,
                                entry.gravity, localEnt, targetEnt, maxTime,
                                sol);
                        }
                    }
                }

                if (solved)
                {
                    const int ticks = int((sol.time + lead) / dt) + 1;
                    if (ticks <= i)
                    {
                        found = true;
                        best = sol;
                        bestChance = (tickCount > 0)
                            ? totalHitChance / float(tickCount) : 0.0f;
                    }
                }
            }

            if (found)
                break; // the original stops as soon as a tick is reachable
        }

        float avgChance = 0.0f;
        if (tickCount > 0)
            avgChance = totalHitChance / float(tickCount);
        // Lua computes the average while walking, then uses the same value;
        // keeping bestChance makes the accepted solution's score explicit.
        if (found)
            avgChance = std::max(avgChance, bestChance);

        const int maxRecords = std::clamp(g_settings.accuracySamples, 1,
                                          kMaxSamples);
        const int records = std::min(track.sampleCount, maxRecords);
        const float trust = TrustFactor(records, maxRecords,
                                        g_settings.accuracyWeight);
        const float adjusted = float(std::floor(double(avgChance * trust) *
                                                100.0 + 0.5) / 100.0);
        g_hitChance = std::clamp(adjusted, 0.0f, 100.0f);

        if (!found || g_hitChance < g_settings.minHitchance)
            return false;
        if (Length(origin - localOrigin) < kMinDistance)
            return false;

        out = best;
        return true;
    }

    // Line-of-sight is only a scoring factor in the original, never a hard
    // gate: explosives are allowed to splash around a corner. CheckProjectile
    // traces the actual projectile path instead.

} // namespace

    bool HandlesCurrentWeapon()
    {
        if (!tf2::Init() || !tf2::IsInGame())
            return false;
        const int local = tf2::GetLocalPlayer();
        if (local <= 0)
            return false;
        void* player = tf2::GetClientEntity(local);
        if (player == nullptr)
            return false;
        int itemDef = 0;
        if (!tf2::GetActiveWeapon(player, &itemDef, nullptr))
            return false;
        return projectile_data::Find(itemDef) != nullptr;
    }

    // Freshness-windowed state for the renderer: a stale stamp (ticks
    // stopped, controller disengaged without an explicit reset) reads as
    // "no hint" instead of showing a dead label next to the crosshair.
    CrosshairHint GetCrosshairHint()
    {
        if (g_hintMs == 0 || GetTickCount64() - g_hintMs > 250)
            return kHintNone;
        return g_hintState;
    }

    bool OnCreateMove(void* input, int sequence, float frametime)
    {
        (void)frametime;

        if (!aim::g_settings.enabled)
        {
            if (g_fireOwned)
            {
                SetFire(false);
                g_fireOwned = false;
            }
            return false;
        }
        if (!tf2::Init() || !tf2::IsInGame())
        {
            if (g_fireOwned)
            {
                SetFire(false);
                g_fireOwned = false;
            }
            return false;
        }

        const int localIndex = tf2::GetLocalPlayer();
        if (localIndex <= 0)
            return false;
        void* localEntity = tf2::GetClientEntity(localIndex);
        if (localEntity == nullptr)
            return false;

        int itemDef = 0;
        if (!tf2::GetActiveWeapon(localEntity, &itemDef, nullptr))
            return false;
        const projectile_data::Entry* entry = projectile_data::Find(itemDef);
        if (entry == nullptr)
        {
            // Hitscan weapon: the classic aim assist owns this tick. Release
            // only a click this module pressed, so the other controllers' own
            // button state is left alone.
            if (g_fireOwned)
            {
                SetFire(false);
                g_fireOwned = false;
            }
            return false;
        }
        if (!g_fireOwned)
        {
            // The hitscan controller was paused while this weapon was held;
            // drop its synthetic button so it can press again after a switch.
            aim::ReleaseFireState();
        }
        g_fireOwned = true;

        static int s_loggedWeapon = 0;
        if (itemDef != s_loggedWeapon)
        {
            s_loggedWeapon = itemDef;
            ResetTargetLock();
            diaglog::Line("projectile: item %d speed %.0f gravity %.0f "
                          "splash %.2f", itemDef, entry->speed,
                          entry->gravity, entry->splashScale);
        }

        // From here on the projectile controller owns the command so the two
        // aim controllers can never write different angles into one tick.
        if (hooks::MenuOpen())
        {
            SetFire(false);
            ResetTargetLock();
            g_hintState = kHintNone;
            return true;
        }

        const bool keyDown =
            (GetAsyncKeyState(KeyVk(aim::g_settings.holdKey)) & 0x8000) != 0;
        if (!keyDown)
        {
            SetFire(false);
            ClearVisuals();
            ResetTargetLock();
            aim::ResetBezier();
            return true;
        }

        const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
        if (!eye.valid ||
            (eye.team != tf2::kTeamRED && eye.team != tf2::kTeamBLU))
            return true;
        if (!std::isfinite(eye.eye[0]) || !std::isfinite(eye.eye[1]) ||
            !std::isfinite(eye.eye[2]) || !std::isfinite(eye.yaw) ||
            !std::isfinite(eye.pitch))
            return true;

        esp::AimPoint self;
        if (!esp::GetPlayerAimPoint(localIndex, &self) || !self.valid)
            return true;
        const Vec3 localOrigin = FromArray(self.origin);

        g_lastActiveMs = GetTickCount64();
        // Engaged: baseline is "no usable solution" (the crosshair stays put
        // and only the trajectory line draws); upgraded to 可能/绝对 below
        // once a solution is accepted.
        g_hintState = kHintImpossible;
        g_hintMs = g_lastActiveMs;
        g_pathCount = 0;
        g_projCount = 0;
        g_haveSolution = false;

        // Clock for the latency lead: the tick this command executes on. The
        // slot is validated against `sequence`, so a shifted layout yields 0
        // and simply disables the lead instead of aiming at garbage.
        int cmdTick = 0;
        g_cmdTickTime = tf2::GetUserCmdTickCount(input, sequence, cmdTick)
            ? float(cmdTick) * kTickInterval
            : 0.0f;

        float bestFactor = 0.0f;
        const int targetIndex = PickTarget(eye, localOrigin, localEntity,
                                           bestFactor);
        if (targetIndex <= 0)
        {
            SetFire(false);
            return true;
        }

        esp::AimPoint ap;
        if (!esp::GetPlayerAimPoint(targetIndex, &ap) || !ap.valid)
        {
            SetFire(false);
            return true;
        }
        void* targetEntity = tf2::GetClientEntity(targetIndex);
        if (targetEntity == nullptr)
        {
            SetFire(false);
            return true;
        }

        // A different target invalidates that slot's visible-angle smoothing
        // so the first frame onto a new enemy starts from its exact solution.
        if (g_targetIndex != targetIndex)
            g_tracks[targetIndex].angValid = false;
        g_targetIndex = targetIndex;

        Solution sol;
        if (!ComputeAim(*entry, targetIndex, ap, eye, localOrigin,
                        localEntity, targetEntity, sol))
        {
            SetFire(false);
            return true;
        }

        // Smooth the visible solution across ticks: the raw solver output
        // steps by several degrees whenever the velocity estimate or the
        // latency lead jumps, which is exactly the jitter seen on screen.
        // Silent aim must stay exact - the command angles below are the
        // unsmoothed solution; only the camera-facing path is damped.
        float solPitch = sol.pitch;
        float solYaw   = sol.yaw;
        if (!aim::g_settings.silentAim)
        {
            Track& track = g_tracks[targetIndex];
            if (!track.angValid)
            {
                track.smPitch = sol.pitch;
                track.smYaw   = sol.yaw;
                track.angValid = true;
            }
            else
            {
                constexpr float kAimBlend = 0.4f;
                track.smPitch += (sol.pitch - track.smPitch) * kAimBlend;
                track.smYaw = WrapDelta(track.smYaw +
                    WrapDelta(sol.yaw - track.smYaw) * kAimBlend);
            }
            solPitch = track.smPitch;
            solYaw   = track.smYaw;
        }

        // Visible path: slide onto the ballistic solution along a quadratic
        // Bezier. Silent aim writes the exact solution below so the server
        // shot is never smoothed.
        float outPitch = solPitch;
        float outYaw   = solYaw;
        const bool curved =
            aim::g_settings.bezier && !aim::g_settings.silentAim;
        if (curved)
            aim::BezierStep(targetIndex, solPitch, solYaw, eye.pitch,
                            eye.yaw, NowSeconds(), outPitch, outYaw);

        // Angle left between the visible sweep and the solution. Auto fire
        // waits for it, otherwise a rocket pressed at the instant the curve
        // starts would leave toward the old view direction.
        float residual = 0.0f;
        if (curved)
        {
            float dyaw = solYaw - outYaw;
            while (dyaw > 180.0f)  dyaw -= 360.0f;
            while (dyaw < -180.0f) dyaw += 360.0f;
            const float dp = solPitch - outPitch;
            residual = std::sqrt(dyaw * dyaw + dp * dp);
        }
        const bool onTarget = !curved || residual < 1.5f;

        float angles[3] = { outPitch, outYaw, 0.0f };
        const bool wrote = tf2::WriteUserCmdAngles(input, sequence, angles);
        if (!aim::g_settings.silentAim && wrote)
            tf2::SetViewAngles(angles);

        if (!wrote)
        {
            // Without a command to patch a click would leave at the camera
            // angle, i.e. everywhere except the target.
            static bool s_loggedWrite = false;
            if (!s_loggedWrite)
            {
                s_loggedWrite = true;
                diaglog::Line("projectile: WriteUserCmdAngles failed");
            }
            SetFire(false);
            return true;
        }

        // Bow: draw to full charge before releasing. The table holds the
        // full-charge values (2600 HU/s, gravity 80); releasing early fires the
        // uncharged 1800 HU/s / gravity 400 arrow, which lands far below the
        // solved arc. Sticky launcher: release right away like the Lua script.
        const bool bow = entry->kind == projectile_data::kProjArrow;
        const bool sticky = entry->kind == projectile_data::kProjPipebomb;
        // Visibility gate for the trigger (on by default): trace the eye to
        // the target's raw aim point, ignoring both bodies, so auto fire never
        // releases a rocket into the cover the enemy just stepped behind.
        bool fireVisibleOk = true;
        if (aim::g_settings.autoFire && aim::g_settings.fireVisible)
        {
            esp::AimPoint tap;
            if (esp::GetPlayerAimPoint(targetIndex, &tap))
            {
                const float* raw =
                    aim::g_settings.bone == 0 ? tap.pos : tap.chest;
                fireVisibleOk = tf2::TraceVisible(
                    eye.eye, raw, localEntity,
                    tf2::GetClientEntity(targetIndex));
            }
            else
            {
                fireVisibleOk = false;
            }
        }
        const bool allowFire = onTarget && fireVisibleOk;

        if (aim::g_settings.autoFire && bow)
        {
            const unsigned long long nowMs = GetTickCount64();
            if (!g_chargeActive)
            {
                if (!allowFire)
                {
                    // Do not start the charge until the sweep has landed, so
                    // the full-charge release leaves toward the solution.
                    SetFire(false);
                }
                else
                {
                    g_chargeActive = true;
                    g_chargeStartMs = nowMs;
                    SetFire(true);
                }
            }
            else if (nowMs - g_chargeStartMs >= kBowChargeMs && allowFire)
            {
                SetFire(false); // full-charge release fires the arrow
            }
        }
        else if (aim::g_settings.autoFire && sticky)
        {
            if (g_chargePressed)
            {
                SetFire(false);
                g_chargePressed = false;
            }
            else if (allowFire)
            {
                SetFire(true);
                g_chargePressed = true;
            }
        }
        else
        {
            g_chargePressed = false;
            g_chargeActive = false;
            SetFire(aim::g_settings.autoFire && allowFire);
        }

        g_haveSolution = true;
        // Hit chance already passed the user's minimum (ComputeAim gated it),
        // so the crosshair is being steered: 可能, or 绝对 when the trust-
        // weighted stability is essentially perfect and the user opted in.
        g_hintState = (g_settings.absoluteHint && g_hitChance >= 99.9f)
            ? kHintAbsolute : kHintPossible;
        g_hintMs = GetTickCount64();
        // SolveProjectile guarantees count >= 1 on success; keep a defensive
        // guard so an unexpected empty solution can never index [-1].
        const int lastPos = sol.count > 0 ? sol.count - 1 : 0;
        ToArray(sol.pos[lastPos], g_hitPos);
        g_projCount = std::min(sol.count, kMaxSegments + 1);
        for (int i = 0; i < g_projCount; ++i)
            ToArray(sol.pos[i], g_projPath[i]);

        ++g_dbgCalls;
        ++g_dbgSolutions;
        const double now = NowSeconds();
        if (now - g_dbgLastLog > 2.0)
        {
            g_dbgLastLog = now;
            diaglog::Line("projectile: id %d speed %.0f grav %.0f, target %d, "
                          "hitchance %.0f%%, pitch %.1f yaw %.1f, "
                          "ticks %d/%d, calls %d sol %d, tgt %.0f u/s %s",
                          itemDef, entry->speed, entry->gravity,
                          targetIndex, g_hitChance, sol.pitch, sol.yaw,
                          g_settings.predTicks,
                          int(sol.time / kTickInterval) + 1, g_dbgCalls,
                          g_dbgSolutions, g_dbgTargetSpeed,
                          g_dbgStationary ? "(stationary)" : "");
            g_dbgCalls = 0;
            g_dbgSolutions = 0;
        }
        return true;
    }

    void Render()
    {
        ImDrawList* draw = ImGui::GetBackgroundDrawList();
        if (draw == nullptr)
            return;

        // Hit markers are fed by game events, so they work even while the
        // controller is disabled; the 1 s lifetime matches Aimbot.lua.
        CollectHitMarks();
        DrawHitMarks(draw);

        if (!aim::g_settings.enabled || hooks::MenuOpen())
            return;

        // FOV cone, only while this controller actually owns the weapon, so
        // the hit-scan circle and the projectile circle never stack.
        if (g_settings.drawFov && HandlesCurrentWeapon())
        {
            const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
            if (eye.valid)
            {
                int w = 0, h = 0;
                tf2::GetScreenSize(w, h);
                if (w > 0 && h > 0)
                {
                    const float fovDesired =
                        (eye.fov >= 10 && eye.fov <= 150)
                            ? float(eye.fov) : 90.0f;
                    const float tanV =
                        std::tan(fovDesired * 0.5f * kDeg2Rad) * 0.75f;
                    const float radius =
                        std::tan(g_settings.fovDeg * kDeg2Rad) / tanV *
                        (float(h) * 0.5f);
                    draw->AddCircle(ImVec2(w * 0.5f, h * 0.5f), radius,
                                    IM_COL32(255, 255, 255, 90), 0, 1.0f);
                }
            }
        }

        // Crosshair hint: what this controller will do with the current aim.
        // Monochrome, right of the screen centre; drawn before the path
        // early-returns so "不可能" also shows when only the line renders.
        if (g_settings.crosshairHint)
        {
            const CrosshairHint hint = GetCrosshairHint();
            if (hint != kHintNone)
            {
                int w = 0, h = 0;
                tf2::GetScreenSize(w, h);
                if (w > 0 && h > 0)
                {
                    const float u = ImGui::GetFontSize() / 13.0f;
                    const char* label = hint == kHintAbsolute ? "绝对"
                                      : hint == kHintPossible ? "可能"
                                      : "不可能";
                    const ImU32 col = hint == kHintImpossible
                        ? IM_COL32(150, 150, 150, 180)
                        : IM_COL32(255, 255, 255, 220);
                    const ImVec2 pos(w * 0.5f + 16.0f * u,
                                     h * 0.5f - 8.0f * u);
                    if (hint == kHintAbsolute)
                    {
                        // "绝对" is boxed so it stands apart from 可能.
                        const ImVec2 ts = ImGui::CalcTextSize(label);
                        const float pad = 3.0f * u;
                        draw->AddRect(
                            ImVec2(pos.x - pad, pos.y - pad),
                            ImVec2(pos.x + ts.x + pad,
                                   pos.y + ts.y + pad),
                            IM_COL32(255, 255, 255, 200), 0.0f, 0,
                            1.0f * u);
                    }
                    draw->AddText(pos, col, label);
                }
            }
        }

        if (g_pathCount < 2 && g_projCount < 2)
            return;
        if (g_lastActiveMs == 0 ||
            GetTickCount64() - g_lastActiveMs > 2500)
        {
            ClearVisuals();
            return;
        }

        // Red = low predicted stability, green = high.
        const float ratio = std::clamp(g_hitChance / 100.0f, 0.0f, 1.0f);
        const ImU32 pathColor = IM_COL32(int(255.0f * (1.0f - ratio)),
                                         int(255.0f * ratio), 0, 200);

        auto project = [](const float p[3], ImVec2& out)
        {
            tf2::Vector3 world;
            world.x = p[0];
            world.y = p[1];
            world.z = p[2];
            float sx = 0.0f, sy = 0.0f;
            if (!tf2::WorldToScreen(world, sx, sy))
                return false;
            out = ImVec2(sx, sy);
            return true;
        };

        if (g_settings.drawPath)
        {
            ImVec2 prev;
            bool havePrev = project(g_path[0], prev);
            for (int i = 1; i < g_pathCount; ++i)
            {
                ImVec2 cur;
                const bool ok = project(g_path[i], cur);
                if (havePrev && ok)
                    draw->AddLine(prev, cur, pathColor, 1.5f);
                prev = cur;
                havePrev = ok;
            }
        }

        // Projectile body: the solved arc, independent of the target
        // prediction path (Aimbot.lua VisualizeProjectile).
        if (g_settings.drawProjectile && g_projCount > 1)
        {
            ImVec2 a;
            bool haveA = project(g_projPath[0], a);
            for (int i = 1; i < g_projCount; ++i)
            {
                ImVec2 b;
                const bool ok = project(g_projPath[i], b);
                if (haveA && ok)
                    draw->AddLine(a, b, IM_COL32(80, 200, 255, 220), 1.5f);
                a = b;
                haveA = ok;
            }
        }

        if (g_haveSolution)
        {
            ImVec2 hit;
            if (project(g_hitPos, hit))
            {
                const float size = 6.0f;
                draw->AddLine(ImVec2(hit.x - size, hit.y),
                              ImVec2(hit.x + size, hit.y),
                              IM_COL32(255, 255, 255, 220), 1.5f);
                draw->AddLine(ImVec2(hit.x, hit.y - size),
                              ImVec2(hit.x, hit.y + size),
                              IM_COL32(255, 255, 255, 220), 1.5f);
                if (g_settings.drawHitchance)
                {
                    char text[32] = {};
                    std::snprintf(text, sizeof(text), "%.0f%%",
                                  g_hitChance);
                    draw->AddText(ImVec2(hit.x + 10.0f, hit.y + 6.0f),
                                  IM_COL32(255, 255, 255, 220), text);
                }
            }
        }
    }

} // namespace projectile
