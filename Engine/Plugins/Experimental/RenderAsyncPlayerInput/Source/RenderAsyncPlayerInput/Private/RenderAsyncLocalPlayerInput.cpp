// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncLocalPlayerInput.h"

#include "Algo/StableSort.h"
#include "EnhancedInputAsyncListener.h"
#include "EnhancedInputComponent.h"
#include "HAL/UnrealMemory.h"
#include "InputCoreTypes.h"
#include "Math/UnrealMathUtility.h"
#include "RenderAsyncPlayerInputMirror.h"
#include "Templates/Casts.h"
#include "Templates/Tuple.h"
#include "Templates/UnrealTemplate.h"

namespace UE::RenderAsyncPlayerInput::Private
{
	/** A sample of an axis that reports an absolute position (a stick, a trigger), not a mouse delta. */
	static bool IsAbsoluteAxisSample(const FStagedInput& Input)
	{
		if (Input.bFlush || Input.Args.Event != IE_Axis)
		{
			return false;
		}
		const FKey& Key = Input.Args.Key;
		return !Key.IsMouseButton()
			&& Key != EKeys::MouseX
			&& Key != EKeys::MouseY
			&& Key != EKeys::Mouse2D
			&& Key != EKeys::MouseWheelAxis;
	}

	void FRenderAsyncLocalPlayerInput::ResetFrameState()
	{
		// Staged events stay: not evaluated yet, they still belong to the mirror, a release among them too.
		Batches.Reset();
		Samples.Reset();
		HeldAtCut.Init(FHeld(), Bindings.Num());
		Held.Init(FHeld(), Bindings.Num());
		SlotValidInFrame.Init(false, Slots.Num());
		PublishedBaselineBytes.SetNumZeroed(NumStateBytes, EAllowShrinking::No);
		FrameBytes.SetNumZeroed(NumStateBytes, EAllowShrinking::No);
		for (FPlayerBinding& Binding : Bindings)
		{
			Binding.LastDispatchedSequence = 0;
			Binding.bTriggeredLastBatch = false;
		}
		LastEvaluationCycles = 0;
		FrameReadCycles = 0;
		ForcedCutCycles = 0;
		RecordingKind = ESampleKind::Impulse;
		bRecording = false;
		bEvaluateHeld = true;
	}

	void FRenderAsyncLocalPlayerInput::RemapHistory(TConstArrayView<uint64> PreviousIds, TConstArrayView<FPlayerBinding> PreviousBindings)
	{
		if (PreviousIds.IsEmpty())
		{
			ResetFrameState();
			return;
		}

		// Reconfiguration holds FrameLock. Only stable IDs survive a capture component replacement.
		TArray<FHeld> PreviousHeld = MoveTemp(HeldAtCut);
		HeldAtCut.Init(FHeld(), Bindings.Num());
		TArray<int32> NewIndices;
		for (int32 Old = 0; Old < PreviousIds.Num(); ++Old)
		{
			const int32 NewIndex = BindingIds.IndexOfByKey(PreviousIds[Old]);
			NewIndices.Add(NewIndex);
			if (NewIndex != INDEX_NONE)
			{
				HeldAtCut[NewIndex] = PreviousHeld[Old];
				Bindings[NewIndex].LastDispatchedSequence = PreviousBindings[Old].LastDispatchedSequence;
				Bindings[NewIndex].bTriggeredLastBatch = PreviousBindings[Old].bTriggeredLastBatch;
			}
		}
		// Keep batch offsets intact. Removed samples are ignored until their cut is retired.
		for (FSample& Sample : Samples)
		{
			Sample.Binding = NewIndices.IsValidIndex(Sample.Binding) ? NewIndices[Sample.Binding] : INDEX_NONE;
		}
		Held.Init(FHeld(), Bindings.Num());
		SlotValidInFrame.Init(false, Slots.Num());
		PublishedBaselineBytes.SetNumZeroed(NumStateBytes, EAllowShrinking::No);
		FrameBytes.SetNumZeroed(NumStateBytes, EAllowShrinking::No);
	}

