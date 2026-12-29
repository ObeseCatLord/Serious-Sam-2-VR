#include "common/grenade_throw.hpp"
#include "common/ride_hand.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
using namespace ss2vr;
static bool near(Vec3 a, Vec3 b, float e = 1e-3f) {
    return std::abs(a.x - b.x) < e && std::abs(a.y - b.y) < e && std::abs(a.z - b.z) < e;
}
int main() {
    const Vec3 forward{0, 0, -1};
    {
        // A dinosaur's aiming hand: the one firing alone, if tracked, until the other fires alone.
        RideHand r;
        const bool none[2]{}, left[2]{true, false}, right[2]{false, true}, both[2]{true, true};
        assert(r.hand == 1 && !r.update(right, both, 10) && !r.update(left, right, 20) && r.hand == 1);
        assert(r.update(left, both, 30) && r.hand == 0 && r.since == 30);
        assert(!r.update(none, both, 40) && !r.update(both, both, 50) && r.hand == 0 && r.since == 30);
        assert(r.update(right, both, 60) && r.hand == 1 && r.since == 60);
    }
    {
        // The left hand holds and throws the same way.
        GrenadeThrow q;
        q.press(0);
        q.trigger(0, true, 10);
        assert(q.trigger(1, true, 20) && q.hand == 0 && q.state == GrenadeThrow::State::Launching);
    }
    {
        // Quick throw: launches at once from the given hand, and times out like a throw.
        GrenadeThrow q;
        q.launchNow(1, 500);
        assert(q.state == GrenadeThrow::State::Launching && q.hand == 1 && q.holding());
        assert(!q.update(true, {0, 1, 0}, 500 + GrenadeThrow::LaunchTimeout + 1, forward) && !q.holding());
        q.launchNow(1, 900);
        q.thrown();
        assert(!q.holding());
    }
    {
        // The trigger throws the held grenade: a fresh pull only, and the weapon waits for its release.
        GrenadeThrow q;
        assert(!q.trigger(1, true, 100) && !q.blocksFire());
        q.press(1);
        assert(!q.trigger(1, true, 110) && q.state == GrenadeThrow::State::Held); // Down since before.
        assert(!q.trigger(0, true, 120) && !q.trigger(.5f, true, 130));
        assert(!q.trigger(1, false, 140) && !q.trigger(1, true, 150)); // Tracking lost: up again first.
        q.trigger(0, true, 160);
        assert(q.trigger(1, true, 170) && q.state == GrenadeThrow::State::Launching && q.byTrigger && q.hand == 1);
        q.thrown();
        assert(!q.holding() && !q.byTrigger && q.blocksFire());
        assert(!q.trigger(1, true, 200) && q.blocksFire());
        assert(!q.trigger(0, true, 210) && !q.blocksFire());
        q.press(1);
        assert(q.state == GrenadeThrow::State::Held && !q.triggerReady);
    }
    GrenadeThrow g;
    // Idle: motion does nothing.
    assert(!g.update(true, {0, 1, 0}, 100, forward) && !g.holding());
    g.press(0);
    assert(g.holding() && g.hand == 0);
    // Holding still or moving slowly does not throw.
    uint64_t t = 1000;
    for (int i = 0; i < 20; ++i, t += 11) assert(!g.update(true, {0, 1, -.002f * i}, t, forward));
    // A fast backward swing (wind-up) does not throw.
    for (int i = 0; i < 10; ++i, t += 11) assert(!g.update(true, {0, 1.2f, .03f * i}, t, forward));
    // A fast forward swing throws, once.
    bool threw = false;
    for (int i = 0; i < 10 && !threw; ++i, t += 11) threw = g.update(true, {0, 1.3f, .3f - .04f * i}, t, forward);
    assert(threw && g.state == GrenadeThrow::State::Launching);
    assert(!g.update(true, {0, 1.3f, -.5f}, t + 11, forward));
    g.thrown();
    assert(!g.holding());
    // The game not taking the throw ends it after the timeout.
    g.press(1);
    for (int i = 0; i < 10 && g.state == GrenadeThrow::State::Held; ++i, t += 11) g.update(true, {0, 1, -.05f * i}, t, forward);
    assert(g.state == GrenadeThrow::State::Launching);
    g.update(true, {}, t + GrenadeThrow::LaunchTimeout + 1, forward);
    assert(!g.holding());
    // Pressing again puts it away; tracking loss restarts the measurement.
    g.press(0);
    g.press(0);
    assert(!g.holding());
    g.press(0);
    assert(!g.update(true, {0, 1, 0}, t + 1000, forward));
    assert(!g.update(false, {0, 1, -1}, t + 1011, forward));
    assert(!g.update(true, {0, 1, -1}, t + 1022, forward)); // One sample after the loss: no speed yet.
    // Launch pose: toward the target, level, no roll.
    const Pose p = grenadeLaunchPose({1, 1, 1}, {1, 1, -9}, true, {1, 0, 0});
    assert(near(rotate(p.q, {0, 0, -1}), {0, 0, -1}) && near(p.p, {1, 1, 1}));
    const Pose up = grenadeLaunchPose({0, 0, 0}, {3, 4, 0}, true, {0, 0, -1});
    assert(near(rotate(up.q, {0, 0, -1}), {.6f, .8f, 0}));
    assert(std::abs(rotate(up.q, {1, 0, 0}).y) < 1e-4f); // Right stays level.
    const Pose fallback = grenadeLaunchPose({0, 0, 0}, {NAN, 0, 0}, false, {-1, 0, 0});
    assert(near(rotate(fallback.q, {0, 0, -1}), {-1, 0, 0}));
    // A swing keeps its own direction; the other hand's laser counts only the same way.
    g.clear();
    g.press(1);
    for (int i = 0; i < 12 && g.state == GrenadeThrow::State::Held; ++i, t += 11) g.update(true, {0, 1, -.05f * i}, t, forward);
    assert(near(g.swing, {0, 0, -1}));
    assert(swingTowards({0, 1, 0}, {1, 1, -20}, g.swing));
    assert(!swingTowards({0, 1, 0}, {.2f, 0, -.5f}, g.swing)); // The floor by a hanging hand.
    assert(!swingTowards({0, 1, 0}, {20, 1, -1}, g.swing));
    assert(near(swingDirection({0, -3, -3}), Vec3{0, -.1f, -1} * (1 / std::sqrt(1.01f)))); // The hand's fall is not the aim.
    assert(near(swingDirection({0, 0, 0}), {0, 0, 0}));
    std::puts("Grenade throw checks passed");
}
