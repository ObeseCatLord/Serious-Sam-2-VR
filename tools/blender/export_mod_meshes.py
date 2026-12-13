"""Export the SS2VR mod meshes (cockpits, flight stick, empty hands) from Blender.

Run inside Blender after tools/blender/flight_stick.py and tools/blender/vehicle_hands.py have
built the scene, either through the Blender MCP (exec this file) or headless:

    blender -b --factory-startup --python tools/blender/flight_stick.py --python tools/blender/vehicle_hands.py \
        -P tools/blender/export_mod_meshes.py -- \
        --header src/game/mod_meshes_data.hpp

Each exported collection is one mesh. Every object in it needs a UV map, a
colour attribute (byte or float, point or corner) and the custom property
"ss2vr_texture": the stock game texture path its UVs address (loaded by the
mod at runtime; no texture bytes are stored). A collection may carry an
armature (custom property "ss2vr_rig" on the collection names it): each vertex
follows its two strongest vertex groups' bones, blended (ModVertex::bone packs
both and the first one's weight, common/mod_rig.hpp); bones carry "finger"
(0 thumb .. 4 pinky, 5 none) and "max_angle" (radians), and curl about their
"curl_axis" (armature space) or else their local X axis, through their head.
The UV map named "GameUV", when an object has one, is exported instead of the
active UV map.

Blender frame: X right, Y forward, Z up (origin = the seated eye anchor for
cockpits, the pivot for the stick, the grip point for hands). Exported frame:
X right, Y up, Z back.
"""
import argparse
import sys

import bpy
from mathutils import Vector

MESHES = (  # (collection, C++ name); a missing collection exports an empty mesh (not drawn).
    ('SS2VR_Cockpit_Helicopter', 'CockpitHelicopter'),
    ('SS2VR_Cockpit_Jet', 'CockpitJet'),
    ('SS2VR_FlightStickMount_Heli', 'StickMountHeli'),
    ('SS2VR_FlightStick_Heli', 'StickHeli'),
    ('SS2VR_FlightStickMount_Jet', 'StickMountJet'),
    ('SS2VR_FlightStick_Jet', 'StickJet'),
    ('SS2VR_HandRight', 'HandRight'),
)

def to_mod(v):
    return (v[0], v[2], -v[1])

def literal(x):
    text = f'{x:.5g}'
    if '.' not in text and 'e' not in text and 'n' not in text:
        text += '.0'
    return text + 'f'

def colour_at(mesh, attr, loop_index, vertex_index):
    if attr is None:
        return (1.0, 1.0, 1.0, 1.0)
    i = loop_index if attr.domain == 'CORNER' else vertex_index
    c = attr.data[i].color_srgb if hasattr(attr.data[i], 'color_srgb') else attr.data[i].color
    return tuple(c)

def argb(c):
    r, g, b, a = (max(0, min(255, int(round(x * 255)))) for x in c)
    return (a << 24) | (r << 16) | (g << 8) | b

def export_collection(coll, textures):
    deps = bpy.context.evaluated_depsgraph_get()
    rig = None
    if coll.get('ss2vr_rig'):
        rig = bpy.data.objects[coll['ss2vr_rig']]
    bones = []
    bone_index = {}
    if rig:
        # Parents first (Blender lists bones in hierarchy order).
        for b in rig.data.bones:
            parent = bone_index.get(b.parent.name, 0) if b.parent else 0
            head = rig.matrix_world @ b.head_local
            if 'curl_axis' in b:  # Explicit curl axis (armature space), else the bone's local X.
                axis = (rig.matrix_world.to_3x3() @ Vector(tuple(b['curl_axis']))).normalized()
            else:
                axis = (rig.matrix_world.to_3x3() @ b.matrix_local.to_3x3().col[0]).normalized()
            bone_index[b.name] = len(bones) + 1
            bones.append((parent, to_mod(head), to_mod(axis), int(b.get('finger', 5)), float(b.get('max_angle', 0))))
    vertices, parts = [], []
    for ob in sorted(coll.all_objects, key=lambda o: o.name):
        if ob.type != 'MESH' or ob.hide_render:
            continue
        path = ob.get('ss2vr_texture')
        if not path:
            raise ValueError(f'{ob.name}: no ss2vr_texture property')
        if path not in textures:
            textures.append(path)
        evaluated = ob.evaluated_get(deps)
        mesh = evaluated.to_mesh()
        mesh.calc_loop_triangles()
        layer = mesh.uv_layers.get('GameUV') or mesh.uv_layers.active
        uv = layer.data if layer else None
        if uv is None:
            raise ValueError(f'{ob.name}: no UV map')
        attr = mesh.color_attributes.active_color if mesh.color_attributes else None
        groups = {g.index: g.name for g in ob.vertex_groups}
        normals = mesh.corner_normals
        world = ob.matrix_world
        rot = world.to_3x3()
        first = len(vertices)
        for tri in mesh.loop_triangles:
            for loop in tri.loops:
                vi = mesh.loops[loop].vertex_index
                v = mesh.vertices[vi]
                p = world @ v.co
                n = (rot @ normals[loop].vector).normalized()
                u = uv[loop].uv
                bone = 0
                if rig and v.groups:
                    ranked = sorted(((e.weight, bone_index.get(groups.get(e.group, ''), 0)) for e in v.groups
                                     if e.weight > 1e-4), reverse=True)
                    if ranked:
                        bone = ranked[0][1]
                    if len(ranked) > 1 and ranked[1][1] != ranked[0][1]:
                        w = ranked[0][0] / (ranked[0][0] + ranked[1][0])
                        level = max(1, min(255, int(round(w * 255))))
                        if level < 255:  # Packed: bone0 | bone1 << 8 | weight0 << 16 (mod_rig.hpp).
                            bone = ranked[0][1] | ranked[1][1] << 8 | level << 16
                vertices.append((to_mod(p), to_mod(n), (u.x, 1.0 - u.y), argb(colour_at(mesh, attr, loop, vi)), bone))
        evaluated.to_mesh_clear()
        parts.append((first, len(vertices) - first, textures.index(path)))
    return vertices, parts, bones

