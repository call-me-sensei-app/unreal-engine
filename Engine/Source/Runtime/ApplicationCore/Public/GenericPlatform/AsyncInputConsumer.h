// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Queue.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "Math/Vector.h"

#include <atomic>

/**
 * What an FAsyncInputConsumer's most recent drain covered. Lets another thread tell which input the
 * consumer's owner has already seen.
 *
 * - Published when the drain has taken its snapshot, before dispatch. To pair a stamp with state derived
 *   from input, read it on the owner's thread after the drain returns, not inside an event handler.
 * - NewestEventCycles is a timestamp cutoff, not an exact set: an event with a timestamp at or before it
 *   can still arrive in the next drain.
 * - The cutoff counts device input only. Flush and device mapping markers are stamped per consumer.
 */
struct FAsyncInputDrainStamp
{
	/** Number of drains so far (ProcessQueuedEvents and DiscardQueuedEvents). 0 = never drained. */
	uint64 DrainSequence = 0;

	/** FPlatformTime::Cycles64 when the drain took its snapshot. */
	uint64 DrainCycles = 0;

	/** EventTimestamp of the newest device input event covered by any drain so far. Never decreases. */
	uint64 NewestEventCycles = 0;
};

/**
 * Base class for any subsystem that wants to receive input events on its own thread.
 *
 * Threading:
 *   - EnqueueEvent will be called from either the game thread or the input thread.
 *   - ProcessQueuedEvents should be called from whatever thread you wish to consume these events on.
 */
class FAsyncInputConsumer
{
public:
	APPLICATIONCORE_API FAsyncInputConsumer();
	APPLICATIONCORE_API virtual ~FAsyncInputConsumer();

	/**
	 * Drain every event queued before this call, dispatching each via HandleInputEvent in capture-
	 * timestamp order. Does not poll input devices — fresh input arrives via the pump's fan-out.
	 * Must be called from the single consumer thread this consumer is bound to.
	 *
	 * The backlog is snapshotted at entry (events enqueued during the drain wait for the next call)
	 * and stable-sorted by EventTimestamp: the MPSC queue only guarantees per-producer FIFO, and the
	 * order-sensitive markers (device mapping changes, flushes) must partition the stream at the
	 * moment they were issued, not at the moment their producer won the enqueue race.
	 *
	 * Re-entrant on the consumer thread: an event handler that pumps the platform (a modal window or
	 * slow-task dialog opened from input) drains this consumer again from inside the outer drain. The
	 * nested drain delivers whatever was queued since the outer drain took its snapshot, ahead of the
	 * outer drain's remaining events, and leaves that snapshot intact.
	 *
	 * If bCoalesceAnalogAxisInput is set, controller analog-axis samples (gamepad sticks /
	 * triggers) are collapsed to the latest value per (axis, device) for this drain, and motion
	 * samples are collapsed to one per device (rates averaged, orientation latest) - see that flag
	 * for why. All other events still dispatch, in order.
	 */
	APPLICATIONCORE_API void ProcessQueuedEvents();

	/**
	 * Drain every queued event WITHOUT dispatching any of them, discarding the backlog. Must be called
	 * from the same single consumer thread as ProcessQueuedEvents.
	 */
	APPLICATIONCORE_API void DiscardQueuedEvents();

	/** Called by FMultiThreadedInputMessageHandler when fanning an event. Thread-safe. */
	APPLICATIONCORE_API void EnqueueEvent(FGenericPlatformInputEvent&& InEvent);

	/** The stamp of the most recent drain. Callable from any thread. Lock-free. */
	APPLICATIONCORE_API FAsyncInputDrainStamp GetLastDrainStamp() const;

	/**
	 * Tell this consumer a device's platform-user mapping changed (connection, disconnection, or
	 * pairing move). Called for every registered consumer by the pump, on whatever thread mutated
	 * the mapping. Thread-safe.
	 *
	 * The change is delivered in-band and takes effect at its position in the event stream: events
	 * the producer sent before mutating the mapping (e.g. a disconnecting device's final release /
	 * analog-zero events) still resolve against the mapping they were produced under.
	 */
	APPLICATIONCORE_API void NotifyDeviceMappingChanged(FInputDeviceId InputDevice, FPlatformUserId NewPlatformUser, FPlatformUserId OldPlatformUser, EInputDeviceConnectionState ConnectionState);

	/**
	 * Default visits the variant payload and dispatches to one of the per-event hooks
	 * below. Override to handle the wrapper directly (for consumers that want to keep
	 * the timestamp + variant together).
	 */
	APPLICATIONCORE_API virtual void HandleInputEvent(const FGenericPlatformInputEvent& InEvent);

