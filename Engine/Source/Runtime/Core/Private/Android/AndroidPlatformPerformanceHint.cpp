// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	AndroidPlatformPerformanceHint.cpp: Android ADPF & GameManager bridge.
=============================================================================*/

#include "Android/AndroidPlatformPerformanceHint.h"

#if PLATFORM_ANDROID

#include "Android/AndroidPlatformMisc.h"
#include "CoreGlobals.h"
#include "HAL/CriticalSection.h"
#include "HAL/IConsoleManager.h"
#include "Logging/LogMacros.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CoreDelegates.h"
#include "Misc/ScopeLock.h"

#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
#include "Android/AndroidJavaEnv.h"
#endif

#include <android/api-level.h>
#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

DEFINE_LOG_CATEGORY_STATIC(LogAndroidPerformanceHint, Log, All);

namespace
{
	// Opaque NDK ADPF types (frozen ABI in <android/performance_hint.h>)
	struct APerformanceHintManager;
	struct APerformanceHintSession;
	struct AWorkDuration;

	// API 31+
	using PFN_APerformanceHint_getManager = APerformanceHintManager* (*)();
	using PFN_APerformanceHint_createSession = APerformanceHintSession* (*)(APerformanceHintManager*, const int32_t*, size_t, int64_t);
	using PFN_APerformanceHint_getPreferredUpdateRateNanos = int64_t (*)(APerformanceHintManager*);
	using PFN_APerformanceHint_updateTargetWorkDuration = int (*)(APerformanceHintSession*, int64_t);
	using PFN_APerformanceHint_reportActualWorkDuration = int (*)(APerformanceHintSession*, int64_t);
	using PFN_APerformanceHint_closeSession = void (*)(APerformanceHintSession*);

	// API 34+
	using PFN_APerformanceHint_setThreads = int (*)(APerformanceHintSession*, const pid_t*, size_t);

	// API 35+
	using PFN_APerformanceHint_setPreferPowerEfficiency = int (*)(APerformanceHintSession*, bool);
	using PFN_APerformanceHint_reportActualWorkDuration2 = int (*)(APerformanceHintSession*, AWorkDuration*);
	using PFN_AWorkDuration_create = AWorkDuration* (*)();
	using PFN_AWorkDuration_release = void (*)(AWorkDuration*);
	using PFN_AWorkDuration_setWorkPeriodStartTimestampNanos = void (*)(AWorkDuration*, int64_t);
	using PFN_AWorkDuration_setActualTotalDurationNanos = void (*)(AWorkDuration*, int64_t);
	using PFN_AWorkDuration_setActualCpuDurationNanos = void (*)(AWorkDuration*, int64_t);
	using PFN_AWorkDuration_setActualGpuDurationNanos = void (*)(AWorkDuration*, int64_t);

