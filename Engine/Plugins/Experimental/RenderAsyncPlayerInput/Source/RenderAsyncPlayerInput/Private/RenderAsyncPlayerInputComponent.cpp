// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncPlayerInputComponent.h"

#include "CoreGlobals.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "EnhancedInputSubsystems.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "InputAction.h"
#include "Misc/AssertionMacros.h"
#include "RenderAsyncPlayerInputLane.h"
#include "RenderAsyncPlayerInputLog.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(RenderAsyncPlayerInputComponent)

namespace UE::RenderAsyncPlayerInput::Private
{
	/** Resolves the owning APlayerController from either an APlayerController or a possessed APawn. */
	static const APlayerController* ResolveOwningPlayerController(const AActor* Owner)
	{
		if (const APlayerController* PC = Cast<APlayerController>(Owner))
		{
			return PC;
		}
		if (const APawn* Pawn = Cast<APawn>(Owner))
		{
			return Pawn->GetController<APlayerController>();
		}
		return nullptr;
	}

	/** Resolves the player's Enhanced Input subsystem from the component's owning APlayerController or APawn. */
	static UEnhancedInputLocalPlayerSubsystem* ResolvePlayerSubsystem(const UEnhancedInputComponent* InputComponent)
	{
		if (InputComponent == nullptr)
		{
			return nullptr;
		}
		if (const APlayerController* PC = ResolveOwningPlayerController(InputComponent->GetOwner()))
		{
			if (const ULocalPlayer* LocalPlayer = PC->GetLocalPlayer())
			{
				return ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(LocalPlayer);
			}
		}
		return nullptr;
	}

	bool FPredictedStateStorage::AcceptsSource(const UEnhancedInputComponent& Source)
	{
		check(IsInGameThread());
		const UEnhancedInputComponent* First = FirstSource.Get();
		if (!First)
		{
			FirstSource = &Source;
			return true;
		}
		if (First == &Source || First->GetOwner() == Source.GetOwner())
		{
			return true;
		}
		const APlayerController* Controller = ResolveOwningPlayerController(First->GetOwner());
		return Controller && Controller == ResolveOwningPlayerController(Source.GetOwner());
	}
}

void URenderAsyncEnhancedInputComponent::ClearActionBindings()
{
	ClearPredictedBindings();
	Super::ClearActionBindings();
}

void URenderAsyncEnhancedInputComponent::OnUnregister()
{
	if (IsInGameThread())
	{
		ClearPredictedBindings();
	}
	Super::OnUnregister();
}

void URenderAsyncEnhancedInputComponent::BeginDestroy()
{
	if (IsInGameThread())
	{
		ClearPredictedBindings();
	}
	Super::BeginDestroy();
}

void URenderAsyncEnhancedInputComponent::RemovePredictedEvent(const uint64 EventBindingHandle)
{
	check(IsInGameThread());

	if (EventBindingHandle != 0)
	{
		if (URenderAsyncPlayerInputLane* Lane = URenderAsyncPlayerInputLane::FindForWorld(GetWorld()))
		{
			Lane->RemoveEventBinding(*this, EventBindingHandle);
		}
	}
}

void URenderAsyncEnhancedInputComponent::ClearPredictedBindings()
{
	check(IsInGameThread());

	for (const uint32 GameHandle : PredictedGameBindingHandles)
	{
		RemoveBindingByHandle(GameHandle);
	}
	PredictedGameBindingHandles.Reset();

	if (URenderAsyncPlayerInputLane* Lane = URenderAsyncPlayerInputLane::FindForWorld(GetWorld()))
	{
		Lane->RemoveBindingsOfComponent(*this);
	}
}

