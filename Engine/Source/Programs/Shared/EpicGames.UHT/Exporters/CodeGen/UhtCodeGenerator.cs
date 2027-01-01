// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using EpicGames.Core;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging;

namespace EpicGames.UHT.Exporters.CodeGen
{
	[UnrealHeaderTool]
	sealed class UhtCodeGenerator : IUhtSingletonNameProvider
	{
		[UhtExporter(Name = "CodeGen", Description = "Standard UnrealEngine code generation", Options = UhtExporterOptions.Default,
			CppFilters = new string[] { "*.generated.cpp", "*.generated.*.cpp", "*.gen.cpp", "*.gen.*.cpp" },
			HeaderFilters = new string[] { "*.generated.h" })]
		public static void CodeGenerator(IUhtExportFactory factory)
		{
			UhtCodeGenerator generator = new(factory);
			generator.Generate();
		}

		public struct PackageInfo
		{
			public string StrippedName { get; set; }
		}
		public PackageInfo[] PackageInfos { get; internal set; }

		public struct HeaderInfo
		{
			public Task? Task { get; set; }
			public string IncludePath { get; set; }
			public string FileId { get; set; }
			public IoHash BodyHash { get; set; }
			public UhtHeaders Headers { get; set; }
		}
		public HeaderInfo[] HeaderInfos { get; internal set; }

		public struct ObjectInfo
		{
			// e.g. Z_Construct_UClass_UObject
			public string RegisteredSingletonName { get; set; }
			// e.g. COREUOBJECT_API* UClass* Z_Construct_UClass_UObject(ETypeConstructPhase);
			public string RegisteredExternalDecl { get; set; }
			// Fully qualified name of variable containing const-initialized object 
			// e.g. Z_ConstInit_UClass_UObject
			public string ConstInitSingletonName { get; set; }
			// Full declaration to import variable containing const-initialized object
			// e.g. extern UE_CONSTINIT_UOBJECT_DECL UClass Z_ConstInit_UClass_UObject
			// Note lack of API macro 
			public string ConstInitExternalDecl { get; set; }
			// Name of statics struct in generated cpp containing construction parameters
			// e.g. Z_Construct_UClass_UObject_Statics
			public string StaticsName { get; set; }
			public UhtProperty? FastArrayProperty { get; set; }
			public IoHash Hash { get; set; }
		}
		public ObjectInfo[] ObjectInfos { get; internal set; }

		public struct ModuleInfo
		{
			public IReadOnlyDictionary<UhtModule, int> ReferencedModules { get; set; }
			public IReadOnlyDictionary<UhtObject, int> LinkableObjects { get; set; }
		}
		public ModuleInfo[] ModuleInfos { get; internal set; }

		public readonly IUhtExportFactory Factory;
		public UhtSession Session => Factory.Session;

		/// <summary>
		/// UCLASS, USTRUCT and UENUM source names that get no compiled-in registration: the target's list
		/// (UHTTargetSettings.TypeDenyListFile) less the types registered reflection data reaches (UhtTypeDenyListResolver), or null
		/// </summary>
		public IReadOnlySet<string>? TypeDenyList { get; }

		/// <summary>
		/// Function names that keep their reflection data besides events, RPCs, exec, delegate and Verse functions
		/// (UHTTargetSettings.FunctionKeepListFile), or null when every function keeps it
		/// </summary>
		public IReadOnlySet<string>? FunctionKeepList { get; }

		public UhtScriptStruct? FastArraySerializer { get; set; } = null;

		private UhtCodeGenerator(IUhtExportFactory factory)
		{
			Factory = factory;
			HeaderInfos = new HeaderInfo[Factory.Session.HeaderFileTypeCount];
			for (int index = 0; index < Factory.Session.HeaderFileTypeCount; index++)
			{
				HeaderInfos[index].Headers = new();
			}
			ObjectInfos = new ObjectInfo[Factory.Session.ObjectTypeCount];
			PackageInfos = new PackageInfo[Factory.Session.PackageTypeCount];
			ModuleInfos = new ModuleInfo[Factory.Session.Manifest!.Modules.Count];
			FunctionKeepList = ReadNameList(Factory, Factory.Session.TargetSettings?.FunctionKeepListFile);
			TypeDenyList = ResolveTypeDenyList(BuildCombinedTypeDenyList(Factory));
		}

