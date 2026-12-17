// Grab-able objects (Frame Studio: Physics > Grab, only what the creator turned on): hold grip on one to pick it up,
// let go to throw it; it falls and bounces off the home.
//
// Each is a rigid box (its mesh's bounds): its eight corners are what touch the world. Every step a corner's path is
// traced against the home's surfaces (grav::Surfaces: colliders, walls, floors, the navmesh), and a corner that went
// into one is pushed back out with an impulse (bounce along the surface, friction across it) that also spins the box:
// a book lands flat, a box tips over its edge. Below everything there is always the floor you stand on. Still for half
// a second: asleep (no work) until it's picked up again. Fallen out of the world: back where it started.
#pragma once

#include "gravity.h"
#include "hsl_scene.h"
#include "home_edits.h"

#include <openvr.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace grab {

using grav::V;

// 3x3 rotation, column-major columns: x, y, z axes.
struct R3 {
    V c[3] = {V(1, 0, 0), V(0, 1, 0), V(0, 0, 1)};
    V operator*(const V& v) const { return c[0] * v.x + c[1] * v.y + c[2] * v.z; }
    V t(const V& v) const { return {grav::dot(c[0], v), grav::dot(c[1], v), grav::dot(c[2], v)}; }   // transposed
};
inline R3 orthonormal(R3 r) {
    r.c[0] = grav::norm(r.c[0]);
    r.c[1] = grav::norm(r.c[1] - r.c[0] * grav::dot(r.c[0], r.c[1]));
    r.c[2] = grav::cross(r.c[0], r.c[1]);
    return r;
}
inline R3 rotateBy(const R3& r, const V& w, float dt) {   // r turned by angular velocity w for dt
    const float a = grav::len(w) * dt;
    if (a < 1e-7f) return r;
    const V k = w * (1.0f / grav::len(w));
    R3 o;
    for (int i = 0; i < 3; ++i) o.c[i] = grav::rotate(r.c[i], k, a);
    return orthonormal(o);
}
// The rotation taking a to b, as an angular velocity over dt (for throws: the hand's spin).
inline V spinBetween(const R3& a, const R3& b, float dt) {
    // d = b a^T = sum over the axes of outer(b's, a's)
    float m[3][3] = {};
    for (int k = 0; k < 3; ++k) {
        const float bv[3] = {b.c[k].x, b.c[k].y, b.c[k].z}, av[3] = {a.c[k].x, a.c[k].y, a.c[k].z};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) m[i][j] += bv[i] * av[j];
    }
    const float tr = m[0][0] + m[1][1] + m[2][2];
    const float ang = std::acos(std::clamp((tr - 1) * 0.5f, -1.0f, 1.0f));
    if (ang < 1e-5f || dt <= 0) return V(0, 0, 0);
    const V axis(m[2][1] - m[1][2], m[0][2] - m[2][0], m[1][0] - m[0][1]);
    const float l = grav::len(axis);
    if (l < 1e-7f) return V(0, 0, 0);
    return axis * (ang / (l * dt));
}

struct Body {
    size_t mesh = 0;                        // renderer mesh
    std::string name;                       // (for the log)
    float local[16];                        // object world = [rot | centre] * local
    V half;                                 // the box's half size
    float mass = 1, bounce = 0.3f;
    V invInertia;                           // body frame, diagonal
    // state
    V c, v, w;                              // centre, velocity, spin
    R3 rot;
    V c0;                                   // where it started (and its turn): back there when it falls out of the world
    R3 rot0;
    bool asleep = true;
    bool shownAsleep = true;                // its mesh already shows where it lies asleep (not placed again: a
                                            // still object keeps the renderer's batch it's drawn in)
    float still = 0;                        // seconds it has hardly moved
    int heldBy = -1;                        // the hand holding it (0 right, 1 left), -1 none
    V holdPos;                              // ...where it is in the hand's frame
    R3 holdRot;
    std::array<V, 8> was;                   // its corners last step
};

class Physics {
public:
    static constexpr float kGravity = 9.81f;

