// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class PhysicsAsyncInput : ModuleRules
{
	public PhysicsAsyncInput(ReadOnlyTargetRules Target) : base(Target)
	{
		// Uncomment this line to make for easier debugging
	    //OptimizeCode = CodeOptimization.Never;

		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"ApplicationCore",
				"Core",
				"CoreUObject",
				"DeveloperSettings",
				"Engine",
				"EnhancedInput",
				"InputCore",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"Chaos",
				"PhysicsCore",
			}
		);
	}
}
