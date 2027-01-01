// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosMover/ChaosMoverBlueprintLibrary.h"

#include "ChaosMover/ChaosMoverActionTypes.h"
#include "ChaosMover/ChaosMoverConsoleVariables.h"
#include "GameFramework/Actor.h"
#include "InstantMovementEffect.h"
#include "LayeredMove.h"
#include "MoverComponent.h"
#include "MoverWildcardThunkUtils.h"
#include "Physics/NetworkPhysicsComponent.h"
#include "Physics/NetworkPhysicsSettingsComponent.h"
#include "PhysicsEngine/PhysicsSettings.h"
#include "Blueprint/BlueprintExceptionInfo.h"

#define LOCTEXT_NAMESPACE "ChaosMoverBlueprintLibrary"

namespace
{
	UNetworkPhysicsComponent* GetNetworkPhysicsComponent(UMoverComponent* MoverComponent)
	{
		AActor* Owner = MoverComponent ? MoverComponent->GetOwner() : nullptr;
		return Owner ? Owner->FindComponentByClass<UNetworkPhysicsComponent>() : nullptr;
	}

	float GetSchedulingDelaySeconds(UMoverComponent* MoverComponent)
	{
		AActor* Owner = MoverComponent ? MoverComponent->GetOwner() : nullptr;
		if (!Owner) { return 0.3f; }

		if (UNetworkPhysicsSettingsComponent* SettingsComp = Owner->FindComponentByClass<UNetworkPhysicsSettingsComponent>())
		{
			return SettingsComp->GetSettings().GeneralSettings.EventSchedulingMinDelaySeconds;
		}
		return UPhysicsSettings::Get()->PhysicsPrediction.MaxSupportedLatencyPrediction;
	}

	void EnqueueLayeredMoveAction_Authority(UMoverComponent* MoverComponent, void* MovePtr,
		FStructProperty* StructProp, float DelaySeconds)
	{
		AActor* Owner = MoverComponent ? MoverComponent->GetOwner() : nullptr;
		if (!MoverComponent || !Owner || !Owner->HasAuthority()) { return; }

		UNetworkPhysicsComponent* NetPhysics = GetNetworkPhysicsComponent(MoverComponent);
		if (!ensure(NetPhysics)) { return; }

		using EActionAuthorStyle = FNetworkPhysicsActionPayload::EActionAuthorStyle;
		FChaosMoverLayeredMoveAction Action;
		Action.AuthorStyle = EActionAuthorStyle::Authority;
		TUniquePtr<FLayeredMoveBase> Cloned(reinterpret_cast<FLayeredMoveBase*>(MovePtr)->Clone());
		Action.Move.InitializeAsScriptStruct(StructProp->Struct, reinterpret_cast<const uint8*>(Cloned.Get()));

		NetPhysics->EnqueueScheduledAction_External(Action, /* SourceId = */ 0u, DelaySeconds, /* bReliable = */ true);
	}

	void EnqueueLayeredMoveInstanceAction_Authority(UMoverComponent* MoverComponent,
		TSubclassOf<ULayeredMoveLogic> MoveLogicClass, FLayeredMoveInstancedData& InstancedData, float DelaySeconds)
	{
		AActor* Owner = MoverComponent ? MoverComponent->GetOwner() : nullptr;
		if (!MoverComponent || !Owner || !Owner->HasAuthority()) { return; }

		UNetworkPhysicsComponent* NetPhysics = GetNetworkPhysicsComponent(MoverComponent);
		if (!ensure(NetPhysics)) { return; }

		using EActionAuthorStyle = FNetworkPhysicsActionPayload::EActionAuthorStyle;
		FChaosMoverLayeredMoveInstanceAction Action;
		Action.AuthorStyle = EActionAuthorStyle::Authority;
		Action.MoveLogicClass = MoveLogicClass;
		TUniquePtr<FLayeredMoveInstancedData> Cloned(InstancedData.Clone());
		Action.InstancedData.InitializeAsScriptStruct(Cloned->GetScriptStruct(), reinterpret_cast<const uint8*>(Cloned.Get()));

		NetPhysics->EnqueueScheduledAction_External(Action, /* SourceId = */ 0u, DelaySeconds, /* bReliable = */ true);
	}

	void EnqueueInstantMovementEffectAction_Authority(UMoverComponent* MoverComponent, void* EffectPtr,
		FStructProperty* StructProp, float DelaySeconds)
	{
		AActor* Owner = MoverComponent ? MoverComponent->GetOwner() : nullptr;
		if (!MoverComponent || !Owner || !Owner->HasAuthority()) { return; }

		UNetworkPhysicsComponent* NetPhysics = GetNetworkPhysicsComponent(MoverComponent);
		if (!ensure(NetPhysics)) { return; }

		using EActionAuthorStyle = FNetworkPhysicsActionPayload::EActionAuthorStyle;
		FChaosMoverInstantMovementEffectAction Action;
		Action.AuthorStyle = EActionAuthorStyle::Authority;
		TUniquePtr<FInstantMovementEffect> Cloned(reinterpret_cast<FInstantMovementEffect*>(EffectPtr)->Clone());
		Action.Effect.InitializeAsScriptStruct(StructProp->Struct, reinterpret_cast<const uint8*>(Cloned.Get()));

		NetPhysics->EnqueueScheduledAction_External(Action, /* SourceId = */ 0u, DelaySeconds, /* bReliable = */ true);
	}
}

