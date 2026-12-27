#include "aim.h"

#include "esp.h"
#include "hooks.h"
#include "projectile.h"
#include "tf2_sdk.h"
#include "diag_log.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "imgui.h"

// ---------------------------------------------------------------------------
// Aim assist (direct view-angle write, mouse injection as fallback).
//
// Pipeline per frame while the aim key is held:
//   1. read the local camera from netvars (raw eye angles, no smoothing -
//      the same angles the engine's input loop acts on);
//   2. walk players, keep the enemy with the smallest angular error inside
//      the FOV cone (esp::GetPlayerAimPoint provides head/chest points);
//   3. write a damped, capped fraction of the error as an ABSOLUTE view
//      angle through the engine's own SetViewAngles (resolved from the
//      dump offset only after the address is found in the live engine
//      vtable). Absolute writes make look sensitivity, zoom_sens_ratio and
//      mouse acceleration irrelevant, and the loop cannot overshoot: the
//      next frame measures its error against the angles we just wrote.
//      When that call is unavailable the controller falls back to relative
//      mouse counts with a fixed Source direction (yaw -= dx, pitch += dy)
//      and a per-axis deg-per-count magnitude learned per zoom state. No
//      calibration pulse and no learned sign: a sign learned live can be
//      inverted by the player's own mouse movement, and an inverted loop
//      accelerates away instead of converging.
// ---------------------------------------------------------------------------
namespace aim
{
    Settings g_settings;

namespace
{
    constexpr float kDeg2Rad  = 0.0174532925f;
    constexpr float kRad2Deg  = 57.2957795f;
    constexpr float kUnitsToMeters = 0.01905f; // TF2: 16 units = 1 foot

    // The view change per injected mouse count is the ONLY unknown: Source
    // input is fixed (yaw -= dx, pitch += dy), so the direction is never
    // learned. That distinction matters - a controller that also learns the
    // sign can be inverted by a single frame in which the player happens to
    // move the mouse against the injection, and an inverted loop does not
    // just miss, it drives the view away and keeps accelerating.
    // The deg/count magnitude is measured per axis and per zoom state: TF2
    // scales the look sensitivity while scoped (zoom_sens_ratio), so hipfire
    // and scope have different responses.
    constexpr int   kMaxCounts      = 160;  // final count clamp per frame
    constexpr int   kUntrustedCounts = 6;   // count clamp while still learning
    constexpr int   kTrustSamples   = 4;    // clean samples before trusting
    constexpr float kDeadzoneDeg    = 0.12f; // below this: no injection
    constexpr float kRatePerSpeed   = 90.0f; // deg/s per unit of the speed slider
    constexpr float kSmoothTau      = 0.025f; // proportional response time (s)
    // Slider top. At or above this the controller skips smoothing entirely and
    // writes the target angle directly every tick ("hard follow").
    constexpr float kHardFollowSpeed = 29.5f;
    constexpr float kTickSeconds    = 0.015f; // dt used before the first sample
    constexpr float kOvershootDamp  = 0.25f; // step scale after a sign flip
    constexpr float kFireConeDeg    = 2.0f; // auto-fire cone
    constexpr float kRespMin        = 0.008f; // plausible deg/count range
    constexpr float kRespMax        = 0.500f;
    constexpr float kLearnAlpha     = 0.25f; // sample blend per frame
    constexpr float kLearnMaxRatio  = 2.0f;  // per-sample change limit

    // [0] = hipfire, [1] = scoped. Standard Source defaults (0.022 deg/count,
    // i.e. sensitivity 1) until the player's own injections say otherwise.
    float g_yawPerCount[2]   = { 0.022f, 0.022f };
    float g_pitchPerCount[2] = { 0.022f, 0.022f };
    int   g_samples[2]       = { 0, 0 };

    int   g_lastDx = 0, g_lastDy = 0; // counts injected last frame
    int   g_refZoom = 0;              // zoom state those counts were sent in
    float g_refYaw = 0.0f, g_refPitch = 0.0f;
    float g_prevYaw = 0.0f, g_prevPitch = 0.0f; // error last frame
    bool  g_fireHeld  = false;
    bool  g_keyWasDown = false;

    // The angle we last commanded. It is the base for the next correction:
    // m_angEyeAngles is the networked copy and lags the real view by a tick,
    // so using it as the base makes a long correction recompute from an
    // unchanged value every other tick and stall.
    float g_cmdYaw   = 0.0f;
    float g_cmdPitch = 0.0f;
    bool  g_cmdValid = false;
    double g_lastActuateTime = 0.0; // QPC seconds of the previous actuation

