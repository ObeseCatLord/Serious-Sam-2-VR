#pragma once
#include "controls.hpp"
#include "math.hpp"
#include "rider.hpp"
#include <algorithm>
#include <cmath>

// Virtual flight stick for aircraft (the 6_5 helicopter, the 7_1 air fighter):
// a stick to the right of the seated rider, in the ride anchor's frame
// (X right, Y up, Z toward the rider). Squeeze the grip on its knob with either
// hand. Tilt sideways to strafe, twist to turn, and push forward to lower the
// fighter nose or advance the helicopter. Thumbsticks stay active.
namespace ss2vr {
struct FlightStickSettings {
    bool enabled = true;
    Vec3 pivot{.31f, -.55f, -.25f};   // Stick base (pivot) in the seated anchor's frame (helicopter).
    Vec3 jetPivot{.26f, -.55f, -.29f}; // In the air fighter, right of its instrument column.
    float length = .27f;           // Pivot to the middle of the grip.
    float throwDegrees = 22;       // Full deflection.
    float deadZone = .08f;         // Fraction of the throw that does nothing.
    float grabRadius = .09f;       // How close the hand must be to the grip.
    float turnRateDegrees = 100;   // Full twist turns this fast.
    float twistDegrees = 30;       // Twist of the grip (about the vertical) for a full turn.
    bool invertPitch = false;      // Pull back to fly forward.
    float pitchRateDegrees = 60;   // Fighters: full fore/aft deflection pitches this fast.
};
inline constexpr float FlightStickThrowLimitDegrees = 40;
inline Quat flightStickAxisAngle(Vec3 axis, float angle) {
    const float s = std::sin(angle * .5f);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(angle * .5f)};
}

// Tilt of the stick: x = sideways (right positive), y = forward (away from the
// rider positive), both in radians about the pivot.
struct StickTilt { float x = 0, y = 0; };
// The twist of rotation `q` about the vertical (swing-twist), radians, left positive.
inline float flightStickTwistAngle(Quat q) {
    const float a = 2 * std::atan2(q.y, q.w);
    return std::isfinite(a) ? std::remainder(a, 2 * Pi) : 0.f;
}
// A twist (radians, left positive) as the turn command: right positive, -1..1, with the dead zone.
inline float flightStickTwistCommand(const FlightStickSettings &s, float twist) {
    const float limit = std::clamp(s.twistDegrees, 5.f, 90.f) * Pi / 180;
    const float v = std::clamp(-twist / limit, -1.f, 1.f), dead = std::clamp(s.deadZone, 0.f, .5f);
    if (!std::isfinite(v) || std::abs(v) <= dead) return 0.f;
    return std::copysign((std::abs(v) - dead) / (1 - dead), v);
}

