// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.IO;
using System.Linq;

public class AnimGraphRuntime : ModuleRules
{
	public AnimGraphRuntime(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange(
			new string[] { 
				"Core", 
				"CoreUObject", 
				"Engine",
                "AnimationCore",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"TraceLog",
			}
		);

        SetupModulePhysicsSupport(Target);

		// External users of this library do not need to know about Eigen.
        AddEngineThirdPartyPrivateStaticDependencies(Target,
                "Eigen"
                );

		bool bUseLeanMobileRuntime = (Target.Platform == UnrealTargetPlatform.Android
				&& Target.GlobalDefinitions.Contains("UE_ANDROID_LEAN_RUNTIME=1"))
			|| ((Target.Platform == UnrealTargetPlatform.Android || Target.Platform == UnrealTargetPlatform.IOS || Target.Platform == UnrealTargetPlatform.Wasm)
				&& Target.GlobalDefinitions.Contains("UE_MOBILE_LEAN_RUNTIME=1"));
		if (!bUseLeanMobileRuntime)
		{
			PublicDependencyModuleNames.AddRange(
				new string[] {
					"GeometryCollectionEngine",
				}
			);
		}
    }
}
