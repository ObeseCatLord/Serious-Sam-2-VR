#pragma once
#include "math.hpp"
#include "ride_hand.hpp"
#include <cmath>
#include <cstdint>

namespace ss2vr {
// How the hover-bike's and the saucer's guns are aimed ([Rides] HovercraftAim).
enum class HovercraftAim : int {
    Vehicle, // Along the ride's own heading; the head (or eyes) only pitches them.
    Head,    // Where the head (or the tracked eyes) looks, whichever way the ride turns.
    Hand     // Where the hand whose trigger fired last points.
};
// Whose ray aims them now: with Hand, that hand, except while the hands hold the
// ride's handles or it is not tracked (then the head).
struct HoverAim {
    static constexpr int Head = -1;
    RideHand trigger;
    int source = Head;  // Head (or eyes), or the aiming hand.
    uint64_t since = 0; // When it changed: an older laser sample was another aim's.
    bool update(const bool fire[2], const bool tracked[2], bool handAim, bool handlesHeld, uint64_t now) {
        trigger.update(fire, tracked, now);
        const int next = handAim && !handlesHeld && tracked[trigger.hand] ? int(trigger.hand) : Head;
        if (next == source) return false;
        source = next;
        since = now;
        return true;
    }
};
// The direction from a muzzle to where the aim rests: the laser's end when it is a
// usable target, else a point far along the aim. A target nearly at the muzzle, or
// off to the side of the aim (something close to the driver), is none.
inline bool aimFromMuzzle(Vec3 muzzle, const Pose &aim, Vec3 ray, bool dot3, Vec3 end, Vec3 &out) {
    const Vec3 distant = aim.p + ray * 60;
    for (const Vec3 target : {dot3 ? end : distant, distant}) {
        const Vec3 d = target - muzzle;
        const float n = std::sqrt(dot(d, d));
        if (std::isfinite(n) && n > 2 && dot(d, ray) > .5f * n) { out = d * (1 / n); return true; }
    }
    return false;
}
} // namespace ss2vr
