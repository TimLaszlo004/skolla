#!/usr/bin/env python3
"""
Generates all 3D glTF 2.0 (.glb) assets (including an embedded PNG floor tile
texture) and procedural .wav music & SFX for the Vampire Survivors meta-engine
demo. Zero external Python packages required (stdlib only).
"""

import json
import math
import os
import struct
import wave
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS_DIR = os.path.join(ROOT, "assets")
AUDIO_DIR = os.path.join(ROOT, "audio")


# ---------------------------------------------------------------------------
# Minimal PNG encoder (RGBA8) for embedded glTF baseColorTexture
# ---------------------------------------------------------------------------
def encode_png_rgba(width, height, rgba_bytes):
    def chunk(tag, data):
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)  # filter type None
        row = rgba_bytes[y * stride : (y + 1) * stride]
        raw.extend(row)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
        + chunk(b"IEND", b"")
    )


def make_floor_tile_png(size=256):
    """Dark gothic cobblestone / courtyard tile texture (seamless)."""
    buf = bytearray(size * size * 4)
    tile = 64
    for y in range(size):
        for x in range(size):
            tx = x % tile
            ty = y % tile
            cell_x = x // tile
            cell_y = y // tile
            # Subtle per-tile stone shade variation
            h = ((cell_x * 73856093) ^ (cell_y * 19349663)) & 0xFF
            base = 34 + (h % 14)
            # Fine grain noise
            n = (((x * 374761393 + y * 668265263) ^ (x * y)) >> 8) & 0xF
            v = base + (n - 7) * 0.45

            # Grout border
            border = min(tx, tile - 1 - tx, ty, tile - 1 - ty)
            if border < 2:
                v *= 0.45
            elif border < 4:
                v *= 0.78

            # Subtle inner diamond / rune accent on alternating tiles
            cx = abs(tx - tile * 0.5)
            cy = abs(ty - tile * 0.5)
            if ((cell_x + cell_y) & 1) == 0 and abs((cx + cy) - 18.0) < 1.3:
                v += 10.0

            r = max(0, min(255, int(v * 0.92)))
            g = max(0, min(255, int(v * 0.96)))
            b = max(0, min(255, int(v * 1.15)))
            idx = (y * size + x) * 4
            buf[idx + 0] = r
            buf[idx + 1] = g
            buf[idx + 2] = b
            buf[idx + 3] = 255
    return encode_png_rgba(size, size, bytes(buf))


# ---------------------------------------------------------------------------
# 3D Geometry Builders (RH Y-up, CCW winding, flat/smooth normals, UVs)
# ---------------------------------------------------------------------------
def v_sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def v_cross(a, b):
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def v_norm(v):
    l = math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    if l < 1e-8:
        return (0.0, 1.0, 0.0)
    return (v[0] / l, v[1] / l, v[2] / l)


def rot_xyz(p, rx, ry, rz):
    x, y, z = p
    if rx:
        c, s = math.cos(rx), math.sin(rx)
        y, z = y * c - z * s, y * s + z * c
    if ry:
        c, s = math.cos(ry), math.sin(ry)
        x, z = x * c + z * s, -x * s + z * c
    if rz:
        c, s = math.cos(rz), math.sin(rz)
        x, y = x * c - y * s, x * s + y * c
    return (x, y, z)


