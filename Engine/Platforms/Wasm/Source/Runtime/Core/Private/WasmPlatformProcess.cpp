// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Process functions on Wasm.
// Layout under WasmFS (mounted by WasmStartup.cpp before main runs UE): the staged build's root is "/", so the base
// directory is /<Project>/Binaries/Wasm/ and RootDir resolves to "/". Saved data lives in /<Project>/Saved (OPFS).

#include "WasmPlatformProcess.h"
#include "Async/Fundamental/Oversubscription.h"
#include "Containers/StringConv.h"
#include "CoreGlobals.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PThreadEvent.h"
#include "HAL/PThreadRunnableThread.h"
#include "Misc/CString.h"
#include "Misc/CoreDelegates.h"
#include <emscripten/emscripten.h>
#include <emscripten/threading.h>
#include <stdio.h>

#ifndef UE_WASM_PROJECT_NAME
	#define UE_WASM_PROJECT_NAME UnrealGame
#endif

namespace
{
	#define WASM_PROCESS_TEXT(x) TEXT(x)

	/** The project ResolveProjectName found in main, in UTF-8 for the mount and in TCHARs for the directories below (empty
	 *  before main, and when it falls back to the compiled name) */
	ANSICHAR GRuntimeProjectNameAnsi[256] = {};
	TCHAR GRuntimeProjectName[128] = {};
	/** Bumped when ResolveProjectName sets the project name, so the cached directories below are made again */
	int32 GProjectNameGeneration = 0;

	const TCHAR* ProjectName()
	{
		return GRuntimeProjectName[0] ? GRuntimeProjectName : WASM_PROCESS_TEXT(UE_STRINGIZE(UE_WASM_PROJECT_NAME));
	}

	/**
	 * Makes the Length UTF-8 bytes at Name the project's name. The game's own name only has to be one path component; a name
	 * from the page's -project= argument must also be only ASCII letters, digits, '_' and '-'.
	 */
	bool SetRuntimeProjectName(const ANSICHAR* Name, int32 Length, bool bFromArgument)
	{
		bool bValid = Length > 0 && Length < int32(UE_ARRAY_COUNT(GRuntimeProjectNameAnsi))
			&& !(Name[0] == '.' && (Length == 1 || (Length == 2 && Name[1] == '.')));
		for (int32 Index = 0; bValid && Index < Length; ++Index)
		{
			const ANSICHAR Char = Name[Index];
			bValid = bFromArgument
				? (Char >= '0' && Char <= '9') || (Char >= 'A' && Char <= 'Z') || (Char >= 'a' && Char <= 'z') || Char == '_' || Char == '-'
				: Char != '/' && Char != '\\' && Char != 0;
		}
		if (!bValid)
		{
			return false;
		}
		FUTF8ToTCHAR Wide(Name, Length);
		if (Wide.Length() >= int32(UE_ARRAY_COUNT(GRuntimeProjectName)))
		{
			return false;
		}
		for (int32 Index = 0; Index < Length; ++Index)
		{
			GRuntimeProjectNameAnsi[Index] = Name[Index];
		}
		GRuntimeProjectNameAnsi[Length] = 0;
		for (int32 Index = 0; Index < Wide.Length(); ++Index)
		{
			GRuntimeProjectName[Index] = Wide.Get()[Index];
		}
		GRuntimeProjectName[Wide.Length()] = 0;
		++GProjectNameGeneration;
		return true;
	}

	/** A pthread with no priority (browsers have none) and a 1 MiB default stack */
	class FRunnableThreadWasm final : public FRunnableThreadPThread
	{
		virtual int GetDefaultStackSize() override
		{
			return 1024 * 1024;
		}

		virtual void SetThreadPriority(pthread_t InThread, EThreadPriority NewPriority) override
		{
		}

		virtual int32 TranslateThreadPriority(EThreadPriority Priority) override
		{
			return 0;
		}

	public:
		virtual ~FRunnableThreadWasm() override
		{
			// As FRunnableThreadUnix: clean up from the most derived class, so PostRun overrides still apply
			FRunnableThreadPThread_DestructorBody();
		}
	};
}

