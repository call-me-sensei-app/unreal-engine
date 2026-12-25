---
name: unreal-agent-editor
description: Launch, configure, and drive the lightweight single-viewport -AgentEditor mode in Unreal Engine 5.9 (CLI + live GPU renderer + in-window PIE/SIE + opt-in MCP). Use when a coding agent or developer needs accurate rendered frames, scene inspection/editing, or playable PIE/SIE without loading the full Unreal Editor UI chrome or 300+ unused engine plugins, or when choosing which optional plugins/presets to enable.
---

# Lightweight AgentEditor Mode (`-AgentEditor`)

`-AgentEditor` (or launching the standalone `AgentEditor` binary, or setting `UE_AGENT_EDITOR=1` for an interactive editor launch) runs Unreal Engine 5.9 with only the **renderer, single chromeless viewport (with in-window PIE/SIE), and opt-in JSON-RPC 2.0 CLI / MCP** — suppressing `SLevelEditor` UI chrome (Content Browser, Details, Outliner, Toolbar, Status Bar, HomeScreen/CEF3), skipping `UBT ValidatePlatforms` / UncontrolledChangelists / UnrealTraceServer, throttling idle Edit Mode ticks (`15 Hz`, uncapping automatically during shader/asset compilation, PIE/SIE, CLI work, or connected streaming peers), and disabling ~300 unused default Engine plugins.

*(Note: Suppressing `SLevelEditor` UI chrome prevents Slate editor panels from being created, though some core engine modules such as `LevelEditor` or `PropertyEditor` may still be loaded transitively by plugins if referenced.)*

