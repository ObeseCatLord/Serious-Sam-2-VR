#include "common/private_cockpit.hpp"
#include "common/gaze.hpp"
#include "common/flight_stick.hpp"
#include "common/cockpit.hpp"
#include "common/vehicle_hands.hpp"
#include "common/mod_rig.hpp"
#include <cassert>
#include <cmath>
#ifdef NDEBUG
#error Flight stick checks require active assertions
#endif
using namespace ss2vr;

namespace {
FlightStickSettings settings;
struct Rig {
    Input input{};
    uint32_t poses[2]{1, 1};
    FlightStickGrasp grasp;
    Rig() {
        input.session = input.reference = 1;
        input.headValid = 1;
        input.head = {{0, 0, 0, 1}, {0, 0, 0}};
        input.gripValid[0] = input.gripValid[1] = 1;
        input.grip[0] = {{0, 0, 0, 1}, {-.3f, -.5f, -.2f}};
        input.grip[1] = {{0, 0, 0, 1}, flightStickGrip(settings, {})};
        input.wheelAdmissionMask = 3;
        input.wheelInputEpoch[0] = input.wheelInputEpoch[1] = 1;
    }
    bool step(bool fresh = true, bool eligible = true, float dt = .011f) {
        if (fresh) { ++input.sequence; ++input.tickMs; }
        return grasp.update(settings, input, poses, Pose{{0, 0, 0, 1}, {}}, 0, 7, eligible, dt);
    }
};
bool near(float a, float b, float e = 1e-3f) { return std::abs(a - b) <= e; }

void geometry() {
    // Centred: the grip is straight above the pivot.
    const Vec3 g = flightStickGrip(settings, {});
    assert(near(g.x, settings.pivot.x) && near(g.y, settings.pivot.y + settings.length) && near(g.z, settings.pivot.z));
    // Forward tilt moves the grip away from the rider (-Z), sideways to +X.
    const Vec3 f = flightStickGrip(settings, {0, .3f});
    assert(f.z < settings.pivot.z - .05f && near(f.x, settings.pivot.x));
    const Vec3 r = flightStickGrip(settings, {.3f, 0});
    assert(r.x > settings.pivot.x + .05f && near(r.z, settings.pivot.z));
    // Pointing at a tilted grip recovers that tilt.
    const auto t = flightStickTiltToward(settings, flightStickGrip(settings, {.2f, 0}));
    assert(near(t.x, .2f) && near(t.y, 0));
    const auto u = flightStickTiltToward(settings, flightStickGrip(settings, {0, -.25f}));
    assert(near(u.x, 0) && near(u.y, -.25f));
}
void commandMapping() {
    const float limit = settings.throwDegrees * Pi / 180;
    auto c = flightStickCommand(settings, {0, 0});
    assert(c.x == 0 && c.y == 0);
    c = flightStickCommand(settings, {limit * .05f, -limit * .05f}); // Inside the dead zone.
    assert(c.x == 0 && c.y == 0);
    c = flightStickCommand(settings, {limit, -limit});
    assert(near(c.x, 1) && near(c.y, -1));
    c = flightStickCommand(settings, {limit * 2, 0}); // Clamped.
    assert(near(c.x, 1));
    c = flightStickCommand(settings, {limit * .54f, 0}); // Rescaled past the dead zone: (0.54-0.08)/0.92 = 0.5.
    assert(near(c.x, .5f));
    auto inverted = settings;
    inverted.invertPitch = true;
    assert(flightStickCommand(inverted, {0, limit}).y < 0);
    assert(flightStickCommand(settings, {NAN, 0}).x == 0);
}
void grabAndDeflect() {
    Rig r;
    assert(!r.step()); assert(!r.step()); // Key the stream; the open hand arms.
    r.input.buttons[1] = Wheel;
    assert(r.step() && r.grasp.holder == 1);
    assert(near(r.grasp.tilt.x, 0) && near(r.grasp.tilt.y, 0)); // Grabbing never jumps.
    // Push forward and right with the hand.
    r.input.grip[1].p = flightStickGrip(settings, {.15f, .2f});
    assert(r.step());
    assert(near(r.grasp.tilt.x, .15f, 2e-2f) && near(r.grasp.tilt.y, .2f, 2e-2f));
    const auto c = r.grasp.command(settings);
    assert(c.x > .3f && c.y > .4f);
    assert(r.step(false)); // A repeated sample changes nothing.
    // Release: the stick springs back over time and no longer commands.
    r.input.buttons[1] = 0;
    assert(!r.step());
    for (int i = 0; i < 40; ++i) r.step(true, true, .02f);
    assert(r.grasp.tilt.x == 0 && r.grasp.tilt.y == 0 && !r.grasp.active());
}
void admission() {
    Rig r;
    r.input.buttons[1] = Wheel; // Squeezed before the stick was there.
    assert(!r.step()); assert(!r.step());
    assert(!r.grasp.held());
    r.input.buttons[1] = 0; assert(!r.step());
    r.input.buttons[1] = Wheel; assert(r.step()); // Released and squeezed again: grabs.
    // Squeeze away from the grip does nothing until released.
    Rig far;
    far.step(); far.step();
    far.input.grip[1].p = {.4f, 0, -.5f};
    far.input.buttons[1] = Wheel;
    assert(!far.step());
    far.input.grip[1].p = flightStickGrip(settings, {});
    assert(!far.step()); // Still the same squeeze.
    // Ineligible (left the aircraft, menu open) drops the grasp.
    Rig gone;
    gone.step(); gone.step();
    gone.input.buttons[1] = Wheel;
    assert(gone.step());
    assert(!gone.step(true, false));
    assert(!gone.step()); // Must be released before grabbing again.
}
void handTransfer() {
    Rig r;
    r.step(); r.step();
    r.input.buttons[1] = Wheel;
    assert(r.step());
    r.input.grip[1].p = flightStickGrip(settings, {0, .2f});
    assert(r.step());
    // The left hand takes the stick where it is now; the right lets go: no jump.
    r.input.grip[0].p = flightStickGrip(settings, r.grasp.tilt);
    r.input.buttons[0] = Wheel;
    assert(r.step() && r.grasp.holder == 0);
    Pose contact{};
    assert(!r.grasp.contactPose(settings,1,contact));
    assert(r.grasp.contactPose(settings,0,contact));
    const float before = r.grasp.tilt.y;
    r.input.buttons[1] = 0;
    assert(r.step() && near(r.grasp.tilt.y, before, 1e-2f));
    r.input.grip[0].p = flightStickGrip(settings, {-.1f, .2f});
    assert(r.step() && r.grasp.tilt.x < -.05f);
}
void twist() {
    // Twisting the held grip about the vertical turns; the turn springs back on release.
    assert(near(flightStickTwistAngle(yaw(.3f)), .3f));
    assert(near(flightStickTwistAngle(multiply(yaw(-.2f), flightStickAxisAngle(Vec3{1, 0, 0}, .4f))), -.2f, 1e-2f));
    const float limit = settings.twistDegrees * Pi / 180;
    assert(flightStickTwistCommand(settings, 0) == 0);
    assert(near(flightStickTwistCommand(settings, -limit), 1));  // Clockwise (right) turns right.
    assert(near(flightStickTwistCommand(settings, limit * 2), -1));
    assert(flightStickTwistCommand(settings, limit * .05f) == 0); // Dead zone.
    Rig r;
    r.input.grip[1].q = yaw(.5f); // Any starting wrist angle is the neutral one.
    r.step(); r.step();
    r.input.buttons[1] = Wheel;
    assert(r.step() && near(r.grasp.twist, 0));
    r.input.grip[1].q = yaw(.5f - limit * .5f); // Twist right by half the range.
    assert(r.step() && near(r.grasp.twist, -limit * .5f, 1e-3f));
    assert(r.grasp.turnCommand(settings) > .4f && r.grasp.turnCommand(settings) < .5f);
    assert(near(r.grasp.tilt.x, 0, 1e-3f)); // A twist is not a sideways tilt (strafe).
    r.input.grip[1].q = yaw(.5f - limit * 3);
    assert(r.step() && near(r.grasp.twist, -limit, 1e-3f)); // Clamped.
    r.input.buttons[1] = 0;
    r.step(false); r.step(true, true, .1f); r.step(true, true, .1f); r.step(true, true, .1f);
    assert(r.grasp.twist == 0 && !r.grasp.active());
    // The drawn lever turns about its own shaft with the twist: the shaft stays put,
    // a point beside it (the grip's front, -Z) swings left for a left twist.
    for (const StickTilt t : {StickTilt{}, StickTilt{.2f, -.15f}}) {
        const Pose still = flightStickPose(settings, t), turned = flightStickPose(settings, t, .4f);
        const Vec3 up = rotate(still.q, Vec3{0, 1, 0}), upTurned = rotate(turned.q, Vec3{0, 1, 0});
        assert(near(up.x, upTurned.x, 1e-4f) && near(up.y, upTurned.y, 1e-4f) && near(up.z, upTurned.z, 1e-4f));
        const Vec3 front = rotate(still.q, Vec3{0, 0, -1}), frontTurned = rotate(turned.q, Vec3{0, 0, -1});
        assert(near(dot(front, frontTurned), std::cos(.4f), 1e-3f));
    }
    const Vec3 front = rotate(flightStickPose(settings, {}, .4f).q, Vec3{0, 0, -1});
    assert(near(front.x, -std::sin(.4f), 1e-3f)); // Left twist: the grip's front turns left (-X).
    assert(flightStickTwistAngle(flightStickPose(settings, {}, .3f).q) > .29f); // Same sense as the hand's twist.
}
void cockpitPlacement() {
    // Cockpits follow the seated anchor: a point in the cockpit frame lands at
    // anchor + rotation * (point + offset).
    CockpitSettings c;
    c.offset = {0, -.05f, .02f};
    const Pose anchor{yaw(Pi / 2), {10, 2, -3}};
    const Pose placed = cockpitPose(anchor, c);
    const Vec3 p = placed.p + rotate(placed.q, Vec3{0, 0, -1}); // One metre ahead in the cockpit.
    // Yaw +90 degrees turns -Z (ahead) to -X and the offset's +Z to +X.
    assert(near(p.x, 10 - 1 + .02f, 1e-3f) && near(p.y, 2 - .05f) && near(p.z, -3, 1e-3f));
    // Which cockpit for which ride class (Sam2Game vtable RVAs).
    assert(cockpitForClass(0x2b79b0) == CockpitKind::Aircraft);
    assert(cockpitForClass(0x2b7348) == CockpitKind::Aircraft);
    assert(cockpitForClass(0x2b8420) == CockpitKind::None); // Hovercraft character.
    assert(cockpitForClass(0x2a8558) == CockpitKind::None);  // Hoverbike keeps its own model.
    assert(cockpitForClass(0x2b9240) == CockpitKind::None);  // Rolling ball.
    assert(cockpitForClass(0) == CockpitKind::None);
    // The helicopter and the air fighter are told apart by the ride model's size
    // (Helicopter_Player is a ~35 m gunship; the air fighter a few metres).
    assert(cockpitStyleForLength(35) == CockpitStyle::Helicopter);
    assert(cockpitStyleForLength(35, 40) == CockpitStyle::Jet);
    assert(cockpitStyleForLength(6) == CockpitStyle::Jet);
    assert(cockpitStyleForLength(NAN) == CockpitStyle::Jet);
    // See-through window: a superellipse wider than tall, its extremes at the set angles.
    CockpitSettings window;
    window.seeThroughWidthDegrees = 90; window.seeThroughHeightDegrees = 45;
    const Vec3 right = seeThroughOutline(window, 0, 64), top = seeThroughOutline(window, 16, 64), left = seeThroughOutline(window, 32, 64);
    assert(near(right.x, SeeThroughDistance) && near(right.y, 0) && near(right.z, -SeeThroughDistance));
    assert(near(left.x, -SeeThroughDistance) && near(top.x, 0, 1e-3f) && near(top.y, SeeThroughDistance * std::tan(Pi / 8)));
    const Vec3 corner = seeThroughOutline(window, 8, 64); // 45 degrees on the ellipse.
    const float ellipse = (corner.x / right.x) * (corner.x / right.x) + (corner.y / top.y) * (corner.y / top.y);
    assert(near(ellipse, 1.f));
    window.seeThroughWidthDegrees = 1000;
    assert(std::isfinite(seeThroughOutline(window, 0, 64).x));
    SeeThroughToggle t;
    assert(!t.update(false, false, true));      // On foot: never.
    assert(t.update(false, true, true));        // Boarding with the option enabled.
    assert(t.update(false, true, true));
    assert(!t.update(true, true, true));        // A press toggles off...
    assert(!t.update(true, true, true));        // ...once while held.
    assert(!t.update(false, true, true));
    assert(t.update(true, true, true));         // Pressed again: on.
    assert(!t.update(false, false, true));      // Leaving.
    SeeThroughToggle held;
    assert(held.update(true, true, true));      // A press held while boarding does not toggle.
    assert(held.update(true, true, true));
    SeeThroughToggle off;
    assert(!off.update(false, true, false));    // Default off.
    assert(off.update(true, true, false));
    // The VR option changed in flight applies at once, and only once.
    assert(off.update(false, true, false));
    assert(off.update(false, true, true));
    assert(!off.update(true, true, true));      // The action still toggles it afterwards.
    assert(!off.update(false, true, true));
    assert(!off.update(false, true, false));
}
void vehicleHands() {
    // Trigger and grip only (no finger sensing): the poses of the earlier mapping.
    FingerSignals none;
    auto open = vehicleHandTarget(none, HandHold::None);
    assert(open.curl[Index] == 0 && open.curl[Middle] < .2f);
    FingerSignals grip; grip.squeeze = true;
    auto point = vehicleHandTarget(grip, HandHold::None); // Grip without trigger: pointing.
    assert(point.curl[Index] == 0 && point.curl[Middle] == 1 && point.curl[Thumb] > .5f);
    FingerSignals both = grip; both.trigger = 1;
    auto fist = vehicleHandTarget(both, HandHold::None);
    assert(fist.curl[Index] == 1 && fist.curl[Pinky] == 1);
    auto held = vehicleHandTarget(none, HandHold::Stick); // Holding the stick closes the hand.
    assert(held.curl[Index] > .4f && held.curl[Middle] > .5f);
    FingerSignals bad; bad.trigger = NAN;
    assert(vehicleHandTarget(bad, HandHold::None).curl[Index] == 0);
    FingerCurl c;
    c = vehicleHandStep(c, fist, .05f); // Half way in 50 ms.
    assert(near(c.curl[Index], .5f));
    c = vehicleHandStep(c, fist, .05f);
    assert(near(c.curl[Index], 1));
    c = vehicleHandStep(c, open, 1); // Large steps are bounded to 0.1 s.
    assert(near(c.curl[Index], 0));
}
void rig() {
    // Root, a knuckle bending about +X at (0,0,-.1), and its child joint.
    const ModBone bones[] = {{-1, 0, 0, 0, 0, 0, 0, FingerCount, 0},
                             {0, 0, 0, -.1f, 1, 0, 0, Index, Pi / 2},
                             {1, 0, 0, -.14f, 1, 0, 0, Index, Pi / 2}};
    Pose poses[3];
    FingerCurl c;
    assert(modRigPoses(bones, 3, c, poses));
    for (auto &p : poses) assert(near(p.q.w, 1) && near(p.p.x, 0) && near(p.p.z, 0));
    c.curl[Index] = 1; // Each joint bends 90 degrees.
    assert(modRigPoses(bones, 3, c, poses));
    // A fingertip at (0,0,-.18): first joint folds it to below the knuckle, the second folds it back.
    const Vec3 tip{0, 0, -.18f};
    const Vec3 once = poses[1].p + rotate(poses[1].q, tip);
    assert(near(once.z, -.1f) && near(once.y, .08f)); // Rotated about +X: -Z goes to +Y.
    const Vec3 twice = poses[2].p + rotate(poses[2].q, tip);
    assert(near(twice.y, .04f) && near(twice.z, -.1f + .04f));
    const Vec3 pivot = poses[1].p + rotate(poses[1].q, Vec3{0, 0, -.1f});
    assert(near(pivot.z, -.1f) && near(pivot.y, 0)); // The knuckle stays put.
    const ModBone bad[] = {{1, 0, 0, 0, 1, 0, 0, Index, 1}}; // Parent after child.
    Pose one[1];
    assert(!modRigPoses(bad, 1, c, one) && near(one[0].q.w, 1));
}
} // namespace

