// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests
{
	[TestClass]
	public class TargetRulesTests
	{
		[TestMethod]
		public void TestNoStaticDestructorsClangVersion()
		{
			// -fc++-static-destructors=thread-local is in the first LLVM 20 release; 20.0.x are main-branch snapshots
			Assert.IsFalse(UEBuildTarget.SupportsNoStaticDestructors(null));
			Assert.IsFalse(UEBuildTarget.SupportsNoStaticDestructors(new System.Version(19, 1, 7)));
			Assert.IsFalse(UEBuildTarget.SupportsNoStaticDestructors(new System.Version(20, 0, 9)));
			Assert.IsTrue(UEBuildTarget.SupportsNoStaticDestructors(new System.Version(20, 1, 0)));
			Assert.IsTrue(UEBuildTarget.SupportsNoStaticDestructors(new System.Version(23, 1, 4)));
		}

		[TestMethod]
		public void TestTargetRequiresUniqueEnvironmentFirstOrder()
		{
			DirectoryReference testStubsDirectory = TestDirs.Stubs;

			// Generate ephemeral TargetRules & uproject files
			using (SafeTestDirectory testRootDirectory = TestDirs.Create())
			using (SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source")))
			using (SafeTestFile testEditorTargetTestFile = new(File.ReadAllText(Path.Combine(testStubsDirectory.FullName, "TargetStubs", "TestStubEditor.Target.ubttest")), "TestStubEditor.Target.cs", testSourceDirectory.TemporaryDirectory))
			using (SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory))
			{
				FileReference testUproject = new(testUprojectTestFile.TemporaryFile);

				// Generate rules assembly & subsequent targets
				RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStubEditor", false, false, false, null, false, new TestLogger());
				TargetRules testTargetRules = generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, null, new TestLogger());
				string? baseTarget = null;

				// Do not mutate the object
				{
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsFalse(result);
				}

				// Mutate the object against a RequiresUniqueEnvironment
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel;
					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = WarningLevel.Warning;
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsTrue(result);

					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = preWarningLevel;
				}

				// Mutate the object against a RequiresUniqueEnvironment (Clang only)
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.NonTrivialMemAccessWarningLevel;
					testTargetRules.CppCompileWarningSettings.NonTrivialMemAccessWarningLevel = WarningLevel.Warning;
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsTrue(result);

					testTargetRules.CppCompileWarningSettings.NonTrivialMemAccessWarningLevel = preWarningLevel;
				}

				// Mutate the object against a RequiresUniqueEnvironment (Default warning set)
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel;
					testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel = WarningLevel.Error;
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsTrue(result);

					testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel = WarningLevel.Warning;
					result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsFalse(result);

					testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel = preWarningLevel;
				}

				// Mutate the object against a RequiresUniqueEnvironment, and set bOverrideBuildEnvironment=true
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel;
					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = WarningLevel.Warning;
					testTargetRules.bOverrideBuildEnvironment = true;

					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsFalse(result);

					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = preWarningLevel;
				}
			}
		}

		[TestMethod]
		public void TestTargetRequiresUniqueEnvironmentWasmPlatform()
		{
			// Found by name, so this project builds without the Wasm platform extension
			if (typeof(TargetRules).GetProperty("WasmPlatform") is not PropertyInfo wasmPlatformProperty)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			// The web settings that change how engine modules compile, and only those
			HashSet<string> expectedUnique = [
				"Malloc", "bSimd128", "bSseEmulation", "bHonorSizeOptimization", "LTO", "ExtraCompileArgs", "bICU", "bPsymLines",
				"bModernWasmISA", "bWholeProgramVTables", "bAggressiveBinaryenSize", "bNoLongjmp",
				"bNoStaticDestructorsNone", "bNoPthread", "bMinimalFileSystem", "bWebGPUCompatMode",
			];

			DirectoryReference testStubsDirectory = TestDirs.Stubs;

			using (SafeTestDirectory testRootDirectory = TestDirs.Create())
			using (SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source")))
			using (SafeTestFile testEditorTargetTestFile = new(File.ReadAllText(Path.Combine(testStubsDirectory.FullName, "TargetStubs", "TestStubEditor.Target.ubttest")), "TestStubEditor.Target.cs", testSourceDirectory.TemporaryDirectory))
			using (SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory))
			{
				FileReference testUproject = new(testUprojectTestFile.TemporaryFile);
				RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStubEditor", false, false, false, null, false, new TestLogger());
				// A Win64 editor target: UBT compares the web settings for every target in a shared build environment
				TargetRules testTargetRules = generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, null, new TestLogger());
				object wasmPlatform = wasmPlatformProperty.GetValue(testTargetRules) ?? throw new InvalidOperationException("TargetRules.WasmPlatform is null");
				FieldInfo[] fields = wasmPlatform.GetType().GetFields(BindingFlags.Public | BindingFlags.Instance);

				Assert.IsTrue(fields.Where(x => x.GetCustomAttribute<RequiresUniqueBuildEnvironmentAttribute>() != null).Select(x => x.Name).ToHashSet().SetEquals(expectedUnique));

				foreach (FieldInfo field in fields)
				{
					object? value = field.GetValue(wasmPlatform);
					field.SetValue(wasmPlatform, ChangedValue(value));
					Dictionary<string, (string?, string?)> changedProperties = [];
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, changedProperties, out _);
					field.SetValue(wasmPlatform, value);

					Assert.AreEqual(expectedUnique.Contains(field.Name), result, field.Name);
					Assert.AreEqual(expectedUnique.Contains(field.Name), changedProperties.ContainsKey(field.Name), field.Name);
				}
			}
		}

		[TestMethod]
		public void TestWasmCrashSymbolsDefaultToBuildMachines()
		{
			// Found by name, so this project builds without the Wasm platform extension
			if (typeof(TargetRules).GetProperty("WasmPlatform") is not PropertyInfo wasmPlatformProperty)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			Type rulesType = wasmPlatformProperty.PropertyType;
			bool Get(object rules, string name) => (bool)(rulesType.GetField(name)?.GetValue(rules) ?? throw new InvalidOperationException($"WasmTargetRules.{name} is missing"));
			object NewRules(params string[] arguments)
			{
				object rules = Activator.CreateInstance(rulesType) ?? throw new InvalidOperationException("WasmTargetRules could not be made");
				new CommandLineArguments(arguments).ApplyTo(rules, new TestLogger());
				return rules;
			}

			// The crash symbols and their line records: on by default on build machines (IsBuildMachine=1) only
			Assert.AreEqual(Unreal.IsBuildMachine(), Get(NewRules(), "bWritePsym"));
			Assert.AreEqual(Unreal.IsBuildMachine(), Get(NewRules(), "bPsymLines"));

			// The command line wins over the default either way
			Assert.IsTrue(Get(NewRules("-WasmPsymLines"), "bPsymLines"));
			Assert.IsFalse(Get(NewRules("-NoWasmPsymLines"), "bPsymLines"));
			Assert.IsTrue(Get(NewRules("-WasmPsym"), "bWritePsym"));
			Assert.IsFalse(Get(NewRules("-NoWasmPsym"), "bWritePsym"));
		}

		/// <summary>
		/// A different value of the same type: a bool negated, an int plus one, a string with a suffix
		/// </summary>
		/// <param name="value">The current value</param>
		/// <returns>The different value</returns>
		static object ChangedValue(object? value) => value switch
		{
			bool flag => !flag,
			int number => number + 1,
			string text => text + "-changed",
			null => throw new InvalidOperationException("No changed value for null"),
			_ => throw new InvalidOperationException($"No changed value for {value.GetType().Name}"),
		};

		[TestMethod]
		public void TestWasmPrecompiledCoreRefusesAllocatorsItCannotLink()
		{
			Action<string, ModuleRules, ReadOnlyTargetRules>? throwIfCannotLink = GetWasmPlatformMethod<Action<string, ModuleRules, ReadOnlyTargetRules>>("ThrowIfPrecompiledCoreCannotLinkAllocator");
			if (throwIfCannotLink == null)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			RunOnStubEditorTargetRules(testTargetRules =>
			{
				// Set here: this machine's BuildConfiguration.xml applies to the rules
				testTargetRules.bOverrideBuildEnvironment = false;
				testTargetRules.bDisableLinking = false;
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Shared;
				ReadOnlyTargetRules target = new(testTargetRules);
				ModuleRules core = new(target) { bUsePrecompiled = true };

				// A precompiled Core calls emmalloc's memory statistics functions: dlmalloc lacks them, none links no malloc at all, and
				// Emscripten has no allocator by the third name (a misspelt emmalloc variant)
				(string Allocator, string Says)[] refused = [("dlmalloc", "-WasmMalloc=mimalloc"), ("none", "provide malloc and free"), ("emmalloc-memvalidat", "is not an allocator Emscripten has")];
				foreach ((string allocator, string says) in refused)
				{
					SetWasmSetting(testTargetRules, "Malloc", allocator);
					BuildLogEventException ex = Assert.ThrowsExactly<BuildLogEventException>(() => throwIfCannotLink("Core", core, target), $"Malloc = {allocator}");
					StringAssert.Contains(ex.Message, allocator, StringComparison.Ordinal);
					StringAssert.Contains(ex.Message, says, StringComparison.Ordinal);
				}

				// emmalloc and its variants define those functions, and mimalloc runs on emmalloc
				string[] linked = ["emmalloc", "emmalloc-memvalidate", "mimalloc"];
				foreach (string allocator in linked)
				{
					SetWasmSetting(testTargetRules, "Malloc", allocator);
					throwIfCannotLink("Core", core, target);
				}

				// Only a build that links the engine's precompiled Core: not another module, not a Core compiled by this build, not without
				// linking, and not in a unique build environment or for a program, whose precompiled Core is the target's own
				SetWasmSetting(testTargetRules, "Malloc", "dlmalloc");
				throwIfCannotLink("Engine", core, target);
				core.bUsePrecompiled = false;
				throwIfCannotLink("Core", core, target);
				core.bUsePrecompiled = true;
				testTargetRules.bDisableLinking = true;
				throwIfCannotLink("Core", core, target);
				testTargetRules.bDisableLinking = false;
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Unique;
				throwIfCannotLink("Core", core, target);
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Shared;
				testTargetRules.Type = TargetType.Program;
				throwIfCannotLink("Core", core, target);
				testTargetRules.Type = TargetType.Editor;

				// UBT's opt-out, for an engine whose Core was compiled for another allocator; a name Emscripten lacks never links
				testTargetRules.bOverrideBuildEnvironment = true;
				throwIfCannotLink("Core", core, target);
				SetWasmSetting(testTargetRules, "Malloc", "none");
				throwIfCannotLink("Core", core, target);
				SetWasmSetting(testTargetRules, "Malloc", "emmalloc-memvalidat");
				Assert.ThrowsExactly<BuildLogEventException>(() => throwIfCannotLink("Core", core, target));
			});
		}

		[TestMethod]
		public void TestWasmPrecompiledCoreWarnsAboutProjectOnlySettings()
		{
			Action<string, ModuleRules, ReadOnlyTargetRules, ILogger>? warnAboutSettings = GetWasmPlatformMethod<Action<string, ModuleRules, ReadOnlyTargetRules, ILogger>>("WarnAboutSettingsForPrecompiledCore");
			if (warnAboutSettings == null)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			RunOnStubEditorTargetRules(testTargetRules =>
			{
				// Set here: this machine's BuildConfiguration.xml applies to the rules
				testTargetRules.bAllowLTCG = false;
				testTargetRules.bOverrideBuildEnvironment = false;
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Shared;
				testTargetRules.bDisableLinking = false;
				ReadOnlyTargetRules target = new(testTargetRules);
				ModuleRules core = new(target) { bUsePrecompiled = true };
				CaptureLogger logger = new();

				// Default web settings: nothing
				warnAboutSettings("Core", core, target, logger);
				Assert.AreEqual(0, logger.Events.Count);

				// One warning for each setting the engine's precompiled modules were compiled without, for mimalloc, and for an allocator
				// that bOverrideBuildEnvironment lets through
				void ExpectOneWarning(string says)
				{
					logger.Events.Clear();
					warnAboutSettings("Core", core, target, logger);
					Assert.AreEqual(1, logger.Events.Count, says);
					Assert.AreEqual(LogLevel.Warning, logger.Events[0].Level, says);
					Assert.AreEqual(KnownLogEvents.Validation, logger.Events[0].Id, says);
					StringAssert.Contains(logger.Events[0].ToString(), says, StringComparison.Ordinal);
				}

				SetWasmSetting(testTargetRules, "bHonorSizeOptimization", true);
				ExpectOneWarning("-WasmSizeOpt (WasmPlatform.bHonorSizeOptimization)");
				SetWasmSetting(testTargetRules, "bHonorSizeOptimization", false);
				SetWasmSetting(testTargetRules, "LTO", "thin");
				ExpectOneWarning("-WASMLTO=thin (WasmPlatform.LTO)");
				SetWasmSetting(testTargetRules, "LTO", String.Empty);
				testTargetRules.bAllowLTCG = true;
				ExpectOneWarning("-LTCG");
				testTargetRules.bAllowLTCG = false;
				SetWasmSetting(testTargetRules, "Malloc", "mimalloc");
				ExpectOneWarning("The allocator mimalloc ");
				testTargetRules.bOverrideBuildEnvironment = true;
				SetWasmSetting(testTargetRules, "Malloc", "dlmalloc");
				ExpectOneWarning("bOverrideBuildEnvironment lets");
				SetWasmSetting(testTargetRules, "Malloc", "none");
				ExpectOneWarning("the game provides malloc and free");

				// Only for a build that links the engine's precompiled Core: not another module, not a Core compiled by this build, not
				// without linking, and not in a unique build environment or for a program
				SetWasmSetting(testTargetRules, "bHonorSizeOptimization", true);
				logger.Events.Clear();
				warnAboutSettings("Engine", core, target, logger);
				testTargetRules.bDisableLinking = true;
				warnAboutSettings("Core", core, target, logger);
				testTargetRules.bDisableLinking = false;
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Unique;
				warnAboutSettings("Core", core, target, logger);
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Shared;
				testTargetRules.Type = TargetType.Program;
				warnAboutSettings("Core", core, target, logger);
				testTargetRules.Type = TargetType.Editor;
				core.bUsePrecompiled = false;
				warnAboutSettings("Core", core, target, logger);
				Assert.AreEqual(0, logger.Events.Count);
			});
		}

		[TestMethod]
		public void TestWasmICUIsDecidedAfterTheTargetConstructor()
		{
			if (GetRegisteredWasmPlatform() is not UnrealTargetPlatform wasm)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			// The platform's ResetTarget runs before the target's constructor and its ValidateTarget after it: WasmPlatform.bICU decides,
			// from the command line or the constructor, whatever the constructor sets bCompileICU to; a program never gets ICU. The
			// platform warns only when the constructor itself set a bCompileICU the decision overrides, and when a program asks for ICU
			(string ConstructorBody, string[] Arguments, bool bExpected, string? Warning)[] cases =
			[
				(String.Empty, [], false, null),
				(String.Empty, ["-WasmICU"], true, null),
				("WasmPlatform.bICU = true;", [], true, null),
				("WasmPlatform.bICU = false;", ["-WasmICU"], false, null),
				("bCompileICU = false; WasmPlatform.bICU = true;", [], true, null),
				("bCompileICU = true;", [], false, "sets bCompileICU = True"),
				("bCompileICU = false;", ["-WasmICU"], true, "sets bCompileICU = False"),
				("Type = TargetType.Program;", ["-WasmICU"], false, "is a program"),
				("Type = TargetType.Program; bCompileICU = false;", ["-WasmICU"], false, "is a program"),
				("Type = TargetType.Program; bCompileICU = true;", [], false, "is a program"),
			];
			foreach ((string constructorBody, string[] arguments, bool bExpected, string? warning) in cases)
			{
				string name = $"constructor '{constructorBody}', arguments '{String.Join(" ", arguments)}'";
				s_wasmPlatformLog.Events.Clear();
				RunOnStubGameTargetRules(wasm, constructorBody, arguments, testTargetRules => Assert.AreEqual(bExpected, testTargetRules.bCompileICU, name));
				string[] warnings = [.. s_wasmPlatformLog.Events.Where(x => x.Level == LogLevel.Warning && x.ToString().Contains("ICU", StringComparison.Ordinal)).Select(x => x.ToString())];
				if (warning == null)
				{
					Assert.AreEqual(0, warnings.Length, $"{name}: {String.Join(" | ", warnings)}");
				}
				else
				{
					Assert.AreEqual(1, warnings.Length, $"{name}: {String.Join(" | ", warnings)}");
					StringAssert.Contains(warnings[0], warning, StringComparison.Ordinal, name);
				}
			}
		}

		[TestMethod]
		public void TestWasmICUWithUniqueIfNeeded()
		{
			if (GetRegisteredWasmPlatform() is not UnrealTargetPlatform wasm)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			// UniqueIfNeeded compares the game with the engine's game target (made without the command line) and logs the properties
			// that differ: never an ICU setting for a game that asks for nothing (no transient bCompileICU between the platform's two
			// passes), and the ICU settings for one built with -WasmICU, which then gets a unique build environment
			static string Differences(CaptureLogger logger) => String.Join(" | ", logger.Events.Select(x => x.ToString()).Where(x => x.Contains("BuildEnvironment to Unique", StringComparison.Ordinal)));
			CaptureLogger plain = new();
			RunOnStubGameTargetRules(wasm, "BuildEnvironment = TargetBuildEnvironment.UniqueIfNeeded;", [], testTargetRules => Assert.IsFalse(testTargetRules.bCompileICU), plain);
			Assert.IsFalse(Differences(plain).Contains("ICU", StringComparison.Ordinal), Differences(plain));
			CaptureLogger withICU = new();
			RunOnStubGameTargetRules(wasm, "BuildEnvironment = TargetBuildEnvironment.UniqueIfNeeded;", ["-WasmICU"], testTargetRules =>
			{
				Assert.IsTrue(testTargetRules.bCompileICU);
				Assert.AreEqual(TargetBuildEnvironment.Unique, testTargetRules.BuildEnvironment);
			}, withICU);
			StringAssert.Contains(Differences(withICU), "bCompileICU", StringComparison.Ordinal);
		}

		[TestMethod]
		public void TestWasmICURefusedWhereItCannotLink()
		{
			Action<string, ModuleRules, ReadOnlyTargetRules, bool, bool>? throwIfICUCannotLink = GetWasmPlatformMethod<Action<string, ModuleRules, ReadOnlyTargetRules, bool, bool>>("ThrowIfICUCannotLink");
			if (throwIfICUCannotLink == null)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			RunOnStubEditorTargetRules(testTargetRules =>
			{
				// Set here: this machine's BuildConfiguration.xml applies to the rules
				testTargetRules.bOverrideBuildEnvironment = false;
				testTargetRules.bDisableLinking = false;
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Shared;
				testTargetRules.bCompileICU = true;
				ReadOnlyTargetRules target = new(testTargetRules);
				ModuleRules core = new(target) { bUsePrecompiled = false };

				// A build that compiles its own Core links ICU, whatever an engine's precompiled Core has
				throwIfICUCannotLink("Core", core, target, false, true);

				// The engine's precompiled Core must have the same ICU choice, in both directions, bOverrideBuildEnvironment or not
				core.bUsePrecompiled = true;
				foreach (bool bOverride in new[] { false, true })
				{
					testTargetRules.bOverrideBuildEnvironment = bOverride;
					testTargetRules.bCompileICU = true;
					BuildLogEventException withICU = Assert.ThrowsExactly<BuildLogEventException>(() => throwIfICUCannotLink("Core", core, target, false, true));
					StringAssert.Contains(withICU.Message, "builds with ICU", StringComparison.Ordinal);
					throwIfICUCannotLink("Core", core, target, true, true);
					testTargetRules.bCompileICU = false;
					BuildLogEventException withoutICU = Assert.ThrowsExactly<BuildLogEventException>(() => throwIfICUCannotLink("Core", core, target, true, true));
					StringAssert.Contains(withoutICU.Message, "compiled with ICU", StringComparison.Ordinal);
					throwIfICUCannotLink("Core", core, target, false, true);
				}
				testTargetRules.bOverrideBuildEnvironment = false;

				// -UsePrecompiled in a source tree: the Core is taken to have the default, so ICU is refused with that advice
				testTargetRules.bCompileICU = true;
				BuildLogEventException sourceTree = Assert.ThrowsExactly<BuildLogEventException>(() => throwIfICUCannotLink("Core", core, target, false, false));
				StringAssert.Contains(sourceTree.Message, "Build without -UsePrecompiled", StringComparison.Ordinal);
				testTargetRules.bCompileICU = false;
				throwIfICUCannotLink("Core", core, target, false, false);

				// Only Core, and only a build that links the engine's precompiled Core
				testTargetRules.bCompileICU = true;
				throwIfICUCannotLink("Engine", core, target, false, true);
				testTargetRules.BuildEnvironment = TargetBuildEnvironment.Unique;
				throwIfICUCannotLink("Core", core, target, false, true);
			});
		}

		[TestMethod]
		public void TestWasmCoreICUCheckReadsTheEngineReceipt()
		{
			Action<string, ModuleRules, ReadOnlyTargetRules, DirectoryReference, bool>? checkICUForCore = GetWasmPlatformMethod<Action<string, ModuleRules, ReadOnlyTargetRules, DirectoryReference, bool>>("CheckICUForCore");
			if (checkICUForCore == null || GetRegisteredWasmPlatform() is not UnrealTargetPlatform wasm)
			{
				Assert.Inconclusive("This UnrealBuildTool has no Wasm platform extension");
				return;
			}

			// A stub engine folder: Binaries/Wasm/UnrealGame.target (Development, and DebugGame's engine objects) and
			// UnrealGame-Wasm-Shipping.target, each written per case
			using SafeTestDirectory engine = SafeTestDirectory.CreateTestDirectory(Path.Combine(Path.GetTempPath(), $"UbtWasmIcuEngine-{Guid.NewGuid():N}"));
			DirectoryReference engineDirectory = new(engine.TemporaryDirectory);
			DirectoryReference binaries = DirectoryReference.Combine(engineDirectory, "Binaries", "Wasm");
			DirectoryReference.CreateDirectory(binaries);
			static string Receipt(string configuration, string? properties) =>
				"{\"TargetName\": \"UnrealGame\", \"Platform\": \"Wasm\", \"Configuration\": \"" + configuration + "\", \"TargetType\": \"Game\", " +
				"\"Version\": {\"MajorVersion\": 5, \"MinorVersion\": 9, \"PatchVersion\": 0}, \"AdditionalProperties\": " + (properties ?? "[]") + "}";
			const string WithICU = "[{\"Name\": \"WasmICU\", \"Value\": \"true\"}]";
			const string WithoutICU = "[{\"Name\": \"WasmICU\", \"Value\": \"false\"}]";
			const string Older = "[{\"Name\": \"SDK\", \"Value\": \"6.0.10\"}]";

			// (configuration, receipt file, its properties or null for no file, the game's -WasmICU, whether Core's check refuses)
			(UnrealTargetConfiguration Configuration, string File, string? Properties, bool bICU, bool bRefused)[] cases =
			[
				(UnrealTargetConfiguration.Development, "UnrealGame.target", WithICU, true, false),
				(UnrealTargetConfiguration.Development, "UnrealGame.target", WithICU, false, true),
				(UnrealTargetConfiguration.Development, "UnrealGame.target", WithoutICU, true, true),
				(UnrealTargetConfiguration.Development, "UnrealGame.target", WithoutICU, false, false),
				(UnrealTargetConfiguration.Development, "UnrealGame.target", Older, true, true),
				(UnrealTargetConfiguration.Development, "UnrealGame.target", null, true, true),
				(UnrealTargetConfiguration.Development, "UnrealGame.target", null, false, false),
				(UnrealTargetConfiguration.DebugGame, "UnrealGame.target", WithICU, true, false),
				(UnrealTargetConfiguration.DebugGame, "UnrealGame.target", WithoutICU, true, true),
				(UnrealTargetConfiguration.Shipping, "UnrealGame-Wasm-Shipping.target", WithICU, true, false),
			];
			foreach ((UnrealTargetConfiguration configuration, string file, string? properties, bool bICU, bool bRefused) in cases)
			{
				foreach (FileReference old in DirectoryReference.EnumerateFiles(binaries))
				{
					FileReference.Delete(old);
				}
				FileReference receipt = FileReference.Combine(binaries, file);
				if (properties != null)
				{
					FileReference.WriteAllText(receipt, Receipt(configuration == UnrealTargetConfiguration.DebugGame ? "Development" : configuration.ToString(), properties));
				}
				string name = $"{configuration} {file} {properties ?? "no receipt"} -WasmICU={bICU}";
				RunOnStubGameTargetRules(wasm, "BuildEnvironment = TargetBuildEnvironment.Shared;", bICU ? ["-WasmICU"] : [], testTargetRules =>
				{
					// Set here: this machine's BuildConfiguration.xml applies to the rules
					testTargetRules.bOverrideBuildEnvironment = false;
					testTargetRules.bDisableLinking = false;
					ReadOnlyTargetRules target = new(testTargetRules);
					ModuleRules core = new(target) { bUsePrecompiled = true };
					// an installed engine: its receipt decides, and becomes a dependency
					if (bRefused)
					{
						BuildLogEventException ex = Assert.ThrowsExactly<BuildLogEventException>(() => checkICUForCore("Core", core, target, engineDirectory, true), name);
						StringAssert.Contains(ex.Message, "installed engine", StringComparison.Ordinal, name);
					}
					else
					{
						checkICUForCore("Core", core, target, engineDirectory, true);
					}
					Assert.AreEqual(properties != null, core.ExternalDependencies.Contains(receipt.FullName), name);

					// a source tree (-UsePrecompiled): the receipt is not read; ICU is refused, no ICU passes
					ModuleRules sourceCore = new(target) { bUsePrecompiled = true };
					if (bICU)
					{
						BuildLogEventException ex = Assert.ThrowsExactly<BuildLogEventException>(() => checkICUForCore("Core", sourceCore, target, engineDirectory, false), name);
						StringAssert.Contains(ex.Message, "Build without -UsePrecompiled", StringComparison.Ordinal, name);
					}
					else
					{
						checkICUForCore("Core", sourceCore, target, engineDirectory, false);
					}
					Assert.AreEqual(0, sourceCore.ExternalDependencies.Count, name);
				}, configuration: configuration);
			}
		}

		/// <summary>
		/// The log of the Wasm platform this test run registers (GetRegisteredWasmPlatform), for the platform's own warnings
		/// </summary>
		static readonly CaptureLogger s_wasmPlatformLog = new();

		/// <summary>
		/// The Wasm platform, registered for this test run from its factory (found by name, so this project builds without the Wasm
		/// platform extension; the test assembly registers Win64 and Android only)
		/// </summary>
		/// <returns>The platform, or null when this UnrealBuildTool has no Wasm platform extension</returns>
		static UnrealTargetPlatform? GetRegisteredWasmPlatform()
		{
			if (!UnrealTargetPlatform.TryParse("Wasm", out UnrealTargetPlatform wasm))
			{
				return null;
			}
			if (!UEBuildPlatform.TryGetBuildPlatform(wasm, out _))
			{
				Type factoryType = typeof(TargetRules).Assembly.GetType("UnrealBuildTool.WasmPlatformFactory") ?? throw new InvalidOperationException("No WasmPlatformFactory");
				UEBuildPlatformFactory factory = (UEBuildPlatformFactory)(Activator.CreateInstance(factoryType, nonPublic: true) ?? throw new InvalidOperationException("No WasmPlatformFactory instance"));
				factory.RegisterBuildPlatforms(s_wasmPlatformLog);
			}
			return wasm;
		}

		/// <summary>
		/// A static method of the Wasm platform, found by name so this project builds without the Wasm platform extension
		/// </summary>
		/// <typeparam name="TDelegate">The method's signature</typeparam>
		/// <param name="name">Name of the method, such as "ThrowIfPrecompiledCoreCannotLinkAllocator"</param>
		/// <returns>The method, or null when this UnrealBuildTool has no Wasm platform extension</returns>
		static TDelegate? GetWasmPlatformMethod<TDelegate>(string name) where TDelegate : Delegate
		{
			if (typeof(TargetRules).Assembly.GetType("UnrealBuildTool.WasmPlatform") is not Type wasmPlatformType)
			{
				return null;
			}
			MethodInfo method = wasmPlatformType.GetMethod(name, BindingFlags.NonPublic | BindingFlags.Static) ?? throw new InvalidOperationException($"WasmPlatform has no static method {name}");
			return method.CreateDelegate<TDelegate>();
		}

		/// <summary>
		/// Sets one of a target's web settings (TargetRules.WasmPlatform), found by name as the Wasm platform is
		/// </summary>
		/// <param name="rules">The target's rules</param>
		/// <param name="name">Name of the WasmTargetRules field, such as "Malloc"</param>
		/// <param name="value">The value to set</param>
		static void SetWasmSetting(TargetRules rules, string name, object value)
		{
			object settings = typeof(TargetRules).GetProperty("WasmPlatform")?.GetValue(rules) ?? throw new InvalidOperationException("TargetRules has no WasmPlatform");
			FieldInfo field = settings.GetType().GetField(name) ?? throw new InvalidOperationException($"WasmTargetRules has no {name}");
			field.SetValue(settings, value);
		}

		/// <summary>
		/// Runs a test on the rules of a game target made for a temporary project, whose constructor runs the given statements
		/// </summary>
		/// <param name="platform">The platform the rules are made for</param>
		/// <param name="constructorBody">Statements the target's constructor runs after its standard settings</param>
		/// <param name="arguments">UnrealBuildTool command-line arguments for the rules</param>
		/// <param name="test">The test, given the rules</param>
		/// <param name="logger">The rules' logger (default: one that drops everything)</param>
		/// <param name="configuration">The configuration the rules are made for</param>
		static void RunOnStubGameTargetRules(UnrealTargetPlatform platform, string constructorBody, string[] arguments, Action<TargetRules> test, ILogger? logger = null, UnrealTargetConfiguration configuration = UnrealTargetConfiguration.Development)
		{
			string targetText = "using UnrealBuildTool;\n" +
				"internal class TestStubGameTarget : TargetRules\n" +
				"{\n" +
				"\tpublic TestStubGameTarget(TargetInfo target) : base(target)\n" +
				"\t{\n" +
				"\t\tType = TargetType.Game;\n" +
				"\t\tDefaultBuildSettings = BuildSettingsVersion.Latest;\n" +
				"\t\tIncludeOrderVersion = EngineIncludeOrderVersion.Latest;\n" +
				$"\t\t{constructorBody}\n" +
				"\t}\n" +
				"}\n";
			using (SafeTestDirectory testRootDirectory = TestDirs.Create())
			using (SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source")))
			using (SafeTestFile testGameTargetTestFile = new(targetText, "TestStubGame.Target.cs", testSourceDirectory.TemporaryDirectory))
			using (SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory))
			{
				FileReference testUproject = new(testUprojectTestFile.TemporaryFile);
				RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStubGame", false, false, false, null, false, new TestLogger());
				test(generatedTestRulesAssembly.CreateTargetRules("TestStubGame", platform, configuration, null, testUproject, new CommandLineArguments(arguments), logger ?? new TestLogger(), ValidationOptions: TargetRulesValidationOptions.ValidateTargetOnly));
			}
		}

		/// <summary>
		/// Runs a test on the rules of the test stubs' Win64 editor target, made for a temporary project
		/// </summary>
		/// <param name="test">The test, given the rules</param>
		static void RunOnStubEditorTargetRules(Action<TargetRules> test)
		{
			using (SafeTestDirectory testRootDirectory = TestDirs.Create())
			using (SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source")))
			using (SafeTestFile testEditorTargetTestFile = new(File.ReadAllText(Path.Combine(TestDirs.Stubs.FullName, "TargetStubs", "TestStubEditor.Target.ubttest")), "TestStubEditor.Target.cs", testSourceDirectory.TemporaryDirectory))
			using (SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory))
			{
				FileReference testUproject = new(testUprojectTestFile.TemporaryFile);
				RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStubEditor", false, false, false, null, false, new TestLogger());
				test(generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, null, new TestLogger()));
			}
		}
	}
}