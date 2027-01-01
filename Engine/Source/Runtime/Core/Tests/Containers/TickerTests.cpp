// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#if WITH_TESTS
#include "CoreTypes.h"
#include "Misc/AutomationTest.h"
#include "Tests/Benchmark.h"
#include "Containers/Ticker.h"
#include "Tasks/Task.h"
#include "Tests/Benchmark.h"


#include "Tests/TestHarnessAdapter.h"


template<uint32 NumDelegates, uint32 NumTicks>
void TSTickerPerfTest()
{
	FTSTicker Ticker;

	TArray<FTSTicker::FDelegateHandle> DelegateHandles;
	DelegateHandles.Reserve(NumDelegates);
	for (uint32 i = 0; i != NumDelegates; ++i)
	{
		DelegateHandles.Add(Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f, [](float DeltaTime) { return true; }));
	}

	for (uint32 i = 0; i != NumTicks; ++i)
	{
		Ticker.Tick(0.0f);
	}

	for (FTSTicker::FDelegateHandle& DelegateHandle : DelegateHandles)
	{
		FTSTicker::RemoveTicker(DelegateHandle);
	}
}

TEST_CASE_NAMED(FTSTickerTest,"System::Core::Containers::TSTicker::Base", "[ApplicationContextMask][EngineFilter]")
{
	{	// a delegate returning false is executed once
		FTSTicker Ticker;
		bool bExecuted = false;
		FTSTicker::FDelegateHandle DelegateHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
			[&bExecuted](float DeltaTime)
			{
				check(!bExecuted);
		bExecuted = true;
		return false;
			}
		);
		Ticker.Tick(0.0f);
		Ticker.Tick(0.0f);
		check(bExecuted);
		Ticker.RemoveTicker(DelegateHandle);
	}

	{	// a delegate returning true is executed multiple times
		FTSTicker Ticker;
		uint32 NumExecuted = 0;
		FTSTicker::FDelegateHandle DelegateHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
			[&NumExecuted](float DeltaTime)
			{
				++NumExecuted;
		return true;
			}
		);
		Ticker.Tick(0.0f);
		Ticker.Tick(0.0f);
		check(NumExecuted == 2);
		Ticker.RemoveTicker(DelegateHandle);
	}

	{	// a delegate removal while it's being ticked doesn't return until its execution finished
		using namespace UE::Tasks;

		FTSTicker Ticker;

		FTaskEvent DelegateResumeEvent{ UE_SOURCE_LOCATION };
		FTSTicker::FDelegateHandle DelegateHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
			[&DelegateResumeEvent](float DeltaTime)
			{
				DelegateResumeEvent.Wait();
		return false;
			}
		);

		FTask RemoveTickerTask = Launch(UE_SOURCE_LOCATION,
			[&Ticker, &DelegateHandle]
			{
				FPlatformProcess::Sleep(0.1f); // let the ticking start and the delegate block on the event
			Ticker.RemoveTicker(DelegateHandle);
			}
			);

		FTask TickTask = Launch(UE_SOURCE_LOCATION,
			[&Ticker]
			{
				Ticker.Tick(0.0);
			}
			);

		FPlatformProcess::Sleep(0.1f); // let workers pick up the tasks and start execution

		verify(!TickTask.Wait(FTimespan::FromSeconds(0.1))); // tick is blocked because the delegate is blocked
		verify(!RemoveTickerTask.Wait(FTimespan::FromSeconds(0.1))); // removal is blocked because the delegate is blocked

		DelegateResumeEvent.Trigger();

		verify(TickTask.Wait(FTimespan::FromSeconds(0.1)));
		verify(RemoveTickerTask.Wait(FTimespan::FromSeconds(0.1)));
	}

	if (FPlatformProcess::SupportsMultithreading())
	{	// removing a not-yet-due ticker concurrently with Tick() doesn't block and the delegate never fires
		using namespace UE::Tasks;

		FTSTicker Ticker;

		std::atomic<bool> bFired{ false };
		FTSTicker::FDelegateHandle DelegateHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 1000.0f,
			[&bFired](float DeltaTime)
			{
				bFired = true;
		return false;
			}
		);

		std::atomic<bool> bQuit{ false };
		FTask TickTask = Launch(UE_SOURCE_LOCATION,
			[&Ticker, &bQuit]
			{
				while (!bQuit)
				{
					Ticker.Tick(0.0f);
				}
			}
			);

		FPlatformProcess::Sleep(0.05f); // let ticking start

		FTask RemoveTickerTask = Launch(UE_SOURCE_LOCATION,
			[&Ticker, &DelegateHandle]
			{
				Ticker.RemoveTicker(DelegateHandle);
			}
			);

		verify(RemoveTickerTask.Wait(FTimespan::FromSeconds(1))); // removal must not block: the element is never actually executed

		bQuit = true;
		verify(TickTask.Wait(FTimespan::FromSeconds(1)));

		check(!bFired);
	}

	{	// a delegate removal from inside the delegate execution (used to be a deadlock)
		FTSTicker Ticker;
		FTSTicker::FDelegateHandle DelegateHandle;
		DelegateHandle = Ticker.AddTicker(nullptr, 0.0f, [&DelegateHandle](float) { FTSTicker::RemoveTicker(DelegateHandle); return true; });
		Ticker.Tick(0.0f);
	}

	{	// same delegate removed multiple times (used to be an assert)
		FTSTicker Ticker;
		FTSTicker::FDelegateHandle DelegateHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f, [](float) { return true; /* keep ticking*/ });
		FTSTicker::RemoveTicker(DelegateHandle);
		FTSTicker::RemoveTicker(DelegateHandle);
	}

	{	// check that delegate is called in the same tick that it was added, for backward compatibility with the previous implementation
		FTSTicker Ticker;
		bool bTicked = false;
		Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
			[&Ticker, &bTicked](float)
			{
				Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
				[&bTicked](float)
					{
						bTicked = true;
		return false;
					}
		);
		return false;
			}
		);
		Ticker.Tick(0.0f);
		check(bTicked);
	}

	// multithreaded stress test
	{
		using namespace UE::Tasks;

		FTSTicker Ticker;

		std::atomic<bool> bQuit{ false };
		FTask TickTask = Launch(UE_SOURCE_LOCATION,
			[&Ticker, &bQuit]
			{
				while (!bQuit)
				{
					Ticker.Tick(0.0f);
				}
			}
			);

		TArray<FTask> Tasks;
		Tasks.Reserve(500);
		for (int i = 0; i != 10; ++i)
		{
			Tasks.Add(Launch(UE_SOURCE_LOCATION,
				[&Ticker, &bQuit]
				{
					while (!bQuit)
					{
						FTSTicker::FDelegateHandle DelegateHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
							[](float DeltaTime)
							{
								return true;
							}
						);

						FTask RemoveTickerTask = Launch(UE_SOURCE_LOCATION,
							[DelegateHandle = MoveTemp(DelegateHandle)]
							{
								FTSTicker::RemoveTicker(DelegateHandle);
							}
							);
						RemoveTickerTask.Wait();
					}
				}
				));
		}

		FPlatformProcess::Sleep(0.3f); // let it run for a while
		bQuit = true;
		Tasks.Add(TickTask);
		verify(Wait(Tasks, FTimespan::FromSeconds(5)));
	}

	UE_BENCHMARK(5, TSTickerPerfTest<100, 100>);

}

