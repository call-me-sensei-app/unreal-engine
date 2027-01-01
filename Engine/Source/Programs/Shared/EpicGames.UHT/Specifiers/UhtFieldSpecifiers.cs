// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Linq;
using EpicGames.Core;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;

namespace EpicGames.UHT.Parsers
{

	/// <summary>
	/// Collection of UENUM specifiers
	/// </summary>
	[UnrealHeaderTool]
	[SuppressMessage("CodeQuality", "IDE0051:Remove unused private members", Justification = "Attribute accessed method")]
	public static class UhtFieldSpecifiers
	{
		private static bool VerseCommonFieldKeys(UhtField fieldObj, StringView key, StringView value)
		{
			if (key.Equals("name", StringComparison.OrdinalIgnoreCase))
			{
				fieldObj.VerseName = value.ToString();
				return true;
			}
			else if (key.Equals("module", StringComparison.OrdinalIgnoreCase))
			{
				fieldObj.VerseModule = value.ToString();
				return true;
			}
			else if (key.Equals("noalias", StringComparison.OrdinalIgnoreCase))
			{
				fieldObj.FieldExportFlags |= UhtFieldExportFlags.NoVerseAlias;
				return true;
			}
			return false;
		}

		private static void VerseCommonSpecifier(UhtField fieldObj, string what, List<KeyValuePair<StringView, StringView>> values, Func<StringView, StringView, bool> keyAndValueFunc)
		{
			// Extract all the elements of the meta data
			foreach (KeyValuePair<StringView, StringView> kvp in values)
			{
				if (!keyAndValueFunc(kvp.Key, kvp.Value))
				{
					fieldObj.LogError($"Verse specifier option '{kvp.Key}' is unknown or not valid on a {what}");
				}
			}

			if (String.IsNullOrEmpty(fieldObj.VerseName))
			{
				fieldObj.LogError($"A verse name must be specified containing the name of the verse type");
				return;
			}

			// Generate the engine name.  Verse forces a 'E' prefix on enum names...
			string engineName = fieldObj is UhtEnum ? $"E{fieldObj.VerseName!}" : fieldObj.VerseName!;
			if (!String.IsNullOrEmpty(fieldObj.VerseModule))
			{
				engineName = $"{fieldObj.VerseModule}_{engineName}";
			}
			if (fieldObj is UhtClass classObj && classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.VerseIsRootModule))
			{
				engineName += "_Root";
			}
			fieldObj.EngineName = engineName;

			// ScriptPackage given before Verse already moved the type
			if (fieldObj.Outer is UhtPackage { IsSharedScriptPackage: true })
			{
				fieldObj.LogError("ScriptPackage can't be used on a Verse type");
			}

			// Create the outer object for the field
			using BorrowStringBuilder borrowBuilder = new(StringBuilderCache.Small);
			borrowBuilder.StringBuilder.AppendVerseUEVNIPackageName(fieldObj);
			fieldObj.Outer = fieldObj.Module.CreatePackage(borrowBuilder.StringBuilder.ToString());
		}

		[UhtSpecifier(Extends = UhtTableNames.Enum, Name = "Verse", ValueType = UhtSpecifierValueType.OptionalEqualsKeyValuePairList)]
		private static void VerseEnumSpecifier(UhtSpecifierContext specifierContext, List<KeyValuePair<StringView, StringView>> values)
		{
			UhtEnum enumObj = (UhtEnum)specifierContext.Type;
			VerseCommonSpecifier(enumObj, "enum", values, (key, value) =>
			{
				if (VerseCommonFieldKeys(enumObj, key, value))
				{
					return true;
				}
				return false;
			});
		}

		[UhtSpecifier(Extends = UhtTableNames.ScriptStruct, Name = "Verse", ValueType = UhtSpecifierValueType.OptionalEqualsKeyValuePairList)]
		private static void VerseScriptStructSpecifier(UhtSpecifierContext specifierContext, List<KeyValuePair<StringView, StringView>> values)
		{
			UhtScriptStruct scriptStructObj = (UhtScriptStruct)specifierContext.Type;
			VerseCommonSpecifier(scriptStructObj, "script struct", values, (key, value) =>
			{
				if (VerseCommonFieldKeys(scriptStructObj, key, value))
				{
					return true;
				}
				else if (key.Equals("parametric", StringComparison.OrdinalIgnoreCase))
				{
					scriptStructObj.ScriptStructExportFlags |= UhtScriptStructExportFlags.IsVerseParametric;
					return true;
				}
				else if (key.Equals("persona_constructible", StringComparison.OrdinalIgnoreCase))
				{
					scriptStructObj.ScriptStructExportFlags |= UhtScriptStructExportFlags.IsVersePersonaConstructible;
					return true;
				}
				return false;
			});
		}

		[UhtSpecifier(Extends = UhtTableNames.Class, Name = "Verse", ValueType = UhtSpecifierValueType.OptionalEqualsKeyValuePairList)]
		private static void VerseClassSpecifier(UhtSpecifierContext specifierContext, List<KeyValuePair<StringView, StringView>> values)
		{
			UhtClass classObj = (UhtClass)specifierContext.Type;
			VerseCommonSpecifier(classObj, "class", values, (key, value) =>
			{
				if (VerseCommonFieldKeys(classObj, key, value))
				{
					return true;
				}
				else if (key.Equals("experimental", StringComparison.OrdinalIgnoreCase))
				{
					classObj.MetaData.Add(classObj.Session.Config!.ValkyrieDevelopmentStatusKey, classObj.Session.Config!.ValkyrieDevelopmentStatusValueExperimental);
					return true;
				}
				else if (key.Equals("deprecated", StringComparison.OrdinalIgnoreCase))
				{
					classObj.MetaData.Add(classObj.Session.Config!.ValkyrieDeprecationStatusKey, classObj.Session.Config!.ValkyrieDeprecationStatusValueDeprecated);
					return true;
				}
				return false;
			});
		}

