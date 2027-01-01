// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#include "MoveLibrary/RollbackBlackboard.h"
#include "MoverTypes.h"
#include "GenericPlatform/GenericPlatformMath.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(RollbackBlackboard)


bool URollbackBlackboard::EntrySettings::Matches(const EntrySettings& Other) const
{
	return SizingPolicy == Other.SizingPolicy
		&& PersistencePolicy == Other.PersistencePolicy
		&& RollbackPolicy == Other.RollbackPolicy
		&& FixedSize == Other.FixedSize
		&& MaxLifetimeSecs == Other.MaxLifetimeSecs;
}

uint32 URollbackBlackboard::BlackboardEntryBase::ComputeBufferSize(EBlackboardSizingPolicy SizingPolicy, uint32 FixedBufferSize)
{
	uint32 BufferSize = 2;

	// TODO: handle these special cases:
	//     if we are in a non-networked situation w/ non-async simulation, we only need 1 entry slot
	//     if we are in a non-networked situation w/ async simulation, we only need 2 entry slots (one for simulating forwarD)

	switch (SizingPolicy)
	{
		case EBlackboardSizingPolicy::FixedDeclaredSize:
			// TODO: Warn if FixedBufferSize is invalid
			BufferSize = FMath::Max(BufferSize, FixedBufferSize);
			break;
		
		case EBlackboardSizingPolicy::SingleEntry:
			// TODO: only allocate 1 element if our simulation is not async
			BufferSize = 2;		// Even for a single value entry, we need 2 slots in async simulations to avoid potential thread contention
			break;

		default:	//TODO: warn about an unhandled policy type
			break;
	}

	return BufferSize;
}

URollbackBlackboard::BlackboardEntryBase::BlackboardEntryBase(const EntrySettings& InSettings, uint32 BufferSize, ERollbackBufferFlags BufferFlags)
	: Settings(InSettings)
	, Timestamps(BufferSize, BufferFlags, EntryTimeStamp())
	, ExternalIdx(0)
	, InternalIdx(0)
{
}

void URollbackBlackboard::BlackboardEntryBase::RollBack(uint32 NewPendingFrame)
{
	if (Settings.RollbackPolicy == EBlackboardRollbackPolicy::IgnoreRollback)
	{
		return;
	}

	// Goal: adjust entry indices to point at the value from the frame prior to NewPendingFrame. May make the entire entry invalidated, if there were no value slots that old.
	check(GetExternalIdx() == GetInternalIdx());

	const uint32 CurrentExternalIdx = GetExternalIdx();
	const uint32 LowestPossibleIdx = (CurrentExternalIdx > Timestamps.Capacity()) ? (CurrentExternalIdx - Timestamps.Capacity()) : 0u;

	// Walk downwards to find the highest index with a frame < NewPendingFrame. 
	// If we hit uint32::max, that indicates we wrapped around from 0 and we're out of slots to check.
	for (uint32 IdxToCheck = CurrentExternalIdx; IdxToCheck >= LowestPossibleIdx && IdxToCheck != TNumericLimits<uint32>::Max(); --IdxToCheck)
	{
		if (Timestamps[IdxToCheck].IsValid() && Timestamps[IdxToCheck].Frame < NewPendingFrame)
		{
			SetExternalIdx(IdxToCheck);
			SetInternalIdx(IdxToCheck);
			return;
		}
	}

	// If we made it here, then there are no value slots that weren't rolled back, so let's make it clear
	Timestamps[CurrentExternalIdx].Invalidate();

}

void URollbackBlackboard::BlackboardEntryBase::InvalidatePredictiveState()
{
	Timestamps.GetPredictiveElement().Invalidate();

	ResetPredictiveElement();
}



