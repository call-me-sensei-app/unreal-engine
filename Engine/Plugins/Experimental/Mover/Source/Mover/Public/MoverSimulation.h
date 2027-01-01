// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#include "Misc/TransactionallySafeRWLock.h"
#include "Templates/FunctionFwd.h"
#include "MoveLibrary/RollbackBlackboardWrappers.h"
#include "MovementModifier.h"
#include "MoverSimulationTypes.h"

#include <atomic>

#include "MoverSimulation.generated.h"

#define UE_API MOVER_API

class FMovementMixer;
class UMoverBlackboard;
class ULayeredMoveLogic;
class UMovementModifierLogic;
class IMoverSimulationExtension;
struct FLayeredMoveInstance;
struct FMoverPreStepContext;
struct FMoverPostStepContext;
struct FMoverSyncState;
struct FMoverSimulationEventData;

/**
* WIP Base class for a Mover simulation.
* The simulation is intended to be the thing that updates the Mover
* state and should be safe to run on an async thread
*/
UCLASS(Abstract, MinimalAPI, BlueprintType)
class UMoverSimulation : public UObject
{
	GENERATED_BODY()

public:
	UE_API UMoverSimulation();

	UE_API static void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);

	// Warning: the regular blackboard will be fully replaced by the rollback blackboard in the future
	UFUNCTION(BlueprintPure, Category = Mover)
	UE_API const UMoverBlackboard* GetBlackboard() const;

	// Warning: the regular blackboard will be fully replaced by the rollback blackboard in the future
	UFUNCTION(BlueprintPure, Category = Mover)
	UE_API UMoverBlackboard* GetBlackboard_Mutable();

	UFUNCTION(BlueprintPure, Category = Mover)
	UE_API FRollbackBlackboardSimWrapper GetRollbackBlackboardSimWrapper() const;

	// Get accessor for the blackboard to be used predictively. You can read from it, but any writes will be temporary and thrown away once prediction is finished.
	UFUNCTION(BlueprintPure, Category = Mover)
	UE_API FRollbackBlackboardSimWrapper GetRollbackBlackboardPredictionWrapper() const;

	// Queues a mode change for the next opportunity. This function is intended to be threadsafe and can be called from inside or outside of the simulation.
	UFUNCTION(BlueprintCallable, Category = Mover, meta=(BlueprintThreadSafe))
	virtual void QueueNextMode(FModeChangeParams ModeChangeParams) {}

	// Gets the anticipated next mode, either the next queued one or the current mode.
	UFUNCTION(BlueprintPure, Category = Mover, meta = (BlueprintThreadSafe))
	virtual FName GetNextModeName() const { return NAME_None; }

	virtual bool HasFeaturesWithTag(FGameplayTag TagToMatch, bool bRequireExactMatch) const { return false; }
	virtual void CancelFeaturesWithTag(FGameplayTag TagToCancel, bool bRequireExactMatch = false) {}

	/** Returns the current operational mode */
	EMoverOperationalMode GetOperationalMode() const { return RequestedOperationalMode.load(std::memory_order_relaxed); }

	/**
	 * Requests an operational mode. Game thread only.
	 * If the mode changes, calls OnOperationalModeChanged right away, to handle the game thread side of the change.
	 * The simulation itself only switches to the new mode at the start of its next step.
	 */
	void SetOperationalMode(const EMoverOperationalMode InState)
	{
		const EMoverOperationalMode PrevMode = RequestedOperationalMode.exchange(InState, std::memory_order_relaxed);
		if (PrevMode != InState)
		{
			OnOperationalModeChanged(PrevMode, InState);
		}
	}

	/** Called when OperationalMode changes. Override to react to mode transitions. */
	virtual void OnOperationalModeChanged(EMoverOperationalMode OldMode, EMoverOperationalMode NewMode) {}

	/**
	 * True if the requested operational mode is Active. For game thread code: code that runs inside a step should use
	 * IsStepActive instead.
	 */
	bool IsActive() const { return GetOperationalMode() == EMoverOperationalMode::Active; }

	/**
	 * The operational mode of the step in progress. BeginStep reads it from the last request, and it does not change
	 * until the step ends.
	 * Simulation thread only, during a step.
	 */
	EMoverOperationalMode GetStepOperationalMode() const { return StepOperationalMode; }
	bool IsStepActive() const { return StepOperationalMode == EMoverOperationalMode::Active; }

	/** Sets the normalized up direction the simulation should use. Backends set this before each simulation tick. */
	void SetUpDirection(const FVector& InUpDirection) { UpDirection = InUpDirection; }

	/** Returns the up direction last set by the backend, or FVector::UpVector if none has been set */
	const FVector& GetUpDirection() const { return UpDirection; }

	/** Returns true if this simulation should be considered for reconciliation (corrections) */
	UE_API virtual bool CanReconcile() const;

	/**
	* Advances the simulation by one step. Backends call this rather than DoSimulationTick so that work common to all
	* simulations can run first. May be called from any thread, depending on the backend.
	 * The backend sets the time step flags (such as bIsResimulating), because it knows whether it is replaying a frame.
	*/
	UE_API void SimulationTick(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData, FMoverTickEndData& EndData);

	// Registers a new movement mode for use in the simulation.
	UFUNCTION(BlueprintCallable, Category = Mover, meta = (BlueprintThreadSafe))
	virtual void RegisterMovementMode(FModeRegistrationParams ModeRegisterParams) {}

	// Unregisters a movement mode from the simulation
	UFUNCTION(BlueprintCallable, Category = Mover, meta = (BlueprintThreadSafe))
	virtual void UnregisterMovementMode(FModeRegistrationParams ModeRegisterParams) {}

	// Modifier management functions
	virtual const FMovementModifierBase* FindQueuedModifier(FMovementModifierHandle ModifierHandle) const { return nullptr; }
	virtual const FMovementModifierBase* FindQueuedModifierByType(const UScriptStruct* ModifierType) const { return nullptr; }
	virtual FMovementModifierHandle QueueMovementModifier(TSharedPtr<FMovementModifierBase> Modifier) { return FMovementModifierHandle(MODIFIER_INVALID_HANDLE); }
	virtual void CancelModifierFromHandle(FMovementModifierHandle ModifierHandle) {}

	// -------------------------------------------------------------------------
	// Thread-safe simulation-level staging queues.
	// GT queues here; backends/FSM consume with ConsumeQueuedXxx on the simulation thread.
	// -------------------------------------------------------------------------

	/** Queue a struct-based layered move (GT staging, write-locked). */
	UE_API void QueueLayeredMove(const FScheduledLayeredMove& Move);

	/** Queue a scheduled instant movement effect (GT staging, write-locked). */
	UE_API void QueueInstantMovementEffect(const FScheduledInstantMovementEffect& Effect);

	/**
	* Queue an instant movement effect from inside the simulation tick (e.g. modifier logic callbacks), to apply in the current substep.
	* Backends whose state machine doesn't drain the game thread staging queue during the tick override this: ChaosMover sends it to
	* its state machine, rolled back with the simulation. By default it goes to the staging queue, which the Mover state machine drains
	* during the tick.
	*/
	UE_API virtual void QueueInstantMovementEffect_Internal(const FMoverTimeStep& TimeStep, TSharedPtr<FInstantMovementEffect> Effect);

	/** Queue an instanced layered move (GT staging, write-locked). */
	UE_API void QueueLayeredMoveInstance(TSharedPtr<FLayeredMoveInstance> MoveInstance);

	/** Consume all queued struct-based layered moves. Empties the queue under a write lock. */
	UE_API TArray<FScheduledLayeredMove> ConsumeQueuedLayeredMoves();

	/** Consume all queued instant movement effects. Empties the queue under a write lock. */
	UE_API TArray<FScheduledInstantMovementEffect> ConsumeQueuedInstantMovementEffects();

	/** Consume all queued instanced layered moves. Empties the queue under a write lock. */
	UE_API TArray<TSharedPtr<FLayeredMoveInstance>> ConsumeQueuedLayeredMoveInstances();

	// -------------------------------------------------------------------------
	// Layered move logic registry. The registered set belongs to the simulation thread. Changes are staged from the
	// game thread and applied at the start of the next simulation tick, by ProcessPendingRegistrations.
	// -------------------------------------------------------------------------

	/**
	* Stage a logic object for registration. If logic of the same class is already registered, a warning is logged and this
	* registration is ignored. The object must be created by the caller, since the simulation may tick on a thread where
	* creating UObjects is not allowed.
	*/
	UE_API void RegisterMoveLogicObject(ULayeredMoveLogic* MoveLogicObject);

	/** Stage removal of the registered logic of exactly this class. */
	UE_API void UnregisterMoveLogicClass(TSubclassOf<ULayeredMoveLogic> MoveLogicClass);

	/**
	* Calls Func with the registered logic objects while holding the registration read lock. Simulation thread only.
	* GC reports these objects under the write lock, so it can't clear entries while Func runs. Func must not stage or
	* process registrations. Entries can still be null if an earlier GC pass cleared them.
	*/
	UE_API void ReadRegisteredMoveLogicObjects(TFunctionRef<void(const TArray<TObjectPtr<ULayeredMoveLogic>>&)> Func) const;

	/**
	* Applies registration changes staged since it last ran. Simulation thread only. SimulationTick calls this at the start
	* of every tick; simulations with their own tick entry point (e.g. ChaosMover) must call it themselves. Code that drains
	* queued layered move instances or instanced modifiers on the simulation thread should call it again after draining and
	* before binding them: the game thread stages a registration before queuing an activation that uses it, so this
	* guarantees the drained activations' logic is registered even if the simulation ticks concurrently with the game thread.
	* Fires OnRegistered / OnUnregistered on modifier logic whose registration changed, after releasing the registration lock.
	*/
	UE_API void ProcessPendingRegistrations();

	/**
	 * Stages a complete new extension set and extension data. The simulation applies them at the start of its next
	 * step.
	 * Replaces any pending values that were not applied yet. Game thread only.
	 */
	UE_API void SetPendingExtensions(TArray<TSharedRef<IMoverSimulationExtension>> InExtensions, const FMoverDataCollection& InExtensionData);

	/** Swap in the pending set and data, if any. Simulation thread only. */
	UE_API void ApplyPendingExtensions();

	/** Stage an empty extension set and data. */
	UE_API void ClearExtensions();

	/**
	 * Stages the mixer that the simulation uses from its next step. Pass null to use the default mixer. Game thread
	 * only.
	 */
	UE_API void SetPendingMovementMixer(TSharedPtr<FMovementMixer> InMixer);

	/**
	 * Returns the mixer for the step in progress: the last applied mixer if there is one, otherwise the default mixer.
	 * Simulation thread only.
	 */
	UE_API FMovementMixer& GetMovementMixer();

	/** The active extension set. Simulation thread only. */
	const TArray<TSharedRef<IMoverSimulationExtension>>& GetSimulationExtensions() const { return ActiveExtensions; }
	bool HasSimulationExtensions() const { return !ActiveExtensions.IsEmpty(); }

	/** The active extension data. Each extension looks up its struct in it by type. Simulation thread only. */
	const FMoverDataCollection& GetSimulationExtensionData() const { return ActiveExtensionData; }

	/**
	 * The AdditionalOutputData of the step in progress, where the step writes its results for the game thread.
	 * Only set during SimulationTick, and null outside a step. Simulation thread only.
	 */
	FMoverDataCollection* GetStepAdditionalOutputData() const { return StepAdditionalOutputData; }
	void SetStepAdditionalOutputData(FMoverDataCollection* InOutputData) { StepAdditionalOutputData = InOutputData; }

	/**
	 * Returns the simulation's own output collection. It holds the last step's output when the backend did not provide
	 * a collection for the step.
	 */
	const FMoverDataCollection& GetLastStepAdditionalOutputData() const { return OwnedStepAdditionalOutputData; }

	/**
	 * Number of SimulationTick calls so far, including inactive steps and resimulated steps.
	 * This counter only ever goes up: it does not roll back.
	 * Consumers of GetLastStepAdditionalOutputData compare it between frames to know whether a new step ran, so that
	 * they see each step's output only once.
	 */
	uint64 GetLifetimeStepCount() const { return LifetimeStepCount; }

	// Registry queries. Safe to call from any thread. They answer as if all staged changes had already been applied: a
	// registration is reported as soon as it is staged, and is applied before any move queued after it is bound.

	/** Returns true if logic of exactly this class is registered or staged for registration. */
	UE_API bool IsMoveLogicClassRegistered(TSubclassOf<ULayeredMoveLogic> MoveLogicClass) const;

	/**
	* Returns the first registered logic object whose class is RequestedClass or a subclass of it, or null if there is none.
	* A move queued with that object's class is bound to that object, so per-object settings such as the instanced data
	* type should be read from it rather than from its class default object.
	*/
	UE_API const ULayeredMoveLogic* FindRegisteredMoveLogicObject(TSubclassOf<ULayeredMoveLogic> RequestedClass) const;

	/** Returns the classes of all registered logic. */
	UE_API TArray<TSubclassOf<ULayeredMoveLogic>> GetRegisteredMoveLogicClasses() const;

	/** Returns a copy of the registered logic objects. Safe to call from any thread. */
	UE_API TArray<TObjectPtr<ULayeredMoveLogic>> CopyRegisteredMoveLogicObjects() const;

	// -------------------------------------------------------------------------
	// Instanced movement modifier logic registry. Works like the layered move logic registry above: changes are staged
	// from the game thread and applied by ProcessPendingRegistrations, and queries answer as if staged changes had
	// already been applied. OnRegistered and OnUnregistered fire on the simulation thread when a change is applied.
	// -------------------------------------------------------------------------

	/**
	* Stage a modifier logic object for registration. If logic of the same class is already registered, a warning is
	* logged and this registration is ignored. Logic this simulation can't run (see CanRunModifierLogic) is likewise
	* ignored with a warning, so its registration callbacks never run on a thread it doesn't support. The object must be
	* created by the caller, for the same reason as RegisterMoveLogicObject.
	*/
	UE_API void RegisterModifierLogicObject(UMovementModifierLogic* LogicObject);

	/** Stage removal of the registered modifier logic of exactly this class. */
	UE_API void UnregisterModifierLogicClass(TSubclassOf<UMovementModifierLogic> LogicClass);

	/** Calls Func with the registered modifier logic objects while holding the registration read lock. Same rules as ReadRegisteredMoveLogicObjects. */
	UE_API void ReadRegisteredModifierLogicObjects(TFunctionRef<void(const TArray<TObjectPtr<UMovementModifierLogic>>&)> Func) const;

	/** Returns true if modifier logic of exactly this class is registered or staged for registration. */
	UE_API bool IsModifierLogicClassRegistered(TSubclassOf<UMovementModifierLogic> LogicClass) const;

	/**
	* Returns the registered modifier logic object of exactly RequestedClass if there is one, otherwise the first one whose
	* class is a subclass of it, or null if there is none. An activation queued for RequestedClass is bound to that object.
	*/
	UE_API const UMovementModifierLogic* FindRegisteredModifierLogicObject(TSubclassOf<UMovementModifierLogic> RequestedClass) const;

	/** Returns a copy of the registered modifier logic objects. Safe to call from any thread. */
	UE_API TArray<TObjectPtr<UMovementModifierLogic>> CopyRegisteredModifierLogicObjects() const;

	/**
	* Stages registration of each of LogicObjects whose class isn't already registered or staged here; the rest are skipped
	* without a warning. Logic this simulation can't run is skipped with a warning. Used to carry logic objects over from a simulation this one replaces, so sync state (and history)
	* that points at those objects stays bound to the same objects. The check and the staging happen under one lock.
	*/
	UE_API void RegisterMissingModifierLogicObjects(TConstArrayView<TObjectPtr<UMovementModifierLogic>> LogicObjects);

	/**
	* Unregisters all instanced modifier logic immediately, firing OnUnregistered on each registered logic object, and discards
	* staged registrations (which never got OnRegistered). For simulation teardown: call only while the simulation isn't
	* ticking. A component carrying logic over to its next simulation saves the objects before this runs, so they pair as
	* OnRegistered (old) -> OnUnregistered (old) -> OnRegistered (new).
	*/
	UE_API void UnregisterAllModifierLogic();

	// -------------------------------------------------------------------------
	// Instanced movement modifier intake. Queued activations and cancellations are held here rather than in the sync
	// state: a request is not rewindable state, since a request the player already made still stands after a rollback.
	//
	// By design, a request is applied once and isn't replayed by rollback. Requests usually come from gameplay or simulation
	// logic reacting to movement as it progresses, and a resimulation re-triggers those flows (simulation logic runs again, and
	// gameplay can react to re-emitted movement events), so replaying the consumed request would duplicate it. A request from a
	// flow that doesn't re-run, such as one-off input, is restored only by authoritative state. A request issued again during a
	// resimulation is applied at the next tick of a new frame, since resimulated ticks don't take requests.
	// -------------------------------------------------------------------------

	/**
	* Queue an instanced movement modifier activation for the next simulation tick. Safe to call from any thread.
	* The request is rejected, with an error logged and an invalid handle returned, if no logic satisfying
	* Params.LogicClass is registered or if Params.InstanceData isn't of the data type that logic expects.
	*/
	UE_API FMoverInstanceHandle QueueInstancedMovementModifier(const FQueueInstancedMovementModifierParams& Params);

	/** Consume all queued instanced movement modifier activations. Empties the queue under a write lock. */
	UE_API TArray<TSharedPtr<FMovementModifierInstance>> ConsumeQueuedInstancedMovementModifiers();

	/**
	* Consume all queued instanced movement modifier activations, and the tag cancellations recorded by
	* CancelInstancedMovementModifiersWithTag, under one write lock. The cancellations are for active modifiers only: each was
	* recorded after dropping the matching activations then queued, so none applies to an activation consumed with it.
	*/
	UE_API TArray<TSharedPtr<FMovementModifierInstance>> ConsumeQueuedInstancedMovementModifiers(TArray<TPair<FGameplayTag, bool>>& OutTagCancellations);

	/**
	* Cancels the instanced movement modifier carrying this handle. Safe to call from any thread.
	*
	* An activation still waiting in the intake queue is dropped outright, so it never reaches its logic at all.
	* One that has already activated cannot be retired here, because the simulation must not reach into the sync
	* state from outside a tick; the handle is recorded and the running simulation deactivates it at its next
	* substep boundary.
	*/
	UE_API void CancelInstancedMovementModifier(const FMoverInstanceHandle& Handle);

	/**
	* Consume all handles awaiting cancellation against the active set. Empties the queue under a write lock. Virtual so tests can
	* model a cancellation arriving between the simulation draining activations and draining cancellations.
	*/
	UE_API virtual TArray<FMoverInstanceHandle> ConsumeQueuedInstancedModifierCancellations();

	/**
	* Returns true if an instanced modifier activation still waiting in the intake queue reports the tag. Callable from any
	* thread, with a known limitation: if the simulation ticks on another thread, the tag query can overlap that thread binding
	* or activating an activation it has just drained (see TODO in FindQueuedInstancedModifiersWithTag). Queued activations
	* have no logic object bound yet, so the tag is answered by the registered logic of their class, which is the logic they'll
	* be bound to.
	*/
	UE_API bool HasQueuedInstancedMovementModifierWithTag(FGameplayTag TagToMatch, bool bExactMatch) const;

	/**
	* Drops every instanced modifier activation still waiting in the intake queue that reports the tag. Callable from any
	* thread, with the same known limitation as HasQueuedInstancedMovementModifierWithTag. Active instanced modifiers aren't
	* affected; cancel them through the simulation's CancelFeaturesWithTag.
	*/
	UE_API void CancelQueuedInstancedMovementModifiersWithTag(FGameplayTag TagToCancel, bool bExactMatch);

	/**
	* Cancels instanced modifiers that report the tag, whether still queued or active. Callable from any thread, with the same known
	* limitation as HasQueuedInstancedMovementModifierWithTag. Matching activations waiting in the intake queue are dropped, and a
	* request for active ones is recorded under the same lock, for a simulation that consumes it with
	* ConsumeQueuedInstancedMovementModifiers(OutTagCancellations). Activations queued afterwards are unaffected, so a feature can be
	* cancelled and replaced in one go.
	*/
	UE_API void CancelInstancedMovementModifiersWithTag(FGameplayTag TagToCancel, bool bExactMatch);

	/**
	* Attempt to teleport to TargetTransform. The teleport is not guaranteed to happen. This function is meant to be called by an instant movement effect as part of its effect application.
	* If it succeeds a FTeleportSucceededEventData will be emitted, if it fails a FTeleportFailedEventData will be sent.
	* @param TimeStep The time step of the current step or substep being simulated. This will come from the ApplyMovementEffect function.
	* @param TargetTransform The transform to teleport to. In the case bUseActorRotation is true, the rotation of this transform will be ignored.
	* @param bUseActorRotation If true, the rotation will not be modified upon teleportation. If false, the rotation in TargetTransform will be used to orient the teleported.
	* @param OutputState This is the sync state that me modified as a result of the application of this effect. Like TimeStep, this should come from the ApplyMovementEffect function.
	*/
	UFUNCTION(BlueprintCallable, Category = Mover)
	virtual void AttemptTeleport(const FMoverTimeStep& TimeStep, const FTransform& TargetTransform, bool bUseActorRotation, FMoverSyncState& OutputState) {}

	// -------------------------------------------------------------------------
	// Simulation event system. Events are accumulated during a simulation tick 
	// and drained by backends for later game-thread dispatch.
	// -------------------------------------------------------------------------

	/** Add a simulation event. Calls ProcessSimulationEvent for immediate handling, then stores for later GT dispatch. */
	UE_API void AddEvent(TSharedPtr<FMoverSimulationEventData> Event);

	/** Read access to accumulated events. Typically used by derived classes for filtering before drain. */
	UE_API const TArray<TSharedPtr<FMoverSimulationEventData>>& GetEvents() const;

	/** Move all accumulated events out and clear the internal list. Call at end of sim tick to drain into output data. */
	UE_API TArray<TSharedPtr<FMoverSimulationEventData>> ConsumeEvents();


