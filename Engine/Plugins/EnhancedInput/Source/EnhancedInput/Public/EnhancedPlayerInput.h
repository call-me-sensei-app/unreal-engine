// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "GameFramework/PlayerInput.h"
#include "InputAction.h"
#include "UObject/ObjectKey.h"
#include "UObject/ScriptInterface.h"
#include "UObject/WeakInterfacePtr.h"
#include "GameplayTagContainer.h"
#include "Misc/Optional.h"
#include "NativeGameplayTags.h"

#include <atomic>

#include "EnhancedPlayerInput.generated.h"

#define UE_API ENHANCEDINPUT_API

class UInputModifier;
class UInputTrigger;
enum class ETriggerEvent : uint8;
enum class ETriggerState : uint8;
struct FEnhancedActionKeyMapping;
struct FEnhancedInputActionEventBinding;
class UEnhancedInputUserSettings;
class IEnhancedInputSubsystemInterface;
class IEnhancedPlayerInputAsyncMirror;

/** Pointer type for routing an action event, independent of the physical device ID. */
enum class EInputActionPointerType : uint8
{
	None,  // Non-pointer input, such as keyboard or gamepad
	Mouse,
	Touch,
};

/** A device and pointer type contributing to an action event. */
struct FInputActionSource
{
	FInputDeviceId DeviceId = INPUTDEVICEID_NONE;
	EInputActionPointerType PointerType = EInputActionPointerType::None;

	bool operator==(const FInputActionSource&) const = default;
};

// Internal representation containing event variants
enum class ETriggerEventInternal : uint8;
enum class EKeyEvent : uint8;
class UInputMappingContext;

namespace UE::EnhancedInput
{
	/**
	 * The default input mode of Enhanced Input. Every Input Mapping Context will it's default filtering query set to
	 * check for this exact tag. 
	 */
	ENHANCEDINPUT_API UE_DECLARE_GAMEPLAY_TAG_EXTERN(InputMode_Default);
};

UENUM()
enum class EInputMappingRebuildType : uint8
{
	// No rebuild required.
	None,
	// Standard mapping rebuild. Retains existing triggers and modifiers for actions that were previously mapped.
	Rebuild,
	// If you have made changes to the triggers/modifiers associated with a UInputAction that was previously mapped a flush is required to reset the tracked data for that action.
	RebuildWithFlush,
};

// ContinuouslyInjectedInputs Map is not managed.
// Continuous input injections seem to be getting garbage collected and
// crashing in UObject::ProcessEvent when calling ModifyRaw.
// Band-aid fix: Making these managed references. Also check modifications to
// IEnhancedInputSubsystemInterface::Start/StopContinuousInputInjectionForAction.
USTRUCT()
struct FInjectedInput
{
	GENERATED_BODY()

	FInputActionValue RawValue;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UInputTrigger>> Triggers;
	UPROPERTY(Transient)
	TArray<TObjectPtr<UInputModifier>> Modifiers;
};

USTRUCT()
struct FKeyConsumptionOptions
{
	GENERATED_BODY()
	
	/** Keys that should be consumed if the trigger state is reached */
	TArray<FKey> KeysToConsume;
		
	/** A bitmask of trigger events that when reached, should cause the key to be marked as consumed. */
	ETriggerEvent EventsToCauseConsumption = ETriggerEvent::None;
};

USTRUCT()
struct FInjectedInputArray
{
	GENERATED_BODY()

	UPROPERTY(Transient)
	TArray<FInjectedInput> Injected;
};

USTRUCT()
struct FAppliedInputContextData
{
	GENERATED_BODY()

	UPROPERTY()
	int32 Priority = 0;

	/**
	 * Used when RegistrationTrackingMode is set to CountRegistrations
	 * This is how many times the IMC has been added minus how many times it has been removed. The IMC is unregistered when this hits 0.
	 */
	UPROPERTY()
	int32 RegistrationCount = 0;
};

/**
* UEnhancedPlayerInput : UPlayerInput extensions for enhanced player input system
*/
UCLASS(MinimalAPI, config = Input, transient)
class UEnhancedPlayerInput : public UPlayerInput
{
	friend class IEnhancedInputSubsystemInterface;
	friend class UEnhancedInputLibrary;
	friend struct FInputTestHelper;
	friend class IEnhancedPlayerInputAsyncMirror;

