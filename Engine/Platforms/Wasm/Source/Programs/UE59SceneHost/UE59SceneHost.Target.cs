// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Floor 0 real Unreal Engine 5.9 RHI/RenderCore Web scene runtime (Core + ApplicationCore + RHI + RenderCore + WebGPURHI + WebGL2RHI).
// Single-threaded (zero pthreads / SharedArrayBuffer / COOP / COEP) with minimal filesystem and automatic WebGPU -> WebGL2 fallback.

using EpicGames.Core;
using UnrealBuildBase;
using UnrealBuildTool;

[SupportedPlatforms("Wasm")]
public class UE59SceneHostTarget : TargetRules
{
	public UE59SceneHostTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Program;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		LinkType = TargetLinkType.Monolithic;
		LaunchModuleName = "UE59SceneHost";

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
			WasmPlatform.bNoPthread = true;
			WasmPlatform.bMinimalFileSystem = true;
			WasmPlatform.bCompileWebGL2Fallback = true;
			WasmPlatform.LinkOptimization = "-Oz";
			WasmPlatform.LTO = "full";
			WasmPlatform.bAggressiveBinaryenSize = true;
			WasmPlatform.bStripOodleData = true;
			WasmPlatform.bModernWasmISA = false;
			WasmPlatform.bNoLongjmp = true;
			WasmPlatform.bNoStaticDestructorsNone = true;
			WasmPlatform.bClosureCompiler = true;
			WasmPlatform.InitialMemoryMB = 32;
			WasmPlatform.MaximumMemoryMB = 512;
			WasmPlatform.ExtraLinkArgs = "-sEXPORT_ES6=1 -sINVOKE_RUN=0 -sEXPORTED_FUNCTIONS=['_main','_malloc','_free']";
			GlobalDefinitions.Add("UE_WITH_CVAR_HELP_TEXT=0");
		}
	}
}