	void FRenderAsyncLocalPlayerInput::RecordSample(const int32 BindingIndex, const FInputActionInstance& Instance)
	{
		if (!bRecording || !Bindings.IsValidIndex(BindingIndex))
		{
			return;
		}

		FPlayerBinding& Binding = Bindings[BindingIndex];
		const ETriggerEvent Event = Instance.GetTriggerEvent();
		if (Binding.Mode == EPredictedBindingMode::Event && Event == ETriggerEvent::Triggered)
		{
			if (RecordingKind == ESampleKind::Hold || Binding.bTriggeredThisBatch)
			{
				return;
			}
			Binding.bTriggeredThisBatch = true;
			if (Binding.bTriggeredLastBatch)
			{
				return;
			}
		}

		// Tag a sample Hold ONLY for Triggered Rate state bindings during the hold pass. Any edge that occurs in the
		// hold pass (e.g. Completed / Canceled when a delta or Pressed action finishes) stays Impulse so it is never swallowed.
		const bool bIsHoldSample = RecordingKind == ESampleKind::Hold
			&& Event == ETriggerEvent::Triggered
			&& Binding.Mode == EPredictedBindingMode::State
			&& Binding.InputKind == EPredictedInputKind::Rate;

		FSample& Sample = Samples.AddDefaulted_GetRef();
		Sample.Binding = BindingIndex;
		Sample.Kind = bIsHoldSample ? ESampleKind::Hold : ESampleKind::Impulse;
		Sample.TriggerEvent = Event;
		Sample.Value = Instance.GetValue();
		++Batches.Last().NumSamples;
	}

	void FRenderAsyncLocalPlayerInput::StageKeyEvent(const EInputEventChannel Channel, const FInputKeyEventArgs& Args)
	{
		FStagedInput& Input = Staged.AddDefaulted_GetRef();
		Input.Cycles = Args.EventTimestamp;
		Input.Channel = Channel;
		Input.Args = Args;
	}

	void FRenderAsyncLocalPlayerInput::StageFlush(const EInputEventChannel Channel, const uint64 EventTimestamp, const bool bFromGameThread)
	{
		FStagedInput& Input = Staged.AddDefaulted_GetRef();
		Input.Cycles = EventTimestamp;
		Input.Channel = Channel;
		Input.bFlush = true;

		if (bFromGameThread)
		{
			const uint64 CurrentCut = PublishedCutCycles.load(std::memory_order_acquire);
			const uint64 PrevCut = PreviousPublishedCutCycles.load(std::memory_order_acquire);
			if (CurrentCut != 0 && CurrentCut <= EventTimestamp)
			{
				Input.Cycles = CurrentCut;
			}
			else if (PrevCut != 0 && PrevCut <= EventTimestamp)
			{
				Input.Cycles = PrevCut;
			}
		}
	}