    // A home loaded: its grab-able objects (from its edits) and the surfaces they touch. `grabs`: renderer mesh index
    // and the edit that made it grab-able.
    template <class Renderer>   // (HslRenderer: meshCount, meshSceneIndex, meshWorld, setMeshWorld)
    void setup(Renderer& r, const HslScene& scene, const std::vector<std::pair<size_t, ObjectEdit>>& grabs, const HomeWorld& world) {
        bodies_.clear();
        held_[0] = held_[1] = -1;
        gripWas_[0] = gripWas_[1] = false;
        if (grabs.empty()) { surfaces_ = grav::Surfaces(); return; }
        HomeWorld w = world;   // without the grabbed things' own collision (it would stay behind where they started)
        w.colliders.erase(std::remove_if(w.colliders.begin(), w.colliders.end(), [&](const WorldCollider& c) {
            return !c.mesh.empty() && std::any_of(grabs.begin(), grabs.end(), [&](const auto& g) { return g.second.name == c.mesh; });
        }), w.colliders.end());
        surfaces_.build(w);
        for (const auto& [mi, e] : grabs) {
            if (mi >= r.meshCount()) continue;
            const MeshData& md = scene.meshes[r.meshSceneIndex(mi)];
            const float* m = r.meshWorld(mi);
            if (md.positions.size() < 9) continue;
            // its bounds in its own frame (the mesh's), then the world box: centre and the frame's axes
            V lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
            for (size_t i = 0; i + 2 < md.positions.size(); i += 3) {
                lo = {std::min(lo.x, md.positions[i]), std::min(lo.y, md.positions[i + 1]), std::min(lo.z, md.positions[i + 2])};
                hi = {std::max(hi.x, md.positions[i]), std::max(hi.y, md.positions[i + 1]), std::max(hi.z, md.positions[i + 2])};
            }
            Body b;
            b.mesh = mi;
            b.name = e.name;
            R3 axes;
            V scale;
            for (int k = 0; k < 3; ++k) {
                const V col(m[k * 4], m[k * 4 + 1], m[k * 4 + 2]);
                (&scale.x)[k] = std::max(1e-6f, grav::len(col));
                axes.c[k] = col * (1.0f / (&scale.x)[k]);
            }
            axes = orthonormal(axes);
            const V lc = (lo + hi) * 0.5f;
            b.c = grav::xform(m, lc);
            b.half = {std::max(0.01f, (hi.x - lo.x) * 0.5f * scale.x), std::max(0.01f, (hi.y - lo.y) * 0.5f * scale.y),
                      std::max(0.01f, (hi.z - lo.z) * 0.5f * scale.z)};
            b.rot = axes;
            // local = inverse([axes | c]) * m
            float inv[16] = {axes.c[0].x, axes.c[1].x, axes.c[2].x, 0, axes.c[0].y, axes.c[1].y, axes.c[2].y, 0,
                             axes.c[0].z, axes.c[1].z, axes.c[2].z, 0, 0, 0, 0, 1};
            const V t = axes.t(b.c);
            inv[12] = -t.x; inv[13] = -t.y; inv[14] = -t.z;
            mul4(inv, m, b.local);
            b.mass = std::clamp(e.mass, 0.05f, 50.0f);
            b.bounce = std::clamp(e.bounce, 0.0f, 0.95f);
            const V s = b.half * 2.0f;   // a solid box's inertia
            b.invInertia = {12.0f / (b.mass * (s.y * s.y + s.z * s.z)), 12.0f / (b.mass * (s.x * s.x + s.z * s.z)), 12.0f / (b.mass * (s.x * s.x + s.y * s.y))};
            b.c0 = b.c;
            b.rot0 = b.rot;
            b.was = corners(b);
            bodies_.push_back(b);
        }
    }
    bool any() const { return !bodies_.empty(); }
    bool holding(int hand) const { return hand >= 0 && hand < 2 && held_[hand] >= 0; }

