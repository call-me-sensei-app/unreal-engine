# Unreal Engine 5.9 — High-Performance, Low-Spec-Ready & Modular Fork (`call-me-sensei-app/unreal-engine`)

> [!IMPORTANT]
> **Independently Maintained Fork Notice (UE EULA Section 7 & Section 3):**
> This repository is an **independently maintained fork of Unreal&reg; Engine 5.9** maintained by `call-me-sensei-app`, and is **not** affiliated with, endorsed by, or maintained by Epic Games, Inc.
>
> All Unreal Engine source code and Modified Code in this repository is governed exclusively by the **Unreal Engine End User License Agreement (EULA)** in [LICENSE.txt](LICENSE.txt) (also at https://www.unrealengine.com/eula). Recipients are licensed to use this source code **only as Licensed Technology under the terms of that EULA** (including applicable royalty and seat obligations). Third-party software notices and licenses remain in `/Engine/Source/ThirdParty/Licenses` and `/Engine/Extras/ThirdPartyNotUE`.

---

## Mission

Make Unreal Engine 5.9 **the highest-performance UE 5.9 runtime, renderer, and toolchain across desktop, web, mobile, and XR**—while enabling seamless deployment down to **any low-spec device** (8–16 GB laptops with integrated GPUs, entry-level Android phones, mobile web browsers, standalone XR) **without losing 100% visual parity**.

---

## Platform & Capability Matrix

| Target / Workflow | What This Fork Delivers | Deep-Dive Guide |
| --- | --- | --- |
| **Desktop Rendering & RHI** (`macOS`, `Linux`, `Win64`) | **5.5×** macOS FPS (`11.3 → 61.8 FPS` sustained, `134 FPS` peak) on full Lumen GI + Reflections + Shadows with **100% visual & motion parity**; MetalRHI/VulkanRHI fixes & Wave M1 memory reductions | Commit [`29dfcb198`](../../commit/29dfcb198) · [`5.9.0-opt-v1`](../../releases/tag/5.9.0-opt-v1) |
| **Modular Engine & Build-Time Auto-Trim** (`Web`, `Android`, `iOS`, `macOS`, `Win64`, `Linux`, `Quest 3`) | 100% real `Engine/Source/` opt-in Engine/Renderer switches, 23-bit SM5 shader pruning (`-87.8%` raw / `1.12 MiB` Br-11 Lumen shaders), cross-platform Oodle/Chaos/UHT pruning, Auto WebGPU → WebGL2 fallback, and `< 0.3s` static analyzer (`ApplyAutoTrimProfile()` + `--verify-cooked` / `--verify-staged`) | [docs/WEB_AUTO_TREE_SHAKING.md](docs/WEB_AUTO_TREE_SHAKING.md) · [docs/CLOUD_V1_9_REPORT.md](docs/CLOUD_V1_9_REPORT.md) |
| **Compiler & Shader Toolchain** (`macOS`, `Linux`, `Android`, `iOS`) | Auto-detected Angelo **LLVM/Clang 24 + `ld64.lld`/`ld.lld`** + **`libAngeloSpirvOpt`** mobile SPIR-V optimizer (strict IEEE-754, 100% parity): `1.42×` faster compiles, `1.5–5.8×` faster links, `-22.5%` mobile GPU register pressure, `9.16×` faster Metal cooks | [docs/COMPILER_TOOLCHAIN.md](docs/COMPILER_TOOLCHAIN.md) |
| **Low-Spec PC & Full-UI Editor** (`8–16 GB` laptops, iGPUs, `≤ 6 GB` VRAM) | Automatic 100%-visual-parity full-UI Unreal Editor adaptation (`LowSpecEditor`) plus ~94–98 plugin `-LiteEditor` diet (D3D12 UMA cap, dynamic VSM/Lumen/Nanite/VT pools, lazy CEF3, High-DPI guardrail, true Slate sleep) | [docs/LOW_SPEC_EDITOR.md](docs/LOW_SPEC_EDITOR.md) |
| **Multi-Agent Editor & Parallel Linux Builds** (`-AgentEditor`, CI/GPU fleets) | Single-viewport `-AgentEditor` + GPU slot sharing (10 concurrent editors in `≤ 5.9 GB` VRAM), concurrent-save protection (`AgentEditorSaveGuard`), fair-share shader workers, parallel multi-project Linux UBT/UAT builds, and Linux Vulkan/startup stability fixes | [Engine/Extras/AgentTools/Skills/unreal-agent-editor/SKILL.md](Engine/Extras/AgentTools/Skills/unreal-agent-editor/SKILL.md) |
| **Mobile High-End & Low-Spec** (`Android`, `iOS`) | 18-phone verified Nanite + Real-Time Lumen + HW-RT MegaLights (`VULKAN_SM5_ANDROID` / `METAL_SM6_IOS`) down to 4 GB iPhone 12 / Galaxy S21 (`30 FPS`), plus 53–60 FPS `AndroidLowSpec2021` GLES 3.2 auto-fallback | [docs/MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md](docs/MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md) · [docs/LOW_SPEC_ANDROID_BENCHMARKS.md](docs/LOW_SPEC_ANDROID_BENCHMARKS.md) |
| **Unreal-as-a-Library (UEAL)** (`Android .aar`, `iOS .xcframework`, React Native / Expo) | Opt-in `-BuildAsLibrary` packaging embedding live 3D UE 5.9 scenes natively behind 2D mobile app UI with drop-in `expo-unreal-embed` | [docs/UNREAL_AS_A_LIBRARY.md](docs/UNREAL_AS_A_LIBRARY.md) |
| **Open-World Stylized Scaling & UE6 Backports** (`Mobile`, `Web`, `PC`) | Reusable `OpenWorldStylizedMobile` TrimProfile, 3-tier stylized quality + thermal/Jetsam presets (Tier 0 GLES/WebGL2 → Tier 1 Mobile Lumen GI → Tier 2 MegaLights/Substrate), first-class AutoTrim open-world capabilities (`FastGeoStreaming`, `GaussianSplat`, `Mass`, `Mover`, `DaySequence`, `DynamicWind`), and public studio roadmap | [docs/OPEN_WORLD_SCALABILITY.md](docs/OPEN_WORLD_SCALABILITY.md) · [docs/ROADMAP.md](docs/ROADMAP.md) |
| **Standalone XR** (`Meta Quest 3` / `Quest 3S`) | Native `OpenXRMetaQuest` plugin (Passthrough, Environment Depth, Application SpaceWarp), `MetaQuest3` `Armv9A` TrimProfile, and isolated Horizon OS packaging | [docs/META_QUEST_3.md](docs/META_QUEST_3.md) |

---

## 1. Core Engine, Renderer & RHI Performance (100% Visual Parity)

Pure engine-only CPU, GPU, Renderer, MetalRHI, VulkanRHI, and memory optimizations verified with zero visual or motion compromises:

- **Desktop / macOS Renderer & CPU Throughput (Waves C1–C29):** Verified on *Shiomichi / Aokaze* (`1920×1080`, `ScreenPercentage=100`, software Lumen GI + Reflections, TAA, conventional shadows, 5,305 scene inputs SHA-256 verified untouched):
  - **Stock UE 5.9:** `11.3 FPS` (`79.25 ms` median; GT `25.21` / RT `67.35` / GPU `33.21 ms`)
  - **This Fork:** **`61.8 FPS` sustained** (**`5.5×`**, `15.80 ms` median, **`134 FPS` peak**; GT `4.70` / RT `14.48` / RHI `4.31` / GPU `15.94 ms`; `13.44 ms` Metal GPU wall span = `74.4 FPS` in profile mode)
  - Driven by triangle-conservative Depth-5 skeletal shadow sub-bounds culling (`12.42M → 5.01M` shadow tris), FFD 4K local shadow atlas packing (`14 → 2` atlases) with 32-shadow merged Metal encoders, batched `ClusteredDeferredShading` with inline classic local shadows, staged Lumen GBuffer reads, and zero-bubble Raster + AsyncCompute overlap.
- **Cross-Platform Runtime & Memory Discipline (Wave M1 + `5.9.0-opt-v1` / `v1.1`):** 4 MiB aligned transient allocator growth (no power-of-two doubling), 12-frame RT pool eviction, bounded IoStore in-flight I/O, TBDR fused `GBufferClear` into BasePass, direct additive Lumen diffuse indirect, immediate `VkShaderModule` purge after PSO creation, editor-only `UInterchange*UserData` cook stripping, and upstream MetalRHI / VulkanRHI / iOS crash fixes.
- **High-End Mobile Nanite + Real-Time Lumen + HW-RT MegaLights (18 Real Phones):** Full `VULKAN_SM5_ANDROID` (`VK_KHR_ray_query` inline RT, Wave64 fix, write-only additive composite, `fp16` spatial denoising) and `METAL_SM6_IOS` / `METAL_SM5_IOS` optimizations bringing Nanite + Lumen + 28-light MegaLights to **iPhone 17 Pro (`46.3 FPS`)** & **Galaxy S25 (`21.4 ms` GPU, `1.22 GB`)**, Lumen + MegaLights to **Galaxy S23/S24 & iPhone 16 (`30–60 FPS`)**, and Real-Time Lumen GI down to 2020 4 GB **iPhone 12 (`30.2 FPS`)** & 2021 **Galaxy S21 (`30.5 FPS`)**, with automatic 53–60 FPS GLES 3.2 fallback on entry-level Android GPUs. See [docs/MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md](docs/MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md).

---

## 2. Modular Opt-In Engine & Cross-Platform Auto-Trim (100% Real `Engine/Source/` UE 5.9)

Every build is **100% real `Engine/Source/` Unreal Engine 5.9 C++** — no standalone or synthetic renderers. One `< 0.3s` static analyzer ([`Engine/Extras/AgentTools/ue59_auto_trim.py`](Engine/Extras/AgentTools/ue59_auto_trim.py), scanning `.uproject`, `*.Build.cs`, `Config/**/*.ini`, `Source/`, `Plugins/`, and cooked assets) combines with **opt-in Engine, Renderer, Shader, Oodle, Chaos, and UHT switches** across **Web (Wasm64→32)**, **Android ARM64**, **iOS ARM64**, **macOS**, **Windows**, **Linux**, and **Meta Quest 3**:

- **Modular Opt-In Engine & Renderer Switches (`v1.7.0 → v1.9.0`, all default `true` — zero stock/Editor cache invalidation):** Compile out unused heavy subsystems cleanly per project: `bCompileNanite`, `bCompileVirtualShadowMaps`, `bCompileVirtualTexturing`, `bCompileHairStrands`, `bCompileMegaLights`, `bCompileSubstrate`, `bCompileHeterogeneousVolumes`, `bCompileMobileRenderer`, `bCompileLensFlare`, `bCompileMotionBlur`, `bCompileDepthOfField`, `bCompileVolumetricClouds`, `bCompileVolumetricFog`, `bCompileSkyAtmosphere`, `bCompilePlanarReflections`, `bCompileSSR`, `bCompileAnimGraphRuntime`, `bCompilePNG`, `bCompileIris`, `bCompileAudioMixer`, `bCompileLandscape`, `bCompileTypedElements`, `bCompilePhysicsSimulation`, `bCompileChaosCollision`, `bStripOodleData` (fail-closed Zlib), plus automated cooked-asset `UHTTypeDenyList` pruning (`--generate-uht-denylist`) and `ChaosVDRuntime` reflection stripping (`92.5 → 0.1 KiB`).
- **23-Bit SM5 Global Shader Feature Mask (`r.Shaders.DisabledFeatureMask`, zero DDC change at `0`):** Run real **Software Lumen GI without Nanite, VSM, VT, Hair, MegaLights, or Substrate** — collapsing cooked WebGPU SM5 global shaders from **`102.95 MiB` raw / `23.45 MiB` Br-11 tier → `12.59 MiB` raw / `1.12 MiB` Br-11 (`-87.8%` raw, `4,814 → 1,858` shaders)**.
- **Single Dual-RHI Web Binary (Auto WebGPU Lumen / Forward → WebGL2 Fallback):** One **`5.78 MiB` Br-11** (`23.35 MiB` raw) `.wasm` ships both real `WebGPURHI` and real `WebGL2RHI` (`+16.1 KiB` Br-11), automatically selecting WebGPU SM5 Software Lumen GI, WebGPU ES3.1 Forward, or `#version 300 es` WebGL2 (`0.30 MiB` GLSL shaders, `0 B` cross-tier download) with lazy positional shader reads (`-130 MiB` heap) and single-threaded desktop default (`40 → 3` workers).
- **Automated UBT/UAT Soundness & Developer Control:** `TargetRules.ApplyAutoTrimProfile()` auto-maintains `Auto<Platform>Minimal.json`, `BuildCookRun` enforces `--verify-cooked` and `--verify-staged` before packaging, and `Config/AutoTrim.json` (`--pin`, `--unpin`, `--doctor`, `--status`, `--dry-run`, `--json`) plus `-NoAutoTrim` / `UE_DISABLE_AUTO_TRIM=1` provide full control.

### Verified Modular UE 5.9 Benchmarks (`LowSpecBench` Shipping — 100% Real `Engine/Source/`)

| Platform & Configuration | Engine Binary Size (Raw / Br-11) | Live C++ RAM / Process RAM | GPU VRAM / Shaders | Steady FPS |
| --- | --- | --- | --- | --- |
| **Web — Full 90-Plugin Stock Shipping (Lumen)** | `139.25 MiB` raw / `25.67 MiB` Br-11 `.wasm` | `170.3+ MB` *(pre-F1)* | `23.45 MiB` Br-11 SM5 tier | — |
| **Web — Untrimmed Engine Stock (Lumen MT)** | `71.52 MiB` raw / `13.98 MiB` Br-11 `.wasm` | `181.5 MiB` `emmalloc` (`16,298` UObjects) | `825 MiB` VRAM · `102.95 MiB` raw SM5 | `8.7 FPS` |
| **Web — `v1.9` Modular Auto WebGPU Lumen (ST)** | **`23.35 MiB` raw / `5.78 MiB` Br-11 `.wasm`** (**`4.45×` smaller**) | **`56.29 MiB` `emmalloc`** (**`3.22×` less**, `5,532` UObjects) | **`580 MiB` VRAM** · **`1.12 MiB` Br-11** (`12.59 MiB` raw SM5) | **`18.4–19.6 FPS`** (`2.25×`) |
| **Web — `v1.9` Modular WebGPU Forward / Auto WebGL2** | **`23.35 MiB` raw / `5.78 MiB` Br-11** *(same `.wasm`)* | **`47.17 MiB` (Fwd) / `44.05 MiB` (WGL2)** (**`3.85–4.12×` less**) | **`171 MiB` (Fwd) / `128 MiB` (WGL2, `6.45×` less)** | **`60.0 FPS` locked** (`0` GL err) |
| **Android arm64 — `v1.9` Modular Forward / Lumen** | **`22.20 MiB` / `7.11 MiB` Br-11** (Fwd) · **`23.17 MiB` / `7.52 MiB` Br-11** (Lumen) | `285.9 MB` PSS *(AutoTrim Huawei Nova 11 SE)* | Software Lumen delta: **`+0.98 MiB` raw / `+0.41 MiB` Br-11** | **`58.9–59.9 FPS`** *(GLES 3.2)* |
| **iOS arm64 / macOS arm64 — `v1.9` Modular** | **iOS Fwd:** **`23.05 MiB` / `7.56 MiB` Br-11** · **Mac Lumen:** **`30.52 MiB` / `10.34 MiB` Br-11** | `OodleLZ_=0`, `GJK=0`, `ChaosVD=0` | `FDeferred=0` (iOS Fwd) / `FMobile=0` (Mac Lumen) | Verified local Apple builds |

*(Additional `AndroidLowSpec2021` hardware baselines: **Huawei Nova 11 SE / Adreno 610** `58.9 FPS` / `285.9 MB` PSS vs `53.1 FPS` / `316.2 MB` stock; **Samsung Galaxy M32 / Mali-G57 MC3** `59.6 FPS` / `16.80 ms`; **Motorola Moto G71 5G / Adreno 619** `59.9 FPS` / `16.69 ms`. See [docs/CLOUD_V1_9_REPORT.md](docs/CLOUD_V1_9_REPORT.md), [docs/WEB_AUTO_TREE_SHAKING.md](docs/WEB_AUTO_TREE_SHAKING.md), and [docs/LOW_SPEC_ANDROID_BENCHMARKS.md](docs/LOW_SPEC_ANDROID_BENCHMARKS.md).)*

---

## 3. Required Build Toolchain (`call-me-sensei-app/compiler-toolchain`)

> [!IMPORTANT]
> **Use [`call-me-sensei-app/compiler-toolchain`](https://github.com/call-me-sensei-app/compiler-toolchain) for all C++ builds (macOS, Linux, Android) and mobile shader cooks in this fork.** Every optimization preserves strict IEEE-754 semantics (`100%` numerical & visual parity).

```bash
# Install pinned Angelo LLVM/Clang 24 + LLD + SPIRV-Tools/SPIRV-Cross into ~/.compiler-toolchain
curl -fsSL https://raw.githubusercontent.com/call-me-sensei-app/compiler-toolchain/main/scripts/install.sh \
  | bash -s -- --version latest --components llvm,shaders --prefix "$HOME/.compiler-toolchain"
source "$HOME/.compiler-toolchain/env.sh"
```

- **macOS, Linux & Android:** UBT auto-detects `~/.compiler-toolchain/llvm` (and `~/android-ndk-angelo/<ver>` created via `scripts/overlay-android-ndk.sh`) — delivering **`1.42×`** faster C++20 compiles, **`1.50–2.43×`** faster linking (**`5.81×`** warm ThinLTO), **`-83.1%`** Shipping DWARF (`-gz=zstd` + debug tiering), **`-56.9%`** cold `.text` (`MobileColdFiles.txt` `-Oz` unity buckets), **`-32–34%`** UHT reflection code (`UE_MINSIZE`/`UE_COLD_NOINLINE`), `ClangTrimPaths` deterministic path sanitization, Selective ThinLTO (`-SelectiveThinLTO`), and IRPGO Machine Function Splitting + LLD balanced partitioning. Set `UE_REQUIRE_COMPILER_TOOLCHAIN=1` in CI to fail fast if missing (or `UE_DISABLE_COMPILER_TOOLCHAIN=1` for stock baselines).
- **Mobile Shaders & Metal Cook:** `libAngeloSpirvOpt` runs automatically on Android Vulkan/GLES and iOS Metal shader cooks (`-10.58%` Android SPIR-V words, **`-22.5%` mobile GPU register pressure**, `-9.7%` iOS `.air`, **`9.16×`** faster Metal shader compilation, **`15.00×`** faster bindless `metal-pack`).

See **[docs/COMPILER_TOOLCHAIN.md](docs/COMPILER_TOOLCHAIN.md)** for full setup, Android NDK overlay commands, and UBT codegen/LTO flags.

---

## 4. Low-Spec PC & Full-UI Lite Editor (`LowSpecEditor` / `-LiteEditor`)

Run the **full Unreal Editor UI** smoothly on **8–16 GB unified-memory laptops** (Intel Core Ultra / Arc / Iris Xe, AMD Radeon 780M/680M/Vega, 8–16 GB Apple Silicon) and **4–6 GB discrete GPUs** without downgrading to DX11 or sacrificing visual parity:

- **Automatic Adaptation (`≤ 16 GB` RAM or UMA / `≤ 6 GB` VRAM; 100% visual parity):** Caps D3D12 WDDM UMA reservation + background eviction, detects Linux Vulkan dedicated VRAM, sizes VSM/Lumen/Nanite/VT pools dynamically on demand, enforces a non-destructive High-DPI 2.8K/4K viewport guardrail (crisp native Slate UI, `≤ 1080p` 3D viewport), lazy-loads CEF3 `WebBrowser`, bounds `ShaderCompileWorker` RAM (`MEMORY_PRIORITY_LOW` + selective EcoQoS) & UBT parallel actions, caps thumbnail/Undo/DDC pools, debounces Material Editor live previews, and enables true Slate sleep + idle viewport throttling.
- **Explicit `-LiteEditor`:** Trims Engine plugins from ~302–318 down to **~94–98 mounted plugins** while preserving 100% of `.uproject` plugins and core authoring tools, with composable `-LiteEditorPreset=<csv>` groups (`mobile`, `pcg`, `chaos`, `fab`, `metahuman`, etc.).

See **[docs/LOW_SPEC_EDITOR.md](docs/LOW_SPEC_EDITOR.md)** for all CLI flags, presets, and `DefaultEngine.ini` configuration.

---

## 5. Multi-Agent Editor, Parallel Linux Builds & Stability (`-AgentEditor` + Linux Concurrency)

Built for **AI coding agents, automated verification, and multi-session cloud GPU servers**:

- **Lightweight `-AgentEditor` & Standalone `AgentEditor`:** Single-viewport, UI-chrome-free Unreal Editor mode (~300 unused plugins culled) with full GPU rendering, PIE/SIE, CLI/JSON-RPC control, and a WebRTC/HTTP thin-client gateway ([`unreal-agent-editor` Skill](Engine/Extras/AgentTools/Skills/unreal-agent-editor/SKILL.md)).
- **Multi-Session GPU Sharing & Safe Concurrent Saves:** Linux GPU rendering slot scheduler with 5 s idle scene eviction, `nvidia-smi` free-VRAM budgets, and `deadline_unix` cancellation (`-32022`) — verified running **10 concurrent `-AgentEditor` sessions across 6 games in `≤ 5.9 GB` VRAM**; fair-share Linux `ShaderCompileWorker` division (`r.ShaderCompiler.ShareWorkers`); Vulkan host-memory fallback & 2 s free-block trim; cross-platform **`AgentEditorSaveGuard`** preventing concurrent map/external-actor clobbering (`-32010`); and shader-ready `capture`/`start_pie` snapshots.
- **Parallel Multi-Project Linux Builds & Cooks:** Reader/writer `EngineBuildLock` lets different projects build concurrently against a single shared engine (reusing shared engine `.o` objects via `UniqueIfNeeded` unless a target customizes engine flags like Auto-Trim), alongside concurrent `RunUAT.sh` cooks/packages with isolated `Log`/`Saved` folders, atomic cache/rules writes, and `MemAvailable`-based Linux compile parallelism.
- **Linux & Cross-Platform Reliability Fixes:** PThread TLS/`dlopen` startup deadlock fix, LLM trace-thread startup crash fix, SkyAtmosphere/ShadowFiltering first-frame hang fix, immediate compute PSO abort on exit (`8.8 s → 0.5 s`), `TraceServer` inherited-pipe leak fix (`4.9 s → 0 s` post-cook hang), orphan Linux `ShaderCompileWorker` exit-with-parent, locale-invariant `DotnetDepends.sh` (`LC_ALL=C sort`), and `ConsoleVariableOptional` Cascade CVar cook fix for `DisableEnginePluginsByDefault` projects.

---

## 6. Unreal-as-a-Library (UEAL) & Meta Quest 3 / Horizon OS

- **Unreal-as-a-Library (`-BuildAsLibrary` / `bBuildAsLibrary=True`):** Package any UE 5.9 project into a self-contained **Android `.aar`** or **iOS `.xcframework` + `.podspec`** with a thread-safe bidirectional C++/Blueprint bridge (`UnrealEmbed`) and drop-in **React Native / Expo module** ([`Extras/UnrealEmbed/expo-unreal-embed/`](Extras/UnrealEmbed/expo-unreal-embed/), [`Samples/UnrealEmbedExpo/`](Samples/UnrealEmbedExpo/)):
  - **Android `.aar` (Moto G71 5G, Adreno 619, Expo SDK 52):** `46.92 MiB` `.aar` (`96.28 MiB` Expo APK), **`59.2–60.6 FPS`**, `11–39 ms` JS↔UE RTT, verified Pause→Unmount→Mount→Resume with warm-remount memory trim.
  - **iOS `.xcframework` (iPhone 15, Apple A16, Expo SDK 52):** `122.26 MiB` uncompressed `.xcframework` (`61.85 MiB` Expo IPA), **`29.9–30.2 FPS`** (30 fps cap), `-26 MB` auto-trim on detach, zero `AppDelegate` subclassing.
  - Full guide: **[docs/UNREAL_AS_A_LIBRARY.md](docs/UNREAL_AS_A_LIBRARY.md)**.
- **Meta Quest 3 / Quest 3S (Horizon OS):** Native `OpenXRMetaQuest` plugin (`XR_FB_passthrough`, `XR_META_environment_depth`, `XR_FB_space_warp`), opt-in `MetaQuest3` TrimProfile (`Armv9A` without SVE/SVE2 for Snapdragon XR2 Gen 2), and Quest-isolated DeviceProfiles & Horizon OS packaging. Full guide: **[docs/META_QUEST_3.md](docs/META_QUEST_3.md)**.

---

## Documentation & Agent Skills Index

- **Guides:** [Open Roadmap (UE 5.9 + UE6 Backports)](docs/ROADMAP.md) · [Open-World Stylized Scaling](docs/OPEN_WORLD_SCALABILITY.md) · [Compiler Toolchain](docs/COMPILER_TOOLCHAIN.md) · [Cross-Platform Auto-Trim & Modular Engine](docs/WEB_AUTO_TREE_SHAKING.md) · [v1.9 Modular Optimization Report](docs/CLOUD_V1_9_REPORT.md) · [Low-Spec PC & Lite Editor](docs/LOW_SPEC_EDITOR.md) · [Mobile Nanite / Lumen / MegaLights (18 Phones)](docs/MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md) · [Low-Spec Android Benchmarks](docs/LOW_SPEC_ANDROID_BENCHMARKS.md) · [Unreal-as-a-Library (UEAL)](docs/UNREAL_AS_A_LIBRARY.md) · [Meta Quest 3 / Horizon OS](docs/META_QUEST_3.md)
- **Built-In Agent Skills:** [`ue59-auto-trim`](Engine/Extras/AgentTools/Skills/ue59-auto-trim/SKILL.md) · [`web-auto-tree-shake`](Engine/Platforms/Wasm/Skills/web-auto-tree-shake/SKILL.md) · [`unreal-agent-editor`](Engine/Extras/AgentTools/Skills/unreal-agent-editor/SKILL.md) · [`unreal-build-diagnosis`](Engine/Extras/AgentTools/Skills/unreal-build-diagnosis/SKILL.md) · [`unreal-headless-run`](Engine/Extras/AgentTools/Skills/unreal-headless-run/SKILL.md) · [`unreal-log-triage`](Engine/Extras/AgentTools/Skills/unreal-log-triage/SKILL.md) · [`unreal-trim`](Engine/Extras/AgentTools/Skills/unreal-trim/SKILL.md) · [`web-deploy`](Engine/Platforms/Wasm/Skills/web-deploy/SKILL.md) · [`web-perf-hillclimb`](Engine/Platforms/Wasm/Skills/web-perf-hillclimb/SKILL.md) · [`web-texture-sets`](Engine/Platforms/Wasm/Skills/web-texture-sets/SKILL.md)

---

Unreal Engine
=============

Unreal&reg; Engine, Copyright 1998 - 2026, Epic Games, Inc. All rights reserved.

Welcome to the Unreal Engine source code!

> [!IMPORTANT]
> UE 5.9 introduced a new EULA that will govern this and subsequent releases. Depending on how you use Unreal Engine, you may be obligated to pay Epic either royalty payments, or seat subscription fees, or a combination. Please review the [EULA here](https://www.unrealengine.com/eula), or in [LICENSE.txt](LICENSE.txt) in the root of this repository, and make sure you understand how it applies to you. By downloading or using UE 5.9 or later, or by otherwise indicating your acceptance of the EULA, you are agreeing to be bound by its terms. If you do not or cannot agree to the terms of the EULA, please do not download or use Unreal Engine 5.9 or later. 

With the code in this repository, you can build the Unreal Editor for Windows, Mac, and Linux; compile Unreal Engine games for a variety of target platforms, including desktop, consoles, mobile, and embedded devices; and build tools like Unreal Lightmass and Unreal Frontend. Modify the code in any way you can imagine, and share your changes with others as the EULA allows!

We have a vast amount of [official documentation](https://docs.unrealengine.com) available for the engine. If you're looking for the answer to something, you may want to start in one of these places:

*   [Programming and Scripting in Unreal Engine](https://docs.unrealengine.com/unreal-engine-programming-and-scripting)
*   [Development Setup](https://docs.unrealengine.com/setting-up-your-development-environment-for-cplusplus-in-unreal-engine/)
*   [Working with the GitHub source code distribution](https://docs.unrealengine.com/downloading-unreal-engine-source-code)
*   [Unreal Engine C++ API Reference](https://docs.unrealengine.com/API)

If you need more, just ask! Many Epic developers read the [Discussion](https://forums.unrealengine.com/latest?exclude_tag=question) and [Q&A](https://forums.unrealengine.com/tag/question) forums on the [Epic Games Dev Community](https://dev.epicgames.com/community/) site, and we're proud to be part of a well-meaning, friendly, and welcoming community of thousands.


Branches
--------

We publish source for the engine in several branches:

*   Numbered branches identify past and upcoming official releases, and the **[release](../../tree/release)** branch always reflects the current official release. These are extensively tested by our QA team, so they make a great starting point for learning Unreal Engine and for making your own games. We work hard to make releases stable and reliable, and aim to publish a new release every few months.

*   Most active development on UE5 happens in the **[ue5-main](../../tree/ue5-main)** branch. This branch reflects the cutting edge of the engine and may be buggy - it may not even compile. We make it available for battle-hardened developers eager to test new features or work in lock-step with us.

    If you choose to work in this branch, be aware that it is likely to be **ahead** of the branches for the current official release and the next upcoming release. Therefore, content and code that you create to work with the ue5-main branch may not be compatible with public releases until we create a new branch directly from ue5-main for a future official release.

*   The **[master branch](../../tree/master)** is the hub of changes to UE4 from all our engine development teams. It's not subject to as much testing as release branches, so if you're using UE4 this may not be the best choice for you.

*   Branches whose names contain `dev`, `staging`, and `test` are typically for internal Epic processes, and are rarely useful for end users.

Other short-lived branches may pop-up from time to time as we stabilize new releases or hotfixes.


Getting up and running
----------------------

The steps below take you through cloning the repository, then compiling and running the editor yourself:

### Windows

1.  Install **[GitHub Desktop for Windows](https://desktop.github.com/)** then **[clone our repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository)**. 

    Other options:

    -   To use Git from the command line, see the [Setting up Git](https://help.github.com/articles/set-up-git/) and [Cloning a repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository) articles.

    -   If you'd prefer not to use Git, you can get the source with the **Download ZIP** button on the right. Note that the zip utility built in to Windows marks the contents of .zip files downloaded from the Internet as unsafe to execute, so right-click the .zip file and select **Properties...** and **Unblock** before decompressing it.

1.  Install **Visual Studio 2022**.

    All desktop editions of Visual Studio 2022, **17.4** or later, **17.8** recommended, can build UE5, including [Visual Studio Community](https://www.visualstudio.com/products/visual-studio-community-vs), which is free for small teams and individual developers.

    To install the correct components for UE5 development, please see [Setting Up Visual Studio](https://docs.unrealengine.com/en-US/setting-up-visual-studio-development-environment-for-cplusplus-projects-in-unreal-engine/).

1.  Open your source folder in Windows Explorer and run **Setup.bat**. This will download binary content for the engine, install prerequisites, and set up Unreal file associations.

    On Windows, a warning from SmartScreen may appear. Click **More info**, then **Run anyway** to continue.

    A clean download of the engine binaries is currently 18+ GiB, which may take some time to complete. Subsequent runs will be much faster, as they only download new and updated content.

1.  Run **GenerateProjectFiles.bat** to create project files for the engine. It should take less than a minute to complete.  

1.  Load the project into Visual Studio by double-clicking the new **UE5.sln** file.

1.  Set your solution configuration to **Development Editor** and your solution platform to **Win64**, then right click the **UE5** target and select **Build**. It may take anywhere between 10 and 40 minutes to finish compiling, depending on your system specs.

1.  After compiling finishes, you can run the editor from Visual Studio by setting your startup project to **UE5** and pressing **F5** to start debugging.


### Mac

1.  Install **[GitHub Desktop for Mac](https://desktop.github.com/)** then **[clone our repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository)**. 

    Other options:

    -   To use Git from the Terminal, see the [Setting up Git](https://help.github.com/articles/set-up-git/) and [Cloning a repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository) articles.

    -   If you'd prefer not to use Git, use the **Download ZIP** button on the right to get the source directly.

1.  Install the latest version of [Xcode](https://itunes.apple.com/us/app/xcode/id497799835).

1.  Open your source folder in Finder and double-click **Setup.command** to download binary content for the engine. You can close the Terminal window afterwards.

    If you downloaded the source as a .zip file, you may see a warning about it being from an unidentified developer, because .zip files on GitHub aren't digitally signed. To work around this, right-click **Setup.command**, select **Open**, then click the **Open** button.

1.  In the same folder, double-click **GenerateProjectFiles.command**. It should take less than a minute to complete.  

1.  Load the project into Xcode by double-clicking the **UE5.xcworkspace** file. Select the **ShaderCompileWorker** for **My Mac** target in the title bar, then select the **Product > Build** menu item. When Xcode finishes building, do the same for the **UE5** for **My Mac** target. Compiling may take anywhere between 15 and 40 minutes, depending on your system specs.

1.  After compiling finishes, select the **Product > Run** menu item to load the editor.


### Linux

1.  Install a **[visual Git client](https://git-scm.com/download/gui/linux)**, then **[clone our repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository)**.

    Other options:
    
    -   To use Git from the command line instead, see the [Setting up Git](https://help.github.com/articles/set-up-git/) and [Cloning a repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository) articles.

    -   If you'd prefer not to use Git, use the **Download ZIP** button on the right to get the source as a zip file.

1.  Open your source folder and run **Setup.sh** to download binary content for the engine.

1.  Both cross-compiling and native builds are supported.

    -   **Cross-compiling** is handy for Windows developers who want to package a game for Linux with minimal hassle. It requires a cross-compiler toolchain to be installed. See the [Linux cross-compiling page in the documentation](https://docs.unrealengine.com/linux-development-requirements-for-unreal-engine/).

    -   **Native compilation** is discussed in [a separate README](Engine/Build/BatchFiles/Linux/README.md) and [community wiki page](https://unrealcommunity.wiki/building-on-linux-qr8t0si2).


### Additional target platforms

*   **Android** support will be downloaded by the setup script if you have the Android NDK installed. See the [Android Quick Start guide](https://docs.unrealengine.com/setting-up-unreal-engine-projects-for-android-development/).

*   **iOS** development requires a Mac. Instructions are in the [iOS Quick Start guide](https://docs.unrealengine.com/setting-up-an-unreal-engine-project-for-ios/).

*   Development for consoles and other platforms with restricted access, like **Sony PlayStation**, **Microsoft Xbox**, and **Nintendo Switch**, is only possible if you have a registered developer account with those third-party vendors.

    Depending on the platform, additional documentation or guidance may be available in the [Unreal Developer Network support site](https://udn.unrealengine.com/s/), or as a downloadable archive in the section of the [Unreal Engine Forums](https://forums.unrealengine.com/c/development-discussion/platforms/130) that is dedicated to your platform.

    If you don't have access to these resources, first register a developer account with the third party vendor. Then contact your Epic Games account manager if you have one, or fill out and submit the [Console Development Request form](https://forms.unrealengine.com/s/form-console-access-request) for Unreal Engine if you don't. Epic will contact you with a formal agreement to digitally sign. Once this is approved, you will receive instructions on how to access source code, binaries, and additional instructions for your platform.


Licensing
---------

Your access to and use of Unreal Engine on GitHub is governed by the Unreal Engine End User License Agreement (EULA), which is in [LICENSE.txt](LICENSE.txt) in the root of this repository. For the latest terms and conditions, see the license and FAQ on the [Unreal Engine download page](https://www.unrealengine.com/download). If you don't agree to the terms in the EULA, you are not permitted to access or use Unreal Engine.

Contributions
-------------

We welcome contributions to Unreal Engine development through [pull requests](../../pulls) on GitHub. You only need a [fork](https://help.github.com/articles/fork-a-repo/) of this repository if you want to submit a pull request.

We prefer to take pull requests in our active development branches, particularly for new features. For UE5, use the **ue5-main** branch; for UE4, use the **master** branch. Please make sure that all new code adheres to the [Epic coding standards](https://docs.unrealengine.com/epic-cplusplus-coding-standard-for-unreal-engine/).

For more information on the process and expectations, see [the documentation](https://docs.unrealengine.com/contributing-to-the-unreal-engine/).

All contributions are governed by the terms of the EULA, including Section 5. Please read [CONTRIBUTING.md](CONTRIBUTING.md) before you submit a pull request.


Additional Notes
----------------

The first time you start the editor from a fresh source build, you may experience long load times. The engine is optimizing content for your platform and storing it in the _[derived data cache](https://docs.unrealengine.com/derived-data-cache/)_. This should only happen once.
