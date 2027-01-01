// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Minimal real Unreal Engine 5.9 WebGPU seed target (Core + ApplicationCore + RHI + RenderCore + WebGPURHI, no CoreUObject/Engine).

using EpicGames.Core;
using UnrealBuildBase;
using UnrealBuildTool;

[SupportedPlatforms("Wasm", "Win64")]
public class UE59WebSeedTarget : TargetRules
{
	public UE59WebSeedTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Program;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		LinkType = TargetLinkType.Monolithic;
		LaunchModuleName = "UE59WebSeed";

		bBuildDeveloperTools = false;
		bBuildWithEditorOnlyData = false;
		bCompileAgainstEngine = false;
		bCompileAgainstCoreUObject = false;
		bCompileAgainstApplicationCore = true;
		bCompileICU = false;
		bIsBuildingConsoleApplication = true;
		bUseLoggingInShipping = false;
		bNeedsExtraShaderFormats = true;

		// Floor 0 boundary enforcement (UE6 DisallowedModules): refuse Engine/Renderer/Slate/Chaos/Editor modules at UBT graph time.
		DisallowedModules.UnionWith(new[]
		{
			"Engine",
			"Renderer",
			"Slate",
			"SlateCore",
			"SlateFileDialogs",
			"SlateFontDialog",
			"Settings",
			"Chaos",
			"PhysicsCore",
			"UnrealEd",
		});
		DisallowedModuleDirectories.Add(DirectoryReference.Combine(Unreal.EngineDirectory, "Source", "Editor"));

		if (Target.Platform.ToString() == "Wasm")
		{
			OptimizationLevel = OptimizationMode.Size;
			WasmPlatform.bHonorSizeOptimization = true;
			WasmPlatform.LinkOptimization = "-Oz";
			WasmPlatform.LTO = "full";
			WasmPlatform.bAggressiveBinaryenSize = true;
			WasmPlatform.bStripOodleData = true;
			WasmPlatform.bModernWasmISA = true;
			WasmPlatform.bNoLongjmp = true;
			WasmPlatform.bNoStaticDestructorsNone = true;
			WasmPlatform.bClosureCompiler = true;
			WasmPlatform.InitialMemoryMB = 64;
			WasmPlatform.MaximumMemoryMB = 256;
			WasmPlatform.PthreadPoolSize = "1";
			GlobalDefinitions.Add("UE_WITH_CVAR_HELP_TEXT=0");

			string IniPath = System.IO.Path.Combine(UnrealBuildBase.Unreal.EngineDirectory.FullName, "Platforms", "Wasm", "Config", "DataDrivenPlatformInfo.ini").Replace(System.IO.Path.DirectorySeparatorChar, '/');
			WasmPlatform.ExtraLinkArgs = "--embed-file \"" + IniPath.Replace("\\", "\\\\", System.StringComparison.Ordinal).Replace("\"", "\\\"", System.StringComparison.Ordinal) + "@/Engine/Platforms/Wasm/Config/DataDrivenPlatformInfo.ini\"";
		}
	}
}
