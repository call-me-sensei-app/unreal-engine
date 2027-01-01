// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"
#include "Tests/TestHarnessAdapter.h"

#if WITH_TESTS && PLATFORM_WINDOWS

#include "Async/Fundamental/Scheduler.h"
#include "Containers/Array.h"
#include "HAL/PlatformAffinity.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/Thread.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ScopeExit.h"
#include "Tasks/Task.h"
#include "Windows/WindowsHWrapper.h"

#include <atomic>

namespace UE::Tasks::Tests
{

TEST_CASE_NAMED(FSchedulerProcessorGroupTest, "System::Core::Tasks::Scheduler::ProcessorGroup", "[ApplicationContextMask][EngineFilter]")
{
	// A thread can only run in more than one processor group from Windows 11 and Windows Server 2022.
	const FProcessorGroupDesc& ProcessorGroups = FPlatformMisc::GetProcessorGroupDesc();
	if (!FPlatformProcess::SupportsMultithreading() || FPlatformProcess::IsProcessAffinitySet() ||
		ProcessorGroups.NumProcessorGroups < 2 || !FPlatformMisc::VerifyWindowsVersion(10, 0, 20348))
	{
		return;
	}

	// Few enough workers that a scheduler that fills the first group before the next puts every one in the first group.
	const int32 WorkerCount = 8;
	LowLevelTasks::FScheduler::Get().RestartWorkers(0, WorkerCount);
	ON_SCOPE_EXIT { LowLevelTasks::FScheduler::Get().RestartWorkers(); };

	// Keep every processor of the first group busy at a higher priority than the workers, which leaves a worker
	// that can run in another group no reason to stay in the first one.
	std::atomic<bool> bStop = false;
	TArray<FThread> BusyThreads;
	const int32 BusyThreadCount = FMath::CountBits64(ProcessorGroups.ThreadAffinities[0]);
	BusyThreads.Reserve(BusyThreadCount);
	for (int32 ThreadIndex = 0; ThreadIndex < BusyThreadCount; ++ThreadIndex)
	{
		BusyThreads.Emplace(TEXT("Test.Scheduler.ProcessorGroup"), [&bStop]
		{
			while (!bStop.load(std::memory_order_relaxed))
			{
			}
		}, 0, TPri_Normal, FThreadAffinity{FPlatformAffinity::GetNoAffinityMask(), 0});
	}

	// A new worker can run a task before the thread that created it has applied its processor group,
	// so hold every task until the workers have been running for a while.
	std::atomic<bool> bStart = false;
	std::atomic<uint32> GroupsSeen = 0;
	TArray<FTask> Tasks;
	Tasks.Reserve(WorkerCount);
	for (int32 TaskIndex = 0; TaskIndex < WorkerCount; ++TaskIndex)
	{
		Tasks.Add(Launch(TEXT("Test.Scheduler.ProcessorGroup"), [&bStart, &GroupsSeen]
		{
			while (!bStart.load(std::memory_order_relaxed))
			{
				FPlatformProcess::Yield();
			}
			const double EndTime = FPlatformTime::Seconds() + 2.0;
			do
			{
				// The waiting thread can run a task itself, and it is not a worker.
				if (LowLevelTasks::FScheduler::Get().IsWorkerThread())
				{
					PROCESSOR_NUMBER Processor;
					GetCurrentProcessorNumberEx(&Processor);
					GroupsSeen.fetch_or(uint32(1) << Processor.Group, std::memory_order_relaxed);
				}
			}
			while ((GroupsSeen.load(std::memory_order_relaxed) & ~uint32(1)) == 0 && FPlatformTime::Seconds() < EndTime);
		}, ETaskPriority::BackgroundNormal));
	}
	FPlatformProcess::Sleep(0.1f);
	bStart.store(true, std::memory_order_relaxed);
	Wait(Tasks);

	bStop.store(true, std::memory_order_relaxed);
	for (FThread& Thread : BusyThreads)
	{
		Thread.Join();
	}

	// Workers ran in a group other than the first one.
	CHECK((GroupsSeen.load() & ~uint32(1)) != 0);
}

} // UE::Tasks::Tests

#endif // WITH_TESTS && PLATFORM_WINDOWS
