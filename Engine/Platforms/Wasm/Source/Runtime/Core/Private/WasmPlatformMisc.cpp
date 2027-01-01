// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Misc OS functions on Wasm.

#include "WasmPlatformMisc.h"
#include "WasmPlatformCrashContext.h"
#include "WasmStartup.h"
#include "CoreGlobals.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeLock.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ConfigUtilities.h"
#include "HAL/IConsoleManager.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Guid.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Parse.h"
#include "Misc/Optional.h"
#include "Misc/CString.h"
#include "Math/UnrealMathUtility.h"
#include "Containers/StringConv.h"
#include "Logging/LogMacros.h"
#include <emscripten/emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <emscripten/console.h>
#include <atomic>
#include <mutex>
#include <string>
#include <stdio.h>
#include <string.h>

namespace UE::Wasm::Private
{
	std::atomic<int32> GReturnCode{-1};

	/** The last message box (MessageBoxExt) and the exit message RequestExit took from it. Any thread; function-local, so a box
	 *  during static init finds it constructed */
	struct FMessageBoxState
	{
		FCriticalSection Lock;
		FString LastText;
		uint64 LastFrame = 0;
		bool bLastQuestion = false;
		bool bHasLast = false;
		FString ExitText;
		bool bExitQuestion = false;
	};
	static FMessageBoxState& MessageBoxState()
	{
		static FMessageBoxState State;
		return State;
	}
}

void FWasmPlatformMisc::PlatformPreInit()
{
	// (the generic version starts the crash context's session)
	FGenericPlatformMisc::PlatformPreInit();
	UE::Wasm::CrashReport::Initialize();
}

/** The renderer tier the page picked: -WebGPUNoSM5 the mobile tier, -WebGPUSM5 the desktop tier, else the project's
 *  bTargetDesktopTier (the rule WebGPUDevice.cpp's WebGPUWantsDesktopTier follows; the device can still fall back to mobile) */
