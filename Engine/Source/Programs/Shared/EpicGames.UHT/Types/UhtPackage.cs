// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Text.Json.Serialization;
using EpicGames.Core;
using EpicGames.UHT.Tables;

namespace EpicGames.UHT.Types
{

	/// <summary>
	/// Represents a UPackage in the engine
	/// </summary>
	[UhtEngineClass(Name = "Package")]
	public class UhtPackage : UhtObject
	{

		/// <summary>
		/// Unique index of the package
		/// </summary>
		[JsonIgnore]
		public int PackageTypeIndex { get; }

		/// <summary>
		/// Engine package flags
		/// </summary>
		[JsonConverter(typeof(JsonStringEnumConverter))]
		public EPackageFlags PackageFlags { get; set; } = EPackageFlags.None;

		/// <summary>
		/// True if this is the /Script/ package of another module, which this module adds types to. The types keep the
		/// path they had before they moved here (ScriptPackage specifier). Both modules construct the package at runtime.
		/// </summary>
		[JsonIgnore]
		public bool IsSharedScriptPackage { get; init; } = false;

		/// <summary>
		/// For a shared script package, the flags of the owning module's own package, or null when the owning module
		/// isn't in the session
		/// </summary>
		[JsonIgnore]
		public EPackageFlags? OwnerPackageFlags { get; init; } = null;

		/// <inheritdoc/>
		[JsonIgnore]
		public override UhtEngineType EngineType => UhtEngineType.Package;

		/// <inheritdoc/>
		public override string EngineClassName => "Package";

		/// <inheritdoc/>
		public override UhtClass? EngineClass => Session.UPackage;

		/// <inheritdoc/>
		[JsonIgnore]
		public override UhtPackage Package => this;

		/// <summary>
		/// Construct a new instance of a package
		/// </summary>
		/// <param name="module">Source module of the package</param>
		/// <param name="packageName">Name of the package</param>
		/// <param name="packageFlags">Assorted package flags</param>
		public UhtPackage(UhtModule module, string packageName, EPackageFlags packageFlags) : base(module)
		{
			PackageFlags = packageFlags;
			PackageTypeIndex = Session.GetNextPackageTypeIndex();
			SourceName = packageName;
		}

		/// <inheritdoc/>
		public override void AddChild(UhtType type)
		{

			// Package children are initially added to the header and then added to the package when we aren't going wide
			type.HeaderFile.AddChild(type);
		}
	}
}