	void FRenderAsyncLocalPlayerInput::Evaluate(FEnhancedInputAsyncListenerRegistration& Registration, const uint64 DrainCycles, const bool bGamePaused, const double SecondsPerCycle)
	{
		URenderAsyncPlayerInputMirror* Mirror = Cast<URenderAsyncPlayerInputMirror>(Registration.PlayerInput);
		if (Mirror == nullptr)
		{
			return;
		}

		const uint64 ReadCycles = FMath::Max(DrainCycles, LastEvaluationCycles);

		// One stream order: capture time, then channel. Stable, so each channel keeps its own order.
		Algo::StableSort(Staged,
			[](const FStagedInput& A, const FStagedInput& B)
			{
				return A.Cycles != B.Cycles ? A.Cycles < B.Cycles : A.Channel < B.Channel;
			});

		int32 NumTaken = 0;
		int32 NumCaptureTimes = 0;
		while (NumTaken < Staged.Num() && Staged[NumTaken].Cycles <= ReadCycles)
		{
			if (NumTaken == 0 || Staged[NumTaken].Cycles != Staged[NumTaken - 1].Cycles)
			{
				++NumCaptureTimes;
			}
			++NumTaken;
		}

		// A threshold on an analog mapping can itself trigger a one-shot action.
		// Never merge different arrival times when a player has event bindings.
		const bool bHasEvents = Bindings.ContainsByPredicate([](const FPlayerBinding& Binding)
		{
			return Binding.Mode == EPredictedBindingMode::Event;
		});
		const int32 NumCaptureTimesInFirstBatch = bHasEvents ? 1 : FMath::Max(1, NumCaptureTimes - MaxBatchesPerFrame + 1);

		// Coalesce axis backlog only. A button transition or flush is an ordering barrier,
		// including multiple transitions carrying the same device timestamp.
		const auto IsBarrier = [](const FStagedInput& Input)
		{
			return Input.bFlush || Input.Args.Event != IE_Axis;
		};
		constexpr int32 MaxEvaluations = 128;
		int32 Begin = 0;
		int32 Evaluations = 0;
		while (Begin < NumTaken && Evaluations++ < MaxEvaluations)
		{
			int32 NumCaptureTimesLeft = Begin == 0 ? NumCaptureTimesInFirstBatch : 1;
			int32 End = Begin;
			while (End < NumTaken)
			{
				if (End != Begin && (IsBarrier(Staged[Begin]) || IsBarrier(Staged[End])))
				{
					break;
				}
				const bool bNewCaptureTime = End == Begin || Staged[End].Cycles != Staged[End - 1].Cycles;
				if (bNewCaptureTime && NumCaptureTimesLeft-- == 0)
				{
					break;
				}
				++End;
			}

			ApplyStaged(*Mirror, Begin, End);
			const uint64 RawCaptureCycles = Staged[End - 1].Cycles;
			EvaluateAt(*Mirror, Registration, FMath::Max(RawCaptureCycles, LastEvaluationCycles), Staged[Begin].bFlush ? 0 : RawCaptureCycles, bGamePaused, SecondsPerCycle);
			Begin = End;
		}
		// Leave any excess edges queued for the next drain.
		Staged.RemoveAt(0, Begin, EAllowShrinking::No);

		if (bEvaluateHeld && NumTaken == 0)
		{
			EvaluateAt(*Mirror, Registration, ReadCycles, 0, bGamePaused, SecondsPerCycle);
		}
		bEvaluateHeld = false;

		FrameReadCycles = Begin < NumTaken ? LastEvaluationCycles : ReadCycles;
#if WITH_DEV_AUTOMATION_TESTS
		if (ReadCyclesOverrideForTests != 0)
		{
			FrameReadCycles = ReadCyclesOverrideForTests;
		}
#endif

		if (Batches.Num() > MaxBatches)
		{
			ForcedCutCycles = Batches[Batches.Num() / 2].Cycles;
			DropThrough(ForcedCutCycles);
		}
	}

	void FRenderAsyncLocalPlayerInput::ApplyStaged(URenderAsyncPlayerInputMirror& Mirror, const int32 Begin, const int32 End)
	{
		if (Staged[Begin].Cycles != Staged[End - 1].Cycles)
		{
			TArray<TTuple<FKey, FInputDeviceId>, TInlineAllocator<8>> NewestSeen;
			for (int32 Index = End - 1; Index >= Begin; --Index)
			{
				FStagedInput& Input = Staged[Index];
				if (IsAbsoluteAxisSample(Input))
				{
					const TTuple<FKey, FInputDeviceId> Axis(Input.Args.Key, Input.Args.InputDevice);
					Input.bSuperseded = NewestSeen.Contains(Axis);
					if (!Input.bSuperseded)
					{
						NewestSeen.Add(Axis);
					}
				}
			}
		}

		for (int32 Index = Begin; Index < End; ++Index)
		{
			const FStagedInput& Input = Staged[Index];
			if (Input.bFlush)
			{
#if WITH_DEV_AUTOMATION_TESTS
				++NumFlushesForTests;
#endif
				Mirror.FlushPressedKeys();
			}
			else if (!Input.bSuperseded)
			{
				Mirror.InputKey(Input.Args);
			}
		}
	}

