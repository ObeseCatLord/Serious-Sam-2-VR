#pragma once
#include <cstddef>
#include <cstdint>
#include "common/mod_rig.hpp"

// Mod meshes drawn by the eye renderer (cockpits, flight stick, empty vehicle
// hands). Geometry is original mod art modelled and rigged in Blender
// (tools/blender/*.py; tools/blender/export_mod_meshes.py writes
// mod_meshes_data.hpp). Textures are stock game textures loaded at runtime by
// path (no texture bytes ship); vertex colours carry the model's own colours
// over the game material. Frame: X right, Y up, Z toward the viewer/rider.
namespace ss2vr::game {
struct ModVertex {
    float x, y, z, nx, ny, nz, u, v; // UVs use the engine/D3D top-left origin.
    uint32_t color;                  // 0xAARRGGBB, multiplied with the texture.
    uint32_t bone;                   // Bone (0 = the mesh root), or two blended (modSkinUnpack).
};
struct ModPart {
    uint32_t first, count; // Vertices (whole triangles).
    uint32_t texture;      // Index into ModTexturePaths.
};
using ss2vr::ModBone; // common/mod_rig.hpp
struct ModMesh {
    const ModVertex *vertices;
    uint32_t vertexCount;
    const ModPart *parts;
    uint32_t partCount;
    const ModBone *bones;
    uint32_t boneCount;
};
} // namespace ss2vr::game
