#include "esp.h"
#include "tf2_sdk.h"
#include "hooks.h"
#include "diag_log.h"
#include "events.h"
#include "marked.h"

#include <windows.h>
#include <mmsystem.h>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>

#include <vector>
#include "imgui.h"

#pragma comment(lib, "winmm.lib")

// ---------------------------------------------------------------------------
// TF2 player ESP.
//
// Pipeline per frame:
//   1. resolve IVEngineClient + IClientEntityList   (tf2::Init)
//   2. cache the view matrix (netvar-built) + screen size ONCE per frame
//   3. walk entities 1..64 (hard cap; players live at fixed indices 1..N)
//   4. read netvars with SEH guard (entity memory can move mid-frame)
//   5. project the collision AABB (per-class accurate, handles crouch) and
//      draw box / health / texts / snapline on the background draw list.
//
// TF2 units: 16 units = 1 foot => 1 unit = 0.01905 m exactly.
// ---------------------------------------------------------------------------
namespace esp
{
    Settings g_settings;

    // Engine name + persistent mark state, cached per player slot. Declared
    // here so the drawing helpers inside the anonymous namespace can use it.
    struct CachedIdentity
    {
        char name[64] = {};
        bool marked = false;
    };
    const CachedIdentity& PlayerIdentity(int index);

namespace
{
    constexpr float kUnitsToMeters = 0.01905f;

    // TF2 team palette.
    constexpr ImU32 kTeamRedColor = IM_COL32(224, 85, 58, 255);   // RED
    constexpr ImU32 kTeamBluColor = IM_COL32(88, 152, 217, 255);  // BLU

    // All ESP metrics derive from the UI font so the whole overlay scales
    // with the resolution (hooks.cpp rasterizes the font per display height;
    // 13 px is the reference size at 1080p).
    float UiScale() { return ImGui::GetFontSize() / 13.0f; }

    // Error codes shared with Diag::lastError.
    enum PipelineError
    {
        kErrNone        = 0,
        kErrNoSdk       = 1,
        kErrNotInGame   = 2,
        kErrNoLocal     = 3,
        kErrNoMatrix    = 4,
    };

    Diag g_diag;

    // Per-frame drop/path counters, aggregated into the periodic pipeline
    // log so a missing-ESP report can be traced to the exact gate.
    int g_dropBehind  = 0; // DrawPlayer: all box corners behind the camera
    int g_dropSmall   = 0; // DrawPlayer: degenerate (<1 px) projection
    int g_poseDraws   = 0; // DrawModelOverlay: rendered skeleton pose path
    int g_fbDraws     = 0; // DrawModelOverlay: collision-box fallback path

