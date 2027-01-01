// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Subsystems/WorldSubsystem.h"
#include "UObject/ObjectPtr.h"

#include "RenderAsyncPlayerInputSubsystem.generated.h"

#define UE_API RENDERASYNCPLAYERINPUT_API

class URenderAsyncPlayerInputLane;

/**
 * Owns and ticks the render-side input lane of a game world.
 * Use URenderAsyncEnhancedInputComponent::BindPredictedAction / BindPredictedEvent to bind actions.
 */
UCLASS(MinimalAPI)
class URenderAsyncPlayerInputSubsystem final : public UTickableWorldSubsystem
{
	GENERATED_BODY()

protected:
	//~ Begin USubsystem interface
	virtual bool ShouldCreateSubsystem(UObject* Outer) const override;
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;
	//~ End USubsystem interface

	//~ Begin UTickableWorldSubsystem interface
	virtual void Tick(float DeltaTime) override;
	virtual bool IsTickable() const override;
	virtual bool IsTickableWhenPaused() const override;
	virtual TStatId GetStatId() const override;
	//~ End UTickableWorldSubsystem interface

	//~ Begin UWorldSubsystem interface
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;
	//~ End UWorldSubsystem interface

private:
	UPROPERTY(Transient)
	TObjectPtr<URenderAsyncPlayerInputLane> Lane;
};

#undef UE_API
