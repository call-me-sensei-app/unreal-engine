// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Linux/LinuxPlatformProcess.h"
#include "Containers/StringConv.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "HAL/IConsoleManager.h"
#include "Logging/LogMacros.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreMisc.h"
#include "Misc/Paths.h"
#include "Misc/Parse.h"
#include "HAL/FileManager.h"

#include <atomic>
#include <sys/prctl.h>

const TCHAR* FLinuxPlatformProcess::BaseDir()
{
	static bool bHaveResult = false;
	static TCHAR CachedResult[UNIX_MAX_PATH];
	if (!bHaveResult)
	{
		char SelfPath[UNIX_MAX_PATH] = {0};

		FILE* CmdLineFile = fopen("/proc/self/cmdline", "r");

		if (!CmdLineFile)
		{
			int ErrNo = errno;
			UE_LOGF(LogHAL, Fatal, "fopen() for cmdline failed with errno = %d (%ls)", ErrNo,
				StringCast< TCHAR >(strerror(ErrNo)).Get());
			// unreachable
			return CachedResult;
		}

		// can't lseek or stat /proc/self/cmdline, so we just read in and check each argument
		char* Arg = nullptr;
		size_t Size = 0;
		const char BaseDirCmdArg[] = "-basedir=";
		while(getdelim(&Arg, &Size, 0, CmdLineFile) != -1)
		{
			int Length = strlen(Arg);
			if (FCStringAnsi::Strnicmp(Arg, BaseDirCmdArg, sizeof(BaseDirCmdArg)-1) == 0)
			{
				char* Value = Arg + sizeof(BaseDirCmdArg)-1;
				Length -= sizeof(BaseDirCmdArg)-1;

				FCString::Strncpy(CachedResult, UTF8_TO_TCHAR(Value), UE_ARRAY_COUNT(CachedResult));
				FCString::StrncatTruncateDest(CachedResult, UE_ARRAY_COUNT(CachedResult), TEXT("/"));
				break;
			}
		}
		free(Arg);
		Arg = nullptr;
		Size = 0;
		fclose(CmdLineFile);

		// if not filled in by command line, base it off of the executable location
		if (*CachedResult == '\0')
		{
			if (readlink( "/proc/self/exe", SelfPath, UE_ARRAY_COUNT(SelfPath) - 1) == -1)
			{
				int ErrNo = errno;
				UE_LOGF(LogHAL, Fatal, "readlink() failed with errno = %d (%ls)", ErrNo,
					StringCast< TCHAR >(strerror(ErrNo)).Get());
				// unreachable
				return CachedResult;
			}
			SelfPath[UE_ARRAY_COUNT(SelfPath) - 1] = 0;

			FCString::Strncpy(CachedResult, UTF8_TO_TCHAR(dirname(SelfPath)), UE_ARRAY_COUNT(CachedResult));
			FCString::StrncatTruncateDest(CachedResult, UE_ARRAY_COUNT(CachedResult), TEXT("/"));
		}

#ifdef UE_RELATIVE_BASE_DIR
		FString CollapseResult(CachedResult);

		// this may have been defined at compile time because we are in Restricted, but then we have been staged as a program, and then remapped out of Restricted
		// so if we are already in a Binaries/Linux directory
		if (IFileManager::Get().DirectoryExists(*FPaths::Combine(CollapseResult, UE_RELATIVE_BASE_DIR)))
		{
			CollapseResult /= UE_RELATIVE_BASE_DIR;
		}

		FPaths::CollapseRelativeDirectories(CollapseResult);
		FCString::Strncpy(CachedResult, *CollapseResult, UNIX_MAX_PATH);
#endif

		bHaveResult = true;
	}
	return CachedResult;
}

const TCHAR* FLinuxPlatformProcess::GetBinariesSubdirectory()
{
	if (PLATFORM_CPU_ARM_FAMILY)
	{
		return TEXT("LinuxArm64");
	}

	return TEXT("Linux");
}