FEnhancedInputActionEventBinding& URenderAsyncEnhancedInputComponent::BindPredictedActionErased(
	const UInputAction* Action,
	const ETriggerEvent TriggerEvent,
	const UE::RenderAsyncPlayerInput::EPredictedInputKind InputKind,
	TSharedPtr<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> StateStorage,
	const UE::RenderAsyncPlayerInput::Private::FPredictedStateHandlerErased Handler)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Private;
	check(IsInGameThread());

	UEnhancedInputLocalPlayerSubsystem* Player = ResolvePlayerSubsystem(this);
	if (Player == nullptr && Cast<APlayerController>(GetOwner()) == nullptr && Cast<APawn>(GetOwner()) == nullptr)
	{
		UE_LOGF(LogRenderAsyncPlayerInput, Warning, "URenderAsyncEnhancedInputComponent::BindPredictedAction('%ls'): owner '%ls' is neither an APlayerController nor an APawn; render prediction cannot resolve a player.",
			*GetNameSafe(Action), *GetNameSafe(GetOwner()));
	}
	URenderAsyncPlayerInputLane* Lane = URenderAsyncPlayerInputLane::FindForWorld(GetWorld());

	const bool bIsDelta = InputKind == EPredictedInputKind::Delta || TriggerEvent != ETriggerEvent::Triggered;

	if (StateStorage && Handler && !StateStorage->AcceptsSource(*this))
	{
		UE_LOGF(LogRenderAsyncPlayerInput, Warning, "Predicted state already belongs to another controller. Suppressing '%ls' on both lanes.", *GetNameSafe(Action));
	}
	const TWeakObjectPtr<const URenderAsyncEnhancedInputComponent> WeakSource(this);
	FEnhancedInputActionEventBinding& Binding = BindActionInstanceLambda(Action, TriggerEvent,
		[WeakSource, bIsDelta, StateStorage, Handler](const FInputActionInstance& ActionInstance)
		{
			const URenderAsyncEnhancedInputComponent* Source = WeakSource.Get();
			if (!Source || !Handler || !StateStorage || StateStorage->IsReleased() || !StateStorage->AcceptsSource(*Source))
			{
				return;
			}
			FPredictedInputParams Params;
			Params.Value = ActionInstance.GetValue();
			Params.TriggerEvent = ActionInstance.GetTriggerEvent();
			Params.bIsDelta = bIsDelta;
			Params.DeltaTime = bIsDelta ? 0.0f : ActionInstance.GetEvaluationDeltaTime();
			Params.bIsPredicted = false;
			Handler(Params, StateStorage->GetGameStateBytes());
		});

	const uint32 GameHandle = Binding.GetHandle();
	PredictedGameBindingHandles.Add(GameHandle);

	// Register the Render-Thread half with the world's render lane, linked to GameHandle for automatic pruning.
	if (Lane != nullptr && Action != nullptr && StateStorage.IsValid() && !StateStorage->IsReleased() && Handler)
	{
		Lane->AddStateBinding(Player, *this, GameHandle, *Action, TriggerEvent, InputKind, StateStorage.ToSharedRef(), Handler);
	}

	return Binding;
}

uint64 URenderAsyncEnhancedInputComponent::BindPredictedEventErased(
	const UInputAction* Action,
	const ETriggerEvent TriggerEvent,
	TSharedPtr<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> EligibilityStorage,
	const UE::RenderAsyncPlayerInput::Private::FPredictedEventHandlerErased Handler)
{
	using namespace UE::RenderAsyncPlayerInput::Private;
	check(IsInGameThread());

	UEnhancedInputLocalPlayerSubsystem* Player = ResolvePlayerSubsystem(this);
	if (Player == nullptr && Cast<APlayerController>(GetOwner()) == nullptr && Cast<APawn>(GetOwner()) == nullptr)
	{
		UE_LOGF(LogRenderAsyncPlayerInput, Warning, "URenderAsyncEnhancedInputComponent::BindPredictedEvent('%ls'): owner '%ls' is neither an APlayerController nor an APawn; render prediction cannot resolve a player.",
			*GetNameSafe(Action), *GetNameSafe(GetOwner()));
	}
	URenderAsyncPlayerInputLane* Lane = URenderAsyncPlayerInputLane::FindForWorld(GetWorld());

	// Strictly one-directional (GT -> RT): RT runs the presentation-only handler once per batch against GT-published
	// EligibilityState. Nothing is ever sent from RT back to GT.
	if (Lane != nullptr && Action != nullptr && EligibilityStorage.IsValid() && !EligibilityStorage->IsReleased() && Handler)
	{
		if (!EligibilityStorage->AcceptsSource(*this))
		{
			return 0;
		}
		return Lane->AddEventBinding(Player, *this, *Action, TriggerEvent, EligibilityStorage.ToSharedRef(), Handler);
	}
	return 0;
}