protected:
	UPROPERTY(Transient)
	TObjectPtr<UMoverBlackboard> Blackboard = nullptr;

	UPROPERTY(Transient)
	TObjectPtr<URollbackBlackboard> RollbackBlackboard = nullptr;

	FRollbackBlackboardSimWrapper RollbackBlackboardSimWrapper;

	/**
	 * The operational mode last requested by the game thread. Each step reads it once, at its start (BeginStep).
	 * It is atomic because the game thread writes it while the simulation thread reads it. See GetOperationalMode.
	 */
	std::atomic<EMoverOperationalMode> RequestedOperationalMode{ EMoverOperationalMode::Active };

	/** The operational mode of the step in progress. See GetStepOperationalMode. */
	EMoverOperationalMode StepOperationalMode = EMoverOperationalMode::Active;

	/** Up direction for this simulation. See SetUpDirection. */
	FVector UpDirection = FVector::UpVector;

	/** Override to react to simulation events immediately when they are added (e.g. handling mode changes on the sim thread). */
	virtual void ProcessSimulationEvent(const FMoverSimulationEventData& EventData) {}


	/**
	* Validates Params and creates the activation it requests: identified by logic class, with a new handle, and with the supplied
	* data cloned or the registered logic's data type default-created. Returns null, with an error logged, if the request is rejected.
	* Shared by QueueInstancedMovementModifier and by subclasses with their own way of taking requests.
	*/
	UE_API TSharedPtr<FMovementModifierInstance> MakeInstancedMovementModifier(const FQueueInstancedMovementModifierParams& Params) const;

	/**
	* Returns true if this simulation can run Logic's callbacks. Logic it can't run is refused registration, and MakeInstancedMovementModifier
	* rejects requests for it, so no handle is handed out for an activation that would be dropped later. Override for simulations with extra requirements, e.g. one
	* that ticks off the game thread requires CanRunAsync.
	*/
	virtual bool CanRunModifierLogic(const UMovementModifierLogic& Logic) const { return true; }

	/**
	 * Builds the sim context passed to the movement modes and the extensions during a step.
	 * It holds this simulation and the simulation thread view of its rollback blackboard. The owner is null: override
	 * this function to set one.
	 */
	UE_API virtual FMoverSimContext MakeSimContext() const;

	/**
	 * Return true to run the step even when the simulation is not active (when the step's operational mode is not
	 * Active).
	 * By default, an inactive step only passes its state through.
	 */
	virtual bool RunsStepWhileInactive() const { return false; }

	/**
	 * True between BeginStep and EndStep, while the rollback blackboard has a frame open for this step.
	 * That is the case for every step the simulation runs: when IsStepActive is true, or when RunsStepWhileInactive
	 * returns true.
	 * DoSimulationTick should check this to tell a step that runs apart from a step that only passes its state through.
	 */
	bool IsStepFrameOpen() const { return bStepFrameOpen; }

	/**
	 * Override to update the step's start state from the world, before anything else in the step runs.
	 * For example, read the transform the body has now. It may differ from where the last step left it, if something
	 * outside the simulation or physics moved the body.
	 * BeginStep calls this once it has decided that the step runs.
	 */
	virtual void PrepareStartData(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData) {}

	/**
	 * Override to do anything that has to happen before the simulation steps.
	 * BeginStep calls this once it has opened the step's rollback blackboard frame, before the extensions' OnPreStep,
	 * so nothing in the step has run or read anything yet.
	 * One use is to write to the rollback blackboard before anything in the step reads it.
	 */
	virtual void OnStepFrameOpened(const FMoverTimeStep& TimeStep) {}

	/**
	 * Override to do anything that has to happen once the simulation is done stepping.
	 * EndStep calls this after the extensions' OnPostStep, once it has closed the step's rollback blackboard frame,
	 * so the rollback blackboard can no longer be written to for this step.
	 * Only called for a step that OnStepFrameOpened was called for.
	 */
	virtual void OnStepFrameClosed(const FMoverTimeStep& TimeStep) {}

	/**
	 * Override to perform this simulation's work for a step. Called on every step via SimulationTick.
	 */
	virtual void DoSimulationTick(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData, FMoverTickEndData& EndData) {}

	/**
	 * Override to act on the step's final state.
	 * Called after EndStep, so the state includes everything that the step and its extensions wrote.
	 */
	virtual void OnStepFinished(const FMoverTimeStep& TimeStep, const FMoverTickEndData& EndData) {}

