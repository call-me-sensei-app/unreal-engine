# UnrealNanoWeb — Modular `< 1 MB` Wasm32 WebGL2 Runtime & UE 5.9 Tree-Growing Compiler

`UnrealNanoWeb` is the ultra-lightweight **Tier 1 (Track B)** companion to UE 5.9's shaken full C++ Wasm runtime (**Tier 2 / Track A**, `AutoWebMinimal.json` / `WebLowSpecAndroid`).

While monolithic UE 5.9 C++ (`Core` + `CoreUObject` + `RenderCore` + `RHI` + `WebGPURHI`) starts around `75.34 MiB` raw (`37.68 MiB` raw / `8.31 MiB` Br-11 after Track A shaking), **`UnrealNanoWeb`** starts from a **`~15 KB` Brotli-11** bare PBR seed and **grows only the branches your `.uproject` actually uses**, hitting the **hardware floor (`< 1 MB` uncompressed, `~15–30 KB` Brotli-11 engine code)** for mobile browsers and **in-app Android 10/11/12+ System WebViews** (Adreno 610 / Mali-G57 / Adreno 619, 2–4 GB RAM) with:

- **Zero pthreads, zero COOP/COEP, zero SharedArrayBuffer, zero WasmFS, zero Memory64**
- **WebGL2 (OpenGL ES 3.0)** — runs on 100% of Android 10/11/12+ System WebViews (including Huawei HMS WebViews without Vulkan WebGPU)
- **Strict per-game modularity (`0 B` when unused):**
  - **AAA UE 5.9 PBR Core (`Showcase/UE59StudioPBR/ue59_pbr_core.cpp` → `ue59_core.wasm`, `~36–51 KB` raw / `~15–20 KB` Br-11):** `RGBA16F` HDR (with automatic `GL_RGBA8` fallback), 5-mip GGX IBL, 16-tap Poisson PCF shadows, 96-bone GPU skinning + quaternion SLERP, wet planar reflections, Dual-Kawase Karis bloom, Hill ACES Filmic, FXAA, and `UnrealEmbed` JS↔Native bridge — each `#ifdef UE59_FEAT_*` gated!
  - **Legacy Minimal Core (`Runtime/core/nano_core.cpp` → `nano_core.wasm`, `~42 KB` raw / `~18 KB` Br):** Lightweight stylized showcase core used by `Tools/nano_compile.py`.
  - **Zero-Import `-nostdlib` Wasm32 Side-Modules (`0 B` when omitted):**
    - `nano_physics.wasm` (`~2.5 KB` raw / `~1.4 KB` Br): Chaos-Lite rigid-body integration, gravity & ground collision
    - `nano_particles.wasm` (`~2.0 KB` raw / `~1.1 KB` Br): Niagara-Lite GPU particle emitter & VFX simulation
    - `nano_net.wasm` + `nano_net_transport.js` (`~1.5 KB` raw / `~0.85 KB` Br): Bidirectional binary delta replication (`9`-byte header + `11`-byte actor records) + WebSocket transport (**`0 B` in offline builds; Android APK needs zero `INTERNET` permission!**)
    - `nano_audio.wasm` (`~0.8 KB` raw / `~0.5 KB` Br): Spatial procedural WebAudio synth (**`0 B` when host app owns audio**)
    - `nano_spring.wasm` (`~2.3 KB` raw / `~1.3 KB` Br): Secondary cloth / spring-chain motion

## Automatic Build-Time Tree-Growing & Tree-Shaking (Recommended — Zero Manual Flags)

