// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	AndroidPlatformThermal.cpp: Android thermal API queries (native NDK + JNI fallback).
=============================================================================*/
#include "Android/AndroidPlatformThermal.h"

#include "Android/AndroidPlatformMisc.h"
#include "CoreGlobals.h"
#include "HAL/CriticalSection.h"
#include "HAL/PlatformTime.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ScopeLock.h"

#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
#include "Android/AndroidJavaEnv.h"
#endif

#include <android/api-level.h>
#include <android/thermal.h>
#include <atomic>
#include <cmath>
#include <dlfcn.h>

namespace UE::Android
{
	namespace
	{
		// Frozen ABI in <android/thermal.h>
		using PFN_AThermal_acquireManager = AThermalManager* (*)();
		using PFN_AThermal_releaseManager = void (*)(AThermalManager*);
		using PFN_AThermal_getCurrentThermalStatus = AThermalStatus (*)(AThermalManager*);
		using PFN_AThermal_registerThermalStatusListener = int (*)(AThermalManager*, AThermal_StatusCallback, void*);
		using PFN_AThermal_unregisterThermalStatusListener = int (*)(AThermalManager*, AThermal_StatusCallback, void*);
		using PFN_AThermal_getThermalHeadroom = float (*)(AThermalManager*, int);

		struct FNativeThermalHeadroomThreshold
		{
			float Headroom;
			AThermalStatus Status;
		};
		using PFN_AThermal_getThermalHeadroomThresholds = int (*)(AThermalManager*, const FNativeThermalHeadroomThreshold**, size_t*);

		static EDeviceThermalState ConvertAThermalStatus(AThermalStatus Status)
		{
			switch (Status)
			{
			case ATHERMAL_STATUS_NONE:      return EDeviceThermalState::None;
			case ATHERMAL_STATUS_LIGHT:     return EDeviceThermalState::Light;
			case ATHERMAL_STATUS_MODERATE:  return EDeviceThermalState::Moderate;
			case ATHERMAL_STATUS_SEVERE:    return EDeviceThermalState::Severe;
			case ATHERMAL_STATUS_CRITICAL:  return EDeviceThermalState::Critical;
			case ATHERMAL_STATUS_EMERGENCY: return EDeviceThermalState::Emergency;
			case ATHERMAL_STATUS_SHUTDOWN:  return EDeviceThermalState::Emergency;
			default:                        return EDeviceThermalState::Unsupported;
			}
		}

		class FAndroidThermalManagerImpl
		{
			// Android returns NaN when getThermalHeadroom() is polled faster than ~1s (Pixel updates ~7s, Galaxy ~10s).
			static constexpr double MinPollIntervalSeconds = 1.5;
			static constexpr int NumPeriods = FAndroidPlatformThermal::EForecastPeriod::NUM_FORECASTPERIODS;
			static constexpr int PeriodEnumToSeconds[NumPeriods] = { 0, 1, 5, 10 };
			static_assert(NumPeriods == 4, "Update PeriodEnumToSeconds if EForecastPeriod changes.");

			static void OnNativeThermalStatusCallback(void* UserData, AThermalStatus Status)
			{
				if (FAndroidThermalManagerImpl* Self = static_cast<FAndroidThermalManagerImpl*>(UserData))
				{
					Self->CachedNativeStatus.store(static_cast<int32>(ConvertAThermalStatus(Status)), std::memory_order_relaxed);
				}
			}

			FAndroidThermalManagerImpl()
			{
				for (int i = 0; i < NumPeriods; ++i)
				{
					HeadroomForecasts[i].store(-1.0f, std::memory_order_relaxed);
					LastPollTimes[i] = 0.0;
					LastValidTimes[i] = 0.0;
				}
				InitNative();
			}

			~FAndroidThermalManagerImpl()
			{
				if (NativeManager)
				{
					if (bListenerRegistered && FnUnregisterListener)
					{
						FnUnregisterListener(NativeManager, &OnNativeThermalStatusCallback, this);
						bListenerRegistered = false;
					}
					if (FnReleaseManager)
					{
						FnReleaseManager(NativeManager);
					}
					NativeManager = nullptr;
				}
			}

			void InitNative()
			{
				const int DeviceApiLevel = android_get_device_api_level();
				if (DeviceApiLevel < 30)
				{
					return;
				}

				void* LibAndroid = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL);
				if (!LibAndroid)
				{
					LibAndroid = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
				}
				if (!LibAndroid)
				{
					return;
				}

