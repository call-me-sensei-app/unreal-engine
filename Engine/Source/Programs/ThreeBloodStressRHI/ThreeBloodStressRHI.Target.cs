// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Floor 0 Real Unreal Engine 5.9 RHI/RenderCore benchmark replicating ThreeNativeHQ/threeblood stress scene
// on both Browser Wasm (WebGPURHI) and Native macOS arm64 (MetalRHI).

using EpicGames.Core;
using UnrealBuildBase;
using UnrealBuildTool;

[SupportedPlatforms("Wasm", "Mac")]
public class ThreeBloodStressRHITarget : TargetRules
{
	public ThreeBloodStressRHITarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Program;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		LinkType = TargetLinkType.Monolithic;
		LaunchModuleName = "ThreeBloodStressRHI";

		bBuildDeveloperTools = false;
		bBuildWithEditorOnlyData = false;
		bCompileAgainstEngine = false;
		bCompileAgainstApplicationCore = true;
		bCompileICU = false;
		bIsBuildingConsoleApplication = true;
		bNeedsExtraShaderFormats = true;
		OptimizationLevel = OptimizationMode.Speed;

		// Strict Floor 0 boundary enforcement: zero Engine/Renderer/Slate/Chaos/Editor.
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
			bCompileAgainstCoreUObject = false;
			bUseLoggingInShipping = false;
			WasmPlatform.bHonorSizeOptimization = false;
			WasmPlatform.bNoPthread = true;
			WasmPlatform.bMinimalFileSystem = true;
			WasmPlatform.bCompileWebGL2Fallback = false;
			WasmPlatform.LinkOptimization = "-O3";
			WasmPlatform.LTO = "thin";
			WasmPlatform.bAggressiveBinaryenSize = false;
			WasmPlatform.bStripOodleData = true;
			WasmPlatform.bModernWasmISA = true;
			WasmPlatform.bNoLongjmp = true;
			WasmPlatform.bNoStaticDestructorsNone = true;
			WasmPlatform.bClosureCompiler = false;
			WasmPlatform.InitialMemoryMB = 64;
			WasmPlatform.MaximumMemoryMB = 512;
			WasmPlatform.ExtraLinkArgs = "-sEXPORT_ES6=1 -sINVOKE_RUN=0 -sEXPORTED_FUNCTIONS=['_main','_malloc','_free']";
			GlobalDefinitions.Add("UE_WITH_CVAR_HELP_TEXT=0");
		}
		else
		{
			bCompileAgainstCoreUObject = true;
			bUsesSlate = false;
			bUseLoggingInShipping = true;
			ExtraModuleNames.Add("MetalRHI");
		}
	}
}
