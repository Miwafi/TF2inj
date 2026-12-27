#pragma once

// Mouse-driven aim assist: picks the enemy with the smallest angular error
// inside a configurable FOV cone and steers the view, preferring absolute
// view-angle writes through the engine's own SetViewAngles (dump-resolved and
// vtable-verified, so sensitivity and zoom scaling do not apply) and falling
// back to injected relative mouse counts when that path is unavailable.
namespace aim
{
    struct Settings
    {
        bool  enabled  = false;
        bool  autoFire = false;
        // Write the aimed angles only into the outgoing CUserCmd and leave the
        // camera alone: the server sees the snap, the player does not.
        // Requires the CreateMove hook; with no command to patch it does
        // nothing instead of falling back to moving the view.
        bool  silentAim = false;
        bool  drawFov  = true;
        int   holdKey  = 0;       // index into the menu key list (0 = ALT)
        int   bone     = 0;       // 0 = head, 1 = chest
        float fovDeg   = 5.0f;    // target search cone around the crosshair
        float speed    = 8.0f;    // tracking convergence per second
        float maxDistance = 0.0f; // meters, 0 = unlimited
        bool  predict  = true;    // lead the target's movement
        float predictTime = 0.15f;// seconds of movement to lead
        bool  visibleOnly = true; // ignore targets without line of sight
        bool  fireVisible = true; // auto fire only when the target is visible
        bool  bezier      = true; // curve the visible aim path
        float bezierCurve = 0.35f;// 0 = straight, 1 = strong arc
        float bezierTime  = 0.15f;// seconds to slide onto the target
    };

    extern Settings g_settings;

    // Quadratic Bezier transition shared by both aim controllers. It turns a
    // flick into a curved sweep: the control point is pushed perpendicular to
    // the start->target chord by bezierCurve, and the curve re-anchors from the
    // current output when the target changes or the request jumps. Angles are
    // degrees; callers use it only on the visible (non-silent) path.
    void BezierStep(int key, float targetPitch, float targetYaw,
                    float currentPitch, float currentYaw, double now,
                    float& outPitch, float& outYaw);
    void ResetBezier();

    // Runs once per game tick from the CInput::CreateMove hook. `input` is the
    // CInput* and `sequence` the command number the engine just built, so the
    // commanded angle lands in the same command the shot is fired from.
    void OnCreateMove(void* input, int sequence, float frametime);

    // Releases the synthetic mouse-down state (if any) without touching the
    // target. Another controller that takes over the tick calls this so a
    // stale "button held" flag cannot suppress a later auto-fire press.
    void ReleaseFireState();

    // Must run between ImGui NewFrame and Render (uses the background draw
    // list for the FOV circle). Called from the hooks render block.
    void Render();
}
