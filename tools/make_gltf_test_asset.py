"""Generates the glTF render-test asset in three containers.

    py tools/make_gltf_test_asset.py

Writes to assets/gltf/:
    test_scene.gltf + test_scene.bin + *.png   JSON with external files
    test_scene.glb                             binary container, images in bufferViews
    test_scene_embedded.gltf                   JSON with base64 data URIs

All three describe the same scene, so they must load and render identically.
Everything here is generated, so the asset is ours to commit.

What the scene exercises (each item is something a loader can get wrong):
  - node hierarchy: a matrix node, TRS nodes, non-uniform scale on a parent
    whose child compensates for it, a rotated child of that parent (shear), a
    mirrored node (negative scale flips the triangle winding)
  - a primitive with POSITION only: no normals, no indices, no material,
    drawn plain and mirrored
  - interleaved vertex data (byteStride), several accessors in one bufferView
    (accessor byteOffset), accessors shared between two meshes
  - unsigned byte, short and int indices; normalized unsigned byte colours and
    normalized unsigned short texture coordinates
  - a mesh with two primitives and two materials
  - textures: sRGB base colour, linear normal map, one linear ORM image used as
    both occlusion (R) and metallic-roughness (G, B)
  - tangents supplied in the file (slab) and tangents the loader must compute
    (cutout quad, double-sided quad, mirrored cube), all bump-mapped with one
    normal map
  - alpha mask, and a double-sided quad whose front faces away from the camera
"""

import base64
import json
import math
import os
import struct
import zlib

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "assets", "gltf")

# glTF constants
FLOAT, UBYTE, USHORT, UINT = 5126, 5121, 5123, 5125
ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER = 34962, 34963


# ---------------------------------------------------------------------------
# Small vector helpers
# ---------------------------------------------------------------------------

def add(a, b): return [a[i] + b[i] for i in range(3)]
def sub(a, b): return [a[i] - b[i] for i in range(3)]
def mul(a, s): return [a[i] * s for i in range(3)]
def dot(a, b): return sum(a[i] * b[i] for i in range(3))
def cross(a, b): return [a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0]]
def norm(a):
    l = math.sqrt(dot(a, a))
    return [x / l for x in a]


def quat_y(degrees):
    """Rotation about +Y as a glTF quaternion [x, y, z, w]."""
    h = math.radians(degrees) / 2
    return [0.0, math.sin(h), 0.0, math.cos(h)]


def quat_z(degrees):
    """Rotation about +Z as a glTF quaternion [x, y, z, w]."""
    h = math.radians(degrees) / 2
    return [0.0, 0.0, math.sin(h), math.cos(h)]


# ---------------------------------------------------------------------------
# PNG writer (8-bit RGB or RGBA, no filtering)
# ---------------------------------------------------------------------------

def png(width, height, channels, pixel):
    """pixel(x, y) -> tuple of `channels` ints; y = 0 is the top row."""
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter type: none
        for x in range(width):
            raw.extend(pixel(x, y))

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    color_type = 2 if channels == 3 else 6
    header = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b""))


