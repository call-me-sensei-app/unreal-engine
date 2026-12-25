# UE 5.9 Cross-Platform Build-Time Compiler Guide: Tree-Growing (Tier 1 `< 100 KB`) + Tree-Shaking (Tier 2 Full UE)

> **TL;DR:** One consistent build-time compiler across **Web (Wasm32)** and **Non-Web (Android ARM64, iOS ARM64, macOS, Windows, Linux, Meta Quest 3)**. Point it at your `.uproject` and it statically proves the exact minimal capability graph your game uses:
> - **Tier 1 — Tree-Growing (`TIER_1_NANO_GROWN`, `< 100 KB` engine code, Explicit Opt-In):** Starts from a bare PBR seed (`36.6 KB` raw / `15.5 KB` Br-11 Wasm, **`39.4 KB` native Android ARM64 `.so`**, **`52.9 KB` native macOS `.dylib`**, **`~115 KB` real ARM64 Mach-O iOS `.a`**) and grows **only** proven-used `#ifdef UE59_FEAT_*` render passes and compact Nano-Lite zero-dependency side-modules (`0 B` networking, `0` Android permissions offline, zero `libc++_shared.so`). Fail-closed allowlist gated: requires `AllowTier1Nano: true` (`--allow-tier1-nano`) plus zero UE C++/BP blockers (or explicit `Tier1ShowcaseOverride: true` / `--tier1-showcase`).
> - **Tier 2 — Tree-Shaking (`TIER_2_FULL_UE_SHAKEN`, Default for Full UE 5.9 C++):** Automatically maintains `<Project>/Config/TrimProfiles/Auto<Platform>Minimal.json` (`AutoWebMinimal.json`, `AutoAndroidMinimal.json`, `AutoIOSMinimal.json`, `AutoMacMinimal.json`, `AutoWin64Minimal.json`, `AutoLinuxMinimal.json`) via **`TargetRules.ApplyAutoTrimProfile()`**, with transitive `.uplugin` dependency preservation and a **post-cook dependency soundness gate (`--verify-cooked --receipt`)** that checks verified cooked `/Script/<Module>` imports against `AutoTrim.LinkedModules`, `AutoTrim.bCompile*` switches, and enabled plugins in the UBT receipt before staging.
> - **100% Developer Control:** Identical override contract across every platform via `<Project>/Config/AutoTrim.json` (legacy fallback `Config/WebTreeShake.json` — having **both** files fails fast with exit `2`), JSON Schema at [`Engine/Config/Schemas/AutoTrim.schema.json`](../Engine/Config/Schemas/AutoTrim.schema.json), CLI commands (`--doctor`, `--status`, `--init`, `--pin`, `--unpin`, `--dry-run`, `--json`), and environment kill-switches.
>
> *Unreal Engine source code and assets remain governed by `LICENSE.txt` (Unreal Engine EULA).*

---

## 1. Unified Two-Tier Architecture (Web & Non-Web)

Every platform shares the exact same 5-layer static project analyzer: [`Engine/Extras/AgentTools/ue59_auto_trim.py`](../Engine/Extras/AgentTools/ue59_auto_trim.py) (thin entrypoint delegating to [`Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py`](../Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py)).