const ANSICHAR* FWasmPlatformProcess::ResolveProjectName(int32 ArgC, ANSICHAR* ArgV[])
{
	// The name the game's primary module defines (GInternalProjectName: constant-initialized, so it holds the game's name before
	// main; PreInit changes at most its case). FApp::GetProjectName() returns it, and without a -project= argument FPaths builds
	// Saved from it. Not UE_WASM_PROJECT_NAME: that is compiled into Core, and an installed engine compiles Core once, for its
	// own UnrealGame, and links that Core into every game built with it
	if (GInternalProjectName[0])
	{
		FTCHARToUTF8 Name(GInternalProjectName);
		if (SetRuntimeProjectName((const ANSICHAR*)Name.Get(), Name.Length(), false))
		{
			return GRuntimeProjectNameAnsi;
		}
		printf("LogWasm: Warning: the project name %s is not one path component; Saved follows -project= or the compiled name\n", (const ANSICHAR*)Name.Get());
	}
	// The engine's UnrealGame has no name of its own and runs a Blueprint-only project: the page passes the stage's
	// -project=../../../<P>/<P>.uproject
	for (int32 Index = 1; Index < ArgC; ++Index)
	{
		const ANSICHAR* Path = ArgV[Index];
		if (FCStringAnsi::Strnicmp(Path, "-project=", 9) == 0)
		{
			Path += 9;
		}
		const int32 Length = FCStringAnsi::Strlen(Path);
		if (Length <= 9 || FCStringAnsi::Stricmp(Path + Length - 9, ".uproject") != 0)
		{
			continue;
		}
		const ANSICHAR* End = Path + Length - 9;
		const ANSICHAR* Start = End;
		while (Start > Path && Start[-1] != '/' && Start[-1] != '\\' && Start[-1] != '"')
		{
			--Start;
		}
		if (SetRuntimeProjectName(Start, int32(End - Start), true))
		{
			return GRuntimeProjectNameAnsi;
		}
	}
	return UE_STRINGIZE(UE_WASM_PROJECT_NAME);
}

const TCHAR* FWasmPlatformProcess::BaseDir()
{
	static TCHAR Result[512] = {};
	static int32 Built = -1;
	if (Built != GProjectNameGeneration)
	{
		Built = GProjectNameGeneration;
		FCString::Snprintf(Result, UE_ARRAY_COUNT(Result), TEXT("/%s/Binaries/Wasm/"), ProjectName());
	}
	return Result;
}

const TCHAR* FWasmPlatformProcess::UserDir()
{
	static TCHAR Result[512] = {};
	static int32 Built = -1;
	if (Built != GProjectNameGeneration)
	{
		Built = GProjectNameGeneration;
		FCString::Snprintf(Result, UE_ARRAY_COUNT(Result), TEXT("/%s/Saved/User/"), ProjectName());
	}
	return Result;
}

const TCHAR* FWasmPlatformProcess::UserSettingsDir()
{
	return UserDir();
}

const TCHAR* FWasmPlatformProcess::UserTempDir()
{
	return TEXT("/tmp/");
}

const TCHAR* FWasmPlatformProcess::UserHomeDir()
{
	return UserDir();
}

const TCHAR* FWasmPlatformProcess::ApplicationSettingsDir()
{
	static TCHAR Result[512] = {};
	static int32 Built = -1;
	if (Built != GProjectNameGeneration)
	{
		Built = GProjectNameGeneration;
		FCString::Snprintf(Result, UE_ARRAY_COUNT(Result), TEXT("/%s/Saved/Settings/"), ProjectName());
	}
	return Result;
}

const TCHAR* FWasmPlatformProcess::ComputerName()
{
	return TEXT("Browser");
}

const TCHAR* FWasmPlatformProcess::UserName(bool bOnlyAlphaNumeric)
{
	return TEXT("WebPlayer");
}

const TCHAR* FWasmPlatformProcess::ExecutablePath()
{
	static TCHAR Result[512] = {};
	static int32 Built = -1;
	if (Built != GProjectNameGeneration)
	{
		Built = GProjectNameGeneration;
		FCString::Snprintf(Result, UE_ARRAY_COUNT(Result), TEXT("%s%s.js"), BaseDir(), ProjectName());
	}
	return Result;
}

const TCHAR* FWasmPlatformProcess::ExecutableName(bool bRemoveExtension)
{
	static TCHAR WithExtension[256] = {};
	static int32 Built = -1;
	if (Built != GProjectNameGeneration)
	{
		Built = GProjectNameGeneration;
		FCString::Snprintf(WithExtension, UE_ARRAY_COUNT(WithExtension), TEXT("%s.js"), ProjectName());
	}
	return bRemoveExtension ? ProjectName() : WithExtension;
}

bool FWasmPlatformProcess::ShouldSaveToUserDir()
{
	return false;
}

