// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EnhancedPlayerInput.h"

#include "CoreGlobals.h"
#include "DeepCopyPtrArray.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputDeveloperSettings.h"
#include "EnhancedInputModule.h"
#include "EnhancedPlayerInputAsyncMirror.h"
#include "EnhancedInputSubsystemInterface.h"
#include "EnhancedInputSubsystems.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInputDebugging.h"
#include "GameFramework/WorldSettings.h"
#include "GenericPlatform/GenericPlatformInputPump.h"
#include "HAL/IConsoleManager.h"
#include "InputKeyEventArgs.h"
#include "InputMappingContext.h"
#include "InputModifiers.h"
#include "InputTriggers.h"
#include "EnhancedInputPlatformSettings.h"
#include "PlayerMappableKeySettings.h"
#include "UserSettings/EnhancedInputUserSettings.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(EnhancedPlayerInput)

namespace UE::EnhancedInput::Private
{
	extern const int32 GGlobalAxisConfigMode_Default = 0;
	extern const int32 GGlobalAxisConfigMode_All = 1;
	extern const int32 GGlobalAxisConfigMode_None = 2;

	int32 GGlobalAxisConfigMode = 0;
	static FAutoConsoleVariableRef GCVarGlobalAxisConfigMode(
		TEXT("input.GlobalAxisConfigMode"),
		GGlobalAxisConfigMode,
		TEXT("Whether or not to apply Global Axis Config settings. 0 = Default (Mouse Only), 1 = All, 2 = None")
	);

	bool bRespectIMCPriorityForTriggers = true;
	static FAutoConsoleVariableRef CVarRespectIMCPriorityForTriggers(
		TEXT("input.bRespectIMCPriortyForTriggers"),
		bRespectIMCPriorityForTriggers,
		TEXT("If true, then when an IMC with the same triggers but a higher priority is added, the triggers on the higher priority IMC will be used.\n")
			 TEXT("This CVar will be removed in a future release.")
	);
}
using UE::EnhancedInput::Private::GGlobalAxisConfigMode_Default;
using UE::EnhancedInput::Private::GGlobalAxisConfigMode_All;
using UE::EnhancedInput::Private::GGlobalAxisConfigMode_None;
using UE::EnhancedInput::Private::GGlobalAxisConfigMode;
using UE::EnhancedInput::Private::bRespectIMCPriorityForTriggers;

static bool bIgnorePressedKeysPendingSwapOnRebuild = true;
static FAutoConsoleVariableRef CVarIgnorePressedKeysPendingSwapOnRebuild(
	TEXT("EnhancedInput.IgnorePressedKeysPendingSwapOnRebuild"),
	bIgnorePressedKeysPendingSwapOnRebuild,
	TEXT("If true, FModifyContextOptions::bIgnoreAllPressedKeysUntilRelease also honors keys that were pressed earlier in the same frame that the mapping rebuild runs.\n")
		TEXT("Those presses are still queued in the key state event accumulator and have not yet set FKeyState::bDown, so checking bDown alone misses them and the held key fires immediately on the next tick (UE-373710). This CVar will be removed in a future release.")
);

namespace UE::Input
{
	static int32 ShouldOnlyTriggerLastActionInChord = 1;
	static FAutoConsoleVariableRef CVarShouldOnlyTriggerLastActionInChord(TEXT("EnhancedInput.OnlyTriggerLastActionInChord"),
		ShouldOnlyTriggerLastActionInChord,
		TEXT("Should only the last action in a ChordedAction trigger be fired? If this is disabled, then the dependant chords will be fired as well"));

	static int32 ReconcileRemovedMappingDelegates = 1;
	static FAutoConsoleVariableRef CVarReconcileRemovedMappingDelegates(TEXT("EnhancedInput.ReconcileRemovedMappingDelegates"),
		ReconcileRemovedMappingDelegates,
		TEXT("When the mappings are rebuilt, they have been 'in process'. If this is true, we will set their value to zero so that they fire the 'Canceled' event on their next evaluation."));

	static bool bTraceDetailedEvaluation = false;
	static FAutoConsoleVariableRef CVarTraceDetailedEvaluation(TEXT("EnhancedInput.TraceDetailedEvaluation"),
		bTraceDetailedEvaluation,
		TEXT("Emit a cpu trace event per key mapping, injected action, action instance and modifier pass during evaluation. Off by default: with ~100 mappings this is a few thousand events per second per evaluating thread, costing more than the work it measures."));

	static bool bEnableListenerConsumption = true;
	static FAutoConsoleVariableRef CVarEnableListenerConsumption(TEXT("EnhancedInput.EnableListenerConsumption"),
		bEnableListenerConsumption,
		TEXT("If true, then bound listeners have the option to consume any Enhanced Input delegates on lower priority input components."));

	static bool bDetectSubTickTapsForNonAxisInputs = true;
	static FAutoConsoleVariableRef CVarDetectSubTickTapsForNonAxisInputs(TEXT("EnhancedInput.DetectSubTickTapsForNonAxisInputs"),
		bDetectSubTickTapsForNonAxisInputs,
		TEXT("If true, then vast press-release pairs that occur within a tick will trigger for non-axis inputs just as they already do for axis buttons."));

	static bool bFireFullTapEventsWithinSameTick = true;
	static FAutoConsoleVariableRef CVarFireFullTapEventsWithinSameTick(TEXT("EnhancedInput.FireFullTapEventsWithinSameTick"),
		bFireFullTapEventsWithinSameTick,
		TEXT("If true, an action whose key was pressed AND released within the same tick (see DetectSubTickTapsForNonAxisInputs) ")
		TEXT("re-evaluates its action-level triggers a second time against the true released value in that same tick, so triggers ")
		TEXT("like Tap that key off the release edge resolve immediately instead of only seeing the synthesized press."));

	static bool bCorrectTouchBoolActionKeys = true;
	static FAutoConsoleVariableRef CVarCorrectTouchBoolActionKeys(TEXT("EnhancedInput.CorrectTouchBoolActionKeys"),
		bCorrectTouchBoolActionKeys,
		TEXT("If true, boolean input actions mapped to touch keys will apply a bug fix to correctly evaluate IsActuated. This will be removed in a future release."));

	static bool bIgnoreHeldDigitalActionKeysOnFlush = true;
	static FAutoConsoleVariableRef CVarIgnoreHeldKeysOnFlush(TEXT("EnhancedInput.IgnoreHeldDigitalActionKeysOnFlush"),
		bIgnoreHeldDigitalActionKeysOnFlush,
		TEXT("If true, keys that are physically held when FlushPressedKeys is called will be ignored until released and re-pressed. ")
		TEXT("This prevents triggers like Pressed from re-firing after a flush when auto-reconcile restores the key state. This will be removed in a future release."));

	static bool bResetActionValuesForIgnoredKeysOnFlush = true;
	static FAutoConsoleVariableRef CVarResetActionValuesForIgnoredKeysOnFlush(TEXT("EnhancedInput.ResetActionValuesForIgnoredKeysOnFlush"),
		bResetActionValuesForIgnoredKeysOnFlush,
		TEXT("If true, flushing pressed keys also resets the cached action value of any mapping whose held key the flush ignores, ")
		TEXT("so the Completed/Canceled event fired by the flush carries a released (zero) value instead of the pre-flush value. This will be removed in a future release."));

	static bool bApplyForcedInputAtConsumeTime = true;
	static FAutoConsoleVariableRef CVarApplyForcedInputAtConsumeTime(TEXT("EnhancedInput.ApplyForcedInputAtConsumeTime"),
		bApplyForcedInputAtConsumeTime,
		TEXT("If true, continuous/forced input injection is re-asserted at the top of ProcessInputStack so it is evaluated the same frame. ")
		TEXT("If false, it is ticked from the Enhanced Input module after the world tick (legacy behaviour), which delays every injected input by one frame."));

	// Exposed with external linkage so FEnhancedInputModule (same module) can keep its legacy post-world-tick
	// path in lockstep with the ProcessInputStack path when the CVar above is toggled.
	bool ShouldApplyForcedInputAtConsumeTime()
	{
		return bApplyForcedInputAtConsumeTime;
	}

	static bool IsKeyValidForAnyKey(const FKey& Key)
	{
		return !Key.IsAnalog() && (Key.IsDigital() || Key.IsButtonAxis());
	}

	static bool IsAnyKeyStateConsideredPressed(const FKey& Key, const FKeyState& State)
	{
		if (!IsKeyValidForAnyKey(Key))
		{
			return false;
		}

		const bool bHasAnyPressedEvents = State.EventCounts[IE_Pressed].Num() > 0 || State.EventAccumulator[IE_Pressed].Num() > 0;

		// Button axis keys may not have the IE_Pressed event set, so check their raw value as well
		return bHasAnyPressedEvents || (Key.IsButtonAxis() && State.RawValue.Size() > 0.0);
	}

	static bool IsAnyKeyStateConsideredReleased(const FKey& Key, const FKeyState& State)
	{
		if (!IsKeyValidForAnyKey(Key))
		{
			return false;
		}

		const bool bHasAnyReleasedEvents = State.EventCounts[IE_Released].Num() > 0 || State.EventAccumulator[IE_Released].Num() > 0;

		// Button axis keys may not have the IE_Released event set, so consider them 'released' if the value is zero
		return bHasAnyReleasedEvents || (Key.IsButtonAxis() && State.RawValue.IsNearlyZero());
	}
}

namespace UE::EnhancedInput
{
	UE_DEFINE_GAMEPLAY_TAG_COMMENT(InputMode_Default, "EnhancedInput.Modes.Default", "The default input mode for Enhanced Input");	
}

UEnhancedPlayerInput::UEnhancedPlayerInput()
	: Super()
	, bIsFlushingInputThisFrame(false)
	, CurrentlyInUseAnyKeySubstitute(NAME_None)
{
	// We don't want to attempt to load stuff on the CDO. Any subobjects on the IMC (triggers, modifiers, Player mappable key settings)
	// will likely not have been loaded yet if they are defined by the end user or in a different module.
	if (HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject))
	{
		return;
	}

	const UEnhancedInputDeveloperSettings* Settings = GetDefault<UEnhancedInputDeveloperSettings>();
	check(Settings);

	CurrentInputMode = Settings->DefaultInputMode;
}

TArray<FEnhancedActionKeyMapping> UEnhancedPlayerInput::ReorderMappings(
	const TArray<FEnhancedActionKeyMapping>& UnorderedMappings,
	TArray<FDependentChordTracker>& OUT OutDependentChordActions)
{
	// Reorders the given UnorderedMappings such that chording mappings > chorded mappings > everything else.
	// Operates on the mappings of a SINGLE Input Mapping Context. Cross-IMC chord ordering is handled by
	// FinalizeMappingOrder once all IMCs have been processed and merged into EnhancedActionMappings.

	TSet<const UInputAction*> ChordingActions;

	struct FTriggerEvaluationResults
	{
		bool bFoundChordTrigger = false;
		bool bFoundAlwaysTickTrigger = false;
	};

	// Gather all chording actions referenced by a mapping's triggers (both mapping-level and action-level).
	auto GatherChordingActions = [&ChordingActions, &OutDependentChordActions](const FEnhancedActionKeyMapping& Mapping) -> FTriggerEvaluationResults
	{
		FTriggerEvaluationResults Res = {};
		auto EvaluateTriggers = [&Mapping, &ChordingActions, &OutDependentChordActions, &Res](const TArray<UInputTrigger*>& Triggers) -> FTriggerEvaluationResults
		{
			for (const UInputTrigger* Trigger : Triggers)
			{
				if (!Trigger)
				{
					UE_LOGF(LogEnhancedInput, Error, "Null input trigger detected in mapping to input action '%ls'", *GetNameSafe(Mapping.Action));
					continue;
				}

				if (const UInputTriggerChordAction* ChordTrigger = Cast<const UInputTriggerChordAction>(Trigger))
				{
					ChordingActions.Add(ChordTrigger->ChordAction);

					// Keep track of the action itself, and the action it is dependant on.
					OutDependentChordActions.Emplace(FDependentChordTracker{ Mapping.Action, ChordTrigger->ChordAction });

					Res.bFoundChordTrigger = true;
				}

				// Keep track of if this trigger is marked as being "always tick".
				// Custom triggers may require always being ticked, so allow it as an option.
				Res.bFoundAlwaysTickTrigger |= Trigger->bShouldAlwaysTick;
			}
			return Res;
		};

		const FTriggerEvaluationResults MappingResults = EvaluateTriggers(Mapping.Triggers);

		ensureMsgf(Mapping.Action, TEXT("A key mapping has no associated action!"));
		const FTriggerEvaluationResults ActionResults = EvaluateTriggers(Mapping.Action->Triggers);

		return FTriggerEvaluationResults
		{
			.bFoundChordTrigger      = (MappingResults.bFoundChordTrigger || ActionResults.bFoundChordTrigger),
			.bFoundAlwaysTickTrigger = (MappingResults.bFoundAlwaysTickTrigger || ActionResults.bFoundAlwaysTickTrigger)
		};
	};

	// Split chorded mappings from all others whilst building a list of chording actions to use for further prioritization.
	TArray<FEnhancedActionKeyMapping> ChordedMappings;
	TArray<FEnhancedActionKeyMapping> OtherMappings;
	OtherMappings.Reserve(UnorderedMappings.Num());	// Mappings will most likely be Other.
	int32 NumEmptyMappings = 0;
	for (const FEnhancedActionKeyMapping& Mapping : UnorderedMappings)
	{
		if (Mapping.Action)
		{
			const FTriggerEvaluationResults TriggerEvalResults = GatherChordingActions(Mapping);

			TArray<FEnhancedActionKeyMapping>& MappingArray = TriggerEvalResults.bFoundChordTrigger ? ChordedMappings : OtherMappings;

			FEnhancedActionKeyMapping& NewlyAddedMapping = MappingArray.Add_GetRef(Mapping);
			NewlyAddedMapping.bHasAlwaysTickTrigger = TriggerEvalResults.bFoundAlwaysTickTrigger;
		}
		else
		{
			++NumEmptyMappings;
			UE_LOGF(LogEnhancedInput, Warning, "A Key Mapping with a blank action has been added! Ignoring the key mapping to '%ls'", *Mapping.Key.ToString());
		}
	}

	TArray<FEnhancedActionKeyMapping> OrderedMappings;
	OrderedMappings.Reserve(UnorderedMappings.Num());

	// Move chording mappings to the front as they need to be evaluated before chord and blocker triggers.
	// This is a coarse single-level partition; transitive chains (action C chords on B which chords on A)
	// and cross-IMC dependencies are fixed up globally by FinalizeMappingOrder after every IMC is merged.
	auto ExtractChords = [&OrderedMappings, &ChordingActions](TArray<FEnhancedActionKeyMapping>& Mappings)
	{
		for (int32 i = 0; i < Mappings.Num();)
		{
			if (ChordingActions.Contains(Mappings[i].Action))
			{
				OrderedMappings.Add(Mappings[i]);
				Mappings.RemoveAtSwap(i);	// TODO: Do we care about reordering underlying mappings?
			}
			else
			{
				++i;
			}
		}
	};
	ExtractChords(ChordedMappings);
	ExtractChords(OtherMappings);

	OrderedMappings.Append(MoveTemp(ChordedMappings));
	OrderedMappings.Append(MoveTemp(OtherMappings));
	checkf(OrderedMappings.Num() == UnorderedMappings.Num() - NumEmptyMappings, TEXT("Number of mappings unexpectedly changed during reorder."));

	return OrderedMappings;
}

