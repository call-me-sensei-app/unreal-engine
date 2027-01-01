// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Crash reports on Wasm (Docs/CrashReporting.md). No crash report files and no crash reporter process: the context of a fatal
// error goes into a static block of the module's memory, which the page reads after the module stopped (the memory outlives
// the module) and uploads in the CrashReportClient format. The block is static, so writing it needs no allocation beyond the
// serialization itself (the backup pool covers that after an out-of-memory, WasmPlatformMemory.h), and it is written on the
// crashing thread before it aborts, so a crash on a pthread reaches the page as well as one on the game thread.

#include "WasmPlatformCrashContext.h"
#include "WasmStartup.h"
#include "Containers/StringConv.h"
#include "CoreGlobals.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformStackWalk.h"
#include "HAL/PlatformTLS.h"
#include "Logging/LogMacros.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Crc.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Parse.h"
#include "Misc/ScopeLock.h"
#include <emscripten/emscripten.h>
#include <emscripten/console.h>
#include <emscripten/heap.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <stdlib.h>

// The wasm.CrashTest console command (forced crashes for testing the reports); off in Shipping unless the target defines it
#ifndef WASM_CRASH_TEST
	#define WASM_CRASH_TEST !UE_BUILD_SHIPPING
#endif

// Defined in Core (GenericPlatformCrashContext.cpp declares it the same way): the RHI sets it before a GPU crash's fatal error
extern CORE_API bool GIsGPUCrashed;

void FGenericCrashContext::CleanupPlatformSpecificFiles()
{
}

namespace UE::Wasm::CrashReport::Private
{
	constexpr uint32 ContextCapacity = 256 * 1024;
	constexpr uint32 SessionCapacity = 64 * 1024;
	constexpr uint32 BlockMagic = 0x43574555;   // "UEWC"
	constexpr uint32 BlockVersion = 1;

	/**
	 * What the page reads (Build/Template/wasm-play.js readCrashBlock): eight 32-bit words, then the fatal context and the
	 * session template as UTF-8. Zero-initialized (no data segment in the wasm); Initialize sets the magic
	 *   [0] magic  [1] version  [2] state: 0 empty, 1 a thread is writing the fatal context, 2 the fatal context is complete
	 *   [3] the fatal context's bytes  [4] the session template's sequence (odd while it is written)  [5] its bytes
	 *   [6] the crashing thread's id  [7] flags: 1 -nocrashreports
	 */
	struct FCrashBlock
	{
		uint32 Words[8];
		char Context[ContextCapacity];
		char Session[SessionCapacity];
	};
	alignas(16) FCrashBlock GBlock;

	enum EWord : int32 { Magic, Version, State, ContextBytes, SessionSequence, SessionBytes, ThreadId, Flags };

	/** Placeholders the page replaces in the session template (XML-safe as they are) */
	const TCHAR* const ErrorPlaceholder = TEXT("@@UE_WASM_ERROR_MESSAGE@@");
	const TCHAR* const CallStackPlaceholder = TEXT("@@UE_WASM_CALLSTACK@@");

	/** UTF-16 to UTF-8 into Dest, whole characters only, without allocating. Returns the bytes written; bOutTruncated (when
	 *  given) says whether Text did not fit */
	uint32 EncodeUtf8(const FString& Text, char* Dest, uint32 Capacity, bool* bOutTruncated = nullptr)
	{
		if (bOutTruncated)
		{
			*bOutTruncated = false;
		}
		uint32 Out = 0;
		const TCHAR* Src = *Text;
		const int32 Length = Text.Len();
		for (int32 Index = 0; Index < Length; ++Index)
		{
			uint32 Code = uint32(Src[Index]);
			if (Code >= 0xD800 && Code <= 0xDBFF && Index + 1 < Length && uint32(Src[Index + 1]) >= 0xDC00 && uint32(Src[Index + 1]) <= 0xDFFF)
			{
				Code = 0x10000 + ((Code - 0xD800) << 10) + (uint32(Src[++Index]) - 0xDC00);
			}
			else if (Code >= 0xD800 && Code <= 0xDFFF)
			{
				Code = 0xFFFD;
			}
			const uint32 Bytes = Code < 0x80 ? 1 : Code < 0x800 ? 2 : Code < 0x10000 ? 3 : 4;
			if (Out + Bytes > Capacity)
			{
				if (bOutTruncated)
				{
					*bOutTruncated = true;
				}
				break;
			}
			if (Bytes == 1)
			{
				Dest[Out++] = char(Code);
			}
			else
			{
				static const uint8 Lead[5] = { 0, 0, 0xC0, 0xE0, 0xF0 };
				for (uint32 Byte = Bytes; Byte-- > 1;)
				{
					Dest[Out + Byte] = char(0x80 | (Code & 0x3F));
					Code >>= 6;
				}
				Dest[Out] = char(Lead[Bytes] | Code);
				Out += Bytes;
			}
		}
		return Out;
	}

