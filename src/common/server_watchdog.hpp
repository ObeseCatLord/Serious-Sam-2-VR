#pragma once
#include <cstdint>
namespace ss2vr {
// A dedicated server whose main loop stopped stays listed but never answers a
// player (seen with an x86 emulator looping on a bad code page, in about 1 of 40
// level loads). Counts checks without a new loop step, not clock time: a paused or
// suspended machine is not a frozen server. Loads take up to about 30 s. Nothing
// before the first step: without the loop's hook there is nothing to judge by.
struct ServerWatchdog {
    static constexpr uint32_t CheckMs = 5000;
    static constexpr unsigned FrozenChecks = 24; // 2 minutes.
    uint32_t seen = 0;
    unsigned idle = 0;
    bool frozen(uint32_t steps) {
        if (steps != seen) {
            seen = steps;
            idle = 0;
            return false;
        }
        return seen && ++idle >= FrozenChecks;
    }
};
}
