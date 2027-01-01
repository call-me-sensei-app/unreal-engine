// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RollbackCircularBuffer.h"
#include "MoverLog.h"
#include "Misc/GeneratedTypeName.h"
#include "Misc/TransactionallySafeRWLock.h"
#include "UObject/Interface.h"
#include "UObject/Object.h"
#include "Templates/SharedPointer.h"
#include "Templates/Casts.h"
#include <atomic>
#include <type_traits>
#include "RollbackBlackboard.generated.h"

struct FMoverTimeStep;

#define UE_API MOVER_API


/** RollbackBlackboard: this is a generic map that stores any type of data for local-only access. It will not be replicated.
 *  It can be used as a way for decoupled systems to store calculations or transient state data that isn't 
 *  necessary to reconstitute the movement simulation from scratch.  
 *  Examples: the normal of the current walkable floor, or time of the last movement mode change
 *  
 * Key Features:
 *  - Rollback support: when movement simulations roll back during a correction, this blackboard also rolls back to previous values.
 *  - Concurrent access: for async simulations, it provides concurrent access support so external systems / scripting can access data while new data is being authored
 *  - Policies: there are a variety of policy options to control buffer sizing, invalidation behavior, and entry persistence.
 * 
 * Notes:
 *  - This is implemented under-the-hood using circular buffers, alleviating the need for mem alloc/frees during use. It's important to create entries with policy settings appropriate for their use pattern.
 *  - We use an "InternalWrapper" class to allow in-simulation objects like movement modes to use the same API, without needing to choose between internal- or external-facing functions. 
 *  - The "InternalWrapper" class will be replaced by a different pattern to govern access levels
 */

 // TODO: 
 // - Implement stronger concurrency controls at time of frame changes, and when new in-sim entries are written
 // - Implement sizing policies that rely on knowing a max number of elements to buffer (the backend may know these details)
 // - Consider using TArrays instead of circular buffers, due to the power-of-2 trick potentially wasting a lot of memory
 // - Expose for Blueprint use

/**
 * Determines how a blackboard's entry buffer is sized
 */
UENUM()
enum class EBlackboardSizingPolicy : uint8
{
	/** Buffer size is set at a given number and and never changes */
	FixedDeclaredSize,

	/** Buffer size matches the backend simulation's history size, determined by ticking rate and history settings.
	 * A simulation running a fixed 30 fps with a 1 second history will need a buffer size of 30. For variable rate simulations, buffer size cam only be estimated. 
	 * NOT YET IMPLEMENTED
	 */
	FixedBackendBufferSize UMETA(Hidden),

	/** Buffer size is minimal, for a single value slot. Useful for cases where rolling back shouldn't change the value, 
	 * or for short-lived values that are only set & read within the same simulation frame.
	 * Example: a statistic tracking the maximum time spent in a particular mode's simulation tick.
	 * Note this will still have 2 elements for asynchronous simulations, to prevent thread contention over the entry.
	 */
	SingleEntry,
};

/**
 * Determines how long a blackboard entry can be read after its value is set. Time is in terms of simulation frames or simulation time.
 */
UENUM()
enum class EBlackboardPersistencePolicy : uint8
{
	/** Any edits to the entry remain valid and readable indefinitely */
	Forever = 0,

	/** Any edits remain valid until the end of the next simulation frame. If an edit occurs during frame N, the entry will be readable for the remainder of frame N and frame N+1. */
	NextFrameOnly UE_DEPRECATED(5.8, "Deprecated in favor of ThroughNextFrame, which has identical behavior") = 1,

	/** Any edits remain valid until the end of the next simulation frame. If an edit occurs during frame N, the entry will be readable for the remainder of frame N and frame N+1. */
	ThroughNextFrame = 2,

	/** Any edits remain valid until the end of the current simulation frame. If an edit occurs during frame N, the entry will be readable for the remainder of frame N, until frame N+1 begins. */
	CurrentFrameOnly = 3,

