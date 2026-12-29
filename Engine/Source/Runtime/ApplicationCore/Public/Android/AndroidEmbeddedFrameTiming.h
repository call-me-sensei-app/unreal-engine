// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/CriticalSection.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ScopeLock.h"
#include <atomic>
#include <time.h>
#include <errno.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <android/api-level.h>

namespace UE::Android
{
// Opt-in for the embedded Android single-viewport path. Keep the game clock
// tied to the same display slots as Vulkan, even when the driver permits
// many more buffers in flight. Neither the RHI nor the GPU waits on the GT.
class FEmbeddedFrameTiming
{
	struct FSample
	{
		uint64 Frame = 0;
		uint64 Target = 0;
		uint64 Interval = 0;
		uint64 Refresh = 0;
	};

	inline static std::atomic<bool> Enabled{false};
	inline static std::atomic<uint64> RHIFrame{0};
	inline static std::atomic<uint64> RenderWorkNs{0};
	inline static std::atomic<uint64> RHIWorkNs{0};
	inline static std::atomic<uint32> WorkGeneration{0};
	inline static FCriticalSection Lock;
	static FSample& Latest()
	{
		static FSample Sample;
		return Sample;
	}

public:
	static void Reset()
	{
		FScopeLock Guard(&Lock);
		Latest() = {};
		WorkGeneration.fetch_add(1, std::memory_order_relaxed);
		RenderWorkNs.store(0, std::memory_order_relaxed);
		RHIWorkNs.store(0, std::memory_order_relaxed);
	}

	static void SetEnabled(bool bEnable)
	{
		Enabled.store(bEnable, std::memory_order_relaxed);
		Reset();
	}

	// On pre-35 Android the ADPF session receives one elapsed work duration.
	// Include time ready to work but descheduled, excluding blocked/sleeping
	// time (fences, the swapchain and the frame pacer). Unavailable schedstat
	// or a counter reset falls back to the thread CPU clock alone.
	static uint64 ReadRunDelay()
	{
		struct FReader
		{
			int Fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
			~FReader() { if (Fd >= 0) close(Fd); }
		};
		static thread_local FReader Reader;
		char Buffer[128];
		if (Reader.Fd < 0) return MAX_uint64;
		const ssize_t Count = pread(Reader.Fd, Buffer, sizeof(Buffer) - 1, 0);
		if (Count <= 0) return MAX_uint64;
		Buffer[Count] = 0;
		char* End = nullptr;
		strtoull(Buffer, &End, 10);
		if (End == Buffer || *End != ' ') return MAX_uint64;
		const char* Begin = End + 1;
		const uint64 Wait = strtoull(Begin, &End, 10);
		return End != Begin && *End == ' ' ? Wait : MAX_uint64;
	}

