// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;
using System.Reflection;
using AutomationTool;
using AutomationScripts;
using UnrealBuildTool;
using EpicGames.Core;
using Microsoft.Extensions.Logging;

[Help(@"Builds/Cooks/Runs a project.

For non-uprojects project targets are discovered by compiling target rule files found in the project folder.
If -map is not specified, the command looks for DefaultMap entry in the project's DefaultEngine.ini and if not found, in BaseEngine.ini.
If no DefaultMap can be found, the command falls back to /Engine/Maps/Entry.")]
[Help("project=Path", @"Project path (required), i.e: -project=QAGame, -project=Samples\BlackJack\BlackJack.uproject, -project=D:\Projects\MyProject.uproject")]
[Help("destsample", "Destination Sample name")]
[Help("foreigndest", "Foreign Destination")]
[Help("NoAutoTrim", "Disable AutoTrim completely across BOTH UAT and UBT (sets UE_DISABLE_AUTO_TRIM=1)")]
[Help("NoAutoTrimRefresh", "Skip only the UAT pre-build AutoTrim content/fingerprint refresh")]
[Help("NoVerifyAutoTrim", "Skip only the UAT post-cook AutoTrim dependency soundness gate")]
[Help(typeof(ProjectParams))]
[Help(typeof(UnrealBuild))]
[Help(typeof(CodeSign))]
public class BuildCookRun : BuildCommand, IProjectParamsHelpers
{
	public override void ExecuteBuild()
	{
		var StartTime = DateTime.UtcNow;

		// these need to be done first
		var bForeign = ParseParam("foreign");
		var bForeignCode = ParseParam("foreigncode");
		if (bForeign)
		{
			MakeForeignSample();
		}
		else if (bForeignCode)
		{
			MakeForeignCodeSample();
		}
		var Params = SetupParams();

		DoBuildCookRun(Params);

		Logger.LogInformation("BuildCookRun time: {0:0.00} s", (DateTime.UtcNow - StartTime).TotalMilliseconds / 1000);
	}

	protected ProjectParams SetupParams()
	{
		Logger.LogInformation("Setting up ProjectParams for {ProjectPath}", ProjectPath);

		var Params = new ProjectParams
		(
			Command: this,
			// Shared
			RawProjectPath: ProjectPath,
			RunChunkAssigner: ParseParam("RunChunkAssigner")
		);

		var WithTagFilter = ParseParam("WithTagFilter");
		if (WithTagFilter)
		{
			Params.StageTagMappingConfigFiles = true;
		}

		var DirectoriesToCook = ParseParamValue("cookdir");
		if (!String.IsNullOrEmpty(DirectoriesToCook))
		{
			Params.DirectoriesToCook = new ParamList<string>(DirectoriesToCook.Split('+'));
		}

		var ProjectProgramOverride = ParseParamValue("projectprogramoverride");
		if (!String.IsNullOrEmpty(ProjectProgramOverride))
		{
			Params.RawProgramProjectOverride = ParseProjectString(ProjectProgramOverride);
		}

		var DDCGraph = ParseParamValue("ddc");
		if (!String.IsNullOrEmpty(DDCGraph))
		{
			Params.DDCGraph = DDCGraph;
		}


        var InternationalizationPreset = ParseParamValue("i18npreset");
        if (!String.IsNullOrEmpty(InternationalizationPreset))
        {
            Params.InternationalizationPreset = InternationalizationPreset;
        }

        var CulturesToCook = ParseParamValue("cookcultures");
        if (!String.IsNullOrEmpty(CulturesToCook))
        {
            Params.CulturesToCook = new ParamList<string>(CulturesToCook.Split('+'));
        }

		var ReferenceContainerGlobalFileName = ParseParamValue("ReferenceContainerGlobalFileName");
		if (!String.IsNullOrEmpty(ReferenceContainerGlobalFileName))
		{
			Params.ReferenceContainerGlobalFileName = ReferenceContainerGlobalFileName;
		}

		var ReferenceContainerAdditionalPath = ParseParamValue("ReferenceContainerAdditionalPath");
		if (!String.IsNullOrEmpty(ReferenceContainerAdditionalPath))
		{
			Params.ReferenceContainerAdditionalPath = ReferenceContainerAdditionalPath;
		}

		var ReferenceContainerChangesCSVFileName = ParseParamValue("ReferenceContainerChangesCSVFileName");
		if (!String.IsNullOrEmpty(ReferenceContainerChangesCSVFileName))
		{
			Params.ReferenceContainerChangesCSVFileName = ReferenceContainerChangesCSVFileName;
		}

		var ReferenceContainerCryptoKeys = ParseParamValue("ReferenceContainerCryptoKeys");
		if (!String.IsNullOrEmpty(ReferenceContainerCryptoKeys))
		{
			Params.ReferenceContainerCryptoKeys = ReferenceContainerCryptoKeys;
		}

		if (Params.DedicatedServer)
		{
			foreach (var ServerPlatformInstance in Params.ServerTargetPlatformInstances)
			{
				ServerPlatformInstance.PlatformSetupParams(ref Params);
			}
		}
		else
		{
			foreach (var ClientPlatformInstance in Params.ClientTargetPlatformInstances)
			{
				ClientPlatformInstance.PlatformSetupParams(ref Params);
			}
		}

		List<string> PluginsToEnable = new List<string>();
		string EnablePlugins = ParseParamValue("EnablePlugins", null);
		if (!string.IsNullOrEmpty(EnablePlugins))
		{
			PluginsToEnable.AddRange(EnablePlugins.Split(new[] { ',', '+' }, StringSplitOptions.RemoveEmptyEntries));
		}

		if (PluginsToEnable.Count > 0)
		{
			Params.AdditionalCookerOptions += " -EnablePlugins=\"" + string.Join(",", PluginsToEnable) + "\"";
			Params.AdditionalBuildOptions += " -EnablePlugins=\"" + string.Join(",", PluginsToEnable) + "\"";
		}

		Params.ValidateAndLog();
		return Params;
	}

	/// <summary>
	/// In case the command line specified multiple map names with a '+', selects the first map from the list.
	/// </summary>
	/// <param name="Maps">Map(s) specified in the commandline.</param>
	/// <returns>First map or an empty string.</returns>
	private static string GetFirstMap(string Maps)
	{
		string Map = String.Empty;
		if (!String.IsNullOrEmpty(Maps))
		{
			var AllMaps = Maps.Split(new char[] { '+' }, StringSplitOptions.RemoveEmptyEntries);
			if (!IsNullOrEmpty(AllMaps))
			{
				Map = AllMaps[0];
			}
		}
		return Map;
	}

	private string GetTargetName(Type TargetRulesType)
	{
		const string TargetPostfix = "Target";
		var Name = TargetRulesType.Name;
		if (Name.EndsWith(TargetPostfix, StringComparison.InvariantCultureIgnoreCase))
		{
			Name = Name.Substring(0, Name.Length - TargetPostfix.Length);
		}
		return Name;
	}

	private string GetDefaultMap(ProjectParams Params)
	{
		const string EngineEntryMap = "/Engine/Maps/Entry";
		Logger.LogInformation("Trying to find DefaultMap in ini files");
		string DefaultMap = null;
		var ProjectFolder = GetDirectoryName(Params.RawProjectPath.FullName);
		var DefaultGameEngineConfig = CombinePaths(ProjectFolder, "Config", "DefaultEngine.ini");
		if (FileExists(DefaultGameEngineConfig))
		{
			Logger.LogInformation("Looking for DefaultMap in {DefaultGameEngineConfig}", DefaultGameEngineConfig);
			DefaultMap = GetDefaultMapFromIni(DefaultGameEngineConfig, Params.DedicatedServer);
			if (DefaultMap == null && Params.DedicatedServer)
			{
				DefaultMap = GetDefaultMapFromIni(DefaultGameEngineConfig, false);
			}
		}
		else
		{
			var BaseEngineConfig = CombinePaths(CmdEnv.LocalRoot, "Config", "BaseEngine.ini");
			if (FileExists(BaseEngineConfig))
			{
				Logger.LogInformation("Looking for DefaultMap in {BaseEngineConfig}", BaseEngineConfig);
				DefaultMap = GetDefaultMapFromIni(BaseEngineConfig, Params.DedicatedServer);
				if (DefaultMap == null && Params.DedicatedServer)
				{
					DefaultMap = GetDefaultMapFromIni(BaseEngineConfig, false);
				}
			}
		}
		// We check for null here becase null == not found
		if (DefaultMap == null)
		{
			Logger.LogInformation("No DefaultMap found, assuming: {EngineEntryMap}", EngineEntryMap);
			DefaultMap = EngineEntryMap;
		}
		else
		{
			Logger.LogInformation("Found DefaultMap={DefaultMap}", DefaultMap);
		}
		return DefaultMap;
	}

	private string GetDefaultMapFromIni(string IniFilename, bool DedicatedServer)
	{
		var IniLines = ReadAllLines(IniFilename);
		string DefaultMap = null;

		string ConfigKeyStr = "GameDefaultMap";
		if (DedicatedServer)
		{
			ConfigKeyStr = "ServerDefaultMap";
		}

		foreach (var Line in IniLines)
		{
			if (Line.StartsWith(ConfigKeyStr, StringComparison.InvariantCultureIgnoreCase))
			{
				var DefaultMapPair = Line.Split('=');
				DefaultMap = DefaultMapPair[1].Trim();
			}
			if (DefaultMap != null)
			{
				break;
			}
		}
		return DefaultMap;
	}

	protected void DoBuildCookRun(ProjectParams Params)
	{
		int WorkingCL = -1;
		if (P4Enabled && GlobalCommandLine.Submit && AllowSubmit)
		{
			WorkingCL = P4.CreateChange(P4Env.Client, String.Format("{0} build from changelist {1}", Params.ShortProjectName, P4Env.Changelist));
		}

		if (ParseParam("NoAutoTrim"))
		{
			Environment.SetEnvironmentVariable("UE_DISABLE_AUTO_TRIM", "1");
			Logger.LogInformation("[UE59 AutoTrim] -NoAutoTrim specified — set UE_DISABLE_AUTO_TRIM=1 (disabled for BOTH UAT and UBT).");
		}
		RunAutoTrimPreBuildRefresh(Params);
        Project.Build(this, Params, WorkingCL, ProjectBuildTargets.All);
		Project.Cook(Params);
		RunAutoTrimPostCookVerify(Params);
		Project.CopyBuildToStagingDirectory(Params);
		RunAutoTrimPostStageVerify(Params);
		Project.Package(Params, WorkingCL);
		Project.Archive(Params);
		Project.Deploy(Params);
		PrintRunTime();
		Project.Run(Params);
		Project.GetFile(Params);

		// Check everything in!
		if (WorkingCL != -1)
		{
			int SubmittedCL;
			P4.Submit(WorkingCL, out SubmittedCL, true, true);
		}
	}

	private static bool IsTruthyAutoTrimEnv(string Val)
	{
		if (string.IsNullOrWhiteSpace(Val))
		{
			return false;
		}
		string T = Val.Trim();
		return T == "1" || T.Equals("true", StringComparison.OrdinalIgnoreCase) || T.Equals("yes", StringComparison.OrdinalIgnoreCase);
	}

	private static string ResolveAutoTrimPythonExe(out bool bUsePy3Prefix)
	{
		bUsePy3Prefix = false;
		try
		{
			string HostPy = EnginePythonLocation.GetHostInterpreter()?.FullName;
			if (!string.IsNullOrWhiteSpace(HostPy) && File.Exists(HostPy))
			{
				return HostPy;
			}
		}
		catch
		{
			// Fall back cleanly below.
		}
		if (OperatingSystem.IsWindows())
		{
			bUsePy3Prefix = true;
			return "py";
		}
		return "python3";
	}

	private static string StripCSharpComments(string Source)
	{
		// Remove /* ... */ and // ... comments while preserving quoted string literals.
		return Regex.Replace(Source, @"(""(?:\\.|[^""\\])*""|@""(?:""""|[^""])*"")|//[^\r\n]*|/\*[\s\S]*?\*/",
			m => m.Groups[1].Success ? m.Groups[1].Value : " ");
	}

	private bool ProjectUsesAutoTrim(ProjectParams Params, out FileReference ScriptFile, out string ExplicitBaseProfile, out bool bDevModeEnabled)
	{
		ScriptFile = FileReference.Combine(new DirectoryReference(CmdEnv.LocalRoot), "Extras", "UnrealNanoWeb", "Tools", "ue59_auto_tree_shake.py");
		ExplicitBaseProfile = null;
		bDevModeEnabled = false;
		if (Params.RawProjectPath == null)
		{
			return false;
		}
		if (ParseParam("NoAutoTrim")
			|| IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_DISABLE_AUTO_TRIM"))
			|| IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_DISABLE_WEB_TREE_SHAKE")))
		{
			return false;
		}

		DirectoryReference ProjDir = Params.RawProjectPath.Directory;
		bool bCalledInTargetCs = false;
		DirectoryReference SourceDir = DirectoryReference.Combine(ProjDir, "Source");
		if (DirectoryReference.Exists(SourceDir))
		{
			foreach (FileReference TargetCs in DirectoryReference.EnumerateFiles(SourceDir, "*.Target.cs", SearchOption.AllDirectories))
			{
				try
				{
					string Clean = StripCSharpComments(File.ReadAllText(TargetCs.FullName));
					Match M = Regex.Match(Clean, @"\bApplyAuto(?:Web)?TrimProfile\s*\(\s*(?:""([^""]+)"")?");
					if (M.Success)
					{
						bCalledInTargetCs = true;
						if (M.Groups[1].Success && !string.IsNullOrWhiteSpace(M.Groups[1].Value) && ExplicitBaseProfile == null)
						{
							ExplicitBaseProfile = M.Groups[1].Value.Trim();
						}
					}
				}
				catch
				{
					// Ignore unreadable Target.cs here; UBT handles diagnostics.
				}
			}
		}

		FileReference AutoCfg = FileReference.Combine(ProjDir, "Config", "AutoTrim.json");
		FileReference LegacyCfg = FileReference.Combine(ProjDir, "Config", "WebTreeShake.json");
		if (FileReference.Exists(AutoCfg) && FileReference.Exists(LegacyCfg))
		{
			throw new AutomationException(
				"[UE59 AutoTrim] Both '{0}' and legacy '{1}' exist! Delete one so settings cannot silently shadow each other.",
				AutoCfg.FullName, LegacyCfg.FullName);
		}
		FileReference CfgFile = FileReference.Exists(AutoCfg) ? AutoCfg : (FileReference.Exists(LegacyCfg) ? LegacyCfg : null);

		// Only activate UAT hooks when Target.cs actually calls ApplyAutoTrimProfile (not merely because an unused config file exists).
		if (!bCalledInTargetCs)
		{
			return false;
		}

		if (CfgFile != null)
		{
			try
			{
				using JsonDocument Doc = JsonDocument.Parse(File.ReadAllText(CfgFile.FullName),
					new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
				JsonElement Root = Doc.RootElement;
				if (Root.TryGetProperty("Enabled", out JsonElement EnEl) && EnEl.ValueKind == JsonValueKind.False)
				{
					Logger.LogInformation("[UE59 AutoTrim] Disabled via '{Cfg}' (Enabled=false) — skipping UAT AutoTrim hooks.", CfgFile.FullName);
					return false;
				}
				if (Root.TryGetProperty("Mode", out JsonElement ModeEl) && ModeEl.ValueKind == JsonValueKind.String
					&& string.Equals(ModeEl.GetString()?.Trim(), "off", StringComparison.OrdinalIgnoreCase))
				{
					Logger.LogInformation("[UE59 AutoTrim] Disabled via '{Cfg}' (Mode=off) — skipping UAT AutoTrim hooks.", CfgFile.FullName);
					return false;
				}
				if (Root.TryGetProperty("DevModeTreeShake", out JsonElement DevEl) && DevEl.ValueKind == JsonValueKind.True)
				{
					bDevModeEnabled = true;
				}
			}
			catch (Exception Ex)
			{
				throw new AutomationException("[UE59 AutoTrim] Failed to parse '{0}': {1}", CfgFile.FullName, Ex.Message);
			}
		}

		if (!FileReference.Exists(ScriptFile))
		{
			bool bHasShipping = Params.ClientConfigsToBuild != null && Params.ClientConfigsToBuild.Contains(UnrealTargetConfiguration.Shipping);
			if (bHasShipping)
			{
				throw new AutomationException(
					"[UE59 AutoTrim] Analyzer script missing at '{0}' for Shipping build. Pass -NoAutoTrim (or UE_DISABLE_AUTO_TRIM=1) to bypass.",
					ScriptFile.FullName);
			}
			Logger.LogWarning("[UE59 AutoTrim] Analyzer script missing at '{Script}'; skipping UAT hooks in non-Shipping build.", ScriptFile.FullName);
			return false;
		}
		return true;
	}

	private static int RunAutoTrimPython(string PyExe, bool bUsePy3Prefix, IEnumerable<string> ArgList, out string StdOut, out string StdErr)
	{
		using System.Diagnostics.Process Proc = new();
		Proc.StartInfo.FileName = PyExe;
		if (bUsePy3Prefix)
		{
			Proc.StartInfo.ArgumentList.Add("-3");
		}
		foreach (string A in ArgList)
		{
			Proc.StartInfo.ArgumentList.Add(A);
		}
		Proc.StartInfo.UseShellExecute = false;
		Proc.StartInfo.RedirectStandardOutput = true;
		Proc.StartInfo.RedirectStandardError = true;
		Proc.StartInfo.StandardOutputEncoding = System.Text.Encoding.UTF8;
		Proc.StartInfo.StandardErrorEncoding = System.Text.Encoding.UTF8;
		Proc.StartInfo.CreateNoWindow = true;
		Proc.Start();
		var OutTask = Proc.StandardOutput.ReadToEndAsync();
		var ErrTask = Proc.StandardError.ReadToEndAsync();
		Proc.WaitForExit();
		StdOut = OutTask.GetAwaiter().GetResult();
		StdErr = ErrTask.GetAwaiter().GetResult();
		return Proc.ExitCode;
	}

	private void RunAutoTrimPreBuildRefresh(ProjectParams Params)
	{
		if (ParseParam("NoAutoTrimRefresh") || !Params.Build || Params.SkipBuildClient)
		{
			return;
		}
		if (!ProjectUsesAutoTrim(Params, out FileReference ScriptFile, out string ExplicitBaseProfile, out bool bDevModeEnabled))
		{
			return;
		}
		bool bHasShipping = Params.ClientConfigsToBuild != null && Params.ClientConfigsToBuild.Contains(UnrealTargetConfiguration.Shipping);
		bool bForce = IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_FORCE_AUTO_TRIM"))
			|| IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_FORCE_WEB_TREE_SHAKE"));
		if (!bHasShipping && !bForce && !bDevModeEnabled)
		{
			return;
		}
		if (Params.ClientTargetPlatformInstances == null || Params.ClientTargetPlatformInstances.Count == 0)
		{
			return;
		}

		string PyExe = ResolveAutoTrimPythonExe(out bool bUsePy3);
		bool bCliBuildAsLibrary = ParseParam("BuildAsLibrary") || ParseParam("build-as-library");
		HashSet<string> SeenPlats = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
		foreach (Platform Plat in Params.ClientTargetPlatformInstances)
		{
			string PlatName = Plat.PlatformType.ToString();
			if (!SeenPlats.Add(PlatName))
			{
				continue;
			}
			bool bPlatBuildAsLibrary = bCliBuildAsLibrary;
			if (!bPlatBuildAsLibrary && (Plat.PlatformType == UnrealTargetPlatform.Android || Plat.PlatformType == UnrealTargetPlatform.IOS))
			{
				ConfigHierarchy EngineConfig = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, Params.RawProjectPath.Directory, Plat.PlatformType);
				string Section = Plat.PlatformType == UnrealTargetPlatform.Android
					? "/Script/AndroidRuntimeSettings.AndroidRuntimeSettings"
					: "/Script/IOSRuntimeSettings.IOSRuntimeSettings";
				EngineConfig.GetBool(Section, "bBuildAsLibrary", out bPlatBuildAsLibrary);
			}
			List<string> Args = new()
			{
				ScriptFile.FullName,
				Params.RawProjectPath.FullName,
				"--ubt-only",
				"--non-interactive",
				"--platform",
				PlatName,
			};
			if (!string.IsNullOrWhiteSpace(ExplicitBaseProfile))
			{
				Args.Add("--base-profile");
				Args.Add(ExplicitBaseProfile);
			}
			if (bPlatBuildAsLibrary)
			{
				Args.Add("--build-as-library");
			}
			Logger.LogInformation("[UE59 AutoTrim] Pre-build content/source fingerprint refresh for {Project} [{Platform}{LibTag}]...",
				Params.ShortProjectName, PlatName, bPlatBuildAsLibrary ? " Library" : "");
			int ExitCode = RunAutoTrimPython(PyExe, bUsePy3, Args, out string StdOut, out string StdErr);
			if (!string.IsNullOrWhiteSpace(StdOut))
			{
				Logger.LogInformation("{Output}", StdOut.TrimEnd());
			}
			if (ExitCode != 0)
			{
				if (!string.IsNullOrWhiteSpace(StdErr))
				{
					Logger.LogError("{Error}", StdErr.TrimEnd());
				}
				string Kind = ExitCode == 2 ? "invalid AutoTrim configuration" : "pre-build analyzer error";
				throw new AutomationException(
					"[UE59 AutoTrim] Pre-build refresh failed ({0}, exit {1}) for {2} [{3}]. Fix Config/AutoTrim.json or pass -NoAutoTrim.",
					Kind, ExitCode, Params.ShortProjectName, PlatName);
			}
		}
	}

	private void RunAutoTrimPostCookVerify(ProjectParams Params)
	{
		if (ParseParam("NoVerifyAutoTrim") || (!Params.Cook && !Params.Stage))
		{
			return;
		}
		if (!ProjectUsesAutoTrim(Params, out FileReference ScriptFile, out _, out bool bDevModeEnabled))
		{
			return;
		}
		bool bForce = IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_FORCE_AUTO_TRIM"))
			|| IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_FORCE_WEB_TREE_SHAKE"));
		List<UnrealTargetConfiguration> ConfigsToVerify = (Params.ClientConfigsToBuild ?? new List<UnrealTargetConfiguration>())
			.Where(c => c == UnrealTargetConfiguration.Shipping || bForce || bDevModeEnabled)
			.Distinct()
			.ToList();
		if (ConfigsToVerify.Count == 0 || Params.ClientTargetPlatformInstances == null || Params.ClientTargetPlatformInstances.Count == 0)
		{
			return;
		}

		List<string> Targets = (Params.ClientCookedTargets != null && Params.ClientCookedTargets.Count > 0)
			? Params.ClientCookedTargets.ToList()
			: new List<string> { Params.ShortProjectName };

		string PyExe = ResolveAutoTrimPythonExe(out bool bUsePy3);
		DirectoryReference ProjDir = Params.RawProjectPath.Directory;
		HashSet<string> SeenChecks = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

		foreach (Platform Plat in Params.ClientTargetPlatformInstances)
		{
			string PlatName = Plat.PlatformType.ToString();
			string CookPlat = Plat.GetCookPlatform(false, Params.Client);
			DirectoryReference CookedDir = !string.IsNullOrWhiteSpace(Params.CookOutputDir)
				? new DirectoryReference(Params.CookOutputDir)
				: DirectoryReference.Combine(ProjDir, "Saved", "Cooked", CookPlat);
			if (!DirectoryReference.Exists(CookedDir))
			{
				throw new AutomationException(
					"[UE59 AutoTrim] Post-cook soundness gate cannot find cooked directory '{0}' (refusing to fall back silently to raw Content/). " +
					"Ensure cooking ran or pass -NoVerifyAutoTrim.",
					CookedDir.FullName);
			}

			foreach (string TargetName in Targets)
			{
				foreach (UnrealTargetConfiguration Config in ConfigsToVerify)
				{
					string DedupKey = $"{TargetName}|{PlatName}|{Config}|{CookedDir.FullName}";
					if (!SeenChecks.Add(DedupKey))
					{
						continue;
					}
					FileReference ReceiptFile = TargetReceipt.GetDefaultPath(ProjDir, TargetName, Plat.PlatformType, Config, null);
					if (!FileReference.Exists(ReceiptFile))
					{
						// Also check architecture-specific receipts under Binaries/<Plat>/<Target>-<Plat>-<Config>*.target (never Development fallback!).
						DirectoryReference BinPlatDir = DirectoryReference.Combine(ProjDir, "Binaries", PlatName);
						string Pattern = Config == UnrealTargetConfiguration.Development
							? $"{TargetName}.target"
							: $"{TargetName}-{PlatName}-{Config}*.target";
						FileReference ArchReceipt = DirectoryReference.Exists(BinPlatDir)
							? DirectoryReference.EnumerateFiles(BinPlatDir, Pattern, SearchOption.TopDirectoryOnly).FirstOrDefault()
							: null;
						if (ArchReceipt != null)
						{
							ReceiptFile = ArchReceipt;
						}
					}
					if (!FileReference.Exists(ReceiptFile))
					{
						throw new AutomationException(
							"[UE59 AutoTrim] Post-cook soundness gate failed: expected build receipt '{0}' for {1} [{2} {3}] does not exist. " +
							"Build the target first or pass -NoVerifyAutoTrim.",
							ReceiptFile.FullName, TargetName, PlatName, Config);
					}

					List<string> Args = new()
					{
						ScriptFile.FullName,
						Params.RawProjectPath.FullName,
						"--verify-cooked",
						CookedDir.FullName,
						"--receipt",
						ReceiptFile.FullName,
						"--platform",
						PlatName,
					};
					string CustomConfigVal = ParseParamValue("CustomConfig", "");
					if (!string.IsNullOrWhiteSpace(CustomConfigVal))
					{
						Args.Add("--custom-config");
						Args.Add(CustomConfigVal.Trim());
					}
					if (Params.SkipIoStore)
					{
						Args.Add("--skip-iostore");
					}
					Logger.LogInformation("[UE59 AutoTrim] Post-cook dependency soundness gate for {Target} [{Platform} {Config}]...", TargetName, PlatName, Config);
					int ExitCode = RunAutoTrimPython(PyExe, bUsePy3, Args, out string StdOut, out string StdErr);
					if (!string.IsNullOrWhiteSpace(StdOut))
					{
						Logger.LogInformation("{Output}", StdOut.TrimEnd());
					}
					if (ExitCode != 0)
					{
						if (!string.IsNullOrWhiteSpace(StdErr))
						{
							Logger.LogError("{Error}", StdErr.TrimEnd());
						}
						string Reason = ExitCode == 4
							? "one or more cooked /Script modules or subsystem switches are missing from the linked binary receipt"
							: (ExitCode == 2 ? "invalid AutoTrim configuration" : "verifier tool error");
						throw new AutomationException(
							"[UE59 AutoTrim] Post-cook dependency soundness gate FAILED for {0} [{1} {2}] (exit {3}: {4}). " +
							"See the diagnostic & HOW TO FIX instructions above (or pass -NoVerifyAutoTrim / -NoAutoTrim).",
							TargetName, PlatName, Config, ExitCode, Reason);
					}
				}
			}
		}
	}

	private void RunAutoTrimPostStageVerify(ProjectParams Params)
	{
		if (Params == null || !Params.Stage || Params.RawProjectPath == null)
		{
			return;
		}
		if (ParseParam("NoVerifyAutoTrim") || ParseParam("NoAutoTrim"))
		{
			return;
		}
		if (!ProjectUsesAutoTrim(Params, out FileReference ScriptFile, out _, out bool bDevModeEnabled))
		{
			return;
		}
		bool bForce = IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_FORCE_AUTO_TRIM"))
			|| IsTruthyAutoTrimEnv(Environment.GetEnvironmentVariable("UE_FORCE_WEB_TREE_SHAKE"));
		List<UnrealTargetConfiguration> ConfigsToVerify = (Params.ClientConfigsToBuild ?? new List<UnrealTargetConfiguration>())
			.Where(c => c == UnrealTargetConfiguration.Shipping || bForce || bDevModeEnabled)
			.Distinct()
			.ToList();
		if (ConfigsToVerify.Count == 0 || Params.ClientTargetPlatformInstances == null || Params.ClientTargetPlatformInstances.Count == 0)
		{
			return;
		}

		List<string> Targets = (Params.ClientCookedTargets != null && Params.ClientCookedTargets.Count > 0)
			? Params.ClientCookedTargets.ToList()
			: new List<string> { Params.ShortProjectName };

		string PyExe = ResolveAutoTrimPythonExe(out bool bUsePy3);
		DirectoryReference ProjDir = Params.RawProjectPath.Directory;
		DirectoryReference BaseStageDir = !string.IsNullOrWhiteSpace(Params.BaseStageDirectory)
			? new DirectoryReference(Params.BaseStageDirectory)
			: DirectoryReference.Combine(ProjDir, "Saved", "StagedBuilds");

		foreach (Platform Plat in Params.ClientTargetPlatformInstances)
		{
			string PlatName = Plat.PlatformType.ToString();
			string CookPlat = Plat.GetCookPlatform(false, Params.Client);
			DirectoryReference StagePlatDir = DirectoryReference.Combine(BaseStageDir, CookPlat);
			if (!DirectoryReference.Exists(StagePlatDir))
			{
				StagePlatDir = DirectoryReference.Combine(BaseStageDir, PlatName);
			}
			if (!DirectoryReference.Exists(StagePlatDir))
			{
				StagePlatDir = BaseStageDir;
			}

			foreach (string TargetName in Targets)
			{
				foreach (UnrealTargetConfiguration Config in ConfigsToVerify)
				{
					FileReference ReceiptFile = TargetReceipt.GetDefaultPath(ProjDir, TargetName, Plat.PlatformType, Config, null);
					if (!FileReference.Exists(ReceiptFile))
					{
						DirectoryReference BinPlatDir = DirectoryReference.Combine(ProjDir, "Binaries", PlatName);
						string Pattern = Config == UnrealTargetConfiguration.Development
							? $"{TargetName}.target"
							: $"{TargetName}-{PlatName}-{Config}*.target";
						FileReference ArchReceipt = DirectoryReference.Exists(BinPlatDir)
							? DirectoryReference.EnumerateFiles(BinPlatDir, Pattern, SearchOption.TopDirectoryOnly).FirstOrDefault()
							: null;
						if (ArchReceipt != null)
						{
							ReceiptFile = ArchReceipt;
						}
					}
					if (!FileReference.Exists(ReceiptFile))
					{
						continue;
					}

					List<string> Args = new()
					{
						ScriptFile.FullName,
						Params.RawProjectPath.FullName,
						"--verify-staged",
						StagePlatDir.FullName,
						"--receipt",
						ReceiptFile.FullName,
						"--platform",
						PlatName,
					};
					string CustomConfigVal = ParseParamValue("CustomConfig", "");
					if (!string.IsNullOrWhiteSpace(CustomConfigVal))
					{
						Args.Add("--custom-config");
						Args.Add(CustomConfigVal.Trim());
					}
					if (Params.SkipIoStore)
					{
						Args.Add("--skip-iostore");
					}
					Logger.LogInformation("[UE59 AutoTrim] Post-stage container verification for {Target} [{Platform} {Config}] in {StageDir}...", TargetName, PlatName, Config, StagePlatDir.FullName);
					int ExitCode = RunAutoTrimPython(PyExe, bUsePy3, Args, out string StdOut, out string StdErr);
					if (!string.IsNullOrWhiteSpace(StdOut))
					{
						Logger.LogInformation("{Output}", StdOut.TrimEnd());
					}
					if (ExitCode != 0)
					{
						if (!string.IsNullOrWhiteSpace(StdErr))
						{
							Logger.LogError("{Error}", StdErr.TrimEnd());
						}
						throw new AutomationException(
							"[UE59 AutoTrim] Post-stage container verification FAILED for {0} [{1} {2}] in '{3}' (exit {4}).",
							TargetName, PlatName, Config, StagePlatDir.FullName, ExitCode);
					}
				}
			}
		}
	}

	private void MakeForeignSample()
	{
		string Sample = "BlankProject";
		var DestSample = ParseParamValue("DestSample", "CopiedBlankProject");
		var Src = CombinePaths(CmdEnv.LocalRoot, "Samples", "SampleGames", Sample);
		if (!DirectoryExists(Src))
		{
			throw new AutomationException("Can't find source directory to make foreign sample {0}.", Src);
		}

		var Dest = ParseParamValue("ForeignDest", CombinePaths(@"C:\testue\foreign\", DestSample + "_ _Dir"));
		Logger.LogInformation("Make a foreign sample {Src} -> {Dest}", Src, Dest);

		CloneDirectory(Src, Dest);

		DeleteDirectory_NoExceptions(CombinePaths(Dest, "Intermediate"));
		DeleteDirectory_NoExceptions(CombinePaths(Dest, "Saved"));

		RenameFile(CombinePaths(Dest, Sample + ".uproject"), CombinePaths(Dest, DestSample + ".uproject"));

		var IniFile = CombinePaths(Dest, "Config", "DefaultEngine.ini");
		var Ini = new VersionFileUpdater(new FileReference(IniFile));
		Ini.ReplaceLine("GameName=", DestSample);
		Ini.Commit();
	}

	private void MakeForeignCodeSample()
	{
		string Sample = "PlatformerGame";
		string DestSample = "PlatformerGame";
		var Src = CombinePaths(CmdEnv.LocalRoot, Sample);
		if (!DirectoryExists(Src))
		{
			throw new AutomationException("Can't find source directory to make foreign sample {0}.", Src);
		}

		var Dest = ParseParamValue("ForeignDest", CombinePaths(@"C:\testue\foreign\", DestSample + "_ _Dir"));
		Logger.LogInformation("Make a foreign sample {Src} -> {Dest}", Src, Dest);

		CloneDirectory(Src, Dest);
		DeleteDirectory_NoExceptions(CombinePaths(Dest, "Intermediate"));
		DeleteDirectory_NoExceptions(CombinePaths(Dest, "Saved"));
		DeleteDirectory_NoExceptions(CombinePaths(Dest, "Plugins", "FootIK", "Intermediate"));

		//RenameFile(CombinePaths(Dest, Sample + ".uproject"), CombinePaths(Dest, DestSample + ".uproject"));

		var IniFile = CombinePaths(Dest, "Config", "DefaultEngine.ini");
		var Ini = new VersionFileUpdater(new FileReference(IniFile));
		Ini.ReplaceLine("GameName=", DestSample);
		Ini.Commit();
	}

	private FileReference ProjectFullPath;
	public virtual FileReference ProjectPath
	{
		get
		{
			if (ProjectFullPath == null)
			{
				ProjectFullPath = ParseProjectParam();

				if (ProjectFullPath == null)
				{
					throw new AutomationException("No project file specified. Use -project=<project>.");
				}
			}

			return ProjectFullPath;
		}
	}
}
