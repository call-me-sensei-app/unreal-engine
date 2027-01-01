// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EnhancedPlayerInputAsyncMirror.h"

#include "CoreGlobals.h"
#include "DeepCopyPtrArray.h"
#include "Engine/World.h"
#include "EnhancedInputDeveloperSettings.h"
#include "EnhancedInputLibrary.h"
#include "EnhancedInputModule.h"
#include "GameFramework/WorldSettings.h"
#include "InputKeyEventArgs.h"
#include "InputMappingContext.h"
#include "InputModifiers.h"
#include "InputTriggers.h"

void IEnhancedPlayerInputAsyncMirror::MirrorFromAuthoritative(const UEnhancedPlayerInput* SourcePlayerInput, UEnhancedInputUserSettings* UserSettings)
{
	if (SourcePlayerInput == nullptr)
	{
		return;
	}

	UEnhancedPlayerInput& MirrorPlayerInput = *CastChecked<UEnhancedPlayerInput>(this);

	// Copy the axis config (deadzone, inversion, and sensitivity per-axis settings)
	MirrorPlayerInput.AxisConfig = SourcePlayerInput->AxisConfig;
	const UWorld* MirrorWorld = MirrorPlayerInput.GetWorld();
	const AWorldSettings* WorldSettings = MirrorWorld ? MirrorWorld->GetWorldSettings() : nullptr;
	MirrorPlayerInput.SetCachedAsyncTimeDilation(WorldSettings ? WorldSettings->GetEffectiveTimeDilation() : 1.0f);
	MirrorPlayerInput.SetCachedAsyncRealTimeSeconds(MirrorWorld ? static_cast<float>(MirrorWorld->GetRealTimeSeconds()) : 0.0f);
	MirrorPlayerInput.ForceRebuildingKeyMaps(/*bRestoreDefaults*/ false);

	// Copy over all IMC's
	TMap<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData> MirroredContexts;
	for (const TPair<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData>& ContextPair : SourcePlayerInput->GetAppliedInputContextData())
	{
		FAppliedInputContextData& ContextData = MirroredContexts.Add(ContextPair.Key);
		ContextData.Priority = ContextPair.Value.Priority;
	}
	MirrorPlayerInput.SetAppliedInputContextData(MirroredContexts);

	// Copy the input mode so that we can ignore the correct keys as necessary
	if (GetDefault<UEnhancedInputDeveloperSettings>()->bEnableInputModeFiltering)
	{
		MirrorPlayerInput.SetCurrentInputMode(static_cast<const UEnhancedPlayerInput*>(SourcePlayerInput)->GetCurrentInputMode());
	}

	MirrorPlayerInput.RebuildControlMappings(UserSettings, EInputMappingRebuildType::Rebuild, /*bIgnoreAllPressedKeysUntilRelease*/ true);

	// Async inputs will not support debug exec bindings because those are game thread only. Make sure to empty them here on our mirror
	MirrorPlayerInput.DebugExecBindings.Empty();

	// Pre-populate the modifiers/triggers, which get re-instanced (DuplicateObject'd) in FindOrAddActionEventData 
	// if necessary, keeping all UObject creation on the game thread
	for (const TPair<TObjectPtr<const UInputAction>, FInjectedInput>& InjectionPair : GetContinuousInjectionStorage())
	{
		if (const UInputAction* Action = InjectionPair.Key)
		{
			MirrorPlayerInput.FindOrAddActionEventData(Action);
		}
	}

	UE_LOGF(LogEnhancedInput, Log, "Mirrored %d input context(s) from %ls -> %d enhanced key mappings on %ls.",
		MirroredContexts.Num(), *GetNameSafe(SourcePlayerInput), MirrorPlayerInput.GetEnhancedActionMappings().Num(), *MirrorPlayerInput.GetClass()->GetName());
}

void IEnhancedPlayerInputAsyncMirror::RestrictMirroredMappingsToActions(const TSet<TObjectPtr<const UInputAction>>& ListenedActions)
{
	UEnhancedPlayerInput& MirrorPlayerInput = *CastChecked<UEnhancedPlayerInput>(this);

	TSet<TObjectPtr<const UInputAction>> KeptActions = ListenedActions;

	// A kept mapping's chord trigger reads the chording action's trigger state, which only updates while
	// that action's mappings are evaluated. Blocker entries run from the blocked action to the chord
	// action, so the same walk covers them. Chains are short; iterate to a fixed point.
	bool bAddedAction = true;
	while (bAddedAction)
	{
		bAddedAction = false;
		for (const UEnhancedPlayerInput::FDependentChordTracker& Dependency : MirrorPlayerInput.DependentChordActions)
		{
			if (Dependency.DependantAction && KeptActions.Contains(Dependency.SourceAction) && !KeptActions.Contains(Dependency.DependantAction))
			{
				KeptActions.Add(Dependency.DependantAction);
				bAddedAction = true;
			}
		}
	}

	// Injected actions have no mapping but are evaluated through their instance data, and the strip pass
	// for an injection that stopped since the last evaluation still touches that data once more. Both must
	// keep it, or the async evaluation would have to create it (UObject construction) off the game thread.
	for (const TPair<TObjectPtr<const UInputAction>, FInjectedInput>& InjectionPair : GetContinuousInjectionStorage())
	{
		if (InjectionPair.Key)
		{
			KeptActions.Add(InjectionPair.Key);
		}
	}
	for (const TObjectPtr<const UInputAction>& LastInjectedAction : MirrorPlayerInput.LastInjectedActions)
	{
		if (LastInjectedAction)
		{
			KeptActions.Add(LastInjectedAction);
		}
	}

	const int32 NumMappingsBefore = MirrorPlayerInput.EnhancedActionMappings.Num();

	// RemoveAll keeps the relative order, which FinalizeMappingOrder established for chord evaluation.
	MirrorPlayerInput.EnhancedActionMappings.RemoveAll(
		[&KeptActions](const FEnhancedActionKeyMapping& Mapping)
		{
			return !KeptActions.Contains(Mapping.Action);
		});

	MirrorPlayerInput.DependentChordActions.RemoveAll(
		[&KeptActions](const UEnhancedPlayerInput::FDependentChordTracker& Dependency)
		{
			return !KeptActions.Contains(Dependency.SourceAction);
		});

	// Instance data for a dropped action would otherwise still be ticked by every evaluation's
	// post-tick pass, and nothing on this lane can observe it.
	for (TMap<TObjectPtr<const UInputAction>, FInputActionInstance>::TIterator It(MirrorPlayerInput.ActionInstanceData); It; ++It)
	{
		if (!KeptActions.Contains(It.Key()))
		{
			It.RemoveCurrent();
		}
	}

	UE_LOGF(LogEnhancedInput, Verbose, "Restricted %ls to %d listened action(s) (%d kept with chord dependencies): %d -> %d enhanced key mappings.",
		*MirrorPlayerInput.GetName(), ListenedActions.Num(), KeptActions.Num(), NumMappingsBefore, MirrorPlayerInput.EnhancedActionMappings.Num());
}

