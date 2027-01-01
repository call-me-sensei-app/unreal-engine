// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using UnrealBuildBase;
using UnrealBuildTool;

[SupportedPlatforms("Mac")]
public class UE59Layer1TestTarget : TargetRules
{
	public UE59Layer1TestTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Program;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		LinkType = TargetLinkType.Monolithic;
		LaunchModuleName = "UE59Layer1Test";

		bBuildDeveloperTools = false;
		bBuildWithEditorOnlyData = false;
		bCompileAgainstEngine = false;
		bCompileAgainstCoreUObject = true;
		bCompileAgainstApplicationCore = true;
		bUsesSlate = false;
		bCompileICU = false;
		bIsBuildingConsoleApplication = true;
		bUseLoggingInShipping = true;

		// Explicitly link MetalRHI without Engine (UE6 bdd4c4359 + UEBuildApple.cs)
		ExtraModuleNames.Add("MetalRHI");

		// Strict Layer 1 boundary enforcement (UE6 DisallowedModules): ZERO Engine / Renderer / Slate / Chaos / Editor / MeshBuild
		DisallowedModules.UnionWith(new[]
		{
			"Engine",
			"Renderer",
			"Slate",
			"SlateCore",
			"SlateFileDialogs",
			"SlateFontDialog",
			"Settings",
			"Chaos",
			"PhysicsCore",
			"UnrealEd",
			"MeshBuild",
		});
		DisallowedModuleDirectories.Add(DirectoryReference.Combine(Unreal.EngineDirectory, "Source", "Editor"));
	}
}