// TODO: These friend clases are temporary until the control flow changes to include a Simulation object consistently
friend class UMoverComponent;

private:
	/**
	* Protects the simulation-level staging queues below. Never held together with RegistrationLock: code that needs both
	* (such as AddReferencedObjects, or QueueInstancedMovementModifier) takes them one after the other.
	*/
	mutable FTransactionallySafeRWLock SimQueueLock;

	/** Struct-based layered moves staged by the GT, consumed by the FSM or ChaosMover backend each tick. */
	TArray<FScheduledLayeredMove> QueuedLayeredMoves;

	/** Instant movement effects staged by the GT, consumed by the FSM or ChaosMover backend each tick. */
	TArray<FScheduledInstantMovementEffect> QueuedInstantMovementEffects;

	/** Instanced layered moves staged by the GT (via MakeAndQueueLayeredMove), consumed each tick. */
	TArray<TSharedPtr<FLayeredMoveInstance>> QueuedLayeredMoveInstances;

	/** Instanced movement modifier activations staged by the GT, queued by logic class and consumed each tick. */
	TArray<TSharedPtr<FMovementModifierInstance>> QueuedInstancedMovementModifiers;

	/** Handles of already-active instanced modifiers the GT has asked to cancel, consumed each tick. */
	TArray<FMoverInstanceHandle> QueuedInstancedModifierCancellations;

	/** Tags of already-active instanced modifiers the GT has asked to cancel, consumed with the activations each tick. */
	TArray<TPair<FGameplayTag, bool>> QueuedInstancedModifierTagCancellations;

	/** Events accumulated during the current simulation tick. Drained via ConsumeEvents() at end of tick. */
	TArray<TSharedPtr<FMoverSimulationEventData>> SimEvents;

	/** A staged registry change: registers MoveLogicObject, or removes the registered logic of MoveLogicClass. */
	struct FPendingMoveRegistration
	{
		TObjectPtr<ULayeredMoveLogic> MoveLogicObject;

		/** Reported to GC too: an unregistration holds only the class, and a Blueprint class can unload with its objects. */
		TObjectPtr<UClass> MoveLogicClass;

		/** Stored explicitly: GC nulls MoveLogicObject if the object is destroyed while the registration is staged. */
		bool bIsRegistration = false;
	};

	/** Collects the registered logic objects with staged changes applied. The caller must hold RegistrationLock. */
	void CollectRegisteredMoveLogicObjects(TArray<TObjectPtr<ULayeredMoveLogic>>& OutMoveLogicObjects) const;

	/** Collects the classes of the registered logic objects with staged changes applied. The caller must hold RegistrationLock. */
	void CollectRegisteredMoveLogicClasses(TArray<TSubclassOf<ULayeredMoveLogic>>& OutMoveLogicClasses) const;

	/** Returns the logic of exactly this class that is registered once staged changes are applied, or null. The caller must hold RegistrationLock. */
	ULayeredMoveLogic* FindRegisteredObjectOfExactClass(const UClass* MoveLogicClass) const;

	/** A staged modifier registry change: registers LogicObject, or removes the registered modifier logic of LogicClass. */
	struct FPendingModifierRegistration
	{
		TObjectPtr<UMovementModifierLogic> LogicObject;

		/** Reported to GC too, for the same reason as FPendingMoveRegistration::MoveLogicClass. */
		TObjectPtr<UClass> LogicClass;

		/** Stored explicitly: GC nulls LogicObject if the object is destroyed while the registration is staged. */
		bool bIsRegistration = false;
	};

	/** Applies PendingMoveRegistrations to RegisteredMoves. The caller must hold RegistrationLock for writing. */
	void ApplyPendingMoveRegistrations();

	/**
	* Applies PendingModifierRegistrations to RegisteredModifierLogic, and reports the logic whose registration changed so
	* the caller can fire callbacks after releasing the lock. The caller must hold RegistrationLock for writing.
	*/
	void ApplyPendingModifierRegistrations(TArray<TObjectPtr<UMovementModifierLogic>>& OutRegistered, TArray<TObjectPtr<UMovementModifierLogic>>& OutUnregistered);

	/** Fires OnUnregistered, then OnRegistered, on logic whose registration changed. The caller must not hold RegistrationLock. */
	void NotifyModifierRegistrationChanges(TConstArrayView<TObjectPtr<UMovementModifierLogic>> RegisteredLogicObjects, TConstArrayView<TObjectPtr<UMovementModifierLogic>> UnregisteredLogicObjects);

	/** Returns the queued instanced modifier activations that report the tag. Takes SimQueueLock, then RegistrationLock, never both at once. */
	TArray<TSharedPtr<FMovementModifierInstance>> FindQueuedInstancedModifiersWithTag(FGameplayTag TagToMatch, bool bExactMatch) const;

	/** Returns the modifier logic of exactly this class that is registered once staged changes are applied, or null. The caller must hold RegistrationLock. */
	UMovementModifierLogic* FindRegisteredModifierObjectOfExactClass(const UClass* LogicClass) const;

	/** Collects the registered modifier logic objects with staged changes applied. The caller must hold RegistrationLock. */
	void CollectRegisteredModifierLogicObjects(TArray<TObjectPtr<UMovementModifierLogic>>& OutLogicObjects) const;

	/** Protects PendingMoveRegistrations and PendingModifierRegistrations, and writes to RegisteredMoves and RegisteredModifierLogic. */
	mutable FTransactionallySafeRWLock RegistrationLock;

	/** Registry changes staged by the game thread, in the order they were made. */
	TArray<FPendingMoveRegistration> PendingMoveRegistrations;

	/**
	* Registered logic. Only ProcessPendingRegistrations adds or removes entries, and readers go through
	* ReadRegisteredMoveLogicObjects, which holds the read lock. Reported to GC in AddReferencedObjects rather than as a
	* UPROPERTY, so that GC takes the write lock while it clears entries and can't do so during a read. Entries cleared by
	* an earlier GC pass are null until the next ProcessPendingRegistrations prunes them, so readers must tolerate null.
	*/
	TArray<TObjectPtr<ULayeredMoveLogic>> RegisteredMoves;

	/** Modifier registry changes staged by the game thread, in the order they were made. */
	TArray<FPendingModifierRegistration> PendingModifierRegistrations;

	/** Registered modifier logic. Same access and GC rules as RegisteredMoves. */
	TArray<TObjectPtr<UMovementModifierLogic>> RegisteredModifierLogic;

	/**
	 * Logic that was unregistered, kept alive for the simulation's lifetime. Active instances and sync state copies (prediction
	 * history, the component's cached state) keep raw pointers to their logic but aren't reported to GC, so logic collected after
	 * unregistering would leave them dangling. Protected by RegistrationLock and reported to GC like the registered logic.
	 */
	TArray<TObjectPtr<ULayeredMoveLogic>> RetiredMoves;
	TArray<TObjectPtr<UMovementModifierLogic>> RetiredModifierLogic;

	/**
	 * The extension set and data that the game thread staged, and that no step has applied yet. Protected by
	 * RegistrationLock.
	 * The data is a deep copy owned by the simulation. It never shares struct instances with the component's collection
	 * (see SetPendingExtensions).
	 */
	TOptional<TArray<TSharedRef<IMoverSimulationExtension>>> PendingExtensions;
	FMoverDataCollection PendingExtensionData;
	bool bHasPendingExtensionData = false;

	/**
	 * True while a pending set or pending data is waiting. Lets ApplyPendingExtensions skip the lock when there is
	 * nothing to apply.
	 */
	std::atomic<bool> bHasPendingExtensions{false};

	/** Mixer staged by the game thread and not yet applied. Protected by RegistrationLock. */
	TOptional<TSharedPtr<FMovementMixer>> PendingMovementMixer;
	std::atomic<bool> bHasPendingMovementMixer{false};

	/** Applies the staged mixer, if any. Simulation thread only. BeginStep calls this. */
	UE_API void ApplyPendingMovementMixer();

	/** See GetMovementMixer. */
	TSharedPtr<FMovementMixer> ActiveMovementMixer;
	TSharedPtr<FMovementMixer> DefaultMovementMixer;

	// -------------------------------------------------------------------------
	// The step protocol: BeginStep and EndStep. SimulationTick runs them around DoSimulationTick
	// -------------------------------------------------------------------------

	/**
	 * Called at the start of each step. Simulation thread only.
	 * - Captures the operational mode for the step.
	 * - Applies what the game thread staged since the last step.
	 * Then, if the step is active, or if the simulation runs while inactive:
	 * - Updates the start state (PrepareStartData).
	 * - Opens the rollback blackboard frame for the step, then calls OnStepFrameOpened.
	 * - Calls the extensions' OnPreStep, which may change the start state.
	 */
	void BeginStep(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData);

	/**
	 * Called once the step has produced its final state. Simulation thread only.
	 * Calls the extensions' OnPostStep, which may write to that state, then closes the blackboard frame that BeginStep
	 * opened and calls OnStepFrameClosed.
	 */
	void EndStep(const FMoverTimeStep& TimeStep, FMoverSyncState& SyncState, FMoverAuxStateContext& AuxState);

	/** Call OnPreStep or OnPostStep on every active extension, in registration order. Simulation thread only. */
	void DispatchPreStep(FMoverPreStepContext& Context) const;
	void DispatchPostStep(FMoverPostStepContext& Context) const;

	/** True when BeginStep opened a rollback blackboard frame, which EndStep must close. */
	bool bStepFrameOpen = false;

	/** The extension set and data that the steps currently use. */
	TArray<TSharedRef<IMoverSimulationExtension>> ActiveExtensions;
	FMoverDataCollection ActiveExtensionData;

	/** See GetStepAdditionalOutputData and GetLastStepAdditionalOutputData. */
	FMoverDataCollection* StepAdditionalOutputData = nullptr;
	FMoverDataCollection OwnedStepAdditionalOutputData;
	/** See GetLifetimeStepCount. */
	uint64 LifetimeStepCount = 0;
};

#undef UE_API
