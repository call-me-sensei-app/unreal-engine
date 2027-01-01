// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	public class EnhancedInput : ModuleRules
	{
        public EnhancedInput(ReadOnlyTargetRules Target) : base(Target)
        {
			// Uncomment this line to make for easier debugging
	        //OptimizeCode = CodeOptimization.Never;
	        
			PublicDependencyModuleNames.AddRange([
				"GameplayTags",
			]);

            PrivateDependencyModuleNames.AddRange([
                "ApplicationCore",
				"Core",
				"CoreUObject",
                "Engine",
				"InputCore",
				"Slate",
                "SlateCore",
                "DeveloperSettings",
            ]);
		}
	}
}