	GENERATED_BODY()

public:

	/** Used to keep track of Input Actions that have UInputTriggerChordAction triggers on them. */
	struct FDependentChordTracker
	{
		/** The Input Action that has the UInputTriggerChordAction on it (the chorded action). */
		TObjectPtr<const UInputAction> SourceAction;

		/** The action that is referenced by the SourceAction's Chord trigger (the chording action). */
		TObjectPtr<const UInputAction> DependantAction;

		/**
		 * True when this dependency was synthesized from an injected UInputTriggerChordBlocker rather than
		 * an authored chord trigger. Blocker dependencies exist so FinalizeMappingOrder's topological sort
		 * evaluates the chord action's mapping before the blocked mapping (the blocker reads the chord
		 * action's up-to-date TriggerStateTracker). Their {Source, Dependant} direction is inverted relative
		 * to authored chords, so they must be excluded from the post-tick "only trigger last action in chord"
		 * delegate suppression -- otherwise the chord action's delegate would be cancelled whenever the
		 * blocked action also triggered this tick.
		 */
		bool bIsFromChordBlocker = false;
	};

	UE_API UEnhancedPlayerInput();

	//~ Begin UPlayerInput interface
	UE_API virtual void FlushPressedKeys() override;
	UE_API virtual void ProcessInputStack(const TArray<UInputComponent*>& InputComponentStack, const float DeltaTime, const bool bGamePaused) override;
	//~ End UPlayerInput interface

	/**
	 * Reorder the given UnorderedMappings such that chording mappings > chorded mappings > everything else,
	 * so that mappings within a single Input Mapping Context are evaluated in the correct order to support chording.
	 * Populates OutDependentChordActions for use during post-tick chord-suppression of chording-action delegates.
	 *
	 * Called once per Input Mapping Context during RebuildControlMappings. Override to customize per-IMC mapping order.
	 *
	 * Note: This handles ordering WITHIN a single IMC. Cross-IMC chord ordering is handled by FinalizeMappingOrder
	 * once all IMCs have been processed.
	 */
	UE_API virtual TArray<FEnhancedActionKeyMapping> ReorderMappings(
		const TArray<FEnhancedActionKeyMapping>& UnorderedMappings,
		TArray<FDependentChordTracker>& OUT OutDependentChordActions);

	/**
	 * Called once after all Input Mapping Contexts have been processed and chord blockers injected.
	 * Override to apply final cross-IMC ordering of EnhancedActionMappings.
	 *
	 * Default implementation topologically sorts EnhancedActionMappings using the chord-dependency graph
	 * in DependentChordActions so that every mapping whose action is read by a UInputTriggerChordAction is
	 * evaluated before every mapping whose chord trigger reads it. This handles both cross-IMC chords (chord
	 * trigger and its referenced action in different IMCs) and transitive chains (action C chords on action
	 * B which chords on action A) in a single pass. Mappings not involved in any chord relationship sort to
	 * the back; StableSort preserves IMC priority order where the chord constraint doesn't override it.
	 */
	UE_API virtual void FinalizeMappingOrder();

	/**
	* Returns the action instance data for the given input action if there is any. Returns nullptr if the action is not available.
	*/
	const FInputActionInstance* FindActionInstanceData(TObjectPtr<const UInputAction> ForAction) const { return ActionInstanceData.Find(ForAction); }

	/** Retrieve the current value of an action for this player.
	* Note: If the action is not currently triggering this will return a zero value of the appropriate value type, ignoring any ongoing inputs.
	*/
	UE_API FInputActionValue GetActionValue(TObjectPtr<const UInputAction> ForAction) const;

	// Input simulation via injection. Runs modifiers and triggers delegates as if the input had come through the underlying input system as FKeys. Applies action modifiers and triggers on top.
	UE_API void InjectInputForAction(TObjectPtr<const UInputAction> Action, FInputActionValue RawValue, const TArray<UInputModifier*>& Modifiers = {}, const TArray<UInputTrigger*>& Triggers = {});

	/**
	 * Records the subsystem that owns this player input as a stable subobject (world / editor / test
	 * subsystems), so ProcessInputStack can re-assert that subsystem's continuous/forced input at consume
	 * time. The player-controller-owned player input resolves its local player subsystem directly instead,
	 * so callers there do not need to register — see GetOwningInputSubsystem.
	 */
	UE_API void SetOwningInputSubsystem(TScriptInterface<IEnhancedInputSubsystemInterface> InOwningInputSubsystem);

