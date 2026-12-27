#include "backstab.h"

#include <windows.h>

#include <cmath>

#include "diag_log.h"
#include "esp.h"
#include "hooks.h"
#include "tf2_sdk.h"

namespace backstab
{
    Settings g_settings;

namespace
{
    // Pressing the real mouse button is the only attack path both the client
    // prediction and the server agree on. Writing IN_ATTACK into the CUserCmd
    // after the engine-side CreateMove made the viewmodel swing and then snap
    // back: the client predicted an attack the server never received.
    constexpr double kClickHold = 0.06; // seconds the button stays down

    void SendLeftMouse(bool down)
    {
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        SendInput(1, &in, sizeof(in));
    }

    double NowSeconds()
    {
        static LARGE_INTEGER freq = {};
        if (freq.QuadPart == 0)
            QueryPerformanceFrequency(&freq);
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        return double(counter.QuadPart) / double(freq.QuadPart);
    }

    Diag   g_diag;
    double g_lastAttack = 0.0;
    double g_lastLog    = 0.0;
    double g_clickAt    = 0.0;
    bool   g_clickHeld  = false;
    int    g_attacks    = 0;
} // namespace

void OnCreateMove(void* input, int sequence)
{
    (void)input;
    (void)sequence;

    g_diag = Diag{};
    g_diag.attacks = g_attacks;

    const double now = NowSeconds();

    // Release the synthetic button on the next tick after it was pressed, so
    // exactly one command carries the attack.
    if (g_clickHeld && now - g_clickAt >= kClickHold)
    {
        SendLeftMouse(false);
        g_clickHeld = false;
    }

    // Every exit point tags the stage it stopped at and emits one log line
    // per two seconds, so a silent feature can be diagnosed from the log.
    auto finish = [&](int stage)
    {
        g_diag.stage = stage;
        if (now - g_lastLog > 2.0)
        {
            g_lastLog = now;
            diaglog::Line("backstab: stage %d, seen %d, cand %d, "
                          "best dot %.2f dist %.0f, target %d, swings %d",
                          stage, g_diag.seen, g_diag.candidates,
                          g_diag.dot, g_diag.distance, g_diag.target,
                          g_attacks);
        }
    };

    if (!g_settings.enabled)
    {
        finish(0);
        return;
    }
    if (hooks::MenuOpen())
    {
        // Synthetic clicks would land on the panel (and move the cursor).
        finish(4);
        return;
    }

    const int localIndex = tf2::GetLocalPlayer();
    void* local = localIndex > 0 ? tf2::GetClientEntity(localIndex)
                                 : nullptr;
    const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
    if (!tf2::IsInGame() || local == nullptr || !eye.valid)
    {
        finish(1);
        return;
    }

    // Knife range is measured origin -> origin; the eye sits ~64 units up,
    // so using the eye here would shrink the usable window noticeably.
    esp::AimPoint self;
    if (!esp::GetPlayerAimPoint(localIndex, &self) || !self.valid)
    {
        finish(1);
        return;
    }

    const float range = g_settings.range > 1.0f ? g_settings.range : 1.0f;
    const float rangeSq = range * range;

    int   bestIndex   = 0;
    float bestDistSq  = rangeSq;
    float bestDot     = 0.0f;
    float bestDist    = 0.0f;
    void* bestEntity  = nullptr;
    esp::AimPoint best;

    // Closest rejected target, kept for the diagnostics log.
    float nearDot = 0.0f;
    float nearDist = 0.0f;
    bool  haveNear = false;

    // Engine vfunc 16 (GetMaxClients) faults on x64 TF2 - ESP walks the same
    // hard 64-slot cap, and reading non-players is filtered out per entity.
    constexpr int kMaxPlayers = 64;
    for (int i = 1; i <= kMaxPlayers; ++i)
    {
        if (i == localIndex)
            continue;
        esp::AimPoint ap;
        if (!esp::GetPlayerAimPoint(i, &ap) || !ap.valid)
            continue;
        if (ap.team == eye.team)
            continue;
        // Skip targets whose coordinates came back as NaN/inf: every range
        // comparison below is false for NaN, which would otherwise let an
        // invalid snapshot win as "best".
        if (!std::isfinite(ap.origin[0]) || !std::isfinite(ap.origin[1]) ||
            !std::isfinite(ap.origin[2]))
            continue;
        ++g_diag.seen;

        const float dx = ap.origin[0] - self.origin[0];
        const float dy = ap.origin[1] - self.origin[1];
        const float dz = ap.origin[2] - self.origin[2];
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq > rangeSq)
            continue;
        ++g_diag.candidates;

        // Victim facing comes from the networked eye angles. The game's own
        // backstab test is "attacker inside the victim's rear hemisphere",
        // i.e. dot(forward, attacker - victim) < 0 - the same test that
        // raises the knife viewmodel.
        const int victimIndex = i;
        void* victim = tf2::GetClientEntity(victimIndex);
        float victimPitch = 0.0f, victimYaw = 0.0f;
        if (!tf2::GetEntityEyeAngles(victim, victimPitch, victimYaw))
            continue;
        const float rad = victimYaw * 0.01745329252f;
        const float fx = std::cos(rad);
        const float fy = std::sin(rad);
        const float tx = self.origin[0] - ap.origin[0];
        const float ty = self.origin[1] - ap.origin[1];
        const float len = std::sqrt(tx * tx + ty * ty);
        if (len < 1.0f)
            continue;
        const float dot = (fx * tx + fy * ty) / len;

        if (!haveNear || dot < nearDot)
        {
            haveNear = true;
            nearDot  = dot;
            nearDist = std::sqrt(distSq);
        }
        if (dot >= 0.0f)
            continue;
        if (distSq > bestDistSq)
            continue;

        bestDistSq = distSq;
        bestDist   = std::sqrt(distSq);
        bestDot    = dot;
        bestIndex  = victimIndex;
        bestEntity = victim;
        best       = ap;
    }

    g_diag.dot      = haveNear ? nearDot : 0.0f;
    g_diag.distance = haveNear ? nearDist : 0.0f;

    if (bestIndex == 0 || bestEntity == nullptr)
    {
        finish(2);
        return;
    }
    if (!tf2::TraceVisible(eye.eye, best.chest, local, bestEntity))
    {
        g_diag.target = bestIndex;
        finish(3);
        return;
    }

    g_diag.canBackstab = true;
    g_diag.target      = bestIndex;
    g_diag.distance    = bestDist;
    g_diag.dot         = bestDot;

    if (now - g_lastAttack < g_settings.cooldown)
    {
        finish(5);
        return;
    }

    SendLeftMouse(true);
    g_clickHeld  = true;
    g_clickAt    = now;
    g_lastAttack = now;
    ++g_attacks;
    g_diag.attacked = true;
    g_diag.attacks  = g_attacks;
    finish(6);
}

} // namespace backstab
