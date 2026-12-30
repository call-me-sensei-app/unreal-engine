// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// UAT for Wasm. Stages the game's .js and .wasm and the page template, cooks for the "Wasm" target platform, paks and
// IoStore with the packaging settings' compression (Oodle by default; the web decodes Oodle) and writes wasm-manifest.json:
// every staged data file the page mounts read-only through WasmFS's fetch backend (WasmStartup.cpp). -run serves the stage
// with Build/Tools/web/serve.py and opens it in a browser (RunClient), -package adds serve.py launchers to the archive, and
// -deploy plans an upload with Build/Tools/deploy/deploy.py (-WasmHost=).

using System;
using System.Buffers;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using AutomationTool;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildTool;

public class WasmPlatform : Platform
{
	public WasmPlatform() : base(UnrealTargetPlatform.Wasm)
	{
	}

	public override bool IsSupported { get { return true; } }

	public override string GetCookPlatform(bool bDedicatedServer, bool bIsClientOnly)
	{
		return "Wasm";
	}

	public override string GetEditorCookPlatform()
	{
		return "Wasm";
	}

	public override bool DeployLowerCaseFilenames(StagedFileType FileType)
	{
		return false;
	}

	public override PakType RequiresPak(ProjectParams Params)
	{
		return PakType.Always;
	}

	/// <summary>Measured (Shipping, 50 Mbit/s, 6 runs each): raw containers with
	/// Brotli siblings reach READY 0.78 s sooner than Zlib and fetch 11.5 MB less, for +52 MB of browser cache (no block decode
	/// on the main path). That held while the web had only Zlib; since Oodle Data was built for the web the packaging settings' Oodle format is the
	/// default (below), and [/Script/WasmTargetPlatform.WasmTargetSettings] bCompressContainers=False stages them
	/// uncompressed (as -ForceUncompressed)</summary>
	/// <summary>Whether CheckContentOnlyProject ran in this process (PlatformSetupParams, else PreBuildAgenda)</summary>
	static bool bCheckedContentOnlyProject = false;

	/// <summary>The receipt of the engine's UnrealGame for Wasm: Engine/Binaries/Wasm/UnrealGame.target for Development,
	/// UnrealGame-Wasm-(Configuration).target for the others (TargetReceipt.GetDefaultPath)</summary>
	static FileReference EngineGameReceipt(UnrealTargetConfiguration Configuration)
	{
		return TargetReceipt.GetDefaultPath(UnrealBuildBase.Unreal.EngineDirectory, "UnrealGame", UnrealTargetPlatform.Wasm, Configuration, null);
	}

	/// <summary>A project with no code of its own runs the engine's UnrealGame, as on other platforms, or, when UBT gives it a
	/// temporary target (NativeProjects.IsHybridContentOnlyProject: a code plugin enabled or disabled against the engine's
	/// defaults, encryption or signing, non-default build settings; that is what sets IsCodeBasedProject for it), builds that.
	/// The web platform needs the emsdk to build and cook, content-only projects included: a run that builds or cooks without
	/// it stops here with the reason, instead of failing later in the build or the cook. When nothing builds UnrealGame here (an
	/// installed engine, -skipbuild or -skipbuildclient) and the stage needs it, a configuration without a receipt stops with the reason</summary>
	static void CheckContentOnlyProject(ProjectParams ProjParams)
	{
		bCheckedContentOnlyProject = true;
		if (ProjParams.RawProjectPath == null || ProjectHasCode(ProjParams.RawProjectPath))
		{
			return;
		}
		string ProjectName = ProjParams.RawProjectPath.GetFileNameWithoutExtension();
		bool bInstalled = UnrealBuildBase.Unreal.IsEngineInstalled();
		// As BuildProjectCommand: it builds no client for a content-only project on an installed engine. (-skipcook sets Cook too:
		// it reuses the cooked data)
		bool bBuildsClient = ProjParams.Build && ProjParams.HasClientCookedTargets && !ProjParams.SkipBuildClient && !ProjParams.NoClient && !(bInstalled && !ProjParams.IsCodeBasedProject);
		if ((bBuildsClient || (ProjParams.Cook && !ProjParams.SkipCook)) && !PlatformExports.IsPlatformAvailable(UnrealTargetPlatform.Wasm))
		{
			string Reason = null;
			if (ProjParams.IsCodeBasedProject)
			{
				NativeProjects.IsHybridContentOnlyProject(ProjParams.RawProjectPath, out Reason, Log.Logger);
			}
			throw new AutomationException(UnrealBuildBase.ExitCode.Error_SDKNotFound, "Wasm: {0} Building and cooking for the web needs emscripten (emsdk), content-only projects included, and it is not installed: set it up (Engine/Platforms/Wasm/Docs/GettingStarted.md).",
				Reason ?? $"{ProjectName} is a content-only project.")
				{ OutputFormat = AutomationExceptionOutputFormat.MinimalError };
		}
		if (ProjParams.IsCodeBasedProject)
		{
			return;
		}
		// BuildCookRun hands -EnablePlugins to the build and the cook only: a prebuilt UnrealGame that is not rebuilt here lacks
		// the plugins' code
		if (!bBuildsClient && Environment.GetCommandLineArgs().Any(x => x.StartsWith("-EnablePlugins=", StringComparison.OrdinalIgnoreCase)))
		{
			throw new AutomationException(UnrealBuildBase.ExitCode.Error_CodeUnsupported, "Wasm: {0} is a content-only project, and -EnablePlugins cannot add plugins to the engine's prebuilt UnrealGame, which this run does not build. Enable them in the .uproject instead (UnrealBuildTool then builds the project a temporary target).",
				ProjectName)
				{ OutputFormat = AutomationExceptionOutputFormat.MinimalError };
		}
		// (only a run that stages the client reads the receipt: -skipstage -package packages the stage already there, and -noclient
		// stages no client)
		if ((bInstalled || !bBuildsClient) && ProjParams.Stage && !ProjParams.SkipStage && !ProjParams.NoClient)
		{
			foreach (UnrealTargetConfiguration Configuration in ProjParams.ClientConfigsToBuild)
			{
				FileReference Receipt = EngineGameReceipt(Configuration);
				if (!FileReference.Exists(Receipt))
				{
					throw new AutomationException(UnrealBuildBase.ExitCode.Error_CodeUnsupported, "Wasm: {0} is a content-only project, and {1} is missing (UnrealGame Wasm {2}). {3}",
						ProjectName, Receipt, Configuration, bInstalled ? ContentOnlyProjectMessage : "Build it first (-build), or use an engine that includes it.")
						{ OutputFormat = AutomationExceptionOutputFormat.MinimalError };
				}
			}
		}
		Logger.LogInformation("Wasm: {Project} is a content-only project: it runs {Engine} UnrealGame", ProjectName, bInstalled ? "this engine's prebuilt" : "the engine's");
	}

	/// <summary>The game's script (.js) in a Wasm game receipt: the executable em++ links, the .wasm beside it. Null for a receipt
	/// that lists no game code, such as the partial receipt UnrealBuildTool writes at the target's receipt path when the build
	/// stops before it compiles (UEBuildTarget.PrepareAndWritePartialReceipt: a Target.cs setting that fails the shared
	/// build-environment validation)</summary>
	static BuildProduct GetGameScript(TargetReceipt Receipt)
	{
		return Receipt.BuildProducts.FirstOrDefault(x => x.Type == BuildProductType.Executable && x.Path.HasExtension(".js"));
	}

	/// <summary>BuildProjectCommand calls this for each platform in its client and server lists, a Wasm client included when -server
	/// picks another platform's dedicated server (PlatformSetupParams then runs for the server's platform only, so the check runs
	/// here too). Only an agenda that builds a Wasm target is checked</summary>
	public override void PreBuildAgenda(UnrealBuild Build, UnrealBuild.BuildAgenda Agenda, ProjectParams Params)
	{
		base.PreBuildAgenda(Build, Agenda, Params);
		if (Agenda != null && Agenda.Targets.Any(x => x.Platform == TargetPlatformType) && !bCheckedContentOnlyProject)
		{
			CheckContentOnlyProject(Params);
		}
	}

