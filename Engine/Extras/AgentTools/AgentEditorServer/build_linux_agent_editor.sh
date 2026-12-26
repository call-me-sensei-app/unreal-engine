#!/usr/bin/env bash
# Build the trimmed Linux AgentEditor binary + ShaderCompileWorker using call-me-sensei-app/compiler-toolchain
# (Angelo Clang 24 + ld.lld overlay on top of UE 5.9's LINUX_MULTIARCH_ROOT glibc sysroot).
#
# Usage:
#   export LINUX_MULTIARCH_ROOT=/path/to/v26_clang-20.1.8-rockylinux8
#   export COMPILER_TOOLCHAIN_LLVM_DIR="$HOME/.compiler-toolchain/llvm"
#   ./Engine/Extras/AgentTools/AgentEditorServer/build_linux_agent_editor.sh [Development|DebugGame] [Linux]
#
# Notes:
#   - UE_AGENT_EDITOR_UNIQUE_BUILD=1 (default) produces a fully trimmed Unique-env binary ideal for
#     Blueprint/content-only projects (or pass UE_AGENT_EDITOR_PROJECT=/path/to/My.uproject to compile
#     a C++ project's modules against the same Unique build environment; or set UE_AGENT_EDITOR_UNIQUE_BUILD=0
#     for Shared ABI compatibility with stock UnrealEditor C++ project modules).
#   - TargetType.Editor supports Development and DebugGame (not Shipping).
#   - Linux x86_64 is the supported full deployment platform (PixelStreaming2 excludes LinuxArm64).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENGINE_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"

CONFIG="${1:-Development}"
PLATFORM="${2:-Linux}"

case "$CONFIG" in
    Development|DebugGame) ;;
    *)
        echo "ERROR: Invalid Editor configuration '$CONFIG'. Supported: Development, DebugGame (Shipping is not supported for TargetType.Editor)." >&2
        exit 2
        ;;
esac

case "$PLATFORM" in
    Linux) ;;
    *)
        echo "ERROR: Unsupported platform '$PLATFORM' for AgentEditorServer container. Supported: Linux (x86_64)." >&2
        exit 2
        ;;
esac

if [[ -n "${COMPILER_TOOLCHAIN_LLVM_DIR:-}" ]]; then
    if [[ ! -d "$COMPILER_TOOLCHAIN_LLVM_DIR" ]]; then
        echo "ERROR: COMPILER_TOOLCHAIN_LLVM_DIR='$COMPILER_TOOLCHAIN_LLVM_DIR' does not exist." >&2
        exit 2
    fi
elif [[ -d "$HOME/.compiler-toolchain/llvm/bin" ]]; then
    export COMPILER_TOOLCHAIN_LLVM_DIR="$HOME/.compiler-toolchain/llvm"
elif [[ "${UE_DISABLE_COMPILER_TOOLCHAIN:-0}" != "1" ]]; then
    echo "WARNING: call-me-sensei-app/compiler-toolchain (LLVM/Clang 24 + ld.lld) was not found at ~/.compiler-toolchain/llvm." >&2
    echo "  Install it with:" >&2
    echo "    curl -fsSL https://raw.githubusercontent.com/call-me-sensei-app/compiler-toolchain/main/scripts/install.sh | bash -s -- --version latest --components llvm,shaders --prefix \"\$HOME/.compiler-toolchain\"" >&2
    echo "  Or set COMPILER_TOOLCHAIN_LLVM_DIR=/path/to/llvm (set UE_DISABLE_COMPILER_TOOLCHAIN=1 to silence)." >&2
    if [[ "${UE_REQUIRE_COMPILER_TOOLCHAIN:-0}" == "1" ]]; then
        echo "ERROR: UE_REQUIRE_COMPILER_TOOLCHAIN=1 is set; refusing to build with stock toolchain." >&2
        exit 2
    fi
fi

# Full compile-time trimming via Engine/Config/TrimProfiles/AgentEditor.json (strips CEF3,
# ChaosVD, RewindDebugger, PerfCounters, IoStoreOnDemand, GameplayDebugger, test modules,
# and ~300 unused default Engine plugins).
export UE_AGENT_EDITOR_UNIQUE_BUILD="${UE_AGENT_EDITOR_UNIQUE_BUILD:-1}"

echo "Building AgentEditor ($PLATFORM $CONFIG)..."
echo "  ENGINE_ROOT                 = $ENGINE_ROOT"
echo "  UE_AGENT_EDITOR_UNIQUE_BUILD= $UE_AGENT_EDITOR_UNIQUE_BUILD"
echo "  COMPILER_TOOLCHAIN_LLVM_DIR = ${COMPILER_TOOLCHAIN_LLVM_DIR:-<stock>}"
echo "  LINUX_MULTIARCH_ROOT        = ${LINUX_MULTIARCH_ROOT:-<host/unset>}"
if [[ -n "${COMPILER_TOOLCHAIN_LLVM_DIR:-}" && -x "$COMPILER_TOOLCHAIN_LLVM_DIR/bin/clang++" ]]; then
    echo "  Overlay clang++             = $("$COMPILER_TOOLCHAIN_LLVM_DIR/bin/clang++" --version | head -n 1)"
fi
if [[ -n "${COMPILER_TOOLCHAIN_LLVM_DIR:-}" && -x "$COMPILER_TOOLCHAIN_LLVM_DIR/bin/ld.lld" ]]; then
    echo "  Overlay ld.lld              = $("$COMPILER_TOOLCHAIN_LLVM_DIR/bin/ld.lld" --version | head -n 1)"
fi

HOST_OS="$(uname -s)"
EXTRA_UBT_ARGS=(-WaitMutex -NoHotReload -buildscw)
if [[ -n "${UE_AGENT_EDITOR_PROJECT:-}" ]]; then
    EXTRA_UBT_ARGS+=("-project=$UE_AGENT_EDITOR_PROJECT")
fi

if [[ "$HOST_OS" == "Darwin" ]]; then
    echo "WARNING: Cross-building Linux from Darwin; disabling Linux-only dump_syms via -NoDumpSyms. A Linux host is recommended for production container images." >&2
    BUILD_SH="$ENGINE_ROOT/Engine/Build/BatchFiles/Mac/Build.sh"
    EXTRA_UBT_ARGS+=(-NoDumpSyms)
else
    BUILD_SH="$ENGINE_ROOT/Engine/Build/BatchFiles/Linux/Build.sh"
fi

"$BUILD_SH" AgentEditor "$PLATFORM" "$CONFIG" "${EXTRA_UBT_ARGS[@]}"

OUT_BIN="$ENGINE_ROOT/Engine/Binaries/$PLATFORM/AgentEditor"
if [[ "$CONFIG" != "Development" ]]; then
    OUT_BIN="$ENGINE_ROOT/Engine/Binaries/$PLATFORM/AgentEditor-$PLATFORM-$CONFIG"
fi
SCW_BIN="$ENGINE_ROOT/Engine/Binaries/$PLATFORM/ShaderCompileWorker"

if [[ ! -x "$OUT_BIN" ]]; then
    echo "ERROR: Expected AgentEditor binary not found at $OUT_BIN" >&2
    exit 1
fi
if [[ ! -x "$SCW_BIN" ]]; then
    echo "WARNING: ShaderCompileWorker not found at $SCW_BIN; cold shader compilation inside the container may fail." >&2
fi

echo "Built trimmed AgentEditor binary: $OUT_BIN"
