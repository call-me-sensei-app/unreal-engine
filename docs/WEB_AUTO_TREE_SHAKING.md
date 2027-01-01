# UE 5.9 Cross-Platform Build-Time Auto-Trim & Modular Engine Guide

> **TL;DR:** One consistent build-time analyzer and modular opt-in UBT architecture across **Web (Wasm64→32)**, **Android ARM64**, **iOS ARM64**, **macOS**, **Windows**, **Linux**, and **Meta Quest 3** — **100% real `Engine/Source/` Unreal Engine 5.9 C++**.
> - **Automatic Static Analysis (`Engine/Extras/AgentTools/ue59_auto_trim.py`):** Point it at any `.uproject` and in `< 0.3 s` it inspects `.uproject`, `*.Build.cs` (including recursive C# platform/plugin graphs), `Config/**/*.ini`, `Source/`, `Plugins/`, and binary `.uasset`/`.umap` files to generate `<Project>/Config/TrimProfiles/Auto<Platform>Minimal.json` (`AutoWebMinimal.json`, `AutoAndroidMinimal.json`, `AutoIOSMinimal.json`, `AutoMacMinimal.json`, `AutoWin64Minimal.json`, `AutoLinuxMinimal.json`) via **`TargetRules.ApplyAutoTrimProfile()`**.
> - **Modular Opt-In Subsystems (`v1.7.0 → v1.9.0`, all default `true`):** Compile out unused Engine, Renderer, Post-Process, Physics, Audio, Networking, Oodle, and UHT reflection classes cleanly per project — including real **Software Lumen GI without Nanite, VSM, VT, Hair, MegaLights, or Substrate**, 23-bit SM5 global shader pruning (`r.Shaders.DisabledFeatureMask`), and automated cooked-asset `UHTTypeDenyList` generation (`--generate-uht-denylist`).
> - **Fail-Closed Verification:** `RunUAT.sh BuildCookRun` enforces `--verify-cooked` (checking cooked `/Script/<Module>` imports against `AutoTrim.LinkedModules` + `AutoTrim.bCompile*` in the Shipping `.target` receipt) and `--verify-staged` (checking `.utoc`/`.pak` compression contracts when `bStripOodleData=true`).
> - **100% Developer Control:** Identical override contract across every platform via `<Project>/Config/AutoTrim.json` (legacy fallback `Config/WebTreeShake.json` — having **both** files fails fast with exit `2`), JSON Schema at [`Engine/Config/Schemas/AutoTrim.schema.json`](../Engine/Config/Schemas/AutoTrim.schema.json), CLI commands (`--doctor`, `--status`, `--init`, `--pin`, `--unpin`, `--dry-run`, `--json`), and `-NoAutoTrim` / `UE_DISABLE_AUTO_TRIM=1` escape hatches.
>
> *Unreal Engine source code and assets remain governed by `LICENSE.txt` (Unreal Engine EULA).*

---

## 1. Cross-Platform Architecture (100% Real `Engine/Source/` UE 5.9)

Every platform shares the exact same static project analyzer and verifier: [`Engine/Extras/AgentTools/ue59_auto_trim.py`](../Engine/Extras/AgentTools/ue59_auto_trim.py).

| Platform | Generated Profile & Reusable Opt-In Profiles | Highlights |
|---|---|---|
| **Web (`Wasm`)** | `AutoWebMinimal.json` (`WebLowSpecAndroid`) · Reusable `WebLumenOptIn.json` | Single dual-RHI `.wasm` (`WebGPURHI` + `WebGL2RHI`), 23-bit SM5 shader pruning (`1.12 MiB` Br-11 Lumen shaders), Zlib WGSL packing, lazy positional shader reads, single-threaded default (`3` workers) |
| **Android (`Android`)** | `AutoAndroidMinimal.json` (`AndroidLowSpec2021` / `MobileHighEnd` / `OpenWorldStylizedMobile` / `MetaQuest3`) · Reusable `NativeLumenOptIn.json` | Angelo Clang 24 + `ld.lld` ThinLTO `-Oz`, cross-platform `bStripOodleData` (Zlib), `bCompileChaosCollision=false`, `-BuildAsLibrary` UEAL `.aar` support (omits unused `INTERNET` / `MODIFY_AUDIO_SETTINGS` permissions in Shipping AARs) |
| **iOS (`IOS`)** | `AutoIOSMinimal.json` (`MobileHighEnd`) · Reusable `NativeLumenOptIn.json` | ThinLTO `-Oz`, `-BuildAsLibrary` UEAL `.xcframework` support (clears `bNoStaticDestructors` on framework targets, skips `mute.caf` when `bCompileAudio=false`, preserves transitive plugins & ICU) |
| **macOS (`Mac`)** | `AutoMacMinimal.json` (`DesktopMinimal`) · Reusable `NativeLumenOptIn.json` | `bCompileMobileRenderer=false` on desktop Lumen, `bStripOodleData`, `bIdenticalCodeFolding`, ThinLTO, `MobileColdFiles.txt`, prunes unused `AvfMedia`/`AppleMoviePlayer` & opt-in Engine/Renderer switches |
| **Windows / Linux (`Win64` / `Linux`)** | `AutoWin64Minimal.json` / `AutoLinuxMinimal.json` (`DesktopMinimal`) · Reusable `NativeLumenOptIn.json` | `ISPCTargetsX64` trimmed to `["avx2","sse4"]`, ICF/cold-files, Angelo Clang 24 + LLD ThinLTO + `bStripOodleData` on Linux (`Win64` keeps `bStripOodleData=false` for DXIL canonical tables) |

---

## 2. Quick Start & CLI Workflow (Humans & Coding Agents)

### Everyday Commands
```bash
# 0. Environment & project health check (Python, Angelo LLVM/NDK, EMSDK, duplicate configs, Target.cs hook, stale profiles):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --doctor

# 1. Inspect detected capabilities, active config, provenance & required plugins (< 0.3 s; add --json for agents):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --platform Android --analyze-only

# 2. Check if generated Auto<Platform>Minimal.json profiles are fresh (exits 4 if stale):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --status

# 3. Preview exact profile diff without writing (--dry-run), or refresh:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --ubt-only --platform Android --dry-run
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --ubt-only --platform Android

# 4. Safely pin/unpin a capability OR plugin (atomic, resolves ForceStrip conflicts, preserves JSONC comments):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --pin AUDIO,NIAGARA_VFX --save
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --pin plugin:ProceduralMeshComponent --save
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --unpin AUDIO --save

# 5. Generate a safe project + cooked-asset UHTTypeDenyList pruning unreferenced Engine leaf UCLASSes:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject \
  --generate-uht-denylist LowSpecBench/Config/TrimProfiles/LowSpecBenchAutoDenyTypes.txt \
  --cooked LowSpecBench/Saved/Cooked/Wasm --platform Wasm

# 6. Post-Cook & Post-Stage Soundness Gates (run automatically in RunUAT.sh BuildCookRun; exit 4 on mismatch):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject \
  --verify-cooked LowSpecBench/Saved/Cooked/Android_ASTC \
  --receipt LowSpecBench/Binaries/Android/LowSpecBench-Android-Shipping.target
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject \
  --verify-staged LowSpecBench/Saved/StagedBuilds/Wasm \
  --receipt LowSpecBench/Binaries/Wasm/LowSpecBench-Wasm-Shipping.target

# 7. List all capabilities or explain one capability, or scaffold a new Config/AutoTrim.json:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py --list-capabilities
python3 Engine/Extras/AgentTools/ue59_auto_trim.py LowSpecBench/LowSpecBench.uproject --explain AUDIO
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --init
```

### Exit Codes (Consistent Across CLI, UBT & UAT)
| Code | Meaning |
|---|---|
| `0` | Success |
| `1` | Tool / I/O failure |
| `2` | Configuration or CLI validation error (unknown config key, duplicate `AutoTrim.json` + `WebTreeShake.json`, conflicting pins) |
| `3` | Aborted / declined by developer during `--interactive` review |
| `4` | Post-cook / post-stage soundness gate failure (`--verify-cooked` / `--verify-staged`) or stale profile (`--status` / `--check`) |

### Single-Line UBT Integration (All Platforms)
In your game's `Source/<Game>.Target.cs` (see [`LowSpecBench/Source/LowSpecBench.Target.cs`](../LowSpecBench/Source/LowSpecBench.Target.cs)):
```csharp
ApplyAutoTrimProfile();
```
*(Or pass an explicit base profile, e.g. `ApplyAutoTrimProfile("MetaQuest3");`. The legacy `ApplyAutoWebTrimProfile("WebLowSpecAndroid")` remains supported as a direct alias.)*

What `ApplyAutoTrimProfile()` does automatically on **Wasm, Android, iOS, Mac, Win64, and Linux**:
- **Default Base Profile by Platform:** `Wasm → WebLowSpecAndroid`, `Android → AndroidLowSpec2021`, `IOS → MobileHighEnd`, `Mac/Win64/Linux → DesktopMinimal` (overrideable per platform in `Config/AutoTrim.json -> BaseProfiles`).
- **In `Development` / `DebugGame`:** Reuses `Auto<Platform>Minimal.json` when fresh (fast incremental Dev/Shipping parity); automatically refreshes whenever `.uproject`, `Config/AutoTrim.json`, `Config/**/*.ini`, or `ue59_auto_trim.py` change.
- **In `Shipping`:** Runs `Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --ubt-only --non-interactive --platform <Platform> --base-profile <BaseProfile>` (`< 0.3 s`) using UE's bundled Python (`EnginePythonLocation.GetHostInterpreter()`), writes `Saved/AutoTrim/<AutoProfile>.fingerprint`, rewrites `Auto<Platform>Minimal.json` **only when contents differ** (preserving UBT's makefile/PCH cache), and emits `AutoTrim.LinkedModules` + all `AutoTrim.bCompile*` / `bStripOodleData` flags into the `.target` receipt's `AdditionalProperties`. **Fail-closed:** timeouts, crashes, missing analyzer, duplicate config files, or invalid configs throw a UBT `BuildException`.
- **True Bypass:** `-NoAutoTrim` (UAT), `UE_DISABLE_AUTO_TRIM=1`, `"Enabled": false`, or `"Mode": "off"` disable **all** auto-trimming cleanly across BOTH UAT and UBT (stock engine defaults active).
- **Automatic `RunUAT.sh BuildCookRun` Safety Gates:**
  1. **Pre-Build Content Refresh:** Refreshes `Auto<Platform>Minimal.json` + fingerprint before compilation so content-only `.uasset`/`.umap` additions invalidate stale UBT makefiles. *(Skip with `-NoAutoTrimRefresh`.)*
  2. **Post-Cook Soundness Gate:** Runs `--verify-cooked` against the Shipping `.target` receipt before staging. *(Skip with `-NoVerifyAutoTrim`.)*
  3. **Post-Stage Container Gate:** Runs `--verify-staged` after `CopyBuildToStagingDirectory` to enforce fail-closed container compression contracts (e.g. zero Oodle blocks when `bStripOodleData=true`).

