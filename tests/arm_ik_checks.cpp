#include "common/reload_pose.hpp"
#include "common/local_avatar.hpp"
#include "common/arm_ik.hpp"
#include "common/remote_avatar.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
using namespace ss2vr;
static bool near(Vec3 a, Vec3 b, float e = 1e-3f) {
    return std::abs(a.x - b.x) < e && std::abs(a.y - b.y) < e && std::abs(a.z - b.z) < e;
}
static float len(Vec3 v) { return std::sqrt(dot(v, v)); }
int main() {
    // Both hands follow the controller. Only the cylinder keeps the local excursion.
    for(float side:{-1.f,1.f})for(int step=0;step<=60;++step) {
        float t=step/60.f;
        auto controller=matrix(Pose{yaw(.9f+t),{1,t,3}});
        for(int r=0;r<3;++r)controller.m[4*r]*=side;
        const auto swing=matrix(Pose{yaw(2*Pi*t),{t,.4f,-.3f}});
        const auto hand=matrix(Pose{yaw(-t),{.2f,t,.1f}});
        const auto open=matrix(Pose{{},{-.05f*std::sin(Pi*t),0,0}});
        const auto drum=affineMultiply(swing,open);
        Matrix34 inv{},out{};
        assert(affineInverse(swing,inv));
        assert(reloadSkin(affineMultiply(controller,hand),hand,matrix(Pose{}),out));
        for(int i=0;i<12;++i)assert(std::abs(out.m[i]-controller.m[i])<1e-5f);
        assert(reloadSkin(affineMultiply(controller,drum),drum,affineMultiply(inv,drum),out));
        auto expected=affineMultiply(controller,open);
        for(int i=0;i<12;++i)assert(std::abs(out.m[i]-expected.m[i])<1e-5f);
        assert(!reloadSkin(controller,Matrix34{},open,out));
    }
    // Standard mode never adds a second glove to an authored grip.
    for(int id:{1,4,9,11,12,14,-1})assert(!needsGripGlove(id,1));
    for(int id:{0,3,5,13})assert(needsGripGlove(id,1) && !needsGripGlove(id,2));
    for(int id:{2,6,7,8,10,15,16})assert(needsGripGlove(id,1));
    assert(needsGripGlove(8,2)); // Plasma addon.
    for(unsigned h=0;h<2;++h) {
        const float side=h?1.f:-1.f;
        auto joint=[&](float x,float y,float z){return matrix(Pose{{},{side*x,y,z}});};
        ArmPose leg{joint(.13f,1.18f,.01f),joint(.19f,.66f,.02f),joint(.24f,.12f,.04f)};
        ArmPose armRig{joint(.23f,1.76f,.09f),joint(.43f,1.56f,.12f),joint(.66f,1.35f,.13f)};
        for(auto seat:{BodySeat::Standing,BodySeat::Chair,BodySeat::Saddle}) {
            LocalAvatar a;
            a.seat=seat;
            a.wrist[h]={side*.21f,1.49f,-.33f};
            ArmDeltas d;
            assert(avatarLimb(a,armRig,h,false,d));
            assert(near(matrixApply(d.lower,matrixTranslation(armRig.hand)),a.wrist[h]));
            assert(avatarLimb(a,leg,h,true,d));
            auto knee=matrixApply(d.upper,matrixTranslation(leg.lower));
            auto foot=matrixApply(d.lower,matrixTranslation(leg.hand));
            assert(near(foot,avatarAnkle(a,h)));
            if(seat!=BodySeat::Standing)assert(knee.z<-.30f && knee.y>foot.y);
            a.lean={.15f,0,-.1f};
            Vec3 waist{0,1.3f,0},neck{0,1.8f,0};
            auto spine=avatarSpine(a,waist,neck);
            assert(near(matrixApply(spine,waist),waist));
            assert(matrixApply(spine,neck).x>.1f && matrixApply(spine,neck).z<-.05f);
        }
    }

    // A right arm hanging down from a shoulder at (0.2, 1.4, 0): upper arm 0.28 m,
    // forearm 0.26 m, elbow bent slightly backward (+Z).
    const Vec3 s{.2f, 1.4f, 0}, e{.2f, 1.12f, .02f}, w{.2f, .86f, -.02f};
    ArmPose arm{matrix(Pose{{0, 0, 0, 1}, s}), matrix(Pose{{0, 0, 0, 1}, e}), matrix(Pose{{0, 0, 0, 1}, w})};
    const float a = len(e - s), b = len(w - e);
    // Reach forward to (0.2, 1.3, -0.4).
    const Vec3 target{.2f, 1.3f, -.4f};
    ArmDeltas d;
    assert(solveArm(arm, target, nullptr, d));
    const Vec3 elbow = matrixApply(d.upper, e), wrist = matrixApply(d.lower, w);
    assert(near(wrist, target));
    assert(std::abs(len(elbow - s) - a) < 1e-3f && std::abs(len(wrist - elbow) - b) < 1e-3f); // Rigid bones.
    assert(near(matrixApply(d.upper, s), s) && near(matrixApply(d.lower, e), elbow)); // The forearm turns about the moved elbow.
    assert(near(matrixApply(d.hand, w), target));
    // Elbow stays on the bend side (the animation bent it toward +Z).
    const Vec3 dir = (target - s) * (1 / len(target - s));
    const Vec3 offAxis = (elbow - s) - dir * dot(dir, elbow - s);
    assert(offAxis.z > 0 || offAxis.y < 0);
    // Out of reach: the arm straightens toward the target.
    const Vec3 far{.2f, 1.4f, -2};
    assert(solveArm(arm, far, nullptr, d));
    const Vec3 stretched = matrixApply(d.lower, w);
    assert(std::abs(len(stretched - s) - (a + b)) < 2e-3f && stretched.z < -.5f);
    // Hand orientation: the hand frame ends at the target rotation, at the wrist.
    const Matrix34 handTarget = matrix(Pose{normalize(Quat{.3f, 0, 0, .95f}), {}});
    assert(solveArm(arm, target, &handTarget, d));
    const Matrix34 posed = affineMultiply(d.hand, arm.hand);
    for (unsigned i : {0u, 1u, 2u, 4u, 5u, 6u, 8u, 9u, 10u}) assert(std::abs(posed.m[i] - handTarget.m[i]) < 1e-3f);
    assert(near(matrixTranslation(posed), target));
    // A straight arm hanging down reaching straight down: the bend plane falls
    // back to a direction across the arm; the bones stay rigid, the wrist reaches.
    {
        const Vec3 se{.2f, 1.12f, 0}, sw{.2f, .86f, 0};
        ArmPose straight{matrix(Pose{{0, 0, 0, 1}, s}), matrix(Pose{{0, 0, 0, 1}, se}), matrix(Pose{{0, 0, 0, 1}, sw})};
        const Vec3 below{.2f, 1.f, 0};
        assert(solveArm(straight, below, nullptr, d));
        const Vec3 bentElbow = matrixApply(d.upper, se), reached = matrixApply(d.lower, sw);
        assert(near(reached, below) && std::abs(len(bentElbow - s) - .28f) < 1e-3f &&
               std::abs(len(reached - bentElbow) - .26f) < 1e-3f);
        // Straight up at full reach needs half a turn of the upper arm, which
        // rotationBetween does not make: refused (bones stay native), not detached.
        assert(!solveArm(straight, {.2f, 1.94f, 0}, nullptr, d));
    }
    // Degenerate input is refused.
    ArmPose folded = arm;
    folded.lower = folded.upper;
    assert(!solveArm(folded, target, nullptr, d));
    assert(!solveArm(arm, {NAN, 0, 0}, nullptr, d));
    {
        // A remote player 40 cm from their calibrated spot, looking 120 degrees
        // to the side: the head stays on the neck and turns at most 75 degrees;
        // the hands keep their place relative to the real head, within reach.
        AvatarPose tracked{{yaw(120 * Pi / 180), {.4f, .05f, -.2f}},
                           {{{}, {.2f, -.5f, -.6f}}, {{}, {.4f + 2, 0, -.2f}}}};
        const auto rooted = rootAvatarAtHead(tracked);
        assert(near(rooted.head.p, {}) && std::abs(2 * std::acos(rooted.head.q.w) - 75 * Pi / 180) < 1e-3f);
        assert(near(rooted.grip[0].p, {-.2f, -.55f, -.4f}) && std::abs(len(rooted.grip[1].p) - AvatarReachMeters) < 1e-4f);
        AvatarPose small{{yaw(.3f), {}}, {}};
        assert(std::abs(rootAvatarAtHead(small).head.q.y - yaw(.3f).y) < 1e-6f);
        // Smoothing: a held 20 Hz step is approached over frames, a jump snaps.
        AvatarSmoother smoother;
        AvatarPose a{}, b{};
        b.grip[0].p = {.1f, 0, 0};
        smoother.step(a, 7, 1, 1, 1, 10.0);
        const float x1 = smoother.step(b, 7, 1, 1, 1, 10.011).grip[0].p.x;
        assert(x1 > 0 && x1 < .1f);
        const float x2 = smoother.step(b, 7, 1, 1, 1, 10.1).grip[0].p.x;
        assert(x2 > x1 && x2 <= .1f);
        b.grip[0].p = {2, 0, 0};
        assert(smoother.step(b, 7, 1, 1, 1, 10.111).grip[0].p.x == 2);
        // A new incarnation or a gap restarts at the target.
        b.grip[0].p = {0, 1, 0};
        assert(smoother.step(b, 7, 1, 2, 1, 10.122).grip[0].p.y == 1);
        b.grip[0].p = {0, 1.2f, 0};
        assert(smoother.step(b, 7, 1, 2, 1, 11.0).grip[0].p.y == 1.2f);
    }
    std::puts("Arm IK checks passed");
}
