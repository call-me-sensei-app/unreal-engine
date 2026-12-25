#!/usr/bin/env python3
"""
Chidori Shrine — Sub-1 MB Modular UE 5.9 Nano-Web Showcase Compiler.

Builds a breathtaking, playable stylized anime floating-island shrine arena
(< 350 KB raw / < 85 KB Brotli, 0 bytes networking by default) with:
  - chidori_core.wasm     : WebGL2 forward + PCF shadows + anime cel-shading + ink outlines +
                            1,600-blade instanced grass + sky/cloud sea + koi pond + plasma katana trail
  - nano_spring.wasm      : Opt-in Verlet spring-bone flowing crimson scarf (0 bytes when omitted)
  - chidori_physics.wasm  : Opt-in Chaos-Lite shattering crystal shards (0 bytes when omitted)
  - chidori_particles.wasm: Opt-in Niagara-Lite sakura petals + lightning sparks + fireflies
  - chidori_audio.wasm    : Opt-in procedural Japanese koto + katana slash + chime synth (0 MP3s!)
  - nano_net.wasm         : 0 BYTES in offline showcase! (opt-in with --with-net)
"""

import argparse
import json
import math
import os
import random
import shutil
import struct
import subprocess
import sys
from pathlib import Path

SHOWCASE_DIR = Path(__file__).resolve().parent
NANO_ROOT = SHOWCASE_DIR.parent.parent
RUNTIME_MODULES = NANO_ROOT / "Runtime" / "modules"
RUNTIME_JS = NANO_ROOT / "Runtime" / "js"

CHIDORI_MAGIC = 0x43484453
CHIDORI_VERSION = 1
CMESH_STATIC = 0
CMESH_SKINNED = 1

CINST_CAST_SHADOW = 1 << 0
CINST_OUTLINE     = 1 << 1
CINST_EMISSIVE    = 1 << 2
CINST_WATER       = 1 << 3
CINST_SAKURA      = 1 << 4
CINST_GRASS_FLOOR = 1 << 5
CINST_ROCK        = 1 << 6
CINST_HERO        = 1 << 7
CINST_CRYSTAL     = 1 << 8
CINST_ISLET       = 1 << 9
CINST_LANTERN     = 1 << 10


def norm3(x, y, z):
    l = math.sqrt(x * x + y * y + z * z) or 1.0
    return (x / l, y / l, z / l)


def append_box(verts, indices, cx, cy, cz, sx, sy, sz, yaw_deg=0.0, pitch_deg=0.0):
    hx, hy, hz = sx * 0.5, sy * 0.5, sz * 0.5
    cyaw, syaw = math.cos(math.radians(yaw_deg)), math.sin(math.radians(yaw_deg))
    cpit, spit = math.cos(math.radians(pitch_deg)), math.sin(math.radians(pitch_deg))

    def xform(x, y, z, is_dir=False):
        # Pitch around Y then Yaw around Z
        px = x * cpit + z * spit
        py = y
        pz = -x * spit + z * cpit
        rx = px * cyaw - py * syaw
        ry = px * syaw + py * cyaw
        rz = pz
        return (rx, ry, rz) if is_dir else (rx + cx, ry + cy, rz + cz)

    faces = [
        (( 1, 0, 0), [( hx,-hy,-hz), ( hx, hy,-hz), ( hx, hy, hz), ( hx,-hy, hz)]),
        ((-1, 0, 0), [(-hx, hy,-hz), (-hx,-hy,-hz), (-hx,-hy, hz), (-hx, hy, hz)]),
        (( 0, 1, 0), [( hx, hy,-hz), (-hx, hy,-hz), (-hx, hy, hz), ( hx, hy, hz)]),
        (( 0,-1, 0), [(-hx,-hy,-hz), ( hx,-hy,-hz), ( hx,-hy, hz), (-hx,-hy, hz)]),
        (( 0, 0, 1), [(-hx,-hy, hz), ( hx,-hy, hz), ( hx, hy, hz), (-hx, hy, hz)]),
        (( 0, 0,-1), [(-hx, hy,-hz), ( hx, hy,-hz), ( hx,-hy,-hz), (-hx,-hy,-hz)]),
    ]
    for n, pts in faces:
        nx, ny, nz = norm3(*xform(*n, is_dir=True))
        base = len(verts)
        for (px, py, pz), (u, v) in zip(pts, [(0, 0), (1, 0), (1, 1), (0, 1)]):
            wx, wy, wz = xform(px, py, pz)
            verts.append((wx, wy, wz, nx, ny, nz, float(u), float(v)))
        indices.extend([base, base + 1, base + 2, base, base + 2, base + 3])