	/** NOT YET IMPLEMENTED. Any edits remain valid until a specified amount of simulation time has passed. */
	LimitedTime = 4 UMETA(Hidden)
};


/**
 * Determines how a blackboard's buffered entries are treated when a rollback occurs
 */
UENUM()
enum class EBlackboardRollbackPolicy : uint8
{
	/** Entry changes occurring after the rollback time are effectively erased and no longer retrievable. New entries may be written during resimulation. */
	InvalidatedOnRollback,

	/** Current value does not change when a rollback occurs. Typically paired with the SingleEntry sizing policy. */
	IgnoreRollback,

	/** Entries are not invalidated during rollback, and may be read/written during resim. If left alone, they will persist. NOT YET IMPLEMENTED. */
	WritableDuringResimulation UMETA(Hidden),

	/** Entries are not invalidated during rollback, and may be read during resim. But writes cannot be performed during resim. NOT YET IMPLEMENTED. */
	LockedDuringResimulation UMETA(Hidden),
};




/**
 * This is the core rollback blackboard, with API for external access and admin use. 
 * See @FRollbackBlackboardSimWrapper for in-simulation use.
 */ 
UCLASS(MinimalAPI)
class URollbackBlackboard : public UObject
{
	GENERATED_BODY()

public:
	struct EntrySettings
	{
		EBlackboardSizingPolicy      SizingPolicy      = EBlackboardSizingPolicy::FixedDeclaredSize;
		EBlackboardPersistencePolicy PersistencePolicy = EBlackboardPersistencePolicy::Forever;
		EBlackboardRollbackPolicy    RollbackPolicy    = EBlackboardRollbackPolicy::InvalidatedOnRollback;

		uint32                       FixedSize = 0;
		double                       MaxLifetimeSecs = -1.0;

		/** Returns true if every setting is identical, meaning both settings describe the same entry. */
		UE_API bool Matches(const EntrySettings& Other) const;
	};

	struct FEntryDebugInfo
	{
		FName EntryName;
		FName EntryTypeName;
		EntrySettings Settings;
		uint32 BufferCapacity = 0;

		/** True once a value has been committed, meaning external readers have something to read. */
		bool bHasCommittedValue = false;
	};

	struct FSnapshotSlot
	{
		uint32 SlotIndex = 0;
		uint32 Frame = 0;
		double TimeMs = -1.0;
		bool bIsValid = false;

		/** True for the slot holding the last committed value, which is what external readers see. */
		bool bIsCommitted = false;

		/** True for the slot an in-progress simulation frame reads and writes. Differs from the committed slot only mid-frame. */
		bool bIsInProgress = false;

		bool bIsPredictive = false;

		/** False when another thread may be mid-write on this slot, in which case the value was deliberately not read. */
		bool bIsReadable = true;

		FString ValueDescription;
	};

	struct FEntrySnapshot
	{
		FName EntryName;
		FName EntryTypeName;

		/** The committed and in-progress views. These reference the same slot unless a simulation frame is underway. */
		FSnapshotSlot CommittedSlot;
		FSnapshotSlot InProgressSlot;

		/** The predictive view. Only meaningful when the blackboard was created with prediction support. */
		FSnapshotSlot PredictiveSlot;
		bool bHasPredictiveSlot = false;

		/** True while a prediction series is open, which distinguishes live predicted data from data left over from an earlier series. */
		bool bIsPredictionInProgress = false;

		/** Every buffer slot, followed by the predictive slot. Only populated when all slots are requested. */
		TArray<FSnapshotSlot> Slots;
	};

	/** When an entry's value was written: the simulation time and server frame of the step that wrote it. */
	struct FEntryWriteTime
	{
		double TimeMs = -1.0;
		uint32 Frame = 0;
	};

private:

