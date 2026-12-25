#!/usr/bin/env python3
"""
UE 5.9 Nano-Web Modular Compiler & Scene Bundler (Extras/UnrealNanoWeb/Tools/nano_compile.py)

Compiles a UE scene + strictly opt-in Wasm32 micro-runtime modules into a sub-1 MB
(typically 60-150 KB raw / 25-60 KB Brotli!) WebGL2 web bundle that runs in 100% of
Android 10/11/12+ System WebViews with ZERO pthreads, ZERO COOP/COEP, ZERO WasmFS,
and ZERO bytes for unused subsystems (offline games bundle 0 bytes of networking).

Usage:
  python3 Extras/UnrealNanoWeb/Tools/nano_compile.py --preset minimal-offline --out /tmp/out_min
  python3 Extras/UnrealNanoWeb/Tools/nano_compile.py --preset action-offline  --out /tmp/out_action
  python3 Extras/UnrealNanoWeb/Tools/nano_compile.py --preset online-full     --out /tmp/out_online
"""

import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RUNTIME_DIR = ROOT / "Runtime"

NANO_SCENE_MAGIC = 0x4E53434E
NANO_SCENE_VERSION = 1
NANO_MESH_STATIC = 0
NANO_MESH_SKINNED = 1

INST_CAST_SHADOW = 1 << 0
INST_EMISSIVE = 1 << 1
INST_FLOOR_GRID = 1 << 2
INST_SKYLINE = 1 << 3
INST_HERO = 1 << 4
INST_NPC = 1 << 5

PRESETS = {
    "minimal-offline": {
        "name": "LowSpecBench (Bare-Minimum Offline: Core Only)",
        "modules": ["core"],
        "description": "Zero networking, zero physics, zero particles, zero audio. Pure WebGL2 + 14-bone GPU skinning + CSM shadow + UnrealEmbed bridge.",
    },
    "action-offline": {
        "name": "LowSpecBench (Offline Action: Core + Chaos-Lite Physics + Niagara-Lite VFX)",
        "modules": ["core", "physics", "particles"],
        "description": "Zero networking (0 bytes net stack!). Includes standalone Chaos-Lite rigid-body physics & Niagara-Lite GPU particle side-modules.",
    },
    "online-full": {
        "name": "LowSpecBench (Online Full: Core + Physics + Particles + Net + Audio)",
        "modules": ["core", "physics", "particles", "net", "audio"],
        "description": "All optional side-modules enabled: rigid-body physics, Niagara-lite particles, binary delta net replication, and spatial audio synth.",
    },
}


# ---- Procedural Static & 14-Bone GPU-Skinned Mesh Generators ----

def build_plane_mesh(size=100.0):
    h = size * 0.5
    verts = [
        (-h, -h, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0),
        ( h, -h, 0.0, 0.0, 0.0, 1.0, 1.0, 0.0),
        ( h,  h, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0),
        (-h,  h, 0.0, 0.0, 0.0, 1.0, 0.0, 1.0),
    ]
    indices = [0, 1, 2, 0, 2, 3]
    return NANO_MESH_STATIC, verts, indices


def build_cylinder_mesh(radius=50.0, height=100.0, segs=20):
    verts = []
    indices = []
    hz = height * 0.5
    # Side ring
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        nx, ny = math.cos(a), math.sin(a)
        u = i / segs
        verts.append((nx * radius, ny * radius, -hz, nx, ny, 0.0, u, 0.0))
        verts.append((nx * radius, ny * radius,  hz, nx, ny, 0.0, u, 1.0))
    for i in range(segs):
        b = i * 2
        indices += [b, b + 2, b + 3, b, b + 3, b + 1]
    # Top cap
    top_center = len(verts)
    verts.append((0.0, 0.0, hz, 0.0, 0.0, 1.0, 0.5, 0.5))
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        verts.append((math.cos(a) * radius, math.sin(a) * radius, hz, 0.0, 0.0, 1.0, 0.5, 0.5))
    for i in range(segs):
        indices += [top_center, top_center + 1 + i, top_center + 2 + i]
    # Bottom cap
    bot_center = len(verts)
    verts.append((0.0, 0.0, -hz, 0.0, 0.0, -1.0, 0.5, 0.5))
    for i in range(segs + 1):
        a = (2.0 * math.pi * i) / segs
        verts.append((math.cos(a) * radius, math.sin(a) * radius, -hz, 0.0, 0.0, -1.0, 0.5, 0.5))
    for i in range(segs):
        indices += [bot_center, bot_center + 2 + i, bot_center + 1 + i]
    return NANO_MESH_STATIC, verts, indices