def append_tapered_cyl(verts, indices, p0, p1, r0, r1, segs=12, cap_top=True, cap_bot=True):
    dx, dy, dz = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
    ax, ay, az = norm3(dx, dy, dz)
    # Build orthonormal basis (u, v, axis)
    ref = (0.0, 0.0, 1.0) if abs(az) < 0.92 else (1.0, 0.0, 0.0)
    ux = ay * ref[2] - az * ref[1]
    uy = az * ref[0] - ax * ref[2]
    uz = ax * ref[1] - ay * ref[0]
    ux, uy, uz = norm3(ux, uy, uz)
    vx = ay * uz - az * uy
    vy = az * ux - ax * uz
    vz = ax * uy - ay * ux

    base = len(verts)
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        ca, sa = math.cos(a), math.sin(a)
        nx = ux * ca + vx * sa
        ny = uy * ca + vy * sa
        nz = uz * ca + vz * sa
        verts.append((p0[0] + nx * r0, p0[1] + ny * r0, p0[2] + nz * r0, nx, ny, nz, i / segs, 0.0))
        verts.append((p1[0] + nx * r1, p1[1] + ny * r1, p1[2] + nz * r1, nx, ny, nz, i / segs, 1.0))
    for i in range(segs):
        b = base + i * 2
        indices.extend([b, b + 2, b + 3, b, b + 3, b + 1])

    if cap_top and r1 > 0.01:
        tc = len(verts)
        verts.append((p1[0], p1[1], p1[2], ax, ay, az, 0.5, 0.5))
        for i in range(segs + 1):
            a = (2.0 * math.pi * i) / segs
            ca, sa = math.cos(a), math.sin(a)
            nx = ux * ca + vx * sa; ny = uy * ca + vy * sa; nz = uz * ca + vz * sa
            verts.append((p1[0] + nx * r1, p1[1] + ny * r1, p1[2] + nz * r1, ax, ay, az, 0.5, 0.5))
        for i in range(segs):
            indices.extend([tc, tc + 1 + i, tc + 2 + i])
    if cap_bot and r0 > 0.01:
        bc = len(verts)
        verts.append((p0[0], p0[1], p0[2], -ax, -ay, -az, 0.5, 0.5))
        for i in range(segs + 1):
            a = (2.0 * math.pi * i) / segs
            ca, sa = math.cos(a), math.sin(a)
            nx = ux * ca + vx * sa; ny = uy * ca + vy * sa; nz = uz * ca + vz * sa
            verts.append((p0[0] + nx * r0, p0[1] + ny * r0, p0[2] + nz * r0, -ax, -ay, -az, 0.5, 0.5))
        for i in range(segs):
            indices.extend([bc, bc + 2 + i, bc + 1 + i])


def build_island_top():
    """Organic undulating floating shrine plateau (radius 765 cm) with stone rim."""
    verts, indices = [], []
    segs, rings = 36, 7
    verts.append((0.0, 0.0, 2.0, 0.0, 0.0, 1.0, 0.5, 0.5))
    for r in range(1, rings + 1):
        t = r / rings
        rad = 765.0 * t
        for s in range(segs + 1):
            a = (2.0 * math.pi * s) / segs
            edge_jitter = 1.0 + 0.045 * math.sin(a * 5.0) + 0.025 * math.cos(a * 9.0 + 1.2)
            rr = rad * (1.0 + (edge_jitter - 1.0) * t * t)
            x, y = math.cos(a) * rr, math.sin(a) * rr
            # Gentle rolling emerald mound outside dais; slight depression at koi pond (x=290, y=220)
            dp2 = (x - 285.0) ** 2 + (y - 235.0) ** 2
            pond_dip = -14.0 * math.exp(-dp2 / (155.0 * 155.0))
            edge_roll = -24.0 * max(0.0, (t - 0.86) / 0.14) ** 2
            z = 2.0 + pond_dip + edge_roll + 4.5 * math.sin(x * 0.005) * math.cos(y * 0.005) * t
            verts.append((x, y, z, 0.0, 0.0, 1.0, 0.5 + x / 1550.0, 0.5 + y / 1550.0))
    # Inner fan
    for s in range(segs):
        indices.extend([0, 1 + s, 2 + s])
    # Rings
    stride = segs + 1
    for r in range(rings - 1):
        r0 = 1 + r * stride
        r1 = r0 + stride
        for s in range(segs):
            indices.extend([r0 + s, r1 + s, r1 + s + 1, r0 + s, r1 + s + 1, r0 + s + 1])
    return CMESH_STATIC, verts, indices


def build_island_cliff():
    """Dramatic faceted floating sky-island rocky spire underside tapering down 540 cm."""
    verts, indices = [], []
    segs = 28
    levels = [
        (765.0, -8.0,   0.045),
        (720.0, -85.0,  0.095),
        (540.0, -210.0, 0.15),
        (330.0, -355.0, 0.18),
        (135.0, -475.0, 0.22),
        (18.0,  -560.0, 0.10),
    ]
    ring_pts = []
    for li, (rad, z, jit) in enumerate(levels):
        pts = []
        for s in range(segs):
            a = (2.0 * math.pi * s) / segs
            wobble = 1.0 + jit * math.sin(a * 5.0 + li * 0.7) + (jit * 0.65) * math.cos(a * 11.0 - li * 1.1)
            rr = rad * wobble
            zz = z - 28.0 * math.sin(a * 7.0 + li) * (li / len(levels))
            pts.append((math.cos(a) * rr, math.sin(a) * rr, zz))
        ring_pts.append(pts)

    # Emit crisp faceted rock quads (stylized low-poly cliff look!)
    for li in range(len(levels) - 1):
        top_r = ring_pts[li]
        bot_r = ring_pts[li + 1]
        for s in range(segs):
            sn = (s + 1) % segs
            p00, p10 = top_r[s], top_r[sn]
            p01, p11 = bot_r[s], bot_r[sn]
            # Face normal pointing outward & downward
            ux, uy, uz = p10[0] - p00[0], p10[1] - p00[1], p10[2] - p00[2]
            vx, vy, vz = p01[0] - p00[0], p01[1] - p00[1], p01[2] - p00[2]
            nx, ny, nz = norm3(vy * uz - vz * uy, vz * ux - vx * uz, vx * uy - vy * ux)
            base = len(verts)
            for p, uv in [(p00, (0, 0)), (p01, (0, 1)), (p11, (1, 1)), (p10, (1, 0))]:
                verts.append((p[0], p[1], p[2], nx, ny, nz, float(uv[0]), float(uv[1])))
            indices.extend([base, base + 1, base + 2, base, base + 2, base + 3])
    return CMESH_STATIC, verts, indices


