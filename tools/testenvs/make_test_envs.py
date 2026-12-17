#!/usr/bin/env python3
"""Test environments for app spots and snap zones (SteamVR's windows placed by the dashboard patch).

Makes plain rooms as glTF (shading baked into vertex colours, labels in one texture), each spot outlined where it is
(blue: snap zone, orange: plain spot; a thin grey line 15 cm out: how near a window's centre must be let go of to
land on it) with a sign giving its name and size, then packs each with fenv-tool, the spots in its edits.json.
Beside each .fenv goes <name>.fenv.world.json: its spawns and teleport spots (Frame Home reads it next to the home).

  python3 tools/testenvs/make_test_envs.py OUTDIR [--fenv-tool PATH] [--frame-home PATH]
      --frame-home: also a thumbnail for each (frame-home --snapshot), packed in.

Spot rule (patch_dashboard.py, __fhSnap): a window lands on the spot whose plane is nearest, within 40 cm of it,
with its centre over the spot or up to 15 cm past its edges. A snap zone: the window takes its centre, turn and
width (height: the zone's, or less to keep the window's shape). A plain spot: it lies there at its own size, its
centre kept within the spot.

Spot axes as Frame Studio makes them (studio.cpp addAppSpot): X right, Y up, Z out of the surface (the window
faces +Z), centre 1 cm out from the surface; on a table, lying on it, its top away from the one standing at it.
"""
import json
import math
import os
import struct
import subprocess
import sys
import zlib

from PIL import Image, ImageDraw, ImageFont

# ── small vector helpers ─────────────────────────────────────────────────────────────────────────────────────────
def add(a, b): return [a[i] + b[i] for i in range(3)]
def sub(a, b): return [a[i] - b[i] for i in range(3)]
def mul(a, s): return [a[i] * s for i in range(3)]
def dot(a, b): return sum(a[i] * b[i] for i in range(3))
def cross(a, b): return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]
def norm(a):
    l = math.sqrt(dot(a, a))
    return [a[i] / l for i in range(3)]

def lin(c):   # sRGB 0..255 -> linear 0..1 (glTF's COLOR_0 is linear)
    return [((v / 255.0) ** 2.2) for v in c]

# How much light a face gets, by which way it faces (baked: the built-in shader is unlit).
LIGHT = norm([0.35, 0.9, 0.55])
def shade(n):
    return 0.55 + 0.45 * max(0.0, dot(n, LIGHT)) + (0.06 if n[1] > 0.5 else 0.0)

FONT_PATHS = ["/usr/share/fonts/google-noto/NotoSans-Bold.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"]


