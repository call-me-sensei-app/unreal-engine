"""Exports the 12 real UE 5.9 2K PBR TGA maps first (zero AnimationData dependency), then attempts the 3 animations."""
import os
import unreal

OUT_DIR = os.environ.get("NANO_EXPORT_DIR", os.path.abspath("LowSpecBench/Saved/NanoWeb/ue59_raw_export"))
os.makedirs(OUT_DIR, exist_ok=True)

def export_tex(asset_path, out_name):
    asset = unreal.load_asset(asset_path)
    if not asset:
        unreal.log_error(f"[NanoExport] Missing tex: {asset_path}")
        return False
    task = unreal.AssetExportTask()
    task.object = asset
    task.filename = os.path.join(OUT_DIR, out_name)
    task.automated = True
    task.prompt = False
    task.replace_identical = True
    ok = unreal.Exporter.run_asset_export_task(task)
    unreal.log(f"[NanoExport] TEX {out_name} : {ok}")
    return ok

def export_fbx(asset_path, out_name):
    asset = unreal.load_asset(asset_path)
    if not asset:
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
    task.options = opts
    ok = unreal.Exporter.run_asset_export_task(task)
    unreal.log(f"[NanoExport] ANIM {out_name} : {ok}")
    return ok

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

for path, fname in [
    ("/Game/Characters/Mannequins/Anims/Unarmed/MM_Idle.MM_Idle", "MM_Idle.fbx"),
    ("/Game/Characters/Mannequins/Anims/Unarmed/Attack/MM_Attack_01.MM_Attack_01", "MM_Attack_01.fbx"),
    ("/Game/Characters/Mannequins/Anims/Unarmed/Jog/MF_Unarmed_Jog_Fwd.MF_Unarmed_Jog_Fwd", "MF_Unarmed_Jog_Fwd.fbx"),
]:
    export_fbx(path, fname)

unreal.log("[NanoExport] TEX+ANIM DONE")
