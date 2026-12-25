// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using EpicGames.Core;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// Lets builds of different projects share one engine tree. A project build holds the engine for reading and may not change it.
	/// When it turns out that engine files have to change, the process starts over holding the engine exclusively.
	/// </summary>
	static class EngineBuildLock
	{
		sealed class NeedsExclusiveException() : Exception($"This build needs exclusive access to the engine: {s_exclusiveReason}")
		{
		}

		sealed class Lock(params IDisposable?[] items) : IDisposable
		{
			public void Dispose()
			{
				foreach (IDisposable? item in items)
				{
					item?.Dispose();
				}
			}
		}

		const string ExclusiveVariable = "UBT_EXCLUSIVE_ENGINE";
		const string AnyGeneration = "any";
		const int EWOULDBLOCK = 11;

		static readonly string s_startDirectory = Environment.CurrentDirectory;
		static string? s_exclusiveReason;
		static string s_generation = "";
		static bool s_wentBackToSharing;

		/// <summary>
		/// Whether this process may only read the engine tree
		/// </summary>
		public static bool IsShared { get; private set; }

		/// <summary>
		/// Whether a shared build stopped because it has to change the engine tree
		/// </summary>
		public static bool NeedsExclusive => s_exclusiveReason != null;

		/// <summary>
		/// Waits until this process may build
		/// </summary>
		public static IDisposable Acquire(string engineMutexName, Type modeType, CommandLineArguments arguments, ILogger logger)
		{
			if (modeType == typeof(ValidatePlatformsMode))
			{
				return new Lock();
			}

			string? refusedGeneration = Environment.GetEnvironmentVariable(ExclusiveVariable);
			Environment.SetEnvironmentVariable(ExclusiveVariable, null);

			IDisposable? held = TryAcquire(engineMutexName, modeType, arguments, logger, refusedGeneration);
			return held ?? TryAcquire(engineMutexName, modeType, arguments, logger, null)!;
		}

		static IDisposable? TryAcquire(string engineMutexName, Type modeType, CommandLineArguments arguments, ILogger logger, string? refusedGeneration)
		{
			bool restarted = refusedGeneration != null;
			List<FileReference> projects = restarted ? [] : GetSharedProjects(modeType, arguments, logger);
			IsShared = projects.Count > 0;

			IDisposable?[] projectLocks = [.. projects.Select(x => x.Directory.FullName).Distinct().Order(StringComparer.Ordinal).Select(x => AcquireMutex(GlobalSingleInstanceMutex.GetUniqueMutexForPath("UnrealBuildTool_Project", x), $"another build of {Path.GetFileName(x)}", logger))];
			IDisposable queue = AcquireMutex(engineMutexName, "the builds ahead", logger);
			FileStream engine = OpenEngine(IsShared, logger);
			s_generation = ReadGeneration(engine);

			if (restarted && refusedGeneration != AnyGeneration && s_generation != refusedGeneration)
			{
				logger.LogInformation("Another build has changed the engine files. Trying again without exclusive access.");
				engine.Dispose();
				queue.Dispose();
				s_wentBackToSharing = true;
				return null;
			}
			if (IsShared)
			{
				queue.Dispose();
				return new Lock([engine, .. projectLocks]);
			}
			WriteGeneration(engine);
			return new Lock(engine, queue);
		}

		static string ReadGeneration(FileStream engine)
		{
			byte[] bytes = new byte[32];
			int length = engine.ReadAtLeast(bytes, bytes.Length, false);
			return length > 0 ? Encoding.ASCII.GetString(bytes, 0, length) : "none";
		}

		static void WriteGeneration(FileStream engine)
		{
			engine.Position = 0;
			engine.Write(Encoding.ASCII.GetBytes(Guid.NewGuid().ToString("N")));
			engine.Flush();
		}

		/// <summary>
		/// Stops a shared build that is about to write to the engine tree
		/// </summary>
		public static void CheckWrite(FileReference file)
		{
			if (IsRefused(file))
			{
				throw new NeedsExclusiveException();
			}
		}

		/// <summary>
		/// Stops a shared build before it runs the project's own steps, which must not run again when the build starts over
		/// </summary>
		public static void CheckCustomSteps(FileReference[] scripts)
		{
			if (IsShared && scripts.Length > 0)
			{
				s_exclusiveReason ??= "the project runs its own steps before building";
				throw new NeedsExclusiveException();
			}
		}

		static bool IsRefused(FileReference file)
		{
			if (IsShared && file.IsUnderDirectory(Unreal.EngineDirectory))
			{
				s_exclusiveReason ??= $"{file.FullName} is out of date";
				return true;
			}
			return false;
		}

		/// <summary>
		/// Stops a shared build that has already refused a write to the engine tree
		/// </summary>
		public static void ThrowIfRefused()
		{
			if (NeedsExclusive)
			{
				throw new NeedsExclusiveException();
			}
		}

		/// <summary>
		/// Replaces this process with one that holds the engine exclusively
		/// </summary>
		public static int Restart(string[] arguments)
		{
			Console.WriteLine($"Starting over with exclusive access to the engine: {s_exclusiveReason}");
			Console.Out.Flush();

			string program = Environment.ProcessPath ?? Unreal.DotnetPath.FullName;
			List<string?> argv = [program];
			if (Path.GetFileNameWithoutExtension(program).Equals("dotnet", StringComparison.OrdinalIgnoreCase))
			{
				argv.Add(Unreal.UnrealBuildToolDllPath.FullName);
			}
			argv.AddRange(arguments);
			argv.Add(null);

			Directory.SetCurrentDirectory(s_startDirectory);
			_ = setenv(ExclusiveVariable, s_wentBackToSharing ? AnyGeneration : s_generation, 1);
			_ = execv(program, [.. argv]);
			Console.Error.WriteLine($"Unable to restart {program}: error {Marshal.GetLastPInvokeError()}");
			return (int)CompilationResult.FailedDueToEngineChange;
		}

		static List<FileReference> GetSharedProjects(Type modeType, CommandLineArguments arguments, ILogger logger)
		{
			if (modeType != typeof(BuildMode) && modeType != typeof(QueryTargetsMode))
			{
				return [];
			}
			if (arguments.Any(x => x.StartsWith("-TargetList=", StringComparison.OrdinalIgnoreCase) || x.Contains("-Rebuild", StringComparison.OrdinalIgnoreCase)))
			{
				return [];
			}

			string[] targets = [.. arguments.Where(x => x.StartsWith("-Target=", StringComparison.OrdinalIgnoreCase)).Select(x => x["-Target=".Length..].Trim('"'))];
			CommandLineArguments shared = new([.. arguments.Where(x => !x.StartsWith("-Target=", StringComparison.OrdinalIgnoreCase))]);
			Utils.TryParseProjectFileArgument(shared, logger, out FileReference? sharedProject, false);

			SortedSet<FileReference> projects = [];
			if (targets.Length == 0 && sharedProject != null)
			{
				projects.Add(sharedProject);
			}
			foreach (string target in targets)
			{
				Utils.TryParseProjectFileArgument(new CommandLineArguments(CommandLineArguments.Split(target)), logger, out FileReference? project, false);
				if ((project ?? sharedProject) is not FileReference file)
				{
					return [];
				}
				projects.Add(file);
			}
			return [.. projects];
		}

		static IDisposable AcquireMutex(string name, string holder, ILogger logger)
		{
			if (SingleInstanceMutex.TryAcquire(name, out IDisposable? mutex))
			{
				return mutex;
			}
			logger.LogInformation("Waiting for {Holder} to finish...", holder);
			return SingleInstanceMutex.Acquire(name);
		}

		static FileStream OpenEngine(bool shared, ILogger logger)
		{
			FileReference file = FileReference.Combine(Unreal.EngineDirectory, "Intermediate", "Build", "EngineBuild.lock");
			DirectoryReference.CreateDirectory(file.Directory);
			for (bool waiting = false; ; waiting = true)
			{
				try
				{
					return new FileStream(file.FullName, FileMode.OpenOrCreate, shared ? FileAccess.Read : FileAccess.ReadWrite, shared ? FileShare.Read : FileShare.None);
				}
				catch (IOException ex) when (ex.HResult == EWOULDBLOCK)
				{
					if (!waiting)
					{
						logger.LogInformation("Waiting for {Holder} to finish...", shared ? "an engine build" : "the running project builds");
					}
					Thread.Sleep(50);
				}
			}
		}

		[DllImport("libc", SetLastError = true)]
		static extern int setenv(string name, string value, int overwrite);

		[DllImport("libc", SetLastError = true)]
		static extern int execv(string path, string?[] argv);

		/// <summary>
		/// Keeps generated headers in the engine tree unchanged during a shared build
		/// </summary>
		public sealed class HeaderToolFileManager : IUhtFileManager
		{
			readonly UhtStdFileManager _inner = new();

			/// <inheritdoc/>
			public string GetFullFilePath(string filePath) => _inner.GetFullFilePath(filePath);

			/// <inheritdoc/>
			public bool ReadSource(string filePath, out UhtSourceFragment fragment) => _inner.ReadSource(filePath, out fragment);

			/// <inheritdoc/>
			public bool ReadOutput(string filePath, out UhtPoolBuffer<char> output) => _inner.ReadOutput(filePath, out output);

			/// <inheritdoc/>
			public bool WriteOutput(string filePath, ReadOnlySpan<char> contents) => IsRefused(new FileReference(filePath)) || _inner.WriteOutput(filePath, contents);

			/// <inheritdoc/>
			public bool RenameOutput(string oldFilePath, string newFilePath) => IsRefused(new FileReference(newFilePath)) || _inner.RenameOutput(oldFilePath, newFilePath);

			/// <inheritdoc/>
			public void DeleteOutput(string filePath)
			{
				if (!IsRefused(new FileReference(filePath)))
				{
					File.Delete(filePath);
				}
			}
		}
	}
}