		private HashSet<string>? BuildCombinedTypeDenyList(IUhtExportFactory factory)
		{
			HashSet<string>? denyList = ReadNameList(factory, factory.Session.TargetSettings?.TypeDenyListFile);
			string? deniedModulesRaw = factory.Session.TargetSettings?.DeniedModules;
			if (!String.IsNullOrEmpty(deniedModulesRaw))
			{
				HashSet<string> deniedModules = new(deniedModulesRaw.Split(';', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries), StringComparer.OrdinalIgnoreCase);
				if (deniedModules.Count > 0)
				{
					denyList ??= new HashSet<string>(StringComparer.Ordinal);
					if (deniedModules.Contains("ChaosVDRuntime"))
					{
						// FSerializedSolverScene (Chaos private struct) exists solely to hold ChaosVDRuntime data wrappers;
						// adding it lets UhtTypeDenyListResolver prune the unreferenced ChaosVDRuntime struct graph too.
						denyList.Add("FSerializedSolverScene");
					}
					foreach (UhtHeaderFile headerFile in factory.Session.HeaderFiles)
					{
						if (deniedModules.Contains(headerFile.Module.Module.Name))
						{
							foreach (UhtField field in headerFile.References.ExportTypes.Concat(headerFile.References.Singletons))
							{
								if (UhtTypeDenyListResolver.IsDeniableType(field))
								{
									denyList.Add(field.SourceName);
								}
							}
						}
					}
				}
			}
			HashSet<string>? preserveList = ReadNameList(factory, factory.Session.TargetSettings?.TypePreserveListFile);
			if (denyList != null && preserveList != null && preserveList.Count > 0)
			{
				denyList.ExceptWith(preserveList);
			}
			return denyList;
		}

		/// <summary>
		/// Whether a class function keeps its reflection data (its UFunction, parameter properties and native function table
		/// entry). With the target's keep list (UHTTargetSettings.FunctionKeepListFile), a native function that is not an event,
		/// RPC, exec, delegate or Verse function and is not in the list has none, because nothing can call it through reflection
		/// in that target.
		/// </summary>
		/// <param name="function">The class function</param>
		/// <returns>True when the function keeps its reflection data</returns>
		public bool KeepsReflectionData(UhtFunction function)
		{
			if (FunctionKeepList == null || !function.FunctionFlags.HasAnyFlags(EFunctionFlags.Native))
			{
				return true;
			}
			if (function.FunctionFlags.HasAnyFlags(EFunctionFlags.Event | EFunctionFlags.BlueprintEvent | EFunctionFlags.Net | EFunctionFlags.NetResponse | EFunctionFlags.Exec | EFunctionFlags.Delegate) || function.IsVerseField)
			{
				return true;
			}
			return FunctionKeepList.Contains(function.EngineName);
		}

		/// <summary>
		/// The target's deny list less every listed type that registered code still reaches (UhtTypeDenyListResolver, which states
		/// the rules). Each kept type is logged with the field that keeps it, so the list can be corrected.
		/// </summary>
		/// <param name="denyList">The names read from the target's list, or null when it names none</param>
		/// <returns>The names that get no registration, or null when the target names no list</returns>
		private HashSet<string>? ResolveTypeDenyList(HashSet<string>? denyList)
		{
			if (denyList == null || denyList.Count == 0)
			{
				return denyList;
			}
			UhtTypeDenyListResolution resolution = UhtTypeDenyListResolver.Resolve(Session, denyList, KeepsReflectionData);
			if (resolution.Kept.Count > 0)
			{
				foreach ((string type, string field) in resolution.Kept)
				{
					Session.Logger.LogInformation("UHT type deny list: {Type} stays registered because {Field} references it", type, field);
				}
				Session.Logger.LogInformation("UHT type deny list: {Kept} of {Denied} listed types stay registered (referenced by registered types)", resolution.Kept.Count, denyList.Count);
			}
			return new HashSet<string>(resolution.Denied, StringComparer.Ordinal);
		}

