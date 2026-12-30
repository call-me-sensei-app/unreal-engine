// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The Wasm RHI loader (Private/WasmDynamicRHI.cpp) creates the WebGPU RHI.

using UnrealBuildTool;

public class RHI_Wasm : RHI
{
	public RHI_Wasm(ReadOnlyTargetRules Target) : base(Target)
	{
		if (Target.Type != TargetType.Server)
		{
			DynamicallyLoadedModuleNames.Add("WebGPURHI");
			if (Target.WasmPlatform.bCompileWebGL2Fallback)
			{
				DynamicallyLoadedModuleNames.Add("WebGL2RHI");
			}
		}
	}
}
