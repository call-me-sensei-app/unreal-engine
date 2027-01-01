// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Chaos/SimCallbackObject.h"
#include "UObject/NameTypes.h"

class FPhysicsReplicationAsync;

/**
 * Runs the pre-resim revert of FPhysicsReplicationAsync in PostSolve, ordered after the game PostSolve callbacks.
 * A game callback that integrates the position in PostSolve would otherwise integrate the reverted state once more.
 * Only the revert moves; target application in PreSimulate and the decay in PostIntegrate keep their order.
 */
class FPhysicsReplicationPreResimRevertAsync : public Chaos::TSimCallbackObject<
	Chaos::FSimCallbackNoInput,
	Chaos::FSimCallbackNoOutput,
	Chaos::ESimCallbackOptions::PostSolve>
{
public:
	explicit FPhysicsReplicationPreResimRevertAsync(FPhysicsReplicationAsync* InPhysicsReplicationAsync);

	/** True when the revert runs in this callback, false when it runs in FPhysicsReplicationAsync::OnPostSolve_Internal. Read on the physics thread each step. */
	static bool IsEnabled();

private:
	virtual FName GetFNameForStatId() const override;
	/** Must exist: the solver calls OnPreSimulate_Internal on every callback with a simulation option, and the base is check(false) */
	virtual void OnPreSimulate_Internal() override {}
	virtual void OnPostSolve_Internal() override;

	/** Owned by the same FPhysicsReplication, which unregisters both callbacks together */
	FPhysicsReplicationAsync* PhysicsReplicationAsync;
};