    // Throttled diagnostics: how often the controller actually ran, how many of
    // those runs could write the command / the engine view, and the size of the
    // step it produced. This is what tells a "still choppy" report apart from a
    // "hook not installed" or "layout mismatch" one.
    int    g_dbgCalls     = 0;
    int    g_dbgCmdOk     = 0;
    int    g_dbgViewOk    = 0;
    double g_dbgLastPrint = 0.0;
    float  g_dbgLastStep  = 0.0f;
    float  g_dbgLastDtMs  = 0.0f;

    // Folds one measured deg/count into the estimate. `moved` is the frame's
    // view change expressed in the direction a POSITIVE count would push
    // (see the callers), so `moved / injected` comes out positive only when
    // the view actually moved the way the injection commanded. A frame in
    // which the player moved the mouse the other way yields a negative or
    // wildly different ratio and is dropped - believing such samples is what
    // corrupted the estimate and made the loop oscillate.
    void LearnResp(float& est, int injected, float moved, int zoom)
    {
        if (std::abs(injected) < 2)
            return;
        const float mag = moved / float(injected);
        if (!std::isfinite(mag) || mag <= 0.0f)
            return;
        const float lo = est / kLearnMaxRatio;
        const float hi = est * kLearnMaxRatio;
        // Fast while learning, slow once trusted (the remaining variation is
        // the player's own mouse motion mixed into the frame).
        const float alpha =
            g_samples[zoom] >= kTrustSamples ? 0.05f : kLearnAlpha;
        est = std::clamp(est + (std::clamp(mag, lo, hi) - est) * alpha,
                         kRespMin, kRespMax);
        ++g_samples[zoom];
    }

    float WrapDelta(float d)
    {
        while (d > 180.0f)  d -= 360.0f;
        while (d < -180.0f) d += 360.0f;
        return d;
    }

    // High-resolution clock for the rate limiter: the caller runs at tick rate
    // when the CreateMove hook is installed and at frame rate otherwise, and
    // the commanded speed has to be identical in both cases.
    double NowSeconds()
    {
        static LARGE_INTEGER freq = {};
        if (freq.QuadPart == 0)
            QueryPerformanceFrequency(&freq);
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        return double(counter.QuadPart) / double(freq.QuadPart);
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

    void SendMouse(int dx, int dy)
    {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        in.mi.dx = dx;
        in.mi.dy = dy;
        SendInput(1, &in, sizeof(in));
    }

    void SetFire(bool down)
    {
        if (g_fireHeld == down)
            return;
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        SendInput(1, &in, sizeof(in));
        g_fireHeld = down;
    }

    void DrawFovCircle(const tf2::LocalEyeState& eye)
    {
        if (!g_settings.drawFov)
            return;
        int w = 0, h = 0;
        tf2::GetScreenSize(w, h);
        if (w <= 0 || h <= 0)
            return;
        const float fovDesired =
            (eye.fov >= 10 && eye.fov <= 150) ? float(eye.fov) : 90.0f;
        const float tanV = std::tan(fovDesired * 0.5f * kDeg2Rad) * 0.75f;
        const float radius =
            std::tan(g_settings.fovDeg * kDeg2Rad) / tanV * (float(h) * 0.5f);
        if (ImDrawList* dl = ImGui::GetBackgroundDrawList())
            dl->AddCircle(ImVec2(w * 0.5f, h * 0.5f), radius,
                          IM_COL32(255, 255, 255, 90), 0, 1.0f);
    }
} // namespace

namespace
{
    struct BezierPath
    {
        bool   active = false;
        int    key    = -1;
        float  p0p = 0.0f, p0y = 0.0f; // start
        float  p1p = 0.0f, p1y = 0.0f; // control
        float  outP = 0.0f, outY = 0.0f;
        double start = 0.0;
    };
    BezierPath g_bezier;

