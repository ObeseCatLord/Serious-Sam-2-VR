"""Model the SS2VR flight sticks in Blender (original geometry, game textures by path).

Run in Blender (Blender MCP: exec(open(path).read()); or headless:
blender -b --factory-startup -P tools/blender/flight_stick.py), then export with
tools/blender/export_mod_meshes.py.

Two sticks, one per aircraft, each in two meshes (the eye renderer moves the lever, not the mount):
  SS2VR_FlightStickMount_<Kind>  pedestal on the cabin floor, a console housing and a rubber gaiter,
                                 fixed in the cockpit (moves with the vehicle)
  SS2VR_FlightStick_<Kind>       the lever: straight upright shaft, grip and red button, pivoting at
                                 the origin (the centre of the gaiter's top)
Frame: Blender X right, Y forward, Z up. The mount is modelled relative to the pivot; the floor sits
FLOOR below it (the cockpit places the pivot at [Vehicles] FlightStickX/Y/Z from the seated eye, -0.66 m
below it by default, with the cabin floor ~1.2 m below the eye).
Housing materials are the vehicle's own atlas (helicopter: copter_Alliance.tex panels; air fighter:
Fighter_Alliance.tex blue hull), the gaiter, grip and shaft the air fighter's dark steel and trim.
"""
import math

import bmesh
import bpy
from mathutils import Vector

COPTER = ('Content/SeriousSam2/Models/Vehicles/Helicopter/Textures/copter_Alliance.tex', 1024, 512)
FIGHTER = ('Content/SeriousSam2/Models/Vehicles/HoverFighter/Textures/Fighter_Alliance.tex', 1024, 1024)
REGIONS = {  # Atlas rectangles (pixels, top-left origin).
    'heli_panel': (COPTER, (694, 16, 814, 122)),   # Riveted blue hull panel.
    'jet_blue': (FIGHTER, (280, 140, 380, 250)),   # Blue painted hull with rivets.
    'steel': (FIGHTER, (8, 340, 70, 680)),         # Long brushed steel strip.
    'rubber': (FIGHTER, (544, 488, 686, 668)),     # Dark riveted steel (reads as dark rubber at grip scale).
    'lamp': (FIGHTER, (346, 552, 392, 566)),       # Red lamp.
}
FLOOR = 0.54          # Pivot height over the cabin floor.
LENGTH = 0.27         # Pivot to the middle of the grip (FlightStickSettings::length).

def uv_of(region, s, t):
    (path, w, h), (x0, y0, x1, y1) = REGIONS[region]
    return ((x0 + (x1 - x0) * s) / w, 1.0 - (y0 + (y1 - y0) * t) / h)

class Part:
    def __init__(self, name, region, coll):
        self.name, self.region, self.coll = name, region, coll
        self.bm = bmesh.new()
        self.uv = self.bm.loops.layers.uv.new('UVMap')

    def quad(self, pts, st, smooth=False):
        f = self.bm.faces.new([self.bm.verts.new(Vector(p)) for p in pts])
        f.smooth = smooth
        for loop, (s, t) in zip(f.loops, st):
            loop[self.uv].uv = uv_of(self.region, s, t)

    def lathe(self, profile, sides=16, smooth=True, caps=True):
        """Surface of revolution about Z: profile = [(radius, z), ...] bottom to top."""
        rings = [[(r * math.cos(2 * math.pi * k / sides), r * math.sin(2 * math.pi * k / sides), z) for k in range(sides)]
                 for r, z in profile]
        n = len(rings)
        for i in range(n - 1):
            for k in range(sides):
                k2 = (k + 1) % sides
                s0, s1 = k / sides, (k + 1) / sides
                self.quad([rings[i][k], rings[i][k2], rings[i + 1][k2], rings[i + 1][k]],
                          [(s0, i / (n - 1)), (s1, i / (n - 1)), (s1, (i + 1) / (n - 1)), (s0, (i + 1) / (n - 1))], smooth)
        if caps:
            disc = [(.5 + .5 * math.cos(2 * math.pi * k / sides), .5 + .5 * math.sin(2 * math.pi * k / sides)) for k in range(sides)]
            if profile[0][0] > 1e-4:
                self.quad(list(reversed(rings[0])), list(reversed(disc)))
            if profile[-1][0] > 1e-4:
                self.quad(rings[-1], disc)

    def box(self, lo, hi):
        x0, y0, z0 = lo
        x1, y1, z1 = hi
        p = [(x, y, z) for z in (z0, z1) for y in (y0, y1) for x in (x0, x1)]
        st = [(0, 0), (1, 0), (1, 1), (0, 1)]
        for q in ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)):
            self.quad([p[i] for i in q], st)

    def finish(self):
        bmesh.ops.remove_doubles(self.bm, verts=self.bm.verts, dist=1e-6)
        bmesh.ops.recalc_face_normals(self.bm, faces=self.bm.faces)
        me = bpy.data.meshes.new(self.name)
        self.bm.to_mesh(me)
        self.bm.free()
        ob = bpy.data.objects.new(self.name, me)
        ob['ss2vr_texture'] = REGIONS[self.region][0][0]
        self.coll.objects.link(ob)
        return ob