void UEnhancedPlayerInput::FinalizeMappingOrder()
{
	// Each UInputTriggerChordAction reads the chord-target action's TriggerStateTracker from
	// FInputActionInstance, which is reset to its post-tick default at the end of every tick. So the chord
	// target's own mapping must be evaluated *earlier in the per-tick loop* than every mapping whose chord
	// trigger references it. Two ordering hazards prevent that from happening on its own:
	//
	//   1. Cross-IMC: per-IMC ReorderMappings only sorts within a single IMC. Across IMCs the merged list
	//      is in IMC priority order, so if the chord target lives in a lower-priority IMC than the chorded
	//      mapping, the chord target is processed too late.
	//
	//   2. Transitive chains within an IMC: ReorderMappings partitions mappings into chord-targets and
	//      everyone else but doesn't sort the chord-targets among themselves by their own dependencies.
	//      When action B chords on action A and action C chords on action B (and so on), B can end up
	//      ahead of A in the per-IMC output.
	//
	// Both hazards are solved by the same operation: topologically sort EnhancedActionMappings using the
	// chord-dependency graph captured in DependentChordActions. Each tracker records {Source, Dependant}
	// where Source's mapping has a chord trigger that reads Dependant's state — so we need Dependant to be
	// evaluated before Source. We build the graph with edges Dependant → Source, run Kahn's algorithm to
	// produce a position for each action involved in any chord relationship, give every mapping for that
	// action that position as a sort key, and assign all non-chord mappings the maximum key so they sort
	// to the back. StableSort preserves IMC priority anywhere the chord constraint doesn't override it.
	//
	// Chord blockers synthesized by InjectChordBlockers are also a UInputTriggerChordAction subclass and
	// observe their chord action's TriggerStateTracker the same way. InjectChordBlockers appends an entry
	// to DependentChordActions for every blocker it injects so those implicit dependencies show up in the
	// graph below alongside the authored chord triggers. The sort treats every entry uniformly; the
	// bIsFromChordBlocker flag those entries carry only matters to the post-tick delegate suppression in
	// ProcessInputStack, which skips them (their direction is inverted for that purpose).

	if (DependentChordActions.IsEmpty())
	{
		return;
	}

	// Build the adjacency list (Dependant → set of Sources) and the in-degree count per action.
	TMap<const UInputAction*, TSet<const UInputAction*>> OutgoingEdges;
	TMap<const UInputAction*, int32> InDegree;
	for (const FDependentChordTracker& Dep : DependentChordActions)
	{
		if (!Dep.SourceAction || !Dep.DependantAction)
		{
			continue;
		}

		InDegree.FindOrAdd(Dep.SourceAction, 0);
		InDegree.FindOrAdd(Dep.DependantAction, 0);

		// Dedupe edges so duplicate trackers (e.g. action mapped twice with the same chord trigger) only
		// increment the in-degree once.
		bool bAlreadyInSet = false;
		OutgoingEdges.FindOrAdd(Dep.DependantAction).Add(Dep.SourceAction, &bAlreadyInSet);
		if (!bAlreadyInSet)
		{
			++InDegree.FindChecked(Dep.SourceAction);
		}
	}

	if (InDegree.IsEmpty())
	{
		return;
	}

	// Kahn's algorithm: start with all nodes that have no incoming edges, peel them off one at a time.
	TArray<const UInputAction*> Queue;
	Queue.Reserve(InDegree.Num());
	for (const TPair<const UInputAction*, int32>& Pair : InDegree)
	{
		if (Pair.Value == 0)
		{
			Queue.Add(Pair.Key);
		}
	}

	TMap<const UInputAction*, int32> TopoPosition;
	TopoPosition.Reserve(InDegree.Num());
	int32 NextPosition = 0;

	while (!Queue.IsEmpty())
	{
		const UInputAction* Action = Queue.Pop(EAllowShrinking::No);
		TopoPosition.Add(Action, NextPosition++);

		if (const TSet<const UInputAction*>* Successors = OutgoingEdges.Find(Action))
		{
			for (const UInputAction* Successor : *Successors)
			{
				if (--InDegree.FindChecked(Successor) == 0)
				{
					Queue.Add(Successor);
				}
			}
		}
	}

	// Any action not assigned a position is part of a cycle. Chord cycles are nonsensical (A waits on B
	// waits on A) and would prevent any of them from ever firing at runtime; warn and assign them trailing
	// positions deterministically so the sort still completes.
	if (TopoPosition.Num() < InDegree.Num())
	{
		for (const TPair<const UInputAction*, int32>& Pair : InDegree)
		{
			if (!TopoPosition.Contains(Pair.Key))
			{
				UE_LOGF(LogEnhancedInput, Warning,
					"Chord cycle detected involving Input Action '%ls'; chord ordering for cycle members is undefined.",
					*GetNameSafe(Pair.Key));
				TopoPosition.Add(Pair.Key, NextPosition++);
			}
		}
	}

	// Mappings whose action plays no role in any chord relationship sort to the back, after every chord
	// participant. StableSort preserves IMC priority order among them and among any tied positions.
	const int32 NonChordPosition = NextPosition;

	EnhancedActionMappings.StableSort([&TopoPosition, NonChordPosition](const FEnhancedActionKeyMapping& A, const FEnhancedActionKeyMapping& B)
	{
		const int32* PosA = A.Action ? TopoPosition.Find(A.Action) : nullptr;
		const int32* PosB = B.Action ? TopoPosition.Find(B.Action) : nullptr;
		const int32 KeyA = PosA ? *PosA : NonChordPosition;
		const int32 KeyB = PosB ? *PosB : NonChordPosition;
		return KeyA < KeyB;
	});
}

// NOTE: Enum order represents firing priority(lowest to highest) and is important as multiple keys bound to the same action may generate differing trigger event states.
enum class ETriggerEventInternal : uint8
{
	None,							// No significant trigger state changes occurred
	Completed,						// Triggering stopped after one or more triggered ticks										ETriggerState (Triggered -> None)
	Started,						// Triggering has begun																		ETriggerState (None -> Ongoing)
	Ongoing,						// Triggering is still being processed														ETriggerState (Ongoing -> Ongoing)
	Canceled,						// Triggering has been canceled	mid processing												ETriggerState (Ongoing -> None)
	StartedAndTriggered,			// Triggering occurred in a single tick (fires both started and triggered events)			ETriggerState (None -> Triggered)
	Triggered,						// Triggering occurred after one or more processing ticks									ETriggerState (Ongoing -> Triggered, Triggered -> Triggered)
	StartedTriggeredAndCompleted,	// A full press-and-release impulse occurred within a single tick.							ETriggerState (None -> Triggered, same tick as the key's release)
									// (fires started, triggered, and completed events, in that order)
};

ETriggerEventInternal UEnhancedPlayerInput::GetTriggerStateChangeEvent(ETriggerState LastTriggerState, ETriggerState NewTriggerState, bool bSameTickFullPulse) const
{
	// LastTState	NewTState     Event

	// None		 -> Ongoing		= Started
	// None		 -> Triggered	= Started + Triggered (Started + Triggered + Completed if the key already released again this same tick)
	// Ongoing	 -> None		= Canceled
	// Ongoing	 -> Ongoing		= Ongoing
	// Ongoing	 -> Triggered	= Triggered
	// Triggered -> Triggered	= Triggered
	// Triggered -> Ongoing		= Ongoing
	// Triggered -> None	    = Completed

	switch (LastTriggerState)
	{
	case ETriggerState::None:
		if (NewTriggerState == ETriggerState::Ongoing)
		{
			return ETriggerEventInternal::Started;
		}
		else if (NewTriggerState == ETriggerState::Triggered)
		{
			// A same-tick full pulse means the key that drove this action already came back up within
			// this same tick (see ActionsWithSameTickPulseThisTick), so nothing remains actuated going
			// forward: fire the completion immediately rather than leaving the action dangling in the
			// Triggered state waiting for a release event that has already happened and will not recur.
			return bSameTickFullPulse ? ETriggerEventInternal::StartedTriggeredAndCompleted : ETriggerEventInternal::StartedAndTriggered;
		}
		break;
	case ETriggerState::Ongoing:
		if (NewTriggerState == ETriggerState::None)
		{
			return ETriggerEventInternal::Canceled;
		}
		else if (NewTriggerState == ETriggerState::Ongoing)
		{
			return ETriggerEventInternal::Ongoing;
		}
		else if (NewTriggerState == ETriggerState::Triggered)
		{
			return ETriggerEventInternal::Triggered;
		}
		break;
	case ETriggerState::Triggered:
		if (NewTriggerState == ETriggerState::Triggered)
		{
			return ETriggerEventInternal::Triggered;	// Don't re-raise Started event for multiple completed ticks.
		}
		else if (NewTriggerState == ETriggerState::Ongoing)
		{
			return ETriggerEventInternal::Ongoing;
		}
		else if (NewTriggerState == ETriggerState::None)
		{
			return ETriggerEventInternal::Completed;
		}
		break;
	}

	return ETriggerEventInternal::None;
}

ETriggerEvent UEnhancedPlayerInput::ConvertInternalTriggerEvent(ETriggerEventInternal InternalEvent) const
{
	switch (InternalEvent)
	{
	case ETriggerEventInternal::None:
		return ETriggerEvent::None;
	case ETriggerEventInternal::Started:
		return ETriggerEvent::Started;
	case ETriggerEventInternal::Ongoing:
		return ETriggerEvent::Ongoing;
	case ETriggerEventInternal::Canceled:
		return ETriggerEvent::Canceled;
	case ETriggerEventInternal::StartedAndTriggered:
	case ETriggerEventInternal::Triggered:
	case ETriggerEventInternal::StartedTriggeredAndCompleted:
		return ETriggerEvent::Triggered;
	case ETriggerEventInternal::Completed:
		return ETriggerEvent::Completed;
	}
	return ETriggerEvent::None;
}

enum class EKeyEvent : uint8
{
	None,		// Key did not generate an event this tick and is not being held
	Actuated,	// Key has generated an event this tick
	Held,		// Key generated no event, but is in a held state and wants to continue applying modifiers and triggers
};

void UEnhancedPlayerInput::ProcessActionMappingEvent(
	TObjectPtr<const UInputAction> Action,
	float DeltaTime,
	bool bGamePaused,
	FInputActionValue RawKeyValue,
	EKeyEvent KeyEvent,
	const TArray<UInputModifier*>& Modifiers,
	const TArray<UInputTrigger*>& Triggers,
	const bool bHasAlwaysTickTrigger /*= false*/,
	const FKey& ResolvedKey /*= EKeys::Invalid*/,
	const bool bKeyIsReleased /*= false*/)
{	
	FInputActionInstance& ActionData = FindOrAddActionEventData(Action);

	// Update values and triggers for all actionable mappings each frame
	FTriggerStateTracker TriggerStateTracker;

	// If the key state is changing or the key is actuated and being held (and not coming back up this tick) recalculate its value and resulting trigger state.
	if (KeyEvent != EKeyEvent::None || bHasAlwaysTickTrigger)
	{
		// Reset action data on the first event processed for the action this tick.
		bool bActionAlreadyHadEvents = false;
		ActionsWithEventsThisTick.FindOrAdd(Action, &bActionAlreadyHadEvents);
		if (!bActionAlreadyHadEvents)
		{
			ActionData.Value.Reset();	// TODO: what if default value isn't 0 (e.g. bool value with negate modifier). Move reset out to a pre-pass? This may be confusing as triggering requires key interaction for value processing for performance reasons.
		}

		// Apply modifications to the raw value
		EInputActionValueType ValueType = ActionData.Value.GetValueType();
		FInputActionValue ModifiedValue = ApplyModifiers(Modifiers, FInputActionValue(ValueType, RawKeyValue.Get<FVector>()), DeltaTime);
		//UE_CLOGF(RawKeyValue.GetMagnitudeSq(), LogEnhancedInput, Warning, "Modified %ls -> %ls", *RawKeyValue.ToString(), *ModifiedValue.ToString());

		// Derive an initial trigger state for this mapping using all applicable triggers
		ETriggerState CalcedState = TriggerStateTracker.EvaluateTriggers(this, Triggers, ModifiedValue, DeltaTime);
		// Do this only for no triggers?
		TriggerStateTracker.SetStateForNoTriggers(ModifiedValue.IsNonZero() ? ETriggerState::Triggered : ETriggerState::None);	
		TriggerStateTracker.SetMappingTriggerApplied(Triggers.Num() > 0);

		// Follow the same winning trigger state as the tracker below. A release can drive
		// an action-level Released/Tap trigger, but must yield to a still-active mapping.
		const ETriggerState MappingState = TriggerStateTracker.GetState();
		const ETriggerState BestState = ActionData.TriggerStateTracker.GetState();
		if (MappingState >= BestState && (MappingState != ETriggerState::None || (Triggers.IsEmpty() && bKeyIsReleased)))
		{
			FActionInputSources& Sources = ActionInputSourcesThisTick.FindOrAdd(FObjectKey(Action.Get()));
			if (MappingState > BestState)
			{
				Sources = {};
			}
			// An always-ticking mapping can stay Ongoing between taps without a new key event.
			if (ResolvedKey.IsValid())
			{
				GatherMappingSources(ResolvedKey, Sources);
			}
		}

		const EInputActionAccumulationBehavior AccumulationBehavior = ActionData.GetSourceAction()->AccumulationBehavior;

		// Combine values for active events only, selecting the input with the greatest magnitude for each component in each tick.
		if(ModifiedValue.GetMagnitudeSq() != 0.f)
		{
			const int32 NumComponents = FMath::Max(1, int32(ValueType));
			FVector Modified = ModifiedValue.Get<FVector>();
			FVector Merged = ActionData.Value.Get<FVector>();
			for (int32 Component = 0; Component < NumComponents; ++Component)
			{
				switch (AccumulationBehavior)
				{
				// Sometimes you may want to cumulatively merge input. This would allow you to, for example, map WASD to movement and have pressing W and S at the same time
				// completely cancel out input because "W" is a value of +1.0, and "S" is a value of -1.0
				case EInputActionAccumulationBehavior::Cumulative:
				{
					Merged[Component] += Modified[Component];
				}										
				break;

				// By default, we will accept the input with the highest absolute value
				case EInputActionAccumulationBehavior::TakeHighestAbsoluteValue:
				default:
				{
					if (FMath::Abs(Modified[Component]) >= FMath::Abs(Merged[Component]))
					{
						Merged[Component] = Modified[Component];
					}
				}
				break;
				}			
			}
			ActionData.Value = FInputActionValue(ValueType, Merged);
		}
	}

	// Retain the most interesting/triggered tracker.
	ActionData.TriggerStateTracker = FMath::Max(ActionData.TriggerStateTracker, TriggerStateTracker);
}

