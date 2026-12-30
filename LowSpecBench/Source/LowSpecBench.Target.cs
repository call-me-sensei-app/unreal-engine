// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.Collections.Generic;

public class LowSpecBenchTarget : TargetRules
{
	public LowSpecBenchTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.V8;
		IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_9;
		string OverrideProfile = System.Environment.GetEnvironmentVariable("UE_TRIM_PROFILE");
		if (!string.IsNullOrEmpty(OverrideProfile))
		{
			ApplyTrimProfile(OverrideProfile);
		}
		else
		{
			ApplyAutoTrimProfile();
		}
		bWriteSizeReport = true;
		ExtraModuleNames.Add("LowSpecBench");
	}
}
