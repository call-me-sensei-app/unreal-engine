// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class DesktopPlatform : ModuleRules
{
	public DesktopPlatform(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;

		PrivateIncludePathModuleNames.AddRange(
			new string[] {
				"DerivedDataCache",
				"LauncherPlatform"
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"ApplicationCore",
				"Json"
			}
		);
		
		// The file and font dialogs of Linux and of the null platform are Slate windows
		if (Target.bUsesSlate)
		{
			PrivateDefinitions.Add("DESKTOP_PLATFORM_WITH_SLATE=1");
			PrivateIncludePathModuleNames.AddRange(
				new string[] {
					"SlateFileDialogs",
					"SlateFontDialog",
				}
			);
		}
		else
		{
			PrivateDefinitions.Add("DESKTOP_PLATFORM_WITH_SLATE=0");
		}

		if (Target.IsInPlatformGroup(UnrealPlatformGroup.Linux))
		{
			if (Target.Type == TargetType.Editor && Target.bUsesSlate)
			{
				DynamicallyLoadedModuleNames.Add("SlateFontDialog");
			}

			if (Target.bCompileAgainstCoreUObject && Target.bUsesSlate)
			{
				DynamicallyLoadedModuleNames.Add("SlateFileDialogs");
			}

			AddEngineThirdPartyPrivateStaticDependencies(Target, "SDL3");
		}

		CppCompileWarningSettings.UnsafeTypeCastWarningLevel = WarningLevel.Error;
	}
}
