// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The page bridge (WasmPageBridge.h). Events go to the page with MAIN_THREAD_ASYNC_EM_ASM: the game thread is a
// pthread Worker, and the page's listeners live on the browser's main thread. Nothing here depends on logging, so Shipping
// sends the same events.

#include "WasmPageBridge.h"
#include "Dom/JsonObject.h"
#include "HAL/IConsoleManager.h"
#include "Engine/Engine.h"
#include "Engine/LocalPlayer.h"
#include "GameFramework/GameUserSettings.h"
#include "Internationalization/Internationalization.h"
#include "Logging/StructuredLog.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Scalability.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/UObjectGlobals.h"

#if PLATFORM_WASM
#include "Engine/GameEngine.h"
#include "Framework/Application/SlateApplication.h"
#include "UnrealEngine.h"
#include "UnrealEmbedModule.h"
#include "Widgets/SWindow.h"
#endif

#include <atomic>
#include <stdio.h>

#if PLATFORM_WASM
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "RenderUtils.h"
#include "WasmSkyRecapture.h"
#include "WebGPUPipelinePrewarm.h"
#include <emscripten.h>
#include <emscripten/em_asm.h>
#include <emscripten/em_js.h>
#include <emscripten/html5.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#endif

IMPLEMENT_MODULE(FDefaultModuleImpl, WasmPage);

// window.ueExec runs any console command for any script on the page (an extension, a third-party script, a compromised host),
// so it is in Development and Debug builds only (ISEC-11867; Docs/Shipping.md). A Test build has it only when its target opts in:
// GlobalDefinitions.Add("UE_WASMPAGE_EXEC_IN_TEST=1"), for a Test build measured on your own machines
#ifndef UE_WASMPAGE_EXEC_IN_TEST
#define UE_WASMPAGE_EXEC_IN_TEST 0
#endif
#define UE_WASMPAGE_EXEC (PLATFORM_WASM && !UE_BUILD_SHIPPING && (!UE_BUILD_TEST || UE_WASMPAGE_EXEC_IN_TEST))

#if UE_WASMPAGE_EXEC
// The page's command channel: window.ueExec(cmd) queues a console command on the browser main thread, which hands it to
// the game thread through a buffer in wasm memory (UE::WasmPage::PollExec). Neither side waits for the other (a
// synchronous proxy from the game thread to the main thread deadlocked the game). Commands typed into DevTools or sent by
// the harness (page.evaluate) reach the engine without keyboard focus or pointer lock.
namespace UE::WasmPage
{
	static constexpr int32 ExecBufferSize = 1024;
	alignas(4) static char GExecBuffer[ExecBufferSize];
	static std::atomic<int32> GExecFull{ 0 }; // 1: the main thread wrote a command into GExecBuffer, the game thread has not run it
}

/** Main thread: installs window.ueExec over the buffer and its flag (offsets into wasm memory) */
EM_JS(void, WasmPage_InstallExec, (double BufferOffset, double FlagOffset, int Size), {
	if (globalThis.ueExec) { return; }
	var Queue = [];
	var Drain = function() {
		var Flag = new Int32Array(HEAP8.buffer, FlagOffset, 1);
		if (Queue.length === 0 || Atomics.load(Flag, 0) !== 0) { return; }
		var Command = Queue.shift();
		var Bytes = new Uint8Array(HEAP8.buffer, BufferOffset, Size);
		var Length = 0;
		for (var Index = 0; Index < Command.length && Length < Size - 1; ++Index) {
			var Code = Command.charCodeAt(Index);
			Bytes[Length++] = Code < 128 ? Code : 63; // console commands are ASCII; anything else becomes '?'
		}
		Bytes[Length] = 0;
		Atomics.store(Flag, 0, 1);
	};
	globalThis.ueExec = function(Command) { Queue.push(String(Command)); Drain(); return "queued: " + Command; };
	setInterval(Drain, 50);
	console.log("PAGE ueExec ready: window.ueExec(\"<console command>\")");
});
#endif

#if PLATFORM_WASM
/** Exported entry point for host app / Android WebView / React Native WebView JS -> UnrealEmbed bridge.
 *  Accepts double-encoded pointers (matching WasmClipboard/WasmPlatformTextField) because wasm64 maps const char*
 *  to i64/BigInt while JS stringToNewUTF8 returns a Number, and frees the buffers in C++ (no JS _free dependency). */
extern "C" EMSCRIPTEN_KEEPALIVE void WasmUnrealEmbed_DispatchHostMessage(double TargetAddr, double MethodAddr, double PayloadAddr)
{
	char* TargetUtf8 = reinterpret_cast<char*>(static_cast<UPTRINT>(TargetAddr));
	char* MethodUtf8 = reinterpret_cast<char*>(static_cast<UPTRINT>(MethodAddr));
	char* PayloadUtf8 = reinterpret_cast<char*>(static_cast<UPTRINT>(PayloadAddr));
	FUnrealEmbedBridge::DispatchHostMessage(
		TargetUtf8 ? UTF8_TO_TCHAR(TargetUtf8) : FString(),
		MethodUtf8 ? UTF8_TO_TCHAR(MethodUtf8) : FString(),
		PayloadUtf8 ? UTF8_TO_TCHAR(PayloadUtf8) : FString());
	if (TargetUtf8) { free(TargetUtf8); }
	if (MethodUtf8) { free(MethodUtf8); }
	if (PayloadUtf8) { free(PayloadUtf8); }
}

/** Main thread: installs window.UnrealEmbed JS bridge for in-app Android/iOS WebView & React Native WebView parity */
EM_JS(void, WasmUnrealEmbed_InstallBridge, (), {
	if (typeof globalThis === "undefined") { return; }
	globalThis["UnrealEmbed"] = {
		sendMessage: function(target, method, payload) {
			var t = stringToNewUTF8(String(target || ""));
			var m = stringToNewUTF8(String(method || ""));
			var p = stringToNewUTF8(String(payload || ""));
			_WasmUnrealEmbed_DispatchHostMessage(Number(t), Number(m), Number(p));
		},
		ping: function() { globalThis["UnrealEmbed"].sendMessage("__embed", "ping", ""); },
		getMetrics: function() { globalThis["UnrealEmbed"].sendMessage("__embed", "getMetrics", ""); },
		trimMemory: function() { globalThis["UnrealEmbed"].sendMessage("__embed", "trimMemory", ""); },
		setPause: function(paused) { globalThis["UnrealEmbed"].sendMessage("__embed", "setPause", paused ? "true" : "false"); }
	};
});

EM_JS(int, WasmUnrealEmbed_DetectEmbeddedHost, (), {
	if (typeof globalThis === "undefined") { return 0; }
	if (globalThis["ReactNativeWebView"] || globalThis["AndroidUnrealEmbed"]) { return 1; }
	try {
		if (typeof location !== "undefined" && /[?&]embedded=1(?:&|$)/.test(location.search)) { return 1; }
	} catch (_) {}
	return 0;
});

/** Main thread: forwards Unreal -> Host messages to ReactNativeWebView, Android JavascriptInterface, and DOM events */
EM_JS(void, WasmUnrealEmbed_EmitToHost, (const char* TargetUtf8, const char* MethodUtf8, const char* PayloadUtf8), {
	var target = TargetUtf8 ? UTF8ToString(Number(TargetUtf8)) : "";
	var method = MethodUtf8 ? UTF8ToString(Number(MethodUtf8)) : "";
	var payload = PayloadUtf8 ? UTF8ToString(Number(PayloadUtf8)) : "";
	var msg = JSON.stringify({ target: target, method: method, payload: payload });
	try {
		if (typeof globalThis !== "undefined" && globalThis["ReactNativeWebView"] && typeof globalThis["ReactNativeWebView"].postMessage === "function") {
			globalThis["ReactNativeWebView"].postMessage(msg);
		}
		if (typeof globalThis !== "undefined" && globalThis["AndroidUnrealEmbed"] && typeof globalThis["AndroidUnrealEmbed"].onMessage === "function") {
			globalThis["AndroidUnrealEmbed"].onMessage(target, method, payload);
		}
		if (typeof window !== "undefined" && window.dispatchEvent) {
			window.dispatchEvent(new CustomEvent("ue-embed-message", { detail: { target: target, method: method, payload: payload } }));
		}
	} catch (e) { console.error("UnrealEmbed emit failed:", e); }
});
#endif

