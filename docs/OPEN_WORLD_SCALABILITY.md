# Open-World Stylized Scaling Guide (Mobile, WebGPU/WebGL2 & Desktop)

> [!IMPORTANT]
> All Unreal Engine source code and configuration presets in this repository remain governed by the **Unreal Engine End User License Agreement (EULA)** in [LICENSE.txt](../LICENSE.txt). This guide covers opt-in profiles and workflows in the independently maintained fork `call-me-sensei-app/unreal-engine`.

This guide explains how to scale dense stylized/anime open-world cities (such as urban districts with crowds, shops, day/night neon lighting, and drop-in mini-games) smoothly from **2–3 GB entry Android phones and WebGL2** up to **4–6 GB iPhones, WebGPU, flagship phones, and desktop PC/Mac**.

---

## 1. Three-Tier Quality & Performance Matrix

All preset INI files live under [`Engine/Config/Presets/OpenWorldStylized/`](../Engine/Config/Presets/OpenWorldStylized/) and are **100% opt-in** (zero impact on stock projects unless copied or merged into `<Project>/Config/`):

| Tier | Target Hardware | Renderer & Lighting Stack | Open-World Streaming & Crowds | Preset File |
| --- | --- | --- | --- | --- |
| **Tier 0 — Low-Spec** | Entry Android (`Adreno 610/619`, `Mali-G52/G57`, 2–3 GB RAM), WebGL2 | Forward ES3.1 + Lean HDR + `TonemapSubpass=1`, 1-cascade 1024 CSM, cheap emissive neon bloom, `MCSF=0.75` (`50–60 FPS`) | `FastGeoStreaming`, aggressive `Mass` LODs, `140 MB` texture pool, `a.URO.ForceAnimRate=2` | [`OpenWorldStylized_Tier0_LowSpec.ini`](../Engine/Config/Presets/OpenWorldStylized/OpenWorldStylized_Tier0_LowSpec.ini) |
| **Tier 1 — Mobile Lumen GI** | 4–6 GB iOS (`iPhone 12–15`), Mid-Range Android Vulkan, WebGPU SM5 | **UE6 Mobile Deferred Lumen GI** (`r.Mobile.Lumen=True`, `r.Mobile.ShadingPath=1`, `AllowFramebufferFetch=0`, Irradiance Field Gather `48/8`, `1024` surface cache, `128` GlobalSDF) + stylized bloom | `FastGeoStreaming`, `GaussianSplat` skyline/backdrop budgets, `Metal TRA=1`, `256–384 MB` texture pool, thermal dynamic resolution | [`OpenWorldStylized_Tier1_MobileLumen.ini`](../Engine/Config/Presets/OpenWorldStylized/OpenWorldStylized_Tier1_MobileLumen.ini) |
| **Tier 2 — Flagship & PC** | `iPhone 15 Pro–17 Pro` (`METAL_SM6_IOS`), `Galaxy S23–S25` (`VULKAN_SM5_ANDROID`), Mac / PC | **Lumen GI + Reflections + MegaLights** (dense dynamic neon signs, lamps, stalls) + **Substrate** stylized hair/fabric + TSR `100%` + optional Nanite | `FastGeoStreaming` + full `Mass` crowds + `DaySequence` + `512–768 MB` mobile texture pool (higher on desktop) | [`OpenWorldStylized_Tier2_FlagshipPC.ini`](../Engine/Config/Presets/OpenWorldStylized/OpenWorldStylized_Tier2_FlagshipPC.ini) |

Drop-in DeviceProfile routing across Android & iOS models is provided in [`OpenWorldStylized_DeviceProfiles.ini`](../Engine/Config/Presets/OpenWorldStylized/OpenWorldStylized_DeviceProfiles.ini).

---

## 2. One-Line TrimProfile + Open-World AutoTrim Setup

### Base TrimProfile (`OpenWorldStylizedMobile`)
In `<Project>/Config/AutoTrim.json`, select `OpenWorldStylizedMobile` as your base profile per platform (or call `ApplyTrimProfile("OpenWorldStylizedMobile");` directly from `<Game>.Target.cs`):

```jsonc
{
  "$schema": "../../Engine/Config/Schemas/AutoTrim.schema.json",
  "Enabled": true,
  "BaseProfiles": {
    "Android": "OpenWorldStylizedMobile",
    "IOS": "OpenWorldStylizedMobile",
    "Wasm": "OpenWorldStylizedMobile",
    "Mac": "DesktopMinimal",
    "Win64": "DesktopMinimal",
    "Linux": "DesktopMinimal"
  },
  // Pin dynamic/runtime-loaded open-world features that static asset scans may not see yet:
  "ForceInclude": [
    "FAST_GEO_STREAMING",
    "GAUSSIAN_SPLAT",
    "MASS_CROWD",
    "MOVER",
    "DAY_SEQUENCE"
  ]
}
```

