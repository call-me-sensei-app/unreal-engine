// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Queue.h"
#include "Containers/Set.h"
#include "EnhancedPlayerInput.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "UObject/Interface.h"

#include "EnhancedPlayerInputAsyncMirror.generated.h"

#define UE_API ENHANCEDINPUT_API

class UEnhancedInputUserSettings;
class UInputAction;
class UInputModifier;
class UInputTrigger;
struct FInputActionValue;

UINTERFACE(MinimalAPI, Experimental, meta = (CannotImplementInterfaceInBlueprint))
class UEnhancedPlayerInputAsyncMirror : public UInterface
{
	GENERATED_BODY()
};

/**
 * The contract for a player input that mirrors an authoritative local player's Enhanced Input
 * state so an async input listener can evaluate it off the game thread.
 *
 * Implement on a UEnhancedPlayerInput subclass so game-specific input processing (deadzones etc.) runs on the async lane too.
 */
class IEnhancedPlayerInputAsyncMirror
{
	GENERATED_BODY()

public:
	/**
	 * Re-apply the authoritative player input's applied mapping contexts (with priorities) and
	 * input mode, then rebuild control mappings against the given user settings, so this mirror
	 * resolves rebinds and input-mode filtering identically to the game-thread player input.
	 * Game thread, synchronized by the owning listener against the async evaluation.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void MirrorFromAuthoritative(const UEnhancedPlayerInput* SourcePlayerInput, UEnhancedInputUserSettings* UserSettings);

	/**
	 * Drop every mirrored key mapping (and its action instance data) whose action nothing on the async
	 * lane listens to, so each async evaluation only walks the mappings it can dispatch. The authoritative
	 * player input keeps evaluating the full set, so this changes nothing for the game thread.
	 *
	 * Call after MirrorFromAuthoritative, and again (after a fresh MirrorFromAuthoritative) whenever the
	 * listened set changes. Game thread, synchronized by the owning listener against the async evaluation.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void RestrictMirroredMappingsToActions(const TSet<TObjectPtr<const UInputAction>>& ListenedActions);

	/**
	 * Start (or restart) injecting an action every async evaluation. The modifiers and triggers are
	 * duplicated so the mirror owns its own stateful instances, which the async thread evaluates
	 * independently of the authoritative subsystem's copies.
	 * Game thread, synchronized by the owning listener against the async evaluation.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void StartContinuousInjection(const UInputAction* Action, const FInputActionValue& Value, const TArray<UInputModifier*>& Modifiers = {}, const TArray<UInputTrigger*>& Triggers = {});

	/** Change the raw value of an active injection, preserving its modifier/trigger state. No-op if the action isn't being injected. */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void UpdateContinuousInjectionValue(const UInputAction* Action, const FInputActionValue& Value);

	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void StopContinuousInjection(const UInputAction* Action);

	/** Async evaluation thread, once per evaluation before ProcessInputStack, synchronized by the owning listener. */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void ApplyContinuousInjections();

	/**
	 * Start receiving the source player input's simulated key events (FInputKeyEventArgs::IsSimulatedInput,
	 * e.g. synthetic touch-button keys), which never pass through the platform input pump. Forward only while
	 * the async evaluation calls ApplySimulatedKeyEvents, or the queue grows without bound.
	 * Game thread.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API void StartForwardingSimulatedKeys(UEnhancedPlayerInput* SourcePlayerInput);

	/**
	 * Stop receiving the source's simulated key events and discard any still queued.
	 * Game thread, synchronized by the owning listener against the async evaluation.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API void StopForwardingSimulatedKeys(UEnhancedPlayerInput* SourcePlayerInput);

	/**
	 * Called on the game thread for each simulated key event a forwarding source receives. The default queues
	 * presses and axis events, but repeats and releases only for keys whose press it queued: a source
	 * synthesizes releases for every held key when it flushes, and those must not release keys a device is
	 * still holding in this mirror.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void HandleSourceSimulatedKeyEvent(const FInputKeyEventArgs& Args);

	/**
	 * Async evaluation thread, once per evaluation after device input is drained and before ProcessInputStack,
	 * synchronized by the owning listener.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void ApplySimulatedKeyEvents();

	/**
	 * Discard queued simulated key events and forget which presses were forwarded.
	 * Game thread, synchronized by the owning listener against the async evaluation.
	 */
	UE_EXPERIMENTAL(6.0, "Async player-input mirroring is experimental")
	UE_API virtual void DiscardSimulatedKeyEvents();

protected:

	/**
	 * The injected input data storage. Interfaces cannot hold UPROPERTY state, and the injected
	 * instanced modifiers/triggers (see FInjectedInput) must stay GC-reachable. so the
	 * implementing player input declares something like this:
	 * 
	 *   UPROPERTY(Transient) 
	 *   TMap<TObjectPtr<const UInputAction>, FInjectedInput> ContinuousInjections;
	 * 
	 * and returns it here.
	 */
	virtual TMap<TObjectPtr<const UInputAction>, FInjectedInput>& GetContinuousInjectionStorage() = 0;

	/** Game-thread producer, async-evaluation consumer. */
	TQueue<FInputKeyEventArgs, EQueueMode::Mpsc> QueuedSimulatedKeyEvents;

	/** Keys whose simulated press was queued, so their repeats and releases are too. Game thread. */
	TSet<FKey> ForwardedSimulatedKeys;
};

#undef UE_API
