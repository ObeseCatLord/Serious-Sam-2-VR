#pragma once
#include "math.hpp"
#include <cmath>
#include <cstdint>

// VR cockpits: rides whose own model leaves the seated rider floating (the
// player helicopter of 6_5 and the 7_1 air fighter; both CAircraftPuppetEntity
// or CAircraftCharacterEntity) get a mod cockpit around the seat, drawn in each
// eye in the seated anchor's frame (X right, Y up, Z toward the rider; origin
// at the seated eye anchor). Local visuals only: nothing reaches the game or
// the network.
namespace ss2vr {
enum class CockpitKind : uint32_t { None, Aircraft };
enum class CockpitStyle : uint32_t { Jet, Helicopter };
// Fitted shell coordinates, before conversion to metres. The native Seat
// node is on the floor and the animated chase camera is not a pilot eye.
inline float cabinScale(CockpitStyle style) { return style==CockpitStyle::Helicopter ? .5f : 1.f; }
inline Vec3 cabinEye(CockpitStyle style) {
    return style==CockpitStyle::Helicopter ? Vec3{0,-.48f,-4.24f} : Vec3{0,1.20f,.097f};
}
inline Pose cabinFrame(CockpitStyle style, Vec3 boardingHead) {
    return {{0,0,0,1}, boardingHead-cabinEye(style)*cabinScale(style)};
}
// The native animated attachment already includes instance stretch but
// its translation is relative to the vehicle, even for "absolute" queries.
inline Vec3 cabinWorldMount(const Pose &vehicle, Vec3 attachment) {
    return vehicle.p + rotate(normalize(vehicle.q), attachment);
}
// A fixed forward shot is parallel from either rail. A game-selected
// target instead converges from the active launch point.
inline Vec3 cabinLaunchVector(Vec3 origin, Vec3 rail, Vec3 forward, Vec3 target, float range) {
    const Vec3 error=target-(origin+forward*range);
    return dot(error,error)<.0001f ? forward : target-rail;
}
// A hard stop or bounce can jolt the controls. Steady motion, ordinary
// steering and acceleration must never produce periodic pulses.
inline bool rideImpact(Vec3 before, Vec3 after, float dt) {
    const float speed = std::sqrt(dot(before,before));
    if (!(speed > 5.f && dt > 0.f && dt <= .5f)) return false;
    const float lost = speed - dot(before,after) / speed;
    return lost > 3.f && lost > 40.f * dt;
}
struct AircraftFireCue {
    uint32_t ride = 0, nativeSequence = 0;
    int primary = -1, secondary = -1;
    bool sample(uint32_t current, int a, int b, uint32_t sequence) {
        const bool consumed = (a >= 0 && a < primary) || (b >= 0 && b < secondary);
        const bool pulse = current && current == ride && sequence == nativeSequence && consumed;
        *this = {current, sequence, a, b};
        return pulse;
    }
};
// The campaign Air Fighter uses the native Fighter_Aircraft model. Its
// 4 m bounds are distinct from the 20 m helicopter in the same class.
inline bool airFighterSize(float length) {
    return length >= 3.85f && length <= 4.15f;
}
inline float airFighterPitch(Quat head) {
    return std::clamp(std::asin(std::clamp(rotate(normalize(head),{0,0,-1}).y,-1.f,1.f)),-1.4f,1.4f);
}
struct CockpitSettings {
    bool enabled = true;
    Vec3 offset{};          // [Vehicles] CockpitOffsetX/Y/Z: moves the whole cockpit (metres).
    float helicopterLength = 12; // Ride models longer than this get the helicopter cabin.
    // [Vehicles] SeeThroughCockpit: a fighter helmet's view through the airframe
    // (the F-35's see-through display): an elliptical window, wider than tall,
    // centred where the head looks, cuts the cockpit and aircraft away so the
    // world behind and beneath shows as it is (no tint); outside it
    // the cockpit stays solid. It is the state on boarding; the see-through action
    // toggles it while seated.
    bool seeThrough = false;
    float seeThroughWidthDegrees = 60, seeThroughHeightDegrees = 48; // Full angles across head forward.
    bool interiors=true;
    bool bossRadar=true, fighterRadar=true;
    bool crosshair = true; // [Vehicles] SeeThroughCrosshair: native launch ray endpoint.
};
// The window lies perpendicular to head forward SeeThroughDistance ahead of the head: one
// world-space shape for both eyes. Its outline is a superellipse (exponent
// SeeThroughShape: 2 an ellipse, higher squarer) whose half-extents subtend
// half the configured angles. Point i of n (head frame: x right, y up).
inline constexpr float SeeThroughDistance = .2f, SeeThroughShape = 2;
inline bool radarEnabled(const CockpitSettings &s,CockpitStyle style) {
    return s.enabled && s.interiors && (style==CockpitStyle::Helicopter ? s.bossRadar : s.fighterRadar);
}
inline Vec3 seeThroughOutline(const CockpitSettings &s, unsigned i, unsigned n) {
    const auto half = [](float degrees) {
        const float d = (degrees > 2 ? degrees < 140 ? degrees : 140.f : 2.f) * 3.14159265f / 360;
        return SeeThroughDistance * std::tan(d);
    };
    const float a = half(s.seeThroughWidthDegrees), b = half(s.seeThroughHeightDegrees);
    const float t = 2 * 3.14159265f * float(i % (n ? n : 1)) / float(n ? n : 1);
    const float c = std::cos(t), sn = std::sin(t), e = 2 / SeeThroughShape;
    return {a * std::copysign(std::pow(std::abs(c), e), c), b * std::copysign(std::pow(std::abs(sn), e), sn), -SeeThroughDistance};
}
// Press-to-toggle while seated in an aircraft; boarding (or leaving) restores the
// configured default, and a press held while boarding does not count.
struct SeeThroughToggle {
    bool on = false, previous = true, seated = false, setting = false;
    bool update(bool pressed, bool inAircraft, bool initial) {
        if (inAircraft && seated && initial != setting) on = initial; // Changed in the VR options in flight.
        setting = initial;
        if (inAircraft != seated) {
            seated = inAircraft;
            on = initial;
            previous = pressed;
        }
        if (inAircraft && pressed && !previous) on = !on;
        previous = pressed;
        return inAircraft && on;
    }
};
// Sam2Game vtable RVA of the ride's class.
inline CockpitKind cockpitForClass(uint32_t classRva) {
    switch (classRva) {
    case 0x2b79b0: // CAircraftPuppetEntity
    case 0x2b7348: // CAircraftCharacterEntity
        return CockpitKind::Aircraft;
    default: // The hoverbike, UFO, ball, dinosaurs and turrets show their own model.
        return CockpitKind::None;
    }
}
inline CockpitStyle cockpitStyleForLength(float length, float threshold = 12) {
    return std::isfinite(length) && length > threshold ? CockpitStyle::Helicopter : CockpitStyle::Jet;
}
inline Pose cockpitPose(const Pose &anchor, const CockpitSettings &s) {
    return compose(anchor, Pose{{0, 0, 0, 1}, s.offset});
}
} // namespace ss2vr
