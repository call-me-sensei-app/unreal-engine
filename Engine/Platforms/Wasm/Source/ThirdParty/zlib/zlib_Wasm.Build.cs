// Copyright Epic Games, Inc. All Rights Reserved.
// zlib on Wasm: the engine's zlib 1.3 (with the minizip sources other platforms' zlibstatic has), prebuilt by
// Engine/Platforms/Wasm/Build/BuildThirdParty.py zlib, with the engine's 1.3 headers. Not the emscripten port
// (-sUSE_ZLIB=1): the port builds itself during a game's first link on a fresh emsdk, which fails when the link runs in UBA.

using System.IO;
using UnrealBuildTool;

public class zlib_Wasm : zlib
{
	public zlib_Wasm(ReadOnlyTargetRules Target) : base(Target)
	{
		// wasm64 objects serve both 64-bit memory modes (MEMORY64=2 lowers the pointers at link time); there is no wasm32 build
		string ArchDir = Target.WasmPlatform.bNoPthread ? "wasm64-nothread" : "wasm64";
		PublicAdditionalLibraries.Add(Path.Combine(EngineDirectory, "Platforms", "Wasm", "Build", "ThirdParty", "zlib", ArchDir, "libz.a"));
	}
}