| Platform | Tier 1 (`TIER_1_NANO_GROWN` — Start Minimal & Grow) | Tier 2 (`TIER_2_FULL_UE_SHAKEN` — Full UE C++ UBT) |
|---|---|---|
| **Web (`Wasm`)** | `ue59_core.wasm` + grown `nano_*.wasm` (`36.6–49.6 KB` raw / `15.5–19.7 KB` Br-11 core; `0` Wasm imports on side-modules; `auto_loader.js` + `UnrealNanoGuard`) | `AutoWebMinimal.json` extending `WebLowSpecAndroid` (`37.68 MiB` raw / `8.31 MiB` Br-11 vs `75.34 MiB` baseline) |
| **Android (`Android`)** | **Pure-native ARM64** (`libue59_core.so` **`39.4–53.6 KB`** + grown `libnano_*.so` `4.8–6.4 KB`, **zero WebView, zero `libc++_shared.so`**, drop-in `NanoBridge` auto-loads `.so`, Android 15+ 16 KB page-aligned uncompressed `.so` APK + library-only `.aar` with `proguard.txt`, `0` permissions offline) via Angelo Clang 24 + `ld.lld` | `AutoAndroidMinimal.json` extending `AndroidLowSpec2021` (or `MobileHighEnd` / `MetaQuest3`); auto-strips unused `Niagara`, `AndroidMedia`, `AndroidMoviePlayer`, `Sequencer`, `VR`, `Media`, `Audio`, `Networking`, `Recast`, preserves all transitive `.uplugin` deps, keeps `I18N_ICU` ON for `CMP_Regex`/HarfBuzz safety, + enables `bCompileMobileForwardOnlyRenderer` only on forward-only projects |
| **iOS (`IOS`)** | Real ARM64 Mach-O static library `libue59_core.a` + grown `libnano_*.a` (no bitcode) | `AutoIOSMinimal.json` extending `MobileHighEnd`; auto-strips unused `AvfMedia`, `AppleMoviePlayer`, and modular C++ switches while preserving transitive plugins & ICU |
| **macOS (`Mac`)** | Native ARM64 `libue59_core.dylib` (**`52.9–69.9 KB`**, zero `libc++`, OpenGL 3.3 Core) + grown `libnano_*.dylib` via Angelo Clang 24 + `ld64.lld` | `AutoMacMinimal.json` extending `DesktopMinimal`; adds `bNoStaticDestructors` (when Angelo LLVM is active & not disabled), `bIdenticalCodeFolding`, ThinLTO, `MobileColdFiles.txt`, + prunes unused `AvfMedia`/`AppleMoviePlayer`/`GameplayStateTree` & modular switches |
| **Windows / Linux (`Win64` / `Linux`)** | Native Linux `libue59_core.so` + grown side-modules *(Tier 1 native `Win64` is not implemented — use Tier 2 `AutoWin64Minimal.json`)* | `AutoWin64Minimal.json` / `AutoLinuxMinimal.json` extending `DesktopMinimal`; trims `ISPCTargetsX64` to `["avx2","sse4"]`, adds ICF/cold-files (plus ThinLTO + `bNoStaticDestructors` on Linux Angelo Clang) & prunes unused `WmfMedia` & modular switches |

---

## 2. Quick Start & CLI Workflow (Humans & Coding Agents)

### Everyday Commands
```bash
# 0. Environment & project health check (Python, Angelo LLVM/NDK, EMSDK, duplicate configs, Target.cs hook, stale profiles):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --doctor

# 1. Inspect detected capabilities, active config, provenance & Tier 1 vs Tier 2 classification (< 0.3 s; add --json for agents):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --platform Android --analyze-only

# 2. Check if generated Auto<Platform>Minimal.json profiles are fresh (exits 4 if stale):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --status

# 3. Preview exact profile diff without writing (--dry-run), or refresh:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --ubt-only --platform Android --dry-run
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --ubt-only --platform Android

# 4. Safely pin/unpin a capability OR plugin (atomic, resolves ForceStrip conflicts, preserves JSONC comments!):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --pin AUDIO,NIAGARA_VFX --save
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --pin plugin:ProceduralMeshComponent --save
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --unpin AUDIO --save

# 5. List all capabilities (with honest Tier 1 vs Tier 2 UBT effects) or explain one capability:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py --list-capabilities
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --explain AUDIO

# 6. Scaffold a commented Config/AutoTrim.json for a new project:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --init
```

### Exit Codes (Consistent Across CLI, UBT & UAT)
| Code | Meaning |
|---|---|
| `0` | Success |
| `1` | Compiler / tool / I/O failure |
| `2` | Configuration or CLI validation error (unknown config key, duplicate `AutoTrim.json` + `WebTreeShake.json`, conflicting pins, unsafe `--out` dir) |
| `3` | Aborted / declined by developer during `--interactive` review |
| `4` | Post-cook soundness gate failure (`--verify-cooked`) or stale profile (`--status` / `--check`) |

