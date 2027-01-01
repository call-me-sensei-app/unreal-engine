// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GenericPlatform/GenericPlatformInputPump.h"

#include "GenericPlatform/AsyncInputConsumer.h"
#include "GenericPlatform/GenericApplication.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "HAL/IConsoleManager.h"
#include "HAL/InputThread.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IInputDevice.h"
#include "Misc/AssertionMacros.h"
#include "Misc/ScopeExit.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

static TAutoConsoleVariable<int32> CVarInputThreadGameThreadTopUpPoll(
	TEXT("input.Thread.GameThreadTopUpPoll"),
	1,
	TEXT("When the input thread is running, re-poll InputThreadSafe devices once on the game thread immediately before the frame's input drain.\n")
	TEXT("Closes the window between the input thread's last free-running poll and the drain (up to one thread period, ~8ms at the default 120Hz input.Thread.Hz)\n")
	TEXT("during which a fresh input edge would miss the current frame and be consumed a frame late. No effect when input.UseInputThread is 0."),
	ECVF_Default);

FGenericPlatformInputPump& FGenericPlatformInputPump::Get()
{
	// Meyers singleton: zero-initialized on first call, destroyed at process exit.
	// Thread-safe init since C++11. No explicit lifecycle needed; consumers hold
	// weak refs and the pump compacts expired slots opportunistically.
	static FGenericPlatformInputPump Instance;
	return Instance;
}

FGenericPlatformInputPump::FGenericPlatformInputPump()
{
	IPlatformInputDeviceMapper& DeviceMapper = IPlatformInputDeviceMapper::Get();
	DeviceMapper.GetOnInputDeviceConnectionChange().AddLambda([](EInputDeviceConnectionState NewConnectionState, FPlatformUserId PlatformUserId, FInputDeviceId InputDeviceId)
	{
		HandleDeviceMappingChangedImmediate(InputDeviceId, PlatformUserId, PlatformUserId, NewConnectionState);
	});
	DeviceMapper.GetOnInputDevicePairingChange().AddLambda([](FInputDeviceId InputDeviceId, FPlatformUserId NewUserPlatformId, FPlatformUserId OldUserPlatformId)
	{
		const EInputDeviceConnectionState ConnectionState = IPlatformInputDeviceMapper::Get().GetInputDeviceConnectionState(InputDeviceId);
		HandleDeviceMappingChangedImmediate(InputDeviceId, NewUserPlatformId, OldUserPlatformId, ConnectionState);
	});
}

void FGenericPlatformInputPump::HandleDeviceMappingChangedImmediate(FInputDeviceId InputDevice, FPlatformUserId NewPlatformUser, FPlatformUserId OldPlatformUser, EInputDeviceConnectionState ConnectionState)
{
	Get().NotifyConsumersOfDeviceMappingChange(InputDevice, NewPlatformUser, OldPlatformUser, ConnectionState);
}

void FGenericPlatformInputPump::SetGameThreadInputConsumer(const TWeakPtr<FAsyncInputConsumer>& InConsumer)
{
	FScopeLock Lock(&ConsumersLock);
	GameThreadConsumer = InConsumer;
}

FAsyncInputDrainStamp FGenericPlatformInputPump::GetGameInputDrainStamp() const
{
	TSharedPtr<FAsyncInputConsumer> Pinned;
	{
		FScopeLock Lock(&ConsumersLock);
		Pinned = GameThreadConsumer.Pin();
	}
	return Pinned.IsValid() ? Pinned->GetLastDrainStamp() : FAsyncInputDrainStamp{};
}

void FGenericPlatformInputPump::NotifyInputFlushAllConsumers(EInputFlushReason Reason)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FGenericPlatformInputPump::NotifyInputFlushAllConsumers);

#if ALLOW_CONSOLE
	// Held until the flush is queued, so an event that is being fanned out cannot land behind it.
	FScopeLock BlockLock(&GameplayInputBlockLock);