class Scene:
    """Triangles in two batches: vertex-coloured solids, and label quads textured from one atlas."""
    def __init__(self):
        self.solid = {"p": [], "n": [], "c": [], "i": []}
        self.text = {"p": [], "n": [], "c": [], "uv": [], "i": []}
        self.labels = []          # (text, colour, background) per atlas cell
        self.spots = []
        self.spawns = []
        self.hotspots = []

    # A quad: centre, its right and up axes (unit), size; facing X x Y.
    def quad(self, c, X, Y, w, h, rgb, batch=None, uv=None, light=True):
        b = batch or self.solid
        n = cross(X, Y)
        k = shade(n) if light else 1.0
        col = [v * k for v in lin(rgb)] + [1.0]
        base = len(b["p"])
        corners = [(-1, -1), (1, -1), (1, 1), (-1, 1)]
        for j, (sx, sy) in enumerate(corners):
            b["p"].append(add(c, add(mul(X, sx * w / 2), mul(Y, sy * h / 2))))
            b["n"].append(n)
            b["c"].append(col)
            if uv is not None:
                u0, v0, u1, v1 = uv
                b["uv"].append([u0 if sx < 0 else u1, v1 if sy < 0 else v0])
        b["i"] += [base, base + 1, base + 2, base, base + 2, base + 3]

    def box(self, c, size, rgb, yaw=0.0):
        """A box of size (x, y, z), turned yaw about +Y: each face its own axes (right, up) and size."""
        hx, hy, hz = size[0] / 2, size[1] / 2, size[2] / 2
        cy, sn = math.cos(yaw), math.sin(yaw)
        x, y, z = [cy, 0, -sn], [0, 1, 0], [sn, 0, cy]
        neg = lambda v: mul(v, -1)
        faces = ((z, x, y, hz, size[0], size[1]), (neg(z), neg(x), y, hz, size[0], size[1]),
                 (x, neg(z), y, hx, size[2], size[1]), (neg(x), z, y, hx, size[2], size[1]),
                 (y, x, neg(z), hy, size[0], size[2]), (neg(y), x, z, hy, size[0], size[2]))
        for n, right, up, d, w, h in faces:   # (right x up = n: the face looks out)
            self.quad(add(c, mul(n, d)), right, up, w, h, rgb)

    def room(self, w, d, h, wall=(196, 196, 190), floor_a=(120, 118, 112), floor_b=(104, 102, 97), ceiling=(225, 225, 222)):
        """A room centred on x = 0, z = 0, floor at y = 0: a 1 m checker floor (to see it hold still as you walk)."""
        for ix in range(int(math.ceil(w))):
            for iz in range(int(math.ceil(d))):
                x0, z0 = -w / 2 + ix, -d / 2 + iz
                x1, z1 = min(x0 + 1, w / 2), min(z0 + 1, d / 2)
                self.quad([(x0 + x1) / 2, 0, (z0 + z1) / 2], [1, 0, 0], [0, 0, -1], x1 - x0, z1 - z0,
                          floor_a if (ix + iz) % 2 == 0 else floor_b)
        self.quad([0, h, 0], [1, 0, 0], [0, 0, 1], w, d, ceiling)
        self.quad([0, h / 2, -d / 2], [1, 0, 0], [0, 1, 0], w, h, wall)
        self.quad([0, h / 2, d / 2], [-1, 0, 0], [0, 1, 0], w, h, wall)
        self.quad([-w / 2, h / 2, 0], [0, 0, -1], [0, 1, 0], d, h, [c - 8 for c in wall])
        self.quad([w / 2, h / 2, 0], [0, 0, 1], [0, 1, 0], d, h, [c - 8 for c in wall])
        for x, z, X in ((0, -d / 2, [1, 0, 0]), (0, d / 2, [-1, 0, 0]), (-w / 2, 0, [0, 0, -1]), (w / 2, 0, [0, 0, 1])):
            n = cross(X, [0, 1, 0])
            self.quad(add([x, 0.05, z], mul(n, 0.004)), X, [0, 1, 0], d if X[0] == 0 else w, 0.1, (70, 70, 72))   # skirting

    def label(self, c, X, Y, text, w=0.9, h=0.11, fg=(255, 255, 255), bg=(40, 44, 52)):
        i = len(self.labels)
        self.labels.append((text, fg, bg))
        self.quad(c, X, Y, w, h, (255, 255, 255), batch=self.text, uv=atlas_uv(i), light=False)

    def outline(self, c, X, Y, w, h, rgb, t):
        for (ox, oy, ww, hh) in ((0, h / 2 + t / 2, w + 2 * t, t), (0, -h / 2 - t / 2, w + 2 * t, t),
                                 (-w / 2 - t / 2, 0, t, h), (w / 2 + t / 2, 0, t, h)):
            self.quad(add(c, add(mul(X, ox), mul(Y, oy))), X, Y, ww, hh, rgb, light=False)

    def spot(self, name, surface, X, Z, w, h, snap, label_at="above"):
        """An app spot on a surface point (its centre on the surface), axes X (right) and Z (out of the surface)."""
        X, Z = norm(X), norm(Z)
        if cross(Z, X)[1] < -0.2: X = mul(X, -1)   # right as you face it: its up never pointing down
        Y = cross(Z, X)
        X = cross(Y, Z)
        centre = add(surface, mul(Z, 0.01))
        self.spots.append({"name": name, "world": X + [0] + Y + [0] + Z + [0] + centre + [1], "size": [w, h], "snap": snap})
        on = add(surface, mul(Z, 0.004))
        col = (60, 140, 255) if snap else (255, 150, 40)
        self.quad(add(surface, mul(Z, 0.002)), X, Y, w, h, (150, 175, 210) if snap else (215, 190, 160), light=False)
        self.outline(on, X, Y, w, h, col, 0.025)
        self.outline(add(surface, mul(Z, 0.003)), X, Y, w + 0.30 - 0.012, h + 0.30 - 0.012, (150, 150, 150), 0.006)   # catch area
        kind = "SNAP" if snap else "PLAIN"
        text = "%s  %s %g x %g" % (name, kind, w, h)
        lw = max(0.45, min(1.1, 0.05 * len(text), w + 0.1))
        dy = h / 2 + 0.17 + 0.06
        at = add(on, mul(Y, dy if label_at == "above" else -dy))
        self.label(at, X, Y, text, w=lw, h=lw / 8, bg=(25, 70, 160) if snap else (170, 90, 10))

    def spawn(self, name, pos, yaw):
        self.spawns.append({"name": name, "pos": pos, "yaw": yaw})

    def hotspot(self, name, pos, yaw):
        self.hotspots.append({"name": name, "pos": pos, "yaw": yaw})
        self.quad([pos[0], 0.006, pos[2]], [1, 0, 0], [0, 0, -1], 0.7, 0.7, (60, 200, 120), light=False)


