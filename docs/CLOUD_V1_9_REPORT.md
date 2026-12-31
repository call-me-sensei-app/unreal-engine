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

### Architectural Summary (`feat/v1.9-tier-c-a1`)
- **UBT / UHT / UAT Foundations (`TargetRules.Trim.cs`, `UEBuildTarget.cs`, `TargetMakefile.cs`, `UHTTypes.cs`, `UhtCodeGenerator.cs`, `BuildCookRun.Automation.cs`):**
  - Added opt-in `bCompileMobileRenderer` (default `true`, `[RequiresUniqueBuildEnvironment]`), `bStripOodleData` (default `false`, `[RequiresUniqueBuildEnvironment]`), and `UHTTypePreserveListFile` (default `null`).
  - Shipping-only automatic UHT `DeniedModules` pruning (`Landscape`, `IrisCore`, `AudioMixer`, `TypedElementFramework`, `TypedElementRuntime` when their respective `bCompile*` flags are `false` and `!bEnableConstInitUObject && !bBuildEditor`), honoring `UHTTypePreserveListFile` overrides; bumped `TargetMakefile.CurrentVersion` (`43 → 44`).
  - Emits `AutoTrim.bCompileMobileRenderer` and `AutoTrim.bStripOodleData` build receipt properties; rejects `bCompileMobileForwardOnlyRenderer && !bCompileMobileRenderer`, rejects `bStripOodleData=true` on Editor or developer/cooker Programs (preserving standalone non-developer Programs), and suppresses `UE_COMPILE_TYPED_ELEMENTS=0` in Editor builds.
  - Added `RunAutoTrimPostStageVerify` in `BuildCookRun.Automation.cs` calling `ue59_auto_trim.py --verify-staged` after `CopyBuildToStagingDirectory`, with `-CustomConfig` and `-skipiostore` passthrough.
- **Cross-Platform Oodle Strip (`bStripOodleData=true`, default `false`):**
  - Unified `bStripOodle` gating across `OodleDataCompression.Build.cs`, `OodleDataCompression_Wasm.Build.cs`, `WebGPURHI.Build.cs`, and `UEJpegComp.Build.cs` (`WITH_UEJPEG=0` when Oodle stripped on Win64/Mac/Linux).
  - Fail-closed runtime error paths (`OodleDataCompression.cpp`, `OodleDataCompressionFormat.cpp`, `Compression.cpp`, `IPlatformFilePak.cpp`, `IoDispatcherFileBackend.cpp`, `RenderCore/ShaderResource.cpp`, `ShaderRuntimeMaterializerDXIL.cpp`) refusing `FailOnUncompressErrors=False` bypasses on stripped `NAME_Oodle` and skipping scatter `memcpy` on failed IoStore blocks.
  - Zlib fallback under `UE_STRIP_OODLE_DATA=1` in `OpenGLShaders.cpp`, `VulkanShaders.cpp`, and `RecastNavMeshGenerator.cpp`.
  - Updated `LowSpecBench/Config/DefaultGame.ini` (`PackageCompressionFormat=Zlib`, `bFilterShaderGroupCompression=True`) and `TrimProfiles/{NativeBareMinLumenOptIn,NativeBareMinOptIn,WebLumenOptInUltimate}.json` (`bStripOodleData: true`, explicitly overridden to `false` on `Win64` for DXIL canonical tables; `bCompileMobileRenderer: false` on desktop `Mac/Linux/Win64` in `NativeBareMinLumenOptIn.json`, keeping `true` on `Android/IOS` for GLES/Metal ES3.1 safety).
