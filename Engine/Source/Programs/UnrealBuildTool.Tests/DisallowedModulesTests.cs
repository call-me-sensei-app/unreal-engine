// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.DependencyGraphs;
using UnrealBuildTool.Tests.TestUtilities;
using ReferenceChain = System.Collections.Immutable.ImmutableArray<UnrealBuildTool.DependencyGraphs.DependencyGraphNode>;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests for the modules that a target does not allow
/// </summary>
[TestClass]
public class DisallowedModulesTests
{
	private const string Alpha = "Alpha";
	private const string Beta = "Beta";

	/// <summary>
	/// Checks that a module that is not allowed fails the build with its name and the chain of references, whatever the case of the name in the list
	/// </summary>
	/// <param name="disallowedName">Name in the list of the target</param>
	[TestMethod]
	[DataRow("Beta")]
	[DataRow("beta")]
	public void CreatingBetaThrowsWithItsReferenceChainWhenItsNameIsDisallowed(string disallowedName)
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		UEBuildTarget target = CreateTarget(testRootDirectory, out TargetRules targetRules);
		targetRules.DisallowedModules.Add(disallowedName);

		AssertBetaIsDisallowed(target);
		Assert.AreEqual(Alpha, CreateModule(target, Alpha).Name);
	}

	/// <summary>
	/// Checks that a module below a directory that is not allowed fails the build, and that a module beside the directory does not
	/// </summary>
	[TestMethod]
	public void CreatingBetaThrowsAndCreatingAlphaDoesNotWhenTheDirectoryOfBetaIsDisallowed()
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		UEBuildTarget target = CreateTarget(testRootDirectory, out TargetRules targetRules);
		targetRules.DisallowedModuleDirectories.Add(DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Source", Beta));

		AssertBetaIsDisallowed(target);
		Assert.AreEqual(Alpha, CreateModule(target, Alpha).Name);
	}

	/// <summary>
	/// Checks that a module fails the build when only its platform extension is below a directory that is not allowed
	/// </summary>
	[TestMethod]
	public void CreatingBetaThrowsWhenTheDirectoryOfItsPlatformExtensionIsDisallowed()
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		DirectoryReference extensionDirectory = DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Source", "Extension");
		DirectoryReference.CreateDirectory(extensionDirectory);
		FileReference.WriteAllText(FileReference.Combine(extensionDirectory, "Beta_Win64.Build.cs"), "using UnrealBuildTool;\n\npublic class Beta_Win64 : Beta\n{\n\tpublic Beta_Win64(ReadOnlyTargetRules target) : base(target)\n\t{\n\t}\n}\n");
		UEBuildTarget target = CreateTarget(testRootDirectory, out TargetRules targetRules);
		targetRules.DisallowedModuleDirectories.Add(extensionDirectory);

		AssertBetaIsDisallowed(target);
		Assert.AreEqual(Alpha, CreateModule(target, Alpha).Name);
	}

	/// <summary>
	/// Checks that a target allows every module when it lists none
	/// </summary>
	[TestMethod]
	public void CreatingBetaSucceedsWhenNothingIsDisallowed()
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		UEBuildTarget target = CreateTarget(testRootDirectory, out _);

		Assert.AreEqual(Beta, CreateModule(target, Beta).Name);
	}

	/// <summary>
	/// Checks that TrimProfile JSON populates DisallowedModules and DisallowedModuleDirectories cleanly
	/// </summary>
	[TestMethod]
	public void TrimProfilePopulatesDisallowedModulesAndDirectories()
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		UEBuildTarget target = CreateTarget(testRootDirectory, out TargetRules targetRules);
		DirectoryReference profileDirectory = DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Config", "TrimProfiles");
		DirectoryReference.CreateDirectory(profileDirectory);
		FileReference profile = FileReference.Combine(profileDirectory, "TestDisallowed.json");
		DirectoryReference betaDir = DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Source", Beta);
		FileReference.WriteAllText(profile, $$"""
			{
				"DisallowedModules": [ "Beta" ],
				"DisallowedModuleDirectories": [ "{{betaDir.FullName.Replace("\\", "\\\\")}}" ]
			}
			""");

		targetRules.ApplyTrimProfile("TestDisallowed");
		Assert.IsTrue(targetRules.DisallowedModules.Contains("Beta"));
		Assert.IsTrue(targetRules.DisallowedModuleDirectories.Contains(betaDir));
		AssertBetaIsDisallowed(target);
	}

	private static UEBuildTarget CreateTarget(SafeTestDirectory testRootDirectory, out TargetRules targetRules)
		=> TestStubTargets.CreateStubTarget(new DirectoryReference(testRootDirectory.TemporaryDirectory), [(UEBuildBinaryType.DynamicLinkLibrary, [Alpha, Beta])], out targetRules);

	private static UEBuildModule CreateModule(UEBuildTarget target, string moduleName)
		=> target.CreateModuleByName(moduleName, ReferenceChain.From("Target").Add("Alpha.Build.cs"), new TestLogger());

	private static void AssertBetaIsDisallowed(UEBuildTarget target)
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => CreateModule(target, Beta));
		StringAssert.Contains(exception.Message, "does not allow module 'Beta'", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "Alpha.Build.cs", StringComparison.Ordinal);
	}
}
