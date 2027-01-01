// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncPlayerInputDriver.h"

#include "Misc/AssertionMacros.h"
#include "RenderAsyncPlayerInputLane.h"

void FRenderAsyncPlayerInputGameThreadDriver::Start(URenderAsyncPlayerInputLane& Lane)
{
	bRunning = true;
}

void FRenderAsyncPlayerInputGameThreadDriver::Stop()
{
	bRunning = false;
}

void FRenderAsyncPlayerInputGameThreadDriver::OnPublished(URenderAsyncPlayerInputLane& Lane)
{
	if (bRunning)
	{
		Lane.RunFrame();
	}
}

bool FRenderAsyncPlayerInputRenderLoopDriver::IsSupported()
{
	// @todo Return true when the render loop runs for this process.
	return false;
}

void FRenderAsyncPlayerInputRenderLoopDriver::Start(URenderAsyncPlayerInputLane& Lane)
{
	// @todo Register the callback of the render loop that calls Lane.RunFrame once per rendered frame.
	unimplemented();
}

void FRenderAsyncPlayerInputRenderLoopDriver::Stop()
{
	// @todo Remove the callback, then wait until no call of RunFrame is in flight.
	unimplemented();
}

namespace UE::RenderAsyncPlayerInput::Private
{
	TSharedRef<IRenderAsyncPlayerInputDriver> MakeDefaultDriver()
	{
		if (FRenderAsyncPlayerInputRenderLoopDriver::IsSupported())
		{
			return MakeShared<FRenderAsyncPlayerInputRenderLoopDriver>();
		}
		return MakeShared<FRenderAsyncPlayerInputGameThreadDriver>();
	}
}