### Tier 1 — Tree-Grown Sub-100 KB Bundles (Web + Native Android / macOS / iOS / Linux)
```bash
# 2a. Web (Wasm32 WebGL2 — requires explicit --allow-tier1-nano or --tier1-showcase; add --interactive for prompt):
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 \
  python3 Engine/Extras/AgentTools/ue59_auto_trim.py \
  LowSpecBench/LowSpecBench.uproject --target wasm --tier1-showcase --out /tmp/auto_wasm

# 2b. Pure-Native Android ARM64 (Angelo Clang 24 + ld.lld, ZERO WebView, ZERO libc++_shared.so):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py \
  LowSpecBench/LowSpecBench.uproject --target android --tier1-showcase --out /tmp/auto_android

# Package pure-native Android ARM64 APK (0 permissions offline, 16 KB aligned) OR drop-in library-only .aar:
# Signature: build_native_apk.sh <native_dist_dir> <out.apk|out.aar> [manifest_xml] [extra_assets_dir]
Extras/UnrealNanoWeb/NativeHost/Android/build_native_apk.sh \
  /tmp/auto_android /tmp/ue59_native.apk "" LowSpecBench/Saved/NanoWeb/dist_ue59_pbr/assets
Extras/UnrealNanoWeb/NativeHost/Android/build_native_apk.sh \
  /tmp/auto_android /tmp/UnrealNano.aar

# 2c. Pure-Native macOS ARM64 (Angelo Clang 24 + ld64.lld):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py \
  LowSpecBench/LowSpecBench.uproject --target macos --tier1-showcase --out /tmp/auto_macos

# 2d. Pure-Native iOS ARM64 static library (real Mach-O .a):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py \
  LowSpecBench/LowSpecBench.uproject --target ios --tier1-showcase --out /tmp/auto_ios

# 3. Post-Cook Dependency Soundness Gate (exits 4 if any verified cooked /Script/<Mod> is missing from receipt):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py \
  LowSpecBench/LowSpecBench.uproject \
  --verify-cooked LowSpecBench/Saved/Cooked/Android_ASTC \
  --receipt LowSpecBench/Binaries/Android/LowSpecBench-Android-Shipping.target
```

> **Safety of `--out`:** `--out` refuses root, `$HOME`, repo/project ancestors, `<Project>/{Source,Content,Config,Plugins,Platforms,Saved}`, and **any existing non-empty directory that lacks the `.ue59_auto_trim_bundle` marker created by this tool**. Builds compile into a sibling staging folder and swap atomically only after compilation succeeds, so a failed build never destroys a previous bundle.

### Tier 2 — Full UE 5.9 C++ Builds on ALL Platforms (Single UBT Call)
In your game's `Source/<Game>.Target.cs` (see [`LowSpecBench/Source/LowSpecBench.Target.cs`](../LowSpecBench/Source/LowSpecBench.Target.cs)):
```csharp
ApplyAutoTrimProfile();
```
*(Or pass an explicit base profile, e.g. `ApplyAutoTrimProfile("MetaQuest3");`. The legacy `ApplyAutoWebTrimProfile("WebLowSpecAndroid")` remains supported as a direct alias.)*

