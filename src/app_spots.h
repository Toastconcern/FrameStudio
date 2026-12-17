#pragma once
// App spots (a home's edits.json "appSpots", placed in Frame Studio): places on walls and tables for SteamVR's
// windows. SteamVR's dashboard does the placing (anchor_driver/patch_dashboard.py): a window let go of on a snap zone
// takes its place, turn and size; on a plain spot it lies flat there at its own size. Frame Home tells the dashboard
// where they are and shows them while a window is carried. Both through SteamVR's settings, section "framehome":
//   spots  (written here) "snap w h px py pz qw qx qy qz;" each: the home's world is the world anchor's space
//   drag   (the dashboard's) true while a window is carried
//   target (the dashboard's) the spot the carried window would go onto: its place in spots, -1 none

#include "core/tinyjson.h"
#include "guide_geom.h"
#include "home_edits.h"

#include <openvr.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace appspots {

struct Spot {
    float c[3], x[3], y[3], z[3];   // centre; right, up, out of the surface (unit)
    float w, h;
    bool snap;
};

inline std::vector<Spot> fromEdits(const std::vector<AppSpot>& in) {
    std::vector<Spot> out;
    for (const AppSpot& a : in) {
        Spot s{};
        const float* m = a.world;
        if (!std::all_of(m, m + 16, [](float v) { return std::isfinite(v); })) continue;   // (a damaged file)
        for (int k = 0; k < 3; ++k) { s.c[k] = m[12 + k]; s.x[k] = m[k]; s.y[k] = m[4 + k]; s.z[k] = m[8 + k]; }
        // its turn alone (Studio's gizmo scale is its size, kept apart)
        auto norm = [](float* v) { const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 1e-6f) for (int k = 0; k < 3; ++k) v[k] /= l; return l > 1e-6f; };
        if (!norm(s.x) || !norm(s.z)) continue;
        // y = z × x, x = y × z: square, whatever the matrix held
        s.y[0] = s.z[1] * s.x[2] - s.z[2] * s.x[1]; s.y[1] = s.z[2] * s.x[0] - s.z[0] * s.x[2]; s.y[2] = s.z[0] * s.x[1] - s.z[1] * s.x[0];
        if (!norm(s.y)) continue;   // (x along z: no surface to put a window on)
        s.x[0] = s.y[1] * s.z[2] - s.y[2] * s.z[1]; s.x[1] = s.y[2] * s.z[0] - s.y[0] * s.z[2]; s.x[2] = s.y[0] * s.z[1] - s.y[1] * s.z[0];
        // a window is never hung upside down: a spot whose up points down (a wall's, turned half round about its own
        // face in Studio) is turned the right way up. (One lying flat, its up level, is left as it is.)
        if (s.y[1] < -0.2f) for (int k = 0; k < 3; ++k) { s.x[k] = -s.x[k]; s.y[k] = -s.y[k]; }
        s.w = std::clamp(a.size[0], 0.2f, 8.0f);
        s.h = std::clamp(a.size[1], 0.2f, 8.0f);
        s.snap = a.snap;
        out.push_back(s);
    }
    return out;
}

// The rotation (columns x, y, z) as w, x, y, z.
inline void quat(const Spot& s, double q[4]) {
    auto m = [&](int r, int c) { const float* col = c == 0 ? s.x : c == 1 ? s.y : s.z; return double(col[r]); };
    const double t = m(0, 0) + m(1, 1) + m(2, 2);
    if (t > 0) { const double k = std::sqrt(t + 1) * 2; q[0] = k / 4; q[1] = (m(2, 1) - m(1, 2)) / k; q[2] = (m(0, 2) - m(2, 0)) / k; q[3] = (m(1, 0) - m(0, 1)) / k; }
    else if (m(0, 0) > m(1, 1) && m(0, 0) > m(2, 2)) { const double k = std::sqrt(1 + m(0, 0) - m(1, 1) - m(2, 2)) * 2; q[0] = (m(2, 1) - m(1, 2)) / k; q[1] = k / 4; q[2] = (m(0, 1) + m(1, 0)) / k; q[3] = (m(0, 2) + m(2, 0)) / k; }
    else if (m(1, 1) > m(2, 2)) { const double k = std::sqrt(1 + m(1, 1) - m(0, 0) - m(2, 2)) * 2; q[0] = (m(0, 2) - m(2, 0)) / k; q[1] = (m(0, 1) + m(1, 0)) / k; q[2] = k / 4; q[3] = (m(1, 2) + m(2, 1)) / k; }
    else { const double k = std::sqrt(1 + m(2, 2) - m(0, 0) - m(1, 1)) * 2; q[0] = (m(1, 0) - m(0, 1)) / k; q[1] = (m(0, 2) + m(2, 0)) / k; q[2] = (m(1, 2) + m(2, 1)) / k; q[3] = k / 4; }
}

