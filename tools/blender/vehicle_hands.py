"""Build the SS2VR empty vehicle hand (HandRight) in Blender: an original gloved hand, rigged per finger,
UV-mapped onto the game's glove texture layout. Export with tools/blender/export_mod_meshes.py.

Source geometry: a Tripo Studio text-to-model hand made for the mod (model
01a252d8-d78f-7b75-a64a-e1a0ef50b9a1, HD v3.1 quads; prompt: a muscular right hand and forearm in a dark
leather driving glove, open relaxed pose). ALIGN brings it into the mod's hand frame as a right hand;
then the cuff is pulled in to the wrist, the loose folds are smoothed out (Sam's gloves fit), the bare
forearm is cut to a short closed stub, the mesh is decimated to under 1000 triangles (the game's Colt
hand has 338) and an even edge loop marks the glove's end at the wrist. Nothing of the game's meshes or textures is used or stored: the UVs are
this script's own mapping onto the regions of the game's glove texture (Sam_Legs.tex), which the mod
loads by path at runtime.

Usage (Blender MCP: exec(open(path).read()) with SOURCE set first; or headless):
    SS2VR_HAND_SOURCE=hand.fbx blender -b --factory-startup -P tools/blender/vehicle_hands.py
Then run tools/blender/flight_stick.py too and export with export_mod_meshes.py.

Frame (Blender): X toward the back of the hand (the palm faces -X), Y along the fingers, Z toward the
thumb, origin at the controller's grip point (where the game's Colt fist holds its grip, so the hand
sits where the game's fist did). Exported frame: X right, Y up, Z back.

Rig: bone Hand (the palm, rigid with the controller) and three bones per finger and thumb. Each finger
bone carries finger (0 thumb .. 4 pinky), max_angle (radians at curl 1) and curl_axis (armature space):
common/mod_rig.hpp rotates every bone of a finger by curl x max_angle about that axis through its head,
parents first. The thumb accepts negative curl (common/vehicle_hands.hpp ThumbUpCurl) for a thumbs-up.
Weights: Blender's automatic (heat) weights; the exporter keeps each vertex's two strongest bones.
"""
import math

import bpy
import numpy as np
from mathutils import Matrix, Quaternion, Vector

TEXTURE = 'Content/SeriousSam2/Models/Player/SeriousSam/Textures/Sam_Legs.tex'
# Tripo's frame -> hand frame: centre, palm normal (negated: the back of the hand), finger direction
# and thumb side of the generated hand (principal axes), scale to Sam's hand size, the grip-point
# offset; the rows make a proper rotation with a mirror across X (MIRROR_X): the palm then faces -X.
ALIGN = dict(centre=(0.02218287, 0.00588524, 0.00038748), back=(0.895, 0.099, 0.434),
             fingers=(0.267, -0.9, -0.346), thumb=(-0.356, -0.425, 0.832), scale=0.27,
             offset=(0.008, 0.27 * 0.27 - 0.125, 0.005))