		[UhtSpecifier(Extends = UhtTableNames.Interface, Name = "Verse", ValueType = UhtSpecifierValueType.OptionalEqualsKeyValuePairList)]
		private static void VerseInterfaceSpecifier(UhtSpecifierContext specifierContext, List<KeyValuePair<StringView, StringView>> values)
		{
			UhtClass classObj = (UhtClass)specifierContext.Type;
			VerseCommonSpecifier(classObj, "interface", values, (key, value) =>
			{
				if (VerseCommonFieldKeys(classObj, key, value))
				{
					return true;
				}
				return false;
			});
		}

		[UhtSpecifier(Extends = UhtTableNames.NativeInterface, Name = "Verse", ValueType = UhtSpecifierValueType.OptionalEqualsKeyValuePairList)]
		private static void VerseNativeInterfaceSpecifier(UhtSpecifierContext specifierContext, List<KeyValuePair<StringView, StringView>> values)
		{
			UhtClass classObj = (UhtClass)specifierContext.Type;
			VerseCommonSpecifier(classObj, "native interface", values, (key, value) =>
			{
				if (VerseCommonFieldKeys(classObj, key, value))
				{
					return true;
				}
				return false;
			});
		}

		[UhtSpecifier(Extends = UhtTableNames.VModule, Name = "Verse", ValueType = UhtSpecifierValueType.OptionalEqualsKeyValuePairList)]
		private static void VerseVModuleSpecifier(UhtSpecifierContext specifierContext, List<KeyValuePair<StringView, StringView>> values)
		{
			UhtClass classObj = (UhtClass)specifierContext.Type;
			VerseCommonSpecifier(classObj, "verse module", values, (key, value) =>
			{
				if (VerseCommonFieldKeys(classObj, key, value))
				{
					return true;
				}
				else if (key.Equals("is_root", StringComparison.OrdinalIgnoreCase))
				{
					classObj.ClassExportFlags |= UhtClassExportFlags.VerseIsRootModule;
					return true;
				}
				return false;
			});
		}

		/// <summary>
		/// ScriptPackage=Module on UCLASS, UINTERFACE, USTRUCT and UENUM: the type is in the /Script/ package of another module,
		/// so a type that moved to a module that module depends on keeps its old path, /Script/Module.Type. Delegate signatures
		/// declared at file scope can't take it: they stay in the package of the module that declares them. A NoExport struct
		/// can: the module that declares it constructs it in that package, as the package's own module constructs its own, when it
		/// also registers a class, exported struct or enum there.
		/// The type is registered and seen as the package's own. So either the package's module never loads, or it always loads
		/// with the module the type is in (it links against it) and neither unloads; the runtime makes any other case fatal.
		/// </summary>
		/// <param name="specifierContext">Specifier context</param>
		/// <param name="value">Name of the module whose package the type is in</param>
		[UhtSpecifier(Extends = UhtTableNames.Class, ValueType = UhtSpecifierValueType.String)]
		[UhtSpecifier(Extends = UhtTableNames.Interface, ValueType = UhtSpecifierValueType.String)]
		[UhtSpecifier(Extends = UhtTableNames.ScriptStruct, ValueType = UhtSpecifierValueType.String)]
		[UhtSpecifier(Extends = UhtTableNames.Enum, ValueType = UhtSpecifierValueType.String)]
		private static void ScriptPackageSpecifier(UhtSpecifierContext specifierContext, StringView value)
		{
			UhtField fieldObj = (UhtField)specifierContext.Type;
			string moduleName = value.ToString().Trim();
			const string ScriptPrefix = "/Script/";
			string shortModuleName = moduleName.StartsWith(ScriptPrefix, StringComparison.Ordinal) ? moduleName[ScriptPrefix.Length..] : moduleName;
			if (shortModuleName.Length == 0 || !shortModuleName.All(c => Char.IsAsciiLetterOrDigit(c) || c == '_'))
			{
				fieldObj.LogError($"ScriptPackage needs the name of a module, or /Script/ and the name, not '{moduleName}'");
				return;
			}
			if (fieldObj.Outer is UhtPackage { IsSharedScriptPackage: true })
			{
				fieldObj.LogError("ScriptPackage is given more than once");
				return;
			}
			if (fieldObj.Outer is not UhtPackage)
			{
				fieldObj.LogError("ScriptPackage is only valid on a type that is not nested in another type");
				return;
			}
			if (fieldObj.IsVerseField)
			{
				fieldObj.LogError("ScriptPackage can't be used on a Verse type");
				return;
			}
			UhtPackage package = fieldObj.Module.GetSharedScriptPackage(moduleName);
			if (!package.IsSharedScriptPackage)
			{
				fieldObj.LogError($"ScriptPackage={moduleName} names a package of the type's own module");
				return;
			}

			if (fieldObj.Module.GetSharedScriptPackageKindError(package) is string kindError)
			{
				fieldObj.LogError(kindError);
				return;
			}
			fieldObj.Outer = package;
		}
	}
}
