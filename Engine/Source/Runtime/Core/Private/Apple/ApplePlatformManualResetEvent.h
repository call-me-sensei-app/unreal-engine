// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Misc/MonotonicTime.h"

#include <atomic>

// The event waits with os_sync_wait_on_address, which requires macOS 14.4+, iOS/iPadOS/tvOS 17.4+, visionOS 1.1+.
// A fallback for earlier versions is compiled in only when the deployment target allows the app to run on them.
#if PLATFORM_MAC
	#define UE_APPLE_MANUAL_RESET_EVENT_FALLBACK (__ENVIRONMENT_OS_VERSION_MIN_REQUIRED__ < 140400)
#elif PLATFORM_VISIONOS
	#define UE_APPLE_MANUAL_RESET_EVENT_FALLBACK (__ENVIRONMENT_OS_VERSION_MIN_REQUIRED__ < 10100)
#else
	#define UE_APPLE_MANUAL_RESET_EVENT_FALLBACK (__ENVIRONMENT_OS_VERSION_MIN_REQUIRED__ < 170400)
#endif

#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
#include <condition_variable>
#include <mutex>
#endif

namespace UE::HAL::Private
{

/**
 * A manual reset event that supports only one thread waiting and one thread notifying at a time.
 *
 * Only one waiting thread may call Reset() or the Wait() functions.
 * Only one notifying thread may call Notify() once until the event is reset.
 */
class FAppleManualResetEvent
{
public:
	FAppleManualResetEvent() = default;
	FAppleManualResetEvent(const FAppleManualResetEvent&) = delete;
	FAppleManualResetEvent& operator=(const FAppleManualResetEvent&) = delete;

	/**
	 * Resets the event to permit another Wait/Notify cycle.
	 *
	 * Must only be called by the waiting thread, and only when there is no possibility of waking
	 * occurring concurrently with the reset.
	 */
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	void Reset();
#else
	inline void Reset()
	{
		State.store(0, std::memory_order_relaxed);
	}
#endif

	/**
	 * Polls whether the event is in the notified state.
	 *
	 * @return True if notified, otherwise false.
	 */
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	bool Poll();
#else
	inline bool Poll()
	{
		return !!State.load(std::memory_order_acquire);
	}
#endif

	/**
	 * Waits for Notify() to be called.
	 *
	 * Notify() may be called prior to Wait(), and this will return immediately in that case.
	 */
	inline void Wait()
	{
		if (!State.load(std::memory_order_acquire))
		{
			WaitSlow();
		}
	}

	/**
	 * Waits for the wait time for Notify() to be called.
	 *
	 * Notify() may be called prior to WaitFor(), and this will return immediately in that case.
	 *
	 * @param WaitTime   Relative time after which waiting is canceled and the thread wakes.
	 * @return True if Notify() was called before the wait time elapsed, otherwise false.
	 */
	inline bool WaitFor(FMonotonicTimeSpan WaitTime)
	{
		return State.load(std::memory_order_acquire) || WaitForSlow(WaitTime);
	}

	/**
	 * Waits until the wait time for Notify() to be called.
	 *
	 * Notify() may be called prior to WaitUntil(), and this will return immediately in that case.
	 *
	 * @param WaitTime   Absolute time after which waiting is canceled and the thread wakes.
	 * @return True if Notify() was called before the wait time elapsed, otherwise false.
	 */
	inline bool WaitUntil(FMonotonicTimePoint WaitTime)
	{
		return State.load(std::memory_order_acquire) || WaitUntilSlow(WaitTime);
	}

	/**
	 * Notifies the waiting thread.
	 *
	 * Notify() may be called prior to one of the wait functions, and the eventual wait call will
	 * return immediately when that occurs.
	 */
	void Notify();

private:
	void WaitSlow();
	bool WaitForSlow(FMonotonicTimeSpan WaitTime);
	bool WaitUntilSlow(FMonotonicTimePoint WaitTime);

	// 0 = Reset, 1 = Notified
	// Remains 0 when the fallback is in use, which sends every wait to the slow functions that use the fallback.
	std::atomic<uint32> State = 0;

#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	// Used in place of State when the OS does not provide os_sync_wait_on_address.
	std::mutex FallbackLock;
	std::condition_variable FallbackCondition;
	bool bFallbackNotified = false;
#endif
};

} // UE::HAL::Private