def collection(name):
    c = bpy.data.collections.get(name)
    if c:
        for o in list(c.objects):
            bpy.data.objects.remove(o, do_unlink=True)
    else:
        c = bpy.data.collections.new(name)
        bpy.context.scene.collection.children.link(c)
    return c

def mount(kind, housing_region):
    c = collection('SS2VR_FlightStickMount_' + kind)
    house = Part(kind + '_StickHousing', housing_region, c)
    # A tapered console pedestal from the floor up to just under the gaiter, wider at the floor.
    z0, z1 = -FLOOR, -0.055
    house.box((-.11, -.13, z0), (.11, .13, z0 + .05))             # Floor plate.
    bot, top = (.085, .1), (.07, .075)
    house.box((-bot[0], -bot[1], z0 + .05), (bot[0], bot[1], z0 + .07))
    # Tapered column: four slanted sides between the bottom and top rectangles.
    zb, zt = z0 + .07, z1
    b = [(-bot[0], -bot[1], zb), (bot[0], -bot[1], zb), (bot[0], bot[1], zb), (-bot[0], bot[1], zb)]
    t = [(-top[0], -top[1], zt), (top[0], -top[1], zt), (top[0], top[1], zt), (-top[0], top[1], zt)]
    for i in range(4):
        j = (i + 1) % 4
        house.quad([b[i], b[j], t[j], t[i]], [(0, 1), (1, 1), (1, 0), (0, 0)])
    house.quad(list(reversed(t)), [(0, 0), (0, 1), (1, 1), (1, 0)])
    house.finish()
    gaiter = Part(kind + '_StickGaiter', 'rubber', c)
    # Ribbed rubber boot from the housing top up to the pivot.
    gaiter.lathe([(.06, -.056), (.058, -.045), (.05, -.04), (.052, -.03), (.042, -.024), (.044, -.015),
                  (.032, -.009), (.033, -.002), (.016, .004), (.0001, .006)], sides=18)
    gaiter.finish()
    return c

def lever(kind):
    c = collection('SS2VR_FlightStick_' + kind)
    shaft = Part(kind + '_StickShaft', 'steel', c)
    shaft.lathe([(.011, -.03), (.011, LENGTH - .06)], sides=12)   # Straight and upright.
    shaft.finish()
    grip = Part(kind + '_StickGrip', 'rubber', c)
    # Straight pistol grip around the shaft's top, slightly flattened side to side.
    h0 = LENGTH - .07
    profile = [(.018, h0), (.026, h0 + .01), (.028, h0 + .03), (.026, h0 + .05), (.028, h0 + .07), (.028, h0 + .1),
               (.025, h0 + .12), (.016, h0 + .135), (.0001, h0 + .138)]
    grip.lathe(profile, sides=16)
    for v in grip.bm.verts:
        v.co.x *= .85
    grip.finish()
    button = Part(kind + '_StickButton', 'lamp', c)
    button.box((-.008, -.008, h0 + .134), (.008, .008, h0 + .142))   # Thumb button on top.
    button.box((-.006, .022, h0 + .07), (.006, .034, h0 + .095))     # Trigger at the front (+Y).
    button.finish()
    return c

def build():
    mount('Heli', 'heli_panel')
    lever('Heli')
    mount('Jet', 'jet_blue')
    lever('Jet')

build()
