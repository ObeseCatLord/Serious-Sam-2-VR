#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ss2vr {
// Throwing a carried object with the trigger, however it was picked up (Use or
// the grip): hold to wind up, release to throw where that hand points. The
// trigger counts only once it was up while carrying, so the pull that was
// already down when the object was taken throws nothing.
struct CarryThrow {
    static constexpr float Slowest = 6, Fastest = 16; // m/s (the game's props fall at about 26 m/s^2).
    static constexpr uint64_t WindUp = 700;           // Milliseconds to the fastest throw.
    bool armed[2]{};
    int hand = -1;
    uint64_t since = 0;
    void clear() { armed[0] = armed[1] = false; hand = -1; }
    // The grip opening with the trigger still pulled (the whole hand opens) throws
    // too, unless the hand was swinging: then the swing throws.
    static constexpr float Swing = 1.5f; // m/s
    float letGo(int h, uint64_t now) {
        if (hand < 0 || hand != h) return 0;
        const float t = now > since ? std::min(1.f, float(now - since) / float(WindUp)) : 0.f;
        clear();
        return Slowest + (Fastest - Slowest) * t;
    }
    // The throw's speed when the trigger is released, else 0.
    float update(bool carrying, const float trigger[2], const bool live[2], uint64_t now) {
        if (!carrying) { clear(); return 0; }
        for (int h = 0; h < 2; ++h) {
            if (!live[h] || !std::isfinite(trigger[h])) {
                armed[h] = false;
                if (hand == h) hand = -1; // Tracking lost: no throw.
            } else if (trigger[h] < .2f) {
                armed[h] = true;
                if (hand == h) return letGo(h, now);
            } else if (hand < 0 && armed[h] && trigger[h] > .65f) {
                hand = h;
                since = now;
            }
        }
        return 0;
    }
};
} // namespace ss2vr
