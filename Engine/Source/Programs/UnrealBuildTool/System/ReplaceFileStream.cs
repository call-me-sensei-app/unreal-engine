// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.IO;
using EpicGames.Core;

namespace UnrealBuildTool
{
	/// <summary>
	/// Writes a file under a temporary name and moves it into place when closed, so other processes only ever read a complete file.
	/// The file is discarded unless <see cref="Complete"/> was called.
	/// </summary>
	sealed class ReplaceFileStream(FileReference location) : FileStream($"{location.FullName}.{Environment.ProcessId}.tmp", FileMode.Create, FileAccess.Write, FileShare.Read)
	{
		bool _closed;
		bool _complete;

		/// <summary>
		/// Marks the contents as complete
		/// </summary>
		public void Complete() => _complete = true;

		/// <inheritdoc/>
		protected override void Dispose(bool disposing)
		{
			base.Dispose(disposing);
			if (disposing && !_closed)
			{
				_closed = true;
				if (_complete)
				{
					File.Move(Name, location.FullName, true);
				}
				else
				{
					File.Delete(Name);
				}
			}
		}
	}
}
