// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================================
	LinuxPlatformProcess.h: Linux platform Process functions
==============================================================================================*/

#pragma once

#include "HAL/Platform.h"
#include "Unix/UnixPlatformProcess.h" // IWYU pragma: export

/**
 * Linux implementation of the Process OS functions
 */
struct FLinuxPlatformProcess : public FUnixPlatformProcess
{
	static CORE_API const TCHAR* BaseDir();
	static CORE_API const TCHAR* GetBinariesSubdirectory();
	static CORE_API EWaitAndForkResult WaitAndFork();
	static CORE_API void ApplyRealtimeGameThreadHints();
	static CORE_API void TeardownGameThread();
	static CORE_API void SetupRenderThread();
	static CORE_API void TeardownRenderThread();
};

typedef FLinuxPlatformProcess FPlatformProcess;