bool URollbackBlackboard::BlackboardEntryBase::CanReadEntryAtTime(const EntryTimeStamp& ReaderTimeStamp, const EntryTimeStamp& EntryTimeStamp) const
{

	if (!EntryTimeStamp.IsValid() || !ReaderTimeStamp.IsValid())
	{
		return false;	// entry isn't initialized yet or never set
	}

	PRAGMA_DISABLE_DEPRECATION_WARNINGS;	// supporting deprecation of EBlackboardPersistencePolicy::NextFrameOnly

	switch (Settings.PersistencePolicy)
	{
		case EBlackboardPersistencePolicy::NextFrameOnly:	// deprecated
		case EBlackboardPersistencePolicy::ThroughNextFrame:
		{
			// if value wasn't last set during the current or immediate prior sim frame, then it can't be read
			if (!(ReaderTimeStamp.Frame == EntryTimeStamp.Frame ||
				  ReaderTimeStamp.Frame == EntryTimeStamp.Frame+1))
			{
				return false;
			}
		}
		break;

		case EBlackboardPersistencePolicy::CurrentFrameOnly:
		{
			// if value wasn't last set during the current sim frame, then it can't be read
			if (ReaderTimeStamp.Frame != EntryTimeStamp.Frame)
			{
				return false;
			}
		}
		break;

		case EBlackboardPersistencePolicy::Forever:
			// If the reader is in the past compared to the time of the entry, then it can't be read
			if (ReaderTimeStamp.Frame < EntryTimeStamp.Frame)
			{
				return false;
			}
			break;

		default:		// Allow reading of any not-yet-implemented policies
			break;
	}

	PRAGMA_ENABLE_DEPRECATION_WARNINGS;


	return true;
}

bool URollbackBlackboard::BlackboardEntryBase::CanReadEntryAtTime(const EntryTimeStamp& ReaderTimeStamp, EEntryIndexType IndexType) const
{
	const EntryTimeStamp* TargetEntryTimeStamp = nullptr;

	if (IndexType == EEntryIndexType::Predictive)
	{
		TargetEntryTimeStamp = &Timestamps.GetPredictiveElement();
	}
	else
	{
		const uint32 TimestampIdx = (IndexType == EEntryIndexType::External)
		? GetExternalIdx()
		: GetInternalIdx();
		TargetEntryTimeStamp = &Timestamps[TimestampIdx];
	}
	
	return CanReadEntryAtTime(ReaderTimeStamp, *TargetEntryTimeStamp);
}


bool URollbackBlackboard::IsPredictionInProgress() const
{
	return InPredictionThreadId.load(std::memory_order_relaxed) != 0;
}

bool URollbackBlackboard::IsSimulationInProgress() const
{
	return bIsSimulationInProgress.load(std::memory_order_acquire) || bIsRollbackInProgress.load(std::memory_order_acquire);
}

bool URollbackBlackboard::IsPredictionInProgressOnThisThread() const
{
	return IsPredictionInProgress() && IsInPredictionThread();
}

bool URollbackBlackboard::IsSimulationInProgressOnThisThread() const
{
	const uint32 CurrentThreadId = FPlatformTLS::GetCurrentThreadId();
	return (bIsSimulationInProgress && (InProgressSimFrameThreadId == CurrentThreadId)) ||
		(bIsRollbackInProgress && (InRollbackThreadId == CurrentThreadId));
}

void URollbackBlackboard::GetEntryDebugInfo(TArray<FEntryDebugInfo>& OutEntries) const
{
	OutEntries.Reset(EntryMap.Num());

	for (const TPair<FName, TUniquePtr<BlackboardEntryBase>>& Pair : EntryMap)
	{
		FEntryDebugInfo& Info = OutEntries.Emplace_GetRef();
		Info.EntryName = Pair.Key;
		Info.EntryTypeName = Pair.Value->GetEntryTypeName();
		Info.Settings = Pair.Value->GetSettings();
		Info.BufferCapacity = Pair.Value->GetBufferCapacity();
		Info.bHasCommittedValue = Pair.Value->GetTimestampAtIndex(Pair.Value->GetExternalIndex()).IsValid();
	}
}

