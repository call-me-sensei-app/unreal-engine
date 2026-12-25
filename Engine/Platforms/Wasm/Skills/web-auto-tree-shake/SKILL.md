---
name: web-auto-tree-shake
description: Run, configure, audit, or debug UE 5.9 build-time Tree-Growing (Tier 1 < 100 KB UnrealNano bundles for Web Wasm32, Native Android ARM64 .so/APK/.aar, macOS .dylib, iOS .a, Linux .so) and Tree-Shaking (Tier 2 full UE 5.9 C++ UBT Shipping builds via TargetRules.ApplyAutoTrimProfile() across Wasm, Android, iOS, Mac, Win64, Linux, and Quest 3). Use when building minimal web or native bundles, classifying Tier 1 vs Tier 2 builds, diagnosing stripped features, pinning dynamic/DLC capabilities or plugins via Config/AutoTrim.json, choosing standalone vs shared-core caching, or running post-cook soundness verification.
---

# UE 5.9 Cross-Platform Build-Time Tree-Growing & Tree-Shaking (Agent Skill)

Full reference guide: `docs/WEB_AUTO_TREE_SHAKING.md`.
Primary compiler tool: `Engine/Extras/AgentTools/ue59_auto_trim.py` (delegates to `Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py`).
JSON Schema: `Engine/Config/Schemas/AutoTrim.schema.json`.
UBT C# hook: `TargetRules.ApplyAutoTrimProfile()` (alias `ApplyAutoWebTrimProfile()`) in `Engine/Source/Programs/UnrealBuildTool/Configuration/Rules/TargetRules.Trim.cs`.

## 1. Decision Tree (Pick the Right Command First)

| Goal | Command / Action |
|---|---|
| Health check (Python, Angelo LLVM/NDK, EMSDK, duplicate configs, `Target.cs`, stale profiles) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --doctor --json` |
| Audit capabilities, active config, provenance & **Tier 1 vs Tier 2** (`< 0.3 s`) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform <Wasm\|Android\|IOS\|Mac\|Win64\|Linux> --analyze-only --json` |
| Check if generated `Auto<Platform>Minimal.json` profiles are stale (exits `4` if stale) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --status --json` |
| Pin / unpin a capability OR plugin safely (atomic, resolves conflicts, preserves comments!) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --pin <CAP\|plugin:Name> --save` |
| List all capabilities with honest Tier 1 & Tier 2 (UBT) effects / explain one | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py --list-capabilities` / `--explain <CAP>` |
| Preview exact Tier 2 profile diff (`--dry-run`) or refresh `Auto<Platform>Minimal.json` | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --ubt-only --platform <Plat> [--dry-run]` |
| Grow bare-minimum Tier 1 **Web (Wasm32)** bundle *(explicit opt-in; non-interactive by default!)* | `WASM_EMSDK_ROOT=<emsdk> python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --target wasm --allow-tier1-nano --out <dir>` *(or `--tier1-showcase`)* |
| Grow bare-minimum Tier 1 **Native Android ARM64** (`libue59_core.so`, zero WebView, zero `libc++_shared.so`) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --target android --allow-tier1-nano --out <dir>` *(or `--tier1-showcase`)* |
| Package Tier 1 Native Android dist into zero-WebView **16 KB-aligned APK** or drop-in **library-only `.aar`** | `Extras/UnrealNanoWeb/NativeHost/Android/build_native_apk.sh <dist_dir> <out.apk\|out.aar> [manifest_xml] [extra_assets_dir]` |
| Grow bare-minimum Tier 1 **Native macOS / iOS / Linux** (`libue59_core.{dylib,a,so}`) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --target <macos\|ios\|linux> --allow-tier1-nano --out <dir>` |
| **Post-cook soundness gate** *(runs automatically in `RunUAT.sh BuildCookRun`; exits `4` on missing module/plugin!)* | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --verify-cooked <CookedDir> --receipt <TargetOrJsonExport> [--json]` |
| Verify no `#ifdef` bitrot after editing `ue59_pbr_core.cpp` (**16 builds** per target, 48 total) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py --verify-matrix --target <wasm\|android\|macos>` |
| Bypass immediately across UAT + UBT + CLI (stock engine defaults, NO trimming) | Pass `-NoAutoTrim` to `BuildCookRun`, export `UE_DISABLE_AUTO_TRIM=1`, or set `"Enabled": false` |

## 2. Exit Codes & Override Contract