	struct EntryTimeStamp
	{
		EntryTimeStamp() {}
		EntryTimeStamp(double InTimeMs, uint32 InFrame) : TimeMs(InTimeMs), Frame(InFrame) {}

		double TimeMs = -1.0;
		uint32 Frame = 0;

		bool IsValid() const
		{
			return TimeMs >= 0.0;
		}

		void Invalidate()
		{
			TimeMs = -1.0;
			Frame = 0;
		}
	};

	enum EEntryIndexType : uint8
	{
		External,   // entry index for outside systems to read
		Internal,   // entry index for in-simulation system to read/write
		Predictive  // entry index for a predicting system to read/write
	};

	// untyped base, so we can use entries of multiple types in a single-typed container
	struct BlackboardEntryBase
	{
	public:
		BlackboardEntryBase() = delete;
		UE_API BlackboardEntryBase(const EntrySettings& InSettings, uint32 BufferSize, ERollbackBufferFlags BufferFlags);

		virtual ~BlackboardEntryBase()
		{
		}

		bool HasMatchingSettings(const EntrySettings& InSettings) const
		{
			return Settings.Matches(InSettings);
		}

		bool HasMatchingType(FName InEntryTypeName) const
		{
			return EntryTypeName == InEntryTypeName;
		}

		FName GetEntryTypeName() const
		{
			return EntryTypeName;
		}

		const EntrySettings& GetSettings() const
		{
			return Settings;
		}

		uint32 GetBufferCapacity() const
		{
			return Timestamps.Capacity();
		}

		uint32 GetExternalIndex() const
		{
			return GetExternalIdx();
		}

		uint32 GetExternalSlotIndex() const
		{
			return Timestamps.GetSlotIndex(GetExternalIndex());
		}

		uint32 GetInternalIndex() const
		{
			return GetInternalIdx();
		}

		uint32 GetInternalSlotIndex() const
		{
			return Timestamps.GetSlotIndex(GetInternalIndex());
		}

		const EntryTimeStamp& GetTimestampAtIndex(uint32 Index) const
		{
			return Timestamps[Index];
		}

		const EntryTimeStamp& GetPredictiveTimestamp() const
		{
			return Timestamps.GetPredictiveElement();
		}

		virtual FString DescribeValueAtIndex(uint32 Index) const = 0;
		virtual FString DescribePredictiveValue() const = 0;
		
		// Called when a frame's writes become final, whether a simulation frame ended or a rollback did
		void OnFrameCommitted()
		{
			// Advances the external index to match. An entry that wasn't written has nothing to advance.
			const uint32 CurrentInternalIdx = GetInternalIdx();
			if (GetExternalIdx() != CurrentInternalIdx)
			{
				SetExternalIdx(CurrentInternalIdx);
			}
		}

		// Note that NewPendingFrame means the frame that will now be re-simulated. So any existing entries with a Frame >= NewPendingFrame can be invalidated.
		UE_API void RollBack(uint32 NewPendingFrame);

		UE_API void InvalidatePredictiveState();
		

		UE_API static uint32 ComputeBufferSize(EBlackboardSizingPolicy InSizingPolicy, uint32 FixedBufferSize = -1);

	protected:
		static void CopyWriteTime(const EntryTimeStamp& TimeStamp, FEntryWriteTime* OutWriteTime)
		{
			if (OutWriteTime)
			{
				OutWriteTime->TimeMs = TimeStamp.TimeMs;
				OutWriteTime->Frame = TimeStamp.Frame;
			}
		}

		UE_API bool CanReadEntryAtTime(const EntryTimeStamp& ReaderTimeStamp, EEntryIndexType IndexType) const;
		UE_API bool CanReadEntryAtTime(const EntryTimeStamp& ReaderTimeStamp, const EntryTimeStamp& EntryTimeStamp) const;

		virtual void ResetPredictiveElement() {}

		FORCEINLINE uint32 GetExternalIdx() const
		{
			return ExternalIdx.load(std::memory_order_relaxed);
		}

