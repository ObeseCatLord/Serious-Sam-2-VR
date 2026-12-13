#pragma once
#include "math.hpp"
#include <algorithm>
#include <cmath>

// Empty hands while seated in a vehicle (and the lab cockpit preview): finger
// curl (0 open .. 1 closed; the thumb also -0.3 for a thumbs-up) from the
// controller. Sources, best first: tracked hand joints (XR_EXT_hand_tracking:
// Index controllers' finger sensing, optical hand tracking); else the
// controller's touch and analog sensors (thumb on a face button, stick, pad or
// thumbrest; index finger on the trigger; the grip's analog curl); else the
// trigger and the grip button. Holding the flight stick or the steering wheel
// wraps the hand around it. Poses that result: open, point, thumbs-up, fist.
namespace ss2vr {
enum VehicleFinger : unsigned { Thumb, Index, Middle, Ring, Pinky, FingerCount };
struct FingerCurl {
    float curl[FingerCount]{};
};
enum class HandHold : unsigned { None, Stick, Wheel };
constexpr float ThumbUpCurl = -.3f;
// One hand's finger inputs from Input (finger fields, ABI19).
struct FingerSignals {
    float trigger = 0;
    bool squeeze = false;                                 // The grip button (Wheel).
    float squeezeValue = 0; bool squeezeKnown = false;    // Analog grip curl.
    bool thumbTouch = false, thumbKnown = false;          // Thumb resting on the controller.
    bool triggerTouch = false, triggerKnown = false;      // Index finger on the trigger.
    bool tracked = false; float curl[FingerCount]{};      // Tracked joints.
};
inline FingerSignals fingerSignals(const Input &in, unsigned h, bool fingerTracking) {
    FingerSignals s;
    if (h > 1) return s;
    s.trigger = in.trigger[h];
    s.squeeze = (in.buttons[h] & Wheel) != 0;
    if (!fingerTracking) return s;
    s.squeezeKnown = (in.squeezeValueActiveMask >> h & 1u) != 0;
    s.squeezeValue = in.squeezeValue[h];
    s.thumbKnown = (in.fingerTouchActive[h] & ThumbTouch) != 0;
    s.thumbTouch = s.thumbKnown && (in.fingerTouch[h] & ThumbTouch) != 0;
    s.triggerKnown = (in.fingerTouchActive[h] & TriggerTouch) != 0;
    s.triggerTouch = s.triggerKnown && (in.fingerTouch[h] & TriggerTouch) != 0;
    s.tracked = (in.fingerCurlValidMask >> h & 1u) != 0;
    for (unsigned f = 0; f < FingerCount; ++f) s.curl[f] = in.fingerCurl[h][f];
    return s;
}
inline float unitOr(float v, float fallback) {
    return std::isfinite(v) ? std::clamp(v, 0.f, 1.f) : fallback;
}
// Grab poses, tuned in Blender (tools/blender/vehicle_hands.py) to the stick's
// 28 mm grip and the wheel's rim through the hand's grip point.
inline FingerCurl handHoldPose(HandHold hold, float trigger) {
    FingerCurl t;
    if (hold == HandHold::Stick) {
        t.curl[Thumb] = .55f; t.curl[Middle] = .62f; t.curl[Ring] = .66f; t.curl[Pinky] = .72f;
        t.curl[Index] = .45f + .2f * unitOr(trigger, 0); // On the stick's trigger.
    } else {
        t.curl[Thumb] = .6f; t.curl[Index] = .7f; t.curl[Middle] = .72f; t.curl[Ring] = .75f; t.curl[Pinky] = .8f;
    }
    return t;
}
inline FingerCurl vehicleHandTarget(const FingerSignals &s, HandHold hold) {
    if (hold != HandHold::None) return handHoldPose(hold, s.trigger);
    FingerCurl t;
    if (s.tracked) {
        bool finite = true;
        for (float c : s.curl) finite = finite && std::isfinite(c);
        if (finite) {
            for (unsigned f = 0; f < FingerCount; ++f) t.curl[f] = std::clamp(s.curl[f], 0.f, 1.f);
            // A straight tracked thumb stands up (the rig's rest thumb leans forward).
            t.curl[Thumb] = ThumbUpCurl + (1 - ThumbUpCurl) * t.curl[Thumb];
            return t;
        }
    }
    const float trigger = unitOr(s.trigger, 0);
    // Index: the trigger's travel; resting on it (touch) curls it part way, off it points.
    t.curl[Index] = s.triggerKnown ? std::max(trigger, s.triggerTouch ? .4f : 0.f) : trigger;
    // The other three: the grip's analog curl where there is one, else its button.
    const float rest = .12f; // A relaxed hand is slightly curled.
    const float grip = s.squeezeKnown ? std::max(unitOr(s.squeezeValue, 0), s.squeeze ? 1.f : 0.f) : (s.squeeze ? 1.f : 0.f);
    t.curl[Middle] = t.curl[Ring] = t.curl[Pinky] = rest + (1 - rest) * grip;
    // Thumb: on the controller it lies over the fingers; off it, with the hand closed, a thumbs-up.
    if (s.thumbKnown) t.curl[Thumb] = s.thumbTouch ? .75f : grip > .5f ? ThumbUpCurl : .1f;
    else t.curl[Thumb] = grip > .5f ? .8f : .1f;
    return t;
}
// Moves each finger toward the target at a bounded speed (a full close in ~0.1 s).
inline FingerCurl vehicleHandStep(FingerCurl current, const FingerCurl &target, float dt) {
    dt = std::isfinite(dt) ? std::clamp(dt, 0.f, .1f) : 0.f;
    const float step = 10.f * dt;
    for (unsigned i = 0; i < FingerCount; ++i) {
        const float d = target.curl[i] - current.curl[i];
        current.curl[i] = std::abs(d) <= step ? target.curl[i] : current.curl[i] + std::copysign(step, d);
        if (!std::isfinite(current.curl[i])) current.curl[i] = 0;
    }
    return current;
}
// Per-finger curl from tracked joints (XR_EXT_hand_tracking order: palm, wrist,
// then thumb metacarpal..tip (4), index..little metacarpal..tip (5 each); 26
// positions): the summed bend between consecutive bones over each finger's full
// bend. Thumb: a straight thumb is 0; joints that bend backwards count as 0.
inline FingerCurl fingerCurlFromJoints(const Vec3 *joint) {
    FingerCurl out;
    auto dir = [&](unsigned a, unsigned b) {
        const Vec3 d = joint[b] - joint[a];
        const float n = std::sqrt(dot(d, d));
        return n > 1e-5f ? d * (1 / n) : Vec3{};
    };
    auto bend = [&](unsigned first, unsigned bones) {
        float sum = 0;
        for (unsigned k = 0; k + 1 < bones; ++k) {
            const float c = std::clamp(dot(dir(first + k, first + k + 1), dir(first + k + 1, first + k + 2)), -1.f, 1.f);
            sum += std::acos(c);
        }
        return sum;
    };
    // Thumb: metacarpal(2) proximal(3) distal(4) tip(5): two bends. Fingers: metacarpal..tip, three bends.
    out.curl[Thumb] = std::clamp(bend(2, 3) / 1.6f, 0.f, 1.f);
    for (unsigned f = 0; f < 4; ++f) out.curl[Index + f] = std::clamp(bend(6 + f * 5, 4) / 4.2f, 0.f, 1.f);
    for (float &c : out.curl)
        if (!std::isfinite(c)) c = 0;
    return out;
}
} // namespace ss2vr