void UEnhancedPlayerInput::InjectInputForAction(TObjectPtr<const UInputAction> Action, FInputActionValue RawValue, const TArray<UInputModifier*>& Modifiers, const TArray<UInputTrigger*>& Triggers)
{
	FInjectedInput Input;
	Input.RawValue = RawValue;
	Input.Modifiers = Modifiers;
	Input.Triggers = Triggers;

	InputsInjectedThisTick.FindOrAdd(Action).Injected.Emplace(MoveTemp(Input));
}

void UEnhancedPlayerInput::RestoreUnprocessedElapsedTimes(const UInputAction* Action)
{
	FElapsedTimeShadow Shadow;
	if (!Action || !ElapsedTimeShadows.RemoveAndCopyValue(FObjectKey(Action), Shadow))
	{
		return;
	}
	if (FInputActionInstance* ActionData = ActionInstanceData.Find(Action))
	{
		RestoreFromShadow(Shadow, *ActionData);
	}
}

void UEnhancedPlayerInput::RestoreFromShadow(const FElapsedTimeShadow& Shadow, FInputActionInstance& ActionData)
{
	if (ActionData.ElapsedProcessedTime == Shadow.ProcessedElapsedProcessedTime)
	{
		ActionData.ElapsedProcessedTime = Shadow.UnprocessedElapsedProcessedTime;
	}
	if (ActionData.ElapsedTriggeredTime == Shadow.ProcessedElapsedTriggeredTime)
	{
		ActionData.ElapsedTriggeredTime = Shadow.UnprocessedElapsedTriggeredTime;
	}
}

void UEnhancedPlayerInput::FKeyInputSources::Record(FKeyInputSource Sample, uint64 BatchBase, bool bAnalog, bool bRelease)
{
	// A touch can arrive as a mouse button event on the same device as a real mouse.
	auto MatchesSource = [&Sample](const FKeyInputSource& Source)
	{
		return Source.DeviceId == Sample.DeviceId && Source.bIsTouchEvent == Sample.bIsTouchEvent;
	};

	if (bAnalog)
	{
		// Analog values accumulate within a batch. Only a previous contributor can
		// release the axis, and an idle sample must never replace a nonzero sample.
		const bool bSampledThisBatch = !Devices.IsEmpty() && Devices.Last().EventOrder > BatchBase;
		if (bRelease && (bSampledThisBatch || bLastSourceReleased || !Devices.ContainsByPredicate(MatchesSource)))
		{
			return;
		}
		if (!bSampledThisBatch || bLastSourceReleased)
		{
			Devices.Reset();
		}
	}
	else
	{
		if (bRelease && !Devices.IsEmpty())
		{
			if (!Sample.DeviceId.IsValid())
			{
				// A simulated flush releases the entire key without identifying a device.
				const FKeyInputSource Last = Devices.Last();
				Devices.Reset();
				Devices.Add(Last);
				bLastSourceReleased = true;
				return;
			}
			if (!Devices.ContainsByPredicate(MatchesSource))
			{
				return;
			}
		}
		if (bLastSourceReleased)
		{
			Devices.Pop(EAllowShrinking::No);
		}
	}

	Devices.RemoveAllSwap(MatchesSource, EAllowShrinking::No);
	Devices.Add(Sample);
	bLastSourceReleased = bRelease;
}

void UEnhancedPlayerInput::OnDirectInputSample(const FKey& Key, FInputDeviceId DeviceId, bool bIsRelease, bool bAccumulate)
{
	FKeyInputSources& Sources = InputSourcesByKey.FindOrAdd(Key);
	const FKeyInputSource Sample{ DeviceId, Key.IsTouch(), InputEventBase + EventCount };
	if (bAccumulate)
	{
		Sources.Record(Sample, InputEventBase, /*bAnalog=*/true, bIsRelease);
	}
	else
	{
		// Touch positions and absolute gestures replace the previous sample for this key.
		Sources.Devices.Reset();
		Sources.Devices.Add(Sample);
		Sources.bLastSourceReleased = bIsRelease;
	}
}

bool UEnhancedPlayerInput::InputKey(const FInputKeyEventArgs& Params)
{
	// Check before Super: the simulated release can itself queue an analog release edge.
	bool bPreserveGestureIgnore = false;
	if (bInFlushPressedKeys && Params.Event == IE_Released && Params.IsSimulatedInput() && Params.Key.IsGesture())
	{
		const FKeyState* KeyState = GetKeyState(Params.Key);
		bPreserveGestureIgnore = !KeyState || KeyState->EventAccumulator[IE_Released].IsEmpty();
	}

	const bool bResult = Super::InputKey(Params);
	const bool bAnalog = Params.Key.IsAnalog();
	const bool bRelease = Params.Event == IE_Released || (bAnalog && Params.AmountDepressed == 0.f);
	InputSourcesByKey.FindOrAdd(Params.Key).Record({ Params.InputDevice, Params.bIsTouchEvent, InputEventBase + EventCount }, InputEventBase, bAnalog, bRelease);

	if (Params.Event == IE_Pressed)
	{
		if (Params.Key.IsButtonAxis())
		{
			KeysPressedThisTick.FindOrAdd(Params.Key, FVector(Params.AmountDepressed, 0.0, 0.0));
		}
		else if (UE::Input::bDetectSubTickTapsForNonAxisInputs && Params.Key.IsDigital())
		{
			KeysPressedThisTick.FindOrAdd(Params.Key, FVector(1.0f, 0.0, 0.0));
		}
	}
	else if (Params.Event == IE_Released && UE::Input::bIgnoreHeldDigitalActionKeysOnFlush)
	{
		// Clear the ignored marker as soon as the release event arrives instead of waiting one full
		// tick (the lifecycle check inside PrepareInputDelegatesForEvaluation only clears the entry
		// after the next tick observes bDown=false && bWasJustFlushed=false). That one-tick lag is
		// the window where a fast re-press lands in the "ignored" state and is silently consumed —
		// the "must press twice to toggle" symptom users see when a UI mapping rebuild flushes the
		// key during the same press that opened the UI.
		if (!bPreserveGestureIgnore && RemoveIgnoredKey(Params.Key))
		{
			UE_LOGF(LogEnhancedInput, Verbose, "Key %ls is no longer ignored", *Params.Key.ToString());
		}
	}

	if (Params.IsSimulatedInput() && !SimulatedKeyMirrors.IsEmpty() && IsInGameThread())
	{
		for (int32 MirrorIndex = SimulatedKeyMirrors.Num() - 1; MirrorIndex >= 0; --MirrorIndex)
		{
			if (IEnhancedPlayerInputAsyncMirror* Mirror = SimulatedKeyMirrors[MirrorIndex].Get())
			{
				Mirror->HandleSourceSimulatedKeyEvent(Params);
			}
			else
			{
				SimulatedKeyMirrors.RemoveAtSwap(MirrorIndex);
			}
		}
	}

	return bResult;
}

bool UEnhancedPlayerInput::ShouldUseAsyncCachedWorldState() const
{
	return !IsInGameThread()
		|| (UE::Input::IsOffGameThreadInputEvaluationAllowed() && bUseCachedAsyncWorldState.load(std::memory_order_acquire));
}

float UEnhancedPlayerInput::GetEffectiveTimeDilation() const
{
	if (EvaluatedAsyncTimeDilation.IsSet())
	{
		return EvaluatedAsyncTimeDilation.GetValue();
	}

	if (ShouldUseAsyncCachedWorldState())
	{
		return CachedAsyncTimeDilation.load(std::memory_order_relaxed);
	}

	if (const APlayerController* PC = GetOuterAPlayerController())
	{
		return PC->GetActorTimeDilation();
	}
	else if (const UWorld* World = GetWorld())
	{
		if (const AWorldSettings* WorldSettings = World->GetWorldSettings())
		{
			return WorldSettings->GetEffectiveTimeDilation();	
		}
	}
	return 1.0f;
}

void UEnhancedPlayerInput::SetCachedAsyncTimeDilation(const float InTimeDilation)
{
	CachedAsyncTimeDilation.store(InTimeDilation, std::memory_order_relaxed);
	bUseCachedAsyncWorldState.store(true, std::memory_order_release);
}

void UEnhancedPlayerInput::SetCachedAsyncRealTimeSeconds(const float InRealTimeSeconds)
{
	CachedAsyncRealTimeSeconds.store(InRealTimeSeconds, std::memory_order_relaxed);
	bUseCachedAsyncWorldState.store(true, std::memory_order_release);
}

FGameplayTagContainer& UEnhancedPlayerInput::GetCurrentInputMode()
{
	return CurrentInputMode;
}

const FGameplayTagContainer& UEnhancedPlayerInput::GetCurrentInputMode() const
{
	return CurrentInputMode;
}

FString UEnhancedPlayerInput::GetUserSettingsSaveFileName() const
{
	// By default, return the string specified in the settings.
	// You can override this function if you have any more complex scenarios, such as perhaps
	// doing some kind of custom versioning/upgrading of your settings as your changes over time
	// or creating unique save slots for different players.
	return GetDefault<UEnhancedInputDeveloperSettings>()->InputSettingsSaveSlotName;
}

TConstArrayView<const FEnhancedActionKeyMapping> UEnhancedPlayerInput::GetEnhancedActionMappingsView() const
{
	return { EnhancedActionMappings };
}

bool UEnhancedPlayerInput::IsKeyIgnored(const FKey& Key) const
{
	return KeysWithIgnoredMappings.Contains(Key);
}

bool UEnhancedPlayerInput::IsKeyIgnored(const FKey& Key, const UInputAction* Action) const
{
	const TSet<FObjectKey>* IgnoredActions = KeysWithIgnoredMappings.Find(Key);
	return IgnoredActions && IgnoredActions->Contains(FObjectKey(Action));
}

void UEnhancedPlayerInput::AddIgnoredKey(const FKey& Key, const UInputAction* Action)
{
	KeysWithIgnoredMappings.FindOrAdd(Key).Add(FObjectKey(Action));
}

bool UEnhancedPlayerInput::RemoveIgnoredKey(const FKey& Key)
{
	return KeysWithIgnoredMappings.Remove(Key) > 0;
}

bool UEnhancedPlayerInput::IsKeyDownOrPendingPress(const FKey& Key) const
{
	const FKeyState* KeyState = GetKeyState(Key);
	if (!KeyState)
	{
		return false;
	}

	// Already swapped into bDown by a prior tick's ProcessInputStack.
	if (KeyState->bDown)
	{
		return true;
	}

	// A key pressed earlier in the same frame has its IE_Pressed event queued in the EventAccumulator
	// but not yet applied to bDown (UPlayerInput sets bDown only in ProcessNonAxesKeys during the next
	// input tick). Deliberately exclude EventCounts from this check: EvaluateKeyMapState swaps events
	// there and ProcessNonAxesKeys folds them into bDown within the same input tick, so bDown already
	// represents them, and counting them again would let an already-applied release (stale from the
	// previous tick) cancel out a genuinely pending press - e.g. a key released on tick N and
	// re-pressed later in the same frame as the rebuild.
	const int32 PendingPressDelta =
		KeyState->EventAccumulator[IE_Pressed].Num() - KeyState->EventAccumulator[IE_Released].Num();

	return PendingPressDelta > 0;
}

void UEnhancedPlayerInput::SetCurrentInputMode(const FGameplayTagContainer& NewMode)
{
	CurrentInputMode = NewMode;
}

void UEnhancedPlayerInput::SetOwningInputSubsystem(TScriptInterface<IEnhancedInputSubsystemInterface> InOwningInputSubsystem)
{
	WeakOwningInputSubsystem = InOwningInputSubsystem.GetObject();
}

bool UEnhancedPlayerInput::HasTriggerWith(TFunctionRef<bool(const UInputTrigger*)> TestFn, const TArray<UInputTrigger*>& Triggers)
{
	// Tolerate null entries: they occur in practice (unset asset rows) and ReorderMappings already
	// skips them; predicates passed here dereference unconditionally.
	for (const UInputTrigger* Trigger : Triggers)
	{
		if (Trigger && TestFn(Trigger))
		{
			return true;
		}
	}
	return false;
}

void UEnhancedPlayerInput::InjectChordBlockers(const TArray<int32>& ChordedMappings)
{
	// Inject chord blockers into all lower priority action mappings with a shared key
	for (int32 MappingIndex : ChordedMappings)
	{
		FEnhancedActionKeyMapping& ChordMapping = EnhancedActionMappings[MappingIndex];
		for (int32 i = MappingIndex + 1; i < EnhancedActionMappings.Num(); ++i)
		{
			FEnhancedActionKeyMapping& Mapping = EnhancedActionMappings[i];
			if (Mapping.Action && Mapping.Key == ChordMapping.Key)
			{
				// If we have no explicit triggers we can't inject an implicit as it may cause us to fire when we shouldn't.
				auto AnyExplicit = [](const UInputTrigger* Trigger) { return Trigger->GetTriggerType() == ETriggerType::Explicit; };
				if (!HasTriggerWith(AnyExplicit, Mapping.Triggers) && !HasTriggerWith(AnyExplicit, Mapping.Action->Triggers))
				{
					// Insert a down trigger to ensure we have valid rules for triggering when the chord blocker is active.
					Mapping.Triggers.Add(NewObject<UInputTriggerDown>());
					Mapping.Triggers.Last()->ActuationThreshold = SMALL_NUMBER;	// TODO: "No trigger" actuates on any non-zero value but Down has a threshold so this is a hack to reproduce no trigger behavior!
				}

				UInputTriggerChordBlocker* ChordBlocker = NewObject<UInputTriggerChordBlocker>(this);
				ChordBlocker->ChordAction = ChordMapping.Action;
				Mapping.Triggers.Add(ChordBlocker);

				// Record the dependency the blocker just introduced so FinalizeMappingOrder's topological
				// sort can see it. Without this, two unrelated chord chains that share a key can be sorted
				// such that the blocked mapping is processed before the chord action's mapping, and the
				// blocker reads the chord action's stale post-reset TriggerStateTracker.
				//
				// Flag the entry as blocker-sourced: its {Source = blocked action, Dependant = chord action}
				// direction is what the topological sort needs, but it must NOT feed the post-tick
				// "only trigger last action in chord" delegate suppression, whose semantics are inverted for
				// a blocker (it would cancel the chord action whenever the blocked action also triggered).
				DependentChordActions.Emplace(
					UEnhancedPlayerInput::FDependentChordTracker{ Mapping.Action, ChordMapping.Action, /*bIsFromChordBlocker*/ true });
			}
		}
	}
}

