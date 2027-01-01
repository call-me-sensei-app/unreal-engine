// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Process functions on Wasm. One process per page: no DLLs, child processes or pipes.
// Threads are pthreads (the generic FRunnableThreadPThread through PLATFORM_USE_PTHREADS) with no priority or affinity.
// The file system layout under WasmFS: /<Project>/Binaries/Wasm is the base directory, /<Project>/Saved is OPFS-backed.

#pragma once

#include "CoreTypes.h"
#include "GenericPlatform/GenericPlatformProcess.h"
#include "WasmSystemIncludes.h"

class FRunnableThread;

struct FProcHandle : public TProcHandle<void*, nullptr>
{
public:
	UE_FORCEINLINE_HINT constexpr FProcHandle()
		: TProcHandle()
	{
	}

	UE_FORCEINLINE_HINT explicit FProcHandle(HandleType Other)
		: TProcHandle(Other)
	{
	}
};

struct FWasmPlatformProcess : public FGenericPlatformProcess
{
	/** The spin-loop pause: WebAssembly has no pause instruction (the generic one calls unimplemented()) */
	static inline void Yield()
	{
	}

	/**
	 * The project the game runs, for main() before the file systems mount: the name the binary was built for, or, for the
	 * engine's UnrealGame (a Blueprint-only project), the project that -project=<path>.uproject names. The directories
	 * below (base, Saved, user) follow it.
	 */
	static CORE_API const ANSICHAR* ResolveProjectName(int32 ArgC, ANSICHAR* ArgV[]);

	static CORE_API const TCHAR* BaseDir();
	static CORE_API const TCHAR* UserDir();
	static CORE_API const TCHAR* UserSettingsDir();
	static CORE_API const TCHAR* UserTempDir();
	static CORE_API const TCHAR* UserHomeDir();
	static CORE_API const TCHAR* ApplicationSettingsDir();
	static CORE_API const TCHAR* ComputerName();
	static CORE_API const TCHAR* UserName(bool bOnlyAlphaNumeric = true);
	static CORE_API const TCHAR* ExecutablePath();
	static CORE_API const TCHAR* ExecutableName(bool bRemoveExtension = true);
	static CORE_API bool ShouldSaveToUserDir();
	static CORE_API uint32 GetCurrentProcessId();
	static CORE_API uint32 GetCurrentCoreNumber();
	static CORE_API void SetThreadAffinityMask(uint64 AffinityMask);
	static CORE_API void SetThreadName(const TCHAR* ThreadName);
	static CORE_API FRunnableThread* CreateRunnableThread();
	static CORE_API bool IsApplicationRunning(const TCHAR* ProcName);
	static bool IsApplicationRunning(uint32 ProcessId) { return ProcessId == 1; }
	static CORE_API bool IsProcRunning(FProcHandle& ProcessHandle);
	static CORE_API void LaunchURL(const TCHAR* URL, const TCHAR* Parms, FString* Error);
	static CORE_API bool CanLaunchURL(const TCHAR* URL);
	static CORE_API void* GetDllHandle(const TCHAR* Filename);
	static CORE_API void FreeDllHandle(void* DllHandle);
	static CORE_API void* GetDllExport(void* DllHandle, const TCHAR* ProcName);
	static CORE_API const TCHAR* GetModulePrefix();
	static CORE_API const TCHAR* GetModuleExtension();
	static CORE_API const TCHAR* GetBinariesSubdirectory();
	static CORE_API bool SupportsMultithreading();
	[[noreturn]] static CORE_API void SleepInfinite();
	static CORE_API FEvent* CreateSynchEvent(bool bIsManualReset = false);
};

typedef FWasmPlatformProcess FPlatformProcess;