def build_shrine_dais():
    """Stepped octagonal marble sacred dais + stone approach flagstones."""
    verts, indices = [], []
    append_tapered_cyl(verts, indices, (0, 0, -4), (0, 0, 12), 255.0, 248.0, segs=16)
    append_tapered_cyl(verts, indices, (0, 0, 12), (0, 0, 22), 185.0, 180.0, segs=16)
    # Stone walkway flagstones from Torii gate (-560, 0) to dais (-250, 0)
    for i in range(5):
        x = -295.0 - i * 62.0
        append_box(verts, indices, x, 0.0, 4.0, 44.0, 125.0, 8.0)
    return CMESH_STATIC, verts, indices


def build_torii_gate():
    """Authentic curved-kasagi Japanese Shinto Vermilion Torii Gate (height ~420 cm)."""
    verts, indices = [], []
    # Main pillars (slightly canted inward like authentic Myojin Torii)
    append_tapered_cyl(verts, indices, (0, -150, 0), (0, -138, 375), 22.0, 18.0, segs=14)
    append_tapered_cyl(verts, indices, (0,  150, 0), (0,  138, 375), 22.0, 18.0, segs=14)
    # Lower nuki tie-beam projecting gracefully beyond pillars
    append_box(verts, indices, 0.0, 0.0, 302.0, 24.0, 415.0, 24.0)
    # Center strut (gakuzuka) + nameplate
    append_box(verts, indices, 0.0, 0.0, 342.0, 20.0, 34.0, 62.0)
    # Curved upturned top lintel (kasagi) built from 7 smoothly curving segments
    for seg in range(-3, 4):
        y0 = seg * 66.0
        y1 = (seg + 1) * 66.0 if seg < 3 else y0 + 50.0
        yc = seg * 68.0
        curve_z = 382.0 + (abs(seg) ** 1.9) * 5.2
        tilt = seg * 4.2
        # Rotate pitch around X by putting width along Y — build directly via rotated box along Y
        # Use yaw=90 so pitch tilts along world Y!
        append_box(verts, indices, 0.0, yc, curve_z, 74.0, 40.0, 26.0, yaw_deg=90.0, pitch_deg=-tilt)
    return CMESH_STATIC, verts, indices


def build_lantern_stone():
    """Traditional Japanese stone Tōrō lantern (base, shaft, pagoda roof, finial)."""
    verts, indices = [], []
    append_tapered_cyl(verts, indices, (0, 0, 0),   (0, 0, 22),  34.0, 26.0, segs=6)
    append_tapered_cyl(verts, indices, (0, 0, 22),  (0, 0, 118), 13.0, 11.0, segs=8)
    append_tapered_cyl(verts, indices, (0, 0, 118), (0, 0, 134), 26.0, 30.0, segs=6)
    # Four slender corner posts around firebox
    for a_deg in (45, 135, 225, 315):
        a = math.radians(a_deg)
        cx, cy = math.cos(a) * 19.0, math.sin(a) * 19.0
        append_tapered_cyl(verts, indices, (cx, cy, 134), (cx, cy, 180), 3.6, 3.4, segs=6)
    # Swept pagoda roof + lotus finial
    append_tapered_cyl(verts, indices, (0, 0, 180), (0, 0, 212), 46.0, 12.0, segs=6)
    append_tapered_cyl(verts, indices, (0, 0, 212), (0, 0, 228), 10.0, 2.0, segs=6)
    return CMESH_STATIC, verts, indices


def build_lantern_core():
    """Warm glowing paper lantern firebox core (emissive, scales with sunset/moonlit!)."""
    verts, indices = [], []
    append_tapered_cyl(verts, indices, (0, 0, 136), (0, 0, 178), 15.0, 15.0, segs=8)
    return CMESH_STATIC, verts, indices


def build_sakura_trunk():
    """Gnarled leaning ancient cherry blossom trunk + 3 spreading boughs."""
    verts, indices = [], []
    # Main curving trunk
    append_tapered_cyl(verts, indices, (0, 0, -10), (22, 10, 105), 34.0, 23.0, segs=10)
    append_tapered_cyl(verts, indices, (22, 10, 105), (54, 18, 225), 23.0, 15.0, segs=10)
    # 3 spreading graceful branches
    append_tapered_cyl(verts, indices, (42, 14, 185), (145, -55, 290), 14.0, 7.0, segs=8)
    append_tapered_cyl(verts, indices, (50, 16, 210), (-60, 110, 305), 13.0, 6.5, segs=8)
    append_tapered_cyl(verts, indices, (52, 18, 220), (80,  95, 335), 12.0, 6.0, segs=8)
    return CMESH_STATIC, verts, indices