	UE_API virtual bool InputKey(const FInputKeyEventArgs& Params) override;

	/** Returns the Time Dilation value that is currently effecting this input. */
	UE_API float GetEffectiveTimeDilation() const;

	/**
	 * Snapshots the effective time dilation from the game thread for off-game-thread async mirror evaluation.
	 * Safe to call from the game thread while an async lane evaluates this mirror on another thread.
	 */
	UE_API void SetCachedAsyncTimeDilation(float InTimeDilation);

	/**
	 * Snapshots the world real-time clock from the game thread for off-game-thread async mirror evaluation.
	 * Safe to call from the game thread while an async lane evaluates this mirror on another thread.
	 */
	UE_API void SetCachedAsyncRealTimeSeconds(float InRealTimeSeconds);

	/**
	 * Returns a const ref to the current input mode. 
	 */
	UE_API const FGameplayTagContainer& GetCurrentInputMode() const;

	/**
	 * @return The name which should be used to save the input settings to.
	 * By default, this will return InputSettingsSaveSlotName from the developer settings.
	 */
	UE_API virtual FString GetUserSettingsSaveFileName() const;

	/**
	 * Returns a const array view of the current enhanced input action mappings.
	 * 
	 * Note: Do NOT hold onto any references to these mappings or their input triggers/modifiers, as they will get
	 * re-instanced every time the control mappings are rebuilt. This is for read-only access to view the current mappings
	 * which may be useful for systems which want to query specific data about the current trigger states of specific mappings.
	 */
	UE_API TConstArrayView<const FEnhancedActionKeyMapping> GetEnhancedActionMappingsView() const;

	/**
	 * Returns true if ANY mapping for the given key is currently marked as ignored.
	 * Prefer the (Key, Action) overload when checking a specific mapping during evaluation.
	 */
	UE_API bool IsKeyIgnored(const FKey& Key) const;

	/**
	 * Returns true if the given key is currently marked as ignored for the specified Action. That
	 * specific mapping will be skipped in PrepareInputDelegatesForEvaluation until the key is
	 * physically released and re-pressed (which removes it from the ignored set).
	 *
	 * Ignored state is tracked per (Key, Action) rather than per key so that suppressing a newly
	 * added held mapping does not collaterally suppress an unrelated mapping that shares the key
	 * (for example, a second action bound to the same key by a different mapping context).
	 */
	UE_API bool IsKeyIgnored(const FKey& Key, const UInputAction* Action) const;

	/**
	 * Mark a specific (Key, Action) mapping as ignored. That mapping will be skipped on subsequent
	 * evaluations until either the key is released (InputKey IE_Released) or
	 * PrepareInputDelegatesForEvaluation observes the key is no longer held — both clear the entry.
	 *
	 * This is typically driven internally by FlushPressedKeys and the mapping rebuild path; exposed
	 * publicly so game code can suppress a specific mapping (for example, after a UI takeover that
	 * should not honor whatever is currently being held).
	 */
	UE_API void AddIgnoredKey(const FKey& Key, const UInputAction* Action);

	/**
	 * Remove the ignored marker for a key, clearing it for every action mapped to that key. Mappings
	 * will resume processing this key on the next evaluation. No-op if the key was not in the ignored
	 * set. Called on physical release, where every mapping of the key should resume together.
	 *
	 * @return true if the key was in the ignored set and was removed; false if it was not present.
	 */
	UE_API bool RemoveIgnoredKey(const FKey& Key);

	/**
	 * Returns true if the given key is currently held, or was pressed earlier in the current frame
	 * with no matching release yet.
	 *
	 * Unlike a raw FKeyState::bDown check, this also accounts for IE_Pressed events that are still
	 * queued in the key state's event accumulator and have not yet been swapped into bDown by the next
	 * input-processing tick. The mapping rebuild path uses this so that a key pressed in the same frame
	 * a mapping context is added is correctly recognized as "pressed" for
	 * FModifyContextOptions::bIgnoreAllPressedKeysUntilRelease.
	 */
	UE_API bool IsKeyDownOrPendingPress(const FKey& Key) const;

