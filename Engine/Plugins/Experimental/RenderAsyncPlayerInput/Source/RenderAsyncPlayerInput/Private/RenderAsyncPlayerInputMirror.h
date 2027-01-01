// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "EnhancedPlayerInput.h"
#include "EnhancedPlayerInputAsyncMirror.h"
#include "UObject/ObjectKey.h"
#include "UObject/ObjectPtr.h"

#include "RenderAsyncPlayerInputMirror.generated.h"

class UClass;
class UInputAction;
class UInputModifier;
class UInputTrigger;

/**
 * The render mirror of a local player's Enhanced Input: the player input the render lane evaluates once
 * per rendered frame, on the lane driver's thread, mirrored from the authoritative player input after every rebuild
 * of its mappings and restricted to the predicted actions.
 *
 * It evaluates the input events one capture time at a time, so its evaluations are not once per frame: mouse
 * smoothing, which scales by the game frame's time, is off here, and the other rate-dependent modifiers and triggers
 * can evaluate differently than on the game thread. The next published state replaces whatever that changes.
 *
 * It evaluates only triggers and modifiers whose code is known to stay inside its own object: a fixed list of
 * Enhanced Input's own classes, matched exactly. An action with any other trigger or modifier, on the action or on
 * one of its mappings (a Blueprint class, a subclass, a class that reads the world or an asset), is left out of the
 * mirror, and so is an action whose chord depends on one that was left out. Such an action runs on the game thread
 * only and the view shows the game's own state for it.
 */
UCLASS(Transient)
class URenderAsyncPlayerInputMirror final : public UEnhancedPlayerInput, public IEnhancedPlayerInputAsyncMirror
{
	GENERATED_BODY()

public:
	/**
	 * The class of the first trigger or modifier that this mirror must not evaluate, or null when it may evaluate
	 * them all. Null entries are skipped.
	 */
	static const UClass* FindClassNotEvaluatedOffGameThread(TConstArrayView<TObjectPtr<UInputTrigger>> Triggers, TConstArrayView<TObjectPtr<UInputModifier>> Modifiers);

	//~ Begin UPlayerInput interface
	virtual float SmoothMouseAxis(float aMouse, int32& SampleCount, int32 Index) override;
	//~ End UPlayerInput interface

	//~ Begin IEnhancedPlayerInputAsyncMirror interface
	virtual void RestrictMirroredMappingsToActions(const TSet<TObjectPtr<const UInputAction>>& ListenedActions) override;
	virtual void StartContinuousInjection(const UInputAction* Action, const FInputActionValue& Value, const TArray<UInputModifier*>& Modifiers = {}, const TArray<UInputTrigger*>& Triggers = {}) override;
	//~ End IEnhancedPlayerInputAsyncMirror interface

#if WITH_DEV_AUTOMATION_TESTS
	int32 GetNumContinuousInjectionsForTests() const
	{
		return ContinuousInjections.Num();
	}
#endif

protected:
	//~ Begin IEnhancedPlayerInputAsyncMirror interface
	virtual TMap<TObjectPtr<const UInputAction>, FInjectedInput>& GetContinuousInjectionStorage() override;
	//~ End IEnhancedPlayerInputAsyncMirror interface

private:
	/** True when no mirrored mapping or action instance holds a trigger or modifier this mirror must not evaluate. */
	bool HoldsOnlyAllowedTriggersAndModifiers() const;

	/** Always empty (see StartContinuousInjection); the mirror interface needs the storage. */
	UPROPERTY(Transient)
	TMap<TObjectPtr<const UInputAction>, FInjectedInput> ContinuousInjections;

	/** Actions already logged as left out, so that a rebuild does not log them again. Game thread. */
	TSet<FObjectKey> ActionsReportedAsLeftOut;
};
