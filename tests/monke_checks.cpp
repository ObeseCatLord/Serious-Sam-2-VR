#include "common/monke.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>
using namespace ss2vr;
using namespace ss2vr::monke;

// Solid half-spaces: points with dot(n, x) < d are inside.
struct Plane { Vec3 n; float d; };
struct World {
    std::vector<Plane> planes;
    unsigned casts = 0;
    bool operator()(Vec3 start, float radius, Vec3 direction, float maxDistance, Hit &hit) {
        ++casts;
        assert(std::abs(length(direction) - 1) < 1e-4f);
        bool found = false;
        float best = maxDistance;
        for (const auto &p : planes) {
            const float s0 = dot(p.n, start) - p.d;
            if (s0 < radius) {
                if (!found || 0 < best) { best = 0; hit.normal = p.n; }
                found = true;
                continue;
            }
            const float rate = dot(p.n, direction);
            if (rate >= 0) continue;
            const float t = (s0 - radius) / -rate;
            if (t <= best) { best = t; hit.normal = p.n; found = true; }
        }
        if (found) hit.distance = best;
        return found;
    }
};
static bool near(Vec3 a, Vec3 b, float e = 1e-3f) { return length(a - b) < e; }

// A rig: body position plus head/hands relative to it (tracked), moved by the solver's output.
struct Rig {
    Vec3 body{0, 0, 0};
    Vec3 head{0, 1.6f, 0}, hand[2]{{-.2f, 1.f, -.3f}, {.2f, 1.f, -.3f}};
    Frame input(float dt = 1 / 60.f) const {
        Frame in;
        in.body = body;
        in.head = body + head;
        for (unsigned h = 0; h < 2; ++h) { in.hand[h] = body + hand[h]; in.handValid[h] = true; }
        in.dt = dt;
        return in;
    }
};

