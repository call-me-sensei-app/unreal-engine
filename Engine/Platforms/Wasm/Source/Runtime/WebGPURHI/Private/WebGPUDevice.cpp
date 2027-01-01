// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The module, the executor, device creation and capability globals.

#include "WebGPUPrivate.h"
#include "WebGPUPipelinePrewarm.h"
#include "WebGPUPipelines.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/RunnableThread.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Modules/ModuleManager.h"
#include "RenderResource.h"
#include "RHIShaderPlatform.h"
#include "RHIStrings.h"
#include "GPUProfiler.h"
#include "RHICoreStats.h"
#include "WebGPUQueries.h"
#include "WebGPURenderBundles.h"
#include "WebGPUBindGroups.h"
#include "Misc/ConfigUtilities.h"
#include "RenderTimer.h"
#include "Misc/ConfigCacheIni.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "RenderThreadTimeoutControl.h"

// Defined in Core (as D3D12RHI and VulkanRHI declare it): set before a lost device's fatal error, so its crash report is a GPU crash
extern CORE_API bool GIsGPUCrashed;

#if PLATFORM_WASM
#include <emscripten/console.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <emscripten/html5.h>
#include <emscripten/eventloop.h>
#include <emscripten/em_asm.h>
#include <emscripten/em_js.h>
#include <emscripten/em_macros.h>
#include <stdio.h>
#include <stdlib.h>
#endif

DEFINE_LOG_CATEGORY(LogWebGPU);

bool WebGPUIsDeviceReady()
{
	return GWebGPU.Device != nullptr && GWebGPU.Queue != nullptr;
}

void UE::WebGPU::WebGPUBufferOutOfMemory(uint64 Size)
{
#if PLATFORM_WASM
	// What failed, before the platform's out-of-memory stop, whose own line is the one the page's card reads (this one does not
	// match it). The stop takes the first error on any thread and does not wait on the browser main thread
	char Line[160];
	snprintf(Line, sizeof(Line), "WebGPU: the browser could not create a buffer mapped at creation (%llu bytes)", (unsigned long long)Size);
	emscripten_err(Line);
#endif
	FPlatformMemory::OnOutOfMemory(Size, 0);
}

#if PLATFORM_WASM
/**
 * A graphics device reported out of memory (an uncaptured GPUOutOfMemoryError): the platform's out-of-memory stop, with no
 * allocation size. Called by the page's device listener (WebGPUWatchPageDevice, which prints its detail line first) with no
 * argument, so no pointer crosses from JavaScript; the engine's own device callback prints its line and calls it too
 */
extern "C" EMSCRIPTEN_KEEPALIVE void WebGPUUncapturedOutOfMemory()
{
	FPlatformMemory::OnGraphicsOutOfMemory();
}

// The page's out-of-memory hook (Build/Template/wasm-play.js, ueOnWebGPUOutOfMemory: it records that the tab's next start
// runs forward), for a device the engine made, on the browser main thread just before the stop. A page without the hook, or
// one whose hook throws, still stops
EM_JS(void, WebGPUCallPageOutOfMemoryHookForEngineDevice, (), {
	try {
		if (typeof globalThis['ueOnWebGPUOutOfMemory'] === 'function') {
			globalThis['ueOnWebGPUOutOfMemory']('engine');
		}
	} catch (Error) {
		console.error(Error);
	}
});
#endif

#if PLATFORM_WASM
// The page's device (Build/Template/wasm-prewarm.js, Module.preinitializedWebGPUDevice): whether there is one
EM_JS(int, WebGPUHasPageDevice, (), {
	return Module['preinitializedWebGPUDevice'] ? 1 : 0;
});

// A device the browser made for the page has no C callbacks: its uncaptured errors and its loss are printed in the form the
// RHI's own device callbacks use ("WEBGPU ERROR ...", read by the test harness), and a loss stops the game as it does there
EM_JS(void, WebGPUWatchPageDevice, (), {
	var Device = Module['preinitializedWebGPUDevice'];
	var Count = 0;
	var Stopped = false;
	Device.addEventListener('uncapturederror', function(Event) {
		var Err = Event.error;
		var Type = (typeof GPUValidationError !== 'undefined' && Err instanceof GPUValidationError) ? 2
			: (typeof GPUOutOfMemoryError !== 'undefined' && Err instanceof GPUOutOfMemoryError) ? 3
			: (typeof GPUInternalError !== 'undefined' && Err instanceof GPUInternalError) ? 4 : 5;
		Count++;
		console.error('WEBGPU ERROR ' + Count + ' type ' + Type + ': ' + String(Err && Err.message).split(String.fromCharCode(10)).join(' '));
		// Out of memory: the platform's out-of-memory stop, once (the rest of a burst, and anything after the page stopped,
		// does nothing). The detail line goes out here (the browser's text lowercased and marked, so it cannot open the page's
		// out-of-memory card itself; the stop's own line does); the call into the module takes no argument
		if (Type === 3 && !Stopped && !(typeof ABORT !== 'undefined' && ABORT)) {
			Stopped = true;
			err("WebGPU: the graphics device (the page's) reported out of memory: " + String(Err && Err.message).split(String.fromCharCode(10)).join(' ').toLowerCase() + " [browser text lowercased]");
			// the page's out-of-memory hook first (it records the tab's forward fallback); a missing or throwing hook still stops
			try {
				if (typeof globalThis['ueOnWebGPUOutOfMemory'] === 'function') {
					globalThis['ueOnWebGPUOutOfMemory']('page');
				}
			} catch (Error) {
				console.error(Error);
			}
			_WebGPUUncapturedOutOfMemory();
		}
	});
	Device.lost.then(function(Info) {
		if (Info.reason === 'destroyed') {
			return;
		}
		// the page's device-lost hook first (WebGPUCallPageDeviceLost below): a page that recovers (a reload) takes the loss
		var Handled = false;
		try {
			Handled = typeof globalThis["ueOnWebGPUDeviceLost"] === "function" && !!globalThis["ueOnWebGPUDeviceLost"](String(Info.reason), String(Info.message));
		} catch (Error) {
			console.error(Error);
		}
		console.error("WEBGPU ERROR device lost (" + Info.reason + "): " + Info.message + (Handled ? "; the page handles it" : ""));
		if (!Handled && typeof abort === "function") {
			abort('WebGPU device lost (' + Info.reason + '): ' + Info.message);
		}
	});
});

// The page's device-lost hook (Build/Template/wasm-play.js, globalThis.ueOnWebGPUDeviceLost(reason, message)): 1 when the page
// handles the loss (it reloads), so the RHI logs it instead of its fatal error; 0 without the hook or when the page declines it,
// and the fatal error stays. EM_JS passes a pointer as a BigInt on wasm64, so it is made a Number for UTF8ToString
EM_JS(int, WebGPUCallPageDeviceLost, (int Reason, const char* Message), {
	if (typeof globalThis["ueOnWebGPUDeviceLost"] !== "function") {
		return 0;
	}
	try {
		return globalThis["ueOnWebGPUDeviceLost"](String(Reason), Message ? UTF8ToString(Number(Message)) : "") ? 1 : 0;
	} catch (Error) {
		console.error(Error);
		return 0;
	}
});

// Tells the page whether the RHI took its device ({page, why}); the page releases a device that was not taken. EM_JS passes a
// pointer as a BigInt on wasm64, so it is made a Number for UTF8ToString. The page's listeners run outside the request's watch
// (WebGPUWatchRequest): dispatchEvent reports a listener's exception through the error event before it returns, and that
// exception is the page's, not a failed request
EM_JS(void, WebGPUAnswerPageDevice, (int bTaken, const char* Why), {
	if (typeof window !== 'undefined' && window.dispatchEvent) {
		var Watch = Module['ueWebGPURequestWatch'];
		var Depth = Watch ? Watch.depth : 0;
		if (Watch) {
			Watch.depth = 0;
		}
		try {
			window.dispatchEvent(new CustomEvent('ue-webgpu-device', { detail: { page: !!bTaken, why: Why ? UTF8ToString(Number(Why)) : "" } }));
		} finally {
			if (Watch) {
				Watch.depth = Depth;
			}
		}
	}
});

// Tells the page the tier the RHI runs after its fallbacks ('ue-webgpu-tier', detail.tier: forward, deferred or desktop), so the
// page's data cache loads that tier's files when the page picked another (wasm-loader.js). Runs on the browser main thread
EM_JS(void, WebGPUTellPageTier, (int Tier), {
	if (typeof window !== 'undefined' && window.dispatchEvent) {
		window.dispatchEvent(new CustomEvent('ue-webgpu-tier', { detail: { tier: ["forward", "deferred", "desktop"][Tier] || "" } }));
	}
});

// 1 when the browser's adapters have GPUAdapter.info. Browsers before it (Chromium before 127) have none, and the glue's
// wgpuAdapterGetInfo reads it unchecked: the TypeError ended the adapter callback without an answer, and Init waited for good
EM_JS(int, WebGPUAdapterHasInfo, (), {
	return (typeof GPUAdapter !== 'undefined' && 'info' in GPUAdapter.prototype) ? 1 : 0;
});

// The adapter and device request's code on the main thread (the executor) runs inside WebGPURequestEnter(1) and
// WebGPURequestEnter(-1). A JS exception out of that code (the glue throws, or the browser does) skips the leave, never answers the
// request and surfaces as the page's unhandled rejection or error event: then its text goes to Reason (ASCII, at most ReasonBytes
// with the terminator) and Failed becomes 1, which Init's wait reads. Pointers are BigInts on wasm64, so they are made Numbers
EM_JS(void, WebGPUWatchRequest, (int* Failed, char* Reason, int ReasonBytes), {
	var Watch = { failed: Number(Failed), reason: Number(Reason), bytes: ReasonBytes, depth: 0, open: true };
	var Report = function(Ex) {
		if (!Watch.open || Watch.depth <= 0) {
			return;
		}
		Watch.open = false;
		var Text = (Ex && Ex.message) ? String(Ex.name || 'Error') + ': ' + String(Ex.message) : String(Ex);
		var Count = Math.min(Text.length, Watch.bytes - 1);
		for (var Index = 0; Index < Count; Index++) {
			var Code = Text.charCodeAt(Index);
			HEAPU8[Watch.reason + Index] = (Code >= 32 && Code < 127) ? Code : 63;
		}
		HEAPU8[Watch.reason + Count] = 0;
		Atomics.store(HEAP32, Watch.failed / 4, 1);
	};
	Watch.onRejection = function(Event) { Report(Event.reason); };
	Watch.onError = function(Event) { Report(Event.error || Event.message); };
	globalThis.addEventListener('unhandledrejection', Watch.onRejection);
	globalThis.addEventListener('error', Watch.onError);
	Module['ueWebGPURequestWatch'] = Watch;
});

EM_JS(void, WebGPURequestEnter, (int Delta), {
	var Watch = Module['ueWebGPURequestWatch'];
	if (Watch) {
		Watch.depth += Delta;
	}
});

EM_JS(void, WebGPUUnwatchRequest, (), {
	var Watch = Module['ueWebGPURequestWatch'];
	if (Watch) {
		globalThis.removeEventListener('unhandledrejection', Watch.onRejection);
		globalThis.removeEventListener('error', Watch.onError);
		Module['ueWebGPURequestWatch'] = null;
	}
});

namespace
{
	// Written by WebGPUWatchRequest's handlers on the main thread, read by Init's wait on the game thread. Globals rather than the
	// request's state on Init's stack, so a late report writes nowhere it matters
	int32 GWebGPURequestThrew = 0;
	ANSICHAR GWebGPURequestThrowReason[512] = {};
}

// Whether the game runs in a desktop Linux browser: a Linux user agent that is not Android or ChromeOS, and, where Chromium gives
// one, a platform hint that agrees (the page's onLinux, wasm-compat.js). The navigator of a Worker has both
EM_JS(int, WebGPUIsLinuxBrowser, (), {
	var Ua = (typeof navigator !== "undefined" && navigator.userAgent) || "";
	if (!/Linux/.test(Ua) || /Android|CrOS/.test(Ua)) {
		return 0;
	}
	var Hint = navigator.userAgentData && navigator.userAgentData.platform;
	return !Hint || Hint === 'Linux' ? 1 : 0;
});
#else
static int WebGPUAdapterHasInfo()
{
	return 1;
}
static void WebGPURequestEnter(int)
{
}
// A native Dawn run is not a browser
static int WebGPUIsLinuxBrowser()
{
	return 0;
}
#endif

// UE 5.9: the desktop tier is wanted when the project targets it ([/Script/WasmTargetPlatform.WasmTargetSettings]
// bTargetDesktopTier, the key the cook reads) or with -WebGPUSM5; -WebGPUNoSM5 keeps the mobile tier. The device still
// decides: without what SP_WEBGPU_SM5 needs the mobile tier runs (the page picks the tier first).
static bool WebGPUWantsDesktopTier()
{
	static const bool bWant = []()
	{
		if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUSM5")))
		{
			return true;
		}
		if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoSM5")))
		{
			return false;
		}
		bool bValue = false;
#if PLATFORM_WASM
		FConfigCacheIni* Config = GConfig;
#else
		// A native Dawn run reads the Wasm config hierarchy, where the cook reads the key
		// (Config/Wasm/WasmEngine.ini included), so native and web runs pick the same tier
		FConfigCacheIni* Config = FConfigCacheIni::ForPlatform(FName(TEXT("Wasm")));
		if (!Config)
		{
			Config = GConfig;
		}
#endif
		if (Config)
		{
			Config->GetBool(TEXT("/Script/WasmTargetPlatform.WasmTargetSettings"), TEXT("bTargetDesktopTier"), bValue, GEngineIni);
		}
		return bValue;
	}();
	return bWant;
}

// UE 5.9: the mobile deferred tier (SP_WEBGPU_ES3_1_DEFERRED: the mobile renderer with its deferred shading path) is wanted
// with -WebGPUMobileDeferred, or, with neither deferred switch, when the project targets it ([/Script/WasmTargetPlatform.
// WasmTargetSettings] bTargetMobileDeferredTier, the key the cook reads). -WebGPUNoMobileDeferred keeps the forward tier and
// wins when both switches are given (a link's arguments plus the page's pick). The desktop tier goes first when it runs, and
// the device and the build still decide. Read on native Dawn runs too
enum class EWebGPUDeferredAsk : uint8 { ProjectDefault, Deferred, Forward, Both };
static EWebGPUDeferredAsk WebGPUMobileDeferredAsk()
{
	const bool bOn = FParse::Param(FCommandLine::Get(), TEXT("WebGPUMobileDeferred"));
	const bool bOff = FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoMobileDeferred"));
	return bOn && bOff ? EWebGPUDeferredAsk::Both : bOff ? EWebGPUDeferredAsk::Forward : bOn ? EWebGPUDeferredAsk::Deferred : EWebGPUDeferredAsk::ProjectDefault;
}
static bool WebGPUProjectTargetsMobileDeferredTier()
{
	bool bValue = false;
#if PLATFORM_WASM
	FConfigCacheIni* Config = GConfig;
#else
	// A native Dawn run reads the Wasm config hierarchy, as for the desktop tier
	FConfigCacheIni* Config = FConfigCacheIni::ForPlatform(FName(TEXT("Wasm")));
	if (!Config)
	{
		Config = GConfig;
	}
#endif
	if (Config)
	{
		Config->GetBool(TEXT("/Script/WasmTargetPlatform.WasmTargetSettings"), TEXT("bTargetMobileDeferredTier"), bValue, GEngineIni);
	}
	return bValue;
}

#if PLATFORM_WASM
// UE 5.9: each mobile tier's shader libraries, shader type info and global shader map can have a container of their own
// (BaseWasmPakFileRules.ini [WasmForwardTierContainer], [WasmDeferredTierContainer]). Staging puts each one in
// <Project>/Content/TierPaks/<tier>/Paks/ (WasmPlatform.Automation.cs MoveTierContainers), outside Content/Paks, which the pak file
// mounts at start: with both containers mounted there, every start read the other tier's container (its index and container
// header), and the page had to fetch it. The tier is decided here, after the device's and the build's fallbacks, so this RHI
// mounts the running tier's container itself (WebGPUMountTierShaders), before the shader library and the global shader map
// are opened (FShaderCodeLibrary::InitForRuntime and CompileGlobalShaderMap run after RHIInit). The page hands every tier's files
// to the file system (only the chosen texture set's copy), and the fetch backend reads only what is mounted and read. Every
// container below the tier's folder is the tier's and is mounted with it: its cold shader container too
// (Content/TierPaks/<tier>/Cold/Paks, [WasmForwardTierCold], [WasmDeferredTierCold]: the code of the shader groups no hot list
// names), whose code the page loads after the game is ready
static TArray<FString> WebGPUTierContainers(const TCHAR* Tier)
{
	TArray<FString> Paks;
	IFileManager::Get().FindFilesRecursive(Paks, *(FPaths::ProjectContentDir() / TEXT("TierPaks") / Tier), TEXT("*.pak"), true, false);
	Paks.Sort();
	return Paks;
}

