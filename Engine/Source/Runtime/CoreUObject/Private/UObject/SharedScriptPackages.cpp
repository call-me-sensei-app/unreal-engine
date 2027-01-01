// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UObject/SharedScriptPackages.h"

#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Misc/ScopeRWLock.h"
#include "Misc/StringBuilder.h"

#include <atomic>

namespace UE::CoreUObject::Private::SharedScriptPackages
{
	namespace
	{
		/**
		 * Whether any package is shared. Most programs never share one, and then every check stops at this one load. It
		 * is constant-initialized, so it has no guard and is valid during static initialization.
		 */
		constinit std::atomic<bool> GHasSharedPackages = false;

		struct FState
		{
			FRWLock Lock;
			/** The shared packages, and whether their own module constructed them yet */
			TMap<FName, bool> OwnerConstructedByPackage;
			/** The sharing modules and the modules whose packages are shared */
			TSet<FName> ModuleNames;
		};

		/** Registrations run in static initialization, so the state is constructed on first use */
		FState& GetState()
		{
			static FState State;
			return State;
		}
	}

	bool Add(FName SharingModuleName, FName PackageName, bool bPackageExists)
	{
		const FStringView ScriptPrefix = TEXTVIEW("/Script/");
		FNameBuilder PackageNameString(PackageName);
		checkf(PackageNameString.ToView().StartsWith(ScriptPrefix), TEXT("UHT only lets modules add types to /Script/ packages, not %s"), PackageNameString.ToString());

		FState& State = GetState();
		FWriteScopeLock Lock(State.Lock);
		State.ModuleNames.Add(SharingModuleName);
		State.ModuleNames.Add(FName(PackageNameString.ToView().RightChop(ScriptPrefix.Len())));
		GHasSharedPackages.store(true, std::memory_order_release);
		if (const bool* bOwnerConstructed = State.OwnerConstructedByPackage.Find(PackageName))
		{
			return *bOwnerConstructed;
		}
		State.OwnerConstructedByPackage.Add(PackageName, bPackageExists);
		return bPackageExists;
	}

	void OnOwnerConstructed(FName PackageName)
	{
		if (!GHasSharedPackages.load(std::memory_order_acquire))
		{
			return;
		}
		FState& State = GetState();
		FWriteScopeLock Lock(State.Lock);
		if (bool* bOwnerConstructed = State.OwnerConstructedByPackage.Find(PackageName))
		{
			*bOwnerConstructed = true;
		}
	}

	bool IsSharingOrSharedModule(FName ModuleName)
	{
		if (!GHasSharedPackages.load(std::memory_order_acquire))
		{
			return false;
		}
		FState& State = GetState();
		FReadScopeLock Lock(State.Lock);
		return State.ModuleNames.Contains(ModuleName);
	}
}
