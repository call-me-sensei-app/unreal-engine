// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "GenericPlatform/GenericPlatformMisc.h"

struct FAndroidPlatformThermal
{
	enum EForecastPeriod { INSTANT, ONE_SEC, FIVE_SEC, TEN_SEC, NUM_FORECASTPERIODS };

	/** OEM-calibrated thermal headroom thresholds (API 35+ AThermal_getThermalHeadroomThresholds, with safe defaults). */
	struct FThermalHeadroomThresholds
	{
		float Light = 0.75f;
		float Moderate = 0.85f;
		float Severe = 1.0f;
		float Critical = 1.0f;
		bool bFromOEM = false;
	};

	// Returns the 'thermal stress' (headroom) value for the forecasted period, or < 0.0f if unavailable.
	// This value is a hint for the extent of thermal throttling the device will experience during the time scale provided.
	// Backed by native NDK AThermal_getThermalHeadroom() (API 31+, thread-safe, zero JNI) with JNI PowerManager fallback on API 30.
	// Values of 1.0 or above indicate the current workload can not be sustained and severe thermal throttling will occur.
	static CORE_API float GetThermalStress(EForecastPeriod ForecastPeriod);

	// Returns OEM-calibrated headroom thresholds on Android 15+ (API 35), or conservative defaults on older versions.
	static CORE_API FThermalHeadroomThresholds GetThermalHeadroomThresholds();

	// Returns the cached native NDK AThermalStatus (API 30+, push-updated via listener), or Unsupported if unavailable.
	static CORE_API EDeviceThermalState GetNativeThermalStatus();
};