		FORCEINLINE void SetExternalIdx(uint32 InIdx)
		{
			ExternalIdx.store(InIdx, std::memory_order_relaxed);
		}

		FORCEINLINE uint32 GetInternalIdx() const
		{
			return InternalIdx.load(std::memory_order_relaxed);
		}

		FORCEINLINE void SetInternalIdx(uint32 InIdx)
		{
			InternalIdx.store(InIdx, std::memory_order_relaxed);
		}

		EntrySettings Settings;

		// Identifies the type this entry stores. Entries are held type-erased, so this is the only way to detect a a differing type.
		FName EntryTypeName;
		
		TRollbackCircularBuffer<EntryTimeStamp> Timestamps;

		// Atomic because introspection reads these from other threads while the simulation advances them. Relaxed ordering is
		// enough to avoid a torn index, but it does not make an index, its timestamp and its value a consistent triple.
		std::atomic<uint32> ExternalIdx;	// Indexes to the external (committed) view. Matches InternalIdx when no simulation frame is underway; lags behind during an active frame.
		std::atomic<uint32> InternalIdx;	// Indexes to where in-progress simulations should read/write (matches ExternalIdx when not mid-simulation, and advances if written during simulation)
	};

	template<typename EntryT>
	struct BlackboardEntry : BlackboardEntryBase
	{
	private:

		BlackboardEntry() = delete;	// disallow use of default constructor

	public:

		// TODO: consider what options need to be specified
		BlackboardEntry(const EntrySettings& InSettings, uint32 InBufferSize, ERollbackBufferFlags InBufferFlags, const EntryT* OptionalInitialObj=nullptr)
			: BlackboardEntryBase(InSettings, InBufferSize, InBufferFlags)
			, EntryBuffer(InBufferSize, InBufferFlags), DefaultValue()
		{
			EntryTypeName = GetGeneratedTypeName<EntryT>();

			// JAH TODO: Consider making the initial object required, so we can also initialize where in the buffer we point to
			if (OptionalInitialObj)
			{
				for (uint32 i = 0; i < EntryBuffer.Capacity(); i++)
				{
					EntryBuffer[i] = *OptionalInitialObj;
				}

				DefaultValue = *OptionalInitialObj;
			}
		}

		void SetValueAtTime_External(const EntryT& Value, const EntryTimeStamp& TimeStamp)
		{
			const uint32 CommittedIdx = GetExternalIdx();
			EntryBuffer[CommittedIdx] = Value;
			Timestamps[CommittedIdx] = TimeStamp;
		}

		bool TryGetValueAtTime_External(const EntryTimeStamp& CurrentExternalTime, EntryT& ValueOut, FEntryWriteTime* OutWriteTime = nullptr) const
		{
			if (CanReadEntryAtTime(CurrentExternalTime, EEntryIndexType::External))
			{
				// One load of the index, so the value and its write time are read from the same slot. External reads are not
				// synchronized with the simulation thread: a rollback on that thread can overwrite the slot during the copy.
				const uint32 ExternalIdxSnapshot = GetExternalIdx();
				ValueOut = EntryBuffer[ExternalIdxSnapshot];
				CopyWriteTime(Timestamps[ExternalIdxSnapshot], OutWriteTime);
				return true;
			}

			return false;
		}

		// TODO: Consider whether it's worthwhile to have this function... dangerous to let external folks hold onto references to internal storage, but may allow more efficient editing
		const EntryT* TryGetRefAtTime_External(const EntryTimeStamp& CurrentExternalTime) const
		{
			if (CanReadEntryAtTime(CurrentExternalTime, EEntryIndexType::External))
			{ 
				return &EntryBuffer[GetExternalIdx()];
			}

			return nullptr;
		}