MIRROR_X = 0.035  # x -> MIRROR_X - x: the palm toward -X, the grip point just in front of the palm.
CUFF = (-0.11, -0.06, 1.06)  # Glove cuff band (y range) pulled in to this many forearm radii.
SMOOTH = (12, 0.5)  # Iterations, factor: removes the loose glove folds.
DECIMATE = 0.064  # Under 1000 triangles with the forearm stub: drawn on the CPU path in each eye.
FOREARM_END = -0.17  # A short bare forearm stub (the Colt hand's runs to -0.27), closed by a low dome.
# Bones: name -> (head, tail, finger, max_angle, curl_axis).
BONES = {
    'Hand': ((0.03, -0.11, 0.0), (0.03, -0.03, 0.0), 5, 0.0, None),
    'Thumb1': ((0.02042, -0.0224, 0.04465), (0.01157, -0.01093, 0.06932), 0, 0.75, (-0.8202, -0.57135, -0.02882)),
    'Thumb2': ((0.01157, -0.01093, 0.06932), (0.00541, 0.00619, 0.08943), 0, 0.65, (-0.8202, -0.57135, -0.02882)),
    'Thumb3': ((0.00541, 0.00619, 0.08943), (0.00245, 0.01396, 0.08926), 0, 0.55, (-0.8202, -0.57135, -0.02882)),
    'Index1': ((0.04144, 0.01599, 0.02496), (0.04629, 0.04557, 0.03397), 1, 1.45, (-0.04656, -0.28399, 0.9577)),
    'Index2': ((0.04629, 0.04557, 0.03397), (0.04587, 0.069, 0.03268), 1, 1.7, (-0.04656, -0.28399, 0.9577)),
    'Index3': ((0.04587, 0.069, 0.03268), (0.04668, 0.0793, 0.03028), 1, 1.15, (-0.04656, -0.28399, 0.9577)),
    'Middle1': ((0.0388, 0.01752, -0.00266), (0.04319, 0.05225, -0.00487), 2, 1.45, (0.0079, 0.06251, 0.99801)),
    'Middle2': ((0.04319, 0.05225, -0.00487), (0.03259, 0.07556, -0.01004), 2, 1.7, (0.0079, 0.06251, 0.99801)),
    'Middle3': ((0.03259, 0.07556, -0.01004), (0.02644, 0.08344, -0.01671), 2, 1.15, (0.0079, 0.06251, 0.99801)),
    'Ring1': ((0.02946, 0.01179, -0.02013), (0.02979, 0.03732, -0.02963), 3, 1.45, (0.00447, 0.34869, 0.93723)),
    'Ring2': ((0.02979, 0.03732, -0.02963), (0.02085, 0.06051, -0.03468), 3, 1.7, (0.00447, 0.34869, 0.93723)),
    'Ring3': ((0.02085, 0.06051, -0.03468), (0.0154, 0.06947, -0.03556), 3, 1.15, (0.00447, 0.34869, 0.93723)),
    'Pinky1': ((0.02138, 0.00102, -0.03142), (0.01424, 0.0158, -0.04622), 4, 1.45, (-0.29114, 0.60311, 0.74263)),
    'Pinky2': ((0.01424, 0.0158, -0.04622), (0.00772, 0.03604, -0.0537), 4, 1.7, (-0.29114, 0.60311, 0.74263)),
    'Pinky3': ((0.00772, 0.03604, -0.0537), (0.00437, 0.04244, -0.05114), 4, 1.15, (-0.29114, 0.60311, 0.74263)),
}
FINGERS = ('Thumb', 'Index', 'Middle', 'Ring', 'Pinky')
# Glove texture layout (1024 px atlas, top-left origin): the glove's back piece on the right (thumb
# toward larger u) with its skin opening at u 830-890, v 95-150; its palm piece on the left (thumb
# toward smaller u); fingers run down the atlas from the knuckle row (v 212) to their tips; the bare
# forearm skin below. The mapping below is this script's own (planar for the back and palm, strips by
# angle around each finger and the thumb, a band for the forearm); one atlas region per face.
FINGER_STRIPS = {'Index': (932, 624, 20, 338), 'Middle': (889, 660, 20, 350), 'Ring': (848, 702, 19, 344),
                 'Pinky': (806, 744, 17, 322)}  # back u, palm u, half width, tip v
THUMB_STRIPS = (((950, 205), (1008, 175)), ((600, 200), (550, 222)))  # back, palm: base -> tip
GLOVE_Y, KNUCKLE_Y, CENTRE_Z, BACK_PX, FOREARM_X = -0.107, 0.012, -0.003, 1536.0, 0.041

def collection(name):
    c = bpy.data.collections.get(name)
    if c:
        for o in list(c.objects):
            bpy.data.objects.remove(o, do_unlink=True)
    else:
        c = bpy.data.collections.new(name)
        bpy.context.scene.collection.children.link(c)
    return c

def import_source(path):
    before = set(bpy.data.objects)
    bpy.ops.import_scene.fbx(filepath=path)
    return next(o for o in bpy.data.objects if o not in before and o.type == 'MESH')

def align(src):
    a = ALIGN
    R = Matrix((a['back'], a['fingers'], a['thumb']))  # Rows (a reflection; MIRROR_X reflects back).
    for i in range(3):
        R[i].normalize()
    S = a['scale']
    T = (Matrix.Translation(a['offset']) @ Matrix.Diagonal((S, S, S, 1)) @ R.to_4x4() @
         Matrix.Translation(-Vector(a['centre'])) @ src.matrix_world)
    me = src.data.copy()
    me.transform(T)
    me.flip_normals()  # The reflection turned the faces inside out.
    return me