namespace UE::WasmPage
{
	// Boot markers on the page's clock. wasm-harness.js passes -UERunTimeOrigin=<performance.timeOrigin, ms since
	// the epoch> (the harness's -UERun* switch family; -WebTimeOrigin= is read as an old name); a marker's time is the epoch now
	// minus that origin, so it lines up with the page's own UE_RUN BOOT lines (page, wasm_compiled, runtime_ready). Without the
	// switch the times are ms since the engine's first marker. The markers are always printed (no -UERunHarness needed): printf
	// reaches the page's console in every configuration (Shipping strips UE_LOG), and the web harness reads them there, so
	// -UERunMarkerLog=/-UERunFrameLog=/-ResultFile= (file outputs of the native runner) do not apply on Wasm.
	static double GTimeOriginMs = -1.0;
	static double EpochNowMs()
	{
#if PLATFORM_WASM
		return emscripten_date_now();
#else
		return FPlatformTime::Seconds() * 1000.0;
#endif
	}
	// A marker taken before the engine has its command line (StartOfEnginePreInit runs before FCommandLine::Set, and
	// FCommandLine::Get() is fatal then) waits here with its epoch time until the origin can be read
	struct FPendingMarker
	{
		const char* Phase;
		double EpochMs;
	};
	static FPendingMarker GPendingMarkers[4];
	static int32 GPendingCount = 0;

	static void PrintMarker(const char* Phase, double EpochMs)
	{
		printf("UE_RUN BOOT %s %lld\n", Phase, (long long)(EpochMs - GTimeOriginMs));
		fflush(stdout);
	}

	static void BootMarker(const char* Phase)
	{
		const double Now = EpochNowMs();
		if (GTimeOriginMs < 0.0)
		{
			if (!FCommandLine::IsInitialized())
			{
				if (GPendingCount < UE_ARRAY_COUNT(GPendingMarkers))
				{
					GPendingMarkers[GPendingCount++] = { Phase, Now };
				}
				return;
			}
			FString Origin;
			const TCHAR* Cmd = FCommandLine::Get();
			GTimeOriginMs = (FParse::Value(Cmd, TEXT("-UERunTimeOrigin="), Origin) || FParse::Value(Cmd, TEXT("-WebTimeOrigin="), Origin))
				? FCString::Atod(*Origin) : (GPendingCount ? GPendingMarkers[0].EpochMs : Now);
			for (int32 Index = 0; Index < GPendingCount; ++Index)
			{
				PrintMarker(GPendingMarkers[Index].Phase, GPendingMarkers[Index].EpochMs);
			}
			GPendingCount = 0;
		}
		PrintMarker(Phase, Now);
	}

	static FDelayedAutoRegisterHelper GPreInitMarker(EDelayedRegisterRunPhase::StartOfEnginePreInit, []() { BootMarker("engine_preinit"); });