int main() {
    for(unsigned h=0;h<2;++h) {
        FlightStickGrasp g;
        g.holder=int(h);g.hands[h].held=true;g.tilt={.24f,-.3f};g.twist=.49f;
        Pose contact{};
        assert(g.contactPose(settings,h,contact));
        Pose glove=gloveOnControl(contact,HandHold::Stick,h);
        Pose lever=flightStickPose(settings,g.tilt,g.twist);
        Vec3 delta=glove.p+rotate(glove.q,gloveContact(HandHold::Stick,h))-
            (lever.p+rotate(lever.q,Vec3{0,settings.length,0}));
        assert(dot(delta,delta)<1e-9f);
        Vec3 facing=rotate(glove.q,{0,0,-1})-rotate(lever.q,{0,0,-1});
        assert(dot(facing,facing)<1e-9f);
        g.hands[h].held=false;
        assert(!g.contactPose(settings,h,contact));
    }
    assert(!rideImpact({}, {}, .02f));
    assert(!rideImpact({0,0,20}, {0,0,20}, .02f));
    assert(!rideImpact({0,0,20}, {2,0,19.9f}, .02f));
    assert(!rideImpact({0,0,20}, {0,0,25}, .02f));
    assert(rideImpact({0,-10,0}, {}, .02f));
    assert(rideImpact({0,0,15}, {0,0,-5}, .03f));
    AircraftFireCue cue;
    assert(!cue.sample(1,6,-1,0));
    assert(!cue.sample(1,6,-1,0));
    assert(cue.sample(1,5,-1,0));
    assert(!cue.sample(1,4,-1,1)); // Native event already pulsed.
    assert(!cue.sample(1,6,2,1));  // Reload.
    assert(cue.sample(1,6,1,1));
    assert(!cue.sample(2,1,0,1));  // Different ride.
    assert(!cue.sample(0,-1,-1,1));

    {
        FlightStickSettings f;
        const float down=advanceFighterPitch(f,0,1,0,.05f);
        assert(down<0 && down==advanceFighterPitch(f,0,0,1,.05f));
        assert(-down==advanceFighterPitch(f,0,-1,0,.05f));
        assert(-down==advanceFighterPitch(f,0,0,-1,.05f));
        assert(advanceFighterPitch(f,down,0,.1f,.05f)==down);
        assert(advanceFighterPitch(f,1.39f,-1,0,.1f)==1.4f);
        assert(advanceFighterPitch(f,0,NAN,NAN,.1f)==0);
        InstrumentValues v; v.health=25; v.maxHealth=50;
        char lines[4][24]{};
        assert(instrumentLines(v,1,3,lines)==1 && std::string(lines[0])=="HULL 50%");
        assert(gazeAimDirection({0,0,0,1},{.2f,0,-.98f},true).x>0);
        assert(gazeAimDirection({0,0,0,1},{.2f,0,-.98f},false).x==0);
    }
    geometry();
    commandMapping();
    grabAndDeflect();
    admission();
    handTransfer();
    twist();
    cockpitPlacement();
    vehicleHands();
    rig();
    return 0;
}
