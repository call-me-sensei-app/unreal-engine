# Required Build Toolchain (`call-me-sensei-app/compiler-toolchain`)

> [!IMPORTANT]
> **Independently Maintained Fork Notice (UE EULA Section 7 & Section 3):**
> This repository (`call-me-sensei-app/unreal-engine`) is an independently maintained fork of Unreal&reg; Engine 5.9 and is not affiliated with, endorsed by, or maintained by Epic Games, Inc. All Unreal Engine source code and Modified Code is governed exclusively by the Unreal Engine End User License Agreement in [LICENSE.txt](../LICENSE.txt) (https://www.unrealengine.com/eula).

**All C++ builds and mobile shader cooks in this fork should use [`call-me-sensei-app/compiler-toolchain`](https://github.com/call-me-sensei-app/compiler-toolchain)** (Angelo LLVM/Clang 24 + `ld64.lld`/`ld.lld` + `SPIRV-Tools`/`SPIRV-Cross` mobile shader optimizer).

Every optimization added by this toolchain preserves **strict IEEE-754 floating-point semantics (the toolchain never injects `-ffast-math` or relaxes existing target/shader FP modes)** and emits standard validated Mach-O / ELF / Vulkan SPIR-V / GLES / Apple Metal bytecode with 100% parity.

---

## 1. Install Once (Dev Machines & CI)

> [!NOTE]
> **Release Sync Policy:** Install commands track `--version latest` (resolved via GitHub Releases / `toolchain.json`). Minimum recommended release: **`v2026.12.5`** (LLVM `d0d29eb8a592`, fixing both the Clang 24 `SLPVectorizer` 3+3 store-chain `MinVF >= 4` crash on `GeometryCore` for Linux x64 / Android ARM64 and the `ld.lld` streaming ELF writer `_start` entry-point bug for `>= 64 KiB` Linux executables). Whenever a new `call-me-sensei-app/compiler-toolchain` tag is cut, always push the tag/release and update both **`unreal-engine`** (including rebuilt `libAngeloSpirvOpt` binaries/DDC key if shader passes changed) and **`angelo`** so downstream users immediately get the new optimizations.

Install the latest release (`llvm` + `shaders`) into the canonical default path `~/.compiler-toolchain`:

```bash
curl -fsSL https://raw.githubusercontent.com/call-me-sensei-app/compiler-toolchain/main/scripts/install.sh \
  | bash -s -- --version latest --components llvm,shaders --prefix "$HOME/.compiler-toolchain"
source "$HOME/.compiler-toolchain/env.sh"
```

Once installed at `~/.compiler-toolchain/llvm`, **UnrealBuildTool (UBT) auto-detects and uses it automatically** on macOS and Linux via `CompilerToolchainOverlay` — no extra shell variables are required in new shells or agent sessions.

If you installed LLVM in a custom path (e.g., a local worktree or CI cache), point UBT to it explicitly:

```bash
export COMPILER_TOOLCHAIN_LLVM_DIR="/path/to/compiler-toolchain/llvm"
```

---

## 2. How Each Platform Uses `compiler-toolchain`

| Target Platform | What UBT / Cooker Uses | Activation | Verified Gains |
| --- | --- | --- | --- |
| **macOS** (`UnrealEditor`, `AgentEditor`, `<Project>Editor`) | Balanced-PGO + ThinLTO + Ext-TSP Angelo **`ld64.lld`** (`--ld-path=...`) for non-LTO Development/Debug links (LTO & Shipping keep Apple `ld` unless `UE_MAC_FORCE_LLD=1`); `--deduplicate-strings` + `--icf=safe --keep-icf-stabs` (non-Debug); automatic ThinLTO cache (`-cache_path_lto`) + `-object_path_lto` + Ext-TSP on LTO; PGO+ThinLTO Angelo **`dsymutil`** (`UE_APPLE_USE_SYSTEM_DSYMUTIL=1` to opt out) | **Automatic** when `~/.compiler-toolchain/llvm/bin/ld64.lld` exists (or `COMPILER_TOOLCHAIN_LLVM_DIR` is set) | **`1.50–1.65×`** faster Mach-O linking (`-38.4%` peak RAM vs upstream; **`+12.8%`** faster than non-PGO Angelo) |
| **iOS** (`.ipa`, UEAL `.xcframework`) | Apple Xcode Clang + `ld` with true **ThinLTO** (fixed stray `-flto` override), automatic `-cache_path_lto` + Ext-TSP + `-deduplicate` (Xcode 16+), PGO+ThinLTO Angelo **`dsymutil`**, opt-in `bWholeProgramVTables`, optional non-LTO Dev `ld64.lld` (`UE_IOS_USE_LLD=1`, with `--deduplicate-strings` + `--icf=safe --keep-icf-stabs`) | **Automatic** (ThinLTO cache, Ext-TSP, Angelo `dsymutil`); opt-in `UE_IOS_USE_LLD=1` for Dev `ld64.lld` | **`1.27×`** cold / **`3.08×`** warm ThinLTO links, smaller binary/load commands, opt-in cross-TU devirtualization |
| **Linux** (`AgentEditor`, server/editor, cross-compile) | Balanced-PGO + ThinLTO + static-Zstd Angelo **Clang 24 + `ld.lld` + `llvm-ar` + `llvm-objcopy`** overlaid cleanly onto `LINUX_MULTIARCH_ROOT` (`v26_clang-20.1.8-rockylinux8`) glibc/`libc++` sysroot (falls back cleanly to stock toolchain for AutoRTFM / sanitizers / `bPGOProfile` instrumentation); LTO `-O3`/`CGO3`, Ext-TSP, `--icf=safe` (non-Debug), `-fno-semantic-interposition` on DSOs, non-PGO Shipping `--bp-compression-sort-section=.text.*` (non-DLL), IRPGO Machine Function Splitting (`-fsplit-machine-functions` for non-LTO & LTO + `-z keep-text-section-prefix`) + explicit `cdsort` (or opt-in `UE_PGO_STARTUP_SORT=1` for temporal `--bp-startup-sort=function`), automatic ThinLTO cache, automatic **`-gz=zstd`** debug compression when Breakpad `dump_syms` is disabled (`DisableDumpSyms`) | **Automatic** when `~/.compiler-toolchain/llvm/bin` exists (or `COMPILER_TOOLCHAIN_LLVM_DIR` is set) | **`1.42×`** faster C++20 compiles (PGO+ThinLTO), Clang 24 codegen (`+30.9%` C++20 geomean), **`-36.3%`** debug section size & **`2.59×`** faster debug compression (`-gz=zstd`), tighter PGO I-cache packing |
| **Android ARM64** (`.apk`, `.aab`, UEAL `.aar`) | Balanced-PGO + ThinLTO + static-Zstd Angelo **Clang 24 + `ld.lld`** via non-destructive Android NDK overlay; LTO `-O3`/`CGO3`, Ext-TSP, `--icf=safe` (non-Debug), `-fno-semantic-interposition`, standard ELF `DT_RELR` on API 30+, non-PGO Shipping `--bp-compression-sort-section=.text.*`, IRPGO Machine Function Splitting (`-fsplit-machine-functions` for non-LTO & LTO + `-z keep-text-section-prefix`) + explicit `cdsort` (or opt-in `UE_PGO_STARTUP_SORT=1` for temporal `--bp-startup-sort=function`), automatic ThinLTO cache, automatic **`-gz=zstd`** debug compression (when `bCompressDebugSymbols=True`), `-moutline` on `-Os`/`-Oz`, `-fvisibility-inlines-hidden-static-local-var` (monolithic non-DLL), `MinArm64CpuTarget` (`Armv8_2A`/`Armv9A` LSE atomics), opt-in `bWholeProgramVTables` | **Automatic** when `~/android-ndk-angelo/<ver>` exists (or export `NDKROOT` / `ANGELO_ANDROID_NDK_ROOT`; see Section 3) | **`1.42×`** faster C++20 compiles (PGO+ThinLTO), **`2.43×`** faster `libUnreal.so` link, **`-42.3 MiB`** unstripped `.so`, **`-99.59%`** AAELF64 mapping symbols, **`-36.3%`** DWARF debug size (`-gz=zstd`), **`5.81×`** faster warm incremental ThinLTO links, tighter PGO I-cache packing |
| **Mobile Shaders** (Android Vulkan/GLES + iOS Metal) | PGO + ThinLTO **`libAngeloSpirvOpt`** (`SPIRV-Tools` `angelo/main` Mode 2/3 post-driver-patch pass on Android & Mode 0 full pipeline on iOS, strictly isolated 3-symbol export on macOS & Linux) + upgraded `SPIRV-Cross` (`1.68×` faster MSL), fused 2-pass Android SPIR-V pipeline, plus Metal shared per-thread-per-SDK `ModuleCache`, direct Xcode Metal binary invocation with sibling-tool probing, and parallel bindless `metal-pack` | **Automatic** when `libAngeloSpirvOpt.dylib`/`.so` is present (`UE_ANGELO_SPIRV_OPT=0` to disable for A/B) | **`-10.58%`** Android SPIR-V words, **`-22.5%`** mobile GPU register pressure, **`-9.7%`** iOS Metal `.air`, **`9.16×`** faster Metal compile throughput, **`15.00×`** faster bindless `metal-pack` |

---

## 3. Android NDK Overlay Setup (Required for Android Builds)

UBT locates the Android compiler/linker via `NDKROOT` / `ANDROID_NDK_ROOT`, and **auto-detects `~/android-ndk-angelo/<ver>`** whenever `NDKROOT` is not explicitly set. Create a non-destructive overlay once using `overlay-android-ndk.sh` from `call-me-sensei-app/compiler-toolchain`:

```bash
curl -fsSL https://raw.githubusercontent.com/call-me-sensei-app/compiler-toolchain/main/scripts/overlay-android-ndk.sh -o /tmp/overlay-android-ndk.sh
chmod +x /tmp/overlay-android-ndk.sh

/tmp/overlay-android-ndk.sh \
  --base-ndk "$ANDROID_HOME/ndk/27.2.12479018" \
  --llvm "${COMPILER_TOOLCHAIN_LLVM_DIR:-$HOME/.compiler-toolchain/llvm}" \
  --output "$HOME/android-ndk-angelo/27.2.12479018" \
  --symlink

# Optional if installed in the default ~/android-ndk-angelo/<ver> path (UBT auto-detects it):
export NDKROOT="$HOME/android-ndk-angelo/27.2.12479018"
export ANDROID_NDK_ROOT="$NDKROOT"
```

### UBT Codegen & LTO Knobs (`TargetRules` / Trim Profiles)
- **`MinArm64CpuTarget`** (`Arm64TargetCpuType`, non-Apple ARM64 targets only):
  - `Default`: `-march=armv8-a -moutline-atomics -mtune=cortex-a76` (universal ARMv8.0-A compatibility, modern core scheduling).
  - `Armv8_2A`: `-march=armv8.2-a+fp16+dotprod+rcpc -mtune=cortex-a78` (inline LSE atomics, FP16, dotprod — enabled on Android in `MobileHighEnd.json`).
  - `Armv9A`: `-march=armv9-a+nosve+nosve2+fp16+dotprod+rcpc+i8mm+bf16 -mtune=cortex-x3` (explicitly disables SVE/SVE2 for Snapdragon XR2 Gen 2 / Quest 3 compatibility while enabling ARMv9-A + LSE + FP16 + dotprod + RCPC + I8MM + BF16 — enabled on Android in `MetaQuest3.json`).
- **`bWholeProgramVTables`** (`-WholeProgramVTables` / `UE_WHOLE_PROGRAM_VTABLES=1`): **Opt-in** Clang `-fwhole-program-vtables` on monolithic non-DLL, non-library hidden-visibility LTO/ThinLTO builds (Android, iOS, Linux) to unlock Angelo Clang 24's WholeProgramDevirt FP constant propagation. Automatically defines `UE_WHOLE_PROGRAM_VTABLES=1`, which wraps `THIRD_PARTY_INCLUDES_START`/`END` with `lto_visibility_public` so prebuilt static C++ libraries (`libicu.a`, `libwebrtc.a`, etc.) included via third-party include guards remain safe. Kept opt-in (not enabled by default in Shipping Trim Profiles) so targets linking unguarded prebuilt native static C++ libraries stay 100% sound.
- **`bSelectiveThinLTO`** (`-SelectiveThinLTO` / `UE_SELECTIVE_THINLTO=1`): Opt-in **3-tier Selective ThinLTO** for Clang toolchains (fast Shipping/Test iteration and memory-constrained CI runners). Compiles only Tier-1 hot frame-loop modules (an explicit `ThinLTOModules` list, or the built-in UE hot closure + non-engine project modules at `OptimizationMode.Speed`) as `-flto=thin` bitcode, while compiling Tier-2/3 warm/cold modules as native `.o` files (honoring per-module `OptimizationLevel`, `DisableThinLTOModules`, and `ModuleRules.bAllowLTCGOverride`). Cuts cold ThinLTO link time by **`1.88–2.68×`** and warm incremental relinks by **`1.81–2.12×`**, isolates shared PCH variants by LTO mode, and automatically suppresses `-fwhole-program-vtables` to preserve 100% C++ vtable soundness across native/bitcode boundaries.
- **Automatic ThinLTO Cache & `-O3`/`CGO3` + Ext-TSP**: Whenever a Clang target enables ThinLTO (`bAllowLTCG = true`, `bPreferThinLTO = true`) without an explicit `ThinLTOCacheDirectory`, UBT provisions `<ProjectIntermediateDir>/ThinLTOCache` with automatic pruning (`cache_size=20%:cache_size_bytes=8g` for `ld.lld`, `-cache_path_lto` for Apple `ld`), upgrades LLD LTO codegen from default `-O2` to `--lto-O3 --lto-CGO3`, and enables `-enable-ext-tsp-block-placement=1`.
- **Shipping & Dev/Test Debug Info Tiering + `-gz=zstd`**: Mobile Trim Profiles (`MobileHighEnd.json`, `MetaQuest3.json`, `AndroidLowSpec2021.json`) enable `bDisableDebugInfoForGeneratedCode = true`, `DebugInfoLineTablesOnly = EnginePlugins`, and `DebugInfoSimpleTemplateNames = Full` across `Development`, `Test`, and `Shipping` (and `AgentEditor.json` sets `DebugInfoLineTablesOnly = Full` in `Development`/`Test`), cutting Shipping DWARF debug payload by **`-83.1%`** vs stock zlib (`-48.5%` smaller `.o`, `1.22×` faster compile, `1.54×` faster link) and desktop Dev `.o` size by **`-76.3%`** (`SlateCore`: `70.18 MiB -> 16.65 MiB`) with 100% exact file:line callstacks. For desktop targets outside Trim Profiles, opt in via `-LeanDevDebugInfo` / `UE_LEAN_DEV_DEBUG_INFO=1` (applies only to `Development`/`Test`; never touches `Debug`/`DebugGame`/`Shipping`).
- **Clang Path Sanitization (`ClangTrimPaths` / `UE_CLANG_TRIM_PATHS`)**: Across `ClangToolChain` platforms (macOS, iOS, Android, Linux; `WasmToolChain` keeps its own `/Engine`/`/Project` mapping), automatically emits `-fmacro-prefix-map` in `Development`/`Test` (`Macro` mode, preserving zero-config local LLDB DWARF paths while eliminating host `/Users/...` path leaks from PCH-expanded `__FILE__`/`__builtin_FILE()`/`__PRETTY_FUNCTION__` strings) and `-ffile-prefix-map` + `-fdebug-compilation-dir=.` in `Shipping` / `-Deterministic` (`Object` mode, eliminating host paths from both `.rodata` and DWARF and stabilizing ThinLTO/object caches across worktrees & CI). Uses `CompileEnvironment.RootPaths` so Shared build-environment Engine modules never embed project paths; compiler diagnostics remain absolute via `-fdiagnostics-absolute-paths`.
- **Per-File & UHT Reflection Size Optimization**: `UnityOptimizeForSizeListFile` now supports `ClangToolChain` targets (with project-then-Engine path fallback matching `ApplyTrimProfile`) by partitioning listed `.cpp` unity files into a dedicated `-Oz` (`OptimizationMode.Size`, plus `-moutline` on ARM64) unity bucket (zero header/template pollution, full compatibility with `optnone`/`UE_DISABLE_OPTIMIZATION`), alongside MSVC's `#pragma optimize("s", on)`. Mobile/XR Trim Profiles (`MobileHighEnd.json`, `AndroidLowSpec2021.json`, `MetaQuest3.json`) wire curated zero-frame-loop cold files ([`Engine/Config/TrimProfiles/MobileColdFiles.txt`](../Engine/Config/TrimProfiles/MobileColdFiles.txt), 93 strictly-cold init/config/console/crash/debug/visualizer files across `Core`, `CoreUObject`, `Engine`, `RenderCore`, `RHI`, `VulkanRHI`, `Renderer`) in `Shipping` — measured **`-56.9%` `.text`** (`379.8 KiB -> 163.8 KiB`) on `Core` cold files on Android ARM64 with zero Dev compile overhead. UHT annotates startup-only reflection constructors (`Z_Construct_UClass_*`/`UScriptStruct`/`UEnum`) with `UE_MINSIZE` (`-Oz`) and registration-only functions (`Z_Construct_UFunction_*`/`StaticRegisterNatives*`/`NewStructOps` with `UE_COLD UE_MINSIZE`, and `Z_Construct_UPackage_*` with `UE_COLD_NOINLINE UE_MINSIZE` -> LLVM `cold + minsize + optsize` without MSVC `C4141`), cutting `Z_Construct_*` `__text` by **`-32.2%` to `-34.4%`** while leaving runtime Blueprint `exec*` thunks at full `-O3`. `UE_OPTNONE` (`__attribute__((optnone))`), `UE_COLD_NOINLINE`, `UE_MINSIZE`, and `UE_HOT` are defined canonically in `HAL/Platform.h` (including `UE_COLD` -> `__attribute__((cold))` on Windows `clang-cl`).
- **PGO Runtime Layout, Machine Function Splitting & Temporal Startup Sort (Android & Linux)**: On ELF targets with Clang >= 18 + `ld.lld`, instrumented PGO (`bPGOProfile`) records startup execution order via `-mllvm -pgo-temporal-instrumentation` (compile & LTO link), and IRPGO optimization (`bPGOOptimize`, non-SPGO) enables Machine Function Splitting (`-fsplit-machine-functions` on compile and LTO link -> LLD `-plugin-opt=-function-splitting=all`, carving cold blocks of hot functions into `.text.split.*`) paired with `-Wl,-z,keep-text-section-prefix` so LLD physically separates `.text.hot`, `.text`, `.text.split`, and `.text.unlikely` output sections. Because LLVM 24 LLD ELF Balanced Partitioning and `cdsort` are mutually exclusive (`lld/ELF/Writer.cpp`), `--bp-compression-sort-section=.text.*` runs only on non-PGO/non-PGI Shipping links, while PGO optimize links default to explicit Cache-Directed Sort (`--call-graph-profile-sort=cdsort`) for steady-state I-cache locality; set `UE_PGO_STARTUP_SORT=1` to select temporal Balanced-Partitioning startup ordering (`--bp-startup-sort=function --irpgo-profile=<profdata>`) instead of `cdsort`. Android links also track `.profdata` as an explicit link action prerequisite so profile refreshes always trigger relinking. Opt out via `UE_DISABLE_MFS=1` or `UE_DISABLE_TEMPORAL_PGO=1`.

---

## 4. Mobile Shader Optimizer (`libAngeloSpirvOpt`) & Metal Cooker Acceleration

`FShaderConductorContext` automatically loads `Engine/Binaries/ThirdParty/ShaderConductor/Mac/libAngeloSpirvOpt.dylib` (macOS) or `Engine/Binaries/ThirdParty/ShaderConductor/Linux/<arch>/libAngeloSpirvOpt.so` (Linux) during Android (`VULKAN_SM5_ANDROID`, `VULKAN_ES3_1_ANDROID`, `GLSL_ES3_1_ANDROID`) and iOS (`METAL_SM5_IOS`, `METAL_ES3_1_IOS`) shader cooking and hashes its version (`0x414E4705`) into the mobile shader DDC key. Android Vulkan fuses Epic's `--strip-reflect -O` and `--android-driver-patch` passes into a single SPIRV-Tools round-trip and runs `libAngeloSpirvOpt` Mode 2 (or Mode 3 when `CFLAG_ForceSpirvDebugInfo` is set to preserve `OpName`/debug info) last so register-pressure scheduling and ID compaction apply to the final shader; iOS Metal runs Mode 0 (full `angelo/main` `-O` pipeline) prior to SPIRV-Cross MSL emission. Both `.dylib` and `.so` export strictly the 3 `AngeloSpirvOpt_*` C entrypoints to avoid symbol collisions with `libdxcompiler`.

On macOS hosts, `FMetalCompilerToolchain` caches the resolved Xcode Metal tool binaries + SDK sysroots (`-isysroot`) once at startup (eliminating per-shader `/usr/bin/xcrun` spawns) and reuses a per-thread-per-SDK clang `-fmodules-cache-path` inside the process-scoped temp folder (`Teardown()` deletes it on exit), cutting steady-state `metal -c` + `metallib` time by **`9.16×`** with bit-for-bit identical `.air`/`.metallib` output.

To rebuild `libAngeloSpirvOpt` after updating `~/.compiler-toolchain/shaders`:

```bash
# macOS
Engine/Source/ThirdParty/ShaderConductor/AngeloSpirvOpt/Build_AngeloSpirvOpt_Mac.sh

# Linux
Engine/Source/ThirdParty/ShaderConductor/AngeloSpirvOpt/Build_AngeloSpirvOpt_Linux.sh
```

---

## 5. Verification, CI Enforcement & Escape Hatches

### Verify the Toolchain Is Active
Every UBT build prints a version diagnostic line at startup:
- **macOS:** `Using Angelo compiler-toolchain Mach-O linker: .../ld64.lld`
- **Linux:** `Using Angelo compiler-toolchain overlay (clang: '.../clang++' [overlay], lld: '.../ld.lld')`
- **Android:** `Using Angelo compiler-toolchain Android NDK overlay (Clang 24.0.0, '.../clang++')`

If UBT falls back to the stock toolchain, it prints a `NOTE: call-me-sensei-app/compiler-toolchain ... not detected` diagnostic.

### Environment Controls (All Tracked in UBT Build Metadata)

| Variable | Effect |
| --- | --- |
| `COMPILER_TOOLCHAIN_LLVM_DIR` | Override LLVM/LLD directory (also accepts `UE_COMPILER_TOOLCHAIN_LLVM`, `UE_ANGELO_LLVM_DIR`, or `COMPILER_TOOLCHAIN_DIR` -> `<dir>/llvm`) |
| `ANGELO_ANDROID_NDK_ROOT` | Override auto-detected Android NDK overlay directory when `NDKROOT` is unset (also accepts `COMPILER_TOOLCHAIN_ANDROID_NDK`) |
| `UE_REQUIRE_COMPILER_TOOLCHAIN=1` | **Strict CI / agent enforcement:** abort UBT immediately with an error if the Angelo toolchain overlay is missing |
| `UE_DISABLE_COMPILER_TOOLCHAIN=1` | Explicit opt-out: force stock Apple/Linux/Android toolchain and silence the missing-toolchain notice |
| `UE_MAC_USE_SYSTEM_LD=1` | Keep stock Apple `ld` on macOS even when `~/.compiler-toolchain/llvm` is installed |
| `UE_MAC_FORCE_LLD=1` | Also use Angelo `ld64.lld` for non-LTO macOS Shipping links (default keeps Apple `ld` for App Store compatibility; LTO always uses Apple `ld`) |
| `UE_IOS_USE_LLD=1` | Opt-in: use Angelo `ld64.lld` for non-LTO iOS Development/Debug/Test links (`UE_IOS_FORCE_LLD=1` includes Shipping) |
| `UE_APPLE_USE_SYSTEM_DSYMUTIL=1` | Keep `/usr/bin/dsymutil` instead of Angelo PGO+ThinLTO `dsymutil` on macOS/iOS |
| `UE_WHOLE_PROGRAM_VTABLES=1\|0` | Force-enable or disable `-fwhole-program-vtables` regardless of `TargetRules.bWholeProgramVTables` |
| `UE_SELECTIVE_THINLTO=1\|0` | Force-enable or disable 3-tier Selective ThinLTO (`bSelectiveThinLTO`; automatically disables `-fwhole-program-vtables` when active) |
| `UE_DISABLE_THINLTO_CACHE=1` | Disable automatic default `<Intermediate>/ThinLTOCache` provisioning |
| `UE_DISABLE_ZSTD_DEBUG=1` | Force zlib (`-gz`/`-gz=zlib`) instead of `-gz=zstd` when debug compression is enabled on Android/Linux |
| `UE_DISABLE_BP_COMPRESSION_SORT=1` | Disable LLD `--bp-compression-sort-section=.text.*` balanced-partitioning compression sort on non-PGO Android/Linux Shipping links |
| `UE_DISABLE_MFS=1` | Disable IRPGO Machine Function Splitting (`-fsplit-machine-functions` + `-z keep-text-section-prefix`) on Android/Linux compile and link steps |
| `UE_DISABLE_TEMPORAL_PGO=1` | Disable temporal PGO instrumentation (`-pgo-temporal-instrumentation`) and opt-in `--bp-startup-sort=function` on Android/Linux |
| `UE_PGO_STARTUP_SORT=1` | Opt-in on Android/Linux IRPGO links: select LLD `--bp-startup-sort=function --irpgo-profile=<profdata>` instead of `--call-graph-profile-sort=cdsort` (mutually exclusive in LLD ELF) |
| `UE_CLANG_TRIM_PATHS=none\|macro\|object\|default` | Override `ClangToolChain` source-path sanitization (`TargetRules.ClangTrimPaths`; `default` uses `object` in `Shipping`/`-Deterministic` and `macro` in Dev/Test) |
| `UE_LEAN_DEV_DEBUG_INFO=1\|0` | Force-enable or disable lean Development/Test debug info tiering (`TargetRules.bLeanDevDebugInfo`: no `.gen.cpp` debug where PDB/PCH-safe, `-gsimple-template-names`, line-tables-only on EnginePlugins or Engine+Plugins) |
| `UE_ANGELO_SPIRV_OPT=0` | Disable `libAngeloSpirvOpt` mobile SPIR-V optimization (for A/B debugging only) |
| `UE_ANGELO_SPIRV_OPT_LIB` | Override path to `libAngeloSpirvOpt.dylib` / `libAngeloSpirvOpt.so` |
| `UE_METAL_DISABLE_SHARED_MODULE_CACHE=1` | Revert Metal shader compilation to per-shader `-fmodules-cache-path` (for A/B benchmarking) |
| `UE_METAL_USE_XCRUN=1` | Revert Metal shader compilation to invoking `/usr/bin/xcrun` per shader instead of cached tool paths |
| `UE_METAL_DISABLE_PARALLEL_PACK=1` | Revert `FinalizeLibrary_Metal` bindless batch `metal-pack`/`metal-strip` loop to single-threaded |

All overlay paths, binary fingerprints, and toggle variables are included in `UEBuildPlatform.GetExternalBuildMetadata()` so UBT automatically invalidates cached makefiles whenever you install, upgrade, or switch toolchains.