	/**
	 * Unique (device ID, pointer type) pairs for the most recent action event, or empty on idle ticks.
	 * Only mappings with the strongest trigger state contribute. Different pointer types
	 * can share a device ID. The most recent source with a valid device ID comes first,
	 * if available. Remaining entries are unordered. A pointer may have an unknown device ID.
	 * Completed and Canceled retain the previous active sources.
	 * Views are valid only until the next ProcessInputStack.
	 */
	UE_API TConstArrayView<FInputActionSource> GetActiveInputSourcesForAction(const UInputAction* Action) const;

protected:

	/**
	 * Sets the current input mode to be the given NewMode.
	 * 
	 * This should only be called by the Enhanced Input subsystem interface, and followed up by a call to RequestRebuildControlMappings.
	 */
	UE_API void SetCurrentInputMode(const FGameplayTagContainer& NewMode);

	/**
	 * Returns a mutable reference to the current input mode
	 *
	 * This should only be called by the Enhanced Input subsystem interface, and followed up by a call to RequestRebuildControlMappings.
	 */
	UE_API FGameplayTagContainer& GetCurrentInputMode();

	/**
	 * Rebuilds this player input's resolved action mappings from its applied mapping contexts:
	 * platform mapping-context redirects, input-mode filtering, the player's mapped keys from the
	 * given user settings, chord blockers, axis-property modifiers, and trigger/modifier state
	 * transfer from the previous build.
	 *
	 * Subsystems reach this through IEnhancedInputSubsystemInterface::RebuildControlMappings,
	 * which owns rebuild scheduling (the pending-rebuild flags and the rebuilt-this-frame
	 * notification). A standalone player input with no owning subsystem - e.g. one mirroring
	 * another player's mappings for evaluation on a different thread - calls this directly after
	 * changing its applied contexts.
	 *
	 * Game thread only, in all cases: rebuilding constructs objects (DuplicateObject) and mutates
	 * reflected containers. A player input EVALUATED on another thread must still rebuild on the
	 * game thread, synchronized against its own evaluation (see the experimental PhysicsAsyncInput
	 * listener for the reference pattern).
	 *
	 * @param UserSettings						Provides the active mappable-key profile; null applies default mappings.
	 * @param RebuildType						RebuildWithFlush resets all tracked action instance data.
	 * @param bIgnoreAllPressedKeysUntilRelease	Newly-mapped boolean actions whose key is already down don't trigger until released.
	 * @param OutAppliedContextRedirects		When set, receives the platform context redirects applied by this rebuild.
	 */
	UE_API void RebuildControlMappings(
		UEnhancedInputUserSettings* UserSettings,
		EInputMappingRebuildType RebuildType,
		bool bIgnoreAllPressedKeysUntilRelease,
		TMap<TObjectPtr<const UInputMappingContext>, TObjectPtr<const UInputMappingContext>>* OutAppliedContextRedirects = nullptr);

	/**
	 * Replaces the set of applied mapping contexts and their priorities. Assignment only - call
	 * RebuildControlMappings afterwards to resolve the new set into action mappings.
	 */
	UE_API void SetAppliedInputContextData(const TMap<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData>& NewContextData);

	/**
	 * Returns the Enhanced Input subsystem whose continuous/forced input should be re-asserted before this
	 * player input is consumed, or nullptr if there is none.
	 *
	 * When a player controller owns this player input, the local player subsystem is resolved fresh each
	 * call rather than cached: the controller (not the subsystem) owns the player input and can recreate
	 * it, so a stored back-reference could dangle. Subsystems that own the player input directly as a
	 * stable subobject register themselves via SetOwningInputSubsystem instead.
	 */
	UE_API IEnhancedInputSubsystemInterface* GetOwningInputSubsystem() const;

	UE_API virtual void EvaluateKeyMapState(const float DeltaTime, const bool bGamePaused, OUT TArray<TPair<FKey, FKeyState*>>& KeysWithEvents) override;
	UE_API virtual void EvaluateInputDelegates(const TArray<UInputComponent*>& InputComponentStack, const float DeltaTime, const bool bGamePaused, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents) override;
	UE_API virtual void PrepareInputDelegatesForEvaluation(const TArray<UInputComponent*>& InputComponentStack, const float DeltaTime, const bool bGamePaused, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents) override;
	UE_API virtual bool EvaluateInputComponentDelegates(UInputComponent* const IC, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents, const float DeltaTime, const bool bGamePaused) override;
	UE_API virtual void EvaluateBlockedInputComponent(UInputComponent* InputComponent) override;

