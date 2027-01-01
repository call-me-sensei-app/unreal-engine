// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Logging/LogScopedVerbosityOverride.h"
#include "MoverComponent.h"
#include "MoverDataModelTypes.h"
#include "MoverLog.h"
#include "MoverSimulation.h"
#include "MoverSimulationTypes.h"
#include "MoverTestBackendLiaison.h"
#include "MoverTestBlueprintModifiers.h"
#include "MoverTestInstancedModifiers.h"
#include "MoverTestObject.h"
#include "UObject/Script.h"
#include "UObject/UObjectGlobals.h"

#include <catch2/catch_test_macros.hpp>

namespace UE::Mover::Test
{
	/**
	 * A UMoverComponent sharing a test object's simulation. The test program can't run a component, so the component only
	 * forwards Blueprint calls into the simulation and the test object's liaison does the ticking.
	 */
	struct FBlueprintApiTestFixture
	{
		FBlueprintApiTestFixture()
		{
			TestObject = NewObject<UMoverTestObject>();
			TestObject->AddToRoot();

			Liaison = NewObject<UMoverTestBackendLiaison>();
			Liaison->AddToRoot();
			Liaison->Initialize(TestObject);

			Component = NewObject<UMoverComponent>(GetTransientPackage());
			Component->AddToRoot();

			Simulation = TestObject->GetSimulation();
			if (Simulation)
			{
				Component->SetSimulation(*Simulation);
				Component->K2_RegisterModifier(UTestVelocityModifier::StaticClass());
			}
		}

		~FBlueprintApiTestFixture()
		{
			Component->RemoveFromRoot();
			Component->MarkAsGarbage();
			Liaison->Uninitialize();
			Liaison->RemoveFromRoot();
			Liaison->MarkAsGarbage();
			TestObject->RemoveFromRoot();
			TestObject->MarkAsGarbage();
		}

		/** Calls a component UFUNCTION through reflection, as a Blueprint graph would. Returns its FMoverInstanceHandle result, if any. */
		FMoverInstanceHandle CallComponentFunction(FName FunctionName, UClass* LogicClass, const FMoverInstanceHandle* Handle = nullptr) const
		{
			UFunction* Function = Component->FindFunctionChecked(FunctionName);
			TArray<uint8> Params;
			Params.SetNumZeroed(Function->GetStructureSize());
			Function->InitializeStruct(Params.GetData());

			if (const FClassProperty* LogicClassProperty = CastField<FClassProperty>(Function->FindPropertyByName(TEXT("LogicClass"))))
			{
				LogicClassProperty->SetObjectPropertyValue_InContainer(Params.GetData(), LogicClass);
			}

			if (const FStructProperty* HandleProperty = CastField<FStructProperty>(Function->FindPropertyByName(TEXT("Handle"))); HandleProperty && Handle)
			{
				*HandleProperty->ContainerPtrToValuePtr<FMoverInstanceHandle>(Params.GetData()) = *Handle;
			}

			Component->ProcessEvent(Function, Params.GetData());

			FMoverInstanceHandle Result;
			if (const FStructProperty* ReturnProperty = CastField<FStructProperty>(Function->GetReturnProperty()))
			{
				Result = *ReturnProperty->ContainerPtrToValuePtr<FMoverInstanceHandle>(Params.GetData());
			}

			Function->DestroyStruct(Params.GetData());
			return Result;
		}

		FMoverInstanceHandle QueueWithDefaultData(UClass* LogicClass) const
		{
			return CallComponentFunction(GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_QueueInstancedMovementModifier), LogicClass);
		}

		void Cancel(const FMoverInstanceHandle& Handle) const
		{
			CallComponentFunction(GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_CancelInstancedMovementModifier), nullptr, &Handle);
		}

		FVector LastVelocity() const
		{
			const FMoverDefaultSyncState* SyncState = TestObject->LastSyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
			check(SyncState);
			return SyncState->GetVelocity_WorldSpace();
		}

		const FMovementModifierInstance* FindActive(const FMoverInstanceHandle& Handle) const
		{
			return TestObject->LastSyncState.InstancedMovementModifiers.FindActiveModifier(Handle);
		}

		int32 NumActive() const
		{
			return TestObject->LastSyncState.InstancedMovementModifiers.GetActiveModifiers().Num();
		}

		UMoverTestObject* TestObject = nullptr;
		UMoverTestBackendLiaison* Liaison = nullptr;
		UMoverComponent* Component = nullptr;
		UMoverSimulation* Simulation = nullptr;
	};
}