class MeshPart:
    def __init__(self, material_idx=0):
        self.material_idx = material_idx
        self.positions = []
        self.normals = []
        self.uvs = []
        self.indices = []

    def add_tri(self, p0, p1, p2, uv0=(0.0, 0.0), uv1=(1.0, 0.0), uv2=(0.0, 1.0), n=None):
        if n is None:
            n = v_norm(v_cross(v_sub(p1, p0), v_sub(p2, p0)))
        base = len(self.positions)
        self.positions.extend([p0, p1, p2])
        self.normals.extend([n, n, n])
        self.uvs.extend([uv0, uv1, uv2])
        self.indices.extend([base, base + 1, base + 2])

    def add_quad(self, p0, p1, p2, p3, uv_scale=(1.0, 1.0)):
        n = v_norm(v_cross(v_sub(p1, p0), v_sub(p2, p0)))
        u, v = uv_scale
        base = len(self.positions)
        self.positions.extend([p0, p1, p2, p3])
        self.normals.extend([n, n, n, n])
        self.uvs.extend([(0.0, 0.0), (u, 0.0), (u, v), (0.0, v)])
        self.indices.extend([base, base + 1, base + 2, base, base + 2, base + 3])

    def add_box(self, cx, cy, cz, sx, sy, sz, rx=0.0, ry=0.0, rz=0.0, uv_scale=(1.0, 1.0)):
        hx, hy, hz = sx * 0.5, sy * 0.5, sz * 0.5

        def pt(x, y, z):
            p = rot_xyz((x, y, z), rx, ry, rz)
            return (p[0] + cx, p[1] + cy, p[2] + cz)

        # +Z front, -Z back, +X right, -X left, +Y top, -Y bottom (all CCW outward)
        self.add_quad(pt(-hx, -hy, hz), pt(hx, -hy, hz), pt(hx, hy, hz), pt(-hx, hy, hz), uv_scale)
        self.add_quad(pt(hx, -hy, -hz), pt(-hx, -hy, -hz), pt(-hx, hy, -hz), pt(hx, hy, -hz), uv_scale)
        self.add_quad(pt(hx, -hy, hz), pt(hx, -hy, -hz), pt(hx, hy, -hz), pt(hx, hy, hz), uv_scale)
        self.add_quad(pt(-hx, -hy, -hz), pt(-hx, -hy, hz), pt(-hx, hy, hz), pt(-hx, hy, -hz), uv_scale)
        self.add_quad(pt(-hx, hy, hz), pt(hx, hy, hz), pt(hx, hy, -hz), pt(-hx, hy, -hz), uv_scale)
        self.add_quad(pt(-hx, -hy, -hz), pt(hx, -hy, -hz), pt(hx, -hy, hz), pt(-hx, -hy, hz), uv_scale)

    def add_cylinder(self, cx, cy, cz, r_bot, r_top, height, segs=10, rx=0.0, ry=0.0, rz=0.0):
        hy = height * 0.5

        def pt(x, y, z):
            p = rot_xyz((x, y, z), rx, ry, rz)
            return (p[0] + cx, p[1] + cy, p[2] + cz)

        ring_b = []
        ring_t = []
        for i in range(segs):
            a = 2.0 * math.pi * i / segs
            ca, sa = math.cos(a), math.sin(a)
            ring_b.append(pt(ca * r_bot, -hy, sa * r_bot))
            ring_t.append(pt(ca * r_top, hy, sa * r_top))

        top_c = pt(0.0, hy, 0.0)
        bot_c = pt(0.0, -hy, 0.0)
        for i in range(segs):
            j = (i + 1) % segs
            # Outward CCW side quad (note: angle increases from +X toward +Z, so j -> i is CCW outward)
            if r_bot > 1e-5 and r_top > 1e-5:
                self.add_quad(ring_b[j], ring_b[i], ring_t[i], ring_t[j])
            elif r_top <= 1e-5:
                self.add_tri(ring_b[j], ring_b[i], top_c)
            else:
                self.add_tri(bot_c, ring_t[i], ring_t[j])
            if r_top > 1e-5:
                self.add_tri(top_c, ring_t[j], ring_t[i])
            if r_bot > 1e-5:
                self.add_tri(bot_c, ring_b[i], ring_b[j])

    def add_sphere(self, cx, cy, cz, rx_s, ry_s, rz_s, stacks=6, slices=10):
        # Faceted low-poly sphere
        rings = []
        for i in range(1, stacks):
            phi = math.pi * i / stacks
            y = math.cos(phi) * ry_s
            r = math.sin(phi)
            ring = []
            for j in range(slices):
                th = 2.0 * math.pi * j / slices
                ring.append((cx + math.cos(th) * r * rx_s, cy + y, cz + math.sin(th) * r * rz_s))
            rings.append(ring)
        top = (cx, cy + ry_s, cz)
        bot = (cx, cy - ry_s, cz)
        for j in range(slices):
            jn = (j + 1) % slices
            self.add_tri(top, rings[0][jn], rings[0][j])
            self.add_tri(bot, rings[-1][j], rings[-1][jn])
        for i in range(len(rings) - 1):
            for j in range(slices):
                jn = (j + 1) % slices
                self.add_quad(rings[i + 1][jn], rings[i + 1][j], rings[i][j], rings[i][jn])

    def add_ring(self, cy, r_in, r_out, height, segs=24):
        hy = height * 0.5
        for i in range(segs):
            j = (i + 1) % segs
            a0 = 2.0 * math.pi * i / segs
            a1 = 2.0 * math.pi * j / segs
            c0, s0 = math.cos(a0), math.sin(a0)
            c1, s1 = math.cos(a1), math.sin(a1)
            it0 = (c0 * r_in, cy + hy, s0 * r_in)
            it1 = (c1 * r_in, cy + hy, s1 * r_in)
            ot0 = (c0 * r_out, cy + hy, s0 * r_out)
            ot1 = (c1 * r_out, cy + hy, s1 * r_out)
            ib0 = (c0 * r_in, cy - hy, s0 * r_in)
            ib1 = (c1 * r_in, cy - hy, s1 * r_in)
            ob0 = (c0 * r_out, cy - hy, s0 * r_out)
            ob1 = (c1 * r_out, cy - hy, s1 * r_out)
            # Top, bottom, outer, inner
            self.add_quad(ot1, ot0, it0, it1)
            self.add_quad(ib1, ib0, ob0, ob1)
            self.add_quad(ob1, ob0, ot0, ot1)
            self.add_quad(ib0, ib1, it1, it0)


