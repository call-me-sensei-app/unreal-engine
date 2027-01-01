// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MoverSimulation.h"

#include "MovementModifierLogic.h"
#include "LayeredMoveBase.h"
#include "MoveLibrary/MovementMixer.h"
#include "MoveLibrary/MoverBlackboard.h"
#include "MoveLibrary/RollbackBlackboardWrappers.h"
#include "Misc/TransactionallySafeRWLock.h"
#include "MoverLog.h"
#include "MoverSimulationExtension.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MoverSimulation)

UMoverSimulation::UMoverSimulation()
{
	Blackboard = CreateDefaultSubobject<UMoverBlackboard>(TEXT("MoverSimulationBlackboard"));
	RollbackBlackboard = CreateDefaultSubobject<URollbackBlackboard>(TEXT("MoverSimulationRollbackBlackboard"));
	DefaultMovementMixer = MakeShared<FMovementMixer>();

	// TODO: this should be set up depending on whether the simulation is real or purely for prediction 
	RollbackBlackboardSimWrapper = FRollbackBlackboardSimWrapper(*RollbackBlackboard, /*bIsPredictive*/ false);
}

void UMoverSimulation::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UMoverSimulation* This = CastChecked<UMoverSimulation>(InThis);

	{
		// Write lock: the collector may null out references, and this must not overlap ProcessPendingRegistrations.
		// Simulation-thread readers don't take the lock, so they must tolerate null entries.
		UE::TRWScopeLock Lock(This->RegistrationLock, SLT_Write);

		Collector.AddReferencedObjects(This->RegisteredMoves, This);
		Collector.AddReferencedObjects(This->RetiredMoves, This);

		for (FPendingMoveRegistration& PendingRegistration : This->PendingMoveRegistrations)
		{
			Collector.AddReferencedObject(PendingRegistration.MoveLogicObject, This);
			Collector.AddReferencedObject(PendingRegistration.MoveLogicClass, This);
		}

		Collector.AddReferencedObjects(This->RegisteredModifierLogic, This);
		Collector.AddReferencedObjects(This->RetiredModifierLogic, This);

		for (FPendingModifierRegistration& PendingRegistration : This->PendingModifierRegistrations)
		{
			Collector.AddReferencedObject(PendingRegistration.LogicObject, This);
			Collector.AddReferencedObject(PendingRegistration.LogicClass, This);
		}
	}

	{
		// Queued modifier activations aren't in any sync state yet, so nothing else reports their class or data references.
		UE::TRWScopeLock Lock(This->SimQueueLock, SLT_Write);

		for (const TSharedPtr<FMovementModifierInstance>& QueuedModifier : This->QueuedInstancedMovementModifiers)
		{
			if (QueuedModifier.IsValid())
			{
				QueuedModifier->AddReferencedObjects(Collector);
			}
		}
	}

	Super::AddReferencedObjects(InThis, Collector);
}

const UMoverBlackboard* UMoverSimulation::GetBlackboard() const
{
	return Blackboard;
}

UMoverBlackboard* UMoverSimulation::GetBlackboard_Mutable()
{
	return Blackboard;
}

FRollbackBlackboardSimWrapper UMoverSimulation::GetRollbackBlackboardSimWrapper() const
{
	return RollbackBlackboardSimWrapper;
}

FRollbackBlackboardSimWrapper UMoverSimulation::GetRollbackBlackboardPredictionWrapper() const
{
	return FRollbackBlackboardSimWrapper(*RollbackBlackboard, /*bIsPredictive*/ true);
}

bool UMoverSimulation::CanReconcile() const
{
	return IsActive();
}

void UMoverSimulation::SimulationTick(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData, FMoverTickEndData& EndData)
{
	// Pick the collection that this step writes its additional output to:
	// - If the backend provided one, use it.
	// - Otherwise, use the simulation's own collection. Empty it first, so that it only holds what this step writes.
	const bool bOwnsStepOutput = StepAdditionalOutputData == nullptr;
	if (bOwnsStepOutput)
	{
		OwnedStepAdditionalOutputData.Empty();
		StepAdditionalOutputData = &OwnedStepAdditionalOutputData;
	}
	++LifetimeStepCount;

	// BeginStep:
	// - Captures the operational mode for this step.
	// - Applies the pending extension set, mixer and move registrations.
	// - Returns early if the step is inactive and the simulation does not run while inactive.
	// - Otherwise, calls PrepareStartData (virtual) to update the start state from the world. For example, it reads the
	//   transform the body has now, which may differ from where the last step left it.
	// - Opens the rollback blackboard frame for this step.
	// - Calls the extensions' OnPreStep on the start state.
	BeginStep(TimeStep, StartData);

	// DoSimulationTick (virtual): the simulation's own step. It produces the end state from the start state.
	DoSimulationTick(TimeStep, StartData, EndData);

	// EndStep: calls the extensions' OnPostStep on the end state, then closes the blackboard frame. Does nothing if
	// BeginStep did not open a frame.
	EndStep(TimeStep, EndData.SyncState, EndData.AuxState);

	// OnStepFinished (virtual): lets the simulation act on the final end state, including what the extensions wrote.
	OnStepFinished(TimeStep, EndData);

	if (bOwnsStepOutput)
	{
		StepAdditionalOutputData = nullptr;
	}
}

FMoverSimContext UMoverSimulation::MakeSimContext() const
{
	FMoverSimContext SimContext;
	SimContext.Simulation = const_cast<UMoverSimulation*>(this);
	SimContext.Blackboard = GetRollbackBlackboardSimWrapper();
	SimContext.SimulationOwner = nullptr;
	return SimContext;
}

