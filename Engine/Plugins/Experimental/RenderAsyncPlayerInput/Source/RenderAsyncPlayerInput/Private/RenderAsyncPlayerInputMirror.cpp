// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncPlayerInputMirror.h"

#include "Containers/Map.h"
#include "CoreGlobals.h"
#include "EnhancedActionKeyMapping.h"
#include "InputAction.h"
#include "InputModifiers.h"
#include "InputTriggers.h"
#include "Misc/AssertionMacros.h"
#include "RenderAsyncPlayerInputLog.h"
#include "Templates/Casts.h"
#include "UObject/Class.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(RenderAsyncPlayerInputMirror)

namespace UE::RenderAsyncPlayerInput::Private
{
	/**
	 * Exact classes, not IsA: a subclass, native or Blueprint, overrides the evaluation with code this list knows
	 * nothing about. Left out on purpose: the timed triggers (they read the world's time dilation), the combo
	 * trigger (it reads actions the mirror does not keep).
	 */
	static bool IsTriggerClassAllowed(const UClass* Class)
	{
		return Class == UInputTriggerDown::StaticClass()
			|| Class == UInputTriggerPressed::StaticClass()
			|| Class == UInputTriggerReleased::StaticClass()
			|| Class == UInputTriggerChordAction::StaticClass()
			|| Class == UInputTriggerChordBlocker::StaticClass();
	}

	/**
	 * Left out on purpose:
	 * - User response curve (reads curve assets) and FOV scaling (reads the player's camera).
	 * - ScaleByDeltaTime, Smooth, SmoothDelta (incompatible with the two-pass UE_SMALL_NUMBER hold evaluation;
	 *   handlers receive explicit FPredictedInputParams::DeltaTime instead).
	 */
	static bool IsModifierClassAllowed(const UClass* Class)
	{
		return Class == UInputModifierDeadZone::StaticClass()
			|| Class == UInputModifierScalar::StaticClass()
			|| Class == UInputModifierNegate::StaticClass()
			|| Class == UInputModifierSwizzleAxis::StaticClass()
			|| Class == UInputModifierResponseCurveExponential::StaticClass()
			|| Class == UInputModifierToWorldSpace::StaticClass();
	}

	using FLeftOutActions = TMap<TObjectPtr<const UInputAction>, const UClass*>;

	/** What left out the action a chord trigger in Triggers depends on, or null when none of them was left out. */
	static const UClass* FindReasonChordIsLeftOut(TConstArrayView<TObjectPtr<UInputTrigger>> Triggers, const FLeftOutActions& LeftOut)
	{
		for (const TObjectPtr<UInputTrigger>& Trigger : Triggers)
		{
			if (const UInputTriggerChordAction* Chord = Cast<UInputTriggerChordAction>(Trigger))
			{
				if (const UClass* const* Reason = LeftOut.Find(Chord->ChordAction))
				{
					return *Reason;
				}
			}
		}
		return nullptr;
	}
}

const UClass* URenderAsyncPlayerInputMirror::FindClassNotEvaluatedOffGameThread(TConstArrayView<TObjectPtr<UInputTrigger>> Triggers, TConstArrayView<TObjectPtr<UInputModifier>> Modifiers)
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	for (const TObjectPtr<UInputTrigger>& Trigger : Triggers)
	{
		if (Trigger != nullptr && !IsTriggerClassAllowed(Trigger->GetClass()))
		{
			return Trigger->GetClass();
		}
	}
	for (const TObjectPtr<UInputModifier>& Modifier : Modifiers)
	{
		if (Modifier != nullptr && !IsModifierClassAllowed(Modifier->GetClass()))
		{
			return Modifier->GetClass();
		}
	}
	return nullptr;
}

float URenderAsyncPlayerInputMirror::SmoothMouseAxis(float aMouse, int32& SampleCount, int32 Index)
{
	// Smoothing spreads counts over the game frame's time (FApp::GetDeltaTime), which is neither this thread's nor the
	// span of one of its evaluations.
	return aMouse;
}

