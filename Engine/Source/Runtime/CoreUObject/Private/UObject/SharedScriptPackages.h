// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/NameTypes.h"

/**
 * The /Script/ packages that the UHT ScriptPackage specifier lets another module add types to, e.g. /Script/Engine for
 * a type that moved from Engine to a module below it. Such a type is registered, delayed and seen as the package's
 * own: either the package's module never loads, or it always loads with the module the type is in and neither module
 * unloads. These records check that.
 */
namespace UE::CoreUObject::Private::SharedScriptPackages
{
	/**
	 * Records that SharingModuleName adds types to the /Script/ package PackageName, as the module's types register.
	 * bPackageExists says whether the package is constructed already, which for a package that no module shared yet
	 * means its own module constructed it. Returns whether its own module constructed it: then the sharing module
	 * loaded after it, not with it. Constinit registration checks the load order on its own and ignores the result.
	 */
	bool Add(FName SharingModuleName, FName PackageName, bool bPackageExists);

	/** Records that the package's own module constructed it. Costs an atomic load unless a module shares a package. */
	void OnOwnerConstructed(FName PackageName);

	/** Whether the module adds types to the package of another module, or another module adds types to its package */
	bool IsSharingOrSharedModule(FName ModuleName);
}