void UEnhancedPlayerInput::ApplyAxisPropertyModifiers(FEnhancedActionKeyMapping& Mapping)
{
	// Axis properties are treated as per-key default modifier layouts.

	// TODO: Make this optional? Opt in or out? Per modifier type?
	//if (!EnhancedInputSettings.bApplyAxisPropertiesAsModifiers)
	//{
	//	return;
	//}

	if (GGlobalAxisConfigMode_None == GGlobalAxisConfigMode)
	{
		return;
	}

	// TODO: This function is causing issues with gamepads, applying a hidden 0.25 deadzone modifier by default. Apply it to mouse inputs only until a better system is in place.
	if (GGlobalAxisConfigMode_All != GGlobalAxisConfigMode &&
		!Mapping.Key.IsMouseButton())
	{
		return;
	}

	// Apply applicable axis property modifiers from the old input settings automatically.
	// TODO: This needs to live at the EnhancedInputSettings level.
	// TODO: Adopt this approach for all modifiers? Most of these are better done at the action level for most use cases.
	FInputAxisProperties KeyAxisProperties;
	if (GetAxisProperties(Mapping.Key, KeyAxisProperties))
	{
		TArray<TObjectPtr<UInputModifier>> Modifiers;

		// If a modifier already exists it should override axis properties.
		auto HasExistingModifier = [&Mapping](UClass* OfType)
		{
			auto TypeMatcher = [&OfType](UInputModifier* Modifier) { return Modifier != nullptr && Modifier->IsA(OfType); };
			return Mapping.Modifiers.ContainsByPredicate(TypeMatcher) || Mapping.Action->Modifiers.ContainsByPredicate(TypeMatcher);
		};

		// Maintain old input system modification order.

		if (KeyAxisProperties.DeadZone > 0.f &&
			!HasExistingModifier(UInputModifierDeadZone::StaticClass()))
		{
			UInputModifierDeadZone* DeadZone = NewObject<UInputModifierDeadZone>();
			DeadZone->LowerThreshold = KeyAxisProperties.DeadZone;
			DeadZone->Type = EDeadZoneType::Axial;
			Modifiers.Add(DeadZone);
		}

		if (KeyAxisProperties.Exponent != 1.f &&
			!HasExistingModifier(UInputModifierResponseCurveExponential::StaticClass()))
		{
			UInputModifierResponseCurveExponential* Exponent = NewObject<UInputModifierResponseCurveExponential>();
			Exponent->CurveExponent = FVector::OneVector * KeyAxisProperties.Exponent;
			Modifiers.Add(Exponent);
		}

		// Sensitivity stacks with user defined.
		// TODO: Unexpected behavior but makes sense for most use cases. E.g. Mouse sensitivity, which is scaled by 0.07 in BaseInput.ini, would be broken by adding a Look action sensitivity.
		if (KeyAxisProperties.Sensitivity != 1.f /* &&
			!HasExistingModifier(UInputModifierScalar::StaticClass())*/)
		{
			UInputModifierScalar* Sensitivity = NewObject<UInputModifierScalar>();
			Sensitivity->Scalar = FVector::OneVector * KeyAxisProperties.Sensitivity;
			Modifiers.Add(Sensitivity);
		}

		if (KeyAxisProperties.bInvert &&
			!HasExistingModifier(UInputModifierNegate::StaticClass()))
		{
			Modifiers.Add(NewObject<UInputModifierNegate>());
		}

		// Add to front of modifier list (these modifiers should be executed before any user defined modifiers)
		Swap(Mapping.Modifiers, Modifiers);
		Mapping.Modifiers.Append(Modifiers);
	}
}

void UEnhancedPlayerInput::SetAppliedInputContextData(const TMap<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData>& NewContextData)
{
	AppliedInputContextData = NewContextData;
}

void UEnhancedPlayerInput::RebuildControlMappings(
	UEnhancedInputUserSettings* UserSettings,
	EInputMappingRebuildType RebuildType,
	bool bIgnoreAllPressedKeysUntilRelease,
	TMap<TObjectPtr<const UInputMappingContext>, TObjectPtr<const UInputMappingContext>>* OutAppliedContextRedirects /*= nullptr*/)
{
	using UE::EnhancedInput::Private::DeepCopyPtrArray;

	const FGameplayTagContainer& CurrentMode = GetCurrentInputMode();
	const bool bInputModeFilteringEnabled = GetDefault<UEnhancedInputDeveloperSettings>()->bEnableInputModeFiltering;

	// Clear existing mappings, but retain the mapping array for later processing
	TArray<FEnhancedActionKeyMapping> OldMappings(MoveTemp(EnhancedActionMappings));
	ClearAllMappings();
	KeyConsumptionData.Reset();
	if (OutAppliedContextRedirects)
	{
		OutAppliedContextRedirects->Reset();
	}

	// Order contexts by priority
	TMap<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData> OrderedInputContexts = AppliedInputContextData;

	// Replace any mapping contexts that may have a redirect on this platform
	if (UEnhancedInputPlatformSettings* PlatformSettings = UEnhancedInputPlatformSettings::Get())
	{
		TMap<TObjectPtr<const UInputMappingContext>, TObjectPtr<const UInputMappingContext>> ContextRedirects;
		PlatformSettings->GetAllMappingContextRedirects(ContextRedirects);
		for (const TPair<TObjectPtr<const UInputMappingContext>, TObjectPtr<const UInputMappingContext>>& Pair : ContextRedirects)
		{
			if (!Pair.Key || !Pair.Value)
			{
				UE_LOGF(LogEnhancedInput, Error, "An invalid Mapping Context Redirect specified in '%ls'", PlatformSettings->GetConfigOverridePlatform());
				continue;
			}

			// Replace the existing IMC with the one that it should be redirected to on the PlayerInput
			if (const FAppliedInputContextData* ExistingIMCData = OrderedInputContexts.Find(Pair.Key))
			{
				OrderedInputContexts.Remove(Pair.Key);
				OrderedInputContexts.Add(Pair.Value, *ExistingIMCData);
				if (OutAppliedContextRedirects)
				{
					OutAppliedContextRedirects->Add(Pair);
				}

				// Optional logging that may be helpful for debugging purposes
				if (PlatformSettings->ShouldLogMappingContextRedirects())
				{
					UE_LOGF(
						LogEnhancedInput,
						Log,
						"'%ls' Redirecting Mapping Context '%ls' -> '%ls'",
						PlatformSettings->GetConfigOverridePlatform(), *Pair.Key->GetName(), *Pair.Value->GetName()
					);
				}
			}
		}
	}

	// Order contexts by priority
	OrderedInputContexts.ValueSort([](const FAppliedInputContextData& A, const FAppliedInputContextData& B) { return A.Priority > B.Priority; });

	TSet<FKey> AppliedKeys;

	TArray<int32> ChordedMappings;

	// Reset the tracking of dependant chord actions
	DependentChordActions.Reset();

	UEnhancedPlayerMappableKeyProfile* PlayerKeyProfile = UserSettings ? UserSettings->GetActiveKeyProfile() : nullptr;

	// An array of keys that are mapped to a given Action.
	// This is populated by any player mapped keys if they exist, or the default mapping from
	// an input mapping context.
	TArray<FKey> MappedKeysToActionName;

	for (const TPair<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData>& ContextPair : OrderedInputContexts)
	{
		// Don't apply context specific keys immediately, allowing multiple mappings to the same key within the same context if required.
		TArray<FKey> ContextAppliedKeys;
		const UInputMappingContext* MappingContext = ContextPair.Key;

		if (!ensure(IsValid(MappingContext)))
		{
			UE_LOGF(LogEnhancedInput, Error, "[%hs] Encountered an invalid mapping context while rebuilding control mappings. Some inputs may be ignored!", __func__);
			continue;
		}

		// Check if this mapping context can be applied in our current input mode on the player
		// If it can't, then we will not process its mappings..
		if (bInputModeFilteringEnabled &&
			MappingContext->ShouldFilterMappingByInputMode() &&
			!MappingContext->GetInputModeQuery().Matches(CurrentMode))
		{
			UE_LOGF(LogEnhancedInput, Verbose, "[%hs] Not applying mappings from IMC '%ls' because it does not meet the requirements of the current input mode '%ls'",
				__func__, *GetNameSafe(MappingContext), *CurrentMode.ToString());

			continue;
		}

		TArray<FEnhancedActionKeyMapping> OrderedMappings = ReorderMappings(MappingContext->GetMappingsForProfile(PlayerKeyProfile ? PlayerKeyProfile->GetProfileIdString() : TEXT("")), DependentChordActions);

		for (FEnhancedActionKeyMapping& Mapping : OrderedMappings)
		{
			// A mapping row with no action (unset in the asset) can contribute nothing to the rebuild.
			if (Mapping.Action == nullptr)
			{
				continue;
			}

			// Clear out mappings from the previous iteration
			MappedKeysToActionName.Reset();

			const UPlayerMappableKeySettings* KeySettings = Mapping.GetPlayerMappableKeySettings();

			// If this mapping has specified a specific key profile, and the current profile isn't it, then don't add this key mapping
			if (KeySettings && PlayerKeyProfile && !KeySettings->SupportedKeyProfileIds.IsEmpty() && !KeySettings->SupportedKeyProfileIds.Contains(PlayerKeyProfile->GetProfileIdString()))
			{
				continue;
			}

			// See if there are any player mapped keys to this action
			if (PlayerKeyProfile && GetDefault<UEnhancedInputDeveloperSettings>()->bEnableUserSettings)
			{
				PlayerKeyProfile->GetPlayerMappedKeysForRebuildControlMappings(Mapping, MappedKeysToActionName);
			}

			// True if there were any player mapped keys to this mapping and we are using those instead.
			const bool bIsPlayerMapping = !MappedKeysToActionName.IsEmpty();

			// If there aren't, then just use the default mapping for this action
			if (!bIsPlayerMapping)
			{
				MappedKeysToActionName.Add(Mapping.Key);
			}

			for (const FKey& PlayerMappedKey : MappedKeysToActionName)
			{
				Mapping.Key = PlayerMappedKey;

				if (IEnhancedInputSubsystemInterface::TrackingKeysForAllActionMappings())
				{
					// Track all key mappings for each action so that we can check if they've already been consumed before executing their action.
					FKeyConsumptionOptions& Opts = KeyConsumptionData.FindOrAdd(Mapping.Action);
					Opts.KeysToConsume.AddUnique(Mapping.Key);
					if (Mapping.Action->bConsumesActionAndAxisMappings)
					{
						Opts.EventsToCauseConsumption |= static_cast<ETriggerEvent>(Mapping.Action->TriggerEventsThatConsumeLegacyKeys);
					}
				}
				else if (Mapping.Action->bConsumesActionAndAxisMappings)
				{
					// If this Input Action is flagged to consume input, then mark it's key state as being consumed every tick.
					// This has the effect where the base UPlayerInput class will not fire any legacy bindings
					FKeyConsumptionOptions& Opts = KeyConsumptionData.FindOrAdd(Mapping.Action);
					Opts.KeysToConsume.AddUnique(Mapping.Key);
					Opts.EventsToCauseConsumption |= static_cast<ETriggerEvent>(Mapping.Action->TriggerEventsThatConsumeLegacyKeys);
				}

				if (!AppliedKeys.Contains(Mapping.Key))
				{
					// TODO: Wasteful query as we've already established chord state within ReorderMappings. Store TOptional bConsumeInput per mapping, allowing override? Query override via delegate?
					auto IsChord = [](const UInputTrigger* Trigger)
					{
						return Cast<const UInputTriggerChordAction>(Trigger) != nullptr;
					};
					bool bHasActionChords = HasTriggerWith(IsChord, Mapping.Action->Triggers);
					bool bHasChords = bHasActionChords || HasTriggerWith(IsChord, Mapping.Triggers);

					// Chorded actions can't consume input or they would hide the action they are chording.
					if (!bHasChords && Mapping.Action->bConsumeInput)
					{
						ContextAppliedKeys.Add(Mapping.Key);
					}

					int32 NewMappingIndex = AddMapping(Mapping);
					FEnhancedActionKeyMapping& NewMapping = EnhancedActionMappings[NewMappingIndex];

					// Re-instance modifiers
					DeepCopyPtrArray<UInputModifier>(Mapping.Modifiers, MutableView(NewMapping.Modifiers));

					ApplyAxisPropertyModifiers(NewMapping);

					// Re-instance triggers
					DeepCopyPtrArray<UInputTrigger>(Mapping.Triggers, MutableView(NewMapping.Triggers));

					if (bHasChords)
					{
						// TODO: Re-prioritize chorded mappings (within same context only?) by number of chorded actions, so Ctrl + Alt + [key] > Ctrl + [key] > [key].
						// TODO: Above example shouldn't block [key] if only Alt is down, as there is no direct Alt + [key] mapping.y
						ChordedMappings.Add(NewMappingIndex);

						// Action level chording triggers need to be evaluated at the mapping level to ensure they block early enough.
						// TODO: Continuing to evaluate these at the action level is redundant.
						if (bHasActionChords)
						{
							for (const UInputTrigger* Trigger : Mapping.Action->Triggers)
							{
								if (IsChord(Trigger))
								{
									NewMapping.Triggers.Add(DuplicateObject(Trigger, nullptr));
								}
							}
						}
					}
				}
			}
		}

		AppliedKeys.Append(MoveTemp(ContextAppliedKeys));
	}

	InjectChordBlockers(ChordedMappings);

	// Final ordering pass: ensure chording-action mappings appear before chorded mappings in the merged
	// EnhancedActionMappings list, even when they live in different Input Mapping Contexts. The per-IMC
	// reorder only handles ordering within a single IMC; without this pass, a chord trigger that references
	// an action in a lower-priority IMC reads the chord action's state before that action has been processed
	// this tick, sees the post-reset default (None), and the chord never fires.
	FinalizeMappingOrder();

	ForceRebuildingKeyMaps(false);

	// Clean out invalidated actions
	if (RebuildType == EInputMappingRebuildType::RebuildWithFlush)
	{
		ActionInstanceData.Empty();
	}
	else
	{

		// Remove action instance data for actions that are not referenced in the new action mappings
		TSet<const UInputAction*> RemovedActions;
		for (TPair<TObjectPtr<const UInputAction>, FInputActionInstance>& ActionInstance : ActionInstanceData)
		{
			RemovedActions.Add(ActionInstance.Key.Get());
		}

		for (FEnhancedActionKeyMapping& Mapping : EnhancedActionMappings)
		{
			RemovedActions.Remove(Mapping.Action);

			// Retain old mapping trigger/modifier state for identical key -> action mappings.
			TArray<FEnhancedActionKeyMapping>::SizeType Idx = OldMappings.IndexOfByPredicate(
				[&Mapping](const FEnhancedActionKeyMapping& Other)
				{
					// Use Equals() to ignore Triggers' values. We want to keep their values from before remapping to
					// prevent resets. Otherwise, triggers like UInputTriggerPressed re-trigger when their value is
					// reset to 0; and time counting triggers, like UInputTriggerHold, restart their time.
					// But don't ignore Modifier and Trigger types and their order in the comparison. If we did, we'd
					// replace new mappings for old ones with different Trigger and Modifier settings.
					return Mapping.Equals(Other);
				});

			if (Idx != INDEX_NONE)
			{
				// REBUILT MAPPING: This mapping existed before the rebuild with the same
				// Action, Key, and trigger/modifier types, as well as the same Player Mappable
				// Key settings (SettingBehavior and PlayerMappableKeySettings now participate in
				// Equals(), so a mapping that overrides its settings is treated as new rather than
				// being stomped by the old mapping in the MoveTemp below).

				// Fix for UE-270589: Use triggers from the new (potentially higher-priority) IMC,
				// but transfer runtime state from the old triggers to prevent false transitions.
				// Equals() ensures triggers match in class and order, so index pairing is safe.
				if (bRespectIMCPriorityForTriggers)
				{
					// Transfer runtime state (LastValue, HeldDuration, etc.) from old triggers
					// to new ones via OnTriggerReinstanced before replacement. This prevents
					// Pressed triggers from re-firing (LastValue preserved as "already actuated"),
					// preserves timed trigger progress, and avoids needing bShouldBeIgnored which
					// would break continuous triggers like Down. (UE-372464)
					const int32 NumTriggers = FMath::Min(Mapping.Triggers.Num(), OldMappings[Idx].Triggers.Num());
					for (int32 TriggerIdx = 0; TriggerIdx < NumTriggers; ++TriggerIdx)
					{
						if (Mapping.Triggers[TriggerIdx] && OldMappings[Idx].Triggers[TriggerIdx])
						{
							Mapping.Triggers[TriggerIdx]->OnTriggerReinstanced(OldMappings[Idx].Triggers[TriggerIdx]);
						}
					}

					// Transfer runtime state from old modifiers to new ones (e.g. smoothing accumulators).
					const int32 NumModifiers = FMath::Min(Mapping.Modifiers.Num(), OldMappings[Idx].Modifiers.Num());
					for (int32 ModifierIdx = 0; ModifierIdx < NumModifiers; ++ModifierIdx)
					{
						if (Mapping.Modifiers[ModifierIdx] && OldMappings[Idx].Modifiers[ModifierIdx])
						{
							Mapping.Modifiers[ModifierIdx]->OnModifierReinstanced(OldMappings[Idx].Modifiers[ModifierIdx]);
						}
					}

					OldMappings[Idx].Triggers = MoveTemp(Mapping.Triggers);
					OldMappings[Idx].Modifiers = MoveTemp(Mapping.Modifiers);
				}

				Mapping = MoveTemp(OldMappings[Idx]);
				OldMappings.RemoveAtSwap(Idx);
			}
			else
			{
				// This is a NEW key mapping that did not exist on the player before. No matching old mapping exists.
				// If the key is already held, mark it to be ignored until release to prevent
				// false trigger events on the first evaluation. This only applies to new
				// mappings. Rebuilt mappings preserve trigger state in the scope above
				if (bIgnoreAllPressedKeysUntilRelease && Mapping.Action->ValueType == EInputActionValueType::Boolean)
				{
					// Honor keys pressed earlier this frame, not just keys already swapped into bDown.
					// AddMappingContext is commonly called synchronously (bForceImmediately) in response
					// to the same key press that should be ignored; at that point the IE_Pressed event is
					// still queued in the accumulator and bDown is false, so a raw bDown check misses it
					// and the action fires immediately - i.e. the option appears to do nothing (UE-373710).
					bool bKeyConsideredPressed;
					if (bIgnorePressedKeysPendingSwapOnRebuild)
					{
						bKeyConsideredPressed = IsKeyDownOrPendingPress(Mapping.Key);
					}
					else
					{
						const FKeyState* MappedKeyState = GetKeyState(Mapping.Key);
						bKeyConsideredPressed = (MappedKeyState && MappedKeyState->bDown);
					}

					if (bKeyConsideredPressed)
					{
						AddIgnoredKey(Mapping.Key, Mapping.Action);
					}
				}
			}
		}

		// Actions that are no longer mapped to a key may have been "In progress" by the player
		// Notify the player input object so that it can reconcile this state and call the "Canceled" event
		// on the next evaluation of the input.
		NotifyInputActionsUnmapped(RemovedActions);
	}

	// Perform a modifier calculation pass on the default data to initialize values correctly.
	// We do this at the end to ensure ActionInstanceData is accessible without requiring a tick for new/flushed actions.
	for (FEnhancedActionKeyMapping& Mapping : EnhancedActionMappings)
	{
		InitializeMappingActionModifiers(Mapping);
	}
}

