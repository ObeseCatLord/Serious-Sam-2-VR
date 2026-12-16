#pragma once
#include "math.hpp"
#include <algorithm>
#include <cmath>

// Empty hands on foot and in vehicles: finger
// curl (0 open .. 1 closed; the thumb also -0.3 for a thumbs-up) from the
// controller. Sources, best first: tracked hand joints (XR_EXT_hand_tracking:
// Index controllers' finger sensing, optical hand tracking); else the
// controller's touch and analog sensors (thumb on a face button, stick, pad or
// thumbrest; index finger on the trigger; the grip's analog curl); else the
// trigger and the grip button. Holding the flight stick or the steering wheel
// wraps the hand around it. Poses that result: open, point, thumbs-up, fist.
namespace ss2vr {
// Weapon slots can swap controllers when a lone weapon changes hands.
// Reserve the physical controller even while its weapon is hidden by a wheel.
constexpr unsigned freeControllerMask(bool leftSlot, bool rightSlot, unsigned loneController,
                                      bool bomb, unsigned wheels, int grenade) {
    if (bomb || (leftSlot && rightSlot)) return 0;
    unsigned mask = 3u & ~wheels;
    if (leftSlot || rightSlot) mask &= ~(1u << (loneController & 1u));
    if (grenade == 0 || grenade == 1) mask &= ~(1u << grenade);
    return mask;
}
enum VehicleFinger : unsigned { Thumb, Index, Middle, Ring, Pinky, FingerCount };
struct FingerCurl {
    float curl[FingerCount]{};
};
enum class HandHold : unsigned { None, Stick, Wheel, Rim };
// Centre of the space between the skinned fingers and palm. The stick
// has a wider, flattened grip than the 16 mm tube of the wheel.
inline Vec3 gloveContact(HandHold hold,unsigned h) {
    const float side=h ? 1.f : -1.f;
    return hold==HandHold::Stick ? Vec3{side*.010f,-.005f,-.015f} : Vec3{side*.012f,-.005f,-.017f};
}
inline Pose gloveOnControl(Pose contact,HandHold hold,unsigned h,float scale=1.f) {
    contact.p=contact.p-rotate(contact.q,gloveContact(hold,h)*scale);
    return contact;
}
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
    // Fold the thumb across the index, leaving the handle inside the fingers.
    if (hold == HandHold::Rim) t={{.78f,.68f,.63f,.55f,.39f}};
    else if (hold == HandHold::Wheel) t={{.73f,.62f,.57f,.52f,.36f}};
    else t={{.70f,.57f+.05f*unitOr(trigger,0),.54f,.46f,.30f}};
    return t;
}
// Match the broad first-person Colt palm and cuff. Apply the same factor
// to skin, wrist and contact offsets so changing display scale cannot slide
// a held hand relative to the control.
constexpr float gloveDisplayScale(float coltScale) { return 1.08f * coltScale; }