def build_sakura_canopy():
    """
    Lush Ghibli/Genshin-style multi-lobe cherry blossom canopy.
    Uses outward radial cluster normals so foliage shades softly & glows with backlit sun translucency!
    """
    verts, indices = [], []
    lobes = [
        ( 65.0,  20.0, 315.0, 115.0, 105.0, 72.0),
        (155.0, -55.0, 295.0,  95.0,  88.0, 62.0),
        (-55.0, 110.0, 310.0,  98.0,  92.0, 64.0),
        ( 90.0, 105.0, 355.0,  88.0,  82.0, 58.0),
        (  5.0, -35.0, 275.0,  82.0,  78.0, 54.0),
        (135.0,  45.0, 265.0,  76.0,  74.0, 50.0),
    ]
    canopy_center = (65.0, 35.0, 270.0)
    stacks, slices = 7, 12
    for (cx, cy, cz, rx, ry, rz) in lobes:
        base = len(verts)
        for st in range(stacks + 1):
            phi = math.pi * st / stacks
            sp, cp = math.sin(phi), math.cos(phi)
            for sl in range(slices + 1):
                th = 2.0 * math.pi * sl / slices
                dx, dy, dz = sp * math.cos(th), sp * math.sin(th), cp
                # Soft organic puff perturbation
                puff = 1.0 + 0.11 * math.sin(th * 3.0 + phi * 2.0)
                wx = cx + dx * rx * puff
                wy = cy + dy * ry * puff
                wz = cz + dz * rz * puff
                # Blend local sphere normal with canopy-outward normal for painterly backlit shading!
                ox, oy, oz = norm3(wx - canopy_center[0], wy - canopy_center[1], (wz - canopy_center[2]) * 1.25)
                nx, ny, nz = norm3(dx * 0.35 + ox * 0.65, dy * 0.35 + oy * 0.65, dz * 0.35 + oz * 0.65)
                verts.append((wx, wy, wz, nx, ny, nz, sl / slices, st / stacks))
        stride = slices + 1
        for st in range(stacks):
            for sl in range(slices):
                a = base + st * stride + sl
                b = a + stride
                indices.extend([a, b, a + 1, a + 1, b, b + 1])
    return CMESH_STATIC, verts, indices


def build_pond_disc():
    """Smooth circular reflective koi pond surface (radius 165 cm)."""
    verts, indices = [], []
    segs = 32
    verts.append((0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.5, 0.5))
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        c, s = math.cos(a), math.sin(a)
        verts.append((c * 165.0, s * 165.0, 0.0, 0.0, 0.0, 1.0, 0.5 + 0.5 * c, 0.5 + 0.5 * s))
    for i in range(segs):
        indices.extend([0, 1 + i, 2 + i])
    return CMESH_STATIC, verts, indices


def build_crystal_monolith():
    """Crisp faceted double-terminated hexagonal spirit crystal (reused for Chaos-Lite shards!)."""
    verts, indices = [], []
    segs = 6
    top = (0.0, 0.0, 72.0)
    bot = (0.0, 0.0, -48.0)
    mid_top = [(math.cos(2 * math.pi * i / segs) * 24.0, math.sin(2 * math.pi * i / segs) * 24.0, 26.0) for i in range(segs)]
    mid_bot = [(math.cos(2 * math.pi * i / segs) * 20.0, math.sin(2 * math.pi * i / segs) * 20.0, -14.0) for i in range(segs)]

    def add_tri(a, b, c):
        ux, uy, uz = b[0] - a[0], b[1] - a[1], b[2] - a[2]
        vx, vy, vz = c[0] - a[0], c[1] - a[1], c[2] - a[2]
        nx, ny, nz = norm3(uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx)
        base = len(verts)
        for p, uv in [(a, (0.5, 1.0)), (b, (0.0, 0.0)), (c, (1.0, 0.0))]:
            verts.append((p[0], p[1], p[2], nx, ny, nz, uv[0], uv[1]))
        indices.extend([base, base + 1, base + 2])

    for i in range(segs):
        ni = (i + 1) % segs
        add_tri(top, mid_top[i], mid_top[ni])
        add_tri(mid_top[i], mid_bot[i], mid_bot[ni])
        add_tri(mid_top[i], mid_bot[ni], mid_top[ni])
        add_tri(bot, mid_bot[ni], mid_bot[i])
    return CMESH_STATIC, verts, indices


def build_sky_islet():
    """Distant floating rocky sky-islet with lush green plateau cap."""
    verts, indices = [], []
    append_tapered_cyl(verts, indices, (0, 0, -165), (0, 0, 0), 12.0, 145.0, segs=9)
    append_tapered_cyl(verts, indices, (0, 0, 0), (0, 0, 18), 152.0, 138.0, segs=9)
    return CMESH_STATIC, verts, indices