def build_sphere_mesh(radius=50.0, stacks=10, slices=16):
    verts = []
    indices = []
    for st in range(stacks + 1):
        phi = math.pi * st / stacks
        sp, cp = math.sin(phi), math.cos(phi)
        for sl in range(slices + 1):
            theta = 2.0 * math.pi * sl / slices
            nx = sp * math.cos(theta)
            ny = sp * math.sin(theta)
            nz = cp
            verts.append((nx * radius, ny * radius, nz * radius, nx, ny, nz, sl / slices, st / stacks))
    stride = slices + 1
    for st in range(stacks):
        for sl in range(slices):
            a = st * stride + sl
            b = a + stride
            indices += [a, b, a + 1, a + 1, b, b + 1]
    return NANO_MESH_STATIC, verts, indices


def build_cube_mesh(size=100.0):
    h = size * 0.5
    faces = [
        (( 1, 0, 0), [( h,-h,-h), ( h, h,-h), ( h, h, h), ( h,-h, h)]),
        ((-1, 0, 0), [(-h, h,-h), (-h,-h,-h), (-h,-h, h), (-h, h, h)]),
        (( 0, 1, 0), [( h, h,-h), (-h, h,-h), (-h, h, h), ( h, h, h)]),
        (( 0,-1, 0), [(-h,-h,-h), ( h,-h,-h), ( h,-h, h), (-h,-h, h)]),
        (( 0, 0, 1), [(-h,-h, h), ( h,-h, h), ( h, h, h), (-h, h, h)]),
        (( 0, 0,-1), [(-h, h,-h), ( h, h,-h), ( h,-h,-h), (-h,-h,-h)]),
    ]
    verts, indices = [], []
    for (nx, ny, nz), pts in faces:
        base = len(verts)
        for (px, py, pz), (u, v) in zip(pts, [(0, 0), (1, 0), (1, 1), (0, 1)]):
            verts.append((px, py, pz, float(nx), float(ny), float(nz), float(u), float(v)))
        indices += [base, base + 1, base + 2, base, base + 2, base + 3]
    return NANO_MESH_STATIC, verts, indices