### Open-World AutoTrim Capabilities
`Engine/Extras/AgentTools/ue59_auto_trim.py` automatically detects (or pins via `--pin <CAP> --save`) six first-class open-world capabilities:

| Capability | Plugins Enabled / Pruned | Transitive Protections | Why It Matters |
| --- | --- | --- | --- |
| **`FAST_GEO_STREAMING`** | `FastGeoStreaming` | Standalone runtime module (zero extra plugins) | Extracts static World Partition city buildings & props out of `AActor` overhead (major CPU & streaming win). |
| **`GAUSSIAN_SPLAT`** | `GaussianSplat` | Optional `Niagara` only if `NIAGARA_VFX` is active | ES3.1+-capable ultra-detailed skyline vistas & bespoke shop/cafe backdrops behind 3D characters. |
| **`MASS_CROWD`** | `MassGameplay`, `MassCrowd`, `MassAI` | Auto-resolves `ZoneGraph`, `SmartObjects`, `StateTree`, `PoseSearch`, `NavCorridor` | Scales dense urban pedestrians & props via ECS dynamic instancing without `ACharacter` CPU blowups. |
| **`MOVER`** | `Mover` *(+ `ChaosMover` if referenced)* | Keeps `ANIM_GRAPH_RUNTIME` in sync via Build.cs closure | Data-oriented locomotion for player traversal and walking companions. |
| **`DAY_SEQUENCE`** | `DaySequence` | Automatically preserves `SEQUENCER`, `UI_UMG`, `CINEMATIC_CAMERA`, `ANIM_GRAPH_RUNTIME` | Lightweight afternoon → golden-hour → neon-night urban lighting cycles. |
| **`DYNAMIC_WIND`** | `DynamicWind` | Editor USD/Interchange deps stripped cleanly in Game/Shipping | GPU-driven foliage & environmental wind motion. |

AutoTrim also detects `r.Mobile.Lumen=True` in project INI/DeviceProfiles: when a mobile project uses pure ES3.1 Mobile Deferred Lumen GI (`r.Mobile.ShadingPath=1` + `r.Mobile.Lumen=True` without `bSupportsVulkanSM5` / `bSupportsMetalMobileSM5` / `bSupportsMetalMobileSM6`), AutoTrim keeps `bCompileMobileRenderer=true` while allowing desktop `FDeferredShadingSceneRenderer` to stay stripped (`bCompileMobileForwardOnlyRenderer=true`) for smaller mobile binaries.

---

## 3. Stylized / Anime Mobile Content Guidelines

1. **Half-precision master materials:** Set `FloatPrecisionMode = MFPM_Half_WithShaderParameters` on character and city master materials (`mediump` = 2× ALU throughput on Adreno 610/619 & Mali-G5x).
2. **Separate face/head mesh for morphs:** Keep facial blendshapes on a dedicated ~2–4k triangle head `USkeletalMeshComponent` so ES3.1 CPU morph evaluation doesn’t iterate over full-body vertices.
3. **Lightweight secondary motion:** Prefer `AnimDynamics` / Verlet bone chains over Chaos Cloth (`r.Mobile.EnableCloth=0`) on Tier 0/1 devices.
4. **Clean fallback LODs over forced Nanite on low-end:** As verified in [MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md](MOBILE_NANITE_LUMEN_MEGALIGHTS_BENCHMARKS.md), multi-bounce GI drives >90% of perceived visual quality while clean LODs + `FastGeoStreaming` preserve 4 GB Jetsam headroom.
5. **Fast Open-World ↔ Mini-Game Handoff (UEAL & Standalone):** When transitioning from an open-world map into a mini-game (or unmounting `<UnrealView />` in Expo), invoke `UnrealEmbed`’s built-in `__embed/trimMemory` command (or `GEngine->TrimMemory()` + `GRenderTargetPool.FreeUnusedResources()`) alongside unloading non-resident World Partition cells so peak RAM never stacks both scenes on 4 GB phones.

---

## 4. Quick Verification Commands

```bash
# 1. Inspect open-world capabilities & generated Android/iOS/Web profiles
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform Android --analyze-only
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform IOS --analyze-only
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform Wasm --analyze-only

# 2. Pin open-world features and refresh AutoTrim profiles
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> \
  --pin FAST_GEO_STREAMING,GAUSSIAN_SPLAT,MASS_CROWD,MOVER,DAY_SEQUENCE --save
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --ubt-only --platform Android
```
