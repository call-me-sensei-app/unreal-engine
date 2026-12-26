#!/usr/bin/env python3
"""
UE 5.9 Cross-Platform Build-Time Compiler: Tree-Growing (Tier 1 < 100 KB) + Tree-Shaking (Tier 2 Full UE C++)
(Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py / Engine/Extras/AgentTools/ue59_auto_trim.py)

Zero manual flags required — yet 100% developer-controllable via <Project>/Config/AutoTrim.json
(or legacy Config/WebTreeShake.json), CLI overrides, and environment kill-switches.

Inspects any Unreal Engine 5.9 .uproject (.uproject plugins/modules, *.Build.cs, Config/**/*.ini,
Source/**/*.{h,cpp}, Plugins/*/{Source,Content}, and binary Content/**/*.{uasset,umap} FName/class
tables), proves the exact minimal capability graph the game uses, and classifies:
  - TIER_1_NANO_GROWN    : All used capabilities fit in the modular < 100 KB UnrealNano runtime
                           (starts from bare PBR seed and grows ONLY needed branches!)
  - TIER_2_FULL_UE_SHAKEN: Game requires full UE C++ subsystems (UMG/Sequencer/NavMesh/Landscape/Media/VR);
                           automatically generates <Project>/Config/TrimProfiles/Auto<Platform>Minimal.json
                           consumed by TargetRules.ApplyAutoTrimProfile()!

Exit codes:
  0 : Success
  1 : Compiler / tool / I/O failure
  2 : Developer configuration or CLI validation error (UBT/UAT fails fast on exit 2!)
  3 : Aborted / declined by developer during --interactive confirmation
  4 : Post-cook dependency soundness failure or stale profile (--status / --check / --verify-cooked)
"""

from __future__ import annotations

import argparse
import difflib
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple
from xml.sax.saxutils import escape as xml_escape

TOOLS_DIR = Path(__file__).resolve().parent
NANO_ROOT = TOOLS_DIR.parent
RUNTIME_CORE = NANO_ROOT / "Runtime" / "core"
RUNTIME_INCLUDE = NANO_ROOT / "Runtime" / "include"
RUNTIME_MODULES = NANO_ROOT / "Runtime" / "modules"
RUNTIME_JS = NANO_ROOT / "Runtime" / "js"
PBR_SHOWCASE = NANO_ROOT / "Showcase" / "UE59StudioPBR"
SHRINE_SHOWCASE = NANO_ROOT / "Showcase" / "ChidoriShrine"
ENGINE_ROOT = NANO_ROOT.parent.parent

EXIT_OK = 0
EXIT_TOOL_ERR = 1
EXIT_CONFIG_ERR = 2
EXIT_USER_DECLINED = 3
EXIT_SOUNDNESS_ERR = 4

OUT_MARKER_FILE = ".ue59_auto_trim_bundle"

VALID_MODES = ("standalone", "shared-core", "off")
VALID_TARGETS = ("wasm", "android", "macos", "ios", "linux")
VALID_UBT_PLATFORMS = ("Wasm", "Android", "IOS", "Mac", "Win64", "Linux")
VALID_TIER1_RUNTIMES = ("pbr", "scene")

ALLOWED_CONFIG_KEYS = {
    "$schema",
    "Enabled",
    "Mode",
    "ForceInclude",
    "ForceStrip",
    "ForceIncludePlugins",
    "ForceStripPlugins",
    "DevModeTreeShake",
    "StrictRuntimeChecks",
    "AllowTier1Nano",
    "Tier1ShowcaseOverride",
    "Tier1Runtime",
    "ExtraAndroidPermissions",
    "BaseProfiles",
    "TrackABaseProfile",
}

DEFAULT_BASE_PROFILES = {
    "Wasm": "WebLowSpecAndroid",
    "Android": "AndroidLowSpec2021",
    "IOS": "MobileHighEnd",
    "Mac": "DesktopMinimal",
    "Win64": "DesktopMinimal",
    "Linux": "DesktopMinimal",
}

TARGET_TO_UBT_PLATFORM = {
    "wasm": "Wasm",
    "android": "Android",
    "macos": "Mac",
    "ios": "IOS",
    "linux": "Linux",
}


def normalize_ubt_platform(name: Optional[str]) -> str:
    if not name:
        return "Wasm"
    low = name.strip().lower()
    mapping = {
        "wasm": "Wasm", "web": "Wasm",
        "android": "Android",
        "ios": "IOS", "tvos": "IOS", "visionos": "IOS",
        "mac": "Mac", "macos": "Mac",
        "win64": "Win64", "windows": "Win64",
        "linux": "Linux", "linuxarm64": "Linux",
    }
    if low not in mapping:
        fail_config(f"Unknown --platform '{name}'. Valid platforms: {', '.join(VALID_UBT_PLATFORMS)}")
    return mapping[low]


def auto_profile_name_for_platform(platform: str) -> str:
    return "AutoWebMinimal" if platform == "Wasm" else f"Auto{platform}Minimal"


def fail_config(msg: str) -> None:
    print(f"[UE59 AutoTrim Config Error] {msg}", file=sys.stderr)
    sys.exit(EXIT_CONFIG_ERR)


def resolve_active_config_path(proj_dir: Path) -> Optional[Path]:
    """Resolves the single active config file; fails fast (exit 2) if BOTH AutoTrim.json and WebTreeShake.json exist."""
    auto_cfg_path = proj_dir / "Config" / "AutoTrim.json"
    web_cfg_path = proj_dir / "Config" / "WebTreeShake.json"
    if auto_cfg_path.is_file() and web_cfg_path.is_file():
        fail_config(
            f"Both {auto_cfg_path} and legacy {web_cfg_path} exist! "
            f"Merge settings into {auto_cfg_path.name} and remove {web_cfg_path.name} so builds cannot silently diverge."
        )
    if auto_cfg_path.is_file():
        return auto_cfg_path
    if web_cfg_path.is_file():
        return web_cfg_path
    return None


def is_truthy_env(name: str) -> bool:
    v = (os.environ.get(name) or "").strip().lower()
    return v in ("1", "true", "yes")


# ---- String-Safe Comment & JSONC Strippers ----

_CPP_TOKEN_RE = re.compile(
    r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*.*?\*/',
    re.DOTALL,
)

def strip_comments(src: str) -> str:
    """Strips C/C++/C# comments while strictly preserving quoted string literals (e.g. 'http://...')."""
    def _repl(m: re.Match) -> str:
        s = m.group(0)
        return s if s[0] in ('"', "'") else " "
    return _CPP_TOKEN_RE.sub(_repl, src)


def parse_jsonc(text: str, path_label: str) -> dict:
    """Parses JSON with optional // /* */ comments and trailing commas (matching C# JsonDocumentOptions)."""
    no_comments = strip_comments(text)
    no_trailing = re.sub(r',(\s*[}\]])', r'\1', no_comments)
    try:
        obj = json.loads(no_trailing)
    except json.JSONDecodeError as ex:
        fail_config(f"Failed to parse {path_label}: {ex}")
    if not isinstance(obj, dict):
        fail_config(f"{path_label} root must be a JSON object")
    return obj


# ---- Fail-Closed UTF-16/UTF-8 Safe Text Reader & UE Package Header Verification ----

def read_text_safe(path: Path) -> str:
    """Reads UTF-8 or UTF-16 (LE/BE with or without BOM) cleanly without corrupting symbols."""
    try:
        raw = path.read_bytes()
    except OSError as ex:
        raise SystemExit(f"[UE59 AutoTrim Error] Unreadable input file {path}: {ex}")
    if raw.startswith(b'\xff\xfe'):
        return raw.decode("utf-16-le", errors="replace").lstrip("\ufeff")
    if raw.startswith(b'\xfe\xff'):
        return raw.decode("utf-16-be", errors="replace").lstrip("\ufeff")
    if raw.startswith(b'\xef\xbb\xbf'):
        return raw[3:].decode("utf-8", errors="replace")
    # Heuristic for BOM-less UTF-16LE/BE text (e.g. Windows INI files)
    sample = raw[:256]
    if len(sample) >= 8 and sample.count(0) > len(sample) // 4:
        even_zeros = sum(1 for i in range(0, len(sample), 2) if sample[i] == 0)
        odd_zeros = sum(1 for i in range(1, len(sample), 2) if sample[i] == 0)
        enc = "utf-16-le" if odd_zeros >= even_zeros else "utf-16-be"
        return raw.decode(enc, errors="replace")
    return raw.decode("utf-8", errors="replace")


# ---- Real UE 5.9 Binary .uasset / .umap Runtime Class & FName Extractor ----

# Strictly editor-only packages (ControlRig & RigVM are RUNTIME modules — NEVER exclude them!)
_EDITOR_ONLY_SCRIPTS = {
    "/Script/UnrealEd", "/Script/BlueprintGraph", "/Script/AnimGraph", "/Script/AnimationModifiers",
    "/Script/AnimationData", "/Script/Persona", "/Script/PropertyEditor", "/Script/EditorFramework",
    "/Script/MeshDescription", "/Script/StaticMeshDescription", "/Script/SkeletalMeshDescription",
}

_UE_PKG_MAGICS = (0x9E2A83C1, 0xC1832A9E)
_ASCII_IDENT_RE = re.compile(rb'[A-Za-z_][A-Za-z0-9_]{2,128}')
_SCRIPT_RE = re.compile(rb'/Script/[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)?')


def inspect_uasset_runtime_symbols(path: Path) -> Tuple[Set[str], Set[str], Set[str]]:
    """
    Fail-closed binary scanner for UE 5.9 .uasset / .umap files.
    Verifies valid UE package magic header (catches Git LFS pointers & unreadable files!).
    Returns (runtime_scripts, runtime_names, raw_scripts).
    """
    try:
        data = path.read_bytes()
    except OSError as ex:
        raise SystemExit(f"[UE59 AutoTrim Error] Unreadable asset {path}: {ex} (refusing to treat unreadable asset as empty)")
    if len(data) < 4:
        raise SystemExit(f"[UE59 AutoTrim Error] Truncated/corrupt UE asset {path} ({len(data)} bytes)")
    if data.startswith(b"version https://git-lfs.github.com/"):
        raise SystemExit(
            f"[UE59 AutoTrim Error] Asset {path} is an unfetched Git LFS pointer! "
            f"Run 'git lfs pull' before auto-trimming (refusing to silently strip dependencies)."
        )
    magic_le = struct.unpack_from("<I", data, 0)[0]
    if magic_le not in _UE_PKG_MAGICS:
        raise SystemExit(
            f"[UE59 AutoTrim Error] Asset {path} lacks valid UE package header (got 0x{magic_le:08x}; "
            f"expected 0x9E2A83C1). Refusing to treat unknown binary as empty."
        )
    raw_scripts = set(m.decode("ascii", errors="ignore") for m in _SCRIPT_RE.findall(data))
    runtime_scripts = set()
    for s in raw_scripts:
        pkg = "/" + "/".join(s.split("/")[1:3]).split(".")[0]
        if pkg in _EDITOR_ONLY_SCRIPTS:
            continue
        runtime_scripts.add(s)
        runtime_scripts.add(pkg)
    names = set(m.decode("ascii", errors="ignore") for m in _ASCII_IDENT_RE.findall(data))
    # UE 5.x UAnimSequence embeds UAnimationSequencerDataModel / AnimSequenceLevelSequenceLink /
    # Default__MovieSceneControlRigParameterSection strictly inside #if WITH_EDITORONLY_DATA (stripped at cook!).
    # Only filter those specific editor-only authoring refs on pure AnimSequence assets (NEVER on AnimBlueprint,
    # ControlRigBlueprint, LevelSequence, or .umap assets!).
    if (
        "/Script/Engine.AnimSequence" in runtime_scripts
        and "AnimationSequencerDataModel" in names
        and "ControlRigBlueprint" not in names
        and "AnimBlueprint" not in names
        and "AnimBlueprintGeneratedClass" not in names
        and "WidgetAnimation" not in names
        and "/Script/UMG" not in runtime_scripts
        and "/Script/LevelSequence.LevelSequence" not in runtime_scripts
    ):
        _anim_ed_only = {
            "/Script/ControlRig",
            "/Script/RigVM",
            "/Script/LevelSequence",
            "/Script/MovieScene",
            "/Script/MovieSceneTracks",
        }
        runtime_scripts = {s for s in runtime_scripts if s not in _anim_ed_only}
    return runtime_scripts, names, raw_scripts


# ---- Real Transitive .uplugin Index & /Script/<Module> -> Plugin Closure ----

_PLUGIN_INDEX_CACHE: Dict[str, dict] = {}


def index_all_plugins(proj_dir: Path) -> dict:
    """
    Scans Engine/Plugins/**/*.uplugin and <Project>/Plugins/**/*.uplugin once to build:
      - plugins: name -> {path, isProject, modules: [{Name, Type}], deps: [depName], enabledByDefault}
      - module_to_plugin: ModuleName -> PluginName
    """
    cache_key = str(proj_dir.resolve())
    if cache_key in _PLUGIN_INDEX_CACHE:
        return _PLUGIN_INDEX_CACHE[cache_key]

    plugins: Dict[str, dict] = {}
    module_to_plugin: Dict[str, str] = {}

    roots = [
        (ENGINE_ROOT / "Engine" / "Plugins", False),
        (proj_dir / "Plugins", True),
    ]
    for root, is_proj in roots:
        if not root.exists():
            continue
        for up in sorted(root.rglob("*.uplugin")):
            pname = up.stem
            try:
                raw = parse_jsonc(read_text_safe(up), str(up))
            except SystemExit:
                continue
            _non_rt = {"Editor", "EditorNoCommandlet", "UncookedOnly", "Program", "Developer", "DeveloperTool"}
            mods = []
            for m in raw.get("Modules", []) or []:
                if isinstance(m, dict) and isinstance(m.get("Name"), str):
                    mods.append({"Name": m["Name"], "Type": str(m.get("Type", "Runtime"))})
                    module_to_plugin[m["Name"]] = pname
            has_runtime = (not mods) or any(m["Type"] not in _non_rt for m in mods)
            deps = []
            for p in (raw.get("Plugins", []) or []):
                if not (isinstance(p, dict) and p.get("Enabled", False) and isinstance(p.get("Name"), str)):
                    continue
                if p.get("Optional", False):
                    continue
                allow = p.get("TargetAllowList")
                if isinstance(allow, list) and allow and not any(t in ("Game", "Client") for t in allow):
                    continue
                deps.append(p["Name"])
            plugins[pname] = {
                "path": up,
                "dir": up.parent,
                "isProject": is_proj,
                "modules": mods,
                "hasRuntime": has_runtime,
                "deps": deps,
                "enabledByDefault": bool(raw.get("EnabledByDefault", False)),
            }

    res = {"plugins": plugins, "module_to_plugin": module_to_plugin}
    _PLUGIN_INDEX_CACHE[cache_key] = res
    return res


def expand_transitive_plugins(seed_plugins: Set[str], disabled_plugins: Set[str], pindex: dict) -> Set[str]:
    """Computes transitive runtime .uplugin dependency closure starting from seed_plugins (respecting disabled_plugins)."""
    plugins = pindex["plugins"]
    out = set(
        p for p in seed_plugins
        if p not in disabled_plugins and (p not in plugins or plugins[p].get("hasRuntime", True))
    )
    queue = list(out)
    while queue:
        cur = queue.pop()
        info = plugins.get(cur)
        if not info:
            continue
        for dep in info["deps"]:
            dep_info = plugins.get(dep)
            if dep_info and not dep_info.get("hasRuntime", True):
                continue
            if dep not in disabled_plugins and dep not in out:
                out.add(dep)
                queue.append(dep)
    return out


# ---- Static 5-Layer Project Capability Rules ----

