// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Concurrent;
using System.IO;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests
{
	[TestClass]
	public class BuildCacheTests
	{
		[TestMethod]
		[DataRow("Sample.cpp", 500, true)]
		[DataRow("Sample.mm", 1000, true)]
		[DataRow("Sample.cpp", 0, false)]
		[DataRow("Sample.cpp", -500, false)]
		[DataRow("Sample.rsp", 500, false)]
		[DataRow("Sample.rsp", 1500, true)]
		public void CompilePrerequisiteTimestamp(string name, int deltaMs, bool shouldRebuild)
		{
			using SafeTestDirectory root = TestDirs.Create();
			string input = Path.Combine(root.TemporaryDirectory, name);
			string output = Path.Combine(root.TemporaryDirectory, "Sample.o");
			File.WriteAllText(input, "source");
			File.WriteAllText(output, "object");
			DateTime built = DateTime.UtcNow.AddMinutes(1);
			File.SetLastWriteTimeUtc(output, built);
			File.SetLastWriteTimeUtc(input, built.AddMilliseconds(deltaMs));

			Action compile = new(ActionType.Compile)
			{
				CommandPath = new FileReference(Path.Combine(root.TemporaryDirectory, "compiler")),
				bUseActionHistory = false,
				PrerequisiteItems = { FileItem.GetItemByPath(input) },
				ProducedItems = { FileItem.GetItemByPath(output) },
			};
			LinkedAction action = new(compile, null);
			TestLogger logger = new();
			ActionGraph.Link([action], logger);
			ActionHistory history = new();
			history.Mount(new DirectoryReference(root.TemporaryDirectory));
			ConcurrentDictionary<LinkedAction, bool> outdated = new();
			ActionGraph.GatherAllOutdatedActions([action], history, outdated, new CppDependencyCache(), false, logger);
			Assert.AreEqual(shouldRebuild, outdated[action]);
		}

		[TestMethod]
		public void DependencyArchiveSurvivesSave()
		{
			using SafeTestDirectory root = TestDirs.Create();
			TestLogger logger = new();
			FileReference project = new(Path.Combine(root.TemporaryDirectory, "Sample.uproject"));
			string arch = UnrealArchitectureConfig.ForPlatform(UnrealTargetPlatform.Win64).GetFolderNameForArchitecture(UnrealArch.X64);
			string output = Path.Combine(root.TemporaryDirectory, "Intermediate", "Build", "Win64", arch, "Sample", "Development");
			Directory.CreateDirectory(output);
			string path = Path.Combine(output, "Sample.txt");
			File.WriteAllText(path, Path.Combine(root.TemporaryDirectory, "Sample.h"));
			CppDependencyCache cache = new();
			cache.Mount(project, "Sample", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, new UnrealArchitectures(UnrealArch.X64), UnrealIntermediateEnvironment.Default, logger);
			Assert.IsTrue(cache.TryGetDependencies(FileItem.GetItemByPath(path), logger, out _));
			cache.SaveAll();

			using BinaryArchiveReader reader = new(new FileReference(Path.Combine(output, "DependencyCache.bin")));
			reader.ReadInt();
			Assert.AreEqual(1, reader.ReadInt());
			Assert.AreEqual(path, reader.ReadFileItem()!.FullName);
			Assert.AreEqual("Sample.h", Path.GetFileName(CppDependencyCache.DependencyInfo.Read(reader).Files[0].FullName));
		}

		[TestMethod]
		public void SourceArchiveSurvivesSave()
		{
			using SafeTestDirectory root = TestDirs.Create();
			FileReference project = new(Path.Combine(root.TemporaryDirectory, "Sample.uproject"));
			string path = Path.Combine(root.TemporaryDirectory, "Sample.cpp");
			File.WriteAllText(path, "#include \"Sample.h\"");
			SourceFileMetadataCache cache = SourceFileMetadataCache.CreateHierarchy(project, new TestLogger());
			Assert.AreEqual("Sample.h", cache.GetFirstInclude(FileItem.GetItemByPath(path)));
			SourceFileMetadataCache.SaveAll();

			using BinaryArchiveReader reader = new(new FileReference(Path.Combine(root.TemporaryDirectory, "Intermediate", "Build", "SourceFileCache.bin")));
			Assert.AreEqual(SourceFileMetadataCache.CurrentVersion, reader.ReadInt());
			Assert.AreEqual(0, reader.ReadInt());
			Assert.AreEqual(1, reader.ReadInt());
			Assert.AreEqual(path, reader.ReadCompactFileItem().FullName);
			reader.ReadLong();
			Assert.AreEqual("Sample.h", reader.ReadString());
		}
	}
}