def fit(me):
    """Pull the cuff in to the wrist and smooth out the folds (in place)."""
    import bmesh
    bm = bmesh.new()
    bm.from_mesh(me)
    pts = [v.co for v in bm.verts if v.co.y < -0.11]  # Bare forearm near the cuff: its axis and radius.
    cx = sum(p.x for p in pts) / len(pts); cz = sum(p.z for p in pts) / len(pts)
    radius = sum(math.hypot(p.x - cx, p.z - cz) for p in pts) / len(pts)
    lo, hi, k = CUFF
    for v in bm.verts:
        if lo < v.co.y < hi:
            d = Vector((v.co.x - cx, 0, v.co.z - cz)); r = d.length; target = radius * k
            f = 1.0 if v.co.y < (lo + hi) / 2 else (hi - v.co.y) / (hi - (lo + hi) / 2)
            if r > target:
                d.normalize()
                nr = r + (target - r) * 0.8 * f
                v.co.x, v.co.z = cx + d.x * nr, cz + d.z * nr
    for _ in range(SMOOTH[0]):
        bmesh.ops.smooth_vert(bm, verts=bm.verts, factor=SMOOTH[1], use_axis_x=True, use_axis_y=True, use_axis_z=True)
    # Cut the forearm short and close it with a low dome (never an open tube toward the eye).
    bmesh.ops.bisect_plane(bm, geom=bm.verts[:] + bm.edges[:] + bm.faces[:], plane_co=(0, FOREARM_END, 0),
                           plane_no=(0, 1, 0), clear_inner=True)
    rim = [e for e in bm.edges if e.is_boundary]
    caps = bmesh.ops.holes_fill(bm, edges=rim, sides=0)['faces']
    poked = bmesh.ops.poke(bm, faces=caps)
    for v in poked['verts']:
        v.co.y -= 0.012
    bm.to_mesh(me)
    bm.free()

def cuff_ring(me):
    """An even edge loop where the glove ends at the wrist (the skin/glove border in the UVs)."""
    import bmesh
    bm = bmesh.new()
    bm.from_mesh(me)
    bmesh.ops.bisect_plane(bm, geom=bm.verts[:] + bm.edges[:] + bm.faces[:], plane_co=(0, GLOVE_Y, 0),
                           plane_no=(0, 1, 0))
    bmesh.ops.triangulate(bm, faces=[f for f in bm.faces if len(f.verts) > 4])
    bm.to_mesh(me)
    bm.free()

def build_rig(coll):
    arm = bpy.data.armatures.new('SS2VR_HandRig')
    rig = bpy.data.objects.new('SS2VR_HandRig', arm)
    coll.objects.link(rig)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.mode_set(mode='EDIT')
    for name, (head, tail, *_rest) in BONES.items():
        b = arm.edit_bones.new(name)
        b.head, b.tail = Vector(head), Vector(tail)
    for name in BONES:
        if name != 'Hand':
            i = int(name[-1])
            arm.edit_bones[name].parent = arm.edit_bones['Hand' if i == 1 else name[:-1] + str(i - 1)]
            arm.edit_bones[name].use_connect = i > 1
    bpy.ops.object.mode_set(mode='OBJECT')
    for name, (_h, _t, finger, angle, axis) in BONES.items():
        b = arm.bones[name]
        b['finger'], b['max_angle'] = finger, angle
        if axis:
            b['curl_axis'] = axis
    return rig

def pose(rig, curl):
    """Preview a curl (thumb, index, middle, ring, pinky) the way the mod's rig applies it."""
    for pb in rig.pose.bones:
        b = pb.bone
        if 'curl_axis' not in b:
            continue
        pb.rotation_mode = 'QUATERNION'
        axis = (b.matrix_local.to_3x3().inverted() @ Vector(b['curl_axis'])).normalized()
        pb.rotation_quaternion = Quaternion(axis, curl[b['finger']] * b['max_angle'])