using UE::Mover::Test::FBlueprintApiTestFixture;

TEST_CASE("Mover::InstancedModifierBlueprintApi::QueueReturnsHandleThatCancels", "[Mover][InstancedMovementModifier][Blueprint]")
{
	FBlueprintApiTestFixture Fixture;
	REQUIRE(Fixture.Simulation != nullptr);
	Fixture.Liaison->Tick(0.1f);

	const FMoverInstanceHandle Handle = Fixture.QueueWithDefaultData(UTestVelocityModifier::StaticClass());
	REQUIRE(Handle.IsValid());

	// Default data has a negative duration, so the activation lasts until it's cancelled.
	Fixture.Liaison->Tick(0.1f);
	Fixture.Liaison->Tick(0.1f);
	const FMovementModifierInstance* Active = Fixture.FindActive(Handle);
	REQUIRE(Active != nullptr);
	REQUIRE(Active->GetLogicObject() != nullptr);
	CHECK(Active->GetLogicObject()->IsA<UTestVelocityModifier>());
	CHECK(Active->GetData()->DurationMs < 0.0);

	Fixture.Cancel(Handle);
	Fixture.Liaison->Tick(0.1f);
	CHECK(Fixture.FindActive(Handle) == nullptr);
	CHECK(Fixture.NumActive() == 0);
}

TEST_CASE("Mover::InstancedModifierBlueprintApi::CancelBeforeActivationPreventsIt", "[Mover][InstancedMovementModifier][Blueprint]")
{
	FBlueprintApiTestFixture Fixture;
	REQUIRE(Fixture.Simulation != nullptr);
	Fixture.Liaison->Tick(0.1f);

	const FMoverInstanceHandle Cancelled = Fixture.QueueWithDefaultData(UTestVelocityModifier::StaticClass());
	const FMoverInstanceHandle Kept = Fixture.QueueWithDefaultData(UTestVelocityModifier::StaticClass());
	REQUIRE(Cancelled.IsValid());
	REQUIRE(Kept.IsValid());
	CHECK(Cancelled != Kept);

	Fixture.Cancel(Cancelled);
	Fixture.Liaison->Tick(0.1f);
	CHECK(Fixture.FindActive(Cancelled) == nullptr);
	CHECK(Fixture.FindActive(Kept) != nullptr);
	CHECK(Fixture.NumActive() == 1);

	// Cancelling an invalid handle, or one that never activated, changes nothing.
	Fixture.Cancel(FMoverInstanceHandle());
	Fixture.Cancel(Cancelled);
	Fixture.Liaison->Tick(0.1f);
	CHECK(Fixture.FindActive(Kept) != nullptr);
	CHECK(Fixture.NumActive() == 1);
}

TEST_CASE("Mover::InstancedModifierBlueprintApi::QueueWithDataUsesACopyOfTheData", "[Mover][InstancedMovementModifier][Blueprint]")
{
	FBlueprintApiTestFixture Fixture;
	REQUIRE(Fixture.Simulation != nullptr);
	Fixture.Liaison->Tick(0.1f);
	REQUIRE(Fixture.LastVelocity().IsNearlyZero());

	FTestVelocityModifierData Data;
	Data.Velocity = FVector(0.0, 50.0, 0.0);
	Data.DurationMs = 250.0;
	const FMoverInstanceHandle Handle = Fixture.Component->QueueInstancedMovementModifierWithReflectedData(
		UTestVelocityModifier::StaticClass(), FTestVelocityModifierData::StaticStruct(), &Data);
	REQUIRE(Handle.IsValid());

	// Changes after queueing must not reach the queued activation.
	Data.Velocity = FVector(999.0, 0.0, 0.0);

	Fixture.Liaison->Tick(0.1f);
	const FMovementModifierInstance* Active = Fixture.FindActive(Handle);
	REQUIRE(Active != nullptr);
	REQUIRE(Active->GetData()->GetScriptStruct() == FTestVelocityModifierData::StaticStruct());
	const FTestVelocityModifierData* ActiveData = static_cast<const FTestVelocityModifierData*>(Active->GetData());
	CHECK(ActiveData->Velocity.Equals(FVector(0.0, 50.0, 0.0)));
	CHECK(ActiveData->DurationMs == 250.0);
	CHECK(Fixture.LastVelocity().Equals(FVector(0.0, 50.0, 0.0)));

	// The queued duration ends the activation.
	Fixture.Liaison->Tick(0.1f);
	Fixture.Liaison->Tick(0.1f);
	Fixture.Liaison->Tick(0.1f);
	CHECK(Fixture.FindActive(Handle) == nullptr);
	CHECK(Fixture.LastVelocity().IsNearlyZero());
}

