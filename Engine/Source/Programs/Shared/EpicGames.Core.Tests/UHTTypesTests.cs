// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.IO;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace EpicGames.Core.Tests;

/// <summary>
/// Tests for the settings UnrealBuildTool passes to UnrealHeaderTool
/// </summary>
[TestClass]
public class UHTTypesTests
{
	/// <summary>
	/// Writes target settings to an archive and reads them back
	/// </summary>
	/// <param name="settings">Settings to write</param>
	/// <returns>The settings read from the archive</returns>
	private static UHTTargetSettings SaveAndLoad(UHTTargetSettings settings)
	{
		using MemoryStream stream = new();
		using (BinaryArchiveWriter writer = new(stream))
		{
			settings.Write(writer);
		}
		using BinaryArchiveReader reader = new(stream.ToArray());
		return new UHTTargetSettings(reader);
	}

	/// <summary>
	/// Checks that each combination of editor code and editor-only data comes back as it was written
	/// </summary>
	/// <param name="withEditor">If the target compiles editor code</param>
	/// <param name="withEditorOnlyData">If the target compiles editor-only data</param>
	[TestMethod]
	[DataRow(true, true)]
	[DataRow(false, true)]
	[DataRow(true, false)]
	[DataRow(false, false)]
	public void TestEditorSettingsAreSavedAndLoaded(bool withEditor, bool withEditorOnlyData)
	{
		UHTTargetSettings settings = new() { WithEditor = withEditor, WithEditorOnlyData = withEditorOnlyData };

		Assert.AreEqual(settings, SaveAndLoad(settings));
	}
}