		/// <summary>
		/// Reads one of the target's name lists (one name per line, '#' starts a comment) and records it as an external
		/// dependency, so that UnrealBuildTool runs UHT again when it changes. Null when the target names no file.
		/// </summary>
		private static HashSet<string>? ReadNameList(IUhtExportFactory factory, string? filePath)
		{
			if (String.IsNullOrEmpty(filePath))
			{
				return null;
			}
			if (!File.Exists(filePath))
			{
				throw new UhtException($"The target's name list '{filePath}' does not exist");
			}
			factory.AddExternalDependency(filePath);
			HashSet<string> names = new(StringComparer.Ordinal);
			foreach (string line in File.ReadAllLines(filePath))
			{
				int comment = line.IndexOf('#', StringComparison.Ordinal);
				string name = (comment >= 0 ? line[..comment] : line).Trim();
				if (name.Length > 0)
				{
					names.Add(name);
				}
			}
			return names;
		}

		private void Generate()
		{
			List<Task?> prereqs = [];

			FastArraySerializer = Session.FindType(null, UhtFindOptions.SourceName | UhtFindOptions.ScriptStruct, "FFastArraySerializer") as UhtScriptStruct;

			// Perform some startup initialization to compute things we need over and over again

			if (Session.GoWide)
			{
				Parallel.ForEach(Factory.Session.Modules, module =>
				{
					InitModuleInfo(module);
				});
			}
			else
			{
				foreach (UhtModule module in Factory.Session.Modules)
				{
					InitModuleInfo(module);
				}
			}

			// Generate the files for the header files
			foreach (UhtHeaderFile headerFile in Session.SortedHeaderFiles)
			{
				if (headerFile.ShouldExport)
				{
					prereqs.Clear();
					foreach (UhtHeaderFile referenced in headerFile.ReferencedHeadersNoLock)
					{
						if (headerFile != referenced)
						{
							prereqs.Add(HeaderInfos[referenced.HeaderFileTypeIndex].Task);
						}
					}

					HeaderInfos[headerFile.HeaderFileTypeIndex].Task = Factory.CreateTask(prereqs,
						factory =>
						{
							new UhtHeaderCodeGeneratorHFile(this, headerFile).Generate(factory);
							new UhtHeaderCodeGeneratorCppFile(this, headerFile).Generate(factory);
						});
				}
				else
				{
					// Still needs to write cpp file since UBT expects it to exist (there are very few of these)
					HeaderInfos[headerFile.HeaderFileTypeIndex].Task = Factory.CreateTask(prereqs,
						factory =>
						{
							new UhtHeaderCodeGeneratorHFile(this, headerFile).Generate(factory);
							new UhtHeaderCodeGeneratorCppFile(this, headerFile).Generate(factory);
						});
				}
			}

			// Generate the files for the modules
			List<Task?> generatedModules = new(Session.Modules.Count);
			foreach (UhtModule module in Session.Modules)
			{
				prereqs.Clear();
				foreach (UhtHeaderFile headerFile in module.Headers)
				{
					prereqs.Add(HeaderInfos[headerFile.HeaderFileTypeIndex].Task);
				}

				generatedModules.Add(Factory.CreateTask(prereqs,
					factory =>
					{
						List<UhtHeaderFile> moduleSortedHeaders = GetSortedHeaderFiles(module);
						new UhtPackageCodeGeneratorHFile(this, module).Generate(factory, moduleSortedHeaders);
						new UhtPackageCodeGeneratorCppFile(this, module).Generate(factory, moduleSortedHeaders);
					}));
			}

			// Wait for all the packages to complete
			List<Task> moduleTasks = new(generatedModules.Count);
			foreach (Task? output in generatedModules)
			{
				if (output != null)
				{
					moduleTasks.Add(output);
				}
			}
			Task.WaitAll([.. moduleTasks]);
		}