				FnAcquireManager = reinterpret_cast<PFN_AThermal_acquireManager>(dlsym(LibAndroid, "AThermal_acquireManager"));
				FnReleaseManager = reinterpret_cast<PFN_AThermal_releaseManager>(dlsym(LibAndroid, "AThermal_releaseManager"));
				FnGetCurrentStatus = reinterpret_cast<PFN_AThermal_getCurrentThermalStatus>(dlsym(LibAndroid, "AThermal_getCurrentThermalStatus"));
				FnRegisterListener = reinterpret_cast<PFN_AThermal_registerThermalStatusListener>(dlsym(LibAndroid, "AThermal_registerThermalStatusListener"));
				FnUnregisterListener = reinterpret_cast<PFN_AThermal_unregisterThermalStatusListener>(dlsym(LibAndroid, "AThermal_unregisterThermalStatusListener"));
				FnGetHeadroom = reinterpret_cast<PFN_AThermal_getThermalHeadroom>(dlsym(LibAndroid, "AThermal_getThermalHeadroom"));
				FnGetHeadroomThresholds = reinterpret_cast<PFN_AThermal_getThermalHeadroomThresholds>(dlsym(LibAndroid, "AThermal_getThermalHeadroomThresholds"));

				if (!FnAcquireManager)
				{
					return;
				}

				NativeManager = FnAcquireManager();
				if (!NativeManager)
				{
					return;
				}

				if (FnGetCurrentStatus)
				{
					CachedNativeStatus.store(static_cast<int32>(ConvertAThermalStatus(FnGetCurrentStatus(NativeManager))), std::memory_order_relaxed);
				}
				if (FnRegisterListener)
				{
					bListenerRegistered = (FnRegisterListener(NativeManager, &OnNativeThermalStatusCallback, this) == 0);
				}

				// Query OEM-calibrated headroom thresholds once on Android 15+ (API 35)
				if (FnGetHeadroomThresholds && DeviceApiLevel >= 35)
				{
					const FNativeThermalHeadroomThreshold* ThresholdArray = nullptr;
					size_t Count = 0;
					if (FnGetHeadroomThresholds(NativeManager, &ThresholdArray, &Count) == 0 && ThresholdArray && Count > 0)
					{
						bool bSawAny = false;
						for (size_t i = 0; i < Count; ++i)
						{
							const float Val = ThresholdArray[i].Headroom;
							if (std::isnan(Val) || Val <= 0.0f)
							{
								continue;
							}
							switch (ThresholdArray[i].Status)
							{
							case ATHERMAL_STATUS_LIGHT:
								Thresholds.Light = Val;
								bSawAny = true;
								break;
							case ATHERMAL_STATUS_MODERATE:
								Thresholds.Moderate = Val;
								bSawAny = true;
								break;
							case ATHERMAL_STATUS_SEVERE:
								Thresholds.Severe = Val;
								bSawAny = true;
								break;
							case ATHERMAL_STATUS_CRITICAL:
								Thresholds.Critical = Val;
								bSawAny = true;
								break;
							default:
								break;
							}
						}
						if (bSawAny)
						{
							// Guarantee monotonic ordering in case OEM omits intermediate thresholds
							Thresholds.Light = FMath::Clamp(Thresholds.Light, 0.30f, Thresholds.Severe);
							Thresholds.Moderate = FMath::Clamp(Thresholds.Moderate, Thresholds.Light, Thresholds.Severe);
							Thresholds.Critical = FMath::Max(Thresholds.Critical, Thresholds.Severe);
							Thresholds.bFromOEM = true;
						}
					}
				}
			}

			float QueryHeadroomLocked(int ForecastSeconds)
			{
				if (NativeManager && FnGetHeadroom)
				{
					return FnGetHeadroom(NativeManager, ForecastSeconds);
				}

#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
				// Thread-safe JNI fallback for Android 11 (API 30) where only Java PowerManager.getThermalHeadroom exists
				if (FAndroidMisc::GetAndroidBuildVersion() >= 30)
				{
					jobject Activity = AndroidJavaEnv::GetGameActivityThis();
					JNIEnv* Env = Activity ? AndroidJavaEnv::GetJavaEnv(false) : nullptr;
					if (Env && Activity)
					{
						if (!bJniMethodLookedUp)
						{
							bJniMethodLookedUp = true;
							jclass ActivityClass = Env->GetObjectClass(Activity);
							if (ActivityClass)
							{
								JniThermalHeadroomMethod = Env->GetMethodID(ActivityClass, "AndroidThunkJava_getThermalHeadroom", "(I)F");
								if (!JniThermalHeadroomMethod)
								{
									AndroidJavaEnv::CheckJavaException();
								}
								Env->DeleteLocalRef(ActivityClass);
							}
						}
						if (JniThermalHeadroomMethod)
						{
							const float Result = Env->CallFloatMethod(Activity, JniThermalHeadroomMethod, static_cast<jint>(ForecastSeconds));
							if (!AndroidJavaEnv::CheckJavaException())
							{
								return Result;
							}
						}
					}
				}
#endif
				return -1.0f;
			}

		public:
			static FAndroidThermalManagerImpl& Get()
			{
				static FAndroidThermalManagerImpl Instance;
				return Instance;
			}