- **Deep `Renderer` Pruning & `bCompileMobileRenderer`:**
  - Template-gated `REGISTER_MESHPASSPROCESSOR_AND_PSOCOLLECTOR` (`MeshPassProcessor.h`) and fail-closed shading-path mismatch handling (`SceneRenderBuilder.cpp`).
  - Inline `IsEnabled()`/`IsAllocated()` `false` fast-paths (`VirtualShadowMapArray.h`) and clean `#else ... #endif` non-unity guards across `VirtualShadowMapArray.cpp`, `ShadowSceneRenderer.cpp`, `ShadowDepthRendering.cpp`, `RendererScene.cpp`, `MegaLights.cpp`, `Nanite{CullRaster,Shading,Composition,Visualize}.cpp`, `RuntimeVirtualTextureRender.cpp`, `MaterialCacheRenderer.cpp`, `VolumetricCloudRendering.cpp`, and `VolumetricCloudComponent.cpp`.
- **Static-Root Pruning (`IrisCore`, `Landscape`, `AudioMixer` + all 7 platform adapters, `SignalProcessing`, `TypedElementFramework`):**
  - Guarded static factory registrations, CVar sinks, and console commands under `UE_COMPILE_IRIS`, `UE_COMPILE_LANDSCAPE`, `UE_WITH_AUDIO` / `UE_COMPILE_AUDIO_MIXER`, and `UE_COMPILE_TYPED_ELEMENTS` (Editor-safe), plus `Launch.Build.cs`, `Launch_Wasm.Build.cs`, and `UEBuildIOS.cs` mixer module gating.

### `[M]` Cross-Platform Binary Size Comparison (`LowSpecBench` Shipping — v1.8.0 Baseline vs Milestone 2)

| Target & Profile | Metric | v1.8.0 Baseline `[M]` | Milestone 2 (Tier A1) `[M]` | Delta | Symbol Proof `[M]` |
|---|---|---:|---:|---:|---|
| **Wasm** (`WebLumenOptInUltimate`, Dual WebGPU+WebGL2 + Lumen, EMSDK 6.0.10 ThinLTO) | Raw `.wasm` | `27,045,740 B` (`25.793 MiB`) | **`25,502,610 B`** (`24.321 MiB`) | **`-1.472 MiB` (`-5.71%`)** | `verify_staged_containers`: PASS |
| **Wasm** (`WebLumenOptInUltimate`) | Br-11 `.wasm.br` | `6,569,354 B` (`6.265 MiB`) | **`6,188,520 B`** (`5.902 MiB`) | **`-371.9 KiB` (`-5.80%`)** | Full 29-file 3-tier site: `47.58 MiB` raw / **`8.32 MiB` Br-11** |
| **Android arm64 Lumen** (`NativeBareMinLumenOptIn`, safe dual GLES+Vulkan `bCompileMobileRenderer=true`, Angelo Clang 24 NDK `27.2.12479018`) | Stripped `.so` | `28,370,704 B` (`27.056 MiB`) | **`24,951,216 B`** (`23.795 MiB`) | **`-3.261 MiB` (`-12.05%`)** | `OodleLZ_=0`, `FMobileSceneRenderer=157`, `FDeferredShadingSceneRenderer=417` |
| **Android arm64 Lumen** (safe dual GLES+Vulkan) | Br-11 / ZIP-9 `.so` | `9,289,546 B` (`8.859 MiB`) Br-11 | **`8,089,498 B`** (`7.715 MiB`) Br-11 / **`10,468,514 B`** (`9.984 MiB`) ZIP-9 | **`-12.92%`** Br-11 | — |
| **Android arm64 Lumen** (opt-in Vulkan-SM5-only `bCompileMobileRenderer=false`) | Stripped / Br-11 / ZIP-9 `.so` | `28,370,704 B` / `9,289,546 B` | **`24,800,848 B`** (`23.652 MiB`) / **`8,024,017 B`** (`7.652 MiB`) Br-11 / **`10,380,718 B`** (`9.900 MiB`) ZIP-9 | **`-12.58%`** raw / **`-13.62%`** Br-11 | `OodleLZ_=0`, `FMobileSceneRenderer=0`, `FDeferredShadingSceneRenderer=417` |
| **Android arm64 Forward** (`NativeBareMinOptIn`, Angelo Clang 24 NDK `27.2.12479018`) | Stripped / Br-11 / ZIP-9 `.so` | `26,813,104 B` (`25.571 MiB`) / `8,649,045 B` (`8.248 MiB`) Br-11 | **`23,926,744 B`** (`22.818 MiB`) / **`7,657,540 B`** (`7.303 MiB`) Br-11 / **`9,910,233 B`** (`9.451 MiB`) ZIP-9 | **`-10.76%`** raw / **`-11.46%`** Br-11 | `OodleLZ_=0`, `FMobileSceneRenderer=157`, `FDeferredShadingSceneRenderer=0` |
| **Linux x86_64 Lumen** (`NativeBareMinLumenOptIn`, `bCompileMobileRenderer=false`, Angelo Clang 24 + LLD 24) | Stripped ELF / Br-11 | `55,752,168 B` (`53.169 MiB`) / `14,993,520 B` (`14.299 MiB`) Br-11 | **`52,931,904 B`** (`50.480 MiB`) / **`14,063,878 B`** (`13.412 MiB`) Br-11 | **`-2.689 MiB` (`-5.06%`)** raw / **`-6.20%`** Br-11 | `.debug`: `OodleLZ_=0`, `FMobileSceneRenderer=0`, `FDeferredShadingSceneRenderer=545` |

