// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "HAL/Platform.h"

/**
 * Android Dynamic Performance Framework (ADPF) performance hint session and
 * Android GameManager state/mode bridge.
 *
 * Dynamically resolves APerformanceHint_* (API 31 / 34 / 35) from libandroid.so
 * via dlsym so a single universal APK exploits modern OS EAS/DVFS steering on
 * Android 12-15+ while remaining a clean no-op on Android 11 and below.
 */
struct FAndroidPlatformPerformanceHint
{
	enum class EThreadRole : uint8
	{
		GameThread = 0,
		RenderThread = 1,
		RHIThread = 2,
		Count = 3
	};

	/** Mirrors android.app.GameManager GAME_MODE_* constants (API 31+). */
	enum class EGameMode : int32
	{
		Unsupported = 0,
		Standard = 1,
		Performance = 2,
		Battery = 3,
		Custom = 4
	};

	/** Mirrors android.app.GameState MODE_* constants (API 33+). */
	enum class EGameStateMode : int32
	{
		Unknown = 0,
		None = 1,
		GameplayInterruptible = 2,
		GameplayUninterruptible = 3,
		Content = 4
	};

	/** Initializes lifecycle hooks and dynamic NDK symbol resolution. Safe to call multiple times. */
	static CORE_API void Init();

	/** Closes any active ADPF session and releases resources cleanly. */
	static CORE_API void Shutdown();

	/** Registers the calling thread's kernel TID (gettid) under the given frame-critical role. */
	static CORE_API void RegisterCurrentThread(EThreadRole Role);

	/** Removes a thread role (must be called before the thread exits to avoid stale TIDs). */
	static CORE_API void UnregisterThread(EThreadRole Role);

	/** Disables ADPF session reporting when an external XR runtime (e.g. Meta Quest OpenXR) owns perf hints. */
	static CORE_API void SetDisabledForXR(bool bInDisabledForXR);

	/** Hints Android 15+ (API 35) EAS scheduler to prefer power efficiency for the session's threads. */
	static CORE_API void SetPreferPowerEfficiency(bool bPreferPowerEfficiency);

	/**
	 * Reports active per-frame CPU and optional GPU work duration to Android's ADPF governor.
	 * Timestamps and durations are in nanoseconds using CLOCK_MONOTONIC.
	 * Pass ActualGpuNanos == 0 when GPU timestamp queries are unavailable.
	 */
	static CORE_API void ReportFrameWork(
		int64 WorkStartMonoNanos,
		int64 ActualCpuNanos,
		int64 ActualGpuNanos,
		int64 TargetFrameNanos);

	/** Returns current CLOCK_MONOTONIC timestamp in nanoseconds. */
	static CORE_API int64 GetMonotonicTimeNanos();

	/** Returns true when an ADPF hint session is currently active and accepting reports. */
	static CORE_API bool IsSessionActive();

	/** Returns the Android GameManager mode (API 31+), or Unsupported on older OS / embedded builds. */
	static CORE_API EGameMode GetGameMode();

	/**
	 * Notifies Android GameManager of loading vs active gameplay state (API 33+).
	 * Setting bIsLoading=true lets the OS temporarily boost CPU clocks during map/PSO loads.
	 */
	static CORE_API void SetGameState(bool bIsLoading, EGameStateMode Mode = EGameStateMode::GameplayInterruptible);
};