FEATURE_RULES = {
    # --- Core Renderer Compile-Time Feature Gates (inside ue59_core.wasm / libue59_core.*) ---
    "SKINNING": {
        "kind": "core_define",
        "define": "UE59_FEAT_SKINNING",
        "tier1_effect": "Compiles GPU 96-bone skinning & SLERP animation into core (-DUE59_FEAT_SKINNING=1)",
        "tier2_effect": "Enables/disables ACLPlugin in Auto<Platform>Minimal.json",
        "desc": "96-bone GPU skeletal skinning + quaternion SLERP animation playback",
        "cpp_patterns": [
            r'\bUSkeletalMesh\b', r'\bUSkeletalMeshComponent\b', r'\bUAnimSequence\b',
            r'\bUAnimMontage\b', r'\bUAnimInstance\b', r'\bPlayAnimation\s*\(',
        ],
        "asset_classes": ["/Script/Engine.SkeletalMesh", "/Script/Engine.AnimSequence", "/Script/Engine.AnimMontage"],
        "asset_pairs": [("/Script/Engine", "SkeletalMeshComponent")],
        "plugins": ["ACLPlugin"],
    },
    "LOD_MANAGER": {
        "kind": "core_define",
        "define": "UE59_FEAT_LOD",
        "tier1_effect": "Compiles runtime multi-LOD switching + ShadowMapLOD into core (-DUE59_FEAT_LOD=1)",
        "tier2_effect": "No Tier 2 UBT effect (full UE always includes native LOD managers)",
        "desc": "Automatic runtime multi-LOD mesh switching (screen-size + GPU-tier LODBias + ShadowMapLOD)",
        "cpp_patterns": [
            r'\bUSkeletalMesh\b', r'\bUStaticMesh\b', r'\bSetForcedLOD\b', r'\bForcedLodModel\b',
            r'\bOverrideMinLOD\b', r'\bMinimumLOD\b',
        ],
        "ini_patterns": [r'r\.SkeletalMeshLODBias\b', r'r\.StaticMeshLODDistanceScale\b', r'r\.ForceLOD\b'],
        "asset_classes": ["/Script/Engine.SkeletalMesh", "/Script/Engine.StaticMesh"],
        "asset_pairs": [("/Script/Engine", "SkeletalMeshComponent"), ("/Script/Engine", "StaticMeshComponent")],
    },
    "SHADOWS": {
        "kind": "core_define",
        "define": "UE59_FEAT_SHADOWS",
        "tier1_effect": "Compiles soft PCF shadow map pass into core (-DUE59_FEAT_SHADOWS=1)",
        "tier2_effect": "No Tier 2 UBT effect (full UE renderer controls shadows via CVars/DeviceProfiles)",
        "desc": "2048x2048 16-tap IGN-rotated Poisson hardware PCF soft shadows",
        "cpp_patterns": [
            r'\bCastShadows\s*=\s*true\b', r'\bSetCastShadows?\s*\(\s*true\s*\)',
            r'\bUDirectionalLightComponent\b', r'\bUSpotLightComponent\b',
        ],
        "ini_patterns": [r'r\.ShadowQuality\s*=\s*[1-9]'],
        "asset_classes": ["/Script/Engine.DirectionalLight", "/Script/Engine.DirectionalLightComponent", "/Script/Engine.SpotLightComponent"],
        "asset_pairs": [("/Script/Engine", "DirectionalLightComponent"), ("/Script/Engine", "SpotLightComponent")],
    },
    "PLANAR_REFL": {
        "kind": "core_define",
        "define": "UE59_FEAT_PLANAR_REFL",
        "tier1_effect": "Compiles half-res mirrored planar reflection pass into core (-DUE59_FEAT_PLANAR_REFL=1)",
        "tier2_effect": "No Tier 2 UBT effect (controlled via r.SupportGlobalClipPlane in INI)",
        "desc": "Half-res mirrored planar wet-floor / water reflection pass",
        "cpp_patterns": [r'\bUPlanarReflectionComponent\b', r'\bAPlanarReflection\b', r'\bPlanarReflection\b'],
        "ini_patterns": [r'r\.SupportGlobalClipPlane\s*=\s*(?:True|1)', r'bUsePlanarReflections\s*=\s*True'],
        "asset_classes": ["/Script/Engine.PlanarReflection", "/Script/Engine.PlanarReflectionComponent"],
        "asset_pairs": [("/Script/Engine", "PlanarReflectionComponent")],
    },
    "BLOOM": {
        "kind": "core_define",
        "define": "UE59_FEAT_BLOOM",
        "tier1_effect": "Compiles 4-mip Dual-Kawase physical bloom into core (-DUE59_FEAT_BLOOM=1)",
        "tier2_effect": "No Tier 2 UBT effect (controlled via r.DefaultFeature.Bloom in INI)",
        "desc": "4-mip Dual-Kawase physical HDR bloom (Karis average)",
        "cpp_patterns": [
            r'\bUPostProcessComponent\b', r'\bBloomIntensity\b', r'\bbOverride_BloomIntensity\b', r'\bHDRBloom\b',
        ],
        "ini_patterns": [r'r\.DefaultFeature\.Bloom\s*=\s*(?:True|1)', r'r\.BloomQuality\s*=\s*[1-9]'],
        "asset_classes": ["/Script/Engine.PostProcessVolume", "/Script/Engine.PostProcessComponent"],
        "asset_pairs": [("/Script/Engine", "PostProcessComponent"), ("/Script/Engine", "PostProcessVolume")],
    },
    "EMBED_BRIDGE": {
        "kind": "core_define",
        "define": "UE59_FEAT_EMBED_BRIDGE",
        "tier1_effect": "Compiles host messaging & telemetry bridge into core (-DUE59_FEAT_EMBED_BRIDGE=1)",
        "tier2_effect": "Enables/disables UnrealEmbed plugin when pinned/referenced",
        "desc": "In-app native/WebView messaging bridge (UnrealEmbed / ReactNativeWebView)",
        "modules": ["UnrealEmbed"],
        "plugins": ["UnrealEmbed"],
        "cpp_patterns": [r'\bUUnrealEmbedSubsystem\b', r'\bUnrealEmbed\b'],
    },

    # --- Opt-In Standalone Zero-Import Side-Modules (0 B unless proven/forced) ---
    "CHAOS_PHYSICS": {
        "kind": "side_module",
        "wasm_name": "nano_physics.wasm",
        "src": str(RUNTIME_MODULES / "nano_physics.cpp"),
        "tier1_effect": "Builds & bundles nano_physics side-module (.wasm/.so/.dylib/.a)",
        "tier2_effect": "No Tier 2 UBT flag (Chaos core is always in Engine; use ForceIncludePlugins for ChaosVehiclesPlugin/Fracture)",
        "desc": "Chaos-Lite rigid-body integration, gravity, AABB/ground collision & impulses",
        "modules": ["Chaos", "ChaosVehicles", "GeometryCollectionEngine"],
        "plugins": ["ChaosVehiclesPlugin", "Fracture"],
        "cpp_patterns": [
            r'\bSetSimulatePhysics\s*\(\s*true\s*\)', r'\bAddImpulse\s*\(', r'\bAddForce\s*\(',
            r'\bUProjectileMovementComponent\b', r'\bUPhysicsHandleComponent\b',
            r'\bUCharacterMovementComponent\b', r'\bFChaosScene\b', r'\bUGeometryCollectionComponent\b',
            r'\bLineTraceSingleByChannel\b', r'\bSweepSingleByChannel\b', r'\bOnComponentHit\b',
        ],
        "asset_classes": ["/Script/GeometryCollectionEngine.GeometryCollection", "/Script/FieldSystemEngine.FieldSystem"],
        "asset_pairs": [
            ("/Script/Engine", "bSimulatePhysics"),
            ("/Script/Engine", "ProjectileMovementComponent"),
            ("/Script/Engine", "CharacterMovementComponent"),
        ],
    },
    "NIAGARA_VFX": {
        "kind": "side_module",
        "wasm_name": "nano_particles.wasm",
        "src": str(RUNTIME_MODULES / "nano_particles.cpp"),
        "core_define": "UE59_FEAT_MOTES",
        "tier1_effect": "Builds nano_particles side-module + sets -DUE59_FEAT_MOTES=1 in core",
        "tier2_effect": "Enables/disables Niagara plugin in Auto<Platform>Minimal.json",
        "desc": "Niagara-Lite GPU particle emitter & atmospheric VFX simulation",
        "modules": ["Niagara", "NiagaraCore"],
        "plugins": ["Niagara", "NiagaraFluids"],
        "cpp_patterns": [
            r'\bUNiagaraComponent\b', r'\bUNiagaraSystem\b', r'\bUNiagaraFunctionLibrary\b',
            r'\bUParticleSystemComponent\b', r'\bSpawnSystemAtLocation\b', r'\bSpawnEmitterAtLocation\b',
        ],
        "asset_classes": ["/Script/Niagara.NiagaraSystem", "/Script/Niagara.NiagaraEmitter", "/Script/Engine.ParticleSystem"],
        "asset_pairs": [("/Script/Niagara", "NiagaraComponent"), ("/Script/Niagara", "SpawnSystemAtLocation")],
    },
    "NETWORKING": {
        "kind": "side_module",
        "wasm_name": "nano_net.wasm",
        "src": str(RUNTIME_MODULES / "nano_net.cpp"),
        "js_companion": str(RUNTIME_JS / "nano_net_transport.js"),
        "android_permissions": ["android.permission.INTERNET"],
        "tier1_effect": "Builds nano_net side-module (+ Web transport) and adds android.permission.INTERNET",
        "tier2_effect": "Toggles bCompileNetworking + OnlineSubsystem / OnlineSubsystemUtils plugins",
        "desc": "Multiplayer replication, RPCs, HTTP/WebSockets & Android INTERNET permission",
        "modules": ["Sockets", "Networking", "HTTP", "WebSockets", "OnlineSubsystem", "OnlineSubsystemUtils", "IrisCore", "ReplicationGraph"],
        "plugins": ["OnlineSubsystem", "OnlineSubsystemUtils", "OnlineSubsystemEOS", "OnlineSubsystemSteam", "WebSockets"],
        "cpp_patterns": [
            r'\bbReplicates\s*=\s*true\b', r'\bSetReplicates\s*\(\s*true\s*\)',
            r'\bbNetLoadOnClient\s*=\s*true\b',
            r'UPROPERTY\s*\([^;]*\bReplicated(?:Using)?\b',
            r'UFUNCTION\s*\([^;]*\b(?:Server|Client|NetMulticast)\b',
            r'\bFHttpModule\b', r'\bIHttpRequest\b', r'\bFWebSocketsModule\b', r'\bIWebSocket\b',
            r'\bIOnlineSubsystem\b', r'\bISocketSubsystem\b', r'\bFSocket\b',
            r'\bClientTravel\s*\(', r'\bServerTravel\s*\(',
            r'\bUNetDriver\b', r'\bGetLifetimeReplicatedProps\b',
        ],
        "ini_patterns": [
            r'DefaultPlatformService\s*=\s*(?!Null\b|\s*$)\S+',
            r'NetDriverDefinitions\s*=',
        ],
        "asset_classes": ["/Script/Engine.NetDriver", "/Script/OnlineSubsystem.OnlineSubsystem"],
        "asset_pairs": [("/Script/Engine", "bReplicates")],
    },
    "AUDIO": {
        "kind": "side_module",
        "wasm_name": "nano_audio.wasm",
        "src": str(RUNTIME_MODULES / "nano_audio.cpp"),
        "tier1_effect": "Builds & bundles nano_audio side-module (.wasm/.so/.dylib/.a)",
        "tier2_effect": "Toggles bCompileAudio (and restores full audio decoders when ON)",
        "desc": "Audio playback / procedural WebAudio SFX synth",
        "modules": ["AudioMixer", "MetasoundEngine", "AudioModulation"],
        "plugins": ["Metasound", "SoundUtilities", "Synthesis"],
        "cpp_patterns": [
            r'\bUGameplayStatics::PlaySound', r'\bUGameplayStatics::SpawnSound',
            r'\bUAudioComponent\b', r'\bUSoundWave\b', r'\bUSoundCue\b', r'\bUMetaSoundSource\b',
        ],
        "asset_classes": ["/Script/Engine.SoundWave", "/Script/Engine.SoundCue", "/Script/MetasoundEngine.MetaSoundSource"],
        "asset_pairs": [("/Script/Engine", "PlaySound2D"), ("/Script/Engine", "PlaySoundAtLocation"), ("/Script/Engine", "AudioComponent")],
    },
    "SECONDARY_MOTION": {
        "kind": "side_module",
        "wasm_name": "nano_spring.wasm",
        "src": str(SHRINE_SHOWCASE / "nano_spring.cpp"),
        "tier1_effect": "Builds & bundles nano_spring damped spring/cloth side-module",
        "tier2_effect": "Enables/disables ChaosCloth plugin in Auto<Platform>Minimal.json",
        "desc": "Per-bone damped spring / cloth secondary motion solver",
        "modules": ["ChaosCloth", "ClothingSystemRuntimeNv"],
        "plugins": ["ChaosCloth", "ChaosClothAsset"],
        "cpp_patterns": [r'\bChaosCloth\b', r'\bUChaosClothingSimulationFactory\b', r'\bFAnimNode_AnimDynamics\b', r'\bFAnimNode_SpringController\b'],
        "asset_classes": ["/Script/ChaosCloth.ChaosClothingAsset", "/Script/ClothingSystemRuntimeCommon.ClothingAssetCommon"],
    },

    # --- Tier-2 Escalation / Full-UE Track A UBT Signals ---
    "UI_UMG": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for Slate/UMG)",
        "tier2_effect": "Toggles bCompileFreeType + bCompileHarfBuzz (when I18N_ICU is ON)",
        "desc": "Slate/UMG widget UI or Canvas/TextRender font rendering + FreeType/HarfBuzz shaping",
        "modules": ["UMG", "Slate", "SlateCore", "CommonUI"],
        "plugins": ["CommonUI"],
        "cpp_patterns": [
            r'\bUUserWidget\b', r'\bCreateWidget\s*<', r'\bSCompoundWidget\b', r'\bSNew\s*\(',
            r'\bUFont\b', r'\bDrawText\s*\(', r'\bFCanvasTextItem\b', r'\bUTextRenderComponent\b',
            r'\bGet(?:Small|Medium|Large|Subtitle|Tiny)Font\s*\(',
        ],
        "asset_classes": [
            "/Script/UMGEditor.WidgetBlueprint", "/Script/UMG.WidgetBlueprint",
            "/Script/UMG.UserWidget", "/Script/UMG", "/Script/CommonUI",
            "/Script/Engine.Font", "/Script/Engine.TextRenderComponent",
        ],
        "asset_pairs": [
            ("/Script/UMG", "UserWidget"),
            ("/Script/UMG", "TextBlock"),
            ("/Script/Engine", "TextRenderComponent"),
            ("/Script/Engine", "Font"),
        ],
    },
    "SEQUENCER": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for Sequencer)",
        "tier2_effect": "Toggles bCompileSequencer in Auto<Platform>Minimal.json",
        "desc": "LevelSequence / MovieScene cinematic playback",
        "modules": ["LevelSequence", "MovieScene", "MovieSceneTracks"],
        "plugins": ["LevelSequenceEditor"],
        "cpp_patterns": [r'\bULevelSequence\b', r'\bULevelSequencePlayer\b', r'\bALevelSequenceActor\b'],
        "asset_classes": ["/Script/LevelSequence.LevelSequence", "/Script/LevelSequence", "/Script/MovieScene.MovieScene"],
        "asset_pairs": [
            ("/Script/LevelSequence", "LevelSequence"),
            ("/Script/MovieScene", "MovieScene"),
            ("/Script/MovieSceneTracks", "MovieSceneTrack"),
        ],
    },
    "NAVMESH": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for NavMesh/AI)",
        "tier2_effect": "Toggles bCompileRecast in Auto<Platform>Minimal.json",
        "desc": "Recast NavMesh & AI pathfinding",
        "modules": ["NavigationSystem", "AIModule"],
        "cpp_patterns": [r'\bUNavigationSystemV1\b', r'\bAAIController\b', r'\bMoveToLocation\b', r'\bSimpleMoveTo\w*\b', r'\bUNavigationInvokerComponent\b'],
        "asset_classes": ["/Script/NavigationSystem.RecastNavMesh", "/Script/NavigationSystem.NavMeshBoundsVolume", "/Script/AIModule"],
        "asset_pairs": [
            ("/Script/NavigationSystem", "RecastNavMesh"),
            ("/Script/NavigationSystem", "NavMeshBoundsVolume"),
            ("/Script/AIModule", "AIController"),
        ],
    },
    "LANDSCAPE": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for Landscape/Foliage)",
        "tier2_effect": "Tier 2 escalation signal only (no UBT flag; Landscape is built into Engine)",
        "desc": "Terrain Landscape & Foliage streaming (Tier-2 escalation signal)",
        "modules": ["Landscape", "Foliage"],
        "cpp_patterns": [r'\bALandscape\b', r'\bULandscapeComponent\b'],
        "asset_classes": ["/Script/Landscape.Landscape", "/Script/Landscape"],
        "asset_pairs": [("/Script/Landscape", "LandscapeComponent")],
    },
    "MEDIA": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for MediaPlayer)",
        "tier2_effect": "Toggles bCompileMedia + platform media plugins (AndroidMedia/AvfMedia/WmfMedia)",
        "desc": "Video / MediaPlayer playback",
        "modules": ["MediaAssets", "Media", "MoviePlayer"],
        "plugins": ["AndroidMedia", "AndroidMoviePlayer", "AvfMedia", "AppleMoviePlayer", "BinkMedia", "WmfMedia"],
        "ini_patterns": [r'^\+?StartupMovies\s*=\s*\S+'],
        "cpp_patterns": [r'\bUMediaPlayer\b', r'\bUMediaTexture\b', r'\bUMediaSource\b', r'\bUFileMediaSource\b'],
        "asset_classes": ["/Script/MediaAssets.MediaPlayer", "/Script/MediaAssets.MediaTexture", "/Script/MediaAssets.FileMediaSource", "/Script/MediaAssets"],
        "asset_pairs": [
            ("/Script/MediaAssets", "MediaPlayer"),
            ("/Script/MediaAssets", "MediaTexture"),
            ("/Script/MediaAssets", "FileMediaSource"),
        ],
    },
    "VR_XR": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for OpenXR/VR)",
        "tier2_effect": "Toggles bCompileVR (+ enables OpenXR when pinned or on MetaQuest3 base)",
        "desc": "OpenXR / HeadMountedDisplay stereo rendering",
        "modules": ["HeadMountedDisplay", "XRBase"],
        "plugins": ["OpenXR", "OpenXRMetaQuest", "OculusXR", "XRBase"],
        "cpp_patterns": [r'\bIXRTrackingSystem\b', r'\bUHeadMountedDisplayFunctionLibrary\b'],
        "asset_classes": ["/Script/HeadMountedDisplay", "/Script/HeadMountedDisplay.MotionControllerComponent", "/Script/XRBase", "/Script/OpenXR"],
        "asset_pairs": [
            ("/Script/HeadMountedDisplay", "MotionControllerComponent"),
            ("/Script/HeadMountedDisplay", "HeadMountedDisplayFunctionLibrary"),
        ],
    },
    "I18N_ICU": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect (Nano runtime has no ICU dependency)",
        "tier2_effect": "Toggles bCompileICU (+ WasmPlatform.bICU on Wasm & bCompileHarfBuzz when UI_UMG=true)",
        "desc": "ICU localization & regex engine (kept ON by default on non-Wasm so DeviceProfile CMP_Regex & HarfBuzz work)",
        "cpp_patterns": [r'\bFInternationalization::Get\s*\(\s*\)\.SetCurrentCulture\b', r'\bFRegexPattern\b', r'\bFRegexMatcher\b'],
    },
}

# Capabilities whose ForceInclude actually changes Tier 2 UBT output (used for honest verifier recommendations!)
TIER2_EFFECTIVE_CAPABILITIES = {
    "SKINNING", "EMBED_BRIDGE", "NIAGARA_VFX", "NETWORKING", "AUDIO",
    "SECONDARY_MOTION", "UI_UMG", "SEQUENCER", "NAVMESH", "MEDIA", "VR_XR", "I18N_ICU",
}


# ---- Developer Config Loader (<Project>/Config/AutoTrim.json, fallback Config/WebTreeShake.json) ----

def load_project_config(
    proj_dir: Path,
    platform: str = "Wasm",
    cli_mode: Optional[str] = None,
    cli_force_include: Optional[List[str]] = None,
    cli_force_strip: Optional[List[str]] = None,
    cli_base_profile: Optional[str] = None,
    cli_allow_tier1: bool = False,
    cli_tier1_showcase: bool = False,
    cli_force_include_plugins: Optional[List[str]] = None,
    cli_force_strip_plugins: Optional[List[str]] = None,
) -> dict:
    cfg = {
        "Enabled": True,
        "Mode": "standalone",
        "ForceInclude": [],
        "ForceStrip": [],
        "ForceIncludePlugins": [],
        "ForceStripPlugins": [],
        "DevModeTreeShake": False,
        "StrictRuntimeChecks": True,
        "AllowTier1Nano": False,
        "Tier1ShowcaseOverride": False,
        "Tier1Runtime": "pbr",
        "ExtraAndroidPermissions": [],
        "BaseProfiles": dict(DEFAULT_BASE_PROFILES),
        "TrackABaseProfile": DEFAULT_BASE_PROFILES.get(platform, "WebLowSpecAndroid"),
        "_configFile": None,
    }
    cfg_path = resolve_active_config_path(proj_dir)
    raw_cfg = None
    if cfg_path is not None:
        raw_cfg = parse_jsonc(read_text_safe(cfg_path), str(cfg_path))
        for k, v in raw_cfg.items():
            if k.startswith("//"):
                continue
            if k not in ALLOWED_CONFIG_KEYS:
                near = difflib.get_close_matches(k, sorted(ALLOWED_CONFIG_KEYS), n=1, cutoff=0.6)
                hint = f" Did you mean '{near[0]}'?" if near else ""
                fail_config(
                    f"Unknown key '{k}' in {cfg_path.name}.{hint} "
                    f"Valid keys: {', '.join(sorted(x for x in ALLOWED_CONFIG_KEYS if x != '$schema'))}"
                )
            if k == "$schema":
                continue
            if k == "BaseProfiles":
                if not isinstance(v, dict):
                    fail_config(f"'BaseProfiles' in {cfg_path.name} must be a JSON object mapping platform names to TrimProfile names")
                merged_bp = dict(cfg["BaseProfiles"])
                for pk, pv in v.items():
                    if not isinstance(pv, str) or not re.fullmatch(r'[A-Za-z0-9_.-]+', pv):
                        fail_config(f"Invalid BaseProfiles['{pk}']: {pv!r} in {cfg_path.name}")
                    merged_bp[normalize_ubt_platform(pk)] = pv
                cfg["BaseProfiles"] = merged_bp
            else:
                cfg[k] = v
        cfg["_configFile"] = str(cfg_path)

    # Strict type checks (fail fast with exit 2 instead of silently misinterpreting!)
    for bkey in ("Enabled", "DevModeTreeShake", "StrictRuntimeChecks", "AllowTier1Nano", "Tier1ShowcaseOverride"):
        if not isinstance(cfg[bkey], bool):
            fail_config(f"'{bkey}' in config must be a JSON boolean (got {type(cfg[bkey]).__name__})")
    if not isinstance(cfg["Mode"], str):
        fail_config(f"'Mode' in config must be a string ({', '.join(VALID_MODES)})")
    if not isinstance(cfg["Tier1Runtime"], str) or cfg["Tier1Runtime"].strip().lower() not in VALID_TIER1_RUNTIMES:
        fail_config(f"Invalid 'Tier1Runtime': {cfg['Tier1Runtime']!r}. Valid runtimes: {', '.join(VALID_TIER1_RUNTIMES)}")
    cfg["Tier1Runtime"] = cfg["Tier1Runtime"].strip().lower()
    if not isinstance(cfg["TrackABaseProfile"], str) or not re.fullmatch(r'[A-Za-z0-9_.-]+', cfg["TrackABaseProfile"]):
        fail_config(f"Invalid 'TrackABaseProfile': {cfg['TrackABaseProfile']!r} (must be a plain profile name, no path separators)")
    for lkey in ("ForceInclude", "ForceStrip", "ForceIncludePlugins", "ForceStripPlugins", "ExtraAndroidPermissions"):
        if not isinstance(cfg[lkey], list) or not all(isinstance(x, str) for x in cfg[lkey]):
            fail_config(f"'{lkey}' in config must be a JSON array of strings")

    if cli_allow_tier1:
        cfg["AllowTier1Nano"] = True
    if cli_tier1_showcase:
        cfg["AllowTier1Nano"] = True
        cfg["Tier1ShowcaseOverride"] = True

    # Resolve effective base profile for the requested platform
    resolved_base = cfg["BaseProfiles"].get(platform)
    if platform == "Wasm" and raw_cfg is not None and "TrackABaseProfile" in raw_cfg and "BaseProfiles" not in raw_cfg:
        resolved_base = cfg["TrackABaseProfile"]
    if not resolved_base:
        resolved_base = DEFAULT_BASE_PROFILES.get(platform, "WebLowSpecAndroid")
    cfg["TrackABaseProfile"] = resolved_base

    # Precedence (lowest -> highest): Config -> Env -> CLI -> Global kill-switch
    if not cfg["Enabled"]:
        cfg["Mode"] = "off"

    env_mode = (os.environ.get("UE_AUTO_TRIM_MODE") or os.environ.get("UE_WEB_TREE_SHAKE_MODE") or "").strip().lower()
    if env_mode:
        cfg["Mode"] = env_mode

    if cli_base_profile:
        if not re.fullmatch(r'[A-Za-z0-9_.-]+', cli_base_profile):
            fail_config(f"Invalid --base-profile: {cli_base_profile!r}")
        cfg["TrackABaseProfile"] = cli_base_profile
        cfg["BaseProfiles"][platform] = cli_base_profile
    if cli_mode:
        cfg["Mode"] = cli_mode.strip().lower()
    if cli_force_include:
        cfg["ForceInclude"] = list(dict.fromkeys(list(cfg["ForceInclude"]) + cli_force_include))
    if cli_force_strip:
        cfg["ForceStrip"] = list(dict.fromkeys(list(cfg["ForceStrip"]) + cli_force_strip))
    if cli_force_include_plugins:
        cfg["ForceIncludePlugins"] = list(dict.fromkeys(list(cfg["ForceIncludePlugins"]) + cli_force_include_plugins))
    if cli_force_strip_plugins:
        cfg["ForceStripPlugins"] = list(dict.fromkeys(list(cfg["ForceStripPlugins"]) + cli_force_strip_plugins))

    if is_truthy_env("UE_DISABLE_AUTO_TRIM") or is_truthy_env("UE_DISABLE_WEB_TREE_SHAKE"):
        cfg["Enabled"] = False
        cfg["Mode"] = "off"

    cfg["Mode"] = cfg["Mode"].strip().lower()
    if cfg["Mode"] not in VALID_MODES:
        fail_config(f"Invalid AutoTrim Mode '{cfg['Mode']}'. Valid modes: {', '.join(VALID_MODES)}")

    # Validate capability names strictly (with "Did you mean?" suggestions!)
    for field in ("ForceInclude", "ForceStrip"):
        normalized = []
        for item in cfg[field]:
            key = item.strip().upper()
            if not key:
                continue
            if key not in FEATURE_RULES:
                near = difflib.get_close_matches(key, list(FEATURE_RULES.keys()), n=1, cutoff=0.55)
                hint = f" Did you mean '{near[0]}'?" if near else ""
                fail_config(
                    f"Unknown capability '{item}' in {field}.{hint} Valid capabilities: {', '.join(FEATURE_RULES.keys())}"
                )
            if key not in normalized:
                normalized.append(key)
        cfg[field] = normalized

    for pfield in ("ForceIncludePlugins", "ForceStripPlugins"):
        pnorm = []
        for item in cfg[pfield]:
            nm = item.strip()
            if not nm:
                continue
            if not re.fullmatch(r'[A-Za-z0-9_.-]+', nm):
                fail_config(f"Invalid plugin name '{item}' in {pfield}")
            if nm not in pnorm:
                pnorm.append(nm)
        cfg[pfield] = pnorm

    conflict = set(cfg["ForceInclude"]) & set(cfg["ForceStrip"])
    if conflict:
        fail_config(f"Capability listed in both ForceInclude and ForceStrip: {', '.join(sorted(conflict))}")

    pconflict = set(cfg["ForceIncludePlugins"]) & set(cfg["ForceStripPlugins"])
    if pconflict:
        fail_config(f"Plugin listed in both ForceIncludePlugins and ForceStripPlugins: {', '.join(sorted(pconflict))}")

    if cfg["Mode"] == "shared-core":
        bad_strips = [f for f in cfg["ForceStrip"] if FEATURE_RULES[f]["kind"] == "core_define"]
        if bad_strips:
            fail_config(
                f"Cannot ForceStrip core gate(s) {', '.join(bad_strips)} when Mode='shared-core' "
                f"(shared-core pins all core gates for cross-game HTTP caching; switch Mode to 'standalone' or remove them from ForceStrip)."
            )

    return cfg


