// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// UE 5.9: opt-in size options for a target. Nothing here changes a target that does not ask for it.

using System;
using System.Collections;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using System.Text.Json;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	public abstract partial class TargetRules
	{
		/// <summary>
		/// UE 5.9: when true, a plugin in <see cref="DisablePlugins"/> stays disabled even when another enabled plugin's
		/// descriptor lists it as a dependency (the default <see cref="ShouldIgnorePluginDependency"/> drops that dependency, and
		/// keeps the run-time plugin manager in step). Without it UBT re-enables such a plugin ("is being enabled but
		/// found in DisablePlugins list") and its modules are built and linked. A module of a dropped plugin that a Build.cs still
		/// links is reported by UBT (the "denied but linked" warning). Default false: 5.8's behaviour.
		/// </summary>
		[CommandLine("-DisabledPluginsOverrideDependencies")]
		public bool bDisabledPluginsOverrideDependencies { get; set; } = false;

		/// <summary>
		/// UE 5.9: objects with static storage duration get no exit-time destructors in this target (Clang's
		/// -fc++-static-destructors=thread-local; thread_local objects keep theirs). Every static object with a non-trivial
		/// destructor otherwise costs a destructor stub and an atexit registration, several tens of thousands in a game (each
		/// static console variable or command among them). Objects that are not static, such as a console command owned by a
		/// class member or a TUniquePtr, are destroyed as before, so they still unregister when their owner goes away. Only for
		/// a monolithic executable, whose code never unloads (not a modular target, nor one compiled as a DLL), and only with a Clang
		/// (clang-cl on Windows) based on LLVM 20.1 or later; on Apple, an Xcode that Apple_SDK.json maps to LLVM 20.1 or later.
		/// UBT refuses it otherwise whenever it builds the target's makefile (not when generating project files).
		/// Default false.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[CommandLine("-NoStaticDestructors")]
		public bool bNoStaticDestructors { get; set; } = false;

		/// <summary>
		/// UE 5.9: write what the trim skill's code attribution needs next to the binary: on Windows the linker map
		/// (sets <see cref="bCreateMapFile"/>), on Wasm the wasm-ld map (<c>&lt;Target&gt;.wasm-ld.map</c>) and the symbol map in every
		/// configuration. Inspect with <c>Engine/Extras/AgentTools/Skills/unreal-trim/scripts/trim_code.py</c>. Default false.
		/// </summary>
		[CommandLine("-WriteSizeReport")]
		public bool bWriteSizeReport
		{
			get => bWriteSizeReportPrivate;
			set
			{
				bWriteSizeReportPrivate = value;
				if (value)
				{
					bCreateMapFile = true;
				}
			}
		}
		private bool bWriteSizeReportPrivate;

		/// <summary>
		/// UE 5.9: a text file naming source files that this target compiles favouring size. On MSVC, each listed file's
		/// #include in its unity file sits between <c>#pragma optimize("s", on)</c> and <c>#pragma optimize("", on)</c>; on
		/// ClangToolChain targets, listed files in unity builds are partitioned into a dedicated <c>-Oz</c>
		/// (<see cref="OptimizationMode.Size"/>) unity bucket so cold files shrink cleanly without polluting headers,
		/// templates, or <c>optnone</c> functions in hot unity blobs. One source path per line, relative to the root directory
		/// (the one that holds Engine) or to the project directory, or absolute; '#' starts a comment. The list file itself is
		/// absolute or relative to the project directory (falling back to the engine directory when not found in the project
		/// directory, matching <see cref="ApplyTrimProfile(string)"/>), and a change to it makes a new makefile. Only optimized
		/// unity files change. Null (the default): no file changes.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public string? UnityOptimizeForSizeListFile { get; set; }

		/// <summary>
		/// UE 5.9: leave the engine's automation-test suite modules that runtime modules pull in for developer builds
		/// (MassEntityTestSuite, and through it AITestSuite) out of this target. Default false: 5.8 builds them into every
		/// non-Shipping game; the trim profiles set it for game targets. Their tests are then not available in the game.
		/// </summary>
		[CommandLine("-ExcludeEngineTestModules")]
		public bool bExcludeEngineTestModules { get; set; } = false;

		/// <summary>
		/// UE 5.9: the ISPC instruction-set targets this target compiles for x64 and Arm64EC on Windows, Linux and Mac, in place
		/// of the default list (avx512skx-i32x8, avx2, avx, sse4). An ISPC object holds one copy of its kernels per target and
		/// picks the widest one the CPU supports at run time, so a shorter list makes a smaller binary, and runs the kernels with
		/// a narrower instruction set on a CPU whose best target was left out. List them from widest to narrowest: the last one is
		/// the baseline, which every CPU the target supports must run (<see cref="ISPCBaselineOnlyFiles"/> and
		/// <see cref="ISPCStubFiles"/> compile for it). Empty (the default): the default list.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public List<string> ISPCTargetsX64 { get; } = [];

		/// <summary>
		/// UE 5.9: ISPC files that this target compiles for the baseline instruction-set target only (the last of the target's
		/// list) instead of for every target. An entry is a file name ("Example.ispc") or a file-name prefix that ends in '*'
		/// ("Example*"); names compare without case. A single-target ISPC object exports the same function names as a
		/// multi-target one, so callers are unchanged. UBT compiles each ISPC file into one code section, which the linker keeps
		/// or drops as a whole, so this is how the wider copies of kernels that a target rarely runs leave its binary; those
		/// kernels then run with the baseline instruction set on every CPU. Empty (the default): every ISPC file compiles for
		/// every target.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public List<string> ISPCBaselineOnlyFiles { get; } = [];

		/// <summary>
		/// UE 5.9: ISPC files (named as in <see cref="ISPCBaselineOnlyFiles"/>) whose kernels nothing in this target calls. Their
		/// generated header still comes from the real source, so the C++ that includes it compiles unchanged, but their object is
		/// compiled, for the baseline target only, from a stub UBT writes next to it: the functions the file exports, with empty
		/// bodies (a function that returns a value returns zero). The linker cannot drop unreachable ISPC code on its own (see
		/// <see cref="ISPCBaselineOnlyFiles"/>), so this is how it leaves a binary. A stub that runs does nothing, so list only
		/// files whose exports the target never calls (a linker map or a reference graph of the binary shows it). An export the
		/// stub does not provide (a declaration the generator does not recognise) fails the link as an unresolved symbol, so a
		/// missed one cannot ship. Empty (the default): no stubs.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public List<string> ISPCStubFiles { get; } = [];

		/// <summary>
		/// UE 5.9: the trim profiles applied to this target by <see cref="ApplyTrimProfile(string)"/>, in order.
		/// </summary>
		public List<string> AppliedTrimProfiles { get; } = [];

		/// <summary>
		/// UE 5.9: a text file of UCLASS, USTRUCT and UENUM source names (AExampleActor, FExampleStruct, EExampleEnum) that UHT
		/// leaves out of compiled-in registration in this target: one name per line, '#' starts a comment. The type's generated
		/// code is still compiled, but nothing registers it, so unless other code names it the linker drops its code and data.
		/// A listed type that registered reflection data still reaches (a property, parameter, delegate, base or Verse interface,
		/// within class, sparse class data or partial owner) stays registered, and UHT logs each one with the field that keeps it.
		/// A denied type has no UClass, UScriptStruct or UEnum at run time. When native code uses a denied class anyway
		/// (StaticClass(), and so Cast, IsA or NewObject), the run logs it and stops with one fatal error naming every such class
		/// at the end of engine initialization (in a commandlet, once its object system is ready), at once when a class is first used after that check, or at once when an object of it is about to be created (a program target only logs a use that creates no object). Denied structs and enums are not detected. So list only types the target never loads, spawns,
		/// finds, casts to or serializes. The file is absolute or relative to the project directory (the engine directory for a target
		/// without a project); UHT runs again when it changes or when the target's set of UObject modules changes. The configurations of a target share
		/// one generated-code folder, so when they build different UObject modules, build each configuration of a deny-list target in
		/// its own call (the resolution of the last UHT run is the one every configuration compiles). Not supported
		/// with <see cref="bEnableConstInitUObject"/>. Null
		/// (the default): every type is registered.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public string? UHTTypeDenyListFile { get; set; }

		/// <summary>
		/// UE 5.9: a text file of function names (one per line, '#' starts a comment). When it is set, a native UFUNCTION that is
		/// not an event, RPC, exec, delegate or Verse function and is not named in the file gets no reflection data in this
		/// target: no UFunction, no parameter properties and no entry in its class's native function table, so the linker drops
		/// its exec thunk and construct code. Nothing can then call it through reflection (Blueprint, FindFunction and
		/// ProcessEvent, dynamic delegates, script), so the file must name every function the target or its cooked content calls
		/// that way: names in TEXT literals and GET_FUNCTION_NAME_CHECKED, dynamic delegate bindings, OnRep_ and AnimNotify_
		/// functions, Blueprint-called functions. Located like <see cref="UHTTypeDenyListFile"/>; UHT runs again when it changes.
		/// Not supported with <see cref="bEnableConstInitUObject"/>. Null (the default): every function keeps its reflection data.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public string? UHTFunctionKeepListFile { get; set; }

		/// <summary>
		/// Optional file of UCLASS, USTRUCT and UENUM source names (one per line, '#' starts a comment) that UHT must keep
		/// registered even if their owning module is automatically denied via disabled bCompile* switches or listed in
		/// <see cref="UHTTypeDenyListFile"/>. Use this to preserve classes referenced only from native C++ StaticClass() calls.
		/// Not supported with <see cref="bEnableConstInitUObject"/>. Null by default.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public string? UHTTypePreserveListFile { get; set; }

		/// <summary>
		/// Modular runtime component switch: include MovieScene / MovieSceneTracks / LevelSequence runtime modules. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileSequencer { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include HeadMountedDisplay / MRMesh / EyeTracker runtime modules. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileVR { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include Media / MediaAssets / MediaUtils runtime modules. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileMedia { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include HarfBuzz complex text shaping in SlateCore (WITH_HARFBUZZ). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileHarfBuzz { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include audio mixer platform backend and audio codec decoder modules. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileAudio { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include multiplayer/online networking runtime modules (Iris, SessionServices, Replay, HTTP dynamic loads). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileNetworking { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include UMG (and its transitive MovieScene/MovieSceneTracks/Constraints/TimeManagement deps). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileUMG { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include CinematicCamera (and its transitive MovieScene/MovieSceneTracks deps). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileCinematicCamera { get; set; } = true;

		/// <summary>
		/// When true, compiles out desktop FDeferredShadingSceneRenderer instantiation so mobile forward-only targets
		/// (e.g. low-spec Android / Wasm) do not carry unused desktop renderer code.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileMobileForwardOnlyRenderer { get; set; } = false;

		/// <summary>
		/// Cross-platform opt-in switch: include mobile FMobileSceneRenderer and mobile mesh pass processors.
		/// Set to false on desktop/SM5/SM6-only targets (e.g. Desktop-Lumen native builds) to dead-strip mobile renderer code.
		/// Mutually exclusive with <see cref="bCompileMobileForwardOnlyRenderer"/>. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileMobileRenderer { get; set; } = true;

		/// <summary>
		/// Cross-platform opt-in switch: skip linking the Oodle Data static library (liboo2core*) and compile out Oodle
		/// runtime encode/decode calls for targets using Zlib or uncompressed pak/IoStore containers. Default false.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bStripOodleData { get; set; } = false;

		/// <summary>
		/// Modular renderer subsystem switch: include Nanite virtualized geometry passes and TessellationTable.bin. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileNanite { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Virtual Shadow Maps (VSM). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileVirtualShadowMaps { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Streaming / Runtime Virtual Texturing. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileVirtualTexturing { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Groom / HairStrands rendering passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileHairStrands { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include MegaLights stochastic direct lighting passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileMegaLights { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Substrate multi-slab material shading passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileSubstrate { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Heterogeneous Volumes and Sparse Volume Texture passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileHeterogeneousVolumes { get; set; } = true;

		/// <summary>
		/// Modular runtime component switch: include AnimGraphRuntime (AnimBlueprint node evaluation). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileAnimGraphRuntime { get; set; } = true;

		/// <summary>
		/// Modular codec switch: include libPNG decoding/encoding inside ImageWrapper. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompilePNG { get; set; } = true;

		/// <summary>
		/// Modular networking switch: include Iris replication system initialization and net-serializer registration. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileIris { get; set; } = true;

		/// <summary>
		/// Modular audio switch: include concrete AudioMixer device initialization and FMixerDevice creation. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileAudioMixer { get; set; } = true;

		/// <summary>
		/// Modular world switch: include Landscape terrain rendering, vertex factories, and runtime module startup. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileLandscape { get; set; } = true;

		/// <summary>
		/// Modular runtime switch: include TypedElementFramework / TypedElementRuntime engine element registration at init. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileTypedElements { get; set; } = true;

		/// <summary>
		/// Modular physics switch: create Chaos physics scenes and component physics states at runtime (set false for simulation-free viewer/kinematic worlds). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompilePhysicsSimulation { get; set; } = true;

		/// <summary>
		/// Modular physics switch: compile Chaos collision geometry cooking/deserialization, scene queries (raycast/sweep/overlap), and GJK/EPA narrow-phase paths.
		/// Set false only on collision-free viewer/benchmark Shipping targets that do not use Chaos traces, overlaps, or BodySetup collision meshes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileChaosCollision { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include post-process Lens Flares passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileLensFlare { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include post-process Motion Blur passes (preserves TSR velocity generation). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileMotionBlur { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include post-process Depth of Field (Diaphragm / Mobile DOF) passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileDepthOfField { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Volumetric Clouds rendering passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileVolumetricClouds { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Volumetric Fog scattering/voxelization passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileVolumetricFog { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include physical Sky Atmosphere LUT and sky rendering passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileSkyAtmosphere { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Planar Reflection capture and composition passes. Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompilePlanarReflections { get; set; } = true;

		/// <summary>
		/// Modular renderer subsystem switch: include Screen-Space Reflections (desktop &amp; mobile SSR; preserves shared SSGI). Default true.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		public bool bCompileSSR { get; set; } = true;

		/// <summary>
		/// Default dependency filter: drops a dependency on a plugin in <see cref="DisablePlugins"/> when
		/// <see cref="bDisabledPluginsOverrideDependencies"/> is set (UE 5.9); otherwise keeps every dependency (5.8).
		/// Targets that override this keep their own rule (call the base to keep this one too).
		/// </summary>
		public virtual bool ShouldIgnorePluginDependency(PluginInfo parentInfo, PluginReferenceDescriptor descriptor)
		{
			if (!bDisabledPluginsOverrideDependencies || descriptor == null)
			{
				return false;
			}
			return DisablePlugins.Contains(descriptor.Name, StringComparer.OrdinalIgnoreCase)
				|| ProjectDisabledPlugins().Contains(descriptor.Name);
		}

		/// <summary>
		/// Plugins the .uproject disables ("Enabled": false), read once
		/// </summary>
		private HashSet<string> ProjectDisabledPlugins()
		{
			if (ProjectDisabledPluginsCache == null)
			{
				ProjectDisabledPluginsCache = new(StringComparer.OrdinalIgnoreCase);
				if (ProjectFile != null && FileReference.Exists(ProjectFile))
				{
					try
					{
						ProjectDescriptor Project = ProjectDescriptor.FromFile(ProjectFile);
						foreach (PluginReferenceDescriptor Reference in Project.Plugins ?? [])
						{
							if (!Reference.bEnabled)
							{
								ProjectDisabledPluginsCache.Add(Reference.Name);
							}
						}
					}
					catch (Exception Ex)
					{
						throw new BuildException(Ex, "bDisabledPluginsOverrideDependencies: cannot read {0}: {1}", ProjectFile, Ex.Message);
					}
				}
			}
			return ProjectDisabledPluginsCache;
		}
		private HashSet<string>? ProjectDisabledPluginsCache;

		/// <summary>
		/// UE 5.9: applies a trim profile (<c>Engine/Config/TrimProfiles/&lt;Name&gt;.json</c>, or a project's
		/// <c>Config/TrimProfiles/&lt;Name&gt;.json</c>, which wins) to this target: plugin defaults, target switches and
		/// definitions for a client-only game. Call it from the Target.cs constructor after setting Type; every value it sets can
		/// be overridden on the next line. A profile names TargetRules members: booleans, strings, enums by name, and string lists
		/// (appended); configuration blocks ("Debug", "DebugGame", "Development", "Test", "Shipping") hold members applied only to
		/// that configuration, and "Platforms": { "Wasm": { ... } } per platform (which may also contain configuration blocks). An
		/// unknown member name is an error, so a typo never passes silently. Switches that need a unique build environment are
		/// skipped (with a warning) on an installed engine; the plugin lists still apply there, as a monolithic target compiles the
		/// Projects module for itself. A profile cannot set LinkType. The profile file is a makefile dependency of the target.
		/// </summary>
		/// <param name="ProfileName">Profile name, e.g. "WebMinimal" or "DesktopMinimal"</param>
		public void ApplyTrimProfile(string ProfileName)
		{
			FileReference? ProfileFile = null;
			List<FileReference> Candidates = [];
			if (ProjectFile != null)
			{
				Candidates.Add(FileReference.Combine(ProjectFile.Directory, "Config", "TrimProfiles", ProfileName + ".json"));
			}
			Candidates.Add(FileReference.Combine(Unreal.EngineDirectory, "Config", "TrimProfiles", ProfileName + ".json"));
			ProfileFile = Candidates.FirstOrDefault(FileReference.Exists);
			if (ProfileFile == null)
			{
				throw new BuildException("Trim profile '{0}' not found (looked for {1})", ProfileName, String.Join(", ", Candidates.Select(x => x.FullName)));
			}

			// a change to the profile makes a new makefile, as a change to the Target.cs does
			if (!ExternalDependencies.Contains(ProfileFile.FullName))
			{
				ExternalDependencies.Add(ProfileFile.FullName);
			}

			using JsonDocument Document = JsonDocument.Parse(System.IO.File.ReadAllText(ProfileFile.FullName),
				new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
			JsonElement Root = Document.RootElement;
			bool bUnique = !bIsEngineInstalled;
			if (bUnique)
			{
				BuildEnvironment = TargetBuildEnvironment.Unique; // the switches differ from the engine's defaults
			}
			// Least specific first: the root, the platform, the root's configuration block (e.g. Shipping/Development/Test),
			// and the platform's configuration block.
			string ConfigName = Configuration.ToString();
			JsonElement ThisPlatform = default;
			bool bHasPlatform = Root.TryGetProperty("Platforms", out JsonElement Platforms) && Platforms.TryGetProperty(Platform.ToString(), out ThisPlatform);
			ApplyTrimProfileMembers(Root, ProfileFile, bUnique);
			if (bHasPlatform)
			{
				ApplyTrimProfileMembers(ThisPlatform, ProfileFile, bUnique);
			}
			if (Root.TryGetProperty(ConfigName, out JsonElement ConfigBlock))
			{
				ApplyTrimProfileMembers(ConfigBlock, ProfileFile, bUnique);
			}
			if (bHasPlatform && ThisPlatform.TryGetProperty(ConfigName, out JsonElement PlatformConfigBlock))
			{
				ApplyTrimProfileMembers(PlatformConfigBlock, ProfileFile, bUnique);
			}
			if (bNoStaticDestructors && (bShouldCompileAsDLL || LinkType != TargetLinkType.Monolithic))
			{
				Logger?.LogInformation("Trim profile {File}: clearing bNoStaticDestructors for non-executable/DLL library target ({LinkType}, bShouldCompileAsDLL={Dll})",
					ProfileFile.GetFileName(), LinkType, bShouldCompileAsDLL);
				bNoStaticDestructors = false;
			}
			if (!bBuildEditor)
			{
				// UE6 DisallowedModuleDirectories enforcement: trimmed non-Editor targets refuse Engine/Source/Editor modules.
				DisallowedModuleDirectories.Add(DirectoryReference.Combine(Unreal.EngineDirectory, "Source", "Editor"));
			}
			AppliedTrimProfiles.Add(ProfileName);
		}

		/// <summary>
		/// UE 5.9 Fork: backwards-compatible alias for <see cref="ApplyAutoTrimProfile(string?)"/> defaulting to WebLowSpecAndroid.
		/// </summary>
		public void ApplyAutoWebTrimProfile(string FallbackProfileName = "WebLowSpecAndroid")
		{
			ApplyAutoTrimProfile(FallbackProfileName);
		}

		/// <summary>
		/// True when ApplyAutoTrimProfile() wrote or updated Auto&lt;Platform&gt;Minimal.json during target construction,
		/// so BuildMode discards any concurrently preloaded TargetMakefile validated before the update.
		/// </summary>
		internal bool bAutoTrimProfileUpdated { get; private set; }

		/// <summary>
		/// Path to the Auto&lt;Platform&gt;Minimal.json profile applied by ApplyAutoTrimProfile(), used by BuildMode
		/// to invalidate preloaded makefiles of sibling targets/configurations sharing the same AutoProfile.
		/// </summary>
		internal FileReference? AutoTrimProfileFile { get; private set; }

		/// <summary>
		/// Effective AutoTrim enablement state bound directly into each individual TargetMakefile
		/// ("" = not using AutoTrim, "disabled" = bypassed via env/config, "enabled:&lt;AutoProfile&gt;" = active)
		/// so cross-target builds, retries, and env-only enable/disable switches never lose invalidation signals.
		/// </summary>
		internal string AutoTrimEffectiveState { get; private set; } = string.Empty;

		private static readonly ConcurrentDictionary<string, object> AutoTrimProfileLocks = new(StringComparer.OrdinalIgnoreCase);

		/// <summary>
		/// UE 5.9 Fork: unified build-time auto-tree-shaking hook for ALL platforms (Wasm, Android, iOS, Mac, Win64, Linux).
		/// Runs static 5-layer analysis (<c>Engine/Extras/AgentTools/ue59_auto_trim.py --ubt-only --platform &lt;Platform&gt;</c>)
		/// to emit <c>&lt;Project&gt;/Config/TrimProfiles/AutoWebMinimal.json</c> (Wasm) or <c>Auto&lt;Platform&gt;Minimal.json</c>
		/// (Android/IOS/Mac/Win64/Linux) — rewriting ONLY when contents change so unchanged builds never bust makefile caches.
		///
		/// Developer controls (identical across Web and Non-Web):
		/// - Config: <c>&lt;Project&gt;/Config/AutoTrim.json</c> (falls back to <c>Config/WebTreeShake.json</c>).
		/// - Bypass immediately: <c>UE_DISABLE_AUTO_TRIM=1</c> (or <c>UE_DISABLE_WEB_TREE_SHAKE=1</c>).
		/// - Force Dev re-scan: <c>UE_FORCE_AUTO_TRIM=1</c> (or <c>UE_FORCE_WEB_TREE_SHAKE=1</c>, or <c>"DevModeTreeShake": true</c>).
		/// - Invalid config (e.g. typo in <c>ForceInclude</c>) fails fast with a <see cref="BuildException"/> (exit code 2).
		/// - See <c>docs/WEB_AUTO_TREE_SHAKING.md</c>.
		/// </summary>
		public void ApplyAutoTrimProfile(string? FallbackProfileName = null)
		{
			static bool IsTruthyEnv(string? Val)
			{
				if (string.IsNullOrWhiteSpace(Val))
				{
					return false;
				}
				string V = Val.Trim();
				return V == "1"
					|| string.Equals(V, "true", StringComparison.OrdinalIgnoreCase)
					|| string.Equals(V, "yes", StringComparison.OrdinalIgnoreCase);
			}

			static string? GetNonEmptyEnv(string Primary, string Legacy)
			{
				string? P = Environment.GetEnvironmentVariable(Primary);
				if (!string.IsNullOrWhiteSpace(P))
				{
					return P.Trim();
				}
				string? L = Environment.GetEnvironmentVariable(Legacy);
				return string.IsNullOrWhiteSpace(L) ? null : L.Trim();
			}

			static string NormalizePlatformKey(string Raw)
			{
				string L = Raw.Trim().ToLowerInvariant();
				return L switch
				{
					"wasm" or "web" => "Wasm",
					"android" => "Android",
					"ios" or "tvos" or "visionos" => "IOS",
					"mac" or "macos" => "Mac",
					"win64" or "windows" => "Win64",
					"linux" or "linuxarm64" => "Linux",
					_ => Raw.Trim(),
				};
			}

			string RawPlatformName = Platform.ToString();
			string PlatformName = NormalizePlatformKey(RawPlatformName);
			string AutoProfileName = Platform == UnrealTargetPlatform.Wasm
				? "AutoWebMinimal"
				: $"Auto{PlatformName}Minimal";
			string BaseProfile = !string.IsNullOrWhiteSpace(FallbackProfileName)
				? FallbackProfileName!
				: PlatformName switch
				{
					"Wasm" => "WebLowSpecAndroid",
					"Android" => "AndroidLowSpec2021",
					"IOS" => "MobileHighEnd",
					_ => "DesktopMinimal",
				};

			bool bEnabled = true;
			bool bDevModeTreeShake = false;
			string EffectiveMode = "standalone";
			FileReference? ConfigFile = null;

			if (ProjectFile != null)
			{
				if (!ExternalDependencies.Contains(ProjectFile.FullName))
				{
					ExternalDependencies.Add(ProjectFile.FullName);
				}
				// Track Config/*.ini and Platforms/**/Config/*.ini so INI edits invalidate UBT makefile!
				DirectoryReference[] IniRoots = new[]
				{
					DirectoryReference.Combine(ProjectFile.Directory, "Config"),
					DirectoryReference.Combine(ProjectFile.Directory, "Platforms"),
				};
				foreach (DirectoryReference IniRoot in IniRoots)
				{
					if (DirectoryReference.Exists(IniRoot))
					{
						foreach (FileReference IniFile in DirectoryReference.EnumerateFiles(IniRoot, "*.ini", System.IO.SearchOption.AllDirectories))
						{
							if (!ExternalDependencies.Contains(IniFile.FullName))
							{
								ExternalDependencies.Add(IniFile.FullName);
							}
						}
					}
				}
				FileReference FingerprintFile = FileReference.Combine(ProjectFile.Directory, "Saved", "AutoTrim", $"{AutoProfileName}.fingerprint");
				if (FileReference.Exists(FingerprintFile) && !ExternalDependencies.Contains(FingerprintFile.FullName))
				{
					ExternalDependencies.Add(FingerprintFile.FullName);
				}

				FileReference AutoCfgFile = FileReference.Combine(ProjectFile.Directory, "Config", "AutoTrim.json");
				FileReference LegacyWebCfgFile = FileReference.Combine(ProjectFile.Directory, "Config", "WebTreeShake.json");
				if (FileReference.Exists(AutoCfgFile) && FileReference.Exists(LegacyWebCfgFile))
				{
					throw new BuildException(
						"ApplyAutoTrimProfile ({0}): both '{1}' and legacy '{2}' exist! Remove one so settings cannot silently shadow each other.",
						PlatformName, AutoCfgFile.FullName, LegacyWebCfgFile.FullName);
				}
				ConfigFile = FileReference.Exists(AutoCfgFile)
					? AutoCfgFile
					: (FileReference.Exists(LegacyWebCfgFile) ? LegacyWebCfgFile : null);
				if (ConfigFile != null)
				{
					if (!ExternalDependencies.Contains(ConfigFile.FullName))
					{
						ExternalDependencies.Add(ConfigFile.FullName);
					}
					try
					{
						using JsonDocument Doc = JsonDocument.Parse(System.IO.File.ReadAllText(ConfigFile.FullName),
							new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
						JsonElement Root = Doc.RootElement;
						bool bHasBaseProfiles = false;
						if (Root.TryGetProperty("BaseProfiles", out JsonElement BaseProfilesEl))
						{
							if (BaseProfilesEl.ValueKind != JsonValueKind.Object)
							{
								throw new BuildException("{0}: 'BaseProfiles' must be a JSON object mapping platform names to TrimProfile names", ConfigFile.FullName);
							}
							bHasBaseProfiles = true;
							foreach (JsonProperty Prop in BaseProfilesEl.EnumerateObject())
							{
								if (string.Equals(NormalizePlatformKey(Prop.Name), PlatformName, StringComparison.OrdinalIgnoreCase)
									&& Prop.Value.ValueKind == JsonValueKind.String
									&& !string.IsNullOrWhiteSpace(Prop.Value.GetString()))
								{
									BaseProfile = Prop.Value.GetString()!;
								}
							}
						}
						if (!bHasBaseProfiles && Platform == UnrealTargetPlatform.Wasm
							&& Root.TryGetProperty("TrackABaseProfile", out JsonElement BaseEl)
							&& BaseEl.ValueKind == JsonValueKind.String
							&& !string.IsNullOrWhiteSpace(BaseEl.GetString()))
						{
							BaseProfile = BaseEl.GetString()!;
						}
						if (Root.TryGetProperty("Enabled", out JsonElement EnabledEl))
						{
							if (EnabledEl.ValueKind == JsonValueKind.False)
							{
								bEnabled = false;
							}
							else if (EnabledEl.ValueKind != JsonValueKind.True)
							{
								throw new BuildException("{0}: 'Enabled' must be a JSON boolean", ConfigFile.FullName);
							}
						}
						if (Root.TryGetProperty("Mode", out JsonElement ModeEl))
						{
							if (ModeEl.ValueKind != JsonValueKind.String)
							{
								throw new BuildException("{0}: 'Mode' must be a string (standalone | shared-core | off)", ConfigFile.FullName);
							}
							string ModeStr = ModeEl.GetString()!.Trim();
							if (!string.Equals(ModeStr, "standalone", StringComparison.OrdinalIgnoreCase)
								&& !string.Equals(ModeStr, "shared-core", StringComparison.OrdinalIgnoreCase)
								&& !string.Equals(ModeStr, "off", StringComparison.OrdinalIgnoreCase))
							{
								throw new BuildException("{0}: invalid 'Mode' '{1}' (expected standalone | shared-core | off)", ConfigFile.FullName, ModeStr);
							}
							if (string.Equals(ModeStr, "off", StringComparison.OrdinalIgnoreCase))
							{
								bEnabled = false;
								EffectiveMode = "off";
							}
							else
							{
								EffectiveMode = ModeStr.ToLowerInvariant();
							}
						}
						if (Root.TryGetProperty("DevModeTreeShake", out JsonElement DevEl))
						{
							if (DevEl.ValueKind == JsonValueKind.True)
							{
								bDevModeTreeShake = true;
							}
							else if (DevEl.ValueKind != JsonValueKind.False)
							{
								throw new BuildException("{0}: 'DevModeTreeShake' must be a JSON boolean", ConfigFile.FullName);
							}
						}
					}
					catch (BuildException)
					{
						throw;
					}
					catch (Exception Ex)
					{
						throw new BuildException(Ex, "ApplyAutoTrimProfile: failed to parse {0}: {1}", ConfigFile.FullName, Ex.Message);
					}
				}
			}

			// Env overrides (non-empty UE_AUTO_TRIM_MODE > UE_WEB_TREE_SHAKE_MODE; UE_DISABLE_* disables trimming completely!)
			string? EnvMode = GetNonEmptyEnv("UE_AUTO_TRIM_MODE", "UE_WEB_TREE_SHAKE_MODE");
			if (EnvMode != null)
			{
				if (string.Equals(EnvMode, "off", StringComparison.OrdinalIgnoreCase))
				{
					bEnabled = false;
					EffectiveMode = "off";
				}
				else if (string.Equals(EnvMode, "standalone", StringComparison.OrdinalIgnoreCase)
					|| string.Equals(EnvMode, "shared-core", StringComparison.OrdinalIgnoreCase))
				{
					bEnabled = true;
					EffectiveMode = EnvMode.ToLowerInvariant();
				}
				else
				{
					throw new BuildException("ApplyAutoTrimProfile: invalid UE_AUTO_TRIM_MODE / UE_WEB_TREE_SHAKE_MODE '{0}' (expected standalone | shared-core | off)", EnvMode);
				}
			}

			bool bDisabledByEnv = IsTruthyEnv(Environment.GetEnvironmentVariable("UE_DISABLE_AUTO_TRIM"))
				|| IsTruthyEnv(Environment.GetEnvironmentVariable("UE_DISABLE_WEB_TREE_SHAKE"));

			if (ProjectFile == null)
			{
				if (bDisabledByEnv)
				{
					AutoTrimEffectiveState = "disabled";
					Logger.LogInformation("ApplyAutoTrimProfile ({Platform}): disabled via UE_DISABLE_AUTO_TRIM / UE_DISABLE_WEB_TREE_SHAKE — skipping all auto-trimming (stock engine defaults active)", PlatformName);
				}
				return;
			}

			FileReference ScriptFile = FileReference.Combine(Unreal.RootDirectory, "Engine", "Extras", "AgentTools", "ue59_auto_trim.py");
			FileReference AutoProfile = FileReference.Combine(ProjectFile.Directory, "Config", "TrimProfiles", AutoProfileName + ".json");
			AutoTrimProfileFile = AutoProfile;
			FileReference StampFile = FileReference.Combine(ProjectFile.Directory, "Intermediate", "AutoTrim", AutoProfileName + ".stamp");
			object ProfileLock = AutoTrimProfileLocks.GetOrAdd(AutoProfile.FullName, _ => new object());

			if (bDisabledByEnv || !bEnabled)
			{
				AutoTrimEffectiveState = "disabled";
				if (bDisabledByEnv)
				{
					Logger.LogInformation("ApplyAutoTrimProfile ({Platform}): disabled via UE_DISABLE_AUTO_TRIM / UE_DISABLE_WEB_TREE_SHAKE — skipping all auto-trimming (stock engine defaults active)", PlatformName);
				}
				else
				{
					Logger.LogInformation("ApplyAutoTrimProfile ({Platform}): disabled by config/env (Mode=off / Enabled=false) — skipping all auto-trimming (stock engine defaults active)", PlatformName);
				}
				return;
			}

			AutoTrimEffectiveState = $"enabled:{AutoProfileName}";

			FileReference ProjectBaseProfileFile = FileReference.Combine(ProjectFile.Directory, "Config", "TrimProfiles", BaseProfile + ".json");
			FileReference EngineBaseProfileFile = FileReference.Combine(Unreal.EngineDirectory, "Config", "TrimProfiles", BaseProfile + ".json");
			bool bProjectBaseExists = FileReference.Exists(ProjectBaseProfileFile);
			FileReference? ActiveBaseProfileFile = bProjectBaseExists
				? ProjectBaseProfileFile
				: (FileReference.Exists(EngineBaseProfileFile) ? EngineBaseProfileFile : null);
			if (ActiveBaseProfileFile != null && !ExternalDependencies.Contains(ActiveBaseProfileFile.FullName))
			{
				ExternalDependencies.Add(ActiveBaseProfileFile.FullName);
			}
			bool bBuildAsLibrary = (Platform == UnrealTargetPlatform.IOS && IOSPlatform.bBuildAsLibrary)
				|| (Platform == UnrealTargetPlatform.Android && AndroidPlatform.bBuildAsLibrary)
				|| bShouldCompileAsDLL;
			string ExpectedModeToken = $"mode={EffectiveMode},";
			string ExpectedBaseToken = $"base={BaseProfile},";
			string ExpectedBaseSrcToken = bProjectBaseExists ? "baseSrc=project," : "baseSrc=engine,";
			string ExpectedCfgToken = ConfigFile != null ? $"cfg={ConfigFile.GetFileName()}," : "cfg=none,";
			string ExpectedRootsFlags =
				(DirectoryReference.Exists(DirectoryReference.Combine(ProjectFile.Directory, "Source")) ? "S" : "")
				+ (DirectoryReference.Exists(DirectoryReference.Combine(ProjectFile.Directory, "Content")) ? "C" : "")
				+ (DirectoryReference.Exists(DirectoryReference.Combine(ProjectFile.Directory, "Plugins")) ? "P" : "")
				+ (DirectoryReference.Exists(DirectoryReference.Combine(ProjectFile.Directory, "Platforms")) ? "L" : "")
				+ (DirectoryReference.Exists(DirectoryReference.Combine(ProjectFile.Directory, "Intermediate", "Source")) ? "I" : "");
			if (string.IsNullOrEmpty(ExpectedRootsFlags))
			{
				ExpectedRootsFlags = "none";
			}
			string ExpectedRootsToken = bBuildAsLibrary
				? $"roots={ExpectedRootsFlags}, library=true)"
				: $"roots={ExpectedRootsFlags})";
			bool bForce = IsTruthyEnv(Environment.GetEnvironmentVariable("UE_FORCE_AUTO_TRIM"))
				|| IsTruthyEnv(Environment.GetEnvironmentVariable("UE_FORCE_WEB_TREE_SHAKE"));
			lock (ProfileLock)
			{
			if (Configuration != UnrealTargetConfiguration.Shipping && !bDevModeTreeShake && !bForce)
			{
				bool bCanReuseAuto = FileReference.Exists(AutoProfile);
				if (bCanReuseAuto)
				{
					try
					{
						string CachedText = System.IO.File.ReadAllText(AutoProfile.FullName);
						bool bCachedIsLibrary = CachedText.Contains("library=true", StringComparison.Ordinal);
						if (bCachedIsLibrary != bBuildAsLibrary
							|| !CachedText.Contains(ExpectedModeToken, StringComparison.Ordinal)
							|| !CachedText.Contains(ExpectedBaseToken, StringComparison.Ordinal)
							|| !CachedText.Contains(ExpectedBaseSrcToken, StringComparison.Ordinal)
							|| !CachedText.Contains(ExpectedCfgToken, StringComparison.Ordinal)
							|| !CachedText.Contains(ExpectedRootsToken, StringComparison.Ordinal))
						{
							bCanReuseAuto = false;
						}
					}
					catch
					{
						bCanReuseAuto = false;
					}
				}
				if (bCanReuseAuto)
				{
					DateTime AutoMtime = FileReference.GetLastWriteTimeUtc(AutoProfile);
					DateTime EffectiveStamp = AutoMtime;
					if (FileReference.Exists(StampFile))
					{
						DateTime StampMtime = FileReference.GetLastWriteTimeUtc(StampFile);
						if (StampMtime > EffectiveStamp)
						{
							EffectiveStamp = StampMtime;
						}
					}
					if (FileReference.GetLastWriteTimeUtc(ProjectFile) > EffectiveStamp
						|| System.IO.Directory.GetLastWriteTimeUtc(ProjectFile.Directory.FullName) > EffectiveStamp
						|| (ConfigFile != null && FileReference.GetLastWriteTimeUtc(ConfigFile) > EffectiveStamp)
						|| ActiveBaseProfileFile == null
						|| FileReference.GetLastWriteTimeUtc(ActiveBaseProfileFile) > EffectiveStamp
						|| (FileReference.Exists(ScriptFile) && FileReference.GetLastWriteTimeUtc(ScriptFile) > EffectiveStamp))
					{
						bCanReuseAuto = false;
					}
					if (bCanReuseAuto)
					{
						DirectoryReference CfgDir = DirectoryReference.Combine(ProjectFile.Directory, "Config");
						DirectoryReference TrimProfilesDir = DirectoryReference.Combine(CfgDir, "TrimProfiles");
						if (DirectoryReference.Exists(CfgDir))
						{
							// Check Config/ and non-TrimProfiles subdirs so deleted .ini / deleted AutoTrim.json invalidate cleanly!
							if (System.IO.Directory.GetLastWriteTimeUtc(CfgDir.FullName) > EffectiveStamp)
							{
								bCanReuseAuto = false;
							}
							if (bCanReuseAuto)
							{
								foreach (DirectoryReference CfgSub in DirectoryReference.EnumerateDirectories(CfgDir, "*", System.IO.SearchOption.AllDirectories))
								{
									if (CfgSub == TrimProfilesDir || CfgSub.IsUnderDirectory(TrimProfilesDir))
									{
										continue;
									}
									if (System.IO.Directory.GetLastWriteTimeUtc(CfgSub.FullName) > EffectiveStamp)
									{
										bCanReuseAuto = false;
										break;
									}
								}
							}
							if (bCanReuseAuto)
							{
								foreach (FileReference Ini in DirectoryReference.EnumerateFiles(CfgDir, "*.ini", System.IO.SearchOption.AllDirectories))
								{
									if (FileReference.GetLastWriteTimeUtc(Ini) > EffectiveStamp)
									{
										bCanReuseAuto = false;
										break;
									}
								}
							}
						}
					}
					if (bCanReuseAuto)
					{
						// Also invalidate cached AutoProfile if Engine plugins or Build.cs deps were added/removed/updated
						// (including deleting an entire Engine/Platforms/<Plat>/Plugins dir or in-place Engine *.Build.cs edits)!
						DirectoryReference EnginePluginsDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Plugins");
						DirectoryReference EnginePlatformsDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Platforms");
						DirectoryReference EngineRuntimeDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Source", "Runtime");
						List<DirectoryReference> EnginePluginRoots = new();
						if (DirectoryReference.Exists(EnginePluginsDir))
						{
							EnginePluginRoots.Add(EnginePluginsDir);
						}
						if (DirectoryReference.Exists(EnginePlatformsDir))
						{
							if (System.IO.Directory.GetLastWriteTimeUtc(EnginePlatformsDir.FullName) > EffectiveStamp)
							{
								bCanReuseAuto = false;
							}
							if (bCanReuseAuto)
							{
								foreach (DirectoryReference PlatDir in DirectoryReference.EnumerateDirectories(EnginePlatformsDir))
								{
									if (System.IO.Directory.GetLastWriteTimeUtc(PlatDir.FullName) > EffectiveStamp)
									{
										bCanReuseAuto = false;
										break;
									}
									DirectoryReference PlatPlDir = DirectoryReference.Combine(PlatDir, "Plugins");
									if (DirectoryReference.Exists(PlatPlDir))
									{
										EnginePluginRoots.Add(PlatPlDir);
									}
								}
							}
						}
						foreach (DirectoryReference EpRoot in EnginePluginRoots)
						{
							if (!bCanReuseAuto)
							{
								break;
							}
							if (System.IO.Directory.GetLastWriteTimeUtc(EpRoot.FullName) > EffectiveStamp)
							{
								bCanReuseAuto = false;
								break;
							}
							foreach (DirectoryReference SubDir in DirectoryReference.EnumerateDirectories(EpRoot, "*", System.IO.SearchOption.AllDirectories))
							{
								if (System.IO.Directory.GetLastWriteTimeUtc(SubDir.FullName) > EffectiveStamp)
								{
									bCanReuseAuto = false;
									break;
								}
							}
							if (!bCanReuseAuto)
							{
								break;
							}
							foreach (FileReference EpFile in DirectoryReference.EnumerateFiles(EpRoot, "*", System.IO.SearchOption.AllDirectories))
							{
								string EpName = EpFile.GetFileName();
								if ((EpName.EndsWith(".uplugin", StringComparison.OrdinalIgnoreCase)
									|| EpName.EndsWith(".build.cs", StringComparison.OrdinalIgnoreCase))
									&& FileReference.GetLastWriteTimeUtc(EpFile) > EffectiveStamp)
								{
									bCanReuseAuto = false;
									break;
								}
							}
						}
						if (bCanReuseAuto && DirectoryReference.Exists(EngineRuntimeDir))
						{
							if (System.IO.Directory.GetLastWriteTimeUtc(EngineRuntimeDir.FullName) > EffectiveStamp)
							{
								bCanReuseAuto = false;
							}
							if (bCanReuseAuto)
							{
								foreach (DirectoryReference RtSub in DirectoryReference.EnumerateDirectories(EngineRuntimeDir, "*", System.IO.SearchOption.AllDirectories))
								{
									if (System.IO.Directory.GetLastWriteTimeUtc(RtSub.FullName) > EffectiveStamp)
									{
										bCanReuseAuto = false;
										break;
									}
								}
							}
							if (bCanReuseAuto)
							{
								foreach (FileReference RtFile in DirectoryReference.EnumerateFiles(EngineRuntimeDir, "*", System.IO.SearchOption.AllDirectories))
								{
									if (RtFile.GetFileName().EndsWith(".build.cs", StringComparison.OrdinalIgnoreCase)
										&& FileReference.GetLastWriteTimeUtc(RtFile) > EffectiveStamp)
									{
										bCanReuseAuto = false;
										break;
									}
								}
							}
						}
					}
					if (bCanReuseAuto)
					{
						// Also invalidate cached AutoProfile when scanned Source, Content, Plugins, or Platforms files/dirs change!
						string[] ScannedExts = new[] { ".cs", ".uplugin", ".ini", ".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl", ".inc", ".c", ".m", ".mm", ".uasset", ".umap" };
						DirectoryReference[] DepRoots = new[]
						{
							DirectoryReference.Combine(ProjectFile.Directory, "Source"),
							DirectoryReference.Combine(ProjectFile.Directory, "Intermediate", "Source"),
							DirectoryReference.Combine(ProjectFile.Directory, "Content"),
							DirectoryReference.Combine(ProjectFile.Directory, "Plugins"),
							DirectoryReference.Combine(ProjectFile.Directory, "Platforms"),
						};
						foreach (DirectoryReference DepRoot in DepRoots)
						{
							if (!bCanReuseAuto || !DirectoryReference.Exists(DepRoot))
							{
								continue;
							}
							if (System.IO.Directory.GetLastWriteTimeUtc(DepRoot.FullName) > EffectiveStamp)
							{
								bCanReuseAuto = false;
								break;
							}
							foreach (DirectoryReference SubDir in DirectoryReference.EnumerateDirectories(DepRoot, "*", System.IO.SearchOption.AllDirectories))
							{
								if (System.IO.Directory.GetLastWriteTimeUtc(SubDir.FullName) > EffectiveStamp)
								{
									bCanReuseAuto = false;
									break;
								}
							}
							if (!bCanReuseAuto)
							{
								break;
							}
							foreach (FileReference DepFile in DirectoryReference.EnumerateFiles(DepRoot, "*", System.IO.SearchOption.AllDirectories))
							{
								string FileName = DepFile.GetFileName();
								bool bRelevant = false;
								foreach (string Ext in ScannedExts)
								{
									if (FileName.EndsWith(Ext, StringComparison.OrdinalIgnoreCase))
									{
										bRelevant = true;
										break;
									}
								}
								if (bRelevant && FileReference.GetLastWriteTimeUtc(DepFile) > EffectiveStamp)
								{
									bCanReuseAuto = false;
									break;
								}
							}
						}
					}
				}
				if (bCanReuseAuto)
				{
					Logger.LogInformation("ApplyAutoTrimProfile ({Platform}): non-Shipping ({Config}) — reusing up-to-date '{Auto}' (set UE_FORCE_AUTO_TRIM=1 to re-scan)",
						PlatformName, Configuration, AutoProfileName);
					ApplyTrimProfile(AutoProfileName);
					return;
				}
				// Missing or stale AutoProfile: run fast (<0.3s) analyzer so clean Development builds never blindly strip project features via a static base profile!
				Logger.LogInformation("ApplyAutoTrimProfile ({Platform}): non-Shipping ({Config}) — generating/refreshing '{Auto}'",
					PlatformName, Configuration, AutoProfileName);
			}

			if (!FileReference.Exists(ScriptFile))
			{
				if (Configuration == UnrealTargetConfiguration.Shipping)
				{
					throw new BuildException("ApplyAutoTrimProfile ({0}): analyzer script missing at {1}. Set UE_DISABLE_AUTO_TRIM=1 to build without auto-trimming.", PlatformName, ScriptFile.FullName);
				}
				Logger.LogWarning("ApplyAutoTrimProfile ({Platform}): analyzer script not found at {Script}; skipping auto-trim in non-Shipping build", PlatformName, ScriptFile.FullName);
				return;
			}
			if (!ExternalDependencies.Contains(ScriptFile.FullName))
			{
				ExternalDependencies.Add(ScriptFile.FullName);
			}

			// Prefer UE's official bundled Python3 interpreter via EnginePythonLocation (handles Python3/3.13/<Host>!)
			string ResolvePythonExe()
			{
				if (Platform == UnrealTargetPlatform.Wasm)
				{
					string? EmsdkPy = Environment.GetEnvironmentVariable("EMSDK_PYTHON");
					if (!string.IsNullOrWhiteSpace(EmsdkPy) && System.IO.File.Exists(EmsdkPy))
					{
						return EmsdkPy;
					}
				}
				try
				{
					string? HostPy = EnginePythonLocation.GetHostInterpreter()?.FullName;
					if (!string.IsNullOrWhiteSpace(HostPy) && System.IO.File.Exists(HostPy))
					{
						return HostPy;
					}
				}
				catch
				{
					// Fall through to system Python3 fallback.
				}
				return OperatingSystem.IsWindows() ? "py" : "python3";
			}

			byte[]? AutoBytesBefore = null;
			if (FileReference.Exists(AutoProfile))
			{
				try { AutoBytesBefore = System.IO.File.ReadAllBytes(AutoProfile.FullName); } catch { }
			}
			try
			{
				using System.Diagnostics.Process Proc = new();
				Proc.StartInfo.FileName = ResolvePythonExe();
				if (OperatingSystem.IsWindows() && string.Equals(Proc.StartInfo.FileName, "py", StringComparison.OrdinalIgnoreCase))
				{
					Proc.StartInfo.ArgumentList.Add("-3");
				}
				Proc.StartInfo.ArgumentList.Add(ScriptFile.FullName);
				Proc.StartInfo.ArgumentList.Add(ProjectFile.FullName);
				Proc.StartInfo.ArgumentList.Add("--ubt-only");
				Proc.StartInfo.ArgumentList.Add("--non-interactive");
				Proc.StartInfo.ArgumentList.Add("--platform");
				Proc.StartInfo.ArgumentList.Add(PlatformName);
				Proc.StartInfo.ArgumentList.Add("--base-profile");
				Proc.StartInfo.ArgumentList.Add(BaseProfile);
				if (bBuildAsLibrary)
				{
					Proc.StartInfo.ArgumentList.Add("--build-as-library");
				}
				Proc.StartInfo.UseShellExecute = false;
				Proc.StartInfo.RedirectStandardOutput = true;
				Proc.StartInfo.RedirectStandardError = true;
				Proc.StartInfo.StandardOutputEncoding = System.Text.Encoding.UTF8;
				Proc.StartInfo.StandardErrorEncoding = System.Text.Encoding.UTF8;
				Proc.StartInfo.CreateNoWindow = true;
				Proc.Start();

				// Drain stdout & stderr concurrently BEFORE WaitForExit to prevent OS pipe deadlocks and enforce timeout!
				System.Threading.Tasks.Task<string> StdOutTask = Proc.StandardOutput.ReadToEndAsync();
				System.Threading.Tasks.Task<string> StdErrTask = Proc.StandardError.ReadToEndAsync();
				bool bExited = Proc.WaitForExit(60000);
				if (!bExited)
				{
					try { Proc.Kill(entireProcessTree: true); } catch { }
					throw new BuildException("ApplyAutoTrimProfile ({0}): analyzer timed out after 60s (refusing to silently strip). Set UE_DISABLE_AUTO_TRIM=1 to bypass.", PlatformName);
				}
				Proc.WaitForExit();
				string StdOut = StdOutTask.Wait(2000) ? StdOutTask.Result : string.Empty;
				string StdErr = StdErrTask.Wait(2000) ? StdErrTask.Result : string.Empty;

				if (Proc.ExitCode == 2)
				{
					throw new BuildException("ApplyAutoTrimProfile ({0}): invalid AutoTrim/WebTreeShake configuration: {1}", PlatformName, StdErr.Trim());
				}
				if (Proc.ExitCode == 0)
				{
					if (!string.IsNullOrWhiteSpace(StdOut))
					{
						Logger.LogInformation("{Line}", StdOut.Trim());
					}
					if (FileReference.Exists(AutoProfile))
					{
						try
						{
							byte[] AutoBytesAfter = System.IO.File.ReadAllBytes(AutoProfile.FullName);
							if (AutoBytesBefore == null || !AutoBytesBefore.AsSpan().SequenceEqual(AutoBytesAfter))
							{
								bAutoTrimProfileUpdated = true;
							}
							DirectoryReference.CreateDirectory(StampFile.Directory);
							System.IO.File.WriteAllText(StampFile.FullName, DateTime.UtcNow.ToString("O"));
						}
						catch
						{
							bAutoTrimProfileUpdated = true;
						}
						ApplyTrimProfile(AutoProfileName);
						return;
					}
					throw new BuildException("ApplyAutoTrimProfile ({0}): analyzer exited 0 without creating {1}", PlatformName, AutoProfile.FullName);
				}
				throw new BuildException("ApplyAutoTrimProfile ({0}): analyzer failed (exit {1}): {2} (refusing to silently strip; set UE_DISABLE_AUTO_TRIM=1 to bypass)",
					PlatformName, Proc.ExitCode, StdErr.Trim());
			}
			catch (BuildException)
			{
				throw;
			}
			catch (Exception Ex)
			{
				throw new BuildException(Ex, "ApplyAutoTrimProfile ({0}): could not launch python analyzer ({1}). Refusing to silently strip; set UE_DISABLE_AUTO_TRIM=1 to bypass.",
					PlatformName, Ex.Message);
			}
			}
		}

		private void ApplyTrimProfileMembers(JsonElement Object, FileReference ProfileFile, bool bUnique)
		{
			ApplyTrimProfileMembersOnTarget(this, Object, ProfileFile, bUnique, bRootTarget: true);
		}

		private void ApplyTrimProfileMembersOnTarget(object TargetObject, JsonElement Object, FileReference ProfileFile, bool bUnique, bool bRootTarget)
		{
			foreach (JsonProperty Entry in Object.EnumerateObject())
			{
				string Name = Entry.Name;
				if (bRootTarget && (Name == "Debug" || Name == "DebugGame" || Name == "Development" || Name == "Test" || Name == "Shipping"
					|| Name == "Platforms" || Name.StartsWith("//", StringComparison.Ordinal) || Name == "Description"))
				{
					continue;
				}
				if (!bRootTarget && Name.StartsWith("//", StringComparison.Ordinal))
				{
					continue;
				}
				MemberInfo? Member;
				try
				{
					Member = (MemberInfo?)TargetObject.GetType().GetProperty(Name, BindingFlags.Public | BindingFlags.Instance)
						?? TargetObject.GetType().GetField(Name, BindingFlags.Public | BindingFlags.Instance);
				}
				catch (AmbiguousMatchException)
				{
					// a member re-declared with `new` in a derived class: take the most derived one
					Member = TargetObject.GetType().GetProperties(BindingFlags.Public | BindingFlags.Instance).Where(x => x.Name == Name)
						.OrderByDescending(x => Depth(x.DeclaringType)).FirstOrDefault();
				}
				if (Member == null)
				{
					throw new BuildException("Trim profile {0}: '{1}' is not a member of {2}", ProfileFile, Name, TargetObject.GetType().Name);
				}
				// the link type decides the build environment and the binaries, which is the target's own decision; set it in the Target.cs
				if (bRootTarget && Member.Name == nameof(LinkType))
				{
					throw new BuildException("Trim profile {0}: '{1}' cannot be set by a trim profile; set it in the Target.cs", ProfileFile, Name);
				}
				if (!bUnique && Member.GetCustomAttribute<RequiresUniqueBuildEnvironmentAttribute>() != null)
				{
					Logger?.LogWarning("Trim profile {File}: '{Member}' skipped (needs a unique build environment; this engine is installed)", ProfileFile, Name);
					continue;
				}
				try
				{
					ApplyTrimProfileMember(TargetObject, Member, Entry, Name, ProfileFile, bUnique);
				}
				catch (BuildException)
				{
					throw;
				}
				catch (Exception Ex)
				{
					throw new BuildException(Ex, "Trim profile {0}: '{1}' = {2}: {3}", ProfileFile, Name, Entry.Value.GetRawText(), Ex.Message);
				}
			}
		}

		private static int Depth(Type? T)
		{
			int N = 0;
			for (; T != null; T = T.BaseType)
			{
				N++;
			}
			return N;
		}

		private void ApplyTrimProfileMember(object TargetObject, MemberInfo Member, JsonProperty Entry, string Name, FileReference ProfileFile, bool bUnique)
		{
			{
				Type MemberType = Member is PropertyInfo Property ? Property.PropertyType : ((FieldInfo)Member).FieldType;
				object? Current = Member is PropertyInfo P ? P.GetValue(TargetObject) : ((FieldInfo)Member).GetValue(TargetObject);
				if (Entry.Value.ValueKind == JsonValueKind.Object)
				{
					if (Current == null)
					{
						throw new BuildException("Trim profile {0}: sub-object '{1}' is null", ProfileFile, Name);
					}
					ApplyTrimProfileMembersOnTarget(Current, Entry.Value, ProfileFile, bUnique, bRootTarget: false);
					return;
				}
				if (Entry.Value.ValueKind == JsonValueKind.Array)
				{
					IEnumerable<string> Items = Entry.Value.EnumerateArray().Select(x => x.GetString() ?? "");
					if (Current is IList List && !MemberType.IsArray)
					{
						foreach (string Item in Items)
						{
							if (!List.Contains(Item))
							{
								List.Add(Item);
							}
						}
						return;
					}
					if (Current is ISet<string> StringSet)
					{
						foreach (string Item in Items)
						{
							StringSet.Add(Item);
						}
						return;
					}
					if (Current is ISet<DirectoryReference> DirSet)
					{
						foreach (string Item in Items)
						{
							DirectoryReference Dir = System.IO.Path.IsPathRooted(Item)
								? new DirectoryReference(Item)
								: DirectoryReference.Combine(Unreal.RootDirectory, Item);
							DirSet.Add(Dir);
						}
						return;
					}
					if (MemberType == typeof(string[]))
					{
						SetTrimMember(TargetObject, Member, ((string[]?)Current ?? []).Concat(Items).Distinct().ToArray());
						return;
					}
					throw new BuildException("Trim profile {0}: '{1}' is not a list", ProfileFile, Name);
				}
				Type ValueType = Nullable.GetUnderlyingType(MemberType) ?? MemberType;
				object Value;
				if (ValueType == typeof(bool))
				{
					Value = Entry.Value.GetBoolean();
				}
				else if (ValueType == typeof(int))
				{
					Value = Entry.Value.GetInt32();
				}
				else if (ValueType == typeof(string))
				{
					Value = Entry.Value.GetString() ?? "";
				}
				else if (ValueType.IsEnum)
				{
					Value = Enum.Parse(ValueType, Entry.Value.GetString() ?? "", true);
				}
				else
				{
					throw new BuildException("Trim profile {0}: '{1}' has a type the profile cannot set ({2})", ProfileFile, Name, ValueType.Name);
				}
				SetTrimMember(TargetObject, Member, Value);
			}
		}

		private void SetTrimMember(object TargetObject, MemberInfo Member, object Value)
		{
			if (Member is PropertyInfo Property)
			{
				if (!Property.CanWrite)
				{
					throw new BuildException("Trim profile: '{0}' is read-only", Property.Name);
				}
				Property.SetValue(TargetObject, Value);
			}
			else
			{
				((FieldInfo)Member).SetValue(TargetObject, Value);
			}
		}
	}

	public partial class ReadOnlyTargetRules
	{
#pragma warning disable CS1591
		public bool bDisabledPluginsOverrideDependencies => Inner.bDisabledPluginsOverrideDependencies;
		public bool bNoStaticDestructors => Inner.bNoStaticDestructors;
		public bool bWriteSizeReport => Inner.bWriteSizeReport;
		public string? UnityOptimizeForSizeListFile => Inner.UnityOptimizeForSizeListFile;
		public bool bExcludeEngineTestModules => Inner.bExcludeEngineTestModules;
		public IReadOnlyList<string> ISPCTargetsX64 => Inner.ISPCTargetsX64;
		public IReadOnlyList<string> ISPCBaselineOnlyFiles => Inner.ISPCBaselineOnlyFiles;
		public IReadOnlyList<string> ISPCStubFiles => Inner.ISPCStubFiles;
		public IReadOnlyList<string> AppliedTrimProfiles => Inner.AppliedTrimProfiles;
		public string? UHTTypeDenyListFile => Inner.UHTTypeDenyListFile;
		public string? UHTFunctionKeepListFile => Inner.UHTFunctionKeepListFile;
		public string? UHTTypePreserveListFile => Inner.UHTTypePreserveListFile;
		public bool bCompileSequencer => Inner.bCompileSequencer;
		public bool bCompileVR => Inner.bCompileVR;
		public bool bCompileMedia => Inner.bCompileMedia;
		public bool bCompileHarfBuzz => Inner.bCompileHarfBuzz;
		public bool bCompileAudio => Inner.bCompileAudio;
		public bool bCompileNetworking => Inner.bCompileNetworking;
		public bool bCompileUMG => Inner.bCompileUMG;
		public bool bCompileCinematicCamera => Inner.bCompileCinematicCamera;
		public bool bCompileMobileForwardOnlyRenderer => Inner.bCompileMobileForwardOnlyRenderer;
		public bool bCompileMobileRenderer => Inner.bCompileMobileRenderer;
		public bool bStripOodleData => Inner.bStripOodleData;
		public bool bCompileNanite => Inner.bCompileNanite;
		public bool bCompileVirtualShadowMaps => Inner.bCompileVirtualShadowMaps;
		public bool bCompileVirtualTexturing => Inner.bCompileVirtualTexturing;
		public bool bCompileHairStrands => Inner.bCompileHairStrands;
		public bool bCompileMegaLights => Inner.bCompileMegaLights;
		public bool bCompileSubstrate => Inner.bCompileSubstrate;
		public bool bCompileHeterogeneousVolumes => Inner.bCompileHeterogeneousVolumes;
		public bool bCompileAnimGraphRuntime => Inner.bCompileAnimGraphRuntime;
		public bool bCompilePNG => Inner.bCompilePNG;
		public bool bCompileIris => Inner.bCompileIris;
		public bool bCompileAudioMixer => Inner.bCompileAudioMixer;
		public bool bCompileLandscape => Inner.bCompileLandscape;
		public bool bCompileTypedElements => Inner.bCompileTypedElements;
		public bool bCompilePhysicsSimulation => Inner.bCompilePhysicsSimulation;
		public bool bCompileChaosCollision => Inner.bCompileChaosCollision;
		public bool bCompileLensFlare => Inner.bCompileLensFlare;
		public bool bCompileMotionBlur => Inner.bCompileMotionBlur;
		public bool bCompileDepthOfField => Inner.bCompileDepthOfField;
		public bool bCompileVolumetricClouds => Inner.bCompileVolumetricClouds;
		public bool bCompileVolumetricFog => Inner.bCompileVolumetricFog;
		public bool bCompileSkyAtmosphere => Inner.bCompileSkyAtmosphere;
		public bool bCompilePlanarReflections => Inner.bCompilePlanarReflections;
		public bool bCompileSSR => Inner.bCompileSSR;
#pragma warning restore CS1591
	}
}
