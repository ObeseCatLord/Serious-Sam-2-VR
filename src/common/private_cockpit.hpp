#pragma once
#include "math.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Two Tripo interior shells fitted in Blender. Only geometry, UVs, material
// roles and display frames are stored. Materials resolve against installed
// vehicle textures on the client.
// File (little endian): "S2PC", u32 version 2, u32 mesh count; per mesh: u32 style
// (CockpitInterior), u32 texture count and each material role (u32 length, bytes),
// u32 part count and parts (u32 texture, first vertex, vertex count), u32 vertex
// count and vertices (8 floats: position, normal, uv; triangles, game winding), u32
// screen count and screens (9 floats: centre, half-right, half-up). Everything is in
// the ride model's own space (x right, y up, z back), before the model's stretch.
namespace ss2vr {
enum class CockpitInterior : uint32_t { Jet = 0, Helicopter = 1, Count = 2 };
struct PrivateVertex {
    float x, y, z, nx, ny, nz, u, v;
};
struct PrivatePart {
    uint32_t texture, first, count;
};
struct InstrumentScreen {
    Vec3 centre, right, up;
}; // Half extents along right and up; facing the seat.
struct PrivateCockpitMesh {
    bool present = false;
    std::vector<std::string> textures;
    std::vector<PrivatePart> parts;
    std::vector<PrivateVertex> vertices;
    std::vector<InstrumentScreen> screens;
};
struct PrivateCockpits {
    PrivateCockpitMesh mesh[unsigned(CockpitInterior::Count)];
};
inline constexpr uint32_t PrivateCockpitMaxVertices = 1u << 20, PrivateCockpitMaxItems = 4096;
// False (and nothing kept) for anything malformed: bounds, counts, non-finite values.
inline bool parsePrivateCockpits(const uint8_t *data, size_t size, PrivateCockpits &out) {
    out = {};
    size_t at = 0;
    const auto u32 = [&](uint32_t &v) {
        if (size - at < 4 || at > size)
            return false;
        std::memcpy(&v, data + at, 4);
        at += 4;
        return true;
    };
    const auto floats = [&](float *v, unsigned n) {
        if (at > size || size - at < size_t(n) * 4)
            return false;
        std::memcpy(v, data + at, size_t(n) * 4);
        at += size_t(n) * 4;
        for (unsigned i = 0; i != n; ++i)
            if (!std::isfinite(v[i]))
                return false;
        return true;
    };
    if (size < 12 || std::memcmp(data, "S2PC", 4))
        return false;
    at = 4;
    uint32_t version = 0, count = 0;
    if (!u32(version) || version != 2 || !u32(count) || count != 2)
        return false;
    PrivateCockpits parsed;
    for (uint32_t m = 0; m != count; ++m) {
        uint32_t style = 0, n = 0;
        if (!u32(style) || style >= uint32_t(CockpitInterior::Count) || parsed.mesh[style].present)
            return false;
        PrivateCockpitMesh mesh;
        if (!u32(n) || n > 64)
            return false;
        for (uint32_t i = 0; i != n; ++i) {
            uint32_t length = 0;
            if (!u32(length) || length == 0 || length > 260 || size - at < length)
                return false;
            mesh.textures.emplace_back(reinterpret_cast<const char *>(data + at), length);
            const auto &role = mesh.textures.back();
            if (role != "hull" && role != "trim" && role != "seat" && role != "accent" && role != "glass")
                return false;
            at += length;
        }
        if (!u32(n) || n > PrivateCockpitMaxItems)
            return false;
        for (uint32_t i = 0; i != n; ++i) {
            PrivatePart p{};
            if (!u32(p.texture) || !u32(p.first) || !u32(p.count) || p.texture >= mesh.textures.size() ||
                p.count % 3)
                return false;
            mesh.parts.push_back(p);
        }
        if (!u32(n) || n > PrivateCockpitMaxVertices || n % 3)
            return false;
        mesh.vertices.resize(n);
        for (auto &v : mesh.vertices)
            if (!floats(&v.x, 8))
                return false;
        for (const auto &p : mesh.parts)
            if (uint64_t(p.first) + p.count > n)
                return false;
        if (!u32(n) || n != 3)
            return false;
        for (uint32_t i = 0; i != n; ++i) {
            float f[9];
            if (!floats(f, 9))
                return false;
            mesh.screens.push_back({{f[0], f[1], f[2]}, {f[3], f[4], f[5]}, {f[6], f[7], f[8]}});
        }
        if (mesh.vertices.empty() || mesh.parts.empty())
            return false;
        mesh.present = true;
        parsed.mesh[style] = std::move(mesh);
    }
    if (at != size)
        return false;
    out = std::move(parsed);
    return true;
}
// What an aircraft's panel screens read (instrument lines, in screen order).
struct InstrumentValues {
    int health = -1, maxHealth = -1; // -1: unknown.
    int primaryAmmo = -1, secondaryAmmo = -1;
    float speed = NAN, altitude = NAN; // Metres per second; metres (world height).
};
inline int instrumentPercent(int health, int maxHealth) {
    if (health < 0 || maxHealth <= 0)
        return -1;
    if (health >= maxHealth)
        return 100;
    const int p = int(std::lround(100.0 * double(health) / double(maxHealth)));
    return p < 0 ? 0 : p > 100 ? 100 : p;
}
// Direction in the horizontal aircraft frame. Heading zero faces -Z.
struct BossBearing {
    float right = 0, forward = 0, metres = 0;
    bool valid = false;
};
inline BossBearing cockpitBearing(Vec3 relative, float heading) {
    const float range = std::hypot(relative.x, relative.z);
    if (!std::isfinite(range) || !std::isfinite(heading) || range < .01f)
        return {};
    const Vec3 local = rotate(yaw(-heading), relative);
    return {local.x / range, -local.z / range, range, true};
}
// Left = stores, middle = hull, right = speed and world altitude.
// Missing aircraft values never fall back to player HUD values.
inline unsigned instrumentLines(const InstrumentValues &v, unsigned index, unsigned count,
                                char (&line)[4][24]) {
    for (auto &l : line)
        l[0] = 0;
    if (count != 3 || index >= count)
        return 0;
    auto value = [&](unsigned row, const char *label, int x) {
        if (x < 0)
            std::snprintf(line[row], 24, "%s --", label);
        else
            std::snprintf(line[row], 24, "%s %d", label, x);
    };
    if (index == 0) {
        value(0, "AMMO", v.primaryAmmo);
        value(1, "RKT", v.secondaryAmmo);
        return 2;
    }
    if (index == 1) {
        const int p = instrumentPercent(v.health, v.maxHealth);
        if (p >= 0)
            std::snprintf(line[0], 24, "HULL %d%%", p);
        else
            value(0, "HULL", v.health);
        return 1;
    }
    if (std::isfinite(v.speed) && v.speed >= 0 && v.speed < 1e5f)
        value(0, "KM/H", int(std::lround(v.speed * 3.6f)));
    else
        value(0, "KM/H", -1);
    if (std::isfinite(v.altitude) && std::abs(v.altitude) < 1e7f)
        std::snprintf(line[1], 24, "ALT %d", int(std::lround(v.altitude)));
    else
        value(1, "ALT", -1);
    return 2;
}
// The health bar's fill (0..1), or -1 when unknown.
inline float instrumentHealthFill(const InstrumentValues &v) {
    const int p = instrumentPercent(v.health, v.maxHealth);
    return p < 0 ? -1.f : float(p) / 100.f;
}
} // namespace ss2vr