	static TAutoConsoleVariable<int32> CVarReadyRule(
		TEXT("web.ReadyRule"), 1,
		TEXT("How the page learns that the game is ready (the loading cover lifts).\n")
		TEXT(" 0: only when the game calls FWasmPageBridge::MarkReady()\n")
		TEXT(" 1: web.ReadyFrames frames after the startup level loaded, with no async package loading and no hold (default)"),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarReadyFrames(
		TEXT("web.ReadyFrames"), 5,
		TEXT("Frames presented after the startup level loaded before the default ready rule says the game is ready (5: the cover\n")
		TEXT("lifts on a settled picture, not on the first frame)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarReadyHoldPipelines(
		TEXT("web.ReadyHoldPipelines"), 1,
		TEXT("1: after the ready signal, the page keeps its cover up until web.ReadyFrames frames in a row skipped no draw\n")
		TEXT("for a compiling pipeline, no draw waits for one, and the startup map's sky light recapture is done (or until\n")
		TEXT("web.ReadyHoldMaxSeconds). The draws the web RHI skips while their pipeline compiles (r.WebGPU.AsyncPipelines) are then\n")
		TEXT("not seen. 1 (default): the page follows the hold only when its start-up download is in by the ready signal (a slow\n")
		TEXT("link lifts at ready: the sky light recapture waits on textures still arriving). 0: the cover lifts at ready"),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarReadyHoldMaxSeconds(
		TEXT("web.ReadyHoldMaxSeconds"), -1.0f,
		TEXT("The longest web.ReadyHoldPipelines keeps the cover up after the ready signal, in seconds. Negative (default): 5 on the\n")
		TEXT("desktop tier, 2.5 on the mobile tier (Lyra's front end settled by 4.6 s and 2.1 s after ready on an L4)"),
		ECVF_Default);

	struct FState
	{
		bool bReady = false;
		bool bHolding = false;
		int32 HoldQuietFrames = 0;
		int32 HoldLastSkipped = 0;
		double HoldMaxSeconds = 0.0;
		bool bLevelLoaded = false;
		bool bFirstFrameSent = false;
		int32 FramesSinceLevel = 0;
		int32 MostAsyncPackages = 0;
		double LastProgress = -1.0;
		double ReadyAtSeconds = 0.0;
		bool bExitRequested = false;
		TSet<FName> Holds;
	};

	// -UERunExitAfterReady=<seconds> (the harness's switch, Engine/Extras/AgentTools/run/fixtures.json): run that long after the
	// ready signal, print "UE_RUN DONE 0" and ask the engine to exit (a scripted run ends by itself). Negative or absent: off
	static double ExitAfterReadySeconds()
	{
		static double Value = -2.0;
		if (Value < -1.5)
		{
			FString Text;
			Value = FParse::Value(FCommandLine::Get(), TEXT("-UERunExitAfterReady="), Text) ? FCString::Atod(*Text) : -1.0;
		}
		return Value;
	}

	static FState& State()
	{
		static FState Instance;
		return Instance;
	}

	static void OnPostLoadMap(UWorld* /*World*/)
	{
		FState& S = State();
		if (!S.bLevelLoaded)
		{
			S.bLevelLoaded = true;
			S.FramesSinceLevel = 0;
			BootMarker("map_loaded");
		}
	}

	static void EndHold(FState& S, const char* Reason)
	{
		S.bHolding = false;
		const int32 HeldMs = int32((FPlatformTime::Seconds() - S.ReadyAtSeconds) * 1000.0);
		BootMarker("settled");
		printf("UE_RUN SETTLED %d %s\n", HeldMs, Reason);
		fflush(stdout);
		FWasmPageBridge::DispatchSettled(HeldMs, Reason);
	}

	/** Game thread, each frame after the ready signal: ends the pipeline hold once web.ReadyFrames frames in a row were quiet */
	static void TickHold(FState& S)
	{
		if (!S.bHolding)
		{
			return;
		}
#if PLATFORM_WASM
		// The skipped count is the RHI's running total, so a frame that skipped a draw shows as a change since the last frame
		const int32 Skipped = WebGPUDrawsSkippedPending();
		const bool bQuiet = Skipped == S.HoldLastSkipped && WebGPUWantedRenderPipelines() == 0 && !SkyRecapture::IsPending();
		S.HoldLastSkipped = Skipped;
		S.HoldQuietFrames = bQuiet ? S.HoldQuietFrames + 1 : 0;
#else
		S.HoldQuietFrames = MAX_int32;
#endif
		if (S.HoldQuietFrames >= FMath::Max(1, CVarReadyFrames.GetValueOnGameThread()))
		{
			EndHold(S, "settled");
		}
		else if (FPlatformTime::Seconds() - S.ReadyAtSeconds >= S.HoldMaxSeconds)
		{
			EndHold(S, "cap");
		}
	}

#if PLATFORM_WASM && !UE_BUILD_SHIPPING
	/**
	 * Prints console command replies in the browser console. Commands write their reply to the output device they are given,
	 * mostly at Log verbosity with no category: a console variable's query and set lines (ConsoleManager.cpp), "Command not
	 * recognized" (PollExec), the replies of -ExecCmds and of window.ueExec commands, which reply on GLog. On the web only
	 * Error, Warning and Display lines reach the browser console (GWarn; USE_DEBUG_LOGGING is 0), so those replies reached
	 * only the log file; so did a reply at Error, Warning or Display verbosity (REDIRECTTOFILE's errors), since only UE_LOG
	 * lines go through GWarn. This device, in GLog for the run in non-Shipping builds, prints the lines that have no category,
	 * from Error to Verbose, on whichever thread logs them. A UE_LOG line always has a category, so a line GWarn printed is not
	 * printed again. Lines with a category stay off the browser console, as before (-stdout -AllowStdOutLogVerbosity prints
	 * them), and lines the -stdout device prints itself (-AllowStdOutLogVerbosity, -FullStdOutLogOutput) are not printed twice. GLog calls it on the thread that logs, under its lock (a device usable on
	 * multiple threads is not buffered): it only copies the message and prints it.
	 */
	class FReplyEchoDevice final : public FOutputDevice
	{
	public:
		FReplyEchoDevice()
		{
			// The verbosity the -stdout device prints up to (FOutputDeviceStdOutput and the Wasm one read the same switches)
			const TCHAR* CommandLine = FCommandLine::Get();
			if (FParse::Param(CommandLine, TEXT("stdout")))
			{
				PrintedElsewhere = FParse::Param(CommandLine, TEXT("FullStdOutLogOutput")) ? ELogVerbosity::All
					: FParse::Param(CommandLine, TEXT("AllowStdOutLogVerbosity")) ? ELogVerbosity::Log : ELogVerbosity::Display;
			}
		}

		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (IsPrinted(Verbosity, Category))
			{
				// The message with the log file's verbosity prefix for an error or a warning (a line with no category at Display, Log
				// or Verbose has none), without its time and frame prefix: that reads GFrameCounter, which the game thread writes
				// while another thread replies. One line, ended as FFeedbackContextAnsi ends the lines it prints
				const ELogVerbosity::Type Level = ELogVerbosity::Type(Verbosity & ELogVerbosity::VerbosityMask);
				FString Line = Level == ELogVerbosity::Error ? TEXT("Error: ") : Level == ELogVerbosity::Warning ? TEXT("Warning: ") : TEXT("");
				Line += V;
				Line.AppendChar(TEXT('\n'));
				FPlatformMisc::LocalPrint(*Line);
			}
		}

		virtual void SerializeRecord(const UE::FLogRecord& Record) override
		{
			// Checked before the record is formatted (the base formats it, then calls Serialize): most records have a category
			if (IsPrinted(Record.GetVerbosity(), Record.GetCategory()))
			{
				FOutputDevice::SerializeRecord(Record);
			}
		}

		virtual bool CanBeUsedOnAnyThread() const override
		{
			return true;
		}

		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

	private:
		/** A line with no category, Error to Verbose (a fatal error has its own device), that the -stdout device does not print */
		bool IsPrinted(ELogVerbosity::Type Verbosity, const FName& Category) const
		{
			const ELogVerbosity::Type Level = ELogVerbosity::Type(Verbosity & ELogVerbosity::VerbosityMask);
			return Category.IsNone() && Level >= ELogVerbosity::Error && Level <= ELogVerbosity::Verbose && Level > PrintedElsewhere;
		}

		/** Without -stdout nothing else prints a line with no category in the browser console */
		ELogVerbosity::Type PrintedElsewhere = ELogVerbosity::NoLogging;
	};

#endif
#if UE_WASMPAGE_EXEC
	/**
	 * Game thread, end of frame: runs the command window.ueExec handed over (one per frame; the page refills every 50 ms) as
	 * UEngine::TickDeferredCommands runs a deferred command (through the debug local player, else the engine, replying on
	 * GLog), but at once, in the frame it arrives in, as a command typed into the in-game console runs: so when Exec returns
	 * false the reply can end with "Command not recognized: <command>", as the in-game console's does (UPlayer::ConsoleCommand,
	 * which also gives it for the few handlers that report their own failure and return false). FReplyEchoDevice prints the
	 * replies in the browser console.
	 */
	static void PollExec()
	{
		if (!GEngine || !GLog || GExecFull.load(std::memory_order_acquire) == 0)
		{
			return;
		}
		GExecBuffer[ExecBufferSize - 1] = 0;
		const FString Command = UTF8_TO_TCHAR(GExecBuffer);
		printf("WasmPage: exec %s\n", GExecBuffer);
		fflush(stdout);
		GExecFull.store(0, std::memory_order_release);
		ULocalPlayer* LocalPlayer = GEngine->GetDebugLocalPlayer();
		const bool bHandled = LocalPlayer ? LocalPlayer->Exec(LocalPlayer->GetWorld(), *Command, *GLog) : GEngine->Exec(GWorld, *Command, *GLog);
		if (!bHandled)
		{
			GLog->Logf(TEXT("Command not recognized: %s"), *Command);
		}
	}
#endif

	static void WatchPlayerChoice(const FState& S);
	static void OnEndFrame()
	{
#if UE_WASMPAGE_EXEC
		PollExec();
#endif
		FState& S = State();
		WatchPlayerChoice(S);
		if (S.bReady)
		{
			TickHold(S);
			const double ExitAfter = ExitAfterReadySeconds();
			if (ExitAfter >= 0.0 && !S.bExitRequested && FPlatformTime::Seconds() - S.ReadyAtSeconds >= ExitAfter)
			{
				S.bExitRequested = true;
				printf("UE_RUN DONE 0\n");
				fflush(stdout);
				FPlatformMisc::RequestExit(false, TEXT("UERunExitAfterReady"));
			}
			return;
		}

		// Loading progress while packages stream in (the startup level's own load blocks the game thread, so the page eases
		// over that stretch; wasm-play.js)
		const int32 Pending = GetNumAsyncPackages();
		S.MostAsyncPackages = FMath::Max(S.MostAsyncPackages, Pending);
		if (S.MostAsyncPackages > 0)
		{
			const double Fraction = S.bLevelLoaded && Pending == 0 ? 1.0 : 1.0 - double(Pending) / double(S.MostAsyncPackages);
			if (Fraction - S.LastProgress >= 0.01 || (Fraction >= 1.0 && S.LastProgress < 1.0))
			{
				S.LastProgress = Fraction;
				FWasmPageBridge::DispatchProgress("ue-progress", Fraction);
			}
		}

		if (!S.bLevelLoaded)
		{
			return;
		}
		++S.FramesSinceLevel;
		if (!S.bFirstFrameSent)
		{
			S.bFirstFrameSent = true;
			BootMarker("first_frame");
			FWasmPageBridge::DispatchEvent("ue-first-frame");
			FWasmPageBridge::DispatchEvent("ue-engine-ready");   // old name, for one release
		}
		if (CVarReadyRule.GetValueOnGameThread() == 1 && S.Holds.Num() == 0 && Pending == 0 && !IsAsyncLoading()
			&& S.FramesSinceLevel >= FMath::Max(1, CVarReadyFrames.GetValueOnGameThread()))
		{
			FWasmPageBridge::MarkReady();
		}
	}

	// The page's GPU check passes a starting resolution and quality (wasm-compat.js startArgs): -WebScreenPercentage=NN and
	// -WebQualityPreset=Low|Medium|High|Epic|Cinematic. They apply at engine init as game settings at each start until the
	// player has chosen scalability settings, so a choice made in a game's menu stands. Saved settings (GameUserSettings
	// [ScalabilityGroups]) are no such choice: every UGameUserSettings::SaveSettings writes them, the engine's own at each
	// orderly exit too (UGameEngine::PreExit). The choice is recorded when it is made instead (WatchPlayerChoice), as the
	// levels chosen, and a start keeps the levels it loads when they are the recorded ones. A start whose page passes neither
	// keeps the levels it loads, whatever saved them (an earlier start's pick too). A start with either prints a UE_RUN CONFIG line
	static const TCHAR* const WebStartSection = TEXT("WebStart");
	static const TCHAR* const PlayerLevelsKey = TEXT("PlayerLevels");
	static constexpr int32 MaxPlayerLevels = 8;
	static bool bStartChosen = false;   // the start kept the player's levels (ApplyWebStartSettings)

	static FString LevelsToString(const Scalability::FQualityLevels& L)
	{
		// (%g: the precision a float console variable keeps when its value is set again from the saved settings)
		return FString::Printf(TEXT("%g,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d"), L.ResolutionQuality, L.ViewDistanceQuality, L.AntiAliasingQuality,
			L.ShadowQuality, L.GlobalIlluminationQuality, L.ReflectionQuality, L.PostProcessQuality, L.TextureQuality, L.EffectsQuality,
			L.FoliageQuality, L.ShadingQuality, L.LandscapeQuality);
	}

	// Each change of the scalability levels adds the levels it leaves to GameUserSettings [WebStart] PlayerLevels (the last
	// MaxPlayerLevels level sets the player chose, newest first), in memory. Scalability::SetQualityLevels (a settings screen,
	// a benchmark) records inside the call: it broadcasts OnScalabilitySettingsChanged once all its groups are set, before
	// UGameUserSettings::ApplySettings saves, so that save writes the levels in the record. An sg.* console variable set
	// directly is recorded at the end of its frame (a save in that same frame stores those levels without their record, and
	// the next save carries it). A start keeps the levels it loads when they are any of the recorded ones, so a save of the
	// file that does not write the levels (another setting saved right after a change) leaves the earlier levels recorded
	// too. Recording starts at the end of the first frame after the startup level has loaded (changes made before then, in
	// that frame too, are the start's levels; levels equal to them are not added), or
	// at engine init on a start that kept the player's levels, whose loaded levels stay in the record. A reload of the
	// settings file reaches the record at the next 60-frame poll
	static Scalability::FQualityLevels& StartLevels()
	{
		static Scalability::FQualityLevels Levels(false);
		return Levels;
	}

	static void RecordPlayerLevels()
	{
		if (!GConfig)
		{
			return;
		}
		const Scalability::FQualityLevels Now = Scalability::GetQualityLevels();
		// The start's levels are no choice (a settings screen's cancelled preview restores them)
		if (!bStartChosen && Now == StartLevels())
		{
			return;
		}
		const FString NowText = LevelsToString(Now);
		const FString StartText = LevelsToString(StartLevels());
		FString Recorded;
		GConfig->GetString(WebStartSection, PlayerLevelsKey, Recorded, GGameUserSettingsIni);
		TArray<FString> Sets;
		Recorded.ParseIntoArray(Sets, TEXT(";"), true);
		if (Sets.Num() > 0 && Sets[0] == NowText)
		{
			return;
		}
		Sets.Remove(NowText);
		Sets.Insert(NowText, 0);
		// The oldest go first, except the levels a kept start loaded
		for (int32 Index = Sets.Num() - 1; Sets.Num() > MaxPlayerLevels && Index > 0; --Index)
		{
			if (!(bStartChosen && Sets[Index] == StartText))
			{
				Sets.RemoveAt(Index);
			}
		}
		GConfig->SetString(WebStartSection, PlayerLevelsKey, *FString::Join(Sets, TEXT(";")), GGameUserSettingsIni);
	}

	static bool bPlayerChoiceArmed = false;
	static bool bPlayerLevelsDirty = false;   // an sg.* console variable changed this frame
	static void ArmPlayerChoice()
	{
		if (bPlayerChoiceArmed || !GConfig)
		{
			return;
		}
		bPlayerChoiceArmed = true;
		StartLevels() = Scalability::GetQualityLevels();
		Scalability::OnScalabilitySettingsChanged.AddLambda([](const Scalability::FQualityLevels&) { RecordPlayerLevels(); });
		const TCHAR* Groups[] = { TEXT("sg.ResolutionQuality"), TEXT("sg.ViewDistanceQuality"), TEXT("sg.AntiAliasingQuality"),
			TEXT("sg.ShadowQuality"), TEXT("sg.GlobalIlluminationQuality"), TEXT("sg.ReflectionQuality"), TEXT("sg.PostProcessQuality"),
			TEXT("sg.TextureQuality"), TEXT("sg.EffectsQuality"), TEXT("sg.FoliageQuality"), TEXT("sg.ShadingQuality"), TEXT("sg.LandscapeQuality") };
		for (const TCHAR* Group : Groups)
		{
			if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Group))
			{
				// (SetQualityLevels sets its groups one at a time: recording here would record its half-applied levels)
				Var->OnChangedDelegate().AddLambda([](IConsoleVariable*) { bPlayerLevelsDirty = true; });
			}
		}
		RecordPlayerLevels();
	}