int main() {
    World floor{{{{0, 1, 0}, 0}}};
    // 1. Hands in the air touch nothing and never move the body.
    {
        Solver s;
        Rig r;
        for (int i = 0; i < 30; ++i) {
            const auto out = s.step(r.input(), floor);
            assert(!out.anyTouching && out.move.x == 0 && out.move.y == 0 && out.move.z == 0 && !out.fling);
        }
    }
    // 2. Plant both hands on the floor, then sweep them back: the body goes forward
    // by as much (hands stay where they touched), and the release flings it.
    {
        Solver s;
        Rig r;
        r.head = {0, .6f, 0}; // Crouched.
        r.hand[0] = {-.2f, .3f, -.3f};
        r.hand[1] = {.2f, .3f, -.3f};
        s.step(r.input(), floor);
        for (int i = 0; i < 20 && !s.touching(0); ++i) {
            r.hand[0].y -= .02f; r.hand[1].y -= .02f;
            s.step(r.input(), floor);
        }
        assert(s.touching(0) && s.touching(1));
        const Vec3 planted0 = s.lastHand(0);
        assert(planted0.y > .045f && planted0.y < .075f); // On the floor (the hand is a 5 cm sphere).
        const Vec3 start = r.body;
        for (int i = 0; i < 30; ++i) {
            r.hand[0].z += .01f; r.hand[1].z += .01f; // Hands sweep back 30 cm in 0.5 s.
            const auto out = s.step(r.input(), floor);
            assert(out.anyTouching);
            r.body = r.body + out.move;
            // The planted hand stays put in the world.
            assert(near(s.lastHand(0), planted0, .02f));
        }
        assert(std::abs((r.body.z - start.z) + .3f) < .02f); // Moved forward (-z) 30 cm.
        assert(std::abs(r.body.y - start.y) < .03f); // Lifted onto the hands where they first touched.
        // Lift the hands while moving: released, flung forward at 1.25x the speed (0.6 m/s).
        r.hand[0].y += .2f; r.hand[1].y += .2f; r.hand[0].z += .01f; r.hand[1].z += .01f;
        const auto out = s.step(r.input(), floor);
        assert(out.released && out.fling && !out.anyTouching);
        assert(std::abs(out.flingVelocity.z + .6f * 1.25f) < .05f);
        assert(std::abs(out.flingVelocity.x) < .01f);
    }
    // 3. Pushing down on the floor lifts the body; a fast push is capped at maxJumpSpeed.
    {
        Solver s;
        Rig r;
        r.head = {0, .9f, 0}; // Crouched: the arms reach 1.75 m from the head.
        r.hand[0] = {-.2f, .051f, -.3f};
        r.hand[1] = {.2f, .051f, -.3f};
        s.step(r.input(), floor);
        auto out = s.step(r.input(), floor);
        assert(out.touching[0] && out.touching[1]);
        float lifted = 0;
        for (int i = 0; i < 6; ++i) {
            r.hand[0].y -= .15f; r.hand[1].y -= .15f; // 9 m/s down.
            out = s.step(r.input(), floor);
            r.body = r.body + out.move;
            lifted += out.move.y;
        }
        assert(lifted > .8f);
        r.hand[0].y += .2f; r.hand[1].y += .2f; // Let go (clear of the floor).
        out = s.step(r.input(), floor);
        assert(out.fling);
        assert(std::abs(length(out.flingVelocity) - 7) < .01f && out.flingVelocity.y > 6.9f);
    }
    // 4. A tracking jump is a teleport: no move for a few steps.
    {
        Solver s;
        Rig r;
        r.hand[0] = {-.2f, .051f, -.3f};
        r.hand[1] = {.2f, .051f, -.3f};
        s.step(r.input(), floor);
        s.step(r.input(), floor);
        r.hand[0].z += 1; r.hand[1].z += 1;
        const auto out = s.step(r.input(), floor);
        assert(out.teleported && out.move.x == 0 && out.move.y == 0 && out.move.z == 0 && !out.fling);
    }
    // 5. A planted hand dragged over a metre from its contact unsticks.
    {
        Solver s;
        Rig r;
        r.hand[0] = {-.2f, .051f, -.3f};
        r.hand[1] = {.2f, 1.f, -.3f};
        s.step(r.input(), floor);
        s.step(r.input(), floor);
        assert(s.touching(0) && !s.touching(1));
        // Pull the hand up and back steadily while the body cannot follow
        // (body held by the "engine", e.g. a wall): it lets go past 1 m.
        bool unstuck = false;
        for (int i = 0; i < 80 && !unstuck; ++i) {
            r.hand[0].y += .02f;
            s.step(r.input(), floor);
            unstuck = !s.touching(0);
        }
        assert(unstuck);
    }
    // 6. Turning with a hand planted does not push the body.
    {
        Solver s;
        Rig r;
        r.hand[0] = {-.2f, .051f, -.3f};
        r.hand[1] = {.2f, .051f, -.3f};
        s.step(r.input(), floor);
        s.step(r.input(), floor);
        const float a = .5f;
        const Quat q = yaw(a);
        for (auto &h : r.hand) h = rotate(q, h);
        r.head = rotate(q, r.head);
        s.turn(r.body, a);
        const auto out = s.step(r.input(), floor);
        assert(out.anyTouching && length(out.move) < .01f);
    }
    // 7. A wall stops the head: pushing off the floor toward a wall at x=0.3 stops there.
    {
        World room{{{{0, 1, 0}, 0}, {{-1, 0, 0}, -.3f}}};
        Solver s;
        Rig r;
        r.head = {0, .6f, 0};
        r.hand[0] = {-.2f, .051f, 0};
        r.hand[1] = {-.1f, .051f, 0};
        s.step(r.input(), room);
        s.step(r.input(), room);
        for (int i = 0; i < 40; ++i) {
            r.hand[0].x -= .01f; r.hand[1].x -= .01f; // Push the body toward +x.
            const auto out = s.step(r.input(), room);
            r.body = r.body + out.move;
        }
        // Head centre never past the wall minus its radius (plus slide slack).
        assert(r.body.x + r.head.x <= .3f - .1f + .01f);
        assert(r.body.x > .1f);
    }
    // 8. An untracked hand neither touches nor moves; invalid input resets.
    {
        Solver s;
        Rig r;
        r.hand[0] = {-.2f, .051f, -.3f};
        auto in = r.input();
        in.handValid[0] = in.handValid[1] = false;
        s.step(in, floor);
        const auto out = s.step(in, floor);
        assert(!out.anyTouching);
        in.dt = 0;
        s.step(in, floor);
        assert(!s.seeded());
    }
    // 9. Physics a tick late: the body under- and overshoots each step (and bobs
    // a centimetre). The planted hands stay planted through the whole sweep,
    // and the body still travels about as far as the hands swept.
    {
        Solver s;
        Rig r;
        r.head = {0, .6f, 0};
        r.hand[0] = {-.2f, .051f, -.3f};
        r.hand[1] = {.2f, .051f, -.3f};
        s.step(r.input(), floor);
        s.step(r.input(), floor);
        assert(s.touching(0) && s.touching(1));
        Vec3 pending{};
        for (int i = 0; i < 30; ++i) {
            r.hand[0].z += .02f; r.hand[1].z += .02f;
            const auto out = s.step(r.input(), floor);
            assert(out.anyTouching && !out.released);
            r.body = r.body + pending;
            pending = out.move * (i % 2 ? 1.3f : .7f) + Vec3{0, i % 2 ? .012f : -.008f, 0};
        }
        assert(std::abs(r.body.z + .6f) < .08f);
        // Lifting the hands clearly off the floor lets go.
        r.hand[0].y += .1f; r.hand[1].y += .1f;
        const auto out = s.step(r.input(), floor);
        assert(out.released && !out.anyTouching);
    }
    std::puts("monke checks passed");
}