def make_images():
    s = 64

    def checker(x, y):
        light = ((x // 8) + (y // 8)) % 2 == 0
        return (220, 208, 186) if light else (64, 86, 120)

    def bumps(x, y):
        # A 4x4 grid of domes. Tangent-space normal: +X right, +Y image-up, +Z out.
        cx = (x % 16 + 0.5) / 8.0 - 1.0          # -1..1 across a cell, rightward
        cy = -((y % 16 + 0.5) / 8.0 - 1.0)       # -1..1, *upward* in the image
        r2 = cx * cx + cy * cy
        nx = ny = 0.0
        if r2 < 0.64:                             # dome of radius 0.8 cells
            h = math.sqrt(0.64 - r2)
            nx, ny = cx / h * 0.6, cy / h * 0.6   # slope of the dome, softened
        n = norm([nx, ny, 1.0])
        return tuple(int(round((c * 0.5 + 0.5) * 255)) for c in n)

    def orm(x, y):
        # R occlusion (1), G roughness: smooth left half, rough right half,
        # B metallic: metal top half, dielectric bottom half.
        rough = 40 if x < s // 2 else 210
        metal = 255 if y < s // 2 else 0
        return (255, rough, metal)

    def leaf(x, y):
        # A disc with a ring of holes; alpha is the shape.
        dx, dy = (x + 0.5) / s - 0.5, (y + 0.5) / s - 0.5
        r = math.hypot(dx, dy)
        a = math.atan2(dy, dx)
        hole = abs(r - 0.28) < 0.06 and math.cos(a * 6) > 0.5
        inside = r < 0.46 and not hole
        return (70, 150, 60, 255 if inside else 0)

    return [
        ("checker.png", "image/png", png(s, s, 3, checker)),
        ("bumps_normal.png", "image/png", png(s, s, 3, bumps)),
        ("orm.png", "image/png", png(s, s, 3, orm)),
        ("leaf_mask.png", "image/png", png(s, s, 4, leaf)),
    ]


# ---------------------------------------------------------------------------
# Geometry
# ---------------------------------------------------------------------------

def fix_winding(positions, indices, outward):
    """Orders each triangle counter-clockwise when seen from outward(centroid)."""
    out = []
    for t in range(0, len(indices), 3):
        a, b, c = indices[t:t + 3]
        n = cross(sub(positions[b], positions[a]), sub(positions[c], positions[a]))
        centroid = mul(add(add(positions[a], positions[b]), positions[c]), 1 / 3)
        out += [a, b, c] if dot(n, outward(centroid)) > 0 else [a, c, b]
    return out


def face_quad(center, normal, u_axis, v_axis, size_u, size_v):
    """Four corners in UV order (0,0) (1,0) (1,1) (0,1). v_axis points image-down."""
    pos, uv = [], []
    for (u, v) in [(0, 0), (1, 0), (1, 1), (0, 1)]:
        p = add(add(center, mul(u_axis, (u - 0.5) * size_u)), mul(v_axis, (v - 0.5) * size_v))
        pos.append(p)
        uv.append([float(u), float(v)])
    # glTF tangent: T along +u, w chosen so B = cross(N, T) * w points image-up (-v_axis)
    w = 1.0 if dot(cross(normal, u_axis), mul(v_axis, -1)) > 0 else -1.0
    return pos, uv, [list(u_axis) + [w]] * 4


def cube():
    faces = [  # normal, u axis, v axis (image down)
        ([1, 0, 0], [0, 0, -1], [0, -1, 0]),
        ([-1, 0, 0], [0, 0, 1], [0, -1, 0]),
        ([0, 1, 0], [1, 0, 0], [0, 0, 1]),
        ([0, -1, 0], [1, 0, 0], [0, 0, -1]),
        ([0, 0, 1], [1, 0, 0], [0, -1, 0]),
        ([0, 0, -1], [-1, 0, 0], [0, -1, 0]),
    ]
    P, N, UV, T, I = [], [], [], [], []
    for n, u, v in faces:
        p, uv, t = face_quad(mul(n, 0.5), n, u, v, 1.0, 1.0)
        base = len(P)
        P += p; UV += uv; T += t; N += [list(map(float, n))] * 4
        I += [base, base + 1, base + 2, base, base + 2, base + 3]
    I = fix_winding(P, I, lambda c: c)   # outward = away from the centre
    return P, N, UV, T, I


def sphere(lat=24, lon=48, phase_degrees=0.0):
    """UV sphere, v = 0 at the north pole. u = 0.5 sits at azimuth phase_degrees."""
    P, N, UV, I = [], [], [], []
    for j in range(lat + 1):
        theta = math.pi * j / lat
        for i in range(lon + 1):
            u = i / lon
            phi = 2 * math.pi * (u - 0.5) + math.radians(phase_degrees)
            n = [math.sin(theta) * math.cos(phi), math.cos(theta), math.sin(theta) * math.sin(phi)]
            P.append(n); N.append(n); UV.append([u, j / lat])
    for j in range(lat):
        for i in range(lon):
            a = j * (lon + 1) + i
            b = a + lon + 1
            if j != 0:
                I += [a, b, a + 1]
            if j != lat - 1:
                I += [a + 1, b, b + 1]
    I = fix_winding(P, I, lambda c: c)
    return P, N, UV, I


# ---------------------------------------------------------------------------
# Buffer builder
# ---------------------------------------------------------------------------

class Builder:
    def __init__(self):
        self.bin = bytearray()
        self.views, self.accessors = [], []

    def align(self, n=4):
        while len(self.bin) % n:
            self.bin.append(0)

    def view(self, data, target=None, stride=None):
        self.align()
        v = {"buffer": 0, "byteOffset": len(self.bin), "byteLength": len(data)}
        if target: v["target"] = target
        if stride: v["byteStride"] = stride
        self.bin += data
        self.views.append(v)
        return len(self.views) - 1

    def accessor(self, view, comp, count, type_, offset=0, normalized=False, minmax=None):
        a = {"bufferView": view, "componentType": comp, "count": count, "type": type_}
        if offset: a["byteOffset"] = offset
        if normalized: a["normalized"] = True
        if minmax:
            a["min"], a["max"] = minmax
        self.accessors.append(a)
        return len(self.accessors) - 1


def f32(x):
    """Rounds a Python double to the float32 the buffer actually stores."""
    return struct.unpack("<f", struct.pack("<f", x))[0]


def bounds(points):
    # min/max must equal the stored float32 values exactly, so round first
    return ([f32(min(p[i] for p in points)) for i in range(3)], [f32(max(p[i] for p in points)) for i in range(3)])


def build():
    b = Builder()

    # ---- Cube, interleaved: POSITION, NORMAL, TEXCOORD_0, TANGENT (48-byte stride)
    cP, cN, cUV, cT, cI = cube()
    inter = bytearray()
    for i in range(len(cP)):
        inter += struct.pack("<3f3f2f4f", *cP[i], *cN[i], *cUV[i], *cT[i])
    v_cube = b.view(inter, ARRAY_BUFFER, stride=48)
    a_cube_pos = b.accessor(v_cube, FLOAT, 24, "VEC3", 0, minmax=bounds(cP))
    a_cube_nrm = b.accessor(v_cube, FLOAT, 24, "VEC3", 12)
    a_cube_uv = b.accessor(v_cube, FLOAT, 24, "VEC2", 24)
    a_cube_tan = b.accessor(v_cube, FLOAT, 24, "VEC4", 32)
    a_cube_idx16 = b.accessor(b.view(struct.pack("<36H", *cI), ELEMENT_ARRAY_BUFFER), USHORT, 36, "SCALAR")

    # ---- Mirrored cube extras: normalized u8 colours, normalized u16 UVs, u8 indices
    face_colors = [(230, 80, 60), (60, 160, 230), (240, 200, 60), (120, 120, 120), (90, 200, 110), (200, 90, 200)]
    colors = bytearray()
    for f in range(6):
        for _ in range(4):
            colors += bytes(face_colors[f]) + b"\xff"
    a_col = b.accessor(b.view(colors, ARRAY_BUFFER), UBYTE, 24, "VEC4", normalized=True)
    uv16 = b"".join(struct.pack("<2H", round(u * 65535), round(v * 65535)) for u, v in cUV)
    a_uv16 = b.accessor(b.view(uv16, ARRAY_BUFFER), USHORT, 24, "VEC2", normalized=True)
    a_idx8 = b.accessor(b.view(bytes(cI), ELEMENT_ARRAY_BUFFER), UBYTE, 36, "SCALAR")

    # ---- Sphere: separate (non-interleaved) views, u32 indices.
    # u = 0.5 should face the camera, so both rough and smooth halves show.
    # Azimuth here is atan2(z, x); the viewer's camera sits at +x, +z (azimuth 45).
    # The ball's world rotation is 25 (root) + 45 (pillar) = 70 degrees about +Y,
    # which lowers every azimuth by 70, so local azimuth 45 + 70 ends up at 45.
    sP, sN, sUV, sI = sphere(phase_degrees=45 + 70)
    a_sph_pos = b.accessor(b.view(b"".join(struct.pack("<3f", *p) for p in sP), ARRAY_BUFFER), FLOAT, len(sP), "VEC3",
                           minmax=bounds(sP))
    a_sph_nrm = b.accessor(b.view(b"".join(struct.pack("<3f", *n) for n in sN), ARRAY_BUFFER), FLOAT, len(sN), "VEC3")
    a_sph_uv = b.accessor(b.view(b"".join(struct.pack("<2f", *t) for t in sUV), ARRAY_BUFFER), FLOAT, len(sUV), "VEC2")
    a_sph_idx = b.accessor(b.view(struct.pack("<%dI" % len(sI), *sI), ELEMENT_ARRAY_BUFFER), UINT, len(sI), "SCALAR")

    # ---- Sign: two quads sharing views, told apart by accessor byteOffset.
    # Quad A faces +z (toward the camera); quad B faces -z (away from it).
    qa_p, qa_uv, _ = face_quad([-0.55, 0.0, 0.0], [0, 0, 1], [1, 0, 0], [0, -1, 0], 1.0, 1.0)
    qb_p, qb_uv, _ = face_quad([0.55, 0.0, 0.0], [0, 0, -1], [-1, 0, 0], [0, -1, 0], 1.0, 1.0)
    qa_i = fix_winding(qa_p, [0, 1, 2, 0, 2, 3], lambda c: [0, 0, 1])
    qb_i = fix_winding(qb_p, [0, 1, 2, 0, 2, 3], lambda c: [0, 0, -1])
    # A vertex bufferView shared by several accessors must state its byteStride.
    v_qpos = b.view(b"".join(struct.pack("<3f", *p) for p in qa_p + qb_p), ARRAY_BUFFER, stride=12)
    v_qnrm = b.view(b"".join(struct.pack("<3f", *n) for n in [[0, 0, 1]] * 4 + [[0, 0, -1]] * 4), ARRAY_BUFFER,
                    stride=12)
    v_quv = b.view(b"".join(struct.pack("<2f", *t) for t in qa_uv + qb_uv), ARRAY_BUFFER, stride=8)
    v_qidx = b.view(struct.pack("<12H", *(qa_i + qb_i)), ELEMENT_ARRAY_BUFFER)
    a_qa_pos = b.accessor(v_qpos, FLOAT, 4, "VEC3", 0, minmax=bounds(qa_p))
    a_qb_pos = b.accessor(v_qpos, FLOAT, 4, "VEC3", 48, minmax=bounds(qb_p))
    a_qa_nrm = b.accessor(v_qnrm, FLOAT, 4, "VEC3", 0)
    a_qb_nrm = b.accessor(v_qnrm, FLOAT, 4, "VEC3", 48)
    a_qa_uv = b.accessor(v_quv, FLOAT, 4, "VEC2", 0)
    a_qb_uv = b.accessor(v_quv, FLOAT, 4, "VEC2", 32)
    a_qa_idx = b.accessor(v_qidx, USHORT, 6, "SCALAR", 0)
    a_qb_idx = b.accessor(v_qidx, USHORT, 6, "SCALAR", 12)

    # ---- Tent: a lopsided tetrahedron with POSITION only. No NORMAL (the loader
    # must make flat normals), no indices (draw vertices in order), no material
    # (glTF's default material). Drawn twice, once mirrored.
    tA, tB, tC, tD = [0, 0, 0], [1, 0, 0], [0.2, 0, 0.8], [0.3, 1.0, 0.25]
    tent_tris = [[tA, tB, tC], [tA, tB, tD], [tB, tC, tD], [tC, tA, tD]]
    centre = [sum(p[i] for p in (tA, tB, tC, tD)) / 4 for i in range(3)]
    tent = []
    for tri in tent_tris:
        order = fix_winding(tri, [0, 1, 2], lambda c: sub(c, centre))
        tent += [tri[k] for k in order]
    a_tent = b.accessor(b.view(b"".join(struct.pack("<3f", *p) for p in tent), ARRAY_BUFFER), FLOAT, len(tent),
                        "VEC3", minmax=bounds(tent))

    cube_attrs = {"POSITION": a_cube_pos, "NORMAL": a_cube_nrm, "TEXCOORD_0": a_cube_uv, "TANGENT": a_cube_tan}
    meshes = [
        {"name": "slab", "primitives": [{"attributes": cube_attrs, "indices": a_cube_idx16, "material": 0}]},
        # Same accessors as the slab, different material
        {"name": "pillar", "primitives": [{"attributes": cube_attrs, "indices": a_cube_idx16, "material": 1}]},
        {"name": "ball", "primitives": [{"attributes": {"POSITION": a_sph_pos, "NORMAL": a_sph_nrm,
                                                        "TEXCOORD_0": a_sph_uv},
                                         "indices": a_sph_idx, "material": 2}]},
        {"name": "painted_cube", "primitives": [{"attributes": {"POSITION": a_cube_pos, "NORMAL": a_cube_nrm,
                                                                "COLOR_0": a_col, "TEXCOORD_0": a_uv16},
                                                 "indices": a_idx8, "material": 3}]},
        {"name": "sign", "primitives": [
            # No TANGENT: the loader must compute tangents for the normal map
            {"attributes": {"POSITION": a_qa_pos, "NORMAL": a_qa_nrm, "TEXCOORD_0": a_qa_uv},
             "indices": a_qa_idx, "material": 4},
            {"attributes": {"POSITION": a_qb_pos, "NORMAL": a_qb_nrm, "TEXCOORD_0": a_qb_uv},
             "indices": a_qb_idx, "material": 5},
        ]},
        {"name": "tent", "primitives": [{"attributes": {"POSITION": a_tent}}]},
    ]

    materials = [
        {"name": "checker_bumps",
         "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicFactor": 0.0, "roughnessFactor": 0.7},
         "normalTexture": {"index": 1, "scale": 1.0}},
        {"name": "blue_plastic",
         "pbrMetallicRoughness": {"baseColorFactor": [0.2, 0.35, 0.8, 1.0], "metallicFactor": 0.0,
                                  "roughnessFactor": 0.35}},
        {"name": "orm_gold",
         "pbrMetallicRoughness": {"baseColorFactor": [1.0, 0.78, 0.34, 1.0],
                                  "metallicRoughnessTexture": {"index": 2}},
         "occlusionTexture": {"index": 2, "strength": 1.0}},
        # Bumps on the mirrored cube: computed tangents, and a mirror flips the
        # bitangent's handedness, so the loader must negate tangent w there
        {"name": "vertex_colored", "pbrMetallicRoughness": {"metallicFactor": 0.0, "roughnessFactor": 0.6},
         "normalTexture": {"index": 1}},
        {"name": "cutout",
         "pbrMetallicRoughness": {"baseColorTexture": {"index": 3}, "metallicFactor": 0.0, "roughnessFactor": 0.8},
         "normalTexture": {"index": 1}, "alphaMode": "MASK", "alphaCutoff": 0.5},
        {"name": "two_sided",
         "pbrMetallicRoughness": {"baseColorFactor": [0.85, 0.2, 0.15, 1.0], "metallicFactor": 0.0,
                                  "roughnessFactor": 0.5},
         # Bumps with computed tangents on a large, well-lit surface (the cutout is
         # too small and dim for a wrong tangent sign to show), seen from its back face
         "normalTexture": {"index": 1},
         "emissiveFactor": [0.05, 0.01, 0.0], "doubleSided": True},
    ]

    c, s = math.cos(math.radians(25)), math.sin(math.radians(25))
    root_matrix = [c, 0, -s, 0,  0, 1, 0, 0,  s, 0, c, 0,  0, 0, 0, 1]   # column-major rotation of 25 deg about +Y

    nodes = [
        {"name": "root", "matrix": root_matrix, "children": [1, 2, 4, 5, 7, 8]},
        {"name": "slab", "mesh": 0, "translation": [0, -0.1, 0], "scale": [3.0, 0.2, 2.0]},
        {"name": "pillar", "mesh": 1, "translation": [-0.9, 0.5, -0.2], "rotation": quat_y(45),
         "scale": [0.5, 1.0, 0.5], "children": [3, 6]},
        # Undo the parent's non-uniform scale so the ball stays round: 0.6 / (0.5, 1, 0.5)
        {"name": "ball", "mesh": 2, "translation": [0, 1.05, 0], "scale": [1.2, 0.6, 1.2]},
        # Negative x scale mirrors the cube and reverses its triangle winding
        {"name": "mirrored_cube", "mesh": 3, "translation": [0.9, 0.3, 0.45], "rotation": quat_y(20),
         "scale": [-0.6, 0.6, 0.6]},
        {"name": "sign", "mesh": 4, "translation": [0.35, 0.55, -0.6], "rotation": quat_y(-15)},
        # Shear: a rotated child of a non-uniformly scaled parent. Its world matrix
        # is not translation-rotation-scale, so the block comes out as a slanted
        # parallelogram. A loader that composes TRS components instead of
        # multiplying matrices draws it as a plain rotated box.
        {"name": "sheared_block", "mesh": 1, "translation": [1.0, -0.1, 0.0], "rotation": quat_z(35),
         "scale": [0.8, 0.25, 0.5]},
        {"name": "tent", "mesh": 5, "translation": [-1.35, 0.0, 0.45], "scale": [0.35, 0.35, 0.35]},
        # The same tent mirrored: flat normals must come from the file's winding,
        # and the winding is reversed afterwards
        {"name": "tent_mirrored", "mesh": 5, "translation": [-0.35, 0.0, 0.75], "scale": [-0.35, 0.35, 0.35]},
    ]

    return b, meshes, materials, nodes


def document(b, meshes, materials, nodes, buffer_entry, images_json):
    return {
        "asset": {"version": "2.0", "generator": "vkeng tools/make_gltf_test_asset.py"},
        "scene": 0,
        "scenes": [{"name": "gltf_test", "nodes": [0]}],
        "nodes": nodes,
        "meshes": meshes,
        "materials": materials,
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497}],
        "textures": [{"source": i, "sampler": 0} for i in range(4)],
        "images": images_json,
        "accessors": b.accessors,
        "bufferViews": b.views,
        "buffers": [buffer_entry],
    }


