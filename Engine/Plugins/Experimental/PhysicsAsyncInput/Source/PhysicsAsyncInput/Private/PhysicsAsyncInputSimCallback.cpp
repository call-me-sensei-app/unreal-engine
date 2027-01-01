// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PhysicsAsyncInputSimCallback.h"

#include "EnhancedInputAsyncListener.h"
#include "PBDRigidsSolver.h"
#include "UObject/NameTypes.h"

FName FPhysicsAsyncInputSimCallback::GetFNameForStatId() const
{
	constexpr static FLazyName StaticName("FPhysicsAsyncInputSimCallback");
	return StaticName;
}

void FPhysicsAsyncInputSimCallback::OnProcessInputs_Internal(int32 PhysicsStep)
{
	// A re-sim already has its own replay input. Do not evaluate the input twice for it.
	const Chaos::FPhysicsSolverBase* MySolver = GetSolver();
	if (!MySolver || MySolver->IsResimming())
	{
		return;
	}

	if (ThreadState.IsValid())
	{
		// Drain the queue of input events from the input thread here on the physics thread.
		// Then fire the Enhanced Input events that occurred.
		ThreadState->Evaluate(static_cast<float>(GetSolver()->GetLastDt()));
	}
}