// Mounts the tier's own container(s), if staged, and says whether the tier's global shader map is then readable; a staged
// container that did not mount, or left it unreadable, makes it false and what did mount is unmounted again, so the caller can
// fall back. With no container staged it checks nothing: the shaders are then loose or in a boot container, and a cooked game
// without them stops in CompileGlobalShaderMap. The tier's cold shader container (below Cold/) is part of that decision: the
// tier container's libraries name its shader groups, and a required shader whose group no mounted container holds is fatal
static bool WebGPUMountTierShaders(const TCHAR* Tier, const TCHAR* ShaderPlatformName)
{
#if defined(UE_WASM_MINIMAL_FS) && UE_WASM_MINIMAL_FS
	(void)Tier;
	(void)ShaderPlatformName;
	return true;
#else
	const FString GlobalShaderMap = FPaths::EngineDir() / FString::Printf(TEXT("GlobalShaderCache-%s.bin"), ShaderPlatformName);
	const TArray<FString> Paks = WebGPUTierContainers(Tier);
	if (!Paks.IsEmpty() && !FCoreDelegates::MountPak.IsBound())
	{
		UE_LOGF(LogWebGPU, Error, "WebGPU: the %ls tier's shader container (%ls) cannot be mounted: no pak file system (MountPak is not bound)", Tier, *Paks[0]);
	}
	TArray<FString> Mounted;
	for (const FString& Pak : FCoreDelegates::MountPak.IsBound() ? Paks : TArray<FString>())
	{
		if (FCoreDelegates::MountPak.Execute(Pak, INDEX_NONE))
		{
			Mounted.Add(Pak);
			UE_LOGF(LogWebGPU, Display, "WebGPU: mounted the %ls tier's shader container %ls", Tier, *Pak);
		}
		else
		{
			UE_LOGF(LogWebGPU, Error, "WebGPU: could not mount the %ls tier's shader container %ls", Tier, *Pak);
		}
	}
	if (Paks.IsEmpty() || !FPlatformProperties::RequiresCookedData() || (Mounted.Num() == Paks.Num() && IFileManager::Get().FileExists(*GlobalShaderMap)))
	{
		return true;
	}
	for (const FString& Pak : Mounted)
	{
		if (FCoreDelegates::OnUnmountPak.IsBound())
		{
			FCoreDelegates::OnUnmountPak.Execute(Pak);
		}
	}
	return false;
#endif
}
#endif

std::atomic<int32> GWebGPUErrorCount{0};
// What the executor is creating, named in the error it causes (Dawn reports validation errors during the call)
const TCHAR* GWebGPUErrorContext = nullptr;
FWebGPUExecutor GWebGPUExecutor;
FWebGPUDeviceState GWebGPU;
FWebGPUDynamicRHI* GWebGPURHI = nullptr;

IMPLEMENT_MODULE(FWebGPUDynamicRHIModule, WebGPURHI);

// ----------------------------------------------------------------------------------------------------------------------
// Executor

class FWebGPUExecutorRunnable final : public FRunnable
{
public:
	virtual uint32 Run() override
	{
		FWebGPUExecutor& Executor = GWebGPUExecutor;
		Executor.ExecutorThreadId = FPlatformTLS::GetCurrentThreadId();
		while (!Executor.bStop.load())
		{
			const bool bAsync = Executor.PendingAsync.load() > 0;
			Executor.WorkEvent->Wait(bAsync ? 1 : 50);
			Executor.Drain();
			Executor.PumpEvents();   // outside any closure; Drain also pumps between closures
		}
		// The loop ends without a further pump of its own (the in-drain pump also stops once bStop is set); callbacks pumped
		// before that, including right after Shutdown's closure, still run. Callbacks still pending here are never delivered
		Executor.Drain();
		return 0;
	}
};

bool FWebGPUExecutor::PumpEvents()
{
#if !PLATFORM_WASM
	if (Instance && PendingAsync.load() > 0)
	{
#if !UE_BUILD_SHIPPING
		const double Start = FPlatformTime::Seconds();
		PreviousPumpStart = CurrentPumpStart;
		CurrentPumpStart = Start;
#endif
		wgpuInstanceProcessEvents(Instance);
		LastPumpSeconds = FPlatformTime::Seconds();
#if !UE_BUILD_SHIPPING
		GWebGPUWaitStats.PumpCount.fetch_add(1, std::memory_order_relaxed);
		GWebGPUWaitStats.PumpMicros.fetch_add(uint64((LastPumpSeconds - Start) * 1.0e6), std::memory_order_relaxed);
#endif
		return true;
	}
#endif
	return false;
}

void FWebGPUExecutor::Start()
{
	WorkEvent = FPlatformProcess::GetSynchEventFromPool(false);
#if PLATFORM_WASM
	// The browser main thread is the executor: work reaches it through Emscripten's proxying queue
	ExecutorThreadId = 0;
#if UE_WASM_NO_PTHREAD
	emscripten_set_visibilitychange_callback(nullptr, false,
		[](int, const EmscriptenVisibilityChangeEvent* Event, void*) -> bool
		{
			GWebGPUExecutor.SetPageHidden(Event->hidden);
			return false;
		});
	EmscriptenVisibilityChangeEvent Status;
	if (emscripten_get_visibility_status(&Status) == EMSCRIPTEN_RESULT_SUCCESS)
	{
		GWebGPUExecutor.SetPageHidden(Status.hidden);
	}
#else
	// The page's visibility, followed on the main thread (registered there, so the callback runs there): a page hidden from
	// load is hidden already
	emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
		[](void*)
		{
			emscripten_set_visibilitychange_callback(nullptr, false,
				[](int, const EmscriptenVisibilityChangeEvent* Event, void*) -> bool
				{
					GWebGPUExecutor.SetPageHidden(Event->hidden);
					return false;
				});
			EmscriptenVisibilityChangeEvent Status;
			if (emscripten_get_visibility_status(&Status) == EMSCRIPTEN_RESULT_SUCCESS)
			{
				GWebGPUExecutor.SetPageHidden(Status.hidden);
			}
		}, nullptr);
#endif
#else
	Runnable = new FWebGPUExecutorRunnable();
	Thread = FRunnableThread::Create(Runnable, TEXT("WebGPUExecutor"), 512 * 1024, TPri_AboveNormal);
#endif
}

void FWebGPUExecutor::Stop()
{
	bStop.store(true);
	WakeUp();
	if (Thread)
	{
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
	}
	delete Runnable;
	Runnable = nullptr;
}

bool FWebGPUExecutor::IsExecutorThread() const
{
#if PLATFORM_WASM
#if UE_WASM_NO_PTHREAD
	return true;
#else
	return emscripten_is_main_runtime_thread();
#endif
#else
	return FPlatformTLS::GetCurrentThreadId() == ExecutorThreadId;
#endif
}

void FWebGPUExecutor::WakeUp()
{
#if PLATFORM_WASM
#if !UE_WASM_NO_PTHREAD
	if (!bDrainScheduled.exchange(true))
	{
		// The proxied task only schedules the drain: Emscripten runs the system queue until it is empty, so a proxied task that
		// cleared the flag and drained inline let every producer's wake-up add another one to the same JS task, which then never
		// ended. The flag stays set until the scheduled drain starts.
		emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void*)
			{
				emscripten_set_timeout([](void*) { GWebGPUExecutor.DrainFromEventLoop(); }, 0.0, nullptr);
			}, nullptr);
	}
#endif
#else
	if (WorkEvent)
	{
		WorkEvent->Trigger();
	}
#endif
}

// query arena
FWebGPUClosureLog::FChunk* FWebGPUClosureLog::NewChunk()
{
	FChunk* Chunk = Free.Num() ? Free.Pop(EAllowShrinking::No) : new FChunk;
	Chunk->Committed.store(0, std::memory_order_relaxed);
	Chunk->bSealed.store(false, std::memory_order_relaxed);
	Chunk->Next = nullptr;
	return Chunk;
}

void* FWebGPUClosureLog::Begin(uint32 ClosureBytes, void (*Run)(FRecord*))
{
	const uint32 Bytes = HeaderBytes + ((ClosureBytes + 15) & ~15u);
	if (Bytes > ChunkBytes)
	{
		return nullptr;
	}
	while (Lock.test_and_set(std::memory_order_acquire)) {}
	if (!Write)
	{
		Write = NewChunk();
		First.store(Write, std::memory_order_release);
	}
	else if (WriteOffset + Bytes > ChunkBytes)
	{
		FChunk* Next = NewChunk();
		Write->Next = Next;
		Write->bSealed.store(true, std::memory_order_release);   // after Next and the chunk's last Committed
		Write = Next;
		WriteOffset = 0;
	}
	FRecord* Record = reinterpret_cast<FRecord*>(Write->Data + WriteOffset);
	Record->Run = Run;
	Record->Bytes = Bytes;
	return reinterpret_cast<uint8*>(Record) + HeaderBytes;
}

void FWebGPUClosureLog::Commit()
{
	const FRecord* Record = reinterpret_cast<const FRecord*>(Write->Data + WriteOffset);
	WriteOffset += Record->Bytes;
	Write->Committed.store(WriteOffset, std::memory_order_release);
	Lock.clear(std::memory_order_release);
}

bool FWebGPUClosureLog::RunNext()
{
	if (!Read)
	{
		Read = First.load(std::memory_order_acquire);
		if (!Read)
		{
			return false;
		}
	}
	for (;;)
	{
		if (ReadOffset < Read->Committed.load(std::memory_order_acquire))
		{
			FRecord* Record = reinterpret_cast<FRecord*>(Read->Data + ReadOffset);
			ReadOffset += Record->Bytes;   // first, so a nested drain from inside the closure takes the next record
			Record->Run(Record);
			return true;
		}
		if (!Read->bSealed.load(std::memory_order_acquire))
		{
			return false;
		}
		if (ReadOffset < Read->Committed.load(std::memory_order_acquire))
		{
			continue;   // committed before the seal
		}
		FChunk* Done = Read;
		Read = Done->Next;
		ReadOffset = 0;
		bool bDeleteChunk = false;
		while (Lock.test_and_set(std::memory_order_acquire)) {}
		if (Free.Num() < 4)
		{
			Free.Add(Done);
		}
		else
		{
			bDeleteChunk = true;
		}
		Lock.clear(std::memory_order_release);
		if (bDeleteChunk)
		{
			delete Done;
		}
	}
}

bool FWebGPUExecutor::UseClosureLog()
{
	static const bool bUse = []()
	{
		FString List;
		return !FParse::Value(FCommandLine::Get(), TEXT("WebGPUSubmit="), List, false) || List == TEXT("all") || List.Contains(TEXT("qarena"));   // the whole list: a separator would stop at its first comma
	}();
	return bUse;
}

bool FWebGPUExecutor::RunNext()
{
	if (UseClosureLog() && Closures.RunNext())
	{
		return true;
	}
	TUniqueFunction<void()> Work;
	if (Queue.Dequeue(Work))
	{
		Work();
		return true;
	}
	return false;
}

void FWebGPUExecutor::EnqueueFunction(TUniqueFunction<void()>&& Work)
{
	if (IsExecutorThread())
	{
		Work();
		return;
	}
	Queue.Enqueue(MoveTemp(Work));
	WakeUp();
}

void FWebGPUExecutor::EnqueueAndWait(TUniqueFunction<void()>&& Work)
{
	if (IsExecutorThread())
	{
		Work();
		return;
	}
	FEvent* Done = FPlatformProcess::GetSynchEventFromPool(true);
	Enqueue([Work = MoveTemp(Work), Done]() mutable { Work(); Done->Trigger(); });
	{
		FWebGPUScopedWait Timed(EWebGPUWait::AndWait);
		Done->Wait();
	}
	FPlatformProcess::ReturnSynchEventToPool(Done);
}

FWebGPUWaitStats GWebGPUWaitStats;

// The executor's busy time per frame, as GRHIThreadTime (that port's frame-stats code copies it into
// the frame log's Executor column)
void FWebGPUWaitStats::MarkFrame()
{
	if (DrainDepth > 0)
	{
		const double Now = FPlatformTime::Seconds();
		AddExecutorBusy(uint64((Now - OuterDrainStart) * 1.0e6));
		OuterDrainStart = Now;
	}
	const uint64 Total = ExecutorBusyTotalMicros.load(std::memory_order_relaxed);
	// The executor is this RHI's submission thread: its busy time per frame goes where an RHI thread's would (stat unit's
	// RHIT, the CSV profiler, the large-game web port's frame log); nothing else writes GRHIThreadTime without an RHI thread
	const uint32 Cycles = uint32(double(Total - ExecutorBusyAtLastPresent) / 1.0e6 / FPlatformTime::GetSecondsPerCycle());
	FPlatformAtomics::AtomicStore((int32*)&GRHIThreadTime, int32(Cycles));
	ExecutorBusyAtLastPresent = Total;
}

// The start-up diagnostics read the blocking waits
FString WebGPUTakeWaitSummary()
{
	return GWebGPUWaitStats.TakeSummary();
}

FString FWebGPUWaitStats::TakeSummary()
{
	static const TCHAR* Names[] = { TEXT("andwait"), TEXT("gpuidle"), TEXT("bufferlock"), TEXT("staginglock"), TEXT("readsurface"), TEXT("inflight"),
		TEXT("inflight_gpu"), TEXT("inflight_present"), TEXT("fencewait") };
	static_assert(UE_ARRAY_COUNT(Names) == uint8(EWebGPUWait::Num), "a name for every wait kind");
	FString Out;
	for (int32 Index = 0; Index < int32(EWebGPUWait::Num); ++Index)
	{
		const uint64 N = Count[Index].exchange(0), Us = Micros[Index].exchange(0);
		Out += FString::Printf(TEXT("%s%s %llu/%.1f ms"), Out.IsEmpty() ? TEXT("") : TEXT(", "), Names[Index], N, double(Us) / 1000.0);
	}
	Out += FString::Printf(TEXT("; executor busy %.1f ms, yield wait %.1f ms; gpu lag %llu frames"), double(ExecutorBusyMicros.exchange(0)) / 1000.0,
		double(ExecutorYieldMicros.exchange(0)) / 1000.0, GpuLag.load());
	// Which side lags (measured: 16-18 ms a frame in inflight with 1-3 ms of GPU work)
	const uint64 Lags = LagFrames.exchange(0), Unpresented = LagUnpresented.exchange(0), Incomplete = LagIncomplete.exchange(0);
	const uint64 Done = DoneCount.exchange(0), DoneSum = DoneSumMicros.exchange(0), DoneMax = DoneMaxMicros.exchange(0);
	Out += FString::Printf(TEXT("; lag (mean frames) submitted-presented %.2f, presented-completed %.2f; present to work-done mean %.1f ms, max %.1f ms (%llu)"),
		Lags ? double(Unpresented) / Lags : 0.0, Lags ? double(Incomplete) / Lags : 0.0, Done ? double(DoneSum) / 1000.0 / Done : 0.0, double(DoneMax) / 1000.0,
		(unsigned long long)Done);
	Out += FString::Printf(TEXT("; drains held for the frame %llu"), (unsigned long long)HeldDrains.exchange(0));
	return Out;
}

void FWebGPUExecutor::Drain()
{
	const double DrainStart = FPlatformTime::Seconds();
	// every return from this drain adds its main-thread time to the executor-busy counter. natively too (the
	// executor thread waits outside Drain, so a drain's span is busy time), for native Dawn profiles. Only the outermost drain
	// counts (a nested drain's time is inside it), and a frame end inside a drain takes the time so far (MarkFrame).
	struct FBusy
	{
		explicit FBusy(double Start) { if (GWebGPUWaitStats.DrainDepth++ == 0) { GWebGPUWaitStats.OuterDrainStart = Start; } }
		~FBusy()
		{
			if (--GWebGPUWaitStats.DrainDepth == 0)
			{
				GWebGPUWaitStats.AddExecutorBusy(uint64((FPlatformTime::Seconds() - GWebGPUWaitStats.OuterDrainStart) * 1.0e6));
			}
		}
	} Busy(DrainStart);
#if PLATFORM_WASM
	static double YieldRequestedAt = 0.0;
	uint32 ClosuresSinceCheck = 0;
#endif
	while (RunNext())
	{
#if PLATFORM_WASM
		// The budget is read every 32 closures: on Wasm FPlatformTime::Seconds is a JS call (emscripten_get_now), 9% of a drain
		// when read after each one
		if (!bYieldAfterCurrent && (++ClosuresSinceCheck & 31) == 0 && FPlatformTime::Seconds() - DrainStart > 0.012)
		{
			// No present for 12 ms (the loading cover, a frame without a viewport draw) while the render thread keeps feeding:
			// back to the event loop anyway, so the page stays live, async callbacks fire and the canvas composites; the rest
			// of the queue runs from a zero-delay timeout
			bDrainScheduled.store(true);
			emscripten_set_timeout([](void*) { GWebGPUExecutor.DrainFromEventLoop(); }, 0.0, nullptr);
			return;
		}
		if (bYieldAfterCurrent)
		{
			// A drain that ran on while the render thread kept feeding it never returned to the event loop: the canvas
			// stayed black. Producers' wake-ups wait for the frame callback (bDrainScheduled stays set until it runs).
			// The browser shows one canvas texture per frame. Until the next frame, no drain runs (a wake-up's drain could still
			// be queued: DrainFromEventLoop holds it), and the next drain starts after that frame's rendering update, not in its
			// frame callback, which runs before the update. Either way a second present reached before the update replaced the
			// first one unseen (Lyra on Chrome: the engine presented 29 frames a second and the browser showed 17).
			// -WebGPUFrameGate=0: the previous pacing (drains between frames, the drain in the frame callback); 1: the gate with
			// the drain in the frame callback; 2 (default): the gate with the drain after the rendering update. For A/B runs.
			static const int32 FrameGate = []()
			{
				int32 Value = 2;
				FParse::Value(FCommandLine::Get(), TEXT("WebGPUFrameGate="), Value);
				UE_LOG(LogWebGPU, Display, TEXT("WebGPU frame gate %d"), Value);
				return Value;
			}();
			bYieldAfterCurrent = false;
			bAwaitingFrame = FrameGate > 0;
			bDrainScheduled.store(true);
			YieldRequestedAt = FPlatformTime::Seconds();
			bFrameWaitPending = true;
			void* const WaitSerial = reinterpret_cast<void*>(uintptr_t(++FrameWaitSerial));
			if (bPageHidden)
			{
				// A hidden page gets no animation frames (the executor stopped, the render thread waited on it and the game
				// thread's render fence timed out): the next drain runs from a timer, as often as the browser runs a hidden page's
				// timers. The first present after the page is shown waits for the animation frame again
				++PresentsWhileHidden;
				emscripten_set_timeout([](void* Serial)
				{
					if (uint32(uintptr_t(Serial)) == GWebGPUExecutor.FrameWaitSerial) // a late callback of an earlier wait must not add the current wait's time
					{
						GWebGPUWaitStats.ExecutorYieldMicros.fetch_add(uint64((FPlatformTime::Seconds() - YieldRequestedAt) * 1.0e6));
					}
					GWebGPUExecutor.EndFrameWait(uint32(uintptr_t(Serial)));
				}, 0.0, WaitSerial);
				return;
			}
			emscripten_request_animation_frame([](double, void* Serial) -> bool
			{
				if (uint32(uintptr_t(Serial)) == GWebGPUExecutor.FrameWaitSerial) // a late callback of an earlier wait must not add the current wait's time
				{
					GWebGPUWaitStats.ExecutorYieldMicros.fetch_add(uint64((FPlatformTime::Seconds() - YieldRequestedAt) * 1.0e6));
				}
				if (FrameGate >= 2)
				{
					emscripten_set_timeout([](void* TimerSerial) { GWebGPUExecutor.EndFrameWait(uint32(uintptr_t(TimerSerial))); }, 0.0, Serial);
					return false;
				}
				GWebGPUExecutor.EndFrameWait(uint32(uintptr_t(Serial)));
				return false;
			}, WaitSerial);
			return;
		}
#else
		// Native (drains never nest here: only the executor loop drains): between two closures nothing is on the stack and no
		// hand-over lock is held, as at the top of the loop. Right after a present (its work-done paces the render thread) or
		// once 1 ms has passed since the last pump, the callbacks Dawn has ready run here, so a callback waits about 1 ms plus
		// the longest closure for the executor while producers keep the queue full. Once bStop is set this
		// pump stops (a closure that ran before it was set, Shutdown's included, can still be followed by one)
		const bool bAfterPresent = bYieldAfterCurrent;
		bYieldAfterCurrent = false;
		if (PendingAsync.load(std::memory_order_relaxed) > 0 && !bStop.load(std::memory_order_relaxed)
			&& (bAfterPresent || FPlatformTime::Seconds() - LastPumpSeconds >= 0.001) && PumpEvents())
		{
#if !UE_BUILD_SHIPPING
			GWebGPUWaitStats.PumpInDrainCount.fetch_add(1, std::memory_order_relaxed);
#endif
		}
#endif
	}
}

