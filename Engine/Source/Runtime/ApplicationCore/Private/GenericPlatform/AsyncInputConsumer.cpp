// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GenericPlatform/AsyncInputConsumer.h"

#include "Containers/Map.h"
#include "HAL/PlatformTLS.h"
#include "HAL/PlatformTime.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ScopeExit.h"
#include "Misc/TVariant.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace UE::AsyncInputConsumer::Private
{
	// Markers are created per consumer, each with its own timestamp. Device input is shared by all consumers.
	static bool IsInBandMarker(const FGenericPlatformInputEvent& Event)
	{
		return Event.Payload.IsType<FInputEventDeviceMappingChange>() || Event.Payload.IsType<FInputEventFlush>();
	}
}

FAsyncInputConsumer::FAsyncInputConsumer() = default;
FAsyncInputConsumer::~FAsyncInputConsumer() = default;

const TCHAR* FAsyncInputConsumer::GetConsumerName() const
{
	return TEXT("FAsyncInputConsumer");
}

void FAsyncInputConsumer::ClaimConsumerThread()
{
	// Enforce the MPSC consumer-thread invariant: only one thread may drain a given
	// handler. The first drain claims this thread; subsequent calls assert
	// they're on the same one. Without this guard, a future caller routing the drain
	// through a TaskGraph or a different worker thread would silently corrupt the queue
	// head (concurrent Dequeue from two threads on TQueue<...,Mpsc> is UB).
	const uint32 ThisThread = FPlatformTLS::GetCurrentThreadId();
	uint32 Expected = 0;
	if (!ConsumerThreadId.compare_exchange_strong(Expected, ThisThread, std::memory_order_acq_rel))
	{
		checkf(Expected == ThisThread,
			TEXT("FAsyncInputConsumer drained from thread %u after first being claimed by thread %u. ")
			TEXT("Each handler must be drained from exactly one thread."),
			ThisThread, Expected);
	}
}

void FAsyncInputConsumer::ResetConsumerThreadClaim()
{
	// Release-store so the claiming CAS in the next drain (potentially on another thread)
	// synchronizes-with everything the previous drain wrote. The caller guarantees no drain is
	// in flight when this is called - see the header contract.
	ConsumerThreadId.store(0, std::memory_order_release);
}

void FAsyncInputConsumer::DiscardQueuedEvents()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*FString::Printf(TEXT("%s::DiscardQueuedEvents"), GetConsumerName()));

	ClaimConsumerThread();

	uint64 NewestEventCycles = 0;

	// Empty the queue without dispatching. Each dequeued event is destroyed here (releasing any window
	// TSharedPtrs it holds) on this consumer's thread. Device mapping-change records still apply.
	FGenericPlatformInputEvent Event;
	while (EventQueue.Dequeue(Event))
	{
		if (!UE::AsyncInputConsumer::Private::IsInBandMarker(Event))
		{
			NewestEventCycles = FMath::Max(NewestEventCycles, Event.EventTimestamp);
		}
		if (Event.Payload.IsType<FInputEventDeviceMappingChange>())
		{
			ApplyDeviceMappingChange(Event.Payload.Get<FInputEventDeviceMappingChange>());
		}
	}

	PublishDrainStamp(FPlatformTime::Cycles64(), NewestEventCycles);
}

void FAsyncInputConsumer::PublishDrainStamp(uint64 DrainCycles, uint64 NewestEventCycles)
{
	// Drains never overlap (see ClaimConsumerThread), so relaxed loads of the previous drain's stores are exact.
	const uint64 Sequence = PublishedDrainSequence.load(std::memory_order_relaxed);
	const FDrainStampSlot& Current = DrainStampSlots[Sequence & 1];
	FDrainStampSlot& Next = DrainStampSlots[(Sequence + 1) & 1];

	// Monotonic: a late-enqueued older event must not move the cutoff back.
	const uint64 NextNewestEventCycles = FMath::Max(Current.NewestEventCycles.load(std::memory_order_relaxed), NewestEventCycles);

	// Pairs with the acquire fence in GetLastDrainStamp: a reader that is still copying this slot fails its
	// sequence check.
	std::atomic_thread_fence(std::memory_order_release);
	Next.DrainCycles.store(DrainCycles, std::memory_order_relaxed);
	Next.NewestEventCycles.store(NextNewestEventCycles, std::memory_order_relaxed);
	PublishedDrainSequence.store(Sequence + 1, std::memory_order_release);
}

