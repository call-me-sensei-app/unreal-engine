# UE 5.9 Autonomous Cloud Optimization Report — `v1.8.0` Closeout & `v1.9` (Tier C + Tier A1)

> **All measurements marked `[M]` below were captured directly from real `Engine/Source/` UE 5.9 builds, cooks, and live Chromium 159 WebGPU/WebGL2 runs on `cms-ue-gpu1` (NVIDIA L4 24 GiB VRAM).**
>
> **Toolchains verified (`UE_REQUIRE_COMPILER_TOOLCHAIN=1`):**
> - **Host Linux:** Angelo Clang 24 + LLD 24 (`~/.compiler-toolchain/llvm`, `Compiler Toolchain 2026.12.1`, `89c46987a458`, `libAngeloSpirvOpt.so` active)
> - **Android ARM64:** Angelo Clang 24 NDK overlay (`~/android-ndk-angelo/27.2.12479018`)
> - **Wasm:** Emscripten 6.0.10 (`~/UE/emsdk-6.0.10`)

---

## 1. Step 0A — `v1.8.0` Final Sign-Off & Staging Push

- **Staging Branch:** `origin/feat/v1.8.0-staging`
- **Commit Hash:** `13b0341446707234e1898c0d1d6e526ca4682391` (90 clean Phase 1 + Phase 2 files; zero untracked `Auto*.json` or temporary artifacts)
- **Audit Verdict:** Astra 6.3 XHigh v33 — **`PASS WITH NOTES`** (`0 P0`, `0 P1`; all C# parser scopes, generic comma handling, expression-bodied lambdas, AutoTrim freshness across host Python + bundled UE Python 3.13, and `test_v25_audit.py` verified)
- **Exact Commands for User to Fast-Forward `main` and Tag `5.9.0-opt-v1.8.0` After Local Review:**
  ```bash
  git fetch origin && git checkout main && git merge --ff-only origin/feat/v1.8.0-staging && git push origin main
  git tag -a 5.9.0-opt-v1.8.0 -m "UE 5.9 Opt v1.8.0 (Phase 1 + Phase 2 AutoTrim & Opt-In Renderer)" && git push origin 5.9.0-opt-v1.8.0
  ```

---

## 2. Milestone 1 (Tier C) — Deeper SM5 Software Lumen GI Shader Pruning & Live Web RAM/VRAM Tuning

### Architectural Summary (`feat/v1.9-tier-c-a1`)
- **Public Header Extension ([ShaderFeatureMask.h](Engine/Source/Runtime/RenderCore/Public/ShaderFeatureMask.h)):** Extended `UE::ShaderFeatureMask` with bits 9–22 (`AllSupportedExtended`, `0x7FFFFF`) without modifying `RenderUtils.h` (preserving `SharedPCH.UnrealEd` caches). Default `r.Shaders.DisabledFeatureMask` remains `0` with **zero DDC key mutation** when `0`.
  - Bit 9 `InlineLocalShadows`, Bit 10 `LumenReflections`, Bit 11 `LumenShortRangeAO`, Bit 12 `LumenLeanPermutations`, Bit 13 `GpuAnimSequenceProvider`, Bit 14 `DebugVisualize`, Bit 15 `DistanceFieldShadows`, Bit 16 `FFTBloom`, Bit 17 `HeterogeneousVolumes`, Bit 18 `SingleLayerWater`, Bit 19 `TranslucencyVolume`, Bit 20 `DeferredLightLeanPermutations`, Bit 21 `TSR`, Bit 22 `DesktopMiscExtras`.
- **100% Compile/Runtime Guard Parity:**
  - Global-shader-only pruning in `Shader.cpp` (`161/161` registered global shader types matched; zero material shader or `MaterialAffectingMask`/DDC mutation).
  - Preserved shared Distance Field culling shaders (`FCullObjectsForShadowCS`, `FShadowObjectCullVS/PS`) required by Software Lumen, and kept `FRefPoseTransformProviderCS` ref-pose fallback when `GpuAnimSequenceProvider` (bit 13) is disabled.
  - Added cross-platform `UE::ShaderFeatureMask::GetTargetDistanceFieldOffsetDataStructure(Platform)` using `FTargetPlatformCachedIniValue` + `GScopedShaderTargetIniPlatformName` for cook parity and `FindConsoleVariable()->GetInt()` for packaged runtimes, while keeping all legal offset permutations in interactive Editor previews.
  - Added `EShaderPlatform` overloads across Lumen gather/tracing/ShortRangeAO/IrradianceField helpers for mixed host/preview Editor safety.
- **WebGPU SM5 Preset (`LowSpecBench/Config/Wasm/WasmEngine.ini`):**
  - `r.Shaders.DisabledFeatureMask=8386559` (`0x7FF7FF` — bits 0–10 & 12–22 enabled, preserving bit 11 `LumenShortRangeAO` for Software Lumen GI quality).
  - Lean `[WebGPU.SM5]` GPU VRAM budgets (`RadianceCache.ProbeAtlasResolutionInProbes=32`, `BrickAtlasSizeXYInBricks=32`, `SurfaceCache.AtlasSize=512`, `SurfaceCache.InitialAtlasSize=512`, `GlobalSDF.Resolution=128`, `RenderTargetPoolMin=32`, `RenderTargetPool.MaxUnusedFrames=6`).

### `[M]` Cooked Wasm Shader & Package Sizes (`LowSpecBench`, `WebLumenOptInUltimate`)

| Artifact | v1.8.0 Baseline `[M]` | Milestone 1 (Tier C) `[M]` | Delta |
|---|---:|---:|---:|
| `ShaderArchive-Global-SF_WEBGPU_SM5-SP_WEBGPU_SM5.ushaderbytecode` (raw) | `93.46 MiB` (`98,003,576 B`) | **`12.59 MiB`** (`13,203,891 B`, `1,858` shaders / `298` maps) | **`-86.5%`** (vs `102.95 MiB` stock: `-87.8%`) |
| `ShaderArchive-Global-SF_WEBGPU_SM5-SP_WEBGPU_SM5.ushaderbytecode` (Br-11) | `~7.7 MiB` (stock `8.50 MiB`) | **`1.12 MiB`** (`1,171,915 B`) | **`-85.5%`** (target was `3.5–5.0 MiB`) |
| `GlobalShaderCache-SP_WEBGPU_SM5.bin` (raw / Br-11) | `1.94 MiB` (`2,036,573 B`) / `0.23 MiB` (`240,857 B`) | **`0.85 MiB`** (`893,981 B`) / **`0.12 MiB`** (`121,687 B`) | **`-56.1%`** raw / **`-49.5%`** Br-11 |
| `ShaderArchive-LowSpecBench-SF_WEBGPU_SM5` (raw / Br-11) | `3.55 MiB` / `0.23 MiB` | **`3.19 MiB`** (`3,344,364 B`, `340` shaders) / **`0.21 MiB`** (`216,620 B`) | Material shaders intact |
| `ShaderArchive-Global-SF_WEBGL2-SP_WEBGL2` (raw / Br-11) | — | `1.78 MiB` (`660` shaders) / `0.13 MiB` (`140,275 B`) | WebGL2 intact |
| `GlobalShaderCache-SP_WEBGL2.bin` (raw / Br-11) | — | `0.40 MiB` (`420,976 B`) / `0.06 MiB` (`58,255 B`) | WebGL2 intact |
| `LowSpecBench-Wasm-Shipping.wasm` (raw / Br-11) | `25.79 MiB` (`27,045,740 B`) / `6.27 MiB` (`6,569,354 B`) | `25.81 MiB` (`27,060,257 B`) / `6.27 MiB` (`6,570,431 B`) | Unchanged (Tier A1 in M2) |
| **Total Packaged Web Site (29 Br-11 paired files across all 3 tiers)** | — | **`49.07 MiB` raw (`51.5 MB`) / `8.69 MiB` Br-11 (`9.1 MB`)** | Full 3-tier site `< 9 MiB` |

### `[M]` Live 5-Tier NVIDIA L4 Chrome 159 Verification (`cms-ue-gpu1`, `verify_v5_opt.py`)

**Result: 5/5 PASS — `0` errors, `0` GL errors, `0` rejected draws, `0` Oodle stubs, `frames_differ=true` on all 5 tiers.**

| Mode | v1.8.0 Baseline `[M]` (emmalloc / VRAM / FPS) | Milestone 1 `[M]` (emmalloc / VRAM / FPS) | Renderer PSS / GPU PSS | SM5 / WGL2 Reqs | Errors / Stubs |
|---|---|---|---|---:|---:|
| `v5_auto_webgpu` (Lumen ST) | `62.0 MB` / `628 MiB` / `17.2 FPS` | **`56.90 MiB`** / **`580 MiB`** (`-48 MiB`) / **`17.2–20.2 FPS`** | `477.9 MiB` / `364.2 MiB` | `86` / `0` | `0` / `0` |
| `v5_auto_webgpu_mt` (Lumen MT) | `92.2 MB` / `623 MiB` / `10.0 FPS` | **`88.84 MiB`** / **`578 MiB`** (`-45 MiB`) / **`18.7 FPS`** (`+87%`) | `773.3 MiB` / `354.8 MiB` | `86` / `0` | `0` / `0` |
| `v5_forward` (WebGPU ES31) | `50.8 MB` / `208 MiB` / `53.1 FPS` | **`47.83 MiB`** / **`171 MiB`** (`-37 MiB`) / **`60.0 FPS`** | `390.7 MiB` / `234.3 MiB` | `0` / `0` | `0` / `0` |
| `v5_auto_webgl2` | `54.0 MB` / `152 MiB` / `60.0 FPS` | **`44.67 MiB`** / **`128 MiB`** (`-24 MiB`) / **`60.0 FPS`** | `383.9 MiB` / `208.8 MiB` | `0` / `15` | `0` / `0` (`gl=0, rej=0`) |
| `v5_forced_webgl2` | — | **`44.68 MiB`** / **`128 MiB`** / **`60.0 FPS`** | `381.2 MiB` / `215.6 MiB` | `0` / `16` | `0` / `0` (`gl=0, rej=0`) |

### Milestone 1 Audit & Verification Summary
- **Astra 6.3 XHigh v5 Audit:** **`VERDICT — PASS WITH NOTES`** (`0 P0`, `0 P1`, `1` non-blocking P2: `UseRadianceCacheSkyVisibility()` host-platform indirect call in non-Wasm debug visualization preview).
- **Syntax & Compilation:** `LowSpecBenchEditor` (Linux Development, Angelo Clang 24 + LLD 24) built with 0 errors; `LowSpecBench` (Wasm Shipping, EMSDK 6.0.10) built, cooked, staged, and packaged with 0 errors; `git diff HEAD --check` clean; `0` disabled global shaders present across all 3 cooked shader platform CSVs.

---

## 3. Milestone 2 (Tier A1) — Module Unlinking, Native Oodle Strip & Deep `Renderer` Cleanup

*(In progress — to be populated with `[M]` cross-platform Wasm, Android arm64 Lumen & Forward, Linux x86_64, Editor parity, and live 5-tier NVIDIA L4 results upon completion.)*