inline bool wallFacing(const Spot& s) { return std::abs(s.z[1]) < 0.5f; }

inline std::string encode(const std::vector<Spot>& spots) {
    std::string out;
    char b[200];
    for (const Spot& s : spots) {
        double q[4];
        quat(s, q);
        std::snprintf(b, sizeof b, "%d %.3f %.3f %.4f %.4f %.4f %.5f %.5f %.5f %.5f;", s.snap ? 1 : 0, s.w, s.h, s.c[0], s.c[1], s.c[2], q[0], q[1], q[2], q[3]);
        out += b;
    }
    return out;
}

// SteamVR's side: what it was last told, and whether a window is being carried.
class Link {
public:
    // The home's spots (none: an empty list): told to the dashboard when they change.
    void publish(const std::string& text) {
        if (published_ && text == last_) return;
        vr::IVRSettings* s = vr::VRSettings();
        if (!s) return;
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        s->SetString("framehome", "spots", text.c_str(), &err);
        if (err != vr::VRSettingsError_None) { std::fprintf(stderr, "[frame-home] app spots couldn't be told to SteamVR (%d)\n", int(err)); return; }
        last_ = text;
        published_ = true;
    }
    bool carrying() {
        vr::IVRSettings* s = vr::VRSettings();
        if (!s) return false;
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        const bool on = s->GetBool("framehome", "drag", &err);
        return err == vr::VRSettingsError_None && on;
    }
    // The spot the carried window would go onto (its index; -1 none), and where the window will be on it: its width
    // and height, its middle across and up the spot (fit[0] 0: not said).
    int target(float fit[4]) {
        fit[0] = fit[1] = fit[2] = fit[3] = 0;
        vr::IVRSettings* s = vr::VRSettings();
        if (!s) return -1;
        char b[96] = {};
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        s->GetString("framehome", "target", b, sizeof b, &err);
        if (err != vr::VRSettingsError_None || !b[0]) return -1;
        int i = -1;
        float f[4];
        const int n = std::sscanf(b, "%d %f %f %f %f", &i, &f[0], &f[1], &f[2], &f[3]);
        if (n == 5 && std::isfinite(f[0] + f[1] + f[2] + f[3]) && f[0] > 0.01f && f[1] > 0.01f && f[0] < 20 && f[1] < 20)
            for (int k = 0; k < 4; ++k) fit[k] = f[k];
        return n >= 1 ? i : -1;
    }
    void forget() { published_ = false; }
    // The windows out in the world, as the dashboard last said ("windows": [{k, n, c, q, h, w}, ...]).
    static std::string windows() {
        vr::IVRSettings* s = vr::VRSettings();
        if (!s) return {};
        static std::vector<char> b(65536);
        b[0] = 0;
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        s->GetString("framehome", "windows", b.data(), static_cast<uint32_t>(b.size()), &err);
        return err == vr::VRSettingsError_None ? std::string(b.data()) : std::string();
    }

private:
    std::string last_;
    bool published_ = false;
};