void UMoverSimulation::BeginStep(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData)
{
	// Apply what the game thread changed since the last step. This only happens here, at the start of a step, and never
	// in the middle of one:
	// - the requested operational mode
	// - the extension set and the extension data
	// - the movement mixer
	// - the move registrations
	StepOperationalMode = GetOperationalMode();
	ApplyPendingExtensions();
	ApplyPendingMovementMixer();
	ProcessPendingRegistrations();

	// Stop here if the step is inactive and this simulation does not run while inactive. The step then only passes its
	// state through: no start state to prepare, no blackboard frame to record, and no extension calls.
	if (!IsStepActive() && !RunsStepWhileInactive())
	{
		return;
	}

	PrepareStartData(TimeStep, StartData);

	// Open the rollback blackboard frame for the whole step, so that the simulation and its extensions can use the
	// blackboard at any point during the step.
	RollbackBlackboard->BeginSimulationFrame(TimeStep);
	bStepFrameOpen = true;
	OnStepFrameOpened(TimeStep);

	// Call the extensions' OnPreStep before anything else reads the start state. Any change they make is what the step
	// starts from.
	if (FMoverDataCollection* StepOutputData = HasSimulationExtensions() ? GetStepAdditionalOutputData() : nullptr)
	{
		const FMoverSimContext SimContext = MakeSimContext();
		FMoverPreStepContext Context{ TimeStep, StartData.InputCmd, StartData.SyncState, StartData.AuxState, *StepOutputData, GetSimulationExtensionData(), SimContext };
		DispatchPreStep(Context);
	}
}

void UMoverSimulation::EndStep(const FMoverTimeStep& TimeStep, FMoverSyncState& SyncState, FMoverAuxStateContext& AuxState)
{
	if (!bStepFrameOpen)
	{
		return;
	}

	// Call the extensions' OnPostStep on the step's final state. The movement for this step is already done, so a write
	// here is first seen by the next step.
	if (FMoverDataCollection* StepOutputData = HasSimulationExtensions() ? GetStepAdditionalOutputData() : nullptr)
	{
		const FMoverSimContext SimContext = MakeSimContext();
		FMoverPostStepContext Context{ TimeStep, SyncState, AuxState, *StepOutputData, GetSimulationExtensionData(), SimContext };
		DispatchPostStep(Context);
	}

	RollbackBlackboard->EndSimulationFrame();
	bStepFrameOpen = false;
	OnStepFrameClosed(TimeStep);
}

void UMoverSimulation::SetPendingExtensions(TArray<TSharedRef<IMoverSimulationExtension>> InExtensions, const FMoverDataCollection& InExtensionData)
{
	// Destroy the old pending set only after releasing the lock.
	// Destroying it may drop the last reference to an extension, which runs the extension's destructor. That destructor
	// is user code, and it must not run while we hold RegistrationLock: garbage collection and the registry queries
	// take the same lock, so a destructor that waits on either one would deadlock.
	TOptional<TArray<TSharedRef<IMoverSimulationExtension>>> Replaced;
	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
		Replaced = MoveTemp(PendingExtensions);
		PendingExtensions.Emplace(MoveTemp(InExtensions));
		// Use assignment to deep-copy the collection. The copy constructor would share the struct instances with the
		// caller.
		PendingExtensionData = InExtensionData;
		bHasPendingExtensionData = true;
		bHasPendingExtensions.store(true, std::memory_order_release);
	}
}

void UMoverSimulation::ApplyPendingExtensions()
{
	// On most steps, nothing is pending. Check the flag first, so that those steps never take the lock.
	if (!bHasPendingExtensions.load(std::memory_order_acquire))
	{
		return;
	}

	// As in SetPendingExtensions, destroy the outgoing active set only after releasing the lock.
	TArray<TSharedRef<IMoverSimulationExtension>> Outgoing;
	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
		if (PendingExtensions.IsSet())
		{
			Outgoing = MoveTemp(ActiveExtensions);
			ActiveExtensions = MoveTemp(PendingExtensions.GetValue());
			PendingExtensions.Reset();
		}
		if (bHasPendingExtensionData)
		{
			ActiveExtensionData = PendingExtensionData;
			bHasPendingExtensionData = false;
		}
		bHasPendingExtensions.store(false, std::memory_order_release);
	}
}

void UMoverSimulation::SetPendingMovementMixer(TSharedPtr<FMovementMixer> InMixer)
{
	// As in SetPendingExtensions, destroy a replaced pending mixer only after releasing the lock.
	TSharedPtr<FMovementMixer> Replaced;
	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
		if (PendingMovementMixer.IsSet())
		{
			Replaced = MoveTemp(PendingMovementMixer.GetValue());
		}
		PendingMovementMixer.Emplace(MoveTemp(InMixer));
		bHasPendingMovementMixer.store(true, std::memory_order_release);
	}
}

void UMoverSimulation::ApplyPendingMovementMixer()
{
	if (!bHasPendingMovementMixer.load(std::memory_order_acquire))
	{
		return;
	}

	TSharedPtr<FMovementMixer> Outgoing;
	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
		if (PendingMovementMixer.IsSet())
		{
			Outgoing = MoveTemp(ActiveMovementMixer);
			ActiveMovementMixer = MoveTemp(PendingMovementMixer.GetValue());
			PendingMovementMixer.Reset();
		}
		bHasPendingMovementMixer.store(false, std::memory_order_release);
	}
}

FMovementMixer& UMoverSimulation::GetMovementMixer()
{
	return ActiveMovementMixer ? *ActiveMovementMixer : *DefaultMovementMixer;
}