What `ApplyAutoTrimProfile()` does automatically on **Wasm, Android, iOS, Mac, Win64, and Linux**:
- **Default Base Profile by Platform:** `Wasm → WebLowSpecAndroid`, `Android → AndroidLowSpec2021`, `IOS → MobileHighEnd`, `Mac/Win64/Linux → DesktopMinimal` (overrideable per platform in `Config/AutoTrim.json -> BaseProfiles`).
- **In `Development` / `DebugGame`:** Reuses `Auto<Platform>Minimal.json` when it is newer than `.uproject`, `Config/AutoTrim.json`, `Config/**/*.ini`, and `ue59_auto_tree_shake.py` (fast incremental Dev/Shipping parity); automatically refreshes whenever any of those change.
- **In `Shipping`:** Runs `ue59_auto_tree_shake.py <Game.uproject> --ubt-only --non-interactive --platform <Platform> --base-profile <BaseProfile>` (`< 0.3 s`) using UE's bundled Python (`EnginePythonLocation.GetHostInterpreter()`, i.e. `Engine/Binaries/ThirdParty/Python3/3.13/<Host>`), writes `Saved/AutoTrim/<AutoProfile>.fingerprint`, rewrites `Auto<Platform>Minimal.json` **only when contents differ** (preserving UBT's makefile/PCH cache), and emits `AutoTrim.LinkedModules` + all 10 `AutoTrim.bCompile*` flags into the `.target` receipt's `AdditionalProperties`. **Fail-closed:** timeouts, crashes, missing analyzer, duplicate config files, or invalid configs throw a UBT `BuildException`.
- **True Bypass:** `-NoAutoTrim` (UAT), `UE_DISABLE_AUTO_TRIM=1`, `"Enabled": false`, or `"Mode": "off"` disable **all** auto-trimming cleanly across BOTH UAT and UBT (stock engine defaults active).
- **Automatic `RunUAT.sh BuildCookRun` Safety Gates (Zero Manual Steps!):**
  Only activates for projects whose `*.Target.cs` calls `ApplyAutoTrimProfile()` / `ApplyAutoWebTrimProfile()` (respects `"Enabled": false` / `"Mode": "off"` and passes any explicit base profile arg):
  1. **Pre-Build Content Refresh:** When building (`-build`, not `-skipbuildclient`), `BuildCookRun` automatically runs `--ubt-only --non-interactive --platform <Platform>` (`< 0.3 s`) before compilation, refreshing `Saved/AutoTrim/<AutoProfile>.fingerprint` so **content-only `.uasset`/`.umap` additions** automatically invalidate stale UBT makefiles. *(Skip only this step with `-NoAutoTrimRefresh`.)*
  2. **Post-Cook Soundness Gate:** When cooking or staging (`-cook` / `-stage`), `BuildCookRun` automatically runs `--verify-cooked <CookOutputDir> --receipt <TargetReceipt> --platform <Platform>` for every target in `ClientCookedTargets` using `TargetReceipt.GetDefaultPath(...)` (fails if the expected receipt is missing — never silently falls back to a Development receipt or raw `Content/`!). *(Skip only this gate with `-NoVerifyAutoTrim`.)*
  3. **Honest Zen IoStore Coverage:** On loose cooked `.uasset`/`.umap` directories, the gate scans every cooked asset. On UE 5.9 Zen IoStore cooks (`ue.projectstore`), it reads `Metadata/ReferencedSet.txt` and scans every cooked `/Game` and enabled project-plugin package (including nested `Plugins/**` — and skipping uncooked Editor Utility Blueprints!), reporting exact scanned/cooked counts plus any unlinked plugin pak bloat in `ReferencedSet.txt`. Engine and engine-plugin assets stored inside Zen `.ucas` containers are reported honestly in the coverage count rather than claimed as `100%`.
- **Opt-In Interactive Manual Prompt:**
  - CLI invocations are **non-interactive by default** (so automated agents and CI never hang on a pseudo-TTY) and print a concise `[UE59 AutoTrim Notice]` box.
  - Pass **`--interactive`** for a numbered manual review prompt (`1) Proceed`, `2) Include additional capabilities`, `3) Abort [exit 3]`), which can save new pins atomically to the active config without erasing comments.

---

## 3. Full Developer Control & Override Precedence (Identical Across All Platforms)

Precedence (highest → lowest):
1. **CLI flags:** `--target`, `--platform`, `--mode`, `--pin`, `--unpin`, `--force-include`, `--force-strip`, `--base-profile`
2. **Environment variables:**
   - `UE_DISABLE_AUTO_TRIM=1` (alias `UE_DISABLE_WEB_TREE_SHAKE=1`) — instant global bypass across UAT + UBT + CLI
   - `UE_FORCE_AUTO_TRIM=1` (alias `UE_FORCE_WEB_TREE_SHAKE=1`) — force UBT re-analysis in `Development` / `DebugGame` builds too
   - `UE_AUTO_TRIM_MODE=standalone|shared-core|off` (alias `UE_WEB_TREE_SHAKE_MODE`) — override bundling mode in CI/scripts
3. **Project config file:** `<Project>/Config/AutoTrim.json` *(legacy fallback: `<Project>/Config/WebTreeShake.json` — having **both** files fails fast with exit `2`; JSONC comments & trailing commas supported; unknown keys fail fast with exit `2` and `"Did you mean?"` hints!)*
4. **Static 5-layer auto-detection**