	// -- Per-event hooks. Defaults are no-ops; override the ones you care about. --

	virtual void OnKeyChar              (uint64 EventTimestamp, const FInputEventKeyChar&            Event) {}
	virtual void OnKeyDown              (uint64 EventTimestamp, const FInputEventKeyDown&            Event) {}
	virtual void OnKeyUp                (uint64 EventTimestamp, const FInputEventKeyUp&              Event) {}
	virtual void OnMouseDown            (uint64 EventTimestamp, const FInputEventMouseDown&          Event) {}
	virtual void OnMouseUp              (uint64 EventTimestamp, const FInputEventMouseUp&            Event) {}
	virtual void OnMouseDoubleClick     (uint64 EventTimestamp, const FInputEventMouseDoubleClick&   Event) {}
	virtual void OnMouseWheel           (uint64 EventTimestamp, const FInputEventMouseWheel&         Event) {}
	virtual void OnMouseMove            (uint64 EventTimestamp, const FInputEventMouseMove&          Event) {}
	virtual void OnRawMouseMove         (uint64 EventTimestamp, const FInputEventRawMouseMove&       Event) {}
	virtual void OnCursorSet            (uint64 EventTimestamp, const FInputEventCursorSet&          Event) {}
	virtual void OnControllerAnalog     (uint64 EventTimestamp, const FInputEventControllerAnalog&   Event) {}
	virtual void OnControllerButton     (uint64 EventTimestamp, const FInputEventControllerButton&   Event) {}
	virtual void OnBeginGesture         (uint64 EventTimestamp, const FInputEventBeginGesture&       Event) {}
	virtual void OnEndGesture           (uint64 EventTimestamp, const FInputEventEndGesture&         Event) {}
	virtual void OnTouchGesture         (uint64 EventTimestamp, const FInputEventTouchGesture&       Event) {}
	virtual void OnNativeGesture        (uint64 EventTimestamp, const FInputEventNativeGesture&      Event) {}
	virtual void OnTouch                (uint64 EventTimestamp, const FInputEventTouch&              Event) {}
	virtual void OnMotion               (uint64 EventTimestamp, const FInputEventMotion&             Event) {}
	virtual void OnInputFlush           (uint64 EventTimestamp, const FInputEventFlush&              Event) {}

protected:
	
	/**
	 * Return a human-readable name for this consumer for use with debug logs, traces, etc 
	 */
	APPLICATIONCORE_API virtual const TCHAR* GetConsumerName() const;

	/**
	 * The platform user a dispatched event should resolve to for the given device: the user from
	 * the latest mapping change this drain has applied, or the event's own send-time user when no
	 * change has been seen for the device.
	 */
	APPLICATIONCORE_API FPlatformUserId ResolveEventPlatformUser(FInputDeviceId InputDevice, FPlatformUserId SendTimePlatformUser) const;

	/**
	 * Release the drain-thread claim so the NEXT ProcessQueuedEvents/DiscardQueuedEvents call may
	 * run on a different thread. For consumers whose drains are externally serialized but not
	 * thread-pinned - e.g. a Chaos sim-step callback, which may execute on a different worker
	 * thread each step. The caller owns the serialization guarantee: two drains must never
	 * overlap, and the previous drain must happen-before this call (concurrent Dequeue on the
	 * MPSC queue is still undefined behavior; this only relaxes WHICH single thread drains).
	 */
	APPLICATIONCORE_API void ResetConsumerThreadClaim();