def build_skinned_humanoid(slim=True):
    """
    Generates an articulated 14-bone GPU-skinned anime mannequin character (Quinn/Manny proportions, ~176 cm tall)
    matching the exact bone hierarchy evaluated in nano_core.cpp::EvaluateSkeleton().
    """
    verts = []
    indices = []
    w_scale = 0.92 if slim else 1.08

    def add_ellipsoid(cx, cy, cz, rx, ry, rz, j0, w0, j1=0, w1=0, stacks=6, slices=10):
        base = len(verts)
        for st in range(stacks + 1):
            phi = math.pi * st / stacks
            sp, cp = math.sin(phi), math.cos(phi)
            for sl in range(slices + 1):
                th = 2.0 * math.pi * sl / slices
                dx, dy, dz = sp * math.cos(th), sp * math.sin(th), cp
                nx, ny, nz = dx / max(rx, 1e-3), dy / max(ry, 1e-3), dz / max(rz, 1e-3)
                nl = math.sqrt(nx * nx + ny * ny + nz * nz) or 1.0
                verts.append((
                    cx + dx * rx, cy + dy * ry, cz + dz * rz,
                    nx / nl, ny / nl, nz / nl,
                    j0, j1, 0, 0,
                    w0, w1, 0, 0,
                    sl / slices, st / stacks,
                ))
        stride = slices + 1
        for st in range(stacks):
            for sl in range(slices):
                a = base + st * stride + sl
                b = a + stride
                indices.extend([a, b, a + 1, a + 1, b, b + 1])

    def add_limb(p0, p1, r0, r1, j0, j1, rings=5, slices=10):
        base = len(verts)
        for r in range(rings + 1):
            t = r / rings
            cx = p0[0] + (p1[0] - p0[0]) * t
            cy = p0[1] + (p1[1] - p0[1]) * t
            cz = p0[2] + (p1[2] - p0[2]) * t
            rad = r0 + (r1 - r0) * t
            # Smooth dual-bone joint blending near endpoints
            wb = int(max(0, min(255, round(t * t * 255)))) if j1 != j0 else 0
            wa = 255 - wb
            for sl in range(slices + 1):
                th = 2.0 * math.pi * sl / slices
                nx, ny = math.cos(th), math.sin(th)
                verts.append((
                    cx + nx * rad, cy + ny * rad, cz,
                    nx, ny, 0.0,
                    j0, j1, 0, 0,
                    wa, wb, 0, 0,
                    sl / slices, t,
                ))
        stride = slices + 1
        for r in range(rings):
            for sl in range(slices):
                a = base + r * stride + sl
                b = a + stride
                # Outward CCW winding for Z-down limb segments (p0.z > p1.z)
                indices.extend([a, b, a + 1, a + 1, b, b + 1])

    # Pelvis & Waist (bones 0, 1)
    add_ellipsoid(0.0, 0.0, 92.0, 11.5 * w_scale, 16.0 * w_scale, 12.0, 0, 255)
    add_ellipsoid(0.0, 0.0, 112.0, 10.5 * w_scale, 14.0 * w_scale, 15.0, 1, 210, 0, 45)
    # Chest & Shoulders (bone 2)
    add_ellipsoid(0.0, 0.0, 134.0, 13.0 * w_scale, 20.5 * w_scale, 17.5, 2, 230, 1, 25)
    add_ellipsoid(0.0,  21.0 * w_scale, 143.0, 8.0, 8.0, 8.0, 4, 180, 2, 75)
    add_ellipsoid(0.0, -21.0 * w_scale, 143.0, 8.0, 8.0, 8.0, 6, 180, 2, 75)
    # Neck & Sculpted Head + Visor Crest (bone 3)
    add_ellipsoid(0.0, 0.0, 153.0, 5.5, 5.5, 7.0, 3, 200, 2, 55)
    add_ellipsoid(1.0, 0.0, 166.0, 11.2, 10.2, 12.8, 3, 255, stacks=8, slices=12)
    add_ellipsoid(9.5, 0.0, 166.5, 4.5, 7.8, 3.2, 3, 255, stacks=4, slices=8)
    # Left Arm (bones 4 -> 5)
    add_limb((0.0,  21.5, 142.0), (0.0,  23.0, 116.0), 6.2 * w_scale, 5.0 * w_scale, 4, 4)
    add_limb((0.0,  23.0, 116.0), (2.0,  24.0,  88.0), 4.9 * w_scale, 3.8 * w_scale, 5, 5)
    add_ellipsoid(2.5, 24.0, 84.0, 4.2, 3.8, 5.2, 5, 255)
    # Right Arm (bones 6 -> 7) + Stylized Energy Blade on Hero (slim=True)
    add_limb((0.0, -21.5, 142.0), (0.0, -23.0, 116.0), 6.2 * w_scale, 5.0 * w_scale, 6, 6)
    add_limb((0.0, -23.0, 116.0), (2.0, -24.0,  88.0), 4.9 * w_scale, 3.8 * w_scale, 7, 7)
    add_ellipsoid(2.5, -24.0, 84.0, 4.2, 3.8, 5.2, 7, 255)
    if slim:
        # Lightweight stylized blade attached to right hand bone (7) for dynamic Attack silhouette!
        add_ellipsoid(32.0, -24.0, 84.0, 34.0, 2.2, 3.6, 7, 255, stacks=4, slices=8)
    # Left Leg (bones 8 -> 9 -> 10)
    add_limb((0.0,  11.0,  88.0), (0.0,  11.0,  46.0), 8.2 * w_scale, 6.2 * w_scale, 8, 8)
    add_limb((0.0,  11.0,  46.0), (0.0,  11.0,   8.0), 6.0 * w_scale, 4.5 * w_scale, 9, 9)
    add_ellipsoid(5.5, 11.0, 4.5, 11.0, 5.2, 4.5, 10, 255)
    # Right Leg (bones 11 -> 12 -> 13)
    add_limb((0.0, -11.0,  88.0), (0.0, -11.0,  46.0), 8.2 * w_scale, 6.2 * w_scale, 11, 11)
    add_limb((0.0, -11.0,  46.0), (0.0, -11.0,   8.0), 6.0 * w_scale, 4.5 * w_scale, 12, 12)
    add_ellipsoid(5.5, -11.0, 4.5, 11.0, 5.2, 4.5, 13, 255)

    return NANO_MESH_SKINNED, verts, indices