// The stick's pose (pivot at the base, shaft along +Y) for a tilt and a twist of
// the lever about its own shaft (radians, left positive: the grip turns with the hand).
inline Pose flightStickPose(const FlightStickSettings &s, StickTilt tilt, float twist = 0) {
    // Forward tilt turns the shaft toward -Z (about +X... negative); sideways
    // tilt turns it toward +X (about -Z); the twist turns it about the shaft first.
    const Quat forward = flightStickAxisAngle(Vec3{1, 0, 0}, -tilt.y), side = flightStickAxisAngle(Vec3{0, 0, 1}, -tilt.x);
    const Quat spin = flightStickAxisAngle(Vec3{0, 1, 0}, std::isfinite(twist) ? twist : 0.f);
    return {normalize(multiply(multiply(side, forward), spin)), s.pivot};
}
// Fighters (always flying forward): the stick's fore/aft command pitches the nose,
// aircraft style: forward (positive) pitches down. Radians per second, nose up positive.
inline float fighterPitchRate(const FlightStickSettings &s, float foreAftCommand) {
    if (!std::isfinite(foreAftCommand)) return 0;
    const float c = foreAftCommand < -1 ? -1.f : foreAftCommand > 1 ? 1.f : foreAftCommand;
    const float rate = (s.pitchRateDegrees < 10 ? 10 : s.pitchRateDegrees > 180 ? 180 : s.pitchRateDegrees) * Pi / 180;
    return -c * rate;
}
inline float mixFlightAxis(float lever,float thumb) {
    return std::clamp((std::isfinite(lever)?lever:0.f)+(std::isfinite(thumb)?thumb:0.f),-1.f,1.f);
}
inline float advanceFighterPitch(const FlightStickSettings &s,float pitch,float lever,float thumb,float dt) {
    if(!std::isfinite(pitch))pitch=0;
    if(!std::isfinite(dt) || dt<=0)return pitch;
    if(!std::isfinite(lever))lever=0;
    if(!std::isfinite(thumb) || std::abs(thumb)<=.2f)thumb=0;
    else thumb=std::copysign((std::abs(thumb)-.2f)/.8f,thumb)*(s.invertPitch ? -1.f : 1.f);
    const float next=pitch+fighterPitchRate(s,mixFlightAxis(lever,thumb))*(dt>.1f ? .1f : dt);
    return next>1.4f ? 1.4f : next< -1.4f ? -1.4f : next;
}
inline Vec3 flightStickGrip(const FlightStickSettings &s, StickTilt tilt) {
    const auto pose = flightStickPose(s, tilt);
    return pose.p + rotate(pose.q, Vec3{0, s.length, 0});
}
// The tilt that points the shaft at a hand position (anchor frame), clamped to the throw.
inline StickTilt flightStickTiltToward(const FlightStickSettings &s, Vec3 hand) {
    const Vec3 d = hand - s.pivot;
    const float up = std::max(.02f, d.y);
    const float limit = std::clamp(s.throwDegrees, 5.f, FlightStickThrowLimitDegrees) * Pi / 180;
    StickTilt t{std::atan2(d.x, up), std::atan2(-d.z, up)};
    if (!std::isfinite(t.x) || !std::isfinite(t.y)) return {};
    t.x = std::clamp(t.x, -limit, limit);
    t.y = std::clamp(t.y, -limit, limit);
    return t;
}
// Normalised command (-1..1 each) with a dead zone rescaled to full range:
// x = turn right, y = fly forward.
inline StickTilt flightStickCommand(const FlightStickSettings &s, StickTilt tilt) {
    const float limit = std::clamp(s.throwDegrees, 5.f, FlightStickThrowLimitDegrees) * Pi / 180;
    const float dead = std::clamp(s.deadZone, 0.f, .5f);
    auto axis = [&](float a) {
        const float v = std::clamp(a / limit, -1.f, 1.f);
        if (!std::isfinite(v) || std::abs(v) <= dead) return 0.f;
        return std::copysign((std::abs(v) - dead) / (1 - dead), v);
    };
    StickTilt c{axis(tilt.x), axis(tilt.y)};
    if (s.invertPitch) c.y = -c.y;
    return c;
}

struct FlightStickGrasp {
    struct Hand {
        InputSampleBoundary blocked;
        uint32_t squeeze = 0, pose = 0;
        StickTilt offset; // Tilt toward the hand minus the stick's tilt, at the grab.
        Quat grabbed{0, 0, 0, 1}; // The hand's orientation (seated frame) at the grab, less the stick's twist then.
        bool armed = false, held = false;
    };
    Hand hands[2];
    uint64_t sequence = 0, session = 0, reference = 0;
    uint32_t producer = 0;
    StickTilt tilt;
    float twist = 0; // Grip twist about the vertical, radians, left positive (turns the aircraft).
    int holder = -1; // The hand that moves the stick (the last one to grab it).
    bool keyed = false;