### `<Project>/Config/AutoTrim.json` Reference
Schema: [`Engine/Config/Schemas/AutoTrim.schema.json`](../Engine/Config/Schemas/AutoTrim.schema.json)
```jsonc
{
  "$schema": "../../Engine/Config/Schemas/AutoTrim.schema.json",
  "Enabled": true,
  "Mode": "standalone",
  "ForceInclude": [],
  "ForceStrip": [],
  "ForceIncludePlugins": [],
  "ForceStripPlugins": [],
  "DevModeTreeShake": false,
  "StrictRuntimeChecks": true,
  "ExtraAndroidPermissions": [],
  "BaseProfiles": {
    "Wasm": "WebLowSpecAndroid",
    "Android": "AndroidLowSpec2021",
    "IOS": "MobileHighEnd",
    "Mac": "DesktopMinimal",
    "Win64": "DesktopMinimal",
    "Linux": "DesktopMinimal"
  }
}
```

| Field | Values | Purpose |
|---|---|---|
| `Enabled` | `true` (default) / `false` | Set `false` to opt out cleanly for a project across UBT + UAT + CLI |
| `Mode` | `"standalone"` / `"shared-core"` / `"off"` | Controls whether Tier 1 core `#ifdef`s are grown per-game (`standalone`) or pinned for cross-game caching (`shared-core`), or bypassed (`off`) |
| `ForceInclude` | Array of capability names | **Pin capabilities ON** even if invisible to static analysis (DLC, runtime `LoadObject`). Unknown keys fail fast with exit `2`! |
| `ForceStrip` | Array of capability names | **Force capabilities OFF (`0 B`)** even if referenced in dead/test code — removes owning plugins from `EnablePlugins` and emits `DisablePlugins` in Tier 2 (cannot strip core gates in `shared-core` mode — exit `2`) |
| `ForceIncludePlugins` | Array of plugin names | **Pin exact Engine/Project plugins ON** (with transitive runtime deps) when no dedicated capability key exists (e.g. `"ProceduralMeshComponent"`, `"CableComponent"`, `"ControlRig"`) |
| `ForceStripPlugins` | Array of plugin names | **Force exact plugins OFF** via `DisablePlugins` in Tier 2 |
| `DevModeTreeShake` | `false` (default) / `true` | Keep `false` for fast incremental Dev compiles; Shipping always re-analyzes |
| `StrictRuntimeChecks` | `true` (default) / `false` | Emits JS `UnrealNanoGuard` stubs on stripped exports/side-modules (Web) AND C++ `UE59_REQUIRE_CAP(...)` in `ue59_grown_manifest.h` (Native) |
| `ExtraAndroidPermissions` | Array of permission strings | Appends XML-escaped custom Android permissions to generated `AndroidManifest.xml` |
| `AllowTier1Nano` | `false` (default) / `true` | Explicit opt-in required to emit a standalone Tier 1 UnrealNano runtime (`--allow-tier1-nano`). Still refuses projects with UE C++/BP gameplay blockers unless `Tier1ShowcaseOverride` is set. |
| `Tier1ShowcaseOverride` | `false` (default) / `true` | Allows Tier 1 showcase builds even on projects that also contain UE C++/BP modules (`--tier1-showcase`) |
| `BaseProfiles` | Map of platform → TrimProfile name | Per-platform base profile under `<Project>/Config/TrimProfiles/` or `Engine/Config/TrimProfiles/` (`TrackABaseProfile` remains supported for Wasm) |

---

## 4. Complete Capability Table (Tier 1 & Tier 2 Effects — 18 Capabilities)

Run `python3 Engine/Extras/AgentTools/ue59_auto_trim.py --list-capabilities` (or `--explain <CAP>`) at any time for the live table.