FAsyncInputDrainStamp FAsyncInputConsumer::GetLastDrainStamp() const
{
	// Never waits for a publish. Retries only when a publish finished during the copy.
	for (;;)
	{
		const uint64 Sequence = PublishedDrainSequence.load(std::memory_order_acquire);
		const FDrainStampSlot& Slot = DrainStampSlots[Sequence & 1];
		FAsyncInputDrainStamp Stamp;
		Stamp.DrainSequence = Sequence;
		Stamp.DrainCycles = Slot.DrainCycles.load(std::memory_order_relaxed);
		Stamp.NewestEventCycles = Slot.NewestEventCycles.load(std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (Sequence == PublishedDrainSequence.load(std::memory_order_relaxed))
		{
			return Stamp;
		}
	}
}

void FAsyncInputConsumer::ProcessQueuedEvents()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*FString::Printf(TEXT("%s::ProcessQueuedEvents"), GetConsumerName()));

	ClaimConsumerThread();

	// Producers (the game thread's device poll and the dedicated input thread) push events here
	// via the proxy's fan-out; this handler is a pure consumer and never polls devices itself.
	//
	// Snapshot the backlog, then STABLE-sort it by capture timestamp before dispatching. The MPSC
	// queue only guarantees per-producer FIFO: an event captured earlier on one thread can land in
	// the queue after an event captured later on another (a producer can be preempted between
	// stamping and enqueueing). Dispatch must follow capture order because the in-band markers
	// (FInputEventDeviceMappingChange, FInputEventFlush) partition the stream: everything captured
	// before them was produced under the state they replace and must be handled that way. Stable so
	// same-stamp events keep their enqueue order; per-producer timestamps are monotonic, so each
	// producer's own ordering is preserved either way.
	//
	// The scratch buffers are members so a steady-state drain allocates nothing, but each drain checks
	// them out into locals and hands them back on exit rather than working through the members: a
	// drain can re-enter itself on the consumer thread. HandleInputEvent dispatches into Slate, and an
	// input handler that opens a modal window or slow-task dialog pumps FSlateApplication::TickPlatform,
	// which drains this consumer again while the outer drain is still iterating its snapshot. The
	// nested drain finds the members empty and works off its own storage, hands it back, and the outer
	// drain replaces it with its own on the way out. While the outer drain is parked in the dialog's
	// pump loop, each nested drain reuses the buffer the previous one handed back, so nothing allocates
	// per pump there either. Reset() before handing back keeps the capacity.
	TArray<FGenericPlatformInputEvent>         Events          = MoveTemp(ScratchEvents);
	TMap<TTuple<FName, FInputDeviceId>, int32> LastAnalogIndex = MoveTemp(CoalesceLastAnalogIndex);
	TMap<FInputDeviceId, FCoalescedMotion>     MotionByDevice  = MoveTemp(CoalesceMotionByDevice);
	ON_SCOPE_EXIT
	{
		// Drop the dispatched events now (releasing any window TSharedPtrs they hold) rather than
		// keeping them alive until the next drain.
		Events.Reset();
		LastAnalogIndex.Reset();
		MotionByDevice.Reset();
		ScratchEvents           = MoveTemp(Events);
		CoalesceLastAnalogIndex = MoveTemp(LastAnalogIndex);
		CoalesceMotionByDevice  = MoveTemp(MotionByDevice);
	};
	{
		FGenericPlatformInputEvent Event;
		while (EventQueue.Dequeue(Event))
		{
			Events.Add(MoveTemp(Event));
		}
	}
	// Taken after the snapshot, so everything this drain delivers was enqueued before it.
	const uint64 DrainCycles = FPlatformTime::Cycles64();
	auto ByTimestamp = [](const FGenericPlatformInputEvent& A, const FGenericPlatformInputEvent& B)
	{
		return A.EventTimestamp < B.EventTimestamp;
	};
	Events.StableSort(ByTimestamp);

	// Newest device input event. Markers do not count (see IsInBandMarker).
	uint64 NewestEventCycles = 0;
	for (int32 Index = Events.Num() - 1; Index >= 0; --Index)
	{
		if (!UE::AsyncInputConsumer::Private::IsInBandMarker(Events[Index]))
		{
			NewestEventCycles = Events[Index].EventTimestamp;
			break;
		}
	}

	// Published before dispatch, so a handler that re-enters the drain publishes after this one.
	PublishDrainStamp(DrainCycles, NewestEventCycles);

	if (!bCoalesceAnalogAxisInput)
	{
		for (const FGenericPlatformInputEvent& Event : Events)
		{
			if (Event.Payload.IsType<FInputEventDeviceMappingChange>())
			{
				ApplyDeviceMappingChange(Event.Payload.Get<FInputEventDeviceMappingChange>());
				continue;
			}
			HandleInputEvent(Event);
		}
		return;
	}

	// Coalescing path: collapse oversampled controller analog-axis values to the latest sample per
	// (axis, device). See bCoalesceAnalogAxisInput for the rationale (absolute axes are positions,
	// and UPlayerInput sums per-frame samples). Everything else dispatches in timestamp order.
	//
	// INVARIANT: every FInputEventControllerAnalog payload is an ABSOLUTE-position axis (gamepad
	// stick / trigger), so keeping only the freshest reading is correct. Coalescing-to-latest would
	// be WRONG for a delta/relative-encoded axis (where the per-frame sum is the intended value) —
	// such an axis must not be routed through this payload, or must opt out of coalescing.

	// Record the index of the LAST analog sample for each (axis key, device). PlatformUser is
	// intentionally not part of the key — FInputDeviceId already uniquely identifies the source
	// device, and each dispatched event still carries its own (device, user) payload.
	//
	// Motion samples collapse per device to one dispatch at the LAST sample's slot. UPlayerInput sums
	// them per frame as well, so replaying every input-thread poll multiplies the turn rate by
	// (poll rate / frame rate). The rates are averaged over the drain, which is what a single
	// per-frame poll of the same device would have read; the absolute fields take the latest sample.
	for (int32 Index = 0; Index < Events.Num(); ++Index)
	{
		if (Events[Index].Payload.IsType<FInputEventControllerAnalog>())
		{
			const FInputEventControllerAnalog& Analog = Events[Index].Payload.Get<FInputEventControllerAnalog>();
			LastAnalogIndex.Add(MakeTuple(Analog.KeyName, Analog.InputDevice), Index);
		}
		else if (Events[Index].Payload.IsType<FInputEventMotion>())
		{
			const FInputEventMotion& Motion = Events[Index].Payload.Get<FInputEventMotion>();
			FCoalescedMotion& Coalesced = MotionByDevice.FindOrAdd(Motion.InputDevice);
			Coalesced.LastIndex = Index;
			Coalesced.SampleCount++;
			Coalesced.RotationRateSum += Motion.RotationRate;
			Coalesced.AccelerationSum += Motion.Acceleration;
		}
	}

	// Dispatch in order, skipping any analog sample that a later sample for the same axis supersedes.
	// Mapping-change records apply at their (sorted) stream position (so events after them resolve
	// against the updated device-to-user view) and are never dispatched.
	for (int32 Index = 0; Index < Events.Num(); ++Index)
	{
		if (Events[Index].Payload.IsType<FInputEventDeviceMappingChange>())
		{
			ApplyDeviceMappingChange(Events[Index].Payload.Get<FInputEventDeviceMappingChange>());
			continue;
		}
		if (Events[Index].Payload.IsType<FInputEventControllerAnalog>())
		{
			const FInputEventControllerAnalog& Analog = Events[Index].Payload.Get<FInputEventControllerAnalog>();
			const int32* LastIndex = LastAnalogIndex.Find(MakeTuple(Analog.KeyName, Analog.InputDevice));
			if (LastIndex && *LastIndex != Index)
			{
				continue; // superseded by a later sample this drain
			}
		}
		else if (Events[Index].Payload.IsType<FInputEventMotion>())
		{
			const FInputEventMotion& Motion = Events[Index].Payload.Get<FInputEventMotion>();
			const FCoalescedMotion* Coalesced = MotionByDevice.Find(Motion.InputDevice);
			if (Coalesced && Coalesced->LastIndex != Index)
			{
				continue; // folded into the device's last sample this drain
			}
			if (Coalesced && Coalesced->SampleCount > 1)
			{
				FGenericPlatformInputEvent Averaged = Events[Index];
				FInputEventMotion& AveragedMotion = Averaged.Payload.Get<FInputEventMotion>();
				AveragedMotion.RotationRate = Coalesced->RotationRateSum / Coalesced->SampleCount;
				AveragedMotion.Acceleration = Coalesced->AccelerationSum / Coalesced->SampleCount;
				HandleInputEvent(Averaged);
				continue;
			}
		}
		HandleInputEvent(Events[Index]);
	}
}