			float GetHeadroom(FAndroidPlatformThermal::EForecastPeriod ForecastPeriod)
			{
				const int Idx = static_cast<int>(ForecastPeriod);
				const double CurrentTime = FPlatformTime::Seconds();
				constexpr double StaleExpirySeconds = 15.0;

				if (ThermalCS.TryLock())
				{
					// Per-period rate limit prevents FIVE_SEC stats polls from starving TEN_SEC governor polls
					if (LastPollTimes[Idx] == 0.0 || (CurrentTime - LastPollTimes[Idx]) >= MinPollIntervalSeconds)
					{
						const float Reading = QueryHeadroomLocked(PeriodEnumToSeconds[Idx]);
						if (!std::isnan(Reading) && Reading >= 0.0f)
						{
							HeadroomForecasts[Idx].store(Reading, std::memory_order_relaxed);
							LastValidTimes[Idx] = CurrentTime;
						}
						else if (LastValidTimes[Idx] > 0.0 && (CurrentTime - LastValidTimes[Idx]) >= StaleExpirySeconds)
						{
							HeadroomForecasts[Idx].store(-1.0f, std::memory_order_relaxed);
						}
						LastPollTimes[Idx] = CurrentTime;
					}
					const float Cached = HeadroomForecasts[Idx].load(std::memory_order_relaxed);
					ThermalCS.Unlock();
					return Cached;
				}

				// Truly lock-free contended fallback: never stalls GameThread on Binder IPC
				return HeadroomForecasts[Idx].load(std::memory_order_relaxed);
			}

			FAndroidPlatformThermal::FThermalHeadroomThresholds GetThresholds() const
			{
				return Thresholds;
			}

			EDeviceThermalState GetNativeStatus()
			{
				// If callback registration failed, periodically poll AThermal_getCurrentThermalStatus so status never freezes at boot value
				if (NativeManager && FnGetCurrentStatus && !bListenerRegistered)
				{
					const double CurrentTime = FPlatformTime::Seconds();
					if (ThermalCS.TryLock())
					{
						if (LastStatusPollTime == 0.0 || (CurrentTime - LastStatusPollTime) >= MinPollIntervalSeconds)
						{
							CachedNativeStatus.store(static_cast<int32>(ConvertAThermalStatus(FnGetCurrentStatus(NativeManager))), std::memory_order_relaxed);
							LastStatusPollTime = CurrentTime;
						}
						ThermalCS.Unlock();
					}
				}
				return static_cast<EDeviceThermalState>(CachedNativeStatus.load(std::memory_order_relaxed));
			}

		private:
			FCriticalSection ThermalCS;
			double LastPollTimes[NumPeriods];
			double LastValidTimes[NumPeriods];
			double LastStatusPollTime = 0.0;
			std::atomic<float> HeadroomForecasts[NumPeriods];
			FAndroidPlatformThermal::FThermalHeadroomThresholds Thresholds;

			AThermalManager* NativeManager = nullptr;
			PFN_AThermal_acquireManager FnAcquireManager = nullptr;
			PFN_AThermal_releaseManager FnReleaseManager = nullptr;
			PFN_AThermal_getCurrentThermalStatus FnGetCurrentStatus = nullptr;
			PFN_AThermal_registerThermalStatusListener FnRegisterListener = nullptr;
			PFN_AThermal_unregisterThermalStatusListener FnUnregisterListener = nullptr;
			PFN_AThermal_getThermalHeadroom FnGetHeadroom = nullptr;
			PFN_AThermal_getThermalHeadroomThresholds FnGetHeadroomThresholds = nullptr;
			bool bListenerRegistered = false;

			std::atomic<int32> CachedNativeStatus{ static_cast<int32>(EDeviceThermalState::Unsupported) };

#if USE_ANDROID_JNI && !USE_ANDROID_STANDALONE
			bool bJniMethodLookedUp = false;
			jmethodID JniThermalHeadroomMethod = nullptr;
#endif
		};
	} // namespace
} // namespace UE::Android

float FAndroidPlatformThermal::GetThermalStress(FAndroidPlatformThermal::EForecastPeriod ForecastPeriod)
{
	const int Idx = static_cast<int>(ForecastPeriod);
	if (ensure(Idx >= 0 && Idx < static_cast<int>(EForecastPeriod::NUM_FORECASTPERIODS)))
	{
		return UE::Android::FAndroidThermalManagerImpl::Get().GetHeadroom(ForecastPeriod);
	}
	return -1.0f;
}

FAndroidPlatformThermal::FThermalHeadroomThresholds FAndroidPlatformThermal::GetThermalHeadroomThresholds()
{
	return UE::Android::FAndroidThermalManagerImpl::Get().GetThresholds();
}

EDeviceThermalState FAndroidPlatformThermal::GetNativeThermalStatus()
{
	return UE::Android::FAndroidThermalManagerImpl::Get().GetNativeStatus();
}
