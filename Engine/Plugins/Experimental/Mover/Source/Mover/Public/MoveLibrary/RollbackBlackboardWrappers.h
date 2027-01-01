// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "MoveLibrary/RollbackBlackboard.h"
#include "RollbackBlackboardWrappers.generated.h"


#define UE_API MOVER_API


/**
 * Wrapper class for external parties to access the blackboard. 
 * External parties = users outside of an active movement simulation such as animation and gameplay scripting
 */
USTRUCT(BlueprintType)
struct FRollbackBlackboardExternalWrapper
{
	GENERATED_BODY()

public:
	UE_API FRollbackBlackboardExternalWrapper(URollbackBlackboard& InBlackboard);
	UE_API FRollbackBlackboardExternalWrapper(const FRollbackBlackboardExternalWrapper& Other);
	// Default constructor exists only for reflection / BP support.  Typically constructed with a blackboard or as a copy.
	UE_API FRollbackBlackboardExternalWrapper();

	template<typename EntryT>
	bool CreateEntry(FName EntryName, const URollbackBlackboard::EntrySettings& InSettings)
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->CreateEntry<EntryT>(EntryName, InSettings);
	}

	bool HasEntry(FName EntryName) const
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->HasEntry(EntryName);
	}

	template<typename EntryT>
	bool TrySet(FName ObjName, const EntryT& Obj)
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->TrySet_External<EntryT>(ObjName, Obj);
	}

	template<typename EntryT>
	bool TryGet(FName ObjName, EntryT& OutFoundValue) const
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->TryGet_External(ObjName, OutFoundValue);
	}

	/** As TryGet, and also reports when the value was written. */
	template<typename EntryT>
	bool TryGet(FName ObjName, EntryT& OutFoundValue, URollbackBlackboard::FEntryWriteTime& OutWriteTime) const
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->TryGet_External(ObjName, OutFoundValue, &OutWriteTime);
	}

	template<typename EntryT>
	const EntryT* TryGetRef(FName ObjName) const
	{
		if (Blackboard == nullptr)
		{
			return nullptr;
		}

		return Blackboard->TryGetRef_External<EntryT>(ObjName);
	}

	/** Returns one line per entry naming its type, buffer capacity, whether a value has been committed, and its policies. Empty if there are no entries. */
	FString GetEntryManifestDebugText() const
	{
		return Blackboard ? Blackboard->GetEntryManifestDebugText() : FString();
	}

	/** Returns the same snapshot as CaptureEntrySnapshot, formatted for logging. Reports that the entry was not found rather than failing. */
	FString GetEntrySnapshotDebugText(FName EntryName, bool bIncludeAllSlots) const
	{
		return Blackboard ? Blackboard->GetEntrySnapshotDebugText(EntryName, bIncludeAllSlots) : FString();
	}

	/** Fills OutEntries with the same per-entry metadata the manifest text reports, for tools that need to render or filter it themselves. */
	void GetEntryDebugInfo(TArray<URollbackBlackboard::FEntryDebugInfo>& OutEntries) const
	{
		OutEntries.Reset();

		if (Blackboard)
		{
			Blackboard->GetEntryDebugInfo(OutEntries);
		}
	}

	/** Returns true and fills OutSnapshot with the entry's committed, in-progress and predictive views, plus every buffer slot when bIncludeAllSlots is set. Fails only if the entry is missing. */
	bool CaptureEntrySnapshot(FName EntryName, bool bIncludeAllSlots, URollbackBlackboard::FEntrySnapshot& OutSnapshot) const
	{
		return Blackboard ? Blackboard->CaptureEntrySnapshot(EntryName, bIncludeAllSlots, OutSnapshot) : false;
	}

private:
	UPROPERTY()
	TObjectPtr<URollbackBlackboard> Blackboard = nullptr;
};


/**
 * Wrapper class for in-simulation access to the blackboard. This exposes otherwise private API, and redirects
 * set/get operations to the in-simulation locations. This is what all movement mechanisms will interact with, including
 * movement modes, layered moves, etc.
 * This also supports a predictive mode, so the blackboard can be used and even temporarily written to, without
 * affecting the true simulation's state or external parties. Users of this wrapper will not be aware whether it's
 * part of a true movement sim or a predictive one.
 */
USTRUCT(BlueprintType)
struct FRollbackBlackboardSimWrapper
{
	GENERATED_BODY()

public:
	UE_API FRollbackBlackboardSimWrapper(URollbackBlackboard& InBlackboard, bool bUsePredictiveMode = false);
	UE_API FRollbackBlackboardSimWrapper(const FRollbackBlackboardSimWrapper& Other);
	// Default constructor exists only for reflection / BP support. Typically constructed with a blackboard or as a copy.
	UE_API FRollbackBlackboardSimWrapper();

	template<typename EntryT>
	bool CreateEntry(FName EntryName, const URollbackBlackboard::EntrySettings& InSettings)
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->CreateEntry<EntryT>(EntryName, InSettings);
	}

	bool HasEntry(FName EntryName) const
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		return Blackboard->HasEntry(EntryName);
	}

	template<typename EntryT>
	bool TrySet(FName ObjName, const EntryT& Obj)
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		if (bInPredictiveMode)
		{
			return Blackboard->TrySet_Predictive<EntryT>(ObjName, Obj);
		}
		else
		{
			return Blackboard->TrySet_Internal<EntryT>(ObjName, Obj);
		}
	}

	template<typename EntryT>
	bool TryGet(FName ObjName, EntryT& OutFoundValue) const
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		if (bInPredictiveMode)
		{
			return Blackboard->TryGet_Predictive(ObjName, OutFoundValue);
		}
		else
		{
			return Blackboard->TryGet_Internal(ObjName, OutFoundValue);
		}
	}

	/** As TryGet, and also reports when the value was written. */
	template<typename EntryT>
	bool TryGet(FName ObjName, EntryT& OutFoundValue, URollbackBlackboard::FEntryWriteTime& OutWriteTime) const
	{
		if (Blackboard == nullptr)
		{
			return false;
		}

		if (bInPredictiveMode)
		{
			return Blackboard->TryGet_Predictive(ObjName, OutFoundValue, &OutWriteTime);
		}
		else
		{
			return Blackboard->TryGet_Internal(ObjName, OutFoundValue, &OutWriteTime);
		}
	}

	template<typename EntryT>
	const EntryT* TryGetRef(FName ObjName) const
	{
		if (Blackboard == nullptr)
		{
			return nullptr;
		}

		if (bInPredictiveMode)
		{
			return Blackboard->TryGetRef_Predictive<EntryT>(ObjName);
		}
		else
		{
			return Blackboard->TryGetRef_Internal<EntryT>(ObjName);
		}
	}

	// TODO: Also support a mutable TryGetRef that gives you a writable reference

	/** Returns one line per entry naming its type, buffer capacity, whether a value has been committed, and its policies. Empty if there are no entries. */
	FString GetEntryManifestDebugText() const
	{
		return Blackboard ? Blackboard->GetEntryManifestDebugText() : FString();
	}

	/** Returns the entry's committed, in-progress and predictive views formatted for logging, plus every buffer slot when bIncludeAllSlots is set. Reports that the entry was not found rather than failing. */
	FString GetEntrySnapshotDebugText(FName EntryName, bool bIncludeAllSlots) const
	{
		return Blackboard ? Blackboard->GetEntrySnapshotDebugText(EntryName, bIncludeAllSlots) : FString();
	}

private:

	UPROPERTY()
	TObjectPtr<URollbackBlackboard> Blackboard = nullptr;

	UPROPERTY()
	bool bInPredictiveMode = false;
};

#undef UE_API