void URenderAsyncPlayerInputMirror::RestrictMirroredMappingsToActions(const TSet<TObjectPtr<const UInputAction>>& ListenedActions)
{
	using namespace UE::RenderAsyncPlayerInput::Private;
	check(IsInGameThread());

	// Each action this mirror must not evaluate, with the class that says so.
	FLeftOutActions LeftOut;
	const auto LeaveOutIfNotAllowed = [&LeftOut](const UInputAction* Action, TConstArrayView<TObjectPtr<UInputTrigger>> Triggers, TConstArrayView<TObjectPtr<UInputModifier>> Modifiers)
	{
		if (!LeftOut.Contains(Action))
		{
			if (const UClass* NotAllowed = FindClassNotEvaluatedOffGameThread(Triggers, Modifiers))
			{
				LeftOut.Add(Action, NotAllowed);
			}
		}
	};

	for (const TObjectPtr<const UInputAction>& Action : ListenedActions)
	{
		if (Action != nullptr)
		{
			LeaveOutIfNotAllowed(Action, Action->Triggers, Action->Modifiers);
		}
	}
	for (const FEnhancedActionKeyMapping& Mapping : GetEnhancedActionMappings())
	{
		if (Mapping.Action != nullptr)
		{
			LeaveOutIfNotAllowed(Mapping.Action, Mapping.Action->Triggers, Mapping.Action->Modifiers);
			LeaveOutIfNotAllowed(Mapping.Action, Mapping.Triggers, Mapping.Modifiers);
		}
	}

	// A chord, or a chord's blocker, reads the chording action's state. Without that action it would read nothing,
	// so it goes too. Chains are short; iterate to a fixed point.
	bool bLeftOutAnother = true;
	while (bLeftOutAnother)
	{
		bLeftOutAnother = false;
		for (const FEnhancedActionKeyMapping& Mapping : GetEnhancedActionMappings())
		{
			if (Mapping.Action == nullptr || LeftOut.Contains(Mapping.Action))
			{
				continue;
			}
			const UClass* Reason = FindReasonChordIsLeftOut(Mapping.Triggers, LeftOut);
			if (Reason == nullptr)
			{
				Reason = FindReasonChordIsLeftOut(Mapping.Action->Triggers, LeftOut);
			}
			if (Reason != nullptr)
			{
				LeftOut.Add(Mapping.Action, Reason);
				bLeftOutAnother = true;
			}
		}
	}

	TSet<TObjectPtr<const UInputAction>> AllowedActions;
	for (const TObjectPtr<const UInputAction>& Action : ListenedActions)
	{
		if (const UClass* const* Reason = LeftOut.Find(Action))
		{
			bool bAlreadyReported = false;
			ActionsReportedAsLeftOut.Add(FObjectKey(Action), &bAlreadyReported);
			if (!bAlreadyReported)
			{
				UE_LOGF(LogRenderAsyncPlayerInput, Warning, "'%ls' is not predicted: '%ls' is not a trigger or modifier the render lane evaluates. The action runs on the game thread only.",
					*GetNameSafe(Action), *GetNameSafe(*Reason));
			}
		}
		else
		{
			AllowedActions.Add(Action);
		}
	}

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	IEnhancedPlayerInputAsyncMirror::RestrictMirroredMappingsToActions(AllowedActions);

	// What is left is all the lane's thread will ever evaluate. If the filter above missed something, evaluate nothing.
	if (!ensureMsgf(HoldsOnlyAllowedTriggersAndModifiers(), TEXT("%s still holds a trigger or modifier it must not evaluate: it evaluates no action until the next mirror."), *GetName()))
	{
		IEnhancedPlayerInputAsyncMirror::RestrictMirroredMappingsToActions(TSet<TObjectPtr<const UInputAction>>());
	}
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
}

bool URenderAsyncPlayerInputMirror::HoldsOnlyAllowedTriggersAndModifiers() const
{
	for (const FEnhancedActionKeyMapping& Mapping : GetEnhancedActionMappings())
	{
		if (FindClassNotEvaluatedOffGameThread(Mapping.Triggers, Mapping.Modifiers) != nullptr)
		{
			return false;
		}
	}
	for (const TPair<TObjectPtr<const UInputAction>, FInputActionInstance>& Instance : ActionInstanceData)
	{
		if (FindClassNotEvaluatedOffGameThread(Instance.Value.GetTriggers(), Instance.Value.GetModifiers()) != nullptr)
		{
			return false;
		}
	}
	return true;
}

void URenderAsyncPlayerInputMirror::StartContinuousInjection(const UInputAction* Action, const FInputActionValue& Value, const TArray<UInputModifier*>& Modifiers, const TArray<UInputTrigger*>& Triggers)
{
	// Not mirrored. The game applies an injection in the tick that publishes, so the published state already has it;
	// an injected action's instance can also be removed and created again during an evaluation, which would
	// construct UObjects on the lane's thread.
}

TMap<TObjectPtr<const UInputAction>, FInjectedInput>& URenderAsyncPlayerInputMirror::GetContinuousInjectionStorage()
{
	return ContinuousInjections;
}
