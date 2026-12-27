#pragma once

// Client-side extras that sit outside the ESP/aim modules: a projectile
// tracer overlay and a crit-chance HUD readout.
namespace extras
{
    struct Settings
    {
        bool  rocketLines    = false;
        bool  critIndicator  = false;
    };

    extern Settings g_settings;

    // Per-frame: draws projectile tracers and the crit readout. Runs after the
    // game's update, before the ImGui frame is submitted.
    void Render();

    // Restores transient state (projectile cache). Called when leaving a map.
    void Shutdown();
}