def build_chidori_hero():
    """
    Sculpted 14-bone GPU-skinned stylized anime swordfighter ('Chidori'):
    - Iconic wide-brimmed conical lacquer ronin kasa hat (unmistakable silhouette!)
    - Haori combat tunic, armored shoulder pauldrons, flowing pleated hakama
    - Long glowing curved plasma katana skinned to right hand (bone 7)!
    UV.x encodes material part ID for crisp anime multi-tone suit shading (zero textures!):
      0.0-0.25 = Deep indigo/obsidian kimono/hakama
      0.25-0.50 = Ivory/pearl haori upper & sash
      0.50-0.75 = Warm lacquer gold trim / kasa hat
      0.75-1.00 = Electric blazing cyan plasma katana blade!
    """
    verts, indices = [], []

    def add_ellipsoid(cx, cy, cz, rx, ry, rz, j0, w0, mat_u, j1=0, w1=0, stacks=6, slices=10):
        base = len(verts)
        for st in range(stacks + 1):
            phi = math.pi * st / stacks
            sp, cp = math.sin(phi), math.cos(phi)
            for sl in range(slices + 1):
                th = 2.0 * math.pi * sl / slices
                dx, dy, dz = sp * math.cos(th), sp * math.sin(th), cp
                nx, ny, nz = norm3(dx / max(rx, 1e-3), dy / max(ry, 1e-3), dz / max(rz, 1e-3))
                verts.append((
                    cx + dx * rx, cy + dy * ry, cz + dz * rz,
                    nx, ny, nz, j0, j1, 0, 0, w0, w1, 0, 0, mat_u, st / stacks
                ))
        stride = slices + 1
        for st in range(stacks):
            for sl in range(slices):
                a = base + st * stride + sl
                b = a + stride
                indices.extend([a, b, a + 1, a + 1, b, b + 1])

    def add_limb(p0, p1, r0, r1, j0, mat_u, rings=4, slices=10):
        base = len(verts)
        for r in range(rings + 1):
            t = r / rings
            cx = p0[0] + (p1[0] - p0[0]) * t
            cy = p0[1] + (p1[1] - p0[1]) * t
            cz = p0[2] + (p1[2] - p0[2]) * t
            rad = r0 + (r1 - r0) * t
            for sl in range(slices + 1):
                th = 2.0 * math.pi * sl / slices
                nx, ny = math.cos(th), math.sin(th)
                verts.append((
                    cx + nx * rad, cy + ny * rad, cz,
                    nx, ny, 0.0, j0, 0, 0, 0, 255, 0, 0, 0, mat_u, t
                ))
        stride = slices + 1
        for r in range(rings):
            for sl in range(slices):
                a = base + r * stride + sl
                b = a + stride
                indices.extend([a, b, a + 1, a + 1, b, b + 1])

    # Pelvis / Obi Sash (bone 0)
    add_ellipsoid(0.0, 0.0, 92.0, 12.0, 16.5, 11.5, 0, 255, 0.62)  # Gold/crimson obi sash
    # Waist / Torso Haori (bones 1, 2)
    add_ellipsoid(0.0, 0.0, 113.0, 11.0, 14.5, 16.0, 1, 215, 0.36, 0, 40) # Ivory haori
    add_ellipsoid(0.0, 0.0, 134.0, 13.5, 20.5, 17.0, 2, 235, 0.36, 1, 20)
    # Armored Shoulder Pauldrons (indigo + gold trim)
    add_ellipsoid(0.0,  22.5, 144.0, 9.5, 10.0, 7.5, 4, 190, 0.12, 2, 65)
    add_ellipsoid(0.0, -22.5, 144.0, 9.5, 10.0, 7.5, 6, 190, 0.12, 2, 65)

    # Head (bone 3) + Iconic Wide Conical Ronin Kasa Hat!
    add_ellipsoid(0.0, 0.0, 159.0, 10.2, 9.8, 11.5, 3, 255, 0.12)
    # Conical Kasa Hat (24-segment dramatic wide brim, radius 37 cm, height 16 cm)
    segs = 24
    apex_idx = len(verts)
    verts.append((0.0, 0.0, 185.0, 0.0, 0.0, 1.0, 3, 0, 0, 0, 255, 0, 0, 0, 0.62, 0.0))
    rim_start = len(verts)
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        c, s = math.cos(a), math.sin(a)
        nx, ny, nz = norm3(c * 0.48, s * 0.48, 0.88)
        verts.append((c * 38.0, s * 38.0, 168.0, nx, ny, nz, 3, 0, 0, 0, 255, 0, 0, 0, 0.62, 1.0))
    for i in range(segs):
        indices.extend([apex_idx, rim_start + i, rim_start + i + 1])
    # Underside dark lacquer hat cone
    under_idx = len(verts)
    verts.append((0.0, 0.0, 172.0, 0.0, 0.0, -1.0, 3, 0, 0, 0, 255, 0, 0, 0, 0.12, 0.0))
    urim = len(verts)
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        c, s = math.cos(a), math.sin(a)
        verts.append((c * 38.0, s * 38.0, 168.0, 0.0, 0.0, -1.0, 3, 0, 0, 0, 255, 0, 0, 0, 0.12, 1.0))
    for i in range(segs):
        indices.extend([under_idx, urim + i + 1, urim + i])

    # Arms (bones 4-5 Left, 6-7 Right)
    add_limb((0.0,  22.0, 142.0), (0.0,  23.5, 116.0), 6.2, 5.2, 4, 0.36)
    add_limb((0.0,  23.5, 116.0), (2.0,  24.5,  88.0), 5.0, 3.8, 5, 0.12)
    add_ellipsoid(2.5, 24.5, 84.0, 4.2, 3.8, 5.0, 5, 255, 0.12)

    add_limb((0.0, -22.0, 142.0), (0.0, -23.5, 116.0), 6.2, 5.2, 6, 0.36)
    add_limb((0.0, -23.5, 116.0), (2.0, -24.5,  88.0), 5.0, 3.8, 7, 0.12)
    add_ellipsoid(2.5, -24.5, 84.0, 4.2, 3.8, 5.0, 7, 255, 0.12)

    # Iconic Curved Plasma Katana skinned to Right Hand (bone 7)!
    # Hilt + Gold Tsuba Handguard
    add_ellipsoid(-10.0, -24.5, 84.0, 14.0, 2.2, 2.2, 7, 255, 0.12, stacks=4, slices=8)
    add_ellipsoid( 6.0,  -24.5, 84.0,  2.2, 7.0, 7.0, 7, 255, 0.62, stacks=4, slices=10)
    # Blazing Electric-Cyan Katana Blade (mat_u = 0.92 -> emissive plasma edge!)
    add_ellipsoid(66.0, -24.5, 86.0, 62.0, 1.8, 3.6, 7, 255, 0.92, stacks=5, slices=10)

    # Wide Pleated Hakama Legs + Greaves (bones 8-10 Left, 11-13 Right)
    add_limb((0.0,  12.0, 88.0), (0.0,  13.0, 46.0), 11.5, 9.0, 8,  0.12)
    add_limb((0.0,  13.0, 46.0), (0.0,  12.0,  8.0),  7.2, 4.6, 9,  0.12)
    add_ellipsoid(6.0, 12.0, 4.5, 11.5, 5.2, 4.5, 10, 255, 0.62)

    add_limb((0.0, -12.0, 88.0), (0.0, -13.0, 46.0), 11.5, 9.0, 11, 0.12)
    add_limb((0.0, -13.0, 46.0), (0.0, -12.0,  8.0),  7.2, 4.6, 12, 0.12)
    add_ellipsoid(6.0, -12.0, 4.5, 11.5, 5.2, 4.5, 13, 255, 0.62)

    return CMESH_SKINNED, verts, indices