static bool WasmWantsMobileTier()
{
	if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoSM5")))
	{
		return true;
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUSM5")))
	{
		return false;
	}
	bool bDesktop = false;
	if (GConfig)
	{
		GConfig->GetBool(TEXT("/Script/WasmTargetPlatform.WasmTargetSettings"), TEXT("bTargetDesktopTier"), bDesktop, GEngineIni);
	}
	return !bDesktop;
}

// -WasmLogChannel: LocalPrint also posts each line to BroadcastChannel 'ue-log' (set once in PlatformInit)
static std::atomic<bool> GWasmLogChannel{false};

/**
 * The display's refresh rate as the default frame rate limit (UE-411711): UGameUserSettings::GetEffectiveFrameRateLimit uses it while
 * FrameRateLimit is 0 (no limit set), so a project's DefaultGameUserSettings.ini, a player's saved limit, device profiles, -ExecCmds
 * and the console keep their usual say, and nothing is saved. The page measures the rate with requestAnimationFrame
 * (index.html: window.ueDisplayHz, rounded to a common rate); it is read at every call, so a measurement that finishes late (a
 * background tab) applies at the next settings apply. When t.MaxFPS was set above Scalability (-dpcvars=t.MaxFPS=0 for an
 * uncapped measurement, -ini:Engine:[ConsoleVariables], a device profile, the console), its value is returned instead, so the settings apply keeps it.
 * 0 without a measured rate (Node, a page without the measurement)
 */
float FWasmPlatformMisc::GetDefaultFrameRateLimit()
{
	if (FWasmStartup::IsNode())
	{
		return 0.0f;
	}
	// UEngine::SetMaxFPS writes t.MaxFPS at the priority it was last set with, so a value set above Scalability (-dpcvars,
	// -ini:Engine:[ConsoleVariables], a device profile, the console) would be replaced by the display's rate at each settings
	// apply: keep it
	const IConsoleVariable* MaxFPS = IConsoleManager::Get().FindConsoleVariable(TEXT("t.MaxFPS"));
	if (MaxFPS != nullptr && (MaxFPS->GetFlags() & ECVF_SetByMask) > ECVF_SetByScalability)
	{
		return MaxFPS->GetFloat();
	}
	const int32 Hz = MAIN_THREAD_EM_ASM_INT({
		var Hz = (typeof globalThis !== "undefined" && globalThis["ueDisplayHz"]) ? Number(globalThis["ueDisplayHz"]) : 0;
		return (Hz > 0 && Hz < 1000) ? Math.round(Hz) : 0;
	});
	// GameUserSettings applies its settings on the game thread only
	static int32 LoggedHz = 0;
	if (Hz > 0 && Hz != LoggedHz)
	{
		LoggedHz = Hz;
		UE_LOGF(LogInit, Log, "Wasm: display refresh rate %d Hz is the default frame rate limit (GameUserSettings FrameRateLimit 0)", Hz);
	}
	return static_cast<float>(Hz);
}

void FWasmPlatformMisc::PlatformInit()
{
	GWasmLogChannel.store(FCommandLine::IsInitialized() && FParse::Param(FCommandLine::Get(), TEXT("WasmLogChannel")), std::memory_order_relaxed);
	UE_LOGF(LogInit, Log, "Wasm: %d logical cores reported by the browser, %d worker threads", NumberOfCoresIncludingHyperthreads(), NumberOfWorkerThreadsToSpawn());
	if (FCommandLine::IsInitialized() && FParse::Param(FCommandLine::Get(), TEXT("Messaging")))
	{
		UE_LOGF(LogInit, Warning, "Wasm: -messaging is not supported in a browser, so Session Frontend can't see this session. Use Unreal Insights through ws_relay.py instead (Debugging.md).");
	}
	// The mobile tier's start-up settings, the [WebGPU.ES3_1.Startup] section of the engine ini, at device-profile priority (a
	// project overrides them in its own Config/Wasm/WasmEngine.ini section of that name). FEngineLoop calls PlatformInit after
	// the ini's console variables and before the IoDispatcher, the RHI and the device profiles start, so settings those read
	// once at start-up (s.IoDispatcherCacheSizeMB) apply; the desktop tier's own section, [WebGPU.SM5], applies at RHI init
	if (GConfig && WasmWantsMobileTier())
	{
		UE::ConfigUtilities::ApplyCVarSettingsFromIni(TEXT("WebGPU.ES3_1.Startup"), *GEngineIni, ECVF_SetByDeviceProfile);
	}
	// The crash context's session as the config has it now, for a crash that never reaches C++ (a wasm trap) from here on
	UE::Wasm::CrashReport::UpdateSessionTemplate();
}

int32 FWasmPlatformMisc::NumberOfCoresIncludingHyperthreads()
{
	static int32 Cores = FMath::Max(1, emscripten_num_logical_cores());
	return Cores;
}

int32 FWasmPlatformMisc::NumberOfCores()
{
	return FMath::Max(2, NumberOfCoresIncludingHyperthreads() / 2);
}

int32 FWasmPlatformMisc::NumberOfWorkerThreadsToSpawn()
{
	// Every pthread is a Worker, and WebKit copies the module's data and table into each one: -WebWorkerThreads=<n> caps the
	// task-graph workers (the page passes 2 on the mobile tier, wasm-compat.js; the engine's Workers see the host's logical
	// cores, whatever the page emulates)
	int32 Override = 0;
	if (FCommandLine::IsInitialized() && FParse::Value(FCommandLine::Get(), TEXT("-WebWorkerThreads="), Override) && Override > 0)
	{
		return FMath::Clamp(Override, 1, 12);
	}
	// The pthread pool is min(hardwareConcurrency, 16) + 4; leave room for the named threads (render, audio, IO, physics)
	return FMath::Clamp(NumberOfCoresIncludingHyperthreads() - 4, 2, 12);
}

int32 FWasmPlatformMisc::NumberOfIOWorkerThreadsToSpawn()
{
	// GIOThreadPool: 1 thread instead of 4. The web's file reads go through the IoDispatcher's own thread and the fetch
	// backend, and every thread is a Worker with its own memory (in Chrome about 28 MB once the game runs)
	return 1;
}

const TCHAR* FWasmPlatformMisc::GetDefaultDeviceProfileName()
{
	return TEXT("Wasm");
}

/** Main thread: 1 when the device has a touch screen, plus 2 when touch is its primary pointer (a phone or a tablet) */
EM_JS(int, WasmPlatformMisc_TouchScreen, (), {
	var Touch = typeof navigator !== "undefined" && navigator.maxTouchPoints > 0;
	var Coarse = typeof matchMedia === "function" && matchMedia("(pointer: coarse)").matches;
	return (Touch ? 1 : 0) | (Touch && Coarse ? 2 : 0);
});

namespace
{
	/** WasmPlatformMisc_TouchScreen, asked once (the page answers on the main thread) */
	int32 TouchScreen()
	{
		static const int32 Value = []()
		{
#if UE_WASM_NO_PTHREAD
			return int32(WasmPlatformMisc_TouchScreen());
#else
			if (emscripten_is_main_runtime_thread())
			{
				return int32(WasmPlatformMisc_TouchScreen());
			}
			int32 Result = 0;
			emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
				[](void* Out) { *static_cast<int32*>(Out) = WasmPlatformMisc_TouchScreen(); }, &Result);
			return Result;
#endif
		}();
		return Value;
	}
}