- **Exit codes:** `0` = OK, `1` = compiler/tool error, `2` = config/CLI error (unknown key, duplicate `AutoTrim.json` + `WebTreeShake.json`, unsafe `--out`), `3` = aborted during `--interactive`, `4` = soundness failure (`--verify-cooked`) or stale profile (`--status`).
- **Config file:** `<Project>/Config/AutoTrim.json` (legacy fallback: `Config/WebTreeShake.json` — having **both** fails fast with exit `2`). Run `--init` to scaffold, or `--pin <CAP|plugin:Name> --save` to update safely without stripping JSONC comments.
- **Precedence:** CLI flags > Env vars (`UE_DISABLE_AUTO_TRIM`, `UE_FORCE_AUTO_TRIM`, `UE_AUTO_TRIM_MODE` + legacy `UE_*_WEB_TREE_SHAKE*`) > `Config/AutoTrim.json` > Static 5-layer analysis.
- **Capabilities (18 total):**
  - Core `#ifdef` gates (`ue59_core.{wasm,so,dylib,a}`): `SKINNING`, `LOD_MANAGER`, `SHADOWS`, `PLANAR_REFL`, `BLOOM`, `EMBED_BRIDGE` *(Note: `LOD_MANAGER`, `SHADOWS`, `PLANAR_REFL`, `BLOOM` are Tier 1 only — no Tier 2 UBT effect!)*
  - Opt-in side-modules: `CHAOS_PHYSICS` *(Tier 1 only; use `ForceIncludePlugins` for `ChaosVehiclesPlugin`/`Fracture` in Tier 2)*, `NIAGARA_VFX`, `NETWORKING` *(gates `android.permission.INTERNET`)*, `AUDIO`, `SECONDARY_MOTION`
  - Tier 2 UBT gates: `UI_UMG`, `SEQUENCER`, `NAVMESH`, `LANDSCAPE` *(escalation signal only)*, `MEDIA`, `VR_XR`, `I18N_ICU`
- **Arbitrary plugins:** Use `ForceIncludePlugins` / `ForceStripPlugins` (via `--pin plugin:<PluginName> --save`) for plugins without a dedicated capability key (e.g. `ProceduralMeshComponent`, `CableComponent`, `ControlRig`).

## 3. Non-Negotiable Rules for Coding Agents

1. **Always start with `--doctor` and `--analyze-only --json`** to inspect the active config file, `Tier`, `STRIPPED (0 B)`, `Required Plugins`, and `Dynamic-Load Warns` before changing anything.
2. **Use `--pin <CAP|plugin:Name> --save` / `--unpin` instead of hand-editing JSON:** Preserves JSONC comments, removes `ForceStrip` conflicts atomically, and validates names up front (exit `2` on typos).
3. **Never pass `--interactive` from automated agent turns:** The CLI is non-interactive by default (safe in pseudo-TTYs); `--interactive` is strictly for human developers wanting a numbered review prompt (exits `3` on abort).
4. **Never silently strip dynamic/DLC features — report stripped capabilities to the user:** Whenever `Dynamic-Load Warns` (`LoadObject`, `StaticLoadClass`, `FStreamableManager`, `FModuleManager::LoadModuleChecked`, `FSoftObjectPath`, `ConstructorHelpers`) appear or the user mentions remote DLC, confirm which capabilities/plugins to pin via `--pin ... --save`.
5. **Prefer `RunUAT.sh BuildCookRun` for Shipping packaging:** Automatically runs pre-build `--ubt-only` refresh (`-NoAutoTrimRefresh` skips only refresh) and post-cook `--verify-cooked` (`-NoVerifyAutoTrim` skips only gate; `-NoAutoTrim` disables ALL trimming in both UAT & UBT!). Be honest about Zen IoStore coverage reported by `--verify-cooked` (never claim `100%` if `/Engine` or plugin packages remain inside Zen containers).
6. **Respect `--out` safety:** `--out` refuses ancestors, project subfolders (`Saved`, `Source`, `Content`, etc.), and non-empty directories without `.ue59_auto_trim_bundle`. Preview with `--dry-run` first when unsure.
7. **Always run `--verify-matrix --target <wasm|android|macos>` (`16` builds/target, `48` total) after editing `ue59_pbr_core.cpp`**, and run GPU smoke checks (`Chrome WebGL2` / `NativeHost/Mac/ue59_mac_smoke.mm`).
8. **Verify offline & zero-bloat guarantees:** When `NETWORKING` is `STRIPPED`, verify `aapt dump permissions <apk>` prints zero permissions, `zipalign -c -P 16 -v 4 <apk>` passes, `.aar` `NanoBridge` auto-loads native `.so`s without `MainActivity`, Wasm side-modules have `0` imports, iOS `.a` is real ARM64 Mach-O, and Android `.so`s have zero `libc++_shared.so`.
9. **Follow the fork toolchain rule (`AGENTS.md`):** Use `WASM_EMSDK_ROOT` for Wasm and `call-me-sensei-app/compiler-toolchain` (Angelo Clang 24 + LLD / Angelo Android NDK overlay) for every native C++ build.