def build_chidori_scene_bytes():
    meshes = [
        build_island_top(),       # 0
        build_island_cliff(),     # 1
        build_shrine_dais(),      # 2
        build_torii_gate(),       # 3
        build_lantern_stone(),    # 4
        build_lantern_core(),     # 5
        build_sakura_trunk(),     # 6
        build_sakura_canopy(),    # 7
        build_pond_disc(),        # 8
        build_crystal_monolith(), # 9 (also reused by Chaos-Lite shards!)
        build_sky_islet(),        # 10
        build_chidori_hero(),     # 11 (14-bone GPU-skinned swordfighter!)
    ]

    instances = []
    def add_i(m, flags, pos, yaw, scale, color, rough=0.55, bob=0.0, phase=0.0, spin=0.0):
        instances.append((m, flags, pos, yaw, scale, color, rough, bob, phase, spin))

    # Floating Island Plateau & Craggy Cliff Underside
    add_i(0, CINST_GRASS_FLOOR, (0, 0, 0), 0.0, (1, 1, 1), (0.20, 0.56, 0.28), 0.88)
    add_i(1, CINST_ROCK,        (0, 0, 0), 0.0, (1, 1, 1), (0.34, 0.36, 0.44), 0.90)

    # Stepped Sacred Marble Shrine Dais & Approach Path
    add_i(2, CINST_CAST_SHADOW, (0, 0, 0), 0.0, (1, 1, 1), (0.86, 0.83, 0.76), 0.48)

    # Grand Vermilion Torii Gate framing the shrine approach!
    add_i(3, CINST_CAST_SHADOW | CINST_OUTLINE, (-530, 0, 0), 0.0, (1.05, 1.05, 1.05), (0.88, 0.16, 0.12), 0.38)

    # Reflective Sky-Mirror Koi Pond on courtyard right
    add_i(8, CINST_WATER, (285, 235, -3.5), 0.0, (1.0, 1.0, 1.0), (0.14, 0.52, 0.74), 0.08)

    # 4 Traditional Stone Lanterns (Tōrō) flanking Torii & Shrine
    lantern_pos = [(-385, -165, 0), (-385, 165, 0), (210, -245, 0), (-110, 315, 0)]
    for (lx, ly, lz) in lantern_pos:
        add_i(4, CINST_CAST_SHADOW, (lx, ly, lz), 0.0, (0.95, 0.95, 0.95), (0.64, 0.63, 0.60), 0.78)
        add_i(5, CINST_EMISSIVE | CINST_LANTERN, (lx, ly, lz), 0.0, (0.95, 0.95, 0.95), (1.00, 0.78, 0.34), 0.20)

    # 2 Ancient Sculpted Sakura Cherry Blossom Trees!
    sakura_sites = [(-360, 295, 0, -25.0, 1.08), (340, -275, 0, 145.0, 1.00)]
    for (sx, sy, sz, yaw, sc) in sakura_sites:
        add_i(6, CINST_CAST_SHADOW, (sx, sy, sz), yaw, (sc, sc, sc), (0.28, 0.20, 0.18), 0.85)
        add_i(7, CINST_CAST_SHADOW | CINST_SAKURA, (sx, sy, sz), yaw, (sc, sc, sc), (1.00, 0.64, 0.78), 0.65)

    # 6 Floating Rotating Spirit Crystal Monoliths orbiting the shrine perimeter (smashable!)
    crystal_colors = [
        (0.24, 0.90, 1.00), (0.98, 0.58, 0.86), (0.38, 0.96, 0.74),
        (0.28, 0.86, 1.00), (1.00, 0.76, 0.32), (0.62, 0.52, 1.00),
    ]
    for i in range(6):
        ang = (2.0 * math.pi * i) / 6.0 + 0.45
        rad = 335.0 if (i % 2 == 0) else 415.0
        add_i(9, CINST_CAST_SHADOW | CINST_OUTLINE | CINST_EMISSIVE | CINST_CRYSTAL,
              (math.cos(ang) * rad, math.sin(ang) * rad, 95.0),
              math.degrees(ang), (0.92, 0.92, 1.15), crystal_colors[i], 0.18,
              bob=18.0, phase=i * 1.1, spin=0.85)

    # 4 Distant Floating Sky-Islets in the cloud sea for dramatic sky-world depth
    islets = [
        ( 1650,  1150,  140, 1.9, 14.0, 0.2),
        (-1850,  1200,  260, 2.2, 18.0, 1.8),
        ( 1400, -1650,  -40, 1.6, 12.0, 3.1),
        (-1550, -1450,  190, 1.8, 16.0, 4.5),
    ]
    for (ix, iy, iz, isc, bob, ph) in islets:
        add_i(10, CINST_ISLET | CINST_ROCK, (ix, iy, iz), ph * 40.0, (isc, isc, isc), (0.34, 0.42, 0.52), 0.82, bob=bob, phase=ph)

    # Hero Anime Swordfighter ('Chidori') at the center of the sacred dais!
    add_i(11, CINST_CAST_SHADOW | CINST_OUTLINE | CINST_HERO, (0, 0, 22), 0.0, (1.0, 1.0, 1.0), (0.92, 0.94, 0.98), 0.32)

    # 2,400 GPU-instanced stylized grass blades organically scattered across the emerald courtyard
    rng = random.Random(20260509)
    grass = []
    attempts = 0
    while len(grass) < 2400 and attempts < 18000:
        attempts += 1
        ang = rng.uniform(0.0, 2.0 * math.pi)
        rad = math.sqrt(rng.uniform(0.0, 1.0)) * 710.0
        gx, gy = math.cos(ang) * rad, math.sin(ang) * rad
        # Carve out central marble dais
        if rad < 258.0:
            continue
        # Carve out flagstone approach path from Torii gate
        if gx < -240.0 and gx > -590.0 and abs(gy) < 92.0:
            continue
        # Carve out reflective Koi Pond
        if (gx - 285.0) ** 2 + (gy - 235.0) ** 2 < 180.0 ** 2:
            continue
        # Estimate plateau surface height to seat grass roots cleanly
        t = rad / 765.0
        gz = 1.5 + 4.5 * math.sin(gx * 0.005) * math.cos(gy * 0.005) * t
        yaw_rad = rng.uniform(0.0, 6.2831853)
        h_scale = rng.uniform(0.75, 1.55)
        # Pack angle [0..2pi] + scale [0.75..1.55] cleanly into float angleScale = floor(scale*100)*10 + angle
        packed = math.floor(h_scale * 100.0) * 10.0 + yaw_rad
        grass.append((gx, gy, gz, packed))

    out = bytearray()
    out += struct.pack("<IIIII", CHIDORI_MAGIC, CHIDORI_VERSION, len(meshes), len(instances), len(grass))
    for mflags, verts, indices in meshes:
        out += struct.pack("<III", mflags, len(verts), len(indices))
        if mflags == CMESH_SKINNED:
            for v in verts:
                out += struct.pack("<ffffffBBBBBBBBff", *v)
        else:
            for v in verts:
                out += struct.pack("<ffffffff", *v)
        for idx in indices:
            out += struct.pack("<H", idx)
    for (m, flags, pos, yaw, scale, color, rough, bob, phase, spin) in instances:
        out += struct.pack("<II3ff3f3fffff", m, flags, pos[0], pos[1], pos[2], yaw,
                           scale[0], scale[1], scale[2], color[0], color[1], color[2],
                           rough, bob, phase, spin)
    for (gx, gy, gz, packed) in grass:
        out += struct.pack("<ffff", gx, gy, gz, packed)
    return bytes(out)


