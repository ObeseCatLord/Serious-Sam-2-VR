#pragma once
#include "math.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ss2vr {
// Eye gaze (XR_EXT_eye_gaze_interaction) checked before use. A gaze ray must lie
// within GazeConeDegrees of the head's forward: eyes cannot look further. Some
// runtimes (streamed headsets) report the gaze relative to the head while the
// space asked for was the world (LOCAL/STAGE): such a gaze stays fixed in the world
// as the head turns, the fovea then sits where the user is not looking and the
// periphery's low resolution fills the view. The judge notices a gaze that is only
// plausible read as head-relative, consistently, and from then on reads it so; a
// gaze plausible neither way is rejected (the caller centres the fovea / aims with
// the head).
constexpr float GazeConeDegrees = 50;
enum class GazeReading : uint8_t { Rejected, World, HeadRelative };
inline float angleBetween(Vec3 a, Vec3 b) {
    const float la = std::sqrt(dot(a, a)), lb = std::sqrt(dot(b, b));
    if (!(la > 1e-6f) || !(lb > 1e-6f) || !std::isfinite(la * lb)) return Pi;
    return std::acos(std::clamp(dot(a, b) / (la * lb), -1.f, 1.f));
}
inline bool gazePlausible(Vec3 gaze, Quat head, float coneDegrees = GazeConeDegrees) {
    return angleBetween(gaze, rotate(normalize(head), Vec3{0, 0, -1})) <= coneDegrees * Pi / 180;
}
struct GazeJudge {
    static constexpr unsigned Switch = 30; // Consistent samples before the reading changes.
    bool headRelative = false;             // The runtime's gaze is head-relative.
    unsigned evidence = 0;                 // Samples that favour the other reading.
    // gaze: the located gaze direction (unit) in the world space; head: the head's
    // orientation in it. out: the gaze in that world space when accepted.
    GazeReading judge(Vec3 gaze, Quat head, Vec3 &out) {
        if (!std::isfinite(gaze.x + gaze.y + gaze.z) || !std::isfinite(head.x + head.y + head.z + head.w))
            return GazeReading::Rejected;
        const Vec3 asWorld = gaze, asHead = rotate(normalize(head), gaze);
        const bool world = gazePlausible(asWorld, head), relative = gazePlausible(asHead, head);
        // Only a sample that tells the readings apart counts as evidence.
        if (world != relative) {
            if (relative == !headRelative) evidence = std::min(evidence + 1, Switch);
            else evidence = evidence > 0 ? evidence - 1 : 0;
            if (evidence >= Switch) { headRelative = !headRelative; evidence = 0; }
        }
        const bool ok = headRelative ? relative : world;
        if (!ok) return GazeReading::Rejected;
        out = headRelative ? asHead : asWorld;
        return headRelative ? GazeReading::HeadRelative : GazeReading::World;
    }
};
// Eye-tracked foveation needs gaze that arrives, not a runtime that offers it: a
// headset with no tracker, or a streamed one that sends no gaze, otherwise got a
// sharp patch fixed at the centre with half resolution around it. On once gaze
// has lasted a moment, off after a gap no blink makes (each change alters the
// render resolution, so neither happens on a stray sample).
struct GazeGate {
    static constexpr uint64_t OnMs = 500, OffMs = 3000, GapMs = 300;
    bool live = false;
    uint64_t since = 0, last = 0; // The current run of gaze: its start and its newest sample.
    bool update(bool valid, uint64_t now) {
        if (valid) {
            if (!since || now < last || now - last > GapMs) since = now;
            last = now;
            if (now - since >= OnMs) live = true;
        } else if (live && (now < last || now - last > OffMs)) {
            live = false;
            since = 0;
        }
        return live;
    }
};
// Gaze aim for vehicles ([Vehicles] EyeAim): the head's aim turned toward the gaze.
// Both are directions in one space; the result keeps the gaze when it is plausible
// for that head and is the head's forward otherwise. Unit length.
inline Vec3 gazeAimDirection(Quat head, Vec3 gaze, bool gazeValid) {
    const Vec3 forward = rotate(normalize(head), Vec3{0, 0, -1});
    if (!gazeValid || !gazePlausible(gaze, head)) return forward;
    const float l = std::sqrt(dot(gaze, gaze));
    return gaze * (1 / l);
}
} // namespace ss2vr