void IEnhancedPlayerInputAsyncMirror::StartContinuousInjection(const UInputAction* Action, const FInputActionValue& Value, const TArray<UInputModifier*>& Modifiers, const TArray<UInputTrigger*>& Triggers)
{
	if (Action == nullptr)
	{
		return;
	}

	FInjectedInput& Injection = GetContinuousInjectionStorage().FindOrAdd(Action);
	Injection.RawValue = Value;
	UE::EnhancedInput::Private::DeepCopyPtrArray<UInputModifier>(Modifiers, Injection.Modifiers);
	UE::EnhancedInput::Private::DeepCopyPtrArray<UInputTrigger>(Triggers, Injection.Triggers);

	CastChecked<UEnhancedPlayerInput>(this)->FindOrAddActionEventData(Action);
}

void IEnhancedPlayerInputAsyncMirror::UpdateContinuousInjectionValue(const UInputAction* Action, const FInputActionValue& Value)
{
	if (FInjectedInput* Injection = GetContinuousInjectionStorage().Find(Action))
	{
		Injection->RawValue = Value;
	}
}

void IEnhancedPlayerInputAsyncMirror::StopContinuousInjection(const UInputAction* Action)
{
	GetContinuousInjectionStorage().Remove(Action);
}

void IEnhancedPlayerInputAsyncMirror::ApplyContinuousInjections()
{
	UEnhancedPlayerInput& MirrorPlayerInput = *CastChecked<UEnhancedPlayerInput>(this);
	for (const TPair<TObjectPtr<const UInputAction>, FInjectedInput>& InjectionPair : GetContinuousInjectionStorage())
	{
		if (const UInputAction* Action = InjectionPair.Key)
		{
			MirrorPlayerInput.InjectInputForAction(Action, InjectionPair.Value.RawValue, InjectionPair.Value.Modifiers, InjectionPair.Value.Triggers);
		}
	}
}

void IEnhancedPlayerInputAsyncMirror::StartForwardingSimulatedKeys(UEnhancedPlayerInput* SourcePlayerInput)
{
	check(IsInGameThread());

	if (SourcePlayerInput != nullptr)
	{
		SourcePlayerInput->SimulatedKeyMirrors.AddUnique(TWeakInterfacePtr<IEnhancedPlayerInputAsyncMirror>(this));
	}
}

void IEnhancedPlayerInputAsyncMirror::StopForwardingSimulatedKeys(UEnhancedPlayerInput* SourcePlayerInput)
{
	check(IsInGameThread());

	if (SourcePlayerInput != nullptr)
	{
		SourcePlayerInput->SimulatedKeyMirrors.Remove(TWeakInterfacePtr<IEnhancedPlayerInputAsyncMirror>(this));
	}

	DiscardSimulatedKeyEvents();
}

void IEnhancedPlayerInputAsyncMirror::HandleSourceSimulatedKeyEvent(const FInputKeyEventArgs& Args)
{
	switch (Args.Event)
	{
	case IE_Pressed:
	case IE_DoubleClick:
		ForwardedSimulatedKeys.Add(Args.Key);
		break;
	case IE_Repeat:
		if (!ForwardedSimulatedKeys.Contains(Args.Key))
		{
			return;
		}
		break;
	case IE_Released:
		if (ForwardedSimulatedKeys.Remove(Args.Key) == 0)
		{
			return;
		}
		break;
	default:
		break;
	}

	// The viewport is game-thread state and the queue drains on the async thread.
	FInputKeyEventArgs QueuedArgs = Args;
	QueuedArgs.Viewport = nullptr;
	QueuedSimulatedKeyEvents.Enqueue(MoveTemp(QueuedArgs));
}

void IEnhancedPlayerInputAsyncMirror::ApplySimulatedKeyEvents()
{
	UEnhancedPlayerInput& MirrorPlayerInput = *CastChecked<UEnhancedPlayerInput>(this);

	FInputKeyEventArgs Args;
	while (QueuedSimulatedKeyEvents.Dequeue(Args))
	{
		MirrorPlayerInput.InputKey(Args);
	}
}

void IEnhancedPlayerInputAsyncMirror::DiscardSimulatedKeyEvents()
{
	QueuedSimulatedKeyEvents.Empty();
	ForwardedSimulatedKeys.Reset();
}
