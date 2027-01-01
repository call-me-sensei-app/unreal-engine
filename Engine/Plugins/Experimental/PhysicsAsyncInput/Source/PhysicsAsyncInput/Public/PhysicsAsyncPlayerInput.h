// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "EnhancedPlayerInput.h"
#include "EnhancedPlayerInputAsyncMirror.h"

#include "PhysicsAsyncPlayerInput.generated.h"

class UEnhancedInputUserSettings;

/**
 * The default player input evaluated on the physics thread by UPhysicsPlayerInputListenerSubsystem,
 * used whenever UPhysicsAsyncInputSettings does not name a game-specific class.
 *
 * It is a MIRROR of an authoritative local player's Enhanced Input state to the physics thread.
 *
 * This is used to evaluate enhanced input action state on the physics thread.
 * All key mappings are copied to this object from the game thread when its created,
 * this just drives the delegate evaluation.
 *
 * Games with their own UEnhancedPlayerInput subclass should implement IEnhancedPlayerInputAsyncMirror
 * on a subclass of it instead
 */
UCLASS(MinimalAPI, Transient, Experimental)
class UPhysicsAsyncPlayerInput : public UEnhancedPlayerInput, public IEnhancedPlayerInputAsyncMirror
{
	GENERATED_BODY()

public:	

	//~ Begin IEnhancedPlayerInputAsyncMirror interface
	virtual TMap<TObjectPtr<const UInputAction>, FInjectedInput>& GetContinuousInjectionStorage() override;
	//~ End IEnhancedPlayerInputAsyncMirror interface

private:

	UPROPERTY(Transient)
	TMap<TObjectPtr<const UInputAction>, FInjectedInput> ContinuousInjections;
};
