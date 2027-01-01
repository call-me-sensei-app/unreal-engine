// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Oodle Data for the web: the engine's Oodle Data SDK built for wasm64 (Build/BuildThirdParty.py OodleData).

using System.IO;
using UnrealBuildTool;

public class OodleDataCompression_Wasm : OodleDataCompression
{
	// The real library (Oodle Data 2.9.16 from the engine's own source zip) when the kit has it and the target has not opted
	// into bStripOodleData (for uncompressed containers served over HTTP Brotli); otherwise the 5 KB stub library.
	bool bRealOodle => !Target.bStripOodleData && !Target.WasmPlatform.bStripOodleData && File.Exists(Path.Combine(EngineDirectory, "Platforms", "Wasm", "Build", "ThirdParty", "OodleData", "wasm64", "libOodleData.a"));
	string LibName => bRealOodle ? "OodleData" : "OodleStub";
	string ArchDir => Target.WasmPlatform.bNoPthread ? "wasm64-nothread" : "wasm64";
	protected override string LibDirectory => Path.Combine(EngineDirectory, "Platforms", "Wasm", "Build", "ThirdParty", LibName, ArchDir);
	protected override string ReleaseLibraryName => $"lib{LibName}.a";
	protected override string DebugLibraryName => $"lib{LibName}.a";

	public OodleDataCompression_Wasm(ReadOnlyTargetRules Target) : base(Target)
	{
	}
}