#if PLATFORM_WASM
// UE-414229: the executor's main-thread entries, the drains that timers and animation frames start (DrainFromEventLoop and
// EndFrameWait: every closure, so every WebGPU call the RHI makes there), run inside this guard. A JavaScript exception that
// escapes a WebGPU call (the bindings call the browser's WebGPU objects, which may throw: a RangeError while a buffer mapped at
// creation was written, seen on iOS) unwound the drain to Emscripten's callUserCallback, which rethrew it to the window's error
// event. The page stops on an abort or a trap there, not on a JavaScript error, and no lost device followed: the rest of the
// drain's closures and the frame's present were lost, every later pass failed with InvalidStateError, the frame stayed frozen
// and the game and its sound ran on. Here such an exception is a stop: the RHI's fatal line with the exception's text, then
// Emscripten's abort with it, whose onAbort shows the page's error card and stops the page (its workers and sound).
// Emscripten's own unwinds and exits, a trap or an abort (already stops the page takes) and anything after an abort pass through.
// No backslashes in this body (EM_JS's JavaScript is a C string literal)
extern "C" EMSCRIPTEN_KEEPALIVE void WebGPUExecutorMainThreadEntry(int Kind, int Serial)
{
	GWebGPUExecutor.RunGuardedMainThreadEntry(Kind, uint32(Serial));
}

EM_JS(void, WebGPUGuardedMainThreadEntry, (int Kind, int Serial), {
	try {
		_WebGPUExecutorMainThreadEntry(Kind, Serial);
	} catch (Ex) {
		var Trap = typeof WebAssembly === 'object' && typeof WebAssembly.RuntimeError === 'function' && Ex instanceof WebAssembly.RuntimeError;
		if (Ex === 'unwind' || Trap || (typeof ExitStatus !== 'undefined' && Ex instanceof ExitStatus) || (typeof ABORT !== 'undefined' && ABORT)) {
			throw Ex;
		}
		var Text;
		try {
			Text = (Ex && typeof Ex === 'object' && 'message' in Ex) ? String(Ex.name || 'Error') + ': ' + String(Ex.message)
				: (Ex && typeof Ex === 'object') ? 'a thrown object ' + JSON.stringify(Ex) : 'a thrown ' + typeof Ex + ' ' + String(Ex);
		} catch (Unprintable) {
			Text = 'an exception that cannot be printed';
		}
		var Message = 'WebGPU: a JavaScript exception escaped a WebGPU call on the browser main thread: ' + Text.split(String.fromCharCode(10)).join(' ');
		if (Ex && Ex.stack) {
			console.error('WebGPU main-thread exception stack: ' + String(Ex.stack));
		}
		err('Fatal error: ' + Message);
		abort(Message);
	}
});

void FWebGPUExecutor::DrainFromEventLoop()
{
	WebGPUGuardedMainThreadEntry(0, 0);
}

void FWebGPUExecutor::EndFrameWait(uint32 Serial)
{
	WebGPUGuardedMainThreadEntry(1, int(Serial));
}

void FWebGPUExecutor::RunGuardedMainThreadEntry(int32 Kind, uint32 Serial)
{
	if (Kind == 0)
	{
		DrainFromEventLoopBody();
	}
	else
	{
		EndFrameWaitBody(Serial);
	}
}

