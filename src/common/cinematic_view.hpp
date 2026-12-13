#pragma once
// In-engine cutscene cameras (a level script's CCameraEntity made current) shown in
// stereo from the camera's place, head tracked ([Cutscenes] StereoCameras), the way
// the Serious Engine's own VR games show them: you stand where the director put the
// camera and look around; the shot's cuts and moves follow the script.
//
// Comfort: the camera's own movement is motion you do not make, so by default only
// its heading reaches the view (the horizon stays level; scripted pitch and roll are
// dropped, FollowCameraPitch=1 keeps the pitch), and each hard cut fades in from black.
#include "math.hpp"
#include "ui.hpp"
namespace ss2vr::cinematic {
// The rotation the view is anchored to: the camera's heading (plus its pitch when
// followPitch), never its roll. Looking straight up or down has no heading: the last
// one is kept (lastHeading in, the heading used out).
inline Quat levelRotation(Quat camera, bool followPitch, float &lastHeading) {
    const Quat q = normalize(camera);
    const float heading = horizontalHeading(q, lastHeading);
    lastHeading = heading;
    if (!followPitch) return yaw(heading);
    const Vec3 forward = rotate(q, {0, 0, -1});
    const float pitch = std::asin(std::clamp(forward.y, -1.f, 1.f));
    // Pitch about the camera's own (levelled) right axis: yaw first, then pitch.
    return multiply(yaw(heading), Quat{std::sin(pitch / 2), 0, 0, std::cos(pitch / 2)});
}
// One eye's world pose in a cutscene shot. anchor: the camera's place with its
// levelled rotation; origin: the head pose (tracking space, heading only) when the shot
// began, so the shot starts with the head exactly at the camera, looking along it,
// and head motion since then (bounded like play) moves and turns the view.
inline Pose eyePose(Pose anchor, Pose origin, Pose head, Pose eye) {
    return worldEyeTracking(anchor, origin, 0, head, eye);
}
// The shot's tracking origin: the head's place and heading (no pitch or roll) now.
inline Pose shotOrigin(Pose head) {
    return {yaw(horizontalHeading(normalize(head.q))), head.p};
}
// Angle between two rotations (radians, 0..pi).
inline float rotationAngle(Quat a, Quat b) {
    const Quat d = multiply(inverse(normalize(a)), normalize(b));
    return 2 * std::acos(std::clamp(std::abs(d.w), 0.f, 1.f));
}
// A hard cut between two samples of the current camera dt seconds apart: a jump no
// scripted move makes (camera moves run at a few metres per second; a cut moves it
// tens of metres or turns it by a large angle at once). A different camera entity is
// always a cut (checked by the caller).
struct CutLimits {
    float distance = 2.f, speed = 25.f;            // Metres, and metres per second on top.
    float angle = 50 * Pi / 180, turnRate = 3.f;   // Radians, and radians per second on top.
};
inline bool cut(const Pose &before, const Pose &after, float dt, const CutLimits &limits = {}) {
    if (!finite(before) || !finite(after)) return true;
    const float t = std::clamp(std::isfinite(dt) ? dt : 1.f, 0.f, .25f);
    const Vec3 moved = after.p - before.p;
    const float reach = limits.distance + limits.speed * t;
    return dot(moved, moved) > reach * reach || rotationAngle(before.q, after.q) > limits.angle + limits.turnRate * t;
}
// The view's brightness since the last cut: a moment of black (hold), then a fade in.
constexpr float CutHoldSeconds = .06f, CutFadeSeconds = .25f;
inline float cutVisibility(float sinceCut, float hold = CutHoldSeconds, float fade = CutFadeSeconds) {
    if (!std::isfinite(sinceCut) || sinceCut < hold) return 0;
    if (fade <= 0) return 1;
    return std::clamp((sinceCut - hold) / fade, 0.f, 1.f);
}
// The camera's own scripted fade (CCameraEntity +0x88, as its RenderView draws it):
// below 1 a black fill of opacity 1 - f, above 1 a white fill of opacity f - 1. The
// eye images can only be dimmed, so a white fade shows the picture undimmed.
inline float scriptedVisibility(float fade) {
    if (!std::isfinite(fade)) return 1;
    return fade < 1 ? std::clamp(fade, 0.f, 1.f) : 1.f;
}
} // namespace ss2vr::cinematic
