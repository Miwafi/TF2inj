#include "menu.h"

#include <windows.h>
#include <d3d9.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "esp.h"
#include "aim.h"
#include "backstab.h"
#include "projectile.h"
#include "extras.h"
#include "hooks.h"
#include "diag_log.h"
#include "marked.h"
#include "tf2_sdk.h"
#include "imgui.h"

#pragma comment(lib, "windowscodecs.lib")

namespace menu
{
    // Intended (pre-gamma) style colours, captured by ApplyTheme.
    ImVec4 g_styleTarget[ImGuiCol_COUNT] = {};

    // -------------------------------------------------------------------
    // Theme: monochrome - pure black backgrounds, white text. Hover /
    // active states keep very dark greys so interaction feedback stays
    // visible; black itself is unaffected by the gamma ramp, so the
    // background really displays as #000000.
    // -------------------------------------------------------------------
    void ApplyTheme()
    {
        ImGuiStyle& st = ImGui::GetStyle();

        // ---- Metrics: squared-off panels, compact spacing. ----
        st.WindowPadding     = ImVec2(8.0f, 8.0f);
        st.FramePadding      = ImVec2(8.0f, 5.0f);
        st.CellPadding       = ImVec2(5.0f, 3.0f);
        st.ItemSpacing       = ImVec2(8.0f, 7.0f);
        st.ItemInnerSpacing  = ImVec2(8.0f, 6.0f);
        st.TouchExtraPadding = ImVec2(0.0f, 0.0f);
        st.IndentSpacing     = 18.0f;
        st.ScrollbarSize     = 11.0f;
        st.GrabMinSize       = 12.0f;

        st.WindowBorderSize  = 1.0f;
        st.ChildBorderSize   = 1.0f;
        st.PopupBorderSize   = 1.0f;
        st.FrameBorderSize   = 0.0f;
        st.TabBorderSize     = 0.0f;
        st.WindowRounding    = 0.0f;
        st.ChildRounding     = 0.0f;
        st.FrameRounding     = 0.0f;
        st.PopupRounding     = 0.0f;
        st.ScrollbarRounding = 0.0f;
        st.GrabRounding      = 0.0f;
        st.TabRounding       = 0.0f;

        // Lmaobox title bar text sits centred in a 20px blue strip.
        st.WindowTitleAlign  = ImVec2(0.5f, 0.5f);
        st.ButtonTextAlign   = ImVec2(0.5f, 0.5f);
        st.SeparatorTextBorderSize = 2.0f;
        st.SeparatorTextAlign = ImVec2(0.0f, 0.5f);
        st.SeparatorTextPadding = ImVec2(6.0f, 4.0f);

        // Highlight / interaction colour: white instead of the old blue.
        const ImVec4 accent    = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        const ImVec4 accentDim = ImVec4(1.000f, 1.000f, 1.000f, 0.55f);

        ImVec4* c = st.Colors;
        auto set = [&](ImGuiCol idx, float r, float g, float b,
                       float a = 1.0f)
        {
            c[idx] = ImVec4(r, g, b, a);
        };
        auto setv = [&](ImGuiCol idx, const ImVec4& v) { c[idx] = v; };

        set(ImGuiCol_Text,                  1.000f, 1.000f, 1.000f);
        set(ImGuiCol_TextDisabled,          0.630f, 0.630f, 0.630f);
        set(ImGuiCol_WindowBg,              0.000f, 0.000f, 0.000f, 1.000f);
        set(ImGuiCol_ChildBg,               0.000f, 0.000f, 0.000f, 1.000f);
        set(ImGuiCol_PopupBg,               0.000f, 0.000f, 0.000f, 1.000f);
        set(ImGuiCol_Border,                1.000f, 1.000f, 1.000f, 1.000f);
        set(ImGuiCol_BorderShadow,          0.0f, 0.0f, 0.0f, 0.0f);
        set(ImGuiCol_FrameBg,               0.000f, 0.000f, 0.000f);
        set(ImGuiCol_FrameBgHovered,        0.100f, 0.100f, 0.100f);
        set(ImGuiCol_FrameBgActive,         0.180f, 0.180f, 0.180f);
        setv(ImGuiCol_TitleBg,              ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        setv(ImGuiCol_TitleBgActive,        ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        set(ImGuiCol_TitleBgCollapsed,      0.0f, 0.0f, 0.0f, 0.80f);
        set(ImGuiCol_MenuBarBg,             0.000f, 0.000f, 0.000f);
        set(ImGuiCol_ScrollbarBg,           0.0f, 0.0f, 0.0f, 0.0f);
        set(ImGuiCol_ScrollbarGrab,         0.400f, 0.400f, 0.400f, 0.90f);
        set(ImGuiCol_ScrollbarGrabHovered,  0.550f, 0.550f, 0.550f, 0.95f);
        set(ImGuiCol_ScrollbarGrabActive,   0.700f, 0.700f, 0.700f, 1.00f);
        // Checkbox mark: white, like every other glyph.
        setv(ImGuiCol_CheckMark,            ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        set(ImGuiCol_CheckboxSelectedBg,    0.180f, 0.180f, 0.180f, 0.90f);
        set(ImGuiCol_SliderGrab,            1.000f, 1.000f, 1.000f, 0.55f);
        setv(ImGuiCol_SliderGrabActive,     ImVec4(1.000f, 1.000f, 1.000f, 1.0f));
        set(ImGuiCol_Button,                0.000f, 0.000f, 0.000f);
        set(ImGuiCol_ButtonHovered,         0.100f, 0.100f, 0.100f);
        set(ImGuiCol_ButtonActive,          0.180f, 0.180f, 0.180f);
        set(ImGuiCol_Header,                0.000f, 0.000f, 0.000f, 0.90f);
        set(ImGuiCol_HeaderHovered,         0.100f, 0.100f, 0.100f, 0.95f);
        set(ImGuiCol_HeaderActive,          0.180f, 0.180f, 0.180f, 1.00f);
        set(ImGuiCol_Separator,             0.400f, 0.400f, 0.400f);
        c[ImGuiCol_SeparatorHovered] = ImVec4(accent.x, accent.y, accent.z, 0.75f);
        setv(ImGuiCol_SeparatorActive,      accent);
        c[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.20f);
        c[ImGuiCol_ResizeGripHovered] = ImVec4(
            accent.x, accent.y, accent.z, 0.60f);
        setv(ImGuiCol_ResizeGripActive,     accent);
        set(ImGuiCol_Tab,                   0.000f, 0.000f, 0.000f);
        set(ImGuiCol_TabHovered,            0.100f, 0.100f, 0.100f);
        set(ImGuiCol_TabSelected,           0.180f, 0.180f, 0.180f);
        setv(ImGuiCol_TabSelectedOverline,  accent);
        set(ImGuiCol_TabDimmed,             0.000f, 0.000f, 0.000f);
        set(ImGuiCol_TabDimmedSelected,     0.100f, 0.100f, 0.100f);
        setv(ImGuiCol_TabDimmedSelectedOverline, accentDim);
        c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.35f);
        c[ImGuiCol_DragDropTarget] = ImVec4(accent.x, accent.y, accent.z, 0.90f);
        c[ImGuiCol_NavCursor]      = ImVec4(accent.x, accent.y, accent.z, 0.80f);
        set(ImGuiCol_ModalWindowDimBg,      0.0f, 0.0f, 0.0f, 0.30f);
        set(ImGuiCol_TableHeaderBg,         0.000f, 0.000f, 0.000f);
        set(ImGuiCol_TableBorderStrong,     0.500f, 0.500f, 0.500f);
        set(ImGuiCol_TableBorderLight,      0.250f, 0.250f, 0.250f, 0.45f);
        set(ImGuiCol_TableRowBg,            0.0f, 0.0f, 0.0f, 0.0f);
        set(ImGuiCol_TableRowBgAlt,         0.0f, 0.0f, 0.0f, 0.0f);

        // Snapshot the intended colours: TF2 feeds the whole presented frame
        // (this overlay included) through its gamma/brightness ramp, so the
        // raw values above never reach the display untouched. Render()
        // re-derives the active style from this snapshot every frame by
        // inverse-mapping it through the device ramp (ApplyGammaCompensation).
        static bool snap = false;
        if (!snap)
        {
            snap = true;
            for (int i = 0; i < ImGuiCol_COUNT; ++i)
                g_styleTarget[i] = c[i];
        }
    }

namespace
{
    enum UiLanguage { kLangEnglish = 0, kLangChinese = 1 };
    int g_lang = kLangEnglish;

    const char* Tr(const char* en, const char* zh)
    {
        return g_lang == kLangChinese ? zh : en;
    }

    // ---- Settings pane layout --------------------------------------------
    // One shared grid: every row is a label on the left and a control in the
    // same column on the right. Sections are the only indentation level; the
    // page's own padding is the outer margin, so nothing is double-indented.
    struct PaneMetrics
    {
        float u      = 1.0f;
        float labelW = 176.0f;
        float ctrlW  = 200.0f;
    };

    PaneMetrics Pane()
    {
        PaneMetrics m;
        m.u = ImGui::GetFontSize() / 13.0f;
        m.labelW = 176.0f * m.u;
        m.ctrlW = 200.0f * m.u;
        return m;
    }

    void PaneSection(const char* en, const char* zh)
    {
        ImGui::Spacing();
        ImGui::SeparatorText(Tr(en, zh));
    }

    void PaneLabel(const char* text, const PaneMetrics& m)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(m.labelW);
    }

    void PaneCombo(const char* id, const char* label, int* value,
                   const char* const items[], int count,
                   const PaneMetrics& m)
    {
        PaneLabel(label, m);
        ImGui::SetNextItemWidth(m.ctrlW);
        ImGui::Combo(id, value, items, count);
    }

    void PaneSlider(const char* id, const char* label, float* value,
                    float min, float max, const char* fmt,
                    const PaneMetrics& m)
    {
        PaneLabel(label, m);
        ImGui::SetNextItemWidth(m.ctrlW);
        ImGui::SliderFloat(id, value, min, max, fmt);
    }

    void PaneSliderInt(const char* id, const char* label, int* value,
                       int min, int max, const char* fmt,
                       const PaneMetrics& m)
    {
        PaneLabel(label, m);
        ImGui::SetNextItemWidth(m.ctrlW);
        ImGui::SliderInt(id, value, min, max, fmt);
    }

    void PaneColor(const char* id, const char* label, float* color,
                   bool alpha, const PaneMetrics& m)
    {
        PaneLabel(label, m);
        ImGui::ColorEdit4(id, color,
                          (alpha ? ImGuiColorEditFlags_AlphaBar
                                 : ImGuiColorEditFlags_NoAlpha) |
                              ImGuiColorEditFlags_NoInputs |
                              ImGuiColorEditFlags_NoLabel);
    }

    // Two checkboxes sharing one row, aligned to a fixed second column.
    void CheckboxPair(const char* a, bool* va, const char* b, bool* vb)
    {
        const float startX = ImGui::GetCursorPosX();
        const float half = ImGui::GetContentRegionAvail().x * 0.5f;
        ImGui::Checkbox(a, va);
        ImGui::SameLine(startX + half);
        ImGui::Checkbox(b, vb);
    }

    void TabEsp()
    {
        esp::Settings& s = esp::g_settings;
        const PaneMetrics m = Pane();

        PaneSection("General", "常规");
        ImGui::Checkbox(Tr("Enable ESP", "启用 ESP"), &s.enabled);

        ImGui::BeginDisabled(!s.enabled);

        PaneSection("Color", "颜色");
        const char* modeNames[] = { Tr("Static", "固定"), Tr("Health", "血量"),
                                    Tr("Rainbow", "彩虹") };
        PaneCombo("##colorMode", Tr("Accent color", "主色"), &s.colorMode,
                  modeNames, 3, m);
        ImGui::Checkbox(Tr("TF2 team colors", "TF2 队伍颜色"),
                        &s.teamColors);
        ImGui::BeginDisabled(s.teamColors || s.colorMode != esp::kColorStatic);
        PaneColor("##accentColor", Tr("Custom color", "自定义颜色"),
                  &s.accentColor.x, true, m);
        ImGui::EndDisabled();

        PaneSection("Player", "玩家");
        CheckboxPair(Tr("Player name", "玩家名称"), &s.name,
                     Tr("Distance", "距离"), &s.distanceText);
        ImGui::Checkbox(Tr("Health bar", "血条"), &s.healthBar);
        CheckboxPair(Tr("Class text", "职业文本"), &s.classText,
                     Tr("Head ring", "头部圆环"), &s.headRing);
        CheckboxPair(Tr("Skeleton", "骨骼"), &s.skeleton,
                     Tr("Hitboxes", "碰撞箱"), &s.hitboxes);

        PaneSection("Snapline", "连线");
        ImGui::Checkbox(Tr("Enable snapline", "启用连线"), &s.snapline);
        ImGui::BeginDisabled(!s.snapline);
        const char* snapNames[] = { Tr("Bottom edge", "屏幕底部"),
                                    Tr("Screen center", "屏幕中心"),
                                    Tr("Top edge", "屏幕顶部") };
        PaneCombo("##snapOrigin", Tr("Anchor", "起点"), &s.snapOrigin,
                  snapNames, 3, m);
        PaneColor("##snapColor", Tr("Color", "颜色"), &s.snapColor.x, true, m);
        ImGui::EndDisabled();

        PaneSection("Prediction", "预测");
        ImGui::Checkbox(Tr("Movement prediction", "移动预测"), &s.prediction);
        ImGui::BeginDisabled(!s.prediction);
        PaneSlider("##predictTime", Tr("Predict ahead (s)", "预测提前量（秒）"),
                   &s.predictTime, 0.0f, 0.60f, "%.2f", m);
        ImGui::EndDisabled();

        PaneSection("Radar", "雷达");
        ImGui::Checkbox(Tr("Enable radar", "启用雷达"), &s.radar);
        ImGui::BeginDisabled(!s.radar);
        PaneSlider("##radarSize", Tr("Size (px)", "尺寸（像素）"),
                   &s.radarSize, 100.0f, 320.0f, "%.0f", m);
        PaneSlider("##radarRange", Tr("Range (units)", "范围（单位）"),
                   &s.radarRange, 500.0f, 5000.0f, "%.0f", m);
        ImGui::Checkbox(Tr("Rotate with view", "随视角旋转"), &s.radarRotate);
        ImGui::EndDisabled();

        PaneSection("Spectators", "观战");
        ImGui::Checkbox(Tr("Spectator list", "观战列表"), &s.spectators);

        PaneSection("Filters", "过滤");
        CheckboxPair(Tr("Show teammates", "显示队友"), &s.teammates,
                     Tr("Only visible", "仅可见"), &s.visibleOnly);
        PaneSlider("##maxDistance", Tr("Max distance (m)", "最大距离（米）"),
                   &s.maxDistance, 0.0f, 100.0f, "%.0f", m);
        if (s.maxDistance < 1.0f)
            s.maxDistance = 0.0f;

        ImGui::EndDisabled();
    }

    void TabVisual()
    {
        esp::Settings& s = esp::g_settings;
        const PaneMetrics m = Pane();

        // Scope border and world tint do not depend on ESP drawing, so they
        // stay usable while the overlay itself is off.
        PaneSection("Camera", "视角");
        ImGui::Checkbox(Tr("No scope border", "开镜无黑框"), &s.noScopeBorder);
        ImGui::Checkbox(Tr("FOV override", "FOV 调节"), &s.fovOverride);
        ImGui::BeginDisabled(!s.fovOverride);
        PaneSlider("##fovValue", Tr("FOV (deg)", "视场角（度）"),
                   &s.fovValue, 60.0f, 140.0f, "%.0f", m);
        ImGui::EndDisabled();

        PaneSection("World", "环境");
        ImGui::Checkbox(Tr("Sky tint", "天空盒染色"), &s.skyTint);
        ImGui::BeginDisabled(!s.skyTint);
        PaneColor("##skyColor", Tr("Sky color", "天空颜色"), &s.skyColor.x,
                  false, m);
        ImGui::EndDisabled();
        ImGui::Checkbox(Tr("Fog tint", "环境雾染色"), &s.fogTint);
        ImGui::BeginDisabled(!s.fogTint);
        PaneColor("##fogColor", Tr("Fog color", "雾颜色"), &s.fogColor.x,
                  false, m);
        ImGui::EndDisabled();

        aim::Settings& aimS = aim::g_settings;
        projectile::Settings& ps = projectile::g_settings;
        PaneSection("Aim visuals", "自瞄视觉");
        ImGui::Checkbox(Tr("Draw FOV circle", "绘制视场圆圈"),
                        &aimS.drawFov);
        ImGui::Checkbox(Tr("Draw FOV circle##projFov",
                           "绘制视场圆圈##projFov"), &ps.drawFov);
        ImGui::Checkbox(Tr("Draw predicted path", "绘制预判轨迹"),
                        &ps.drawPath);
        ImGui::Checkbox(Tr("Draw projectile body", "绘制弹丸本体"),
                        &ps.drawProjectile);
        ImGui::Checkbox(Tr("Draw hit marker", "显示命中点标记"),
                        &ps.drawHitMarker);
        ImGui::Checkbox(Tr("Draw hitchance", "显示命中率"),
                        &ps.drawHitchance);

        extras::Settings& xs = extras::g_settings;
        PaneSection("Overlays", "叠加");
        ImGui::Checkbox(Tr("Projectile lines", "抛射物轨迹线"),
                        &xs.rocketLines);
        ImGui::Checkbox(Tr("Crit indicator", "暴击指示"),
                        &xs.critIndicator);
    }

    void TabTrigger()
    {
        aim::Settings& s = aim::g_settings;

        // The trigger shares the aimbot's target search: it fires when the
        // selected target is under the crosshair, so there is no separate
        // key or FOV - just the fire policy.
        PaneSection("Auto fire", "自动开火");
        ImGui::Checkbox(Tr("Auto fire", "自动开火"), &s.autoFire);
        ImGui::BeginDisabled(!s.autoFire);
        ImGui::Checkbox(Tr("Fire only when visible", "仅可见时开火"),
                        &s.fireVisible);
        ImGui::EndDisabled();
    }

    void TabAimbot()
    {
        aim::Settings& s = aim::g_settings;
        projectile::Settings& ps = projectile::g_settings;
        const PaneMetrics m = Pane();

        // ------------------------------------------------------------------
        // One aimbot. The held weapon decides which controller runs: the
        // hit-scan controller for everything else, the projectile controller
        // for the weapons in weapon_data.h. Both share this switch, key and
        // silent settings; the fire policy lives in the Trigger tab.
        // ------------------------------------------------------------------
        PaneSection("Aimbot", "自瞄");
        ImGui::Checkbox(Tr("Enable aimbot", "启用自瞄"), &s.enabled);
        ImGui::BeginDisabled(!s.enabled);
        ImGui::Checkbox(Tr("Silent aim", "静默自瞄"), &s.silentAim);

        const char* keyNames[] = { "ALT", "SHIFT", "CTRL",
                                   Tr("CAPS LOCK", "大写锁定"),
                                   Tr("Mouse 4", "鼠标 4"),
                                   Tr("Mouse 5", "鼠标 5") };
        PaneCombo("##holdKey", Tr("Aim key", "自瞄键"), &s.holdKey, keyNames,
                  6, m);

        const bool projMode = projectile::HandlesCurrentWeapon();
        ImGui::TextColored(
            projMode ? ImVec4(0.45f, 0.85f, 1.0f, 1.0f)
                     : ImVec4(0.60f, 0.90f, 0.60f, 1.0f),
            projMode ? Tr("Mode: projectile (auto)", "模式：弹道（自动）")
                     : Tr("Mode: hit-scan (auto)", "模式：命中扫描（自动）"));

        // ----- Aim path (both controllers) --------------------------------
        ImGui::Checkbox(Tr("Bezier aim path", "贝塞尔自瞄路径"), &s.bezier);
        ImGui::BeginDisabled(!s.bezier);
        PaneSlider("##bezierCurve", Tr("Curve bend", "弯曲强度"),
                   &s.bezierCurve, 0.0f, 1.0f, "%.2f", m);
        PaneSlider("##bezierTime", Tr("Curve time (s)", "曲线时长（秒）"),
                   &s.bezierTime, 0.04f, 0.40f, "%.2f", m);
        ImGui::EndDisabled();

        // ----- Hit-scan parameters ---------------------------------------
        PaneSection("Hit-scan", "命中扫描");
        const char* boneNames[] = { Tr("Head", "头部"),
                                    Tr("Chest", "胸部") };
        PaneCombo("##bone", Tr("Aim point", "瞄准点"), &s.bone, boneNames, 2,
                  m);
        PaneSlider("##fovDeg", Tr("FOV limit (deg)", "视场限制（度）"),
                   &s.fovDeg, 1.0f, 30.0f, "%.0f", m);
        PaneSlider("##speed", Tr("Tracking speed", "追踪速度"), &s.speed,
                   1.0f, 30.0f, "%.0f", m);
        PaneSlider("##aimDist", Tr("Max distance (m)", "最大距离（米）"),
                   &s.maxDistance, 0.0f, 100.0f, "%.0f", m);
        if (s.maxDistance < 1.0f)
            s.maxDistance = 0.0f;
        ImGui::Checkbox(Tr("Lead moving targets", "预判移动目标"), &s.predict);
        ImGui::BeginDisabled(!s.predict);
        PaneSlider("##leadTime", Tr("Lead time (s)", "预判时间（秒）"),
                   &s.predictTime, 0.0f, 0.50f, "%.2f", m);
        ImGui::EndDisabled();
        ImGui::Checkbox(Tr("Require line of sight", "需要视线"),
                        &s.visibleOnly);

        // ----- Projectile parameters -------------------------------------
        PaneSection("Projectile", "弹道");
        ImGui::Checkbox(Tr("Target lock", "锁定目标"), &ps.targetLock);
        ImGui::Checkbox(Tr("Strafe prediction", "变向预判"),
                        &ps.strafePredict);
        ImGui::Checkbox(Tr("Latency compensation", "延迟补偿"),
                        &ps.leadComp);
        PaneSlider("##projFov", Tr("FOV limit (deg)", "视场限制（度）"),
                   &ps.fovDeg, 1.0f, 60.0f, "%.0f", m);
        PaneSlider("##projHitchance", Tr("Min hitchance (%)", "最低命中率（%）"),
                   &ps.minHitchance, 1.0f, 100.0f, "%.0f", m);
        PaneSliderInt("##projTicks", Tr("Prediction ticks", "预判 tick 数"),
                      &ps.predTicks, 1, 200, "%d", m);
        PaneSliderInt("##projAccuracy", Tr("Accuracy samples", "精度采样"),
                      &ps.accuracySamples, 1, 50, "%d", m);
        PaneSlider("##projWeight", Tr("Accuracy weight", "精度权重"),
                   &ps.accuracyWeight, 0.0f, 10.0f, "%.1f", m);
        PaneSliderInt("##projSegments", Tr("Simulation segments", "弹道分段"),
                      &ps.projectileSegments, 3, 50, "%d", m);
        ImGui::Checkbox(Tr("Splash prediction", "溅射预判"),
                        &ps.splashPrediction);
        ImGui::BeginDisabled(!ps.splashPrediction);
        PaneSliderInt("##projSplash", Tr("Splash samples", "溅射采样"),
                      &ps.splashAccuracy, 2, 47, "%d", m);
        ImGui::EndDisabled();
        ImGui::Checkbox(Tr("Crosshair hint", "准心提示"), &ps.crosshairHint);
        ImGui::BeginDisabled(!ps.crosshairHint);
        ImGui::Checkbox(Tr("Absolute hint", "绝对提示"), &ps.absoluteHint);
        ImGui::EndDisabled();

        backstab::Settings& bs = backstab::g_settings;
        PaneSection("Auto backstab", "自动背刺");
        ImGui::Checkbox(Tr("Enable auto backstab", "启用自动背刺"),
                        &bs.enabled);
        ImGui::BeginDisabled(!bs.enabled);
        PaneSlider("##bsRange", Tr("Range (units)", "范围（单位）"),
                   &bs.range, 40.0f, 120.0f, "%.0f", m);
        PaneSlider("##bsCooldown", Tr("Swing cooldown (s)", "挥刀冷却（秒）"),
                   &bs.cooldown, 0.20f, 1.50f, "%.2f", m);
        ImGui::EndDisabled();
        ImGui::EndDisabled();
    }

    void TabMisc()
    {
        esp::Settings& s = esp::g_settings;
        PaneSection("Overlay", "覆盖层");
        ImGui::Checkbox(Tr("Project Mifi logo", "Project Mifi 标志"),
                        &s.watermark);
        PaneSection("Notifications", "提示");
        ImGui::Checkbox(Tr("Spy warning", "间谍警告"), &s.notifications);
    }

    // -------------------------------------------------------------------
    // Config persistence
    //
    // Plain "key=value" lines in %USERPROFILE%\MifiInj.cfg. Deliberately not
    // an INI: nothing else has to parse it, and a missing / truncated file
    // must never be fatal - every key is optional and falls back to the
    // compiled-in default.
    // -------------------------------------------------------------------
    std::wstring ConfigPath()
    {
        wchar_t profile[MAX_PATH] = {};
        const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", profile,
                                                  MAX_PATH);
        if (len == 0 || len >= MAX_PATH)
            return std::wstring();
        return std::wstring(profile) + L"\\MifiInj.cfg";
    }

    struct ConfigFields
    {
        std::vector<std::pair<const char*, bool*>>   bools;
        std::vector<std::pair<const char*, int*>>    ints;
        std::vector<std::pair<const char*, float*>>  floats;
        std::vector<std::pair<const char*, ImVec4*>> colors;
    };

    ConfigFields Fields()
    {
        esp::Settings& e = esp::g_settings;
        aim::Settings& a = aim::g_settings;
        ConfigFields f;
        f.bools = {
            { "esp.enabled", &e.enabled },
            { "esp.name", &e.name },
            { "esp.healthBar", &e.healthBar },
            { "esp.classText", &e.classText },
            { "esp.distanceText", &e.distanceText },
            { "esp.headRing", &e.headRing },
            { "esp.skeleton", &e.skeleton },
            { "esp.hitboxes", &e.hitboxes },
            { "esp.noScopeBorder", &e.noScopeBorder },
            { "esp.snapline", &e.snapline },
            { "esp.teammates", &e.teammates },
            { "esp.teamColors", &e.teamColors },
            { "esp.watermark", &e.watermark },
            { "esp.notifications", &e.notifications },
            { "esp.skyTint", &e.skyTint },
            { "esp.fogTint", &e.fogTint },
            { "esp.fovOverride", &e.fovOverride },
            { "esp.prediction", &e.prediction },
            { "esp.visibleOnly", &e.visibleOnly },
            { "esp.radar", &e.radar },
            { "esp.radarRotate", &e.radarRotate },
            { "esp.spectators", &e.spectators },
            { "extras.rocketLines", &extras::g_settings.rocketLines },
            { "extras.critIndicator", &extras::g_settings.critIndicator },
            { "aim.enabled", &a.enabled },
            { "aim.autoFire", &a.autoFire },
            { "aim.silentAim", &a.silentAim },
            { "aim.predict", &a.predict },
            { "aim.bezier", &a.bezier },
            { "aim.visibleOnly", &a.visibleOnly },
            { "aim.fireVisible", &a.fireVisible },
            { "backstab.enabled", &backstab::g_settings.enabled },
            { "projectile.targetLock", &projectile::g_settings.targetLock },
            { "projectile.strafePredict",
              &projectile::g_settings.strafePredict },
            { "projectile.leadComp", &projectile::g_settings.leadComp },
            { "projectile.splashPrediction",
              &projectile::g_settings.splashPrediction },
            { "projectile.drawPath", &projectile::g_settings.drawPath },
            { "projectile.drawProjectile",
              &projectile::g_settings.drawProjectile },
            { "projectile.drawHitMarker",
              &projectile::g_settings.drawHitMarker },
            { "projectile.drawFov", &projectile::g_settings.drawFov },
            { "projectile.drawHitchance",
              &projectile::g_settings.drawHitchance },
            { "projectile.crosshairHint",
              &projectile::g_settings.crosshairHint },
            { "projectile.absoluteHint",
              &projectile::g_settings.absoluteHint },
        };
        f.ints = {
            { "esp.colorMode", &e.colorMode },
            { "esp.snapOrigin", &e.snapOrigin },
            { "aim.holdKey", &a.holdKey },
            { "aim.bone", &a.bone },
            { "projectile.predTicks", &projectile::g_settings.predTicks },
            { "projectile.accuracySamples",
              &projectile::g_settings.accuracySamples },
            { "projectile.splashAccuracy",
              &projectile::g_settings.splashAccuracy },
            { "projectile.projectileSegments",
              &projectile::g_settings.projectileSegments },
            { "ui.lang", &g_lang },
        };
        f.floats = {
            { "esp.maxDistance", &e.maxDistance },
            { "esp.predictTime", &e.predictTime },
            { "esp.radarSize", &e.radarSize },
            { "esp.radarRange", &e.radarRange },
            { "esp.fovValue", &e.fovValue },
            { "aim.fovDeg", &a.fovDeg },
            { "aim.speed", &a.speed },
            { "aim.maxDistance", &a.maxDistance },
            { "aim.predictTime", &a.predictTime },
            { "aim.bezierCurve", &a.bezierCurve },
            { "aim.bezierTime", &a.bezierTime },
            { "backstab.range", &backstab::g_settings.range },
            { "backstab.cooldown", &backstab::g_settings.cooldown },
            { "projectile.fovDeg", &projectile::g_settings.fovDeg },
            { "projectile.minHitchance",
              &projectile::g_settings.minHitchance },
            { "projectile.accuracyWeight",
              &projectile::g_settings.accuracyWeight },
        };
        f.colors = {
            { "esp.accentColor", &e.accentColor },
            { "esp.snapColor", &e.snapColor },
            { "esp.skyColor", &e.skyColor },
            { "esp.fogColor", &e.fogColor },
        };
        return f;
    }

    float ClampF(float v, float lo, float hi)
    {
        if (!std::isfinite(v))
            return lo; // NaN/inf from a corrupted line: take the safe end
        return v < lo ? lo : (v > hi ? hi : v);
    }

    int ClampI(int v, int lo, int hi)
    {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    // A hand-edited config file can carry arbitrary values; sliders clamp
    // interactively but the load path bypasses the UI. Mirror the slider
    // bounds here so a corrupted line cannot inject e.g. a six-digit FOV
    // into the engine's m_iDefaultFOV netvar.
    void ClampLoadedConfig()
    {
        esp::Settings& e = esp::g_settings;
        aim::Settings& a = aim::g_settings;
        backstab::Settings& bs = backstab::g_settings;
        projectile::Settings& ps = projectile::g_settings;

        e.maxDistance = ClampF(e.maxDistance, 0.0f, 100.0f);
        if (e.maxDistance > 0.0f && e.maxDistance < 1.0f)
            e.maxDistance = 0.0f; // same "disabled" semantics as the slider
        e.predictTime = ClampF(e.predictTime, 0.0f, 0.60f);
        e.radarSize   = ClampF(e.radarSize, 100.0f, 320.0f);
        e.radarRange  = ClampF(e.radarRange, 500.0f, 5000.0f);
        e.fovValue    = ClampF(e.fovValue, 60.0f, 140.0f);

        a.fovDeg      = ClampF(a.fovDeg, 1.0f, 30.0f);
        a.speed       = ClampF(a.speed, 1.0f, 30.0f);
        a.maxDistance = ClampF(a.maxDistance, 0.0f, 100.0f);
        if (a.maxDistance > 0.0f && a.maxDistance < 1.0f)
            a.maxDistance = 0.0f;
        a.predictTime = ClampF(a.predictTime, 0.0f, 0.50f);
        a.bezierCurve = ClampF(a.bezierCurve, 0.0f, 1.0f);
        a.bezierTime  = ClampF(a.bezierTime, 0.04f, 0.40f);

        bs.range      = ClampF(bs.range, 40.0f, 120.0f);
        bs.cooldown   = ClampF(bs.cooldown, 0.20f, 1.50f);

        ps.fovDeg         = ClampF(ps.fovDeg, 1.0f, 60.0f);
        ps.minHitchance   = ClampF(ps.minHitchance, 1.0f, 100.0f);
        ps.accuracyWeight = ClampF(ps.accuracyWeight, 0.0f, 10.0f);

        e.colorMode  = ClampI(e.colorMode, 0, 2);
        e.snapOrigin = ClampI(e.snapOrigin, 0, 2);
        a.holdKey    = ClampI(a.holdKey, 0, 5);
        a.bone       = ClampI(a.bone, 0, 1);
        ps.predTicks          = ClampI(ps.predTicks, 1, 200);
        ps.accuracySamples    = ClampI(ps.accuracySamples, 1, 50);
        ps.splashAccuracy     = ClampI(ps.splashAccuracy, 2, 47);
        ps.projectileSegments = ClampI(ps.projectileSegments, 3, 50);
        g_lang                = ClampI(g_lang, 0, 1);

        // Colour components must stay within [0, 1].
        ImVec4* colors[] = { &e.accentColor, &e.snapColor, &e.skyColor,
                             &e.fogColor };
        for (ImVec4* c : colors)
        {
            c->x = ClampF(c->x, 0.0f, 1.0f);
            c->y = ClampF(c->y, 0.0f, 1.0f);
            c->z = ClampF(c->z, 0.0f, 1.0f);
            c->w = ClampF(c->w, 0.0f, 1.0f);
        }
    }

    bool SaveConfig(const std::wstring& path)
    {
        if (path.empty())
            return false;
        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"w") != 0 || file == nullptr)
            return false;

        std::fprintf(file, "# MifiInj TF2 config\n");
        const ConfigFields cfg = Fields();
        for (const auto& kv : cfg.bools)
            std::fprintf(file, "%s=%d\n", kv.first, *kv.second ? 1 : 0);
        for (const auto& kv : cfg.ints)
            std::fprintf(file, "%s=%d\n", kv.first, *kv.second);
        for (const auto& kv : cfg.floats)
            std::fprintf(file, "%s=%.6f\n", kv.first, *kv.second);
        for (const auto& kv : cfg.colors)
            std::fprintf(file, "%s=%.6f %.6f %.6f %.6f\n", kv.first,
                         kv.second->x, kv.second->y, kv.second->z,
                         kv.second->w);
        std::fclose(file);
        return true;
    }

