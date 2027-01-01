# Open Roadmap — `call-me-sensei-app/unreal-engine` (UE 5.9 Fork + Curated UE6 Backports)

> [!IMPORTANT]
> **Independently Maintained Fork Notice (UE EULA Section 7 & Section 3):**
> This repository is an independently maintained fork of **Unreal&reg; Engine 5.9** with curated backports from Epic Games’ public `ue6-main` development branch. It is **not** affiliated with, endorsed by, or maintained by Epic Games, Inc. All Unreal Engine source code and Modified Code remain governed exclusively by the Unreal Engine End User License Agreement in [LICENSE.txt](../LICENSE.txt) (https://www.unrealengine.com/eula).

---

## Guiding Guarantees for Studios Building on This Fork

1. **100% Opt-In & Backward-Compatible:** Existing UE 5.9 C++, Actor, Blueprint, `AutoTrim`, and Unreal-as-a-Library (`UEAL`) projects keep working without breaking changes.
2. **Clear Attribution:** Every roadmap item is tagged by origin:
   - **`[UE6 backport]`** — curated backport from Epic Games’ public `ue6-main` branch.
   - **`[UE 5.9 + AutoTrim]`** — stock UE 5.9 capability integrated into our cross-platform `AutoTrim` & presets.
   - **`[Fork]`** — original optimization or tooling built in `call-me-sensei-app/unreal-engine`.
3. **100% Visual & IEEE-754 Parity by Default:** Stylization controls and quality tiers remain strictly opt-in; stock/photoreal rendering defaults are preserved.

---

## Phase 1 — Active / Landing Now (Days 1–3)

| Status | Origin | Feature | Studio Impact |
| --- | --- | --- | --- |
| **In Verification** | `[UE6 backport]` | **Mobile Deferred Lumen GI (`r.Mobile.Lumen`)** | Real-time Irradiance Field Gather GI + rough specular inside Mobile Deferred multipass (dynamic multi-bounce GI on mid-range & 4 GB phones without Desktop SM5/SM6). |
| **In Progress** | `[Fork]` | **Stylized / Anime Toon GI Controls** | Dedicated opt-in diffuse & specular GI controls (`LumenToonDiffuseScale` / `LumenToonSpecularScale` + clean shadow tinting) so stylized/anime worlds stay vibrant under Mobile Lumen. |
| **In Verification** | `[UE6 backport]` | **Core Layer-1 Module Decoupling** | Splits `RenderAssets`, `RenderScene`, and `MeshBuild` below `Engine`, adds `SharedScriptPackages` / UHT `ScriptPackage`, `#if WITH_ENGINE` RHI guards, and target-level `DisallowedModules` / `DisallowedModuleDirectories` for leaner mobile & web binaries. |
| **In Verification** | `[UE6 backport]` | **Async Low-Latency Input Pipeline** | Decoupled `GenericPlatformInputPump`, `EnhancedInputAsyncListener`, `PhysicsAsyncInput`, and `RenderAsyncPlayerInput` lanes for snappier traversal & timing-sensitive mini-games. |
| **In Verification** | `[Fork]` | **Angelo SPIR-V Optimizer Update** | Updated `libAngeloSpirvOpt` pass reducing mobile GPU register pressure with strict IEEE-754 parity. |
| **Landed (`feat/ue6-tokyo-phase1`)** | `[UE 5.9 + AutoTrim]` | **Open-World Auto-Trim Capabilities** | First-class AutoTrim static detection, schema validation, and transitive plugin closure for `FAST_GEO_STREAMING`, `GAUSSIAN_SPLAT` (ES3.1+), `MASS_CROWD`, `MOVER`, `DAY_SEQUENCE`, `DYNAMIC_WIND`, plus `r.Mobile.Lumen` detection. |
| **Landed (`feat/ue6-tokyo-phase1`)** | `[Fork]` | **Open-World Stylized TrimProfile & 3-Tier Presets** | Reusable `OpenWorldStylizedMobile.json` TrimProfile + opt-in Tier 0 / Tier 1 / Tier 2 & DeviceProfile thermal/Jetsam presets ([docs/OPEN_WORLD_SCALABILITY.md](OPEN_WORLD_SCALABILITY.md)). |

---

## Phase 2 — Next Up (Days 4–10)

### Graphics Fidelity & Lighting (`[UE6 backport]`)
- [ ] **Lumen Irradiance Gather Spatial Probe Flicker Fix** — Eliminates GI probe filtering flicker with lower ALU cost.
- [ ] **Mobile Point-Light Shadow Fallback** — Local point-light shadows on mobile GPUs that cannot render cube shadow maps in a single pass.
- [ ] **Mobile Single-Layer Water Colored Transmittance** — Improved mobile water visuals for urban canals, rain puddles, and coastal scenes.
- [ ] **SkyAtmosphere Distant Skylight Sync Fix** — Fixes wave-size / lockstep synchronization issues across mobile & desktop GPUs.
- [ ] **Substrate Haze & Legacy Material Baking Fixes** — Cleaner diffuse/specular haze PDFs and thin-translucent/opacity bakes.
- [ ] *(Optional / Flagship Evaluation)* **Nanite Morph Targets & ML Deformer Atlas** — Evaluate experimental UV-space deformation for flagship/desktop tiers.

### Open-World Performance, Streaming & Platform Stability (`[UE6 backport]`)
- [ ] **Android Memory-Mapped IoStore OBB Containers** — Cuts RAM overhead and accelerates open-world district streaming on Android.
- [ ] **IoStore Background Download Handoff** — Hands pending On-Demand asset downloads to the OS background downloader when apps leave foreground.
- [ ] **Android Multi-Threaded RHI Command Buffer Fix + Swappy Frame Pacing Fix** — Safe multi-threaded Vulkan recording and drift-free 60 FPS frame pacing.
- [ ] **iOS Embedded & Standalone Launch Crash Fixes** — Resolves UIKit rotation gesture query and pre-init VoiceOver launch crashes.
- [ ] **Mass Crowd Performance Suite** — Dynamic ISM groups enabled by default, decoupled static-mesh visualization, shared ISKM components, zero worker-pool stalls on small CPUs, and late-loaded processors.
- [ ] **RigLogic 5 Facial Animation Off-Game-Thread Optimizations** — Removes facial-rig overhead from the Game Thread for expressive NPCs/companions.
- [ ] **Slate UI Global Invalidation Cost Cuts & Cache Fixes** — Lower per-frame HUD overhead and fixed Retainer/Invalidation Box transforms.
- [ ] **Deeper Layer-1 Binary & RAM Diet** — UHT strips editor-only properties/functions from cooked targets, Curve Atlas strips editor gradient curves, and mesh build/PSO structs move out of runtime `Engine`.
- [ ] **Web / Wasm Runtime UX & Prefetch Polish** — Busy-engine loading cover handling, service-worker prefetch control, and pointer-lock / browser keyboard shortcut fixes.

### Ease of Development & Modular Content Pipelines
- [ ] `[UE6 backport]` **Per-Content-Plugin Zen Shader Libraries & DLC Shader Indexing** — Build, cook, and ship districts, modes, or mini-games modularly.
- [ ] `[Fork]` **Fast Open-World ↔ Mini-Game Memory Handoff** — Coordinated `UnrealEmbed` + World Partition/FastGeo cell & render-target purge to keep 4 GB iOS Jetsam and low-RAM Android safe across transitions.
- [ ] `[UE6 backport]` **Upgraded AI / Agent Editor Toolsets** — Async viewport captures, package-save-safe asset/level/NavMesh/ControlRig reads, and upgraded automated UI testing tools.
- [ ] `[UE6 backport]` **Faster Engine & Material Iteration** — CoreUObject compile-time reduction (`-11.5%`), World Partition HLOD subobject fix, and worker-thread MIR material translation groundwork.

---

## Phase 3 — Real-Device Verification & Release (Days 11–14)

- [ ] Multi-platform verification with Angelo Clang 24 + `libAngeloSpirvOpt` across low-spec & flagship Android (APK & UEAL `.aar`), iOS (IPA & UEAL `.xcframework`), macOS, Linux, Windows, and Web (WebGPU + WebGL2).
- [ ] Automated FPS, peak RAM/Jetsam, GPU ms, binary size, shader archive size, and PSNR/MAE visual-parity regression gates.

---

## Explicitly NOT Backporting from UE6 to 5.9

- **VerseVM / Verse Gameplay Runtime** replacing Blueprints & `AActor`
- **Full UE6 Scene Graph (`EntityFramework`)** replacing `UWorld` / `AActor`
- **Verse Automatic Multi-Server Cluster Migration**

On `ue6-main`, `EntityFramework` (Scene Graph) spans 30+ tightly coupled modules tied directly to `VerseVM`, `AutoRTFM`, and `UAF` (Unreal Animation Framework) and is still evolving daily ahead of Epic’s late-2027 UE6 Early Access target. Keeping Actors & Blueprints 100% intact on 5.9 — while bringing in **opt-in `FastGeoStreaming`, UE6’s `Mass` ECS upgrades, `Mover`, and UE6’s rendering/streaming/binary wins** — lets studios ship safely today and migrate forward cleanly once UE6 stabilizes.
