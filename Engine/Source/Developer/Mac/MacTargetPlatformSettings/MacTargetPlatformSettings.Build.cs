// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class MacTargetPlatformSettings : ModuleRules
{
	public MacTargetPlatformSettings(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;
		
		// We need a short name here since this can run afoul very easily of the `MAX_PATH` limit when
		// combined with building other targets that make use of this.
		ShortName = "MacTPSet";

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"CoreUObject",
				"TargetPlatform",
				"DesktopPlatform"
			}
		);

		// Only a target with Slate can show the settings page
		if (Target.bUsesSlate)
		{
			PrivateDefinitions.Add("MAC_TARGET_WITH_SETTINGS_PAGE=1");
			PrivateIncludePathModuleNames.Add("Settings");
		}
		else
		{
			PrivateDefinitions.Add("MAC_TARGET_WITH_SETTINGS_PAGE=0");
		}

		if (Target.bCompileAgainstEngine)
		{  
            PublicDependencyModuleNames.AddRange(
                new string[] {
                    "CookedEditor",
					"RHI",
                }
            );
            PrivateDependencyModuleNames.Add("Engine");
			PrivateIncludePathModuleNames.Add("TextureCompressor");
		}
	}
}
