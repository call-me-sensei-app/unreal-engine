// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
public class SkeletalMeshEditor : ModuleRules
{
	public SkeletalMeshEditor(ReadOnlyTargetRules Target) : base(Target)
	{
        PublicDependencyModuleNames.AddRange(
            new string[] {
                "AsyncFunctionResult",
                "Persona",
                "ToolsetCore",
            }
        );

        PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"CoreUObject",
				"Engine",
				"RenderAssets",
                "InputCore",
				"Slate",
				"SlateCore",
				"EditorFramework",
				"EditorInteractiveToolsFramework",
                "UnrealEd",
                "SkeletonEditor",
                "Kismet",
                "KismetWidgets",
                "ActorPickerMode",
                "SceneDepthPickerMode",
                "MainFrame",
                "DesktopPlatform",
                "PropertyEditor",
                "RHI",
                "ClothingSystemRuntimeCommon",
                "ClothingSystemEditorInterface",
				"ClothingSystemRuntimeInterface",
				"SkeletalMeshUtilitiesCommon",
				"ToolMenus",
				"EditorSubsystem",
				"StatusBar",
				"PhysicsUtilities",
				"InterchangeCore",
				"InterchangeEngine",
				"WorkspaceMenuStructure",
				"TypedElementRuntime",
				"AnimationCore",
				"AnimGraphRuntime",
				"AnimGraph",
				"AssetTools",
				"MeshDescription",
				"MeshReductionInterface",
				"SkeletalMeshDescription",
				"StaticMeshDescription"
			}
		);
	}
}