	void FRenderAsyncLocalPlayerInput::EvaluateAt(URenderAsyncPlayerInputMirror& Mirror, FEnhancedInputAsyncListenerRegistration& Registration, const uint64 Cycles, const uint64 CaptureCycles, const bool bGamePaused, const double SecondsPerCycle)
	{
		const float DeltaSeconds = LastEvaluationCycles != 0 && Cycles > LastEvaluationCycles
			? float(double(Cycles - LastEvaluationCycles) * SecondsPerCycle)
			: UE_SMALL_NUMBER;

		const int32 FirstSample = Samples.Num();
		FBatch& Batch = Batches.AddDefaulted_GetRef();
		// Keep IDs monotonic even when the route is recreated after a pause or input block.
		static std::atomic<uint64> NextSequence { 1 };
		Batch.Sequence = NextSequence.fetch_add(1, std::memory_order_relaxed);
		Batch.Cycles = Cycles;
		Batch.CaptureCycles = CaptureCycles;
		Batch.FirstSample = FirstSample;

		TGuardValue<bool> Recording(bRecording, true);

		RecordingKind = ESampleKind::Impulse;
		Mirror.ApplyContinuousInjections();
		Mirror.Tick(DeltaSeconds);
		Mirror.ProcessInputStack(ObjectPtrDecay(Registration.StackSnapshot), DeltaSeconds, bGamePaused);
#if WITH_DEV_AUTOMATION_TESTS
		++NumPassesForTests;
#endif

		// Only Triggered Rate state bindings need the second pass to determine what value remains held.
		bool bAnyTriggeredRate = false;
		for (int32 SampleIndex = FirstSample; SampleIndex < Samples.Num() && !bAnyTriggeredRate; ++SampleIndex)
		{
			const FSample& Sample = Samples[SampleIndex];
			if (Sample.TriggerEvent == ETriggerEvent::Triggered && Bindings.IsValidIndex(Sample.Binding))
			{
				const FPlayerBinding& Binding = Bindings[Sample.Binding];
				bAnyTriggeredRate = Binding.Mode == EPredictedBindingMode::State && Binding.InputKind == EPredictedInputKind::Rate;
			}
		}

		if (bAnyTriggeredRate)
		{
			RecordingKind = ESampleKind::Hold;
			Mirror.ApplyContinuousInjections();
			Mirror.Tick(UE_SMALL_NUMBER);
			Mirror.ProcessInputStack(ObjectPtrDecay(Registration.StackSnapshot), UE_SMALL_NUMBER, bGamePaused);
#if WITH_DEV_AUTOMATION_TESTS
			++NumPassesForTests;
#endif
		}

		for (FPlayerBinding& Binding : Bindings)
		{
			Binding.bTriggeredLastBatch = Binding.bTriggeredThisBatch;
			Binding.bTriggeredThisBatch = false;
		}
		LastEvaluationCycles = Cycles;
	}

	void FRenderAsyncLocalPlayerInput::DropThrough(const uint64 CutCycles)
	{
		int32 NumDropped = 0;
		while (NumDropped < Batches.Num() && Batches[NumDropped].Cycles <= CutCycles)
		{
			++NumDropped;
		}
		if (NumDropped == 0)
		{
			return;
		}

		const FBatch& LastDropped = Batches[NumDropped - 1];
		for (FHeld& Entry : HeldAtCut)
		{
			Entry = FHeld();
		}
		for (int32 SampleIndex = LastDropped.FirstSample; SampleIndex < LastDropped.FirstSample + LastDropped.NumSamples; ++SampleIndex)
		{
			const FSample& Sample = Samples[SampleIndex];
			if (Sample.Kind == ESampleKind::Hold && Bindings.IsValidIndex(Sample.Binding))
			{
				HeldAtCut[Sample.Binding] = FHeld{ true, Sample.Value };
			}
		}

		const int32 NumSamplesDropped = LastDropped.FirstSample + LastDropped.NumSamples;
		Samples.RemoveAt(0, NumSamplesDropped, EAllowShrinking::No);
		Batches.RemoveAt(0, NumDropped, EAllowShrinking::No);
		for (FBatch& Batch : Batches)
		{
			Batch.FirstSample -= NumSamplesDropped;
		}
	}

	void FRenderAsyncLocalPlayerInput::CallStateHandler(const int32 BindingIndex, const FInputActionValue& Value, const ETriggerEvent TriggerEvent,
		const float DeltaTime, const uint64 EventCycles, const uint64 EventSequence, const bool bIsDelta)
	{
		const FPlayerBinding& Binding = Bindings[BindingIndex];
		if (!SlotValidInFrame.IsValidIndex(Binding.Slot) || !SlotValidInFrame[Binding.Slot])
		{
			return;
		}
		const FStateSlot& Slot = Slots[Binding.Slot];
		if (!Slot.Storage.IsValid() || Slot.Storage->IsReleased())
		{
			return;
		}
		const FPredictedInputParams Params{ Value, TriggerEvent, DeltaTime, EventCycles, EventSequence, bIsDelta, /*bIsPredicted*/ true };
		Binding.StateHandler(Params, FrameBytes.GetData() + Slot.Offset);
	}