	/** The module's file name, as UBT names it (<Target>.wasm in Development, <Target>-Wasm-<Configuration>.wasm otherwise) */
	const FString& ModuleFileName()
	{
		static const FString Name = []()
		{
#ifdef UE_APP_NAME
			const FString App = TEXT(UE_APP_NAME);
#else
			const FString App = FApp::GetProjectName();
#endif
			const EBuildConfiguration Configuration = FApp::GetBuildConfiguration();
			return Configuration == EBuildConfiguration::Development ? App + TEXT(".wasm")
				: FString::Printf(TEXT("%s-Wasm-%s.wasm"), *App, LexToString(Configuration));
		}();
		return Name;
	}

#if WASM_CRASH_TEST
	void RegisterCrashTestFromCommandLine();
#endif

	bool NoCrashReports()
	{
		return FCommandLine::IsInitialized() && FParse::Param(FCommandLine::Get(), TEXT("nocrashreports"));
	}

	/** Ensures, at most four distinct ones per session (as the desktop's ensure reports): each becomes a non-fatal report the
	 *  page sends when the project asks for them (bCrashReportEnsures). The texts stay alive for the page's asynchronous read */
	FCriticalSection GEnsureLock;
	TArray<uint32> GEnsureCrcs;
	TArray<TArray<ANSICHAR>> GEnsureTexts;

	/** Whether the page reports ensures (Initialize reads its settings: an endpoint, ue-crash-ensures 1, consent always). An
	 *  ensure is captured only then: its context is serialized on the ensuring thread, as on other platforms, and a page that
	 *  does not send it should not pay for it */
	bool GEnsureReports = false;

	void OnEnsureFailed(const ANSICHAR* Expr, const ANSICHAR* File, int32 Line, const TCHAR* Msg, const TCHAR* CombinedErrorMsg)
	{
		if (!GEnsureReports || NoCrashReports() || FWasmStartup::IsNode() || CombinedErrorMsg == nullptr)
		{
			return;
		}
		const FString Message = FString(CombinedErrorMsg).Left(16 * 1024);
		const uint32 Crc = FCrc::StrCrc32(*Message);
		{
			FScopeLock Lock(&GEnsureLock);
			if (GEnsureCrcs.Contains(Crc) || GEnsureCrcs.Num() >= 4)
			{
				return;
			}
			GEnsureCrcs.Add(Crc);
		}
		FWasmCrashContext Context(ECrashContextType::Ensure, *Message);
		// this function, the delegate's broadcast and FDebug::EnsureFailed
		Context.CaptureWasmCallStack(3);
		const FString Xml = Context.SerializeForPage();
		const ANSICHAR* Text = nullptr;
		{
			FScopeLock Lock(&GEnsureLock);
			TArray<ANSICHAR>& Utf8 = GEnsureTexts.AddDefaulted_GetRef();
			Utf8.SetNumZeroed(Xml.Len() * 3 + 1);
			EncodeUtf8(Xml, Utf8.GetData(), uint32(Utf8.Num() - 1));
			Text = Utf8.GetData();
		}
		// The page's 'ue-ensure' event, as the page bridge's events (WasmPageBridge.cpp). The address as a double, as
		// WasmStartup.cpp does, so the same code serves wasm32 and wasm64
		MAIN_THREAD_ASYNC_EM_ASM({
			if (typeof window !== 'undefined' && window.dispatchEvent) window.dispatchEvent(new CustomEvent('ue-ensure', { detail: { context: UTF8ToString(Number($0)) } }));
		}, double(UPTRINT(Text)));
	}
}