def game_uv(ob, rig):
    """This mod's own mapping of the hand onto the glove texture's regions (UV map GameUV)."""
    me = ob.data
    names = {g.index: g.name for g in ob.vertex_groups}
    dom = [names[max(v.groups, key=lambda g: g.weight).group] if len(v.groups) else 'Hand' for v in me.vertices]
    arm = rig.data
    chain = {k: [arm.bones[k + '1'].head_local.copy()] + [arm.bones[f'{k}{i}'].tail_local.copy() for i in (1, 2, 3)]
             for k in FINGERS}
    def back(p):
        return 860 + (p.z - CENTRE_Z) * BACK_PX, max(42.0, 212 - (KNUCKLE_Y - p.y) * BACK_PX)
    def palm(p):
        return 680 - (p.z - CENTRE_Z) * 1500, 60 + (p.y - GLOVE_Y) / (KNUCKLE_Y - GLOVE_Y) * 140
    def along(k, p, clamp):
        ch = chain[k]
        lens = [(ch[i + 1] - ch[i]).length for i in range(3)]
        best = None
        for i in range(3):
            a, d = ch[i], ch[i + 1] - ch[i]
            raw = (p - a).dot(d) / d.length_squared
            t = max(0.0, min(1.0, raw))
            q = a + d * t
            s = sum(lens[:i]) + (raw if i == 0 and raw < 0 else t) * lens[i]
            if best is None or (p - q).length < best[0]:
                best = ((p - q).length, s, q, d.normalized())
        _, s, q, d = best
        if s < 0.003 and not clamp:
            return None
        side = d.cross(Vector((1, 0, 0))).normalized()
        if side.z < 0:
            side = -side
        up = side.cross(d).normalized()  # About +X, the back.
        r = p - q
        return min(1.0, max(s, 0.0) / sum(lens)), math.atan2(r.dot(side), r.dot(up))  # 0 back, +-pi palm
    def lateral(angle):
        return (angle if abs(angle) <= math.pi / 2 else math.copysign(math.pi - abs(angle), angle)) / (math.pi / 2)
    def finger(k, p, clamp=False):
        a = along(k, p, clamp)
        if a is None:
            return None
        f, angle = a
        ub, up, hw, tip = FINGER_STRIPS[k]
        v = 212 + (tip - 212) * f
        return (ub + lateral(angle) * hw if abs(angle) <= math.pi / 2 else up - lateral(angle) * hw), v
    def thumb(p, clamp=False):
        a = along('Thumb', p, clamp)
        if a is None:
            return None
        f, angle = a
        if f < 0.3:
            if not clamp:
                return None
            f = 0.3
        f = (f - 0.3) / 0.7
        base, tip = (np.array(x, float) for x in THUMB_STRIPS[0 if abs(angle) <= math.pi / 2 else 1])
        ax = tip - base
        n = np.array((-ax[1], ax[0])) / np.linalg.norm(ax)
        uv = base + ax * f + n * lateral(angle) * 16
        return float(uv[0]), float(uv[1])
    def forearm(p):
        angle = math.atan2(p.x - FOREARM_X, p.z)  # Seam along the forearm's underside (-Z).
        return 770 + angle / math.pi * 120, float(np.interp(p.y, [FOREARM_END - 0.012, GLOVE_Y], [690, 525]))
    def region(vi):
        p, g = me.vertices[vi].co, dom[vi]
        if g.startswith('Thumb') and thumb(p) is not None:
            return 'Thumb'
        if g[:-1] in FINGER_STRIPS and finger(g[:-1], p) is not None:
            return g[:-1]
        return 'body'
    layer = me.uv_layers.get('GameUV') or me.uv_layers.new(name='GameUV')
    for poly in me.polygons:
        # One atlas region per face (the corners' majority), so no face smears between regions.
        if poly.center.y < GLOVE_Y:
            reg = 'forearm'
        else:
            regs = [region(me.loops[li].vertex_index) for li in poly.loop_indices]
            reg = max(set(regs), key=regs.count)
        for li in poly.loop_indices:
            p = me.vertices[me.loops[li].vertex_index].co
            uv = forearm(p) if reg == 'forearm' else thumb(p, True) if reg == 'Thumb' else \
                finger(reg, p, True) if reg in FINGER_STRIPS else None
            if uv is None:
                uv = back(p) if poly.normal.x > 0 else palm(p)
            layer.data[li].uv = (uv[0] / 1024, 1 - uv[1] / 1024)

def build(source):
    src = import_source(source)
    coll = collection('SS2VR_HandRight')
    coll['ss2vr_rig'] = 'SS2VR_HandRig'
    me = align(src)
    me.transform(Matrix.Translation((MIRROR_X, 0, 0)) @ Matrix.Diagonal((-1, 1, 1, 1)))
    me.flip_normals()
    fit(me)
    bpy.data.objects.remove(src, do_unlink=True)
    ob = bpy.data.objects.new('SS2VR_Hand', me)
    ob['ss2vr_texture'] = TEXTURE
    coll.objects.link(ob)
    dec = ob.modifiers.new('Decimate', 'DECIMATE')
    dec.ratio = DECIMATE
    bpy.context.view_layer.objects.active = ob
    bpy.ops.object.modifier_apply(modifier=dec.name)
    cuff_ring(ob.data)
    rig = build_rig(coll)
    for o in bpy.context.selected_objects:
        o.select_set(False)
    ob.select_set(True)
    rig.select_set(True)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.parent_set(type='ARMATURE_AUTO')
    game_uv(ob, rig)
    return rig

if __name__ == '__main__':
    import os
    build(globals().get('SOURCE') or os.environ['SS2VR_HAND_SOURCE'])
