// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AgentEditor/AgentEditorGPUSlot.h"

#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/Paths.h"

#if PLATFORM_LINUX
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

DEFINE_LOG_CATEGORY_STATIC(LogAgentGPUSlot, Log, All);

namespace UE::AgentEditor
{
#if PLATFORM_LINUX
	namespace GPUSlot
	{
		constexpr double RampUpSeconds = 5.0;

		static FString Directory()
		{
			const FString Runtime = FPlatformMisc::GetEnvironmentVariable(TEXT("XDG_RUNTIME_DIR"));
			return Runtime.IsEmpty() ? FString::Printf(TEXT("/tmp/ue-gpu-slots-%u"), static_cast<uint32>(getuid())) : Runtime / TEXT("ue-gpu-slots");
		}

		static int Open(const FString& Path)
		{
			return open(TCHAR_TO_UTF8(*Path), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
		}

		static int32 QueryFreeMB()
		{
			FString Output;
			int32 ReturnCode = -1;
			if (!FPaths::FileExists(TEXT("/usr/bin/nvidia-smi")) ||
				!FPlatformProcess::ExecProcess(TEXT("/usr/bin/timeout"), TEXT("2 /usr/bin/nvidia-smi --query-gpu=memory.free --format=csv,noheader,nounits"), &ReturnCode, &Output, nullptr) ||
				ReturnCode != 0 || !FChar::IsDigit(**Output))
			{
				return -1;
			}
			return FCString::Atoi(*Output);
		}
	}

	bool FAgentGPUSlot::Acquire(int32 NumSlots, int32 RequiredMB, float TimeoutSeconds)
	{
		if (Fd >= 0 || NumSlots <= 0)
		{
			return true;
		}

		const FString Dir = GPUSlot::Directory();
		mkdir(TCHAR_TO_UTF8(*Dir), 0700);
		const double Start = FPlatformTime::Seconds();
		double NextLog = Start;
		int32 NumBusy = 0;
		int32 FreeMB = -1;

		while (true)
		{
			const int Gate = GPUSlot::Open(Dir / TEXT("gate"));
			if (Gate < 0)
			{
				return true;
			}

			int Candidate = -1;
			int32 NumRampingUp = 0;
			const bool bGateHeld = flock(Gate, LOCK_EX | LOCK_NB) == 0;
			if (bGateHeld)
			{
				NumBusy = 0;
			}
			for (int32 Index = 0; bGateHeld && Index < NumSlots; ++Index)
			{
				const int SlotFd = GPUSlot::Open(Dir / FString::Printf(TEXT("slot-%d"), Index));
				if (SlotFd < 0)
				{
					continue;
				}
				if (flock(SlotFd, LOCK_EX | LOCK_NB) == 0)
				{
					if (Candidate < 0)
					{
						Candidate = SlotFd;
						continue;
					}
				}
				else
				{
					++NumBusy;
					struct stat Info;
					if (fstat(SlotFd, &Info) == 0 && difftime(time(nullptr), Info.st_mtime) < GPUSlot::RampUpSeconds)
					{
						++NumRampingUp;
					}
				}
				close(SlotFd);
			}

			if (Candidate >= 0)
			{
				FreeMB = GPUSlot::QueryFreeMB();
			}
			if (Candidate >= 0 && (FreeMB < 0 || FreeMB - NumRampingUp * RequiredMB >= RequiredMB))
			{
				futimens(Candidate, nullptr);
				Fd = Candidate;
			}
			else if (Candidate >= 0)
			{
				close(Candidate);
			}
			close(Gate);

			const double Now = FPlatformTime::Seconds();
			if (Fd >= 0)
			{
				UE_LOG(LogAgentGPUSlot, Log, TEXT("GPU slot acquired after %.1f s (%d of %d were busy, %d MB free)."), Now - Start, NumBusy, NumSlots, FreeMB);
				return true;
			}
			if (Now - Start > TimeoutSeconds)
			{
				UE_LOG(LogAgentGPUSlot, Warning, TEXT("No GPU slot after %.0f s."), Now - Start);
				return false;
			}
			if (Now >= NextLog)
			{
				UE_LOG(LogAgentGPUSlot, Display, TEXT("Waiting for a GPU slot (%d of %d busy, %d MB free, %d MB needed)."), NumBusy, NumSlots, FreeMB, RequiredMB);
				NextLog = Now + 10.0;
			}
			FPlatformProcess::Sleep(0.25f);
		}
	}

	void FAgentGPUSlot::Release()
	{
		if (Fd >= 0)
		{
			close(Fd);
			Fd = -1;
		}
	}
#else
	bool FAgentGPUSlot::Acquire(int32 NumSlots, int32 RequiredMB, float TimeoutSeconds)
	{
		return true;
	}

	void FAgentGPUSlot::Release()
	{
	}
#endif
}