		bool TryGetValueAtTime_Internal(const EntryTimeStamp& InternalTime, EntryT& ValueOut, FEntryWriteTime* OutWriteTime = nullptr) const
		{
			if (CanReadEntryAtTime(InternalTime, EEntryIndexType::Internal))
			{
				ValueOut = EntryBuffer[GetInternalIdx()];
				CopyWriteTime(Timestamps[GetInternalIdx()], OutWriteTime);
				return true;
			}

			return false;
		}

		const EntryT* TryGetRefAtTime_Internal(const EntryTimeStamp& InternalTime) const
		{
			if (CanReadEntryAtTime(InternalTime, EEntryIndexType::Internal))
			{
				return &EntryBuffer[GetInternalIdx()];
			}

			return nullptr;
		}

		void SetValueAtTime_Internal(const EntryT& Value, const EntryTimeStamp& TimeStamp)
		{
			const uint32 InProgressIdx = GetExternalIdx() + 1;	// always writing internal, one slot ahead of external slot
			SetInternalIdx(InProgressIdx);

			EntryBuffer[InProgressIdx] = Value;
			Timestamps[InProgressIdx] = TimeStamp;
		}

		bool TryGetValueAtTime_Predictive(const EntryTimeStamp& PredictiveReaderTime, EntryT& ValueOut, FEntryWriteTime* OutWriteTime = nullptr) const
		{
			// For predictive reading, we can either be reading the current External entry
			// OR the Predictive entry if it's been written to during this Predictive window.
			const bool bHasPredictiveValue = Timestamps.GetPredictiveElement().IsValid();
			
			if (bHasPredictiveValue)
			{
				if (CanReadEntryAtTime(PredictiveReaderTime, EEntryIndexType::Predictive))
				{
					ValueOut = EntryBuffer.GetPredictiveElement();
					CopyWriteTime(Timestamps.GetPredictiveElement(), OutWriteTime);
					return true;
				}
			}
			else
			{
				// No prediction writes have occurred yet, so we'll try to read the external value
				return TryGetValueAtTime_External(PredictiveReaderTime, ValueOut, OutWriteTime);
			}

			return false;
		}

		const EntryT* TryGetRefAtTime_Predictive(const EntryTimeStamp& PredictiveReaderTime) const
		{
			// For predictive reading, we can either be reading the current External entry
			// OR the Predictive entry if it's been written to during this Predictive window.
			const bool bHasPredictiveValue = Timestamps.GetPredictiveElement().IsValid();

			if (bHasPredictiveValue)
			{
				if (CanReadEntryAtTime(PredictiveReaderTime, EEntryIndexType::Predictive))
				{
					return &EntryBuffer.GetPredictiveElement();
				}
			}
			else
			{
				// No prediction writes have occurred yet, so we'll try to read the external value
				return TryGetRefAtTime_External(PredictiveReaderTime);
			}

			return nullptr;
		}

		void SetValueAtTime_Predictive(const EntryT& Value, const EntryTimeStamp& TimeStamp)
		{
			// Writes ALWAYS go to the predictive element
			EntryBuffer.GetPredictiveElement() = Value;
			Timestamps.GetPredictiveElement() = TimeStamp;
		}

		virtual void ResetPredictiveElement() override
		{
			EntryBuffer.GetPredictiveElement() = DefaultValue;
		}

		virtual FString DescribeValueAtIndex(uint32 Index) const override
		{
			return DescribeValue(EntryBuffer[Index]);
		}

		virtual FString DescribePredictiveValue() const override
		{
			return DescribeValue(EntryBuffer.GetPredictiveElement());
		}

	
		TRollbackCircularBuffer<EntryT> EntryBuffer;
		EntryT DefaultValue;

