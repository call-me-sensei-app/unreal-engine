// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "Misc/Guid.h"

#define UE_API CONTROLRIG_API

// Custom serialization version for changes made in Dev-Anim stream
struct FControlRigObjectVersion
{
	enum Type
	{
		// Before any version changes were made
		BeforeCustomVersionWasAdded,

		// Added execution pins and removed hierarchy ref pins
		RemovalOfHierarchyRefPins,

		// Refactored operators to store FCachedPropertyPath instead of string
		OperatorsStoringPropertyPaths,

		// Introduced new RigVM as a backend
		SwitchedToRigVM,

		// Added a new transform as part of the control
		ControlOffsetTransform,

		// Using a cache data structure for key indices now
		RigElementKeyCache,

		// Full variable support
		BlueprintVariableSupport,

		// Hierarchy V2.0
		RigHierarchyV2,

		// RigHierarchy to support multi component parent constraints
		RigHierarchyMultiParentConstraints,

		// RigHierarchy now supports space favorites per control
		RigHierarchyControlSpaceFavorites,

		// RigHierarchy now stores min and max values as float storages 
		StorageMinMaxValuesAsFloatStorage,

		// RenameGizmoToShape 
		RenameGizmoToShape,

		// BoundVariableWithInjectionNode 
		BoundVariableWithInjectionNode,

		// Switch limit control over to per channel limits 
		PerChannelLimits,

		// Removed the parent cache for multi parent elements 
		RemovedMultiParentParentCache,

		// Deprecation of parameters
		RemoveParameters,

		// Added rig curve element value state flag
		CurveElementValueStateFlag,

		// Added the notion of a per control animation type
		ControlAnimationType,

		// Added preferred permutation for templates
		TemplatesPreferredPermutatation,

		// Added preferred euler angles to controls
		PreferredEulerAnglesForControls,

		// Added rig hierarchy element metadata
		HierarchyElementMetadata,

		// Converted library nodes to templates
		LibraryNodeTemplates,

		// Controls to be able specify space switch targets
		RestrictSpaceSwitchingForControls,

		// Controls to be able specify which channels should be visible in sequencer
		ControlTransformChannelFiltering,

		// Store function information (and compilation data) in blueprint generated class
		StoreFunctionsInGeneratedClass,

		// Hierarchy storing previous names
		RigHierarchyStoringPreviousNames,

		// Control supporting preferred rotation order
		RigHierarchyControlPreferredRotationOrder,

		// Last bit required for Control supporting preferred rotation order
		RigHierarchyControlPreferredRotationOrderFlag,

		// Element metadata is now stored on URigHierarchy, rather than FRigBaseElement
		RigHierarchyStoresElementMetadata,

		// Add type (primary, secondary) and optional bool to FRigConnectorSettings
		ConnectorsWithType,

		// Add parent key to control rig pose
		RigPoseWithParentKey,

		// Physics solvers stored on hierarchy
		ControlRigStoresPhysicsSolvers,

		// Moved the element storage into separate buffers
		RigHierarchyIndirectElementStorage,

		// Compress the rig hierarchy when storing to disk
		RigHierarchyCompressElements,

		// Added the notion of components to the rig hierarchy
		RigHierarchyStoresComponents,

		// Improve transform compactness when serializing the hierarchy
		RigHierarchyCompactTransformSerialization,

		// Connectors to support arrays
		RigHierarchyArrayConnectors,

		// Parent constraints offering a display label
		RigHierarchyParentContraintWithLabel,

		// Previous name and parent maps serialized as FRigHierarchyKey
		RigHierarchyPreviousNameAndParentMapUsingHierarchyKey,

		// New setting for connectors to optionally specify their use only during post construction
		RigHierarchyPostConstructionConnectors,

		// Overrides store TOC data for properties to solidify loading of data when the definition has changed
		OverridesStoreTOCDataForProperties,

		// Overrides the skip offset as int64 - previous versions stored it as int32
		OverridesStoreDatSkipOffsetAsInt64,

		// Overrides now only store the path to the leaf as well as the details about the leaf property
		OverridesStorePathAndLeafPropertyOnly,

		// Overrides now only store the hash for validation, not the size since size can change without changing the payload (containers), also starts including hash for maps and sets
		OverridesStoreLeafPropertyHashOnly,
		// New settings struct for sockets
		RigHierarchySocketSettings,

		// Split between topology and data
		RigHierarchyTopology,

		// Overrides whose owner struct is transient (e.g. a runtime-generated UPropertyBag backing a
		// modular rig module's Variables) serialize the owner path as a plain string instead of an
		// FSoftObjectPath, so a reference to a /Engine/Transient object is never recorded in the package.
		OverridesStoreTransientOwnerStructByName,

		// Overrides now record their owner struct as a hard package reference during reference collection
		// (see FControlRigOverrideValue::Serialize / WithSerializerObjectReferences = Strong | Soft), so the
		// owner struct's package is a real import/dependency of the saved package and is loaded ahead of the
		// override. Assets saved at/after this version no longer need the load-time dynamic-import injection
		// (UControlRigRuntimeAsset::InjectDynamicImportsFor) - that path only runs for older assets.
		OverridesStoreOwnerStructAsHardImport,

		// Controls store how a layered rig should combine their sequencer value with the value from the
		// backwards solve. See ERigControlLayeredCombineMode. Assets saved before this version load with
		// ERigControlLayeredCombineMode::Default, which keeps the previous behaviour.
		ControlLayeredCombineMode,

		// -----<new versions can be added above this line>-------------------------------------------------
		VersionPlusOne,
		LatestVersion = VersionPlusOne - 1
	};

	// The GUID for this custom version number
	UE_API const static FGuid GUID;

private:
	FControlRigObjectVersion() {}
};

// This is used to version up cooked assets independent of the object version. 
namespace EControlRigCookVersion
{
	enum Type : int
	{
		// state of things during release of 5.8.2
		Release_5_8_2,

		// control rig overrides now record their owner struct as a hard package reference. see
		// FControlRigObjectVersion::OverridesStoreOwnerStructAsHardImport 
		OverridesStoreOwnerStructAsHardImport,

		// control rigs now cache shape library shape names at save/cook time so runtime Shape Exists
		// queries do not need to load shape library assets.
		CachedShapeLibraryNames,

		LatestVersion
	};
}

#undef UE_API
