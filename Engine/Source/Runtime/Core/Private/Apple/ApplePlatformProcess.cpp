// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Apple/ApplePlatformProcess.h"

#include "Apple/AppleStringUtils.h"
#include "Apple/ScopeAutoreleasePool.h"

#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTLS.h"
#if PLATFORM_IOS
#include "CoreGlobals.h"
#include "IOS/IOSPlatformProcess.h"
#elif PLATFORM_MAC
#include "CoreGlobals.h"
#include "Mac/MacPlatformProcess.h"
#endif

#include <atomic>

CORE_API std::atomic<int32> GAppleSiliconThreadQoS{
#if PLATFORM_IOS || (PLATFORM_MAC && !WITH_EDITOR)
	1
#else
	0
#endif
};

CORE_API std::atomic<int32> GAppleSiliconPowerEfficientQoS{ 0 };

static int32 GAppleSiliconThreadQoSRef =
#if PLATFORM_IOS || (PLATFORM_MAC && !WITH_EDITOR)
	1;
#else
	0;
#endif

static int32 GAppleSiliconPowerEfficientQoSRef = 0;

static FAutoConsoleVariableRef CVarAppleSiliconThreadQoS(
	TEXT("r.AppleSilicon.ThreadQoS"),
	GAppleSiliconThreadQoSRef,
	TEXT("When non-zero, maps EThreadPriority to Darwin QoS classes via pthread_attr_set_qos_class_np and pthread_set_qos_class_self_np instead of pthread_setschedparam (default 1 on iOS and non-Editor macOS)."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Var)
	{
		GAppleSiliconThreadQoS.store(Var ? Var->GetInt() : GAppleSiliconThreadQoSRef, std::memory_order_relaxed);
	}),
	ECVF_Default);

static FAutoConsoleVariableRef CVarAppleSiliconPowerEfficientQoS(
	TEXT("r.AppleSilicon.PowerEfficientQoS"),
	GAppleSiliconPowerEfficientQoSRef,
	TEXT("When non-zero on Apple Silicon with r.AppleSilicon.ThreadQoS=1, schedules Game/Render threads at QOS_CLASS_DEFAULT and worker threads at QOS_CLASS_UTILITY so lightweight/embedded stages prefer Efficiency cores for lower thermals (default 0)."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Var)
	{
		GAppleSiliconPowerEfficientQoS.store(Var ? Var->GetInt() : GAppleSiliconPowerEfficientQoSRef, std::memory_order_relaxed);
#if PLATFORM_IOS
		if (GAppleSiliconThreadQoS.load(std::memory_order_relaxed) != 0 && GIsGameThreadIdInitialized && FPlatformTLS::GetCurrentThreadId() == GGameThreadId)
		{
			FIOSPlatformProcess::SetupGameThread();
		}
#elif PLATFORM_MAC
		if (GAppleSiliconThreadQoS.load(std::memory_order_relaxed) != 0 && GIsGameThreadIdInitialized && FPlatformTLS::GetCurrentThreadId() == GGameThreadId)
		{
			FMacPlatformProcess::SetupGameThread();
		}
#endif
	}),
	ECVF_Default);

const TCHAR* FApplePlatformProcess::UserDir()
{
	static TCHAR Result[FPlatformMisc::GetMaxPathLength()] = TEXT("");
	if (!Result[0])
	{
		SCOPED_AUTORELEASE_POOL;
		NSString *DocumentsFolder = [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES) objectAtIndex: 0];
		FPlatformString::CFStringToTCHAR((CFStringRef)DocumentsFolder, Result);
		FCString::Strcat(Result, TEXT("/"));
	}
	return Result;
}

const TCHAR* FApplePlatformProcess::UserTempDir()
{
	static FString TempDir;
	if (!TempDir.Len())
	{
		// The reason we use TMPDIR here is to support applications being detoured/remotely distributed (ShaderCompileWorker)
#if IS_PROGRAM
		TempDir = getenv("TMPDIR");
#else
		TempDir = NSTemporaryDirectory(); // NSTemporaryDirectory() can return a different temp directory than TMPDIR and detouring is not supported.
#endif
	}
	return *TempDir;
}

const TCHAR* FApplePlatformProcess::UserSettingsDir()
{
	return ApplicationSettingsDir();
}

const TCHAR* FApplePlatformProcess::UserHomeDir()
{
	static TCHAR Result[FPlatformMisc::GetMaxPathLength()] = TEXT("");
	if (!Result[0])
	{
		SCOPED_AUTORELEASE_POOL;
		FPlatformString::CFStringToTCHAR((CFStringRef)NSHomeDirectory(), Result);
	}
	return Result;
}

const TCHAR* FApplePlatformProcess::ApplicationSettingsDir()
{
	static TCHAR Result[FPlatformMisc::GetMaxPathLength()] = TEXT("");
	if (!Result[0])
	{
		SCOPED_AUTORELEASE_POOL;
		NSString *ApplicationSupportFolder = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES) objectAtIndex: 0];
		FPlatformString::CFStringToTCHAR((CFStringRef)ApplicationSupportFolder, Result);
		// @todo rocket this folder should be based on your company name, not just be hard coded to /Epic/
		FCString::Strcat(Result, TEXT("/Epic/"));
	}
	return Result;
}

FString FApplePlatformProcess::GetApplicationSettingsDir(const ApplicationSettingsContext& Settings)
{
	TCHAR Result[FPlatformMisc::GetMaxPathLength()] = TEXT("");
	SCOPED_AUTORELEASE_POOL;
	NSString* ApplicationSupportFolder = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES) objectAtIndex:0];
	FPlatformString::CFStringToTCHAR((CFStringRef) ApplicationSupportFolder, Result);
	if (Settings.bIsEpic)
	{
		// @todo rocket this folder should be based on your company name, not just be hard coded to /Epic/
		FCString::Strcat(Result, TEXT("/Epic/"));
	}
	else
	{
		FCString::Strcat(Result, TEXT("/"));
	}
	return FString(Result);
}