	void FRenderAsyncLocalPlayerInput::CallEventHandler(const int32 BindingIndex, const uint64 EventCycles, const uint64 EventSequence,
		const FInputActionValue& Value, const ETriggerEvent TriggerEvent)
	{
		FPlayerBinding& Binding = Bindings[BindingIndex];
		if (!SlotValidInFrame.IsValidIndex(Binding.Slot) || !SlotValidInFrame[Binding.Slot])
		{
			return;
		}
		const FStateSlot& Slot = Slots[Binding.Slot];
		if (!Slot.Storage.IsValid() || Slot.Storage->IsReleased())
		{
			return;
		}
		if (EventSequence <= Binding.LastDispatchedSequence)
		{
			return;
		}
		Binding.LastDispatchedSequence = EventSequence;
		// Event eligibility reads the immutable GT-published baseline, unaffected by earlier predicted state folds.
		const FPredictedInputParams Params{ Value, TriggerEvent, /*DeltaTime*/ 0.0f, EventCycles, EventSequence, /*bIsDelta*/ true, /*bIsPredicted*/ true };
		Binding.EventHandler(Params, PublishedBaselineBytes.GetData() + Slot.Offset);
	}

	void FRenderAsyncLocalPlayerInput::RunHeld(const uint64 BeginCycles, const uint64 EndCycles, const double SecondsPerCycle)
	{
		if (EndCycles <= BeginCycles)
		{
			return;
		}
		const float CoveredSeconds = float(double(EndCycles - BeginCycles) * SecondsPerCycle);
		for (int32 BindingIndex = 0; BindingIndex < Bindings.Num(); ++BindingIndex)
		{
			if (Held[BindingIndex].bHeld
				&& Bindings[BindingIndex].Mode == EPredictedBindingMode::State
				&& Bindings[BindingIndex].InputKind == EPredictedInputKind::Rate
				&& Bindings[BindingIndex].TriggerEvent == ETriggerEvent::Triggered)
			{
				CallStateHandler(BindingIndex, Held[BindingIndex].Value, ETriggerEvent::Triggered, CoveredSeconds, EndCycles, 0, /*bIsDelta*/ false);
			}
		}
	}