	private:
		template<typename ValueT>
		static FString DescribeValue(const ValueT& Value)
		{
			if constexpr (requires { requires std::is_same_v<decltype(LexToString(Value)), FString>; })
			{
				return LexToString(Value);
			}
			else if constexpr (requires { requires std::is_same_v<decltype(Value.ToString()), FString>; })
			{
				return Value.ToString();
			}
			else
			{
				return FString::Printf(TEXT("<%s: unprintable>"), GetGeneratedTypeName<ValueT>());
			}
		}

	};	// end BlackboardEntry
	


public:
	template<typename EntryT>
	bool CreateEntry(FName EntryName, const EntrySettings& InSettings)
	{
		if (BlackboardEntryBase* ExistingEntry = FindEntry(EntryName))
		{
			// Prevent entry name collisions where the type and/or settings don't match
			const FName RequestedTypeName(GetGeneratedTypeName<EntryT>());
			if (!ExistingEntry->HasMatchingType(RequestedTypeName))
			{
				UE_LOGF(LogMover, Warning, "Rejecting attempt to create a blackboard entry named %ls holding type %ls, because it already exists holding type %ls. The existing entry is left untouched.",
					*EntryName.ToString(), *RequestedTypeName.ToString(), *ExistingEntry->GetEntryTypeName().ToString());
				return false;
			}

			const bool bSettingsMatch = ExistingEntry->HasMatchingSettings(InSettings);
			UE_LOGF(LogMover, Verbose, "Skipping attempt to create a new blackboard entry named %ls since it already exists. Existing policy settings will be retained.", *EntryName.ToString());
			return bSettingsMatch;
		}

		const uint32 BufferSize = BlackboardEntryBase::ComputeBufferSize(InSettings.SizingPolicy, InSettings.FixedSize);
		EntryMap.Emplace(EntryName, MakeUnique<BlackboardEntry<EntryT>>(InSettings, BufferSize, BufferFlags, nullptr));
		return true;
	}

	bool HasEntry(FName EntryName) const
	{
		return EntryMap.Contains(EntryName);
	}

	/** Returns true while any thread holds an open prediction series. */
	UE_API bool IsPredictionInProgress() const;

	/** Returns true if a simulation frame or rollback is underway, meaning the in-progress slot may be written at any moment. */
	UE_API bool IsSimulationInProgress() const;

	/** Returns true if the calling thread holds the open prediction series, so it may use the prediction view. */
	UE_API bool IsPredictionInProgressOnThisThread() const;

	/** Returns true if the calling thread opened the current simulation frame or rollback, so it may use the simulation view. */
	UE_API bool IsSimulationInProgressOnThisThread() const;

	/** Fetches info about all entries in this blackboard */
	UE_API void GetEntryDebugInfo(TArray<FEntryDebugInfo>& OutEntries) const;

	/** Returns a formatted string describing all entries in this blackboard */
	UE_API FString GetEntryManifestDebugText() const;
	
	/** Returns a formatted string of sizing information based on the settings */
	UE_API static FString DescribeSizingPolicy(const EntrySettings& Settings);
	
	/** Fetches info about a single entry. The "current" value may be inconsistent if queried concurrently with 
	 * an active simulation. Safe to call concurrently with a predictive simulation.
	 */
	UE_API bool CaptureEntrySnapshot(FName EntryName, bool bIncludeAllSlots, FEntrySnapshot& OutSnapshot) const;
	
	/** Returns a formatted string describing a single entry. Has the same concurrency notes as @CaptureEntrySnapshot */
	UE_API FString GetEntrySnapshotDebugText(FName EntryName, bool bIncludeAllSlots) const;

private:
	/** Formats an already-captured snapshot. This is run outside of capture-time synchronization. */
	static FString FormatEntrySnapshotDebugText(const FEntrySnapshot& Snapshot, bool bIncludeAllSlots);

	/** Store object by a named key, overwriting any existing object */
	template<typename EntryT>
	bool TrySet_External(FName ObjName, const EntryT& Obj)
	{
		// TODO: Verify this isn't happening mid-sim on the sim thread (_Internal should be used instead)

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			Entry->SetValueAtTime_External(Obj, CurrentSimTimeStamp);
			return true;
		}