### `[M]` Live 5-Tier NVIDIA L4 Chrome 159 Verification (`cms-ue-gpu1`, `verify_v5_opt.py` — Milestone 2 Wasm)

**Result: 5/5 PASS — `0` errors, `0` GL errors, `0` rejected draws, `0` Oodle stubs, `frames_differ=true` on all 5 tiers.**

| Mode | Ready / First Frame | FPS `[M]` | emmalloc `used_mb` `[M]` | VRAM `[M]` | Renderer / GPU PSS | Live `UObjects` | Errors / Stubs |
|---|---:|---:|---:|---:|---:|---:|---:|
| `v5_auto_webgpu` (Lumen ST) | `6.56 s` / — | **`18.0`** | **`56.45 MiB`** | **`580 MiB`** | `466.7` / `362.6 MiB` | `5,734` | `0` / `0` |
| `v5_auto_webgpu_mt` (Lumen MT) | `6.92 s` / — | **`18.1`** | **`88.35 MiB`** | **`575 MiB`** | `751.3` / `352.3 MiB` | `5,740` | `0` / `0` |
| `v5_forward` (WebGPU ES31) | `4.94 s` / — | **`60.0`** | **`47.56 MiB`** | **`167 MiB`** | `368.8` / `232.4 MiB` | `5,732` | `0` / `0` |
| `v5_auto_webgl2` | `4.96 s` / `4.56 s` | **`60.1`** | **`44.45 MiB`** | **`128 MiB`** | `384.4` / `212.6 MiB` | `5,732` | `0` / `0` (`gl=0, rej=0`) |
| `v5_forced_webgl2` | `4.92 s` / `4.52 s` | **`60.0`** | **`44.45 MiB`** | **`132 MiB`** | `382.6` / `215.3 MiB` | `5,732` | `0` / `0` (`gl=0, rej=0`) |