uint32 FWasmPlatformProcess::GetCurrentProcessId()
{
	return 1;
}

uint32 FWasmPlatformProcess::GetCurrentCoreNumber()
{
	return 0;
}

void FWasmPlatformProcess::SetThreadAffinityMask(uint64 AffinityMask)
{
}

void FWasmPlatformProcess::SetThreadName(const TCHAR* ThreadName)
{
#if !UE_WASM_NO_PTHREAD
	// Names a worker in the browser's devtools
	emscripten_set_thread_name(pthread_self(), TCHAR_TO_UTF8(ThreadName));
#else
	(void)ThreadName;
#endif
}

FRunnableThread* FWasmPlatformProcess::CreateRunnableThread()
{
#if UE_WASM_NO_PTHREAD
	return nullptr;
#else
	return new FRunnableThreadWasm();
#endif
}

bool FWasmPlatformProcess::IsApplicationRunning(const TCHAR* ProcName)
{
	return false;
}

bool FWasmPlatformProcess::IsProcRunning(FProcHandle& ProcessHandle)
{
	return false;
}

namespace
{
	// Open the URL in a new tab from the browser's main thread. A browser allows window.open only
	// with the page's transient user activation (Chrome: about 5 s after a click or key press), which the game's click on a
	// button gives, so the call is made synchronously on the main thread while that activation lasts. When the browser blocks
	// the tab (window.open returns null), the page gets a `ue-open-url` event with { url, blocked: true } and shows its own
	// link (the end card's fallback). Only http and https URLs open. Returns 1 opened, 2 blocked (event sent), 0 refused.
	bool IsWebUrl(const FString& Url)
	{
		return Url.StartsWith(TEXT("https://"), ESearchCase::IgnoreCase) || Url.StartsWith(TEXT("http://"), ESearchCase::IgnoreCase);
	}

	/** Whether the URL's authority (between "://" and the first '/', '?', '#' or backslash) has user info, "user:password@host" */
	bool HasUserInfo(const FString& Url)
	{
		const int32 Start = Url.Find(TEXT("://"));
		if (Start == INDEX_NONE)
		{
			return false;
		}
		for (int32 Index = Start + 3; Index < Url.Len(); ++Index)
		{
			const TCHAR Char = Url[Index];
			if (Char == TEXT('/') || Char == TEXT('?') || Char == TEXT('#') || Char == TEXT('\\'))
			{
				return false;
			}
			if (Char == TEXT('@'))
			{
				return true;
			}
		}
		return false;
	}
}

void FWasmPlatformProcess::LaunchURL(const TCHAR* URL, const TCHAR* Parms, FString* Error)
{
	FString Url = URL ? FString(URL) : FString();
	if (Parms && *Parms)
	{
		Url += Url.Contains(TEXT("?")) ? TEXT("&") : TEXT("?");
		Url += Parms;
	}
	if (!IsWebUrl(Url))
	{
		if (Error)
		{
			*Error = TEXT("Only http and https URLs open in the browser build");
		}
		return;
	}
	// A domain filter reads the host up to the first ':', where the browser reads what comes before an '@' as user info and opens
	// the host after it ("https://allowed.example:443@other.example/" opens other.example), so a URL with user info is refused
	if (HasUserInfo(Url))
	{
		if (Error)
		{
			*Error = TEXT("A URL with user info (user:password@) does not open in the browser build");
		}
		return;
	}
	// as on the other platforms: a project's ShouldLaunchUrl (its allowed domains, for one) decides
	if (FCoreDelegates::ShouldLaunchUrl.IsBound() && !FCoreDelegates::ShouldLaunchUrl.Execute(*Url))
	{
		if (Error)
		{
			*Error = TEXT("LaunchURL cancelled by delegate");
		}
		return;
	}
	const int Result = MAIN_THREAD_EM_ASM_INT({
		var url = UTF8ToString($0);
		var w = null;
		try { w = window.open(url, '_blank'); } catch (e) { w = null; }
		if (w) { try { w.opener = null; } catch (e) {} return 1; }
		try { window.dispatchEvent(new CustomEvent('ue-open-url', { detail: { url: url, blocked: true } })); } catch (e) {}
		return 2;
	}, TCHAR_TO_UTF8(*Url));
	if (Result != 1 && Error)
	{
		*Error = TEXT("The browser blocked the new tab; the page shows the link instead (ue-open-url)");
	}
}

