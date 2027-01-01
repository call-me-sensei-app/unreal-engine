// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.IO;
using UnrealBuildTool;

public class MetalRHI : ModuleRules
{	
	public MetalRHI(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"ApplicationCore",
				"RHI",
				"RHICore",
				"RenderCore",
				"Projects",
				"TraceLog"
			}
			);

		PrivateIncludePathModuleNames.AddRange(new string[] { "Shaders", "TargetPlatform" });

		if (Target.bCompileAgainstEngine)
		{
			PrivateDependencyModuleNames.AddRange(new string[] { "Engine", "Slate", "SlateCore" });
		}

		PublicIncludePathModuleNames.Add("MetalCPP");

		AddEngineThirdPartyPrivateStaticDependencies(Target,
			"MetalCPP"
		);

        AddEngineThirdPartyPrivateStaticDependencies(Target,
            "MetalShaderConverter"
        );   
		
		PublicWeakFrameworks.Add("Metal");

		if (Target.Platform == UnrealTargetPlatform.Mac)
		{
			PublicFrameworks.Add("QuartzCore");
		}
	}
}