    // Re-anchor the curve at the current output. The control point sits at the
    // chord midpoint pushed perpendicular by bezierCurve, which is what makes
    // the sweep curve instead of cutting straight across.
    void StartBezier(int key, float tp, float ty, double now)
    {
        g_bezier.active = true;
        g_bezier.key = key;
        g_bezier.p0p = g_bezier.outP;
        g_bezier.p0y = g_bezier.outY;

        const float dp = tp - g_bezier.p0p;
        const float dy = WrapDelta(ty - g_bezier.p0y);
        const float len = std::sqrt(dp * dp + dy * dy);
        float perpP = 0.0f, perpY = 0.0f;
        if (len > 0.001f)
        {
            perpP = -dy / len;
            perpY = dp / len;
        }
        const float bend =
            std::clamp(g_settings.bezierCurve, 0.0f, 1.0f) * len * 0.25f;
        g_bezier.p1p = g_bezier.p0p + dp * 0.5f + perpP * bend;
        g_bezier.p1y = g_bezier.p0y + dy * 0.5f + perpY * bend;
        g_bezier.start = now;
    }
} // namespace

void ResetBezier()
{
    g_bezier.active = false;
    g_bezier.key = -1;
}

void BezierStep(int key, float tp, float ty, float curP, float curY,
                double now, float& outP, float& outY)
{
    if (!g_bezier.active)
    {
        g_bezier.outP = curP;
        g_bezier.outY = curY;
        StartBezier(key, tp, ty, now);
    }
    else
    {
        // A new target, or a requested angle far from where the curve has
        // reached, restarts the transition from the current output.
        const float dp = tp - g_bezier.outP;
        const float dy = WrapDelta(ty - g_bezier.outY);
        if (key != g_bezier.key || std::sqrt(dp * dp + dy * dy) > 35.0f)
            StartBezier(key, tp, ty, now);
    }

    const float dur = std::clamp(g_settings.bezierTime, 0.03f, 0.6f);
    float u = float((now - g_bezier.start) / dur);
    u = std::clamp(u, 0.0f, 1.0f);
    const float iu = 1.0f - u;
    const float p2y = g_bezier.p0y + WrapDelta(ty - g_bezier.p0y);
    const float op =
        iu * iu * g_bezier.p0p + 2.0f * iu * u * g_bezier.p1p + u * u * tp;
    const float oy =
        iu * iu * g_bezier.p0y + 2.0f * iu * u * g_bezier.p1y + u * u * p2y;

    g_bezier.outP = std::clamp(op, -89.0f, 89.0f);
    float wrapped = oy;
    while (wrapped > 180.0f)  wrapped -= 360.0f;
    while (wrapped < -180.0f) wrapped += 360.0f;
    g_bezier.outY = wrapped;
    outP = g_bezier.outP;
    outY = g_bezier.outY;
}

    void ReleaseFireState()
    {
        SetFire(false);
    }