FString URollbackBlackboard::DescribeSizingPolicy(const EntrySettings& Settings)
{
	FString PolicyName = StaticEnum<EBlackboardSizingPolicy>()->GetNameStringByValue(static_cast<int64>(Settings.SizingPolicy));

	// The declared size is the only sizing input a reader can't infer from the policy name alone
	if (Settings.SizingPolicy == EBlackboardSizingPolicy::FixedDeclaredSize)
	{
		PolicyName += FString::Printf(TEXT("(%u)"), Settings.FixedSize);
	}

	return PolicyName;
}

FString URollbackBlackboard::GetEntryManifestDebugText() const
{
	TArray<FEntryDebugInfo> Entries;
	GetEntryDebugInfo(Entries);

	FString Description;
	for (const FEntryDebugInfo& Entry : Entries)
	{
		if (!Description.IsEmpty())
		{
			Description += TEXT("\n");
		}

		Description += FString::Printf(TEXT("Entry '%s' Type=%s Capacity=%u Committed=%s Sizing=%s Persistence=%s Rollback=%s"),
			*Entry.EntryName.ToString(),
			*Entry.EntryTypeName.ToString(),
			Entry.BufferCapacity,
			Entry.bHasCommittedValue ? TEXT("yes") : TEXT("no"),
			*DescribeSizingPolicy(Entry.Settings),
			*StaticEnum<EBlackboardPersistencePolicy>()->GetNameStringByValue(static_cast<int64>(Entry.Settings.PersistencePolicy)),
			*StaticEnum<EBlackboardRollbackPolicy>()->GetNameStringByValue(static_cast<int64>(Entry.Settings.RollbackPolicy)));
	}

	return Description;
}

