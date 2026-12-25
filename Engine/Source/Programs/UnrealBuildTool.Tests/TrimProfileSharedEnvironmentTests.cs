// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.IO;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests
{
	/// <summary>
	/// A monolithic project target in the shared build environment can carry plugin lists (UBT compiles the Projects module for
	/// it), a modular one cannot, a trim profile cannot set LinkType, and a trim profile is a makefile dependency of the target.
	/// </summary>
	[TestClass]
	public class TrimProfileSharedEnvironmentTests
	{
		static TargetRules CreateGameRules(string projectDirectory, out RulesAssembly rulesAssembly, UnrealTargetPlatform? platform = null, UnrealTargetConfiguration configuration = UnrealTargetConfiguration.Development)
		{
			using SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(projectDirectory, "Source"));
			using SafeTestFile targetFile = new(File.ReadAllText(Path.Combine(TestDirs.Stubs.FullName, "TargetStubs", "TestStub.Target.ubttest")), "TestStub.Target.cs", testSourceDirectory.TemporaryDirectory);
			using SafeTestFile uprojectFile = TestDirs.CreateUniqueUproject(projectDirectory);
			FileReference uproject = new(uprojectFile.TemporaryFile);
			rulesAssembly = RulesCompiler.CreateTargetRulesAssembly(uproject, "TestStub", false, false, false, null, false, new TestLogger());
			return rulesAssembly.CreateTargetRules("TestStub", platform ?? UnrealTargetPlatform.Win64, configuration, null, uproject, null, new TestLogger());
		}

		[TestMethod]
		public void MonolithicSharedTargetAcceptsPluginLists()
		{
			using SafeTestDirectory root = TestDirs.Create();
			TargetRules rules = CreateGameRules(root.TemporaryDirectory, out RulesAssembly rulesAssembly);
			rules.BuildEnvironment = TargetBuildEnvironment.Shared; // as on an installed engine
			rules.EnablePlugins.Add("EnhancedInput");
			rules.DisablePlugins.Add("ExamplePlugin");

			UEBuildTarget.ValidateSharedEnvironment(rulesAssembly, "TestStub", null!, rules);
		}

		[TestMethod]
		public void ModularSharedTargetRefusesPluginLists()
		{
			using SafeTestDirectory root = TestDirs.Create();
			TargetRules rules = CreateGameRules(root.TemporaryDirectory, out RulesAssembly rulesAssembly);
			rules.BuildEnvironment = TargetBuildEnvironment.Shared;
			rules.LinkType = TargetLinkType.Modular;
			rules.EnablePlugins.Add("EnhancedInput");

			Assert.ThrowsExactly<BuildException>(() => UEBuildTarget.ValidateSharedEnvironment(rulesAssembly, "TestStub", null!, rules));
		}

		[TestMethod]
		public void TrimProfileRefusesLinkTypeAndIsAMakefileDependency()
		{
			using SafeTestDirectory root = TestDirs.Create();
			TargetRules rules = CreateGameRules(root.TemporaryDirectory, out RulesAssembly _);
			DirectoryReference profileDirectory = DirectoryReference.Combine(new DirectoryReference(root.TemporaryDirectory), "Config", "TrimProfiles");
			DirectoryReference.CreateDirectory(profileDirectory);
			FileReference goodProfile = FileReference.Combine(profileDirectory, "TestGood.json");
			FileReference badProfile = FileReference.Combine(profileDirectory, "TestLinkType.json");
			File.WriteAllText(goodProfile.FullName, "{ \"EnablePlugins\": [ \"EnhancedInput\" ], \"bExcludeEngineTestModules\": true }");
			File.WriteAllText(badProfile.FullName, "{ \"LinkType\": \"Modular\" }");

			rules.ApplyTrimProfile("TestGood");
			CollectionAssert.Contains(rules.ExternalDependencies, goodProfile.FullName);
			CollectionAssert.Contains(rules.EnablePlugins, "EnhancedInput");

			BuildException ex = Assert.ThrowsExactly<BuildException>(() => rules.ApplyTrimProfile("TestLinkType"));
			StringAssert.Contains(ex.Message, "LinkType", System.StringComparison.Ordinal);
			Assert.AreEqual(TargetLinkType.Monolithic, rules.LinkType);
		}

		[TestMethod]
		public void TrimProfileAppliesConfigurationSpecificBlocks()
		{
			using SafeTestDirectory root = TestDirs.Create();
			DirectoryReference profileDirectory = DirectoryReference.Combine(new DirectoryReference(root.TemporaryDirectory), "Config", "TrimProfiles");
			DirectoryReference.CreateDirectory(profileDirectory);
			FileReference configProfile = FileReference.Combine(profileDirectory, "TestConfigs.json");
			File.WriteAllText(configProfile.FullName, """
				{
					"Development": {
						"bDisableDebugInfoForGeneratedCode": true,
						"DebugInfoLineTablesOnly": "EnginePlugins",
						"DebugInfoSimpleTemplateNames": "Full"
					},
					"Test": {
						"bDisableDebugInfoForGeneratedCode": true,
						"DebugInfoLineTablesOnly": "Full"
					},
					"Shipping": {
						"bUseAdaptiveUnityBuild": false,
						"DebugInfoLineTablesOnly": "Full"
					},
					"Platforms": {
						"Win64": {
							"Test": {
								"bExcludeEngineTestModules": true
							}
						}
					}
				}
				""");

			TargetRules devRules = CreateGameRules(root.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development);
			devRules.ApplyTrimProfile("TestConfigs");
			Assert.IsTrue(devRules.bDisableDebugInfoForGeneratedCode);
			Assert.AreEqual(DebugInfoMode.EnginePlugins, devRules.DebugInfoLineTablesOnly);
			Assert.AreEqual(DebugInfoMode.Full, devRules.DebugInfoSimpleTemplateNames);
			Assert.IsTrue(devRules.bUseAdaptiveUnityBuild);
			Assert.IsFalse(devRules.bExcludeEngineTestModules);

			using SafeTestDirectory rootTest = TestDirs.Create();
			DirectoryReference profileDirectoryTest = DirectoryReference.Combine(new DirectoryReference(rootTest.TemporaryDirectory), "Config", "TrimProfiles");
			DirectoryReference.CreateDirectory(profileDirectoryTest);
			File.Copy(configProfile.FullName, FileReference.Combine(profileDirectoryTest, "TestConfigs.json").FullName);
			TargetRules testRules = CreateGameRules(rootTest.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Test);
			testRules.ApplyTrimProfile("TestConfigs");
			Assert.IsTrue(testRules.bDisableDebugInfoForGeneratedCode);
			Assert.AreEqual(DebugInfoMode.Full, testRules.DebugInfoLineTablesOnly);
			Assert.IsTrue(testRules.bExcludeEngineTestModules);

			using SafeTestDirectory rootShip = TestDirs.Create();
			DirectoryReference profileDirectoryShip = DirectoryReference.Combine(new DirectoryReference(rootShip.TemporaryDirectory), "Config", "TrimProfiles");
			DirectoryReference.CreateDirectory(profileDirectoryShip);
			File.Copy(configProfile.FullName, FileReference.Combine(profileDirectoryShip, "TestConfigs.json").FullName);
			TargetRules shipRules = CreateGameRules(rootShip.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Shipping);
			shipRules.ApplyTrimProfile("TestConfigs");
			Assert.IsFalse(shipRules.bUseAdaptiveUnityBuild);
			Assert.AreEqual(DebugInfoMode.Full, shipRules.DebugInfoLineTablesOnly);
			Assert.IsFalse(shipRules.bDisableDebugInfoForGeneratedCode);
		}

		[TestMethod]
		public void ResolveClangTrimPathsModeAndPrefixFormatting()
		{
			string? prev = System.Environment.GetEnvironmentVariable("UE_CLANG_TRIM_PATHS");
			try
			{
				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", null);
				Assert.AreEqual(ClangTrimPathsMode.Macro, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.Default, false));
				Assert.AreEqual(ClangTrimPathsMode.Object, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.Default, true));
				Assert.AreEqual(ClangTrimPathsMode.None, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.None, true));

				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", "object");
				Assert.AreEqual(ClangTrimPathsMode.Object, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.Default, false));

				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", "all");
				Assert.AreEqual(ClangTrimPathsMode.Object, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.None, false));

				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", "macro");
				Assert.AreEqual(ClangTrimPathsMode.Macro, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.Object, true));

				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", "off");
				Assert.AreEqual(ClangTrimPathsMode.None, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.Object, true));

				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", "auto");
				Assert.AreEqual(ClangTrimPathsMode.Object, CompilerToolchainOverlay.ResolveClangTrimPathsMode(ClangTrimPathsMode.None, true));

				Assert.AreEqual("\"-fmacro-prefix-map=C:\\\\Users\\\\Dev\\\\Engine=..\"", ClangToolChain.FormatPrefixMapArgument("-fmacro-prefix-map", @"C:\Users\Dev\Engine", ".."));
				Assert.IsNull(ClangToolChain.FormatPrefixMapArgument("-ffile-prefix-map", "/tmp/bad=path", "."));
			}
			finally
			{
				System.Environment.SetEnvironmentVariable("UE_CLANG_TRIM_PATHS", prev);
			}
		}

		[TestMethod]
		public void LeanDevDebugInfoAppliesOnlyToDevAndTest()
		{
			string? prev = System.Environment.GetEnvironmentVariable("UE_LEAN_DEV_DEBUG_INFO");
			try
			{
				System.Environment.SetEnvironmentVariable("UE_LEAN_DEV_DEBUG_INFO", "1");
				using SafeTestDirectory rootDev = TestDirs.Create();
				TargetRules dev = CreateGameRules(rootDev.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development);
				Assert.IsTrue(CompilerToolchainOverlay.IsLeanDevDebugInfoEnabled(new ReadOnlyTargetRules(dev)));

				using SafeTestDirectory rootTest = TestDirs.Create();
				TargetRules test = CreateGameRules(rootTest.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Test);
				Assert.IsTrue(CompilerToolchainOverlay.IsLeanDevDebugInfoEnabled(new ReadOnlyTargetRules(test)));

				using SafeTestDirectory rootDebug = TestDirs.Create();
				TargetRules dbg = CreateGameRules(rootDebug.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Debug);
				Assert.IsFalse(CompilerToolchainOverlay.IsLeanDevDebugInfoEnabled(new ReadOnlyTargetRules(dbg)));

				using SafeTestDirectory rootShip = TestDirs.Create();
				TargetRules ship = CreateGameRules(rootShip.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Shipping);
				Assert.IsFalse(CompilerToolchainOverlay.IsLeanDevDebugInfoEnabled(new ReadOnlyTargetRules(ship)));

				System.Environment.SetEnvironmentVariable("UE_LEAN_DEV_DEBUG_INFO", "0");
				dev.bLeanDevDebugInfo = true;
				Assert.IsFalse(CompilerToolchainOverlay.IsLeanDevDebugInfoEnabled(new ReadOnlyTargetRules(dev)));
			}
			finally
			{
				System.Environment.SetEnvironmentVariable("UE_LEAN_DEV_DEBUG_INFO", prev);
			}
		}

		[TestMethod]
		public void OptimizeForSizeListFileFallsBackToEngineAndMobileColdListIsValid()
		{
			using SafeTestDirectory root = TestDirs.Create();
			TargetRules rules = CreateGameRules(root.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Android, UnrealTargetConfiguration.Shipping);
			rules.UnityOptimizeForSizeListFile = "Config/TrimProfiles/MobileColdFiles.txt";

			FileReference? resolved = Unity.GetOptimizeForSizeListFile(new ReadOnlyTargetRules(rules));
			Assert.IsNotNull(resolved);
			FileReference expectedEngineFile = FileReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Config", "TrimProfiles", "MobileColdFiles.txt");
			Assert.AreEqual(expectedEngineFile, resolved);
			Assert.IsTrue(FileReference.Exists(resolved), $"Expected {resolved} to exist");

			// Every non-comment entry in MobileColdFiles.txt must exist under the repository root.
			int entryCount = 0;
			foreach (string rawLine in FileReference.ReadAllLines(resolved))
			{
				int commentIdx = rawLine.IndexOf('#', System.StringComparison.Ordinal);
				string entry = (commentIdx >= 0 ? rawLine[..commentIdx] : rawLine).Trim();
				if (entry.Length == 0)
				{
					continue;
				}
				entryCount++;
				FileReference sourceFile = FileReference.Combine(UnrealBuildBase.Unreal.RootDirectory, entry);
				Assert.IsTrue(FileReference.Exists(sourceFile), $"MobileColdFiles.txt entry not found: {entry}");
			}
			Assert.IsGreaterThan(50, entryCount, "MobileColdFiles.txt should contain curated cold files");

			// Project-local file overrides Engine fallback.
			FileReference projectOverride = FileReference.Combine(new DirectoryReference(root.TemporaryDirectory), "Config", "TrimProfiles", "MobileColdFiles.txt");
			DirectoryReference.CreateDirectory(projectOverride.Directory);
			File.WriteAllText(projectOverride.FullName, "Source/GameCold.cpp\n");
			Assert.AreEqual(projectOverride, Unity.GetOptimizeForSizeListFile(new ReadOnlyTargetRules(rules)));

			// Absolute paths short-circuit cleanly.
			rules.UnityOptimizeForSizeListFile = expectedEngineFile.FullName;
			Assert.AreEqual(expectedEngineFile, Unity.GetOptimizeForSizeListFile(new ReadOnlyTargetRules(rules)));

			// Cross-project cache isolation: two projects sharing the same Engine list file must resolve relative entries under their own project dirs.
			using SafeTestDirectory rootA = TestDirs.Create();
			using SafeTestDirectory rootB = TestDirs.Create();
			FileReference sharedList = FileReference.Combine(new DirectoryReference(root.TemporaryDirectory), "SharedColdList.txt");
			File.WriteAllText(sharedList.FullName, "Source/CustomCold.cpp\n");
			TargetRules rulesA = CreateGameRules(rootA.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Android, UnrealTargetConfiguration.Shipping);
			TargetRules rulesB = CreateGameRules(rootB.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Android, UnrealTargetConfiguration.Shipping);
			rulesA.UnityOptimizeForSizeListFile = sharedList.FullName;
			rulesB.UnityOptimizeForSizeListFile = sharedList.FullName;
			System.Collections.Generic.HashSet<FileReference>? filesA = Unity.GetOptimizeForSizeFiles(new ReadOnlyTargetRules(rulesA));
			System.Collections.Generic.HashSet<FileReference>? filesB = Unity.GetOptimizeForSizeFiles(new ReadOnlyTargetRules(rulesB));
			Assert.IsNotNull(filesA);
			Assert.IsNotNull(filesB);
			Assert.IsTrue(filesA.Contains(FileReference.Combine(new DirectoryReference(rootA.TemporaryDirectory), "Source", "CustomCold.cpp")));
			Assert.IsFalse(filesA.Contains(FileReference.Combine(new DirectoryReference(rootB.TemporaryDirectory), "Source", "CustomCold.cpp")));
			Assert.IsTrue(filesB.Contains(FileReference.Combine(new DirectoryReference(rootB.TemporaryDirectory), "Source", "CustomCold.cpp")));
			Assert.IsFalse(filesB.Contains(FileReference.Combine(new DirectoryReference(rootA.TemporaryDirectory), "Source", "CustomCold.cpp")));
		}

		[TestMethod]
		public void MobileTrimProfilesWireMobileColdFilesInShippingOnly()
		{
			FileReference expectedEngineColdList = FileReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Config", "TrimProfiles", "MobileColdFiles.txt");
			foreach (string profileName in new[] { "MobileHighEnd", "AndroidLowSpec2021", "MetaQuest3" })
			{
				using SafeTestDirectory rootDev = TestDirs.Create();
				TargetRules devRules = CreateGameRules(rootDev.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Android, UnrealTargetConfiguration.Development);
				devRules.ApplyTrimProfile(profileName);
				Assert.IsNull(devRules.UnityOptimizeForSizeListFile, $"{profileName} Development should not incur cold-file non-PCH bucket overhead");

				using SafeTestDirectory rootShip = TestDirs.Create();
				TargetRules shipRules = CreateGameRules(rootShip.TemporaryDirectory, out RulesAssembly _, UnrealTargetPlatform.Android, UnrealTargetConfiguration.Shipping);
				shipRules.ApplyTrimProfile(profileName);
				Assert.AreEqual("Config/TrimProfiles/MobileColdFiles.txt", shipRules.UnityOptimizeForSizeListFile, $"{profileName} Shipping should wire MobileColdFiles.txt");
				Assert.AreEqual(expectedEngineColdList, Unity.GetOptimizeForSizeListFile(new ReadOnlyTargetRules(shipRules)));
			}
		}

		[TestMethod]
		public void PgoLayoutEnvOptOutsAndLldCapabilities()
		{
			string? prevDisabled = System.Environment.GetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN");
			string? prevMfs = System.Environment.GetEnvironmentVariable("UE_DISABLE_MFS");
			string? prevTemporal = System.Environment.GetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO");
			string? prevStartup = System.Environment.GetEnvironmentVariable("UE_PGO_STARTUP_SORT");
			string? prevBpComp = System.Environment.GetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT");
			try
			{
				System.Environment.SetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN", null);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_MFS", null);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO", null);
				System.Environment.SetEnvironmentVariable("UE_PGO_STARTUP_SORT", null);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT", null);
				Assert.IsFalse(CompilerToolchainOverlay.IsMfsDisabled());
				Assert.IsFalse(CompilerToolchainOverlay.IsTemporalPgoDisabled());
				Assert.IsFalse(CompilerToolchainOverlay.IsPgoStartupSortEnabled());
				Assert.IsFalse(CompilerToolchainOverlay.IsBPCompressionSortDisabled());

				System.Environment.SetEnvironmentVariable("UE_PGO_STARTUP_SORT", "1");
				Assert.IsTrue(CompilerToolchainOverlay.IsPgoStartupSortEnabled());

				System.Environment.SetEnvironmentVariable("UE_DISABLE_MFS", "1");
				System.Environment.SetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO", "true");
				System.Environment.SetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT", "yes");
				Assert.IsTrue(CompilerToolchainOverlay.IsMfsDisabled());
				Assert.IsTrue(CompilerToolchainOverlay.IsTemporalPgoDisabled());
				Assert.IsFalse(CompilerToolchainOverlay.IsPgoStartupSortEnabled());
				Assert.IsTrue(CompilerToolchainOverlay.IsBPCompressionSortDisabled());

				// UE_DISABLE_COMPILER_TOOLCHAIN=1 must disable MFS, temporal PGO, and startup sort for clean stock baselines.
				System.Environment.SetEnvironmentVariable("UE_DISABLE_MFS", null);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO", null);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT", null);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN", "1");
				Assert.IsTrue(CompilerToolchainOverlay.IsMfsDisabled());
				Assert.IsTrue(CompilerToolchainOverlay.IsTemporalPgoDisabled());
				Assert.IsFalse(CompilerToolchainOverlay.IsPgoStartupSortEnabled());

				System.Environment.SetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN", null);
				FileReference? lld = CompilerToolchainOverlay.ResolveTool("ld.lld");
				if (lld != null)
				{
					System.Environment.SetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO", "1");
					System.Environment.SetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT", "1");
					Assert.IsFalse(CompilerToolchainOverlay.SupportsBPStartupSort(lld));
					Assert.IsFalse(CompilerToolchainOverlay.SupportsBPCompressionSortSection(lld));

					System.Environment.SetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO", "0");
					System.Environment.SetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT", "0");
					Assert.IsTrue(CompilerToolchainOverlay.SupportsBPStartupSort(lld));
					Assert.IsTrue(CompilerToolchainOverlay.SupportsBPCompressionSortSection(lld));
					Assert.IsTrue(CompilerToolchainOverlay.SupportsCallGraphProfileSortCdsort(lld));
				}
			}
			finally
			{
				System.Environment.SetEnvironmentVariable("UE_DISABLE_COMPILER_TOOLCHAIN", prevDisabled);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_MFS", prevMfs);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_TEMPORAL_PGO", prevTemporal);
				System.Environment.SetEnvironmentVariable("UE_PGO_STARTUP_SORT", prevStartup);
				System.Environment.SetEnvironmentVariable("UE_DISABLE_BP_COMPRESSION_SORT", prevBpComp);
			}
		}
	}
}