    bool LoadConfigFrom(const std::wstring& path)
    {
        if (path.empty())
            return false;
        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"r") != 0 || file == nullptr)
            return false;

        const ConfigFields cfg = Fields();
        char line[512];
        while (std::fgets(line, static_cast<int>(sizeof(line)), file) != nullptr)
        {
            char* eq = std::strchr(line, '=');
            if (eq == nullptr)
                continue;
            *eq = '\0';

            char* key = line;
            while (*key == ' ' || *key == '\t')
                ++key;
            char* tail = key + std::strlen(key);
            while (tail > key && (tail[-1] == ' ' || tail[-1] == '\t' ||
                                  tail[-1] == '\r' || tail[-1] == '\n'))
                --tail;
            *tail = '\0';

            const char* value = eq + 1;
            for (const auto& kv : cfg.bools)
                if (std::strcmp(key, kv.first) == 0)
                    *kv.second = std::atoi(value) != 0;
            for (const auto& kv : cfg.ints)
                if (std::strcmp(key, kv.first) == 0)
                    *kv.second = std::atoi(value);
            for (const auto& kv : cfg.floats)
                if (std::strcmp(key, kv.first) == 0)
                    *kv.second = static_cast<float>(std::atof(value));
            for (const auto& kv : cfg.colors)
                if (std::strcmp(key, kv.first) == 0)
                    std::sscanf(value, "%f %f %f %f", &kv.second->x,
                                &kv.second->y, &kv.second->z, &kv.second->w);
        }
        ClampLoadedConfig();
        std::fclose(file);
        return true;
    }

    void TabConfig()
    {
        static char status[192] = {};
        static unsigned long long statusMs = 0;

        PaneSection("Config file", "配置文件");
        const std::wstring path = ConfigPath();
        char narrow[MAX_PATH * 2] = {};
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, narrow,
                            static_cast<int>(sizeof(narrow)), nullptr,
                            nullptr);
        ImGui::TextWrapped("%s", narrow[0] != '\0' ? narrow
                                                  : Tr("USERPROFILE unavailable",
                                                       "无法获取 USERPROFILE"));

        ImGui::Spacing();
        const ImVec2 buttonSize(140.0f * (ImGui::GetFontSize() / 13.0f), 0.0f);
        if (ImGui::Button(Tr("Save config", "保存配置"), buttonSize))
        {
            const bool ok = SaveConfig(path);
            if (ok)
                std::snprintf(status, sizeof(status),
                              Tr("Saved %s", "已保存 %s"), narrow);
            else
                std::snprintf(status, sizeof(status), "%s",
                              Tr("Could not write the config file.",
                                 "无法写入配置文件。"));
            statusMs = GetTickCount64();
        }
        ImGui::SameLine();
        if (ImGui::Button(Tr("Reload", "重新读取"), buttonSize))
        {
            const bool ok = LoadConfigFrom(path);
            std::snprintf(status, sizeof(status), "%s",
                          ok ? Tr("Reloaded from disk.", "已从磁盘重新读取。")
                             : Tr("No config file yet.", "尚无配置文件。"));
            statusMs = GetTickCount64();
        }

        if (statusMs != 0 && GetTickCount64() - statusMs < 4000)
            ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.55f, 1.0f), "%s", status);
    }

    // -------------------------------------------------------------------
    // Sidebar icons (compiled into the DLL from asset/*.png by icons.rc)
    //
    // The PNGs are black glyphs on transparency, i.e. invisible on the dark
    // rail, so every pixel keeps its coverage in alpha but is recoloured to
    // white; ImGui then tints the texture per state. WIC decodes the embedded
    // PNG bytes from memory (no asset files on disk) and the pixels go
    // straight into a default-pool dynamic texture. TF2 runs on a D3D9Ex
    // device, so the default pool is the only option; those textures die on
    // Reset(), hence the reload below.
    // -------------------------------------------------------------------
    struct IconTex
    {
        IDirect3DTexture9* tex = nullptr;
        int w = 0;
        int h = 0;
    };

    // FindResource(NULL) searches the host executable, not this DLL, so the
    // module handle has to be resolved from one of our own addresses.
    HMODULE ModuleHandle()
    {
        HMODULE mod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&ModuleHandle), &mod);
        return mod;
    }

    bool LoadIcon(IDirect3DDevice9* dev, const wchar_t* resource,
                  IconTex* out)
    {
        if (dev == nullptr || out == nullptr)
            return false;

        const HMODULE mod = ModuleHandle();
        if (mod == nullptr)
            return false;
        const HRSRC found = FindResourceW(mod, resource, RT_RCDATA);
        if (found == nullptr)
            return false;
        const DWORD size = SizeofResource(mod, found);
        const void* data = LockResource(LoadResource(mod, found));
        if (data == nullptr || size == 0)
            return false;

        // WIC streams may be written through, so decode from a private copy
        // rather than the read-only resource section.
        std::vector<unsigned char> png(
            static_cast<const unsigned char*>(data),
            static_cast<const unsigned char*>(data) + size);

        static bool s_comInit = false;
        if (!s_comInit)
        {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            s_comInit = true;
        }

        IWICImagingFactory*    factory  = nullptr;
        IWICStream*            stream   = nullptr;
        IWICBitmapDecoder*     decoder  = nullptr;
        IWICBitmapFrameDecode* frame    = nullptr;
        IWICFormatConverter*   convert  = nullptr;
        IDirect3DTexture9*     texture  = nullptr;
        std::vector<unsigned char> pixels;
        UINT w = 0, h = 0;
        bool ok = false;

        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                      CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr))
            hr = factory->CreateStream(&stream);
        if (SUCCEEDED(hr))
            hr = stream->InitializeFromMemory(
                png.data(), static_cast<DWORD>(png.size()));
        if (SUCCEEDED(hr))
            hr = factory->CreateDecoderFromStream(
                stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
        if (SUCCEEDED(hr))
            hr = decoder->GetFrame(0, &frame);
        if (SUCCEEDED(hr))
            hr = factory->CreateFormatConverter(&convert);
        if (SUCCEEDED(hr))
            hr = convert->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(hr))
            hr = convert->GetSize(&w, &h);
        if (SUCCEEDED(hr) && w > 0 && h > 0)
        {
            pixels.resize(static_cast<std::size_t>(w) * h * 4);
            hr = convert->CopyPixels(nullptr, w * 4,
                                     static_cast<UINT>(pixels.size()),
                                     pixels.data());
        }

        if (SUCCEEDED(hr))
        {
            // Default pool + dynamic: TF2 runs on a D3D9Ex device, which does
            // not support D3DPOOL_MANAGED textures at all.
            hr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC,
                                    D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                    &texture, nullptr);
        }
        if (SUCCEEDED(hr))
        {
            D3DLOCKED_RECT locked{};
            if (SUCCEEDED(texture->LockRect(0, &locked, nullptr,
                                            D3DLOCK_DISCARD)))
            {
                for (UINT y = 0; y < h; ++y)
                {
                    const unsigned char* src =
                        pixels.data() + static_cast<std::size_t>(y) * w * 4;
                    unsigned char* dst = static_cast<unsigned char*>(
                        locked.pBits) + static_cast<std::size_t>(y) * locked.Pitch;
                    for (UINT x = 0; x < w; ++x, src += 4, dst += 4)
                    {
                        // Coverage = alpha * darkness, so both a black glyph on
                        // transparency and a dark glyph on white paper end up
                        // as a white shape of the same silhouette.
                        const float alpha = src[3] / 255.0f;
                        const float luma  = (src[0] + src[1] + src[2]) / 765.0f;
                        const float cover = alpha * (1.0f - luma);
                        dst[0] = 255;
                        dst[1] = 255;
                        dst[2] = 255;
                        dst[3] = static_cast<unsigned char>(cover * 255.0f + 0.5f);
                    }
                }
                texture->UnlockRect(0);
                ok = true;
            }
        }

        if (convert  != nullptr) convert->Release();
        if (frame    != nullptr) frame->Release();
        if (decoder  != nullptr) decoder->Release();
        if (stream   != nullptr) stream->Release();
        if (factory  != nullptr) factory->Release();

        if (!ok)
        {
            if (texture != nullptr)
                texture->Release();
            return false;
        }
        out->tex = texture;
        out->w   = static_cast<int>(w);
        out->h   = static_cast<int>(h);
        return true;
    }

    struct IconSet
    {
        IconTex           visuals;
        IconTex           aimbot;
        IconTex           misc;
        IconTex           config;
        IconTex           language;
        IconTex           unload;
        IDirect3DDevice9* dev = nullptr;
        unsigned long     resets = 0;
        bool              attempted = false;
    };
    IconSet g_icons;

    IconTex* IconFor(int page)
    {
        // Only four compiled icons exist; Trigger and Visual render as
        // text-only tabs rather than duplicating another page's glyph.
        switch (page)
        {
            case 0:  return &g_icons.visuals; // ESP
            case 1:  return &g_icons.aimbot;  // Aimbot
            case 5:  return &g_icons.config;  // Config
            case 4:  return &g_icons.misc;    // Misc
            default: return nullptr;          // Trigger, Visual
        }
    }

    // Loads the rail icons once per device and again after a device reset,
    // which drops every default-pool texture.
    void EnsureIcons()
    {
        IDirect3DDevice9* dev = hooks::Device();
        if (dev == nullptr)
            return;
        const unsigned long resets = hooks::ResetCount();
        if (g_icons.attempted && g_icons.dev == dev && g_icons.resets == resets)
            return;

        IconTex* all[] = { &g_icons.visuals, &g_icons.aimbot, &g_icons.misc,
                           &g_icons.config,  &g_icons.language,
                           &g_icons.unload };
        for (IconTex* icon : all)
        {
            if (icon->tex != nullptr)
                icon->tex->Release();
            icon->tex = nullptr;
            icon->w = icon->h = 0;
        }
        g_icons.dev = dev;
        g_icons.resets = resets;
        g_icons.attempted = true;

        const bool vs = LoadIcon(dev, L"ESP_PNG", &g_icons.visuals);
        const bool ai = LoadIcon(dev, L"AIMBOT_PNG", &g_icons.aimbot);
        const bool mi = LoadIcon(dev, L"MISC_PNG", &g_icons.misc);
        const bool cf = LoadIcon(dev, L"CONFIG_PNG", &g_icons.config);
        const bool lg = LoadIcon(dev, L"LANGUAGE_PNG", &g_icons.language);
        const bool ex = LoadIcon(dev, L"EXIT_PNG", &g_icons.unload);
        diaglog::Line("menu icons: visuals %d, aimbot %d, misc %d, config %d, "
                      "language %d, exit %d", vs, ai, mi, cf, lg, ex);
    }

    // Global menu opacity for the open/close animation. Explicit draw-list
    // colours bypass ImGuiStyleVar_Alpha, so they are multiplied by hand.
    float g_menuFade = 1.0f;

    ImU32 FadeCol(ImU32 col)
    {
        const unsigned a = (col >> 24) & 0xFFu;
        const unsigned faded =
            static_cast<unsigned>(a * g_menuFade + 0.5f);
        return (col & 0x00FFFFFFu) | (faded << 24);
    }

    // Monochrome palette for the hand-drawn widgets (top bar, custom boxes):
    // pure black surfaces, white text, dark greys only for hover/active.
    // These are the *intended* colours; g_lb* below hold the
    // gamma-compensated copies the UI draws with (see ApplyGammaCompensation).
    constexpr ImU32 kLbWindowBgBase   = IM_COL32(0, 0, 0, 255);
    constexpr ImU32 kLbItemBase       = IM_COL32(0, 0, 0, 255);
    constexpr ImU32 kLbItemHoverBase  = IM_COL32(25, 25, 25, 255);
    constexpr ImU32 kLbItemActiveBase = IM_COL32(45, 45, 45, 255);
    // Selected-tab fill: a dark grey, so the selection stays visible on the
    // otherwise pure-black surfaces.
    constexpr ImU32 kLbTitleBase      = IM_COL32(45, 45, 45, 255);
    constexpr ImU32 kLbTextBase       = IM_COL32(255, 255, 255, 255);

    ImU32 g_lbWindowBg  = kLbWindowBgBase;
    ImU32 g_lbItem      = kLbItemBase;
    ImU32 g_lbItemHover = kLbItemHoverBase;
    ImU32 g_lbItemActive = kLbItemActiveBase;
    ImU32 g_lbTitle     = kLbTitleBase;
    ImU32 g_lbText      = kLbTextBase;

    // TF2 pipes the presented frame through its gamma/brightness ramp
    // (mat_gamma / mat_brightness via the D3D9 gamma control), which lifts
    // dark greys dramatically - a grey window background displays washed
    // out at default gamma. Read the device's active ramp and
    // inverse-map every intended colour through it, so the displayed result
    // matches the palette above regardless of the player's video settings.
    // Identity ramps (windowed mode, default settings) leave values unchanged.
    // Pure black and pure white are invariant under any monotonic ramp.

    D3DGAMMARAMP g_gammaRamp  = {};
    bool         g_gammaValid = false;

    void PollGammaRamp()
    {
        IDirect3DDevice9* dev = hooks::Device();
        if (dev == nullptr)
        {
            g_gammaValid = false;
            return;
        }
        // The engine's gamma/brightness ramp is the device gamma ramp
        // (IDirect3DDevice9::SetGammaRamp); read it back for swap chain 0.
        D3DGAMMARAMP ramp = {};
        dev->GetGammaRamp(0, &ramp);
        g_gammaRamp  = ramp;
        g_gammaValid = true;
    }

    // Smallest 8-bit input whose ramped output reaches `target01`. The engine
    // ramp is monotonic, so a binary search over the 256-entry LUT is exact.
    float RampInverse(float target01, const WORD* lut)
    {
        if (target01 <= 0.0f)
            return 0.0f;
        if (target01 >= 1.0f)
            return 1.0f;
        const WORD target = static_cast<WORD>(
            target01 * 65535.0f + 0.5f);
        int lo = 0, hi = 255;
        while (lo < hi)
        {
            const int mid = (lo + hi) / 2;
            if (lut[mid] < target)
                lo = mid + 1;
            else
                hi = mid;
        }
        return static_cast<float>(lo) / 255.0f;
    }

    ImU32 Compensate32(ImU32 base)
    {
        if (!g_gammaValid)
            return base;
        const float r = RampInverse(
            ((base >> 0) & 0xFFu) / 255.0f, g_gammaRamp.red);
        const float g = RampInverse(
            ((base >> 8) & 0xFFu) / 255.0f, g_gammaRamp.green);
        const float b = RampInverse(
            ((base >> 16) & 0xFFu) / 255.0f, g_gammaRamp.blue);
        const ImU32 a = (base >> 24) & 0xFFu;
        return IM_COL32(static_cast<int>(r * 255.0f + 0.5f),
                        static_cast<int>(g * 255.0f + 0.5f),
                        static_cast<int>(b * 255.0f + 0.5f), a);
    }

    ImVec4 Compensate4(const ImVec4& v)
    {
        if (!g_gammaValid)
            return v;
        return ImVec4(RampInverse(v.x, g_gammaRamp.red),
                      RampInverse(v.y, g_gammaRamp.green),
                      RampInverse(v.z, g_gammaRamp.blue), v.w);
    }

    // Re-derives every colour the menu draws with from its intended value.
    // Cheap: one GetGammaControl + a handful of 256-entry binary searches.
    void ApplyGammaCompensation()
    {
        PollGammaRamp();

        ImGuiStyle& st = ImGui::GetStyle();
        for (int i = 0; i < ImGuiCol_COUNT; ++i)
            st.Colors[i] = Compensate4(g_styleTarget[i]);

        g_lbWindowBg   = Compensate32(kLbWindowBgBase);
        g_lbItem       = Compensate32(kLbItemBase);
        g_lbItemHover  = Compensate32(kLbItemHoverBase);
        g_lbItemActive = Compensate32(kLbItemActiveBase);
        g_lbTitle      = Compensate32(kLbTitleBase);
        g_lbText       = Compensate32(kLbTextBase);
    }

    // One tab of the top bar: icon + label on a monochrome button, selected
    // tabs carry the dark-grey selection fill. Returns true when clicked.
    bool TabButton(int page, const char* label, const IconTex* icon,
                   bool selected, ImVec2 size)
    {
        const float u = ImGui::GetFontSize() / 13.0f;
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const ImVec2 maxSize = ImVec2(pos.x + size.x, pos.y + size.y);

        const bool clicked = ImGui::InvisibleButton(label, size);
        const bool hovered = ImGui::IsItemHovered();

        ImU32 fill = selected ? g_lbTitle : g_lbItem;
        if (hovered && !selected)
            fill = g_lbItemHover;
        if (hovered && selected)
            fill = (g_lbTitle & 0x00FFFFFFu) | (220u << 24);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pos, maxSize, FadeCol(fill), 0.0f);

        // Icon + label are centred together, so rows with and without a
        // texture line up the same way.
        const float iconPx = size.y - 10.0f * u;
        const ImVec2 textSize = ImGui::CalcTextSize(label);
        const float gap = 7.0f * u;
        const bool hasIcon = icon != nullptr && icon->tex != nullptr;
        const float contentW = (hasIcon ? iconPx + gap : 0.0f) + textSize.x;
        float x = pos.x + (size.x - contentW) * 0.5f;
        const float cy = pos.y + size.y * 0.5f;

        if (hasIcon)
        {
            dl->AddImage(
                reinterpret_cast<ImTextureID>(icon->tex),
                ImVec2(x, cy - iconPx * 0.5f),
                ImVec2(x + iconPx, cy + iconPx * 0.5f),
                ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                FadeCol(g_lbText));
            x += iconPx + gap;
        }

        dl->AddText(ImVec2(x, cy - textSize.y * 0.5f),
                    FadeCol(g_lbText), label);
        return clicked;
    }

    // Small square utility button (language switch / unload) with a white
    // icon on the monochrome greys.
    bool SquareIconButton(const char* id, const IconTex* icon,
                          const char* fallback, ImVec2 size)
    {
        const float u = ImGui::GetFontSize() / 13.0f;
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const ImVec2 maxSize = ImVec2(pos.x + size.x, pos.y + size.y);

        const bool clicked = ImGui::InvisibleButton(id, size);
        const bool hovered = ImGui::IsItemHovered();

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pos, maxSize,
                          FadeCol(hovered ? g_lbItemHover : g_lbItem), 0.0f);
        if (icon != nullptr && icon->tex != nullptr)
        {
            dl->AddImage(
                reinterpret_cast<ImTextureID>(icon->tex),
                ImVec2(pos.x + 2.0f * u, pos.y + 2.0f * u),
                ImVec2(maxSize.x - 2.0f * u, maxSize.y - 2.0f * u),
                ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                FadeCol(g_lbText));
        }
        else
        {
            const ImVec2 ts = ImGui::CalcTextSize(fallback);
            dl->AddText(ImVec2(pos.x + (size.x - ts.x) * 0.5f,
                               pos.y + (size.y - ts.y) * 0.5f),
                        FadeCol(g_lbText), fallback);
        }
        return clicked;
    }
}