void FWebGPUExecutor::DrainFromEventLoopBody()
{
	if (bAwaitingFrame)
	{
		// A present waits for the browser's frame: its frame callback drains, and bDrainScheduled stays set until then, so
		// producers' wake-ups add no more of these
		GWebGPUWaitStats.HeldDrains.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	bDrainScheduled.store(false);
	Drain();
}

void FWebGPUExecutor::EndFrameWaitBody(uint32 Serial)
{
	if (!bFrameWaitPending || Serial != FrameWaitSerial)
	{
		return;   // ended already: by the timer of a hide during the wait, or by the frame callback once the page was shown
	}
	bFrameWaitPending = false;
	bAwaitingFrame = false;
	bDrainScheduled.store(false);
	Drain();
}

void FWebGPUExecutor::SetPageHidden(bool bHidden)
{
	// The render-fence timeout (g.TimeoutForBlockOnRenderFence) is suspended once per hide and resumed once per show, that
	// long after the show: a game-thread wait that started while the page was hidden counts from its start, so resumed at the
	// show it would time out at once although its frame is moments away. A hide before then keeps the suspension
	static bool bTimeoutSuspended = false;
	static uint32 ResumeSerial = 0;
	if (bHidden == bPageHidden)
	{
		return;
	}
	bPageHidden = bHidden;
	++ResumeSerial;
	if (bHidden)
	{
		PageHiddenAt = FPlatformTime::Seconds();
		PresentsWhileHidden = 0;
		if (!bTimeoutSuspended)
		{
			bTimeoutSuspended = true;
			SuspendRenderThreadTimeout();
		}
		UE_LOG(LogWebGPU, Display, TEXT("WebGPU: page hidden: frame gate on timer, render-fence timeout suspended"));
		if (bFrameWaitPending)
		{
			// the last present waits for an animation frame that does not come while the page is hidden
			emscripten_set_timeout([](void* Serial) { GWebGPUExecutor.EndFrameWait(uint32(uintptr_t(Serial))); }, 0.0,
				reinterpret_cast<void*>(uintptr_t(FrameWaitSerial)));
		}
		return;
	}
	int32 DelayMs = 120000;
	if (IConsoleVariable* Timeout = IConsoleManager::Get().FindConsoleVariable(TEXT("g.TimeoutForBlockOnRenderFence")))
	{
		DelayMs = Timeout->GetInt();
	}
	FParse::Value(FCommandLine::Get(), TEXT("WebGPUHiddenResumeDelay="), DelayMs);
	UE_LOG(LogWebGPU, Display, TEXT("WebGPU: page visible: frame gate on animation frame, render-fence timeout resumed in %.1f s (hidden %.1f s, %u frames presented while hidden)"),
		DelayMs / 1000.0, FPlatformTime::Seconds() - PageHiddenAt, PresentsWhileHidden);
	emscripten_set_timeout([](void* Serial)
	{
		if (uint32(uintptr_t(Serial)) == ResumeSerial && bTimeoutSuspended)
		{
			bTimeoutSuspended = false;
			ResumeRenderThreadTimeout();
			UE_LOG(LogWebGPU, Display, TEXT("WebGPU: render-fence timeout resumed"));
		}
	}, double(FMath::Max(DelayMs, 0)), reinterpret_cast<void*>(uintptr_t(ResumeSerial)));
}
#endif

// ----------------------------------------------------------------------------------------------------------------------
// Module

static bool WebGPUCreateInstance()
{
	if (GWebGPUExecutor.Instance)
	{
		return true;
	}
	WGPUInstanceDescriptor Desc = WGPU_INSTANCE_DESCRIPTOR_INIT;
	GWebGPUExecutor.Instance = wgpuCreateInstance(&Desc);
	return GWebGPUExecutor.Instance != nullptr;
}

bool FWebGPUDynamicRHIModule::IsSupported()
{
#if PLATFORM_WASM
	return true;
#else
	// The DLL is delay-loaded: check it is there before touching it
	FString DllPath = FPaths::Combine(FPlatformProcess::GetModulesDirectory(), TEXT("webgpu_dawn.dll"));
	void* Handle = FPlatformProcess::GetDllHandle(*DllPath);
	if (!Handle)
	{
		Handle = FPlatformProcess::GetDllHandle(TEXT("webgpu_dawn.dll"));
	}
	return Handle != nullptr;
#endif
}

bool FWebGPUDynamicRHIModule::IsSupported(ERHIFeatureLevel::Type RequestedFeatureLevel)
{
	return RequestedFeatureLevel == ERHIFeatureLevel::ES3_1 || RequestedFeatureLevel == ERHIFeatureLevel::Num ? IsSupported() : false;
}

FDynamicRHI* FWebGPUDynamicRHIModule::CreateRHI(ERHIFeatureLevel::Type RequestedFeatureLevel)
{
	GWebGPURHI = new FWebGPUDynamicRHI();
	return GWebGPURHI;
}

// ----------------------------------------------------------------------------------------------------------------------
// Device

namespace
{
	TAutoConsoleVariable<int32> CVarWritableDepth(
		TEXT("r.WebGPU.WritableDepth"), -1,
		TEXT("1: a render pass that would attach its depth target read-only attaches it writable (loaded and stored; none of its")
		TEXT(" pipelines writes depth), and its draws sample a copy of the target made before the pass. For WebKit before 27,")
		TEXT(" which fails every depth test against a read-only depth attachment. 0: off. -1 (default): on for WebKit before 27")
		TEXT(" and for WebKit whose version the user agent does not name (WebGPUPrivate.h, WebKitMajor). Read when the device is")
		TEXT(" created, so a device profile or -dpcvars sets it"),
		ECVF_Default);

	struct FWebGPURequestState
	{
		FEvent* Done = nullptr;
		bool bOk = false;
		FString Message;
	};

	bool GDeviceHasTimestampQuery = false;   // the device was created with the timestamp-query feature

	// The vendor the browser names (GPUAdapterInfo.vendor, which has no numeric id), matched by whole word: "ati" and "arm"
	// are also inside other names ("Intel Corporation"). Unknown when the name is empty or not a vendor the engine knows:
	// the engine's vendor checks (IsRHIDeviceNVIDIA and the others) assert on 0, the id of an adapter never queried
	EGpuVendorId VendorIdFromString(const FString& Vendor)
	{
		FString Words = Vendor.ToLower();
		for (TCHAR& Char : Words)
		{
			if (!FChar::IsAlnum(Char))
			{
				Char = TEXT(' ');
			}
		}
		TArray<FString> Names;
		Words.ParseIntoArrayWS(Names);
		for (const FString& Name : Names)
		{
			if (Name == TEXT("nvidia")) { return EGpuVendorId::Nvidia; }
			if (Name == TEXT("amd") || Name == TEXT("ati")) { return EGpuVendorId::Amd; }
			if (Name == TEXT("intel")) { return EGpuVendorId::Intel; }
			if (Name == TEXT("apple")) { return EGpuVendorId::Apple; }
			if (Name == TEXT("qualcomm")) { return EGpuVendorId::Qualcomm; }
			if (Name == TEXT("arm")) { return EGpuVendorId::Arm; }
			if (Name == TEXT("img") || Name == TEXT("imagination")) { return EGpuVendorId::ImgTec; }
			if (Name == TEXT("broadcom")) { return EGpuVendorId::Broadcom; }
			if (Name == TEXT("microsoft")) { return EGpuVendorId::Microsoft; }
			if (Name == TEXT("mesa")) { return EGpuVendorId::Mesa; }
		}
		return EGpuVendorId::Unknown;
	}

	// navigator.deviceMemory in GB (rounded down to a power of two by the browser); 0 where the browser does not report it
	double GWebGPUDeviceMemoryGB = 0.0;

	// The texture streaming pool. WebGPU reports no video memory size, so the pool comes from what the device and the browser
	// do report: the device's memory, the wasm heap's ceiling, the adapter's buffer limit and the renderer tier.
	void WebGPUChooseTexturePool()
	{
		IConsoleVariable* CVarPoolSize = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Streaming.PoolSize"));
		const int32 Setting = CVarPoolSize ? CVarPoolSize->GetInt() : -1;
		const uint32 SetBy = CVarPoolSize ? (uint32(CVarPoolSize->GetFlags()) & ECVF_SetByMask) : uint32(ECVF_SetByConstructor);

		// A value from an ini, a device profile, -dpcvars, the command line or the console wins. The scalability groups'
		// values (400 to 3000 MB, sized for desktop video memory) and -1 (the default size) do not.
		if (Setting >= 0 && SetBy > uint32(ECVF_SetByScalability))
		{
			GTexturePoolSize = int64(Setting) * 1024 * 1024;
			UE_LOGF(LogWebGPU, Display, "WebGPU: texture streaming pool %d MB (r.Streaming.PoolSize, set by %ls)", Setting,
				GetConsoleVariableSetByName(EConsoleVariableFlags(SetBy)));
			return;
		}

		const FPlatformMemoryConstants& Memory = FPlatformMemory::GetConstants();
		const bool bDesktopTier = GMaxRHIFeatureLevel >= ERHIFeatureLevel::SM5;
#if PLATFORM_WASM
		const double DeviceGB = GWebGPUDeviceMemoryGB;
#else
		const double DeviceGB = double(Memory.TotalPhysicalGB);
#endif
		// The device's memory: a tenth on the desktop tier, a sixteenth on the mobile tier (8 GB: 819 and 512 MB). Browsers
		// that do not report it keep the former fixed size, 400 MB.
		const int64 DeviceMB = DeviceGB > 0.0 ? int64(DeviceGB * 1024.0 / (bDesktopTier ? 10.0 : 16.0)) : 400;
		int64 PoolMB = DeviceMB;
#if PLATFORM_WASM
		// An eighth of the engine's heap ceiling (TotalPhysical: emscripten_get_heap_max, or a device profile's fixed memory; 512 MB
		// for 4 GB; the 128 MB floor below still applies to a ceiling under 1 GB): streamed mips pass through the heap on
		// their way to the GPU, and the pool keeps mips it no longer needs cached up to its size, memory a browser on a
		// unified-memory device takes from the same RAM as the heap
		const int64 HeapCapMB = int64(Memory.TotalPhysical / (1024 * 1024)) / 8;
		PoolMB = FMath::Min(PoolMB, HeapCapMB);
#else
		const int64 HeapCapMB = 0;
#endif
		// The adapter's buffer limit marks the GPU's class: 256 MB on low-end mobile GPUs, 2 to 4 GB on desktop GPUs
		const int64 BufferCapMB = int64(GWebGPU.Limits.maxBufferSize / (1024 * 1024)) / 2;
		if (BufferCapMB > 0)
		{
			PoolMB = FMath::Min(PoolMB, BufferCapMB);
		}
		// The mobile tier runs on phones whose tab has one memory budget for the heap, the JS and the GPU: the pool fills with
		// mips nobody wants any more up to its size, so a large pool is memory that grows over a session. Lyra's L_Expanse on
		// the mobile tier wants 60-95 MB in a match (237 MB once, while the next match loads); with the 512 MB pool its
		// streamed textures grew from 182 to 334 MB over ten minutes, with 200 MB from 182 to 192 MB, never over budget
		const int64 MobileCapMB = 192;
		if (!bDesktopTier)
		{
			PoolMB = FMath::Min(PoolMB, MobileCapMB);
		}
#if PLATFORM_WASM
		PoolMB = FMath::Clamp<int64>(PoolMB & ~int64(15), 64, 2048);
#else
		PoolMB = FMath::Clamp<int64>(PoolMB & ~int64(15), 128, 2048);
#endif
		GTexturePoolSize = PoolMB * 1024 * 1024;

		// The value goes into the cvar at device-profile priority, so a later scalability change keeps it (the streamer
		// re-reads the cvar). Settings above that priority (ConsoleVariables ini, command line, console) are left as they are.
		if (CVarPoolSize && SetBy <= uint32(ECVF_SetByDeviceProfile))
		{
			CVarPoolSize->Set(int32(PoolMB), ECVF_SetByDeviceProfile);
		}
		UE_LOGF(LogWebGPU, Display, "WebGPU: texture streaming pool %lld MB (%ls tier; device memory %.2f GB: %lld MB; wasm heap cap %lld MB; adapter maxBufferSize %llu MB: cap %lld MB%ls)",
			PoolMB, bDesktopTier ? TEXT("desktop") : GWebGPU.bMobileDeferred ? TEXT("deferred") : TEXT("forward"), DeviceGB, DeviceMB, HeapCapMB,
			(unsigned long long)(GWebGPU.Limits.maxBufferSize / (1024 * 1024)), BufferCapMB, bDesktopTier ? TEXT("") : TEXT("; mobile tier cap 192 MB"));
	}

	/**
	 * The dynamic uniform buffers per pipeline layout the RHI asks the device for, from the adapter's count; the first half
	 * of it per stage take dynamic offsets (GWebGPU.DynamicUniformsPerStage). The outcomes, which the asserts below check:
	 * an adapter that offers 10 or more gets 10, so 5 per stage (Chrome 10, WebKit 65535, Firefox 15 on Vulkan); one that
	 * offers 8 or 9 keeps its own, so 4 per stage (Firefox 8 on D3D12 and Metal). Which uniform bindings take dynamic
	 * offsets is part of each layout's signature and so of every pipeline key, and a device that took 12 or more (6 or
	 * more per stage) made other layouts than a prewarm list recorded on Chrome (5 per stage) names in every stage of more
	 * than 5 uniform bindings, so it never met those pipelines (UE-413628); one that offers 8 or 9 still differs from those
	 * lists in every stage of 5 or more. WebGPU's default 8 is the floor, also for an adapter that reports the limit as
	 * undefined (not an undefined request and an unbounded per-stage count) or as 0 (on the web a limit the browser does
	 * not report reaches C++ as 0); every adapter offers at least that. bAdapterCount (-WebGPUAdapterDynamicUniforms, the A/B
	 * arm and the rollback) asks for the adapter's whole count, so its half per stage: a list recorded on Chrome then differs
	 * from such a device's draws wherever that half is not 5 (in every stage of more than 5 uniform bindings where the
	 * adapter offers 12 or more, of 5 or more where it offers 8 or 9, and nowhere where it offers 10 or 11), and the replay
	 * skips those lines (WebGPUPipelines.cpp StaleRecordedLayout, counted in the prewarm summary). The request never asks
	 * for more than the adapter offers (requestDevice rejects that).
	 */
	constexpr uint32 DynamicUniformBuffersToRequest(uint32 AdapterCount, bool bAdapterCount)
	{
		const uint32 Offered = AdapterCount != WGPU_LIMIT_U32_UNDEFINED && AdapterCount > 8u ? AdapterCount : 8u;
		return bAdapterCount || Offered < 10u ? Offered : 10u;
	}
	// The outcomes in DynamicUniformBuffersToRequest's doc, per stage (half the layout's count), checked wherever this compiles
	static_assert(DynamicUniformBuffersToRequest(8u, false) / 2 == 4 && DynamicUniformBuffersToRequest(9u, false) / 2 == 4
		&& DynamicUniformBuffersToRequest(10u, false) / 2 == 5 && DynamicUniformBuffersToRequest(15u, false) / 2 == 5
		&& DynamicUniformBuffersToRequest(65535u, false) / 2 == 5
		&& DynamicUniformBuffersToRequest(WGPU_LIMIT_U32_UNDEFINED, false) / 2 == 4 && DynamicUniformBuffersToRequest(0u, false) / 2 == 4,
		"dynamic uniform offsets per stage: 4 where the adapter offers 8 or 9, 5 where it offers 10 or more");
	static_assert(DynamicUniformBuffersToRequest(8u, true) / 2 == 4 && DynamicUniformBuffersToRequest(10u, true) / 2 == 5
		&& DynamicUniformBuffersToRequest(15u, true) / 2 == 7 && DynamicUniformBuffersToRequest(65535u, true) / 2 == 32767,
		"dynamic uniform offsets per stage under -WebGPUAdapterDynamicUniforms: the adapter's half");

#if PLATFORM_WASM
	/**
	 * The device the page created while the game downloaded (Build/Template/wasm-prewarm.js leaves it in
	 * Module.preinitializedWebGPUDevice), so the browser's GPU process can start on the device and the game's shaders before
	 * the engine runs. The contract between the two: the page asks for at least every feature and limit the RHI asks for on
	 * that adapter, and the RHI takes the page's device when it has every one of them (Features, Required), so the renderer
	 * gets what it asks for either way. A granted limit may exceed the request where the RHI never uses the value it reads
	 * back from the device it gets (GWebGPU.Limits), or reads back a value the adapter has anyway (a page that has not picked its tier asks
	 * for the desktop tier's limits too). maxDynamicUniformBuffersPerPipelineLayout is the first kind: the page asks for the
	 * adapter's whole count (at least 8) on purpose, since the RHI asks for at most 10 by default and for the adapter's count
	 * under -WebGPUAdapterDynamicUniforms (DynamicUniformBuffersToRequest), so both take its device; its per-stage count
	 * comes from Required. The storage buffers per stage are read back where a test option lowers the request, so
	 * -WebGPUMaxStorageBuffersPerStage leaves the page's device (the adapter's limit) unused. It is declined too under -WebGPUNoPageDevice,
	 * when it cannot be imported and when its limits cannot be read. Each reason is logged, the page is told, and the RHI
	 * requests its own device.
	 */
	WGPUDevice TakePageDevice(const TArray<WGPUFeatureName>& Features, const WGPULimits& Required)
	{
		if (!WebGPUHasPageDevice())
		{
			return nullptr;
		}
		FString Gaps;
		WGPUDevice Device = nullptr;
		if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoPageDevice")))
		{
			Gaps = TEXT(" -WebGPUNoPageDevice;");
		}
		else if (FCString::Strifind(FCommandLine::Get(), TEXT("WebGPUMaxStorageBuffersPerStage=")))
		{
			// the page's device has the adapter's storage buffer limit, not the one this test option asks for
			Gaps = TEXT(" -WebGPUMaxStorageBuffersPerStage;");
		}
		else if (!(Device = emscripten_webgpu_get_device()))
		{
			Gaps = TEXT(" it could not be imported;");
		}
		FString Extra;
		if (Device)
		{
			for (const WGPUFeatureName Feature : Features)
			{
				if (!wgpuDeviceHasFeature(Device, Feature))
				{
					Gaps += FString::Printf(TEXT(" feature 0x%x;"), uint32(Feature));
				}
			}
			WGPUSupportedFeatures Supported = WGPU_SUPPORTED_FEATURES_INIT;
			wgpuDeviceGetFeatures(Device, &Supported);
			for (size_t Index = 0; Index < Supported.featureCount; ++Index)
			{
				if (!Features.Contains(Supported.features[Index]))
				{
					Extra += FString::Printf(TEXT(" 0x%x"), uint32(Supported.features[Index]));
				}
			}
			wgpuSupportedFeaturesFreeMembers(Supported);

			WGPULimits Have = WGPU_LIMITS_INIT;
			if (wgpuDeviceGetLimits(Device, &Have) != WGPUStatus_Success)
			{
				Gaps += TEXT(" no limits;");
			}
			else
			{
				// Every limit of the struct, so a limit the RHI starts asking for later is checked too: an unset one holds the
				// undefined value (all bits set); max limits must reach Required, min limits (alignments) must not exceed it
#define UE_WEBGPU_CHECK_LIMIT(Field, bMin) \
				if (Required.Field != decltype(Required.Field)(~0ull) && (bMin ? Have.Field > Required.Field : Have.Field < Required.Field)) \
				{ \
					Gaps += FString::Printf(TEXT(" %s %llu (wanted %llu);"), ANSI_TO_TCHAR(#Field), (unsigned long long)Have.Field, (unsigned long long)Required.Field); \
				}
				UE_WEBGPU_CHECK_LIMIT(maxTextureDimension1D, false)
				UE_WEBGPU_CHECK_LIMIT(maxTextureDimension2D, false)
				UE_WEBGPU_CHECK_LIMIT(maxTextureDimension3D, false)
				UE_WEBGPU_CHECK_LIMIT(maxTextureArrayLayers, false)
				UE_WEBGPU_CHECK_LIMIT(maxBindGroups, false)
				UE_WEBGPU_CHECK_LIMIT(maxBindGroupsPlusVertexBuffers, false)
				UE_WEBGPU_CHECK_LIMIT(maxBindingsPerBindGroup, false)
				UE_WEBGPU_CHECK_LIMIT(maxDynamicUniformBuffersPerPipelineLayout, false)
				UE_WEBGPU_CHECK_LIMIT(maxDynamicStorageBuffersPerPipelineLayout, false)
				UE_WEBGPU_CHECK_LIMIT(maxSampledTexturesPerShaderStage, false)
				UE_WEBGPU_CHECK_LIMIT(maxSamplersPerShaderStage, false)
				UE_WEBGPU_CHECK_LIMIT(maxStorageBuffersPerShaderStage, false)
				UE_WEBGPU_CHECK_LIMIT(maxStorageTexturesPerShaderStage, false)
				UE_WEBGPU_CHECK_LIMIT(maxUniformBuffersPerShaderStage, false)
				UE_WEBGPU_CHECK_LIMIT(maxUniformBufferBindingSize, false)
				UE_WEBGPU_CHECK_LIMIT(maxStorageBufferBindingSize, false)
				UE_WEBGPU_CHECK_LIMIT(minUniformBufferOffsetAlignment, true)
				UE_WEBGPU_CHECK_LIMIT(minStorageBufferOffsetAlignment, true)
				UE_WEBGPU_CHECK_LIMIT(maxVertexBuffers, false)
				UE_WEBGPU_CHECK_LIMIT(maxBufferSize, false)
				UE_WEBGPU_CHECK_LIMIT(maxVertexAttributes, false)
				UE_WEBGPU_CHECK_LIMIT(maxVertexBufferArrayStride, false)
				UE_WEBGPU_CHECK_LIMIT(maxInterStageShaderVariables, false)
				UE_WEBGPU_CHECK_LIMIT(maxColorAttachments, false)
				UE_WEBGPU_CHECK_LIMIT(maxColorAttachmentBytesPerSample, false)
				UE_WEBGPU_CHECK_LIMIT(maxComputeWorkgroupStorageSize, false)
				UE_WEBGPU_CHECK_LIMIT(maxComputeInvocationsPerWorkgroup, false)
				UE_WEBGPU_CHECK_LIMIT(maxComputeWorkgroupSizeX, false)
				UE_WEBGPU_CHECK_LIMIT(maxComputeWorkgroupSizeY, false)
				UE_WEBGPU_CHECK_LIMIT(maxComputeWorkgroupSizeZ, false)
				UE_WEBGPU_CHECK_LIMIT(maxComputeWorkgroupsPerDimension, false)
				UE_WEBGPU_CHECK_LIMIT(maxImmediateSize, false)
#undef UE_WEBGPU_CHECK_LIMIT
			}
		}
		if (!Gaps.IsEmpty())
		{
			UE_LOGF(LogWebGPU, Display, "WebGPU: the page's device is not used, the RHI requests its own:%ls", *Gaps);
			WebGPUAnswerPageDevice(0, TCHAR_TO_UTF8(*Gaps.TrimStartAndEnd()));
			if (Device)
			{
				wgpuDeviceRelease(Device);
			}
			return nullptr;
		}
		WebGPUWatchPageDevice();
		WebGPUAnswerPageDevice(1, "");
		UE_LOGF(LogWebGPU, Display, "WebGPU: device from the page (Module.preinitializedWebGPUDevice); %d features as the RHI asks%ls%ls",
			Features.Num(), Extra.IsEmpty() ? TEXT("") : TEXT(", and more than it asks:"), *Extra);
		return Device;
	}
#endif
}

FWebGPUDynamicRHI::FWebGPUDynamicRHI()
{
	GWebGPUExecutor.Start();
	GRHIKeptWorkScopeHook = &UE::WebGPU::KeptWorkScopeHook;   // one-time scene captures draw everything (WebGPUPipelines.h)
}

void FWebGPUDynamicRHI::RHIGetTextureMemoryStats(FTextureMemoryStats& OutStats)
{
	// The streamer budgets against TexturePoolSize: left at 0 it reported the pool over budget and kept every mip at its lowest
	UE::RHICore::FillBaselineTextureMemoryStats(OutStats);
	OutStats.LargestContiguousAllocation = OutStats.StreamingMemorySize;
}

void FWebGPUDynamicRHI::Init()
{
	GRHITransitionPrivateData_SizeInBytes = sizeof(FWebGPUTransitionData);
	GRHITransitionPrivateData_AlignInBytes = alignof(FWebGPUTransitionData);
#if PLATFORM_WASM && defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD
	// Single-threaded browser main-thread mode (no SharedArrayBuffer / COOP / COEP):
	// JS acquires navigator.gpu adapter + device asynchronously into Module.preinitializedWebGPUDevice before Init().
	if (!WebGPUHasPageDevice() || !WebGPUCreateInstance())
	{
		UE_LOG(LogWebGPU, Warning, TEXT("WebGPU (no-pthread): no preinitializedWebGPUDevice provided; caller may fall back to WebGL2RHI"));
		return;
	}
	WGPUDevice PageDevice = emscripten_webgpu_get_device();
	if (!PageDevice)
	{
		UE_LOG(LogWebGPU, Warning, TEXT("WebGPU (no-pthread): emscripten_webgpu_get_device() returned null"));
		return;
	}
	GWebGPU.Device = PageDevice;
	GWebGPU.Queue = wgpuDeviceGetQueue(PageDevice);
	GWebGPU.Limits = WGPU_LIMITS_INIT;
	wgpuDeviceGetLimits(PageDevice, &GWebGPU.Limits);
	GWebGPU.AdapterName = TEXT("WebGPU (Browser)");
	GWebGPU.VendorId = uint32(EGpuVendorId::Unknown);
	GWebGPU.bPerAspectUsage = EM_ASM_INT({ return navigator.userAgent.indexOf('Firefox') < 0 ? 1 : 0; }) != 0;
	GWebGPU.WebKitMajor = EM_ASM_INT({
		var U = navigator.userAgent;
		var Apple = typeof navigator.vendor === 'string' && navigator.vendor.indexOf('Apple') === 0;
		if (!Apple && (U.indexOf('AppleWebKit') < 0 || U.indexOf('Chrome') >= 0)) return -1;
		var Major = 0;
		var Os = /(?:iPhone OS|CPU OS) ([0-9]+)_([0-9]+)/.exec(U);
		if (Os && Os[1] != '18') Major = parseInt(Os[1], 10);
		var At = U.indexOf(' Version/');
		var Safari = At >= 0 ? parseInt(U.substring(At + 9), 10) : 0;
		if (Safari > Major) Major = Safari;
		return Major;
	});
	GWebGPU.bFragmentStageAlways = GWebGPU.WebKitMajor >= 0;
	GWebGPU.bWritableDepthAttachments = (GWebGPU.WebKitMajor >= 0 && GWebGPU.WebKitMajor < 27);
	GWebGPU.bFloat32Filterable = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_Float32Filterable) != 0;
	GWebGPU.bFloat32Blendable = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_Float32Blendable) != 0;
	GWebGPU.bDepth32Stencil8 = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_Depth32FloatStencil8) != 0;
	GWebGPU.bRG11B10Renderable = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_RG11B10UfloatRenderable) != 0;
	GWebGPU.bDepthClipControl = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_DepthClipControl) != 0;
	GWebGPU.bBC = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_TextureCompressionBC) != 0;
	GWebGPU.bASTC = wgpuDeviceHasFeature(PageDevice, WGPUFeatureName_TextureCompressionASTC) != 0;
	GWebGPU.DynamicUniformsPerStage = int32(DynamicUniformBuffersToRequest(GWebGPU.Limits.maxDynamicUniformBuffersPerPipelineLayout, false) / 2);
	WebGPUWatchPageDevice();
	WebGPUAnswerPageDevice(1, "");