bool FWasmPlatformMisc::SupportsTouchInput()
{
	static const bool bSupports = (TouchScreen() & 1) != 0;
	return bSupports;
}

bool FWasmPlatformMisc::HasTouchPrimaryPointer()
{
	static const bool bHas = (TouchScreen() & 2) != 0;
	return bHas;
}

bool FWasmPlatformMisc::GetUseVirtualJoysticks()
{
	// As on Android: -joystick on the command line means the game is played with a gamepad
	static const bool bUse = HasTouchPrimaryPointer() && !FParse::Param(FCommandLine::Get(), TEXT("joystick"));
	return bUse;
}

/** Posts a log line to BroadcastChannel 'ue-log', where a page's log overlay can read it from any thread (-WasmLogChannel) */
// The address as a double, as WasmStartup.cpp does, so JavaScript gets a Number, not a wasm64 BigInt pointer
EM_JS(void, WasmPlatformMisc_BroadcastLine, (double Line), {
	try {
		if (typeof BroadcastChannel === "undefined") { return; }
		if (!globalThis.__ueLogChannel) { globalThis.__ueLogChannel = new BroadcastChannel("ue-log"); }
		globalThis.__ueLogChannel.postMessage(UTF8ToString(Line));
	} catch (Error) {
	}
});

namespace UE::Wasm::Private
{
	/**
	 * A pthread's LocalPrint lines on their way to the browser main thread's console, where the browser keeps a Worker's console
	 * output out of the page's console (FWasmStartup::IsWorkerLogOnMainThread: WebKit). A line is appended under a short lock
	 * and the thread goes on: one task on the main thread's system queue (emscripten_proxy_async, the queue the WebGPU executor
	 * also uses) prints every line queued until it runs, so a log-heavy frame costs the logging thread a copy per line and the
	 * main thread one task per batch, and no thread ever waits for the main thread. Lines keep the order they were logged in
	 * (the log thread, the game thread and others take the same lock), and the main thread prints what is queued before a line
	 * of its own. Up to MaxPendingBytes wait while the main thread is busy (a long pipeline creation at load); past that a line
	 * is dropped and counted, and the next batch says how many. Never destroyed: a pthread may still log at exit
	 */
	struct FWorkerLogQueue
	{
		static constexpr size_t MaxPendingBytes = 4 * 1024 * 1024;
		std::mutex Mutex;
		std::string Pending;		// each line ends with its '\0'
		uint32 Dropped = 0;
		bool bTaskQueued = false;
	};

	static FWorkerLogQueue& WorkerLogQueue()
	{
		static FWorkerLogQueue* Queue = new FWorkerLogQueue();
		return *Queue;
	}

	/** On the browser main thread: prints the queued lines, one console line each, in their order. bFromTask: the queued task
	 *  runs it (the next worker line queues a task again); a direct call from the main thread's own line leaves the queued task
	 *  in place, so one task stays queued at most */
	static void PrintQueuedWorkerLines(bool bFromTask)
	{
		FWorkerLogQueue& Queue = WorkerLogQueue();
		std::string Lines;
		uint32 Dropped = 0;
		{
			std::lock_guard<std::mutex> Lock(Queue.Mutex);
			Lines.swap(Queue.Pending);
			Dropped = Queue.Dropped;
			Queue.Dropped = 0;
			if (bFromTask)
			{
				Queue.bTaskQueued = false;
			}
		}
		for (size_t Offset = 0; Offset < Lines.size(); Offset += strlen(Lines.data() + Offset) + 1)
		{
			emscripten_console_log(Lines.data() + Offset);
		}
		if (Dropped > 0)
		{
			char Note[160];
			snprintf(Note, sizeof(Note), "LogWasm: Warning: %u log lines of other threads were dropped while the browser main thread was busy", Dropped);
			emscripten_console_log(Note);
		}
	}

