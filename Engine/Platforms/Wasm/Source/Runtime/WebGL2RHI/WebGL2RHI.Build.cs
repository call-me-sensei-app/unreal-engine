// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The WebGL2 (OpenGL ES 3.0) fallback RHI for Wasm browsers without WebGPU.

using UnrealBuildTool;

public class WebGL2RHI : ModuleRules
{
	public WebGL2RHI(ReadOnlyTargetRules Target) : base(Target)
	{
		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"RHI",
			"RenderCore",
			"RHICore",
		});
		PublicDependencyModuleNames.Add("RHI");

		if (Target.Platform == UnrealTargetPlatform.Wasm)
		{
			PublicSystemLibraries.Add("-sUSE_WEBGL2=1");
			PublicSystemLibraries.Add("-sMAX_WEBGL_VERSION=2");
			PublicSystemLibraries.Add("-sMIN_WEBGL_VERSION=2");
		}
	}
}