		return false;
	}


	/** Attempt to retrieve an object from the blackboard. If found, OutFoundValue will be set. Returns true/false to indicate whether it was found. */
	template<typename EntryT>
	bool TryGet_External(FName ObjName, EntryT& OutFoundValue, FEntryWriteTime* OutWriteTime = nullptr) const
	{
		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			return Entry->TryGetValueAtTime_External(CurrentSimTimeStamp, OutFoundValue, OutWriteTime);
		}

		return false;
	}

	/** Users may access the reference of the entry, which may be more efficient than copy - out, copy - in.
	 * Although you can get access to the reference, it is not safe to hold references over time. 
	 */
	template<typename EntryT>
	const EntryT* TryGetRef_External(FName ObjName) const
	{
		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			return Entry->TryGetRefAtTime_External(CurrentSimTimeStamp);
		}

		return nullptr;
	}


	/** Store object of a named key, overwriting any existing object. Should only be called from within the simulation. */
	template<typename EntryT>
	bool TrySet_Internal(FName ObjName, const EntryT& Obj)
	{
		check((bIsSimulationInProgress && (InProgressSimFrameThreadId == FPlatformTLS::GetCurrentThreadId())) || 
			  (bIsRollbackInProgress && (InRollbackThreadId == FPlatformTLS::GetCurrentThreadId()))) ;

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			Entry->SetValueAtTime_Internal(Obj, InProgressSimTimeStamp);
			return true;
		}

		return false;
	}

	template<typename EntryT>
	bool TryGet_Internal(FName ObjName, EntryT& OutFoundValue, FEntryWriteTime* OutWriteTime = nullptr) const
	{
		check((bIsSimulationInProgress && (InProgressSimFrameThreadId == FPlatformTLS::GetCurrentThreadId())) ||
			  (bIsRollbackInProgress && (InRollbackThreadId == FPlatformTLS::GetCurrentThreadId())));

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			return Entry->TryGetValueAtTime_Internal(InProgressSimTimeStamp, OutFoundValue, OutWriteTime);
		}

		return false;
	}

	template<typename EntryT>
	const EntryT* TryGetRef_Internal(FName ObjName) const
	{
		check((bIsSimulationInProgress && (InProgressSimFrameThreadId == FPlatformTLS::GetCurrentThreadId())) ||
			  (bIsRollbackInProgress && (InRollbackThreadId == FPlatformTLS::GetCurrentThreadId())));

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			return Entry->TryGetRefAtTime_Internal(InProgressSimTimeStamp);
		}

		return nullptr;
	}

private:
	/** Store object by a named key, overwriting any existing object. Should only be called from within the predicting simulation. */
	template<typename EntryT>
	bool TrySet_Predictive(FName ObjName, const EntryT& Obj)
	{
		check(InPredictionThreadId == FPlatformTLS::GetCurrentThreadId());

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			Entry->SetValueAtTime_Predictive(Obj, InProgressPredictionTimeStamp);
			return true;
		}

		return false;
	}

	template<typename EntryT>
	bool TryGet_Predictive(FName ObjName, EntryT& OutFoundValue, FEntryWriteTime* OutWriteTime = nullptr) const
	{
		check(InPredictionThreadId == FPlatformTLS::GetCurrentThreadId());

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			return Entry->TryGetValueAtTime_Predictive(InProgressPredictionTimeStamp, OutFoundValue, OutWriteTime);
		}

		return false;
	}

	template<typename EntryT>
	const EntryT* TryGetRef_Predictive(FName ObjName) const
	{
		check(InPredictionThreadId == FPlatformTLS::GetCurrentThreadId());

		if (BlackboardEntry<EntryT>* Entry = FindTypedEntry<EntryT>(ObjName))
		{
			return Entry->TryGetRefAtTime_Predictive(InProgressPredictionTimeStamp);
		}

		return nullptr;
	}