#else
	FWebGPURequestState State;
	State.Done = FPlatformProcess::GetSynchEventFromPool(true);

	// Instance, adapter and device on the executor; the callbacks fire spontaneously (browser) or from ProcessEvents (native)
	GWebGPUExecutor.BeginAsync();
	GWebGPUExecutor.Enqueue([&State]()
	{
#if PLATFORM_WASM
		WebGPUWatchRequest(&GWebGPURequestThrew, GWebGPURequestThrowReason, int(UE_ARRAY_COUNT(GWebGPURequestThrowReason)));
#endif
		WebGPURequestEnter(1);
		if (!WebGPUCreateInstance())
		{
			State.Message = TEXT("wgpuCreateInstance failed");
			State.Done->Trigger();
			WebGPURequestEnter(-1);
			return;
		}
		WGPURequestAdapterOptions Options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
		Options.powerPreference = WGPUPowerPreference_HighPerformance;
#if defined(UE_WEBGPU_COMPAT_MODE) && UE_WEBGPU_COMPAT_MODE
		Options.featureLevel = WGPUFeatureLevel_Compatibility;
		GWebGPU.bCompatibilityMode = true;
#else
		if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUCompat")))
		{
			Options.featureLevel = WGPUFeatureLevel_Compatibility;
			GWebGPU.bCompatibilityMode = true;
		}
#endif
#if WITH_WEBGPU_DAWN_NATIVE
		// Dawn's D3D12 backend offers subgroups only when it compiles with DXC (Chrome turns use_dxc on); it loads
		// dxcompiler.dll and dxil.dll from webgpu_dawn.dll's folder
		static const char* const SM5Toggles[] = { "use_dxc" };
		WGPUDawnTogglesDescriptor Toggles = WGPU_DAWN_TOGGLES_DESCRIPTOR_INIT;
		if (WebGPUWantsDesktopTier())
		{
			Toggles.enabledToggleCount = UE_ARRAY_COUNT(SM5Toggles);
			Toggles.enabledToggles = SM5Toggles;
			Options.nextInChain = &Toggles.chain;
		}
#endif
		WGPURequestAdapterCallbackInfo AdapterCallback = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
		AdapterCallback.mode = WGPUCallbackMode_AllowSpontaneous;
		AdapterCallback.userdata1 = &State;
		AdapterCallback.callback = [](WGPURequestAdapterStatus Status, WGPUAdapter Adapter, WGPUStringView Message, void* User1, void*)
		{
			FWebGPURequestState& Request = *static_cast<FWebGPURequestState*>(User1);
			WebGPURequestEnter(1);
			if (Status != WGPURequestAdapterStatus_Success || !Adapter)
			{
				Request.Message = FString::Printf(TEXT("no WebGPU adapter: %s"), *WebGPUToString(Message));
				Request.Done->Trigger();
				WebGPURequestEnter(-1);
				return;
			}
			GWebGPU.Adapter = Adapter;

			// Without the adapter's info the adapter is unnamed and has no subgroup sizes (the desktop tier's wave sizes take their floor)
			WGPUAdapterInfo Info = WGPU_ADAPTER_INFO_INIT;
			const bool bHasInfo = WebGPUAdapterHasInfo() != 0;
			if (bHasInfo)
			{
				wgpuAdapterGetInfo(Adapter, &Info);
			}
			else
			{
				UE_LOGF(LogWebGPU, Warning, "WebGPU: the browser's adapter has no info (GPUAdapter.info): its name and subgroup sizes are unknown");
			}
			const FString Vendor = WebGPUToString(Info.vendor);
			const FString Architecture = WebGPUToString(Info.architecture);
			const FString Device = WebGPUToString(Info.device);
			const FString Description = WebGPUToString(Info.description);
			const FString VendorArchitecture = FString::Printf(TEXT("%s %s"), *Vendor, *Architecture).TrimStartAndEnd();
			GWebGPU.AdapterName = !Device.IsEmpty() ? Device : (!Description.IsEmpty() ? Description : (!VendorArchitecture.IsEmpty() ? VendorArchitecture : FString(TEXT("Unknown"))));
			GWebGPU.VendorId = Info.vendorID != 0 ? Info.vendorID : uint32(VendorIdFromString(Vendor));
			if (GWebGPU.VendorId == uint32(EGpuVendorId::Unknown))
			{
				static bool bLoggedUnknownVendor = false;
				if (!bLoggedUnknownVendor)
				{
					bLoggedUnknownVendor = true;
					UE_LOGF(LogWebGPU, Display, "WebGPU: the browser names no vendor the engine knows for adapter \"%ls\" (vendor \"%ls\"): vendor Unknown (0x%08x)",
						*GWebGPU.AdapterName, *Vendor, GWebGPU.VendorId);
				}
			}
			GWebGPU.Backend = Info.backendType;
#if PLATFORM_WASM
			// In the browser every adapter reports the WebGPU backend, so the implementation comes
			// from the page: Firefox runs wgpu, which rejects sampling one aspect of a texture the pass writes the other aspect of
			// ("conflicting usages RESOURCE and DEPTH_STENCIL_WRITE", Firefox 157); Chrome, Edge and native run Dawn
			GWebGPU.bPerAspectUsage = EM_ASM_INT({ return navigator.userAgent.indexOf('Firefox') < 0 ? 1 : 0; }) != 0;
			// WebKit: Safari, and every iOS browser (Chrome on iOS reports CriOS, not Chrome), with its major version where the user
			// agent names it (WebGPUPrivate.h, WebKitMajor)
			// (No backslashes in this body: EM_ASM's JavaScript is a C string literal, which would drop them.) WebKit is also told
			// by navigator.vendor, which a web view's custom user agent does not change; a Worker's navigator has no vendor
			GWebGPU.WebKitMajor = EM_ASM_INT({
				var U = navigator.userAgent;
				var Apple = typeof navigator.vendor === 'string' && navigator.vendor.indexOf('Apple') === 0;
				if (!Apple && (U.indexOf('AppleWebKit') < 0 || U.indexOf('Chrome') >= 0)) return -1;
				var Major = 0;
				var Os = /(?:iPhone OS|CPU OS) ([0-9]+)_([0-9]+)/.exec(U);
				if (Os && Os[1] != '18') Major = parseInt(Os[1], 10);
				var At = U.indexOf(' Version/');
				var Safari = At >= 0 ? parseInt(U.substring(At + 9), 10) : 0;
				if (Safari > Major) Major = Safari;
				return Major;
			});
			GWebGPU.bFragmentStageAlways = GWebGPU.WebKitMajor >= 0;
			// The device's memory for the texture streaming pool (WebGPUChooseTexturePool); 0 in browsers that do not report it
			GWebGPUDeviceMemoryGB = EM_ASM_DOUBLE({ return (typeof navigator !== 'undefined' && navigator.deviceMemory) ? navigator.deviceMemory : 0; });
#endif
			// WebKit before 27 fails every depth test against a read-only depth attachment (WebGPUPrivate.h,
			// bWritableDepthAttachments). A WebKit that names no version counts as before 27: attached writable it renders right
			// at a small cost, while read-only on 26 it renders no 3D scene
			const bool bWebKitBefore27 = GWebGPU.WebKitMajor >= 0 && GWebGPU.WebKitMajor < 27;
			const int32 WritableDepth = CVarWritableDepth.GetValueOnAnyThread();
			GWebGPU.bWritableDepthAttachments = WritableDepth > 0 || (WritableDepth < 0 && bWebKitBefore27);
			if (GWebGPU.bWritableDepthAttachments)
			{
				UE_LOGF(LogWebGPU, Display, "WebGPU: read-only depth attachments are attached writable (r.WebGPU.WritableDepth %d, WebKit %d)",
					WritableDepth, GWebGPU.WebKitMajor);
			}
			UE_LOGF(LogWebGPU, Display, "WebGPU: texture usage tracked per aspect %ls (a stencil-only pass may sample its depth)", GWebGPU.bPerAspectUsage ? TEXT("yes") : TEXT("no: Firefox"));
			if (GWebGPU.bFragmentStageAlways)
			{
				UE_LOGF(LogWebGPU, Display, "WebGPU: pipelines without a pixel shader get an empty fragment stage (WebKit)");
			}
			GWebGPU.SubgroupMinSize = Info.subgroupMinSize;
			GWebGPU.SubgroupMaxSize = Info.subgroupMaxSize;
			if (bHasInfo)
			{
				wgpuAdapterInfoFreeMembers(Info);
			}

			WGPULimits AdapterLimits = WGPU_LIMITS_INIT;
			wgpuAdapterGetLimits(Adapter, &AdapterLimits);

			TArray<WGPUFeatureName> Features;
			auto Want = [&Features, Adapter](WGPUFeatureName Feature)
			{
				if (wgpuAdapterHasFeature(Adapter, Feature))
				{
					Features.Add(Feature);
					return true;
				}
				return false;
			};
			GWebGPU.bFloat32Filterable = Want(WGPUFeatureName_Float32Filterable);
			// Blending into 32-bit float targets: needed on the desktop tier (below), and wherever 16-bit normalized formats are
			// stored as 32-bit floats (WebGPUFormats.cpp), since some of those are blended into
			GWebGPU.bFloat32Blendable = Want(WGPUFeatureName_Float32Blendable);
			// Chrome exposes the tier 1 unorm16 formats as unfilterable-float (UE samples SSProfiles through a filtering sampler):
			// the browser keeps tier 1 for its other formats and stores unorm16 data as half floats (bUnorm16AsHalf)
			const bool bTier1 = Want(WGPUFeatureName_TextureFormatsTier1);
			GWebGPU.bTier1Formats = bTier1;
#if WITH_WEBGPU_DAWN_NATIVE
			GWebGPU.bUnorm16Formats = Want(WGPUFeatureName_Unorm16TextureFormats) || bTier1;
#else
			GWebGPU.bUnorm16Formats = false;
#endif
			GWebGPU.bBC = Want(WGPUFeatureName_TextureCompressionBC);
			// BC volume textures (large games have BC1 and BC3 3D textures) need the sliced-3D feature
			GWebGPU.bBCSliced3D = GWebGPU.bBC && Want(WGPUFeatureName_TextureCompressionBCSliced3D);
			// ASTC (LDR) where the adapter has no BC, as most mobile GPUs, or with -WebGPUASTC: a BC adapter otherwise requests the
			// same features as before. WebGPUSetupPixelFormats maps the ASTC formats when the device has the feature
			const bool bForceASTC = FParse::Param(FCommandLine::Get(), TEXT("WebGPUASTC"));
			GWebGPU.bASTC = (!GWebGPU.bBC || bForceASTC) && Want(WGPUFeatureName_TextureCompressionASTC);
			if (GWebGPU.bASTC || bForceASTC)
			{
				UE_LOGF(LogWebGPU, Display, "WebGPU texture compression: bc %d, astc %d%ls", GWebGPU.bBC ? 1 : 0, GWebGPU.bASTC ? 1 : 0,
					bForceASTC ? TEXT(" (-WebGPUASTC)") : TEXT(""));
			}
			GWebGPU.bDepth32Stencil8 = Want(WGPUFeatureName_Depth32FloatStencil8);
			GWebGPU.bRG11B10Renderable = Want(WGPUFeatureName_RG11B10UfloatRenderable);
			GWebGPU.bDepthClipControl = Want(WGPUFeatureName_DepthClipControl);
			Want(WGPUFeatureName_IndirectFirstInstance);
			// SV_PrimitiveID (WGSL primitive_index) is an optional feature: the quad complexity debug views need it and are not
			// offered without it (AllowDebugViewShaderMode). -WebGPUNoPrimitiveIndex runs as on an adapter without it.
			GRHIGlobals.SupportsPixelShaderPrimitiveID = !FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoPrimitiveIndex")) && Want(WGPUFeatureName_PrimitiveIndex);
			if (!GRHIGlobals.SupportsPixelShaderPrimitiveID)
			{
				UE_LOGF(LogWebGPU, Log, "WebGPU: no primitive-index; the quad complexity debug views are off");
			}
			GWebGPU.bBGRA8Storage = Want(WGPUFeatureName_BGRA8UnormStorage);
			// The engine's timestamp queries and -WebGPUTimestamps (WebGPUQueries.cpp)
			GDeviceHasTimestampQuery = Want(WGPUFeatureName_TimestampQuery);
			// Request shader-f16 when offered by mobile Vulkan/Metal adapters for 2x half-float ALU throughput
			GWebGPU.bShaderF16 = Want(WGPUFeatureName_ShaderF16);
			// The desktop tier's shaders use subgroups (wave operations) and clip distances
			const bool bWantSM5 = WebGPUWantsDesktopTier();
			if (bWantSM5)
			{
				// What the adapter offers, for the bring-up (feature enum values as webgpu.h numbers them)
				WGPUSupportedFeatures Supported = WGPU_SUPPORTED_FEATURES_INIT;
				wgpuAdapterGetFeatures(Adapter, &Supported);
				FString List;
				for (size_t Index = 0; Index < Supported.featureCount; ++Index)
				{
					List += FString::Printf(TEXT(" 0x%x"), uint32(Supported.features[Index]));
				}
				wgpuSupportedFeaturesFreeMembers(Supported);
				FPlatformMisc::LocalPrint(*FString::Printf(TEXT("WEBGPU adapter features (%d):%s\n"), int32(Supported.featureCount), *List));
				UE_LOGF(LogWebGPU, Display, "-WebGPUSM5: adapter features%ls; subgroup sizes %u-%u", *List, GWebGPU.SubgroupMinSize, GWebGPU.SubgroupMaxSize);
				GWebGPU.bSubgroups = Want(WGPUFeatureName_Subgroups);
				GWebGPU.bClipDistances = Want(WGPUFeatureName_ClipDistances);
				// read_write storage textures in the formats the deferred renderer's compute passes write (rgba16float, r32uint...)
				GWebGPU.bTier2Formats = Want(WGPUFeatureName_TextureFormatsTier2);
				// The desktop tier's shaders write @blend_src outputs (DataDrivenPlatformInfo.ini bSupportsDualSourceBlending): thin
				// translucency's coloured transmittance and the diffuse-indirect composite
				if (!Want(WGPUFeatureName_DualSourceBlending))
				{
					UE_LOGF(LogWebGPU, Error, "-WebGPUSM5: the adapter has no dual-source-blending; pipelines with @blend_src outputs will fail");
				}
				// Blending into 32-bit float targets: hair strands accumulate their view transmittance (r32float) and hair count
				// (rg32float) additively
				if (!GWebGPU.bFloat32Blendable)
				{
					UE_LOGF(LogWebGPU, Error, "-WebGPUSM5: the adapter has no float32-blendable; pipelines blending into 32-bit float targets will fail");
				}
			}

			// Defaults, raised only where UE needs more and the adapter has it
			WGPULimits Required = WGPU_LIMITS_INIT;
			Required.maxSampledTexturesPerShaderStage = AdapterLimits.maxSampledTexturesPerShaderStage;
			Required.maxStorageBuffersPerShaderStage = AdapterLimits.maxStorageBuffersPerShaderStage;
			// -WebGPUMaxStorageBuffersPerStage=N asks for at most N (at least WebGPU's default 8): a desktop adapter then runs as one
			// that reports N, e.g. 10 like Chrome on an Apple GPU (Dawn's Metal backend)
			uint32 MaxStorageBuffers = 0;
			if (FParse::Value(FCommandLine::Get(), TEXT("WebGPUMaxStorageBuffersPerStage="), MaxStorageBuffers) && MaxStorageBuffers != 0)
			{
				Required.maxStorageBuffersPerShaderStage = FMath::Clamp<uint32>(MaxStorageBuffers, 8u, AdapterLimits.maxStorageBuffersPerShaderStage);
				UE_LOGF(LogWebGPU, Display, "-WebGPUMaxStorageBuffersPerStage: asking for %u storage buffers per stage (the adapter has %u)",
					Required.maxStorageBuffersPerShaderStage, AdapterLimits.maxStorageBuffersPerShaderStage);
			}
			Required.maxColorAttachments = AdapterLimits.maxColorAttachments;
			Required.maxBufferSize = AdapterLimits.maxBufferSize;
			Required.maxStorageBufferBindingSize = AdapterLimits.maxStorageBufferBindingSize;
			Required.maxTextureDimension2D = AdapterLimits.maxTextureDimension2D;
			Required.maxTextureDimension1D = AdapterLimits.maxTextureDimension1D;
			Required.maxTextureArrayLayers = AdapterLimits.maxTextureArrayLayers;
			Required.maxUniformBuffersPerShaderStage = AdapterLimits.maxUniformBuffersPerShaderStage;
			Required.maxSamplersPerShaderStage = AdapterLimits.maxSamplersPerShaderStage;
			Required.maxVertexAttributes = AdapterLimits.maxVertexAttributes;
			Required.maxInterStageShaderVariables = AdapterLimits.maxInterStageShaderVariables;
			Required.maxComputeWorkgroupStorageSize = AdapterLimits.maxComputeWorkgroupStorageSize;
			Required.maxComputeInvocationsPerWorkgroup = AdapterLimits.maxComputeInvocationsPerWorkgroup;
			Required.maxComputeWorkgroupSizeX = AdapterLimits.maxComputeWorkgroupSizeX;
			Required.maxComputeWorkgroupSizeY = AdapterLimits.maxComputeWorkgroupSizeY;
			Required.maxComputeWorkgroupSizeZ = AdapterLimits.maxComputeWorkgroupSizeZ;
			Required.maxBindingsPerBindGroup = AdapterLimits.maxBindingsPerBindGroup;
			// Both tiers. The mobile deferred GBuffer (scene color + GBufferA-C) costs exactly WebGPU's
			// default 32 bytes per sample and the extended GBuffer (r.Mobile.ExtendedGBuffer) 40; the desktop tier's GBuffer
			// (several targets, some 64-bit) more. Without the request a pipeline above 32 fails validation.
			Required.maxColorAttachmentBytesPerSample = AdapterLimits.maxColorAttachmentBytesPerSample;
			if (bWantSM5)
			{
				// The deferred renderer's compute passes' storage textures
				Required.maxStorageTexturesPerShaderStage = AdapterLimits.maxStorageTexturesPerShaderStage;
			}
			// (with the CSM shader branch the mobile base pass's pixel shader binds a fifth uniform buffer, its
			// loose parameters, ring-backed per draw; past the 4 dynamic offsets of a stage it took a fixed offset, so every
			// base-pass draw made a new bind group: 9-10 to 72-73 a frame, executor +1.0-1.65 ms). The limits above are the
			// adapter's own values, but for the storage buffers -WebGPUMaxStorageBuffersPerStage lowers; this one is capped at 10
			// on every device unless -WebGPUAdapterDynamicUniforms asks for the adapter's own (DynamicUniformBuffersToRequest
			// says why). The per-stage count comes from this request, not from the device granted, so a page-made device that
			// grants the adapter's whole count (TakePageDevice: it has at least this) gets this request's per-stage count too:
			// 5, 4 where the adapter offers 8 or 9, the adapter's half under the argument
			static const bool bAdapterDynamicUniforms = FParse::Param(FCommandLine::Get(), TEXT("WebGPUAdapterDynamicUniforms"));
			Required.maxDynamicUniformBuffersPerPipelineLayout = DynamicUniformBuffersToRequest(AdapterLimits.maxDynamicUniformBuffersPerPipelineLayout, bAdapterDynamicUniforms);
			GWebGPU.DynamicUniformsPerStage = int32(Required.maxDynamicUniformBuffersPerPipelineLayout / 2);
			{
				// The adapter as the engine sees it, once on the console in every configuration (LocalPrint: Shipping's page console
				// too), so a run on an unfamiliar device reports its GPU class: mobile adapters report tiers of limits (256
				// invocations, 16 sampled textures, 16 KiB workgroup storage on some), and several lack float32-filterable or BC
				struct FNamedFeature { WGPUFeatureName Feature; const TCHAR* Name; };
				static const FNamedFeature Named[] = {
					{ WGPUFeatureName_Float32Filterable, TEXT("float32-filterable") }, { WGPUFeatureName_Float32Blendable, TEXT("float32-blendable") },
					{ WGPUFeatureName_TextureCompressionBC, TEXT("bc") }, { WGPUFeatureName_TextureCompressionASTC, TEXT("astc") },
					{ WGPUFeatureName_TextureCompressionETC2, TEXT("etc2") }, { WGPUFeatureName_TextureFormatsTier1, TEXT("tier1") },
					{ WGPUFeatureName_TextureFormatsTier2, TEXT("tier2") }, { WGPUFeatureName_RG11B10UfloatRenderable, TEXT("rg11b10-renderable") },
					{ WGPUFeatureName_BGRA8UnormStorage, TEXT("bgra8-storage") }, { WGPUFeatureName_Depth32FloatStencil8, TEXT("d32s8") },
					{ WGPUFeatureName_DepthClipControl, TEXT("depth-clip") }, { WGPUFeatureName_IndirectFirstInstance, TEXT("indirect-first-instance") },
					{ WGPUFeatureName_ShaderF16, TEXT("f16") }, { WGPUFeatureName_Subgroups, TEXT("subgroups") },
					{ WGPUFeatureName_ClipDistances, TEXT("clip-distances") }, { WGPUFeatureName_DualSourceBlending, TEXT("dual-source-blending") },
					{ WGPUFeatureName_TimestampQuery, TEXT("timestamps") } };
				FString Has, Lacks;
				for (const FNamedFeature& Feature : Named)
				{
					(wgpuAdapterHasFeature(Adapter, Feature.Feature) ? Has : Lacks) += FString::Printf(TEXT(" %s"), Feature.Name);
				}
				const WGPULimits& L = AdapterLimits;
				FPlatformMisc::LocalPrint(*FString::Printf(TEXT("WEBGPU limits adapter \"%s\" (%s %s): invocations %u (%u %u %u), workgroup storage %u, per stage %u storage buffers %u sampled %u samplers %u uniform %u storage textures, inter-stage %u, vertex attributes %u, color bytes per sample %u, storage binding %llu, buffer %llu, 2D %u, dynamic uniforms %u (%d per stage used); has%s; lacks%s\n"),
					*Description, *Vendor, *Architecture, L.maxComputeInvocationsPerWorkgroup, L.maxComputeWorkgroupSizeX, L.maxComputeWorkgroupSizeY,
					L.maxComputeWorkgroupSizeZ, L.maxComputeWorkgroupStorageSize, L.maxStorageBuffersPerShaderStage, L.maxSampledTexturesPerShaderStage,
					L.maxSamplersPerShaderStage, L.maxUniformBuffersPerShaderStage, L.maxStorageTexturesPerShaderStage, L.maxInterStageShaderVariables,
					L.maxVertexAttributes, L.maxColorAttachmentBytesPerSample, (unsigned long long)L.maxStorageBufferBindingSize,
					(unsigned long long)L.maxBufferSize, L.maxTextureDimension2D, L.maxDynamicUniformBuffersPerPipelineLayout, WebGPUDynamicUniformsPerStageInUse(),
					Has.IsEmpty() ? TEXT(" none") : *Has, Lacks.IsEmpty() ? TEXT(" none") : *Lacks));
				// What the mobile tier's engine shaders use: on an adapter below one of these, those pipelines fail validation (and are
				// skipped). Named here, once, so a device's missing passes can be traced to the limit
				FString Short;
				auto Need = [&Short](uint32 Have, uint32 Want, const TCHAR* What)
				{
					if (Have != WGPU_LIMIT_U32_UNDEFINED && Have < Want)
					{
						Short += FString::Printf(TEXT(" %s %u < %u;"), What, Have, Want);
					}
				};
				// The mobile tier's compute shaders over 8 or 10 carry a gathered variant (ShaderFormatWGSL); LightGridInjectionCS binds 9
				// In Compatibility Mode or when local lights are disabled, 8 (or 4 in Compat) storage buffers suffice.
				const uint32 MinStorageBuffers = GWebGPU.bCompatibilityMode ? 4u : 8u;
				Need(L.maxStorageBuffersPerShaderStage, MinStorageBuffers, TEXT("storage buffers (mobile forward)"));
				Need(L.maxSampledTexturesPerShaderStage, GWebGPU.bCompatibilityMode ? 16u : 20u, TEXT("sampled textures (mobile base pass)"));
				Need(L.maxComputeWorkgroupStorageSize, GWebGPU.bCompatibilityMode ? 16384u : 32768u, TEXT("workgroup storage (Histogram_MainCS)"));
				Need(L.maxComputeInvocationsPerWorkgroup, GWebGPU.bCompatibilityMode ? 256u : 512u, TEXT("invocations (ClearCS, BitonicSort)"));
				Need(L.maxInterStageShaderVariables, 12, TEXT("inter-stage variables"));
				Need(L.maxVertexAttributes, 11, TEXT("vertex attributes"));
				if (!Short.IsEmpty())
				{
					FPlatformMisc::LocalPrint(*FString::Printf(TEXT("WEBGPU limits short of the mobile tier:%s\n"), *Short));
				}
			}

			WGPUDeviceDescriptor DeviceDesc = WGPU_DEVICE_DESCRIPTOR_INIT;
			DeviceDesc.label = WebGPUString("UnrealEngine");
			DeviceDesc.requiredFeatureCount = Features.Num();
			DeviceDesc.requiredFeatures = Features.GetData();
			DeviceDesc.requiredLimits = &Required;
#if WITH_WEBGPU_DAWN_NATIVE
			// Use_dxc for the device too (the adapter's toggles above decide which features it offers)
			static const char* const SM5DeviceToggles[] = { "use_dxc" };
			WGPUDawnTogglesDescriptor DeviceToggles = WGPU_DAWN_TOGGLES_DESCRIPTOR_INIT;
			if (bWantSM5)
			{
				DeviceToggles.enabledToggleCount = UE_ARRAY_COUNT(SM5DeviceToggles);
				DeviceToggles.enabledToggles = SM5DeviceToggles;
				DeviceDesc.nextInChain = &DeviceToggles.chain;
			}
#endif
			DeviceDesc.uncapturedErrorCallbackInfo.callback = [](WGPUDevice const*, WGPUErrorType Type, WGPUStringView Message, void*, void*)
			{
				// Native Dawn (WITH_WEBGPU_DAWN_NATIVE) is this RHI's debug configuration, with no page and no card: an out-of-memory
				// error there keeps the behaviour from before the web stop (the line below is logged and the run goes on). A native
				// stop needs its own run with an injected native error, and is a follow-up
#if PLATFORM_WASM
				if (Type == WGPUErrorType_OutOfMemory)
				{
					// Out of memory: the platform's out-of-memory stop, before any log line or lock (this runs on the browser main
					// thread, which must not wait). First the harness's line, which every uncaptured error prints on both devices
					// before any stop (the page's device listener prints it the same way): counted, from a stack buffer, straight
					// to the console, so the page never classifies the browser's own text. Then one detail line, also from a stack
					// buffer: the browser's text lowercased and marked, so it cannot open the page's out-of-memory card itself; the
					// stop's own line does. Once: a later out-of-memory event (the bindings call in again after the page stopped)
					// prints its harness line and does nothing else
					const size_t Length = (Message.data && Message.length != WGPU_STRLEN) ? Message.length : (Message.data ? strlen(Message.data) : 0);
					char Harness[320];
					int32 HarnessAt = snprintf(Harness, sizeof(Harness), "WEBGPU ERROR %d type %d: ", GWebGPUErrorCount.fetch_add(1) + 1, int32(Type));
					for (size_t Index = 0; Index < Length && HarnessAt < int32(sizeof(Harness)) - 1; ++Index)
					{
						const char C = Message.data[Index];
						Harness[HarnessAt++] = C == '\n' ? ' ' : C;
					}
					Harness[HarnessAt] = '\0';
					emscripten_console_error(Harness);
					static std::atomic<bool> bStopped{false};
					if (bStopped.exchange(true))
					{
						return;
					}
					char Line[320];
					int32 At = snprintf(Line, sizeof(Line), "WebGPU: the graphics device (the engine's) reported out of memory: ");
					for (size_t Index = 0; Index < Length && At < int32(sizeof(Line)) - 32; ++Index)
					{
						const char C = Message.data[Index];
						Line[At++] = C == '\n' ? ' ' : (C >= 'A' && C <= 'Z') ? char(C - 'A' + 'a') : C;
					}
					snprintf(Line + At, sizeof(Line) - At, " [browser text lowercased]");
					emscripten_err(Line);
					WebGPUCallPageOutOfMemoryHookForEngineDevice();
					WebGPUUncapturedOutOfMemory();
				}
#endif
				const int32 Count = GWebGPUErrorCount.fetch_add(1) + 1;
				const FString Text = WebGPUToString(Message);
				// One console line per error for the harness
				FPlatformMisc::LocalPrint(*FString::Printf(TEXT("WEBGPU ERROR %d type %d: %s"), Count, int32(Type), *Text.Replace(TEXT("\n"), TEXT(" "))));
				UE_LOGF(LogWebGPU, Error, "WebGPU error %d (type %d): %ls%ls%ls", Count, int32(Type), *Text, GWebGPUErrorContext ? TEXT(" [creating ") : TEXT(""),
					GWebGPUErrorContext ? GWebGPUErrorContext : TEXT(""));
			};
			DeviceDesc.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
			DeviceDesc.deviceLostCallbackInfo.callback = [](WGPUDevice const*, WGPUDeviceLostReason Reason, WGPUStringView Message, void*, void*)
			{
				if (Reason != WGPUDeviceLostReason_Destroyed && Reason != WGPUDeviceLostReason_CallbackCancelled)
				{
#if PLATFORM_WASM
					// A page that recovers from a lost device (wasm-play.js: a reload, on the mobile renderer after a desktop start)
					// takes it before the line below, which the page otherwise reads as the end of the game
					const FString Text = WebGPUToString(Message);
					if (WebGPUCallPageDeviceLost(int32(Reason), FTCHARToUTF8(*Text).Get()))
					{
						FPlatformMisc::LocalPrint(*FString::Printf(TEXT("WEBGPU ERROR device lost (%d): %s; the page handles it"), int32(Reason), *Text));
						UE_LOGF(LogWebGPU, Error, "WebGPU device lost (%d): %ls; the page handles it", int32(Reason), *Text);
						return;
					}
#endif
					// (a device the browser never gave, FailedCreation, is no GPU crash)
					if (Reason != WGPUDeviceLostReason_FailedCreation)
					{
						GIsGPUCrashed = true;
					}
					FPlatformMisc::LocalPrint(*FString::Printf(TEXT("WEBGPU ERROR device lost (%d): %s"), int32(Reason), *WebGPUToString(Message)));
					UE_LOGF(LogWebGPU, Fatal, "WebGPU device lost (%d): %ls", int32(Reason), *WebGPUToString(Message));
				}
			};

			WGPURequestDeviceCallbackInfo DeviceCallback = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
			DeviceCallback.mode = WGPUCallbackMode_AllowSpontaneous;
			DeviceCallback.userdata1 = &Request;
			DeviceCallback.callback = [](WGPURequestDeviceStatus Status, WGPUDevice Device, WGPUStringView Message, void* User1, void*)
			{
				FWebGPURequestState& Inner = *static_cast<FWebGPURequestState*>(User1);
				WebGPURequestEnter(1);
				if (Status == WGPURequestDeviceStatus_Success && Device)
				{
					GWebGPU.Device = Device;
					GWebGPU.Queue = wgpuDeviceGetQueue(Device);
					wgpuDeviceGetLimits(Device, &GWebGPU.Limits);
					Inner.bOk = true;
				}
				else
				{
					Inner.Message = FString::Printf(TEXT("WebGPU device request failed: %s"), *WebGPUToString(Message));
				}
				Inner.Done->Trigger();
				WebGPURequestEnter(-1);
			};
#if PLATFORM_WASM
			// The device the page made during the download, unless TakePageDevice declines it (its doc says when)
			if (WGPUDevice PageDevice = TakePageDevice(Features, Required))
			{
				GWebGPU.Device = PageDevice;
				GWebGPU.Queue = wgpuDeviceGetQueue(PageDevice);
				wgpuDeviceGetLimits(PageDevice, &GWebGPU.Limits);
				Request.bOk = true;
				Request.Done->Trigger();
				WebGPURequestEnter(-1);
				return;
			}
#endif
			wgpuAdapterRequestDevice(Adapter, &DeviceDesc, DeviceCallback);
			WebGPURequestEnter(-1);
		};
		wgpuInstanceRequestAdapter(GWebGPUExecutor.Instance, &Options, AdapterCallback);
		WebGPURequestEnter(-1);
	});