void FAsyncInputConsumer::EnqueueEvent(FGenericPlatformInputEvent&& InEvent)
{
	EventQueue.Enqueue(MoveTemp(InEvent));
}

void FAsyncInputConsumer::NotifyDeviceMappingChanged(FInputDeviceId InputDevice, FPlatformUserId NewPlatformUser, FPlatformUserId OldPlatformUser, EInputDeviceConnectionState ConnectionState)
{
	FInputEventDeviceMappingChange Change{ InputDevice, NewPlatformUser, OldPlatformUser, ConnectionState };

	// Stamp the change with this consumer's monotonic sequence. The mapper broadcasts under its
	// DeviceMappingLock, so notifications arrive here totally ordered in table-update order and the
	// stamps match it. ApplyDeviceMappingChange keeps only the newest stamp per device, so a record
	// that reaches the drain late can never regress the mapping.
	Change.ConsumerSequence = ++MappingChangeSequence;

	// ALWAYS delivered in-band, never applied directly: a mapping change takes effect at its
	// position in the event stream. Device implementations report a disconnect by sending the
	// device's final "all released / analog zero" events FIRST and only then remapping the device
	// to the unpaired user (FSonyControllers::ProcessControllerEventsForPad,
	// XInputInterface::SendControllerEvents, FGameInputWindowsInputDevice::HandleDeviceDisconnected
	// all promise this ordering). Applying the change ahead of those queued events - which an
	// on-drain-thread fast path here used to do whenever the game thread's top-up poll was the one
	// that observed the disconnect - retargets them to the unpaired user at drain time; Slate then
	// finds no user for them and drops them, wedging the old user's input at its last held value.
	// The producer has already latched its previous state by then and never resends the release.
	FGenericPlatformInputEvent Event;
	Event.EventTimestamp = FPlatformTime::Cycles64();
	Event.Payload.Emplace<FInputEventDeviceMappingChange>(Change);
	EnqueueEvent(MoveTemp(Event));
}

