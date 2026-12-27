#pragma once

namespace menu
{
    // Applies the custom dark theme to the current ImGui context. Call
    // once right after CreateContext(); the caller may ScaleAllSizes
    // afterwards.
    void ApplyTheme();

    // Draws the overlay window. *pOpen is wired to the window close button
    // and is also toggled globally with the INSERT key.
    void Render(bool* pOpen);

    // Reads %USERPROFILE%\MifiInj.cfg into the esp/aim settings. Safe to
    // call every frame; only the first call touches the disk.
    void LoadConfigOnce();

    // Releases the rail icon textures. Called from the unload path before the
    // device and the module go away.
    void ReleaseIcons();
}