    void Track(void* input, int sequence)
    {
        if (!g_settings.enabled || hooks::MenuOpen())
        {
            SetFire(false);
            g_keyWasDown = false;
            g_lastDx = g_lastDy = 0;
            ResetBezier();
            return;
        }

        if (!tf2::Init() || !tf2::IsInGame())
        {
            SetFire(false);
            return;
        }
        const int localIndex = tf2::GetLocalPlayer();
        if (localIndex <= 0)
            return;
        const void* localEntity = tf2::GetClientEntity(localIndex);
        if (localEntity == nullptr)
            return; // passing null as the trace skip would hit our own body
        const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
        if (!eye.valid)
            return;
        if (eye.team != tf2::kTeamRED && eye.team != tf2::kTeamBLU)
            return; // pre-spawn: no usable camera yet
        // A dangling entity or a mid-transition frame can hand us NaN/garbage
        // angles. NaN poisons every comparison below (all false, so a bogus
        // target would be "selected") and lround(NaN) is undefined behaviour,
        // so gate the camera before any math.
        if (!std::isfinite(eye.eye[0]) || !std::isfinite(eye.eye[1]) ||
            !std::isfinite(eye.eye[2]) || !std::isfinite(eye.yaw) ||
            !std::isfinite(eye.pitch) || std::fabs(eye.pitch) > 89.9f)
            return;

        const bool keyDown =
            (GetAsyncKeyState(KeyVk(g_settings.holdKey)) & 0x8000) != 0;
        if (!keyDown)
        {
            SetFire(false);
            g_keyWasDown = false;
            g_lastDx = g_lastDy = 0;
            g_prevYaw = g_prevPitch = 0.0f;
            g_cmdValid = false;
            g_lastActuateTime = 0.0;
            ResetBezier();
            return;
        }
        g_keyWasDown = true;

        // ---- target selection: smallest angular error in the FOV cone ----
        int   bestIdx    = -1;
        float bestErr    = 1e9f;
        float bestYaw    = 0.0f, bestPitch = 0.0f; // absolute target angles
        for (int i = 1; i <= 64; ++i)
        {
            if (i == localIndex)
                continue;
            esp::AimPoint ap;
            if (!esp::GetPlayerAimPoint(i, &ap))
                continue;
            if (ap.team == eye.team)
                continue;

            const float* p = g_settings.bone == 0 ? ap.pos : ap.chest;
            // Lead the estimate: aim where the player should be after
            // predictTime seconds instead of at the stale snapshot position.
            float px = p[0], py = p[1], pz = p[2];
            if (g_settings.predict && ap.hasVel &&
                g_settings.predictTime > 0.0f)
            {
                px += ap.vel[0] * g_settings.predictTime;
                py += ap.vel[1] * g_settings.predictTime;
                pz += ap.vel[2] * g_settings.predictTime;
            }
            const float ddx = px - eye.eye[0];
            const float ddy = py - eye.eye[1];
            const float ddz = pz - eye.eye[2];
            const float dist =
                std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
            if (dist < 1.0f)
                continue;
            if (g_settings.maxDistance > 0.0f &&
                dist * kUnitsToMeters > g_settings.maxDistance)
                continue;

            // Never lock onto somebody behind a wall. Traced against the raw
            // aim point (not the lead position), because that is where the
            // body actually is right now.
            if (g_settings.visibleOnly)
            {
                const float* raw = g_settings.bone == 0 ? ap.pos : ap.chest;
                if (!tf2::TraceVisible(eye.eye, raw, localEntity,
                                       tf2::GetClientEntity(i)))
                    continue;
            }

            // Source angles: yaw = atan2(y, x); positive pitch = down.
            const float targetYaw =
                std::atan2(ddy, ddx) * kRad2Deg;
            const float targetPitch = -std::asin(
                std::clamp(ddz / dist, -1.0f, 1.0f)) * kRad2Deg;
            // The error is measured against the raw (un-punched) eye angles,
            // i.e. the angles the command is written with, so the shot and the
            // commanded view converge to exactly this point.
            const float eYaw   = WrapDelta(targetYaw - eye.yaw);
            const float ePitch = targetPitch - eye.pitch;
            const float err =
                std::sqrt(eYaw * eYaw + ePitch * ePitch);
            // NaN would make both comparisons below false and "win" the
            // selection, so reject non-finite aim points outright.
            if (!std::isfinite(err))
                continue;
            if (err > g_settings.fovDeg || err >= bestErr)
                continue;
            bestErr       = err;
            bestYaw       = targetYaw;
            bestPitch     = targetPitch;
            bestIdx       = i;
        }

        if (bestIdx < 0)
        {
            SetFire(false);
            g_lastDx = g_lastDy = 0;
            g_prevYaw = g_prevPitch = 0.0f;
            g_cmdValid = false;
            g_lastActuateTime = 0.0;
            ResetBezier();
            return;
        }

        // ---- response learning (current zoom state only) ----
        // A delta that spans a zoom change mixes two sensitivities, so it is
        // dropped instead of learned.
        const int zi = eye.zoomed ? 1 : 0;
        if (zi != g_refZoom)
        {
            g_lastDx = g_lastDy = 0;
            g_refZoom = zi;
        }
        else
        {
            // Convert the frame's view change into the direction the injection
            // pushed: +count lowers yaw and raises pitch.
            LearnResp(g_yawPerCount[zi], g_lastDx,
                      -WrapDelta(eye.yaw - g_refYaw), zi);
            LearnResp(g_pitchPerCount[zi], g_lastDy,
                      eye.pitch - g_refPitch, zi);
        }

        // ---- actuation: direct view write, mouse counts as fallback ----
        // The base is the angle WE last commanded, not m_angEyeAngles: the
        // networked copy lags the real view by a tick, so using it as the base
        // makes a long correction recompute the same step from an unchanged
        // value and the view only advances on every other tick. Short moves
        // stay inside the deadzone either way, which is why they looked fine.
        //
        // The step is limited in degrees per SECOND. The camera can only move
        // where a tick lands, so a fixed per-call cap of N degrees silently
        // becomes N*K degrees per tick whenever the caller runs at frame rate
        // (K = frames per tick) - a long sweep then arrives as a handful of big
        // hops while small corrections still look smooth. Scaling the step by
        // the elapsed time makes the trajectory identical at tick rate and at
        // frame rate, and keeps each individual hop small.
        const double now = NowSeconds();
        float dt = (g_lastActuateTime > 0.0)
            ? float(now - g_lastActuateTime) : kTickSeconds;
        dt = std::clamp(dt, 0.001f, 0.05f);
        g_lastActuateTime = now;

        // At the slider top the smoothing is bypassed: gain 1 and a step limit
        // of a full half-turn make the command equal the target angle.
        const bool hardFollow = g_settings.speed >= kHardFollowSpeed;
        const float maxStep = hardFollow
            ? 180.0f
            : std::max(0.02f, g_settings.speed * kRatePerSpeed * dt);
        const float gain = hardFollow
            ? 1.0f : (1.0f - std::exp(-dt / kSmoothTau));

        if (!g_cmdValid)
        {
            g_cmdYaw   = eye.yaw;
            g_cmdPitch = eye.pitch;
            g_cmdValid = true;
            g_prevYaw = g_prevPitch = 0.0f;
        }

        int dx = 0, dy = 0;
        const float errYaw   = WrapDelta(bestYaw - g_cmdYaw);
        const float errPitch = bestPitch - g_cmdPitch;

        // Visible path: a quadratic Bezier sweep toward the target instead of
        // a straight interpolation. Silent aim skips it so the command keeps
        // the exact target angle.
        const float baseYaw   = g_cmdYaw;
        const float basePitch = g_cmdPitch;
        float cmdYaw   = 0.0f;
        float cmdPitch = 0.0f;
        float wantPitch = 0.0f;
        float wantYaw   = 0.0f;
        if (g_settings.bezier && !hardFollow && !g_settings.silentAim)
        {
            BezierStep(bestIdx, bestPitch, bestYaw, basePitch, baseYaw, now,
                       wantPitch, wantYaw);
            cmdYaw   = WrapDelta(wantYaw - baseYaw);
            cmdPitch = wantPitch - basePitch;
            g_cmdPitch = wantPitch;
            g_cmdYaw   = wantYaw;
        }
        else
        {
            // Proportional response, clamped to the per-second rate so a large
            // error still travels at the same observable speed near and far.
            cmdYaw = (hardFollow || std::fabs(errYaw) > kDeadzoneDeg)
                ? std::clamp(errYaw * gain, -maxStep, maxStep) : 0.0f;
            cmdPitch = (hardFollow || std::fabs(errPitch) > kDeadzoneDeg)
                ? std::clamp(errPitch * gain, -maxStep, maxStep) : 0.0f;

            wantPitch = std::clamp(g_cmdPitch + cmdPitch, -89.0f, 89.0f);
            wantYaw   = g_cmdYaw + cmdYaw;
            while (wantYaw > 180.0f)  wantYaw -= 360.0f;
            while (wantYaw < -180.0f) wantYaw += 360.0f;
        }

        // Primary path: write into this tick's CUserCmd - exactly where the
        // engine copies the shot direction from, after it has already consumed
        // the mouse - and, unless silent aim is on, mirror it into the engine
        // view state so the camera follows on the same tick. Writing every tick
        // (even with a zero step) also keeps a nudge of the mouse from pulling
        // the view off the aim.
        float want[3] = { wantPitch, wantYaw, 0.0f };
        const bool wroteCmd  = tf2::WriteUserCmdAngles(input, sequence, want);
        // Silent aim patches only the outgoing command. Deliberately skip the
        // engine view write so the camera does not snap with the shot.
        const bool wroteView = g_settings.silentAim
            ? false : tf2::SetViewAngles(want);
        if (wroteCmd || wroteView)
        {
            g_cmdPitch = wantPitch;
            g_cmdYaw   = wantYaw;
            g_refYaw   = eye.yaw;
            g_refPitch = eye.pitch;
        }
        else if (!g_settings.silentAim)
        {
            // Fallback: relative mouse injection, used only when neither the
            // command nor the engine view could be written. The synthetic base
            // is useless here, so re-sync it from the live view next tick.
            g_cmdValid = false;
            ResetBezier();
            const float fbYaw   = WrapDelta(bestYaw - eye.yaw);
            const float fbPitch = bestPitch - eye.pitch;

            // An axis whose error flipped sign since the previous frame
            // overshot and is re-corrected with a quarter step: while the last
            // correction is still landing, re-issuing the full one is what
            // turns a single overshoot into a growing oscillation.
            const float stepYaw   = g_prevYaw * fbYaw < 0.0f
                ? std::min(gain, kOvershootDamp) : gain;
            const float stepPitch = g_prevPitch * fbPitch < 0.0f
                ? std::min(gain, kOvershootDamp) : gain;

            const float fallYaw =
                std::clamp(fbYaw * stepYaw, -maxStep, maxStep);
            const float fallPitch =
                std::clamp(fbPitch * stepPitch, -maxStep, maxStep);

            // Source input: yaw -= mouse_x, pitch += mouse_y.
            dx = int(std::lround(-fallYaw / g_yawPerCount[zi]));
            dy = int(std::lround( fallPitch / g_pitchPerCount[zi]));
            // While the deg/count estimate is still being learned, clamp the
            // COUNTS rather than the angle: the counts cap bounds the real view

            const bool trusted = g_samples[zi] >= kTrustSamples;
            const int  lim = trusted ? kMaxCounts : kUntrustedCounts;
            dx = std::clamp(dx, -lim, lim);
            dy = std::clamp(dy, -lim, lim);

            if (dx != 0 || dy != 0)
            {
                SendMouse(dx, dy);
                g_refYaw   = eye.yaw;
                g_refPitch = eye.pitch;
            }
        }
        else
        {

            g_cmdValid = false;
        }
        g_prevYaw   = errYaw;
        g_prevPitch = errPitch;
        g_lastDx = dx;
        g_lastDy = dy;


        float fireErr = bestErr;
        if (g_settings.silentAim && (wroteCmd || wroteView))
        {
            const float ry = WrapDelta(bestYaw - wantYaw);
            const float rp = bestPitch - wantPitch;
            fireErr = std::sqrt(ry * ry + rp * rp);
        }

        bool fireVisibleOk = true;
        if (g_settings.autoFire && g_settings.fireVisible)
        {
            esp::AimPoint vap;
            if (esp::GetPlayerAimPoint(bestIdx, &vap))
            {
                const float* raw = g_settings.bone == 0 ? vap.pos : vap.chest;
                fireVisibleOk = tf2::TraceVisible(
                    eye.eye, raw, localEntity, tf2::GetClientEntity(bestIdx));
            }
            else
            {
                fireVisibleOk = false;
            }
        }

        SetFire(g_settings.autoFire && fireVisibleOk &&
                fireErr < kFireConeDeg);

        ++g_dbgCalls;
        g_dbgCmdOk  += wroteCmd ? 1 : 0;
        g_dbgViewOk += wroteView ? 1 : 0;
        g_dbgLastStep = std::fabs(cmdYaw);
        g_dbgLastDtMs = dt * 1000.0f;
        if (now - g_dbgLastPrint > 2.0)
        {
            g_dbgLastPrint = now;
            diaglog::Line("aim: %d calls/2s, cmd ok %d, view ok %d, "
                          "err %.1f deg, last step %.2f deg, dt %.1f ms, "
                          "base %.1f/%.1f",
                          g_dbgCalls, g_dbgCmdOk, g_dbgViewOk, fireErr,
                          g_dbgLastStep, g_dbgLastDtMs, g_cmdPitch, g_cmdYaw);
            g_dbgCalls = g_dbgCmdOk = g_dbgViewOk = 0;
        }
    }

    // Called from the CInput::CreateMove hook: the engine has already applied
    // this tick's mouse input, so writing the commanded angle into the command
    // makes the shot and the camera use it immediately.
    void OnCreateMove(void* input, int sequence, float frametime)
    {
        (void)frametime;
        Track(input, sequence);
    }

    // Draws the FOV circle every rendered frame. Actuation lives in
    // OnCreateMove; only when the CreateMove hook could not be installed does
    // the render loop keep the aim alive (one frame late, at frame rate).
    void Render()
    {
        if (!g_settings.enabled || hooks::MenuOpen())
            return;
        if (!tf2::Init() || !tf2::IsInGame())
            return;
        const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
        if (!eye.valid)
            return;
        // One aimbot: the projectile controller draws its own cone while it
        // owns the held weapon.
        if (!projectile::HandlesCurrentWeapon())
            DrawFovCircle(eye);

        if (!hooks::CreateMoveHookActive() &&
            !projectile::HandlesCurrentWeapon())
            Track(nullptr, 0);
    }

} // namespace aim
