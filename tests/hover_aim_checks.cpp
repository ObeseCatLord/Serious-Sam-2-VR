// What aims a hovercraft's guns, and the direction from its muzzle (common/hover_aim.hpp).
#include "common/hover_aim.hpp"
#include "common/network.hpp"
#include <cstdio>
using namespace ss2vr;
static int failures = 0;
static void check(bool ok, const char *what) {
    if (!ok) { std::printf("FAIL %s\n", what); ++failures; }
}
// The sine of the angle between two directions (1 when they point apart).
static float angleless(Vec3 a, Vec3 b) {
    const float n = std::sqrt(dot(a, a) * dot(b, b)), c = dot(a, b) / n;
    return c > 0 ? std::sqrt(std::max(0.f, 1 - c * c)) : 1.f;
}
int main() {
    const bool none[2]{}, left[2]{true, false}, right[2]{false, true}, both[2]{true, true};
    {
        HoverAim a;
        check(a.source == HoverAim::Head, "the head aims before the first sample");
        check(a.update(none, both, true, false, 1000) && a.source == 1 && a.since == 1000, "the right hand aims at first");
        check(!a.update(right, both, true, false, 1010), "its trigger changes nothing");
        check(a.update(left, both, true, false, 1020) && a.source == 0 && a.since == 1020, "the left trigger takes the aim");
        check(!a.update(both, both, true, false, 1030) && a.source == 0, "both triggers keep the aim");
        check(a.update(none, both, true, true, 1040) && a.source == HoverAim::Head, "holding the handles, the head aims");
        check(a.update(none, both, true, false, 1050) && a.source == 0, "letting go gives it back to that hand");
        const bool rightOnly[2]{false, true};
        check(a.update(none, rightOnly, true, false, 1060) && a.source == HoverAim::Head, "an untracked hand does not aim");
        check(!a.update(none, both, false, false, 1070) && a.source == HoverAim::Head, "with the setting off the head aims");
    }
    const auto near = [](Vec3 a, Vec3 b) { return dot(a - b, a - b) < 1e-4f; };
    const auto aimed = [](Vec3 from, Vec3 way, Vec3 target) { // The shot's line passes the target.
        const Vec3 d = target - from;
        return std::sqrt(dot(d, d)) * angleless(way, d) < .03f;
    };
    // Aiming in any direction, also behind the ride (its muzzle 1.5 m ahead of the driver).
    const Vec3 muzzle{.4f, .8f, -1.5f};
    for (int i = 0; i < 24; ++i) {
        const float h = i * Pi / 12;
        const Pose hand{yaw(h), {.2f, 1.2f, -.3f}};
        const Vec3 ray = rotate(hand.q, Vec3{0, 0, -1}), dotEnd = hand.p + ray * 20;
        Vec3 out;
        check(aimFromMuzzle(muzzle, hand, ray, true, dotEnd, out) && aimed(muzzle, out, dotEnd), "a shot meets the laser's end in every direction");
        check(aimFromMuzzle(muzzle, hand, ray, false, {}, out) && aimed(muzzle, out, hand.p + ray * 60), "without a laser it follows the aim");
        network::PosePacket p{};
        p.throwMask = network::RideAim;
        p.rideTarget = dotEnd;
        Vec3 served;
        aimFromMuzzle(muzzle, hand, ray, true, dotEnd, out);
        check(network::rideAimDirection(p, muzzle, {0, 0, -1}, -1.f, served) && near(served, out), "the co-op server fires it the same way");
    }
    Vec3 out;
    const Pose hand{{0, 0, 0, 1}, {0, 1.2f, 0}};
    check(aimFromMuzzle(muzzle, hand, {0, 0, -1}, true, {.4f, 1, -2}, out) && out.z < -.99f, "a dot at the muzzle is no target");
    if (!failures) std::printf("hover aim checks passed\n");
    return failures ? 1 : 0;
}