# ---------------------------------------------------------------------------
# glTF 2.0 Binary (.glb) Writer
# ---------------------------------------------------------------------------
def write_glb(path, parts, materials, png_textures=None):
    """
    Writes a valid glTF 2.0 binary (.glb) file.
    materials: list of dicts with baseColor (r,g,b,a), metallic, roughness,
               optional emissive (r,g,b), optional textureIndex (int).
    png_textures: optional list of raw PNG bytes.
    """
    bin_buf = bytearray()
    buffer_views = []
    accessors = []
    images = []
    textures = []
    samplers = []

    def append_bin(raw_bytes, target=None, stride=None):
        while len(bin_buf) % 4 != 0:
            bin_buf.append(0)
        offset = len(bin_buf)
        bin_buf.extend(raw_bytes)
        bv = {"buffer": 0, "byteOffset": offset, "byteLength": len(raw_bytes)}
        if target is not None:
            bv["target"] = target
        if stride is not None:
            bv["byteStride"] = stride
        idx = len(buffer_views)
        buffer_views.append(bv)
        return idx

    if png_textures:
        samplers.append({"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497})
        for png in png_textures:
            bv_idx = append_bin(png)
            img_idx = len(images)
            images.append({"bufferView": bv_idx, "mimeType": "image/png"})
            textures.append({"sampler": 0, "source": img_idx})

    primitives = []
    for part in parts:
        if not part.indices:
            continue
        pos_bytes = bytearray()
        norm_bytes = bytearray()
        uv_bytes = bytearray()
        min_p = [1e30, 1e30, 1e30]
        max_p = [-1e30, -1e30, -1e30]
        for p, n, uv in zip(part.positions, part.normals, part.uvs):
            for k in range(3):
                if p[k] < min_p[k]:
                    min_p[k] = p[k]
                if p[k] > max_p[k]:
                    max_p[k] = p[k]
            pos_bytes.extend(struct.pack("<fff", p[0], p[1], p[2]))
            norm_bytes.extend(struct.pack("<fff", n[0], n[1], n[2]))
            uv_bytes.extend(struct.pack("<ff", uv[0], uv[1]))

        use_u32 = len(part.positions) > 65535
        idx_bytes = bytearray()
        if use_u32:
            for idx in part.indices:
                idx_bytes.extend(struct.pack("<I", idx))
            idx_comp = 5125
        else:
            for idx in part.indices:
                idx_bytes.extend(struct.pack("<H", idx))
            idx_comp = 5123

        bv_pos = append_bin(pos_bytes, 34962, 12)
        bv_norm = append_bin(norm_bytes, 34962, 12)
        bv_uv = append_bin(uv_bytes, 34962, 8)
        bv_idx = append_bin(idx_bytes, 34963)

        acc_pos = len(accessors)
        accessors.append(
            {
                "bufferView": bv_pos,
                "componentType": 5126,
                "count": len(part.positions),
                "type": "VEC3",
                "min": min_p,
                "max": max_p,
            }
        )
        acc_norm = len(accessors)
        accessors.append(
            {
                "bufferView": bv_norm,
                "componentType": 5126,
                "count": len(part.normals),
                "type": "VEC3",
            }
        )
        acc_uv = len(accessors)
        accessors.append(
            {
                "bufferView": bv_uv,
                "componentType": 5126,
                "count": len(part.uvs),
                "type": "VEC2",
            }
        )
        acc_idx = len(accessors)
        accessors.append(
            {
                "bufferView": bv_idx,
                "componentType": idx_comp,
                "count": len(part.indices),
                "type": "SCALAR",
            }
        )

        primitives.append(
            {
                "attributes": {
                    "POSITION": acc_pos,
                    "NORMAL": acc_norm,
                    "TEXCOORD_0": acc_uv,
                },
                "indices": acc_idx,
                "material": part.material_idx,
            }
        )

    gltf_mats = []
    for m in materials:
        pbr = {
            "baseColorFactor": list(m["baseColor"]),
            "metallicFactor": m.get("metallic", 0.1),
            "roughnessFactor": m.get("roughness", 0.6),
        }
        if "textureIndex" in m:
            pbr["baseColorTexture"] = {"index": m["textureIndex"]}
        gm = {"pbrMetallicRoughness": pbr}
        if "emissive" in m:
            gm["emissiveFactor"] = list(m["emissive"])
        gltf_mats.append(gm)

    while len(bin_buf) % 4 != 0:
        bin_buf.append(0)

    gltf = {
        "asset": {"version": "2.0", "generator": "MetaEngine Asset Generator"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": primitives}],
        "materials": gltf_mats,
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(bin_buf)}],
    }
    if images:
        gltf["images"] = images
        gltf["textures"] = textures
        gltf["samplers"] = samplers

    json_bytes = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    while len(json_bytes) % 4 != 0:
        json_bytes += b" "

    total_len = 12 + 8 + len(json_bytes) + 8 + len(bin_buf)
    header = struct.pack("<III", 0x46546C67, 2, total_len)
    json_chunk = struct.pack("<II", len(json_bytes), 0x4E4F534A) + json_bytes
    bin_chunk = struct.pack("<II", len(bin_buf), 0x004E4942) + bytes(bin_buf)

    with open(path, "wb") as f:
        f.write(header)
        f.write(json_chunk)
        f.write(bin_chunk)


# ---------------------------------------------------------------------------
# 3D Model Definitions
# ---------------------------------------------------------------------------
def build_all_models():
    os.makedirs(ASSETS_DIR, exist_ok=True)

    # 1. Hero (armored mage-knight, facing -Z)
    mats = [
        {"baseColor": (0.16, 0.34, 0.68, 1.0), "metallic": 0.4, "roughness": 0.45},  # 0 armor
        {"baseColor": (0.72, 0.12, 0.18, 1.0), "metallic": 0.0, "roughness": 0.8},   # 1 cape
        {"baseColor": (0.88, 0.84, 0.78, 1.0), "metallic": 0.1, "roughness": 0.5},   # 2 head/trim
        {"baseColor": (0.25, 0.92, 1.0, 1.0), "metallic": 0.1, "roughness": 0.2, "emissive": (0.2, 0.8, 1.0)},  # 3 arcane glow
        {"baseColor": (0.85, 0.68, 0.22, 1.0), "metallic": 0.8, "roughness": 0.3},   # 4 gold staff
    ]
    p0, p1, p2, p3, p4 = [MeshPart(i) for i in range(5)]
    # Torso + boots + pauldrons
    p0.add_cylinder(0.0, 0.65, 0.0, 0.42, 0.32, 0.9, segs=8)
    p0.add_box(-0.18, 0.18, 0.0, 0.22, 0.36, 0.28)
    p0.add_box(0.18, 0.18, 0.0, 0.22, 0.36, 0.28)
    p0.add_sphere(-0.42, 1.02, 0.0, 0.20, 0.18, 0.20, 5, 8)
    p0.add_sphere(0.42, 1.02, 0.0, 0.20, 0.18, 0.20, 5, 8)
    # Cape (+Z is back since forward is -Z)
    p1.add_box(0.0, 0.66, 0.34, 0.62, 0.85, 0.10, rx=0.22)
    # Head + hood crest
    p2.add_sphere(0.0, 1.38, 0.0, 0.29, 0.31, 0.29, 6, 10)
    p0.add_cylinder(0.0, 1.62, 0.04, 0.34, 0.06, 0.34, segs=8, rx=-0.18)
    # Visor glow on front (-Z)
    p3.add_box(0.0, 1.38, -0.26, 0.26, 0.09, 0.08)
    # Staff in right hand (+X, forward -Z)
    p4.add_cylinder(0.54, 0.95, -0.18, 0.045, 0.045, 1.65, segs=6)
    p3.add_sphere(0.54, 1.84, -0.18, 0.17, 0.17, 0.17, 5, 8)
    write_glb(os.path.join(ASSETS_DIR, "hero.glb"), [p0, p1, p2, p3, p4], mats)

    # 2. Enemy Slime (emerald gelatinous blob with glowing eyes)
    mats = [
        {"baseColor": (0.18, 0.82, 0.32, 1.0), "metallic": 0.05, "roughness": 0.25},
        {"baseColor": (0.95, 1.0, 0.25, 1.0), "metallic": 0.0, "roughness": 0.2, "emissive": (0.85, 0.95, 0.1)},
    ]
    p0, p1 = MeshPart(0), MeshPart(1)
    p0.add_sphere(0.0, 0.42, 0.0, 0.56, 0.46, 0.56, 6, 10)
    p0.add_cylinder(0.0, 0.12, 0.0, 0.64, 0.54, 0.24, segs=10)
    p1.add_sphere(-0.18, 0.52, -0.46, 0.09, 0.10, 0.08, 4, 6)
    p1.add_sphere(0.18, 0.52, -0.46, 0.09, 0.10, 0.08, 4, 6)
    write_glb(os.path.join(ASSETS_DIR, "enemy_slime.glb"), [p0, p1], mats)

    # 3. Enemy Bat (winged purple vampire bat hovering)
    mats = [
        {"baseColor": (0.45, 0.16, 0.65, 1.0), "metallic": 0.1, "roughness": 0.55},
        {"baseColor": (0.28, 0.08, 0.42, 1.0), "metallic": 0.0, "roughness": 0.7},
        {"baseColor": (1.0, 0.15, 0.20, 1.0), "metallic": 0.0, "roughness": 0.2, "emissive": (1.0, 0.1, 0.15)},
    ]
    p0, p1, p2 = MeshPart(0), MeshPart(1), MeshPart(2)
    p0.add_sphere(0.0, 1.05, 0.0, 0.28, 0.24, 0.34, 5, 8)
    # Ears
    p0.add_cylinder(-0.12, 1.32, -0.06, 0.07, 0.01, 0.22, segs=5, rz=0.25)
    p0.add_cylinder(0.12, 1.32, -0.06, 0.07, 0.01, 0.22, segs=5, rz=-0.25)
    # Swept wings
    p1.add_box(-0.56, 1.12, 0.04, 0.68, 0.06, 0.42, ry=0.25, rz=0.22)
    p1.add_box(0.56, 1.12, 0.04, 0.68, 0.06, 0.42, ry=-0.25, rz=-0.22)
    p1.add_box(-0.92, 1.06, 0.16, 0.34, 0.05, 0.28, ry=0.5, rz=-0.18)
    p1.add_box(0.92, 1.06, 0.16, 0.34, 0.05, 0.28, ry=-0.5, rz=0.18)
    # Glowing red eyes
    p2.add_sphere(-0.10, 1.08, -0.30, 0.06, 0.06, 0.06, 4, 6)
    p2.add_sphere(0.10, 1.08, -0.30, 0.06, 0.06, 0.06, 4, 6)
    write_glb(os.path.join(ASSETS_DIR, "enemy_bat.glb"), [p0, p1, p2], mats)

    # 4. Enemy Skeleton Brute (ivory bone + iron armor + club)
    mats = [
        {"baseColor": (0.86, 0.83, 0.74, 1.0), "metallic": 0.05, "roughness": 0.65},
        {"baseColor": (0.30, 0.32, 0.38, 1.0), "metallic": 0.75, "roughness": 0.45},
        {"baseColor": (1.0, 0.65, 0.12, 1.0), "metallic": 0.0, "roughness": 0.2, "emissive": (1.0, 0.55, 0.05)},
    ]
    p0, p1, p2 = MeshPart(0), MeshPart(1), MeshPart(2)
    # Legs & ribcage & skull
    p0.add_box(-0.18, 0.28, 0.0, 0.16, 0.56, 0.16)
    p0.add_box(0.18, 0.28, 0.0, 0.16, 0.56, 0.16)
    p0.add_box(0.0, 0.86, 0.0, 0.56, 0.62, 0.34)
    p0.add_sphere(0.0, 1.44, 0.0, 0.27, 0.29, 0.27, 6, 8)
    # Horns & pauldrons & axe
    p1.add_box(-0.44, 1.08, 0.0, 0.28, 0.24, 0.32)
    p1.add_box(0.44, 1.08, 0.0, 0.28, 0.24, 0.32)
    p1.add_cylinder(-0.22, 1.66, 0.0, 0.07, 0.01, 0.30, segs=6, rz=0.55)
    p1.add_cylinder(0.22, 1.66, 0.0, 0.07, 0.01, 0.30, segs=6, rz=-0.55)
    p1.add_box(0.58, 0.88, -0.35, 0.12, 0.12, 0.95)
    p1.add_box(0.58, 0.88, -0.80, 0.34, 0.44, 0.14)
    # Glowing amber eyes
    p2.add_sphere(-0.10, 1.46, -0.24, 0.065, 0.065, 0.06, 4, 6)
    p2.add_sphere(0.10, 1.46, -0.24, 0.065, 0.065, 0.06, 4, 6)
    write_glb(os.path.join(ASSETS_DIR, "enemy_skeleton.glb"), [p0, p1, p2], mats)

    # 5. Reaper Boss (towering crimson-black demon lord with crown & glowing scythe)
    mats = [
        {"baseColor": (0.14, 0.10, 0.16, 1.0), "metallic": 0.3, "roughness": 0.6},
        {"baseColor": (0.78, 0.10, 0.14, 1.0), "metallic": 0.6, "roughness": 0.35, "emissive": (0.25, 0.02, 0.02)},
        {"baseColor": (1.0, 0.22, 0.18, 1.0), "metallic": 0.2, "roughness": 0.2, "emissive": (1.0, 0.18, 0.12)},
        {"baseColor": (0.95, 0.78, 0.24, 1.0), "metallic": 0.85, "roughness": 0.25, "emissive": (0.35, 0.25, 0.02)},
    ]
    p0, p1, p2, p3 = [MeshPart(i) for i in range(4)]
    p0.add_cylinder(0.0, 1.05, 0.0, 0.88, 0.46, 2.1, segs=10)
    p1.add_box(-0.78, 1.75, 0.0, 0.48, 0.44, 0.56, rz=0.3)
    p1.add_box(0.78, 1.75, 0.0, 0.48, 0.44, 0.56, rz=-0.3)
    p0.add_sphere(0.0, 2.38, 0.0, 0.46, 0.50, 0.46, 6, 10)
    # Crown spikes
    for k in range(5):
        a = 2.0 * math.pi * k / 5.0
        p3.add_cylinder(math.cos(a) * 0.34, 2.86, math.sin(a) * 0.34, 0.10, 0.01, 0.44, segs=5)
    # Eyes
    p2.add_sphere(-0.17, 2.42, -0.42, 0.10, 0.08, 0.08, 4, 6)
    p2.add_sphere(0.17, 2.42, -0.42, 0.10, 0.08, 0.08, 4, 6)
    # Giant glowing scythe
    p3.add_cylinder(1.05, 1.55, -0.25, 0.07, 0.07, 2.8, segs=6, rx=0.2)
    p2.add_box(0.60, 2.75, -0.52, 1.15, 0.14, 0.32, rz=-0.22)
    write_glb(os.path.join(ASSETS_DIR, "enemy_boss.glb"), [p0, p1, p2, p3], mats)

    # 6. Magic Bolt projectile (elongated glowing cyan crystal spear along -Z)
    mats = [
        {"baseColor": (0.45, 0.95, 1.0, 1.0), "metallic": 0.1, "roughness": 0.15, "emissive": (0.35, 0.9, 1.0)},
    ]
    p0 = MeshPart(0)
    p0.add_cylinder(0.0, 0.0, -0.22, 0.16, 0.0, 0.55, segs=6, rx=-math.pi * 0.5)
    p0.add_cylinder(0.0, 0.0, 0.25, 0.0, 0.16, 0.40, segs=6, rx=-math.pi * 0.5)
    write_glb(os.path.join(ASSETS_DIR, "projectile_bolt.glb"), [p0], mats)

    # 7. Orbital Blade / Orb (fiery gold spinning crystal)
    mats = [
        {"baseColor": (1.0, 0.78, 0.22, 1.0), "metallic": 0.7, "roughness": 0.2, "emissive": (0.95, 0.55, 0.08)},
        {"baseColor": (1.0, 0.96, 0.78, 1.0), "metallic": 0.2, "roughness": 0.1, "emissive": (1.0, 0.9, 0.45)},
    ]
    p0, p1 = MeshPart(0), MeshPart(1)
    p0.add_ring(0.0, 0.26, 0.44, 0.12, segs=8)
    p1.add_sphere(0.0, 0.0, 0.0, 0.24, 0.24, 0.24, 5, 8)
    write_glb(os.path.join(ASSETS_DIR, "projectile_orb.glb"), [p0, p1], mats)

    # 8. Arcane Nova Ring (unit radius=1.0, scaled dynamically in WASM)
    mats = [
        {"baseColor": (0.68, 0.35, 1.0, 1.0), "metallic": 0.1, "roughness": 0.2, "emissive": (0.62, 0.25, 1.0)},
    ]
    p0 = MeshPart(0)
    p0.add_ring(0.0, 0.82, 1.0, 0.14, segs=24)
    write_glb(os.path.join(ASSETS_DIR, "projectile_nova.glb"), [p0], mats)

    # 9. XP Gem (white-base faceted crystal so tint_rgba colors tiers cleanly)
    mats = [
        {"baseColor": (0.95, 0.98, 1.0, 1.0), "metallic": 0.2, "roughness": 0.15, "emissive": (0.35, 0.45, 0.55)},
    ]
    p0 = MeshPart(0)
    p0.add_cylinder(0.0, 0.20, 0.0, 0.24, 0.0, 0.38, segs=6)
    p0.add_cylinder(0.0, -0.14, 0.0, 0.0, 0.24, 0.30, segs=6)
    write_glb(os.path.join(ASSETS_DIR, "xp_gem.glb"), [p0], mats)

    # 10. Heart / Healing Pickup (glowing ruby potion crystal)
    mats = [
        {"baseColor": (1.0, 0.16, 0.32, 1.0), "metallic": 0.1, "roughness": 0.15, "emissive": (0.95, 0.12, 0.25)},
        {"baseColor": (0.92, 0.80, 0.32, 1.0), "metallic": 0.8, "roughness": 0.25},
    ]
    p0, p1 = MeshPart(0), MeshPart(1)
    p0.add_sphere(0.0, 0.30, 0.0, 0.32, 0.32, 0.32, 6, 8)
    p1.add_cylinder(0.0, 0.64, 0.0, 0.14, 0.16, 0.18, segs=8)
    write_glb(os.path.join(ASSETS_DIR, "heart_pickup.glb"), [p0, p1], mats)

    # 11. Arena Floor (80x80m courtyard with embedded tiled stone PNG)
    tile_png = make_floor_tile_png(256)
    mats = [
        {"baseColor": (1.0, 1.0, 1.0, 1.0), "metallic": 0.05, "roughness": 0.88, "textureIndex": 0},
    ]
    p0 = MeshPart(0)
    p0.add_box(0.0, -0.5, 0.0, 84.0, 1.0, 84.0, uv_scale=(21.0, 21.0))
    write_glb(os.path.join(ASSETS_DIR, "arena_floor.glb"), [p0], mats, png_textures=[tile_png])

    # 12. Gothic Stone Pillar with glowing brazier top
    mats = [
        {"baseColor": (0.34, 0.35, 0.42, 1.0), "metallic": 0.1, "roughness": 0.85},
        {"baseColor": (0.24, 0.25, 0.30, 1.0), "metallic": 0.3, "roughness": 0.7},
        {"baseColor": (1.0, 0.55, 0.15, 1.0), "metallic": 0.0, "roughness": 0.2, "emissive": (1.0, 0.45, 0.08)},
    ]
    p0, p1, p2 = MeshPart(0), MeshPart(1), MeshPart(2)
    p1.add_box(0.0, 0.25, 0.0, 2.2, 0.5, 2.2)
    p0.add_cylinder(0.0, 1.9, 0.0, 0.88, 0.78, 2.8, segs=8)
    p1.add_box(0.0, 3.45, 0.0, 2.0, 0.36, 2.0)
    p2.add_cylinder(0.0, 3.88, 0.0, 0.55, 0.12, 0.56, segs=6)
    write_glb(os.path.join(ASSETS_DIR, "pillar.glb"), [p0, p1, p2], mats)

    # 13. Perimeter Wall segment (unit 1x1x1 stone block, scaled non-uniformly per wall)
    mats = [
        {"baseColor": (0.25, 0.26, 0.33, 1.0), "metallic": 0.1, "roughness": 0.85},
    ]
    p0 = MeshPart(0)
    p0.add_box(0.0, 0.0, 0.0, 1.0, 1.0, 1.0)
    write_glb(os.path.join(ASSETS_DIR, "arena_wall.glb"), [p0], mats)


# ---------------------------------------------------------------------------
# Procedural Audio (.wav 16-bit PCM, 22050 Hz)
# ---------------------------------------------------------------------------
SR = 22050


def save_wav(path, samples):
    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SR)
        clamped = [max(-32767, min(32767, int(s * 32767.0))) for s in samples]
        wf.writeframes(struct.pack(f"<{len(clamped)}h", *clamped))


