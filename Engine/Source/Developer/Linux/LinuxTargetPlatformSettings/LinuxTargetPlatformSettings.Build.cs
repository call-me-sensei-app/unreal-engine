// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class LinuxTargetPlatformSettings : ModuleRules
{
    public LinuxTargetPlatformSettings(ReadOnlyTargetRules Target) : base(Target)
	{
        BinariesSubFolder = "Linux";
		// We need a short name here since this can run afoul very easily of the `MAX_PATH` limit when
		// combined with building other targets that make use of this.
		ShortName = "LinuxTPSet";

		PrivateDependencyModuleNames.AddRange(
            new string[] {
				"Core",
				"CoreUObject",
				"TargetPlatform",
				"DesktopPlatform",
				"Projects"
			}
        );

		// Only a target with Slate can show the settings page
		if (Target.bUsesSlate)
		{
			PrivateDefinitions.Add("LINUX_TARGET_WITH_SETTINGS_PAGE=1");
			PrivateIncludePathModuleNames.Add("Settings");
		}
		else
		{
			PrivateDefinitions.Add("LINUX_TARGET_WITH_SETTINGS_PAGE=0");
		}

		if (Target.bCompileAgainstEngine)
		{
			PublicIncludePathModuleNames.Add("Engine");
			PrivateDependencyModuleNames.Add("Engine");
			PrivateIncludePathModuleNames.Add("TextureCompressor");
		}

		if (Target.bCompileAgainstEditor)
		{
			PrivateIncludePathModuleNames.Add("LinuxArm64TargetPlatformControls");
		}
	}
}
