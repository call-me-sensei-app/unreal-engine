// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Compile with the emsdk's clang (target wasm64-unknown-emscripten, the
// flags `em++ --cflags -pthread -m64` prints, computed once per UBT run), archive with llvm-ar, link with em++. The structure of
// Platform/Linux/LinuxToolChain.cs, much reduced: one monolithic binary, no shared libraries, no symbol tools.
//
// Module rules pass Emscripten link settings and ports (-sUSE_ZLIB=1, --use-port=<file>.py) as PublicSystemLibraries entries
// starting with "-s" or "--". Each entry is one literal em++ argument, never shell-quoted: the toolchain quotes it for em++'s
// response file (QuotePassThrough), and a --use-port file whose path em++ would cut at a folder's ':' is passed relative to the
// link's working directory (GetLoadablePortArgument). Shell text with its own quoting goes in the target's
// WasmPlatform.ExtraLinkArgs. A --use-port file and the files under its folder are link inputs (GetPortPackageFiles): editing
// or deleting one relinks, and the makefile watches the folder (IActionGraphBuilder.AddWatchedFolder), so adding, removing or
// renaming a file in it makes the makefile again and relinks once (a folder over MaxPortPackageFiles files, or one that cannot
// be listed, is not watched: only the port file is an input, and a change relinks only when the makefile is made again).

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	class WasmToolChain : ClangToolChain
	{
		readonly ReadOnlyTargetRules Target;
		readonly WasmPlatformSDK SDK;

		/// <summary>The files of the module ports this target's links read (LinkFiles), reported as makefile external dependencies</summary>
		readonly HashSet<FileItem> PortPackageFiles = [];
		readonly System.Threading.Lock PortPackageFilesLock = new();

		/// <summary>The WasmFS fetch backend that replaces emscripten's (see the file's header)</summary>
		static FileReference WasmFsFetchLibrary => FileReference.Combine(Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Link", "wasmfs_fetch.js");

		/// <summary>The crash report's hook in every pthread Worker: the stack of an exception that ends a pthread (see the file's header)</summary>
		static FileReference WasmCrashLibrary => FileReference.Combine(Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Link", "wasm_crash.js");

		/// <summary>The link of a target that keeps the .psym's DWARF runs em++ through this script (bPsymLines, LinkFiles)</summary>
		static FileReference DwarfPostLinkScript => FileReference.Combine(Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Link", "dwarf_post_link.py");

		/// <summary>Writes the crash backend's Breakpad symbols after the link (bWritePsym, PostBuild)</summary>
		static FileReference PsymScript => FileReference.Combine(Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Tools", "deploy", "wasm_psym.py");

		/// <summary>The port that turns on emscripten's 2 GB heap addressing for a lowered Memory64 link (see the file's header)</summary>
		static FileReference UnsignedHeapOffsetsPort => FileReference.Combine(Unreal.EngineDirectory, "Platforms", "Wasm", "Build", "Link", "unsigned_heap_offsets.port.py");

		/// <summary>The working directory of every em++ link (LinkFiles); the toolchain's port is passed relative to it</summary>
		static DirectoryReference LinkWorkingDirectory => Unreal.EngineSourceDirectory;

		static List<string>? CachedEmscriptenCFlags;
		static readonly System.Threading.Lock CFlagsLock = new();

		public WasmToolChain(ReadOnlyTargetRules InTarget, WasmPlatformSDK InSDK, ILogger InLogger)
			: base(GetToolChainOptions(InTarget), InLogger)
		{
			Target = InTarget;
			SDK = InSDK;
		}

		/// <summary>
		/// WasmTargetRules.LTO ("thin" or "full") turns on LTO; ClangToolChain then compiles with
		/// -flto[=thin]. Empty (the default) keeps LTO off
		/// </summary>
		static ClangToolChainOptions GetToolChainOptions(ReadOnlyTargetRules InTarget)
		{
			string LTO = InTarget.WasmPlatform.LTO;
			if (String.Equals(LTO, "thin", StringComparison.OrdinalIgnoreCase))
			{
				return ClangToolChainOptions.EnableLinkTimeOptimization | ClangToolChainOptions.EnableThinLTO;
			}
			if (String.Equals(LTO, "full", StringComparison.OrdinalIgnoreCase))
			{
				return ClangToolChainOptions.EnableLinkTimeOptimization;
			}
			if (!String.IsNullOrEmpty(LTO))
			{
				throw new BuildException($"Wasm LTO must be empty, thin or full (got '{LTO}')");
			}
			return ClangToolChainOptions.None;
		}

		static string ExeSuffix => OperatingSystem.IsWindows() ? ".exe" : "";

		/// <summary>Most threads wasm-opt gets at link time unless BINARYEN_CORES is set (see SetEnvironmentVariables).</summary>
		const int MaxBinaryenCores = 32;

		/// <summary>The BINARYEN_CORES the toolchain sets when the environment has none.</summary>
		internal static string DefaultBinaryenCores => Math.Min(Environment.ProcessorCount, MaxBinaryenCores).ToString(System.Globalization.CultureInfo.InvariantCulture);

		static FileReference GetEmxx()
		{
			FileReference Exe = FileReference.Combine(WasmPlatformSDK.GetEmscriptenDir(), "em++" + ExeSuffix);
			return FileReference.Exists(Exe) ? Exe : FileReference.Combine(WasmPlatformSDK.GetEmscriptenDir(), "em++.bat");
		}

		/// <summary>
		/// Whether this target keeps DWARF line tables for the crash backend's .psym (WasmTargetRules.bPsymLines, by
		/// default on build machines only): only in a link whose level is -O1 (Binaryen runs no optimizer there, only the passes the link asks for, and
		/// keeps the code the same). The compiles and the link both read it
		/// </summary>
		bool bPsymLines
		{
			get
			{
				ReadOnlyWasmTargetRules Rules = Target.WasmPlatform;
				// The link level as GetEmscriptenLinkArguments picks it (Test links as Shipping)
				bool bShippingLink = Target.Configuration == UnrealTargetConfiguration.Shipping || Target.Configuration == UnrealTargetConfiguration.Test;
				string LinkOpt = String.IsNullOrEmpty(Rules.LinkOptimization) ? (bShippingLink ? "-O3" : "-O1") : Rules.LinkOptimization;
				return Rules.bPsymLines && LinkOpt == "-O1";
			}
		}

		/// <summary>The Python em++ runs on (EMSDK_PYTHON, which SetEnvironmentVariables sets, else the one WasmPlatformSDK
		/// picks), for the link's post-link script</summary>
		static FileReference GetLinkPython()
		{
			string? Set = Environment.GetEnvironmentVariable("EMSDK_PYTHON");
			FileReference? Exe = !String.IsNullOrWhiteSpace(Set) ? new FileReference(Set) : WasmPlatformSDK.GetPythonExe();
			if (Exe == null || !FileReference.Exists(Exe))
			{
				throw new BuildException($"The Wasm build writes crash symbols (.psym) with {PsymScript.GetFileName()}, which needs the Python em++ uses: none found (EMSDK_PYTHON is {(String.IsNullOrWhiteSpace(Set) ? "not set" : Set)}). Set EMSDK_PYTHON, or build without -WasmPsym.");
			}
			return Exe;
		}

		protected override ClangToolChainInfo GetToolChainInfo()
		{
			DirectoryReference Bin = WasmPlatformSDK.GetLlvmBinDir();
			return new ClangToolChainInfo(null, FileReference.Combine(Bin, "clang++" + ExeSuffix), FileReference.Combine(Bin, "llvm-ar" + ExeSuffix), Logger);
		}

		/// <inheritdoc/>
		public override void GetExternalDependencies(HashSet<FileItem> ExternalDependencies)
		{
			base.GetExternalDependencies(ExternalDependencies);
			// A port file that changes or goes away regenerates the makefile, which enumerates the port's folder again
			lock (PortPackageFilesLock)
			{
				ExternalDependencies.UnionWith(PortPackageFiles);
			}
		}

		public override void GetVersionInfo(List<string> Lines)
		{
			base.GetVersionInfo(Lines);
			Lines.Add($"Using Emscripten {SDK.GetInstalledVersion()} at {WasmPlatformSDK.GetEmsdkRoot()} (linker {GetEmxx()})");
			if (bCompileOutsideUba && IsUbaExecutorAllowed())
			{
				Lines.Add("UBA object compression is on (bStoreObjFilesCompressed), so Wasm compiles run on this machine outside UBA: remote compilation is disabled for this target");
			}
		}

		/// <summary>
		/// With UBA object compression on (bStoreObjFilesCompressed, Target.bAllowUbaCompression), Wasm compiles stay out of UBA on
		/// every host (CompileCPPFile): wasm-ld reads the objects outside UBA and cannot read UBA's compressed ones. This does not
		/// depend on which hosts UBA compresses on today (it leaves Mac objects uncompressed), so a host that starts compressing
		/// does not break the link
		/// </summary>
		bool bCompileOutsideUba => Target.bAllowUbaCompression;

		/// <summary>Whether this build runs its actions through the UBA executor (-NoUBA or bAllowUBAExecutor=false turn it off)</summary>
		static bool IsUbaExecutorAllowed()
		{
			BuildConfiguration Configuration = new();
			XmlConfig.ApplyTo(Configuration);
			new CommandLineArguments([.. Environment.GetCommandLineArgs().Skip(1)]).ApplyTo(Configuration);
			return Configuration.bAllowUBAExecutor;
		}

		/// <summary>
		/// em++ and its Python need the emsdk environment; actions inherit UBT's environment, so set it on this process.
		/// </summary>
		public override void SetEnvironmentVariables()
		{
			base.SetEnvironmentVariables();
			DirectoryReference Root = WasmPlatformSDK.GetEmsdkRoot();
			// No emsdk found is a clear error here, not a failed em++ launch later
			if (!FileReference.Exists(FileReference.Combine(Root, ".emscripten")))
			{
				throw new BuildException(WasmPlatformSDK.GetInstallHint());
			}
			Environment.SetEnvironmentVariable("EMSDK", ToToolPath(Root.FullName));
			Environment.SetEnvironmentVariable("EM_CONFIG", FileReference.Combine(Root, ".emscripten").FullName);
			// A fresh emsdk's first run prints "shared:INFO: (Emscripten: Running sanity checks)" on stdout, which the --cflags query
			// below would read as compiler inputs (and UBT would cache them in the makefile): the checks run once at install instead
			Environment.SetEnvironmentVariable("EMCC_SKIP_SANITY_CHECK", "1");
			// wasm-opt sizes its thread pool to the host, and on many-core hosts its parallel passes contend: a large link's
			// wasm-opt step ran 794 s with 128 threads and 653 s with 32 (same output). A BINARYEN_CORES already set still wins.
			if (String.IsNullOrEmpty(Environment.GetEnvironmentVariable("BINARYEN_CORES")))
			{
				Environment.SetEnvironmentVariable("BINARYEN_CORES", DefaultBinaryenCores);
			}
			List<string> PathAdds = [WasmPlatformSDK.GetEmscriptenDir().FullName, WasmPlatformSDK.GetLlvmBinDir().FullName];
			DirectoryReference? Node = WasmPlatformSDK.GetBundledToolDir("node");
			if (Node != null)
			{
				FileReference NodeExe = FileReference.Combine(Node, "bin", "node" + ExeSuffix);
				if (!FileReference.Exists(NodeExe))
				{
					NodeExe = FileReference.Combine(Node, "node" + ExeSuffix);
				}
				Environment.SetEnvironmentVariable("EMSDK_NODE", NodeExe.FullName);
				PathAdds.Add(NodeExe.Directory.FullName);
			}
			FileReference? PythonExe = WasmPlatformSDK.GetPythonExe();
			if (PythonExe != null)
			{
				Environment.SetEnvironmentVariable("EMSDK_PYTHON", PythonExe.FullName);
				PathAdds.Add(PythonExe.Directory.FullName);
			}
			string CurrentPath = Environment.GetEnvironmentVariable("PATH") ?? "";
			Environment.SetEnvironmentVariable("PATH", String.Join(Path.PathSeparator, PathAdds) + Path.PathSeparator + CurrentPath);
		}

		static string? CachedEmscriptenCFlagsKey;

		/// <summary>
		/// The target, sysroot and defines em++ itself would pass to clang (`em++ --cflags [-pthread] -m64`), read once per mode.
		/// </summary>
		List<string> GetEmscriptenCFlags()
		{
			bool bNoPthread = Target.WasmPlatform.bNoPthread;
			bool bNoLongjmp = Target.WasmPlatform.bNoLongjmp;
			string CacheKey = $"{bNoPthread}:{bNoLongjmp}";
			lock (CFlagsLock)
			{
				if (CachedEmscriptenCFlags != null && CachedEmscriptenCFlagsKey == CacheKey)
				{
					return CachedEmscriptenCFlags;
				}
				SetEnvironmentVariables();
				string QueryArgs = bNoPthread ? "--cflags -m64" : "--cflags -pthread -m64";
				if (bNoLongjmp)
				{
					QueryArgs += " -sSUPPORT_LONGJMP=0";
				}
				string Output = Utils.RunLocalProcessAndReturnStdOut(GetEmxx().FullName, QueryArgs, Logger);
				List<string> Flags = [];
				// Only the flags line (it names the target); any other output is diagnostics
				string FlagsLine = Output.Split('\n').FirstOrDefault(x => x.Contains("-target", StringComparison.Ordinal)) ?? Output;
				foreach (string Token in SplitShellWords(FlagsLine))
				{
					// A flag's separate argument (-target wasm64-unknown-emscripten, -isystem <dir>, ...) is not a flag itself
					string Previous = Flags.Count > 0 ? Flags[Flags.Count - 1] : "";
					bool bArgument = Previous is "-target" or "-mllvm" or "-Xclang" or "-isystem" or "-include" or "-iwithsysroot" or "-iprefix" or "-idirafter";
					if (!Token.StartsWith('-') && !bArgument)
					{
						throw new BuildException($"em++ --cflags gave a token that is not a flag ('{Token}'): {Output}");
					}
					Flags.Add(Token);
				}
				if (!Flags.Any(x => x.StartsWith("--sysroot", StringComparison.Ordinal)))
				{
					throw new BuildException($"em++ --cflags gave no sysroot: {Output}");
				}
				CachedEmscriptenCFlags = Flags;
				CachedEmscriptenCFlagsKey = CacheKey;
				return Flags;
			}
		}

		/// <summary>
		/// Splits em++'s output (POSIX shell quoting with single quotes) into words.
		/// </summary>
		static IEnumerable<string> SplitShellWords(string Text)
		{
			System.Text.StringBuilder Word = new();
			bool bInSingle = false, bInDouble = false, bHasWord = false;
			foreach (char C in Text)
			{
				if (bInSingle)
				{
					if (C == '\'')
					{
						bInSingle = false;
					}
					else
					{
						Word.Append(C);
					}
				}
				else if (bInDouble)
				{
					if (C == '"')
					{
						bInDouble = false;
					}
					else
					{
						Word.Append(C);
					}
				}
				else if (C == '\'')
				{
					bInSingle = true;
					bHasWord = true;
				}
				else if (C == '"')
				{
					bInDouble = true;
					bHasWord = true;
				}
				else if (Char.IsWhiteSpace(C))
				{
					if (bHasWord)
					{
						yield return Word.ToString();
						Word.Clear();
						bHasWord = false;
					}
				}
				else
				{
					Word.Append(C);
					bHasWord = true;
				}
			}
			if (bHasWord)
			{
				yield return Word.ToString();
			}
		}

		/// <summary>
		/// One argument as em++ and clang read it back from a response file. em++ splits its response file with Python's shlex in
		/// POSIX mode (tools/response_file.py) and clang with LLVM's GNU tokenizer; both return the text inside double quotes
		/// unchanged once '\' and '"' are escaped
		/// </summary>
		/// <param name="argument">The argument, such as a path</param>
		/// <returns>The argument in double quotes, with '\' and '"' escaped</returns>
		internal static string QuoteForResponseFile(string argument) => $"\"{argument.Replace("\\", "\\\\", StringComparison.Ordinal).Replace("\"", "\\\"", StringComparison.Ordinal)}\"";

		/// <summary>
		/// Whether a response-file tokenizer would read part of the text as separators or quoting
		/// </summary>
		/// <param name="text">The text</param>
		/// <returns>True when the text holds whitespace, an apostrophe, a double quote or a backslash</returns>
		static bool NeedsQuoting(string text) => text.Any(c => Char.IsWhiteSpace(c) || c == '\'' || c == '"' || c == '\\');

		/// <summary>
		/// A compile argument for clang's response file, such as -ffile-prefix-map with an engine path that holds an apostrophe, a
		/// space or a Windows path's '\'
		/// </summary>
		/// <param name="Argument">The argument</param>
		/// <returns>The argument, quoted when it needs it; one that starts with '"' is already quoted</returns>
		static string Quote(string Argument) => (NeedsQuoting(Argument) && !Argument.StartsWith('"')) ? QuoteForResponseFile(Argument) : Argument;

		/// <summary>
		/// A module's em++ argument (a PublicSystemLibraries entry starting with '-') for the link's response file. The entry is
		/// one literal argument, never shell text: its value (after the first '=') is always quoted, and so is the whole entry when
		/// it has no '=' or its text before the '=' needs it, so em++'s POSIX split of the file reads back exactly what the module
		/// wrote, an engine root such as D:/Team's_UE, a space or a Windows path's '\' included
		/// </summary>
		/// <param name="argument">The module's argument, such as --use-port=D:/Team's_UE/Engine/.../emdawnwebgpu.port.py</param>
		/// <returns>The argument for the response file</returns>
		internal static string QuotePassThrough(string argument)
		{
			int equalsIndex = argument.IndexOf('=', StringComparison.Ordinal);
			if (equalsIndex < 0 || NeedsQuoting(argument[..equalsIndex]))
			{
				return QuoteForResponseFile(argument);
			}
			return $"{argument[..(equalsIndex + 1)]}{QuoteForResponseFile(argument[(equalsIndex + 1)..])}";
		}

		/// <summary>
		/// em++ reads a ':' after the second character of a --use-port value as the start of the port's options
		/// (tools/ports/__init__.py, split_port_options), so a module's port file whose full path has one (an engine or project
		/// under a folder such as /srv/ue:5.9) is passed relative to the link's working directory, which em++ resolves it
		/// against; the port's options, if any, follow it unchanged
		/// </summary>
		/// <param name="argument">A module's em++ argument, such as --use-port=/srv/ue:5.9/Engine/.../emdawnwebgpu.port.py</param>
		/// <param name="workingDirectory">The link's working directory</param>
		/// <returns>An argument from which em++ loads the same port; every other argument, and a port path em++ reads whole, unchanged</returns>
		/// <exception cref="BuildException">The port's path relative to the working directory has such a ':' too (a rooted port file, or
		/// a relative one with a '/' or '\' before that ':'; without one the value is a built-in port's name, which em++ itself checks)</exception>
		internal static string GetLoadablePortArgument(string argument, DirectoryReference workingDirectory)
		{
			const string Prefix = "--use-port=";
			if (!argument.StartsWith(Prefix, StringComparison.Ordinal))
			{
				return argument;
			}
			string value = argument[Prefix.Length..];
			string? portFile = GetPortFile(argument);
			if (portFile == null || !HasPortOptionsSeparator(portFile))
			{
				return argument;
			}
			// em++ cuts the file's path at a folder's ':'. A rooted path is made relative to the working directory and a relative
			// one is checked as written
			int fileEnd = portFile.Length;
			bool isRooted = Path.IsPathRooted(portFile);
			string relativePortFile = isRooted ? Path.GetRelativePath(workingDirectory.FullName, portFile).Replace(Path.DirectorySeparatorChar, '/') : portFile;
			if (HasPortOptionsSeparator(relativePortFile))
			{
				throw new BuildException($"em++ cannot load the port {portFile}: --use-port reads a ':' after the second character as the start of the port's options, and the port's path relative to the link's working directory ({workingDirectory}) has one too. Use a port path without ':'.");
			}
			return $"{Prefix}{relativePortFile}{value[fileEnd..]}";
		}

		/// <summary>
		/// Whether em++'s --use-port parser would cut a value at a ':'
		/// </summary>
		/// <param name="value">The --use-port value</param>
		/// <returns>True when the value has a ':' after its second character (the first two may be a Windows drive)</returns>
		static bool HasPortOptionsSeparator(string value) => value.Length > 2 && value.IndexOf(':', 2) >= 0;

		/// <summary>
		/// The port file a module's --use-port entry names, read as em++ reads it: the value up to the first ".py" that ends it or
		/// is followed by ':' and the port's options
		/// </summary>
		/// <param name="argument">A module's em++ argument, such as --use-port=D:/UE/Engine/.../emdawnwebgpu.port.py</param>
		/// <returns>The port file as written (rooted, or relative to the link's working directory); null for another argument or a
		/// built-in port (a name, with options that may end in .py, before a ':' with no '/' or '\' ahead of it)</returns>
		internal static string? GetPortFile(string argument)
		{
			const string Prefix = "--use-port=";
			if (!argument.StartsWith(Prefix, StringComparison.Ordinal))
			{
				return null;
			}
			string value = argument[Prefix.Length..];
			int fileEnd = -1;
			for (int pyIndex = value.IndexOf(".py", StringComparison.Ordinal); pyIndex >= 0 && fileEnd < 0; pyIndex = value.IndexOf(".py", pyIndex + 1, StringComparison.Ordinal))
			{
				int end = pyIndex + 3;
				fileEnd = (end == value.Length || value[end] == ':') ? end : -1;
			}
			if (fileEnd < 0)
			{
				return null;
			}
			string portFile = value[..fileEnd];
			if (HasPortOptionsSeparator(portFile) && !Path.IsPathRooted(portFile) && value[..value.IndexOf(':', 2)].IndexOfAny(['/', '\\']) < 0)
			{
				return null;
			}
			return portFile;
		}

		/// <summary>The most files a port's folder may add to a link's prerequisites; a port sits in its own package folder</summary>
		const int MaxPortPackageFiles = 500;

		/// <summary>
		/// How a port's folder is listed: Python's bytecode cache (em++ writes it while it links) and build output folders are not
		/// walked; dot files and folders, hidden and system entries, Python bytecode and editor and merge leftovers (name~, .swp,
		/// #name#, .tmp, .orig, .rej) are left out; folder links are not walked. The makefile watches the folder under the same rules
		/// </summary>
		internal static readonly WatchedFolderRules PortPackageRules = new(["__pycache__", "Intermediate", "Saved", "Binaries", "DerivedDataCache", "obj"],
			["*~", "#", "#*#", "*.pyc", "*.swp", "*.tmp", "*.orig", "*.rej"], skipDotEntries: true, FileAttributes.Hidden | FileAttributes.System);

		/// <summary>
		/// The files a module port hands em++: the port file and every file under its folder (its JS libraries, archives and
		/// sources) that PortPackageRules keeps. The list is made with the makefile
		/// </summary>
		/// <param name="portFile">The port file</param>
		/// <param name="logger">For the warning, printed when the makefile is made, when the folder holds more than MaxPortPackageFiles
		/// files or cannot be listed</param>
		/// <returns>The files, sorted; only the port file when the folder holds too many or cannot be listed; empty when the port file
		/// does not exist</returns>
		internal static List<FileReference> GetPortPackageFiles(FileReference portFile, ILogger logger) => ListPortPackage(portFile, logger, out _);

		/// <summary>
		/// The files a module port hands em++ (GetPortPackageFiles), and the folder's listing for the makefile to watch, so a file
		/// added to the package makes the makefile again
		/// </summary>
		/// <param name="portFile">The port file</param>
		/// <param name="logger">For the warnings printed when the makefile is made</param>
		/// <param name="watchedFolder">The port folder's listing; null when the port file does not exist, or when the folder holds
		/// too many files or cannot be listed (only the port file is an input then)</param>
		/// <returns>The files, sorted</returns>
		internal static List<FileReference> ListPortPackage(FileReference portFile, ILogger logger, out WatchedFolder? watchedFolder)
		{
			watchedFolder = null;
			if (!FileReference.Exists(portFile))
			{
				return [];
			}
			List<FileReference> files = [];
			try
			{
				watchedFolder = WatchedFolder.List(portFile.Directory, PortPackageRules, MaxPortPackageFiles, files);
				if (watchedFolder == null)
				{
					logger.LogWarning("The port {PortFile} sits in a folder with more than {MaxFiles} files, or as many hidden or system entries: only the port file is a link prerequisite and the folder is not watched, so editing, adding or removing its other files does not relink. Put the port in its own package folder.", portFile, MaxPortPackageFiles);
					return [portFile];
				}
			}
			catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
			{
				logger.LogWarning("The folder of the port {PortFile} cannot be listed ({Reason}): only the port file is a link prerequisite and the folder is not watched, so editing, adding or removing its other files does not relink.", portFile, ex.Message);
				return [portFile];
			}
			// The port file is always an input, even when its attributes leave it out of the listing
			if (!files.Contains(portFile))
			{
				files.Add(portFile);
			}
			files.Sort((a, b) => String.CompareOrdinal(a.FullName, b.FullName));
			return files;
		}

		/// <summary>
		/// A fingerprint of which files a port's package holds, for the link's command version: a file added to or removed from the
		/// list relinks once. Made from the files' paths relative to the port's folder, with '/' separators, sorted ordinally, so it
		/// is the same on every machine and workspace root and in any enumeration order
		/// </summary>
		/// <param name="portFolder">The port file's folder</param>
		/// <param name="files">The package's files (GetPortPackageFiles), in any order</param>
		/// <returns>The fingerprint, a hash in hex</returns>
		internal static string GetPortPackageFingerprint(DirectoryReference portFolder, IEnumerable<FileReference> files)
		{
			List<string> relativePaths = [.. files.Select(x => x.MakeRelativeTo(portFolder).Replace(Path.DirectorySeparatorChar, '/'))];
			relativePaths.Sort(StringComparer.Ordinal);
			return IoHash.Compute(System.Text.Encoding.UTF8.GetBytes(String.Join('\n', relativePaths))).ToString();
		}

		/// <summary>
		/// A path as em++, clang and llvm-ar take it on this host: on Windows '\' is the separator and becomes '/'; on Linux and
		/// Mac '\' is a character of a file name and stays
		/// </summary>
		/// <param name="path">The path</param>
		/// <returns>The path for the tool</returns>
		static string ToToolPath(string path) => ToToolPathForSeparator(path, Path.DirectorySeparatorChar);

		/// <summary>
		/// A path as em++, clang and llvm-ar take it on a host whose directory separator is the given one
		/// </summary>
		/// <param name="path">The path</param>
		/// <param name="directorySeparator">The host's directory separator, such as Path.DirectorySeparatorChar</param>
		/// <returns>The path with '/' for '\' when the separator is '\' (Windows), else the path unchanged</returns>
		internal static string ToToolPathForSeparator(string path, char directorySeparator) => directorySeparator == '\\' ? path.Replace('\\', '/') : path;

		/// <summary>
		/// With UBA object compression (bStoreObjFilesCompressed, Target.bAllowUbaCompression), a compile or PCH action that runs in
		/// UBA writes its .o or .gch compressed, and only a process UBA runs can read it. The link runs outside UBA (see
		/// LinkFiles), so Wasm keeps its compiles out of UBA as well: they run on this machine, natively, and write plain
		/// files. The setting is session-wide, and a build that has the editor and a Wasm target in one UBT run keeps it for the
		/// native targets. The command version drops the compression tag, because these outputs are the same bytes as a build
		/// without compression, and outputs an earlier build stored compressed (tagged) compile again.
		/// </summary>
		protected override Action CompileCPPFile(CppCompileEnvironment CompileEnvironment, FileItem SourceFile, DirectoryReference OutputDir, string ModuleName, IActionGraphBuilder Graph, IReadOnlyCollection<string> GlobalArguments, CPPOutput Result)
		{
			Action CompileAction = base.CompileCPPFile(CompileEnvironment, SourceFile, OutputDir, ModuleName, Graph, GlobalArguments, Result);
			if (bCompileOutsideUba)
			{
				CompileAction.bCanExecuteInUBA = false;
				CompileAction.bCanExecuteRemotely = false;
				CompileAction.CommandVersion = Info.ClangVersionString;
				// No UBA artifact cache either: a cache hit writes the outputs through the session, compressed
				CompileAction.ArtifactMode = ArtifactMode.None;
			}
			return CompileAction;
		}

		/// <summary>
		/// Compiles and the link that run outside UBA (bCompileOutsideUba, and the link always) have no UBA file system to map
		/// virtual paths, so the target's actions use real paths (as AppleToolChain does for its tools that cannot)
		/// </summary>
		public override void SetUpGlobalEnvironment(ReadOnlyTargetRules InTarget, CppCompileEnvironment GlobalCompileEnvironment, LinkEnvironment GlobalLinkEnvironment)
		{
			base.SetUpGlobalEnvironment(InTarget, GlobalCompileEnvironment, GlobalLinkEnvironment);
			// The emsdk's clang is built without the static analyzer: "clang -cc1 -analyzer-checker-help" lists no checkers, and
			// with no input it reads its source from standard input, so ClangToolChain's checker query (ClangWarnings) never returns
			// and the build hangs. A static analysis build (-StaticAnalyzer=Default) compiles Wasm without the analysis instead
			if (StaticAnalyzer == StaticAnalyzer.Default)
			{
				Logger.LogInformation("Wasm: the emsdk's clang has no static analyzer; {Target} compiles without static analysis", InTarget.Name);
				StaticAnalyzer = StaticAnalyzer.None;
			}
			GlobalLinkEnvironment.RootPaths.bUseVfs = false;
			if (bCompileOutsideUba)
			{
				GlobalCompileEnvironment.RootPaths.bUseVfs = false;
			}
		}

		protected override void GetCompileArguments_Global(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			Arguments.Add("--driver-mode=g++");
			foreach (string Flag in GetEmscriptenCFlags())
			{
				Arguments.Add(Quote(ToToolPath(Flag)));
			}
			if (!Target.WasmPlatform.bNoPthread)
			{
				Arguments.Add("-pthread");
			}
			Arguments.Add("-mbulk-memory");
			Arguments.Add("-mnontrapping-fptoint");
			Arguments.Add("-msign-ext");
			if (Target.WasmPlatform.bSimd128)
			{
				Arguments.Add("-msimd128");
			}
			if (Target.WasmPlatform.bModernWasmISA)
			{
				Arguments.Add("-mextended-const");
				Arguments.Add("-mtail-call");
				Arguments.Add("-mmultivalue");
				if (Target.WasmPlatform.bSimd128)
				{
					Arguments.Add("-mrelaxed-simd");
				}
			}
			if (Target.WasmPlatform.bSseEmulation && Target.WasmPlatform.bSimd128)
			{
				// What em++ adds for -msse4.1 (tools/compile.py); clang itself rejects -msse4.1 for a wasm target. Emscripten's
				// xmmintrin.h..smmintrin.h map the intrinsics to SIMD128.
				foreach (string Feature in new string[] { "__SSE__", "__SSE2__", "__SSE3__", "__SSSE3__", "__SSE4_1__" })
				{
					Arguments.Add("-D" + Feature + "=1");
				}
			}
			Arguments.Add("-m64");
			Arguments.Add("-fno-math-errno");
			Arguments.Add("-fvisibility=hidden");
			if (Target.WasmPlatform.bHonorSizeOptimization || Target.WasmPlatform.bAggressiveBinaryenSize)
			{
				Arguments.Add("-fvisibility-inlines-hidden");
			}
			if (Target.WasmPlatform.bNoStaticDestructorsNone)
			{
				Arguments.Add("-fc++-static-destructors=none");
			}
			Arguments.Add(GetRTTIFlag(CompileEnvironment));
			Arguments.Add("-DUSE_DEBUG_LOGGING=0");
			Arguments.Add("-DUSE_EVENT_LOGGING=0");
			// The crash backend's .psym lines (bPsymLines): line tables only (no types or variables, no columns), which leave the code as
			// it is. DWARF 4: Binaryen keeps it valid when the link's passes (the Memory64 lowering) move the code, and leaves a
			// DWARF 5 line table at the old addresses. -fdebug-default-version, not -gdwarf-4, which would turn on full debug info
			// (Lyra: 2.7 GB of DWARF in the objects instead of about 0.2 GB, and a link that ran out of memory in Binaryen)
			if (bPsymLines)
			{
				Arguments.Add("-gline-tables-only");
				Arguments.Add("-fdebug-default-version=4");
				Arguments.Add("-gno-column-info");
			}
			// UE 5.9 (the release scan): a wasm must not carry build-machine paths (__FILE__ in checks and logs, DWARF
			// names): map the engine and project folders to /Engine and /Project. -ffile-prefix-map covers both the macro and the
			// debug-info prefix; both slash forms are given because UBT and em++ pass either. Every configuration
			// (a Development stage carried absolute engine source paths). -WasmKeepSourcePaths keeps every real path.
			// -WasmSeparateDwarf (Development only) keeps the real paths in the debug info, which goes to its own file, so a
			// debugger finds the sources, and maps only the macro (-fmacro-prefix-map), so the public .wasm's __FILE__ strings
			// carry no build-machine path either.
			bool bReleaseConfig = Target.Configuration == UnrealTargetConfiguration.Shipping || Target.Configuration == UnrealTargetConfiguration.Test;
			if (!Target.WasmPlatform.bKeepSourcePaths)
			{
				string PrefixMap = (bReleaseConfig || !Target.WasmPlatform.bSeparateDwarf) ? "-ffile-prefix-map" : "-fmacro-prefix-map";
				// The emsdk too: libc++ and musl headers expand __FILE__ in their asserts
				List<(DirectoryReference Dir, string To)> Maps = [(Unreal.EngineDirectory, "/Engine"), (WasmPlatformSDK.GetEmsdkRoot(), "/emsdk")];
				if (Target.ProjectFile != null)
				{
					Maps.Add((Target.ProjectFile.Directory, "/Project"));
				}
				foreach ((DirectoryReference Dir, string To) in Maps)
				{
					string Native = Dir.FullName.TrimEnd('\\', '/');
					foreach (string From in new string[] { Native, ToToolPath(Native) }.Distinct())
					{
						Arguments.Add(Quote($"{PrefixMap}={From}={To}"));
					}
				}
			}
			if (!String.IsNullOrWhiteSpace(Target.WasmPlatform.ExtraCompileArgs))
			{
				Arguments.Add(Target.WasmPlatform.ExtraCompileArgs);
			}

			base.GetCompileArguments_Global(CompileEnvironment, Arguments);
		}

		// WasmToolChain manages its own /Engine, /Project, /emsdk prefix maps and -WasmKeepSourcePaths policy above.
		protected override void GetCompileArguments_TrimPaths(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
		}

		protected override void GetCompileArguments_WarningsAndErrors(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			base.GetCompileArguments_WarningsAndErrors(CompileEnvironment, Arguments);

			// The emsdk's clang is newer than the 20.x UE 5.8 targets on Linux: new diagnostics stay warnings, each named.
			Arguments.Add("-Wno-unknown-warning-option");
			Arguments.Add("-Wno-error=deprecated-declarations");
			Arguments.Add("-Wno-error=nontrivial-memcall");
			Arguments.Add("-Wno-error=character-conversion");
			// clang 24: [[nodiscard]] on void functions (UE marks some), new attribute diagnostics
			Arguments.Add("-Wno-error=ignored-attributes");
			Arguments.Add("-Wno-error=constant-logical-operand");
			// clang 24's fortify-style memcpy size checks (IoStore OnDemand's TField copies a wider value into its own size)
			Arguments.Add("-Wno-error=stringop-overread");
			// clang 24 diagnostics the game code trips (the Win64 clang and MSVC builds do not report them)
			Arguments.Add("-Wno-error=comment");
			Arguments.Add("-Wno-error=unreachable-code-loop-increment");
			Arguments.Add("-Wno-error=range-loop-construct");
			// #pragma float_control: WebAssembly has one floating-point mode
			Arguments.Add("-Wno-error=ignored-pragmas");
		}

		protected override void GetCompileArguments_Optimizations(CppCompileEnvironment CompileEnvironment, List<string> Arguments)
		{
			base.GetCompileArguments_Optimizations(CompileEnvironment, Arguments);

			if (!CompileEnvironment.bOptimizeCode)
			{
				Arguments.Add("-O0");
			}
			// The target's or module's OptimizationLevel (OptimizeForSizeModules,
			// -OptimizationLevel=Size), as LinuxToolChain does. Modules nobody lists keep -O3/-O2
			// Only with WasmPlatform.bHonorSizeOptimization (-WasmSizeOpt), so a target that set these levels for
			// another platform keeps the default Wasm code
			else if (Target.WasmPlatform.bHonorSizeOptimization && CompileEnvironment.OptimizationLevel == OptimizationMode.Size)
			{
				Arguments.Add("-Oz");
			}
			else if (Target.WasmPlatform.bHonorSizeOptimization && CompileEnvironment.OptimizationLevel == OptimizationMode.SizeAndSpeed)
			{
				Arguments.Add("-Os");
			}
			else if (CompileEnvironment.Configuration == CppConfiguration.Shipping)
			{
				Arguments.Add("-O3");
			}
			else
			{
				Arguments.Add("-O2");
			}

			// Emit whole-program devirtualization flags under the exact same LTO guard as ClangToolChain (-flto).
			if (Target.WasmPlatform.bWholeProgramVTables
				&& Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization)
				&& CompileEnvironment.bAllowLTCG)
			{
				Arguments.Add("-fwhole-program-vtables");
				if (!Options.HasFlag(ClangToolChainOptions.EnableThinLTO))
				{
					Arguments.Add("-fvirtual-function-elimination");
				}
			}
		}

		protected override string EscapePreprocessorDefinition(string Definition)
		{
			string[] SplitData = Definition.Split('=', 2);
			string Key = SplitData[0];
			string? Value = SplitData.Length > 1 ? SplitData[1] : null;
			if (String.IsNullOrEmpty(Key))
			{
				return "";
			}
			if (!String.IsNullOrEmpty(Value))
			{
				if (!Value.StartsWith('\"') && (Value.Contains(' ', StringComparison.Ordinal) || Value.Contains('$', StringComparison.Ordinal)))
				{
					Value = "\"" + Value.Trim('\"') + "\"";
				}
				Value = Value.Replace("\"", "\\\"", StringComparison.Ordinal);
			}
			return Value == null ? Key : $"{Key}={Value}";
		}

		/// <summary>
		/// The receipt lists the .wasm em++ writes beside the game's .js, which the .js loads. A receipt is what an installed build
		/// tags and copies (the engine's prebuilt UnrealGame, which a content-only project runs) and what UAT stages from; with only
		/// the .js in it, an installed engine would ship UnrealGame without its .wasm. The symbol map (&lt;Game&gt;.js.symbols, every
		/// link) and, with bWritePsym, the Breakpad symbols (&lt;Game&gt;.wasm.psym, PostBuild) are listed as symbol files, so an
		/// installed engine carries UnrealGame's and a symbol upload finds them beside the .js; UAT stages them as debug files
		/// </summary>
		public override void ModifyBuildProducts(ReadOnlyTargetRules Target, UEBuildBinary Binary, IEnumerable<string> Libraries, IEnumerable<UEBuildBundleResource> BundleResources, Dictionary<FileReference, BuildProductType> BuildProducts)
		{
			base.ModifyBuildProducts(Target, Binary, Libraries, BundleResources, BuildProducts);
			if (Binary.Type != UEBuildBinaryType.Executable)
			{
				return;
			}
			// (the .js the binary registered, which carries any -Cmd suffix of a console-app-only executable)
			foreach (FileReference OutputFile in BuildProducts.Where(x => x.Value == BuildProductType.Executable && x.Key.HasExtension(".js")).Select(x => x.Key).ToList())
			{
				BuildProducts[OutputFile.ChangeExtension(".wasm")] = BuildProductType.RequiredResource;
				BuildProducts[OutputFile.ChangeExtension(".js.symbols")] = BuildProductType.SymbolFile;
				if (WritesPsym(Target))
				{
					BuildProducts[OutputFile.ChangeExtension(".wasm.psym")] = BuildProductType.SymbolFile;
				}
			}
		}

		/// <summary>Whether the build writes the .psym: bWritePsym, or bPsymLines (lines are asked for in a .psym)</summary>
		static bool WritesPsym(ReadOnlyTargetRules Rules) => Rules.WasmPlatform.bWritePsym || Rules.WasmPlatform.bPsymLines;

		/// <summary>
		/// The crash backend's Breakpad symbols (bWritePsym: by default on build machines only; bPsymLines writes them too):
		/// &lt;Game&gt;.wasm.psym beside the .js, written by Build/Tools/deploy/wasm_psym.py from the linked .wasm, its symbol map
		/// and, with bPsymLines, the link's debug .wasm. Staging copies the .wasm unchanged (same name, same bytes), so the MODULE
		/// id (the .wasm's SHA-256) and the addresses (its file offsets) are those of the file the page loads; UAT checks the id
		/// before it stages the .psym
		/// </summary>
		public override ICollection<FileItem> PostBuild(ReadOnlyTargetRules Target, FileItem Executable, LinkEnvironment ExecutableLinkEnvironment, IActionGraphBuilder Graph)
		{
			List<FileItem> Outputs = [.. base.PostBuild(Target, Executable, ExecutableLinkEnvironment, Graph)];
			if (!WritesPsym(Target) || !Executable.Location.HasExtension(".js"))
			{
				return Outputs;
			}
			FileReference Wasm = Executable.Location.ChangeExtension(".wasm");
			FileReference Symbols = Executable.Location.ChangeExtension(".js.symbols");
			FileReference DebugWasm = Executable.Location.ChangeExtension(".wasm.debug.wasm");
			FileItem Psym = FileItem.GetItemByFileReference(Executable.Location.ChangeExtension(".wasm.psym"));

			Action PsymAction = Graph.CreateAction(ActionType.PostBuildStep);
			PsymAction.WorkingDirectory = Unreal.EngineDirectory;
			PsymAction.CommandPath = GetLinkPython();
			PsymAction.CommandArguments = $"-I -B \"{PsymScript.FullName}\" --wasm \"{Wasm.FullName}\" --symbols \"{Symbols.FullName}\""
				+ (bPsymLines ? $" --debug-wasm \"{DebugWasm.FullName}\"" : "") + $" -o \"{Psym.AbsolutePath}\"";
			PsymAction.CommandDescription = "Psym";
			PsymAction.StatusDescription = Psym.Location.GetFileName();
			PsymAction.bCanExecuteRemotely = false;
			PsymAction.bCanExecuteInUBA = false;
			PsymAction.PrerequisiteItems.Add(Executable);
			PsymAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(Wasm));
			PsymAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(Symbols));
			PsymAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(PsymScript));
			if (bPsymLines)
			{
				PsymAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(DebugWasm));
			}
			PsymAction.ProducedItems.Add(Psym);
			// A failed run leaves no .psym of an older link to be found up to date
			PsymAction.DeleteItems.Add(Psym);
			Outputs.Add(Psym);
			return Outputs;
		}

		public override FileItem LinkFiles(LinkEnvironment LinkEnvironment, bool bBuildImportLibraryOnly, IActionGraphBuilder Graph)
		{
			if (LinkEnvironment.bIsBuildingLibrary || bBuildImportLibraryOnly)
			{
				return CreateArchive(LinkEnvironment, Graph);
			}
			if (LinkEnvironment.bIsBuildingDLL)
			{
				throw new BuildException("Wasm links monolithic binaries only");
			}

			Action LinkAction = Graph.CreateAction(ActionType.Link);
			LinkAction.RootPaths = LinkEnvironment.RootPaths;
			LinkAction.WorkingDirectory = LinkWorkingDirectory;
			LinkAction.CommandPath = GetEmxx();
			LinkAction.CommandDescription = "Link";
			LinkAction.CommandVersion = Info.ClangVersionString;
			LinkAction.bCanExecuteRemotely = false;
			// Local only (em++ is a Python driver that spawns clang, wasm-ld, Binaryen and node), and outside UBA's detoured
			// file system: em++ rewrites the linked .wasm in place (wasm-ld writes it, then the Binaryen passes read and rewrite
			// the same path), and under UBA a later pass read a truncated file for a large output ("Section extends beyond end
			// of input"). With UBA object compression on, the compiles stay out of UBA too (CompileCPPFile), so every input is a
			// plain file.
			LinkAction.bCanExecuteInUBA = false;
			LinkAction.Weight = 4.0f;

			FileItem OutputFile = FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath);
			LinkAction.ProducedItems.Add(OutputFile);
			LinkAction.ProducedItems.Add(FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath.ChangeExtension(".wasm")));
			// The symbol map (--emit-symbol-map, every configuration: GetEmscriptenLinkArguments) is deleted before the link, so one an
			// older link wrote is never staged beside this link's .wasm, whose crash reports it would misname. A produced item
			// only for the .psym step: otherwise whether em++ writes it may also depend on ExtraLinkArgs (emscripten's -g levels)
			FileItem SymbolMap = FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath.ChangeExtension(".js.symbols"));
			LinkAction.DeleteItems.Add(SymbolMap);
			// (a produced item when the .psym step reads it, so a map deleted after the link links again)
			if (WritesPsym(Target))
			{
				LinkAction.ProducedItems.Add(SymbolMap);
			}
			else
			{
				// (a .psym of an earlier link with the setting on would stay beside this link's .wasm)
				LinkAction.DeleteItems.Add(FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath.ChangeExtension(".wasm.psym")));
			}
			if (Target.bWriteSizeReport)
			{
				// <Target>.wasm-ld.map (not .wasm.map, emscripten's source-map name), a produced item so it is never stale
				LinkAction.ProducedItems.Add(FileItem.GetItemByFileReference(GetSizeReportMapFile(LinkEnvironment)));
			}
			FileReference DebugWasm = LinkEnvironment.OutputFilePath.ChangeExtension(".wasm.debug.wasm");
			if (Target.WasmPlatform.bSeparateDwarf || bPsymLines)
			{
				LinkAction.ProducedItems.Add(FileItem.GetItemByFileReference(DebugWasm));
			}
			else
			{
				// One an earlier link wrote would be staged with this link's .wasm (and its .psym refused)
				LinkAction.DeleteItems.Add(FileItem.GetItemByFileReference(DebugWasm));
			}
			LinkAction.StatusDescription = OutputFile.Location.GetFileName();
			// An outdated link's outputs are deleted before the build runs (as CreateArchive and MacToolChain do): a relink that only
			// the command version records (the ports' file lists, the emsdk version) is recorded in the action history before the link
			// runs, so a failed link must leave no outputs to be found up to date on the next build
			LinkAction.DeleteItems.UnionWith(LinkAction.ProducedItems);

			List<string> ResponseLines = [];
			ResponseLines.AddRange(GetEmscriptenLinkArguments(LinkEnvironment));
			ResponseLines.Add($"-o {QuoteForResponseFile(ToToolPath(OutputFile.AbsolutePath))}");

			foreach (FileItem InputFile in LinkEnvironment.InputFiles)
			{
				ResponseLines.Add(QuoteForResponseFile(ToToolPath(InputFile.AbsolutePath)));
				LinkAction.PrerequisiteItems.Add(InputFile);
			}

			foreach (DirectoryReference LibraryPath in LinkEnvironment.SystemLibraryPaths)
			{
				ResponseLines.Add($"-L{QuoteForResponseFile(ToToolPath(LibraryPath.FullName))}");
			}

			// Static libraries go in one group: module order is not dependency order
			ResponseLines.Add("-Wl,--start-group");
			foreach (FileReference Library in LinkEnvironment.Libraries)
			{
				ResponseLines.Add(QuoteForResponseFile(ToToolPath(Library.FullName)));
				LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(Library));
			}
			List<string> PassThrough = [];
			List<string> PortFingerprints = [];
			foreach (string SystemLibrary in LinkEnvironment.SystemLibraries.Distinct())
			{
				if (SystemLibrary.StartsWith("-", StringComparison.Ordinal))
				{
					// Emscripten settings and ports (-sUSE_ZLIB=1, --use-port=...)
					PassThrough.Add(QuotePassThrough(GetLoadablePortArgument(SystemLibrary, LinkWorkingDirectory)));
					// A module port and the files it hands em++ are link inputs: editing one relinks (em++ resolves a relative port
					// against the link's working directory)
					if (GetPortFile(SystemLibrary) is string PortFile)
					{
						FileReference PortFileReference = Path.IsPathRooted(PortFile) ? new FileReference(PortFile) : FileReference.Combine(LinkWorkingDirectory, PortFile);
						// A missing port fails here, before a makefile without its package is saved (em++ would fail the link anyway)
						if (!FileReference.Exists(PortFileReference))
						{
							throw new BuildException($"The Wasm link of {OutputFile.Location.GetFileName()} uses the port {PortFileReference} ({SystemLibrary}, a PublicSystemLibraries entry of one of its modules, such as WebGPU.Build.cs for emdawnwebgpu), which does not exist. Restore the port's folder, or fix the entry in that module's Build.cs.");
						}
						List<FileReference> PackageFiles = ListPortPackage(PortFileReference, Logger, out WatchedFolder? PackageFolder);
						// The makefile watches the package's folder: a file added to it, removed from it or renamed makes the
						// makefile again, so the package's file list and fingerprint below are made again
						if (PackageFolder != null)
						{
							Graph.AddWatchedFolder(PackageFolder);
						}
						// Which files the package holds is an input too (a port links its kit archive only if it exists): a file
						// removed from the list relinks once
						PortFingerprints.Add(GetPortPackageFingerprint(PortFileReference.Directory, PackageFiles));
						foreach (FileReference PackageFile in PackageFiles)
						{
							FileItem PackageItem = FileItem.GetItemByFileReference(PackageFile);
							LinkAction.PrerequisiteItems.Add(PackageItem);
							lock (PortPackageFilesLock)
							{
								PortPackageFiles.Add(PackageItem);
							}
						}
					}
				}
				else if (Path.IsPathRooted(SystemLibrary))
				{
					ResponseLines.Add(QuoteForResponseFile(ToToolPath(SystemLibrary)));
				}
				else if (SystemLibrary != "pthread" && SystemLibrary != "dl" && SystemLibrary != "rt" && SystemLibrary != "m")
				{
					ResponseLines.Add($"-l{SystemLibrary}");
				}
			}
			ResponseLines.Add("-Wl,--end-group");
			ResponseLines.AddRange(PassThrough.Distinct());

			if (!String.IsNullOrWhiteSpace(LinkEnvironment.AdditionalArguments))
			{
				ResponseLines.Add(LinkEnvironment.AdditionalArguments);
			}

			FileReference ResponseFileName = GetResponseFileName(LinkEnvironment, OutputFile);
			LinkAction.ResponseFileContents = [.. ResponseLines];
			FileItem ResponseFileItem = Graph.CreateIntermediateTextFile(ResponseFileName, LinkAction.ResponseFileContents);
			LinkAction.PrerequisiteItems.Add(ResponseFileItem);
			LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(WasmFsFetchLibrary));
			LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(WasmCrashLibrary));
			LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(UnsignedHeapOffsetsPort));
			if (PortFingerprints.Count > 0)
			{
				LinkAction.CommandVersion = $"{Info.ClangVersionString} ports {String.Join(',', PortFingerprints)}";
			}
			LinkAction.CommandArguments = $"@\"{ToToolPath(ResponseFileName.FullName)}\"";
			// The .psym's DWARF (bPsymLines): em++ through Build/Link/dwarf_post_link.py, which gives the shipped .wasm the code bytes
			// of the link without DWARF once em++ is done (see the script). Not with -WasmSeparateDwarf, whose .wasm keeps the debug
			// file's name for the browser's debugger and the code that DWARF describes
			if (bPsymLines && !Target.WasmPlatform.bSeparateDwarf)
			{
				// The name section stays when -WasmKeepNames asks for it, or when ExtraLinkArgs does (--profiling-funcs, --profiling, -g)
				bool bLinkKeepsNames = Target.WasmPlatform.bKeepNames
					|| System.Text.RegularExpressions.Regex.IsMatch(Target.WasmPlatform.ExtraLinkArgs ?? "", @"(^|\s)(--profiling-funcs|--profiling|-g[1-3]?)(\s|$)");
				FileReference WasmOpt = FileReference.Combine(WasmPlatformSDK.GetLlvmBinDir(), "wasm-opt" + ExeSuffix);
				LinkAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(DwarfPostLinkScript));
				LinkAction.CommandPath = GetLinkPython();
				LinkAction.CommandArguments = $"-I -B \"{DwarfPostLinkScript.FullName}\" --wasm \"{OutputFile.Location.ChangeExtension(".wasm").FullName}\" "
					+ $"--debug-wasm \"{DebugWasm.FullName}\" --wasm-opt \"{WasmOpt.FullName}\"{(bLinkKeepsNames ? " --keep-names" : "")} "
					+ $"-- \"{GetEmxx().FullName}\" {LinkAction.CommandArguments}";
			}

			return OutputFile;
		}

		/// <summary>
		/// em++ settings for the final link
		/// </summary>
		List<string> GetEmscriptenLinkArguments(LinkEnvironment LinkEnvironment)
		{
			ReadOnlyWasmTargetRules Rules = Target.WasmPlatform;
			bool bShipping = LinkEnvironment.Configuration == CppConfiguration.Shipping;
			List<string> Arguments = [];
			if (!Rules.bNoPthread)
			{
				Arguments.Add("-pthread");
				Arguments.Add("-sPROXY_TO_PTHREAD");
				Arguments.Add($"-sPTHREAD_POOL_SIZE={QuoteForResponseFile(Rules.PthreadPoolSize)}");
				Arguments.Add($"-sDEFAULT_PTHREAD_STACK_SIZE={Rules.DefaultPthreadStackKB}KB");
				// 1: the WebGPU executor runs on the main thread and logs through UE's output devices, whose locks it may find held by
				// another thread; with 0 Emscripten aborted those short waits
				Arguments.Add("-sALLOW_BLOCKING_ON_MAIN_THREAD=1");
			}
			Arguments.AddRange(
			[
				"-sALLOW_MEMORY_GROWTH=1",
				$"-sINITIAL_MEMORY={Rules.InitialMemoryMB}MB",
				$"-sMAXIMUM_MEMORY={Rules.MaximumMemoryMB}MB",
				$"-sSTACK_SIZE={Rules.StackSizeKB}KB",
				$"-sMALLOC={Rules.Malloc}",
				"-sABORTING_MALLOC=0",
				// Every unresolved symbol in one link (a sweep reads them all at once)
				"-Wl,--error-limit=0",
				// 2 GB heap addressing (emscripten's CAN_ADDRESS_2GB) for a link lowered to 32-bit memory whose maximum heap is over 2 GB;
				// the port decides from the link's final settings (Build/Link/unsigned_heap_offsets.port.py).
				$"--use-port={QuoteForResponseFile(ToToolPath(UnsignedHeapOffsetsPort.MakeRelativeTo(LinkWorkingDirectory)))}",
				"-sINCOMING_MODULE_JS_API=ENVIRONMENT,arguments,canvas,dynamicLibraries,elementPointerLock,instantiateWasm,locateFile,"
					+ "monitorRunDependencies,noExitRuntime,noInitialRun,onAbort,onExit,onRuntimeInitialized,postRun,preInit,preRun,"
					+ "print,printErr,setStatus,statusMessage,stderr,stdin,stdout,thisProgram,wasm,websocket,mainScriptUrlOrBlob,wasmMemory",
			]);
			if (Rules.bMinimalFileSystem)
			{
				Arguments.Add("-sFILESYSTEM=0");
				Arguments.Add("-sEXPORTED_RUNTIME_METHODS=['callMain','HEAPU8','HEAPU16','HEAPU32','HEAPF32','HEAP32','UTF8ToString','stringToUTF8','stringToNewUTF8']");
			}
			else
			{
				Arguments.Add("-sWASMFS=1");
				Arguments.Add("-sFORCE_FILESYSTEM=1");
				Arguments.Add("-sEXPORTED_RUNTIME_METHODS=['callMain','FS','UTF8ToString','stringToUTF8']");
				// WasmFS's fetch backend with the 1-2 MiB file read fix and one ranged GET instead of HEAD + GET
				Arguments.Add($"--js-library={QuoteForResponseFile(ToToolPath(WasmFsFetchLibrary.FullName))}");
			}
			if (!Rules.bNoPthread)
			{
				// $stringToNewUTF8: used by EM_JS helpers in Core (WasmStartup.cpp); $ueCrashStackHook: wasm_crash.js's Worker hook
				Arguments.Add("-sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$stringToNewUTF8,$ueCrashStackHook");
				// The crash report's pthread hook (Build/Link/wasm_crash.js, Docs/CrashReporting.md)
				Arguments.Add($"--js-library={QuoteForResponseFile(ToToolPath(WasmCrashLibrary.FullName))}");
			}
			else
			{
				Arguments.Add("-sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$stringToNewUTF8");
			}
			if (Rules.bNoLongjmp)
			{
				Arguments.Add("-sSUPPORT_LONGJMP=0");
			}
			if (Rules.bEvalCtors)
			{
				Arguments.Add("-sEVAL_CTORS");
			}
			if (Rules.bModernWasmISA)
			{
				Arguments.Add("-mextended-const");
				Arguments.Add("-mtail-call");
				Arguments.Add("-mmultivalue");
				if (Rules.bSimd128)
				{
					Arguments.Add("-mrelaxed-simd");
				}
			}
			if (Rules.bNodeSmoke)
			{
				Arguments.Add("-sENVIRONMENT=node,web,worker");
				Arguments.Add("-sEXIT_RUNTIME=1");
			}
			else
			{
				Arguments.Add("-sMODULARIZE=1");
				Arguments.Add("-sEXPORT_NAME=createUEModule");
				Arguments.Add("-sENVIRONMENT=web,worker");
				Arguments.Add(Rules.bNoPthread ? "-sEXIT_RUNTIME=0" : "-sEXIT_RUNTIME=1");
			}
			Arguments.Add("-m64");
			// Binaryen's memory64/table64 lowering; em++ applies -s settings after -m64, so this wins
			if (Rules.bLowerMemory64)
			{
				Arguments.Add("-sMEMORY64=2");
			}
			// -WasmLinkOpt= picks em++'s link level (Binaryen's wasm-opt passes, LTO's code
			// generation level); empty keeps -O3 for Shipping (and Test) and -O1 otherwise
			string LinkOpt = Rules.LinkOptimization;
			if (!String.IsNullOrEmpty(LinkOpt) && !(LinkOpt is "-O1" or "-O2" or "-O3" or "-Os" or "-Oz"))
			{
				throw new BuildException($"Wasm LinkOptimization must be -O1, -O2, -O3, -Os or -Oz (got '{LinkOpt}')");
			}
			// Only the Wasm LTO option adds -flto at link (a target's bAllowLTCG keeps the default link)
			if (!String.IsNullOrEmpty(Rules.LTO))
			{
				bool bFullLTO = String.Equals(Rules.LTO, "full", StringComparison.OrdinalIgnoreCase);
				Arguments.Add(bFullLTO ? "-flto" : "-flto=thin");
				if (Rules.bWholeProgramVTables)
				{
					Arguments.Add("-fwhole-program-vtables");
					if (bFullLTO)
					{
						Arguments.Add("-fvirtual-function-elimination");
					}
				}
			}
			// The symbol map (<Game>.js.symbols, function index to name) in every configuration: crash reports name their wasm frames
			// with it offline (Build/Tools/deploy/symbolize.py); a binary without a name section has no other names. UAT stages it
			// as a debug file, beside the stage, never in the download set
			Arguments.Add("--emit-symbol-map");
			if (bShipping)
			{
				Arguments.Add(String.IsNullOrEmpty(LinkOpt) ? "-O3" : LinkOpt);
				if (Rules.bAggressiveBinaryenSize)
				{
					Arguments.Add("-sASSERTIONS=0");
					Arguments.Add("-sSTACK_OVERFLOW_CHECK=0");
					Arguments.Add("-sBINARYEN_EXTRA_PASSES=--merge-similar-functions,--duplicate-function-elimination,--low-memory-unused,--strip-producers,--strip-target-features");
				}
				if (Rules.bClosureCompiler)
				{
					Arguments.Add("--closure");
					Arguments.Add("1");
				}
			}
			else
			{
				// -O1 skips most Binaryen work at link time (the code is already optimized per object)
				Arguments.Add(String.IsNullOrEmpty(LinkOpt) ? "-O1" : LinkOpt);
				Arguments.Add("-sASSERTIONS=1");
				// Opt-in: merge identical functions (Binaryen DFE). A large game's -O1 link can
				// pass the browser's 1,000,000-function limit
				if (Rules.bDuplicateFunctionElimination)
				{
					Arguments.Add("-sBINARYEN_EXTRA_PASSES=--duplicate-function-elimination");
				}
			}
			// BWriteSizeReport keeps the linker map next to the wasm for the trim skill's code attribution
			// (scripts/trim_code.py wasm <wasm> --map <wasm>.map --symbols <js>.symbols)
			if (Target.bWriteSizeReport)
			{
				// -Xlinker hands wasm-ld the next argument whole: em++ splits a -Wl, list at every ',', which a path may hold
				Arguments.Add("-Xlinker");
				Arguments.Add($"-Map={QuoteForResponseFile(ToToolPath(GetSizeReportMapFile(LinkEnvironment).FullName))}");
			}
			// DWARF to <Game>.wasm.debug.wasm: for a debugger (-WasmSeparateDwarf), and for the .psym's line tables (bPsymLines,
			// whose link then rewrites the shipped .wasm: LinkFiles)
			if (Rules.bSeparateDwarf || bPsymLines)
			{
				Arguments.Add("-gseparate-dwarf");
			}
			// UE 5.9: the name section, for symbolized stacks without a symbol map (traps, aborts)
			if (Rules.bKeepNames)
			{
				Arguments.Add("--profiling-funcs");
			}
			if (!String.IsNullOrWhiteSpace(Rules.ExtraLinkArgs))
			{
				Arguments.Add(Rules.ExtraLinkArgs);
			}
			return Arguments;
		}

		static FileReference GetSizeReportMapFile(LinkEnvironment LinkEnvironment)
		{
			return LinkEnvironment.OutputFilePath.ChangeExtension(".wasm-ld.map");
		}

		FileItem CreateArchive(LinkEnvironment LinkEnvironment, IActionGraphBuilder Graph)
		{
			Action ArchiveAction = Graph.CreateAction(ActionType.Link);
			ArchiveAction.WorkingDirectory = Unreal.EngineSourceDirectory;
			ArchiveAction.CommandPath = Info.Archiver;
			ArchiveAction.bProducesImportLibrary = true;
			ArchiveAction.bCanExecuteRemotely = false;

			FileItem OutputFile = FileItem.GetItemByFileReference(LinkEnvironment.OutputFilePath);
			ArchiveAction.ProducedItems.Add(OutputFile);
			ArchiveAction.CommandDescription = "Archive";
			ArchiveAction.StatusDescription = OutputFile.Location.GetFileName();

			List<string> InputFileNames = [];
			foreach (FileItem InputFile in LinkEnvironment.InputFiles)
			{
				// llvm-ar reads its response file with LLVM's GNU tokenizer on Linux and Mac and its Windows one on Windows; a
				// Windows path holds no '\' or '"' after ToToolPath, so both read this form back exactly
				InputFileNames.Add(QuoteForResponseFile(ToToolPath(InputFile.AbsolutePath)));
				ArchiveAction.PrerequisiteItems.Add(InputFile);
			}
			FileReference ResponsePath = GetResponseFileName(LinkEnvironment, OutputFile);
			ArchiveAction.ResponseFileContents = [.. InputFileNames];
			FileItem ResponseFileItem = Graph.CreateIntermediateTextFile(ResponsePath, ArchiveAction.ResponseFileContents);
			ArchiveAction.PrerequisiteItems.Add(ResponseFileItem);
			// llvm-ar does not truncate an existing archive with "r": the stale one would keep removed objects
			ArchiveAction.DeleteItems.Add(OutputFile);
			ArchiveAction.CommandArguments = $"rcs \"{ToToolPath(OutputFile.AbsolutePath)}\" @\"{ToToolPath(ResponsePath.FullName)}\"";
			return OutputFile;
		}
	}
}
