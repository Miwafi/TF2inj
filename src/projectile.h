#pragma once

// ---------------------------------------------------------------------------
// Projectile aimbot - C++ port of the Lmaobox "Custom projectile Aimbot"
// (Aimbot.lua) built on TF2Inj/data/tf2_weapons.json.
//
// The weapon's item definition index is looked up in the generated table
// (weapon_data.h) to obtain its initial speed, effective gravity and splash
// scale. Each tick while the aim key is held the controller:
//   1. predicts the target's movement for PredTicks*2 ticks, integrating
//      gravity and resolving walls/ground with engine traces;
//   2. solves the ballistic arc (or straight line when gravity is 0) to every
//      predicted aim point and takes the first point the projectile reaches
//      in time;
//   3. scores the prediction stability ("hitchance") from the difference
//      between this tick's and the previous tick's predictions, weighted by a
//      logarithmic trust factor, and refuses to fire below MinHitchance;
//   4. writes the solved angles into the outgoing CUserCmd (silent) and
//      optionally mirrors them to the camera.
// Explosive weapons fall back to a splash position inside the blast radius
// when the direct path is blocked, exactly like the Lua original.
// ---------------------------------------------------------------------------
namespace projectile
{
    // Enable / auto fire / silent / aim key are shared with the hit-scan
    // controller (aim::g_settings): one switch drives whichever mode the held
    // weapon needs. Only the mode-specific numbers live here.
    struct Settings
    {
        bool  splashPrediction = true;
        // Keep the first chosen enemy until it dies, leaves the widened lock
        // cone, or another enemy is clearly better for several ticks. Without
        // this the per-tick "closest to crosshair" pick snaps to a second
        // enemy while the view travels to the lead point.
        bool  targetLock = true;
        // Extrapolate the enemy's observed turn rate (velocity yaw delta per
        // tick, clamped like lnxLib's strafe angle) instead of assuming the
        // current direction continues forever.
        bool  strafePredict = true;
        // Add the measured latency + interpolation delay to the required
        // flight time, so the lead point accounts for the server seeing the
        // shot late (matches Aimbot.lua's time + latency + lerp).
        bool  leadComp = true;
        bool  drawPath = true;
        bool  drawProjectile = true;  // solved projectile arc ("body")
        bool  drawHitMarker = true;   // 1 s box on our own player_hurt
        bool  drawFov  = true;
        bool  drawHitchance = true;

        // Crosshair hint: "可能" while a solution steers the crosshair,
        // "不可能" while only the trajectory line shows (no usable solution),
        // "绝对" when the prediction is essentially guaranteed (hitchance
        // ~100 %). absoluteHint toggles the extra "绝对" state on/off.
        bool  crosshairHint = true;
        bool  absoluteHint  = true;

        float fovDeg   = 15.0f;  // target search cone around the crosshair
        float minHitchance = 40.0f;

        int   predTicks = 77;    // ticks to look ahead (menu: 1..200)
        int   accuracySamples = 17;
        float accuracyWeight = 5.0f;
        int   splashAccuracy = 6;
        int   projectileSegments = 7;
    };

    extern Settings g_settings;

    // What the controller will do with the current aim, sampled by the
    // renderer. Fresh for ~250 ms after the last tick, kHintNone otherwise
    // (key released, menu open, weapon not a projectile).
    enum CrosshairHint
    {
        kHintNone        = 0,
        kHintImpossible  = 1, // engaged, no usable solution - line only
        kHintPossible    = 2, // solution accepted, crosshair steered
        kHintAbsolute    = 3, // accepted with ~guaranteed hitchance
    };
    CrosshairHint GetCrosshairHint();

    // Runs once per game tick from the CInput::CreateMove hook. Returns true
    // when the projectile controller owns the tick (the local weapon is a
    // projectile weapon and the feature is enabled), so the hitscan aim assist
    // must not fight over the same command.
    bool OnCreateMove(void* input, int sequence, float frametime);

    // True while the local player holds a weapon this module can aim. Ignores
    // the enable switch so the menu can show the live weapon mode.
    bool HandlesCurrentWeapon();

    // Draws the predicted player path, projectile arc, hit markers and the
    // hitchance label. Called between ImGui::NewFrame and Render.
    void Render();
}
