// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BehaviorTree/Blackboard/BlackboardKeyType.h"

#include "MockBlackboardKeyType.generated.h"

/** Key type holding an int32 that records which value memory it initialized and freed. */
UCLASS(HideDropdown)
class UMockBlackboardKeyType : public UBlackboardKeyType
{
	GENERATED_BODY()

public:
	UMockBlackboardKeyType(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());

	const uint8* InitializedMemory = nullptr;
	TArray<const uint8*> FreedMemory;

protected:
	virtual void InitializeMemory(UBlackboardComponent& OwnerComp, uint8* MemoryBlock) override;
	virtual void FreeMemory(UBlackboardComponent& OwnerComp, uint8* MemoryBlock) override;
};

/** Instanced variant: the component's duplicate of this key type records the memory, the asset's key type does not. */
UCLASS(HideDropdown)
class UMockInstancedBlackboardKeyType : public UMockBlackboardKeyType
{
	GENERATED_BODY()

public:
	UMockInstancedBlackboardKeyType(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
};