void UMoverSimulation::ClearExtensions()
{
	// Only touch the pending set. A step may still be running on the simulation thread, because the async callback
	// keeps the backend alive for the whole step. That step reads ActiveExtensions and ActiveExtensionData without a
	// lock.
	// Staging an empty set releases the pending references right away. The active references are released when a step
	// applies the empty set, or when the simulation is destroyed.
	SetPendingExtensions({}, FMoverDataCollection());
}

void UMoverSimulation::DispatchPreStep(FMoverPreStepContext& Context) const
{
	for (const TSharedRef<IMoverSimulationExtension>& Extension : ActiveExtensions)
	{
		Extension->OnPreStep(Context);
	}
}

void UMoverSimulation::DispatchPostStep(FMoverPostStepContext& Context) const
{
	for (const TSharedRef<IMoverSimulationExtension>& Extension : ActiveExtensions)
	{
		Extension->OnPostStep(Context);
	}
}

void UMoverSimulation::ProcessPendingRegistrations()
{
	TArray<TObjectPtr<UMovementModifierLogic>> RegisteredModifierLogicObjects;
	TArray<TObjectPtr<UMovementModifierLogic>> UnregisteredModifierLogicObjects;

	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
		ApplyPendingMoveRegistrations();
		ApplyPendingModifierRegistrations(RegisteredModifierLogicObjects, UnregisteredModifierLogicObjects);
	}

	NotifyModifierRegistrationChanges(RegisteredModifierLogicObjects, UnregisteredModifierLogicObjects);
}

void UMoverSimulation::UnregisterAllModifierLogic()
{
	TArray<TObjectPtr<UMovementModifierLogic>> UnregisteredModifierLogicObjects;

	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);

		// Staged registrations never took effect, so they never got OnRegistered and get no OnUnregistered either.
		PendingModifierRegistrations.Reset();

		for (const TObjectPtr<UMovementModifierLogic>& RegisteredLogic : RegisteredModifierLogic)
		{
			if (RegisteredLogic)
			{
				UnregisteredModifierLogicObjects.Add(RegisteredLogic);
				RetiredModifierLogic.AddUnique(RegisteredLogic);
			}
		}

		RegisteredModifierLogic.Reset();
	}

	NotifyModifierRegistrationChanges({}, UnregisteredModifierLogicObjects);
}

void UMoverSimulation::NotifyModifierRegistrationChanges(TConstArrayView<TObjectPtr<UMovementModifierLogic>> RegisteredLogicObjects, TConstArrayView<TObjectPtr<UMovementModifierLogic>> UnregisteredLogicObjects)
{
	if (RegisteredLogicObjects.IsEmpty() && UnregisteredLogicObjects.IsEmpty())
	{
		return;
	}

	// Callbacks run outside the lock: the lock isn't reentrant, and logic may query the registry from them.
	FMoverSimContext SimContext;
	SimContext.Simulation = this;
	SimContext.Blackboard = GetRollbackBlackboardSimWrapper();
	const FInstancedMovementModifierRegistrationParams RegistrationParams{ SimContext };

	for (const TObjectPtr<UMovementModifierLogic>& UnregisteredLogic : UnregisteredLogicObjects)
	{
		// Teardown can run from BeginDestroy, when logic destroyed in the same GC pass is already unreachable.
		if (UnregisteredLogic && !UnregisteredLogic->IsUnreachable())
		{
			UnregisteredLogic->OnUnregistered(RegistrationParams);
		}
	}

	for (const TObjectPtr<UMovementModifierLogic>& RegisteredLogic : RegisteredLogicObjects)
	{
		RegisteredLogic->OnRegistered(RegistrationParams);
	}
}

void UMoverSimulation::ApplyPendingMoveRegistrations()
{
	if (PendingMoveRegistrations.IsEmpty())
	{
		return;
	}

	// Null entries are logic that GC has cleared, so prune them while we're here.
	RegisteredMoves.RemoveAll([](const TObjectPtr<ULayeredMoveLogic>& RegisteredMove)
		{
			return RegisteredMove == nullptr;
		});

	// Logic registered in this batch. Nothing can have bound to it yet, so unregistering it in the same batch needn't retire it.
	TArray<ULayeredMoveLogic*, TInlineAllocator<4>> RegisteredThisBatch;

	for (const FPendingMoveRegistration& PendingRegistration : PendingMoveRegistrations)
	{
		const UClass* PendingClass = PendingRegistration.MoveLogicClass.Get();
		auto IsPendingClass = [PendingClass](const TObjectPtr<ULayeredMoveLogic>& RegisteredMove)
			{
				return RegisteredMove->GetClass() == PendingClass;
			};

		if (PendingRegistration.bIsRegistration)
		{
			if (!PendingRegistration.MoveLogicObject)
			{
				UE_LOGF(LogMover, Warning, "%ls: layered move logic %ls was destroyed before its registration was processed. The registration is ignored.",
					*GetNameSafe(GetOuter()),
					*GetNameSafe(PendingClass));

				continue;
			}

			// Keep the existing logic: active moves and sync state history may already point at it.
			if (RegisteredMoves.ContainsByPredicate(IsPendingClass))
			{
				UE_LOGF(LogMover, Warning, "%ls: layered move logic %ls was registered while logic of that class was already registered. The duplicate registration is ignored.",
					*GetNameSafe(GetOuter()),
					*GetNameSafe(PendingClass));

				continue;
			}

			RegisteredMoves.Add(PendingRegistration.MoveLogicObject);
			RetiredMoves.Remove(PendingRegistration.MoveLogicObject);
			RegisteredThisBatch.Add(PendingRegistration.MoveLogicObject);
		}
		else
		{
			// Active moves and sync state history may still point at the removed logic, so it's retired rather than released.
			for (const TObjectPtr<ULayeredMoveLogic>& RegisteredMove : RegisteredMoves)
			{
				if (IsPendingClass(RegisteredMove) && RegisteredThisBatch.Remove(RegisteredMove) == 0)
				{
					RetiredMoves.AddUnique(RegisteredMove);
				}
			}

			RegisteredMoves.RemoveAll(IsPendingClass);
		}
	}

	PendingMoveRegistrations.Reset();
}

