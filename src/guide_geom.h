#pragma once
// Guide geometry: what Frame Home draws itself to show you where you're going (the teleport arc and its landing
// marker, the seats you can sit in, the pointer on a seat). Built on the CPU each frame as plain world-space
// triangles with a colour each, and drawn by HslRenderer::setGuide over the scene (depth tested, so walls hide it,
// with a faint copy where it's hidden). It's Frame Home's own frame, so it shows in system mode too, where
// SteamVR overlays of a non-scene app can't be relied on.
#include <algorithm>
#include <cmath>
#include <vector>

struct GuideVertex { float pos[3]; float rgba[4]; };   // world (home) space; linear colour, straight alpha

// What locomotion wants shown this frame (Locomotion::guide()).
struct LocoGuide {
    bool aiming = false, valid = false, seat = false;   // the arc is up; it lands; it lands on a seat
    std::vector<float> arc;                              // xyz points, the hand first, the end last
    float target[3] = {0, 0, 0}, normal[3] = {0, 1, 0};  // landing point and its surface's normal
    float aimTime = 0;                                   // seconds the arc has been up (it fades in)
    struct Seat { float pos[3]; float yaw; bool hot; float near = 1; };   // hot: pointed at (or the arc lands on it); near: 0..1 fade
    std::vector<Seat> seats;                             // seats near you (not the one you sit in)
    bool pointer = false;                                // a hand points at a seat: a short line to it
    float pointerFrom[3] = {0, 0, 0}, pointerTo[3] = {0, 0, 0};
};

