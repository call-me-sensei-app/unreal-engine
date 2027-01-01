// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.Json.Serialization;
using EpicGames.Core;
using EpicGames.UHT.Utils;
using UnrealBuildBase;

namespace EpicGames.UHT.Types
{
	/// <summary>
	/// Represents a UHT module
	/// </summary>
	public class UhtModule
	{
		private readonly List<UhtHeaderFile> _headers = [];
		private readonly SortedDictionary<string, UhtPackage> _packages = [];
		private readonly Lazy<UhtInputCache> _inputCache;

		/// <summary>
		/// The running session
		/// </summary>
		[JsonIgnore]
		public UhtSession Session { get; init; }

		/// <summary>
		/// UHT module from UBT (1 to 1 relationship)
		/// </summary>
		public UHTManifest.Module Module { get; init; }

		/// <summary>
		/// Index of the module in the manifest
		/// </summary>
		public int ModuleIndex { get; init; }

		/// <summary>
		/// Primary /Script/ package
		/// </summary>
		[JsonIgnore]
		public UhtPackage ScriptPackage { get; init; }

		/// <summary>
		/// Name of the module based on the script package name with out the "/Script/" prefix
		/// </summary>
		public string ShortName { get; init; }

		/// <summary>
		/// C++ API name for the module with a trailing space
		/// </summary>
		[JsonIgnore]
		public string Api { get; init; }

		/// <summary>
		/// C++ API non-attributed name for the module with a trailing space
		/// </summary>
		[JsonIgnore]
		public string NonAttributedApi { get; init; }

		/// <summary>
		/// Enumeration of all the packages in the module.
		/// </summary>
		public IEnumerable<UhtPackage> Packages
		{
			get
			{
				yield return ScriptPackage;
				lock (_packages)
				{
					foreach (KeyValuePair<string, UhtPackage> kvp in _packages)
					{
						yield return kvp.Value;
					}
				}
			}
		}

		/// <summary>
		/// Collection of headers owned by the module
		/// </summary>
		[JsonIgnore]
		public IReadOnlyList<UhtHeaderFile> Headers => _headers;

		/// <summary>
		/// True if the package is part of the engine
		/// </summary>
		[JsonIgnore]
		public bool IsPartOfEngine
		{
			get
			{
				switch (Module.ModuleType)
				{
					case UHTModuleType.Program:
						return Module.BaseDirectory.Replace('\\', '/').StartsWith(Unreal.EngineDirectory.FullName.Replace('\\', '/'), StringComparison.Ordinal);
					case UHTModuleType.EngineRuntime:
					case UHTModuleType.EngineUncooked:
					case UHTModuleType.EngineDeveloper:
					case UHTModuleType.EngineEditor:
					case UHTModuleType.EngineThirdParty:
						return true;
					case UHTModuleType.GameRuntime:
					case UHTModuleType.GameUncooked:
					case UHTModuleType.GameDeveloper:
					case UHTModuleType.GameEditor:
					case UHTModuleType.GameThirdParty:
						return false;
					default:
						throw new UhtIceException("Invalid module type");
				}
			}
		}

		/// <summary>
		/// True if the package is a plugin
		/// </summary>
		[JsonIgnore]
		public bool IsPlugin => Module.BaseDirectory.Replace('\\', '/').Contains("/Plugins/", StringComparison.Ordinal);

		/// <summary>
		/// If true, force-keeps Comment/ToolTip metadata for this module in shipping-editor builds
		/// </summary>
		[JsonIgnore]
		public bool ForcePreserveMetaDataInShippingEditor => Module.ForcePreserveMetaDataInShippingEditor;

		/// <summary>
		/// Create a new module from the given manifest module
		/// </summary>
		/// <param name="session">Running session</param>
		/// <param name="module">Source module from UBT</param>
		/// <param name="index">Index of the module in the manifest</param>
		public UhtModule(UhtSession session, UHTManifest.Module module, int index)
		{
			Session = session;
			Module = module;
			ModuleIndex = index;

			EPackageFlags packageFlags = EPackageFlags.ContainsScript | EPackageFlags.Compiling;

			switch (module.OverrideModuleType)
			{
				case EPackageOverrideType.None:
					switch (module.ModuleType)
					{
						case UHTModuleType.GameEditor:
						case UHTModuleType.EngineEditor:
							packageFlags |= EPackageFlags.EditorOnly;
							break;

						case UHTModuleType.GameDeveloper:
						case UHTModuleType.EngineDeveloper:
							packageFlags |= EPackageFlags.Developer;
							break;

						case UHTModuleType.GameUncooked:
						case UHTModuleType.EngineUncooked:
							packageFlags |= EPackageFlags.UncookedOnly;
							break;
					}
					break;

				case EPackageOverrideType.EditorOnly:
					packageFlags |= EPackageFlags.EditorOnly;
					break;

				case EPackageOverrideType.EngineDeveloper:
				case EPackageOverrideType.GameDeveloper:
					packageFlags |= EPackageFlags.Developer;
					break;

				case EPackageOverrideType.EngineUncookedOnly:
				case EPackageOverrideType.GameUncookedOnly:
					packageFlags |= EPackageFlags.UncookedOnly;
					break;
			}

			string packageName;
			int lastSlashIndex = Module.Name.LastIndexOf('/');
			if (lastSlashIndex == -1)
			{
				packageName = $"/Script/{Module.Name}";
				ShortName = Module.Name;
			}
			else
			{
				packageName = Module.Name;
				ShortName = packageName[(lastSlashIndex + 1)..];
			}

			Api = $"{ShortName.ToUpperInvariant()}_API ";
			NonAttributedApi = $"{ShortName.ToUpperInvariant()}_NON_ATTRIBUTED_API ";

			ScriptPackage = new(this, packageName, packageFlags);

			_inputCache = new(() => UhtInputCache.Read(this, Session.ConfigData.Span));
		}

