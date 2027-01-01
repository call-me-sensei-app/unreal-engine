// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	ShaderCompilerMemoryLimit.cpp: Memory accounting for shader compiler process trees.
=============================================================================*/

#include "ShaderCompilerMemoryLimit.h"

#if PLATFORM_WINDOWS || PLATFORM_LINUX

void FResourceProcessTreeMemory::AddRootProcessId(uint32 ProcessId)
{
	if (ProcessId != 0 )
	{
		RootProcessIds.Add(ProcessId);
	}
}

void FResourceProcessTreeMemory::Reset()
{
	RootProcessIds.Empty();

	if (!bCachedSystemProcessIds)
		AllProcesses.Empty();

	TreeProcessIds.Empty();
}

void FResourceProcessTreeMemory::CacheSystemProcessIds()
{
	if (!bCachedSystemProcessIds)
	{
		RebuildSystemProcessIdList();
	}
	bCachedSystemProcessIds = true;
}

void FResourceProcessTreeMemory::ClearSystemProcessIdsCache()
{
	AllProcesses.Empty();
	bCachedSystemProcessIds = false;
}

bool FResourceProcessTreeMemory::TryGetMemoryUsage(FPlatformProcessMemoryStats& OutStats)
{
	CollectTreeProcessIds();

	OutStats = {};
	bool bMeasuredAny = false;
	for (const uint32 ProcessId : TreeProcessIds)
	{
		FPlatformProcessMemoryStats Stats;
		switch (FPlatformProcess::QueryMemoryUsage(ProcessId, Stats))
		{
		case EProcessMemoryQueryResult::Success:
			OutStats.UsedPhysical += Stats.UsedPhysical;
			OutStats.PeakUsedPhysical += Stats.PeakUsedPhysical;
			OutStats.UsedVirtual += Stats.UsedVirtual;
			OutStats.PeakUsedVirtual += Stats.PeakUsedVirtual;
			bMeasuredAny = true;
			break;
		case EProcessMemoryQueryResult::Unavailable:
			break;
		case EProcessMemoryQueryResult::Failed:
			return false;
		}
	}
	return bMeasuredAny;
}

void FResourceProcessTreeMemory::CollectTreeProcessIds()
{
	if (!bCachedSystemProcessIds)
		AllProcesses.Empty();
	TreeProcessIds.Empty();

	if (!RootProcessIds.IsEmpty())
	{
		RebuildSystemProcessIdList();

		for (const uint32 RootProcessId : RootProcessIds)
		{
			CollectTreeProcessIdsRecurse(RootProcessId);
		}
	}
}

void FResourceProcessTreeMemory::CollectTreeProcessIdsRecurse(uint32 RootProcessId)
{
	if (RootProcessId == 0)
	{
		return;
	}

	bool AlreadyVisited = false;
	TreeProcessIds.Add(RootProcessId, &AlreadyVisited);

	if (AlreadyVisited)
	{
		return;
	}

	for (const FProcessInfo& JobProcessInfo : AllProcesses)
	{
		if (JobProcessInfo.ParentProcessId == RootProcessId)
		{
			CollectTreeProcessIdsRecurse(JobProcessInfo.ProcessId);
		}
	}
}

void FResourceProcessTreeMemory::RebuildSystemProcessIdList()
{
	// Dont rebuild if we already cached
	if (bCachedSystemProcessIds)
		return;

	AllProcesses.Empty();

	FPlatformProcess::FProcEnumerator ProcEnumerator;
	while (ProcEnumerator.MoveNext())
	{
		FPlatformProcess::FProcEnumInfo ProcEnumInfo = ProcEnumerator.GetCurrent();

		FProcessInfo ProcessInfo;
		ProcessInfo.ProcessId = ProcEnumInfo.GetPID();
		ProcessInfo.ParentProcessId = ProcEnumInfo.GetParentPID();

		AllProcesses.Push(ProcessInfo);
	}
}

#else

void FGenericResourceProcessTreeMemory::AddRootProcessId(uint32 ProcessId)
{
	// dummy
}

void FGenericResourceProcessTreeMemory::Reset()
{
	// dummy
}

void FGenericResourceProcessTreeMemory::CacheSystemProcessIds()
{
	// dummy
}

void FGenericResourceProcessTreeMemory::ClearSystemProcessIdsCache()
{
	// dummy
}

bool FGenericResourceProcessTreeMemory::TryGetMemoryUsage(FPlatformProcessMemoryStats& OutStats)
{
	return false; // dummy
}

#endif // PLATFORM_WINDOWS || PLATFORM_LINUX