namespace guide {

struct P { float x, y, z; };
inline P operator+(P a, P b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline P operator-(P a, P b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline P operator*(P a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(P a, P b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline P cross(P a, P b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline P norm(P a) { const float l = std::sqrt(dot(a, a)); return l > 1e-9f ? a * (1 / l) : P{0, 1, 0}; }
inline float smooth(float e0, float e1, float x) { const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f); return t * t * (3 - 2 * t); }

struct C { float r, g, b, a; };
inline C mix(C a, C b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
inline C alpha(C c, float a) { return {c.r, c.g, c.b, c.a * a}; }

inline void vert(std::vector<GuideVertex>& o, P p, C c) { o.push_back({{p.x, p.y, p.z}, {c.r, c.g, c.b, c.a}}); }
inline void tri(std::vector<GuideVertex>& o, P a, C ca, P b, C cb, P c, C cc) { vert(o, a, ca); vert(o, b, cb); vert(o, c, cc); }
inline void quad(std::vector<GuideVertex>& o, P a, C ca, P b, C cb, P c, C cc, P d, C cd) { tri(o, a, ca, b, cb, c, cc); tri(o, a, ca, c, cc, d, cd); }

// Two axes across a surface with normal n.
inline void basis(P n, P& u, P& w) {
    u = norm(cross(std::fabs(n.y) < 0.9f ? P{0, 1, 0} : P{1, 0, 0}, n));
    w = cross(n, u);
}

// A flat band between radii r0 and r1 around c (in the u/w plane), soft-edged: transparent at both rims, `col`
// along its middle.
inline void ring(std::vector<GuideVertex>& o, P c, P u, P w, float r0, float r1, C col, int segs = 64) {
    const float rm = (r0 + r1) * 0.5f;
    const C clear = alpha(col, 0);
    for (int i = 0; i < segs; ++i) {
        const float a0 = 6.2831853f * i / segs, a1 = 6.2831853f * (i + 1) / segs;
        const P d0 = u * std::cos(a0) + w * std::sin(a0), d1 = u * std::cos(a1) + w * std::sin(a1);
        quad(o, c + d0 * r0, clear, c + d1 * r0, clear, c + d1 * rm, col, c + d0 * rm, col);
        quad(o, c + d0 * rm, col, c + d1 * rm, col, c + d1 * r1, clear, c + d0 * r1, clear);
    }
}

// A filled disc, `mid` at the centre fading to `rim` at radius r.
inline void disc(std::vector<GuideVertex>& o, P c, P u, P w, float r, C mid, C rim, int segs = 48) {
    for (int i = 0; i < segs; ++i) {
        const float a0 = 6.2831853f * i / segs, a1 = 6.2831853f * (i + 1) / segs;
        tri(o, c, mid, c + (u * std::cos(a0) + w * std::sin(a0)) * r, rim, c + (u * std::cos(a1) + w * std::sin(a1)) * r, rim);
    }
}

// The comfort vignette: the edges of view darkened by `amount` (0..1) while you move without moving yourself. A band
// a hand's width in front of the eyes, facing along f (u, w across it): clear inside `inner`, dark from `outer` (both
// tangents of the angle off the view's centre) out past the edge of view.
inline void vignette(std::vector<GuideVertex>& o, P eye, P f, P u, P w, float inner, float outer, float amount, int segs = 48) {
    const float d = 0.25f;
    const P c = eye + f * d;
    const C clear{0, 0, 0, 0}, dark{0, 0, 0, amount};
    for (int i = 0; i < segs; ++i) {
        const float a0 = 6.2831853f * i / segs, a1 = 6.2831853f * (i + 1) / segs;
        const P d0 = u * std::cos(a0) + w * std::sin(a0), d1 = u * std::cos(a1) + w * std::sin(a1);
        quad(o, c + d0 * (inner * d), clear, c + d1 * (inner * d), clear, c + d1 * (outer * d), dark, c + d0 * (outer * d), dark);
        quad(o, c + d0 * (outer * d), dark, c + d1 * (outer * d), dark, c + d1 * (4.0f * d), dark, c + d0 * (4.0f * d), dark);
    }
}

// A chevron (an arrowhead ">") pointing along f in the plane of f and s, its tip at `tip`: one solid V, its two arms
// mitred into a single sharp point (not two strokes that cross), with a thin soft fringe on its edges. size: how far
// each arm reaches back (and out); thick: the arms' width.
inline void chevron(std::vector<GuideVertex>& o, P tip, P f, P s, float size, float thick, C col) {
    f = norm(f); s = norm(s - f * dot(s, f));
    const C clear = alpha(col, 0);
    const float fr = thick * 0.3f;                       // the fringe, past the solid edge
    const float k = 1.41421356f;                         // (arms at 45 degrees: the mitre is thick * sqrt 2 back)
    const P inner = tip - f * (thick * k);               // the notch, where the arms' inner edges meet
    const P outerTip = tip + f * (fr * k), innerFr = inner - f * (fr * k);
    for (float side : {-1.0f, 1.0f}) {
        const P d = norm(f * -1.0f + s * side);          // along the arm, away from the tip
        const P in = norm(f * -1.0f - s * side);         // across the arm, toward its inner edge
        const float L = size * k;
        const P a0 = tip + d * L, a1 = a0 + in * thick;  // the arm's end: outer and inner corner (square cut)
        // the solid arm: tip, end, notch
        quad(o, tip, col, a0, col, a1, col, inner, col);
        // fringes: outside the outer edge, inside the inner edge, and past the square end
        quad(o, outerTip, clear, a0 - in * fr, clear, a0, col, tip, col);
        quad(o, inner, col, a1, col, a1 + in * fr, clear, innerFr, clear);
        quad(o, a0, col, a0 + d * fr, clear, a1 + d * fr, clear, a1, col);
    }
}

// A camera-facing ribbon along the points, soft-edged across. width(s, u) / colour(s, u): s metres from the
// start, u = s / length.
template <typename W, typename K>
inline void ribbon(std::vector<GuideVertex>& o, const std::vector<P>& pts, P eye, W width, K colour) {
    if (pts.size() < 2) return;
    std::vector<float> s(pts.size(), 0);
    for (size_t i = 1; i < pts.size(); ++i) s[i] = s[i - 1] + std::sqrt(dot(pts[i] - pts[i - 1], pts[i] - pts[i - 1]));
    const float len = std::max(s.back(), 1e-4f);
    P prevL{}, prevM{}, prevR{};
    C prevC{};
    for (size_t i = 0; i < pts.size(); ++i) {
        const P t = norm(pts[std::min(i + 1, pts.size() - 1)] - pts[i > 0 ? i - 1 : 0]);
        const P side = norm(cross(t, eye - pts[i])) * width(s[i], s[i] / len);
        const C c = colour(s[i], s[i] / len);
        const P L = pts[i] - side, M = pts[i], R = pts[i] + side;
        if (i > 0) {
            quad(o, prevL, alpha(prevC, 0), L, alpha(c, 0), M, c, prevM, prevC);
            quad(o, prevM, prevC, M, c, R, alpha(c, 0), prevR, alpha(prevC, 0));
        }
        prevL = L; prevM = M; prevR = R; prevC = c;
    }
}

// A crisp camera-facing ribbon: solid across most of its width, with a thin soft fringe each side (anti-aliased,
// not blurred). width(s, u) is the half width; colour(s, u) as ribbon's.
template <typename W, typename K>
inline void ribbonCrisp(std::vector<GuideVertex>& o, const std::vector<P>& pts, P eye, W width, K colour, float fringe = 0.35f) {
    if (pts.size() < 2) return;
    std::vector<float> s(pts.size(), 0);
    for (size_t i = 1; i < pts.size(); ++i) s[i] = s[i - 1] + std::sqrt(dot(pts[i] - pts[i - 1], pts[i] - pts[i - 1]));
    const float len = std::max(s.back(), 1e-4f);
    P pv[4] = {};
    C prevC{};
    for (size_t i = 0; i < pts.size(); ++i) {
        const P t = norm(pts[std::min(i + 1, pts.size() - 1)] - pts[i > 0 ? i - 1 : 0]);
        const P side = norm(cross(t, eye - pts[i])) * width(s[i], s[i] / len);
        const C c = colour(s[i], s[i] / len);
        const P v[4] = {pts[i] - side, pts[i] - side * (1 - fringe), pts[i] + side * (1 - fringe), pts[i] + side};
        if (i > 0) {
            quad(o, pv[0], alpha(prevC, 0), v[0], alpha(c, 0), v[1], c, pv[1], prevC);
            quad(o, pv[1], prevC, v[1], c, v[2], c, pv[2], prevC);
            quad(o, pv[2], prevC, v[2], c, v[3], alpha(c, 0), pv[3], alpha(prevC, 0));
        }
        for (int k = 0; k < 4; ++k) pv[k] = v[k];
        prevC = c;
    }
}

// A smooth curve through the points (Catmull-Rom, `sub` pieces between each two).
inline std::vector<P> smoothCurve(const std::vector<P>& in, int sub = 8) {
    if (in.size() < 3) return in;
    std::vector<P> out;
    for (size_t i = 0; i + 1 < in.size(); ++i) {
        const P p0 = in[i > 0 ? i - 1 : 0], p1 = in[i], p2 = in[i + 1], p3 = in[std::min(i + 2, in.size() - 1)];
        for (int k = 0; k < sub; ++k) {
            const float t = float(k) / sub, t2 = t * t, t3 = t2 * t;
            out.push_back((p1 * 2.0f + (p2 - p0) * t + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * t2 + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * t3) * 0.5f);
        }
    }
    out.push_back(in.back());
    return out;
}

// The points resampled every `step` metres (dashes need even spacing; the arc's own points are 7 m/s x 30 ms).
inline std::vector<P> resample(const std::vector<P>& in, float step) {
    std::vector<P> out;
    if (in.empty()) return out;
    out.push_back(in[0]);
    float carry = 0;
    for (size_t i = 1; i < in.size(); ++i) {
        const P d = in[i] - in[i - 1];
        const float l = std::sqrt(dot(d, d));
        float at = step - carry;
        for (; at < l; at += step) out.push_back(in[i - 1] + d * (at / l));
        carry = l - (at - step);
    }
    if (std::sqrt(dot(out.back() - in.back(), out.back() - in.back())) > 1e-4f) out.push_back(in.back());
    return out;
}

}  // namespace guide

// Everything in `g` as triangles, for an eye at `eye` (ribbons face it) at time `t` seconds (dashes flow, rings
// pulse). Appends to `out`.
inline void buildGuide(const LocoGuide& g, const float eye[3], float t, std::vector<GuideVertex>& out) {
    using namespace guide;
    const P E{eye[0], eye[1], eye[2]};
    const C red{1.00f, 0.32f, 0.26f, 1}, gold{1.00f, 0.78f, 0.42f, 1};
    const float appear = smooth(0.0f, 0.12f, g.aimTime);
    const float pulse = 0.5f + 0.5f * std::sin(t * 6.2831853f * 1.1f);   // ~1 Hz: alive, not flashing

    // Seats near you: small and low, lying flat on the cushion, so they're there when you look for them and out
    // of the way when you don't: a thin ring the size of a coaster with a little arrow inside it the way the seat
    // faces. Far ones fade (s.near); pointed at, it brightens, grows a touch and a small "here" arrow floats over it.
    for (const LocoGuide::Seat& s : g.seats) {
        const P c{s.pos[0], s.pos[1] + 0.06f, s.pos[2]};   // a little over the seat point: cushions sit above it
        const P f{-std::sin(s.yaw), 0, -std::cos(s.yaw)}, r{std::cos(s.yaw), 0, -std::sin(s.yaw)}, up{0, 1, 0};
        const float grow = s.hot ? 1.15f + 0.04f * pulse : 1.0f;
        const float k = s.hot ? 0.85f + 0.15f * pulse : 0.45f * s.near;
        if (k < 0.01f) continue;
        const C col = alpha(s.hot ? mix(gold, C{1, 0.96f, 0.9f, 1}, 0.35f) : gold, k);
        const float R = 0.085f * grow;
        ring(out, c, r, f, R - 0.007f, R + 0.007f, col, 48);
        chevron(out, c + f * (0.035f * grow), f, r, 0.03f * grow, 0.011f * grow, col);
        if (s.hot) {                                        // a "here" arrow pointing down at it, above chair backs
            const P over = c + up * (0.42f + 0.025f * pulse);
            const P across = norm(cross(up, E - over));
            chevron(out, over, up * -1.0f, across, 0.035f, 0.012f, col);
        }
    }

    // The pointer: from the hand to the seat it's on, fading in from the hand.
    if (g.pointer) {
        const P a{g.pointerFrom[0], g.pointerFrom[1], g.pointerFrom[2]}, b{g.pointerTo[0], g.pointerTo[1], g.pointerTo[2]};
        std::vector<P> line;
        for (int i = 0; i <= 24; ++i) line.push_back(a + (b - a) * (i / 24.0f));
        ribbon(out, line, E, [](float, float u) { return 0.003f + 0.002f * u; },
               [&](float, float u) { return alpha(gold, 0.85f * smooth(0.0f, 0.35f, u)); });
        P u, w;
        basis(norm(E - b), u, w);
        disc(out, b, u, w, 0.018f, alpha(C{1, 0.95f, 0.85f, 1}, 0.9f), alpha(gold, 0), 16);
    }

    if (!g.aiming || g.arc.size() < 6) return;
    std::vector<P> raw;
    for (size_t i = 0; i + 2 < g.arc.size(); i += 3) raw.push_back({g.arc[i], g.arc[i + 1], g.arc[i + 2]});
    const std::vector<P> pts = resample(smoothCurve(raw, 6), 0.016f);   // (smooth at any distance, ~300 points on a long arc)
    // Styled as the app spots' outlines: a clean white line, no glow, with soft pale-aqua glints running along it,
    // each fading into the white at both ends. Aimed nowhere: dim red and still.
    const C white{0.92f, 0.95f, 0.95f, 1}, glint{0.62f, 0.93f, 0.95f, 1};
    const C tip = g.seat ? gold : white;
    auto glintAt = [](float x, float len) {   // x: distance behind a glint's front; 0 outside it, 1 in its middle
        if (x < 0 || x > len) return 0.0f;
        const float v = 1.0f - std::fabs(2.0f * x / len - 1.0f);
        return v * v * (3.0f - 2.0f * v);
    };
    auto core = [&](float s, float u) {
        const float hand = smooth(0.0f, 0.35f, s);
        if (!g.valid) return alpha(red, 0.55f * hand * appear * (1 - 0.6f * smooth(0.7f, 1.0f, u)));
        // a glint every 70 cm, flowing toward the landing at 1.1 m/s, 30 cm long
        float x = std::fmod(t * 1.1f - s, 0.7f); if (x < 0) x += 0.7f;
        const C base = mix(white, tip, smooth(0.6f, 1.0f, u));
        return alpha(mix(base, glint, 0.8f * glintAt(x, 0.3f)), 0.92f * hand * appear);
    };
    ribbonCrisp(out, pts, E, [](float, float u) { return 0.0045f + 0.002f * u; }, core);
    if (!g.valid) return;

    // The landing marker, flat on the surface: a thin white ring with two pale-aqua glints running round it opposite
    // each other (fading in and out), and a white chevron pointing the way you're going. No glow, no ripples.
    const P n = norm(P{g.normal[0], g.normal[1], g.normal[2]});
    const P c = P{g.target[0], g.target[1], g.target[2]} + n * 0.012f;
    P u, w;
    basis(n, u, w);
    const float R = 0.26f, th = 0.008f, fr = 0.004f;   // half thickness, and its soft fringe each side
    const int segs = 160;
    const float per = 6.2831853f * R, len = per * 0.2f, spin = std::fmod(t / (4.2f + 1.0f * per), 1.0f);
    for (int i = 0; i < segs; ++i) {
        const float a0 = 6.2831853f * i / segs, a1 = 6.2831853f * (i + 1) / segs;
        auto colAt = [&](float a) {
            const float d = a / 6.2831853f * per;
            float best = 0;
            for (int k = 0; k < 2; ++k) { float b = std::fmod((spin + 0.5f * k) * per - d, per); if (b < 0) b += per; best = std::max(best, glintAt(b, len)); }
            return alpha(mix(tip, glint, 0.8f * best), 0.92f * appear);
        };
        const C c0 = colAt(a0), c1 = colAt(a1);
        const P d0 = u * std::cos(a0) + w * std::sin(a0), d1 = u * std::cos(a1) + w * std::sin(a1);
        quad(out, c + d0 * (R - th - fr), alpha(c0, 0), c + d1 * (R - th - fr), alpha(c1, 0), c + d1 * (R - th), c1, c + d0 * (R - th), c0);
        quad(out, c + d0 * (R - th), c0, c + d1 * (R - th), c1, c + d1 * (R + th), c1, c + d0 * (R + th), c0);
        quad(out, c + d0 * (R + th), c0, c + d1 * (R + th), c1, c + d1 * (R + th + fr), alpha(c1, 0), c + d0 * (R + th + fr), alpha(c0, 0));
    }
    // which way: from the hand toward the target, along the surface
    P f = P{g.target[0], g.target[1], g.target[2]} - raw.front();
    f = f - n * dot(f, n);
    if (dot(f, f) > 1e-6f) {
        f = norm(f);
        chevron(out, c + f * (R - 0.06f), f, cross(n, f), 0.07f, 0.018f, alpha(tip, 0.9f * appear));
    }
}
