#pragma once

// Auto backstab: swings the active melee weapon once when a valid backstab
// window opens. The window is the same condition the game itself uses for
// the raised-hand viewmodel animation - the attacker stands in the victim's
// rear hemisphere, inside melee range, with a clear line of sight - so no
// viewmodel animation state has to be read.
namespace backstab
{
    struct Settings
    {
        bool  enabled    = false;
        float range      = 70.0f; // units, attacker -> victim origin
        float cooldown   = 0.50f; // seconds between swing attempts
    };
    extern Settings g_settings;

    struct Diag
    {
        int   stage      = 0;     // 0 idle, 1 no local/eye,
                                  // 2 no candidate, 3 no line of sight,
                                  // 4 menu open, 5 cooldown, 6 swung
        bool  canBackstab = false;// a valid target was found this tick
        bool  attacked   = false; // a swing was written this tick
        int   target     = 0;     // entity index of the chosen target
        float distance   = 0.0f;
        float dot        = 0.0f;  // victim forward . (attacker - victim)
        int   seen       = 0;     // enemies with a readable aim point this tick
        int   candidates = 0;     // enemies inside the search range this tick
        int   attacks    = 0;     // total swings since injection
    };

    // Called from the CreateMove detour right after the aimbot, so the swing
    // lands in the same CUserCmd as the view angles of this tick.
    void OnCreateMove(void* input, int sequence);
}