# ── the label atlas ──────────────────────────────────────────────────────────────────────────────────────────────
ATLAS, CELL_W, CELL_H = 2048, 512, 64
def atlas_uv(i):
    cols = ATLAS // CELL_W
    cx, cy = i % cols, i // cols
    pad = 1.0 / ATLAS
    return (cx * CELL_W / ATLAS + pad, cy * CELL_H / ATLAS + pad, (cx + 1) * CELL_W / ATLAS - pad, (cy + 1) * CELL_H / ATLAS - pad)

def make_atlas(labels):
    img = Image.new("RGB", (ATLAS, ATLAS), (0, 0, 0))
    draw = ImageDraw.Draw(img)
    font = None
    for p in FONT_PATHS:
        if os.path.exists(p):
            font = ImageFont.truetype(p, 38)
            break
    font = font or ImageFont.load_default()
    cols = ATLAS // CELL_W
    for i, (text, fg, bg) in enumerate(labels):
        x, y = (i % cols) * CELL_W, (i // cols) * CELL_H
        if y + CELL_H > ATLAS:
            raise SystemExit("too many labels")
        draw.rectangle([x, y, x + CELL_W - 1, y + CELL_H - 1], fill=bg)
        bb = draw.textbbox((0, 0), text, font=font)
        tw = bb[2] - bb[0]
        draw.text((x + (CELL_W - tw) / 2 - bb[0], y + (CELL_H - (bb[3] - bb[1])) / 2 - bb[1]), text, font=font, fill=fg)
    import io
    out = io.BytesIO()
    img.save(out, "PNG")
    return out.getvalue()


# ── glTF (binary) ────────────────────────────────────────────────────────────────────────────────────────────────
def write_glb(scene, path):
    bin_ = bytearray()
    views, accessors = [], []

    def put(data, target=None):
        while len(bin_) % 4:
            bin_.append(0)
        off = len(bin_)
        bin_.extend(data)
        v = {"buffer": 0, "byteOffset": off, "byteLength": len(data)}
        if target:
            v["target"] = target
        views.append(v)
        return len(views) - 1

    def acc(values, comps, minmax=False):
        flat = [x for v in values for x in v]
        view = put(struct.pack("<%df" % len(flat), *flat), 34962)
        a = {"bufferView": view, "componentType": 5126, "count": len(values), "type": {2: "VEC2", 3: "VEC3", 4: "VEC4"}[comps]}
        if minmax:
            a["min"] = [min(v[k] for v in values) for k in range(comps)]
            a["max"] = [max(v[k] for v in values) for k in range(comps)]
        accessors.append(a)
        return len(accessors) - 1

    def idx(values):
        view = put(struct.pack("<%dI" % len(values), *values), 34963)
        accessors.append({"bufferView": view, "componentType": 5125, "count": len(values), "type": "SCALAR"})
        return len(accessors) - 1

    prims = []
    s = scene.solid
    prims.append({"attributes": {"POSITION": acc(s["p"], 3, True), "NORMAL": acc(s["n"], 3), "COLOR_0": acc(s["c"], 4)},
                  "indices": idx(s["i"]), "material": 0})
    materials = [{"name": "room", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1], "metallicFactor": 0, "roughnessFactor": 1}, "doubleSided": False}]
    images, textures = [], []
    if scene.text["p"]:
        t = scene.text
        png = make_atlas(scene.labels)
        images.append({"bufferView": put(png), "mimeType": "image/png"})
        textures.append({"source": 0, "sampler": 0})
        materials.append({"name": "labels", "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "baseColorFactor": [1, 1, 1, 1],
                                                                     "metallicFactor": 0, "roughnessFactor": 1}, "doubleSided": False})
        prims.append({"attributes": {"POSITION": acc(t["p"], 3, True), "NORMAL": acc(t["n"], 3), "COLOR_0": acc(t["c"], 4),
                                     "TEXCOORD_0": acc(t["uv"], 2)}, "indices": idx(t["i"]), "material": 1})
    gltf = {"asset": {"version": "2.0", "generator": "FrameStudio make_test_envs.py"}, "scene": 0, "scenes": [{"nodes": [0]}],
            "nodes": [{"mesh": 0, "name": "room"}], "meshes": [{"name": "room", "primitives": prims}],
            "materials": materials, "accessors": accessors, "bufferViews": views, "buffers": [{"byteLength": len(bin_)}]}
    if images:
        gltf.update({"images": images, "textures": textures, "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 33071, "wrapT": 33071}]})
    js = json.dumps(gltf, separators=(",", ":")).encode()
    while len(js) % 4:
        js += b" "
    while len(bin_) % 4:
        bin_.append(0)
    total = 12 + 8 + len(js) + 8 + len(bin_)
    with open(path, "wb") as f:
        f.write(struct.pack("<III", 0x46546C67, 2, total))
        f.write(struct.pack("<II", len(js), 0x4E4F534A) + js)
        f.write(struct.pack("<II", len(bin_), 0x004E4942) + bytes(bin_))


# ── the environments ─────────────────────────────────────────────────────────────────────────────────────────────
def desk(s, c, w, d, top=0.75, rgb=(150, 110, 75)):
    s.box([c[0], top - 0.02, c[2]], [w, 0.04, d], rgb)
    for dx in (-w / 2 + 0.05, w / 2 - 0.05):
        for dz in (-d / 2 + 0.05, d / 2 - 0.05):
            s.box([c[0] + dx, (top - 0.04) / 2, c[2] + dz], [0.05, top - 0.04, 0.05], (60, 60, 62))


def snap_basics():
    """The everyday cases: a TV wall, monitors side by side, a portrait zone, plain spots big and small, a desk."""
    s = Scene()
    W, D, H = 8.0, 6.0, 3.2
    s.room(W, D, H)
    fw = -D / 2   # front wall z
    s.label([0, 2.9, fw + 0.01], [1, 0, 0], [0, 1, 0], "APP SPOTS 1: SNAP BASICS", w=1.6, h=0.2, bg=(30, 30, 34))
    s.spot("A1 TV", [0, 1.75, fw], [1, 0, 0], [0, 0, 1], 2.4, 1.35, True)
    s.spot("A2", [-2.65, 1.5, fw], [1, 0, 0], [0, 0, 1], 1.6, 0.9, True)
    s.spot("A3", [2.65, 1.5, fw], [1, 0, 0], [0, 0, 1], 1.6, 0.9, True)
    s.spot("A4 small", [-1.2, 0.55, fw], [1, 0, 0], [0, 0, 1], 0.8, 0.45, True, label_at="below")
    s.spot("A5 plain", [1.2, 0.55, fw], [1, 0, 0], [0, 0, 1], 0.8, 0.45, False, label_at="below")
    lw = -W / 2   # left wall x
    s.spot("B1 plain big", [lw, 1.6, -0.6], [0, 0, 1], [1, 0, 0], 3.0, 1.5, False)
    s.spot("B2 portrait", [lw, 1.45, 1.9], [0, 0, 1], [1, 0, 0], 0.6, 1.1, True)
    rw = W / 2
    s.spot("C1", [rw, 1.5, -1.2], [0, 0, -1], [-1, 0, 0], 1.6, 0.9, True)
    s.spot("C2 plain small", [rw, 1.4, 1.3], [0, 0, -1], [-1, 0, 0], 0.5, 0.3, False)
    # the desk: a plain spot lying on it (its top away from you), a snap zone on a stand leaning back 20 degrees
    desk(s, [0, 0, -0.9], 1.8, 0.8)
    s.spot("D1 desk", [0, 0.75, -0.75], [1, 0, 0], [0, 1, 0], 1.0, 0.45, False, label_at="below")
    t = math.radians(20)
    zt = [0, math.sin(t), math.cos(t)]           # the stand's face: back 20 degrees from upright
    yt = [0, math.cos(t), -math.sin(t)]
    sc = [0, 1.12, -1.18]
    s.quad(add(sc, mul(zt, -0.012)), [1, 0, 0], yt, 1.0, 0.62, (55, 55, 60))
    s.box([0, 0.86, -1.22], [0.08, 0.22, 0.08], (55, 55, 60))
    s.spot("D2 stand", sc, [1, 0, 0], zt, 0.9, 0.5, True)
    s.spawn("Start", [0, 0, 1.2], 0.0)
    s.hotspot("Side", [-2.4, 0, 1.6], math.radians(90))
    return s


def edge_cases():
    """The odd ones: ceiling, floor, corner, angled, tiny, huge, high, far, crowded, a board just in front of a wall."""
    s = Scene()
    W, D, H = 12.0, 12.0, 5.0
    s.room(W, D, H, wall=(188, 192, 198))
    fw, lw, rw, bw = -D / 2, -W / 2, W / 2, D / 2
    s.label([0, 4.6, fw + 0.01], [1, 0, 0], [0, 1, 0], "APP SPOTS 2: EDGE CASES", w=1.8, h=0.22, bg=(30, 30, 34))
    # huge (8 m: the most a spot is) and tiny (0.2 m: the least) on the front wall
    s.spot("E1 huge", [0, 2.6, fw], [1, 0, 0], [0, 0, 1], 8.0, 3.6, True, label_at="below")
    s.spot("E2 tiny", [5.0, 1.4, fw], [1, 0, 0], [0, 0, 1], 0.2, 0.2, True, label_at="below")
    # two snap zones 10 cm apart: their catch areas overlap (the first listed wins a tie)
    s.spot("E3 crowd L", [-2.3, 1.4, bw], [-1, 0, 0], [0, 0, -1], 1.2, 0.7, True)
    s.spot("E4 crowd R", [-3.6, 1.4, bw], [-1, 0, 0], [0, 0, -1], 1.2, 0.7, True, label_at="below")
    # high up (4.3 m) on the back wall
    s.spot("E5 high", [2.5, 4.2, bw], [-1, 0, 0], [0, 0, -1], 1.6, 0.9, True, label_at="below")
    # a corner: one zone on each wall, meeting there
    s.spot("F1 corner L", [rw - 0.85, 1.5, fw], [1, 0, 0], [0, 0, 1], 1.4, 0.8, True, label_at="below")
    s.spot("F2 corner R", [rw, 1.5, fw + 0.85], [0, 0, -1], [-1, 0, 0], 1.4, 0.8, True, label_at="below")
    # a free-standing wall turned 45 degrees
    a = math.radians(45)
    Xa, Za = [math.cos(a), 0, -math.sin(a)], [math.sin(a), 0, math.cos(a)]
    pc = [-3.0, 1.4, -2.0]
    s.box([pc[0] - Za[0] * 0.05, 1.25, pc[2] - Za[2] * 0.05], [2.2, 2.5, 0.1], (170, 175, 185), yaw=a)
    s.spot("F3 45deg", pc, Xa, Za, 1.6, 0.9, True)
    # a board standing 25 cm in front of the left wall, its own (plain) spot: let go near it, near the wall beside it
    s.spot("G1 wall", [lw, 1.5, 2.0], [0, 0, 1], [1, 0, 0], 2.4, 1.35, True)
    bx = lw + 0.25
    s.box([bx - 0.015, 1.45, 2.0], [0.03, 0.7, 1.0], (90, 70, 55))
    s.box([bx - 0.015, 0.55, 2.0], [0.05, 1.1, 0.05], (60, 60, 62))
    s.spot("G2 board", [bx, 1.45, 2.0], [0, 0, 1], [1, 0, 0], 0.9, 0.6, False, label_at="below")
    # a bed under a lowered ceiling panel (lying down: a window overhead), and a floor spot
    s.box([3.0, 0.25, 2.8], [1.6, 0.5, 2.2], (110, 120, 150))
    s.box([3.0, 0.55, 1.85], [1.4, 0.12, 0.4], (230, 230, 235))   # pillow (head toward -z)
    s.box([3.0, 2.65, 2.8], [2.6, 0.06, 2.4], (215, 215, 212))
    for dx in (-1.25, 1.25):
        for dz in (-1.15, 1.15):
            s.box([3.0 + dx, 3.85, 2.8 + dz], [0.04, 2.3, 0.04], (80, 80, 82))
    s.spot("H1 ceiling", [3.0, 2.62, 2.9], [1, 0, 0], [0, -1, 0], 2.0, 1.2, True)
    s.spot("H2 floor", [-1.0, 0.0, 4.2], [1, 0, 0], [0, 1, 0], 1.5, 1.0, False)
    # far away: the back corner, 11 m from the start
    s.spot("J1 far", [lw, 1.6, -4.8], [0, 0, 1], [1, 0, 0], 1.6, 0.9, True)
    s.spawn("Start", [2.0, 0, 4.6], math.radians(15))
    s.hotspot("Bed", [1.6, 0, 2.8], math.radians(-90))
    s.hotspot("Board", [-3.6, 0, 2.0], math.radians(90))
    return s


def multi_monitor():
    """Layouts: a curved wall of 5 + 3 monitor zones at a desk, and a lounge with a big TV 7 m away (teleport there)."""
    s = Scene()
    W, D, H = 14.0, 10.0, 3.4
    s.room(W, D, H, wall=(200, 196, 188))
    s.label([-3.5, 3.1, -D / 2 + 0.01], [1, 0, 0], [0, 1, 0], "APP SPOTS 3: MONITORS & LAYOUTS", w=2.0, h=0.24, bg=(30, 30, 34))
    seat = [-3.5, 0, 0.6]                   # where you sit; the zones face it
    R = 1.6                                 # (the zones 33 degrees apart: 0.9 m between centres, 0.8 m wide)
    desk(s, [seat[0], 0, seat[2] - 0.75], 2.4, 0.9)
    s.box([seat[0], 0.25, seat[2] + 0.1], [0.55, 0.5, 0.55], (50, 50, 55))   # stool
    for row, (yc, tilt, angles) in enumerate(((1.2, 0, (-66, -33, 0, 33, 66)), (1.86, 12, (-33, 0, 33)))):
        for k, deg in enumerate(angles):
            a = math.radians(deg)
            out = [-math.sin(a), 0, math.cos(a)]          # from the panel back toward the seat
            pos = [seat[0] + math.sin(a) * R, yc, seat[2] - math.cos(a) * R]
            X = [math.cos(a), 0, math.sin(a)]
            t = math.radians(tilt)
            Z = norm(add(mul(out, math.cos(t)), [0, -math.sin(t), 0]))   # upper row tipped down toward you
            Y = cross(Z, X)
            s.quad(add(pos, mul(Z, -0.02)), X, Y, 0.86, 0.51, (45, 45, 50))
            if row == 0: s.box(add(pos, add(mul(Z, -0.06), [0, -0.6, 0])), [0.05, 0.75, 0.05], (45, 45, 50))
            else: s.box(add(pos, add(mul(Z, -0.06), [0, 0.6, 0])), [0.05, 0.75, 0.05], (45, 45, 50))
            name = ("M%d" % (k + 1)) if row == 0 else ("U%d" % (k + 1))
            s.spot(name, pos, X, Z, 0.8, 0.45, True, label_at="below" if row == 0 else "above")
    # the lounge: a sofa facing a TV wall
    tvz = D / 2
    s.spot("L1 TV", [4.0, 1.7, tvz], [-1, 0, 0], [0, 0, -1], 2.8, 1.6, True)
    s.spot("L2 side", [6.99 - 0.0, 1.5, 2.2], [0, 0, -1], [-1, 0, 0], 1.2, 0.7, True)
    s.box([4.0, 0.25, 1.4], [2.4, 0.5, 0.9], (120, 80, 70))
    s.box([4.0, 0.65, 0.98], [2.4, 0.5, 0.18], (120, 80, 70))
    s.box([4.0, 0.2, 3.0], [1.0, 0.4, 0.6], (140, 100, 70))     # coffee table
    s.spot("L3 table", [4.0, 0.4, 3.0], [-1, 0, 0], [0, 1, 0], 0.8, 0.45, False)
    # a standing counter between them (a plain spot, upright on its back panel)
    s.box([0.8, 0.5, -3.6], [2.0, 1.0, 0.6], (170, 170, 175))
    s.box([0.8, 1.35, -3.88], [2.0, 0.7, 0.04], (120, 120, 125))
    s.spot("K1 counter", [0.8, 1.35, -3.86], [1, 0, 0], [0, 0, 1], 1.4, 0.5, False)
    s.spawn("Desk", [seat[0], 0, seat[2] + 0.15], 0.0)
    s.spawn("Lounge", [4.0, 0, 0.6], math.radians(180))
    s.hotspot("Lounge", [4.0, 0, 0.3], math.radians(180))
    s.hotspot("Desk", [seat[0], 0, seat[2] + 0.4], 0.0)
    s.hotspot("Counter", [0.8, 0, -2.6], 0.0)
    return s


ENVS = [("FH Test - App Spots 1 Snap Basics", snap_basics, (0, 1.6, 1.2, 0, -5)),
        ("FH Test - App Spots 2 Edge Cases", edge_cases, (2.0, 1.6, 4.6, 15, 0)),
        ("FH Test - App Spots 3 Monitors", multi_monitor, (-3.5, 1.5, 1.6, 0, 0))]


def world_json(s):
    pts = lambda L: [{"name": p["name"], "pos": p["pos"], "yaw": p["yaw"]} for p in L]
    return json.dumps({"format": "fenv-world", "version": 3, "spawns": pts(s.spawns), "hotspots": pts(s.hotspots)}, indent=1)


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 2
    out = os.path.abspath(args[0])
    tool = "fenv-tool"
    frame_home = None
    for i, a in enumerate(args):
        if a == "--fenv-tool": tool = args[i + 1]
        if a == "--frame-home": frame_home = args[i + 1]
    work = os.path.join(out, ".work")
    os.makedirs(work, exist_ok=True)
    for name, make, cam in ENVS:
        s = make()
        glb = os.path.join(work, name + ".glb")
        write_glb(s, glb)
        edits = os.path.join(work, name + ".edits.json")
        with open(edits, "w") as f:
            json.dump({"home": name + ".fenv", "objects": [], "title": name, "appSpots": s.spots}, f, indent=1)
        fenv = os.path.join(out, name + ".fenv")
        cmd = [tool, "pack", fenv, "--name", name, "--edits", edits]
        if frame_home:   # a picture of it, from where you start
            ppm, png = os.path.join(work, name + ".ppm"), os.path.join(work, name + ".png")
            env = dict(os.environ, FH_FRAMES="30")
            r = subprocess.run([frame_home, "--snapshot", ppm, "--cam", ",".join("%g" % v for v in cam), "--size", "640", glb],
                               env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode == 0 and os.path.exists(ppm):
                Image.open(ppm).convert("RGB").resize((480, 270), Image.LANCZOS, box=(0, 80, 640, 440)).save(png)
                cmd += ["--thumb", png]
        r = subprocess.run(cmd + [glb], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if r.returncode != 0:
            print(r.stdout)
            raise SystemExit("fenv-tool pack failed for " + name)
        with open(fenv + ".world.json", "w") as f:
            f.write(world_json(s))
        print("%s: %d spots (%d snap), %d spawns, %d teleport spots" % (name, len(s.spots), sum(1 for p in s.spots if p["snap"]),
                                                                       len(s.spawns), len(s.hotspots)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