void FAsyncInputConsumer::ApplyDeviceMappingChange(const FInputEventDeviceMappingChange& Change)
{
	FDrainDeviceMapping& Mapping = DeviceUserAtDrain.FindOrAdd(Change.InputDevice);
	if (Change.ConsumerSequence >= Mapping.Sequence)
	{
		Mapping.User = Change.NewPlatformUser;
		Mapping.Sequence = Change.ConsumerSequence;
	}
}

FPlatformUserId FAsyncInputConsumer::ResolveEventPlatformUser(FInputDeviceId InputDevice, FPlatformUserId SendTimePlatformUser) const
{
	if (const FDrainDeviceMapping* Mapping = DeviceUserAtDrain.Find(InputDevice))
	{
		return Mapping->User;
	}
	return SendTimePlatformUser;
}

void FAsyncInputConsumer::HandleInputEvent(const FGenericPlatformInputEvent& InEvent)
{
	const uint64 EventTimestamp = InEvent.EventTimestamp;

	::Visit([this, EventTimestamp](const auto& Payload)
	{
		using T = std::decay_t<decltype(Payload)>;

		if      constexpr (std::is_same_v<T, FInputEventKeyChar>)            { OnKeyChar           (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventKeyDown>)            { OnKeyDown           (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventKeyUp>)              { OnKeyUp             (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventMouseDown>)          { OnMouseDown         (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventMouseUp>)            { OnMouseUp           (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventMouseDoubleClick>)   { OnMouseDoubleClick  (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventMouseWheel>)         { OnMouseWheel        (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventMouseMove>)          { OnMouseMove         (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventRawMouseMove>)       { OnRawMouseMove      (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventCursorSet>)          { OnCursorSet         (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventControllerAnalog>)   { OnControllerAnalog  (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventControllerButton>)   { OnControllerButton  (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventBeginGesture>)       { OnBeginGesture      (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventEndGesture>)         { OnEndGesture        (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventTouchGesture>)       { OnTouchGesture      (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventNativeGesture>)      { OnNativeGesture     (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventTouch>)              { OnTouch             (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventMotion>)             { OnMotion            (EventTimestamp, Payload); }
		else if constexpr (std::is_same_v<T, FInputEventDeviceMappingChange>){ /* consumed by the drain loops before dispatch; */ }
		else if constexpr (std::is_same_v<T, FInputEventFlush>)              { OnInputFlush        (EventTimestamp, Payload); }
		else
		{
			static_assert(sizeof(T) == 0, "FAsyncInputConsumer::HandleInputEvent missing a variant case");
		}
	}, InEvent.Payload);
}
