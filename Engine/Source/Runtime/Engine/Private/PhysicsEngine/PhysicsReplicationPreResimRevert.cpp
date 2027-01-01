// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PhysicsEngine/PhysicsReplicationPreResimRevert.h"
#include "HAL/IConsoleManager.h"
#include "PhysicsReplication.h"
#include "PhysicsReplicationInterface.h"

namespace PhysicsReplicationPreResimRevertCVars
{
	bool bRevertPreResimStateAfterGameCallbacks = true;
	static FAutoConsoleVariableRef CVarRevertPreResimStateAfterGameCallbacks(
		TEXT("np2.Resim.RevertPreResimStateAfterGameCallbacks"),
		bRevertPreResimStateAfterGameCallbacks,
		TEXT("When true, the revert of Default and PredictiveInterpolation replicated objects to their pre-resim state on the final resimulation step runs after the game PostSolve callbacks (ExecutionOrder 19000), so a game callback that integrates in PostSolve does not move the reverted state. When false, the revert runs in the physics replication PostSolve callback at ExecutionOrder 0. Can be changed at runtime."));
}

FPhysicsReplicationPreResimRevertAsync::FPhysicsReplicationPreResimRevertAsync(FPhysicsReplicationAsync* InPhysicsReplicationAsync)
	: PhysicsReplicationAsync(InPhysicsReplicationAsync)
{
	ExecutionOrder = static_cast<int16>(EPhysicsReplicationCallbackOrder::PhysicsReplicationPreResimRevert);
}

bool FPhysicsReplicationPreResimRevertAsync::IsEnabled()
{
	return PhysicsReplicationPreResimRevertCVars::bRevertPreResimStateAfterGameCallbacks;
}

FName FPhysicsReplicationPreResimRevertAsync::GetFNameForStatId() const
{
	const static FLazyName StaticName("FPhysicsReplicationPreResimRevertAsyncCallback");
	return StaticName;
}

void FPhysicsReplicationPreResimRevertAsync::OnPostSolve_Internal()
{
	if (IsEnabled() && PhysicsReplicationAsync)
	{
		PhysicsReplicationAsync->RevertToPreResimState_Internal();
	}
}