	/** On a pthread: queues the line (Length bytes, no terminator needed) for the main thread's console */
	static void QueueWorkerLine(const ANSICHAR* Line, int32 Length)
	{
		FWorkerLogQueue& Queue = WorkerLogQueue();
		bool bQueueTask = false;
		{
			std::lock_guard<std::mutex> Lock(Queue.Mutex);
			if (Queue.Pending.size() + size_t(Length) + 1 > FWorkerLogQueue::MaxPendingBytes)
			{
				++Queue.Dropped;
			}
			else
			{
				Queue.Pending.append(Line, size_t(Length));
				Queue.Pending.push_back('\0');
			}
			bQueueTask = !Queue.bTaskQueued;
			Queue.bTaskQueued = true;
		}
		if (bQueueTask
#if !UE_WASM_NO_PTHREAD
			&& !emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
				[](void*) { PrintQueuedWorkerLines(true); }, nullptr)
#endif
			)
		{
			// not queued: the next line tries again (the lines wait, or a main-thread line prints them)
			std::lock_guard<std::mutex> Lock(Queue.Mutex);
			Queue.bTaskQueued = false;
		}
	}
}

void FWasmPlatformMisc::LocalPrint(const TCHAR* Str)
{
	// Each call is one console line in the browser
	FTCHARToUTF8 Utf8(Str);
	int32 Length = Utf8.Length();
	while (Length > 0 && (Utf8.Get()[Length - 1] == '\n' || Utf8.Get()[Length - 1] == '\r'))
	{
		--Length;
	}
	if (Length > 0)
	{
		TArray<ANSICHAR> Line;
		Line.Append(Utf8.Get(), Length);
		Line.Add('\0');
		// Off the main thread, the worker's own console where the browser shows it in the page's (Chromium, Firefox): emscripten_out
		// proxies each line to the main thread, which is also the WebGPU executor, so during long main-thread work (pipeline
		// creation at load) lines arrived in bursts tens of seconds late. Where it does not (WebKit), a batch for the main thread
		if (GWasmLogChannel.load(std::memory_order_relaxed))
		{
			WasmPlatformMisc_BroadcastLine(double(UPTRINT(Line.GetData())));
		}
		// In Node a worker's console.log goes through the parent asynchronously and is lost when ExitProcess ends the
		// process (WasmSmoke printed nothing after PreInit), so Node keeps emscripten_out
		if (FWasmStartup::IsNode())
		{
			emscripten_out(Line.GetData());
		}
#if UE_WASM_NO_PTHREAD
		else
		{
			emscripten_out(Line.GetData());
		}
#else
		else if (emscripten_is_main_runtime_thread())
		{
			// The other threads' lines logged before this one first, where they come through this thread (WebKit)
			if (FWasmStartup::IsWorkerLogOnMainThread())
			{
				UE::Wasm::Private::PrintQueuedWorkerLines(false);
			}
			emscripten_out(Line.GetData());
		}
		else if (FWasmStartup::IsWorkerLogOnMainThread())
		{
			// WebKit shows a Worker's console apart from the page's (UE-411515): the main thread prints the line, in a batch
			UE::Wasm::Private::QueueWorkerLine(Line.GetData(), Length);
		}
		else
		{
			emscripten_console_log(Line.GetData());
		}
#endif
	}
}

void FWasmPlatformMisc::LowLevelOutputDebugString(const TCHAR* Message)
{
	LocalPrint(Message);
}

EAppReturnType::Type FWasmPlatformMisc::MessageBoxExt(EAppMsgType::Type MsgType, const TCHAR* Text, const TCHAR* Caption)
{
	// Only the game thread's boxes are recorded (GFrameCounter is the game thread's), so a box from another thread neither
	// becomes nor replaces the exit message
	if (IsInGameThread())
	{
		UE::Wasm::Private::FMessageBoxState& State = UE::Wasm::Private::MessageBoxState();
		FScopeLock Lock(&State.Lock);
		State.LastText = Text ? FString(Text).Left(1000) : FString();
		State.LastFrame = GFrameCounter;
		State.bLastQuestion = MsgType != EAppMsgType::Ok;
		State.bHasLast = !State.LastText.IsEmpty();
	}
	return FGenericPlatformMisc::MessageBoxExt(MsgType, Text, Caption);
}

