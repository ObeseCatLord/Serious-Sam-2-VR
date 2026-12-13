#include "common/wrist_panel.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
using namespace ss2vr;
using namespace ss2vr::wrist_panel;
static bool near(Vec3 a, Vec3 b, float e = 1e-4f) {
    return std::fabs(a.x - b.x) < e && std::fabs(a.y - b.y) < e && std::fabs(a.z - b.z) < e;
}
int main() {
    // The left watch from an untransformed aim pose: text along -Z (toward the
    // hand), its top toward -X, the face up (+Y) tilted 35 degrees.
    const Pose aim{{0, 0, 0, 1}, {0, 0, 0}};
    const Pose left = watchPose(aim, 0, .2f);
    assert(near(left.p, {0, .035f, .2f}));
    const Vec3 x = rotate(left.q, {1, 0, 0}), y = rotate(left.q, {0, 1, 0}), n = rotate(left.q, {0, 0, 1});
    assert(near(x, {0, 0, -1}));
    const float c = std::cos(Pi * 35 / 180), s = std::sin(Pi * 35 / 180);
    // Tilting about the text axis turns the top edge and the normal together.
    assert(std::fabs(dot(n, {0, 1, 0}) - c) < 1e-4f && std::fabs(std::fabs(dot(n, {1, 0, 0})) - s) < 1e-4f);
    assert(std::fabs(dot(y, {-1, 0, 0}) - c) < 1e-4f);
    // The right watch mirrors it: text along +Z.
    const Pose right = watchPose(aim, 1, .11f);
    assert(near(rotate(right.q, {1, 0, 0}), {0, 0, 1}));
    assert(std::fabs(dot(rotate(right.q, {0, 0, 1}), {0, 1, 0}) - c) < 1e-4f);
    // A turned controller turns the watch with it.
    const Quat turn{0, std::sin(Pi / 4), 0, std::cos(Pi / 4)}; // 90 degrees about +Y.
    const Pose turned = watchPose({turn, {1, 2, 3}}, 0, .1f);
    assert(near(turned.p, Vec3{1, 2, 3} + rotate(turn, {0, .035f, .1f})));
    assert(near(rotate(turned.q, {1, 0, 0}), rotate(turn, {0, 0, -1})));

    // The panel starts past the native face toward the elbow, and both offsets move it.
    const float edge = panelEdge(.31f, 0, 0);
    assert(edge > WatchAlong + .05f && edge < .2f);
    assert(std::fabs(panelEdge(.31f, .03f, 0) - edge - .03f) < 1e-6f);
    assert(std::fabs(panelEdge(.31f, 0, -.02f) - edge + .02f) < 1e-6f);
    assert(panelEdge(.5f, 0, 0) > edge);

    // Fade: hidden edge-on or turned away, full when the face looks at the eyes.
    assert(watchFade(-1) == 0 && watchFade(0) == 0 && watchFade(FadeStart) == 0);
    assert(watchFade(1) == 1 && watchFade(FadeFull) == 1);
    const float mid = watchFade(.5f * (FadeStart + FadeFull));
    assert(mid > .45f && mid < .55f);
    assert(watchFade(.6f) < watchFade(.7f));
    // Facing: a head straight along the normal faces fully, one in the plane not at all.
    assert(std::fabs(facing(left, left.p + n * .4f) - 1) < 1e-4f);
    assert(std::fabs(facing(left, left.p + x * .4f)) < 1e-4f);
    assert(facing(left, left.p) == 0);
    // Aiming hides it: full while reading across the body, gone pointing away.
    assert(aimFade(-.5f) == 1 && aimFade(0) == 1 && aimFade(AimFadeStart) == 1);
    assert(aimFade(AimHidden) == 0 && aimFade(.8f) == 0);
    assert(aimFade(.4f) > 0 && aimFade(.4f) < 1);
    assert(std::fabs(pointing(aim, {0, 0, 1}) - 1) < 1e-4f);  // Head behind: pointing away from it.
    assert(std::fabs(pointing(aim, {1, 0, 0})) < 1e-4f);      // Across the body.
    assert(std::fabs(pointing(aim, {0, 0, -1}) + 1) < 1e-4f); // Pointing at the head.
    assert(fadeRgba(0x112233ffu, .5f) == 0x11223380u && fadeRgba(0x112233ffu, 0) == 0x11223300u);
    assert(fadeArgb(0xff112233u, 1) == 0xff112233u && fadeArgb(0xa0112233u, 0) == 0x00112233u);
    assert(fadeRgba(0x112233ffu, 2) == 0x112233ffu);

    // Microphone states.
    assert(micState(0, true, true, true, true) == Mic::Off);
    assert(micState(1, false, false, false, false) == Mic::Idle);
    assert(micState(2, false, false, true, false) == Mic::Idle);
    assert(micState(1, true, false, false, false) == Mic::Unavailable);
    assert(micState(1, true, true, false, false) == Mic::Open);
    assert(micState(1, true, true, false, true) == Mic::Sending);
    assert(micState(2, true, true, false, false) == Mic::Ready);
    assert(micState(2, true, true, true, false) == Mic::Armed);
    assert(micState(2, true, true, true, true) == Mic::Sending);
    for (int m = 0; m <= int(Mic::Sending); ++m) {
        const char *label = micLabel(Mic(m));
        assert(label && label[0] && std::strlen(label) < 16);
    }
    std::puts("wrist panel checks passed");
}