def write_header(path, meshes, textures):
    out = ['// Generated by tools/blender/export_mod_meshes.py from the scene tools/blender/flight_stick.py and vehicle_hands.py build; do not edit.',
           '// Original mod geometry modelled in Blender. Textures are stock',
           '// game textures loaded at runtime by path; no game data is stored here.',
           '#pragma once', '#include "mod_mesh.hpp"', '', 'namespace ss2vr::game {',
           f'inline constexpr unsigned ModTextureCount = {len(textures)};',
           'inline constexpr const char *ModTexturePaths[ModTextureCount] = {']
    out += [f'    "{t}",' for t in textures] + ['};']
    for name, (vertices, parts, bones) in meshes.items():
        if not vertices:
            out.append(f'inline constexpr ModMesh {name}{{nullptr,0u,nullptr,0u,nullptr,0u}};')
            continue
        out.append(f'inline constexpr ModVertex {name}Vertices[{len(vertices)}] = {{')
        for p, n, uv, c, b in vertices:
            out.append('    {' + ','.join(literal(x) for x in (*p, *n, *uv)) + f',0x{c:08x}u,{b}u}},')
        out.append('};')
        out.append(f'inline constexpr ModPart {name}Parts[{len(parts)}] = {{')
        out += [f'    {{{a}u,{b}u,{c}u}},' for a, b, c in parts] + ['};']
        if bones:
            out.append(f'inline constexpr ModBone {name}Bones[{len(bones) + 1}] = {{')
            out.append('    {-1,0.0f,0.0f,0.0f,0.0f,0.0f,0.0f,5u,0.0f},')
            for parent, head, axis, finger, angle in bones:
                out.append('    {' + f'{parent},' + ','.join(literal(x) for x in (*head, *axis)) + f',{finger}u,{literal(angle)}' + '},')
            out.append('};')
            bone_ref, bone_count = f'{name}Bones', len(bones) + 1
        else:
            bone_ref, bone_count = 'nullptr', 0
        out.append(f'inline constexpr ModMesh {name}{{{name}Vertices,{len(vertices)}u,{name}Parts,{len(parts)}u,{bone_ref},{bone_count}u}};')
    out += ['} // namespace ss2vr::game', '']
    with open(path, 'w') as f:
        f.write('\n'.join(out))

def main(header):
    textures, meshes = [], {}
    for coll_name, name in MESHES:
        coll = bpy.data.collections.get(coll_name)
        meshes[name] = export_collection(coll, textures) if coll else ([], [], [])
        v, p, b = meshes[name]
        print(f'{name}: {len(v) // 3} triangles, {len(p)} parts, {len(b)} bones')
    if not textures:
        raise ValueError('nothing to export')
    write_header(header, meshes, textures)
    print('wrote', header)

if __name__ == '__main__':
    argv = sys.argv[sys.argv.index('--') + 1:] if '--' in sys.argv else []
    parser = argparse.ArgumentParser()
    parser.add_argument('--header', required=True)
    main(parser.parse_args(argv).header)