	static void WatchPlayerChoice(const FState& S)
	{
		static int32 Frames = 0;
		if (!S.bLevelLoaded || !GConfig)
		{
			return;
		}
		if (!bPlayerChoiceArmed)
		{
			ArmPlayerChoice();
		}
		else if (bPlayerLevelsDirty || ++Frames % 60 == 0)
		{
			bPlayerLevelsDirty = false;
			RecordPlayerLevels();
		}
	}

	static void ApplyWebFrameRateLimit(const TCHAR* Cmd);
	static void ApplyWebStartSettings()
	{
		const TCHAR* Cmd = FCommandLine::Get();
		ApplyWebFrameRateLimit(Cmd);
		int32 ScreenPercentage = 0;
		FString Preset;
		const bool bHasSp = FParse::Value(Cmd, TEXT("-WebScreenPercentage="), ScreenPercentage) && ScreenPercentage >= 25 && ScreenPercentage <= 200;
		const bool bHasPreset = FParse::Value(Cmd, TEXT("-WebQualityPreset="), Preset);
		// Chosen when the levels the game loaded (its saved settings, applied at engine init) are among the ones recorded with
		// the choice (RecordPlayerLevels); a start without a choice starts an empty record. Levels saved by a build that kept no record are no choice either
		FString Recorded;
		TArray<FString> RecordedSets;
		if (GConfig && GConfig->GetString(WebStartSection, PlayerLevelsKey, Recorded, GGameUserSettingsIni))
		{
			Recorded.ParseIntoArray(RecordedSets, TEXT(";"), true);
		}
		bool bChosen = RecordedSets.Contains(LevelsToString(Scalability::GetQualityLevels()));
		if (GConfig && !bChosen)
		{
			GConfig->RemoveKey(WebStartSection, PlayerLevelsKey, GGameUserSettingsIni);
		}
		bStartChosen = bChosen;
		if (bChosen)
		{
			ArmPlayerChoice();
		}
		if (!bHasSp && !bHasPreset)
		{
			return;
		}
		int32 Level = -1;
		const TCHAR* Names[] = { TEXT("Low"), TEXT("Medium"), TEXT("High"), TEXT("Epic"), TEXT("Cinematic") };
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Names); ++Index)
		{
			if (Preset.Equals(Names[Index], ESearchCase::IgnoreCase))
			{
				Level = Index;
			}
		}
		// Through UGameUserSettings, so the game's own ApplySettings() keeps these levels (setting only the cvars,
		// its first ApplySettings() restored the defaults it had loaded). Its resolution scale stops at 100 %
		UGameUserSettings* UserSettings = (!bChosen && GEngine) ? GEngine->GetGameUserSettings() : nullptr;
		if (UserSettings)
		{
			if (Level >= 0)
			{
				UserSettings->SetOverallScalabilityLevel(Level);
			}
			if (bHasSp)
			{
				UserSettings->SetResolutionScaleValueEx(static_cast<float>(ScreenPercentage));
			}
			UserSettings->ApplyNonResolutionSettings();
		}
		else if (!bChosen)
		{
			if (bHasSp)
			{
				if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(TEXT("r.ScreenPercentage")))
				{
					Var->Set(ScreenPercentage, ECVF_SetByGameSetting);
				}
			}
			if (Level >= 0)
			{
				const TCHAR* Groups[] = { TEXT("sg.ViewDistanceQuality"), TEXT("sg.AntiAliasingQuality"), TEXT("sg.ShadowQuality"),
					TEXT("sg.GlobalIlluminationQuality"), TEXT("sg.ReflectionQuality"), TEXT("sg.PostProcessQuality"), TEXT("sg.TextureQuality"),
					TEXT("sg.EffectsQuality"), TEXT("sg.FoliageQuality"), TEXT("sg.ShadingQuality"), TEXT("sg.LandscapeQuality") };
				for (const TCHAR* Group : Groups)
				{
					if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Group))
					{
						Var->Set(Level, ECVF_SetByGameSetting);
					}
				}
			}
		}
		const char* Reason = bChosen ? "the player chose scalability settings" : bHasPreset && Level < 0 ? "unknown preset" : "no player choice";
		printf("UE_RUN CONFIG {\"web_screen_percentage\":%d,\"web_quality_preset\":\"%s\",\"applied\":%s,\"reason\":\"%s\"}\n",
			bHasSp ? ScreenPercentage : 0, TCHAR_TO_UTF8(*Preset), !bChosen && (bHasSp || Level >= 0) ? "true" : "false", Reason);
		fflush(stdout);
	}

	// A device profile's frame cap (Build/Template/wasm-profile.js "fps=N") comes as -WebFrameRateLimit=N. It is a ceiling on t.MaxFPS
	// for this run: a change delegate on the variable sets any value of 0 (uncapped) or above N back to N (ClampPriority: at the priority of the
	// set it corrects), so the game's start-up and later settings updates (UGameUserSettings::ApplySettings -> UEngine::SetMaxFPS) cannot lift
	// it (a command-line t.MaxFPS was undone during start-up), and a lower limit the game or the player sets passes as it is. Nothing is
	// written to the player's settings, so a later profile with a higher cap is not held at an earlier one. The result is a UE_RUN
	// CONFIG line
	static int32 GWebFrameRateLimit = 0;
	// The clamp sets at the set's own priority when that keeps a single value, and at the nearest single-value priority above it when
	// the set came in at an array priority (scalability, plugins, device profile, hotfix, preview): an untagged entry there would sit in
	// that priority's history and block a later in-place update of the tagged value. A temporary or console value is left as it is
	static EConsoleVariableFlags ClampPriority(EConsoleVariableFlags SetBy)
	{
		switch (SetBy)
		{
		case ECVF_SetByScalability:
			return ECVF_SetByGameSetting;
		case ECVF_SetByPluginLowPriority:
		case ECVF_SetByDeviceProfile:
		case ECVF_SetByPluginHighPriority:
			return ECVF_SetByGameOverride;
		case ECVF_SetByHotfix:
		case ECVF_SetByPreview:
			return ECVF_SetByCommandline;
		default:
			return SetBy;
		}
	}
	static void ClampMaxFPS(IConsoleVariable* Var)
	{
		const EConsoleVariableFlags SetBy = static_cast<EConsoleVariableFlags>(Var->GetFlags() & ECVF_SetByMask);
		if (SetBy == ECVF_SetByTemp || SetBy == ECVF_SetByConsole)
		{
			return;
		}
		const float Value = Var->GetFloat();
		if (GWebFrameRateLimit > 0 && (Value <= 0.0f || Value > static_cast<float>(GWebFrameRateLimit)))
		{
			// the delegate runs again for this set, now with the cap, and leaves it
			Var->Set(static_cast<float>(GWebFrameRateLimit), ClampPriority(SetBy));
		}
	}
	static void ApplyWebFrameRateLimit(const TCHAR* Cmd)
	{
		int32 Limit = 0;
		if (!FParse::Value(Cmd, TEXT("-WebFrameRateLimit="), Limit) || Limit <= 0)
		{
			return;
		}
		IConsoleVariable* MaxFPS = IConsoleManager::Get().FindConsoleVariable(TEXT("t.MaxFPS"));
		const float Previous = MaxFPS ? MaxFPS->GetFloat() : 0.0f;
		if (MaxFPS && GWebFrameRateLimit == 0)
		{
			GWebFrameRateLimit = Limit;
			MaxFPS->OnChangedDelegate().AddStatic(&ClampMaxFPS);
			ClampMaxFPS(MaxFPS);
		}
		printf("UE_RUN CONFIG {\"web_frame_rate_limit\":%d,\"applied\":%s,\"previous\":%d}\n", Limit, MaxFPS ? "true" : "false",
			static_cast<int32>(Previous));
		fflush(stdout);
	}

	// The startup level loads in GEngine->Start(), which FEngineLoop::Init runs before EndOfEngineInit (LaunchEngineLoop.cpp:
	// OnPostEngineInit 4835, Start 4879, EndOfEngineInit 4968): registered there, the bridge never saw the level load and never
	// sent ready (the page's 120 s fallback lifted the cover). The delegates go in as soon as the object system
	// is up; the engine_init marker and the start settings run at OnPostEngineInit, before the startup level loads
	// The browser's language is a default, not an override: -WebBrowserLang=<tag> (wasm-loader.js, from
	// navigator.language) applies only when neither -culture= nor a saved or configured culture (GameUserSettings, Game,
	// Engine [Internationalization] Culture) names one; -culture= on the page would override the player's saved choice
	static void ApplyDefaultCulture()
	{
		FString Culture;
		if (!FParse::Value(FCommandLine::Get(), TEXT("-WebBrowserLang="), Culture) || Culture.IsEmpty())
		{
			return;
		}
		// (the switch's name holds none of the engine's own keys: CULTURE=, LANGUAGE=, LOCALE=)
		bool bNamed = false;
		FString Named;
		for (const TCHAR* Key : { TEXT("CULTURE="), TEXT("LANGUAGE="), TEXT("LOCALE=") })
		{
			bNamed = bNamed || (FParse::Value(FCommandLine::Get(), Key, Named) && !Named.IsEmpty());
		}
		for (const FString* Ini : { &GGameUserSettingsIni, &GGameIni, &GEngineIni })
		{
			for (const TCHAR* Key : { TEXT("Culture"), TEXT("Language"), TEXT("Locale") })
			{
				bNamed = bNamed || (GConfig && GConfig->GetString(TEXT("Internationalization"), Key, Named, *Ini) && !Named.IsEmpty());
			}
		}
		const bool bApplied = !bNamed && FInternationalization::Get().SetCurrentCulture(Culture);
		printf("UE_RUN CONFIG {\"web_default_culture\":\"%s\",\"applied\":%s}\n", TCHAR_TO_UTF8(*Culture.Left(32).Replace(TEXT("\""), TEXT(""))), bApplied ? "true" : "false");
		fflush(stdout);
	}

