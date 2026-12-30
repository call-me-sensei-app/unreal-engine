// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.Linq;

public class Renderer : ModuleRules
{
	public Renderer(ReadOnlyTargetRules Target) : base(Target)
	{
		PrivateIncludePaths.AddRange(
			new string[] {
				EngineDirectory + "/Shaders/Private", // For HaltonUtilities.ush
			}
		);

		PrivateIncludePathModuleNames.Add("Shaders");

		PublicDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"Engine",
			}
		);

        if (Target.bBuildEditor == true)
        {
			PrivateDependencyModuleNames.AddRange(
				new string[] {
					"TargetPlatform",
					"GeometryCore",
					"NaniteUtilities",
				}
			);
        }

        // Renderer module builds faster without unity
        // Non-unity also provides faster iteration
		// Not enabled by default as it might harm full rebuild times without XGE
        //bFasterWithoutUnity = true;

        MinFilesUsingPrecompiledHeaderOverride = 4;

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"CoreUObject",
				"ApplicationCore",
				"RenderCore",
				"ImageWriteQueue",
				"RHI",
				"MaterialShaderQualitySettings",
				"StateStream",
				"TraceLog",
			}
		);

        PrivateIncludePathModuleNames.AddRange(new string[] { "HeadMountedDisplay" });
        if (Target.bCompileVR)
        {
            DynamicallyLoadedModuleNames.AddRange(new string[] { "HeadMountedDisplay" });
        }
		PrivateIncludePathModuleNames.AddRange(new string[] { "EyeTracker" });
		bool bUseLeanMobileRuntime = (Target.Platform == UnrealTargetPlatform.Android
				&& Target.GlobalDefinitions.Contains("UE_ANDROID_LEAN_RUNTIME=1"))
			|| ((Target.Platform == UnrealTargetPlatform.Android || Target.Platform == UnrealTargetPlatform.IOS || Target.Platform == UnrealTargetPlatform.Wasm)
				&& Target.GlobalDefinitions.Contains("UE_MOBILE_LEAN_RUNTIME=1"));
		if (!bUseLeanMobileRuntime && Target.bCompileVR)
		{
			DynamicallyLoadedModuleNames.AddRange(new string[] { "EyeTracker" });
		}

		PrivateDefinitions.Add(string.Format("UE_MOBILE_FORWARD_ONLY_RENDERER={0}", Target.bCompileMobileForwardOnlyRenderer ? 1 : 0));

		// TessellationTable.bin (~254 KiB) is only used by Nanite rasterization (FTessellationTableResources::InitRHI
		// checks DoesPlatformSupportNanite). Mobile forward-only builds never run Nanite.
		if (!Target.bCompileMobileForwardOnlyRenderer && Target.bCompileNanite)
		{
			RuntimeDependencies.Add("$(EngineDir)/Content/Renderer/TessellationTable.bin");
		}
	}
}
