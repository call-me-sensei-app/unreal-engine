// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.Json;
using EpicGames.Core;

namespace UnrealBuildTool
{
	/// <summary>
	/// Resolves the Angelo compiler-toolchain LLVM/LLD installation
	/// (https://github.com/call-me-sensei-app/compiler-toolchain) for UBT Clang-based toolchains.
	/// Automatically detects ~/.compiler-toolchain/llvm when installed, or honors explicit overrides via
	/// COMPILER_TOOLCHAIN_LLVM_DIR, UE_COMPILER_TOOLCHAIN_LLVM, UE_ANGELO_LLVM_DIR, or COMPILER_TOOLCHAIN_DIR.
	/// Set UE_REQUIRE_COMPILER_TOOLCHAIN=1 to fail fast in CI when missing; disable explicitly with UE_DISABLE_COMPILER_TOOLCHAIN=1.
	/// </summary>
	internal static class CompilerToolchainOverlay
	{
		public static bool IsTruthy(string? Value)
		{
			return String.Equals(Value, "1", StringComparison.OrdinalIgnoreCase)
				|| String.Equals(Value, "true", StringComparison.OrdinalIgnoreCase)
				|| String.Equals(Value, "yes", StringComparison.OrdinalIgnoreCase);
		}

		public static bool IsFalsy(string? Value)
		{
			return String.Equals(Value, "0", StringComparison.OrdinalIgnoreCase)
				|| String.Equals(Value, "false", StringComparison.OrdinalIgnoreCase)
				|| String.Equals(Value, "no", StringComparison.OrdinalIgnoreCase);
		}

		public static bool IsWholeProgramVTablesEnabled(bool bTargetSetting)
		{
			string? Override = Environment.GetEnvironmentVariable("UE_WHOLE_PROGRAM_VTABLES");
			if (!String.IsNullOrWhiteSpace(Override))
			{
				if (IsFalsy(Override))
				{
					return false;
				}
				if (IsTruthy(Override))
				{
					return true;
				}
			}
			return bTargetSetting;
		}

		public static bool IsSelectiveThinLTOEnabled(bool bTargetSetting)
		{
			string? Override = Environment.GetEnvironmentVariable("UE_SELECTIVE_THINLTO");
			if (!String.IsNullOrWhiteSpace(Override))
			{
				if (IsFalsy(Override))
				{
					return false;
				}
				if (IsTruthy(Override))
				{
					return true;
				}
			}
			return bTargetSetting;
		}

		/// <summary>
		/// Resolves effective Clang path-trimming mode from TargetRules and UE_CLANG_TRIM_PATHS (none|macro|object|default).
		/// Default resolves to Object when bDeterministic is true (Shipping) and Macro otherwise (preserving local debugger DWARF paths).
		/// </summary>
		public static ClangTrimPathsMode ResolveClangTrimPathsMode(ClangTrimPathsMode TargetMode, bool bDeterministic)
		{
			ClangTrimPathsMode Mode = TargetMode;
			string? Override = Environment.GetEnvironmentVariable("UE_CLANG_TRIM_PATHS");
			if (!String.IsNullOrWhiteSpace(Override))
			{
				string Trimmed = Override.Trim();
				if (IsFalsy(Trimmed) || String.Equals(Trimmed, "none", StringComparison.OrdinalIgnoreCase) || String.Equals(Trimmed, "off", StringComparison.OrdinalIgnoreCase))
				{
					Mode = ClangTrimPathsMode.None;
				}
				else if (String.Equals(Trimmed, "macro", StringComparison.OrdinalIgnoreCase))
				{
					Mode = ClangTrimPathsMode.Macro;
				}
				else if (String.Equals(Trimmed, "object", StringComparison.OrdinalIgnoreCase) || String.Equals(Trimmed, "all", StringComparison.OrdinalIgnoreCase) || IsTruthy(Trimmed))
				{
					Mode = ClangTrimPathsMode.Object;
				}
				else if (String.Equals(Trimmed, "default", StringComparison.OrdinalIgnoreCase) || String.Equals(Trimmed, "auto", StringComparison.OrdinalIgnoreCase))
				{
					Mode = ClangTrimPathsMode.Default;
				}
			}

			if (Mode == ClangTrimPathsMode.Default)
			{
				return bDeterministic ? ClangTrimPathsMode.Object : ClangTrimPathsMode.Macro;
			}
			return Mode;
		}