void LoadConfigOnce()
{
    static bool once = false;
    if (once)
        return;
    once = true;

    const std::wstring path = ConfigPath();
    const bool ok = LoadConfigFrom(path);

    char narrow[MAX_PATH * 2] = {};
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, narrow,
                        static_cast<int>(sizeof(narrow)), nullptr, nullptr);
    diaglog::Line("config: %s (%s)", ok ? "loaded" : "not found",
                  narrow[0] != '\0' ? narrow : "no path");
}

// Persistent marks, drawn as a compact scoreboard in its own window that
// rides along with the main menu (same INS state, same fade).
void DrawMarkedScoreboard()
{
    static std::vector<marked::Row> rows;
    rows.clear();
    marked::CollectRows(rows);

    if (rows.empty())
    {
        ImGui::TextDisabled("%s",
            Tr("No live players in this match.", "当前战局没有存活玩家。"));
        return;
    }

    const ImGuiTableFlags flags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
        ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY;
    if (!ImGui::BeginTable("##markedTable", 4, flags))
        return;

    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn(Tr("Player", "玩家"),
                            ImGuiTableColumnFlags_WidthStretch, 2.2f);
    ImGui::TableSetupColumn(Tr("Class", "职业"),
                            ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn(Tr("Team", "阵营"),
                            ImGuiTableColumnFlags_WidthStretch, 0.8f);
    ImGui::TableSetupColumn(Tr("Mark", "标记"),
                            ImGuiTableColumnFlags_WidthFixed, 44.0f);
    ImGui::TableHeadersRow();

    for (const marked::Row& r : rows)
    {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(r.name);

        ImGui::TableSetColumnIndex(1);
        const char* cls = tf2::ClassName(r.cls);
        ImGui::TextUnformatted(cls != nullptr ? cls : "-");

        ImGui::TableSetColumnIndex(2);
        ImGui::TextUnformatted(r.team == tf2::kTeamRED ? "RED"
                               : r.team == tf2::kTeamBLU ? "BLU" : "-");

        ImGui::TableSetColumnIndex(3);
        ImGui::PushID(r.index);
        bool ticked = r.marked;
        if (ImGui::Checkbox("##mark", &ticked))
            marked::SetMarked(r.key, r.name, ticked);
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void Render(bool* pOpen)
{
    hooks::SetRenderStage(hooks::kStageMenuBegin);

    // Keep the window proportional to the global UI scale (hooks.cpp).
    const float uiScale = ImGui::GetFontSize() / 13.0f;

    // Open/close animation: the window itself is always submitted while the
    // animation runs, even when *pOpen already flipped, so closing fades out
    // instead of vanishing on the next frame.
    static float openAnim = 0.0f;
    static ImVec2 animBasePos(0.0f, 0.0f);
    static bool   animBaseValid = false;
    const float dt = ImGui::GetIO().DeltaTime;
    const float target = (pOpen != nullptr && *pOpen) ? 1.0f : 0.0f;
    openAnim += (target - openAnim) * std::min(1.0f, dt * 24.0f);
    if (target > 0.5f && openAnim > 0.995f)
        openAnim = 1.0f;
    if (target < 0.5f && openAnim < 0.005f)
    {
        openAnim = 0.0f;
        hooks::SetRenderStage(hooks::kStageMenu);
        return;
    }
    const float openEase = openAnim * openAnim * (3.0f - 2.0f * openAnim);
    g_menuFade = openAnim;

    // Keep the displayed colours pinned to the Lmaobox palette no matter
    // what gamma/brightness the player runs (see ApplyGammaCompensation).
    ApplyGammaCompensation();

    ImGui::SetNextWindowSize(ImVec2(760.0f * uiScale, 520.0f * uiScale),
                             ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(80.0f * uiScale, 80.0f * uiScale),
                            ImGuiCond_FirstUseEver);
    if (animBaseValid && openAnim < 0.999f)
    {
        // Fade in/out from a few pixels lower; the base position is only
        // recorded while the window is fully open, so dragging is untouched.
        ImGui::SetNextWindowPos(
            ImVec2(animBasePos.x,
                   animBasePos.y + (1.0f - openEase) * 10.0f * uiScale));
    }

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, openAnim);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(12.0f * uiScale, 12.0f * uiScale));
    if (!ImGui::Begin("MifiInj TF2", pOpen, ImGuiWindowFlags_NoCollapse))
    {
        // Contract order: End() first, then pop the style vars.
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleVar();
        hooks::SetRenderStage(hooks::kStageMenu);
        return;
    }
    if (openAnim >= 0.999f)
    {
        animBasePos = ImGui::GetWindowPos();
        animBaseValid = true;
    }

    static int page = 0;
    static float pageAnim = 1.0f;    // 0..1, page fade
    static float wheelStep = 0.0f;   // fractional wheel accumulator
    static bool pageScrollable = false; // measured on the previous frame
    // Smoothed page scrolling: the wheel moves a target, the view eases to it.
    static float scrollTarget = 0.0f;
    static float scrollCurrent = 0.0f;
    static float scrollApplied = 0.0f;
    static bool  scrollReset = false;

    auto switchPage = [](int next)
    {
        next = std::clamp(next, 0, 5);
        if (next == page)
            return;
        page = next;
        pageAnim = 0.0f;
        wheelStep = 0.0f;
        scrollReset = true;
    };

    const ImGuiIO& io = ImGui::GetIO();

    hooks::SetRenderStage(hooks::kStageMenuTabs);
    EnsureIcons();

    // ---- Top bar: lmaobox-style tab strip (icon + label buttons), with the
    // language switch and unload pinned to the right edge. ----
    {
        const float u = ImGui::GetFontSize() / 13.0f;
        const float tabH = ImGui::GetTextLineHeight() + 12.0f * u;
        const float utilPx = ImGui::GetTextLineHeight() + 8.0f * u;
        const float gap = 6.0f * u;
        const float rowRight = ImGui::GetContentRegionAvail().x;
        float tabX = 0.0f;

        for (int i = 0; i < 6; ++i)
        {
            const char* label = i == 0 ? "ESP"
                                : i == 1 ? "AIMBOT"
                                : i == 2 ? "TRIGGER"
                                : i == 3 ? "VISUAL"
                                : i == 4 ? "MISC"
                                         : "CONFIG";
            // Width must cover icon + gap + text + side padding, matching the
            // centre layout TabButton uses, or the label overflows the box.
            const IconTex* icon = IconFor(i);
            const float iconPx = tabH - 10.0f * u;
            const bool hasIcon = icon != nullptr && icon->tex != nullptr;
            const float contentW = ImGui::CalcTextSize(label).x
                                 + (hasIcon ? iconPx + 7.0f * u : 0.0f);
            ImVec2 size(contentW + 16.0f * u, tabH);
            ImGui::SameLine(tabX);
            if (TabButton(i, label, icon, page == i, size))
                switchPage(i);
            tabX += size.x + gap;
        }

        // Utility buttons on the same row, right-aligned. The unload click
        // only raises a flag: the render thread restores every hook on the
        // next EndScene and a deferred worker frees the module after a grace
        // period.
        const float utilRightX = std::max(
            tabX, rowRight - (utilPx * 2.0f + gap));

        ImGui::SameLine(utilRightX);
        if (SquareIconButton("##unload", &g_icons.unload, "X",
                             ImVec2(utilPx, utilPx)))
            hooks::RequestUnload();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(Tr("Unload DLL", "安全卸载 DLL"));

        ImGui::SameLine(utilRightX + utilPx + gap);
        if (SquareIconButton("##language", &g_icons.language,
                              g_lang == kLangChinese ? "中" : "EN",
                              ImVec2(utilPx, utilPx)))
        {
            g_lang = (g_lang == kLangChinese) ? kLangEnglish : kLangChinese;
            SaveConfig(ConfigPath());
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(Tr("Switch to Chinese", "切换到英文"));

        ImGui::Dummy(ImVec2(0.0f, 2.0f * u));
    }

    // ---- Page content below the tab strip. ----
    pageAnim = std::min(1.0f, pageAnim + io.DeltaTime / 0.16f);
    const float animLeft = 1.0f - pageAnim;
    const float pageEase = 1.0f - animLeft * animLeft * animLeft;

    // The width is fixed so text wrapping does not reflow during the fade.
    const float bodyH = std::max(80.0f * uiScale,
                                 ImGui::GetContentRegionAvail().y);
    const float pageW = ImGui::GetContentRegionAvail().x;

    hooks::SetRenderStage(hooks::kStageMenuVisuals);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(14.0f * uiScale, 12.0f * uiScale));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, pageEase * openAnim);
    ImGui::BeginChild("##page", ImVec2(pageW, bodyH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollWithMouse);
    if (scrollReset)
    {
        // Each page starts at the top; the rail switch already animates the
        // content, so carrying the old offset over would look like a jump.
        scrollTarget = scrollCurrent = scrollApplied = 0.0f;
        ImGui::SetScrollY(0.0f);
        scrollReset = false;
    }
    switch (page)
    {
        case 0:  TabEsp();     break;
        case 1:  TabAimbot();  break;
        case 2:  TabTrigger(); break;
        case 3:  TabVisual();  break;
        case 4:  TabMisc();    break;
        case 5:  TabConfig();  break;
        default: TabEsp();     break;
    }

    // Wheel over the page drives a smoothed scroll target instead of ImGui's
    // per-notch jump (native wheel scrolling is disabled above). Dragging the
    // scrollbar still wins: when the actual offset differs from what we last
    // applied, adopt it so the view does not snap back.
    const float scrollMax = ImGui::GetScrollMaxY();
    const float actualScroll = ImGui::GetScrollY();
    // A scrollbar drag (or any external scroll) shows up as the window offset
    // no longer matching the value we applied last frame; adopt it instead of
    // snapping back. Our own animation always lands exactly on the applied
    // value, so it never triggers this.
    const float drift = actualScroll - scrollApplied;
    if (scrollMax > 0.5f && (drift > 1.0f || drift < -1.0f))
        scrollCurrent = scrollTarget = actualScroll;

    if (ImGui::IsWindowHovered() && io.MouseWheel != 0.0f && scrollMax > 0.5f)
        scrollTarget -= io.MouseWheel * ImGui::GetFontSize() * 4.0f;
    scrollTarget = std::clamp(scrollTarget, 0.0f, scrollMax);
    const float ease = std::min(1.0f, io.DeltaTime * 16.0f);
    scrollCurrent += (scrollTarget - scrollCurrent) * ease;
    if (scrollTarget - scrollCurrent > -0.25f &&
        scrollTarget - scrollCurrent < 0.25f)
        scrollCurrent = scrollTarget;
    ImGui::SetScrollY(scrollCurrent);
    scrollApplied = scrollCurrent;

    // Wheel over the page only switches pages when there is nothing to
    // scroll; otherwise the wheel keeps its native scroll behaviour above.
    if (!pageScrollable && ImGui::IsWindowHovered() && io.MouseWheel != 0.0f)
    {
        wheelStep += io.MouseWheel;
        if (wheelStep >= 0.5f)
            switchPage(page - 1);
        else if (wheelStep <= -0.5f)
            switchPage(page + 1);
    }
    pageScrollable = scrollMax > 0.5f;

    ImGui::EndChild();
    ImGui::PopStyleVar(); // alpha
    ImGui::PopStyleVar(); // padding

    hooks::SetRenderStage(hooks::kStageMenuEnd);
    ImGui::End();
    ImGui::PopStyleVar(); // WindowPadding
    ImGui::PopStyleVar(); // Alpha

    // ------------------------------------------------------------------
    // Marked players get their own scoreboard window: it shares the main
    // menu's INS open state and fade (so both appear/disappear together)
    // while keeping a separate position and size.
    // ------------------------------------------------------------------
    if (openAnim > 0.001f)
    {
        ImGui::SetNextWindowSize(ImVec2(430.0f * uiScale, 320.0f * uiScale),
                                 ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(858.0f * uiScale, 80.0f * uiScale),
                                ImGuiCond_FirstUseEver);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, openAnim);
        if (ImGui::Begin("MifiInj Marks", pOpen,
                         ImGuiWindowFlags_NoCollapse))
            DrawMarkedScoreboard();
        ImGui::End();
        ImGui::PopStyleVar();
    }

    hooks::SetRenderStage(hooks::kStageMenu);
}

void ReleaseIcons()
{
    IconTex* all[] = { &g_icons.visuals, &g_icons.aimbot, &g_icons.misc,
                       &g_icons.config,  &g_icons.language, &g_icons.unload };
    for (IconTex* icon : all)
    {
        if (icon->tex != nullptr)
            icon->tex->Release();
        icon->tex = nullptr;
        icon->w = icon->h = 0;
    }
    g_icons.dev = nullptr;
    g_icons.resets = 0;
    g_icons.attempted = false;
}

} // namespace menu