	public override void PlatformSetupParams(ref ProjectParams ProjParams)
	{
		base.PlatformSetupParams(ref ProjParams);
		// BuildCookRun calls this before it builds or cooks
		CheckContentOnlyProject(ProjParams);
		// ProjectParams declares ForceCompressed but nothing parses -ForceCompressed (the stage
		// stayed uncompressed): read it here, so the switch the log and BaseWasmGame.ini name works
		if (!ProjParams.ForceCompressed && Environment.GetCommandLineArgs().Any(x => x.Equals("-ForceCompressed", StringComparison.OrdinalIgnoreCase)))
		{
			ProjParams.ForceCompressed = true;
			Logger.LogInformation("Wasm: -ForceCompressed: containers staged compressed");
		}
		if (ProjParams.RawProjectPath != null && !bWarnedHtml5Settings)
		{
			bWarnedHtml5Settings = true;
			WarnHtml5Settings(ProjParams.RawProjectPath.Directory);
		}
		if (ProjParams.ForceCompressed || ProjParams.RawProjectPath == null)
		{
			return;
		}
		ConfigHierarchy Config = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, DirectoryReference.FromFile(ProjParams.RawProjectPath), TargetPlatformType);
		// Measured (a third-person template game, Development, cloud L4 hosts, 6 runs each): with Oodle
		// in wasm, Oodle containers reach READY 1.9 % sooner at 50 Mbit/s and 4.8 % at 300 Mbit/s than raw + Brotli and halve
		// the cache, so they are the default; bCompressContainers=False stages them uncompressed
		bool bCompress = !Config.GetBool("/Script/WasmTargetPlatform.WasmTargetSettings", "bCompressContainers", out bool Value) || Value;
		if (!bCompress && !ProjParams.ForceUncompressed)
		{
			ProjParams.ForceUncompressed = true;
			Logger.LogInformation("Wasm: containers staged uncompressed (bCompressContainers=False; the default is Oodle)");
		}
	}

	/// <summary>Why a content-only (Blueprint-only) project cannot be packaged for the web with an installed engine that has no
	/// prebuilt UnrealGame for it</summary>
	const string ContentOnlyProjectMessage = "A content-only (Blueprint-only) project runs the engine's prebuilt UnrealGame for the web (Engine/Binaries/Wasm), which this engine does not have. Use an engine build that includes it, or add a C++ class to the project (Tools > New C++ Class).";

	/// <summary>Whether the project has code of its own: a module in the .uproject, or a C++ file below Source (as the editor's
	/// GameProjectUtils::ProjectHasCodeFiles, or a module). Not ProjectParams.IsCodeBasedProject: that is also true for a
	/// content-only project UAT gives a temporary target (for its plugins or build settings), which still has no code</summary>
	static bool ProjectHasCode(FileReference ProjectFile)
	{
		ProjectDescriptor Project = ProjectDescriptor.FromFile(ProjectFile);
		if (Project.Modules != null && Project.Modules.Length > 0)
		{
			return true;
		}
		DirectoryReference SourceDir = DirectoryReference.Combine(ProjectFile.Directory, "Source");
		// folders whose name starts with '.' (.history, .vs) are skipped, as the editor's scan skips them
		return DirectoryReference.Exists(SourceDir) && DirectoryReference.EnumerateFiles(SourceDir, "*", SearchOption.AllDirectories)
			.Where(x => !x.MakeRelativeTo(SourceDir).Split('/', Path.DirectorySeparatorChar).Any(Part => Part.StartsWith(".")))
			.Any(x => x.HasExtension(".cpp") || x.HasExtension(".h"));
	}

	static bool bWarnedHtml5Settings = false;

	/// <summary>Settings left from the HTML5 platform are not read (no config remap): warn, naming each one and the section that replaces it</summary>
	static void WarnHtml5Settings(DirectoryReference ProjectDir)
	{
		const string WasmSection = "[/Script/WasmTargetPlatform.WasmTargetSettings]";
		DirectoryReference[] Html5Dirs = { DirectoryReference.Combine(ProjectDir, "Config", "HTML5"), DirectoryReference.Combine(ProjectDir, "Platforms", "HTML5", "Config") };
		foreach (DirectoryReference Dir in Html5Dirs.Where(x => DirectoryReference.Exists(x)))
		{
			Logger.LogWarning("Wasm: {Dir} is no longer read (HTML5 is now Wasm): move its settings to Platforms/Wasm/Config/Wasm*.ini, the web settings to {Section}", Dir.MakeRelativeTo(ProjectDir), WasmSection);
		}
		DirectoryReference[] ConfigDirs = { DirectoryReference.Combine(ProjectDir, "Config"), DirectoryReference.Combine(ProjectDir, "Platforms", "HTML5", "Config"), DirectoryReference.Combine(ProjectDir, "Platforms", "Wasm", "Config") };
		foreach (FileReference Ini in ConfigDirs.Where(x => DirectoryReference.Exists(x)).SelectMany(x => DirectoryReference.EnumerateFiles(x, "*.ini", SearchOption.AllDirectories)))
		{
			// [/Script/HTML5TargetPlatform.HTML5TargetSettings], or UE4's [/Script/HTML5PlatformEditor.HTML5TargetSettings]
			string Html5Section = File.ReadLines(Ini.FullName).Select(x => x.Trim())
				.FirstOrDefault(x => x.StartsWith("[/Script/", StringComparison.OrdinalIgnoreCase) && x.EndsWith(".HTML5TargetSettings]", StringComparison.OrdinalIgnoreCase));
			if (Html5Section != null)
			{
				Logger.LogWarning("Wasm: {Ini} has {OldSection}, which is no longer read (its settings, such as bTargetDesktopTier, keep their defaults): move its keys to {Section}", Ini.MakeRelativeTo(ProjectDir), Html5Section, WasmSection);
			}
		}
	}

	// No forced compression format. The web decodes Oodle (Build/ThirdParty/OodleData), so the packaging settings
	// decide, as on other platforms (BaseGame.ini's Oodle format when containers are compressed)

	// (A 17.2 MB padding share in one container:) no compression-block alignment in the web's
	// containers. The 64 KiB default pads every block that would cross a boundary, which only helps a disk read; the browser
	// reads ranges (49.33 -> 45.18 MB on one test stage)
	public override string GetPlatformIoStoreCommandLine(ProjectParams Params, DeploymentContext SC)
	{
		return " -iostorepatchpaddingalign=0" + ScriptObjectsEmptyArgument(SC) + ShaderHotListArguments(Params, SC);
	}

	/// <summary>The project's shader hot list folder (ShaderHotListDirectory, default Build/Wasm/ShaderHotLists)</summary>
	static DirectoryReference ShaderHotListFolder(PageSettings Settings, DeploymentContext SC)
	{
		string Folder = Settings.Get("ShaderHotListDirectory");
		return String.IsNullOrWhiteSpace(Folder) ? DirectoryReference.Combine(SC.ProjectRoot, "Build", "Wasm", "ShaderHotLists")
			: (Path.IsPathRooted(Folder) ? new DirectoryReference(Folder) : DirectoryReference.Combine(SC.ProjectRoot, Folder));
	}

	/// <summary>The shader formats with a hot list (ShaderHotList-(format).txt: SF_WEBGPU_ES3_1-SP_WEBGPU_ES3_1), in name order</summary>
	static List<string> ShaderHotListFormats(DirectoryReference Lists)
	{
		return !DirectoryReference.Exists(Lists) ? [] : DirectoryReference.EnumerateFiles(Lists, "ShaderHotList-*.txt").OrderBy(x => x.FullName, StringComparer.Ordinal)
			.Select(x => x.GetFileNameWithoutExtension().Substring("ShaderHotList-".Length)).ToList();
	}

	/// <summary>The project's ShaderColdContainers entries: format -> container</summary>
	static Dictionary<string, string> ProjectColdContainers(PageSettings Settings, bool bWarn)
	{
		Dictionary<string, string> ColdContainers = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
		foreach (string Entry in Settings.GetArray("ShaderColdContainers"))
		{
			int Colon = Entry.LastIndexOf(':');
			if (Colon > 0 && Colon < Entry.Length - 1)
			{
				ColdContainers[Entry.Substring(0, Colon).Trim()] = Entry.Substring(Colon + 1).Trim();
			}
			else if (bWarn)
			{
				Logger.LogWarning("Wasm: ShaderColdContainers entry '{Entry}' is not <format>-<platform>:<container>; ignored", Entry);
			}
		}
		return ColdContainers;
	}

	/// <summary>Whether a container spec names a chunk (IoStore matches a spec as its name or its name up to a '-': pakchunk97 or
	/// pakchunk97-Wasm)</summary>
	static bool NamesChunk(string Container, string Chunk)
	{
		return Chunk != null && (String.Equals(Container, Chunk, StringComparison.OrdinalIgnoreCase) || Container.StartsWith(Chunk + "-", StringComparison.OrdinalIgnoreCase));
	}

	/// <summary>Shader hot lists: the project's ShaderHotListDirectory (default Build/Wasm/ShaderHotLists) may hold a
	/// ShaderHotList-&lt;format&gt;-&lt;platform&gt;.txt per shader format (for example ShaderHotList-SF_WEBGPU_ES3_1-SP_WEBGPU_ES3_1.txt:
	/// one 16-digit hex shader hash per line, the shaders the game's pipelines use, as a pipeline prewarm list names them). For
	/// each list IoStore groups that format's library shaders listed apart from unlisted (-ShaderHotList), so the reads of a
	/// start-up touch only the listed groups, and writes the code of the never-listed groups to a container of its own
	/// (-ShaderColdContainer) the page loads after start-up: in a chunked build a mobile tier's format uses its tier's cold shader
	/// container ([WasmForwardTierCold], [WasmDeferredTierCold]; ReadContainerLayout decides it, bDisabled=true there keeps the groups
	/// in the tier container), and a ShaderColdContainers entry "&lt;format&gt;-&lt;platform&gt;:&lt;container&gt;" names another
	/// container (for any other format the only way). No list: the engine's grouping, as before. Only libraries inside the
	/// containers are affected (the desktop tier's are staged loose)</summary>
	static string ShaderHotListArguments(ProjectParams Params, DeploymentContext SC)
	{
		PageSettings Settings = PageSettings.Read(Params, SC);
		DirectoryReference Lists = ShaderHotListFolder(Settings, SC);
		if (!DirectoryReference.Exists(Lists))
		{
			return "";
		}
		Dictionary<string, string> ColdContainers = ProjectColdContainers(Settings, true);
		// A format's shader code must sit in a container mounted whenever that format runs: in a chunked build with the tier
		// containers on, a project's entry may not name a tier container or a tier's cold container (mounted only on that tier,
		// below its Content/TierPaks folder). A later chunk in Content/Paks is mounted by every tier and loads after ready on each
		ContainerLayout Layout = IsChunkedBuild(Params, SC) ? ReadContainerLayout(Params, SC) : null;
		StringBuilder Arguments = new StringBuilder();
		foreach (FileReference ListFile in DirectoryReference.EnumerateFiles(Lists, "ShaderHotList-*.txt").OrderBy(x => x.FullName, StringComparer.Ordinal))
		{
			string Format = ListFile.GetFileNameWithoutExtension().Substring("ShaderHotList-".Length);
			Arguments.Append($" -ShaderHotList=\"{Format}:{ListFile.FullName.Replace('\\', '/')}\"");
			string FormatTier = TierOfFormat(Format);
			// a mobile tier format with its tier's cold container in use (ReadContainerLayout decides it: no project entry naming
			// another chunk): its never-listed groups go there
			string TierCold = FormatTier != null && Layout != null ? Layout.ColdChunks.GetValueOrDefault(FormatTier) : null;
			if (TierCold != null)
			{
				ColdContainers[Format] = TierCold;
			}
			if (ColdContainers.TryGetValue(Format, out string Container))
			{
				// never a chunk only another tier mounts: for a mobile format the other tier's container and cold container, for any
				// other format (the desktop tier's SF_WEBGPU_SM5) every tier's
				IEnumerable<string> Reserved = Layout == null ? [] : TierContainerSections.Select(x => x.Tier).Where(x => x != FormatTier)
					.SelectMany(x => new[] { Layout.TierChunk(x), Layout.ColdChunks.GetValueOrDefault(x) });
				if (Reserved.Any(x => NamesChunk(Container, x)))
				{
					throw new AutomationException("Wasm: ShaderColdContainers puts {0}'s never-listed shader groups in {1}, another mobile tier's shader container or cold shader container (BaseWasmPakFileRules.ini), which a start of this format never mounts. Name a later chunk in Content/Paks, or remove the entry",
						Format, Container);
				}
				if (FormatTier != null && Layout != null && Layout.ColdChunks.Count > 0 && !NamesChunk(Container, Layout.TierChunk(FormatTier)) && !NamesChunk(Container, TierCold))
				{
					Logger.LogWarning("Wasm: ShaderColdContainers puts {Format}'s never-listed groups in {Container}, a later chunk every tier loads after ready; leave the entry out to use the {Tier} tier's own cold shader container ([WasmForwardTierCold], [WasmDeferredTierCold])", Format, Container, FormatTier);
				}
				Arguments.Append($" -ShaderColdContainer={Format}:{Container}");
			}
			Logger.LogInformation("Wasm: shader hot list {Name} for {Format}{Cold}", ListFile.GetFileName(), Format, Container != null ? ", never-listed groups to " + Container : "");
		}
		return Arguments.ToString();
	}

	// The content of plugins a project names in its Wasm game config ([Wasm.Cook] +NeverCookPluginContent=<plugin>) is not
	// cooked for the web: a plugin the Wasm game target leaves out (DisablePlugins, as in LyraGame_Wasm.Target.cs) still has its
	// content cooked (the cooker filters plugin content by the .uplugin's SupportedTargetPlatforms only), and content that
	// imports the plugin's modules fails the cook ("imports type ... in a module not enabled for the target platform"). The
	// folders go to the cooker in a -NeverCookListFile (one per line, so paths with spaces or '+' work). -NeverCookListFile
	// applies to every platform in the cook, so it is only passed when Wasm is the cook's only platform, and not from an
	// installed engine, whose game targets build every plugin
	public override string GetCookExtraCommandLine(ProjectParams Params)
	{
		if (Params.RawProjectPath == null || !FileReference.Exists(Params.RawProjectPath))
		{
			return "";
		}
		ConfigHierarchy GameConfig = ConfigCache.ReadHierarchy(ConfigHierarchyType.Game, Params.RawProjectPath.Directory, UnrealTargetPlatform.Wasm);
		if (!GameConfig.GetArray("Wasm.Cook", "NeverCookPluginContent", out List<string> Names) || Names.Count == 0)
		{
			return "";
		}
		if (Params.ClientTargetPlatforms.Any(x => x.Type != UnrealTargetPlatform.Wasm) || (Params.DedicatedServer && Params.ServerTargetPlatforms.Any(x => x.Type != UnrealTargetPlatform.Wasm)))
		{
			Logger.LogWarning("Wasm: the cook has other platforms too, so the content of the {Count} plugins in [Wasm.Cook] NeverCookPluginContent is cooked", Names.Count);
			return "";
		}
		// An installed engine builds game targets in the shared environment, where DisablePlugins doesn't apply: the plugins are
		// built into the game, so their content is cooked with them
		if (UnrealBuildBase.Unreal.IsEngineInstalled())
		{
			Logger.LogInformation("Wasm: installed engine, so the content of the {Count} plugins in [Wasm.Cook] NeverCookPluginContent is cooked (the game builds them)", Names.Count);
			return "";
		}
		HashSet<string> Wanted = new(Names.Select(x => x.Trim()).Where(x => x.Length > 0), StringComparer.OrdinalIgnoreCase);
		ProjectDescriptor Project = ProjectDescriptor.FromFile(Params.RawProjectPath);
		// Every plugin with a listed name, in case a project plugin and an engine plugin share it
		List<DirectoryReference> Folders = [];
		HashSet<string> Found = new(StringComparer.OrdinalIgnoreCase);
		foreach (PluginInfo Plugin in UnrealBuildTool.Plugins.ReadAvailablePlugins(UnrealBuildBase.Unreal.EngineDirectory, Params.RawProjectPath.Directory, Project.AdditionalPluginDirectories))
		{
			DirectoryReference ContentDir = DirectoryReference.Combine(Plugin.Directory, "Content");
			if (Wanted.Contains(Plugin.Name) && DirectoryReference.Exists(ContentDir))
			{
				Folders.Add(ContentDir);
				Found.Add(Plugin.Name);
			}
		}
		foreach (string Missing in Wanted.Where(x => !Found.Contains(x)).OrderBy(x => x))
		{
			Logger.LogInformation("Wasm: [Wasm.Cook] NeverCookPluginContent names {Plugin}, which has no content folder", Missing);
		}
		if (Folders.Count == 0)
		{
			return "";
		}
		// The cooker reads the list's lines up to a '#' (a comment: CookCommandlet.cpp -NeverCookListFile), so a folder with '#' in
		// its path would be cut short and dropped without a word, and the cook then fails on that plugin's content with an error
		// that does not name the cause
		DirectoryReference Hashed = Folders.FirstOrDefault(x => x.FullName.Contains('#'));
		if (Hashed != null)
		{
			throw new AutomationException("Wasm: [Wasm.Cook] NeverCookPluginContent: the plugin content folder {0} has '#' in its path, which the cooker's never-cook list reads as a comment. Move the project or engine to a path without '#'", Hashed);
		}
		// One file per UAT process: two cooks of one project at once must not rewrite each other's list
		FileReference ListFile = FileReference.Combine(Params.RawProjectPath.Directory, "Intermediate", "Wasm", $"NeverCookPluginContent-{Environment.ProcessId}.txt");
		DirectoryReference.CreateDirectory(ListFile.Directory);
		FileReference.WriteAllLines(ListFile, Folders.Select(x => x.FullName));
		Logger.LogInformation("Wasm: not cooking the content of {Count} plugins ([Wasm.Cook] NeverCookPluginContent): {Names}", Found.Count, String.Join(", ", Found.OrderBy(x => x)));
		return $" -NeverCookListFile=\"{ListFile.FullName}\"";
	}

	// (1.151 MB of global.ucas on the wire:) a Shipping stage gets an empty script-object table
	// (-ScriptObjectsEmpty, IoStoreUtilities.cpp). The runtime reads the table only for script import debugging
	// (AsyncLoading2.cpp, ALT2_ENABLE_SCRIPT_IMPORTS_DEBUGGING, off in Shipping) and checks only that the chunk exists.
	// Development and Test stages keep the table, as does a stage that mixes configurations.
	static string ScriptObjectsEmptyArgument(DeploymentContext SC)
	{
		bool bAllShipping = SC.StageTargets.Count > 0 && SC.StageTargets.All(x => x.Receipt.Configuration == UnrealTargetConfiguration.Shipping);
		if (bAllShipping)
		{
			Logger.LogInformation("Wasm: Shipping stage: the script-object table is written empty");
		}
		return bAllShipping ? " -ScriptObjectsEmpty" : "";
	}

	/// <summary>Whether the module's memory (imported or defined) is 32-bit, from the import or memory section; null when
	/// the file does not say (no memory before the code section, or an unexpected import kind)</summary>
	static bool? IsMemory32(FileReference Wasm)
	{
		using FileStream Stream = FileReference.Open(Wasm, FileMode.Open, FileAccess.Read, FileShare.Read);
		using BinaryReader Reader = new BinaryReader(Stream);
		ulong Leb()
		{
			ulong Value = 0;
			for (int Shift = 0; ; Shift += 7)
			{
				byte Byte = Reader.ReadByte();
				Value |= (ulong)(Byte & 0x7f) << Shift;
				if (Byte < 0x80)
				{
					return Value;
				}
			}
		}
		void Skip(ulong Count) => Stream.Seek((long)Count, SeekOrigin.Current);
		// limits flag 0x04: 64-bit addresses
		bool Is32(byte Flags) => (Flags & 0x04) == 0;
		Skip(8); // magic and version
		while (Stream.Position < Stream.Length)
		{
			byte Id = Reader.ReadByte();
			ulong Size = Leb();
			if (Id == 2)
			{
				for (ulong Count = Leb(); Count > 0; Count--)
				{
					Skip(Leb()); // module name
					Skip(Leb()); // field name
					byte Kind = Reader.ReadByte();
					switch (Kind)
					{
						case 0: Leb(); break;                                                         // function: type index
						case 1: Reader.ReadByte(); byte TableFlags = Reader.ReadByte(); Leb(); if ((TableFlags & 1) != 0) { Leb(); } break;
						case 2: return Is32(Reader.ReadByte());                                     // memory
						case 3: Skip(2); break;                                                       // global: type, mutability
						case 4: Reader.ReadByte(); Leb(); break;                                      // tag
						default: return null;
					}
				}
			}
			else if (Id == 5)
			{
				return Leb() > 0 ? Is32(Reader.ReadByte()) : (bool?)null;
			}
			else if (Id >= 10 && Id != 12)
			{
				return null; // code and data come after every memory declaration
			}
			else
			{
				Skip(Size);
			}
		}
		return null;
	}

	/// <summary>The page's file lists that Package writes, wasm-cache.json first: Package writes it last, so it marks a stage
	/// Package finished after the last change to it</summary>
	static readonly string[] PageLists = ["wasm-cache.json", "wasm-cache.json.br", "wasm-manifest.json", "wasm-manifest.json.br"];

	/// <summary>Deletes the page's file lists, wasm-cache.json first, before anything changes the stage they describe</summary>
	/// <param name="StageDirectory">The staged Wasm folder</param>
	static void DeletePageLists(DirectoryReference StageDirectory)
	{
		if (!DirectoryReference.Exists(StageDirectory))
		{
			return;   // a first stage: nothing to delete
		}
		foreach (string List in PageLists)
		{
			FileUtils.ForceDeleteFile(FileReference.Combine(StageDirectory, List));
		}
	}

	/// <summary>Whether the stage has its file lists, the check of the run step, -archive and -deploy. Every stage command
	/// deletes all four first (PreStage), since a restage into a kept stage would leave them out of date, and so does
	/// Package; prewarm_pack.py install (Build/Tools/web) deletes wasm-cache.json first. All of them write wasm-cache.json
	/// last, so a stage that one of them left half changed has no wasm-cache.json</summary>
	/// <param name="StageDirectory">The staged Wasm folder</param>
	/// <returns>True when wasm-cache.json and wasm-manifest.json are both there</returns>
	static bool HasPageLists(DirectoryReference StageDirectory)
	{
		return FileReference.Exists(FileReference.Combine(StageDirectory, "wasm-cache.json"))
			&& FileReference.Exists(FileReference.Combine(StageDirectory, "wasm-manifest.json"));
	}

	/// <summary>Refuses a command for which UAT names no stage folder: -skippak with neither -stage, -skipstage nor
	/// -stagingdirectory leaves the deployment context without one</summary>
	/// <param name="SC">The stage's deployment context</param>
	/// <param name="Step">The step, for the message</param>
	static void RequireStageFolder(DeploymentContext SC, string Step)
	{
		if (SC.StageDirectory == null)
		{
			throw new AutomationException("Wasm: {0}: this command names no stage folder: add -skipstage (with -skippak, the stage is used as it was packaged) or -stage", Step);
		}
	}

	/// <summary>Refuses a folder that was never staged (no index.html): the steps that package it or hand it on need a staged
	/// page</summary>
	/// <param name="SC">The stage's deployment context</param>
	/// <param name="Step">The step, for the message</param>
	static void RequireStagedPage(DeploymentContext SC, string Step)
	{
		RequireStageFolder(SC, Step);
		if (!FileReference.Exists(FileReference.Combine(SC.StageDirectory, "index.html")))
		{
			// -skipstage and -prestaged imply -stage, so -stage is named; -archive and -deploy need the lists too, so -package
			throw new AutomationException("Wasm: {0}: {1} is not a staged page (no index.html): stage and package it: add -stage and -package, and drop -skipstage, -skippak and -prestaged", Step, SC.StageDirectory);
		}
	}

	/// <summary>Refuses a step that hands the stage on (-archive, -deploy) when it has no file lists: packaging stays UAT's
	/// Package step</summary>
	/// <param name="Params">The command's parameters</param>
	/// <param name="SC">The stage's deployment context</param>
	/// <param name="Step">The step, for the message</param>
	static void RequirePageLists(ProjectParams Params, DeploymentContext SC, string Step)
	{
		RequireStagedPage(SC, Step);
		if (!HasPageLists(SC.StageDirectory))
		{
			// PackageCommand runs the Package step for -package, and for -deploy after a stage step (RequiresPackageToDeploy)
			// without -skipstage; -skippackage stops both
			throw new AutomationException("Wasm: {0}: {1} has no file lists: it changed after its last package (a stage command, or a package or prewarm_pack.py install that stopped part way), or was never packaged: {2}",
				Step, SC.StageDirectory, Params.SkipPackage ? "remove -skippackage from this command and add -package" : "add -package to this command");
		}
	}

	/// <summary>The byte of a lock file that its holder locks on Windows, far past the end of any file at that path, so that the
	/// lock (Windows enforces it on reads) never keeps a program from reading what such a file holds
	/// (Build/Tools/web/stage_lock.py OFFSET: keep the two in step; selftest/update_stage_selftest.py compares them)</summary>
	const long StageLockByte = 1L << 30;

	/// <summary>The errors that mean another process holds a lock: Windows ERROR_LOCK_VIOLATION (an IOException's HResult, low
	/// word), and EWOULDBLOCK, the errno .NET puts in the HResult on Linux and macOS</summary>
	const int ErrorLockViolation = 33, EWouldBlockLinux = 11, EWouldBlockMac = 35;

	/// <summary>How long a step waits for a lock that another process holds before it is refused, and how often it tries in that
	/// time: Windows may let a process that just ended keep its locks a moment longer (LockFileEx), so only a holder that is still
	/// there refuses (Build/Tools/web/stage_lock.py WAIT_S and WAIT_STEP_S: keep them in step)</summary>
	const int StageLockWaitMs = 3000, StageLockWaitStepMs = 100;

	/// <summary>How the lock bookkeeping compares the paths of folders and lock files: as file systems do by default, with case
	/// on Linux and without it on Windows and macOS. A stated limit: one folder named two other ways in one process (a subst
	/// drive, a linked parent folder) holds a second handle and refuses itself, and two folders that differ only in case on a
	/// case-sensitive Windows or macOS volume share one lock here</summary>
	static readonly StringComparison PathComparison = OperatingSystem.IsLinux() ? StringComparison.Ordinal : StringComparison.OrdinalIgnoreCase;

	/// <summary>The stage locks this process holds, by lock file path (HoldFolderLock, PathComparison): each is taken once and held
	/// until ReleaseStageLock or the end of the process, across commands too (an interactive Turnkey menu runs several)</summary>
	static readonly Dictionary<string, FileStream> FolderLocks = new(StringComparer.FromComparison(PathComparison));

	/// <summary>The lock file of a stage folder, (folder).lock beside it, by the folder's path as given (DirectoryReference, which
	/// expands Windows 8.3 short names, as stage_lock.py does). A stated limit: a link to a stage folder and the folder it leads
	/// to have locks of their own</summary>
	/// <param name="Folder">The stage folder</param>
	/// <returns>The lock file</returns>
	static FileReference LockFileOf(DirectoryReference Folder) => new FileReference($"{Folder.FullName.TrimEnd(PathSeparators)}.lock");

	/// <summary>This platform's path separators, as os.path.abspath in stage_lock.py sees them: on Linux and macOS a backslash is
	/// part of a name</summary>
	static readonly char[] PathSeparators = [Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar];

	/// <summary>Holds the stage's lock (HoldFolderLock) for a step that works on a staged page: every step but a stage command's
	/// stage step. A folder that is not a staged page (no index.html) and has no lock file is refused (RequireStagedPage) before a
	/// lock file is made beside it; one with a lock file may be a stage that another command is restaging, so its lock is tried
	/// first, and the folder is checked again under the lock</summary>
	/// <param name="SC">The stage's deployment context</param>
	/// <param name="Step">The step, for the messages</param>
	static void HoldStageLock(DeploymentContext SC, string Step)
	{
		RequireStageFolder(SC, Step);
		if (!FileReference.Exists(LockFileOf(SC.StageDirectory)))
		{
			RequireStagedPage(SC, Step);
		}
		HoldFolderLock(SC.StageDirectory, Step);
		RequireStagedPage(SC, Step);
	}

	/// <summary>Holds the lock of the command's stage folder, (folder).lock beside it, until ReleaseStageLock or the end of the
	/// process, as the web tools that change a stage hold it (Build/Tools/web/stage_lock.py): one UAT step or web tool works on
	/// a stage at a time. Windows: a lock on StageLockByte (FileStream.Lock) through the file opened to read, so any program can
	/// read or copy it while it is held; Linux and macOS: FileShare.None, which .NET takes as flock(LOCK_EX), through the file
	/// opened to write, or to read where this process cannot write it. The lock file is only opened (made if missing, never
	/// truncated), locked and closed, never read or written. The model, an acknowledged trade-off: the lock keeps cooperating UAT
	/// steps and web tools apart; a process that puts a link, a device or another file at the lock path is out of its scope.
	/// Only a holder refuses, one that still holds the lock after StageLockWaitMs: where no lock can be had (a folder at the root
	/// of its drive or share, a lock file that cannot be made or opened, a file system that cannot lock), the step logs it and goes
	/// on without it. A stated limit on Linux and
	/// macOS: .NET reports only a holder (EWOULDBLOCK) of the flock it takes, so where it takes none
	/// (DOTNET_SYSTEM_IO_DISABLEFILELOCKING) or the flock fails otherwise (a lock file open only to read on NFS), this call cannot
	/// tell and goes on as if it held the lock</summary>
	/// <param name="Folder">The stage folder</param>
	/// <param name="Step">The step, for the messages</param>
	static void HoldFolderLock(DirectoryReference Folder, string Step)
	{
		FileReference LockFile = LockFileOf(Folder);
		if (FolderLocks.ContainsKey(LockFile.FullName))
		{
			return;
		}
		if (String.Equals(Path.GetPathRoot(Folder.FullName)?.TrimEnd(PathSeparators), Folder.FullName.TrimEnd(PathSeparators), StringComparison.OrdinalIgnoreCase))
		{
			Logger.LogInformation("Wasm: {Step}: {Folder} is the root of its drive or share, with no folder beside it for a lock file: working on it without the lock", Step, Folder);
			return;
		}
		if (DirectoryReference.Exists(new DirectoryReference(LockFile.FullName)))
		{
			// no lock can be held through a folder (UAT's deployment context makes one there for an -archive folder at that
			// path), and a web tool on Linux or macOS would lock it: every step and tool refuses until it is removed
			throw new AutomationException("Wasm: {0}: {1}, the lock file of {2}, is a folder (an -archivedirectory named it?): remove it, then run this again",
				Step, LockFile, Folder);
		}
		FileAccess Access = OperatingSystem.IsWindows() ? FileAccess.Read : FileAccess.ReadWrite;
		FileShare Share = OperatingSystem.IsWindows() ? FileShare.ReadWrite : FileShare.None;
		long WaitEnd = Environment.TickCount64 + StageLockWaitMs;
		FileStream Stream = null;
		for (;;)
		{
			try
			{
				try
				{
					DirectoryReference.CreateDirectory(LockFile.Directory);
					Stream = new FileStream(LockFile.FullName, FileMode.OpenOrCreate, Access, Share);
				}
				catch (Exception Ex) when ((Ex is UnauthorizedAccessException || (Ex is IOException Io && !IsLockConflict(Io))) && FileReference.Exists(LockFile))
				{
					Stream = new FileStream(LockFile.FullName, FileMode.Open, FileAccess.Read, Share);   // a lock file this process cannot write
				}
				if (OperatingSystem.IsWindows())
				{
					Stream.Lock(StageLockByte, 1);
				}
				break;
			}
			catch (IOException Ex) when (IsLockConflict(Ex) && Environment.TickCount64 < WaitEnd)
			{
				Stream?.Dispose();
				Stream = null;
				Thread.Sleep(StageLockWaitStepMs);
			}
			catch (IOException Ex) when (IsLockConflict(Ex))
			{
				Stream?.Dispose();
				throw new AutomationException(Ex, "Wasm: {0}: another UAT command or web tool is working on {1}: {2} is held; wait for it to end, then run this again",
					Step, Folder, LockFile);
			}
			catch (Exception Ex) when (Ex is IOException || Ex is UnauthorizedAccessException)
			{
				Stream?.Dispose();
				Logger.LogInformation("Wasm: {Step}: {LockFile}, the lock of {Folder}, cannot be made, opened or locked ({Reason}): working on it without the lock",
					Step, LockFile, Folder, Ex.Message);
				return;
			}
			catch
			{
				Stream?.Dispose();
				throw;
			}
		}
		FolderLocks[LockFile.FullName] = Stream;
	}

	/// <summary>Whether opening or locking a lock file failed because another process holds the lock: Windows
	/// ERROR_LOCK_VIOLATION from FileStream.Lock, Linux and macOS EWOULDBLOCK from the flock of FileShare.None</summary>
	/// <param name="Ex">The exception</param>
	/// <returns>True for a lock that another process holds</returns>
	static bool IsLockConflict(IOException Ex) =>
		OperatingSystem.IsWindows() ? (Ex.HResult & 0xFFFF) == ErrorLockViolation : Ex.HResult == (OperatingSystem.IsMacOS() ? EWouldBlockMac : EWouldBlockLinux);

	/// <summary>Lets a folder's lock go (the run step, before it serves the stage: the stage's, and the one -archive took)</summary>
	/// <param name="StageDirectory">The staged Wasm folder, or the folder -archive copied it into</param>
	static void ReleaseStageLock(DirectoryReference StageDirectory)
	{
		if (FolderLocks.Remove(LockFileOf(StageDirectory).FullName, out FileStream Stream))
		{
			try
			{
				if (OperatingSystem.IsWindows())
				{
					Stream.Unlock(StageLockByte, 1);
				}
			}
			catch (IOException)
			{
				// closing the file lets the lock go too
			}
			finally
			{
				Stream.Dispose();
			}
		}
	}

	/// <summary>Holds the lock of the folder -archive copies the stage into, by the name the web tools give it (the output folder
	/// of the docs, a stage they work on too), from a command's first step on its stage (the stage step, Package, which puts the
	/// debug files and the launchers beside it, or -archive), and keeps it as the stage's. An -archive folder whose outputs
	/// overlap the stage's is refused first (RefuseArchiveOverlap)</summary>
	/// <param name="SC">The stage's deployment context</param>
	/// <param name="Step">The step, for the messages</param>
	static void HoldArchiveLock(DeploymentContext SC, string Step)
	{
		if (SC.ArchiveDirectory == null)
		{
			return;
		}
		RefuseArchiveOverlap(SC, Step);
		HoldFolderLock(SC.ArchiveDirectory, Step);
	}

	/// <summary>Refuses an -archive folder whose outputs overlap the stage's, one rule for all of them: the -archive folder or its
	/// -Debug folder at, inside or around the stage or the stage's -Debug folder (the stage is the site, which -archive's own
	/// files must not join; it would be copied onto or into itself; Package's refill of the -archive -Debug folder would delete
	/// the stage's files), or the -archive folder at or inside the stage's lock file (UAT's deployment context makes the -archive
	/// folder before this step, so a folder then stands where the lock file goes, and the message says to remove it). A stated
	/// limit: the folders are told apart by their paths (PathComparison), so two spellings of one folder (a link, a subst or
	/// mapped drive) are taken for two</summary>
	/// <param name="SC">The stage's deployment context</param>
	/// <param name="Step">The step, for the messages</param>
	static void RefuseArchiveOverlap(DeploymentContext SC, string Step)
	{
		DirectoryReference[] ArchiveOutputs = [SC.ArchiveDirectory, DebugFolderOf(SC.ArchiveDirectory)];
		DirectoryReference[] StageOutputs = [SC.StageDirectory, DebugFolderOf(SC.StageDirectory)];
		if (ArchiveOutputs.Any(Archive => StageOutputs.Any(Stage => IsAtOrInside(Archive, Stage) || IsAtOrInside(Stage, Archive))))
		{
			throw new AutomationException("Wasm: {0}: the -archive folder {1} is the stage {2} or one of the two is inside the other (or their -Debug folders overlap): the stage is the site, and -archive would copy it onto or into itself: name an -archivedirectory apart from the stage",
				Step, SC.ArchiveDirectory, SC.StageDirectory);
		}
		DirectoryReference StageLockPath = new DirectoryReference(LockFileOf(SC.StageDirectory).FullName);
		if (IsAtOrInside(SC.ArchiveDirectory, StageLockPath))
		{
			throw new AutomationException("Wasm: {0}: the -archive folder {1} is at or inside {2}, the stage's lock file: name an -archivedirectory apart from the stage, and remove the folder UAT made at {2}",
				Step, SC.ArchiveDirectory, StageLockPath);
		}
	}

	/// <summary>The folder beside a page folder that holds its debug files, (folder)-Debug (SplitDebugFiles, Package), by this
	/// platform's separators</summary>
	/// <param name="Folder">The page folder (the stage, or the folder -archive copies it into)</param>
	/// <returns>Its -Debug folder</returns>
	static DirectoryReference DebugFolderOf(DirectoryReference Folder) => new DirectoryReference($"{Folder.FullName.TrimEnd(PathSeparators)}-Debug");

	/// <summary>Whether a folder is another one or inside it (PathComparison, this platform's separator)</summary>
	/// <param name="Folder">The folder</param>
	/// <param name="Other">The other folder</param>
	/// <returns>True when Folder is Other or below it</returns>
	static bool IsAtOrInside(DirectoryReference Folder, DirectoryReference Other)
	{
		string Inner = Folder.FullName.TrimEnd(PathSeparators), Outer = Other.FullName.TrimEnd(PathSeparators);
		return String.Equals(Inner, Outer, PathComparison) || Inner.StartsWith(Outer + Path.DirectorySeparatorChar, PathComparison);
	}

	/// <summary>-archive copies the stage as it is, into a folder UAT does not empty, under the stage's lock and the lock of the
	/// folder it copies into: a stage without its file lists is refused (its archive would carry no lists, or an earlier
	/// archive's beside its new files), and a writer's leftover *.tmp is not archived (the lists and the deploy tool leave it
	/// out too)</summary>
	/// <param name="Params">The command's parameters</param>
	/// <param name="SC">The stage's deployment context</param>
	public override void GetFilesToArchive(ProjectParams Params, DeploymentContext SC)
	{
		HoldStageLock(SC, "-archive");
		RequirePageLists(Params, SC, "-archive");
		HoldArchiveLock(SC, "-archive");   // held through the copy (ApplyArchiveManifest, after this call)
		SC.ArchiveFiles(SC.StageDirectory.FullName);
		// ArchiveFiles' own walk keeps or skips links on Linux and macOS (DefaultSymlinkMode); an exclude list would search the
		// stage again with FindFiles, through them. *.tmp by the lists' rule (ordinal)
		foreach (string Leftover in SC.ArchivedFiles.Keys.Where(x => x.EndsWith(".tmp", StringComparison.Ordinal)).ToList())
		{
			SC.ArchivedFiles.Remove(Leftover);
		}
		RefuseForeignArchiveFolder(SC);
	}

	/// <summary>Refuses, before anything is copied, an -archive folder that holds files but no earlier archive of a web stage (no
	/// wasm-cache.json or wasm-manifest.json, the lists only a web stage writes; an index.html alone could be any site's):
	/// ProcessArchivedProject deletes what an earlier archive left there, and a folder of other files is not one to delete from
	/// (name an empty or new -archivedirectory)</summary>
	/// <param name="SC">The stage's deployment context</param>
	static void RefuseForeignArchiveFolder(DeploymentContext SC)
	{
		if (!DirectoryReference.Exists(SC.ArchiveDirectory)
			|| FileReference.Exists(FileReference.Combine(SC.ArchiveDirectory, "wasm-cache.json"))
			|| FileReference.Exists(FileReference.Combine(SC.ArchiveDirectory, "wasm-manifest.json")))
		{
			return;
		}
		FileReference First = DirectoryReference.EnumerateFiles(SC.ArchiveDirectory, "*", SearchOption.AllDirectories).FirstOrDefault();
		if (First != null)
		{
			throw new AutomationException("Wasm: -archive: {0} holds files but no archived web stage ({1}, no wasm-cache.json or wasm-manifest.json): an archive is the site and must hold this build only: name an empty or new -archivedirectory",
				SC.ArchiveDirectory, First.MakeRelativeTo(SC.ArchiveDirectory));
		}
	}

	/// <summary>After -archive's copy (ApplyArchiveManifest), under the stage's and the folder's locks: UAT never empties the folder
	/// it copies into, so the files of an earlier archive there that this one does not have (an earlier Development Game.js and
	/// .wasm beside a Shipping build, the paks of a removed chunk, an older .br) are deleted, and the folders they leave empty, so
	/// the archive is this build only (Build/Tools/deploy: deploy.py and check_stage.py refuse a folder with files its lists do
	/// not name). The launchers and serve.py beside the folder, and its -Debug folder, are not in it</summary>
	/// <param name="Params">The command's parameters</param>
	/// <param name="SC">The stage's deployment context</param>
	public override void ProcessArchivedProject(ProjectParams Params, DeploymentContext SC)
	{
		base.ProcessArchivedProject(Params, SC);
		if (SC.ArchiveDirectory == null || !DirectoryReference.Exists(SC.ArchiveDirectory) || SC.ArchivedFiles.Count == 0)
		{
			return;
		}
		HashSet<string> Archived = new HashSet<string>(SC.ArchivedFiles.Values.Select(x => FileReference.Combine(SC.ArchiveDirectory, x).FullName),
			OperatingSystem.IsLinux() ? StringComparer.Ordinal : StringComparer.OrdinalIgnoreCase);
		// links are neither followed nor deleted: a delete through a linked folder would reach outside the archive
		EnumerationOptions Walk = new EnumerationOptions { RecurseSubdirectories = true, AttributesToSkip = FileAttributes.ReparsePoint };
		int Deleted = 0;
		foreach (string File in Directory.EnumerateFiles(SC.ArchiveDirectory.FullName, "*", Walk).ToList())
		{
			FileReference Stale = new FileReference(File);
			if (!Archived.Contains(Stale.FullName))
			{
				Logger.LogInformation("Wasm: -archive: deleted {File}: an earlier archive's file this build does not have", Stale.MakeRelativeTo(SC.ArchiveDirectory));
				FileUtils.ForceDeleteFile(Stale);
				++Deleted;
			}
		}
		foreach (string Folder in Directory.EnumerateDirectories(SC.ArchiveDirectory.FullName, "*", Walk).OrderByDescending(x => x.Length).ToList())
		{
			if (!Directory.EnumerateFileSystemEntries(Folder).Any())
			{
				Directory.Delete(Folder);
			}
		}
		Logger.LogInformation("Wasm: -archive: {Count} files of an earlier archive deleted from {Archive}", Deleted, SC.ArchiveDirectory);
	}

	/// <summary>The command whose stage step deleted the page's file lists (PreStage). UAT keeps one platform instance and passes
	/// one ProjectParams through a command's stage, package and deploy steps</summary>
	ProjectParams StagedParams;

	/// <summary>Takes the stage's lock (HoldFolderLock) and deletes the page's file lists before a stage command writes
	/// into the stage, a kept one too (-NoCleanStage, where staging keeps each file's source time), so the next Package, or the
	/// run step when it finds them missing, writes them for what was staged</summary>
	/// <param name="Params">The command's parameters</param>
	/// <param name="SC">The stage's deployment context</param>
	public override void PreStage(ProjectParams Params, DeploymentContext SC)
	{
		base.PreStage(Params, SC);
		// -skipstage reuses the stage (its paks are made again): it must be a staged page, as for the other steps
		if (Params.SkipStage)
		{
			HoldStageLock(SC, "-stage");
		}
		else
		{
			HoldFolderLock(SC.StageDirectory, "-stage");
		}
		if (Params.Archive)
		{
			HoldArchiveLock(SC, "-stage");   // before the stage changes, so a refusal leaves the stage and that folder as they were
		}
		if (Params.SkipPak)
		{
			if (Params.HasIterateSharedCookedBuild && !Params.SkipStage)
			{
				// the shared build's staged paks would replace the kept ones, while its layout record is never copied in
				// (StageNoBookkeepingOfOtherBuilds), so the stage's record would describe paks it no longer has
				throw new AutomationException("Wasm: -skippak keeps the stage's paks and their layout record, but -iteratesharedcookedbuild copies the shared build's staged paks over them: drop -skippak, or -iteratesharedcookedbuild");
			}
			RefuseReusedPaksThatDoNotFit(Params, SC);
		}
		else
		{
			DeleteLayoutRecordBeforeNewPaks(SC);
		}
		StagedParams = Params;
		DeletePageLists(SC.StageDirectory);
		StageNoBookkeepingOfOtherBuilds(Params);
	}

	/// <summary>The command whose staging leaves other builds' layout records and file lists out (StageNoBookkeepingOfOtherBuilds)</summary>
	ProjectParams BookkeepingFilteredParams;

	/// <summary>Keeps every layout record and the page's file lists out of what staging copies into the stage: only the stage's own
	/// steps write them (WriteLayoutRecord once the paks exist, Package last). -iteratesharedcookedbuild stages the shared build's
	/// whole staged folder, its record and lists with it, and UAT copies that before PostStagingFileCopy runs, so a staging that
	/// stopped in the copy or before PostStagingFileCopy left another build's record and lists on the stage, which the next staging
	/// that keeps the paks (-skippak), Package, -archive, -deploy and -run took as the stage's own. Staging's file list is final when
	/// CreateStagingManifest calls FinalizeDeploymentContextCallback, on each of its paths (DLC, -IterateSharedBuildUsePrecompiledExe),
	/// so the filter runs there, after a callback the command set, once per command</summary>
	/// <param name="Params">The command's parameters</param>
	void StageNoBookkeepingOfOtherBuilds(ProjectParams Params)
	{
		if (ReferenceEquals(BookkeepingFilteredParams, Params))
		{
			return;
		}
		BookkeepingFilteredParams = Params;
		Action<ProjectParams, DeploymentContext> Previous = Params.FinalizeDeploymentContextCallback;
		Params.FinalizeDeploymentContextCallback = (P, Context) =>
		{
			Previous?.Invoke(P, Context);
			if (Context.StageTargetPlatform is WasmPlatform)
			{
				RemoveBookkeepingFromFilesToStage(Context);
			}
		};
	}

	/// <summary>Whether a staged path is the stage's own bookkeeping: a layout record (any depth) or one of the page's file lists
	/// (the stage's root)</summary>
	/// <param name="Relative">The staged path, '/' separated</param>
	/// <returns>True for a file no staging copies in</returns>
	static bool IsStageBookkeeping(string Relative)
	{
		return IsLayoutRecord(Relative) || PageLists.Contains(Relative, StringComparer.OrdinalIgnoreCase);
	}

	/// <summary>Removes the stage's bookkeeping (IsStageBookkeeping) from the files staging will copy</summary>
	/// <param name="SC">The stage's deployment context</param>
	static void RemoveBookkeepingFromFilesToStage(DeploymentContext SC)
	{
		foreach (Dictionary<StagedFileReference, FileReference> Files in new[] { SC.FilesToStage.NonUFSFiles, SC.FilesToStage.NonUFSDebugFiles, SC.FilesToStage.UFSFiles })
		{
			foreach (StagedFileReference Staged in Files.Keys.Where(x => IsStageBookkeeping(x.Name)).ToList())
			{
				Logger.LogInformation("Wasm: {Staged} is not copied from {Source}: it describes the build it came from; this stage's own is written by its staging and Package", Staged.Name, Files[Staged]);
				Files.Remove(Staged);
			}
		}
	}

	/// <summary>Stops a -skippak restage, before anything in the stage changes, when the paks it would reuse do not fit: a mobile tier
	/// container's or cold shader container's chunk in Content/Paks that no staging checked and moved, or paks staged for another
	/// localization choice (GetLocalizationChoice): a build with ICU cannot start on paks without ICU data, and a build without it
	/// would carry cultures it does not read. A missing record, or one from before the choice was kept, describes paks with no ICU
	/// data and every culture</summary>
	/// <param name="Params">The command's parameters</param>
	/// <param name="SC">The stage's deployment context</param>
	static void RefuseReusedPaksThatDoNotFit(ProjectParams Params, DeploymentContext SC)
	{
		ContainerLayout Layout = ReadContainerLayout(Params, SC);
		ContainerLayout Recorded = ReadLayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		DirectoryReference Paks = DirectoryReference.Combine(SC.StageDirectory, SC.ShortProjectName, "Content", "Paks");
		foreach (string Chunk in (Recorded ?? Layout).TierChunks.Keys.Concat((Recorded ?? Layout).ColdChunks.Values))
		{
			if (DirectoryReference.Exists(Paks) && DirectoryReference.EnumerateFiles(Paks, Chunk + "-*.pak", SearchOption.TopDirectoryOnly).Any())
			{
				throw new AutomationException("Wasm: -skippak reuses Content/Paks/{0}-*, a mobile tier container's or cold shader container's chunk that no staging checked and moved: stage again without -skippak", Chunk);
			}
		}
		string Choice = GetLocalizationChoice(SC);
		if (Recorded?.Localization != null ? !String.Equals(Recorded.Localization, Choice, StringComparison.Ordinal) : String.Equals(Choice, "ICU", StringComparison.Ordinal))
		{
			throw new AutomationException("Wasm: -skippak reuses paks staged for localization \"{0}\", but this build needs \"{1}\" (its receipt's WasmICU and bStageOnlyNativeCultureWithoutICU): stage again without -skippak",
				Recorded?.Localization ?? "all, no ICU data (a stage from before the choice was recorded)", Choice);
		}
	}

	/// <summary>Before a stage makes new paks: a kept stage's layout record (-NoCleanStage, or a clean that keeps Content/Paks) goes,
	/// unread, because it describes paks about to be replaced; WriteLayoutRecord writes a new one once the paks exist. A staging
	/// that stops in between leaves no record, which a -skippak restage reads as an older stage's (no ICU data, every culture), so
	/// a build with ICU is still refused</summary>
	/// <param name="SC">The stage's deployment context</param>
	static void DeleteLayoutRecordBeforeNewPaks(DeploymentContext SC)
	{
		FileReference Record = LayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		if (FileReference.Exists(Record))
		{
			FileReference.Delete(Record);
		}
	}

	/// <summary>-deploy plans the stage's file lists, which only Package writes, so UAT's Package step runs before it when this
	/// command's stage step ran (its PreStage deleted them): '-stage -deploy' without -package, and the editor's Launch On,
	/// which adds -deploy. A command with no stage step deploys the stage as it was packaged; a -skipstage command still skips
	/// the Package step, and -deploy then refuses a stage without lists (RequirePageLists)</summary>
	/// <param name="Params">The command's parameters</param>
	/// <returns>True when this command's stage step ran (its PreStage deleted the lists)</returns>
	public override bool RequiresPackageToDeploy(ProjectParams Params)
	{
		return ReferenceEquals(StagedParams, Params);
	}

	/// <summary>The receipt property UnrealBuildTool's Wasm platform (UEBuildWasm.cs) adds through Core's rules: "true" when the
	/// build has ICU (WasmTargetRules.bICU, -WasmICU), "false" otherwise</summary>
	const string WasmICUReceiptProperty = "WasmICU";

	/// <summary>FTextLocalizationResourceVersion::LocMetaMagic, the first bytes of a .locmeta file (TextLocalizationResource.cpp)</summary>
	static readonly byte[] LocMetaMagic = [0x4F, 0xEE, 0x4C, 0xA1, 0x68, 0x48, 0x55, 0x83, 0x6C, 0x4C, 0x46, 0xBD, 0x70, 0xDA, 0x50, 0x7C];

	/// <summary>Whether the stage targets' receipts say that the build has ICU</summary>
	enum BuildICU
	{
		/// <summary>No receipt to read (nothing is cut)</summary>
		Unknown,
		/// <summary>Every receipt says false, or has no WasmICU property: a build made before the property existed, when the
		/// platform built every Wasm target without ICU</summary>
		Off,
		/// <summary>A receipt says true</summary>
		On,
	}

	/// <summary>What the stage targets' receipts say about ICU</summary>
	/// <param name="context">The deployment context</param>
	/// <returns>On when a receipt says true; Off when every receipt says false or has no property; Unknown without receipts</returns>
	static BuildICU GetBuildICU(DeploymentContext context)
	{
		if (context.StageTargets.Count == 0)
		{
			return BuildICU.Unknown;
		}
		bool bOn = context.StageTargets.Any(x => x.Receipt.AdditionalProperties.Any(p => p.Name == WasmICUReceiptProperty && String.Equals(p.Value, "true", StringComparison.OrdinalIgnoreCase)));
		return bOn ? BuildICU.On : BuildICU.Off;
	}

	/// <summary>Whether a stage of a build without ICU keeps only each localization target's native culture:
	/// [/Script/WasmTargetPlatform.WasmTargetSettings] bStageOnlyNativeCultureWithoutICU (default True). False keeps every culture
	/// the project lists, for a game that makes its own cultures (FInternationalization::AddCustomCulture)</summary>
	/// <param name="context">The deployment context</param>
	/// <returns>True to keep only the native cultures</returns>
	static bool StagesOnlyNativeCultureWithoutICU(DeploymentContext context)
	{
		ConfigHierarchy config = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, context.ProjectRoot, UnrealTargetPlatform.Wasm, context.CustomConfig);
		return !config.GetBool("/Script/WasmTargetPlatform.WasmTargetSettings", "bStageOnlyNativeCultureWithoutICU", out bool bValue) || bValue;
	}

	/// <inheritdoc/>
	public override bool ShouldStageICUData(ProjectParams projectParams, DeploymentContext context)
	{
		// Nothing in a build without ICU reads the ICU data (Engine/Content/Internationalization, icudt78l): 4,100 files and about
		// 8.8 MB of Brotli with the All preset. A build with ICU (-WasmICU) reads it at start, so its stage keeps it
		if (GetBuildICU(context) != BuildICU.Off)
		{
			return true;
		}
		Logger.LogInformation("Wasm: the build has no ICU (-WasmICU builds it in), so the stage has no ICU data{Cultures}", StagesOnlyNativeCultureWithoutICU(context)
			? ", and each localization target staged from source keeps only its native culture (bStageOnlyNativeCultureWithoutICU); cooked culture data (chunked localization targets, localized assets) follows the cook's cultures (-CookCultures)" : String.Empty);
		return false;
	}

	/// <inheritdoc/>
	public override List<string> GetCulturesToStageForTarget(DeploymentContext context, DirectoryReference localizationTarget, List<string> culturesToStage)
	{
		// A build without ICU has only the invariant culture (FLegacyInternationalization): -culture=, the browser language and a
		// language setting change nothing, and no translation applies. The localization manager can still load a target's native
		// culture (its native loads, for a plugin mounted after start), so each target keeps the native culture its own .locmeta
		// names, if the project asks for it, instead of every culture (Lyra: 14, about 30 MB of Brotli in the late text pak that
		// every first visit downloads)
		if (GetBuildICU(context) != BuildICU.Off || !StagesOnlyNativeCultureWithoutICU(context))
		{
			return culturesToStage;
		}
		FileReference locMeta = FileReference.Combine(localizationTarget, localizationTarget.GetDirectoryName() + ".locmeta");
		string nativeCulture = ReadLocMetaNativeCulture(locMeta);
		if (nativeCulture.Length == 0)
		{
			return culturesToStage;
		}
		// The native culture, when the project asks for it or for a culture staged with it as a parent (en for en-US): staging's own
		// rule (GetCultureFolderNamesToStage, compared exactly, as StageLocalizationDataForCulture compares folder names)
		string nativeFolder = nativeCulture.Replace('-', '_');
		return culturesToStage.Any(x => AutomationScripts.Project.GetCultureFolderNamesToStage(x).Contains(nativeFolder, StringComparer.Ordinal)) ? [nativeCulture] : [];
	}

	/// <summary>What a stage holds for localization, from the receipts: "ICU" (the ICU data and every culture asked for: a build with
	/// ICU, or no receipt to read), "native" (no ICU data; each localization target staged from source keeps its native culture) or
	/// "all" (no ICU data, every culture: bStageOnlyNativeCultureWithoutICU=False)</summary>
	/// <param name="context">The deployment context</param>
	/// <returns>The choice, as the layout record keeps it</returns>
	static string GetLocalizationChoice(DeploymentContext context)
	{
		if (GetBuildICU(context) != BuildICU.Off)
		{
			return "ICU";
		}
		return StagesOnlyNativeCultureWithoutICU(context) ? "native" : "all";
	}

	/// <summary>The native culture a .locmeta file names (FTextLocalizationMetaDataResource: the magic, a version byte, then the
	/// culture as an FString: an int32 count with the terminator, negative for UTF-16)</summary>
	/// <param name="locMeta">The .locmeta file</param>
	/// <returns>The culture name, such as "en"; empty when the file is missing or cannot be read</returns>
	static string ReadLocMetaNativeCulture(FileReference locMeta)
	{
		byte[] data;
		try
		{
			data = FileReference.ReadAllBytes(locMeta);
		}
		catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException)
		{
			return String.Empty;
		}
		int offset = LocMetaMagic.Length + 1;
		if (data.Length < offset + 4 || !data.AsSpan(0, LocMetaMagic.Length).SequenceEqual(LocMetaMagic))
		{
			Logger.LogWarning("Wasm: {LocMeta} is not a localization metadata file, so every culture of its target is staged", locMeta);
			return String.Empty;
		}
		int count = BitConverter.ToInt32(data, offset);
		offset += 4;
		bool bWide = count < 0;
		long bytes = bWide ? -(long)count * 2 : count;
		if (bytes <= 0 || bytes > data.Length - offset)
		{
			Logger.LogWarning("Wasm: {LocMeta} has no readable native culture, so every culture of its target is staged", locMeta);
			return String.Empty;
		}
		string culture = bWide ? Encoding.Unicode.GetString(data, offset, (int)bytes) : Encoding.ASCII.GetString(data, offset, (int)bytes);
		return culture.TrimEnd('\0');
	}

	public override void GetFilesToDeployOrStage(ProjectParams Params, DeploymentContext SC)
	{
		// The game's .js and .wasm (and .symbols) are the receipt's build products. A Blueprint-only project runs the engine's
		// UnrealGame, whose receipt is in Engine/Binaries/Wasm: its files are staged in <Project>/Binaries/Wasm instead, where the
		// page loads the game from and where the game's base directory is (the game takes the project's name from -project=)
		bool bEngineGame = !SC.IsCodeBasedProject;
		StagedFileReference InProject(FileReference File) => new StagedFileReference($"{SC.ShortProjectName}/Binaries/Wasm/{File.GetFileName()}");
		foreach (StageTarget Target in SC.StageTargets)
		{
			// The game module is the receipt's .js (and the .wasm beside it, checked below): a stage without it is a page with no game,
			// so a receipt that lists none, or names one that is not there, fails the package here instead of BUILD SUCCESSFUL
			// (UE-415267: the partial receipt of a build that stopped before it compiled). Not for -prestaged (UAT makes up its receipt) or
			// -skipstage (the stage there is reused, not built from the receipt)
			BuildProduct GameScript = GetGameScript(Target.Receipt);
			if (!Params.PreStaged && !Params.SkipStage && (GameScript == null || !FileReference.Exists(GameScript.Path)))
			{
				throw new AutomationException(UnrealBuildBase.ExitCode.Error_MissingExecutable, "Wasm: the {0} {1} {2} receipt {3}, so the stage would have no game code (the page stops with \"The game script could not be loaded\"). Build {0} (BuildCookRun -build) and package again.",
					Target.Receipt.TargetName, Target.Receipt.Platform, Target.Receipt.Configuration,
					GameScript == null ? "lists no game script (.js): it is the partial receipt of a build that stopped before it compiled" : $"names {GameScript.Path}, which is not there")
					{ OutputFormat = AutomationExceptionOutputFormat.MinimalError };
			}
			if (!bEngineGame)
			{
				SC.StageBuildProductsFromReceipt(Target.Receipt, Target.RequireFilesExist, Params.bTreatNonShippingBinariesAsDebugFiles);
			}
			// The receipt lists only the .js: em++ writes the .wasm (and the .symbols map, every configuration) beside it
			foreach (BuildProduct Product in Target.Receipt.BuildProducts.Where(x => x.Path.HasExtension(".js")))
			{
				// A game's .js only loads its .wasm: staged without it, the page stops at startup on Emscripten's abort (a 404 for the
				// .wasm). The receipt cannot catch this (it lists only the .js), so a missing .wasm stops staging here. The .js.symbols
				// map, the debug .wasm (the link's DWARF) and the crash symbols (.wasm.psym: WasmTargetRules.bWritePsym) stay optional
				FileReference GameWasm = Product.Path.ChangeExtension(".wasm");
				if (Product.Type == BuildProductType.Executable && FileReference.Exists(Product.Path) && !FileReference.Exists(GameWasm))
				{
					throw new AutomationException(UnrealBuildBase.ExitCode.Error_MissingExecutable, "Wasm: {0} has no {1} beside it ({2}): the page could not start without it. Build the {3} target again ({4} {5}) and stage again",
						Product.Path.GetFileName(), GameWasm.GetFileName(), GameWasm, Target.Receipt.TargetName, Target.Receipt.Platform, Target.Receipt.Configuration)
						{ OutputFormat = AutomationExceptionOutputFormat.MinimalError };
				}
				if (bEngineGame)
				{
					SC.StageFile(StagedFileType.NonUFS, Product.Path, InProject(Product.Path));
				}
				foreach (string Extension in new[] { ".wasm", ".js.symbols", ".wasm.debug.wasm", ".wasm.psym" })
				{
					FileReference Sibling = Product.Path.ChangeExtension(Extension);
					if (FileReference.Exists(Sibling))
					{
						// The symbol map, the debug .wasm and the .psym are debug files: staged for symbolizing (Package moves them
						// to the debug folder and checks the .psym against the .wasm), never in the download set
						StagedFileType Type = Extension == ".wasm" ? StagedFileType.NonUFS : StagedFileType.DebugNonUFS;
						if (bEngineGame)
						{
							SC.StageFile(Type, Sibling, InProject(Sibling));
						}
						else
						{
							SC.StageFile(Type, Sibling);
						}
					}
				}
			}
		}

		// The page: index.html and the runtime scripts at the stage root
		DirectoryReference Template = DirectoryReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Template");
		// A project's Build/Wasm/Template/ replaces the engine's template file by file (and may add files)
		DirectoryReference ProjectTemplate = DirectoryReference.Combine(SC.ProjectRoot, "Build", "Wasm", "Template");
		SortedDictionary<string, FileReference> PageFiles = new SortedDictionary<string, FileReference>(StringComparer.OrdinalIgnoreCase);
		foreach (DirectoryReference Source in new[] { Template, ProjectTemplate })
		{
			if (DirectoryReference.Exists(Source))
			{
				foreach (FileReference File in DirectoryReference.EnumerateFiles(Source, "*", SearchOption.AllDirectories))
				{
					PageFiles[File.MakeRelativeTo(Source).Replace('\\', '/')] = File;
				}
			}
		}
		if (DirectoryReference.Exists(ProjectTemplate))
		{
			Logger.LogInformation("Wasm: the project's Build/Wasm/Template overrides the engine template ({Count} files)", DirectoryReference.EnumerateFiles(ProjectTemplate, "*", SearchOption.AllDirectories).Count());
		}
		PageSettings Settings = PageSettings.Read(Params, SC);
		string Title = String.IsNullOrWhiteSpace(Settings.Get("PageTitle")) ? Params.ShortProjectName : Settings.Get("PageTitle");
		// Installing the game (a progressive web app, opt-in): the web app manifest and the template's icons, staged only with
		// bInstallable; AppIcon replaces the template's icons
		bool bInstallable = Settings.IsInstallable();
		PageSettings.AppIconFile AppIcon = bInstallable ? Settings.GetAppIcon("AppIcon", "app-icon.png", SC) : null;
		PageSettings.AppIconFile AppMaskableIcon = bInstallable ? Settings.GetAppIcon("AppMaskableIcon", "app-icon-maskable.png", SC) : null;
		foreach (KeyValuePair<string, FileReference> Pair in PageFiles)
		{
			FileReference File = Pair.Value;
			StagedFileReference Staged = new StagedFileReference(Pair.Key);
			// Index.html names the project whose .js and .wasm it loads (%UE_PROJECT%) and its title
			// (%UE_TITLE%, PageTitle); the project settings fill the page settings and the branding
			if (Pair.Key.Equals("index.html", StringComparison.OrdinalIgnoreCase))
			{
				// %UE_GAME%: the game target whose script the page loads (LyraGame for project Lyra); the project's name when
				// nothing was staged from a receipt
				string GameName = SC.StageTargets.Select(x => x.Receipt.TargetName).FirstOrDefault(x => !String.IsNullOrEmpty(x)) ?? Params.ShortProjectName;
				string Page = System.IO.File.ReadAllText(File.FullName).Replace("%UE_PROJECT%", Params.ShortProjectName).Replace("%UE_GAME%", GameName).Replace("%UE_TITLE%", System.Net.WebUtility.HtmlEncode(Title));
				Page = Settings.ApplyToPage(Page);
				Page = ApplyCookedTextureFeatures(Page);
				Page = Settings.ApplyQueryArgs(Page, Params.ClientConfigsToBuild.Contains(UnrealTargetConfiguration.Shipping) || Params.ClientConfigsToBuild.Contains(UnrealTargetConfiguration.Test));
				Page = Settings.ApplyBranding(Page, SC);
				Page = Settings.ApplyInstall(Page, bInstallable, AppIcon);
				// A -WasmLowerMemory64 link needs no Memory64 in the browser; wasm-compat.js reads this to skip that check
				FileReference GameWasm = SC.StageTargets.SelectMany(x => x.Receipt.BuildProducts).Where(x => x.Path.HasExtension(".js"))
					.Select(x => x.Path.ChangeExtension(".wasm")).FirstOrDefault(FileReference.Exists);
				if (GameWasm != null && IsMemory32(GameWasm) == true)
				{
					Logger.LogInformation("Wasm: {Wasm} has 32-bit memory (lowered Memory64): the page skips the Memory64 check", GameWasm.GetFileName());
					Page = Page.Replace("</head>", "<meta name=\"ue-memory64\" content=\"lowered\">\n</head>");
				}
				FileReference Generated = FileReference.Combine(SC.ProjectRoot, "Intermediate", "Wasm", "index.html");
				DirectoryReference.CreateDirectory(Generated.Directory);
				System.IO.File.WriteAllText(Generated.FullName, Page, new UTF8Encoding(false));
				SC.StageFile(StagedFileType.NonUFS, Generated, Staged);
				continue;
			}
			if (Pair.Key.Equals(AppManifestName, StringComparison.OrdinalIgnoreCase))
			{
				if (bInstallable)
				{
					string Manifest = Settings.ApplyToManifest(System.IO.File.ReadAllText(File.FullName), File, Title, AppIcon, AppMaskableIcon);
					FileReference GeneratedManifest = FileReference.Combine(SC.ProjectRoot, "Intermediate", "Wasm", AppManifestName);
					DirectoryReference.CreateDirectory(GeneratedManifest.Directory);
					System.IO.File.WriteAllText(GeneratedManifest.FullName, Manifest, new UTF8Encoding(false));
					SC.StageFile(StagedFileType.NonUFS, GeneratedManifest, Staged);
				}
				continue;
			}
			if (TemplateAppIcons.Contains(Pair.Key) && (!bInstallable || AppIcon != null))
			{
				continue;
			}
			SC.StageFile(StagedFileType.NonUFS, File, Staged);
		}
		foreach (PageSettings.AppIconFile Icon in new[] { AppIcon, AppMaskableIcon }.Where(x => x != null))
		{
			SC.StageFile(StagedFileType.NonUFS, Icon.File, new StagedFileReference(Icon.StagedName));
		}

		// Per-tier delivery (the rule sections are checked now; the cook's chunks once staging has read them, PostStagingFileCopy)
		StageTierColdMarkers(Params, SC, ReadContainerLayout(Params, SC));
		StageTierLoose(Params, SC);
		StagePipelineLists(Params, SC);
	}

	/// <summary>Where the page's per-tier and late data sit, from Engine/Platforms/Wasm/Config/BaseWasmPakFileRules.ini: the chunk
	/// of each mobile tier's shader container ([WasmForwardTierContainer], [WasmDeferredTierContainer]: OverridePaks) and of the
	/// late text pak ([WasmLateText]). Staging moves each tier's container out of Content/Paks into Content/TierPaks/(tier)/Paks
	/// (MoveTierContainers), and the manifests tag each staged file ("tier" and "late" in wasm-manifest.json and wasm-cache.json,
	/// TierOf and IsLate); the page reads the tags, never a chunk number, so any chunk the project's content does not use can hold
	/// a tier's container</summary>
	sealed class ContainerLayout
	{
		/// <summary>Chunk name (pakchunk98) -> the tier whose shader container it is ("forward", "deferred")</summary>
		public Dictionary<string, string> TierChunks = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
		/// <summary>The late text pak's chunk ([WasmLateText]), or null when that section is off</summary>
		public string LateTextChunk;
		/// <summary>Tier ("forward", "deferred") -> the chunk of its cold shader container ([WasmForwardTierCold], [WasmDeferredTierCold])</summary>
		public Dictionary<string, string> ColdChunks = new Dictionary<string, string>(StringComparer.Ordinal);
		/// <summary>Tier -> the staged paths its container holds (relative to the stage, '/' separators), as the pak lists of the staging
		/// that made it named them (ChunkStagedFiles); recorded so a -skippak restage need not read UAT's scratch pak lists</summary>
		public Dictionary<string, HashSet<string>> TierFiles = new Dictionary<string, HashSet<string>>(StringComparer.Ordinal);
		/// <summary>The texture set folders -WasmAddTextureSet made below the folders of containers (AddTextureSet), so a later
		/// package removes exactly those (RemoveSetFolders), also after a -skippak restage</summary>
		public List<string> SetFolders = [];
		/// <summary>What the paks hold for ICU and cultures (GetLocalizationChoice: "ICU", "native", "all"), or null in a record from
		/// before it was kept (no ICU data, every culture)</summary>
		public string Localization;

		/// <summary>The chunk of a tier's container, or null when its section is off</summary>
		public string TierChunk(string Tier)
		{
			return TierChunks.Where(x => x.Value == Tier).Select(x => x.Key).FirstOrDefault();
		}
	}

	/// <summary>The pak rule sections that give a mobile tier's shader libraries a container of their own, and the tier</summary>
	static readonly (string Section, string Tier)[] TierContainerSections = { ("WasmForwardTierContainer", "forward"), ("WasmDeferredTierContainer", "deferred") };

	/// <summary>The pak rule sections that give a mobile tier's cold shader groups a container of their own, and the tier</summary>
	static readonly (string Section, string Tier)[] TierColdSections = { ("WasmForwardTierCold", "forward"), ("WasmDeferredTierCold", "deferred") };

	/// <summary>The marker file UAT stages for a tier's cold container (StageTierColdMarkers), as [WasmForwardTierCold] and
	/// [WasmDeferredTierCold] name it</summary>
	static string TierColdMarker(string ShortProjectName, string Tier)
	{
		return ShortProjectName + "/Content/WasmTierCold/" + Tier + ".txt";
	}

	/// <summary>Whether a staged path (StagedRelativePath; the chunk assignment may give it with a longer prefix) is the tier's marker
	/// itself, not just a file of the same name elsewhere in the project</summary>
	static bool IsTierColdMarker(string Staged, string ShortProjectName, string Tier)
	{
		string Marker = TierColdMarker(ShortProjectName, Tier);
		string Normal = Staged.Replace('\\', '/');
		return String.Equals(Normal, Marker, StringComparison.OrdinalIgnoreCase) || Normal.EndsWith("/" + Marker, StringComparison.OrdinalIgnoreCase);
	}

	/// <summary>Reads the layout and stops a stage whose sections the page could not tell apart: two tiers in one chunk, a tier in
	/// the first chunk (the start-up container every tier loads) or in the late text pak's chunk</summary>
	static ContainerLayout ReadContainerLayout(ProjectParams Params, DeploymentContext SC)
	{
		ConfigHierarchy PakRules = ConfigCache.ReadHierarchy(ConfigHierarchyType.PakFileRules, DirectoryReference.FromFile(Params.RawProjectPath), SC.StageTargetPlatform.IniPlatformType, SC.CustomConfig);
		ContainerLayout Layout = new ContainerLayout();
		Layout.LateTextChunk = OverrideChunk(PakRules, "WasmLateText");
		if (String.Equals(Layout.LateTextChunk, "pakchunk0", StringComparison.OrdinalIgnoreCase))
		{
			throw new AutomationException("Wasm: [WasmLateText] OverridePaks is pakchunk0, the first chunk, which every start loads: the late text pak needs a chunk of its own");
		}
		foreach ((string Section, string Tier) in TierContainerSections)
		{
			string Chunk = OverrideChunk(PakRules, Section);
			if (Chunk == null)
			{
				continue;
			}
			if (Layout.TierChunks.TryGetValue(Chunk, out string Other))
			{
				throw new AutomationException("Wasm: [{0}] puts the {1} tier's shader container in {2}, which already holds the {3} tier's: each tier needs a chunk of its own, since the page loads a tier's container for that tier only", Section, Tier, Chunk, Other);
			}
			if (String.Equals(Chunk, "pakchunk0", StringComparison.OrdinalIgnoreCase) || String.Equals(Chunk, Layout.LateTextChunk, StringComparison.OrdinalIgnoreCase))
			{
				throw new AutomationException("Wasm: [{0}] puts the {1} tier's shader container in {2}, the {3}: give it a chunk of its own", Section, Tier, Chunk,
					String.Equals(Chunk, Layout.LateTextChunk, StringComparison.OrdinalIgnoreCase) ? "late text pak's chunk ([WasmLateText])" : "first chunk, which every tier loads at start");
			}
			Layout.TierChunks[Chunk] = Tier;
		}
		// a tier's cold container, in a chunk of its own: in use only with its tier's container, a hot list for one of the tier's
		// formats and no project ShaderColdContainers entry for that format naming another chunk (without a hot list there is no
		// cold code, and the chunk stays free for the project)
		PageSettings Settings = PageSettings.Read(Params, SC);
		List<string> HotFormats = ShaderHotListFormats(ShaderHotListFolder(Settings, SC));
		Dictionary<string, string> Entries = ProjectColdContainers(Settings, false);
		foreach ((string Section, string Tier) in TierColdSections)
		{
			string Chunk = OverrideChunk(PakRules, Section);
			if (Chunk == null || Layout.TierChunk(Tier) == null || !HotFormats.Any(x => TierOfFormat(x) == Tier && (!Entries.TryGetValue(x, out string Entry) || NamesChunk(Entry, Chunk))))
			{
				continue;
			}
			if (Chunk == "pakchunk0" || Layout.TierChunks.ContainsKey(Chunk) || Layout.ColdChunks.ContainsValue(Chunk) || String.Equals(Chunk, Layout.LateTextChunk, StringComparison.OrdinalIgnoreCase))
			{
				throw new AutomationException("Wasm: [{0}] puts the {1} tier's cold shader container in {2}, which the first chunk, a tier container, the other tier's cold container or the late text pak already uses: give it a chunk of its own", Section, Tier, Chunk);
			}
			Layout.ColdChunks[Tier] = Chunk;
		}
		return Layout;
	}

	/// <summary>A pak rule section's OverridePaks chunk (pakchunk&lt;N&gt;, lower case), or null when the section is absent, has no
	/// OverridePaks or is bDisabled. One that names more than one pak or another name stops the stage, since the tags name one chunk</summary>
	static string OverrideChunk(ConfigHierarchy PakRules, string Section)
	{
		bool bDisabled;
		if (PakRules.GetBool(Section, "bDisabled", out bDisabled) && bDisabled)
		{
			return null;
		}
		string Value;
		if (!PakRules.GetString(Section, "OverridePaks", out Value) || String.IsNullOrWhiteSpace(Value.Trim().Trim('"')))
		{
			return null;
		}
		string[] Paks = Value.Trim().Trim('"').Split(new char[] { ',', ' ' }, StringSplitOptions.RemoveEmptyEntries);
		if (Paks.Length != 1 || !System.Text.RegularExpressions.Regex.IsMatch(Paks[0], "^pakchunk[0-9]+$", System.Text.RegularExpressions.RegexOptions.IgnoreCase))
		{
			throw new AutomationException("Wasm: [{0}] OverridePaks is {1}; the web page's tags name one chunk per section, so it must be a single pakchunk<N>", Section, Value);
		}
		return Paks[0].ToLowerInvariant();
	}

	/// <summary>The folder below Content that holds the mobile tiers' shader containers, one folder per tier
	/// (Content/TierPaks/forward/Paks, Content/TierPaks/deferred/Paks), outside Content/Paks, which the engine scans and mounts at
	/// start: the WebGPU RHI mounts the running tier's container once it has decided the tier, after its fallbacks
	/// (WebGPUDevice.cpp), so no start mounts or reads another tier's container. It is the only place that mounts them: a start with
	/// another RHI (-nullrhi) mounts none, and needs none, since it opens no shader library and loads no global shaders when the
	/// engine can never render (FShaderCodeLibrary::InitForRuntime, CompileGlobalShaderMap). The last folder is named Paks so that staging's
	/// clean of a -skippak restage keeps it, as it keeps every folder named Paks. Keep the names in step with WebGPUDevice.cpp</summary>
	const string TierPaksFolder = "TierPaks";

	/// <summary>A tier's folder of containers in a stage (Content/TierPaks/(tier)/Paks)</summary>
	static DirectoryReference TierContainerFolder(DirectoryReference StageDirectory, string ShortProjectName, string Tier)
	{
		return DirectoryReference.Combine(StageDirectory, ShortProjectName, "Content", TierPaksFolder, Tier, "Paks");
	}

	/// <summary>The mobile tier whose shaders a shader format holds (SF_WEBGPU_ES3_1-...: forward; SF_WEBGPU_ES3_1_DEFERRED-...:
	/// deferred), or null</summary>
	static string TierOfFormat(string Format)
	{
		return Format.StartsWith("SF_WEBGPU_ES3_1_DEFERRED-", StringComparison.OrdinalIgnoreCase) ? "deferred"
			: Format.StartsWith("SF_WEBGPU_ES3_1-", StringComparison.OrdinalIgnoreCase) ? "forward" : null;
	}

	/// <summary>A tier's folder for its cold shader container (Content/TierPaks/(tier)/Cold/Paks): mounted by the WebGPU RHI with the
	/// tier's container (it mounts every container below Content/TierPaks/(tier)), its code loaded by the page after the game is ready</summary>
	static DirectoryReference TierColdFolder(DirectoryReference StageDirectory, string ShortProjectName, string Tier)
	{
		return DirectoryReference.Combine(StageDirectory, ShortProjectName, "Content", TierPaksFolder, Tier, "Cold", "Paks");
	}

	/// <summary>Whether a staged file is in a tier's cold container folder (or a texture set's folder below it)</summary>
	static bool InColdFolder(string Relative)
	{
		return System.Text.RegularExpressions.Regex.IsMatch(Relative, "/Content/" + TierPaksFolder + "/[^/]+/Cold/Paks/") && TierFolderOf(Relative) != null;
	}

	/// <summary>The tier folder a staged path is in (Content/TierPaks/(tier)/..., a texture set's copy below it too), or null</summary>
	static string TierFolderOf(string Relative)
	{
		System.Text.RegularExpressions.Match Match = System.Text.RegularExpressions.Regex.Match(Relative, "/Content/" + TierPaksFolder + "/([^/]+)/");
		return Match.Success && TierContainerSections.Any(x => x.Tier == Match.Groups[1].Value) ? Match.Groups[1].Value : null;
	}

	/// <summary>Whether a staged file sits directly in a folder of containers: Content/Paks (mounted at start) or a tier's folder
	/// Content/TierPaks/(tier)/Paks (mounted by the WebGPU RHI for the tier it runs). A texture set's own copies go to a folder below
	/// one of these (InSetFolder)</summary>
	static bool InContainerFolder(string Relative)
	{
		string Folder = Relative.Contains('/') ? Relative.Substring(0, Relative.LastIndexOf('/')) : "";
		return Folder.EndsWith("/Content/Paks") || (System.Text.RegularExpressions.Regex.IsMatch(Folder, "/Content/" + TierPaksFolder + "/[^/]+/(?:Cold/)?Paks$") && TierFolderOf(Folder + "/") != null);
	}

	/// <summary>Whether a staged file is a texture set's own copy: in the set's folder directly below a folder of containers</summary>
	static bool InSetFolder(string Relative, string SetFolder)
	{
		string Folder = Relative.Contains('/') ? Relative.Substring(0, Relative.LastIndexOf('/')) : "";
		return Folder.EndsWith("/" + SetFolder) && InContainerFolder(Folder);
	}

	/// <summary>A texture set's folders in a stage: its folder below each folder of containers (Content/Paks, Content/TierPaks/(tier)/Paks)</summary>
	static IEnumerable<DirectoryReference> SetFolders(DirectoryReference StageDirectory, string SetFolder)
	{
		return DirectoryReference.EnumerateDirectories(StageDirectory, SetFolder, SearchOption.AllDirectories)
			.Where(x => InSetFolder(x.MakeRelativeTo(StageDirectory).Replace('\\', '/') + "/x", SetFolder));
	}

	/// <summary>The tier a staged file belongs to, for its manifest entries' "tier" tag, or null for a file every tier loads: a tier
	/// container's files (Content/TierPaks/(tier)/Paks, as staging moved them there: MoveTierContainers), and the loose files of one tier
	/// (StageTierLoose, StagePipelineLists: the desktop tier's -SF_WEBGPU_SM5- files, the deferred tier's in a build without chunks,
	/// each tier's pipeline list and prewarm pack), named by their shader format</summary>
	static string TierOf(string Relative)
	{
		string Folder = TierFolderOf(Relative);
		if (Folder != null)
		{
			return Folder;
		}
		if (Relative.Contains("/Content/Paks/"))
		{
			return null;
		}
		string Name = Path.GetFileName(Relative);
		return DesktopTierFile.IsMatch(Name) ? "desktop" : DeferredTierFile.IsMatch(Name) ? "deferred" : ForwardTierFile.IsMatch(Name) ? "forward" : WebGL2TierFile.IsMatch(Name) ? "webgl2" : null;
	}

	/// <summary>A file the page loads after the game is ready ("late": true): the later pak chunks' and the optional or otherwise
	/// suffixed chunks' containers in Content/Paks (their .ucas; the tier containers are not there: MoveTierContainers) and the
	/// late text pak ([WasmLateText]: text and fonts a first visit does not read)</summary>
	static bool IsLate(string Relative, ContainerLayout Layout)
	{
		// a tier's cold container: its code (.ucas) after the game is ready; its .pak and .utoc load with the tier's container at the
		// pick, as the RHI mounts both
		if (InColdFolder(Relative))
		{
			return Relative.EndsWith(".ucas", StringComparison.OrdinalIgnoreCase);
		}
		if (!Relative.Contains("/Content/Paks/"))
		{
			return false;
		}
		// pakchunk<N>[suffix]-<Platform>...: the suffix is a sub-chunk (_s<M>, MaxChunkSize) or a segment (optional, ...)
		System.Text.RegularExpressions.Match Match = System.Text.RegularExpressions.Regex.Match(Path.GetFileName(Relative), @"^pakchunk([0-9]+)((?:_s[0-9]+)?)([^-]*)-[^/]*\.(ucas|pak)$", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
		if (!Match.Success)
		{
			return false;
		}
		string Chunk = "pakchunk" + Match.Groups[1].Value;
		if (Match.Groups[4].Value.Equals("pak", StringComparison.OrdinalIgnoreCase))
		{
			return Match.Groups[3].Length == 0 && String.Equals(Chunk, Layout.LateTextChunk, StringComparison.OrdinalIgnoreCase);
		}
		if (Match.Groups[3].Length > 0)
		{
			return true;
		}
		return Match.Groups[1].Value.TrimStart('0').Length > 0;
	}

	/// <summary>Stops the stage when a chunk this staging made holds a file it must not: reads the pak lists staging wrote for each of
	/// the chunk's paks (ResponseFiles/PakList_(pak).txt and PakListIoStore_(container).txt in UAT's Saved folder,
	/// CmdEnv.EngineSavedFolder) and refuses any entry whose
	/// staged file name Allowed rejects, whichever pak rule or cook chunk manifest put a file there. With the cook oplog's chunk
	/// assignment (the package store's ChunkAssignment op) staging leaves the packages out of those lists and IoStore takes them from
	/// the op, so the op's files for the chunk are checked too: any package refuses, any other file goes through Allowed. A pak
	/// without either list (made by an earlier staging) is not checked</summary>
	static void CheckChunkContents(DeploymentContext SC, string Chunk, Func<string, bool> Allowed, string What)
	{
		if (SC.PackageStoreData != null && SC.PackageStoreData.ChunkAssignment is AutomationScripts.Oplog.ChunkAssignmentOp Op)
		{
			foreach (AutomationScripts.Oplog.ContainerChunk Container in Op.Assignments.ContainerChunks.Where(x => String.Equals(Path.GetFileNameWithoutExtension(String.IsNullOrEmpty(x.Name) ? "pakchunk" + x.ContainerChunkId : x.Name), Chunk, StringComparison.OrdinalIgnoreCase)))
			{
				List<string> Other = Container.Files.Where(x => !String.IsNullOrEmpty(x.PackageName) || !Allowed(StagedRelativePath(x.UfsPath ?? x.FilePath ?? "")))
					.Select(x => x.PackageName ?? x.UfsPath ?? x.FilePath ?? "?").ToList();
				if (Other.Count > 0)
				{
					throw new AutomationException("Wasm: the cook's chunk assignment (the package store's ChunkAssignment op) puts {0} file(s) that are not {1} into {2}, the first {3}: the page loads that container for one tier only. Assign them to another chunk, or move the container (OverridePaks of its section)",
						Other.Count, What, Chunk, Other[0]);
				}
			}
		}
		DirectoryReference Paks = DirectoryReference.Combine(SC.StageDirectory, SC.ShortProjectName, "Content", "Paks");
		DirectoryReference Lists = DirectoryReference.Combine(new DirectoryReference(CmdEnv.EngineSavedFolder), "ResponseFiles");
		foreach (FileReference Pak in DirectoryReference.Exists(Paks) ? DirectoryReference.EnumerateFiles(Paks, Chunk + "-*.pak", SearchOption.TopDirectoryOnly).ToList() : new List<FileReference>())
		{
			foreach (string Prefix in new[] { "PakList_", "PakListIoStore_" })
			{
				FileReference List = FileReference.Combine(Lists, Prefix + Pak.GetFileNameWithoutExtension() + ".txt");
				if (!FileReference.Exists(List))
				{
					continue;
				}
				List<string> Other = PakListStagedPaths(List).Where(x => !Allowed(StagedRelativePath(x))).ToList();
				if (Other.Count > 0)
				{
					throw new AutomationException("Wasm: {0} ({1}) holds {2} file(s) that are not {3}, the first {4}: the page loads that container for one tier only. Give them another chunk (the pak rules or the asset manager's chunk assignment), or move the container (OverridePaks of its section)",
						Pak.GetFileName(), List.GetFileName(), Other.Count, What, Other[0]);
				}
			}
		}
	}

	/// <summary>The staged paths a pak list names (CmdEnv.EngineSavedFolder/ResponseFiles/PakList_(pak).txt or PakListIoStore_(container).txt;
	/// each line: "source" "staged path" [options]), as written ("../../../(Project)/Content/..."); none when the list is missing</summary>
	static IEnumerable<string> PakListStagedPaths(FileReference List)
	{
		return !FileReference.Exists(List) ? Enumerable.Empty<string>() : FileReference.ReadAllLines(List)
			.Select(x => System.Text.RegularExpressions.Regex.Matches(x, "\"([^\"]*)\"").Select(m => m.Groups[1].Value).ToList())
			.Where(x => x.Count >= 2).Select(x => x[1]);
	}

	/// <summary>A staged path relative to the stage root with '/' separators, as a pak list writes it without its leading "../"s</summary>
	static string StagedRelativePath(string StagedPath)
	{
		string Relative = StagedPath.Replace('\\', '/');
		while (Relative.StartsWith("../", StringComparison.Ordinal))
		{
			Relative = Relative.Substring(3);
		}
		return Relative;
	}

	/// <summary>The staged paths (StagedRelativePath) that the pak lists this staging wrote for a chunk's paks in Content/Paks name:
	/// what the chunk's container holds, read once, before the container moves, and kept in the layout record</summary>
	static HashSet<string> ChunkStagedFiles(DeploymentContext SC, string Chunk)
	{
		DirectoryReference Paks = DirectoryReference.Combine(SC.StageDirectory, SC.ShortProjectName, "Content", "Paks");
		DirectoryReference Lists = DirectoryReference.Combine(new DirectoryReference(CmdEnv.EngineSavedFolder), "ResponseFiles");
		return new HashSet<string>((DirectoryReference.Exists(Paks) ? DirectoryReference.EnumerateFiles(Paks, Chunk + "-*.pak", SearchOption.TopDirectoryOnly) : Enumerable.Empty<FileReference>())
			.SelectMany(Pak => new[] { "PakList_", "PakListIoStore_" }.SelectMany(Prefix => PakListStagedPaths(FileReference.Combine(Lists, Prefix + Pak.GetFileNameWithoutExtension() + ".txt"))))
			.Select(StagedRelativePath), StringComparer.OrdinalIgnoreCase);
	}

	/// <summary>The stage's container layout as staging built it (Content/Paks/WasmPakLayout.json, LayoutRecord): written when this
	/// staging made the paks, kept by a -skippak restage (its clean keeps folders named Paks) and read by Package, so the manifests'
	/// tags describe the containers in the stage, not the pak rules as they read later. Left out of the manifests</summary>
	const string LayoutRecordName = "WasmPakLayout.json";

	/// <summary>Whether a staged file is a layout record (UAT's own bookkeeping, at any depth): never data, never listed</summary>
	static bool IsLayoutRecord(string Relative)
	{
		return Path.GetFileName(Relative).Equals(LayoutRecordName, StringComparison.OrdinalIgnoreCase);
	}

	static FileReference LayoutRecord(DirectoryReference StageDirectory, string ShortProjectName)
	{
		return FileReference.Combine(StageDirectory, ShortProjectName, "Content", "Paks", LayoutRecordName);
	}

	/// <summary>Writes the layout record of the containers this staging built: the late text pak's chunk, each tier container's chunk
	/// and the staged paths it holds (Layout.TierFiles), and each tier's cold shader container's chunk</summary>
	static void WriteLayoutRecord(DeploymentContext SC, ContainerLayout Layout)
	{
		FileReference Record = LayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		DirectoryReference Paks = Record.Directory;
		ContainerLayout Built = new ContainerLayout();
		Built.LateTextChunk = Layout.LateTextChunk != null && DirectoryReference.Exists(Paks) && DirectoryReference.EnumerateFiles(Paks, Layout.LateTextChunk + "-*.pak", SearchOption.TopDirectoryOnly).Any() ? Layout.LateTextChunk : null;
		foreach (KeyValuePair<string, string> Tier in Layout.TierChunks.Where(x => DirectoryReference.Exists(TierContainerFolder(SC.StageDirectory, SC.ShortProjectName, x.Value))))
		{
			Built.TierChunks[Tier.Key] = Tier.Value;
			Built.TierFiles[Tier.Value] = Layout.TierFiles.TryGetValue(Tier.Value, out HashSet<string> Files) ? Files : new HashSet<string>(StringComparer.OrdinalIgnoreCase);
		}
		foreach (KeyValuePair<string, string> Cold in Layout.ColdChunks.Where(x => DirectoryReference.Exists(TierColdFolder(SC.StageDirectory, SC.ShortProjectName, x.Key))))
		{
			Built.ColdChunks[Cold.Key] = Cold.Value;
		}
		Built.Localization = GetLocalizationChoice(SC);
		SaveLayoutRecord(Record, Built);
		Logger.LogInformation("Wasm: container layout recorded in {Record}: late text pak {Late}, tier containers {Tiers}, cold shader containers {Cold}", Record.MakeRelativeTo(SC.StageDirectory),
			Built.LateTextChunk ?? "none", String.Join(", ", Built.TierChunks.Select(x => x.Value + " " + x.Key + " (" + Built.TierFiles[x.Value].Count + " files)")),
			String.Join(", ", Built.ColdChunks.Select(x => x.Key + " " + x.Value)));
	}

	/// <summary>Writes a layout record: {"version": 1, "lateText", "tiers": {tier: chunk}, "tierFiles": {tier: [staged paths]}, "cold":
	/// {tier: chunk}, "setFolders": [names], "localization": choice}</summary>
	static void SaveLayoutRecord(FileReference Record, ContainerLayout Layout)
	{
		DirectoryReference.CreateDirectory(Record.Directory);
		using (FileStream Stream = new FileStream(Record.FullName, FileMode.Create, FileAccess.Write, FileShare.None))
		using (System.Text.Json.Utf8JsonWriter Writer = new System.Text.Json.Utf8JsonWriter(Stream))
		{
			Writer.WriteStartObject();
			Writer.WriteNumber("version", 1);
			Writer.WriteString("lateText", Layout.LateTextChunk);
			Writer.WriteStartObject("tiers");
			foreach (KeyValuePair<string, string> Tier in Layout.TierChunks.OrderBy(x => x.Value, StringComparer.Ordinal))
			{
				Writer.WriteString(Tier.Value, Tier.Key);
			}
			Writer.WriteEndObject();
			Writer.WriteStartObject("tierFiles");
			foreach (KeyValuePair<string, HashSet<string>> Tier in Layout.TierFiles.OrderBy(x => x.Key, StringComparer.Ordinal))
			{
				Writer.WriteStartArray(Tier.Key);
				foreach (string File in Tier.Value.OrderBy(x => x, StringComparer.Ordinal))
				{
					Writer.WriteStringValue(File);
				}
				Writer.WriteEndArray();
			}
			Writer.WriteEndObject();
			Writer.WriteStartObject("cold");
			foreach (KeyValuePair<string, string> Cold in Layout.ColdChunks.OrderBy(x => x.Key, StringComparer.Ordinal))
			{
				Writer.WriteString(Cold.Key, Cold.Value);
			}
			Writer.WriteEndObject();
			Writer.WriteStartArray("setFolders");
			foreach (string Folder in Layout.SetFolders)
			{
				Writer.WriteStringValue(Folder);
			}
			Writer.WriteEndArray();
			if (Layout.Localization != null)
			{
				Writer.WriteString("localization", Layout.Localization);
			}
			Writer.WriteEndObject();
		}
	}

	/// <summary>Records the texture set folders -WasmAddTextureSet made (an empty list once they are removed) in the stage's layout
	/// record, which a -skippak restage keeps; a stage without a record (an older packager) gets none, and its set folders are found
	/// by their names only (RemoveSetFolders)</summary>
	static void RecordSetFolders(DeploymentContext SC, List<string> Folders)
	{
		ContainerLayout Layout = ReadLayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		if (Layout != null)
		{
			Layout.SetFolders = Folders;
			SaveLayoutRecord(LayoutRecord(SC.StageDirectory, SC.ShortProjectName), Layout);
		}
	}

	/// <summary>The layout a stage's record says staging built, or null when the stage has none (a stage from an older packager)</summary>
	static ContainerLayout ReadLayoutRecord(DirectoryReference StageDirectory, string ShortProjectName)
	{
		FileReference Record = LayoutRecord(StageDirectory, ShortProjectName);
		if (!FileReference.Exists(Record))
		{
			return null;
		}
		ContainerLayout Layout = new ContainerLayout();
		using (System.Text.Json.JsonDocument Document = System.Text.Json.JsonDocument.Parse(System.IO.File.ReadAllText(Record.FullName)))
		{
			if (Document.RootElement.TryGetProperty("lateText", out System.Text.Json.JsonElement Late) && Late.ValueKind == System.Text.Json.JsonValueKind.String)
			{
				Layout.LateTextChunk = Late.GetString();
			}
			if (Document.RootElement.TryGetProperty("tiers", out System.Text.Json.JsonElement Tiers) && Tiers.ValueKind == System.Text.Json.JsonValueKind.Object)
			{
				foreach (System.Text.Json.JsonProperty Tier in Tiers.EnumerateObject())
				{
					Layout.TierChunks[Tier.Value.GetString()] = Tier.Name;
				}
			}
			if (Document.RootElement.TryGetProperty("tierFiles", out System.Text.Json.JsonElement TierFiles) && TierFiles.ValueKind == System.Text.Json.JsonValueKind.Object)
			{
				foreach (System.Text.Json.JsonProperty Tier in TierFiles.EnumerateObject().Where(x => x.Value.ValueKind == System.Text.Json.JsonValueKind.Array))
				{
					Layout.TierFiles[Tier.Name] = new HashSet<string>(Tier.Value.EnumerateArray().Select(x => x.GetString()), StringComparer.OrdinalIgnoreCase);
				}
			}
			if (Document.RootElement.TryGetProperty("cold", out System.Text.Json.JsonElement Cold) && Cold.ValueKind == System.Text.Json.JsonValueKind.Object)
			{
				foreach (System.Text.Json.JsonProperty Tier in Cold.EnumerateObject())
				{
					Layout.ColdChunks[Tier.Name] = Tier.Value.GetString();
				}
			}
			if (Document.RootElement.TryGetProperty("setFolders", out System.Text.Json.JsonElement SetFolders) && SetFolders.ValueKind == System.Text.Json.JsonValueKind.Array)
			{
				Layout.SetFolders = SetFolders.EnumerateArray().Select(x => x.GetString()).ToList();
			}
			if (Document.RootElement.TryGetProperty("localization", out System.Text.Json.JsonElement Localization) && Localization.ValueKind == System.Text.Json.JsonValueKind.String)
			{
				Layout.Localization = Localization.GetString();
			}
		}
		return Layout;
	}

	/// <summary>The chunks the cook assigned the project's content to, as staging reads them (CopyBuildToStagingDirectory
	/// CreatePaksUsingChunkManifests): the cook oplog's chunk assignment (the package store's ChunkAssignment op, which staging
	/// prefers), else Metadata/ChunkManifest/pakchunklist.txt on disk, else its copy in the package store (a cook to Zen that keeps
	/// it there only). (null, null) for a cook without chunks</summary>
	static (List<string> Chunks, string Source) ContentChunks(ProjectParams Params, DeploymentContext SC)
	{
		if (SC.PackageStoreData != null && SC.PackageStoreData.ChunkAssignment is AutomationScripts.Oplog.ChunkAssignmentOp Op)
		{
			List<string> Assigned = Op.Assignments.ContainerChunks.Select(x => Path.GetFileNameWithoutExtension(String.IsNullOrEmpty(x.Name) ? "pakchunk" + x.ContainerChunkId : x.Name)).ToList();
			return (Assigned, "the cook's chunk assignment in the package store");
		}
		if (SC.MetadataDir == null)
		{
			return (null, null);
		}
		DirectoryReference ManifestDir = DirectoryReference.Combine(SC.MetadataDir, "ChunkManifest");
		if (Params.bUseExtraFlavor)
		{
			ManifestDir = DirectoryReference.Combine(ManifestDir, "ExtraFlavor");
		}
		FileReference ChunkList = FileReference.Combine(ManifestDir, "pakchunklist.txt");
		string[] Lines = null;
		string Source = ChunkList.FullName;
		if (FileReference.Exists(ChunkList))
		{
			Lines = FileReference.ReadAllLines(ChunkList);
		}
		else
		{
			byte[] Stored = ReadPackageStoreFile(SC, ChunkList);
			if (Stored != null)
			{
				Lines = Encoding.UTF8.GetString(Stored).Split(new char[] { '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries);
				Source += " (its copy in the package store)";
			}
		}
		if (Lines == null)
		{
			return (null, null);
		}
		return (Lines.Select(x => x.Trim()).Where(x => x.Length > 0).Select(x => Path.GetFileNameWithoutExtension(x.Split(' ')[0])).ToList(), Source);
	}

	/// <summary>A cooked file a cook to Zen keeps in the package store only (a ZenCookedFiles entry with a chunk id), read from the
	/// store's oplog as CopyBuildToStagingDirectory GetChunkFromPackageStore does; null when the store does not list it</summary>
	static byte[] ReadPackageStoreFile(DeploymentContext SC, FileReference File)
	{
		PackageStoreData Store = SC.PackageStoreData;
		if (Store == null || Store.ZenServerStore == null || Store.ZenCookedFiles == null)
		{
			return null;
		}
		string Wanted = File.FullName.Replace('\\', '/');
		ZenCookedFile Entry = Store.ZenCookedFiles.FirstOrDefault(x => x.ChunkId != IoHash.Zero && x.Filename != null && String.Equals(x.Filename.Replace('\\', '/'), Wanted, StringComparison.OrdinalIgnoreCase));
		if (Entry == null)
		{
			return null;
		}
		AutomationUtils.ZenRunContext.GetRobustHostNameAndPortStrings(Store.ZenServerStore.HostName, Store.ZenServerStore.HostPort, out string SocketHostNameAndPort, out string HttpHostNameAndPort);
		using (System.Net.Http.HttpClient Client = AutomationUtils.ZenUtils.CreateHttpClient(SocketHostNameAndPort))
		using (System.Net.Http.HttpRequestMessage Request = new System.Net.Http.HttpRequestMessage(System.Net.Http.HttpMethod.Get,
			String.Format("http://{0}/prj/{1}/oplog/{2}/{3}", HttpHostNameAndPort, Store.ZenServerStore.ProjectId, Store.ZenServerStore.OplogId, Entry.ChunkId)))
		{
			Request.Headers.Add("Accept", "application/octet-stream");
			using (System.Net.Http.HttpResponseMessage Response = Client.Send(Request))
			{
				if (!Response.IsSuccessStatusCode)
				{
					throw new AutomationException("Wasm: reading {0} from the package store (Zen at {1}) failed with {2}", File, SocketHostNameAndPort, (int)Response.StatusCode);
				}
				return Response.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult();
			}
		}
	}

	/// <summary>Whether the cook has chunks (staging's own test, CopyBuildToStagingDirectory DoesChunkPakManifestExist), so the pak
	/// rules that apply only to chunked builds (bOnlyChunkedBuilds: the tier containers) applied. Valid once staging has loaded the
	/// package store (PostStagingFileCopy): before that its chunk assignment and its copy of the chunk list are not read yet</summary>
	static bool IsChunkedBuild(ProjectParams Params, DeploymentContext SC)
	{
		return SC.PlatformUsesChunkManifests && ContentChunks(Params, SC).Chunks != null;
	}

	/// <summary>After the paks are made and the staged files copied: staging has loaded the package store by now, so the cook's chunks
	/// are known as staging used them. Checks what staging put into each tier container (CheckChunkContents), moves each tier's
	/// container out of the boot-time pak scan (MoveTierContainers) and, where the deferred tier's container took its files (a
	/// chunked build with [WasmDeferredTierContainer] on), removes the loose copies StageTierLoose staged for the case without one,
	/// so a stage holds the deferred tier's files once</summary>
	public override void PostStagingFileCopy(ProjectParams Params, DeploymentContext SC)
	{
		base.PostStagingFileCopy(Params, SC);
		ContainerLayout Layout = ReadContainerLayout(Params, SC);
		if (Params.SkipPak)
		{
			// a restage that reuses the paks: the kept containers follow the record of the staging that built and checked them, and a
			// container in Content/Paks under a tier chunk's name was never checked (that staging stopped, or predates the layout).
			// The tier and cold chunks are the record's, which describes the reused paks; the current rules only for a stage without a record
			// (PreStage refused paks that do not fit: RefuseReusedPaksThatDoNotFit)
			ContainerLayout Recorded = ReadLayoutRecord(SC.StageDirectory, SC.ShortProjectName);
			Layout = Recorded ?? Layout;
		}
		else
		{
			// what staging put into each tier container: only that tier's shader libraries, type and asset info and global shader map
			foreach (KeyValuePair<string, string> Tier in Layout.TierChunks)
			{
				System.Text.RegularExpressions.Regex Own = Tier.Value == "deferred" ? DeferredTierFile : ForwardTierFile;
				CheckChunkContents(SC, Tier.Key, (Staged) => Own.IsMatch(Path.GetFileName(Staged)), "the " + Tier.Value + " tier's shader files");
				Layout.TierFiles[Tier.Value] = ChunkStagedFiles(SC, Tier.Key);
			}
			MoveTierContainers(Params, SC, Layout);
			WriteLayoutRecord(SC, Layout);
		}
		if (SC.PlatformCookDir == null || !DirectoryReference.Exists(SC.PlatformCookDir))
		{
			return;
		}
		string DeferredContainer = Layout.TierChunk("deferred") ?? "the deferred tier's container";
		// (decided from the stage: the deferred container made now, or kept by a -skippak restage, which loads no package store)
		DirectoryReference DeferredFolder = TierContainerFolder(SC.StageDirectory, SC.ShortProjectName, "deferred");
		if (!DirectoryReference.Exists(DeferredFolder) || !DirectoryReference.EnumerateFiles(DeferredFolder, "*.pak", SearchOption.TopDirectoryOnly).Any())
		{
			if (DeferredLooseFiles(SC).Any())
			{
				if (Layout.TierChunk("deferred") != null && !Params.SkipPak && IsChunkedBuild(Params, SC))
				{
					Logger.LogWarning("Wasm: the deferred tier's container {Container} was not staged in a chunked build; its files stay loose", DeferredContainer);
				}
			}
			return;
		}
		// Only the loose copies the deferred container holds go: the files its paks' lists named when staging made it, as the layout
		// record keeps them (a -skippak restage reads the record, never the pak lists of whatever staging ran last); a deferred file
		// the container lacks, and every file of a stage whose record predates the file lists, stays loose, where the engine finds it
		HashSet<string> InContainer = Layout.TierFiles.TryGetValue("deferred", out HashSet<string> Held) ? Held : new HashSet<string>(StringComparer.OrdinalIgnoreCase);
		int Removed = 0;
		int Kept = 0;
		long Bytes = 0;
		foreach (FileReference Cooked in DeferredLooseFiles(SC))
		{
			FileReference Staged = FileReference.Combine(SC.StageDirectory, Cooked.MakeRelativeTo(SC.PlatformCookDir));
			if (!FileReference.Exists(Staged))
			{
				continue;
			}
			if (!InContainer.Contains(StagedRelativePath(Staged.MakeRelativeTo(SC.StageDirectory))))
			{
				Kept++;
				continue;
			}
			Bytes += new FileInfo(Staged.FullName).Length;
			FileReference.Delete(Staged);
			Removed++;
		}
		Logger.LogInformation("Wasm: per-tier delivery: the deferred tier's files are in its container {Container}; {Count} loose copies ({MiB:F2} MiB) removed from the stage, {Kept} not in the container kept loose",
			DeferredContainer, Removed, Bytes / 1048576.0, Kept);
	}

	/// <summary>Moves each tier's shader container that this staging made (its chunk's files in Content/Paks: .pak, .utoc, .ucas and any
	/// signature) to Content/TierPaks/(tier)/Paks. The engine mounts every container in Content/Paks at start, before its WebGPU RHI
	/// has picked the tier (and fallen back, when the device or the build lacks the deferred tier), so with both containers there
	/// every start mounted both and read the other tier's container header. Outside the scan, the RHI mounts the running tier's
	/// container itself once that decision is final (WebGPUDevice.cpp), and the page loads only that tier's (sw.js prefetchTier).
	/// A tier's folder is replaced only by a container this staging made; a -skippak restage, which reuses the paks, keeps it (its
	/// clean keeps every folder named Paks); a staging that made paks with the tier's section off removes it. (-prepak copies only
	/// the .pak and .sig files of Content/Paks, no IoStore container, so it brings no tier container either)</summary>
	static void MoveTierContainers(ProjectParams Params, DeploymentContext SC, ContainerLayout Layout)
	{
		bool bMadePaks = !Params.SkipPak;
		DirectoryReference Paks = DirectoryReference.Combine(SC.StageDirectory, SC.ShortProjectName, "Content", "Paks");
		foreach (string Tier in TierContainerSections.Select(x => x.Tier))
		{
			DirectoryReference Target = TierContainerFolder(SC.StageDirectory, SC.ShortProjectName, Tier);
			string Chunk = Layout.TierChunk(Tier);
			List<FileReference> Files = Chunk != null && DirectoryReference.Exists(Paks)
				? DirectoryReference.EnumerateFiles(Paks, "*", SearchOption.TopDirectoryOnly).Where(x => x.GetFileName().StartsWith(Chunk + "-", StringComparison.OrdinalIgnoreCase)).ToList()
				: new List<FileReference>();
			if (!Files.Any(x => x.HasExtension(".pak")))
			{
				// a cold chunk made without its tier's container holds only the tier's marker (no tier libraries, no cold code): checked,
				// then removed, so nothing of it stays in Content/Paks. The pak lists never name the shader groups IoStore writes into it,
				// so its .utoc is read first: a cold chunk that holds shader code stops staging instead of being deleted
				if (bMadePaks && Layout.ColdChunks.TryGetValue(Tier, out string Orphan) && DirectoryReference.Exists(Paks))
				{
					List<FileReference> OrphanFiles = DirectoryReference.EnumerateFiles(Paks, "*", SearchOption.TopDirectoryOnly).Where(x => x.GetFileName().StartsWith(Orphan + "-", StringComparison.OrdinalIgnoreCase)).ToList();
					if (OrphanFiles.Count > 0)
					{
						CheckChunkContents(SC, Orphan, (Staged) => IsTierColdMarker(Staged, SC.ShortProjectName, Tier), "the " + Tier + " tier's cold container marker");
						foreach (FileReference Toc in OrphanFiles.Where(x => x.HasExtension(".utoc")))
						{
							int ShaderChunks = ShaderChunkCount(Toc);
							if (ShaderChunks != 0)
							{
								throw new AutomationException("Wasm: the {0} tier's cold shader container {1} holds shader code ({2}), but this staging made no {0} tier container to mount it with. A library of that tier's format is in another container: remove the hot list of that format, or the pak rule or chunk assignment that moved the tier's libraries, and stage again without -skippak (this staging stopped part way: its tier containers may have moved without a layout record)",
									Tier, Toc.GetFileName(), ShaderChunks < 0 ? "its .utoc could not be read" : ShaderChunks + " shader code chunks");
							}
						}
						OrphanFiles.ForEach(FileReference.Delete);
						Logger.LogInformation("Wasm: the {Tier} tier's cold shader container {Chunk} removed: this staging made no tier container for it", Tier, Orphan);
					}
				}
				if (bMadePaks && DirectoryReference.Exists(Target.ParentDirectory))
				{
					// (no container of this tier from this staging: its section is off, or this cook has no chunks)
					DirectoryReference.Delete(Target.ParentDirectory, true);
					Logger.LogInformation("Wasm: the {Tier} tier's container folder from an earlier staging removed: this staging made none", Tier);
				}
				continue;
			}
			if (DirectoryReference.Exists(Target.ParentDirectory))
			{
				DirectoryReference.Delete(Target.ParentDirectory, true);
			}
			DirectoryReference.CreateDirectory(Target);
			long Bytes = 0;
			foreach (FileReference File in Files)
			{
				Bytes += new FileInfo(File.FullName).Length;
				System.IO.File.Move(File.FullName, FileReference.Combine(Target, File.GetFileName()).FullName, true);
			}
			Logger.LogInformation("Wasm: the {Tier} tier's shader container {Chunk} ({Count} files, {MiB:F2} MiB) moved to {Target}: the WebGPU RHI mounts it on that tier only",
				Tier, Chunk, Files.Count, Bytes / 1048576.0, Target.MakeRelativeTo(SC.StageDirectory));
			MoveTierCold(SC, Layout, Tier, Paks);
		}
	}

	/// <summary>The shader code and shader library chunks an IoStore container's .utoc lists (FIoStoreTocHeader: TocHeaderSize at byte 20,
	/// TocEntryCount at byte 24; the 12-byte chunk ids follow the header, the chunk type in byte 11, EIoChunkType ShaderCodeLibrary 8 and
	/// ShaderCode 9), or -1 when the file is not a .utoc this can read</summary>
	static int ShaderChunkCount(FileReference Toc)
	{
		byte[] Bytes = System.IO.File.ReadAllBytes(Toc.FullName);
		if (Bytes.Length < 28 || Encoding.ASCII.GetString(Bytes, 0, 16) != "-==--==--==--==-")
		{
			return -1;
		}
		int HeaderSize = BitConverter.ToInt32(Bytes, 20);
		int Entries = BitConverter.ToInt32(Bytes, 24);
		if (HeaderSize < 28 || Entries < 0 || (long)HeaderSize + (long)Entries * 12 > Bytes.Length)
		{
			return -1;
		}
		int Count = 0;
		for (int Index = 0; Index < Entries; Index++)
		{
			byte Type = Bytes[HeaderSize + Index * 12 + 11];
			if (Type == 8 || Type == 9)
			{
				Count++;
			}
		}
		return Count;
	}

	/// <summary>Stages the marker file of each mobile tier's cold shader container in use (ReadContainerLayout: [WasmForwardTierCold],
	/// [WasmDeferredTierCold] with a hot list for the tier), so the chunk exists for IoStore to write the never-listed groups into
	/// (-ShaderColdContainer needs an existing container). Without a hot list there are no cold groups and no marker</summary>
	static void StageTierColdMarkers(ProjectParams Params, DeploymentContext SC, ContainerLayout Layout)
	{
		foreach (KeyValuePair<string, string> Cold in Layout.ColdChunks)
		{
			// (a folder per stage directory: two stagings of the project at once never write the same source file). The pak rules match
			// a file's source path, so the source ends in the path the sections name (.../Content/WasmTierCold/<tier>.txt): only then
			// does the marker land in the cold chunk rather than the first chunk
			string StageKey = Convert.ToHexString(SHA1.HashData(Encoding.UTF8.GetBytes(SC.StageDirectory.FullName.ToLowerInvariant()))).Substring(0, 12);
			FileReference Marker = FileReference.Combine(SC.ProjectRoot, "Intermediate", "Wasm", "TierCold", StageKey, "Content", "WasmTierCold", Cold.Key + ".txt");
			DirectoryReference.CreateDirectory(Marker.Directory);
			System.IO.File.WriteAllText(Marker.FullName, "The " + Cold.Key + " tier's cold shader container (" + Cold.Value + ")\n");
			SC.StageFile(StagedFileType.UFS, Marker, new StagedFileReference(TierColdMarker(SC.ShortProjectName, Cold.Key)));
			Logger.LogInformation("Wasm: the {Tier} tier's cold shader container {Chunk} gets its marker {Marker}", Cold.Key, Cold.Value, TierColdMarker(SC.ShortProjectName, Cold.Key));
		}
	}

	/// <summary>Moves a tier's cold shader container that this staging made into Content/TierPaks/(tier)/Cold/Paks, after checking
	/// that staging put nothing but the tier's marker into it (CheckChunkContents): a container another rule or the cook filled would
	/// carry other files to one tier only</summary>
	static void MoveTierCold(DeploymentContext SC, ContainerLayout Layout, string Tier, DirectoryReference Paks)
	{
		if (!Layout.ColdChunks.TryGetValue(Tier, out string ColdChunk))
		{
			return;
		}
		List<FileReference> ColdFiles = DirectoryReference.EnumerateFiles(Paks, "*", SearchOption.TopDirectoryOnly).Where(x => x.GetFileName().StartsWith(ColdChunk + "-", StringComparison.OrdinalIgnoreCase)).ToList();
		if (!ColdFiles.Any(x => x.HasExtension(".pak")))
		{
			return;
		}
		string Marker = TierColdMarker(SC.ShortProjectName, Tier);
		// nothing but the tier's marker may be in it (the cold groups IoStore writes are in no pak list)
		CheckChunkContents(SC, ColdChunk, (Staged) => IsTierColdMarker(Staged, SC.ShortProjectName, Tier), "the " + Tier + " tier's cold container marker");
		DirectoryReference ColdTarget = TierColdFolder(SC.StageDirectory, SC.ShortProjectName, Tier);
		DirectoryReference.CreateDirectory(ColdTarget);
		long ColdBytes = 0;
		foreach (FileReference File in ColdFiles)
		{
			ColdBytes += new FileInfo(File.FullName).Length;
			System.IO.File.Move(File.FullName, FileReference.Combine(ColdTarget, File.GetFileName()).FullName, true);
		}
		Logger.LogInformation("Wasm: the {Tier} tier's cold shader container {Chunk} ({Count} files, {MiB:F2} MiB) moved to {Target}: mounted with the tier, its code loaded after the game is ready (marker {Marker})",
			Tier, ColdChunk, ColdFiles.Count, ColdBytes / 1048576.0, ColdTarget.MakeRelativeTo(SC.StageDirectory), Marker);
	}

	/// <summary>The deferred tier's cooked files StageTierLoose stages loose (its libraries, type and asset info, global shader map;
	/// not its pipeline list, which StagePipelineLists stages from the project's Build folder)</summary>
	static IEnumerable<FileReference> DeferredLooseFiles(DeploymentContext SC)
	{
		return DirectoryReference.EnumerateFiles(SC.PlatformCookDir, "*", SearchOption.AllDirectories)
			.Where(x => DeferredTierFile.IsMatch(x.GetFileName()) && !(SC.MetadataDir != null && x.IsUnderDirectory(SC.MetadataDir)) && !InCookMetadata(SC, x));
	}

	/// <summary>Whether a cooked file is in a Metadata folder of the cook (the cooker's own data, never staged loose): tested on its
	/// path under the cook folder, so a project or engine that sits under a folder named Metadata is not taken for one</summary>
	static bool InCookMetadata(DeploymentContext SC, FileReference File)
	{
		return ("/" + File.MakeRelativeTo(SC.PlatformCookDir).Replace('\\', '/')).Contains("/Metadata/");
	}

	/// <summary>The WebGPU features the cooked textures need, for the page's compatibility check (ue-texture-formats, from
	/// RequiredTextureFeatures); a cook flavor with another texture set names its own</summary>
	protected virtual string CookedTextureFeatures(string Configured)
	{
		return Configured;
	}

	string ApplyCookedTextureFeatures(string Page)
	{
		System.Text.RegularExpressions.Regex Meta = new System.Text.RegularExpressions.Regex("<meta name=\"ue-texture-formats\" content=\"([^\"]*)\">");
		System.Text.RegularExpressions.Match Match = Meta.Match(Page);
		if (!Match.Success)
		{
			return Page;
		}
		string Features = CookedTextureFeatures(System.Net.WebUtility.HtmlDecode(Match.Groups[1].Value));
		return Meta.Replace(Page, ("<meta name=\"ue-texture-formats\" content=\"" + System.Net.WebUtility.HtmlEncode(Features) + "\">").Replace("$", "$$"), 1);
	}

	/// <summary>The project's pipeline prewarm lists (Build/Wasm/PipelinePrewarm/PipelinePrewarm-&lt;shader format&gt;.jsonl,
	/// made by Build/Tools/web/pipeline_list.py from a -WebGPUPipelineRecord run), staged loose in the project's Content folder,
	/// where WasmPage's WasmPipelinePrewarm.cpp reads the running tier's list at the end of engine init. Loose, so each tier
	/// fetches only its own list (the desktop and deferred tiers' names match LooseTierFile). A list or pack of a tier the project
	/// does not cook (bTargetDesktopTier, bTargetMobileDeferredTier off) is left out: no player runs that tier</summary>
	static void StagePipelineLists(ProjectParams Params, DeploymentContext SC)
	{
		DirectoryReference Lists = DirectoryReference.Combine(SC.ProjectRoot, "Build", "Wasm", "PipelinePrewarm");
		if (!DirectoryReference.Exists(Lists))
		{
			return;
		}
		(bool bDesktopTier, bool bDeferredTier, bool bWebGL2Tier) = TargetedTiers(Params, SC);
		Func<FileReference, bool> Untargeted = (File) =>
		{
			string Tier = DesktopTierFile.IsMatch(File.GetFileName()) && !bDesktopTier ? "desktop"
				: DeferredTierFile.IsMatch(File.GetFileName()) && !bDeferredTier ? "deferred"
				: WebGL2TierFile.IsMatch(File.GetFileName()) && !bWebGL2Tier ? "webgl2" : null;
			if (Tier != null)
			{
				Logger.LogInformation("Wasm: {Name} not staged: the project does not cook the {Tier} tier", File.GetFileName(), Tier);
			}
			return Tier != null;
		};
		foreach (FileReference File in DirectoryReference.EnumerateFiles(Lists, "PipelinePrewarm-*.jsonl").Where(x => !Untargeted(x)))
		{
			SC.StageFile(StagedFileType.NonUFS, File, new StagedFileReference($"{Params.ShortProjectName}/Content/{File.GetFileName()}"));
			Logger.LogInformation("Wasm: pipeline prewarm list {Name} ({Lines} pipelines) staged", File.GetFileName(), System.IO.File.ReadLines(File.FullName).Count(x => x.Length > 0));
		}
		// The page's prewarm packs (Build/Tools/web/prewarm_pack.py, WebGPUPrewarm-<shader format>.json): Build/Template/wasm-prewarm.js
		// fetches the running tier's pack while the game downloads and creates its shader modules and pipelines on the GPU device
		// the engine then takes. A pack names the build it was captured on, and the page ignores a pack from another build
		foreach (FileReference File in DirectoryReference.EnumerateFiles(Lists, "WebGPUPrewarm-*.json").Where(x => !Untargeted(x)))
		{
			SC.StageFile(StagedFileType.NonUFS, File, new StagedFileReference($"{Params.ShortProjectName}/Content/{File.GetFileName()}"));
			Logger.LogInformation("Wasm: page prewarm pack {Name} ({KiB} KiB) staged", File.GetFileName(), new FileInfo(File.FullName).Length / 1024);
		}
	}

	/// <summary>The desktop tier's own files: its shader libraries and shader type info (-SF_WEBGPU_SM5-), its global shader
	/// map (GlobalShaderCache-SP_WEBGPU_SM5.bin) and anything else cooked per SP_WEBGPU_SM5 (a pipeline list)</summary>
	static readonly System.Text.RegularExpressions.Regex DesktopTierFile = new System.Text.RegularExpressions.Regex(@"[-_.]S[FP]_WEBGPU_SM5(?:[-_.]|$)", System.Text.RegularExpressions.RegexOptions.IgnoreCase);

	/// <summary>The mobile deferred tier's own files, as the desktop tier's: -SF_WEBGPU_ES3_1_DEFERRED- libraries and shader type
	/// info, GlobalShaderCache-SP_WEBGPU_ES3_1_DEFERRED.bin, PipelinePrewarm-SF_WEBGPU_ES3_1_DEFERRED.jsonl. The forward tier's
	/// names (SF_WEBGPU_ES3_1, a prefix of SF_WEBGPU_ES3_1_DEFERRED) never match, since _DEFERRED is required; a pattern for the
	/// forward tier's own files would need an end anchor (ES3_1 followed by '-', '.' or the end, not '_')</summary>
	static readonly System.Text.RegularExpressions.Regex DeferredTierFile = new System.Text.RegularExpressions.Regex(@"[-_.]S[FP]_WEBGPU_ES3_1_DEFERRED(?:[-_.]|$)", System.Text.RegularExpressions.RegexOptions.IgnoreCase);

	/// <summary>The forward tier's own loose files: its pipeline list and prewarm pack (PipelinePrewarm-SF_WEBGPU_ES3_1.jsonl,
	/// WebGPUPrewarm-SF_WEBGPU_ES3_1.json). The name must end at the format (ES3_1 followed by '-', '.' or the end), since
	/// SF_WEBGPU_ES3_1 is a prefix of SF_WEBGPU_ES3_1_DEFERRED</summary>
	static readonly System.Text.RegularExpressions.Regex ForwardTierFile = new System.Text.RegularExpressions.Regex(@"[-_.]S[FP]_WEBGPU_ES3_1(?:[-.]|$)", System.Text.RegularExpressions.RegexOptions.IgnoreCase);

	/// <summary>The WebGL2 fallback tier's own files: its shader libraries (-SF_WEBGL2-) and global shader map
	/// (GlobalShaderCache-SP_WEBGL2.bin), staged loose so WebGPU visitors download 0 bytes of WebGL2 shaders</summary>
	static readonly System.Text.RegularExpressions.Regex WebGL2TierFile = new System.Text.RegularExpressions.Regex(@"[-_.]S[FP]_WEBGL2(?:[-_.]|$)", System.Text.RegularExpressions.RegexOptions.IgnoreCase);

	/// <summary>The cooked files of the tiers staged loose, outside the containers: the desktop tier's, the WebGL2 fallback tier's,
	/// and the deferred tier's where [WasmDeferredTierContainer] does not take them (StageTierLoose, PostStagingFileCopy)</summary>
	static bool LooseTierFile(string Name)
	{
		return DesktopTierFile.IsMatch(Name) || DeferredTierFile.IsMatch(Name) || WebGL2TierFile.IsMatch(Name);
	}

	/// <summary>Per-tier delivery. The desktop tier's files leave the containers and are staged loose, and so are the deferred
	/// tier's where it has no container of its own (a build without chunks, or [WasmDeferredTierContainer] off), so a forward-tier
	/// player never fetches them (nor a deferred player the desktop tier's, nor a desktop player the deferred tier's): the page's
	/// data cache (sw.js) prefetches only Content/Paks and the picked tier's start-up files, and the engine opens a loose file only
	/// on the tier that reads it (RenderCore ShouldLookForLooseCookedChunks on Wasm: a library the containers do not hold is opened
	/// from the loose file, through the page's fetch backend). In a chunked build the deferred tier's files go to its container
	/// instead (pak rules), where the IoStore shader archive reads them on demand; whether staging made that container is only
	/// known after the paks (the package store's chunk assignment is read later than this hook), so its files are staged loose here
	/// too and PostStagingFileCopy removes the loose copies when the container took them</summary>
	// The cooked files are staged (UFS) after this hook runs, so they are staged loose here from the cook folder, and
	// [WasmDesktopTierLoose] and [WasmDeferredTierLoose] in Engine/Platforms/Wasm/Config/BaseWasmPakFileRules.ini keep their
	// UFS copies out of the paks and containers (keep the two in step: a file the rules exclude but this misses is not staged at all)
	static void StageTierLoose(ProjectParams Params, DeploymentContext SC)
	{
		if (SC.PlatformCookDir == null || !DirectoryReference.Exists(SC.PlatformCookDir))
		{
			return;
		}
		int DesktopCount = 0, DeferredCount = 0, WebGL2Count = 0;
		long DesktopBytes = 0, DeferredBytes = 0, WebGL2Bytes = 0;
		foreach (FileReference File in DirectoryReference.EnumerateFiles(SC.PlatformCookDir, "*", SearchOption.AllDirectories))
		{
			if (!LooseTierFile(File.GetFileName()) || (SC.MetadataDir != null && File.IsUnderDirectory(SC.MetadataDir)) || InCookMetadata(SC, File))
			{
				continue;
			}
			bool bDeferred = DeferredTierFile.IsMatch(File.GetFileName());
			bool bWebGL2 = WebGL2TierFile.IsMatch(File.GetFileName());
			// (ShaderAssetInfo-*.assetinfo.json: the cooker's shader-to-asset map, which only editor tools read; the game never opens it)
			if ((bDeferred || bWebGL2) && File.GetFileName().EndsWith(".assetinfo.json", StringComparison.OrdinalIgnoreCase))
			{
				continue;
			}
			SC.StageFile(StagedFileType.NonUFS, File, new StagedFileReference(File.MakeRelativeTo(SC.PlatformCookDir)));
			long Size = new FileInfo(File.FullName).Length;
			if (bDeferred)
			{
				DeferredCount++;
				DeferredBytes += Size;
			}
			else if (bWebGL2)
			{
				WebGL2Count++;
				WebGL2Bytes += Size;
			}
			else
			{
				DesktopCount++;
				DesktopBytes += Size;
			}
		}
		Logger.LogInformation("Wasm: per-tier delivery: {DesktopCount} desktop-tier files ({DesktopMiB:F2} MiB), {DeferredCount} deferred-tier files ({DeferredMiB:F2} MiB), and {WebGL2Count} webgl2-tier files ({WebGL2MiB:F2} MiB) staged loose, outside the containers",
			DesktopCount, DesktopBytes / 1048576.0, DeferredCount, DeferredBytes / 1048576.0, WebGL2Count, WebGL2Bytes / 1048576.0);
	}

	/// <summary>UECommandLine.txt is one of the page's own files (wasm-loader.js reads the map and the project's arguments from it),
	/// so every visitor of the site can read it: generic UAT writes -cmdline=... into it as given. Package says so, and warns about
	/// an argument whose name reads like a credential (ISEC-11867; release_scan.py, which check_stage.py and deploy.py run, finds
	/// secret-shaped values, not every private one). The values are not logged</summary>
	/// <param name="StageDirectory">The staged Wasm folder</param>
	static void WarnPublicCommandLine(DirectoryReference StageDirectory)
	{
		FileReference CommandLine = FileReference.Combine(StageDirectory, "UECommandLine.txt");
		if (!FileReference.Exists(CommandLine))
		{
			return;
		}
		string Text = FileReference.ReadAllText(CommandLine);
		int Count = Text.Split((char[])null, StringSplitOptions.RemoveEmptyEntries).Length;
		Logger.LogInformation("Wasm: UECommandLine.txt ({Count} arguments) is served with the page: every visitor can read it", Count);
		foreach (System.Text.RegularExpressions.Match Argument in System.Text.RegularExpressions.Regex.Matches(Text,
			@"(?:^|\s)""?[-/]([A-Za-z0-9_.]*(?:token|secret|passw|apikey|api_key|auth|ticket|credential|session|cookie)[A-Za-z0-9_.]*)=",
			System.Text.RegularExpressions.RegexOptions.IgnoreCase))
		{
			Logger.LogWarning("Wasm: UECommandLine.txt passes -{Name}=...: the staged command line (-cmdline=) is public on the web, served to every visitor of the page; pass a credential another way",
				Argument.Groups[1].Value);
		}
	}

	public override void Package(ProjectParams Params, DeploymentContext SC, int WorkingCL)
	{
		// The lists describe the stage the last Package finished; this one changes it, under the stage's lock, and writes them
		// again from the folder (leaving out the temporary files, *.tmp, of a writer that stopped). With -archive it also writes
		// beside the folder -archive copies into (below): that folder's lock first, so a refusal leaves both as they were
		HoldStageLock(SC, "-package");
		if (Params.Archive)
		{
			HoldArchiveLock(SC, "-package");
		}
		RequireStagedPage(SC, "-package");
		WarnPublicCommandLine(SC.StageDirectory);
		DeletePageLists(SC.StageDirectory);
		RemoveUnloadedFiles(SC.StageDirectory, Params.ShortProjectName);
		ApplyRelayout(Params, SC);
		SplitDebugFiles(SC.StageDirectory, Params.SkipStage);
		CheckPsyms(SC.StageDirectory, SC.DebugStageDirectory);
		// -archive copies only the stage folder, to SC.ArchiveDirectory: <archive>/<platform>, or <archive> itself when a folder in
		// the archive path already starts with the platform's name (DeploymentContext). The debug files go beside it as
		// <that folder>-Debug, and the launchers next to it serve it by its name
		if (Params.Archive && !String.IsNullOrEmpty(Params.ArchiveDirectoryParam) && SC.ArchiveDirectory != null)
		{
			// HoldArchiveLock, above, refused an -archive folder whose outputs overlap the stage's (RefuseArchiveOverlap)
			DirectoryReference DebugDirectory = DebugFolderOf(SC.StageDirectory);
			DirectoryReference ArchiveDebug = DebugFolderOf(SC.ArchiveDirectory);
			if (DirectoryReference.Exists(ArchiveDebug))
			{
				DirectoryReference.Delete(ArchiveDebug, true);
			}
			if (DirectoryReference.Exists(DebugDirectory))
			{
				foreach (FileReference File in DirectoryReference.EnumerateFiles(DebugDirectory, "*", SearchOption.AllDirectories))
				{
					FileReference Target = FileReference.Combine(ArchiveDebug, File.MakeRelativeTo(DebugDirectory));
					DirectoryReference.CreateDirectory(Target.Directory);
					FileReference.Copy(File, Target, true);
				}
				Logger.LogInformation("Wasm: debug files archived to {ArchiveDebug}", ArchiveDebug);
			}
			WriteLaunchers(Params, SC);
		}
		RemoveOrphanSiblings(SC.StageDirectory);
		// Package runs with a DeploymentContext of its own: the layout (the late text pak's chunk) comes from the record staging wrote,
		// or, for a stage without one, from the pak rules
		ContainerLayout Layout = ReadLayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		if (Layout == null)
		{
			Logger.LogWarning("Wasm: the stage has no {Record} (staged by an older packager): the late text pak is tagged from the pak rules as they read now", LayoutRecordName);
			Layout = ReadContainerLayout(Params, SC);
		}
		WriteTiers(Params, SC);
		AddTextureSet(Params, SC);
		bool bContainerPieces = HasPackageSwitch(Params, "WasmContainerPieces");
		Dictionary<string, List<ContainerPiece>> Pieces = WriteContainerPieces(SC.StageDirectory, bContainerPieces, Layout);
		WriteManifest(SC.StageDirectory, Layout);
		// In Test and Shipping every file at Brotli quality 11 with a
		// 24-bit window (14 MB less than q5 on one 300 MB wasm; 5.8 MB less on a 210 MB container, about 10 min more staging);
		// Development everything at quality 5 for restage speed
		bool bRelease = Params.ClientConfigsToBuild.Contains(UnrealTargetConfiguration.Shipping) || Params.ClientConfigsToBuild.Contains(UnrealTargetConfiguration.Test);
		// The qualities come from the project settings (BrotliQualityRelease, BrotliQualityDevelopment)
		PageSettings Settings = PageSettings.Read(Params, SC);
		int Quality = bRelease ? Math.Clamp(Settings.GetInt("BrotliQualityRelease", 11), 1, 11) : Math.Clamp(Settings.GetInt("BrotliQualityDevelopment", 5), 1, 11);
		// -WasmNoBrotli: no .br siblings, for a host that compresses the files itself or a stage step of the project's that writes
		// its own (the pass is the longest part of a Shipping package: several minutes for a 300 MB wasm at quality 11). The page
		// and its data cache then load the raw files
		if (HasPackageSwitch(Params, "WasmNoBrotli"))
		{
			RemoveBrotliSiblings(SC.StageDirectory);
		}
		else
		{
			WriteBrotliSiblings(SC.StageDirectory, bRelease, Quality, Pieces.Keys.ToHashSet(StringComparer.Ordinal));
		}
		WriteCacheList(SC.StageDirectory, Pieces, Layout);
		LogServeHint();
	}

	/// <summary>An archived package plays from a double click: the page needs a web server (a file:// page cannot load the game),
	/// so the archive gets the engine's serve.py and a Play_(Game).bat / play-(game).sh beside the page folder. They serve the
	/// page on the game's own local port (a stable origin keeps the browser's cached copy), open it in the default browser and
	/// stop once its tab has been closed (serve.py --exit-after-session). They need Python 3; nothing goes into the page folder itself, which is what a host serves</summary>
	static void WriteLaunchers(ProjectParams Params, DeploymentContext SC)
	{
		// The page's folder as archived and the folder that holds it: the launchers go beside the page, never inside it
		DirectoryReference ArchiveRoot = SC.ArchiveDirectory.ParentDirectory;
		if (ArchiveRoot == null)
		{
			Logger.LogWarning("Wasm: no launcher in the archive, the page was archived to a drive root: {Archive}", SC.ArchiveDirectory);
			return;
		}
		FileReference Serve = FileReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Tools", "web", "serve.py");
		if (!FileReference.Exists(Serve))
		{
			Logger.LogWarning("Wasm: no launcher in the archive, the engine's web server is missing: {Serve}", Serve);
			return;
		}
		string Game = Params.ShortProjectName;
		string PageFolder = SC.ArchiveDirectory.GetDirectoryName();
		// The folder's name goes into the launchers' command lines (a .bat and a POSIX shell script): only a plain name, so no
		// shell or batch syntax ($, `, %, quotes, ...) can reach them. Checked before anything is written into the archive
		if (!System.Text.RegularExpressions.Regex.IsMatch(PageFolder, @"^[A-Za-z0-9._ -]+$"))
		{
			Logger.LogWarning("Wasm: no launcher in the archive: its folder name {Folder} has characters a launcher cannot quote safely (use letters, digits, '.', '_', '-' or spaces)", PageFolder);
			return;
		}
		DirectoryReference.CreateDirectory(ArchiveRoot);
		// The engine's serve.py is read-only in a Perforce workspace and the copy keeps that, so make it writeable both before
		// the copy (an earlier package's copy) and after, or the next package into this folder cannot replace it
		FileReference ServeCopy = FileReference.Combine(ArchiveRoot, "serve.py");
		if (FileReference.Exists(ServeCopy))
		{
			FileReference.MakeWriteable(ServeCopy);
		}
		FileReference.Copy(Serve, ServeCopy, true);
		FileReference.MakeWriteable(ServeCopy);
		// The launchers' names carry the page folder when it isn't the platform's own (sibling archives such as Wasm/Release and
		// Wasm/Shipping share a parent and would otherwise overwrite each other's launchers)
		string LauncherSuffix = String.Equals(PageFolder, SC.FinalCookPlatform, StringComparison.OrdinalIgnoreCase) ? "" : "_" + PageFolder;
		// The game's own port, the same on every launch: the page's data cache (sw.js, Cache Storage) belongs to the origin, port
		// included, and with a free port each time (--port 0) every launch downloaded the whole game again. 8910-8989 from the
		// game's name (FNV-1a; 8900 is -run's), and the next 9 when it is busy (serve.py --port-tries), so two games rarely share
		// an origin (they would each prune the other's cached files). The cook flavor (Wasm_ASTC: its archive is a Wasm_ASTC
		// folder, so it has no page folder suffix) and the page folder's suffix are in the hash too, so sibling archives of one
		// game (Wasm and Wasm_ASTC, Release and Shipping) get origins of their own; the plain Wasm archive keeps the port it had
		string Flavor = String.Equals(SC.FinalCookPlatform, "Wasm", StringComparison.OrdinalIgnoreCase) ? "" : "_" + SC.FinalCookPlatform;
		uint Hash = 2166136261;
		foreach (char C in (Game + Flavor + LauncherSuffix).ToLowerInvariant())
		{
			Hash = unchecked((Hash ^ C) * 16777619u);
		}
		int LauncherPort = 8910 + (int)(Hash % 80);
		string ServeArgs = $"--root \"{PageFolder}\" --port {LauncherPort} --port-tries 10 --open \"index.html?ue-session=1\" --exit-after-session 10";

		// Without Python on PATH, the launchers fall back to the Python of an Unreal Engine registered on the computer they run on
		// (source builds and launcher installs). Looked up at run time, so the archive carries no path from the packaging machine
		const string PyCheck = "%PY% -c \"import sys; sys.exit(sys.version_info < (3, 8))\" >nul 2>nul";
		string Bat = String.Join("\r\n", new[]
		{
			"@echo off",
			$"rem Plays {Game} in the default browser: serves the {PageFolder} folder next to this file on local port {LauncherPort} and opens",
			"rem the page. The server stops about 10 seconds after the game's tab is closed. Needs Python 3 (py or python on PATH,",
			"rem else the Python of an Unreal Engine installed on this computer).",
			"setlocal EnableExtensions",
			"rem a variable named ERRORLEVEL would hide the real exit code below",
			"set \"ERRORLEVEL=\"",
			"rem pushd, not cd: it can enter a folder on a network share (a UNC path) by mapping a drive letter until popd",
			"pushd \"%~dp0\" || (pause & exit /b 1)",
			"if not exist serve.py (echo serve.py is missing next to %~nx0 & pause & popd & exit /b 1)",
			"rem each candidate must actually run: without Python installed, Windows' python.exe is a store stub that does not run Python",
			"set \"PY=py -3\"", PyCheck, "if not errorlevel 1 goto run",
			"set \"PY=python\"", PyCheck, "if not errorlevel 1 goto run",
			"set \"PY=python3\"", PyCheck, "if not errorlevel 1 goto run",
			"set \"ENGPY=\"",
			"for /f \"tokens=2,*\" %%a in ('reg query \"HKCU\\SOFTWARE\\Epic Games\\Unreal Engine\\Builds\" 2^>nul ^| findstr /c:\"REG_SZ\"') do call :engine \"%%b\"",
			"for /f \"tokens=2,*\" %%a in ('reg query \"HKLM\\SOFTWARE\\EpicGames\\Unreal Engine\" /s /v InstalledDirectory 2^>nul ^| findstr /c:\"REG_SZ\"') do call :engine \"%%b\"",
			"if not defined ENGPY goto nopython",
			"set PY=%ENGPY%", PyCheck, "if not errorlevel 1 goto run",
			":nopython",
			"echo Python 3.8 or newer is needed to serve the game on this computer: https://www.python.org/downloads/",
			"pause",
			"popd",
			"exit /b 1",
			":run",
			$"%PY% -I -B serve.py {ServeArgs}",
			"set \"RC=%errorlevel%\"",
			"if not \"%RC%\"==\"0\" pause",
			"popd",
			"exit /b %RC%",
			":engine",
			"if defined ENGPY exit /b 0",
			"set \"E=%~1\"",
			"set \"E=%E:/=\\%\"",
			// an installed engine's Python: Python3\(version)\Win64 (side-by-side engines) or Python3\Win64 (older engines)
			"for /d %%D in (\"%E%\\Engine\\Binaries\\ThirdParty\\Python3\\*\") do if exist \"%%D\\Win64\\python.exe\" set ENGPY=\"%%D\\Win64\\python.exe\"",
			"if not defined ENGPY for /d %%D in (\"%E%\\Engine\\Binaries\\ThirdParty\\Python3\\Win*\") do if exist \"%%D\\python.exe\" set ENGPY=\"%%D\\python.exe\"",
			"exit /b 0",
			"",
		});
		string Sh = String.Join("\n", new[]
		{
			"#!/bin/sh",
			$"# Plays {Game} in the default browser: serves the {PageFolder} folder next to this file on local port {LauncherPort} and opens",
			"# the page. The server stops about 10 seconds after the game's tab is closed. Needs Python 3.8 or newer (on PATH, else the Python",
			$"# of an Unreal Engine installed on this computer). Run it with 'sh play-{Game.ToLowerInvariant()}{LauncherSuffix}.sh' (an archive",
			"# made on Windows cannot mark it executable).",
			"case \"$0\" in */*) cd \"${0%/*}\" || exit 1;; esac",
			"# each candidate must actually run Python 3.8 or newer, like the .bat launcher's check",
			"ok() { \"$1\" -c 'import sys; sys.exit(sys.version_info < (3, 8))' >/dev/null 2>&1; }",
			"PY=",
			"for N in python3 python; do P=$(command -v \"$N\") && ok \"$P\" && { PY=$P; break; }; done",
			"if [ -z \"$PY\" ]; then",
			"  case \"$(uname -s)\" in Darwin) H=Mac; C=\"$HOME/Library/Application Support/Epic\";; *) H=Linux; C=\"${XDG_CONFIG_HOME:-$HOME/.config}/Epic\";; esac",
			"  PY=$( { sed -n 's/^[^=;[]*=//p' \"$C/UnrealEngine/Install.ini\" 2>/dev/null; sed -n 's/.*\"InstallLocation\"[^\"]*\"\\([^\"]*\\)\".*/\\1/p' \"$C/UnrealEngineLauncher/LauncherInstalled.dat\" 2>/dev/null; } |",
			"    while IFS= read -r E; do for P in \"${E%/}\"/Engine/Binaries/ThirdParty/Python3/*/\"$H\"/bin/python3 \"${E%/}/Engine/Binaries/ThirdParty/Python3/$H/bin/python3\"; do if [ -x \"$P\" ] && ok \"$P\"; then echo \"$P\"; break 2; fi; done; done )",
			"fi",
			"if [ -z \"$PY\" ]; then echo \"Python 3.8 or newer is needed to serve the game on this computer: https://www.python.org/downloads/\"; exit 1; fi",
			$"exec \"$PY\" -I -B serve.py {ServeArgs}",
			"",
		});
		FileReference BatFile = FileReference.Combine(ArchiveRoot, $"Play_{Game}{LauncherSuffix}.bat");
		FileReference ShFile = FileReference.Combine(ArchiveRoot, $"play-{Game.ToLowerInvariant()}{LauncherSuffix}.sh");
		// Launchers from an earlier package may be read-only (a Perforce checkout, a copy from a read-only share)
		FileReference.MakeWriteable(BatFile);
		FileReference.MakeWriteable(ShFile);
		File.WriteAllText(BatFile.FullName, Bat, new UTF8Encoding(false));
		File.WriteAllText(ShFile.FullName, Sh, new UTF8Encoding(false));
		if (!OperatingSystem.IsWindows())
		{
			File.SetUnixFileMode(ShFile.FullName, File.GetUnixFileMode(ShFile.FullName) | UnixFileMode.UserExecute | UnixFileMode.GroupExecute | UnixFileMode.OtherExecute);
		}
		Logger.LogInformation("Wasm: launchers {Bat} and {Sh} (with serve.py) written to {Archive}", BatFile.GetFileName(), ShFile.GetFileName(), ArchiveRoot);
	}

	public override IProcessResult RunClient(ERunOptions ClientRunFlags, string ClientApp, string ClientCmdLine, ProjectParams Params)
	{
		throw new AutomationException("Wasm: -run needs the staged folder: BuildCookRun -platform=Wasm ... -stage -run");
	}

	/// <summary>BuildCookRun -run (and the editor's Launch on a browser) serves the staged folder with the engine's
	/// web server (Build/Tools/web/serve.py: cross-origin isolation, ranges, .br) on 127.0.0.1 and opens the page in the
	/// default browser with the run's arguments as ?args=. -WasmPort=N (default 8900); -WasmNoBrowser only serves;
	/// -WasmServeSeconds=N checks the page answers, serves N seconds and stops (scripted checks). Otherwise UAT waits until
	/// the server stops: when the game ends (with its exit code), 10 s after the page's tab is closed, or when stopped by hand
	/// with -WasmKeepServing. The page sends its console lines to the server, which prints them: they are the client output
	/// UAT reads, so -unattended finds its test-exit line as it does in a native client's log</summary>
	public override IProcessResult RunClient(ERunOptions ClientRunFlags, string ClientApp, string ClientCmdLine, ProjectParams Params, DeploymentContext SC)
	{
		RequireStageFolder(SC, "-run");
		string[] Args = Environment.GetCommandLineArgs();
		int Port = int.TryParse(ParseParamValue(Args, "WasmPort"), out int P) && P > 0 && P < 65536 ? P : 8900;
		// The editor's Wasm.LaunchOn passes these two through the environment (its launcher profile has no
		// field for platform switches); a switch on UAT's command line wins
		int ServeSeconds = int.TryParse(ParseParamValue(Args, "WasmServeSeconds") ?? Environment.GetEnvironmentVariable("UE59_WASM_SERVE_SECONDS"), out int S) ? S : 0;
		bool bOpenBrowser = !Args.Any(x => x.Equals("-WasmNoBrowser", StringComparison.OrdinalIgnoreCase))
			&& Environment.GetEnvironmentVariable("UE59_WASM_NO_BROWSER") != "1";

		FileReference Serve = FileReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Tools", "web", "serve.py");
		if (!FileReference.Exists(Serve))
		{
			throw new AutomationException("Wasm: the engine's web server is missing: {0}", Serve);
		}
		string PythonExe = GetPythonExe();
		string ServeArgs = String.Format("-I -B \"{0}\" --root \"{1}\" --port {2} --bind 127.0.0.1", Serve.FullName, SC.StageDirectory.FullName, Port);
		// The run ends with the page: the page holds a session request open (?ue-session=1) and the server exits 10 s after the
		// last one closes, so UAT, and the editor's Launch On task waiting on it, finish when the player closes the tab (a reload
		// reconnects within the 10 s), and when the game ends (--game-run: the page's console lines on the server's output, and
		// its exit code). Not with -WasmServeSeconds (a timed check) or -WasmKeepServing
		bool bEndWithPage = ServeSeconds <= 0 && !Args.Any(x => x.Equals("-WasmKeepServing", StringComparison.OrdinalIgnoreCase));
		if (bEndWithPage)
		{
			// Without a browser the run ends only when someone opens the page and closes it again: an unattended run would wait
			// for ever, so it stops here and says what to add
			if (!bOpenBrowser && Params.Unattended)
			{
				throw new AutomationException("Wasm: -run -unattended without a browser (-WasmNoBrowser, or UE59_WASM_NO_BROWSER=1 from the editor's Wasm.LaunchOn -NoBrowser) " +
					"would wait for a page nobody opens. Add -WasmServeSeconds=<seconds> to serve for a fixed time");
			}
			ServeArgs += " --exit-after-session 10 --game-run";
		}
		// -WasmNet=<profile> shapes the responses (serve.py --net: none, 300mbit, 50mbit, 10mbit, <mbit>:<rtt ms> or <mbit>/<rtt ms>)
		string Net = ParseParamValue(Args, "WasmNet");
		if (!String.IsNullOrWhiteSpace(Net))
		{
			if (!System.Text.RegularExpressions.Regex.IsMatch(Net, "^[A-Za-z0-9.:/]+$"))
			{
				throw new AutomationException("Wasm: -WasmNet={0} is not a profile (none, 300mbit, 50mbit, 10mbit, <mbit>:<rtt ms> or <mbit>/<rtt ms>)", Net);
			}
			ServeArgs += " --net " + Net;
		}
		else
		{
			Net = null;
		}
		// The browser: the Launch On device (Wasm@Chrome, Wasm@Edge, Wasm@Firefox; Wasm@LocalBrowser = the default
		// browser), or -WasmBrowser=<name>
		string Browser = ParseParamValue(Args, "WasmBrowser") ?? Params.DeviceNames.FirstOrDefault() ?? "LocalBrowser";
		// A run whose command has no Package step (-stage -run, -skipstage, -prestaged; the editor's Launch On adds -deploy, so
		// that step packages it), or a stage that a stopped package or web tool left without its lists: the run step finishes
		// the page the way Package does, under the stage's lock, checked again under it (a stage step, package or prewarm_pack.py
		// install deletes the lists before it changes the stage, so the run step is refused while one changes it). A stage with
		// its lists is served without the lock, and the locks go before the stage is served (the stage's, and the one -archive
		// took of the folder it copied into): a web tool may change a served stage (update_stage_binaries.py after a code-only
		// rebuild)
		if (!HasPageLists(SC.StageDirectory))
		{
			HoldStageLock(SC, "-run");
			if (!HasPageLists(SC.StageDirectory))
			{
				Logger.LogInformation("Wasm: the stage changed after its last package, or was never packaged: writing the page's file lists before serving it");
				Package(Params, SC, 0);
			}
		}
		ReleaseStageLock(SC.StageDirectory);
		if (SC.ArchiveDirectory != null)
		{
			ReleaseStageLock(SC.ArchiveDirectory);
		}
		IProcessResult Server = Run(PythonExe, ServeArgs, null, ClientRunFlags | ERunOptions.NoWaitForExit);

		// The run's own arguments go to the page as ?args= (the page puts them first; UE reads a map from the first token)
		// UAT's own switches for a native client (its -project= path, the messaging and crash hooks) mean nothing in a browser;
		// -unattended goes through (the game in the page runs unattended, as a native client does)
		string PageArgs = String.Join(" ", System.Text.RegularExpressions.Regex.Matches(ClientCmdLine ?? "", "(?:[^\\s\"]+|\"[^\"]*\")+")
			.Select(m => m.Value)
			.Where(a => !a.StartsWith("-project=", StringComparison.OrdinalIgnoreCase) && !a.Equals("-Messaging", StringComparison.OrdinalIgnoreCase)
				&& !a.Equals("-CrashForUAT", StringComparison.OrdinalIgnoreCase)));
		List<string> QueryParts = new List<string>();
		if (!String.IsNullOrWhiteSpace(PageArgs))
		{
			QueryParts.Add("args=" + Uri.EscapeDataString(PageArgs));
		}
		if (bEndWithPage)
		{
			QueryParts.Add("ue-session=1");
		}
		string Query = QueryParts.Count == 0 ? "" : "?" + String.Join("&", QueryParts);
		string Url = String.Format("http://127.0.0.1:{0}/index.html{1}", Port, Query);
		string NotServing = WaitForPage(String.Format("http://127.0.0.1:{0}/index.html", Port), 15, Server, FileReference.Combine(SC.StageDirectory, "index.html"), Port);
		if (NotServing != null)
		{
			Server.StopProcess();
			throw new AutomationException("Wasm: the web server for {0} is not serving on port {1} within 15 s: {2}. Pass -WasmPort=<port> for another port, or stop the other server", SC.StageDirectory, Port, NotServing);
		}
		Logger.LogInformation("Wasm: serving {Stage} at {Url}{Net}", SC.StageDirectory, Url, Net == null ? "" : " (network profile " + Net + ")");
		// Without a browser (-WasmNoBrowser) the chosen browser is still resolved and its command line logged
		try
		{
			OpenBrowser(Browser, Url, Params, bOpenBrowser);
		}
		catch (Exception)
		{
			Server.StopProcess();   // an unknown or missing browser ends the run: leave no server behind
			throw;
		}
		if (ServeSeconds > 0)
		{
			Thread.Sleep(TimeSpan.FromSeconds(ServeSeconds));
			Server.StopProcess();
			Server.ExitCode = 0;   // stopped on purpose: the run succeeded (a stopped process reports -1)
			Logger.LogInformation("Wasm: served for {Seconds} s, stopped", ServeSeconds);
		}
		return Server;
	}

	/// <summary>The engine's Python for the web tools on this host (the version PythonVersions.txt selects), else the one on PATH</summary>
	static string GetPythonExe()
	{
		FileReference Python = UnrealBuildTool.EnginePythonLocation.GetHostInterpreter();
		return (Python != null && FileReference.Exists(Python)) ? Python.FullName : (OperatingSystem.IsWindows() ? "python" : "python3");
	}

	/// <summary>The browsers Launch On offers by name, and where each is installed (Windows, Mac, Linux). The editor's
	/// device list (WasmLocalBrowserDevice.h FindBrowser) looks in the same places</summary>
	static readonly (string Name, string Exe, string[] Folders)[] KnownBrowsers = OperatingSystem.IsMacOS()
		? new[]
		{
			("Chrome", "Google Chrome", new[] { "/Applications/Google Chrome.app/Contents/MacOS", "%HOME%/Applications/Google Chrome.app/Contents/MacOS" }),
			("Edge", "Microsoft Edge", new[] { "/Applications/Microsoft Edge.app/Contents/MacOS", "%HOME%/Applications/Microsoft Edge.app/Contents/MacOS" }),
			("Firefox", "firefox", new[] { "/Applications/Firefox.app/Contents/MacOS", "%HOME%/Applications/Firefox.app/Contents/MacOS" }),
		}
		: OperatingSystem.IsLinux()
		? new[]
		{
			("Chrome", "google-chrome", new[] { "/usr/bin", "/usr/local/bin", "/opt/google/chrome" }),
			("Edge", "microsoft-edge", new[] { "/usr/bin", "/usr/local/bin", "/opt/microsoft/msedge" }),
			("Firefox", "firefox", new[] { "/usr/bin", "/usr/local/bin", "/snap/bin" }),
			("Chromium", "chromium", new[] { "/usr/bin", "/usr/local/bin", "/snap/bin" }),
		}
		: new[]
		{
			("Chrome", "chrome.exe", new[] { "%ProgramFiles%\\Google\\Chrome\\Application", "%ProgramFiles(x86)%\\Google\\Chrome\\Application", "%LOCALAPPDATA%\\Google\\Chrome\\Application" }),
			("Edge", "msedge.exe", new[] { "%ProgramFiles(x86)%\\Microsoft\\Edge\\Application", "%ProgramFiles%\\Microsoft\\Edge\\Application" }),
			("Firefox", "firefox.exe", new[] { "%ProgramFiles%\\Mozilla Firefox", "%ProgramFiles(x86)%\\Mozilla Firefox" }),
		};

	/// <summary>A Mac app's version (CFBundleShortVersionString) from the Info.plist beside Contents/MacOS, or null</summary>
	static string GetMacBundleVersion(string Exe)
	{
		string Plist = Path.Combine(Path.GetDirectoryName(Path.GetDirectoryName(Exe)), "Info.plist");
		if (!File.Exists(Plist))
		{
			return null;
		}
		try
		{
			// PlistBuddy reads both the XML and the binary plist forms
			string Output = RunForOutput("/usr/libexec/PlistBuddy", "-c", "Print :CFBundleShortVersionString", Plist)?.Trim();
			return !String.IsNullOrWhiteSpace(Output) ? Output : null;
		}
		catch (Exception)
		{
			return null;
		}
	}

	/// <summary>A Linux browser's version from its --version output ("Google Chrome 156.0.8078.80", "Mozilla Firefox 157.0.1"),
	/// or null</summary>
	static string GetLinuxBrowserVersion(string Exe)
	{
		try
		{
			string Output = RunForOutput(Exe, "--version");
			System.Text.RegularExpressions.Match VersionMatch = System.Text.RegularExpressions.Regex.Match(Output ?? "", @"\d+(\.\d+)+");
			return VersionMatch.Success ? VersionMatch.Value : null;
		}
		catch (Exception)
		{
			return null;
		}
	}

	/// <summary>The known browser that opens http links on Linux, from the desktop's default web browser (xdg-settings), or
	/// null when it is another browser or cannot be read</summary>
	static string GetLinuxDefaultBrowserName()
	{
		try
		{
			string Desktop = RunForOutput("xdg-settings", "get", "default-web-browser")?.Trim() ?? "";
			if (Desktop.StartsWith("google-chrome", StringComparison.OrdinalIgnoreCase)) { return "Chrome"; }
			if (Desktop.StartsWith("microsoft-edge", StringComparison.OrdinalIgnoreCase)) { return "Edge"; }
			if (Desktop.Contains("firefox", StringComparison.OrdinalIgnoreCase)) { return "Firefox"; }
			if (Desktop.Contains("chromium", StringComparison.OrdinalIgnoreCase)) { return "Chromium"; }
		}
		catch (Exception)
		{
		}
		return null;
	}

	/// <summary>A short-lived tool's standard output when it exits with 0 within 10 s, else null. Its standard error is read
	/// alongside and dropped (a tool that writes more of it than the pipe holds would otherwise block before its output is read)</summary>
	static string RunForOutput(string Exe, params string[] Arguments)
	{
		System.Diagnostics.ProcessStartInfo StartInfo = new System.Diagnostics.ProcessStartInfo(Exe)
		{
			RedirectStandardOutput = true,
			RedirectStandardError = true,
			UseShellExecute = false,
		};
		foreach (string Argument in Arguments)
		{
			StartInfo.ArgumentList.Add(Argument);
		}
		using (System.Diagnostics.Process Proc = System.Diagnostics.Process.Start(StartInfo))
		{
			Proc.ErrorDataReceived += (Sender, Line) => { };
			Proc.BeginErrorReadLine();
			System.Threading.Tasks.Task<string> Output = Proc.StandardOutput.ReadToEndAsync();
			if (!Proc.WaitForExit(10000))
			{
				try { Proc.Kill(true); } catch (Exception) { }
				return null;
			}
			// the output ends when the pipe closes, which a child of the tool that inherited it can hold open: bounded too, and the
			// stderr reader is not waited for (its lines are dropped)
			if (Proc.ExitCode != 0 || !Output.Wait(2000))
			{
				return null;
			}
			return Output.Result;
		}
	}

	/// <summary>The browser's executable where it is installed, or null</summary>
	static string FindBrowserExe((string Name, string Exe, string[] Folders) Known)
	{
		return Known.Folders.Select(f => Path.Combine(Environment.ExpandEnvironmentVariables(f), Known.Exe)).FirstOrDefault(File.Exists);
	}

	/// <summary>The known browser (KnownBrowsers) that opens http links for this user, from the shell's URL association, or
	/// null when it is another browser or cannot be read</summary>
	[System.Runtime.Versioning.SupportedOSPlatform("windows")]
	static string GetDefaultBrowserName()
	{
		try
		{
			using (Microsoft.Win32.RegistryKey Key = Microsoft.Win32.Registry.CurrentUser.OpenSubKey("Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\http\\UserChoice"))
			{
				string ProgId = Key?.GetValue("ProgId") as string ?? "";
				if (ProgId.StartsWith("ChromeHTML", StringComparison.OrdinalIgnoreCase)) { return "Chrome"; }
				if (ProgId.StartsWith("MSEdgeHTM", StringComparison.OrdinalIgnoreCase)) { return "Edge"; }
				if (ProgId.StartsWith("FirefoxURL", StringComparison.OrdinalIgnoreCase)) { return "Firefox"; }
			}
		}
		catch (Exception)
		{
		}
		return null;
	}

	/// <summary>Turnkey's devices: the default browser and each named browser found installed, the list the editor's target
	/// platform offers (WasmLocalBrowserDevice.h). Turnkey resolves -device=Wasm@(name) from it, which the editor's Launch On
	/// runs (VerifySdk) before it cooks, and the Platforms menu shows each one's status. A browser is always reachable and has
	/// no software of its own to update</summary>
	public override DeviceInfo[] GetDevices()
	{
		List<DeviceInfo> Devices = new List<DeviceInfo>();
		if (OperatingSystem.IsWindows() || OperatingSystem.IsMacOS() || OperatingSystem.IsLinux())
		{
			// Local Browser reports the version of the default browser when it is one of the known ones; otherwise none (Turnkey
			// parses any non-null version, so never ""). Mac has no registry URL association; its versions come from Info.plist
			string DefaultBrowser = OperatingSystem.IsWindows() ? GetDefaultBrowserName() : (OperatingSystem.IsLinux() ? GetLinuxDefaultBrowserName() : null);
			List<DeviceInfo> Named = new List<DeviceInfo>();
			string DefaultVersion = null;
			foreach (var Known in KnownBrowsers)
			{
				string Exe = FindBrowserExe(Known);
				if (Exe != null)
				{
					string Version = OperatingSystem.IsWindows() ? System.Diagnostics.FileVersionInfo.GetVersionInfo(Exe).ProductVersion
						: (OperatingSystem.IsMacOS() ? GetMacBundleVersion(Exe) : GetLinuxBrowserVersion(Exe));
					Version = String.IsNullOrWhiteSpace(Version) ? null : Version;
					Named.Add(new DeviceInfo(UnrealTargetPlatform.Wasm, Known.Name, Known.Name, Version, "Browser", false, true));
					if (Known.Name == DefaultBrowser)
					{
						DefaultVersion = Version;
					}
				}
			}
			string DefaultName = DefaultBrowser != null ? String.Format("Local Browser (default: {0})", DefaultBrowser) : "Local Browser (default)";
			Devices.Add(new DeviceInfo(UnrealTargetPlatform.Wasm, DefaultName, "LocalBrowser", DefaultVersion, "Browser", true, true));
			Devices.AddRange(Named);
		}
		return Devices.ToArray();
	}

	/// <summary>Opens the page: the default browser for LocalBrowser (on Linux, an installed Chromium-based default opens as that
	/// named browser); a named browser with its own profile under
	/// (Project)/Saved/Wasm/BrowserProfile/(name), so a run's site data (service worker, cache) stays out of the player's
	/// everyday profile and survives between runs. The command line goes to the log; bLaunch false only logs it</summary>
	static void OpenBrowser(string Browser, string Url, ProjectParams Params, bool bLaunch)
	{
		string Skipped = bLaunch ? "" : " (not started: -WasmNoBrowser)";
		if (String.IsNullOrWhiteSpace(Browser) || Browser.Equals("LocalBrowser", StringComparison.OrdinalIgnoreCase))
		{
			// A shell open cannot pass the switches a Chromium-based browser needs on Linux (below), so an installed one that is
			// the default opens as that named browser
			string LinuxDefault = OperatingSystem.IsLinux() ? GetLinuxDefaultBrowserName() : null;
			if (LinuxDefault != null && LinuxDefault != "Firefox" && FindBrowserExe(KnownBrowsers.First(x => x.Name == LinuxDefault)) != null)
			{
				OpenBrowser(LinuxDefault, Url, Params, bLaunch);
				return;
			}
			Logger.LogInformation("Wasm: default browser: {Url}{Skipped}", Url, Skipped);
			if (bLaunch)
			{
				System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(Url) { UseShellExecute = true });
			}
			return;
		}
		var Known = KnownBrowsers.FirstOrDefault(x => x.Name.Equals(Browser, StringComparison.OrdinalIgnoreCase));
		if (Known.Name == null)
		{
			throw new AutomationException("Wasm: unknown browser '{0}' (LocalBrowser, {1})", Browser, String.Join(", ", KnownBrowsers.Select(x => x.Name)));
		}
		string Exe = FindBrowserExe(Known);
		if (Exe == null)
		{
			throw new AutomationException("Wasm: {0} is not installed here (looked for {1} in {2})", Known.Name, Known.Exe, String.Join("; ", Known.Folders));
		}
		DirectoryReference ProfileDir = DirectoryReference.Combine(Params.RawProjectPath.Directory, "Saved", "Wasm", "BrowserProfile", Known.Name);
		string BrowserArgs = Known.Name == "Firefox"
			? String.Format("-no-remote -profile \"{0}\" \"{1}\"", ProfileDir.FullName, Url)
			: String.Format("--user-data-dir=\"{0}\" --no-first-run --no-default-browser-check{1} \"{2}\"", ProfileDir.FullName,
				// Chromium on Linux offers no WebGPU adapter unless it runs on Vulkan, and its Wayland backend cannot show a Vulkan
				// window, so the browser runs through X11 (XWayland on a Wayland desktop)
				OperatingSystem.IsLinux() ? " --ozone-platform=x11 --enable-features=Vulkan --use-angle=vulkan" : "", Url);
		Logger.LogInformation("Wasm: {Browser}: \"{Exe}\" {Args}{Skipped}", Known.Name, Exe, BrowserArgs, Skipped);
		if (bLaunch)
		{
			DirectoryReference.CreateDirectory(ProfileDir);
			System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(Exe, BrowserArgs) { UseShellExecute = false });
		}
	}

	/// <summary>Null once this run's own server answers the stage's index.html within the given seconds, else why not. Another
	/// server on the port (another workspace's run, an orphaned server) is not taken for this one: serve.py, which cannot bind the
	/// port then, has exited, or the page it answers is not this stage's</summary>
	static string WaitForPage(string Url, int Seconds, IProcessResult Server, FileReference StagePage, int Port)
	{
		// serve.py prints "serve: http://127.0.0.1:<port>/ from <root>" once it has bound the port: with its output captured, a
		// page is taken only after that line, so an answer from a server that held the port first (even an identical page) is not
		string Bound = $"://127.0.0.1:{Port}/ from ";
		// (a page that can't be read here is not compared: the run then only checks that serve.py is still running)
		byte[] Expected = null;
		try
		{
			Expected = FileReference.Exists(StagePage) ? FileReference.ReadAllBytes(StagePage) : null;
		}
		catch (Exception Ex)
		{
			Logger.LogWarning("Wasm: could not read {Page} to check the server on the port: {Message}", StagePage, Ex.Message);
		}
		using (System.Net.Http.HttpClient Client = new System.Net.Http.HttpClient { Timeout = TimeSpan.FromSeconds(2) })
		{
			DateTime End = DateTime.UtcNow.AddSeconds(Seconds);
			while (DateTime.UtcNow < End)
			{
				if (Server.HasExited)
				{
					return "the web server exited before it answered (is the port in use by another server?)";
				}
				string Output = Server.Output;
				if (Output != null && !Output.Contains(Bound))
				{
					Thread.Sleep(250);
					continue;
				}
				try
				{
					using (System.Net.Http.HttpResponseMessage Response = Client.GetAsync(Url).GetAwaiter().GetResult())
					{
						if ((int)Response.StatusCode == 200)
						{
							byte[] Body = Response.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult();
							if (Expected != null && !Body.AsSpan().SequenceEqual(Expected))
							{
								// serve.py may still be starting while another server holds the port: it exits shortly
								Thread.Sleep(500);
								return Server.HasExited
									? "another web server holds the port (it answers another page); serve.py could not bind it"
									: "the port answers a page that is not this stage's index.html (another web server holds it)";
							}
							return null;
						}
					}
				}
				catch (Exception)
				{
				}
				Thread.Sleep(250);
			}
		}
		return Server.HasExited ? "the web server exited before it answered" : "no answer";
	}

	/// <summary>BuildCookRun -deploy plans a deploy of the staged folder with the deploy tool
	/// (Build/Tools/deploy/deploy.py): the release scan, the object list with content types and cache rules, the host's
	/// limits, the switch, rollback and cleanup steps, and the host's configuration snippet, written to
	/// (Project)/Saved/Wasm/Deploy/(prefix). It never uploads and reads no credentials: publishing stays a person's step.
	/// -WasmHost=static|pages|r2worker|s3cf|netlify|zip (default static), -WasmDeployPrefix=(id) (default the UTC time),
	/// -WasmDeployPrevious=(id) (the prefix live now, for the rollback step), -WasmDeployOut=(folder),
	/// -WasmDeployAllowNonShipping (plan a Development, Debug or Test stage for an internal host).
	/// A blocked plan (a non-Shipping stage, scan findings, host limits) fails the command</summary>
	public override void Deploy(ProjectParams Params, DeploymentContext SC)
	{
		string[] Args = Environment.GetCommandLineArgs();
		// The editor's Launch On always adds -deploy (the step that installs a build on a device); a local browser needs
		// nothing installed, so a run (-run) plans only when a host is named (Launch On failed on the plan)
		if (Params.Run && ParseParamValue(Args, "WasmHost") == null)
		{
			Logger.LogInformation("Wasm: -deploy with -run: nothing to install for a local browser (name -WasmHost= to plan a deploy)");
			return;
		}
		string Host = ParseParamValue(Args, "WasmHost") ?? "static";
		string Prefix = ParseParamValue(Args, "WasmDeployPrefix") ?? DateTime.UtcNow.ToString("yyyyMMdd-HHmmss");
		string Previous = ParseParamValue(Args, "WasmDeployPrevious");
		foreach (string Value in new[] { Host, Prefix, Previous ?? "x" })
		{
			if (!System.Text.RegularExpressions.Regex.IsMatch(Value, "^[A-Za-z0-9._-]+$"))
			{
				throw new AutomationException("Wasm: -deploy: '{0}' is not a host or prefix name (letters, digits, . _ -)", Value);
			}
		}
		DirectoryReference Out = ParseParamValue(Args, "WasmDeployOut") is string O ? new DirectoryReference(O)
			: DirectoryReference.Combine(Params.RawProjectPath.Directory, "Saved", "Wasm", "Deploy", Prefix);
		FileReference Tool = FileReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Tools", "deploy", "deploy.py");
		if (!FileReference.Exists(Tool))
		{
			throw new AutomationException("Wasm: -deploy: the deploy tool is missing: {0}", Tool);
		}
		// The plan reads the stage's file lists, under its lock
		HoldStageLock(SC, "-deploy");
		RequirePageLists(Params, SC, "-deploy");
		bool bAllowNonShipping = Args.Any(x => x.Equals("-WasmDeployAllowNonShipping", StringComparison.OrdinalIgnoreCase));
		string ToolArgs = String.Format("-I -B \"{0}\" --stage \"{1}\" --host {2} --prefix {3} --out \"{4}\"{5}{6}", Tool.FullName,
			SC.StageDirectory.FullName, Host, Prefix, Out.FullName, Previous == null ? "" : " --previous " + Previous,
			bAllowNonShipping ? " --allow-non-shipping" : "");
		IProcessResult Result = Run(GetPythonExe(), ToolArgs, null, ERunOptions.Default);
		if (Result.ExitCode == 1)
		{
			throw new AutomationException("Wasm: -deploy: the plan is blocked (a non-Shipping stage, which -WasmDeployAllowNonShipping allows for an internal host; release scan findings; or host limits); see the deploy.py output above and {0}", Out);
		}
		if (Result.ExitCode != 0)
		{
			throw new AutomationException("Wasm: -deploy: deploy.py failed with exit code {0}", Result.ExitCode);
		}
		Logger.LogInformation("Wasm: deploy plan for host {Host}, prefix {Prefix}: {Out} (plan only; nothing was uploaded)", Host, Prefix, Out);
	}

	/// <summary>Loose folders the engine's staging rules add that the web build never loads (the debug
	/// last-resort font, the GPU dump viewer, the project's splash images). They are removed from the staged folder before
	/// wasm-manifest.json and wasm-cache.json are written, so neither lists them; {Project} is the project's name</summary>
	static readonly string[] UnloadedDirectories = { "Engine/Content/SlateDebug", "Engine/Extras/GPUDumpViewer", "{Project}/Content/Splash" };

	static void RemoveUnloadedFiles(DirectoryReference StageDirectory, string ProjectName)
	{
		foreach (string Name in UnloadedDirectories)
		{
			DirectoryReference Directory = DirectoryReference.Combine(StageDirectory, Name.Replace("{Project}", ProjectName));
			if (!DirectoryReference.Exists(Directory))
			{
				continue;
			}
			List<FileReference> Files = DirectoryReference.EnumerateFiles(Directory, "*", SearchOption.AllDirectories).ToList();
			long Bytes = Files.Sum(x => new FileInfo(x.FullName).Length);
			DirectoryReference.Delete(Directory, true);
			Logger.LogInformation("Wasm: removed {Directory} ({Count} files, {Megabytes:F1} MB): not loaded on the web", Name.Replace("{Project}", ProjectName), Files.Count, Bytes / 1e6);
		}
	}

	/// <summary>-WasmRelayoutDir=(dir) puts relaid containers (a relayout tool's:
	/// the same chunks and blocks, physically reordered so what boot needs arrives first) in place of the staged ones before
	/// the manifests and Brotli copies are written, so the lists carry their sizes and sha1s. Each (name).ucas needs its
	/// (name).utoc beside it, and a container that is not staged is an error (a stale order would be silent otherwise)</summary>
	static void ApplyRelayout(ProjectParams Params, DeploymentContext SC)
	{
		string Dir = ParseParamValue(Environment.GetCommandLineArgs(), "WasmRelayoutDir");
		if (String.IsNullOrEmpty(Dir))
		{
			return;
		}
		DirectoryReference Relaid = new DirectoryReference(Dir);
		if (!DirectoryReference.Exists(Relaid))
		{
			throw new AutomationException("Wasm: -WasmRelayoutDir={0} does not exist", Dir);
		}
		DirectoryReference Paks = DirectoryReference.Combine(SC.StageDirectory, SC.ShortProjectName, "Content", "Paks");
		// a tier's shader container and its cold shader container are staged in its tier's folders (MoveTierContainers), and relaid there
		List<DirectoryReference> Folders = TierContainerSections.SelectMany(x => new[] { TierContainerFolder(SC.StageDirectory, SC.ShortProjectName, x.Tier), TierColdFolder(SC.StageDirectory, SC.ShortProjectName, x.Tier) }).Prepend(Paks).ToList();
		int Count = 0;
		foreach (FileReference Ucas in DirectoryReference.EnumerateFiles(Relaid, "*.ucas"))
		{
			FileReference Utoc = Ucas.ChangeExtension(".utoc");
			DirectoryReference Folder = Folders.FirstOrDefault(x => FileReference.Exists(FileReference.Combine(x, Ucas.GetFileName()))) ?? Paks;
			FileReference StagedUcas = FileReference.Combine(Folder, Ucas.GetFileName());
			if (!FileReference.Exists(Utoc) || !FileReference.Exists(StagedUcas))
			{
				throw new AutomationException("Wasm: relaid {0} needs its .utoc beside it and a staged container of that name in {1}", Ucas.GetFileName(), Paks);
			}
			if (new FileInfo(Ucas.FullName).Length != new FileInfo(StagedUcas.FullName).Length)
			{
				throw new AutomationException("Wasm: relaid {0} is {1} bytes, the staged one {2}: it was relaid from another cook", Ucas.GetFileName(), new FileInfo(Ucas.FullName).Length, new FileInfo(StagedUcas.FullName).Length);
			}
			FileReference.Copy(Ucas, StagedUcas, true);
			FileReference.Copy(Utoc, FileReference.Combine(Folder, Utoc.GetFileName()), true);
			++Count;
		}
		Logger.LogInformation("Wasm: {Count} relaid containers from {Dir}", Count, Relaid);
	}

	/// <summary>A Wasm packaging switch (-WasmContainerPieces, -WasmNoBrotli). The packager's options come through ProjectParams:
	/// -AdditionalPackageOptions="-WasmContainerPieces -WasmNoBrotli", which ProjectParams parses from the command's own parameters,
	/// so it reaches the packager from a UAT profile (-profile=), a BuildGraph command or the command line alike. The switch on its
	/// own on UAT's command line works too</summary>
	static bool HasPackageSwitch(ProjectParams Params, string Name)
	{
		string Switch = "-" + Name;
		IEnumerable<string> Options = (Params.AdditionalPackageOptions ?? "").Split((char[])null, StringSplitOptions.RemoveEmptyEntries).Select(x => x.Trim('"'));
		if (Options.Any(x => x.Equals(Switch, StringComparison.OrdinalIgnoreCase) || x.Equals(Name, StringComparison.OrdinalIgnoreCase)))
		{
			Logger.LogInformation("Wasm: {Switch} (from -AdditionalPackageOptions)", Switch);
			return true;
		}
		return Environment.GetCommandLineArgs().Any(x => x.Equals(Switch, StringComparison.OrdinalIgnoreCase));
	}

	/// <summary>The value of -(Name)=(value) in a string of options, null when it has none. The options are split into words as a
	/// command line is, one option per word: whitespace separates words, and double quotes group (and are dropped), so
	/// "-WasmAddTextureSet=C:/My Builds" and -WasmAddTextureSet="C:/My Builds" give the path whole. An apostrophe is an ordinary
	/// character (C:/Users/O'Brien/ASTC), except that a value wrapped in one pair of single quotes, as a UAT profile writes it
	/// ('C:/Builds/ASTC'), has them dropped; a path with spaces needs double quotes</summary>
	static string OptionValue(string Options, string Name)
	{
		string Value = WordValue(Options, Name);
		// (a list of options wrapped whole in one pair of double quotes, as a profile can hold it, is read as the list inside when
		// the words as given hold no such option: a whole quoted option with a spaced path is one word and stays whole)
		string List = Options.Trim();
		if (Value == null && List.Length >= 2 && List[0] == '"' && List[List.Length - 1] == '"' && List.IndexOf('"', 1) == List.Length - 1)
		{
			Value = WordValue(List.Substring(1, List.Length - 2), Name);
		}
		return Value;
	}

	static string WordValue(string Options, string Name)
	{
		foreach (System.Text.RegularExpressions.Match Word in System.Text.RegularExpressions.Regex.Matches(Options, "(?:\"[^\"]*\"|[^\\s\"])+", System.Text.RegularExpressions.RegexOptions.CultureInvariant))
		{
			string Text = Word.Value.Replace("\"", "");
			if (Text.StartsWith("-", StringComparison.Ordinal))
			{
				Text = Text.Substring(1);
			}
			if (!Text.StartsWith(Name + "=", StringComparison.OrdinalIgnoreCase))
			{
				continue;
			}
			string Value = Text.Substring(Name.Length + 1);
			return Value.Length >= 2 && Value[0] == '\'' && Value[Value.Length - 1] == '\'' ? Value.Substring(1, Value.Length - 2) : Value;
		}
		return null;
	}

	/// <summary>A Wasm packaging switch's value (-WasmAddTextureSet=(stage)), from -AdditionalPackageOptions as HasPackageSwitch
	/// reads it (a UAT profile, a BuildGraph command or the command line; a value with spaces in double quotes), else from UAT's
	/// own command line; null when neither has it</summary>
	static string PackageSwitchValue(ProjectParams Params, string Name)
	{
		string Value = OptionValue(Params.AdditionalPackageOptions ?? "", Name);
		// an empty value there is no request of its own: the command line's still counts
		if (!String.IsNullOrWhiteSpace(Value))
		{
			Logger.LogInformation("Wasm: -{Name}={Value} (from -AdditionalPackageOptions)", Name, Value);
			return Value;
		}
		return ParseParamValue(Environment.GetCommandLineArgs(), Name);
	}

	static string ParseParamValue(string[] Args, string Name)
	{
		string Prefix = "-" + Name + "=";
		foreach (string Arg in Args)
		{
			if (Arg.StartsWith(Prefix, StringComparison.OrdinalIgnoreCase))
			{
				return Arg.Substring(Prefix.Length).Trim('"');
			}
		}
		return null;
	}

	/// <summary>Files that never go to a public host: the symbol map, the debug .wasm and the .psym, UAT's file manifests, and loose third-party software
	/// records (.tps, which a project folder staged as NonUFS carries; they name the depot location a component was recorded
	/// at, and nothing at run time reads them). They move to a sibling folder "(stage)-Debug" (same relative paths) before
	/// wasm-manifest.json and wasm-cache.json are written, so the stage folder is the deployable set; the debug folder is
	/// emptied first, so a re-package leaves nothing stale</summary>
	static bool IsDebugOnly(string Relative)
	{
		return Relative.EndsWith(".js.symbols", StringComparison.OrdinalIgnoreCase)
			|| Relative.EndsWith(".wasm.debug.wasm", StringComparison.OrdinalIgnoreCase)
			|| Relative.EndsWith(".wasm.psym", StringComparison.OrdinalIgnoreCase)
			|| Relative.EndsWith(".tps", StringComparison.OrdinalIgnoreCase)
			|| (!Relative.Contains('/') && Relative.StartsWith("Manifest_", StringComparison.OrdinalIgnoreCase) && Relative.EndsWith(".txt", StringComparison.OrdinalIgnoreCase));
	}

	static void SplitDebugFiles(DirectoryReference StageDirectory, bool bStageReused)
	{
		DirectoryReference DebugDirectory = DebugFolderOf(StageDirectory);
		List<FileReference> Moving = DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories)
			.Where(x => IsDebugOnly(x.MakeRelativeTo(StageDirectory).Replace('\\', '/'))).ToList();
		// A package again without staging again (-skipstage) finds the stage's debug files already moved: the debug folder is
		// that stage's, and stays
		if (bStageReused && Moving.Count == 0 && DirectoryReference.Exists(DebugDirectory))
		{
			Logger.LogInformation("Wasm: no debug files in the stage; {DebugDirectory} (from its last package) is kept", DebugDirectory);
			return;
		}
		if (DirectoryReference.Exists(DebugDirectory))
		{
			DirectoryReference.Delete(DebugDirectory, true);
		}
		int Count = 0;
		foreach (FileReference File in DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories).ToList())
		{
			string Relative = File.MakeRelativeTo(StageDirectory).Replace('\\', '/');
			if (!IsDebugOnly(Relative))
			{
				continue;
			}
			FileReference Target = FileReference.Combine(DebugDirectory, Relative);
			DirectoryReference.CreateDirectory(Target.Directory);
			FileReference.Move(File, Target);
			++Count;
		}
		if (Count > 0)
		{
			Logger.LogInformation("Wasm: {Count} debug files moved to {DebugDirectory} (never deployed)", Count, DebugDirectory);
		}
	}

	/// <summary>The crash backend's Breakpad symbols (Docs/CrashReporting.md): the &lt;Game&gt;.wasm.psym UBT wrote beside the .js at build
	/// time (WasmTargetRules.bWritePsym, by default on build machines only), staged as a debug file and now in the debug folder
	/// (or in a separate debug stage). Staging copies the
	/// .wasm unchanged, so the .psym's MODULE line (the .wasm's file name, and its SHA-256 as the id) must name the staged .wasm;
	/// one that does not (a .psym of another build) is deleted with a warning, so no symbols ever misname a crash</summary>
	static void CheckPsyms(DirectoryReference StageDirectory, DirectoryReference DebugStageDirectory)
	{
		// the debug folder, and a separate debug stage (where staging puts the debug files when it keeps them apart)
		IEnumerable<DirectoryReference> Folders = new[] { DebugFolderOf(StageDirectory), DebugStageDirectory }
			.Where(x => x != null && x != StageDirectory && DirectoryReference.Exists(x)).Distinct();
		foreach ((DirectoryReference DebugDirectory, FileReference Psym) in Folders.SelectMany(Folder => DirectoryReference.EnumerateFiles(Folder, "*.wasm.psym", SearchOption.AllDirectories).Select(x => (Folder, x))).ToList())
		{
			string Relative = Psym.MakeRelativeTo(DebugDirectory);
			FileReference Shipped = FileReference.Combine(StageDirectory, Relative.Substring(0, Relative.Length - ".psym".Length));
			string[] Module = (System.IO.File.ReadLines(Psym.FullName).FirstOrDefault() ?? "").Split(' ');
			string Expected = null;
			if (FileReference.Exists(Shipped))
			{
				using (FileStream Stream = System.IO.File.OpenRead(Shipped.FullName))
				{
					Expected = Convert.ToHexString(SHA256.HashData(Stream)).Substring(0, 32) + "0";
				}
			}
			if (Module.Length != 5 || Module[0] != "MODULE" || Expected == null || Module[3] != Expected || Module[4] != Shipped.GetFileName())
			{
				FileReference.Delete(Psym);
				Logger.LogWarning("Wasm: {Psym} removed: it is not the crash symbols of the staged {Wasm} (MODULE {Module}; the .wasm's id {Id}). Build the target again with bWritePsym",
					Relative, Shipped.GetFileName(), String.Join(' ', Module.Skip(3)), Expected ?? "(no .wasm)");
				continue;
			}
			Logger.LogInformation("Wasm: crash symbols {Psym} ({SizeMB:0.0} MB, MODULE {Id})", Psym, Psym.ToFileInfo().Length / 1048576.0, Expected);
		}
	}

	/// <summary>The page's web app manifest (Build/Template, filled by PageSettings.ApplyToManifest): what lets players install
	/// the game</summary>
	const string AppManifestName = "manifest.webmanifest";

	/// <summary>The template's icons for an installed game (the manifest's 192 and 512 pixel icons, the 180 pixel home-screen icon
	/// iOS reads from the page), not staged when AppIcon replaces them or bInstallable is off</summary>
	static readonly HashSet<string> TemplateAppIcons = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { "app-icon-192.png", "app-icon-512.png", "apple-touch-icon.png" };

	/// <summary>The project's [/Script/WasmTargetPlatform.WasmTargetSettings] (UWasmTargetSettings in
	/// WasmTargetPlatform), read from the Engine config hierarchy of the project and platform. A key that is not set keeps the
	/// template's default, so the template and the class agree without UAT repeating the defaults</summary>
	class PageSettings
	{
		const string Section = "/Script/WasmTargetPlatform.WasmTargetSettings";
		ConfigHierarchy Config;

		public static PageSettings Read(ProjectParams Params, DeploymentContext SC)
		{
			return new PageSettings { Config = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, DirectoryReference.FromFile(Params.RawProjectPath), SC.StageTargetPlatform.IniPlatformType, SC.CustomConfig) };
		}

		public string Get(string Key)
		{
			return Get(Section, Key);
		}

		/// <summary>A key of the given section of the project's Engine config (the [CrashReportClient] settings, say)</summary>
		public string Get(string FromSection, string Key)
		{
			if (!Config.TryGetValue(FromSection, Key, out string Value))
			{
				return null;
			}
			// one enclosing pair of quotes only (PageArgs = -ExecCmds="stat fps" keeps its closing quote)
			Value = Value.Trim();
			return Value.Length >= 2 && Value[0] == '"' && Value[Value.Length - 1] == '"' ? Value.Substring(1, Value.Length - 2) : Value;
		}

		/// <summary><meta name="ue-query-args"> (all, safe, off) from QueryArgs; Default is all in Debug and
		/// Development, safe in Test and Shipping</summary>
		public string ApplyQueryArgs(string Page, bool bRelease)
		{
			string Setting = (Get("QueryArgs") ?? "Default").ToLowerInvariant();
			string Value = Setting == "all" || Setting == "safe" || Setting == "off" ? Setting : (bRelease ? "safe" : "all");
			string Tag = "<meta name=\"ue-query-args\" content=\"" + Value + "\">";
			System.Text.RegularExpressions.Regex Existing = new System.Text.RegularExpressions.Regex("<meta name=\"ue-query-args\" content=\"[^\"]*\">");
			Logger.LogInformation("Wasm: ?args= from links: {Value} (QueryArgs {Setting})", Value, Setting);
			return Existing.IsMatch(Page) ? Existing.Replace(Page, Tag, 1) : Page.Replace("</head>", Tag + "\n</head>");
		}

		public int GetInt(string Key, int Default)
		{
			return Config.TryGetValue(Section, Key, out int Value) ? Value : Default;
		}

		/// <summary>An array setting (+Key=... lines); empty when unset</summary>
		public IReadOnlyList<string> GetArray(string Key)
		{
			return Config.GetArray(Section, Key, out List<string> Values) ? Values : new List<string>();
		}

		// setting key -> (meta name, value conversion)
		static readonly (string Key, string Meta, Func<string, string> Convert)[] MetaKeys =
		{
			("PageArgs", "ue-args", x => x),
			("FirefoxArgs", "ue-args-firefox", x => x),
			("MaxDevicePixelRatio", "ue-max-dpr", x => x),
			("StartMode", "ue-start", x => x.ToLowerInvariant()),
			("KeyHint", "ue-hint", x => x),
			("EndLinkUrl", "ue-end-link", x => x),
			("EndLinkText", "ue-end-link-text", x => x),
			("IntroShellScript", "ue-shell", x => x),
			("CrashReportUrl", "ue-crash-url", x => x),
			("bCrashReportAsksFirst", "ue-crash-consent", x => new[] { "False", "No", "Off", "0" }.Contains(x.Trim(), StringComparer.OrdinalIgnoreCase) ? "always" : "ask"),
			// EWasmCrashReportFormat: the name (also qualified) or its index (1 = Json)
			("CrashReportFormat", "ue-crash-format", x => x.Trim().EndsWith("Json", StringComparison.OrdinalIgnoreCase) || x.Trim() == "1" ? "json" : "crc"),
			("bCrashReportEnsures", "ue-crash-ensures", BoolMeta),
			("bCrashReportOutOfMemory", "ue-crash-oom", BoolMeta),
			// EWasmCrashReportDetail: the name (also qualified) or its index (1 = Standard); anything else is the default, Minimal
			("CrashReportDetail", "ue-crash-detail", x => new[] { "1", "Standard", "EWasmCrashReportDetail::Standard" }.Contains(x.Trim(), StringComparer.OrdinalIgnoreCase) ? "standard" : "minimal"),
			("MinLogicalCpus", "ue-min-cpus", x => x),
			("MinDeviceMemoryGB", "ue-min-memory-gb", x => x),
			("RequiredTextureFeatures", "ue-texture-formats", x => x),
			("MobileDevices", "ue-mobile", x => x.ToLowerInvariant()),
			("OtherBrowserAdvice", "ue-browser-advice", x => x),
			("NativeBuildUrl", "ue-native-build", x => x),
			("bGpuCheckPicksResolution", "ue-gpucheck", BoolMeta),
			("PersistentStorage", "ue-persist", x => x.ToLowerInvariant()),
			("bInjectIsolationHeaders", "ue-sw-isolation", BoolMeta),
			// threading and sound per device class (wasm-compat.js threading(); the template's defaults: iOS single without sound)
			("IOSThreadingMode", "ue-threads-ios", ThreadingMeta),
			("AndroidThreadingMode", "ue-threads-android", ThreadingMeta),
			("DesktopThreadingMode", "ue-threads-desktop", ThreadingMeta),
			("bIOSEnableSound", "ue-sound-ios", BoolMeta),
			("bAndroidEnableSound", "ue-sound-android", BoolMeta),
			("bDesktopEnableSound", "ue-sound-desktop", BoolMeta),
			("bSingleThreadedAudioThread", "ue-audio-thread", BoolMeta),
			("bUseAudioThreadOnIOS26AndBelow", "ue-audio-thread-ios26", BoolMeta),
			("IOSPthreadPoolSize", "ue-pool-ios", PoolMeta),
			("AndroidPthreadPoolSize", "ue-pool-android", PoolMeta),
			("DesktopPthreadPoolSize", "ue-pool-desktop", PoolMeta),
		};

		/// <summary>The project's CrashReportClient settings ([CrashReportClient] in its Engine config: the section the engine
		/// hands CrashReportClient with a crash, FGenericCrashContext::ConfigSectionName) that a standard web report follows
		/// (CrashReportCoreConfig.cpp; Docs/CrashReporting.md). Unset: the template's meta, CrashReportClient's own default. The
		/// player's comment and the contact opt-in come from the page's send dialog, not from these settings</summary>
		static readonly (string Key, string Meta, Func<string, string> Convert)[] CrashReportClientKeys =
		{
			("bSendLogFile", "ue-crash-send-log", BoolMeta),
		};

		/// <summary>A bool setting as the page reads it: 1 or 0, from the spellings the engine's config reader takes as true
		/// (FCString::ToBool: true, yes, on, or any nonzero number)</summary>
		static string BoolMeta(string Value)
		{
			string Trimmed = Value.Trim();
			return new[] { "True", "Yes", "On" }.Contains(Trimmed, StringComparer.OrdinalIgnoreCase) || (int.TryParse(Trimmed, out int Number) && Number != 0) ? "1" : "0";
		}

		/// <summary>EWasmThreadingMode as the page reads it: single or threaded. The ini may hold the name (also qualified,
		/// EWasmThreadingMode::SingleThreaded) or the enum's index (0 = SingleThreaded)</summary>
		static string ThreadingMeta(string Value)
		{
			string Name = Value.Trim();
			Name = Name.Substring(Name.LastIndexOf(':') + 1);
			return Name.Equals("SingleThreaded", StringComparison.OrdinalIgnoreCase) || Name == "0" ? "single" : "threaded";
		}

		/// <summary>A pthread pool override: 0 (automatic) to 128</summary>
		static string PoolMeta(string Value)
		{
			return Int32.TryParse(Value, out int Size) ? Math.Clamp(Size, 0, 128).ToString() : "0";
		}

		/// <summary>Each set key replaces its <meta name="..." content="..."> value (added to the head when the template has no
		/// such tag, e.g. ue-native-build)</summary>
		public string ApplyToPage(string Page)
		{
			foreach ((string FromSection, string Key, string Meta, Func<string, string> Convert) in MetaKeys.Select(x => (Section, x.Key, x.Meta, x.Convert))
				.Concat(CrashReportClientKeys.Select(x => ("CrashReportClient", x.Key, x.Meta, x.Convert))))
			{
				string Value = Get(FromSection, Key);
				if (Value == null)
				{
					continue;
				}
				string Tag = "<meta name=\"" + Meta + "\" content=\"" + System.Net.WebUtility.HtmlEncode(Convert(Value)) + "\">";
				System.Text.RegularExpressions.Regex Existing = new System.Text.RegularExpressions.Regex("<meta name=\"" + System.Text.RegularExpressions.Regex.Escape(Meta) + "\" content=\"[^\"]*\">");
				Page = Existing.IsMatch(Page) ? Existing.Replace(Page, Tag.Replace("$", "$$"), 1) : Page.Replace("</head>", Tag + "\n</head>");
				Logger.LogInformation("Wasm: page setting {Key} -> <meta name=\"{Meta}\">", Key, Meta);
			}
			return Page;
		}

		/// <summary>A project file named by an FFilePath setting ((FilePath="...") relative to the project, or absolute)</summary>
		public FileReference GetProjectFile(string Key, DeploymentContext SC)
		{
			string Value = Get(Key);
			if (String.IsNullOrWhiteSpace(Value))
			{
				return null;
			}
			System.Text.RegularExpressions.Match Match = System.Text.RegularExpressions.Regex.Match(Value, "FilePath=\"([^\"]*)\"");
			string Path = Match.Success ? Match.Groups[1].Value : Value;
			if (String.IsNullOrWhiteSpace(Path))
			{
				return null;
			}
			FileReference File = System.IO.Path.IsPathRooted(Path) ? new FileReference(Path) : FileReference.Combine(SC.ProjectRoot, Path);
			if (!FileReference.Exists(File))
			{
				Logger.LogWarning("Wasm: {Key} names {File}, which does not exist", Key, File);
				return null;
			}
			return File;
		}

		static readonly System.Text.RegularExpressions.Regex Colour = new System.Text.RegularExpressions.Regex("^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})$");

		/// <summary>The accent colour (theme-color, keycaps, bar), the cover's background, the page icon and a
		/// splash image over the cover (staged at the page root as favicon.ext and splash.ext)</summary>
		public string ApplyBranding(string Page, DeploymentContext SC)
		{
			List<string> Css = new List<string>();
			string Theme = Get("ThemeColor");
			if (!String.IsNullOrWhiteSpace(Theme) && Colour.IsMatch(Theme))
			{
				Css.Add(":root{--accent:" + Theme + ";--paint:" + Theme + "}");
				Page = Page.Replace("</head>", "<meta name=\"theme-color\" content=\"" + Theme + "\">\n</head>");
			}
			string Cover = Get("CoverBackgroundColor");
			if (!String.IsNullOrWhiteSpace(Cover) && Colour.IsMatch(Cover))
			{
				Css.Add(":root{--cover-top:" + Cover + ";--cover-bottom:" + Cover + "}");
			}
			FileReference Splash = GetProjectFile("SplashImage", SC);
			if (Splash != null)
			{
				string Name = "splash" + Splash.GetExtension().ToLowerInvariant();
				SC.StageFile(StagedFileType.NonUFS, Splash, new StagedFileReference(Name));
				Css.Add("#art{background:url(\"" + Name + "\") center/cover no-repeat,linear-gradient(180deg,var(--cover-top),var(--cover-bottom))}");
			}
			FileReference Icon = GetProjectFile("FaviconFile", SC);
			if (Icon != null)
			{
				string Name = "favicon" + Icon.GetExtension().ToLowerInvariant();
				SC.StageFile(StagedFileType.NonUFS, Icon, new StagedFileReference(Name));
				Page = Page.Replace("<link rel=\"icon\" href=\"data:,\">", "<link rel=\"icon\" href=\"" + Name + "\">");
			}
			if (Css.Count > 0)
			{
				Page = Page.Replace("</head>", "<style>/* project branding (WasmTargetSettings) */\n" + String.Join("\n", Css) + "\n</style>\n</head>");
				Logger.LogInformation("Wasm: page branding: {Count} rules", Css.Count);
			}
			return Page;
		}

		/// <summary>An installed game's icon from an Install setting, staged at the page root as StagedName</summary>
		public sealed class AppIconFile
		{
			public FileReference File;
			public string StagedName;
			public int Width;
			public int Height;
		}

		/// <summary>bInstallable: opt-in, off unless set True (the template's page links no manifest)</summary>
		public bool IsInstallable()
		{
			string Value = Get("bInstallable");
			// the spellings the engine's config reader takes as true
			return Value != null && new[] { "True", "Yes", "On", "1" }.Contains(Value.Trim(), StringComparer.OrdinalIgnoreCase);
		}

		static readonly byte[] PngSignature = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };

		/// <summary>An Install icon setting (AppIcon, AppMaskableIcon): the png it names and its size from the png header; null, with
		/// a warning, for a file that is not a png. The one file serves every size: browsers scale it (Chrome installs with an icon
		/// of 144 pixels or more and makes Android's splash screen from it, iOS shows 180 on the home screen), so UAT needs no
		/// image library</summary>
		public AppIconFile GetAppIcon(string Key, string StagedName, DeploymentContext SC)
		{
			FileReference File = GetProjectFile(Key, SC);
			if (File == null)
			{
				return null;
			}
			byte[] Header = new byte[24];
			int Read;
			using (FileStream Stream = FileReference.Open(File, FileMode.Open, FileAccess.Read))
			{
				Read = Stream.ReadAtLeast(Header, Header.Length, false);
			}
			if (Read < Header.Length || !Header.AsSpan(0, PngSignature.Length).SequenceEqual(PngSignature) || Encoding.ASCII.GetString(Header, 12, 4) != "IHDR")
			{
				Logger.LogWarning("Wasm: {Key} names {File}, which is not a png: left out", Key, File);
				return null;
			}
			int Width = System.Buffers.Binary.BinaryPrimitives.ReadInt32BigEndian(Header.AsSpan(16, 4));
			int Height = System.Buffers.Binary.BinaryPrimitives.ReadInt32BigEndian(Header.AsSpan(20, 4));
			if (Width != Height || Width < 512)
			{
				Logger.LogWarning("Wasm: {Key} {File} is {Width}x{Height}: an app icon should be square, 512x512 or larger (Android's splash screen and Chrome's install use 512)", Key, File, Width, Height);
			}
			Logger.LogInformation("Wasm: {Key} {File} ({Width}x{Height}) staged as {Name}", Key, File, Width, Height, StagedName);
			return new AppIconFile { File = File, StagedName = StagedName, Width = Width, Height = Height };
		}

		// a project page's own tags may order their attributes either way and quote with ' or "
		static readonly System.Text.RegularExpressions.Regex ManifestLink = new System.Text.RegularExpressions.Regex("<link\\b[^>]*\\brel\\s*=\\s*[\"']?manifest[\"']?[^>]*>", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
		static readonly System.Text.RegularExpressions.Regex TouchIconLink = new System.Text.RegularExpressions.Regex("<link\\b[^>]*\\brel\\s*=\\s*[\"']?apple-touch-icon[\"']?[^>]*>", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
		static readonly System.Text.RegularExpressions.Regex AppTitleMeta = new System.Text.RegularExpressions.Regex("<meta\\b[^>]*\\bname\\s*=\\s*[\"']?apple-mobile-web-app-title[\"']?[^>]*>", System.Text.RegularExpressions.RegexOptions.IgnoreCase);

		/// <summary>The page's install links, with bInstallable: the manifest and the home-screen icon (AppIcon when it is set), after
		/// the home-screen name iOS reads from the page (apple-mobile-web-app-title: AppShortName when it is set, else the page title
		/// as the template has it). Without it, a project page's own links are removed: they would name files the stage leaves out</summary>
		public string ApplyInstall(string Page, bool bInstallable, AppIconFile AppIcon)
		{
			if (!bInstallable)
			{
				Logger.LogInformation("Wasm: not installable (bInstallable is off, the default): no web app manifest");
				return TouchIconLink.Replace(ManifestLink.Replace(Page, ""), "");
			}
			string ShortName = Get("AppShortName");
			if (!String.IsNullOrWhiteSpace(ShortName))
			{
				string Tag = "<meta name=\"apple-mobile-web-app-title\" content=\"" + System.Net.WebUtility.HtmlEncode(ShortName.Trim()) + "\">";
				Page = AppTitleMeta.IsMatch(Page) ? AppTitleMeta.Replace(Page, Tag.Replace("$", "$$"), 1) : Page.Replace("</head>", Tag + "\n</head>");
			}
			string Links = ManifestLink.IsMatch(Page) ? "" : "<link rel=\"manifest\" href=\"" + AppManifestName + "\">";
			string TouchIcon = "<link rel=\"apple-touch-icon\" href=\"" + (AppIcon != null ? AppIcon.StagedName : "apple-touch-icon.png") + "\">";
			if (!TouchIconLink.IsMatch(Page))
			{
				Links += TouchIcon;
			}
			else if (AppIcon != null)
			{
				Page = TouchIconLink.Replace(Page, TouchIcon, 1);
			}
			if (Links.Length > 0)
			{
				System.Text.RegularExpressions.Match Title = AppTitleMeta.Match(Page);
				Page = Title.Success ? Page.Insert(Title.Index + Title.Length, "\n" + Links) : Page.Replace("</head>", Links + "\n</head>");
			}
			Logger.LogInformation("Wasm: installable (bInstallable): the page links {Manifest} and its home-screen icon", AppManifestName);
			return Page;
		}

		// setting value -> the manifest's value (EWasmAppDisplayMode, EWasmAppOrientation)
		static readonly Dictionary<string, string> DisplayModes = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase) { ["Fullscreen"] = "fullscreen", ["Standalone"] = "standalone", ["MinimalUi"] = "minimal-ui" };
		static readonly Dictionary<string, string> Orientations = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase) { ["Any"] = "any", ["Landscape"] = "landscape", ["Portrait"] = "portrait" };

		static readonly System.Text.Json.JsonSerializerOptions ManifestJson = new System.Text.Json.JsonSerializerOptions
		{
			WriteIndented = true,
			NewLine = "\n",
			// the file is JSON only (never inlined in the page), so a title keeps its own characters
			Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping,
		};

		/// <summary>The staged manifest.webmanifest: the template's (or the project's) with %UE_TITLE% filled and each set setting
		/// written over its field: short_name (AppShortName), display (AppDisplayMode), orientation (AppOrientation), theme_color
		/// (ThemeColor), background_color (CoverBackgroundColor: Android's splash screen before the cover shows), icons (AppIcon
		/// replaces the template's, AppMaskableIcon adds Android's adaptive icon)</summary>
		public string ApplyToManifest(string Text, FileReference Source, string Title, AppIconFile AppIcon, AppIconFile AppMaskableIcon)
		{
			string JsonTitle = System.Text.Json.JsonSerializer.Serialize(Title, ManifestJson);
			Text = Text.Replace("%UE_TITLE%", JsonTitle.Substring(1, JsonTitle.Length - 2));
			System.Text.Json.Nodes.JsonObject Manifest;
			try
			{
				Manifest = System.Text.Json.Nodes.JsonNode.Parse(Text) as System.Text.Json.Nodes.JsonObject;
			}
			catch (System.Text.Json.JsonException Ex)
			{
				throw new AutomationException(Ex, "Wasm: {0} is not valid JSON: {1}", Source, Ex.Message);
			}
			if (Manifest == null)
			{
				throw new AutomationException("Wasm: {0} is not a JSON object", Source);
			}
			string ShortName = Get("AppShortName");
			if (!String.IsNullOrWhiteSpace(ShortName))
			{
				Manifest["short_name"] = ShortName.Trim();
			}
			foreach ((string Key, string Field, Dictionary<string, string> Values) in new[] { ("AppDisplayMode", "display", DisplayModes), ("AppOrientation", "orientation", Orientations) })
			{
				string Value = Get(Key);
				if (Value == null)
				{
					continue;
				}
				if (Values.TryGetValue(Value, out string FieldValue))
				{
					Manifest[Field] = FieldValue;
				}
				else
				{
					Logger.LogWarning("Wasm: {Key}={Value} is not one of {Values}: the manifest keeps its {Field}", Key, Value, String.Join(", ", Values.Keys), Field);
				}
			}
			foreach ((string Key, string Field) in new[] { ("ThemeColor", "theme_color"), ("CoverBackgroundColor", "background_color") })
			{
				string Value = Get(Key);
				if (!String.IsNullOrWhiteSpace(Value) && Colour.IsMatch(Value))
				{
					Manifest[Field] = Value;
				}
			}
			if (AppIcon != null || AppMaskableIcon != null)
			{
				System.Text.Json.Nodes.JsonArray Icons = new System.Text.Json.Nodes.JsonArray();
				if (AppIcon == null && Manifest["icons"] is System.Text.Json.Nodes.JsonArray TemplateIcons)
				{
					foreach (System.Text.Json.Nodes.JsonNode Icon in TemplateIcons)
					{
						Icons.Add(Icon?.DeepClone());
					}
				}
				foreach ((AppIconFile Icon, string Purpose) in new[] { (AppIcon, "any"), (AppMaskableIcon, "maskable") })
				{
					if (Icon != null)
					{
						Icons.Add(new System.Text.Json.Nodes.JsonObject { ["src"] = Icon.StagedName, ["sizes"] = $"{Icon.Width}x{Icon.Height}", ["type"] = "image/png", ["purpose"] = Purpose });
					}
				}
				Manifest["icons"] = Icons;
			}
			Logger.LogInformation("Wasm: {Name}: \"{ShortName}\", display {Display}, orientation {Orientation}, {Icons} icons", AppManifestName,
				Manifest["short_name"]?.ToString(), Manifest["display"]?.ToString(), Manifest["orientation"]?.ToString(), (Manifest["icons"] as System.Text.Json.Nodes.JsonArray)?.Count ?? 0);
			return Manifest.ToJsonString(ManifestJson) + "\n";
		}
	}

	/// <summary>wasm-tiers.json at the stage root says which renderer tiers this stage was
	/// cooked for: a tier is listed when the project targets it, [/Script/WasmTargetPlatform.WasmTargetSettings]
	/// bTargetMobileDeferredTier (the mobile deferred tier, SP_WEBGPU_ES3_1_DEFERRED; on by default, BaseWasmEngine.ini) or
	/// bTargetDesktopTier (the desktop tier's opt-in, SP_WEBGPU_SM5; off by default), and the stage has its shaders. A cook that skipped a tier
	/// (a cook with the tier's off option, -WebGPUNoMobileDeferred or -WebGPUNoSM5, or from before the setting was turned on)
	/// stages none of its shader files, so the page must not pick it:
	/// the setting alone would claim "sm5": true for a stage the desktop renderer cannot run on. The page's compat check
	/// (wasm-compat.js tiers()) reads "sm5", "deferred" and "shaderPlatforms"; a stage without the file is forward only.
	/// "requirements" names, for each listed tier above forward, what the WebGPU RHI checks on the device before it runs that tier
	/// (DeferredTierRequirements, DesktopTierRequirements), so the page's pick falls back as the RHI does.
	/// Format v1: {"version": 1, "sm5": bool, "deferred": bool, "shaderPlatforms": ["ES3_1", ("ES3_1_DEFERRED",) ("SM5")],
	/// "requirements": {("ES3_1_DEFERRED": {"limits": {...}},) ("SM5": {"limits": {...}, "features": [...]})}}</summary>
	static void WriteTiers(ProjectParams Params, DeploymentContext SC)
	{
		(bool bDesktopSetting, bool bDeferredSetting, bool bWebGL2Setting) = TargetedTiers(Params, SC);
		// A tier's shaders in the stage: its shader libraries and global shader map (loose, StageTierLoose, or the deferred tier's
		// container, [WasmDeferredTierContainer], in Content/TierPaks/deferred/Paks), not its pipeline list or
		// prewarm pack, which StagePipelineLists copies from the project's Build folder whatever the cook made. Package runs with
		// its own DeploymentContext (FilesToStage empty), so this reads the stage folder; with -NoCleanStage that folder keeps an
		// earlier cook's tier files, so a staged tier file counts only while this cook's output still has a file of that name
		HashSet<string> CookedTierNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
		bool bCheckCook = SC.PlatformCookDir != null && DirectoryReference.Exists(SC.PlatformCookDir);
		if (bCheckCook)
		{
			CookedTierNames.UnionWith(DirectoryReference.EnumerateFiles(SC.PlatformCookDir, "*", SearchOption.AllDirectories)
				.Select(x => x.GetFileName()).Where(x => LooseTierFile(x)));
		}
		List<string> StagedNames = DirectoryReference.EnumerateFiles(SC.StageDirectory, "*", SearchOption.AllDirectories)
			.Select(x => x.GetFileName()).Where(x => !x.EndsWith(".br", StringComparison.OrdinalIgnoreCase))
			.Where(x => !bCheckCook || !LooseTierFile(x) || CookedTierNames.Contains(x)).ToList();
		// The deferred tier's container (its .pak directly in Content/TierPaks/deferred/Paks, MoveTierContainers) counts while this
		// cook made deferred-tier files
		DirectoryReference DeferredFolder = TierContainerFolder(SC.StageDirectory, SC.ShortProjectName, "deferred");
		bool bDeferredContainer = (!bCheckCook || CookedTierNames.Any(x => DeferredTierFile.IsMatch(x)))
			&& DirectoryReference.Exists(DeferredFolder) && DirectoryReference.EnumerateFiles(DeferredFolder, "*.pak", SearchOption.TopDirectoryOnly).Any();
		Func<System.Text.RegularExpressions.Regex, bool> Cooked = (Pattern) => (Pattern == DeferredTierFile && bDeferredContainer) || StagedNames.Any(x => Pattern.IsMatch(x)
			&& !x.StartsWith("PipelinePrewarm-", StringComparison.OrdinalIgnoreCase) && !x.StartsWith("WebGPUPrewarm-", StringComparison.OrdinalIgnoreCase));
		bool bDeferredTier = false;
		bool bDesktopTier = false;
		bool bWebGL2Tier = false;
		foreach ((string Name, string Setting, string CookSwitch, bool bOn, System.Text.RegularExpressions.Regex Pattern) in new[] { ("deferred", "bTargetMobileDeferredTier", "-WebGPUNoMobileDeferred", bDeferredSetting, DeferredTierFile), ("desktop", "bTargetDesktopTier", "-WebGPUNoSM5", bDesktopSetting, DesktopTierFile), ("webgl2", "bTargetWebGL2Fallback", "-NoWebGL2Fallback", bWebGL2Setting, WebGL2TierFile) })
		{
			bool bFiles = Cooked(Pattern);
			if (bOn && !bFiles)
			{
				Logger.LogWarning("Wasm: {Setting} is set but this cook made no {Name}-tier shaders (a cook with {CookSwitch} or before the setting): wasm-tiers.json leaves the {TierName} tier out; recook for it", Setting, Name, CookSwitch, Name);
			}
			else if (!bOn && bFiles)
			{
				Logger.LogWarning("Wasm: the stage has {Name}-tier files but {Setting} is off: the page never picks that tier (recook, or turn the setting on)", Name, Setting);
			}
			if (Name == "deferred")
			{
				bDeferredTier = bOn && bFiles;
			}
			else if (Name == "desktop")
			{
				bDesktopTier = bOn && bFiles;
			}
			else
			{
				// Only advertise WebGL2 fallback if the staged executable was also compiled with WebGL2RHI
				bool bHasReceiptProp = SC.StageTargets.Any(x => x.Receipt.AdditionalProperties.Any(p => p.Name == "WasmWebGL2Fallback"));
				bool bCompiledWebGL2 = !bHasReceiptProp || SC.StageTargets.Any(x => x.Receipt.AdditionalProperties.Any(p => p.Name == "WasmWebGL2Fallback" && String.Equals(p.Value, "true", StringComparison.OrdinalIgnoreCase)));
				if (bOn && bFiles && !bCompiledWebGL2)
				{
					Logger.LogWarning("Wasm: SP_WEBGL2 shaders were cooked but the executable was built with -NoWasmWebGL2Fallback (WITH_WEBGL2_RHI=0); leaving webgl2 tier out of wasm-tiers.json");
				}
				bWebGL2Tier = bOn && bFiles && bCompiledWebGL2;
			}
		}
		string Json = BuildTiersJson(bDeferredTier ? DeferredTierRequirements(Params, SC) : null, bDesktopTier ? DesktopTierRequirements : null, bWebGL2Tier);
		System.IO.File.WriteAllText(Path.Combine(SC.StageDirectory.FullName, "wasm-tiers.json"), Json, new UTF8Encoding(false));
		// Mark index.html synchronously with <meta name="ue-webgl2-fallback" content="1"> so wasm-compat.js check() knows
		// before fetching wasm-tiers.json whether browsers without WebGPU should fall back to WebGL2 instead of stopping.
		FileReference StagedIndex = FileReference.Combine(SC.StageDirectory, "index.html");
		if (FileReference.Exists(StagedIndex))
		{
			string Html = System.IO.File.ReadAllText(StagedIndex.FullName);
			string Cleaned = System.Text.RegularExpressions.Regex.Replace(Html, @"<meta\s+name=""ue-webgl2-fallback""[^>]*>\r?\n?", "", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
			string Updated = bWebGL2Tier
				? System.Text.RegularExpressions.Regex.Replace(Cleaned, @"</head>", "<meta name=\"ue-webgl2-fallback\" content=\"1\">\n</head>", System.Text.RegularExpressions.RegexOptions.IgnoreCase)
				: Cleaned;
			if (!String.Equals(Updated, Html, StringComparison.Ordinal))
			{
				System.IO.File.WriteAllText(StagedIndex.FullName, Updated, new UTF8Encoding(false));
			}
		}
		Logger.LogInformation("Wasm: wasm-tiers.json: {Tiers}", "forward" + (bDeferredTier ? ", deferred" : "") + (bDesktopTier ? ", desktop" : "") + (bWebGL2Tier ? ", webgl2" : "") + (bDeferredTier || bDesktopTier || bWebGL2Tier ? " tiers" : " tier only"));
	}

	/// <summary>The renderer tiers the project cooks beside forward: bTargetDesktopTier, bTargetMobileDeferredTier, and bTargetWebGL2Fallback</summary>
	static (bool bDesktopTier, bool bDeferredTier, bool bWebGL2Tier) TargetedTiers(ProjectParams Params, DeploymentContext SC)
	{
		ConfigHierarchy EngineConfig = StageEngineConfig(Params, SC);
		bool bDesktopTier = false;
		bool bDeferredTier = false;
		bool bWebGL2Tier = false;
		EngineConfig.GetBool("/Script/WasmTargetPlatform.WasmTargetSettings", "bTargetDesktopTier", out bDesktopTier);
		EngineConfig.GetBool("/Script/WasmTargetPlatform.WasmTargetSettings", "bTargetMobileDeferredTier", out bDeferredTier);
		EngineConfig.GetBool("/Script/WasmTargetPlatform.WasmTargetSettings", "bTargetWebGL2Fallback", out bWebGL2Tier);
		string CookOpts = Params.AdditionalCookerOptions ?? String.Empty;
		if (CookOpts.IndexOf("-WebGL2Fallback", StringComparison.OrdinalIgnoreCase) >= 0)
		{
			bWebGL2Tier = true;
		}
		if (CookOpts.IndexOf("-NoWebGL2Fallback", StringComparison.OrdinalIgnoreCase) >= 0)
		{
			bWebGL2Tier = false;
		}
		if (CookOpts.IndexOf("-WebGPUSM5", StringComparison.OrdinalIgnoreCase) >= 0)
		{
			bDesktopTier = true;
		}
		if (CookOpts.IndexOf("-WebGPUNoSM5", StringComparison.OrdinalIgnoreCase) >= 0)
		{
			bDesktopTier = false;
		}
		if (CookOpts.IndexOf("-WebGPUNoMobileDeferred", StringComparison.OrdinalIgnoreCase) >= 0)
		{
			bDeferredTier = false;
		}
		return (bDesktopTier, bDeferredTier, bWebGL2Tier);
	}

	/// <summary>The engine ini the staged game reads: the project's, with the stage platform's and the custom config's layers</summary>
	/// <param name="Params">The BuildCookRun parameters (the project)</param>
	/// <param name="SC">The staging context (the stage's platform and custom config)</param>
	/// <returns>The engine config hierarchy</returns>
	static ConfigHierarchy StageEngineConfig(ProjectParams Params, DeploymentContext SC) =>
		ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, DirectoryReference.FromFile(Params.RawProjectPath), SC.StageTargetPlatform.IniPlatformType, SC.CustomConfig);

	/// <summary>An integer renderer console variable as the stage's game and its cook set it at start, for the web platform and its
	/// device profile (as IConsoleManager::VisitPlatformCVarsForEmulation does for the cook): [/Script/Engine.RendererSettings] and
	/// [/Script/Engine.RendererOverrideSettings] (ECVF_SetByProjectSetting, in that order), then [SystemSettings] and
	/// [ConsoleVariables] (ECVF_SetBySystemSettingsIni), then the platform's device profile ([Wasm DeviceProfile] CVars, its own
	/// entry over its base profiles'; ECVF_SetByDeviceProfile): the last entry that sets it wins, and its text is read as the engine
	/// reads it (CVarInt). The command line, -dpcvars, device profile fragments and memory buckets are not seen. A child profile that
	/// the page's device gets at run time (WasmDeviceProfileSelector) and that gives another value gets a warning: its RHI decides on
	/// that value, and the page follows the RHI's tier event there</summary>
	/// <param name="Params">The BuildCookRun parameters (the project)</param>
	/// <param name="SC">The staging context (the stage's platform and custom config)</param>
	/// <param name="Name">The console variable, such as "r.Mobile.ExtendedGBuffer"</param>
	/// <param name="Default">The console variable's own default</param>
	/// <returns>The value; Default when nothing sets it</returns>
	static int RendererCVarInt(ProjectParams Params, DeploymentContext SC, string Name, int Default)
	{
		ConfigHierarchy EngineConfig = StageEngineConfig(Params, SC);
		ConfigHierarchy Profiles = StageDeviceProfiles(Params, SC);
		string Text = null;
		string[] Sections = ["/Script/Engine.RendererSettings", "/Script/Engine.RendererOverrideSettings", "SystemSettings", "ConsoleVariables"];
		foreach (string Section in Sections)
		{
			if (EngineConfig.TryGetValues(Section, Name, out IReadOnlyList<string> Entries) && Entries.Count > 0)
			{
				Text = Entries[^1];
			}
		}
		string PlatformProfile = SC.StageTargetPlatform.IniPlatformType.ToString();
		int Value = CVarInt(HumanFriendlyCVar(DeviceProfileCVar(Profiles, PlatformProfile, Name) ?? Text), Default);
		foreach (string Section in Profiles.SectionNames.Where(x => x.EndsWith(" DeviceProfile", StringComparison.Ordinal)).OrderBy(x => x, StringComparer.Ordinal))
		{
			string Profile = Section[..^" DeviceProfile".Length];
			if (!Profile.Equals(PlatformProfile, StringComparison.OrdinalIgnoreCase) && DeviceProfileChain(Profiles, Profile).Contains(PlatformProfile, StringComparer.OrdinalIgnoreCase))
			{
				string ChildText = DeviceProfileCVar(Profiles, Profile, Name);
				int ChildValue = CVarInt(HumanFriendlyCVar(ChildText), Default);
				if (ChildText != null && ChildValue != Value)
				{
					Logger.LogWarning("Wasm: device profile {Profile} sets {CVar}={ChildValue}, but the web platform's profile and the cook use {Value}: wasm-tiers.json follows the cook, so on devices of that profile the page's tier pick may differ from the RHI's", Profile, Name, ChildValue, Value);
				}
			}
		}
		return Value;
	}

	/// <summary>The device profile ini the staged game reads (DeviceProfiles.ini): the engine ini's layers with each Engine.ini name
	/// read as DeviceProfiles.ini (BaseDeviceProfiles.ini, the platform's BaseWasmDeviceProfiles.ini, the project's
	/// DefaultDeviceProfiles.ini and WasmDeviceProfiles.ini...), the files that exist; UnrealBuildTool's ConfigHierarchyType has no
	/// DeviceProfiles entry</summary>
	/// <param name="Params">The BuildCookRun parameters (the project)</param>
	/// <param name="SC">The staging context (the stage's platform and custom config)</param>
	/// <returns>The device profile config hierarchy</returns>
	static ConfigHierarchy StageDeviceProfiles(ProjectParams Params, DeploymentContext SC)
	{
		IEnumerable<FileReference> Files = ConfigHierarchy.EnumerateConfigFileLocations(ConfigHierarchyType.Engine, DirectoryReference.FromFile(Params.RawProjectPath), SC.StageTargetPlatform.IniPlatformType, SC.CustomConfig, null)
			.Where(x => x.GetFileName().EndsWith("Engine.ini", StringComparison.OrdinalIgnoreCase))
			.Select(x => FileReference.Combine(x.Directory, $"{x.GetFileName()[..^"Engine.ini".Length]}DeviceProfiles.ini"))
			.Where(FileReference.Exists);
		return new ConfigHierarchy(Files.Select(x => new ConfigFile(x)));
	}

	/// <summary>A device profile and its base profiles, nearest first (BaseProfileName)</summary>
	/// <param name="Profiles">The DeviceProfiles config hierarchy</param>
	/// <param name="Profile">The profile's name, such as "Wasm_IOS"</param>
	/// <returns>The profile names, the profile first; a loop in the chain ends the walk</returns>
	static List<string> DeviceProfileChain(ConfigHierarchy Profiles, string Profile)
	{
		List<string> Chain = [];
		for (string Name = Profile; !String.IsNullOrEmpty(Name) && !Chain.Contains(Name, StringComparer.OrdinalIgnoreCase);)
		{
			Chain.Add(Name);
			Name = Profiles.TryGetValue($"{Name} DeviceProfile", "BaseProfileName", out string Base) ? Base.Trim() : null;
		}
		return Chain;
	}

	/// <summary>The value a device profile gives a console variable: its own CVars entry, else its nearest base profile's</summary>
	/// <param name="Profiles">The DeviceProfiles config hierarchy</param>
	/// <param name="Profile">The profile's name, such as "Wasm"</param>
	/// <param name="Name">The console variable</param>
	/// <returns>The entry's value text (a profile's last entry for the name wins), or null when no profile in the chain sets it</returns>
	static string DeviceProfileCVar(ConfigHierarchy Profiles, string Profile, string Name)
	{
		foreach (string Each in DeviceProfileChain(Profiles, Profile))
		{
			if (Profiles.TryGetValues($"{Each} DeviceProfile", "CVars", out IReadOnlyList<string> Entries))
			{
				string Entry = Entries.LastOrDefault(x => x.Contains('=', StringComparison.Ordinal) && x.Split('=', 2)[0].Trim().Equals(Name, StringComparison.OrdinalIgnoreCase));
				if (Entry != null)
				{
					return Entry.Split('=', 2)[1];
				}
			}
		}
		return null;
	}

	/// <summary>A console variable's ini text as the engine passes it on (ConvertValueFromHumanFriendlyValue)</summary>
	/// <param name="Text">The ini text, or null</param>
	/// <returns>"1" for True, Yes or On, "0" for False, No or Off, else the trimmed text; null for null</returns>
	static string HumanFriendlyCVar(string Text)
	{
		string Value = Text?.Trim();
		string[] OnWords = ["True", "Yes", "On"];
		string[] OffWords = ["False", "No", "Off"];
		return Value == null ? null : OnWords.Contains(Value, StringComparer.OrdinalIgnoreCase) ? "1" : OffWords.Contains(Value, StringComparer.OrdinalIgnoreCase) ? "0" : Value;
	}

	/// <summary>An integer console variable's value from its text, as the engine reads it (Atoi: optional sign, then leading digits)</summary>
	/// <param name="Text">The text (HumanFriendlyCVar), or null</param>
	/// <param name="Default">The cvar's own default, for null</param>
	/// <returns>The number; 0 for text without leading digits; Default for null</returns>
	static int CVarInt(string Text, int Default)
	{
		if (Text == null)
		{
			return Default;
		}
		System.Text.RegularExpressions.Match Number = System.Text.RegularExpressions.Regex.Match(Text, @"^\s*([+-]?\d+)");
		return Number.Success && Int32.TryParse(Number.Groups[1].Value, System.Globalization.NumberStyles.AllowLeadingSign, System.Globalization.CultureInfo.InvariantCulture, out int Value) ? Value : 0;
	}

	/// <summary>One tier's device requirements in wasm-tiers.json: WebGPU adapter limits (each at least the value) and features</summary>
	/// <param name="Limits">Each limit's WebGPU name and its minimum</param>
	/// <param name="Features">The WebGPU features the tier needs</param>
	sealed record TierDeviceRequirements(IReadOnlyList<(string Limit, int Minimum)> Limits, IReadOnlyList<string> Features);

	/// <summary>What the WebGPU RHI checks on the device before it runs the mobile deferred tier (WebGPUDevice.cpp, its pick's "the
	/// device lacks"), in WebGPU's names, so the page's pick falls back where the RHI would (wasm-compat.js tierShortfall): the base
	/// pass's color targets, scene color and GBufferA-C, plus GBufferD with r.Mobile.ExtendedGBuffer, as that many color attachments
	/// at 8 bytes per sample each (every format the mobile GBuffer takes costs 8 in WebGPU's render-target byte table), so 4 / 32 or
	/// 5 / 40. The RHI's build checks are the tier list itself (the tier's global shaders in the stage). Its test switches
	/// (-WebGPUMobileDeferredForceFallback, -WebGPUMaxStorageBuffersPerStage=) are not facts of the device and stay out: when one
	/// changes the tier, the page follows the RHI's tier event. page_smoke checks these numbers against WebGPUDevice.cpp</summary>
	/// <param name="Params">The BuildCookRun parameters (the project)</param>
	/// <param name="SC">The staging context</param>
	/// <returns>The deferred tier's requirements</returns>
	static TierDeviceRequirements DeferredTierRequirements(ProjectParams Params, DeploymentContext SC)
	{
		const int MobileGBufferBytesPerTarget = 8;
		int DeferredTargets = RendererCVarInt(Params, SC, "r.Mobile.ExtendedGBuffer", 0) != 0 ? 5 : 4;
		return new TierDeviceRequirements(
			[("maxColorAttachments", DeferredTargets), ("maxColorAttachmentBytesPerSample", DeferredTargets * MobileGBufferBytesPerTarget)], []);
	}

	/// <summary>What the WebGPU RHI checks on the device before it runs the desktop tier (WebGPUDevice.cpp, "-WebGPUSM5: the device
	/// lacks"): rg11b10ufloat-renderable, texture-formats-tier2 and clip-distances; 16 storage buffers and 8 storage textures per
	/// stage, 64 color bytes per sample. Its test switch -WebGPUSM5ForceFallback stays out. page_smoke checks these against
	/// WebGPUDevice.cpp</summary>
	static readonly TierDeviceRequirements DesktopTierRequirements = new TierDeviceRequirements(
		[("maxStorageBuffersPerShaderStage", 16), ("maxStorageTexturesPerShaderStage", 8), ("maxColorAttachmentBytesPerSample", 64)],
		["rg11b10ufloat-renderable", "texture-formats-tier2", "clip-distances"]);

	/// <summary>One tier's "requirements" entry in wasm-tiers.json</summary>
	/// <param name="Tier">The tier's requirements</param>
	/// <returns>The JSON object's text: {"limits": {...}} plus "features" when the tier names any</returns>
	static string TierRequirementsJson(TierDeviceRequirements Tier)
	{
		string Limits = String.Join(", ", Tier.Limits.Select(x => $"\"{x.Limit}\": {x.Minimum.ToString(System.Globalization.CultureInfo.InvariantCulture)}"));
		string Features = Tier.Features.Count > 0 ? $", \"features\": [{String.Join(", ", Tier.Features.Select(x => $"\"{x}\""))}]" : String.Empty;
		return $"{{\"limits\": {{{Limits}}}{Features}}}";
	}

	/// <summary>wasm-tiers.json's text (WriteTiers): the tiers listed, and the requirements of each listed tier above forward</summary>
	/// <param name="Deferred">The mobile deferred tier's requirements (DeferredTierRequirements) when the stage has the tier, else null</param>
	/// <param name="Desktop">The desktop tier's requirements (DesktopTierRequirements) when the stage has the tier, else null</param>
	/// <returns>The file's text</returns>
	static string BuildTiersJson(TierDeviceRequirements Deferred, TierDeviceRequirements Desktop, bool bWebGL2 = false)
	{
		List<string> Platforms = new List<string> { "ES3_1" };
		List<string> Needs = [];
		if (Deferred != null)
		{
			Platforms.Add("ES3_1_DEFERRED");
			Needs.Add($"\"ES3_1_DEFERRED\": {TierRequirementsJson(Deferred)}");
		}
		if (Desktop != null)
		{
			Platforms.Add("SM5");
			Needs.Add($"\"SM5\": {TierRequirementsJson(Desktop)}");
		}
		if (bWebGL2)
		{
			Platforms.Add("WEBGL2");
		}
		return "{\"version\": 1, \"sm5\": " + (Desktop != null ? "true" : "false") + ", \"deferred\": " + (Deferred != null ? "true" : "false") + ", \"webgl2\": " + (bWebGL2 ? "true" : "false")
			+ ", \"shaderPlatforms\": [" + String.Join(", ", Platforms.Select(x => "\"" + x + "\"")) + "]"
			+ $", \"requirements\": {{{String.Join(", ", Needs)}}}}}\n";
	}

	/// <summary>-WasmAddTextureSet=(stage): one site for both texture sets of a build. The stage named (a Wasm_ASTC stage of the
	/// same build: BuildCookRun -platform=Wasm -cookflavor=ASTC, its stage root or its Wasm_ASTC folder) is compared with this one
	/// file by file; each container whose bytes differ (they hold the textures) or that only it has is copied into a folder of
	/// the set's own below its folder of containers (Lyra/Content/Paks/ASTC/pakchunk0-Wasm_ASTC.ucas; a tier container's below
	/// Content/TierPaks/(tier): InContainerFolder), and every file the two stages share
	/// stays one copy. wasm-texture-sets.json records the sets; wasm-manifest.json and wasm-cache.json tag each set's own files
	/// ("set": "bc" or "astc") and the page (wasm-compat.js) plays this stage's set when the adapter has its features, else the
	/// added set when it has those, and hands the engine and the data cache only that set's files: the engine finds the set's
	/// containers below their folders and never sees the other set's. Each file keeps its own path as its URL, as the fetch
	/// backend needs (WasmStartup.cpp: a manifest directory maps to one URL directory and keeps file names), so a differing
	/// file outside Content/Paks is an error. The added stage's page names its features (ue-texture-formats); both stages must
	/// come from the same build (the same .wasm) and from fresh cooks of the same content: only containers may differ. A package
	/// without the switch drops any set added to this stage before (KeepTextureSets)</summary>
	static void AddTextureSet(ProjectParams Params, DeploymentContext SC)
	{
		string Argument = PackageSwitchValue(Params, "WasmAddTextureSet");
		if (String.IsNullOrEmpty(Argument))
		{
			KeepTextureSets(SC);
			return;
		}
		DirectoryReference Other = new DirectoryReference(Argument);
		if (!FileReference.Exists(FileReference.Combine(Other, "index.html")))
		{
			Other = DirectoryReference.EnumerateDirectories(Other).FirstOrDefault(x => FileReference.Exists(FileReference.Combine(x, "index.html")) && x.GetDirectoryName() != SC.FinalCookPlatform) ?? Other;
		}
		if (!FileReference.Exists(FileReference.Combine(Other, "index.html")))
		{
			throw new AutomationException("Wasm: -WasmAddTextureSet={0} is not a packaged Wasm stage (no index.html there or in a platform folder under it)", Argument);
		}
		string[] OwnFeatures = TextureFeatures(FileReference.Combine(SC.StageDirectory, "index.html"));
		string[] OtherFeatures = TextureFeatures(FileReference.Combine(Other, "index.html"));
		string OwnName = TextureSetName(OwnFeatures), OtherName = TextureSetName(OtherFeatures);
		if (OwnName == OtherName)
		{
			throw new AutomationException("Wasm: -WasmAddTextureSet: {0} has the same texture set as this stage ({1})", Other, OwnName);
		}
		// The same build: a set's containers are only valid with the game module they were cooked and staged for
		foreach (FileReference Module in DirectoryReference.EnumerateFiles(SC.StageDirectory, "*.wasm", SearchOption.AllDirectories))
		{
			FileReference OtherModule = FileReference.Combine(Other, Module.MakeRelativeTo(SC.StageDirectory));
			if (!FileReference.Exists(OtherModule) || Sha1Of(OtherModule.FullName) != Sha1Of(Module.FullName))
			{
				throw new AutomationException("Wasm: -WasmAddTextureSet: {0} is not staged from this build ({1} differs or is missing)", Other, Module.MakeRelativeTo(SC.StageDirectory));
			}
		}
		string Folder = OtherName.ToUpperInvariant();
		// The manifests tag the set's copies with this stage's layout where a tag depends on a chunk number: the late text pak's
		// chunk (IsLate for a .pak in Content/Paks). Tier, cold and the tier containers' late .ucas follow the copy's folder, and a
		// tier the added stage lacks is handled below (HasContainer), so only the late text chunk of both layout records must agree
		ContainerLayout OwnLayout = ReadLayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		ContainerLayout OtherLayout = ReadLayoutRecord(Other, SC.ShortProjectName);
		if (OwnLayout != null && OtherLayout != null && !String.Equals(OwnLayout.LateTextChunk, OtherLayout.LateTextChunk, StringComparison.OrdinalIgnoreCase))
		{
			throw new AutomationException("Wasm: -WasmAddTextureSet: {0} was staged with its late text pak in {1}, this stage with it in {2} ([WasmLateText]): stage both texture sets with the same pak rules",
				Other, OtherLayout.LateTextChunk ?? "none", OwnLayout.LateTextChunk ?? "none");
		}
		// Every check runs first and reads only the two stages; the stage changes (the older set's folders removed, the set's files
		// copied) once all have passed, so a refused package leaves the stage as it was
		Func<string, bool> IsData = (Relative) => Relative.Contains('/') && !Relative.Contains("/Binaries/") && !Relative.EndsWith(".br") && !Relative.EndsWith(".tmp") && !IsDebugOnly(Relative) && !IsLayoutRecord(Relative);
		HashSet<string> OtherFiles = new HashSet<string>(StringComparer.Ordinal);
		int Shared = 0, Copied = 0;
		long SharedBytes = 0, CopiedBytes = 0;
		List<string> CopiedNames = new List<string>();
		List<(FileReference File, string Relative)> ToCopy = new List<(FileReference, string)>();
		List<string> DesktopKept = new List<string>();
		// The files that differ between the stages, widened to whole containers below
		List<FileReference> AddedFiles = DirectoryReference.EnumerateFiles(Other, "*", SearchOption.AllDirectories).OrderBy(x => x.FullName, StringComparer.Ordinal).ToList();
		HashSet<string> Differing = new HashSet<string>(StringComparer.Ordinal);
		foreach (FileReference File in AddedFiles)
		{
			string Relative = File.MakeRelativeTo(Other).Replace('\\', '/');
			FileReference Own = FileReference.Combine(SC.StageDirectory, Relative);
			if (IsData(Relative) && !(FileReference.Exists(Own) && new FileInfo(Own.FullName).Length == new FileInfo(File.FullName).Length && Sha1Of(Own.FullName) == Sha1Of(File.FullName)))
			{
				Differing.Add(Relative);
			}
		}
		// An IoStore container is its .utoc and every partition the .utoc names (<container>.ucas, <container>_s<N>.ucas), which the
		// runtime opens next to it: when one of its files differs, the set gets a copy of all of them, or the set's start opens a
		// partition its folder lacks. The container is mounted through the .pak of the same name (the engine's pak scan for Content/Paks,
		// FPakPlatformFile::Mount, which opens the .utoc and the .sig beside that .pak; the WebGPU RHI for a tier's container or cold
		// container below Content/TierPaks), so the copy takes the .pak and a signed pak's signature (.sig) too: the set's start then
		// reads all of one container's files from the set, never a mix of the set's and this stage's
		foreach (string Relative in Differing.ToList())
		{
			System.Text.RegularExpressions.Match Container = System.Text.RegularExpressions.Regex.Match(Relative, @"^(.*/)([^/]+?)(?:_s[0-9]+)?\.(ucas|utoc|pak|sig)$", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
			if (!Container.Success)
			{
				continue;
			}
			System.Text.RegularExpressions.Regex Member = new System.Text.RegularExpressions.Regex("^" + System.Text.RegularExpressions.Regex.Escape(Container.Groups[2].Value)
				+ @"(?:(?:_s[0-9]+)?\.ucas|\.utoc|\.pak|\.sig)$", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
			DirectoryReference ContainerFolder = DirectoryReference.Combine(Other, Container.Groups[1].Value);
			if (!DirectoryReference.Exists(ContainerFolder))
			{
				continue;
			}
			foreach (FileReference Sibling in DirectoryReference.EnumerateFiles(ContainerFolder, "*", SearchOption.TopDirectoryOnly).Where(x => Member.IsMatch(x.GetFileName())))
			{
				Differing.Add(Sibling.MakeRelativeTo(Other).Replace('\\', '/'));
			}
		}
		foreach (FileReference File in AddedFiles)
		{
			string Relative = File.MakeRelativeTo(Other).Replace('\\', '/');
			if (!IsData(Relative))
			{
				continue;
			}
			OtherFiles.Add(Relative);
			long Size = new FileInfo(File.FullName).Length;
			if (!Differing.Contains(Relative))
			{
				Shared++;
				SharedBytes += Size;
				continue;
			}
			if (!Relative.Contains("/Content/Paks/") && TierFolderOf(Relative) == null)
			{
				// The desktop tier's loose files, and the deferred tier's where it has no container (StageTierLoose: their shader
				// libraries and global shader maps, outside the containers), differ between the two cooks (Lyra's BC and ASTC cooks: 6
				// desktop-tier files, among them the global shader map, which no texture feeds, in 2 of its 3.2 MB, and a chunk library
				// with one material shader map more). The engine mounts a file at its staged path from one URL directory
				// (WasmStartup.cpp), so a set cannot have its own copy beside the other: this stage's copy stays, as this stage's own set's
				// file ("only"), so the page never hands it to the added set, whose RHI then finds no global shader map of that tier and
				// does not run it, whatever the command line says. Desktop-tier files only: the set runs both mobile tiers (the deferred
				// tier's container has a copy per set like any container; the page also passes it -WebGPUNoSM5, its prefetch hint); a
				// deferred-tier file too: the forward renderer only (-WebGPUNoMobileDeferred -WebGPUNoSM5)
				if (LooseTierFile(Path.GetFileName(Relative)))
				{
					DesktopKept.Add(Relative);
					continue;
				}
				throw new AutomationException("Wasm: -WasmAddTextureSet: {0} differs between the texture sets and is outside Content/Paks and Content/TierPaks/<tier>/Paks, and not a desktop- or deferred-tier loose file: only containers can have a copy per set", Relative);
			}
			if (!InContainerFolder(Relative))
			{
				throw new AutomationException("Wasm: -WasmAddTextureSet: {0} is in a folder below its folder of containers: only containers directly in Content/Paks or Content/TierPaks/<tier>/Paks can have a copy per set", Relative);
			}
			ToCopy.Add((File, Relative));
			Copied++;
			CopiedBytes += Size;
			CopiedNames.Add(Relative);
		}
		// This stage's own files: those the added set lacks, and those it has a different copy of: the containers, and the desktop-
		// or deferred-tier loose files kept above (this stage's set only)
		bool bDeferredKept = DesktopKept.Any(x => DeferredTierFile.IsMatch(Path.GetFileName(x)));
		// A tier container this stage has and the added set does not (its stage cooked without that tier): the set cannot run the
		// tier. Without the deferred container it runs forward only; without the forward container (the renderer every start falls
		// back to) it cannot run at all
		foreach (string Tier in TierContainerSections.Select(x => x.Tier))
		{
			Func<DirectoryReference, bool> HasContainer = (Stage) =>
			{
				DirectoryReference TierFolder = TierContainerFolder(Stage, SC.ShortProjectName, Tier);
				return DirectoryReference.Exists(TierFolder) && DirectoryReference.EnumerateFiles(TierFolder, "*.pak", SearchOption.TopDirectoryOnly).Any();
			};
			if (HasContainer(SC.StageDirectory) && !HasContainer(Other))
			{
				if (Tier != "deferred")
				{
					throw new AutomationException("Wasm: -WasmAddTextureSet: {0} has no {1} tier container (Content/{2}/{1}/Paks), which this stage has: recook that texture set with the same tiers", Other, Tier, TierPaksFolder);
				}
				Logger.LogInformation("Wasm: texture set {Other} has no deferred tier container: it runs the forward renderer only", OtherName);
				bDeferredKept = true;
			}
		}
		string Restriction = bDeferredKept ? "mobile" : DesktopKept.Count > 0 ? "nodesktop" : "";
		// A tier the added set cannot run keeps every loose file of it in this stage's set, not only the differing ones: its global
		// shader map above all, the one file the RHI checks before it runs the tier (WebGPUDevice.cpp)
		bool bDesktopKept = DesktopKept.Any(x => DesktopTierFile.IsMatch(Path.GetFileName(x)));
		Func<string, bool> KeptTierFile = (Relative) => !Relative.Contains("/Content/Paks/") && TierFolderOf(Relative) == null
			&& ((bDesktopKept && DesktopTierFile.IsMatch(Path.GetFileName(Relative))) || (bDeferredKept && DeferredTierFile.IsMatch(Path.GetFileName(Relative))));
		List<string> OwnOnly = DirectoryReference.EnumerateFiles(SC.StageDirectory, "*", SearchOption.AllDirectories)
			.Select(x => x.MakeRelativeTo(SC.StageDirectory).Replace('\\', '/'))
			.Where(x => IsData(x) && (!OtherFiles.Contains(x) || Differing.Contains(x) || KeptTierFile(x)) && !InSetFolder(x, Folder)
				&& !(x.LastIndexOf('/') > 0 && InContainerFolder(x.Substring(0, x.LastIndexOf('/')))))   // (an earlier set's folders, removed below)
			.OrderBy(x => x, StringComparer.Ordinal).ToList();
		foreach (string Relative in OwnOnly)
		{
			if (!InContainerFolder(Relative) && !KeptTierFile(Relative))
			{
				throw new AutomationException("Wasm: -WasmAddTextureSet: {0} is only in this stage and is not a container (Content/Paks, Content/TierPaks/<tier>/Paks): the texture sets must stage the same loose files", Relative);
			}
		}
		// Every check passed: a set added before goes first, so a package leaves nothing of an older one, then the set's own files
		foreach (DirectoryReference Old in SetFolders(SC.StageDirectory, Folder).ToList())
		{
			DirectoryReference.Delete(Old, true);
		}
		RemoveSetFolders(SC);
		RecordSetFolders(SC, [Folder]);
		foreach ((FileReference File, string Relative) in ToCopy)
		{
			FileReference Target = FileReference.Combine(SC.StageDirectory, TextureSets.SetPath(Relative, Folder));
			DirectoryReference.CreateDirectory(Target.Directory);
			FileReference.Copy(File, Target, true);
		}
		string Quote(string x) => "\"" + x + "\"";
		string Json = "{\n  \"version\": 1,\n  \"sets\": [\n"
			+ "    {\"name\": " + Quote(OwnName) + ", \"features\": [" + String.Join(", ", OwnFeatures.Select(Quote)) + "], \"only\": [" + String.Join(", ", OwnOnly.Select(Quote)) + "]},\n"
			+ "    {\"name\": " + Quote(OtherName) + ", \"features\": [" + String.Join(", ", OtherFeatures.Select(Quote)) + "], \"folder\": " + Quote(Folder) + ", \"files\": [" + String.Join(", ", CopiedNames.Select(x => Quote(TextureSets.SetPath(x, Folder)))) + "]"
			+ (Restriction == "mobile" ? ", \"mobileOnly\": true" : Restriction == "nodesktop" ? ", \"noDesktop\": true" : "")
			+ (DesktopKept.Count > 0 ? ", \"desktopKept\": [" + String.Join(", ", DesktopKept.Select(Quote)) + "]" : "") + "}\n"
			+ "  ]\n}\n";
		System.IO.File.WriteAllText(FileReference.Combine(SC.StageDirectory, TextureSets.FileName).FullName, Json, new UTF8Encoding(false));
		WriteTextureSetsTag(SC.StageDirectory, OwnName + "=" + String.Join(",", OwnFeatures) + ";" + OtherName + "=" + String.Join(",", OtherFeatures) + (Restriction.Length > 0 ? "@" + Restriction : ""));
		Logger.LogInformation("Wasm: texture set {Other} added from {Stage}: {Copied} files ({CopiedMB:F1} MB) of its own in Paks/{Folder}, {Shared} files ({SharedMB:F1} MB) shared, {OwnOnly} {Own}-only",
			OtherName, Other, Copied, CopiedBytes / 1e6, Folder, Shared, SharedBytes / 1e6, OwnOnly.Count, OwnName);
		foreach (string Name in CopiedNames)
		{
			Logger.LogInformation("Wasm:   {Set} {Name}", OtherName, Name);
		}
		if (DesktopKept.Count > 0)
		{
			Logger.LogInformation("Wasm: texture set {Other} runs {Tiers} only: {Count} desktop- or deferred-tier files differ from this stage's ({Files}), and this stage's copies stay",
				OtherName, bDeferredKept ? "the forward renderer" : "the mobile renderers (forward and deferred)", DesktopKept.Count, String.Join(", ", DesktopKept));
		}
	}

	/// <summary>The page picks the set: <meta name="ue-texture-sets" content="bc=texture-compression-bc;astc=texture-compression-astc">,
	/// in order of preference; "@mobile" after a set's features: that set runs the mobile forward renderer only (the page passes
	/// it -WebGPUNoMobileDeferred -WebGPUNoSM5); "@nodesktop": the mobile renderers only, forward and deferred (-WebGPUNoSM5)</summary>
	static void WriteTextureSetsTag(DirectoryReference StageDirectory, string Sets)
	{
		FileReference Page = FileReference.Combine(StageDirectory, "index.html");
		string Tag = "<meta name=\"ue-texture-sets\" content=\"" + System.Net.WebUtility.HtmlEncode(Sets) + "\">";
		string Html = System.IO.File.ReadAllText(Page.FullName);
		string Warning;
		Html = PlaceAtHeadMarker(Html, Tag, "ue-texture-sets", Page.FullName, out Warning);
		if (Warning != null)
		{
			Logger.LogWarning("{Warning}", Warning);
		}
		System.IO.File.WriteAllText(Page.FullName, Html, new UTF8Encoding(false));
	}

	/// <summary>The marker the page template (Build/Template/index.html, or a project's Build/Wasm/Template/index.html) holds in its
	/// head for the tags the packager adds after staging</summary>
	public const string HeadMarker = "<!--UE_HEAD_INJECT-->";

	/// <summary>The page with Tag on the line after its head marker (HeadMarker, on a line of its own), in place of an earlier
	/// package's tag of the same name there. A project's own template from before the marker has none: Tag then goes before the page's first "</head>" (any
	/// case), and Warning says to add the marker; a page with neither stops the package. More than one marker stops it too (which
	/// one is the head's is not known). The manifests tag the sets' files all the same, so a page left without the tag would refuse
	/// every device</summary>
	public static string PlaceAtHeadMarker(string Html, string Tag, string Name, string PageName, out string Warning)
	{
		Warning = null;
		// the marker counts only on a line of its own (spaces aside): one inside a script's text or another tag's line is not it
		int First = -1;
		int Count = 0;
		for (int At = Html.IndexOf(HeadMarker, StringComparison.Ordinal); At >= 0; At = Html.IndexOf(HeadMarker, At + HeadMarker.Length, StringComparison.Ordinal))
		{
			int LineStart = Html.LastIndexOf('\n', Math.Max(At - 1, 0)) + 1;
			int LineEnd = Html.IndexOf('\n', At);
			string Line = Html.Substring(LineStart, (LineEnd < 0 ? Html.Length : LineEnd) - LineStart).Trim();
			if (Line == HeadMarker)
			{
				First = Count == 0 ? At : First;
				Count++;
			}
		}
		if (Count > 1)
		{
			throw new AutomationException("Wasm: {0} has {1} {2} markers, so the {3} tag cannot be placed: its page template (Build/Template/index.html, or the project's Build/Wasm/Template/index.html) needs exactly one, inside <head>",
				PageName, Count, HeadMarker, Name);
		}
		System.Text.RegularExpressions.Regex EarlierTag = new System.Text.RegularExpressions.Regex(
			"<meta name=\"" + System.Text.RegularExpressions.Regex.Escape(Name) + "\" [^>]*>\\r?\\n");
		if (Count == 1)
		{
			// an earlier package's tag of this name (this packager wrote it, on the line after the marker) is replaced
			System.Text.RegularExpressions.Match Earlier = new System.Text.RegularExpressions.Regex(
				"\\G\\r?\\n<meta name=\"" + System.Text.RegularExpressions.Regex.Escape(Name) + "\" [^>]*>").Match(Html, First + HeadMarker.Length);
			if (Earlier.Success)
			{
				return Html.Remove(Earlier.Index, Earlier.Length).Insert(Earlier.Index, "\n" + Tag);
			}
			return Html.Insert(First + HeadMarker.Length, "\n" + Tag);
		}
		// no marker (a project's own template): before the first </head> outside an HTML comment, in place of an earlier package's
		// tag on the line before it
		int HeadEnd = Html.IndexOf("</head>", StringComparison.OrdinalIgnoreCase);
		while (HeadEnd >= 0 && Html.LastIndexOf("<!--", HeadEnd, StringComparison.Ordinal) > Html.LastIndexOf("-->", HeadEnd, StringComparison.Ordinal))
		{
			HeadEnd = Html.IndexOf("</head>", HeadEnd + 1, StringComparison.OrdinalIgnoreCase);
		}
		if (HeadEnd < 0)
		{
			throw new AutomationException("Wasm: {0} has no {1} marker and no </head>, so the {2} tag cannot be placed: add {1} inside <head> of its page template (the project's Build/Wasm/Template/index.html)",
				PageName, HeadMarker, Name);
		}
		Warning = String.Format("Wasm: {0} has no {1} marker: the {2} tag went before its first </head>. Add {1} inside <head> of its page template (the project's Build/Wasm/Template/index.html)",
			PageName, HeadMarker, Name);
		int Before = Html.LastIndexOf("<meta name=\"" + Name + "\" ", HeadEnd, StringComparison.Ordinal);
		System.Text.RegularExpressions.Match Old = Before >= 0 ? EarlierTag.Match(Html, Before) : System.Text.RegularExpressions.Match.Empty;
		if (Old.Success && Old.Index == Before && Old.Index + Old.Length == HeadEnd)
		{
			return Html.Remove(Old.Index, Old.Length).Insert(Old.Index, Tag + "\n");
		}
		return Html.Insert(HeadEnd, Tag + "\n");
	}

	/// <summary>A package without -WasmAddTextureSet drops any texture set added before (its folders, wasm-texture-sets.json and
	/// the page's tag): the added set's containers came from an earlier package, which a restage may have cooked differently, so
	/// only a package with -WasmAddTextureSet makes a stage with texture sets</summary>
	static void KeepTextureSets(DeploymentContext SC)
	{
		FileReference File = FileReference.Combine(SC.StageDirectory, TextureSets.FileName);
		if (!FileReference.Exists(File))
		{
			// (a -skippak restage deletes wasm-texture-sets.json but keeps the folders named Paks with the sets' containers)
			RemoveSetFolders(SC);
			return;
		}
		List<string> Folders = new List<string>();
		using (System.Text.Json.JsonDocument Document = System.Text.Json.JsonDocument.Parse(System.IO.File.ReadAllText(File.FullName)))
		{
			foreach (System.Text.Json.JsonElement Set in Document.RootElement.GetProperty("sets").EnumerateArray())
			{
				if (Set.TryGetProperty("folder", out System.Text.Json.JsonElement Folder))
				{
					Folders.Add(Folder.GetString());
				}
			}
		}
		FileReference.Delete(File);
		foreach (DirectoryReference Old in Folders.SelectMany(F => SetFolders(SC.StageDirectory, F)).ToList())
		{
			DirectoryReference.Delete(Old, true);
		}
		RemoveSetFolders(SC);
		FileReference Page = FileReference.Combine(SC.StageDirectory, "index.html");
		if (FileReference.Exists(Page))
		{
			string Html = System.IO.File.ReadAllText(Page.FullName);
			string Without = System.Text.RegularExpressions.Regex.Replace(Html, "<meta name=\"ue-texture-sets\" content=\"[^\"]*\">\\n?", "");
			if (Without != Html)
			{
				System.IO.File.WriteAllText(Page.FullName, Without, new UTF8Encoding(false));
			}
		}
		Logger.LogInformation("Wasm: texture sets from an earlier package dropped (package with -WasmAddTextureSet to add a set again)");
	}

	/// <summary>Removes every texture set's folder: each folder directly below a folder of containers (Content/Paks/(set),
	/// Content/TierPaks/(tier)/Paks/(set); only -WasmAddTextureSet makes them). The pak file mounts every container below Content/Paks
	/// and the WebGPU RHI every one below its tier's folder, so a set folder an earlier package left (a -skippak restage keeps
	/// them, as folders named Paks, but deletes wasm-texture-sets.json) would be mounted beside this package's. The folders the stage's
	/// layout record names (RecordSetFolders) go whatever their files are called (an IoStore partition's name, pakchunk0-Wasm_ASTC_s1,
	/// does not end in the set's suffix); the name test below covers stages whose record predates the list</summary>
	static void RemoveSetFolders(DeploymentContext SC)
	{
		ContainerLayout Recorded = ReadLayoutRecord(SC.StageDirectory, SC.ShortProjectName);
		if (Recorded != null && Recorded.SetFolders.Count > 0)
		{
			foreach (DirectoryReference Set in Recorded.SetFolders.Where(x => !String.IsNullOrEmpty(x)).SelectMany(x => SetFolders(SC.StageDirectory, x)).ToList())
			{
				DirectoryReference.Delete(Set, true);
				Logger.LogInformation("Wasm: texture set folder {Folder} from an earlier package removed (layout record)", Set.MakeRelativeTo(SC.StageDirectory));
			}
			RecordSetFolders(SC, []);
		}
		foreach (DirectoryReference Folder in TierContainerSections.SelectMany(x => new[] { TierContainerFolder(SC.StageDirectory, SC.ShortProjectName, x.Tier), TierColdFolder(SC.StageDirectory, SC.ShortProjectName, x.Tier) })
			.Append(DirectoryReference.Combine(SC.StageDirectory, SC.ShortProjectName, "Content", "Paks")))
		{
			// (a set folder: an upper-case set name whose files all carry that flavor's suffix, -<Platform>_<SET>, as copied)
			foreach (DirectoryReference Set in (DirectoryReference.Exists(Folder) ? DirectoryReference.EnumerateDirectories(Folder).ToList() : new List<DirectoryReference>())
				.Where(x => x.GetDirectoryName() == x.GetDirectoryName().ToUpperInvariant() && DirectoryReference.EnumerateFiles(x, "*", SearchOption.AllDirectories)
					.All(f => f.GetFileName().Contains("_" + x.GetDirectoryName() + "."))))
			{
				DirectoryReference.Delete(Set, true);
				Logger.LogInformation("Wasm: texture set folder {Folder} from an earlier package removed", Set.MakeRelativeTo(SC.StageDirectory));
			}
		}
	}

	/// <summary>The WebGPU features a staged page says its textures need (ue-texture-formats)</summary>
	static string[] TextureFeatures(FileReference Page)
	{
		System.Text.RegularExpressions.Match Match = System.Text.RegularExpressions.Regex.Match(System.IO.File.ReadAllText(Page.FullName), "<meta name=\"ue-texture-formats\" content=\"([^\"]*)\">");
		string Value = Match.Success ? System.Net.WebUtility.HtmlDecode(Match.Groups[1].Value) : "texture-compression-bc";
		return Value.Split(',').Select(x => x.Trim()).Where(x => x.Length > 0).ToArray();
	}

	/// <summary>A texture set's name from its features: texture-compression-astc -> astc</summary>
	static string TextureSetName(string[] Features)
	{
		string Name = String.Join("+", Features.Select(x => x.StartsWith("texture-compression-", StringComparison.Ordinal) ? x.Substring("texture-compression-".Length) : x));
		return System.Text.RegularExpressions.Regex.Replace(Name.ToLowerInvariant(), "[^a-z0-9+]", "");
	}

	/// <summary>A stage's texture sets (wasm-texture-sets.json, AddTextureSet): the set a staged file belongs to, or none when
	/// every set shares it</summary>
	class TextureSets
	{
		public const string FileName = "wasm-texture-sets.json";
		string OwnName;
		HashSet<string> OwnOnly = new HashSet<string>(StringComparer.Ordinal);
		List<(string Name, string Folder)> Added = new List<(string, string)>();

		/// <summary>The path of a set's own copy of a staged container: (folder)/(set folder)/(name)</summary>
		public static string SetPath(string Relative, string Folder)
		{
			int Slash = Relative.LastIndexOf('/');
			return Relative.Substring(0, Slash) + "/" + Folder + Relative.Substring(Slash);
		}

		public static TextureSets Read(DirectoryReference StageDirectory)
		{
			TextureSets Sets = new TextureSets();
			FileReference File = FileReference.Combine(StageDirectory, FileName);
			if (!FileReference.Exists(File))
			{
				return Sets;
			}
			using (System.Text.Json.JsonDocument Document = System.Text.Json.JsonDocument.Parse(System.IO.File.ReadAllText(File.FullName)))
			{
				foreach (System.Text.Json.JsonElement Set in Document.RootElement.GetProperty("sets").EnumerateArray())
				{
					string Name = Set.GetProperty("name").GetString();
					if (Set.TryGetProperty("folder", out System.Text.Json.JsonElement Folder))
					{
						Sets.Added.Add((Name, Folder.GetString()));
						continue;
					}
					Sets.OwnName = Name;
					foreach (System.Text.Json.JsonElement Only in Set.GetProperty("only").EnumerateArray())
					{
						Sets.OwnOnly.Add(Only.GetString());
					}
				}
			}
			return Sets;
		}

		/// <summary>The set a staged file belongs to, or null when every set shares it</summary>
		public string Classify(string Relative)
		{
			foreach ((string Name, string Folder) in Added)
			{
				if (InSetFolder(Relative, Folder))
				{
					return Name;
				}
			}
			return OwnOnly.Contains(Relative) ? OwnName : null;
		}
	}

	/// <summary>A .br sibling whose file is gone (a file removed since the last package) would be served
	/// instead of a 404; remove every orphan before the siblings are written again</summary>
	static void RemoveOrphanSiblings(DirectoryReference StageDirectory)
	{
		foreach (FileReference Sibling in DirectoryReference.EnumerateFiles(StageDirectory, "*.br", SearchOption.AllDirectories).ToList())
		{
			FileReference Original = new FileReference(Sibling.FullName.Substring(0, Sibling.FullName.Length - 3));
			// also one older than its file (the file changed and no longer gets a sibling: under 1 KiB or no gain)
			if (!FileReference.Exists(Original) || FileReference.GetLastWriteTimeUtc(Sibling) < FileReference.GetLastWriteTimeUtc(Original))
			{
				FileReference.Delete(Sibling);
				Logger.LogInformation("Wasm: removed stale {Sibling}", Sibling.MakeRelativeTo(StageDirectory));
			}
		}
	}

	/// <summary>One piece of a container staged in pieces (WriteContainerPieces): "body" or "tail", the staged file (relative to
	/// the stage) and the container's bytes it holds</summary>
	sealed class ContainerPiece
	{
		public string Name = "";
		public string Relative = "";
		public long Offset;
		public long Size;
	}

	/// <summary>A piece file of a container (WriteContainerPieces): never a file of the engine's, nor one of wasm-cache.json's own</summary>
	static bool IsContainerPiece(string Relative)
	{
		return Relative.Contains("/Content/Paks/") && (Relative.EndsWith(".pak.tail") || Relative.EndsWith(".pak.body") || Relative.EndsWith(".ucas.tail") || Relative.EndsWith(".ucas.body"));
	}

	/// <summary>-WasmContainerPieces (off by default): the engine's mount of a container reads its end (a .pak's index, an IoStore
	/// container's last read block), which a whole-file download brings last, so the mount waits for the whole file. Each start-up
	/// .pak and container (not a later chunk's, which the page loads after the game is ready, and not global.ucas, read whole) is also
	/// staged as two pieces, "(file).body" and "(file).tail": the tail is the last 1 MiB read block (with the one before when the
	/// last is under 256 KiB), the body the bytes before it. wasm-cache.json lists them in the file's entry ("body" and "tail":
	/// {url, offset, size, sha1, br}); the page's data cache (sw.js) loads every tail ahead of the data, answers reads of the end from
	/// it, and loads the file as body + tail, so no byte crosses the link twice. The whole file stays staged (a page without the data
	/// cache, a failed piece), so the stage holds these containers twice. Old pieces are removed on every package, so a stage without
	/// the option has none</summary>
	static Dictionary<string, List<ContainerPiece>> WriteContainerPieces(DirectoryReference StageDirectory, bool bEnabled, ContainerLayout Layout)
	{
		Dictionary<string, List<ContainerPiece>> Result = new Dictionary<string, List<ContainerPiece>>(StringComparer.Ordinal);
		foreach (FileReference File in DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories).ToList())
		{
			string Relative = File.MakeRelativeTo(StageDirectory).Replace('\\', '/');
			if (IsContainerPiece(Relative) || (Relative.EndsWith(".br") && IsContainerPiece(Relative.Substring(0, Relative.Length - 3))))
			{
				FileReference.Delete(File);
			}
		}
		if (!bEnabled)
		{
			return Result;
		}
		const long Block = 1L << 20;
		long Bytes = 0;
		foreach (FileReference File in DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories).OrderBy(x => x.FullName, StringComparer.Ordinal).ToList())
		{
			string Relative = File.MakeRelativeTo(StageDirectory).Replace('\\', '/');
			bool bContainer = Relative.EndsWith(".pak", StringComparison.OrdinalIgnoreCase) || Relative.EndsWith(".ucas", StringComparison.OrdinalIgnoreCase);
			if (!bContainer || !Relative.Contains("/Content/Paks/") || Relative.EndsWith("/global.ucas", StringComparison.OrdinalIgnoreCase) || IsLate(Relative, Layout))
			{
				continue;
			}
			long Size = new FileInfo(File.FullName).Length;
			if (Size <= 0)
			{
				continue;
			}
			long TailOffset = ((Size - 1) / Block) * Block;
			if (Size - TailOffset < 256 * 1024)
			{
				TailOffset -= Block;
			}
			if (TailOffset < Block)
			{
				continue;   // two read blocks or less: the whole file is about as quick
			}
			List<ContainerPiece> Cut = new List<ContainerPiece>
			{
				new ContainerPiece { Name = "body", Relative = Relative + ".body", Offset = 0, Size = TailOffset },
				new ContainerPiece { Name = "tail", Relative = Relative + ".tail", Offset = TailOffset, Size = Size - TailOffset },
			};
			using (FileStream Input = System.IO.File.OpenRead(File.FullName))
			{
				foreach (ContainerPiece Piece in Cut)
				{
					Input.Seek(Piece.Offset, SeekOrigin.Begin);
					using (FileStream Output = System.IO.File.Create(Path.Combine(StageDirectory.FullName, Piece.Relative)))
					{
						CopyBytes(Input, Output, Piece.Size);
					}
				}
			}
			Result[Relative] = Cut;
			Bytes += Size;
		}
		Logger.LogInformation("Wasm: {Count} start-up containers also staged as a body and a tail ({MiB:F1} MiB; -WasmContainerPieces)", Result.Count, Bytes / 1048576.0);
		return Result;
	}

	static void CopyBytes(Stream Input, Stream Output, long Count)
	{
		byte[] Buffer = new byte[1 << 20];
		while (Count > 0)
		{
			int Read = Input.Read(Buffer, 0, (int)Math.Min(Buffer.Length, Count));
			if (Read <= 0)
			{
				throw new AutomationException("Wasm: a container ended early while staging its pieces");
			}
			Output.Write(Buffer, 0, Read);
			Count -= Read;
		}
	}

	/// <summary>-WasmNoBrotli: every .br sibling goes, so none is left from an earlier package</summary>
	static void RemoveBrotliSiblings(DirectoryReference StageDirectory)
	{
		int Count = 0;
		foreach (FileReference Sibling in DirectoryReference.EnumerateFiles(StageDirectory, "*.br", SearchOption.AllDirectories).ToList())
		{
			FileReference.Delete(Sibling);
			++Count;
		}
		Logger.LogInformation("Wasm: no Brotli siblings (-WasmNoBrotli){Removed}", Count > 0 ? $"; removed {Count} from an earlier package" : "");
	}

	/// <summary>wasm-manifest.json: [{path, url, size, sha1}] for every staged file outside the page and binaries, with "late": true
	/// on a file the page loads after the game is ready (IsLate), "tier" on a file of one renderer tier (TierOf) and "set" on a
	/// texture set's own file</summary>
	static void WriteManifest(DirectoryReference StageDirectory, ContainerLayout Layout)
	{
		List<string> Entries = new List<string>();
		TextureSets Sets = TextureSets.Read(StageDirectory);
		foreach (FileReference File in DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories).OrderBy(x => x.FullName, StringComparer.Ordinal))
		{
			string Relative = File.MakeRelativeTo(StageDirectory).Replace('\\', '/');
			if (!Relative.Contains('/') || Relative.Contains("/Binaries/") || Relative.EndsWith(".br") || Relative.EndsWith(".tmp") || Relative == "wasm-manifest.json" || IsContainerPiece(Relative) || IsLayoutRecord(Relative))
			{
				continue;
			}
			// A texture set's own file (the page passes the engine one set's)
			string Set = Sets.Classify(Relative);
			string Sha1;
			using (SHA1 Hash = SHA1.Create())
			using (FileStream Stream = System.IO.File.OpenRead(File.FullName))
			{
				Sha1 = Convert.ToHexString(Hash.ComputeHash(Stream)).ToLowerInvariant();
			}
			long Size = new FileInfo(File.FullName).Length;
			// A later or optional pak chunk's container gets its own fetch backend with small
			// chunks ("late": true; the page's data cache loads it after the game is ready), so the reads before its whole-file load
			// cost about what they ask for. The same tags as wasm-cache.json (WriteCacheList)
			Entries.Add(String.Format("  {{\"path\": \"/{0}\", \"url\": \"{0}\", \"size\": {1}, \"sha1\": \"{2}\"{3}{4}}}", Relative, Size, Sha1, PageTags(Relative, Layout),
				Set == null ? "" : ", \"set\": \"" + Set + "\""));
		}
		string Json = "[\n" + String.Join(",\n", Entries) + "\n]\n";
		System.IO.File.WriteAllText(Path.Combine(StageDirectory.FullName, "wasm-manifest.json"), Json, new UTF8Encoding(false));
		Logger.LogInformation("Wasm: wasm-manifest.json lists {Count} files", Entries.Count);
	}

	/// <summary>A manifest entry's page tags: ", \"late\": true" (IsLate) and ", \"tier\": \"(tier)\"" (TierOf). The page (sw.js,
	/// wasm-loader.js) and Build/Tools/deploy/check_stage.py read these instead of matching file names</summary>
	static string PageTags(string Relative, ContainerLayout Layout)
	{
		string Tier = TierOf(Relative);
		return (IsLate(Relative, Layout) ? ", \"late\": true" : "") + (Tier != null ? ", \"tier\": \"" + Tier + "\"" : "") + (InColdFolder(Relative) ? ", \"cold\": true" : "");
	}

	/// <summary>File names at the stage root that the page loads itself (never cached by sw.js)</summary>
	static readonly HashSet<string> PageFiles = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { "index.html", "sw.js", "wasm-manifest.json", "wasm-cache.json" };

	/// <summary>The sha1 of a WebAssembly binary's sections other than its data section and custom sections: the page's
	/// prewarm pack is keyed on it (Build/Template/wasm-prewarm.js, Build/Tools/web/prewarm_pack.py code_hash: keep the three
	/// in step). The data section holds the build time, so two builds of one source give the same hash.</summary>
	static string CodeHashOf(string Path)
	{
		byte[] Data = System.IO.File.ReadAllBytes(Path);
		using (SHA1 Hash = SHA1.Create())
		{
			int Pos = 8;
			while (Pos < Data.Length)
			{
				byte Section = Data[Pos++];
				ulong Size = 0;
				int Shift = 0;
				byte Byte = 0x80;
				// A section size is a LEB128 u32 (at most 5 bytes); one cut off by the end of the file is as malformed as one too large
				while (Byte >= 0x80 && Pos < Data.Length && Shift < 35)
				{
					Byte = Data[Pos++];
					Size |= (ulong)(Byte & 0x7F) << Shift;
					Shift += 7;
				}
				if (Byte >= 0x80 || Size > (ulong)(Data.Length - Pos))
				{
					// Seen when the link ran inside UBA on a build before the link left it: the rewritten wasm kept its old length,
					// so its last section is followed by the tail of the larger file it replaced
					throw new AutomationException("Wasm: {0} is not a valid WebAssembly binary: section {1} at byte {2} is {3} bytes, past the end of the file ({4} bytes). Delete it and link again.",
						Path, Section, Pos, Size, Data.Length);
				}
				if (Section != 0 && Section != 11)
				{
					Hash.TransformBlock(new byte[] { Section }, 0, 1, null, 0);
					Hash.TransformBlock(Data, Pos, (int)Size, null, 0);
				}
				Pos += (int)Size;
			}
			Hash.TransformFinalBlock(Array.Empty<byte>(), 0, 0);
			return Convert.ToHexString(Hash.Hash!).ToLowerInvariant();
		}
	}

	static string Sha1Of(string Path)
	{
		using (SHA1 Hash = SHA1.Create())
		using (FileStream Stream = System.IO.File.OpenRead(Path))
		{
			return Convert.ToHexString(Hash.ComputeHash(Stream)).ToLowerInvariant();
		}
	}

	/// <summary>A <name>.br sibling of each staged file that Brotli shrinks below 75 %, served with
	/// Content-Encoding: br to requests without a Range (the page's whole-file loads; Build/Tools/web/serve.py).
	/// IoStore containers (.ucas, and their pieces) get no sibling: their chunks are Oodle-compressed (the web default), and Brotli
	/// takes 2-3 % more off them (Lyra Shipping: 243 MB of .ucas to 239 MB of .br), which nearly doubles what a host stores and
	/// uploads for almost no transfer saved; a host keeps the plain container anyway, for the engine's Range reads. A project that
	/// stages its containers uncompressed (bCompressContainers=False) serves them uncompressed too</summary>
	static void WriteBrotliSiblings(DirectoryReference StageDirectory, bool bRelease, int Quality, HashSet<string> Pieced)
	{
		DateTime Started = DateTime.UtcNow;
		long Raw = 0, Packed = 0;
		int Count = 0;
		List<FileInfo> Inputs = new List<FileInfo>();
		foreach (FileReference File in DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories))
		{
			string Relative = File.MakeRelativeTo(StageDirectory).Replace('\\', '/');
			FileInfo Info = new FileInfo(File.FullName);
			if (Relative.EndsWith(".br") || Relative.EndsWith(".tmp") || Relative.EndsWith(".symbols") || Relative.StartsWith("Manifest_") || Info.Length < 1024)
			{
				continue;
			}
			// No IoStore container (.ucas or one of its pieces) gets a sibling (see the summary); a container staged in pieces loads as
			// its pieces. An old sibling of either goes
			bool bContainer = Relative.EndsWith(".ucas") || Relative.EndsWith(".ucas.body") || Relative.EndsWith(".ucas.tail");
			if (bContainer || Pieced.Contains(Relative))
			{
				string Stale = Info.FullName + ".br";
				if (System.IO.File.Exists(Stale))
				{
					System.IO.File.Delete(Stale);
				}
				continue;
			}
			Inputs.Add(Info);
		}
		// Files in parallel, largest first, so the wasm starts at once and the rest fill around it
		ParallelOptions Options = new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, Math.Min(16, Environment.ProcessorCount / 2)) };
		Parallel.ForEach(Inputs.OrderByDescending(x => x.Length), Options, Info =>
		{
			// (6.09 MB less on one Development stage, 5.13 of it on the wasm, lossless:) a 24-bit window for
			// every configuration; the quality alone trades staging time for size
			int Window = 24;
			string Target = Info.FullName + ".br";
			if (System.IO.File.Exists(Target))
			{
				System.IO.File.Delete(Target);
			}
			string Temporary = Target + ".tmp";
			CompressBrotli(Info.FullName, Temporary, Quality, Window);
			long Size = new FileInfo(Temporary).Length;
			// A host stores every sibling beside its file, and some limit a stage's total size (itch.io: 500 MB). Above 75 % the
			// saving is small for what it stores (Lyra Shipping: the mostly Oodle-compressed paks at 86-93 %, 127 MB stored to
			// save 11 MB of transfer)
			if (Size * 4 < Info.Length * 3)
			{
				System.IO.File.Move(Temporary, Target);
				Interlocked.Add(ref Raw, Info.Length);
				Interlocked.Add(ref Packed, Size);
				Interlocked.Increment(ref Count);
			}
			else
			{
				System.IO.File.Delete(Temporary);
			}
		});
		Logger.LogInformation("Wasm: Brotli ({Mode}) siblings for {Count} files, {Raw:F1} MB to {Packed:F1} MB, {Seconds:F0} s", "q" + Quality + "/24", Count, Raw / 1e6, Packed / 1e6, (DateTime.UtcNow - Started).TotalSeconds);
	}

	/// <summary>One file to Brotli at an explicit quality and window (BrotliStream fixes the window at 22 bits)</summary>
	static void CompressBrotli(string InputPath, string OutputPath, int Quality, int Window)
	{
		using (FileStream Input = System.IO.File.OpenRead(InputPath))
		using (FileStream Output = System.IO.File.Create(OutputPath))
		using (BrotliEncoder Encoder = new BrotliEncoder(Quality, Window))
		{
			byte[] Source = new byte[1 << 20];
			byte[] Destination = new byte[BrotliEncoder.GetMaxCompressedLength(Source.Length)];
			int Read;
			do
			{
				Read = Input.Read(Source, 0, Source.Length);
				bool bFinal = Read == 0;
				ReadOnlySpan<byte> Pending = new ReadOnlySpan<byte>(Source, 0, Read);
				OperationStatus Status;
				do
				{
					Status = Encoder.Compress(Pending, Destination, out int Consumed, out int Written, bFinal);
					Output.Write(Destination, 0, Written);
					Pending = Pending.Slice(Consumed);
				}
				while (Status == OperationStatus.DestinationTooSmall || (!bFinal && Pending.Length > 0));
				if (Status == OperationStatus.InvalidData)
				{
					throw new AutomationException("Wasm: Brotli failed on {0}", InputPath);
				}
			}
			while (Read > 0);
		}
	}

	/// <summary>wasm-cache.json, [{url, size, sha1, br}] for every file the page's service worker
	/// (sw.js) keeps in Cache Storage: the game's binaries and the manifest's data files. br is the .br sibling's size. A .wasm
	/// entry also has code: the hash of the binary without its data section (CodeHashOf), the stamp of the page's prewarm pack.
	/// A container staged in pieces (WriteContainerPieces) has them as "body" and "tail": {url, offset, size, sha1, br}.</summary>
	static void WriteCacheList(DirectoryReference StageDirectory, Dictionary<string, List<ContainerPiece>> Pieces, ContainerLayout Layout)
	{
		List<string> Entries = new List<string>();
		TextureSets Sets = TextureSets.Read(StageDirectory);
		foreach (FileReference File in DirectoryReference.EnumerateFiles(StageDirectory, "*", SearchOption.AllDirectories).OrderBy(x => x.FullName, StringComparer.Ordinal))
		{
			string Relative = File.MakeRelativeTo(StageDirectory).Replace('\\', '/');
			if (PageFiles.Contains(Relative) || Relative.EndsWith(".br") || Relative.EndsWith(".tmp") || Relative.EndsWith(".symbols") || !Relative.Contains('/') || IsContainerPiece(Relative) || IsLayoutRecord(Relative))   // .symbols: a debug file
			{
				continue;
			}
			string Brotli = File.FullName + ".br";
			long BrotliSize = System.IO.File.Exists(Brotli) ? new FileInfo(Brotli).Length : 0;
			string Code = Relative.EndsWith(".wasm") ? String.Format(", \"code\": \"{0}\"", CodeHashOf(File.FullName)) : "";
			string Set = Sets.Classify(Relative);
			if (Pieces.TryGetValue(Relative, out List<ContainerPiece> FilePieces))
			{
				foreach (ContainerPiece Piece in FilePieces)
				{
					string PiecePath = Path.Combine(StageDirectory.FullName, Piece.Relative);
					long PieceBrotli = System.IO.File.Exists(PiecePath + ".br") ? new FileInfo(PiecePath + ".br").Length : 0;
					Code += String.Format(", \"{0}\": {{\"url\": \"{1}\", \"offset\": {2}, \"size\": {3}, \"sha1\": \"{4}\", \"br\": {5}}}", Piece.Name, Piece.Relative, Piece.Offset, Piece.Size, Sha1Of(PiecePath), PieceBrotli);
				}
			}
			Entries.Add(String.Format("  {{\"url\": \"{0}\", \"size\": {1}, \"sha1\": \"{2}\", \"br\": {3}{4}{5}{6}}}", Relative, new FileInfo(File.FullName).Length, Sha1Of(File.FullName), BrotliSize, Code,
				Set == null ? "" : ", \"set\": \"" + Set + "\"", PageTags(Relative, Layout)));
		}
		// Whole or not at all, through a temporary file and a rename: the run step takes its presence for a finished package
		string CacheList = Path.Combine(StageDirectory.FullName, "wasm-cache.json");
		System.IO.File.WriteAllText(CacheList + ".tmp", "[\n" + String.Join(",\n", Entries) + "\n]\n", new UTF8Encoding(false));
		System.IO.File.Move(CacheList + ".tmp", CacheList, true);
		Logger.LogInformation("Wasm: wasm-cache.json lists {Count} files", Entries.Count);
	}

	static void LogServeHint()
	{
		Logger.LogInformation("Wasm: serve the staged folder with Engine/Platforms/Wasm/Build/Tools/web/serve.py (COOP/COEP) and open index.html");
	}

	public override List<string> GetDebugFileExtensions()
	{
		return new List<string> { ".symbols" };
	}

	public override bool CanHostPlatform(UnrealTargetPlatform Platform)
	{
		return false;
	}
}

