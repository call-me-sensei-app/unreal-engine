// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The WebGPU RHI. Builds for Win64 (on Dawn, run with -PlatformRHI=Wasm)
// and for Wasm (on the browser's WebGPU through emdawnwebgpu).

using UnrealBuildTool;

public class WebGPURHI : ModuleRules
{
	public WebGPURHI(ReadOnlyTargetRules Target) : base(Target)
	{
		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"RHI",
			"RenderCore",
			"RHICore",
			"WebGPU",
		});
		PublicDependencyModuleNames.Add("RHI");

		if (Target.Platform == UnrealTargetPlatform.Wasm)
		{
			bool bStripOodle = Target.bStripOodleData || Target.WasmPlatform.bStripOodleData;
			PrivateDefinitions.Add(bStripOodle ? "UE_WASM_OODLE_STUB=1" : "UE_WASM_OODLE_STUB=0");
		}
	}
}
