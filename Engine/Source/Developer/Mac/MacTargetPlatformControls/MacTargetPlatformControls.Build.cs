// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class MacTargetPlatformControls : ModuleRules
{
	public MacTargetPlatformControls(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;

		SDKVersionRelevantPlatforms.Add(UnrealTargetPlatform.Mac);

		// We need a short name here since this can run afoul very easily of the `MAX_PATH` limit when
		// combined with building other targets that make use of this.
		ShortName = "MacTPCon";

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"CoreUObject",
				"TargetPlatform",
				"DesktopPlatform",
				"MacTargetPlatformSettings"
			}
		);

		if (Target.bCompileAgainstEngine)
		{
            PublicIncludePathModuleNames.Add("Engine");
            PrivateDependencyModuleNames.AddRange(
                new string[] {
                    "Engine",
                    "CookedEditor",
                }
            );
			PrivateIncludePathModuleNames.Add("TextureCompressor");
		}
	}
}