def midi_hz(note):
    return 440.0 * (2.0 ** ((note - 69) / 12.0))


def build_all_audio():
    os.makedirs(AUDIO_DIR, exist_ok=True)

    # 1. Looping gothic synthwave BGM (D minor, 128 BPM, 8 bars = 15.0s exact)
    bpm = 128.0
    step_sec = 60.0 / bpm / 4.0  # 16th note
    total_steps = 128  # 8 bars
    n_samples = int(round(total_steps * step_sec * SR))
    bgm = [0.0] * n_samples

    # 4-chord progression (2 bars each): Dm -> Bb -> C -> A7
    bass_roots = [38, 38, 34, 34, 36, 36, 33, 33]
    arp_chords = [
        [62, 65, 69, 74],  # Dm
        [58, 62, 65, 70],  # Bb
        [60, 64, 67, 72],  # C
        [57, 61, 64, 69],  # A
    ]
    lead_seq = [
        74, 0, 77, 0, 81, 0, 79, 77,  74, 0, 72, 0, 74, 0, 0, 0,
        70, 0, 74, 0, 77, 0, 74, 72,  70, 0, 69, 0, 70, 0, 0, 0,
        72, 0, 76, 0, 79, 0, 77, 76,  72, 0, 74, 0, 76, 0, 0, 0,
        73, 0, 76, 0, 81, 0, 79, 76,  73, 0, 69, 0, 73, 0, 0, 0,
    ]  # 64 eighth notes = 8 bars

    rng = 1234567
    for i in range(n_samples):
        t = i / SR
        step = int(t / step_sec)
        step_t = t - step * step_sec
        bar = (step // 16) % 8
        chord = arp_chords[bar // 2]

        # Driving octave synth bass (16th notes)
        b_note = bass_roots[bar] + (12 if (step & 1) else 0)
        b_freq = midi_hz(b_note)
        b_env = math.exp(-step_t * 14.0)
        b_phase = (t * b_freq) % 1.0
        bass = (2.0 * b_phase - 1.0) * 0.19 * b_env

        # Gothic arpeggio (16th notes)
        a_note = chord[step % 4]
        a_freq = midi_hz(a_note)
        a_env = math.exp(-step_t * 11.0)
        a_wave = math.sin(2.0 * math.pi * a_freq * t) + 0.35 * math.sin(4.0 * math.pi * a_freq * t)
        arp = a_wave * 0.11 * a_env

        # Lead melody (8th notes)
        e_idx = (step // 2) % len(lead_seq)
        e_t = t - (step // 2) * (step_sec * 2.0)
        lead = 0.0
        l_note = lead_seq[e_idx]
        if l_note > 0:
            l_freq = midi_hz(l_note)
            l_env = min(1.0, e_t * 40.0) * math.exp(-e_t * 4.2)
            sq = 1.0 if math.sin(2.0 * math.pi * l_freq * t) >= 0.0 else -1.0
            lead = (0.55 * sq + 0.45 * math.sin(2.0 * math.pi * l_freq * t)) * 0.12 * l_env

        # Kick on beats 0, 4, 8, 12
        kick = 0.0
        if (step % 4) == 0:
            k_freq = 48.0 + 95.0 * math.exp(-step_t * 36.0)
            kick = math.sin(2.0 * math.pi * k_freq * step_t) * math.exp(-step_t * 20.0) * 0.22

        # Soft hi-hat on off-beats
        hat = 0.0
        if (step % 4) == 2 and step_t < 0.04:
            rng = (rng * 1103515245 + 12345) & 0x7FFFFFFF
            noise = (rng / 1073741824.0) - 1.0
            hat = noise * math.exp(-step_t * 90.0) * 0.06

        # Fade 4ms at loop boundary to prevent click
        fade = 1.0
        if i < 88:
            fade = i / 88.0
        elif i > n_samples - 88:
            fade = (n_samples - i) / 88.0
        bgm[i] = math.tanh((bass + arp + lead + kick + hat) * 1.15) * 0.72 * fade
    save_wav(os.path.join(AUDIO_DIR, "bgm.wav"), bgm)

    # 2. SFX: shoot (arcane bolt pew)
    n = int(0.11 * SR)
    s = [
        math.sin(2.0 * math.pi * (880.0 - 520.0 * (i / n)) * (i / SR))
        * math.exp(-(i / SR) * 28.0)
        * 0.55
        for i in range(n)
    ]
    save_wav(os.path.join(AUDIO_DIR, "sfx_shoot.wav"), s)

    # 3. SFX: enemy hit (punchy thud)
    n = int(0.08 * SR)
    rng = 42
    s = []
    for i in range(n):
        t = i / SR
        rng = (rng * 1103515245 + 12345) & 0x7FFFFFFF
        noise = (rng / 1073741824.0) - 1.0
        thud = math.sin(2.0 * math.pi * (210.0 - 120.0 * (i / n)) * t)
        s.append((0.65 * thud + 0.35 * noise) * math.exp(-t * 36.0) * 0.55)
    save_wav(os.path.join(AUDIO_DIR, "sfx_hit.wav"), s)

    # 4. SFX: enemy kill (pop shatter)
    n = int(0.15 * SR)
    rng = 999
    s = []
    for i in range(n):
        t = i / SR
        rng = (rng * 1103515245 + 12345) & 0x7FFFFFFF
        noise = (rng / 1073741824.0) - 1.0
        tone = math.sin(2.0 * math.pi * (340.0 + 380.0 * (i / n)) * t)
        s.append((0.5 * tone + 0.5 * noise) * math.exp(-t * 20.0) * 0.55)
    save_wav(os.path.join(AUDIO_DIR, "sfx_kill.wav"), s)

    # 5. SFX: XP gem chime
    n = int(0.10 * SR)
    s = []
    for i in range(n):
        t = i / SR
        freq = 1046.5 if i < n // 2 else 1318.5
        s.append(math.sin(2.0 * math.pi * freq * t) * math.exp(-t * 22.0) * 0.45)
    save_wav(os.path.join(AUDIO_DIR, "sfx_xp.wav"), s)

    # 6. SFX: Level-up fanfare (ascending D minor / major arpeggio)
    notes = [587.33, 739.99, 880.0, 1174.66]
    dur = 0.55
    n = int(dur * SR)
    s = []
    for i in range(n):
        t = i / SR
        idx = min(len(notes) - 1, int(t / 0.11))
        nt = t - idx * 0.11
        f = notes[idx]
        w = 0.65 * math.sin(2.0 * math.pi * f * t) + 0.35 * math.sin(4.0 * math.pi * f * t)
        env = min(1.0, nt * 80.0) * math.exp(-nt * 5.0)
        s.append(w * env * 0.55)
    save_wav(os.path.join(AUDIO_DIR, "sfx_levelup.wav"), s)

    # 7. SFX: Player hurt (low warning crunch)
    n = int(0.22 * SR)
    s = []
    for i in range(n):
        t = i / SR
        f = 160.0 - 70.0 * (i / n)
        sq = 1.0 if math.sin(2.0 * math.pi * f * t) >= 0.0 else -1.0
        s.append(sq * math.exp(-t * 14.0) * 0.5)
    save_wav(os.path.join(AUDIO_DIR, "sfx_hurt.wav"), s)

    # 8. SFX: UI click
    n = int(0.045 * SR)
    s = [
        math.sin(2.0 * math.pi * 1200.0 * (i / SR)) * math.exp(-(i / SR) * 75.0) * 0.45
        for i in range(n)
    ]
    save_wav(os.path.join(AUDIO_DIR, "sfx_click.wav"), s)


if __name__ == "__main__":
    build_all_models()
    build_all_audio()
    print(f"Generated 3D .glb assets in {ASSETS_DIR} and .wav audio in {AUDIO_DIR}")
