// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "HAL/CriticalSection.h"
#include "Misc/Build.h"
#include "Templates/SharedPointer.h"

class FAsyncInputConsumer;
struct FAsyncInputDrainStamp;
class GenericApplication;
class IInputDevice;

/**
 * Central registry and pump for the multi-threaded input system.
 *
 * Owns the list of registered FAsyncInputConsumer consumers. When the proxy
 * FMultiThreadedInputMessageHandler intercepts an input call from a device, it builds an
 * FGenericPlatformInputEvent and asks the pump to fan it to every live consumer's queue.
 *
 * Also exposes PollAllDevices() — ticks (Tick / SendControllerEvents) every
 * IInputDeviceModule plugin owned by the registered application. Honors
 * EInputDeviceThreadAffinity: GameThreadOnly devices are polled only when PollAllDevices()
 * is called from the game thread; InputThreadSafe devices are polled from any thread.
 *
 * The pump holds a weak reference to the platform application (set via SetApplication) so
 * it can reach the device list without taking a dependency on Slate or relying on a global.
 */
/**
 * How FGenericPlatformInputPump::PollAllDevices treats a pass over the input-thread-safe devices already in flight on
 * another thread. Only matters off the game thread: the game thread never waits (its top-up only tries the lock).
 */
enum class EInputDevicePollWait : uint8
{
	/** Wait the pass out, then poll. For the primary poller, the input thread, which is off every frame's critical path. */
	WaitForPass,
	/**
	 * Skip this poll if a pass is in flight. For callers on a time-critical thread (the physics step's pre-drain poll): the
	 * pass in flight enqueues its events to every consumer, so the caller's drain still carries them, and a device call
	 * that stalls in that pass cannot stall the caller.
	 */
	SkipIfPassInFlight,
};

/** How the input a consumer receives gets to gameplay. Decides whether FGenericPlatformInputPump::AddGameplayInputBlock applies to it. */
enum class EInputConsumerRouting : uint8
{
	/**
	 * The consumer receives every event. For the game-thread consumers, whose input the game-thread
	 * routing (Slate, the viewport, the developer console) gates later, and for observers such as recorders.
	 */
	Unfiltered,

	/**
	 * The consumer hands device input to gameplay itself, without the game-thread routing. It receives
	 * no input events while gameplay input is blocked.
	 */
	DirectToGameplay,
};

class FGenericPlatformInputPump
{
public:
	/** Singleton accessor. The pump is constructed on first call and outlives the engine. */
	APPLICATIONCORE_API static FGenericPlatformInputPump& Get();

	/**
	 * Publish the platform application whose input devices PollAllDevices() should tick.
	 * Stored as a weak reference, so the application's owner (Slate) keeps controlling its
	 * lifetime. Called whenever the platform application is established or swapped.
	 */
	APPLICATIONCORE_API void SetApplication(const TSharedPtr<GenericApplication>& InApplication);

	/** Returns the currently-published platform application, or null if none/expired. */
	APPLICATIONCORE_API TSharedPtr<GenericApplication> GetApplication() const;

	/**
	 * Register a consumer for input events on a given channel. The consumer receives ONLY events
	 * whose EInputEventChannel matches (events are routed, not broadcast-and-filtered). Holds a weak
	 * reference; consumer owns lifetime.
	 */
	APPLICATIONCORE_API void RegisterConsumer(const TSharedRef<FAsyncInputConsumer>& InConsumer, EInputEventChannel InChannel, EInputConsumerRouting InRouting = EInputConsumerRouting::Unfiltered);

#if ALLOW_CONSOLE
	/**
	 * Stop delivering input events to DirectToGameplay consumers until the matching RemoveGameplayInputBlock.
	 * The developer console calls this while it is open: it consumes keys in the game-thread routing, which
	 * those consumers do not pass through. Blocks are counted. The first one also sends those consumers an
	 * FInputEventFlush, because the releases of the keys they hold are dropped with the rest.
	 * Thread-safe.
	 */
	APPLICATIONCORE_API void AddGameplayInputBlock();

	/** Remove one block added by AddGameplayInputBlock. Thread-safe. */
	APPLICATIONCORE_API void RemoveGameplayInputBlock();