void UMoverSimulation::ApplyPendingModifierRegistrations(TArray<TObjectPtr<UMovementModifierLogic>>& OutRegistered, TArray<TObjectPtr<UMovementModifierLogic>>& OutUnregistered)
{
	if (PendingModifierRegistrations.IsEmpty())
	{
		return;
	}

	// Null entries are logic that GC has cleared, so prune them while we're here.
	RegisteredModifierLogic.RemoveAll([](const TObjectPtr<UMovementModifierLogic>& RegisteredLogic)
		{
			return RegisteredLogic == nullptr;
		});

	for (const FPendingModifierRegistration& PendingRegistration : PendingModifierRegistrations)
	{
		const UClass* PendingClass = PendingRegistration.LogicClass.Get();
		const int32 ExistingIndex = RegisteredModifierLogic.IndexOfByPredicate([PendingClass](const TObjectPtr<UMovementModifierLogic>& RegisteredLogic)
			{
				return RegisteredLogic->GetClass() == PendingClass;
			});

		if (!PendingRegistration.bIsRegistration)
		{
			if (ExistingIndex != INDEX_NONE)
			{
				UMovementModifierLogic* RemovedLogic = RegisteredModifierLogic[ExistingIndex];
				RegisteredModifierLogic.RemoveAt(ExistingIndex);

				// A registration and unregistration staged in the same batch cancel out, so neither callback fires, and the logic
				// isn't retired since nothing can have bound to it. Otherwise it's retired rather than released, as in
				// ApplyPendingMoveRegistrations.
				if (OutRegistered.Remove(RemovedLogic) == 0)
				{
					OutUnregistered.Add(RemovedLogic);
					RetiredModifierLogic.AddUnique(RemovedLogic);
				}
			}

			continue;
		}

		if (!PendingRegistration.LogicObject)
		{
			UE_LOGF(LogMover, Warning, "%ls: instanced movement modifier logic %ls was destroyed before its registration was processed. The registration is ignored.",
				*GetNameSafe(GetOuter()),
				*GetNameSafe(PendingClass));

			continue;
		}

		// Keep the existing logic: active modifiers and sync state history may already point at it.
		if (ExistingIndex != INDEX_NONE)
		{
			UE_LOGF(LogMover, Warning, "%ls: instanced movement modifier logic %ls was registered while logic of that class was already registered. The duplicate registration is ignored.",
				*GetNameSafe(GetOuter()),
				*GetNameSafe(PendingClass));

			continue;
		}

		RegisteredModifierLogic.Add(PendingRegistration.LogicObject);
		RetiredModifierLogic.Remove(PendingRegistration.LogicObject);
		OutRegistered.Add(PendingRegistration.LogicObject);
	}

	PendingModifierRegistrations.Reset();
}

// -----------------------------------------------------------------------------
// Simulation-level locked queue implementations
// -----------------------------------------------------------------------------

void UMoverSimulation::QueueLayeredMove(const FScheduledLayeredMove& Move)
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	QueuedLayeredMoves.Add(Move);
}

void UMoverSimulation::QueueInstantMovementEffect(const FScheduledInstantMovementEffect& Effect)
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	QueuedInstantMovementEffects.Add(Effect);
}

void UMoverSimulation::QueueInstantMovementEffect_Internal(const FMoverTimeStep& TimeStep, TSharedPtr<FInstantMovementEffect> Effect)
{
	// Scheduled for this substep. There is no backend here to ask whether time advances in fixed frames, so a valid frame number
	// stands in for it.
	const FMoverTime Now(TimeStep.ServerFrame, TimeStep.BaseSimTimeMs);
	const bool bIsFixedDt = TimeStep.ServerFrame != INDEX_NONE;
	QueueInstantMovementEffect(FScheduledInstantMovementEffect(FMoverSchedulingInfo(Now, Now, bIsFixedDt), MoveTemp(Effect)));
}

void UMoverSimulation::QueueLayeredMoveInstance(TSharedPtr<FLayeredMoveInstance> MoveInstance)
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	QueuedLayeredMoveInstances.Add(MoveInstance);
}

TArray<FScheduledLayeredMove> UMoverSimulation::ConsumeQueuedLayeredMoves()
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	return MoveTemp(QueuedLayeredMoves);
}

TArray<FScheduledInstantMovementEffect> UMoverSimulation::ConsumeQueuedInstantMovementEffects()
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	return MoveTemp(QueuedInstantMovementEffects);
}

TArray<TSharedPtr<FLayeredMoveInstance>> UMoverSimulation::ConsumeQueuedLayeredMoveInstances()
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	return MoveTemp(QueuedLayeredMoveInstances);
}

