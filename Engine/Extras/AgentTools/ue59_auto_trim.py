#!/usr/bin/env python3
"""
Cross-platform entrypoint for UE 5.9 Build-Time Auto-Trim & Tree-Growing Compiler.
Delegates directly to Extras/UnrealNanoWeb/Tools/ue59_auto_tree_shake.py so Web (Wasm)
and Non-Web (Android, iOS, macOS, Win64, Linux, Quest 3) share one identical analyzer,
config contract (Config/AutoTrim.json / Config/WebTreeShake.json), and two-tier workflow.
"""

from __future__ import annotations

import runpy
from pathlib import Path

TARGET = Path(__file__).resolve().parents[3] / "Extras" / "UnrealNanoWeb" / "Tools" / "ue59_auto_tree_shake.py"
if __name__ == "__main__":
    runpy.run_path(str(TARGET), run_name="__main__")