TEST_CASE_NAMED(FTSTickerNestedTickTest, "System::Core::Containers::TSTicker::NestedTick", "[ApplicationContextMask][EngineFilter]")
{
	// a delegate ticks its own ticker again, for example a blocking wait that ticks the core ticker (used to be an assert).
	// The nested call ticks only the delegates that the outer call does not hold, and all the delegates stay registered.
	FTSTicker Ticker;

	uint32 NumBeforeExecuted = 0;
	uint32 NumNestingExecuted = 0;
	uint32 NumAfterExecuted = 0;
	uint32 NumAddedExecuted = 0;

	FTSTicker::FDelegateHandle BeforeHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f, [&NumBeforeExecuted](float) { ++NumBeforeExecuted; return true; });
	FTSTicker::FDelegateHandle NestingHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
		[&Ticker, &NumNestingExecuted, &NumAddedExecuted](float)
		{
			if (NumNestingExecuted++ == 0)
			{
				// a delegate added during the outer call is ticked by the nested calls
				Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f, [&NumAddedExecuted](float) { ++NumAddedExecuted; return true; });
				Ticker.Tick(0.0f);
				check(NumAddedExecuted == 1);
				Ticker.Tick(0.0f);
				check(NumAddedExecuted == 2);
			}
			return true;
		}
	);
	FTSTicker::FDelegateHandle AfterHandle = Ticker.AddTicker(UE_SOURCE_LOCATION, 0.0f, [&NumAfterExecuted](float) { ++NumAfterExecuted; return true; });

	Ticker.Tick(0.0f);
	check(NumBeforeExecuted == 1);
	check(NumNestingExecuted == 1);
	check(NumAfterExecuted == 1);
	check(NumAddedExecuted == 2);

	Ticker.Tick(0.0f);
	check(NumBeforeExecuted == 2);
	check(NumNestingExecuted == 2);
	check(NumAfterExecuted == 2);
	check(NumAddedExecuted == 3);

	FTSTicker::RemoveTicker(BeforeHandle);
	FTSTicker::RemoveTicker(NestingHandle);
	FTSTicker::RemoveTicker(AfterHandle);

	// a nested call that has no delegates of its own still adds its delta time, so the delegates that the outer call holds get it
	{
		FTSTicker TimeTicker;
		uint32 NumDelayedExecuted = 0;
		bool bNestedTicked = false;

		FTSTicker::FDelegateHandle DelayedHandle = TimeTicker.AddTicker(UE_SOURCE_LOCATION, 10.0f, [&NumDelayedExecuted](float) { ++NumDelayedExecuted; return true; });
		FTSTicker::FDelegateHandle NestingTimeHandle = TimeTicker.AddTicker(UE_SOURCE_LOCATION, 0.0f,
			[&TimeTicker, &bNestedTicked](float)
			{
				if (!bNestedTicked)
				{
					bNestedTicked = true;
					TimeTicker.Tick(11.0f);
				}
				return true;
			}
		);

		TimeTicker.Tick(0.0f);
		check(NumDelayedExecuted == 0);

		TimeTicker.Tick(0.0f);
		check(NumDelayedExecuted == 1);

		FTSTicker::RemoveTicker(DelayedHandle);
		FTSTicker::RemoveTicker(NestingTimeHandle);
	}
}

TEST_CASE_NAMED(ExecuteOnGameThreadTest, "System::Core::Containers::TSTicker::ExecuteOnGameThreadTest", "[ApplicationContextMask][EngineFilter]")
{
	{
		uint32 NumExecuted = 0;
		ExecuteOnGameThread(UE_SOURCE_LOCATION, [&NumExecuted] { ++NumExecuted; });
		check(NumExecuted == 0);

		FTSTicker::GetCoreTicker().Tick(0.0f); // the command above is executed by the core ticker
		check(NumExecuted == 1);

		FTSTicker::GetCoreTicker().Tick(0.0f); // tick again to check that the command was executed only once
		check(NumExecuted == 1);
	}

	{	// mutable functor
		ExecuteOnGameThread(UE_SOURCE_LOCATION, [i = 0]() mutable { ++i; });
	}
}

#endif // WITH_TESTS