// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging.Abstractions;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests for how UHT sessions apply target WITH_EDITOR and WITH_EDITORONLY_DATA settings
/// </summary>
[TestClass]
public class UhtSessionEditorScopeTests
{
	[TestMethod]
	[DataRow(true, true)]
	[DataRow(false, true)]
	[DataRow(true, false)]
	[DataRow(false, false)]
	public void TestEditorScopesFollowTheTarget(bool withEditor, bool withEditorOnlyData)
	{
		UhtSession session = new(NullLogger.Instance);
		session.ManifestFile = new UhtManifestFile(session, "Test.uhtmanifest")
		{
			Manifest = new UHTManifest { TargetSettings = new() { WithEditor = withEditor, WithEditorOnlyData = withEditorOnlyData } },
		};

		Assert.IsTrue(session.IsScopeCompiled(UhtDefineScope.None));
		Assert.IsTrue(session.IsScopeCompiled(UhtDefineScope.Tests));
		Assert.AreEqual(withEditor, session.IsScopeCompiled(UhtDefineScope.Editor));
		Assert.AreEqual(withEditorOnlyData, session.IsScopeCompiled(UhtDefineScope.EditorOnlyData));
		Assert.AreEqual(withEditor && withEditorOnlyData, session.IsScopeCompiled(UhtDefineScope.Editor | UhtDefineScope.EditorOnlyData));
	}

	[TestMethod]
	public void TestEveryScopeIsCompiledWithoutAManifest() =>
		Assert.IsTrue(new UhtSession(NullLogger.Instance).IsScopeCompiled(UhtDefineScope.Editor | UhtDefineScope.EditorOnlyData));
}
