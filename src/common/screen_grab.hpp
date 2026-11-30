#pragma once
// Engine screen grabs under single-pass stereo. The engine copies its back
// buffer into textures that later draws sample by screen position (the water's
// image of what lies under it, heat haze, glass): the whole screen, or only
// the screen rectangle of the object that will sample it. During the pass the
// back buffer is the double-wide target with the left eye in its left half, so
// a copy as the engine asks for it holds the left eye's image; the right eye
// needs the same rectangle of its own half in a twin texture. A grab whose
// twin does not hold the right eye's image of the same copy must not be shown
// to the right eye at all (it would be the left eye's view, fixed to the head).
namespace ss2vr::screen_grab {
struct Rect { long left = 0, top = 0, right = 0, bottom = 0; };
struct Plan { Rect left, right; };
// The source rectangles of one engine copy for each eye, or false when the copy
// is not one eye's image of the wide target (then the grab has no right-eye image).
inline bool plan(unsigned sourceWidth, unsigned sourceHeight, unsigned eyeWidth, unsigned eyeHeight, const Rect *asked, Plan &out) noexcept {
    if (!eyeWidth || !eyeHeight || sourceWidth != 2 * eyeWidth || sourceHeight != eyeHeight) return false;
    const long w = long(eyeWidth), h = long(eyeHeight);
    Rect r{0, 0, w, h};
    if (asked) {
        r = *asked;
        if (r.left < 0 || r.top < 0 || r.right > w || r.bottom > h || r.left >= r.right || r.top >= r.bottom) return false;
    }
    out.left = r;
    out.right = Rect{r.left + w, r.top, r.right + w, r.bottom};
    return true;
}
// What a draw sampling a grab binds for an eye.
enum class Source { Grab, Twin, Neutral };
// `current`: the twin was filled by the grab's latest copy (and nothing has
// written the grab since). Without that neither eye shows the grab: one eye
// with the image and one without would not fuse.
constexpr Source sourceFor(unsigned eye, bool hasTwin, bool current) noexcept {
    return !(hasTwin && current) ? Source::Neutral : eye ? Source::Twin : Source::Grab;
}
}