	void FRenderAsyncLocalPlayerInput::Present(const double SecondsPerCycle)
	{
		if (Slots.IsEmpty())
		{
			return;
		}

		// Pre-sized in ResetFrameState: zero heap allocations on the hot Present() path.
		FMemory::Memzero(SlotValidInFrame.GetData(), SlotValidInFrame.Num() * sizeof(bool));

		uint64 PublishedCut = 0;
		uint64 PublishedGeneration = 0;
		bool bAnySlotValid = false;
		for (int32 SlotIndex = 0; SlotIndex < Slots.Num(); ++SlotIndex)
		{
			const FStateSlot& Slot = Slots[SlotIndex];
			uint64 SlotCut = 0;
			uint64 SlotGen = 0;
			if (Slot.Storage.IsValid() && Slot.Storage->ReadPublished(PublishedBaselineBytes.GetData() + Slot.Offset, Slot.Size, SlotCut, SlotGen))
			{
				if (bAnySlotValid && (SlotCut != PublishedCut || SlotGen != PublishedGeneration))
				{
					// Game thread is mid-Publish across multiple slots of this player; skip this torn subframe cleanly.
					return;
				}
				PublishedCut = SlotCut;
				PublishedGeneration = SlotGen;
				SlotValidInFrame[SlotIndex] = true;
				bAnySlotValid = true;
			}
			else if (Slot.Storage.IsValid() && !Slot.Storage->IsReleased())
			{
				// A newly added slot has not received the first complete publication yet.
				return;
			}
		}
		if (!bAnySlotValid || PublishedCut == 0)
		{
			return;
		}

		// 1 - Dispatch one-shot Event bindings BEFORE DropThrough(CutCycles), deduplicated by monotonic Batch.Sequence.
		//     This ensures events captured at or before the published cut (or late-clamped events) are never silently dropped,
		//     while still firing at most once across multiple subframes against the immutable GT-published eligibility baseline.
		for (const FBatch& Batch : Batches)
		{
			if (Batch.Cycles > FrameReadCycles)
			{
				break;
			}
			for (int32 SampleIndex = Batch.FirstSample; SampleIndex < Batch.FirstSample + Batch.NumSamples; ++SampleIndex)
			{
				const FSample& Sample = Samples[SampleIndex];
				if (Batch.CaptureCycles != 0 && Sample.Kind == ESampleKind::Impulse
					&& Bindings.IsValidIndex(Sample.Binding)
					&& Bindings[Sample.Binding].Mode == EPredictedBindingMode::Event)
				{
					CallEventHandler(Sample.Binding, Batch.CaptureCycles, Batch.Sequence, Sample.Value, Sample.TriggerEvent);
				}
			}
		}

		// 2 - Fold continuous State bindings over (CutCycles, FrameReadCycles] onto a scratch copy of the published baseline.
		if (NumStateBytes > 0)
		{
			FMemory::Memcpy(FrameBytes.GetData(), PublishedBaselineBytes.GetData(), NumStateBytes);
		}

		const uint64 CutCycles = FMath::Max(PublishedCut, ForcedCutCycles);
		DropThrough(CutCycles);

		Held = HeldAtCut;
		uint64 CursorCycles = CutCycles;
		for (const FBatch& Batch : Batches)
		{
			if (Batch.Cycles > FrameReadCycles)
			{
				break;
			}

			RunHeld(CursorCycles, Batch.Cycles, SecondsPerCycle);
			CursorCycles = FMath::Max(CursorCycles, Batch.Cycles);

			for (FHeld& Entry : Held)
			{
				Entry = FHeld();
			}

			for (int32 SampleIndex = Batch.FirstSample; SampleIndex < Batch.FirstSample + Batch.NumSamples; ++SampleIndex)
			{
				const FSample& Sample = Samples[SampleIndex];
				if (!Bindings.IsValidIndex(Sample.Binding))
				{
					continue;
				}
				const FPlayerBinding& Binding = Bindings[Sample.Binding];
				if (Binding.Mode != EPredictedBindingMode::State)
				{
					continue;
				}

				if (Sample.Kind == ESampleKind::Hold)
				{
					Held[Sample.Binding] = FHeld{ true, Sample.Value };
				}
				else if (Binding.InputKind == EPredictedInputKind::Delta || Sample.TriggerEvent != ETriggerEvent::Triggered)
				{
					CallStateHandler(Sample.Binding, Sample.Value, Sample.TriggerEvent, /*DeltaTime*/ 0.0f, Batch.Cycles, Batch.Sequence, /*bIsDelta*/ true);
				}
			}
		}
		RunHeld(CursorCycles, FrameReadCycles, SecondsPerCycle);

		// Write lock-free presented snapshots ONLY for slots that were validly read in this frame.
		const uint64 StandsAtCycles = FMath::Max(CutCycles, FrameReadCycles);
		for (int32 SlotIndex = 0; SlotIndex < Slots.Num(); ++SlotIndex)
		{
			const FStateSlot& Slot = Slots[SlotIndex];
			if (SlotValidInFrame[SlotIndex] && Slot.bHasStateBindings && Slot.Storage.IsValid())
			{
				Slot.Storage->WritePresented(FrameBytes.GetData() + Slot.Offset, StandsAtCycles);
			}
		}
	}

	void FRenderAsyncLocalPlayerInput::Publish(const uint64 CutCycles)
	{
		const uint64 Generation = NextPublishGeneration++;
		for (const FStateSlot& Slot : Slots)
		{
			if (Slot.Storage.IsValid())
			{
				Slot.Storage->Publish(CutCycles, Generation);
			}
		}

		const uint64 Prev = PublishedCutCycles.load(std::memory_order_relaxed);
		if (CutCycles != Prev)
		{
			PreviousPublishedCutCycles.store(Prev, std::memory_order_release);
		}
		PublishedCutCycles.store(CutCycles, std::memory_order_release);
	}

#if WITH_DEV_AUTOMATION_TESTS
	FRenderAsyncLocalPlayerInput::FFrameStateForTests FRenderAsyncLocalPlayerInput::SaveFrameStateForTests() const
	{
		return FFrameStateForTests{ Batches, Samples, HeldAtCut, LastEvaluationCycles };
	}

	void FRenderAsyncLocalPlayerInput::RestoreFrameStateForTests(const FFrameStateForTests& State)
	{
		Batches = State.Batches;
		Samples = State.Samples;
		HeldAtCut = State.HeldAtCut;
		LastEvaluationCycles = State.LastEvaluationCycles;
	}
#endif
}
