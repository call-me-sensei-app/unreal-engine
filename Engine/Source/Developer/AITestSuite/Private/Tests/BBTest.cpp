// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AITestsCommon.h"
#include "MockBlackboardKeyType.h"
#include "BehaviorTree/BlackboardComponent.h"
#include "BehaviorTree/BlackboardData.h"
#include "BehaviorTree/Blackboard/BlackboardKeyType_Bool.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "UObject/UObjectHash.h"
#if WITH_EDITORONLY_DATA

struct FAITest_BlackboardDestroyValuesBase : public FAITestBase
{
	TWeakObjectPtr<AActor> OwnerActor;
	UBlackboardData* BlackboardData = nullptr;

	template<typename TKeyType>
	TKeyType* AddKey(const FName KeyName)
	{
		TKeyType* KeyType = NewObject<TKeyType>(BlackboardData);
		FBlackboardEntry Entry;
		Entry.EntryName = KeyName;
		Entry.KeyType = KeyType;
		BlackboardData->Keys.Add(Entry);
		return KeyType;
	}

	void RemoveKey(const FName KeyName)
	{
		BlackboardData->Keys.RemoveAll([KeyName](const FBlackboardEntry& Entry) { return Entry.EntryName == KeyName; });
	}

	int32 GetKeyID(const FName KeyName) const
	{
		return static_cast<int32>(BlackboardData->GetKeyID(KeyName));
	}

	/** @return a registered and initialized component using BlackboardData, or nullptr on failure */
	UBlackboardComponent* SpawnInitializedBlackboard()
	{
		BlackboardData->UpdateParentKeys();

		FActorSpawnParameters SpawnParameters;
		SpawnParameters.ObjectFlags = RF_Transient;
		AActor* Actor = GetWorld().SpawnActor<AActor>(SpawnParameters);
		OwnerActor = Actor;
		if (Actor == nullptr)
		{
			return nullptr;
		}

		UBlackboardComponent* Blackboard = NewObject<UBlackboardComponent>(Actor);
		if (!Blackboard->InitializeBlackboard(*BlackboardData))
		{
			return nullptr;
		}
		Blackboard->RegisterComponent();
		// an editor world does not initialize components on registration
		if (!Blackboard->HasBeenInitialized())
		{
			Blackboard->InitializeComponent();
		}
		return Blackboard;
	}

	virtual void TearDown() override
	{
		if (AActor* Actor = OwnerActor.Get())
		{
			Actor->Destroy();
		}
		FAITestBase::TearDown();
	}
};

// Removing a key from the asset while a component uses it shifts the asset's key IDs;
// DestroyValues must still free each value by the layout it was initialized with.
struct FAITest_BlackboardDestroyValuesAfterKeyRemoval : public FAITest_BlackboardDestroyValuesBase
{
	virtual bool InstantTest() override
	{
		BlackboardData = NewAutoDestroyObject<UBlackboardData>();
		UMockBlackboardKeyType* FirstKeyType = AddKey<UMockBlackboardKeyType>(TEXT("First"));
		UMockBlackboardKeyType* SecondKeyType = AddKey<UMockBlackboardKeyType>(TEXT("Second"));

		UBlackboardComponent* Blackboard = SpawnInitializedBlackboard();
		AITEST_NOT_NULL("Blackboard is spawned and initialized", Blackboard);
		AITEST_NOT_NULL("First key memory is initialized", FirstKeyType->InitializedMemory);
		AITEST_NOT_NULL("Second key memory is initialized", SecondKeyType->InitializedMemory);
		AITEST_TRUE("Keys get separate memory", FirstKeyType->InitializedMemory != SecondKeyType->InitializedMemory);

		const int32 FirstKeyID = GetKeyID(TEXT("First"));
		RemoveKey(TEXT("First"));
		AITEST_EQUAL("Second key takes the removed key's ID", GetKeyID(TEXT("Second")), FirstKeyID);
		Blackboard->DestroyComponent();

		AITEST_EQUAL("Removed key is freed once", FirstKeyType->FreedMemory.Num(), 1);
		AITEST_TRUE("Removed key frees its own memory",
			FirstKeyType->FreedMemory.Num() == 1 && FirstKeyType->FreedMemory[0] == FirstKeyType->InitializedMemory);
		AITEST_EQUAL("Remaining key is freed once", SecondKeyType->FreedMemory.Num(), 1);
		AITEST_TRUE("Remaining key frees its own memory",
			SecondKeyType->FreedMemory.Num() == 1 && SecondKeyType->FreedMemory[0] == SecondKeyType->InitializedMemory);
		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FAITest_BlackboardDestroyValuesAfterKeyRemoval, "System.AI.Blackboard.DestroyValues after key removal")

// A write through a shifted key ID lands in the removed instanced key's memory and overwrites its stored instance index;
// DestroyValues must still free that value through the component's instance of the removed key.
struct FAITest_BlackboardDestroyValuesAfterShiftedWrite : public FAITest_BlackboardDestroyValuesBase
{
	virtual bool InstantTest() override
	{
		BlackboardData = NewAutoDestroyObject<UBlackboardData>();
		UMockInstancedBlackboardKeyType* InstancedKeyType = AddKey<UMockInstancedBlackboardKeyType>(TEXT("Instanced"));
		AddKey<UBlackboardKeyType_Bool>(TEXT("Shifted"));

		UBlackboardComponent* Blackboard = SpawnInitializedBlackboard();
		AITEST_NOT_NULL("Blackboard is spawned and initialized", Blackboard);
		UMockInstancedBlackboardKeyType* KeyInstance =
			Cast<UMockInstancedBlackboardKeyType>(FindObjectWithOuter(Blackboard, UMockInstancedBlackboardKeyType::StaticClass()));
		AITEST_NOT_NULL("Component instantiated the instanced key", KeyInstance);
		AITEST_NOT_NULL("Key instance memory is initialized", KeyInstance->InitializedMemory);

		const int32 InstancedKeyID = GetKeyID(TEXT("Instanced"));
		RemoveKey(TEXT("Instanced"));
		AITEST_EQUAL("Shifted key takes the removed key's ID", GetKeyID(TEXT("Shifted")), InstancedKeyID);
		// the bool lands on the low byte of the stored instance index, so write the value that changes it
		Blackboard->SetValueAsBool(TEXT("Shifted"), InstancedKeyID == 0);
		const FBlackboardInstancedKeyMemory* RemovedKeyMemory =
			reinterpret_cast<const FBlackboardInstancedKeyMemory*>(Blackboard->GetKeyRawData(FBlackboard::FKey(InstancedKeyID)));
		AITEST_TRUE("Shifted write overwrote the removed key's instance index", RemovedKeyMemory && RemovedKeyMemory->KeyIdx != InstancedKeyID);
		Blackboard->DestroyComponent();

		AITEST_EQUAL("Key instance is freed once", KeyInstance->FreedMemory.Num(), 1);
		AITEST_TRUE("Key instance frees its own memory",
			KeyInstance->FreedMemory.Num() == 1 && KeyInstance->FreedMemory[0] == KeyInstance->InitializedMemory);
		AITEST_EQUAL("Asset key type frees nothing", InstancedKeyType->FreedMemory.Num(), 0);
		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FAITest_BlackboardDestroyValuesAfterShiftedWrite, "System.AI.Blackboard.DestroyValues after shifted write")

#endif // WITH_EDITORONLY_DATA