	static TAutoConsoleVariable<int32> CVarAndroidADPFEnable(
		TEXT("android.ADPF.Enable"),
		1,
		TEXT("Enable Android Dynamic Performance Framework (APerformanceHintSession) CPU/GPU work duration reporting on Android 12+ (default 1)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarAndroidADPFReportGpuDuration(
		TEXT("android.ADPF.ReportGpuDuration"),
		1,
		TEXT("Report measured GPU frame duration alongside CPU duration via APerformanceHint_reportActualWorkDuration2 on Android 15+ (default 1)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarAndroidADPFTargetMarginPercent(
		TEXT("android.ADPF.TargetMarginPercent"),
		10.0f,
		TEXT("Safety headroom percentage subtracted from target frame duration reported to ADPF so DVFS ramps before frame misses (default 10.0)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarAndroidADPFPreferPowerEfficiency(
		TEXT("android.ADPF.PreferPowerEfficiency"),
		0,
		TEXT("When non-zero on Android 15+, hints ADPF to prefer power-efficient cores for the session (default 0)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarAndroidADPFDisableOnXR(
		TEXT("android.ADPF.DisableOnXR"),
		1,
		TEXT("Automatically suppress ADPF hint sessions on XR HMD runtimes (e.g., Meta Quest OpenXR) where XR_EXT_performance_settings owns clocks (default 1)."),
		ECVF_Default);

	class FAndroidADPFState
	{
	public:
		static FAndroidADPFState& Get()
		{
			static FAndroidADPFState Instance;
			return Instance;
		}

		void Init()
		{
			FScopeLock Lock(&Mutex);
			if (bInitialized && !bShutDown)
			{
				return;
			}
			bInitialized = true;
			bShutDown = false;
			RetryAfterNanos = 0;
			ConsecutiveFailures = 0;
			bThreadsDirty = true;

			if (!BackgroundDelegateHandle.IsValid())
			{
				BackgroundDelegateHandle = FCoreDelegates::ApplicationWillEnterBackgroundDelegate.AddLambda([this]()
				{
					OnBackgroundStateChanged(true);
				});
			}
			if (!ForegroundDelegateHandle.IsValid())
			{
				ForegroundDelegateHandle = FCoreDelegates::ApplicationHasEnteredForegroundDelegate.AddLambda([this]()
				{
					OnBackgroundStateChanged(false);
				});
			}

			ResolveSymbolsLocked();
		}

		void Shutdown()
		{
			FScopeLock Lock(&Mutex);

			if (BackgroundDelegateHandle.IsValid())
			{
				FCoreDelegates::ApplicationWillEnterBackgroundDelegate.Remove(BackgroundDelegateHandle);
				BackgroundDelegateHandle.Reset();
			}
			if (ForegroundDelegateHandle.IsValid())
			{
				FCoreDelegates::ApplicationHasEnteredForegroundDelegate.Remove(ForegroundDelegateHandle);
				ForegroundDelegateHandle.Reset();
			}

			CloseSessionLocked();

			if (ReusableWorkDuration && FnWorkDurationRelease)
			{
				FnWorkDurationRelease(ReusableWorkDuration);
				ReusableWorkDuration = nullptr;
			}

			bInitialized = false;
			bShutDown = true;
		}

		void RegisterThread(FAndroidPlatformPerformanceHint::EThreadRole Role, int32 Tid)
		{
			const uint8 RoleIdx = static_cast<uint8>(Role);
			if (RoleIdx >= static_cast<uint8>(FAndroidPlatformPerformanceHint::EThreadRole::Count) || Tid <= 0)
			{
				return;
			}

			FScopeLock Lock(&Mutex);
			if (RoleTids[RoleIdx] != Tid)
			{
				RoleTids[RoleIdx] = Tid;
				bThreadsDirty = true;
			}
		}

		void UnregisterThread(FAndroidPlatformPerformanceHint::EThreadRole Role)
		{
			const uint8 RoleIdx = static_cast<uint8>(Role);
			if (RoleIdx >= static_cast<uint8>(FAndroidPlatformPerformanceHint::EThreadRole::Count))
			{
				return;
			}

			FScopeLock Lock(&Mutex);
			if (RoleTids[RoleIdx] != 0)
			{
				RoleTids[RoleIdx] = 0;
				bThreadsDirty = true;
			}
		}

		void SetDisabledForXR(bool bInDisabledForXR)
		{
			FScopeLock Lock(&Mutex);
			bDisabledForXR = bInDisabledForXR;
			if (bDisabledForXR && CVarAndroidADPFDisableOnXR.GetValueOnAnyThread() != 0)
			{
				CloseSessionLocked();
			}
		}

		void SetPreferPowerEfficiency(bool bPrefer)
		{
			FScopeLock Lock(&Mutex);
			bRequestedPowerEfficiency = bPrefer;
			ApplyPowerEfficiencyLocked();
		}

		bool IsSessionActive() const
		{
			return bSessionActiveAtomic.load(std::memory_order_relaxed);
		}

		void ReportFrameWork(int64 WorkStartMonoNanos, int64 ActualCpuNanos, int64 ActualGpuNanos, int64 TargetFrameNanos)
		{
			if (ActualCpuNanos <= 0 || TargetFrameNanos <= 0)
			{
				return;
			}

			if (CVarAndroidADPFEnable.GetValueOnAnyThread() == 0)
			{
				if (bSessionActiveAtomic.load(std::memory_order_relaxed))
				{
					FScopeLock Lock(&Mutex);
					CloseSessionLocked();
				}
				return;
			}

			if (bBackgroundedAtomic.load(std::memory_order_relaxed))
			{
				return;
			}

			FScopeLock Lock(&Mutex);
			if (bShutDown || (bDisabledForXR && CVarAndroidADPFDisableOnXR.GetValueOnAnyThread() != 0))
			{
				if (Session)
				{
					CloseSessionLocked();
				}
				return;
			}

			if (!bSymbolsResolved)
			{
				ResolveSymbolsLocked();
			}
			if (!Manager || !FnCreateSession || !FnReportActualWorkDuration || !FnUpdateTargetWorkDuration || !FnCloseSession)
			{
				return;
			}

			const int64 NowNanos = FAndroidPlatformPerformanceHint::GetMonotonicTimeNanos();
			if (RetryAfterNanos > 0 && NowNanos < RetryAfterNanos)
			{
				return;
			}

			const float MarginPct = FMath::Clamp(CVarAndroidADPFTargetMarginPercent.GetValueOnAnyThread(), 0.0f, 35.0f);
			const int64 EffectiveTargetNanos = FMath::Clamp<int64>(
				static_cast<int64>(static_cast<double>(TargetFrameNanos) * (1.0 - static_cast<double>(MarginPct) * 0.01)),
				2'000'000LL,   // 2 ms floor
				100'000'000LL  // 100 ms ceiling
			);

			if (!EnsureSessionLocked(EffectiveTargetNanos, NowNanos))
			{
				return;
			}

			// Update target duration only when it drifts meaningfully (> 2% or > 100 us)
			if (LastTargetNanos <= 0 || FMath::Abs(EffectiveTargetNanos - LastTargetNanos) > FMath::Max<int64>(100'000LL, LastTargetNanos / 50))
			{
				const int TargetRc = FnUpdateTargetWorkDuration(Session, EffectiveTargetNanos);
				if (TargetRc == 0)
				{
					LastTargetNanos = EffectiveTargetNanos;
				}
				else if (TargetRc == EPIPE)
				{
					HandlePipeFailureLocked(NowNanos);
					return;
				}
			}

			ApplyPowerEfficiencyLocked();

			// The Android client batches work samples at its preferred rate. Filtering
			// them here as well loses frames, including the over-target sample
			// immediately after an on-time report. Feed every valid embedded
			// frame to the legacy client. Preserve the timestamped path on API 35+.
			static const int DeviceApi = android_get_device_api_level();
			const bool bEmbeddedLegacy = DeviceApi >= 31 && DeviceApi < 35 && FAndroidMisc::IsEmbeddedMode();
			const int64 MinIntervalNanos = FMath::Max<int64>(PreferredUpdateRateNanos, 1'000'000LL);
			if (!bEmbeddedLegacy && LastReportMonoNanos > 0 && (NowNanos - LastReportMonoNanos) < MinIntervalNanos)
			{
				return;
			}

			const int64 ClampedCpuNanos = FMath::Clamp<int64>(ActualCpuNanos, 1'000LL, 250'000'000LL);
			const int64 ClampedGpuNanos = (ActualGpuNanos > 0)
				? FMath::Clamp<int64>(ActualGpuNanos, 0LL, 250'000'000LL)
				: 0LL;

			int ReportRc = 0;
			const bool bUseV2 = (CVarAndroidADPFReportGpuDuration.GetValueOnAnyThread() != 0)
				&& FnReportActualWorkDuration2 != nullptr
				&& FnWorkDurationCreate != nullptr
				&& FnWorkDurationSetStart != nullptr
				&& FnWorkDurationSetTotal != nullptr
				&& FnWorkDurationSetCpu != nullptr
				&& FnWorkDurationSetGpu != nullptr
				&& WorkStartMonoNanos > 0;

			if (bUseV2)
			{
				if (!ReusableWorkDuration)
				{
					ReusableWorkDuration = FnWorkDurationCreate();
				}
				if (ReusableWorkDuration)
				{
					const int64 TotalNanos = FMath::Max<int64>(ClampedCpuNanos, ClampedGpuNanos);
					FnWorkDurationSetStart(ReusableWorkDuration, WorkStartMonoNanos);
					FnWorkDurationSetTotal(ReusableWorkDuration, TotalNanos);
					FnWorkDurationSetCpu(ReusableWorkDuration, ClampedCpuNanos);
					FnWorkDurationSetGpu(ReusableWorkDuration, ClampedGpuNanos);
					ReportRc = FnReportActualWorkDuration2(Session, ReusableWorkDuration);
				}
				else
				{
					ReportRc = FnReportActualWorkDuration(Session, ClampedCpuNanos);
				}
			}
			else
			{
				ReportRc = FnReportActualWorkDuration(Session, ClampedCpuNanos);
			}

			if (ReportRc == 0)
			{
				LastReportMonoNanos = NowNanos;
				ConsecutiveFailures = 0;
			}
			else if (ReportRc == EPIPE)
			{
				HandlePipeFailureLocked(NowNanos);
			}
		}

	private:
		void OnBackgroundStateChanged(bool bInBackground)
		{
			bBackgroundedAtomic.store(bInBackground, std::memory_order_relaxed);
#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
			if (!bInBackground)
			{
				// Invalidate cached GameManager game mode on resume so Battery/Performance changes take effect
				InvalidateGameModeCache();
			}
#endif
		}

		static void InvalidateGameModeCache();

		void ResolveSymbolsLocked()
		{
			if (bSymbolsResolved)
			{
				return;
			}
			bSymbolsResolved = true;

			// Native NDK APerformanceHint C API was introduced in Android 13 (API 33) (and dynamically resolved via dlsym).
			// Use android_get_device_api_level() so JNI-disabled Android builds compile cleanly.
			const int DeviceApiLevel = android_get_device_api_level();
			if (DeviceApiLevel < 33)
			{
				return;
			}

			LibAndroidHandle = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL);
			if (!LibAndroidHandle)
			{
				LibAndroidHandle = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
			}
			if (!LibAndroidHandle)
			{
				return;
			}

			FnGetManager = reinterpret_cast<PFN_APerformanceHint_getManager>(dlsym(LibAndroidHandle, "APerformanceHint_getManager"));
			FnCreateSession = reinterpret_cast<PFN_APerformanceHint_createSession>(dlsym(LibAndroidHandle, "APerformanceHint_createSession"));
			FnGetPreferredUpdateRate = reinterpret_cast<PFN_APerformanceHint_getPreferredUpdateRateNanos>(dlsym(LibAndroidHandle, "APerformanceHint_getPreferredUpdateRateNanos"));
			FnUpdateTargetWorkDuration = reinterpret_cast<PFN_APerformanceHint_updateTargetWorkDuration>(dlsym(LibAndroidHandle, "APerformanceHint_updateTargetWorkDuration"));
			FnReportActualWorkDuration = reinterpret_cast<PFN_APerformanceHint_reportActualWorkDuration>(dlsym(LibAndroidHandle, "APerformanceHint_reportActualWorkDuration"));
			FnCloseSession = reinterpret_cast<PFN_APerformanceHint_closeSession>(dlsym(LibAndroidHandle, "APerformanceHint_closeSession"));

			// Optional API 34+
			FnSetThreads = reinterpret_cast<PFN_APerformanceHint_setThreads>(dlsym(LibAndroidHandle, "APerformanceHint_setThreads"));

			// Optional API 35+
			FnSetPreferPowerEfficiency = reinterpret_cast<PFN_APerformanceHint_setPreferPowerEfficiency>(dlsym(LibAndroidHandle, "APerformanceHint_setPreferPowerEfficiency"));
			FnReportActualWorkDuration2 = reinterpret_cast<PFN_APerformanceHint_reportActualWorkDuration2>(dlsym(LibAndroidHandle, "APerformanceHint_reportActualWorkDuration2"));
			FnWorkDurationCreate = reinterpret_cast<PFN_AWorkDuration_create>(dlsym(LibAndroidHandle, "AWorkDuration_create"));
			FnWorkDurationRelease = reinterpret_cast<PFN_AWorkDuration_release>(dlsym(LibAndroidHandle, "AWorkDuration_release"));
			FnWorkDurationSetStart = reinterpret_cast<PFN_AWorkDuration_setWorkPeriodStartTimestampNanos>(dlsym(LibAndroidHandle, "AWorkDuration_setWorkPeriodStartTimestampNanos"));
			FnWorkDurationSetTotal = reinterpret_cast<PFN_AWorkDuration_setActualTotalDurationNanos>(dlsym(LibAndroidHandle, "AWorkDuration_setActualTotalDurationNanos"));
			FnWorkDurationSetCpu = reinterpret_cast<PFN_AWorkDuration_setActualCpuDurationNanos>(dlsym(LibAndroidHandle, "AWorkDuration_setActualCpuDurationNanos"));
			FnWorkDurationSetGpu = reinterpret_cast<PFN_AWorkDuration_setActualGpuDurationNanos>(dlsym(LibAndroidHandle, "AWorkDuration_setActualGpuDurationNanos"));

			if (!FnGetManager || !FnGetPreferredUpdateRate)
			{
				return;
			}

			Manager = FnGetManager();
			if (!Manager)
			{
				UE_LOG(LogAndroidPerformanceHint, Verbose, TEXT("ADPF: APerformanceHint_getManager returned null."));
				return;
			}

			PreferredUpdateRateNanos = FnGetPreferredUpdateRate(Manager);
			if (PreferredUpdateRateNanos < 0)
			{
				// Per Android NDK contract, < 0 indicates ADPF hint sessions are unsupported on this device.
				UE_LOG(LogAndroidPerformanceHint, Log, TEXT("ADPF: Device reported unsupported PreferredUpdateRateNanos (%lld); disabling ADPF session."), static_cast<long long>(PreferredUpdateRateNanos));
				Manager = nullptr;
				return;
			}

			UE_LOG(LogAndroidPerformanceHint, Log,
				TEXT("ADPF initialized (API %d, preferredUpdateRate=%.2f ms, setThreads=%d, workDurationV2=%d, powerEff=%d)."),
				DeviceApiLevel,
				static_cast<double>(PreferredUpdateRateNanos) * 1e-6,
				FnSetThreads != nullptr ? 1 : 0,
				FnReportActualWorkDuration2 != nullptr ? 1 : 0,
				FnSetPreferPowerEfficiency != nullptr ? 1 : 0);
		}

		bool EnsureSessionLocked(int64 EffectiveTargetNanos, int64 NowNanos)
		{
			if (Session && !bThreadsDirty)
			{
				return true;
			}

			// Collect unique positive TIDs across registered roles
			int32_t ActiveTids[static_cast<uint8>(FAndroidPlatformPerformanceHint::EThreadRole::Count)];
			size_t NumTids = 0;
			for (int32 RoleTid : RoleTids)
			{
				if (RoleTid <= 0)
				{
					continue;
				}
				bool bDuplicate = false;
				for (size_t i = 0; i < NumTids; ++i)
				{
					if (ActiveTids[i] == RoleTid)
					{
						bDuplicate = true;
						break;
					}
				}
				if (!bDuplicate)
				{
					ActiveTids[NumTids++] = RoleTid;
				}
			}

			if (NumTids == 0)
			{
				CloseSessionLocked();
				bThreadsDirty = false;
				return false;
			}

			if (Session && FnSetThreads)
			{
				pid_t PidTids[static_cast<uint8>(FAndroidPlatformPerformanceHint::EThreadRole::Count)];
				for (size_t i = 0; i < NumTids; ++i)
				{
					PidTids[i] = static_cast<pid_t>(ActiveTids[i]);
				}
				const int SetRc = FnSetThreads(Session, PidTids, NumTids);
				if (SetRc == 0)
				{
					bThreadsDirty = false;
					return true;
				}
				// Fall through and recreate cleanly if setThreads failed (e.g. stale TID or EPIPE)
				CloseSessionLocked();
			}
			else if (Session)
			{
				CloseSessionLocked();
			}

			Session = FnCreateSession(Manager, ActiveTids, NumTids, EffectiveTargetNanos);
			bThreadsDirty = false;
			if (!Session)
			{
				HandlePipeFailureLocked(NowNanos);
				return false;
			}

			LastTargetNanos = EffectiveTargetNanos;
			bAppliedPowerEfficiency = false;
			bSessionActiveAtomic.store(true, std::memory_order_relaxed);
			ApplyPowerEfficiencyLocked();
			UE_LOG(LogAndroidPerformanceHint, Log,
				TEXT("ADPF session active (%zu frame-critical thread(s), target=%.2f ms)."),
				NumTids,
				static_cast<double>(EffectiveTargetNanos) * 1e-6);
			return true;
		}

		void ApplyPowerEfficiencyLocked()
		{
			if (!Session || !FnSetPreferPowerEfficiency)
			{
				return;
			}
			const bool bDesired = bRequestedPowerEfficiency || (CVarAndroidADPFPreferPowerEfficiency.GetValueOnAnyThread() != 0);
			if (bDesired != bAppliedPowerEfficiency)
			{
				if (FnSetPreferPowerEfficiency(Session, bDesired) == 0)
				{
					bAppliedPowerEfficiency = bDesired;
				}
			}
		}

		void CloseSessionLocked()
		{
			if (Session && FnCloseSession)
			{
				FnCloseSession(Session);
			}
			Session = nullptr;
			LastTargetNanos = 0;
			LastReportMonoNanos = 0;
			bAppliedPowerEfficiency = false;
			bSessionActiveAtomic.store(false, std::memory_order_relaxed);
		}

		void HandlePipeFailureLocked(int64 NowNanos)
		{
			CloseSessionLocked();
			++ConsecutiveFailures;
			// Exponential backoff capped at 30 seconds so Binder failures never spin
			const int64 BackoffSec = FMath::Min<int64>(30LL, 1LL << FMath::Min<int32>(ConsecutiveFailures, 5));
			RetryAfterNanos = NowNanos + BackoffSec * 1'000'000'000LL;
		}

		FCriticalSection Mutex;
		void* LibAndroidHandle = nullptr;
		APerformanceHintManager* Manager = nullptr;
		APerformanceHintSession* Session = nullptr;
		AWorkDuration* ReusableWorkDuration = nullptr;

		PFN_APerformanceHint_getManager FnGetManager = nullptr;
		PFN_APerformanceHint_createSession FnCreateSession = nullptr;
		PFN_APerformanceHint_getPreferredUpdateRateNanos FnGetPreferredUpdateRate = nullptr;
		PFN_APerformanceHint_updateTargetWorkDuration FnUpdateTargetWorkDuration = nullptr;
		PFN_APerformanceHint_reportActualWorkDuration FnReportActualWorkDuration = nullptr;
		PFN_APerformanceHint_closeSession FnCloseSession = nullptr;
		PFN_APerformanceHint_setThreads FnSetThreads = nullptr;
		PFN_APerformanceHint_setPreferPowerEfficiency FnSetPreferPowerEfficiency = nullptr;
		PFN_APerformanceHint_reportActualWorkDuration2 FnReportActualWorkDuration2 = nullptr;
		PFN_AWorkDuration_create FnWorkDurationCreate = nullptr;
		PFN_AWorkDuration_release FnWorkDurationRelease = nullptr;
		PFN_AWorkDuration_setWorkPeriodStartTimestampNanos FnWorkDurationSetStart = nullptr;
		PFN_AWorkDuration_setActualTotalDurationNanos FnWorkDurationSetTotal = nullptr;
		PFN_AWorkDuration_setActualCpuDurationNanos FnWorkDurationSetCpu = nullptr;
		PFN_AWorkDuration_setActualGpuDurationNanos FnWorkDurationSetGpu = nullptr;

		int32 RoleTids[static_cast<uint8>(FAndroidPlatformPerformanceHint::EThreadRole::Count)] = { 0, 0, 0 };
		int64 PreferredUpdateRateNanos = 0;
		int64 LastTargetNanos = 0;
		int64 LastReportMonoNanos = 0;
		int64 RetryAfterNanos = 0;
		int32 ConsecutiveFailures = 0;

		bool bInitialized = false;
		bool bSymbolsResolved = false;
		bool bShutDown = false;
		bool bThreadsDirty = false;
		bool bDisabledForXR = false;
		bool bRequestedPowerEfficiency = false;
		bool bAppliedPowerEfficiency = false;

		std::atomic<bool> bSessionActiveAtomic{ false };
		std::atomic<bool> bBackgroundedAtomic{ false };

		FDelegateHandle BackgroundDelegateHandle;
		FDelegateHandle ForegroundDelegateHandle;
	};

#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
	struct FAndroidGameManagerJniCache
	{
		FCriticalSection Mutex;
		jmethodID GetGameModeMethod = nullptr;
		jmethodID SetGameStateMethod = nullptr;
		bool bMethodsResolved = false;
		bool bGameModeCached = false;
		FAndroidPlatformPerformanceHint::EGameMode CachedGameMode = FAndroidPlatformPerformanceHint::EGameMode::Unsupported;
		bool bHasLastGameState = false;
		bool bLastIsLoading = false;
		int32 LastMode = -1;

		static FAndroidGameManagerJniCache& Get()
		{
			static FAndroidGameManagerJniCache Instance;
			return Instance;
		}

		void EnsureMethodsLocked(JNIEnv* Env, jobject Activity)
		{
			if (bMethodsResolved || !Env || !Activity)
			{
				return;
			}
			bMethodsResolved = true;

			jclass ActivityClass = Env->GetObjectClass(Activity);
			if (!ActivityClass)
			{
				AndroidJavaEnv::CheckJavaException();
				return;
			}

			GetGameModeMethod = Env->GetMethodID(ActivityClass, "AndroidThunkJava_getGameMode", "()I");
			if (!GetGameModeMethod)
			{
				AndroidJavaEnv::CheckJavaException();
			}

			SetGameStateMethod = Env->GetMethodID(ActivityClass, "AndroidThunkJava_setGameState", "(ZI)Z");
			if (!SetGameStateMethod)
			{
				AndroidJavaEnv::CheckJavaException();
			}

			Env->DeleteLocalRef(ActivityClass);
		}
	};

	void FAndroidADPFState::InvalidateGameModeCache()
	{
		FAndroidGameManagerJniCache& Cache = FAndroidGameManagerJniCache::Get();
		FScopeLock Lock(&Cache.Mutex);
		Cache.bGameModeCached = false;
	}
#endif // USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
} // namespace

void FAndroidPlatformPerformanceHint::Init()
{
	FAndroidADPFState::Get().Init();
}

void FAndroidPlatformPerformanceHint::Shutdown()
{
	FAndroidADPFState::Get().Shutdown();
}

void FAndroidPlatformPerformanceHint::RegisterCurrentThread(EThreadRole Role)
{
	FAndroidADPFState::Get().RegisterThread(Role, static_cast<int32>(gettid()));
}

void FAndroidPlatformPerformanceHint::UnregisterThread(EThreadRole Role)
{
	FAndroidADPFState::Get().UnregisterThread(Role);
}

void FAndroidPlatformPerformanceHint::SetDisabledForXR(bool bInDisabledForXR)
{
	FAndroidADPFState::Get().SetDisabledForXR(bInDisabledForXR);
}

void FAndroidPlatformPerformanceHint::SetPreferPowerEfficiency(bool bPreferPowerEfficiency)
{
	FAndroidADPFState::Get().SetPreferPowerEfficiency(bPreferPowerEfficiency);
}

void FAndroidPlatformPerformanceHint::ReportFrameWork(
	int64 WorkStartMonoNanos,
	int64 ActualCpuNanos,
	int64 ActualGpuNanos,
	int64 TargetFrameNanos)
{
	FAndroidADPFState::Get().ReportFrameWork(WorkStartMonoNanos, ActualCpuNanos, ActualGpuNanos, TargetFrameNanos);
}

int64 FAndroidPlatformPerformanceHint::GetMonotonicTimeNanos()
{
	struct timespec Ts;
	if (clock_gettime(CLOCK_MONOTONIC, &Ts) == 0)
	{
		return static_cast<int64>(Ts.tv_sec) * 1'000'000'000LL + static_cast<int64>(Ts.tv_nsec);
	}
	return 0;
}

bool FAndroidPlatformPerformanceHint::IsSessionActive()
{
	return FAndroidADPFState::Get().IsSessionActive();
}

FAndroidPlatformPerformanceHint::EGameMode FAndroidPlatformPerformanceHint::GetGameMode()
{
#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
	if (android_get_device_api_level() < 31)
	{
		return EGameMode::Unsupported;
	}

	FAndroidGameManagerJniCache& Cache = FAndroidGameManagerJniCache::Get();
	FScopeLock Lock(&Cache.Mutex);
	if (Cache.bGameModeCached)
	{
		return Cache.CachedGameMode;
	}

	jobject Activity = AndroidJavaEnv::GetGameActivityThis();
	JNIEnv* Env = Activity ? AndroidJavaEnv::GetJavaEnv(false) : nullptr;
	if (!Env || !Activity)
	{
		return EGameMode::Unsupported;
	}

	Cache.EnsureMethodsLocked(Env, Activity);
	if (!Cache.GetGameModeMethod)
	{
		Cache.bGameModeCached = true;
		return EGameMode::Unsupported;
	}

	const jint RawMode = Env->CallIntMethod(Activity, Cache.GetGameModeMethod);
	if (AndroidJavaEnv::CheckJavaException())
	{
		return EGameMode::Unsupported;
	}

	Cache.bGameModeCached = true;
	if (RawMode >= static_cast<jint>(EGameMode::Unsupported) && RawMode <= static_cast<jint>(EGameMode::Custom))
	{
		Cache.CachedGameMode = static_cast<EGameMode>(RawMode);
	}
	else
	{
		Cache.CachedGameMode = EGameMode::Unsupported;
	}
	return Cache.CachedGameMode;
#else
	return EGameMode::Unsupported;
#endif
}

void FAndroidPlatformPerformanceHint::SetGameState(bool bIsLoading, EGameStateMode Mode)
{
#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
	if (android_get_device_api_level() < 33)
	{
		return;
	}

	const int32 ModeInt = static_cast<int32>(Mode);
	FAndroidGameManagerJniCache& Cache = FAndroidGameManagerJniCache::Get();
	FScopeLock Lock(&Cache.Mutex);
	if (Cache.bHasLastGameState && Cache.bLastIsLoading == bIsLoading && Cache.LastMode == ModeInt)
	{
		return;
	}

	jobject Activity = AndroidJavaEnv::GetGameActivityThis();
	JNIEnv* Env = Activity ? AndroidJavaEnv::GetJavaEnv(false) : nullptr;
	if (!Env || !Activity)
	{
		return;
	}

	Cache.EnsureMethodsLocked(Env, Activity);
	if (!Cache.SetGameStateMethod)
	{
		return;
	}

	const jboolean bDelivered = Env->CallBooleanMethod(Activity, Cache.SetGameStateMethod, static_cast<jboolean>(bIsLoading ? JNI_TRUE : JNI_FALSE), static_cast<jint>(ModeInt));
	if (!AndroidJavaEnv::CheckJavaException() && bDelivered == JNI_TRUE)
	{
		Cache.bHasLastGameState = true;
		Cache.bLastIsLoading = bIsLoading;
		Cache.LastMode = ModeInt;
	}
#else
	(void)bIsLoading;
	(void)Mode;
#endif
}

#endif // PLATFORM_ANDROID