	/** Whether a gameplay input block is in place. Thread-safe. */
	APPLICATIONCORE_API bool IsGameplayInputBlocked() const;
#endif // ALLOW_CONSOLE

	/** Unregister a consumer (from whichever channel it was registered on). Safe to call from any thread. */
	APPLICATIONCORE_API void UnregisterConsumer(const TSharedRef<FAsyncInputConsumer>& InConsumer);

	/** Record the game-thread input consumer so render-async input can query its last drain stamp without modifying GenericApplication.h. */
	APPLICATIONCORE_API void SetGameThreadInputConsumer(const TWeakPtr<FAsyncInputConsumer>& InConsumer);

	/** Returns the last drain stamp of the registered game-thread input consumer, or a zero stamp if none. Thread-safe. */
	APPLICATIONCORE_API FAsyncInputDrainStamp GetGameInputDrainStamp() const;

	/**
	 * The channel that EnqueueToAllConsumers() will stamp/route events under right now, for the
	 * calling thread. The proxy reads this when constructing an FGenericPlatformInputEvent so the
	 * producer's lane is authoritative and single-sourced.
	 *
	 * Thread-local: the input thread can be inside a Game scope around SendControllerEvents() on its
	 * own thread while the game thread is simultaneously in the default Platform scope. A shared
	 * value would race; per-thread does not. Defaults to Platform (so Win32-pump KBM, which runs in
	 * no explicit scope, is correctly Platform-lane).
	 */
	APPLICATIONCORE_API static EInputEventChannel GetCurrentChannel();

	/**
	 * RAII scope that sets the current producer channel for the calling thread, restoring the prior
	 * value on destruction. PollAllDevices wraps each device phase in one of these; any producer that
	 * wants its events routed to a specific channel does the same.
	 */
	struct FScopedInputChannel
	{
		APPLICATIONCORE_API explicit FScopedInputChannel(EInputEventChannel InChannel);
		APPLICATIONCORE_API ~FScopedInputChannel();

		FScopedInputChannel(const FScopedInputChannel&) = delete;
		FScopedInputChannel& operator=(const FScopedInputChannel&) = delete;

	private:
		EInputEventChannel PreviousChannel;
	};

	/**
	 * Tick (Tick / SendControllerEvents) every IInputDevice owned by the registered
	 * application that is allowed to run on the calling thread. Devices push events back
	 * into FMultiThreadedInputMessageHandler, which calls EnqueueToAllConsumers() on this pump.
	 *
	 * GameThreadOnly devices are polled only when this is called from the game thread;
	 * InputThreadSafe devices are polled from any thread, but off the game thread only while the
	 * input thread is running (only then do devices report through the thread-safe proxy), so a
	 * consumer on another thread can sample devices right before it drains (the physics step's
	 * pre-drain poll). When the input thread is running, a
	 * game-thread call also re-polls InputThreadSafe devices (the pre-drain "top-up",
	 * input.Thread.GameThreadTopUpPoll) so the frame's drain carries device state no older than
	 * the call itself. Passes over InputThreadSafe devices are serialized under PollPassLock so no
	 * two threads poll one at once; the game-thread top-up only TRIES the lock and is skipped
	 * for the frame if another pass is under way (that pass already left fresh state), so the game
	 * thread never blocks. Off the game thread, Wait says whether to wait a pass out or skip.
	 * No-ops if no application has been published via SetApplication.
	 */
	APPLICATIONCORE_API void PollAllDevices(EInputDevicePollWait Wait = EInputDevicePollWait::WaitForPass);

	/**
	 * Waits for any off-game-thread PollAllDevices pass in flight. Once the input thread has stopped, no new one can
	 * start, and a pass only pins the application under the same lock after seeing the thread running, so after this
	 * returns device message handlers can be rebound and the application swapped without racing a poll on another thread.
	 * Game thread only; FInputThread::StopThread calls it.
	 */
	APPLICATIONCORE_API void WaitForOffThreadPolls();

	/**
	 * Fan a single input event into every live registered consumer's queue. Drops
	 * expired weak-pointer slots opportunistically. Called by FMultiThreadedInputMessageHandler
	 * once per intercepted input call.
	 */
	APPLICATIONCORE_API void EnqueueToAllConsumers(const FGenericPlatformInputEvent& InEvent);

