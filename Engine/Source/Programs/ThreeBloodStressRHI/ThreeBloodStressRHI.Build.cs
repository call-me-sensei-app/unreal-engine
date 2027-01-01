// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class ThreeBloodStressRHI : ModuleRules
{
	public ThreeBloodStressRHI(ReadOnlyTargetRules Target) : base(Target)
	{
		PrivateIncludePathModuleNames.Add("Launch");
		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"ApplicationCore",
			"Projects",
			"RHI",
			"RenderCore",
		});

		if (Target.Platform.ToString() == "Wasm")
		{
			PrivateDependencyModuleNames.AddRange(new string[]
			{
				"WebGPURHI",
				"WebGPU",
			});
		}
		else
		{
			PrivateIncludePathModuleNames.Add("Shaders");
			PrivateDependencyModuleNames.AddRange(new string[]
			{
				"CoreUObject",
				"RHICore",
				"MetalRHI",
			});
			AddEngineThirdPartyPrivateStaticDependencies(Target, "MetalShaderConverter");
		}
	}
}