FGenericPlatformProcess::EWaitAndForkResult FLinuxPlatformProcess::WaitAndFork()
{
	EWaitAndForkResult RetVal = FUnixPlatformProcess::WaitAndFork();
	if (RetVal == EWaitAndForkResult::Child)
	{
		extern void UELinuxKernelToolsConnection_Init();
		UELinuxKernelToolsConnection_Init();
	}

	return RetVal;
}

namespace LinuxPlatformProcessImpl
{
	static TAutoConsoleVariable<int32> CVarLinuxThreadQoSEnable(
		TEXT("r.Linux.ThreadQoS.Enable"),
		1,
		TEXT("Enable tight timer-slack scheduling (PR_SET_TIMERSLACK) on GameThread & RenderThread in non-Editor Game/Client builds (default 1)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarLinuxThreadTimerSlackNs(
		TEXT("r.Linux.ThreadQoS.TimerSlackNs"),
		1000,
		TEXT("Timer slack in nanoseconds passed to prctl(PR_SET_TIMERSLACK) for GameThread & RenderThread when r.Linux.ThreadQoS.Enable=1 (default 1000 = 1us)."),
		ECVF_Default);

	static thread_local unsigned long GOrigTimerSlackNs = 0;
	static thread_local bool bHasTightenedTimerSlack = false;

	static void ApplyLinuxRealtimeThreadHints()
	{
		if (GIsEditor || IsRunningCommandlet() || IsRunningDedicatedServer())
		{
			return;
		}
		if (FParse::Param(FCommandLine::Get(), TEXT("NoLinuxThreadQoS")))
		{
			return;
		}
		if (CVarLinuxThreadQoSEnable.GetValueOnAnyThread() == 0)
		{
			return;
		}
#if defined(PR_SET_TIMERSLACK)
		if (!bHasTightenedTimerSlack)
		{
#if defined(PR_GET_TIMERSLACK)
			const long OrigSlack = prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0);
			GOrigTimerSlackNs = (OrigSlack > 0) ? static_cast<unsigned long>(OrigSlack) : 50000ul;
#else
			GOrigTimerSlackNs = 50000ul;
#endif
		}
		const unsigned long SlackNs = static_cast<unsigned long>(FMath::Clamp(CVarLinuxThreadTimerSlackNs.GetValueOnAnyThread(), 1, 500000));
		if (prctl(PR_SET_TIMERSLACK, SlackNs, 0, 0, 0) == 0)
		{
			bHasTightenedTimerSlack = true;
		}
		else
		{
			static std::atomic<bool> bLoggedTimerSlackError{ false };
			if (!bLoggedTimerSlackError.exchange(true, std::memory_order_relaxed))
			{
				UE_LOG(LogCore, Warning, TEXT("FLinuxPlatformProcess: prctl(PR_SET_TIMERSLACK, %lu) failed (errno=%d); continuing with default timer slack."), SlackNs, errno);
			}
		}
#endif
	}

	static void RestoreLinuxRealtimeThreadHints()
	{
#if defined(PR_SET_TIMERSLACK)
		if (bHasTightenedTimerSlack)
		{
			const unsigned long RestoreSlackNs = (GOrigTimerSlackNs > 0) ? GOrigTimerSlackNs : 50000ul;
			(void)prctl(PR_SET_TIMERSLACK, RestoreSlackNs, 0, 0, 0);
			bHasTightenedTimerSlack = false;
			GOrigTimerSlackNs = 0;
		}
#endif
	}
}

void FLinuxPlatformProcess::ApplyRealtimeGameThreadHints()
{
	LinuxPlatformProcessImpl::ApplyLinuxRealtimeThreadHints();
}

void FLinuxPlatformProcess::TeardownGameThread()
{
	LinuxPlatformProcessImpl::RestoreLinuxRealtimeThreadHints();
}

void FLinuxPlatformProcess::SetupRenderThread()
{
	LinuxPlatformProcessImpl::ApplyLinuxRealtimeThreadHints();
}

void FLinuxPlatformProcess::TeardownRenderThread()
{
	LinuxPlatformProcessImpl::RestoreLinuxRealtimeThreadHints();
}
