#include "common/cinematic_view.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
using namespace ss2vr;
using namespace ss2vr::cinematic;
static bool near(float a, float b, float e = 1e-4f) { return std::abs(a - b) <= e; }
static bool near(Vec3 a, Vec3 b, float e = 1e-4f) { return near(a.x, b.x, e) && near(a.y, b.y, e) && near(a.z, b.z, e); }
static Quat axisAngle(Vec3 axis, float angle) {
    const float s = std::sin(angle / 2);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(angle / 2)};
}
int main() {
    const float h = .7f, pitch = -.4f, roll = .3f;
    // A camera turned, looking down and rolled.
    const Quat camera = multiply(multiply(yaw(h), axisAngle({1, 0, 0}, pitch)), axisAngle({0, 0, 1}, roll));
    float last = 0;
    // Level horizon: the heading only.
    const Quat level = levelRotation(camera, false, last);
    assert(near(last, h));
    const Vec3 up = rotate(level, {0, 1, 0}), right = rotate(level, {1, 0, 0});
    assert(near(up, {0, 1, 0}));
    assert(near(right.y, 0));
    assert(near(horizontalHeading(level), h));
    // FollowCameraPitch: the camera's forward exactly, still no roll.
    const Quat pitched = levelRotation(camera, true, last);
    assert(near(rotate(pitched, {0, 0, -1}), rotate(camera, {0, 0, -1}), 1e-4f));
    assert(near(rotate(pitched, {1, 0, 0}).y, 0));
    // Straight down: no heading, the last one is kept.
    last = 1.2f;
    const Quat down = levelRotation(axisAngle({1, 0, 0}, -Pi / 2), false, last);
    assert(near(last, 1.2f));
    assert(near(horizontalHeading(down), 1.2f));

    // Eyes: the shot begins with the head exactly at the camera, looking along it,
    // whatever the head's place and heading in the room.
    const Pose anchor{level, {10, 2, -5}};
    const Pose head{multiply(yaw(-2.f), axisAngle({1, 0, 0}, .2f)), {.5f, 1.7f, .3f}};
    const Pose origin = shotOrigin(head);
    assert(near(origin.p, head.p));
    assert(near(horizontalHeading(origin.q), -2.f));
    const Pose centre = eyePose(anchor, origin, head, head);
    assert(near(centre.p, anchor.p));
    assert(near(horizontalHeading(centre.q), h)); // Looking along the camera's heading,
    assert(near(rotate(centre.q, {0, 0, -1}).y, rotate(head.q, {0, 0, -1}).y)); // with the head's own pitch.
    // An eye 32 mm right of the head stays 32 mm right of the view.
    const Pose eye{head.q, head.p + rotate(head.q, {.032f, 0, 0})};
    const Pose eyeWorld = eyePose(anchor, origin, head, eye);
    assert(near(eyeWorld.p, centre.p + rotate(centre.q, {.032f, 0, 0})));
    // Turning the head 90 degrees left turns the view 90 degrees left of the camera.
    const Pose turned{multiply(yaw(Pi / 2), head.q), head.p};
    assert(near(signedAngle(horizontalHeading(eyePose(anchor, origin, turned, turned).q) - h), Pi / 2, 1e-3f));
    // Stepping 0.4 m forward (the head's forward at the shot start) moves along the camera.
    const Vec3 forward = rotate(origin.q, {0, 0, -1});
    const Pose stepped{head.q, head.p + forward * .4f};
    assert(near(eyePose(anchor, origin, stepped, stepped).p, anchor.p + rotate(level, {0, 0, -.4f})));

    // Cuts: a scripted move is not a cut; a jump or a snap turn is.
    const Pose a{yaw(0), {0, 0, 0}};
    assert(!cut(a, {yaw(.02f), {.1f, 0, 0}}, 1 / 60.f));
    assert(!cut(a, {yaw(.2f), {2.5f, 0, 0}}, .1f));     // 10 fps: 25 m/s, 2 rad/s.
    assert(cut(a, {yaw(0), {12, 0, 0}}, 1 / 60.f));
    assert(cut(a, {yaw(Pi / 2), {0, 0, 0}}, 1 / 60.f));
    assert(cut(a, {yaw(0), {3, 0, 0}}, 0));
    assert(cut(a, {{0, 0, 0, 0}, {NAN, 0, 0}}, 1 / 60.f));
    assert(near(rotationAngle(yaw(.3f), yaw(-.2f)), .5f));
    assert(near(rotationAngle(yaw(.3f), Quat{0, -std::sin(.15f), 0, -std::cos(.15f)}), 0, 1e-3f)); // q and -q.

    // Fade: black for the hold, then in over the fade.
    assert(cutVisibility(0) == 0);
    assert(cutVisibility(CutHoldSeconds * .5f) == 0);
    assert(near(cutVisibility(CutHoldSeconds + CutFadeSeconds * .5f), .5f));
    assert(cutVisibility(1) == 1);
    assert(cutVisibility(NAN) == 0);
    assert(cutVisibility(.1f, 0, 0) == 1);
    // The camera's own fade: to black dims, to white does not.
    assert(scriptedVisibility(1) == 1);
    assert(near(scriptedVisibility(.25f), .25f));
    assert(scriptedVisibility(-1) == 0);
    assert(scriptedVisibility(1.6f) == 1);
    assert(scriptedVisibility(NAN) == 1);
    std::puts("cinematic view checks passed");
}