    // One frame. worldFromTracking: the rig; floorY: the floor you stand on (nothing falls below it); allowGrab: the
    // hands are the home's (no menu, no window being dragged); grip: each hand's grip held now (0 right, 1 left).
    // Buzzes: a hand that picked something up.
    template <class Renderer>
    // poses: the frame's own (predicted for when it's shown), so what a hand holds is drawn where the hand is.
    void update(Renderer& r, float dt, const vr::TrackedDevicePose_t* poses, const float* worldFromTracking, float floorY, bool allowGrab,
                const bool grip[2], bool buzz[2]) {
        buzz[0] = buzz[1] = false;
        if (bodies_.empty() || dt <= 0) return;
        dt = std::min(dt, 0.05f);
        floorY_ = floorY;
        // the hands, in the home
        bool handOk[2] = {false, false};
        V handPos[2];
        R3 handRot[2];
        {
            for (int h = 0; h < 2; ++h) {
                const auto dev = vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(h == 0 ? vr::TrackedControllerRole_RightHand : vr::TrackedControllerRole_LeftHand);
                if (dev >= vr::k_unMaxTrackedDeviceCount || !poses[dev].bPoseIsValid) continue;
                const auto& t = poses[dev].mDeviceToAbsoluteTracking.m;
                const float* w = worldFromTracking;
                auto toWorldDir = [&](float x, float y, float z) { return V(w[0] * x + w[4] * y + w[8] * z, w[1] * x + w[5] * y + w[9] * z, w[2] * x + w[6] * y + w[10] * z); };
                handPos[h] = grav::xform(w, V(t[0][3], t[1][3], t[2][3]));
                handRot[h].c[0] = toWorldDir(t[0][0], t[1][0], t[2][0]);
                handRot[h].c[1] = toWorldDir(t[0][1], t[1][1], t[2][1]);
                handRot[h].c[2] = toWorldDir(t[0][2], t[1][2], t[2][2]);
                handRot[h] = orthonormal(handRot[h]);
                handOk[h] = true;
            }
        }
        for (int h = 0; h < 2; ++h) {
            const bool down = grip[h] && !gripWas_[h], up = !grip[h] && gripWas_[h];
            gripWas_[h] = grip[h];
            if (held_[h] >= 0 && (up || !handOk[h])) release(h);
            if (down && allowGrab && handOk[h] && held_[h] < 0) {
                const int i = nearest(handPos[h]);
                if (i >= 0) {
                    const int other = 1 - h;
                    if (held_[other] == i) held_[other] = -1;   // (from one hand to the other)
                    Body& b = bodies_[i];
                    b.heldBy = h;
                    b.holdPos = handRot[h].t(b.c - handPos[h]);
                    for (int k = 0; k < 3; ++k) b.holdRot.c[k] = handRot[h].t(b.rot.c[k]);
                    b.asleep = false;
                    held_[h] = i;
                    buzz[h] = true;
                }
            }
        }
        // held: where the hand has it (its velocity and spin kept, for the throw)
        for (int h = 0; h < 2; ++h) {
            if (held_[h] < 0 || !handOk[h]) continue;
            Body& b = bodies_[held_[h]];
            const V c = handPos[h] + handRot[h] * b.holdPos;
            R3 rot;
            for (int k = 0; k < 3; ++k) rot.c[k] = handRot[h] * b.holdRot.c[k];
            rot = orthonormal(rot);
            const V v = (c - b.c) * (1.0f / dt), w = spinBetween(b.rot, rot, dt);
            b.v = b.v * 0.5f + v * 0.5f;                 // (smoothed: one late frame doesn't fling it)
            b.w = b.w * 0.5f + w * 0.5f;
            b.c = c;
            b.rot = rot;
            b.was = corners(b);
        }
        simulate(dt);
        for (Body& b : bodies_) {
            if (b.asleep && b.heldBy < 0 && b.shownAsleep) continue;
            place(r, b);
            b.shownAsleep = b.asleep && b.heldBy < 0;
        }
    }

    // The free bodies' frame (held ones are the hands'): four steps.
    void simulate(float dt) {
        constexpr int kSteps = 4;
        const float h = dt / kSteps;
        for (Body& b : bodies_) {
            if (b.heldBy >= 0 || b.asleep) continue;
            {   // the surfaces it could reach this frame, once: every corner's ray in every step looks among just these
                const float reach = grav::len(b.half) + 0.05f + (grav::len(b.v) + kGravity * dt) * dt;
                const V r(reach, reach, reach);
                nearOk_ = surfaces_.gather(b.c - r, b.c + r, near_);
            }
            for (int s = 0; s < kSteps; ++s) step(b, h);
            const float motion = grav::len(b.v) + grav::len(b.w) * 0.2f;
            b.still = motion < 0.06f ? b.still + dt : 0;
            if (b.still > 0.5f) { b.asleep = true; b.v = b.w = V(0, 0, 0); }
            if (b.c.y < floorY_ - 30 || !std::isfinite(b.c.x + b.c.y + b.c.z)) {   // out of the world: back where it was
                b.c = b.c0; b.rot = b.rot0; b.v = b.w = V(0, 0, 0); b.asleep = true; b.was = corners(b);
            }
        }
    }

    // Tests (tests_loco/grab_test.cpp): a box with no mesh, the world, the floor; and what became of it.
    void testAdd(const V& c, const V& half, float mass, float bounce, const R3& rot = R3(), const V& v = V(0, 0, 0), const V& w = V(0, 0, 0)) {
        Body b;
        b.c = b.c0 = c; b.half = half; b.mass = mass; b.bounce = bounce; b.rot = b.rot0 = rot; b.v = v; b.w = w;
        const V s = half * 2.0f;
        b.invInertia = {12.0f / (mass * (s.y * s.y + s.z * s.z)), 12.0f / (mass * (s.x * s.x + s.z * s.z)), 12.0f / (mass * (s.x * s.x + s.y * s.y))};
        b.asleep = false;
        b.mesh = static_cast<size_t>(-1);
        b.was = corners(b);
        bodies_.push_back(b);
    }
    void testWorld(const HomeWorld& w, float floorY) { surfaces_.build(w); floorY_ = floorY; }
    const Body& testBody(size_t i) const { return bodies_[i]; }

private:
    std::vector<Body> bodies_;
    grav::Surfaces surfaces_;
    std::vector<uint32_t> near_;              // (simulate: the surfaces near the body being stepped)
    bool nearOk_ = false;
    int held_[2] = {-1, -1};
    bool gripWas_[2] = {false, false};
    float floorY_ = 0;

