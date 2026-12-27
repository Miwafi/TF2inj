#pragma once

#include <cstddef>

// Central render-pipeline bus.
//
// Every on-screen feature (ESP, aim visuals, projectile overlays, extras,
// the menu) is a *subscriber* that registers a draw callback on a layer.
// The bus owns the frame order and the SEH stage markers; hooks.cpp only
// feeds the bus one call per EndScene frame and no longer knows about the
// individual feature modules. esp.cpp is just one subscriber among several
// - the pipeline is not built around it.
//
// Layout per frame (inside the caller's ImGui NewFrame .. Render window):
//   kLayerPrepare  one-shot config bootstrap (menu::LoadConfigOnce)
//   kLayerWorld    world-space overlays (ESP boxes, radar, ...)
//   kLayerScreen   screen-space visuals (aim FOV, projectile path, ...)
//   kLayerOverlay  auxiliary HUD (extras crit/rocket lines)
//   kLayerMenu     the ImGui menu window, always drawn last
namespace render
{
    // Draw ordering. Subscribers in the same layer keep registration order.
    enum Layer
    {
        kLayerPrepare = 0,
        kLayerWorld   = 100,
        kLayerScreen  = 200,
        kLayerOverlay = 300,
        kLayerMenu    = 400,
    };

    using DrawFn = void (*)();

    // Registers a draw callback. `stage` is a hooks::RenderStage value used
    // for SEH fault attribution (0 leaves the current stage untouched).
    // Returns a handle id (>= 0), or -1 when the bus is full / fn is null.
    // Call from the render thread (Init time), not from inside Run().
    int Subscribe(int layer, DrawFn fn, int stage = 0);

    // Removes a subscriber previously returned by Subscribe. Idempotent.
    bool Unsubscribe(int id);

    // Number of active subscribers (diagnostics).
    int Count();

    // Registers the builtin pipeline (config bootstrap + esp / aim /
    // projectile / extras / menu). Idempotent: repeated calls do nothing.
    void Init();

    // Dispatches one frame: runs every subscriber in layer order, tagging
    // each with its stage. Must be called between ImGui::NewFrame() and
    // ImGui::Render(), on the render thread.
    void Run();
}
