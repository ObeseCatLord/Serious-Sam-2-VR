#pragma once
#include "math.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

// How a remote VR player's networked pose is shown on their native body.
// Poses are in that player's body frame (network.hpp PosePacket): the head is
// its offset and turn from the native eye anchor, the grips are hand poses.
//
// The native body stays where the game simulates it, so the avatar is rooted
// at its head: the head keeps its native place on the neck and only turns
// (clamped to what a neck can do), and the hands keep their place relative to
// the real head. A player who walked 40 cm in their room (co-op logs show
// head offsets of 0.3-0.5 m) otherwise had that offset applied to the head
// bone alone, stretching the neck, and their hands pulled the arms straight.
namespace ss2vr {
struct AvatarPose {
    Pose head{}, grip[2]{};
};
// Largest head turn from the body's facing a neck shows.
constexpr float AvatarHeadMaxRadians = 75.f * Pi / 180.f;
// Farthest a grip shows from the head: about an arm's reach from the eyes, so
// a weapon (placed at the grip) stays within the hand's reach.
constexpr float AvatarReachMeters = .85f;
inline Quat clampRotation(Quat q, float maxRadians) {
    q = normalize(q);
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    const float half = std::acos(std::clamp(q.w, -1.f, 1.f));
    if (!(2 * half > maxRadians)) return q;
    const float s = std::sin(half);
    if (!(s > 1e-6f)) return {};
    const float h = .5f * maxRadians, k = std::sin(h) / s;
    return normalize(Quat{q.x * k, q.y * k, q.z * k, std::cos(h)});
}
// Rotation only for the head; grips moved by the head's offset, within reach.
inline AvatarPose rootAvatarAtHead(const AvatarPose &tracked) {
    AvatarPose out = tracked;
    out.head = {clampRotation(tracked.head.q, AvatarHeadMaxRadians), {}};
    for (auto &grip : out.grip) grip.p = boundTranslation(grip.p - tracked.head.p, AvatarReachMeters);
    return out;
}
inline Vec3 lerp(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }
inline Quat nlerp(Quat a, Quat b, float t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = {-b.x, -b.y, -b.z, -b.w};
    return normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
}
// Relayed poses arrive at about 20 Hz with network jitter and are held between
// packets; shown raw the hands and head step. Each frame moves the shown pose
// toward the latest one by a time constant (`tau` seconds), restarting at the
// target after a gap, a new identity or a jump (a respawn or teleport).
struct AvatarSmoother {
    static constexpr float Tau = .05f, MaxGapSeconds = .3f, MaxJumpMeters = .6f;
    bool valid = false;
    uint32_t key[3]{};
    uint8_t mask = 0;
    double seconds = 0;
    AvatarPose shown{};
    // `mask`: bit 0 head, bits 1-2 grips (PosePacket::validMask).
    const AvatarPose &step(const AvatarPose &target, uint8_t targetMask, uint32_t avatar, uint32_t incarnation,
                           uint32_t generation, double now) {
        const float dt = float(now - seconds);
        const bool same = valid && key[0] == avatar && key[1] == incarnation && key[2] == generation &&
                          std::isfinite(dt) && dt >= 0 && dt <= MaxGapSeconds;
        const float t = same ? 1 - std::exp(-dt / Tau) : 1;
        const auto follow = [&](Pose &shownPose, const Pose &to, bool snap) {
            const Vec3 d = to.p - shownPose.p;
            if (snap || !finite(shownPose) || dot(d, d) > MaxJumpMeters * MaxJumpMeters) {
                shownPose = to;
                return;
            }
            shownPose = {nlerp(shownPose.q, to.q, t), lerp(shownPose.p, to.p, t)};
        };
        for (unsigned i = 0; i < 3; ++i) {
            const bool snap = !same || !(mask & (1u << i)) || !(targetMask & (1u << i));
            follow(i ? shown.grip[i - 1] : shown.head, i ? target.grip[i - 1] : target.head, snap);
        }
        valid = finite(shown.head) && finite(shown.grip[0]) && finite(shown.grip[1]);
        if (!valid) shown = target;
        key[0] = avatar; key[1] = incarnation; key[2] = generation;
        mask = targetMask;
        seconds = now;
        return shown;
    }
};
} // namespace ss2vr