IEnhancedInputSubsystemInterface* UEnhancedPlayerInput::GetOwningInputSubsystem() const
{
	if (const ULocalPlayer* LocalPlayer = GetOwningLocalPlayer())
	{
		return ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(LocalPlayer);
	}

	return Cast<IEnhancedInputSubsystemInterface>(WeakOwningInputSubsystem.Get());
}

void UEnhancedPlayerInput::ProcessInputStack(const TArray<UInputComponent*>& InputComponentStack, const float DeltaTime, const bool bGamePaused)
{
	// Re-assert this player input's continuous/forced injection immediately before the stack is consumed,
	// so it is evaluated this frame. Historically the owning subsystem's forced input was ticked from
	// FEnhancedInputModule after the world tick -- one frame after ProcessInputStack had already drained
	// InputsInjectedThisTick -- adding a constant frame of latency to every injected input (the shipping
	// touch paths that ride continuous injection included). The editor subsystem drives its own forced
	// input before calling ProcessInputStack and deliberately leaves its back-reference unset, so
	// GetOwningInputSubsystem returns null and this is a no-op there.
	if (UE::Input::bApplyForcedInputAtConsumeTime)
	{
		if (IEnhancedInputSubsystemInterface* OwningSubsystem = GetOwningInputSubsystem())
		{
			OwningSubsystem->TickForcedInput(DeltaTime);
		}
	}

	// Latch snapshotted async world state once for the entire ProcessInputStack call so delta normalization,
	// timed triggers, and post-evaluation timestamps observe consistent values even if BeginUpdate updates
	// the atomics concurrently on the game thread.
	TOptional<float> ScopedAsyncTimeDilation;
	TOptional<float> ScopedAsyncCurrentTime;
	TOptional<float> ScopedAsyncRealTimeDelta;
	if (ShouldUseAsyncCachedWorldState())
	{
		const float Dilation = CachedAsyncTimeDilation.load(std::memory_order_relaxed);
		const float CachedRealTime = CachedAsyncRealTimeSeconds.load(std::memory_order_relaxed);
		const float RealTimeStep = Dilation != 0.0f ? (DeltaTime / Dilation) : DeltaTime;
		const float BaseTime = (LastFrameTime == 0.0f && CachedRealTime > 0.0f) ? CachedRealTime : LastFrameTime;
		const float CurrentTime = FMath::Max(CachedRealTime, BaseTime + RealTimeStep);

		ScopedAsyncTimeDilation = Dilation;
		ScopedAsyncCurrentTime = CurrentTime;
		ScopedAsyncRealTimeDelta = CurrentTime - BaseTime;
	}

	TGuardValue<TOptional<float>> TimeDilationGuard(EvaluatedAsyncTimeDilation, ScopedAsyncTimeDilation);
	TGuardValue<TOptional<float>> CurrentTimeGuard(EvaluatedAsyncCurrentTime, ScopedAsyncCurrentTime);
	TGuardValue<TOptional<float>> RealTimeDeltaGuard(EvaluatedAsyncRealTimeDelta, ScopedAsyncRealTimeDelta);

	Super::ProcessInputStack(InputComponentStack, DeltaTime, bGamePaused);
}

void UEnhancedPlayerInput::EvaluateKeyMapState(const float DeltaTime, const bool bGamePaused, OUT TArray<TPair<FKey, FKeyState*>>& KeysWithEvents)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(EnhPIS_KeyDownPrev);

	const UEnhancedInputDeveloperSettings* Settings = GetDefault<UEnhancedInputDeveloperSettings>();
	bool bWasAnyKeyDownLastFrame = false;

	for (TPair<FKey, FKeyState>& KeyPair : GetKeyStateMap())
	{
		FKeyState& KeyState = KeyPair.Value;
		// TODO: Can't just use bDownPrevious as paired axis event edges may not fire due to axial deadzoning/missing axis properties. Need to change how this is detected in PlayerInput.cpp.
		bool bWasDown = KeyState.bDownPrevious || KeyState.EventCounts[IE_Pressed].Num() || KeyState.EventCounts[IE_Repeat].Num();

		bWasDown |=
			(KeyPair.Key.IsAnalog() || KeyPair.Key.IsButtonAxis()) &&
			KeyState.RawValue.SizeSquared() != 0;	// Analog inputs should pulse every (non-zero) tick to retain compatibility with UE4.

		// When UPlayerInput::FlushPressedKeys is called any keys that are down will have their RawValue set to 0, and their bDown/bDownPrevious state will be reset to false.
		// However, their "Value" will not be reset until UPlayerInput::ProcessInputStack. We need to detect if this key was down previously after a flush
		// so that the Enhanced Input action will correctly fire the triggered values.
		const bool bKeyWasJustFlushed = 
			bIsFlushingInputThisFrame && 
			Settings->bSendTriggeredEventsWhenInputIsFlushed && 
			!KeyState.Value.IsZero() && 
			KeyState.RawValue.IsZero() && 
			!KeyState.bDown;

		bWasDown |= bKeyWasJustFlushed;
			
		// Keep track of the state of every key so that when we are done iterating we can have a meaningful value for EKeys::AnyKey
		// Any key does not support analog events, and we want to know if any non-analog key was pressed last frame at all.
		if (UE::Input::IsAnyKeyStateConsideredPressed(KeyPair.Key, KeyState))
		{
			bWasAnyKeyDownLastFrame |= bWasDown;
		}

		KeyState.bActuatedPrevious = bWasDown;
	}

	bAnyKeyActuatedPrevious = bWasAnyKeyDownLastFrame;
	InputEventBase += EventCount;
	Super::EvaluateKeyMapState(DeltaTime, bGamePaused, KeysWithEvents);
}

void UEnhancedPlayerInput::EvaluateInputDelegates(const TArray<UInputComponent*>& InputComponentStack, const float DeltaTime, const bool bGamePaused, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(EnhPIS_Main);

	Super::EvaluateInputDelegates(InputComponentStack, DeltaTime, bGamePaused, KeysWithEvents);

	// Calculate the current delta time as a fallback in case the Time Dilation is set to 0.0
	// This will ensure that Timed Triggers are calculated in real time.
	// During off-game-thread async mirror evaluation, use the latched world real-time clock instead of reading GT-only UWorld::RealTimeSeconds.
	float CurrentTime = 0.0f;
	if (EvaluatedAsyncCurrentTime.IsSet())
	{
		CurrentTime = EvaluatedAsyncCurrentTime.GetValue();
	}
	else if (ShouldUseAsyncCachedWorldState())
	{
		CurrentTime = LastFrameTime + DeltaTime;
	}
	else
	{
		const UWorld* World = GetWorld();
		// If there is no world, then add 1/60 to the last frame time to try and recover at least some
		// semblance of real time passing. 
		CurrentTime = World ? static_cast<float>(World->GetRealTimeSeconds()) : LastFrameTime + (1.0f / 60.0f);
	}
	
	// Reset action instance timers where necessary post delegate calls
	for (TPair<TObjectPtr<const UInputAction>, FInputActionInstance>& ActionPair : ActionInstanceData)
	{
		FInputActionInstance& ActionData = ActionPair.Value;
		switch (ActionData.TriggerEvent)
		{
		case ETriggerEvent::None:
		case ETriggerEvent::Canceled:
		case ETriggerEvent::Completed:
			ActionData.ElapsedProcessedTime = 0.f;
			break;
		}
		if (ActionData.TriggerEvent != ETriggerEvent::Triggered)
		{
			ActionData.ElapsedTriggeredTime = 0.f;
		}

		// Delay MappingTriggerState reset until here to allow dependent triggers (e.g. chords) access to this tick's values.
		ActionData.TriggerStateTracker = FTriggerStateTracker();
	}

	// Remove any input actions that are no longer mapped to the player. At this point they will have been evaluated and 
	// fired any "Canceled" input events needed
	for (const UInputAction* IA : ActionsThatHaveBeenRemovedFromMappings)
	{
		ActionInstanceData.Remove(IA);
	}

	// We can clear our queue of mappings that have been removed on the next iteration directly after a key rebuild.
	ActionsThatHaveBeenRemovedFromMappings.Reset();

	LastFrameTime = CurrentTime;
	KeysPressedThisTick.Reset();
	bIsFlushingInputThisFrame = false;
	ConsumedInputActions.Reset();
}

