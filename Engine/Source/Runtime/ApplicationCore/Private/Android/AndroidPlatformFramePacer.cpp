// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Android/AndroidPlatformFramePacer.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Parse.h"
#include "Misc/CommandLine.h"
#include "RHI.h"
#include "RHIUtilities.h"

/*******************************************************************
 * FAndroidPlatformRHIFramePacer implementation
 *******************************************************************/

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarUseSwappyForFramePacing(
	TEXT("a.UseSwappyForFramePacing"),
#if USE_ANDROID_STANDALONE
	// swappy crashes when using single instance and texture views.
	0,
#else
	1,
#endif
	TEXT("True to use Swappy for frame pacing."));

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSupportNonVSyncMultipleFrameRates(
	TEXT("a.SupportNonVSyncMultipleFrameRates"),
	0,
	TEXT("Set to True to support frame rates we cannot vsync at. Requires a.UseSwappyForFramePacing=1 for OpenGL ES."));

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarAllowFrameTimestamps(
	TEXT("a.AllowFrameTimestamps"),
#if USE_ANDROID_STANDALONE
	// frame time stamping when using texture views and single instance in android cannot be used as the frame numbering in android driver won't match up to updates.
	0,
#else
	1,
#endif
	TEXT("True to allow the use use eglGetFrameTimestampsANDROID et al for frame pacing or spew."));

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarTimeStampErrorRetryCount(
	TEXT("a.TimeStampErrorRetryCount"),
	100,
	TEXT("Number of consecutive frames eglGetFrameTimestampsANDROID can fail before reverting to the naive frame pacer.\n")
	TEXT("Retry count is reset after any successful eglGetFrameTimestampsANDROID calls or a change to sync interval."));


// Legacy pacer stuff
TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarUseGetFrameTimestamps(
	TEXT("a.UseFrameTimeStampsForPacing"),
	0,
	TEXT("True to use eglGetFrameTimestampsANDROID for frame pacing on android (if supported). Only active if a.UseChoreographer is false or the various things needed to use that are not available."));

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSpewGetFrameTimestamps(
	TEXT("a.SpewFrameTimeStamps"),
	0,
	TEXT("True to information about frame pacing to the log (if supported). Setting this to 2 results in more detail."));

TAutoConsoleVariable<float> FAndroidPlatformRHIFramePacer::CVarStallSwap(
	TEXT("CriticalPathStall.Swap"),
	0.0f,
	TEXT("Sleep for the given time after the swap (android only for now). Time is given in ms. This is a debug option used for critical path analysis and forcing a change in the critical path."));

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarDisableOpenGLGPUSync(
	TEXT("r.Android.DisableOpenGLGPUSync"),
	1,
	TEXT("When true, android OpenGL will not prevent the GPU from running more than one frame behind. This will allow higher performance on some devices but increase input latency."),
	ECVF_RenderThreadSafe);

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSwappyGPUFrameTimeFence(
	TEXT("r.Android.SwappyGPUFrameTimeFence"),
	200,
	TEXT("Android Swappy GPU Frame Time Fence in milliseconds. Defaulted to 200 ms"),
	ECVF_Default);

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSwappyForceJavaDisplayManager(
	TEXT("a.Swappy.ForceJavaDisplayManager"),
	1,
	TEXT("1 to have Swappy follow refresh rate changes through its Java DisplayManager on every Android version (default).\n")
	TEXT("0 to use the NDK refresh rate callback and ANativeWindow_setFrameRate on Android 12+, as upstream Swappy does.\n")
	TEXT("Read when Swappy initializes (Vulkan swapchain creation, OpenGL startup)."),
	ECVF_Default);

// Swappy ChoreographerFilter switches. Pushed to Swappy before each Swappy init and whenever they change
// (ApplySwappyFilterSettings in AndroidSwappyLoader.cpp). Swappy's running filter threads pick a change up within a frame.
TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSwappyFilterVsyncTime(
	TEXT("a.Swappy.FilterVsyncTime"),
	1,
	TEXT("1 to have Swappy's Choreographer filter time each callback by the vsync time Android passes with it (default).\n")
	TEXT("0 to use the time the callback arrived, as upstream Swappy does. Arrival times include a varying delivery delay that can\n")
	TEXT("leave the filter ticking at half the display rate."),
	ECVF_Default);

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSwappyFilterPeriodClamp(
	TEXT("a.Swappy.FilterPeriodClamp"),
	1,
	TEXT("1 to keep the period of Swappy's Choreographer filter timers within 10% of the reported refresh period (default).\n")
	TEXT("0 to let it drift without a limit, as upstream Swappy does."),
	ECVF_Default);

TAutoConsoleVariable<int32> FAndroidPlatformRHIFramePacer::CVarSwappyFilterLogging(
	TEXT("a.Swappy.FilterLogging"),
	0,
	TEXT("1 to have each Swappy Choreographer filter thread log a summary every second (logcat tag SwappyFilter).\n")
	TEXT("One-time filter diagnostics are logged regardless."),
	ECVF_Default);

IAndroidFramePacer* FAndroidPlatformRHIFramePacer::FramePacer = nullptr;
TAtomic<int32> FAndroidPlatformRHIFramePacer::InternalFramePace{ 0 };

void FAndroidPlatformRHIFramePacer::Init(IAndroidFramePacer* InFramePacer)
{
	TArray<int32> RefreshRates = FAndroidMisc::GetSupportedNativeDisplayRefreshRates();
	FString RefreshRatesString;
	for (int32 Rate : RefreshRates)
	{
		RefreshRatesString += FString::Printf(TEXT("%d "), Rate);
	}
	FPlatformMisc::LowLevelOutputDebugStringf(TEXT("Device supports the following refresh rates %s\n"), *RefreshRatesString);
	FramePacer = InFramePacer;
	FramePacer->Init();
}

bool FAndroidPlatformRHIFramePacer::IsEnabled()
{  
	return FramePacer != nullptr;
}

int32 FAndroidPlatformRHIFramePacer::GetFramePace()
{
	int32 Pace = InternalFramePace.Load();
	if (Pace == 0)
	{
		// Internal frame pacing FPS is not set, fall back to generic framepacer based on RHI.SyncInterval
		int32 SyncIntervalFramePace = FGenericPlatformRHIFramePacer::GetFramePaceFromSyncInterval();
		int32 ExpectedZero = 0;
		if (InternalFramePace.CompareExchange(ExpectedZero, SyncIntervalFramePace))
		{
			Pace = SyncIntervalFramePace;
		}
		else
		{
			Pace = ExpectedZero;
		}
	}

	return Pace;
}

int32 FAndroidPlatformRHIFramePacer::SetFramePace(int32 InFramePace)
{
	int32 NewFramePace = SupportsFramePace(InFramePace) ? InFramePace : 0;

	// Call generic framepacer to update rhi.SyncInterval where possible
	FGenericPlatformRHIFramePacer::SetFramePaceToSyncInterval(InFramePace);

	/* Update cvar if necessary */
	if (InternalFramePace.Load() != NewFramePace)
	{
		InternalFramePace.Store(NewFramePace);
	}

	return NewFramePace;
}

int32 FAndroidPlatformRHIFramePacer::GetLegacySyncInterval()
{
	return RHIGetSyncInterval();
}

void FAndroidPlatformRHIFramePacer::Destroy()
{
	if (FramePacer != nullptr)
	{
		delete FramePacer;
		FramePacer = nullptr;
	}
}
