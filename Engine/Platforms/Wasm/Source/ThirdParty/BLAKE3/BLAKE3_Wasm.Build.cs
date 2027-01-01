// Copyright Epic Games, Inc. All Rights Reserved.
// BLAKE3 1.3.1, portable C only, built by Engine/Platforms/Wasm/Build/BuildThirdParty.py.

using System.IO;
using UnrealBuildTool;

public class BLAKE3_Wasm : BLAKE3
{
	public BLAKE3_Wasm(ReadOnlyTargetRules Target) : base(Target)
	{
		string ArchDir = Target.WasmPlatform.bNoPthread ? "wasm64-nothread" : "wasm64";
		PublicAdditionalLibraries.Add(Path.Combine(EngineDirectory, "Platforms", "Wasm", "Build", "ThirdParty", "BLAKE3", ArchDir, "libBLAKE3.a"));
	}
}