---

## 3. Full Developer Control & Override Precedence

Precedence (highest → lowest):
1. **CLI flags:** `--platform`, `--mode`, `--pin`, `--unpin`, `--force-include`, `--force-strip`, `--base-profile`
2. **Environment variables:**
   - `UE_DISABLE_AUTO_TRIM=1` (alias `UE_DISABLE_WEB_TREE_SHAKE=1`) — instant global bypass across UAT + UBT + CLI
   - `UE_FORCE_AUTO_TRIM=1` (alias `UE_FORCE_WEB_TREE_SHAKE=1`) — force UBT re-analysis in `Development` / `DebugGame` builds too
   - `UE_AUTO_TRIM_MODE=standalone|off` (alias `UE_WEB_TREE_SHAKE_MODE`) — override mode in CI/scripts
3. **Project config file:** `<Project>/Config/AutoTrim.json` *(legacy fallback: `<Project>/Config/WebTreeShake.json` — having **both** files fails fast with exit `2`; JSONC comments & trailing commas supported; unknown keys fail fast with exit `2` and `"Did you mean?"` hints)*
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
| `Mode` | `"standalone"` / `"off"` | `"standalone"` enables per-project AutoTrim; `"off"` disables all trimming |
| `ForceInclude` | Array of capability names | **Pin capabilities ON** even if invisible to static analysis (DLC, runtime `LoadObject`). Unknown keys fail fast with exit `2`. |
| `ForceStrip` | Array of capability names | **Force capabilities OFF (`0 B`)** even if referenced in dead/test code — removes owning plugins from `EnablePlugins` and emits `DisablePlugins`. |
| `ForceIncludePlugins` | Array of plugin names | **Pin exact Engine/Project plugins ON** (with transitive runtime deps) when no dedicated capability key exists (e.g. `"ProceduralMeshComponent"`, `"CableComponent"`, `"ControlRig"`). |
| `ForceStripPlugins` | Array of plugin names | **Force exact plugins OFF** via `DisablePlugins`. |
| `DevModeTreeShake` | `false` (default) / `true` | Keep `false` for fast incremental Dev compiles; Shipping always re-analyzes. |
| `BaseProfiles` | Map of platform → TrimProfile name | Per-platform base profile under `<Project>/Config/TrimProfiles/` or `Engine/Config/TrimProfiles/` (`TrackABaseProfile` remains supported for Wasm). |

