// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Main() for Wasm (Private/LaunchWasm.cpp).

using UnrealBuildTool;

public class Launch_Wasm : Launch
{
	public Launch_Wasm(ReadOnlyTargetRules Target) : base(Target)
	{
		// The browser's audio device (BaseWasmEngine.ini [Audio] AudioMixerModuleName)
		if (Target.Type != TargetType.Server)
		{
			if (Target.bCompileAudio && Target.bCompileAudioMixer)
			{
				DynamicallyLoadedModuleNames.Add("AudioMixerWebAudio");
			}
			// The page bridge (Engine/Platforms/Wasm/Source/Runtime/WasmPage)
			PrivateDependencyModuleNames.Add("WasmPage");
		}
	}
}