bool URollbackBlackboard::CaptureEntrySnapshot(FName EntryName, bool bIncludeAllSlots, FEntrySnapshot& OutSnapshot) const
{
	const BlackboardEntryBase* Entry = FindEntry(EntryName);
	if (Entry == nullptr)
	{
		return false;
	}

	OutSnapshot = FEntrySnapshot();
	OutSnapshot.EntryName = EntryName;
	OutSnapshot.EntryTypeName = Entry->GetEntryTypeName();
	OutSnapshot.bIsPredictionInProgress = IsPredictionInProgress();

	const bool bCanReadInProgress = !IsSimulationInProgress() || IsInSimulationThread() || (InRollbackThreadId.load(std::memory_order_relaxed) == FPlatformTLS::GetCurrentThreadId());
	const uint32 CommittedIndex = Entry->GetExternalIndex();
	const uint32 CommittedSlotIndex = Entry->GetExternalSlotIndex();
	const uint32 InProgressIndex = Entry->GetInternalIndex();
	const uint32 InProgressSlotIndex = Entry->GetInternalSlotIndex();
	const EntryTimeStamp& CommittedTimestamp = Entry->GetTimestampAtIndex(CommittedIndex);
	const EntryTimeStamp& InProgressTimestamp = Entry->GetTimestampAtIndex(InProgressIndex);

	OutSnapshot.CommittedSlot.SlotIndex = CommittedSlotIndex;
	OutSnapshot.CommittedSlot.Frame = CommittedTimestamp.Frame;
	OutSnapshot.CommittedSlot.TimeMs = CommittedTimestamp.TimeMs;
	OutSnapshot.CommittedSlot.bIsValid = CommittedTimestamp.IsValid();
	OutSnapshot.CommittedSlot.bIsCommitted = true;
	if (OutSnapshot.CommittedSlot.bIsValid)
	{
		OutSnapshot.CommittedSlot.ValueDescription = Entry->DescribeValueAtIndex(CommittedIndex);
	}

	OutSnapshot.InProgressSlot.SlotIndex = InProgressSlotIndex;
	OutSnapshot.InProgressSlot.Frame = InProgressTimestamp.Frame;
	OutSnapshot.InProgressSlot.TimeMs = InProgressTimestamp.TimeMs;
	OutSnapshot.InProgressSlot.bIsValid = InProgressTimestamp.IsValid();
	OutSnapshot.InProgressSlot.bIsInProgress = true;
	OutSnapshot.InProgressSlot.bIsReadable = bCanReadInProgress;
	if (OutSnapshot.InProgressSlot.bIsValid && OutSnapshot.InProgressSlot.bIsReadable)
	{
		OutSnapshot.InProgressSlot.ValueDescription = Entry->DescribeValueAtIndex(InProgressIndex);
	}

	const uint32 BufferCapacity = Entry->GetBufferCapacity();
	OutSnapshot.bHasPredictiveSlot = true;
	OutSnapshot.PredictiveSlot.SlotIndex = BufferCapacity;
	OutSnapshot.PredictiveSlot.bIsPredictive = true;

	const bool bIsPredictionThread = IsInPredictionThread();
	const bool bHasPredictiveAccess = bIsPredictionThread || PredictionSeriesLock.TryReadLock();
	OutSnapshot.PredictiveSlot.bIsReadable = bHasPredictiveAccess;
	if (bHasPredictiveAccess)
	{
		const EntryTimeStamp& PredictiveTimestamp = Entry->GetPredictiveTimestamp();
		OutSnapshot.PredictiveSlot.Frame = PredictiveTimestamp.Frame;
		OutSnapshot.PredictiveSlot.TimeMs = PredictiveTimestamp.TimeMs;
		OutSnapshot.PredictiveSlot.bIsValid = PredictiveTimestamp.IsValid();
		if (OutSnapshot.PredictiveSlot.bIsValid)
		{
			OutSnapshot.PredictiveSlot.ValueDescription = Entry->DescribePredictiveValue();
		}

		if (!bIsPredictionThread)
		{
			PredictionSeriesLock.ReadUnlock();
		}
	}
	else
	{
		OutSnapshot.bIsPredictionInProgress = true;
	}

	if (!bIncludeAllSlots)
	{
		return true;
	}

	OutSnapshot.Slots.Reserve(BufferCapacity + 1);
	for (uint32 SlotIndex = 0; SlotIndex < BufferCapacity; ++SlotIndex)
	{
		const EntryTimeStamp& Timestamp = Entry->GetTimestampAtIndex(SlotIndex);
		FSnapshotSlot& Slot = OutSnapshot.Slots.Emplace_GetRef();
		Slot.SlotIndex = SlotIndex;
		Slot.Frame = Timestamp.Frame;
		Slot.TimeMs = Timestamp.TimeMs;
		Slot.bIsValid = Timestamp.IsValid();
		Slot.bIsCommitted = SlotIndex == CommittedSlotIndex;
		Slot.bIsInProgress = SlotIndex == InProgressSlotIndex;
		Slot.bIsReadable = !Slot.bIsInProgress || bCanReadInProgress;
		if (Slot.bIsValid && Slot.bIsReadable)
		{
			Slot.ValueDescription = Entry->DescribeValueAtIndex(SlotIndex);
		}
	}

	FSnapshotSlot& PredictiveSlot = OutSnapshot.Slots.Emplace_GetRef();
	PredictiveSlot = OutSnapshot.PredictiveSlot;

	return true;
}

FString URollbackBlackboard::GetEntrySnapshotDebugText(FName EntryName, bool bIncludeAllSlots) const
{
	FEntrySnapshot Snapshot;
	if (!CaptureEntrySnapshot(EntryName, bIncludeAllSlots, Snapshot))
	{
		return FString::Printf(TEXT("Entry '%s' was not found."), *EntryName.ToString());
	}

	return FormatEntrySnapshotDebugText(Snapshot, bIncludeAllSlots);
}

