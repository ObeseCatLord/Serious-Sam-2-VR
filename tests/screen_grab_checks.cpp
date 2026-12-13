#include "common/screen_grab.hpp"
#include <cassert>
#include <cstdio>
using namespace ss2vr::screen_grab;
static bool same(const Rect &a, const Rect &b) { return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom; }
int main() {
    Plan p;
    // The whole screen: each eye's half of the wide target.
    assert(plan(5088, 2544, 2544, 2544, nullptr, p));
    assert(same(p.left, {0, 0, 2544, 2544}) && same(p.right, {2544, 0, 5088, 2544}));
    // An object's screen rectangle (1_1 Jungle, lab V1071: 1733,696,1920,2160 of a 1920x2160 eye):
    // the same rectangle of the right eye's half, never the left eye's pixels.
    const Rect part{1733, 696, 1920, 2160};
    assert(plan(3840, 2160, 1920, 2160, &part, p));
    assert(same(p.left, part) && same(p.right, {1733 + 1920, 696, 3840, 2160}));
    assert(p.right.left >= 1920 && p.left.right <= 1920);
    // Not the wide target (two-pass eye, mono frame, a cube face): no right-eye image.
    assert(!plan(1920, 2160, 1920, 2160, nullptr, p));
    assert(!plan(1920, 2160, 1920, 2160, &part, p));
    assert(!plan(3840, 2160, 0, 0, nullptr, p));
    // Rectangles outside one eye's view or empty: none either.
    const Rect across{1000, 0, 2500, 100}, empty{5, 5, 5, 9}, negative{-1, 0, 10, 10}, tall{0, 0, 10, 2161};
    assert(!plan(3840, 2160, 1920, 2160, &across, p) && !plan(3840, 2160, 1920, 2160, &empty, p));
    assert(!plan(3840, 2160, 1920, 2160, &negative, p) && !plan(3840, 2160, 1920, 2160, &tall, p));
    // The right eye never samples the grab itself; without a current twin no eye does.
    assert(sourceFor(0, true, true) == Source::Grab && sourceFor(1, true, true) == Source::Twin);
    for (unsigned eye = 0; eye < 2; ++eye) {
        assert(sourceFor(eye, true, false) == Source::Neutral);
        assert(sourceFor(eye, false, true) == Source::Neutral && sourceFor(eye, false, false) == Source::Neutral);
    }
    for (unsigned k = 0; k < 4; ++k) assert(sourceFor(1, k & 1, k & 2) != Source::Grab);
    std::puts("Screen grab checks passed");
}