FMoverInstanceHandle UMoverSimulation::QueueInstancedMovementModifier(const FQueueInstancedMovementModifierParams& Params)
{
	const TSharedPtr<FMovementModifierInstance> Modifier = MakeInstancedMovementModifier(Params);
	if (!Modifier.IsValid())
	{
		return FMoverInstanceHandle();
	}

	const FMoverInstanceHandle NewHandle = Modifier->GetHandle();
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	QueuedInstancedMovementModifiers.Add(Modifier);
	return NewHandle;
}

TSharedPtr<FMovementModifierInstance> UMoverSimulation::MakeInstancedMovementModifier(const FQueueInstancedMovementModifierParams& Params) const
{
	// Reachable from gameplay code, so a malformed request is rejected with a logged error rather than an assert.
	if (!Params.LogicClass)
	{
		UE_LOGF(LogMover, Error, "%ls: an instanced movement modifier request requires a logic class. Request rejected.", *GetNameSafe(GetOuter()));
		return nullptr;
	}

	// The simulation binds the activation to this same object, so its data type (which may differ from its class default
	// object's) decides the data to validate or create.
	const UMovementModifierLogic* FoundLogic = FindRegisteredModifierLogicObject(Params.LogicClass);
	if (!FoundLogic)
	{
		UE_LOGF(LogMover, Error, "%ls: instanced movement modifier logic %ls is not registered. Request rejected.",
			*GetNameSafe(GetOuter()),
			*Params.LogicClass->GetName());

		return nullptr;
	}

	if (!CanRunModifierLogic(*FoundLogic))
	{
		UE_LOGF(LogMover, Error, "%ls: this simulation can't run instanced movement modifier logic %ls (for example, it ticks off the game thread and the logic doesn't support async execution). Request rejected.",
			*GetNameSafe(GetOuter()),
			*FoundLogic->GetClass()->GetName());

		return nullptr;
	}

	const UScriptStruct* ExpectedDataType = FoundLogic->GetInstancedDataType();
	TSharedPtr<FMovementModifierInstancedData> InstanceData;
	if (Params.InstanceData.IsValid())
	{
		// Cloned so the caller can't mutate data the simulation thread will own. Validated after cloning, since a subtype
		// that doesn't override Clone produces its parent type.
		InstanceData = MakeShareable(Params.InstanceData->Clone());
		if (!InstanceData.IsValid())
		{
			UE_LOGF(LogMover, Error, "%ls: Clone() of instance data (%ls) returned null. Request rejected.",
				*GetNameSafe(GetOuter()),
				*GetNameSafe(Params.InstanceData->GetScriptStruct()));

			return nullptr;
		}

		const UScriptStruct* SuppliedDataType = InstanceData->GetScriptStruct();
		if (!FoundLogic->IsCompatibleDataType(SuppliedDataType))
		{
			UE_LOGF(LogMover, Error, "%ls: instance data (%ls) is not compatible with the data type (%ls) expected by modifier logic %ls. Request rejected.",
				*GetNameSafe(GetOuter()),
				*GetNameSafe(SuppliedDataType),
				*GetNameSafe(ExpectedDataType),
				*FoundLogic->GetClass()->GetName());

			return nullptr;
		}

		// A new activation is stamped when it starts. Data copied from a running activation (e.g. Get Active Modifier Data) still
		// carries that activation's start time, which would make the new one look already started: ending early and dropping its
		// first-substep preferred mode.
		InstanceData->StartSimTimeMs = FMovementModifierInstancedData().StartSimTimeMs;
	}
	else
	{
		InstanceData = FMovementModifierInstancedData::MakeDefaultInstance(ExpectedDataType);
		if (!InstanceData.IsValid())
		{
			UE_LOGF(LogMover, Error, "%ls: could not create default instance data of type (%ls) for modifier logic %ls. Request rejected.",
				*GetNameSafe(GetOuter()),
				*GetNameSafe(ExpectedDataType),
				*FoundLogic->GetClass()->GetName());

			return nullptr;
		}
	}

	// By class: the simulation binds the activation to its registered logic when it takes the request.
	const TSharedPtr<FMovementModifierInstance> Modifier = MakeShared<FMovementModifierInstance>(InstanceData.ToSharedRef(), FoundLogic->GetClass());
	Modifier->SetHandle(FMoverInstanceHandle::Generate());
	return Modifier;
}

TArray<TSharedPtr<FMovementModifierInstance>> UMoverSimulation::ConsumeQueuedInstancedMovementModifiers()
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	return MoveTemp(QueuedInstancedMovementModifiers);
}

TArray<TSharedPtr<FMovementModifierInstance>> UMoverSimulation::ConsumeQueuedInstancedMovementModifiers(TArray<TPair<FGameplayTag, bool>>& OutTagCancellations)
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	OutTagCancellations = MoveTemp(QueuedInstancedModifierTagCancellations);
	return MoveTemp(QueuedInstancedMovementModifiers);
}

void UMoverSimulation::CancelInstancedMovementModifier(const FMoverInstanceHandle& Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}

	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	const int32 NumRemoved = QueuedInstancedMovementModifiers.RemoveAll([&Handle](const TSharedPtr<FMovementModifierInstance>& Modifier)
		{
			return Modifier.IsValid() && Modifier->GetHandle() == Handle;
		});

	if (NumRemoved == 0)
	{
		QueuedInstancedModifierCancellations.AddUnique(Handle);
	}
}

TArray<FMoverInstanceHandle> UMoverSimulation::ConsumeQueuedInstancedModifierCancellations()
{
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	return MoveTemp(QueuedInstancedModifierCancellations);
}

bool UMoverSimulation::HasQueuedInstancedMovementModifierWithTag(FGameplayTag TagToMatch, bool bExactMatch) const
{
	return !FindQueuedInstancedModifiersWithTag(TagToMatch, bExactMatch).IsEmpty();
}