void UEnhancedPlayerInput::PrepareInputDelegatesForEvaluation(const TArray<UInputComponent*>& InputComponentStack, const float DeltaTime, const bool bGamePaused, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents)
{
	Super::PrepareInputDelegatesForEvaluation(InputComponentStack, DeltaTime, bGamePaused, KeysWithEvents);

	// Process Action bindings
	ActionsWithEventsThisTick.Reset();
	ActionsWithSameTickPulseThisTick.Reset();
	ActionsGenuinelyActuatedThisTick.Reset();
	Swap(ActionInputSourcesThisTick, ActionInputSourcesLastTick);
	ActionInputSourcesThisTick.Reset();

	// Calculate the current delta time as a fallback in case the Time Dilation is set to 0.0
	// This will ensure that Timed Triggers are calculated in real time.
	// During off-game-thread async mirror evaluation, use the latched world real-time clock instead of reading GT-only UWorld::RealTimeSeconds.
	float CurrentTime = 0.0f;
	if (EvaluatedAsyncCurrentTime.IsSet())
	{
		CurrentTime = EvaluatedAsyncCurrentTime.GetValue();
		RealTimeDeltaSeconds = EvaluatedAsyncRealTimeDelta.Get(DeltaTime);
	}
	else if (ShouldUseAsyncCachedWorldState())
	{
		CurrentTime = LastFrameTime + DeltaTime;
		RealTimeDeltaSeconds = DeltaTime;
	}
	else
	{
		const UWorld* World = GetWorld();
		// If there is no world, then add 1/60 to the last frame time to try and recover at least some
		// semblance of real time passing. 
		CurrentTime = World ? static_cast<float>(World->GetRealTimeSeconds()) : LastFrameTime + (1.0f / 60.0f);
		RealTimeDeltaSeconds = CurrentTime - LastFrameTime;
	}
	
	// Use non-dilated delta time for processing
	const float Dilation = GetEffectiveTimeDilation();
	const float NonDilatedDeltaTime = Dilation != 0.0f ? DeltaTime / Dilation : RealTimeDeltaSeconds;

	// Handle input devices, applying modifiers and triggers
	for (FEnhancedActionKeyMapping& Mapping : EnhancedActionMappings)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_CONDITIONAL(EnhPIS_Devices, UE::Input::bTraceDetailedEvaluation);

		if (!Mapping.Action)
		{
			continue;
		}

		FKeyState* KeyState = nullptr;
		FKey ResolvedKey;

		// If the mapping was to AnyKey, then it won't be in the KeyStateMap and we need to handle it specially. 
		if (Mapping.Key == EKeys::AnyKey)
		{
			// We can just get the first value in the key state map that has been pressed or released, that's what we really care about with this key type
			for (TPair<FKey, FKeyState>& KeyStatePair : KeyStateMap)
			{
				// EKeys::AnyKey will only use non-analog keys. the same as the legacy system.
				if (!UE::Input::IsKeyValidForAnyKey(KeyStatePair.Key))
				{
					continue;
				}

				// If we have no Substitute key, then we can simply use the key state of the first available key with pressed events.
				if (CurrentlyInUseAnyKeySubstitute == NAME_None && UE::Input::IsAnyKeyStateConsideredPressed(KeyStatePair.Key, KeyStatePair.Value))
				{
					KeyState = &KeyStatePair.Value;
					ResolvedKey = KeyStatePair.Key;
					CurrentlyInUseAnyKeySubstitute = KeyStatePair.Key.GetFName();
					break;
				}

				// If we have a substitute key already, then we can just look for the key of this name in the map
				else if (KeyStatePair.Key.GetFName() == CurrentlyInUseAnyKeySubstitute)
				{
					// If the substitute key was just released, then we can reset our currently in 
					// use substitute key so that it can be replaced by something else on the next key press.					
					if (UE::Input::IsAnyKeyStateConsideredReleased(KeyStatePair.Key, KeyStatePair.Value))
					{
						CurrentlyInUseAnyKeySubstitute = NAME_None;
					}

					KeyState = &KeyStatePair.Value;
					ResolvedKey = KeyStatePair.Key;
					break;
				}
			}
		}
		// Virtual Keys have different values which are set at runtime depending on the platform. We need to make sure
		// that we are grabbing the actual FKey name that it represents
		else if (Mapping.Key.IsVirtual())
		{
			ResolvedKey = Mapping.Key.GetVirtualKey();
			KeyState = GetKeyState(ResolvedKey);
		}
		else
		{
			ResolvedKey = Mapping.Key;
			KeyState = GetKeyState(ResolvedKey);
		}
		
		FVector RawKeyValue = KeyState ? KeyState->RawValue : FVector::ZeroVector;
		//UE_CLOGF(RawKeyValue.SizeSquared(), LogEnhancedInput, Warning, "Key %ls - state %ls", *Mapping.Key.GetDisplayName().ToString(), *RawKeyValue.ToString());

		// UPlayerInput::InputTouch stores the screen position in RawValue for all touch events,
		// including Ended. IsActuated() checks RawValue magnitude against the actuation threshold —
		// screen coordinates always exceed it, so the action appears permanently actuated and
		// Release/Hold/Tap triggers stay stuck.
		// - Boolean actions: derive value from bDown so magnitude reflects press state (0 or 1).
		// - Axis1D/2D/3D actions: zero the value once the touch is no longer held; while held the
		//   screen position is the intended value.
		// Gesture keys (Pinch/Rotate/etc.) have the same hazard: their RawValue is never refreshed
		// per-frame, so a stale non-zero value keeps an analog key actuated forever (UE-384607).
		if (UE::Input::bCorrectTouchBoolActionKeys &&
			KeyState &&
			(Mapping.Key.IsTouch() || Mapping.Key.IsGesture()))
		{
			if (Mapping.Action->ValueType == EInputActionValueType::Boolean)
			{
				RawKeyValue.X = KeyState->bDown;
				RawKeyValue.Y = 0.0f;
			}
			else if (!KeyState->bDown)
			{
				RawKeyValue = FVector::ZeroVector;
			}
		}

		// Should this key be ignored because it was down during a context switch or flush?
		// If so, check if it is back up, otherwise ignore it.
		// bWasJustFlushed bridges the one-tick gap between a flush and the next OS event
		// restoring bDown, preventing premature clearing of the ignore state.
		if (KeyState && IsKeyIgnored(Mapping.Key, Mapping.Action))
		{
			if (KeyState->bDown || KeyState->bWasJustFlushed)
			{
				continue;
			}
			else
			{
				// Key is physically back up; clear the ignored state for every mapping of this key.
				RemoveIgnoredKey(Mapping.Key);
				UE_LOGF(LogEnhancedInput, Verbose, "Key %ls is no longer ignored", *Mapping.Key.ToString());
			}
		}
		
		// Establish update type. KeyState already resolved the virtual key (and the AnyKey substitute, whose
		// previous state is tracked across all keys rather than per substitute).
		const bool bDownLastTick = (Mapping.Key == EKeys::AnyKey) ? bAnyKeyActuatedPrevious : (KeyState != nullptr && KeyState->bActuatedPrevious);
		// TODO: Can't just use bDown as paired axis event edges may not fire due to axial deadzoning/missing axis properties. Need to change how this is detected in PlayerInput.cpp.
		bool bKeyIsDown = KeyState && (KeyState->bDown || KeyState->EventCounts[IE_Pressed].Num() || KeyState->EventCounts[IE_Repeat].Num());
		// Analog inputs should pulse every (non-zero) tick to retain compatibility with UE4. TODO: This would be better handled at the device level.
		bKeyIsDown |= (Mapping.Key.IsAnalog() || Mapping.Key.IsButtonAxis()) && RawKeyValue.SizeSquared() > 0;

		const bool bKeyIsReleased = !bKeyIsDown && bDownLastTick;
		const bool bKeyIsHeld = bKeyIsDown && bDownLastTick;

		const EKeyEvent KeyEvent = bKeyIsHeld ? EKeyEvent::Held : ((bKeyIsDown || bKeyIsReleased) ? EKeyEvent::Actuated : EKeyEvent::None);

		const FVector* PressedThisTickValue = (Mapping.Key == EKeys::AnyKey) ?
			KeysPressedThisTick.Find(FKey(CurrentlyInUseAnyKeySubstitute)) :
			KeysPressedThisTick.Find(Mapping.Key);
		
		// Record this mapping's TRUE (pre-synthesis) actuation state, before the same-tick pulse override
		// below can overwrite RawKeyValue. Used to tell a genuine hold via another mapping on this action
		// apart from a same-tick pulse on this one (see ActionsGenuinelyActuatedThisTick).
		if (!RawKeyValue.IsZero())
		{
			ActionsGenuinelyActuatedThisTick.Add(Mapping.Action);
		}

		// For keys that were pressed and released within the same frame, set their RawValue so that
		// InputTriggers are aware that they have been pressed
		if(PressedThisTickValue && bKeyIsDown && KeyState->EventCounts[IE_Pressed].Num() && KeyState->EventCounts[IE_Released].Num() && RawKeyValue.IsZero())
		{
			RawKeyValue = *PressedThisTickValue;

			// The synthesized "pressed" value above only shows the action-level trigger evaluation the
			// press half of this tick's pulse; the real release that also happened this tick has no later
			// tick to be observed in (no further key events will arrive to prompt re-evaluation). Flag the
			// action so the post-tick pass can additionally evaluate its triggers against the true
			// released value, letting release-edge triggers like Tap resolve within this same tick.
			if (UE::Input::bFireFullTapEventsWithinSameTick)
			{
				ActionsWithSameTickPulseThisTick.Add(Mapping.Action);
			}
		}

		// Perform update
		ProcessActionMappingEvent(Mapping.Action, NonDilatedDeltaTime, bGamePaused, RawKeyValue, KeyEvent, Mapping.Modifiers, Mapping.Triggers, Mapping.bHasAlwaysTickTrigger, ResolvedKey, bKeyIsReleased);
	}


	// Strip stored injected input states that weren't re-injected this tick
	for (auto It = LastInjectedActions.CreateIterator(); It; ++It)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_CONDITIONAL(EnhPIS_InjectedStrip, UE::Input::bTraceDetailedEvaluation);
		TObjectPtr<const UInputAction> InjectedAction = *It;

		if (!InjectedAction)
		{
			It.RemoveCurrent();
		}
		else if (!InputsInjectedThisTick.Contains(InjectedAction))
		{
			// Reset action state by "releasing the key".
			ProcessActionMappingEvent(
				InjectedAction,
				NonDilatedDeltaTime,
				bGamePaused,
				FInputActionValue(),
				EKeyEvent::Actuated,
				{},
				{},
				/* bHasAlwaysTickTrigger= */ false);
			
			It.RemoveCurrent();
		}
	}

	// Handle injected inputs, applying modifiers and triggers
	for (TPair<TObjectPtr<const UInputAction>, FInjectedInputArray>& InjectedPair : InputsInjectedThisTick)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_CONDITIONAL(EnhPIS_Injected, UE::Input::bTraceDetailedEvaluation);
		TObjectPtr<const UInputAction> InjectedAction = InjectedPair.Key;
		if (!InjectedAction)
		{
			continue;
		}

		// Update last injection status data
		bool bDownLastTick = false;
		LastInjectedActions.Emplace(InjectedAction, &bDownLastTick);

		EKeyEvent KeyEvent = bDownLastTick ? EKeyEvent::Held : EKeyEvent::Actuated;
		for (FInjectedInput& InjectedInput : InjectedPair.Value.Injected)
		{
			// Perform update
			ProcessActionMappingEvent(InjectedAction, NonDilatedDeltaTime, bGamePaused, InjectedInput.RawValue, KeyEvent, InjectedInput.Modifiers, InjectedInput.Triggers);
		}
	}
	InputsInjectedThisTick.Reset();


	// Post tick action instance updates
	for (TPair<TObjectPtr<const UInputAction>, FInputActionInstance>& ActionPair : ActionInstanceData)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_CONDITIONAL(EnhPIS_PostTick, UE::Input::bTraceDetailedEvaluation);

		TObjectPtr<const UInputAction> Action = ActionPair.Key;
		FInputActionInstance& ActionData = ActionPair.Value;
		ActionData.EvaluationDeltaTime = NonDilatedDeltaTime;
		ETriggerState TriggerState = ETriggerState::None;
		bool bSameTickFullPulse = false;
		const FActionProcessing Processing = (Action && HasActionProcessing()) ? GetActionProcessing(*Action) : FActionProcessing();

		const bool bHadEvents = ActionsWithEventsThisTick.Contains(Action);
		if (bHadEvents)
		{
			// Apply action modifiers
			FInputActionValue RawValue = ActionData.Value; 
			ActionData.Value = ApplyModifiers(ActionData.Modifiers, ActionData.Value, NonDilatedDeltaTime);
			if (Processing.bValue)
			{
				ActionData.Value = FInputActionValue(ActionData.Value.GetValueType(), ProcessModifiedActionValue(*Action, ActionData.Value).Get<FVector>());
			}

			// Update what state to use for this data in the case of there being no triggers, otherwise we can get incorrect triggered
			// states even if the modified value is Zero
			if(ActionData.Value.Get<FVector>() != RawValue.Get<FVector>())
			{
				ActionData.TriggerStateTracker.SetStateForNoTriggers(ActionData.Value.IsNonZero() ? ETriggerState::Triggered : ETriggerState::None);	
			}

			ETriggerState PrevState = ActionData.TriggerStateTracker.GetState();
			// Evaluate action triggers. We must always call EvaluateTriggers to update any internal state, even when paused.
			TriggerState = ActionData.TriggerStateTracker.EvaluateTriggers(this, ActionData.Triggers, ActionData.Value, NonDilatedDeltaTime);
			TriggerState = ActionData.TriggerStateTracker.GetMappingTriggerApplied() ? FMath::Min(TriggerState, PrevState) : TriggerState;

			// This action's key(s) were pressed AND released within this same tick. 
			bSameTickFullPulse = UE::Input::bFireFullTapEventsWithinSameTick
				&& ActionsWithSameTickPulseThisTick.Contains(Action)
				&& !ActionsGenuinelyActuatedThisTick.Contains(Action);

			if (bSameTickFullPulse)
			{
				FInputActionValue ReleasedValue = ApplyModifiers(ActionData.Modifiers, FInputActionValue(ActionData.Value.GetValueType(), FVector::ZeroVector), NonDilatedDeltaTime);
				if (Processing.bValue)
				{
					ReleasedValue = FInputActionValue(ReleasedValue.GetValueType(), ProcessModifiedActionValue(*Action, ReleasedValue).Get<FVector>());
				}
				TriggerState = ActionData.TriggerStateTracker.EvaluateTriggers(this, ActionData.Triggers, ReleasedValue, NonDilatedDeltaTime);
				// Deliberately leave ActionData.Value holding the pressed value: the Started and Triggered
				// delegates fired for this pulse must still observe it (e.g. the sign of a mouse wheel notch).
				// The synthesized Completed delegate is handed the released value by the dispatch loop instead.
			}

			// However, if the game is paused invalidate trigger unless the action allows it.
			// TODO: Potential issues with e.g. hold event that's canceled due to pausing, but jumps straight back to its "triggered" state on unpause if the user continues to hold the key.
			if (bGamePaused && !Action->bTriggerWhenPaused)
			{
				TriggerState = ETriggerState::None;
			}
		}

		// Use the new trigger state to determine a trigger event based on changes from the previous trigger state.
		// bSameTickFullPulse was resolved above (false if this action never had events this tick, in which
		// case ActionsWithSameTickPulseThisTick could not contain it either -- see the invariant noted there).
		ActionData.TriggerEventInternal = GetTriggerStateChangeEvent(ActionData.LastTriggerState, TriggerState, bSameTickFullPulse);
		ActionData.TriggerEvent = ConvertInternalTriggerEvent(ActionData.TriggerEventInternal);
		// A same-tick full pulse resolves completely within this one tick (the key has already come back
		// up), so leave the tracker at None rather than Triggered -- otherwise, with no further key event
		// ever arriving to prompt re-evaluation, the next tick would default to None anyway and spuriously
		// fire a second Completed for a hold that never happened.
		ActionData.LastTriggerState = (ActionData.TriggerEventInternal == ETriggerEventInternal::StartedTriggeredAndCompleted) ? ETriggerState::None : TriggerState;
		FElapsedTimeShadow* Shadow = Processing.bElapsedTime ? &ElapsedTimeShadows.FindOrAdd(FObjectKey(Action.Get())) : nullptr;
		if (Shadow)
		{
			RestoreFromShadow(*Shadow, ActionData);
		}
		// Evaluate time per action after establishing the internal trigger state across all mappings
		ActionData.ElapsedProcessedTime += TriggerState != ETriggerState::None ? NonDilatedDeltaTime : 0.f;
		ActionData.ElapsedTriggeredTime += (ActionData.TriggerEvent == ETriggerEvent::Triggered) ? NonDilatedDeltaTime : 0.f;
		if (Shadow)
		{
			Shadow->UnprocessedElapsedProcessedTime = ActionData.ElapsedProcessedTime;
			Shadow->UnprocessedElapsedTriggeredTime = ActionData.ElapsedTriggeredTime;
			ActionData.ElapsedProcessedTime = ProcessActionElapsedTime(*Action, ActionData.ElapsedProcessedTime);
			ActionData.ElapsedTriggeredTime = ProcessActionElapsedTime(*Action, ActionData.ElapsedTriggeredTime);
			Shadow->ProcessedElapsedProcessedTime = ActionData.ElapsedProcessedTime;
			Shadow->ProcessedElapsedTriggeredTime = ActionData.ElapsedTriggeredTime;
		}
		if (TriggerState == ETriggerState::Triggered)
		{
			ActionData.LastTriggeredWorldTime = CurrentTime;
		}
		else if (Action && (ActionData.TriggerEvent == ETriggerEvent::Completed || ActionData.TriggerEvent == ETriggerEvent::Canceled))
		{
			// The mapping that ended can already be at None, or have been unmapped entirely.
			const FObjectKey ActionKey(Action.Get());
			if (FActionInputSources* Previous = ActionInputSourcesLastTick.Find(ActionKey))
			{
				ActionInputSourcesThisTick.Add(ActionKey, MoveTemp(*Previous));
			}
		}
		else if (bHadEvents && ActionData.TriggerEvent == ETriggerEvent::None)
		{
			ActionInputSourcesThisTick.Remove(FObjectKey(Action.Get()));
		}
	}
}