#if PLATFORM_WASM
	// A resolution string as the engine's resolution sink and -Res= read it ("1280x720", "1280x720w", "...f", "...wf"; the engine's
	// ParseResolution in UnrealEngine.cpp, not exported): trimmed and lower-cased, X up to the 'x', then Y with an optional
	// suffix: "wf" windowed fullscreen, "f" fullscreen, "w" windowed, no suffix keeps InOutMode; any other text after Y, or no Y,
	// is not a resolution (false, nothing written)
	static bool ParseResolutionString(const FString& In, int32& OutX, int32& OutY, EWindowMode::Type& InOutMode)
	{
		const FString Text = In.TrimStartAndEnd().ToLower();
		int32 Separator = INDEX_NONE;
		if (Text.IsEmpty() || !Text.FindChar(TEXT('x'), Separator))
		{
			return false;
		}
		FString YText = Text.Mid(Separator + 1).TrimStartAndEnd();
		if (YText.IsEmpty())
		{
			return false;
		}
		EWindowMode::Type Mode = InOutMode;
		if (!YText.Right(1).IsNumeric())
		{
			int32 Strip = 0;
			if (YText.Right(2) == TEXT("wf")) { Mode = EWindowMode::WindowedFullscreen; Strip = 2; }
			else if (YText.Right(1) == TEXT("f")) { Mode = EWindowMode::Fullscreen; Strip = 1; }
			else if (YText.Right(1) == TEXT("w")) { Mode = EWindowMode::Windowed; Strip = 1; }
			YText = YText.LeftChop(Strip).TrimStartAndEnd();
		}
		if (!YText.IsNumeric())
		{
			return false;
		}
		OutX = FMath::Max(FMath::TruncToInt32(FCString::Atof(*Text)), 0);
		OutY = FMath::Max(FMath::TruncToInt32(FCString::Atof(*YText)), 0);
		InOutMode = Mode;
		return true;
	}

	// The canvas is the display (WasmPlatformApplicationMisc.cpp): the Wasm application broadcasts the display metrics when it
	// gives the game window the canvas's new size (a turn of the phone, a browser window resize; WasmApplication.cpp
	// HandleResize), on the game thread, before it tells Slate the window's size. The page's -ResX/-ResY and -windowed describe
	// only the canvas at start, so the command-line window override goes off (when it does not, and when the settings keep
	// another mode, is said below), else every later UGameUserSettings::ApplyResolutionSettings that checks overrides puts the
	// start size back, and the settings take what it carried: the canvas's drawing-buffer size and the windowed mode. The size is
	// stored as UGameEngine::OnViewportResized stores a resized viewport's, at once: a turn during start-up came before the
	// game's start-up settings apply, which re-applied the start size the settings still held (UE-411884). The request
	// matches GSystemResolution, so the resolution sink does not resize again (as OnViewportResized); Slate resizes the window
	// from OnSizeChanged. Nothing is saved to the player's settings here
	static void OnCanvasResized(const FDisplayMetrics& Metrics)
	{
		check(IsInGameThread());
		UGameEngine* GameEngine = Cast<UGameEngine>(GEngine);
		const TSharedPtr<SWindow> Window = GameEngine ? GameEngine->GameViewportWindow.Pin() : nullptr;
		const int32 Width = Metrics.PrimaryDisplayWidth;
		const int32 Height = Metrics.PrimaryDisplayHeight;
		// each canvas resize (a turn, a browser window resize: rare) with the game window's mode, as an event, not the start-up
		// configuration line
		printf("UE_RUN CANVAS_RESIZE {\"size\":\"%dx%d\",\"game_window\":\"%s\"}\n", Width, Height,
			!Window.IsValid() ? "none" : Window->GetWindowMode() == EWindowMode::Windowed ? "windowed"
			: Window->GetWindowMode() == EWindowMode::WindowedFullscreen ? "windowed fullscreen" : "fullscreen");
		fflush(stdout);
		// a game window the game made fullscreen keeps its own size, and so does one the game asked to make fullscreen: an r.SetRes
		// request the resolution sink applies on the next tick, which differs from the applied resolution and asks for a
		// non-windowed mode (an applied request blocks nothing). Otherwise the page's start-up override ends, also before the
		// engine or its game window is up
		static IConsoleVariable* const SetRes = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SetRes"));
		int32 RequestX = 0, RequestY = 0;
		EWindowMode::Type RequestMode = GSystemResolution.WindowMode;
		const bool bFullscreenRequested = SetRes && ParseResolutionString(SetRes->GetString(), RequestX, RequestY, RequestMode)
			&& RequestMode != EWindowMode::Windowed
			&& (RequestX != GSystemResolution.ResX || RequestY != GSystemResolution.ResY || RequestMode != GSystemResolution.WindowMode);
		if ((Window.IsValid() && Window->GetWindowMode() != EWindowMode::Windowed) || bFullscreenRequested)
		{
			return;
		}
		UGameEngine::EnableGameWindowSettingsOverride(false);
		if (!Window.IsValid() || Width <= 0 || Height <= 0)
		{
			return;
		}
		GSystemResolution.ResX = Width;
		GSystemResolution.ResY = Height;
		FSystemResolution::RequestResolutionChange(Width, Height, Window->GetWindowMode());
		if (UGameUserSettings* Settings = GameEngine->GetGameUserSettings())
		{
			// The confirmed resolution becomes the canvas's size, as UGameEngine::OnViewportResized confirms it, with the last
			// confirmed window mode; the stored mode is kept as it is. When it differs from the confirmed one (a mode picked in
			// a settings screen and not applied), this call neither applies nor confirms it: it stays unconfirmed until the game
			// viewport's size next changes while the window is windowed, when OnViewportResized confirms it without applying it
			// (as on desktop platforms), and RevertVideoMode returns to it. While the game viewport is painted (in play, and
			// under a loading screen drawn in it as a viewport widget) that is the Slate paint later in this frame, as
			// HandleResize (WasmApplication.cpp) tells Slate the window's new size after this call; while the game window shows
			// other content in its place (the movie player's or a pre-load screen's loading screen), it is when
			// UGameEngine::SwitchGameWindowToUseGameViewport gives the window the game viewport back and resizes it. Every later
			// canvas resize keeps that mode too, as desktop platforms keep it on every resize (UE-413624: the windowed mode was
			// stored and confirmed over it here whenever the stored mode equalled the confirmed one, so a pick read as windowed
			// after two resizes). The windowed mode the page starts in is stored once, at engine init (StoreStartWindowMode,
			// right after the start-up catch-up), so nothing here needs to store it
			const EWindowMode::Type Staged = Settings->GetFullscreenMode();
			Settings->SetScreenResolution(FIntPoint(Width, Height));
			Settings->SetFullscreenMode(Settings->GetLastConfirmedFullscreenMode());
			Settings->ConfirmVideoMode();
			Settings->SetFullscreenMode(Staged);
			Settings->RequestUIUpdate();
		}
	}

	// The page starts the game window windowed at the canvas's size (-windowed and -ResX/-ResY, through the command-line window
	// override), but the settings hold the stored window mode and size: the engine's default for games, windowed fullscreen
	// (UGameUserSettings::GetDefaultWindowMode), or what an earlier visit saved. A settings apply that does not check the
	// override (UGameUserSettings::ApplySettings(false): the ApplyUserSettings command, a settings screen) before the first canvas
	// resize then put the window in that mode, and a windowed fullscreen window ignores the requested resolution (UE-412546). On
	// the web a non-windowed mode changes nothing but that: the canvas is the display and nothing asks the browser for
	// fullscreen. So at engine init, after the start-up catch-up, the settings take the windowed game window's mode and the
	// canvas's size, stored and confirmed as a canvas resize stores them (no choice can be staged in a settings screen yet; a
	// saved mode that differs from the saved confirmed one is replaced too). The command-line override stays on and the window is
	// not resized. Nothing is saved here, but the next save (a settings apply, the engine's exit) keeps them, as it keeps what a
	// canvas resize stores: the page's -windowed decides the mode on the web, also over a non-windowed mode an earlier visit saved
	static void StoreStartWindowMode(const FDisplayMetrics& Metrics)
	{
		check(IsInGameThread());
		UGameEngine* GameEngine = Cast<UGameEngine>(GEngine);
		const TSharedPtr<SWindow> Window = GameEngine ? GameEngine->GameViewportWindow.Pin() : nullptr;
		UGameUserSettings* Settings = GameEngine ? GameEngine->GetGameUserSettings() : nullptr;
		const FIntPoint Size(Metrics.PrimaryDisplayWidth, Metrics.PrimaryDisplayHeight);
		if (!Window.IsValid() || Window->GetWindowMode() != EWindowMode::Windowed || !Settings || Size.X <= 0 || Size.Y <= 0)
		{
			return;
		}
		// a non-windowed mode the game has asked for and the resolution sink applies on the next tick (an r.SetRes request that
		// differs from the applied resolution) is left to the game, as OnCanvasResized leaves it
		static IConsoleVariable* const SetRes = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SetRes"));
		int32 RequestX = 0, RequestY = 0;
		EWindowMode::Type RequestMode = GSystemResolution.WindowMode;
		if (SetRes && ParseResolutionString(SetRes->GetString(), RequestX, RequestY, RequestMode) && RequestMode != EWindowMode::Windowed
			&& (RequestX != GSystemResolution.ResX || RequestY != GSystemResolution.ResY || RequestMode != GSystemResolution.WindowMode))
		{
			return;
		}
		const EWindowMode::Type Stored = Settings->GetFullscreenMode();
		if (Stored == EWindowMode::Windowed && Settings->GetLastConfirmedFullscreenMode() == EWindowMode::Windowed
			&& Settings->GetScreenResolution() == Size && Settings->GetLastConfirmedScreenResolution() == Size)
		{
			return;
		}
		// SetScreenResolution and SetFullscreenMode recompute the resolution scale (UpdateResolutionQuality: from the desired screen
		// height with bUseDesiredScreenHeight, else raised to the minimum); the scale the start settings chose (ApplyWebStartSettings:
		// -WebScreenPercentage) is set back. A set scale goes through SetResolutionScaleValueEx, which also sizes the desired screen
		// from the new resolution, so a later recompute gives the same scale; a zero scale (none set: the project's default) is put
		// back as it was, with the desired screen size it had
		const float ResolutionQuality = Settings->ScalabilityQuality.ResolutionQuality;
		Settings->SetScreenResolution(Size);
		Settings->SetFullscreenMode(EWindowMode::Windowed);
		if (ResolutionQuality > 0.0f)
		{
			Settings->SetResolutionScaleValueEx(ResolutionQuality);
		}
		else
		{
			Settings->ScalabilityQuality.ResolutionQuality = ResolutionQuality;
		}
		Settings->ConfirmVideoMode();
		Settings->RequestUIUpdate();
		printf("UE_RUN START_WINDOW_MODE {\"stored\":\"%s\",\"now\":\"windowed\",\"size\":\"%dx%d\"}\n",
			Stored == EWindowMode::Windowed ? "windowed" : Stored == EWindowMode::WindowedFullscreen ? "windowed fullscreen" : "fullscreen",
			Size.X, Size.Y);
		fflush(stdout);
	}
