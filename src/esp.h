#pragma once

#include "imgui.h"

// Player ESP for TF2 (Source 1). Drawn onto ImGui's background draw list
// every EndScene frame. Players are the entities 1..64 (hard cap); their
// data comes from the netvars in output/client_dll.hpp via tf2_sdk.h.
namespace esp
{
    // Accent color source.
    enum ColorMode
    {
        kColorStatic  = 0, // user picked color / team colors
        kColorHealth  = 1, // green -> red with remaining health
        kColorRainbow = 2, // animated hue cycle
    };

    // Where the snapline attaches to the screen edge.
    enum SnapOrigin
    {
        kSnapBottom = 0,
        kSnapCenter = 1,
        kSnapTop    = 2,
    };

    struct Settings
    {
        bool  enabled      = true;
        int   colorMode    = kColorStatic;
        bool  name         = true;
        bool  healthBar    = true;
        bool  classText    = true;  // TF2 class label under the model
        bool  distanceText = true;
        bool  headRing     = false; // ring around the approximate head position
        bool  skeleton     = false; // draw the player's bone graph
        bool  hitboxes     = false; // draw every studio hitbox as a 3D box
        // Suppresses CHudScope::Paint, the panel that draws the sniper scope
        // black mask. Only the overlay is removed; the rest of the HUD keeps
        // drawing. The scope reticle goes with it, so a simple crosshair is
        // drawn on screen while zoomed.
        bool  noScopeBorder = false;
        bool  snapline     = false;
        int   snapOrigin   = kSnapBottom;
        bool  teammates    = false; // draw teammates as well as enemies
        bool  teamColors   = true;  // RED/BLU palette instead of accentColor
        float maxDistance  = 0.0f;  // meters, 0 = unlimited
        bool  watermark    = true;  // top-centre "Project Mifi" logo
        bool  notifications = true; // enemy Spy behind warning toast
        bool  prediction   = true;  // feet line towards the predicted position
        float predictTime  = 0.20f; // seconds of movement to look ahead
        bool  visibleOnly  = false; // trace line of sight, hide occluded players
        bool  radar        = true;  // 2D radar in the bottom-left corner
        float radarSize    = 180.0f;// panel size in logical pixels
        float radarRange   = 2000.0f;// world units from the centre to the rim
        bool  radarRotate  = true;  // rotate with the local view yaw
        bool  spectators   = true;  // list players currently spectating us

        // Default accents follow the menu's gamma-proof endpoints: pure white
        // geometry on anything, with colour left to the team palette.
        ImVec4 accentColor = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        ImVec4 snapColor = ImVec4(1.00f, 1.00f, 1.00f, 0.55f);

        // Skybox / world fog recolour (writes documented netvars only).
        bool  skyTint   = false;
        ImVec4 skyColor = ImVec4(0.55f, 0.72f, 1.00f, 1.00f);
        bool  fogTint   = false;
        ImVec4 fogColor = ImVec4(0.55f, 0.68f, 0.85f, 1.00f);

        // Camera fov override, re-applied every frame.
        bool  fovOverride = false;
        float fovValue    = 90.0f;
    };

    extern Settings g_settings;

    struct Diag
    {
        bool sdkReady    = false; // engine + entity list resolved
        bool inGame      = false;
        bool matrixOk    = false;
        int  maxClients  = 0;
        int  localIndex  = -1;
        int  localTeam   = 0;
        int  playersSeen = 0;     // alive players found this frame
        int  playersDrawn = 0;
        int  lastError   = 0;     // 0 ok, 1 no sdk, 2 not in game,
                                  // 3 no local player, 4 no view matrix
    };

    // Aim point for one player entity (used by aim.cpp): head and chest
    // positions in world space (per-class / crouch aware via the collision
    // box), plus team + health for filtering.
    struct AimPoint
    {
        bool  valid = false;
        float pos[3]   = {}; // head aim point
        float chest[3] = {}; // chest aim point
        float origin[3] = {}; // feet origin, for distance / backstab checks
        float vel[3]   = {}; // estimated velocity (units/s), zero if unknown
        bool  hasVel   = false;
        int   team   = 0;
        int   health = 0;
    };
    // Reads one entity slot; false for non-players, dead or garbage data.
    bool GetPlayerAimPoint(int index, AimPoint* out);

    // Must be called between ImGui::NewFrame() and ImGui::Render().
    void Render();

    // Puts the skybox/fog netvars back to their original values. Called when
    // the tint is disabled and before the DLL frees itself.
    void RestoreWorldTint();

    // Restores the camera fov captured when the override first ran.
    void RestoreFov();
}
