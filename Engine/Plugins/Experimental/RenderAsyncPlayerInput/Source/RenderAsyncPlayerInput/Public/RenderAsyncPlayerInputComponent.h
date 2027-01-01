// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "EnhancedInputComponent.h"
#include "InputTriggers.h"
#include "Misc/CoreMiscDefines.h"
#include "RenderAsyncPlayerInputState.h"
#include "Templates/Identity.h"
#include "Templates/SharedPointer.h"
#include "Templates/UnrealTemplate.h"

#include "RenderAsyncPlayerInputComponent.generated.h"

#define UE_API RENDERASYNCPLAYERINPUT_API

class UInputAction;

/**
 * Enhanced Input component subclass with first-class predicted state & presentation event bindings for
 * StateStream / render-loop integration. Works on both APlayerController and possessed APawn owners.
 *
 * Strictly one-directional pipeline (Game Thread -> Render Thread):
 * - Game Thread owns authoritative state via TPredictedInputStateHandle<T>::Game() and publishes snapshots.
 * - Render Thread evaluates input after the published cut onto a copy of that snapshot and writes Presented.
 * - Nothing is ever sent from the Render Thread back to the Game Thread.
 *
 * Usage:
 *   auto* RenderInput = CastChecked<URenderAsyncEnhancedInputComponent>(InputComponent);
 *   LookState = RenderInput->CreatePredictedState<FLookState>();
 *   RenderInput->BindPredictedAction(IA_MouseLook, ETriggerEvent::Triggered, EPredictedInputKind::Delta, LookState, &ApplyMouseLook);
 *   RenderInput->BindPredictedAction(IA_StickLook, ETriggerEvent::Triggered, EPredictedInputKind::Rate, LookState, &ApplyStickLook);
 */
UCLASS(Transient, MinimalAPI)
class URenderAsyncEnhancedInputComponent : public UEnhancedInputComponent
{
	GENERATED_BODY()

public:
	UE_API virtual void ClearActionBindings() override;

	//~ Begin UActorComponent interface
	UE_API virtual void OnUnregister() override;
	//~ End UActorComponent interface

	//~ Begin UObject interface
	UE_API virtual void BeginDestroy() override;
	//~ End UObject interface

	/**
	 * Creates a move-only owning handle for a predicted input state (following StateStream's handle idiom).
	 */
	template<UE::RenderAsyncPlayerInput::CRenderInputState TState>
	UE_EXPERIMENTAL(6.0, "Render async player input is experimental")
	UE::RenderAsyncPlayerInput::TPredictedInputStateHandle<TState> CreatePredictedState(const TState& InitialValue = TState()) const
	{
		return UE::RenderAsyncPlayerInput::TPredictedInputStateHandle<TState>::Create(InitialValue);
	}

	/**
	 * Single binding for a continuous predicted state (e.g. camera look).
	 *
	 * Binds the same stateless Handler on BOTH the Game Thread (on this component) and the Render Thread
	 * (on the world's URenderAsyncPlayerInputLane):
	 * - InputKind explicitly declares Delta (mouse counts, button edges) vs Rate (held stick), ensuring
	 *   consistent bIsDelta and DeltaTime semantics across GT and RT without runtime key-sniffing.
	 *   Each bound UInputAction has one EPredictedInputKind; for inputs combining both (e.g. mouse + stick look),
	 *   bind separate Delta and Rate UInputActions to the same TPredictedInputStateHandle.
	 * - Removing the returned binding via RemoveBindingByHandle / ClearActionBindings automatically prunes
	 *   the render-side half on the next lane tick.
	 * - Handler must be a stateless function pointer or non-capturing lambda (capturing `this` or UObject
	 *   member functions is a compile error; by convention, do not access globals or non-state memory).
	 */
	template<UE::RenderAsyncPlayerInput::CRenderInputState TState>
	UE_EXPERIMENTAL(6.0, "Render async player input is experimental")
	FEnhancedInputActionEventBinding& BindPredictedAction(
		const UInputAction* Action,
		ETriggerEvent TriggerEvent,
		UE::RenderAsyncPlayerInput::EPredictedInputKind InputKind,
		const UE::RenderAsyncPlayerInput::TPredictedInputStateHandle<TState>& State,
		TIdentity_T<UE::RenderAsyncPlayerInput::TPredictedStateHandler<TState>> Handler)
	{
		using namespace UE::RenderAsyncPlayerInput;
		Private::FPredictedStateHandlerErased Callback;
		if (Handler)
		{
			Callback = [Handler](const FPredictedInputParams& Input, void* Data)
			{
				Handler(Input, *static_cast<TState*>(Data));
			};
		}
		return BindPredictedActionErased(
			Action,
			TriggerEvent,
			InputKind,
			State.GetStorageInternal(),
			MoveTemp(Callback));
	}

	/**
	 * Render-thread presentation-only binding for a discrete one-shot effect (e.g. muzzle flash).
	 *
	 * Strictly one-directional (GT -> RT):
	 * - Gameplay binds authoritative Fire logic on GT via normal BindAction() and publishes eligibility
	 *   into EligibilityState.
	 * - On RT, Handler fires AT MOST ONCE per evaluation batch (independent of CutCycles) against the
	 *   immutable GT-published EligibilityState, receiving EventCycles and EventSequence for local reconciliation.
	 * - Returns a handle that can be passed to RemovePredictedEvent() (0 if registration failed).
	 */
	template<UE::RenderAsyncPlayerInput::CRenderInputState TState>
	UE_EXPERIMENTAL(6.0, "Render async player input is experimental")
	uint64 BindPredictedEvent(
		const UInputAction* Action,
		ETriggerEvent TriggerEvent,
		const UE::RenderAsyncPlayerInput::TPredictedInputStateHandle<TState>& EligibilityState,
		TIdentity_T<UE::RenderAsyncPlayerInput::TPredictedEventHandler<TState>> Handler)
	{
		using namespace UE::RenderAsyncPlayerInput;
		Private::FPredictedEventHandlerErased Callback;
		if (Handler)
		{
			Callback = [Handler](const FPredictedInputParams& Input, const void* Data)
			{
				Handler(Input, *static_cast<const TState*>(Data));
			};
		}
		return BindPredictedEventErased(
			Action,
			TriggerEvent,
			EligibilityState.GetStorageInternal(),
			MoveTemp(Callback));
	}

	/** Removes a single predicted event binding returned by BindPredictedEvent(). */
	UE_API void RemovePredictedEvent(uint64 EventBindingHandle);

	/** Removes BOTH the game-thread and render-side predicted bindings registered on this component. */
	UE_API void ClearPredictedBindings();

private:
	UE_API FEnhancedInputActionEventBinding& BindPredictedActionErased(
		const UInputAction* Action,
		ETriggerEvent TriggerEvent,
		UE::RenderAsyncPlayerInput::EPredictedInputKind InputKind,
		TSharedPtr<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> StateStorage,
		UE::RenderAsyncPlayerInput::Private::FPredictedStateHandlerErased Handler);

	UE_API uint64 BindPredictedEventErased(
		const UInputAction* Action,
		ETriggerEvent TriggerEvent,
		TSharedPtr<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> EligibilityStorage,
		UE::RenderAsyncPlayerInput::Private::FPredictedEventHandlerErased Handler);

	/** Enhanced Input binding handles created by BindPredictedAction so ClearPredictedBindings removes both halves. */
	TArray<uint32> PredictedGameBindingHandles;
};

#undef UE_API