#endif

	static FDelayedAutoRegisterHelper GRegister(EDelayedRegisterRunPhase::ObjectSystemReady, []()
	{
		ApplyDefaultCulture();
		FCoreDelegates::GetOnPostEngineInit().AddStatic([]()
		{
			BootMarker("engine_init");
			ApplyWebStartSettings();
#if PLATFORM_WASM
			// Every later canvas resize (WasmApplication.cpp). A pump before this (a start-up loading screen) may already have
			// given the window a new canvas size: caught up here once, from the canvas, which does nothing when it still has the
			// size the engine started with
			if (FSlateApplication::IsInitialized())
			{
				FSlateApplication::Get().GetPlatformApplication()->OnDisplayMetricsChanged().AddStatic(&OnCanvasResized);
				FDisplayMetrics Metrics;
				FDisplayMetrics::RebuildDisplayMetrics(Metrics);
				// against the page's start size too: an earlier resize the engine already stored in GSystemResolution
				// (UGameEngine::OnViewportResized) still leaves the page's override on
				// (-Res=<W>x<H>[w|f|wf] first, as UGameEngine::DetermineGameWindowResolution reads it; else -ResX= and -ResY=)
				int32 StartX = 0, StartY = 0;
				FString ResString;
				EWindowMode::Type StartMode = GSystemResolution.WindowMode;
				bool bStartSize = false;
				if (FParse::Value(FCommandLine::Get(), TEXT("Res="), ResString) && ParseResolutionString(ResString, StartX, StartY, StartMode))
				{
					bStartSize = StartX > 0 && StartY > 0;
				}
				else
				{
					bStartSize = FParse::Value(FCommandLine::Get(), TEXT("ResX="), StartX) && FParse::Value(FCommandLine::Get(), TEXT("ResY="), StartY);
				}
				if (Metrics.PrimaryDisplayWidth != GSystemResolution.ResX || Metrics.PrimaryDisplayHeight != GSystemResolution.ResY
					|| (bStartSize && (Metrics.PrimaryDisplayWidth != StartX || Metrics.PrimaryDisplayHeight != StartY)))
				{
					OnCanvasResized(Metrics);
				}
				StoreStartWindowMode(Metrics);
			}
#endif
#if PLATFORM_WASM
			// Wire UnrealEmbed bidirectional JS <-> C++ host bridge for in-app WebViews
			const bool bEmbeddedHost = FParse::Param(FCommandLine::Get(), TEXT("Embedded")) || (WasmUnrealEmbed_DetectEmbeddedHost() != 0);
			if (bEmbeddedHost)
			{
				FUnrealEmbedBridge::SetEmbeddedMode(true);
			}
			FUnrealEmbedBridge::RegisterHostMessageSender([](const FString& Target, const FString& Method, const FString& Payload)
			{
				struct FEmbedMsg { TArray<ANSICHAR> T, M, P; };
				FEmbedMsg* Msg = new FEmbedMsg();
				FTCHARToUTF8 TU(*Target); Msg->T.Append(TU.Get(), TU.Length() + 1);
				FTCHARToUTF8 MU(*Method); Msg->M.Append(MU.Get(), MU.Length() + 1);
				FTCHARToUTF8 PU(*Payload); Msg->P.Append(PU.Get(), PU.Length() + 1);
				auto Emit = [](void* Arg)
				{
					FEmbedMsg* Local = static_cast<FEmbedMsg*>(Arg);
					WasmUnrealEmbed_EmitToHost(Local->T.GetData(), Local->M.GetData(), Local->P.GetData());
					delete Local;
				};
#if defined(__EMSCRIPTEN_PTHREADS__)
				if (!emscripten_is_main_runtime_thread())
				{
					if (!emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), Emit, Msg))
					{
						delete Msg;
					}
				}
				else
#endif
				{
					Emit(Msg);
				}
			});
			FUnrealEmbedBridge::RegisterHostReadyCallback([]()
			{
				FWasmPageBridge::DispatchEvent("ue-embed-ready");
			});
#if defined(__EMSCRIPTEN_PTHREADS__)
			emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
				[](void*) { WasmUnrealEmbed_InstallBridge(); }, nullptr);
#else
			WasmUnrealEmbed_InstallBridge();
#endif
#endif
#if UE_WASMPAGE_EXEC
#if defined(__EMSCRIPTEN_PTHREADS__)
			emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
				[](void*) { WasmPage_InstallExec(double(UPTRINT(GExecBuffer)), double(UPTRINT(&GExecFull)), ExecBufferSize); }, nullptr);
