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
- [ ] **Mobile TSR (`mTSR`, `r.Mobile.AntiAliasing 4`)** — Single-pass temporal upscaler for mobile HDR (`-25.7%` GPU time and `-15.7 MiB` vs. Arm ASR, sharper than mobile TAA, Vulkan + GLES3.1; off by default). *(Cached & queued behind active primary-branch Renderer build.)*
- [ ] **Mobile Multi-Pass Deferred Local-Light Shadow Filtering & Point-Light Shadow Fallback** — Filters local point/spot shadows in the light shader without forcing a shadow mask, plus point-light shadow fallback on GPUs lacking single-pass cube-map layer output. *(Cached & queued behind active primary-branch Renderer build.)*
- [ ] **Lumen Irradiance Gather Spatial Probe Flicker & Reprojection Fixes** — Eliminates GI probe filtering flicker, OOB reads/writes, and post-camera-cut reprojection artifacts with lower ALU cost. *(Cached & queued behind active primary-branch Renderer build.)*
- [x] **Mobile Single-Layer Water Colored Transmittance** — Landed on `feat/ue6-tokyo-phase1` (`MobileBasePass*`, supporting both dual-source blending and UE 5.9 framebuffer-fetch programmable blending with grey-alpha fallback).
- [x] **SkyAtmosphere Distant Skylight Sync Fix** — Landed on `feat/ue6-tokyo-phase1` (`SkyAtmosphere.usf` `GroupMemoryBarrierWithGroupSync` for all GPU wave sizes).
- [x] **Substrate Haze & Importance-Sampling PDF Fixes** — Landed on `feat/ue6-tokyo-phase1` (`SubstrateEvaluation.ush` Slab/Eye/Toon `TermPDF` + `SpecularHazePDF` MIS weight fixes).
- [ ] *(Optional / Flagship Evaluation)* **Nanite Morph Targets & ML Deformer Atlas** — Evaluate experimental UV-space deformation for flagship/desktop tiers.

