#include "common/gaze.hpp"
#include <cassert>
#include <cmath>
#ifdef NDEBUG
#error Gaze checks require active assertions
#endif
using namespace ss2vr;

namespace {
bool near(Vec3 a, Vec3 b, float e = 1e-3f) {
    return std::abs(a.x - b.x) <= e && std::abs(a.y - b.y) <= e && std::abs(a.z - b.z) <= e;
}
Vec3 look(float yawRadians, float pitchRadians) { // -Z forward, yaw left positive.
    return {-std::sin(yawRadians) * std::cos(pitchRadians), std::sin(pitchRadians), -std::cos(yawRadians) * std::cos(pitchRadians)};
}
void plausibility() {
    const Quat head = yaw(1.0f); // Head turned ~57 degrees left.
    assert(gazePlausible(look(1.2f, 0), head));   // 11 degrees off the head: fine.
    assert(!gazePlausible(look(0, 0), head));     // World forward is 57 degrees off: no eye looks there.
    assert(!gazePlausible(Vec3{NAN, 0, -1}, head));
    assert(!gazePlausible(Vec3{0, 0, 0}, head));
}
void judge() {
    // A runtime that reports world gaze: accepted as is, never switched.
    GazeJudge world;
    Vec3 out;
    for (int i = 0; i < 100; ++i) {
        const Quat head = yaw(.02f * i);
        assert(world.judge(look(.02f * i + .1f, -.05f), head, out) == GazeReading::World);
    }
    assert(!world.headRelative && near(out, look(.02f * 99 + .1f, -.05f)));
    // A runtime that reports head-relative gaze in the world space: while the head looks
    // ahead both readings agree; turned, only the head-relative one is plausible, and
    // after enough such samples the judge reads it so.
    GazeJudge streamed;
    const Quat turned = yaw(1.2f);
    const Vec3 eyes = look(.15f, 0); // 9 degrees left of the head, as the runtime gives it.
    unsigned rejected = 0;
    for (unsigned i = 0; i < GazeJudge::Switch; ++i)
        if (streamed.judge(eyes, turned, out) == GazeReading::Rejected) ++rejected;
    assert(rejected == GazeJudge::Switch - 1 && streamed.headRelative);
    assert(streamed.judge(eyes, turned, out) == GazeReading::HeadRelative);
    assert(near(out, look(1.35f, 0)));
    // Facing ahead, its samples are plausible either way and change nothing.
    for (int i = 0; i < 100; ++i) assert(streamed.judge(eyes, yaw(0), out) == GazeReading::HeadRelative);
    assert(streamed.headRelative);
    // Garbage is rejected and is not evidence.
    GazeJudge g;
    assert(g.judge(Vec3{NAN, 0, -1}, yaw(0), out) == GazeReading::Rejected && g.evidence == 0);
    // Both implausible (a gaze behind the head): rejected, no switch.
    for (unsigned i = 0; i < 100; ++i) assert(g.judge(Vec3{0, 0, 1}, yaw(0), out) == GazeReading::Rejected);
    assert(!g.headRelative);
}
void aim() {
    const Quat head = yaw(.5f);
    assert(near(gazeAimDirection(head, look(.7f, .1f), true), look(.7f, .1f)));
    assert(near(gazeAimDirection(head, look(.7f, .1f), false), look(.5f, 0)));   // No gaze: the head aims.
    assert(near(gazeAimDirection(head, look(-1.f, 0), true), look(.5f, 0)));     // Implausible gaze: the head.
    assert(near(gazeAimDirection(head, look(.6f, 0) * 3, true), look(.6f, 0)));  // Unit length.
}
void gate() {
    GazeGate g;
    for (uint64_t t = 1000; t < 60000; t += 11) assert(!g.update(false, t)); // Offered, never delivered: stays off.
    assert(!g.update(true, 60000) && !g.update(false, 60011));               // A stray sample.
    for (uint64_t t = 61000; t < 61500; t += 10) assert(!g.update(true, t));
    assert(g.update(true, 61500));
    for (uint64_t t = 61510; t <= 64500; t += 10) assert(g.update(false, t)); // Blinks and short losses.
    assert(!g.update(false, 64511));
    assert(!g.update(true, 64520) && !g.update(true, 64530));                // It has to last again.
    for (uint64_t t = 64540; t < 65020; t += 10) assert(!g.update(true, t));
    assert(g.update(true, 65020));
}
} // namespace

int main() {
    gate();
    plausibility();
    judge();
    aim();
}