	/**
	 * EvaluateInputComponentDelegates calls this immediately after each action event delegate
	 * executes. ActionData is the instance state that the listener observed. 
	 *
	 * Override this when a system must record what the firing pass dispatched.
	 */
	virtual void OnActionEventDelegateExecuted(UInputComponent* InputComponent, const FEnhancedInputActionEventBinding& Binding, const FInputActionInstance& ActionData) {}

	/** Which results of one action this player input shapes after the action's modifiers: its value (ProcessModifiedActionValue) and its hold times (ProcessActionElapsedTime). */
	struct FActionProcessing
	{
		bool bValue = false;
		bool bElapsedTime = false;
	};

	/**
	 * Override to shape what an action's triggers and listeners read on this player input alone, with no change to the action's asset.
	 * Like an action modifier, the processing runs after the mapping-level triggers, which see the mapping's value. The evaluation reads
	 * no action's processing while this returns false. The processing calls must not change which actions are processed.
	 */
	virtual bool HasActionProcessing() const { return false; }
	virtual FActionProcessing GetActionProcessing(const UInputAction& Action) const { return FActionProcessing(); }

	/** The action's value after its modifiers, before its action-level triggers evaluate it; the result keeps the action's value type. */
	virtual FInputActionValue ProcessModifiedActionValue(const UInputAction& Action, const FInputActionValue& Value) const { return Value; }

	/** A hold time listeners read (the elapsed processed or triggered time); the player input keeps accumulating the unprocessed time. Must not map a positive time to 0, which reads as Enhanced Input's own reset. */
	virtual float ProcessActionElapsedTime(const UInputAction& Action, float ElapsedTime) const { return ElapsedTime; }

	/** Call before an action's hold-time processing stops or changes, so its hold times continue from the unprocessed time. */
	UE_API void RestoreUnprocessedElapsedTimes(const UInputAction* Action);

	// Causes key to be consumed if it is affecting an action.
	UE_API virtual bool IsKeyHandledByAction(FKey Key) const override;
	
	/** Note: Source reference only. Use GetEnhancedActionMappings() for the actual mappings (with properly instanced triggers/modifiers) */
	const TMap<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData>& GetAppliedInputContextData() const { return AppliedInputContextData; }
	UE_DEPRECATED(5.6, "GetAppliedInputContexts() is deprecated, use GetAppliedInputContextData() instead")
	const TMap<TObjectPtr<const UInputMappingContext>, int32>& GetAppliedInputContexts() const
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return AppliedInputContexts;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** This player's version of the Action Mappings */
	const TArray<FEnhancedActionKeyMapping>& GetEnhancedActionMappings() const { return EnhancedActionMappings; }

	/**
	* Notifies that the given Input Actions are no longer mapped to any keys, and should have their state reset.
	*/
	UE_API void NotifyInputActionsUnmapped(const TSet<const UInputAction*>& RemovedInputActions);

	/** Array of data that represents what keys should be consumed if an enhanced input action is in a specific triggered state */
	UPROPERTY()
	TMap<TObjectPtr<const UInputAction>, FKeyConsumptionOptions> KeyConsumptionData;
	
	/** Tracked action values. Queryable. */
	UPROPERTY(Transient)
	mutable TMap<TObjectPtr<const UInputAction>, FInputActionInstance> ActionInstanceData;

	/** 
	* Set of consumed input actions this frame. 
	* Populated during the evaluation of input delegates and cleared at the end of the evaluation 
	*/
	UPROPERTY(Transient)
	TSet<TObjectPtr<const UInputAction>> ConsumedInputActions;
	
private:

	/** An action's hold times before ProcessActionElapsedTime, while it is processed. */
	struct FElapsedTimeShadow
	{
		float UnprocessedElapsedProcessedTime = 0.f;
		float UnprocessedElapsedTriggeredTime = 0.f;
		/** What the processor last wrote to the instance; a different value there means the player input reset the time since. */
		float ProcessedElapsedProcessedTime = 0.f;
		float ProcessedElapsedTriggeredTime = 0.f;
	};

	/** Puts the unprocessed hold times back on the instance before they accumulate, unless the player input reset them. */
	static void RestoreFromShadow(const FElapsedTimeShadow& Shadow, FInputActionInstance& ActionData);