#if PLATFORM_WASM
	// A request that threw on the main thread has no answer coming (WebGPUWatchRequest), and one the browser never answers would
	// wait for good: either stops the start with its reason, which the page's error card shows (the fatal error aborts). Its
	// event is not returned to the pool, as a late answer may still trigger it
	const double Deadline = FPlatformTime::Seconds() + 60.0;
	while (!State.Done->Wait(50))
	{
		if (FPlatformAtomics::AtomicRead(&GWebGPURequestThrew) != 0)
		{
			UE_LOGF(LogWebGPU, Fatal, "The graphics adapter request failed in the browser: %s", GWebGPURequestThrowReason);
			return;
		}
		if (FPlatformTime::Seconds() > Deadline)
		{
			UE_LOGF(LogWebGPU, Fatal, "The browser did not answer the graphics adapter request within 60 seconds");
			return;
		}
	}
	GWebGPUExecutor.Enqueue([]() { WebGPUUnwatchRequest(); });
#else
	State.Done->Wait();
#endif
	GWebGPUExecutor.EndAsync();
	FPlatformProcess::ReturnSynchEventToPool(State.Done);
	if (!State.bOk)
	{
		UE_LOGF(LogWebGPU, Fatal, "%ls", *State.Message);
		return;
	}
#endif // !(PLATFORM_WASM && UE_WASM_NO_PTHREAD)

	// Shader platform: looked up by name, so this module needs no generated enum header
	EShaderPlatform ShaderPlatform = FDataDrivenShaderPlatformInfo::GetShaderPlatformFromName(FName(TEXT("SP_WEBGPU_ES3_1")));
	if (ShaderPlatform == SP_NumPlatforms)
	{
		UE_LOGF(LogWebGPU, Fatal, "The WEBGPU_ES3_1 shader platform is not registered (check Engine/Platforms/Wasm/Config/DataDrivenPlatformInfo.ini)");
	}
	GMaxRHIFeatureLevel = ERHIFeatureLevel::ES3_1;
	GMaxRHIShaderPlatform = ShaderPlatform;
	for (int32 Level = 0; Level < ERHIFeatureLevel::Num; ++Level)
	{
		GShaderPlatformForFeatureLevel[Level] = SP_NumPlatforms;
	}
	GShaderPlatformForFeatureLevel[ERHIFeatureLevel::ES3_1] = ShaderPlatform;

	// Why the running tier runs, for the tier line below
	FString TierReason;
	// The desktop tier, when asked for (WebGPUWantsDesktopTier) and the device has it; otherwise the mobile tier as before. In a
	// Linux browser only with -WebGPUSM5 itself, not from the project setting alone: Chrome on Linux (NVIDIA L4, Vulkan) spent
	// about 1.3 ms of its GPU process on each indirect compute dispatch, which halved the desktop tier's frame rate in Lyra, against
	// about 9 us on Windows. The page never passes -WebGPUSM5 there by itself (wasm-compat.js), so there it comes from a test run
	// that asks for the tier (the link's ?args= in Development, or a harness). -WebGPUNoSM5 withdraws the ask there: the page
	// passes it with every mobile pick (a texture set without the desktop tier, a tab after its GPU fallback, a GPU short of
	// the tier), and -WebGPUSM5 wins over it elsewhere (WebGPUWantsDesktopTier), so the link's switch would override that pick
	const bool bLinuxBrowser = WebGPUIsLinuxBrowser() != 0;
	const bool bAskedDesktopOnLinux = bLinuxBrowser
		&& FParse::Param(FCommandLine::Get(), TEXT("WebGPUSM5"))
		&& !FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoSM5"));
	if (WebGPUWantsDesktopTier() && bLinuxBrowser && !bAskedDesktopOnLinux)
	{
		UE_LOGF(LogWebGPU, Warning, "The desktop tier runs in a Linux browser only with -WebGPUSM5 (and no -WebGPUNoSM5), so the mobile tier (SP_WEBGPU_ES3_1) runs");
		TierReason = TEXT("no desktop tier in a Linux browser without -WebGPUSM5 alone");
	}
	else if (WebGPUWantsDesktopTier())
	{
		if (bAskedDesktopOnLinux)
		{
			UE_LOGF(LogWebGPU, Warning, "-WebGPUSM5 in a Linux browser: the desktop tier may run here (each indirect dispatch costs the browser's GPU process about 1.3 ms here)");
		}
		const EShaderPlatform SM5Platform = FDataDrivenShaderPlatformInfo::GetShaderPlatformFromName(FName(TEXT("SP_WEBGPU_SM5")));
		FString Missing;
		if (SM5Platform == SP_NumPlatforms) { Missing += TEXT(" SP_WEBGPU_SM5 not registered;"); }
		// A cooked build has the SM5 global shaders only when it was cooked with the desktop tier;
		// without them the engine would stop at start (no global shader map), so the mobile tier runs
		if (FPlatformProperties::RequiresCookedData() && !IFileManager::Get().FileExists(*(FPaths::EngineDir() / TEXT("GlobalShaderCache-SP_WEBGPU_SM5.bin"))))
		{
			Missing += TEXT(" no SP_WEBGPU_SM5 global shaders in this cooked build;");
		}
		// PF_FloatRGB is rg11b10ufloat on SM5 (scene colour, sky LUT, Lumen), renderable only
		// with this feature
		if (!GWebGPU.bRG11B10Renderable) { Missing += TEXT(" rg11b10ufloat-renderable;"); }
		// Lumen's radiosity, the translucency volume injection and velocity resolve read and write
		// rgba32float/rgba16float storage textures, which WebGPU allows only with texture-formats-tier2
		if (!GWebGPU.bTier2Formats) { Missing += TEXT(" texture-formats-tier2;"); }
		// Subgroups are optional: SP_WEBGPU_SM5's wave operations are RuntimeDependent, so without them the renderer takes its
		// permutations without wave ops (native Dawn built without DXC has none on D3D12; Chrome has them)
		if (!GWebGPU.bClipDistances) { Missing += TEXT(" clip-distances;"); }
		// Chrome's desktop adapters report 16 storage buffers and 8 storage textures per stage; the SM5 sweep's tier-1 shaders need them
		if (GWebGPU.Limits.maxStorageBuffersPerShaderStage < 16) { Missing += FString::Printf(TEXT(" maxStorageBuffersPerShaderStage %u < 16;"), GWebGPU.Limits.maxStorageBuffersPerShaderStage); }
		if (GWebGPU.Limits.maxStorageTexturesPerShaderStage < 8) { Missing += FString::Printf(TEXT(" maxStorageTexturesPerShaderStage %u < 8;"), GWebGPU.Limits.maxStorageTexturesPerShaderStage); }
		if (GWebGPU.Limits.maxColorAttachmentBytesPerSample < 64) { Missing += FString::Printf(TEXT(" maxColorAttachmentBytesPerSample %u < 64;"), GWebGPU.Limits.maxColorAttachmentBytesPerSample); }
		// -WebGPUSM5ForceFallback (a test switch): the path a device short of the desktop tier takes (the mobile tier after a desktop
		// pick), on a device that has everything; it only adds to Missing
		if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUSM5ForceFallback"))) { Missing += TEXT(" -WebGPUSM5ForceFallback;"); }
		if (Missing.IsEmpty())
		{
			GWebGPU.bSM5 = true;
			// The tier's own settings, the [WebGPU.SM5] section of the engine ini (the game's Config/Wasm/WasmEngine.ini):
			// what SP_WEBGPU_SM5 needs to run (no Nanite, no virtual shadow maps, software Lumen within WebGPU's bindings) at
			// device-profile priority, so -WebGPUSM5 alone runs the tier; -dpcvars and the command line still override
			{
				// The command line wins: -dpcvars (DPCVars=, DPCVar=, ForceDPCVars=) is applied at device-profile init, before the
				// RHI, at the same priority, so a cvar it names keeps its value (a test arm's -dpcvars=r.AntiAliasingMethod=4 would
				// otherwise be overridden by this section)
				TSet<FString> FromCommandLine;
				for (const TCHAR* Tag : { TEXT("DPCVars="), TEXT("DPCVar="), TEXT("ForceDPCVars=") })
				{
					FString List;
					if (FParse::Value(FCommandLine::Get(), Tag, List, false))
					{
						TArray<FString> Pairs;
						List.ParseIntoArray(Pairs, TEXT(","));
						for (const FString& Pair : Pairs)
						{
							FString Name, Value;
							FromCommandLine.Add((Pair.Split(TEXT("="), &Name, &Value) ? Name : Pair).TrimStartAndEnd());
						}
					}
				}
				TArray<FString> Lines;
				if (GConfig && GConfig->GetSection(TEXT("WebGPU.SM5"), Lines, GEngineIni))
				{
					for (const FString& Line : Lines)
					{
						FString Name, Value;
						if (!Line.Split(TEXT("="), &Name, &Value))
						{
							continue;
						}
						Name.TrimStartAndEndInline();
						if (FromCommandLine.Contains(Name))
						{
							UE_LOGF(LogWebGPU, Display, "[WebGPU.SM5] %ls: kept the command line's value", *Name);
							continue;
						}
						UE::ConfigUtilities::OnSetCVarFromIniEntry(*GEngineIni, *Name, *Value.TrimStartAndEnd(), ECVF_SetByDeviceProfile);
					}
				}
			}
			GMaxRHIFeatureLevel = ERHIFeatureLevel::SM5;
			GMaxRHIShaderPlatform = SM5Platform;
			GShaderPlatformForFeatureLevel[ERHIFeatureLevel::SM5] = SM5Platform;
			GRHISupportsWaveOperations = GWebGPU.bSubgroups;
			if (GWebGPU.bSubgroups)
			{
				GRHIMinimumWaveSize = FMath::Max<uint32>(GWebGPU.SubgroupMinSize, 4);
				GRHIMaximumWaveSize = FMath::Max<uint32>(GWebGPU.SubgroupMaxSize, GRHIMinimumWaveSize);
			}
			UE_LOGF(LogWebGPU, Display, "-WebGPUSM5: the desktop tier (SP_WEBGPU_SM5) runs; wave operations %ls",
				GWebGPU.bSubgroups ? *FString::Printf(TEXT("on (%d-%d lanes)"), GRHIMinimumWaveSize, GRHIMaximumWaveSize) : TEXT("off (no subgroups)"));
		}
		else
		{
			UE_LOGF(LogWebGPU, Warning, "-WebGPUSM5: the device lacks%ls so the mobile tier (SP_WEBGPU_ES3_1) runs", *Missing);
			TierReason = TEXT("the device lacks") + Missing.LeftChop(1);
		}
	}

	// The mobile deferred tier, when wanted (WebGPUMobileDeferredAsk, WebGPUProjectTargetsMobileDeferredTier), the desktop tier
	// does not run, and the device and the build have what it needs; otherwise the forward tier. Set here, before
	// RenderUtilsInit caches the shading path from GMaxRHIShaderPlatform (FReadOnlyCVARCache::Initialize). WebGPU has no
	// framebuffer fetch, so the mobile renderer shades in several passes (FMobileSceneRenderer::RequiresMultiPass): the base
	// pass writes the GBuffer as render targets and the lighting passes read it as textures, with the scene depth read-only
	// and the stencil tested. It needs no feature or limit request beyond the forward tier's
	const EWebGPUDeferredAsk DeferredAsk = WebGPUMobileDeferredAsk();
	if (DeferredAsk == EWebGPUDeferredAsk::Both)
	{
		UE_LOGF(LogWebGPU, Warning, "WebGPU: both -WebGPUMobileDeferred and -WebGPUNoMobileDeferred were given; -WebGPUNoMobileDeferred wins (the forward tier)");
	}
	const bool bWantDeferred = DeferredAsk == EWebGPUDeferredAsk::Deferred
		|| (DeferredAsk == EWebGPUDeferredAsk::ProjectDefault && WebGPUProjectTargetsMobileDeferredTier());
	if (!GWebGPU.bSM5 && bWantDeferred)
	{
		const EShaderPlatform DeferredPlatform = FDataDrivenShaderPlatformInfo::GetShaderPlatformFromName(FName(TEXT("SP_WEBGPU_ES3_1_DEFERRED")));
		FString MissingBuild, MissingDevice;
		// Its DataDrivenPlatformInfo section also gives it the deferred shading path (the read-only cvar cache reads that for
		// GMaxRHIShaderPlatform), so a registered platform is one the renderer runs deferred
		if (DeferredPlatform == SP_NumPlatforms)
		{
			MissingBuild += TEXT(" SP_WEBGPU_ES3_1_DEFERRED (not registered),");
		}
		// The renderer shades deferred only in HDR (IsMobileDeferredShadingEnabled): with r.MobileHDR=0 it would run its forward path
		// on the deferred platform's shaders. Read from the cvar, as the read-only cvar cache is filled after the RHI starts
		{
			const IConsoleVariable* MobileHDR = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MobileHDR"));
			if (MobileHDR && MobileHDR->GetInt() == 0)
			{
				MissingBuild += TEXT(" mobile HDR (r.MobileHDR=0),");
			}
		}
		// A cooked build has the deferred tier's global shaders only when it was cooked with that tier; without them the engine
		// would stop at start (no global shader map). They are loose or in a mounted container, or in the deferred tier's own
		// container, which is mounted once the device checks below pass (WebGPUMountTierShaders)
		if (FPlatformProperties::RequiresCookedData() && !IFileManager::Get().FileExists(*(FPaths::EngineDir() / TEXT("GlobalShaderCache-SP_WEBGPU_ES3_1_DEFERRED.bin")))
#if PLATFORM_WASM
			&& WebGPUTierContainers(TEXT("deferred")).IsEmpty()
#endif
			)
		{
			MissingBuild += TEXT(" GlobalShaderCache-SP_WEBGPU_ES3_1_DEFERRED.bin (not cooked with the deferred tier),");
		}
		// The base pass's render targets: scene color and GBufferA-C, plus GBufferD with r.Mobile.ExtendedGBuffer (no SceneDepthAux
		// without framebuffer fetch). Each format the mobile GBuffer can take (rgba16float or rg11b10ufloat scene color,
		// rgb10a2unorm, rgba8unorm(-srgb) or rgba16float GBuffers) costs 8 bytes per sample in WebGPU's render target byte-cost
		// table: 32 is WebGPU's default limit, 40 needs an adapter above it (the device request asks for the adapter's value)
		{
			const IConsoleVariable* ExtendedGBuffer = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Mobile.ExtendedGBuffer"));
			const uint32 Targets = (ExtendedGBuffer && ExtendedGBuffer->GetInt() != 0) ? 5u : 4u;
			if (GWebGPU.Limits.maxColorAttachments < Targets)
			{
				MissingDevice += FString::Printf(TEXT(" maxColorAttachments %u < %u,"), GWebGPU.Limits.maxColorAttachments, Targets);
			}
			if (GWebGPU.Limits.maxColorAttachmentBytesPerSample < Targets * 8u)
			{
				MissingDevice += FString::Printf(TEXT(" maxColorAttachmentBytesPerSample %u < %u,"), GWebGPU.Limits.maxColorAttachmentBytesPerSample, Targets * 8u);
			}
		}
		// No check for per-aspect texture usage: where the implementation tracks usage for the whole texture (GWebGPU.bPerAspectUsage
		// false), a pass that writes the stencil and samples the depth, as the deferred lighting and decal passes do, samples a
		// copy of the depth aspect (WebGPUDepthAspectCopy.cpp), as on the forward tier
		// -WebGPUMobileDeferredForceFallback (a test switch): the path a device short of the deferred tier takes, on one that has
		// everything; it only adds to what is missing
		if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUMobileDeferredForceFallback")))
		{
			MissingDevice += TEXT(" -WebGPUMobileDeferredForceFallback,");
		}
#if PLATFORM_WASM
		// The deferred tier's own container, mounted only for a start that runs it; its global shader map must then be readable
		if (MissingBuild.IsEmpty() && MissingDevice.IsEmpty() && !WebGPUMountTierShaders(TEXT("deferred"), TEXT("SP_WEBGPU_ES3_1_DEFERRED")))
		{
			MissingBuild += TEXT(" GlobalShaderCache-SP_WEBGPU_ES3_1_DEFERRED.bin (not readable after mounting Content/TierPaks/deferred),");
		}
#endif
		if (MissingBuild.IsEmpty() && MissingDevice.IsEmpty())
		{
			GWebGPU.bMobileDeferred = true;
			GMaxRHIShaderPlatform = DeferredPlatform;
			GShaderPlatformForFeatureLevel[ERHIFeatureLevel::ES3_1] = DeferredPlatform;
			TierReason = DeferredAsk == EWebGPUDeferredAsk::Deferred ? TEXT("-WebGPUMobileDeferred") : TEXT("project setting bTargetMobileDeferredTier");
		}
		else
		{
			TierReason.Reset();
			if (!MissingBuild.IsEmpty())
			{
				TierReason += TEXT("the build lacks") + MissingBuild.LeftChop(1);
			}
			if (!MissingDevice.IsEmpty())
			{
				TierReason += (TierReason.IsEmpty() ? TEXT("") : TEXT(", and ")) + FString(TEXT("the device lacks")) + MissingDevice.LeftChop(1);
			}
			UE_LOGF(LogWebGPU, Warning, "WebGPU mobile deferred: %ls, so the forward tier (SP_WEBGPU_ES3_1) runs", *TierReason);
		}
	}
	else if (!GWebGPU.bSM5 && TierReason.IsEmpty())
	{
		TierReason = DeferredAsk == EWebGPUDeferredAsk::Both ? TEXT("both deferred switches given; -WebGPUNoMobileDeferred wins")
			: DeferredAsk == EWebGPUDeferredAsk::Forward ? TEXT("-WebGPUNoMobileDeferred")
			: TEXT("the project does not target the mobile deferred tier");
	}
	// The running tier, once, after the pick and any fallback; the run harness parses this line
	{
		const bool bAskedDesktop = FParse::Param(FCommandLine::Get(), TEXT("WebGPUSM5"));
		const TCHAR* Asked = bAskedDesktop ? TEXT("desktop")
			: DeferredAsk == EWebGPUDeferredAsk::Deferred ? TEXT("deferred")
			: (DeferredAsk == EWebGPUDeferredAsk::Forward || DeferredAsk == EWebGPUDeferredAsk::Both) ? TEXT("forward")
			: TEXT("project default");
		if (GWebGPU.bSM5)
		{
			TierReason = bAskedDesktop ? TEXT("-WebGPUSM5") : TEXT("project setting bTargetDesktopTier");
		}
		const TCHAR* Tier = GWebGPU.bSM5 ? TEXT("desktop") : GWebGPU.bMobileDeferred ? TEXT("deferred") : TEXT("forward");
		// The mobile shading path the renderer runs on GMaxRHIShaderPlatform, which the tier does not always name: the forward
		// shader platform runs deferred with r.Mobile.ShadingPath=1. Decided as IsMobileDeferredShadingEnabled decides it (the
		// shader platform's DataDrivenPlatformInfo MobileShadingPath, else r.Mobile.ShadingPath; deferred only with r.MobileHDR=1),
		// from those inputs, as the read-only cvar cache it reads is filled after the RHI starts. The desktop tier has none
		const TCHAR* ShadingPath = TEXT("n/a");
		if (!GWebGPU.bSM5)
		{
			const EShaderPlatformMobileShadingPath FixedPath = FDataDrivenShaderPlatformInfo::IsValid(GMaxRHIShaderPlatform)
				? FDataDrivenShaderPlatformInfo::GetMobileShadingPath(GMaxRHIShaderPlatform)
				: EShaderPlatformMobileShadingPath::ProjectSetting;
			bool bDeferredPath = FixedPath == EShaderPlatformMobileShadingPath::Deferred;
			if (FixedPath == EShaderPlatformMobileShadingPath::ProjectSetting)
			{
				const IConsoleVariable* MobileShadingPath = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Mobile.ShadingPath"));
				bDeferredPath = MobileShadingPath && MobileShadingPath->GetInt() != 0;
			}
			const IConsoleVariable* MobileHDR = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MobileHDR"));
			bDeferredPath = bDeferredPath && MobileHDR && MobileHDR->GetInt() == 1;
			ShadingPath = bDeferredPath ? TEXT("deferred") : TEXT("forward");
		}
		const FString TierLine = FString::Printf(TEXT("WebGPU tier: %s (shader platform %s; asked %s; %s; mobile shading path %s)"), Tier, *LexToString(GMaxRHIShaderPlatform), Asked, *TierReason, ShadingPath);
		// Testers read this line on the browser's console (PrintConsoleLine, WebGPURenderBundles.h, says where it appears)
		UE::WebGPU::PrintConsoleLine(TierLine);
#if PLATFORM_WASM
		// the page's event, on the browser main thread (the RHI starts on the game thread)
		static int32 GTierForPage = 0;
		GTierForPage = GWebGPU.bSM5 ? 2 : GWebGPU.bMobileDeferred ? 1 : 0;
#if UE_WASM_NO_PTHREAD
		WebGPUTellPageTier(GTierForPage);
#else
		emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Tier) { WebGPUTellPageTier(*static_cast<int32*>(Tier)); }, &GTierForPage);