    // -----------------------------------------------------------------------
    // Safe memory access (we are in-process, but entity data can move while
    // the render thread walks the list - SEH turns a bad pointer into skip).
    // POD-only so /EHsc unwinding rules are not violated inside __try.
    // -----------------------------------------------------------------------
    template <typename T>
    bool SafeRead(const void* address, T* out)
    {
        __try
        {
            *out = *static_cast<const T*>(address);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    template <typename T>
    bool SafeWrite(void* address, const T& value)
    {
        __try
        {
            *static_cast<T*>(address) = value;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool SafeReadVec3(const void* address, tf2::Vector3* out)
    {
        __try
        {
            const float* src = static_cast<const float*>(address);
            out->x = src[0];
            out->y = src[1];
            out->z = src[2];
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    // Everything read from one player entity, in one POD blob so the SEH
    // helpers stay usable.
    struct PlayerSnapshot
    {
        void*        entity = nullptr;
        int          index = 0;
        int          team = 0;
        int          health = 0;
        int          cls = 0;
        std::uint8_t lifeState = 1;
        float        simTime = 0.0f;
        tf2::Vector3 origin{};
        tf2::Vector3 mins{};
        tf2::Vector3 maxs{};
    };

    bool ReadPlayer(void* entity, int index, PlayerSnapshot* out)
    {
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(entity);

        if (!SafeRead<std::uint8_t>(
                reinterpret_cast<const void*>(base + tf2::netvars::m_lifeState),
                &out->lifeState))
            return false;
        if (!SafeRead<int>(
                reinterpret_cast<const void*>(base + tf2::netvars::m_iTeamNum),
                &out->team))
            return false;
        if (!SafeRead<int>(
                reinterpret_cast<const void*>(base + tf2::netvars::m_iHealth),
                &out->health))
            return false;
        if (!SafeRead<int>(
                reinterpret_cast<const void*>(base + tf2::netvars::m_iClass),
                &out->cls))
            return false;
        if (!SafeReadVec3(
                reinterpret_cast<const void*>(base + tf2::netvars::m_vecOrigin),
                &out->origin))
            return false;
        if (!SafeReadVec3(
                reinterpret_cast<const void*>(base + tf2::netvars::m_CollisionMins),
                &out->mins))
            return false;
        if (!SafeReadVec3(
                reinterpret_cast<const void*>(base + tf2::netvars::m_CollisionMaxs),
                &out->maxs))
            return false;
        if (!SafeRead<float>(
                reinterpret_cast<const void*>(base + tf2::netvars::m_flSimulationTime),
                &out->simTime))
            out->simTime = 0.0f;

        out->index = index;
        out->entity = entity;

        // Reject dangling entities whose coordinates read back as NaN/inf:
        // downstream range comparisons treat NaN as "in range" in some paths
        // and would promote an invalid snapshot to a target candidate.
        if (!std::isfinite(out->origin.x) || !std::isfinite(out->origin.y) ||
            !std::isfinite(out->origin.z) ||
            !std::isfinite(out->mins.z) || !std::isfinite(out->maxs.z))
            return false;

        // Sanity gate: real players are RED/BLU, alive, with a known class
        // and sane collision bounds. Anything else is a dangling entity.
        if (out->team != tf2::kTeamRED && out->team != tf2::kTeamBLU)
            return false;
        if (out->lifeState != 0 || out->health <= 0)
            return false;
        if (out->cls < tf2::kClassScout || out->cls > tf2::kClassEngineer)
            return false;
        if (out->maxs.z <= out->mins.z || out->maxs.z > 200.0f)
            return false;
        return true;
    }

    // -----------------------------------------------------------------------
    // Movement estimation.
    //
    // m_vecVelocity is not reliable for remote players (Source does not
    // network a player's velocity), so velocity is derived from the position
    // delta between two snapshots, normalised by m_flSimulationTime. That
    // keeps the estimate independent of the render frame rate. A single
    // packet is noisy, so the new sample is blended in.
    // -----------------------------------------------------------------------
    struct MotionSample
    {
        float ox = 0.0f, oy = 0.0f, oz = 0.0f;
        float simTime = 0.0f;
        float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    };
    MotionSample g_motion[65];

    void UpdateMotion(const PlayerSnapshot& p)
    {
        if (p.index <= 0 || p.index > 64 || p.simTime <= 0.0f)
            return;
        MotionSample& m = g_motion[p.index];
        if (m.simTime <= 0.0f)
        {
            m.ox = p.origin.x;
            m.oy = p.origin.y;
            m.oz = p.origin.z;
            m.simTime = p.simTime;
            return;
        }

        const float dt = p.simTime - m.simTime;
        if (dt <= 0.0005f)
            return; // same snapshot, nothing new to integrate

        if (dt < 0.5f) // longer gaps are respawns / teleports
        {
            const float vx = (p.origin.x - m.ox) / dt;
            const float vy = (p.origin.y - m.oy) / dt;
            const float vz = (p.origin.z - m.oz) / dt;
            const float speed2 = vx * vx + vy * vy + vz * vz;
            // A teleport would otherwise produce thousands of units/sec and
            // aim several metres away for the next second.
            if (std::isfinite(speed2) && speed2 < 2500.0f * 2500.0f)
            {
                // A target that has stopped (or only jitters by packet noise)
                // must not carry residual lead: snap to zero instead of
                // blending, otherwise the projectile solver keeps aiming at a
                // "predicted" point long after the enemy came to rest.
                constexpr float kStopSpeed = 20.0f;
                if (speed2 < kStopSpeed * kStopSpeed)
                {
                    m.vx = m.vy = m.vz = 0.0f;
                }
                else
                {
                    constexpr float kBlend = 0.5f;
                    m.vx += (vx - m.vx) * kBlend;
                    m.vy += (vy - m.vy) * kBlend;
                    m.vz += (vz - m.vz) * kBlend;
                }
            }
            else
            {
                m.vx = m.vy = m.vz = 0.0f;
            }
        }
        else
        {
            m.vx = m.vy = m.vz = 0.0f;
        }

        m.ox = p.origin.x;
        m.oy = p.origin.y;
        m.oz = p.origin.z;
        m.simTime = p.simTime;
    }

    bool VelocityOf(int index, float out[3])
    {
        if (index <= 0 || index > 64 || out == nullptr)
            return false;
        const MotionSample& m = g_motion[index];
        out[0] = m.vx;
        out[1] = m.vy;
        out[2] = m.vz;
        return m.simTime > 0.0f;
    }

    // -----------------------------------------------------------------------
    // Frame-cached view matrix + screen size; WorldToScreen for this frame.
    // -----------------------------------------------------------------------
    struct FrameCamera
    {
        tf2::VMatrix view{};
        int screenW = 0;
        int screenH = 0;
        bool valid = false;
    };

    bool ProjectPoint(const FrameCamera& cam, const tf2::Vector3& world,
                      float& sx, float& sy)
    {
        const float w = cam.view.m[3][0] * world.x +
                        cam.view.m[3][1] * world.y +
                        cam.view.m[3][2] * world.z + cam.view.m[3][3];
        if (w < 0.001f)
            return false;

        const float x = cam.view.m[0][0] * world.x +
                        cam.view.m[0][1] * world.y +
                        cam.view.m[0][2] * world.z + cam.view.m[0][3];
        const float y = cam.view.m[1][0] * world.x +
                        cam.view.m[1][1] * world.y +
                        cam.view.m[1][2] * world.z + cam.view.m[1][3];

        sx = (cam.screenW * 0.5f) * (1.0f + x / w);
        sy = (cam.screenH * 0.5f) * (1.0f - y / w);

        // A degenerate matrix or non-finite world coordinate must never
        // reach the draw list - NaN vertices crash some D3D9 drivers.
        if (!std::isfinite(sx) || !std::isfinite(sy))
            return false;
        return true;
    }

    // -----------------------------------------------------------------------
    // Color helpers
    // -----------------------------------------------------------------------
    ImU32 HealthColor(int health, int maxHealth)
    {
        float frac = maxHealth > 0
            ? static_cast<float>(health) / static_cast<float>(maxHealth)
            : 0.0f;
        frac = std::clamp(frac, 0.0f, 1.0f);
        // green (0.29,0.83,0.35) -> red (0.92,0.25,0.22)
        return IM_COL32(static_cast<int>(255 * (0.29f + (0.92f - 0.29f) * (1.0f - frac))),
                        static_cast<int>(255 * (0.83f - (0.83f - 0.25f) * (1.0f - frac))),
                        static_cast<int>(255 * (0.35f + (0.22f - 0.35f) * (1.0f - frac))),
                        255);
    }

    ImU32 RainbowColor(float shift)
    {
        const double t = ImGui::GetTime() * 0.7 + shift;
        float r = 0, g = 0, b = 0;
        // HSV hue cycle at full sat/value.
        const float h = static_cast<float>(std::fmod(t, 1.0));
        const int   i = static_cast<int>(h * 6.0f);
        const float f = h * 6.0f - i;
        switch (i % 6)
        {
            case 0: r = 1; g = f; b = 0; break;
            case 1: r = 1 - f; g = 1; b = 0; break;
            case 2: r = 0; g = 1; b = f; break;
            case 3: r = 0; g = 1 - f; b = 1; break;
            case 4: r = f; g = 0; b = 1; break;
            default: r = 1; g = 0; b = 1 - f; break;
        }
        return IM_COL32(int(r * 255), int(g * 255), int(b * 255), 255);
    }

    ImU32 TeamColor(int team)
    {
        return team == tf2::kTeamBLU ? kTeamBluColor : kTeamRedColor;
    }

    ImU32 WithAlpha(ImU32 color, int alpha)
    {
        return (color & 0x00FFFFFFu) | (static_cast<ImU32>(alpha) << 24);
    }

    // -----------------------------------------------------------------------
    // Drawing pieces
    // -----------------------------------------------------------------------
    void DrawHealthBar(ImDrawList* dl, float x, float y, float height,
                       int health, int maxHealth, float uiScale)
    {
        const float barW = 3.5f * uiScale;
        const float frac = std::clamp(
            maxHealth > 0 ? static_cast<float>(health) / maxHealth : 0.0f,
            0.0f, 1.0f);

        const float bx = x - 6.0f * uiScale;
        // Unfilled part stays translucent grey so the solid black fill is
        // still readable as a fraction, with a thin light border.
        dl->AddRectFilled(ImVec2(bx - 1.0f, y - 1.0f),
                          ImVec2(bx + barW + 1.0f, y + height + 1.0f),
                          IM_COL32(70, 70, 70, 120), 0.0f);
        // Solid black fill, anchored to the bottom.
        const float fillY = y + height * (1.0f - frac);
        if (frac > 0.0f)
        {
            dl->AddRectFilled(ImVec2(bx, fillY), ImVec2(bx + barW, y + height),
                              IM_COL32(0, 0, 0, 255));
        }
        dl->AddRect(ImVec2(bx - 1.0f, y - 1.0f),
                    ImVec2(bx + barW + 1.0f, y + height + 1.0f),
                    IM_COL32(255, 255, 255, 110), 0.0f, 0, 1.0f);
    }

    // -----------------------------------------------------------------------
    // Model overlay: the player's real pose painted from the model hitboxes.
    // Each hitbox is an oriented world-space box, so filling its projected
    // convex hull follows the limbs and head instead of a bounding rectangle.
    // Read-only: nothing in the game's render state is touched.
    // -----------------------------------------------------------------------
    float Cross2D(const ImVec2& o, const ImVec2& a, const ImVec2& b)
    {
        return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
    }

    // Andrew's monotone chain over at most 8 points; reorders `pts` in place.
    int ConvexHull(ImVec2* pts, int n)
    {
        for (int i = 1; i < n; ++i) // insertion sort by x, then y
        {
            const ImVec2 key = pts[i];
            int j = i - 1;
            while (j >= 0 && (pts[j].x > key.x ||
                              (pts[j].x == key.x && pts[j].y > key.y)))
            {
                pts[j + 1] = pts[j];
                --j;
            }
            pts[j + 1] = key;
        }
        if (n < 3)
            return n;

        ImVec2 hull[16];
        int k = 0;
        for (int i = 0; i < n; ++i)
        {
            while (k >= 2 && Cross2D(hull[k - 2], hull[k - 1], pts[i]) <= 0.0f)
                --k;
            hull[k++] = pts[i];
        }
        const int lower = k + 1;
        for (int i = n - 2; i >= 0; --i)
        {
            while (k >= lower &&
                   Cross2D(hull[k - 2], hull[k - 1], pts[i]) <= 0.0f)
                --k;
            hull[k++] = pts[i];
        }

        const int count = k - 1; // last point duplicates the first
        for (int i = 0; i < count; ++i)
            pts[i] = hull[i];
        return count;
    }

    // -----------------------------------------------------------------------
    // Silhouette union helpers. Hitboxes overlap heavily (chest, pelvis,
    // limbs), so filling each projected hull independently produced internal
    // edges and double-blended patches. The union drops edges buried inside
    // another hull and chains the rest into closed loops, which are then
    // filled and outlined once.
    // -----------------------------------------------------------------------
    struct ProjectedHull
    {
        ImVec2 p[16];
        int    n = 0;
    };

    // True only when q is meaningfully inside the convex hull; boundary points
    // are not "inside", so a hull's own edges survive the buried-edge test.
    bool StrictlyInside(const ProjectedHull& h, const ImVec2& q)
    {
        if (h.n < 3)
            return false;
        int sign = 0;
        for (int i = 0; i < h.n; ++i)
        {
            const ImVec2& a = h.p[i];
            const ImVec2& b = h.p[(i + 1) % h.n];
            const float ex = b.x - a.x;
            const float ey = b.y - a.y;
            const float len = std::sqrt(ex * ex + ey * ey);
            if (len < 0.001f)
                continue;
            const float d = (ex * (q.y - a.y) - ey * (q.x - a.x)) / len;
            if (std::fabs(d) <= 0.25f) // on (or outside) this edge
                return false;
            const int s = d > 0.0f ? 1 : -1;
            if (sign == 0)
                sign = s;
            else if (s != sign)
                return false;
        }
        return sign != 0;
    }

    struct Seg2D
    {
        ImVec2 a, b;
        int    owner;
    };

    // Proper crossing parameter along a->b; touching endpoints are ignored.
    bool SegmentCrossing(const ImVec2& a, const ImVec2& b, const ImVec2& q,
                         const ImVec2& q2, float& t)
    {
        const float rx = b.x - a.x, ry = b.y - a.y;
        const float sx = q2.x - q.x, sy = q2.y - q.y;
        const float den = rx * sy - ry * sx;
        if (std::fabs(den) < 1e-6f)
            return false;
        const float qpx = q.x - a.x, qpy = q.y - a.y;
        t = (qpx * sy - qpy * sx) / den;
        const float u = (qpx * ry - qpy * rx) / den;
        return t > 1e-4f && t < 1.0f - 1e-4f && u > 1e-4f && u < 1.0f - 1e-4f;
    }

    void DrawModelOverlay(ImDrawList* dl, void* entity, const FrameCamera& cam,
                          ImU32 accent)
    {
        if (entity == nullptr)
            return;

        tf2::HitboxBox boxes[tf2::kHitboxLimit];
        int count = 0;
        // The hitboxes come from the renderer's cached bone pose, which is
        // only refreshed while the model is actually drawn and is never filled
        // in for a player that stayed out of view. Neither case may drop the
        // ESP: the networked collision box still tracks the live origin, so
        // fall back to it when the pose is missing or frozen.
        bool useHitboxes =
            tf2::GetHitboxBoxes(entity, boxes, tf2::kHitboxLimit, &count) &&
            count > 0;

        const auto base = reinterpret_cast<std::uintptr_t>(entity);
        tf2::Vector3 origin{};
        if (!SafeReadVec3(reinterpret_cast<const void*>(
                              base + tf2::netvars::m_vecOrigin),
                          &origin))
            return;

        if (useHitboxes)
        {
            float cx = 0.0f, cy = 0.0f, cz = 0.0f, n = 0.0f;
            for (int b = 0; b < count; ++b)
                for (int c = 0; c < 8; ++c)
                {
                    cx += boxes[b].corners[c][0];
                    cy += boxes[b].corners[c][1];
                    cz += boxes[b].corners[c][2];
                    n += 1.0f;
                }
            if (n > 0.0f)
            {
                cx /= n; cy /= n; cz /= n;
                const float dx = cx - origin.x;
                const float dy = cy - origin.y;
                const float dz = cz - origin.z;
                // A live pose is centred on the entity horizontally (only
                // animation swing moves the average) and sits ~45 units above
                // the feet, so a horizontal disagreement means the cached
                // pose belongs to an older origin. Snapping early keeps far
                // players' silhouettes moving with them instead of hanging at
                // the last rendered spot.
                if (dx * dx + dy * dy > 48.0f * 48.0f ||
                    std::fabs(dz) > 120.0f)
                    useHitboxes = false;
            }
        }

        if (!useHitboxes)
        {
            tf2::Vector3 mins{}, maxs{};
            if (!SafeReadVec3(reinterpret_cast<const void*>(
                                  base + tf2::netvars::m_CollisionMins),
                              &mins) ||
                !SafeReadVec3(reinterpret_cast<const void*>(
                                  base + tf2::netvars::m_CollisionMaxs),
                              &maxs) ||
                maxs.z <= mins.z || maxs.z > 200.0f)
                return;

            int k = 0;
            for (int xi = 0; xi < 2; ++xi)
                for (int yi = 0; yi < 2; ++yi)
                    for (int zi = 0; zi < 2; ++zi)
                    {
                        boxes[0].corners[k][0] =
                            origin.x + (xi ? maxs.x : mins.x);
                        boxes[0].corners[k][1] =
                            origin.y + (yi ? maxs.y : mins.y);
                        boxes[0].corners[k][2] =
                            origin.z + (zi ? maxs.z : mins.z);
                        ++k;
                    }
            count = 1;
        }

        const ImU32 edge = WithAlpha(accent, 180);
        const float th = 0.9f * UiScale();

        // ---- 1) project and hull every hitbox ---------------------------
        ProjectedHull hulls[32];
        int hullCount = 0;
        for (int b = 0; b < count && hullCount < 32; ++b)
        {
            ImVec2 pts[8];
            int pn = 0;
            for (int c = 0; c < 8; ++c)
            {
                const tf2::Vector3 p{ boxes[b].corners[c][0],
                                      boxes[b].corners[c][1],
                                      boxes[b].corners[c][2] };
                float sx = 0.0f, sy = 0.0f;
                if (!ProjectPoint(cam, p, sx, sy))
                    break; // corner crossed the near plane
                pts[pn++] = ImVec2(sx, sy);
            }
            if (pn < 8)
                continue;

            const int hn = ConvexHull(pts, pn);
            if (hn < 3)
                continue;
            ProjectedHull& h = hulls[hullCount++];
            h.n = std::min(hn, 16);
            for (int k = 0; k < h.n; ++k)
                h.p[k] = pts[k];
        }
        if (hullCount == 0)
            return;

        // ---- 2) split every hull edge at crossings with other hulls -----
        static std::vector<Seg2D> subs;
        static std::vector<float> ts;
        static std::vector<Seg2D> border;
        subs.clear();
        border.clear();

        for (int h = 0; h < hullCount; ++h)
        {
            for (int i = 0; i < hulls[h].n; ++i)
            {
                const ImVec2 a = hulls[h].p[i];
                const ImVec2 b = hulls[h].p[(i + 1) % hulls[h].n];
                const float dx = b.x - a.x, dy = b.y - a.y;
                if (dx * dx + dy * dy < 0.01f)
                    continue;

                ts.clear();
                for (int oh = 0; oh < hullCount; ++oh)
                {
                    if (oh == h)
                        continue;
                    for (int j = 0; j < hulls[oh].n; ++j)
                    {
                        float t = 0.0f;
                        if (SegmentCrossing(a, b, hulls[oh].p[j],
                                            hulls[oh].p[(j + 1) % hulls[oh].n],
                                            t))
                            ts.push_back(t);
                    }
                }
                std::sort(ts.begin(), ts.end());

                float prev = 0.0f;
                for (size_t k = 0; k <= ts.size(); ++k)
                {
                    const float next = (k < ts.size()) ? ts[k] : 1.0f;
                    if (next - prev > 1e-4f)
                    {
                        Seg2D s;
                        s.a = ImVec2(a.x + dx * prev, a.y + dy * prev);
                        s.b = ImVec2(a.x + dx * next, a.y + dy * next);
                        s.owner = h;
                        subs.push_back(s);
                    }
                    prev = next;
                }
            }
        }

        // ---- 3) keep only segments not buried inside another hull -------
        for (const Seg2D& s : subs)
        {
            const ImVec2 mid((s.a.x + s.b.x) * 0.5f,
                             (s.a.y + s.b.y) * 0.5f);
            bool buried = false;
            for (int h = 0; h < hullCount; ++h)
            {
                if (h == s.owner)
                    continue;
                if (StrictlyInside(hulls[h], mid))
                {
                    buried = true;
                    break;
                }
            }
            if (!buried)
                border.push_back(s);
        }
        if (border.empty())
            return;

        // ---- 4) glow instead of fill ------------------------------------
        // Three widening, fading passes over the surviving border give a soft
        // halo around the silhouette; the interior stays fully transparent.
        const ImU32 glowFar  = WithAlpha(accent, 22);
        const ImU32 glowNear = WithAlpha(accent, 64);
        for (const Seg2D& s : border)
            dl->AddLine(s.a, s.b, glowFar, th * 5.0f);
        for (const Seg2D& s : border)
            dl->AddLine(s.a, s.b, glowNear, th * 2.6f);
        for (const Seg2D& s : border)
            dl->AddLine(s.a, s.b, edge, th);
        if (useHitboxes)
            ++g_poseDraws;
        else
            ++g_fbDraws;
    }

    void DrawSnapline(ImDrawList* dl, const ImVec2& from, int origin,
                      int screenW, int screenH, ImU32 color)
    {
        ImVec2 target(from.x, static_cast<float>(screenH));
        if (origin == kSnapCenter)
            target = ImVec2(screenW * 0.5f, screenH * 0.5f);
        else if (origin == kSnapTop)
            target = ImVec2(screenW * 0.5f, 0.0f);
        dl->AddLine(from, target, color, 0.7f * UiScale());
    }

    void DrawTextShadowed(ImDrawList* dl, const ImVec2& pos, ImU32 color,
                          const char* text)
    {
        const float u = UiScale();
        dl->AddText(ImVec2(pos.x + u, pos.y + u),
                    IM_COL32(0, 0, 0, 200), text);
        dl->AddText(pos, color, text);
    }

    // -----------------------------------------------------------------------
    // Skeleton: one line per bone -> parent segment, using the bone graph and
    // this frame's cached world-space bone translations. Tiny segments
    // (fingers, toes, face) and zeroed attachment bones are skipped so the
    // result reads as a body instead of a hairball.
    // -----------------------------------------------------------------------
    void DrawSkeleton(ImDrawList* dl, void* entity, const FrameCamera& cam,
                      ImU32 color)
    {
        tf2::Skeleton skel;
        if (!tf2::GetSkeleton(entity, &skel))
            return;

        const float uiScale = UiScale();
        const ImU32 lineColor = (color & 0x00FFFFFFu) | (0xCCu << 24);
        const float thickness = 0.9f * uiScale;

        for (int i = 1; i < skel.count; ++i)
        {
            const int parent = skel.parent[i];
            if (parent < 0 || parent >= skel.count)
                continue;

            const float* a = skel.pos[parent];
            const float* b = skel.pos[i];
            const float dx = b[0] - a[0];
            const float dy = b[1] - a[1];
            const float dz = b[2] - a[2];
            const float len2 = dx * dx + dy * dy + dz * dz;
            if (len2 < 1.0f || len2 > 40000.0f) // <1 unit or >200 units
                continue;

            const tf2::Vector3 pa = { a[0], a[1], a[2] };
            const tf2::Vector3 pb = { b[0], b[1], b[2] };
            float ax = 0, ay = 0, bx = 0, by = 0;
            if (!ProjectPoint(cam, pa, ax, ay) ||
                !ProjectPoint(cam, pb, bx, by))
                continue;

            dl->AddLine(ImVec2(ax, ay), ImVec2(bx, by), lineColor, thickness);
        }
    }

    // -----------------------------------------------------------------------
    // Full hitbox overlay: every box in the model's active hitbox set, drawn
    // as the 12 edges of its oriented box transformed into world space.
    // -----------------------------------------------------------------------
    void DrawHitboxes(ImDrawList* dl, void* entity, const FrameCamera& cam,
                      ImU32 color)
    {
        if (entity == nullptr)
            return;

        tf2::HitboxBox boxes[tf2::kHitboxLimit];
        int count = 0;
        if (!tf2::GetHitboxBoxes(entity, boxes, tf2::kHitboxLimit, &count))
            return;

        // Corner bits: x = 1, y = 2, z = 4 (same order as the SDK helper).
        static const int kEdges[12][2] = {
            { 0, 1 }, { 1, 3 }, { 3, 2 }, { 2, 0 }, // bottom face
            { 4, 5 }, { 5, 7 }, { 7, 6 }, { 6, 4 }, // top face
            { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 }, // vertical edges
        };

        const float uiScale  = UiScale();
        const float thickness = 0.7f * uiScale;
        const ImU32 lineColor = (color & 0x00FFFFFFu) | (0xB4u << 24);

        for (int i = 0; i < count; ++i)
        {
            float sx[8] = {}, sy[8] = {};
            bool  ok[8] = {};
            for (int c = 0; c < 8; ++c)
            {
                const tf2::Vector3 p{ boxes[i].corners[c][0],
                                      boxes[i].corners[c][1],
                                      boxes[i].corners[c][2] };
                ok[c] = ProjectPoint(cam, p, sx[c], sy[c]);
            }
            for (const auto& edge : kEdges)
            {
                if (!ok[edge[0]] || !ok[edge[1]])
                    continue; // clip edges that cross the near plane
                dl->AddLine(ImVec2(sx[edge[0]], sy[edge[0]]),
                            ImVec2(sx[edge[1]], sy[edge[1]]),
                            lineColor, thickness);
            }
        }
    }

    // -----------------------------------------------------------------------
    // Per-player draw
    // -----------------------------------------------------------------------
    void DrawPlayer(const PlayerSnapshot& p, const FrameCamera& cam,
                    float distanceMeters, const char* name)
    {
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        const Settings& s = g_settings;
        const float uiScale = UiScale();

        // Project the 8 corners of the collision AABB (mins/maxs are
        // relative to the origin, i.e. the feet position).
        float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
        int   projected = 0;
        const tf2::Vector3 corners[8] = {
            { p.origin.x + p.mins.x, p.origin.y + p.mins.y, p.origin.z + p.mins.z },
            { p.origin.x + p.maxs.x, p.origin.y + p.mins.y, p.origin.z + p.mins.z },
            { p.origin.x + p.mins.x, p.origin.y + p.maxs.y, p.origin.z + p.mins.z },
            { p.origin.x + p.maxs.x, p.origin.y + p.maxs.y, p.origin.z + p.mins.z },
            { p.origin.x + p.mins.x, p.origin.y + p.mins.y, p.origin.z + p.maxs.z },
            { p.origin.x + p.maxs.x, p.origin.y + p.mins.y, p.origin.z + p.maxs.z },
            { p.origin.x + p.mins.x, p.origin.y + p.maxs.y, p.origin.z + p.maxs.z },
            { p.origin.x + p.maxs.x, p.origin.y + p.maxs.y, p.origin.z + p.maxs.z },
        };
        for (const tf2::Vector3& c : corners)
        {
            float sx = 0, sy = 0;
            if (!ProjectPoint(cam, c, sx, sy))
                continue; // corner crossed the near plane - keep the others
            ++projected;
            minx = std::min(minx, sx);
            miny = std::min(miny, sy);
            maxx = std::max(maxx, sx);
            maxy = std::max(maxy, sy);
        }
        // Dropping the whole player as soon as ONE corner went behind the
        // camera made close/partly-off-screen players blink in and out; only a
        // box with no usable corners is really unprojectable.
        if (projected < 4)
        {
            ++g_dropBehind;
            return;
        }

        const float w = maxx - minx;
        const float h = maxy - miny;
        // Only skip truly degenerate projections. The old 4x6 px minimum
        // (9 px tall after uiScale) silently deleted every player past ~90 m
        // - exactly the "distant enemies have no ESP" report - while the glow
        // outline itself stays visible as a small halo at any distance.
        if (w < 1.0f || h < 1.0f)
        {
            ++g_dropSmall;
            return;
        }

        // Accent color.
        ImU32 accent;
        if (s.colorMode == kColorRainbow)
            accent = RainbowColor(static_cast<float>(p.index) * 0.13f);
        else if (s.colorMode == kColorHealth)
            accent = HealthColor(p.health, tf2::ClassBaseHealth(p.cls));
        else
            accent = s.teamColors
                         ? TeamColor(p.team)
                         : ImGui::ColorConvertFloat4ToU32(s.accentColor);

        // Persistently marked players override every palette with the marker
        // yellow, so they stay identifiable across matches.
        if (PlayerIdentity(p.index).marked)
            accent = IM_COL32(255, 214, 0, 255);

        // Skeleton / hitbox wires first so the filled model stays readable.
        if (s.skeleton && p.entity != nullptr)
            DrawSkeleton(dl, p.entity, cam, accent);
        if (s.hitboxes && p.entity != nullptr)
            DrawHitboxes(dl, p.entity, cam, accent);

        // Model overlay in place of the old box: the player's own hitboxes.
        DrawModelOverlay(dl, p.entity, cam, accent);

        // Feet-level movement prediction: a line from the target's feet to
        // where the estimate says it will be in predictTime seconds, with a
        // dot marking the predicted spot.
        if (s.prediction && s.predictTime > 0.0f)
        {
            float vel[3] = {};
            if (VelocityOf(p.index, vel))
            {
                const tf2::Vector3 from{ p.origin.x, p.origin.y,
                                         p.origin.z + 2.0f };
                const tf2::Vector3 to{
                    from.x + vel[0] * s.predictTime,
                    from.y + vel[1] * s.predictTime,
                    from.z + vel[2] * s.predictTime };
                float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                if (ProjectPoint(cam, from, x0, y0) &&
                    ProjectPoint(cam, to, x1, y1))
                {
                    const ImU32 lineCol =
                        (accent & 0x00FFFFFFu) | (150u << 24);
                    dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), lineCol,
                                1.6f * uiScale);
                    dl->AddCircleFilled(ImVec2(x1, y1), 3.0f * uiScale,
                                        accent);
                    dl->AddCircle(ImVec2(x1, y1), 5.5f * uiScale, lineCol,
                                  0, 1.2f * uiScale);
                }
            }
        }

        // Health bar (solid black fill) at the left edge.
        if (s.healthBar)
            DrawHealthBar(dl, minx, miny, h, p.health,
                          tf2::ClassBaseHealth(p.cls), uiScale);

        // All text lives in one vertical column on the right edge of the
        // projected player bounds: name, class, distance.
        const float centerX = (minx + maxx) * 0.5f;
        {
            struct InfoLine
            {
                char  text[64];
                ImU32 color;
            };
            InfoLine lines[3];
            int count = 0;
            if (s.name && name != nullptr && name[0] != '\0')
            {
                std::snprintf(lines[count].text, sizeof(lines[count].text),
                              "%s", name);
                lines[count].color = IM_COL32(255, 255, 255, 255);
                ++count;
            }
            const char* clsName = tf2::ClassName(p.cls);
            if (s.classText && clsName != nullptr)
            {
                std::snprintf(lines[count].text, sizeof(lines[count].text),
                              "%s", clsName);
                lines[count].color = IM_COL32(235, 235, 235, 235);
                ++count;
            }
            if (s.distanceText)
            {
                std::snprintf(lines[count].text, sizeof(lines[count].text),
                              "%.1fm", distanceMeters);
                lines[count].color = IM_COL32(220, 220, 220, 220);
                ++count;
            }
            if (count > 0)
            {
                float maxW = 0.0f;
                for (int i = 0; i < count; ++i)
                    maxW = std::max(maxW,
                                    ImGui::CalcTextSize(lines[i].text).x);
                const float gap = 7.0f * uiScale;
                float listX = maxx + gap;
                if (listX + maxW > static_cast<float>(cam.screenW))
                    listX = minx - gap - maxW; // keep it on screen
                const float lineH = ImGui::GetTextLineHeight() + 1.0f;
                float listY = miny;
                for (int i = 0; i < count; ++i)
                {
                    DrawTextShadowed(dl, ImVec2(listX, listY),
                                     lines[i].color, lines[i].text);
                    listY += lineH;
                }
            }
        }

        // Head ring: approximate head center sits ~85% up the bounds.
        if (s.headRing)
        {
            const float radius = std::clamp(w * 0.12f,
                                            4.0f * uiScale, 18.0f * uiScale);
            dl->AddCircle(ImVec2(centerX, miny + h * 0.15f), radius,
                          WithAlpha(accent, 220), 0, 0.8f * uiScale);
        }

        // Snapline from the bottom of the bounds.
        if (s.snapline)
            DrawSnapline(dl, ImVec2(centerX, maxy), s.snapOrigin,
                         cam.screenW, cam.screenH,
                         ImGui::ColorConvertFloat4ToU32(s.snapColor));
    }

} // anonymous namespace

namespace
{
    // Every ~2 s: snapshot of the data pipeline into the log file.
    void MaybeLogPipeline()
    {
        static unsigned frameCounter = 0;
        if (++frameCounter < 120)
            return;
        frameCounter = 0;

        const hooks::HookDiag hd = hooks::GetDiag();
        diaglog::Line(
            "pipeline: sdk=%d ingame=%d matrix=%d maxClients=%d local=%d "
            "team=%d seen=%d drawn=%d behind=%d small=%d pose=%d fb=%d "
            "endscene=%lu initErr=%d",
            g_diag.sdkReady ? 1 : 0, g_diag.inGame ? 1 : 0,
            g_diag.matrixOk ? 1 : 0, g_diag.maxClients, g_diag.localIndex,
            g_diag.localTeam, g_diag.playersSeen, g_diag.playersDrawn,
            g_dropBehind, g_dropSmall, g_poseDraws, g_fbDraws,
            hd.endSceneHits, hd.initError);
    }
}

    // One nearby player as seen by the radar: world position + team only, the
    // height difference is ignored (the dial is top-down).
    struct RadarBlip
    {
        tf2::Vector3 pos;
        int team = 0;
    };

    // Bottom-left top-down radar, monochrome: square-cornered pure black
    // panel with white grid. The dial rotates with the local view yaw so
    // "up" is always where the player is looking; blips outside radarRange
    // are pinned to the rim instead of disappearing. Enemies plot white,
    // teammates dim grey.
    void DrawRadar(const tf2::Vector3& local, float yaw,
                   const std::vector<RadarBlip>& blips, int localTeam,
                   const Settings& s)
    {
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        const ImGuiIO& io = ImGui::GetIO();
        const float u = UiScale();
        const float size = s.radarSize * u;
        if (dl == nullptr || size < 40.0f || io.DisplaySize.x <= size ||
            io.DisplaySize.y <= size)
            return;

        const float margin = 16.0f * u;
        const ImVec2 min(margin, io.DisplaySize.y - size - margin);
        const ImVec2 max(min.x + size, min.y + size);
        const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
        const float radius = size * 0.5f - 8.0f * u;

        dl->AddRectFilled(min, max, IM_COL32(0, 0, 0, 220), 0.0f);
        dl->AddRect(min, max, IM_COL32(255, 255, 255, 160), 0.0f, 0,
                    1.0f * u);

        const ImU32 grid = IM_COL32(255, 255, 255, 55);
        dl->AddCircle(center, radius, grid, 48, 1.0f * u);
        dl->AddCircle(center, radius * 0.5f, IM_COL32(255, 255, 255, 38),
                      32, 1.0f * u);
        dl->AddLine(ImVec2(center.x - radius, center.y),
                    ImVec2(center.x + radius, center.y),
                    IM_COL32(255, 255, 255, 32), 1.0f * u);
        dl->AddLine(ImVec2(center.x, center.y - radius),
                    ImVec2(center.x, center.y + radius),
                    IM_COL32(255, 255, 255, 32), 1.0f * u);

        // AngleVectors(yaw) with zero pitch: forward = (cos, sin),
        // right = (sin, -cos).  Rotating by -yaw keeps forward pointing up.
        float cy = 1.0f, sy = 0.0f;
        if (s.radarRotate)
        {
            const float rad = yaw * 0.01745329252f;
            cy = std::cos(rad);
            sy = std::sin(rad);
        }
        const float range = std::max(1.0f, s.radarRange);
        const float scale = radius / range;

        for (const RadarBlip& b : blips)
        {
            const float dx = b.pos.x - local.x;
            const float dy = b.pos.y - local.y;
            const float right = dx * sy - dy * cy;
            const float fwd   = dx * cy + dy * sy;
            float px = center.x + right * scale;
            float py = center.y - fwd * scale;

            const float ox = px - center.x;
            const float oy = py - center.y;
            const float d = std::sqrt(ox * ox + oy * oy);
            const bool clamped = d > radius;
            if (clamped)
            {
                px = center.x + ox / d * radius;
                py = center.y + oy / d * radius;
            }

            // Monochrome blips: enemies white, own team dim grey (fallback
            // treats unknown teams as enemies, matching the old behaviour).
            const ImU32 col = (localTeam > 0 && b.team == localTeam)
                ? IM_COL32(170, 170, 170, 255)
                : IM_COL32(255, 255, 255, 255);
            dl->AddCircleFilled(ImVec2(px, py),
                                (clamped ? 2.0f : 3.0f) * u, col);
        }

        // Local player marker: a triangle at the centre, always pointing up.
        const float a = 5.0f * u;
        dl->AddTriangleFilled(ImVec2(center.x, center.y - a * 1.5f),
                              ImVec2(center.x - a, center.y + a),
                              ImVec2(center.x + a, center.y + a),
                              IM_COL32(255, 255, 255, 255));
    }

    // Top-centre brand mark: "Project Mifi" with the repository link under it.
    // Toggled from the menu's Misc tab and deliberately independent of the ESP
    // pipeline, so it shows even with every player overlay switched off.
    void DrawWatermark()
    {
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        const ImGuiIO& io = ImGui::GetIO();
        const float screenW = io.DisplaySize.x;
        if (dl == nullptr || screenW <= 0.0f)
            return;

        ImFont* font = ImGui::GetFont();
        if (font == nullptr)
            return;

        const float u        = UiScale();
        const float fontPx   = ImGui::GetFontSize();
        const float titlePx  = fontPx * 1.25f;
        const float subPx    = fontPx * 0.80f;
        const char* title    = "Project Mifi";
        const char* subtitle = "https://github.com/Miwafi";

        const ImVec2 titleSz =
            font->CalcTextSizeA(titlePx, 4096.0f, 0.0f, title);
        const ImVec2 subSz =
            font->CalcTextSizeA(subPx, 4096.0f, 0.0f, subtitle);

        const float padX   = 13.0f * u;
        const float padY   = 7.0f * u;
        const float gap    = 1.0f * u;
        const float barW   = 3.0f * u;
        const float barGap = 9.0f * u;

        const float innerW = barW + barGap + std::max(titleSz.x, subSz.x);
        const float boxW   = innerW + padX * 2.0f;
        const float boxH   = padY * 2.0f + titleSz.y + gap + subSz.y;
        const float x      = (screenW - boxW) * 0.5f;
        const float y      = 14.0f * u;

        dl->AddRectFilled(ImVec2(x, y), ImVec2(x + boxW, y + boxH),
                          IM_COL32(0, 0, 0, 210), 6.0f * u);
        dl->AddRect(ImVec2(x, y), ImVec2(x + boxW, y + boxH),
                    IM_COL32(255, 255, 255, 110), 6.0f * u, 0, 1.0f * u);

        // Accent bar on the left of the two lines.
        const float barX = x + padX;
        dl->AddRectFilled(ImVec2(barX, y + padY + 1.0f * u),
                          ImVec2(barX + barW, y + boxH - padY - 1.0f * u),
                          IM_COL32(255, 255, 255, 235), barW * 0.5f);

        const float textX = barX + barW + barGap;
        dl->AddText(font, titlePx, ImVec2(textX, y + padY),
                    IM_COL32(255, 255, 255, 255), title);
        dl->AddText(font, subPx,
                    ImVec2(textX, y + padY + titleSz.y + gap),
                    IM_COL32(255, 255, 255, 200), subtitle);
    }

    // Full pipeline body; POD-only so Render() can guard it with SEH.
    // ---- Hit / spy notifications ------------------------------------------
    // Toasts slide in from the right screen edge. Everything runs on the
    // render thread, so the queue needs no locking.
    struct Toast
    {
        char  title[40]  = {};
        char  detail[96] = {};
        float age  = 0.0f;
        float life = 4.0f;
        bool  warning = false; // inverted colours for danger
    };
    constexpr int kToastCount = 4;
    Toast g_toasts[kToastCount];
    int   g_toastUsed = 0;
    float g_spyWarnedAt[65] = {};
    float g_notifyNow = 0.0f;

    void PushToast(const char* title, const char* detail, bool warning,
                   float life)
    {
        if (g_toastUsed < kToastCount)
            ++g_toastUsed;
        for (int i = g_toastUsed - 1; i > 0; --i)
            g_toasts[i] = g_toasts[i - 1];

        Toast& t = g_toasts[0];
        t = Toast{};
        // snprintf keeps the copy bounded even if a future caller passes a
        // dynamic string (e.g. a player name) instead of a literal.
        std::snprintf(t.title, sizeof(t.title), "%s", title ? title : "");
        std::snprintf(t.detail, sizeof(t.detail), "%s", detail ? detail : "");
        t.warning = warning;
        t.life = life;
    }

    void AgeToasts(float dt)
    {
        for (int i = 0; i < g_toastUsed; )
        {
            g_toasts[i].age += dt;
            if (g_toasts[i].age >= g_toasts[i].life)
            {
                for (int k = i; k < g_toastUsed - 1; ++k)
                    g_toasts[k] = g_toasts[k + 1];
                --g_toastUsed;
                continue;
            }
            ++i;
        }
    }

    // ---- Notification sounds ----------------------------------------------
    // Both WAVs are embedded as RCDATA in TF2Inj.dll (icons.rc), so playback
    // works no matter where the module was injected from. PlaySound's
    // SND_RESOURCE path only searches for resources of type WAVE, which is why
    // RCDATA entries silently produced no sound; the bytes are pulled out
    // manually and played from memory instead. The copy is intentionally never
    // freed so an in-flight async sound stays valid even if the DLL unloads.
    struct SfxBlob
    {
        char* data = nullptr;
        DWORD size = 0;
    };

    HMODULE SelfModule()
    {
        static HMODULE module = nullptr;
        if (module == nullptr)
        {
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&SelfModule), &module);
        }
        return module;
    }

    const SfxBlob& LoadSfx(const wchar_t* resourceName)
    {
        static SfxBlob hitBlob;
        static SfxBlob infoBlob;
        static bool hitLoaded = false;
        static bool infoLoaded = false;

        const bool isHit = resourceName[0] == L'H';
        SfxBlob& blob = isHit ? hitBlob : infoBlob;
        bool& loaded = isHit ? hitLoaded : infoLoaded;
        if (loaded)
            return blob;
        loaded = true;

        HMODULE module = SelfModule();
        if (module == nullptr)
            return blob;
        const HRSRC res = FindResourceW(module, resourceName, RT_RCDATA);
        if (res == nullptr)
        {
            diaglog::Line("sfx: RCDATA resource missing from module");
            return blob;
        }
        const DWORD size = SizeofResource(module, res);
        const HGLOBAL handle = LoadResource(module, res);
        const void* src = handle != nullptr ? LockResource(handle) : nullptr;
        if (src == nullptr || size == 0)
            return blob;

        blob.data = new char[size];
        std::memcpy(blob.data, src, size);
        blob.size = size;
        return blob;
    }

    void PlaySfx(const wchar_t* resourceName)
    {
        // Rapid-fire hit sounds would otherwise stack into noise; the info
        // sound is much longer, so it gets a wider gap.
        const bool hit = resourceName[0] == L'H';
        static unsigned long long s_lastHit = 0;
        static unsigned long long s_lastInfo = 0;
        unsigned long long& last = hit ? s_lastHit : s_lastInfo;
        const unsigned long long now = GetTickCount64();
        if (now - last < (hit ? 70ULL : 900ULL))
            return;
        last = now;

        const SfxBlob& blob = LoadSfx(resourceName);
        if (blob.data == nullptr)
            return;
        PlaySoundA(blob.data, nullptr,
                   SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }

    // ---- Kill attribution --------------------------------------------------
    // Never infer a kill from "someone died recently": on a busy server that
    // credits every nearby death to the player, which is exactly the spam
    // that hit the previous build. Deaths are only *observed* here (entity
    // life-state transitions); whether one of them was OUR kill is decided by
    // the local player's server-credited m_iScoreKills counter. A death record
    // is consumed only when that counter actually increases.
    int   g_lastHealth[65] = {};
    int   g_lastKills = -1;
    bool  g_killsValid = false;

    struct RecentDeath
    {
        int   index = 0;
        float time  = 0.0f;
        bool  used  = false;
    };
    constexpr int kRecentDeathCount = 8;
    RecentDeath g_recentDeaths[kRecentDeathCount];
    int g_recentDeathUsed = 0;

    void RecordDeath(int index)
    {
        if (g_recentDeathUsed == kRecentDeathCount)
        {
            for (int i = 1; i < kRecentDeathCount; ++i)
                g_recentDeaths[i - 1] = g_recentDeaths[i];
            --g_recentDeathUsed;
        }
        RecentDeath& d = g_recentDeaths[g_recentDeathUsed++];
        d.index = index;
        d.time  = g_notifyNow;
        d.used  = false;
    }

    // Newest unclaimed death from the last second, or -1 when none is left.
    // The window is deliberately short: the server credits the kill within a
    // few hundred ms, so an older corpse is almost certainly somebody else's
    // kill and must not be attached to our toast.
    int TakeRecentDeath()
    {
        int best = -1;
        float bestTime = 0.0f;
        for (int i = 0; i < g_recentDeathUsed; ++i)
        {
            const RecentDeath& d = g_recentDeaths[i];
            if (d.used || g_notifyNow - d.time > 1.0f)
                continue;
            if (best < 0 || d.time > bestTime)
            {
                best = i;
                bestTime = d.time;
            }
        }
        if (best < 0)
            return -1;
        g_recentDeaths[best].used = true;
        return g_recentDeaths[best].index;
    }

    void DrawToasts()
    {
        if (g_toastUsed <= 0)
            return;
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        const float u = ImGui::GetFontSize() / 13.0f;
        const float w = 310.0f * u;
        const float h = 46.0f * u;
        const float gap = 8.0f * u;
        const float margin = 14.0f * u;
        const ImVec2 screen = ImGui::GetIO().DisplaySize;
        ImFont* font = ImGui::GetFont();
        const float fs = ImGui::GetFontSize();

        float y = margin;
        for (int i = 0; i < g_toastUsed; ++i)
        {
            const Toast& t = g_toasts[i];
            float in = t.age / 0.20f;
            in = in > 1.0f ? 1.0f : in;
            const float ease = 1.0f - (1.0f - in) * (1.0f - in) * (1.0f - in);
            float fade = (t.life - t.age) / 0.35f;
            fade = fade < 0.0f ? 0.0f : (fade > 1.0f ? 1.0f : fade);
            const float a = ease * fade;

            const float x = screen.x - margin - w + (1.0f - ease) * (w + margin);
            const ImVec2 mn(x, y);
            const ImVec2 mx(x + w, y + h);
            const ImVec2 barMin(mn.x, mn.y + 6.0f * u);
            const ImVec2 barMax(mn.x + 3.0f * u, mx.y - 6.0f * u);

            const int ai = static_cast<int>(a * 255.0f + 0.5f);
            const ImU32 panel = t.warning ? IM_COL32(255, 255, 255,
                                                     ai * 232 / 255)
                                          : IM_COL32(0, 0, 0,
                                                     ai * 216 / 255);
            const ImU32 edge  = t.warning ? IM_COL32(0, 0, 0, ai * 90 / 255)
                                          : IM_COL32(255, 255, 255,
                                                     ai * 90 / 255);
            const ImU32 bar   = t.warning ? IM_COL32(0, 0, 0, ai * 235 / 255)
                                          : IM_COL32(255, 255, 255,
                                                     ai * 235 / 255);
            const ImU32 title = t.warning ? IM_COL32(0, 0, 0, ai)
                                          : IM_COL32(255, 255, 255, ai);
            const ImU32 sub   = t.warning ? IM_COL32(0, 0, 0, ai * 190 / 255)
                                          : IM_COL32(255, 255, 255,
                                                     ai * 205 / 255);

            dl->AddRectFilled(mn, mx, panel, 5.0f * u);
            dl->AddRect(mn, mx, edge, 5.0f * u, 0, 1.0f * u);
            dl->AddRectFilled(barMin, barMax, bar, 1.5f * u);
            dl->AddText(font, fs, ImVec2(mn.x + 12.0f * u, mn.y + 7.0f * u),
                        title, t.title);
            dl->AddText(font, fs * 0.84f,
                        ImVec2(mn.x + 12.0f * u, mn.y + 7.0f * u + fs + 2.0f * u),
                        sub, t.detail);
            y += h + gap;
        }
    }

    // ---- Sky / fog recolour ------------------------------------------------
    // Uses the skybox3d fog block on the local player (skybox tint) and the
    // fog controller referenced by m_Local.m_PlayerFog.m_hCtrl (world fog).
    // No renderer vtable is touched; every write is byte-width accurate and
    // the original values are restored when the feature or the DLL goes away.
    struct TintBackup
    {
        void*  skyEnt = nullptr;
        bool   skyValid = false;
        unsigned char skyEnable = 0;
        int    skyPrimary = 0;
        int    skySecondary = 0;
        float  skyStart = 0.0f;
        float  skyEnd = 0.0f;
        bool   skyRangeTouched = false;

        void*  fogEnt = nullptr;
        bool   fogValid = false;
        unsigned char fogEnable = 0;
        int    fogPrimary = 0;
        int    fogSecondary = 0;
        int    fogPrimaryLerp = 0;
        int    fogSecondaryLerp = 0;
    };
    TintBackup g_tint;
    bool g_fogResolveLogged = false;

    unsigned char* TintAt(void* base, std::ptrdiff_t offset)
    {
        return reinterpret_cast<unsigned char*>(base) + offset;
    }

    // Source stores colours as 0xAABBGGRR.
    int ToColor32(const ImVec4& c)
    {
        auto channel = [](float v)
        {
            v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            return static_cast<unsigned>(v * 255.0f + 0.5f);
        };
        const unsigned r = channel(c.x);
        const unsigned g = channel(c.y);
        const unsigned b = channel(c.z);
        return static_cast<int>(0xFF000000u | (b << 16) | (g << 8) | r);
    }

    void* ResolveFogController(void* localEnt)
    {
        if (localEnt == nullptr)
            return nullptr;
        int handle = 0;
        if (!SafeRead<int>(TintAt(localEnt, tf2::netvars::m_PlayerFog_hCtrl),
                           &handle) || handle == 0)
            return nullptr;

        // CBaseHandle entry masks differ between builds; accept the first
        // candidate whose fog block validates.
        const unsigned masks[] = { 0x1FFFu, 0xFFFu };
        for (unsigned mask : masks)
        {
            const int index = static_cast<int>(handle & mask);
            if (index <= 0 || index >= 2048)
                continue;
            void* ent = tf2::GetClientEntity(index);
            if (ent == nullptr)
                continue;

            unsigned char flags[3] = {};
            if (!SafeRead<unsigned char>(
                    TintAt(ent, tf2::netvars::m_fog_enable), &flags[0]) ||
                !SafeRead<unsigned char>(
                    TintAt(ent, tf2::netvars::m_fog_blend), &flags[1]) ||
                !SafeRead<unsigned char>(
                    TintAt(ent, tf2::netvars::m_fog_radial), &flags[2]))
                continue;
            if (flags[0] > 1 || flags[1] > 1 || flags[2] > 1)
                continue;

            int primary = 0;
            if (!SafeRead<int>(
                    TintAt(ent, tf2::netvars::m_fog_colorPrimary), &primary))
                continue;
            const int alpha = (primary >> 24) & 0xFF;
            if (alpha != 0 && alpha != 0xFF)
                continue;

            float start = 0.0f, end = 0.0f, density = 0.0f;
            if (!SafeRead<float>(TintAt(ent, tf2::netvars::m_fog_start),
                                 &start) ||
                !SafeRead<float>(TintAt(ent, tf2::netvars::m_fog_end), &end) ||
                !SafeRead<float>(TintAt(ent, tf2::netvars::m_fog_maxdensity),
                                 &density))
                continue;
            if (!std::isfinite(start) || !std::isfinite(end) ||
                !std::isfinite(density))
                continue;
            if (start < 0.0f || end < 0.0f || density < 0.0f || density > 1.0f)
                continue;
            return ent;
        }
        return nullptr;
    }

    void RestoreTint()
    {
        if (g_tint.skyValid && g_tint.skyEnt != nullptr)
        {
            SafeWrite<unsigned char>(
                TintAt(g_tint.skyEnt, tf2::netvars::m_skybox3d_fog_enable),
                g_tint.skyEnable);
            SafeWrite<int>(
                TintAt(g_tint.skyEnt, tf2::netvars::m_skybox3d_fog_colorPrimary),
                g_tint.skyPrimary);
            SafeWrite<int>(TintAt(g_tint.skyEnt,
                                  tf2::netvars::m_skybox3d_fog_colorSecondary),
                           g_tint.skySecondary);
            if (g_tint.skyRangeTouched)
            {
                SafeWrite<float>(
                    TintAt(g_tint.skyEnt, tf2::netvars::m_skybox3d_fog_start),
                    g_tint.skyStart);
                SafeWrite<float>(
                    TintAt(g_tint.skyEnt, tf2::netvars::m_skybox3d_fog_end),
                    g_tint.skyEnd);
            }
        }
        if (g_tint.fogValid && g_tint.fogEnt != nullptr)
        {
            SafeWrite<unsigned char>(
                TintAt(g_tint.fogEnt, tf2::netvars::m_fog_enable),
                g_tint.fogEnable);
            SafeWrite<int>(
                TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorPrimary),
                g_tint.fogPrimary);
            SafeWrite<int>(
                TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorSecondary),
                g_tint.fogSecondary);
            SafeWrite<int>(
                TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorPrimaryLerpTo),
                g_tint.fogPrimaryLerp);
            SafeWrite<int>(
                TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorSecondaryLerpTo),
                g_tint.fogSecondaryLerp);
        }
        g_tint = TintBackup{};
    }

    // ---- Camera fov override ----------------------------------------------
    // Writes m_iDefaultFOV (fov_desired) every frame. m_iFOV is left alone on
    // purpose: in TF2 it holds the zoomed fov and doubles as the scope flag,
    // so overriding it would break the scope border feature and zooming.
    int   g_fovOriginal = 0;
    bool  g_fovValid = false;
    void* g_fovEnt = nullptr;

    void RestoreFovInternal()
    {
        if (g_fovValid && g_fovEnt != nullptr)
        {
            SafeWrite<int>(
                TintAt(g_fovEnt, tf2::netvars::m_iDefaultFOV), g_fovOriginal);
        }
        g_fovValid = false;
        g_fovEnt = nullptr;
    }

    // A live client entity's vtable lives inside client.dll. After a map
    // change, respawn or spectator switch the cached pointer can point at
    // freed memory, so every tint/fov write validates the target first.
    bool IsLiveClientEntity(void* ent)
    {
        if (ent == nullptr)
            return false;
        void* vtable = nullptr;
        if (!SafeRead<void*>(ent, &vtable) || vtable == nullptr)
            return false;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(vtable, &mbi, sizeof(mbi)) == 0)
            return false;
        return mbi.Type == MEM_IMAGE &&
               mbi.AllocationBase == GetModuleHandleA("client.dll");
    }

    bool g_fovLogged = false;

    void ApplyFovOverride(void* localEnt)
    {
        if (!g_settings.fovOverride)
        {
            if (g_fovValid)
                RestoreFovInternal();
            return;
        }
        if (!IsLiveClientEntity(localEnt))
        {
            g_fovValid = false;
            g_fovEnt = nullptr;
            return;
        }

        if (!g_fovValid || g_fovEnt != localEnt)
        {
            if (g_fovValid)
                RestoreFovInternal();
            int original = 0;
            if (!SafeRead<int>(
                    TintAt(localEnt, tf2::netvars::m_iDefaultFOV), &original))
                return;
            g_fovOriginal = original;
            g_fovEnt = localEnt;
            g_fovValid = true;
            if (!g_fovLogged)
            {
                g_fovLogged = true;
                char buf[96];
                std::snprintf(buf, sizeof(buf),
                              "fov override active (was %d, target %.0f)",
                              original, g_settings.fovValue);
                diaglog::Line(buf);
            }
        }

        const int target = static_cast<int>(g_settings.fovValue + 0.5f);
        SafeWrite<int>(TintAt(localEnt, tf2::netvars::m_iDefaultFOV), target);
    }

    void ApplyWorldTint(void* localEnt)
    {
        const bool wantSky = g_settings.skyTint;
        const bool wantFog = g_settings.fogTint;
        if (!wantSky && !wantFog)
        {
            if (g_tint.skyValid || g_tint.fogValid)
                RestoreTint();
            return;
        }
        if (localEnt == nullptr)
            return;
        if (!IsLiveClientEntity(localEnt))
            return;

        // The local entity changes on respawn / spectate / map change. Drop
        // the stale backup instead of ever writing through a freed pointer.
        if (g_tint.skyValid && g_tint.skyEnt != localEnt)
        {
            g_tint.skyValid = false;
            g_tint.skyRangeTouched = false;
        }

        if (wantSky)
        {
            if (!g_tint.skyValid)
            {
                g_tint.skyEnt = localEnt;
                if (SafeRead<unsigned char>(
                        TintAt(localEnt,
                               tf2::netvars::m_skybox3d_fog_enable),
                        &g_tint.skyEnable) &&
                    SafeRead<int>(
                        TintAt(localEnt,
                               tf2::netvars::m_skybox3d_fog_colorPrimary),
                        &g_tint.skyPrimary) &&
                    SafeRead<int>(
                        TintAt(localEnt,
                               tf2::netvars::m_skybox3d_fog_colorSecondary),
                        &g_tint.skySecondary) &&
                    SafeRead<float>(
                        TintAt(localEnt, tf2::netvars::m_skybox3d_fog_start),
                        &g_tint.skyStart) &&
                    SafeRead<float>(
                        TintAt(localEnt, tf2::netvars::m_skybox3d_fog_end),
                        &g_tint.skyEnd))
                {
                    g_tint.skyValid = true;
                }
            }
            if (g_tint.skyValid)
            {
                const int color = ToColor32(g_settings.skyColor);
                SafeWrite<unsigned char>(
                    TintAt(localEnt, tf2::netvars::m_skybox3d_fog_enable), 1);
                SafeWrite<int>(
                    TintAt(localEnt,
                           tf2::netvars::m_skybox3d_fog_colorPrimary),
                    color);
                SafeWrite<int>(
                    TintAt(localEnt,
                           tf2::netvars::m_skybox3d_fog_colorSecondary),
                    color);
                // Maps without sky fog ship start == end == 0; widen the range
                // so the tint actually covers the skybox, and remember to put
                // the original range back.
                if (g_tint.skyEnd <= g_tint.skyStart)
                {
                    SafeWrite<float>(
                        TintAt(localEnt, tf2::netvars::m_skybox3d_fog_start),
                        0.0f);
                    SafeWrite<float>(
                        TintAt(localEnt, tf2::netvars::m_skybox3d_fog_end),
                        1.0e6f);
                    g_tint.skyRangeTouched = true;
                }
            }
        }
        else if (g_tint.skyValid)
        {
            if (IsLiveClientEntity(g_tint.skyEnt))
            {
                SafeWrite<unsigned char>(
                    TintAt(g_tint.skyEnt, tf2::netvars::m_skybox3d_fog_enable),
                    g_tint.skyEnable);
                SafeWrite<int>(
                    TintAt(g_tint.skyEnt,
                           tf2::netvars::m_skybox3d_fog_colorPrimary),
                    g_tint.skyPrimary);
                SafeWrite<int>(
                    TintAt(g_tint.skyEnt,
                           tf2::netvars::m_skybox3d_fog_colorSecondary),
                    g_tint.skySecondary);
                if (g_tint.skyRangeTouched)
                {
                    SafeWrite<float>(
                        TintAt(g_tint.skyEnt,
                               tf2::netvars::m_skybox3d_fog_start),
                        g_tint.skyStart);
                    SafeWrite<float>(
                        TintAt(g_tint.skyEnt, tf2::netvars::m_skybox3d_fog_end),
                        g_tint.skyEnd);
                }
            }
            g_tint.skyValid = false;
            g_tint.skyRangeTouched = false;
        }

        if (wantFog)
        {
            // The fog controller can be replaced on a map change; re-resolve
            // every frame and drop the backup when it no longer matches.
            if (g_tint.fogValid &&
                ResolveFogController(localEnt) != g_tint.fogEnt)
                g_tint.fogValid = false;
            if (!g_tint.fogValid)
            {
                void* ent = ResolveFogController(localEnt);
                if (ent != nullptr && IsLiveClientEntity(ent))
                {
                    g_tint.fogEnt = ent;
                    if (SafeRead<unsigned char>(
                            TintAt(ent, tf2::netvars::m_fog_enable),
                            &g_tint.fogEnable) &&
                        SafeRead<int>(
                            TintAt(ent, tf2::netvars::m_fog_colorPrimary),
                            &g_tint.fogPrimary) &&
                        SafeRead<int>(
                            TintAt(ent, tf2::netvars::m_fog_colorSecondary),
                            &g_tint.fogSecondary) &&
                        SafeRead<int>(
                            TintAt(ent,
                                   tf2::netvars::m_fog_colorPrimaryLerpTo),
                            &g_tint.fogPrimaryLerp) &&
                        SafeRead<int>(
                            TintAt(ent,
                                   tf2::netvars::m_fog_colorSecondaryLerpTo),
                            &g_tint.fogSecondaryLerp))
                    {
                        g_tint.fogValid = true;
                    }
                }
                else if (!g_fogResolveLogged)
                {
                    g_fogResolveLogged = true;
                    diaglog::Line("fog tint: no fog controller resolved");
                }
            }
            if (g_tint.fogValid)
            {
                const int color = ToColor32(g_settings.fogColor);
                SafeWrite<unsigned char>(
                    TintAt(g_tint.fogEnt, tf2::netvars::m_fog_enable), 1);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorPrimary),
                    color);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorSecondary),
                    color);
                // Kill any in-flight server lerp so the tint sticks.
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt,
                           tf2::netvars::m_fog_colorPrimaryLerpTo),
                    color);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt,
                           tf2::netvars::m_fog_colorSecondaryLerpTo),
                    color);
            }
        }
        else if (g_tint.fogValid)
        {
            if (IsLiveClientEntity(g_tint.fogEnt))
            {
                SafeWrite<unsigned char>(
                    TintAt(g_tint.fogEnt, tf2::netvars::m_fog_enable),
                    g_tint.fogEnable);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorPrimary),
                    g_tint.fogPrimary);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt, tf2::netvars::m_fog_colorSecondary),
                    g_tint.fogSecondary);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt,
                           tf2::netvars::m_fog_colorPrimaryLerpTo),
                    g_tint.fogPrimaryLerp);
                SafeWrite<int>(
                    TintAt(g_tint.fogEnt,
                           tf2::netvars::m_fog_colorSecondaryLerpTo),
                    g_tint.fogSecondaryLerp);
            }
            g_tint.fogValid = false;
        }
    }

    // Player names/SteamIDs are not netvars: they come from the engine's
    // player_info_t list through IVEngineClient. The identity and the
    // persistent mark lookup are cached for two seconds per slot; the name
    // falls back to the slot label when the call is unavailable.
    const CachedIdentity& PlayerIdentity(int index)
    {
        static CachedIdentity s_ids[65];
        static unsigned long long s_next[65] = {};
        static bool s_valid[65] = {};
        static CachedIdentity s_empty;
        if (index <= 0 || index >= 65)
            return s_empty;

        const unsigned long long now = GetTickCount64();
        if (!s_valid[index] || now >= s_next[index])
        {
            s_valid[index] = true;
            s_next[index] = now + 2000;

            char name[64] = {};
            unsigned long long xuid = 0;
            if (tf2::GetPlayerIdentity(index, name, sizeof(name), &xuid) &&
                name[0] != '\0')
            {
                strncpy_s(s_ids[index].name, name, _TRUNCATE);
                s_ids[index].marked =
                    marked::IsMarked(marked::KeyFor(xuid, name));
            }
            else
            {
                s_ids[index].name[0] = '\0';
                s_ids[index].marked = false;
            }
        }
        return s_ids[index];
    }

    const char* PlayerName(int index)
    {
        const CachedIdentity& id = PlayerIdentity(index);
        if (id.name[0] != '\0')
            return id.name;

        static char s_fallback[65][64] = {};
        static bool s_init[65] = {};
        if (index <= 0 || index >= 65)
            return "";
        if (!s_init[index])
        {
            s_init[index] = true;
            wsprintfA(s_fallback[index], "P#%d", index);
        }
        return s_fallback[index];
    }

    // A slot that stops receiving snapshots (out of the server's PVS - which
    // is exactly what happens to the enemy team after a round restart, when
    // everyone respawns far away) keeps its last netvar values. Keep drawing
    // those at the last known position for a while, fading out to nothing, so
    // a brief PVS gap stays informative without leaving permanent ghosts.
    // Returns 1.0 while snapshots keep arriving, then falls to 0.0.
    constexpr unsigned long long kStaleFadeMs = 3000;

    float SnapshotFade(int index, float simTime)
    {
        if (index <= 0 || index >= 65)
            return 1.0f;
        if (!(simTime > 0.0f))
            return 1.0f; // unreadable clock: do not fade the player
        static float s_lastSim[65] = {};
        static unsigned long long s_lastAdvance[65] = {};
        const unsigned long long now = GetTickCount64();
        if (s_lastSim[index] != simTime)
        {
            s_lastSim[index] = simTime;
            s_lastAdvance[index] = now;
            return 1.0f;
        }
        const unsigned long long age = now - s_lastAdvance[index];
        if (age >= kStaleFadeMs)
            return 0.0f;
        return 1.0f - float(age) / float(kStaleFadeMs);
    }

    // Scales the alpha of every vertex appended since `firstVertex`, which
    // fades a whole player's ESP (outline, glow, health bar, text) at once
    // without threading an alpha parameter through every draw helper.
    void FadeVerticesFrom(ImDrawList* dl, int firstVertex, float alpha)
    {
        if (dl == nullptr)
            return;
        for (int v = firstVertex; v < dl->VtxBuffer.Size; ++v)
        {
            ImDrawVert& vert = dl->VtxBuffer[v];
            const ImU32 a = (vert.col & IM_COL32_A_MASK) >> IM_COL32_A_SHIFT;
            const ImU32 scaled = static_cast<ImU32>(float(a) * alpha);
            vert.col = (vert.col & ~IM_COL32_A_MASK) |
                       (scaled << IM_COL32_A_SHIFT);
        }
    }

    void RenderImpl()
    {
        if (!tf2::Init())
        {
            g_diag.lastError = kErrNoSdk;
            return;
        }
        g_diag.sdkReady = true;

        if (!tf2::IsInGame())
        {
            g_diag.lastError = kErrNotInGame;
            return;
        }
        g_diag.inGame = true;

        // Event listener for exact kill attribution. Idempotent and cheap
        // after the first successful call.
        events::EnsureInit();

        const int localIndex = tf2::GetLocalPlayer();
        if (localIndex <= 0) // index 0 is worldspawn, players live at 1..N
        {
            g_diag.lastError = kErrNoLocal;
            return;
        }
        g_diag.localIndex = localIndex;

        // Cache the camera once per frame.
        FrameCamera cam;
        if (!tf2::WorldToScreenMatrix(cam.view))
        {
            g_diag.lastError = kErrNoMatrix;
            return;
        }
        tf2::GetScreenSize(cam.screenW, cam.screenH);
        cam.valid = cam.screenW > 0 && cam.screenH > 0;
        g_diag.matrixOk = cam.valid;

        // Do NOT call GetMaxClients here: x64 slot 16 faults in-game
        // (engine.dll+0x718bb reading 0xFFFF... - 23:47 session log),
        // which killed every frame through the SEH. Walk the hard TF2
        // player cap instead; ReadPlayer filters non-players by
        // class/team/collision anyway.
        g_diag.maxClients = -1; // unknown - slot 16 is unusable on x64
        const int maxClients = 64;

        // Local player: team for the teammate filter + origin for distance.
        int localTeam = 0;
        tf2::Vector3 localOrigin{};
        void* localEnt = tf2::GetClientEntity(localIndex);
        if (localEnt != nullptr)
        {
            PlayerSnapshot local{};
            if (ReadPlayer(localEnt, localIndex, &local))
            {
                localTeam = local.team;
                localOrigin = local.origin;
            }
            else
            {
                // ReadPlayer gates on class/team; fall back to raw team read.
                SafeRead<int>(
                    reinterpret_cast<const void*>(
                        reinterpret_cast<std::uintptr_t>(localEnt) +
                        tf2::netvars::m_iTeamNum),
                    &localTeam);
                SafeReadVec3(
                    reinterpret_cast<const void*>(
                        reinterpret_cast<std::uintptr_t>(localEnt) +
                        tf2::netvars::m_vecOrigin),
                    &localOrigin);
            }
        }
        g_diag.localTeam = localTeam;

        // Skybox / world fog tint (writes only documented netvars).
        ApplyWorldTint(localEnt);
        ApplyFovOverride(localEnt);

        // One eye sample per frame feeds the visibility checks as well as the
        // hit-part reconstruction below.
        const tf2::LocalEyeState localEye = tf2::GetLocalEyeState();

        g_dropBehind = g_dropSmall = g_poseDraws = g_fbDraws = 0;

        std::vector<RadarBlip> blips;
        if (g_settings.radar)
            blips.reserve(static_cast<std::size_t>(maxClients));

        for (int i = 1; i <= maxClients; ++i)
        {
            if (i == localIndex)
                continue;

            void* entity = tf2::GetClientEntity(i);
            if (entity == nullptr)
                continue;

            // Death observation. ReadPlayer rejects corpses, so the alive ->
            // dead transition is read straight from the entity: only a player
            // that was a live enemy last frame can produce a death record.
            int rawHealth = 0;
            unsigned char rawLife = 0;
            SafeRead<int>(
                reinterpret_cast<const void*>(
                    reinterpret_cast<std::uintptr_t>(entity) +
                    tf2::netvars::m_iHealth),
                &rawHealth);
            SafeRead<unsigned char>(
                reinterpret_cast<const void*>(
                    reinterpret_cast<std::uintptr_t>(entity) +
                    tf2::netvars::m_lifeState),
                &rawLife);
            if (rawLife != 0 || rawHealth <= 0)
            {
                if (g_lastHealth[i] > 0)
                {
                    RecordDeath(i);
                    g_lastHealth[i] = 0;
                }
                continue;
            }

            PlayerSnapshot snap;
            if (!ReadPlayer(entity, i, &snap))
            {
                g_lastHealth[i] = 0;
                continue;
            }
            // Frozen snapshots (slot left the server's PVS) fade out over
            // kStaleFadeMs and are dropped at zero.
            const float fade = SnapshotFade(i, snap.simTime);
            if (fade <= 0.0f)
                continue;
            UpdateMotion(snap);
            ++g_diag.playersSeen;

            // Only enemies are tracked: a teammate death can never be ours.
            g_lastHealth[i] = snap.team != localTeam ? snap.health : 0;

            if (!g_settings.teammates && snap.team == localTeam)
                continue;

            // Spy warning: an enemy Spy behind the local player's view but
            // still close enough to backstab. Cooldown per spy entity.
            if (g_settings.notifications && snap.cls == tf2::kClassSpy &&
                snap.team != localTeam && snap.lifeState == 0)
            {
                const float dx = snap.origin.x - localOrigin.x;
                const float dy = snap.origin.y - localOrigin.y;
                const float dist2 = dx * dx + dy * dy;
                if (dist2 > 4.0f && dist2 < 1500.0f * 1500.0f)
                {
                    const float yaw = (localEye.valid ? localEye.yaw : 0.0f)
                                    * 3.14159265f / 180.0f;
                    const float dist = std::sqrt(dist2);
                    const float dot = (dx * std::cos(yaw) +
                                       dy * std::sin(yaw)) / dist;
                    if (dot < -0.35f &&
                        g_notifyNow - g_spyWarnedAt[i] > 6.0f)
                    {
                        g_spyWarnedAt[i] = g_notifyNow;
                        char detail[96];
                        wsprintfA(detail, "Enemy Spy %d m behind you",
                                  static_cast<int>(dist * kUnitsToMeters +
                                                   0.5f));
                        PushToast("SPY BEHIND", detail, true, 4.5f);
                        PlaySfx(L"INFO_WAV");
                    }
                }
            }

            const float dx = snap.origin.x - localOrigin.x;
            const float dy = snap.origin.y - localOrigin.y;
            const float dz = snap.origin.z - localOrigin.z;
            const float distanceMeters =
                std::sqrt(dx * dx + dy * dy + dz * dz) * kUnitsToMeters;
            if (g_settings.maxDistance > 0.0f &&
                distanceMeters > g_settings.maxDistance)
                continue;

            // Radar blips ignore the visibility check on purpose - seeing
            // through walls is the point of a radar - but a frozen position
            // would be misleading, so only live snapshots are plotted.
            if (g_settings.radar && fade >= 1.0f)
                blips.push_back(RadarBlip{ snap.origin, snap.team });

            // Visibility: trace from the local eye to the head. Both the
            // shooter and the target are filtered out, so the ray only tests
            // world geometry and other bodies in between.
            if (g_settings.visibleOnly)
            {
                if (!localEye.valid)
                    continue;
                const float head[3] = { snap.origin.x, snap.origin.y,
                                        snap.origin.z + snap.maxs.z * 0.92f };
                if (!tf2::TraceVisible(localEye.eye, head, localEnt, entity))
                    continue;
            }

            ImDrawList* playerDraw = ImGui::GetBackgroundDrawList();
            const int vertexStart = playerDraw->VtxBuffer.Size;
            DrawPlayer(snap, cam, distanceMeters, PlayerName(i));
            if (fade < 1.0f)
                FadeVerticesFrom(playerDraw, vertexStart, fade);
            ++g_diag.playersDrawn;
        }

        // Kill notifications. The event listener is authoritative: the server
        // sends the killing userid with player_death, so a death can only be
        // reported as ours when the server actually credited it to us. The
        // score-counter path below stays as a fallback for the case where the
        // listener could not be installed.
        if (events::Ready())
        {
            events::Kill kill;
            bool any = false;
            while (events::PollKill(kill))
            {
                any = true;
                char detail[64];
                if (kill.victim > 0)
                    wsprintfA(detail, "P#%d", kill.victim);
                else
                    wsprintfA(detail, "Enemy down");
                PushToast("KILL", detail, false, 2.2f);
            }
            if (any)
                PlaySfx(L"HIT_WAV");
        }
        else if (localEnt != nullptr)
        {
            int kills = 0;
            if (SafeRead<int>(
                    reinterpret_cast<const void*>(
                        reinterpret_cast<std::uintptr_t>(localEnt) +
                        tf2::netvars::m_iScoreKills),
                    &kills))
            {
                if (g_killsValid && kills > g_lastKills)
                {
                    int gained = kills - g_lastKills;
                    if (gained > 4)
                        gained = 4; // scoreboard resync / map change guard
                    for (int k = 0; k < gained; ++k)
                    {
                        const int victim = TakeRecentDeath();
                        char detail[64];
                        if (victim > 0)
                            wsprintfA(detail, "P#%d", victim);
                        else
                            wsprintfA(detail, "Enemy down");
                        PushToast("KILL", detail, false, 2.2f);
                    }
                    PlaySfx(L"HIT_WAV");
                }
                g_lastKills = kills;
                g_killsValid = true;
            }
        }

        // Spectator list. A dead player watches through m_hObserverTarget; if
        // that handle resolves to our entity index we are being spectated.
        // This includes the death cam / freeze cam (target = killer).
        if (g_settings.spectators)
        {
            int spectators[16];
            int spectatorCount = 0;
            for (int i = 1; i <= 64 && spectatorCount < 16; ++i)
            {
                if (i == localIndex)
                    continue;
                void* entity = tf2::GetClientEntity(i);
                if (entity == nullptr)
                    continue;
                const std::uintptr_t base =
                    reinterpret_cast<std::uintptr_t>(entity);
                int mode = 0;
                if (!SafeRead<int>(
                        reinterpret_cast<const void*>(
                            base + tf2::netvars::m_iObserverMode),
                        &mode) ||
                    mode == 0)
                    continue;
                int target = 0;
                if (!SafeRead<int>(
                        reinterpret_cast<const void*>(
                            base + tf2::netvars::m_hObserverTarget),
                        &target))
                    continue;
                if ((target & 0x7FF) != localIndex)
                    continue;
                int team = 0;
                if (!SafeRead<int>(
                        reinterpret_cast<const void*>(
                            base + tf2::netvars::m_iTeamNum),
                        &team) ||
                    (team != tf2::kTeamRED && team != tf2::kTeamBLU))
                    continue;
                spectators[spectatorCount++] = i;
            }

            if (spectatorCount > 0)
            {
                ImDrawList* list = ImGui::GetBackgroundDrawList();
                int screenW = 0, screenH = 0;
                tf2::GetScreenSize(screenW, screenH);
                const float u = UiScale();
                const float x = static_cast<float>(screenW) - 180.0f * u;
                float y = 90.0f * u;

                char title[48];
                std::snprintf(title, sizeof(title), "SPECTATORS (%d)",
                              spectatorCount);
                DrawTextShadowed(list, ImVec2(x, y),
                                 IM_COL32(255, 90, 90, 255), title);
                y += ImGui::GetTextLineHeight() + 2.0f;

                for (int i = 0; i < spectatorCount; ++i)
                {
                    char line[32];
                    std::snprintf(line, sizeof(line), "P#%d", spectators[i]);
                    DrawTextShadowed(list, ImVec2(x, y),
                                     IM_COL32(255, 255, 255, 235), line);
                    y += ImGui::GetTextLineHeight() + 1.0f;
                }
            }
        }

        // Radar last so it sits above the boxes; it needs the local yaw,
        // which is only fetched when the feature is on.
        if (g_settings.radar)
        {
            const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
            DrawRadar(localOrigin, eye.valid ? eye.yaw : 0.0f, blips,
                      eye.valid ? eye.team : 0, g_settings);
        }
    }

    // "No scope border": suppress CHudScope::Paint, the panel override that
    // draws the black mask. Only that overlay disappears; the rest of the HUD
    // keeps working. The reticle lives in the same function, so a minimal
    // crosshair is drawn while zoomed.
    void UpdateScopeHud()
    {
        static bool s_suppressed = false;
        static unsigned long long s_nextTry = 0;

        const bool want = g_settings.noScopeBorder;
        if (want != s_suppressed && GetTickCount64() >= s_nextTry)
        {
            if (tf2::SetScopeOverlaySuppressed(want))
                s_suppressed = want;
            else
                s_nextTry = GetTickCount64() + 1000; // retry slowly
        }

        if (!s_suppressed)
            return;

        const tf2::LocalEyeState eye = tf2::GetLocalEyeState();
        if (!eye.valid || !eye.zoomed)
            return;

        // The scope reticle lived in the patched paint, so keep a minimal
        // crosshair on screen while zoomed.
        int w = 0, h = 0;
        tf2::GetScreenSize(w, h);
        if (w <= 0 || h <= 0)
            return;

        const float u  = UiScale();
        const float cx = w * 0.5f;
        const float cy = h * 0.5f;
        const float inner = 3.0f * u;
        const float outer = 10.0f * u;
        const ImU32 col  = IM_COL32(255, 255, 255, 235);
        const ImU32 edge = IM_COL32(0, 0, 0, 190);
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        // Black underlay first: pure white on a bright scene stays readable at
        // any gamma because the dark rim provides its own contrast.
        const float under = 1.0f * u;
        dl->AddLine(ImVec2(cx - outer, cy), ImVec2(cx - inner, cy), edge, u + under);
        dl->AddLine(ImVec2(cx + inner, cy), ImVec2(cx + outer, cy), edge, u + under);
        dl->AddLine(ImVec2(cx, cy - outer), ImVec2(cx, cy - inner), edge, u + under);
        dl->AddLine(ImVec2(cx, cy + inner), ImVec2(cx, cy + outer), edge, u + under);
        dl->AddLine(ImVec2(cx - outer, cy), ImVec2(cx - inner, cy), col, u);
        dl->AddLine(ImVec2(cx + inner, cy), ImVec2(cx + outer, cy), col, u);
        dl->AddLine(ImVec2(cx, cy - outer), ImVec2(cx, cy - inner), col, u);
        dl->AddLine(ImVec2(cx, cy + inner), ImVec2(cx, cy + outer), col, u);
        dl->AddCircleFilled(ImVec2(cx, cy), u * 1.6f, edge);
        dl->AddCircleFilled(ImVec2(cx, cy), u, col);
    }

    void Render()
    {
        g_diag = Diag{};
        const float notifyDt = ImGui::GetIO().DeltaTime;
        g_notifyNow += notifyDt;
        AgeToasts(notifyDt);
        UpdateScopeHud();

        if (g_settings.watermark)
            DrawWatermark();

        if (g_settings.enabled)
        {
            // SEH guard: any fault in the ESP pipeline logs the exception
            // code + location + access info and skips the frame instead of
            // crashing the game.
            EXCEPTION_POINTERS* info = nullptr;
            unsigned long faultCode = 0;
            hooks::SetRenderStage(hooks::kStageEspImpl);
            __try
            {
                RenderImpl();
            }
            __except ((info = GetExceptionInformation()),
                      (faultCode = info->ExceptionRecord->ExceptionCode),
                      EXCEPTION_EXECUTE_HANDLER)
            {
                g_diag.lastError = 5; // SEH fault
                ULONG_PTR op = info->ExceptionRecord->NumberParameters > 0
                    ? info->ExceptionRecord->ExceptionInformation[0] : 0;
                ULONG_PTR bad = info->ExceptionRecord->NumberParameters > 1
                    ? info->ExceptionRecord->ExceptionInformation[1] : 0;
                const char* opName = op == 1 ? "write"
                                   : op == 8 ? "execute"
                                   : "read";
                char where[96]    = {};
                char whereBad[96] = {};
                hooks::DescribeAddress(info->ExceptionRecord->ExceptionAddress,
                                       where, sizeof(where));
                hooks::DescribeAddress(reinterpret_cast<void*>(bad),
                                       whereBad, sizeof(whereBad));
                diaglog::Line("ESP SEH FAULT 0x%08lX at %s (%s bad=%s) (frame skipped)",
                              faultCode, where, opName, whereBad);
            }
        }

        hooks::SetRenderStage(hooks::kStageEspLog);
        MaybeLogPipeline();
        DrawToasts();

        hooks::SetRenderStage(hooks::kStageEsp);
    }

    bool GetPlayerAimPoint(int index, AimPoint* out)
    {
        if (out == nullptr || index < 0 || index > 64)
            return false;

        // The hitbox/bone pass is the most expensive read in this file and
        // several callers hit the same entity within one frame. A 10 ms cache
        // removes that duplication at high frame rates; the bone pose does not
        // move meaningfully in that window.
        struct AimCacheEntry
        {
            int      index = -1;
            ULONGLONG stamp = 0;
            AimPoint value;
        };
        static AimCacheEntry s_aimCache[65];
        const ULONGLONG now = GetTickCount64();
        AimCacheEntry& cached = s_aimCache[index];
        if (cached.index == index && cached.stamp != 0 &&
            now - cached.stamp < 10)
        {
            *out = cached.value;
            return true;
        }

        *out = AimPoint{};
        void* ent = tf2::GetClientEntity(index);
        if (ent == nullptr)
            return false;
        PlayerSnapshot s;
        if (!ReadPlayer(ent, index, &s))
            return false;
        UpdateMotion(s);
        out->team   = s.team;
        out->health = s.health;
        out->origin[0] = s.origin.x;
        out->origin[1] = s.origin.y;
        out->origin[2] = s.origin.z;
        out->hasVel = VelocityOf(index, out->vel);
        // Prefer the model's real hitbox centres: head/chest/pelvis are the
        // volumes the server tests, attached to this frame's bone pose.
        tf2::HitboxPoints hp;
        if (tf2::GetHitboxPoints(ent, &hp) && hp.valid)
        {
            for (int k = 0; k < 3; ++k)
            {
                out->pos[k]   = hp.head[k];
                out->chest[k] = hp.chest[k];
            }
            out->valid = true;
            cached.index = index;
            cached.stamp = now;
            cached.value = *out;
            return true;
        }
        // Fallback: head aim point sits near the top of the (per-class,
        // crouch-aware) collision box; chest at ~55% height.
        out->pos[0]   = s.origin.x;
        out->pos[1]   = s.origin.y;
        out->pos[2]   = s.origin.z + s.maxs.z * 0.92f;
        out->chest[0] = s.origin.x;
        out->chest[1] = s.origin.y;
        out->chest[2] = s.origin.z + s.maxs.z * 0.55f;
        out->valid = true;
        cached.index = index;
        cached.stamp = now;
        cached.value = *out;
        return true;
    }

    // Puts the skybox/fog netvars back to their original values. Called when
    // the tint is disabled and before the DLL frees itself.
    void RestoreWorldTint()
    {
        RestoreTint();
    }

    void RestoreFov()
    {
        RestoreFovInternal();
    }

} // namespace esp