		/// <summary>
		/// Prepare to parse all the headers in the module.  This creates all the UhtHeaderFiles and validates there
		/// are no conflicts.
		/// </summary>
		/// <param name="addHeaderFileAction">Action to invoke to register the headers with the session</param>
		public void PrepareHeaders(Action<UhtHeaderFile> addHeaderFileAction)
		{
			PrepareHeaders(Module.ClassesHeaders, UhtHeaderFileType.Classes, addHeaderFileAction);
			PrepareHeaders(Module.PublicHeaders, UhtHeaderFileType.Public, addHeaderFileAction);
			PrepareHeaders(Module.InternalHeaders, UhtHeaderFileType.Internal, addHeaderFileAction);
			PrepareHeaders(Module.PrivateHeaders, UhtHeaderFileType.Private, addHeaderFileAction);
		}

		/// <summary>
		/// Create a new package with the given name.  Will return an existing instance if it already exists
		/// </summary>
		/// <param name="packageName">Name of the package</param>
		/// <param name="packageFlags">Flags to set if the package is created</param>
		/// <returns>Package</returns>
		public UhtPackage CreatePackage(string packageName, EPackageFlags packageFlags = EPackageFlags.None)
		{
			if (packageName == ScriptPackage.SourceName)
			{
				return ScriptPackage;
			}
			lock (_packages)
			{
				if (_packages.TryGetValue(packageName, out UhtPackage? package))
				{
					return package;
				}
				package = new(this, packageName, packageFlags);
				_packages.Add(packageName, package);
				return package;
			}
		}

		/// <summary>
		/// Get the /Script/ package of another module, to add types to it. It has no flags: the owning module's construction
		/// alone sets the package's kind, so a module of another kind that may share it never changes the owner's flags.
		/// </summary>
		/// <param name="moduleName">Short name of the module whose package it is, or its /Script/ path</param>
		/// <returns>The shared package, or this module's own package when the name is this module's</returns>
		public UhtPackage GetSharedScriptPackage(string moduleName)
		{
			const string ScriptPrefix = "/Script/";
			string packageName = moduleName.StartsWith(ScriptPrefix, StringComparison.Ordinal) ? moduleName : $"{ScriptPrefix}{moduleName}";
			// Package names are case-insensitive at runtime, so a name that differs only in case is the same package
			if (String.Equals(packageName, ScriptPackage.SourceName, StringComparison.OrdinalIgnoreCase))
			{
				return ScriptPackage;
			}
			lock (_packages)
			{
				if (_packages.TryGetValue(packageName, out UhtPackage? cachedPackage))
				{
					return cachedPackage;
				}
			}
			// Once per shared package of the module (per spelling of its name), so the scan for the owner costs nothing
			// next to parsing
			UhtModule? owner = Session.Modules.FirstOrDefault(m => String.Equals(m.ScriptPackage.SourceName, packageName, StringComparison.OrdinalIgnoreCase));
			if (owner != null)
			{
				packageName = owner.ScriptPackage.SourceName;
			}
			lock (_packages)
			{
				if (_packages.TryGetValue(packageName, out UhtPackage? package))
				{
					return package;
				}
				package = new(this, packageName, EPackageFlags.None) { IsSharedScriptPackage = true, OwnerPackageFlags = owner?.ScriptPackage.PackageFlags };
				_packages.Add(packageName, package);
				return package;
			}
		}

		/// <summary>
		/// The package keeps the owner's flags, which tell the cooker and loader whether its types exist in a cooked game,
		/// so a module may only add types to the package of a module of the same kind. The one exception is a developer
		/// module adding types to a runtime module's package (IsDeveloperShareOfRuntimePackage).
		/// </summary>
		/// <param name="package">A package from GetSharedScriptPackage</param>
		/// <returns>The error when the kinds differ, otherwise null</returns>
		public string? GetSharedScriptPackageKindError(UhtPackage package)
		{
			if (package.OwnerPackageFlags is EPackageFlags ownerFlags && (ownerFlags & PackageKindFlags) != (ScriptPackage.PackageFlags & PackageKindFlags) &&
				!IsDeveloperShareOfRuntimePackage(package))
			{
				return $"ScriptPackage={package.SourceName} needs module {ShortName} to be of the same kind as module {package.SourceName["/Script/".Length..]} (editor, developer, uncooked or runtime), or a developer module sharing a runtime module's package";
			}
			return null;
		}