#endif

	// Unlike input events, flush requests reach EVERY consumer regardless of channel. Each copy is
	// stamped with the consumer's own channel so the marker is indistinguishable from a routed event
	// once queued.
	struct FLiveConsumer
	{
		TSharedPtr<FAsyncInputConsumer> Consumer;
		EInputEventChannel              Channel;
	};
	TArray<FLiveConsumer, TInlineAllocator<8>> Live;
	{
		FScopeLock Lock(&ConsumersLock);
		Live.Reserve(Consumers.Num());
		for (const FRegisteredConsumer& Slot : Consumers)
		{
			if (TSharedPtr<FAsyncInputConsumer> Pinned = Slot.Consumer.Pin())
			{
				Live.Add({ MoveTemp(Pinned), Slot.Channel });
			}
		}
	}

	for (FLiveConsumer& Entry : Live)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = FPlatformTime::Cycles64();
		Event.Channel        = Entry.Channel;
		Event.Payload.Emplace<FInputEventFlush>(FInputEventFlush{ Reason });
		Entry.Consumer->EnqueueEvent(MoveTemp(Event));
	}
}

void FGenericPlatformInputPump::NotifyConsumersOfDeviceMappingChange(FInputDeviceId InputDevice, FPlatformUserId NewPlatformUser, FPlatformUserId OldPlatformUser, EInputDeviceConnectionState ConnectionState)
{
	// Unlike events, mapping changes reach EVERY consumer regardless of channel.
	TArray<TSharedPtr<FAsyncInputConsumer>, TInlineAllocator<8>> Live;
	{
		FScopeLock Lock(&ConsumersLock);
		Live.Reserve(Consumers.Num());
		for (const FRegisteredConsumer& Slot : Consumers)
		{
			if (TSharedPtr<FAsyncInputConsumer> Pinned = Slot.Consumer.Pin())
			{
				Live.Add(MoveTemp(Pinned));
			}
		}
	}

	for (TSharedPtr<FAsyncInputConsumer>& Consumer : Live)
	{
		Consumer->NotifyDeviceMappingChanged(InputDevice, NewPlatformUser, OldPlatformUser, ConnectionState);
	}
}

void FGenericPlatformInputPump::SetApplication(const TSharedPtr<GenericApplication>& InApplication)
{
	{
		FScopeLock Lock(&ApplicationLock);
		WeakApplication = InApplication;
	}

	// Drop per-device tick state. It is keyed on raw IInputDevice* belonging to the previous
	// application, whose devices may now be destroyed; a new device reallocated at a recycled
	// address would otherwise inherit a stale last-tick timestamp and see a garbage (often huge)
	// DeltaTime on its first poll. Cleared on every (re)assignment — these are rare lifecycle
	// events and the worst case for a device that survives the swap is one zero-delta tick.
	FScopeLock TickLock(&DeviceTickStateLock);
	DeviceLastTickCycles.Empty();
}

TSharedPtr<GenericApplication> FGenericPlatformInputPump::GetApplication() const
{
	FScopeLock Lock(&ApplicationLock);
	return WeakApplication.Pin();
}

void FGenericPlatformInputPump::RegisterConsumer(const TSharedRef<FAsyncInputConsumer>& InConsumer, EInputEventChannel InChannel, EInputConsumerRouting InRouting)
{
	FScopeLock Lock(&ConsumersLock);

	// Idempotent: only add if not already present.
	for (const FRegisteredConsumer& Existing : Consumers)
	{
		if (Existing.Consumer.HasSameObject(&InConsumer.Get()))
		{
			return;
		}
	}
	Consumers.Add(FRegisteredConsumer{ InConsumer, InChannel, InRouting });
}

