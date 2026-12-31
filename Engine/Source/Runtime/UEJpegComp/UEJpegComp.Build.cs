// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
using UnrealBuildTool;
using System.IO;

public class UEJpegComp : ModuleRules
{
	public UEJpegComp(ReadOnlyTargetRules Target) : base(Target)
	{
		Type = ModuleType.External;

		bool bWithLib = false;
		bool bStripOodle = Target.bStripOodleData || (Target.Platform == UnrealTargetPlatform.Wasm && Target.WasmPlatform.bStripOodleData);
		if (!bStripOodle)
		{
			if (Target.Platform == UnrealTargetPlatform.Win64 && Target.WindowsPlatform.Architecture != UnrealArch.Arm64)
			{
				string LibPath = Path.Combine(ModuleDirectory, "Lib");
				PublicAdditionalLibraries.Add(Path.Combine(LibPath, "uejpeg_w64.lib"));
				bWithLib = true;
			}
			else if (Target.Platform == UnrealTargetPlatform.Win64 && Target.WindowsPlatform.Architecture == UnrealArch.Arm64)
			{
				string LibPath = Path.Combine(ModuleDirectory, "Lib");
				PublicAdditionalLibraries.Add(Path.Combine(LibPath, "uejpeg_warm64.lib"));
				bWithLib = true;
			}
			else if (Target.Platform == UnrealTargetPlatform.Mac)
			{
				string LibPath = Path.Combine(ModuleDirectory, "Lib");
				PublicAdditionalLibraries.Add(Path.Combine(LibPath, "uejpeg_mac.a"));
				bWithLib = true;
			}
			else if (Target.IsInPlatformGroup(UnrealPlatformGroup.Unix))
			{
				string LibPath = Path.Combine(ModuleDirectory, "Lib/Unix", Target.Architecture.LinuxName);
				PublicAdditionalLibraries.Add(Path.Combine(LibPath, "uejpeg_linux.a"));
				bWithLib = true;
			}
		}

		if (bWithLib)
		{
			PublicSystemIncludePaths.Add(Path.Combine(ModuleDirectory, "Source"));
		}

		PublicDefinitions.Add("WITH_UEJPEG=" + (bWithLib ? '1' : '0'));
	}
}