---

## 4. Capabilities & Opt-In Engine Switches

Run `python3 Engine/Extras/AgentTools/ue59_auto_trim.py --list-capabilities` (or `--explain <CAP>`) for the live 43-capability table and exact UBT flag mappings, including:
- **Core Subsystems:** `SKINNING` (`ACLPlugin`), `EMBED_BRIDGE` (`UnrealEmbed`), `NIAGARA_VFX`, `NETWORKING` (`bCompileNetworking` + `bCompileIris` + `OnlineSubsystem`), `AUDIO` (`bCompileAudio` + `bCompileAudioMixer`), `SECONDARY_MOTION` (`ChaosCloth`), `UI_UMG` (`bCompileUMG` + `bCompileFreeType` + `bCompileHarfBuzz`), `SEQUENCER` (`bCompileSequencer`), `CINEMATIC_CAMERA` (`bCompileCinematicCamera`), `NAVMESH` (`bCompileRecast`), `LANDSCAPE` (`bCompileLandscape`), `MEDIA` (`bCompileMedia`), `VR_XR` (`bCompileVR`), `I18N_ICU` (`bCompileICU`), `ANIM_GRAPH_RUNTIME` (`bCompileAnimGraphRuntime`), `PNG_CODEC` (`bCompilePNG`), `TYPED_ELEMENTS` (`bCompileTypedElements`), `PHYSICS_SIMULATION` (`bCompilePhysicsSimulation`).
- **Open-World, Crowd & Stylized World Subsystems:** `FAST_GEO_STREAMING` (`FastGeoStreaming`), `GAUSSIAN_SPLAT` (`GaussianSplat` ES3.1+), `MASS_CROWD` (`MassGameplay` + `MassCrowd` + `MassAI` + `ZoneGraph`/`StateTree` transitive deps), `MOVER` (`Mover` + `ChaosMover`), `DAY_SEQUENCE` (`DaySequence`, automatically preserves `SEQUENCER`/`UI_UMG`/`ANIM_GRAPH_RUNTIME`), `DYNAMIC_WIND` (`DynamicWind`). Also detects `r.Mobile.Lumen=True` (UE6 Mobile Deferred Lumen GI) in INI/DeviceProfiles.
- **Opt-In Desktop Renderer & Post-Process Subsystems:** `NANITE`, `VIRTUAL_SHADOW_MAPS`, `VIRTUAL_TEXTURING`, `HAIR_STRANDS`, `MEGALIGHTS`, `SUBSTRATE`, `HETEROGENEOUS_VOLUMES`, `LENS_FLARE`, `MOTION_BLUR`, `DEPTH_OF_FIELD`, `VOLUMETRIC_CLOUDS`, `VOLUMETRIC_FOG`, `SKY_ATMOSPHERE`, `PLANAR_REFL`, `SSR`.
- **Additional TargetRules Opt-In Controls (`v1.9`):** `bCompileMobileRenderer`, `bStripOodleData`, `bCompileChaosCollision`, `bCompileChaosVisualDebuggerSupport`, `UHTTypeDenyListFile`, `UHTTypePreserveListFile`, and `r.Shaders.DisabledFeatureMask` (23-bit SM5 global shader mask).