		/// <summary>
		/// Returns true when lean Development/Test debug info tiering is active via TargetRules.bLeanDevDebugInfo or UE_LEAN_DEV_DEBUG_INFO=1.
		/// Never affects Debug, DebugGame, or Shipping configurations.
		/// </summary>
		public static bool IsLeanDevDebugInfoEnabled(ReadOnlyTargetRules Target)
		{
			if (Target.Configuration != UnrealTargetConfiguration.Development && Target.Configuration != UnrealTargetConfiguration.Test)
			{
				return false;
			}

			string? Override = Environment.GetEnvironmentVariable("UE_LEAN_DEV_DEBUG_INFO");
			if (!String.IsNullOrWhiteSpace(Override))
			{
				if (IsFalsy(Override))
				{
					return false;
				}
				if (IsTruthy(Override))
				{
					return true;
				}
			}
			return Target.bLeanDevDebugInfo;
		}

		/// <summary>
		/// Default Tier-1 hot frame-loop closure when Selective ThinLTO is active without an explicit ThinLTOModules list.
		/// Non-engine project modules compiled at OptimizationMode.Speed are also automatically included.
		/// </summary>
		public static readonly HashSet<string> DefaultSelectiveThinLTOModules = new(StringComparer.OrdinalIgnoreCase)
		{
			"Core",
			"CoreUObject",
			"Engine",
			"ApplicationCore",
			"RenderCore",
			"RHI",
			"RHICore",
			"Renderer",
			"VulkanRHI",
			"MetalRHI",
			"OpenGLDrv",
			"SlateCore",
			"AudioMixer",
			"AudioMixerCore",
			"SignalProcessing",
			"AnimGraphRuntime",
			"AnimationCore",
			"ACLPlugin",
			"PhysicsCore",
			"Chaos",
			"ChaosCore",
			"Niagara",
			"NiagaraCore",
			"VectorVM",
			"XRBase",
			"OpenXR",
			"OpenXRHMD",
			"OpenXRMetaQuest",
		};

		private static bool IsClangTarget(ReadOnlyTargetRules Target)
		{
			if (Target.Platform == UnrealTargetPlatform.Win64)
			{
				return Target.WindowsPlatform.Compiler.IsClang();
			}
			return true;
		}

		/// <summary>
		/// Determines whether a specific module should emit ThinLTO bitcode (-flto=thin) or native object code.
		/// When Selective ThinLTO is enabled (bSelectiveThinLTO / UE_SELECTIVE_THINLTO=1) on Clang toolchains,
		/// only Tier-1 hot frame-loop modules (or an explicit ThinLTOModules list) and non-engine project modules
		/// compiled at OptimizationMode.Speed emit ThinLTO bitcode while Tier-2/3 warm/cold modules compile to
		/// native ELF/Mach-O .o files for faster cold/incremental links, lower peak linker RAM, and higher cache hits.
		/// </summary>
		public static bool ShouldModuleUseThinLTO(
			ReadOnlyTargetRules Target,
			bool bBaseAllowLTCG,
			string ModuleName,
			bool bTreatAsEngineModule,
			bool bIsPlugin,
			OptimizationMode ModuleOptLevel,
			bool? ModuleOverride)
		{
			if (!bBaseAllowLTCG)
			{
				return false;
			}
			if (!Target.bPreferThinLTO || !IsClangTarget(Target))
			{
				return true;
			}
			if (!IsSelectiveThinLTOEnabled(Target.bSelectiveThinLTO))
			{
				return true;
			}
			if (ModuleOverride.HasValue)
			{
				return ModuleOverride.Value;
			}
			if (Target.DisableThinLTOModules != null && Target.DisableThinLTOModules.Contains(ModuleName, StringComparer.OrdinalIgnoreCase))
			{
				return false;
			}
			if (Target.ThinLTOModules != null && Target.ThinLTOModules.Count > 0)
			{
				return Target.ThinLTOModules.Contains(ModuleName, StringComparer.OrdinalIgnoreCase);
			}
			if (DefaultSelectiveThinLTOModules.Contains(ModuleName))
			{
				return true;
			}
			return !bTreatAsEngineModule && !bIsPlugin && ModuleOptLevel == OptimizationMode.Speed;
		}

		public static bool IsThinLTOCacheDisabled()
		{
			return IsTruthy(Environment.GetEnvironmentVariable("UE_DISABLE_THINLTO_CACHE"));
		}

		public static bool IsZstdDebugDisabled()
		{
			return IsTruthy(Environment.GetEnvironmentVariable("UE_DISABLE_ZSTD_DEBUG"));
		}