def find_emsdk():
    root = Path(os.environ.get("WASM_EMSDK_ROOT") or os.environ.get("EMSDK") or "/Users/juminoz/UE/emsdk-6.0.10")
    return root / "upstream/emscripten/em++", root / "upstream/bin/clang++", root / "upstream/bin/wasm-opt"


def run(cmd, env=None):
    res = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        print("CMD FAILED:", " ".join(str(x) for x in cmd), file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        sys.exit(res.returncode)


def brotli_size(p: Path):
    br = p.with_suffix(p.suffix + ".br")
    if shutil.which("brotli"):
        run(["brotli", "-q", "11", "-f", "-o", str(br), str(p)])
        return br.stat().st_size
    return p.stat().st_size


def compile_standalone(clangxx, wasm_opt, src: Path, out_wasm: Path):
    run([
        str(clangxx), "--target=wasm32", "-std=c++20", "-Oz", "-flto", "-nostdlib",
        "-fno-exceptions", "-fno-rtti", "-fno-builtin", "-fvisibility=hidden",
        "-mbulk-memory", "-mnontrapping-fptoint", "-msign-ext",
        "-Wl,--no-entry", "-Wl,--export-dynamic", "-Wl,--strip-all", "-Wl,--gc-sections", "-Wl,--lto-O3",
        str(src), "-o", str(out_wasm),
    ])
    if wasm_opt.exists():
        run([
            str(wasm_opt), str(out_wasm), "-o", str(out_wasm), "-Oz",
            "--enable-bulk-memory", "--enable-nontrapping-float-to-int", "--enable-sign-ext",
            "--merge-similar-functions", "--strip-debug", "--strip-producers", "--vacuum", "--dce",
        ])


def compile_core(emxx, wasm_opt, out_dir: Path):
    env = os.environ.copy()
    jbr = "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin"
    if os.path.isdir(jbr):
        env["PATH"] = jbr + ":" + env.get("PATH", "")

    exported = [
        "_ch_init", "_ch_load_scene", "_ch_resize", "_ch_frame",
        "_ch_pointer_drag", "_ch_set_move_input", "_ch_trigger_slash", "_ch_trigger_dash",
        "_ch_set_tod", "_ch_set_auto_demo", "_ch_set_module_flags",
        "_ch_set_scarf_verts", "_ch_set_shards", "_ch_set_particles",
        "_ch_get_hero_state", "_ch_dispatch_embed", "_malloc", "_free",
    ]
    out_js = out_dir / "chidori_core.js"
    out_wasm = out_dir / "chidori_core.wasm"
    cmd = [
        str(emxx), str(SHOWCASE_DIR / "chidori_core.cpp"), "-o", str(out_js),
        "-std=c++20", "-Oz", "-flto", "-fno-exceptions", "-fno-rtti", "-fno-math-errno",
        "-mbulk-memory", "-mnontrapping-fptoint", "-msign-ext",
        "-sWASM=1", "-sFILESYSTEM=0", "-sSUPPORT_LONGJMP=0", "-sNO_EXIT_RUNTIME=1",
        "-sMALLOC=emmalloc", "-sMIN_WEBGL_VERSION=2", "-sMAX_WEBGL_VERSION=2", "-sUSE_WEBGL2=1",
        "-sINITIAL_MEMORY=4194304", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=67108864",
        "-sSTACK_SIZE=65536", "-sENVIRONMENT=web", "-sMODULARIZE=1",
        "-sEXPORT_NAME=CreateChidoriShrine", "-sABORTING_MALLOC=0", "-sASSERTIONS=0",
        "-sEXPORTED_FUNCTIONS=" + json.dumps(exported),
        '-sEXPORTED_RUNTIME_METHODS=["UTF8ToString","stringToNewUTF8","HEAPU8","HEAPF32"]',
    ]
    if os.path.isdir(jbr):
        cmd += ["--closure", "1"]
    run(cmd, env=env)
    if wasm_opt.exists():
        run([
            str(wasm_opt), str(out_wasm), "-o", str(out_wasm), "-Oz",
            "--enable-bulk-memory", "--enable-nontrapping-float-to-int", "--enable-sign-ext",
            "--merge-similar-functions", "--strip-debug", "--strip-producers", "--vacuum", "--dce",
        ])


def main():
    ap = argparse.ArgumentParser(description="Compile Chidori Shrine sub-1 MB showcase.")
    ap.add_argument("--out", required=True)
    ap.add_argument("--with-net", action="store_true", help="Include optional net module (default: 0 bytes offline!)")
    args = ap.parse_args()

    out_dir = Path(args.out).resolve()
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    emxx, clangxx, wasm_opt = find_emsdk()

    # 1. Core Wasm32 WebGL2 anime renderer
    compile_core(emxx, wasm_opt, out_dir)

    # 2. Standalone opt-in Wasm32 side-modules
    compile_standalone(clangxx, wasm_opt, SHOWCASE_DIR / "nano_spring.cpp", out_dir / "nano_spring.wasm")
    compile_standalone(clangxx, wasm_opt, SHOWCASE_DIR / "chidori_physics.cpp", out_dir / "chidori_physics.wasm")
    compile_standalone(clangxx, wasm_opt, SHOWCASE_DIR / "chidori_particles.cpp", out_dir / "chidori_particles.wasm")
    compile_standalone(clangxx, wasm_opt, SHOWCASE_DIR / "chidori_audio.cpp", out_dir / "chidori_audio.wasm")

    modules = ["core", "spring", "physics", "particles", "audio"]
    if args.with_net:
        compile_standalone(clangxx, wasm_opt, RUNTIME_MODULES / "nano_net.cpp", out_dir / "nano_net.wasm")
        shutil.copy2(RUNTIME_JS / "nano_net_transport.js", out_dir / "nano_net_transport.js")
        modules.append("net")

    # 3. Compile stylized floating-island shrine scene binary
    (out_dir / "shrine.chds").write_bytes(build_chidori_scene_bytes())

    # 4. Copy showcase UI & modular loader
    shutil.copy2(SHOWCASE_DIR / "index.html", out_dir / "index.html")
    shutil.copy2(SHOWCASE_DIR / "chidori_loader.js", out_dir / "chidori_loader.js")

    # 5. Measure exact raw + Brotli-11 sizes and write manifest.json
    files = sorted([p for p in out_dir.iterdir() if p.is_file() and not p.name.endswith(".br") and p.name != "manifest.json"])
    rows = []
    tot_raw = tot_br = 0
    for f in files:
        r = f.stat().st_size
        b = brotli_size(f)
        tot_raw += r
        tot_br += b
        rows.append({"file": f.name, "raw": r, "br": b})

    manifest = {
        "title": "CHIDORI SHRINE — UE 5.9 Nano-Web (< 1 MB)",
        "modules": modules,
        "offlineZeroNet": not args.with_net,
        "totalRaw": tot_raw,
        "totalBrotli": tot_br,
        "files": rows,
    }
    mf = out_dir / "manifest.json"
    mf.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    mf_raw = mf.stat().st_size
    mf_br = brotli_size(mf)
    tot_raw += mf_raw
    tot_br += mf_br

    print(f"\n=== CHIDORI SHRINE BUILD COMPLETE ({'ONLINE' if args.with_net else 'OFFLINE — 0 BYTES NET'}) ===")
    print(f"{'File':<26} {'Raw':>10} {'Brotli-11':>10}")
    print("-" * 48)
    for row in rows:
        print(f"{row['file']:<26} {row['raw']/1024:>8.2f} KB {row['br']/1024:>8.2f} KB")
    print(f"{'manifest.json':<26} {mf_raw/1024:>8.2f} KB {mf_br/1024:>8.2f} KB")
    print("-" * 48)
    print(f"{'TOTAL SHOWCASE':<26} {tot_raw/1024:>8.2f} KB {tot_br/1024:>8.2f} KB  ({tot_raw/1048576:.3f} MB raw / {tot_br/1048576:.3f} MB Br)")


if __name__ == "__main__":
    main()