Point [`Tools/ue59_auto_tree_shake.py`](Tools/ue59_auto_tree_shake.py) at any `.uproject` and it statically proves which core render passes and zero-import Wasm32 side-modules the game uses — classifying `TIER_1_NANO_GROWN` (`< 1 MB`) vs `TIER_2_FULL_UE_SHAKEN` (full UE C++ via `<Project>/Config/TrimProfiles/AutoWebMinimal.json`). Full developer control (`ForceInclude`, `ForceStrip`, `Mode: standalone | shared-core | off`, `StrictRuntimeChecks`) lives in `<Project>/Config/WebTreeShake.json`. See [`docs/WEB_AUTO_TREE_SHAKING.md`](../../docs/WEB_AUTO_TREE_SHAKING.md) and [`Engine/Platforms/Wasm/Skills/web-auto-tree-shake/SKILL.md`](../../Engine/Platforms/Wasm/Skills/web-auto-tree-shake/SKILL.md).

```bash
# 1. Inspect detected capabilities, provenance & Tier 1 vs Tier 2 classification (< 0.3 s):
python3 Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py LowSpecBench/LowSpecBench.uproject --analyze-only

# 2. Grow bare-minimum single-game Tier 1 bundle (grows only needed #ifdefs + side-modules + AndroidManifest):
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py LowSpecBench/LowSpecBench.uproject \
  --out LowSpecBench/Saved/NanoWeb/auto_lowspecbench

# 3. Build the AAA UE 5.9 Studio PBR Showcase (real SKM_Quinn_Simple + SKM_Manny_Simple + 1K PBR + MoCap):
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Extras/UnrealNanoWeb/Showcase/UE59StudioPBR/build_ue59_pbr.py \
  --raw-export LowSpecBench/Saved/NanoWeb/ue59_raw_export \
  --uproject LowSpecBench/LowSpecBench.uproject \
  --out LowSpecBench/Saved/NanoWeb/dist_ue59_pbr_auto

# 4. Package into a signed Android WebView APK (auto-consumes <dist>/AndroidManifest.xml — 0 permissions when offline!):
Extras/UnrealNanoWeb/Showcase/UE59StudioPBR/AndroidHost/build_apk.sh \
  LowSpecBench/Saved/NanoWeb/dist_ue59_pbr_auto \
  LowSpecBench/Saved/NanoWeb/ue59_pbr_auto.apk

# 5. Native Tier 1 builds (EXACT same C++20 engine compiled natively via Angelo Clang 24 + LLD!):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject \
  --target android --out LowSpecBench/Saved/NanoWeb/auto_android
Extras/UnrealNanoWeb/NativeHost/Android/build_native_apk.sh \
  LowSpecBench/Saved/NanoWeb/auto_android LowSpecBench/Saved/NanoWeb/UnrealNano.aar

python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject \
  --target macos --out LowSpecBench/Saved/NanoWeb/auto_macos

# 6. Multi-game super-app / CDN mode (shared cached ue59_core.wasm + per-game grown side-modules):
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject \
  --mode shared-core --out LowSpecBench/Saved/NanoWeb/auto_shared

# 7. CI 14-build combinatorial #ifdef verification (Wasm, Android ARM64, or macOS ARM64):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target android
python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target macos
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target wasm
```

## Legacy Manual Presets (`nano_core.wasm`)

```bash
# Bare-minimum offline build (core only — 0 bytes physics, particles, net, audio)
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Extras/UnrealNanoWeb/Tools/nano_compile.py \
  --preset minimal-offline \
  --out LowSpecBench/Saved/NanoWeb/dist_minimal_offline

# Offline action build (core + Chaos-Lite physics + Niagara-Lite VFX — STILL 0 bytes net!)
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Extras/UnrealNanoWeb/Tools/nano_compile.py \
  --preset action-offline \
  --out LowSpecBench/Saved/NanoWeb/dist_action_offline

# Pack legacy nano_core bundle into a signed offline Android WebView APK
Extras/UnrealNanoWeb/AndroidHost/build_apk.sh \
  LowSpecBench/Saved/NanoWeb/dist_action_offline \
  LowSpecBench/Saved/NanoWeb/unreal_nanoweb_action_offline.apk
```
