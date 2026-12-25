// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The page bridge. The engine tells the page (Build/Template) when the game is ready ('ue-ready'), when the first
// frame after the startup level is presented ('ue-first-frame') and how far loading is ('ue-progress'). Launch_Wasm links it
// into every Wasm game; it registers itself at the end of engine init (no call from the launch code).

using UnrealBuildTool;

public class WasmPage : ModuleRules
{
	public WasmPage(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange(new string[] { "Core" });
		// Engine: the start settings go through UGameUserSettings; UnrealEmbed provides host-app WebView messaging parity
		PrivateDependencyModuleNames.AddRange(new string[] { "CoreUObject", "Engine", "UnrealEmbed" });
		// The pipeline prewarm (WasmPipelinePrewarm.cpp): the shader library, RHI states and the web RHI's record and prewarm
		PrivateDependencyModuleNames.AddRange(new string[] { "Json", "RenderCore", "RHI", "WebGPURHI" });
		// The canvas's size becomes the game's resolution (WasmPageBridge.cpp OnCanvasResized): the platform application's
		// display-metrics event and the game window
		PrivateDependencyModuleNames.AddRange(new string[] { "ApplicationCore", "Slate", "SlateCore" });
	}
}
