#pragma once
#include "arm_ik.hpp"

namespace ss2vr {
// Stock first-person configurations. Renovation adds separate arms to
// several otherwise bare weapons. Plasma's optional second mesh is an addon.
constexpr bool needsGripGlove(int id,int meshes) {
    switch(id) {
    case 0: case 3: case 5: case 13: return meshes==1;
    case 2: case 6: case 7: case 8: case 10: case 15: case 16: return true;
    default: return false;
    }
}
enum class BodySeat { Standing, Chair, Saddle };
struct LocalAvatar {
    Pose root;
    Vec3 wrist[2]{};
    Vec3 lean{},direction{0,0,-1};
    BodySeat seat=BodySeat::Standing;
    float crouch=0, stride=0, gait=0;
    unsigned hideHands=0;
};
// Targets are in Sam's model space (+Y up, -Z forward). The separate
// first-person instance never moves the simulation or the network avatar.
inline Vec3 avatarAnkle(const LocalAvatar &a,unsigned h) {
    const float side=h?1.f:-1.f;
    if(a.seat==BodySeat::Chair)return {side*.205f,.69f,-.62f};
    if(a.seat==BodySeat::Saddle)return {side*.38f,.52f,-.29f};
    return Vec3{side*.205f,.135f+a.crouch+.12f*a.gait*std::max(0.f,side*std::sin(a.stride)),.04f}
        + a.direction*(.28f*a.gait*side*std::cos(a.stride));
}
// Rotate about the waist, keeping the feet and seated pelvis independent
// of headset lean. Solve shoulders in this adjusted frame.
inline Matrix34 avatarSpine(const LocalAvatar &a,Vec3 waist,Vec3 neck) {
    const auto axis=neck-waist;
    const auto desired=axis+boundTranslation(a.lean,.24f);
    const float l=std::sqrt(dot(axis,axis)),r=std::sqrt(dot(desired,desired));
    if(!(l>.01f && r>.01f))return matrix(Pose{});
    return rotationAbout(rotationBetween(axis*(1/l),desired*(1/r)),waist);
}
inline bool avatarLimb(const LocalAvatar &a,const ArmPose &limb,unsigned h,bool leg,ArmDeltas &d) {
    const float side=h?1.f:-1.f;
    const Vec3 bend=leg ? Vec3{side*(a.seat==BodySeat::Saddle?.65f:.1f),0,-1}
                        : Vec3{side*.45f,-1,.38f};
    const Vec3 target=leg?avatarAnkle(a,h):a.wrist[h];
    if(!solveArm(limb,target,leg?&limb.hand:nullptr,d,&bend))return false;
    if(!leg) {
        // A real arm can reach farther than Sam's. Let the shoulder follow
        // partway, sharing a bounded correction across the elbow and cuff.
        const auto wrist=matrixApply(d.lower,matrixTranslation(limb.hand));
        const auto extra=boundTranslation(target-wrist,.16f);
        d.upper=affineMultiply(matrix(Pose{{},extra*.5f}),d.upper);
        d.lower=affineMultiply(matrix(Pose{{},extra}),d.lower);
        d.hand=d.lower;
    }
    return true;
}
}