	/** Keyed by action; FObjectKey keeps a destroyed action's entry inert until it is removed. */
	TMap<FObjectKey, FElapsedTimeShadow> ElapsedTimeShadows;

	/** Add a player specific action mapping.
	* Returns index into EnhancedActionMappings array.
	*/
	UE_API int32 AddMapping(const FEnhancedActionKeyMapping& Mapping);
	UE_API void ClearAllMappings();

	UE_API virtual void ConditionalBuildKeyMappings_Internal() const override;

	// Perform a first pass run of modifiers on an action instance
	UE_API void InitializeMappingActionModifiers(const FEnhancedActionKeyMapping& Mapping);

	/** Inserts chord blockers into lower-priority mappings sharing a key with the given chorded mappings (by index into EnhancedActionMappings). */
	UE_API void InjectChordBlockers(const TArray<int32>& ChordedMappings);

	/** Converts legacy input-settings axis config into modifiers prepended to the given mapping. */
	UE_API void ApplyAxisPropertyModifiers(FEnhancedActionKeyMapping& Mapping);

	static UE_API bool HasTriggerWith(TFunctionRef<bool(const UInputTrigger*)> TestFn, const TArray<UInputTrigger*>& Triggers);

	UE_API FInputActionValue ApplyModifiers(const TArray<UInputModifier*>& Modifiers, FInputActionValue RawValue, float DeltaTime) const;						// Pre-modified (raw) value

	/**
	 * @param bSameTickFullPulse	True if the action's driving key(s) were actuated and released within this
	 *								same tick (see ActionsWithSameTickPulseThisTick), so a None -> Triggered
	 *								transition represents a complete impulse rather than an ongoing hold.
	 */
	UE_API ETriggerEventInternal GetTriggerStateChangeEvent(ETriggerState LastTriggerState, ETriggerState NewTriggerState, bool bSameTickFullPulse = false) const;
	UE_API ETriggerEvent ConvertInternalTriggerEvent(ETriggerEventInternal Event) const;	// Collapse a detailed internal trigger event into a friendly representation

	UE_API void ProcessActionMappingEvent(
		TObjectPtr<const UInputAction> Action,
		float DeltaTime,
		bool bGamePaused,
		FInputActionValue RawValue,
		EKeyEvent KeyEvent,
		const TArray<UInputModifier*>& Modifiers,
		const TArray<UInputTrigger*>& Triggers,
		const bool bHasAlwaysTickTrigger = false,
		const FKey& ResolvedKey = EKeys::Invalid,
		const bool bKeyIsReleased = false);

	template<typename T>
	void GatherActionEventDataForActionMap(const T& ActionMap, TMap<TObjectPtr<const UInputAction>, FInputActionInstance>& FoundActionEventData) const;

	/**
	 * Currently applied key mappings
	 * Note: Source reference only. Use EnhancedActionMappings for the actual mappings (with properly instanced triggers/modifiers)
	 *
	 * These mapping contexts will only have their mappings processed if the current input mode
	 * matches the query set on them.
	*/
	UPROPERTY(Transient)
	TMap<TObjectPtr<const UInputMappingContext>, FAppliedInputContextData> AppliedInputContextData;
	UE_DEPRECATED(5.6, "AppliedInputContexts is deprecated, use AppliedInputContextData instead")
	UPROPERTY(Transient)
	TMap<TObjectPtr<const UInputMappingContext>, int32> AppliedInputContexts;

	/** This player's version of the Action Mappings */
	UPROPERTY(Transient)
	TArray<FEnhancedActionKeyMapping> EnhancedActionMappings;

protected:

	/**
	 * Returns the action's evaluation instance, creating it on first touch. Creation duplicates the
	 * action's default triggers/modifiers (UObject construction), so first-touch an action from the
	 * game thread; subclasses evaluating off the game thread use this to pre-warm actions that have
	 * no key mapping (mapped actions are created by RebuildControlMappings).
	 *
	 * Do NOT hold onto the returned reference: it points into ActionInstanceData, so a later call
	 * that creates another instance can reallocate the map's storage, and a control-mapping rebuild
	 * replaces the instances outright (same contract as GetEnhancedActionMappingsView). Use it
	 * immediately and re-look-up when needed, e.g. via FindActionInstanceData.
	 */
	UE_API FInputActionInstance& FindOrAddActionEventData(TObjectPtr<const UInputAction> Action) const;