bool UChaosMoverBlueprintLibrary::IsNetworkingMovesWithSimActions()
{
	return UE::ChaosMover::CVars::bNetworkMovesWithSimActions;
}

bool UChaosMoverBlueprintLibrary::IsNetworkingInstantMovementEffectsWithSimActions()
{
	return UE::ChaosMover::CVars::bNetworkInstantMovementEffectsWithSimActions;
}

DEFINE_FUNCTION(UChaosMoverBlueprintLibrary::execK2_QueueLayeredMove_Authority)
{
	P_GET_OBJECT(UMoverComponent, MoverComponent);
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* MovePtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);
	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FLayeredMoveBase::StaticStruct());
	if (!bHasValidStructProp || !MovePtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverBlueprintLibrary_QueueLayeredMoveAuthority_BadType", "Queue Layered Move (Authority): Move must be a struct derived from FLayeredMoveBase.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		return;
	}

	P_NATIVE_BEGIN;
	EnqueueLayeredMoveAction_Authority(MoverComponent, MovePtr, StructProp, 0.0f);
	P_NATIVE_END;
}

void UChaosMoverBlueprintLibrary::QueueLayeredMoveInstance_Authority(UMoverComponent* MoverComponent,
	TSubclassOf<ULayeredMoveLogic> MoveLogicClass, FLayeredMoveInstancedData& InstancedData)
{
	EnqueueLayeredMoveInstanceAction_Authority(MoverComponent, MoveLogicClass, InstancedData, 0.0f);
}

DEFINE_FUNCTION(UChaosMoverBlueprintLibrary::execK2_QueueInstantMovementEffect_Authority)
{
	P_GET_OBJECT(UMoverComponent, MoverComponent);
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* EffectPtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);
	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FInstantMovementEffect::StaticStruct());
	if (!bHasValidStructProp || !EffectPtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverBlueprintLibrary_QueueInstantMovementEffectAuthority_BadType", "Queue Instant Movement Effect (Authority): Effect must be a struct derived from FInstantMovementEffect.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		return;
	}

	P_NATIVE_BEGIN;
	EnqueueInstantMovementEffectAction_Authority(MoverComponent, EffectPtr, StructProp, 0.0f);
	P_NATIVE_END;
}

DEFINE_FUNCTION(UChaosMoverBlueprintLibrary::execK2_ScheduleLayeredMove_Authority)
{
	P_GET_OBJECT(UMoverComponent, MoverComponent);
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* MovePtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);
	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FLayeredMoveBase::StaticStruct());
	if (!bHasValidStructProp || !MovePtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverBlueprintLibrary_ScheduleLayeredMoveAuthority_BadType", "Schedule Layered Move (Authority): Move must be a struct derived from FLayeredMoveBase.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		return;
	}

	P_NATIVE_BEGIN;
	EnqueueLayeredMoveAction_Authority(MoverComponent, MovePtr, StructProp, GetSchedulingDelaySeconds(MoverComponent));
	P_NATIVE_END;
}

void UChaosMoverBlueprintLibrary::ScheduleLayeredMoveInstance_Authority(UMoverComponent* MoverComponent,
	TSubclassOf<ULayeredMoveLogic> MoveLogicClass, FLayeredMoveInstancedData& InstancedData)
{
	EnqueueLayeredMoveInstanceAction_Authority(MoverComponent, MoveLogicClass, InstancedData, GetSchedulingDelaySeconds(MoverComponent));
}

DEFINE_FUNCTION(UChaosMoverBlueprintLibrary::execK2_ScheduleInstantMovementEffect_Authority)
{
	P_GET_OBJECT(UMoverComponent, MoverComponent);
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* EffectPtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);
	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FInstantMovementEffect::StaticStruct());
	if (!bHasValidStructProp || !EffectPtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverBlueprintLibrary_ScheduleInstantMovementEffectAuthority_BadType", "Schedule Instant Movement Effect (Authority): Effect must be a struct derived from FInstantMovementEffect.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		return;
	}

	P_NATIVE_BEGIN;
	EnqueueInstantMovementEffectAction_Authority(MoverComponent, EffectPtr, StructProp, GetSchedulingDelaySeconds(MoverComponent));
	P_NATIVE_END;
}

#undef LOCTEXT_NAMESPACE