**Rule for coding agents:**
1. **Always build with [`call-me-sensei-app/compiler-toolchain`](https://github.com/call-me-sensei-app/compiler-toolchain)** (`~/.compiler-toolchain/llvm` auto-detected by UBT, or `COMPILER_TOOLCHAIN_LLVM_DIR`; see Section 5 and `docs/COMPILER_TOOLCHAIN.md`). Verify UBT logs `Using Angelo compiler-toolchain ...` and use `UE_REQUIRE_COMPILER_TOOLCHAIN=1` in CI.
2. Start with the lean default and **only enable the exact preset or plugin your task needs.** Disabled plugins are *not* loaded lazily at runtime — if a map/asset needs an Engine plugin that is not listed in `.uproject`, enable only that plugin or preset at launch. Pass `-AgentEditorCLI` (or `-AgentEditorScript=`) whenever driving the editor over JSON-RPC.

---

## 1. Choosing the Right Mode

| Goal | Recommended launch flags | Typical footprint (Mac arm64, `LowSpecBench`) |
| --- | --- | --- |
| Pure static-mesh / lighting / material render check (no skeletal anims) | `-AgentEditor -AgentEditorPreset=static -RenderOffScreen -NoSound -AgentEditorCLI` | **3 plugins**, ~2.1–2.2 GB RSS, ~8–11s warm boot |
| Default scene inspection, actor editing, viewport capture, PIE/SIE | `-AgentEditor -RenderOffScreen -NoSound -AgentEditorCLI` | **11 plugins**, ~2.2 GB RSS, ~10–12s warm boot |
| Low-RAM / high-density cloud session (`384 MB` tex pool + exact RT sizing, **100% visual parity**) | `-AgentEditor -AgentEditorLowMem -RenderOffScreen -NoSound -AgentEditorCLI` | Tighter VRAM/RT pool + deferred allocator trim on map/PIE |
| Maximum GPU savings (trades visual parity: `1024` CSM shadows, no Lumen reflections) | `-AgentEditor -AgentEditorLowMem -AgentEditorLowQuality -RenderOffScreen -NoSound -AgentEditorCLI` | Lowest GPU/VRAM cost for rapid layout/gameplay checks |
| Interactive agent session with lean MCP (`ModelContextProtocol` + `SceneCaptureToolset` + `FileSystemToolset`) | `-AgentEditor -RenderOffScreen -NoSound -ModelContextProtocolPort=38921` | **19 plugins**, ~2.2 GB RSS, ~9–10s warm boot |
| Playable local preview window (visible GPU window for human + agent) | `-AgentEditor -ResX=1280 -ResY=720 -AgentEditorCLI` *(omit `-RenderOffScreen`)* | 1 bare resizable window, full PIE input |
| Standalone trimmed `AgentEditor` binary (auto-enables `-AgentEditor`) | `Engine/Binaries/<Platform>/AgentEditor MyProject.uproject -RenderOffScreen -AgentEditorCLI` | Built via `AgentEditor.Target.cs` (no `UnrealEditor` handoff) |
| Remote thin-client WebRTC + HTTP gateway (server GPU -> browser) | `python3 Engine/Extras/AgentTools/AgentEditorServer/agent_editor_gateway.py --binary ... --project ...` | Authenticated browser viewer + WebRTC/PNG + PIE play + peer-aware idle scaling |
| Blueprint/Material/Interchange MCP tools (`EditorToolset`) | `-AgentEditor -RenderOffScreen -ModelContextProtocolPort=38921 -AgentEditorPreset=full-mcp` | ~61 plugins (+Interchange/Niagara/HairStrands/Modeling) |
| Non-visual commandlet / cook / Python batch with zero rendering | See `unreal-headless-run` (`-AgentMode -nullrhi`) | Fastest when no GPU frames are needed |

---

## 2. Pick-and-Choose Plugin & Subsystem Options

Normal project-plugin enablement rules are preserved: plugins enabled in `<Project>.uproject` (`"Plugins"`) and compatible `<Project>/Plugins/` follow standard UE plugin rules. The options below control Engine plugins and editor subsystems:

### Named Presets (`-AgentEditorPreset=<comma-list>`)

Combine freely, e.g. `-AgentEditorPreset=vfx,audio` or `-AgentEditorPreset=static,mcp`:

| Preset | Engine plugins enabled / disabled | Use when your task involves… |
| --- | --- | --- |
| `minimal` *(default)* | `EnhancedInput`, `ACLPlugin`, `AnimationData`, `ExampleDeviceProfileSelector` | General maps, characters/animations, PIE/SIE |
| `static` | Disables `AnimationData` (drops `ControlRig`/`RigVM`/`PythonScriptPlugin`/`GameplayInsights`) | Pure static-mesh / lighting / shader scenes (no `UAnimSequence`) |
| `mcp` | `ModelContextProtocol`, `ToolsetRegistry`, `SceneCaptureToolset`, `FileSystemToolset` | Live HTTP MCP server (`/mcp`) without heavy `EditorToolset` bloat (auto-enabled by `-ModelContextProtocolPort=<N>` or `-AgentEditorEnableMCP`) |
| `full-mcp` | `mcp` + `EditorToolset` *(also standalone `-AgentEditorFullMCP`)* | MCP tools that edit Blueprints, Materials, or Interchange assets (~44 extra transitive plugins) |
| `vfx` *(alias `niagara`)* | `Niagara` | Levels containing Niagara particle systems |
| `audio` *(alias `metasound`)* | `Metasound`, `AudioSynesthesia` | MetaSounds or audio analysis (omit `-NoSound` if testing audio output) |
| `python` | `PythonScriptPlugin`, `EditorScriptingUtilities` | Running editor Python scripts without enabling MCP |
| `import` *(alias `interchange`)* | `Interchange`, `InterchangeEditor` | Importing GLTF/FBX/USD/textures via Interchange |
| `sequencer` | `LevelSequenceEditor`, `SequencerScripting`, `MovieRenderPipeline` | Cinematics, Level Sequences, or Movie Render Queue |
| `pcg` | `PCG` | Procedural Content Generation graphs |
| `streaming` *(alias `pixelstreaming`)* | `PixelStreaming2` | WebRTC streaming to remote browser thin clients (auto-starts composited stream) |
| `modeling` | `ModelingToolsEditorMode`, `MeshModelingToolset` | Procedural/mesh modeling operations |
| `cloth` | `ChaosCloth`, `ChaosClothEditor` | Chaos Cloth simulation assets |
| `gameplay-abilities` *(alias `gas`)* | `GameplayAbilities` | GAS attributes, abilities, and gameplay effects |
| `water` | `Water` | UE Water bodies / rivers / oceans |

### Fine-Grained CLI & INI Flags

| Flag / INI Key | Effect |
| --- | --- |
| `-AgentEditorPlugins=Foo,Bar` | Enable specific `.uplugin` names on top of the allowlist/presets |
| `-AgentEditorDisablePlugins=Foo,Bar` | Explicitly disable specific `.uplugin` names (allowlist, project, or transitive plugins) |
| `-AgentEditorAllPlugins` | Disable plugin culling and load all 300+ default Engine plugins (keeps chromeless single-viewport UI) |
| `-AgentEditorIncludeTestModules` | Also load `*Tests` modules inside Engine plugins (project `*Tests` modules are always kept) |
| `-AgentEditorAllTargetPlatforms` | Load all cross-platform TargetPlatform/ShaderFormat modules and allow `UBT ValidatePlatforms` |
| `-AgentEditorHostTargetPlatformOnly` | Restrict TargetPlatforms strictly to the running host (default loads host + mobile preview platforms so `SetPreviewPlatform` works) |
| `-AgentEditorTargetPlatforms=IOS,Android` | Explicitly include additional TargetPlatforms |
| `-AgentEditorEnableTrace` | Re-enable `UnrealTraceServer` / trace auto-start (disabled by default) |
| `-AgentEditorIdleHz=<N>` | Set idle Edit Mode tick cap in Hz (default `15`; `0` disables throttling; CVar `AgentEditor.IdleTickRate`) |
| `-AgentEditorLowMem` | Apply memory-only pool caps (`384 MB` tex pool, `128 MB` RT pool min, exact scene RT sizing) with **100% visual parity** |
| `-AgentEditorLowQuality` | Opt-in GPU quality cut (`r.Shadow.MaxCSMResolution=1024`, `r.Lumen.Reflections.Allow=0`, CVar `AgentEditor.LowQuality`) |
| `-AgentEditorTexturePoolMB=<N>` | Cap `r.Streaming.PoolSize` to `<N>` MB (CVar `AgentEditor.TexturePoolSizeMB`) |
| `-AgentEditorNoTrimMemory` | Disable automatic deferred allocator trim on `stop_pie` and `load_map` |
| `-AgentEditorRealtime` | Start Edit Mode viewport in continuous realtime mode |
| `-AgentEditorDisableExec` | Disable the CLI `exec` console-command RPC (passed automatically by `agent_editor_gateway.py` unless `--allow-unsafe-rpc`) |
| `-AgentEditorConfineCaptureDir=<dir>` | Restrict `capture` PNG outputs strictly to `<dir>` (passed automatically by `agent_editor_gateway.py`) |
| `-AgentEditorAllowRemoteResize` | Allow PixelStreaming2 peers to resize the `-AgentEditor` window (disabled by default) |
| `-ResX=<W> -ResY=<H>` | Exact single-viewport size (defaults to `1280x720`) |
| `-RenderOffScreen` | Headless GPU render target without popping up an OS window |

### Project-Level Persistent Config (`Config/DefaultEngine.ini`)

If a project always relies on specific default-enabled Engine plugins without listing them in `.uproject`, configure them once:

```ini
[AgentEditor.Plugins]
+EnablePresets=vfx
+EnablePlugins=Niagara
+DisablePlugins=AnimationData
```

Or for dedicated compiled builds (trimmed editor binaries), opt in from `<Project>Editor.Target.cs`:

```csharp
ApplyTrimProfile("AgentEditor");
```

See `Engine/Config/TrimProfiles/AgentEditor.json`.

---

## 3. Driving `-AgentEditor` via JSON-RPC 2.0 CLI

### Interactive Mode (stdin/stdout)

```bash
Engine/Binaries/Mac/UnrealEditor /abs/path/MyProject.uproject \
  -AgentEditor -RenderOffScreen -NoSound \
  -AgentEditorCLI -AgentEditorResponsePrefix=AGENT_RPC: \
  -ResX=960 -ResY=540
```

- Wait for the startup notification line: `AGENT_RPC:{"jsonrpc":"2.0","method":"agent/ready","params":{...}}`.
- Send one JSON-RPC 2.0 request per line on stdin (max 1 MiB per line); read the matching `"id"` line prefixed with `AGENT_RPC:`. Requests omitting `"id"` are treated as JSON-RPC 2.0 notifications (no reply).
- Optional flags:
  - `-AgentEditorOut=/path/out.jsonl` — mirror every JSON-RPC message to a clean JSONL file.
  - `-AgentEditorQuitOnEof` — exit cleanly when stdin closes.

### Batch Script Mode (non-interactive)

```bash
Engine/Binaries/Mac/UnrealEditor /abs/path/MyProject.uproject \
  -AgentEditor -RenderOffScreen -NoSound \
  -AgentEditorScript=/path/commands.jsonl \
  -AgentEditorOut=/path/results.jsonl \
  -ResX=960 -ResY=540
```

Executes each JSON-RPC line sequentially (ignoring blank lines and `#` / `//` comments) and exits automatically after the last command completes (returns exit code `1` if the script is unreadable or any RPC fails).

### Available JSON-RPC 2.0 Methods

| Method | Key params | Description |
| --- | --- | --- |
| `ping` | `{}` | Liveness check + `uptime_sec` |
| `status` | `{}` | Project, map, mode (`edit`/`pie`/`sie`), viewport size, plugin count, tick cap, memory, MCP port, `low_mem`, `low_quality`, `compiling` |
| `list_plugins` | `{}` | Sorted list of currently enabled plugins + all valid `-AgentEditorPreset=` names |
| `load_map` | `{"path": "/Game/Maps/Main"}` | Load a level in Edit Mode (must not be in PIE) |
| `save_map` | `{"path": "/Game/Maps/OptionalNewPath"}` | Save current level (`path` required for untitled maps; never opens blocking Save As modal). Error `-32010` names the reason when saving failed. If another process changed the map since this editor loaded it, nothing was written: reload it and redo the change, or set `AgentEditor.SaveGuard 0` to overwrite it |
| `get_camera` | `{}` | Get `[x,y,z]`, `[pitch,yaw,roll]`, `fov` |
| `set_camera` | `{"location":[x,y,z], "rotation":[p,y,r], "fov":65}` | Move viewport camera (syncs `ViewFOV` + `FOVAngle`) and queue settle frames |
| `set_view_mode` | `{"mode":"lit"|"unlit"|"wireframe"|"detail_lighting"|"lighting_only"|"shader_complexity"|"visualize_buffer", "buffer":"BaseColor"|"Roughness"|"Metallic"|"WorldNormal"|"SceneDepth"|..., "game_view":bool, "grid":bool}` | Configure viewport rendering mode, G-buffer visualization, & overlays |
| `set_realtime` | `{"enabled": true|false}` | Toggle continuous viewport rendering |
| `capture` | `{"path":"/abs/frame.png", "settle_frames":4, "buffer":"BaseColor", "wait_for_shaders":true}` | Wait for unfinished shaders and assets, then capture exact viewport backbuffer (`.png`) and return dimensions, byte size, and `non_black_ratio` (`buffer` is Edit Mode only; returns error in PIE) |
| `list_actors` | `{"limit": 100, "class": "...", "filter": "..."}` | List actors in active world (Edit or PIE), filtering by class or name/label substring |
| `spawn_actor` | `{"class":"StaticMeshActor", "mesh":"/Engine/BasicShapes/Cube.Cube", "location":[...], "rotation":[...], "scale":[...], "label":"MyCube"}` | Spawn actor in active world (validates `mesh` before spawning; dirties package in Edit Mode) |
| `set_actor_transform` | `{"name":"MyCube", "location":[...], "rotation":[...], "scale":[...]}` | Move/rotate/scale actor by name or label (transactional + marks package dirty in Edit Mode) |
| `get_actor_properties` | `{"name":"MyCube", "component":"", "filter":"", "limit":100}` | Inspect reflected UPROPERTY values on an actor or component |
| `set_actor_property` | `{"name":"MyCube", "component":"", "property":"bHidden", "value":"True"}` | Modify editable reflected UPROPERTY (validated into temp buffer before commit + `PostEditChangeProperty`) |
| `destroy_actor` | `{"name":"MyCube"}` | Destroy actor by name or label (transactional + marks package dirty) |
| `start_pie` | `{"simulate": false, "settle_frames": 8, "wait_for_shaders": true}` | Finish shaders and assets, then report ready. Start single-client in-window PIE (`simulate: false`) or SIE (`simulate: true`) |
| `stop_pie` | `{}` | End PIE/SIE, restore Edit Mode camera/FOV, and schedule deferred allocator trim |
| `send_key` | `{"key":"W"|"SpaceBar"|"One"|..., "action":"press"|"down"|"up", "hold_frames":6}` | Inject keyboard/button input through active `FSceneViewport` (PIE, SIE, or Edit) |
| `send_mouse` | `{"action":"move"|"down"|"up"|"click"|"wheel", "x":480, "y":270, "dx":10, "dy":0, "button":"left"|"right"|"middle", "delta":1, "hold_frames":2}` | Inject mouse position, look delta (`MouseX`/`MouseY`), clicks, or wheel |
| `send_axis` | `{"key":"Gamepad_LeftY"|"MouseX", "value":1.0, "frames":10}` | Hold an analog input axis for N frames, then release to 0 |
| `trim_memory` | `{"flush_rendering": true}` | Trigger GC + optional render flush + allocator trim and report `before_mb`/`after_mb`/`freed_mb` |
| `wait_frames` | `{"frames": 10}` | Advance N rendered frames before replying |
| `exec` | `{"command": "r.ScreenPercentage"}` | Run an Unreal console command and capture output (disabled when `-AgentEditorDisableExec` is set) |
| `quit` | `{}` | Graceful clean shutdown (exit code `0`) |

---

## 4. Troubleshooting Missing Plugins

If a log reports missing classes or packages such as:
- `Failed to find script package '/Script/Niagara'` -> add `-AgentEditorPreset=vfx` (or `-AgentEditorPlugins=Niagara`); if running a trimmed `AgentEditor` binary that did not compile Niagara, rebuild with `UE_AGENT_EDITOR_EXTRA_PLUGINS=Niagara` or launch `UnrealEditor -AgentEditor`.
- `Failed to find script package '/Script/AnimationData'` -> remove `static` preset / keep `AnimationData` enabled.
- `Failed to find script package '/Script/<PluginModule>'` -> pass `-AgentEditorPlugins=<PluginName>` (or add it to `.uproject` `"Plugins"`).
- Unsure what's currently loaded -> call `list_plugins` over CLI or check `LogPluginManager: Mounting Engine plugin` in the log.

---

## 5. Required Build Toolchain (`call-me-sensei-app/compiler-toolchain`)

**Always use [`call-me-sensei-app/compiler-toolchain`](https://github.com/call-me-sensei-app/compiler-toolchain)** (Angelo LLVM/Clang 24 + `ld64.lld`/`ld.lld` + `libAngeloSpirvOpt`) when building `AgentEditor`, `UnrealEditor`, or project targets in this fork. UBT integrates it via `CompilerToolchainOverlay` (tracked automatically in UBT external build metadata for clean makefile invalidation):

```bash
# Install once into ~/.compiler-toolchain (UBT auto-detects ~/.compiler-toolchain/llvm automatically):
curl -fsSL https://raw.githubusercontent.com/call-me-sensei-app/compiler-toolchain/main/scripts/install.sh \
  | bash -s -- --version v2026.12.1 --components llvm,shaders --prefix "$HOME/.compiler-toolchain"
source "$HOME/.compiler-toolchain/env.sh"

# Build (auto-uses ~/.compiler-toolchain/llvm; or override via COMPILER_TOOLCHAIN_LLVM_DIR=...):
UE_REQUIRE_COMPILER_TOOLCHAIN=1 Engine/Build/BatchFiles/Mac/Build.sh MyProjectEditor Mac Development -Project=/abs/path/MyProject.uproject
```

- **macOS:** automatically routes Development/Debug linking through Angelo `ld64.lld` (`--ld-path=...`; Shipping keeps Apple `ld` unless `UE_MAC_FORCE_LLD=1`; opt out explicitly with `UE_MAC_USE_SYSTEM_LD=1` or `UE_DISABLE_COMPILER_TOOLCHAIN=1`).
- **Linux:** automatically overlays Angelo Clang 24 + `ld.lld` while preserving the `LINUX_MULTIARCH_ROOT` (`v26_clang-20.1.8-rockylinux8`) glibc/`libc++` sysroot and resolving Clang 24's own resource directory for headers & sanitizers.
- **Android & mobile shaders:** use `overlay-android-ndk.sh` (`NDKROOT` / `ANDROID_NDK_ROOT`) and keep `libAngeloSpirvOpt` active (`docs/COMPILER_TOOLCHAIN.md`).
- **Verification:** Confirm UBT logs `Using Angelo compiler-toolchain ...` (if missing, UBT emits a `NOTE: call-me-sensei-app/compiler-toolchain ... not detected` diagnostic, or aborts when `UE_REQUIRE_COMPILER_TOOLCHAIN=1`).

---

## 6. Standalone Trimmed `AgentEditor` Binary & Server-Side Hosting

- **Build standalone `AgentEditor` binary** (auto-detects `~/.compiler-toolchain/llvm`, or pass `COMPILER_TOOLCHAIN_LLVM_DIR=...`):
  ```bash
  UE_REQUIRE_COMPILER_TOOLCHAIN=1 Engine/Build/BatchFiles/Mac/Build.sh AgentEditor Mac Development
  ```
  Produces `Engine/Binaries/Mac/AgentEditor` (auto-enables `-AgentEditor` without extra flags and never hands off to `UnrealEditor`). For headless Linux GPU containers, run `Engine/Extras/AgentTools/AgentEditorServer/build_linux_agent_editor.sh Development Linux` (builds `AgentEditor` + `ShaderCompileWorker` with `UE_AGENT_EDITOR_UNIQUE_BUILD=1` + `ApplyTrimProfile("AgentEditor")` + Angelo Clang 24 + `ld.lld`; pass `UE_AGENT_EDITOR_PROJECT=/path/to/My.uproject` or `UE_AGENT_EDITOR_UNIQUE_BUILD=0` for C++ projects).
- **Server-side Gateway + Thin-Client Web Viewer** (`Engine/Extras/AgentTools/AgentEditorServer/`):
  - `agent_editor_gateway.py`: authenticated HTTP gateway (`/healthz`, `/readyz`, `/api/status`, `/api/frame.png`, `POST /api/rpc`) serving `web/index.html`.
    - **Security defaults:** Always requires `Authorization: Bearer <token>` (auto-generates and prints a 32-byte random token on loopback if `--token` / `AGENT_EDITOR_TOKEN` is unset), validates `Host`, `Origin`, and `Content-Type: application/json`, confines `capture` paths to a private session temp directory, and disables admin RPCs (`exec`, `quit`, `load_map`, `save_map`) unless `--allow-unsafe-rpc` is explicitly passed.
  - **WebRTC + PNG thin client (`web/index.html`):** connects directly to a PixelStreaming2 signalling server (`--player-signalling-url` / `PIXEL_STREAMING_PLAYER_URL`) via `WebSocket` + `RTCPeerConnection` (pausing PNG polling once live video attaches), and falls back seamlessly to rate-limited authenticated PNG frames when WebRTC is not configured.
  - **Peer-aware `PixelStreaming2` scaling:** when launched with `-AgentEditorPreset=streaming` / `-AgentEditorPixelStreaming` / `-PixelStreamingURL=ws://...`, `PixelStreaming2Editor` streams the composited single viewport across Edit Mode & PIE (suppressing redundant `AutoStreamPIE`), tracks connected peers per `EditorStreamerID`, wakes continuous rendering when `peers > 0`, and drops back to idle `15 Hz` ticks when `peers == 0`.
  - `Dockerfile`: non-root UID-1000 Ubuntu 24.04 Vulkan GPU container (`tini` PID 1) mounting read-only `/engine`, writable `/project` (auto-discovers single `/project/*.uproject`), and `/ddc` (`AGENT_EDITOR_DDC_PATH=/ddc`).