		#region Utility functions
		/// <summary>
		/// Return the singleton name for an object
		/// </summary>
		/// <param name="obj">The type or package in question.</param>
		/// <param name="type">Type of declaration to get</param>
		/// <returns>Singleton name or "nullptr" if Object is null</returns>
		public string GetSingletonName(UhtObject? obj, UhtSingletonType type)
		{
			if (obj == null)
			{
				return "nullptr";
			}
			switch (type)
			{
				case UhtSingletonType.Statics:
					return ObjectInfos[obj.ObjectTypeIndex].StaticsName;
				case UhtSingletonType.Registered:
				case UhtSingletonType.Unregistered:
					return ObjectInfos[obj.ObjectTypeIndex].RegisteredSingletonName;
				case UhtSingletonType.ConstInit:
					return ObjectInfos[obj.ObjectTypeIndex].ConstInitSingletonName;
			}
			throw new UhtIceException($"Invalid UhtSingletonType value {type}");
		}

		/// <summary>
		/// Return the external declaration for an object
		/// </summary>
		/// <param name="obj">The object in question.</param>
		/// <param name="type">Type of declaration to get</param>
		/// <returns>External declaration</returns>
		public string GetExternalDecl(UhtObject obj, UhtSingletonType type)
		{
			return GetExternalDecl(obj.ObjectTypeIndex, type);
		}

		/// <summary>
		/// Return the external declaration for an object
		/// </summary>
		/// <param name="objectIndex">The object in question.</param>
		/// <param name="type">Type of declaration to get</param>
		/// <returns>External declaration</returns>
		public string GetExternalDecl(int objectIndex, UhtSingletonType type)
		{
			switch (type)
			{
				case UhtSingletonType.Registered:
				case UhtSingletonType.Unregistered:
					return ObjectInfos[objectIndex].RegisteredExternalDecl;
				case UhtSingletonType.ConstInit:
					return ObjectInfos[objectIndex].ConstInitExternalDecl;
				case UhtSingletonType.Statics:
					throw new UhtIceException($"Statics struct for {ObjectInfos[objectIndex].StaticsName} cannot be imported across translation units");
			}
			throw new UhtIceException($"Invalid UhtSingletonType value {type}");
		}
		#endregion

		#region Information initialization
		private void InitModuleInfo(UhtModule module)
		{
			StringBuilder builder = new();

			ref ModuleInfo moduleInfo = ref ModuleInfos[module.ModuleIndex];
			moduleInfo.ReferencedModules = module.Headers.SelectMany(h => h.References.Modules)
				.Distinct()
				.OrderBy(m => m.ShortName)
				.Select((module, index) => (module, index))
				.ToDictionary();

			// Top-level objects, excluding those with alternate objects (native interface objects)
			moduleInfo.LinkableObjects = module.Packages.SelectMany(p => p.Children.OfType<UhtObject>().Where(o => o.EngineType != UhtEngineType.NativeInterface && o is not UhtPartial))
				// Objects whose outer is not a package but which need to be registered
				.Concat(module.Headers.SelectMany(h => h.References.Singletons).Where(o => o.Package != o.Outer))
				.OrderBy(o => (o.LinkOrder, o.SourceName, o.Outer!.SourceName))
				.Select((obj, index) => (obj, index))
				.ToDictionary();

			foreach (UhtPackage package in module.Packages)
			{
				InitPackageInfo(builder, package);
			}
			foreach (UhtHeaderFile headerFile in module.Headers)
			{
				InitHeaderInfo(builder, headerFile);
			}
		}

