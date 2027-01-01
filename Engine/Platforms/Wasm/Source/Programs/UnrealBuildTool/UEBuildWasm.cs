// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The Wasm platform, WebAssembly through Emscripten.
// Modelled on Platform/Linux/UEBuildLinux.cs. Wasm registers no platform groups: it is not Unix, Desktop or PosixOS, which
// would pull Linux code (UnixCommonStartup, AudioMixerSDL) into the build.

using System;
using System.Text;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	partial struct UnrealTargetPlatform
	{
		/// <summary>
		/// WebAssembly in a browser (Emscripten)
		/// </summary>
		public static UnrealTargetPlatform Wasm { get; } = FindOrAddByName("Wasm");
	}

	partial struct UnrealArch
	{
		/// <summary>
		/// 64-bit WebAssembly (Memory64)
		/// </summary>
		public static UnrealArch Wasm64 { get; } = FindOrAddByName("wasm64", bIsX64: false);
	}

	class WasmArchitectureConfig : UnrealArchitectureConfig
	{
		public WasmArchitectureConfig()
			// Wasm64. CoreUObject packs pointers into 64-bit tokens (ReferenceToken.h BitCast<uint64>),
			// MemoryArena tags bits 48-63 and the GC and Chaos assume LP64; guarding each site would change too much engine code.
			: base(UnrealArch.Wasm64)
		{
		}
	}

	class WasmPlatform : UEBuildPlatform
	{
		/// <summary>
		/// The index of the WEBGPU_ES3_1 static shader platform (the mobile tier): slot 41, the one Epic's sheet of
		/// platform-extension slots gives the Wasm platform (slots 32-47 serve platform extensions, RHIShaderPlatform.h). Two
		/// platforms on one slot stop every editor at start (RHIStaticShaderPlatformNames.cpp).
		/// </summary>
		public const int WebGPUStaticShaderIndex = 41;

		readonly WasmPlatformSDK SDK;

		public WasmPlatform(WasmPlatformSDK InSDK, ILogger InLogger)
			: base(UnrealTargetPlatform.Wasm, InSDK, new WasmArchitectureConfig(), InLogger)
		{
			SDK = InSDK;
		}

		public override void ResetTarget(TargetRules Target)
		{
			// Defaults every web game needs, from the Wasm block a shipped web game had in its Target.cs. Set here (before the
			// target's constructor, so a game can turn one back on) and not in ValidateTarget (after it). UBT compares a game with
			// the engine's own target for the same platform, which gets the same defaults, so they force no unique build
			// environment. Game choices (navmesh, the gameplay debugger, logging in Shipping, map override in Shipping) stay with
			// the game: Engine/Platforms/Wasm/Docs/README.md lists them.
			Target.bWithPerfCounters = false;                   // the perf counters serve over a socket the browser cannot open
			// Unreal Trace streams to the trace server through the WebSocket relay (TraceLog's Wasm platform layer, WasmTrace.cpp),
			// in every configuration but Shipping, as on desktop; ValidateTarget keeps it off for programs, as UBT's default does
			Target.bEnableTrace = Target.Configuration != UnrealTargetConfiguration.Shipping;
			Target.bCompileRewindDebuggerSupport = false;       // the rewind debugger's recorder is not ported to the web
			Target.bEnableTraceSecureConnection = false;        // TLS trace needs OpenSSL sockets; the relay can serve wss:// instead
			Target.SetPlatformDefaultChaosVisualDebuggerSupport(false);  // WITH_CHAOS_VISUAL_DEBUGGER=0 below; this keeps UBT's view the same without treating it as an explicit opt-out
			Target.bCompileAsioSSLSupport = false;              // no raw sockets for Asio in the browser

			// Not a default a target turns back on: ValidateTarget decides bCompileICU from WasmPlatform.bICU after the constructor. It
			// is written here (-WasmICU is applied by now) so the constructor sees the command line's choice, and recorded so
			// ValidateTarget can tell a value the constructor wrote. UBT's UniqueIfNeeded comparison runs between the two and sees this
			// value, so a UniqueIfNeeded target that changes bICU in its constructor gets a unique build environment
			Target.bCompileICU = Target.WasmPlatform.bICU;
			Target.WasmPlatform.bCompileICUAtReset = Target.bCompileICU;
			ValidateTarget(Target);
		}

		/// <summary>
		/// How an allocator (WasmTargetRules.Malloc) links with a Core module precompiled for emmalloc, the default allocator, whose memory
		/// statistics call emmalloc's functions (WasmPlatformMemory.cpp)
		/// </summary>
		enum AllocatorWithPrecompiledCore
		{
			/// <summary>emmalloc or one of its -debug, -memvalidate and -verbose variants, which define those functions</summary>
			Links,
			/// <summary>mimalloc, which runs on emmalloc: it links, but the engine's memory statistics then describe emmalloc</summary>
			LinksOnEmmalloc,
			/// <summary>dlmalloc, which lacks those functions</summary>
			LacksStatistics,
			/// <summary>none, which links no allocator at all</summary>
			NoAllocator,
			/// <summary>A name Emscripten has no allocator for</summary>
			Unknown,
		}

		/// <summary>
		/// Classifies an allocator name as Emscripten's -sMALLOC= reads it: exact and case-sensitive
		/// </summary>
		/// <param name="allocator">The allocator name, such as "dlmalloc"</param>
		/// <returns>How it links with a Core module precompiled for emmalloc</returns>
		static AllocatorWithPrecompiledCore ClassifyAllocator(string allocator) => allocator switch
		{
			"emmalloc" or "emmalloc-debug" or "emmalloc-memvalidate" or "emmalloc-verbose" or "emmalloc-memvalidate-verbose" => AllocatorWithPrecompiledCore.Links,
			"mimalloc" => AllocatorWithPrecompiledCore.LinksOnEmmalloc,
			"dlmalloc" => AllocatorWithPrecompiledCore.LacksStatistics,
			"none" => AllocatorWithPrecompiledCore.NoAllocator,
			_ => AllocatorWithPrecompiledCore.Unknown,
		};

		/// <summary>
		/// Whether a Core module precompiled with the default allocator calls emmalloc's memory statistics functions: only when the default
		/// is exactly emmalloc (WasmPlatformMemory.cpp compares the name)
		/// </summary>
		/// <returns>True while emmalloc is the default</returns>
		static bool PrecompiledCoreCallsEmmalloc() => String.Equals(new WasmTargetRules().Malloc, "emmalloc", StringComparison.Ordinal);

		/// <summary>
		/// Whether the module is Core and this build links the engine's own precompiled Core objects (UnrealGame's, UnrealClient's or
		/// UnrealServer's), which the checks below take to be compiled with UBT's defaults, as an installed engine's are: an installed
		/// engine, or -UsePrecompiled in a shared build environment. Not checked: a target in a unique build environment and a program,
		/// which link the engine objects of their own -precompile run (UBT records no settings with them, so a build whose settings differ
		/// from that run's can still fail to link), and a build that does not link (-NoLink, -Preprocess, a foreign plugin's)
		/// </summary>
		/// <param name="moduleName">Name of the module being set up</param>
		/// <param name="rules">Rules of that module</param>
		/// <param name="target">Rules of the target being built</param>
		/// <returns>True when this build links the engine's precompiled Core</returns>
		static bool LinksPrecompiledEngineCore(string moduleName, ModuleRules rules, ReadOnlyTargetRules target) => String.Equals(moduleName, "Core", StringComparison.Ordinal) && rules.bUsePrecompiled && !target.bDisableLinking && target.BuildEnvironment == TargetBuildEnvironment.Shared && target.Type != TargetType.Program;

		/// <summary>
		/// Refuses, while UBT sets up a build that links the engine's precompiled Core, an allocator that cannot link with it. With
		/// bOverrideBuildEnvironment, for an engine whose Core was compiled for another allocator, dlmalloc and none are let through
		/// (WarnAboutSettingsForPrecompiledCore warns); a name Emscripten lacks never links
		/// </summary>
		/// <param name="moduleName">Name of the module being set up</param>
		/// <param name="rules">Rules of that module</param>
		/// <param name="target">Rules of the target being built</param>
		internal static void ThrowIfPrecompiledCoreCannotLinkAllocator(string moduleName, ModuleRules rules, ReadOnlyTargetRules target)
		{
			if (!LinksPrecompiledEngineCore(moduleName, rules, target))
			{
				return;
			}
			string allocator = target.WasmPlatform.Malloc;
			string defaultAllocator = new WasmTargetRules().Malloc;
			switch (ClassifyAllocator(allocator))
			{
				case AllocatorWithPrecompiledCore.Unknown:
					throw new BuildLogEventException(LogEvent.Create(LogLevel.Error, KnownLogEvents.Validation, "{Allocator} is not an allocator Emscripten has (-WasmMalloc= or WasmPlatform.Malloc), so {Target} cannot link with it. Use the default, {DefaultAllocator}, one of its -debug, -memvalidate and -verbose variants, or mimalloc.", allocator, target.Name, defaultAllocator));
				case AllocatorWithPrecompiledCore.LacksStatistics when !target.bOverrideBuildEnvironment && PrecompiledCoreCallsEmmalloc():
					throw new BuildLogEventException(LogEvent.Create(LogLevel.Error, KnownLogEvents.Validation, "The allocator dlmalloc cannot link with a precompiled engine (installed, or -UsePrecompiled): {Target} links its Core module, which calls the memory statistics functions of {DefaultAllocator}, the default allocator. Remove the -WasmMalloc= option or the WasmPlatform.Malloc setting to use the default; on the UBT command line, -WasmMalloc=mimalloc, which runs on it, also links. To use dlmalloc, build the engine from source without -UsePrecompiled, or, if this engine's Core module was compiled for an allocator other than the default, set bOverrideBuildEnvironment (-OverrideBuildEnvironment).", target.Name, defaultAllocator));
				case AllocatorWithPrecompiledCore.NoAllocator when !target.bOverrideBuildEnvironment && PrecompiledCoreCallsEmmalloc():
					throw new BuildLogEventException(LogEvent.Create(LogLevel.Error, KnownLogEvents.Validation, "The allocator none cannot link with a precompiled engine (installed, or -UsePrecompiled): {Target} links its Core module, which calls the memory statistics functions of {DefaultAllocator}, the default allocator, and none links no allocator at all, so the game would also have to provide malloc and free. Remove the -WasmMalloc= option or the WasmPlatform.Malloc setting to use the default. To use none, build the engine from source without -UsePrecompiled and provide malloc and free, or, if this engine's Core module was compiled for an allocator other than the default, set bOverrideBuildEnvironment (-OverrideBuildEnvironment).", target.Name, defaultAllocator));
			}
		}

		/// <summary>
		/// Warns, while UBT sets up a build that links the engine's precompiled Core, about -WasmSizeOpt, -WASMLTO= and -LTCG, which then
		/// reach only the project's own modules, about mimalloc, and about an allocator that bOverrideBuildEnvironment lets through
		/// </summary>
		/// <param name="moduleName">Name of the module being set up</param>
		/// <param name="rules">Rules of that module</param>
		/// <param name="target">Rules of the target being built</param>
		/// <param name="logger">Logger whose output UBT keeps with the makefile, so the warnings show on every build</param>
		internal static void WarnAboutSettingsForPrecompiledCore(string moduleName, ModuleRules rules, ReadOnlyTargetRules target, ILogger logger)
		{
			if (!LinksPrecompiledEngineCore(moduleName, rules, target))
			{
				return;
			}
			WasmTargetRules defaults = new();
			ReadOnlyWasmTargetRules settings = target.WasmPlatform;
			if (settings.bHonorSizeOptimization != defaults.bHonorSizeOptimization)
			{
				logger.LogWarning(KnownLogEvents.Validation, "-WasmSizeOpt (WasmPlatform.bHonorSizeOptimization) applies only to {Target}'s own code: a precompiled engine (installed, or -UsePrecompiled) links engine modules that were compiled without it. Build the engine from source without -UsePrecompiled to apply it to the whole game.", target.Name);
			}
			if (!String.Equals(settings.LTO, defaults.LTO, StringComparison.Ordinal))
			{
				logger.LogWarning(KnownLogEvents.Validation, "-WASMLTO={LtoMode} (WasmPlatform.LTO) applies only to {Target}'s own code: a precompiled engine (installed, or -UsePrecompiled) links engine modules that were compiled without link-time optimization. Build the engine from source without -UsePrecompiled to apply it to the whole game.", settings.LTO, target.Name);
			}
			// UBT's -LTCG compiles every module for link-time optimization (ClangToolChain) and leaves the em++ link as it is
			if (target.bAllowLTCG)
			{
				logger.LogWarning(KnownLogEvents.Validation, "-LTCG (bAllowLTCG) applies only to {Target}'s own code: a precompiled engine (installed, or -UsePrecompiled) links engine modules that were compiled without link-time optimization. Build the engine from source without -UsePrecompiled to compile every module with it.", target.Name);
			}
			if (!PrecompiledCoreCallsEmmalloc())
			{
				return;
			}
			switch (ClassifyAllocator(settings.Malloc))
			{
				case AllocatorWithPrecompiledCore.LinksOnEmmalloc:
					logger.LogWarning(KnownLogEvents.Validation, "The allocator mimalloc with a precompiled engine (installed, or -UsePrecompiled): {Target} links a Core module compiled for {DefaultAllocator}, so the engine's memory statistics and log describe the allocator mimalloc runs on, not mimalloc. Build the engine from source without -UsePrecompiled to change the allocator.", target.Name, defaults.Malloc);
					break;
				case AllocatorWithPrecompiledCore.LacksStatistics when target.bOverrideBuildEnvironment:
					logger.LogWarning(KnownLogEvents.Validation, "bOverrideBuildEnvironment lets {Target} use the allocator dlmalloc with a precompiled engine (installed, or -UsePrecompiled): the link fails unless this engine's Core module was compiled for an allocator other than {DefaultAllocator}, whose memory statistics functions a default one calls.", target.Name, defaults.Malloc);
					break;
				case AllocatorWithPrecompiledCore.NoAllocator when target.bOverrideBuildEnvironment:
					logger.LogWarning(KnownLogEvents.Validation, "bOverrideBuildEnvironment lets {Target} use the allocator none with a precompiled engine (installed, or -UsePrecompiled): the link fails unless this engine's Core module was compiled for an allocator other than {DefaultAllocator}, whose memory statistics functions a default one calls, and the game provides malloc and free.", target.Name, defaults.Malloc);
					break;
			}
		}

		/// <summary>
		/// The receipt of the engine target whose precompiled modules a shared build links (UnrealGame, UnrealClient or UnrealServer
		/// for the target's platform and architectures, in the engine's Binaries folder), in the configuration of the engine objects
		/// it links: Development for DebugGame, as UEBuildTarget builds engine modules (EngineTargetConfiguration)
		/// </summary>
		/// <param name="target">Rules of the target being built</param>
		/// <param name="engineDirectory">The engine folder</param>
		/// <returns>The receipt's path, whether or not the file exists</returns>
		internal static FileReference GetPrecompiledEngineReceipt(ReadOnlyTargetRules target, DirectoryReference engineDirectory)
		{
			UnrealTargetConfiguration engineConfiguration = target.Configuration == UnrealTargetConfiguration.DebugGame ? UnrealTargetConfiguration.Development : target.Configuration;
			return TargetReceipt.GetDefaultPath(engineDirectory, UEBuildTarget.GetAppNameForTargetType(target.Type), target.Platform, engineConfiguration, target.Architectures);
		}

		/// <summary>
		/// Checks, while UBT sets up Core, the build against the engine's precompiled Core when it links one, and refuses what cannot link
		/// (ThrowIfICUCannotLink). An installed engine's Core is described by its own receipt (UBT never rebuilds an installed engine's
		/// objects; the receipt is a makefile dependency when it exists). In a source tree (-UsePrecompiled) other builds rewrite the
		/// shared Core objects without that receipt, so the Core is taken to have the default (no ICU): after a shared -WasmICU build
		/// of those objects, rebuild them without -WasmICU before a -UsePrecompiled build without ICU, which this check cannot see
		/// </summary>
		/// <param name="moduleName">Name of the module being set up</param>
		/// <param name="rules">Rules of that module</param>
		/// <param name="target">Rules of the target being built</param>
		/// <param name="engineDirectory">The engine folder</param>
		/// <param name="bEngineInstalled">Whether the engine is an installed one (Unreal.IsEngineInstalled)</param>
		internal static void CheckICUForCore(string moduleName, ModuleRules rules, ReadOnlyTargetRules target, DirectoryReference engineDirectory, bool bEngineInstalled)
		{
			bool bPrecompiledCoreHasICU = new WasmTargetRules().bICU;
			if (LinksPrecompiledEngineCore(moduleName, rules, target) && bEngineInstalled)
			{
				FileReference engineReceipt = GetPrecompiledEngineReceipt(target, engineDirectory);
				// a dependency only when it exists: a missing external dependency would invalidate every build's makefile
				if (FileReference.Exists(engineReceipt))
				{
					rules.ExternalDependencies.Add(engineReceipt.FullName);
				}
				bPrecompiledCoreHasICU = ReceiptSaysICU(engineReceipt);
			}
			ThrowIfICUCannotLink(moduleName, rules, target, bPrecompiledCoreHasICU, bEngineInstalled);
		}

		/// <summary>
		/// Whether a receipt says its build has ICU (the WasmICU property Core's rules add on the web)
		/// </summary>
		/// <param name="receipt">The receipt file</param>
		/// <returns>True when the receipt says "true"; false when it says otherwise, has no such property (a build made before the
		/// property existed, when no web build had ICU), or cannot be read</returns>
		internal static bool ReceiptSaysICU(FileReference receipt) =>
			TargetReceipt.TryRead(receipt, out TargetReceipt? read) && read.HasValueForAdditionalProperty(WasmICUReceiptProperty, "true");

		/// <summary>
		/// Refuses, while UBT sets up Core, a build that cannot link: one that links the engine's precompiled Core (installed, or
		/// -UsePrecompiled in a shared build environment) with the other ICU choice than that Core was compiled with, whatever
		/// bOverrideBuildEnvironment says: game code compiled with one UE_ENABLE_ICU value would link Core objects compiled with the other
		/// </summary>
		/// <param name="moduleName">Name of the module being set up</param>
		/// <param name="rules">Rules of that module</param>
		/// <param name="target">Rules of the target being built</param>
		/// <param name="bPrecompiledCoreHasICU">Whether the engine's precompiled Core was compiled with ICU (an installed engine's receipt;
		/// the default in a source tree)</param>
		/// <param name="bEngineInstalled">Whether the engine is an installed one, for the message</param>
		internal static void ThrowIfICUCannotLink(string moduleName, ModuleRules rules, ReadOnlyTargetRules target, bool bPrecompiledCoreHasICU, bool bEngineInstalled)
		{
			if (!String.Equals(moduleName, "Core", StringComparison.Ordinal))
			{
				return;
			}
			if (LinksPrecompiledEngineCore(moduleName, rules, target) && target.bCompileICU != bPrecompiledCoreHasICU)
			{
				if (!bEngineInstalled)
				{
					throw new BuildLogEventException(LogEvent.Create(LogLevel.Error, KnownLogEvents.Validation, "{Target} builds with ICU (-WasmICU or WasmPlatform.bICU), but -UsePrecompiled links the engine's precompiled Core, which is taken to be compiled without ICU (the default), so game and engine code could disagree about UE_ENABLE_ICU. Build without -UsePrecompiled.", target.Name));
				}
				throw new BuildLogEventException(LogEvent.Create(LogLevel.Error, KnownLogEvents.Validation, "{Target} builds {TargetICU} ICU, but it links an installed engine whose Core module was compiled {EngineICU} ICU (its receipt's WasmICU), so game and engine code would disagree about UE_ENABLE_ICU. ICU on the web needs an engine built from source, or an installed engine built with -WasmICU, whose games then pass -WasmICU on every build (a Target.cs WasmPlatform.bICU there also needs bOverrideBuildEnvironment, which this check does not skip).",
					target.Name, target.bCompileICU ? "with" : "without", bPrecompiledCoreHasICU ? "with" : "without"));
			}
		}

		public override void ValidateTarget(TargetRules Target)
		{
			base.ValidateTarget(Target);

			if (Target.Type == TargetType.Program)
			{
				Target.bEnableTrace = false;                        // UBT's default for programs (ResetTarget runs before Type is set)
			}
			Target.bCompileISPC = false;
			// ICU only on request: the pass after the target's constructor decides bCompileICU from WasmPlatform.bICU (-WasmICU) and the
			// target type alone, whatever the target or a BuildSettings config set bCompileICU to, as this platform always overwrote it;
			// Build.cs files see that final value, and a target constructor reads WasmPlatform.bICU, not bCompileICU. Programs (the
			// web's test programs) never get ICU. ThrowIfICUCannotLink checks the build when it sets up Core
			bool bCompileICU = Target.WasmPlatform.bICU && Target.Type != TargetType.Program;
			// a value the target's constructor wrote (it differs from what ResetTarget wrote) that the decision overrides; ResetTarget's
			// own pass sees its value unchanged. A program gets one warning for any request for ICU
			bool bConstructorOverridden = Target.bCompileICU != Target.WasmPlatform.bCompileICUAtReset && Target.bCompileICU != bCompileICU;
			if (Target.Type == TargetType.Program && (Target.WasmPlatform.bICU || (bConstructorOverridden && Target.bCompileICU)))
			{
				Logger.LogWarning(KnownLogEvents.Validation, "{Target} is a program: ICU (-WasmICU, WasmPlatform.bICU or bCompileICU) is for game, client and server targets on the web, so the program builds without it.", Target.Name);
			}
			else if (Target.Type != TargetType.Program && bConstructorOverridden)
			{
				Logger.LogWarning(KnownLogEvents.Validation, "{Target} sets bCompileICU = {Value}, which the web ignores: WasmPlatform.bICU (-WasmICU) decides, so it builds {Result} ICU. Set WasmPlatform.bICU inside its Wasm platform check instead.",
					Target.Name, Target.bCompileICU, bCompileICU ? "with" : "without");
			}
			Target.bCompileICU = bCompileICU;
			Target.bCompileCEF3 = false;
			Target.bWithLiveCoding = false;
			// The web toolchain has no AutoRTFM compiler pass or runtime
			Target.bUseAutoRTFMCompiler = false;
			// Chained PCHs are off on every clang platform (Windows, Linux and Apple force it too)
			Target.bChainPCHs = false;
			Target.StaticAllocator = StaticAllocatorType.Ansi;
			Target.bUsePCHFiles = true;
			// No automation tests in the browser build (they also assume 64-bit sizes in places)
			// UE 5.9: WasmPlatform.bAutomationTests (-WasmAutomationTests) keeps them, for EngineTest on web
			if (!Target.WasmPlatform.bAutomationTests)
			{
				Target.bForceDisableAutomationTests = true;
			}

			// One binary: Emscripten links a single .wasm
			Target.LinkType = TargetLinkType.Monolithic;

			// WasmPlatform.LTO ("thin" or "full") implies compile-time bitcode emission (bAllowLTCG) so ClangToolChain emits -flto[=thin].
			if (!String.IsNullOrEmpty(Target.WasmPlatform.LTO))
			{
				Target.bAllowLTCG = true;
			}
		}

		/// <summary>The AutoSDK line of UBT's SDK error: skipped, not "not found", while WASM_EMSDK_ROOT or EMSDK names the emsdk</summary>
		public override string? GetAutoSDKSkippedReason() => WasmPlatformSDK.GetAutoSdkSkippedReason();

		/// <summary>How to get the emsdk (WASM_EMSDK_ROOT, EMSDK or AutoSDK; GettingStarted.md section 2), in UBT's SDK error</summary>
		public override string? GetSDKInstallHint() => WasmPlatformSDK.GetInstallHint();

		public override void GetExternalBuildMetadata(FileReference? ProjectFile, StringBuilder Metadata)
		{
			base.GetExternalBuildMetadata(ProjectFile, Metadata);
			// A reused makefile restores the environment it was made with, so a new BINARYEN_CORES, or a new default after the
			// host's processor count changes, must invalidate it. Read at UBT's start, before the toolchain sets its default.
			string? BinaryenCores = UnrealBuildTool.InitialEnvironment?["BINARYEN_CORES"] as string;
			Metadata.AppendLine($"BINARYEN_CORES: {(String.IsNullOrEmpty(BinaryenCores) ? "default " + WasmToolChain.DefaultBinaryenCores : BinaryenCores)}");
		}

		public override bool CanUseXGE() => false;
		public override bool CanUseFASTBuild() => false;

		public override bool IsBuildProduct(string FileName, string[] NamePrefixes, string[] NameSuffixes)
		{
			return IsBuildProductName(FileName, NamePrefixes, NameSuffixes, ".js")
				|| IsBuildProductName(FileName, NamePrefixes, NameSuffixes, ".wasm")
				|| IsBuildProductName(FileName, NamePrefixes, NameSuffixes, ".wasm.map")
				|| IsBuildProductName(FileName, NamePrefixes, NameSuffixes, ".symbols")
				|| IsBuildProductName(FileName, NamePrefixes, NameSuffixes, ".a");
		}

		public override string GetBinaryExtension(UEBuildBinaryType InBinaryType)
		{
			switch (InBinaryType)
			{
				case UEBuildBinaryType.Executable:
					return ".js";
				case UEBuildBinaryType.StaticLibrary:
					return ".a";
				case UEBuildBinaryType.DynamicLinkLibrary:
					return ".so"; // asked for names only: Wasm links monolithic binaries
			}
			return base.GetBinaryExtension(InBinaryType);
		}

		public override string[] GetDebugInfoExtensions(ReadOnlyTargetRules InTarget, UEBuildBinaryType InBinaryType)
		{
			return Array.Empty<string>();
		}

		public override bool ShouldCompileMonolithicBinary(UnrealTargetPlatform InPlatform) => true;

		public override bool ShouldCreateDebugInfo(ReadOnlyTargetRules Target) => false;

		/// <summary>
		/// The WEBGPU_SM5 static shader platform (the desktop tier on WebGPU): slot 42, the Wasm platform's second slot on Epic's
		/// sheet of platform-extension slots.
		/// </summary>
		public const int WebGPUSM5StaticShaderIndex = 42;

		/// <summary>
		/// The WEBGPU_ES3_1_DEFERRED static shader platform (the mobile renderer's deferred shading path on WebGPU): slot 34, the
		/// Wasm platform's third slot in the platform-extension range.
		/// </summary>
		public const int WebGPUDeferredStaticShaderIndex = 34;

		/// <summary>
		/// The WEBGL2 static shader platform (WebGL2 / OpenGL ES 3.0 mobile forward fallback for browsers without WebGPU): slot 35.
		/// </summary>
		public const int WebGL2StaticShaderIndex = 35;

		static readonly StaticShader[] StaticShaders = new[]
		{
			new StaticShader { Name = "WEBGPU_ES3_1", Index = WebGPUStaticShaderIndex },
			new StaticShader { Name = "WEBGPU_SM5", Index = WebGPUSM5StaticShaderIndex },
			new StaticShader { Name = "WEBGPU_ES3_1_DEFERRED", Index = WebGPUDeferredStaticShaderIndex },
			new StaticShader { Name = "WEBGL2", Index = WebGL2StaticShaderIndex },
		};

		// UBT calls this for every registered platform, the active one included (UEBuildPlatform.PlatformModifyHostModuleRules)
		public override void ModifyModuleRulesForOtherPlatform(string ModuleName, ModuleRules Rules, ReadOnlyTargetRules Target)
		{
			AddPlatformStaticShaders(Target, Rules, StaticShaders);

			if (!UEBuildPlatform.IsPlatformAvailableForTarget(Platform, Target, bIgnoreSDKCheck: true))
			{
				return;
			}

			// Editors and tools on a web host load the Wasm target platform and the shader format; Win64 also loads the RHI
			// (native runs on Dawn through -PlatformRHI=Wasm), which has no build for the other hosts.
			if (WasmEditorModules.IsWebHost(Target.Platform) && !Target.bBuildRequiresCookedData)
			{
				if (ModuleName == "Engine" && Target.bBuildDeveloperTools)
				{
					foreach (string Name in WasmEditorModules.TargetPlatformModules)
					{
						Rules.DynamicallyLoadedModuleNames.Add(Name);
					}
					if (Target.Platform == UnrealTargetPlatform.Win64)
					{
						Rules.DynamicallyLoadedModuleNames.Add(WasmEditorModules.NativeRHIModule);
					}
				}
				// The shader format only where TargetPlatform.Build.cs builds the other platforms' formats
				// (developer tools) or a target asks for shader formats (ShaderCompileWorker), as UEBuildAndroid.cs does: a program
				// such as UnrealPak or BlankProgram no longer builds and stages ShaderFormatWGSL with DXC and SPIRV-Reflect
				if (ModuleName == "TargetPlatform" && (Target.bForceBuildShaderFormats || Target.bBuildDeveloperTools))
				{
					foreach (string Name in WasmEditorModules.ShaderFormatModules)
					{
						Rules.DynamicallyLoadedModuleNames.Add(Name);
					}
				}
				// The Wasm_ASTC cook flavor's encoder, where the developer tools build the other platforms' texture formats
				// (as UEBuildAndroid.cs and UEBuildIOS.cs add it; an editor that builds it for them lists it once)
				if (ModuleName == "TargetPlatform" && Target.bBuildDeveloperTools)
				{
					foreach (string Name in WasmEditorModules.TextureFormatModules)
					{
						if (!Rules.DynamicallyLoadedModuleNames.Contains(Name))
						{
							Rules.DynamicallyLoadedModuleNames.Add(Name);
						}
					}
				}
			}
		}

		/// <summary>The target receipt property that says whether the build has ICU ("true" or "false"); Core's rules add it, and the
		/// Wasm staging (WasmPlatform.Automation.cs) reads it by this name</summary>
		const string WasmICUReceiptProperty = "WasmICU";
		const string WasmWebGL2FallbackReceiptProperty = "WasmWebGL2Fallback";

		public override void ModifyModuleRulesForActivePlatform(string ModuleName, ModuleRules Rules, ReadOnlyTargetRules Target)
		{
			// Core's fetch backend subclasses WasmFS's backend classes (WasmFetchBackend.cpp includes "wasmfs/backend.h")
			if (ModuleName == "Core")
			{
				if (Target.WasmPlatform.bNoPthread && Target.bCompileAgainstEngine)
				{
					throw new BuildException("-WasmNoPthread (WasmPlatform.bNoPthread) is only supported for standalone Core/RHI programs (bCompileAgainstEngine = false); full Engine targets currently require pthreads.");
				}
				if (Target.WasmPlatform.bMinimalFileSystem && Target.bCompileAgainstEngine)
				{
					throw new BuildException("-WasmMinimalFS (WasmPlatform.bMinimalFileSystem) is only supported for standalone Core/RHI programs (bCompileAgainstEngine = false).");
				}
				if (!Target.WasmPlatform.bMinimalFileSystem)
				{
					Rules.PrivateIncludePaths.Add(DirectoryReference.Combine(WasmPlatformSDK.GetEmscriptenDir(), "system", "lib").FullName);
				}
				// Staging reads this from the receipt (WasmPlatform.Automation.cs): a build without ICU uses only the invariant culture
				Rules.AdditionalPropertiesForReceipt.Add(WasmICUReceiptProperty, Target.bCompileICU ? "true" : "false");
				Rules.AdditionalPropertiesForReceipt.Add(WasmWebGL2FallbackReceiptProperty, Target.WasmPlatform.bCompileWebGL2Fallback ? "true" : "false");
			}
			// Here, while UBT sets up the modules of a build, and not in ValidateTarget, which also runs for targets UBT does not build
			// (-TargetType=, -Clean). An exception from here reaches the user as it is, before UHT or any compile
			ThrowIfPrecompiledCoreCannotLinkAllocator(ModuleName, Rules, Target);
			CheckICUForCore(ModuleName, Rules, Target, Unreal.EngineDirectory, Unreal.IsEngineInstalled());
		}

		/// <inheritdoc/>
		public override void ValidateModule(UEBuildModule Module, ReadOnlyTargetRules Target, ILogger Logger)
		{
			base.ValidateModule(Module, Target, Logger);
			WarnAboutSettingsForPrecompiledCore(Module.Name, Module.Rules, Target, Logger);
		}

		public override void SetUpEnvironment(ReadOnlyTargetRules Target, CppCompileEnvironment CompileEnvironment, LinkEnvironment LinkEnvironment)
		{
			CompileEnvironment.Definitions.Add("PLATFORM_WASM=1");
			CompileEnvironment.Definitions.Add("UE_PLATFORM_WASM=1");
			CompileEnvironment.Definitions.Add("PLATFORM_IS_EXTENSION=1");
			// A Shipping game copies the previous log to a backup before
			// opening the new one; in OPFS that is a start-up cost on the game thread and keeps a file nobody reads
			CompileEnvironment.Definitions.Add("PRESERVE_LOG_BACKUPS_IN_SHIPPING=0");
			CompileEnvironment.Definitions.Add("UE_ARCH_NAME=wasm64");
			// UE_TRACE_ENABLED follows bEnableTrace (ResetTarget). A page cannot listen, so no trace control channel; LLM goes off
			// in WasmPlatform.h (PLATFORM_SUPPORTS_LLM 0)
			CompileEnvironment.Definitions.Add("UE_TRACE_ALLOW_TCP_CONTROL=0");
			// No VFS mapping in the trace session event: it names the local workspace root, which would ship in the .wasm
			CompileEnvironment.Definitions.Add("UE_TRACEAUX_VFS_PATHS=0");
			CompileEnvironment.Definitions.Add("WASM_SSE_EMULATION=" + (Target.WasmPlatform.bSseEmulation && Target.WasmPlatform.bSimd128 ? "1" : "0"));
			CompileEnvironment.Definitions.Add("WITH_CHAOS_VISUAL_DEBUGGER=0");
			CompileEnvironment.Definitions.Add("UE_WASM_NO_PTHREAD=" + (Target.WasmPlatform.bNoPthread ? "1" : "0"));
			CompileEnvironment.Definitions.Add("UE_WASM_MINIMAL_FS=" + (Target.WasmPlatform.bMinimalFileSystem ? "1" : "0"));
			CompileEnvironment.Definitions.Add("UE_WEBGPU_COMPAT_MODE=" + (Target.WasmPlatform.bWebGPUCompatMode ? "1" : "0"));
			CompileEnvironment.Definitions.Add("WITH_WEBGL2_RHI=" + (Target.WasmPlatform.bCompileWebGL2Fallback ? "1" : "0"));
			// A bare token (C++ stringifies it): string defines do not survive response-file quoting reliably
			CompileEnvironment.Definitions.Add("UE_WASM_PROJECT_NAME=" + (Target.ProjectFile?.GetFileNameWithoutExtension() ?? Target.Name));
		}

		public override UEToolChain CreateToolChain(ReadOnlyTargetRules Target)
		{
			return new WasmToolChain(Target, SDK, Logger);
		}

		public override void Deploy(TargetReceipt Receipt)
		{
		}
	}

	/// <summary>
	/// Editor-side modules of the Wasm platform, loaded by the tools of every web host (the list grows as P4 and P5 add them)
	/// </summary>
	static class WasmEditorModules
	{
		/// The hosts whose editors and tools cook and launch for the web; keep in step with DataDrivenPlatformInfo.ini
		public static bool IsWebHost(UnrealTargetPlatform Platform) => Platform == UnrealTargetPlatform.Win64 || Platform == UnrealTargetPlatform.Mac || Platform == UnrealTargetPlatform.Linux;

		// The target platform hints ShaderFormatWGSL
		public static readonly string[] TargetPlatformModules = { "WasmTargetPlatform", "WasmTargetPlatformSettings", "WasmTargetPlatformControls" };
		public static readonly string[] ShaderFormatModules = { "ShaderFormatWGSL" };
		// The Wasm_ASTC cook flavor's texture formats
		public static readonly string[] TextureFormatModules = { "TextureFormatASTC" };
		// The RHI loads natively on Dawn with -PlatformRHI=Wasm; Dawn is built for Win64 only
		public const string NativeRHIModule = "WebGPURHI";
	}

	class WasmPlatformFactory : UEBuildPlatformFactory
	{
		public override UnrealTargetPlatform TargetPlatform => UnrealTargetPlatform.Wasm;

		public override void RegisterBuildPlatforms(ILogger Logger)
		{
			UEBuildPlatform.RegisterBuildPlatform(new WasmPlatform(new WasmPlatformSDK(Logger), Logger), Logger);
		}
	}
}