		public static bool IsBPCompressionSortDisabled()
		{
			return IsTruthy(Environment.GetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT"));
		}

		public static bool IsMfsDisabled()
		{
			return IsExplicitlyDisabled() || IsTruthy(Environment.GetEnvironmentVariable("UE_DISABLE_MFS"));
		}

		public static bool IsTemporalPgoDisabled()
		{
			return IsExplicitlyDisabled() || IsTruthy(Environment.GetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO"));
		}

		/// <summary>
		/// Opt-in flag (UE_PGO_STARTUP_SORT=1) selecting LLD --bp-startup-sort=function instead of --call-graph-profile-sort=cdsort
		/// on ELF PGO optimize links (mutually exclusive in LLVM 24 LLD ELF Writer.cpp).
		/// </summary>
		public static bool IsPgoStartupSortEnabled()
		{
			return !IsExplicitlyDisabled() && !IsTemporalPgoDisabled() && IsTruthy(Environment.GetEnvironmentVariable("UE_PGO_STARTUP_SORT"));
		}

		private readonly record struct LldCapabilities(
			bool bSupportsBPCompressionSortSection,
			bool bSupportsBPStartupSort,
			bool bSupportsCallGraphProfileSortCdsort);

		private static readonly ConcurrentDictionary<string, bool> ZstdDebugSupportCache = new(StringComparer.Ordinal);
		private static readonly ConcurrentDictionary<string, LldCapabilities> LldCapabilitiesCache = new(StringComparer.Ordinal);

		private static FileReference? ResolveSiblingLld(FileReference ToolPath)
		{
			string FileName = ToolPath.GetFileName();
			if (FileName.Equals("ld.lld", StringComparison.OrdinalIgnoreCase)
				|| FileName.Equals("ld.lld.exe", StringComparison.OrdinalIgnoreCase))
			{
				return FileReference.Exists(ToolPath) ? ToolPath : null;
			}

			string Suffix = BuildHostPlatform.Current.BinarySuffix;
			FileReference WithSuffix = FileReference.Combine(ToolPath.Directory, $"ld.lld{Suffix}");
			if (FileReference.Exists(WithSuffix))
			{
				return WithSuffix;
			}

			if (!String.IsNullOrEmpty(Suffix))
			{
				FileReference Bare = FileReference.Combine(ToolPath.Directory, "ld.lld");
				if (FileReference.Exists(Bare))
				{
					return Bare;
				}
			}

			return null;
		}

		private static LldCapabilities ProbeLldCapabilities(FileReference LldPath)
		{
			try
			{
				using Process Proc = new();
				Proc.StartInfo.FileName = LldPath.FullName;
				Proc.StartInfo.Arguments = "--help";
				Proc.StartInfo.UseShellExecute = false;
				Proc.StartInfo.RedirectStandardOutput = true;
				Proc.StartInfo.RedirectStandardError = true;
				Proc.StartInfo.CreateNoWindow = true;
				if (!Proc.Start())
				{
					return default;
				}

				System.Threading.Tasks.Task<string> StdErrTask = Proc.StandardError.ReadToEndAsync();
				string StdOut = Proc.StandardOutput.ReadToEnd();
				if (!Proc.WaitForExit(5000))
				{
					try
					{
						Proc.Kill();
					}
					catch
					{
					}
					return default;
				}
				StdErrTask.Wait(1000);

				return new LldCapabilities(
					bSupportsBPCompressionSortSection: StdOut.Contains("--bp-compression-sort-section", StringComparison.Ordinal),
					bSupportsBPStartupSort: StdOut.Contains("--bp-startup-sort", StringComparison.Ordinal)
						&& StdOut.Contains("--irpgo-profile", StringComparison.Ordinal),
					bSupportsCallGraphProfileSortCdsort: StdOut.Contains("--call-graph-profile-sort", StringComparison.Ordinal)
						&& StdOut.Contains("cdsort", StringComparison.Ordinal));
			}
			catch
			{
				return default;
			}
		}

		private static LldCapabilities GetLldCapabilities(FileReference? ToolPath)
		{
			if (ToolPath == null || IsExplicitlyDisabled())
			{
				return default;
			}

			FileReference? LldPath = ResolveSiblingLld(ToolPath);
			if (LldPath == null)
			{
				return default;
			}

			string CacheKey = GetToolFingerprint(LldPath);
			return LldCapabilitiesCache.GetOrAdd(CacheKey, _ => ProbeLldCapabilities(LldPath));
		}

		/// <summary>
		/// Returns true when the ELF ld.lld sibling of ToolPath supports LLD's --bp-compression-sort-section flag.
		/// Probed via `ld.lld --help` and cached per ld.lld fingerprint; opt out via UE_DISABLE_BP_COMPRESSION_SORT=1.
		/// </summary>
		public static bool SupportsBPCompressionSortSection(FileReference? ToolPath)
		{
			return !IsBPCompressionSortDisabled() && GetLldCapabilities(ToolPath).bSupportsBPCompressionSortSection;
		}

		/// <summary>
		/// Returns true when the ELF ld.lld sibling of ToolPath supports LLD's Balanced Partitioning startup function ordering
		/// (--bp-startup-sort=function --irpgo-profile=...). Opt out via UE_DISABLE_TEMPORAL_PGO=1.
		/// </summary>
		public static bool SupportsBPStartupSort(FileReference? ToolPath)
		{
			return !IsTemporalPgoDisabled() && GetLldCapabilities(ToolPath).bSupportsBPStartupSort;
		}

		/// <summary>
		/// Returns true when the ELF ld.lld sibling of ToolPath supports Cache-Directed Sort (--call-graph-profile-sort=cdsort).
		/// </summary>
		public static bool SupportsCallGraphProfileSortCdsort(FileReference? ToolPath)
		{
			return GetLldCapabilities(ToolPath).bSupportsCallGraphProfileSortCdsort;
		}

		private static bool ProbeZstdDebugSupport(FileReference ToolPath)
		{
			try
			{
				string ResolvedPath = ToolPath.FullName;
				try
				{
					FileSystemInfo? TargetInfo = File.ResolveLinkTarget(ToolPath.FullName, returnFinalTarget: true);
					if (TargetInfo != null)
					{
						ResolvedPath = TargetInfo.FullName;
					}
				}
				catch
				{
				}

				DirectoryReference? PrefixDir = new FileReference(ResolvedPath).Directory.ParentDirectory;
				if (PrefixDir != null)
				{
					// 1. Direct LLVM prefix: <prefix>/bin/<tool> -> <prefix>/TOOLCHAIN_INFO.json
					string InfoPath = Path.Combine(PrefixDir.FullName, "TOOLCHAIN_INFO.json");
					if (File.Exists(InfoPath))
					{
						using JsonDocument Doc = JsonDocument.Parse(File.ReadAllText(InfoPath));
						if (Doc.RootElement.TryGetProperty("build_options", out JsonElement BuildOpts)
							&& BuildOpts.TryGetProperty("zstd", out JsonElement ZstdProp)
							&& ZstdProp.ValueKind == JsonValueKind.True)
						{
							return true;
						}
					}

					// 2. Android NDK overlay: <ndk>/toolchains/llvm/prebuilt/<host>/bin/<tool> -> <ndk>/TOOLCHAIN_OVERLAY.txt
					DirectoryReference? Cur = PrefixDir;
					for (int Depth = 0; Depth < 5 && Cur != null; Depth++)
					{
						string OverlayPath = Path.Combine(Cur.FullName, "TOOLCHAIN_OVERLAY.txt");
						if (File.Exists(OverlayPath))
						{
							foreach (string Line in File.ReadLines(OverlayPath))
							{
								if (String.Equals(Line.Trim(), "zstd=1", StringComparison.OrdinalIgnoreCase))
								{
									return true;
								}
							}
							break;
						}
						Cur = Cur.ParentDirectory;
					}
				}
			}
			catch
			{
			}

			return false;
		}

		/// <summary>
		/// Returns true when the given Clang/LLD/LLVM tool executable belongs to an Angelo compiler-toolchain
		/// installation or Android NDK overlay built with static Zstd debug-section compression support.
		/// Cached per tool path + fingerprint; opt out via UE_DISABLE_ZSTD_DEBUG=1.
		/// </summary>
		public static bool SupportsZstdDebug(FileReference? ToolPath)
		{
			if (ToolPath == null || IsExplicitlyDisabled() || IsZstdDebugDisabled())
			{
				return false;
			}

			string CacheKey = GetToolFingerprint(ToolPath);
			return ZstdDebugSupportCache.GetOrAdd(CacheKey, _ => ProbeZstdDebugSupport(ToolPath));
		}

		/// <summary>
		/// Resolves Angelo PGO+ThinLTO dsymutil for macOS/iOS dSYM generation unless disabled or opted out via
		/// UE_APPLE_USE_SYSTEM_DSYMUTIL=1.
		/// </summary>
		public static FileReference? ResolveAppleDsymutilPath()
		{
			if (IsExplicitlyDisabled() || IsTruthy(Environment.GetEnvironmentVariable("UE_APPLE_USE_SYSTEM_DSYMUTIL")))
			{
				return null;
			}
			return ResolveTool("dsymutil");
		}

		public static bool IsExplicitlyDisabled()
		{
			return IsTruthy(Environment.GetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN"));
		}

		public static bool IsRequired()
		{
			return !IsExplicitlyDisabled() && IsTruthy(Environment.GetEnvironmentVariable("UE_REQUIRE_COMPILER_TOOLCHAIN"));
		}

		public static string GetMissingNotice(string Feature)
		{
			return $"NOTE: call-me-sensei-app/compiler-toolchain ({Feature}) not detected; falling back to stock toolchain. "
				+ "Install to ~/.compiler-toolchain/llvm or set COMPILER_TOOLCHAIN_LLVM_DIR "
				+ "(https://github.com/call-me-sensei-app/compiler-toolchain — see docs/COMPILER_TOOLCHAIN.md; "
				+ "set UE_DISABLE_COMPILER_TOOLCHAIN=1 to silence).";
		}

		public static void EnsureAvailableIfRequired(string Feature)
		{
			if (IsRequired())
			{
				throw new BuildException(
					$"UE_REQUIRE_COMPILER_TOOLCHAIN=1 is set, but call-me-sensei-app/compiler-toolchain ({Feature}) was not detected. "
					+ "Install it with: curl -fsSL https://raw.githubusercontent.com/call-me-sensei-app/compiler-toolchain/main/scripts/install.sh "
					+ "| bash -s -- --version v2026.12.1 --components llvm,shaders --prefix \"$HOME/.compiler-toolchain\" "
					+ "(or set COMPILER_TOOLCHAIN_LLVM_DIR / NDKROOT overlay — see docs/COMPILER_TOOLCHAIN.md).");
			}
		}

		private static DirectoryReference? NormalizeBinDir(string? CandidatePath)
		{
			if (String.IsNullOrWhiteSpace(CandidatePath))
			{
				return null;
			}

			string Expanded = CandidatePath.Trim();
			if (Expanded == "~" || Expanded.StartsWith("~/", StringComparison.Ordinal) || Expanded.StartsWith("~\\", StringComparison.Ordinal))
			{
				string Home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
				if (!String.IsNullOrWhiteSpace(Home))
				{
					Expanded = Expanded.Length == 1 ? Home : Path.Combine(Home, Expanded.Substring(2));
				}
			}
			if (!Directory.Exists(Expanded))
			{
				return null;
			}

			string BinSubDir = Path.Combine(Expanded, "bin");
			if (Directory.Exists(BinSubDir))
			{
				return new DirectoryReference(BinSubDir);
			}

			return new DirectoryReference(Expanded);
		}

		/// <summary>
		/// Returns the LLVM/LLD bin directory of the configured compiler-toolchain overlay, or null when disabled or not installed.
		/// Automatically detects ~/.compiler-toolchain/llvm/bin when present on disk.
		/// </summary>
		public static DirectoryReference? ResolveLlvmBinDir()
		{
			if (IsExplicitlyDisabled())
			{
				return null;
			}

			string?[] DirectEnvVars =
			{
				Environment.GetEnvironmentVariable("COMPILER_TOOLCHAIN_LLVM_DIR"),
				Environment.GetEnvironmentVariable("UE_COMPILER_TOOLCHAIN_LLVM"),
				Environment.GetEnvironmentVariable("UE_ANGELO_LLVM_DIR"),
			};

			foreach (string? Candidate in DirectEnvVars)
			{
				DirectoryReference? BinDir = NormalizeBinDir(Candidate);
				if (BinDir != null)
				{
					return BinDir;
				}
			}

			string? ToolchainRoot = Environment.GetEnvironmentVariable("COMPILER_TOOLCHAIN_DIR");
			if (!String.IsNullOrWhiteSpace(ToolchainRoot))
			{
				DirectoryReference? BinDir = NormalizeBinDir(Path.Combine(ToolchainRoot.Trim(), "llvm"));
				if (BinDir != null)
				{
					return BinDir;
				}
			}

			// Auto-detect canonical install path (~/.compiler-toolchain/llvm/bin) by default so
			// developers and coding agents use call-me-sensei-app/compiler-toolchain automatically.
			string Home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
			if (!String.IsNullOrWhiteSpace(Home))
			{
				string DefaultBin = Path.Combine(Home, ".compiler-toolchain", "llvm", "bin");
				if (Directory.Exists(DefaultBin))
				{
					return new DirectoryReference(DefaultBin);
				}
			}

			// Fallback: if an Angelo Android NDK overlay (~/android-ndk-angelo/<ver>) is installed,
			// reuse its overlaid Angelo LLVM 24 bin directory (contains clang-24, ld64.lld, ld.lld, lib/clang/24).
			string? AndroidOverlay = ResolveAndroidNdkOverlay();
			if (!String.IsNullOrWhiteSpace(AndroidOverlay))
			{
				string PrebuiltHost = OperatingSystem.IsMacOS() ? "darwin-x86_64" : (OperatingSystem.IsLinux() ? "linux-x86_64" : "");
				if (!String.IsNullOrEmpty(PrebuiltHost))
				{
					string OverlayBin = Path.Combine(AndroidOverlay, "toolchains", "llvm", "prebuilt", PrebuiltHost, "bin");
					if (File.Exists(Path.Combine(OverlayBin, "ld64.lld")) || File.Exists(Path.Combine(OverlayBin, "clang-24")))
					{
						return new DirectoryReference(OverlayBin);
					}
				}
			}

			return null;
		}

		/// <summary>
		/// Resolves a named executable inside the configured compiler-toolchain LLVM bin directory.
		/// </summary>
		public static FileReference? ResolveTool(string ToolBaseName)
		{
			DirectoryReference? BinDir = ResolveLlvmBinDir();
			if (BinDir == null)
			{
				return null;
			}

			string Suffix = BuildHostPlatform.Current.BinarySuffix;
			FileReference WithSuffix = FileReference.Combine(BinDir, $"{ToolBaseName}{Suffix}");
			if (FileReference.Exists(WithSuffix))
			{
				return WithSuffix;
			}

			if (!String.IsNullOrEmpty(Suffix))
			{
				FileReference Bare = FileReference.Combine(BinDir, ToolBaseName);
				if (FileReference.Exists(Bare))
				{
					return Bare;
				}
			}

			return null;
		}

		/// <summary>
		/// Resolves Angelo ld64.lld for macOS linking unless opted out via UE_MAC_USE_SYSTEM_LD=1,
		/// building with LTO (Apple Clang bitcode uses Darwin-specific attributes that require Apple ld/libLTO),
		/// or building a Shipping configuration (unless UE_MAC_FORCE_LLD=1).
		/// </summary>
		public static FileReference? ResolveMacLldPath(ReadOnlyTargetRules? Target)
		{
			if (IsTruthy(Environment.GetEnvironmentVariable("UE_MAC_USE_SYSTEM_LD")))
			{
				return null;
			}

			if (Target != null && Target.bAllowLTCG)
			{
				return null;
			}

			if (Target != null && Target.Configuration == UnrealTargetConfiguration.Shipping
				&& !IsTruthy(Environment.GetEnvironmentVariable("UE_MAC_FORCE_LLD")))
			{
				return null;
			}

			return ResolveTool("ld64.lld");
		}

		/// <summary>
		/// Resolves Angelo ld64.lld for opt-in iOS non-LTO Dev/Test links (set UE_IOS_USE_LLD=1;
		/// Shipping stays on Apple ld unless UE_IOS_FORCE_LLD=1; LTO always stays on Apple ld for Apple Clang bitcode compatibility).
		/// </summary>
		public static FileReference? ResolveIOSLldPath(ReadOnlyTargetRules? Target)
		{
			if (IsExplicitlyDisabled())
			{
				return null;
			}

			bool bForce = IsTruthy(Environment.GetEnvironmentVariable("UE_IOS_FORCE_LLD"));
			bool bOptIn = bForce || IsTruthy(Environment.GetEnvironmentVariable("UE_IOS_USE_LLD"));
			if (!bOptIn)
			{
				return null;
			}

			if (Target != null && Target.bAllowLTCG)
			{
				return null;
			}

			if (Target != null && Target.Configuration == UnrealTargetConfiguration.Shipping && !bForce)
			{
				return null;
			}

			return ResolveTool("ld64.lld");
		}

		private static bool IsValidAndroidNdkOverlayDir(string CandidateDir)
		{
			if (!Directory.Exists(CandidateDir))
			{
				return false;
			}

			string PrebuiltDir = Path.Combine(CandidateDir, "toolchains", "llvm", "prebuilt");
			if (!Directory.Exists(PrebuiltDir))
			{
				return false;
			}

			string Suffix = BuildHostPlatform.Current.BinarySuffix;
			try
			{
				foreach (string HostDir in Directory.EnumerateDirectories(PrebuiltDir))
				{
					string ClangBin = Path.Combine(HostDir, "bin", $"clang++{Suffix}");
					if (File.Exists(ClangBin))
					{
						return true;
					}
				}
			}
			catch
			{
				return false;
			}

			return false;
		}

		private static string? ExpandHomePath(string? RawPath)
		{
			if (String.IsNullOrWhiteSpace(RawPath))
			{
				return null;
			}

			string Expanded = RawPath.Trim();
			if (Expanded == "~" || Expanded.StartsWith("~/", StringComparison.Ordinal) || Expanded.StartsWith("~\\", StringComparison.Ordinal))
			{
				string Home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
				if (!String.IsNullOrWhiteSpace(Home))
				{
					Expanded = Expanded.Length == 1 ? Home : Path.Combine(Home, Expanded.Substring(2));
				}
			}
			return Expanded;
		}

		/// <summary>
		/// Auto-detects an installed Angelo Android NDK overlay (via ANGELO_ANDROID_NDK_ROOT,
		/// COMPILER_TOOLCHAIN_ANDROID_NDK, or canonical ~/android-ndk-angelo/&lt;ver&gt;) when NDKROOT is not explicitly set.
		/// </summary>
		public static string? ResolveAndroidNdkOverlay()
		{
			if (IsExplicitlyDisabled())
			{
				return null;
			}

			string?[] ExplicitCandidates =
			{
				ExpandHomePath(Environment.GetEnvironmentVariable("ANGELO_ANDROID_NDK_ROOT")),
				ExpandHomePath(Environment.GetEnvironmentVariable("COMPILER_TOOLCHAIN_ANDROID_NDK")),
			};

			foreach (string? Candidate in ExplicitCandidates)
			{
				if (Candidate != null && IsValidAndroidNdkOverlayDir(Candidate))
				{
					return Candidate;
				}
			}

			string Home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
			if (!String.IsNullOrWhiteSpace(Home))
			{
				string OverlayRoot = Path.Combine(Home, "android-ndk-angelo");
				if (IsValidAndroidNdkOverlayDir(OverlayRoot))
				{
					return OverlayRoot;
				}

				if (Directory.Exists(OverlayRoot))
				{
					try
					{
						string? BestCandidate = null;
						Version? BestVersion = null;
						foreach (string SubDir in Directory.EnumerateDirectories(OverlayRoot))
						{
							if (!IsValidAndroidNdkOverlayDir(SubDir))
							{
								continue;
							}
							string Leaf = Path.GetFileName(SubDir);
							if (Version.TryParse(Leaf, out Version? Parsed))
							{
								if (BestVersion == null || Parsed > BestVersion)
								{
									BestVersion = Parsed;
									BestCandidate = SubDir;
								}
							}
							else if (BestCandidate == null)
							{
								BestCandidate = SubDir;
							}
						}
						if (BestCandidate != null)
						{
							return BestCandidate;
						}
					}
					catch
					{
					}
				}
			}

			return null;
		}

		/// <summary>
		/// Returns a stable content/mtime fingerprint for a resolved tool executable so replacing a tool in place
		/// invalidates UBT makefiles and link action CommandVersions.
		/// </summary>
		public static string GetToolFingerprint(FileReference? ToolPath)
		{
			if (ToolPath == null || !FileReference.Exists(ToolPath))
			{
				return "none";
			}
			try
			{
				FileSystemInfo Resolved = File.ResolveLinkTarget(ToolPath.FullName, returnFinalTarget: true) ?? new FileInfo(ToolPath.FullName);
				FileInfo Info = Resolved as FileInfo ?? new FileInfo(Resolved.FullName);
				return $"{ToolPath.FullName}|{Info.Length}|{Info.LastWriteTimeUtc.Ticks}";
			}
			catch
			{
				return ToolPath.FullName;
			}
		}

		/// <summary>
		/// Appends compiler-toolchain overlay and AgentEditor target env state to UBT's external build metadata
		/// so toggling any overlay or target env knob automatically invalidates cached UBT makefiles.
		/// </summary>
		public static void AppendExternalBuildMetadata(StringBuilder Metadata)
		{
			DirectoryReference? BinDir = ResolveLlvmBinDir();
			Metadata.AppendLine($"CompilerToolchainOverlay.BinDir={BinDir?.FullName ?? "none"}");
			if (BinDir != null)
			{
				FileReference? ClangTool = ResolveTool("clang++");
				Metadata.AppendLine($"CompilerToolchainOverlay.Clang={GetToolFingerprint(ClangTool)}");
				Metadata.AppendLine($"CompilerToolchainOverlay.Lld={GetToolFingerprint(ResolveTool("ld.lld"))}");
				Metadata.AppendLine($"CompilerToolchainOverlay.Ld64Lld={GetToolFingerprint(ResolveTool("ld64.lld"))}");
				Metadata.AppendLine($"CompilerToolchainOverlay.LlvmAr={GetToolFingerprint(ResolveTool("llvm-ar"))}");
				Metadata.AppendLine($"CompilerToolchainOverlay.LlvmObjcopy={GetToolFingerprint(ResolveTool("llvm-objcopy"))}");
				Metadata.AppendLine($"CompilerToolchainOverlay.Dsymutil={GetToolFingerprint(ResolveAppleDsymutilPath())}");
				Metadata.AppendLine($"CompilerToolchainOverlay.ZstdDebug={SupportsZstdDebug(ClangTool)}");
			}
			Metadata.AppendLine($"CompilerToolchainOverlay.Disabled={Environment.GetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.Required={Environment.GetEnvironmentVariable("UE_REQUIRE_COMPILER_TOOLCHAIN") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.MacUseSystemLd={Environment.GetEnvironmentVariable("UE_MAC_USE_SYSTEM_LD") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.MacForceLld={Environment.GetEnvironmentVariable("UE_MAC_FORCE_LLD") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.IosUseLld={Environment.GetEnvironmentVariable("UE_IOS_USE_LLD") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.IosForceLld={Environment.GetEnvironmentVariable("UE_IOS_FORCE_LLD") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.AppleUseSystemDsymutil={Environment.GetEnvironmentVariable("UE_APPLE_USE_SYSTEM_DSYMUTIL") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.WholeProgramVTables={Environment.GetEnvironmentVariable("UE_WHOLE_PROGRAM_VTABLES") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.SelectiveThinLTO={Environment.GetEnvironmentVariable("UE_SELECTIVE_THINLTO") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.DisableThinLTOCache={Environment.GetEnvironmentVariable("UE_DISABLE_THINLTO_CACHE") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.DisableZstdDebug={Environment.GetEnvironmentVariable("UE_DISABLE_ZSTD_DEBUG") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.DisableBPCompressionSort={Environment.GetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.DisableMfs={Environment.GetEnvironmentVariable("UE_DISABLE_MFS") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.DisableTemporalPgo={Environment.GetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.PgoStartupSort={Environment.GetEnvironmentVariable("UE_PGO_STARTUP_SORT") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.ClangTrimPaths={Environment.GetEnvironmentVariable("UE_CLANG_TRIM_PATHS") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.LeanDevDebugInfo={Environment.GetEnvironmentVariable("UE_LEAN_DEV_DEBUG_INFO") ?? ""}");

			string? ExplicitNdk = Environment.GetEnvironmentVariable("NDKROOT") ?? Environment.GetEnvironmentVariable("ANDROID_NDK_ROOT");
			string? ActiveNdk = ResolveAndroidNdkOverlay();
			if (String.IsNullOrWhiteSpace(ActiveNdk) || (!String.IsNullOrWhiteSpace(ExplicitNdk) && String.IsNullOrWhiteSpace(Environment.GetEnvironmentVariable("ANGELO_ANDROID_NDK_ROOT")) && String.IsNullOrWhiteSpace(Environment.GetEnvironmentVariable("COMPILER_TOOLCHAIN_ANDROID_NDK"))))
			{
				ActiveNdk = !String.IsNullOrWhiteSpace(ExplicitNdk) ? ExplicitNdk.Replace("\"", "", StringComparison.Ordinal) : ActiveNdk;
			}
			Metadata.AppendLine($"CompilerToolchainOverlay.NdkRootEnv={Environment.GetEnvironmentVariable("NDKROOT") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.AndroidNdkRootEnv={Environment.GetEnvironmentVariable("ANDROID_NDK_ROOT") ?? ""}");
			Metadata.AppendLine($"CompilerToolchainOverlay.AndroidNdkOverlay={ResolveAndroidNdkOverlay() ?? "none"}");
			if (!String.IsNullOrWhiteSpace(ActiveNdk))
			{
				string PrebuiltHost = OperatingSystem.IsMacOS() ? "darwin-x86_64" : (OperatingSystem.IsLinux() ? "linux-x86_64" : "windows-x86_64");
				string Suffix = BuildHostPlatform.Current.BinarySuffix;
				FileReference NdkClang = new(Path.Combine(ActiveNdk, "toolchains", "llvm", "prebuilt", PrebuiltHost, "bin", $"clang++{Suffix}"));
				FileReference NdkLld = new(Path.Combine(ActiveNdk, "toolchains", "llvm", "prebuilt", PrebuiltHost, "bin", $"ld.lld{Suffix}"));
				Metadata.AppendLine($"CompilerToolchainOverlay.AndroidNdkClang={GetToolFingerprint(NdkClang)}");
				Metadata.AppendLine($"CompilerToolchainOverlay.AndroidNdkLld={GetToolFingerprint(NdkLld)}");
				Metadata.AppendLine($"CompilerToolchainOverlay.AndroidNdkZstdDebug={SupportsZstdDebug(NdkClang)}");
			}
			Metadata.AppendLine($"AgentEditor.UniqueBuild={Environment.GetEnvironmentVariable("UE_AGENT_EDITOR_UNIQUE_BUILD") ?? ""}");
			Metadata.AppendLine($"AgentEditor.ExtraPlugins={Environment.GetEnvironmentVariable("UE_AGENT_EDITOR_EXTRA_PLUGINS") ?? ""}");
		}
	}
}