private:

	BlackboardEntryBase* FindEntry(FName EntryName) const
	{
		if (const TUniquePtr<BlackboardEntryBase>* EntryPtr = EntryMap.Find(EntryName))
		{
			return EntryPtr->Get();
		}

		return nullptr;
	}

	template<typename EntryT>
	BlackboardEntry<EntryT>* FindTypedEntry(FName EntryName) const
	{
		BlackboardEntryBase* FoundEntry = FindEntry(EntryName);
		if (FoundEntry == nullptr)
		{
			return nullptr;
		}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
		const FName RequestedTypeName(GetGeneratedTypeName<EntryT>());
		if (!FoundEntry->HasMatchingType(RequestedTypeName))
		{
			UE_LOGF(LogMover, Error, "Cannot find blackboard entry named %ls as type %ls, because it holds type %ls. Treating it as missing.",
				*EntryName.ToString(), *RequestedTypeName.ToString(), *FoundEntry->GetEntryTypeName().ToString());
			return nullptr;
		}
#endif

		return static_cast<BlackboardEntry<EntryT>*>(FoundEntry);
	}


public:	// Administration functions for keeping the blackboard in sync with the simulation

	// Begin/EndSimulationFrames: advances true simulation flow, regardless of whether this is resimulation or not. Calls will bookend a simulation frame.
	UE_API void BeginSimulationFrame(const FMoverTimeStep& PendingTimeStep);
	UE_API void EndSimulationFrame();

	// Begin/EndRollback: reverts the blackboard back to an older state. EndRollback will be called before any simulation frames are started (resim or not).
	UE_API void BeginRollback(const FMoverTimeStep& NewBaseTimeStep);	// NewBaseTimeStep represents the current time and the PENDING step that's next to be resimulated
	UE_API void EndRollback();

	// BeginPrediction/BeginPredictionFrame/EndPrediction: this is for predictive simulation that is temporary and can't rollback. Call BeginPrediction before calling BeginPredictionFrame multiple times. Finish with a single call to EndPrediction.
	UE_API void BeginPrediction(); // Called to start a new series of predicted frames, blocking if another thread is already predicting
	UE_API void BeginPredictionFrame(const FMoverTimeStep& PendingTimeStep);	// Called to start each sequential predicted frame
	UE_API void EndPrediction();	// Called at the end of ALL prediction frames

private:
	UE_API bool IsInSimulationThread() const;
	UE_API bool IsInPredictionThread() const;

	ERollbackBufferFlags BufferFlags = ERollbackBufferFlags::Prediction;
	
	TMap<FName, TUniquePtr<BlackboardEntryBase>> EntryMap;


	// These are read by introspection from other threads to decide whether a slot is safe to inspect, so they must not tear
	std::atomic<bool> bIsSimulationInProgress = false;
	bool bIsResimulating = false;
	std::atomic<uint32> InProgressSimFrameThreadId = 0;

	std::atomic<bool> bIsRollbackInProgress = false;
	std::atomic<uint32> InRollbackThreadId = 0;

	mutable FTransactionallySafeRWLock PredictionSeriesLock;	// used to prevent multiple threads from predicting concurrently
	std::atomic<uint32> InPredictionThreadId = 0;

	EntryTimeStamp CurrentSimTimeStamp;	// this is the "committed" simulation time, and will lag behind InProgressSimTimeStamp while in the middle of a simulation frame
	EntryTimeStamp InProgressSimTimeStamp;	// this is the sim time that's actively being used mid-simulation. It is only valid during a simulation step.
	EntryTimeStamp InProgressPredictionTimeStamp;	// the sim time of the predicted frame being run. Only valid during a prediction.

	// we expose user API through these wrapper types
	friend struct FRollbackBlackboardSimWrapper;
	friend struct FRollbackBlackboardExternalWrapper;
};


#undef UE_API
