// The vehicle hands' finger mapping (common/vehicle_hands.hpp), tracked-joint curl and two-bone
// skinning (common/mod_rig.hpp), and the shipped hand mesh's rig (game/mod_meshes_data.hpp).
#include "common/mod_rig.hpp"
#include "common/vehicle_hands.hpp"
#include "game/glove_fit.hpp"
#include <cassert>
#include <cmath>
#ifdef NDEBUG
#error Vehicle hand checks require active assertions
#endif
using namespace ss2vr;

namespace {
bool near(float a, float b, float e = 1e-3f) { return std::abs(a - b) <= e; }

void touchPoses() {
    // Index controller style: grip curl, thumb and trigger touch sensing.
    FingerSignals s;
    s.squeezeKnown = s.thumbKnown = s.triggerKnown = true;
    // Open: nothing touched, grip open.
    auto open = vehicleHandTarget(s, HandHold::None);
    assert(open.curl[Index] == 0 && open.curl[Middle] < .2f && open.curl[Thumb] < .2f);
    // Point: grip closed, thumb on the buttons, finger off the trigger.
    s.squeezeValue = 1; s.thumbTouch = true;
    auto point = vehicleHandTarget(s, HandHold::None);
    assert(point.curl[Index] == 0 && point.curl[Middle] == 1 && point.curl[Thumb] > .5f);
    // Resting on the trigger curls the index part way.
    s.triggerTouch = true;
    assert(near(vehicleHandTarget(s, HandHold::None).curl[Index], .4f));
    // Fist: trigger pulled.
    s.trigger = 1;
    auto fist = vehicleHandTarget(s, HandHold::None);
    assert(fist.curl[Index] == 1 && fist.curl[Pinky] == 1 && fist.curl[Thumb] > .5f);
    // Thumbs-up: thumb lifted off with the hand closed.
    s.thumbTouch = false;
    auto up = vehicleHandTarget(s, HandHold::None);
    assert(up.curl[Thumb] == ThumbUpCurl && up.curl[Middle] == 1);
    // Analog grip: half closed.
    s.squeezeValue = .5f; s.trigger = 0; s.triggerTouch = false;
    auto half = vehicleHandTarget(s, HandHold::None);
    assert(half.curl[Middle] > .5f && half.curl[Middle] < .6f);
}

void trackedAndHeld() {
    FingerSignals s;
    s.tracked = true;
    for (unsigned f = 0; f < FingerCount; ++f) s.curl[f] = .1f * float(f + 1);
    s.curl[Thumb] = -2; // A straight thumb (clamped) stands up; a closed one folds.
    auto t = vehicleHandTarget(s, HandHold::None);
    assert(t.curl[Thumb] == ThumbUpCurl && near(t.curl[Pinky], .5f) && near(t.curl[Index], .2f));
    s.curl[Thumb] = 1;
    assert(near(vehicleHandTarget(s, HandHold::None).curl[Thumb], 1));
    s.curl[Ring] = NAN; // A bad sample falls back to the buttons (open).
    assert(vehicleHandTarget(s, HandHold::None).curl[Ring] < .2f);
    // Holding overrides tracking: the stick's trigger moves the index.
    auto stick = vehicleHandTarget(s, HandHold::Stick);
    s.trigger = 1;
    assert(vehicleHandTarget(s, HandHold::Stick).curl[Index] > stick.curl[Index]);
    auto wheel = vehicleHandTarget(s, HandHold::Wheel);
    for (float c : wheel.curl) assert(c > .3f && c < 1);
}

void signalsFromInput() {
    Input in{};
    in.trigger[1] = .3f;
    in.buttons[1] = Wheel;
    in.squeezeValue[1] = .7f;
    in.squeezeValueActiveMask = 2;
    in.fingerTouchActive[1] = ThumbTouch | TriggerTouch;
    in.fingerTouch[1] = TriggerTouch;
    in.fingerCurlValidMask = 2;
    in.fingerCurl[1][Middle] = .6f;
    auto s = fingerSignals(in, 1, true);
    assert(s.squeeze && s.squeezeKnown && near(s.squeezeValue, .7f) && s.thumbKnown && !s.thumbTouch);
    assert(s.triggerKnown && s.triggerTouch && s.tracked && near(s.curl[Middle], .6f));
    auto left = fingerSignals(in, 0, true);
    assert(!left.squeezeKnown && !left.thumbKnown && !left.tracked);
    auto off = fingerSignals(in, 1, false); // FingerTracking=0: trigger and grip only.
    assert(off.squeeze && !off.squeezeKnown && !off.thumbKnown && !off.tracked);
}

void jointCurl() {
    // XR_EXT_hand_tracking order: palm, wrist, thumb 2..5, index 6..10, middle, ring, little.
    Vec3 j[26]{};
    for (unsigned f = 0; f < 4; ++f)
        for (unsigned k = 0; k < 5; ++k) j[6 + f * 5 + k] = {float(f) * .02f, 0, -.03f * float(k)}; // Straight.
    for (unsigned k = 0; k < 4; ++k) j[2 + k] = {-.03f, 0, -.03f * float(k)};
    auto straight = fingerCurlFromJoints(j);
    for (float c : straight.curl) assert(near(c, 0));
    // Index bent 90 degrees at each of its three joints.
    j[6] = {0, 0, 0}; j[7] = {0, 0, -.04f}; j[8] = {0, -.03f, -.04f}; j[9] = {0, -.03f, -.01f}; j[10] = {0, 0, -.01f};
    auto bent = fingerCurlFromJoints(j);
    assert(bent.curl[Index] > .99f && near(bent.curl[Middle], 0));
}

void skinning() {
    const Pose bones[3]{{}, {{0, 0, 0, 1}, {0, 0, 0}}, {{0, std::sin(Pi / 4), 0, std::cos(Pi / 4)}, {0, 0, 0}}}; // Bone 2: 90 deg about Y.
    // Older meshes: a plain bone index is rigid.
    Vec3 p{1, 0, 0}, n{1, 0, 0};
    modSkinApply(bones, 3, 2, false, p, n);
    assert(near(p.x, 0) && near(p.z, -1) && near(n.z, -1));
    // Half and half between bone 1 (rest) and bone 2.
    p = {1, 0, 0}; n = {1, 0, 0};
    const uint32_t packed = modSkinPack(1, 2, 128);
    const auto s = modSkinUnpack(packed);
    assert(s.bone0 == 1 && s.bone1 == 2 && near(s.weight0, 128 / 255.f));
    modSkinApply(bones, 3, packed, false, p, n);
    assert(near(p.x, .502f, .01f) && near(p.z, -.498f, .01f) && near(std::sqrt(dot(n, n)), 1));
    // Mirrored: the joint reflects across X.
    p = {-1, 0, 0}; n = {-1, 0, 0};
    modSkinApply(bones, 3, 2, true, p, n);
    assert(near(p.x, 0) && near(p.z, -1));
    // Bones outside the rig stay at rest; no bones at all changes nothing.
    p = {1, 2, 3};
    modSkinApply(bones, 3, modSkinPack(7, 9, 100), false, p, n);
    assert(near(p.x, 1) && near(p.y, 2) && near(p.z, 3));
    modSkinApply(nullptr, 0, 5, false, p, n);
    assert(near(p.x, 1));
}

void shippedHand() {
    using game::HandRight;
    assert(HandRight.vertexCount && HandRight.vertexCount % 3 == 0 && HandRight.boneCount == 17 && HandRight.partCount == 1);
    // Every bone's parent comes first; every finger has three bones.
    unsigned perFinger[FingerCount + 1]{};
    for (uint32_t i = 0; i < HandRight.boneCount; ++i) {
        const auto &b = HandRight.bones[i];
        assert(b.parent < int32_t(i));
        perFinger[std::min<uint32_t>(b.finger, FingerCount)]++;
    }
    for (unsigned f = 0; f < FingerCount; ++f) assert(perFinger[f] == 3);
    // Every vertex's bones exist; UVs address the texture.
    for (uint32_t i = 0; i < HandRight.vertexCount; ++i) {
        const auto &v = HandRight.vertices[i];
        const auto s = modSkinUnpack(v.bone);
        assert(s.bone0 < HandRight.boneCount && s.bone1 < HandRight.boneCount);
        assert(v.u >= -.01f && v.u <= 1.01f && v.v >= -.01f && v.v <= 1.01f);
    }
    // Each individual tracked digit must deform both mirrored gloves.
    for (unsigned finger=0; finger<FingerCount; ++finger) {
        FingerCurl curl{};
        curl.curl[finger]=1;
        Pose poses[17];
        assert(modRigPoses(HandRight.bones,HandRight.boneCount,curl,poses));
        bool moved=false;
        for (uint32_t i=0;i<HandRight.vertexCount;++i) {
            const auto &v=HandRight.vertices[i];
            Vec3 r{v.x,v.y,v.z}, l{-v.x,v.y,v.z};
            Vec3 rn{v.nx,v.ny,v.nz}, ln{-v.nx,v.ny,v.nz};
            const Vec3 rest=r;
            modSkinApply(poses,17,v.bone,false,r,rn);
            modSkinApply(poses,17,v.bone,true,l,ln);
            assert(near(l.x,-r.x) && near(l.y,r.y) && near(l.z,r.z));
            moved |= dot(r-rest,r-rest)>.000025f;
        }
        assert(moved);
    }
    // Poses keep the hand together: no vertex moves further than a finger's length from the palm.
    for (float c : {0.f, 1.f, -.3f}) {
        FingerCurl curl;
        for (auto &x : curl.curl) x = c;
        Pose poses[17];
        assert(modRigPoses(HandRight.bones, HandRight.boneCount, curl, poses));
        for (uint32_t i = 0; i < HandRight.vertexCount; ++i) {
            const auto &v = HandRight.vertices[i];
            Vec3 p{v.x, v.y, v.z}, n{v.nx, v.ny, v.nz};
            modSkinApply(poses, HandRight.boneCount, v.bone, false, p, n);
            assert(std::isfinite(p.x) && std::sqrt(dot(p, p)) < .35f);
        }
    }
}
} // namespace