#if ALLOW_CONSOLE
void FGenericPlatformInputPump::AddGameplayInputBlock()
{
	FScopeLock BlockLock(&GameplayInputBlockLock);

	if (GameplayInputBlockCount++ != 0)
	{
		return;
	}

	// The releases of the keys these consumers hold are dropped with the rest, so they release them now.
	struct FBlockedConsumer
	{
		TSharedPtr<FAsyncInputConsumer> Consumer;
		EInputEventChannel              Channel;
	};
	TArray<FBlockedConsumer, TInlineAllocator<8>> Blocked;
	{
		FScopeLock Lock(&ConsumersLock);
		for (const FRegisteredConsumer& Slot : Consumers)
		{
			if (Slot.Routing == EInputConsumerRouting::DirectToGameplay)
			{
				if (TSharedPtr<FAsyncInputConsumer> Pinned = Slot.Consumer.Pin())
				{
					Blocked.Add({ MoveTemp(Pinned), Slot.Channel });
				}
			}
		}
	}

	for (FBlockedConsumer& Entry : Blocked)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = FPlatformTime::Cycles64();
		Event.Channel        = Entry.Channel;
		Event.Payload.Emplace<FInputEventFlush>(FInputEventFlush{ EInputFlushReason::Requested });
		Entry.Consumer->EnqueueEvent(MoveTemp(Event));
	}
}

void FGenericPlatformInputPump::RemoveGameplayInputBlock()
{
	FScopeLock BlockLock(&GameplayInputBlockLock);
	if (ensureMsgf(GameplayInputBlockCount > 0, TEXT("RemoveGameplayInputBlock without a matching AddGameplayInputBlock")))
	{
		--GameplayInputBlockCount;
	}
}

bool FGenericPlatformInputPump::IsGameplayInputBlocked() const
{
	FScopeLock BlockLock(&GameplayInputBlockLock);
	return GameplayInputBlockCount > 0;
}
#endif // ALLOW_CONSOLE

void FGenericPlatformInputPump::UnregisterConsumer(const TSharedRef<FAsyncInputConsumer>& InConsumer)
{
	FScopeLock Lock(&ConsumersLock);
	Consumers.RemoveAll([&InConsumer](const FRegisteredConsumer& Slot)
	{
		return !Slot.Consumer.IsValid() || Slot.Consumer.HasSameObject(&InConsumer.Get());
	});
}

// The producer channel for the calling thread. Thread-local so the input thread's Game scope (around
// SendControllerEvents) cannot race the game thread's default Platform scope. Defaults to Platform so
// Win32-pump keyboard/mouse — which run in no explicit scope — are routed to the Platform lane.
static thread_local EInputEventChannel GInputPumpCurrentChannel = EInputEventChannel::Platform;

EInputEventChannel FGenericPlatformInputPump::GetCurrentChannel()
{
	return GInputPumpCurrentChannel;
}

FGenericPlatformInputPump::FScopedInputChannel::FScopedInputChannel(EInputEventChannel InChannel)
	: PreviousChannel(GInputPumpCurrentChannel)
{
	GInputPumpCurrentChannel = InChannel;
}

FGenericPlatformInputPump::FScopedInputChannel::~FScopedInputChannel()
{
	GInputPumpCurrentChannel = PreviousChannel;
}