def analyze_uproject(
    uproject_path: Path,
    cli_mode: Optional[str] = None,
    cli_force_include: Optional[List[str]] = None,
    cli_force_strip: Optional[List[str]] = None,
    cli_base_profile: Optional[str] = None,
    platform: str = "Wasm",
    cli_allow_tier1: bool = False,
    cli_tier1_showcase: bool = False,
    cli_force_include_plugins: Optional[List[str]] = None,
    cli_force_strip_plugins: Optional[List[str]] = None,
) -> dict:
    platform = normalize_ubt_platform(platform)
    uproject_path = uproject_path.resolve()
    proj_dir = uproject_path.parent
    proj_name = uproject_path.stem
    uproj = parse_jsonc(read_text_safe(uproject_path), str(uproject_path))
    cfg = load_project_config(
        proj_dir, platform, cli_mode, cli_force_include, cli_force_strip, cli_base_profile,
        cli_allow_tier1=cli_allow_tier1, cli_tier1_showcase=cli_tier1_showcase,
        cli_force_include_plugins=cli_force_include_plugins,
        cli_force_strip_plugins=cli_force_strip_plugins,
    )
    pindex = index_all_plugins(proj_dir)

    evidence: Dict[str, List[dict]] = {k: [] for k in FEATURE_RULES}
    dynamic_load_warnings: List[dict] = []
    tier1_blockers: List[str] = []
    discovered_script_modules: Set[str] = set()
    discovered_build_modules: Set[str] = set()

    def add_ev(feat: str, source: str, detail: str):
        if len(evidence[feat]) < 8:
            evidence[feat].append({"source": source, "detail": detail})

    def add_blocker(reason: str):
        if reason not in tier1_blockers and len(tier1_blockers) < 16:
            tier1_blockers.append(reason)

    # Identify Editor/Program modules from BOTH .uproject AND project .uplugin descriptors!
    _NON_RUNTIME_MOD_TYPES = {"Editor", "EditorNoCommandlet", "UncookedOnly", "Program", "Developer", "DeveloperTool"}
    editor_only_modules = {
        mod["Name"] for mod in uproj.get("Modules", [])
        if mod.get("Type") in _NON_RUNTIME_MOD_TYPES
    }
    runtime_proj_modules = [
        mod["Name"] for mod in uproj.get("Modules", [])
        if mod.get("Type") not in _NON_RUNTIME_MOD_TYPES and isinstance(mod.get("Name"), str)
    ]
    if runtime_proj_modules:
        add_blocker(f"Runtime C++ project module(s): {', '.join(runtime_proj_modules)}")

    # Layer 1: .uproject Plugins (respecting Enabled: false!) + Transitive .uplugin Closure
    explicit_enabled_plugins = {pl["Name"] for pl in uproj.get("Plugins", []) if pl.get("Enabled", False)}
    explicit_disabled_plugins = {pl["Name"] for pl in uproj.get("Plugins", []) if not pl.get("Enabled", True)}

    # Also auto-include project plugins under <Project>/Plugins unless explicitly disabled in .uproject
    project_plugin_seeds = set(explicit_enabled_plugins)
    for pname, info in pindex["plugins"].items():
        if info["isProject"] and pname not in explicit_disabled_plugins:
            project_plugin_seeds.add(pname)
            for m in info["modules"]:
                if m["Type"] in _NON_RUNTIME_MOD_TYPES:
                    editor_only_modules.add(m["Name"])

    enabled_plugins = expand_transitive_plugins(project_plugin_seeds, explicit_disabled_plugins, pindex)

    uproj_deps = {
        d for mod in uproj.get("Modules", [])
        if mod.get("Name") not in editor_only_modules
        for d in mod.get("AdditionalDependencies", [])
    }
    discovered_build_modules |= uproj_deps
    for feat, rule in FEATURE_RULES.items():
        for pl in rule.get("plugins", []):
            if pl in enabled_plugins:
                add_ev(feat, uproject_path.name, f"Plugin enabled (direct/transitive): {pl}")
        for dep in rule.get("modules", []):
            if dep in uproj_deps:
                add_ev(feat, uproject_path.name, f"AdditionalDependency: {dep}")

    # Collect runtime Source & Content roots (project + platform extensions + ONLY enabled project Plugins!)
    source_roots = [proj_dir / "Source", proj_dir / "Platforms" / platform / "Source"]
    content_roots = [proj_dir / "Content"]
    for pname in sorted(enabled_plugins):
        info = pindex["plugins"].get(pname)
        if not info or not info["isProject"]:
            continue
        pdir = info["dir"]
        if (pdir / "Source").exists():
            source_roots.append(pdir / "Source")
        if (pdir / "Content").exists():
            content_roots.append(pdir / "Content")

    runtime_mod_names_lower = {m.lower() for m in runtime_proj_modules}
    for pname in enabled_plugins:
        info = pindex["plugins"].get(pname)
        if info and info["isProject"]:
            for m in info["modules"]:
                if m["Type"] not in _NON_RUNTIME_MOD_TYPES:
                    runtime_mod_names_lower.add(m["Name"].lower())

    def is_editor_path(p: Path) -> bool:
        try:
            rel_parts = [pt.lower() for pt in p.relative_to(proj_dir).parts]
        except ValueError:
            rel_parts = [p.name.lower()]
        name_l = p.name.lower()
        if name_l.endswith("editor.build.cs") or name_l.endswith("editor.target.cs"):
            return True
        for em in editor_only_modules:
            if em.lower() in rel_parts or name_l == f"{em.lower()}.build.cs":
                return True
        # Only treat top-level Source/<ModuleDir>/ as editor-only (NOT runtime subfolders like CharacterEditor/)
        for idx, pt in enumerate(rel_parts):
            if pt == "editor":
                return True
            if pt == "source" and idx + 1 < len(rel_parts):
                mod_dir = rel_parts[idx + 1]
                if mod_dir.endswith("editor") and mod_dir not in runtime_mod_names_lower:
                    return True
        return False

    # Layer 2: Runtime *.Build.cs Module Dependencies (matches Public/PrivateDependencyModuleNames, DynamicallyLoaded, +=, [...], etc.)
    dep_block_re = re.compile(
        r'(?:(?:Public|Private)(?:Dependency|IncludePath)ModuleNames'
        r'|DynamicallyLoadedModuleNames|CircularlyReferencedDependentModules)'
        r'\s*(?:\.Add(?:Range)?\s*\(([^;]+)\)|\+=\s*([^;]+))',
        re.DOTALL,
    )
    for sroot in source_roots:
        if not sroot.exists():
            continue
        for bcs in sorted(sroot.rglob("*.Build.cs")):
            if is_editor_path(bcs):
                continue
            rel = str(bcs.relative_to(proj_dir))
            txt = strip_comments(read_text_safe(bcs))
            quoted = set()
            for bm in dep_block_re.finditer(txt):
                grp = bm.group(1) or bm.group(2) or ""
                quoted |= set(re.findall(r'"([A-Za-z0-9_]+)"', grp))
            discovered_build_modules |= quoted
            for feat, rule in FEATURE_RULES.items():
                for mod in rule.get("modules", []):
                    if mod in quoted:
                        add_ev(feat, rel, f"Build.cs dependency: \"{mod}\"")

    # Layer 3: Platform-Aware Config INI Hierarchy (Default*.ini -> Config/<Platform>/*.ini -> Platforms/<Platform>/Config/*.ini)
    ini_files: List[Path] = []
    cfg_dir = proj_dir / "Config"
    if cfg_dir.exists():
        ini_files += sorted(p for p in cfg_dir.glob("*.ini") if p.is_file())
        plat_cfg = cfg_dir / platform
        if plat_cfg.is_dir():
            ini_files += sorted(plat_cfg.rglob("*.ini"))
    plat_ext_cfg = proj_dir / "Platforms" / platform / "Config"
    if plat_ext_cfg.is_dir():
        ini_files += sorted(plat_ext_cfg.rglob("*.ini"))

    i18n_presets: List[str] = []
    staged_cultures: List[str] = []
    mobile_shading_path: Optional[int] = None
    supports_vulkan_sm5 = False
    has_state_tree = "GameplayStateTree" in enabled_plugins or "StateTree" in enabled_plugins
    for ini in ini_files:
        rel = str(ini.relative_to(proj_dir))
        for lineno, ln in enumerate(read_text_safe(ini).splitlines(), 1):
            s = ln.strip()
            if not s or s.startswith(";") or s.startswith("#"):
                continue
            if s.startswith("-") or s.startswith("!"):
                continue
            mp = re.match(r'^InternationalizationPreset\s*=\s*([A-Za-z0-9_]+)', s, re.IGNORECASE)
            if mp:
                i18n_presets.append(mp.group(1))
            mc = re.match(r'^\+?CulturesToStage\s*=\s*([A-Za-z0-9_-]+)', s, re.IGNORECASE)
            if mc:
                staged_cultures.append(mc.group(1))
            ms = re.match(r'^r\.Mobile\.ShadingPath\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
            if ms:
                mobile_shading_path = int(ms.group(1))
            mv = re.match(r'^bSupportsVulkanSM5\s*=\s*(True|False|1|0)\b', s, re.IGNORECASE)
            if mv:
                supports_vulkan_sm5 = mv.group(1).lower() in ("true", "1")
            for sm in re.finditer(r'/Script/([A-Za-z0-9_]+)\b', s):
                ini_mod = sm.group(1)
                if f"/Script/{ini_mod}" not in _EDITOR_ONLY_SCRIPTS:
                    discovered_script_modules.add(ini_mod)
            for feat, rule in FEATURE_RULES.items():
                for pat in rule.get("ini_patterns", []):
                    if re.search(pat, s, re.IGNORECASE):
                        add_ev(feat, f"{rel}:{lineno}", s[:90])

    # Layer 4: Runtime Source C++ / ObjC++ Symbol, Gameplay & Dynamic-Load Usage
    _SRC_EXTS = {".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl", ".inc", ".c", ".m", ".mm"}
    _DYN_LOAD_RE = re.compile(
        r'\b(?:StaticLoadObject|StaticLoadClass|LoadObject\s*<|LoadClass\s*<'
        r'|FModuleManager::(?:Get\s*\(\s*\)\s*\.\s*)?LoadModule(?:Checked|Ptr)?'
        r'|FStreamableManager|ConstructorHelpers::F(?:Object|Class)Finder'
        r'|TSoftObjectPtr\s*<|TSoftClassPtr\s*<|FSoftObjectPath)\b'
    )
    _UE_GAMEPLAY_CPP_RE = re.compile(r'\b(?:AGameModeBase|AGameMode|ACharacter|APawn|UAbilitySystemComponent|UEnhancedInputComponent)\b')
    for sroot in source_roots:
        if not sroot.exists():
            continue
        for cf in sorted(sroot.rglob("*")):
            if cf.suffix.lower() not in _SRC_EXTS or is_editor_path(cf):
                continue
            rel = str(cf.relative_to(proj_dir))
            clean = strip_comments(read_text_safe(cf))
            if "StateTree" in clean:
                has_state_tree = True
            mg = _UE_GAMEPLAY_CPP_RE.search(clean)
            if mg:
                add_blocker(f"UE gameplay C++ ({rel}: {mg.group(0)})")
            md = _DYN_LOAD_RE.search(clean)
            if md and len(dynamic_load_warnings) < 12:
                dynamic_load_warnings.append({"source": rel, "detail": f"Dynamic/soft load: {md.group(0)}"})
            for feat, rule in FEATURE_RULES.items():
                for pat in rule.get("cpp_patterns", []):
                    m = re.search(pat, clean)
                    if m:
                        add_ev(feat, rel, f"C++ symbol: {m.group(0).strip()[:64]}")
                        break

    # Layer 5: Content/**/*.{uasset,umap} Fail-Closed Binary Runtime Class & /Script/<Module> Scanner
    scanned_assets = 0
    _TIER1_UNSUPPORTED_SCRIPTS = {
        "/Script/Engine.BlueprintGeneratedClass": "Blueprint VM logic",
        "/Script/GameplayAbilities": "GameplayAbilities (GAS)",
        "/Script/StateTreeModule": "StateTree",
        "/Script/GameplayStateTreeModule": "GameplayStateTree",
        "/Script/PCG": "PCG",
        "/Script/ControlRig": "ControlRig",
        "/Script/RigVM": "RigVM",
        "/Script/HairStrandsCore": "Hair/Groom",
        "/Script/ChaosVehicles": "ChaosVehicles",
    }
    for croot in content_roots:
        if not croot.exists():
            continue
        for af in sorted(croot.rglob("*")):
            if af.suffix.lower() not in (".uasset", ".umap"):
                continue
            scanned_assets += 1
            rel = str(af.relative_to(proj_dir))
            scripts, names, _ = inspect_uasset_runtime_symbols(af)
            for sc in scripts:
                if sc.startswith("/Script/"):
                    mod_name = sc[len("/Script/"):].split(".")[0]
                    if mod_name:
                        discovered_script_modules.add(mod_name)
            if any("/Script/StateTree" in sc or "/Script/GameplayStateTree" in sc for sc in scripts):
                has_state_tree = True
            for u_sc, u_label in _TIER1_UNSUPPORTED_SCRIPTS.items():
                if u_sc in scripts:
                    add_blocker(f"{u_label} ({rel})")
            for feat, rule in FEATURE_RULES.items():
                matched = False
                for cls in rule.get("asset_classes", []):
                    if cls in scripts:
                        add_ev(feat, rel, f"Asset runtime class: {cls}")
                        matched = True
                        break
                if not matched:
                    for pkg, nm in rule.get("asset_pairs", []):
                        if pkg in scripts and nm in names:
                            add_ev(feat, rel, f"Asset package+symbol: {pkg}::{nm}")
                            break

    # Map EVERY discovered /Script/<Module> & Build.cs module + ForceIncludePlugins to its owning Engine/Project plugin!
    mod_to_plugin = pindex["module_to_plugin"]
    force_stripped_plugins: Set[str] = set(cfg.get("ForceStripPlugins", []))
    for cap in cfg.get("ForceStrip", []):
        force_stripped_plugins |= set(FEATURE_RULES[cap].get("plugins", []))
    effective_disabled_plugins = explicit_disabled_plugins | force_stripped_plugins

    inferred_plugins: Set[str] = set(enabled_plugins) | set(cfg.get("ForceIncludePlugins", []))
    for mod in (discovered_script_modules | discovered_build_modules):
        owner = mod_to_plugin.get(mod)
        if owner and owner not in effective_disabled_plugins:
            inferred_plugins.add(owner)
    required_plugins = sorted(expand_transitive_plugins(inferred_plugins, effective_disabled_plugins, pindex))

    # Conservative I18N_ICU rule:
    # On NON-WASM platforms, LegacyRegex.cpp compiles dead no-op regex stubs when bCompileICU=false,
    # breaking DeviceProfile CMP_Regex rules & HarfBuzz! So keep I18N_ICU ON by default on non-Wasm!
    non_en_cultures = [c for c in staged_cultures if not c.lower().startswith("en")]
    non_en_presets = [p for p in i18n_presets if p.lower() != "english"]
    explicit_en_only = bool(i18n_presets) and not non_en_presets and not non_en_cultures and not evidence["I18N_ICU"]
    if platform != "Wasm":
        if not evidence["I18N_ICU"]:
            add_ev("I18N_ICU", f"Platform:{platform}", "Kept ON for native DeviceProfile CMP_Regex & HarfBuzz safety (ForceStrip to override)")
    else:
        if non_en_presets:
            add_ev("I18N_ICU", "Config/*.ini", f"InternationalizationPreset={non_en_presets[0]}")
        elif non_en_cultures:
            add_ev("I18N_ICU", "Config/*.ini", f"Non-English CulturesToStage={non_en_cultures[0]}")
        elif not explicit_en_only and not evidence["I18N_ICU"]:
            add_ev("I18N_ICU", "Default safe keep", "No English-only InternationalizationPreset declared")

    # MetaQuest3 base profile implies VR/XR unless explicitly ForceStripped
    if cfg.get("TrackABaseProfile") == "MetaQuest3" and not evidence["VR_XR"]:
        add_ev("VR_XR", "BaseProfile:MetaQuest3", "Standalone XR base profile requires OpenXR/VR")

    # Compute RAW Tier-2 capability triggers BEFORE ForceStrip (so ForceStrip can never fake Tier-1 eligibility!)
    raw_tier2_caps = [
        feat for feat, rule in FEATURE_RULES.items()
        if rule["kind"] == "ubt_only" and rule.get("escalates_tier2", True) and len(evidence[feat]) > 0
    ]
    for cap in raw_tier2_caps:
        add_blocker(f"Full-UE subsystem: {cap}")

    # Resolve final capability decisions
    mode = cfg["Mode"]
    decisions = {}
    enabled = {}
    for feat, rule in FEATURE_RULES.items():
        if mode == "off":
            enabled[feat] = True
            decisions[feat] = "MODE_OFF (ALL ON)"
        elif feat in cfg["ForceInclude"]:
            enabled[feat] = True
            decisions[feat] = "FORCED ON"
            add_ev(feat, "AutoTrim.json / CLI", "Explicit ForceInclude override")
        elif feat in cfg["ForceStrip"]:
            enabled[feat] = False
            decisions[feat] = "FORCED OFF (0 B)"
        elif mode == "shared-core" and rule["kind"] == "core_define":
            enabled[feat] = True
            decisions[feat] = "SHARED CORE (PINNED)"
        elif len(evidence[feat]) > 0:
            enabled[feat] = True
            decisions[feat] = "INCLUDED"
        else:
            enabled[feat] = False
            decisions[feat] = "STRIPPED (0 B)"

    if mode in ("shared-core", "off"):
        core_defines = {
            "UE59_FEAT_SKINNING": 1,
            "UE59_FEAT_LOD": 1,
            "UE59_FEAT_SHADOWS": 1,
            "UE59_FEAT_PLANAR_REFL": 1,
            "UE59_FEAT_BLOOM": 1,
            "UE59_FEAT_MOTES": 1,
            "UE59_FEAT_EMBED_BRIDGE": 1,
        }
    else:
        core_defines = {
            "UE59_FEAT_SKINNING": 1 if enabled["SKINNING"] else 0,
            "UE59_FEAT_LOD": 1 if enabled["LOD_MANAGER"] else 0,
            "UE59_FEAT_SHADOWS": 1 if enabled["SHADOWS"] else 0,
            "UE59_FEAT_PLANAR_REFL": 1 if enabled["PLANAR_REFL"] else 0,
            "UE59_FEAT_BLOOM": 1 if enabled["BLOOM"] else 0,
            "UE59_FEAT_MOTES": 1 if enabled["NIAGARA_VFX"] else 0,
            "UE59_FEAT_EMBED_BRIDGE": 1 if enabled["EMBED_BRIDGE"] else 0,
        }

    side_modules = [
        feat for feat, rule in FEATURE_RULES.items()
        if rule["kind"] == "side_module" and enabled[feat]
    ]
    android_permissions = list(cfg["ExtraAndroidPermissions"])
    for feat in side_modules:
        for perm in FEATURE_RULES[feat].get("android_permissions", []):
            if perm not in android_permissions:
                android_permissions.append(perm)

    # STRICT Fail-Closed Tier 1 Allowlist Gate:
    # Every standard UE project defaults to TIER_2_FULL_UE_SHAKEN unless it explicitly opts into Tier 1 Nano
    # AND either has zero UE gameplay/subsystem blockers OR explicitly sets Tier1ShowcaseOverride!
    if cfg["AllowTier1Nano"] and (not tier1_blockers or cfg["Tier1ShowcaseOverride"]):
        recommended_tier = "TIER_1_NANO_GROWN"
    else:
        recommended_tier = "TIER_2_FULL_UE_SHAKEN"
        if not cfg["AllowTier1Nano"] and not tier1_blockers:
            add_blocker("Explicit opt-in required (set AllowTier1Nano: true or --allow-tier1-nano for standalone Nano runtime)")

    return {
        "project": proj_name,
        "uproject": str(uproject_path),
        "platform": platform,
        "config": cfg,
        "mode": mode,
        "recommendedTier": recommended_tier,
        "tier2EscalationReasons": tier1_blockers,
        "scannedAssets": scanned_assets,
        "enabled": enabled,
        "decisions": decisions,
        "evidence": evidence,
        "dynamicLoadWarnings": dynamic_load_warnings,
        "requiredPlugins": required_plugins,
        "forceStrippedPlugins": sorted(force_stripped_plugins),
        "explicitEnabledPlugins": sorted(explicit_enabled_plugins),
        "discoveredScriptModules": sorted(discovered_script_modules),
        "coreDefines": core_defines,
        "sideModules": side_modules,
        "androidPermissions": android_permissions,
        "projectHints": {
            "explicitEnglishOnly": explicit_en_only,
            "mobileShadingPath": mobile_shading_path,
            "mobileShadingPathZero": mobile_shading_path == 0,
            "supportsVulkanSM5": supports_vulkan_sm5,
            "hasStateTree": has_state_tree,
        },
    }


def compute_project_fingerprint(proj_dir: Path) -> str:
    """Computes a stable content/source/config/plugins fingerprint (excluding build intermediates & Auto*.json outputs)."""
    h = hashlib.sha256()
    roots = [proj_dir / "Config", proj_dir / "Source", proj_dir / "Plugins", proj_dir / "Content", proj_dir / "Platforms"]
    _SKIP_DIRS = {"__pycache__", "Intermediate", "Binaries", "Saved", "DerivedDataCache", ".git"}
    for up in sorted(proj_dir.glob("*.uproject")):
        st = up.stat()
        h.update(f"{up.name}:{st.st_size}:{st.st_mtime_ns}\n".encode())
    for root in roots:
        if not root.exists():
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = sorted(d for d in dirnames if d not in _SKIP_DIRS)
            dp = Path(dirpath)
            for fn in sorted(filenames):
                p = dp / fn
                try:
                    rel = p.relative_to(proj_dir)
                except ValueError:
                    continue
                # Exclude auto-generated TrimProfiles (Config/TrimProfiles/Auto*.json) to prevent self-invalidation!
                if len(rel.parts) == 3 and rel.parts[0] == "Config" and rel.parts[1] == "TrimProfiles" and fn.startswith("Auto") and fn.endswith(".json"):
                    continue
                try:
                    st = p.stat()
                    h.update(f"{rel.as_posix()}:{st.st_size}:{st.st_mtime_ns}\n".encode())
                except OSError:
                    pass
    return h.hexdigest()


def get_blocked_auto_plugins(enabled_caps: dict, platform: str, profile_dict: Optional[dict] = None) -> Set[str]:
    """Shared blocklist for generator & post-cook verifier (never auto-add incompatible/disabled-subsystem plugins)."""
    blocked: Set[str] = set()
    if not enabled_caps.get("NETWORKING", True):
        blocked.add("UdpMessaging")
    if profile_dict is not None and profile_dict.get("bCompileRewindDebuggerSupport") is False:
        blocked.add("GameplayInsights")
    if platform in ("Android", "IOS", "Wasm"):
        blocked.add("PythonScriptPlugin")
    return blocked


# ---- Unified Cross-Platform UBT AutoTrimProfile Generator (Web + Android + iOS + Mac + Win64 + Linux) ----

def resolve_base_profile_path(proj_dir: Path, base_name: str) -> Path:
    candidates = [
        proj_dir / "Config" / "TrimProfiles" / f"{base_name}.json",
        ENGINE_ROOT / "Engine" / "Config" / "TrimProfiles" / f"{base_name}.json",
    ]
    for c in candidates:
        if c.is_file():
            return c
    fail_config(f"Base TrimProfile '{base_name}' not found (checked {', '.join(str(c) for c in candidates)})")


def generate_ubt_auto_trim_profile(analysis: dict, platform: Optional[str] = None) -> dict:
    plat = normalize_ubt_platform(platform or analysis.get("platform") or "Wasm")
    en = analysis["enabled"]
    cfg = analysis["config"]
    hints = analysis.get("projectHints", {})
    proj_dir = Path(analysis["uproject"]).parent
    pindex = index_all_plugins(proj_dir)
    base_name = cfg.get("TrackABaseProfile") or DEFAULT_BASE_PROFILES.get(plat, "WebLowSpecAndroid")
    base_path = resolve_base_profile_path(proj_dir, base_name)
    profile = parse_jsonc(read_text_safe(base_path), str(base_path))

    # Mode=off returns base profile cleanly untouched
    if analysis["mode"] == "off":
        return profile

    force_stripped_plugins: Set[str] = set(analysis.get("forceStrippedPlugins", []))
    blocked_auto_plugins = get_blocked_auto_plugins(en, plat, profile)
    skipped_plugins: List[str] = []

    def mutate_plugin_list(plist: List[str]):
        def ensure_plugin(name: str, want: bool, add_if_missing: bool = True):
            if name in force_stripped_plugins:
                if name in plist:
                    plist.remove(name)
                return
            if want and add_if_missing and name not in plist:
                plist.append(name)
            elif not want and name in plist:
                plist.remove(name)

        ensure_plugin("ACLPlugin", en["SKINNING"])
        ensure_plugin("Niagara", en["NIAGARA_VFX"])
        ensure_plugin("ChaosCloth", en["SECONDARY_MOTION"])
        ensure_plugin("UnrealEmbed", en["EMBED_BRIDGE"], add_if_missing=("EMBED_BRIDGE" in cfg.get("ForceInclude", [])))
        ensure_plugin("OnlineSubsystem", en["NETWORKING"])
        ensure_plugin("OnlineSubsystemUtils", en["NETWORKING"])
        ensure_plugin("AndroidMedia", en["MEDIA"], add_if_missing=(plat == "Android"))
        ensure_plugin("AndroidMoviePlayer", en["MEDIA"], add_if_missing=(plat == "Android"))
        ensure_plugin("AvfMedia", en["MEDIA"], add_if_missing=(plat in ("IOS", "Mac")))
        ensure_plugin("AppleMoviePlayer", en["MEDIA"], add_if_missing=(plat in ("IOS", "Mac")))
        ensure_plugin("WmfMedia", en["MEDIA"], add_if_missing=(plat == "Win64"))
        if en["VR_XR"] and ("VR_XR" in cfg.get("ForceInclude", []) or base_name == "MetaQuest3") and "OpenXR" in pindex["plugins"]:
            ensure_plugin("OpenXR", True)
        if not hints.get("hasStateTree", True) and "GameplayStateTree" in plist:
            plist.remove("GameplayStateTree")
        # Preserve EVERY Engine/Project plugin proven required by /Script/<Mod>, Build.cs, INI, ForceIncludePlugins,
        # or transitive .uplugin deps — while strictly honoring ForceStrip & blocked_auto_plugins!
        for req_pl in analysis.get("requiredPlugins", []):
            if req_pl in force_stripped_plugins:
                continue
            if req_pl in blocked_auto_plugins and req_pl not in cfg.get("ForceIncludePlugins", []):
                if req_pl not in skipped_plugins:
                    skipped_plugins.append(req_pl)
                continue
            if req_pl not in plist:
                plist.append(req_pl)
        for fp in force_stripped_plugins:
            if fp in plist:
                plist.remove(fp)

    # Merge root EnablePlugins & per-platform EnablePlugins cleanly without clobbering platform selectors!
    root_plugins = list(profile.get("EnablePlugins", ["EnhancedInput"]))
    mutate_plugin_list(root_plugins)
    profile["EnablePlugins"] = root_plugins

    if force_stripped_plugins:
        dis = list(profile.get("DisablePlugins", []))
        for fp in sorted(force_stripped_plugins):
            if fp not in dis:
                dis.append(fp)
        profile["DisablePlugins"] = dis

    if skipped_plugins:
        analysis["skippedPlugins"] = sorted(skipped_plugins)

    plat_block = profile.get("Platforms", {}).get(plat)
    if isinstance(plat_block, dict) and isinstance(plat_block.get("EnablePlugins"), list):
        p_plugins = list(plat_block["EnablePlugins"])
        for mp in ("AndroidMedia", "AndroidMoviePlayer", "AvfMedia", "AppleMoviePlayer", "WmfMedia"):
            if not en["MEDIA"] and mp in p_plugins:
                p_plugins.remove(mp)
        if not en["NIAGARA_VFX"] and "Niagara" in p_plugins:
            p_plugins.remove("Niagara")
        for fp in force_stripped_plugins:
            if fp in p_plugins:
                p_plugins.remove(fp)
        plat_block["EnablePlugins"] = p_plugins

    active_list = [k for k, v in en.items() if v]
    profile["Description"] = (
        f"AUTO-GENERATED by ue59_auto_trim.py for {analysis['project']} "
        f"(platform={plat}, mode={analysis['mode']}, tier={analysis['recommendedTier']}, base={base_name}). "
        f"Active capabilities: {', '.join(active_list) if active_list else 'MinimalStatic'}"
    )
    profile["bCompileNetworking"] = bool(en["NETWORKING"])
    profile["bCompileAudio"] = bool(en["AUDIO"])
    profile["bCompileSequencer"] = bool(en["SEQUENCER"])
    profile["bCompileVR"] = bool(en["VR_XR"])
    profile["bCompileMedia"] = bool(en["MEDIA"])
    profile["bCompileRecast"] = bool(en["NAVMESH"])
    profile["bCompileFreeType"] = bool(en["UI_UMG"])
    profile["bCompileHarfBuzz"] = bool(en["UI_UMG"] and en["I18N_ICU"])
    profile["bCompileICU"] = bool(en["I18N_ICU"])

    # Wasm: UEBuildWasm.cs derives bCompileICU strictly from WasmPlatform.bICU — keep it in sync!
    if plat == "Wasm":
        wasm_plat = profile.setdefault("Platforms", {}).setdefault("Wasm", {}).setdefault("WasmPlatform", {})
        if isinstance(wasm_plat, dict):
            wasm_plat["bICU"] = bool(en["I18N_ICU"])

    # Mobile forward-only renderer: NEVER force on when Vulkan SM5 or deferred r.Mobile.ShadingPath=1 is configured!
    if plat in ("Wasm", "Android", "IOS"):
        shading_path = hints.get("mobileShadingPath")
        explicit_deferred = (shading_path is not None and shading_path != 0) or bool(hints.get("supportsVulkanSM5"))
        is_forward_base = base_name in ("WebLowSpecAndroid", "AndroidLowSpec2021", "MetaQuest3")
        is_forward_ini = (shading_path == 0)
        if not explicit_deferred and (is_forward_base or (is_forward_ini and base_name != "MobileHighEnd")):
            profile["bCompileMobileForwardOnlyRenderer"] = True
        else:
            profile["bCompileMobileForwardOnlyRenderer"] = False

    # Desktop (Mac / Linux / Win64) size-trim parity: preserve hot -O3 speed while shrinking cold code & LTO/ICF!
    if plat in ("Mac", "Linux", "Win64"):
        profile.setdefault("OptimizationLevel", "Speed")
        profile.setdefault("bIdenticalCodeFolding", True)
        ship = profile.setdefault("Shipping", {})
        if isinstance(ship, dict):
            ship.setdefault("UnityOptimizeForSizeListFile", "Config/TrimProfiles/MobileColdFiles.txt")
        if plat in ("Mac", "Linux"):
            # Only set bNoStaticDestructors when Angelo LLVM 24+ is active (respect UE_DISABLE_COMPILER_TOOLCHAIN=1!)
            angelo_clang = Path(os.environ.get("COMPILER_TOOLCHAIN_LLVM_DIR") or (Path.home() / ".compiler-toolchain" / "llvm")) / "bin" / "clang++"
            if not is_truthy_env("UE_DISABLE_COMPILER_TOOLCHAIN") and angelo_clang.exists():
                profile.setdefault("bNoStaticDestructors", True)
            if isinstance(ship, dict):
                ship.setdefault("bAllowLTCG", True)
                ship.setdefault("bPreferThinLTO", True)
        if plat in ("Win64", "Linux"):
            profile.setdefault("ISPCTargetsX64", ["avx2", "sse4"])

    # If AUDIO is active, remove lean-audio decoder stripping defines so full audio works cleanly!
    if en["AUDIO"]:
        audio_strip_prefixes = (
            "UE_MOBILE_LEAN_AUDIO_DECODERS=",
            "UE_ANDROID_LEAN_AUDIO_DECODERS=",
            "LIBSAMPLERATE_WITHOUT_SINC=",
        )
        for container in (profile, plat_block if isinstance(plat_block, dict) else {}):
            gdefs = container.get("GlobalDefinitions")
            if isinstance(gdefs, list):
                container["GlobalDefinitions"] = [
                    d for d in gdefs if not any(d.startswith(p) for p in audio_strip_prefixes)
                ]
    return profile


# ---- Post-Cook Dependency Soundness Verifier (Monolithic .target + JsonExport + Zen IoStore) ----

_COMPILE_FLAG_TO_MODULES = {
    "AutoTrim.bCompileAudio": ("AUDIO", {"AudioMixer", "MetasoundEngine", "AudioModulation"}),
    "AutoTrim.bCompileNetworking": ("NETWORKING", {"OnlineSubsystem", "OnlineSubsystemUtils", "IrisCore", "ReplicationGraph"}),
    "AutoTrim.bCompileSequencer": ("SEQUENCER", {"LevelSequence", "MovieScene", "MovieSceneTracks"}),
    "AutoTrim.bCompileVR": ("VR_XR", {"HeadMountedDisplay", "XRBase", "OpenXR", "OpenXRHMD"}),
    "AutoTrim.bCompileMedia": ("MEDIA", {"MediaAssets", "Media", "MoviePlayer"}),
    "AutoTrim.bCompileRecast": ("NAVMESH", {"NavigationSystem", "AIModule"}),
    "AutoTrim.bCompileFreeType": ("UI_UMG", {"UMG", "CommonUI"}),
}


def _scan_source_dynamic_loads_fast(proj_dir: Path, platform: str) -> List[dict]:
    """Fast Source-only dynamic-load scan (~5ms, avoids re-reading binary .uasset files during --verify-cooked!)."""
    _SRC_EXTS = {".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl", ".inc", ".c", ".m", ".mm"}
    _DYN_RE = re.compile(
        r'\b(?:StaticLoadObject|StaticLoadClass|LoadObject\s*<|LoadClass\s*<'
        r'|FModuleManager::(?:Get\s*\(\s*\)\s*\.\s*)?LoadModule(?:Checked|Ptr)?'
        r'|FStreamableManager|ConstructorHelpers::F(?:Object|Class)Finder'
        r'|TSoftObjectPtr\s*<|TSoftClassPtr\s*<|FSoftObjectPath)\b'
    )
    warns: List[dict] = []
    for sroot in (proj_dir / "Source", proj_dir / "Platforms" / platform / "Source"):
        if not sroot.is_dir():
            continue
        for cf in sorted(sroot.rglob("*")):
            if cf.suffix.lower() not in _SRC_EXTS:
                continue
            if any(pt.lower() == "editor" for pt in cf.parts):
                continue
            try:
                clean = strip_comments(read_text_safe(cf))
            except SystemExit:
                continue
            m = _DYN_RE.search(clean)
            if m:
                warns.append({"source": str(cf.relative_to(proj_dir)), "detail": f"Dynamic/soft load: {m.group(0)}"})
                if len(warns) >= 12:
                    return warns
    return warns


def verify_cooked_dependencies(
    uproject_path: Path,
    cooked_dir: Path,
    receipt_path: Path,
    platform: Optional[str] = None,
    json_output: bool = False,
) -> int:
    """
    Post-cook soundness gate:
      - Reads AutoTrim.LinkedModules + AutoTrim.bCompile* from monolithic *.target receipts (emitted by UEBuildTarget.cs)
        as well as receipt["Plugins"], RuntimeDependencies, and UBT -Mode=JsonExport "Modules".
      - Scans loose cooked .uasset/.umap files OR, for UE 5.9 Zen IoStore cooks (ue.projectstore), resolves the exact
        cooked /Game and project-plugin packages listed in ReferencedSet.txt (never false-failing on uncooked Editor
        Utility Blueprints, and reporting exact scanned/cooked coverage honestly without claiming "100%" when engine/
        plugin packages live inside Zen containers!).
      - Checks BOTH linked engine/plugin modules AND compiled-out bCompile* switches AND enabled plugins.
      - Exits 4 (EXIT_SOUNDNESS_ERR) if 0 assets are verified OR if ANY runtime /Script/<Module> is missing!
    """
    uproject_path = uproject_path.resolve()
    proj_dir = uproject_path.parent
    proj_name = uproject_path.stem
    pindex = index_all_plugins(proj_dir)
    plugins_map = pindex["plugins"]
    mod_to_plugin = pindex["module_to_plugin"]
    _NON_RUNTIME_MOD_TYPES = {"Editor", "EditorNoCommandlet", "UncookedOnly", "Program", "Developer", "DeveloperTool"}

    # Build module -> Type map for plugin modules so editor-only plugin modules are never false-flagged
    plugin_mod_types: Dict[str, str] = {}
    for pname, pinfo in plugins_map.items():
        for m in pinfo.get("modules", []):
            plugin_mod_types[m["Name"]] = m.get("Type", "Runtime")

    # Reverse map /Script/<Module> & plugin -> Tier-2-effective capability name for actionable fix instructions
    mod_to_cap: Dict[str, str] = {}
    plugin_to_cap: Dict[str, str] = {}
    for cap_name, rule in FEATURE_RULES.items():
        if cap_name not in TIER2_EFFECTIVE_CAPABILITIES:
            continue
        for m in rule.get("modules", []):
            mod_to_cap.setdefault(m, cap_name)
        for pl in rule.get("plugins", []):
            plugin_to_cap.setdefault(pl, cap_name)
        for cls in rule.get("asset_classes", []):
            if cls.startswith("/Script/"):
                mod_to_cap.setdefault(cls[len("/Script/"):].split(".")[0], cap_name)

    receipt = parse_jsonc(read_text_safe(receipt_path), str(receipt_path))
    receipt_plat = platform or receipt.get("Platform") or "Wasm"
    try:
        plat = normalize_ubt_platform(str(receipt_plat))
    except SystemExit:
        plat = "Wasm"

    linked_modules: Set[str] = set()
    enabled_plugins: Set[str] = set()
    compile_flags: Dict[str, bool] = {}

    is_json_export = isinstance(receipt.get("Modules"), dict)
    if is_json_export:
        linked_modules |= set(receipt["Modules"].keys())
        for mname, mobj in receipt["Modules"].items():
            if isinstance(mobj, dict) and isinstance(mobj.get("Directory"), str):
                p = Path(mobj["Directory"])
                for parent in [p] + list(p.parents):
                    ups = list(parent.glob("*.uplugin"))
                    if ups:
                        enabled_plugins.add(ups[0].stem)
                        break

    # Parse UEBuildTarget.cs AdditionalProperties (AutoTrim.LinkedModules + AutoTrim.bCompile*)
    for prop in receipt.get("AdditionalProperties", []) or []:
        if not isinstance(prop, dict):
            continue
        pname = prop.get("Name")
        pval = prop.get("Value")
        if pname == "AutoTrim.LinkedModules" and isinstance(pval, str):
            for m in pval.split(","):
                ms = m.strip()
                if ms:
                    linked_modules.add(ms)
        elif isinstance(pname, str) and pname.startswith("AutoTrim.bCompile") and isinstance(pval, str):
            compile_flags[pname] = pval.strip().lower() in ("true", "1")

    # Parse receipt["Plugins"] (list of {Name, Enabled})
    for pl in receipt.get("Plugins", []) or []:
        if isinstance(pl, dict) and pl.get("Enabled") is True and isinstance(pl.get("Name"), str):
            enabled_plugins.add(pl["Name"])

    for rd in receipt.get("RuntimeDependencies", []) or []:
        if isinstance(rd, dict) and isinstance(rd.get("Path"), str) and rd["Path"].lower().endswith(".uplugin"):
            enabled_plugins.add(Path(rd["Path"]).stem)

    for m in linked_modules:
        owner = mod_to_plugin.get(m)
        if owner:
            enabled_plugins.add(owner)

    has_linked_modules = bool(linked_modules)

    # Determine blocked auto plugins (shared with generator so verifier never prints an unfixable instruction)
    en_proxy = {
        "NETWORKING": compile_flags.get("AutoTrim.bCompileNetworking", "OnlineSubsystem" in enabled_plugins),
    }
    blocked_auto_plugins = get_blocked_auto_plugins(en_proxy, plat, None)

    # Locate loose cooked assets OR Zen IoStore + ReferencedSet.txt
    loose_assets: List[Tuple[Path, Path]] = []
    if cooked_dir.is_dir():
        for af in sorted(cooked_dir.rglob("*")):
            if af.suffix.lower() in (".uasset", ".umap"):
                loose_assets.append((af, cooked_dir))

    refset_path: Optional[Path] = None
    if cooked_dir.is_dir():
        cand1 = cooked_dir / proj_name / "Metadata" / "ReferencedSet.txt"
        cand2 = cooked_dir / "Metadata" / "ReferencedSet.txt"
        if cand1.is_file():
            refset_path = cand1
        elif cand2.is_file():
            refset_path = cand2
        else:
            refset_path = next(cooked_dir.rglob("ReferencedSet.txt"), None)

    ref_game_pkgs: List[str] = []
    ref_engine_count = 0
    ref_plugin_mounts: Dict[str, int] = {}
    total_cooked_pkgs = 0
    if refset_path and refset_path.is_file():
        for raw_line in read_text_safe(refset_path).splitlines():
            ln = raw_line.strip()
            if not ln or ln.startswith("#") or not ln.startswith("/"):
                continue
            parts = ln.lstrip("/").split("/", 1)
            mount = parts[0].lower()
            total_cooked_pkgs += 1
            if mount == "game":
                ref_game_pkgs.append(ln)
            elif mount == "engine":
                ref_engine_count += 1
            elif mount:
                ref_plugin_mounts[mount] = ref_plugin_mounts.get(mount, 0) + 1

    zen_iostore_mode = False
    scan_files: List[Tuple[Path, Path]] = []
    if loose_assets:
        scan_files = loose_assets
    elif cooked_dir.is_dir() and (cooked_dir / "ue.projectstore").is_file():
        zen_iostore_mode = True
        # Build case-insensitive mount -> virtual path -> disk path index for /game and ALL project plugins (including nested!)
        virt_to_disk: Dict[str, Path] = {}
        game_content = proj_dir / "Content"
        if game_content.is_dir():
            for af in sorted(game_content.rglob("*")):
                if af.suffix.lower() in (".uasset", ".umap"):
                    rel_no_ext = af.relative_to(game_content).with_suffix("").as_posix().lower()
                    virt_to_disk[f"/game/{rel_no_ext}"] = af
        proj_plugin_mounts: Set[str] = set()
        for pname, pinfo in plugins_map.items():
            if not pinfo["isProject"]:
                continue
            pcont = pinfo["dir"] / "Content"
            if pcont.is_dir():
                pm = pname.lower()
                proj_plugin_mounts.add(pm)
                for af in sorted(pcont.rglob("*")):
                    if af.suffix.lower() in (".uasset", ".umap"):
                        rel_no_ext = af.relative_to(pcont).with_suffix("").as_posix().lower()
                        virt_to_disk[f"/{pm}/{rel_no_ext}"] = af

        if refset_path and total_cooked_pkgs > 0:
            # Scan ONLY the packages that were ACTUALLY cooked according to ReferencedSet.txt!
            # (Prevents uncooked Editor Utility Blueprints in Content/ from causing false failures!)
            for raw_line in read_text_safe(refset_path).splitlines():
                ln = raw_line.strip().lower()
                if not ln or ln.startswith("#") or not ln.startswith("/"):
                    continue
                if ln in virt_to_disk:
                    scan_files.append((virt_to_disk[ln], proj_dir))
        else:
            # Fallback if ReferencedSet.txt is absent: scan project Content + project plugin Content
            for dp in sorted(virt_to_disk.values()):
                scan_files.append((dp, proj_dir))

    # Surface cooked plugin mounts in ReferencedSet.txt whose plugin isn't enabled in Shipping (pak bloat visibility!)
    enabled_plugins_lower = {p.lower() for p in enabled_plugins}
    unlinked_cooked_mounts = sorted(
        (m, cnt) for m, cnt in ref_plugin_mounts.items()
        if m not in enabled_plugins_lower
    )

    imported_mods: Dict[str, str] = {}
    asset_count = 0
    for af, rel_base in scan_files:
        asset_count += 1
        scripts, _, _ = inspect_uasset_runtime_symbols(af)
        try:
            rel = str(af.relative_to(rel_base))
        except ValueError:
            rel = str(af)
        for sc in scripts:
            if sc.startswith("/Script/"):
                mod = sc[len("/Script/"):].split(".")[0]
                if mod and mod not in imported_mods:
                    imported_mods[mod] = rel

    missing = []
    blocked_notes = []
    for mod, sample_asset in sorted(imported_mods.items()):
        if f"/Script/{mod}" in _EDITOR_ONLY_SCRIPTS:
            continue
        owner_plugin = mod_to_plugin.get(mod)
        # Skip strictly editor-only plugins / non-runtime plugin modules
        if owner_plugin and owner_plugin in plugins_map:
            if not plugins_map[owner_plugin].get("hasRuntime", True):
                continue
            if plugin_mod_types.get(mod) in _NON_RUNTIME_MOD_TYPES:
                continue

        # Check explicit AutoTrim.bCompile* disabled flags (catches Audio/Sequencer/VR/Media/Recast/UMG/Networking!)
        flag_violation_cap = None
        for flag_key, (cap_name, flag_mods) in _COMPILE_FLAG_TO_MODULES.items():
            if compile_flags.get(flag_key) is False and mod in flag_mods:
                flag_violation_cap = cap_name
                break

        if flag_violation_cap is not None:
            missing.append({
                "module": mod,
                "owner": owner_plugin or "(engine module)",
                "sampleAsset": sample_asset,
                "reason": f"disabled by UBT compile switch ({flag_violation_cap})",
                "fixCap": flag_violation_cap,
                "fixPlugin": None,
            })
            continue

        if has_linked_modules:
            if mod not in linked_modules:
                if owner_plugin and owner_plugin in blocked_auto_plugins:
                    blocked_notes.append((mod, owner_plugin, sample_asset))
                    continue
                cap = mod_to_cap.get(mod) or (plugin_to_cap.get(owner_plugin) if owner_plugin else None)
                missing.append({
                    "module": mod,
                    "owner": owner_plugin or "(engine/project module)",
                    "sampleAsset": sample_asset,
                    "reason": "not in AutoTrim.LinkedModules / JsonExport Modules",
                    "fixCap": cap,
                    "fixPlugin": owner_plugin if (owner_plugin and not cap) else None,
                })
        elif owner_plugin and owner_plugin not in enabled_plugins:
            if owner_plugin in blocked_auto_plugins:
                blocked_notes.append((mod, owner_plugin, sample_asset))
                continue
            cap = mod_to_cap.get(mod) or plugin_to_cap.get(owner_plugin)
            missing.append({
                "module": mod,
                "owner": owner_plugin,
                "sampleAsset": sample_asset,
                "reason": "owning plugin not enabled in TargetReceipt",
                "fixCap": cap,
                "fixPlugin": owner_plugin if not cap else None,
            })

    # Compute honest coverage summary
    if zen_iostore_mode and total_cooked_pkgs > 0:
        coverage_summary = (
            f"{asset_count}/{len(ref_game_pkgs)} cooked /Game packages verified "
            f"({asset_count}/{total_cooked_pkgs} total Zen packages; "
            f"{ref_engine_count} /Engine + {sum(ref_plugin_mounts.values())} plugin packages in Zen IoStore)"
        )
    elif zen_iostore_mode:
        coverage_summary = f"{asset_count} project/plugin packages verified (Zen IoStore; ReferencedSet.txt not found)"
    else:
        coverage_summary = f"{asset_count} loose cooked .uasset/.umap files verified"

    dyn = _scan_source_dynamic_loads_fast(proj_dir, plat)
    active_cfg = resolve_active_config_path(proj_dir)
    cfg_display = str(active_cfg) if active_cfg else str(proj_dir / "Config" / "AutoTrim.json")
    passed = (asset_count > 0) and (len(missing) == 0)

    # Compute exact verified runnable fix command(s)
    fix_caps = list(dict.fromkeys(m["fixCap"] for m in missing if m.get("fixCap")))
    fix_plugins = list(dict.fromkeys(m["fixPlugin"] for m in missing if m.get("fixPlugin")))
    pin_items = fix_caps + [f"plugin:{p}" for p in fix_plugins]
    fix_cmd = (
        f"python3 Engine/Extras/AgentTools/ue59_auto_trim.py {uproject_path} --pin {','.join(pin_items)} --save"
        if pin_items else None
    )

    result_obj = {
        "status": "PASS" if passed else "FAIL",
        "platform": plat,
        "receipt": str(receipt_path),
        "receiptKind": "JsonExport" if is_json_export else ("TargetReceipt+LinkedModules" if has_linked_modules else "TargetReceipt(legacy)"),
        "linkedModuleCount": len(linked_modules),
        "enabledPluginCount": len(enabled_plugins),
        "compileFlags": compile_flags,
        "zenIoStoreMode": zen_iostore_mode,
        "verifiedAssets": asset_count,
        "totalCookedPackages": total_cooked_pkgs if total_cooked_pkgs > 0 else asset_count,
        "coverageSummary": coverage_summary,
        "importedModulesCount": len(imported_mods),
        "missing": missing,
        "blockedPluginNotes": [{"module": m, "plugin": p, "sampleAsset": s} for m, p, s in blocked_notes],
        "unlinkedCookedPluginMounts": [{"mount": m, "packages": c} for m, c in unlinked_cooked_mounts],
        "dynamicLoadWarnings": dyn,
        "fixCommand": fix_cmd,
    }

    if json_output:
        print(json.dumps(result_obj, indent=2))
        return EXIT_OK if passed else EXIT_SOUNDNESS_ERR

    mode_tag = " [Zen IoStore + ReferencedSet]" if (zen_iostore_mode and refset_path) else (" [Zen IoStore]" if zen_iostore_mode else "")
    print(f"=== Post-Cook Dependency Soundness Verifier ({asset_count} verified assets{mode_tag}, {len(imported_mods)} imported /Script modules) ===")
    print(f"Receipt : {receipt_path} ({result_obj['receiptKind']}: {len(linked_modules)} linked modules, {len(enabled_plugins)} plugins)")
    print(f"Coverage: {coverage_summary}")
    if not has_linked_modules:
        print("[WARN] Receipt lacks AutoTrim.LinkedModules (older UBT build) — only plugin ownership was checked; rebuild with current UBT for full engine-module verification.", file=sys.stderr)
    if unlinked_cooked_mounts:
        preview = ", ".join(f"{m}({c})" for m, c in unlinked_cooked_mounts[:8])
        extra = f" (+{len(unlinked_cooked_mounts)-8} more)" if len(unlinked_cooked_mounts) > 8 else ""
        print(f"[INFO] Cooker ReferencedSet also contains {sum(c for _, c in unlinked_cooked_mounts)} package(s) from {len(unlinked_cooked_mounts)} plugin(s) not enabled in Shipping (likely Editor-default pak bloat): {preview}{extra}")
    if blocked_notes:
        for mod, pl, sample in blocked_notes:
            print(f"[NOTE] /Script/{mod} (owner: {pl}, imported by {sample}) is blocked on {plat} or by stripped subsystem.")
    if asset_count == 0:
        print(
            f"FAIL: 0 verifiable .uasset/.umap files found under {cooked_dir} (fail-closed — verify cooked path before IoStore packing, "
            f"or pass <Project>/Content).",
            file=sys.stderr,
        )
        return EXIT_SOUNDNESS_ERR
    if missing:
        print(f"FAIL: {len(missing)} cooked /Script module(s) missing from binary/receipt:", file=sys.stderr)
        for m in missing:
            cap_note = f", capability: {m['fixCap']}" if m.get("fixCap") else ""
            print(f"  MISSING /Script/{m['module']} (owner: {m['owner']}{cap_note}; {m['reason']}) — imported by {m['sampleAsset']}", file=sys.stderr)
        print("HOW TO FIX:", file=sys.stderr)
        if fix_cmd:
            print(f"  Run: {fix_cmd}", file=sys.stderr)
        else:
            print(f"  Inspect {cfg_display} or enable the missing module/plugin in {uproject_path.name} and rebuild.", file=sys.stderr)
        print("  (Or pass -NoAutoTrim / set UE_DISABLE_AUTO_TRIM=1 to disable auto-trimming completely.)", file=sys.stderr)
        return EXIT_SOUNDNESS_ERR
    if has_linked_modules and not zen_iostore_mode:
        print("PASS: All verified cooked /Script imports are backed by linked modules, compile flags, and plugins in the build receipt!")
    else:
        print(f"PASS: All {asset_count} verified game/plugin packages' /Script imports are backed by the build receipt ({coverage_summary}).")
    if dyn:
        print(f"[UE59 AutoTrim Reminder] {len(dyn)} dynamic/soft load site(s) exist in Source/ (e.g. {dyn[0]['source']}: {dyn[0]['detail']}).")
        print(f"  Verified local cooked assets above; if remote DLC loads extra capabilities at runtime, pin them via --pin <CAP> --save (active config: {cfg_display}).")
    return EXIT_OK


def write_if_changed(path: Path, text: str) -> bool:
    """Writes file ONLY when contents differ — preserves mtime so UBT never invalidates unchanged makefiles!"""
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return False
    path.write_text(text, encoding="utf-8")
    return True


# ---- Minimal Tailored Compiler + Guarded Loader + Validated AndroidManifest ----

def find_emsdk():
    root_env = os.environ.get("WASM_EMSDK_ROOT") or os.environ.get("EMSDK")
    if root_env:
        root = Path(root_env)
    else:
        default_cand = Path.home() / "UE" / "emsdk-6.0.10"
        root = default_cand
    emxx = root / "upstream/emscripten/em++"
    clangxx = root / "upstream/bin/clang++"
    wasm_opt = root / "upstream/bin/wasm-opt"
    if not emxx.exists():
        raise SystemExit(
            f"Emscripten not found at {emxx}. Set WASM_EMSDK_ROOT=/path/to/emsdk-6.0.10 before building."
        )
    return emxx, clangxx, wasm_opt


def _java_works(exe: str) -> bool:
    try:
        return subprocess.run([exe, "-version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5).returncode == 0
    except Exception:
        return False


def find_java_bin_dir() -> Optional[str]:
    if shutil.which("java") and _java_works("java"):
        return None  # Working Java already on PATH!
    for cand in (
        os.path.join(os.environ.get("JAVA_HOME", ""), "bin"),
        "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin",
    ):
        exe = os.path.join(cand, "java")
        if cand and os.path.isfile(exe) and _java_works(exe):
            return cand
    return None


def has_java() -> bool:
    return bool((shutil.which("java") and _java_works("java")) or find_java_bin_dir())


def run_cmd(cmd, env=None):
    res = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        print("CMD FAILED:", " ".join(str(x) for x in cmd), file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        sys.exit(res.returncode)
    return res


def brotli_size(p: Path) -> int:
    br = p.with_suffix(p.suffix + ".br")
    if shutil.which("brotli"):
        run_cmd(["brotli", "-q", "11", "-f", "-o", str(br), str(p)])
        return br.stat().st_size
    return p.stat().st_size


def _is_ancestor_or_same(cand: Path, target: Path) -> bool:
    try:
        target.relative_to(cand)
        return True
    except ValueError:
        return False


def check_safe_out_dir(out_dir: Path, proj_dir: Optional[Path] = None):
    """Fail-closed --out safety guard: refuses ancestors, repo/project dirs, and ANY non-empty dir without our marker."""
    resolved = out_dir.resolve()
    if len(resolved.parts) <= 2:
        fail_config(f"Refusing dangerous --out directory: {resolved}")

    protected_roots = [Path.home().resolve(), ENGINE_ROOT.resolve(), Path.cwd().resolve()]
    if proj_dir is not None:
        protected_roots.append(proj_dir.resolve())
    for pr in protected_roots:
        if _is_ancestor_or_same(resolved, pr):
            fail_config(f"Refusing --out directory {resolved} (equal to or ancestor of protected path {pr})")

    protected_subtrees = [ENGINE_ROOT.resolve() / "Engine", ENGINE_ROOT.resolve() / "Extras"]
    if proj_dir is not None:
        pd = proj_dir.resolve()
        protected_subtrees += [pd / d for d in ("Source", "Content", "Config", "Plugins", "Platforms", "Saved")]
    for ps in protected_subtrees:
        if resolved == ps or _is_ancestor_or_same(ps, resolved):
            fail_config(f"Refusing --out directory inside protected subtree: {resolved} (protected: {ps})")

    if (resolved / ".git").exists() or any(resolved.glob("*.uproject")):
        fail_config(f"Refusing --out directory containing .git or .uproject: {resolved}")

    if resolved.exists():
        if not resolved.is_dir():
            fail_config(f"--out path exists and is not a directory: {resolved}")
        has_contents = any(resolved.iterdir())
        if has_contents and not (resolved / OUT_MARKER_FILE).is_file():
            fail_config(
                f"Refusing to overwrite non-empty directory {resolved} that was not created by ue59_auto_trim.py "
                f"(missing {OUT_MARKER_FILE}). Choose an empty or new --out directory."
            )


def validate_target_toolchain(target: str):
    """Validates the selected --target toolchain up front BEFORE touching any --out directory."""
    if target not in VALID_TARGETS:
        fail_config(f"Unsupported Tier 1 --target '{target}'. Valid targets: {', '.join(VALID_TARGETS)}")
    if target == "wasm":
        find_emsdk()
    elif target == "android":
        find_angelo_android_ndk()
    elif target in ("macos", "ios", "linux"):
        find_angelo_llvm()


def resolve_tier1_side_module(feat: str, runtime: str, proj_dir: Optional[Path] = None) -> Tuple[str, str]:
    """Resolves (wasm_filename, cpp_source_path) for a Tier 1 side-module, honoring runtime defaults and project-local NanoModules."""
    rule = FEATURE_RULES[feat]
    wasm_name = rule["wasm_name"]
    src_path = rule["src"]
    if runtime == "scene":
        if feat == "SECONDARY_MOTION":
            wasm_name = "nano_cloth.wasm"
            src_path = str(RUNTIME_MODULES / "nano_cloth.cpp")
        elif feat == "NIAGARA_VFX":
            wasm_name = "nano_vfx_billboards.wasm"
            src_path = str(RUNTIME_MODULES / "nano_vfx_billboards.cpp")
    if proj_dir is not None:
        local_cand = proj_dir / "Source" / "NanoModules" / (Path(wasm_name).stem + ".cpp")
        if local_cand.is_file():
            src_path = str(local_cand)
    return wasm_name, src_path


def compile_core_wasm(cd: dict, out_dir: Path, runtime: str = "pbr"):
    emxx, _, wasm_opt = find_emsdk()
    if runtime == "scene":
        src_cpp = RUNTIME_CORE / "ue59_scene_core.cpp"
        out_js = out_dir / "ue59_scene_core.js"
        out_wasm = out_dir / "ue59_scene_core.wasm"
        export_name = "CreateUE59Scene"
        exported = [
            "_ue59s_init", "_ue59s_resize", "_ue59s_dispose",
            "_ue59s_upload_mesh", "_ue59s_update_mesh_verts", "_ue59s_upload_tex", "_ue59s_upload_tex_js",
            "_ue59s_set_material", "_ue59s_set_instance", "_ue59s_set_instance_visible",
            "_ue59s_clear_instances", "_ue59s_set_sky", "_ue59s_set_backdrop",
            "_ue59s_set_sun", "_ue59s_set_shadow_bounds", "_ue59s_set_point_light",
            "_ue59s_set_spot_light", "_ue59s_set_camera", "_ue59s_project",
            "_ue59s_render", "_ue59s_get_stats",
            "_malloc", "_free",
        ]
        if cd.get("UE59_FEAT_MOTES"):
            exported += ["_ue59s_set_vfx_buffers"]
        rt_methods = ["stringToNewUTF8", "HEAPU8", "HEAPU16", "HEAPF32", "HEAP32"]
    else:
        src_cpp = PBR_SHOWCASE / "ue59_pbr_core.cpp"
        out_js = out_dir / "ue59_core.js"
        out_wasm = out_dir / "ue59_core.wasm"
        export_name = "CreateUE59PBR"
        exported = [
            "_ue59_init", "_ue59_load_mesh", "_ue59_upload_tex_rgba",
            "_ue59_resize", "_ue59_pointer_drag", "_ue59_set_zoom",
            "_ue59_set_preset", "_ue59_set_wetness", "_ue59_frame",
            "_malloc", "_free",
        ]
        if cd["UE59_FEAT_SKINNING"]:
            exported += ["_ue59_load_anim", "_ue59_set_anims"]
        if cd.get("UE59_FEAT_LOD"):
            exported += ["_ue59_load_mesh_lod", "_ue59_set_lod_bias"]
        if cd["UE59_FEAT_MOTES"]:
            exported += ["_ue59_set_motes"]
        if cd["UE59_FEAT_EMBED_BRIDGE"]:
            exported += ["_ue59_emit_metrics"]
        rt_methods = ["stringToNewUTF8", "HEAPU8"]
        if cd["UE59_FEAT_EMBED_BRIDGE"]:
            rt_methods.append("UTF8ToString")

    env = os.environ.copy()
    jbin = find_java_bin_dir()
    if jbin:
        env["PATH"] = jbin + os.pathsep + env.get("PATH", "")

    define_flags = [f"-D{k}={v}" for k, v in cd.items()]

    cmd = [
        str(emxx), str(src_cpp), "-o", str(out_js),
        "-std=c++20", "-Oz", "-flto", "-fno-exceptions", "-fno-rtti", "-fno-math-errno",
        "-mbulk-memory", "-mnontrapping-fptoint", "-msign-ext",
        *define_flags,
        "-sWASM=1", "-sFILESYSTEM=0", "-sSUPPORT_LONGJMP=0", "-sNO_EXIT_RUNTIME=1",
        "-sMALLOC=emmalloc", "-sMIN_WEBGL_VERSION=2", "-sMAX_WEBGL_VERSION=2", "-sUSE_WEBGL2=1",
        "-sINITIAL_MEMORY=16777216", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=134217728",
        "-sSTACK_SIZE=65536", "-sENVIRONMENT=web", "-sMODULARIZE=1",
        f"-sEXPORT_NAME={export_name}", "-sABORTING_MALLOC=0", "-sASSERTIONS=0",
        *(["-sEXPORT_ES6=1"] if runtime == "scene" else []),
        "-sEXPORTED_FUNCTIONS=" + json.dumps(exported),
        "-sEXPORTED_RUNTIME_METHODS=" + json.dumps(rt_methods),
    ]
    if has_java():
        cmd += ["--closure", "1"]
    run_cmd(cmd, env=env)
    if wasm_opt.exists():
        run_cmd([
            str(wasm_opt), str(out_wasm), "-o", str(out_wasm), "-Oz",
            "--enable-bulk-memory", "--enable-nontrapping-float-to-int", "--enable-sign-ext",
            "--merge-similar-functions", "--strip-debug", "--strip-producers", "--vacuum", "--dce",
        ])
    return out_wasm, out_js


def emit_tailored_loader(analysis: dict, out_dir: Path):
    """Generates a zero-bloat JS loader with real UnrealNanoGuard stubs on stripped APIs, resize/input, and OOM guards."""
    cd = analysis["coreDefines"]
    sides = set(analysis["sideModules"])
    strict = bool(analysis["config"].get("StrictRuntimeChecks", True))

    lines = [
        f"// AUTO-GENERATED bare-minimum loader for {analysis['project']} (mode={analysis['mode']}, tier={analysis['recommendedTier']})",
        "(async function () {",
        "  const canvas = document.getElementById('canvas');",
        "  let contextLost = false;",
        "  canvas.addEventListener('webglcontextlost', (e) => { e.preventDefault(); contextLost = true; });",
        "  canvas.addEventListener('webglcontextrestored', () => location.reload());",
    ]
    if strict:
        stripped = [k for k, v in analysis["enabled"].items() if not v and FEATURE_RULES[k]["kind"] != "ubt_only"]
        active_cfg_name = Path(analysis["config"]["_configFile"]).name if analysis["config"].get("_configFile") else "AutoTrim.json"
        lines += [
            f"  const __stripped = new Set({json.dumps(stripped)});",
            "  globalThis.UnrealNanoGuard = {",
            "    require(cap) {",
            "      if (__stripped.has(cap)) {",
            f"        const msg = `[UE59 AutoTrim] Capability '${{cap}}' was stripped at build time (0 B). Add \"${{cap}}\" to Config/{active_cfg_name} -> ForceInclude for dynamic/DLC usage.`;",
            "        console.error(msg); throw new Error(msg);",
            "      }",
            "    }",
            "  };",
        ]
    if cd["UE59_FEAT_EMBED_BRIDGE"]:
        lines += [
            "  function emitHost(t, m, p) {",
            "    try {",
            "      if (globalThis.ReactNativeWebView?.postMessage) globalThis.ReactNativeWebView.postMessage(JSON.stringify({ target: t, method: m, payload: p }));",
            "      if (globalThis.AndroidUnrealEmbed?.onMessage) globalThis.AndroidUnrealEmbed.onMessage(t, m, p);",
            "      window.dispatchEvent(new CustomEvent('ue-embed-message', { detail: { target: t, method: m, payload: p } }));",
            "    } catch (_) {}",
            "  }",
            "  globalThis.__ue59Emit = emitHost;",
        ]
    if sides:
        lines += [
            "  async function loadSide(url) {",
            "    const r = await fetch(url); if (!r.ok) throw new Error('Failed to load side-module: ' + url);",
            "    const { instance } = await WebAssembly.instantiate(await r.arrayBuffer(), {});",
            "    return instance.exports;",
            "  }",
        ]

    ordered_sides = [k for k, rule in FEATURE_RULES.items() if rule["kind"] == "side_module" and k in sides]
    loaders = ["CreateUE59PBR({ locateFile: (p) => p })"] + [f"loadSide('{FEATURE_RULES[k]['wasm_name']}')" for k in ordered_sides]
    var_names = ["core"] + [k.lower() for k in ordered_sides]
    lines.append(f"  const [{', '.join(var_names)}] = await Promise.all([{', '.join(loaders)}]);")

    # Always expose globalThis.UnrealNano (with real guard stubs when StrictRuntimeChecks is ON!)
    lines.append("  globalThis.UnrealNano = { core };")
    for feat, rule in FEATURE_RULES.items():
        if rule["kind"] != "side_module":
            continue
        if feat in sides:
            lines.append(f"  globalThis.UnrealNano['{feat.lower()}'] = {feat.lower()};")
        elif strict:
            lines.append(f"  Object.defineProperty(globalThis.UnrealNano, '{feat.lower()}', {{ get() {{ globalThis.UnrealNanoGuard.require('{feat}'); }} }});")
    if strict:
        stub_map = [
            ("_ue59_load_anim", "SKINNING", cd["UE59_FEAT_SKINNING"]),
            ("_ue59_set_anims", "SKINNING", cd["UE59_FEAT_SKINNING"]),
            ("_ue59_load_mesh_lod", "LOD_MANAGER", cd.get("UE59_FEAT_LOD", 0)),
            ("_ue59_set_lod_bias", "LOD_MANAGER", cd.get("UE59_FEAT_LOD", 0)),
            ("_ue59_set_motes", "NIAGARA_VFX", cd["UE59_FEAT_MOTES"]),
            ("_ue59_emit_metrics", "EMBED_BRIDGE", cd["UE59_FEAT_EMBED_BRIDGE"]),
        ]
        for fn, cap, is_on in stub_map:
            if not is_on:
                lines.append(f"  core['{fn}'] = () => globalThis.UnrealNanoGuard.require('{cap}');")

    lines += [
        "  function fit() {",
        "    const dpr = Math.min(window.devicePixelRatio || 1, 2);",
        "    const w = Math.max(1, Math.round(innerWidth * dpr)), h = Math.max(1, Math.round(innerHeight * dpr));",
        "    if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; core._ue59_resize(w, h); }",
        "  }",
        "  const dpr0 = Math.min(window.devicePixelRatio || 1, 2);",
        "  canvas.width = Math.max(1, Math.round(innerWidth * dpr0));",
        "  canvas.height = Math.max(1, Math.round(innerHeight * dpr0));",
        "  const sp = core.stringToNewUTF8('#canvas');",
        "  const initRc = core._ue59_init(sp, canvas.width, canvas.height);",
        "  core._free(sp);",
        "  if (initRc < 0) { console.error('[UE59] WebGL2 init failed'); return; }",
        "  window.addEventListener('resize', fit);",
        "  let drag = false, lx = 0, ly = 0;",
        "  canvas.addEventListener('pointerdown', (e) => { drag = true; lx = e.clientX; ly = e.clientY; canvas.setPointerCapture(e.pointerId); });",
        "  canvas.addEventListener('pointermove', (e) => { if (!drag) return; core._ue59_pointer_drag(e.clientX - lx, e.clientY - ly, e.shiftKey ? 1 : 0); lx = e.clientX; ly = e.clientY; });",
        "  canvas.addEventListener('pointerup', () => { drag = false; });",
        "  canvas.addEventListener('wheel', (e) => { e.preventDefault(); core._ue59_set_zoom(e.deltaY * 0.25); }, { passive: false });",
    ]
    if "CHAOS_PHYSICS" in sides:
        lines.append("  chaos_physics.phys_init();")
    if "NIAGARA_VFX" in sides:
        lines.append("  niagara_vfx.vfx_init(); const motePtr = core._malloc(384 * 32);")
    if "AUDIO" in sides:
        lines.append("  audio.audio_block_frames();")
    if "NETWORKING" in sides:
        lines.append("  networking.net_init();")
    if "SECONDARY_MOTION" in sides:
        lines.append("  secondary_motion.spring_init(0, 0, 120);")
    lines += [
        "  let last = performance.now();",
        "  function tick(now) {",
        "    if (contextLost) return;",
        "    const dt = Math.min(0.05, Math.max(0.001, (now - last) * 0.001)); last = now;",
    ]
    if "CHAOS_PHYSICS" in sides:
        lines.append("    chaos_physics.phys_step(dt);")
    if "NIAGARA_VFX" in sides:
        lines.append("    if (motePtr) { const n = Math.min(384, niagara_vfx.vfx_step(dt)); if (n > 0) { core.HEAPU8.set(new Uint8Array(niagara_vfx.memory.buffer, niagara_vfx.vfx_get_buffer(), n * 32), motePtr); core._ue59_set_motes(motePtr, n); } }")
    lines += [
        "    core._ue59_frame(dt);",
        "    requestAnimationFrame(tick);",
        "  }",
        "  requestAnimationFrame(tick);",
        "})();",
    ]
    (out_dir / "auto_loader.js").write_text("\n".join(lines) + "\n", encoding="utf-8")


def sanitize_android_pkg_segment(name: str) -> str:
    seg = re.sub(r'[^a-z0-9_]', '', name.lower())
    if not seg or not seg[0].isalpha():
        seg = "app_" + seg
    return seg


# ---- Native Angelo Clang 24 + LLD Toolchains (Android ARM64 / macOS ARM64 / iOS / Linux) ----

def find_angelo_llvm():
    env_dir = os.environ.get("COMPILER_TOOLCHAIN_LLVM_DIR")
    root = Path(env_dir) if env_dir else (Path.home() / ".compiler-toolchain" / "llvm")
    clangxx = root / "bin" / "clang++"
    llvm_strip = root / "bin" / "llvm-strip"
    llvm_ar = root / "bin" / "llvm-ar"
    if not clangxx.exists():
        raise SystemExit(
            f"Angelo LLVM/Clang 24 not found at {clangxx}. Install call-me-sensei-app/compiler-toolchain "
            f"to ~/.compiler-toolchain/llvm or set COMPILER_TOOLCHAIN_LLVM_DIR (see docs/COMPILER_TOOLCHAIN.md)."
        )
    return clangxx, llvm_strip, llvm_ar


def find_angelo_android_ndk():
    for env_key in ("ANGELO_ANDROID_NDK_ROOT", "NDKROOT", "ANDROID_NDK_ROOT"):
        v = os.environ.get(env_key)
        if v and Path(v).is_dir():
            ndk = Path(v)
            break
    else:
        base = Path.home() / "android-ndk-angelo"
        def _ver_key(p: Path):
            return tuple(int(x) for x in re.findall(r'\d+', p.name))
        cands = sorted([p for p in base.iterdir() if p.is_dir()], key=_ver_key, reverse=True) if base.is_dir() else []
        if not cands:
            raise SystemExit(
                "Angelo Android NDK overlay not found under ~/android-ndk-angelo/<ver>. "
                "Create it via scripts/overlay-android-ndk.sh in call-me-sensei-app/compiler-toolchain "
                "or set ANGELO_ANDROID_NDK_ROOT (see docs/COMPILER_TOOLCHAIN.md)."
            )
        ndk = cands[0]
    prebuilt_root = ndk / "toolchains" / "llvm" / "prebuilt"
    host_dirs = sorted([p for p in prebuilt_root.iterdir() if p.is_dir()]) if prebuilt_root.is_dir() else []
    if not host_dirs:
        raise SystemExit(f"Invalid Android NDK prebuilt layout at {prebuilt_root}")
    bin_dir = host_dirs[0] / "bin"
    clangxx = bin_dir / "aarch64-linux-android26-clang++"
    llvm_strip = bin_dir / "llvm-strip"
    if not clangxx.exists():
        raise SystemExit(f"aarch64-linux-android26-clang++ not found in {bin_dir}")
    return ndk, clangxx, llvm_strip


def _macos_sdk_path(sdk_name: str = "macosx") -> str:
    res = run_cmd(["xcrun", "--sdk", sdk_name, "--show-sdk-path"])
    return res.stdout.strip()


def native_lib_filename(base_stem: str, target: str) -> str:
    if target in ("android", "linux"):
        return f"lib{base_stem}.so"
    if target == "macos":
        return f"lib{base_stem}.dylib"
    if target == "ios":
        return f"lib{base_stem}.a"
    if target == "win64":
        return f"{base_stem}.dll"
    return f"{base_stem}.wasm"


def compile_core_native(cd: dict, out_dir: Path, target: str, runtime: str = "pbr") -> Path:
    define_flags = [f"-D{k}={v}" for k, v in cd.items()]
    src = str((RUNTIME_CORE / "ue59_scene_core.cpp") if runtime == "scene" else (PBR_SHOWCASE / "ue59_pbr_core.cpp"))
    stem = "ue59_scene_core" if runtime == "scene" else "ue59_core"
    out_p = out_dir / native_lib_filename(stem, target)
    common = [
        "-std=c++20", "-Oz", "-flto=thin", "-fno-exceptions", "-fno-rtti", "-fno-math-errno",
        "-fvisibility=hidden", "-ffunction-sections", "-fdata-sections",
        *define_flags,
    ]
    if target == "android":
        _, clangxx, llvm_strip = find_angelo_android_ndk()
        run_cmd([
            str(clangxx), "-shared", "-fPIC", "-nostdlib++", *common,
            "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
            "-fuse-ld=lld", "-Wl,--gc-sections", "-Wl,--icf=all", "-Wl,-s",
            "-Wl,-z,max-page-size=16384", f"-Wl,-soname,lib{stem}.so",
            src, "-lGLESv3", "-llog", "-lm", "-o", str(out_p),
        ])
        if llvm_strip.exists():
            run_cmd([str(llvm_strip), "--strip-unneeded", str(out_p)])
    elif target == "macos":
        clangxx, _, _ = find_angelo_llvm()
        sdk = _macos_sdk_path("macosx")
        obj_p = out_dir / f"{stem}.o"
        run_cmd([
            str(clangxx), "-c", "-fPIC", *common,
            "-isysroot", sdk, "-mmacosx-version-min=13.0",
            src, "-o", str(obj_p),
        ])
        run_cmd([
            str(clangxx), "-dynamiclib", "-nostdlib++", "-flto=thin",
            "-isysroot", sdk, "-mmacosx-version-min=13.0",
            "-fuse-ld=lld", "-Wl,-dead_strip", f"-Wl,-install_name,@rpath/lib{stem}.dylib",
            str(obj_p), "-framework", "OpenGL", "-o", str(out_p),
        ])
        obj_p.unlink(missing_ok=True)
        if shutil.which("strip"):
            run_cmd(["strip", "-x", str(out_p)])
    elif target == "ios":
        clangxx, _, llvm_ar = find_angelo_llvm()
        sdk = _macos_sdk_path("iphoneos")
        obj_p = out_dir / f"{stem}.o"
        # Do NOT pass -flto=thin into a static .a archive: emit real ARM64 Mach-O machine code so Xcode ld links it!
        ios_flags = [f for f in common if f != "-flto=thin"]
        run_cmd([
            str(clangxx), "-c", "-target", "arm64-apple-ios15.0", "-isysroot", sdk,
            *ios_flags, "-Wno-deprecated-declarations", src, "-o", str(obj_p),
        ])
        ar_bin = str(llvm_ar) if llvm_ar.exists() else "ar"
        run_cmd([ar_bin, "rcs", str(out_p), str(obj_p)])
        obj_p.unlink(missing_ok=True)
    elif target == "linux":
        clangxx, llvm_strip, _ = find_angelo_llvm()
        run_cmd([
            str(clangxx), "-shared", "-fPIC", "-nostdlib++", *common,
            "-fuse-ld=lld", "-Wl,--gc-sections", "-Wl,--icf=all", "-Wl,-s",
            f"-Wl,-soname,lib{stem}.so",
            src, "-lGLESv2", "-lm", "-o", str(out_p),
        ])
        if llvm_strip.exists():
            run_cmd([str(llvm_strip), "--strip-unneeded", str(out_p)])
    else:
        fail_config(f"Native Tier 1 build for --target '{target}' requires a native {target} host/SDK toolchain.")
    return out_p


def compile_side_native(src: str, out_dir: Path, stem: str, target: str) -> Path:
    out_p = out_dir / native_lib_filename(stem, target)
    common = [
        "-std=c++20", "-Oz", "-flto=thin", "-fno-exceptions", "-fno-rtti", "-fno-math-errno",
        "-fvisibility=hidden", "-ffunction-sections", "-fdata-sections",
        f"-I{RUNTIME_INCLUDE}",
    ]
    if target == "android":
        _, clangxx, llvm_strip = find_angelo_android_ndk()
        run_cmd([
            str(clangxx), "-shared", "-fPIC", "-nostdlib++", *common,
            "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
            "-fuse-ld=lld", "-Wl,--gc-sections", "-Wl,--icf=all", "-Wl,-s",
            "-Wl,-z,max-page-size=16384", f"-Wl,-soname,lib{stem}.so",
            src, "-lm", "-o", str(out_p),
        ])
        if llvm_strip.exists():
            run_cmd([str(llvm_strip), "--strip-unneeded", str(out_p)])
    elif target == "macos":
        clangxx, _, _ = find_angelo_llvm()
        sdk = _macos_sdk_path("macosx")
        obj_p = out_dir / f"{stem}.o"
        run_cmd([
            str(clangxx), "-c", "-fPIC", *common,
            "-isysroot", sdk, "-mmacosx-version-min=13.0",
            src, "-o", str(obj_p),
        ])
        run_cmd([
            str(clangxx), "-dynamiclib", "-nostdlib++", "-flto=thin",
            "-isysroot", sdk, "-mmacosx-version-min=13.0",
            "-fuse-ld=lld", "-Wl,-dead_strip", f"-Wl,-install_name,@rpath/lib{stem}.dylib",
            str(obj_p), "-o", str(out_p),
        ])
        obj_p.unlink(missing_ok=True)
        if shutil.which("strip"):
            run_cmd(["strip", "-x", str(out_p)])
    elif target == "ios":
        clangxx, _, llvm_ar = find_angelo_llvm()
        sdk = _macos_sdk_path("iphoneos")
        obj_p = out_dir / f"{stem}.o"
        ios_flags = [f for f in common if f != "-flto=thin"]
        run_cmd([
            str(clangxx), "-c", "-target", "arm64-apple-ios15.0", "-isysroot", sdk,
            *ios_flags, src, "-o", str(obj_p),
        ])
        ar_bin = str(llvm_ar) if llvm_ar.exists() else "ar"
        run_cmd([ar_bin, "rcs", str(out_p), str(obj_p)])
        obj_p.unlink(missing_ok=True)
    elif target == "linux":
        clangxx, llvm_strip, _ = find_angelo_llvm()
        run_cmd([
            str(clangxx), "-shared", "-fPIC", *common,
            "-fuse-ld=lld", "-Wl,--gc-sections", "-Wl,--icf=all", "-Wl,-s",
            f"-Wl,-soname,lib{stem}.so", src, "-o", str(out_p),
        ])
        if llvm_strip.exists():
            run_cmd([str(llvm_strip), "--strip-unneeded", str(out_p)])
    else:
        fail_config(f"Native side-module build unsupported for --target '{target}'.")
    return out_p


def emit_native_grown_header(analysis: dict, out_dir: Path, target: str):
    """Generates ue59_grown_manifest.h with exact feature macros & StrictRuntimeChecks guard matching JS UnrealNanoGuard."""
    strict = 1 if analysis["config"].get("StrictRuntimeChecks", True) else 0
    lines = [
        f"// AUTO-GENERATED by ue59_auto_tree_shake.py for {analysis['project']} (target={target}, mode={analysis['mode']})",
        "#pragma once",
        "#include <stdio.h>",
        "#include <stdlib.h>",
        f"#define UE59_STRICT_RUNTIME_CHECKS {strict}",
    ]
    for feat, on in analysis["enabled"].items():
        lines.append(f"#define UE59_GROWN_{feat} {1 if on else 0}")
    for k, v in analysis["coreDefines"].items():
        lines.append(f"#ifndef {k}")
        lines.append(f"#define {k} {v}")
        lines.append("#endif")
    lines += [
        "",
        "static inline int ue59_require_capability(const char* cap, int enabled) {",
        "    if (!enabled) {",
        '        fprintf(stderr, "[UE59 AutoTrim] Capability \'%s\' was stripped at build time (0 B). "',
        '                "Add \\"%s\\" to Config/AutoTrim.json -> ForceInclude for dynamic/DLC usage.\\n", cap, cap);',
        "        return 0;",
        "    }",
        "    return 1;",
        "}",
        "#define UE59_REQUIRE_CAP(CAP) ue59_require_capability(#CAP, UE59_GROWN_##CAP)",
        "",
    ]
    (out_dir / "ue59_grown_manifest.h").write_text("\n".join(lines), encoding="utf-8")


def emit_android_manifest(analysis: dict, out_dir: Path, activity_class: str = "com.callmesensei.ue59pbr.MainActivity", label_suffix: str = "UE 5.9 Nano-Web"):
    perms = "\n".join(
        f'    <uses-permission android:name="{xml_escape(p, {chr(34): "&quot;"})}" />'
        for p in analysis["androidPermissions"]
    )
    comment = (
        "    <!-- AUTO-GROWN/SHAKEN: 0 permissions (offline game — NO android.permission.INTERNET!) -->"
        if not analysis["androidPermissions"]
        else "    <!-- AUTO-GROWN/SHAKEN: Permissions proven required or explicitly requested -->"
    )
    pkg = "com.callmesensei." + sanitize_android_pkg_segment(analysis["project"])
    label = xml_escape(f"{analysis['project']} ({label_suffix})", {'"': '&quot;'})
    xml = f"""<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="{pkg}"
    android:versionCode="1"
    android:versionName="1.0">
    <uses-sdk android:minSdkVersion="26" android:targetSdkVersion="35" />
    <uses-feature android:glEsVersion="0x00030000" android:required="true" />
{comment}
{perms}
    <application android:label="{label}" android:hardwareAccelerated="true" android:allowBackup="false">
        <activity
            android:name="{activity_class}"
            android:exported="true"
            android:screenOrientation="sensorLandscape"
            android:configChanges="orientation|screenSize|smallestScreenSize|screenLayout|keyboardHidden|density|uiMode"
            android:theme="@android:style/Theme.NoTitleBar.Fullscreen">
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
"""
    (out_dir / "AndroidManifest.xml").write_text(xml, encoding="utf-8")


def build_bare_minimum(analysis: dict, out_dir: Path, write_ubt_profile: bool = False, target: str = "wasm"):
    proj_dir = Path(analysis["uproject"]).parent
    check_safe_out_dir(out_dir, proj_dir)
    validate_target_toolchain(target)

    # Build into a sibling staging directory and atomically swap ONLY after every compile succeeds!
    out_dir.parent.mkdir(parents=True, exist_ok=True)
    stage_dir = Path(tempfile.mkdtemp(prefix=f".{out_dir.name}.staging.", dir=str(out_dir.parent)))
    try:
        report = _build_into_dir(analysis, stage_dir, target)
        (stage_dir / OUT_MARKER_FILE).write_text(
            f"ue59_auto_trim bundle for {analysis['project']} ({target})\n", encoding="utf-8"
        )
        backup_dir = None
        if out_dir.exists():
            backup_dir = out_dir.parent / f".{out_dir.name}.old.{os.getpid()}"
            if backup_dir.exists():
                shutil.rmtree(backup_dir)
            os.replace(out_dir, backup_dir)
        try:
            os.replace(stage_dir, out_dir)
        except Exception:
            if backup_dir and backup_dir.exists() and not out_dir.exists():
                os.replace(backup_dir, out_dir)
            raise
        if backup_dir and backup_dir.exists():
            shutil.rmtree(backup_dir, ignore_errors=True)
    except BaseException:
        if stage_dir.exists():
            shutil.rmtree(stage_dir, ignore_errors=True)
        raise

    if write_ubt_profile:
        ubt_plat = TARGET_TO_UBT_PLATFORM[target]
        profile_stem = auto_profile_name_for_platform(ubt_plat)
        ubt_text = json.dumps(report["ubtProfile"], indent=2) + "\n"
        ubt_path = proj_dir / "Config" / "TrimProfiles" / f"{profile_stem}.json"
        write_if_changed(ubt_path, ubt_text)
    return report


def _build_into_dir(analysis: dict, out_dir: Path, target: str):
    cd = analysis["coreDefines"]
    ubt_plat = TARGET_TO_UBT_PLATFORM[target]
    profile_stem = auto_profile_name_for_platform(ubt_plat)
    runtime = analysis["config"].get("Tier1Runtime", "pbr")
    proj_dir = Path(analysis["uproject"]).parent

    if target == "wasm":
        _, clangxx, wasm_opt = find_emsdk()
        compile_core_wasm(cd, out_dir, runtime=runtime)

        for feat in analysis["sideModules"]:
            rule = FEATURE_RULES[feat]
            wasm_name, src_cpp = resolve_tier1_side_module(feat, runtime, proj_dir)
            side_out = out_dir / wasm_name
            run_cmd([
                str(clangxx), "--target=wasm32", "-std=c++20", "-Oz", "-flto", "-nostdlib",
                "-fno-exceptions", "-fno-rtti", "-fno-builtin", "-fvisibility=hidden",
                "-mbulk-memory", "-mnontrapping-fptoint", "-msign-ext",
                f"-I{RUNTIME_INCLUDE}",
                "-Wl,--no-entry", "-Wl,--export-dynamic", "-Wl,--strip-all", "-Wl,--gc-sections", "-Wl,--lto-O3",
                src_cpp, "-o", str(side_out),
            ])
            if wasm_opt.exists():
                run_cmd([
                    str(wasm_opt), str(side_out), "-o", str(side_out), "-Oz",
                    "--enable-bulk-memory", "--enable-nontrapping-float-to-int", "--enable-sign-ext",
                    "--merge-similar-functions", "--strip-debug", "--strip-producers", "--vacuum", "--dce",
                ])
            if "js_companion" in rule and Path(rule["js_companion"]).exists():
                shutil.copy2(rule["js_companion"], out_dir / Path(rule["js_companion"]).name)

        if runtime == "pbr":
            emit_tailored_loader(analysis, out_dir)
        emit_android_manifest(analysis, out_dir)

        if runtime == "pbr":
            net_script = "<script src='nano_net_transport.js'></script>" if "NETWORKING" in analysis["sideModules"] else ""
            safe_title = xml_escape(analysis["project"])
            (out_dir / "index.html").write_text(
                f"<!doctype html><html><head><meta charset='utf-8'><title>{safe_title} — UE 5.9 Auto-Grown</title>"
                f"<style>html,body,#canvas{{margin:0;width:100%;height:100%;overflow:hidden;background:#05070c}}</style></head>"
                f"<body><canvas id='canvas'></canvas><script src='ue59_core.js'></script>{net_script}<script src='auto_loader.js'></script></body></html>\n",
                encoding="utf-8",
            )
        runtime_files = sorted(
            p for p in out_dir.iterdir()
            if p.is_file() and p.suffix in (".wasm", ".js", ".html") and not p.name.endswith(".br")
        )
    else:
        compile_core_native(cd, out_dir, target, runtime=runtime)
        for feat in analysis["sideModules"]:
            wasm_name, src_cpp = resolve_tier1_side_module(feat, runtime, proj_dir)
            stem = Path(wasm_name).stem
            compile_side_native(src_cpp, out_dir, stem, target)
        emit_native_grown_header(analysis, out_dir, target)
        abi_hdr = (RUNTIME_INCLUDE / "ue59_scene_abi.h") if runtime == "scene" else (PBR_SHOWCASE / "ue59_pbr_abi.h")
        shutil.copy2(abi_hdr, out_dir / abi_hdr.name)
        if target == "android":
            emit_android_manifest(
                analysis, out_dir,
                activity_class="com.callmesensei.ue59nano.MainActivity",
                label_suffix="UE 5.9 Nano-Native",
            )
        runtime_files = sorted(
            p for p in out_dir.iterdir()
            if p.is_file() and p.suffix in (".so", ".dylib", ".a", ".dll") and not p.name.endswith(".br")
        )

    breakdown = []
    tot_raw = tot_br = 0
    for f in runtime_files:
        r = f.stat().st_size
        b = brotli_size(f) if target == "wasm" else r
        tot_raw += r
        tot_br += b
        breakdown.append({"file": f.name, "raw": r, "brotli11": b})

    manifest = {
        "project": analysis["project"],
        "target": target,
        "tier1Runtime": runtime,
        "ubtPlatform": ubt_plat,
        "autoTreeShaken": analysis["mode"] != "off",
        "mode": analysis["mode"],
        "recommendedTier": analysis["recommendedTier"],
        "tier2EscalationReasons": analysis["tier2EscalationReasons"],
        "coreDefines": cd,
        "sideModules": analysis["sideModules"],
        "androidPermissions": analysis["androidPermissions"],
        "offlineZeroNet": "NETWORKING" not in analysis["sideModules"],
        "engineRawBytes": tot_raw,
        "engineBrotli11Bytes": tot_br,
        "files": breakdown,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    ubt_profile = generate_ubt_auto_trim_profile(analysis, platform=ubt_plat)
    ubt_text = json.dumps(ubt_profile, indent=2) + "\n"
    (out_dir / f"{profile_stem}.json").write_text(ubt_text, encoding="utf-8")

    report = {"analysis": analysis, "build": manifest, "ubtProfile": ubt_profile}
    (out_dir / "tree_shake_report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    return report


def verify_core_ifdef_matrix(target: str = "wasm"):
    """
    Built-in CI combinatorial verifier (mitigates #ifdef bitrot across core feature gates!).
    Compiles all-OFF, all-ON, every single-gate-OFF, AND every single-gate-ON combo (16 builds total)
    for --target wasm, android (ARM64 Angelo Clang 24), or macos (ARM64 Angelo Clang 24).
    """
    gates = [
        "UE59_FEAT_SKINNING", "UE59_FEAT_LOD", "UE59_FEAT_SHADOWS", "UE59_FEAT_PLANAR_REFL",
        "UE59_FEAT_BLOOM", "UE59_FEAT_MOTES", "UE59_FEAT_EMBED_BRIDGE",
    ]
    cases = [("all_off", {g: 0 for g in gates}), ("all_on", {g: 1 for g in gates})]
    for g in gates:
        c_off = {k: 1 for k in gates}; c_off[g] = 0
        cases.append((f"only_{g.replace('UE59_FEAT_', '').lower()}_off", c_off))
        c_on = {k: 0 for k in gates}; c_on[g] = 1
        cases.append((f"only_{g.replace('UE59_FEAT_', '').lower()}_on", c_on))

    print(f"=== Verifying Core #ifdef Matrix [{target}] ({len(cases)} builds: all_off, all_on, {len(gates)}x 1-off, {len(gates)}x 1-on) ===")
    with tempfile.TemporaryDirectory(prefix=f"ue59_matrix_{target}_") as td:
        for label, cd in cases:
            out_dir = Path(td) / label
            out_dir.mkdir(parents=True, exist_ok=True)
            if target == "wasm":
                bin_p, _ = compile_core_wasm(cd, out_dir)
                br = brotli_size(bin_p)
                print(f"  [PASS] {label:<28} {bin_p.stat().st_size/1024:>6.2f} KB raw  /  {br/1024:>5.2f} KB Br-11")
            else:
                bin_p = compile_core_native(cd, out_dir, target)
                print(f"  [PASS] {label:<28} {bin_p.stat().st_size/1024:>6.2f} KB native ({bin_p.name})")
    print(f"=== All {len(cases)} matrix combinations [{target}] compiled cleanly! ===")


def print_audit(analysis: dict, build: Optional[dict] = None):
    plat = analysis.get("platform", "Wasm")
    prof_name = auto_profile_name_for_platform(plat)
    print(f"\n================ UE 5.9 TREE-GROWING / TREE-SHAKING COMPILER: {analysis['project']} [{plat}] ================")
    print(f"Project: {analysis['uproject']} (mode={analysis['mode']}, base={analysis['config'].get('TrackABaseProfile')}, scanned {analysis['scannedAssets']} binary .uasset/.umap files)")
    cfg_file = analysis["config"].get("_configFile")
    print(f"Config : {cfg_file} ({Path(cfg_file).name})" if cfg_file else "Config : (built-in defaults — run --init to create Config/AutoTrim.json)")
    tier_note = (
        f"TIER_1_NANO_GROWN (< 100 KB UnrealNano core — grows only required branches from bare PBR seed!)"
        if analysis["recommendedTier"] == "TIER_1_NANO_GROWN"
        else f"TIER_2_FULL_UE_SHAKEN (escalated to full UE C++ via {prof_name}.json due to: {', '.join(analysis['tier2EscalationReasons'])})"
    )
    print(f"Tier   : {tier_note}")
    print(f"{'Capability':<18} {'Layer':<11} {'Decision':<20} {'Provenance / Proof'}")
    print("-" * 96)
    for feat, rule in FEATURE_RULES.items():
        dec = analysis["decisions"][feat]
        ev = analysis["evidence"][feat]
        proof = f"{ev[0]['source']} -> {ev[0]['detail']}" if ev else "Zero references in .uproject / Build.cs / Config / Source / Plugins / Content"
        print(f"{feat:<18} {rule['kind']:<11} {dec:<20} {proof}")
    perms = ", ".join(analysis["androidPermissions"]) if analysis["androidPermissions"] else "NONE (0 permissions — Offline!)"
    print(f"\nAndroid Permissions : {perms}")
    print(f"Core Compile Defines: " + " ".join(f"-D{k}={v}" for k, v in analysis["coreDefines"].items()))
    print(f"Opt-In Side-Modules : {analysis['sideModules'] if analysis['sideModules'] else 'NONE (0 B)'}")
    req_plugins = analysis.get("requiredPlugins") or []
    if req_plugins:
        preview = ", ".join(req_plugins[:12]) + (f" (+{len(req_plugins)-12} more)" if len(req_plugins) > 12 else "")
        print(f"Required Plugins    : {len(req_plugins)} transitive ({preview})")
    if analysis.get("skippedPlugins"):
        print(f"Blocked Auto-Plugins: {', '.join(analysis['skippedPlugins'])} (not auto-enabled on {plat} or stripped subsystem)")
    dyn_warns = analysis.get("dynamicLoadWarnings") or []
    if dyn_warns:
        print(f"Dynamic-Load Warns  : {len(dyn_warns)} reflective/dynamic load site(s) — verify ForceInclude if assets/modules are loaded by string:")
        for w in dyn_warns[:5]:
            print(f"  [WARN] {w['source']}: {w['detail']}")
    if build:
        tgt = build.get("target", "wasm")
        print(f"\n--- Compiled Bare-Minimum Engine Footprint [{tgt}] ---")
        for f in build["files"]:
            if tgt == "wasm":
                print(f"  {f['file']:<26} {f['raw']/1024:>7.2f} KB raw  /  {f['brotli11']/1024:>6.2f} KB Br-11")
            else:
                print(f"  {f['file']:<26} {f['raw']/1024:>7.2f} KB native")
        if tgt == "wasm":
            print(f"  {'TOTAL ENGINE CODE':<26} {build['engineRawBytes']/1024:>7.2f} KB raw  /  {build['engineBrotli11Bytes']/1024:>6.2f} KB Br-11")
        else:
            print(f"  {'TOTAL ENGINE CODE':<26} {build['engineRawBytes']/1024:>7.2f} KB native")


def print_developer_awareness_notice(analysis: dict):
    """Non-blocking developer awareness summary for UBT/UAT/CI/agent logs."""
    stripped = [k for k, v in analysis["enabled"].items() if not v]
    dyn = analysis.get("dynamicLoadWarnings") or []
    cfg_display = analysis["config"].get("_configFile") or str(Path(analysis["uproject"]).parent / "Config" / "AutoTrim.json")
    if stripped:
        print(f"[UE59 AutoTrim Notice] Stripped (0 B): {', '.join(stripped)}")
        print(f"[UE59 AutoTrim Notice] Missing a dynamic/DLC feature? Run: --pin <CAP> --save (active config: {cfg_display}) or set UE_DISABLE_AUTO_TRIM=1.")
    if dyn:
        print(f"[UE59 AutoTrim Notice] Dynamic-load site(s) found ({len(dyn)}): {dyn[0]['source']} ({dyn[0]['detail']}) — confirm runtime-loaded capabilities are included.")


def _atomic_write_text(path: Path, text: str):
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp_name, path)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _update_jsonc_array_in_place(raw_text: str, key: str, values: List[str]) -> str:
    """Updates a JSON array property in-place while preserving surrounding JSONC comments & formatting."""
    formatted = json.dumps(values)
    # Match `"key": [ ... ]` outside single-line comments (line-anchored or after whitespace/brace/comma)
    pat = re.compile(rf'(^|[{{,\s])("{re.escape(key)}"\s*:\s*)\[[^\]]*\]', re.MULTILINE | re.DOTALL)
    if pat.search(raw_text):
        return pat.sub(lambda m: f"{m.group(1)}{m.group(2)}{formatted}", raw_text, count=1)
    # Key not present yet: insert cleanly before the final closing '}'
    idx = raw_text.rfind("}")
    if idx < 0:
        return raw_text
    before = raw_text[:idx].rstrip()
    after = raw_text[idx:]
    # Add trailing comma to preceding non-comment content if needed
    stripped_before = strip_comments(before).rstrip()
    need_comma = bool(stripped_before) and not stripped_before.endswith("{") and not stripped_before.endswith(",")
    if need_comma:
        # Insert comma right after the last non-whitespace char before any trailing line comment
        lines = before.splitlines()
        for li in range(len(lines) - 1, -1, -1):
            code_part = strip_comments(lines[li]).rstrip()
            if code_part:
                # Find where code ends on this line
                cmt_idx = lines[li].find("//")
                if cmt_idx >= 0:
                    lines[li] = lines[li][:cmt_idx].rstrip() + ", " + lines[li][cmt_idx:]
                else:
                    lines[li] = lines[li].rstrip() + ","
                break
        before = "\n".join(lines)
    return f'{before}\n  "{key}": {formatted}\n{after}'


def persist_config_pins(
    proj_dir: Path,
    pin_caps: Optional[List[str]] = None,
    unpin_caps: Optional[List[str]] = None,
    pin_plugins: Optional[List[str]] = None,
    unpin_plugins: Optional[List[str]] = None,
) -> Tuple[Path, dict]:
    """
    Atomically updates ForceInclude/ForceStrip/ForceIncludePlugins/ForceStripPlugins in the active config
    (creating Config/AutoTrim.json if none exists), resolving conflicts cleanly and preserving JSONC comments!
    """
    existing_cfg = resolve_active_config_path(proj_dir)
    cfg_path = existing_cfg or (proj_dir / "Config" / "AutoTrim.json")
    if existing_cfg is not None:
        raw_text = read_text_safe(existing_cfg)
        data = parse_jsonc(raw_text, str(existing_cfg))
    else:
        raw_text = ""
        data = {
            "Enabled": True,
            "Mode": "standalone",
            "ForceInclude": [],
            "ForceStrip": [],
        }

    fi = [x.strip().upper() for x in (data.get("ForceInclude") or []) if isinstance(x, str) and x.strip()]
    fs = [x.strip().upper() for x in (data.get("ForceStrip") or []) if isinstance(x, str) and x.strip()]
    fip = [x.strip() for x in (data.get("ForceIncludePlugins") or []) if isinstance(x, str) and x.strip()]
    fsp = [x.strip() for x in (data.get("ForceStripPlugins") or []) if isinstance(x, str) and x.strip()]

    for c in (pin_caps or []):
        cu = c.strip().upper()
        if cu not in FEATURE_RULES:
            fail_config(f"Unknown capability '{c}'. Valid: {', '.join(FEATURE_RULES.keys())}")
        if cu not in fi:
            fi.append(cu)
        fs = [x for x in fs if x != cu]  # Resolve ForceStrip conflict automatically!

    for c in (unpin_caps or []):
        cu = c.strip().upper()
        if cu not in FEATURE_RULES:
            fail_config(f"Unknown capability '{c}'. Valid: {', '.join(FEATURE_RULES.keys())}")
        fi = [x for x in fi if x != cu]

    for pl in (pin_plugins or []):
        if pl not in fip:
            fip.append(pl)
        fsp = [x for x in fsp if x != pl]

    for pl in (unpin_plugins or []):
        fip = [x for x in fip if x != pl]

    if existing_cfg is not None:
        updated_text = raw_text
        if pin_caps or unpin_caps:
            updated_text = _update_jsonc_array_in_place(updated_text, "ForceInclude", fi)
            if "ForceStrip" in data:
                updated_text = _update_jsonc_array_in_place(updated_text, "ForceStrip", fs)
        if pin_plugins or unpin_plugins:
            updated_text = _update_jsonc_array_in_place(updated_text, "ForceIncludePlugins", fip)
            if "ForceStripPlugins" in data:
                updated_text = _update_jsonc_array_in_place(updated_text, "ForceStripPlugins", fsp)
        # Validate resulting JSONC before touching disk!
        parse_jsonc(updated_text, str(cfg_path))
        _atomic_write_text(cfg_path, updated_text if updated_text.endswith("\n") else updated_text + "\n")
    else:
        data["ForceInclude"] = fi
        data["ForceStrip"] = fs
        if fip:
            data["ForceIncludePlugins"] = fip
        if fsp:
            data["ForceStripPlugins"] = fsp
        _atomic_write_text(cfg_path, json.dumps(data, indent=2) + "\n")

    return cfg_path, {
        "ForceInclude": fi,
        "ForceStrip": fs,
        "ForceIncludePlugins": fip,
        "ForceStripPlugins": fsp,
    }


def persist_force_include(proj_dir: Path, extra_caps: List[str]):
    cfg_path, state = persist_config_pins(proj_dir, pin_caps=extra_caps)
    print(f"[UE59 AutoTrim] Saved ForceInclude={state['ForceInclude']} (ForceStrip={state['ForceStrip']}) -> {cfg_path}")


def scaffold_init_config(proj_dir: Path, json_output: bool = False) -> int:
    existing = resolve_active_config_path(proj_dir)
    if existing is not None:
        fail_config(f"Config already exists at {existing}. Edit it directly or use --pin / --unpin --save.")
    cfg_path = proj_dir / "Config" / "AutoTrim.json"
    template = """{
  // UE 5.9 Build-Time Auto-Trim & Tree-Growing Configuration
  // Docs: docs/WEB_AUTO_TREE_SHAKING.md
  "Enabled": true,
  "Mode": "standalone", // "standalone" | "shared-core" | "off"

  // Pin capabilities loaded dynamically by string / future remote DLC (see --list-capabilities):
  "ForceInclude": [],
  "ForceStrip": [],

  // Pin individual Engine/Project plugins without a dedicated capability key (e.g. "ProceduralMeshComponent"):
  "ForceIncludePlugins": [],

  // Keep Dev/Editor iterations fast (only Shipping trims by default):
  "DevModeTreeShake": false,
  "StrictRuntimeChecks": true,

  // Optional per-platform Tier 2 base TrimProfile overrides:
  "BaseProfiles": {
    "Wasm": "WebLowSpecAndroid",
    "Android": "AndroidLowSpec2021",
    "IOS": "MobileHighEnd",
    "Mac": "DesktopMinimal",
    "Win64": "DesktopMinimal",
    "Linux": "DesktopMinimal"
  }
}
"""
    _atomic_write_text(cfg_path, template)
    if json_output:
        print(json.dumps({"created": str(cfg_path)}, indent=2))
    else:
        print(f"[UE59 AutoTrim] Created {cfg_path}")
        print(f"  Next: python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --analyze-only")
    return EXIT_OK


def cmd_list_capabilities(json_output: bool = False) -> int:
    rows = []
    for cap, rule in FEATURE_RULES.items():
        rows.append({
            "capability": cap,
            "layer": rule["kind"],
            "tier1Effect": rule.get("tier1_effect", ""),
            "tier2Effect": rule.get("tier2_effect", ""),
            "tier2Effective": cap in TIER2_EFFECTIVE_CAPABILITIES,
            "description": rule["desc"],
            "modules": rule.get("modules", []),
            "plugins": rule.get("plugins", []),
        })
    if json_output:
        print(json.dumps({"capabilities": rows}, indent=2))
        return EXIT_OK
    print(f"{'Capability':<18} {'Layer':<11} {'Tier 1 Effect':<44} {'Tier 2 (UBT) Effect'}")
    print("-" * 124)
    for r in rows:
        t1 = (r["tier1Effect"][:41] + "...") if len(r["tier1Effect"]) > 44 else r["tier1Effect"]
        print(f"{r['capability']:<18} {r['layer']:<11} {t1:<44} {r['tier2Effect']}")
    print("\nTip: For plugins with no dedicated capability key (e.g. ProceduralMeshComponent), use --pin plugin:<PluginName> --save.")
    return EXIT_OK


def cmd_explain_capability(cap_raw: str, analysis: Optional[dict] = None, json_output: bool = False) -> int:
    cap = cap_raw.strip().upper()
    if cap not in FEATURE_RULES:
        near = difflib.get_close_matches(cap, list(FEATURE_RULES.keys()), n=1, cutoff=0.55)
        hint = f" Did you mean '{near[0]}'?" if near else ""
        fail_config(f"Unknown capability '{cap_raw}'.{hint} Run --list-capabilities to see all valid keys.")
    rule = FEATURE_RULES[cap]
    info = {
        "capability": cap,
        "layer": rule["kind"],
        "description": rule["desc"],
        "tier1Effect": rule.get("tier1_effect", ""),
        "tier2Effect": rule.get("tier2_effect", ""),
        "tier2Effective": cap in TIER2_EFFECTIVE_CAPABILITIES,
        "modules": rule.get("modules", []),
        "plugins": rule.get("plugins", []),
        "assetClasses": rule.get("asset_classes", []),
        "pinCommand": f"python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --pin {cap} --save",
    }
    if analysis is not None:
        info["project"] = analysis["project"]
        info["platform"] = analysis["platform"]
        info["decision"] = analysis["decisions"][cap]
        info["enabled"] = analysis["enabled"][cap]
        info["evidence"] = analysis["evidence"][cap]
        info["pinCommand"] = f"python3 Engine/Extras/AgentTools/ue59_auto_trim.py {analysis['uproject']} --pin {cap} --save"
    if json_output:
        print(json.dumps(info, indent=2))
        return EXIT_OK
    print(f"=== Capability: {cap} ({rule['kind']}) ===")
    print(f"Description  : {rule['desc']}")
    print(f"Tier 1 Effect: {info['tier1Effect']}")
    print(f"Tier 2 Effect: {info['tier2Effect']}")
    if info["modules"]:
        print(f"Modules      : {', '.join(info['modules'])}")
    if info["plugins"]:
        print(f"Plugins      : {', '.join(info['plugins'])}")
    if analysis is not None:
        print(f"Project State: {info['decision']} ({analysis['project']} [{analysis['platform']}])")
        if info["evidence"]:
            for ev in info["evidence"]:
                print(f"  Evidence   : {ev['source']} -> {ev['detail']}")
        else:
            print("  Evidence   : None found in project sources/config/assets")
    print(f"Pin Command  : {info['pinCommand']}")
    return EXIT_OK


def cmd_status(uproject_path: Path, platform_filter: Optional[str] = None, json_output: bool = False) -> int:
    uproject_path = uproject_path.resolve()
    proj_dir = uproject_path.parent
    cfg_path = resolve_active_config_path(proj_dir)
    trim_dir = proj_dir / "Config" / "TrimProfiles"
    cur_fp = compute_project_fingerprint(proj_dir)

    platforms_to_check: List[str] = []
    if platform_filter:
        platforms_to_check = [normalize_ubt_platform(platform_filter)]
    else:
        for plat in VALID_UBT_PLATFORMS:
            stem = auto_profile_name_for_platform(plat)
            if (trim_dir / f"{stem}.json").is_file():
                platforms_to_check.append(plat)
        if not platforms_to_check:
            platforms_to_check = ["Wasm"]

    results = []
    any_stale = False
    for plat in platforms_to_check:
        stem = auto_profile_name_for_platform(plat)
        prof_path = trim_dir / f"{stem}.json"
        fp_path = proj_dir / "Saved" / "AutoTrim" / f"{stem}.fingerprint"
        analysis = analyze_uproject(uproject_path, platform=plat)
        expected_text = json.dumps(generate_ubt_auto_trim_profile(analysis, platform=plat), indent=2) + "\n"
        saved_fp = fp_path.read_text(encoding="utf-8").strip() if fp_path.is_file() else None
        if not prof_path.is_file():
            state = "MISSING"
            any_stale = True
        elif prof_path.read_text(encoding="utf-8") != expected_text:
            state = "STALE_CONTENT"
            any_stale = True
        elif saved_fp is not None and saved_fp != cur_fp:
            state = "STALE_FINGERPRINT"
            any_stale = True
        else:
            state = "FRESH"
        results.append({
            "platform": plat,
            "profile": str(prof_path),
            "state": state,
            "refreshCommand": f"python3 Engine/Extras/AgentTools/ue59_auto_trim.py {uproject_path} --ubt-only --platform {plat}",
        })

    payload = {
        "project": uproject_path.stem,
        "config": str(cfg_path) if cfg_path else None,
        "fingerprint": cur_fp,
        "status": "STALE" if any_stale else "FRESH",
        "profiles": results,
    }
    if json_output:
        print(json.dumps(payload, indent=2))
        return EXIT_SOUNDNESS_ERR if any_stale else EXIT_OK

    print(f"=== AutoTrim Profile Status: {uproject_path.stem} ===")
    print(f"Config : {cfg_path if cfg_path else '(defaults — no Config/AutoTrim.json)'}")
    for r in results:
        print(f"  [{r['state']:<17}] {r['platform']:<8} -> {r['profile']}")
        if r["state"] != "FRESH":
            print(f"      Refresh: {r['refreshCommand']}")
    return EXIT_SOUNDNESS_ERR if any_stale else EXIT_OK


def cmd_doctor(uproject_path: Optional[Path] = None, json_output: bool = False) -> int:
    checks = []
    ok_all = True

    def add_check(name: str, status: str, detail: str):
        nonlocal ok_all
        if status == "FAIL":
            ok_all = False
        checks.append({"check": name, "status": status, "detail": detail})

    # 1. Bundled Python
    py_cands = [
        ENGINE_ROOT / "Engine/Binaries/ThirdParty/Python3/3.13/Mac/bin/python3",
        ENGINE_ROOT / "Engine/Binaries/ThirdParty/Python3/3.13/Linux/bin/python3",
        ENGINE_ROOT / "Engine/Binaries/ThirdParty/Python3/3.13/Win64/python.exe",
    ]
    bundled_py = next((p for p in py_cands if p.is_file()), None)
    add_check(
        "python",
        "PASS" if bundled_py else "WARN",
        f"Bundled Python 3.13: {bundled_py}" if bundled_py else f"Bundled Python 3.13 not found; using host {sys.executable}",
    )

    # 2. Angelo LLVM / Clang 24
    try:
        clangxx, _, _ = find_angelo_llvm()
        add_check("angelo_llvm", "PASS", f"Found Angelo Clang: {clangxx}")
    except SystemExit as ex:
        add_check("angelo_llvm", "WARN", str(ex))

    # 3. Angelo Android NDK overlay
    try:
        ndk, a_clang, _ = find_angelo_android_ndk()
        add_check("angelo_android_ndk", "PASS", f"Found Angelo Android NDK overlay: {ndk}")
    except SystemExit as ex:
        add_check("angelo_android_ndk", "WARN", str(ex))

    # 4. Emscripten EMSDK
    try:
        emxx, _, _ = find_emsdk()
        add_check("emsdk", "PASS", f"Found Emscripten: {emxx}")
    except SystemExit as ex:
        add_check("emsdk", "WARN", str(ex))

    # 5. Project-specific checks
    if uproject_path is not None:
        up = uproject_path.resolve()
        proj_dir = up.parent
        auto_p = proj_dir / "Config" / "AutoTrim.json"
        web_p = proj_dir / "Config" / "WebTreeShake.json"
        if auto_p.is_file() and web_p.is_file():
            add_check("config_files", "FAIL", f"BOTH {auto_p.name} and {web_p.name} exist — remove {web_p.name} after merging!")
        elif auto_p.is_file():
            add_check("config_files", "PASS", f"Active config: {auto_p}")
        elif web_p.is_file():
            add_check("config_files", "WARN", f"Active legacy config: {web_p} (supported; consider renaming to AutoTrim.json)")
        else:
            add_check("config_files", "PASS", "Using built-in defaults (no Config/AutoTrim.json yet; run --init to customize)")

        # Check Target.cs hooks
        target_files = sorted((proj_dir / "Source").glob("*.Target.cs")) if (proj_dir / "Source").is_dir() else []
        game_targets = [t for t in target_files if not t.name.endswith("Editor.Target.cs")]
        hooked = []
        for tf in game_targets:
            txt = strip_comments(read_text_safe(tf))
            if "ApplyAutoTrimProfile" in txt or "ApplyAutoWebTrimProfile" in txt:
                hooked.append(tf.name)
        if game_targets and hooked:
            add_check("target_cs_hook", "PASS", f"ApplyAutoTrimProfile() hooked in: {', '.join(hooked)}")
        elif game_targets:
            add_check("target_cs_hook", "WARN", f"No ApplyAutoTrimProfile() call found in {', '.join(t.name for t in game_targets)}")
        else:
            add_check("target_cs_hook", "WARN", "No non-Editor *.Target.cs files found under Source/")

        # Check stale profiles if config valid
        if not (auto_p.is_file() and web_p.is_file()):
            trim_dir = proj_dir / "Config" / "TrimProfiles"
            stale_list = []
            if trim_dir.is_dir():
                for plat in VALID_UBT_PLATFORMS:
                    stem = auto_profile_name_for_platform(plat)
                    pp = trim_dir / f"{stem}.json"
                    if not pp.is_file():
                        continue
                    try:
                        an = analyze_uproject(up, platform=plat)
                        exp = json.dumps(generate_ubt_auto_trim_profile(an, platform=plat), indent=2) + "\n"
                        if pp.read_text(encoding="utf-8") != exp:
                            stale_list.append(f"{plat} ({stem}.json)")
                    except SystemExit as ex:
                        add_check(f"profile_{plat}", "FAIL", str(ex))
            if stale_list:
                add_check("profiles_fresh", "WARN", f"Stale generated profiles: {', '.join(stale_list)} — run --ubt-only --platform <Plat>")
            else:
                add_check("profiles_fresh", "PASS", "All existing Auto*Minimal.json profiles match current project state")

    if json_output:
        print(json.dumps({"status": "PASS" if ok_all else "FAIL", "checks": checks}, indent=2))
        return EXIT_OK if ok_all else EXIT_CONFIG_ERR

    print("=== UE 5.9 AutoTrim Doctor ===")
    for c in checks:
        print(f"  [{c['status']:<4}] {c['check']:<20} {c['detail']}")
    return EXIT_OK if ok_all else EXIT_CONFIG_ERR


def prompt_developer_confirmation(analysis: dict) -> Optional[List[str]]:
    """
    Opt-in (--interactive) manual build review prompt.
    Uses numbered choices, case-insensitive input, typo re-prompts, EOF/Ctrl-C handling,
    and exits 3 (EXIT_USER_DECLINED) if the developer aborts so chained commands never deploy stale builds!
    """
    included = [k for k, v in analysis["enabled"].items() if v]
    stripped = [k for k, v in analysis["enabled"].items() if not v]
    dyn = analysis.get("dynamicLoadWarnings") or []
    proj_dir = Path(analysis["uproject"]).parent
    cfg_display = analysis["config"].get("_configFile") or str(proj_dir / "Config" / "AutoTrim.json")

    print("\n--- Interactive Manual Build Review ---")
    print(f"  ACTIVE CONFIG : {cfg_display}")
    print(f"  INCLUDED ({len(included):>2}) : {', '.join(included) if included else 'NONE'}")
    print(f"  STRIPPED ({len(stripped):>2}) : {', '.join(stripped) if stripped else 'NONE'}")
    if dyn:
        print(f"  WARNING       : {len(dyn)} dynamic/soft load site(s) detected (e.g. {dyn[0]['source']} -> {dyn[0]['detail']}).")
        print("                  Runtime string paths or future remote DLC cannot be auto-detected statically!")
    if not stripped:
        return None

    while True:
        print("\nChoose an action:")
        print("  1) Proceed with these stripped capabilities [Y]")
        print("  2) Include additional capabilities [I]")
        print("  3) Abort build (exits with code 3) [N]")
        try:
            ans = input("Selection [1]: ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            print("\nAborted (stdin closed / interrupted).", file=sys.stderr)
            sys.exit(EXIT_USER_DECLINED)
        if ans in ("", "1", "y", "yes"):
            return None
        if ans in ("2", "i", "include"):
            try:
                raw = input(f"Enter capabilities to include (comma-separated from {', '.join(stripped)}): ").strip()
            except (EOFError, KeyboardInterrupt):
                print("\nAborted.", file=sys.stderr)
                sys.exit(EXIT_USER_DECLINED)
            extras = [x.strip().upper() for x in raw.split(",") if x.strip()]
            invalid = [x for x in extras if x not in FEATURE_RULES]
            if invalid:
                print(f"  Unknown capability name(s): {', '.join(invalid)}. Valid: {', '.join(FEATURE_RULES.keys())}")
                continue
            if extras:
                try:
                    save = input(f"Save {extras} to {cfg_display} -> ForceInclude for future builds? [Y/n]: ").strip().lower()
                except (EOFError, KeyboardInterrupt):
                    save = "n"
                if save in ("", "y", "yes"):
                    persist_force_include(proj_dir, extras)
                return extras
            return None
        if ans in ("3", "n", "no", "q", "abort"):
            print(f"\nAborted by developer (exit {EXIT_USER_DECLINED}). To pin capabilities permanently:")
            print(f"  python3 Engine/Extras/AgentTools/ue59_auto_trim.py {analysis['uproject']} --pin AUDIO,NIAGARA_VFX --save")
            sys.exit(EXIT_USER_DECLINED)
        print(f"  Unrecognized choice '{ans}'. Please enter 1 (proceed), 2 (include), or 3 (abort).")


def _split_pin_items(raw_items: List[str], pindex: dict) -> Tuple[List[str], List[str]]:
    """Splits --pin/--unpin entries into (capabilities, plugins). Supports CAP, plugin:Name, or known plugin Name."""
    caps: List[str] = []
    plugs: List[str] = []
    known_plugins = pindex["plugins"]
    for chunk in raw_items:
        for tok in chunk.split(","):
            t = tok.strip()
            if not t:
                continue
            if t.lower().startswith("plugin:"):
                pname = t[len("plugin:"):].strip()
                if not re.fullmatch(r'[A-Za-z0-9_.-]+', pname):
                    fail_config(f"Invalid plugin name '{pname}' in '{t}'")
                plugs.append(pname)
            elif t.upper() in FEATURE_RULES:
                caps.append(t.upper())
            elif t in known_plugins:
                plugs.append(t)
            else:
                near = difflib.get_close_matches(t.upper(), list(FEATURE_RULES.keys()), n=1, cutoff=0.55)
                hint = f" Did you mean capability '{near[0]}'?" if near else " Use 'plugin:<Name>' to pin a custom plugin."
                fail_config(f"Unknown capability or plugin '{t}'.{hint}")
    return caps, plugs


def main():
    epilog = (
        "Exit codes:\n"
        "  0  Success\n"
        "  1  Compiler / tool / I/O failure\n"
        "  2  Configuration or CLI validation error (e.g. invalid key, duplicate configs, unsafe --out)\n"
        "  3  Aborted by developer during --interactive confirmation\n"
        "  4  Soundness gate failure (--verify-cooked) or stale AutoTrim profile (--status / --check)\n"
    )
    ap = argparse.ArgumentParser(
        prog=Path(sys.argv[0]).name if sys.argv else "ue59_auto_trim.py",
        description="UE 5.9 Cross-Platform Build-Time Tree-Growing & Tree-Shaking Compiler (Web + Android/iOS/Mac/Win64/Linux)",
        epilog=epilog,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("uproject", nargs="?", help="Path to Game.uproject")
    ap.add_argument("--out", help="Output bundle directory (Tier 1 builds; must be new, empty, or previously created by this tool)")
    ap.add_argument("--target", choices=VALID_TARGETS, default="wasm", help="Tier 1 build target: wasm | android | macos | ios | linux (default: wasm)")
    ap.add_argument("--platform", help="Tier 2 UBT platform: Wasm | Android | IOS | Mac | Win64 | Linux (defaults from --target)")
    ap.add_argument("--mode", choices=VALID_MODES, help="Override mode: standalone | shared-core | off")
    ap.add_argument("--base-profile", help="Override Tier 2 base TrimProfile name (e.g. AndroidLowSpec2021, MobileHighEnd, DesktopMinimal, MetaQuest3, WebLowSpecAndroid)")
    ap.add_argument("--force-include", help="Comma-separated capabilities to pin ON for this run (e.g. NIAGARA_VFX,AUDIO)")
    ap.add_argument("--force-strip", help="Comma-separated capabilities to force OFF for this run")
    ap.add_argument("--pin", action="append", help="Pin capability or plugin (e.g. --pin AUDIO or --pin plugin:ProceduralMeshComponent); add --save to persist to active config")
    ap.add_argument("--unpin", action="append", help="Remove capability or plugin from ForceInclude / ForceIncludePlugins; add --save to persist")
    ap.add_argument("--save", action="store_true", help="Persist --pin / --unpin edits atomically into active Config/AutoTrim.json (preserving comments)")
    ap.add_argument("--init", action="store_true", help="Scaffold a commented <Project>/Config/AutoTrim.json")
    ap.add_argument("--status", "--check", dest="status", action="store_true", help="Check whether existing Auto<Platform>Minimal.json profiles are fresh (exits 4 if stale)")
    ap.add_argument("--doctor", action="store_true", help="Diagnose Python, Angelo LLVM/NDK, EMSDK, config conflicts, Target.cs hooks, and stale profiles")
    ap.add_argument("--list-capabilities", action="store_true", help="Print every capability and its exact Tier 1 & Tier 2 (UBT) effect")
    ap.add_argument("--explain", metavar="CAPABILITY", help="Explain a single capability (and live project provenance if Game.uproject is given)")
    ap.add_argument("--dry-run", action="store_true", help="Preview profile diff or --out actions without modifying or deleting any file")
    ap.add_argument("--json", dest="json_output", action="store_true", help="Emit machine-readable JSON output for agents/CI")
    ap.add_argument("--allow-tier1-nano", action="store_true", help="Explicitly opt into Tier 1 standalone Nano runtime when zero UE gameplay/subsystem blockers exist")
    ap.add_argument("--tier1-showcase", action="store_true", help="Explicit Tier 1 showcase override (allows Tier 1 build even if project contains UE C++/BP modules)")
    ap.add_argument("--ubt-only", action="store_true", help="Fast Tier 2 UBT mode: only refresh <Project>/Config/TrimProfiles/Auto<Platform>Minimal.json if changed")
    ap.add_argument("--analyze-only", action="store_true", help="Only print capability provenance audit without compiling")
    ap.add_argument("--write-ubt-profile", action="store_true", help="Also overwrite <Project>/Config/TrimProfiles/Auto<Platform>Minimal.json during Tier 1 --out builds")
    ap.add_argument("--no-write-ubt-profile", action="store_true", help="Backwards-compatible no-op (Tier 1 builds do not overwrite project UBT profiles unless --write-ubt-profile is passed)")
    ap.add_argument("--verify-cooked", help="Post-cook soundness gate: verify cooked /Script/<Module> imports under this directory against --receipt (exits 4 on failure)")
    ap.add_argument("--receipt", help="UBT build receipt (*.target) or -Mode=JsonExport JSON used with --verify-cooked")
    ap.add_argument("--verify-matrix", action="store_true", help="CI check: compile all-off, all-on, 7x 1-off, and 7x 1-on core #ifdef combinations (16 builds) for --target")
    ap.add_argument("--interactive", action="store_true", help="Opt-in interactive review prompt before Tier 1 builds (numbered choices; exits 3 on abort)")
    ap.add_argument("-y", "--yes", action="store_true", help="Non-interactive confirmation (default behavior unless --interactive is passed)")
    ap.add_argument("--non-interactive", action="store_true", help="Force non-interactive mode (overrides --interactive; used by UBT/UAT/CI)")
    args = ap.parse_args()

    if args.list_capabilities:
        sys.exit(cmd_list_capabilities(json_output=args.json_output))

    if args.doctor:
        sys.exit(cmd_doctor(Path(args.uproject) if args.uproject else None, json_output=args.json_output))

    if args.verify_matrix:
        verify_core_ifdef_matrix(target=args.target)
        return

    if args.explain and not args.uproject:
        sys.exit(cmd_explain_capability(args.explain, None, json_output=args.json_output))

    if args.verify_cooked:
        if not args.uproject or not args.receipt:
            ap.error("--verify-cooked requires both <Game.uproject> and --receipt <TargetOrJsonExport>")
        rc = verify_cooked_dependencies(
            Path(args.uproject),
            Path(args.verify_cooked),
            Path(args.receipt),
            platform=args.platform,
            json_output=args.json_output,
        )
        sys.exit(rc)

    if not args.uproject:
        ap.error("uproject path is required (or pass --doctor / --list-capabilities / --explain / --verify-matrix)")

    uproject_path = Path(args.uproject).resolve()
    proj_dir = uproject_path.parent

    if args.init:
        sys.exit(scaffold_init_config(proj_dir, json_output=args.json_output))

    if args.status:
        sys.exit(cmd_status(uproject_path, platform_filter=args.platform, json_output=args.json_output))

    pindex = index_all_plugins(proj_dir)
    pin_caps, pin_plugins = _split_pin_items(args.pin or [], pindex)
    unpin_caps, unpin_plugins = _split_pin_items(args.unpin or [], pindex)

    if args.save:
        if not (pin_caps or unpin_caps or pin_plugins or unpin_plugins):
            fail_config("--save requires --pin and/or --unpin")
        cfg_path, state = persist_config_pins(
            proj_dir,
            pin_caps=pin_caps,
            unpin_caps=unpin_caps,
            pin_plugins=pin_plugins,
            unpin_plugins=unpin_plugins,
        )
        if args.json_output:
            print(json.dumps({"config": str(cfg_path), **state}, indent=2))
        else:
            print(f"[UE59 AutoTrim] Updated {cfg_path}")
            print(f"  ForceInclude       : {state['ForceInclude']}")
            print(f"  ForceStrip         : {state['ForceStrip']}")
            if state["ForceIncludePlugins"] or state["ForceStripPlugins"]:
                print(f"  ForceIncludePlugins: {state['ForceIncludePlugins']}")
                print(f"  ForceStripPlugins  : {state['ForceStripPlugins']}")
        if not (args.ubt_only or args.analyze_only or args.out or args.explain):
            return
        # Already saved into config, no need to double-apply as CLI overrides
        pin_caps, pin_plugins = [], []

    ubt_plat = normalize_ubt_platform(args.platform) if args.platform else TARGET_TO_UBT_PLATFORM[args.target]
    fi = [x for x in (args.force_include or "").split(",") if x.strip()] + pin_caps
    fs = [x for x in (args.force_strip or "").split(",") if x.strip()]
    analysis = analyze_uproject(
        uproject_path,
        cli_mode=args.mode,
        cli_force_include=fi,
        cli_force_strip=fs,
        cli_base_profile=args.base_profile,
        platform=ubt_plat,
        cli_allow_tier1=bool(args.allow_tier1_nano or args.tier1_showcase),
        cli_tier1_showcase=bool(args.tier1_showcase),
        cli_force_include_plugins=pin_plugins,
    )

    if args.explain:
        sys.exit(cmd_explain_capability(args.explain, analysis, json_output=args.json_output))

    if args.ubt_only:
        ubt_profile = generate_ubt_auto_trim_profile(analysis, platform=ubt_plat)
        ubt_text = json.dumps(ubt_profile, indent=2) + "\n"
        prof_stem = auto_profile_name_for_platform(ubt_plat)
        ubt_path = proj_dir / "Config" / "TrimProfiles" / f"{prof_stem}.json"
        old_text = ubt_path.read_text(encoding="utf-8") if ubt_path.is_file() else ""
        would_change = (old_text != ubt_text)
        diff_lines = list(difflib.unified_diff(
            old_text.splitlines(),
            ubt_text.splitlines(),
            fromfile=f"{prof_stem}.json (current)",
            tofile=f"{prof_stem}.json (generated)",
            lineterm="",
        ))
        if args.dry_run:
            if args.json_output:
                print(json.dumps({
                    "dryRun": True,
                    "platform": ubt_plat,
                    "profilePath": str(ubt_path),
                    "wouldChange": would_change,
                    "diff": diff_lines,
                    "analysis": analysis,
                }, indent=2))
            else:
                print(f"[UE59 AutoTrim DRY-RUN] {analysis['project']} [{ubt_plat}] -> {ubt_path} ({'WOULD UPDATE' if would_change else 'UNCHANGED'})")
                if diff_lines:
                    print("\n".join(diff_lines))
            return

        changed = write_if_changed(ubt_path, ubt_text)
        fp_path = proj_dir / "Saved" / "AutoTrim" / f"{prof_stem}.fingerprint"
        write_if_changed(fp_path, compute_project_fingerprint(proj_dir) + "\n")
        active = [k for k, v in analysis["enabled"].items() if v]
        if args.json_output:
            print(json.dumps({
                "project": analysis["project"],
                "platform": ubt_plat,
                "config": analysis["config"].get("_configFile"),
                "profilePath": str(ubt_path),
                "changed": changed,
                "activeCapabilities": active,
                "requiredPlugins": analysis["requiredPlugins"],
                "skippedPlugins": analysis.get("skippedPlugins", []),
                "dynamicLoadWarnings": analysis["dynamicLoadWarnings"],
            }, indent=2))
        else:
            print(f"[UE59 AutoTrim UBT] {analysis['project']} [{ubt_plat}] ({'updated' if changed else 'unchanged'}): "
                  f"mode={analysis['mode']} tier={analysis['recommendedTier']} plugins={len(analysis['requiredPlugins'])} "
                  f"active=[{', '.join(active)}] -> {ubt_path}")
            print_developer_awareness_notice(analysis)
        return

    if args.analyze_only or not args.out:
        if args.json_output:
            print(json.dumps({"analysis": analysis}, indent=2))
        else:
            print_audit(analysis)
            print_developer_awareness_notice(analysis)
        return

    if analysis["recommendedTier"] != "TIER_1_NANO_GROWN":
        print(
            f"[UE59 AutoTrim] ERROR: Refusing to build standalone Tier 1 Nano runtime for '{analysis['project']}' "
            f"(classified as {analysis['recommendedTier']}).",
            file=sys.stderr,
        )
        for reason in analysis["tier2EscalationReasons"]:
            print(f"  - Blocker: {reason}", file=sys.stderr)
        print(
            "  Use Tier 2 full-UE builds (ApplyAutoTrimProfile() / --ubt-only), or pass --allow-tier1-nano "
            "(for clean standalone projects) / --tier1-showcase (for explicit Nano showcase builds).",
            file=sys.stderr,
        )
        sys.exit(EXIT_CONFIG_ERR)

    out_path = Path(args.out).resolve()
    if args.dry_run:
        check_safe_out_dir(out_path, proj_dir)
        action = "REPLACE_EXISTING_BUNDLE" if (out_path.exists() and any(out_path.iterdir())) else "CREATE_NEW_DIR"
        preview = {
            "dryRun": True,
            "target": args.target,
            "outDir": str(out_path),
            "outAction": action,
            "coreDefines": analysis["coreDefines"],
            "sideModules": analysis["sideModules"],
            "androidPermissions": analysis["androidPermissions"],
        }
        if args.json_output:
            print(json.dumps(preview, indent=2))
        else:
            print(f"[UE59 AutoTrim DRY-RUN] target={args.target} out={out_path} action={action}")
            print(f"  Core defines : {analysis['coreDefines']}")
            print(f"  Side modules : {analysis['sideModules'] or 'NONE (0 B)'}")
            print(f"  Permissions  : {analysis['androidPermissions'] or 'NONE (0 perms)'}")
        return

    # Prompting is OPT-IN (--interactive) so automated agents & CI never hang on a pseudo-TTY!
    if args.interactive and not args.yes and not args.non_interactive and not os.environ.get("CI"):
        extra_caps = prompt_developer_confirmation(analysis)
        if extra_caps:
            fi = fi + [c for c in extra_caps if c not in fi]
            analysis = analyze_uproject(
                uproject_path,
                cli_mode=args.mode,
                cli_force_include=fi,
                cli_force_strip=fs,
                cli_base_profile=args.base_profile,
                platform=ubt_plat,
                cli_allow_tier1=bool(args.allow_tier1_nano or args.tier1_showcase),
                cli_tier1_showcase=bool(args.tier1_showcase),
                cli_force_include_plugins=pin_plugins,
            )
    else:
        if not args.json_output:
            print_developer_awareness_notice(analysis)

    report = build_bare_minimum(
        analysis,
        out_path,
        write_ubt_profile=bool(args.write_ubt_profile and not args.no_write_ubt_profile),
        target=args.target,
    )
    if args.json_output:
        print(json.dumps(report, indent=2))
    else:
        print_audit(analysis, report["build"])


if __name__ == "__main__":
    main()