TEST_CASE("Mover::BlueprintApi::WildcardNodesRejectNonStructDataWithScriptError", "[Mover][Blueprint]")
{
	FBlueprintApiTestFixture Fixture;
	REQUIRE(Fixture.Simulation != nullptr);

	const FName WildcardNodes[] =
	{
		GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_QueueLayeredMove),
		GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_QueueMovementModifier),
		GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_QueueInstantMovementEffect),
		GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_ScheduleInstantMovementEffect),
	};

	for (const FName FunctionName : WildcardNodes)
	{
		INFO(TCHAR_TO_UTF8(*FunctionName.ToString()));

		// Only Blueprint bytecode can feed a struct to the wildcard pin, so this call passes the placeholder int32 the
		// reflected signature declares. The node must reject it with a script error rather than an ensure.
		UFunction* Function = Fixture.Component->FindFunctionChecked(FunctionName);
		TArray<uint8> Params;
		Params.SetNumZeroed(Function->GetStructureSize());
		Function->InitializeStruct(Params.GetData());

		{
			LOG_SCOPE_VERBOSITY_OVERRIDE(LogScript, ELogVerbosity::Fatal);
			FScopedScriptExceptionCounter ScriptExceptions;
			Fixture.Component->ProcessEvent(Function, Params.GetData());
			CHECK(ScriptExceptions.Count == 1);
		}

		Function->DestroyStruct(Params.GetData());
	}
}

TEST_CASE("Mover::InstancedModifierBlueprintApi::InvalidRequestsReturnInvalidHandles", "[Mover][InstancedMovementModifier][Blueprint]")
{
	FBlueprintApiTestFixture Fixture;
	REQUIRE(Fixture.Simulation != nullptr);
	Fixture.Liaison->Tick(0.1f);

	{
		LOG_SCOPE_VERBOSITY_OVERRIDE(LogMover, ELogVerbosity::Fatal);

		// Not registered.
		CHECK_FALSE(Fixture.QueueWithDefaultData(UTestSimpleModifier::StaticClass()).IsValid());

		// Data that isn't an instanced modifier data type.
		const FVector NotModifierData(1.0, 2.0, 3.0);
		CHECK_FALSE(Fixture.Component->QueueInstancedMovementModifierWithReflectedData(
			UTestVelocityModifier::StaticClass(), TBaseStructure<FVector>::Get(), &NotModifierData).IsValid());

		// Modifier data of a type the logic doesn't accept.
		Fixture.Component->K2_RegisterModifier(UTestSimpleModifier::StaticClass());
		const FTestVelocityModifierData WrongData;
		CHECK_FALSE(Fixture.Component->QueueInstancedMovementModifierWithReflectedData(
			UTestSimpleModifier::StaticClass(), FTestVelocityModifierData::StaticStruct(), &WrongData).IsValid());

		// No data at all.
		CHECK_FALSE(Fixture.Component->QueueInstancedMovementModifierWithReflectedData(
			UTestVelocityModifier::StaticClass(), FTestVelocityModifierData::StaticStruct(), nullptr).IsValid());
	}

	{
		// Through the node itself. Only Blueprint bytecode can feed a struct to the wildcard pin, so this call passes the
		// placeholder int32 the reflected signature declares, which the node must reject with a script error.
		LOG_SCOPE_VERBOSITY_OVERRIDE(LogScript, ELogVerbosity::Fatal);
		FScopedScriptExceptionCounter ScriptExceptions;
		CHECK_FALSE(Fixture.CallComponentFunction(GET_FUNCTION_NAME_CHECKED(UMoverComponent, K2_QueueInstancedMovementModifierWithData),
			UTestVelocityModifier::StaticClass()).IsValid());
		CHECK(ScriptExceptions.Count == 1);
	}

	Fixture.Liaison->Tick(0.1f);
	CHECK(Fixture.NumActive() == 0);

	// A component without a simulation can't queue anything.
	UMoverComponent* ComponentWithoutSimulation = NewObject<UMoverComponent>(GetTransientPackage());
	CHECK_FALSE(ComponentWithoutSimulation->K2_QueueInstancedMovementModifier(UTestVelocityModifier::StaticClass()).IsValid());
	ComponentWithoutSimulation->MarkAsGarbage();
}
