// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// wasm.TestOutOfMemory <mode>: a test of the out-of-memory stop (UE-412389), not in Shipping. It calls
// FPlatformMemory::OnOutOfMemory as an allocation that failed would, from one thread or from two close together, so the page's
// out-of-memory card can be checked: it must show the FIRST error (3333333333 bytes, alignment 16), never freeze. Run it from
// the command line with -ExecCmds="wasm.TestOutOfMemory <mode>" (the game thread, at the first engine tick). Modes:
// - single:                     the game thread runs out of memory
// - main:                       the browser main thread runs out of memory
// - main-first:                 the browser main thread first; 0.3 s later the game thread
// - worker-second:              the game thread first; while it is inside the handler (the OOM delegate), a task worker thread
// - main-second:                the game thread first; while it is inside the handler, the browser main thread. The game
//                               thread's fatal error ends in an exception its worker's message handler catches, so Emscripten
//                               marks the thread crashed and a browser main thread that waits gives up its wait
// - main-second-stuck:          as main-second, but the first caller's report does not finish (it stays in the delegate for
//                               120 s, as a report that waits on a log flush or a handler would)
// - callback-first-main-second: the first caller is a worker running a JavaScript callback (a timer on a thread kept alive for
//                               its event loop, as fetch, WebSocket or WebGPU callbacks run): its fatal error's exception
//                               leaves the callback without the crashed mark, so a browser main thread that waits is never
//                               released. While it is inside the handler, the browser main thread
// - graphics:                   the game thread calls the stop with no allocation size (FPlatformMemory::OnGraphicsOutOfMemory): the card
//                               reads "Ran out of memory: the graphics device reported it is out of memory (no allocation size)."
// - graphics-then-sized:        graphics first; while it is inside the handler, a task worker calls the sized stop, which must
//                               print the first (graphics) error
// Each caller prints "WASM_OOM_TEST <which> enters <size>" just before it calls the handler, with console.log on its own
// thread (not through the browser main thread, as the engine's output is), so a harness sees it when the page is frozen.

#include "CoreTypes.h"

#if !UE_BUILD_SHIPPING && !(defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD)

#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CoreDelegates.h"
#include "Tasks/Task.h"
#include <atomic>
#include <emscripten/console.h>
#include <emscripten/emscripten.h>
#include <emscripten/eventloop.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <stdio.h>

namespace UE::Wasm::Memory::Private
{
	constexpr uint64 TestFirstSize = 3333333333ull;
	constexpr uint32 TestFirstAlignment = 16;
	constexpr uint64 TestSecondSize = 1111111111ull;
	constexpr uint32 TestSecondAlignment = 64;

	enum class ETestSecondCaller : int32 { None, BrowserMain, Worker };
	std::atomic<int32> GTestSecondCaller{int32(ETestSecondCaller::None)};
	/** How long the first caller stays in the delegate after it started the second one */
	std::atomic<float> GTestFirstStaysSeconds{0.5f};

	void TestCallOutOfMemory(const char* Which, uint64 Size, uint32 Alignment)
	{
		char Line[128];
		snprintf(Line, sizeof(Line), "WASM_OOM_TEST %s enters %llu", Which, (unsigned long long)Size);
		emscripten_console_log(Line);
		FPlatformMemory::OnOutOfMemory(Size, Alignment);
	}

	void TestFirstOnBrowserMain(void*)
	{
		TestCallOutOfMemory("first(main)", TestFirstSize, TestFirstAlignment);
	}

	void TestSecondOnBrowserMain(void*)
	{
		TestCallOutOfMemory("second(main)", TestSecondSize, TestSecondAlignment);
	}