### Milestone 2 Compilation, Non-Unity & Audit Summary
- **Stock / Editor Parity:** `LowSpecBenchEditor` (Linux Development, Angelo Clang 24 + LLD 24, stock defaults) compiled with **0 errors**; `BuildUBT.sh` compiled with 0 warnings / 0 errors; `RunUAT.sh -help -compile` exited `0`.
- **Non-Unity No-PCH Clang 24 `-Wunreachable-code-aggressive -Werror` Probes:** **23/23 PASS** across Shipping and Editor configurations (including `UE_COMPILE_LANDSCAPE=0` Editor `WorldPartition.cpp` & `MaterialCachedData.cpp`, `SceneRenderBuilder.cpp` both modes, `OpenGLShaders.cpp`, `VulkanShaders.cpp`, `Compression.cpp`, `IoDispatcherFileBackend.cpp`, `RecastNavMeshGenerator.cpp`, `TypedElementFrameworkModule.cpp`).
- **Astra 6.3 XHigh Audit Rounds (v1–v13) & Final Verification:**
  - All **85 C++/C#/UBT/UHT/Build.cs/TrimProfile/INI** engine & project files cleared Astra with **0 P0 / 0 P1 findings from v3 through v13**.
  - Across v4–v13, hardened the Python post-cook/post-stage Oodle-strip verifier in `Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py` and `BuildCookRun.Automation.cs` against both `libUnrealPak-Core.so` (250/250 randomized differential fuzz cases + exotic parser/escape/NUL/overflow/BOM cases) and `UnrealBuildTool.dll` (`ConfigHierarchy.cs` exact layer/command/line-splitting/XDG/`!` trimming), plus all 6 v13 fixes (`-skipiostore` + `.utoc`-required stage gate, BOM-only C++ / UTF-32 BOM UBT decoding, U+200B `.NET` key normalization, `Engine/Restricted/<group>` project paths, and `FBoolProperty` `bShareMaterialShaderCode` default/token parsing), all verified locally alongside real `Wasm_M2/Wasm` staged container verification (exit `0`).

---

## 4. Milestone 3 (Stretch) — Opt-In Chaos/Physics Pruning & Automated UHT Type Pruning

*(Pending — starting after Milestone 2 commit & push.)*

---

## 5. Mac / iOS Local Verification Commands Before Tagging `5.9.0-opt-v1.9.0`

Run these on your Mac (with Angelo LLVM/Clang 24 installed at `~/.compiler-toolchain/llvm`) after fetching `origin/feat/v1.9-tier-c-a1`:

```bash
# 1. Verify AutoTrim health & UBT/UAT compilation on macOS
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --doctor
Engine/Build/BatchFiles/Mac/Build.sh UnrealBuildTool Mac Development
Engine/Build/BatchFiles/RunUAT.sh -help -compile

# 2. Build Mac Shipping (Desktop Lumen with bStripOodleData=true, bCompileMobileRenderer=false)
UE_REQUIRE_COMPILER_TOOLCHAIN=1 UE_TRIM_PROFILE=NativeBareMinLumenOptIn \
  Engine/Build/BatchFiles/Mac/Build.sh LowSpecBench Mac Shipping \
  -Project="$PWD/LowSpecBench/LowSpecBench.uproject"

# 3. Build iOS Shipping (Mobile Forward / Lumen with bStripOodleData=true, bCompileMobileRenderer=true)
UE_REQUIRE_COMPILER_TOOLCHAIN=1 UE_TRIM_PROFILE=NativeBareMinOptIn \
  Engine/Build/BatchFiles/Mac/Build.sh LowSpecBench IOS Shipping \
  -Project="$PWD/LowSpecBench/LowSpecBench.uproject"

# 4. Stock Mac Editor parity check (all switches default true, bStripOodleData=false)
UE_REQUIRE_COMPILER_TOOLCHAIN=1 \
  Engine/Build/BatchFiles/Mac/Build.sh LowSpecBenchEditor Mac Development \
  -Project="$PWD/LowSpecBench/LowSpecBench.uproject"

# 5. Verify zero OodleLZ symbols in stripped Mac / iOS Shipping binaries
nm -gU LowSpecBench/Binaries/Mac/LowSpecBench-Mac-Shipping 2>/dev/null | grep -c OodleLZ_ || true

# 6. Only after local Mac/iOS review passes, fast-forward main & tag v1.9.0:
# git fetch origin && git checkout main && git merge --ff-only origin/feat/v1.9-tier-c-a1 && git push origin main
# git tag -a 5.9.0-opt-v1.9.0 -m "UE 5.9 Opt v1.9.0 (Tier C + Tier A1)" && git push origin 5.9.0-opt-v1.9.0
```