struct WeaponGloveFit {
    Vec3 offset; // metres in the unscaled first-person model
    float rake, roll, yaw; // local X, Z, Y rotation in radians
    FingerCurl rest;
    float pull;
    float joint[15]{}; // X and Z at knuckles, then hinge flexion, thumb to little finger
};
constexpr WeaponGloveFit weaponGloveFit(int id) {
    switch(id) {
    case 0: // Circular saw
        return {{0.0128f, 0.0086f, 0.0290f}, -1.6085f, 0.0407f, 0.5103f,
                {{0.7414f, 0.7249f, 0.4061f, 0.2109f, 0.0100f}}, 0.045f,
                {-0.5295f, -0.2356f, 0.8500f, 0.5883f, 0.8387f, -0.4157f, -0.5527f, -0.1796f, -0.4559f, -0.2553f, 0.2510f, 0.0365f, 0.1400f, 0.2610f, 0.1200f}};
    case 2: // Auto shotgun
        return {{0.0109f, -0.0081f, -0.0036f}, 0.2229f, 0.0669f, 0.5187f,
                {{0.5100f, 0.1103f, 0.3012f, 0.2179f, 0.1046f}}, 0.065f,
                {-0.3735f, -0.4117f, 0.0736f, 0.2556f, 0.7313f, 0.4894f, -0.5162f, -0.0916f, -0.0828f, 0.0013f, 0.3381f, -0.0361f, 0.3125f, 0.3739f, 0.4219f}};
    case 3: // Double shotgun
        return {{0.0480f, -0.0049f, 0.1031f}, -0.2630f, 0.2356f, 0.5013f,
                {{0.5124f, 0.1256f, 0.2210f, 0.2923f, 0.1665f}}, 0.065f,
                {-0.0151f, -0.5012f, 0.1687f, 0.1369f, 0.4932f, 0.6897f, -0.6701f, -0.3680f, -0.5139f, -0.6948f, 0.4625f, -0.1290f, 0.3079f, 0.1553f, 0.1233f}};
    case 5: // Minigun
        return {{0.0065f, 0.0672f, 0.2177f}, -0.3776f, 1.4329f, 0.5000f,
                {{0.5109f, 0.2605f, 0.1095f, 0.0273f, 0.0100f}}, 0.045f,
                {0.0281f, -0.0976f, 0.1646f, 0.3253f, 0.4624f, 0.6360f, -0.2248f, -0.0486f, 0.4261f, 0.8500f, 0.9306f, 0.0123f, 0.1833f, 0.1591f, 0.1200f}};
    case 6: // Rocket launcher
        return {{0.0139f, 0.0850f, 0.0843f}, 0.0684f, 0.0626f, 0.4156f,
                {{0.5130f, 0.1711f, 0.3045f, 0.2299f, 0.1662f}}, 0.045f,
                {-0.5063f, -0.5017f, -0.1574f, 0.1519f, 0.5628f, 0.5151f, -0.8478f, -0.2616f, -0.1552f, 0.0795f, 0.1918f, 0.5500f, 0.1400f, 0.2792f, 0.5075f}};
    case 7: // Grenade launcher
        return {{0.0089f, -0.0466f, -0.0275f}, 0.2510f, 0.1086f, 0.5873f,
                {{0.6782f, 0.0110f, 0.2880f, 0.2580f, 0.1914f}}, 0.065f,
                {0.0896f, -0.3053f, -0.2219f, 0.0324f, 0.3262f, 0.2685f, -0.6458f, -0.3742f, -0.1076f, 0.1317f, 0.5087f, -0.0566f, 0.3194f, 0.2601f, 0.3327f}};
    case 8: // Plasma rifle
        return {{0.0104f, -0.0302f, -0.0134f}, 0.2986f, -0.0001f, 0.5449f,
                {{0.5257f, 0.0398f, 0.1747f, 0.1841f, 0.1861f}}, 0.045f,
                {-0.1000f, -0.3224f, -0.0066f, 0.2106f, 0.7325f, 0.4102f, -0.5597f, -0.2719f, -0.2049f, -0.0565f, 0.2582f, -0.0283f, 0.2228f, 0.2758f, 0.3873f}};
    case 10: // Cannon
        return {{-0.0213f, 0.0689f, 0.1736f}, -0.0119f, 0.1751f, -0.8043f,
                {{0.9869f, 0.4502f, 0.4617f, 0.3471f, 0.1347f}}, 0.045f,
                {-0.2372f, 0.0445f, 0.5768f, -0.2809f, 0.2058f, 0.4604f, 0.1985f, -0.0223f, -0.0407f, -0.0979f, -0.1044f, 0.1113f, 0.1501f, 0.1819f, 0.1944f}};
    case 13: // Sniper rifle
        return {{0.0058f, -0.0078f, -0.0187f}, 0.3357f, 0.1777f, 0.6847f,
                {{0.5107f, 0.0106f, 0.3076f, 0.2806f, 0.2156f}}, 0.065f,
                {0.0817f, -0.5142f, 0.0866f, 0.1584f, 0.5876f, 0.6235f, -0.4690f, -0.0108f, -0.0338f, -0.0179f, -0.1384f, -0.2578f, 0.4630f, 0.4169f, 0.4198f}};
    case 15: // Beam gun
        return {{0.0537f, -0.2244f, 0.3520f}, 0.0423f, 0.0574f, 0.2698f,
                {{0.8924f, 0.3624f, 0.2887f, 0.1562f, 0.0821f}}, 0.045f,
                {-0.1258f, -0.7088f, 0.1931f, 0.0428f, 0.5526f, 0.0794f, -0.6936f, 0.0351f, -0.0578f, 0.4882f, 0.1365f, -0.1864f, 0.2528f, 0.3091f, 0.3739f}};
    case 16: // Flamer
        return {{0.0113f, -0.0083f, 0.4149f}, 0.0726f, 0.1234f, 0.3619f,
                {{0.5432f, 0.2384f, 0.2413f, 0.2114f, 0.1305f}}, 0.045f,
                {-0.3162f, -0.4373f, 0.0869f, 0.1574f, 0.4932f, 0.4035f, -0.4150f, -0.2259f, -0.2071f, -0.0396f, 0.1589f, 0.2189f, 0.1694f, 0.2385f, 0.3153f}};
    default: return {{},0,0,0,{{.74f,.31f,.51f,.44f,.26f}},.16f};
    }
}
// Only move the origin on bare models with a large offset. Variants with
// native arms retain their original placement, including Renovation.
constexpr bool gripUsesFittedOrigin(int id) {
    return id==6 || id==10 || id==15 || id==16;
}
inline Pose weaponGloveContact(Pose grip,int id,float modelScale,unsigned hand) {
    const auto fit=weaponGloveFit(id);
    const float side=hand ? 1.f : -1.f;
    const Vec3 delta=gripUsesFittedOrigin(id) ? Vec3{} :
        Vec3{side*fit.offset.x,fit.offset.y,fit.offset.z};
    grip.p=grip.p+rotate(grip.q,delta*modelScale);
    // Reflect the fitted frame across the model's X plane for the left hand.
    const float x=fit.rake*.5f,z=side*fit.roll*.5f,y=side*fit.yaw*.5f;
    const Quat rake{std::sin(x),0,0,std::cos(x)};
    const Quat roll{0,0,std::sin(z),std::cos(z)};
    const Quat twist{0,std::sin(y),0,std::cos(y)};
    grip.q=normalize(multiply(grip.q,multiply(rake,multiply(roll,twist))));
    return grip;
}
inline FingerCurl weaponGlovePose(int id,float trigger) {
    auto fit=weaponGloveFit(id);
    fit.rest.curl[Index]+=fit.pull*unitOr(trigger,0);
    return fit.rest;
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