		/// <summary>
		/// True when a developer module adds types to the package of a runtime module. A cooked game has the package but never
		/// the types, so UHT requires each class to be optional (cooked only into optional data, which a game doesn't load), and
		/// each struct and enum to be used only by such classes or by editor-only properties.
		/// </summary>
		/// <param name="package">A package from GetSharedScriptPackage</param>
		/// <returns>True for a developer module's share of a runtime module's package</returns>
		public static bool IsDeveloperShareOfRuntimePackage(UhtPackage package)
		{
			return package.IsSharedScriptPackage && package.OwnerPackageFlags is EPackageFlags ownerFlags && (ownerFlags & PackageKindFlags) == EPackageFlags.None &&
				(package.Module.ScriptPackage.PackageFlags & PackageKindFlags) == EPackageFlags.Developer;
		}

		private const EPackageFlags PackageKindFlags = EPackageFlags.EditorOnly | EPackageFlags.Developer | EPackageFlags.UncookedOnly;

		/// <summary>
		/// Try to fetch a cached version of the file from the input cache
		/// </summary>
		/// <param name="fileName"></param>
		/// <param name="entry"></param>
		/// <returns></returns>
		public bool TryGetCachedInput(string fileName, out UhtInputCacheEntry entry)
		{
			if (!Session.EnableInputCacheRead)
			{
				entry = new();
				return false;
			}

			return _inputCache.Value.TryGetFile(fileName, out entry);
		}

		/// <summary>
		/// Given a collection of headers, create the UhtHeaders
		/// </summary>
		/// <param name="headerFiles">Collection of header names</param>
		/// <param name="headerFileType">Type of the headers</param>
		/// <param name="addHeaderFileAction">Action to take to notify the caller of the header being created</param>
		private void PrepareHeaders(IEnumerable<string> headerFiles, UhtHeaderFileType headerFileType, Action<UhtHeaderFile> addHeaderFileAction)
		{
			string typeDirectory = headerFileType.ToString() + '/';
			string normalizedModuleBaseFullFilePath = GetNormalizedFullFilePath(Module.BaseDirectory);
			foreach (string headerFilePath in headerFiles)
			{

				// Make sure this isn't a duplicate
				string normalizedFullFilePath = GetNormalizedFullFilePath(headerFilePath);
				string fileName = Path.GetFileName(normalizedFullFilePath);
				UhtHeaderFile? existingHeaderFile = Session.FindHeaderFile(fileName);
				if (existingHeaderFile != null)
				{
					string normalizedExistingFullFilePath = GetNormalizedFullFilePath(existingHeaderFile.FilePath);
					if (!String.Equals(normalizedFullFilePath, normalizedExistingFullFilePath, StringComparison.OrdinalIgnoreCase))
					{
						IUhtMessageSite site = (IUhtMessageSite?)Session.ManifestFile ?? Session;
						site.LogError($"Two headers with the same name is not allowed. '{headerFilePath}' conflicts with '{existingHeaderFile.FilePath}'");
						continue;
					}
				}

				// Create the header file and add to the collections
				UhtHeaderFile headerFile = new(this, headerFilePath);
				headerFile.HeaderFileType = headerFileType;
				addHeaderFileAction(headerFile);
				_headers.Add(headerFile);

				// Save metadata for the class path, both for it's include path and relative to the module base directory
				if (normalizedFullFilePath.StartsWith(normalizedModuleBaseFullFilePath, true, null))
				{
					int stripLength = normalizedModuleBaseFullFilePath.Length;
					if (stripLength < normalizedFullFilePath.Length && normalizedFullFilePath[stripLength] == '/')
					{
						++stripLength;
					}

					headerFile.ModuleRelativeFilePath = normalizedFullFilePath[stripLength..];

					if (normalizedFullFilePath[stripLength..].StartsWith(typeDirectory, true, null))
					{
						stripLength += typeDirectory.Length;
					}

					headerFile.IncludeFilePath = normalizedFullFilePath[stripLength..];
				}
			}
		}

		/// <summary>
		/// Return the normalized path converted to a full path if possible. 
		/// Code should NOT depend on a full path being returned.
		/// 
		/// In general, it is assumed that during normal UHT, all paths are already full paths.
		/// Only the test harness deals in relative paths.
		/// </summary>
		/// <param name="filePath">Path to normalize</param>
		/// <returns>Normalized path possibly converted to a full path.</returns>
		private string GetNormalizedFullFilePath(string filePath)
		{
			return Session.FileManager!.GetFullFilePath(filePath).Replace('\\', '/');
		}
	}
}