void UMoverSimulation::CancelQueuedInstancedMovementModifiersWithTag(FGameplayTag TagToCancel, bool bExactMatch)
{
	const TArray<TSharedPtr<FMovementModifierInstance>> MatchingModifiers = FindQueuedInstancedModifiersWithTag(TagToCancel, bExactMatch);
	if (MatchingModifiers.IsEmpty())
	{
		return;
	}

	// Removed by identity: anything the simulation drained since the search is no longer queued, and is left to the
	// simulation's tag cancellation of active features.
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	QueuedInstancedMovementModifiers.RemoveAll([&MatchingModifiers](const TSharedPtr<FMovementModifierInstance>& Modifier)
		{
			return MatchingModifiers.Contains(Modifier);
		});
}

void UMoverSimulation::CancelInstancedMovementModifiersWithTag(FGameplayTag TagToCancel, bool bExactMatch)
{
	const TArray<TSharedPtr<FMovementModifierInstance>> MatchingModifiers = FindQueuedInstancedModifiersWithTag(TagToCancel, bExactMatch);

	// Dropping the matches and recording the request under one lock, which the simulation also holds while consuming both, orders the
	// request against the activations: one consumed with it was queued after it. A match drained since the search is consumed before
	// the request, so it's active when the request applies.
	UE::TRWScopeLock Lock(SimQueueLock, SLT_Write);
	if (!MatchingModifiers.IsEmpty())
	{
		QueuedInstancedMovementModifiers.RemoveAll([&MatchingModifiers](const TSharedPtr<FMovementModifierInstance>& Modifier)
			{
				return MatchingModifiers.Contains(Modifier);
			});
	}

	QueuedInstancedModifierTagCancellations.Add(TPair<FGameplayTag, bool>(TagToCancel, bExactMatch));
}

TArray<TSharedPtr<FMovementModifierInstance>> UMoverSimulation::FindQueuedInstancedModifiersWithTag(FGameplayTag TagToMatch, bool bExactMatch) const
{
	TArray<TSharedPtr<FMovementModifierInstance>> QueuedModifiers;
	{
		UE::TRWScopeLock Lock(SimQueueLock, SLT_ReadOnly);
		QueuedModifiers = QueuedInstancedMovementModifiers;
	}

	// Pair each activation with the logic it will be bound to. The tag queries run after the lock is released, since they
	// call into logic code.
	// TODO: Known limitation: once SimQueueLock is released, a simulation ticking on another thread can drain these activations
	// and bind or activate them (writing their logic and data) while the reads below run. Fix by snapshotting each activation's
	// logic class and a Clone() of its data under the lock and querying the snapshots, returning the originals only as identities.
	// Holding the lock across the queries instead would run logic code under it and risk deadlock.
	TArray<TPair<TSharedPtr<FMovementModifierInstance>, const UMovementModifierLogic*>> ModifiersWithLogic;
	{
		UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);
		for (const TSharedPtr<FMovementModifierInstance>& Modifier : QueuedModifiers)
		{
			if (Modifier.IsValid())
			{
				if (const UMovementModifierLogic* Logic = FindRegisteredModifierObjectOfExactClass(Modifier->GetLogicClass()))
				{
					ModifiersWithLogic.Emplace(Modifier, Logic);
				}
			}
		}
	}

	TArray<TSharedPtr<FMovementModifierInstance>> MatchingModifiers;
	for (const TPair<TSharedPtr<FMovementModifierInstance>, const UMovementModifierLogic*>& ModifierWithLogic : ModifiersWithLogic)
	{
		const FMovementModifierInstancedData* Data = ModifierWithLogic.Key->GetData();
		const UMovementModifierLogic* Logic = ModifierWithLogic.Value;
		if (Data && Logic->IsCompatibleDataType(Data->GetScriptStruct()) && Logic->HasGameplayTag(*Data, TagToMatch, bExactMatch))
		{
			MatchingModifiers.Add(ModifierWithLogic.Key);
		}
	}

	return MatchingModifiers;
}

// -----------------------------------------------------------------------------
// Layered move logic registry
// -----------------------------------------------------------------------------

void UMoverSimulation::RegisterMoveLogicObject(ULayeredMoveLogic* MoveLogicObject)
{
	if (!ensure(MoveLogicObject))
	{
		return;
	}

	UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
	PendingMoveRegistrations.Add({ MoveLogicObject, MoveLogicObject->GetClass(), /*bIsRegistration*/ true });
}

void UMoverSimulation::UnregisterMoveLogicClass(TSubclassOf<ULayeredMoveLogic> MoveLogicClass)
{
	if (!MoveLogicClass)
	{
		return;
	}

	UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
	PendingMoveRegistrations.Add({ nullptr, MoveLogicClass.Get(), /*bIsRegistration*/ false });
}

bool UMoverSimulation::IsMoveLogicClassRegistered(TSubclassOf<ULayeredMoveLogic> MoveLogicClass) const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);
	return FindRegisteredObjectOfExactClass(MoveLogicClass) != nullptr;
}

