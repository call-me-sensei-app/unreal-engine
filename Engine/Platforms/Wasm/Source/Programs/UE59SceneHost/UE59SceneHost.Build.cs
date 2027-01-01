// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class UE59SceneHost : ModuleRules
{
	public UE59SceneHost(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicIncludePathModuleNames.Add("Launch");
		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"ApplicationCore",
			"Projects",
			"RHI",
			"RenderCore",
			"WebGPURHI",
			"WebGPU",
			"WebGL2RHI"
		});
	}
}