// The windows out in the world as the dashboard last measured them: each one's middle, its half-width and half-height
// axes (right, up) and the way its picture faces.
struct WindowPlace { guide::P m, r, u, n; };
inline void parseWindows(const std::string& json, std::vector<WindowPlace>& out) {
    out.clear();
    tinyjson::Value v;
    try { v = tinyjson::parse(json); } catch (...) { return; }
    if (!v.isArray()) return;
    for (size_t i = 0; i < v.size() && i < 64; ++i) {
        const tinyjson::Value& e = v[i];
        if (!e.isObject() || !e.has("c") || !e.has("q") || !e.has("h") || !e.has("w")) continue;
        const tinyjson::Value &c = e["c"], &q = e["q"];
        if (c.size() != 3 || q.size() != 4) continue;
        const float w = static_cast<float>(e["w"].asFloat()), h = static_cast<float>(e["h"].asFloat());
        float qw = static_cast<float>(q[0].asFloat()), qx = static_cast<float>(q[1].asFloat()), qy = static_cast<float>(q[2].asFloat()), qz = static_cast<float>(q[3].asFloat());
        const float ql = std::sqrt(qw * qw + qx * qx + qy * qy + qz * qz);
        if (!std::isfinite(w + h + ql) || w < 0.02f || h < 0.02f || w > 40 || h > 40 || ql < 1e-6f) continue;
        qw /= ql; qx /= ql; qy /= ql; qz /= ql;
        auto rot = [&](guide::P p) {   // q * p * q^-1
            const guide::P u{qx, qy, qz}, t = guide::cross(u, p) * 2.0f;
            return p + t * qw + guide::cross(u, t);
        };
        const guide::P m{static_cast<float>(c[0].asFloat()), static_cast<float>(c[1].asFloat()), static_cast<float>(c[2].asFloat())};
        if (!std::isfinite(m.x + m.y + m.z)) continue;
        out.push_back({m, rot({1, 0, 0}) * (w / 2), rot({0, 1, 0}) * (h / 2), rot({0, 0, 1})});
    }
}

// The windows' mask (Settings > Walls hide windows) for your head where it is now: each window seen from the front a
// quad its size, 2 cm toward you (so a window hung on a wall, 1 cm out from it, isn't hidden by that wall), alpha 1
// where the home is in front of it, a little past its edges. (From behind there's nothing to hide: SteamVR draws windows one-sided.)
// cut: each window seen from the front exactly its size, just in front of it: where one is in front of the home the mask is
// cleared again, so one window's hidden margin never covers another window in front of the wall.
inline void windowMask(const std::vector<WindowPlace>& wins, const float head[3], std::vector<GuideVertex>& out, std::vector<GuideVertex>& cut) {
    out.clear(); cut.clear();
    const guide::P H{head[0], head[1], head[2]};
    for (const WindowPlace& w : wins) {
        if (guide::dot(H - w.m, w.n) < 0) continue;
        // Past the picture on every side: its frame and rounded edge, and the margin a frame of the home made a moment
        // before (carried on to now, roughly, as you walk) can be off by; below, the window's bar too.
        const float hw = std::sqrt(guide::dot(w.r, w.r)), hh = std::sqrt(guide::dot(w.u, w.u));
        if (hw < 1e-4f || hh < 1e-4f) continue;
        const guide::P x = w.r * (1 / hw), y = w.u * (1 / hh);
        constexpr float kSide = 0.05f, kTop = 0.05f, kBottom = 0.16f;
        const guide::P m = w.m + w.n * 0.02f;
        const guide::P l = x * -(hw + kSide), rr = x * (hw + kSide), b = y * -(hh + kBottom), t = y * (hh + kTop);
        const guide::C on{0, 0, 0, 1};
        guide::quad(out, m + l + b, on, m + rr + b, on, m + rr + t, on, m + l + t, on);
        const guide::P mc = w.m + w.n * 0.005f;
        const guide::C off{0, 0, 0, 0};
        guide::quad(cut, mc - w.r - w.u, off, mc + w.r - w.u, off, mc + w.r + w.u, off, mc - w.r + w.u, off);
    }
}