FString URollbackBlackboard::FormatEntrySnapshotDebugText(const FEntrySnapshot& Snapshot, bool bIncludeAllSlots)
{
	// Slot naming and contents are formatted identically for the named views and the full slot list
	const auto DescribeSlotName = [](const FSnapshotSlot& Slot)
	{
		return Slot.bIsPredictive ? FString::Printf(TEXT("Slot %u (Prediction)"), Slot.SlotIndex) : FString::Printf(TEXT("Slot %u"), Slot.SlotIndex);
	};

	const auto DescribeSlotContents = [](const FSnapshotSlot& Slot, const FString& Tags)
	{
		if (!Slot.bIsReadable)
		{
			return Slot.bIsPredictive
				? FString(TEXT("Not read (prediction in progress)"))
				: FString(TEXT("Unavailable (concurrent write)"));
		}

		if (!Slot.bIsValid)
		{
			return FString(TEXT("Invalid"));
		}

		return FString::Printf(TEXT("Frame=%u, TimeMs=%.3f, %sValue=%s"), Slot.Frame, Slot.TimeMs, *Tags, *Slot.ValueDescription);
	};

	const auto AppendNamedSlot = [&DescribeSlotName, &DescribeSlotContents](FString& OutText, const TCHAR* Label, const FSnapshotSlot& Slot)
	{
		OutText += FString::Printf(TEXT("\n  %s: %s, %s"), Label, *DescribeSlotName(Slot), *DescribeSlotContents(Slot, FString()));
	};

	FString Description = FString::Printf(TEXT("Entry '%s' Type=%s"), *Snapshot.EntryName.ToString(), *Snapshot.EntryTypeName.ToString());
	AppendNamedSlot(Description, TEXT("Committed"), Snapshot.CommittedSlot);

	// The in-progress view is only worth reporting separately while it has advanced past the committed slot
	const bool bIsInProgressSlotSeparate = Snapshot.InProgressSlot.SlotIndex != Snapshot.CommittedSlot.SlotIndex;
	if (bIsInProgressSlotSeparate)
	{
		AppendNamedSlot(Description, TEXT("In-progress"), Snapshot.InProgressSlot);
	}

	if (Snapshot.bHasPredictiveSlot)
	{
		AppendNamedSlot(Description, Snapshot.bIsPredictionInProgress ? TEXT("Predicted (in-progress)") : TEXT("Predicted (inactive)"), Snapshot.PredictiveSlot);
	}

	if (bIncludeAllSlots)
	{
		Description += TEXT("\n  All slots:");
		for (const FSnapshotSlot& Slot : Snapshot.Slots)
		{
			FString Tags;
			if (Slot.bIsCommitted)
			{
				Tags += TEXT("Committed, ");
			}
			if (Slot.bIsInProgress && bIsInProgressSlotSeparate)
			{
				Tags += TEXT("In-progress, ");
			}

			Description += FString::Printf(TEXT("\n    %s: %s"), *DescribeSlotName(Slot), *DescribeSlotContents(Slot, Tags));
		}
	}

	return Description;
}

void URollbackBlackboard::BeginSimulationFrame(const FMoverTimeStep& PendingTimeStep)
{
	check(!bIsSimulationInProgress && !bIsRollbackInProgress);
	InProgressSimFrameThreadId = FPlatformTLS::GetCurrentThreadId();
	bIsSimulationInProgress = true;
	bIsResimulating = PendingTimeStep.bIsResimulating;

	InProgressSimTimeStamp.TimeMs = PendingTimeStep.BaseSimTimeMs;
	InProgressSimTimeStamp.Frame = PendingTimeStep.ServerFrame;
}

void URollbackBlackboard::EndSimulationFrame()
{
	check(bIsSimulationInProgress && (InProgressSimFrameThreadId == FPlatformTLS::GetCurrentThreadId()));
	bIsResimulating = false;
	InProgressSimFrameThreadId = 0;

	// TODO: need some kind of lock so we wait on any in-progress operations before advancing the CurrentSimTimeStamp
	CurrentSimTimeStamp = InProgressSimTimeStamp;


	// TODO: could we skip this if no "set" operations occurred? Consider different policies, like change-every-frame entries

	for (const TPair<FName, TUniquePtr<BlackboardEntryBase>>& KVP : EntryMap)
	{
		KVP.Value->OnFrameCommitted();
	}

	bIsSimulationInProgress.store(false, std::memory_order_release);
}


