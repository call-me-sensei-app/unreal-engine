// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncPlayerInputSubsystem.h"

#include "CoreGlobals.h"
#include "Misc/CoreMisc.h"
#include "RenderAsyncPlayerInputLane.h"
#include "Stats/Stats.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(RenderAsyncPlayerInputSubsystem)

bool URenderAsyncPlayerInputSubsystem::ShouldCreateSubsystem(UObject* Outer) const
{
	if (!Super::ShouldCreateSubsystem(Outer))
	{
		return false;
	}

	// The render lane needs a local player that pumps real devices.
	return !IsRunningCommandlet() && !IsRunningDedicatedServer();
}

bool URenderAsyncPlayerInputSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void URenderAsyncPlayerInputSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	Lane = NewObject<URenderAsyncPlayerInputLane>(this);
	Lane->Initialize();
}

void URenderAsyncPlayerInputSubsystem::Deinitialize()
{
	Lane->Deinitialize();

	Super::Deinitialize();
}

void URenderAsyncPlayerInputSubsystem::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	// Tickable objects tick after the actors and before the camera update: the state is final for this tick, and the
	// game-thread stand-in driver presents the frame the camera is about to use.
	Lane->Tick();
}

bool URenderAsyncPlayerInputSubsystem::IsTickable() const
{
	// Nothing bound and no listener, nothing to do: a world that does not use predicted bindings pays no tick. The
	// tick after the last binding goes still runs, because that tick shuts the listener down.
	return Super::IsTickable() && Lane != nullptr && Lane->NeedsTick();
}

bool URenderAsyncPlayerInputSubsystem::IsTickableWhenPaused() const
{
	return true;
}

TStatId URenderAsyncPlayerInputSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(URenderAsyncPlayerInputSubsystem, STATGROUP_Tickables);
}