FString FWasmPlatformMisc::GetExitMessage(bool* bOutQuestion)
{
	UE::Wasm::Private::FMessageBoxState& State = UE::Wasm::Private::MessageBoxState();
	FScopeLock Lock(&State.Lock);
	if (bOutQuestion)
	{
		*bOutQuestion = State.bExitQuestion;
	}
	return State.ExitText;
}

void FWasmPlatformMisc::RequestExit(bool Force, const TCHAR* CallSite)
{
	UE_LOGF(LogCore, Log, "FPlatformMisc::RequestExit(%i, %ls)", Force, CallSite ? CallSite : TEXT("<NoCallSiteInfo>"));
	{
		// The page has no dialog, so a box the engine exits on right after (same frame: the map that is not packaged, a
		// commandlet's question) is the only reason the player can be given. A box from an earlier frame is not the reason
		UE::Wasm::Private::FMessageBoxState& State = UE::Wasm::Private::MessageBoxState();
		FScopeLock Lock(&State.Lock);
		if (IsInGameThread() && State.bHasLast && State.LastFrame == GFrameCounter && State.ExitText.IsEmpty())
		{
			State.ExitText = State.LastText;
			State.bExitQuestion = State.bLastQuestion;
		}
	}
	if (Force)
	{
		// UE 5.9: emscripten_force_exit runs exitRuntime, which calls every C++ static destructor on the browser
		// main thread while the log, render and WebGPU threads still run: use-after-free after every automation Quit
		// (RequestExitWithStatus(true, ...)). Flush the log and end as main() does, without exitRuntime.
		if (GLog)
		{
			GLog->Flush();
		}
		// Without a code of its own (RequestExitWithStatus) a forced exit is a failure (1: a missing global shader library, a
		// hang), except the engine's -testexit, which is a test's normal end (0, as on Windows)
		const bool bTestExit = CallSite && FCString::Strcmp(CallSite, TEXT("FEngineLoop::Tick.GScopedTestExit")) == 0;
		FWasmStartup::ExitProcess(UE::Wasm::Private::GReturnCode.load() >= 0 ? UE::Wasm::Private::GReturnCode.load() : (bTestExit ? 0 : 1));
	}
	RequestEngineExit(TEXT("Wasm RequestExit"));
}

void FWasmPlatformMisc::RequestExitWithStatus(bool Force, uint8 ReturnCode, const TCHAR* CallSite)
{
	UE::Wasm::Private::GReturnCode.store(ReturnCode);
	RequestExit(Force, CallSite);
}

bool FWasmPlatformMisc::HasOverriddenReturnCode(uint8* OverriddenReturnCodeToUsePtr)
{
	const int32 Code = UE::Wasm::Private::GReturnCode.load();
	if (Code >= 0 && OverriddenReturnCodeToUsePtr != nullptr)
	{
		*OverriddenReturnCodeToUsePtr = uint8(Code);
	}
	return Code >= 0;
}

FString FWasmPlatformMisc::GetOSVersion()
{
	return TEXT("Browser (WebAssembly)");
}

FString FWasmPlatformMisc::GetCPUBrand()
{
	return TEXT("WebAssembly");
}

FString FWasmPlatformMisc::GetCPUVendor()
{
	return TEXT("WebAssembly");
}

int32 FWasmPlatformMisc::GetMaxPathLength()
{
	return 4096;
}

const TCHAR* FWasmPlatformMisc::GetNullRHIShaderFormat()
{
	return TEXT("SF_WEBGPU_ES3_1");
}

void FWasmPlatformMisc::CreateGuid(FGuid& Result)
{
	// crypto.getRandomValues through Emscripten's getentropy
	uint32 Words[4] = {};
	if (getentropy(Words, sizeof(Words)) != 0)
	{
		FGenericPlatformMisc::CreateGuid(Result);
		return;
	}
	Result = FGuid(Words[0], Words[1], Words[2], Words[3]);
}