def build_lowspecbench_scene_bytes():
    """
    Compiles the exact LowSpecBenchActor.cpp scene layout into compact binary .nscene format:
    - Plaza floor + 2-tier circular marble dais
    - 12 stylized colonnade pillars + 12 glowing golden orbs
    - 16 distant skyline blocks
    - 1 Hero GPU-skinned character (Quinn, center, Attack anim)
    - 5 Orbiting GPU-skinned NPCs (Manny/Quinn alternating, Jog anim)
    """
    meshes = [
        build_plane_mesh(100.0),          # 0: Plane
        build_cylinder_mesh(50.0, 100.0), # 1: Cylinder
        build_sphere_mesh(50.0),          # 2: Sphere (also used by optional physics side-module)
        build_cube_mesh(100.0),           # 3: Cube
        build_skinned_humanoid(True),     # 4: Quinn (Hero / slim)
        build_skinned_humanoid(False),    # 5: Manny (NPC / athletic)
    ]

    instances = []

    def add_inst(mesh_idx, flags, pos, yaw, scale, color, rough=0.55, orb_r=0.0, orb_a=0.0, orb_s=0.0):
        instances.append((mesh_idx, flags, pos, yaw, scale, color, rough, orb_r, orb_a, orb_s))

    # Plaza floor & stepped dais (exact coordinates & colors from LowSpecBenchActor.cpp)
    add_inst(0, INST_FLOOR_GRID, (0.0, 0.0, 0.0), 0.0, (60.0, 60.0, 1.0), (0.32, 0.54, 0.35), 0.85)
    add_inst(1, 0, (0.0, 0.0, 5.0), 0.0, (12.0, 12.0, 0.12), (0.84, 0.80, 0.72), 0.50)
    add_inst(1, INST_CAST_SHADOW, (0.0, 0.0, 14.0), 0.0, (3.2, 3.2, 0.16), (0.93, 0.87, 0.75), 0.42)

    # 12 colonnade pillars + golden glowing orbs
    for i in range(12):
        ang = (2.0 * math.pi * i) / 12.0
        px, py = math.cos(ang) * 780.0, math.sin(ang) * 780.0
        col = (0.90, 0.88, 0.84) if (i % 2 == 0) else (0.45, 0.62, 0.88)
        add_inst(1, INST_CAST_SHADOW, (px, py, 180.0), 0.0, (0.75, 0.75, 3.6), col, 0.48)
        add_inst(2, INST_EMISSIVE, (px, py, 395.0), 0.0, (0.65, 0.65, 0.65), (0.98, 0.78, 0.35), 0.20)

    # 16 distant skyline blocks
    for i in range(16):
        ang = (2.0 * math.pi * i) / 16.0 + 0.15
        dist = 1450.0 + (i % 3) * 260.0
        hs = 4.0 + (i % 4) * 2.2
        add_inst(3, INST_SKYLINE, (math.cos(ang) * dist, math.sin(ang) * dist, hs * 50.0),
                 math.degrees(ang), (2.2, 2.2, hs), (0.58 + (i % 3) * 0.08, 0.66, 0.82), 0.70)

    # Center Hero character (Quinn, Attack anim)
    add_inst(4, INST_CAST_SHADOW | INST_HERO, (0.0, 0.0, 22.0), 0.0, (1.0, 1.0, 1.0), (0.28, 0.74, 0.96), 0.32)

    # 5 Orbiting NPCs (Manny/Quinn alternating, Jog anim)
    npc_palette = [
        (0.95, 0.46, 0.38),
        (0.42, 0.88, 0.62),
        (0.94, 0.76, 0.32),
        (0.76, 0.52, 0.96),
        (0.92, 0.56, 0.74),
    ]
    for i in range(5):
        ang = (2.0 * math.pi * i) / 5.0
        rad = 290.0 + (i % 2) * 90.0
        mesh_idx = 5 if (i % 2 == 0) else 4
        add_inst(mesh_idx, INST_CAST_SHADOW | INST_NPC,
                 (math.cos(ang) * rad, math.sin(ang) * rad, 12.0),
                 math.degrees(ang) + 90.0, (0.96, 0.96, 0.96), npc_palette[i], 0.38,
                 orb_r=rad, orb_a=ang, orb_s=0.65)

    # Directional SunLight vector from LowSpecBenchActor FRotator(-45, -35, 0) -> direction TO sun
    pitch, yaw = math.radians(45.0), math.radians(-35.0 + 180.0)
    sun_dir = (math.cos(pitch) * math.cos(yaw), math.cos(pitch) * math.sin(yaw), math.sin(pitch))

    out = bytearray()
    out += struct.pack(
        "<IIII3ff3ff3ffff",
        NANO_SCENE_MAGIC,
        NANO_SCENE_VERSION,
        len(meshes),
        len(instances),
        sun_dir[0], sun_dir[1], sun_dir[2],
        3.5,
        1.0, 0.96, 0.88,
        1.2,
        0.55, 0.75, 1.0,
        640.0, 250.0, 110.0,
    )

    for mflags, verts, indices in meshes:
        out += struct.pack("<III", mflags, len(verts), len(indices))
        if mflags == NANO_MESH_SKINNED:
            for v in verts:
                out += struct.pack("<ffffffBBBBBBBBff", *v)
        else:
            for v in verts:
                out += struct.pack("<ffffffff", *v)
        for idx in indices:
            out += struct.pack("<H", idx)

    for (mesh_idx, flags, pos, yaw, scale, color, rough, orb_r, orb_a, orb_s) in instances:
        out += struct.pack(
            "<II3ff3f3fffff",
            mesh_idx, flags,
            pos[0], pos[1], pos[2],
            yaw,
            scale[0], scale[1], scale[2],
            color[0], color[1], color[2],
            rough, orb_r, orb_a, orb_s,
        )
    return bytes(out)