/// <summary>
/// The ASTC texture set: BuildCookRun -platform=Wasm -cookflavor=ASTC cooks the flavor Wasm_ASTC (WasmTargetPlatformControls.h)
/// and stages it as a whole Wasm stage of its own (manifest, Brotli siblings, cache list), as LinuxPlatformArm64ASTC does for
/// Linux. Its page asks for texture-compression-astc in place of texture-compression-bc
/// </summary>
public class WasmPlatformASTC : WasmPlatform
{
	public override TargetPlatformDescriptor GetTargetPlatformDescriptor()
	{
		return new TargetPlatformDescriptor(UnrealTargetPlatform.Wasm, "ASTC");
	}

	public override string GetCookPlatform(bool bDedicatedServer, bool bIsClientOnly)
	{
		return base.GetCookPlatform(bDedicatedServer, bIsClientOnly) + "_ASTC";
	}

	protected override string CookedTextureFeatures(string Configured)
	{
		return Configured.Replace("texture-compression-bc", "texture-compression-astc");
	}

	/// <summary>
	/// The flavor's two ASTC block sizes, its default size and its HQ size, as TextureFormatASTC's "by size" values (0 12x12 ..
	/// 4 4x4). The class comment of FWasmASTCTargetPlatformControls (WasmTargetPlatformControls.h) says which textures take which
	/// size, and which ones a value cooks uncompressed: the web GPU API takes a compressed texture only in whole blocks, so only 2
	/// (8x8) and 4 (4x4) can fit, 8x8 not every texture. The engine's default size (CookerSettings DefaultASTCQualityBySize 3,
	/// 6x6) fits no power-of-two texture, so the flavor passes 2 and 4. The values reach the cooker as -ini overrides of the
	/// CookerSettings keys that TextureFormatASTC and the flavor read, so a change is part of the cook's config. Precedence: the
	/// cooker's own options (the -astcqualitybysize/-astcqualitybysizehq switches or those keys in this command's cooker options
	/// or -ini overrides), then a CookerSettings value the project sets away from the engine's default, then the project's
	/// ASTCQualityBySize and ASTCQualityBySizeHQ in [Wasm.ASTC] of the web engine config, then the flavor's 2 and 4
	/// </summary>
	public override string GetCookExtraCommandLine(ProjectParams Params)
	{
		// The values apply to every platform the cook process writes ASTC textures for, so they are only passed when the cook's
		// client platforms are all Wasm (the BC set ignores them; server-only cooks write no textures); an Android or iOS cook in
		// the same run keeps its own block sizes
		if (Params.ClientTargetPlatforms.Any(x => x.Type != UnrealTargetPlatform.Wasm))
		{
			Logger.LogWarning("Wasm_ASTC: the cook has other client platforms too, so its ASTC block sizes are the engine's (CookerSettings DefaultASTCQualityBySize and HQ)");
			return base.GetCookExtraCommandLine(Params);
		}
		return base.GetCookExtraCommandLine(Params)
			+ ASTCQualityArgument(Params, "astcqualitybysize", "ASTCQualityBySize", 2, 3)
			+ ASTCQualityArgument(Params, "astcqualitybysizehq", "ASTCQualityBySizeHQ", 4, 4);
	}

