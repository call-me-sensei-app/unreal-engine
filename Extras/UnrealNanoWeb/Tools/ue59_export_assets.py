"""
UE 5.9 Headless Asset Exporter for UnrealNanoWeb (runs inside UnrealEditor-Cmd -AgentMode -nullrhi).
Exports real UE 5.9 USkeletalMesh (ASCII FBX), UAnimSequence (ASCII FBX), and UTexture2D (TGA/PNG)
for SKM_Quinn_Simple, SKM_Manny_Simple, their 2K PBR maps (BaseColor/Normal/MRA), and animations.
"""
import os
import unreal

OUT_DIR = os.environ.get("NANO_EXPORT_DIR", os.path.abspath("LowSpecBench/Saved/NanoWeb/ue59_raw_export"))
os.makedirs(OUT_DIR, exist_ok=True)


def export_fbx(asset_path, out_name):
    asset = unreal.load_asset(asset_path)
    if not asset:
        unreal.log_error(f"[NanoExport] Missing asset: {asset_path}")
        return False
    task = unreal.AssetExportTask()
    task.object = asset
    task.filename = os.path.join(OUT_DIR, out_name)
    task.automated = True
    task.prompt = False
    task.replace_identical = True
    opts = unreal.FbxExportOption()
    opts.ascii = True
    opts.level_of_detail = False
    opts.collision = False
    opts.vertex_color = False
    opts.export_morph_targets = False
    task.options = opts
    ok = unreal.Exporter.run_asset_export_task(task)
    unreal.log(f"[NanoExport] FBX {asset_path} -> {task.filename} : {ok}")
    return ok


def export_tex(asset_path, out_name):
    asset = unreal.load_asset(asset_path)
    if not asset:
        unreal.log_error(f"[NanoExport] Missing texture: {asset_path}")
        return False
    task = unreal.AssetExportTask()
    task.object = asset
    task.filename = os.path.join(OUT_DIR, out_name)
    task.automated = True
    task.prompt = False
    task.replace_identical = True
    ok = unreal.Exporter.run_asset_export_task(task)
    unreal.log(f"[NanoExport] TEX {asset_path} -> {task.filename} : {ok}")
    return ok


# 1. Real UE 5.9 Skeletal Meshes
export_fbx("/Game/Characters/Mannequins/Meshes/SKM_Quinn_Simple.SKM_Quinn_Simple", "SKM_Quinn_Simple.fbx")
export_fbx("/Game/Characters/Mannequins/Meshes/SKM_Manny_Simple.SKM_Manny_Simple", "SKM_Manny_Simple.fbx")

# 2. Real UE 5.9 Motion-Captured Skeletal Animations
export_fbx("/Game/Characters/Mannequins/Anims/Unarmed/MM_Idle.MM_Idle", "MM_Idle.fbx")
export_fbx("/Game/Characters/Mannequins/Anims/Unarmed/Attack/MM_Attack_01.MM_Attack_01", "MM_Attack_01.fbx")
export_fbx("/Game/Characters/Mannequins/Anims/Unarmed/Jog/MF_Unarmed_Jog_Fwd.MF_Unarmed_Jog_Fwd", "MF_Unarmed_Jog_Fwd.fbx")

# 3. Real UE 5.9 2K PBR Textures (BaseColor, Normal, Metallic/Roughness/AO)
textures = [
    ("/Game/Characters/Mannequins/Textures/Quinn/T_Quinn_01_D.T_Quinn_01_D", "T_Quinn_01_D.tga"),
    ("/Game/Characters/Mannequins/Textures/Quinn/T_Quinn_01_N.T_Quinn_01_N", "T_Quinn_01_N.tga"),
    ("/Game/Characters/Mannequins/Textures/Quinn/T_Quinn_01_MRA.T_Quinn_01_MRA", "T_Quinn_01_MRA.tga"),
    ("/Game/Characters/Mannequins/Textures/Quinn/T_Quinn_02_D.T_Quinn_02_D", "T_Quinn_02_D.tga"),
    ("/Game/Characters/Mannequins/Textures/Quinn/T_Quinn_02_N.T_Quinn_02_N", "T_Quinn_02_N.tga"),
    ("/Game/Characters/Mannequins/Textures/Quinn/T_Quinn_02_MRA.T_Quinn_02_MRA", "T_Quinn_02_MRA.tga"),
    ("/Game/Characters/Mannequins/Textures/Manny/T_Manny_01_D.T_Manny_01_D", "T_Manny_01_D.tga"),
    ("/Game/Characters/Mannequins/Textures/Manny/T_Manny_01_N.T_Manny_01_N", "T_Manny_01_N.tga"),
    ("/Game/Characters/Mannequins/Textures/Manny/T_Manny_01_MRA.T_Manny_01_MRA", "T_Manny_01_MRA.tga"),
    ("/Game/Characters/Mannequins/Textures/Manny/T_Manny_02_D.T_Manny_02_D", "T_Manny_02_D.tga"),
    ("/Game/Characters/Mannequins/Textures/Manny/T_Manny_02_N.T_Manny_02_N", "T_Manny_02_N.tga"),
    ("/Game/Characters/Mannequins/Textures/Manny/T_Manny_02_MRA.T_Manny_02_MRA", "T_Manny_02_MRA.tga"),
]
for path, fname in textures:
    export_tex(path, fname)

unreal.log("[NanoExport] COMPLETE!")