#else
			WasmPage_InstallExec(double(UPTRINT(GExecBuffer)), double(UPTRINT(&GExecFull)), ExecBufferSize);
#endif
#endif
#if PLATFORM_WASM && !UE_BUILD_SHIPPING
			// Testers share tabs and screenshots: the renderer in the tab title says which build and tier they ran
			const char* Renderer = GMaxRHIFeatureLevel >= ERHIFeatureLevel::SM5 ? "desktop SM5"
				: IsMobileDeferredShadingEnabled(GMaxRHIShaderPlatform) ? "mobile deferred" : "mobile forward";
			MAIN_THREAD_ASYNC_EM_ASM({
				if (typeof document !== "undefined")
				{
					var Title = document.title;
					var Open = Title.lastIndexOf(" (");
					document.title = (Open >= 0 && Title.endsWith(")") ? Title.substring(0, Open) : Title) + " (" + UTF8ToString($0) + ")";
				}
			}, Renderer);
#endif
		});
		FCoreUObjectDelegates::PostLoadMapWithWorld.AddStatic(&OnPostLoadMap);
		FCoreDelegates::OnEndFrame.AddStatic(&OnEndFrame);
#if PLATFORM_WASM && !UE_BUILD_SHIPPING
		static FReplyEchoDevice ReplyEcho;
		GLog->AddOutputDevice(&ReplyEcho);