	/// <summary>
	/// The custom config layer the cook reads, from a -CustomConfig= in the cooker options, so block sizes a project sets in
	/// that layer are found here too
	/// </summary>
	/// <param name="Params">The command's project parameters</param>
	/// <returns>The layer's name, such as "Mobile", or an empty string when the cook uses none</returns>
	static string CookCustomConfig(ProjectParams Params)
	{
		// The cooker reads its options as a command line: a quoted value may hold spaces and the quote may open the option
		foreach (System.Text.RegularExpressions.Match Option in System.Text.RegularExpressions.Regex.Matches(Params.AdditionalCookerOptions ?? String.Empty, "\"-CustomConfig=([^\"]*)\"|-CustomConfig=(\"[^\"]*\"|[^ \"]*)", System.Text.RegularExpressions.RegexOptions.IgnoreCase))
		{
			return (Option.Groups[1].Success ? Option.Groups[1].Value : Option.Groups[2].Value).Trim('"');
		}
		return String.Empty;
	}

	/// <summary>
	/// One ASTC block size for the cook, as an -ini override of its CookerSettings key, read with the cooker's own arguments
	/// (this command's -ini overrides and cooker options, and the cook's custom config layer), not UAT's
	/// </summary>
	/// <param name="Params">The command's project parameters</param>
	/// <param name="Switch">The cooker switch, such as "astcqualitybysize"</param>
	/// <param name="Key">The [Wasm.ASTC] key, such as "ASTCQualityBySize" (the CookerSettings key is Default + Key)</param>
	/// <param name="Default">The flavor's value when the project sets none</param>
	/// <param name="EngineDefault">BaseEngine.ini's CookerSettings value</param>
	/// <returns>The override with a leading space, or an empty string when the cooker's own setting applies</returns>
	static string ASTCQualityArgument(ProjectParams Params, string Switch, string Key, int Default, int EngineDefault)
	{
		string Options = Params.AdditionalCookerOptions ?? String.Empty;
		string CookerKey = $"Default{Key}";
		if (Options.Contains($"-{Switch}=", StringComparison.OrdinalIgnoreCase) || Options.Contains($"{CookerKey}=", StringComparison.OrdinalIgnoreCase)
			|| Params.ConfigOverrideParams.Any(x => x.Contains($"{CookerKey}=", StringComparison.OrdinalIgnoreCase)))
		{
			return String.Empty;
		}
		// A cooker that reads its config from its own files (-iniFile=) decides for itself: UAT cannot read what it reads
		if (Options.Contains("-iniFile=", StringComparison.OrdinalIgnoreCase))
		{
			Logger.LogWarning("Wasm_ASTC: the cooker reads its config from -iniFile=, which UAT cannot read, so {Key} is the cooker's own", CookerKey);
			return String.Empty;
		}
		int Value = Default;
		if (Params.RawProjectPath != null)
		{
			// Only the -ini overrides of the two sections read here go to the config reader (this command's, and those in the
			// cooker options, unquoted): other overrides cannot change these keys, and the reader is not given them to parse
			string[] IniOverrides = Params.ConfigOverrideParams.Select(x => x.StartsWith('-') ? x : "-" + x)
				.Concat(Options.Split(' ', StringSplitOptions.RemoveEmptyEntries).Select(x => x.Trim('"')).Where(x => x.StartsWith("-ini:", StringComparison.OrdinalIgnoreCase)))
				.Where(x => x.Contains("[/Script/UnrealEd.CookerSettings]", StringComparison.OrdinalIgnoreCase) || x.Contains("[Wasm.ASTC]", StringComparison.OrdinalIgnoreCase))
				.ToArray();
			DirectoryReference ProjectDir = DirectoryReference.FromFile(Params.RawProjectPath);
			try
			{
				ConfigHierarchy CookerConfig = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, ProjectDir, BuildHostPlatform.Current.Platform, CookCustomConfig(Params), new CommandLineArguments(IniOverrides));
				ConfigHierarchy WebConfig = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, ProjectDir, UnrealTargetPlatform.Wasm, CookCustomConfig(Params), new CommandLineArguments(IniOverrides));
				bool bWebSet = WebConfig.GetInt32("Wasm.ASTC", Key, out int WebValue);
				if (CookerConfig.GetInt32("/Script/UnrealEd.CookerSettings", CookerKey, out int CookerValue) && CookerValue != EngineDefault)
				{
					if (bWebSet)
					{
						Logger.LogWarning("Wasm_ASTC: the project's CookerSettings {CookerKey}={CookerValue} wins over its [Wasm.ASTC] {Key}={WebValue}", CookerKey, CookerValue, Key, WebValue);
					}
					else
					{
						Logger.LogInformation("Wasm_ASTC: {Key}={Value} from the project's CookerSettings", CookerKey, CookerValue);
					}
					return String.Empty;
				}
				if (bWebSet)
				{
					Value = WebValue;
				}
			}
			catch (Exception Ex)
			{
				// An override the reader cannot parse: leave the block size to the cooker's own config rather than fail the cook
				Logger.LogWarning("Wasm_ASTC: could not read the project's config with the cook's overrides ({Message}); {Key} is the cooker's", Ex.Message, CookerKey);
				return String.Empty;
			}
		}
		Logger.LogInformation("Wasm_ASTC: {Key}={Value}", CookerKey, Value);
		return $" -ini:Engine:[/Script/UnrealEd.CookerSettings]:{CookerKey}={Value}";
	}
}