### Open-World Performance, Streaming & Platform Stability (`[UE6 backport]`)
- [x] **Android Memory-Mapped IoStore OBB Containers** — Landed on `feat/ue6-tokyo-phase1` (`AndroidPlatformFile.cpp` OBB archive-entry `mmap` + `0xD935`-aligned stored OBB packaging in `AndroidPlatform.Automation.cs` honoring `[MemoryMappedFiles] Alignment`).
- [ ] **IoStore On-Demand Reliability & Background Download Handoff** — Thread-safe HTTP stats, `JournaledCache` 23-bit phrase limit, and negative `ias.HttpRetryCount` guard landed on `feat/ue6-tokyo-phase1`; OS background handoff plugin remains queued.
- [ ] **Android Multi-Threaded Vulkan RHI Command Buffer, Audio Focus & Keyboard Fixes + Swappy Frame Pacing** — Multi-threaded Vulkan descriptor-set cache (`VulkanRHI` 10 files), `ReacquireAudioFocus` on resume, and virtual keyboard `EditText` layout fix (with UEAL hosted-mode guards) landed on `feat/ue6-tokyo-phase1`; Swappy display-timing / Choreographer drift fix queued behind active primary-branch `VulkanAndroidPlatform.cpp` build.
- [x] **iOS Embedded & Standalone Launch Crash Fixes** — Landed on `feat/ue6-tokyo-phase1` (`IOSAppDelegate.cpp` + `IOSView.cpp` pre-init `GConfig` / orientation / background-audio / VoiceOver crash guards).
- [ ] **Mass Crowd Performance & Stability Suite** — Collision-free ISM `FMeshDescBackendKey`, custom-float swap-remove stride fix, multi-instance `SubInstanceIndex`, shared ISKM component refcount retention, skip empty ISKM `RemoveInstances`, unread-fragment scheduler parallelism (`MassLookAt`/`MassNavMesh`/`MassAvoidance`/`MassSmartObjects`), EQS/ZoneGraph spawn-generator failure-path & `std::nextafter` loop guards, and `MassActors` dangling `this`-capture fix landed on `feat/ue6-tokyo-phase1`; dynamic ISM groups default-on and decoupled static-mesh visualization remain queued.
- [ ] **RigLogic 5 Facial Animation Off-Game-Thread Optimizations** — Removes facial-rig overhead from the Game Thread for expressive NPCs/companions.
- [x] **Slate & UMG Global Invalidation, SDF Font Cache, PIE Testing & Crash Hardening** — Landed on `feat/ue6-tokyo-phase1` (`SlateUser.cpp` hidden-cursor tooltip fast path, `SScrollBox` walk removal, `SlateInvalidationRoot.cpp` hidden-widget skip, `SlateInvalidationWidgetList` trimmed-array volatile/attribute drop fix, `FontCache` SDF glyph respawn retry for cached UI text, `SPostBufferUpdate` render-transform rect update, `UWidgetLayoutLibrary::IsDrawnByInvalidationRoot`, PIE per-window `bUseSlateGlobalInvalidation`, plus full 29-file runtime UMG crash/UB/re-entrancy suite across `UserWidget`, `UserWidgetPool`, `ListViewBase`, `RetainerBox`/`SRetainerWidget`, `RichTextBlock`, `UMGSequencePlayer`, `WidgetAnimationState`, `SWorldWidgetScreenLayer`, `WidgetBlueprintLibrary`, `WidgetTree`, `ComboBoxKey`/`ComboBoxString`, `ExpandableArea`, `InputKeySelector`, `Viewport`, `WidgetComponent`/`WidgetInteractionComponent`, `SMeshWidget`, `SlateVectorArtData`, `UMGDragDropOp`).
- [x] **Open-World World Partition HLOD, DaySequence Interiors, Navigation, SkinnedMesh & AudioMixer Hardening** — Landed on `feat/ue6-tokyo-phase1` (opt-in `wp.Editor.HLOD.DeferEditorCollisionForCompilingMeshes` cutting cold open on 991-HLOD open-world maps from 238s → 20s, `UHLODLayer::DoesRequireWarmup()` Custom-builder null crash fix, batched PIE Map Check streaming errors cutting repeat PIE starts from 93–228s → 1.3s, `WorldPartition` save-only asset-registry tag gate, `DaySequence` `SubtractiveVolumeShapeComponents` for carving indoor shops/cafes out of outdoor lighting volumes + PIE-end `FlushEvaluation` teardown fix, `MoverComponent` lazy tag-drift debug strings, `FNavigationOctreeSemantics` heap element allocator saving ~1.1 KB per empty nav octree node, `UNavigationSystemV1` unloading-module `NavAreaClasses` release, `UNavLinkCustomComponent` BP-duplicate ensure fix, `USkinnedMeshComponent` LOD stream-out callback swap guard, and `AudioMixer` submix-name & LKFS/TruePeak analyzer render-thread UAF/device-swap fixes).
- [x] **Virtual Texture Time-Windowed Streaming, PCG Executor, ControlRig, Mover, ContextualAnim, EnhancedInput, LevelStreaming, Niagara & Chaos Hardening** — Landed on `feat/ue6-tokyo-phase1`: `r.VT.UpdateWindowMs` (default 2 ms) adaptive update window + immediate production of finished streaming tiles (`FVirtualTextureSystem::AddPendingProduceRequests` + `VirtualTextureUpdateBudget`, cutting CitySample-scale wasted transcodes and render-thread VT waits), `FTextureLODGroup::bVirtualTextureTransparentFallback` (transparent black VT fallback until root tiles stream in), `ULevelStreaming` retry for undispatched client level visibility requests (`bPendingServerNotVisibleUpdate`), PCG `FPCGGraphExecutor` input-transfer moves / reduced `TasksLock` hold time / waiting-task cancellation / zeroed empty GPU raw buffers, `ControlRig` `UTransformableControlHandle` deferred delegate binding (no runtime `LoadSynchronous`), `ContextualAnim` + `AnimSequence`/`AnimStreamable`/`UAFAnimGraph` thread-safe `FAnimExtractContext::bIgnoreRootLock` pose extraction without mutating anim assets, `Mover` `UMoverSimulation::OnStepFrameOpened`/`OnStepFrameClosed`, `URollbackBlackboard::EndRollback` write commits, and event-synchronized `MovementMode` interpolation alongside gameplay tags, `EnhancedInput` `UInputMappingContext::UnmapKey`/`UnmapAllKeysFromAction` order preservation, `Niagara` cooked stateless emitter stack null-safety, `Landscape` vertex extrapolation fix, and Chaos `FPBDSuspensionConstraints` ground-particle registration & UAF fix on floor destruction/disable.
- [x] **Incremental GC Forward Progress, Mobile Suspend Timeout, HTTP Thread Safety & CharacterMovement GC/Physics Hardening** — Landed on `feat/ue6-tokyo-phase1`: incremental reachability analysis guaranteed forward progress under short frame budgets (`TFastReferenceCollector` / `GarbageCollection.cpp`, stopping starvation when GC lock waits or barrier objects consume a time slice, time-limiting slow ARO drains, and suspending only workers with remaining work), `gc.FinishDestroyTimeoutMaxTimeStep` clamped `FThreadHeartBeatClock` so mobile/console OS suspend doesn't trigger false FinishDestroy timeout crashes, HTTP `http.ThreadPriority` atomic data-race fix and `FEventLoopHttpThread::StopThread` shutdown event-loop stack-UAF fix, and `UCharacterMovementComponent` GC reference tracing for network prediction / move RPC containers (`FClientAdjustment`, `FCharacterNetworkMoveData`, `FCharacterMoveResponseDataContainer`), `CapsuleTouched` non-skinned component (`Cast<USkinnedMeshComponent>`) crash fix, and `FSavedMove_Character::CanCombineWith` by-value dynamic movement-base comparison (`p.NetMoveCombiningCompareBaseDataByValue`).
- [x] **Shader Library Atomic Release Claim & SortKey Memory Diet** — Landed on `feat/ue6-tokyo-phase1` (`ShaderLibraryInstance` + `ShaderMapResourceSharedCode` atomic `bReleaseClaimed` resurrection-race UAF fix + cached `ShaderMapHash`, and `FShaderMapResource::SortKeys` shrunk from `TArray` to `TUniquePtr<uint32[]>` saving 8 bytes per shader map resource).
- [ ] **Deeper Layer-1 Binary & RAM Diet** — UHT strips editor-only properties/functions from cooked targets, Curve Atlas strips editor gradient curves, and mesh build/PSO structs move out of runtime `Engine`.
- [ ] **Web / Wasm Build Scaling & Runtime UX Polish** — `wasm-opt` `BINARYEN_CORES` 32-thread cap & build-metadata cache key landed on `feat/ue6-tokyo-phase1` *(pointer-lock & URL security already present in fork `WasmApplication.cpp` / `WasmPlatformProcess.cpp`)*; busy-engine loading cover and SW prefetch control remain queued.