	/**
	 * When true, ProcessQueuedEvents coalesces controller analog-axis samples: for each
	 * (axis key, device) it dispatches only the LAST FInputEventControllerAnalog drained this
	 * call and drops the earlier ones. Everything else (buttons, mouse, touch, …) still dispatches
	 * in order.
	 *
	 * Why: an absolute analog axis reports a POSITION in [-1,1], not a delta. UPlayerInput sums the
	 * per-frame samples into RawValue (PlayerInput.cpp ProcessInputStack), which assumes one sample
	 * per frame. When the input thread oversamples (e.g. 120 Hz feeding a 30 fps consumer), replaying
	 * every sample inflates the value past 1.0 — sticks feel ~Nx too strong / sensitive. Keeping only
	 * the latest sample restores the single-sample-per-frame contract and is the freshest reading at
	 * consume time, so there is no behavioral loss for the common per-frame consumer.
	 *
	 * Motion samples (FInputEventMotion) are coalesced under the same flag, one dispatch per device.
	 * UPlayerInput::InputMotion sums the samples of a frame too, so a device that reports motion on
	 * every input-thread poll (a Sony controller through WinDualShock, a GameInput sensor) would read
	 * as (poll rate / frame rate) times the true turn rate. RotationRate and Acceleration are rates,
	 * so the drain's samples are averaged; Tilt and Gravity are absolute, so the latest sample wins.
	 *
	 * Default false (deliver every sample). Subclasses bound to a per-frame consumer - notably
	 * FGameThreadInputEventConsumer - set this true in their constructor. A consumer that genuinely
	 * wants every raw sample (gesture/path recognition, telemetry) should leave it false.
	 */
	bool bCoalesceAnalogAxisInput = false;

private:
	// Claim/verify the single drain thread for this consumer (shared by ProcessQueuedEvents and
	// DiscardQueuedEvents). See the implementation for why concurrent drain is UB.
	void ClaimConsumerThread();

	// Record a mapping change in the drain-position device-to-user view. Keeps only the change with
	// the highest ConsumerSequence per device: recency is judged by stamp, not by stream position,
	// so a record that reaches the drain late can never regress a newer one.
	void ApplyDeviceMappingChange(const FInputEventDeviceMappingChange& Change);

	// Draining thread only.
	void PublishDrainStamp(uint64 DrainCycles, uint64 NewestEventCycles);

	TQueue<FGenericPlatformInputEvent, EQueueMode::Mpsc> EventQueue;

	// The last drain's stamp, double-buffered: DrainStampSlots[PublishedDrainSequence & 1] is the complete one.
	// The draining thread fills the other slot, then increments the sequence. A reader retries if the
	// sequence changed during its copy.
	struct FDrainStampSlot
	{
		std::atomic<uint64> DrainCycles { 0 };
		std::atomic<uint64> NewestEventCycles { 0 };
	};
	static_assert(std::atomic<uint64>::is_always_lock_free, "GetLastDrainStamp must not take a lock");
	FDrainStampSlot     DrainStampSlots[2];
	std::atomic<uint64> PublishedDrainSequence { 0 };

	// A device's mapping as this drain currently sees it, plus the ConsumerSequence of the change
	// that established it (recency is judged by stamp, not by queue position).
	struct FDrainDeviceMapping
	{
		FPlatformUserId User;
		uint64          Sequence = 0;
	};

	// The device-to-user view as of this drain's position in the queue. Updated when a mapping
	// change event is received. Entries are deliberately never pruned: any later event for a device
	// (including post-disconnect stragglers) must keep resolving against the last change seen, and
	// the map is bounded by the number of distinct device ids ever remapped.
	TMap<FInputDeviceId, FDrainDeviceMapping> DeviceUserAtDrain;

	// Stamps each mapping change in notification order - see NotifyDeviceMappingChanged. Only ever
	// incremented there; the mapper serializes notifications under its own lock, so the stamp order
	// matches the mapper's table-update order.
	std::atomic<uint64> MappingChangeSequence { 0 };

	// First call to ProcessQueuedEvents CASes our thread id in. Subsequent calls check
	// against it — catching accidental multi-thread drain (which TQueue<...,Mpsc> cannot
	// handle: concurrent Dequeue from two threads is undefined behavior). 0 = "not yet claimed".
	std::atomic<uint32> ConsumerThreadId { 0 };

	// Scratch buffers reused by ProcessQueuedEvents so it allocates nothing in steady state. Only
	// ever touched on the single consumer thread (enforced by ConsumerThreadId), so they need no
	// synchronization. A drain moves them out into locals and moves them back (Reset, so capacity is
	// kept) on exit, which is what keeps a nested drain from clobbering the outer drain's snapshot;
	// they are therefore empty for the duration of any drain. The coalescing maps are unused (and
	// empty) when bCoalesceAnalogAxisInput is false.
	TArray<FGenericPlatformInputEvent>         ScratchEvents;
	TMap<TTuple<FName, FInputDeviceId>, int32> CoalesceLastAnalogIndex;

	// One device's motion samples in the current drain: where the surviving dispatch goes and the
	// running sums the averaged rates are built from.
	struct FCoalescedMotion
	{
		int32   LastIndex       = INDEX_NONE;
		int32   SampleCount     = 0;
		FVector RotationRateSum = FVector::ZeroVector;
		FVector AccelerationSum = FVector::ZeroVector;
	};
	TMap<FInputDeviceId, FCoalescedMotion> CoalesceMotionByDevice;
};