bool FWasmPlatformProcess::CanLaunchURL(const TCHAR* URL)
{
	return URL && IsWebUrl(FString(URL));
}

void* FWasmPlatformProcess::GetDllHandle(const TCHAR* Filename)
{
	return nullptr;
}

void FWasmPlatformProcess::FreeDllHandle(void* DllHandle)
{
}

void* FWasmPlatformProcess::GetDllExport(void* DllHandle, const TCHAR* ProcName)
{
	return nullptr;
}

const TCHAR* FWasmPlatformProcess::GetModulePrefix()
{
	return TEXT("");
}

const TCHAR* FWasmPlatformProcess::GetModuleExtension()
{
	return TEXT("wasm");
}

const TCHAR* FWasmPlatformProcess::GetBinariesSubdirectory()
{
	return TEXT("Wasm");
}

bool FWasmPlatformProcess::SupportsMultithreading()
{
#if UE_WASM_NO_PTHREAD
	return false;
#else
	// -nothreading for iOS Safari, which copies the module's data and table into every pthread and kills the tab at about 7
	return FGenericPlatformProcess::SupportsMultithreading();
#endif
}

// UE-411827: FPThreadEvent::Wait opens a task worker's oversubscription scope while it holds the event mutex. On Wasm that
// scope can start a standby thread past Emscripten's pthread pool, whose new Worker only the browser main thread can load,
// while the main thread waits for this mutex in Trigger, and the page freezes. Every pthread platform has this lock order,
// but only on Wasm can the started thread depend on a thread blocked on the event mutex; elsewhere Trigger callers stall
// briefly at most, so the fix for every platform (opening the scope before the lock, as FEventWin::Wait does) is left to Core.
// FWasmEvent polls the event first and opens the scope, with no lock held, only when the poll finds the event untriggered and
// the thread can oversubscribe; the base's own scopes are switched off for that wait.
// - The poll's answer can be stale by the time the base takes its lock: a trigger that lands while the scope opens still
//   ends the wait at once, after the scope has opened and may have woken or started a standby thread.
// - The waiter isn't counted in WaitingThreads while the scope opens (the members are private). That is stock's window
//   between entering Wait and taking the lock, made longer; pooled events are never destroyed under a waiter.
// - The time the scope takes to open isn't counted in a timed wait. The poll is a wait of 0, which records no CSV wait, and
//   it passes true for bIgnoreThreadIdleStats, so it records no idle time; in stats or named-event builds it adds one short
//   event-wait sample.
// - FOversubscriptionTls and FOversubscriptionAllowedScope are in LowLevelTasks::Private; this file is in the Core module.
class FWasmEvent final : public FPThreadEvent
{
public:
	virtual bool Wait(uint32 WaitTime, const bool bIgnoreThreadIdleStats = false) override
	{
		if (WaitTime == 0 || !LowLevelTasks::Private::FOversubscriptionTls::IsOversubscriptionAllowed())
		{
			return FPThreadEvent::Wait(WaitTime, bIgnoreThreadIdleStats); // a poll, or no scope can open: stock
		}
		if (FPThreadEvent::Wait(0, true)) // the poll: a wait of 0 that passes true, so it records no idle time
		{
			return true; // already triggered: no scope, as in stock
		}
		LowLevelTasks::FOversubscriptionScope OversubscriptionScope; // opened with no lock held
		LowLevelTasks::Private::FOversubscriptionAllowedScope NoScopeUnderLock(false); // destroyed first, restores the flag
		return FPThreadEvent::Wait(WaitTime, bIgnoreThreadIdleStats);
	}
};

void FWasmPlatformProcess::SleepInfinite()
{
#if UE_WASM_NO_PTHREAD
	// Single-threaded browser main thread cannot block infinitely on POSIX pause() (which also drags in __syscall_poll/$FS).
	__builtin_trap();
#else
	FGenericPlatformProcess::SleepInfinite();
#endif
}

FEvent* FWasmPlatformProcess::CreateSynchEvent(bool bIsManualReset)
{
	// Real events even with -nothreading: the engine runs on a pthread and waits on the browser main thread (WebGPU, page calls)
	FEvent* Event = new FWasmEvent();
	// the platform's event factory (as FWindowsPlatformProcess::CreateSynchEvent): FEvent::Create is deprecated only for callers
	// outside the event pool
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const bool bCreated = Event->Create(bIsManualReset);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	if (!bCreated)
	{
		delete Event;
		Event = nullptr;
	}
	return Event;
}