### Ease of Development & Modular Content Pipelines
- [ ] `[UE6 backport]` **Per-Content-Plugin Zen Shader Libraries & DLC Shader Indexing** — Build, cook, and ship districts, modes, or mini-games modularly.
- [x] `[Fork]` **Fast Open-World ↔ Mini-Game Memory Handoff** — Landed on `feat/ue6-tokyo-phase1` (`FUnrealEmbedBridge::PurgeMemoryForTransition`, `UUnrealEmbedSubsystem::PurgeMemoryForTransition`, and `__embed.purgeForTransition` with async-load/streaming flush, GPU pool trim, and before/after memory telemetry).
- [x] `[UE6 backport]` **Upgraded AI / Agent Editor Toolsets & Async GPU Readback** — Landed on `feat/ue6-tokyo-phase1`: `FImageUtils::GetTextureImageAsync` / `GetRenderTargetImageAsync` + `FTextureReadbacks` non-blocking GPU readback with `r.RenderTargetReadback.MaxMemoryMB` cap & 2x faster zlib-level-1 PNG export, `SceneCaptureToolset` distance-field shader gate (`ShouldCompileDistanceFieldAOShaders`), `SceneCaptureToolset` & `SlateInspectorToolset` PIE debug canvas (`showdebug`/`stat`) capture fix, and `ModelContextProtocol` / `ToolsetRegistry` shutdown use-after-free & drive-root config fixes.
- [x] `[UE6 backport]` **Faster Engine, Sequencer, World & Asset Iteration** — Landed on `feat/ue6-tokyo-phase1`: `CoreUObject` `NAME_OriginalType` compile-time fix, World Partition `UHLODLayer` `RF_Standalone` subobject duplication fix, `UWorld::EndPlay` unstarted-world component teardown fix, `AssetRegistry`/`FMetaData` rename-reuse metadata tag loss fix, and `MovieScene` / Sequencer setter type validation, null-container guard, and curve-channel padding determinism; worker-thread MIR material translation remains queued.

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