	/**
	 * Source of truth for mappings that should currently be ignored by Enhanced Input: keyed by FKey
	 * with the set of Actions whose mapping for that key is suppressed. A mapping is skipped during
	 * evaluation only when its specific (Key, Action) pair is present, so suppressing a newly added
	 * held mapping never collaterally suppresses a sibling mapping that shares the key (e.g. a second
	 * action bound to the same key by another mapping context). Entries are cleared when the key is
	 * released or observed no longer held. Persistent across mapping rebuilds — the ignored state is
	 * independent of which mappings happen to be registered at any given moment.
	 *
	 * Actions are stored as FObjectKey (a GC-safe weak identity used only for set membership, never
	 * dereferenced). Access via IsKeyIgnored / AddIgnoredKey / RemoveIgnoredKey. Replaces the
	 * per-mapping FEnhancedActionKeyMapping::bShouldBeIgnored field, which is now deprecated.
	 */
	TMap<FKey, TSet<FObjectKey>> KeysWithIgnoredMappings;

private:
	/**
	 * The current input mode that is active on this player. If Input Mapping contexts have requirements
	 * which this container does not meet, then their mappings will not be applied.
	 */
	UPROPERTY(Transient)
	FGameplayTagContainer CurrentInputMode;

	// Number of active binds by key
	TMap<FKey, int32> EnhancedKeyBinds;

	/** Actions which had actuated events at the last call to ProcessInputStack (held/pressed/released) */
	TSet<TObjectPtr<const UInputAction>> ActionsWithEventsThisTick;

	/**
	 * Actions with at least one mapped key that was pressed AND released within a single tick.
	 * These get a second, same-tick evaluation of their action-level triggers against the true released value,
	 * so triggers that key off the release edge (Tap, Released) can resolve a full impulse
	 * without needing a later tick that will never arrive to observe it.
	 */
	TSet<TObjectPtr<const UInputAction>> ActionsWithSameTickPulseThisTick;

	/**
	 * Actions with at least one mapped key whose TRUE (pre-pulse-synthesis) RawKeyValue was non-zero this
	 * tick, i.e. a mapping that is genuinely actuated right now, independent of any other mapping's
	 * same-tick pulse. An action can be a member of both this set and ActionsWithSameTickPulseThisTick
	 * when it is bound to more than one key: if one key pulses (press+release within the tick) while
	 * another key on the same action is held throughout, the action is a genuine hold, not a release --
	 * the pulse-correction in PrepareInputDelegatesForEvaluation must not fabricate a release against it.
	 */
	TSet<TObjectPtr<const UInputAction>> ActionsGenuinelyActuatedThisTick;

	/** Actions that have been triggered this tick and have a delegate that may be fired */
	TSet<TObjectPtr<const UInputAction>> TriggeredActionsThisTick;

	/** A set of input actions that have been removed from the player's input mappings in a previous rebuild of the key mappings. */
	TSet<TObjectPtr<const UInputAction>> ActionsThatHaveBeenRemovedFromMappings;

	/**
	 * A map of Keys to the amount they were depressed this frame. This is reset with each call to ProcessInputStack
	 * and is populated within UEnhancedPlayerInput::InputKey.
	 */
	UPROPERTY(Transient)
	TMap<FKey, FVector> KeysPressedThisTick;

	struct FKeyInputSource
	{
		FInputDeviceId DeviceId;
		bool bIsTouchEvent;
		uint64 EventOrder;
	};

	struct FKeyInputSources
	{
		TArray<FKeyInputSource, TInlineAllocator<1>> Devices;
		// A release is kept at the end for release triggers. Earlier digital sources are still held.
		bool bLastSourceReleased = false;

		void Record(FKeyInputSource Sample, uint64 BatchBase, bool bAnalog, bool bRelease);
	};

	struct FActionInputSources
	{
		TArray<FInputActionSource, TInlineAllocator<2>> Entries;
		uint64 LastEventOrder = 0;

		void Add(FInputActionSource Source, uint64 EventOrder);
	};

	UE_API virtual void OnDirectInputSample(const FKey& Key, FInputDeviceId DeviceId, bool bIsRelease, bool bAccumulate) override;
	void GatherMappingSources(const FKey& Key, FActionInputSources& Sources) const;