| Capability | Layer | Tier 1 (`UnrealNano`) Effect | Tier 2 (`Auto<Platform>Minimal.json` UBT) Effect |
|---|---|---|---|
| `SKINNING` | `core_define` | `-DUE59_FEAT_SKINNING=1` (96-bone GPU skinning + SLERP) | Enables/disables `ACLPlugin` |
| `LOD_MANAGER` | `core_define` | `-DUE59_FEAT_LOD=1` (screen-size + GPU-tier LODBias + ShadowMapLOD; generate LODs via `ue59_lod_gen.cpp`) | **No Tier 2 UBT effect** (full UE always includes native LOD managers) |
| `SHADOWS` | `core_define` | `-DUE59_FEAT_SHADOWS=1` (soft PCF shadow pass) | **No Tier 2 UBT effect** (controlled by CVars/DeviceProfiles) |
| `PLANAR_REFL` | `core_define` | `-DUE59_FEAT_PLANAR_REFL=1` (half-res wet-floor planar reflections) | **No Tier 2 UBT effect** (controlled by `r.SupportGlobalClipPlane`) |
| `BLOOM` | `core_define` | `-DUE59_FEAT_BLOOM=1` (4-mip Dual-Kawase HDR bloom) | **No Tier 2 UBT effect** (controlled by `r.DefaultFeature.Bloom`) |
| `EMBED_BRIDGE` | `core_define` | `-DUE59_FEAT_EMBED_BRIDGE=1` (host messaging & telemetry bridge) | Enables/disables `UnrealEmbed` plugin when pinned/referenced |
| `CHAOS_PHYSICS` | `side_module` | Bundles `nano_physics.{wasm,so,dylib,a}` (`2.5 KB` Wasm / `6.2 KB` ARM64) | **No Tier 2 UBT flag** (Chaos core is in Engine; use `ForceIncludePlugins` for `ChaosVehiclesPlugin` / `Fracture`) |
| `NIAGARA_VFX` | `side_module` | Bundles `nano_particles.*` + sets `-DUE59_FEAT_MOTES=1` | Enables/disables `Niagara` plugin |
| `NETWORKING` | `side_module` | Bundles `nano_net.*` (+ JS transport) + `android.permission.INTERNET` | Toggles `bCompileNetworking` + `OnlineSubsystem` / `OnlineSubsystemUtils` |
| `AUDIO` | `side_module` | Bundles `nano_audio.*` | Toggles `bCompileAudio` (and restores full audio decoders when ON) |
| `SECONDARY_MOTION` | `side_module` | Bundles `nano_spring.*` | Enables/disables `ChaosCloth` plugin |
| `UI_UMG` | `ubt_only` | Escalates to Tier 2 | Toggles `bCompileFreeType` + `bCompileHarfBuzz` (when `I18N_ICU` is ON) |
| `SEQUENCER` | `ubt_only` | Escalates to Tier 2 | Toggles `bCompileSequencer` |
| `NAVMESH` | `ubt_only` | Escalates to Tier 2 | Toggles `bCompileRecast` |
| `LANDSCAPE` | `ubt_only` | Escalates to Tier 2 | **Escalation signal only** (no UBT flag; Landscape is built into Engine) |
| `MEDIA` | `ubt_only` | Escalates to Tier 2 | Toggles `bCompileMedia` + platform media plugins (`AndroidMedia`/`AvfMedia`/`WmfMedia`) |
| `VR_XR` | `ubt_only` | Escalates to Tier 2 | Toggles `bCompileVR` (+ enables `OpenXR` when pinned or on `MetaQuest3`) |
| `I18N_ICU` | `ubt_only` | No Tier 1 effect (does not escalate Tier 2) | Toggles `bCompileICU` (+ `WasmPlatform.bICU` on Wasm; kept ON by default on non-Wasm for `CMP_Regex` & HarfBuzz safety) |

> **Need a plugin not listed above (e.g. `ProceduralMeshComponent`, `CableComponent`, `ControlRig`, `CommonUI`)?** Static analysis automatically preserves plugins referenced in `.uproject`, `*.Build.cs` (`Public/PrivateDependencyModuleNames`, `DynamicallyLoadedModuleNames`), `Config/**/*.ini` (`/Script/<Mod>`), and `.uasset`/`.umap` files. To pin one explicitly for dynamic/DLC use, run `--pin plugin:<PluginName> --save`!

---

## 5. CI Combinatorial Matrix & Verification

