// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "InputAction.h"
#include "InputActionValue.h"
#include "InputKeyEventArgs.h"
#include "InputTriggers.h"
#include "RenderAsyncPlayerInputState.h"
#include "Templates/SharedPointer.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <atomic>

class UEnhancedInputComponent;
class UEnhancedInputLocalPlayerSubsystem;
class URenderAsyncPlayerInputMirror;
struct FEnhancedInputAsyncListenerRegistration;

namespace UE::RenderAsyncPlayerInput::Private
{
	/** One translated event the player's consumers handed over, waiting for the frame's evaluation. */
	struct FStagedInput
	{
		/** Where the event stands in the stream: its capture time, or for a game-thread flush the game's cut. */
		uint64 Cycles = 0;

		/** The fixed tie-break between events with the same capture time: Platform before Game. */
		EInputEventChannel Channel = EInputEventChannel::Platform;

		bool bFlush = false;

		/** A later sample of the same analog axis is evaluated together with this one, which is then not applied. */
		bool bSuperseded = false;

		FInputKeyEventArgs Args;
	};

	/** Where a predicted state sits in a player's frame bytes. */
	struct FStateSlot
	{
		TSharedPtr<FPredictedStateStorage> Storage;
		int32 Size = 0;
		int32 Offset = 0;
		/** True if at least one continuous State binding mutates this slot (and therefore writes Presented). */
		bool bHasStateBindings = false;
	};

	enum class EPredictedBindingMode : uint8
	{
		/** Continuous state: re-folded from PublishedCutCycles on every rendered frame. */
		State,
		/** Discrete one-shot presentation event: dispatched at most once per batch sequence on RT. */
		Event,
	};

	/** A predicted binding as one player's frame runs it. Completely UObject-free during execution. */
	struct FPlayerBinding
	{
		int32 Slot = INDEX_NONE;
		EPredictedBindingMode Mode = EPredictedBindingMode::State;
		EPredictedInputKind InputKind = EPredictedInputKind::Delta;
		ETriggerEvent TriggerEvent = ETriggerEvent::None;
		FPredictedStateHandlerErased StateHandler;
		FPredictedEventHandlerErased EventHandler;

		/** For Event bindings: monotonic batch sequence of the newest event already dispatched on RT. */
		uint64 LastDispatchedSequence = 0;
		// Triggered may be delivered every evaluation while held. Emit only the rising edge.
		bool bTriggeredLastBatch = false;
		bool bTriggeredThisBatch = false;
	};

	/** How a sample was evaluated: an impulse/edge, or a held rate value from the second pass. */
	enum class ESampleKind : uint8
	{
		Impulse,
		Hold,
	};

	/** One firing of a predicted binding in one evaluation of the mirror. */
	struct FSample
	{
		int32 Binding = INDEX_NONE;
		ESampleKind Kind = ESampleKind::Impulse;
		ETriggerEvent TriggerEvent = ETriggerEvent::None;
		FInputActionValue Value;
	};

	/** The evaluations of one capture time, and the samples they wrote. */
	struct FBatch
	{
		uint64 Sequence = 0;
		/** Monotonic evaluation timestamp (clamped to LastEvaluationCycles) used for continuous fold intervals. */
		uint64 Cycles = 0;
		/** Unclamped hardware capture timestamp of the batch's source event(s), forwarded to EventCycles. */
		uint64 CaptureCycles = 0;
		int32 FirstSample = 0;
		int32 NumSamples = 0;
	};

	/** What a Triggered Rate state binding holds over a stretch of time: the value of its last hold sample. */
	struct FHeld
	{
		bool bHeld = false;
		FInputActionValue Value;
	};

	/**
	 * One local player of the render lane. Owned by the lane through a shared reference, so a capture binding can
	 * name it without a lookup.
	 *
	 * Config (Subsystem, Capture, Bindings, Slots, NumStateBytes): game thread, changed under the lane's frame lock,
	 * read by the frame under that lock (with TryLock on RT).
	 * Publish: lock-free triple buffer per FPredictedStateStorage + atomic cut timestamps.
	 * Frame state: the lane driver's thread under the lane's frame lock; the game thread resets it under that lock.
	 */
	class FRenderAsyncLocalPlayerInput
	{
	public:
		/** Maximum batches kept for a publish that does not come (a hitch): beyond it the oldest count as consumed. */
		static constexpr int32 MaxBatches = 2048;

		/**
		 * Axis-only backlog target. Digital transitions and flushes split batches. Event bindings
		 * retain each capture time. Excess evaluations stay queued for the following subframe.
		 */
		static constexpr int32 MaxBatchesPerFrame = 8;

		/** Game thread, under the lane's frame lock. */
		void ResetFrameState();
		void RemapHistory(TConstArrayView<uint64> PreviousIds, TConstArrayView<FPlayerBinding> PreviousBindings);

		/** The next frame evaluates once without events, so what is held is known again. Under the lane's frame lock. */
		void RequestHeldEvaluation()
		{
			bEvaluateHeld = true;
		}