void FGenericPlatformInputPump::PollAllDevices(EInputDevicePollWait Wait)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FGenericPlatformInputPump::PollAllDevices);

	const bool bGameThread = IsInGameThread();

	// PollPassLock serializes passes that poll InputThreadSafe devices so no two threads poll one at once (a device is
	// safe to poll from any thread, but not from two at once: its previous-state tracking is unsynchronized). The
	// callers acquire it differently:
	//
	//  - Input thread: the primary poller, off the frame's critical path, so it WAITS for any pass in
	//    flight (blocking lock).
	//  - Other threads (the physics step's pre-drain poll) choose with Wait; a time-critical caller skips.
	//  - Game thread: this runs immediately before the frame's input drain (ahead of GEngine->Tick), so it
	//    must never block the frame waiting on an in-flight poll on another thread. It only TRIES the
	//    lock; if another pass is under way, it drops the top-up for this frame. Nothing is lost, because
	//    that pass enqueues its events for the drain right after this call, or the next frame's. GameThreadOnly
	//    devices are polled regardless: other threads never touch them, so they never contend here.
	bool bHoldingPollPassLock = false;
	if (!bGameThread)
	{
		if (Wait == EInputDevicePollWait::WaitForPass)
		{
			PollPassLock.Lock();
			bHoldingPollPassLock = true;
		}
		else if (!PollPassLock.TryLock())
		{
			return;
		}
		else
		{
			bHoldingPollPassLock = true;
		}
	}
	ON_SCOPE_EXIT
	{
		if (bHoldingPollPassLock)
		{
			PollPassLock.Unlock();
		}
	};

	// Off the game thread, devices may only be polled while the input thread runs: only then does every device report
	// through the thread-safe proxy rather than straight to Slate. Checked under the pass lock, and the application is
	// pinned under it below, so FInputThread::StopThread (running flag off, then WaitForOffThreadPolls) fences both: a
	// pass that waited out the stop sees it, and a pass cannot carry an application pinned before a stop and swap.
	if (!bGameThread && !FInputThread::IsRunning())
	{
		return;
	}

	TSharedPtr<GenericApplication> App;
	{
		FScopeLock Lock(&ApplicationLock);
		App = WeakApplication.Pin();
	}
	if (!App.IsValid())
	{
		return;
	}

	const bool bInputThreadRunning = FInputThread::IsRunning();

	// When the input thread is running, the game thread normally leaves InputThreadSafe devices to it.
	// But the thread free-runs against the frame: an edge arriving between its last poll and this frame's
	// drain would sit unsampled in the device until the NEXT thread poll and be consumed a frame late.
	// The top-up re-polls those devices synchronously here, right before the frame's drain, so the drain
	// always carries device state no older than the call itself.
	bool bTopUpPoll = bGameThread && bInputThreadRunning
		&& (CVarInputThreadGameThreadTopUpPoll.GetValueOnGameThread() != 0);
	if (bTopUpPoll)
	{
		bHoldingPollPassLock = PollPassLock.TryLock();
		bTopUpPoll           = bHoldingPollPassLock;
	}

	// Sampled after the pass lock is settled (i.e. after any wait) so device deltas measure from when the
	// pass actually ran, not from call entry.
	const uint64 NowCycles = FPlatformTime::Cycles64();

	App->ForEachInputDevice([this, bGameThread, bInputThreadRunning, bTopUpPoll, NowCycles](const TSharedPtr<IInputDevice>& Device)
	{
		const EInputDeviceThreadAffinity Affinity = Device->GetThreadAffinity();

		bool bAllowedByAffinity = false;
		if (!bGameThread)
		{
			bAllowedByAffinity = (Affinity == EInputDeviceThreadAffinity::InputThreadSafe);
		}
		else if (bInputThreadRunning)
		{
			bAllowedByAffinity = (Affinity == EInputDeviceThreadAffinity::GameThreadOnly) || bTopUpPoll;
		}
		else
		{
			bAllowedByAffinity = true;
		}

		// We only want to tick input devices which support the current thread we are on
		if (!bAllowedByAffinity)
		{
			return;
		}

		const double DeltaTime = ComputeDeviceDelta(Device.Get(), NowCycles);

		// These input devices will call into the "OnXXX" functions of the current application message handler.
		// When the input thread is enabled, that will be the multithreaded proxy handler (which routes the
		// resulting events to the consumer registered on the channel scoped here). When the input thread is
		// disabled, it will be the slate app message handler by default and the scope is inert.
		//
		// Tick() and SendPlatformInputEvents() run on the PLATFORM channel: their events must reach Slate
		// regardless of modal-window / focus / debug state (like keyboard/mouse). SendControllerEvents() runs
		// on the GAME channel: gamepad input gated behind the PollGameDeviceState guard.
		{
			FScopedInputChannel ChannelScope(EInputEventChannel::Platform);
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(IInputDevice::Tick);
				Device->Tick(static_cast<float>(DeltaTime));
			}
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(IInputDevice::SendPlatformInputEvents);
				Device->SendPlatformInputEvents();
			}
		}
		{
			FScopedInputChannel ChannelScope(EInputEventChannel::Game);
			TRACE_CPUPROFILER_EVENT_SCOPE(IInputDevice::SendControllerEvents);
			Device->SendControllerEvents();
		}
	});
}

