#pragma once
#include "math.hpp"
#include "vehicle_hands.hpp"
#include <cmath>
#include <cstdint>

// Rigid bone rig for mod meshes (finger joints of the empty vehicle hands).
namespace ss2vr {
// A bone rotates about axis (mesh frame, at rest) through pivot, after its
// parent, by curl x maxAngle radians of its finger (FingerCount = never).
struct ModBone {
    int32_t parent;
    float px, py, pz, ax, ay, az;
    uint32_t finger;
    float maxAngle;
};
// Bone transforms in the mesh frame (pose[0] is identity for the root). Bones
// must be ordered parents first. Returns false (identity poses) on bad input.
inline bool modRigPoses(const ModBone *bones, uint32_t count, const FingerCurl &curl, Pose *out) {
    bool ok = true;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &b = bones[i];
        Pose parent{};
        if (b.parent >= 0) {
            if (uint32_t(b.parent) >= i) { ok = false; break; }
            parent = out[b.parent];
        }
        float angle = 0;
        if (b.finger < FingerCount) angle = curl.curl[b.finger] * b.maxAngle;
        const float n = std::sqrt(b.ax * b.ax + b.ay * b.ay + b.az * b.az);
        if (!std::isfinite(angle) || !(n > 1e-6f)) angle = 0;
        const float s = n > 1e-6f ? std::sin(angle * .5f) / n : 0.f;
        const Quat q{b.ax * s, b.ay * s, b.az * s, std::cos(angle * .5f)};
        const Vec3 pivot{b.px, b.py, b.pz};
        // Rotate about the pivot: p' = pivot + q (p - pivot).
        const Pose local{q, pivot - rotate(q, pivot)};
        out[i] = compose(parent, local);
        if (!finite(out[i])) { ok = false; break; }
    }
    if (!ok)
        for (uint32_t i = 0; i < count; ++i) out[i] = {};
    return ok;
}
// A vertex's bones: bone0 | bone1 << 8 | weight0 << 16, weight0 in 1..254 of
// 255 for a blend of two bones; weight0 0 (the plain bone index of older
// meshes) follows bone0 alone. Bones outside the rig stay at rest.
struct ModSkin {
    uint32_t bone0, bone1;
    float weight0;
};
inline constexpr uint32_t modSkinPack(uint32_t bone0, uint32_t bone1, uint32_t level) {
    return (bone0 & 0xffu) | (bone1 & 0xffu) << 8 | (level & 0xffu) << 16;
}
inline ModSkin modSkinUnpack(uint32_t packed) {
    const uint32_t level = (packed >> 16) & 0xffu;
    if (!level || packed >> 24) return {packed & 0xffu, packed & 0xffu, 1.f};
    return {packed & 0xffu, (packed >> 8) & 0xffu, float(level) / 255.f};
}
// Moves a rest-pose point and normal by its bones (linear blend of the two),
// mirrored across X for the left hand: p and n are already mirrored, and each
// bone transform is reflected the same way.
inline void modSkinApply(const Pose *bones, uint32_t count, uint32_t packed, bool mirror, Vec3 &p, Vec3 &n) {
    if (!bones) return;
    const ModSkin s = modSkinUnpack(packed);
    auto apply = [&](uint32_t b, Vec3 &q, Vec3 &m) {
        if (b >= count) return;
        Pose t = bones[b];
        if (mirror) t = {{t.q.x, -t.q.y, -t.q.z, t.q.w}, {-t.p.x, t.p.y, t.p.z}};
        q = t.p + rotate(t.q, q);
        m = rotate(t.q, m);
    };
    Vec3 p0 = p, n0 = n;
    apply(s.bone0, p0, n0);
    if (s.weight0 >= 1.f || s.bone1 == s.bone0) { p = p0; n = n0; return; }
    Vec3 p1 = p, n1 = n;
    apply(s.bone1, p1, n1);
    const float w = s.weight0;
    p = p0 * w + p1 * (1 - w);
    const Vec3 m = n0 * w + n1 * (1 - w);
    const float len = std::sqrt(dot(m, m));
    n = len > 1e-6f ? m * (1 / len) : n0;
}
} // namespace ss2vr
