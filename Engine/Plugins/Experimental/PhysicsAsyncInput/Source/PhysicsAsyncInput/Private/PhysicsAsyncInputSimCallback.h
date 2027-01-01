// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Chaos/SimCallbackObject.h"
#include "Templates/SharedPointer.h"

struct FEnhancedInputAsyncListenerThreadState;

/**
 * This sim callback drains the physics-thread input consumers and runs the Enhanced Input evaluation.
 * It runs in the ProcessInputs phase of every live physics sim step, not in a re-sim.
 */
class FPhysicsAsyncInputSimCallback final
	: public Chaos::TSimCallbackObject<Chaos::FSimCallbackNoInput, Chaos::FSimCallbackNoOutput, Chaos::ESimCallbackOptions::ProcessInputsInternal>
{
public:
	FPhysicsAsyncInputSimCallback()
	{
		ExecutionOrder = -100;
	}

	void SetThreadState(const TSharedPtr<FEnhancedInputAsyncListenerThreadState>& InThreadState)
	{
		ThreadState = InThreadState;
	}

private:
	virtual FName GetFNameForStatId() const override;
	virtual void OnProcessInputs_Internal(int32 PhysicsStep) override;

	/**
	* This gives an entry point into the queue of async player input on the physics thread.
	* It lets this SimCallback decide when to drain its queue of events.
	*/
	TSharedPtr<FEnhancedInputAsyncListenerThreadState> ThreadState;
};