    void cancel(const Input &input, uint32_t currentProducer) {
        for (auto &hand : hands) {
            hand.armed = hand.held = false;
            hand.blocked = {input.session, input.reference, input.sequence, input.tickMs, currentProducer};
        }
        holder = -1;
    }
    void reset() {
        for (auto &hand : hands) hand = {};
        keyed = false; tilt = {}; twist = 0; sequence = 0; holder = -1;
    }
    bool held() const { return hands[0].held || hands[1].held; }
    bool contactPose(const FlightStickSettings &s, unsigned h, Pose &out) const {
        // The last grab owns the short grip. Never stack two gloves on it.
        if (h >= 2 || holder != int(h) || !hands[h].held) return false;
        out = flightStickPose(s,tilt,twist);
        out.p = flightStickGrip(s,tilt);
        return true;
    }
    bool active() const { return held() || tilt.x != 0 || tilt.y != 0 || twist != 0; }
    StickTilt command(const FlightStickSettings &s) const { return flightStickCommand(s, tilt); }
    float turnCommand(const FlightStickSettings &s) const { return flightStickTwistCommand(s, twist); }
    static Quat localRotation(const Input &input, const Pose &origin, float turn, unsigned h) {
        return normalize(bodyHandTracking(origin, turn, input.head, input.grip[h]).q);
    }
    // A grip position in the anchor frame.
    static Vec3 local(const Input &input, const Pose &origin, float turn, unsigned h) {
        return bodyHandTracking(origin, turn, input.head, input.grip[h]).p;
    }
    static bool nearGrip(const FlightStickSettings &s, StickTilt tilt, Vec3 p) {
        const Vec3 d = p - flightStickGrip(s, tilt);
        const float r = std::clamp(s.grabRadius, .03f, .2f);
        return std::isfinite(d.x + d.y + d.z) && dot(d, d) <= r * r;
    }
    // Returns true while a hand holds the stick. Mirrors SteeringWheelGrasp's
    // admission: a squeeze that began before the stick was eligible, or away
    // from the grip, must be released first; losing the pose releases.
    bool update(const FlightStickSettings &s, const Input &input, const uint32_t poseGeneration[2],
                const Pose &origin, float turn, uint32_t currentProducer, bool eligible, float dt) {
        dt = std::isfinite(dt) ? std::clamp(dt, 0.f, .1f) : 0.f;
        const bool sameStream = keyed && session == input.session && reference == input.reference &&
            producer == currentProducer && input.sequence >= sequence;
        if (!eligible || !finite(origin) || !std::isfinite(turn)) {
            cancel(input, currentProducer);
            keyed = false;
        } else if (!sameStream) {
            cancel(input, currentProducer);
            keyed = true; session = input.session; reference = input.reference;
            producer = currentProducer; sequence = input.sequence;
        }
        const bool fresh = keyed && input.sequence != sequence;
        if (keyed)
            for (unsigned h = 0; h < 2; ++h) {
                auto &hand = hands[h];
                const bool changed = hand.squeeze != input.wheelInputEpoch[h] || hand.pose != poseGeneration[h];
                const bool available = poseGeneration[h] && rideGripPoseEligible(input, h) &&
                    (input.wheelAdmissionMask & (1u << h)) && input.wheelInputEpoch[h];
                if (changed || !available) {
                    hand.armed = hand.held = false;
                    hand.blocked = {input.session, input.reference, input.sequence, input.tickMs, currentProducer};
                    hand.squeeze = input.wheelInputEpoch[h]; hand.pose = poseGeneration[h];
                    if (holder == int(h)) holder = hands[1 - h].held ? int(1 - h) : -1;
                    continue;
                }
                if (!fresh) continue;
                const bool down = (input.buttons[h] & Wheel) != 0;
                const Vec3 p = local(input, origin, turn, h);
                if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
                    hand.held = hand.armed = false;
                    if (holder == int(h)) holder = -1;
                    continue;
                }
                if (!down) {
                    if (hand.held && holder == int(h)) holder = hands[1 - h].held ? int(1 - h) : -1;
                    hand.held = false;
                    if (hand.blocked.permits(input, input.tickMs, currentProducer)) hand.armed = true;
                } else if (hand.held) {
                    // Pulled well away from the stick (more than a hand's length): let go.
                    const Vec3 d = p - flightStickGrip(s, tilt);
                    if (dot(d, d) > .3f * .3f) {
                        hand.held = hand.armed = false;
                        if (holder == int(h)) holder = hands[1 - h].held ? int(1 - h) : -1;
                    }
                } else if (hand.armed && nearGrip(s, tilt, p)) {
                    // Grab: keep the stick where it is (no jump), whatever the hand's offset.
                    hand.armed = false; hand.held = true;
                    const auto toward = flightStickTiltToward(s, p);
                    hand.offset = {toward.x - tilt.x, toward.y - tilt.y};
                    // The twist continues from the stick's current twist (a regrab does not jump).
                    hand.grabbed = multiply(yaw(-twist), localRotation(input, origin, turn, h));
                    holder = int(h);
                } else if (hand.armed) {
                    hand.armed = false; // A squeeze away from the grip must be released first.
                }
            }
        const float limit = std::clamp(s.throwDegrees, 5.f, FlightStickThrowLimitDegrees) * Pi / 180;
        if (holder >= 0 && hands[holder].held && fresh) {
            const auto toward = flightStickTiltToward(s, local(input, origin, turn, unsigned(holder)));
            tilt.x = std::clamp(toward.x - hands[holder].offset.x, -limit, limit);
            tilt.y = std::clamp(toward.y - hands[holder].offset.y, -limit, limit);
            const Quat now = localRotation(input, origin, turn, unsigned(holder));
            const float twistLimit = std::clamp(s.twistDegrees, 5.f, 90.f) * Pi / 180;
            const float t = flightStickTwistAngle(multiply(now, inverse(hands[holder].grabbed)));
            if (std::isfinite(t)) twist = std::clamp(t, -twistLimit, twistLimit);
        } else if (!held()) {
            const float back = 4.f * dt; // Spring to centre, about 230 degrees per second.
            auto settle = [&](float a) { return std::abs(a) <= back ? 0.f : a - std::copysign(back, a); };
            tilt.x = settle(tilt.x); tilt.y = settle(tilt.y); twist = settle(twist);
        }
        if (keyed) sequence = input.sequence;
        return held();
    }
};
} // namespace ss2vr