const ULayeredMoveLogic* UMoverSimulation::FindRegisteredMoveLogicObject(TSubclassOf<ULayeredMoveLogic> RequestedClass) const
{
	if (!RequestedClass)
	{
		return nullptr;
	}

	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);

	// Registered logic keeps its place unless a staged change replaces it.
	for (const TObjectPtr<ULayeredMoveLogic>& RegisteredMove : RegisteredMoves)
	{
		if (RegisteredMove
			&& RegisteredMove->GetClass()->IsChildOf(RequestedClass)
			&& FindRegisteredObjectOfExactClass(RegisteredMove->GetClass()) == RegisteredMove)
		{
			return RegisteredMove;
		}
	}

	// Then staged registrations that take effect, in the order they were made.
	for (const FPendingMoveRegistration& PendingRegistration : PendingMoveRegistrations)
	{
		const UClass* PendingClass = PendingRegistration.MoveLogicClass.Get();
		if (PendingRegistration.bIsRegistration
			&& PendingRegistration.MoveLogicObject
			&& PendingClass->IsChildOf(RequestedClass)
			&& FindRegisteredObjectOfExactClass(PendingClass) == PendingRegistration.MoveLogicObject)
		{
			return PendingRegistration.MoveLogicObject;
		}
	}

	return nullptr;
}

ULayeredMoveLogic* UMoverSimulation::FindRegisteredObjectOfExactClass(const UClass* MoveLogicClass) const
{
	ULayeredMoveLogic* RegisteredObject = nullptr;
	for (const TObjectPtr<ULayeredMoveLogic>& RegisteredMove : RegisteredMoves)
	{
		if (RegisteredMove && (RegisteredMove->GetClass() == MoveLogicClass))
		{
			RegisteredObject = RegisteredMove;
			break;
		}
	}

	// Apply staged changes the same way ProcessPendingRegistrations will: a duplicate registration is ignored, as is one
	// whose object was destroyed, and an unregistration removes whatever is registered.
	for (const FPendingMoveRegistration& PendingRegistration : PendingMoveRegistrations)
	{
		if (PendingRegistration.MoveLogicClass.Get() != MoveLogicClass)
		{
			continue;
		}

		if (PendingRegistration.bIsRegistration)
		{
			if (!RegisteredObject)
			{
				RegisteredObject = PendingRegistration.MoveLogicObject;
			}
		}
		else
		{
			RegisteredObject = nullptr;
		}
	}

	return RegisteredObject;
}

TArray<TSubclassOf<ULayeredMoveLogic>> UMoverSimulation::GetRegisteredMoveLogicClasses() const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);

	TArray<TSubclassOf<ULayeredMoveLogic>> RegisteredClasses;
	CollectRegisteredMoveLogicClasses(RegisteredClasses);
	return RegisteredClasses;
}

void UMoverSimulation::ReadRegisteredMoveLogicObjects(TFunctionRef<void(const TArray<TObjectPtr<ULayeredMoveLogic>>&)> Func) const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);
	Func(RegisteredMoves);
}

TArray<TObjectPtr<ULayeredMoveLogic>> UMoverSimulation::CopyRegisteredMoveLogicObjects() const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);

	TArray<TObjectPtr<ULayeredMoveLogic>> RegisteredObjects;
	CollectRegisteredMoveLogicObjects(RegisteredObjects);
	return RegisteredObjects;
}

void UMoverSimulation::CollectRegisteredMoveLogicObjects(TArray<TObjectPtr<ULayeredMoveLogic>>& OutMoveLogicObjects) const
{
	OutMoveLogicObjects.Reset();

	for (const TObjectPtr<ULayeredMoveLogic>& RegisteredMove : RegisteredMoves)
	{
		if (RegisteredMove)
		{
			OutMoveLogicObjects.Add(RegisteredMove);
		}
	}

	// Apply staged changes the same way ProcessPendingRegistrations will: duplicates are ignored, removals take effect in order.
	for (const FPendingMoveRegistration& PendingRegistration : PendingMoveRegistrations)
	{
		const UClass* PendingClass = PendingRegistration.MoveLogicClass.Get();
		const int32 ExistingIndex = OutMoveLogicObjects.IndexOfByPredicate([PendingClass](const TObjectPtr<ULayeredMoveLogic>& MoveLogicObject)
			{
				return MoveLogicObject->GetClass() == PendingClass;
			});

		if (PendingRegistration.bIsRegistration)
		{
			if (PendingRegistration.MoveLogicObject && ExistingIndex == INDEX_NONE)
			{
				OutMoveLogicObjects.Add(PendingRegistration.MoveLogicObject);
			}
		}
		else if (ExistingIndex != INDEX_NONE)
		{
			OutMoveLogicObjects.RemoveAt(ExistingIndex);
		}
	}
}

void UMoverSimulation::CollectRegisteredMoveLogicClasses(TArray<TSubclassOf<ULayeredMoveLogic>>& OutMoveLogicClasses) const
{
	TArray<TObjectPtr<ULayeredMoveLogic>> RegisteredObjects;
	CollectRegisteredMoveLogicObjects(RegisteredObjects);

	OutMoveLogicClasses.Reset(RegisteredObjects.Num());
	for (const TObjectPtr<ULayeredMoveLogic>& MoveLogicObject : RegisteredObjects)
	{
		OutMoveLogicClasses.Add(MoveLogicObject->GetClass());
	}
}

// -----------------------------------------------------------------------------
// Instanced movement modifier logic registry
// -----------------------------------------------------------------------------

void UMoverSimulation::RegisterModifierLogicObject(UMovementModifierLogic* LogicObject)
{
	if (!ensure(LogicObject))
	{
		return;
	}

	// Registration callbacks run on the simulation thread, so logic the simulation can't run mustn't be registered either.
	if (!CanRunModifierLogic(*LogicObject))
	{
		UE_LOGF(LogMover, Warning, "%ls: this simulation can't run instanced movement modifier logic %ls (for example, it ticks off the game thread and the logic doesn't support async execution). Registration ignored.",
			*GetNameSafe(GetOuter()),
			*LogicObject->GetClass()->GetName());

		return;
	}

	UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
	PendingModifierRegistrations.Add({ LogicObject, LogicObject->GetClass(), /*bIsRegistration*/ true });
}

