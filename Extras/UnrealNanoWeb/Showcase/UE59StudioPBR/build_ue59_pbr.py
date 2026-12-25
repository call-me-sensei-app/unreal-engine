#!/usr/bin/env python3
"""
Builds the UE 5.9 AAA PBR Nano-Web Showcase:
  - Tiny (< 100 KB raw / < 35 KB Brotli) modular Wasm32 UE 5.9 PBR engine (RGBA16F HDR + GGX IBL +
    Dual-Kawase Bloom + 16-tap Poisson Soft Shadows + Planar Wet-Floor Reflection + ACES + FXAA)
  - Real exported UE 5.9 SKM_Quinn_Simple & SKM_Manny_Simple skeletal meshes, real motion-captured
    UAnimSequence clips, and real 1K PBR texture maps (Albedo, Normal, Metallic/Roughness/AO).
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

SHOWCASE_DIR = Path(__file__).resolve().parent
NANO_ROOT = SHOWCASE_DIR.parent.parent
TOOLS_DIR = NANO_ROOT / "Tools"
RUNTIME_MODULES = NANO_ROOT / "Runtime" / "modules"


def find_emsdk():
    root = Path(os.environ.get("WASM_EMSDK_ROOT") or os.environ.get("EMSDK") or (Path.home() / "UE" / "emsdk-6.0.10"))
    return root / "upstream/emscripten/em++", root / "upstream/bin/clang++", root / "upstream/bin/wasm-opt"


def run(cmd, env=None):
    res = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        print("CMD FAILED:", " ".join(str(x) for x in cmd), file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        sys.exit(res.returncode)
    return res


def brotli_size(p: Path):
    br = p.with_suffix(p.suffix + ".br")
    if shutil.which("brotli"):
        run(["brotli", "-q", "11", "-f", "-o", str(br), str(p)])
        return br.stat().st_size
    return p.stat().st_size


def compile_core(emxx, wasm_opt, out_dir: Path, core_defines=None):
    env = os.environ.copy()
    has_java = False
    if shutil.which("java"):
        try:
            has_java = subprocess.run(["java", "-version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5).returncode == 0
        except Exception:
            has_java = False
    if not has_java:
        for cand in (os.path.join(os.environ.get("JAVA_HOME", ""), "bin"), "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin"):
            exe = os.path.join(cand, "java")
            if cand and os.path.isfile(exe):
                try:
                    if subprocess.run([exe, "-version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5).returncode == 0:
                        env["PATH"] = cand + os.pathsep + env.get("PATH", "")
                        has_java = True
                        break
                except Exception:
                    pass

    cd = {
        "UE59_FEAT_SKINNING": 1, "UE59_FEAT_SHADOWS": 1, "UE59_FEAT_PLANAR_REFL": 1,
        "UE59_FEAT_BLOOM": 1, "UE59_FEAT_MOTES": 1, "UE59_FEAT_EMBED_BRIDGE": 1,
    }
    if core_defines:
        cd.update(core_defines)

    exported = [
        "_ue59_init", "_ue59_load_mesh", "_ue59_upload_tex_rgba",
        "_ue59_resize", "_ue59_pointer_drag", "_ue59_set_zoom", "_ue59_set_preset",
        "_ue59_set_wetness", "_ue59_frame", "_malloc", "_free",
    ]
    if cd["UE59_FEAT_SKINNING"]:
        exported += ["_ue59_load_anim", "_ue59_set_anims"]
    if cd["UE59_FEAT_MOTES"]:
        exported += ["_ue59_set_motes"]
    if cd["UE59_FEAT_EMBED_BRIDGE"]:
        exported += ["_ue59_emit_metrics"]

    define_flags = [f"-D{k}={v}" for k, v in cd.items()]
    out_js = out_dir / "ue59_pbr_core.js"
    out_wasm = out_dir / "ue59_pbr_core.wasm"
    cmd = [
        str(emxx), str(SHOWCASE_DIR / "ue59_pbr_core.cpp"), "-o", str(out_js),
        "-std=c++20", "-Oz", "-flto", "-fno-exceptions", "-fno-rtti", "-fno-math-errno",
        "-mbulk-memory", "-mnontrapping-fptoint", "-msign-ext",
        *define_flags,
        "-sWASM=1", "-sFILESYSTEM=0", "-sSUPPORT_LONGJMP=0", "-sNO_EXIT_RUNTIME=1",
        "-sMALLOC=emmalloc", "-sMIN_WEBGL_VERSION=2", "-sMAX_WEBGL_VERSION=2", "-sUSE_WEBGL2=1",
        "-sINITIAL_MEMORY=16777216", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=134217728",
        "-sSTACK_SIZE=65536", "-sENVIRONMENT=web", "-sMODULARIZE=1",
        "-sEXPORT_NAME=CreateUE59PBR", "-sABORTING_MALLOC=0", "-sASSERTIONS=0",
        "-sEXPORTED_FUNCTIONS=" + json.dumps(exported),
        '-sEXPORTED_RUNTIME_METHODS=["UTF8ToString","stringToNewUTF8","HEAPU8"]',
    ]
    if has_java:
        cmd += ["--closure", "1"]
    run(cmd, env=env)
    if wasm_opt.exists():
        run([
            str(wasm_opt), str(out_wasm), "-o", str(out_wasm), "-Oz",
            "--enable-bulk-memory", "--enable-nontrapping-float-to-int", "--enable-sign-ext",
            "--merge-similar-functions", "--strip-debug", "--strip-producers", "--vacuum", "--dce",
        ])


def compile_side(clangxx, wasm_opt, src: Path, out_wasm: Path):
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--raw-export", required=True, help="Dir containing exported UE 5.9 FBX & TGA files")
    ap.add_argument("--out", required=True)
    ap.add_argument("--uproject", help="Optional .uproject to auto-tree-shake core #ifdefs and opt-in side-modules via ue59_auto_tree_shake.py")
    ap.add_argument("--mode", choices=["standalone", "shared-core", "off"], help="Override tree-shake mode when --uproject is given")
    ap.add_argument("--force-include", help="Comma-separated capabilities to pin ON (e.g. PLANAR_REFL,BLOOM,NIAGARA_VFX)")
    ap.add_argument("--force-strip", help="Comma-separated capabilities to force OFF")
    args = ap.parse_args()

    out_dir = Path(args.out).resolve()
    if out_dir in {Path("/"), Path.home().resolve(), Path.cwd().resolve()} or len(out_dir.parts) <= 2:
        raise SystemExit(f"Refusing to wipe dangerous --out directory: {out_dir}")
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    assets_dir = out_dir / "assets"
    assets_dir.mkdir(parents=True, exist_ok=True)

    emxx, clangxx, wasm_opt = find_emsdk()

    # Optional build-time auto-tree-growing/shaking when --uproject is provided
    sys.path.insert(0, str(TOOLS_DIR))
    import ue59_auto_tree_shake as ts
    core_defines = {
        "UE59_FEAT_SKINNING": 1, "UE59_FEAT_SHADOWS": 1, "UE59_FEAT_PLANAR_REFL": 1,
        "UE59_FEAT_BLOOM": 1, "UE59_FEAT_MOTES": 1, "UE59_FEAT_EMBED_BRIDGE": 1,
    }
    side_modules = ["NIAGARA_VFX"]
    analysis = None
    if args.uproject:
        fi = [x for x in (args.force_include or "").split(",") if x.strip()]
        fs = [x for x in (args.force_strip or "").split(",") if x.strip()]
        analysis = ts.analyze_uproject(Path(args.uproject), cli_mode=args.mode, cli_force_include=fi, cli_force_strip=fs)
        ts.print_audit(analysis)
        core_defines = analysis["coreDefines"]
        side_modules = analysis["sideModules"]

    # 1. Compile tiny (< 100 KB) AAA UE 5.9 PBR Wasm32 engine + strictly required opt-in side-modules
    compile_core(emxx, wasm_opt, out_dir, core_defines=core_defines)
    for feat in side_modules:
        rule = ts.FEATURE_RULES.get(feat)
        if rule and rule["kind"] == "side_module":
            compile_side(clangxx, wasm_opt, Path(rule["src"]), out_dir / rule["wasm_name"])
            if "js_companion" in rule and Path(rule["js_companion"]).exists():
                shutil.copy2(rule["js_companion"], out_dir / Path(rule["js_companion"]).name)
    shutil.copy2(SHOWCASE_DIR / "index.html", out_dir / "index.html")
    shutil.copy2(SHOWCASE_DIR / "ue59_pbr_loader.js", out_dir / "ue59_pbr_loader.js")
    if analysis:
        ts.emit_android_manifest(analysis, out_dir)

    # 2. Convert REAL UE 5.9 FBX meshes, animations, and 2K->1K PBR textures!
    run(["python3", str(TOOLS_DIR / "ue59_fbx_to_pbr.py"), str(Path(args.raw_export).resolve()), str(assets_dir)])

    # 3. Measure Engine Code vs Streamed Real UE 5.9 Assets separately!
    eng_files = sorted([p for p in out_dir.iterdir() if p.is_file() and p.suffix in (".wasm", ".js", ".html") and not p.name.endswith(".br")])
    asset_files = sorted([p for p in assets_dir.iterdir() if p.is_file() and not p.name.endswith(".br")])

    offline_zero_net = "NETWORKING" not in side_modules
    eng_raw = eng_br = 0
    print("\n=== UE 5.9 AAA PBR NANO-WEB — ENGINE CODE BUDGET (SUB-100 KB!) ===")
    print(f"{'Engine File':<26} {'Raw':>10} {'Brotli-11':>10}")
    print("-" * 48)
    for f in eng_files:
        r, b = f.stat().st_size, brotli_size(f)
        eng_raw += r; eng_br += b
        print(f"{f.name:<26} {r/1024:>8.2f} KB {b/1024:>8.2f} KB")
    print("-" * 48)
    net_note = "(0 B Net Stack!)" if offline_zero_net else "(Networking Enabled)"
    print(f"{'TOTAL ENGINE CODE':<26} {eng_raw/1024:>8.2f} KB {eng_br/1024:>8.2f} KB  {net_note}")

    ast_raw = ast_br = 0
    print("\n=== STREAMED REAL UE 5.9 AAA ASSETS (QUINN + MANNY + PBR MAPS + 3 MOCAP CLIPS) ===")
    for f in asset_files:
        r = f.stat().st_size
        b = brotli_size(f) if f.suffix in (".ue59mesh", ".ue59anim") else r
        ast_raw += r; ast_br += b
        print(f"  {f.name:<24} {r/1024:>8.1f} KB raw  / {b/1024:>8.1f} KB wire")
    print("-" * 48)
    print(f"{'TOTAL REAL UE 5.9 ASSETS':<26} {ast_raw/1024:>8.1f} KB raw  / {ast_br/1024:>8.1f} KB wire")

    manifest = {
        "title": "UE 5.9 Nano-Web AAA PBR Showcase",
        "engineRaw": eng_raw, "engineBr": eng_br,
        "assetsRaw": ast_raw, "assetsWire": ast_br,
        "coreDefines": core_defines,
        "sideModules": side_modules,
        "offlineZeroNet": offline_zero_net,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
