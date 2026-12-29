#pragma once
#include <algorithm>
#include <cmath>

namespace ss2vr {
// [Render] EvenFrames: an even picture rate when the game is slower than the
// display. At 144 Hz a game that makes 77 images a second shows some for one
// display frame and others for two or three: movement judders although every
// timing looks good. Such a game is held to every 2nd (3rd, 4th) display frame
// instead, each image shown equally long. A headset that offers no lower refresh
// rate to applications (the Steam Frame offers only the one set in SteamVR) can
// not be slowed down any other way. Called once per display frame.
struct FrameCadence {
    static constexpr unsigned Window = 180;   // Display frames per decision.
    static constexpr unsigned Most = 4;       // The slowest cadence: every 4th display frame.
    static constexpr float Behind = .8f;      // Under this share of the wanted images: slower.
    static constexpr float Ahead = .97f;      // This share finished a display frame early: faster.
    unsigned every = 1;                       // An image every this many display frames.
    unsigned frames = 0, images = 0, early = 0, since = 0, steady = 0, patience = 3;
    bool counted = false;

    // A display frame begins; `ready`: a finished image waits. Whether to show it now.
    bool step(bool ready) {
        ++frames;
        if (since < 1000) ++since;
        if (every == 1) return true;
        if (!counted && ready && since < every) { ++early; counted = true; }
        return since >= every;
    }
    void shown() { ++images; since = 0; counted = false; }
    // The world is not being drawn (a menu, a load): nothing to learn from it.
    void pause() { frames = images = early = steady = 0; }
    // True when the cadence changed. Call after shown().
    bool decide() {
        if (frames < Window) return false;
        const float share = float(images) * float(every) / float(frames);
        const bool stalled = images * 10 < frames; // A hitch or a load, not a speed.
        const bool ahead = every > 1 && float(early) >= Ahead * float(images);
        const unsigned before = every;
        if (stalled) steady = 0;
        else if (share < Behind) {
            every = every == 1 ? std::clamp(unsigned(std::ceil(1 / share - .15f)), 2u, Most) : std::min(every + 1, Most);
            // It was tried faster and did not hold: wait longer before the next try.
            if (tried) patience = std::min(patience * 2, 96u);
            steady = 0;
            tried = false;
        } else if (ahead && ++steady >= patience) {
            --every;
            steady = 0;
            tried = true;
        } else if (!ahead) {
            steady = 0;
            if (tried && ++held >= 8) { tried = false; held = 0; patience = 3; }
        }
        frames = images = early = 0;
        return every != before;
    }
private:
    bool tried = false;
    unsigned held = 0;
};
} // namespace ss2vr
