// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PhysicsAsyncInputSettings.h"

#include "EnhancedPlayerInputAsyncMirror.h"
#include "PhysicsAsyncPlayerInput.h"

UPhysicsAsyncInputSettings::UPhysicsAsyncInputSettings()
{
	CategoryName = TEXT("Input");
}

UClass* UPhysicsAsyncInputSettings::GetPhysicsPlayerInputClass() const
{
	check(IsInGameThread());

	// Unset is the normal default-project state, not a configuration error.
	if (PhysicsPlayerInputClass.IsNull())
	{
		return UPhysicsAsyncPlayerInput::StaticClass();
	}

	UClass* Resolved = PhysicsPlayerInputClass.LoadSynchronous();
	const bool bValid = Resolved != nullptr
		&& !Resolved->HasAnyClassFlags(CLASS_Abstract)
		&& Resolved->IsChildOf(UEnhancedPlayerInput::StaticClass())
		&& Resolved->ImplementsInterface(UEnhancedPlayerInputAsyncMirror::StaticClass());

	if (!ensureMsgf(bValid,
		TEXT("PhysicsAsyncInputSettings: PhysicsPlayerInputClass '%s' must be a concrete UEnhancedPlayerInput subclass implementing EnhancedPlayerInputAsyncMirror - falling back to %s."),
		*PhysicsPlayerInputClass.ToString(), *UPhysicsAsyncPlayerInput::StaticClass()->GetName()))
	{
		return UPhysicsAsyncPlayerInput::StaticClass();
	}

	return Resolved;
}
