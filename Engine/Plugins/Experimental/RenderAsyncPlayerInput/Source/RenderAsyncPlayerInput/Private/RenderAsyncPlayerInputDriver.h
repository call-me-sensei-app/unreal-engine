// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Templates/SharedPointer.h"

class URenderAsyncPlayerInputLane;

// TODO_BH: This piece is a placeholder and should be replaced when we have the proper render loop

/**
 * Decides when, and on which thread, the render lane runs its frames: once per rendered frame, from one thread
 * at a time, through URenderAsyncPlayerInputLane::RunFrame. The lane owns its driver and calls it on the game thread.
 * No driver runs frames from a render loop yet: FRenderAsyncPlayerInputRenderLoopDriver is a stub, and
 * FRenderAsyncPlayerInputGameThreadDriver stands in for it.
 */
class IRenderAsyncPlayerInputDriver
{
public:
	virtual ~IRenderAsyncPlayerInputDriver() = default;

	/** The lane went live: call Lane.RunFrame once per rendered frame from now on. Game thread. */
	virtual void Start(URenderAsyncPlayerInputLane& Lane) = 0;

	/** Stop calling RunFrame, and return only once no call is in flight. Game thread. */
	virtual void Stop() = 0;

	/** The game thread published its state and cut for this tick. Game thread, every lane tick while live. */
	virtual void OnPublished(URenderAsyncPlayerInputLane& Lane)
	{
	}
};

/**
 * The stand-in for a render-thread driver: runs the frame on the game thread once per world tick, right after the
 * publish and before the camera update, which is the last moment the frame about to be rendered can still use it.
 */
class FRenderAsyncPlayerInputGameThreadDriver final : public IRenderAsyncPlayerInputDriver
{
public:
	virtual void Start(URenderAsyncPlayerInputLane& Lane) override;
	virtual void Stop() override;
	virtual void OnPublished(URenderAsyncPlayerInputLane& Lane) override;

private:
	/** Game thread. */
	bool bRunning = false;
};

/**
 * Stub: the driver that runs the frames from the render loop, once per rendered frame, apart from the game tick.
 * With it the view can show new input more than once per game tick.
 *
 * It cannot work yet. The engine has no render loop that makes frames without a game tick, thus this driver has
 * nothing to register with. IsSupported returns false and MakeDefaultDriver does not make this driver.
 *
 * @todo Replace the stub when the render loop is available:
 *  - IsSupported: return true when the render loop runs for this process.
 *  - Start: register a callback that the render loop calls once per rendered frame. The callback calls
 *    Lane.RunFrame.
 *  - Stop: remove the callback, then wait until no call of RunFrame is in flight.
 *  - OnPublished: no frame runs here. Tell the render loop about the new published state only if it needs that.
 *  - Replace TPredictedInputStateHandle for camera look with the view's StateStream entity handle carrying
 *    the look state + CutCycles, and apply the folded rotation directly to the view's camera component in
 *    the render loop (rebuilding orbit translation from pivot + rotated local offset).
 */
class FRenderAsyncPlayerInputRenderLoopDriver final : public IRenderAsyncPlayerInputDriver
{
public:
	/** False until the engine has a render loop that makes frames without a game tick. Game thread. */
	static bool IsSupported();

	virtual void Start(URenderAsyncPlayerInputLane& Lane) override;
	virtual void Stop() override;
};

namespace UE::RenderAsyncPlayerInput::Private
{
	/**
	 * The driver that a lane uses when the caller gives none: the render loop driver where it is supported, else
	 * the game-thread driver. Game thread.
	 */
	TSharedRef<IRenderAsyncPlayerInputDriver> MakeDefaultDriver();
}