// Error.stackTraceLimit: V8's 10 frames by default (Build/Link/wasm_crash.js raises it in every thread at start; again here, for
// a glue linked without it)
EM_JS(void, WasmCrashContext_DeepStacks, (), {
	if (typeof Error.stackTraceLimit == 'number' && Error.stackTraceLimit < 64) Error.stackTraceLimit = 64;
});

void FWasmCrashContext::CaptureWasmCallStack(int32 IgnoreCount)
{
	WasmCrashContext_DeepStacks();
	CallStack.Reset();
	CallStackText.Reset();
	// The stack as text (emscripten_get_callstack drops its own JavaScript frames): a 64 KB buffer from the heap, which after an
	// out-of-memory the backup pool has refilled
	constexpr int32 Capacity = 64 * 1024;
	TArray<ANSICHAR> Buffer;
	Buffer.SetNumZeroed(Capacity);
	emscripten_get_callstack(EM_LOG_JS_STACK | EM_LOG_NO_PATHS, Buffer.GetData(), Capacity);
	Buffer[Capacity - 1] = 0;

	// Each line is a JavaScript frame or a wasm frame. A wasm frame names its function index (wasm-function[N]) and, in
	// Chrome and Firefox, its byte offset in the module (:0x1a2b); Safari gives the index only. The innermost frames (the stack
	// walk, the crash path) and the JavaScript frames above the first wasm frame are left out
	const FString& Module = UE::Wasm::CrashReport::Private::ModuleFileName();
	FString Lines;
	int32 WasmFrames = 0;
	const ANSICHAR* Line = Buffer.GetData();
	while (*Line)
	{
		const ANSICHAR* End = Line;
		while (*End && *End != '\n')
		{
			++End;
		}
		// (UTF-8, as emscripten_get_callstack writes it)
		const FString Frame = FString(FUTF8ToTCHAR(Line, int32(End - Line))).TrimStartAndEnd();
		Line = *End ? End + 1 : End;
		if (Frame.IsEmpty() || Frame == TEXT("Error"))
		{
			continue;
		}
		const int32 Function = Frame.Find(TEXT("wasm-function["));
		const bool bWasm = Function != INDEX_NONE;
		if (bWasm)
		{
			// The module as the browser loaded it: the file name in the frame's URL ("<url>/<Game>.wasm:wasm-function[N]", or
			// "name@<Game>.wasm:..."), which is the staged file's; else (a module compiled from bytes: "wasm://wasm/<hash>:...")
			// the name UBT gives it
			const int32 Colon = Function - 1;
			int32 Start = Colon;
			while (Start > 0 && Frame[Start - 1] != TEXT('/') && Frame[Start - 1] != TEXT(' ') && Frame[Start - 1] != TEXT('(') && Frame[Start - 1] != TEXT('@'))
			{
				--Start;
			}
			const FString Named = Colon > 0 && Frame[Colon] == TEXT(':') ? Frame.Mid(Start, Colon - Start) : FString();
			if (WasmFrames++ < IgnoreCount)
			{
				continue;
			}
			const int32 Offset = Frame.Find(TEXT("]:0x"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Function);
			if (Offset != INDEX_NONE)
			{
				const uint64 CodeOffset = FCString::Strtoui64(*Frame + Offset + 4, nullptr, 16);
				CallStack.Emplace(Named.EndsWith(TEXT(".wasm")) ? Named : Module, 0, CodeOffset);
			}
		}
		else if (WasmFrames == 0)
		{
			continue;
		}
		Lines += Frame;
		Lines += LINE_TERMINATOR;
	}
	FGenericCrashContext::AppendEscapedXMLString(CallStackText, Lines.Left(96 * 1024));
}

FString FWasmCrashContext::SerializeForPage() const
{
	SerializeContentToBuffer();
	FString Xml = GetBuffer();
	const int32 Start = Xml.Find(TEXT("<CommandLine>"), ESearchCase::CaseSensitive);
	const int32 End = Start == INDEX_NONE ? INDEX_NONE : Xml.Find(TEXT("</CommandLine>"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start);
	if (End != INDEX_NONE)
	{
		const int32 Inner = Start + int32(FCString::Strlen(TEXT("<CommandLine>")));
		Xml = Xml.Left(Inner) + TEXT("[command line removed]") + Xml.Mid(End);
	}
	return Xml;
}

const TCHAR* FWasmCrashContext::GetCallstackProperty() const
{
	return *CallStackText;
}

bool FWasmCrashContext::ShouldIncludeInPortableCallStackHash(const FCrashStackFrame& Frame) const
{
	// Every portable frame CaptureWasmCallStack records is a frame of the game's module (the only code a wasm frame can be
	// in), whatever name the browser gave it; the page hashes its own portable frames the same way (wasm-play.js portableStack)
	return true;
}

void FWasmCrashContext::AddPlatformSpecificProperties() const
{
	AddCrashProperty(TEXT("Wasm.Module"), *UE::Wasm::CrashReport::Private::ModuleFileName());
	AddCrashProperty(TEXT("Wasm.Pointer64"), sizeof(void*) == 8 ? 1 : 0);
	if (bSessionTemplate)
	{
		return;
	}
	AddCrashProperty(TEXT("Wasm.CrashingThreadId"), FPlatformTLS::GetCurrentThreadId());
	AddCrashProperty(TEXT("Wasm.IsGameThread"), IsInGameThread() ? 1 : 0);
	AddCrashProperty(TEXT("Wasm.IsOutOfMemory"), FPlatformMemory::bIsOOM ? 1 : 0);
	AddCrashProperty(TEXT("Wasm.HeapBytes"), uint64(emscripten_get_heap_size()));
	AddCrashProperty(TEXT("Wasm.HeapMaxBytes"), uint64(emscripten_get_heap_max()));
}

namespace UE::Wasm::CrashReport
{
	void Initialize()
	{
		using namespace Private;
		if (FWasmStartup::IsNode())
		{
			return;
		}
		GBlock.Words[Version] = BlockVersion;
		GBlock.Words[Flags] = NoCrashReports() ? 1 : 0;
		__atomic_store_n(&GBlock.Words[Magic], BlockMagic, __ATOMIC_RELEASE);
		// Module.ueCrash: the block's address and a reader over the module's memory as it is when the page reads it (it may have
		// grown since; the page reads it after the module stopped, when the views the page holds may be stale)
		MAIN_THREAD_ASYNC_EM_ASM({
			var Base = Number($0);
			// (in parentheses: the object's commas would split the macro's argument)
			Module['ueCrash'] = ({
				base: Base, context: Base + 32, contextCapacity: $1, session: Base + 32 + $1, sessionCapacity: $2,
				started: performance.now(),   // the engine's start, for the uptime of a context the page completes
				words: function() { return new Int32Array(wasmMemory.buffer, Base, 8); },
				bytes: function(Offset, Length) { return new Uint8Array(wasmMemory.buffer, Offset, Length).slice(); }
			});
		}, double(UPTRINT(&GBlock)), ContextCapacity, SessionCapacity);
		// The page's ensure settings (Build/Template/index.html), read once from the main thread's document
		GEnsureReports = MAIN_THREAD_EM_ASM_INT({
			if (typeof document === 'undefined') return 0;
			var Meta = function(Name) { var Element = document.getElementsByName(Name)[0]; return Element ? String(Element.content) : String(); };
			return Meta('ue-crash-url') && Meta('ue-crash-ensures') === '1' && Meta('ue-crash-consent') === 'always' ? 1 : 0;
		}) != 0;
		FCoreDelegates::OnEnsureFailed.AddStatic(&OnEnsureFailed);
		FCoreDelegates::OnFEngineLoopInitComplete.AddStatic(&UpdateSessionTemplate);
#if WASM_CRASH_TEST
		RegisterCrashTestFromCommandLine();
#endif
	}

	void UpdateSessionTemplate()
	{
		using namespace Private;
		if (__atomic_load_n(&GBlock.Words[Magic], __ATOMIC_ACQUIRE) != BlockMagic || __atomic_load_n(&GBlock.Words[State], __ATOMIC_ACQUIRE) != 0)
		{
			return;
		}
		FWasmCrashContext Context(ECrashContextType::Crash, ErrorPlaceholder);
		Context.SetSessionTemplate(CallStackPlaceholder);
		const FString Xml = Context.SerializeForPage();
		const uint32 Sequence = __atomic_load_n(&GBlock.Words[SessionSequence], __ATOMIC_RELAXED);
		__atomic_store_n(&GBlock.Words[SessionSequence], Sequence + 1, __ATOMIC_RELEASE);
		bool bTruncated = false;
		const uint32 Bytes = EncodeUtf8(Xml, GBlock.Session, SessionCapacity, &bTruncated);
		// (a template cut short is no XML: the page then builds its minimal context instead)
		__atomic_store_n(&GBlock.Words[SessionBytes], bTruncated ? 0u : Bytes, __ATOMIC_RELAXED);
		__atomic_store_n(&GBlock.Words[SessionSequence], Sequence + 2, __ATOMIC_RELEASE);
	}

	void WriteFatalContext(const TCHAR* ErrorMessage, int32 IgnoreFrames)
	{
		using namespace Private;
		uint32 Expected = 0;
		if (__atomic_load_n(&GBlock.Words[Magic], __ATOMIC_ACQUIRE) != BlockMagic
			|| !__atomic_compare_exchange_n(&GBlock.Words[State], &Expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		{
			return;
		}
		// After an out-of-memory the generic handler freed the backup pool and logged the fatal error that brought us here
		const ECrashContextType Type = FPlatformMemory::bIsOOM ? ECrashContextType::OutOfMemory
			: GIsGPUCrashed ? ECrashContextType::GPUCrash : ECrashContextType::Assert;
		const FString Message = FString(ErrorMessage ? ErrorMessage : TEXT("")).Left(16 * 1024);
		// The memory stats as they are now (an out-of-memory's included), as the desktop crash handlers set them
		FGenericCrashContext::SetMemoryStats(FPlatformMemory::GetStats());
		FWasmCrashContext Context(Type, *Message);
		Context.CaptureWasmCallStack(IgnoreFrames + 2);   // + this function and the stack capture
		FString Xml = Context.SerializeForPage();
		bool bTruncated = false;
		uint32 Bytes = EncodeUtf8(Xml, GBlock.Context, ContextCapacity, &bTruncated);
		bool bCut = false;
		if (bTruncated)
		{
			// Too large for the block (the engine and game data, the plugin list): the head is kept up to the platform properties
			// (the runtime properties hold the type, the message and both call stacks), closed again so it stays XML, and marked
			// with the full context's length in Wasm.ContextTruncated
			const int32 Cut = Xml.Find(TEXT("</PlatformProperties>"), ESearchCase::CaseSensitive);
			if (Cut != INDEX_NONE)
			{
				Xml = Xml.Left(Cut) + FString::Printf(TEXT("<Wasm.ContextTruncated>%d</Wasm.ContextTruncated>\n</PlatformProperties>\n</FGenericCrashContext>\n"), Xml.Len());
				Bytes = EncodeUtf8(Xml, GBlock.Context, ContextCapacity, &bTruncated);
				bCut = !bTruncated;
			}
		}
		GBlock.Words[ThreadId] = FPlatformTLS::GetCurrentThreadId();
		// A head that still does not fit is no XML: it is published empty, and the page completes the session template from the stack
		__atomic_store_n(&GBlock.Words[ContextBytes], bTruncated ? 0u : Bytes, __ATOMIC_RELAXED);
		__atomic_store_n(&GBlock.Words[State], 2u, __ATOMIC_RELEASE);
		// For the log and the harness only: the page reads the block when the module stops, whether or not this line arrives
		emscripten_err(bTruncated ? "UE_CRASH_CONTEXT too large for the crash block: the page completes the session template"
			: bCut ? "UE_CRASH_CONTEXT ready (truncated: no engine or game data)" : "UE_CRASH_CONTEXT ready");
	}
}

#if WASM_CRASH_TEST
#include "Async/Async.h"
#include "Containers/Ticker.h"

namespace UE::Wasm::CrashReport::Private
{
	EM_JS(void, WasmCrashTest_JsAbort, (), {
		abort('UE crash test: an abort from JavaScript');
	});

	/** One forced crash: what a crash report must survive (Docs/CrashReporting.md "Testing") */
	void ForceCrash(const FString& Kind)
	{
		UE_LOGF(LogCore, Warning, "wasm.CrashTest: %ls on thread %u%ls", *Kind, FPlatformTLS::GetCurrentThreadId(), IsInGameThread() ? TEXT(" (game thread)") : TEXT(""));
		if (GLog)
		{
			GLog->Flush();
		}
		if (Kind == TEXT("check"))
		{
			check(!"wasm.CrashTest: a check() failure at your request");
		}
		else if (Kind == TEXT("fatal"))
		{
			UE_LOGF(LogCore, Fatal, "wasm.CrashTest: a fatal log at your request");
		}
		else if (Kind == TEXT("ensure"))
		{
			ensureMsgf(false, TEXT("wasm.CrashTest: an ensure at your request"));
		}
		else if (Kind == TEXT("trap"))
		{
			__builtin_trap();
		}
		else if (Kind == TEXT("nullwrite"))
		{
			// Address 0 is ordinary linear memory in WebAssembly: this write does not trap (it corrupts the bottom of the memory)
			*reinterpret_cast<volatile int32*>(UPTRINT(0)) = 0x1234;
			UE_LOGF(LogCore, Warning, "wasm.CrashTest: the null write did not trap (address 0 is linear memory in WebAssembly)");
		}
		else if (Kind == TEXT("nullcall"))
		{
			void (* volatile Function)() = nullptr;
			Function();
		}
		else if (Kind == TEXT("oob"))
		{
			// A write past the end of the linear memory traps (memory access out of bounds)
			*reinterpret_cast<volatile int32*>(UPTRINT(emscripten_get_heap_max()) + 4096) = 1;
		}
		else if (Kind == TEXT("abort"))
		{
			abort();
		}
		else if (Kind == TEXT("jsabort"))
		{
			WasmCrashTest_JsAbort();
		}
		else if (Kind == TEXT("oom"))
		{
			for (;;)
			{
				void* Block = FMemory::Malloc(64 * 1024 * 1024);
				FMemory::Memset(Block, 1, 64 * 1024 * 1024);
			}
		}
		else
		{
			UE_LOGF(LogCore, Warning, "wasm.CrashTest: unknown kind '%ls' (check, fatal, ensure, trap, nullwrite, nullcall, oob, abort, jsabort, oom)", *Kind);
		}
	}

	void CrashTestCommand(const TArray<FString>& Args)
	{
		const FString Kind = Args.Num() > 0 ? Args[0].ToLower() : FString(TEXT("check"));
		const FString Thread = Args.Num() > 1 ? Args[1].ToLower() : FString(TEXT("game"));
		if (Thread == TEXT("worker"))
		{
			AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [Kind]() { ForceCrash(Kind); });
		}
		else if (Thread == TEXT("main"))
		{
			// The browser's main thread (the WebGPU executor): no engine thread, so only traps and aborts are meaningful there
			static FString MainKind;
			MainKind = Kind;
#if UE_WASM_NO_PTHREAD
			ForceCrash(MainKind);
#else
			emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void*) { ForceCrash(MainKind); }, nullptr);
#endif
		}
		else
		{
			ForceCrash(Kind);
		}
	}

	FAutoConsoleCommand GCrashTestCommand(TEXT("wasm.CrashTest"),
		TEXT("Forces a crash to test crash reports: wasm.CrashTest <check|fatal|ensure|trap|nullwrite|nullcall|oob|abort|jsabort|oom> [game|worker|main]"),
		FConsoleCommandWithArgsDelegate::CreateStatic(&CrashTestCommand));

	/** -WasmCrashTest=<kind>[,<thread>][,<seconds>]: the same crash, that many seconds (default 5) after the engine started, for
	 *  a build without a console or the page's exec hook (Shipping with WASM_CRASH_TEST). Initialize registers it */
	void RegisterCrashTestFromCommandLine()
	{
		FCoreDelegates::OnFEngineLoopInitComplete.AddLambda([]()
		{
			FString Value;
			if (!FParse::Value(FCommandLine::Get(), TEXT("-WasmCrashTest="), Value, false))
			{
				return;
			}
			TArray<FString> Args;
			Value.ParseIntoArray(Args, TEXT(","));
			const float Delay = Args.Num() > 2 ? FCString::Atof(*Args[2]) : 5.0f;
			Args.SetNum(FMath::Min(Args.Num(), 2));
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([Args](float)
			{
				CrashTestCommand(Args);
				return false;
			}), Delay);
		});
	}
}
#endif
