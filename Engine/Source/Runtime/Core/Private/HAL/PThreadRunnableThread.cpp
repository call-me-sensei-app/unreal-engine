// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HAL/PThreadRunnableThread.h"
#include "Async/InheritedContext.h"
#include "Stats/Stats.h"

#if	PLATFORM_USE_PTHREADS


static void InitializeThreadLocalContext()
{
	UE::FInheritedContextBase InheritedContext;
	InheritedContext.CaptureInheritedContext();
}

uint32 FRunnableThreadPThread::Run()
{
	// Assume we'll fail init
	uint32 ExitCode = 1;
	check(Runnable);

	InitializeThreadLocalContext();

	// Initialize the runnable object
	if (Runnable->Init() == true)
	{
		// Initialization has completed, release the sync event
		ThreadInitSyncEvent->Trigger();

		// Setup TLS for this thread, used by FTlsAutoCleanup objects.
		SetTls();

		// Now run the task that needs to be done
		ExitCode = Runnable->Run();
		// Allow any allocated resources to be cleaned up
		Runnable->Exit();

#if STATS
		FThreadStats::Shutdown();
#endif
		FreeTls();
	}
	else
	{
		// Initialization has failed, release the sync event
		ThreadInitSyncEvent->Trigger();
	}

	return ExitCode;
}


#endif // PLATFORM_USE_PTHREADS