#endif
		// The page shows its end card when the engine exits (QuitGame, the console's exit, -UERunExitAfterReady);
		// a critical error is code 3 (the run harness's exit codes), else 0. The card says why when the engine exited on a
		// message box the browser could not show (FWasmPlatformMisc::GetExitMessage: a map that is not packaged)
		FCoreDelegates::OnEnginePreExit.AddStatic([]()
		{
			bool bQuestion = false;
			FString Message;
#if PLATFORM_WASM
			Message = FPlatformMisc::GetExitMessage(&bQuestion);
#endif
			FWasmPageBridge::DispatchExit(GIsCriticalError ? 3 : 0, Message, bQuestion);
		});
	});
}

void FWasmPageBridge::MarkReady()
{
	UE::WasmPage::FState& S = UE::WasmPage::State();
	if (S.bReady)
	{
		return;
	}
	S.bReady = true;
	S.ReadyAtSeconds = FPlatformTime::Seconds();
	// Reclaim startup high-water MemStack and allocator cache pages once initial load settles.
	FCoreDelegates::GetMemoryTrimDelegate().Broadcast();
	UE::WasmPage::BootMarker("ready");
	// The hold goes out before the ready signal: the page decides at ready whether to wait (wasm-play.js pipelineHold)
	if (UE::WasmPage::CVarReadyHoldPipelines.GetValueOnGameThread() != 0)
	{
		const float MaxSeconds = UE::WasmPage::CVarReadyHoldMaxSeconds.GetValueOnGameThread();
		S.HoldMaxSeconds = MaxSeconds >= 0.0f ? MaxSeconds : (GMaxRHIFeatureLevel <= ERHIFeatureLevel::ES3_1 ? 2.5 : 5.0);
		if (S.HoldMaxSeconds > 0.0)
		{
			S.bHolding = true;
			S.HoldQuietFrames = 0;
#if PLATFORM_WASM
			S.HoldLastSkipped = WebGPUDrawsSkippedPending();
#endif
			const int32 MaxMs = int32(S.HoldMaxSeconds * 1000.0);
			printf("UE_RUN HOLD %d\n", MaxMs);
			fflush(stdout);
			DispatchHold(MaxMs);
		}
	}
	// The console line first: a page whose build prints lifts its cover on the line (wasm-play.js), which comes after the
	// frame's own output
	printf("UE_RUN READY\n");
	fflush(stdout);
	DispatchEvent("ue-ready");
	DispatchEvent("ue-site-ready");    // old names, for one release
	DispatchEvent("ue-interactive");
}

bool FWasmPageBridge::IsReady()
{
	return UE::WasmPage::State().bReady;
}

double FWasmPageBridge::ReadySeconds()
{
	return UE::WasmPage::State().ReadyAtSeconds;
}

void FWasmPageBridge::HoldReady(FName Reason)
{
	UE::WasmPage::State().Holds.Add(Reason);
}

void FWasmPageBridge::ReleaseReady(FName Reason)
{
	UE::WasmPage::State().Holds.Remove(Reason);
}

void FWasmPageBridge::DispatchEvent(const char* EventName)
{
#if PLATFORM_WASM
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent(UTF8ToString($0)));
	}, EventName);
#endif
}

void FWasmPageBridge::DispatchExit(int32 Code)
{
	DispatchExit(Code, FString(), false);
}

void FWasmPageBridge::DispatchExit(int32 Code, const FString& Message, bool bQuestion)
{
#if PLATFORM_WASM
	if (!Message.IsEmpty())
	{
		// The page reads the text later, on the browser's main thread: it stays in a buffer that outlives the engine (the exit
		// happens once; a second call keeps the first text). Also a console line, for the harness and the log
		static char GExitMessage[4100] = {};   // 1000 characters of UTF-8
		static std::atomic<bool> bWritten{ false };
		if (!bWritten.exchange(true))
		{
			const FString Text = Message.Left(1000);
			FCStringAnsi::Strncpy(GExitMessage, TCHAR_TO_UTF8(*Text), sizeof(GExitMessage));
			TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
			Json->SetNumberField(TEXT("code"), Code);
			Json->SetBoolField(TEXT("question"), bQuestion);
			Json->SetStringField(TEXT("message"), Text);
			FString Line;
			FJsonSerializer::Serialize(Json, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Line));
			printf("UE_RUN EXIT_MESSAGE %s\n", TCHAR_TO_UTF8(*Line));
			fflush(stdout);
		}
		const int32 bDone = UE::WasmPage::State().bExitRequested ? 1 : 0;
		MAIN_THREAD_ASYNC_EM_ASM({
			if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent('ue-exit', { detail: { code: $0, done: !!$1, message: UTF8ToString($2), question: !!$3 } }));
		}, Code, bDone, GExitMessage, bQuestion ? 1 : 0);
		return;
	}
	// done: the engine already printed "UE_RUN DONE" (-UERunExitAfterReady), so the page does not print it again
	const int32 bDoneLogged = UE::WasmPage::State().bExitRequested ? 1 : 0;
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent('ue-exit', { detail: { code: $0, done: !!$1 } }));
	}, Code, bDoneLogged);
#endif
}

void FWasmPageBridge::DispatchHold(int32 MaxMs)
{
#if PLATFORM_WASM
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent('ue-hold', { detail: { capMs: $0 } }));
	}, MaxMs);
#endif
}

void FWasmPageBridge::DispatchSettled(int32 HeldMs, const char* Reason)
{
#if PLATFORM_WASM
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent('ue-settled', { detail: { heldMs: $0, reason: UTF8ToString($1) } }));
	}, HeldMs, Reason);
#endif
}

void FWasmPageBridge::DispatchProgress(const char* EventName, double Fraction)
{
#if PLATFORM_WASM
	MAIN_THREAD_ASYNC_EM_ASM({
		if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent(UTF8ToString($0), { detail: { fraction: $1 } }));
	}, EventName, Fraction);
#endif
}