void FGenericPlatformInputPump::WaitForOffThreadPolls()
{
	check(IsInGameThread());

	// Off-game-thread passes check FInputThread::IsRunning and pin the application under the pass lock, so with the
	// thread stopped, holding the lock once outlasts the last pass that saw it running.
	FScopeLock Lock(&PollPassLock);
}

double FGenericPlatformInputPump::ComputeDeviceDelta(IInputDevice* Device, uint64 NowCycles)
{
	if (Device == nullptr)
	{
		return 0.0;
	}

	FScopeLock Lock(&DeviceTickStateLock);
	uint64* StoredPtr = DeviceLastTickCycles.Find(Device);

	if (StoredPtr == nullptr)
	{
		// First time we've seen this device. Record it and report a zero delta so the first Tick
		// doesn't see a bogus huge interval. Presence in the map (not a 0-sentinel) marks "seen":
		// Cycles64() is not guaranteed nonzero on every platform, so a 0 reading must still count.
		DeviceLastTickCycles.Add(Device, NowCycles);
		return 0.0;
	}

	const uint64 PreviousCycles = *StoredPtr;
	*StoredPtr = NowCycles;

	// Handle large quantums (same as FSlateApplication::TickTime)
	constexpr double MaxQuantumBeforeClamp = 1.0 / 8.0;		// 8 FPS, 0.125 seconds
	
	return FMath::Min(FPlatformTime::ToSeconds64(NowCycles - PreviousCycles), MaxQuantumBeforeClamp);
}

void FGenericPlatformInputPump::EnqueueToAllConsumers(const FGenericPlatformInputEvent& InEvent)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FGenericPlatformInputPump::EnqueueToAllConsumers);

#if ALLOW_CONSOLE
	// Held until the event is queued, so it cannot land behind the flush of a block that is added meanwhile.
	// Releases are held back too: one that got through would fire the bindings on it for a key the console uses.
	FScopeLock BlockLock(&GameplayInputBlockLock);
	const bool bGameplayInputBlocked = GameplayInputBlockCount > 0;
#else
	const bool bGameplayInputBlocked = false;
#endif

	// Collect the registered consumers whose channel matches this event, and compact any that may now
	// be invalid. Routing (not broadcast-and-filter): an event reaches only the consumers registered on
	// its own channel.
	TArray<TSharedPtr<FAsyncInputConsumer>, TInlineAllocator<8>> Live;
	{
		FScopeLock Lock(&ConsumersLock);
		Live.Reserve(Consumers.Num());

		bool bAnyExpired = false;
		for (const FRegisteredConsumer& Slot : Consumers)
		{
			TSharedPtr<FAsyncInputConsumer> Pinned = Slot.Consumer.Pin();
			if (!Pinned.IsValid())
			{
				bAnyExpired = true;
				continue;
			}
			if (bGameplayInputBlocked && Slot.Routing == EInputConsumerRouting::DirectToGameplay)
			{
				continue;
			}
			if (Slot.Channel == InEvent.Channel)
			{
				Live.Add(MoveTemp(Pinned));
			}
		}

		if (bAnyExpired)
		{
			Consumers.RemoveAllSwap([](const FRegisteredConsumer& Slot)
			{
				return !Slot.Consumer.IsValid();
			});
		}
	}

	for (TSharedPtr<FAsyncInputConsumer>& Consumer : Live)
	{
		// Enqueue the event to all registered consumers
		FGenericPlatformInputEvent EventCopy = InEvent;
		Consumer->EnqueueEvent(MoveTemp(EventCopy));
	}
}