#endif
#endif
	}
#if PLATFORM_WASM
	// The forward tier's shader container, now that the tier and its fallbacks are final (the deferred tier's was mounted with its
	// pick above); the desktop tier's files are loose (StageTierLoose) and it reads no mobile tier's shaders
	if (!GWebGPU.bSM5 && !GWebGPU.bMobileDeferred && !WebGPUMountTierShaders(TEXT("forward"), TEXT("SP_WEBGPU_ES3_1")))
	{
		UE_LOGF(LogWebGPU, Error, "WebGPU: the forward tier's container (Content/TierPaks/forward/Paks) did not mount or holds no readable global shader map (GlobalShaderCache-SP_WEBGPU_ES3_1.bin)");
	}
#endif
	ShaderPlatform = GMaxRHIShaderPlatform;
	UE_LOGF(LogWebGPU, Display, "WebGPU RHI on %ls (vendor %ls 0x%04x, backend %d); shader platform %ls (%ls), mobile %d; float32-filterable %d, unorm16 %d",
		*GWebGPU.AdapterName, RHIVendorIdToString(RHIConvertToGpuVendorId(GWebGPU.VendorId)), GWebGPU.VendorId, int32(GWebGPU.Backend), *LexToString(ShaderPlatform),
		*LegacyShaderPlatformToShaderFormat(ShaderPlatform).ToString(), IsMobilePlatform(ShaderPlatform) ? 1 : 0,
		GWebGPU.bFloat32Filterable ? 1 : 0, GWebGPU.bUnorm16Formats ? 1 : 0);
	// The limits the device was granted (SM5's TSR and deferred passes need more than the defaults; Chrome's top tier caps them)
	UE_LOGF(LogWebGPU, Display, "WebGPU device limits: per stage %u sampled, %u samplers, %u storage buffers, %u storage textures, %u uniform buffers; %u bind groups, %u bindings per group; %u color attachments, %u bytes per sample; workgroup storage %u, invocations %u; storage binding %llu",
		GWebGPU.Limits.maxSampledTexturesPerShaderStage, GWebGPU.Limits.maxSamplersPerShaderStage, GWebGPU.Limits.maxStorageBuffersPerShaderStage,
		GWebGPU.Limits.maxStorageTexturesPerShaderStage, GWebGPU.Limits.maxUniformBuffersPerShaderStage, GWebGPU.Limits.maxBindGroups,
		GWebGPU.Limits.maxBindingsPerBindGroup, GWebGPU.Limits.maxColorAttachments, GWebGPU.Limits.maxColorAttachmentBytesPerSample,
		GWebGPU.Limits.maxComputeWorkgroupStorageSize, GWebGPU.Limits.maxComputeInvocationsPerWorkgroup,
		(unsigned long long)GWebGPU.Limits.maxStorageBufferBindingSize);
	// After the tier and its [WebGPU.SM5] settings: a pool size set there wins too
	WebGPUChooseTexturePool();