def main():
    os.makedirs(OUT, exist_ok=True)
    images = make_images()

    # 1. JSON + external .bin + external PNGs
    b, meshes, materials, nodes = build()
    b.align()
    with open(os.path.join(OUT, "test_scene.bin"), "wb") as f:
        f.write(b.bin)
    for name, _, data in images:
        with open(os.path.join(OUT, name), "wb") as f:
            f.write(data)
    doc = document(b, meshes, materials, nodes, {"uri": "test_scene.bin", "byteLength": len(b.bin)},
                   [{"uri": name} for name, _, _ in images])
    with open(os.path.join(OUT, "test_scene.gltf"), "w", newline="\n") as f:
        json.dump(doc, f, indent=1)

    # 2. Everything embedded as base64 data URIs
    def data_uri(mime, data):
        return "data:%s;base64,%s" % (mime, base64.b64encode(data).decode("ascii"))
    doc = document(b, meshes, materials, nodes,
                   {"uri": data_uri("application/octet-stream", bytes(b.bin)), "byteLength": len(b.bin)},
                   [{"uri": data_uri(mime, data)} for _, mime, data in images])
    with open(os.path.join(OUT, "test_scene_embedded.gltf"), "w", newline="\n") as f:
        json.dump(doc, f, indent=1)

    # 3. .glb: images move into bufferViews of the single BIN chunk
    b, meshes, materials, nodes = build()
    images_json = []
    for name, mime, data in images:
        images_json.append({"name": name, "bufferView": b.view(data), "mimeType": mime})
    b.align()
    doc = document(b, meshes, materials, nodes, {"byteLength": len(b.bin)}, images_json)
    json_bytes = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    json_bytes += b" " * (-len(json_bytes) % 4)     # JSON chunk pads with spaces
    bin_bytes = bytes(b.bin) + b"\0" * (-len(b.bin) % 4)
    total = 12 + 8 + len(json_bytes) + 8 + len(bin_bytes)
    with open(os.path.join(OUT, "test_scene.glb"), "wb") as f:
        f.write(struct.pack("<4sII", b"glTF", 2, total))
        f.write(struct.pack("<I4s", len(json_bytes), b"JSON") + json_bytes)
        f.write(struct.pack("<I4s", len(bin_bytes), b"BIN\0") + bin_bytes)

    for name in sorted(os.listdir(OUT)):
        print("%-28s %8d bytes" % (name, os.path.getsize(os.path.join(OUT, name))))


if __name__ == "__main__":
    main()
