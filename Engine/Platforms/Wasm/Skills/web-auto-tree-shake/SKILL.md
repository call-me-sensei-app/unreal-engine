---
name: web-auto-tree-shake
description: Run, configure, audit, or debug UE 5.9 build-time Auto-Trim and modular opt-in Engine/Renderer/Shader/UHT pruning (100% real Engine/Source/ UE 5.9 C++ UBT Shipping builds via TargetRules.ApplyAutoTrimProfile() across Wasm, Android, iOS, Mac, Win64, Linux, and Quest 3). Use when auditing capabilities, refreshing Auto<Platform>Minimal.json profiles, pinning dynamic/DLC capabilities or plugins via Config/AutoTrim.json, generating cooked-asset UHTTypeDenyList files, or running post-cook/post-stage soundness verification.
---

# UE 5.9 Cross-Platform Auto-Trim & Modular Engine Compiler (Agent Skill)

Full reference guide: `docs/WEB_AUTO_TREE_SHAKING.md`.
Primary analyzer & verifier tool: `Engine/Extras/AgentTools/ue59_auto_trim.py`.
JSON Schema: `Engine/Config/Schemas/AutoTrim.schema.json`.
UBT C# hook: `TargetRules.ApplyAutoTrimProfile()` (alias `ApplyAutoWebTrimProfile()`) in `Engine/Source/Programs/UnrealBuildTool/Configuration/Rules/TargetRules.Trim.cs`.

## 1. Decision Tree (Pick the Right Command First)

| Goal | Command / Action |
|---|---|
| Health check (Python, Angelo LLVM/NDK, EMSDK, duplicate configs, `Target.cs`, stale profiles) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --doctor --json` |
| Audit capabilities, active config, provenance & required plugins (`< 0.3 s`) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform <Wasm\|Android\|IOS\|Mac\|Win64\|Linux> --analyze-only --json` |
| Check if generated `Auto<Platform>Minimal.json` profiles are stale (exits `4` if stale) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --status --json` |
| Pin / unpin a capability OR plugin safely (atomic, resolves conflicts, preserves comments) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --pin <CAP\|plugin:Name> --save` |
| List all capabilities with their exact UBT effects / explain one | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py --list-capabilities` / `--explain <CAP>` |
| Preview exact profile diff (`--dry-run`) or refresh `Auto<Platform>Minimal.json` (add `--build-as-library` for UEAL) | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --ubt-only --platform <Plat> [--build-as-library] [--dry-run]` |
| Generate safe project + cooked-asset `UHTTypeDenyList` pruning unreferenced Engine leaf UCLASSes | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --generate-uht-denylist <Out.txt> [--cooked <CookedDir>] [--platform <Plat>]` |
| **Post-cook soundness gate** *(runs automatically in `RunUAT.sh BuildCookRun`; exits `4` on missing module/plugin)* | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --verify-cooked <CookedDir> --receipt <TargetOrJsonExport> [--json]` |
| **Post-stage container verification** *(runs automatically in `RunUAT.sh BuildCookRun` to enforce fail-closed Oodle-strip Zlib contracts)* | `python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --verify-staged <StagedDir> --receipt <TargetOrJsonExport> [--json]` |
| Bypass immediately across UAT + UBT + CLI (stock engine defaults, NO trimming) | Pass `-NoAutoTrim` to `BuildCookRun`, export `UE_DISABLE_AUTO_TRIM=1`, or set `"Enabled": false` |

## 2. Exit Codes & Override Contract

- **Exit codes:** `0` = OK, `1` = tool/I/O error, `2` = config/CLI error (unknown key, duplicate `AutoTrim.json` + `WebTreeShake.json`), `3` = aborted during `--interactive`, `4` = soundness failure (`--verify-cooked` / `--verify-staged`) or stale profile (`--status`).
- **Config file:** `<Project>/Config/AutoTrim.json` (legacy fallback: `Config/WebTreeShake.json` — having **both** fails fast with exit `2`). Run `--init` to scaffold, or `--pin <CAP|plugin:Name> --save` to update safely without stripping JSONC comments.
- **Precedence:** CLI flags > Env vars (`UE_DISABLE_AUTO_TRIM`, `UE_FORCE_AUTO_TRIM`, `UE_AUTO_TRIM_MODE` + legacy `UE_*_WEB_TREE_SHAKE*`) > `Config/AutoTrim.json` > Static 5-layer analysis.
- **Capabilities:** Covers all 37 Engine, Renderer, Post-Process, Physics, Audio, Networking, UI, and Plugin capabilities (run `--list-capabilities` for the exact table and UBT switch mappings).
- **Arbitrary plugins:** Use `ForceIncludePlugins` / `ForceStripPlugins` (via `--pin plugin:<PluginName> --save`) for plugins without a dedicated capability key (e.g. `ProceduralMeshComponent`, `CableComponent`, `ControlRig`).

## 3. Non-Negotiable Rules for Coding Agents

1. **Always start with `--doctor` and `--analyze-only --json`** to inspect the active config file, `STRIPPED (0 B)` capabilities, `Required Plugins`, and `Dynamic-Load Warns` before changing anything.
2. **Use `--pin <CAP|plugin:Name> --save` / `--unpin` instead of hand-editing JSON:** Preserves JSONC comments, removes `ForceStrip` conflicts atomically, and validates names up front (exit `2` on typos).
3. **Never pass `--interactive` from automated agent turns:** The CLI is non-interactive by default (safe in pseudo-TTYs); `--interactive` is strictly for human developers wanting a numbered review prompt (exits `3` on abort).
4. **Never silently strip dynamic/DLC features — report stripped capabilities to the user:** Whenever `Dynamic-Load Warns` (`LoadObject`, `StaticLoadClass`, `FStreamableManager`, `FModuleManager::LoadModuleChecked`, `FSoftObjectPath`, `ConstructorHelpers`) appear or the user mentions remote DLC, confirm which capabilities/plugins to pin via `--pin ... --save`.
5. **Prefer `RunUAT.sh BuildCookRun` for Shipping packaging:** Automatically runs pre-build `--ubt-only` refresh (`-NoAutoTrimRefresh` skips only refresh), post-cook `--verify-cooked`, and post-stage `--verify-staged` (`-NoVerifyAutoTrim` skips verification; `-NoAutoTrim` disables ALL trimming in both UAT & UBT).
6. **Follow the fork toolchain rule (`AGENTS.md`):** Use `WASM_EMSDK_ROOT` for Wasm and `call-me-sensei-app/compiler-toolchain` (Angelo Clang 24 + LLD / Angelo Android NDK overlay) for every native C++ build.
