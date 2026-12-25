---
name: ue59-auto-trim
description: Cross-platform UE 5.9 build-time Tree-Growing (Tier 1 < 100 KB UnrealNano for Web/Android/iOS/macOS/Linux) and Tree-Shaking (Tier 2 full UE C++ UBT ApplyAutoTrimProfile() for Wasm/Android/iOS/Mac/Win64/Linux/Quest 3). Canonical cross-platform entrypoint to the AutoTrim skill.
---

# UE 5.9 Cross-Platform Auto-Trim & Tree-Growing Skill

Canonical skill instructions live alongside this entrypoint at:
- [`Engine/Platforms/Wasm/Skills/web-auto-tree-shake/SKILL.md`](../../../Platforms/Wasm/Skills/web-auto-tree-shake/SKILL.md)
- Full reference: [`docs/WEB_AUTO_TREE_SHAKING.md`](../../../../docs/WEB_AUTO_TREE_SHAKING.md)
- Tool CLI: [`Engine/Extras/AgentTools/ue59_auto_trim.py`](../../ue59_auto_trim.py)
- JSON Schema: [`Engine/Config/Schemas/AutoTrim.schema.json`](../../../Config/Schemas/AutoTrim.schema.json)

## 3-Command Quick Start
```bash
# 1. Diagnose & analyze (machine-readable --json supported):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --doctor
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --platform Android --analyze-only --json

# 2. Pin dynamic/DLC capabilities or plugins safely (preserves JSONC comments) & refresh UBT profile:
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --pin AUDIO,plugin:ProceduralMeshComponent --save
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --ubt-only --platform Android

# 3. Verify cooked assets against the Shipping receipt (runs automatically in RunUAT.sh BuildCookRun; exits 4 on failure):
python3 Engine/Extras/AgentTools/ue59_auto_trim.py <Game.uproject> --verify-cooked <CookDir> --receipt <Shipping.target>
```