	static void SampleRenderWork(bool bRHI, uint64 Frame)
	{
		if (!Enabled.load(std::memory_order_relaxed)) return;
		static const int Api = android_get_device_api_level();
		if (Api < 31 || Api >= 35) return;
		struct FBoundary
		{
			uint64 Frame = 0;
			uint64 Cpu = 0;
			uint32 Generation = 0;
			uint64 Delay = MAX_uint64;
		};
		static thread_local FBoundary Previous[2];
		FBoundary& Last = Previous[bRHI ? 1 : 0];
		const uint32 Generation = WorkGeneration.load(std::memory_order_relaxed);
		timespec Time{};
		if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &Time) != 0) return;
		const uint64 Cpu = uint64(Time.tv_sec) * 1000000000ull + Time.tv_nsec;
		const uint64 Delay = ReadRunDelay();
		if (Last.Cpu && Cpu > Last.Cpu && Last.Generation == Generation && Frame == Last.Frame + 1)
		{
			const uint64 Runnable = Delay != MAX_uint64 && Delay >= Last.Delay ? Delay - Last.Delay : 0;
			const uint64 Work = Cpu - Last.Cpu + Runnable;
			FScopeLock Guard(&Lock);
			if (Generation != WorkGeneration.load(std::memory_order_relaxed)) return;
			auto& Lane = bRHI ? RHIWorkNs : RenderWorkNs;
			// If the game thread consumes two completions together, retain
			// the busiest one. Do not sum pipelined work across frames.
			Lane.store(FMath::Max(Work, Lane.load(std::memory_order_relaxed)), std::memory_order_relaxed);
		}
		Last = { Frame, Cpu, Generation, Delay };
	}

	// Legacy ADPF accepts one duration for all three concurrent workers.
	// Use the busiest recent lane once. Never add overlapping work or wait
	// for a render fence to obtain a sample.
	static int64 ConsumeCpuWork(int64 GameWorkNs)
	{
		if (!Enabled.load(std::memory_order_relaxed)) return GameWorkNs;
		FScopeLock Guard(&Lock);
		const uint64 Render = RenderWorkNs.exchange(0, std::memory_order_relaxed);
		const uint64 RHI = RHIWorkNs.exchange(0, std::memory_order_relaxed);
		return FMath::Max(GameWorkNs, int64(FMath::Max(Render, RHI)));
	}

	// Only called on dedicated render and RHI threads. Android nice is
	// per thread. Preserve higher priorities and any later OS overrides.
	static void UpdateRenderPriority()
	{
		struct FPriority
		{
			bool bActive = false;
			int Original = 0;
			int Applied = 0;
		};
		static thread_local FPriority State;
		const bool bActive = Enabled.load(std::memory_order_relaxed);
		if (State.bActive == bActive) return;

		errno = 0;
		const int Current = getpriority(PRIO_PROCESS, 0);
		if (Current == -1 && errno != 0) return;
		State.bActive = bActive;
		if (bActive)
		{
			// Match the fork's Android TPri_TimeCritical nice value on
			// display workers. No real-time policy or core affinity changes.
			State.Original = State.Applied = Current;
			if (Current > -8 && setpriority(PRIO_PROCESS, 0, -8) == 0)
				State.Applied = -8;
			else if (Current > -4 && setpriority(PRIO_PROCESS, 0, -4) == 0)
				State.Applied = -4;
			else if (Current > 0 && setpriority(PRIO_PROCESS, 0, 0) == 0)
				State.Applied = 0;
		}
		else if (Current == State.Applied && Current != State.Original)
		{
			setpriority(PRIO_PROCESS, 0, State.Original);
		}
	}

	static void BeginRHIFrame(uint64 Frame)
	{
		RHIFrame.store(Frame, std::memory_order_relaxed);
	}

	static void Publish(uint64 Target, uint64 Interval, uint64 Refresh)
	{
		if (!Enabled.load(std::memory_order_relaxed)) return;
		FScopeLock Guard(&Lock);
		Latest() = {RHIFrame.load(std::memory_order_relaxed), Target, Interval, Refresh};
	}

	static uint64 WaitNs(uint64 Frame, uint64 LastFrame, uint64 Target, uint64 Interval, uint64 Refresh, uint64 Now)
	{
		// Ignore absent, stale or reordered samples (including a stopped viewport).
		if (!LastFrame || Frame <= LastFrame || Frame - LastFrame > 4 ||
			Interval < 16000000 || Interval > 17000000 ||
			(Refresh != Interval && (Interval % 2 != 0 || Refresh != Interval / 2))) return 0;
		const uint64 Slot = Target + (Frame - LastFrame) * Interval;
		// At one refresh per frame a late FIFO image cannot catch up on a
		// spare refresh. Keep one fewer pose in flight there. At two refreshes
		// retain the existing lead so transient CPU stalls have room to recover.
		const uint64 Lead = (Refresh == Interval ? 2 : 3) * Interval + Interval / 2;
		const uint64 Ready = Now + Lead;
		if (Slot <= Ready) return 0;
		// Drain a full queue gradually on enable. Never wait for a feedback event.
		return FMath::Min(Slot - Ready, 2 * Interval);
	}

	static void PaceGameThread(uint64 Frame)
	{
		if (!Enabled.load(std::memory_order_relaxed)) return;
		FSample Sample;
		{
			FScopeLock Guard(&Lock);
			Sample = Latest();
		}
		timespec Time{};
		if (!Sample.Frame || clock_gettime(CLOCK_MONOTONIC, &Time) != 0) return;
		const uint64 Now = uint64(Time.tv_sec) * 1000000000ull + Time.tv_nsec;
		const uint64 Wait = WaitNs(Frame, Sample.Frame, Sample.Target, Sample.Interval, Sample.Refresh, Now);
		if (Wait)
		{
			const uint64 Wake = Now + Wait;
			Time.tv_sec = Wake / 1000000000ull;
			Time.tv_nsec = Wake % 1000000000ull;
			clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &Time, nullptr);
		}
	}
};
}
