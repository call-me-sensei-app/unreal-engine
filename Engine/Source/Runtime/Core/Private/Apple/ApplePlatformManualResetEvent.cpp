// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Apple/ApplePlatformManualResetEvent.h"

#include "Async/Fundamental/Oversubscription.h"
#include "HAL/PlatformMath.h"

#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
#include <chrono>
#endif
#include <errno.h>
#include <limits>
#include <os/os_sync_wait_on_address.h>

namespace UE::HAL::Private
{

#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK

/**
 * Returns whether the OS provides os_sync_wait_on_address and os_sync_wake_by_address_all.
 *
 * Every function of the event must make the same choice between State and the fallback, which holds
 * because the result never changes while the process is running.
 */
static bool IsOsSyncAvailable()
{
	// Cached because the availability check calls into the OS and this is queried for every reset, wait, and notify.
	static const bool bAvailable = []
	{
		// The compiler only accepts the availability check as the condition of an if statement.
		if (__builtin_available(macOS 14.4, iOS 17.4, tvOS 17.4, visionOS 1.1, *))
		{
			return true;
		}
		return false;
	}();
	return bAvailable;
}

void FAppleManualResetEvent::Reset()
{
	if (IsOsSyncAvailable())
	{
		State.store(0, std::memory_order_relaxed);
	}
	else
	{
		std::unique_lock SelfLock(FallbackLock);
		bFallbackNotified = false;
	}
}

bool FAppleManualResetEvent::Poll()
{
	if (IsOsSyncAvailable())
	{
		return !!State.load(std::memory_order_acquire);
	}

	std::unique_lock SelfLock(FallbackLock);
	return bFallbackNotified;
}

#endif // UE_APPLE_MANUAL_RESET_EVENT_FALLBACK

/**
 * Waits while the state is 0 until woken or until the wait time elapses.
 *
 * The wait may return early, such as from being interrupted or from a transient failure to read the state,
 * which requires the caller to check the state and wait again if necessary.
 *
 * @param WaitTime   Relative time after which waiting is canceled. Must be greater than zero.
 * @return True if the wait time elapsed, otherwise false.
 */
inline static bool AppleWaitOnStateFor(std::atomic<uint32>& State, FMonotonicTimeSpan WaitTime)
{
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#endif
	// Wait without a timeout when the wait time is infinite or too large to represent in nanoseconds.
	const double RawWaitNs = WaitTime.ToSeconds() * 1'000'000'000.0;
	if (RawWaitNs >= double(std::numeric_limits<int64>::max()))
	{
		os_sync_wait_on_address(&State, 0, sizeof(uint32), OS_SYNC_WAIT_ON_ADDRESS_NONE);
		return false;
	}

	// A timeout of zero is invalid, and rounding up a positive wait time ensures that it is non-zero.
	const uint64 WaitNs = uint64(FPlatformMath::CeilToInt64(RawWaitNs));
	return os_sync_wait_on_address_with_timeout(&State, 0, sizeof(uint32), OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, WaitNs) == -1
		&& errno == ETIMEDOUT;
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
#pragma clang diagnostic pop
#endif
}

FORCENOINLINE void FAppleManualResetEvent::WaitSlow()
{
	LowLevelTasks::FOversubscriptionScope _;

#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	if (!IsOsSyncAvailable())
	{
		std::unique_lock SelfLock(FallbackLock);
		FallbackCondition.wait(SelfLock, [this] { return bFallbackNotified; });
		return;
	}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#endif

	for (;;)
	{
		if (State.load(std::memory_order_acquire))
		{
			return;
		}
		os_sync_wait_on_address(&State, 0, sizeof(uint32), OS_SYNC_WAIT_ON_ADDRESS_NONE);
	}
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
#pragma clang diagnostic pop
#endif
}

FORCENOINLINE bool FAppleManualResetEvent::WaitForSlow(FMonotonicTimeSpan WaitTime)
{
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	if (!IsOsSyncAvailable())
	{
		std::unique_lock SelfLock(FallbackLock);
		if (bFallbackNotified || WaitTime <= FMonotonicTimeSpan::Zero())
		{
			return bFallbackNotified;
		}

		LowLevelTasks::FOversubscriptionScope _;

		// Wait without a timeout when the wait time is infinite or large enough to overflow when added to the current time.
		const double RawWaitNs = WaitTime.ToSeconds() * 1'000'000'000.0;
		if (RawWaitNs >= double(std::numeric_limits<int64>::max() / 2))
		{
			FallbackCondition.wait(SelfLock, [this] { return bFallbackNotified; });
			return true;
		}

		const std::chrono::nanoseconds WaitNs(FPlatformMath::CeilToInt64(RawWaitNs));
		return FallbackCondition.wait_for(SelfLock, WaitNs, [this] { return bFallbackNotified; });
	}
#endif

	bool bNotified = !!State.load(std::memory_order_acquire);
	if (bNotified || WaitTime <= FMonotonicTimeSpan::Zero())
	{
		return bNotified;
	}

	LowLevelTasks::FOversubscriptionScope _;

	const bool bTimedOut = AppleWaitOnStateFor(State, WaitTime);
	bNotified = !!State.load(std::memory_order_acquire);
	if (LIKELY(bNotified || bTimedOut))
	{
		return bNotified;
	}

	// Handle a spurious wake by waiting until the wait time has elapsed one more time because WaitUntilSlow
	// handles spurious wakes in a loop and avoids exceeding the originally requested wake time by more than
	// the typical variation due to scheduling imprecision.
	return WaitUntilSlow(FMonotonicTimePoint::Now() + WaitTime);
}

FORCENOINLINE bool FAppleManualResetEvent::WaitUntilSlow(FMonotonicTimePoint WaitTime)
{
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	if (!IsOsSyncAvailable())
	{
		return WaitForSlow(WaitTime - FMonotonicTimePoint::Now());
	}
#endif

	if (State.load(std::memory_order_acquire))
	{
		return true;
	}

	FMonotonicTimeSpan WaitSpan = WaitTime - FMonotonicTimePoint::Now();
	if (WaitSpan <= FMonotonicTimeSpan::Zero())
	{
		return false;
	}

	LowLevelTasks::FOversubscriptionScope _;

	// The kernel converts a relative timeout to a mach_absolute_time deadline, which makes this equivalent to
	// os_sync_wait_on_address_with_deadline without converting from FMonotonicTimePoint to mach_absolute_time.
	for (;;)
	{
		if (AppleWaitOnStateFor(State, WaitSpan))
		{
			return !!State.load(std::memory_order_acquire);
		}

		if (State.load(std::memory_order_acquire))
		{
			return true;
		}

		WaitSpan = WaitTime - FMonotonicTimePoint::Now();
		if (WaitSpan <= FMonotonicTimeSpan::Zero())
		{
			return false;
		}
	}
}

void FAppleManualResetEvent::Notify()
{
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
	if (!IsOsSyncAvailable())
	{
		// The lock must be held until Notify() is finished accessing the event, otherwise the waiting thread
		// may destroy the event after its wait but before Notify() has finished.
		std::unique_lock SelfLock(FallbackLock);
		bFallbackNotified = true;
		FallbackCondition.notify_one();
		return;
	}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#endif

	if (State.exchange(1, std::memory_order_release) == 0)
	{
		// Waking a non-shared address never accesses memory at that address, which makes it safe for the
		// waiting thread to destroy the event as soon as it observes the notified state.
		os_sync_wake_by_address_all(&State, sizeof(uint32), OS_SYNC_WAKE_BY_ADDRESS_NONE);
	}
#if UE_APPLE_MANUAL_RESET_EVENT_FALLBACK
#pragma clang diagnostic pop
#endif
}

} // UE::HAL::Private
