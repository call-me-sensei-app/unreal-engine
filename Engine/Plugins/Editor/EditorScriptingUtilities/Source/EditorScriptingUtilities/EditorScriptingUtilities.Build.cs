// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
using UnrealBuildTool;

namespace UnrealBuildTool.Rules
{
	public class EditorScriptingUtilities : ModuleRules
	{
		public EditorScriptingUtilities(ReadOnlyTargetRules Target) : base(Target)
		{
			PublicDependencyModuleNames.AddRange(
				new string[] {
					"AssetRegistry",
					"Core",
					"CoreUObject",
					"Engine",
					"RenderAssets",
					"StaticMeshEditor",
				}
			);

			PrivateDependencyModuleNames.AddRange(
				new string[] {
					"AIGraph",               // UAIGraph / UAIGraphNode (subnode-aware paste)
					"AssetTools",
					"BlueprintGraph",
					"Kismet",                // FBlueprintEditorUtils (link)
					"MainFrame",
					"MeshDescription",
					"RawMesh",
					"Slate",
					"SlateCore",
					"StaticMeshDescription",
					"EditorFramework",
					"UnrealEd",
                    "SkeletalMeshUtilitiesCommon",
                    "LevelEditor",
					"SkeletalMeshEditor",
					"PhysicsCore",
					"PhysicsUtilities",
                }
            );
		}
	}
}
