// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.IO.Hashing;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// A database storing hashes of files together with last written time.
	/// This is used to reduce number of reads just to check if file is up-to-date before writing it.
	/// </summary>
	class FileHashCache
	{
		/// <summary>
		/// <see cref="Environment.NewLine"/> pre-encoded as BOM-less UTF-8
		/// </summary>
		private static readonly byte[] NewLineBytes = Encoding.Default.GetBytes(Environment.NewLine);

		/// <summary>
		/// Ctor
		/// </summary>
		/// <param name="warnOnNoPartition">Warn if file does not exist in a mounted partition</param>
		/// <param name="backupModifiedFiles">Backup old file before writing new changed file</param>
		/// <param name="errorOnRewrite">Report error if file is rewritten with different content, otherwise just warning</param>
		public FileHashCache(bool warnOnNoPartition, bool backupModifiedFiles, bool errorOnRewrite = false)
		{
			_warnOnNoPartition = warnOnNoPartition;
			_backupModifiedFiles = backupModifiedFiles;
			_errorOnRewrite = errorOnRewrite;
		}

		/// <summary>
		/// FileHashCache has reported at least one error
		/// </summary>
		public bool HasErrors => _hasErrors;

		/// <summary>
		/// Mount partition based on below parameters. Will filter out files into this partition based on root path and intermediate sub paths
		/// </summary>
		/// <param name="descriptor"></param>
		/// <param name="appName"></param>
		/// <param name="intermediateEnvironment"></param>
		/// <param name="logger"></param>
		public void Mount(TargetDescriptor descriptor, string appName, UnrealIntermediateEnvironment intermediateEnvironment, ILogger logger)
		{
			Mount(descriptor.ProjectFile, appName, descriptor.Platform, descriptor.Configuration, descriptor.Architectures, intermediateEnvironment, logger);
		}

		/// <summary>
		/// Mount partition based on below parameters. Will filter out files into this partition based on root path and intermediate sub paths
		/// </summary>
		public void Mount(FileReference? projectFile, string appName, UnrealTargetPlatform platform, UnrealTargetConfiguration? configuration, UnrealArchitectures? architectures, UnrealIntermediateEnvironment intermediateEnvironment, ILogger logger)
		{
			appName = UEBuildTarget.GetTargetIntermediateFolderName(appName, intermediateEnvironment);

			string GetFilterPath(string? archFolder, UnrealTargetConfiguration? configuration)
			{
				StringBuilder sb = new();
				sb.Append(platform).Append(Path.DirectorySeparatorChar);
				if (archFolder != null)
				{
					sb.Append(archFolder).Append(Path.DirectorySeparatorChar);
				}
				sb.Append(appName);
				if (configuration != null)
				{
					sb.Append(Path.DirectorySeparatorChar).Append(configuration);
				}
				return sb.ToString();
			}

			void AddPartitionByArch(string? arch, ILogger logger)
			{
				AddPartition(Unreal.WritableEngineDirectory, GetFilterPath(arch, configuration), logger);
				if (configuration == UnrealTargetConfiguration.DebugGame)
				{
					AddPartition(Unreal.WritableEngineDirectory, GetFilterPath(arch, UnrealTargetConfiguration.Development), logger);
				}

				if (projectFile != null)
				{
					AddPartition(projectFile.Directory, GetFilterPath(arch, configuration), logger);
					if (configuration == UnrealTargetConfiguration.DebugGame)
					{
						AddPartition(projectFile.Directory, GetFilterPath(arch, UnrealTargetConfiguration.Development), logger);
					}
				}
			}

			if (architectures != null)
			{
				foreach (UnrealArch arch in architectures.Architectures)
				{
					AddPartitionByArch(UnrealArchitectureConfig.ForPlatform(platform).GetFolderNameForArchitecture(arch), logger);
				}

				// If macos we also need to cover "arm64+x64" architecture
				if (OperatingSystem.IsMacOS() && architectures.Architectures.Count > 1)
				{
					AddPartitionByArch(architectures.ToString(), logger);
				}
			}
			else
			{
				AddPartitionByArch(null, logger);
			}
		}

		/// <summary>
		/// Mount a root directory directly
		/// </summary>
		public void Mount(DirectoryReference root, ILogger logger)
		{
			AddPartition(root, String.Empty, logger);
		}

		/// <summary>
		/// Catch all mount
		/// </summary>
		public void MountAll(DirectoryReference intermediateDir, ILogger logger)
		{
			FileReference file = FileReference.Combine(intermediateDir, "FileHashCache.bin");
			Partition partition = new(file);
			_roots.Add((new DirectoryReference(String.Empty, DirectoryReference.Sanitize.None), [(String.Empty, partition)]));
			ReadPartition(partition, logger);
		}

		/// <summary>
		/// Get hash of a FileItem
		/// </summary>
		/// <param name="fileItem"></param>
		/// <returns>The hash of the file's contents</returns>
		static UInt128 GetFileHash(FileItem fileItem)
		{
			if (!fileItem.Exists)
			{
				return 0;
			}

			using FileStream fs = new(fileItem.FullName, FileMode.Open, FileAccess.Read, FileShare.Read, 4096, FileOptions.SequentialScan);
			XxHash128 xx = new();
			xx.Append(fs);
			return xx.GetCurrentHashAsUInt128();
		}

		/// <summary>
		/// Get hash of a Span of bytes
		/// </summary>
		/// <param name="span"></param>
		/// <returns>The hash of the span's contents</returns>
		/// <exception cref="Exception"></exception>
		static UInt128 GetBytesHash(ReadOnlySpan<byte> span) => XxHash128.HashToUInt128(span);

		/// <summary>
		/// Write file if changed. 
		/// </summary>
		public Task? WriteFileIfChanged(FileItem fileItem, string content, ILogger logger, bool allowAsync)
		{
			byte[] data = Encoding.Default.GetBytes(content);
			return InternalWriteFileIfChanged(fileItem, GetBytesHash(data), data, logger, allowAsync, false);
		}

		/// <summary>
		/// Write file if changed. 
		/// </summary>
		public Task? WriteFileIfChanged(FileItem fileItem, IEnumerable<string> content, ILogger logger, bool allowAsync)
		{
			byte[] data = ToByteArray(content);
			return InternalWriteFileIfChanged(fileItem, GetBytesHash(data), data, logger, allowAsync, false);
		}

		/// <summary>
		/// Combine an IEnumerable of strings into a UTF8 byte array
		/// </summary>
		private static byte[] ToByteArray(IEnumerable<string> content)
		{
			// Materialize once so we can size the buffer exactly without re-enumerating
			// A majority of call sites are IReadOnlyList so this will not create a new list
			IReadOnlyList<string> lines = content as IReadOnlyList<string> ?? [.. content];

			int byteCount = 0;
			for (int i = 0; i < lines.Count; ++i)
			{
				if (i > 0)
				{
					byteCount += NewLineBytes.Length;
				}
				byteCount += Encoding.Default.GetByteCount(lines[i]);
			}

			byte[] data = new byte[byteCount];
			Span<byte> dest = data;
			for (int i = 0; i < lines.Count; ++i)
			{
				if (i > 0)
				{
					NewLineBytes.CopyTo(dest);
					dest = dest[NewLineBytes.Length..];
				}
				dest = dest[Encoding.Default.GetBytes(lines[i], dest)..];
			}

			return data;
		}

		/// <summary>
		/// Save all partitions
		/// </summary>
		public void SaveAll(ILogger logger)
		{
			foreach ((DirectoryReference root, List<(string filter, Partition partition)>) root in _roots)
			{
				foreach ((string filter, Partition partition) in root.Item2)
				{
					if (!partition.Modified)
					{
						continue;
					}

					// UE 5.9: ConcurrentDictionary.ToArray() is an atomic snapshot. Copying through ICollection.CopyTo (the List
					// constructor) threw "destination array is not long enough" when worker threads were still adding entries (after an
					// earlier UBT exception), which hid the real error; the count written below now matches the entries written.
					KeyValuePair<FileItem, FileEntry>[] files = partition.Files.ToArray();
					Array.Sort(files, static (a, b) => a.Key.Location.CompareTo(b.Key.Location));

					try
					{
						DirectoryReference.CreateDirectory(partition.Location.Directory);
						using ReplaceFileStream stream = new(partition.Location);
						using BinaryWriter writer = new(stream, Encoding.Default, leaveOpen: true);
						writer.Write(Partition.CurrentVersion);
						writer.Write(files.Length);

						string lastFullName = String.Empty;

						foreach (KeyValuePair<FileItem, FileEntry> pair in files)
						{
							ReadOnlySpan<char> last = lastFullName;
							ReadOnlySpan<char> curr = pair.Key.FullName.AsSpan();
							ushort matchLength = (ushort)MemoryExtensions.CommonPrefixLength(last, curr);
							writer.Write(matchLength);
							writer.Write(curr.Slice(matchLength).ToString());
							lastFullName = pair.Key.FullName;

							writer.Write((ulong)pair.Value.hash);
							writer.Write((ulong)(pair.Value.hash >> 64));
							writer.Write(pair.Value.lastWriteTimeUtc);
						}
						stream.Complete();
					}
					catch (Exception ex)
					{
						logger.LogInformation("Failed to save {Location} - {Message}", partition.Location, ex.Message);
					}
				}
			}
		}

		/// <summary>
		/// Get hash of file if it exists
		/// </summary>
		public bool TryGetHash(FileItem fileItem, ILogger logger, out UInt128 hash)
		{
			Partition? partition = GetPartition(fileItem.Location, logger);
			if (partition != null && partition.Files.TryGetValue(fileItem, out FileEntry fileEntry))
			{
				hash = fileEntry.hash;
				return true;
			}
			hash = 0;
			return false;
		}

		private Task? InternalWriteFileIfChanged(FileItem fileItem, UInt128 newHash, byte[] data, ILogger logger, bool allowAsync, bool alwaysUpdateTimestamp)
		{
			Partition? partition = GetPartition(fileItem.Location, logger);

			bool writtenBefore = false;
			if (partition != null)
			{
				if (partition.Files.TryGetValue(fileItem, out FileEntry fileEntry))
				{
					writtenBefore = fileEntry.written;

					// If hash and last write time match, the file is up-to-date and we can early out
					if (fileEntry.hash == newHash && fileItem.Exists && fileItem.LastWriteTimeUtc.Ticks == fileEntry.lastWriteTimeUtc)
					{
						if (alwaysUpdateTimestamp)
						{
							DateTime now = DateTime.UtcNow;
							if (partition.Files.TryUpdate(fileItem, new() { hash = fileEntry.hash, lastWriteTimeUtc = now.Ticks, written = true }, fileEntry))
							{
								partition.Modified = true;
							}
							File.SetLastWriteTimeUtc(fileItem.FullName, now);
							fileItem.ResetCachedInfo();
						}
						else if (!writtenBefore)
						{
							partition.Files.TryUpdate(fileItem, new() { hash = fileEntry.hash, lastWriteTimeUtc = fileEntry.lastWriteTimeUtc, written = true }, fileEntry);
						}
						return null;
					}
				}
			}
			if (allowAsync)
			{
				return Task.Run(() => InternalWriteFileIfChanged2(writtenBefore, partition, fileItem, newHash, data, logger, alwaysUpdateTimestamp));
			}

			InternalWriteFileIfChanged2(writtenBefore, partition, fileItem, newHash, data, logger, alwaysUpdateTimestamp);
			return null;
		}

		/// <summary>
		/// If the file already exists on disk and its contents match the new data, update the partition
		/// (and optionally the timestamp) and report that no write is needed.
		/// </summary>
		/// <returns>True if the existing file is up-to-date and no write is required.</returns>
		private static bool IsExistingFileUpToDate(Partition? partition, FileItem fileItem, UInt128 newHash, ReadOnlySpan<byte> span, bool alwaysUpdateTimestamp)
		{
			if (!fileItem.Exists)
			{
				return false;
			}

			// Differing sizes can't match; skip reading and hashing the existing file.
			bool isEqual = fileItem.Length == span.Length && newHash == GetFileHash(fileItem);

			if (isEqual)
			{
				DateTime lastWrite = fileItem.LastWriteTimeUtc;
				if (alwaysUpdateTimestamp)
				{
					lastWrite = DateTime.UtcNow;
					File.SetLastWriteTimeUtc(fileItem.FullName, lastWrite);
					fileItem.ResetCachedInfo();
				}
				if (partition != null)
				{
					if (partition.Files.TryAdd(fileItem, new() { hash = newHash, lastWriteTimeUtc = lastWrite.Ticks }))
					{
						partition.Modified = true;
					}
				}
				return true;
			}

			return false;
		}

		private void InternalWriteFileIfChanged2(bool writtenBefore, Partition? partition, FileItem fileItem, UInt128 newHash, byte[] data, ILogger logger, bool alwaysUpdateTimestamp)
		{
			if (IsExistingFileUpToDate(partition, fileItem, newHash, data, alwaysUpdateTimestamp))
			{
				return;
			}

			EngineBuildLock.CheckWrite(fileItem.Location);

			// Same file is written with different content multiple times
			if (writtenBefore)
			{
				logger.Log(_errorOnRewrite ? LogLevel.Error : LogLevel.Warning, "Re-writing a file that was previously written with different content: \"{File}\"", fileItem.Location);
				_hasErrors = _errorOnRewrite;
			}

			if (!fileItem.Exists)
			{
				if (!fileItem.Directory.Exists)
				{
					DirectoryReference.CreateDirectory(fileItem.Directory.Location);
				}
			}
			else if (_backupModifiedFiles)
			{
				// Make a copy of old file
				FileReference backupFile = new($"{fileItem.FullName}.old");
				try
				{
					logger.LogDebug("Updating {File}: contents have changed. Saving previous version to {BackupFile}.", fileItem.Location, backupFile);
					FileReference.Delete(backupFile);
					FileReference.Move(fileItem.Location, backupFile);
				}
				catch (Exception ex)
				{
					logger.LogWarning("Unable to rename {FileItem} to {BackupFile}", fileItem, backupFile);
					logger.LogDebug(ex, "{Ex}", ExceptionUtils.FormatExceptionDetails(ex));
				}
			}

			// When generating solutions there is a tiny chance that we will write the same file at the same time
			// .. so let's just handle that with retry.
			int retryIndex = 0;
			bool isLocked = false;
			while (true)
			{
				try
				{
					using FileStream file = new(fileItem.FullName, FileMode.Create, FileAccess.Write, FileShare.Read);
					file.Write(data);
					if (isLocked)
					{
						Monitor.Exit(fileItem);
					}
					break;
				}
				catch (Exception e)
				{
					if (retryIndex == 20)
					{
						if (isLocked)
						{
							Monitor.Exit(fileItem);
						}
						throw;
					}

					if (!isLocked)
					{
						logger.LogTrace("Get exception trying to write {Location} ({Message}). Will wait 100ms and try again", fileItem.Location, e.Message);
						Monitor.Enter(fileItem);
						isLocked = true;
					}
					Thread.Sleep(100);
					++retryIndex;
				}
			}

			fileItem.ResetCachedInfo();

			if (partition != null)
			{
				FileEntry fileEntry = new() { hash = newHash, lastWriteTimeUtc = fileItem.LastWriteTimeUtc.Ticks, written = true };
				partition.Files.AddOrUpdate(fileItem, fileEntry, (k,v) => fileEntry);
				partition.Modified = true;
			}
		}

		public void AddPartition(DirectoryReference rootPath, string filterPath, ILogger logger)
		{
			Partition? partition = null;
			lock (_roots)
			{
				(DirectoryReference root, List<(string filter, Partition partition)>) root = _roots.FirstOrDefault(e => e.root == rootPath);
				if (root.root == null)
				{
					root = new(rootPath, []);
					_roots.Add(root);
				}
				List<(string filter, Partition partition)> filters = root.Item2;
				(string filter, Partition partition) filter = filters.FirstOrDefault(f => f.filter == filterPath);
				partition = filter.partition;
				if (partition == null)
				{
					FileReference location;
					if (filterPath.Length != 0)
					{
						location = FileReference.Combine(rootPath, "Intermediate", "Build", filterPath, "FileHashCache.bin");
					}
					else
					{
						location = FileReference.Combine(rootPath, "FileHashCache.bin");
					}
					partition = new Partition(location);
					filters.Add((filterPath, partition));
				}
			}

			lock (partition)
			{
				if (!partition.Loaded)
				{
					partition.Loaded = true;
					if (FileReference.Exists(partition.Location))
					{
						ReadPartition(partition, logger);
					}
				}
			}
		}

		private static readonly string Intermediate = $"{Path.DirectorySeparatorChar}Intermediate";
		private static readonly string External = $"{Path.DirectorySeparatorChar}External";
		private static readonly string Build = $"{Path.DirectorySeparatorChar}Build{Path.DirectorySeparatorChar}";

		private Partition? GetPartition(FileReference fileRef, ILogger logger)
		{
			ReadOnlySpan<char> fullName = fileRef.FullName;
			int index = fullName.IndexOf(Intermediate, FileReference.Comparison);
			if (index == -1)
			{
				if (_roots.Count == 1 && _roots[0].root.FullName.Length == 0) // MountAll
				{
					return _roots[0].Item2[0].partition;
				}

				if (_warnOnNoPartition)
				{
					logger.LogWarning("FileHashCache - {FilePath} is not under intermediate folder", fileRef);
				}
				return null;
			}

			ReadOnlySpan<char> filterPath = fullName.Slice(index + Intermediate.Length);

			if (filterPath.StartsWith(External))
			{
				filterPath = filterPath.Slice(External.Length);
			}

			if (filterPath.StartsWith(Build))
			{
				filterPath = filterPath.Slice(Build.Length);
			}

			Partition? partition = null;

			foreach ((DirectoryReference root, List<(string filter, Partition partition)>) root in _roots)
			{
				if (root.root.FullName.Length != 0 && !fileRef.IsUnderDirectory(root.root))
				{
					continue;
				}

				foreach ((string filter, Partition partition) entry in root.Item2)
				{
					if (filterPath.StartsWith(entry.filter, FileReference.Comparison))
					{
						partition = entry.partition;
						break;
					}
				}

				// Roots are non-overlapping trees, so the first root containing the file is authoritative.
				break;
			}

			if (partition == null)
			{
				if (_warnOnNoPartition)
				{
					logger.LogWarning("FileHashCache - There is no partition covering path to {FilePath}!", fileRef);
				}
				return null;
			}

			return partition;
		}
		private static void ReadPartition(Partition partition, ILogger logger)
		{
			try
			{
				using FileStream stream = File.Open(partition.Location.FullName, FileMode.Open, FileAccess.Read, FileShare.Read);
				using BinaryReader reader = new(stream, Encoding.Default, leaveOpen: false);

				int version = reader.ReadInt32();
				if (version != Partition.CurrentVersion)
				{
					logger.LogDebug(
						"Unable to read dependency cache from {PartitionPath}; version {ReadVersion} vs current {CurrentVersion}",
						partition.Location,
						version,
						Partition.CurrentVersion);
					return;
				}

				int count = reader.ReadInt32();
				partition.Files = new(-1, count);

				string lastFilename = String.Empty;
				StringBuilder sb = new(256);

				for (int i = 0; i < count; i++)
				{
					ushort matchLength = reader.ReadUInt16();
					string str = reader.ReadString();
					sb.Clear().Append(lastFilename, 0, matchLength).Append(str);

					ulong hashA = reader.ReadUInt64();
					UInt128 hashB = reader.ReadUInt64();

					UInt128 hash = (hashB << 64) + hashA;
					long lastWriteTimeUtc = reader.ReadInt64();

					string path = sb.ToString();
					lastFilename = path;
					partition.Files.TryAdd(FileItem.GetItemByPath(path), new() { hash = hash, lastWriteTimeUtc = lastWriteTimeUtc });
				}
			}
			catch (FileNotFoundException)
			{
			}
			catch (DirectoryNotFoundException)
			{
			}
			catch (Exception ex)
			{
				logger.LogInformation("Unable to read {Location} - {Message}", partition.Location, ex.Message);
			}
		}

		private struct FileEntry
		{
			internal UInt128 hash;
			internal long lastWriteTimeUtc;
			internal bool written;
		}

		private class Partition
		{
			internal Partition(FileReference location) { Location = location; }
			internal readonly FileReference Location;
			internal bool Loaded;
			internal bool Modified;
			internal const int CurrentVersion = 2; // hash encoding changed to GetCurrentHashAsUInt128()

			internal ConcurrentDictionary<FileItem, FileEntry> Files = [];
		}

		private readonly List<(DirectoryReference root, List<(string filter, Partition partition)>)> _roots = [];
		private readonly bool _warnOnNoPartition;
		private readonly bool _backupModifiedFiles;
		private readonly bool _errorOnRewrite;
		private bool _hasErrors;
	}
}