    static void mul4(const float* a, const float* b, float* o) {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
    }
    static std::array<V, 8> corners(const Body& b) {
        std::array<V, 8> p;
        for (int k = 0; k < 8; ++k) {
            const V l((k & 1 ? 1 : -1) * b.half.x, (k & 2 ? 1 : -1) * b.half.y, (k & 4 ? 1 : -1) * b.half.z);
            p[k] = b.c + b.rot * l;
        }
        return p;
    }
    // The body a hand at p picks up: the one it's inside (its box grown 6 cm), else the nearest centre within 15 cm.
    int nearest(const V& p) const {
        int best = -1;
        float bestD = 1e30f;
        for (size_t i = 0; i < bodies_.size(); ++i) {
            const Body& b = bodies_[i];
            const V l = b.rot.t(p - b.c);
            const V out(std::max(0.0f, std::fabs(l.x) - b.half.x), std::max(0.0f, std::fabs(l.y) - b.half.y), std::max(0.0f, std::fabs(l.z) - b.half.z));
            const float d = grav::len(out);
            if (d < 0.06f && d < bestD) { bestD = d; best = static_cast<int>(i); }
            else if (best < 0 && grav::len(p - b.c) < 0.15f) best = static_cast<int>(i);
        }
        return best;
    }
    void release(int h) {
        const int i = held_[h];
        held_[h] = -1;
        if (i < 0 || static_cast<size_t>(i) >= bodies_.size()) return;
        Body& b = bodies_[i];
        b.heldBy = -1;
        // thrown with the hand's speed; heavy things less far
        const float strength = std::clamp(2.0f / (b.mass + 1.0f), 0.35f, 1.0f);
        b.v = b.v * strength;
        b.w = b.w * strength;
        b.asleep = false;
        b.still = 0;
        b.was = corners(b);
    }
    V invI(const Body& b, const V& x) const {   // the world inverse inertia applied to x
        const V l = b.rot.t(x);
        return b.rot * V(l.x * b.invInertia.x, l.y * b.invInertia.y, l.z * b.invInertia.z);
    }
    // A ray among the surfaces gathered for this frame (all of them when the frame's reach was too big to gather).
    bool cast(const V& o, const V& d, float maxT, float& t, V& n, bool& standable) const {
        return nearOk_ ? surfaces_.rayAmong(near_, o, d, maxT, V(0, 1, 0), true, t, n, &standable)
                       : surfaces_.ray(o, d, maxT, V(0, 1, 0), true, t, n, &standable);
    }
    static constexpr float kTouch = 0.005f;   // this close counts as touching
    struct Contact { V p, n; float depth; float jn = 0, jt = 0; float target = 0; };
    // What it touches now: each corner looked at from the centre (the centre is outside everything; a surface
    // between it and a corner is one the corner is in), and the floor you stand on.
    void contacts(const Body& b, std::vector<Contact>& out) const {
        out.clear();
        const std::array<V, 8> cs = corners(b);
        for (const V& p : cs) {
            const V d = p - b.c;
            const float L = grav::len(d);
            if (L < 1e-6f) continue;
            const V u = d * (1.0f / L);
            float t;
            V n;
            bool standable = false;
            // (a little past the corner: touching counts, so resting stays resting; depth below 0 is a gap)
            if (cast(b.c, u, L + 0.03f, t, n, standable)) {
                if (grav::dot(n, u) > 0) n = -n;               // (facing the centre: out of the surface)
                const float depth = (L - t) * -grav::dot(n, u);
                if (depth > -kTouch) { out.push_back({p, n, depth}); continue; }
            }
            if (p.y < floorY_ + kTouch) out.push_back({p, V(0, 1, 0), floorY_ - p.y});
        }
    }
    void step(Body& b, float h) {
        const V prevC = b.c;
        b.v.y -= kGravity * h;
        b.v = b.v * (1.0f - 0.05f * h);                  // air
        b.w = b.w * (1.0f - 0.4f * h);
        b.c = b.c + b.v * h;
        b.rot = rotateBy(b.rot, b.w, h);
        {   // fast: the centre's own path, so it never passes through a thin wall between two steps
            const V d = b.c - prevC;
            const float L = grav::len(d);
            float t;
            V n;
            bool standable = false;
            if (L > 1e-5f && cast(prevC, d * (1.0f / L), L, t, n, standable)) {
                if (grav::dot(n, d) > 0) n = -n;
                b.c = prevC + d * (std::max(0.0f, t - 0.01f) / L);
                const float vn = grav::dot(b.v, n);
                if (vn < 0) b.v = b.v - n * ((1 + b.bounce) * vn);
            }
        }
        std::vector<Contact>& cs = scratch_;
        // out of what it's in: the deepest corner first, a few times (a box in a corner meets two surfaces)
        for (int pass = 0; pass < 3; ++pass) {
            contacts(b, cs);
            const Contact* deepest = nullptr;
            for (const Contact& c : cs) if (!deepest || c.depth > deepest->depth) deepest = &c;
            if (!deepest || deepest->depth < 0.002f) break;
            b.c = b.c + deepest->n * (deepest->depth - 0.001f);   // (a hair left in: it stays touching)
        }
        contacts(b, cs);
        // the velocities: every contact together, a few rounds (sequential impulses: what each one takes is the
        // total so far, kept pushing, never pulling)
        for (Contact& c : cs) {
            const V rr = c.p - b.c;
            const float vn = grav::dot(b.v + grav::cross(b.w, rr), c.n);
            // (the bounce fades out for slow hits: even a very bouncy thing comes to rest in a few seconds)
            const float e = b.bounce * std::clamp((-vn - 0.6f) / 2.0f, 0.0f, 1.0f);
            c.target = -e * vn;
        }
        auto push = [&](const V& at, const V& imp) {
            b.v = b.v + imp * (1.0f / b.mass);
            b.w = b.w + invI(b, grav::cross(at, imp));
        };
        // first the pushes alone (all corners together), then the friction from what they came to: friction mixed
        // in corner by corner gives a flat landing a spin
        for (int it = 0; it < 16 && !cs.empty(); ++it) {
            for (size_t ci = 0; ci < cs.size(); ++ci) {    // (back and forth: no corner goes first every time)
                Contact& c = cs[it & 1 ? cs.size() - 1 - ci : ci];
                const V rr = c.p - b.c;
                const float vn = grav::dot(b.v + grav::cross(b.w, rr), c.n);
                const float kn = 1.0f / b.mass + grav::dot(c.n, grav::cross(invI(b, grav::cross(rr, c.n)), rr));
                const float was = c.jn;
                c.jn = std::max(0.0f, was + (c.target - vn) / kn);   // (the total so far: pushing, never pulling)
                push(rr, c.n * (c.jn - was));
            }
        }
        for (int it = 0; it < 8 && !cs.empty(); ++it) {
            for (size_t ci = 0; ci < cs.size(); ++ci) {
                Contact& c = cs[it & 1 ? cs.size() - 1 - ci : ci];
                if (c.jn <= 0) continue;
                const V rr = c.p - b.c;
                const V vel = b.v + grav::cross(b.w, rr);
                const V vt = vel - c.n * grav::dot(vel, c.n);
                const float vtl = grav::len(vt);
                if (vtl < 1e-6f) continue;
                const V td = vt * (1.0f / vtl);
                const float kt = 1.0f / b.mass + grav::dot(td, grav::cross(invI(b, grav::cross(rr, td)), rr));
                const float want = std::min(vtl / kt, 0.6f * c.jn - c.jt);   // (at most 0.6 of the push, in all)
                if (want <= 0) continue;
                c.jt += want;
                push(rr, td * -want);
            }
        }
        if (!cs.empty()) b.w = b.w * (1.0f - 2.0f * h);  // (rolling resistance: a box resting stops rocking)
        b.was = corners(b);
    }
    std::vector<Contact> scratch_;
    template <class Renderer>
    void place(Renderer& r, const Body& b) {
        const float frame[16] = {b.rot.c[0].x, b.rot.c[0].y, b.rot.c[0].z, 0, b.rot.c[1].x, b.rot.c[1].y, b.rot.c[1].z, 0,
                                 b.rot.c[2].x, b.rot.c[2].y, b.rot.c[2].z, 0, b.c.x, b.c.y, b.c.z, 1};
        float m[16];
        mul4(frame, b.local, m);
        if (b.mesh < r.meshCount()) r.setMeshWorld(b.mesh, m);
    }
};

}  // namespace grab
