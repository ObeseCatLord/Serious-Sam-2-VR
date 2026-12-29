#pragma once
#include <cstdint>

namespace ss2vr {
// Which hand aims a dinosaur: the one whose trigger fires, kept until the other
// hand's trigger fires alone. `since` is when it changed: a laser sampled before
// that belongs to the other hand.
struct RideHand {
    unsigned hand = 1;
    uint64_t since = 0;
    bool update(const bool fire[2], const bool tracked[2], uint64_t now) {
        if (fire[0] == fire[1]) return false;
        const unsigned h = fire[0] ? 0 : 1;
        if (h == hand || !tracked[h]) return false;
        hand = h;
        since = now;
        return true;
    }
};
} // namespace ss2vr
