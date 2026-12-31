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
VALID_WEB_BACKENDS = ("auto", "webgpu", "webgl2")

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
    "WebBackend",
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


_ORIG_READ_TEXT_SAFE = read_text_safe


def _read_ubt_ini_text(path: Path) -> str:
    """Matches C# StreamReader(path) BOM decoding: UTF-32LE/BE, UTF-16LE/BE, UTF-8 BOM, or UTF-8 (never BOM-less UTF-16)."""
    if read_text_safe is not _ORIG_READ_TEXT_SAFE:
        return read_text_safe(path)
    try:
        raw = path.read_bytes()
    except OSError as ex:
        raise SystemExit(f"[UE59 AutoTrim Error] Unreadable input file {path}: {ex}")
    if raw.startswith(b"\xff\xfe\x00\x00"):
        return raw[4:].decode("utf-32-le", errors="replace")
    if raw.startswith(b"\x00\x00\xfe\xff"):
        return raw[4:].decode("utf-32-be", errors="replace")
    if raw.startswith(b"\xff\xfe"):
        return raw[2:].decode("utf-16-le", errors="replace")
    if raw.startswith(b"\xfe\xff"):
        return raw[2:].decode("utf-16-be", errors="replace")
    if raw.startswith(b"\xef\xbb\xbf"):
        return raw[3:].decode("utf-8", errors="replace")
    return raw.decode("utf-8", errors="replace")


def _read_ue_ini_text(path: Path) -> str:
    """Matches C++ FFileHelper::LoadFileToString BOM-only decoding (never guesses BOM-less UTF-16) and stops at NUL."""
    if read_text_safe is not _ORIG_READ_TEXT_SAFE:
        return read_text_safe(path).split("\x00", 1)[0]
    try:
        raw = path.read_bytes()
    except OSError as ex:
        raise SystemExit(f"[UE59 AutoTrim Error] Unreadable input file {path}: {ex}")
    if raw.startswith(b"\xff\xfe"):
        txt = raw[2:].decode("utf-16-le", errors="replace")
    elif raw.startswith(b"\xfe\xff"):
        txt = raw[2:].decode("utf-16-be", errors="replace")
    elif raw.startswith(b"\xef\xbb\xbf"):
        txt = raw[3:].decode("utf-8", errors="replace")
    else:
        txt = raw.decode("utf-8", errors="replace")
    return txt.split("\x00", 1)[0]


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


_ALL_UBT_CONFIGS = ("Debug", "DebugGame", "Development", "Test", "Shipping")


def _extract_opt_str_list(obj: dict, *keys: str) -> Optional[List[str]]:
    """Returns None if none of the keys are present as a list, or the exact list (preserving explicitly empty [])."""
    for k in keys:
        if k in obj and isinstance(obj[k], list):
            return [str(x) for x in obj[k] if isinstance(x, str)]
    return None


def _plugin_ref_allowed_configs(ref: dict) -> List[str]:
    """Returns the subset of UBT target configurations permitted by TargetConfigurationAllowList/DenyList."""
    cfg_allow = _extract_opt_str_list(ref, "TargetConfigurationAllowList", "WhitelistTargetConfigurations")
    cfg_deny = _extract_opt_str_list(ref, "TargetConfigurationDenyList", "BlacklistTargetConfigurations")
    allowed = list(_ALL_UBT_CONFIGS)
    if cfg_allow is not None and len(cfg_allow) > 0:
        allow_l = {c.strip().lower() for c in cfg_allow}
        allowed = [c for c in allowed if c.lower() in allow_l]
    if cfg_deny is not None and len(cfg_deny) > 0:
        deny_l = {c.strip().lower() for c in cfg_deny}
        allowed = [c for c in allowed if c.lower() not in deny_l]
    return allowed


def _plugin_ref_allows_platform(ref: dict, platform: Optional[str], target_type: str = "Game") -> bool:
    """
    Matches UBT PluginReferenceDescriptor.IsEnabledForTarget / IsEnabledForPlatform / IsSupportedTargetPlatform
    (PluginReferenceDescriptor.cs:325-447) across .uproject and .uplugin references.
    - When Enabled=false, UBT ignores platform/target/config restrictions (line 325).
    - Enforces target_type (default 'Game' for packaged game targets, rejecting Editor/Client-only or Game-denied refs).
    - Uses TryGetStringArrayFieldWithDeprecatedFallback priority (PlatformAllowList > WhitelistPlatforms,
      PlatformDenyList > BlacklistPlatforms) and ordinal platform matching matching C# string[].Contains(Platform.ToString()).
    - When HasExplicitPlatforms=true, BOTH SupportedTargetPlatforms AND PlatformAllowList must explicitly include platform!
    """
    if ref.get("Enabled") is False:
        return True
    target_allow = _extract_opt_str_list(ref, "TargetAllowList", "WhitelistTargets")
    if target_allow is not None and len(target_allow) > 0:
        if not any(t.strip().lower() == target_type.lower() for t in target_allow):
            return False
    target_deny = _extract_opt_str_list(ref, "TargetDenyList", "BlacklistTargets")
    if target_deny is not None and any(t.strip().lower() == target_type.lower() for t in target_deny):
        return False
    if not _plugin_ref_allowed_configs(ref):
        return False
    if platform is None:
        return True
    plat_str = platform.strip()
    has_explicit = bool(ref.get("HasExplicitPlatforms", False))
    # Exact match to PluginReferenceDescriptor.cs:327-328 & 364-447 (ordinal string[].Contains(Platform.ToString()))
    deny_list = _extract_opt_str_list(ref, "PlatformDenyList", "BlacklistPlatforms")
    if deny_list is not None and plat_str in deny_list:
        return False

    stp = _extract_opt_str_list(ref, "SupportedTargetPlatforms")
    pal = _extract_opt_str_list(ref, "PlatformAllowList", "WhitelistPlatforms")
    if has_explicit:
        # PluginReferenceDescriptor.cs:370-375 (IsEnabledForPlatform) AND 439-441 (IsSupportedTargetPlatform) MUST BOTH pass!
        if stp is None or plat_str not in stp:
            return False
        if pal is None or plat_str not in pal:
            return False
    else:
        if stp is not None and len(stp) > 0 and plat_str not in stp:
            return False
        if pal is not None and len(pal) > 0 and plat_str not in pal:
            return False
    return True


def _union_ci(dst: List[str], src: List[str]) -> List[str]:
    out = list(dst)
    seen = {x.lower() for x in out}
    for x in src:
        if x.lower() not in seen:
            seen.add(x.lower())
            out.append(x)
    return out


def _union_ord(dst: List[str], src: List[str]) -> List[str]:
    out = list(dst)
    seen = set(out)
    for x in src:
        if x not in seen:
            seen.add(x)
            out.append(x)
    return out


_CANON_MOD_HOST_TYPE: Dict[str, str] = {
    t.lower(): t
    for t in (
        "Default", "Runtime", "RuntimeNoCommandlet", "RuntimeAndProgram",
        "CookedOnly", "UncookedOnly", "Developer", "DeveloperTool",
        "Editor", "EditorNoCommandlet", "EditorAndProgram",
        "Program", "ServerOnly", "ClientOnly", "ClientOnlyNoCommandlet", "External",
    )
}
_ALWAYS_NON_GAME_MOD_TYPES = {"Editor", "EditorNoCommandlet", "EditorAndProgram", "UncookedOnly", "Program", "Developer"}
_GAME_ALL_CFG_MOD_TYPES = {
    "Runtime", "RuntimeNoCommandlet", "RuntimeAndProgram",
    "CookedOnly", "ServerOnly", "ClientOnly", "ClientOnlyNoCommandlet",
}
_DEV_TOOL_CONFIGS = {"Debug", "DebugGame", "Development"}


def _normalize_module_host_type(raw_type: Any) -> str:
    """Case-insensitive ModuleHostType enum parsing matching ModuleDescriptor.cs:266 & JsonObject.cs:596."""
    s = str(raw_type if raw_type is not None else "Runtime").strip()
    if not s:
        return "Runtime"
    return _CANON_MOD_HOST_TYPE.get(s.lower(), s)


def _discover_rules_files_recursively(root_dir: Path, want_ext: str) -> List[Path]:
    """
    Exact recursive rules file discovery matching EpicGames.Build.System.Rules.PopulateRecursively()
    (Rules.cs:319-428) — respects .build.cs, .uplugin, .csproj, .ubtignore, and __External* boundaries!
    """
    out: List[Path] = []
    if not root_dir.is_dir():
        return out
    stack = [root_dir]
    while stack:
        cur = stack.pop()
        try:
            entries = sorted(cur.iterdir(), key=lambda p: p.name)
        except OSError:
            continue
        b_search_sub = True
        b_is_plugin = False
        b_is_csproj = False
        for ent in entries:
            if not ent.is_file():
                continue
            nl = ent.name.lower()
            if nl.endswith(".build.cs"):
                if want_ext == ".build.cs":
                    out.append(ent)
                b_search_sub = False
            elif nl.endswith(".target.cs"):
                if want_ext == ".target.cs":
                    out.append(ent)
            elif nl.endswith(".automation.csproj") or nl.endswith(".ubtplugin.csproj"):
                b_search_sub = False
            elif nl.endswith(".uplugin"):
                b_is_plugin = True
                b_search_sub = False
            elif nl.endswith(".csproj"):
                b_is_csproj = True
            elif ent.name == ".ubtignore":
                b_search_sub = False
        if b_is_plugin:
            for sub_name in ("Source", "Build"):
                sd = cur / sub_name
                if sd.is_dir():
                    stack.append(sd)
        if not b_search_sub:
            continue
        for ent in entries:
            if not ent.is_dir():
                continue
            dn = ent.name
            if b_is_csproj:
                if dn in ("bin", "obj"):
                    continue
            elif dn.startswith("__External"):
                continue
            stack.append(ent)
    return sorted(out)


def _parse_single_module_desc(m: dict) -> dict:
    return {
        "Name": m["Name"],
        "Type": _normalize_module_host_type(m.get("Type", "Runtime")),
        "PlatformAllowList": _extract_opt_str_list(m, "PlatformAllowList", "WhitelistPlatforms"),
        "PlatformDenyList": _extract_opt_str_list(m, "PlatformDenyList", "BlacklistPlatforms"),
        "HasExplicitPlatforms": bool(m.get("HasExplicitPlatforms", False)),
        "TargetAllowList": _extract_opt_str_list(m, "TargetAllowList", "WhitelistTargets"),
        "TargetDenyList": _extract_opt_str_list(m, "TargetDenyList", "BlacklistTargets"),
        "TargetConfigurationAllowList": _extract_opt_str_list(m, "TargetConfigurationAllowList", "WhitelistTargetConfigurations"),
        "TargetConfigurationDenyList": _extract_opt_str_list(m, "TargetConfigurationDenyList", "BlacklistTargetConfigurations"),
        "GameTargetAllowList": _extract_opt_str_list(m, "GameTargetAllowList"),
        "GameTargetDenyList": _extract_opt_str_list(m, "GameTargetDenyList"),
    }


def index_all_plugins(proj_dir: Path) -> dict:
    """
    Indexes all Engine and Project .uplugin descriptors (module -> plugin name, transitive plugin deps including
    optional edges, runtime module types, and platform-extension merges matching UBT Plugins.cs:425-677). Cached per project.
    """
    proj_dir = proj_dir.resolve()
    cache_key = str(proj_dir)
    if cache_key in _PLUGIN_INDEX_CACHE:
        return _PLUGIN_INDEX_CACHE[cache_key]

    plugins: Dict[str, dict] = {}
    module_to_plugin: Dict[str, str] = {}
    module_types: Dict[str, str] = {}

    roots: List[Tuple[Path, bool, Optional[str]]] = [
        (ENGINE_ROOT / "Engine" / "Plugins", False, None),
        (proj_dir / "Plugins", True, None),
    ]
    # Also discover platform plugins & extensions (<Engine|Project>/Platforms/<Plat>/Plugins/**/*.uplugin)
    for base_plat_root, is_proj in ((ENGINE_ROOT / "Engine" / "Platforms", False), (proj_dir / "Platforms", True)):
        if base_plat_root.is_dir():
            for psub in sorted(base_plat_root.iterdir()):
                pl_dir = psub / "Plugins"
                if pl_dir.is_dir():
                    roots.append((pl_dir, is_proj, psub.name))

    _non_rt = {"Editor", "EditorNoCommandlet", "EditorAndProgram", "UncookedOnly", "Program", "Developer"}
    parsed_entries: List[Tuple[Path, bool, Optional[str], Optional[str], str, dict, bool]] = []
    for root, is_proj, plat_ext in roots:
        if not root.exists():
            continue
        ext_plat_norm = ("Win64" if plat_ext.lower() == "windows" else plat_ext) if plat_ext else None
        for up in sorted(root.rglob("*.uplugin")):
            try:
                raw = parse_jsonc(read_text_safe(up), str(up))
            except SystemExit:
                continue
            is_ext = bool(raw.get("bIsPluginExtension", False))
            parsed_entries.append((up, is_proj, plat_ext, ext_plat_norm, up.stem, raw, is_ext))

    def _parse_mods_and_deps(raw: dict) -> Tuple[List[dict], List[dict]]:
        mods: List[dict] = []
        for m in raw.get("Modules", []) or []:
            if isinstance(m, dict) and isinstance(m.get("Name"), str):
                mods.append(_parse_single_module_desc(m))
        deps: List[dict] = []
        for p in (raw.get("Plugins", []) or []):
            if not (isinstance(p, dict) and isinstance(p.get("Name"), str)):
                continue
            # Exact match to PluginReferenceDescriptor.cs:325-348:
            # - Keep ALL dep entries including Enabled=false (Plugins.cs:585 uses disabled parent to block child re-enable)
            # - ONLY parse platform/target/config lists when Enabled == true (disabled refs discard restrictions!)
            # - Normalize deprecated Whitelist/Blacklist fields up front and preserve Optional=true edges.
            is_dep_enabled = bool(p.get("Enabled", False))
            deps.append({
                "Name": p["Name"],
                "Enabled": is_dep_enabled,
                "Optional": bool(p.get("Optional", False)),
                "SupportedTargetPlatforms": _extract_opt_str_list(p, "SupportedTargetPlatforms") if is_dep_enabled else None,
                "PlatformAllowList": _extract_opt_str_list(p, "PlatformAllowList", "WhitelistPlatforms") if is_dep_enabled else None,
                "PlatformDenyList": _extract_opt_str_list(p, "PlatformDenyList", "BlacklistPlatforms") if is_dep_enabled else None,
                "HasExplicitPlatforms": bool(p.get("HasExplicitPlatforms", False)) if is_dep_enabled else False,
                "TargetAllowList": _extract_opt_str_list(p, "TargetAllowList", "WhitelistTargets") if is_dep_enabled else None,
                "TargetDenyList": _extract_opt_str_list(p, "TargetDenyList", "BlacklistTargets") if is_dep_enabled else None,
                "TargetConfigurationAllowList": _extract_opt_str_list(p, "TargetConfigurationAllowList", "WhitelistTargetConfigurations") if is_dep_enabled else None,
                "TargetConfigurationDenyList": _extract_opt_str_list(p, "TargetConfigurationDenyList", "BlacklistTargetConfigurations") if is_dep_enabled else None,
            })
        return mods, deps

    # Pass 1 (Plugins.cs:647-663): register all non-extension parent/standalone plugins first
    for up, is_proj, plat_ext, ext_plat_norm, pname, raw, is_ext in parsed_entries:
        if is_ext:
            continue
        mods, deps = _parse_mods_and_deps(raw)
        has_runtime = (not mods) or any(m["Type"] not in _non_rt for m in mods)
        has_explicit_platforms = bool(raw.get("HasExplicitPlatforms", False))
        supported_plats = _extract_opt_str_list(raw, "SupportedTargetPlatforms", "WhitelistPlatforms")
        if ext_plat_norm and supported_plats is None and not has_explicit_platforms:
            # Standalone platform plugin (e.g. Platforms/Wasm/Plugins/.../WasmDeviceProfileSelector.uplugin)
            supported_plats = [ext_plat_norm]
        for m in mods:
            module_to_plugin[m["Name"]] = pname
            module_types[m["Name"]] = m["Type"]
        raw_enabled_by_default = raw.get("EnabledByDefault", None)
        plugins[pname] = {
            "name": pname,
            "path": up,
            "dir": up.parent,
            "isProject": is_proj,
            "platformExtension": plat_ext,
            "modules": mods,
            "hasRuntime": has_runtime,
            "hasExplicitPlatforms": has_explicit_platforms,
            "supportedPlatforms": supported_plats,
            "deps": deps,
            # Preserve tri-state EnabledByDefault (True / False / None) matching Plugins.cs:116-133 IsEnabledByDefault()!
            "enabledByDefault": bool(raw_enabled_by_default) if isinstance(raw_enabled_by_default, bool) else None,
            "extraDirs": [],
        }

    # Pass 2 (Plugins.cs:425-618, 666-669): merge ONLY bIsPluginExtension=true child plugins into matching parents
    for up, is_proj, plat_ext, ext_plat_norm, pname, raw, is_ext in parsed_entries:
        if not is_ext:
            continue
        if "_" not in pname:
            continue
        cand_parent = pname.rsplit("_", 1)[0]
        merged_parent_key = None
        for existing_k, existing_info in plugins.items():
            if existing_k.lower() == cand_parent.lower() and existing_info.get("isProject") == is_proj:
                merged_parent_key = existing_k
                break
        if merged_parent_key is None:
            continue
        parent = plugins[merged_parent_key]
        mods, deps = _parse_mods_and_deps(raw)
        # Merge SupportedTargetPlatforms (Plugins.cs:470-480)
        child_sp = _extract_opt_str_list(raw, "SupportedTargetPlatforms", "WhitelistPlatforms")
        if child_sp is not None:
            if parent["supportedPlatforms"] is None:
                parent["supportedPlatforms"] = list(child_sp)
            else:
                parent["supportedPlatforms"] = _union_ci(parent["supportedPlatforms"], child_sp)
        # Merge Modules (Plugins.cs:483-520)
        for m in mods:
            module_to_plugin[m["Name"]] = merged_parent_key
            module_types.setdefault(m["Name"], m["Type"])
            existing_mod = next(
                (pm for pm in parent["modules"] if pm["Name"] == m["Name"] and pm["Type"] == m["Type"]),
                None,
            )
            if existing_mod is not None:
                if m["PlatformAllowList"] is not None:
                    if existing_mod["PlatformAllowList"] is None:
                        existing_mod["PlatformAllowList"] = list(m["PlatformAllowList"])
                    else:
                        existing_mod["PlatformAllowList"] = _union_ci(existing_mod["PlatformAllowList"], m["PlatformAllowList"])
                if m["PlatformDenyList"] is not None:
                    if existing_mod["PlatformDenyList"] is None:
                        existing_mod["PlatformDenyList"] = list(m["PlatformDenyList"])
                    else:
                        existing_mod["PlatformDenyList"] = _union_ci(existing_mod["PlatformDenyList"], m["PlatformDenyList"])
            else:
                parent["modules"].append(m)
                if m["Type"] not in _non_rt:
                    parent["hasRuntime"] = True
        # Merge Plugins deps matching UBT Plugins.cs:575-616 verbatim:
        # - Match by Name (ordinal), including Enabled=false parent entries (never flips parent Enabled or Optional
        #   and never merges SupportedTargetPlatforms on PluginReferenceDescriptor!)
        # - Merge PlatformAllowList ONLY when both parent and child have one (ordinal Union);
        #   merge PlatformDenyList when child has one (ordinal Union). Disabled child entries have None lists!
        for d in deps:
            existing_dep = next((pd for pd in parent["deps"] if pd["Name"] == d["Name"]), None)
            if existing_dep is not None:
                if existing_dep["PlatformAllowList"] is not None and d["PlatformAllowList"] is not None:
                    existing_dep["PlatformAllowList"] = _union_ord(existing_dep["PlatformAllowList"], d["PlatformAllowList"])
                if d["PlatformDenyList"] is not None:
                    if existing_dep["PlatformDenyList"] is None:
                        existing_dep["PlatformDenyList"] = list(d["PlatformDenyList"])
                    else:
                        existing_dep["PlatformDenyList"] = _union_ord(existing_dep["PlatformDenyList"], d["PlatformDenyList"])
            else:
                parent["deps"].append(d)
        parent["extraDirs"].append((up.parent, ext_plat_norm))

    res = {"plugins": plugins, "module_to_plugin": module_to_plugin, "module_types": module_types}
    _PLUGIN_INDEX_CACHE[cache_key] = res
    return res


def plugin_descriptor_supports_platform(info: Optional[dict], platform: str) -> bool:
    """
    Plugin-level eligibility matching PluginDescriptor.SupportsTargetPlatform() (PluginDescriptor.cs:780-790).
    Separate from per-module compilation eligibility so content-bearing / Editor-module / platform-excluded-module
    plugins still traverse their .uplugin dependencies identically to UEBuildTarget.cs:6469, 6518-6565!
    """
    if not info:
        return True
    plat_l = platform.strip().lower()
    supported = info.get("supportedPlatforms")
    has_explicit = bool(info.get("hasExplicitPlatforms", False))
    if has_explicit:
        if supported is None or not any(p.strip().lower() == plat_l for p in supported):
            return False
    else:
        if supported is not None and len(supported) > 0 and not any(p.strip().lower() == plat_l for p in supported):
            return False
    return True


def module_is_compiled_on_platform(
    m: dict,
    platform: str,
    target_type: str = "Game",
    target_config: Optional[str] = None,
    target_names: Optional[Set[str]] = None,
) -> bool:
    """
    Per-module compilation eligibility matching ModuleDescriptor.IsCompiledInConfiguration()
    (ModuleDescriptor.cs:678-814) and TargetRules.bBuildDeveloperTools (TargetRules.cs:1267).
    """
    plat_l = platform.strip().lower()
    allow = m.get("PlatformAllowList")
    deny = m.get("PlatformDenyList")
    # ModuleDescriptor.cs:685: non-null PlatformAllowList (even empty []) disallows platforms not listed!
    if allow is not None and not any(p.strip().lower() == plat_l for p in allow):
        return False
    if deny is not None and any(p.strip().lower() == plat_l for p in deny):
        return False
    t_allow = m.get("TargetAllowList")
    if isinstance(t_allow, list) and len(t_allow) > 0 and not any(t.strip().lower() == target_type.lower() for t in t_allow):
        return False
    t_deny = m.get("TargetDenyList")
    if isinstance(t_deny, list) and any(t.strip().lower() == target_type.lower() for t in t_deny):
        return False
    if target_config is not None:
        cfg_l = target_config.strip().lower()
        c_allow = m.get("TargetConfigurationAllowList")
        if isinstance(c_allow, list) and len(c_allow) > 0 and not any(c.strip().lower() == cfg_l for c in c_allow):
            return False
        c_deny = m.get("TargetConfigurationDenyList")
        if isinstance(c_deny, list) and any(c.strip().lower() == cfg_l for c in c_deny):
            return False
    if target_type.lower() != "program" and target_names:
        gt_allow = m.get("GameTargetAllowList")
        gt_deny = m.get("GameTargetDenyList")
        if not any(
            (gt_allow is None or len(gt_allow) == 0 or tn in gt_allow)
            and (gt_deny is None or tn not in gt_deny)
            for tn in target_names
        ):
            return False
    mtype = _normalize_module_host_type(m.get("Type", "Runtime"))
    tt_l = target_type.lower()
    if tt_l == "game":
        if mtype in _GAME_ALL_CFG_MOD_TYPES:
            return True
        if mtype == "DeveloperTool":
            # TargetRules.cs:1267: bBuildDeveloperTools defaults to Configuration != Test && Configuration != Shipping
            return target_config is None or target_config in _DEV_TOOL_CONFIGS
        return False
    if mtype in _ALWAYS_NON_GAME_MOD_TYPES:
        return False
    return True


def module_allowed_configs(
    m: dict,
    platform: str,
    target_type: str = "Game",
    target_names: Optional[Set[str]] = None,
) -> List[str]:
    """Returns the exact UBT configurations in which ModuleDescriptor m is compiled."""
    return [
        c for c in _ALL_UBT_CONFIGS
        if module_is_compiled_on_platform(m, platform, target_type=target_type, target_config=c, target_names=target_names)
    ]


def plugin_supports_platform(
    info: Optional[dict],
    platform: str,
    target_type: str = "Game",
    target_names: Optional[Set[str]] = None,
) -> bool:
    """
    Returns True when a plugin descriptor has at least one eligible module in any UBT config (or no modules).
    """
    if not plugin_descriptor_supports_platform(info, platform):
        return False
    if not info:
        return True
    mods = info.get("modules") or []
    if not mods:
        return bool(info.get("hasRuntime", True))
    return any(
        bool(module_allowed_configs(m, platform, target_type=target_type, target_names=target_names))
        for m in mods
    )


def expand_transitive_plugins(
    seed_plugins: Set[str],
    disabled_plugins: Set[str],
    pindex: dict,
    platform: Optional[str] = None,
    include_optional: bool = False,
    unconditional_configs_only: bool = True,
    target_config: Optional[str] = None,
    descriptor_only_eligibility: bool = False,
    blocked_dep_plugins: Optional[Set[str]] = None,
    pinned_plugins: Optional[Set[str]] = None,
) -> Set[str]:
    """
    Computes transitive .uplugin dependency closure starting from seed_plugins (case-insensitive like UBT,
    respecting disabled_plugins for direct seeds, blocked_dep_plugins for TargetRules.ShouldIgnorePluginDependency(),
    pinned_plugins for explicit ForceIncludePlugins overrides, per-reference platform/target/config lists,
    optional edges, and plugin eligibility).
    When descriptor_only_eligibility=True, mirrors UEBuildTarget.cs:6469,6518-6565 by checking ONLY
    PluginDescriptor.SupportsTargetPlatform() during graph traversal (keeping module eligibility separate!).
    """
    plugins = pindex["plugins"]
    canon = {k.lower(): k for k in plugins}
    disabled_lower = {d.lower() for d in disabled_plugins}
    dep_blocked_lower = disabled_lower if blocked_dep_plugins is None else {d.lower() for d in blocked_dep_plugins}
    pinned_lower = {p.lower() for p in (pinned_plugins or ())}
    def _eligible(pinfo: dict) -> bool:
        if descriptor_only_eligibility:
            return platform is None or plugin_descriptor_supports_platform(pinfo, platform)
        return bool(pinfo.get("hasRuntime", True)) and (platform is None or plugin_supports_platform(pinfo, platform))
    out: Set[str] = set()
    for raw_p in seed_plugins:
        p = canon.get(raw_p.lower(), raw_p)
        is_pinned = p.lower() in pinned_lower
        if not is_pinned and p.lower() in disabled_lower:
            continue
        if not is_pinned and p in plugins and not _eligible(plugins[p]):
            continue
        out.add(p)
    queue = list(out)
    while queue:
        cur = queue.pop()
        info = plugins.get(cur)
        if not info:
            continue
        for dep_entry in info["deps"]:
            if isinstance(dep_entry, dict):
                if not dep_entry.get("Enabled", True):
                    continue
                is_opt_dep = bool(dep_entry.get("Optional", False))
                if is_opt_dep and not include_optional:
                    continue
                if not _plugin_ref_allows_platform(dep_entry, platform):
                    continue
                allowed_cfgs = _plugin_ref_allowed_configs(dep_entry)
                if target_config is not None:
                    if target_config not in allowed_cfgs:
                        continue
                elif unconditional_configs_only and len(allowed_cfgs) < len(_ALL_UBT_CONFIGS):
                    continue
                raw_dep = dep_entry["Name"]
            else:
                is_opt_dep = False
                raw_dep = str(dep_entry)
            dep = canon.get(raw_dep.lower(), raw_dep)
            dep_info = plugins.get(dep)
            dep_pinned = dep.lower() in pinned_lower
            # Never emit a missing optional transitive dependency (UEBuildTarget.cs:6456-6461)
            if is_opt_dep and dep_info is None:
                continue
            if not dep_pinned and dep_info and not _eligible(dep_info):
                continue
            if (dep_pinned or dep.lower() not in dep_blocked_lower) and dep not in out:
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
        "tier1_effect": "Compiles host messaging & telemetry bridge into core (-DUE59_FEAT_EMBED_BRIDGE=1) and enables drop-in UEAL .aar/.xcframework packaging",
        "tier2_effect": "Core runtime module (Engine/Source/Runtime/UnrealEmbed — always linked in Launch; auto-enabled & tracked for -BuildAsLibrary)",
        "desc": "In-app native/WebView/Unreal-as-a-Library messaging bridge (UnrealEmbed / UnrealEmbedHost / Expo)",
        "modules": ["UnrealEmbed"],
        "cpp_patterns": [r'\bUUnrealEmbedSubsystem\b', r'\bFUnrealEmbedBridge\b', r'\bUnrealEmbed\b'],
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
        "tier2_effect": "Toggles bCompileUMG + bCompileFreeType + bCompileHarfBuzz (when I18N_ICU is ON)",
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
        "tier2_effect": "Toggles bCompileLandscape (prunes Landscape startup load, scene proxy, grass queries & vertex factory)",
        "desc": "Terrain Landscape & Foliage streaming",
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
    "CINEMATIC_CAMERA": {
        "kind": "ubt_only",
        "tier1_effect": "Escalates project to Tier 2 (full UE C++ required for CinematicCamera)",
        "tier2_effect": "Toggles bCompileCinematicCamera in Auto<Platform>Minimal.json (also kept ON when SEQUENCER is active)",
        "desc": "CinematicCamera (ACineCameraActor / UCineCameraComponent / CameraRig)",
        "modules": ["CinematicCamera"],
        "cpp_patterns": [r'\bACineCameraActor\b', r'\bUCineCameraComponent\b', r'\bACameraRig_Crane\b', r'\bACameraRig_Rail\b'],
        "asset_classes": ["/Script/CinematicCamera", "/Script/CinematicCamera.CineCameraActor", "/Script/CinematicCamera.CineCameraComponent"],
        "asset_pairs": [("/Script/CinematicCamera", "CineCameraComponent"), ("/Script/CinematicCamera", "CineCameraActor")],
    },
    # --- Opt-In Desktop Renderer Subsystems (Cross-Platform Tier 2 Dead-Stripping; never escalate Tier 1) ---
    "NANITE": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileNanite (UE_COMPILE_NANITE=0 dead-strips Nanite renderer passes & TessellationTable.bin)",
        "desc": "Nanite virtualized micropolygon geometry",
        "cpp_patterns": [r'\bFNaniteResources\b', r'\bSetAllowNanite\s*\(\s*true\s*\)', r'\bNaniteSettings\.bEnabled\s*=\s*true\b'],
    },
    "VIRTUAL_SHADOW_MAPS": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileVirtualShadowMaps (UE_COMPILE_VIRTUAL_SHADOW_MAPS=0 dead-strips VSM passes)",
        "desc": "Virtual Shadow Maps (VSM; requires Nanite)",
        "cpp_patterns": [r'\bFVirtualShadowMapArray\b', r'\bFVirtualShadowMapClipmap\b'],
    },
    "VIRTUAL_TEXTURING": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileVirtualTexturing (UE_COMPILE_VIRTUAL_TEXTURING=0 dead-strips VT page table/feedback passes)",
        "desc": "Streaming & Runtime Virtual Texturing (SVT / RVT / VirtualTextureCollection)",
        "cpp_patterns": [
            r'\bURuntimeVirtualTexture\b', r'\bURuntimeVirtualTextureComponent\b',
            r'\bARuntimeVirtualTextureVolume\b', r'\bUVirtualTexture2D\b',
            r'\bUVirtualTextureCollection\b', r'\bUMaterialCacheVirtualTexture\b',
            r'\bVirtualTextureStreaming\s*=\s*true\b', r'\bSetVirtualTextureStreaming\s*\(\s*true\s*\)',
        ],
        "asset_classes": [
            "/Script/Engine.RuntimeVirtualTexture", "/Script/Engine.RuntimeVirtualTextureComponent",
            "/Script/Engine.RuntimeVirtualTextureVolume", "/Script/Engine.VirtualTexture2D",
            "/Script/Engine.VirtualTextureBuilder", "/Script/Engine.VirtualTextureCollection",
            "/Script/Engine.MaterialCacheVirtualTexture",
        ],
        "asset_pairs": [
            ("/Script/Engine", "RuntimeVirtualTexture"),
            ("/Script/Engine", "RuntimeVirtualTextureComponent"),
            ("/Script/Engine", "VirtualTexture2D"),
            ("/Script/Engine", "VirtualTextureCollection"),
            ("/Script/Engine", "MaterialCacheVirtualTexture"),
        ],
    },
    "HAIR_STRANDS": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileHairStrands (UE_COMPILE_HAIR_STRANDS=0 dead-strips Groom/HairStrands passes)",
        "desc": "Groom / HairStrands simulation & rasterization",
        "modules": ["HairStrandsCore"],
        "plugins": ["HairStrands", "HairModelingToolset", "HairCardGenerator"],
        "cpp_patterns": [r'\bUGroomComponent\b', r'\bUGroomAsset\b', r'\bUGroomBindingAsset\b'],
        "asset_classes": ["/Script/HairStrandsCore", "/Script/HairStrandsCore.GroomAsset", "/Script/HairStrandsCore.GroomComponent"],
        "asset_pairs": [("/Script/HairStrandsCore", "GroomComponent"), ("/Script/HairStrandsCore", "GroomAsset")],
    },
    "MEGALIGHTS": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileMegaLights (UE_COMPILE_MEGALIGHTS=0 dead-strips MegaLights stochastic lighting passes)",
        "desc": "MegaLights stochastic direct lighting",
        "cpp_patterns": [r'\bMegaLights\b'],
    },
    "SUBSTRATE": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileSubstrate (UE_COMPILE_SUBSTRATE=0 dead-strips Substrate multi-slab GBuffer passes)",
        "desc": "Substrate material shading framework",
        "cpp_patterns": [r'\bFSubstrateMaterial\b', r'\bSubstrate::'],
    },
    "HETEROGENEOUS_VOLUMES": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileHeterogeneousVolumes (UE_COMPILE_HETEROGENEOUS_VOLUMES=0 dead-strips volumetric/SVT passes)",
        "desc": "Heterogeneous Volumes & Sparse Volume Textures (SVT)",
        "cpp_patterns": [
            r'\bUHeterogeneousVolumeComponent\b', r'\bAHeterogeneousVolume\b',
            r'\bUSparseVolumeTexture\b', r'\bUAnimatedSparseVolumeTexture\b',
        ],
        "asset_classes": [
            "/Script/Engine.HeterogeneousVolume", "/Script/Engine.HeterogeneousVolumeComponent",
            "/Script/Engine.SparseVolumeTexture", "/Script/Engine.AnimatedSparseVolumeTexture",
        ],
        "asset_pairs": [("/Script/Engine", "HeterogeneousVolumeComponent"), ("/Script/Engine", "SparseVolumeTexture")],
    },
    # --- Modular Engine & PostProcess/Atmosphere Renderer Subsystems (Cross-Platform Opt-In Pruning) ---
    "ANIM_GRAPH_RUNTIME": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileAnimGraphRuntime (also kept ON whenever SEQUENCER or AnimBlueprints are present)",
        "desc": "AnimGraphRuntime AnimBlueprint nodes (IK, BlendSpaces, AimOffset, CopyPose, etc.)",
        "modules": ["AnimGraphRuntime"],
        "plugins": ["RigVM", "ControlRig"],
        "cpp_patterns": [r'\bUAnimBlueprint\b', r'\bUAnimBlueprintGeneratedClass\b', r'\bFAnimNode_\w+\b', r'\bUKismetAnimationLibrary\b'],
        "asset_classes": ["/Script/AnimGraphRuntime", "/Script/Engine.AnimBlueprint", "/Script/Engine.AnimBlueprintGeneratedClass"],
        "asset_pairs": [("/Script/AnimGraphRuntime", "AnimNode_"), ("/Script/Engine", "AnimBlueprintGeneratedClass")],
    },
    "PNG_CODEC": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompilePNG (WITH_UNREALPNG & UElibPNG in ImageWrapper)",
        "desc": "Runtime PNG decode/encode (libPNG via ImageWrapper)",
        "cpp_patterns": [r'\bEImageFormat::PNG\b', r'\bFPngImageWrapper\b', r'\bFImageUtils::ImportFileAsTexture2D\b', r'\bFImageUtils::PNGCompressImageArray\b'],
    },
    "TYPED_ELEMENTS": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileTypedElements (UE_COMPILE_TYPED_ELEMENTS=0 skips RegisterEngineElements)",
        "desc": "TypedElementFramework runtime registry & engine element registration",
        "modules": ["TypedElementFramework", "TypedElementRuntime"],
        "cpp_patterns": [r'\bUTypedElementRegistry\b', r'\bFTypedElementHandle\b', r'\bUEngineElementsLibrary\b'],
        "asset_classes": ["/Script/TypedElementFramework", "/Script/TypedElementRuntime"],
    },
    "PHYSICS_SIMULATION": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect (use CHAOS_PHYSICS for Tier 1 nano_physics)",
        "tier2_effect": "Opt-in ForceStrip ONLY: toggles bCompilePhysicsSimulation (UE_COMPILE_PHYSICS_SIMULATION=0 omits FPhysScene creation & collision queries for showcase-only apps)",
        "desc": "Chaos physics scene simulation & world collision queries (kept ON by default; opt-in ForceStrip for showcase/camera-only apps)",
    },
    "LENS_FLARE": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileLensFlare (UE_COMPILE_LENS_FLARE=0 dead-strips LensFlare shaders & passes)",
        "desc": "Post-process Lens Flares",
        "cpp_patterns": [r'\bLensFlareIntensity\b', r'\bLensFlareBokehSize\b'],
        "asset_pairs": [("/Script/Engine", "bOverride_LensFlareIntensity")],
    },
    "MOTION_BLUR": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileMotionBlur (UE_COMPILE_MOTION_BLUR=0 dead-strips MotionBlur while keeping TSR velocity)",
        "desc": "Post-process Motion Blur",
        "cpp_patterns": [r'\bMotionBlurAmount\b', r'\bMotionBlurMax\b'],
        "asset_pairs": [("/Script/Engine", "bOverride_MotionBlurAmount")],
    },
    "DEPTH_OF_FIELD": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileDepthOfField (UE_COMPILE_DEPTH_OF_FIELD=0 dead-strips Diaphragm & Mobile DOF)",
        "desc": "Post-process Depth of Field (Diaphragm + Mobile DOF)",
        "cpp_patterns": [r'\bDepthOfFieldFstop\b', r'\bDepthOfFieldFocalDistance\b', r'\bDiaphragmDOF\b'],
        "asset_pairs": [("/Script/Engine", "bOverride_DepthOfFieldFocalDistance"), ("/Script/Engine", "bOverride_DepthOfFieldFstop")],
    },
    "VOLUMETRIC_CLOUDS": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileVolumetricClouds (UE_COMPILE_VOLUMETRIC_CLOUDS=0 dead-strips VolumetricCloud passes)",
        "desc": "Volumetric Cloud ray-marching & shadows",
        "cpp_patterns": [r'\bAVolumetricCloud\b', r'\bUVolumetricCloudComponent\b'],
        "asset_classes": ["/Script/Engine.VolumetricCloud", "/Script/Engine.VolumetricCloudComponent"],
        "asset_pairs": [("/Script/Engine", "VolumetricCloudComponent")],
    },
    "VOLUMETRIC_FOG": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileVolumetricFog (UE_COMPILE_VOLUMETRIC_FOG=0 dead-strips VolumetricFog froxel passes)",
        "desc": "Volumetric Fog froxel scattering & voxelization",
        "cpp_patterns": [r'\bbEnableVolumetricFog\b', r'\bSetVolumetricFog\s*\(\s*true\s*\)'],
        "asset_pairs": [("/Script/Engine", "bEnableVolumetricFog")],
    },
    "SKY_ATMOSPHERE": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileSkyAtmosphere (UE_COMPILE_SKY_ATMOSPHERE=0 dead-strips SkyAtmosphere LUTs & raymarch)",
        "desc": "Physical SkyAtmosphere scattering",
        "cpp_patterns": [r'\bASkyAtmosphere\b', r'\bUSkyAtmosphereComponent\b'],
        "asset_classes": ["/Script/Engine.SkyAtmosphere", "/Script/Engine.SkyAtmosphereComponent"],
        "asset_pairs": [("/Script/Engine", "SkyAtmosphereComponent")],
    },
    "SSR": {
        "kind": "ubt_only",
        "escalates_tier2": False,
        "tier1_effect": "No Tier 1 effect",
        "tier2_effect": "Toggles bCompileSSR (UE_COMPILE_SSR=0 dead-strips SSR while preserving shared SSGI)",
        "desc": "Screen Space Reflections (Desktop, Water & Mobile SSR)",
        "cpp_patterns": [
            r'\bScreenSpaceReflectionIntensity\s*=\s*(?!0+(?:\.0*)?[fFdD]?\b)[0-9.]',
            r'\bEReflectionMethod::ScreenSpace\b',
        ],
    },
}

# Capabilities whose ForceInclude actually changes Tier 2 UBT output (used for honest verifier recommendations!)
TIER2_EFFECTIVE_CAPABILITIES = {
    "SKINNING", "PLANAR_REFL", "EMBED_BRIDGE", "CHAOS_PHYSICS", "NIAGARA_VFX", "NETWORKING", "AUDIO",
    "SECONDARY_MOTION", "UI_UMG", "SEQUENCER", "CINEMATIC_CAMERA", "NAVMESH", "LANDSCAPE", "MEDIA", "VR_XR", "I18N_ICU",
    "NANITE", "VIRTUAL_SHADOW_MAPS", "VIRTUAL_TEXTURING", "HAIR_STRANDS",
    "MEGALIGHTS", "SUBSTRATE", "HETEROGENEOUS_VOLUMES",
    "ANIM_GRAPH_RUNTIME", "PNG_CODEC", "TYPED_ELEMENTS", "PHYSICS_SIMULATION",
    "LENS_FLARE", "MOTION_BLUR", "DEPTH_OF_FIELD",
    "VOLUMETRIC_CLOUDS", "VOLUMETRIC_FOG", "SKY_ATMOSPHERE", "SSR",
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
        "WebBackend": "auto",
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
    if not isinstance(cfg["WebBackend"], str) or cfg["WebBackend"].strip().lower() not in VALID_WEB_BACKENDS:
        fail_config(f"Invalid 'WebBackend': {cfg['WebBackend']!r}. Valid backends: {', '.join(VALID_WEB_BACKENDS)}")
    cfg["WebBackend"] = cfg["WebBackend"].strip().lower()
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

    env_mode = ((os.environ.get("UE_AUTO_TRIM_MODE") or "").strip() or (os.environ.get("UE_WEB_TREE_SHAKE_MODE") or "").strip()).lower()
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
        pseen_lower: Set[str] = set()
        for item in cfg[pfield]:
            nm = item.strip()
            if not nm:
                continue
            if not re.fullmatch(r'[A-Za-z0-9_.-]+', nm):
                fail_config(f"Invalid plugin name '{item}' in {pfield}")
            if nm.lower() not in pseen_lower:
                pseen_lower.add(nm.lower())
                pnorm.append(nm)
        cfg[pfield] = pnorm

    conflict = set(cfg["ForceInclude"]) & set(cfg["ForceStrip"])
    if conflict:
        fail_config(f"Capability listed in both ForceInclude and ForceStrip: {', '.join(sorted(conflict))}")

    inc_lower = {p.lower(): p for p in cfg["ForceIncludePlugins"]}
    strip_lower = {p.lower(): p for p in cfg["ForceStripPlugins"]}
    pconflict_keys = set(inc_lower.keys()) & set(strip_lower.keys())
    if pconflict_keys:
        pconflict = sorted(inc_lower[k] for k in pconflict_keys)
        fail_config(f"Plugin listed in both ForceIncludePlugins and ForceStripPlugins: {', '.join(pconflict)}")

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
    cli_build_as_library: bool = False,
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
    mandatory_evidence_caps: Set[str] = set()
    optional_evidence_caps: Set[str] = set()
    scoped_mandatory_caps: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    scoped_optional_caps: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    dynamic_load_warnings: List[dict] = []
    tier1_blockers: List[str] = []
    discovered_script_modules: Set[str] = set()
    discovered_build_modules: Set[str] = set()
    discovered_optional_modules: Set[str] = set()
    discovered_scoped_mandatory_modules: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    discovered_scoped_optional_modules: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    uses_umg_widgets = False

    def add_ev(
        feat: str,
        source: str,
        detail: str,
        *,
        optional_only: bool = False,
        provenance: Optional[str] = None,
        configs: Optional[List[str]] = None,
    ):
        prov = provenance if provenance is not None else ("optional" if optional_only else "mandatory")
        if prov == "mandatory":
            mandatory_evidence_caps.add(feat)
        elif prov == "optional":
            optional_evidence_caps.add(feat)
        elif prov == "scoped":
            for _c in (configs or ()):
                scoped_mandatory_caps[_c].add(feat)
        elif prov == "scoped_optional":
            for _c in (configs or ()):
                scoped_optional_caps[_c].add(feat)
        if len(evidence[feat]) < 8:
            evidence[feat].append({"source": source, "detail": detail})

    def add_ev_cfgs(
        feat: str,
        source: str,
        detail: str,
        mand_cfgs: Set[str],
        opt_cfgs: Set[str],
    ):
        eff_opt = opt_cfgs - mand_cfgs
        if not mand_cfgs and not eff_opt:
            return
        if len(mand_cfgs) == len(_ALL_UBT_CONFIGS):
            mandatory_evidence_caps.add(feat)
        else:
            for _c in mand_cfgs:
                scoped_mandatory_caps[_c].add(feat)
        if len(eff_opt) == len(_ALL_UBT_CONFIGS):
            optional_evidence_caps.add(feat)
        else:
            for _c in eff_opt:
                scoped_optional_caps[_c].add(feat)
        if len(evidence[feat]) < 8:
            evidence[feat].append({"source": source, "detail": detail})

    def add_blocker(reason: str):
        if reason not in tier1_blockers and len(tier1_blockers) < 16:
            tier1_blockers.append(reason)

    # Discover project Game target names recursively matching Rules.PopulateRecursively() (Rules.cs:319-428)
    # and RulesCompiler.cs:360-388 (including Intermediate/Source!) for GameTargetAllowList/GameTargetDenyList!
    # Platform & UnrealPlatformGroup memberships match UEBuild*.cs RegisterPlatformWithGroup() verbatim.
    _PLATFORM_RULE_GROUPS: Dict[str, Tuple[str, ...]] = {
        "Wasm": (),
        "Android": ("Android", "ThirtyHz"),
        "IOS": ("Apple", "IOS"),
        "Mac": ("Apple", "Desktop", "PosixOS"),
        "Win64": ("Windows", "Microsoft", "Desktop"),
        "Linux": ("Linux", "Unix", "Desktop", "PosixOS"),
    }
    plat_ext_names = list(dict.fromkeys([platform] + list(_PLATFORM_RULE_GROUPS.get(platform, ()))))
    plat_ext_names_lower = {p.lower() for p in plat_ext_names}
    game_target_names: Set[str] = set()
    game_target_extra_modules_lower: Set[str] = set()
    game_target_extra_modules_canon: Dict[str, str] = {}
    all_discovered_target_files: List[Path] = []
    for _tdir in [proj_dir / "Source", proj_dir / "Intermediate" / "Source"] + [proj_dir / "Platforms" / pn / "Source" for pn in plat_ext_names]:
        all_discovered_target_files.extend(_discover_rules_files_recursively(_tdir, ".target.cs"))
    _extra_mod_re = re.compile(r'ExtraModuleNames\s*(?:\.Add(?:Range)?\s*\(([^;]+)\)|\+=\s*([^;]+))', re.DOTALL)
    _cs_str_re = re.compile(r'@"(?:""|[^"])*"|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])\'')
    for _tf in all_discovered_target_files:
        _tname = _tf.name[:-len(".target.cs")]
        _ttxt = strip_comments(read_text_safe(_tf))
        _ttxt_no_str = _cs_str_re.sub('""', _ttxt)
        # Match actual TargetType assignments (e.g. Type = TargetType.Editor), never comparisons (Type != TargetType.Editor) or string literals!
        _assigns_game = bool(re.search(r'(?<![!=<>])\bType\s*=\s*TargetType\.Game\b', _ttxt_no_str))
        _assigns_non_game = bool(re.search(r'(?<![!=<>])\bType\s*=\s*TargetType\.(?:Editor|Server|Client|Program)\b', _ttxt_no_str))
        _is_game_target = _assigns_game or (
            not _assigns_non_game
            and not (_tname.lower().endswith("editor") or _tname.lower().endswith("server") or _tname.lower().endswith("client"))
        )
        if _is_game_target:
            game_target_names.add(_tname)
            for _em in _extra_mod_re.finditer(_ttxt):
                _egrp = _em.group(1) or _em.group(2) or ""
                for _mn in re.findall(r'"([A-Za-z0-9_]+)"', _egrp):
                    game_target_extra_modules_lower.add(_mn.lower())
                    game_target_extra_modules_canon.setdefault(_mn.lower(), _mn)
    if not game_target_names:
        game_target_names.add(proj_name)

    # Parse .uproject Modules with full UBT ModuleDescriptor eligibility (handles DeveloperTool, EditorAndProgram, platform/target/config lists!)
    _NON_RUNTIME_MOD_TYPES = _ALWAYS_NON_GAME_MOD_TYPES
    uproj_parsed_modules: Dict[str, dict] = {}
    editor_only_modules: Set[str] = set()
    runtime_proj_modules: List[str] = []
    for mod in uproj.get("Modules", []) or []:
        if not (isinstance(mod, dict) and isinstance(mod.get("Name"), str)):
            continue
        pm = _parse_single_module_desc(mod)
        uproj_parsed_modules[pm["Name"].lower()] = pm
        _mcfgs = module_allowed_configs(pm, platform, target_type="Game", target_names=game_target_names)
        if _mcfgs or pm["Name"].lower() in game_target_extra_modules_lower:
            runtime_proj_modules.append(pm["Name"])
        else:
            editor_only_modules.add(pm["Name"])
    # Union explicit Game Target.cs ExtraModuleNames (UEBuildTarget.cs:5585) into runtime project modules
    # even when absent from .uproject Modules or restricted by a ModuleDescriptor allow/deny list!
    _rt_proj_lower = {m.lower() for m in runtime_proj_modules}
    for _eml, _em_canon in sorted(game_target_extra_modules_canon.items()):
        if _eml not in _rt_proj_lower:
            runtime_proj_modules.append(_em_canon)
            _rt_proj_lower.add(_eml)
    if runtime_proj_modules:
        add_blocker(f"Runtime C++ project module(s): {', '.join(runtime_proj_modules)}")

    # Layer 1: Resolve base TrimProfile policy, explicit ForceIncludePlugins / ForceStripPlugins pins,
    # and .uproject Plugins BEFORE source/content root construction so pins & disabled-dependency policy apply uniformly!
    canon_plugin_map = {k.lower(): k for k in pindex["plugins"]}
    def _canon_plugin(name: str) -> str:
        return canon_plugin_map.get(name.lower(), name)

    base_prof = cfg.get("TrackABaseProfile") or DEFAULT_BASE_PROFILES.get(platform, "WebLowSpecAndroid")
    _bp_path_early = resolve_base_profile_path(proj_dir, base_prof)
    _bp_data_early = parse_jsonc(read_text_safe(_bp_path_early), str(_bp_path_early))

    force_include_plugins_canon: Set[str] = {_canon_plugin(p) for p in cfg.get("ForceIncludePlugins", [])}
    force_stripped_plugins: Set[str] = {_canon_plugin(p) for p in cfg.get("ForceStripPlugins", [])}
    for cap in cfg.get("ForceStrip", []):
        force_stripped_plugins |= {_canon_plugin(p) for p in FEATURE_RULES[cap].get("plugins", [])}
    force_stripped_plugins -= force_include_plugins_canon

    # Resolve raw per-config bDisabledPluginsOverrideDependencies, base DisablePlugins, and base Enable/OptionalPlugins
    # matching TargetRules.Trim.cs:353-361, 435-452 and UEBuildTarget.cs:6188-6275!
    override_deps_by_cfg: Dict[str, bool] = {}
    base_disable_raw_by_cfg: Dict[str, Set[str]] = {}
    base_enable_raw_by_cfg: Dict[str, Set[str]] = {}
    base_optional_raw_by_cfg: Dict[str, Set[str]] = {}
    _bp_plat_early = _bp_data_early.get("Platforms", {}).get(platform) if isinstance(_bp_data_early.get("Platforms"), dict) else None
    for _c in _ALL_UBT_CONFIGS:
        _ov = False
        _dis_bp: Set[str] = set()
        _en_bp: Set[str] = set()
        _opt_bp: Set[str] = set()
        for _sec in (
            _bp_data_early,
            _bp_plat_early if isinstance(_bp_plat_early, dict) else None,
            _bp_data_early.get(_c) if isinstance(_bp_data_early.get(_c), dict) else None,
            _bp_plat_early.get(_c) if isinstance(_bp_plat_early, dict) and isinstance(_bp_plat_early.get(_c), dict) else None,
        ):
            if not isinstance(_sec, dict):
                continue
            if isinstance(_sec.get("bDisabledPluginsOverrideDependencies"), bool):
                _ov = _sec["bDisabledPluginsOverrideDependencies"]
            if isinstance(_sec.get("DisablePlugins"), list):
                for _dp in _sec["DisablePlugins"]:
                    if isinstance(_dp, str):
                        _dis_bp.add(_canon_plugin(_dp))
            if isinstance(_sec.get("EnablePlugins"), list):
                for _ep in _sec["EnablePlugins"]:
                    if isinstance(_ep, str):
                        _en_bp.add(_canon_plugin(_ep))
            if isinstance(_sec.get("OptionalPlugins"), list):
                for _op in _sec["OptionalPlugins"]:
                    if isinstance(_op, str):
                        _opt_bp.add(_canon_plugin(_op))
        override_deps_by_cfg[_c] = _ov
        base_disable_raw_by_cfg[_c] = _dis_bp
        base_enable_raw_by_cfg[_c] = _en_bp
        base_optional_raw_by_cfg[_c] = _opt_bp

    uproject_listed_plugins: Set[str] = set()
    explicit_enabled_plugins: Set[str] = set()
    explicit_optional_plugins: Set[str] = set()
    explicit_disabled_plugins: Set[str] = set()
    # Config-scoped plugin references (e.g. TargetConfigurationDenyList: ["Shipping"]) never become unconditional root EnablePlugins!
    config_scoped_mandatory: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    config_scoped_optional: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    for pl in uproj.get("Plugins", []):
        if not (isinstance(pl, dict) and isinstance(pl.get("Name"), str)):
            continue
        cp = _canon_plugin(pl["Name"])
        uproject_listed_plugins.add(cp)
        if not pl.get("Enabled", False):
            # PluginReferenceDescriptor.cs:325: Enabled=false disables unconditionally (platform/target fields ignored)
            explicit_disabled_plugins.add(cp)
            continue
        if not _plugin_ref_allows_platform(pl, platform):
            continue
        allowed_cfgs = _plugin_ref_allowed_configs(pl)
        if not allowed_cfgs:
            continue
        is_opt = bool(pl.get("Optional", False))
        if len(allowed_cfgs) == len(_ALL_UBT_CONFIGS):
            if is_opt:
                explicit_optional_plugins.add(cp)
            else:
                explicit_enabled_plugins.add(cp)
        else:
            for c in allowed_cfgs:
                if is_opt:
                    config_scoped_optional[c].add(cp)
                else:
                    config_scoped_mandatory[c].add(cp)

    # Apply explicit ForceIncludePlugins pin precedence BEFORE exclusion tracking, dependency expansion, and source/content scanning!
    explicit_disabled_plugins -= force_include_plugins_canon
    explicit_enabled_plugins |= (force_include_plugins_canon - force_stripped_plugins)

    # Preserve explicit .uproject exclusions even when platform/target/config intersection yields ZERO allowed configs!
    uproject_excluded_plugins: Set[str] = set(explicit_disabled_plugins)
    for _up_pl in uproject_listed_plugins:
        if (
            _up_pl not in explicit_enabled_plugins
            and _up_pl not in explicit_optional_plugins
            and _up_pl not in force_include_plugins_canon
            and not any(_up_pl in config_scoped_mandatory[c] or _up_pl in config_scoped_optional[c] for c in _ALL_UBT_CONFIGS)
        ):
            uproject_excluded_plugins.add(_up_pl)

    # Compute effective base DisablePlugins AFTER .uproject optionality conversion & config pruning!
    # An inherited root EnablePlugins entry that .uproject converts to OptionalPlugins (or excludes / scopes out of _c)
    # no longer occupies mandatory EnablePlugins in _c, so DisablePlugins in _c takes exact UBT precedence (UEBuildTarget.cs:6188-6216)!
    _base_removable_cap_plugins = {
        "ACLPlugin", "Niagara", "ChaosCloth", "OnlineSubsystem", "OnlineSubsystemUtils",
        "AndroidMedia", "AndroidMoviePlayer", "AvfMedia", "AppleMoviePlayer", "WmfMedia", "GameplayStateTree",
    }
    _uproj_scoped_any: Set[str] = set()
    _uproj_opt_all_orig: Set[str] = set(explicit_optional_plugins)
    for _c in _ALL_UBT_CONFIGS:
        _uproj_scoped_any |= config_scoped_mandatory[_c] | config_scoped_optional[_c]
        _uproj_opt_all_orig |= config_scoped_optional[_c]
    plugins_map = pindex["plugins"]
    effective_seed_disabled: Set[str] = (explicit_disabled_plugins | force_stripped_plugins) - force_include_plugins_canon

    # Auto-include project plugins under <Project>/Plugins ONLY when not explicitly listed in .uproject
    # AND IsEnabledByDefault() is true (matching Plugins.cs:116-133) AND not disabled by explicit/base DisablePlugins (UEBuildTarget.cs:6198,6258)!
    default_enabled_project_plugins: Set[str] = set()
    all_config_scoped_seeds: Set[str] = set()
    for _c in _ALL_UBT_CONFIGS:
        all_config_scoped_seeds |= config_scoped_mandatory[_c] | config_scoped_optional[_c]
    for pname, info in plugins_map.items():
        if (
            info["isProject"]
            and info.get("enabledByDefault") is not False
            and pname not in uproject_listed_plugins
            and pname not in effective_seed_disabled
        ):
            default_enabled_project_plugins.add(pname)
            for m in info["modules"]:
                if not module_allowed_configs(m, platform, target_type="Game", target_names=game_target_names):
                    editor_only_modules.add(m["Name"])
        elif info["isProject"] and (pname in explicit_enabled_plugins or pname in explicit_optional_plugins or pname in all_config_scoped_seeds):
            for m in info["modules"]:
                if not module_allowed_configs(m, platform, target_type="Game", target_names=game_target_names):
                    editor_only_modules.add(m["Name"])

    # Compute exact per-config base DisablePlugins + project/uproject/pinned plugin expansion with 2-pass monotonic fixed-point
    # so even transitive optional dependencies that demote a base EnablePlugins entry into OptionalPlugins converge identically to UBT!
    _demoted_opt_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    base_disable_plugins_by_cfg: Dict[str, Set[str]] = {}
    seed_disabled_by_cfg: Dict[str, Set[str]] = {}
    dep_blocked_by_cfg: Dict[str, Set[str]] = {}
    _proj_mand_by_cfg: Dict[str, Set[str]] = {}
    _proj_opt_by_cfg: Dict[str, Set[str]] = {}
    _missing_scoped_mand_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    _missing_scoped_opt_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    for _fp_iter in range(2):
        for _c in _ALL_UBT_CONFIGS:
            _eff_base_mand_c = {
                _ep for _ep in base_enable_raw_by_cfg[_c]
                if _ep not in force_stripped_plugins
                and _ep not in _base_removable_cap_plugins
                and _ep not in uproject_excluded_plugins
                and _ep not in explicit_optional_plugins
                and _ep not in config_scoped_optional[_c]
                and _ep not in _demoted_opt_by_cfg[_c]
                and not (
                    _ep in _uproj_scoped_any
                    and _ep not in explicit_enabled_plugins
                    and _ep not in config_scoped_mandatory[_c]
                )
            }
            base_disable_plugins_by_cfg[_c] = base_disable_raw_by_cfg[_c] - force_include_plugins_canon - _eff_base_mand_c
            seed_disabled_by_cfg[_c] = (explicit_disabled_plugins | force_stripped_plugins | base_disable_plugins_by_cfg[_c]) - force_include_plugins_canon
            if override_deps_by_cfg[_c]:
                dep_blocked_by_cfg[_c] = (explicit_disabled_plugins | force_stripped_plugins | base_disable_plugins_by_cfg[_c]) - force_include_plugins_canon
            else:
                dep_blocked_by_cfg[_c] = set()
        for _c in _ALL_UBT_CONFIGS:
            _sd_c = seed_disabled_by_cfg[_c]
            _db_c = dep_blocked_by_cfg[_c]
            _m_seeds_c = (
                (explicit_enabled_plugins | config_scoped_mandatory[_c] | default_enabled_project_plugins)
                - _sd_c
            ) | (force_include_plugins_canon - force_stripped_plugins)
            _o_seeds_c = {
                p for p in (explicit_optional_plugins | config_scoped_optional[_c])
                if p in plugins_map and p not in _sd_c
            }
            _m_exp_c = expand_transitive_plugins(
                _m_seeds_c, _sd_c, pindex, platform=platform,
                include_optional=False, target_config=_c, descriptor_only_eligibility=True,
                blocked_dep_plugins=_db_c, pinned_plugins=force_include_plugins_canon,
            )
            _all_exp_c = expand_transitive_plugins(
                _m_seeds_c | _o_seeds_c, _sd_c, pindex, platform=platform,
                include_optional=True, target_config=_c, descriptor_only_eligibility=True,
                blocked_dep_plugins=_db_c, pinned_plugins=force_include_plugins_canon,
            )
            _proj_mand_by_cfg[_c] = _m_exp_c
            _proj_opt_by_cfg[_c] = _all_exp_c - _m_exp_c
            _missing_scoped_mand_by_cfg[_c] = (config_scoped_mandatory[_c] - set(plugins_map.keys())) - _sd_c
            _missing_scoped_opt_by_cfg[_c] = (config_scoped_optional[_c] - set(plugins_map.keys())) - _sd_c
        _any_new_demote = False
        for _c in _ALL_UBT_CONFIGS:
            _new_dem_c = (_proj_opt_by_cfg[_c] - _proj_mand_by_cfg[_c]) & base_enable_raw_by_cfg[_c]
            if not _new_dem_c.issubset(_demoted_opt_by_cfg[_c]):
                _demoted_opt_by_cfg[_c] |= _new_dem_c
                _any_new_demote = True
        if not _any_new_demote:
            break
    any_cfg_dep_blocked: Set[str] = set().union(*dep_blocked_by_cfg.values()) if dep_blocked_by_cfg else set()
    any_cfg_seed_disabled: Set[str] = set().union(*seed_disabled_by_cfg.values()) if seed_disabled_by_cfg else set()

    mandatory_enabled_plugins: Set[str] = set.intersection(*(_proj_mand_by_cfg[_c] for _c in _ALL_UBT_CONFIGS))
    optional_enabled_plugins: Set[str] = set.intersection(*((_proj_mand_by_cfg[_c] | _proj_opt_by_cfg[_c]) for _c in _ALL_UBT_CONFIGS)) - mandatory_enabled_plugins
    installed_optional_seeds: Set[str] = {
        p for p in explicit_optional_plugins
        if p in plugins_map and p not in any_cfg_seed_disabled
    }
    config_scoped_enabled_any: Set[str] = set()
    for _c in _ALL_UBT_CONFIGS:
        config_scoped_mandatory[_c] = (_proj_mand_by_cfg[_c] - mandatory_enabled_plugins) | _missing_scoped_mand_by_cfg[_c]
        config_scoped_optional[_c] = (
            (_proj_opt_by_cfg[_c] - mandatory_enabled_plugins - optional_enabled_plugins - config_scoped_mandatory[_c])
            | _missing_scoped_opt_by_cfg[_c]
            | {
                p for p in (explicit_optional_plugins - set(plugins_map.keys()))
                if p not in seed_disabled_by_cfg[_c] and p in any_cfg_seed_disabled
            }
        )
        config_scoped_enabled_any |= {p for p in (_proj_mand_by_cfg[_c] | _proj_opt_by_cfg[_c]) if p in plugins_map} - mandatory_enabled_plugins - optional_enabled_plugins

    # Also resolve surviving non-capability base-profile plugin seeds & their eligible dependencies BEFORE source/content root registration!
    # Preserves mandatory, optional, and per-config provenance — including original .uproject config-scoped plugins even when
    # their last eligible configuration was disabled (never leaking inactive scoped plugins into excluded configurations)!
    _uproj_scoped_only_all = (
        (
            {p for _c in _ALL_UBT_CONFIGS for p in (config_scoped_mandatory[_c] | config_scoped_optional[_c])}
            | _uproj_scoped_any
        )
        - mandatory_enabled_plugins
        - optional_enabled_plugins
        - force_include_plugins_canon
    )
    _base_mand_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    _base_opt_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    if cfg["Mode"] != "off":
        for _c in _ALL_UBT_CONFIGS:
            _sd_c = seed_disabled_by_cfg[_c]
            _db_c = dep_blocked_by_cfg[_c]
            _bm_seeds_c: Set[str] = set()
            _bo_seeds_c: Set[str] = set()
            for _cp in base_enable_raw_by_cfg[_c]:
                if _cp in _base_removable_cap_plugins or _cp in force_stripped_plugins:
                    continue
                if _cp in uproject_excluded_plugins and _cp not in force_include_plugins_canon:
                    continue
                if _cp in _uproj_scoped_only_all and _cp not in _proj_mand_by_cfg[_c] and _cp not in _proj_opt_by_cfg[_c]:
                    continue
                # Preserve .uproject optionality (e.g. EnhancedInput or ZBridge listed Optional=true in .uproject):
                # once converted to optional, base DisablePlugins in _c takes precedence over OptionalPlugins (UEBuildTarget.cs:6198-6216)!
                if _cp in _uproj_opt_all_orig or _cp in optional_enabled_plugins or (_cp in _proj_opt_by_cfg[_c] and _cp not in _proj_mand_by_cfg[_c]):
                    if _cp not in _sd_c and _cp in plugins_map:
                        _bo_seeds_c.add(_cp)
                elif _cp not in _sd_c:
                    _bm_seeds_c.add(_cp)
            for _cp in base_optional_raw_by_cfg[_c]:
                if _cp in _base_removable_cap_plugins or _cp in force_stripped_plugins or _cp in _sd_c:
                    continue
                if _cp in uproject_excluded_plugins and _cp not in force_include_plugins_canon:
                    continue
                if _cp in _uproj_scoped_only_all and _cp not in _proj_mand_by_cfg[_c] and _cp not in _proj_opt_by_cfg[_c]:
                    continue
                if _cp in plugins_map and plugin_descriptor_supports_platform(plugins_map.get(_cp), platform):
                    _bo_seeds_c.add(_cp)
            if _bm_seeds_c or _bo_seeds_c:
                _bm_exp = expand_transitive_plugins(
                    _bm_seeds_c, force_stripped_plugins, pindex, platform=platform,
                    include_optional=False, target_config=_c, descriptor_only_eligibility=True,
                    blocked_dep_plugins=_db_c, pinned_plugins=force_include_plugins_canon,
                )
                _ba_exp = expand_transitive_plugins(
                    _bm_seeds_c | _bo_seeds_c, force_stripped_plugins, pindex, platform=platform,
                    include_optional=True, target_config=_c, descriptor_only_eligibility=True,
                    blocked_dep_plugins=_db_c, pinned_plugins=force_include_plugins_canon,
                )
                _base_mand_by_cfg[_c] = _bm_exp
                _base_opt_by_cfg[_c] = _ba_exp - _bm_exp

    active_mand_by_cfg: Dict[str, Set[str]] = {
        _c: _proj_mand_by_cfg[_c] | _base_mand_by_cfg[_c] for _c in _ALL_UBT_CONFIGS
    }
    active_opt_by_cfg: Dict[str, Set[str]] = {
        _c: (_proj_opt_by_cfg[_c] | _base_opt_by_cfg[_c]) - active_mand_by_cfg[_c] for _c in _ALL_UBT_CONFIGS
    }
    enabled_plugins: Set[str] = set()
    for _c in _ALL_UBT_CONFIGS:
        enabled_plugins |= active_mand_by_cfg[_c] | active_opt_by_cfg[_c]
    for pname in enabled_plugins:
        info = plugins_map.get(pname)
        if info and info["isProject"]:
            for m in info["modules"]:
                if not module_allowed_configs(m, platform, target_type="Game", target_names=game_target_names):
                    editor_only_modules.add(m["Name"])

    # Honor per-module eligibility on .uproject AdditionalDependencies for ROOT seeding, AND retain ALL
    # .uproject AdditionalDependencies for hard-dependency traversal (UEBuildTarget.cs:7533: any module UBT
    # constructs receives its .uproject AdditionalDependencies even if its descriptor has a deny list)!
    uproj_deps_all: Set[str] = set()
    uproj_additional_deps_by_mod_lower: Dict[str, Tuple[Set[str], Set[str]]] = {}
    uproj_all_additional_deps_by_mod_lower: Dict[str, Set[str]] = {}
    for mod in uproj.get("Modules", []) or []:
        if not (isinstance(mod, dict) and isinstance(mod.get("Name"), str)):
            continue
        _mod_l = mod["Name"].lower()
        _mdeps = set(mod.get("AdditionalDependencies", []) or [])
        if not _mdeps:
            continue
        uproj_all_additional_deps_by_mod_lower.setdefault(_mod_l, set()).update(_mdeps)
        _pm = uproj_parsed_modules.get(_mod_l)
        _mcfgs = set(module_allowed_configs(_pm, platform, target_type="Game", target_names=game_target_names)) if _pm else set()
        if _mod_l in game_target_extra_modules_lower:
            _mcfgs |= set(_ALL_UBT_CONFIGS)
        if not _mcfgs:
            continue
        uproj_deps_all |= _mdeps
        uproj_additional_deps_by_mod_lower[_mod_l] = (_mcfgs, _mdeps)
        if len(_mcfgs) == len(_ALL_UBT_CONFIGS):
            discovered_build_modules |= _mdeps
        else:
            for _mc in _mcfgs:
                discovered_scoped_mandatory_modules[_mc] |= _mdeps
        for feat, rule in FEATURE_RULES.items():
            for dep in rule.get("modules", []):
                if dep in _mdeps:
                    add_ev_cfgs(feat, uproject_path.name, f"AdditionalDependency: {dep}", _mcfgs, set())
    if "CommonUI" in enabled_plugins or "CommonUI" in uproj_deps_all or "UMG" in uproj_deps_all:
        uses_umg_widgets = True
    for feat, rule in FEATURE_RULES.items():
        for pl in rule.get("plugins", []):
            _pl_mcfgs = {c for c in _ALL_UBT_CONFIGS if pl in active_mand_by_cfg[c]}
            _pl_ocfgs = {c for c in _ALL_UBT_CONFIGS if pl in active_opt_by_cfg[c]} - _pl_mcfgs
            if _pl_mcfgs or _pl_ocfgs:
                _lbl = (
                    f"Plugin enabled (direct/transitive): {pl}" if len(_pl_mcfgs) == len(_ALL_UBT_CONFIGS)
                    else f"Optional plugin enabled: {pl}" if (not _pl_mcfgs and len(_pl_ocfgs) == len(_ALL_UBT_CONFIGS))
                    else f"Config-scoped plugin enabled (mand={','.join(sorted(_pl_mcfgs)) or '-'}, opt={','.join(sorted(_pl_ocfgs)) or '-'}): {pl}"
                )
                add_ev_cfgs(feat, uproject_path.name, _lbl, _pl_mcfgs, _pl_ocfgs)

    # Collect runtime Source & Content roots with FULL dual provenance (mand_cfgs, opt_cfgs) + module descriptor maps!
    # Deduplicating by path merges provenance sets instead of discarding optional configs when mandatory configs also exist.
    _src_root_entries: Dict[Path, Dict[str, Any]] = {}
    _cnt_root_entries: Dict[Path, Dict[str, Any]] = {}
    def _register_src_root(root_path: Path, mand_cfgs: Set[str], opt_cfgs: Set[str], mods_map: Dict[str, dict], is_plugin_root: bool):
        entry = _src_root_entries.get(root_path)
        if entry is None:
            _src_root_entries[root_path] = {
                "mand": set(mand_cfgs),
                "opt": set(opt_cfgs),
                "mods": dict(mods_map),
                "is_plugin": is_plugin_root,
            }
        else:
            entry["mand"] |= mand_cfgs
            entry["opt"] |= opt_cfgs
            entry["mods"].update(mods_map)
            entry["is_plugin"] = entry["is_plugin"] and is_plugin_root

    def _register_cnt_root(root_path: Path, mand_cfgs: Set[str], opt_cfgs: Set[str]):
        entry = _cnt_root_entries.get(root_path)
        if entry is None:
            _cnt_root_entries[root_path] = {"mand": set(mand_cfgs), "opt": set(opt_cfgs)}
        else:
            entry["mand"] |= mand_cfgs
            entry["opt"] |= opt_cfgs

    _all_cfgs_set = set(_ALL_UBT_CONFIGS)
    _register_src_root(proj_dir / "Source", _all_cfgs_set, set(), uproj_parsed_modules, False)
    if (proj_dir / "Intermediate" / "Source").is_dir():
        _register_src_root(proj_dir / "Intermediate" / "Source", _all_cfgs_set, set(), uproj_parsed_modules, False)
    _register_cnt_root(proj_dir / "Content", _all_cfgs_set, set())
    for pn in plat_ext_names:
        _register_src_root(proj_dir / "Platforms" / pn / "Source", _all_cfgs_set, set(), uproj_parsed_modules, False)
        _register_cnt_root(proj_dir / "Platforms" / pn / "Content", _all_cfgs_set, set())

    _scanned_proj_plugin_cfgs: Dict[str, Tuple[Set[str], Set[str]]] = {}
    for pname in sorted(enabled_plugins):
        info = plugins_map.get(pname)
        if not info or not info["isProject"]:
            continue
        p_mand_cfgs = {c for c in _ALL_UBT_CONFIGS if pname in active_mand_by_cfg[c]}
        p_opt_cfgs = {c for c in _ALL_UBT_CONFIGS if pname in active_opt_by_cfg[c]} - p_mand_cfgs
        if not p_mand_cfgs and not p_opt_cfgs:
            continue
        _scanned_proj_plugin_cfgs[pname] = (set(p_mand_cfgs), set(p_opt_cfgs))
        p_mods_map = {m["Name"].lower(): m for m in info.get("modules", []) if isinstance(m.get("Name"), str)}
        pdirs_for_scan = [Path(info["dir"])]
        for ed_entry in info.get("extraDirs", []):
            ed_path, ed_plat = ed_entry if isinstance(ed_entry, tuple) else (ed_entry, None)
            if ed_plat is None or ed_plat.lower() in plat_ext_names_lower:
                pdirs_for_scan.append(Path(ed_path))
        for pdir in pdirs_for_scan:
            if (pdir / "Source").exists():
                _register_src_root(pdir / "Source", p_mand_cfgs, p_opt_cfgs, p_mods_map, True)
            if (pdir / "Content").exists():
                _register_cnt_root(pdir / "Content", p_mand_cfgs, p_opt_cfgs)

    source_roots: List[Tuple[Path, Set[str], Set[str], Dict[str, dict], bool]] = [
        (rp, ent["mand"], ent["opt"] - ent["mand"], ent["mods"], ent["is_plugin"])
        for rp, ent in _src_root_entries.items()
    ]
    content_roots: List[Tuple[Path, Set[str], Set[str]]] = [
        (rp, ent["mand"], ent["opt"] - ent["mand"])
        for rp, ent in _cnt_root_entries.items()
    ]

    runtime_mod_names_lower = {m.lower() for m in runtime_proj_modules} | set(game_target_extra_modules_lower)
    for pname in enabled_plugins:
        info = pindex["plugins"].get(pname)
        if info and info["isProject"]:
            for m in info["modules"]:
                if module_allowed_configs(m, platform, target_type="Game", target_names=game_target_names):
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

    # Layer 2: Discover ALL *.Build.cs module rules matching Rules.PopulateRecursively() (Rules.cs:319-428),
    # associate platform/platform-group ModuleRules subclasses matching RulesAssembly.cs:514-605,
    # seed eligible descriptor modules, and recursively propagate provenance to referenced helper modules
    # (including AdditionalDependencies, AddEngineThirdPartyPrivate{Static,Dynamic}Dependencies, and
    # hard module references traversing disabled project plugins without activating them)
    # while keeping genuinely unreferenced helpers and foreign-platform subclasses excluded!
    dep_block_re = re.compile(
        r'(?:(?:Public|Private)(?:Dependency|IncludePath)ModuleNames'
        r'|DynamicallyLoadedModuleNames|CircularlyReferencedDependentModules)'
        r'\s*(?:\.Add(?:Range)?\s*\(([^;]+)\)|\+=\s*([^;]+))'
        r'|AddEngineThirdPartyPrivate(?:Static|Dynamic)Dependencies\s*\(([^;]+)\)',
        re.DOTALL,
    )
    _cs_type_decl_re = re.compile(
        r'\b(?:class|struct)\s+([A-Za-z_][A-Za-z0-9_]*)'
    )
    _cs_using_static_re = re.compile(
        r'\busing\s+static\s+((?:global\s*::\s*)?(?:[A-Za-z_][A-Za-z0-9_]*\s*\.\s*)*[A-Za-z_][A-Za-z0-9_]*)\s*;'
    )
    _cs_using_alias_re = re.compile(
        r'\busing\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*'
        r'((?:global\s*::\s*)?(?:[A-Za-z_][A-Za-z0-9_]*\s*\.\s*)*[A-Za-z_][A-Za-z0-9_]*)\s*;'
    )
    _cs_ext_method_re = re.compile(
        r'\b([A-Za-z_][A-Za-z0-9_]*)\s*(?:<[^>{};]+>)?\s*\(\s*this\s+'
    )
    # True C# reserved keywords only (NEVER contextual keywords like add/init/get/set/remove/value/var/async/partial/where/record/dynamic/nameof,
    # which are 100% legal C# method/field identifiers!)
    _CS_NON_MEMBER_KEYWORDS: Set[str] = {
        "public", "private", "protected", "internal", "static", "readonly", "const", "volatile",
        "virtual", "override", "abstract", "sealed", "extern", "unsafe", "new",
        "class", "struct", "interface", "enum", "delegate", "event", "operator", "implicit",
        "explicit", "void", "bool", "byte", "sbyte", "short", "ushort", "int", "uint", "long", "ulong",
        "float", "double", "decimal", "char", "string", "object", "ref", "out", "in",
        "params", "this", "base", "return", "if", "else", "for", "foreach", "while", "do", "switch",
        "case", "default", "break", "continue", "goto", "try", "catch", "finally", "throw", "using",
        "lock", "fixed", "checked", "unchecked", "typeof", "sizeof", "stackalloc", "is", "as",
        "true", "false", "null", "namespace",
    }
    _ALL_KNOWN_PLAT_SUFFIXES_LOWER: Set[str] = {
        "wasm", "android", "thirtyhz", "ios", "tvos", "visionos", "apple", "mac",
        "win64", "windows", "microsoft", "desktop", "linux", "linuxarm64", "unix", "posixos",
        "ps4", "ps5", "xboxone", "xsx", "switch", "gdk", "hololens", "stadia", "lumin", "sony", "nintendo",
    }

    def _skip_cs_literal(txt: str, i: int, n: int) -> int:
        if txt[i] == "@" and i + 1 < n and txt[i + 1] == '"':
            i += 2
            while i < n:
                if txt[i] == '"':
                    if i + 1 < n and txt[i + 1] == '"':
                        i += 2
                    else:
                        return i + 1
                else:
                    i += 1
            return n
        if txt[i] == '"':
            i += 1
            while i < n:
                if txt[i] == "\\" and i + 1 < n:
                    i += 2
                elif txt[i] == '"':
                    return i + 1
                else:
                    i += 1
            return n
        if txt[i] == "'":
            i += 1
            while i < n:
                if txt[i] == "\\" and i + 1 < n:
                    i += 2
                elif txt[i] == "'":
                    return i + 1
                else:
                    i += 1
            return n
        return i

    def _extract_cs_declared_members(body: str, cls_name_exact: str) -> Tuple[Set[str], Set[str]]:
        """
        Extracts exact-case declared member identifiers (methods vs properties/fields) at top-level depth 0
        of a C# class/struct body, skipping nested `{ ... }` bodies, `=> ...;` expression bodies, `= ...;`
        initializers, `[...]` attributes, and string/char literals. Preserves C# case sensitivity so valid
        PascalCase method names like `Add` and `Init` are never discarded by lowercase contextual keywords.
        """
        top_chars: List[str] = []
        n = len(body)
        i = 0
        bdepth = 0
        adepth = 0
        while i < n:
            ch = body[i]
            if (ch == "@" and i + 1 < n and body[i + 1] == '"') or ch == '"' or ch == "'":
                i = _skip_cs_literal(body, i, n)
                if bdepth == 0 and adepth == 0:
                    top_chars.append(" ")
                continue
            if bdepth == 0 and adepth == 0 and ch == "=" and i + 1 < n and body[i + 1] == ">":
                # Expression-bodied member: keep `=>` marker, then skip the entire expression up to top-level `;`
                top_chars.append(" => ; ")
                i += 2
                edep_p = 0
                edep_b = 0
                while i < n:
                    ec = body[i]
                    if (ec == "@" and i + 1 < n and body[i + 1] == '"') or ec == '"' or ec == "'":
                        i = _skip_cs_literal(body, i, n)
                        continue
                    if ec == "(":
                        edep_p += 1
                    elif ec == ")" and edep_p > 0:
                        edep_p -= 1
                    elif ec == "{":
                        edep_b += 1
                    elif ec == "}" and edep_b > 0:
                        edep_b -= 1
                    elif ec == ";" and edep_p == 0 and edep_b == 0:
                        i += 1
                        break
                    i += 1
                continue
            if bdepth == 0 and adepth == 0 and ch == "=" and (i == 0 or body[i - 1] not in ("=", "!", "<", ">")) and (i + 1 >= n or body[i + 1] != "="):
                # Field/property initializer: keep `=` marker, then skip initializer expression up to top-level `;`
                top_chars.append(" = ; ")
                i += 1
                edep_p = 0
                edep_b = 0
                while i < n:
                    ec = body[i]
                    if (ec == "@" and i + 1 < n and body[i + 1] == '"') or ec == '"' or ec == "'":
                        i = _skip_cs_literal(body, i, n)
                        continue
                    if ec == "(":
                        edep_p += 1
                    elif ec == ")" and edep_p > 0:
                        edep_p -= 1
                    elif ec == "{":
                        edep_b += 1
                    elif ec == "}" and edep_b > 0:
                        edep_b -= 1
                    elif ec == ";" and edep_p == 0 and edep_b == 0:
                        i += 1
                        break
                    i += 1
                continue
            if ch == "{":
                if bdepth == 0 and adepth == 0:
                    top_chars.append(" { ")
                bdepth += 1
                i += 1
            elif ch == "}":
                bdepth = max(0, bdepth - 1)
                if bdepth == 0 and adepth == 0:
                    top_chars.append(" ; ")
                i += 1
            elif bdepth == 0 and ch == "[":
                adepth += 1
                i += 1
            elif bdepth == 0 and ch == "]" and adepth > 0:
                adepth -= 1
                i += 1
            else:
                if bdepth == 0 and adepth == 0:
                    top_chars.append(ch)
                i += 1
        top_txt = "".join(top_chars)
        methods: Set[str] = set()
        fields: Set[str] = set()
        for mm in re.finditer(r'\b([A-Za-z_][A-Za-z0-9_]*)\s*(?:<[^>{};]+>)?\s*\(', top_txt):
            nm = mm.group(1)
            if nm != cls_name_exact and nm not in _CS_NON_MEMBER_KEYWORDS:
                methods.add(nm)
        for pm in re.finditer(r'\b([A-Za-z_][A-Za-z0-9_]*)\s*(?:=>|\{|=|;)', top_txt):
            nm = pm.group(1)
            if nm != cls_name_exact and nm not in _CS_NON_MEMBER_KEYWORDS and nm not in methods:
                fields.add(nm)
        return methods, fields

    _CS_TOK_RE = re.compile(
        r'=>|->|::|\?\.|\?\?|==|!=|<=|>=|&&|\|\||\+=|-=|\*=|/=|%=|&=|\|=|\^=|<<|>>|\+\+|--'
        r'|[A-Za-z_][A-Za-z0-9_]*'
        r'|\d+(?:\.\d+)?'
        r'|[^\s]'
    )
    _CS_DECL_MODIFIERS: Set[str] = {
        "public", "private", "protected", "internal", "static", "readonly", "const", "volatile",
        "virtual", "override", "abstract", "sealed", "extern", "unsafe", "async", "partial",
        "new", "ref", "scoped", "required", "file", "event", "delegate", "implicit", "explicit",
    }
    _CS_PRIMITIVE_TYPES: Set[str] = {
        "void", "bool", "byte", "sbyte", "short", "ushort", "int", "uint", "long", "ulong",
        "float", "double", "decimal", "char", "string", "object", "dynamic", "var", "nint", "nuint",
    }
    _CS_EXPR_PREFIX_KEYWORDS: Set[str] = {
        "return", "throw", "yield", "await", "case", "else", "do", "goto", "new", "ref", "out", "in",
        "is", "as", "and", "or", "not", "where", "select", "from", "let", "by", "on", "equals",
        "into", "join", "orderby", "group", "when", "typeof", "sizeof", "default", "checked",
        "unchecked", "stackalloc", "params", "this", "base",
    }
    _CS_ACCESSOR_KEYWORDS: Set[str] = {"get", "set", "init", "add", "remove"}
    _CS_ACCESSOR_MODIFIERS: Set[str] = {"public", "private", "protected", "internal", "readonly"}
    _CS_INFIX_ID_KEYWORDS: Set[str] = {
        "is", "as", "in", "switch", "where", "select", "orderby", "group", "into", "join",
        "let", "by", "on", "equals", "and", "or", "when",
    }

    def _extract_cs_unqualified_usage(body_no_str: str) -> Tuple[Set[str], Set[str]]:
        """
        Extracts exact-case unqualified method invocations (`Ident(...)`) and unqualified value/method-group
        references from a C# class body using lexical brace/parameter/lambda scoping:
        - Strictly excludes member accesses (`.Ident`, `::Ident`, `->Ident`, `?.Ident`), `new Ident(...)`,
          named-argument labels, and contextual syntax positions (`{ get; set; }`, `var x = 1;`, `where T :`).
        - Resolves local-function, local-variable, parameter, loop-header, lambda-parameter, and accessor
          `value` shadowing strictly within each declaration's enclosing lexical scope (never leaking across
          sibling methods or out of completed inner `{ ... }` blocks).
        - Retains valid lowercase contextual method/ref usages (`add(this)`, `init(this)`, `get(this)`,
          `var(this)`, `Action<ModuleRules> f = get;`) as well as expression-bodied constructors and lambdas.
        """
        unqual_calls: Set[str] = set()
        unqual_refs: Set[str] = set()

        tokens: List[Tuple[str, str]] = []
        for tm in _CS_TOK_RE.finditer(body_no_str):
            t = tm.group(0)
            c0 = t[0]
            if c0.isalpha() or c0 == "_":
                tokens.append(("ID", t))
            elif c0.isdigit():
                tokens.append(("NUM", t))
            elif len(t) > 1:
                tokens.append(("OP", t))
            else:
                tokens.append(("PUNCT", t))
        nt = len(tokens)
        if nt == 0:
            return unqual_calls, unqual_refs

        match_paren: Dict[int, int] = {}
        match_paren_rev: Dict[int, int] = {}
        match_brace: Dict[int, int] = {}
        match_bracket: Dict[int, int] = {}
        match_bracket_rev: Dict[int, int] = {}
        st_p: List[int] = []
        st_b: List[int] = []
        st_k: List[int] = []
        for idx, (kind, txt) in enumerate(tokens):
            if kind == "PUNCT":
                if txt == "(":
                    st_p.append(idx)
                elif txt == ")" and st_p:
                    op_i = st_p.pop()
                    match_paren[op_i] = idx
                    match_paren_rev[idx] = op_i
                elif txt == "{":
                    st_b.append(idx)
                elif txt == "}" and st_b:
                    match_brace[st_b.pop()] = idx
                elif txt == "[":
                    st_k.append(idx)
                elif txt == "]" and st_k:
                    ok_i = st_k.pop()
                    match_bracket[ok_i] = idx
                    match_bracket_rev[idx] = ok_i

        def _skip_generic_angle(pos: int, limit: int) -> Optional[int]:
            """If tokens[pos] is '<' starting a valid type-argument list, returns index after matching '>'."""
            if pos >= limit or tokens[pos] != ("PUNCT", "<"):
                return None
            q = pos + 1
            adep = 1
            while q < limit and adep > 0:
                tk, tv = tokens[q]
                if tk == "PUNCT":
                    if tv == "<":
                        adep += 1
                    elif tv == ">":
                        adep -= 1
                    elif tv not in (".", ",", "?", "[", "]", "(", ")"):
                        return None
                elif tk == "OP":
                    if tv == ">>" and adep >= 2:
                        adep -= 2
                    elif tv != "::":
                        return None
                elif tk != "ID":
                    return None
                q += 1
            return q if adep == 0 else None

        def _try_parse_type_end(pos: int, limit: int, allow_trailing_nullable: bool = True) -> Optional[int]:
            """If a C# type starts at `pos`, returns the token index right after the type, else None."""
            if pos >= limit:
                return None
            tk, tv = tokens[pos]
            if tk == "PUNCT" and tv == "(":
                p_end = match_paren.get(pos)
                if p_end is None or p_end >= limit or p_end == pos + 1:
                    return None
                # Ensure tuple type contains only type-like / identifier / comma tokens
                has_comma = False
                for ti in range(pos + 1, p_end):
                    ttk, ttv = tokens[ti]
                    if ttk == "PUNCT" and ttv == ",":
                        has_comma = True
                    elif ttk == "PUNCT" and ttv in (".", "<", ">", "?", "[", "]", "(", ")"):
                        continue
                    elif ttk == "OP" and ttv in ("::", ">>"):
                        continue
                    elif ttk != "ID":
                        return None
                if not has_comma:
                    return None
                q = p_end + 1
            elif tk == "ID":
                if tv != "global" and tv not in _CS_PRIMITIVE_TYPES and (
                    tv in _CS_NON_MEMBER_KEYWORDS or tv in _CS_EXPR_PREFIX_KEYWORDS or tv in _CS_DECL_MODIFIERS
                ):
                    return None
                q = pos + 1
                while q < limit:
                    if tokens[q] in (("PUNCT", "."), ("OP", "::")) and q + 1 < limit and tokens[q + 1][0] == "ID":
                        q += 2
                        continue
                    if tokens[q] == ("PUNCT", "<"):
                        gq = _skip_generic_angle(q, limit)
                        if gq is None:
                            break
                        q = gq
                        continue
                    break
            else:
                return None
            while q < limit:
                if tokens[q] == ("PUNCT", "?"):
                    if not allow_trailing_nullable:
                        break
                    q += 1
                elif tokens[q] == ("PUNCT", "["):
                    ke = match_bracket.get(q)
                    if ke is not None and ke < limit and all(tokens[ri] == ("PUNCT", ",") for ri in range(q + 1, ke)):
                        q = ke + 1
                    else:
                        break
                else:
                    break
            return q

        def _extract_param_names(p_open: int, p_close: int, allow_untyped: bool = False) -> Set[str]:
            """Extracts parameter names from a C# parameter list `( ... )`."""
            names: Set[str] = set()
            if p_close <= p_open + 1:
                return names
            seg_start = p_open + 1
            pdep = 0
            adep = 0
            kdep = 0
            segs: List[Tuple[int, int]] = []
            for idx in range(p_open + 1, p_close):
                tk, tv = tokens[idx]
                if tk == "PUNCT":
                    if tv == "(":
                        pdep += 1
                    elif tv == ")":
                        pdep = max(0, pdep - 1)
                    elif tv == "[":
                        kdep += 1
                    elif tv == "]":
                        kdep = max(0, kdep - 1)
                    elif tv == "<":
                        adep += 1
                    elif tv == ">":
                        adep = max(0, adep - 1)
                    elif tv == "," and pdep == 0 and adep == 0 and kdep == 0:
                        segs.append((seg_start, idx))
                        seg_start = idx + 1
                elif tk == "OP" and tv == ">>" and adep >= 2:
                    adep -= 2
            segs.append((seg_start, p_close))
            for s, e in segs:
                while s < e and tokens[s] == ("PUNCT", "["):
                    ke = match_bracket.get(s)
                    if ke is not None and ke < e:
                        s = ke + 1
                    else:
                        break
                # Trim default value `= expr`
                eff_e = e
                dp = 0
                for idx in range(s, e):
                    if tokens[idx] in (("PUNCT", "("), ("PUNCT", "["), ("PUNCT", "{")):
                        dp += 1
                    elif tokens[idx] in (("PUNCT", ")"), ("PUNCT", "]"), ("PUNCT", "}")):
                        dp = max(0, dp - 1)
                    elif dp == 0 and tokens[idx] == ("PUNCT", "="):
                        eff_e = idx
                        break
                while s < eff_e and tokens[s][0] == "ID" and tokens[s][1] in ("this", "params", "ref", "out", "in", "scoped", "readonly"):
                    s += 1
                if eff_e <= s:
                    continue
                if eff_e - s == 1:
                    if allow_untyped and tokens[s][0] == "ID" and tokens[s][1] not in _CS_NON_MEMBER_KEYWORDS:
                        names.add(tokens[s][1])
                elif tokens[eff_e - 1][0] == "ID" and tokens[eff_e - 1][1] not in _CS_NON_MEMBER_KEYWORDS:
                    names.add(tokens[eff_e - 1][1])
            return names

        def _extract_deconstruct_names(p_open: int, p_close: int) -> Set[str]:
            """
            Recursively extracts declared variable names from a C# deconstruction `( ... )` such as
            `(a, b)`, `(int a, var b)`, `((int a, int b), int c)`, or `((int X, int Y) pair, int z)`,
            never confusing named elements of a nested tuple type `(int X, int Y) pair` with locals.
            """
            names: Set[str] = set()
            if p_close <= p_open + 1:
                return names
            segs: List[Tuple[int, int]] = []
            seg_s = p_open + 1
            pdep = 0
            adep = 0
            kdep = 0
            for idx in range(p_open + 1, p_close):
                tk, tv = tokens[idx]
                if tk == "PUNCT":
                    if tv == "(":
                        pdep += 1
                    elif tv == ")":
                        pdep = max(0, pdep - 1)
                    elif tv == "[":
                        kdep += 1
                    elif tv == "]":
                        kdep = max(0, kdep - 1)
                    elif tv == "<":
                        adep += 1
                    elif tv == ">":
                        adep = max(0, adep - 1)
                    elif tv == "," and pdep == 0 and adep == 0 and kdep == 0:
                        segs.append((seg_s, idx))
                        seg_s = idx + 1
                elif tk == "OP" and tv == ">>" and adep >= 2:
                    adep -= 2
            segs.append((seg_s, p_close))
            for s, e in segs:
                if e <= s:
                    continue
                # Nested `var (...)` deconstruction
                if s + 1 < e and tokens[s] == ("ID", "var") and tokens[s + 1] == ("PUNCT", "("):
                    inner_e = match_paren.get(s + 1)
                    if inner_e is not None and inner_e == e - 1:
                        names.update(_extract_deconstruct_names(s + 1, inner_e))
                        continue
                # Nested `(...)` deconstruction (only when closing `)` is the final token of the segment,
                # distinguishing nested deconstruction `((int a, int b), int c)` from tuple-typed var `((int X, int Y) pair, int z)`)
                if tokens[s] == ("PUNCT", "("):
                    inner_e = match_paren.get(s)
                    if inner_e is not None and inner_e == e - 1:
                        names.update(_extract_deconstruct_names(s, inner_e))
                        continue
                # Leaf declarator (`int z`, `var z`, `(int X, int Y) pair`, or `z`): declared name is the last token
                if tokens[e - 1][0] == "ID":
                    nm = tokens[e - 1][1]
                    if nm != "_" and nm not in _CS_NON_MEMBER_KEYWORDS:
                        names.add(nm)
            return names

        def _find_stmt_end(pos: int, limit: int) -> int:
            """Finds the index of the next top-level `;` (skipping balanced (), [], {})."""
            k = pos
            while k < limit:
                tk, tv = tokens[k]
                if tk == "PUNCT":
                    if tv == ";":
                        return k
                    if tv == "(":
                        k = match_paren.get(k, k) + 1
                        continue
                    if tv == "[":
                        k = match_bracket.get(k, k) + 1
                        continue
                    if tv == "{":
                        k = match_brace.get(k, k) + 1
                        continue
                k += 1
            return limit

        _CS_NOT_EXPR_START = {
            ("PUNCT", ":"), ("PUNCT", ")"), ("PUNCT", "]"), ("PUNCT", "}"), ("PUNCT", ";"), ("PUNCT", ","),
            ("PUNCT", "?"), ("PUNCT", "."), ("PUNCT", ">"), ("PUNCT", "<"), ("PUNCT", "="),
            ("PUNCT", "|"), ("PUNCT", "/"), ("PUNCT", "%"),
            ("OP", "&&"), ("OP", "||"), ("OP", "=="), ("OP", "!="), ("OP", "<="), ("OP", ">="),
            ("OP", "??"), ("OP", "=>"), ("OP", "?."), ("OP", "->"), ("OP", "::"),
            ("OP", "<<"), ("OP", ">>"), ("OP", "+="), ("OP", "-="), ("OP", "*="), ("OP", "/="),
            ("OP", "%="), ("OP", "&="), ("OP", "|="), ("OP", "^="),
        }
        _CS_TERNARY_ONLY_KEYWORDS = {
            "true", "false", "null", "new", "default", "typeof", "sizeof", "nameof",
            "await", "this", "base", "stackalloc", "checked", "unchecked", "delegate", "throw",
        }
        _CS_TERNARY_AFTER_ID_TOKENS = {
            ("PUNCT", "("), ("PUNCT", "."), ("PUNCT", "["), ("PUNCT", "+"), ("PUNCT", "-"),
            ("PUNCT", "*"), ("PUNCT", "/"), ("PUNCT", "%"), ("PUNCT", "<"), ("PUNCT", ">"),
            ("OP", "->"), ("OP", "::"), ("OP", "?."), ("OP", "=>"), ("OP", "++"), ("OP", "--"),
            ("OP", "<<"), ("OP", ">>"), ("OP", "<="), ("OP", ">="), ("OP", "??"),
        }

        def _is_bracket_ternary_candidate(q_pos: int, limit: int) -> bool:
            """
            For `?` immediately followed by `[`, returns True ONLY if the matching `]` (after any postfix `!`)
            is immediately followed by `:`. A C# 12 collection expression `[...]` has no natural type and cannot
            be followed by `==`, `.`, `&&`, etc., so `arr?[0] == 1` or `arr?[0]! == 1` is always null-conditional.
            """
            if q_pos + 1 >= limit or tokens[q_pos + 1] != ("PUNCT", "["):
                return False
            br_e = match_bracket.get(q_pos + 1)
            if br_e is None:
                return False
            after = br_e + 1
            while after < limit and tokens[after] == ("PUNCT", "!"):
                after += 1
            return after < limit and tokens[after] == ("PUNCT", ":")

        def _is_generic_closer_before(close_idx: int) -> bool:
            """Returns True iff `>` or `>>` at `close_idx` closes a valid generic type-argument list on an identifier."""
            if close_idx <= 1:
                return False
            ck, cv = tokens[close_idx]
            if ck == "PUNCT" and cv == ">":
                adep = 1
            elif ck == "OP" and cv == ">>":
                adep = 2
            else:
                return False
            j = close_idx - 1
            while j >= 0 and adep > 0:
                tk, tv = tokens[j]
                if tk == "PUNCT":
                    if tv == ">":
                        adep += 1
                    elif tv == "<":
                        adep -= 1
                    elif tv == ")":
                        op = match_paren_rev.get(j)
                        if op is None:
                            return False
                        j = op
                    elif tv not in (".", ",", "?", "[", "]"):
                        return False
                elif tk == "OP":
                    if tv == ">>":
                        adep += 2
                    elif tv != "::":
                        return False
                elif tk != "ID":
                    return False
                j -= 1
            if adep != 0:
                return False
            lt_idx = j + 1
            if lt_idx <= 0:
                return False
            pk, pv = tokens[lt_idx - 1]
            is_escaped = (lt_idx >= 2 and tokens[lt_idx - 2] == ("PUNCT", "@"))
            if pk != "ID" or (not is_escaped and pv in _CS_NON_MEMBER_KEYWORDS):
                return False
            return _skip_generic_angle(lt_idx, close_idx + 1) == close_idx + 1

        async_ctx: List[bool] = [False]
        _CS_EXPR_START_BEFORE_CONTEXTUAL = {
            ("PUNCT", ";"), ("PUNCT", "{"), ("PUNCT", "="), ("PUNCT", "("),
            ("PUNCT", ","), ("PUNCT", "["), ("PUNCT", "?"), ("PUNCT", ":"),
            ("PUNCT", "~"), ("PUNCT", "+"), ("PUNCT", "-"), ("PUNCT", "*"), ("PUNCT", "/"),
            ("PUNCT", "%"), ("PUNCT", "&"), ("PUNCT", "|"), ("PUNCT", "^"), ("PUNCT", "<"),
            ("PUNCT", ">"),
            ("OP", "=>"), ("OP", "&&"), ("OP", "||"), ("OP", "??"), ("OP", "=="), ("OP", "!="),
            ("OP", "<="), ("OP", ">="), ("OP", "<<"), ("OP", ">>"), ("OP", "+="), ("OP", "-="),
            ("OP", "*="), ("OP", "/="), ("OP", "%="), ("OP", "&="), ("OP", "|="), ("OP", "^="),
            ("ID", "return"), ("ID", "throw"), ("ID", "await"),
        }

        def _is_invocation_arg_paren(paren_idx: int, locals_set: frozenset, expr_start: int = 0) -> bool:
            """
            Returns True iff `(` at `paren_idx` starts an invocation argument list (e.g. `Pick<int, int>(Setup)`,
            `where<int, int>(Setup)`, `where(Setup)`, `@default(Setup)`, `GetPicker()(Setup)`, `GetPicker()!(Setup)`,
            `arr[0]!(Setup)`, `((Func<...>)f)(Setup)`), and False when `(` starts a parenthesized type cast such as
            `(Setup)(obj)`, `3 > (Setup)(obj)`, `3 >> (Setup)(obj)`, `(int)(Setup)(obj)`, `!(Setup)(obj)`,
            `from x in xs! where (Setup)(x) select x`, `from x in new object[] { true } where (Setup)(x)`,
            or `async` `await (Setup)(obj)`.
            """
            prev = paren_idx - 1
            while prev >= expr_start and tokens[prev] == ("PUNCT", "!"):
                prev -= 1
            if prev < expr_start:
                return False
            pk, pv = tokens[prev]
            if pk == "PUNCT" and pv == "]":
                return True
            if pk == "ID":
                if prev >= 1 and tokens[prev - 1] == ("PUNCT", "@"):
                    return True
                if pv in _CS_NON_MEMBER_KEYWORDS:
                    return False
                if pv in _CS_EXPR_PREFIX_KEYWORDS:
                    if _is_member_access(prev):
                        return True
                    if pv == "await":
                        return not async_ctx[0]
                    if prev <= expr_start:
                        return True
                    if tokens[prev - 1] == ("PUNCT", "!"):
                        # Prefix `!where(...)` starts an expression; postfix `xs! where (Setup)(x)` precedes a LINQ clause.
                        p2 = prev - 2
                        while p2 >= expr_start and tokens[p2] == ("PUNCT", "!"):
                            p2 -= 1
                        return p2 < expr_start or tokens[p2] in _CS_EXPR_START_BEFORE_CONTEXTUAL
                    return tokens[prev - 1] in _CS_EXPR_START_BEFORE_CONTEXTUAL
                return True
            if (pk == "PUNCT" and pv == ">") or (pk == "OP" and pv == ">>"):
                return _is_generic_closer_before(prev)
            if pk == "PUNCT" and pv == ")":
                op_idx = match_paren_rev.get(prev)
                if op_idx is None or op_idx < expr_start:
                    return False
                if _is_invocation_arg_paren(op_idx, locals_set, expr_start):
                    return True
                # Parenthesized local variable `(f)(Setup)` is a callable delegate invocation, not a cast.
                if prev - op_idx == 2 and tokens[op_idx + 1][0] == "ID" and tokens[op_idx + 1][1] in locals_set:
                    return True
                # A pure type inside `(Type)` such as `(int)` or `(System.Int32)` is a cast, not a callable target.
                if _try_parse_type_end(op_idx + 1, prev) == prev:
                    return False
                return True
            return False

        def _classify_is_as_qmark(kw: str, q_pos: int, limit: int) -> str:
            """Classifies `?` right after `is <Type>` or `as <Type>` as 'nullable', 'ternary', or 'ambiguous'."""
            nxt = tokens[q_pos + 1] if q_pos + 1 < limit else None
            if nxt is None or nxt in _CS_NOT_EXPR_START:
                return "nullable"
            if nxt == ("PUNCT", "["):
                return "ambiguous" if _is_bracket_ternary_candidate(q_pos, limit) else "nullable"
            if kw == "as":
                if nxt[0] == "ID" and nxt[1] in _CS_INFIX_ID_KEYWORDS:
                    return "nullable"
                return "ternary"
            # `is <Type> ? <nxt>`
            if nxt[0] == "NUM" or nxt in (("PUNCT", "("), ("PUNCT", "!"), ("PUNCT", "~"), ("PUNCT", "-"), ("PUNCT", "+"), ("OP", "++"), ("OP", "--")):
                return "ternary"
            if nxt[0] == "ID":
                if nxt[1] in _CS_TERNARY_ONLY_KEYWORDS:
                    return "ternary"
                if nxt[1] in ("is", "as", "in", "switch"):
                    return "nullable"
                nxt2 = tokens[q_pos + 2] if q_pos + 2 < limit else None
                if nxt2 in _CS_TERNARY_AFTER_ID_TOKENS:
                    return "ternary"
            return "ambiguous"

        def _count_top_level_colons_and_def_q(start: int, limit: int) -> Tuple[int, int]:
            """Counts top-level `:` and definitely-ternary `?` tokens from `start` until top-level `, ) ] } ;`."""
            colons = 0
            def_q = 0
            k = start
            while k < limit:
                tk, tv = tokens[k]
                if tk == "ID" and tv in ("is", "as"):
                    t_base = _try_parse_type_end(k + 1, limit, allow_trailing_nullable=False)
                    if t_base is not None:
                        k = t_base
                        if k < limit and tokens[k] == ("PUNCT", "?"):
                            if _classify_is_as_qmark(tv, k, limit) == "ternary":
                                def_q += 1
                            k += 1
                        continue
                if tk == "PUNCT":
                    if tv in (",", ")", "]", "}", ";"):
                        break
                    if tv == "(":
                        k = match_paren.get(k, k) + 1
                        continue
                    if tv == "[":
                        k = match_bracket.get(k, k) + 1
                        continue
                    if tv == "{":
                        k = match_brace.get(k, k) + 1
                        continue
                    if tv == "<":
                        gq = _skip_generic_angle(k, limit)
                        if gq is not None:
                            k = gq
                            continue
                    if tv == ":":
                        colons += 1
                    elif tv == "?":
                        nxt = tokens[k + 1] if k + 1 < limit else None
                        if nxt is not None and nxt not in _CS_NOT_EXPR_START and nxt != ("PUNCT", "["):
                            def_q += 1
                k += 1
            return colons, def_q

        def _find_lambda_expr_end(pos: int, limit: int, outer_colons: int = 0) -> int:
            """
            Finds end of an expression-bodied lambda (stops before top-level , ) ] } ;,
            and before an unmatched ternary `:` ONLY when inside an enclosing ternary then-branch `outer_colons > 0`).
            """
            k = pos
            qdepth = 0
            while k < limit:
                tk, tv = tokens[k]
                if outer_colons > 0 and tk == "ID" and tv in ("is", "as"):
                    t_base = _try_parse_type_end(k + 1, limit, allow_trailing_nullable=False)
                    if t_base is not None:
                        k = t_base
                        if k < limit and tokens[k] == ("PUNCT", "?"):
                            cls = _classify_is_as_qmark(tv, k, limit)
                            if cls == "nullable":
                                k += 1
                                continue
                            if cls == "ternary":
                                qdepth += 1
                                k += 1
                                continue
                            rem_colons, rem_def_q = _count_top_level_colons_and_def_q(k + 1, limit)
                            if rem_colons < qdepth + outer_colons + rem_def_q + 1:
                                k += 1
                                continue
                            qdepth += 1
                            k += 1
                            continue
                        continue
                if tk == "PUNCT":
                    if tv in (",", ")", "]", "}", ";"):
                        return k
                    if outer_colons > 0 and tv == "?":
                        nxt = tokens[k + 1] if k + 1 < limit else None
                        if nxt is not None and nxt not in _CS_NOT_EXPR_START:
                            if nxt == ("PUNCT", "["):
                                if _is_bracket_ternary_candidate(k, limit):
                                    rem_colons, rem_def_q = _count_top_level_colons_and_def_q(k + 1, limit)
                                    if rem_colons >= qdepth + outer_colons + rem_def_q + 1:
                                        qdepth += 1
                            else:
                                qdepth += 1
                        k += 1
                        continue
                    if outer_colons > 0 and tv == ":":
                        if qdepth == 0:
                            return k
                        qdepth -= 1
                        k += 1
                        continue
                    if tv == "(":
                        k = match_paren.get(k, k) + 1
                        continue
                    if tv == "[":
                        k = match_bracket.get(k, k) + 1
                        continue
                    if tv == "{":
                        k = match_brace.get(k, k) + 1
                        continue
                    if tv == "<":
                        gq = _skip_generic_angle(k, limit)
                        if gq is not None:
                            k = gq
                            continue
                k += 1
            return limit

        def _is_member_access(idx: int) -> bool:
            if idx <= 0:
                return False
            pk, pv = tokens[idx - 1]
            return (pk == "PUNCT" and pv == ".") or (pk == "OP" and pv in ("::", "->", "?."))

        def _collect_inline_expr_decls(start: int, end: int) -> Set[str]:
            """
            Collects inline `out var x`, `out Type x`, `is Type x` declarations directly scoped to [start..end),
            skipping nested `{ ... }` blocks AND nested lambdas (`(params) => ...` / `x => ...`) whose
            expression variables belong strictly to the lambda's own lexical scope.
            """
            out: Set[str] = set()
            tstack: List[int] = [0]
            k = start
            while k < end:
                tk, tv = tokens[k]
                if tk == "PUNCT" and tv == "{":
                    k = match_brace.get(k, k) + 1
                    continue
                # Skip parenthesized lambda `(params) => body`
                if tk == "PUNCT" and tv == "(":
                    p_end = match_paren.get(k)
                    if p_end is not None and p_end + 1 < end and tokens[p_end + 1] == ("OP", "=>"):
                        body_s = p_end + 2
                        if body_s < end and tokens[body_s] == ("PUNCT", "{"):
                            k = match_brace.get(body_s, body_s) + 1
                        else:
                            k = _find_lambda_expr_end(body_s, end, outer_colons=tstack[-1])
                        continue
                    tstack.append(0)
                    k += 1
                    continue
                if tk == "PUNCT" and tv == "[":
                    tstack.append(0)
                    k += 1
                    continue
                if tk == "PUNCT" and tv in (")", "]"):
                    if len(tstack) > 1:
                        tstack.pop()
                    k += 1
                    continue
                if tk == "PUNCT" and tv == "?":
                    nxt = tokens[k + 1] if k + 1 < end else None
                    if nxt is not None and nxt not in _CS_NOT_EXPR_START:
                        if nxt == ("PUNCT", "["):
                            if _is_bracket_ternary_candidate(k, end):
                                rem_colons, rem_def_q = _count_top_level_colons_and_def_q(k + 1, end)
                                if rem_colons >= tstack[-1] + rem_def_q + 1:
                                    tstack[-1] += 1
                        else:
                            rem_colons, _ = _count_top_level_colons_and_def_q(k + 1, end)
                            if rem_colons > tstack[-1]:
                                tstack[-1] += 1
                    k += 1
                    continue
                if tk == "PUNCT" and tv == ":":
                    if tstack[-1] > 0:
                        tstack[-1] -= 1
                    k += 1
                    continue
                # Skip single-parameter lambda `ident => body`
                if tk == "ID" and k + 1 < end and tokens[k + 1] == ("OP", "=>") and not _is_member_access(k):
                    body_s = k + 2
                    if body_s < end and tokens[body_s] == ("PUNCT", "{"):
                        k = match_brace.get(body_s, body_s) + 1
                    else:
                        k = _find_lambda_expr_end(body_s, end, outer_colons=tstack[-1])
                    continue
                if tk == "ID" and tv == "as":
                    t_base = _try_parse_type_end(k + 1, end, allow_trailing_nullable=False)
                    if t_base is not None:
                        if t_base < end and tokens[t_base] == ("PUNCT", "?") and _classify_is_as_qmark("as", t_base, end) == "nullable":
                            k = t_base + 1
                        else:
                            k = t_base
                        continue
                if tk == "ID" and tv in ("out", "is"):
                    t_base = _try_parse_type_end(k + 1, end, allow_trailing_nullable=False)
                    t_end = t_base
                    if t_end is not None and t_end < end and tokens[t_end] == ("PUNCT", "?"):
                        cls = _classify_is_as_qmark("is", t_end, end) if tv == "is" else "nullable"
                        if cls == "nullable":
                            t_end += 1
                        elif cls == "ambiguous":
                            rem_colons, rem_def_q = _count_top_level_colons_and_def_q(t_end + 1, end)
                            if rem_colons < tstack[-1] + rem_def_q + 1:
                                t_end += 1
                    if t_end is not None and t_end < end and tokens[t_end][0] == "ID":
                        nm = tokens[t_end][1]
                        nxt = tokens[t_end + 1] if t_end + 1 < end else None
                        if nm not in _CS_NON_MEMBER_KEYWORDS and (
                            nxt is None
                            or (
                                nxt not in (("PUNCT", "("), ("PUNCT", "."), ("PUNCT", "["), ("OP", "->"), ("OP", "::"), ("OP", "?."))
                                and (nxt[0] != "ID" or nxt[1] in _CS_INFIX_ID_KEYWORDS)
                            )
                        ):
                            out.add(nm)
                            k = t_end + 1
                            continue
                    if t_end is not None:
                        k = t_end
                        continue
                k += 1
            return out

        def _is_escaped_id(idx: int) -> bool:
            return idx > 0 and tokens[idx - 1] == ("PUNCT", "@")

        def _has_async_prefix(idx: int, start: int) -> bool:
            """
            Returns True iff a lambda/delegate starting at `idx` has an `async` modifier, including
            C# 10 explicitly-typed lambdas such as `async Task (object v) => ...`, `async ValueTask<int> (v) => ...`,
            `static async Task (v) => ...`, or `[Attr] async Task (v) => ...`.
            """
            j = idx - 1
            while j >= start:
                jk, jv = tokens[j]
                if jk == "ID" and jv == "async" and not _is_escaped_id(j):
                    return True
                if jk == "ID" and jv in ("static", "ref", "readonly"):
                    j -= 1
                    continue
                if jk == "PUNCT" and jv == "]":
                    ok = match_bracket_rev.get(j)
                    if ok is not None and ok >= start:
                        j = ok - 1
                        continue
                    return False
                if jk == "PUNCT" and jv == ")":
                    op = match_paren_rev.get(j)
                    if op is not None and op >= start:
                        j = op - 1
                        continue
                    return False
                if (jk == "PUNCT" and jv == ">") or (jk == "OP" and jv == ">>"):
                    adep = 1 if jv == ">" else 2
                    j -= 1
                    while j >= start and adep > 0:
                        tk2, tv2 = tokens[j]
                        if tk2 == "PUNCT":
                            if tv2 == ">":
                                adep += 1
                            elif tv2 == "<":
                                adep -= 1
                            elif tv2 == ")":
                                op = match_paren_rev.get(j)
                                if op is None or op < start:
                                    return False
                                j = op
                            elif tv2 not in (".", ",", "?", "[", "]"):
                                return False
                        elif tk2 == "OP":
                            if tv2 == ">>":
                                adep += 2
                            elif tv2 != "::":
                                return False
                        elif tk2 != "ID":
                            return False
                        j -= 1
                    if adep != 0:
                        return False
                    continue
                if jk == "PUNCT" and jv in (".", "?"):
                    j -= 1
                    continue
                if jk == "OP" and jv == "::":
                    j -= 1
                    continue
                if jk == "ID":
                    if jv not in _CS_PRIMITIVE_TYPES and (jv in _CS_NON_MEMBER_KEYWORDS or jv in _CS_EXPR_PREFIX_KEYWORDS):
                        return False
                    j -= 1
                    continue
                return False
            return False

        def _walk_expr(start: int, end: int, locals_set: frozenset, in_obj_init: bool = False) -> None:
            tstack: List[int] = [0]
            k = start
            while k < end:
                tk, tv = tokens[k]
                # Anonymous method `delegate [(params)] { ... }`
                if tk == "ID" and tv == "delegate" and not _is_escaped_id(k):
                    body_s = k + 1
                    dm_params: Set[str] = set()
                    if body_s < end and tokens[body_s] == ("PUNCT", "("):
                        p_end = match_paren.get(body_s)
                        if p_end is not None and p_end < end:
                            dm_params = _extract_param_names(body_s, p_end)
                            body_s = p_end + 1
                    if body_s < end and tokens[body_s] == ("PUNCT", "{"):
                        b_end = match_brace.get(body_s)
                        if b_end is not None and b_end < end:
                            prev_async = async_ctx[0]
                            async_ctx[0] = _has_async_prefix(k, start)
                            try:
                                _walk_block(body_s, b_end, locals_set | dm_params)
                            finally:
                                async_ctx[0] = prev_async
                            k = b_end + 1
                            continue
                # Walk nested object/collection initializer blocks `{ Prop = expr, ... }`
                if tk == "PUNCT" and tv == "{":
                    b_end = match_brace.get(k)
                    if b_end is not None and b_end < end:
                        _walk_expr(k + 1, b_end, locals_set, in_obj_init=True)
                        k = b_end + 1
                        continue
                # Parenthesized lambda `(params) => body`
                if tk == "PUNCT" and tv == "(":
                    p_end = match_paren.get(k)
                    if p_end is not None and p_end + 1 < end and tokens[p_end + 1] == ("OP", "=>"):
                        lam_params = _extract_param_names(k, p_end, allow_untyped=True)
                        lam_locals = locals_set | lam_params
                        body_s = p_end + 2
                        is_async_lam = _has_async_prefix(k, start)
                        if body_s < end and tokens[body_s] == ("PUNCT", "{"):
                            b_end = match_brace.get(body_s)
                            if b_end is not None and b_end < end:
                                prev_async = async_ctx[0]
                                async_ctx[0] = is_async_lam
                                try:
                                    _walk_block(body_s, b_end, lam_locals)
                                finally:
                                    async_ctx[0] = prev_async
                                k = b_end + 1
                                continue
                        lam_e = _find_lambda_expr_end(body_s, end, outer_colons=tstack[-1])
                        lam_inline = _collect_inline_expr_decls(body_s, lam_e)
                        prev_async = async_ctx[0]
                        async_ctx[0] = is_async_lam
                        try:
                            _walk_expr(body_s, lam_e, lam_locals | lam_inline)
                        finally:
                            async_ctx[0] = prev_async
                        k = lam_e
                        continue
                    tstack.append(0)
                    k += 1
                    continue
                if tk == "PUNCT" and tv == "[":
                    tstack.append(0)
                    k += 1
                    continue
                if tk == "PUNCT" and tv in (")", "]"):
                    if len(tstack) > 1:
                        tstack.pop()
                    k += 1
                    continue
                if tk == "PUNCT" and tv == "?":
                    nxt = tokens[k + 1] if k + 1 < end else None
                    if nxt is not None and nxt not in _CS_NOT_EXPR_START:
                        if nxt == ("PUNCT", "["):
                            if _is_bracket_ternary_candidate(k, end):
                                rem_colons, rem_def_q = _count_top_level_colons_and_def_q(k + 1, end)
                                if rem_colons >= tstack[-1] + rem_def_q + 1:
                                    tstack[-1] += 1
                        else:
                            rem_colons, _ = _count_top_level_colons_and_def_q(k + 1, end)
                            if rem_colons > tstack[-1]:
                                tstack[-1] += 1
                    k += 1
                    continue
                if tk == "PUNCT" and tv == ":":
                    if tstack[-1] > 0:
                        tstack[-1] -= 1
                    k += 1
                    continue
                # Single-parameter lambda `ident => body`
                if tk == "ID" and k + 1 < end and tokens[k + 1] == ("OP", "=>") and not _is_member_access(k):
                    lam_locals = locals_set | {tv}
                    body_s = k + 2
                    is_async_lam = _has_async_prefix(k, start)
                    if body_s < end and tokens[body_s] == ("PUNCT", "{"):
                        b_end = match_brace.get(body_s)
                        if b_end is not None and b_end < end:
                            prev_async = async_ctx[0]
                            async_ctx[0] = is_async_lam
                            try:
                                _walk_block(body_s, b_end, lam_locals)
                            finally:
                                async_ctx[0] = prev_async
                            k = b_end + 1
                            continue
                    lam_e = _find_lambda_expr_end(body_s, end, outer_colons=tstack[-1])
                    lam_inline = _collect_inline_expr_decls(body_s, lam_e)
                    prev_async = async_ctx[0]
                    async_ctx[0] = is_async_lam
                    try:
                        _walk_expr(body_s, lam_e, lam_locals | lam_inline)
                    finally:
                        async_ctx[0] = prev_async
                    k = lam_e
                    continue
                # `typeof(T)` / `sizeof(T)` / `default(T)` — skip type argument inside parens (unless `@`-escaped!)
                if tk == "ID" and tv in ("typeof", "sizeof", "default") and not _is_escaped_id(k) and k + 1 < end and tokens[k + 1] == ("PUNCT", "("):
                    p_end = match_paren.get(k + 1)
                    if p_end is not None and p_end < end:
                        k = p_end + 1
                        continue
                # `new <Type>(...)` — skip constructed type name, still walk `(...)` args and `{...}` init!
                if tk == "ID" and tv == "new" and not _is_escaped_id(k):
                    t_end = _try_parse_type_end(k + 1, end)
                    if t_end is not None:
                        k = t_end
                        continue
                    k += 1
                    continue
                # `as <Type>[?]` — skip target type and nullable suffix without confusing `?` with ternary
                if tk == "ID" and tv == "as" and not _is_escaped_id(k):
                    t_base = _try_parse_type_end(k + 1, end, allow_trailing_nullable=False)
                    if t_base is not None:
                        if t_base < end and tokens[t_base] == ("PUNCT", "?") and _classify_is_as_qmark("as", t_base, end) == "nullable":
                            k = t_base + 1
                        else:
                            k = t_base
                        continue
                    k += 1
                    continue
                # Inline `out var x` / `out Type x` / `is Type x` — skip type & declared variable name
                if tk == "ID" and tv in ("out", "is") and not _is_escaped_id(k):
                    t_base = _try_parse_type_end(k + 1, end, allow_trailing_nullable=False)
                    t_end = t_base
                    if t_end is not None and t_end < end and tokens[t_end] == ("PUNCT", "?"):
                        cls = _classify_is_as_qmark("is", t_end, end) if tv == "is" else "nullable"
                        if cls == "nullable":
                            t_end += 1
                        elif cls == "ambiguous":
                            rem_colons, rem_def_q = _count_top_level_colons_and_def_q(t_end + 1, end)
                            if rem_colons < tstack[-1] + rem_def_q + 1:
                                t_end += 1
                    if t_end is not None and t_end < end and tokens[t_end][0] == "ID":
                        nm = tokens[t_end][1]
                        nxt = tokens[t_end + 1] if t_end + 1 < end else None
                        if nm not in _CS_NON_MEMBER_KEYWORDS and (
                            nxt is None
                            or (
                                nxt not in (("PUNCT", "("), ("PUNCT", "."), ("PUNCT", "["), ("OP", "->"), ("OP", "::"), ("OP", "?."))
                                and (nxt[0] != "ID" or nxt[1] in _CS_INFIX_ID_KEYWORDS)
                            )
                        ):
                            k = t_end + 1
                            continue
                    if t_end is not None:
                        k = t_end
                        continue
                    k += 1
                    continue
                # Identifier usage check
                if tk == "ID":
                    if tv in _CS_NON_MEMBER_KEYWORDS or _is_member_access(k):
                        k += 1
                        continue
                    # Named argument label `argName: value`
                    if k + 1 < end and tokens[k + 1] == ("PUNCT", ":") and k > 0 and tokens[k - 1] in (("PUNCT", "("), ("PUNCT", ",")):
                        k += 1
                        continue
                    # Object initializer member target `{ Prop = expr, Prop2 = expr }`
                    if in_obj_init and k + 1 < end and tokens[k + 1] == ("PUNCT", "=") and k > 0 and tokens[k - 1] in (("PUNCT", "{"), ("PUNCT", ",")):
                        k += 1
                        continue
                    # Contextual `var (a, b) = ...` deconstruction (not a call `var(this)`)
                    if tv == "var" and k + 1 < end and tokens[k + 1] == ("PUNCT", "("):
                        p_end = match_paren.get(k + 1)
                        if p_end is not None and p_end + 1 < end and (
                            tokens[p_end + 1] == ("PUNCT", "=") or tokens[p_end + 1] == ("ID", "in")
                        ):
                            k = p_end + 1
                            continue
                    # Type/contextual-modifier immediately preceding another identifier (`var x`, `async Task`, `dynamic x`, `where T`)
                    if k + 1 < end and tokens[k + 1][0] == "ID" and tokens[k + 1][1] not in _CS_INFIX_ID_KEYWORDS:
                        k += 1
                        continue
                    # Contextual keyword `get`/`set`/`init`/`add`/`remove` only skipped in accessor syntax (handled in _walk_accessor_block)
                    if tv in locals_set:
                        k += 1
                        continue
                    q = k + 1
                    if q < end and tokens[q] == ("PUNCT", "<"):
                        gq = _skip_generic_angle(q, end)
                        if gq is not None:
                            q = gq
                    if q < end and tokens[q] == ("PUNCT", "("):
                        unqual_calls.add(tv)
                    else:
                        # Exclude cast type `(Type)expr` when identifier is sole type inside parens followed by expression
                        # (never a cast if `(` starts an invocation argument list, e.g. `Pick<int, int>(Setup)(r)` or `GetPicker()!(Setup)(r)`)
                        if k > 0 and tokens[k - 1] == ("PUNCT", "(") and q < end and tokens[q] == ("PUNCT", ")"):
                            is_call_arg = _is_invocation_arg_paren(k - 1, locals_set, start)
                            after_p = tokens[q + 1] if q + 1 < end else None
                            if not is_call_arg and after_p is not None and (
                                after_p[0] in ("ID", "NUM")
                                or after_p in (("PUNCT", "("), ("PUNCT", "!"), ("PUNCT", "~"))
                            ) and not (after_p[0] == "ID" and after_p[1] in _CS_INFIX_ID_KEYWORDS):
                                k = q + 1
                                continue
                        unqual_refs.add(tv)
                k += 1

        def _skip_embedded_stmt(pos: int, limit: int) -> int:
            """Skips one embedded statement (block `{...}` or nested control-flow or up to `;`) without leaking its inline decls."""
            if pos >= limit:
                return pos
            tk, tv = tokens[pos]
            if tk == "ID" and tv == "await" and pos + 1 < limit and tokens[pos + 1] in (("ID", "foreach"), ("ID", "using")):
                return _skip_embedded_stmt(pos + 1, limit)
            if tk == "PUNCT" and tv == "{":
                return match_brace.get(pos, pos) + 1
            if tk == "ID" and tv == "do":
                nxt = _skip_embedded_stmt(pos + 1, limit)
                if nxt < limit and tokens[nxt] == ("ID", "while") and nxt + 1 < limit and tokens[nxt + 1] == ("PUNCT", "("):
                    wp_e = match_paren.get(nxt + 1)
                    if wp_e is not None and wp_e < limit:
                        return min(_find_stmt_end(wp_e + 1, limit) + 1, limit)
                return nxt
            if tk == "ID" and tv in ("if", "while", "for", "foreach", "using", "lock", "fixed") and pos + 1 < limit and tokens[pos + 1] == ("PUNCT", "("):
                p_end = match_paren.get(pos + 1)
                if p_end is not None and p_end < limit:
                    nxt = _skip_embedded_stmt(p_end + 1, limit)
                    if tv == "if" and nxt < limit and tokens[nxt] == ("ID", "else"):
                        return _skip_embedded_stmt(nxt + 1, limit)
                    return nxt
            return min(_find_stmt_end(pos, limit) + 1, limit)

        def _scan_block_direct_decls(b_open: int, b_close: int) -> Set[str]:
            """
            Pass 1 over direct statements in `{ ... }` (never descending into nested `{ ... }` blocks,
            embedded control-flow statements, or `for`/`foreach`/`using`/`catch` headers): collects local
            function names, local variable names, `using var` declarations, deconstructions, and inline
            `out`/`is` declarations scoped directly to THIS block.
            """
            decls: Set[str] = set()
            k = b_open + 1
            while k < b_close:
                tk, tv = tokens[k]
                if tk == "PUNCT" and tv == ";":
                    k += 1
                    continue
                if tk == "PUNCT" and tv == "{":
                    k = match_brace.get(k, k) + 1
                    continue
                # Skip attributes `[Attr]` before local functions
                while k < b_close and tokens[k] == ("PUNCT", "["):
                    ke = match_bracket.get(k)
                    if ke is not None and ke < b_close:
                        k = ke + 1
                    else:
                        break
                if k >= b_close:
                    break
                tk, tv = tokens[k]
                # Control-flow headers: `if`/`switch` condition inline decls leak to enclosing block;
                # embedded bodies and `for`/`foreach`/`while`/`catch`/`lock`/`fixed`/`when` stay scoped!
                if tk == "ID" and tv in ("for", "foreach", "catch", "when", "if", "while", "switch", "lock", "fixed"):
                    if k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                        p_end = match_paren.get(k + 1)
                        if p_end is not None and p_end < b_close:
                            if tv in ("if", "switch"):
                                decls.update(_collect_inline_expr_decls(k + 2, p_end))
                            if tv in ("for", "foreach", "if", "while", "lock", "fixed"):
                                nxt = _skip_embedded_stmt(p_end + 1, b_close)
                                if tv == "if" and nxt < b_close and tokens[nxt] == ("ID", "else"):
                                    nxt = _skip_embedded_stmt(nxt + 1, b_close)
                                k = nxt
                                continue
                            k = p_end + 1
                            continue
                    k += 1
                    continue
                if tk == "ID" and tv == "case":
                    scan_c = k + 1
                    while scan_c < b_close and tokens[scan_c] != ("PUNCT", ":"):
                        if tokens[scan_c] == ("PUNCT", "("):
                            scan_c = match_paren.get(scan_c, scan_c) + 1
                            continue
                        scan_c += 1
                    decls.update(_collect_inline_expr_decls(k + 1, scan_c))
                    k = min(scan_c + 1, b_close)
                    continue
                if tk == "ID" and tv == "default" and k + 1 < b_close and tokens[k + 1] == ("PUNCT", ":"):
                    k += 2
                    continue
                if tk == "ID" and tv == "using":
                    if k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                        p_end = match_paren.get(k + 1)
                        if p_end is not None and p_end < b_close:
                            k = _skip_embedded_stmt(p_end + 1, b_close)
                            continue
                    # C# 8 `using var x = ...;` — scoped to THIS block!
                    k += 1
                    if k >= b_close:
                        break
                    tk, tv = tokens[k]
                if tk == "ID" and tv == "await" and k + 1 < b_close and tokens[k + 1] in (("ID", "foreach"), ("ID", "using")):
                    k += 1
                    continue
                if tk == "ID" and tv == "else":
                    k = _skip_embedded_stmt(k + 1, b_close)
                    continue
                if tk == "ID" and tv == "do":
                    k = _skip_embedded_stmt(k, b_close)
                    continue
                if tk == "ID" and tv in ("try", "finally"):
                    k += 1
                    continue
                # Check `var (a, b) = ...;` deconstruction
                if tk == "ID" and tv == "var" and k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                    p_end = match_paren.get(k + 1)
                    if p_end is not None and p_end + 1 < b_close and tokens[p_end + 1] == ("PUNCT", "="):
                        decls.update(_extract_deconstruct_names(k + 1, p_end))
                        stmt_e = _find_stmt_end(p_end + 2, b_close)
                        decls.update(_collect_inline_expr_decls(p_end + 2, stmt_e))
                        k = stmt_e + 1
                        continue
                # Check local function or local variable declaration: `[modifiers] <Type> <Name> ...`
                t_start = k
                while t_start < b_close and tokens[t_start][0] == "ID" and tokens[t_start][1] in _CS_DECL_MODIFIERS:
                    t_start += 1
                t_end = _try_parse_type_end(t_start, b_close)
                if t_end is not None and t_end < b_close and tokens[t_end][0] == "ID":
                    decl_name = tokens[t_end][1]
                    if decl_name not in _CS_NON_MEMBER_KEYWORDS:
                        after_n = t_end + 1
                        if after_n < b_close and tokens[after_n] == ("PUNCT", "<"):
                            gq = _skip_generic_angle(after_n, b_close)
                            if gq is not None:
                                after_n = gq
                        # Local function: `<Type> <Name>[<T>](...) [where ...] ({...} | => ...;)`
                        if after_n < b_close and tokens[after_n] == ("PUNCT", "("):
                            p_end = match_paren.get(after_n)
                            if p_end is not None and p_end < b_close:
                                body_k = p_end + 1
                                while body_k < b_close and tokens[body_k] == ("ID", "where"):
                                    body_k += 1
                                    while body_k < b_close and tokens[body_k] not in (("PUNCT", "{"), ("OP", "=>"), ("PUNCT", ";")):
                                        body_k += 1
                                if body_k < b_close and tokens[body_k] == ("PUNCT", "{"):
                                    decls.add(decl_name)
                                    k = match_brace.get(body_k, body_k) + 1
                                    continue
                                if body_k < b_close and tokens[body_k] == ("OP", "=>"):
                                    decls.add(decl_name)
                                    k = _find_stmt_end(body_k + 1, b_close) + 1
                                    continue
                        # Local variable: `<Type> <Name> (= ... | ; | , <Name2> ...)`
                        if after_n < b_close and tokens[after_n] in (("PUNCT", "="), ("PUNCT", ";"), ("PUNCT", ",")):
                            decls.add(decl_name)
                            stmt_e = _find_stmt_end(after_n, b_close)
                            # Scan for additional comma-separated declarators `, name2 [= expr]`
                            scan = after_n
                            while scan < stmt_e:
                                st_k, st_v = tokens[scan]
                                if st_k == "PUNCT":
                                    if st_v == "(":
                                        scan = match_paren.get(scan, scan) + 1
                                        continue
                                    if st_v == "[":
                                        scan = match_bracket.get(scan, scan) + 1
                                        continue
                                    if st_v == "{":
                                        scan = match_brace.get(scan, scan) + 1
                                        continue
                                    if st_v == "<":
                                        gq = _skip_generic_angle(scan, stmt_e)
                                        if gq is not None:
                                            scan = gq
                                            continue
                                    if st_v == "," and scan + 1 < stmt_e and tokens[scan + 1][0] == "ID":
                                        nm2 = tokens[scan + 1][1]
                                        if nm2 not in _CS_NON_MEMBER_KEYWORDS:
                                            decls.add(nm2)
                                scan += 1
                            decls.update(_collect_inline_expr_decls(after_n, stmt_e))
                            k = stmt_e + 1
                            continue
                # Ordinary statement — advance to `;` and collect inline `out`/`is` decls
                stmt_e = _find_stmt_end(k, b_close)
                decls.update(_collect_inline_expr_decls(k, stmt_e))
                k = stmt_e + 1
            return decls

        def _extract_header_vars(kw: str, p_open: int, p_close: int) -> Tuple[Set[str], List[Tuple[int, int]]]:
            """
            Extracts header-scoped variable names and non-decl expression ranges from
            `for (...)`, `foreach (...)`, `using (...)`, or `catch (...)`.
            """
            hvars: Set[str] = set()
            expr_ranges: List[Tuple[int, int]] = []
            if kw == "catch":
                # `catch (Exception e)` — last ID before `)` if >= 2 tokens
                if p_close - p_open >= 3 and tokens[p_close - 1][0] == "ID":
                    nm = tokens[p_close - 1][1]
                    if nm not in _CS_NON_MEMBER_KEYWORDS:
                        hvars.add(nm)
                return hvars, expr_ranges
            if kw == "foreach":
                # `foreach (var x in expr)` or `foreach (var (a, b) in expr)`
                in_idx = None
                for idx in range(p_open + 1, p_close):
                    if tokens[idx] == ("ID", "in"):
                        in_idx = idx
                        break
                if in_idx is not None:
                    if p_open + 2 < in_idx and tokens[p_open + 1] == ("ID", "var") and tokens[p_open + 2] == ("PUNCT", "("):
                        dp_e = match_paren.get(p_open + 2)
                        if dp_e is not None and dp_e == in_idx - 1:
                            hvars.update(_extract_deconstruct_names(p_open + 2, dp_e))
                    elif p_open + 1 < in_idx and tokens[p_open + 1] == ("PUNCT", "("):
                        dp_e = match_paren.get(p_open + 1)
                        if dp_e is not None and dp_e == in_idx - 1:
                            hvars.update(_extract_deconstruct_names(p_open + 1, dp_e))
                        elif in_idx - 1 > p_open and tokens[in_idx - 1][0] == "ID":
                            nm = tokens[in_idx - 1][1]
                            if nm not in _CS_NON_MEMBER_KEYWORDS:
                                hvars.add(nm)
                    elif in_idx - 1 > p_open and tokens[in_idx - 1][0] == "ID":
                        nm = tokens[in_idx - 1][1]
                        if nm not in _CS_NON_MEMBER_KEYWORDS:
                            hvars.add(nm)
                    if in_idx + 1 < p_close:
                        expr_ranges.append((in_idx + 1, p_close))
                else:
                    expr_ranges.append((p_open + 1, p_close))
                return hvars, expr_ranges
            # `for (init; cond; iter)` or `using (Type x = expr)`
            init_end = p_close
            if kw == "for":
                init_end = _find_stmt_end(p_open + 1, p_close)
                if init_end + 1 < p_close:
                    expr_ranges.append((init_end + 1, p_close))
            t_end = _try_parse_type_end(p_open + 1, init_end)
            if t_end is not None and t_end < init_end and tokens[t_end][0] == "ID":
                nm = tokens[t_end][1]
                after_n = t_end + 1
                if nm not in _CS_NON_MEMBER_KEYWORDS and (
                    after_n >= init_end or tokens[after_n] in (("PUNCT", "="), ("PUNCT", ","))
                ):
                    hvars.add(nm)
                    scan = after_n
                    while scan < init_end:
                        if tokens[scan] == ("PUNCT", "("):
                            scan = match_paren.get(scan, scan) + 1
                            continue
                        if tokens[scan] == ("PUNCT", "["):
                            scan = match_bracket.get(scan, scan) + 1
                            continue
                        if tokens[scan] == ("PUNCT", "{"):
                            scan = match_brace.get(scan, scan) + 1
                            continue
                        if tokens[scan] == ("PUNCT", "<"):
                            gq = _skip_generic_angle(scan, init_end)
                            if gq is not None:
                                scan = gq
                                continue
                        if tokens[scan] == ("PUNCT", "="):
                            e_start = scan + 1
                            e_end = e_start
                            while e_end < init_end:
                                if tokens[e_end] == ("PUNCT", "("):
                                    e_end = match_paren.get(e_end, e_end) + 1
                                    continue
                                if tokens[e_end] == ("PUNCT", "["):
                                    e_end = match_bracket.get(e_end, e_end) + 1
                                    continue
                                if tokens[e_end] == ("PUNCT", "{"):
                                    e_end = match_brace.get(e_end, e_end) + 1
                                    continue
                                if tokens[e_end] == ("PUNCT", "<"):
                                    gq = _skip_generic_angle(e_end, init_end)
                                    if gq is not None:
                                        e_end = gq
                                        continue
                                if tokens[e_end] == ("PUNCT", ","):
                                    break
                                e_end += 1
                            expr_ranges.append((e_start, e_end))
                            if e_end < init_end and tokens[e_end] == ("PUNCT", ",") and e_end + 1 < init_end and tokens[e_end + 1][0] == "ID":
                                nm2 = tokens[e_end + 1][1]
                                if nm2 not in _CS_NON_MEMBER_KEYWORDS:
                                    hvars.add(nm2)
                            scan = e_end
                        scan += 1
                    return hvars, expr_ranges
            expr_ranges.append((p_open + 1, init_end))
            return hvars, expr_ranges

        def _walk_single_stmt(pos: int, limit: int, locals_set: frozenset) -> int:
            """Walks one statement starting at `pos` (either `{ ... }`, control-flow statement, or up to `;`)."""
            if pos >= limit:
                return pos
            tk, tv = tokens[pos]
            if tk == "ID" and tv == "await" and pos + 1 < limit and tokens[pos + 1] in (("ID", "foreach"), ("ID", "using")):
                return _walk_single_stmt(pos + 1, limit, locals_set)
            if tk == "PUNCT" and tv == "{":
                b_end = match_brace.get(pos)
                if b_end is not None and b_end < limit:
                    _walk_block(pos, b_end, locals_set)
                    return b_end + 1
            if tk == "ID" and tv == "do":
                nxt = _walk_single_stmt(pos + 1, limit, locals_set)
                if nxt < limit and tokens[nxt] == ("ID", "while") and nxt + 1 < limit and tokens[nxt + 1] == ("PUNCT", "("):
                    wp_e = match_paren.get(nxt + 1)
                    if wp_e is not None and wp_e < limit:
                        _walk_expr(nxt + 2, wp_e, locals_set | _collect_inline_expr_decls(nxt + 2, wp_e))
                        return min(_find_stmt_end(wp_e + 1, limit) + 1, limit)
                return nxt
            if tk == "ID" and tv in ("if", "while", "switch", "lock", "fixed") and pos + 1 < limit and tokens[pos + 1] == ("PUNCT", "("):
                p_end = match_paren.get(pos + 1)
                if p_end is not None and p_end < limit:
                    cond_inline = _collect_inline_expr_decls(pos + 2, p_end) if tv in ("if", "while", "switch") else set()
                    cond_locals = locals_set | cond_inline
                    _walk_expr(pos + 2, p_end, cond_locals)
                    nxt = _walk_single_stmt(p_end + 1, limit, cond_locals)
                    if tv == "if" and nxt < limit and tokens[nxt] == ("ID", "else"):
                        return _walk_single_stmt(nxt + 1, limit, cond_locals)
                    return nxt
            if tk == "ID" and tv in ("for", "foreach", "using") and pos + 1 < limit and tokens[pos + 1] == ("PUNCT", "("):
                p_end = match_paren.get(pos + 1)
                if p_end is not None and p_end < limit:
                    hvars, expr_ranges = _extract_header_vars(tv, pos + 1, p_end)
                    hdr_inline: Set[str] = set()
                    for rs, re_i in expr_ranges:
                        hdr_inline.update(_collect_inline_expr_decls(rs, re_i))
                    hdr_locals = locals_set | hvars | hdr_inline
                    hdr_eval_locals = (locals_set | hdr_inline) if tv == "foreach" else hdr_locals
                    for rs, re_i in expr_ranges:
                        _walk_expr(rs, re_i, hdr_eval_locals)
                    return _walk_single_stmt(p_end + 1, limit, hdr_locals)
            stmt_e = _find_stmt_end(pos, limit)
            _walk_expr(pos, stmt_e, locals_set | _collect_inline_expr_decls(pos, stmt_e))
            return min(stmt_e + 1, limit)

        def _walk_block(b_open: int, b_close: int, inherited_locals: frozenset) -> None:
            block_decls = _scan_block_direct_decls(b_open, b_close)
            cur_locals = inherited_locals | block_decls
            k = b_open + 1
            while k < b_close:
                tk, tv = tokens[k]
                if tk == "PUNCT" and tv == ";":
                    k += 1
                    continue
                if tk == "PUNCT" and tv == "{":
                    inner_e = match_brace.get(k)
                    if inner_e is not None and inner_e < b_close:
                        _walk_block(k, inner_e, cur_locals)
                        k = inner_e + 1
                        continue
                # Skip attributes `[Attr]`
                while k < b_close and tokens[k] == ("PUNCT", "["):
                    ke = match_bracket.get(k)
                    if ke is not None and ke < b_close:
                        k = ke + 1
                    else:
                        break
                if k >= b_close:
                    break
                tk, tv = tokens[k]
                # Header-scoped control flow (`for`, `foreach`, `using (...)`, `catch (...)`)
                if tk == "ID" and tv in ("for", "foreach", "using", "catch") and k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                    p_end = match_paren.get(k + 1)
                    if p_end is not None and p_end < b_close:
                        hvars, expr_ranges = _extract_header_vars(tv, k + 1, p_end)
                        hdr_inline: Set[str] = set()
                        for rs, re_i in expr_ranges:
                            hdr_inline.update(_collect_inline_expr_decls(rs, re_i))
                        hdr_locals = cur_locals | hvars | hdr_inline
                        hdr_eval_locals = (cur_locals | hdr_inline) if tv == "foreach" else hdr_locals
                        for rs, re_i in expr_ranges:
                            _walk_expr(rs, re_i, hdr_eval_locals)
                        body_k = p_end + 1
                        # Optional `when (cond)` filter on `catch`
                        if tv == "catch" and body_k < b_close and tokens[body_k] == ("ID", "when") and body_k + 1 < b_close and tokens[body_k + 1] == ("PUNCT", "("):
                            wp_e = match_paren.get(body_k + 1)
                            if wp_e is not None and wp_e < b_close:
                                wp_inline = _collect_inline_expr_decls(body_k + 2, wp_e)
                                hdr_locals = hdr_locals | wp_inline
                                _walk_expr(body_k + 2, wp_e, hdr_locals)
                                body_k = wp_e + 1
                        k = _walk_single_stmt(body_k, b_close, hdr_locals)
                        continue
                # C# 8 `using var x = ...;`
                if tk == "ID" and tv == "using":
                    k += 1
                    if k >= b_close:
                        break
                    tk, tv = tokens[k]
                if tk == "ID" and tv in ("if", "while", "lock", "fixed") and k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                    p_end = match_paren.get(k + 1)
                    if p_end is not None and p_end < b_close:
                        cond_inline = _collect_inline_expr_decls(k + 2, p_end) if tv == "while" else set()
                        cond_locals = cur_locals | cond_inline
                        _walk_expr(k + 2, p_end, cond_locals)
                        nxt = _walk_single_stmt(p_end + 1, b_close, cond_locals)
                        if tv == "if" and nxt < b_close and tokens[nxt] == ("ID", "else"):
                            nxt = _walk_single_stmt(nxt + 1, b_close, cond_locals)
                        k = nxt
                        continue
                if tk == "ID" and tv in ("switch", "when") and k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                    p_end = match_paren.get(k + 1)
                    if p_end is not None and p_end < b_close:
                        _walk_expr(k + 2, p_end, cur_locals | _collect_inline_expr_decls(k + 2, p_end))
                        k = p_end + 1
                        continue
                if tk == "ID" and tv == "case":
                    scan_c = k + 1
                    while scan_c < b_close and tokens[scan_c] != ("PUNCT", ":"):
                        if tokens[scan_c] == ("PUNCT", "("):
                            scan_c = match_paren.get(scan_c, scan_c) + 1
                            continue
                        scan_c += 1
                    _walk_expr(k + 1, scan_c, cur_locals)
                    k = min(scan_c + 1, b_close)
                    continue
                if tk == "ID" and tv == "default" and k + 1 < b_close and tokens[k + 1] == ("PUNCT", ":"):
                    k += 2
                    continue
                if tk == "ID" and tv == "await" and k + 1 < b_close and tokens[k + 1] in (("ID", "foreach"), ("ID", "using")):
                    k += 1
                    continue
                if tk == "ID" and tv == "do":
                    k = _walk_single_stmt(k, b_close, cur_locals)
                    continue
                if tk == "ID" and tv in ("else", "try", "finally"):
                    k += 1
                    continue
                # `var (a, b) = expr;` deconstruction
                if tk == "ID" and tv == "var" and k + 1 < b_close and tokens[k + 1] == ("PUNCT", "("):
                    p_end = match_paren.get(k + 1)
                    if p_end is not None and p_end + 1 < b_close and tokens[p_end + 1] == ("PUNCT", "="):
                        stmt_e = _find_stmt_end(p_end + 2, b_close)
                        _walk_expr(p_end + 2, stmt_e, cur_locals)
                        k = stmt_e + 1
                        continue
                # Local function or local variable declaration
                t_start = k
                is_async_local = False
                while t_start < b_close and tokens[t_start][0] == "ID" and tokens[t_start][1] in _CS_DECL_MODIFIERS:
                    if tokens[t_start][1] == "async":
                        is_async_local = True
                    t_start += 1
                t_end = _try_parse_type_end(t_start, b_close)
                if t_end is not None and t_end < b_close and tokens[t_end][0] == "ID":
                    decl_name = tokens[t_end][1]
                    if decl_name not in _CS_NON_MEMBER_KEYWORDS:
                        after_n = t_end + 1
                        if after_n < b_close and tokens[after_n] == ("PUNCT", "<"):
                            gq = _skip_generic_angle(after_n, b_close)
                            if gq is not None:
                                after_n = gq
                        # Local function
                        if after_n < b_close and tokens[after_n] == ("PUNCT", "("):
                            p_end = match_paren.get(after_n)
                            if p_end is not None and p_end < b_close:
                                body_k = p_end + 1
                                while body_k < b_close and tokens[body_k] == ("ID", "where"):
                                    body_k += 1
                                    while body_k < b_close and tokens[body_k] not in (("PUNCT", "{"), ("OP", "=>"), ("PUNCT", ";")):
                                        body_k += 1
                                if body_k < b_close and tokens[body_k] == ("PUNCT", "{"):
                                    fn_params = _extract_param_names(after_n, p_end)
                                    fn_end = match_brace.get(body_k)
                                    if fn_end is not None and fn_end < b_close:
                                        prev_async = async_ctx[0]
                                        async_ctx[0] = is_async_local
                                        try:
                                            _walk_block(body_k, fn_end, cur_locals | fn_params)
                                        finally:
                                            async_ctx[0] = prev_async
                                        k = fn_end + 1
                                        continue
                                if body_k < b_close and tokens[body_k] == ("OP", "=>"):
                                    fn_params = _extract_param_names(after_n, p_end)
                                    stmt_e = _find_stmt_end(body_k + 1, b_close)
                                    prev_async = async_ctx[0]
                                    async_ctx[0] = is_async_local
                                    try:
                                        _walk_expr(body_k + 1, stmt_e, cur_locals | fn_params | _collect_inline_expr_decls(body_k + 1, stmt_e))
                                    finally:
                                        async_ctx[0] = prev_async
                                    k = stmt_e + 1
                                    continue
                        # Local variable: skip type & declared name(s), walk each `= initializer` expr!
                        if after_n < b_close and tokens[after_n] in (("PUNCT", "="), ("PUNCT", ";"), ("PUNCT", ",")):
                            stmt_e = _find_stmt_end(after_n, b_close)
                            scan = after_n
                            while scan < stmt_e:
                                if tokens[scan] == ("PUNCT", "="):
                                    init_s = scan + 1
                                    init_e = init_s
                                    while init_e < stmt_e:
                                        ik, iv = tokens[init_e]
                                        if ik == "PUNCT":
                                            if iv == "(":
                                                init_e = match_paren.get(init_e, init_e) + 1
                                                continue
                                            if iv == "[":
                                                init_e = match_bracket.get(init_e, init_e) + 1
                                                continue
                                            if iv == "{":
                                                init_e = match_brace.get(init_e, init_e) + 1
                                                continue
                                            if iv == "<":
                                                gq = _skip_generic_angle(init_e, stmt_e)
                                                if gq is not None:
                                                    init_e = gq
                                                    continue
                                            if iv == ",":
                                                break
                                        init_e += 1
                                    _walk_expr(init_s, init_e, cur_locals)
                                    scan = init_e
                                scan += 1
                            k = stmt_e + 1
                            continue
                # Ordinary statement — skip goto label `Label:` if at statement start
                stmt_s = k
                if tk == "ID" and k + 1 < b_close and tokens[k + 1] == ("PUNCT", ":"):
                    stmt_s = k + 2
                stmt_e = _find_stmt_end(stmt_s, b_close)
                _walk_expr(stmt_s, stmt_e, cur_locals)
                k = stmt_e + 1

        def _walk_accessor_block(b_open: int, b_close: int, inherited_locals: frozenset) -> None:
            """Walks a property/indexer/event `{ get; set; init; add; remove; }` block without treating accessor keywords as refs."""
            k = b_open + 1
            while k < b_close:
                while k < b_close and tokens[k] == ("PUNCT", "["):
                    ke = match_bracket.get(k)
                    if ke is not None and ke < b_close:
                        k = ke + 1
                    else:
                        break
                while k < b_close and tokens[k][0] == "ID" and tokens[k][1] in _CS_ACCESSOR_MODIFIERS:
                    k += 1
                if k >= b_close:
                    break
                if tokens[k][0] == "ID" and tokens[k][1] in _CS_ACCESSOR_KEYWORDS:
                    acc_kw = tokens[k][1]
                    acc_locals = inherited_locals | ({"value"} if acc_kw in ("set", "init", "add", "remove") else set())
                    nxt = k + 1
                    if nxt < b_close and tokens[nxt] == ("PUNCT", ";"):
                        k = nxt + 1
                        continue
                    if nxt < b_close and tokens[nxt] == ("PUNCT", "{"):
                        ab_end = match_brace.get(nxt)
                        if ab_end is not None and ab_end < b_close:
                            _walk_block(nxt, ab_end, acc_locals)
                            k = ab_end + 1
                            continue
                    if nxt < b_close and tokens[nxt] == ("OP", "=>"):
                        stmt_e = _find_stmt_end(nxt + 1, b_close)
                        _walk_expr(nxt + 1, stmt_e, acc_locals | _collect_inline_expr_decls(nxt + 1, stmt_e))
                        k = stmt_e + 1
                        continue
                k += 1

        def _walk_class_body(start: int, end: int) -> None:
            k = start
            while k < end:
                # Skip top-level attributes `[Attr(...)]`
                while k < end and tokens[k] == ("PUNCT", "["):
                    ke = match_bracket.get(k)
                    if ke is not None and ke < end:
                        k = ke + 1
                    else:
                        break
                if k >= end:
                    break
                if tokens[k] == ("PUNCT", ";"):
                    k += 1
                    continue
                # Skip member modifiers
                is_async_member = False
                while k < end and tokens[k][0] == "ID" and tokens[k][1] in _CS_DECL_MODIFIERS:
                    if tokens[k][1] == "async":
                        is_async_member = True
                    k += 1
                if k >= end:
                    break
                # Nested type declarations
                if tokens[k][0] == "ID" and tokens[k][1] in ("class", "struct", "interface", "enum", "record"):
                    nt_kw = tokens[k][1]
                    scan = k + 1
                    while scan < end and tokens[scan] not in (("PUNCT", "{"), ("PUNCT", ";")):
                        if tokens[scan] == ("PUNCT", "("):
                            scan = match_paren.get(scan, scan) + 1
                            continue
                        scan += 1
                    if scan < end and tokens[scan] == ("PUNCT", "{"):
                        nb_end = match_brace.get(scan)
                        if nb_end is not None and nb_end < end:
                            if nt_kw in ("class", "struct", "record"):
                                _walk_class_body(scan + 1, nb_end)
                            k = nb_end + 1
                            continue
                    k = min(scan + 1, end)
                    continue
                # Scan header up to first top-level `(`, `{`, `=>`, `=`, or `;`
                scan = k
                first_delim: Optional[str] = None
                delim_idx = end
                indexer_params: Set[str] = set()
                while scan < end:
                    sk, sv = tokens[scan]
                    if sk == "PUNCT" and sv == "[":
                        ke = match_bracket.get(scan)
                        if ke is not None and ke < end:
                            # Indexer `this[int idx]`
                            if scan > k and tokens[scan - 1] == ("ID", "this"):
                                indexer_params = _extract_param_names(scan, ke)
                            scan = ke + 1
                            continue
                    if sk == "PUNCT" and sv == "<":
                        gq = _skip_generic_angle(scan, end)
                        if gq is not None:
                            scan = gq
                            continue
                    if (sk == "PUNCT" and sv in ("(", "{", "=", ";")) or (sk == "OP" and sv == "=>"):
                        first_delim = sv
                        delim_idx = scan
                        break
                    scan += 1
                if first_delim is None:
                    break
                if first_delim == ";":
                    k = delim_idx + 1
                    continue
                if first_delim == "{":
                    # Property / indexer / event accessor block `{ get; set; } [= init;]`
                    b_end = match_brace.get(delim_idx)
                    if b_end is not None and b_end < end:
                        _walk_accessor_block(delim_idx, b_end, frozenset(indexer_params))
                        k = b_end + 1
                        if k < end and tokens[k] == ("PUNCT", "="):
                            stmt_e = _find_stmt_end(k + 1, end)
                            _walk_expr(k + 1, stmt_e, frozenset())
                            k = stmt_e + 1
                        continue
                    k = delim_idx + 1
                    continue
                if first_delim == "=>":
                    # Expression-bodied property / indexer
                    stmt_e = _find_stmt_end(delim_idx + 1, end)
                    _walk_expr(delim_idx + 1, stmt_e, frozenset(indexer_params) | _collect_inline_expr_decls(delim_idx + 1, stmt_e))
                    k = stmt_e + 1
                    continue
                if first_delim == "=":
                    # Field initializer(s) `private Action _f = Setup, _g = Other;`
                    stmt_e = _find_stmt_end(delim_idx, end)
                    fscan = delim_idx
                    while fscan < stmt_e:
                        if tokens[fscan] == ("PUNCT", "="):
                            is_s = fscan + 1
                            is_e = is_s
                            while is_e < stmt_e:
                                ik, iv = tokens[is_e]
                                if ik == "PUNCT":
                                    if iv == "(":
                                        is_e = match_paren.get(is_e, is_e) + 1
                                        continue
                                    if iv == "[":
                                        is_e = match_bracket.get(is_e, is_e) + 1
                                        continue
                                    if iv == "{":
                                        is_e = match_brace.get(is_e, is_e) + 1
                                        continue
                                    if iv == "<":
                                        gq = _skip_generic_angle(is_e, stmt_e)
                                        if gq is not None:
                                            is_e = gq
                                            continue
                                    if iv == ",":
                                        break
                                is_e += 1
                            _walk_expr(is_s, is_e, frozenset(_collect_inline_expr_decls(is_s, is_e)))
                            fscan = is_e
                        fscan += 1
                    k = stmt_e + 1
                    continue
                # `first_delim == "("` -> constructor or method declaration!
                p_end = match_paren.get(delim_idx)
                if p_end is None or p_end >= end:
                    k = delim_idx + 1
                    continue
                m_params = frozenset(_extract_param_names(delim_idx, p_end))
                body_k = p_end + 1
                # Optional constructor initializer `: base(...)` / `: this(...)`
                if body_k < end and tokens[body_k] == ("PUNCT", ":"):
                    init_s = body_k + 1
                    init_e = init_s
                    while init_e < end and tokens[init_e] not in (("PUNCT", "{"), ("OP", "=>"), ("PUNCT", ";")):
                        if tokens[init_e] == ("PUNCT", "("):
                            init_e = match_paren.get(init_e, init_e) + 1
                            continue
                        init_e += 1
                    _walk_expr(init_s, init_e, m_params)
                    body_k = init_e
                # Optional generic constraints `where T : ...`
                while body_k < end and tokens[body_k] == ("ID", "where"):
                    body_k += 1
                    while body_k < end and tokens[body_k] not in (("PUNCT", "{"), ("OP", "=>"), ("PUNCT", ";")):
                        body_k += 1
                if body_k < end and tokens[body_k] == ("PUNCT", "{"):
                    mb_end = match_brace.get(body_k)
                    if mb_end is not None and mb_end < end:
                        prev_async = async_ctx[0]
                        async_ctx[0] = is_async_member
                        try:
                            _walk_block(body_k, mb_end, m_params)
                        finally:
                            async_ctx[0] = prev_async
                        k = mb_end + 1
                        continue
                if body_k < end and tokens[body_k] == ("OP", "=>"):
                    stmt_e = _find_stmt_end(body_k + 1, end)
                    prev_async = async_ctx[0]
                    async_ctx[0] = is_async_member
                    try:
                        _walk_expr(body_k + 1, stmt_e, m_params | _collect_inline_expr_decls(body_k + 1, stmt_e))
                    finally:
                        async_ctx[0] = prev_async
                    k = stmt_e + 1
                    continue
                k = min(body_k + 1, end)

        _walk_class_body(0, nt)
        return unqual_calls, unqual_refs

    def _parse_build_cs_info(
        bcs_path: Path,
    ) -> Tuple[Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]:
        """
        Parses a *.Build.cs file returning:
          (all_file_deps, class_bases, class_deps, class_tokens, ext_method_owners, class_using_statics,
           class_declared_members, class_unqual_usage)
        where keys are lowercase C# type names, while declared members and unqualified usages keep exact C# case.
        """
        txt = strip_comments(read_text_safe(bcs_path))
        deps: Set[str] = set()
        for bm in dep_block_re.finditer(txt):
            grp = bm.group(1) or bm.group(2) or bm.group(3) or ""
            deps |= set(re.findall(r'"([A-Za-z0-9_]+)"', grp))
        using_aliases: Dict[str, str] = {}
        for am in _cs_using_alias_re.finditer(txt):
            al = am.group(1).lower()
            if al == "static":
                continue
            tgt = re.sub(r'\s+', '', am.group(2)).split("::")[-1].split(".")[-1].lower()
            using_aliases[al] = tgt
        def _resolve_alias(name_l: str) -> str:
            seen_a: Set[str] = set()
            cur_a = name_l
            while cur_a in using_aliases and cur_a not in seen_a:
                seen_a.add(cur_a)
                cur_a = using_aliases[cur_a]
            return cur_a
        using_statics: Set[str] = {
            _resolve_alias(re.sub(r'\s+', '', um.group(1)).split("::")[-1].split(".")[-1].lower())
            for um in _cs_using_static_re.finditer(txt)
        }
        class_bases: Dict[str, Set[str]] = {}
        class_deps: Dict[str, Set[str]] = {}
        class_tokens: Dict[str, Set[str]] = {}
        ext_method_owners: Dict[str, Set[str]] = {}
        class_using_statics: Dict[str, Set[str]] = {}
        class_declared_members: Dict[str, Tuple[Set[str], Set[str]]] = {}
        class_unqual_usage: Dict[str, Tuple[Set[str], Set[str]]] = {}

        n = len(txt)
        i = 0
        while i < n:
            ch = txt[i]
            if (ch == "@" and i + 1 < n and txt[i + 1] == '"') or ch == '"' or ch == "'":
                i = _skip_cs_literal(txt, i, n)
                continue
            if ch.isalpha() or ch == "_":
                w_start = i
                while i < n and (txt[i].isalnum() or txt[i] == "_"):
                    i += 1
                word = txt[w_start:i]
                if word in ("class", "struct"):
                    prev_j = w_start - 1
                    while prev_j >= 0 and txt[prev_j].isspace():
                        prev_j -= 1
                    if prev_j >= 0 and txt[prev_j] in (".", ":", ","):
                        continue
                    k = i
                    while k < n and txt[k].isspace():
                        k += 1
                    if k >= n or not (txt[k].isalpha() or txt[k] == "_"):
                        continue
                    id_start = k
                    while k < n and (txt[k].isalnum() or txt[k] == "_"):
                        k += 1
                    cls_exact = txt[id_start:k]
                    cls_l = cls_exact.lower()
                    hdr_start = k
                    j = k
                    ang_depth = 0
                    found_open = False
                    while j < n:
                        cj = txt[j]
                        if (cj == "@" and j + 1 < n and txt[j + 1] == '"') or cj == '"' or cj == "'":
                            j = _skip_cs_literal(txt, j, n)
                            continue
                        if cj == "<":
                            ang_depth += 1
                            j += 1
                        elif cj == ">" and ang_depth > 0:
                            ang_depth -= 1
                            j += 1
                        elif cj == ";" and ang_depth == 0:
                            break
                        elif cj == "{" and ang_depth == 0:
                            found_open = True
                            break
                        else:
                            j += 1
                    if not found_open:
                        i = j + 1
                        continue
                    hdr_txt = txt[hdr_start:j]
                    hdr_clean = re.sub(r'^\s*<[^>{};]*>', '', hdr_txt)
                    hdr_clean = re.split(r'\bwhere\b', hdr_clean, maxsplit=1)[0]
                    colon_idx = hdr_clean.find(":")
                    if colon_idx != -1:
                        base_list_txt = hdr_clean[colon_idx + 1:]
                        cur_seg: List[str] = []
                        g_dep = 0
                        base_segs: List[str] = []
                        for bc in base_list_txt:
                            if bc == "<":
                                g_dep += 1
                            elif bc == ">" and g_dep > 0:
                                g_dep -= 1
                            elif bc == "," and g_dep == 0:
                                base_segs.append("".join(cur_seg))
                                cur_seg = []
                                continue
                            if g_dep == 0:
                                cur_seg.append(bc)
                        if cur_seg:
                            base_segs.append("".join(cur_seg))
                        for seg in base_segs:
                            bm_base = re.search(
                                r'((?:global\s*::\s*)?(?:[A-Za-z_][A-Za-z0-9_]*\s*\.\s*)*[A-Za-z_][A-Za-z0-9_]*)',
                                seg,
                            )
                            if bm_base:
                                base_simple = _resolve_alias(
                                    re.sub(r'\s+', '', bm_base.group(1)).split("::")[-1].split(".")[-1].lower()
                                )
                                class_bases.setdefault(cls_l, set()).add(base_simple)
                    body_start = j + 1
                    depth = 1
                    j += 1
                    while j < n and depth > 0:
                        cj = txt[j]
                        if (cj == "@" and j + 1 < n and txt[j + 1] == '"') or cj == '"' or cj == "'":
                            j = _skip_cs_literal(txt, j, n)
                            continue
                        if cj == "{":
                            depth += 1
                        elif cj == "}":
                            depth -= 1
                        j += 1
                    body = txt[body_start:j - 1] if depth == 0 else txt[body_start:]
                    cdeps: Set[str] = set()
                    for bm in dep_block_re.finditer(body):
                        grp = bm.group(1) or bm.group(2) or bm.group(3) or ""
                        cdeps |= set(re.findall(r'"([A-Za-z0-9_]+)"', grp))
                    class_deps.setdefault(cls_l, set()).update(cdeps)
                    body_no_str = _cs_str_re.sub('""', body)
                    raw_toks = {t.lower() for t in re.findall(r'\b[A-Za-z_][A-Za-z0-9_]*\b', body_no_str)}
                    toks = set(raw_toks)
                    if using_aliases:
                        for rt in raw_toks:
                            if rt in using_aliases:
                                toks.add(_resolve_alias(rt))
                    class_tokens.setdefault(cls_l, set()).update(toks)
                    if using_statics:
                        class_using_statics.setdefault(cls_l, set()).update(using_statics)
                    dm_m, dm_f = _extract_cs_declared_members(body, cls_exact)
                    prev_dm = class_declared_members.get(cls_l)
                    if prev_dm is None:
                        class_declared_members[cls_l] = (dm_m, dm_f)
                    else:
                        prev_dm[0].update(dm_m)
                        prev_dm[1].update(dm_f)
                    uq_c, uq_r = _extract_cs_unqualified_usage(body_no_str)
                    prev_uq = class_unqual_usage.get(cls_l)
                    if prev_uq is None:
                        class_unqual_usage[cls_l] = (uq_c, uq_r)
                    else:
                        prev_uq[0].update(uq_c)
                        prev_uq[1].update(uq_r)
                    for em in _cs_ext_method_re.finditer(body_no_str):
                        ext_method_owners.setdefault(em.group(1).lower(), set()).add(cls_l)
                    i = j
                    continue
                continue
            i += 1
        return deps, class_bases, class_deps, class_tokens, ext_method_owners, class_using_statics, class_declared_members, class_unqual_usage

    def _merge_platform_rule_subclasses(
        entries_by_lower: Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]],
        target_plat: str,
        extra_class_bases: Optional[Dict[str, Set[str]]] = None,
        extra_class_deps: Optional[Dict[str, Set[str]]] = None,
        extra_class_tokens: Optional[Dict[str, Set[str]]] = None,
        extra_ext_methods: Optional[Dict[str, Set[str]]] = None,
        extra_using_statics: Optional[Dict[str, Set[str]]] = None,
        extra_declared_members: Optional[Dict[str, Tuple[Set[str], Set[str]]]] = None,
        extra_unqual_usage: Optional[Dict[str, Tuple[Set[str], Set[str]]]] = None,
    ) -> Dict[str, Set[str]]:
        """
        Merges partial class declarations (order-independent across interfaces & base classes), reachable
        static/aliased/using-static/extension helper classes (using case-sensitive unqualified invocation/ref
        matching for `using static`), shared ModuleRules ancestor constructors, and applicable
        `<Module>_<Platform>` / `<Module>_<PlatformGroup>` ModuleRules subclass chains matching UBT
        RulesAssembly.cs:514-605, while strictly isolating foreign-platform subclasses and helpers.
        Returns map: base_mod_lower -> set of selected active subclass mod_lowers.
        """
        all_class_bases: Dict[str, Set[str]] = {k: set(v) for k, v in extra_class_bases.items()} if extra_class_bases else {}
        all_class_deps: Dict[str, Set[str]] = {k: set(v) for k, v in extra_class_deps.items()} if extra_class_deps else {}
        all_class_tokens: Dict[str, Set[str]] = {k: set(v) for k, v in extra_class_tokens.items()} if extra_class_tokens else {}
        all_ext_methods: Dict[str, Set[str]] = {k: set(v) for k, v in extra_ext_methods.items()} if extra_ext_methods else {}
        all_using_statics: Dict[str, Set[str]] = {k: set(v) for k, v in extra_using_statics.items()} if extra_using_statics else {}
        all_declared_members: Dict[str, Tuple[Set[str], Set[str]]] = {
            k: (set(v[0]), set(v[1])) for k, v in extra_declared_members.items()
        } if extra_declared_members else {}
        all_unqual_usage: Dict[str, Tuple[Set[str], Set[str]]] = {
            k: (set(v[0]), set(v[1])) for k, v in extra_unqual_usage.items()
        } if extra_unqual_usage else {}
        for _, (_, _, cb, cd, ct, ce, cus, cdm, cuq) in entries_by_lower.items():
            for bk, bvs in cb.items():
                all_class_bases.setdefault(bk, set()).update(bvs)
            for ck, cdeps in cd.items():
                all_class_deps.setdefault(ck, set()).update(cdeps)
            for ck, ctoks in ct.items():
                all_class_tokens.setdefault(ck, set()).update(ctoks)
            for ek, eowners in ce.items():
                all_ext_methods.setdefault(ek, set()).update(eowners)
            for uk, uvals in cus.items():
                all_using_statics.setdefault(uk, set()).update(uvals)
            for dk, (dm_m, dm_f) in cdm.items():
                cur_d = all_declared_members.setdefault(dk, (set(), set()))
                cur_d[0].update(dm_m)
                cur_d[1].update(dm_f)
            for qk, (uq_c, uq_r) in cuq.items():
                cur_q = all_unqual_usage.setdefault(qk, (set(), set()))
                cur_q[0].update(uq_c)
                cur_q[1].update(uq_r)

        def _is_modulerules_hierarchy(cls_l: str) -> bool:
            if cls_l in entries_by_lower and bool(all_class_bases.get(cls_l)):
                return True
            if "_" in cls_l and cls_l.rsplit("_", 1)[1] in _ALL_KNOWN_PLAT_SUFFIXES_LOWER and all_class_bases.get(cls_l):
                return True
            seen_m: Set[str] = {cls_l}
            q_m: List[str] = [cls_l]
            qi_m = 0
            while qi_m < len(q_m):
                cur_m = q_m[qi_m]
                qi_m += 1
                for nxt_m in all_class_bases.get(cur_m, ()):
                    if nxt_m == "modulerules" or (nxt_m in entries_by_lower and bool(all_class_bases.get(nxt_m))):
                        return True
                    if nxt_m not in seen_m:
                        seen_m.add(nxt_m)
                        q_m.append(nxt_m)
            return False

        helper_classes: Set[str] = {
            ck for ck in all_class_deps.keys()
            if not _is_modulerules_hierarchy(ck)
        }

        resolved_class_deps: Dict[str, Set[str]] = {}
        for ck in all_class_deps.keys():
            rdeps: Set[str] = set(all_class_deps.get(ck, ()))
            visited_h: Set[str] = {ck}
            q_h: List[str] = [ck]
            qi_h = 0
            while qi_h < len(q_h):
                cur_c = q_h[qi_h]
                qi_h += 1
                if cur_c in helper_classes:
                    for hb in all_class_bases.get(cur_c, ()):
                        if hb in helper_classes and hb not in visited_h:
                            visited_h.add(hb)
                            rdeps.update(all_class_deps.get(hb, ()))
                            q_h.append(hb)
                cur_toks = all_class_tokens.get(cur_c, ())
                for tok in cur_toks:
                    if tok in helper_classes and tok not in visited_h:
                        visited_h.add(tok)
                        rdeps.update(all_class_deps.get(tok, ()))
                        q_h.append(tok)
                    if tok in all_ext_methods:
                        for ext_owner in all_ext_methods[tok]:
                            if ext_owner in helper_classes and ext_owner not in visited_h:
                                visited_h.add(ext_owner)
                                rdeps.update(all_class_deps.get(ext_owner, ()))
                                q_h.append(ext_owner)
                # Bind `using static Helper;` when `cur_c` makes a case-sensitive unqualified invocation OR
                # method-group/delegate/field reference to any member declared on `Helper` (excluding members
                # declared on `cur_c` itself or shadowed by local functions/variables)!
                own_m, own_f = all_declared_members.get(cur_c, (set(), set()))
                uq_calls, uq_refs = all_unqual_usage.get(cur_c, (set(), set()))
                eff_unqual = (uq_calls | uq_refs) - (own_m | own_f)
                for us_h in all_using_statics.get(cur_c, ()):
                    if us_h in helper_classes and us_h not in visited_h:
                        h_methods, h_fields = all_declared_members.get(us_h, (set(), set()))
                        h_all_members = h_methods | h_fields
                        if h_all_members and (eff_unqual & h_all_members):
                            visited_h.add(us_h)
                            rdeps.update(all_class_deps.get(us_h, ()))
                            q_h.append(us_h)
            resolved_class_deps[ck] = rdeps

        # Merge all partial declarations & reachable helper-class deps directly into each module entry
        for bl in list(entries_by_lower.keys()):
            if bl in resolved_class_deps:
                entries_by_lower[bl][1].update(resolved_class_deps[bl])

        # Propagate dependencies downward along ALL C# ModuleRules base classes (independent of interface order!)
        for bl in list(entries_by_lower.keys()):
            seen_anc: Set[str] = {bl}
            q_anc: List[str] = list(all_class_bases.get(bl, ()))
            qi_anc = 0
            while qi_anc < len(q_anc):
                cur_anc = q_anc[qi_anc]
                qi_anc += 1
                if not cur_anc or cur_anc == "modulerules" or cur_anc in seen_anc:
                    continue
                seen_anc.add(cur_anc)
                if cur_anc in resolved_class_deps:
                    entries_by_lower[bl][1].update(resolved_class_deps[cur_anc])
                elif cur_anc in entries_by_lower:
                    entries_by_lower[bl][1].update(entries_by_lower[cur_anc][1])
                for nxt_anc in all_class_bases.get(cur_anc, ()):
                    if nxt_anc not in seen_anc:
                        q_anc.append(nxt_anc)

        def _resolve_chain(sub_l: str, base_l: str) -> List[str]:
            parent_of: Dict[str, Optional[str]] = {sub_l: None}
            q_r: List[str] = [sub_l]
            qi_r = 0
            fallback_chain: List[str] = []
            while qi_r < len(q_r):
                cur = q_r[qi_r]
                qi_r += 1
                bases_c = all_class_bases.get(cur)
                if not bases_c:
                    if not fallback_chain and sub_l.startswith(base_l + "_"):
                        ch: List[str] = []
                        p: Optional[str] = cur
                        while p is not None:
                            ch.append(p)
                            p = parent_of[p]
                        ch.reverse()
                        fallback_chain = ch
                    continue
                for nxt in bases_c:
                    if nxt == base_l:
                        ch = []
                        p = cur
                        while p is not None:
                            ch.append(p)
                            p = parent_of[p]
                        ch.reverse()
                        return ch
                    if nxt == "modulerules" or nxt in parent_of:
                        continue
                    parent_of[nxt] = cur
                    q_r.append(nxt)
            return fallback_chain

        selected_by_base: Dict[str, Set[str]] = {}
        plat_l = target_plat.lower()
        grp_lowers = [g.lower() for g in _PLATFORM_RULE_GROUPS.get(target_plat, ())]
        for bl in list(entries_by_lower.keys()):
            chosen_chain: List[str] = []
            exact_key = f"{bl}_{plat_l}"
            if exact_key in entries_by_lower or exact_key in resolved_class_deps:
                chosen_chain = _resolve_chain(exact_key, bl)
            if not chosen_chain:
                for gl in grp_lowers:
                    if gl == plat_l:
                        continue
                    grp_key = f"{bl}_{gl}"
                    if grp_key in entries_by_lower or grp_key in resolved_class_deps:
                        ch = _resolve_chain(grp_key, bl)
                        if ch:
                            chosen_chain.extend(ch)
            for sub_k in chosen_chain:
                if sub_k in resolved_class_deps:
                    entries_by_lower[bl][1].update(resolved_class_deps[sub_k])
                    selected_by_base.setdefault(bl, set()).add(sub_k)
                elif sub_k in entries_by_lower:
                    entries_by_lower[bl][1].update(entries_by_lower[sub_k][1])
                    selected_by_base.setdefault(bl, set()).add(sub_k)
        return selected_by_base

    _plugin_bcs_dir_cache: Dict[Path, Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]]] = {}
    _plugin_bcs_mod_dirs_cache: Dict[Path, Dict[str, List[Path]]] = {}

    def _scan_plugin_bcs_dir(pdir: Path) -> Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]]:
        cached = _plugin_bcs_dir_cache.get(pdir)
        if cached is not None:
            return cached
        psrc = pdir / "Source"
        res_map: Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]] = {}
        mod_dirs: Dict[str, List[Path]] = {}
        if psrc.is_dir():
            for bcs_f in _discover_rules_files_recursively(psrc, ".build.cs"):
                stem = bcs_f.name[:-len(".build.cs")]
                sl = stem.lower()
                mod_dirs.setdefault(sl, []).append(bcs_f.parent)
                all_deps, cb, cd, ct, ce, cus, cdm, cuq = _parse_build_cs_info(bcs_f)
                mod_deps = set(cd[sl]) if sl in cd else set(all_deps)
                if sl in res_map:
                    res_map[sl][1].update(mod_deps)
                    for bk, bvs in cb.items():
                        res_map[sl][2].setdefault(bk, set()).update(bvs)
                    for ck, cdeps in cd.items():
                        res_map[sl][3].setdefault(ck, set()).update(cdeps)
                    for ck, ctoks in ct.items():
                        res_map[sl][4].setdefault(ck, set()).update(ctoks)
                    for ek, eowners in ce.items():
                        res_map[sl][5].setdefault(ek, set()).update(eowners)
                    for uk, uvals in cus.items():
                        res_map[sl][6].setdefault(uk, set()).update(uvals)
                    for dk, (dm_m, dm_f) in cdm.items():
                        cur_d = res_map[sl][7].setdefault(dk, (set(), set()))
                        cur_d[0].update(dm_m)
                        cur_d[1].update(dm_f)
                    for qk, (uq_c, uq_r) in cuq.items():
                        cur_q = res_map[sl][8].setdefault(qk, (set(), set()))
                        cur_q[0].update(uq_c)
                        cur_q[1].update(uq_r)
                else:
                    res_map[sl] = (
                        stem, mod_deps,
                        {bk: set(bv) for bk, bv in cb.items()},
                        {ck: set(cv) for ck, cv in cd.items()},
                        {ck: set(cv) for ck, cv in ct.items()},
                        {ek: set(ev) for ek, ev in ce.items()},
                        {uk: set(uv) for uk, uv in cus.items()},
                        {dk: (set(dv[0]), set(dv[1])) for dk, dv in cdm.items()},
                        {qk: (set(qv[0]), set(qv[1])) for qk, qv in cuq.items()},
                    )
        _plugin_bcs_dir_cache[pdir] = res_map
        _plugin_bcs_mod_dirs_cache[pdir] = mod_dirs
        return res_map

    _proj_shared_class_bases: Dict[str, Set[str]] = {}
    _proj_shared_class_deps: Dict[str, Set[str]] = {}
    _proj_shared_class_tokens: Dict[str, Set[str]] = {}
    _proj_shared_ext_methods: Dict[str, Set[str]] = {}
    _proj_shared_using_statics: Dict[str, Set[str]] = {}
    _proj_shared_declared_members: Dict[str, Tuple[Set[str], Set[str]]] = {}
    _proj_shared_unqual_usage: Dict[str, Tuple[Set[str], Set[str]]] = {}

    _plugin_selected_subclasses_cache: Dict[str, Dict[str, Set[str]]] = {}

    def _plugin_cache_key(pinfo: dict) -> str:
        if pinfo.get("dir"):
            return str(Path(pinfo["dir"]).resolve())
        if pinfo.get("path"):
            return str(Path(pinfo["path"]).resolve())
        return str(pinfo.get("name") or "")

    def _collect_plugin_bcs_mod_dirs(pinfo: dict) -> Dict[str, List[Path]]:
        """
        Returns physical module directories for all *.Build.cs rules under plugin pinfo (parent + matching
        platform/group dirs), including selected platform/group ModuleRules subclass directories merged
        into their base module (matching UBT UEBuildModuleCPP.cs:3231 GetAllModuleDirectories()).
        """
        pdirs: List[Path] = []
        if pinfo.get("dir"):
            pdirs.append(Path(pinfo["dir"]))
        for ed_entry in pinfo.get("extraDirs", []):
            ed_path, ed_plat = ed_entry if isinstance(ed_entry, tuple) else (ed_entry, None)
            if ed_plat is None or ed_plat.lower() in plat_ext_names_lower:
                pdirs.append(Path(ed_path))
        out_dirs: Dict[str, List[Path]] = {}
        for pd in pdirs:
            _scan_plugin_bcs_dir(pd)
            for sl, dlist in _plugin_bcs_mod_dirs_cache.get(pd, {}).items():
                dest = out_dirs.setdefault(sl, [])
                for d in dlist:
                    if d not in dest:
                        dest.append(d)
        pkey = _plugin_cache_key(pinfo)
        if pkey and pkey not in _plugin_selected_subclasses_cache:
            _collect_plugin_bcs_merged(pinfo)
        sel_subs = _plugin_selected_subclasses_cache.get(pkey, {}) if pkey else {}
        for bl, subs in sel_subs.items():
            dest = out_dirs.setdefault(bl, [])
            for sub_k in subs:
                for d in out_dirs.get(sub_k, ()):
                    if d not in dest:
                        dest.append(d)
        return out_dirs

    def _collect_plugin_bcs_merged(pinfo: dict) -> Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]]:
        """Scans ALL applicable dirs (parent + matching platform/group extensions) and merges platform/shared/helper ModuleRules."""
        pdirs: List[Path] = []
        if pinfo.get("dir"):
            pdirs.append(Path(pinfo["dir"]))
        for ed_entry in pinfo.get("extraDirs", []):
            ed_path, ed_plat = ed_entry if isinstance(ed_entry, tuple) else (ed_entry, None)
            if ed_plat is None or ed_plat.lower() in plat_ext_names_lower:
                pdirs.append(Path(ed_path))
        combined: Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]] = {}
        for pd in pdirs:
            for sl, (stem, deps, cb, cd, ct, ce, cus, cdm, cuq) in _scan_plugin_bcs_dir(pd).items():
                if sl in combined:
                    combined[sl][1].update(deps)
                    for bk, bvs in cb.items():
                        combined[sl][2].setdefault(bk, set()).update(bvs)
                    for ck, cdeps in cd.items():
                        combined[sl][3].setdefault(ck, set()).update(cdeps)
                    for ck, ctoks in ct.items():
                        combined[sl][4].setdefault(ck, set()).update(ctoks)
                    for ek, eowners in ce.items():
                        combined[sl][5].setdefault(ek, set()).update(eowners)
                    for uk, uvals in cus.items():
                        combined[sl][6].setdefault(uk, set()).update(uvals)
                    for dk, (dm_m, dm_f) in cdm.items():
                        cur_d = combined[sl][7].setdefault(dk, (set(), set()))
                        cur_d[0].update(dm_m)
                        cur_d[1].update(dm_f)
                    for qk, (uq_c, uq_r) in cuq.items():
                        cur_q = combined[sl][8].setdefault(qk, (set(), set()))
                        cur_q[0].update(uq_c)
                        cur_q[1].update(uq_r)
                else:
                    combined[sl] = (
                        stem, set(deps),
                        {bk: set(bv) for bk, bv in cb.items()},
                        {ck: set(cv) for ck, cv in cd.items()},
                        {ck: set(cv) for ck, cv in ct.items()},
                        {ek: set(ev) for ek, ev in ce.items()},
                        {uk: set(uv) for uk, uv in cus.items()},
                        {dk: (set(dv[0]), set(dv[1])) for dk, dv in cdm.items()},
                        {qk: (set(qv[0]), set(qv[1])) for qk, qv in cuq.items()},
                    )
        _sel_p_subs = _merge_platform_rule_subclasses(
            combined, platform,
            extra_class_bases=_proj_shared_class_bases,
            extra_class_deps=_proj_shared_class_deps,
            extra_class_tokens=_proj_shared_class_tokens,
            extra_ext_methods=_proj_shared_ext_methods,
            extra_using_statics=_proj_shared_using_statics,
            extra_declared_members=_proj_shared_declared_members,
            extra_unqual_usage=_proj_shared_unqual_usage,
        )
        pkey = _plugin_cache_key(pinfo)
        if pkey:
            _plugin_selected_subclasses_cache[pkey] = _sel_p_subs
        return combined

    _mod_to_plugin_early = pindex["module_to_plugin"]
    _mod_to_plugin_early_lower = {m.lower(): pl for m, pl in _mod_to_plugin_early.items()}

    _src_root_bcs_map: Dict[Path, Dict[Path, str]] = {}
    _discovered_bcs_entries: List[Tuple[str, Path, Path, Set[str], Set[str], Dict[str, dict], bool, Set[str]]] = []
    _discovered_bcs_by_mod_lower: Dict[str, List[Tuple[Path, Path, Set[str], Set[str], Dict[str, dict], bool]]] = {}
    _bcs_deps_by_mod_lower: Dict[str, Set[str]] = {}
    _bcs_entries_for_subclass_merge: Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]] = {}
    _mod_canon_by_lower: Dict[str, str] = {}
    _declared_mod_allowed_cfgs: Dict[str, Set[str]] = {}
    _mod_eff_prov: Dict[str, Tuple[Set[str], Set[str]]] = {}

    for sroot, r_mand, r_opt, r_mods, r_is_pl in source_roots:
        bmap: Dict[Path, str] = {}
        bmap_is_base: Dict[Path, bool] = {}
        if sroot.exists():
            for bcs in _discover_rules_files_recursively(sroot, ".build.cs"):
                mod_canon = bcs.name[:-len(".build.cs")]
                mod_l = mod_canon.lower()
                _mod_canon_by_lower.setdefault(mod_l, mod_canon)
                all_file_deps, class_bases, class_deps, class_tokens, ext_methods, class_using_statics, class_declared_members, class_unqual_usage = _parse_build_cs_info(bcs)
                quoted = set(class_deps[mod_l]) if mod_l in class_deps else set(all_file_deps)
                for _bk, _bvs in class_bases.items():
                    _proj_shared_class_bases.setdefault(_bk, set()).update(_bvs)
                for _ck, _cdeps in class_deps.items():
                    _proj_shared_class_deps.setdefault(_ck, set()).update(_cdeps)
                for _ck, _ctoks in class_tokens.items():
                    _proj_shared_class_tokens.setdefault(_ck, set()).update(_ctoks)
                for _ek, _eowners in ext_methods.items():
                    _proj_shared_ext_methods.setdefault(_ek, set()).update(_eowners)
                for _uk, _uvals in class_using_statics.items():
                    _proj_shared_using_statics.setdefault(_uk, set()).update(_uvals)
                for _dk, (_dm_m, _dm_f) in class_declared_members.items():
                    _cd = _proj_shared_declared_members.setdefault(_dk, (set(), set()))
                    _cd[0].update(_dm_m)
                    _cd[1].update(_dm_f)
                for _qk, (_uq_c, _uq_r) in class_unqual_usage.items():
                    _cq = _proj_shared_unqual_usage.setdefault(_qk, (set(), set()))
                    _cq[0].update(_uq_c)
                    _cq[1].update(_uq_r)
                _is_plat_override_rule = (
                    "_" in mod_l
                    and mod_l.rsplit("_", 1)[1] in _ALL_KNOWN_PLAT_SUFFIXES_LOWER
                    and bool(class_bases.get(mod_l))
                    and "modulerules" not in class_bases.get(mod_l, ())
                    and mod_l not in r_mods
                    and mod_l not in game_target_extra_modules_lower
                )
                if (
                    bcs.parent not in bmap
                    or (mod_l in r_mods and bmap[bcs.parent] not in r_mods)
                    or (mod_l in game_target_extra_modules_lower and bmap[bcs.parent] not in r_mods and bmap[bcs.parent] not in game_target_extra_modules_lower)
                    or (not _is_plat_override_rule and not bmap_is_base.get(bcs.parent, False))
                ):
                    bmap[bcs.parent] = mod_l
                    bmap_is_base[bcs.parent] = (not _is_plat_override_rule)
                _discovered_bcs_entries.append((mod_l, bcs, sroot, r_mand, r_opt, r_mods, r_is_pl, quoted))
                _discovered_bcs_by_mod_lower.setdefault(mod_l, []).append((bcs, sroot, r_mand, r_opt, r_mods, r_is_pl))
                _bcs_deps_by_mod_lower.setdefault(mod_l, set()).update(quoted)
                if mod_l in _bcs_entries_for_subclass_merge:
                    _bcs_entries_for_subclass_merge[mod_l][1].update(quoted)
                    for _bk, _bvs in class_bases.items():
                        _bcs_entries_for_subclass_merge[mod_l][2].setdefault(_bk, set()).update(_bvs)
                    for _ck, _cdeps in class_deps.items():
                        _bcs_entries_for_subclass_merge[mod_l][3].setdefault(_ck, set()).update(_cdeps)
                    for _ck, _ctoks in class_tokens.items():
                        _bcs_entries_for_subclass_merge[mod_l][4].setdefault(_ck, set()).update(_ctoks)
                    for _ek, _eowners in ext_methods.items():
                        _bcs_entries_for_subclass_merge[mod_l][5].setdefault(_ek, set()).update(_eowners)
                    for _uk, _uvals in class_using_statics.items():
                        _bcs_entries_for_subclass_merge[mod_l][6].setdefault(_uk, set()).update(_uvals)
                    for _dk, (_dm_m, _dm_f) in class_declared_members.items():
                        _cd = _bcs_entries_for_subclass_merge[mod_l][7].setdefault(_dk, (set(), set()))
                        _cd[0].update(_dm_m)
                        _cd[1].update(_dm_f)
                    for _qk, (_uq_c, _uq_r) in class_unqual_usage.items():
                        _cq = _bcs_entries_for_subclass_merge[mod_l][8].setdefault(_qk, (set(), set()))
                        _cq[0].update(_uq_c)
                        _cq[1].update(_uq_r)
                else:
                    _bcs_entries_for_subclass_merge[mod_l] = (
                        mod_canon, set(quoted),
                        {k: set(v) for k, v in class_bases.items()},
                        {k: set(v) for k, v in class_deps.items()},
                        {k: set(v) for k, v in class_tokens.items()},
                        {k: set(v) for k, v in ext_methods.items()},
                        {k: set(v) for k, v in class_using_statics.items()},
                        {k: (set(v[0]), set(v[1])) for k, v in class_declared_members.items()},
                        {k: (set(v[0]), set(v[1])) for k, v in class_unqual_usage.items()},
                    )
                mod_desc = r_mods.get(mod_l)
                _is_explicit_game_extra = (not r_is_pl) and (mod_l in game_target_extra_modules_lower)
                if mod_desc is not None or _is_explicit_game_extra:
                    mod_cfgs: Set[str] = set()
                    if mod_desc is not None:
                        mod_cfgs |= set(module_allowed_configs(mod_desc, platform, target_type="Game", target_names=game_target_names))
                    if _is_explicit_game_extra:
                        mod_cfgs |= _all_cfgs_set
                    _declared_mod_allowed_cfgs[mod_l] = _declared_mod_allowed_cfgs.get(mod_l, set()) | mod_cfgs
                    eff_m = r_mand & mod_cfgs
                    eff_o = (r_opt & mod_cfgs) - eff_m
                elif (not r_is_pl) and (not r_mods and not game_target_extra_modules_lower) and (not _is_plat_override_rule) and (not is_editor_path(bcs)):
                    eff_m = set(r_mand)
                    eff_o = set(r_opt) - eff_m
                else:
                    eff_m = set()
                    eff_o = set()
                cur_m, cur_o = _mod_eff_prov.get(mod_l, (set(), set()))
                new_m = cur_m | eff_m
                new_o = (cur_o | eff_o) - new_m
                _mod_eff_prov[mod_l] = (new_m, new_o)
        _src_root_bcs_map[sroot] = bmap

    # Merge applicable platform/group ModuleRules subclasses, partial declarations, helpers, and shared base rules across project + enabled project-plugin source roots
    _selected_subclasses_by_base = _merge_platform_rule_subclasses(_bcs_entries_for_subclass_merge, platform)
    for _bl, (_, _merged_deps, _, _, _, _, _, _, _) in _bcs_entries_for_subclass_merge.items():
        _bcs_deps_by_mod_lower.setdefault(_bl, set()).update(_merged_deps)
    # Also attach merged ancestor/subclass dependencies to each discovered entry so shared base-class deps emit Layer 2 evidence!
    _discovered_bcs_entries = [
        (_ml, _bcs, _sr, _rm, _ro, _rmods, _ripl, _bcs_deps_by_mod_lower.get(_ml, _q))
        for (_ml, _bcs, _sr, _rm, _ro, _rmods, _ripl, _q) in _discovered_bcs_entries
    ]

    # Merge .uproject AdditionalDependencies into the helper propagation graph (UEBuildTarget.cs:7539)
    # Merge ALL .uproject AdditionalDependencies into the helper propagation graph (UEBuildTarget.cs:7533)
    # without seeding descriptor-excluded modules as roots; only eligible roots seed _mod_eff_prov!
    for _ad_mod_l, _ad_deps_all in uproj_all_additional_deps_by_mod_lower.items():
        _bcs_deps_by_mod_lower.setdefault(_ad_mod_l, set()).update(_ad_deps_all)
        _mod_eff_prov.setdefault(_ad_mod_l, (set(), set()))
    for _ad_mod_l, (_ad_cfgs, _ad_deps) in uproj_additional_deps_by_mod_lower.items():
        _bcs_deps_by_mod_lower.setdefault(_ad_mod_l, set()).update(_ad_deps)
        _cm, _co = _mod_eff_prov.get(_ad_mod_l, (set(), set()))
        _nm = _cm | _ad_cfgs
        _no = _co - _nm
        _mod_eff_prov[_ad_mod_l] = (_nm, _no)

    # Fixed-point propagation:
    # - Referenced helper modules & selected platform/group ModuleRules subclasses inherit exact provenance!
    # - Hard dependencies entering disabled PROJECT plugins recover their .Build.cs graph AND physical source
    #   directories on demand (preserving exact config & optionality provenance into downstream project helpers,
    #   capability rules, and Layer 4 C++ scanning WITHOUT activating the disabled plugin)!
    _recovered_proj_plugins_layer2: Set[str] = set()
    _recovered_proj_bcs_entries: Dict[str, Tuple[str, Set[str], List[Path]]] = {}

    def _try_recover_disabled_project_plugin_for_mod(dep_raw: str, dep_l: str) -> bool:
        _opl = _mod_to_plugin_early.get(dep_raw) or _mod_to_plugin_early_lower.get(dep_l)
        if _opl and _opl in plugins_map:
            _oinfo = plugins_map[_opl]
            if not _oinfo.get("isProject"):
                return False
            if _opl not in _recovered_proj_plugins_layer2:
                _recovered_proj_plugins_layer2.add(_opl)
                _merged_pl = _collect_plugin_bcs_merged(_oinfo)
                _mod_dirs_pl = _collect_plugin_bcs_mod_dirs(_oinfo)
                for _sl, (_stem, _deps, _, _, _, _, _, _, _) in _merged_pl.items():
                    _mod_canon_by_lower.setdefault(_sl, _stem)
                    _bcs_deps_by_mod_lower.setdefault(_sl, set()).update(_deps)
                    _mod_eff_prov.setdefault(_sl, (set(), set()))
                    _mdirs = list(_mod_dirs_pl.get(_sl, ()))
                    if _sl in _recovered_proj_bcs_entries:
                        _recovered_proj_bcs_entries[_sl][1].update(_deps)
                        for _md in _mdirs:
                            if _md not in _recovered_proj_bcs_entries[_sl][2]:
                                _recovered_proj_bcs_entries[_sl][2].append(_md)
                    else:
                        _recovered_proj_bcs_entries[_sl] = (f"Plugins/{_opl}/{_stem}.Build.cs", set(_deps), _mdirs)
            return dep_l in _mod_eff_prov
        # Undeclared helper inside a disabled project plugin (parent OR platform/group extension dir)
        for _pp_name, _pp_info in plugins_map.items():
            if not _pp_info.get("isProject") or _pp_name in _recovered_proj_plugins_layer2:
                continue
            _merged_pl = _collect_plugin_bcs_merged(_pp_info)
            if dep_l in _merged_pl:
                _recovered_proj_plugins_layer2.add(_pp_name)
                _mod_dirs_pp = _collect_plugin_bcs_mod_dirs(_pp_info)
                for _sl, (_stem, _deps, _, _, _, _, _, _, _) in _merged_pl.items():
                    _mod_canon_by_lower.setdefault(_sl, _stem)
                    _bcs_deps_by_mod_lower.setdefault(_sl, set()).update(_deps)
                    _mod_eff_prov.setdefault(_sl, (set(), set()))
                    _mdirs = list(_mod_dirs_pp.get(_sl, ()))
                    if _sl in _recovered_proj_bcs_entries:
                        _recovered_proj_bcs_entries[_sl][1].update(_deps)
                        for _md in _mdirs:
                            if _md not in _recovered_proj_bcs_entries[_sl][2]:
                                _recovered_proj_bcs_entries[_sl][2].append(_md)
                    else:
                        _recovered_proj_bcs_entries[_sl] = (f"Plugins/{_pp_name}/{_stem}.Build.cs", set(_deps), _mdirs)
                return True
        return False

    _prop_queue = [ml for ml, (pm, po) in _mod_eff_prov.items() if pm or po]
    _qi = 0
    while _qi < len(_prop_queue):
        src_ml = _prop_queue[_qi]
        _qi += 1
        sm, so = _mod_eff_prov.get(src_ml, (set(), set()))
        if not sm and not so:
            continue
        for _sub_l in _selected_subclasses_by_base.get(src_ml, ()):
            if _sub_l in _mod_eff_prov:
                _old_sm, _old_so = _mod_eff_prov[_sub_l]
                _new_sm = _old_sm | sm
                _new_so = (_old_so | so) - _new_sm
                if _new_sm != _old_sm or _new_so != _old_so:
                    _mod_eff_prov[_sub_l] = (_new_sm, _new_so)
                    _prop_queue.append(_sub_l)
        # Hard-dependency traversal (UEBuildTarget.cs:7533 & UEBuildModule.cs:1288): once UBT constructs a
        # module via hard dependency, descriptor deny lists do NOT suppress its Build.cs or AdditionalDependencies!
        for dep_raw in _bcs_deps_by_mod_lower.get(src_ml, ()):
            dep_l = dep_raw.lower()
            if dep_l not in _mod_eff_prov:
                if not _try_recover_disabled_project_plugin_for_mod(dep_raw, dep_l):
                    continue
            add_m = sm
            add_o = so - add_m
            if not add_m and not add_o:
                continue
            old_m, old_o = _mod_eff_prov[dep_l]
            new_m = old_m | add_m
            new_o = (old_o | add_o) - new_m
            if new_m != old_m or new_o != old_o:
                _mod_eff_prov[dep_l] = (new_m, new_o)
                _prop_queue.append(dep_l)

    def _effective_source_file_cfgs(
        fpath: Path,
        sroot: Path,
        root_mand: Set[str],
        root_opt: Set[str],
        root_mods: Dict[str, dict],
        is_plugin_root: bool,
    ) -> Tuple[Set[str], Set[str]]:
        bmap = _src_root_bcs_map.get(sroot, {})
        mod_lower: Optional[str] = None
        if fpath.name.lower().endswith(".build.cs"):
            mod_lower = fpath.name[:-len(".build.cs")].lower()
        else:
            cur = fpath.parent
            while True:
                if cur in bmap:
                    mod_lower = bmap[cur]
                    break
                if cur == sroot or cur.parent == cur:
                    break
                cur = cur.parent
            if mod_lower is None:
                try:
                    rel_pts = fpath.relative_to(sroot).parts
                    if len(rel_pts) >= 2:
                        mod_lower = rel_pts[0].lower()
                except ValueError:
                    pass
        if mod_lower and mod_lower in _mod_eff_prov:
            pm, po = _mod_eff_prov[mod_lower]
            return set(pm), set(po)
        if (not is_plugin_root) and mod_lower and mod_lower in game_target_extra_modules_lower:
            return set(root_mand), set(root_opt) - set(root_mand)
        mod_desc = root_mods.get(mod_lower) if mod_lower else None
        if mod_desc is not None:
            mod_cfgs = set(module_allowed_configs(mod_desc, platform, target_type="Game", target_names=game_target_names))
            eff_m = root_mand & mod_cfgs
            eff_o = (root_opt & mod_cfgs) - eff_m
            return eff_m, eff_o
        # Unlisted plugin directory with no reachable helper Build.cs stays excluded
        if is_plugin_root and root_mods and mod_lower is not None:
            return set(), set()
        if is_editor_path(fpath):
            return set(), set()
        return set(root_mand), set(root_opt) - set(root_mand)

    def _record_discovered_modules(mods: Set[str], eff_mand: Set[str], eff_opt: Set[str], *, is_script: bool = False):
        if not mods:
            return
        if len(eff_mand) == len(_ALL_UBT_CONFIGS):
            if is_script:
                discovered_script_modules.update(mods)
            else:
                discovered_build_modules.update(mods)
        else:
            for _mc in eff_mand:
                discovered_scoped_mandatory_modules[_mc].update(mods)
        rem_opt = eff_opt - eff_mand
        if len(rem_opt) == len(_ALL_UBT_CONFIGS):
            discovered_optional_modules.update(mods)
        else:
            for _oc in rem_opt:
                discovered_scoped_optional_modules[_oc].update(mods)

    for mod_l, bcs, sroot, r_mand, r_opt, r_mods, r_is_pl, quoted in _discovered_bcs_entries:
        eff_mand, eff_opt = _mod_eff_prov.get(mod_l, (set(), set()))
        if not eff_mand and not eff_opt:
            continue
        quoted_eff = _bcs_deps_by_mod_lower.get(mod_l, quoted)
        rel = str(bcs.relative_to(proj_dir))
        _record_discovered_modules(quoted_eff, eff_mand, eff_opt, is_script=False)
        if "UMG" in quoted_eff or "CommonUI" in quoted_eff:
            uses_umg_widgets = True
        for feat, rule in FEATURE_RULES.items():
            for mod in rule.get("modules", []):
                if mod in quoted_eff:
                    add_ev_cfgs(feat, rel, f"Build.cs dependency: \"{mod}\"", eff_mand, eff_opt)
    # Also emit AdditionalDependencies evidence for descriptor-denied .uproject modules reached via hard dependency
    for _ad_ml, _ad_deps_all in uproj_all_additional_deps_by_mod_lower.items():
        eff_mand, eff_opt = _mod_eff_prov.get(_ad_ml, (set(), set()))
        if not eff_mand and not eff_opt:
            continue
        _record_discovered_modules(_ad_deps_all, eff_mand, eff_opt, is_script=False)
        if "UMG" in _ad_deps_all or "CommonUI" in _ad_deps_all:
            uses_umg_widgets = True
        for feat, rule in FEATURE_RULES.items():
            for dep in rule.get("modules", []):
                if dep in _ad_deps_all:
                    add_ev_cfgs(feat, uproject_path.name, f"AdditionalDependency (reached helper): {dep}", eff_mand, eff_opt)
    # Also emit capability evidence for recovered disabled-project-plugin modules reached via hard dependencies
    # (keeping the disabled owner plugin itself disabled while propagating downstream capability requirements!)
    for _rec_ml, (_rec_rel, _rec_quoted, _rec_dirs) in _recovered_proj_bcs_entries.items():
        eff_mand, eff_opt = _mod_eff_prov.get(_rec_ml, (set(), set()))
        if not eff_mand and not eff_opt:
            continue
        _record_discovered_modules(_rec_quoted, eff_mand, eff_opt, is_script=False)
        if "UMG" in _rec_quoted or "CommonUI" in _rec_quoted:
            uses_umg_widgets = True
        for feat, rule in FEATURE_RULES.items():
            for mod in rule.get("modules", []):
                if mod in _rec_quoted:
                    add_ev_cfgs(feat, _rec_rel, f"Recovered Build.cs dependency: \"{mod}\"", eff_mand, eff_opt)

    # Layer 3: Platform-Aware Config INI Hierarchy (Default*.ini -> Config/<IniPlatform>/*.ini -> Platforms/<IniPlatform>/Config/*.ini)
    # Note: Win64 uses Config/Windows/*.ini and Platforms/Windows/Config/*.ini in UE!
    ini_plat_names = ["Windows", "Win64"] if platform == "Win64" else [platform]
    ini_files: List[Path] = []
    cfg_dir = proj_dir / "Config"
    if cfg_dir.exists():
        ini_files += sorted(p for p in cfg_dir.glob("*.ini") if p.is_file())
        for ini_plat in ini_plat_names:
            plat_cfg = cfg_dir / ini_plat
            if plat_cfg.is_dir():
                ini_files += sorted(plat_cfg.rglob("*.ini"))
    for ini_plat in ini_plat_names:
        plat_ext_cfg = proj_dir / "Platforms" / ini_plat / "Config"
        if plat_ext_cfg.is_dir():
            ini_files += sorted(plat_ext_cfg.rglob("*.ini"))

    i18n_presets: List[str] = []
    staged_cultures: List[str] = []
    mobile_shading_path: Optional[int] = None
    supports_vulkan_sm5 = False
    supports_metal_mobile_sm5 = False
    supports_metal_mobile_sm6 = False
    supports_wasm_desktop_tier = False
    dynamic_gi_method: Optional[int] = None
    dp_nonzero_dynamic_gi = False
    ini_nanite: Optional[bool] = None
    ini_vsm: Optional[bool] = None
    ini_vt: Optional[bool] = None
    ini_mobile_vt: Optional[bool] = None
    ini_hair: Optional[bool] = None
    ini_megalights: Optional[bool] = None
    ini_substrate: Optional[bool] = None
    ini_hetvol: Optional[bool] = None
    ini_sky_atmo: Optional[bool] = None
    ini_vol_cloud: Optional[bool] = None
    ini_vol_fog: Optional[bool] = None
    ini_dof: Optional[bool] = None
    ini_motion_blur: Optional[bool] = None
    ini_lens_flare: Optional[bool] = None
    ini_ssr_quality: Optional[bool] = None
    ini_reflection_method: Optional[int] = None
    ini_water_ssr: Optional[bool] = None
    ini_mobile_ssr: Optional[bool] = None
    ini_planar_refl: Optional[bool] = None
    ini_mobile_planar_refl: Optional[bool] = None
    # Track CVar priority faithfully per IConsoleManager.h:160-170:
    # ECVF_SetByScalability (0x02, scalability_on) < ECVF_SetByProjectSetting/SystemSettings (0x04/0x05, base) < ECVF_SetByDeviceProfile (0x07, dp_on)!
    dp_on: Dict[str, bool] = {}
    scalability_on: Dict[str, bool] = {}
    ini_build_as_library = False
    ini_build_as_library_src: Optional[str] = None
    has_state_tree = "GameplayStateTree" in enabled_plugins or "StateTree" in enabled_plugins
    module_types = pindex.get("module_types", {})
    for ini in ini_files:
        rel = str(ini.relative_to(proj_dir))
        cur_section = ""
        for lineno, ln in enumerate(read_text_safe(ini).splitlines(), 1):
            s = ln.strip()
            if not s or s.startswith(";") or s.startswith("#"):
                continue
            if s.startswith("[") and s.endswith("]"):
                cur_section = s[1:-1].strip().lower()
                # Also allow section headers referencing runtime plugin modules (skip editor-only plugin modules!)
                for sm in re.finditer(r'/Script/([A-Za-z0-9_]+)\b', s):
                    ini_mod = sm.group(1)
                    if f"/Script/{ini_mod}" in _EDITOR_ONLY_SCRIPTS:
                        continue
                    if module_types.get(ini_mod) in _NON_RUNTIME_MOD_TYPES:
                        continue
                    discovered_script_modules.add(ini_mod)
                continue
            if s.startswith("-") or s.startswith("!"):
                continue
            mb = re.match(r'^bBuildAsLibrary\s*=\s*(True|False|1|0)\b', s, re.IGNORECASE)
            if mb:
                is_on = mb.group(1).lower() in ("true", "1")
                if (platform == "Android" and cur_section == "/script/androidruntimesettings.androidruntimesettings") or (
                    platform == "IOS" and cur_section == "/script/iosruntimesettings.iosruntimesettings"
                ):
                    ini_build_as_library = is_on
                    ini_build_as_library_src = f"{rel}:{lineno}" if is_on else None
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
            mm5 = re.match(r'^bSupportsMetalMobileSM5\s*=\s*(True|False|1|0)\b', s, re.IGNORECASE)
            if mm5:
                supports_metal_mobile_sm5 = mm5.group(1).lower() in ("true", "1")
            mm6 = re.match(r'^bSupportsMetalMobileSM6\s*=\s*(True|False|1|0)\b', s, re.IGNORECASE)
            if mm6:
                supports_metal_mobile_sm6 = mm6.group(1).lower() in ("true", "1")
            mw = re.match(r'^bTargetDesktopTier\s*=\s*(True|False|1|0)\b', s, re.IGNORECASE)
            if mw:
                supports_wasm_desktop_tier = mw.group(1).lower() in ("true", "1")
            mdgi = re.match(r'^r\.DynamicGlobalIlluminationMethod\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
            if mdgi:
                dynamic_gi_method = int(mdgi.group(1))
            mdgi_cv = re.match(r'^\+?CVars\s*=\s*r\.DynamicGlobalIlluminationMethod\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
            if mdgi_cv and int(mdgi_cv.group(1)) > 0:
                is_plat_dp = (
                    (platform == "Android" and "android" in cur_section)
                    or (platform == "IOS" and any(tok in cur_section for tok in ("ios", "iphone", "ipad", "tvos", "visionos")))
                    or (platform == "Wasm" and "wasm" in cur_section)
                )
                if is_plat_dp:
                    dp_nonzero_dynamic_gi = True
            # Track base INI settings (last-write-wins in platform hierarchy) separately from active
            # DeviceProfile & Scalability level overrides (union: if ANY active tier enables a feature, keep it ON!).
            is_dp_section = cur_section.endswith("deviceprofile")
            is_scalability_section = "@" in cur_section
            is_active_dp = (
                not is_dp_section
                or (platform == "Android" and "android" in cur_section)
                or (platform == "IOS" and any(tok in cur_section for tok in ("ios", "iphone", "ipad", "tvos", "visionos")))
                or (platform == "Wasm" and "wasm" in cur_section)
                or (platform == "Mac" and "mac" in cur_section)
                or (platform == "Win64" and "windows" in cur_section)
                or (platform == "Linux" and "linux" in cur_section)
            )
            is_active_dp_override = (is_dp_section and is_active_dp)

            def _match_bool_cvar(pattern: str) -> Optional[bool]:
                if not is_active_dp:
                    return None
                mm = re.match(pattern, s, re.IGNORECASE)
                if not mm:
                    return None
                return mm.group(1).lower() in ("true", "1")

            def _record_cvar(key: str, cur_base: Optional[bool], bval: Optional[bool]) -> Optional[bool]:
                if bval is None:
                    return cur_base
                if is_active_dp_override:
                    if bval:
                        dp_on[key] = True
                    return cur_base
                if is_scalability_section:
                    if bval:
                        scalability_on[key] = True
                    return cur_base
                return bval

            ini_nanite = _record_cvar("NANITE", ini_nanite, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.Nanite(?:\.ProjectEnabled)?\s*=\s*(True|False|1|0)\b'))
            ini_vsm = _record_cvar("VIRTUAL_SHADOW_MAPS", ini_vsm, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.Shadow\.Virtual\.Enable\s*=\s*(True|False|1|0)\b'))
            ini_vt = _record_cvar("VIRTUAL_TEXTURING", ini_vt, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.VirtualTextures\s*=\s*(True|False|1|0)\b'))
            ini_hair = _record_cvar("HAIR_STRANDS", ini_hair, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.HairStrands\.Enable\s*=\s*(True|False|1|0)\b'))
            ini_megalights = _record_cvar("MEGALIGHTS", ini_megalights, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.MegaLights\.(?:ProjectEnabled|Supported|Enable|Allowed)\s*=\s*(True|False|1|0)\b'))
            ini_substrate = _record_cvar("SUBSTRATE", ini_substrate, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.Substrate\s*=\s*(True|False|1|0)\b'))
            ini_hetvol = _record_cvar("HETEROGENEOUS_VOLUMES", ini_hetvol, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.HeterogeneousVolumes\s*=\s*(True|False|1|0)\b'))
            ini_sky_atmo = _record_cvar("SKY_ATMOSPHERE", ini_sky_atmo, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.SupportSkyAtmosphere\s*=\s*(True|False|1|0)\b'))
            ini_vol_cloud = _record_cvar("VOLUMETRIC_CLOUDS", ini_vol_cloud, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.VolumetricCloud(?:\.Support)?\s*=\s*(True|False|1|0)\b'))
            ini_vol_fog = _record_cvar("VOLUMETRIC_FOG", ini_vol_fog, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.VolumetricFog\s*=\s*(True|False|1|0)\b'))
            ini_planar_refl = _record_cvar("PLANAR_REFL", ini_planar_refl, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.SupportGlobalClipPlane\s*=\s*(True|False|1|0)\b'))
            if platform in ("Android", "IOS", "Wasm"):
                ini_mobile_planar_refl = _record_cvar("PLANAR_REFL", ini_mobile_planar_refl, _match_bool_cvar(r'^(?:\+?CVars\s*=\s*)?r\.Mobile\.PlanarReflection\s*=\s*(True|False|1|0)\b'))
            if is_active_dp:
                mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.DepthOfFieldQuality\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
                if mq:
                    ini_dof = _record_cvar("DEPTH_OF_FIELD", ini_dof, int(mq.group(1)) > 0)
                mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.MotionBlurQuality\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
                if mq:
                    ini_motion_blur = _record_cvar("MOTION_BLUR", ini_motion_blur, int(mq.group(1)) > 0)
                mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.LensFlareQuality\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
                if mq:
                    ini_lens_flare = _record_cvar("LENS_FLARE", ini_lens_flare, int(mq.group(1)) > 0)
                mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.SSR\.Quality\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
                if mq:
                    ini_ssr_quality = _record_cvar("SSR_QUALITY", ini_ssr_quality, int(mq.group(1)) > 0)
                if platform in ("Android", "IOS", "Wasm"):
                    mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.Mobile\.ScreenSpaceReflections\s*=\s*(True|False|1|0)\b', s, re.IGNORECASE)
                    if mq:
                        ini_mobile_ssr = _record_cvar("SSR_MOBILE", ini_mobile_ssr, mq.group(1).lower() in ("true", "1"))
                mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.ReflectionMethod\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
                if mq:
                    rm_val = int(mq.group(1))
                    if is_active_dp_override:
                        if rm_val == 2:
                            dp_on["SSR_RM2"] = True
                    elif is_scalability_section:
                        if rm_val == 2:
                            scalability_on["SSR_RM2"] = True
                    else:
                        ini_reflection_method = rm_val
                mq = re.match(r'^(?:\+?CVars\s*=\s*)?r\.Water\.SingleLayer\.Reflection\s*=\s*([0-9]+)\b', s, re.IGNORECASE)
                if mq:
                    w_val = int(mq.group(1))
                    if is_active_dp_override:
                        if w_val == 3:
                            dp_on["SSR_WATER"] = True
                    elif is_scalability_section:
                        if w_val == 3:
                            scalability_on["SSR_WATER"] = True
                    else:
                        ini_water_ssr = (w_val == 3)
            for sm in re.finditer(r'/Script/([A-Za-z0-9_]+)\b', s):
                ini_mod = sm.group(1)
                if f"/Script/{ini_mod}" in _EDITOR_ONLY_SCRIPTS:
                    continue
                if module_types.get(ini_mod) in _NON_RUNTIME_MOD_TYPES:
                    continue
                discovered_script_modules.add(ini_mod)
            for feat, rule in FEATURE_RULES.items():
                for pat in rule.get("ini_patterns", []):
                    if re.search(pat, s, re.IGNORECASE):
                        add_ev(feat, f"{rel}:{lineno}", s[:90])

    build_as_library = bool(cli_build_as_library or ini_build_as_library)
    if build_as_library:
        if "EMBED_BRIDGE" in cfg["ForceStrip"] and cli_build_as_library:
            fail_config(
                "Cannot combine --library / --build-as-library with ForceStrip=['EMBED_BRIDGE']: "
                "Unreal-as-a-Library requires the EMBED_BRIDGE host bridge. Remove EMBED_BRIDGE from ForceStrip."
            )
        add_ev(
            "EMBED_BRIDGE",
            "CLI:--build-as-library" if cli_build_as_library else (ini_build_as_library_src or "Config/*.ini"),
            "Unreal-as-a-Library (bBuildAsLibrary=true)",
        )

    # Layer 4: Runtime Source C++ / ObjC++ Symbol, Gameplay & Dynamic-Load Usage
    _SRC_EXTS = {".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl", ".inc", ".c", ".m", ".mm"}
    _DYN_LOAD_RE = re.compile(
        r'\b(?:StaticLoadObject|StaticLoadClass|LoadObject\s*<|LoadClass\s*<'
        r'|FModuleManager::(?:Get\s*\(\s*\)\s*\.\s*)?LoadModule(?:Checked|Ptr)?'
        r'|FStreamableManager|ConstructorHelpers::F(?:Object|Class)Finder'
        r'|TSoftObjectPtr\s*<|TSoftClassPtr\s*<|FSoftObjectPath)\b'
    )
    _UE_GAMEPLAY_CPP_RE = re.compile(r'\b(?:AGameModeBase|AGameMode|ACharacter|APawn|UAbilitySystemComponent|UEnhancedInputComponent)\b')
    def _scan_cpp_source_root(
        sroot: Path,
        r_mand: Set[str],
        r_opt: Set[str],
        r_mods: Dict[str, dict],
        r_is_pl: bool,
        scan_dir: Optional[Path] = None,
    ):
        nonlocal has_state_tree, uses_umg_widgets
        target_dir = scan_dir if scan_dir is not None else sroot
        if not target_dir.exists():
            return
        for cf in sorted(target_dir.rglob("*")):
            if cf.suffix.lower() not in _SRC_EXTS:
                continue
            eff_mand, eff_opt = _effective_source_file_cfgs(cf, sroot, r_mand, r_opt, r_mods, r_is_pl)
            if not eff_mand and not eff_opt:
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
            if re.search(r'\b(?:UUserWidget|CreateWidget\s*<|UWidgetBlueprint|UCommonActivatableWidget|UWidgetComponent)\b', clean):
                uses_umg_widgets = True
            for feat, rule in FEATURE_RULES.items():
                for pat in rule.get("cpp_patterns", []):
                    m = re.search(pat, clean)
                    if m:
                        add_ev_cfgs(feat, rel, f"C++ symbol: {m.group(0).strip()[:64]}", eff_mand, eff_opt)
                        break

    def _scan_cpp_dir_with_provenance(mod_dir: Path, eff_mand: Set[str], eff_opt: Set[str]):
        nonlocal has_state_tree, uses_umg_widgets
        if not mod_dir.exists() or (not eff_mand and not eff_opt):
            return
        for cf in sorted(mod_dir.rglob("*")):
            if cf.suffix.lower() not in _SRC_EXTS:
                continue
            try:
                rel = str(cf.relative_to(proj_dir))
            except ValueError:
                rel = str(cf)
            clean = strip_comments(read_text_safe(cf))
            if "StateTree" in clean:
                has_state_tree = True
            mg = _UE_GAMEPLAY_CPP_RE.search(clean)
            if mg:
                add_blocker(f"UE gameplay C++ ({rel}: {mg.group(0)})")
            md = _DYN_LOAD_RE.search(clean)
            if md and len(dynamic_load_warnings) < 12:
                dynamic_load_warnings.append({"source": rel, "detail": f"Dynamic/soft load: {md.group(0)}"})
            if re.search(r'\b(?:UUserWidget|CreateWidget\s*<|UWidgetBlueprint|UCommonActivatableWidget|UWidgetComponent)\b', clean):
                uses_umg_widgets = True
            for feat, rule in FEATURE_RULES.items():
                for pat in rule.get("cpp_patterns", []):
                    m = re.search(pat, clean)
                    if m:
                        add_ev_cfgs(feat, rel, f"C++ symbol: {m.group(0).strip()[:64]}", eff_mand, eff_opt)
                        break

    for sroot, r_mand, r_opt, r_mods, r_is_pl in source_roots:
        _scan_cpp_source_root(sroot, r_mand, r_opt, r_mods, r_is_pl)
    for _rec_ml, (_rec_rel, _rec_quoted, _rec_dirs) in _recovered_proj_bcs_entries.items():
        eff_mand, eff_opt = _mod_eff_prov.get(_rec_ml, (set(), set()))
        if eff_mand or eff_opt:
            for _rdir in _rec_dirs:
                _scan_cpp_dir_with_provenance(_rdir, eff_mand, eff_opt)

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
    # Map capability plugin names -> capability keys for asset /Script/<Module> owner evidence independent of inherited DisablePlugins,
    # AND directly track EVERY mandatory asset-owner plugin per config (e.g. GameplayStateTree, OpenXR, Niagara, etc.)!
    _cap_plugin_to_feats: Dict[str, List[str]] = {}
    for _cf, _cr in FEATURE_RULES.items():
        for _cp_name in _cr.get("plugins", []):
            _cap_plugin_to_feats.setdefault(_canon_plugin(_cp_name), []).append(_cf)
    mandatory_asset_owners_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}

    def _scan_content_root(croot: Path, c_mand: Set[str], c_opt: Set[str]):
        nonlocal scanned_assets, has_state_tree, uses_umg_widgets
        if not croot.exists() or (not c_mand and not c_opt):
            return
        for af in sorted(croot.rglob("*")):
            if af.suffix.lower() not in (".uasset", ".umap"):
                continue
            scanned_assets += 1
            rel = str(af.relative_to(proj_dir))
            scripts, names, _ = inspect_uasset_runtime_symbols(af)
            _asset_mods: Set[str] = set()
            for sc in scripts:
                if sc.startswith("/Script/"):
                    mod_name = sc[len("/Script/"):].split(".")[0]
                    if mod_name:
                        _asset_mods.add(mod_name)
            _record_discovered_modules(_asset_mods, c_mand, c_opt, is_script=True)
            # Reconcile /Script/<Module> plugin owners directly during asset scanning (independent of inherited base
            # DisablePlugins!) so mandatory assets referencing GameplayStateTree, OpenXR, Niagara, etc. preserve their
            # required owners with exact configuration provenance!
            for _amod in _asset_mods:
                _aowner = _mod_to_plugin_early.get(_amod) or _mod_to_plugin_early_lower.get(_amod.lower())
                if not _aowner:
                    continue
                if _aowner == "GameplayStateTree":
                    has_state_tree = True
                if _aowner in force_stripped_plugins or (_aowner in uproject_excluded_plugins and _aowner not in force_include_plugins_canon):
                    continue
                if not plugin_descriptor_supports_platform(plugins_map.get(_aowner), platform):
                    continue
                if _aowner in plugins_map:
                    for _mc in c_mand:
                        mandatory_asset_owners_by_cfg[_mc].add(_aowner)
                for _afeat in _cap_plugin_to_feats.get(_aowner, ()):
                    add_ev_cfgs(_afeat, rel, f"Asset /Script/{_amod} owner plugin: {_aowner}", c_mand, c_opt)
            if any("/Script/StateTree" in sc or "/Script/GameplayStateTree" in sc for sc in scripts):
                has_state_tree = True
            if "/Script/UMG" in scripts or "/Script/CommonUI" in scripts or "/Script/UMG.UserWidget" in scripts or "/Script/UMG.WidgetBlueprint" in scripts:
                uses_umg_widgets = True
            for u_sc, u_label in _TIER1_UNSUPPORTED_SCRIPTS.items():
                if u_sc in scripts:
                    add_blocker(f"{u_label} ({rel})")
            for feat, rule in FEATURE_RULES.items():
                matched = False
                for cls in rule.get("asset_classes", []):
                    if cls in scripts:
                        add_ev_cfgs(feat, rel, f"Asset runtime class: {cls}", c_mand, c_opt)
                        matched = True
                        break
                if not matched:
                    for pkg, nm in rule.get("asset_pairs", []):
                        if pkg in scripts and nm in names:
                            add_ev_cfgs(feat, rel, f"Asset package+symbol: {pkg}::{nm}", c_mand, c_opt)
                            break

    for croot, c_mand, c_opt in content_roots:
        _scan_content_root(croot, c_mand, c_opt)

    def _scan_promoted_project_plugin(pname: str, p_mand_cfgs: Set[str], p_opt_cfgs: Set[str]):
        nonlocal uses_umg_widgets
        info = plugins_map.get(pname)
        if not info or not info.get("isProject"):
            return
        p_mods_map = {m["Name"].lower(): m for m in info.get("modules", []) if isinstance(m.get("Name"), str)}
        for _pm in info.get("modules", []):
            if isinstance(_pm.get("Name"), str) and module_allowed_configs(_pm, platform, target_type="Game", target_names=game_target_names):
                runtime_mod_names_lower.add(_pm["Name"].lower())
        pdirs_for_scan = [Path(info["dir"])]
        for ed_entry in info.get("extraDirs", []):
            ed_path, ed_plat = ed_entry if isinstance(ed_entry, tuple) else (ed_entry, None)
            if ed_plat is None or ed_plat.lower() in plat_ext_names_lower:
                pdirs_for_scan.append(Path(ed_path))

        # Layer 2 (Build.cs + helpers + FEATURE_RULES) across promoted project plugin's Source dirs
        p_entries_merge: Dict[str, Tuple[str, Set[str], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Set[str]], Dict[str, Tuple[Set[str], Set[str]]], Dict[str, Tuple[Set[str], Set[str]]]]] = {}
        p_disc_bcs: List[Tuple[str, Path]] = []
        p_src_roots: List[Path] = []
        for pdir in pdirs_for_scan:
            psrc = pdir / "Source"
            if not psrc.is_dir():
                continue
            p_src_roots.append(psrc)
            bmap: Dict[Path, str] = _src_root_bcs_map.setdefault(psrc, {})
            bmap_is_base: Dict[Path, bool] = {}
            for bcs in _discover_rules_files_recursively(psrc, ".build.cs"):
                mod_canon = bcs.name[:-len(".build.cs")]
                mod_l = mod_canon.lower()
                _mod_canon_by_lower.setdefault(mod_l, mod_canon)
                all_file_deps, class_bases, class_deps, class_tokens, ext_methods, class_using_statics, class_declared_members, class_unqual_usage = _parse_build_cs_info(bcs)
                quoted = set(class_deps[mod_l]) if mod_l in class_deps else set(all_file_deps)
                for _bk, _bvs in class_bases.items():
                    _proj_shared_class_bases.setdefault(_bk, set()).update(_bvs)
                for _ck, _cdeps in class_deps.items():
                    _proj_shared_class_deps.setdefault(_ck, set()).update(_cdeps)
                for _ck, _ctoks in class_tokens.items():
                    _proj_shared_class_tokens.setdefault(_ck, set()).update(_ctoks)
                for _ek, _eowners in ext_methods.items():
                    _proj_shared_ext_methods.setdefault(_ek, set()).update(_eowners)
                for _uk, _uvals in class_using_statics.items():
                    _proj_shared_using_statics.setdefault(_uk, set()).update(_uvals)
                for _dk, (_dm_m, _dm_f) in class_declared_members.items():
                    _cd = _proj_shared_declared_members.setdefault(_dk, (set(), set()))
                    _cd[0].update(_dm_m)
                    _cd[1].update(_dm_f)
                for _qk, (_uq_c, _uq_r) in class_unqual_usage.items():
                    _cq = _proj_shared_unqual_usage.setdefault(_qk, (set(), set()))
                    _cq[0].update(_uq_c)
                    _cq[1].update(_uq_r)
                _is_plat_override_rule = (
                    "_" in mod_l
                    and mod_l.rsplit("_", 1)[1] in _ALL_KNOWN_PLAT_SUFFIXES_LOWER
                    and bool(class_bases.get(mod_l))
                    and "modulerules" not in class_bases.get(mod_l, ())
                    and mod_l not in p_mods_map
                )
                if (
                    bcs.parent not in bmap
                    or (mod_l in p_mods_map and bmap[bcs.parent] not in p_mods_map)
                    or (not _is_plat_override_rule and not bmap_is_base.get(bcs.parent, False))
                ):
                    bmap[bcs.parent] = mod_l
                    bmap_is_base[bcs.parent] = (not _is_plat_override_rule)
                p_disc_bcs.append((mod_l, bcs))
                _discovered_bcs_by_mod_lower.setdefault(mod_l, []).append((bcs, psrc, p_mand_cfgs, p_opt_cfgs, p_mods_map, True))
                _bcs_deps_by_mod_lower.setdefault(mod_l, set()).update(quoted)
                if mod_l in p_entries_merge:
                    p_entries_merge[mod_l][1].update(quoted)
                    for _bk, _bvs in class_bases.items():
                        p_entries_merge[mod_l][2].setdefault(_bk, set()).update(_bvs)
                    for _ck, _cdeps in class_deps.items():
                        p_entries_merge[mod_l][3].setdefault(_ck, set()).update(_cdeps)
                    for _ck, _ctoks in class_tokens.items():
                        p_entries_merge[mod_l][4].setdefault(_ck, set()).update(_ctoks)
                    for _ek, _eowners in ext_methods.items():
                        p_entries_merge[mod_l][5].setdefault(_ek, set()).update(_eowners)
                    for _uk, _uvals in class_using_statics.items():
                        p_entries_merge[mod_l][6].setdefault(_uk, set()).update(_uvals)
                    for _dk, (_dm_m, _dm_f) in class_declared_members.items():
                        _cd = p_entries_merge[mod_l][7].setdefault(_dk, (set(), set()))
                        _cd[0].update(_dm_m)
                        _cd[1].update(_dm_f)
                    for _qk, (_uq_c, _uq_r) in class_unqual_usage.items():
                        _cq = p_entries_merge[mod_l][8].setdefault(_qk, (set(), set()))
                        _cq[0].update(_uq_c)
                        _cq[1].update(_uq_r)
                else:
                    p_entries_merge[mod_l] = (
                        mod_canon, set(quoted),
                        {k: set(v) for k, v in class_bases.items()},
                        {k: set(v) for k, v in class_deps.items()},
                        {k: set(v) for k, v in class_tokens.items()},
                        {k: set(v) for k, v in ext_methods.items()},
                        {k: set(v) for k, v in class_using_statics.items()},
                        {k: (set(v[0]), set(v[1])) for k, v in class_declared_members.items()},
                        {k: (set(v[0]), set(v[1])) for k, v in class_unqual_usage.items()},
                    )
                mod_desc = p_mods_map.get(mod_l)
                if mod_desc is not None:
                    mod_cfgs = set(module_allowed_configs(mod_desc, platform, target_type="Game", target_names=game_target_names))
                    _declared_mod_allowed_cfgs[mod_l] = _declared_mod_allowed_cfgs.get(mod_l, set()) | mod_cfgs
                    eff_m = p_mand_cfgs & mod_cfgs
                    eff_o = (p_opt_cfgs & mod_cfgs) - eff_m
                else:
                    eff_m = set()
                    eff_o = set()
                cur_m, cur_o = _mod_eff_prov.get(mod_l, (set(), set()))
                new_m = cur_m | eff_m
                new_o = (cur_o | eff_o) - new_m
                _mod_eff_prov[mod_l] = (new_m, new_o)

        if p_entries_merge:
            _p_sel_subs = _merge_platform_rule_subclasses(
                p_entries_merge, platform,
                extra_class_bases=_proj_shared_class_bases,
                extra_class_deps=_proj_shared_class_deps,
                extra_class_tokens=_proj_shared_class_tokens,
                extra_ext_methods=_proj_shared_ext_methods,
                extra_using_statics=_proj_shared_using_statics,
                extra_declared_members=_proj_shared_declared_members,
                extra_unqual_usage=_proj_shared_unqual_usage,
            )
            for _bl, (_, _mdeps, _, _, _, _, _, _, _) in p_entries_merge.items():
                _bcs_deps_by_mod_lower.setdefault(_bl, set()).update(_mdeps)
            for _bk, _subs in _p_sel_subs.items():
                _selected_subclasses_by_base.setdefault(_bk, set()).update(_subs)

            # Propagate provenance from promoted plugin's eligible modules into helpers (existing project/plugin helpers + disabled project plugins)
            _pq = [ml for ml in p_entries_merge.keys() if _mod_eff_prov.get(ml, (set(), set())) != (set(), set())]
            _touched_mods: Set[str] = set(_pq)
            _p_disc_mod_lowers: Set[str] = {ml for ml, _ in p_disc_bcs}
            _pqi = 0
            while _pqi < len(_pq):
                src_ml = _pq[_pqi]
                _pqi += 1
                sm, so = _mod_eff_prov.get(src_ml, (set(), set()))
                if not sm and not so:
                    continue
                for _sub_l in _selected_subclasses_by_base.get(src_ml, ()):
                    if _sub_l in _mod_eff_prov:
                        _osm, _oso = _mod_eff_prov[_sub_l]
                        _nsm = _osm | sm
                        _nso = (_oso | so) - _nsm
                        if _nsm != _osm or _nso != _oso:
                            _mod_eff_prov[_sub_l] = (_nsm, _nso)
                            _pq.append(_sub_l)
                            _touched_mods.add(_sub_l)
                for dep_raw in _bcs_deps_by_mod_lower.get(src_ml, ()):
                    dep_l = dep_raw.lower()
                    if dep_l not in _mod_eff_prov:
                        if not _try_recover_disabled_project_plugin_for_mod(dep_raw, dep_l):
                            continue
                    add_m = sm
                    add_o = so - add_m
                    if not add_m and not add_o:
                        continue
                    old_m, old_o = _mod_eff_prov[dep_l]
                    new_m = old_m | add_m
                    new_o = (old_o | add_o) - new_m
                    if new_m != old_m or new_o != old_o:
                        _mod_eff_prov[dep_l] = (new_m, new_o)
                        _pq.append(dep_l)
                        _touched_mods.add(dep_l)

            for mod_l, bcs in p_disc_bcs:
                eff_mand, eff_opt = _mod_eff_prov.get(mod_l, (set(), set()))
                if not eff_mand and not eff_opt:
                    continue
                quoted_final = _bcs_deps_by_mod_lower.get(mod_l, set())
                rel = str(bcs.relative_to(proj_dir))
                _record_discovered_modules(quoted_final, eff_mand, eff_opt, is_script=False)
                if "UMG" in quoted_final or "CommonUI" in quoted_final:
                    uses_umg_widgets = True
                for feat, rule in FEATURE_RULES.items():
                    for mod in rule.get("modules", []):
                        if mod in quoted_final:
                            add_ev_cfgs(feat, rel, f"Promoted plugin Build.cs dependency: \"{mod}\"", eff_mand, eff_opt)
            for _tm in _touched_mods:
                if _tm in _discovered_bcs_by_mod_lower and _tm not in _p_disc_mod_lowers:
                    eff_mand, eff_opt = _mod_eff_prov.get(_tm, (set(), set()))
                    if eff_mand or eff_opt:
                        quoted_final = _bcs_deps_by_mod_lower.get(_tm, set())
                        _record_discovered_modules(quoted_final, eff_mand, eff_opt, is_script=False)
                        if "UMG" in quoted_final or "CommonUI" in quoted_final:
                            uses_umg_widgets = True
                        for _ebcs, _esroot, _erm, _ero, _ermods, _eripl in _discovered_bcs_by_mod_lower[_tm]:
                            _erel = str(_ebcs.relative_to(proj_dir))
                            for feat, rule in FEATURE_RULES.items():
                                for mod in rule.get("modules", []):
                                    if mod in quoted_final:
                                        add_ev_cfgs(feat, _erel, f"Promoted helper Build.cs dependency: \"{mod}\"", eff_mand, eff_opt)
                            _scan_cpp_source_root(_esroot, eff_mand, eff_opt, _ermods, _eripl, scan_dir=_ebcs.parent)
                if _tm in uproj_all_additional_deps_by_mod_lower:
                    eff_mand, eff_opt = _mod_eff_prov.get(_tm, (set(), set()))
                    if eff_mand or eff_opt:
                        _ad_t = uproj_all_additional_deps_by_mod_lower[_tm]
                        _record_discovered_modules(_ad_t, eff_mand, eff_opt, is_script=False)
                        if "UMG" in _ad_t or "CommonUI" in _ad_t:
                            uses_umg_widgets = True
                        for feat, rule in FEATURE_RULES.items():
                            for dep in rule.get("modules", []):
                                if dep in _ad_t:
                                    add_ev_cfgs(feat, uproject_path.name, f"AdditionalDependency (promoted helper): {dep}", eff_mand, eff_opt)
                if _tm in _recovered_proj_bcs_entries:
                    _rec_rel, _rec_quoted, _rec_dirs = _recovered_proj_bcs_entries[_tm]
                    eff_mand, eff_opt = _mod_eff_prov.get(_tm, (set(), set()))
                    if not eff_mand and not eff_opt:
                        continue
                    _record_discovered_modules(_rec_quoted, eff_mand, eff_opt, is_script=False)
                    if "UMG" in _rec_quoted or "CommonUI" in _rec_quoted:
                        uses_umg_widgets = True
                    for feat, rule in FEATURE_RULES.items():
                        for mod in rule.get("modules", []):
                            if mod in _rec_quoted:
                                add_ev_cfgs(feat, _rec_rel, f"Recovered Build.cs dependency: \"{mod}\"", eff_mand, eff_opt)
                    for _rdir in _rec_dirs:
                        _scan_cpp_dir_with_provenance(_rdir, eff_mand, eff_opt)

        # Layer 4 (C++ symbols / gameplay / dynamic loads) across promoted project plugin's Source dirs
        for psrc in p_src_roots:
            _scan_cpp_source_root(psrc, p_mand_cfgs, p_opt_cfgs, p_mods_map, True)

        # Layer 5 (Content assets) across promoted project plugin's Content dirs
        for pdir in pdirs_for_scan:
            pcnt = pdir / "Content"
            if pcnt.is_dir():
                _scan_content_root(pcnt, p_mand_cfgs, p_opt_cfgs)

    # Recursive fixpoint: whenever Layer 5 asset scanning promotes any previously-unscanned PROJECT plugin
    # (or expands its required configs), scan its Source/ (Layer 2 Build.cs + Layer 4 C++) and Content/ (Layer 5 assets)
    # until no new mandatory owners or configuration requirements emerge!
    while True:
        _newly_promoted: List[Tuple[str, Set[str], Set[str]]] = []
        _prom_mand_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
        _prom_opt_by_cfg: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
        for _c in _ALL_UBT_CONFIGS:
            _mao_c = mandatory_asset_owners_by_cfg[_c]
            if not _mao_c:
                continue
            _sd_c = seed_disabled_by_cfg[_c] - _mao_c
            _db_c = dep_blocked_by_cfg[_c] - _mao_c
            _pins_c = force_include_plugins_canon | _mao_c
            _pm_exp = expand_transitive_plugins(
                _mao_c, _sd_c, pindex, platform=platform,
                include_optional=False, target_config=_c, descriptor_only_eligibility=True,
                blocked_dep_plugins=_db_c, pinned_plugins=_pins_c,
            )
            _po_exp = expand_transitive_plugins(
                _mao_c, _sd_c, pindex, platform=platform,
                include_optional=True, target_config=_c, descriptor_only_eligibility=True,
                blocked_dep_plugins=_db_c, pinned_plugins=_pins_c,
            ) - _pm_exp
            _prom_mand_by_cfg[_c] |= _pm_exp
            _prom_opt_by_cfg[_c] |= _po_exp
        for _pname, _pinfo in sorted(plugins_map.items()):
            if not _pinfo.get("isProject"):
                continue
            _new_m = {c for c in _ALL_UBT_CONFIGS if _pname in _prom_mand_by_cfg[c]}
            _new_o = {c for c in _ALL_UBT_CONFIGS if _pname in _prom_opt_by_cfg[c]} - _new_m
            if not _new_m and not _new_o:
                continue
            _prev_m, _prev_o = _scanned_proj_plugin_cfgs.get(_pname, (set(), set()))
            _delta_m = _new_m - _prev_m
            _delta_o = _new_o - _prev_m - _prev_o
            if _delta_m or _delta_o:
                _comb_m = _prev_m | _new_m
                _comb_o = (_prev_o | _new_o) - _comb_m
                _scanned_proj_plugin_cfgs[_pname] = (_comb_m, _comb_o)
                _newly_promoted.append((_pname, _delta_m, _delta_o))
        if not _newly_promoted:
            break
        for _pname, _dm, _do in _newly_promoted:
            _scan_promoted_project_plugin(_pname, _dm, _do)

    # Map EVERY discovered /Script/<Module> & Build.cs module + ForceIncludePlugins + mandatory asset owners to its owning plugin!
    mod_to_plugin = pindex["module_to_plugin"]
    effective_disabled_plugins = effective_seed_disabled
    _all5_mand_asset_owners: Set[str] = set.intersection(*(mandatory_asset_owners_by_cfg[_c] for _c in _ALL_UBT_CONFIGS))

    inferred_plugins: Set[str] = (
        set(mandatory_enabled_plugins)
        | (force_include_plugins_canon - force_stripped_plugins)
        | _all5_mand_asset_owners
    )
    for mod in (discovered_script_modules | discovered_build_modules):
        owner = mod_to_plugin.get(mod)
        if owner and owner not in any_cfg_seed_disabled:
            if plugin_descriptor_supports_platform(plugins_map.get(owner), platform):
                inferred_plugins.add(owner)
        elif owner and owner not in effective_disabled_plugins:
            if plugin_descriptor_supports_platform(plugins_map.get(owner), platform):
                for _c in _ALL_UBT_CONFIGS:
                    if owner not in seed_disabled_by_cfg[_c]:
                        config_scoped_mandatory[_c].add(owner)
    for mod in discovered_optional_modules:
        owner = mod_to_plugin.get(mod)
        if owner and owner not in any_cfg_seed_disabled:
            if plugin_descriptor_supports_platform(plugins_map.get(owner), platform):
                optional_enabled_plugins.add(owner)
        elif owner and owner not in effective_disabled_plugins:
            if plugin_descriptor_supports_platform(plugins_map.get(owner), platform):
                for _c in _ALL_UBT_CONFIGS:
                    if owner not in seed_disabled_by_cfg[_c]:
                        config_scoped_optional[_c].add(owner)
    for _sc_name, _sc_mods in discovered_scoped_mandatory_modules.items():
        _mao_sc = mandatory_asset_owners_by_cfg[_sc_name]
        _sd_sc = seed_disabled_by_cfg[_sc_name] - _mao_sc
        _db_sc = dep_blocked_by_cfg[_sc_name] - _mao_sc
        _pins_sc = force_include_plugins_canon | _mao_sc
        _extra_m_seeds: Set[str] = set(_mao_sc - _all5_mand_asset_owners)
        for mod in _sc_mods:
            owner = mod_to_plugin.get(mod)
            if owner and owner not in _sd_sc:
                if plugin_descriptor_supports_platform(plugins_map.get(owner), platform):
                    _extra_m_seeds.add(owner)
        if _extra_m_seeds:
            _extra_m_exp = expand_transitive_plugins(
                _extra_m_seeds, _sd_sc, pindex, platform=platform,
                include_optional=False, target_config=_sc_name, descriptor_only_eligibility=True,
                blocked_dep_plugins=_db_sc, pinned_plugins=_pins_sc,
            )
            _extra_o_exp = expand_transitive_plugins(
                _extra_m_seeds, _sd_sc, pindex, platform=platform,
                include_optional=True, target_config=_sc_name, descriptor_only_eligibility=True,
                blocked_dep_plugins=_db_sc, pinned_plugins=_pins_sc,
            ) - _extra_m_exp
            config_scoped_mandatory[_sc_name] |= _extra_m_exp
            config_scoped_optional[_sc_name] |= _extra_o_exp
            config_scoped_enabled_any |= (_extra_m_exp | _extra_o_exp)
    for _sc_name, _sc_mods in discovered_scoped_optional_modules.items():
        _sd_sc = seed_disabled_by_cfg[_sc_name]
        _extra_o_seeds: Set[str] = set()
        for mod in _sc_mods:
            owner = mod_to_plugin.get(mod)
            if owner and owner not in _sd_sc:
                if plugin_descriptor_supports_platform(plugins_map.get(owner), platform):
                    _extra_o_seeds.add(owner)
        if _extra_o_seeds:
            _extra_o_exp = expand_transitive_plugins(
                _extra_o_seeds, _sd_sc, pindex, platform=platform,
                include_optional=True, target_config=_sc_name, descriptor_only_eligibility=True,
                blocked_dep_plugins=dep_blocked_by_cfg[_sc_name], pinned_plugins=force_include_plugins_canon,
            )
            config_scoped_optional[_sc_name] |= _extra_o_exp
            config_scoped_enabled_any |= _extra_o_exp
    required_plugins = sorted(expand_transitive_plugins(
        inferred_plugins, any_cfg_seed_disabled - _all5_mand_asset_owners, pindex, platform=platform,
        include_optional=False, unconditional_configs_only=True, descriptor_only_eligibility=True,
        blocked_dep_plugins=any_cfg_dep_blocked - _all5_mand_asset_owners,
        pinned_plugins=force_include_plugins_canon | _all5_mand_asset_owners,
    ))
    required_plugins_set = set(required_plugins)
    # Include installed optional transitive deps of required_plugins as well (UEBuildTarget.cs:6549-6565)!
    installed_optional_from_required = (
        expand_transitive_plugins(
            inferred_plugins | installed_optional_seeds, any_cfg_seed_disabled - _all5_mand_asset_owners, pindex, platform=platform,
            include_optional=True, unconditional_configs_only=True, descriptor_only_eligibility=True,
            blocked_dep_plugins=any_cfg_dep_blocked - _all5_mand_asset_owners,
            pinned_plugins=force_include_plugins_canon | _all5_mand_asset_owners,
        )
        - required_plugins_set
    )
    # Do NOT strip plugins that are legitimately pulled via non-overridden dependencies (when override_deps_by_cfg is False)!
    optional_enabled_plugins = (optional_enabled_plugins | installed_optional_from_required) - required_plugins_set - (any_cfg_dep_blocked - _all5_mand_asset_owners)
    # Preserve optional-reference semantics: optional .uproject/.uplugin refs (installed or missing!) NEVER become mandatory EnablePlugins!
    _uncond_missing_opt = {
        p for p in (explicit_optional_plugins - set(plugins_map.keys()))
        if p not in any_cfg_seed_disabled
    }
    optional_plugins_out = sorted(
        (optional_enabled_plugins | _uncond_missing_opt)
        - required_plugins_set
        - (any_cfg_dep_blocked - _all5_mand_asset_owners)
    )
    config_scoped_plugins_out = {
        _c: {
            "EnablePlugins": sorted(config_scoped_mandatory[_c] - required_plugins_set - (dep_blocked_by_cfg[_c] - mandatory_asset_owners_by_cfg[_c])),
            "OptionalPlugins": sorted(config_scoped_optional[_c] - config_scoped_mandatory[_c] - required_plugins_set - set(optional_plugins_out) - dep_blocked_by_cfg[_c]),
        }
        for _c in _ALL_UBT_CONFIGS
        if (config_scoped_mandatory[_c] - required_plugins_set - (dep_blocked_by_cfg[_c] - mandatory_asset_owners_by_cfg[_c]))
        or (config_scoped_optional[_c] - config_scoped_mandatory[_c] - required_plugins_set - set(optional_plugins_out) - dep_blocked_by_cfg[_c])
    }

    # Reconcile independently discovered asset/module-owner plugins (e.g. Shipping-only /Script/Niagara.NiagaraSystemReadinessSettings)
    # with capability decisions so profile pruning never drops an independently required plugin!
    for feat, rule in FEATURE_RULES.items():
        for pl in rule.get("plugins", []):
            _owner_m_cfgs = (
                set(_ALL_UBT_CONFIGS) if pl in required_plugins_set
                else {c for c in _ALL_UBT_CONFIGS if pl in (config_scoped_mandatory[c] - (dep_blocked_by_cfg[c] - mandatory_asset_owners_by_cfg[c]))}
            )
            _owner_o_cfgs = (
                set(_ALL_UBT_CONFIGS) if pl in optional_enabled_plugins
                else {c for c in _ALL_UBT_CONFIGS if pl in (config_scoped_optional[c] - (dep_blocked_by_cfg[c] - mandatory_asset_owners_by_cfg[c]))}
            ) - _owner_m_cfgs
            if _owner_m_cfgs or _owner_o_cfgs:
                add_ev_cfgs(feat, "ModuleOwner", f"Discovered asset/module owner plugin: {pl}", _owner_m_cfgs, _owner_o_cfgs)
    if (
        "GameplayStateTree" in required_plugins_set
        or "GameplayStateTree" in optional_enabled_plugins
        or any("GameplayStateTree" in (config_scoped_mandatory[c] | config_scoped_optional[c]) - (dep_blocked_by_cfg[c] - mandatory_asset_owners_by_cfg[c]) for c in _ALL_UBT_CONFIGS)
    ):
        has_state_tree = True

    # Case-insensitive *.Build.cs parser cached across Engine/Source/Runtime + enabled plugins
    # so transitive module deps (e.g. AdvancedWidgets->UMG, WebBrowserWidget.build.cs->UMG,
    # Niagara->MovieSceneTracks->AnimGraphRuntime, ModelViewViewModel->UMG, TextToSpeech->Flite) are NEVER missed!
    def _parse_build_cs_deps(bcs_path: Path) -> Set[str]:
        deps, _, _, _, _, _, _, _ = _parse_build_cs_info(bcs_path)
        return deps

    global _ENGINE_RUNTIME_BUILD_CS_DEPS_CACHE
    if "_ENGINE_RUNTIME_BUILD_CS_DEPS_CACHE" not in globals():
        _ENGINE_RUNTIME_BUILD_CS_DEPS_CACHE = None
    if _ENGINE_RUNTIME_BUILD_CS_DEPS_CACHE is None:
        _rt_cache: Dict[str, Set[str]] = {}
        _rt_root = ENGINE_ROOT / "Engine" / "Source" / "Runtime"
        if _rt_root.is_dir():
            for _dirpath, _dirnames, _filenames in os.walk(_rt_root):
                for _fn in _filenames:
                    if _fn.lower().endswith(".build.cs"):
                        _mod_name = _fn[:-len(".build.cs")]
                        _rt_cache[_mod_name] = _parse_build_cs_deps(Path(_dirpath) / _fn)
        _ENGINE_RUNTIME_BUILD_CS_DEPS_CACHE = _rt_cache

    def _get_plugin_module_graph(pname: str, target_config: Optional[str] = None) -> Tuple[Set[str], Dict[str, Set[str]]]:
        """
        Returns (seed_mods, dep_graph) for plugin pname in target_config matching RulesCompiler.cs:541,
        RulesAssembly.cs:514-605, & UEBuildModule.cs:1288:
        - seed_mods: ONLY eligible descriptor modules compiled in target_config.
        - dep_graph: ALL discoverable *.Build.cs rules under pname (with platform/group ModuleRules subclasses
          merged into their base module and undeclared helper modules preserved), excluding ONLY declared modules
          that fail eligibility.
        """
        pinfo = plugins_map.get(pname)
        if not pinfo:
            return set(), {}
        combined_bcs = _collect_plugin_bcs_merged(pinfo)
        if not combined_bcs:
            return set(), {}
        eligible_declared_lower: Dict[str, str] = {}
        excluded_declared_lower: Set[str] = set()
        for m in pinfo.get("modules", []):
            mname = m.get("Name")
            if not isinstance(mname, str):
                continue
            if module_is_compiled_on_platform(m, platform, target_type="Game", target_config=target_config, target_names=game_target_names):
                eligible_declared_lower[mname.lower()] = mname
            else:
                excluded_declared_lower.add(mname.lower())
        seed_mods: Set[str] = set()
        dep_graph: Dict[str, Set[str]] = {}
        for sl, (stem, deps, _, _, _, _, _, _, _) in combined_bcs.items():
            if sl in excluded_declared_lower:
                continue
            canon_name = eligible_declared_lower.get(sl, stem)
            dep_graph.setdefault(canon_name, set()).update(deps)
            if sl in eligible_declared_lower:
                seed_mods.add(canon_name)
        return seed_mods, dep_graph

    mod_to_plugin_lower: Dict[str, str] = {m.lower(): pl for m, pl in mod_to_plugin.items()}

    def _compute_transitive_module_closure(
        seed_modules: Any,
        seed_plugins: Any,
        blocked_dep_by_cfg: Optional[Dict[str, Set[str]]] = None,
        promoted_plugins_by_cfg: Optional[Dict[str, Set[str]]] = None,
        include_optional_deps: bool = True,
    ) -> Tuple[Set[str], Dict[str, str], Dict[str, Set[str]]]:
        """
        Returns (all_reachable_modules, first_source_label_per_module, reached_configs_per_module) via strictly isolated
        per-configuration BFS over Engine Runtime + eligible plugin modules + recursively referenced helper modules
        + hard module dependencies belonging to disabled plugins (UEBuildModule.cs:1288, UEBuildTarget.cs:5017,6518-6565,
        ModuleDescriptor.cs:678-814, RulesCompiler.cs:541, TargetRules.Trim.cs:353-361).
        """
        base_graph: Dict[str, Set[str]] = {k: set(v) for k, v in _ENGINE_RUNTIME_BUILD_CS_DEPS_CACHE.items()}
        # Engine itself dynamically loads optional subsystems gated by target rules; don't let "Engine" pull them unconditionally.
        if "Engine" in base_graph:
            base_graph["Engine"] -= {
                "UMG", "AnimGraphRuntime", "MovieScene", "MovieSceneTracks", "LevelSequence",
                "CinematicCamera", "Landscape", "Foliage", "AudioMixer", "IrisCore",
                "TypedElementFramework", "TypedElementRuntime", "HeadMountedDisplay", "MediaAssets",
            }
        visited_all: Set[str] = set()
        origin_all: Dict[str, str] = {}
        reached_cfgs_all: Dict[str, Set[str]] = {}
        blk_map = dep_blocked_by_cfg if blocked_dep_by_cfg is None else blocked_dep_by_cfg
        for _cfg_c in _ALL_UBT_CONFIGS:
            _mods_c = set(seed_modules.get(_cfg_c) or ()) if isinstance(seed_modules, dict) else set(seed_modules)
            _seeds_c = set(seed_plugins.get(_cfg_c) or ()) if isinstance(seed_plugins, dict) else set(seed_plugins)
            _prom_c = (promoted_plugins_by_cfg.get(_cfg_c) or set()) if isinstance(promoted_plugins_by_cfg, dict) else set()
            _sd_c = seed_disabled_by_cfg[_cfg_c] - _prom_c
            _dep_blk_c = blk_map.get(_cfg_c, set()) - _prom_c
            _pins_c = force_include_plugins_canon | _prom_c
            graph_c: Dict[str, Set[str]] = {k: set(v) for k, v in base_graph.items()}
            # Include reachable project/project-plugin helper module edges for _cfg_c so helper chains traverse cleanly!
            for _ml, (_pm_c, _po_c) in _mod_eff_prov.items():
                if _cfg_c in _pm_c or (include_optional_deps and _cfg_c in _po_c):
                    _mc_name = _mod_canon_by_lower.get(_ml, _ml)
                    graph_c.setdefault(_mc_name, set()).update(_bcs_deps_by_mod_lower.get(_ml, ()))
            visited_c: Set[str] = set()
            origin_c: Dict[str, str] = {}
            queue_c: List[Tuple[str, str]] = []
            for m in sorted(_mods_c):
                if m not in visited_c:
                    visited_c.add(m)
                    origin_c[m] = f"Module:{m}"
                    queue_c.append((m, origin_c[m]))
            if _seeds_c:
                _exp_c = expand_transitive_plugins(
                    _seeds_c, _sd_c, pindex, platform=platform,
                    include_optional=include_optional_deps, target_config=_cfg_c, descriptor_only_eligibility=True,
                    blocked_dep_plugins=_dep_blk_c, pinned_plugins=_pins_c,
                )
                for pl in sorted(_exp_c):
                    p_seeds, p_graph = _get_plugin_module_graph(pl, target_config=_cfg_c)
                    for pm, pdeps in p_graph.items():
                        graph_c.setdefault(pm, set()).update(pdeps)
                    for pm in sorted(p_seeds):
                        if pm not in visited_c:
                            visited_c.add(pm)
                            origin_c[pm] = f"Plugin:{pl}"
                            queue_c.append((pm, origin_c[pm]))
            graph_c_lower = {k.lower(): k for k in graph_c}
            _loaded_disabled_owner_plugins: Set[str] = set()
            qi = 0
            while qi < len(queue_c):
                cur, src_lbl = queue_c[qi]
                qi += 1
                cur_key = cur if cur in graph_c else graph_c_lower.get(cur.lower())
                if cur_key is None:
                    cur_l = cur.lower()
                    # 1. Discoverable project/plugin helper Build.cs edge referenced on demand (e.g. DisabledPlugin -> UndeclaredProjectHelper -> UMG)
                    if cur_l in _bcs_deps_by_mod_lower:
                        _mc_name = _mod_canon_by_lower.get(cur_l, cur)
                        graph_c.setdefault(_mc_name, set()).update(_bcs_deps_by_mod_lower[cur_l])
                        graph_c_lower.setdefault(cur_l, _mc_name)
                        cur_key = _mc_name
                    else:
                        # 2. Hard module dependency referencing a module owned by a disabled/unexpanded plugin
                        # (UEBuildModule.cs:1288, UEBuildTarget.cs:5017, RulesAssembly.cs:514-605): load ALL applicable
                        # dirs (parent + platform/group extensions) AND merge platform ModuleRules subclasses before
                        # marking it loaded, without activating the plugin!
                        _owner_pl = mod_to_plugin.get(cur) or mod_to_plugin_lower.get(cur_l)
                        if _owner_pl and _owner_pl in plugins_map and _owner_pl not in _loaded_disabled_owner_plugins:
                            _loaded_disabled_owner_plugins.add(_owner_pl)
                            for _sl, (_stem, _deps, _, _, _, _, _, _, _) in _collect_plugin_bcs_merged(plugins_map[_owner_pl]).items():
                                graph_c.setdefault(_stem, set()).update(_deps)
                                graph_c_lower.setdefault(_sl, _stem)
                            cur_key = cur if cur in graph_c else graph_c_lower.get(cur_l, cur)
                        else:
                            # 3. Undeclared helper .Build.cs under disabled project plugins (parent OR platform/group extension dir):
                            # once matched in ANY directory, load the complete merged plugin graph before marking it loaded!
                            _proj_pl_loaded = False
                            for _pp_name, _pp_info in plugins_map.items():
                                if not _pp_info.get("isProject") or _pp_name in _loaded_disabled_owner_plugins:
                                    continue
                                _merged_pp = _collect_plugin_bcs_merged(_pp_info)
                                if cur_l in _merged_pp:
                                    for _sl, (_stem, _deps, _, _, _, _, _, _, _) in _merged_pp.items():
                                        graph_c.setdefault(_stem, set()).update(_deps)
                                        graph_c_lower.setdefault(_sl, _stem)
                                    _loaded_disabled_owner_plugins.add(_pp_name)
                                    _proj_pl_loaded = True
                                    break
                            cur_key = (cur if cur in graph_c else graph_c_lower.get(cur_l, cur)) if _proj_pl_loaded else cur
                for dep in sorted(graph_c.get(cur_key, ())):
                    dep_canon = dep if dep in graph_c else graph_c_lower.get(dep.lower(), dep)
                    if dep_canon not in visited_c:
                        visited_c.add(dep_canon)
                        origin_c[dep_canon] = f"{src_lbl}->{dep_canon}"
                        queue_c.append((dep_canon, src_lbl))
            visited_all |= visited_c
            for k, v in origin_c.items():
                origin_all.setdefault(k, v)
                reached_cfgs_all.setdefault(k, set()).add(_cfg_c)
        return visited_all, origin_all, reached_cfgs_all

    # Initial pass: discover plugin/module deps for project modules + required_plugins BEFORE capability decision resolution
    _init_mods_by_cfg = {
        _c: set(discovered_build_modules) | set(discovered_script_modules) | discovered_scoped_mandatory_modules[_c]
        for _c in _ALL_UBT_CONFIGS
    }
    _init_plugins_by_cfg = {
        _c: set(required_plugins) | (config_scoped_mandatory[_c] - (dep_blocked_by_cfg[_c] - mandatory_asset_owners_by_cfg[_c]))
        for _c in _ALL_UBT_CONFIGS
    }
    _init_reachable, _init_origins, _init_reached_cfgs = _compute_transitive_module_closure(
        _init_mods_by_cfg,
        _init_plugins_by_cfg,
        blocked_dep_by_cfg=dep_blocked_by_cfg,
        promoted_plugins_by_cfg=mandatory_asset_owners_by_cfg,
        include_optional_deps=False,
    )
    if "UMG" in _init_reachable or "LevelSequence" in _init_reachable:
        uses_umg_widgets = True
        _src = _init_origins.get("UMG") or _init_origins.get("LevelSequence") or "ModuleGraph"
        _u_cfgs = _init_reached_cfgs.get("UMG", set()) | _init_reached_cfgs.get("LevelSequence", set())
        add_ev_cfgs("UI_UMG", _src, "Transitive Build.cs dependency on UMG/LevelSequence (keeps UHT/C++ UE_WITH_UMG in sync)", _u_cfgs, set())
    if "AnimGraphRuntime" in _init_reachable or "MovieSceneTracks" in _init_reachable:
        _src = _init_origins.get("AnimGraphRuntime") or _init_origins.get("MovieSceneTracks") or "ModuleGraph"
        _a_cfgs = _init_reached_cfgs.get("AnimGraphRuntime", set()) | _init_reached_cfgs.get("MovieSceneTracks", set())
        add_ev_cfgs("ANIM_GRAPH_RUNTIME", _src, "Transitive Build.cs dependency on AnimGraphRuntime/MovieSceneTracks", _a_cfgs, set())

    # Safe opt-in-ForceStrip-only defaults: never strip PNG hardware cursors or Chaos physics scene/collision queries automatically!
    if not evidence["PNG_CODEC"]:
        add_ev("PNG_CODEC", "Default safe keep", "Runtime PNG cursors/textures (ForceStrip=['PNG_CODEC'] to strip UElibPNG)")
    if not evidence["PHYSICS_SIMULATION"]:
        add_ev("PHYSICS_SIMULATION", "Default safe keep", "Physics scene & collision queries (ForceStrip=['PHYSICS_SIMULATION'] for showcase-only apps)")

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

    # Apply effective base INI + DeviceProfile (higher) + Scalability (lower) renderer subsystem settings per IConsoleManager.h:160-170
    def _eff(key: str, base_val: Optional[bool]) -> Optional[bool]:
        if dp_on.get(key):
            return True
        if base_val is not None:
            return base_val
        if scalability_on.get(key):
            return True
        return None

    eff_nanite = _eff("NANITE", ini_nanite)
    eff_vsm = _eff("VIRTUAL_SHADOW_MAPS", ini_vsm)
    # Deprecated r.Mobile.VirtualTextures=0 does NOT disable UE 5.9 r.VirtualTextures (default=1 at Texture.cpp:69)!
    eff_vt: Optional[bool] = _eff("VIRTUAL_TEXTURING", ini_vt)
    eff_hair = _eff("HAIR_STRANDS", ini_hair)
    eff_megalights = _eff("MEGALIGHTS", ini_megalights)
    eff_substrate = _eff("SUBSTRATE", ini_substrate)
    eff_hetvol = _eff("HETEROGENEOUS_VOLUMES", ini_hetvol)
    eff_sky_atmo = _eff("SKY_ATMOSPHERE", ini_sky_atmo)
    eff_vol_cloud = _eff("VOLUMETRIC_CLOUDS", ini_vol_cloud)
    eff_vol_fog = _eff("VOLUMETRIC_FOG", ini_vol_fog)
    eff_dof = _eff("DEPTH_OF_FIELD", ini_dof)
    eff_motion_blur = _eff("MOTION_BLUR", ini_motion_blur)
    eff_lens_flare = _eff("LENS_FLARE", ini_lens_flare)
    # Order-independent SSR resolution matching IConsoleManager.h:160-170, ScreenSpaceRayTracing.cpp:175-195,
    # SingleLayerWaterRendering.cpp:347-365, IndirectLightRendering.cpp:650-656 & MobileSSR.cpp:18,45-50:
    # - r.SSR.Quality=0 in Engine.ini (ECVF_SetByProjectSetting/SystemSettings) beats lower-priority Scalability sections,
    #   and ALWAYS disables desktop, water, and mobile SSR unless a higher-priority DeviceProfile overrides r.SSR.Quality>0!
    # - r.Mobile.ScreenSpaceReflections=0 affects ONLY Mobile Forward (MobileSSR.cpp:18), so it MUST NOT disable SSR
    #   when Mobile Deferred (r.Mobile.ShadingPath=1) OR a desktop SM5/SM6 tier (Vulkan SM5, Metal SM5/SM6, Wasm desktop tier, Dynamic GI) is enabled!
    desktop_tier_on_mobile = (
        supports_vulkan_sm5
        or supports_metal_mobile_sm5
        or supports_metal_mobile_sm6
        or supports_wasm_desktop_tier
        or dp_nonzero_dynamic_gi
        or (dynamic_gi_method is not None and dynamic_gi_method > 0)
    )
    if ini_ssr_quality is False and not dp_on.get("SSR_QUALITY"):
        eff_ssr: Optional[bool] = False
    elif (
        dp_on.get("SSR_QUALITY")
        or dp_on.get("SSR_RM2")
        or dp_on.get("SSR_WATER")
        or dp_on.get("SSR_MOBILE")
        or ini_ssr_quality is True
        or ini_reflection_method == 2
        or ini_water_ssr is True
        or ini_mobile_ssr is True
    ):
        eff_ssr = True
    elif ini_reflection_method == 0:
        eff_ssr = False
    elif ini_mobile_ssr is False and mobile_shading_path != 1 and not desktop_tier_on_mobile:
        eff_ssr = False
    elif (
        (ini_ssr_quality is None and scalability_on.get("SSR_QUALITY"))
        or (ini_reflection_method is None and scalability_on.get("SSR_RM2"))
        or (ini_water_ssr is None and scalability_on.get("SSR_WATER"))
        or (ini_mobile_ssr is None and scalability_on.get("SSR_MOBILE"))
    ):
        eff_ssr = True
    else:
        eff_ssr = None
    if dp_on.get("PLANAR_REFL") or ini_planar_refl is True or ini_mobile_planar_refl is True:
        eff_planar_refl: Optional[bool] = True
    elif ini_planar_refl is False or (ini_planar_refl is None and ini_mobile_planar_refl is False):
        eff_planar_refl = False
    elif scalability_on.get("PLANAR_REFL"):
        eff_planar_refl = True
    else:
        eff_planar_refl = None

    if eff_nanite is True:
        add_ev("NANITE", "Config/*.ini", "r.Nanite.ProjectEnabled / r.Nanite enabled")
    elif eff_nanite is None:
        if platform in ("Mac", "Win64", "Linux"):
            add_ev("NANITE", f"Platform:{platform}", "Desktop default (set r.Nanite.ProjectEnabled=0 or ForceStrip=['NANITE'] to strip)")
        elif platform in ("Android", "IOS") and base_prof == "MobileHighEnd" and (supports_vulkan_sm5 or supports_metal_mobile_sm5 or supports_metal_mobile_sm6):
            add_ev("NANITE", f"BaseProfile:{base_prof}", "MobileHighEnd SM5/SM6 default (set r.Nanite.ProjectEnabled=0 to strip)")
    if eff_vsm is True:
        add_ev("VIRTUAL_SHADOW_MAPS", "Config/*.ini", "r.Shadow.Virtual.Enable=1")
    elif eff_vsm is None:
        if platform in ("Mac", "Win64", "Linux") and eff_nanite is not False:
            add_ev("VIRTUAL_SHADOW_MAPS", f"Platform:{platform}", "Desktop default (set r.Shadow.Virtual.Enable=0 or ForceStrip=['VIRTUAL_SHADOW_MAPS'] to strip)")
        elif platform in ("Android", "IOS") and base_prof == "MobileHighEnd" and (supports_vulkan_sm5 or supports_metal_mobile_sm5 or supports_metal_mobile_sm6) and eff_nanite is not False:
            add_ev("VIRTUAL_SHADOW_MAPS", f"BaseProfile:{base_prof}", "MobileHighEnd SM5/SM6 default (set r.Shadow.Virtual.Enable=0 to strip)")
    if eff_vt is True:
        add_ev("VIRTUAL_TEXTURING", "Config/*.ini", "r.VirtualTextures enabled")
    elif eff_vt is None:
        # UE 5.9 defaults r.VirtualTextures=1 (Texture.cpp:69), so keep VT ON unless explicitly disabled in INI or ForceStripped!
        add_ev("VIRTUAL_TEXTURING", f"Platform:{platform}", "UE 5.9 default (r.VirtualTextures=1; set r.VirtualTextures=False or ForceStrip=['VIRTUAL_TEXTURING'] to strip)")
    if eff_hair is True:
        add_ev("HAIR_STRANDS", "Config/*.ini", "r.HairStrands.Enable=1")
    if eff_megalights is True:
        add_ev("MEGALIGHTS", "Config/*.ini", "r.MegaLights enabled")
    if eff_substrate is True:
        add_ev("SUBSTRATE", "Config/*.ini", "r.Substrate=1")
    if eff_hetvol is True:
        add_ev("HETEROGENEOUS_VOLUMES", "Config/*.ini", "r.HeterogeneousVolumes=1")
    if eff_sky_atmo is True:
        add_ev("SKY_ATMOSPHERE", "Config/*.ini", "r.SupportSkyAtmosphere=1")
    if eff_vol_cloud is True:
        add_ev("VOLUMETRIC_CLOUDS", "Config/*.ini", "r.VolumetricCloud=1")
    if eff_vol_fog is True:
        add_ev("VOLUMETRIC_FOG", "Config/*.ini", "r.VolumetricFog=1")
    if eff_planar_refl is True:
        add_ev("PLANAR_REFL", "Config/*.ini", "r.SupportGlobalClipPlane / r.Mobile.PlanarReflection enabled")
    # Post-process passes that UE enables BY DEFAULT at runtime without explicit INI entries:
    # Keep ON unless explicitly disabled (=0) in INI (and never re-enabled in any active DP/Scalability tier) or ForceStripped!
    if eff_dof is True:
        add_ev("DEPTH_OF_FIELD", "Config/*.ini", "r.DepthOfFieldQuality>0")
    elif eff_dof is None:
        add_ev("DEPTH_OF_FIELD", f"Platform:{platform}", "UE default (r.DepthOfFieldQuality>0; set r.DepthOfFieldQuality=0 or ForceStrip=['DEPTH_OF_FIELD'] to strip)")
    if eff_motion_blur is True:
        add_ev("MOTION_BLUR", "Config/*.ini", "r.MotionBlurQuality>0")
    elif eff_motion_blur is None and platform in ("Mac", "Win64", "Linux"):
        add_ev("MOTION_BLUR", f"Platform:{platform}", "Desktop default (r.MotionBlurQuality>0; set r.MotionBlurQuality=0 or ForceStrip=['MOTION_BLUR'] to strip)")
    elif eff_motion_blur is None and desktop_tier_on_mobile:
        add_ev("MOTION_BLUR", f"Platform:{platform}", "SM5/SM6/DynamicGI default (set r.MotionBlurQuality=0 or ForceStrip=['MOTION_BLUR'] to strip)")
    if eff_lens_flare is True:
        add_ev("LENS_FLARE", "Config/*.ini", "r.LensFlareQuality>0")
    elif eff_lens_flare is None:
        add_ev("LENS_FLARE", f"Platform:{platform}", "UE default (r.LensFlareQuality>0; set r.LensFlareQuality=0 or ForceStrip=['LENS_FLARE'] to strip)")
    if eff_ssr is True:
        add_ev("SSR", "Config/*.ini", "r.SSR.Quality>0 / r.ReflectionMethod=2 (ScreenSpace) / r.Water.SingleLayer.Reflection=3 / r.Mobile.ScreenSpaceReflections=1")
    elif eff_ssr is None and (
        platform in ("Mac", "Win64", "Linux")
        or desktop_tier_on_mobile
        or (platform in ("Android", "IOS", "Wasm") and mobile_shading_path == 1)
    ):
        add_ev("SSR", f"Platform:{platform}", "SM5/SM6/DynamicGI or Mobile Deferred default (set r.SSR.Quality=0 or ForceStrip=['SSR'] to strip)")

    # Compute RAW Tier-2 capability triggers BEFORE ForceStrip (so ForceStrip can never fake Tier-1 eligibility!)
    raw_tier2_caps = [
        feat for feat, rule in FEATURE_RULES.items()
        if rule["kind"] == "ubt_only" and rule.get("escalates_tier2", True) and len(evidence[feat]) > 0
    ]
    for cap in raw_tier2_caps:
        add_blocker(f"Full-UE subsystem: {cap}")

    # Resolve final capability decisions
    mode = cfg["Mode"]

    # Hard Build.cs transitive dependency closure BEFORE recording decisions:
    # Include project modules, required_plugins, AND ALL capability-enabled plugins (e.g. NIAGARA_VFX -> Niagara -> MovieSceneTracks -> AnimGraphRuntime)
    # so UHT (UE_WITH_UMG) and UBT (AnimGraphRuntime/UMG/MovieSceneTracks) are 100% consistent across ALL modules & plugins!
    def _cap_will_be_on(cap: str) -> bool:
        if mode == "off":
            return True
        if cap in cfg["ForceInclude"]:
            return True
        if cap in cfg["ForceStrip"]:
            return False
        if mode == "shared-core" and FEATURE_RULES[cap]["kind"] == "core_define":
            return True
        return len(evidence[cap]) > 0

    sequencer_will_be_on = mode != "off" and _cap_will_be_on("SEQUENCER")
    # Build per-configuration seed plugin sets so impossible cross-config edges (e.g. Development-only parent -> Shipping-only child)
    # are never followed, while every valid per-config optional & mandatory dependency IS included!
    _uncond_plugins: Set[str] = set(required_plugins) | (optional_enabled_plugins - force_stripped_plugins)
    cap_enabled_plugins_by_cfg: Dict[str, Set[str]] = {
        _c: (
            set(_uncond_plugins)
            | ((config_scoped_mandatory[_c] | {p for p in config_scoped_optional[_c] if p in plugins_map}) - force_stripped_plugins)
        )
        for _c in _ALL_UBT_CONFIGS
    }
    if mode != "off":
        # Include surviving EnablePlugins AND installed OptionalPlugins inherited from ALL sections of the
        # selected base TrimProfile scoped accurately to the configs each section applies to!
        _bp_data = _bp_data_early
        _bp_entries: List[Tuple[str, bool, Tuple[str, ...]]] = []
        _bp_plat_block = _bp_data.get("Platforms", {}).get(platform)
        _bp_section_scopes: List[Tuple[Any, Tuple[str, ...]]] = [(_bp_data, _ALL_UBT_CONFIGS)]
        for _c in _ALL_UBT_CONFIGS:
            _bp_section_scopes.append((_bp_data.get(_c), (_c,)))
        if isinstance(_bp_plat_block, dict):
            _bp_section_scopes.append((_bp_plat_block, _ALL_UBT_CONFIGS))
            for _c in _ALL_UBT_CONFIGS:
                _bp_section_scopes.append((_bp_plat_block.get(_c), (_c,)))
        for _sec, _cfgs in _bp_section_scopes:
            if not isinstance(_sec, dict):
                continue
            if isinstance(_sec.get("EnablePlugins"), list):
                for _p in _sec["EnablePlugins"]:
                    if isinstance(_p, str):
                        _bp_entries.append((_p, False, _cfgs))
            if isinstance(_sec.get("OptionalPlugins"), list):
                for _p in _sec["OptionalPlugins"]:
                    if isinstance(_p, str):
                        _bp_entries.append((_p, True, _cfgs))
        _removable_cap_plugins = {
            "ACLPlugin": "SKINNING",
            "Niagara": "NIAGARA_VFX",
            "ChaosCloth": "SECONDARY_MOTION",
            "OnlineSubsystem": "NETWORKING",
            "OnlineSubsystemUtils": "NETWORKING",
            "AndroidMedia": "MEDIA",
            "AndroidMoviePlayer": "MEDIA",
            "AvfMedia": "MEDIA",
            "AppleMoviePlayer": "MEDIA",
            "WmfMedia": "MEDIA",
        }
        _force_inc_pl_set = {_canon_plugin(p) for p in cfg.get("ForceIncludePlugins", [])}
        _cfg_scoped_only_all = (config_scoped_enabled_any | _uproj_scoped_any) - required_plugins_set - optional_enabled_plugins - _force_inc_pl_set
        _excluded_from_base_all = (
            uproject_excluded_plugins
            - _force_inc_pl_set
            - required_plugins_set
            - optional_enabled_plugins
            - config_scoped_enabled_any
        )
        for _raw_bp, _is_opt_bp, _cfgs in _bp_entries:
            _cp = _canon_plugin(_raw_bp)
            if _cp in force_stripped_plugins or _cp in _excluded_from_base_all:
                continue
            if _is_opt_bp:
                # UBT UEBuildTarget.cs:6206-6214 enables installed OptionalPlugins and ignores missing ones
                if _cp not in plugins_map or not plugin_descriptor_supports_platform(plugins_map.get(_cp), platform):
                    continue
            if _cp == "GameplayStateTree" and not has_state_tree:
                continue
            _cap_gate = _removable_cap_plugins.get(_cp)
            if _cap_gate and not _cap_will_be_on(_cap_gate):
                continue
            _cap_gate_is_scoped_only = bool(
                _cap_gate
                and _cap_gate not in mandatory_evidence_caps
                and _cap_gate not in optional_evidence_caps
                and _cap_gate not in cfg["ForceInclude"]
            )
            for _c in _cfgs:
                if (_is_opt_bp or _cp in _uproj_opt_all_orig) and _cp in seed_disabled_by_cfg[_c]:
                    continue
                if _cp in _cfg_scoped_only_all and _cp not in config_scoped_mandatory[_c] and _cp not in config_scoped_optional[_c]:
                    continue
                if _cap_gate_is_scoped_only and _cap_gate not in scoped_mandatory_caps[_c] and _cap_gate not in scoped_optional_caps[_c]:
                    continue
                cap_enabled_plugins_by_cfg[_c].add(_cp)
        # Match generate_ubt_auto_trim_profile's ensure_plugin() per-config routing accurately!
        # Any capability plugin that generate_ubt_auto_trim_profile() will actually emit into EnablePlugins in config _c
        # overrides an inherited base DisablePlugins entry in BOTH closure AND profile generation!
        # Include all mandatory asset-owner plugins (e.g. GameplayStateTree, OpenXR, Niagara, etc.) directly in
        # cap_promoted_plugins_by_cfg so final closure and profile generation agree across all 4 inherited DisablePlugins layers!
        cap_promoted_plugins_by_cfg: Dict[str, Set[str]] = {_c: set(mandatory_asset_owners_by_cfg[_c]) for _c in _ALL_UBT_CONFIGS}
        for _c in _ALL_UBT_CONFIGS:
            cap_enabled_plugins_by_cfg[_c] |= mandatory_asset_owners_by_cfg[_c]
        def _add_cap_plugin_to_closure(pl_name: str, cap_key: str):
            if pl_name in force_stripped_plugins:
                return
            if pl_name in uproject_excluded_plugins and pl_name not in force_include_plugins_canon:
                return
            if not _cap_will_be_on(cap_key):
                return
            if cap_key in mandatory_evidence_caps or cap_key in cfg["ForceInclude"]:
                for _c in _ALL_UBT_CONFIGS:
                    cap_enabled_plugins_by_cfg[_c].add(pl_name)
                    if pl_name in plugins_map:
                        cap_promoted_plugins_by_cfg[_c].add(pl_name)
            elif cap_key in optional_evidence_caps:
                for _c in _ALL_UBT_CONFIGS:
                    cap_enabled_plugins_by_cfg[_c].add(pl_name)
                    if cap_key in scoped_mandatory_caps[_c] and pl_name in plugins_map:
                        cap_promoted_plugins_by_cfg[_c].add(pl_name)
            else:
                for _c in _ALL_UBT_CONFIGS:
                    if cap_key in scoped_mandatory_caps[_c]:
                        cap_enabled_plugins_by_cfg[_c].add(pl_name)
                        if pl_name in plugins_map:
                            cap_promoted_plugins_by_cfg[_c].add(pl_name)
                    elif cap_key in scoped_optional_caps[_c]:
                        cap_enabled_plugins_by_cfg[_c].add(pl_name)

        _add_cap_plugin_to_closure("ACLPlugin", "SKINNING")
        _add_cap_plugin_to_closure("Niagara", "NIAGARA_VFX")
        _add_cap_plugin_to_closure("ChaosCloth", "SECONDARY_MOTION")
        _add_cap_plugin_to_closure("OnlineSubsystem", "NETWORKING")
        _add_cap_plugin_to_closure("OnlineSubsystemUtils", "NETWORKING")
        _plat_media = {
            "Android": ("AndroidMedia", "AndroidMoviePlayer"),
            "IOS": ("AvfMedia", "AppleMoviePlayer"),
            "Mac": ("AvfMedia", "AppleMoviePlayer"),
            "Win64": ("WmfMedia",),
        }.get(platform, ())
        for _mp in _plat_media:
            _add_cap_plugin_to_closure(_mp, "MEDIA")
        if _cap_will_be_on("VR_XR") and ("VR_XR" in cfg["ForceInclude"] or base_prof == "MetaQuest3") and "OpenXR" in plugins_map and "OpenXR" not in force_stripped_plugins:
            for _c in _ALL_UBT_CONFIGS:
                cap_enabled_plugins_by_cfg[_c].add("OpenXR")
                cap_promoted_plugins_by_cfg[_c].add("OpenXR")
    else:
        cap_promoted_plugins_by_cfg = {_c: set() for _c in _ALL_UBT_CONFIGS}

    closure_seed_modules_by_cfg: Dict[str, Set[str]] = {
        _c: (
            set(discovered_build_modules)
            | set(discovered_script_modules)
            | set(discovered_optional_modules)
            | discovered_scoped_mandatory_modules[_c]
            | discovered_scoped_optional_modules[_c]
        )
        for _c in _ALL_UBT_CONFIGS
    }
    if sequencer_will_be_on:
        for _c in _ALL_UBT_CONFIGS:
            closure_seed_modules_by_cfg[_c] |= {"MovieScene", "MovieSceneTracks", "LevelSequence"}

    # Pass 1: check UMG requirement from all project modules, required plugins, capability plugins, and Sequencer
    # Consistently applies per-config bDisabledPluginsOverrideDependencies (dep_blocked_by_cfg), ForceIncludePlugins pins,
    # and mandatory promoted capability plugins, while keeping exact mandatory vs optional/scoped provenance!
    _mand_seed_mods_by_cfg: Dict[str, Set[str]] = {
        _c: (
            set(discovered_build_modules)
            | set(discovered_script_modules)
            | discovered_scoped_mandatory_modules[_c]
        )
        for _c in _ALL_UBT_CONFIGS
    }
    if sequencer_will_be_on:
        _seq_mand_all = ("SEQUENCER" in mandatory_evidence_caps or "SEQUENCER" in cfg["ForceInclude"])
        for _c in _ALL_UBT_CONFIGS:
            if _seq_mand_all or "SEQUENCER" in scoped_mandatory_caps[_c]:
                _mand_seed_mods_by_cfg[_c] |= {"MovieScene", "MovieSceneTracks", "LevelSequence"}
    _mand_seed_plugins_by_cfg: Dict[str, Set[str]] = {
        _c: (
            set(required_plugins)
            | config_scoped_mandatory[_c]
            | _base_mand_by_cfg[_c]
            | cap_promoted_plugins_by_cfg[_c]
        ) - force_stripped_plugins
        for _c in _ALL_UBT_CONFIGS
    }
    full_reachable, full_origins, full_reached_cfgs = _compute_transitive_module_closure(
        closure_seed_modules_by_cfg, cap_enabled_plugins_by_cfg,
        blocked_dep_by_cfg=dep_blocked_by_cfg, promoted_plugins_by_cfg=cap_promoted_plugins_by_cfg,
    )
    _, _, _mand_reached_cfgs_1 = _compute_transitive_module_closure(
        _mand_seed_mods_by_cfg, _mand_seed_plugins_by_cfg,
        blocked_dep_by_cfg=dep_blocked_by_cfg, promoted_plugins_by_cfg=cap_promoted_plugins_by_cfg,
        include_optional_deps=False,
    )
    if mode != "off" and "UMG" in full_reachable:
        umg_owner = full_origins["UMG"]
        if "UI_UMG" in cfg["ForceStrip"]:
            fail_config(
                f"Cannot ForceStrip 'UI_UMG' while {umg_owner} is enabled: "
                "it transitively depends on UMG (would create a UHT/C++ UE_WITH_UMG mismatch). "
                "Disable/ForceStrip the dependent subsystem/plugin too or remove 'UI_UMG' from ForceStrip."
            )
        uses_umg_widgets = True
        _umg_mand_cfgs = _mand_reached_cfgs_1.get("UMG", set())
        _umg_all_cfgs = full_reached_cfgs.get("UMG", set())
        _umg_opt_cfgs = _umg_all_cfgs - _umg_mand_cfgs
        add_ev_cfgs("UI_UMG", umg_owner, "Transitive Build.cs dependency on UMG (keeps UHT/C++ UE_WITH_UMG in sync)", _umg_mand_cfgs, _umg_opt_cfgs)

    umg_module_will_compile = (
        mode != "off"
        and (
            "UMG" in full_reachable
            or (_cap_will_be_on("UI_UMG") and (uses_umg_widgets or "UI_UMG" in cfg["ForceInclude"]))
        )
    )
    cinematic_camera_will_be_on = (
        mode != "off"
        and (
            "CINEMATIC_CAMERA" in cfg["ForceInclude"]
            or (
                "CINEMATIC_CAMERA" not in cfg["ForceStrip"]
                and (len(evidence["CINEMATIC_CAMERA"]) > 0 or sequencer_will_be_on)
            )
        )
    )
    if umg_module_will_compile:
        _umg_seed_cfgs = set(full_reached_cfgs.get("UMG", set()))
        _umg_mand_seed_cfgs = set(_mand_reached_cfgs_1.get("UMG", set()))
        if "UI_UMG" in mandatory_evidence_caps or "UI_UMG" in cfg["ForceInclude"]:
            _umg_seed_cfgs = set(_ALL_UBT_CONFIGS)
            _umg_mand_seed_cfgs = set(_ALL_UBT_CONFIGS)
        elif "UI_UMG" in optional_evidence_caps:
            _umg_seed_cfgs = set(_ALL_UBT_CONFIGS)
        for _c in _ALL_UBT_CONFIGS:
            if "UI_UMG" in scoped_mandatory_caps[_c]:
                _umg_seed_cfgs.add(_c)
                _umg_mand_seed_cfgs.add(_c)
            elif "UI_UMG" in scoped_optional_caps[_c]:
                _umg_seed_cfgs.add(_c)
        if not _umg_seed_cfgs:
            _umg_seed_cfgs = set(_ALL_UBT_CONFIGS)
        for _c in _umg_seed_cfgs:
            closure_seed_modules_by_cfg[_c].add("UMG")
        for _c in _umg_mand_seed_cfgs:
            _mand_seed_mods_by_cfg[_c].add("UMG")
    if cinematic_camera_will_be_on:
        _cc_mand_all = ("CINEMATIC_CAMERA" in mandatory_evidence_caps or "CINEMATIC_CAMERA" in cfg["ForceInclude"] or (sequencer_will_be_on and ("SEQUENCER" in mandatory_evidence_caps or "SEQUENCER" in cfg["ForceInclude"])))
        for _c in _ALL_UBT_CONFIGS:
            closure_seed_modules_by_cfg[_c].add("CinematicCamera")
            if _cc_mand_all or "CINEMATIC_CAMERA" in scoped_mandatory_caps[_c] or (sequencer_will_be_on and "SEQUENCER" in scoped_mandatory_caps[_c]):
                _mand_seed_mods_by_cfg[_c].add("CinematicCamera")

    # Pass 2: check AnimGraphRuntime requirement after adding UMG and CinematicCamera to the closure!
    full_reachable, full_origins, full_reached_cfgs = _compute_transitive_module_closure(
        closure_seed_modules_by_cfg, cap_enabled_plugins_by_cfg,
        blocked_dep_by_cfg=dep_blocked_by_cfg, promoted_plugins_by_cfg=cap_promoted_plugins_by_cfg,
    )
    _, _, _mand_reached_cfgs_2 = _compute_transitive_module_closure(
        _mand_seed_mods_by_cfg, _mand_seed_plugins_by_cfg,
        blocked_dep_by_cfg=dep_blocked_by_cfg, promoted_plugins_by_cfg=cap_promoted_plugins_by_cfg,
        include_optional_deps=False,
    )
    if mode != "off" and ("AnimGraphRuntime" in full_reachable or "MovieSceneTracks" in full_reachable):
        ag_owner = full_origins.get("AnimGraphRuntime") or full_origins.get("MovieSceneTracks") or "MovieSceneTracks"
        if "ANIM_GRAPH_RUNTIME" in cfg["ForceStrip"]:
            fail_config(
                f"Cannot ForceStrip 'ANIM_GRAPH_RUNTIME' while {ag_owner} is enabled: "
                "it transitively depends on MovieSceneTracks/AnimGraphRuntime. "
                "ForceStrip the dependent subsystem(s)/plugin(s) too or remove 'ANIM_GRAPH_RUNTIME' from ForceStrip."
            )
        _ag_mand_cfgs = _mand_reached_cfgs_2.get("AnimGraphRuntime", set()) | _mand_reached_cfgs_2.get("MovieSceneTracks", set())
        _ag_all_cfgs = full_reached_cfgs.get("AnimGraphRuntime", set()) | full_reached_cfgs.get("MovieSceneTracks", set())
        _ag_opt_cfgs = _ag_all_cfgs - _ag_mand_cfgs
        add_ev_cfgs("ANIM_GRAPH_RUNTIME", ag_owner, "Transitive Build.cs dependency on MovieSceneTracks/AnimGraphRuntime", _ag_mand_cfgs, _ag_opt_cfgs)

    # Reconcile RAW Tier-2 capability triggers AFTER full closure (including optional plugin dependencies such as
    # Optional ModelViewViewModel -> UMG -> AnimGraphRuntime) and BEFORE ForceInclude/ForceStrip so optional deps
    # can never bypass the fail-closed Tier 1 eligibility gate!
    for feat, rule in FEATURE_RULES.items():
        if rule["kind"] == "ubt_only" and rule.get("escalates_tier2", True) and len(evidence[feat]) > 0:
            add_blocker(f"Full-UE subsystem: {feat}")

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
        "buildAsLibrary": build_as_library,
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
        "optionalPlugins": optional_plugins_out,
        "uprojectOptionalPlugins": sorted((_uproj_opt_all_orig | set().union(*_demoted_opt_by_cfg.values())) - force_include_plugins_canon - required_plugins_set),
        "configScopedPlugins": config_scoped_plugins_out,
        "excludedProjectPlugins": sorted(uproject_excluded_plugins),
        "uprojectDisabledScopedPlugins": sorted(
            _uproj_scoped_any
            - required_plugins_set
            - optional_enabled_plugins
            - config_scoped_enabled_any
            - {p for _c in _ALL_UBT_CONFIGS for p in (config_scoped_mandatory[_c] | config_scoped_optional[_c])}
            - force_include_plugins_canon
        ),
        "mandatoryEvidenceCaps": sorted(mandatory_evidence_caps),
        "optionalEvidenceCaps": sorted(optional_evidence_caps),
        "scopedMandatoryCaps": {c: sorted(scoped_mandatory_caps[c]) for c in _ALL_UBT_CONFIGS if scoped_mandatory_caps[c]},
        "scopedOptionalCaps": {c: sorted(scoped_optional_caps[c]) for c in _ALL_UBT_CONFIGS if scoped_optional_caps[c]},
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
            "supportsMetalMobileSM5": supports_metal_mobile_sm5,
            "supportsMetalMobileSM6": supports_metal_mobile_sm6,
            "supportsWasmDesktopTier": supports_wasm_desktop_tier,
            "dynamicGlobalIlluminationMethod": dynamic_gi_method,
            "dynamicGlobalIlluminationEnabled": bool((dynamic_gi_method is not None and dynamic_gi_method > 0) or dp_nonzero_dynamic_gi),
            "iniNanite": eff_nanite,
            "iniVirtualShadowMaps": eff_vsm,
            "iniVirtualTexturing": eff_vt,
            "iniHairStrands": eff_hair,
            "iniMegaLights": eff_megalights,
            "iniSubstrate": eff_substrate,
            "iniHeterogeneousVolumes": eff_hetvol,
            "usesUmgWidgets": uses_umg_widgets,
            "hasStateTree": has_state_tree,
        },
    }


def compute_project_fingerprint(proj_dir: Path) -> str:
    """Computes a stable content/source/config/plugins fingerprint (excluding build intermediates & Auto*.json outputs)."""
    h = hashlib.sha256()
    roots = [
        proj_dir / "Config",
        proj_dir / "Source",
        proj_dir / "Intermediate" / "Source",
        proj_dir / "Plugins",
        proj_dir / "Content",
        proj_dir / "Platforms",
    ]
    _SKIP_DIRS = {"__pycache__", "Intermediate", "Binaries", "Saved", "DerivedDataCache", ".git"}
    for up in sorted(proj_dir.glob("*.uproject")):
        st = up.stat()
        h.update(f"{up.name}:{st.st_size}:{st.st_mtime_ns}\n".encode())
    for root in roots:
        if not root.exists():
            continue
        if root.name == "Source" and root.parent.name == "Intermediate" and root.is_dir():
            h.update(b"root:Intermediate/Source:exists\n")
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


def get_blocked_auto_plugins(
    enabled_caps: dict,
    platform: str,
    profile_dict: Optional[dict] = None,
    build_as_library: bool = False,
) -> Set[str]:
    """Shared blocklist for generator & post-cook verifier (never auto-add incompatible/disabled-subsystem plugins)."""
    blocked: Set[str] = set()
    if not enabled_caps.get("NETWORKING", True):
        blocked.add("UdpMessaging")
    if profile_dict is not None and profile_dict.get("bCompileRewindDebuggerSupport") is False:
        blocked.add("GameplayInsights")
    if platform in ("Android", "IOS", "Wasm"):
        blocked.add("PythonScriptPlugin")
    if build_as_library:
        # AndroidFileServer_UPL.xml disables AndroidFileServer when bBuildAsLibrary is enabled.
        blocked.add("AndroidFileServer")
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

    build_as_library = bool(analysis.get("buildAsLibrary", False))
    canon_plugin_map = {k.lower(): k for k in pindex["plugins"]}
    def _canon_pl(name: str) -> str:
        return canon_plugin_map.get(name.lower(), name)

    force_stripped_plugins: Set[str] = {_canon_pl(p) for p in analysis.get("forceStrippedPlugins", [])}
    force_include_plugins_canon: Set[str] = {_canon_pl(p) for p in cfg.get("ForceIncludePlugins", [])}
    required_plugins_canon: Set[str] = {_canon_pl(p) for p in analysis.get("requiredPlugins", [])}
    optional_only_plugins_canon: Set[str] = {_canon_pl(p) for p in analysis.get("optionalPlugins", [])} - required_plugins_canon - force_include_plugins_canon
    uproject_opt_demoted_canon: Set[str] = {_canon_pl(p) for p in analysis.get("uprojectOptionalPlugins", [])} - required_plugins_canon - force_include_plugins_canon
    uproject_disabled_scoped_canon: Set[str] = {_canon_pl(p) for p in analysis.get("uprojectDisabledScopedPlugins", [])} - required_plugins_canon - force_include_plugins_canon
    cfg_scoped_map = analysis.get("configScopedPlugins", {})
    scoped_mandatory_caps_map: Dict[str, Set[str]] = {
        c: set(analysis.get("scopedMandatoryCaps", {}).get(c, [])) for c in _ALL_UBT_CONFIGS
    }
    scoped_optional_caps_map: Dict[str, Set[str]] = {
        c: set(analysis.get("scopedOptionalCaps", {}).get(c, [])) for c in _ALL_UBT_CONFIGS
    }
    cfg_scoped_allowed_plugins: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    cfg_scoped_mand_plugins: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    cfg_scoped_opt_only_plugins: Dict[str, Set[str]] = {c: set() for c in _ALL_UBT_CONFIGS}
    config_scoped_only_plugins_canon: Set[str] = set()
    for _c in _ALL_UBT_CONFIGS:
        _cs_entry = cfg_scoped_map.get(_c)
        if isinstance(_cs_entry, dict):
            _en_c = {_canon_pl(p) for p in _cs_entry.get("EnablePlugins", [])}
            _opt_c = {_canon_pl(p) for p in _cs_entry.get("OptionalPlugins", [])}
            cfg_scoped_allowed_plugins[_c] |= (_en_c | _opt_c)
            cfg_scoped_mand_plugins[_c] |= _en_c
            cfg_scoped_opt_only_plugins[_c] |= (_opt_c - _en_c - required_plugins_canon - force_include_plugins_canon)
            config_scoped_only_plugins_canon |= (_en_c | _opt_c)
    config_scoped_only_plugins_canon -= (required_plugins_canon | optional_only_plugins_canon | force_include_plugins_canon)
    excluded_project_plugins_canon: Set[str] = (
        {_canon_pl(p) for p in analysis.get("excludedProjectPlugins", [])}
        - force_include_plugins_canon
        - required_plugins_canon
        - optional_only_plugins_canon
        - config_scoped_only_plugins_canon
    )
    mandatory_evidence_caps_set: Set[str] = set(analysis.get("mandatoryEvidenceCaps", [])) | set(cfg.get("ForceInclude", []))
    optional_evidence_caps_set: Set[str] = set(analysis.get("optionalEvidenceCaps", []))
    cap_routed_optional_plugins: List[str] = []
    cap_routed_scoped_only_plugins: Set[str] = set()
    cap_promoted_root_plugins: Set[str] = set()
    scoped_cap_emit: Dict[str, Dict[str, List[str]]] = {
        c: {"EnablePlugins": [], "OptionalPlugins": []} for c in _ALL_UBT_CONFIGS
    }
    blocked_auto_plugins = {_canon_pl(p) for p in get_blocked_auto_plugins(en, plat, profile, build_as_library=build_as_library)}
    skipped_plugins: List[str] = []

    def _canonicalize_list(raw_list: List[str]) -> List[str]:
        out_l: List[str] = []
        seen_l: Set[str] = set()
        for item in raw_list:
            if not isinstance(item, str):
                continue
            cn = _canon_pl(item)
            if cn.lower() not in seen_l:
                seen_l.add(cn.lower())
                out_l.append(cn)
        return out_l

    def _remove_ci(plist: List[str], name: str):
        nl = name.lower()
        plist[:] = [x for x in plist if x.lower() != nl]

    def _contains_ci(plist: List[str], name: str) -> bool:
        nl = name.lower()
        return any(x.lower() == nl for x in plist)

    def mutate_plugin_list(plist: List[str]):
        plist[:] = _canonicalize_list(plist)

        def ensure_plugin(name: str, want: bool, add_if_missing: bool = True, cap_key: Optional[str] = None):
            cname = _canon_pl(name)
            if cname in force_stripped_plugins or cname in excluded_project_plugins_canon:
                _remove_ci(plist, cname)
                return
            if want and add_if_missing:
                # 1. Config-scoped-only plugins (e.g. Shipping-denied Niagara / OnlineSubsystem, or scoped C++/class evidence):
                # NEVER emit into root EnablePlugins OR root OptionalPlugins — route strictly into their allowed config sections!
                # Exception: if a capability has global mandatory evidence (e.g. mandatory C++ UNiagaraComponent across all configs)
                # while a base DisablePlugins entry knocked an Optional=true .uproject plugin out of a subset of configs,
                # promote that plugin into EnablePlugins in the disabled configs so mandatory C++ never links against a disabled plugin!
                is_cap_mand_all = (cap_key is not None and cap_key in mandatory_evidence_caps_set and cname in pindex["plugins"])
                is_scoped_only = (
                    (cname in config_scoped_only_plugins_canon and not is_cap_mand_all)
                    or (
                        cap_key is not None
                        and cap_key not in mandatory_evidence_caps_set
                        and cap_key not in optional_evidence_caps_set
                        and cname not in required_plugins_canon
                        and cname not in optional_only_plugins_canon
                    )
                )
                if is_scoped_only:
                    _remove_ci(plist, cname)
                    cap_routed_scoped_only_plugins.add(cname)
                    if cap_key is not None:
                        for _c in _ALL_UBT_CONFIGS:
                            _has_sm = cap_key in scoped_mandatory_caps_map[_c]
                            _has_so = cap_key in scoped_optional_caps_map[_c]
                            if not (_has_sm or _has_so):
                                continue
                            cfg_scoped_allowed_plugins[_c].add(cname)
                            # Keep optional if scoped-optional-only, explicitly optional in _c, or missing from disk
                            if _has_sm and cname in pindex["plugins"] and cname not in cfg_scoped_opt_only_plugins[_c]:
                                cfg_scoped_mand_plugins[_c].add(cname)
                                if not _contains_ci(scoped_cap_emit[_c]["EnablePlugins"], cname):
                                    scoped_cap_emit[_c]["EnablePlugins"].append(cname)
                            else:
                                cfg_scoped_opt_only_plugins[_c].add(cname)
                                if not _contains_ci(scoped_cap_emit[_c]["OptionalPlugins"], cname):
                                    scoped_cap_emit[_c]["OptionalPlugins"].append(cname)
                    return
                if is_cap_mand_all and cname in config_scoped_only_plugins_canon:
                    _remove_ci(plist, cname)
                    for _c in _ALL_UBT_CONFIGS:
                        cfg_scoped_allowed_plugins[_c].add(cname)
                        if cname not in cfg_scoped_opt_only_plugins[_c]:
                            cfg_scoped_mand_plugins[_c].add(cname)
                            if not _contains_ci(scoped_cap_emit[_c]["EnablePlugins"], cname):
                                scoped_cap_emit[_c]["EnablePlugins"].append(cname)
                    return
                # 2. Optional-only or missing plugins: preserve optionality in root OptionalPlugins, never root EnablePlugins!
                # If any specific config ALSO has mandatory evidence for this capability, promote it strictly in that config!
                keep_optional = (
                    cname in optional_only_plugins_canon
                    or cname not in pindex["plugins"]
                    or (cap_key is not None and cap_key not in mandatory_evidence_caps_set and cname not in required_plugins_canon)
                )
                if keep_optional:
                    _remove_ci(plist, cname)
                    if not _contains_ci(cap_routed_optional_plugins, cname):
                        cap_routed_optional_plugins.append(cname)
                    if cap_key is not None and cname in pindex["plugins"]:
                        for _c in _ALL_UBT_CONFIGS:
                            if cap_key in scoped_mandatory_caps_map[_c] and cname not in cfg_scoped_opt_only_plugins[_c]:
                                cfg_scoped_allowed_plugins[_c].add(cname)
                                cfg_scoped_mand_plugins[_c].add(cname)
                                if not _contains_ci(scoped_cap_emit[_c]["EnablePlugins"], cname):
                                    scoped_cap_emit[_c]["EnablePlugins"].append(cname)
                    return
                if cap_key is not None and cap_key in mandatory_evidence_caps_set and cname in pindex["plugins"]:
                    cap_promoted_root_plugins.add(cname)
                if not _contains_ci(plist, cname):
                    plist.append(cname)
            elif not want:
                _remove_ci(plist, cname)

        ensure_plugin("ACLPlugin", en["SKINNING"], cap_key="SKINNING")
        ensure_plugin("Niagara", en["NIAGARA_VFX"], cap_key="NIAGARA_VFX")
        ensure_plugin("ChaosCloth", en["SECONDARY_MOTION"], cap_key="SECONDARY_MOTION")
        # Note: UnrealEmbed is a core Engine Runtime module (Engine/Source/Runtime/UnrealEmbed),
        # NOT a .uplugin — never add it to EnablePlugins or UBT will fail with "Unable to find plugin 'UnrealEmbed'".
        ensure_plugin("OnlineSubsystem", en["NETWORKING"], cap_key="NETWORKING")
        ensure_plugin("OnlineSubsystemUtils", en["NETWORKING"], cap_key="NETWORKING")
        ensure_plugin("AndroidMedia", en["MEDIA"], add_if_missing=(plat == "Android"), cap_key="MEDIA")
        ensure_plugin("AndroidMoviePlayer", en["MEDIA"], add_if_missing=(plat == "Android"), cap_key="MEDIA")
        ensure_plugin("AvfMedia", en["MEDIA"], add_if_missing=(plat in ("IOS", "Mac")), cap_key="MEDIA")
        ensure_plugin("AppleMoviePlayer", en["MEDIA"], add_if_missing=(plat in ("IOS", "Mac")), cap_key="MEDIA")
        ensure_plugin("WmfMedia", en["MEDIA"], add_if_missing=(plat == "Win64"), cap_key="MEDIA")
        if en["VR_XR"] and ("VR_XR" in cfg.get("ForceInclude", []) or base_name == "MetaQuest3") and "OpenXR" in pindex["plugins"]:
            ensure_plugin("OpenXR", True, cap_key="VR_XR")
        if not hints.get("hasStateTree", True):
            _remove_ci(plist, "GameplayStateTree")
        # Preserve EVERY Engine/Project plugin proven required by /Script/<Mod>, Build.cs, INI, ForceIncludePlugins,
        # or transitive .uplugin deps — while strictly honoring ForceStrip & blocked_auto_plugins!
        for raw_req in analysis.get("requiredPlugins", []):
            req_pl = _canon_pl(raw_req)
            if req_pl in force_stripped_plugins:
                continue
            if req_pl in blocked_auto_plugins and req_pl not in force_include_plugins_canon:
                if req_pl not in skipped_plugins:
                    skipped_plugins.append(req_pl)
                continue
            if not _contains_ci(plist, req_pl):
                plist.append(req_pl)
        for fp in force_stripped_plugins:
            _remove_ci(plist, fp)
        for bp in blocked_auto_plugins:
            if bp not in force_include_plugins_canon:
                _remove_ci(plist, bp)
        # Never leave explicitly Optional, config-scoped, or .uproject-excluded plugins inherited in root mandatory EnablePlugins
        # (while preserving mandatory capability promotions emitted above, e.g. Niagara/ACLPlugin/ChaosCloth/OnlineSubsystem)!
        for op in (optional_only_plugins_canon | uproject_opt_demoted_canon) - cap_promoted_root_plugins:
            _remove_ci(plist, op)
        for sp in (config_scoped_only_plugins_canon | cap_routed_scoped_only_plugins | excluded_project_plugins_canon | uproject_disabled_scoped_canon) - cap_promoted_root_plugins:
            _remove_ci(plist, sp)

    def _prune_plugin_array(sec: dict, field_name: str, *, is_root_section: bool = False, cfg_name: Optional[str] = None):
        if not isinstance(sec, dict) or not isinstance(sec.get(field_name), list):
            return
        p_plugins = _canonicalize_list(sec[field_name])
        _indep_required_here = (
            required_plugins_canon
            | optional_only_plugins_canon
            | (cfg_scoped_allowed_plugins.get(cfg_name, set()) if cfg_name is not None else set())
        )
        for mp in ("AndroidMedia", "AndroidMoviePlayer", "AvfMedia", "AppleMoviePlayer", "WmfMedia"):
            if not en["MEDIA"] and mp not in _indep_required_here:
                _remove_ci(p_plugins, mp)
        if not en["NIAGARA_VFX"] and "Niagara" not in _indep_required_here:
            _remove_ci(p_plugins, "Niagara")
        if not en["SKINNING"] and "ACLPlugin" not in _indep_required_here:
            _remove_ci(p_plugins, "ACLPlugin")
        if not en["SECONDARY_MOTION"] and "ChaosCloth" not in _indep_required_here:
            _remove_ci(p_plugins, "ChaosCloth")
        if not en["NETWORKING"]:
            if "OnlineSubsystem" not in _indep_required_here:
                _remove_ci(p_plugins, "OnlineSubsystem")
            if "OnlineSubsystemUtils" not in _indep_required_here:
                _remove_ci(p_plugins, "OnlineSubsystemUtils")
        if not hints.get("hasStateTree", True) and "GameplayStateTree" not in _indep_required_here:
            _remove_ci(p_plugins, "GameplayStateTree")
        _mand_here_all = (cfg_scoped_mand_plugins.get(cfg_name, set()) if cfg_name is not None else set()) | cap_promoted_root_plugins
        for fp in force_stripped_plugins | excluded_project_plugins_canon:
            _remove_ci(p_plugins, fp)
        for dp_sc in uproject_disabled_scoped_canon:
            if dp_sc not in _mand_here_all:
                _remove_ci(p_plugins, dp_sc)
        for bp in blocked_auto_plugins:
            if bp not in force_include_plugins_canon:
                _remove_ci(p_plugins, bp)
        if field_name == "EnablePlugins":
            _mand_here = _mand_here_all
            for op in optional_only_plugins_canon | uproject_opt_demoted_canon:
                if op not in _mand_here:
                    _remove_ci(p_plugins, op)
            for op in cap_routed_optional_plugins:
                if op not in _mand_here:
                    _remove_ci(p_plugins, op)
            if cfg_name is not None:
                for op in cfg_scoped_opt_only_plugins.get(cfg_name, ()):
                    if op not in _mand_here:
                        _remove_ci(p_plugins, op)
        if is_root_section:
            for sp in config_scoped_only_plugins_canon | cap_routed_scoped_only_plugins:
                _remove_ci(p_plugins, sp)
        elif cfg_name is not None:
            _allowed_here = cfg_scoped_allowed_plugins.get(cfg_name, set())
            for sp in config_scoped_only_plugins_canon | cap_routed_scoped_only_plugins:
                if sp not in _allowed_here:
                    _remove_ci(p_plugins, sp)
        sec[field_name] = p_plugins

    def _prune_secondary_plugin_list(sec: dict, *, is_root_section: bool = False, cfg_name: Optional[str] = None):
        _prune_plugin_array(sec, "EnablePlugins", is_root_section=is_root_section, cfg_name=cfg_name)
        _prune_plugin_array(sec, "OptionalPlugins", is_root_section=is_root_section, cfg_name=cfg_name)

    # Merge root EnablePlugins, OptionalPlugins & per-platform/per-config plugin lists across ALL 5 UBT configurations cleanly!
    _all_cfg_secs = ("Debug", "DebugGame", "Development", "Test", "Shipping")
    root_plugins = list(profile.get("EnablePlugins", ["EnhancedInput"]))
    mutate_plugin_list(root_plugins)
    profile["EnablePlugins"] = root_plugins
    _prune_plugin_array(profile, "OptionalPlugins", is_root_section=True)
    # Preserve optional .uproject/.uplugin refs strictly in OptionalPlugins (never promoting to EnablePlugins or leaking scoped plugins!)
    opt_from_analysis = list(analysis.get("optionalPlugins", [])) + cap_routed_optional_plugins
    if opt_from_analysis:
        opt_list = _canonicalize_list(list(profile.get("OptionalPlugins", [])))
        for raw_opt in opt_from_analysis:
            opt_pl = _canon_pl(raw_opt)
            if opt_pl in force_stripped_plugins or opt_pl in config_scoped_only_plugins_canon or opt_pl in cap_routed_scoped_only_plugins:
                continue
            if opt_pl in blocked_auto_plugins and opt_pl not in force_include_plugins_canon:
                continue
            if not _contains_ci(root_plugins, opt_pl) and not _contains_ci(opt_list, opt_pl):
                opt_list.append(opt_pl)
        profile["OptionalPlugins"] = opt_list
    # Emit config-scoped plugin references AND scoped capability companion plugins ONLY into their allowed configs!
    for _cfg_sec in _all_cfg_secs:
        _scoped_entry = cfg_scoped_map.get(_cfg_sec)
        _cap_emit_entry = scoped_cap_emit.get(_cfg_sec)
        _has_any_emit = (
            (isinstance(_scoped_entry, dict) and any(_scoped_entry.get(f) for f in ("EnablePlugins", "OptionalPlugins")))
            or (isinstance(_cap_emit_entry, dict) and any(_cap_emit_entry.get(f) for f in ("EnablePlugins", "OptionalPlugins")))
        )
        if _has_any_emit:
            _sec_dict = profile.setdefault(_cfg_sec, {})
            if isinstance(_sec_dict, dict):
                for _field in ("EnablePlugins", "OptionalPlugins"):
                    _items = list((_scoped_entry or {}).get(_field, [])) + list((_cap_emit_entry or {}).get(_field, []))
                    if _items:
                        _arr = _canonicalize_list(list(_sec_dict.get(_field, [])))
                        for _raw_sp in _items:
                            _sp = _canon_pl(_raw_sp)
                            if _sp in force_stripped_plugins:
                                continue
                            if _sp in blocked_auto_plugins and _sp not in force_include_plugins_canon:
                                continue
                            if not _contains_ci(root_plugins, _sp) and not _contains_ci(_arr, _sp):
                                _arr.append(_sp)
                        _sec_dict[_field] = _arr
        _prune_secondary_plugin_list(profile.get(_cfg_sec), cfg_name=_cfg_sec)

    if force_stripped_plugins:
        dis = _canonicalize_list(list(profile.get("DisablePlugins", [])))
        for fp in sorted(force_stripped_plugins):
            if not _contains_ci(dis, fp):
                dis.append(fp)
        profile["DisablePlugins"] = dis

    # Prune platform-section EnablePlugins/OptionalPlugins BEFORE reconciling DisablePlugins so pruned entries
    # never falsely strip DisablePlugins!
    plat_block = profile.get("Platforms", {}).get(plat)
    if isinstance(plat_block, dict):
        _prune_secondary_plugin_list(plat_block, is_root_section=True)
        for _cfg_sec in _all_cfg_secs:
            _prune_secondary_plugin_list(plat_block.get(_cfg_sec), cfg_name=_cfg_sec)

    # Reconcile inherited DisablePlugins with surviving mandatory EnablePlugins & ForceIncludePlugins across root,
    # config, platform, and platform-config layers so generated profiles never emit conflicting EnablePlugins + DisablePlugins!
    def _strip_from_disable(sec: Any, names_to_remove: Set[str]):
        if not isinstance(sec, dict) or not isinstance(sec.get("DisablePlugins"), list):
            return
        dl = _canonicalize_list(sec["DisablePlugins"])
        for nm in names_to_remove:
            _remove_ci(dl, nm)
        sec["DisablePlugins"] = dl

    def _narrow_parent_disable(parent_sec: dict, parent_mand_en: Set[str], cfg_mand_en_map: Dict[str, Set[str]]):
        if not isinstance(parent_sec.get("DisablePlugins"), list):
            return
        _p_dis = _canonicalize_list(parent_sec["DisablePlugins"])
        _kept_dis: List[str] = []
        for _dp in _p_dis:
            if _dp in parent_mand_en:
                continue
            _en_in_cfgs = [c for c in _all_cfg_secs if _dp in cfg_mand_en_map[c]]
            if _en_in_cfgs:
                for _oc in _all_cfg_secs:
                    if _oc not in _en_in_cfgs:
                        _oc_sec = parent_sec.setdefault(_oc, {})
                        if isinstance(_oc_sec, dict):
                            _oc_dis = _canonicalize_list(list(_oc_sec.get("DisablePlugins", [])))
                            if not _contains_ci(_oc_dis, _dp):
                                _oc_dis.append(_dp)
                            _oc_sec["DisablePlugins"] = _oc_dis
                continue
            _kept_dis.append(_dp)
        parent_sec["DisablePlugins"] = _kept_dis

    _root_mand_en = set(_canonicalize_list(list(profile.get("EnablePlugins", [])))) | force_include_plugins_canon
    _plat_root_mand_en = set(_canonicalize_list(list(plat_block.get("EnablePlugins", [])))) if isinstance(plat_block, dict) else set()
    _cfg_mand_en: Dict[str, Set[str]] = {}
    for _cfg_sec in _all_cfg_secs:
        _c_en = set(_root_mand_en) | set(_plat_root_mand_en)
        _cs_d = profile.get(_cfg_sec)
        if isinstance(_cs_d, dict):
            _c_en |= set(_canonicalize_list(list(_cs_d.get("EnablePlugins", []))))
        if isinstance(plat_block, dict) and isinstance(plat_block.get(_cfg_sec), dict):
            _c_en |= set(_canonicalize_list(list(plat_block[_cfg_sec].get("EnablePlugins", []))))
        _cfg_mand_en[_cfg_sec] = _c_en

    _narrow_parent_disable(profile, _root_mand_en, _cfg_mand_en)
    for _cfg_sec in _all_cfg_secs:
        _strip_from_disable(profile.get(_cfg_sec), _cfg_mand_en[_cfg_sec])
    if isinstance(plat_block, dict):
        _narrow_parent_disable(plat_block, _root_mand_en | _plat_root_mand_en, _cfg_mand_en)
        for _cfg_sec in _all_cfg_secs:
            _strip_from_disable(plat_block.get(_cfg_sec), _cfg_mand_en[_cfg_sec])

    # Remove redundant OptionalPlugins entries wherever the same plugin is already mandatorily enabled
    def _strip_from_optional(sec: Any, names_to_remove: Set[str]):
        if not isinstance(sec, dict) or not isinstance(sec.get("OptionalPlugins"), list):
            return
        ol = _canonicalize_list(sec["OptionalPlugins"])
        for nm in names_to_remove:
            _remove_ci(ol, nm)
        sec["OptionalPlugins"] = ol

    _strip_from_optional(profile, _root_mand_en)
    for _cfg_sec in _all_cfg_secs:
        _strip_from_optional(profile.get(_cfg_sec), _cfg_mand_en[_cfg_sec])
    if isinstance(plat_block, dict):
        _strip_from_optional(plat_block, _root_mand_en | _plat_root_mand_en)
        for _cfg_sec in _all_cfg_secs:
            _strip_from_optional(plat_block.get(_cfg_sec), _cfg_mand_en[_cfg_sec])

    if skipped_plugins:
        analysis["skippedPlugins"] = sorted(skipped_plugins)

    active_list = [k for k, v in en.items() if v]
    lib_tag = ", library=true" if build_as_library else ""
    try:
        base_src_tag = "project" if base_path.resolve().is_relative_to(proj_dir.resolve()) else "engine"
    except ValueError:
        base_src_tag = "engine"
    active_cfg_path = resolve_active_config_path(proj_dir)
    cfg_tag = active_cfg_path.name if active_cfg_path is not None else "none"
    root_flags = "".join(
        tok for tok, dpath in (
            ("S", proj_dir / "Source"),
            ("C", proj_dir / "Content"),
            ("P", proj_dir / "Plugins"),
            ("L", proj_dir / "Platforms"),
            ("I", proj_dir / "Intermediate" / "Source"),
        )
        if dpath.is_dir()
    ) or "none"
    profile["Description"] = (
        f"AUTO-GENERATED by ue59_auto_trim.py for {analysis['project']} "
        f"(platform={plat}, mode={analysis['mode']}, tier={analysis['recommendedTier']}, "
        f"base={base_name}, baseSrc={base_src_tag}, cfg={cfg_tag}, roots={root_flags}{lib_tag}). "
        f"Active capabilities: {', '.join(active_list) if active_list else 'MinimalStatic'}"
    )
    forced_in = set(cfg.get("ForceInclude", []))
    forced_out = set(cfg.get("ForceStrip", []))
    def _has_plugin_anywhere(plugin_name: str) -> bool:
        _is_installed = _canon_pl(plugin_name) in pindex["plugins"]
        _sections_to_chk: List[Any] = [profile] + [profile.get(_cs) for _cs in _all_cfg_secs]
        if isinstance(plat_block, dict):
            _sections_to_chk.append(plat_block)
            _sections_to_chk.extend(plat_block.get(_cs) for _cs in _all_cfg_secs)
        for _sd in _sections_to_chk:
            if not isinstance(_sd, dict):
                continue
            if _contains_ci(_sd.get("EnablePlugins", []), plugin_name):
                return True
            if _is_installed and _contains_ci(_sd.get("OptionalPlugins", []), plugin_name):
                return True
        return False

    commonui_enabled = _has_plugin_anywhere("CommonUI")
    profile["bCompileNetworking"] = bool(en["NETWORKING"])
    profile["bCompileIris"] = bool(en["NETWORKING"])
    profile["bCompileAudio"] = bool(en["AUDIO"])
    profile["bCompileAudioMixer"] = bool(en["AUDIO"])
    profile["bCompileSequencer"] = bool(en["SEQUENCER"])
    profile["bCompileCinematicCamera"] = False if "CINEMATIC_CAMERA" in forced_out else bool(en["CINEMATIC_CAMERA"] or en["SEQUENCER"])
    profile["bCompileAnimGraphRuntime"] = bool(en["ANIM_GRAPH_RUNTIME"])
    profile["bCompileLandscape"] = bool(en["LANDSCAPE"])
    profile["bCompileTypedElements"] = bool(en["TYPED_ELEMENTS"])
    profile["bCompileVR"] = bool(en["VR_XR"])
    profile["bCompileMedia"] = bool(en["MEDIA"])
    profile["bCompileRecast"] = bool(en["NAVMESH"])
    profile["bCompileUMG"] = bool(commonui_enabled or en["SEQUENCER"] or (en["UI_UMG"] and (hints.get("usesUmgWidgets") or "UI_UMG" in forced_in)))
    profile["bCompileFreeType"] = bool(commonui_enabled or en["SEQUENCER"] or en["UI_UMG"])
    profile["bCompileHarfBuzz"] = bool((commonui_enabled or en["SEQUENCER"] or en["UI_UMG"]) and en["I18N_ICU"])
    profile["bCompileICU"] = bool(en["I18N_ICU"])
    # Opt-in ForceStrip ONLY for PNG_CODEC (runtime PNG cursors/textures) and PHYSICS_SIMULATION (physics scene & collision queries)
    profile["bCompilePNG"] = False if "PNG_CODEC" in forced_out else True
    profile["bCompilePhysicsSimulation"] = False if "PHYSICS_SIMULATION" in forced_out else True

    # Wasm: UEBuildWasm.cs derives bCompileICU strictly from WasmPlatform.bICU — strip any nested bICU overrides
    # across root, all 5 config sections, and Platforms.Wasm.<Config> before setting canonical Platforms.Wasm.WasmPlatform.bICU!
    if plat == "Wasm":
        _wasm_icu_owners: List[Any] = [profile] + [profile.get(_cs) for _cs in _all_cfg_secs]
        if isinstance(plat_block, dict):
            _wasm_icu_owners.extend(plat_block.get(_cs) for _cs in _all_cfg_secs)
        for _owner in _wasm_icu_owners:
            if isinstance(_owner, dict) and isinstance(_owner.get("WasmPlatform"), dict):
                _owner["WasmPlatform"].pop("bICU", None)
        wasm_plat = profile.setdefault("Platforms", {}).setdefault("Wasm", {}).setdefault("WasmPlatform", {})
        if isinstance(wasm_plat, dict):
            wasm_plat["bICU"] = bool(en["I18N_ICU"])

    # Mobile ES3.1 renderer: FMobileSceneRenderer handles BOTH r.Mobile.ShadingPath=0 (Forward) and =1 (Mobile Deferred).
    # Only desktop SM5/SM6 paths (Vulkan SM5, Metal Mobile SM5/SM6, Wasm desktop tier, or non-zero Dynamic GI like Lumen/SSGI)
    # require desktop FDeferredShadingSceneRenderer (bCompileMobileForwardOnlyRenderer=False).
    if plat in ("Wasm", "Android", "IOS"):
        dgi_method = hints.get("dynamicGlobalIlluminationMethod")
        dynamic_gi_enabled = bool(hints.get("dynamicGlobalIlluminationEnabled")) or (dgi_method is not None and dgi_method > 0)
        if plat == "IOS":
            requires_desktop_deferred = (
                bool(hints.get("supportsMetalMobileSM5"))
                or bool(hints.get("supportsMetalMobileSM6"))
                or dynamic_gi_enabled
            )
            # On IOS, pure METAL_ES3_1_IOS (neither Metal Mobile SM5 nor SM6, and no Dynamic GI) runs exclusively
            # through FMobileSceneRenderer, so drop FDeferredShadingSceneRenderer even when base_name == "MobileHighEnd".
            profile["bCompileMobileForwardOnlyRenderer"] = not requires_desktop_deferred
        elif plat == "Android":
            requires_desktop_deferred = bool(hints.get("supportsVulkanSM5")) or dynamic_gi_enabled
            is_forward_base = base_name in ("WebLowSpecAndroid", "AndroidLowSpec2021", "MetaQuest3")
            is_mobile_es31_ini = (hints.get("mobileShadingPath") in (0, 1))
            profile["bCompileMobileForwardOnlyRenderer"] = (
                not requires_desktop_deferred
                and (is_forward_base or (is_mobile_es31_ini and base_name != "MobileHighEnd"))
            )
        else:  # Wasm
            requires_desktop_deferred = bool(hints.get("supportsWasmDesktopTier")) or dynamic_gi_enabled
            is_forward_base = base_name in ("WebLowSpecAndroid", "AndroidLowSpec2021", "MetaQuest3")
            is_mobile_es31_ini = (hints.get("mobileShadingPath") in (0, 1))
            profile["bCompileMobileForwardOnlyRenderer"] = (
                not requires_desktop_deferred
                and (is_forward_base or (is_mobile_es31_ini and base_name != "MobileHighEnd"))
            )
        # Always keep FMobileSceneRenderer compiled on Wasm (dual WebGL2/ES31 tiers) and whenever a mobile ES3.1/GLES
        # path or bCompileMobileForwardOnlyRenderer=true is active so inherited desktop base profiles cannot fail UBT
        # validation or crash on mobile RHI fallback.
        if profile.get("bCompileMobileForwardOnlyRenderer", False) or plat == "Wasm":
            profile["bCompileMobileRenderer"] = True
        elif plat == "Android" and not bool(hints.get("supportsVulkanSM5")):
            profile["bCompileMobileRenderer"] = True
        elif plat == "IOS" and not (bool(hints.get("supportsMetalMobileSM5")) or bool(hints.get("supportsMetalMobileSM6"))):
            profile["bCompileMobileRenderer"] = True
    elif plat in ("Mac", "Linux", "Win64"):
        # Desktop SM5/SM6 selects Deferred shading (SceneUtils.h); never inherit bCompileMobileForwardOnlyRenderer=True.
        profile["bCompileMobileForwardOnlyRenderer"] = False
        # Preserve explicit desktop bCompileMobileRenderer=False from base platform override before nested stripping.
        if isinstance(plat_block, dict) and "bCompileMobileRenderer" in plat_block:
            profile["bCompileMobileRenderer"] = bool(plat_block["bCompileMobileRenderer"])

    # Opt-in desktop & post-process renderer subsystem dead-stripping across ALL 6 platforms (Wasm, Android, IOS, Mac, Win64, Linux)
    is_mobile_es31_only = bool(profile.get("bCompileMobileForwardOnlyRenderer", False))
    compile_nanite = bool(en["NANITE"]) and (not is_mobile_es31_only or "NANITE" in forced_in)
    # VSM requires Nanite (RenderUtils.cpp: DoesRuntimeSupportNanite)
    compile_vsm = bool(en["VIRTUAL_SHADOW_MAPS"]) and (compile_nanite or "VIRTUAL_SHADOW_MAPS" in forced_in) and (not is_mobile_es31_only or "VIRTUAL_SHADOW_MAPS" in forced_in)
    compile_vt = bool(en["VIRTUAL_TEXTURING"]) and (hints.get("iniVirtualTexturing") is not False or "VIRTUAL_TEXTURING" in forced_in)
    compile_hair = bool(en["HAIR_STRANDS"]) and (not is_mobile_es31_only or "HAIR_STRANDS" in forced_in)
    compile_megalights = bool(en["MEGALIGHTS"]) and (not is_mobile_es31_only or "MEGALIGHTS" in forced_in)
    compile_substrate = bool(en["SUBSTRATE"])
    compile_hetvol = bool(en["HETEROGENEOUS_VOLUMES"]) and (not is_mobile_es31_only or "HETEROGENEOUS_VOLUMES" in forced_in)
    compile_lens_flare = bool(en["LENS_FLARE"])
    compile_motion_blur = bool(en["MOTION_BLUR"]) and (not is_mobile_es31_only or "MOTION_BLUR" in forced_in)
    compile_dof = bool(en["DEPTH_OF_FIELD"])
    compile_vol_clouds = bool(en["VOLUMETRIC_CLOUDS"]) and (not is_mobile_es31_only or "VOLUMETRIC_CLOUDS" in forced_in)
    compile_vol_fog = bool(en["VOLUMETRIC_FOG"])
    compile_sky_atmo = bool(en["SKY_ATMOSPHERE"])
    compile_planar_refl = bool(en["PLANAR_REFL"])
    compile_ssr = bool(en["SSR"])
    if "NANITE" in forced_out: compile_nanite = False
    if "VIRTUAL_SHADOW_MAPS" in forced_out: compile_vsm = False
    if "VIRTUAL_TEXTURING" in forced_out: compile_vt = False
    if "HAIR_STRANDS" in forced_out: compile_hair = False
    if "MEGALIGHTS" in forced_out: compile_megalights = False
    if "SUBSTRATE" in forced_out: compile_substrate = False
    if "HETEROGENEOUS_VOLUMES" in forced_out: compile_hetvol = False
    if "LENS_FLARE" in forced_out: compile_lens_flare = False
    if "MOTION_BLUR" in forced_out: compile_motion_blur = False
    if "DEPTH_OF_FIELD" in forced_out: compile_dof = False
    if "VOLUMETRIC_CLOUDS" in forced_out: compile_vol_clouds = False
    if "VOLUMETRIC_FOG" in forced_out: compile_vol_fog = False
    if "SKY_ATMOSPHERE" in forced_out: compile_sky_atmo = False
    if "PLANAR_REFL" in forced_out: compile_planar_refl = False
    if "SSR" in forced_out: compile_ssr = False
    profile["bCompileNanite"] = compile_nanite
    profile["bCompileVirtualShadowMaps"] = compile_vsm
    profile["bCompileVirtualTexturing"] = compile_vt
    profile["bCompileHairStrands"] = compile_hair
    profile["bCompileMegaLights"] = compile_megalights
    profile["bCompileSubstrate"] = compile_substrate
    profile["bCompileHeterogeneousVolumes"] = compile_hetvol
    profile["bCompileLensFlare"] = compile_lens_flare
    profile["bCompileMotionBlur"] = compile_motion_blur
    profile["bCompileDepthOfField"] = compile_dof
    profile["bCompileVolumetricClouds"] = compile_vol_clouds
    profile["bCompileVolumetricFog"] = compile_vol_fog
    profile["bCompileSkyAtmosphere"] = compile_sky_atmo
    profile["bCompilePlanarReflections"] = compile_planar_refl
    profile["bCompileSSR"] = compile_ssr

    # Strip any inherited nested overrides of AutoTrim-managed compile switches across ALL platform/config sections
    # so TargetRules.Trim.cs (root -> Platforms.<plat> -> <Config> -> Platforms.<plat>.<Config>) can never silently
    # re-disable a required subsystem (e.g. Shipping.bCompileUMG=false overriding root bCompileUMG=true)!
    _managed_compile_keys = {
        "bCompileNetworking", "bCompileIris", "bCompileAudio", "bCompileAudioMixer",
        "bCompileSequencer", "bCompileCinematicCamera", "bCompileAnimGraphRuntime",
        "bCompileLandscape", "bCompileTypedElements", "bCompileVR", "bCompileMedia",
        "bCompileRecast", "bCompileUMG", "bCompileFreeType", "bCompileHarfBuzz",
        "bCompileICU", "bCompilePNG", "bCompilePhysicsSimulation",
        "bCompileMobileForwardOnlyRenderer", "bCompileMobileRenderer", "bCompileNanite", "bCompileVirtualShadowMaps",
        "bCompileVirtualTexturing", "bCompileHairStrands", "bCompileMegaLights",
        "bCompileSubstrate", "bCompileHeterogeneousVolumes", "bCompileLensFlare",
        "bCompileMotionBlur", "bCompileDepthOfField", "bCompileVolumetricClouds",
        "bCompileVolumetricFog", "bCompileSkyAtmosphere", "bCompilePlanarReflections",
        "bCompileSSR",
    }
    _nested_sections: List[Any] = [profile.get(c) for c in _all_cfg_secs]
    if isinstance(plat_block, dict):
        _nested_sections.append(plat_block)
        _nested_sections.extend(plat_block.get(c) for c in _all_cfg_secs)
    for _nsec in _nested_sections:
        if isinstance(_nsec, dict):
            for _mk in _managed_compile_keys:
                _nsec.pop(_mk, None)

    # Desktop (Mac / Linux / Win64) size-trim parity: preserve hot -O3 speed while shrinking cold code, lean runtime & LTO/ICF!
    if plat in ("Mac", "Linux", "Win64"):
        profile.setdefault("OptimizationLevel", "Speed")
        profile.setdefault("bIdenticalCodeFolding", True)
        gdefs = list(profile.get("GlobalDefinitions", []))
        for gd in ("UE_LEAN_RUNTIME=1", "UE_LEAN_AUDIO_DECODERS=1", "LIBSAMPLERATE_WITHOUT_SINC=1"):
            if gd not in gdefs:
                gdefs.append(gd)
        profile["GlobalDefinitions"] = gdefs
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

    # Monolithic DLL / dynamic framework library builds (e.g. iOS bBuildAsLibrary -> bShouldCompileAsDLL=true)
    # cannot disable C++ static destructors (UBT ValidateBuildOnlyOptions rejects bNoStaticDestructors on DLL targets).
    if build_as_library and plat in ("IOS", "Mac", "Linux", "Win64"):
        profile["bNoStaticDestructors"] = False

    # If AUDIO is active, remove lean-audio decoder stripping defines so full audio works cleanly!
    if en["AUDIO"]:
        audio_strip_prefixes = (
            "UE_LEAN_AUDIO_DECODERS=",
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
    "AutoTrim.bCompileAudioMixer": ("AUDIO", {"AudioMixer"}),
    "AutoTrim.bCompileNetworking": ("NETWORKING", {"OnlineSubsystem", "OnlineSubsystemUtils", "IrisCore", "ReplicationGraph"}),
    "AutoTrim.bCompileIris": ("NETWORKING", {"IrisCore"}),
    "AutoTrim.bCompileSequencer": ("SEQUENCER", {"LevelSequence", "MovieScene", "MovieSceneTracks"}),
    "AutoTrim.bCompileCinematicCamera": ("CINEMATIC_CAMERA", {"CinematicCamera"}),
    "AutoTrim.bCompileAnimGraphRuntime": ("ANIM_GRAPH_RUNTIME", {"AnimGraphRuntime"}),
    "AutoTrim.bCompileLandscape": ("LANDSCAPE", {"Landscape"}),
    "AutoTrim.bCompileTypedElements": ("TYPED_ELEMENTS", {"TypedElementFramework", "TypedElementRuntime"}),
    "AutoTrim.bCompileVR": ("VR_XR", {"HeadMountedDisplay", "XRBase", "OpenXR", "OpenXRHMD"}),
    "AutoTrim.bCompileMedia": ("MEDIA", {"MediaAssets", "Media", "MoviePlayer"}),
    "AutoTrim.bCompileRecast": ("NAVMESH", {"NavigationSystem", "AIModule"}),
    "AutoTrim.bCompileUMG": ("UI_UMG", {"UMG", "CommonUI"}),
    "AutoTrim.bCompileFreeType": ("UI_UMG", {"UMG", "CommonUI"}),
    "AutoTrim.bCompileHairStrands": ("HAIR_STRANDS", {"HairStrandsCore"}),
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


_RESTRICTED_SUBDIRS = ("NotForLicensees", "NoRedist", "LimitedAccess")
_UE_ASCII_WS = " \t\r\n\v\f"
_UBT_WS = " \t"


def _strip_ini_quotes(val: str) -> str:
    v = val.strip(_UE_ASCII_WS)
    if len(v) >= 2 and v[0] == v[-1] and v[0] in ('"', "'"):
        return v[1:-1].strip(_UE_ASCII_WS)
    return v


def _iter_ue_ini_lines(text: str) -> List[str]:
    """
    Exact mirror of Unreal FParse::LineExtended (Parse.cpp:1200-1335) with FillFileFromBuffer flags:
    SwallowDoubleSlashComments | AllowBracketedMultiline | AllowEscapedEOLMultiline | SwallowExtraEOLs.
    """
    lines: List[str] = []
    n = len(text)
    i = 0

    def _consume_linebreak(pos: int) -> int:
        if pos >= n:
            return 0
        c = text[pos]
        if c == "\n" or c == "\r":
            if pos + 1 < n and text[pos + 1] in ("\n", "\r") and text[pos + 1] != c:
                return 2
            return 1
        return 0

    while i < n:
        while i < n and text[i] in ("\r", "\n"):
            i += 1
        if i >= n:
            break
        out: List[str] = []
        in_quote = False
        ignore = False
        bracket_depth = 0
        while i < n:
            c = text[i]
            if (c == "\n" or c == "\r") and bracket_depth == 0:
                break
            if not in_quote and c == "/" and i + 1 < n and text[i + 1] == "/":
                ignore = True
            if bracket_depth > 0 and c in ("\n", "\r"):
                lb = _consume_linebreak(i)
                out.append(" ")
                i += lb
                continue
            if c == "\\" and i + 1 < n and text[i + 1] in ("\n", "\r"):
                lb = _consume_linebreak(i + 1)
                out.append(" ")
                i += 1 + lb
                continue
            if not in_quote and c == "{":
                bracket_depth += 1
                i += 1
                continue
            if not in_quote and c == "}" and bracket_depth > 0:
                bracket_depth -= 1
                i += 1
                continue
            if in_quote and not ignore and c == "\\" and i + 1 < n and text[i + 1] in ('"', "\\"):
                out.append(c)
                out.append(text[i + 1])
                i += 2
                continue
            if c == '"':
                in_quote = not in_quote
            if not ignore:
                out.append(c)
            i += 1
        while i < n and text[i] in ("\r", "\n"):
            i += 1
        lines.append("".join(out))
    return lines


def _parse_ue_quoted_value(raw_val: str) -> str:
    """
    Exact mirror of Unreal FillFileFromBuffer + ParseQuotedString (Parse.cpp:415-515):
      - Strips ASCII whitespace only (FChar::IsWhitespace) before/after outer value.
      - Preserves inner whitespace inside quotes ("True " stays "True ").
      - Keeps accumulated ProcessedValue even if closing quote is missing (FillFileFromBuffer ignores bool return).
      - Wraps octal/hex/UTF-16 escapes to 16-bit UTF16CHAR (& 0xFFFF) matching TCHAR cast in Parse.cpp.
    """
    v = raw_val.strip(_UE_ASCII_WS)
    if not v.startswith('"'):
        return v
    out: List[str] = []
    i = 1
    n = len(v)
    while i < n:
        ch = v[i]
        if ch == '"':
            break
        if ch == "\\" and i + 1 < n:
            i += 1
            esc = v[i]
            if esc == "\\":
                out.append("\\")
                i += 1
            elif esc == '"':
                out.append('"')
                i += 1
            elif esc == "'":
                out.append("'")
                i += 1
            elif esc == "n":
                out.append("\n")
                i += 1
            elif esc == "r":
                out.append("\r")
                i += 1
            elif esc == "t":
                out.append("\t")
                i += 1
            elif esc in "01234567":
                oct_digits = []
                while i < n and v[i] in "01234567" and len(oct_digits) < 3:
                    oct_digits.append(v[i])
                    i += 1
                cp = int("".join(oct_digits), 8) & 0xFFFF
                if cp != 0:
                    out.append(chr(cp))
            elif esc == "x" and i + 1 < n and v[i + 1] in "0123456789abcdefABCDEF":
                i += 1
                hex_digits = []
                while i < n and v[i] in "0123456789abcdefABCDEF":
                    hex_digits.append(v[i])
                    i += 1
                # Mirror glibc wcstol(str, nullptr, 16) clamped to signed int64 (0x7FFFFFFFFFFFFFFF) then (UTF16CHAR)(& 0xFFFF).
                hx_str = "".join(hex_digits).lstrip("0") or "0"
                if len(hx_str) > 16:
                    hx = 0x7FFFFFFFFFFFFFFF
                else:
                    hx = min(int(hx_str, 16), 0x7FFFFFFFFFFFFFFF)
                cp = hx & 0xFFFF
                if cp != 0:
                    out.append(chr(cp))
            elif esc == "u" and i + 1 < n and v[i + 1] in "0123456789abcdefABCDEF":
                i += 1
                hex_digits = []
                while i < n and v[i] in "0123456789abcdefABCDEF" and len(hex_digits) < 4:
                    hex_digits.append(v[i])
                    i += 1
                cp = int("".join(hex_digits), 16) & 0xFFFF
                if cp != 0:
                    out.append(chr(cp))
            elif esc == "U" and i + 1 < n and v[i + 1] in "0123456789abcdefABCDEF":
                i += 1
                hex_digits = []
                while i < n and v[i] in "0123456789abcdefABCDEF" and len(hex_digits) < 8:
                    hex_digits.append(v[i])
                    i += 1
                cp = int("".join(hex_digits), 16)
                if cp != 0:
                    if 0 < cp <= 0x10FFFF and not (0xD800 <= cp <= 0xDFFF):
                        out.append(chr(cp))
                    else:
                        out.append("?")
            else:
                out.append("\\")
                out.append(esc)
                i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def _ue_atoi32(val: str) -> int:
    """Exact mirror of FCString::Atoi (C-string NUL stop, ASCII digits only, 64-bit strtol clamp then signed int32 truncation)."""
    cstr = val.split("\x00", 1)[0]
    m = re.match(r"^[ \t\r\n\v\f]*([+-]?)([0-9]+)", cstr)
    if not m:
        return 0
    sign, raw_digits = m.group(1), m.group(2)
    digits = raw_digits.lstrip("0") or "0"
    if len(digits) > 20:
        num = -0x8000000000000000 if sign == "-" else 0x7FFFFFFFFFFFFFFF
    else:
        num = int(digits, 10)
        if sign == "-":
            num = -num
        if num > 0x7FFFFFFFFFFFFFFF:
            num = 0x7FFFFFFFFFFFFFFF
        elif num < -0x8000000000000000:
            num = -0x8000000000000000
    num32 = num & 0xFFFFFFFF
    return num32 - 0x100000000 if num32 >= 0x80000000 else num32


def _ue_to_bool(val: str) -> bool:
    """Exact mirror of Unreal FToBoolHelper::FromCStringWide / FCString::ToBool (NUL-terminated C-string, no inner-quote trimming)."""
    cstr = val.split("\x00", 1)[0]
    vl = cstr.lower()
    if vl in ("true", "yes", "on"):
        return True
    if vl in ("false", "no", "off"):
        return False
    return _ue_atoi32(cstr) != 0


def _ubt_try_parse_bool(val: str) -> Optional[bool]:
    """Exact mirror of UnrealBuildTool ConfigHierarchy.TryParse(string, out bool) (ConfigHierarchy.cs:517-535)."""
    if val == "1" or val.lower() == "true":
        return True
    if val == "0" or val.lower() == "false":
        return False
    return None


def _host_ue_user_config_dirs(host_plat: Optional[str] = None, for_ubt: bool = False) -> Tuple[Path, Path, Path]:
    """Returns (AppSettingsDir, UserSettingsDir, UserDir) matching FPlatformProcess (C++) or .NET Unreal.cs (UBT)."""
    hp = host_plat or {"linux": "Linux", "darwin": "Mac", "win32": "Windows"}.get(sys.platform, "Linux")
    home = Path.home()
    if hp == "Mac":
        app_settings = home / "Library" / "Application Support" / "Epic"
        user_settings = app_settings
        user_dir = home / "Documents"
    elif hp == "Windows":
        app_settings = Path(os.environ.get("PROGRAMDATA", "C:/ProgramData")) / "Epic"
        user_settings = Path(os.environ.get("LOCALAPPDATA", str(home)))
        user_dir = home / "Documents"
    else:
        xdg_cfg = os.environ.get("XDG_CONFIG_HOME", "").strip()
        if for_ubt and xdg_cfg and os.path.isabs(xdg_cfg):
            app_settings = Path(xdg_cfg) / "Epic"
        else:
            app_settings = home / ".config" / "Epic"
        user_settings = app_settings
        user_dir = home / "Documents"
    return app_settings, user_settings, user_dir


def _ue_fboolproperty_import(val: str) -> bool:
    """Exact mirror of UObject FBoolProperty::ImportText_Internal (first token: true/1/yes -> True, false/0/no -> False; rejects On/2)."""
    cstr = val.split("\x00", 1)[0].lstrip(_UE_ASCII_WS)
    tok = re.split(r"[ \t\r\n\v\f,;]+", cstr, maxsplit=1)[0].lower() if cstr else ""
    return tok in ("true", "1", "yes")


def _ubt_norm_key(key: str) -> str:
    """Mirrors .NET StringComparer.InvariantCultureIgnoreCase (ignores Unicode format/zero-width chars like U+200B)."""
    import unicodedata
    cleaned = "".join(ch for ch in key if unicodedata.category(ch) != "Cf")
    return cleaned.lower()


def _restricted_project_dirs(proj_dir: Path, for_ubt: bool = False) -> List[Tuple[str, Path, str]]:
    """
    Returns (restricted_name, restricted_project_root, opt_subdir) in exact ConfigHierarchy order:
    NotForLicensees -> NoRedist -> LimitedAccess.
      - Handles projects already under Engine/Restricted/<group>/<Rel> (ConfigContext.cpp:767-788, ConfigHierarchy.cs:1112-1123).
    """
    eng_dir = (ENGINE_ROOT / "Engine").resolve()
    p_res = proj_dir.resolve()
    under_engine = False
    rel_path: Optional[Path] = None
    rel_opt = ""

    # Check if proj_dir is already inside Engine/Restricted/<group>/<SubPath>
    in_restricted_group = False
    for grp in _RESTRICTED_SUBDIRS:
        grp_dir = (eng_dir / "Restricted" / grp).resolve()
        try:
            sub = p_res.relative_to(grp_dir)
            in_restricted_group = True
            rel_path = sub
            rel_opt = sub.as_posix() + "/"
            break
        except ValueError:
            pass

    if not in_restricted_group:
        try:
            rel_path = p_res.relative_to(eng_dir)
            under_engine = True
            rel_opt = rel_path.as_posix() + "/"
        except ValueError:
            under_engine = False

    result: List[Tuple[str, Path, str]] = []
    for rname in _RESTRICTED_SUBDIRS:
        if in_restricted_group or under_engine:
            assert rel_path is not None
            rroot = (ENGINE_ROOT / "Engine" / "Restricted" / rname) if for_ubt else (ENGINE_ROOT / "Engine" / "Restricted" / rname / rel_path)
            opt_subdir = rel_opt
        else:
            rroot = proj_dir / "Restricted" / rname
            opt_subdir = ""
        result.append((rname, rroot, opt_subdir))
    return result


def _resolve_ini_platform_chain(plat: str, proj_dir: Optional[Path] = None) -> List[str]:
    """
    Resolves DataDrivenPlatformInfo.ini IniParent chains (oldest ancestor first), matching
    DataDrivenPlatformInfoRegistry.cpp:43-76:
      - Engine/Config/<cur>/DataDrivenPlatformInfo.ini
      - Engine/Platforms/<cur>/Config/DataDrivenPlatformInfo.ini
      - Project/Platforms/<cur>/Config/DataDrivenPlatformInfo.ini ONLY when Project/Config/<cur>/ directory exists
        (matching FindFiles(ProjectPlatformDirs, ProjectConfigDir/*, dirs=true) at lines 64-68).
    """
    ini_plat = "Windows" if plat == "Win64" else plat
    chain: List[str] = []
    seen: Set[str] = set()
    cur: Optional[str] = ini_plat
    while cur and cur.lower() not in seen:
        seen.add(cur.lower())
        chain.append(cur)
        parent: Optional[str] = None
        ddpi_candidates: List[Path] = [
            ENGINE_ROOT / "Engine" / "Config" / cur / "DataDrivenPlatformInfo.ini",
            ENGINE_ROOT / "Engine" / "Platforms" / cur / "Config" / "DataDrivenPlatformInfo.ini",
        ]
        if proj_dir is not None and (proj_dir / "Config" / cur).is_dir():
            ddpi_candidates.append(proj_dir / "Platforms" / cur / "Config" / "DataDrivenPlatformInfo.ini")
        for ddpi in ddpi_candidates:
            if not ddpi.is_file():
                continue
            ddpi_sec = _load_ue_ini_sections([(ddpi, "raw")], {"datadrivenplatforminfo"}).get("datadrivenplatforminfo", {})
            if "iniparent" in ddpi_sec and ddpi_sec["iniparent"]:
                parent = ddpi_sec["iniparent"][-1] or None
        cur = parent
    chain.reverse()
    return chain


def _build_ubt_ini_layer_chain(
    proj_dir: Path,
    plat: str,
    ini_type: str,
    custom_config: Optional[str] = None,
    host_plat: Optional[str] = None,
) -> List[Path]:
    """
    Exact mirror of C# UnrealBuildTool ConfigHierarchy.EnumerateConfigFileLocations (ConfigHierarchy.cs:991-1282):
      - Expands Base.ini and Project/Config/User<Type>.ini across Restricted (NFL->NR->LA)
      - Includes both 'Unreal Engine' and 'UnrealEngine' AppSettings/UserSettings/UserDir paths
      - Excludes PluginOverride<Type>.ini
      - Includes Saved/Config/<Plat>/<Type>.ini (EnumerateGeneratedConfigFileLocations).
    """
    # UBT DataDrivenPlatformInfo.cs:91 reads Engine DDPI only (never Project DDPI)
    plat_chain = _resolve_ini_platform_chain(plat, proj_dir=None)
    ini_plat = plat_chain[-1]
    eng_restricted = [ENGINE_ROOT / "Engine" / "Restricted" / r for r in _RESTRICTED_SUBDIRS]
    proj_restricted = _restricted_project_dirs(proj_dir, for_ubt=True)

    layers: List[Path] = []

    def _expand_engine_plat(filename_fn):
        for p in plat_chain:
            layers.append(ENGINE_ROOT / "Engine" / "Config" / p / filename_fn(p))
        for rd in eng_restricted:
            for p in plat_chain:
                layers.append(rd / "Config" / p / filename_fn(p))
        for p in plat_chain:
            layers.append(ENGINE_ROOT / "Engine" / "Platforms" / p / "Config" / filename_fn(p))
        for rd in eng_restricted:
            for p in plat_chain:
                layers.append(rd / "Platforms" / p / "Config" / filename_fn(p))

    def _expand_project_plat(rel_fn):
        for p in plat_chain:
            layers.append(proj_dir / "Config" / p / rel_fn(p))
        for _rname, rroot, _opt in proj_restricted:
            for p in plat_chain:
                layers.append(rroot / "Config" / p / rel_fn(p))
        for p in plat_chain:
            layers.append(proj_dir / "Platforms" / p / "Config" / rel_fn(p))
        for _rname, rroot, opt_subdir in proj_restricted:
            for p in plat_chain:
                if opt_subdir:
                    layers.append(rroot / "Platforms" / p / opt_subdir.rstrip("/") / "Config" / rel_fn(p))
                else:
                    layers.append(rroot / "Platforms" / p / "Config" / rel_fn(p))

    # 1. Base.ini (UBT expands {ENGINE} across Restricted too per ConfigHierarchy.cs:1200)
    layers.append(ENGINE_ROOT / "Engine" / "Config" / "Base.ini")
    for rd in eng_restricted:
        layers.append(rd / "Config" / "Base.ini")

    # 2. Base<Type>.ini
    layers.append(ENGINE_ROOT / "Engine" / "Config" / f"Base{ini_type}.ini")
    for rd in eng_restricted:
        layers.append(rd / "Config" / f"Base{ini_type}.ini")

    # 3. BasePlatform
    _expand_engine_plat(lambda p: f"Base{p}{ini_type}.ini")

    # 4. ProjectDefault
    layers.append(proj_dir / "Config" / f"Default{ini_type}.ini")
    for _rname, rroot, _opt in proj_restricted:
        layers.append(rroot / "Config" / f"Default{ini_type}.ini")

    # 5. ProjectGenerated
    layers.append(proj_dir / "Config" / f"Generated{ini_type}.ini")
    for _rname, rroot, _opt in proj_restricted:
        layers.append(rroot / "Config" / f"Generated{ini_type}.ini")

    # 6. CustomConfig
    if custom_config:
        layers.append(proj_dir / "Config" / "Custom" / custom_config / f"Default{ini_type}.ini")
        for _rname, rroot, _opt in proj_restricted:
            layers.append(rroot / "Config" / "Custom" / custom_config / f"Default{ini_type}.ini")

    # 7-10. Platform layers
    _expand_engine_plat(lambda p: f"{p}{ini_type}.ini")
    _expand_project_plat(lambda p: f"{p}{ini_type}.ini")
    _expand_project_plat(lambda p: f"Generated{p}{ini_type}.ini")
    if custom_config:
        _expand_project_plat(lambda p: Path("Custom") / custom_config / f"{p}{ini_type}.ini")

    # 11-13. AppSettings, UserSettings, UserDir (both 'Unreal Engine' and 'UnrealEngine' per ConfigHierarchy.cs:1014-1021)
    app_settings, user_settings, user_dir = _host_ue_user_config_dirs(host_plat, for_ubt=True)
    layers.append(app_settings / "Unreal Engine" / "Engine" / "Config" / f"System{ini_type}.ini")
    layers.append(app_settings / "UnrealEngine" / "Engine" / "Config" / f"System{ini_type}.ini")
    layers.append(user_settings / "Unreal Engine" / "Engine" / "Config" / f"User{ini_type}.ini")
    layers.append(user_settings / "UnrealEngine" / "Engine" / "Config" / f"User{ini_type}.ini")
    layers.append(user_dir / "Unreal Engine" / "Engine" / "Config" / f"User{ini_type}.ini")
    layers.append(user_dir / "UnrealEngine" / "Engine" / "Config" / f"User{ini_type}.ini")

    # 14. Project/Config/User<Type>.ini (UBT expands {PROJECT} across Restricted per ConfigHierarchy.cs:1200)
    layers.append(proj_dir / "Config" / f"User{ini_type}.ini")
    for _rname, rroot, _opt in proj_restricted:
        layers.append(rroot / "Config" / f"User{ini_type}.ini")

    # 15. Generated / Saved config file (ConfigHierarchy.cs:1255-1281)
    layers.append(proj_dir / "Saved" / "Config" / ini_plat / f"{ini_type}.ini")
    return layers


def _build_ini_layer_chain(
    proj_dir: Path,
    plat: str,
    ini_type: str,
    save_plat: Optional[str] = None,
    include_saved: bool = True,
    custom_config: Optional[str] = None,
    host_plat: Optional[str] = None,
    include_plugin_overrides: bool = True,
) -> List[Tuple[Path, str]]:
    """
    Exact Unreal Engine C++ ConfigHierarchy.h (GConfigLayers x GConfigExpansions) + ConfigContext.cpp precedence:
      - Layer 0 AbsoluteBase (Engine/Config/Base.ini): mode='raw' (bHandleSymbolCommands=False, ConfigContext.cpp:1137)
      - Restricted order: NotForLicensees -> NoRedist -> LimitedAccess
      - Expansions (Standard -> Restricted -> PlatformExtension -> RestrictedPlatformExtension)
        loop OUTSIDE the IniParentChain platform loop (ConfigContext.cpp:946-991)
      - Includes CustomConfig (when active via --custom-config / UE_CUSTOM_CONFIG), AppSettingsDir,
        UserSettingsDir, UserDir, GameDirUser, dynamic ProjectPluginOverrides (mode='dynamic')
      - Saved layer tagged mode='saved' (bHandleSymbolCommands=False, bIsSavedConfigFile=True,
        honoring [CurrentIniVersion] Version/Preserve per ConfigContext.cpp:1303-1365).
    """
    plat_chain = _resolve_ini_platform_chain(plat, proj_dir)
    eff_save_plat = save_plat or plat_chain[-1]
    eng_restricted = [ENGINE_ROOT / "Engine" / "Restricted" / r for r in _RESTRICTED_SUBDIRS]
    proj_restricted = _restricted_project_dirs(proj_dir)

    layers: List[Tuple[Path, str]] = []

    def _add(p: Path, mode: str = "static"):
        layers.append((p, mode))

    def _expand_engine_plat(filename_fn):
        for p in plat_chain:
            _add(ENGINE_ROOT / "Engine" / "Config" / p / filename_fn(p))
        for rd in eng_restricted:
            for p in plat_chain:
                _add(rd / "Config" / p / filename_fn(p))
        for p in plat_chain:
            _add(ENGINE_ROOT / "Engine" / "Platforms" / p / "Config" / filename_fn(p))
        for rd in eng_restricted:
            for p in plat_chain:
                _add(rd / "Platforms" / p / "Config" / filename_fn(p))

    def _expand_project_plat(rel_fn):
        for p in plat_chain:
            _add(proj_dir / "Config" / p / rel_fn(p))
        for _rname, rroot, _opt in proj_restricted:
            for p in plat_chain:
                _add(rroot / "Config" / p / rel_fn(p))
        for p in plat_chain:
            _add(proj_dir / "Platforms" / p / "Config" / rel_fn(p))
        for rname, rroot, opt_subdir in proj_restricted:
            for p in plat_chain:
                if opt_subdir and rname in ("NoRedist", "LimitedAccess"):
                    _add(rroot / "Platforms" / p / opt_subdir.rstrip("/") / "Config" / rel_fn(p))
                else:
                    _add(rroot / "Platforms" / p / "Config" / rel_fn(p))

    # 1. AbsoluteBase (NoExpand, bHandleSymbolCommands=False per ConfigContext.cpp:1137)
    _add(ENGINE_ROOT / "Engine" / "Config" / "Base.ini", mode="raw")

    # 2. Base (Standard -> Restricted)
    _add(ENGINE_ROOT / "Engine" / "Config" / f"Base{ini_type}.ini")
    for rd in eng_restricted:
        _add(rd / "Config" / f"Base{ini_type}.ini")

    # 3. BasePlatform
    _expand_engine_plat(lambda p: f"Base{p}{ini_type}.ini")

    # 4. ProjectDefault (Standard -> Restricted)
    _add(proj_dir / "Config" / f"Default{ini_type}.ini")
    for _rname, rroot, _opt in proj_restricted:
        _add(rroot / "Config" / f"Default{ini_type}.ini")

    # 5. ProjectGenerated (Standard -> Restricted)
    _add(proj_dir / "Config" / f"Generated{ini_type}.ini")
    for _rname, rroot, _opt in proj_restricted:
        _add(rroot / "Config" / f"Generated{ini_type}.ini")

    # 6. CustomConfig (Standard -> Restricted; only when active)
    if custom_config:
        _add(proj_dir / "Config" / "Custom" / custom_config / f"Default{ini_type}.ini")
        for _rname, rroot, _opt in proj_restricted:
            _add(rroot / "Config" / "Custom" / custom_config / f"Default{ini_type}.ini")

    # 7. EnginePlatform
    _expand_engine_plat(lambda p: f"{p}{ini_type}.ini")

    # 8. ProjectPlatform
    _expand_project_plat(lambda p: f"{p}{ini_type}.ini")

    # 9. ProjectPlatformGenerated
    _expand_project_plat(lambda p: f"Generated{p}{ini_type}.ini")

    # 10. CustomConfigPlatform (only when active)
    if custom_config:
        _expand_project_plat(lambda p: Path("Custom") / custom_config / f"{p}{ini_type}.ini")

    # 11-13. AppSettingsDir, UserSettingsDir, UserDir (NoExpand, ConfigHierarchy.h:41-46)
    app_settings, user_settings, user_dir = _host_ue_user_config_dirs(host_plat)
    _add(app_settings / "Unreal Engine" / "Engine" / "Config" / f"System{ini_type}.ini")
    _add(user_settings / "Unreal Engine" / "Engine" / "Config" / f"User{ini_type}.ini")
    _add(user_dir / "Unreal Engine" / "Engine" / "Config" / f"User{ini_type}.ini")

    # 14. GameDirUser (NoExpand)
    _add(proj_dir / "Config" / f"User{ini_type}.ini")

    # 15. ProjectPluginOverrides dynamic layer (ConfigContext.cpp:1229-1231 — only when ExistingFile == nullptr)
    if include_plugin_overrides:
        _add(proj_dir / "Config" / f"PluginOverride{ini_type}.ini", mode="dynamic")

    # 16. Saved config file (bHandleSymbolCommands=False, bIsSavedConfigFile=True)
    if include_saved:
        _add(proj_dir / "Saved" / "Config" / eff_save_plat / f"{ini_type}.ini", mode="saved")
    return layers


def _load_ubt_ini_sections(
    layers: List[Path],
    target_sections: Set[str],
) -> Dict[str, Dict[str, List[str]]]:
    """
    Exact mirror of C# UnrealBuildTool ConfigFile.cs:250-470 + ConfigHierarchySection (ConfigHierarchy.cs:60-172):
      - Line splitting matches C# StreamReader.ReadLine() ONLY ('\\r\\n', '\\n', '\\r' — never '\\v', '\\f', '\\u2028').
      - Whitespace is ONLY space/tab (' ', '\\t').
      - Comments are full-line ';' or '//' only (NO inline '//' comment stripping).
      - Trailing '\\' concatenates the next line directly.
      - Commands: '+' (Add), '-' (RemoveKeyValue case-insensitive RemoveAll), '!' (RemoveKey), default Set (clears list).
      - Strips a single matching outer '"' pair only (no escape decoding).
      - TryGetValue returns vals[0] (first entry).
    """
    sections: Dict[str, Dict[str, List[str]]] = {}
    for ini_path in layers:
        if not ini_path.is_file():
            continue
        raw_lines = re.split(r"\r\n|\n|\r", _read_ubt_ini_text(ini_path))
        cur_sec = ""
        idx = 0
        total = len(raw_lines)
        while idx < total:
            line = raw_lines[idx]
            idx += 1
            start_idx = 0
            while start_idx < len(line) and line[start_idx] in _UBT_WS:
                start_idx += 1
            if start_idx >= len(line):
                continue
            end_idx = len(line)
            while end_idx > start_idx:
                if line[end_idx - 1] == "\\":
                    if idx >= total:
                        break
                    line = line + raw_lines[idx]
                    idx += 1
                    end_idx = len(line)
                    continue
                if line[end_idx - 1] not in _UBT_WS:
                    break
                end_idx -= 1
            if line[start_idx] == ";" or (line[start_idx] == "/" and start_idx + 1 < len(line) and line[start_idx + 1] == "/"):
                continue
            if line[start_idx] == "[":
                if line[end_idx - 1] == "]":
                    cur_sec = line[start_idx + 1 : end_idx - 1].lower()
                else:
                    cur_sec = ""
                continue
            if cur_sec not in target_sections:
                continue
            eq_idx = line.find("=", start_idx, end_idx)
            if eq_idx == -1 and line[start_idx] != "!":
                continue
            key_start = start_idx
            action = "set"
            ch0 = line[key_start]
            if ch0 in ("+", "-", "!"):
                action = "add" if ch0 == "+" else ("remove_key" if ch0 == "!" else "remove_val")
                key_start += 1
                while key_start < end_idx and line[key_start] in _UBT_WS:
                    key_start += 1
            sec_dict = sections.setdefault(cur_sec, {})
            if action == "remove_key" and eq_idx == -1:
                # ConfigFile.cs:413 uses C# string.Trim() + InvariantCultureIgnoreCase (ignores U+200B format chars)
                key = _ubt_norm_key(line[key_start:end_idx].strip())
                if key:
                    sec_dict.pop(key, None)
                continue
            key_end = eq_idx
            while key_end > key_start and line[key_end - 1] in _UBT_WS:
                key_end -= 1
            if key_start == eq_idx:
                continue
            val_start = eq_idx + 1
            while val_start < end_idx and line[val_start] in _UBT_WS:
                val_start += 1
            val_end = end_idx
            if val_end >= val_start + 2 and line[val_start] == '"' and line[val_end - 1] == '"':
                val_start += 1
                val_end -= 1
            key = _ubt_norm_key(line[key_start:key_end])
            val = line[val_start:val_end]
            if action == "remove_key":
                sec_dict.pop(key, None)
            elif action == "set":
                sec_dict[key] = [val]
            elif action == "add":
                sec_dict.setdefault(key, []).append(val)
            elif action == "remove_val":
                vals = sec_dict.get(key)
                if vals:
                    vl = val.lower()
                    vals[:] = [x for x in vals if x.lower() != vl]
                    if not vals:
                        sec_dict.pop(key, None)
    return sections


def _load_ue_ini_sections(
    layers: List[Tuple[Path, str]],
    target_sections: Set[str],
) -> Dict[str, Dict[str, List[str]]]:
    """
    Exact Unreal Engine C++ FConfigFile + FConfigSection (TMultiMap) evaluator matching ConfigCacheIni.cpp & Parse.cpp:
      - mode=='raw': bHandleSymbolCommands=False, is_saved=False (Layer 0 Base.ini, ConsoleVariables.ini, DDPI)
      - mode=='static': bHandleSymbolCommands=True, is_saved=False (static layers; contribute to CombinedStaticLayers)
      - mode=='dynamic': bHandleSymbolCommands=True, is_saved=False (PluginOverride<Type>.ini; excluded from CombinedStaticLayers
        Version check per ConfigContext.cpp:1319, INCLUDED in InMemoryFile Preserve check per ConfigContext.cpp:1350)
      - mode=='saved': bHandleSymbolCommands=False, is_saved=True (Saved/Config/<Plat>/*.ini):
        checks [CurrentIniVersion] Version against CombinedStaticLayers (absent Saved Version defaults to -1;
        present blank Saved Version='' parses via FromString to 0 per ConfigContext.cpp:1303-1315).
    """
    watch_sections = set(target_sections) | {"currentiniversion"}
    sections: Dict[str, Dict[str, List[str]]] = {}
    static_version_vals: Optional[List[str]] = None

    def _parse_single_file(ini_path: Path, handle_commands: bool) -> List[Tuple[str, str, str, str]]:
        """Returns ordered (sec, cmd, key, val) records for watched sections in one INI file."""
        records: List[Tuple[str, str, str, str]] = []
        cur_sec = ""
        for raw_ln in _iter_ue_ini_lines(_read_ue_ini_text(ini_path)):
            ln = raw_ln.rstrip(_UE_ASCII_WS)
            if not ln:
                continue
            if ln.startswith("[") and ln.endswith("]"):
                cur_sec = ln[1:-1].lower()
                continue
            if cur_sec not in watch_sections:
                continue
            if ln.startswith(";") or "=" not in ln:
                continue
            raw_key, raw_val = ln.split("=", 1)
            raw_key = raw_key.lstrip(_UE_ASCII_WS)
            if raw_key.startswith("~"):
                raw_key = raw_key[1:]
            if handle_commands:
                if raw_key and raw_key[0] in ("+", "-", ".", "!", "@", "*", "^"):
                    cmd = raw_key[0]
                    raw_key = raw_key[1:]
                else:
                    cmd = ""
            else:
                cmd = "."
            key = raw_key.rstrip(_UE_ASCII_WS).lower()
            val = _parse_ue_quoted_value(raw_val)
            records.append((cur_sec, cmd, key, val))
        return records

    for ini_path, mode in layers:
        if not ini_path.is_file():
            continue
        is_saved = (mode == "saved")
        handle_commands = mode in ("static", "dynamic")
        records = _parse_single_file(ini_path, handle_commands)

        allowed_saved_sections: Optional[Set[str]] = None
        if is_saved and static_version_vals:
            # Mirror ConfigContext.cpp:1303-1365:
            #   - SourceConfigVersionNum read from CombinedStaticLayers (excludes dynamic PluginOverride)
            #   - CurrentIniVersion defaults to -1 when Version key is absent; if Version key exists (even blank ''),
            #     TTypeFromString<int32>::FromString overwrites it with _ue_atoi32(r_val) (0 for blank)
            #   - PreservedSections read from InMemoryFile (INCLUDES dynamic PluginOverride per line 1350)
            src_ver = _ue_atoi32(static_version_vals[-1])
            saved_ver = -1
            for r_sec, _r_cmd, r_key, r_val in records:
                if r_sec == "currentiniversion" and r_key == "version":
                    saved_ver = _ue_atoi32(r_val)
            if src_ver > saved_ver:
                in_memory_preserve = sections.get("currentiniversion", {}).get("preserve", [])
                allowed_saved_sections = {p.lower() for p in in_memory_preserve}

        removed_in_saved: Dict[str, Set[str]] = {}
        for cur_sec, cmd, key, val in records:
            if is_saved and allowed_saved_sections is not None and cur_sec not in allowed_saved_sections:
                continue
            sec_dict = sections.setdefault(cur_sec, {})
            if is_saved:
                sec_removed = removed_in_saved.setdefault(cur_sec, set())
                if key not in sec_removed:
                    sec_dict.pop(key, None)
                    sec_removed.add(key)

            if cmd == "":
                vals = sec_dict.get(key)
                if vals:
                    vals[-1] = val
                else:
                    sec_dict[key] = [val]
            elif cmd == "+":
                vals = sec_dict.setdefault(key, [])
                if val not in vals:
                    vals.append(val)
            elif cmd == ".":
                sec_dict.setdefault(key, []).append(val)
            elif cmd == "-":
                vals = sec_dict.get(key)
                if vals:
                    for idx in range(len(vals) - 1, -1, -1):
                        if vals[idx] == val:
                            del vals[idx]
                            break
                    if not vals:
                        sec_dict.pop(key, None)
            elif cmd in ("!", "^"):
                sec_dict.pop(key, None)
            # '@' (ArrayOfStructKey) and '*' (POCArrayOfStructKey) are metadata-only

        # Update CombinedStaticLayers Version snapshot only for non-dynamic, non-saved layers
        if mode in ("raw", "static"):
            civ = sections.get("currentiniversion", {})
            static_version_vals = list(civ["version"]) if civ.get("version") else None

    return {k: v for k, v in sections.items() if k in target_sections}


def _check_oodle_strip_contract(
    proj_dir: Path,
    plat: str,
    compile_flags: Dict[str, bool],
    container_dirs: List[Path],
    require_existing_container_dirs: bool = False,
    custom_config: Optional[str] = None,
    skip_iostore: bool = False,
) -> List[str]:
    """
    Validates the end-to-end Oodle-stripped packaging & runtime contract matching each real UE reader:
      1. UAT/UBT packaging settings (PackageCompressionFormat, bCompressed, bUseIoStore, bShareMaterialShaderCode,
         Wasm bCompressContainers) via exact C# UnrealBuildTool ConfigHierarchy (_build_ubt_ini_layer_chain +
         _load_ubt_ini_sections, including Saved/Config/<Plat>/*.ini and restricted User*.ini, excluding PluginOverride).
      2. IoStore shader group filtering (bFilterShaderGroupCompression, FilteredShaderGroupCompressionContainers)
         via exact C++ FConfigCacheIni::LoadExternalIniFile (static C++ hierarchy without Saved).
      3. Cook-host Recast CVar (ai.nav.NavmeshUseOodleCompression) via exact C++ LoadConsoleVariablesFromINI():
         host Engine INI -> host Editor INI (with PluginOverride + [CurrentIniVersion] Saved regeneration) ->
         higher-priority Engine/Config/ConsoleVariables.ini ([Startup], [Startup_<Host>]).
      4. Fail-closed os.walk container discovery with case-insensitive .utoc/.pak matching,
         case-insensitive Oodle marker detection, and non-empty container coverage check when staging.
    """
    oodle_issues: List[str] = []
    host_plat = {"linux": "Linux", "darwin": "Mac", "win32": "Windows"}.get(sys.platform, "Linux")
    host_editor_save_plat = f"{host_plat}Editor"
    eff_custom_config = (custom_config or os.environ.get("UE_CUSTOM_CONFIG") or "").strip() or None

    # 1. UAT/UBT Packaging settings (CopyBuildToStagingDirectory.Automation.cs + WasmPlatform.Automation.cs)
    pkg_sec_name = "/script/unrealed.projectpackagingsettings"
    wasm_sec_name = "/script/wasmtargetplatform.wasmtargetsettings"
    ubt_game_sec = _load_ubt_ini_sections(
        _build_ubt_ini_layer_chain(proj_dir, plat, "Game", custom_config=eff_custom_config, host_plat=host_plat),
        {pkg_sec_name},
    ).get(pkg_sec_name, {})
    ubt_wasm_sec = _load_ubt_ini_sections(
        _build_ubt_ini_layer_chain(proj_dir, plat, "Engine", custom_config=eff_custom_config, host_plat=host_plat),
        {wasm_sec_name},
    ).get(wasm_sec_name, {})

    bcomp_parsed = _ubt_try_parse_bool(ubt_game_sec["bcompressed"][0]) if ubt_game_sec.get("bcompressed") else None
    pkg_compressed = False if bcomp_parsed is None else bcomp_parsed
    biostore_parsed = _ubt_try_parse_bool(ubt_game_sec["buseiostore"][0]) if ubt_game_sec.get("buseiostore") else None
    pkg_use_iostore = False if biostore_parsed is None else biostore_parsed
    pkg_format = ubt_game_sec["packagecompressionformat"][0] if ubt_game_sec.get("packagecompressionformat") else "Oodle"

    bwasm_parsed = _ubt_try_parse_bool(ubt_wasm_sec["bcompresscontainers"][0]) if ubt_wasm_sec.get("bcompresscontainers") else None
    wasm_compress = True if bwasm_parsed is None else bwasm_parsed

    # bShareMaterialShaderCode is evaluated on the cook-host Editor (ShaderLibraryCooking.cpp:77 -> UProjectPackagingSettings,
    # C++ FBoolProperty default is false unless set in BaseGame.ini / Game INI hierarchy).
    host_game_sec = _load_ue_ini_sections(
        _build_ini_layer_chain(proj_dir, host_plat, "Game", save_plat=host_editor_save_plat, include_saved=True, custom_config=eff_custom_config, host_plat=host_plat),
        {pkg_sec_name},
    ).get(pkg_sec_name, {})
    share_material_shader_code = _ue_fboolproperty_import(host_game_sec["bsharematerialshadercode"][-1]) if host_game_sec.get("bsharematerialshadercode") else False

    format_tokens = [_strip_ini_quotes(tok).lower() for tok in pkg_format.split(",") if _strip_ini_quotes(tok)]
    uses_oodle_format = (not format_tokens) or ("oodle" in format_tokens)
    if plat == "Wasm":
        if wasm_compress and pkg_compressed and uses_oodle_format:
            oodle_issues.append("Wasm bCompressContainers=True with Oodle format (UBT Engine/Game INI)")
    else:
        if pkg_compressed and uses_oodle_format:
            oodle_issues.append(
                f"[/Script/UnrealEd.ProjectPackagingSettings] enables bCompressed=True with Oodle in PackageCompressionFormat='{pkg_format}' "
                "(set PackageCompressionFormat=Zlib or bCompressed=False)"
            )
    if skip_iostore or not pkg_use_iostore:
        oodle_issues.append("IoStore is disabled (-skipiostore or bUseIoStore=False), which is incompatible with bStripOodleData=true")
    if not share_material_shader_code:
        oodle_issues.append("bShareMaterialShaderCode=False is incompatible with bStripOodleData=true")

    # 2. IoStore Shader Group Compression (IoStoreShaderLibraryProcessor.cpp::LoadExternalIniFile — static C++ Game INI, no Saved, no PluginOverride)
    static_ue_game_sec = _load_ue_ini_sections(
        _build_ini_layer_chain(proj_dir, plat, "Game", include_saved=False, custom_config=eff_custom_config, host_plat=host_plat, include_plugin_overrides=False),
        {pkg_sec_name},
    ).get(pkg_sec_name, {})
    filter_sg_comp = _ue_to_bool(static_ue_game_sec["bfiltershadergroupcompression"][-1]) if static_ue_game_sec.get("bfiltershadergroupcompression") else False
    filtered_sg_containers = list(static_ue_game_sec.get("filteredshadergroupcompressioncontainers", []))
    if not filter_sg_comp or any(x for x in filtered_sg_containers):
        oodle_issues.append(
            "IoStore shader group compression still uses Oodle (static Game INI; set bFilterShaderGroupCompression=True with empty "
            "FilteredShaderGroupCompressionContainers in [/Script/UnrealEd.ProjectPackagingSettings])"
        )

    # 3. Cook-host Recast CVar evaluation matching FConfigCacheIni::LoadConsoleVariablesFromINI():
    #   1. Engine INI [ConsoleVariables] (ECVF_SetBySystemSettingsIni)
    #   2. Editor INI [ConsoleVariables] (ECVF_SetBySystemSettingsIni — overrides Engine if present)
    #   3. Engine/Config/ConsoleVariables.ini [Startup] then [Startup_<Host>] (ECVF_SetByConsoleVariablesIni — highest priority)
    cvars_ini = ENGINE_ROOT / "Engine" / "Config" / "ConsoleVariables.ini"
    startup_plat_sec = f"startup_{host_plat.lower()}"
    cvars_startup_secs = _load_ue_ini_sections([(cvars_ini, "raw")], {"startup", startup_plat_sec})
    cvar_key = "ai.nav.navmeshuseoodlecompression"

    host_engine_cvars = _load_ue_ini_sections(
        _build_ini_layer_chain(proj_dir, host_plat, "Engine", save_plat=host_editor_save_plat, include_saved=True, custom_config=eff_custom_config, host_plat=host_plat),
        {"consolevariables"},
    ).get("consolevariables", {})
    host_editor_cvars = _load_ue_ini_sections(
        _build_ini_layer_chain(proj_dir, host_plat, "Editor", save_plat=host_editor_save_plat, include_saved=True, custom_config=eff_custom_config, host_plat=host_plat),
        {"consolevariables"},
    ).get("consolevariables", {})
    host_navmesh_use_oodle = True
    if host_engine_cvars.get(cvar_key):
        host_navmesh_use_oodle = _ue_to_bool(host_engine_cvars[cvar_key][-1])
    if host_editor_cvars.get(cvar_key):
        host_navmesh_use_oodle = _ue_to_bool(host_editor_cvars[cvar_key][-1])
    if cvars_startup_secs.get("startup", {}).get(cvar_key):
        host_navmesh_use_oodle = _ue_to_bool(cvars_startup_secs["startup"][cvar_key][-1])
    if cvars_startup_secs.get(startup_plat_sec, {}).get(cvar_key):
        host_navmesh_use_oodle = _ue_to_bool(cvars_startup_secs[startup_plat_sec][cvar_key][-1])
    if compile_flags.get("AutoTrim.bCompileRecast", True) and host_navmesh_use_oodle:
        oodle_issues.append(
            "Recast navmesh tile-cache compression defaults to Oodle in the host Editor cook while runtime forces Zlib under bStripOodleData=true "
            "(set ai.nav.NavmeshUseOodleCompression=0 under [ConsoleVariables] in DefaultEngine.ini / DefaultEditor.ini and rebuild any cached navmesh tiles, or disable bCompileRecast)"
        )
    if plat == "Win64":
        oodle_issues.append("Win64 DXIL shader materialization tables use Oodle; set bStripOodleData=false on Win64")

    seen_containers: Set[Path] = set()
    seen_utoc_containers = 0
    for cdir in container_dirs:
        if not cdir.exists() or not cdir.is_dir():
            if require_existing_container_dirs:
                oodle_issues.append(f"Container directory does not exist or is not a directory: {cdir}")
            continue
        try:
            # Verify top-level directory itself is readable (os.walk may skip unreadable root via onerror)
            os.listdir(cdir)
        except OSError as exc:
            oodle_issues.append(f"Failed to access container directory {cdir}: {exc}")
            continue

        def _on_walk_err(exc: OSError):
            oodle_issues.append(f"Failed to traverse container directory {exc.filename or cdir}: {exc}")

        for dirpath, _dirnames, filenames in os.walk(cdir, onerror=_on_walk_err):
            for fname in sorted(filenames):
                fl = fname.lower()
                if not (fl.endswith(".utoc") or fl.endswith(".pak")):
                    continue
                cfile = Path(dirpath) / fname
                resolved_cf = cfile.resolve()
                if resolved_cf in seen_containers:
                    continue
                seen_containers.add(resolved_cf)
                if fl.endswith(".utoc"):
                    seen_utoc_containers += 1
                try:
                    if fl.endswith(".utoc"):
                        raw_hdr = cfile.read_bytes()
                    else:
                        # Pak compression method names live in the footer (last 1 KiB)
                        with cfile.open("rb") as pf:
                            pf.seek(max(0, cfile.stat().st_size - 1024))
                            raw_hdr = pf.read(1024)
                    if b"oodle" in raw_hdr.lower():
                        oodle_issues.append(f"Container {cfile.name} references Oodle compression")
                except OSError as exc:
                    oodle_issues.append(f"Failed to inspect container {cfile} for Oodle compatibility: {exc}")

    if require_existing_container_dirs and not seen_containers and not oodle_issues:
        oodle_issues.append(
            f"No staged .utoc or .pak containers found under {', '.join(str(d) for d in container_dirs)} "
            "(fail-closed — pass the staged platform directory containing Paks)"
        )
    elif require_existing_container_dirs and seen_utoc_containers == 0 and not oodle_issues:
        oodle_issues.append(
            f"No IoStore .utoc containers found under {', '.join(str(d) for d in container_dirs)} "
            "(pak-only staging / -skipiostore is incompatible with bStripOodleData=true)"
        )

    return oodle_issues


def verify_staged_containers(
    uproject_path: Path,
    staged_dir: Path,
    receipt_path: Path,
    platform: Optional[str] = None,
    json_output: bool = False,
    custom_config: Optional[str] = None,
    skip_iostore: bool = False,
) -> int:
    """Post-stage soundness gate validating newly staged .utoc/.pak containers when AutoTrim.bStripOodleData=true."""
    uproject_path = uproject_path.resolve()
    proj_dir = uproject_path.parent
    receipt = parse_jsonc(read_text_safe(receipt_path), str(receipt_path))
    receipt_plat = platform or receipt.get("Platform") or "Wasm"
    try:
        plat = normalize_ubt_platform(str(receipt_plat))
    except SystemExit:
        plat = "Wasm"

    compile_flags: Dict[str, bool] = {}
    receipt_strip_oodle = False
    for prop in receipt.get("AdditionalProperties", []) or []:
        if not isinstance(prop, dict):
            continue
        pname = prop.get("Name")
        pval = prop.get("Value")
        if pname == "AutoTrim.bStripOodleData" and isinstance(pval, str):
            receipt_strip_oodle = pval.strip().lower() in ("true", "1")
        elif isinstance(pname, str) and pname.startswith("AutoTrim.bCompile") and isinstance(pval, str):
            compile_flags[pname] = pval.strip().lower() in ("true", "1")

    if not receipt_strip_oodle:
        if json_output:
            print(json.dumps({"status": "PASS", "platform": plat, "stripOodleData": False, "stagedDir": str(staged_dir), "issues": []}, indent=2))
        return EXIT_OK

    issues = _check_oodle_strip_contract(
        proj_dir=proj_dir,
        plat=plat,
        compile_flags=compile_flags,
        container_dirs=[staged_dir],
        require_existing_container_dirs=True,
        custom_config=custom_config,
        skip_iostore=skip_iostore,
    )
    passed = len(issues) == 0
    if json_output:
        print(json.dumps({"status": "PASS" if passed else "FAIL", "platform": plat, "stripOodleData": True, "stagedDir": str(staged_dir), "issues": issues}, indent=2))
        return EXIT_OK if passed else EXIT_SOUNDNESS_ERR
    if not passed:
        print(f"FAIL: Post-stage Oodle-strip verification failed for {staged_dir}:", file=sys.stderr)
        for iss in issues:
            print(f"  - {iss}", file=sys.stderr)
        return EXIT_SOUNDNESS_ERR
    print(f"PASS: Staged containers under {staged_dir} satisfy bStripOodleData=true contract.")
    return EXIT_OK


def verify_cooked_dependencies(
    uproject_path: Path,
    cooked_dir: Path,
    receipt_path: Path,
    platform: Optional[str] = None,
    json_output: bool = False,
    cli_build_as_library: bool = False,
    custom_config: Optional[str] = None,
    skip_iostore: bool = False,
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

    # Parse UEBuildTarget.cs AdditionalProperties (AutoTrim.LinkedModules + AutoTrim.bCompile* + AutoTrim.bBuildAsLibrary + AutoTrim.bStripOodleData)
    receipt_build_as_library = bool(cli_build_as_library)
    receipt_strip_oodle = False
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
        elif pname == "AutoTrim.bBuildAsLibrary" and isinstance(pval, str):
            receipt_build_as_library = pval.strip().lower() in ("true", "1")
        elif pname == "AutoTrim.bStripOodleData" and isinstance(pval, str):
            receipt_strip_oodle = pval.strip().lower() in ("true", "1")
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
    blocked_auto_plugins = get_blocked_auto_plugins(en_proxy, plat, None, build_as_library=receipt_build_as_library)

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

    # When bStripOodleData=true in the Shipping receipt, verify effective section-scoped packaging settings
    # (Game INI hierarchy separate from Engine INI hierarchy), shader storage modes, Recast tile-cache parity,
    # and any cooked/staged containers.
    if receipt_strip_oodle:
        oodle_issues = _check_oodle_strip_contract(
            proj_dir=proj_dir,
            plat=plat,
            compile_flags=compile_flags,
            container_dirs=[cooked_dir],
            custom_config=custom_config,
            skip_iostore=skip_iostore,
        )
        for oissue in oodle_issues:
            missing.append({
                "module": "OodleDataCompression",
                "owner": "Engine",
                "reason": oissue,
                "sampleAsset": str(proj_dir / "Config" / "DefaultGame.ini"),
                "fixCap": None,
                "fixPlugin": None,
            })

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
        "buildAsLibrary": receipt_build_as_library,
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


def compile_core_wasm(cd: dict, out_dir: Path, runtime: str = "pbr", web_backend: str = "auto"):
    emxx, _, wasm_opt = find_emsdk()
    extra_backend_flags: List[str] = []
    use_gl2_flags = True
    if runtime == "scene":
        src_cpp = RUNTIME_CORE / "ue59_scene_core.cpp"
        out_js = out_dir / "ue59_scene_core.js"
        out_wasm = out_dir / "ue59_scene_core.wasm"
        export_name = "CreateUE59Scene"
        wb = (web_backend or "auto").strip().lower()
        if wb not in VALID_WEB_BACKENDS:
            fail_config(f"Invalid --web-backend '{web_backend}'. Valid: {', '.join(VALID_WEB_BACKENDS)}")
        want_wgpu = 1 if wb in ("auto", "webgpu") else 0
        want_gl2 = 1 if wb in ("auto", "webgl2") else 0
        use_gl2_flags = bool(want_gl2)
        extra_backend_flags = [
            f"-DUE59_WEB_BACKEND_WGPU={want_wgpu}",
            f"-DUE59_WEB_BACKEND_GL2={want_gl2}",
        ]
        if want_wgpu:
            extra_backend_flags += ["--js-library", str(RUNTIME_JS / "ue59_wgpu_library.js")]
        exported = [
            "_ue59s_get_abi_version", "_ue59s_get_feature_mask", "_ue59s_get_backend",
            "_ue59s_set_default_fbo", "_ue59s_init", "_ue59s_resize", "_ue59s_on_context_lost", "_ue59s_dispose",
            "_ue59s_upload_mesh", "_ue59s_upload_mesh_u32", "_ue59s_upload_mesh_colors", "_ue59s_update_mesh_verts", "_ue59s_upload_tex", "_ue59s_upload_tex_js",
            "_ue59s_set_material", "_ue59s_set_material_ext", "_ue59s_set_material_maps", "_ue59s_set_material_order",
            "_ue59s_set_instance", "_ue59s_set_instance_xform", "_ue59s_set_instance_color", "_ue59s_set_instance_visible",
            "_ue59s_clear_instances", "_ue59s_set_sky", "_ue59s_set_clear", "_ue59s_set_fog", "_ue59s_set_backdrop",
            "_ue59s_set_sun", "_ue59s_set_shadow_bounds", "_ue59s_set_point_light",
            "_ue59s_set_spot_light", "_ue59s_set_camera", "_ue59s_set_camera_up", "_ue59s_set_camera_view_offset", "_ue59s_set_camera_ortho",
            "_ue59s_project", "_ue59s_unproject_ray",
            "_ue59s_render", "_ue59s_get_stats",
            "_malloc", "_free",
        ]
        if want_wgpu:
            exported += ["_ue59s_wgpu_prepare_shaders"]
        if cd.get("UE59_FEAT_MOTES"):
            exported += ["_ue59s_set_vfx_buffers"]
        if cd.get("UE59_FEAT_SKINNING"):
            exported += [
                "_ue59s_upload_skinned_mesh", "_ue59s_upload_skinned_mesh_u32",
                "_ue59s_set_skin_palette", "_ue59s_set_instance_skin",
            ]
        if cd.get("UE59_FEAT_LOD"):
            exported += [
                "_ue59s_upload_mesh_lod", "_ue59s_upload_mesh_lod_u32", "_ue59s_upload_mesh_lod_colors",
                "_ue59s_set_mesh_lod_distances", "_ue59s_set_lod_bias",
            ]
            if cd.get("UE59_FEAT_SKINNING"):
                exported += ["_ue59s_upload_skinned_mesh_lod"]
        if cd.get("UE59_FEAT_PLANAR_REFL"):
            exported += ["_ue59s_set_planar_reflection"]
        if cd.get("UE59_FEAT_BLOOM"):
            exported += ["_ue59s_set_bloom"]
        if cd.get("UE59_FEAT_EMBED_BRIDGE"):
            exported += ["_ue59s_emit_metrics"]
        rt_methods = ["stringToNewUTF8", "HEAPU8", "HEAPU16", "HEAPU32", "HEAPF32", "HEAP32"]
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

    gl2_flags = ["-sMIN_WEBGL_VERSION=2", "-sMAX_WEBGL_VERSION=2", "-sUSE_WEBGL2=1"] if use_gl2_flags else []

    cmd = [
        str(emxx), str(src_cpp), "-o", str(out_js),
        "-std=c++20", "-Oz", "-flto", "-fno-exceptions", "-fno-rtti", "-fno-math-errno",
        "-mbulk-memory", "-mnontrapping-fptoint", "-msign-ext",
        *define_flags,
        *extra_backend_flags,
        "-sWASM=1", "-sFILESYSTEM=0", "-sSUPPORT_LONGJMP=0", "-sNO_EXIT_RUNTIME=1",
        "-sMALLOC=emmalloc", *gl2_flags,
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


def build_bare_minimum(
    analysis: dict,
    out_dir: Path,
    write_ubt_profile: bool = False,
    target: str = "wasm",
    build_as_library: bool = False,
    library_assets: Optional[Path] = None,
    library_framework_name: str = "UnrealEngine",
):
    proj_dir = Path(analysis["uproject"]).parent
    check_safe_out_dir(out_dir, proj_dir)
    validate_target_toolchain(target)
    if library_assets is not None and not library_assets.is_dir():
        fail_config(f"--library-assets directory does not exist: {library_assets}")
    if not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', library_framework_name):
        fail_config(f"Invalid --library-framework-name '{library_framework_name}' (must match ^[A-Za-z_][A-Za-z0-9_]*$)")

    # Build into a sibling staging directory and atomically swap ONLY after every compile succeeds!
    out_dir.parent.mkdir(parents=True, exist_ok=True)
    stage_dir = Path(tempfile.mkdtemp(prefix=f".{out_dir.name}.staging.", dir=str(out_dir.parent)))
    try:
        report = _build_into_dir(
            analysis,
            stage_dir,
            target,
            build_as_library=build_as_library,
            library_assets=library_assets,
            library_framework_name=library_framework_name,
        )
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


def _build_into_dir(
    analysis: dict,
    out_dir: Path,
    target: str,
    build_as_library: bool = False,
    library_assets: Optional[Path] = None,
    library_framework_name: str = "UnrealEngine",
):
    cd = analysis["coreDefines"]
    ubt_plat = TARGET_TO_UBT_PLATFORM[target]
    profile_stem = auto_profile_name_for_platform(ubt_plat)
    runtime = analysis["config"].get("Tier1Runtime", "pbr")
    web_backend = analysis["config"].get("WebBackend", "auto")
    proj_dir = Path(analysis["uproject"]).parent
    library_artifacts: List[dict] = []

    if target == "wasm":
        _, clangxx, wasm_opt = find_emsdk()
        compile_core_wasm(cd, out_dir, runtime=runtime, web_backend=web_backend)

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
        if build_as_library and target == "android":
            pack_sh = NANO_ROOT / "NativeHost" / "Android" / "build_native_apk.sh"
            if not pack_sh.is_file():
                raise SystemExit(f"Android Tier 1 library packager not found at {pack_sh}")
            aar_name = f"{analysis['project']}-Nano-Android-arm64.aar"
            aar_out = out_dir / aar_name
            cmd = ["bash", str(pack_sh), str(out_dir), str(aar_out), str(out_dir / "AndroidManifest.xml")]
            if library_assets is not None:
                cmd.append(str(library_assets))
            run_cmd(cmd)
            if aar_out.is_file():
                library_artifacts.append({"file": aar_out.name, "kind": "android_aar", "bytes": aar_out.stat().st_size})
            deps_out = out_dir / f"{analysis['project']}-Nano-Android-arm64.dependencies.gradle"
            if deps_out.is_file():
                library_artifacts.append({"file": deps_out.name, "kind": "android_dependencies_gradle", "bytes": deps_out.stat().st_size})
        elif build_as_library and target == "ios":
            pack_sh = NANO_ROOT / "NativeHost" / "IOS" / "build_native_xcframework.sh"
            if not pack_sh.is_file():
                raise SystemExit(f"iOS Tier 1 library packager not found at {pack_sh}")
            cmd = ["bash", str(pack_sh), str(out_dir), str(out_dir), library_framework_name]
            if library_assets is not None:
                cmd.append(str(library_assets))
            pack_env = os.environ.copy()
            pack_env["UE59_NANO_PROJECT_DIR"] = str(proj_dir)
            run_cmd(cmd, env=pack_env)
            xcf_out = out_dir / f"{library_framework_name}.xcframework"
            if xcf_out.is_dir():
                xcf_bytes = sum(f.stat().st_size for f in xcf_out.rglob("*") if f.is_file())
                library_artifacts.append({"file": xcf_out.name, "kind": "ios_xcframework", "bytes": xcf_bytes})
            pod_out = out_dir / f"{library_framework_name}.podspec"
            if pod_out.is_file():
                library_artifacts.append({"file": pod_out.name, "kind": "ios_podspec", "bytes": pod_out.stat().st_size})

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
        **({"webBackend": web_backend} if (target == "wasm" and runtime == "scene") else {}),
        "buildAsLibrary": build_as_library,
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
        "libraryArtifacts": library_artifacts,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    ubt_profile = generate_ubt_auto_trim_profile(analysis, platform=ubt_plat)
    ubt_text = json.dumps(ubt_profile, indent=2) + "\n"
    (out_dir / f"{profile_stem}.json").write_text(ubt_text, encoding="utf-8")

    report = {"analysis": analysis, "build": manifest, "ubtProfile": ubt_profile}
    (out_dir / "tree_shake_report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    return report


def verify_core_ifdef_matrix(target: str = "wasm", runtime: str = "pbr", web_backend: str = "auto"):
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

    wb_tag = f" / backend={web_backend}" if (target == "wasm" and runtime == "scene") else ""
    print(f"=== Verifying Core #ifdef Matrix [{target} / runtime={runtime}{wb_tag}] ({len(cases)} builds: all_off, all_on, {len(gates)}x 1-off, {len(gates)}x 1-on) ===")
    with tempfile.TemporaryDirectory(prefix=f"ue59_matrix_{target}_{runtime}_") as td:
        for label, cd in cases:
            out_dir = Path(td) / label
            out_dir.mkdir(parents=True, exist_ok=True)
            if target == "wasm":
                bin_p, js_p = compile_core_wasm(cd, out_dir, runtime=runtime, web_backend=web_backend)
                br = brotli_size(bin_p)
                js_br = brotli_size(js_p)
                print(f"  [PASS] {label:<28} {bin_p.stat().st_size/1024:>6.2f} KB wasm ({br/1024:>5.2f} KB Br) + {js_p.stat().st_size/1024:>5.2f} KB js ({js_br/1024:>4.2f} KB Br)")
            else:
                bin_p = compile_core_native(cd, out_dir, target, runtime=runtime)
                print(f"  [PASS] {label:<28} {bin_p.stat().st_size/1024:>6.2f} KB native ({bin_p.name})")
    print(f"=== All {len(cases)} matrix combinations [{target} / runtime={runtime}{wb_tag}] compiled cleanly! ===")


def print_audit(analysis: dict, build: Optional[dict] = None):
    plat = analysis.get("platform", "Wasm")
    prof_name = auto_profile_name_for_platform(plat)
    print(f"\n================ UE 5.9 TREE-GROWING / TREE-SHAKING COMPILER: {analysis['project']} [{plat}] ================")
    print(f"Project: {analysis['uproject']} (mode={analysis['mode']}, base={analysis['config'].get('TrackABaseProfile')}, scanned {analysis['scannedAssets']} binary .uasset/.umap files)")
    cfg_file = analysis["config"].get("_configFile")
    print(f"Config : {cfg_file} ({Path(cfg_file).name})" if cfg_file else "Config : (built-in defaults — run --init to create Config/AutoTrim.json)")
    if analysis.get("buildAsLibrary"):
        print("Library: TRUE (Unreal-as-a-Library / UEAL mode active)")
    tier_note = (
        f"TIER_1_NANO_GROWN (< 100 KB UnrealNano core — grows only required branches from bare PBR seed!)"
        if analysis["recommendedTier"] == "TIER_1_NANO_GROWN"
        else f"TIER_2_FULL_UE_SHAKEN (escalated to full UE C++ via {prof_name}.json due to: {', '.join(analysis['tier2EscalationReasons'])})"
    )
    print(f"Tier   : {tier_note}")
    t1_rt = analysis["config"].get("Tier1Runtime", "pbr")
    t1_wb = analysis["config"].get("WebBackend", "auto")
    if analysis["recommendedTier"] == "TIER_1_NANO_GROWN":
        wb_note = f", webBackend={t1_wb}" if (plat == "Wasm" and t1_rt == "scene") else ""
        print(f"Runtime: Tier1Runtime={t1_rt}{wb_note}")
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
        lib_arts = build.get("libraryArtifacts") or []
        if lib_arts:
            print("\n--- Drop-In Unreal-as-a-Library (UEAL) Artifacts ---")
            for la in lib_arts:
                print(f"  {la['file']:<38} {la['bytes']/1024:>7.2f} KB  ({la['kind']})")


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


def _find_jsonc_top_level_array_span(raw_text: str, key: str) -> Optional[Tuple[int, int]]:
    """
    Finds the (start, end) character span of the value `[...]` for an UNCOMMENTED top-level `"<key>": [...]`
    property in a JSONC document, properly skipping // comments, /* */ comments, and string literals!
    """
    n = len(raw_text)
    i = 0
    depth = 0

    def _skip_ws_and_comments(pos: int) -> int:
        while pos < n:
            ch = raw_text[pos]
            if ch in " \t\r\n":
                pos += 1
            elif ch == "/" and pos + 1 < n and raw_text[pos + 1] == "/":
                nl = raw_text.find("\n", pos + 2)
                pos = n if nl < 0 else nl + 1
            elif ch == "/" and pos + 1 < n and raw_text[pos + 1] == "*":
                end = raw_text.find("*/", pos + 2)
                pos = n if end < 0 else end + 2
            else:
                break
        return pos

    def _read_string(pos: int) -> Tuple[Optional[str], int]:
        if pos >= n or raw_text[pos] != '"':
            return None, pos
        j = pos + 1
        while j < n:
            ch = raw_text[j]
            if ch == "\\":
                j += 2
            elif ch == '"':
                try:
                    val = json.loads(raw_text[pos:j + 1])
                except Exception:
                    val = raw_text[pos + 1:j]
                return val, j + 1
            else:
                j += 1
        return None, n

    while i < n:
        i = _skip_ws_and_comments(i)
        if i >= n:
            break
        ch = raw_text[i]
        if ch == "{":
            depth += 1
            i += 1
        elif ch == "}":
            depth -= 1
            i += 1
        elif ch == '"':
            sval, next_i = _read_string(i)
            i = next_i
            if depth == 1 and sval == key:
                colon_i = _skip_ws_and_comments(i)
                if colon_i < n and raw_text[colon_i] == ":":
                    val_i = _skip_ws_and_comments(colon_i + 1)
                    if val_i < n and raw_text[val_i] == "[":
                        # Scan matching ']' ignoring strings and comments
                        arr_start = val_i
                        arr_depth = 0
                        k = val_i
                        while k < n:
                            k = _skip_ws_and_comments(k)
                            if k >= n:
                                break
                            c2 = raw_text[k]
                            if c2 == '"':
                                _, k = _read_string(k)
                            elif c2 == "[":
                                arr_depth += 1
                                k += 1
                            elif c2 == "]":
                                arr_depth -= 1
                                k += 1
                                if arr_depth == 0:
                                    return (arr_start, k)
                            else:
                                k += 1
        else:
            i += 1
    return None


def _find_jsonc_top_level_close_and_last_token(raw_text: str) -> Optional[Tuple[int, int, str]]:
    """
    Tokenizes a JSONC object skipping // comments, /* */ comments, and string literals to return:
    (close_brace_idx, last_token_end, last_token_char) for the top-level object's closing '}'.
    Immune to '//' inside string values (e.g. URLs) and '}' inside comments!
    """
    n = len(raw_text)
    i = 0
    depth = 0
    last_tok_end = -1
    last_tok_ch = ""

    def _skip_ws_and_comments(pos: int) -> int:
        while pos < n:
            ch = raw_text[pos]
            if ch in " \t\r\n":
                pos += 1
            elif ch == "/" and pos + 1 < n and raw_text[pos + 1] == "/":
                nl = raw_text.find("\n", pos + 2)
                pos = n if nl < 0 else nl + 1
            elif ch == "/" and pos + 1 < n and raw_text[pos + 1] == "*":
                end = raw_text.find("*/", pos + 2)
                pos = n if end < 0 else end + 2
            else:
                break
        return pos

    def _skip_string(pos: int) -> int:
        j = pos + 1
        while j < n:
            ch = raw_text[j]
            if ch == "\\":
                j += 2
            elif ch == '"':
                return j + 1
            else:
                j += 1
        return n

    while i < n:
        i = _skip_ws_and_comments(i)
        if i >= n:
            break
        ch = raw_text[i]
        if ch == '"':
            end_i = _skip_string(i)
            last_tok_end = end_i
            last_tok_ch = '"'
            i = end_i
        elif ch == "{":
            depth += 1
            last_tok_end = i + 1
            last_tok_ch = "{"
            i += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return (i, last_tok_end, last_tok_ch)
            last_tok_end = i + 1
            last_tok_ch = "}"
            i += 1
        else:
            last_tok_end = i + 1
            last_tok_ch = ch
            i += 1
    return None


def _update_jsonc_array_in_place(raw_text: str, key: str, values: List[str]) -> str:
    """Updates a top-level JSON array property in-place while preserving surrounding JSONC comments & formatting."""
    formatted = json.dumps(values)
    span = _find_jsonc_top_level_array_span(raw_text, key)
    if span is not None:
        return raw_text[:span[0]] + formatted + raw_text[span[1]:]
    # Key not present yet: insert cleanly before the true top-level closing '}' (ignoring strings & comments!)
    loc = _find_jsonc_top_level_close_and_last_token(raw_text)
    if loc is None:
        return raw_text
    close_idx, last_tok_end, last_tok_ch = loc
    need_comma = last_tok_end >= 0 and last_tok_ch not in ("{", ",")
    if need_comma:
        before = raw_text[:last_tok_end] + "," + raw_text[last_tok_end:close_idx].rstrip()
    else:
        before = raw_text[:close_idx].rstrip()
    after = raw_text[close_idx:]
    return f'{before}\n  "{key}": {formatted}\n{after}'


def _dedup_ci_list(raw_items: Any, upper: bool = False) -> List[str]:
    out: List[str] = []
    seen: Set[str] = set()
    for x in (raw_items or []):
        if not isinstance(x, str):
            continue
        s = x.strip().upper() if upper else x.strip()
        if not s:
            continue
        sl = s.lower()
        if sl not in seen:
            seen.add(sl)
            out.append(s)
    return out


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

    fi = _dedup_ci_list(data.get("ForceInclude"), upper=True)
    fs = _dedup_ci_list(data.get("ForceStrip"), upper=True)
    fip = _dedup_ci_list(data.get("ForceIncludePlugins"), upper=False)
    fsp = _dedup_ci_list(data.get("ForceStripPlugins"), upper=False)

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
        pl_low = pl.lower()
        if not any(x.lower() == pl_low for x in fip):
            fip.append(pl)
        fsp = [x for x in fsp if x.lower() != pl_low]

    for pl in (unpin_plugins or []):
        pl_low = pl.lower()
        fip = [x for x in fip if x.lower() != pl_low]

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


def cmd_status(
    uproject_path: Path,
    platform_filter: Optional[str] = None,
    json_output: bool = False,
    build_as_library: bool = False,
) -> int:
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
        existing_text = prof_path.read_text(encoding="utf-8") if prof_path.is_file() else None
        effective_lib = bool(build_as_library or (existing_text is not None and "library=true" in existing_text))
        analysis = analyze_uproject(uproject_path, platform=plat, cli_build_as_library=effective_lib)
        expected_text = json.dumps(generate_ubt_auto_trim_profile(analysis, platform=plat), indent=2) + "\n"
        saved_fp = fp_path.read_text(encoding="utf-8").strip() if fp_path.is_file() else None
        if existing_text is None:
            state = "MISSING"
            any_stale = True
        elif existing_text != expected_text:
            state = "STALE_CONTENT"
            any_stale = True
        elif saved_fp is not None and saved_fp != cur_fp:
            state = "STALE_FINGERPRINT"
            any_stale = True
        else:
            state = "FRESH"
        lib_flag = " --build-as-library" if effective_lib else ""
        results.append({
            "platform": plat,
            "profile": str(prof_path),
            "buildAsLibrary": effective_lib,
            "state": state,
            "refreshCommand": f"python3 Engine/Extras/AgentTools/ue59_auto_trim.py {uproject_path} --ubt-only --platform {plat}{lib_flag}",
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
                        existing_txt = pp.read_text(encoding="utf-8")
                        eff_lib = "library=true" in existing_txt
                        an = analyze_uproject(up, platform=plat, cli_build_as_library=eff_lib)
                        exp = json.dumps(generate_ubt_auto_trim_profile(an, platform=plat), indent=2) + "\n"
                        if existing_txt != exp:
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


def _scan_engine_uclass_hierarchy() -> Dict[str, Tuple[str, str]]:
    """
    Scans Engine/Source/Runtime/Engine (and Landscape) public headers in O(n) time to map every UCLASS
    name -> (base_class_name, relative_header_path).
    """
    class_decl_re = re.compile(
        r"class\s+(?:(?:[A-Z0-9_]+_API|alignas\s*\([^)]+\))\s+)*([AU][A-Za-z0-9_]+)\s*(?:final\s*)?:\s*public\s+([A-Za-z0-9_:]+)"
    )
    classes: Dict[str, Tuple[str, str]] = {}
    scan_roots = [
        ENGINE_ROOT / "Engine" / "Source" / "Runtime" / "Engine",
        ENGINE_ROOT / "Engine" / "Source" / "Runtime" / "Landscape",
    ]
    for root in scan_roots:
        if not root.is_dir():
            continue
        for h in sorted(root.rglob("*.h")):
            rel = h.relative_to(root).as_posix()
            if rel.startswith("Private/"):
                continue
            txt = read_text_safe(h)
            for m in class_decl_re.finditer(txt):
                cls = m.group(1)
                base = m.group(2).split("::")[-1]
                classes[cls] = (base, f"{root.name}/{rel}")
    return classes


def _ue_cityhash64(data: bytes) -> int:
    """Exact pure-Python port of UE Core's CityHash64 (Engine/Source/Runtime/Core/Private/Hash/CityHash.cpp)."""
    m64 = 0xFFFFFFFFFFFFFFFF
    k0 = 0xC3A5C85C97CB3127
    k1 = 0xB492B66FBE98F273
    k2 = 0x9AE16A3B2F90404F

    def rot64(v: int, s: int) -> int:
        return v if s == 0 else (((v >> s) | (v << (64 - s))) & m64)

    def shift_mix(v: int) -> int:
        return (v ^ (v >> 47)) & m64

    def bswap64(v: int) -> int:
        return struct.unpack(">Q", struct.pack("<Q", v & m64))[0]

    def fetch64(off: int) -> int:
        return struct.unpack_from("<Q", data, off)[0]

    def fetch32(off: int) -> int:
        return struct.unpack_from("<I", data, off)[0]

    def hash_len16_mul(u: int, v: int, mul: int) -> int:
        a = ((u ^ v) * mul) & m64
        a ^= (a >> 47)
        b = ((v ^ a) * mul) & m64
        b ^= (b >> 47)
        return (b * mul) & m64

    def hash_len16(u: int, v: int) -> int:
        return hash_len16_mul(u, v, 0x9DDFEA08EB382D69)

    def weak_hash32(off: int, a: int, bv: int) -> Tuple[int, int]:
        w = fetch64(off)
        x = fetch64(off + 8)
        y = fetch64(off + 16)
        z = fetch64(off + 24)
        a = (a + w) & m64
        bv = rot64((bv + a + z) & m64, 21)
        c = a
        a = (a + x + y) & m64
        bv = (bv + rot64(a, 44)) & m64
        return (a + z) & m64, (bv + c) & m64

    n = len(data)
    if n <= 16:
        if n >= 8:
            mul = (k2 + n * 2) & m64
            a = (fetch64(0) + k2) & m64
            bv = fetch64(n - 8)
            c = (rot64(bv, 37) * mul + a) & m64
            d = ((rot64(a, 25) + bv) * mul) & m64
            return hash_len16_mul(c, d, mul)
        if n >= 4:
            mul = (k2 + n * 2) & m64
            a = fetch32(0)
            return hash_len16_mul((n + (a << 3)) & m64, fetch32(n - 4), mul)
        if n > 0:
            y = data[0] + (data[n >> 1] << 8)
            z = n + (data[n - 1] << 2)
            return (shift_mix(((y * k2) ^ (z * k0)) & m64) * k2) & m64
        return k2
    if n <= 32:
        mul = (k2 + n * 2) & m64
        a = (fetch64(0) * k1) & m64
        bv = fetch64(8)
        c = (fetch64(n - 8) * mul) & m64
        d = (fetch64(n - 16) * k2) & m64
        return hash_len16_mul(
            (rot64((a + bv) & m64, 43) + rot64(c, 30) + d) & m64,
            (a + rot64((bv + k2) & m64, 18) + c) & m64,
            mul,
        )
    if n <= 64:
        mul = (k2 + n * 2) & m64
        a = (fetch64(0) * k2) & m64
        bv = fetch64(8)
        c = fetch64(n - 24)
        d = fetch64(n - 32)
        e = (fetch64(16) * k2) & m64
        f = (fetch64(24) * 9) & m64
        g = fetch64(n - 8)
        h = (fetch64(n - 16) * mul) & m64
        u = (rot64((a + g) & m64, 43) + ((rot64(bv, 30) + c) & m64) * 9) & m64
        v = ((((a + g) & m64) ^ d) + f + 1) & m64
        w = (bswap64(((u + v) * mul) & m64) + h) & m64
        x = (rot64((e + f) & m64, 42) + c) & m64
        y = ((bswap64(((v + w) * mul) & m64) + g) * mul) & m64
        z = (e + f + c) & m64
        a = (bswap64((((x + z) * mul) + y) & m64) + bv) & m64
        bv = (shift_mix((((z + a) * mul) + d + h) & m64) * mul) & m64
        return (bv + x) & m64
    x = fetch64(n - 40)
    y = (fetch64(n - 16) + fetch64(n - 56)) & m64
    z = hash_len16((fetch64(n - 48) + n) & m64, fetch64(n - 24))
    vlo, vhi = weak_hash32(n - 64, n, z)
    wlo, whi = weak_hash32(n - 32, (y + k1) & m64, x)
    x = (x * k1 + fetch64(0)) & m64
    rem = (n - 1) & ~63
    off = 0
    while rem != 0:
        x = (rot64((x + y + vlo + fetch64(off + 8)) & m64, 37) * k1) & m64
        y = (rot64((y + vhi + fetch64(off + 48)) & m64, 42) * k1) & m64
        x ^= whi
        y = (y + vlo + fetch64(off + 40)) & m64
        z = (rot64((z + wlo) & m64, 33) * k1) & m64
        vlo, vhi = weak_hash32(off, (vhi * k1) & m64, (x + wlo) & m64)
        wlo, whi = weak_hash32(off + 32, (z + whi) & m64, (y + fetch64(off + 16)) & m64)
        z, x = x, z
        off += 64
        rem -= 64
    return hash_len16(
        (hash_len16(vlo, wlo) + shift_mix(y) * k1 + z) & m64,
        (hash_len16(vhi, whi) + x) & m64,
    )


def _ue_script_import_index_bytes(script_object_path: str) -> bytes:
    """Computes the exact 8-byte little-endian FPackageObjectIndex::FromScriptPath(script_object_path)."""
    norm = script_object_path.replace(".", "/").replace(":", "/").lower()
    h = _ue_cityhash64(norm.encode("utf-16-le")) & ~(3 << 62)
    return struct.pack("<Q", (1 << 62) | h)


def _collect_project_and_cooked_type_refs(
    proj_dir: Path,
    classes: Dict[str, Tuple[str, str]],
    cooked_dir: Optional[Path] = None,
) -> Tuple[Set[str], List[str]]:
    """
    Collects all U*/A* UCLASS names referenced by project C++ sources, project INIs, project Content/Plugins
    loose .uasset/.umap files, and (when provided) cooked packages / Zen IoStore AssetRegistry / containers.
    Matches:
      1. '/Script/<Module>.<Class>' strings,
      2. Separately serialized AND delimiter-free concatenated FName batch strings (ASCII and UTF-16LE, matching
         UE5 SaveNameBatch/LoadNameBatch in UnrealNames.cpp), and
      3. 8-byte FPackageObjectIndex::FromScriptPath hashed IoStore script imports (AsyncLoading2.cpp).
    """
    refs: Set[str] = set()
    warnings: List[str] = []
    ident_re = re.compile(r"\b([AU][A-Z][A-Za-z0-9_]{2,})\b")
    script_cls_re = re.compile(rb"/Script/[A-Za-z0-9_]+\.([A-Za-z0-9_]{2,})")
    ascii_tok_re = re.compile(rb"[A-Za-z_][A-Za-z0-9_]{2,}")
    utf16_tok_re = re.compile(rb"(?:[A-Za-z_]\x00)(?:[A-Za-z0-9_]\x00){2,}")

    short_to_cls: Dict[str, List[str]] = {}
    # Precompute substring patterns (for concatenated UE5 FName batches) and 8-byte FPackageObjectIndex hashes
    # for every Engine/Landscape UCLASS (plus Default__<ShortName> CDO script imports).
    concat_ascii_patterns: List[Tuple[bytes, str]] = []
    concat_utf16_patterns: List[Tuple[bytes, str]] = []
    script_index_patterns: List[Tuple[bytes, str]] = []
    for cls_name, (_base, rel) in classes.items():
        short_to_cls.setdefault(cls_name, []).append(cls_name)
        mod_name = rel.split("/", 1)[0]
        short_name = cls_name[1:] if (len(cls_name) > 2 and cls_name[0] in ("U", "A") and cls_name[1].isupper()) else cls_name
        # Match UhtUtilities.cs:217-219: UDEPRECATED_/ADEPRECATED_ UCLASSes register under the engine name without DEPRECATED_.
        if short_name.startswith("DEPRECATED_"):
            short_to_cls.setdefault(short_name, []).append(cls_name)
            short_name = short_name[len("DEPRECATED_"):]
        short_to_cls.setdefault(short_name, []).append(cls_name)
        # Only use substring scan for sufficiently specific class names (>= 8 chars, covering e.g. SoundCue/Landscape/SoundNode*)
        # to avoid tiny-word false matches; shorter names are still caught via whole-token + exact FPackageObjectIndex scan.
        if len(short_name) >= 8:
            concat_ascii_patterns.append((short_name.encode("ascii"), cls_name))
            concat_utf16_patterns.append((short_name.encode("utf-16-le"), cls_name))
        script_index_patterns.append((_ue_script_import_index_bytes(f"/Script/{mod_name}.{short_name}"), cls_name))
        script_index_patterns.append((_ue_script_import_index_bytes(f"/Script/{mod_name}.Default__{short_name}"), cls_name))

    def _scan_binary_file(fp: Path) -> None:
        chunk_size = 8 * 1024 * 1024
        overlap = 256
        try:
            with fp.open("rb") as fh:
                tail = b""
                while True:
                    chunk = fh.read(chunk_size)
                    if not chunk:
                        break
                    buf = tail + chunk
                    for m in script_cls_re.finditer(buf):
                        try:
                            raw_name = m.group(1).decode("ascii")
                        except UnicodeDecodeError:
                            continue
                        refs.add(raw_name)
                        refs.add("U" + raw_name)
                        refs.add("A" + raw_name)
                    for m in ascii_tok_re.finditer(buf):
                        tok = m.group(0).decode("ascii")
                        matched = short_to_cls.get(tok)
                        if matched:
                            refs.update(matched)
                    for m in utf16_tok_re.finditer(buf):
                        tok = m.group(0)[0::2].decode("ascii")
                        matched = short_to_cls.get(tok)
                        if matched:
                            refs.update(matched)
                    for pat, cls_name in concat_ascii_patterns:
                        if cls_name not in refs and pat in buf:
                            refs.add(cls_name)
                    for pat, cls_name in concat_utf16_patterns:
                        if cls_name not in refs and pat in buf:
                            refs.add(cls_name)
                    for sig, cls_name in script_index_patterns:
                        if cls_name not in refs and sig in buf:
                            refs.add(cls_name)
                    tail = buf[-overlap:] if len(buf) > overlap else buf
        except OSError:
            return

    def _scan_source_root(src_dir: Path) -> None:
        if not src_dir.is_dir():
            return
        for ext in ("*.h", "*.hpp", "*.cpp", "*.inl"):
            for sf in src_dir.rglob(ext):
                for m in ident_re.finditer(read_text_safe(sf)):
                    refs.add(m.group(1))

    _scan_source_root(proj_dir / "Source")
    plugins_dir = proj_dir / "Plugins"
    if plugins_dir.is_dir():
        _scan_source_root(plugins_dir)
        for ext in ("*.uasset", "*.umap"):
            for af in plugins_dir.rglob(ext):
                if af.is_file():
                    _scan_binary_file(af)

    cfg_dir = proj_dir / "Config"
    if cfg_dir.is_dir():
        for ini in cfg_dir.rglob("*.ini"):
            txt = read_text_safe(ini)
            for m in ident_re.finditer(txt):
                refs.add(m.group(1))
            for m in re.finditer(r"/Script/[A-Za-z0-9_]+\.([A-Za-z0-9_]{2,})", txt):
                raw_name = m.group(1)
                refs.add(raw_name)
                refs.add("U" + raw_name)
                refs.add("A" + raw_name)

    content_dir = proj_dir / "Content"
    if content_dir.is_dir():
        for ext in ("*.uasset", "*.umap"):
            for af in content_dir.rglob(ext):
                if af.is_file():
                    _scan_binary_file(af)

    if cooked_dir is not None and cooked_dir.is_dir():
        saw_loose_assets = False
        saw_compressed_container = False
        for f in cooked_dir.rglob("*"):
            if not f.is_file():
                continue
            fl = f.name.lower()
            # Skip editor/cooker-only DevelopmentAssetRegistry.bin (never shipped at runtime)
            if fl == "developmentassetregistry.bin":
                continue
            if fl.endswith((".uasset", ".umap")):
                saw_loose_assets = True
            if fl.endswith(".utoc"):
                try:
                    raw_hdr = f.read_bytes().lower()
                    if any(tok in raw_hdr for tok in (b"zlib", b"oodle", b"zstd", b"gzip", b"lz4")):
                        saw_compressed_container = True
                except OSError:
                    pass
            elif fl.endswith(".pak"):
                saw_compressed_container = True
            if not (
                fl.endswith((".uasset", ".umap", ".bin", ".ucas", ".utoc", ".json", ".txt"))
                or fl == "ue.projectstore"
            ):
                continue
            _scan_binary_file(f)
        if saw_compressed_container and not saw_loose_assets:
            warnings.append(
                "Cooked directory contains compressed .utoc/.ucas or .pak containers without loose .uasset/.umap files; "
                "compressed payload FNames cannot be token-scanned directly (prefer uncompressed cooked/staged dir or pin dynamically loaded types)."
            )
    return refs, warnings


def generate_uht_deny_list(
    uproject_path: Path,
    out_path: Optional[Path] = None,
    cooked_dir: Optional[Path] = None,
    platform: Optional[str] = None,
    pin_types: Optional[List[str]] = None,
    preserve_file: Optional[Path] = None,
    dry_run: bool = False,
    json_output: bool = False,
) -> int:
    """
    Automated cooked-asset + project-source UHTTypeDenyList generator:
      - Scans project Source/, Config/, Content/, Plugins/, and optional cooked/Zen directory to build the referenced keep set.
      - Computes transitive inheritance ancestors and native C++ co-dependencies across Engine/Landscape headers so no base
        or runtime-instantiated/queried dependency of a used type is denied.
      - Prunes only unreferenced, non-core leaf Engine subsystem families (MaterialExpressions incl. Substrate,
        SoundNodes, BlueprintFunctionLibraries, DebugCheatAutomation, Physics components,
        AnimNotifies/MetaData, Landscape) gated on project capabilities.
    """
    uproject_path = uproject_path.resolve()
    proj_dir = uproject_path.parent
    plat = normalize_ubt_platform(platform) if platform else "Wasm"
    analysis = analyze_uproject(uproject_path, platform=plat)
    enabled_caps = analysis.get("enabled", {})

    classes = _scan_engine_uclass_hierarchy()
    keep_types, scan_warnings = _collect_project_and_cooked_type_refs(proj_dir, classes, cooked_dir=cooked_dir)
    for pt in (pin_types or []):
        for item in pt.split(","):
            s = item.strip()
            if s:
                keep_types.add(s)
    if preserve_file is not None and preserve_file.is_file():
        for raw_ln in read_text_safe(preserve_file).splitlines():
            ln = raw_ln.split("#", 1)[0].strip()
            if ln:
                keep_types.add(ln)

    # Core base classes and Engine C++ runtime-referenced classes (calling StaticClass()/GetSubsystem()/Cast<>
    # unconditionally during world/player/game-instance/material-attribute startup or via UHT-retained Engine structs)
    # that must NEVER be denied.
    keep_types.update({
        "UObject", "AActor", "UActorComponent", "USceneComponent", "UPrimitiveComponent",
        "UMaterialExpression", "UMaterialExpressionCustomOutput",
        # Registered unconditionally by FMaterialAttributeDefinitionMap::InitializeAttributeMap() at engine startup:
        "UMaterialExpressionBentNormalCustomOutput",
        "UMaterialExpressionClearCoatNormalCustomOutput",
        "UMaterialExpressionTangentOutput",
        "UMaterialExpressionThinTranslucentMaterialOutput",
        "UMaterialExpressionFirstPersonOutput",
        "UMaterialExpressionMaterialCache",
        "UMaterialExpressionTemporalResponsivenessOutput",
        "UMaterialExpressionMotionVectorWorldOffsetOutput",
        "USoundNode", "UBlueprintFunctionLibrary",
        "UCameraShakeBase", "UCameraShakePattern", "UCameraShakeSourceComponent",
        "UAnimNotify", "UAnimNotifyState", "UAnimMetaData",
        "UCheatManager", "UDemoNetDriver", "UDemoNetConnection", "UReplayNetConnection", "UReplaySubsystem",
        "UNetworkPhysicsSystem",
        # UNetworkPhysicsComponent is retained by FNetworkPhysicsRewindDataProxy::Owner and unconditionally queries
        # FindComponentByClass<UNetworkPhysicsSettingsComponent>() during initialization (NetworkPhysicsComponent.cpp:866).
        "UNetworkPhysicsComponent", "UNetworkPhysicsSettingsComponent", "UNetworkPhysicsSettingsDataAsset",
    })
    if enabled_caps.get("TYPED_ELEMENTS", False):
        keep_types.add("UEngineElementsLibrary")

    # Native C++ StaticClass()/FindComponentByClass<> co-dependencies between Engine classes
    native_codeps: Dict[str, Set[str]] = {
        "UNetworkPhysicsComponent": {"UNetworkPhysicsSettingsComponent", "UNetworkPhysicsSettingsDataAsset"},
        "UNetworkPhysicsSettingsComponent": {"UNetworkPhysicsSettingsDataAsset"},
        "APhysicsConstraintActor": {"UPhysicsConstraintComponent"},
        "APhysicsThruster": {"UPhysicsThrusterComponent"},
        "ARadialForceActor": {"URadialForceComponent"},
    }

    # Expand transitive inheritance closure + native co-dependencies of keep_types
    keep_closure: Set[str] = set(keep_types)
    work = list(keep_types)
    # If any USoundCue or concrete USoundNode subclass is referenced by the project/cooked assets,
    # SoundCue.cpp unconditionally casts nodes to these SoundNode subclasses during evaluation/lookup.
    sound_cue_runtime_nodes = (
        "USoundNodeQualityLevel", "USoundNodeAttenuation", "USoundNodeWavePlayer",
        "USoundNodeAssetReferencer", "USoundNodeRandom", "USoundNodeSoundClass",
    )
    if "USoundCue" in keep_closure or any(c.startswith("USoundNode") and c != "USoundNode" for c in keep_closure):
        for sn in sound_cue_runtime_nodes:
            if sn not in keep_closure:
                keep_closure.add(sn)
                work.append(sn)
    while work:
        cur = work.pop()
        if cur in classes:
            base = classes[cur][0]
            if base not in keep_closure:
                keep_closure.add(base)
                work.append(base)
        for dep in native_codeps.get(cur, ()):
            if dep not in keep_closure:
                keep_closure.add(dep)
                work.append(dep)

    def _ancestors(cls_name: str) -> Set[str]:
        anc: Set[str] = set()
        visited: Set[str] = set()
        cur = cls_name
        while cur in classes and cur not in visited:
            visited.add(cur)
            base = classes[cur][0]
            anc.add(base)
            cur = base
        return anc

    allow_audio_prune = not enabled_caps.get("AUDIO", False)
    allow_net_prune = not enabled_caps.get("NETWORKING", False)
    allow_phys_prune = not enabled_caps.get("CHAOS_PHYSICS", False)
    allow_landscape_prune = not enabled_caps.get("LANDSCAPE", False)

    groups: Dict[str, List[str]] = {
        "MaterialExpressions": [],
        "SoundNodes": [],
        "BlueprintFunctionLibraries": [],
        "DebugCheatAutomation": [],
        "NetworkPhysicsAndReplay": [],
        "PhysicsComponentsAndActors": [],
        "CameraShakes": [],
        "AnimNotifiesAndMetaData": [],
        "Landscape": [],
    }

    for cls_name in sorted(classes.keys()):
        if cls_name in keep_closure:
            continue
        _base, rel = classes[cls_name]
        anc = _ancestors(cls_name)
        if rel.startswith("Landscape/"):
            if allow_landscape_prune:
                groups["Landscape"].append(cls_name)
        elif "UMaterialExpression" in anc:
            groups["MaterialExpressions"].append(cls_name)
        elif "USoundNode" in anc:
            if allow_audio_prune:
                groups["SoundNodes"].append(cls_name)
        elif "UBlueprintFunctionLibrary" in anc:
            groups["BlueprintFunctionLibraries"].append(cls_name)
        elif cls_name.startswith("UCheatManager") or "UCheatManagerExtension" in anc or cls_name == "UAutomationTestSettings":
            groups["DebugCheatAutomation"].append(cls_name)
        elif any(k in cls_name for k in ("NetworkPhysics", "DemoNet", "ReplayNet", "ReplaySubsystem")):
            if allow_net_prune:
                groups["NetworkPhysicsAndReplay"].append(cls_name)
        elif cls_name.startswith((
            "UPhysicsConstraint", "UPhysicalAnimation", "UPhysicsThruster", "URadialForce",
            "UPhysicsSpring", "UPhysicsHandle", "APhysicsConstraint", "ARadialForce", "APhysicsThruster",
        )):
            if allow_phys_prune:
                groups["PhysicsComponentsAndActors"].append(cls_name)
        elif "UCameraShakeBase" in anc or cls_name.startswith(("UCameraShake", "ULegacyCameraShake")):
            groups["CameraShakes"].append(cls_name)
        elif "UAnimNotify" in anc or "UAnimNotifyState" in anc or "UAnimMetaData" in anc:
            groups["AnimNotifiesAndMetaData"].append(cls_name)

    total_denied = sum(len(v) for v in groups.values())
    lines: List[str] = [
        f"# Auto-generated safe UHT type deny list for {uproject_path.stem} ({plat})",
        f"# Generated by ue59_auto_trim.py --generate-uht-denylist (total={total_denied} types; UhtTypeDenyListResolver preserves any reflection-reachable edge)",
    ]
    for gname, items in groups.items():
        if not items:
            continue
        lines.append("")
        lines.append(f"# {gname} ({len(items)})")
        lines.extend(items)
    content = "\n".join(lines) + "\n"

    if out_path is not None and not dry_run:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(content, encoding="utf-8")

    summary = {
        "status": "PASS",
        "project": uproject_path.stem,
        "platform": plat,
        "cookedDir": str(cooked_dir) if cooked_dir else None,
        "outFile": str(out_path) if out_path else None,
        "dryRun": dry_run,
        "referencedTypesKept": len(keep_closure),
        "totalDeniedTypes": total_denied,
        "countsByFamily": {k: len(v) for k, v in groups.items()},
        "warnings": scan_warnings,
    }
    if json_output:
        print(json.dumps(summary, indent=2))
    else:
        dest = str(out_path) if out_path else "(stdout/dry-run)"
        print(f"[UE59 AutoTrim] Generated UHTTypeDenyList ({total_denied} types across {sum(1 for v in groups.values() if v)} families) -> {dest}")
        for k, v in groups.items():
            if v:
                print(f"  - {k:<28}: {len(v)}")
        for w in scan_warnings:
            print(f"  WARNING: {w}", file=sys.stderr)
    return EXIT_OK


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
    ap.add_argument("--library", "--build-as-library", dest="build_as_library", action="store_true", help="Enable Unreal-as-a-Library (UEAL) mode: Tier 2 emits library-safe Auto<Platform>Minimal.json; Tier 1 packages drop-in Android .aar (+ .dependencies.gradle) or iOS UnrealEngine.xcframework (+ .podspec)")
    ap.add_argument("--library-assets", help="Optional assets directory to bundle inside Tier 1 --library .aar / .xcframework (e.g. .ue59mesh/.ue59anim/.webp)")
    ap.add_argument("--library-framework-name", default="UnrealEngine", help="iOS framework / Swift module name for Tier 1 --library (default: UnrealEngine for expo-unreal-embed compatibility)")
    ap.add_argument("--ubt-only", action="store_true", help="Fast Tier 2 UBT mode: only refresh <Project>/Config/TrimProfiles/Auto<Platform>Minimal.json if changed")
    ap.add_argument("--analyze-only", action="store_true", help="Only print capability provenance audit without compiling")
    ap.add_argument("--write-ubt-profile", action="store_true", help="Also overwrite <Project>/Config/TrimProfiles/Auto<Platform>Minimal.json during Tier 1 --out builds")
    ap.add_argument("--no-write-ubt-profile", action="store_true", help="Backwards-compatible no-op (Tier 1 builds do not overwrite project UBT profiles unless --write-ubt-profile is passed)")
    ap.add_argument("--verify-cooked", help="Post-cook soundness gate: verify cooked /Script/<Module> imports under this directory against --receipt (exits 4 on failure)")
    ap.add_argument("--verify-staged", help="Post-stage container soundness gate: verify staged .utoc/.pak containers under this directory against --receipt (exits 4 on failure)")
    ap.add_argument("--receipt", help="UBT build receipt (*.target) or -Mode=JsonExport JSON used with --verify-cooked / --verify-staged")
    ap.add_argument("--custom-config", default=None, help="Optional Unreal -CustomConfig=<Name> overlay for INI verification (defaults to UE_CUSTOM_CONFIG env var if set)")
    ap.add_argument("--skip-iostore", action="store_true", help="Indicates UAT -skipiostore was passed (causes Oodle-stripped verification to fail closed)")
    ap.add_argument("--generate-uht-denylist", metavar="OUT_TXT", help="Generate a safe project/cooked-asset UHTTypeDenyList file pruning unreferenced Engine leaf UCLASS families")
    ap.add_argument("--cooked", metavar="COOKED_DIR", help="Optional cooked directory (loose .uasset/.umap or Zen IoStore) scanned by --generate-uht-denylist")
    ap.add_argument("--pin-type", action="append", default=[], help="Comma-separated UCLASS/USTRUCT names to preserve when running --generate-uht-denylist")
    ap.add_argument("--preserve-types-file", metavar="TXT", help="Optional UHTTypePreserveListFile whose entries are preserved by --generate-uht-denylist")
    ap.add_argument("--verify-matrix", action="store_true", help="CI check: compile all-off, all-on, 7x 1-off, and 7x 1-on core #ifdef combinations (16 builds) for --target")
    ap.add_argument("--runtime", choices=(*VALID_TIER1_RUNTIMES, "all"), default=None, help="Tier 1 core runtime: pbr | scene (or 'all' with --verify-matrix; defaults to Config Tier1Runtime or 'pbr')")
    ap.add_argument("--web-backend", choices=(*VALID_WEB_BACKENDS, "all"), default=None, help="Tier 1 scene Web graphics backend: auto (WebGPU default + WebGL2 fallback) | webgpu | webgl2 (or 'all' with --verify-matrix; default: auto)")
    ap.add_argument("--interactive", action="store_true", help="Opt-in interactive review prompt before Tier 1 builds (numbered choices; exits 3 on abort)")
    ap.add_argument("-y", "--yes", action="store_true", help="Non-interactive confirmation (default behavior unless --interactive is passed)")
    ap.add_argument("--non-interactive", action="store_true", help="Force non-interactive mode (overrides --interactive; used by UBT/UAT/CI)")
    args = ap.parse_args()

    if args.list_capabilities:
        sys.exit(cmd_list_capabilities(json_output=args.json_output))

    if args.doctor:
        sys.exit(cmd_doctor(Path(args.uproject) if args.uproject else None, json_output=args.json_output))

    if args.verify_matrix:
        rt_sel = args.runtime or "pbr"
        wb_sel = args.web_backend or "auto"
        rts = VALID_TIER1_RUNTIMES if rt_sel == "all" else (rt_sel,)
        for rt in rts:
            wbs = VALID_WEB_BACKENDS if (wb_sel == "all" and args.target == "wasm" and rt == "scene") else (wb_sel if wb_sel != "all" else "auto",)
            for wb in wbs:
                verify_core_ifdef_matrix(target=args.target, runtime=rt, web_backend=wb)
        return

    if args.explain and not args.uproject:
        sys.exit(cmd_explain_capability(args.explain, None, json_output=args.json_output))

    if args.verify_staged:
        if not args.uproject or not args.receipt:
            ap.error("--verify-staged requires both <Game.uproject> and --receipt <TargetOrJsonExport>")
        rc = verify_staged_containers(
            Path(args.uproject),
            Path(args.verify_staged),
            Path(args.receipt),
            platform=args.platform,
            json_output=args.json_output,
            custom_config=args.custom_config,
            skip_iostore=bool(args.skip_iostore),
        )
        sys.exit(rc)

    if args.verify_cooked:
        if not args.uproject or not args.receipt:
            ap.error("--verify-cooked requires both <Game.uproject> and --receipt <TargetOrJsonExport>")
        rc = verify_cooked_dependencies(
            Path(args.uproject),
            Path(args.verify_cooked),
            Path(args.receipt),
            platform=args.platform,
            json_output=args.json_output,
            cli_build_as_library=bool(args.build_as_library),
            custom_config=args.custom_config,
            skip_iostore=bool(args.skip_iostore),
        )
        sys.exit(rc)

    if args.generate_uht_denylist:
        if not args.uproject:
            ap.error("--generate-uht-denylist requires <Game.uproject>")
        rc = generate_uht_deny_list(
            Path(args.uproject),
            out_path=Path(args.generate_uht_denylist),
            cooked_dir=Path(args.cooked) if args.cooked else None,
            platform=args.platform,
            pin_types=args.pin_type,
            preserve_file=Path(args.preserve_types_file) if args.preserve_types_file else None,
            dry_run=bool(args.dry_run),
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
        sys.exit(cmd_status(uproject_path, platform_filter=args.platform, json_output=args.json_output, build_as_library=bool(args.build_as_library)))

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
        cli_build_as_library=bool(args.build_as_library),
    )

    if args.runtime in VALID_TIER1_RUNTIMES:
        analysis["config"]["Tier1Runtime"] = args.runtime
    elif args.runtime == "all":
        fail_config("--runtime all is only valid with --verify-matrix; choose --runtime pbr or --runtime scene.")
    if args.web_backend in VALID_WEB_BACKENDS:
        analysis["config"]["WebBackend"] = args.web_backend
    elif args.web_backend == "all":
        fail_config("--web-backend all is only valid with --verify-matrix; choose --web-backend auto, webgpu, or webgl2.")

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
            "tier1Runtime": analysis["config"].get("Tier1Runtime", "pbr"),
            **({"webBackend": analysis["config"].get("WebBackend", "auto")} if (args.target == "wasm" and analysis["config"].get("Tier1Runtime") == "scene") else {}),
            "buildAsLibrary": bool(args.build_as_library or analysis.get("buildAsLibrary")),
            "outDir": str(out_path),
            "outAction": action,
            "coreDefines": analysis["coreDefines"],
            "sideModules": analysis["sideModules"],
            "androidPermissions": analysis["androidPermissions"],
        }
        if args.json_output:
            print(json.dumps(preview, indent=2))
        else:
            wb_str = f" webBackend={preview['webBackend']}" if "webBackend" in preview else ""
            print(f"[UE59 AutoTrim DRY-RUN] target={args.target} runtime={preview['tier1Runtime']}{wb_str} library={preview['buildAsLibrary']} out={out_path} action={action}")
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
                cli_build_as_library=bool(args.build_as_library),
            )
            if args.runtime in VALID_TIER1_RUNTIMES:
                analysis["config"]["Tier1Runtime"] = args.runtime
            if args.web_backend in VALID_WEB_BACKENDS:
                analysis["config"]["WebBackend"] = args.web_backend
    else:
        if not args.json_output:
            print_developer_awareness_notice(analysis)

    report = build_bare_minimum(
        analysis,
        out_path,
        write_ubt_profile=bool(args.write_ubt_profile and not args.no_write_ubt_profile),
        target=args.target,
        build_as_library=bool(args.build_as_library or analysis.get("buildAsLibrary")),
        library_assets=Path(args.library_assets).resolve() if args.library_assets else None,
        library_framework_name=args.library_framework_name,
    )
    if args.json_output:
        print(json.dumps(report, indent=2))
    else:
        print_audit(analysis, report["build"])


if __name__ == "__main__":
    main()