int main() {
    assert(freeControllerMask(false,false,0,false,0,-1)==3);
    assert(freeControllerMask(true,true,0,false,0,-1)==0);
    for (unsigned slot=0;slot<2;++slot) {
        for (unsigned hand=0;hand<2;++hand) {
            unsigned other=1-hand;
            assert(freeControllerMask(slot==0,slot==1,hand,false,0,-1)==(1u<<other));
            assert(freeControllerMask(slot==0,slot==1,hand,true,0,-1)==0);
            assert(freeControllerMask(slot==0,slot==1,hand,false,1u<<other,-1)==0);
            assert(freeControllerMask(slot==0,slot==1,hand,false,0,int(other))==0);
        }
    }
    touchPoses();
    trackedAndHeld();
    signalsFromInput();
    jointCurl();
    skinning();
    for(unsigned h=0;h<2;++h)for(int id:{0,2,3,5,6,7,8,10,13,15,16}) {
        const auto rest=weaponGlovePose(id,0),pull=weaponGlovePose(id,1);
        assert(rest.curl[Index]<pull.curl[Index] && rest.curl[Thumb]>.5f);
        const Pose contact=weaponGloveContact({yaw(.82f),{2,3,4}},id,1.79f,h);
        const auto glove=gloveOnControl(contact,HandHold::Stick,h,1.2665f);
        const auto d=glove.p+rotate(glove.q,gloveContact(HandHold::Stick,h)*1.2665f)-contact.p;
        assert(dot(d,d)<1e-10f);
    }
    for(int id:{0,2,3,5,6,7,8,10,13,15,16}) {
        const auto r=weaponGloveContact({},id,1.2f,1);
        const auto l=weaponGloveContact({},id,1.2f,0);
        assert(near(r.p.x,-l.p.x) && near(r.p.y,l.p.y) && near(r.p.z,l.p.z));
        assert(near(r.q.x,l.q.x) && near(r.q.y,-l.q.y) && near(r.q.z,-l.q.z) && near(r.q.w,l.q.w));
        if(gripUsesFittedOrigin(id))assert(dot(r.p,r.p)==0);
        for(float v:{0.f,.5f,1.f}) {
            auto pose=weaponGlovePose(id,v);
            for(auto c:pose.curl)assert(c>=0 && c<=1);
            for(unsigned f:{Thumb,Middle,Ring,Pinky})
                assert(pose.curl[f]==weaponGlovePose(id,0).curl[f]);
        }
    }
    for(int id:{1,4,9,11,12}) {
        assert(!gripUsesFittedOrigin(id));
        const auto native=weaponGloveContact({},id,1.2f,1);
        assert(dot(native.p,native.p)==0 && native.q.w==1);
    }
    using namespace ss2vr::game;
    for(int id:{-1,1,4,9,11,12,14})assert(!gripShape(id));
    for(int id:{0,2,3,5,6,7,8,10,13,15,16})for(float trigger:{0.f,.5f,1.f}) {
        Pose b[17];
        assert(modRigPoses(HandRightBones,17,weaponGlovePose(id,trigger),b));
        wrapFingers(HandRightBones,b,weaponGloveFit(id).joint);
        for(auto &joint:b)assert(finite(joint));
        for(unsigned j=0;j<HandRight.vertexCount;++j) {
            assert(glovePoint[j]<482);
            auto r=gloveDelta(gripShape(id),j,false),l=gloveDelta(gripShape(id),j,true);
            assert(dot(r,r)<.03f*.03f && r.x==-l.x && r.y==l.y && r.z==l.z);
        }
    }
    shippedHand();
    return 0;
}
