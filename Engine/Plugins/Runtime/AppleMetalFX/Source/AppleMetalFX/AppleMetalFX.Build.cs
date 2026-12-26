// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.IO;
using UnrealBuildTool;

public class AppleMetalFX : ModuleRules
{
	public AppleMetalFX(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;
		bRequiresPlatformSDK = true;

		PrivateIncludePaths.AddRange(new string[]
		{
			Path.Combine(GetModuleDirectory("Renderer"), "Private"),
		});

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"Engine",
			"RenderCore",
			"RHI",
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"CoreUObject",
			"MetalRHI",
			"Projects",
			"Renderer",
		});

		AddEngineThirdPartyPrivateStaticDependencies(Target, "MetalCPP");

		PublicWeakFrameworks.Add("Metal");
		PublicWeakFrameworks.Add("MetalFX");
	}
}