def find_emsdk():
    root = os.environ.get("WASM_EMSDK_ROOT") or os.environ.get("EMSDK") or "/Users/juminoz/UE/emsdk-6.0.10"
    p = Path(root)
    emxx = p / "upstream" / "emscripten" / "em++"
    clangxx = p / "upstream" / "bin" / "clang++"
    wasm_opt = p / "upstream" / "bin" / "wasm-opt"
    if not emxx.exists():
        raise FileNotFoundError(f"em++ not found at {emxx}. Set WASM_EMSDK_ROOT.")
    return emxx, clangxx, wasm_opt


def run(cmd, env=None):
    res = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        print("CMD FAILED:", " ".join(str(x) for x in cmd), file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        sys.exit(res.returncode)
    return res


def brotli_size(path: Path):
    br_path = path.with_suffix(path.suffix + ".br")
    if shutil.which("brotli"):
        run(["brotli", "-q", "11", "-f", "-o", str(br_path), str(path)])
        return br_path.stat().st_size
    return None


def compile_core(emxx: Path, wasm_opt: Path, out_dir: Path, use_closure: bool):
    src = RUNTIME_DIR / "core" / "nano_core.cpp"
    out_js = out_dir / "nano_core.js"
    out_wasm = out_dir / "nano_core.wasm"
    env = os.environ.copy()
    jbr_bin = "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin"
    if os.path.isdir(jbr_bin):
        env["PATH"] = jbr_bin + ":" + env.get("PATH", "")

    exported = [
        "_nano_init", "_nano_load_scene", "_nano_resize", "_nano_frame",
        "_nano_pointer_drag", "_nano_dispatch_embed",
        "_nano_set_physics_instances", "_nano_set_particle_buffer",
        "_nano_get_actor_pose", "_malloc", "_free",
    ]
    cmd = [
        str(emxx),
        str(src),
        "-o", str(out_js),
        "-std=c++20",
        "-Oz",
        "-flto",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-math-errno",
        "-mbulk-memory",
        "-mnontrapping-fptoint",
        "-msign-ext",
        "-sWASM=1",
        "-sFILESYSTEM=0",
        "-sSUPPORT_LONGJMP=0",
        "-sNO_EXIT_RUNTIME=1",
        "-sMALLOC=emmalloc",
        "-sMIN_WEBGL_VERSION=2",
        "-sMAX_WEBGL_VERSION=2",
        "-sUSE_WEBGL2=1",
        "-sINITIAL_MEMORY=4194304",
        "-sALLOW_MEMORY_GROWTH=1",
        "-sMAXIMUM_MEMORY=67108864",
        "-sSTACK_SIZE=65536",
        "-sENVIRONMENT=web",
        "-sMODULARIZE=1",
        "-sEXPORT_NAME=CreateUnrealNanoWeb",
        "-sABORTING_MALLOC=0",
        "-sASSERTIONS=0",
        "-sEXPORTED_FUNCTIONS=" + json.dumps(exported),
        '-sEXPORTED_RUNTIME_METHODS=["UTF8ToString","stringToNewUTF8","HEAPU8"]',
    ]
    if use_closure and os.path.isdir(jbr_bin):
        cmd += ["--closure", "1"]
    run(cmd, env=env)

    # Extra Binaryen pass for hardware-floor Wasm size
    if wasm_opt.exists():
        run([
            str(wasm_opt), str(out_wasm), "-o", str(out_wasm),
            "-Oz",
            "--enable-bulk-memory",
            "--enable-nontrapping-float-to-int",
            "--enable-sign-ext",
            "--merge-similar-functions",
            "--strip-debug",
            "--strip-producers",
            "--vacuum",
            "--dce",
        ])


def compile_side_module(clangxx: Path, wasm_opt: Path, name: str, out_dir: Path):
    src = RUNTIME_DIR / "modules" / f"nano_{name}.cpp"
    out_wasm = out_dir / f"nano_{name}.wasm"
    cmd = [
        str(clangxx),
        "--target=wasm32",
        "-std=c++20",
        "-Oz",
        "-flto",
        "-nostdlib",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-builtin",
        "-fvisibility=hidden",
        "-mbulk-memory",
        "-mnontrapping-fptoint",
        "-msign-ext",
        "-Wl,--no-entry",
        "-Wl,--export-dynamic",
        "-Wl,--strip-all",
        "-Wl,--gc-sections",
        "-Wl,--lto-O3",
        str(src),
        "-o", str(out_wasm),
    ]
    run(cmd)
    if wasm_opt.exists():
        run([
            str(wasm_opt), str(out_wasm), "-o", str(out_wasm),
            "-Oz",
            "--enable-bulk-memory",
            "--enable-nontrapping-float-to-int",
            "--enable-sign-ext",
            "--merge-similar-functions",
            "--strip-debug",
            "--strip-producers",
            "--vacuum",
            "--dce",
        ])


def write_index_html(out_dir: Path, manifest: dict):
    mods = set(manifest["modules"])
    net_script = '<script src="nano_net_transport.js"></script>\n' if "net" in mods else ""
    html = f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no">
<title>{manifest["name"]}</title>
<style>
  html,body,#canvas{{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:#0b1220;touch-action:none;}}
  #hud{{position:fixed;top:8px;left:8px;right:8px;pointer-events:none;font:12px/1.35 system-ui,-apple-system,sans-serif;color:#e8f2ff;display:flex;justify-content:space-between;align-items:flex-start;gap:8px;}}
  .pill{{background:rgba(10,16,30,.72);backdrop-filter:blur(6px);border:1px solid rgba(120,180,255,.28);border-radius:10px;padding:6px 10px;}}
  #badge{{color:#64f0c8;font-weight:700;}}
</style>
</head>
<body>
<canvas id="canvas"></canvas>
<div id="hud">
  <div class="pill"><span id="badge">UE 5.9 Nano-Web</span> &middot; <span id="stat">Booting...</span></div>
</div>
<script>window.__NANO_MANIFEST__={json.dumps(manifest)};</script>
{net_script}<script src="nano_core.js"></script>
<script src="nano_loader.js"></script>
<script>
window.addEventListener("ue-embed-message", function(ev){{
  var d = ev.detail || {{}};
  if (d.target === "__embed" && d.method === "metrics") {{
    try {{
      var m = JSON.parse(d.payload);
      var el = document.getElementById("stat");
      if (el) el.textContent = m.fps + " FPS (" + m.avgMs + "ms) | " + m.drawCalls + " draws / " + m.triangles + " tris | mods: " + m.modules;
    }} catch(_){{}}
  }}
}});
</script>
</body>
</html>
"""
    (out_dir / "index.html").write_text(html, encoding="utf-8")


def main():
    ap = argparse.ArgumentParser(description="Compile a modular sub-1 MB UE 5.9 Nano-Web bundle.")
    ap.add_argument("--preset", choices=list(PRESETS.keys()), default="action-offline")
    ap.add_argument("--modules", help="Comma-separated custom module list (always includes core), e.g. core,physics")
    ap.add_argument("--out", required=True, help="Output directory")
    ap.add_argument("--no-closure", action="store_true", help="Disable Closure Compiler JS minification")
    args = ap.parse_args()

    out_dir = Path(args.out).resolve()
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    emxx, clangxx, wasm_opt = find_emsdk()

    if args.modules:
        mods = ["core"] + [m.strip() for m in args.modules.split(",") if m.strip() and m.strip() != "core"]
        name = f"LowSpecBench (Custom: {','.join(mods)})"
        desc = "Custom modular selection"
    else:
        mods = list(PRESETS[args.preset]["modules"])
        name = PRESETS[args.preset]["name"]
        desc = PRESETS[args.preset]["description"]

    # 1. Compile core WebGL2 + skeletal runtime
    compile_core(emxx, wasm_opt, out_dir, use_closure=not args.no_closure)

    # 2. Compile ONLY selected optional side-modules (0 bytes for omitted modules!)
    for mod in mods:
        if mod == "core":
            continue
        if mod not in ("physics", "particles", "net", "audio"):
            raise ValueError(f"Unknown module: {mod}")
        compile_side_module(clangxx, wasm_opt, mod, out_dir)

    # 3. Copy JS loader (+ opt-in net transport ONLY if "net" enabled!)
    shutil.copy2(RUNTIME_DIR / "js" / "nano_loader.js", out_dir / "nano_loader.js")
    if "net" in mods:
        shutil.copy2(RUNTIME_DIR / "js" / "nano_net_transport.js", out_dir / "nano_net_transport.js")

    # 4. Compile UE scene -> compact binary scene.nscene
    scene_bytes = build_lowspecbench_scene_bytes()
    (out_dir / "scene.nscene").write_bytes(scene_bytes)

    # 5. Write manifest & index.html, then compute exact raw + Brotli budget
    manifest = {
        "name": name,
        "preset": args.preset,
        "description": desc,
        "modules": mods,
        "scene": "scene.nscene",
        "maxDpr": 1.5,
    }
    write_index_html(out_dir, manifest)
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    # Measure every emitted runtime file (excluding .br itself)
    files = sorted([p for p in out_dir.iterdir() if p.is_file() and not p.name.endswith(".br")])
    total_raw = 0
    total_br = 0
    report_rows = []
    for f in files:
        raw = f.stat().st_size
        br = brotli_size(f) or raw
        total_raw += raw
        total_br += br
        report_rows.append({"file": f.name, "rawBytes": raw, "brotliBytes": br})

    # Re-write manifest with final measured bundleBytes
    manifest["bundleBytes"] = {"raw": total_raw, "brotli": total_br, "files": report_rows}
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    write_index_html(out_dir, manifest)

    print(f"\n=== UnrealNanoWeb Build Complete: {name} ===")
    print(f"Modules included: {mods}")
    omitted = [m for m in ("physics", "particles", "net", "audio") if m not in mods]
    print(f"Modules omitted (0 bytes): {omitted if omitted else ['none']}")
    print(f"{'File':<28} {'Raw':>10} {'Brotli-11':>10}")
    print("-" * 50)
    for r in report_rows:
        print(f"{r['file']:<28} {r['rawBytes']/1024:>8.2f} KB {r['brotliBytes']/1024:>8.2f} KB")
    print("-" * 50)
    print(f"{'TOTAL RUNTIME + SCENE':<28} {total_raw/1024:>8.2f} KB {total_br/1024:>8.2f} KB  ({total_raw/1048576:.3f} MB raw / {total_br/1048576:.3f} MB Br)")


if __name__ == "__main__":
    main()
