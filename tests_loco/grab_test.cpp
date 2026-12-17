// Grab-able objects' physics (src/grab_physics.h): boxes dropped, thrown, tipped, against a floor and a wall.
#include "grab_physics.h"

#include <cstdio>

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d: %s  ", __FILE__, __LINE__, #c); std::printf(__VA_ARGS__); std::printf("\n"); ++fails; } } while (0)

static void run(grab::Physics& p, float seconds) { for (float t = 0; t < seconds; t += 1.0f / 90) p.simulate(1.0f / 90); }

int main() {
    using grab::V;
    // 1. A box dropped from 1.5 m onto the floor you stand on (y = 0): rests on it, asleep, not sunk in.
    {
        grab::Physics p;
        p.testWorld(HomeWorld(), 0);
        p.testAdd(V(0, 1.5f, 0), V(0.1f, 0.05f, 0.15f), 1, 0.3f);
        run(p, 4);
        const auto& b = p.testBody(0);
        CHECK(std::fabs(b.c.y - 0.05f) < 0.02f, "rests at %.3f (want 0.05)", b.c.y);
        CHECK(b.asleep, "asleep");
        CHECK(std::fabs(b.c.x) < 0.05f && std::fabs(b.c.z) < 0.05f, "stayed put: %.3f %.3f", b.c.x, b.c.z);
    }
    // 2. Dropped tilted 30 degrees about z: lands and settles flat on a face (some face down).
    {
        grab::Physics p;
        p.testWorld(HomeWorld(), 0);
        grab::R3 r;
        r = grab::rotateBy(r, V(0, 0, 1), 0.52f);
        p.testAdd(V(0, 1, 0), V(0.15f, 0.05f, 0.1f), 1, 0.2f, r);
        run(p, 6);
        const auto& b = p.testBody(0);
        const float lowest = std::min({b.c.y - std::fabs(b.rot.c[0].y) * 0.15f - std::fabs(b.rot.c[1].y) * 0.05f - std::fabs(b.rot.c[2].y) * 0.1f});
        CHECK(std::fabs(lowest) < 0.02f, "its lowest corner at %.3f", lowest);
        const float flat = std::max({std::fabs(b.rot.c[0].y), std::fabs(b.rot.c[1].y), std::fabs(b.rot.c[2].y)});
        CHECK(flat > 0.98f, "lies flat (an axis up: %.3f)", flat);
        CHECK(b.asleep, "asleep");
    }
    // 3. Onto a table (a 1 m high box collider): stays on top of it.
    {
        HomeWorld w;
        WorldCollider t;
        t.kind = WorldCollider::Box; t.role = WorldCollider::Solid;
        t.half[0] = 0.5f; t.half[1] = 0.5f; t.half[2] = 0.5f;
        float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0.5f, 0, 1};
        std::copy(m, m + 16, t.world);
        w.colliders.push_back(t);
        grab::Physics p;
        p.testWorld(w, 0);
        p.testAdd(V(0, 2, 0), V(0.05f, 0.05f, 0.05f), 0.5f, 0.4f);
        run(p, 4);
        const auto& b = p.testBody(0);
        CHECK(std::fabs(b.c.y - 1.05f) < 0.03f, "on the table at %.3f (want 1.05)", b.c.y);
    }
    // 4. Thrown at a wall (x = 1) at 6 m/s: stopped by it, lands on the floor this side.
    {
        HomeWorld w;
        WorldCollider t;
        t.kind = WorldCollider::Box; t.role = WorldCollider::Wall;
        t.half[0] = 0.1f; t.half[1] = 2; t.half[2] = 3;
        float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1.1f, 2, 0, 1};
        std::copy(m, m + 16, t.world);
        w.colliders.push_back(t);
        grab::Physics p;
        p.testWorld(w, 0);
        p.testAdd(V(0, 1.2f, 0), V(0.05f, 0.05f, 0.05f), 0.3f, 0.5f, grab::R3(), V(6, 1, 0));
        run(p, 4);
        const auto& b = p.testBody(0);
        CHECK(b.c.x < 1.0f - 0.04f, "this side of the wall: x %.3f", b.c.x);
        CHECK(std::fabs(b.c.y - 0.05f) < 0.03f, "on the floor: y %.3f", b.c.y);
    }
    // 5. Heavier and lighter: same fall time (no mass in gravity); bounce 0.9 vs 0 both end resting.
    {
        grab::Physics p;
        p.testWorld(HomeWorld(), 0);
        p.testAdd(V(0, 2, 0), V(0.05f, 0.05f, 0.05f), 10, 0.9f);
        p.testAdd(V(1, 2, 0), V(0.05f, 0.05f, 0.05f), 0.1f, 0.0f);
        run(p, 8);
        CHECK(p.testBody(0).asleep && p.testBody(1).asleep, "both settle");
        CHECK(std::fabs(p.testBody(0).c.y - 0.05f) < 0.02f && std::fabs(p.testBody(1).c.y - 0.05f) < 0.02f, "both on the floor: %.3f %.3f", p.testBody(0).c.y, p.testBody(1).c.y);
    }
    std::printf(fails ? "grab: %d failed\n" : "grab: ok\n", fails);
    return fails ? 1 : 0;
}
