// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.Linq;

public class PreLoadScreen : ModuleRules
{
	public PreLoadScreen(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;

		PublicDependencyModuleNames.AddRange(
			new string[] {
					"Engine",
					"ApplicationCore",
					"Analytics",
					"AnalyticsET",
				}
		);

		bool bUseLeanMobileRuntime = (Target.Platform == UnrealTargetPlatform.Android
				&& Target.GlobalDefinitions.Contains("UE_ANDROID_LEAN_RUNTIME=1"))
			|| ((Target.Platform == UnrealTargetPlatform.Android || Target.Platform == UnrealTargetPlatform.IOS || Target.Platform == UnrealTargetPlatform.Wasm)
				&& Target.GlobalDefinitions.Contains("UE_MOBILE_LEAN_RUNTIME=1"));
		PublicDefinitions.Add("UE_PRELOADSCREEN_WITH_BUILDPATCHSERVICES=" + (bUseLeanMobileRuntime ? "0" : "1"));

		PrivateDependencyModuleNames.AddRange(
			new string[] {
					"Core",
					"InputCore",
					"RenderCore",
					"CoreUObject",
					"RHI",
					"Slate",
					"SlateCore",
					"Projects",
			}
		);
		if (!bUseLeanMobileRuntime)
		{
			PrivateDependencyModuleNames.Add("BuildPatchServices");
		}


		//Need to make sure Android has Launch module so it can find and process AndroidEventManager events
		if (Target.Platform == UnrealTargetPlatform.Android)
		{
			PrivateIncludePathModuleNames.AddRange(
				new string[] {
					"Launch"
				}
			);
		}


		CppCompileWarningSettings.UnsafeTypeCastWarningLevel = WarningLevel.Error;
	}
}