		private void InitPackageInfo(StringBuilder builder, UhtPackage package)
		{
			ref PackageInfo packageInfo = ref PackageInfos[package.PackageTypeIndex];
			string strippedName = package.SourceName.Replace('/', '_');
			// The owning module defines symbols with the plain name, so a module sharing the package adds its own name
			packageInfo.StrippedName = package.IsSharedScriptPackage ? $"{strippedName}__{package.Module.ShortName}" : strippedName;

			// Construct the names used commonly during export
			ref ObjectInfo objectInfo = ref ObjectInfos[package.ObjectTypeIndex];
			builder.Clear();
			builder.Append("Z_Construct_UPackage_");
			builder.Append(packageInfo.StrippedName);
			objectInfo.RegisteredSingletonName = builder.ToString();
			objectInfo.StaticsName = $"{objectInfo.RegisteredSingletonName}_Statics";
			objectInfo.RegisteredExternalDecl = $"\tUPackage* {objectInfo.RegisteredSingletonName}(ETypeConstructPhase);\r\n";
			objectInfo.ConstInitSingletonName = $"Z_ConstInit_UPackage_{packageInfo.StrippedName}";
			objectInfo.ConstInitExternalDecl = $"\textern UE_CONSTINIT_UOBJECT_DECL UPackage {objectInfo.ConstInitSingletonName};\r\n";
		}

		private void InitHeaderInfo(StringBuilder builder, UhtHeaderFile headerFile)
		{
			ref HeaderInfo headerInfo = ref HeaderInfos[headerFile.HeaderFileTypeIndex];

			// Find the shortest matching relative path
			headerInfo.IncludePath = Factory.GetModuleShortestIncludePath(headerFile.Module, headerFile.FilePath);

			// Convert the file path to a C identifier
			string filePath = headerFile.FilePath;
			bool isRelative = !Path.IsPathRooted(filePath);
			if (!isRelative && Session.EngineDirectory != null)
			{
				string? directory = Path.GetDirectoryName(Session.EngineDirectory);
				if (!String.IsNullOrEmpty(directory))
				{
					filePath = Path.GetRelativePath(directory, filePath);
					isRelative = !Path.IsPathRooted(filePath);
				}
			}
			if (!isRelative && Session.ProjectDirectory != null)
			{
				string? directory = Path.GetDirectoryName(Session.ProjectDirectory);
				if (!String.IsNullOrEmpty(directory))
				{
					filePath = Path.GetRelativePath(directory, filePath);
					isRelative = !Path.IsPathRooted(filePath);
				}
			}
			filePath = filePath.Replace('\\', '/');
			if (isRelative)
			{
				while (filePath.StartsWith("../", StringComparison.Ordinal))
				{
					filePath = filePath[3..];
				}
			}

			char[] outFilePath = new char[filePath.Length + 4];
			outFilePath[0] = 'F';
			outFilePath[1] = 'I';
			outFilePath[2] = 'D';
			outFilePath[3] = '_';
			for (int index = 0; index < filePath.Length; ++index)
			{
				outFilePath[index + 4] = UhtFCString.IsAlnum(filePath[index]) ? filePath[index] : '_';
			}
			headerInfo.FileId = new string(outFilePath);

			foreach (UhtType exportedType in headerFile.References.ExportTypes)
			{
				exportedType.CollectHeaders(headerInfo.Headers, UhtPropertyHeaderMode.None);
			}

			foreach (UhtType headerFileChild in headerFile.Children)
			{
				if (headerFileChild is UhtObject obj)
				{
					UhtPackage? package = obj.Outer as UhtPackage;
					if (package == null)
					{
						throw new UhtIceException("Expected type defined in a header to have a package outer");
					}
					InitObjectInfo(builder, package, ref headerInfo, obj);
				}
			}
		}