void UMoverSimulation::UnregisterModifierLogicClass(TSubclassOf<UMovementModifierLogic> LogicClass)
{
	if (!LogicClass)
	{
		return;
	}

	UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);
	PendingModifierRegistrations.Add({ nullptr, LogicClass.Get(), /*bIsRegistration*/ false });
}

void UMoverSimulation::ReadRegisteredModifierLogicObjects(TFunctionRef<void(const TArray<TObjectPtr<UMovementModifierLogic>>&)> Func) const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);
	Func(RegisteredModifierLogic);
}

bool UMoverSimulation::IsModifierLogicClassRegistered(TSubclassOf<UMovementModifierLogic> LogicClass) const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);
	return FindRegisteredModifierObjectOfExactClass(LogicClass) != nullptr;
}

const UMovementModifierLogic* UMoverSimulation::FindRegisteredModifierLogicObject(TSubclassOf<UMovementModifierLogic> RequestedClass) const
{
	if (!RequestedClass)
	{
		return nullptr;
	}

	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);

	// Exact class only, matching how logic is registered: one object per class. A registered subclass (e.g. a Blueprint
	// extending native logic) never stands in for its parent.
	return FindRegisteredModifierObjectOfExactClass(RequestedClass);
}

void UMoverSimulation::RegisterMissingModifierLogicObjects(TConstArrayView<TObjectPtr<UMovementModifierLogic>> LogicObjects)
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_Write);

	for (const TObjectPtr<UMovementModifierLogic>& LogicObject : LogicObjects)
	{
		if (!LogicObject || FindRegisteredModifierObjectOfExactClass(LogicObject->GetClass()))
		{
			continue;
		}

		if (!CanRunModifierLogic(*LogicObject))
		{
			UE_LOGF(LogMover, Warning, "%ls: this simulation can't run instanced movement modifier logic %ls, so it isn't carried over.",
				*GetNameSafe(GetOuter()),
				*LogicObject->GetClass()->GetName());

			continue;
		}

		PendingModifierRegistrations.Add({ LogicObject, LogicObject->GetClass(), /*bIsRegistration*/ true });
	}
}

TArray<TObjectPtr<UMovementModifierLogic>> UMoverSimulation::CopyRegisteredModifierLogicObjects() const
{
	UE::TRWScopeLock Lock(RegistrationLock, SLT_ReadOnly);

	TArray<TObjectPtr<UMovementModifierLogic>> RegisteredObjects;
	CollectRegisteredModifierLogicObjects(RegisteredObjects);
	return RegisteredObjects;
}

UMovementModifierLogic* UMoverSimulation::FindRegisteredModifierObjectOfExactClass(const UClass* LogicClass) const
{
	TArray<TObjectPtr<UMovementModifierLogic>> EffectiveLogicObjects;
	CollectRegisteredModifierLogicObjects(EffectiveLogicObjects);

	const TObjectPtr<UMovementModifierLogic>* Found = EffectiveLogicObjects.FindByPredicate([LogicClass](const TObjectPtr<UMovementModifierLogic>& LogicObject)
		{
			return LogicObject->GetClass() == LogicClass;
		});

	return Found ? Found->Get() : nullptr;
}

void UMoverSimulation::CollectRegisteredModifierLogicObjects(TArray<TObjectPtr<UMovementModifierLogic>>& OutLogicObjects) const
{
	OutLogicObjects.Reset();

	for (const TObjectPtr<UMovementModifierLogic>& RegisteredLogic : RegisteredModifierLogic)
	{
		if (RegisteredLogic)
		{
			OutLogicObjects.Add(RegisteredLogic);
		}
	}

	// Apply staged changes the same way ApplyPendingModifierRegistrations will: duplicates and destroyed objects are ignored,
	// removals take effect in order.
	for (const FPendingModifierRegistration& PendingRegistration : PendingModifierRegistrations)
	{
		const UClass* PendingClass = PendingRegistration.LogicClass.Get();
		const int32 ExistingIndex = OutLogicObjects.IndexOfByPredicate([PendingClass](const TObjectPtr<UMovementModifierLogic>& LogicObject)
			{
				return LogicObject->GetClass() == PendingClass;
			});

		if (PendingRegistration.bIsRegistration)
		{
			if (PendingRegistration.LogicObject && ExistingIndex == INDEX_NONE)
			{
				OutLogicObjects.Add(PendingRegistration.LogicObject);
			}
		}
		else if (ExistingIndex != INDEX_NONE)
		{
			OutLogicObjects.RemoveAt(ExistingIndex);
		}
	}
}

// -----------------------------------------------------------------------------
// Simulation event system
// -----------------------------------------------------------------------------

void UMoverSimulation::AddEvent(TSharedPtr<FMoverSimulationEventData> Event)
{
	SimEvents.Add(Event);
	if (const FMoverSimulationEventData* EventData = Event.Get())
	{
		ProcessSimulationEvent(*EventData);
	}
}

const TArray<TSharedPtr<FMoverSimulationEventData>>& UMoverSimulation::GetEvents() const
{
	return SimEvents;
}

TArray<TSharedPtr<FMoverSimulationEventData>> UMoverSimulation::ConsumeEvents()
{
	// Moving the array leaves SimEvents empty, draining the accumulator for the next tick.
	return MoveTemp(SimEvents);
}