void URollbackBlackboard::BeginRollback(const FMoverTimeStep& NewBaseTimeStep)
{
	check(!bIsSimulationInProgress && !bIsRollbackInProgress);
	InRollbackThreadId = FPlatformTLS::GetCurrentThreadId();
	bIsRollbackInProgress = true;

	UE_LOGF(LogMover, Verbose, "Blackboard begin rollback. From Sim F %i / T %.3f -> F %i / T %.3f", 
		CurrentSimTimeStamp.Frame, CurrentSimTimeStamp.TimeMs, NewBaseTimeStep.ServerFrame, NewBaseTimeStep.BaseSimTimeMs);

	// TODO: Need locking mechanism

	const EntryTimeStamp NewBaseTimeStamp((double)NewBaseTimeStep.BaseSimTimeMs, NewBaseTimeStep.ServerFrame);

	for (const TPair<FName, TUniquePtr<BlackboardEntryBase>>& KVP : EntryMap)
	{
		KVP.Value->RollBack(NewBaseTimeStamp.Frame);
	}

	// As the rollback occurs, we need to pull back the timestamps to match
	CurrentSimTimeStamp = InProgressSimTimeStamp = NewBaseTimeStamp;
}

void URollbackBlackboard::EndRollback()
{
	check (bIsRollbackInProgress && (InRollbackThreadId == FPlatformTLS::GetCurrentThreadId()));

	// Commits the writes made during the rollback (a mode change it caused, for example), as the end of a simulation frame does.
	// A rollback may be followed by another one with no simulation frame in between, and rolling an entry back requires it committed.
	for (const TPair<FName, TUniquePtr<BlackboardEntryBase>>& KVP : EntryMap)
	{
		KVP.Value->OnFrameCommitted();
	}

	bIsRollbackInProgress = false;
	InRollbackThreadId = 0;
}

void URollbackBlackboard::BeginPrediction()
{
	check(BufferFlags & ERollbackBufferFlags::Prediction);
	check(InPredictionThreadId != FPlatformTLS::GetCurrentThreadId()); // if we're trying to re-enter from the same thread, we may wait forever so catch any asymmetric Begin*** calls

	PredictionSeriesLock.WriteLock();

	InPredictionThreadId = FPlatformTLS::GetCurrentThreadId();

	// Until the first predicted frame begins, the prediction reads and writes at the time of the step it starts from
	InProgressPredictionTimeStamp = InProgressSimTimeStamp;
}

void URollbackBlackboard::BeginPredictionFrame(const FMoverTimeStep& PendingTimeStep)
{
	if (!ensureMsgf(IsInPredictionThread(), TEXT("Call BeginPrediction before iterating any BeginPredictionFrame calls")))
	{
		return;
	}

	// Predictive reads and writes use the predicted frame's time, so their persistence checks and write times match
	// what a step at that time would see
	InProgressPredictionTimeStamp = EntryTimeStamp(PendingTimeStep.BaseSimTimeMs, PendingTimeStep.ServerFrame);
}

void URollbackBlackboard::EndPrediction()
{
	if (!ensureMsgf(IsInPredictionThread(), TEXT("Call BeginPrediction before EndPrediction for symmetry")))
	{
		return;
	}

	for (const TPair<FName, TUniquePtr<BlackboardEntryBase>>& KVP : EntryMap)
	{
		KVP.Value->InvalidatePredictiveState();
	}

	InPredictionThreadId = 0;
	PredictionSeriesLock.WriteUnlock();
}

bool URollbackBlackboard::IsInSimulationThread() const
{
	return (InProgressSimFrameThreadId == FPlatformTLS::GetCurrentThreadId());
}

bool URollbackBlackboard::IsInPredictionThread() const
{
	return (InPredictionThreadId == FPlatformTLS::GetCurrentThreadId());
}