		private void InitObjectInfo(StringBuilder builder, UhtPackage package, ref HeaderInfo headerInfo, UhtObject obj)
		{
			ref ObjectInfo objectInfo = ref ObjectInfos[obj.ObjectTypeIndex];

			builder.Clear();

			// Construct the names used commonly during export
			builder.Append("Z_Construct_U").Append(obj.EngineClassName).AppendOuterNames(obj);

			string api = obj.Module.Api;
			if (obj is UhtScriptStruct scriptStructObj)
			{
				// Check to see if we are a FastArraySerializer and should try to deduce the FastArraySerializerItemType
				// To fulfill that requirement the struct should be derived from FFastArraySerializer and have a single replicated TArrayProperty
				if (scriptStructObj.IsChildOf(FastArraySerializer))
				{
					// If Super is a valid fastarray we mark this struct as a FastArrayProperty as well
					if (scriptStructObj.Super != null && ObjectInfos[scriptStructObj.Super.ObjectTypeIndex].FastArrayProperty != null)
					{
						objectInfo.FastArrayProperty = ObjectInfos[scriptStructObj.Super.ObjectTypeIndex].FastArrayProperty;
					}

					// A valid fastarray cannot have any additional replicated properties.
					foreach (UhtType child in scriptStructObj.Children)
					{
						if (child is UhtProperty property)
						{
							if (!property.PropertyFlags.HasAnyFlags(EPropertyFlags.RepSkip) && property is UhtArrayProperty)
							{
								if (objectInfo.FastArrayProperty != null)
								{
									objectInfo.FastArrayProperty = null;
									break;
								}
								objectInfo.FastArrayProperty = property;
							}
						}
					}
					if (objectInfo.FastArrayProperty != null)
					{
						headerInfo.Headers.FastArray = true;
					}
				}
			}

			objectInfo.RegisteredSingletonName = builder.ToString();
			objectInfo.StaticsName = $"{objectInfo.RegisteredSingletonName}_Statics";
			objectInfo.RegisteredExternalDecl = $"\t{api}U{obj.EngineLinkClassName}* {objectInfo.RegisteredSingletonName}(ETypeConstructPhase);\r\n";
			if (obj is UhtPartial)
			{
				objectInfo.ConstInitSingletonName = $"{objectInfo.RegisteredSingletonName}_PartialParams";
				objectInfo.ConstInitExternalDecl = $"\textern UE_CONSTINIT_UOBJECT_DECL UE::CoreUObject::Private::FPartialClass {objectInfo.ConstInitSingletonName};\r\n";
			}
			else
			{
				objectInfo.ConstInitSingletonName = objectInfo.RegisteredSingletonName.Replace("Z_Construct_", "Z_ConstInit_", StringComparison.InvariantCultureIgnoreCase);
				objectInfo.ConstInitExternalDecl = $"\textern UE_CONSTINIT_UOBJECT_DECL TNoDestroy<U{obj.EngineClassName}> {objectInfo.ConstInitSingletonName};\r\n";
			}

			// Init the children
			foreach (UhtType child in obj.Children)
			{
				if (child is UhtObject childObject)
				{
					InitObjectInfo(builder, package, ref headerInfo, childObject);
				}
			}
		}
		#endregion

		#region Utility functions
		/// <summary>
		/// Return a module's sorted header file list of all header files that or referenced or have declarations.
		/// </summary>
		/// <param name="module">The module in question</param>
		/// <returns>Sorted list of the header files</returns>
		private static List<UhtHeaderFile> GetSortedHeaderFiles(UhtModule module)
		{
			List<UhtHeaderFile> sortedHeaders = new(module.Headers.Count);
			foreach (UhtHeaderFile headerFile in module.Headers)
			{
				if (headerFile.ShouldExport)
				{
					sortedHeaders.Add(headerFile);
				}
			}
			sortedHeaders.Sort((lhs, rhs) => { return StringComparerUE.OrdinalIgnoreCase.Compare(lhs.FilePath, rhs.FilePath); });
			return sortedHeaders;
		}
		#endregion
	}
}