		/** Capture binding: one firing of binding BindingIndex. Recorded only inside EvaluateAt. */
		void RecordSample(int32 BindingIndex, const FInputActionInstance& Instance);

		/** Lane driver thread, while the listener drains this player's consumers: one key event. */
		void StageKeyEvent(EInputEventChannel Channel, const FInputKeyEventArgs& Args);

		/** Lane driver thread, while the listener drains this player's consumers: a flush. */
		void StageFlush(EInputEventChannel Channel, uint64 EventTimestamp, bool bFromGameThread);

		/** Lane driver thread, under the listener's evaluation lock: evaluate staged input up to DrainCycles. */
		void Evaluate(FEnhancedInputAsyncListenerRegistration& Registration, uint64 DrainCycles, bool bGamePaused, double SecondsPerCycle);

		/**
		 * Lane driver thread, outside the evaluation lock and without needing the GC lock:
		 * dispatches one-shot Event bindings (independent of the cut, against immutable published eligibility)
		 * and folds continuous State bindings over (CutCycles, FrameReadCycles] into Presented snapshots.
		 */
		void Present(double SecondsPerCycle);

		/** Game thread: publishes every bound state's storage with a shared monotonic generation and cut timestamp. */
		void Publish(uint64 CutCycles);

#if WITH_DEV_AUTOMATION_TESTS
		/** Tests only: the evaluated input, so a test can present the same input against different publishes. */
		struct FFrameStateForTests
		{
			TArray<FBatch> Batches;
			TArray<FSample> Samples;
			TArray<FHeld> HeldAtCut;
			uint64 LastEvaluationCycles = 0;
		};

		FFrameStateForTests SaveFrameStateForTests() const;
		void RestoreFrameStateForTests(const FFrameStateForTests& State);

		/** Tests only: the frames present up to this time instead of the drain's. 0 restores the drain's. */
		void SetReadCyclesOverrideForTests(uint64 InCycles)
		{
			ReadCyclesOverrideForTests = InCycles;
		}

		/** Tests only: the flushes the frames have taken in. */
		int32 GetNumFlushesForTests() const
		{
			return NumFlushesForTests;
		}

		/** Tests only: the passes over the input stack the frames have made. */
		int32 GetNumPassesForTests() const
		{
			return NumPassesForTests;
		}
#endif

		// Config.
		TWeakObjectPtr<UEnhancedInputLocalPlayerSubsystem> Subsystem;
		UEnhancedInputComponent* Capture = nullptr;
		TArray<FPlayerBinding> Bindings;
		TArray<uint64> BindingIds;
		TArray<FStateSlot> Slots;
		int32 NumStateBytes = 0;

	private:
		/** Hands the staged events [Begin, End) to the mirror, in order. */
		void ApplyStaged(URenderAsyncPlayerInputMirror& Mirror, int32 Begin, int32 End);

		void EvaluateAt(URenderAsyncPlayerInputMirror& Mirror, FEnhancedInputAsyncListenerRegistration& Registration, uint64 Cycles, uint64 CaptureCycles, bool bGamePaused, double SecondsPerCycle);

		/** Drops the batches at or before CutCycles; the last one dropped says what is held at the cut. */
		void DropThrough(uint64 CutCycles);

		void CallStateHandler(int32 BindingIndex, const FInputActionValue& Value, ETriggerEvent TriggerEvent, float DeltaTime, uint64 EventCycles, uint64 EventSequence, bool bIsDelta);
		void CallEventHandler(int32 BindingIndex, uint64 EventCycles, uint64 EventSequence, const FInputActionValue& Value, ETriggerEvent TriggerEvent);
		void RunHeld(uint64 BeginCycles, uint64 EndCycles, double SecondsPerCycle);

		// Lock-free published cut timestamps for StageFlush.
		std::atomic<uint64> PublishedCutCycles { 0 };
		std::atomic<uint64> PreviousPublishedCutCycles { 0 };

		/** Game thread only: monotonic publication generation shared across all slots of this player. */
		uint64 NextPublishGeneration = 1;

		// Frame state.
		TArray<FStagedInput> Staged;
		TArray<FBatch> Batches;
		TArray<FSample> Samples;
		TArray<FHeld> HeldAtCut;
		TArray<FHeld> Held;
		TArray<bool> SlotValidInFrame;
		TArray<uint8, TAlignedHeapAllocator<16>> PublishedBaselineBytes;
		TArray<uint8, TAlignedHeapAllocator<16>> FrameBytes;
		uint64 LastEvaluationCycles = 0;
		uint64 FrameReadCycles = 0;
		ESampleKind RecordingKind = ESampleKind::Impulse;

		/** True only while EvaluateAt evaluates the mirror. */
		bool bRecording = false;

		bool bEvaluateHeld = false;

		/** Where the frame dropped batches itself for lack of a publish: no older cut applies. */
		uint64 ForcedCutCycles = 0;

#if WITH_DEV_AUTOMATION_TESTS
		uint64 ReadCyclesOverrideForTests = 0;
		int32 NumFlushesForTests = 0;
		int32 NumPassesForTests = 0;
#endif
	};
}
