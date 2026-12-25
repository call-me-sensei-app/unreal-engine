// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	class LinuxToolChain : ClangToolChain
	{
		protected class LinuxToolChainInfo : ClangToolChainInfo
		{
			// cache the location of NDK tools
			public bool bIsCrossCompiling { get; init; }
			public DirectoryReference? BaseLinuxPath { get; init; }
			public DirectoryReference? MultiArchRoot { get; init; }

			public FileReference Objcopy { get; init; }
			public FileReference DumpSyms { get; init; }
			public FileReference BreakpadEncoder { get; init; }
			public bool bUsingOverlayClang { get; init; }
			public FileReference? CustomLldPath { get; init; }
			public DirectoryReference? OverlayClangResourceDir { get; init; }

			public LinuxToolChainInfo(DirectoryReference? BaseLinuxPath, DirectoryReference? MultiArchRoot, FileReference Clang, FileReference Archiver, FileReference Objcopy, ILogger Logger, bool bUsingOverlayClang = false, FileReference? CustomLldPath = null)
				: base(BaseLinuxPath, Clang, Archiver, Logger)
			{
				this.BaseLinuxPath = BaseLinuxPath;
				this.MultiArchRoot = MultiArchRoot;
				this.Objcopy = Objcopy;
				this.bUsingOverlayClang = bUsingOverlayClang;
				this.CustomLldPath = CustomLldPath;
				if (bUsingOverlayClang)
				{
					string? OverlayRoot = Path.GetDirectoryName(Clang.Directory.FullName);
					if (OverlayRoot != null)
					{
						string MajorVer = (ClangVersion.Major >= 16) ? ClangVersion.Major.ToString() : ClangVersion.ToString();
						string CandidateResDir = Path.Combine(OverlayRoot, "lib", "clang", MajorVer);
						if (Directory.Exists(CandidateResDir))
						{
							this.OverlayClangResourceDir = new DirectoryReference(CandidateResDir);
						}
					}
				}
				// these are supplied by the engine and do not change depending on the circumstances
				DumpSyms = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Linux", $"dump_syms{BuildHostPlatform.Current.BinarySuffix}");
				BreakpadEncoder = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Linux", $"BreakpadSymbolEncoder{BuildHostPlatform.Current.BinarySuffix}");
			}
		}

		/** Flavor of the current build (will map to target triplet)*/
		UnrealArch Architecture;

		/** Pass --gdb-index option to linker to generate .gdb_index section. */
		protected bool bGdbIndexSection = true;

		/** Allows you to override the maximum binary size allowed to be passed to objcopy.exe when cross building on Windows. */
		/** Max value is 2GB, due to bat file limitation */
		protected ulong MaxBinarySizeOverrideForObjcopy = 0;

		/** Platform SDK to use */
		protected LinuxPlatformSDK PlatformSDK;

		protected LinuxToolChainInfo LinuxInfo => (Info as LinuxToolChainInfo)!;

		public LinuxToolChain(UnrealArch InArchitecture, LinuxPlatformSDK InSDK, ClangToolChainOptions InOptions, ILogger InLogger)
			: base(InOptions, InLogger)
		{
			Architecture = InArchitecture;
			PlatformSDK = InSDK;

			// prevent unknown clangs since the build is likely to fail on too old or too new compilers
			bool bAllowedClangVersion = LinuxInfo.bUsingOverlayClang
				? (!CompilerVersionLessThan(20, 0, 0) && CompilerVersionLessThan(25, 0, 0))
				: (!CompilerVersionLessThan(20, 0, 0) && CompilerVersionLessThan(21, 0, 0));
			if (!bAllowedClangVersion && !Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler))
			{
				throw new BuildLogEventException("This version of the Unreal Engine can only be compiled with clang 20.x (or 20.x-24.x via compiler-toolchain overlay). clang {Version} may not build it - please use a different version.", Info.ClangVersion);
			}
			bool bIntentionalStockFallback = Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler)
				|| Options.HasFlag(ClangToolChainOptions.EnablePGOProfile)
				|| HasLinuxSanitizerEnabled();
			if (!LinuxInfo.bUsingOverlayClang && LinuxInfo.CustomLldPath == null && !bIntentionalStockFallback)
			{
				CompilerToolchainOverlay.EnsureAvailableIfRequired("Linux Clang 24 + ld.lld");
			}
		}

		/// <inheritdoc/>
		public override void GetVersionInfo(List<string> Lines)
		{
			base.GetVersionInfo(Lines);
			Lines.Add($"Using {(LinuxInfo.BaseLinuxPath == null ? "system toolchain" : $"toolchain located at '{LinuxInfo.BaseLinuxPath}'")}");
			bool bIntentionalStockFallback = Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler)
				|| Options.HasFlag(ClangToolChainOptions.EnablePGOProfile)
				|| HasLinuxSanitizerEnabled();
			if (LinuxInfo.bUsingOverlayClang || LinuxInfo.CustomLldPath != null)
			{
				Lines.Add($"Using Angelo compiler-toolchain overlay (clang: '{Info.Clang}'{(LinuxInfo.bUsingOverlayClang ? " [overlay]" : " [stock]")}{(LinuxInfo.CustomLldPath != null ? $", lld: '{LinuxInfo.CustomLldPath}'" : "")})");
			}
			else if (!CompilerToolchainOverlay.IsExplicitlyDisabled() && !bIntentionalStockFallback)
			{
				Lines.Add(CompilerToolchainOverlay.GetMissingNotice("Linux Clang 24 + ld.lld"));
			}
			Lines.Add($"Using {(ShouldUseLibcxx() ? "bundled libc++" : "compiler default (most likely libstdc++)")} standard C++ library.");
			if (TargetRules != null)
			{
				if (TargetRules.Architecture == UnrealArch.X64 && TargetRules.MinCpuArchX64 > MinimumCpuArchitectureX64.None)
				{
					Lines.Add($"Targeted minimum X64 CPU architecture: {TargetRules.MinCpuArchX64}");
				}
				else if (TargetRules.Architecture == UnrealArch.Arm64 && TargetRules.MinArm64CpuTarget > Arm64TargetCpuType.Default)
				{
					Lines.Add($"Targeted minimum ARM64 CPU architecture: {TargetRules.MinArm64CpuTarget}");
				}
				if (TargetRules.bCodeCoverage)
				{
					Lines.Add("Using --coverage build flag");
				}
				if (TargetRules.bEnablePIE)
				{
					Lines.Add("Using position independent executables (PIE)");
				}
				if (TargetRules.bEnableStackProtection)
				{
					Lines.Add("Using stack protection");
				}
			}
			if (Options.HasFlag(ClangToolChainOptions.CompressDebugFile))
			{
				Lines.Add("Compressing debug files");
			}
		}

		private bool HasLinuxSanitizerEnabled()
		{
			return Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer)
				|| Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer)
				|| Options.HasFlag(ClangToolChainOptions.EnableUndefinedBehaviorSanitizer)
				|| Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer)
				|| Options.HasFlag(ClangToolChainOptions.EnableLibFuzzer);
		}

		private bool ShouldUseZstdDebug()
		{
			// Breakpad dump_syms does not link libzstd; only emit -gz=zstd when dump_syms is disabled
			// and clang, ld.lld (when overridden), and llvm-objcopy all support static zstd debug sections.
			return Info.ClangVersion.Major >= 24
				&& Options.HasFlag(ClangToolChainOptions.DisableDumpSyms)
				&& !Options.HasFlag(ClangToolChainOptions.PreservePSYM)
				&& CompilerToolchainOverlay.SupportsZstdDebug(Info.Clang)
				&& (LinuxInfo.CustomLldPath == null || CompilerToolchainOverlay.SupportsZstdDebug(LinuxInfo.CustomLldPath))
				&& CompilerToolchainOverlay.SupportsZstdDebug(LinuxInfo.Objcopy);
		}

		protected override ClangToolChainInfo GetToolChainInfo()
		{
			DirectoryReference? MultiArchRoot = PlatformSDK.GetSDKLocation();
			DirectoryReference? BaseLinuxPath = PlatformSDK.GetBaseLinuxPathForArchitecture(Architecture);

			bool bForceUseSystemCompiler = PlatformSDK.ForceUseSystemCompiler();
			bool bUseAutoRTFM = Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler);
			bool bHasSanitizer = HasLinuxSanitizerEnabled();
			bool bHasPGOProfile = Options.HasFlag(ClangToolChainOptions.EnablePGOProfile);
			bool bDisableOverlayClang = bUseAutoRTFM || bHasSanitizer || bHasPGOProfile;
			bool bKeepStockLinkerForBitcode = bUseAutoRTFM
				|| ((bHasSanitizer || bHasPGOProfile) && Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization));

			// Do not swap in overlay clang when AutoRTFM, sanitizers, or PGO instrumentation are active
			// (overlay does not bundle Linux compiler-rt sanitizer/profile runtimes),
			// and keep linker/binutils matched when AutoRTFM or LTO bitcode requires the stock toolchain.
			FileReference? OverlayClang = bDisableOverlayClang ? null : CompilerToolchainOverlay.ResolveTool("clang++");
			FileReference? OverlayLld = bKeepStockLinkerForBitcode ? null : CompilerToolchainOverlay.ResolveTool("ld.lld");
			FileReference? OverlayAr = bKeepStockLinkerForBitcode ? null : CompilerToolchainOverlay.ResolveTool("llvm-ar");
			FileReference? OverlayObjcopy = bUseAutoRTFM ? null : CompilerToolchainOverlay.ResolveTool("llvm-objcopy");
			bool bUsingOverlayClang = OverlayClang != null;

			if (bForceUseSystemCompiler)
			{
				// use native linux toolchain
				FileReference? ClangPath = OverlayClang ?? FileReference.FromString(LinuxCommon.WhichClang(Logger));
				FileReference? LlvmArPath = OverlayAr ?? FileReference.FromString(LinuxCommon.Which("llvm-ar", Logger));
				FileReference? ObjcopyPath = OverlayObjcopy ?? FileReference.FromString(LinuxCommon.Which("llvm-objcopy", Logger));

				if (ClangPath == null)
				{
					throw new BuildException("Unable to find system clang; cannot instantiate Linux toolchain");
				}
				else if (LlvmArPath == null)
				{
					throw new BuildException("Unable to find system llvm-ar; cannot instantiate Linux toolchain");
				}
				else if (ObjcopyPath == null)
				{
					throw new BuildException("Unable to find system llvm-objcopy; cannot instantiate Linux toolchain");
				}

				bIsCrossCompiling = false;

				return new LinuxToolChainInfo(null, null, ClangPath, LlvmArPath, ObjcopyPath, Logger, bUsingOverlayClang, OverlayLld);
			}
			else
			{
				if (BaseLinuxPath == null)
				{
					throw new BuildException("LINUX_MULTIARCH_ROOT environment variable is not set; cannot instantiate Linux toolchain");
				}
				if (MultiArchRoot == null)
				{
					MultiArchRoot = BaseLinuxPath;
					Logger.LogInformation("Using LINUX_ROOT (deprecated, consider LINUX_MULTIARCH_ROOT)");
				}

				// set up the path to our toolchain
				FileReference ClangPath = OverlayClang ?? FileReference.Combine(BaseLinuxPath, "bin", $"clang++{BuildHostPlatform.Current.BinarySuffix}");
				FileReference LlvmArPath = OverlayAr ?? FileReference.Combine(BaseLinuxPath, "bin", $"llvm-ar{BuildHostPlatform.Current.BinarySuffix}");
				FileReference ObjcopyPath = OverlayObjcopy ?? FileReference.Combine(BaseLinuxPath, "bin", $"llvm-objcopy{BuildHostPlatform.Current.BinarySuffix}");

				// if we have RTFMCompiler enabled switch the compiler but leave the sysroot to use our toolchain
				// this *shouldnt* cause issues as these compiler should ideally be the same version
				if (Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler))
				{
					// Use the same clang version as the regular non-instrumented compiler.
					LinuxToolChainInfo RegularClang = new LinuxToolChainInfo(BaseLinuxPath, MultiArchRoot, ClangPath, LlvmArPath, ObjcopyPath, Logger);
					string MajorVersion = RegularClang.ClangVersion.Major.ToString();
					DirectoryReference AutoRTFMDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Restricted", "NotForLicensees", "Binaries", BuildHostPlatform.Current.Platform.ToString(), "AutoRTFM", MajorVersion, "bin");
					
					// set up the path to our toolchain
					if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Linux)
					{
						ClangPath = FileReference.Combine(AutoRTFMDir, $"verse-clang++{BuildHostPlatform.Current.BinarySuffix}");
					}
					else
					{
						// We use verse-clang-cl when the host is Windows just to keep the number of compilers deployed to a minimum.
						ClangPath = FileReference.Combine(AutoRTFMDir, $"verse-clang-cl{BuildHostPlatform.Current.BinarySuffix}");
					}
				}

				if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Linux)
				{
					Environment.SetEnvironmentVariable("LC_ALL", "C");
				}

				bIsCrossCompiling = true;

				return new LinuxToolChainInfo(BaseLinuxPath, MultiArchRoot, ClangPath, LlvmArPath, ObjcopyPath, Logger, bUsingOverlayClang, OverlayLld);
			}
		}

		protected virtual bool CrossCompiling()
		{
			return bIsCrossCompiling;
		}

		protected internal virtual string GetDumpEncodeDebugCommand(LinkEnvironment LinkEnvironment, FileItem OutputFile, Action action)
		{
			bool bUseCmdExe = BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64;
			string DumpCommand = bUseCmdExe ? "\"{0}\" \"{1}\" \"{2}\" 2>NUL" : "\"{0}\" -c -o \"{2}\" \"{1}\"";

			string NormalizeFileRef(FileSystemReference file)
			{
				string normalized = NormalizeCommandLinePath(file, LinkEnvironment.RootPaths);
				return bUseCmdExe ? normalized.Replace('/', '\\') : normalized;
			}

			string NormalizeFile(FileItem file) => NormalizeFileRef(file.Location);

			string DeleteCommand(FileItem file)
			{
				string fileName = NormalizeFile(file);
				return bUseCmdExe ? $"if exist \"{fileName}\" del /F \"{fileName}\"" : $"rm \"{fileName}\"";
			}

			FileItem EncodedBinarySymbolsFile = FileItem.GetItemByPath(Path.Combine(LinkEnvironment.OutputDirectory!.FullName, OutputFile.Location.GetFileNameWithoutExtension() + ".sym"));
			FileItem SymbolsFile = FileItem.GetItemByPath(Path.Combine(LinkEnvironment.IntermediateDirectory!.FullName, OutputFile.Location.GetFileName() + ".psym"));
			FileItem StrippedFile = FileItem.GetItemByPath(Path.Combine(LinkEnvironment.IntermediateDirectory.FullName, OutputFile.Location.GetFileName() + "_nodebug"));
			FileItem DebugFile = FileItem.GetItemByPath(Path.Combine(LinkEnvironment.OutputDirectory.FullName, OutputFile.Location.GetFileNameWithoutExtension() + ".debug"));

			bool preservePsym = Options.HasFlag(ClangToolChainOptions.PreservePSYM);
			if (preservePsym)
			{
				SymbolsFile = FileItem.GetItemByPath(Path.Combine(LinkEnvironment.OutputDirectory.FullName, OutputFile.Location.GetFileNameWithoutExtension() + ".psym"));
			}

			StringWriter Out = new()
			{
				NewLine = bUseCmdExe ? "\r\n" : "\n"
			};

			if (!Options.HasFlag(ClangToolChainOptions.DisableDumpSyms) || Options.HasFlag(ClangToolChainOptions.PreservePSYM))
			{
				// dump_syms
				Out.WriteLine(DumpCommand,
					NormalizeFileRef(LinuxInfo.DumpSyms),
					NormalizeFile(OutputFile),
					NormalizeFile(SymbolsFile)
				);

				// encode breakpad symbols
				Out.WriteLine($"\"{NormalizeFileRef(LinuxInfo.BreakpadEncoder)}\" \"{NormalizeFile(SymbolsFile)}\" \"{NormalizeFile(EncodedBinarySymbolsFile)}\"");

				if (preservePsym)
				{
					action.ProducedItems.Add(SymbolsFile);
				}
				else
				{
					Out.WriteLine(DeleteCommand(SymbolsFile));
				}
			}
			else
			{
				// we have to create dummy files to prevent packaging errors
				Out.WriteLine($"echo DummySyms>> \"{NormalizeFile(EncodedBinarySymbolsFile)}\"");
			}

			action.ProducedItems.Add(EncodedBinarySymbolsFile);

			if (LinkEnvironment.bCreateDebugInfo && !Options.HasFlag(ClangToolChainOptions.DisableStripSymbols))
			{
				if (MaxBinarySizeOverrideForObjcopy > 0 && bUseCmdExe)
				{
					Out.WriteLine($"for /F \"tokens=*\" %%F in (\"{NormalizeFile(OutputFile)}\") DO set size=%%~zF");

					Out.WriteLine($"if %size% LSS {MaxBinarySizeOverrideForObjcopy} (");
				}

				// objcopy stripped file
				Out.WriteLine($"\"{NormalizeFileRef(LinuxInfo.Objcopy)}\" --strip-all \"{NormalizeFile(OutputFile)}\" \"{NormalizeFile(StrippedFile)}\"");

				// objcopy debug file
				Out.WriteLine($"\"{NormalizeFileRef(LinuxInfo.Objcopy)}\" --only-keep-debug \"{NormalizeFile(OutputFile)}\" \"{NormalizeFile(DebugFile)}\"");

				// objcopy link debug file to final so
				Out.WriteLine($"\"{NormalizeFileRef(LinuxInfo.Objcopy)}\" --add-gnu-debuglink=\"{NormalizeFile(DebugFile)}\" \"{NormalizeFile(StrippedFile)}\" \"{NormalizeFile(OutputFile)}\"");

				Out.WriteLine(DeleteCommand(StrippedFile));

				if (bUseCmdExe)
				{
					if (MaxBinarySizeOverrideForObjcopy > 0)
					{
						// If we have an override size, then we need to create a dummy file if that size is exceeded
						Out.WriteLine(") ELSE (");
						Out.WriteLine($"echo DummyDebug >> \"{NormalizeFile(DebugFile)}\"");
						Out.WriteLine(")");
					}
				}
				else
				{
					// Change the debug file to normal permissions. It was taking on the +x rights from the output file
					Out.WriteLine($"chmod 644 \"{NormalizeFile(DebugFile)}\"");
				}
			}
			else
			{
				// If we have disabled objcopy then we need to create a dummy debug file
				Out.WriteLine($"echo DummyDebug >> \"{NormalizeFile(DebugFile)}\"");
			}

			action.ProducedItems.Add(DebugFile);

			return Out.ToString();
		}

		private static bool ShouldUseLibcxx()
		{
			// set UE_LINUX_USE_LIBCXX to either 0 or 1. If unset, defaults to 1.
			string? UseLibcxxEnvVarOverride = Environment.GetEnvironmentVariable("UE_LINUX_USE_LIBCXX");
			if (String.IsNullOrEmpty(UseLibcxxEnvVarOverride) || UseLibcxxEnvVarOverride == "1")
			{
				return true;
			}
			return false;
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_WarningsAndErrors(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			base.GetCompileArguments_WarningsAndErrors(CompileEnvironment, Arguments);

			Arguments.Add("-Wno-undefined-bool-conversion"); // hides checking if 'this' pointer is null
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_Optimizations(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			base.GetCompileArguments_Optimizations(CompileEnvironment, Arguments);

			if (CompileEnvironment.bCodeCoverage)
			{
				Arguments.Add("-O0");
				if (ShouldUseLibcxx())
				{
					Arguments.Add("--coverage"); // gcov
				}
				else
				{
					Arguments.Add("-fprofile-instr-generate -fcoverage-mapping"); // llvm-cov
				}
			}
			else if (!CompileEnvironment.bOptimizeCode) // optimization level
			{
				Arguments.Add("-O0");
			}
			else
			{
				// Don't over optimise if using Address/MemorySanitizer or you'll get false positive errors due to erroneous optimisation of necessary Address/MemorySanitizer instrumentation.
				if (Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer) || Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer))
				{
					Arguments.Add("-O1 -g");

					// This enables __asan_default_options() in UnixCommonStartup.h which disables the leak detector
					Arguments.Add("-DDISABLE_ASAN_LEAK_DETECTOR=1");
				}
				else if (Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer))
				{
					Arguments.Add("-O1 -g");
				}
				else
				{
					if (CompileEnvironment.OptimizationLevel == OptimizationMode.Size)
					{
						Arguments.Add("-Oz");
						if (CompileEnvironment.Architecture == UnrealArch.Arm64)
						{
							Arguments.Add("-moutline");
						}
					}
					else if (CompileEnvironment.OptimizationLevel == OptimizationMode.SizeAndSpeed)
					{
						Arguments.Add("-Os");
						if (CompileEnvironment.Architecture == UnrealArch.Arm64)
						{
							Arguments.Add("-moutline");
						}
					}
					else
					{
						if (CompileEnvironment.bPGOOptimize || CompileEnvironment.bPGOProfile)
						{
							// -Os tends to be both faster and smaller than -O3 when PGO is enabled
							Arguments.Add("-Os");
						}
						else
						{
							Arguments.Add("-O3");
						}
					}

					if (!CompileEnvironment.bAllowLTCG
						&& !CompileEnvironment.bPGOProfile
						&& !HasLinuxSanitizerEnabled()
						&& Info.ClangVersion.Major >= 18)
					{
						Arguments.Add("-mllvm -enable-ext-tsp-block-placement=1");
					}

					if (CompileEnvironment.bPGOOptimize
						&& !Options.HasFlag(ClangToolChainOptions.SampleBasedPGO)
						&& !Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler)
						&& !HasLinuxSanitizerEnabled()
						&& Info.ClangVersion.Major >= 18
						&& !CompilerToolchainOverlay.IsMfsDisabled())
					{
						// Split cold basic blocks of hot functions into .text.split.<fn> for tighter I-cache packing (IRPGO).
						Arguments.Add("-fsplit-machine-functions");
					}
					else if (CompileEnvironment.bPGOProfile
						&& !Options.HasFlag(ClangToolChainOptions.SampleBasedPGO)
						&& Info.ClangVersion.Major >= 18
						&& !CompilerToolchainOverlay.IsTemporalPgoDisabled())
					{
						// Record startup function order timestamps in .profraw/.profdata for LLD --bp-startup-sort=function.
						Arguments.Add("-mllvm -pgo-temporal-instrumentation");
					}
				}
			}

			bool bRetainFramePointers = CompileEnvironment.bRetainFramePointers
				|| Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer) || Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer) || Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer)
				|| CompileEnvironment.Configuration == CppConfiguration.Debug;

			if (CompileEnvironment.Configuration == CppConfiguration.Shipping)
			{

				if (!bRetainFramePointers)
				{
					Arguments.Add("-fomit-frame-pointer");
				}
			}
			// switches to help debugging
			else if (CompileEnvironment.Configuration == CppConfiguration.Debug)
			{
				Arguments.Add("-fno-inline");                   // disable inlining for better debuggability (e.g. callstacks, "skip file" in gdb)
				Arguments.Add("-fstack-protector");             // detect stack smashing
			}

			if (bRetainFramePointers)
			{
				Arguments.Add("-fno-optimize-sibling-calls");
				Arguments.Add("-fno-omit-frame-pointer");
			}
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_Debugging(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			base.GetCompileArguments_Debugging(CompileEnvironment, Arguments);

			// debug info
			// bCreateDebugInfo is normally set for all configurations, including Shipping - this is needed to enable callstack in Shipping builds (proper resolution: UEPLAT-205, separate files with debug info)
			if (CompileEnvironment.bCreateDebugInfo)
			{
				Arguments.Add("-gdwarf-4");

				if (bGdbIndexSection)
				{
					// Generate .debug_pubnames and .debug_pubtypes sections in a format suitable for conversion into a
					// GDB index. This option is only useful with a linker that can produce GDB index version 7.
					Arguments.Add("-ggnu-pubnames");
				}

				if (Options.HasFlag(ClangToolChainOptions.TuneDebugInfoForLLDB))
				{
					Arguments.Add("-glldb");
				}

				if (CompileEnvironment.bDebugLineTablesOnly)
				{
					Arguments.Add("-gline-tables-only");
				}
			}

			if (CompileEnvironment.bHideSymbolsByDefault)
			{
				bool bHiddenMonolithic = false;
				// With merge modules we use version-script to control visibility instead.
				if (!bMergeModules)
				{
					if (CompileEnvironment.bIsBuildingDLL)
					{
						Arguments.Add("-fvisibility-ms-compat");
					}
					else
					{
						// This is a *fun* one, but if we aren't building a DLL lets just mark
						// all symbols hidden. This avoids us putting symbols into symbol tables
						// when the only symbol that matters for monolithic is main!
						Arguments.Add("-fvisibility=hidden");
						bHiddenMonolithic = true;
					}
				}

				Arguments.Add("-fvisibility-inlines-hidden");
				if (CompilerVersionGreaterOrEqual(16, 0, 0)
					&& bHiddenMonolithic
					&& TargetRules?.LinkType == TargetLinkType.Monolithic
					&& !CompileEnvironment.bIsBuildingDLL
					&& !bMergeModules)
				{
					Arguments.Add("-fvisibility-inlines-hidden-static-local-var");
				}

				if (ShouldEnableWholeProgramVTables(CompileEnvironment, bHiddenMonolithic))
				{
					AddWholeProgramVTablesCompileArguments(Arguments);
				}
			}
		}

		/// <inheritdoc/>
		protected override void GetCompilerArguments_Sanitizers(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			base.GetCompilerArguments_Sanitizers(CompileEnvironment, Arguments);

			// UBSan
			if (Options.HasFlag(ClangToolChainOptions.EnableUndefinedBehaviorSanitizer))
			{
				Arguments.Add("-fno-sanitize=vptr");
			}

			// MSan
			if (Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer))
			{
				// Force using the ANSI allocator if MSan is enabled
				// -fsanitize-memory-track-origins adds a 1.5x-2.5x slow down ontop of MSan normal amount of overhead
				// -fsanitize-memory-track-origins=1 is faster but collects only allocation points but not intermediate stores
				Arguments.Add("-fsanitize-memory-track-origins");
			}
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_Global(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			// build up the commandline common to C and C++

			// These aren't supported on Linux at this time
			Arguments.Add("-DUSE_DEBUG_LOGGING=0");
			Arguments.Add("-DUSE_EVENT_LOGGING=0");

			// always select the driver g++ in-case we are using a different binary for clang, such as clang/clang-cl
			Arguments.Add("--driver-mode=g++");

			if (Options.HasFlag(ClangToolChainOptions.CompressDebugFile))
			{
				Arguments.Add(ShouldUseZstdDebug() ? "-gz=zstd" : "-gz=zlib");
			}

			if (ShouldUseLibcxx())
			{
				Arguments.Add("-nostdinc++");
				// LinuxInfo.BaseLinuxPath should only be null in the case that we've been forced to use the system compiler.
				// In that case, project build.cs files should be adjusted to include the relevant directories to the system include paths
				if (!PlatformSDK.ForceUseSystemCompiler() && LinuxInfo.BaseLinuxPath != null)
				{
					Arguments.Add(GetSystemIncludePathArgument(DirectoryReference.Combine(LinuxInfo.BaseLinuxPath, "include"), CompileEnvironment));
					Arguments.Add(GetSystemIncludePathArgument(DirectoryReference.Combine(LinuxInfo.BaseLinuxPath, "include", "c++", "v1"), CompileEnvironment));
				}
			}

			if (CompilerVersionGreaterOrEqual(12, 0, 0))
			{
				Arguments.Add("-fbinutils-version=2.36");
			}

			if (CompileEnvironment.Architecture == UnrealArch.Arm64)
			{
				Arguments.Add("-funwind-tables");               // generate unwind tables as they are needed for backtrace (on x86(64) they are generated implicitly)
			}

			Arguments.Add("-fno-math-errno");               // do not assume that math ops have side effects

			Arguments.Add(GetRTTIFlag(CompileEnvironment)); // flag for run-time type info

			if (CompileEnvironment.Architecture == UnrealArch.X64)
			{
				Arguments.Add("-mssse3"); // enable ssse3 by default for x86. This is default on for MSVC so lets reflect that here
			}

			//Arguments.Add("-DOPERATOR_NEW_INLINE=FORCENOINLINE");

			if (CompileEnvironment.bIsBuildingDLL)
			{
				Arguments.Add("-fPIC");
				if (!HasLinuxSanitizerEnabled())
				{
					Arguments.Add("-fno-semantic-interposition");
				}
				// Use local-dynamic TLS model. This generates less efficient runtime code for __thread variables, but avoids problems of running into
				// glibc/ld.so limit (DTV_SURPLUS) for number of dlopen()'ed DSOs with static TLS (see e.g. https://www.cygwin.com/ml/libc-help/2013-11/msg00033.html)
				Arguments.Add("-ftls-model=local-dynamic");
			}
			else
			{
				Arguments.Add("-ffunction-sections");
				Arguments.Add("-fdata-sections");
			}

			// only suppress if happen to be using a system compiler and we have not explicitly requested pie
			if (!CompileEnvironment.bIsBuildingDLL)
			{
				if (CompileEnvironment.bUsePIE)
				{
					Arguments.Add("-fPIE");
				}
				else
				{
					// Compiling with -fno-PIE will cause functions implemented
					// in shared libraries to be declared as dso_local, which
					// results in function addresses in the main executable
					// resolving to PLT stubs instead of the address of the true
					// function. This breaks function pointer equality.
					if (!bMergeModules)
					{
						Arguments.Add("-fno-PIE");
					}
				}
			}

			if (CompileEnvironment.bUseStackProtection)
			{
				Arguments.Add("-fstack-protector");
			}

			if (PlatformSDK.bVerboseCompiler)
			{
				Arguments.Add("-v");                            // for better error diagnosis
			}

			if (CrossCompiling())
			{
				Arguments.Add($"-target {CompileEnvironment.Architecture.LinuxName}");        // Set target triple
				string NormalizedSysRoot = NormalizeCommandLinePath(LinuxInfo.BaseLinuxPath!, CompileEnvironment.RootPaths);
				Arguments.Add($"--sysroot=\"{NormalizedSysRoot}\"");
				if (LinuxInfo.bUsingOverlayClang)
				{
					Arguments.Add($"--gcc-toolchain=\"{NormalizedSysRoot}\"");
				}
			}

			base.GetCompileArguments_Global(CompileEnvironment, Arguments);
		}

		/// <inheritdoc/>
		protected override string EscapePreprocessorDefinition(string Definition)
		{
			string[] SplitData = Definition.Split('=');
			string? Key = SplitData.ElementAtOrDefault(0);
			string? Value = SplitData.ElementAtOrDefault(1);

			if (String.IsNullOrEmpty(Key))
			{
				return "";
			}
			if (!String.IsNullOrEmpty(Value))
			{
				if (!Value.StartsWith('\"') && (Value.Contains(' ', StringComparison.Ordinal) || Value.Contains('$', StringComparison.Ordinal)))
				{
					Value = Value.Trim('\"');       // trim any leading or trailing quotes
					Value = "\"" + Value + "\"";    // ensure wrap string with double quotes
				}

				// replace double quotes to escaped double quotes if exists
				Value = Value.Replace("\"", "\\\"", StringComparison.Ordinal);
			}

			return Value == null
				? $"{Key}"
				: $"{Key}={Value}";
		}

		public override void PrepareRuntimeDependencies(List<RuntimeDependency> RuntimeDependencies, Dictionary<FileReference, FileReference> TargetFileToSourceFile, DirectoryReference ExeDir)
		{
			// If ASan is enabled we need to copy the companion helper libraries from the MSVC tools bin folder to the
			// target executable folder.
			if (Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableUndefinedBehaviorSanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableLibFuzzer))
			{
				bool bInternalBuild = false;
				if (BuildVersion.TryRead(BuildVersion.GetDefaultFileName(), out BuildVersion? Version))
				{
					bInternalBuild = !Version.IsLicenseeVersion;
				}

				if (bInternalBuild)
				{
					string? InternalSdkPath = UEBuildPlatform.GetSDK(UnrealTargetPlatform.Linux)!.GetInternalSDKPath();
					if (InternalSdkPath != null)
					{
						DirectoryReference InternalSdkPathRef = new(InternalSdkPath);

						FileReference SymbolizerSourcePath = FileReference.Combine(InternalSdkPathRef, "bin/llvm-symbolizer");
						FileReference SymbolizerTargetPath = FileReference.Combine(ExeDir, "llvm-symbolizer");

						RuntimeDependencies.Add(new RuntimeDependency(SymbolizerTargetPath, StagedFileType.NonUFS));
						TargetFileToSourceFile[SymbolizerTargetPath] = SymbolizerSourcePath;
					}
				}

				// Stage the sanitizer runtime .so next to the binary for shared-libsan builds.
				if (Options.HasFlag(ClangToolChainOptions.EnableSharedSanitizer) && LinuxInfo.BaseLinuxPath != null)
				{
					string ArchSubDir = Architecture == UnrealArch.Arm64
						? "linux"
						: "x86_64-unknown-linux-gnu";
					string ArchSuffix = Architecture == UnrealArch.Arm64
						? "aarch64"
						: "x86_64";

					DirectoryReference RuntimeDir = LinuxInfo.OverlayClangResourceDir != null
						? DirectoryReference.Combine(LinuxInfo.OverlayClangResourceDir, "lib", ArchSubDir)
						: DirectoryReference.Combine(
							LinuxInfo.BaseLinuxPath, "lib", "clang",
							Info.ClangVersion.Major.ToString(), "lib", ArchSubDir);

					List<string> SanitizerNames = new();
					if (Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer))
					{
						SanitizerNames.Add("asan");
					}
					if (Options.HasFlag(ClangToolChainOptions.EnableUndefinedBehaviorSanitizer))
					{
						SanitizerNames.Add("ubsan_standalone");
					}

					foreach (string Sanitizer in SanitizerNames)
					{
						// Target filename always matches the SONAME the linker baked into DT_NEEDED.
						string TargetName = $"libclang_rt.{Sanitizer}-{ArchSuffix}.so";
						FileReference TargetLib = FileReference.Combine(ExeDir, TargetName);

						// Source may live under either layout; prefer the arch-suffixed name when present.
						FileReference ArchSuffixedSource = FileReference.Combine(RuntimeDir, TargetName);
						FileReference UnsuffixedSource = FileReference.Combine(RuntimeDir, $"libclang_rt.{Sanitizer}.so");
						FileReference? SourceLib = FileReference.Exists(ArchSuffixedSource) ? ArchSuffixedSource
							: FileReference.Exists(UnsuffixedSource) ? UnsuffixedSource
							: null;

						if (SourceLib != null)
						{
							RuntimeDependencies.Add(new RuntimeDependency(TargetLib, StagedFileType.NonUFS));
							TargetFileToSourceFile[TargetLib] = SourceLib;
						}
						else
						{
							Logger.LogWarning("Sanitizer runtime {Lib} not found in {Dir} - deployed binary will fail to load", TargetName, RuntimeDir);
						}
					}
				}
			}
		}

		protected override void GetLinkArguments_Optimizations(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			base.GetLinkArguments_Optimizations(linkEnvironment, arguments);

			bool bLTOEnabled = Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization);
			bool bSPGOEnabled = Options.HasFlag(ClangToolChainOptions.SampleBasedPGO);
			bool bUseAutoRTFM = Options.HasFlag(ClangToolChainOptions.UseAutoRTFMCompiler);
			bool bNoSanitizer = !HasLinuxSanitizerEnabled();
			bool bHasUserCallGraphOrdering = linkEnvironment.AdditionalArguments.Contains("--call-graph-ordering-file", StringComparison.Ordinal);
			FileReference LldProbeTool = LinuxInfo.CustomLldPath ?? Info.Clang;

			if (bLTOEnabled)
			{
				bool bOptimizeForSpeed = TargetRules == null
					|| (TargetRules.OptimizationLevel != OptimizationMode.Size && TargetRules.OptimizationLevel != OptimizationMode.SizeAndSpeed);
				if (bOptimizeForSpeed && !linkEnvironment.bPGOOptimize && !linkEnvironment.bPGOProfile)
				{
					arguments.Add("-Wl,--lto-O3");
					arguments.Add("-Wl,--lto-CGO3");
				}
				if (!linkEnvironment.bPGOProfile && bNoSanitizer && Info.ClangVersion.Major >= 18)
				{
					arguments.Add("-Wl,-mllvm,-enable-ext-tsp-block-placement=1");
				}

				if (linkEnvironment.Architecture == UnrealArch.Arm64 && TargetRules != null)
				{
					arguments.AddRange(GetArm64CpuTargetArguments(TargetRules.MinArm64CpuTarget));
				}
			}

			// In LLVM 24 LLD ELF (Writer.cpp), Balanced Partitioning (--bp-compression-sort-section / --bp-startup-sort)
			// and --call-graph-profile-sort=cdsort are strictly mutually exclusive; also skip on DLLs (no -ffunction-sections),
			// throwaway PGI builds, and user --call-graph-ordering-file links.
			if (linkEnvironment.Configuration == CppConfiguration.Shipping
				&& !linkEnvironment.bIsBuildingDLL
				&& !linkEnvironment.bPGOOptimize
				&& !linkEnvironment.bPGOProfile
				&& !bHasUserCallGraphOrdering
				&& CompilerToolchainOverlay.SupportsBPCompressionSortSection(LldProbeTool))
			{
				arguments.Add("-Wl,--bp-compression-sort-section=.text.*");
			}

			if (linkEnvironment.bPGOOptimize)
			{
				bool bEnableMfs = !bSPGOEnabled
					&& !bUseAutoRTFM
					&& bNoSanitizer
					&& Info.ClangVersion.Major >= 18
					&& !CompilerToolchainOverlay.IsMfsDisabled();
				if (bEnableMfs)
				{
					if (bLTOEnabled)
					{
						// Clang driver translates -fsplit-machine-functions into -plugin-opt=-function-splitting=all for LLD LTO.
						arguments.Add("-fsplit-machine-functions");
					}
					// Keep .text.hot, .text, .text.split, and .text.unlikely as distinct output sections so MFS cold blocks
					// never get folded back into .text alongside hot functions.
					arguments.Add("-Wl,-z,keep-text-section-prefix");
				}

				if (!linkEnvironment.bIsBuildingDLL && !bHasUserCallGraphOrdering)
				{
					bool bUseStartupSort = !bSPGOEnabled
						&& CompilerToolchainOverlay.IsPgoStartupSortEnabled()
						&& !String.IsNullOrEmpty(linkEnvironment.PGODirectory)
						&& !String.IsNullOrEmpty(linkEnvironment.PGOFilenamePrefix)
						&& CompilerToolchainOverlay.SupportsBPStartupSort(LldProbeTool);
					if (bUseStartupSort)
					{
						DirectoryReference PGODir = new(linkEnvironment.PGODirectory!);
						string NormalizedPgo = NormalizeCommandLinePath(DirectoryReference.Combine(PGODir, linkEnvironment.PGOFilenamePrefix!), linkEnvironment.RootPaths);
						arguments.Add("-Wl,--bp-startup-sort=function");
						arguments.Add($"-Xlinker \"--irpgo-profile={NormalizedPgo}\"");
					}
					else if (CompilerToolchainOverlay.SupportsCallGraphProfileSortCdsort(LldProbeTool))
					{
						arguments.Add("-Wl,--call-graph-profile-sort=cdsort");
					}
				}
			}
			else if (linkEnvironment.bPGOProfile
				&& bLTOEnabled
				&& !bSPGOEnabled
				&& Info.ClangVersion.Major >= 18
				&& !CompilerToolchainOverlay.IsTemporalPgoDisabled())
			{
				arguments.Add("-Wl,-mllvm,-pgo-temporal-instrumentation");
			}
		}

		protected override void GetLinkArguments_Sanitizers(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			base.GetLinkArguments_Sanitizers(linkEnvironment, arguments);

			if (Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableUndefinedBehaviorSanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer) ||
				Options.HasFlag(ClangToolChainOptions.EnableLibFuzzer))
			{
				arguments.Add("-g");

				if (Options.HasFlag(ClangToolChainOptions.EnableSharedSanitizer))
				{
					arguments.Add("-shared-libsan");

					// LLVM 15 compiler-rt introduced a new bug causing ASan to crash when going over net code
					// https://github.com/llvm/llvm-project/issues/59007
					// adding this fixes it, may be required now?
					arguments.Add("-lresolv");
				}

				if (Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer))
				{
					// -fsanitize-memory-track-origins adds a 1.5x-2.5x slow ontop of MSan normal amount of overhead
					// -fsanitize-memory-track-origins=1 is faster but collects only allocation points but not intermediate stores
					arguments.Add("-fsanitize-memory-track-origins");
				}

				if (CrossCompiling())
				{
					// x64 only replaced the linux folder with arch, while on arm64 its still linux
					if (linkEnvironment.Architecture == UnrealArch.Arm64)
					{
						arguments.Add($"-Wl,-rpath=\"{LinuxInfo.BaseLinuxPath}/lib/clang/{Info.ClangVersion.Major}/lib/linux\"");
					}
					else
					{
						arguments.Add($"-Wl,-rpath=\"{LinuxInfo.BaseLinuxPath}/lib/clang/{Info.ClangVersion.Major}/lib/x86_64-unknown-linux-gnu\"");
					}
				}
			}
		}

		protected override void GetLinkArguments_Global(LinkEnvironment LinkEnvironment, List<string> Arguments)
		{
			base.GetLinkArguments_Global(LinkEnvironment, Arguments);

			// always select the driver g++ in-case we are using a different binary for clang, such as clang/clang-cl
			Arguments.Add("--driver-mode=g++");
			if (LinuxInfo.CustomLldPath != null)
			{
				Arguments.Add("-fuse-ld=lld");
				Arguments.Add($"--ld-path=\"{LinuxInfo.CustomLldPath}\"");
			}
			else
			{
				Arguments.Add((BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64) ? "-fuse-ld=lld.exe" : "-fuse-ld=lld");
			}

			if (Options.HasFlag(ClangToolChainOptions.CompressDebugFile))
			{
				Arguments.Add(ShouldUseZstdDebug() ? "-gz=zstd" : "-gz=zlib");
			}

			// debugging symbols
			// Applying to all configurations @FIXME: temporary hack for FN to enable callstack in Shipping builds (proper resolution: UEPLAT-205)
			Arguments.Add("-rdynamic");   // needed for backtrace_symbols()...

			if (LinkEnvironment.bIsBuildingDLL)
			{
				Arguments.Add("-shared");
			}
			else
			{
				// ignore unresolved symbols in shared libs
				Arguments.Add("-Wl,--unresolved-symbols=ignore-in-shared-libs");
			}

			if (LinkEnvironment.bCreateDebugInfo && bGdbIndexSection)
			{
				// Generate .gdb_index section. On my machine, this cuts symbol loading time (breaking at main) from 45
				// seconds to 17 seconds (with gdb v8.3.1).
				Arguments.Add("-Wl,--gdb-index");
			}

			if (LinkEnvironment.bCodeCoverage)
			{
				// Unreal Separates the linking phase and the compilation phase.
				// We pass to clang the flag `--coverage` during the compile time
				// And we link the correct compiler-rt library (shipped by UE, and part of the LLVM toolchain)
				// to every binary produced.
				if (ShouldUseLibcxx())
				{
					Arguments.Add("--coverage"); // gcov
				}
				else
				{
					Arguments.Add("-fprofile-instr-generate"); // llvm-cov
				}
			}
			// RPATH for third party libs
			Arguments.Add("-Wl,-rpath=${ORIGIN}");
			Arguments.Add("-Wl,-rpath-link=${ORIGIN}");
			Arguments.Add("-Wl,-rpath=${ORIGIN}/..");   // for modules that are in sub-folders of the main Engine/Binary/Linux folder
			Arguments.Add("-Wl,-rpath=${ORIGIN}/NotForLicensees");   // a common subfolder
			if (LinkEnvironment.Architecture == UnrealArch.X64)
			{
				Arguments.Add("-Wl,-rpath=${ORIGIN}/../../../Engine/Binaries/ThirdParty/Qualcomm/Linux");
			}
			else
			{
				// x86_64 is now using updated ICU that doesn't need extra .so
				Arguments.Add($"-Wl,-rpath=${{ORIGIN}}/../../../Engine/Binaries/ThirdParty/ICU/icu4c-53_1/Unix/{LinkEnvironment.Architecture.LinuxName}");
			}

			// @FIXME: Workaround for generating RPATHs for launching on devices UE-54136
			Arguments.Add("-Wl,-rpath=${ORIGIN}/../../../Engine/Binaries/ThirdParty/PhysX3/Unix/x86_64-unknown-linux-gnu");

			// Some OS ship ld with new ELF dynamic tags, which use DT_RUNPATH vs DT_RPATH. Since DT_RUNPATH do not propagate to dlopen()ed DSOs,
			// this breaks the editor on such systems. See https://kenai.com/projects/maxine/lists/users/archive/2011-01/message/12 for details
			Arguments.Add("-Wl,--disable-new-dtags");

			// This severely improves runtime linker performance. Without using FixDeps the impact on link time is not as big.
			Arguments.Add("-Wl,--as-needed");

			// Additionally speeds up editor startup by 1-2s
			Arguments.Add("-Wl,--hash-style=gnu");

			// This apparently can help LLDB speed up symbol lookups
			Arguments.Add("-Wl,--build-id");
			if (!LinkEnvironment.bIsBuildingDLL)
			{
				Arguments.Add("-Wl,--gc-sections");

				if (LinkEnvironment.bUsePIE)
				{
					Arguments.Add("-pie");
				}
				else
				{
					Arguments.Add("-Wl,-no-pie");
				}
			}

			if (CrossCompiling())
			{
				Arguments.Add($"-target {LinkEnvironment.Architecture.LinuxName}");        // Set target triple
				DirectoryReference SysRootPath = LinuxInfo.BaseLinuxPath!;
				string NormalizedSysRoot = NormalizeCommandLinePath(SysRootPath, LinkEnvironment.RootPaths);
				Arguments.Add($"--sysroot=\"{NormalizedSysRoot}\"");
				if (LinuxInfo.bUsingOverlayClang)
				{
					Arguments.Add($"--gcc-toolchain=\"{NormalizedSysRoot}\"");
				}

				// Linking with the toolchain on linux appears to not search usr/
				if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Linux)
				{
					Arguments.Add($"-B\"{NormalizeCommandLinePath(DirectoryReference.Combine(SysRootPath, "usr", "lib"), LinkEnvironment.RootPaths)}\"");
					Arguments.Add($"-B\"{NormalizeCommandLinePath(DirectoryReference.Combine(SysRootPath, "usr", "lib64"), LinkEnvironment.RootPaths)}\"");
					Arguments.Add($"-L\"{NormalizeCommandLinePath(DirectoryReference.Combine(SysRootPath, "usr", "lib"), LinkEnvironment.RootPaths)}\"");
					Arguments.Add($"-L\"{NormalizeCommandLinePath(DirectoryReference.Combine(SysRootPath, "usr", "lib64"), LinkEnvironment.RootPaths)}\"");
				}
			}

			if (TargetRules?.bIdenticalCodeFolding == true && LinkEnvironment.Configuration != CppConfiguration.Debug)
			{
				Arguments.Add("-Wl,--icf=safe");
			}

			if (LinkEnvironment.Configuration == CppConfiguration.Shipping)
			{
				Arguments.Add("-Wl,-O3");
			}
		}

		static string GetArchiveArguments()
		{
			return " rcs";
		}

		// cache the location of NDK tools
		protected bool bIsCrossCompiling;

		/// <summary>
		/// Maps a cross-referenced DLL's real output .so to its import-library stub .so, which dependents link against.
		/// </summary>
		private readonly Dictionary<FileItem, FileItem> LinkToImportStubFileList = [];

		protected override CPPOutput CompileCPPFiles(CppCompileEnvironment CompileEnvironment, IEnumerable<FileItem> InputFiles, DirectoryReference OutputDir, string ModuleName, IActionGraphBuilder Graph)
		{
			if (ShouldSkipCompile(CompileEnvironment))
			{
				return new CPPOutput();
			}

			List<string> GlobalArguments = [];
			if (!CompileEnvironment.bHasSharedResponseFile)
			{
				GetCompileArguments_Global(CompileEnvironment, GlobalArguments);
			}

			//UEBuildPlatform BuildPlatform = UEBuildPlatform.GetBuildPlatform(CompileEnvironment.Platform);

			// Create a compile action for each source file.
			CPPOutput Result = new();
			foreach (FileItem SourceFile in InputFiles)
			{
				CompileCPPFile(CompileEnvironment, SourceFile, OutputDir, ModuleName, Graph, GlobalArguments, Result);
			}

			return Result;
		}

		// Import-library stub .so for single-pass cross-referenced linking. Kept in an ImportLib subfolder; its
		// filename equals the real lib's so its DT_SONAME (derived from the filename by UbaObjTool) names the real lib.
		public static FileItem GetImportStubOutput(DirectoryReference intermediateDir, FileItem output)
		{
			return FileItem.GetItemByFileReference(FileReference.Combine(intermediateDir, "ImportLib", output.Name));
		}

		static FileReference GetUbaObjToolHostPath()
		{
			if (OperatingSystem.IsWindows())
			{
				string arch = System.Runtime.InteropServices.RuntimeInformation.ProcessArchitecture == System.Runtime.InteropServices.Architecture.Arm64 ? "arm64" : "x64";
				return FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", "UnrealBuildAccelerator", arch, "UbaObjTool.exe");
			}
			if (OperatingSystem.IsMacOS())
			{
				return FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Mac", "UnrealBuildAccelerator", "UbaObjTool");
			}
			string hostDir = System.Runtime.InteropServices.RuntimeInformation.ProcessArchitecture == System.Runtime.InteropServices.Architecture.Arm64 ? "LinuxArm64" : "Linux";
			return FileReference.Combine(Unreal.EngineDirectory, "Binaries", hostDir, "UnrealBuildAccelerator", "UbaObjTool");
		}

		/// <summary>
		/// Creates an action to archive all the .o files into single .a file
		/// </summary>
		public FileItem CreateArchiveAndIndex(LinkEnvironment LinkEnvironment, IActionGraphBuilder Graph)
		{
			// Create an archive action
			Action ArchiveAction = Graph.CreateAction(ActionType.Link);
			ArchiveAction.WorkingDirectory = Unreal.EngineSourceDirectory;
			ArchiveAction.CommandPath = Info.Archiver;

			ArchiveAction.bCanExecuteInUBA = OperatingSystem.IsWindows(); // Linker on native linux uses vfork/exec which is not handled in uba right now

			// this will produce a final library
			ArchiveAction.bProducesImportLibrary = true;

			// Add the output file as a production of the link action.
			FileItem OutputFile = FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath);
			ArchiveAction.ProducedItems.Add(OutputFile);
			ArchiveAction.CommandDescription = "Archive";
			ArchiveAction.StatusDescription = Path.GetFileName(OutputFile.AbsolutePath);
			ArchiveAction.CommandArguments += $"{GetArchiveArguments()} \"{OutputFile.AbsolutePath}\"";

			// Add the input files to a response file, and pass the response file on the command-line.
			List<string> InputFileNames = [];
			foreach (FileItem InputFile in LinkEnvironment.InputFiles)
			{
				string InputAbsolutePath = InputFile.AbsolutePath.Replace("\\", "/", StringComparison.Ordinal);
				InputFileNames.Add($"\"{InputAbsolutePath}\"");
				ArchiveAction.PrerequisiteItems.Add(InputFile);
			}

			// this won't stomp linker's response (which is not used when compiling static libraries)
			FileReference ResponsePath = GetResponseFileName(LinkEnvironment, OutputFile);
			if (!ProjectFileGenerator.bGenerateProjectFiles)
			{
				ArchiveAction.ResponseFileContents = [.. InputFileNames];
				FileItem ResponseFileItem = Graph.CreateIntermediateTextFile(ResponsePath, ArchiveAction.ResponseFileContents);
				ArchiveAction.PrerequisiteItems.Add(ResponseFileItem);
			}
			ArchiveAction.CommandArguments += $" @\"{ResponsePath.FullName}\"";

			// Add the additional arguments specified by the environment.
			ArchiveAction.CommandArguments += LinkEnvironment.AdditionalArguments;
			ArchiveAction.CommandArguments = ArchiveAction.CommandArguments.Replace("\\", "/", StringComparison.Ordinal);

			if (BuildHostPlatform.Current.ShellType == ShellType.Sh)
			{
				ArchiveAction.CommandArguments += "'";
			}
			else
			{
				ArchiveAction.CommandArguments += "\"";
			}

			// Only execute linking on the local PC.
			ArchiveAction.bCanExecuteRemotely = false;

			return OutputFile;
		}

		public override FileItem LinkFiles(LinkEnvironment LinkEnvironment, bool bBuildImportLibraryOnly, IActionGraphBuilder Graph)
		{
			Debug.Assert(!bBuildImportLibraryOnly);

			List<string> RPaths = [];

			if (LinkEnvironment.bIsBuildingLibrary || bBuildImportLibraryOnly)
			{
				return CreateArchiveAndIndex(LinkEnvironment, Graph);
			}

			// Create an action that invokes the linker.
			Action LinkAction = Graph.CreateAction(ActionType.Link);
			LinkAction.RootPaths = LinkEnvironment.RootPaths;
			LinkAction.WorkingDirectory = Unreal.EngineSourceDirectory;

			List<string> LinkArguments = [];

			// Get link arguments.
			GetLinkArguments_Global(LinkEnvironment, LinkArguments);

			// Tell the action that we're building an import library here and it should conditionally be
			// ignored as a prerequisite for other actions
			LinkAction.bProducesImportLibrary = LinkEnvironment.bIsBuildingDLL;

			// Add profdata as a prerequisite for pgo optimize
			if (LinkEnvironment.bPGOOptimize && LinkEnvironment.PGODirectory != null && LinkEnvironment.PGOFilenamePrefix != null)
			{
				DirectoryReference PGODir = new(LinkEnvironment.PGODirectory);
				LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(FileReference.Combine(PGODir, LinkEnvironment.PGOFilenamePrefix)));
			}

			FileItem RealOutputFile = FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath);
			FileItem OutputFile = RealOutputFile;

			// Generate this cross-referenced DLL's import-library stub .so from its objects so dependents can link
			// against it directly. Dependents pick it up via LinkToImportStubFileList in the loop below.
			// With -MergeModules the stub is instead produced by the merge exports pass (UbaObjTool /L, same ImportLib/
			// path via GetMergedModulesImportLibPath), so skip here to avoid two actions producing the same file.
			if (LinkEnvironment.bIsBuildingDLL && LinkEnvironment.bIsCrossReferenced && TargetRules?.bMergeModules != true)
			{
				FileItem StubFile = GetImportStubOutput(LinkEnvironment.IntermediateDirectory!, RealOutputFile);
				DirectoryReference.CreateDirectory(StubFile.Location.Directory);

				Action StubAction = Graph.CreateAction(ActionType.Link);
				StubAction.RootPaths = LinkEnvironment.RootPaths;
				StubAction.WorkingDirectory = Unreal.EngineSourceDirectory;
				StubAction.CommandPath = GetUbaObjToolHostPath();
				StubAction.CommandDescription = "Stub";
				StubAction.StatusDescription = StubFile.Location.GetFileName();
				StubAction.bCanExecuteRemotely = false;
				StubAction.bProducesImportLibrary = true;
				StubAction.ProducedItems.Add(StubFile);

				List<string> Args =
				[
					$"-writeimplib={NormalizeCommandLinePath(StubFile, LinkEnvironment.RootPaths)}",
					$"/T:{LinkEnvironment.Platform}",
				];
				foreach (FileItem InputFile in LinkEnvironment.InputFiles)
				{
					if (!InputFile.HasExtension(".o"))
					{
						continue;
					}
					Args.Add(NormalizeCommandLinePath(InputFile, LinkEnvironment.RootPaths));
					StubAction.PrerequisiteItems.Add(InputFile);
				}

				FileReference StubRsp = FileReference.Combine(LinkEnvironment.IntermediateDirectory!, $"{RealOutputFile.Location.GetFileName()}.importstub.rsp");
				StubAction.ResponseFileContents = [.. Args];
				FileItem StubRspItem = Graph.CreateIntermediateTextFile(StubRsp, StubAction.ResponseFileContents);
				StubAction.PrerequisiteItems.Add(StubRspItem);
				StubAction.CommandArguments = $"@\"{NormalizeCommandLinePath(StubRsp, LinkEnvironment.RootPaths)}\"";
			}

			// Add the output file as a production of the link action.
			LinkAction.ProducedItems.Add(OutputFile);

			// LTO/PGO can take a lot of time, make it clear for the user
			if (LinkEnvironment.bPGOProfile)
			{
				LinkAction.CommandDescription = "Link-PGI";
			}
			else if (LinkEnvironment.bPGOOptimize)
			{
				LinkAction.CommandDescription = "Link-PGO";
			}
			else if (LinkEnvironment.bAllowLTCG)
			{
				LinkAction.CommandDescription = "Link-LTO";
			}
			else
			{
				LinkAction.CommandDescription = "Link";
			}

			if (Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization) && Options.HasFlag(ClangToolChainOptions.EnableThinLTO))
			{
				// Set the weight to number of logical cores as lld can max out the available cores
				LinkAction.Weight = SystemUtils.GetLogicalProcessorCount();

				// Disallow remote to prevent this long running action from running on an agent if remote linking is enabled
				LinkAction.bCanExecuteRemotely = false;
			}

			// because the logic choosing between lld and ld is somewhat messy atm (lld fails to link .DSO due to bugs), make the name of the linker clear
			LinkAction.CommandVersion = LinuxInfo.CustomLldPath != null
				? $"{Info.ClangVersionString}+angelo-lld[{CompilerToolchainOverlay.GetToolFingerprint(LinuxInfo.CustomLldPath)}]"
				: Info.ClangVersionString;
			LinkAction.StatusDescription = OutputFile.Location.GetFileName();
			LinkAction.CacheBucket = GetCacheBucket(TargetRules, LinkEnvironment);
			LinkAction.ArtifactMode = ArtifactMode.Enabled;

			// Add the output file to the command-line.
			LinkArguments.Add($"-o \"{NormalizeCommandLinePath(OutputFile, LinkEnvironment.RootPaths)}\"");

			// Add the input files to a response file, and pass the response file on the command-line.
			List<string> ResponseLines = [];
			foreach (FileItem InputFile in LinkEnvironment.InputFiles)
			{
				if (InputFile.HasExtension(".ldscript"))
				{
					ResponseLines.Add($"--version-script=\"{NormalizeCommandLinePath(InputFile, LinkEnvironment.RootPaths)}\"");
				}
				else
				{
					ResponseLines.Add($"\"{NormalizeCommandLinePath(InputFile, LinkEnvironment.RootPaths)}\"");
				}
				LinkAction.PrerequisiteItems.Add(InputFile);
			}

			if (LinkEnvironment.bIsBuildingDLL)
			{
				ResponseLines.Add($"-soname=\"{OutputFile.Location.GetFileName()}\"");
			}

			// Start with the configured LibraryPaths and also add paths to any libraries that
			// we depend on (libraries that we've build ourselves).
			List<DirectoryReference> AllLibraryPaths = LinkEnvironment.SystemLibraryPaths;

			IEnumerable<string> AdditionalLibraries = Enumerable.Concat(LinkEnvironment.SystemLibraries, LinkEnvironment.Libraries.Select(x => x.FullName));
			foreach (string AdditionalLibrary in AdditionalLibraries)
			{
				string? PathToLib = Path.GetDirectoryName(AdditionalLibrary);
				if (!String.IsNullOrEmpty(PathToLib))
				{
					DirectoryReference PathToLibDirectory = new(PathToLib);
					if (!AllLibraryPaths.Contains(PathToLibDirectory))
					{
						AllLibraryPaths.Add(PathToLibDirectory);
					}
				}

				if ((
						AdditionalLibrary.Contains("Plugins", StringComparison.Ordinal) ||
						AdditionalLibrary.Contains("Binaries/", StringComparison.Ordinal) ||
						AdditionalLibrary.Contains("Binaries\\", StringComparison.Ordinal)
					) &&
					Path.GetDirectoryName(AdditionalLibrary) != Path.GetDirectoryName(RealOutputFile.AbsolutePath))
				{
					string RelativePath = new FileReference(AdditionalLibrary).Directory.MakeRelativeTo(RealOutputFile.Location.Directory);

					if (LinkEnvironment.bIsBuildingDLL)
					{
						// Remove the root Unreal.RootDirectory from the RuntimeLibaryPath
						string AdditionalLibraryRootPath = new FileReference(AdditionalLibrary).Directory.MakeRelativeTo(Unreal.RootDirectory);

						// Figure out how many dirs we need to go back
						string RelativeRootPath = Unreal.RootDirectory.MakeRelativeTo(RealOutputFile.Location.Directory);

						// Combine the two together ie. number of ../ + the path after the root
						RelativePath = Path.Combine(RelativeRootPath, AdditionalLibraryRootPath);
					}

					// On Windows, MakeRelativeTo can silently fail if the engine and the project are located on different drives
					if (CrossCompiling() && RelativePath.StartsWith(Unreal.RootDirectory.FullName, StringComparison.Ordinal))
					{
						// do not replace directly, but take care to avoid potential double slashes or missed slashes
						string PathFromRootDir = RelativePath.Replace(Unreal.RootDirectory.FullName, "", StringComparison.Ordinal);
						// Path.Combine doesn't combine these properly
						RelativePath = ((PathFromRootDir.StartsWith('\\') || PathFromRootDir.StartsWith('/')) ? "..\\..\\.." : "..\\..\\..\\") + PathFromRootDir;
					}

					if (!RPaths.Contains(RelativePath))
					{
						RPaths.Add(RelativePath);
						ResponseLines.Add($"-rpath=\"${{ORIGIN}}/{RelativePath.Replace('\\', '/')}\"");
					}
				}
			}

			foreach (string RuntimeLibaryPath in LinkEnvironment.RuntimeLibraryPaths)
			{
				string RelativePath = RuntimeLibaryPath;

				if (!RelativePath.StartsWith('$'))
				{
					if (LinkEnvironment.bIsBuildingDLL)
					{
						// Remove the root Unreal.RootDirectory from the RuntimeLibaryPath
						string RuntimeLibraryRootPath = new DirectoryReference(RuntimeLibaryPath).MakeRelativeTo(Unreal.RootDirectory);

						// Figure out how many dirs we need to go back
						string RelativeRootPath = Unreal.RootDirectory.MakeRelativeTo(RealOutputFile.Location.Directory);

						// Combine the two together ie. number of ../ + the path after the root
						RelativePath = Path.Combine(RelativeRootPath, RuntimeLibraryRootPath);
					}
					else
					{
						string RelativeRootPath = new DirectoryReference(RuntimeLibaryPath).MakeRelativeTo(Unreal.RootDirectory);

						// We're assuming that the binary will be placed according to our ProjectName/Binaries/Platform scheme
						RelativePath = Path.Combine("..", "..", "..", RelativeRootPath);
					}
				}

				// On Windows, MakeRelativeTo can silently fail if the engine and the project are located on different drives
				if (CrossCompiling() && RelativePath.StartsWith(Unreal.RootDirectory.FullName, StringComparison.Ordinal))
				{
					// do not replace directly, but take care to avoid potential double slashes or missed slashes
					string PathFromRootDir = RelativePath.Replace(Unreal.RootDirectory.FullName, "", StringComparison.Ordinal);
					// Path.Combine doesn't combine these properly
					RelativePath = ((PathFromRootDir.StartsWith('\\') || PathFromRootDir.StartsWith('/')) ? "..\\..\\.." : "..\\..\\..\\") + PathFromRootDir;
				}

				if (!RPaths.Contains(RelativePath))
				{
					RPaths.Add(RelativePath);
					ResponseLines.Add($"-rpath=\"${{ORIGIN}}/{RelativePath.Replace('\\', '/')}\"");
				}
			}

			ResponseLines.Add($"-rpath-link=\"{(LinkEnvironment.RootPaths.bUseVfs ? NormalizeCommandLinePath(RealOutputFile.Directory.Location, LinkEnvironment.RootPaths) :  RealOutputFile.Directory.FullName)}\"");

			// Add the library paths to the argument list.
			foreach (DirectoryReference LibraryPath in AllLibraryPaths)
			{
				ResponseLines.Add($"-L\"{NormalizeCommandLinePath(LibraryPath, LinkEnvironment.RootPaths)}\"");
			}

			// Pre-2.25 ld has symbol resolution problems when .so are mixed with .a in a single --start-group/--end-group
			// when linking with --as-needed.
			// Move external libraries to a separate --start-group/--end-group to fix it (and also make groups smaller and faster to link).
			// See https://github.com/EpicGames/UnrealEngine/pull/2778 and https://github.com/EpicGames/UnrealEngine/pull/2793 for discussion
			List<string> ExternalLibraries = [];

			// libcrypto.a and libssl.a share one version script per link; only handle the first of them.
			bool bOpenSSLIsolationHandled = false;

			// add libraries in a library group
			ResponseLines.Add(String.Format("--start-group"));

			foreach (string AdditionalLibrary in AdditionalLibraries)
			{
				if (String.IsNullOrEmpty(Path.GetDirectoryName(AdditionalLibrary)))
				{
					// library was passed just like "jemalloc", turn it into -ljemalloc
					ExternalLibraries.Add($"-l{AdditionalLibrary}");
				}
				else if (Path.GetExtension(AdditionalLibrary) == ".a")
				{
					// static library passed in
					FileReference AdditionalLibraryReference = new(AdditionalLibrary);

					// libcrypto/libssl contain number of functions that are being used in different DSOs. FIXME: generalize?
					if (LinkEnvironment.bIsBuildingDLL && (AdditionalLibraryReference.FullName.Contains("libcrypto", StringComparison.Ordinal) || AdditionalLibraryReference.FullName.Contains("libssl", StringComparison.Ordinal)))
					{
						ResponseLines.Add($"--whole-archive \"{NormalizeCommandLinePath(AdditionalLibraryReference, LinkEnvironment.RootPaths)}\" --no-whole-archive");

						// Version-namespace the bundled OpenSSL so a host process' system libcrypto/libssl can't
						// interpose it (and vice versa). Not --exclude-libs: that would confine an OpenSSL instance (with its state) to each DSO.
						// Skip for MergeModules since it already hides OpenSSL via its own "local: *;" script and this would
						// override that (exact match beats "*"), which is likely not desirable.
						if (!bOpenSSLIsolationHandled && TargetRules?.bMergeModules != true)
						{
							FileReference OpenSSLVersionScript = FileReference.Combine(AdditionalLibraryReference.Directory, "UE_OpenSSL.ver");
							if (FileReference.Exists(OpenSSLVersionScript))
							{
								ResponseLines.Add("--undefined-version");
								ResponseLines.Add($"--version-script=\"{NormalizeCommandLinePath(OpenSSLVersionScript, LinkEnvironment.RootPaths)}\"");
								LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(OpenSSLVersionScript));
							}
							else
							{
								// Missing .ver means this link keeps unversioned OpenSSL symbols and stays exposed to
								// interposition by a system libcrypto/libssl. Regenerate with GenerateLinuxVersionScript.py.
								Logger.LogWarning("{Output}: no UE_OpenSSL.ver next to {Archive} - linking bundled OpenSSL without symbol isolation. Regenerate with GenerateLinuxVersionScript.py", OutputFile.Location.GetFileName(), AdditionalLibraryReference.FullName);
							}
							bOpenSSLIsolationHandled = true;
						}
					}
					else
					{
						ResponseLines.Add($"\"{NormalizeCommandLinePath(AdditionalLibraryReference, LinkEnvironment.RootPaths)}\"");
					}

					LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(AdditionalLibraryReference));
				}
				else
				{
					// Skip over full-pathed library dependencies when building DLLs to avoid circular
					// dependencies.
					FileItem LibraryDependency = FileItem.GetItemByPath(AdditionalLibrary);

					if (LinkToImportStubFileList.TryGetValue(LibraryDependency, out FileItem? StubItem))
					{
						// Link single-pass against the import stub .so by full path (so it wins over the real lib's -L dir).
						// Its DT_SONAME == the real lib's filename, so the dependent's DT_NEEDED still names the real lib.
						ResponseLines.Add($"\"{NormalizeCommandLinePath(StubItem, LinkEnvironment.RootPaths)}\"");
						LinkAction.PrerequisiteItems.Add(StubItem);
						continue;
					}

					string LibName = Path.GetFileNameWithoutExtension(AdditionalLibrary);
					if (LibName.StartsWith("lib", StringComparison.Ordinal))
					{
						// Remove lib prefix
						LibName = LibName[3..];
					}
					else if (LibraryDependency.Exists)
					{
						// The library exists, but it is not prefixed with "lib", so force the
						// linker to find it without that prefix by prepending a colon to
						// the file name.
						LibName = $":{LibraryDependency.Name}";
					}
					string LibLinkFlag = $"-l{LibName}";

					LinkAction.PrerequisiteItems.Add(LibraryDependency);
					ExternalLibraries.Add(LibLinkFlag);
				}
			}

			ResponseLines.Add("--end-group");

			FileReference ResponseFileName = GetResponseFileName(LinkEnvironment, OutputFile);
			LinkAction.ResponseFileContents = [.. ResponseLines];
			FileItem ResponseFileItem = Graph.CreateIntermediateTextFile(ResponseFileName, LinkAction.ResponseFileContents);

			LinkArguments.Add($"-Wl,@\"{NormalizeCommandLinePath(ResponseFileName, LinkEnvironment.RootPaths)}\"");
			LinkAction.PrerequisiteItems.Add(ResponseFileItem);

			LinkArguments.Add("-Wl,--start-group");
			LinkArguments.AddRange(ExternalLibraries);

			// make unresolved symbols an error, unless a) building a cross-referenced DSO  b) we opted out
			if ((!LinkEnvironment.bIsBuildingDLL || !LinkEnvironment.bIsCrossReferenced) && !LinkEnvironment.bIgnoreUnresolvedSymbols)
			{
				// This will make the linker report undefined symbols the current module, but ignore in the dependent DSOs.
				// It is tempting, but may not be possible to change that report-all - due to circular dependencies between our libs.
				LinkArguments.Add("-Wl,--unresolved-symbols=ignore-in-shared-libs");
			}
			LinkArguments.Add("-Wl,--end-group");

			LinkArguments.Add("-lrt"); // needed for clock_gettime()
			LinkArguments.Add("-lm"); // math

			if (ShouldUseLibcxx())
			{
				// libc++ and its abi lib
				LinkArguments.Add("-nodefaultlibs");
				DirectoryReference LibCxxLibDir = DirectoryReference.Combine(LinuxInfo.BaseLinuxPath!, "lib64");
				LinkArguments.Add($"\"{NormalizeCommandLinePath(FileReference.Combine(LibCxxLibDir, "libc++.a"), LinkEnvironment.RootPaths)}\"");
				LinkArguments.Add($"\"{NormalizeCommandLinePath(FileReference.Combine(LibCxxLibDir, "libc++abi.a"), LinkEnvironment.RootPaths)}\"");
				LinkArguments.Add("-lm");
				LinkArguments.Add("-lc");
				LinkArguments.Add("-lpthread"); // pthread_mutex_trylock is missing from libc stubs
				LinkArguments.Add("-lgcc_s");
				LinkArguments.Add("-lgcc");
			}

			// these can be helpful for understanding the order of libraries or library search directories
			if (PlatformSDK.bVerboseLinker)
			{
				LinkArguments.Add("-Wl,--verbose");
				LinkArguments.Add("-Wl,--trace");
				LinkArguments.Add("-v");
			}

			// Add the additional arguments specified by the environment.
			LinkArguments.Add(LinkEnvironment.AdditionalArguments);
			LinkArguments = [.. LinkArguments.Select(x => x.Replace("\\\\", "/", StringComparison.Ordinal))];
			LinkArguments = [.. LinkArguments.Select(x => x.Replace("\\", "/", StringComparison.Ordinal))];

			bool bUseCmdExe = BuildHostPlatform.Current.ShellType == ShellType.Cmd;
			FileReference ShellBinary = BuildHostPlatform.Current.Shell;
			string ExecuteSwitch = bUseCmdExe ? " /C" : ""; // avoid -c so scripts don't need +x

			// Linux has issues with scripts and parameter expansion from curely brakets
			if (!bUseCmdExe)
			{
				LinkArguments = [.. LinkArguments.Select(x => x.Replace("{", "'{", StringComparison.Ordinal))];
				LinkArguments = [.. LinkArguments.Select(x => x.Replace("}", "}'", StringComparison.Ordinal))];
				LinkArguments = [.. LinkArguments.Select(x => x.Replace("$'{", "'${", StringComparison.Ordinal))]; // fixing $'{ORIGIN}' to be '${ORIGIN}'
			}

			string LinkScriptName = String.Format((bUseCmdExe ? "Link-{0}.bat" : "Link-{0}.sh"), OutputFile.Location.GetFileName());
			FileReference LinkScriptFullPath = FileReference.Combine(LinkEnvironment.IntermediateDirectory!, LinkScriptName);

			LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(LinkScriptFullPath));

			{
				FileReference LinkResponseFileName = GetResponseFileName(LinkEnvironment, FileItem.GetItemByFileReference(FileReference.Combine(OutputFile.Location.Directory, $"{OutputFile.Name}.link")));
				LinkAction.ResponseFileContents = [.. LinkArguments];
				FileItem LinkResponseFileItem = Graph.CreateIntermediateTextFile(LinkResponseFileName, LinkAction.ResponseFileContents);
				LinkAction.PrerequisiteItems.Add(LinkResponseFileItem);

				StringWriter LinkWriter = new();
				if (bUseCmdExe)
				{
					LinkWriter.NewLine = "\r\n";
					LinkWriter.WriteLine("@echo off");
					LinkWriter.WriteLine("rem Automatically generated by UnrealBuildTool");
					LinkWriter.WriteLine("rem *DO NOT EDIT*");
					LinkWriter.WriteLine();
					LinkWriter.WriteLine($"\"{NormalizeCommandLinePath(Info.Clang, LinkEnvironment.RootPaths).Replace('/', '\\')}\" @\"{NormalizeCommandLinePath(LinkResponseFileItem, LinkEnvironment.RootPaths).Replace('/', '\\')}\"");
					LinkWriter.WriteLine("if %errorlevel% neq 0 exit 1");
					LinkWriter.WriteLine(GetDumpEncodeDebugCommand(LinkEnvironment, OutputFile, LinkAction));
					LinkWriter.WriteLine("exit 0");
				}
				else
				{
					LinkWriter.NewLine = "\n";
					LinkWriter.WriteLine("#!/bin/sh");
					LinkWriter.WriteLine("# Automatically generated by UnrealBuildTool");
					LinkWriter.WriteLine("# *DO NOT EDIT*");
					LinkWriter.WriteLine();
					LinkWriter.WriteLine("set -o errexit");
					LinkWriter.WriteLine($"\"{NormalizeCommandLinePath(Info.Clang, LinkEnvironment.RootPaths)}\" @\"{NormalizeCommandLinePath(LinkResponseFileItem, LinkEnvironment.RootPaths)}\"");
					LinkWriter.WriteLine(GetDumpEncodeDebugCommand(LinkEnvironment, OutputFile, LinkAction));
				}
				Directory.CreateDirectory(Path.GetDirectoryName(LinkScriptFullPath.FullName)!);
				Graph.CreateIntermediateTextFile(LinkScriptFullPath, LinkWriter.ToString());
			}

			LinkAction.CommandPath = ShellBinary;

			// This must maintain the quotes around the LinkScriptFullPath
			LinkAction.CommandArguments = ExecuteSwitch + " \"" + LinkScriptFullPath.FullName + "\"";

			// Only execute linking on the local PC.
			LinkAction.bCanExecuteRemotely = false;

			return RealOutputFile;
		}

		public override void SetupBundleDependencies(ReadOnlyTargetRules Target, IEnumerable<UEBuildBinary> Binaries, string GameName)
		{
			// Populate the lookup table from real output to its import-library stub
			lock (LinkToImportStubFileList)
			{
				foreach (UEBuildBinary binary in Binaries)
				{
					if (binary.bCreateImportLibrarySeparately)
					{
						// Precompiled binaries produce no import-library stub, so dependents link the real .so.
						if (binary.bUsePrecompiled)
						{
							continue;
						}

						FileItem output = FileItem.GetItemByFileReference(binary.OutputFilePath);
						LinkToImportStubFileList.Add(output, GetImportStubOutput(binary.IntermediateDirectory, output));
					}
				}
			}
		}

		public void StripSymbols(FileReference SourceFile, FileReference TargetFile, ILogger Logger)
		{
			if (SourceFile != TargetFile)
			{
				// Strip command only works in place so we need to copy original if target is different
				File.Copy(SourceFile.FullName, TargetFile.FullName, true);
			}

			ProcessStartInfo StartInfo = new()
			{
				FileName = LinuxInfo.Objcopy.FullName,
				Arguments = "--strip-debug \"" + TargetFile.FullName + "\"",
				UseShellExecute = false,
				CreateNoWindow = true
			};
			Utils.RunLocalProcessAndLogOutput(StartInfo, Logger);
		}

		public override void AddExtraToolArguments(IList<string> ExtraArguments)
		{
			// We explicitly include the clang include directories so tools like IWYU can run outside of the clang directory.
			// More info: https://github.com/include-what-you-use/include-what-you-use#how-to-install
			string? InternalSdkPath = UEBuildPlatform.GetSDK(UnrealTargetPlatform.Linux)!.GetInternalSDKPath();
			if (InternalSdkPath != null)
			{
				// starting with clang 16.x the directory naming changed to include major version only
				string ClangVersionString = (Info.ClangVersion.Major >= 16) ? Info.ClangVersion.Major.ToString() : Info.ClangVersion.ToString();
				string ClangIncludeDir = LinuxInfo.OverlayClangResourceDir != null
					? System.IO.Path.Combine(LinuxInfo.OverlayClangResourceDir.FullName, "include")
					: System.IO.Path.Combine(InternalSdkPath, "lib", "clang", ClangVersionString, "include");
				ExtraArguments.Add($"-isystem {ClangIncludeDir.Replace("\\", "/", StringComparison.Ordinal)}");
				ExtraArguments.Add($"-isystem {System.IO.Path.Combine(InternalSdkPath, "usr", "include").Replace("\\", "/", StringComparison.Ordinal)}");
			}
		}

		public override string GetExtraLinkFileExtension()
		{
			return "ldscript";
		}

		public override FileReference? GetMergedModulesImportLibPath(DirectoryReference intermediateDirectory, FileReference output)
		{
			return GetImportStubOutput(intermediateDirectory, FileItem.GetItemByFileReference(output)).Location;
		}
	}
}
