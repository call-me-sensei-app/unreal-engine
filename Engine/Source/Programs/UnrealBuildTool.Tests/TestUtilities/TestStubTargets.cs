// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Linq;
using EpicGames.Core;
using Microsoft.Extensions.Logging;

namespace UnrealBuildTool.Tests.TestUtilities;

/// <summary>
/// Creates stub targets for UBT module graph tests
/// </summary>
internal static class TestStubTargets
{
	internal static UEBuildTarget CreateStubTarget(DirectoryReference rootDirectory, (UEBuildBinaryType Type, string[] ModuleNames)[] binaries, out TargetRules targetRules, IReadOnlyDictionary<string, string[]>? moduleRulesStatements = null, UnrealTargetConfiguration configuration = UnrealTargetConfiguration.Development)
	{
		ILogger logger = new TestLogger();
		DirectoryReference sourceDirectory = DirectoryReference.Combine(rootDirectory, "Source");
		DirectoryReference.CreateDirectory(sourceDirectory);
		FileReference.Copy(FileReference.Combine(TestDirs.Stubs, "TargetStubs", "TestStubEditor.Target.ubttest"), FileReference.Combine(sourceDirectory, "TestStubEditor.Target.cs"));
		foreach (string moduleName in binaries.SelectMany(x => x.ModuleNames))
		{
			DirectoryReference moduleDirectory = DirectoryReference.Combine(sourceDirectory, moduleName);
			DirectoryReference.CreateDirectory(moduleDirectory);
			FileReference.WriteAllText(FileReference.Combine(moduleDirectory, $"{moduleName}.Build.cs"), GetModuleRulesSource(moduleName, moduleRulesStatements?.GetValueOrDefault(moduleName) ?? []));
		}
		FileReference projectFile = FileReference.Combine(rootDirectory, $"TestStub_{Guid.NewGuid():N}.uproject");
		FileReference.Copy(FileReference.Combine(TestDirs.Stubs, "UprojectStubs", "TestStub.uproject.ubttest"), projectFile);

		RulesAssembly rulesAssembly = RulesCompiler.CreateTargetRulesAssembly(projectFile, "TestStubEditor", false, false, false, null, false, logger);
		targetRules = rulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, configuration, null, projectFile, null, logger);
		ReadOnlyTargetRules readOnlyTargetRules = new(targetRules);
		UEBuildTarget target = new(new TargetDescriptor(projectFile, "TestStubEditor", UnrealTargetPlatform.Win64, configuration, new UnrealArchitectures(UnrealArch.X64), null), readOnlyTargetRules, rulesAssembly);

		foreach ((UEBuildBinaryType binaryType, string[] moduleNames) in binaries)
		{
			List<UEBuildModuleCPP> modules = [];
			foreach (string moduleName in moduleNames)
			{
				DirectoryReference intermediateDirectory = DirectoryReference.Combine(rootDirectory, "Intermediate", moduleName);
				UEBuildModuleCPP module = new(rulesAssembly.CreateModuleRules(moduleName, readOnlyTargetRules, [], logger), intermediateDirectory, intermediateDirectory, null, logger);
				module.RecursivelyCreateModules((name, referenceChain) => throw new BuildException("Unexpected module {0}", name), [], logger);
				modules.Add(module);
			}

			UEBuildBinary binary = new(binaryType, [FileReference.Combine(rootDirectory, "Binaries", moduleNames[0])], DirectoryReference.Combine(rootDirectory, "Intermediate", moduleNames[0]), false, false, false, modules[0], false);
			foreach (UEBuildModuleCPP module in modules)
			{
				binary.AddModule(module);
				module.Binary = binary;
			}
			target.Binaries.Add(binary);
		}
		return target;
	}

	private static string GetModuleRulesSource(string moduleName, string[] statements)
	{
		return $"using UnrealBuildTool;\n\npublic class {moduleName} : ModuleRules\n{{\n\tpublic {moduleName}(ReadOnlyTargetRules target) : base(target)\n\t{{\n\t\tPCHUsage = PCHUsageMode.NoPCHs;\n{String.Concat(statements.Select(x => $"\t\t{x}\n"))}\t}}\n}}\n";
	}
}
