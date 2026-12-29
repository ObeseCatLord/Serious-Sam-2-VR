#include "common/carry_throw.hpp"
#include "common/frame_cadence.hpp"
#include "common/video_choices.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace ss2vr;
// A game that needs `work` display frames per image (from the request to a
// finished image), asked for the next one when the last is shown.
struct Game { double work; double readyAt = 0; bool busy = false; };
static std::vector<unsigned> play(FrameCadence &c, Game &g, unsigned displayFrames, unsigned &clock) {
    std::vector<unsigned> gaps;
    unsigned last = clock;
    for (unsigned i = 0; i < displayFrames; ++i, ++clock) {
        const bool ready = g.busy && double(clock) >= g.readyAt;
        if (c.step(ready) && ready) {
            c.shown();
            g.busy = false;
            gaps.push_back(clock - last);
            last = clock;
        }
        if (!g.busy) { g.busy = true; g.readyAt = clock + g.work; }
        c.decide();
    }
    return gaps;
}
int main() {
    { // Keeps up: every display frame, always.
        FrameCadence c; Game g{.9}; unsigned t = 0;
        play(c, g, 2000, t);
        assert(c.every == 1);
    }
    { // 77 images a second at 144 Hz (work 1.3, sometimes 2 frames): locks to every 2nd frame, evenly.
        FrameCadence c; unsigned t = 0;
        Game g{1.5};
        play(c, g, 400, t);
        assert(c.every == 2);
        const auto gaps = play(c, g, 1000, t);
        for (size_t i = 1; i < gaps.size(); ++i) assert(gaps[i] == 2);
        g.work = 2.6; // A heavier scene: every 3rd.
        play(c, g, 1000, t);
        assert(c.every == 3);
        g.work = .5; // Light again: back to every frame.
        play(c, g, 4000, t);
        assert(c.every == 1);
    }
    { // A load (no images) teaches nothing; never slower than every 4th.
        FrameCadence c; unsigned t = 0;
        Game g{1e9};
        play(c, g, 1000, t);
        assert(c.every == 1);
        g = {7}; t = 0;
        play(c, g, 4000, t);
        assert(c.every == FrameCadence::Most);
    }
    { // The trigger throw.
        CarryThrow c;
        const bool live[2]{true, true}, lost[2]{true, false};
        float down[2]{0, 1}, up[2]{0, 0};
        assert(c.update(true, down, live, 100) == 0 && c.hand < 0); // Down when taken: nothing.
        assert(c.update(true, up, live, 200) == 0);
        assert(c.update(true, down, live, 300) == 0 && c.hand == 1);
        assert(c.update(true, up, live, 300) == CarryThrow::Slowest); // A tap.
        assert(c.update(true, up, live, 400) == 0);
        c.update(true, down, live, 500);
        assert(c.update(true, up, live, 5000) == CarryThrow::Fastest);
        c.update(true, up, live, 5100);
        c.update(true, down, live, 5200);
        assert(c.update(true, down, lost, 5300) == 0 && c.update(true, up, live, 5400) == 0); // Tracking lost.
        c.update(true, down, live, 5500);
        assert(c.update(false, up, live, 5600) == 0 && c.hand < 0); // Dropped meanwhile.
        c.update(true, up, live, 6000);
        assert(c.letGo(1, 6000) == 0);
        c.update(true, down, live, 6100); // The grip opens first: one throw, not a second from the trigger.
        assert(c.letGo(0, 7000) == 0 && c.letGo(1, 6000) == CarryThrow::Slowest);
        assert(c.letGo(1, 7000) == 0 && c.update(true, up, live, 7000) == 0);
    }
    { // Graphics settings the player changes in the game's video options are the player's.
        VideoChoice<float> v;
        assert(v.note(false, 1, 0, 4) == 0 && v.note(false, 3, 0, 4) == 0); // The game's own change.
        assert(v.note(true, 3, 1, 4) == 1 && v.note(true, 0, 1, 4) == 5);
        assert(v.note(true, 3, 5, 4) == 1); // Back in the same visit (or Cancel).
        assert(v.note(true, 0, 1, 4) == 5 && v.note(false, 0, 5, 4) == 5);
        assert(v.note(true, 0, 5, 4) == 5 && v.note(true, 2, 5, 4) == 5 && v.note(true, 0, 5, 4) == 5); // Already the player's.
    }
    std::puts("Throw and cadence checks passed");
}