// Shown only while a window is carried: each spot a thin rounded outline (one lying flat, a desk's or a floor's, also a
// faint see-through fill; one on a wall the outline alone); the one the window would go onto lit up, a bright outline
// pulsing gently, two glints (pale aqua, fading in and out) running round it opposite each other, blended into the white. amount: 0..1
// (fades in and out); lit: each spot's 0..1 (faded in as the window comes over it, out as it leaves); pulse: 0..1,
// the pulse's brightness now; spin: 0..1, where the glints are round the outline.
// rect: each spot's outline as drawn now, [width, height, across, up] (empty: the spot's own); the lit one's hugs the
// window it would take. seconds: a clock for the glints (they go round at a steady pace, longer on a bigger spot).
inline void draw(std::vector<GuideVertex>& o, const std::vector<Spot>& spots, float amount, const std::vector<float>& lit, float pulse,
                 const std::vector<std::array<float, 4>>& rect, double seconds) {
    if (amount <= 0.01f) return;
    using guide::P;
    using guide::C;
    // linear colour: the others barely there, the target clear
    const C dimFill{0.035f, 0.035f, 0.04f, 0.12f}, dimLine{0.16f, 0.16f, 0.17f, 0.40f};
    const C litFill{0.22f, 0.22f, 0.24f, 0.30f}, litLine{0.80f, 0.80f, 0.84f, 0.90f};
    // the lit outline: a clean white; its two glints a pale aqua that melts into it (both ends fading)
    const C white{0.92f, 0.95f, 0.95f, 0.92f};
    const C glintCol[2] = {{0.62f, 0.93f, 0.95f, 0.95f}, {0.62f, 0.93f, 0.95f, 0.95f}};
    const float glow = 0.80f + 0.20f * std::clamp(pulse, 0.0f, 1.0f);   // the lit one breathes (80..100%)
    std::vector<float> pu, pv, ps;                                       // the outline's middle line: points, distance along
    for (size_t i = 0; i < spots.size(); ++i) {
        const Spot& s = spots[i];
        const float t = i < lit.size() ? std::clamp(lit[i], 0.0f, 1.0f) : 0.0f;
        C fill = guide::mix(dimFill, litFill, t * glow), line = guide::mix(dimLine, litLine, t * glow);
        fill.a *= amount;
        line.a *= amount;
        const std::array<float, 4> rc = i < rect.size() && rect[i][0] > 0 ? rect[i] : std::array<float, 4>{s.w, s.h, 0, 0};
        const P c{s.c[0] + s.z[0] * 0.006f + s.x[0] * rc[2] + s.y[0] * rc[3], s.c[1] + s.z[1] * 0.006f + s.x[1] * rc[2] + s.y[1] * rc[3],
                  s.c[2] + s.z[2] * 0.006f + s.x[2] * rc[2] + s.y[2] * rc[3]};
        const P X{s.x[0], s.x[1], s.x[2]}, Y{s.y[0], s.y[1], s.y[2]};
        auto at = [&](float u, float v) { return P{c.x + X.x * u + Y.x * v, c.y + X.y * u + Y.y * v, c.z + X.z * u + Y.z * v}; };
        const float hw = rc[0] * 0.5f, hh = rc[1] * 0.5f;
        const float th = 0.008f + 0.010f * t;
        const float rad = std::clamp(0.035f * std::min(rc[0], rc[1]), 0.01f, 0.04f);   // the corners: slightly rounded, as SteamVR's windows'
        // the outline's middle line, anticlockwise from the bottom edge's middle: straight runs in pieces of 2 cm or
        // less (so a glint fades along them), each corner a quarter circle in 10
        pu.clear(); pv.clear(); ps.clear();
        const float r = std::max(rad - th * 0.5f, 0.001f), ex = hw - th * 0.5f, ey = hh - th * 0.5f;
        const float cx[4] = {ex - r, ex - r, -ex + r, -ex + r}, cy[4] = {-ey + r, ey - r, ey - r, -ey + r};
        auto add = [&](float u, float v) {
            if (!pu.empty()) { const float du = u - pu.back(), dv = v - pv.back(); ps.push_back(ps.back() + std::sqrt(du * du + dv * dv)); }
            else ps.push_back(0);
            pu.push_back(u); pv.push_back(v);
        };
        auto run = [&](float u0, float v0, float u1, float v1) {
            const int n = std::max(1, int(std::ceil(std::hypot(u1 - u0, v1 - v0) / 0.02f)));
            for (int k = 1; k <= n; ++k) add(u0 + (u1 - u0) * k / n, v0 + (v1 - v0) * k / n);
        };
        add(0, -ey);
        for (int q = 0; q < 4; ++q) {   // to corner q's start, then round it
            const float a0 = -1.5707963f + q * 1.5707963f;
            run(pu.back(), pv.back(), cx[q] + r * std::cos(a0), cy[q] + r * std::sin(a0));
            for (int k = 1; k <= 10; ++k) { const float a1 = a0 + 1.5707963f * k / 10; add(cx[q] + r * std::cos(a1), cy[q] + r * std::sin(a1)); }
        }
        run(pu.back(), pv.back(), 0, -ey);
        const float per = ps.back();
        if (!wallFacing(s)) {   // a flat one's fill: a fan from the middle to the outline
            for (size_t k = 0; k + 1 < pu.size(); ++k)
                guide::quad(o, at(0, 0), fill, at(pu[k], pv[k]), fill, at(pu[k + 1], pv[k + 1]), fill, at(0, 0), fill);
        }
        // the glints: two, half the way round from each other, a head and a tail fading behind it (a fifth of the way
        // round: longer on a bigger spot), mixed into the outline's white. Once round in 4.2 s and 1 s more for each
        // metre of outline: slow, and about as slow on a big spot as a small one
        const float len = per * 0.2f;
        const float spin = static_cast<float>(std::fmod(seconds / (4.2 + 1.0 * per), 1.0));
        auto pearl = [&](float) {   // the outline's white (the dim spots plain grey)
            C p = guide::mix(line, C{white.r * glow, white.g * glow, white.b * glow, white.a}, t);
            p.a = line.a;
            return p;
        };
        int which = 0;   // (glintAt: the glint that's strongest there, 0 aqua or 1 mint)
        auto glintAt = [&](float d) {
            if (t <= 0.01f) return 0.0f;
            float best = 0;
            for (int g = 0; g < 2; ++g) {
                float behind = std::fmod((spin + 0.5f * g) * per - d, per); if (behind < 0) behind += per;
                // brightest in its middle, fading out to the white at both its ends
                if (behind < len) {
                    const float x = 1.0f - std::fabs(2.0f * behind / len - 1.0f), v = x * x * (3.0f - 2.0f * x);
                    if (v > best) { best = v; which = g; }
                }
            }
            return best * t;
        };
        for (size_t k = 0; k + 1 < pu.size(); ++k) {
            // the outline's band: the middle line, out and in by half the thickness (along its normal)
            auto edge = [&](size_t j, float side, float& u, float& v) {
                const size_t a = j > 0 ? j - 1 : j, b = j + 1 < pu.size() ? j + 1 : j;
                float tu = pu[b] - pu[a], tv = pv[b] - pv[a]; const float l = std::max(1e-6f, std::hypot(tu, tv)); tu /= l; tv /= l;
                u = pu[j] + tv * side * th * 0.5f; v = pv[j] - tu * side * th * 0.5f;
            };
            float u0o, v0o, u1o, v1o, u0i, v0i, u1i, v1i;
            edge(k, 1, u0o, v0o); edge(k + 1, 1, u1o, v1o); edge(k, -1, u0i, v0i); edge(k + 1, -1, u1i, v1i);
            const float g0 = glintAt(ps[k]) * 0.8f; const int k0 = which;
            const float g1 = glintAt(ps[k + 1]) * 0.8f; const int k1 = which;
            const C w0 = pearl(ps[k]), w1 = pearl(ps[k + 1]);
            C c0 = guide::mix(w0, glintCol[k0], g0), c1 = guide::mix(w1, glintCol[k1], g1);
            c0.a = std::max(line.a, glintCol[k0].a * g0 * amount); c1.a = std::max(line.a, glintCol[k1].a * g1 * amount);
            guide::quad(o, at(u0o, v0o), c0, at(u1o, v1o), c1, at(u1i, v1i), c1, at(u0i, v0i), c0);
            if (t > 0.01f) {   // a barely-there soft edge just outside the lit one's outline (5 mm)
                float u0g, v0g, u1g, v1g;
                const float keep = th;
                edge(k, 1.0f + 2.0f * 0.005f / keep, u0g, v0g); edge(k + 1, 1.0f + 2.0f * 0.005f / keep, u1g, v1g);
                C h0 = c0, h1 = c1, z0 = c0, z1 = c1;
                h0.a = h1.a = 0.07f * t * amount;
                z0.a = z1.a = 0;
                guide::quad(o, at(u0o, v0o), h0, at(u1o, v1o), h1, at(u1g, v1g), z1, at(u0g, v0g), z0);
            }
        }
    }
}

}  // namespace appspots