bool UEnhancedPlayerInput::EvaluateInputComponentDelegates(UInputComponent* const InputComponent, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents, const float DeltaTime, const bool bGamePaused)
{
	bool bBlocksInput = false;
	const bool bCheckConsumedKeys = IEnhancedInputSubsystemInterface::TrackingKeysForAllActionMappings();

	// Per-thread: evaluation can run off the game thread (see FScopedAllowOffGameThreadInputEvaluation),
	// concurrently with the game thread's own input processing. Same for the triggered-delegate scratch below.
	static thread_local TArray<FKey> KeysToConsume;
	static thread_local TArray<FKey> KeysToConsumeBeforeLegacy;

#if DEV_ONLY_KEY_BINDINGS_AVAILABLE
	// Cache modifier key states for debug key bindings
	const bool bAlt = IsAltPressed(), bCtrl = IsCtrlPressed(), bShift = IsShiftPressed(), bCmd = IsCmdPressed();
#endif
	
	// We only want to process enhanced input components in this subclass
	if (UEnhancedInputComponent* const IC = Cast<UEnhancedInputComponent>(InputComponent))
	{
		// Trigger bound event delegates
		static thread_local TArray<TUniquePtr<FEnhancedInputActionEventBinding>> TriggeredDelegates;
		// Completed delegates synthesized by a same-tick full pulse (see StartedTriggeredAndCompleted)
		// must fire after Triggered. Use this array to ensure the order is correct and defer their execution until the end.
		static thread_local TArray<TUniquePtr<FEnhancedInputActionEventBinding>> DeferredCompletedDelegates;
		
		const bool bShouldCheckForLegacyKeyConsumption = IC->ShouldCheckForLegacyKeyConsumption();
		for (const TUniquePtr<FEnhancedInputActionEventBinding>& Binding : IC->GetActionEventBindings())
		{
			// PERF: Lots of map lookups! Group EnhancedActionBindings by Action?
			if (const FInputActionInstance* ActionData = FindActionInstanceData(Binding->GetAction()))
			{
				const FKeyConsumptionOptions* const ConsumptionData = KeyConsumptionData.Find(ActionData->GetSourceAction());

				if (bCheckConsumedKeys && bShouldCheckForLegacyKeyConsumption && (ActionData->LastTriggerState != ETriggerState::None || ActionData->TriggerEvent != ETriggerEvent::None))
				{
					// Don't do this action if its triggering keys were consumed elsewhere
					if (ConsumptionData)
					{
						bool bHasActiveConsumedKey = false;
						bool bHasActiveUnconsumedKey = false;

						for (const FKey& KeyToConsume : ConsumptionData->KeysToConsume)
						{
							KeysToConsume.AddUnique(KeyToConsume);
							// Skip any action whose triggering keys have already been consumed.
							if (FKeyState* KeyState = KeyStateMap.Find(KeyToConsume))
							{
								if (KeyState->bDown || KeyState->bDownPrevious || KeyState->EventCounts[IE_Pressed].Num())
								{
									if (KeyState->bConsumed)
									{
										bHasActiveConsumedKey = true;
									}
									else
									{
										bHasActiveUnconsumedKey = true;
									}
								}
							}
						}

						// We can't just skip an Action if we don't find any unconsumed Keys associated with it, because some actions may not have a key (eg: if they were Injected).
						// Therefore, only skip this action if both:
						//  1. It is associated with one or more Key that is or was pressed but has already been consumed -- this indicates that a conflict with a higher-in-the-stack component HAS occurred;
						//  2. It is NOT associated with any Key that is or was pressed but has NOT already consumed -- as, despite any other conflicts that may have occurred, this would clearly show a non-conflicting request for this action has also occurred.
						if (bHasActiveConsumedKey && !bHasActiveUnconsumedKey)
						{
							if (UE::Input::bEnableListenerConsumption)
							{
								ConsumedInputActions.Add(Binding->GetAction());
							}
							else
							{
								continue;
							}
						}
					}
				}

				const ETriggerEvent BoundTriggerEvent = Binding->GetTriggerEvent();
				const bool bIsSameTickFullPulse = ActionData->TriggerEventInternal == ETriggerEventInternal::StartedTriggeredAndCompleted;
				// Raise appropriate delegate to report on event state
				if (ActionData->TriggerEvent == BoundTriggerEvent ||
					// Triggering in a single tick should also fire the started event...
					(BoundTriggerEvent == ETriggerEvent::Started && (ActionData->TriggerEventInternal == ETriggerEventInternal::StartedAndTriggered || bIsSameTickFullPulse)) ||
					// ...and if the key that drove it already released again this same tick, the completed event too.
					(BoundTriggerEvent == ETriggerEvent::Completed && bIsSameTickFullPulse))
				{
					// Record intent to trigger started as well as triggered
					// EmplaceAt 0 for the "Started" event it is always guaranteed to fire before Triggered
					if (BoundTriggerEvent == ETriggerEvent::Started)
					{
						TriggeredDelegates.EmplaceAt(0, Binding->Clone());
					}
					// A synthesized Completed must fire after Triggered, whose natural match may still be
					// pending later in this same pass (see DeferredCompletedDelegates above).
					else if (BoundTriggerEvent == ETriggerEvent::Completed && bIsSameTickFullPulse)
					{
						DeferredCompletedDelegates.Emplace(Binding->Clone());
					}
					else
					{
						TriggeredDelegates.Emplace(Binding->Clone());
					}

					// Keep track of the triggered actions this tick so that we can quickly look them up later when determining chorded action state
					if (BoundTriggerEvent == ETriggerEvent::Triggered)
					{
						TriggeredActionsThisTick.Add(ActionData->GetSourceAction());
					}
				}

				// If this delegate is bound to an action that has an event and is flagged to consume legacy keys, then mark it as such.
				if (ConsumptionData)
				{
					if (static_cast<uint8>(ConsumptionData->EventsToCauseConsumption & ActionData->TriggerEvent) != 0)
					{
						// Consume all keys that are mapped to this input action with the proper trigger values
						for (const FKey& KeyToConsume : ConsumptionData->KeysToConsume)
						{
							if (FKeyState* KeyState = KeyStateMap.Find(KeyToConsume))
							{
								KeysToConsumeBeforeLegacy.AddUnique(KeyToConsume);
							}
						}
					}
				}
			}
		}

		// Append any same-tick-pulse Completed delegates now that Triggered's natural match (if any) has
		// already been queued above, guaranteeing Started, Triggered, Completed fire in that order.
		for (TUniquePtr<FEnhancedInputActionEventBinding>& DeferredDelegate : DeferredCompletedDelegates)
		{
			TriggeredDelegates.Emplace(MoveTemp(DeferredDelegate));
		}
		DeferredCompletedDelegates.Reset();

		// Action all delegates that triggered this tick, in the order in which they triggered.
		for (TUniquePtr<FEnhancedInputActionEventBinding>& Delegate : TriggeredDelegates)
		{
			TObjectPtr<const UInputAction> DelegateAction = Delegate->GetAction();
			bool bCanTrigger = true;

			// Skip input actions which have been marked for consumption by a higher priority UEnhancedInputComponent
			if (UE::Input::bEnableListenerConsumption && ConsumedInputActions.Contains(DelegateAction))
			{
				UE_LOGF(LogEnhancedInput, Verbose, "Input action '%ls' was consumed by a higher priority input component listener. It will no longer fire", *DelegateAction->GetName());
				continue;
			}

			if (UE::Input::ShouldOnlyTriggerLastActionInChord)
			{
				// If this delegate is referenced by a UInputTriggerChordAction::ChordAction
				// then we only want to trigger it the referencing action is not triggered
				for (const UEnhancedPlayerInput::FDependentChordTracker& DepAction : DependentChordActions)
				{
					// Blocker-synthesized dependencies are recorded only so FinalizeMappingOrder can place the
					// blocked mapping after its chord action's mapping. Their {Source, Dependant} direction is
					// inverted relative to authored chords, so feeding them into this suppression would
					// spuriously cancel the chord action whenever the blocked action also triggered this tick.
					if (DepAction.bIsFromChordBlocker)
					{
						continue;
					}

					if (DepAction.DependantAction && DepAction.DependantAction == DelegateAction)
					{
						bCanTrigger &= !TriggeredActionsThisTick.Contains(DepAction.SourceAction);
						if(!bCanTrigger)
						{
							UE_LOGF(LogEnhancedInput, Verbose, "'%ls' action was cancelled, its dependant on '%ls'", *DelegateAction->GetName(), *DepAction.SourceAction->GetName());
						}
					}
				}
			}

			if (bCanTrigger)
			{
				// Search for the action instance data a second time as a previous delegate call may have deleted it.
				if (FInputActionInstance* ActionData = const_cast<FInputActionInstance*>(FindActionInstanceData(DelegateAction)))
				{
					// For events that have started and triggered on the same frame, the event will always be 
					// "Triggered", because that is the latest input state that has been evaluated. While this is the 
					// correct state, it can be annoying to end users trying to bind the same function to multiple
					// events and then determine which state they are in, because it will skip the "Started" flag.
					// By "artificially" setting the trigger event on the action data here we will "force" the
					// event to match up to that of the delegate that we are firing.
					FInputActionValue ExecutedValue = ActionData->GetValue();
					if (ActionData->TriggerEventInternal == ETriggerEventInternal::StartedAndTriggered ||
						ActionData->TriggerEventInternal == ETriggerEventInternal::StartedTriggeredAndCompleted)
					{
						const ETriggerEvent OriginalEvent = ActionData->TriggerEvent;
						const FInputActionValue OriginalValue = ActionData->Value;
						ActionData->TriggerEvent = Delegate->GetTriggerEvent();

						// The Completed synthesized for a same-tick full pulse describes the key having come back
						// up, so it reports the released value. The pressed value is kept on the instance for the
						// Started and Triggered delegates of the same pulse, which fire before this one.
						const bool bOverrideValue = ActionData->TriggerEventInternal == ETriggerEventInternal::StartedTriggeredAndCompleted && ActionData->TriggerEvent == ETriggerEvent::Completed;
						if (bOverrideValue)
						{
							ActionData->Value = FInputActionValue(OriginalValue.GetValueType(), FVector::ZeroVector);
						}
						ExecutedValue = ActionData->GetValue();

						Delegate->Execute(*ActionData);

						// The listener and the hook can rebuild control mappings immediately, which moves, resets or
						// destroys the instance. Look it up again after each of them.
						if (const FInputActionInstance* ExecutedData = FindActionInstanceData(DelegateAction))
						{
							OnActionEventDelegateExecuted(InputComponent, *Delegate, *ExecutedData);
						}

						// Undo the override only on an instance that still has it. A recreated instance does not.
						ActionData = const_cast<FInputActionInstance*>(FindActionInstanceData(DelegateAction));
						if (ActionData && ActionData->TriggerEvent == Delegate->GetTriggerEvent())
						{
							ActionData->TriggerEvent = OriginalEvent;
							// A rebuild that unmapped the action has reset its value. Keep that reset.
							if (bOverrideValue && !ActionsThatHaveBeenRemovedFromMappings.Contains(DelegateAction))
							{
								ActionData->Value = OriginalValue;
							}
						}
					}
					else
					{
						Delegate->Execute(*ActionData);

						if (const FInputActionInstance* ExecutedData = FindActionInstanceData(DelegateAction))
						{
							OnActionEventDelegateExecuted(InputComponent, *Delegate, *ExecutedData);
						}
					}

#if UE_PLAYER_INPUT_INCLUDE_DEBUG
					if (IsInGameThread() && !UE::Input::IsOffGameThreadInputEvaluationAllowed())
					{
						UE::Input::FPlayerInputDebugging::BroadcastPlayerInputDelegateExecuted(
							this,
							{
								.InputComponent = InputComponent,
								.ListeningObject = Delegate->GetUObject(),
								.ActionName = GetPathNameSafe(DelegateAction),
								.InputValue = ExecutedValue.Get<FVector>(),
							});
					}
#endif
				}

				// Keep track of any delegates which want to consume input away from other lower priority listeners
				// bound to this same input action.
				if (UE::Input::bEnableListenerConsumption && Delegate->ShouldConsume())
				{
					ConsumedInputActions.Add(DelegateAction);
				}
			}
		}
		TriggeredDelegates.Reset();
		TriggeredActionsThisTick.Reset();

		// Update action value bindings
		for (const FEnhancedInputActionValueBinding& Binding : IC->GetAllActionValueBindings())
		{
			if (const UInputAction* Action = Binding.GetAction())
			{
				// PERF: Lots of map lookups! Group EnhancedActionBindings by Action?
				if (const FInputActionInstance* ActionData = FindActionInstanceData(Action))
				{
					Binding.CurrentValue = ActionData->GetValue();
				}
				// If there is no action instance data related to this action, then reset the binding's value to zero
				// to ensure that it gets its Completed state sent to any listeners
				else
				{
					Binding.CurrentValue = FInputActionValue(Action->ValueType, FVector::ZeroVector);
				}
			}
		}


#if DEV_ONLY_KEY_BINDINGS_AVAILABLE
		// DebugKeyBindings are intended to be used to enable/toggle debug functionality only and have reduced functionality compared to old style key bindings. Limitations/differences include:
		// No support for the 'Any Key' concept. Explicit key binds only.
		// They will always fire, and cannot mask each other or action bindings (i.e. no bConsumeInput option)
		// Chords are supported, but there is no chord masking protection. Exact chord combinations must be met. So a binding of Ctrl + A will not fire if Ctrl + Alt + A is pressed.
		static thread_local TArray<TUniquePtr<FInputDebugKeyBinding>> TriggeredDebugDelegates;
		for (const TUniquePtr<FInputDebugKeyBinding>& KeyBinding : IC->GetDebugKeyBindings())
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(EnhPIS_DebugKeys);

			ensureMsgf(KeyBinding->Chord.Key != EKeys::AnyKey, TEXT("Debug key bindings don't support 'any key'!"));

			// We match modifier key state here to explicitly block unmodified debug actions whilst modifier keys are held down, rather than allow e.g. E through on Alt + E.
			// This acts as a simplified version of chord masking.
			if (KeyBinding->Chord.bAlt == bAlt &&
				KeyBinding->Chord.bCtrl == bCtrl &&
				KeyBinding->Chord.bShift == bShift &&
				KeyBinding->Chord.bCmd == bCmd)
			{
				// TODO: Support full chord masking? Not worth the extra effort for debug keys?
				if (!bGamePaused || KeyBinding->bExecuteWhenPaused)
				{
					FKeyState* KeyState = KeyStateMap.Find(KeyBinding->Chord.Key);
					// We always want to update any analog debug events, like Gamepad axis 
					if ((KeyState && KeyState->EventCounts[KeyBinding->KeyEvent].Num() > 0) || KeyBinding->Chord.Key.IsAnalog())
					{
						// Record intent to trigger
						TriggeredDebugDelegates.Add(KeyBinding->Clone());
					}
				}
			}
		}

		// Action all debug delegates that triggered this tick, in the order in which they triggered.
		for (TUniquePtr<FInputDebugKeyBinding>& Delegate : TriggeredDebugDelegates)
		{
			const FKeyState* KeyState = GetKeyState(Delegate->Chord.Key);
			
			FInputActionValue ActionValue(KeyState ? KeyState->RawValue : FVector::ZeroVector);
			
			Delegate->Execute(ActionValue);
		}
		TriggeredDebugDelegates.Reset();
#endif

		bBlocksInput = IC->bBlockInput;
	}

	// Actions that specifically opt into consuming legacy keys need to do so before we process legacy bindings on this component
	for (int32 KeyIndex = 0; KeyIndex < KeysToConsumeBeforeLegacy.Num(); ++KeyIndex)
	{
		if (FKeyState* KeyState = KeyStateMap.Find(KeysToConsumeBeforeLegacy[KeyIndex]))
		{
			KeyState->bConsumed = true;
		}
	}
	
	const bool bLegacyBlocksInput = Super::EvaluateInputComponentDelegates(InputComponent, KeysWithEvents, DeltaTime, bGamePaused);

	if (bCheckConsumedKeys && !bBlocksInput)
	{
		// Remaining keys to be consumed before we proceed down the stack
		for (int32 KeyIndex = 0; KeyIndex < KeysToConsume.Num(); ++KeyIndex)
		{
			if (FKeyState* KeyState = KeyStateMap.Find(KeysToConsume[KeyIndex]))
			{
				KeyState->bConsumed = true;
			}
		}
	}

	KeysToConsume.Reset();
	KeysToConsumeBeforeLegacy.Reset();

	return bBlocksInput || bLegacyBlocksInput;
}