Verify all **16** `#ifdef` combinations (`all_off`, `all_on`, `7x 1-off`, `7x 1-on`) across **Web, Android ARM64, and macOS ARM64** (`48` builds total):
```bash
WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target wasm
python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target android
python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target macos
```

---

## 6. Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| `[UE59 AutoTrim] Capability 'X' was stripped at build time (0 B)` | Dynamic/DLC usage not statically visible | Run `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --pin X --save` |
| Exit `2`: `Both Config/AutoTrim.json and legacy Config/WebTreeShake.json exist` | Duplicate config files would silently conflict | Merge settings into `Config/AutoTrim.json` and delete `Config/WebTreeShake.json` |
| Exit `2`: `Unknown key '...' in AutoTrim.json` | Typo in config key | Fix the key per the `"Did you mean?"` suggestion (or validate against `Engine/Config/Schemas/AutoTrim.schema.json`) |
| Exit `4` from `--verify-cooked` | Cooked asset imports a `/Script/<Module>` missing from `AutoTrim.LinkedModules` / `bCompile*` / enabled plugins | Run the exact `--pin ... --save` command printed under `HOW TO FIX:` and rebuild |
| Exit `4` from `--status` | Generated `Auto<Platform>Minimal.json` is stale | Run the exact `--ubt-only --platform <Platform>` command printed |
| Android APK still has `android.permission.INTERNET` | Something pulled `NETWORKING` | Run `--explain NETWORKING` with `<Game.uproject>` to see exact provenance; remove dead dep or add `"NETWORKING"` to `ForceStrip` |
| Need immediate bypass across all platforms | Debugging suspected trim issue | Pass `-NoAutoTrim` to `BuildCookRun`, export `UE_DISABLE_AUTO_TRIM=1`, or set `"Enabled": false` |

---

## 7. Pre-Ship Completeness Checklist (For Both Humans & Coding Agents)

1. **Run `--doctor` and `--analyze-only` (or `--json` for agents) whenever you add a subsystem or plugin:**
   ```bash
   python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --doctor
   python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform Android --analyze-only
   ```
   Confirm:
   - Active `Config:` file is the one you expect (never duplicate `AutoTrim.json` + `WebTreeShake.json`).
   - No dynamically loaded / future remote-DLC capability is under `STRIPPED (0 B)`.
   - Every `Dynamic-Load Warns` site (`LoadObject`, `StaticLoadClass`, `FStreamableManager`, `FModuleManager::LoadModuleChecked`, `FSoftObjectPath`, `ConstructorHelpers`) either references local cooked assets (checked by `--verify-cooked`) OR has its remote-DLC capabilities pinned via `--pin <CAP> --save`.
2. **Use `RunUAT.sh BuildCookRun` for Shipping packaging:**
   - Pre-build auto-refreshes `Auto<Platform>Minimal.json` + fingerprint on content-only `.uasset` edits.
   - Post-cook auto-runs `--verify-cooked` against `AutoTrim.LinkedModules` + `AutoTrim.bCompile*` + enabled plugins in the Shipping `.target` receipt and fails with exit `4` before staging if anything verified is missing.
3. **Copy-Paste `Config/AutoTrim.json` Recipes:**
   - **Offline Single-Player Action (Zero Network, Zero `INTERNET` Permission):**
     `{ "Enabled": true, "Mode": "standalone", "ForceInclude": ["AUDIO"], "ForceStrip": ["NETWORKING"] }`
   - **Online Multiplayer / Live-Service Game with Remote DLC:**
     `{ "Enabled": true, "Mode": "standalone", "ForceInclude": ["NETWORKING", "AUDIO", "NIAGARA_VFX", "UI_UMG", "SEQUENCER"] }`
   - **Multi-Game In-App Shared Web Core (Cached Across Mini-Games):**
     `{ "Enabled": true, "Mode": "shared-core", "ForceInclude": ["AUDIO", "EMBED_BRIDGE"] }`
   - **Tier 1 Sub-100 KB Native/Web Showcase (`AllowTier1Nano` Explicit Opt-In):**
     `{ "Enabled": true, "Mode": "standalone", "AllowTier1Nano": true, "ForceInclude": ["SKINNING", "LOD_MANAGER", "SHADOWS", "EMBED_BRIDGE"] }`