> **Need a plugin without a dedicated capability key (e.g. `ProceduralMeshComponent`, `CableComponent`, `ControlRig`, `CommonUI`)?** Static analysis automatically preserves plugins referenced in `.uproject`, `*.Build.cs`, `Config/**/*.ini`, and `.uasset`/`.umap` files. To pin one explicitly for dynamic/DLC use, run `--pin plugin:<PluginName> --save`.

---

## 5. Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| Exit `2`: `Both Config/AutoTrim.json and legacy Config/WebTreeShake.json exist` | Duplicate config files would silently conflict | Merge settings into `Config/AutoTrim.json` and delete `Config/WebTreeShake.json` |
| Exit `2`: `Unknown key '...' in AutoTrim.json` | Typo in config key | Fix the key per the `"Did you mean?"` suggestion (or validate against `Engine/Config/Schemas/AutoTrim.schema.json`) |
| Exit `4` from `--verify-cooked` | Cooked asset imports a `/Script/<Module>` missing from `AutoTrim.LinkedModules` / `bCompile*` / enabled plugins | Run the exact `--pin ... --save` command printed under `HOW TO FIX:` and rebuild |
| Exit `4` from `--verify-staged` | Staged `.utoc`/`.pak` contains Oodle-compressed blocks while `bStripOodleData=true` | Set `PackageCompressionFormat=Zlib` (or disable `bStripOodleData`) and re-cook/stage |
| Exit `4` from `--status` | Generated `Auto<Platform>Minimal.json` is stale | Run the exact `--ubt-only --platform <Platform>` command printed |
| Need immediate bypass across all platforms | Debugging suspected trim issue | Pass `-NoAutoTrim` to `BuildCookRun`, export `UE_DISABLE_AUTO_TRIM=1`, or set `"Enabled": false` |