#if PLATFORM_WASM
	// WebKit 27's Metal translation of atomicCompareExchangeWeak does not compile ("field may not be qualified with an
	// address space"), so the virtual texture feedback hash table's pipeline fails on every tier, and on the deferred tier the
	// page then restarts in forward. The feedback goes to the CPU uncompacted instead. A WebKit browser whose version the user
	// agent does not name (WebKitMajor 0: no Version/ token and no unfrozen OS version, such as other browsers on iOS 26 and
	// later and app web views) is treated as 27. A device profile or -dpcvars wins.
	// (Here on the game thread: a console variable cannot be set from the adapter's callback)
	{
		// The RHI's WebKit detector (GWebGPU.WebKitMajor: -1 not WebKit, 0 no version named), in this block's terms (0 not
		// WebKit, -1 no version named)
		const int32 WebKitVersion = GWebGPU.WebKitMajor < 0 ? 0 : (GWebGPU.WebKitMajor == 0 ? -1 : GWebGPU.WebKitMajor);
		IConsoleVariable* CVarFeedbackCompaction = IConsoleManager::Get().FindConsoleVariable(TEXT("r.VT.FeedbackCompaction"));
		if ((WebKitVersion >= 27 || WebKitVersion < 0) && CVarFeedbackCompaction && IsInGameThread()
			&& (uint32(CVarFeedbackCompaction->GetFlags()) & ECVF_SetByMask) < uint32(ECVF_SetByDeviceProfile))
		{
			CVarFeedbackCompaction->Set(0, ECVF_SetByDeviceProfile);
			UE_LOGF(LogWebGPU, Display, "WebGPU: virtual texture feedback is read back uncompacted (r.VT.FeedbackCompaction 0, WebKit %d)", WebKitVersion);
		}
	}
#endif

	// -nothreading (the iOS page's default): the PSO cache's asynchronous consolidation is a task meant to run beside the
	// rendering thread; with no task workers it ran while a pipeline lookup was still in progress, and a Development build
	// stopped at its thread-safety check ("Consolidate was hit while Get/SetPSO was running", at the first
	// frame). Consolidating synchronously at the frame's end is what the setting's 0 does. A value set higher (ini, command
	// line, console) is left alone.
	if (!FPlatformProcess::SupportsMultithreading())
	{
		if (IConsoleVariable* CVarAsyncConsolidation = IConsoleManager::Get().FindConsoleVariable(TEXT("r.pso.EnableAsyncCacheConsolidation")))
		{
			if ((uint32(CVarAsyncConsolidation->GetFlags()) & ECVF_SetByMask) <= uint32(ECVF_SetByDeviceProfile))
			{
				CVarAsyncConsolidation->Set(0, ECVF_SetByDeviceProfile);
				UE_LOGF(LogWebGPU, Display, "WebGPU: no threading, so the PSO cache consolidates at the frame's end (r.pso.EnableAsyncCacheConsolidation=0)");
			}
		}
	}

	// Capabilities
	GRHIAdapterName = GWebGPU.AdapterName;
	GRHIVendorId = GWebGPU.VendorId;
	GRHISupportsRHIThread = false;
	// Asks UE to keep deferred deletes a few frames longer, as for an RHI thread. In 5.8 it does not delay FRHIResource
	// deletes: the executor's own references keep objects alive (DeferRelease, WebGPUCommands.cpp), and that, not this,
	// fixed the OldPacked & DeletingBit aborts
	GRHINeedsExtraDeletionLatency = true;
	GRHISupportsParallelRHIExecute = false;
	GRHISupportsMultithreadedResources = true;
	// Streaming creates textures on task threads (RHIAsyncCreateTexture2D): the create and its mips go on the executor's
	// queue, so a stream-in needs one render-thread step (copy the resident mips, swap the texture) instead of three.
	// -WebGPUAsyncTextureCreation=0 keeps the reallocate paths, for A/B runs
	{
		int32 AsyncTextureCreation = 1;
		FParse::Value(FCommandLine::Get(), TEXT("WebGPUAsyncTextureCreation="), AsyncTextureCreation);
		GRHISupportsAsyncTextureCreation = AsyncTextureCreation != 0;
	}
	GRHISupportsFirstInstance = true;
	GRHISupportsDynamicResolution = true;
	// The GPU frame time the RHI reports (UE::WebGPU::LastGPUFrameMs, given to the GPU profiler at RHIEndFrame) is the time
	// covered by the frame's usable passes (a begin other than 0 and an end after it): busy time, with the gaps between
	// passes left out and time that overlapping passes share counted once, as the dynamic resolution heuristic expects
	GRHISupportsFrameCyclesBubblesRemoval = true;
	GSupportsShaderFramebufferFetch = false;
	GSupportsDepthBoundsTest = false;
	// RQT_AbsoluteTime on timestamp query sets (WebGPUQueries.cpp) on the desktop tier. Without the device's timestamp-query
	// feature those queries return CPU time. The mobile tiers do not report them: the flag's engine user that draws
	// (RendererGPUBenchmark, Scalability's benchmark) runs its shaders only when the flag is set, and those are compiled for SM5
	// feature levels only, which the mobile tiers' shader platforms have not. The flag does not time frames on this RHI: the
	// GPU frame time (stat unit's GPU Time, dynamic resolution) is the pass timing, on every tier (r.WebGPU.GPUFrameTime)
	const bool bDesktopTier = GMaxRHIFeatureLevel >= ERHIFeatureLevel::SM5;
	GSupportsTimestampRenderQueries = GDeviceHasTimestampQuery && bDesktopTier;
	UE_LOGF(LogWebGPU, Display, "WebGPU timestamp queries: %ls", GSupportsTimestampRenderQueries
		? TEXT("on (timestamp-query; browsers may quantize the values)")
		: !GDeviceHasTimestampQuery ? TEXT("off: the adapter has no timestamp-query feature, so the engine's timestamp queries return CPU time")
		: TEXT("off on the mobile tier (the GPU benchmark's shaders are SM5 only), so the engine's RQT_AbsoluteTime queries return CPU time"));
	{
		const IConsoleVariable* GPUFrameTime = IConsoleManager::Get().FindConsoleVariable(TEXT("r.WebGPU.GPUFrameTime"));
		const bool bFrameTime = GPUFrameTime && GPUFrameTime->GetInt() > 0;
		UE_LOGF(LogWebGPU, Display, "WebGPU GPU frame time: %ls", !GDeviceHasTimestampQuery
			? TEXT("none (no timestamp-query feature): stat unit's GPU Time stays blank")
			: bFrameTime ? TEXT("from pass timestamps (r.WebGPU.GPUFrameTime=1): stat unit's GPU Time")
			: TEXT("off (r.WebGPU.GPUFrameTime=0): only with -WebGPUGPUTime or dynamic resolution"));
	}
	// Raster into volume slices on the desktop tier. WebGPU has neither geometry shaders nor a vertex-shader layer output (DDPI
	// bSupportsVertexShaderLayer=false): a pass into every slice of a volume runs each draw once per depth slice instead
	// (FVolumePass, WebGPUCommands.cpp), and SP_WEBGPU_SM5 compiles the volume slice shaders for it (WriteToSliceMainVS and
	// the translucency lighting volume's injection pixel shaders). The mobile tier does not compile them.
	GSupportsVolumeTextureRendering = GMaxRHIFeatureLevel >= ERHIFeatureLevel::SM5;
	// WebGPU occlusion results are only "some samples passed or not" on some backends (Dawn D3D12: binary queries)
	GRHISupportsExactOcclusionQueries = false;
	GRHISupportsTextureStreaming = true;
	// createTexture rejects a block-compressed texture (BC, ASTC) whose size is not whole blocks, so textures start at a mip
	// that is (UTexture::GetResourcePostInitState)
	GRHIRequiresWholeBlockTextureSizes = true;
	GRHISupportsMSAADepthSampleAccess = false;
	GRHIRequiresRenderTargetForPixelShaderUAVs = true;
	GSupportsRenderTargetFormat_PF_FloatRGBA = true;
	GSupportsRenderTargetFormat_PF_G8 = true;
	GMaxTextureDimensions = GWebGPU.Limits.maxTextureDimension2D;
	GMaxTextureMipCount = FMath::Min<int32>(MAX_TEXTURE_MIP_COUNT, FPlatformMath::CeilLogTwo(GMaxTextureDimensions) + 1);
	GMaxCubeTextureDimensions = GWebGPU.Limits.maxTextureDimension2D;
	GMaxVolumeTextureDimensions = GWebGPU.Limits.maxTextureDimension3D;
	GMaxTextureArrayLayers = GWebGPU.Limits.maxTextureArrayLayers;
	GMaxComputeDispatchDimension = GWebGPU.Limits.maxComputeWorkgroupsPerDimension;
	GMaxWorkGroupInvocations = GWebGPU.Limits.maxComputeInvocationsPerWorkgroup;
	GRHIMaxDispatchThreadGroupsPerDimension.X = GWebGPU.Limits.maxComputeWorkgroupsPerDimension;
	GRHIMaxDispatchThreadGroupsPerDimension.Y = GWebGPU.Limits.maxComputeWorkgroupsPerDimension;
	GRHIMaxDispatchThreadGroupsPerDimension.Z = GWebGPU.Limits.maxComputeWorkgroupsPerDimension;
	GRHIGlobals.NeedsShaderUnbinds = false;

	WebGPUSetupPixelFormats();

	Context = new FWebGPUCommandContext();

	FRenderResource::InitPreRHIResources();
	GIsRHIInitialized = true;

	static constexpr UE::RHI::GPUProfiler::FQueue Queue(UE::RHI::GPUProfiler::FQueue::EType::Graphics, 0, 0);
	UE::RHI::GPUProfiler::InitializeQueues(MakeConstArrayView(&Queue, 1));
}

void FWebGPUDynamicRHI::PostInit()
{
}

void FWebGPUDynamicRHI::Shutdown()
{
	GRHIKeptWorkScopeHook = nullptr;
	RHIBlockUntilGPUIdle();
	GWebGPUExecutor.EnqueueAndWait([]()
	{
		UE::WebGPU::ReleaseOcclusionQueries();
		UE::WebGPU::ReleaseTimestampQueries();
		if (GWebGPU.Queue) { wgpuQueueRelease(GWebGPU.Queue); GWebGPU.Queue = nullptr; }
		if (GWebGPU.Device) { wgpuDeviceRelease(GWebGPU.Device); GWebGPU.Device = nullptr; }
		if (GWebGPU.Adapter) { wgpuAdapterRelease(GWebGPU.Adapter); GWebGPU.Adapter = nullptr; }
	});
	GWebGPUExecutor.Stop();
	delete Context;
	Context = nullptr;
	GIsRHIInitialized = false;
	GWebGPURHI = nullptr;   // RHIExit deletes this RHI next: a resource destroyed later must not reach it
}

IRHICommandContext* FWebGPUDynamicRHI::RHIGetDefaultContext()
{
	return Context;
}

FDynamicRHI::FRHIFinalizeContextsResult FWebGPUDynamicRHI::RHIFinalizeContexts(FRHIFinalizeContextsArgs&& Args)
{
	// One context, executed as recorded: finalizing submits what it recorded. The end of every translate chain, on the
	// translating thread like the render-pass boundaries: it also drops the references the executor handed back, so a
	// stream without render passes (readbacks only) does not keep them
	UE::WebGPU::ReleaseDeferred();
	if (Context)
	{
		Context->Flush();
	}
	return {};
}

void FWebGPUDynamicRHI::RHIBlockUntilGPUIdle()
{
	if (!GWebGPU.Queue)
	{
		return;
	}
	if (Context)
	{
		Context->Flush();
	}
	if (GWebGPUExecutor.IsExecutorThread())
	{
		WebGPUFlushDeferredDestroys();
		return;
	}
	FEvent* Done = FPlatformProcess::GetSynchEventFromPool(true);
	GWebGPUExecutor.BeginAsync();
	GWebGPUExecutor.Enqueue([Done]()
	{
		WGPUQueueWorkDoneCallbackInfo Callback = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
		Callback.mode = UE::WebGPU::WebGPUExecutorCallbackMode();   // runs on the executor; this waiter holds the async count
		Callback.userdata1 = Done;
		Callback.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void* User1, void*) { static_cast<FEvent*>(User1)->Trigger(); };
		wgpuQueueOnSubmittedWorkDone(GWebGPU.Queue, Callback);
	});
	{
		check(!GWebGPUExecutor.IsExecutorThread());   // the executor delivers the callback this waits for: it would deadlock
		FWebGPUScopedWait Timed(EWebGPUWait::GpuIdle);
		Done->Wait();
	}
	GWebGPUExecutor.EndAsync();
	FPlatformProcess::ReturnSynchEventToPool(Done);
}

void FWebGPUDynamicRHI::RHIEndFrame(const FRHIEndFrameArgs& Args)
{
	static constexpr UE::RHI::GPUProfiler::FQueue Queue(UE::RHI::GPUProfiler::FQueue::EType::Graphics, 0, 0);
	UE::RHI::GPUProfiler::FEventStream EventStream(Queue);
	// The GPU frame time (stat unit's GPU, dynamic resolution): the queue emits no timestamps to the profiler, so the GPU time
	// last published (LastGPUFrameMs in WebGPUQueries.h says which frames publish and when it is negative) goes in as the
	// queue's frame time, ahead of the frame boundary. Pushed into GRHIGPUFrameTimeHistory beside the profiler, it alternated
	// with the profiler's own entry for the boundary, the union of the queue's timestamps, 0 here: every other history entry
	// read 0 ms, so the dynamic resolution heuristic never saw two over-budget frames in a row and kept the maximum resolution
	const double GPUFrameMs = UE::WebGPU::LastGPUFrameMs();
	if (GPUFrameMs >= 0.0)
	{
		EventStream.Emplace<UE::RHI::GPUProfiler::FEvent::FFrameTime>(uint64(GPUFrameMs / 1000.0 / FPlatformTime::GetSecondsPerCycle64()));
	}
	EventStream.Emplace<UE::RHI::GPUProfiler::FEvent::FFrameBoundary>(ERHIPipeline::Graphics, Args, FPlatformTime::Cycles64());
	UE::RHI::GPUProfiler::ProcessEvents(MakeArrayView(&EventStream, 1));
	// The executor's frame boundary for webgpu.Stats.ExecutorMs (presents are none offscreen)
	GWebGPUExecutor.Enqueue([]() { GWebGPUWaitStats.MarkFrame(); UE::WebGPU::BundlesFrameEnd(); UE::WebGPU::UniformSlotsFrameEnd(); });
}