void UEnhancedPlayerInput::EvaluateBlockedInputComponent(UInputComponent* InputComponent)
{
	Super::EvaluateBlockedInputComponent(InputComponent);

	if (UEnhancedInputComponent* IC = Cast<UEnhancedInputComponent>(InputComponent))
	{
		for (const FEnhancedInputActionValueBinding& Binding : IC->GetAllActionValueBindings())
		{
			Binding.CurrentValue.Reset();
		}
	}
}

void UEnhancedPlayerInput::FlushPressedKeys()
{
	// Before flushing, mark any mappings with currently-held keys as ignored until
	// the key is physically released and re-pressed. Without this, the flush resets bDown=false
	// and when auto-reconcile (bAutoReconcilePressedEventsOnFirstRepeat) later restores the key
	// via IE_Repeat, triggers like Pressed see a fresh actuation edge and re-fire.
	if (UE::Input::bIgnoreHeldDigitalActionKeysOnFlush)
	{
		for (FEnhancedActionKeyMapping& Mapping : EnhancedActionMappings)
		{
			// We only want to do this for digital keys which are mapped to boolean input actions
			// because analog keys will not have a IE_Pressed/IE_Released, it will just report the next
			// analog event value, and we dont want to ignore that. If we did ignore it, then it would make players
			// "reset" their analog values back to zero, which is not desirable
			if (Mapping.Action && 
				Mapping.Key.IsDigital())
			{
				const FKeyState* KeyState = GetKeyState(Mapping.Key);
				if (KeyState && (KeyState->bDown || KeyState->RawValue.SizeSquared() > 0))
				{
					// Don't mark as ignored if a release event is already queued for this tick.
					// This covers fast taps (mobile touch button injections, scripted Press+Release
					// pairs) where the key transiently appears held but the release is in flight.
					// EventCounts holds events already swapped in by ProcessInputStack this tick;
					// EventAccumulator holds events not yet swapped. Checking both keeps the fix
					// correct regardless of whether the flush runs before or after the input swap.
					const bool bReleaseQueuedThisTick =
						!KeyState->EventCounts[IE_Released].IsEmpty() ||
						!KeyState->EventAccumulator[IE_Released].IsEmpty();

					if (bReleaseQueuedThisTick)
					{
						continue;
					}

					AddIgnoredKey(Mapping.Key, Mapping.Action);
					UE_LOGF(LogEnhancedInput, Verbose, "Key %ls mapped to Input Action %ls will be ignored until released", *Mapping.Key.ToString(), *GetNameSafe(Mapping.Action));

					// Reset the action instance value back to zero when the key is flushed. 
					// Without this, the "Completed" events will fire, but the value wouldn't be
					// zero'd out. Code which binds to multiple events (commonly for analog sticks) 
					// like started, triggered, and then completed would not really be able to 
					// know that the value should be reset just by the value, which is desirable.
					if (UE::Input::bResetActionValuesForIgnoredKeysOnFlush)
					{
						if (FInputActionInstance* ActionData = ActionInstanceData.Find(Mapping.Action))
						{
							ActionData->Value.Reset();
						}
					}
				}
			}
		}
	}

#if ALLOW_CONSOLE
	// The events taken in since the last evaluation are still waiting to be applied when the flush runs. While
	// gameplay input is blocked (the developer console is open), no later event replaces them, and an analog
	// value or a press applied after the flush would stay active until the block ends. Drop them.
	// Before the base flush, so the releases it synthesizes for held keys are kept.
	if (FGenericPlatformInputPump::Get().IsGameplayInputBlocked())
	{
		for (TPair<FKey, FKeyState>& KeyStatePair : GetKeyStateMap())
		{
			FKeyState& KeyState = KeyStatePair.Value;
			KeyState.RawValueAccumulator = FVector::ZeroVector;
			KeyState.ResetSampleCount();
			for (TArray<uint32>& Events : KeyState.EventAccumulator)
			{
				Events.Reset();
			}
		}

		// A dropped release would otherwise leave the AnyKey mapping tied to a key that is no longer down.
		CurrentlyInUseAnyKeySubstitute = NAME_None;
	}
#endif // ALLOW_CONSOLE

	{
		TGuardValue<bool> FlushGuard(bInFlushPressedKeys, true);
		Super::FlushPressedKeys();
	}

	bIsFlushingInputThisFrame = true;
}

FInputActionValue UEnhancedPlayerInput::GetActionValue(TObjectPtr<const UInputAction> ForAction) const
{
	if (!ForAction)
	{
		UE_LOGF(LogEnhancedInput, Error, "[%hs] Attempting to get the value of an invalid Input action!", __func__);
		return FInputActionValue();
	}

	const FInputActionInstance* ActionData = FindActionInstanceData(ForAction);
	return ActionData ? ActionData->GetValue() : FInputActionValue(ForAction->ValueType, FInputActionValue::Axis3D::ZeroVector);
}

void UEnhancedPlayerInput::FActionInputSources::Add(FInputActionSource Source, uint64 EventOrder)
{
	if (!Source.DeviceId.IsValid() && Source.PointerType == EInputActionPointerType::None)
	{
		return;
	}

	const int32 Index = Entries.AddUnique(Source);
	if (Source.DeviceId.IsValid() && EventOrder > LastEventOrder)
	{
		LastEventOrder = EventOrder;
		Entries.Swap(0, Index);
	}
}

void UEnhancedPlayerInput::GatherMappingSources(const FKey& Key, FActionInputSources& Sources) const
{
	EInputActionPointerType PointerType = EInputActionPointerType::None;
	if (Key.IsTouch())
	{
		PointerType = EInputActionPointerType::Touch;
	}
	else if (Key.IsMouseButton())
	{
		PointerType = EInputActionPointerType::Mouse;
	}

	auto GatherKey = [this, &Sources, PointerType](const FKey& SourceKey)
	{
		if (const FKeyInputSources* KeySources = InputSourcesByKey.Find(SourceKey))
		{
			const TConstArrayView<FKeyInputSource> Devices = KeySources->Devices;
			for (const FKeyInputSource& Source : KeySources->bLastSourceReleased ? Devices.Right(1) : Devices)
			{
				Sources.Add({ Source.DeviceId, Source.bIsTouchEvent ? EInputActionPointerType::Touch : PointerType }, Source.EventOrder);
			}
		}
		else
		{
			Sources.Add({ INPUTDEVICEID_NONE, PointerType }, 0);
		}
	};

	// PlayerInput synthesizes paired axes from their components. An unchanged
	// component can still contribute when only the other axis was sampled.
	const EKeys::FPairedKeyDetails* Pair = Key.IsAxis2D() ? EKeys::GetPairedKeyDetails(Key) : nullptr;
	if (Pair)
	{
		const FKeyState* State = GetKeyState(Key);
		if (State)
		{
			const bool bReleased = State->RawValue.IsZero();
			auto GatherAxis = [this, &GatherKey, bReleased](const FKey& Axis, double Value)
			{
				// On return to center, an explicit Released trigger still needs its device.
				const FKeyState* AxisState = bReleased ? GetKeyState(Axis) : nullptr;
				if (Value != 0.0 || (AxisState && AxisState->bActuatedPrevious))
				{
					GatherKey(Axis);
				}
			};
			GatherAxis(Pair->XKeyDetails->GetKey(), State->RawValue.X);
			GatherAxis(Pair->YKeyDetails->GetKey(), State->RawValue.Y);
			return;
		}
	}
	GatherKey(Key);
}

TConstArrayView<FInputActionSource> UEnhancedPlayerInput::GetActiveInputSourcesForAction(const UInputAction* Action) const
{
	if (Action)
	{
		if (const FActionInputSources* Sources = ActionInputSourcesThisTick.Find(FObjectKey(Action)))
		{
			return Sources->Entries;
		}
	}
	return {};
}

int32 UEnhancedPlayerInput::AddMapping(const FEnhancedActionKeyMapping& Mapping)
{
	// Keep track of what keys are bound in Enhanced Input so that we can query it with IsKeyHandledByAction if desired.
	++EnhancedKeyBinds.FindOrAdd(Mapping.Key);

	// Flag the key mappings as having changed and requiring a rebuild
	bKeyMapsBuilt = false;

	// Before adding a new mapping, look for a FEnhancedActionKeyMapping that is the same as this newly requested mapping.
	// We use the ".Equals" function here to compare instead of the raw FEnhancedActionKeyMapping::operator==()
	// because we want to compare the triggers/modifiers by their object types, not their exact values.
	// The exact values will never be the same because they are instanced.
	for (int32 Index = 0; Index < EnhancedActionMappings.Num(); ++Index)
	{
		const FEnhancedActionKeyMapping& ExistingMapping = EnhancedActionMappings[Index];
		if (ExistingMapping.Equals(Mapping))
		{
			return Index;
		}
	}
	
	return EnhancedActionMappings.Add(Mapping);
}

void UEnhancedPlayerInput::ClearAllMappings()
{
	EnhancedActionMappings.Reset();
	EnhancedKeyBinds.Reset();
	// Intentionally do NOT reset KeysWithIgnoredMappings — the ignored state of a key reflects
	// whether the player has released-and-re-pressed since the last flush. It is decoupled from
	// the mapping array and must survive rebuilds; otherwise rebuilding mid-press would forget
	// the ignored state and let suppressed events leak through.

	bKeyMapsBuilt = false;
}

template<typename T>
void UEnhancedPlayerInput::GatherActionEventDataForActionMap(const T& ActionMap, TMap<TObjectPtr<const UInputAction>, FInputActionInstance>& FoundActionEventData) const
{
	for (const typename T::ElementType& Pair : ActionMap)
	{
		TObjectPtr<const UInputAction> Action = Pair.Key;
		if (FInputActionInstance* ActionData = ActionInstanceData.Find(Action))
		{
			FoundActionEventData.Add(Action, *ActionData);
		}
	}
}

void UEnhancedPlayerInput::ConditionalBuildKeyMappings_Internal() const
{
	Super::ConditionalBuildKeyMappings_Internal();

	// Remove any ActionEventData without a corresponding entry in EnhancedActionMappings or the injection maps
	for (auto Itr = ActionInstanceData.CreateIterator(); Itr; ++Itr)
	{
		TObjectPtr<const UInputAction> Action = Itr.Key();

		auto HasActionMapping = [&Action](const FEnhancedActionKeyMapping& Mapping) { return Mapping.Action == Action; };

		if (!LastInjectedActions.Contains(Action) &&
			!InputsInjectedThisTick.Contains(Action) &&		// This will be empty for most calls, but could potentially contain data.
			//EngineDefinedActionMappings.ContainsByPredicate(HasActionMapping) && // TODO: EngineDefinedActionMappings are non-rebindable action/key pairings but we have our own systems to handle this...
			!EnhancedActionMappings.ContainsByPredicate(HasActionMapping) && 
			!ActionsThatHaveBeenRemovedFromMappings.Contains(Action))
		{
			Itr.RemoveCurrent();
		}
	}

	bKeyMapsBuilt = true;
}

FInputActionValue UEnhancedPlayerInput::ApplyModifiers(const TArray<UInputModifier*>& Modifiers, FInputActionValue RawValue, float DeltaTime) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE_CONDITIONAL(EnhPIS_Modifiers, UE::Input::bTraceDetailedEvaluation);

	FInputActionValue ModifiedValue = RawValue;
	for (UInputModifier* Modifier : Modifiers)
	{
		if (Modifier)
		{
			// Enforce that type is kept to RawValue type between modifiers.
			ModifiedValue = FInputActionValue(RawValue.GetValueType(), Modifier->ModifyRaw(this, ModifiedValue, DeltaTime).Get<FInputActionValue::Axis3D>());
		}
	}
	return ModifiedValue;
}

bool UEnhancedPlayerInput::IsKeyHandledByAction(FKey Key) const
{
	// Determines if the key event is handled or not.
	return EnhancedKeyBinds.Contains(Key) || Super::IsKeyHandledByAction(Key);
}

void UEnhancedPlayerInput::NotifyInputActionsUnmapped(const TSet<const UInputAction*>& RemovedInputActions)
{
	if (UE::Input::ReconcileRemovedMappingDelegates)
	{
		// Instead of totally removing the action instance data so that it stops being processed,
		// we should instead set the value to zero. This will make it so that upon the next evaluation 
		// of this action instance data, the "Canceled" event will be fired instead there being
		// no notification at all. We will queue these action instances for removal from the 
		// instance data after they have been re-evaluated
		for (const UInputAction* Action : RemovedInputActions)
		{
			if (FInputActionInstance* ActionData = ActionInstanceData.Find(Action))
			{
				ActionData->Value.Reset();
			}
		}

		ActionsThatHaveBeenRemovedFromMappings = RemovedInputActions;
	}
	// ... this is the legacy behavior of just removing the data from the instance data cache
	else
	{
		for (const UInputAction* Action : RemovedInputActions)
		{			
			ActionInstanceData.Remove(Action);
		}
		
		UE_LOGF(LogEnhancedInput, VeryVerbose, "[%hs] EnhancedInput.ReconcileRemovedMappingDelegates is false! Using the legacy behavior to remove action instance data. Canceled events will not be fired.", __func__);
	}
}

FInputActionInstance& UEnhancedPlayerInput::FindOrAddActionEventData(TObjectPtr<const UInputAction> Action) const
{
	FInputActionInstance* Instance = ActionInstanceData.Find(Action);
	if (!Instance)
	{
		Instance = &ActionInstanceData.Emplace(Action, FInputActionInstance(Action));
	}
	return *Instance;
}

void UEnhancedPlayerInput::InitializeMappingActionModifiers(const FEnhancedActionKeyMapping& Mapping)
{
	if (Mapping.Action)
	{
		// Perform a modifier calculation pass on default data to initialize values correctly.
		FInputActionInstance& EventData = FindOrAddActionEventData(Mapping.Action);
		EventData.Value = ApplyModifiers(Mapping.Modifiers, EventData.Value, 0.f);	// Uses EventData.Value to provide the correct EInputActionValueType
	}
}