	/**
	 * Enqueue an FInputEventFlush to EVERY live registered consumer, regardless of channel.
	 * Delivered in-band so the flush drains as a FIFO boundary: input state produced by events
	 * queued ahead of it is dropped by the consumer's OnInputFlush handler, while events queued
	 * after it survive. Triggered by FMultiThreadedInputMessageHandler on window/application
	 * deactivation; callable from any thread for explicit flush requests.
	 */
	APPLICATIONCORE_API void NotifyInputFlushAllConsumers(EInputFlushReason Reason);
	
	APPLICATIONCORE_API FGenericPlatformInputPump();
	~FGenericPlatformInputPump() = default;

private:
	/**
	 * Callback for when a device connection or pairing change happens so that the pump can 
	 * correctly report the platform user if it has changed while the thread was polling.
	 */
	static void HandleDeviceMappingChangedImmediate(FInputDeviceId InputDevice, FPlatformUserId NewPlatformUser, FPlatformUserId OldPlatformUser, EInputDeviceConnectionState ConnectionState);

	/** Forward a device mapping change to every live registered consumer. Thread-safe. */
	void NotifyConsumersOfDeviceMappingChange(FInputDeviceId InputDevice, FPlatformUserId NewPlatformUser, FPlatformUserId OldPlatformUser, EInputDeviceConnectionState ConnectionState);

	/**
	 * Compute the DeltaTime (in seconds) for this device's tick from its stored last-tick timestamp.
	 * The first time a device is seen it is recorded and 0.0 returned, so the first Tick sees a zero
	 * delta rather than a bogus huge interval; thereafter the delta since the previous tick is
	 * returned and the stored timestamp advanced to NowCycles. The read-and-update is atomic under
	 * DeviceTickStateLock. Called only by PollAllDevices.
	 */
	double ComputeDeviceDelta(IInputDevice* Device, uint64 NowCycles);

	// The platform application whose devices PollAllDevices() ticks. Weak so we never
	// extend its lifetime; Slate owns the strong ref. Read on the game thread and the
	// input thread, written on the game thread when the application is set/swapped.
	// mutable so the const GetApplication() accessor can lock.
	mutable FCriticalSection                ApplicationLock;
	TWeakPtr<GenericApplication>            WeakApplication;

	// Registered consumers, paired with the channel each was registered on. Held as weak refs so
	// consumers can be destroyed from any thread without coordinating with the pump. EnqueueToAllConsumers
	// routes an event only to consumers whose channel matches the event's channel.
	struct FRegisteredConsumer
	{
		TWeakPtr<FAsyncInputConsumer> Consumer;
		EInputEventChannel            Channel;
		EInputConsumerRouting         Routing;
	};
	mutable FCriticalSection          ConsumersLock;
	TArray<FRegisteredConsumer>       Consumers;
	TWeakPtr<FAsyncInputConsumer>     GameThreadConsumer;

#if ALLOW_CONSOLE
	// Serializes the fan-out of an event with a block being added and with a flush. Without it a producer
	// that saw "not blocked" could deliver its event behind the flush. Taken before ConsumersLock.
	mutable FCriticalSection          GameplayInputBlockLock;

	// Outstanding AddGameplayInputBlock calls. Under GameplayInputBlockLock.
	int32                             GameplayInputBlockCount = 0;
#endif

	// Per-device last-tick cycle counter, in FPlatformTime::Cycles64() units. Used to
	// compute correct per-device delta times when the game thread and the input thread
	// poll devices in the same frame from different threads.
	FCriticalSection                        DeviceTickStateLock;
	TMap<IInputDevice*, uint64>             DeviceLastTickCycles;

	// Serializes PollAllDevices passes that poll InputThreadSafe devices, so the input thread's
	// free-running pass and the game thread's pre-drain top-up never poll one at once (a device is
	// safe to poll from either thread, but not from two at once — its previous-state tracking is
	// unsynchronized). The input thread WAITS for it (blocking); the game thread only TRIES it and
	// skips the top-up when contended, so it never blocks the frame. GameThreadOnly devices are not
	// touched by the input thread, so they never contend and are polled without it. Held for the
	// duration of one pass; never taken anywhere else.
	FCriticalSection                        PollPassLock;
};