	/** EventCount restarts at each key evaluation. Keep held inputs comparable across evaluations. */
	uint64 InputEventBase = 0;
	TMap<FKey, FKeyInputSources> InputSourcesByKey;
	TMap<FObjectKey, FActionInputSources> ActionInputSourcesThisTick;
	TMap<FObjectKey, FActionInputSources> ActionInputSourcesLastTick;

	/** Inputs injected since the last call to ProcessInputStack */
	UPROPERTY(Transient)
	TMap<TObjectPtr<const UInputAction>, FInjectedInputArray> InputsInjectedThisTick;

	/** Last frame's injected inputs */
	UPROPERTY(Transient)
	TSet<TObjectPtr<const UInputAction>> LastInjectedActions;

	/**
	 * Array of all dependant Input Action's with Chord triggers on them.
	 * Populated by UEnhancedPlayerInput::ReorderMappings during RebuildControlMappings.
	 */
	TArray<FDependentChordTracker> DependentChordActions;

	/** True only while the base flush is synthesizing releases, unlike bIsFlushingInputThisFrame. */
	bool bInFlushPressedKeys = false;

protected:

	/**
	 * Whether any non-analog key counted as actuated during the previous evaluation, for mappings to EKeys::AnyKey.
	 * Per-key previous actuation lives in FKeyState::bActuatedPrevious; both are captured in EvaluateKeyMapState
	 * before Super::ProcessInputStack leaves bDownPrevious equal to bDown (this update, not the last).
	 */
	bool bAnyKeyActuatedPrevious = false;
	
	/** 
	* If true, then FlushPressedKeys has been called and the input key state map has been flushed.
	* 
	* This will be set to true in UEnhancedPlayerInput::FlushPressedKeys, and reset to false at the end of
	* UEnhancedPlayerInput::ProcessInputStack
	*/
	uint8 bIsFlushingInputThisFrame : 1;

	/**
	* If there is a key mapping to EKeys::AnyKey, we will keep track of what key was used when we first found a "Pressed"
	* event. That way we can use the same key when we wait for a "Released" event.
	*/
	FName CurrentlyInUseAnyKeySubstitute;

private:

	/** The last time of the last frame that was processed in ProcessPlayerInput */
	float LastFrameTime = 0.0f;

	/** Delta seconds between frames calculated with UWorld::GetRealTimeSeconds */
	float RealTimeDeltaSeconds = 0.0f;

	/** Returns true when this player input should read game-thread-snapshotted world state instead of touching UWorld/AWorldSettings. */
	bool ShouldUseAsyncCachedWorldState() const;

	/** Time dilation snapshotted on the game thread for off-game-thread async mirror evaluation. */
	std::atomic<float> CachedAsyncTimeDilation { 1.0f };

	/** World real-time seconds snapshotted on the game thread for off-game-thread async mirror evaluation. */
	std::atomic<float> CachedAsyncRealTimeSeconds { 0.0f };

	/** True once this player input has been configured with cached async world state (e.g. an async mirror). */
	std::atomic<bool> bUseCachedAsyncWorldState { false };

	/** Time dilation latched once per ProcessInputStack call during async evaluation so triggers and delta normalization see a consistent value. */
	TOptional<float> EvaluatedAsyncTimeDilation;

	/** Current world real-time seconds latched once per ProcessInputStack call during async evaluation. */
	TOptional<float> EvaluatedAsyncCurrentTime;

	/** Real-time delta seconds latched once per ProcessInputStack call during async evaluation. */
	TOptional<float> EvaluatedAsyncRealTimeDelta;

	/**
	 * The subsystem that owns this player input as a stable subobject (world / editor / test subsystems),
	 * used by GetOwningInputSubsystem for the non-player-controller paths. Weak so it never keeps the
	 * owning subsystem alive and reads back null if the subsystem is torn down. Unset for the player
	 * controller path, which resolves its local player subsystem directly.
	 */
	TWeakObjectPtr<UObject> WeakOwningInputSubsystem;

	/**
	 * Async mirrors receiving this player input's simulated key events, which never pass through the
	 * platform input pump. Managed by IEnhancedPlayerInputAsyncMirror::StartForwardingSimulatedKeys.
	 * Game thread.
	 */
	TArray<TWeakInterfacePtr<IEnhancedPlayerInputAsyncMirror>> SimulatedKeyMirrors;
};

#undef UE_API