	/** The OOM delegate: the first caller is inside the handler (after its logging, before its fatal error). Starts the
	 *  second caller and stays a while (GTestFirstStaysSeconds), so the second one calls the handler while the first one has
	 *  not ended the page */
	void TestOnFirstInsideHandler()
	{
		const ETestSecondCaller Second = ETestSecondCaller(GTestSecondCaller.exchange(int32(ETestSecondCaller::None)));
		if (Second == ETestSecondCaller::None)
		{
			return;
		}
		emscripten_console_log("WASM_OOM_TEST first caller is inside the handler");
		if (Second == ETestSecondCaller::BrowserMain)
		{
			emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), &TestSecondOnBrowserMain, nullptr);
		}
		else
		{
			UE::Tasks::Launch(UE_SOURCE_LOCATION, []() { TestCallOutOfMemory("second(worker)", TestSecondSize, TestSecondAlignment); });
		}
		FPlatformProcess::Sleep(GTestFirstStaysSeconds.load());
	}

	/** A worker kept alive for its event loop: the first caller runs in a timer callback there */
	void* TestCallbackThread(void*)
	{
		emscripten_set_timeout([](void*) { TestCallOutOfMemory("first(callback)", TestFirstSize, TestFirstAlignment); }, 0.0, nullptr);
		emscripten_exit_with_live_runtime();
	}

	void TestOutOfMemory(const TArray<FString>& Args)
	{
		const FString Mode = Args.Num() ? Args[0] : FString(TEXT("single"));
		if (Mode == TEXT("main"))
		{
			emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), &TestFirstOnBrowserMain, nullptr);
			return;
		}
		if (Mode == TEXT("main-first"))
		{
			emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), &TestFirstOnBrowserMain, nullptr);
			FPlatformProcess::Sleep(0.3f);
			TestCallOutOfMemory("second(game)", TestSecondSize, TestSecondAlignment);
			return;
		}
		if (Mode == TEXT("callback-first-main-second"))
		{
			GTestSecondCaller.store(int32(ETestSecondCaller::BrowserMain));
			FCoreDelegates::GetOutOfMemoryDelegate().AddStatic(&TestOnFirstInsideHandler);
			pthread_t Thread;
			if (pthread_create(&Thread, nullptr, &TestCallbackThread, nullptr) == 0)
			{
				pthread_detach(Thread);
			}
			return;
		}
		if (Mode == TEXT("graphics") || Mode == TEXT("graphics-then-sized"))
		{
			// The stop with no allocation size (FPlatformMemory::OnGraphicsOutOfMemory, the WebGPU RHI's uncaptured out-of-memory
			// error). graphics-then-sized: while it is inside the handler, a task worker calls the sized stop, which must print
			// the first error, the graphics one
			if (Mode == TEXT("graphics-then-sized"))
			{
				GTestSecondCaller.store(int32(ETestSecondCaller::Worker));
				GTestFirstStaysSeconds.store(0.5f);
				FCoreDelegates::GetOutOfMemoryDelegate().AddStatic(&TestOnFirstInsideHandler);
			}
			emscripten_console_log("WASM_OOM_TEST first(game) enters graphics");
			FPlatformMemory::OnGraphicsOutOfMemory();
		}
		if (Mode == TEXT("main-second") || Mode == TEXT("main-second-stuck") || Mode == TEXT("worker-second"))
		{
			GTestSecondCaller.store(int32(Mode == TEXT("worker-second") ? ETestSecondCaller::Worker : ETestSecondCaller::BrowserMain));
			GTestFirstStaysSeconds.store(Mode == TEXT("main-second-stuck") ? 120.0f : 0.5f);
			FCoreDelegates::GetOutOfMemoryDelegate().AddStatic(&TestOnFirstInsideHandler);
		}
		else if (Mode != TEXT("single"))
		{
			emscripten_console_log("WASM_OOM_TEST unknown mode (single, main, main-first, worker-second, main-second, main-second-stuck, callback-first-main-second, graphics, graphics-then-sized)");
			return;
		}
		TestCallOutOfMemory("first(game)", TestFirstSize, TestFirstAlignment);
	}

	FAutoConsoleCommand GTestOutOfMemoryCommand(TEXT("wasm.TestOutOfMemory"),
		TEXT("Test of the out-of-memory stop (not in Shipping): single | main | main-first | worker-second | main-second | main-second-stuck | callback-first-main-second | graphics | graphics-then-sized. The page must show the first error"),
		FConsoleCommandWithArgsDelegate::CreateStatic(&TestOutOfMemory));
}

#endif // !UE_BUILD_SHIPPING
