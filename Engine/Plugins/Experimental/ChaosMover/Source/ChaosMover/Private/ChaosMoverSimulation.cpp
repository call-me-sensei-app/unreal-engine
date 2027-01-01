// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosMover/ChaosMoverSimulation.h"
#include "Blueprint/BlueprintExceptionInfo.h"

#include "Chaos/ChaosEngineInterface.h"
#include "Chaos/PBDRigidsEvolutionGBF.h"
#include "Chaos/Character/CharacterGroundConstraint.h"
#include "Chaos/Character/CharacterGroundConstraintContainer.h"
#include "Chaos/ContactModification.h"
#include "Chaos/KinematicTargets.h"
#include "Chaos/PBDJointConstraintData.h"
#include "Chaos/PhysicsObjectInternalInterface.h"
#include "Chaos/ResimConsoleVariables.h"
#include "ChaosMover/ChaosMovementMode.h"
#include "ChaosMover/ChaosCompositeMovementMode.h"
#include "ChaosMover/ChaosMovementModeTransition.h"
#include "ChaosMover/ChaosMoverConsoleVariables.h"
#include "ChaosMover/ChaosMoverLog.h"
#include "ChaosMover/ChaosMoverSimulationTypes.h"
#include "ChaosMover/Character/ChaosCharacterInputs.h"
#include "ChaosMover/PathedMovement/ChaosPathedMovementTypes.h"
#include "ChaosMover/Utilities/ChaosGroundMovementUtils.h"
#include "ChaosMover/Utilities/ChaosMoverQueryUtils.h"
#include "DefaultMovementSet/CharacterMoverSimulationTypes.h"
#include "DefaultMovementSet/MoverMontageSimulationTypes.h"
#include "DefaultMovementSet/LayeredMoves/MontageStateProvider.h"
#include "DefaultMovementSet/MovementModifiers/MontageStateProviderInterface.h"
#include "Engine/World.h"
#include "Framework/Threading.h"
#include "MoveLibrary/FloorQueryUtils.h"
#include "MoveLibrary/MoverGameplayTagUtils.h"
#include "MoveLibrary/MoverBlackboard.h"
#include "MoveLibrary/RollbackBlackboard.h"
#include "MoveLibrary/WaterMovementUtils.h"
#include "MovementModeStateMachine.h"
#include "MoverSimulationTypes.h"
#include "MoverWildcardThunkUtils.h"
#include "PBDRigidsSolver.h"
#include "Physics/NetworkPhysicsComponent.h"
#include "Physics/Experimental/PhysScene_Chaos.h"
#include "Physics/NetworkPhysicsComponent.h"
#include "PhysicsEngine/PhysicsObjectExternalInterface.h"
#include "PhysicsProxy/CharacterGroundConstraintProxy.h"
#include "UObject/UObjectGlobals.h"
#include "Chaos/GeometryParticles.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "MoverGameplayTagLog.h"
#include "ChaosMover/ChaosMoverActionTypes.h"
#include "Character/ChaosCharacterSimUtils.h"
#include "Backends/ChaosMoverSubsystem.h"
#include "Runtime/Experimental/Chaos/Private/Chaos/PhysicsObjectInternal.h"

#if WITH_CHAOS_VISUAL_DEBUGGER
#include "ChaosVisualDebugger/ChaosVisualDebuggerTrace.h"
#include "ChaosVisualDebugger/MoverCVDRuntimeTrace.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(ChaosMoverSimulation)

#define LOCTEXT_NAMESPACE "ChaosMoverSimulation"

UChaosMoverSimulation::UChaosMoverSimulation()
{
}

const FMoverDataCollection& UChaosMoverSimulation::GetLocalSimInput() const
{
	return LocalSimInput;
}

FMoverDataCollection& UChaosMoverSimulation::GetLocalSimInput_Mutable()
{
	// Only the Gameplay Thread is allowed to write to the local simulation input data collection
	Chaos::EnsureIsInGameThreadContext();

	return LocalSimInput;
}

FMoverDataCollection& UChaosMoverSimulation::GetDebugSimData()
{
	return DebugSimData;
}

TWeakObjectPtr<const UBaseMovementMode> UChaosMoverSimulation::GetCurrentMovementMode() const
{
	return StateMachine.GetCurrentMode();
}

TWeakObjectPtr<const UBaseMovementMode> UChaosMoverSimulation::FindMovementModeByName(const FName& Name) const
{
	return StateMachine.FindMovementMode(Name);
}

TWeakObjectPtr<UBaseMovementMode> UChaosMoverSimulation::GetCurrentMovementMode_Mutable()
{
	return StateMachine.GetCurrentMode();
}

TWeakObjectPtr<UBaseMovementMode> UChaosMoverSimulation::FindMovementModeByName_Mutable(const FName& Name)
{
	return StateMachine.FindMovementMode_Mutable(Name);
}

void UChaosMoverSimulation::QueueNextMovementMode(FName ModeName)
{
	StateMachine.QueueNextMode(ModeName);
}

bool UChaosMoverSimulation::HasMovementMode(const FName& Name) const
{
	return StateMachine.FindMovementMode(Name) != nullptr;
}

void UChaosMoverSimulation::ApplyNetInputData(const FMoverInputCmdContext& InNetInputCmd)
{
	NetInputCmd = InNetInputCmd;
	bInputCmdOverridden = true;
}

void UChaosMoverSimulation::BuildNetInputData(FMoverInputCmdContext& OutNetInputCmd) const
{
	OutNetInputCmd = NetInputCmd;
}

void UChaosMoverSimulation::ApplyNetStateData(const FMoverSyncState& InNetSyncState)
{
	NetSyncState = InNetSyncState;
	bSyncStateOverridden = true;
}

void UChaosMoverSimulation::BuildNetStateData(FMoverSyncState& OutNetSyncState) const
{
	OutNetSyncState = CurrentState.SyncState;
}

void UChaosMoverSimulation::Init(const FInitParams& InitParams)
{
	// Only the Gameplay Thread is allowed to Init the chaos mover simulation
	Chaos::EnsureIsInGameThreadContext();

	CharacterGroundConstraintHandle = InitParams.CharacterGroundConstraintHandle;
	ActuationConstraintHandle = InitParams.ActuationConstraintHandle;
	ActuationConstraintEndPointParticleHandle = InitParams.ActuationConstraintEndPointParticleHandle;
	PhysicsObject = InitParams.PhysicsObject;
	ControlledParticleProxyHandle.Set(Chaos::FPhysicsObjectInterface::GetProxy({ &PhysicsObject, 1 }));
	Solver = InitParams.Solver;
	World = InitParams.World;
	bIsUsingAsyncPhysics = InitParams.bIsUsingAsyncPhysics;

	CurrentState.SyncState = InitParams.InitialSyncState;

	OwnerLocalRole = InitParams.OwnerLocalRole;
	OwnerActorName = InitParams.OwnerActorName;
	StateMachine.SetOwnerActorName(InitParams.OwnerActorName);
	StateMachine.SetOwnerActorLocalNetRole(OwnerLocalRole);
	LastPhysicsRepModeToRestore = InitParams.InitialPhysicsRepMode;

	// Set the pathed movement basis to the initial location of the controlled particle
	// We set this up before state machine init so the pathed movement modes have a pathed movement basis to work with on registration
	FTransform NewMovementBasisTransform(InitParams.TransformOnInit.GetRotation(), InitParams.TransformOnInit.GetLocation());
	SetMovementBasisTransform(NewMovementBasisTransform);

	UE::ChaosMover::FMoverStateMachine::FInitParams StateMachineInitParams;
	StateMachineInitParams.ImmediateMovementModeTransition = InitParams.ImmediateModeTransition;
	StateMachineInitParams.NullMovementMode = InitParams.NullMovementMode;
	StateMachineInitParams.Simulation = this;
	StateMachine.Init(StateMachineInitParams);

	for (const TPair<FName, TWeakObjectPtr<UBaseMovementMode>>& Element : InitParams.ModesToRegister)
	{
		const FName& ModeName = Element.Key;
		TWeakObjectPtr<UBaseMovementMode> Mode = Element.Value;

		if (Mode.Get() == nullptr)
		{
			UE_LOGF(LogChaosMover, Warning, "Invalid Movement Mode type '%ls' detected. Mover actor will not function correctly.", *ModeName.ToString());
			continue;
		}

		if (UChaosMovementMode* ChaosMode = Cast<UChaosMovementMode>(Mode.Get()))
		{
			ChaosMode->SetSimulation(this);
		}

		bool bIsDefaultMode = (InitParams.StartingMovementMode == ModeName);
		StateMachine.RegisterMovementMode(ModeName, Mode, bIsDefaultMode);
	}

	for (const TWeakObjectPtr<UBaseMovementModeTransition>& Transition : InitParams.TransitionsToRegister)
	{
		if (UChaosMovementModeTransition* ChaosTransition = Cast<UChaosMovementModeTransition>(Transition.Get()))
		{
			ChaosTransition->SetSimulation(this);
		}

		StateMachine.RegisterGlobalTransition(Transition);
	}

	StateMachine.QueueNextMode(StateMachine.GetDefaultModeName());

	OnInit();

	bInitialized = true;
}

void UChaosMoverSimulation::SetOwnerLocalRole(ENetRole InRole)
{
	OwnerLocalRole = InRole;
	StateMachine.SetOwnerActorLocalNetRole(InRole);
}

FString UChaosMoverSimulation::DescribeNetContext(const FMoverTimeStep& TimeStep) const
{
	FString Context = DescribeNetContext();
	Context.RemoveFromEnd(TEXT("]"));
	return FString::Printf(TEXT("%s Frame=%d%s%s]"),
		*Context,
		TimeStep.ServerFrame,
		TimeStep.bIsResimulating ? TEXT(" Resim") : TEXT(""),
		TimeStep.bIsFirstResimFrame ? TEXT("(First)") : TEXT(""));
}

FString UChaosMoverSimulation::DescribeNetContext() const
{
	const TCHAR* Side = TEXT("NoWorld");
	if (World)
	{
		switch (World->GetNetMode())
		{
		case NM_DedicatedServer:
		case NM_ListenServer:
			Side = TEXT("Server");
			break;
		case NM_Client:
			Side = TEXT("Client");
			break;
		default:
			Side = TEXT("Standalone");
			break;
		}
	}

	const TCHAR* Role = TEXT("NoRole");
	switch (OwnerLocalRole)
	{
	case ROLE_Authority:
		{
			// On the server the role alone does not say whose pawn this is; the local sim input does, when present
			const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>();
			Role = !SimInputs ? TEXT("Authority") : SimInputs->bIsRemotelyControlled ? TEXT("Authority(RemoteControlled)") : TEXT("Authority(LocalControlled)");
		}
		break;
	case ROLE_AutonomousProxy:
		Role = TEXT("AP");
		break;
	case ROLE_SimulatedProxy:
		Role = TEXT("SP");
		break;
	default:
		break;
	}

	return FString::Printf(TEXT("[%s %s %s]"), *OwnerActorName, Side, Role);
}

void UChaosMoverSimulation::Deinit()
{
	ControlledParticleProxyHandle.Reset();
	bInitialized = false;

	OnDeinit();

	// Pairs every OnRegistered this simulation fired with an OnUnregistered, as UKinematicActorSimulation::Uninit does. Done here
	// rather than in OnDeinit so overrides of it can't skip it.
	UnregisterAllModifierLogic();

	// Clear the extensions. This only stages an empty set for the next step. The active set stays in place because an
	// async step may still be using it.
	ClearExtensions();
}

void UChaosMoverSimulation::BackupState(FChaosMoverPredictionStateBackup& Out) const
{
	// Todo @Harsha Extend this to a generic state back up flow
	const UMoverBlackboard* BB = GetBlackboard();
	if (!BB)
	{
		return;
	}

	// Reset to prevent stale values from a previous backup polluting this one
	Out = FChaosMoverPredictionStateBackup();

	FFloorCheckResult FloorResult;
	if (BB->TryGet(CommonBlackboard::LastFloorResult, FloorResult))
	{
		Out.BlackboardLastFloorResult = FloorResult;
	}

	FWaterCheckResult WaterResult;
	if (BB->TryGet(CommonBlackboard::LastWaterResult, WaterResult))
	{
		Out.BlackboardLastWaterResult = WaterResult;
	}

	UE::ChaosMover::FGroundDynamicsInfo GroundInfo;
	if (BB->TryGet(UE::ChaosMover::Blackboard::GroundDynamicsInfo, GroundInfo))
	{
		Out.BlackboardGroundDynamicsInfo = GroundInfo;
	}
}

void UChaosMoverSimulation::RestoreState(const FChaosMoverPredictionStateBackup& In)
{
	UMoverBlackboard* BB = GetBlackboard_Mutable();
	if (!BB)
	{
		return;
	}

	if (In.BlackboardLastFloorResult.IsSet())
	{
		BB->Set(CommonBlackboard::LastFloorResult, In.BlackboardLastFloorResult.GetValue());
	}
	else
	{
		BB->Invalidate(CommonBlackboard::LastFloorResult);
	}

	if (In.BlackboardLastWaterResult.IsSet())
	{
		BB->Set(CommonBlackboard::LastWaterResult, In.BlackboardLastWaterResult.GetValue());
	}
	else
	{
		BB->Invalidate(CommonBlackboard::LastWaterResult);
	}

	if (In.BlackboardGroundDynamicsInfo.IsSet())
	{
		BB->Set(UE::ChaosMover::Blackboard::GroundDynamicsInfo, In.BlackboardGroundDynamicsInfo.GetValue());
	}
	else
	{
		BB->Invalidate(UE::ChaosMover::Blackboard::GroundDynamicsInfo);
	}
}

void UChaosMoverSimulation::PredictTrajectory(const FMoverTimeStep& TimeStep, const FMoverInputCmdContext& InputCmd, const FMoverSyncState& StartSyncState, const FMoverAuxStateContext& AuxState, const FChaosMoverTrajectoryPredictionInputs& PredInputs, FMoverDataCollection& OutAdditionalOutputData)
{
	FChaosMoverPredictionStateBackup PredictionStateBackup;
	BackupState(PredictionStateBackup);
	DoPredictTrajectory(TimeStep, InputCmd, StartSyncState, AuxState, PredInputs, OutAdditionalOutputData);
	RestoreState(PredictionStateBackup);
}

void UChaosMoverSimulation::DoPredictTrajectory(const FMoverTimeStep& TimeStep, const FMoverInputCmdContext& InputCmd, const FMoverSyncState& StartSyncState, const FMoverAuxStateContext& AuxState, const FChaosMoverTrajectoryPredictionInputs& PredInputs, FMoverDataCollection& OutAdditionalOutputData) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ChaosMover_PredictTrajectory);

	Chaos::EnsureIsInPhysicsThreadContext();

	constexpr int32 MinNumSteps = 1;
	constexpr int32 MaxNumSteps = 120;

	// Writes a trajectory that stays at the start transform, for the cases where the prediction cannot run.
	// The caller still gets a full set of samples, each one with no movement and no velocity.
	auto WriteStationaryTrajectory = [&TimeStep, &StartSyncState, &OutAdditionalOutputData](int32 InNumSteps, float InStepSeconds)
	{
		const FMoverDefaultSyncState* StartDefaultSyncState = StartSyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
		if (!StartDefaultSyncState)
		{
			return;
		}

		FChaosMoverPredictedTrajectoryData& TrajOut = OutAdditionalOutputData.FindOrAddMutableDataByType<FChaosMoverPredictedTrajectoryData>();
		TrajOut.BaseTransform = FTransform(StartDefaultSyncState->GetOrientation_WorldSpace(), StartDefaultSyncState->GetLocation_WorldSpace());
		TrajOut.Deltas.SetNum(InNumSteps + 1);
		for (int32 i = 0; i < TrajOut.Deltas.Num(); ++i)
		{
			FTrajectorySampleInfo& Sample = TrajOut.Deltas[i];
			Sample = FTrajectorySampleInfo();
			Sample.Transform = FTransform::Identity;
			Sample.SimTimeMs = TimeStep.BaseSimTimeMs + i * InStepSeconds * 1000.0;
		}
	};

	// Using physics fixed dt
	const float Dt = TimeStep.StepMs * 0.001f;
	if (FMath::IsNearlyZero(Dt))
	{
		UE_LOGF(LogChaosMover, Warning, "Invalid predicted trajectory parameters detected, returning a trajectory that does not move.");
		WriteStationaryTrajectory(FMath::Clamp(PredInputs.NumPredictionSteps, MinNumSteps, MaxNumSteps), PredInputs.SecondsPerStep);
		return;
	}

	// Requested horizon is NumPredictionSteps * SecondsPerStep (seconds). Cover at least that amount of time with steps of size Dt.
	const float RequestedHorizonSec = static_cast<float>(PredInputs.NumPredictionSteps) * PredInputs.SecondsPerStep;
	const int32 NumSteps = FMath::Clamp(FMath::CeilToInt(RequestedHorizonSec / Dt), MinNumSteps, MaxNumSteps);

	const float NewHorizonSec = NumSteps * Dt;
	if (NewHorizonSec < RequestedHorizonSec - UE_KINDA_SMALL_NUMBER)
	{
		UE_LOGF(LogChaosMover, Warning, "Predicted trajectory shorter than requested %.2f s, limited to %.2f s.",
			RequestedHorizonSec, NewHorizonSec);
	}

	const TStrongObjectPtr<const UBaseMovementMode> ModePtr = FindMovementModeByName(StartSyncState.MovementMode).Pin();
	const UBaseMovementMode* Mode = ModePtr.Get();
	if (!Mode)
	{
		UE_LOGF(LogChaosMover, Warning, "No active movement mode found, returning a trajectory that does not move.");
		WriteStationaryTrajectory(NumSteps, Dt);
		return;
	}

	FMoverTickStartData StepState;
	StepState.InputCmd = InputCmd;
	StepState.SyncState = StartSyncState;
	StepState.AuxState = AuxState;

	FMoverSimContext SimContext;
	// TODO: Need to figure out how to put the simulation in predictive mode. 
	// Currently, any GenerateMove call could find the Simulation object and perform a non-const operation. 
	// So this const-cast is not exposing anything new.
	SimContext.Simulation = const_cast<UChaosMoverSimulation*>(this);	
	SimContext.Blackboard = SimContext.Simulation->GetRollbackBlackboardPredictionWrapper();
	SimContext.SimulationOwner = nullptr;

	FMoverDefaultSyncState* StepDefaultSyncState = StepState.SyncState.SyncStateCollection.FindMutableDataByType<FMoverDefaultSyncState>();
	if (!StepDefaultSyncState)
	{
		return;
	}

	FMoverTimeStep FutureTimeStep = TimeStep;
	FutureTimeStep.StepMs = Dt * 1000.0f;

	FChaosMoverPredictedTrajectoryData& TrajOut = OutAdditionalOutputData.FindOrAddMutableDataByType<FChaosMoverPredictedTrajectoryData>();
	TrajOut.Deltas.SetNumUninitialized(NumSteps + 1);

	FTransform PrevWorldTransform(StepDefaultSyncState->GetOrientation_WorldSpace(), StepDefaultSyncState->GetLocation_WorldSpace());
	TrajOut.BaseTransform = PrevWorldTransform;
	FVector PriorVelocity = StepDefaultSyncState->GetVelocity_WorldSpace();
	FRotator PriorOrientation = StepDefaultSyncState->GetOrientation_WorldSpace();

	RollbackBlackboard->BeginPrediction();

	for (int32 i = 0; i < NumSteps + 1; ++i)
	{
		RollbackBlackboard->BeginPredictionFrame(FutureTimeStep);

		FTrajectorySampleInfo& Sample = TrajOut.Deltas[i];
		const FTransform CurrentWorldTransform(StepDefaultSyncState->GetOrientation_WorldSpace(), StepDefaultSyncState->GetLocation_WorldSpace());
		if (i == 0)
		{
			Sample.Transform = FTransform::Identity;
		}
		else
		{
			Sample.Transform = CurrentWorldTransform.GetRelativeTransform(PrevWorldTransform);
		}
		Sample.LinearVelocity = StepDefaultSyncState->GetVelocity_WorldSpace();
		Sample.SimTimeMs = FutureTimeStep.BaseSimTimeMs;

		if (i == 0)
		{
			Sample.InstantaneousAcceleration = FVector::ZeroVector;
			Sample.AngularVelocity = FRotator::ZeroRotator;
		}
		else
		{
			Sample.InstantaneousAcceleration = (Sample.LinearVelocity - PriorVelocity) / Dt;
			Sample.AngularVelocity = (StepDefaultSyncState->GetOrientation_WorldSpace() - PriorOrientation) * (1.f / Dt);
		}

		PrevWorldTransform = CurrentWorldTransform;
		PriorVelocity = Sample.LinearVelocity;
		PriorOrientation = StepDefaultSyncState->GetOrientation_WorldSpace();

		if (i == NumSteps)
		{
			break;
		}

		FProposedMove Proposed;
		Mode->GenerateMove(SimContext, StepState, FutureTimeStep, Proposed);

		// Advance step (simple integration)
		const FVector NextPos = StepDefaultSyncState->GetLocation_WorldSpace() + (Proposed.LinearVelocity * Dt);
		const FRotator NextRot = UMovementUtils::ApplyAngularVelocityToRotator(StepDefaultSyncState->GetOrientation_WorldSpace(), Proposed.AngularVelocityDegrees, Dt);

		StepDefaultSyncState->SetTransforms_WorldSpace(
			NextPos,
			NextRot,
			Proposed.LinearVelocity,
			Proposed.AngularVelocityDegrees,
			StepDefaultSyncState->GetMovementBase(),
			StepDefaultSyncState->GetMovementBaseBoneName());

		FutureTimeStep.BaseSimTimeMs += FutureTimeStep.StepMs;
		++FutureTimeStep.ServerFrame;
	}

	RollbackBlackboard->EndPrediction();

}

void UChaosMoverSimulation::OnInit()
{
	if (World)
	{
		if (const UChaosMoverSubsystem* BehaviorSys = World->GetSubsystem<UChaosMoverSubsystem>())
		{
			CachedBehaviors = &BehaviorSys->GetBehaviors();
		}
	}

	int32 HistorySize = UE::ChaosMover::CVars::LocalSimStateHistorySize;
	if (HistorySize <= 0)
	{
		// A rewind can start up to Capacity frames back and the resimulated frame reads the frame before that one.
		HistorySize = ((Solver && Solver->GetRewindData()) ? Solver->GetRewindData()->Capacity() : 64) + 2;
	}
	LocalSimStateHistory.Reset(HistorySize);
}

bool UChaosMoverSimulation::CanRunModifierLogic(const UMovementModifierLogic& Logic) const
{
	return Logic.CanRunAsync();
}

void UChaosMoverSimulation::OnDeinit()
{

}

void UChaosMoverSimulation::OnOperationalModeChanged(EMoverOperationalMode OldMode, EMoverOperationalMode NewMode)
{
	// TODO: only the actor path is handled here. On the entity path the body's proxy owner is a verse::mesh_component,
	// not a UPrimitiveComponent, so the cast below fails and a mode change has no effect on the body or its
	// replication. To support it, we would have to move some of the code reacting to operational mode changes to the backend,
	// since the simulation cannot manipulate entities or the Verse API directly.
	AActor* OwningActor = nullptr;
	UPrimitiveComponent* OwningPrimComp = nullptr;

	if (PhysicsObject)
	{
		if (const IPhysicsProxyBase* Proxy = PhysicsObject->PhysicsProxy())
		{
			if (UObject* OwnerAsUObj = Proxy->GetOwner())
			{
				OwningPrimComp = Cast<UPrimitiveComponent>(OwnerAsUObj);

				if (OwningPrimComp)
				{
					OwningActor = OwningPrimComp->GetOwner();
				}
			}
		}
	}

	if (OwningActor)
	{
		if (IsActive())
		{
			if (OwningActor->GetPhysicsReplicationMode() == EPhysicsReplicationMode::None)
			{
				// only restore the mode if it hasn't been altered outside of our control
				OwningActor->SetPhysicsReplicationMode(LastPhysicsRepModeToRestore);
			}

			OwningPrimComp->SetSimulatePhysics(true);
		}
		else
		{
			LastPhysicsRepModeToRestore = OwningActor->GetPhysicsReplicationMode();
			OwningActor->SetPhysicsReplicationMode(EPhysicsReplicationMode::None);
			OwningPrimComp->SetSimulatePhysics(false);
		}
	}
}

void UChaosMoverSimulation::ProcessInputs(int32 PhysicsStep, const FMoverTimeStep& TimeStep, const UE::ChaosMover::FSimulationInputData& InputData)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_ProcessInputs);

	Chaos::EnsureIsInPhysicsThreadContext();

	// Ensure that we're using the correct inputs. On the server or during resim the inputs will
	// be overridden by the network physics component, so use them instead of the generated inputs.
	// On the client the input data is read out to be sent to the server so update the data that is read.
	if (bInputCmdOverridden)
	{
		// If we are on the server we can also have inputs from actions applied to the mover component
		// e.g. Launch. If so, use the server versions
		if (UE::ChaosMover::CVars::bEnableServerLaunchOverride)
		{
			if (const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>())
			{
				if (SimInputs->AsyncNetworkPhysicsComponent && SimInputs->AsyncNetworkPhysicsComponent->IsServer())
				{
					if (const FChaosMoverLaunchInputs* NetLaunchInputs = NetInputCmd.InputCollection.FindDataByType<FChaosMoverLaunchInputs>())
					{
						UE_LOGF(LogTemp, Warning, "Removed Launch. Frame=%u, Value=%ls", TimeStep.ServerFrame, *NetLaunchInputs->LaunchVelocityOrImpulse.ToCompactString());
						NetInputCmd.InputCollection.RemoveDataByType(FChaosMoverLaunchInputs::StaticStruct());
					}

					if (const FChaosMoverLaunchInputs* LocalLaunchInputs = InputData.InputCmd.InputCollection.FindDataByType<FChaosMoverLaunchInputs>())
					{
						UE_LOGF(LogTemp, Warning, "Added Launch. Frame=%u, Value=%ls", TimeStep.ServerFrame, *LocalLaunchInputs->LaunchVelocityOrImpulse.ToCompactString());
						FChaosMoverLaunchInputs& LaunchInputs = NetInputCmd.InputCollection.FindOrAddMutableDataByType<FChaosMoverLaunchInputs>();
						LaunchInputs = *LocalLaunchInputs;
					}
				}
			}
		}

		CurrentState.InputCmd = NetInputCmd;
		bNetInputCmdInCurrentState = true;
		bInputCmdOverridden = false;
	}
	else
	{
		NetInputCmd = InputData.InputCmd;
	}

	// Sync state is overwritten by network physics for sim proxies and for resimulation
	// In either case we rollback the simulation to invalidate the blackboard and reset
	// the state machine based on the new state
	if (bSyncStateOverridden)
	{
		const FMoverSyncState PrevSyncState = CurrentState.SyncState;
		CurrentState.SyncState = NetSyncState;
		OnSimulationRollback(TimeStep, PrevSyncState);
		bSyncStateOverridden = false;
	}
}

void UChaosMoverSimulation::SimulationTick(const FMoverTimeStep& TimeStep, const UE::ChaosMover::FSimulationInputData& InputData, UE::ChaosMover::FSimulationOutputData& OutputData)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_SimulationTick);

	Chaos::EnsureIsInPhysicsThreadContext();

	// Can be missing input when shutting down. The async simulation can be still active while
	// the game thread is no longer producing inputs.
	const bool bMissingInput = !InputData.bInputProduced;
	const bool bIsBubbleResim = Chaos::ResimConsoleVars::bIsBubbleResimEnabled && TimeStep.bIsResimulating;
	const bool bShouldTick = bInitialized && (!bIsBubbleResim || ShouldResim()) && !bMissingInput;

	if (bShouldTick)
	{
		InternalServerFrame = TimeStep.ServerFrame;

		// Copy the game thread input from InputData into CurrentState on the first substep of each frame.
		// Later substeps of the same frame keep using CurrentState as the previous substep left it. This way, a mode
		// change that the first substep consumed does not run again in the second one.
		// Skip the copy if ProcessInputs already wrote a network override into CurrentState.InputCmd for this substep.
		// The game thread input must not overwrite it.
		if (TimeStep.ServerFrame != LastInputConsumedServerFrame && !bNetInputCmdInCurrentState)
		{
			CurrentState.InputCmd = InputData.InputCmd;
		}
		LastInputConsumedServerFrame = TimeStep.ServerFrame;
		bNetInputCmdInCurrentState = false;

		// This backend does not support aux state. It is not replicated, and it is not part of the rewind history.
		// If we kept it between steps, extensions would get data that silently diverges after a resimulation.
		// So every step starts with an empty aux state, and anything a step writes there is dropped. A warning is
		// logged the first time this happens (see below).
		// Store local data that must roll back in the local sim state, and replicated data in the sync state.
		CurrentState.AuxState.AuxStateCollection.Empty();

		SetStepAdditionalOutputData(&OutputData.AdditionalOutputData);

		// The local state's frame: the step writes this frame's slot and reads the previous frame's
		LocalSimStateHistory.BeginFrame(TimeStep.ServerFrame);

		FMoverTickEndData EndData;
		UMoverSimulation::SimulationTick(TimeStep, CurrentState, EndData);

		// Warn once if anything wrote to the aux state during the step. A write from OnPreStep ends up in
		// CurrentState.AuxState, and a write from OnPostStep ends up in EndData.AuxState. Both are discarded.
		static bool bWarnedAuxStateUnsupported = false;
		if (!bWarnedAuxStateUnsupported && (CurrentState.AuxState.AuxStateCollection.GetCollectionDataIterator() || EndData.AuxState.AuxStateCollection.GetCollectionDataIterator()))
		{
			bWarnedAuxStateUnsupported = true;
			UE_LOGF(LogChaosMover, Warning, "%ls: aux state was written during a step, but ChaosMover does not keep aux state between steps. Store local data that must roll back in the local sim state and replicated data in the sync state.", *GetNameSafe(GetOuter()));
		}

		OutputData.SyncState = EndData.SyncState;
		OutputData.LastUsedInputCmd = CurrentState.InputCmd;
		OutputData.InternalGameplayTags = StateMachine.GetLastKnownGameplayTags();

		// This is the last use of EndData.SyncState so we can use MoveTemp to avoid a deep copy
		CurrentState.SyncState = MoveTemp(EndData.SyncState);

		// Extract the events into the output data
		UpdateEvents(TimeStep, OutputData);

		// Set the output data to be valid if we've reached here
		OutputData.bIsValid = true;

		SetStepAdditionalOutputData(nullptr);
	}
	else if (bInitialized && bMissingInput)
	{
		if (UMoverBlackboard* BB = GetBlackboard_Mutable())
		{
			BB->InvalidateAll();
		}
	}
}

bool UChaosMoverSimulation::ShouldResim() const
{
	const Chaos::FPBDRigidParticleHandle* ControlledParticle = GetControlledParticle();
	return ControlledParticle ? (ControlledParticle->ResimType() != Chaos::EResimType::FrozenDuringResim) : true;
}

void UChaosMoverSimulation::ModifyContacts(const FMoverTimeStep& TimeStep, const UE::ChaosMover::FSimulationInputData& InputData, const UE::ChaosMover::FSimulationOutputData& OutputData, Chaos::FCollisionContactModifier& Modifier)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_ModifyContacts);

	Chaos::EnsureIsInPhysicsThreadContext();

	if (!bInitialized)
	{
		return;
	}

	// Give the contact modifiers the input that the step actually ran with.
	// That input is CurrentState.InputCmd, which includes any network override. The InputData passed to this function
	// still holds the original game thread input.
	UE::ChaosMover::FSimulationInputData StepInputData;
	StepInputData.InputCmd = CurrentState.InputCmd;
	StepInputData.bInputProduced = InputData.bInputProduced;

	if (TStrongObjectPtr<const UBaseMovementMode> CurrentModePtr = StateMachine.GetCurrentMode().Pin())
	{
		if (const UChaosMovementMode* ChaosMode = Cast<UChaosMovementMode>(CurrentModePtr.Get()))
		{
			// Base contact modification
			// Disable collisions for actors and components on the ignore list in the query params
			if (ChaosMode->IgnoredCollisionMode == EChaosMoverIgnoredCollisionMode::DisableCollisionsWithIgnored)
			{
				const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>();
				Chaos::FGeometryParticleHandle* UpdatedParticle = GetControlledParticle();
				if (!SimInputs || !UpdatedParticle)
				{
					return;
				}

				for (Chaos::FContactPairModifier& PairModifier : Modifier.GetContacts(UpdatedParticle))
				{
					const int32 OtherIdx = UpdatedParticle == PairModifier.GetParticlePair()[0] ? 1 : 0;

					if (const Chaos::FShapeInstance* Shape = PairModifier.GetShape(OtherIdx))
					{
						const Chaos::Filter::FCombinedShapeFilterData& CombinedShapeFilter = ChaosInterface::GetCombinedShapeFilterData(*Shape);
						const Chaos::Filter::FInstanceData& InstanceData = CombinedShapeFilter.GetInstanceData();
						const Chaos::Filter::FShapeFilterData& FilterData = CombinedShapeFilter.GetShapeFilterData();
						uint32 ComponentID = InstanceData.GetComponentId();
						if (SimInputs->CollisionQueryParams.GetIgnoredComponents().Contains(ComponentID))
						{
							PairModifier.Disable();
							continue;
						}

						uint32 ActorID = InstanceData.GetOwnerId();
						if (SimInputs->CollisionQueryParams.GetIgnoredSourceObjects().Contains(ActorID))
						{
							PairModifier.Disable();
							continue;
						}

						FMaskFilter ShapeMaskFilter = FilterData.GetMaskFilter();
						if (SimInputs->CollisionQueryParams.IgnoreMask & ShapeMaskFilter)
						{
							PairModifier.Disable();
							continue;
						}
					}
				}
			}

			// Mode specific contact modification
			ChaosMode->ModifyContacts(TimeStep, StepInputData, OutputData, Modifier);
		}
	}

	OnModifyContacts(TimeStep, StepInputData, OutputData, Modifier);
}


void UChaosMoverSimulation::OnSimulationRollback(const FMoverTimeStep& NewTimeStep, const FMoverSyncState& PrevSyncState)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_OnSimulationRollback);

	// Mover Gameplay Tag Logging
	MOVER_TAG_LOGF(LogChaosMover, "[WT:RollbackTrigger] Actor=%ls Role=%ls Frame=%d IsResim=%d IsRollback=%d | rolling back to this frame",
		*DebugOwnerName, *DebugOwnerRole, NewTimeStep.ServerFrame, (int32)NewTimeStep.bIsResimulating, (int32)true);

	// Rollback blackboard on the first frame of resimulation
	Blackboard->Invalidate(EInvalidationReason::Rollback);
	RollbackBlackboard->BeginRollback(NewTimeStep);

	// Remove any events that have been stored for this simulation tick
	ConsumeEvents();

	// Reset the frame tracking, so that the first resimulated step copies its input from its InputData.
	// Otherwise, a resimulation that starts on the last ticked frame would skip the copy and keep the input that is
	// already in CurrentState.
	LastInputConsumedServerFrame = INDEX_NONE;

	// Mover Gameplay Tag Logging
	MOVER_TAG_LOGF(LogChaosMover, "[WT:EventBufClear] Actor=%ls Role=%ls Frame=%d IsResim=%d IsRollback=%d | in-flight Events cleared",
		*DebugOwnerName, *DebugOwnerRole, NewTimeStep.ServerFrame, (int32)NewTimeStep.bIsResimulating, (int32)true);


	// Make sure the movement basis matches the one in the sync state
	if (FChaosMovementBasis* MovementBasis = CurrentState.SyncState.SyncStateCollection.FindMutableDataByType<FChaosMovementBasis>())
	{
		SetMovementBasisTransform(FTransform(MovementBasis->BasisRotation, MovementBasis->BasisLocation));
	}

	StateMachine.OnSimulationRollback(NewTimeStep, PrevSyncState, CurrentState.SyncState);
	
	RollbackBlackboard->EndRollback();
}

void UChaosMoverSimulation::PrepareStartData(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData)
{
	// The step's up direction, from the input the game thread produced
	if (const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>())
	{
		SetUpDirection(SimInputs->UpDir);
	}

	// Start the step from where the particle is now. It may have moved since the last step, for example because of
	// collisions with other bodies or replication.
	FMoverDefaultSyncState& PreSimDefaultSyncState = StartData.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
	PreSimDefaultSyncState.SetMovementBase(nullptr);
	if (const Chaos::FPBDRigidParticleHandle* ParticleHandle = GetControlledParticle())
	{
		PreSimDefaultSyncState.SetTransforms_WorldSpace(ParticleHandle->GetX(), FRotator(ParticleHandle->GetR()), ParticleHandle->GetV(), FMath::RadiansToDegrees(ParticleHandle->GetW()));
	}
}

void UChaosMoverSimulation::DoSimulationTick(const FMoverTimeStep& TimeStep, FMoverTickStartData& StartData, FMoverTickEndData& EndData)
{
	FMoverDataCollection* StepOutputData = GetStepAdditionalOutputData();
	check(StepOutputData);

	FChaosMoverPreSimContext PreContext{ TimeStep, StartData.InputCmd.InputCollection, *StepOutputData, this };
	OnPreSimulationTick(PreContext);

	OnSimulationTick(MakeSimContext(), TimeStep, StartData, EndData);

	FChaosMoverPostSimContext PostContext{ TimeStep, EndData.SyncState.SyncStateCollection, *StepOutputData, this };
	OnPostSimulationTick(PostContext);

	// Build the montage output from the step's final state. This runs before EndStep, which calls the extensions'
	// OnPostStep.
	// The extensions run once the movement is done. They can add their own output or react to this one.
	// A state change they make applies to the next step, so it should not change what this step produced.
	FinalizeStepOutput(TimeStep, EndData.SyncState, *StepOutputData);
}

void UChaosMoverSimulation::OnPreSimulationTick(FChaosMoverPreSimContext& Context)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_OnPreSimulationTick);

	if (TStrongObjectPtr<UBaseMovementMode> CurrentModePtr = StateMachine.GetCurrentMode().Pin())
	{
		FChaosMoverSimulationInterfaceCache Cache;
		if (UChaosMovementMode* ChaosMode = Cast<UChaosMovementMode>(CurrentModePtr.Get()))
		{
			ChaosMode->CollectSimulationInterfaces(Cache);
		}

		for (IChaosMoverSimulationTickInterface* Interface : Cache.SimTickInterfaces)
		{
			if (Interface)
			{
				Interface->PreSimulationTick_Async(Context);
			}
		}

		// Dispatch to registered simulation behaviors, whatever the active mode's class. Each behavior checks
		// internally whether it should do work for the current mode.
		if (CachedBehaviors)
		{
			for (const FChaosMoverBehaviorEntry& Entry : *CachedBehaviors)
			{
				Entry.Behavior->PreSimTick(Context);
			}
		}
	}
}

void UChaosMoverSimulation::OnSimulationTick(const FMoverSimContext& SimContext, const FMoverTimeStep& TimeStep, const FMoverTickStartData& StartData, FMoverTickEndData& EndData)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_OnSimulationTick);

	check(Blackboard.Get());

	// Initialize the end state as a copy of the start state. The state machine then writes this step's movement into
	// it.
	EndData.SyncState = StartData.SyncState;
	EndData.AuxState = StartData.AuxState;

	StateMachine.OnSimulationTick(SimContext, TimeStep, StartData, Blackboard.Get(), EndData);

	// Predict the trajectory from the step's end state, and write it to the step's AdditionalOutputData.
	// This only runs when the local sim input contains FChaosMoverTrajectoryPredictionInputs.
	const FChaosMoverTrajectoryPredictionInputs* PredInputs = LocalSimInput.FindDataByType<FChaosMoverTrajectoryPredictionInputs>();
	FMoverDataCollection* StepOutputData = GetStepAdditionalOutputData();
	if (PredInputs && StepOutputData)
	{
		PredictTrajectory(TimeStep, StartData.InputCmd, EndData.SyncState, EndData.AuxState, *PredInputs, *StepOutputData);
	}
}

void UChaosMoverSimulation::SetActuationTargetTransform(const FTransform& TargetTransform)
{
	Chaos::FPBDRigidsEvolution* Evolution = Solver ? Solver->GetEvolution() : nullptr;
	if (!Evolution)
	{
		return;
	}

	Chaos::FKinematicTarget KinematicPathTarget = Chaos::FKinematicTarget::MakePositionTarget(TargetTransform);
	if (ActuationConstraintEndPointParticleHandle)
	{	
		Evolution->SetParticleKinematicTarget(ActuationConstraintEndPointParticleHandle, KinematicPathTarget);
	}
	if (IsControlledParticleKinematic())
	{
		if (Chaos::FPBDRigidParticleHandle* ParticleHandle = GetControlledParticle())
		{
			Evolution->SetParticleKinematicTarget(ParticleHandle, KinematicPathTarget);
		}
	}
}

void UChaosMoverSimulation::TeleportActuationTarget(const FTransform& TargetTransform, bool AlsoTeleportControlledParticle /*= false*/)
{
	Chaos::FPBDRigidsEvolution* Evolution = Solver ? Solver->GetEvolution() : nullptr;
	if (!Evolution)
	{
		return;
	}

	if (ActuationConstraintEndPointParticleHandle)
	{	
		Evolution->SetParticleTransform(ActuationConstraintEndPointParticleHandle, TargetTransform.GetTranslation(), TargetTransform.GetRotation(), /*bIsTeleport=*/true);
	}
	if (AlsoTeleportControlledParticle)
	{
		if (Chaos::FPBDRigidParticleHandle* ParticleHandle = GetControlledParticle())
		{
			Evolution->SetParticleTransform(ParticleHandle, TargetTransform.GetTranslation(), TargetTransform.GetRotation(), /*bIsTeleport=*/true);
		}
	}
}

const FTransform& UChaosMoverSimulation::GetMovementBasisTransform() const
{
	return MovementBasisTransform;
}

void UChaosMoverSimulation::SetMovementBasisTransform(const FTransform& InMovementBasisTransform)
{
	MovementBasisTransform = InMovementBasisTransform;
}

bool UChaosMoverSimulation::CanTeleport(const FTransform& TargetTransform, bool bUseActorRotation, const FMoverSyncState& SyncState)
{
	Chaos::FPBDRigidsEvolution* Evolution = Solver ? Solver->GetEvolution() : nullptr;
	Chaos::FPBDRigidParticleHandle* ParticleHandle = GetControlledParticle();
	if (!Evolution || !ParticleHandle)
	{
		return false;
	}

	// TODO: Add flags to modes for a teleport policy:
	// - Does the object fit or encroach? What shape type to use, or AABB, OBB?
	// - Is the floor underneath walkable?
	// - ... or should the mode be directly in charge of deciding whether one can teleport or not?
	const FMoverDefaultSyncState* DefaultSyncState = SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
	if (!DefaultSyncState)
	{
		return false;
	}
	FTransform FinalTargetTransform(bUseActorRotation ? FQuat(DefaultSyncState->GetOrientation_WorldSpace()) : TargetTransform.GetRotation(), TargetTransform.GetLocation());
	TStrongObjectPtr<UBaseMovementMode> CurrentModePtr = StateMachine.GetCurrentMode().Pin();
	UChaosMovementMode* ChaosMovementMode = Cast<UChaosMovementMode>(CurrentModePtr.Get());
	return !ChaosMovementMode || ChaosMovementMode->CanTeleport(FinalTargetTransform, CurrentState.SyncState);
}

void UChaosMoverSimulation::Teleport(const FTransform& TargetTransform, const FMoverTimeStep& TimeStep, FMoverSyncState& OutputState)
{
	Chaos::FPBDRigidsEvolution* Evolution = Solver ? Solver->GetEvolution() : nullptr;
	Chaos::FPBDRigidParticleHandle* ParticleHandle = GetControlledParticle();
	if (!Evolution || !ParticleHandle)
	{
		return;
	}

	FMoverDefaultSyncState& DefaultSyncState = OutputState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
	FTransform CurrentTransform(FQuat(DefaultSyncState.GetOrientation_WorldSpace()), DefaultSyncState.GetLocation_WorldSpace());
	FTransform TeleportDeltaTransform = CurrentTransform.Inverse() * TargetTransform;
	
	TStrongObjectPtr<UBaseMovementMode> CurrentModePtr = StateMachine.GetCurrentMode().Pin();
	UChaosMovementMode* ChaosMovementMode = Cast<UChaosMovementMode>(CurrentModePtr.Get());

	// Teleport the movement basis transform if the current mode uses one. Should we do this if ANY mode on the state machine uses a movement basis transform?
	if (ChaosMovementMode && ChaosMovementMode->UsesMovementBasisTransform())
	{
		// Transform that changes CurrentParticleTransform into TargetTransform
		FTransform NewMovementBasisTransform = MovementBasisTransform * TeleportDeltaTransform;
		SetMovementBasisTransform(NewMovementBasisTransform);
		// Add and/or update the movement basis transform as part of our state
		// For this to lead to a change of movement basis transform for sim proxies, we either need movement replication to be on
		// or, for an actor moved kinematically, "Apply Sim Proxy State at Runtime" to be checked in the network settings component
		FChaosMovementBasis& MovementBasis = OutputState.SyncStateCollection.FindOrAddMutableDataByType<FChaosMovementBasis>();
		MovementBasis.BasisLocation = NewMovementBasisTransform.GetLocation();
		MovementBasis.BasisRotation = NewMovementBasisTransform.GetRotation();
	}

	// Teleport the actuation target
	if (IsActuationConstraintEnabled())
	{
		TeleportActuationTarget(TargetTransform, /* AlsoTeleportControlledParticle = */ false); // We teleport the particle separately below
	}

	// Completely disable the character constraint and go into default mode
	// TODO: reestablish the constraint if ground is found at the target transform
	// This might not be necessary, the character ground constraint should be teleport friendly
	if (IsCharacterGroundConstraintEnabled())
	{
		DisableCharacterGroundConstraint();
		StateMachine.SetModeImmediately(TimeStep, StateMachine.GetDefaultModeName());
	}

	// Invalidate floor results. Should there be a way to indicate which blackboard results to invalidate for which type of operation, like rewind, teleport, etc?
	Blackboard->Invalidate(CommonBlackboard::LastFloorResult);
	Blackboard->Invalidate(CommonBlackboard::LastFoundDynamicMovementBase);

	// Rotate the velocities by the teleport rotation
	FVector NewLinearVelocity = TeleportDeltaTransform.TransformVector(ParticleHandle->GetV());
	FVector NewAngularVelocity = TeleportDeltaTransform.TransformVector(ParticleHandle->GetW());

	// Teleport the particle
	//     - Disable it
	Evolution->DisableParticle(ParticleHandle);
	//	   - Place the particle at the target transform
	Evolution->SetParticleTransform(ParticleHandle, TargetTransform.GetTranslation(), TargetTransform.GetRotation(), /*bIsTeleport=*/true);
	Evolution->SetParticleVelocities(ParticleHandle, NewLinearVelocity, NewAngularVelocity);
	//	   - Re-enable the particle
	Evolution->EnableParticle(ParticleHandle);

	// Invalidate the movement base for now, until we reestablish the character ground constraint
	DefaultSyncState.SetMovementBase(nullptr);
	// Make sure the sync state matches the particle transforms
	DefaultSyncState.SetTransforms_WorldSpace(ParticleHandle->GetX(), FRotator(ParticleHandle->GetR()), ParticleHandle->GetV(), FMath::RadiansToDegrees(ParticleHandle->GetW()));
	// Rotate the move direction intent
	DefaultSyncState.MoveDirectionIntent = TeleportDeltaTransform.TransformVector(DefaultSyncState.MoveDirectionIntent);
}

void UChaosMoverSimulation::OnPostSimulationTick(FChaosMoverPostSimContext& Context)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_OnPostSimulationTick);

	const FMoverTimeStep& TimeStep = Context.TimeStep;

	if (TStrongObjectPtr<UBaseMovementMode> CurrentModePtr = StateMachine.GetCurrentMode().Pin())
	{
		// Collect IChaosMoverSimulationTickInterface implementations from the current mode.
		FChaosMoverSimulationInterfaceCache Cache;
		if (UChaosMovementMode* ChaosMode = Cast<UChaosMovementMode>(CurrentModePtr.Get()))
		{
			ChaosMode->CollectSimulationInterfaces(Cache);
		}

		// Disable both constraints upfront; implementations re-enable if they need them.
		DisableCharacterGroundConstraint();
		DisableActuationConstraint();

		// Dispatch to all collected implementations.
		for (IChaosMoverSimulationTickInterface* Interface : Cache.SimTickInterfaces)
		{
			if (Interface)
			{
				Interface->PostSimulationTick_Async(Context);
			}
		}

		// Dispatch to registered simulation behaviors, whatever the active mode's class. Each behavior checks
		// internally whether it should do work for the current mode.
		if (CachedBehaviors)
		{
			for (const FChaosMoverBehaviorEntry& Entry : *CachedBehaviors)
			{
				Entry.Behavior->PostSimTick(Context);
			}
		}

		// Reconcile the physics particle with the sync state. For authority and autonomous proxy:
		// drives the particle from sync state velocity. For non-resim sim proxies: reads the
		// particle's velocity back to extrapolate position (replication drives those, not simulation).
		// Runs unconditionally for all modes -- every Chaos Mover simulation that has a particle
		// needs this reconciliation regardless of which executor or mode is active.
		{
			IChaosCharacterOrientationInterface* OrientationInterface = nullptr;
			if (UChaosMovementMode* ChaosMode = Cast<UChaosMovementMode>(CurrentModePtr.Get()))
			{
				OrientationInterface = UE::ChaosMover::GetModeInterface<IChaosCharacterOrientationInterface>(ChaosMode);
			}
			UE::ChaosMover::ReconcileParticleVelocity(Context, OrientationInterface);
		}
	}

}

void UChaosMoverSimulation::FinalizeStepOutput(const FMoverTimeStep& TimeStep, const FMoverSyncState& SyncState, FMoverDataCollection& AdditionalOutputData)
{
	UpdateMontageOutput(TimeStep, SyncState, AdditionalOutputData);
}

void UChaosMoverSimulation::UpdateMontageOutput(const FMoverTimeStep& TimeStep, const FMoverSyncState& SyncState, FMoverDataCollection& AdditionalOutputData)
{
	// Collect simulation-authoritative montage state from all active layered moves that produce
	// montage output (FLayeredMove_MontageStateProvider). Runs unconditionally so that all modes
	// populate FMoverSimDrivenMontageData and trigger Montage_Stop on the game thread.
	FMoverSimDrivenMontageData& MontageOutputData = AdditionalOutputData.FindOrAddMutableDataByType<FMoverSimDrivenMontageData>();
	MontageOutputData.MontageStates.Reset();

	SyncState.LayeredMoves.ForEachActiveMoveOfType<FLayeredMove_MontageStateProvider>(
		[&MontageOutputData, &TimeStep](const FLayeredMove_MontageStateProvider& Move)
		{
			Move.AppendMontageOutputEntry(MontageOutputData.MontageStates, TimeStep);
		});

	// Likewise from instanced modifiers whose logic provides montage state
	UE::Mover::ForEachMontageStateProvider(SyncState.InstancedMovementModifiers, this,
		[&MontageOutputData, &TimeStep](const IMontageStateProvider& Provider, const FMovementModifierInstancedData& InstanceData)
		{
			Provider.AppendMontageOutputEntry(InstanceData, TimeStep, MontageOutputData.MontageStates);
		});

	// Also collect from the active mode's source. UChaosLayeredMoveSource wraps an
	// FLayeredMoveBase directly rather than going through FLayeredMoveGroup, so it is
	// invisible to the ForEachActiveMoveOfType pass above.
	if (TStrongObjectPtr<UBaseMovementMode> CurrentModePtr = StateMachine.GetCurrentMode().Pin())
	{
		if (const UChaosCompositeMovementMode* CompositeMode = Cast<UChaosCompositeMovementMode>(CurrentModePtr.Get()))
		{
			if (CompositeMode->MoveSource)
			{
				CompositeMode->MoveSource->AppendMontageOutputEntry(MontageOutputData.MontageStates, TimeStep);
			}
		}
	}
}

void UChaosMoverSimulation::UpdateEvents(const FMoverTimeStep& TimeStep, UE::ChaosMover::FSimulationOutputData& OutputData)
{
	if (!UE::ChaosMover::CVars::bDisableResimDuplicateEventChecking)
	{
		if (const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>())
		{
			// If networking is enabled then we can resimulate and potentially fire the same event
			// multiple times. To avoid this we maintain a list of processed events and if the same
			// event is generated at the same time then remove it
			if (SimInputs->AsyncNetworkPhysicsComponent && !SimInputs->AsyncNetworkPhysicsComponent->IsServer())
			{
				// Clear events that are outside of the resimulation window
				const int32 LatestReceivedStateServerFrame = SimInputs->AsyncNetworkPhysicsComponent->GetLatestReceivedStateFrame() + SimInputs->AsyncNetworkPhysicsComponent->GetNetworkPhysicsTickOffset();
				if (LatestReceivedStateServerFrame > 0)
				{
					ProcessedEvents.RemoveAllSwap([&LatestReceivedStateServerFrame](const TSharedPtr<FMoverSimulationEventData> Event) {
						return Event->Context.ServerFrame <= LatestReceivedStateServerFrame;
						});
				}

				if (TimeStep.bIsResimulating)
				{
					// Suppress re-emission of events the GT already received during the forward sim.
					// Events with bReEmitOnResim=true are never in ProcessedEvents and always pass through.

					TArray<TSharedPtr<FMoverSimulationEventData>> PendingEvents = ConsumeEvents();

					PendingEvents.RemoveAll([this](const TSharedPtr<FMoverSimulationEventData>& Event) {
						if (Event->bReEmitOnResim)
						{
							return false;
						}
						const int32 AllowedDiff = UE::ChaosMover::CVars::FrameDifferenceLeniencyForEventTimeComparison;
						for (TSharedPtr<FMoverSimulationEventData>& ProcessedEvent : ProcessedEvents)
						{
							if (const FMoverSimulationEventData* ProcessedEventPtr = ProcessedEvent.Get())
							{
								if (Event->IsEqual(*ProcessedEventPtr, AllowedDiff))
								{
									return true;
								}
							}

						}
						return false;
						});

					OutputData.Events = MoveTemp(PendingEvents);
					return;
				}
				else
				{
					// Record only events that should not re-emit on resim. Events with bReEmitOnResim=true
					// are intentionally excluded so they always pass the dedup check and re-emit on resim.
					for (const TSharedPtr<FMoverSimulationEventData>& Event : GetEvents())
					{
						if (!Event->bReEmitOnResim)
						{
							ProcessedEvents.Add(Event);
						}
					}
				}
			}
		}
	}

	// Extract events into output data
	OutputData.Events = ConsumeEvents();
}

void UChaosMoverSimulation::TraceMoverData(const FMoverTimeStep& TimeStep, const UE::ChaosMover::FSimulationOutputData& OutputData)
{
	QUICK_SCOPE_CYCLE_COUNTER(ChaosMoverSimulation_TraceMoverData);

	// Send the latest worker thread data to CVD
#if WITH_CHAOS_VISUAL_DEBUGGER
	if (FChaosVisualDebuggerTrace::IsTracing())
	{
		// Trace time step info
		FChaosMoverTimeStepDebugData& TimeStepDebugData = DebugSimData.FindOrAddMutableDataByType<FChaosMoverTimeStepDebugData>();
		TimeStepDebugData.SetTimeStep(TimeStep);

		// Trace network physics info
		if (const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>())
		{
			FNetworkPhysicsDebugData& NetworkPhysicsDebugData = DebugSimData.FindOrAddMutableDataByType<FNetworkPhysicsDebugData>();
			NetworkPhysicsDebugData.Set(SimInputs->AsyncNetworkPhysicsComponent);
		}

		// Trace simulation events
		{
			FChaosMoverSimulationEventsDebugData& EventsDebugData = DebugSimData.FindOrAddMutableDataByType<FChaosMoverSimulationEventsDebugData>();
			EventsDebugData.Events.Reset(OutputData.Events.Num());
			for (const TSharedPtr<FMoverSimulationEventData>& Event : OutputData.Events)
			{
				if (Event.IsValid())
				{
					FInstancedStruct& Slot = EventsDebugData.Events.AddDefaulted_GetRef();
					Slot.InitializeAs(Event->GetScriptStruct(), reinterpret_cast<const uint8*>(Event.Get()));
				}
			}
		}

		// Prepare tracing of LocalSimInput, InternalSimData and DebugSimData
		static FName NAME_LocalSimInput("LocalSimInput");
		static FName NAME_LocalSimState("LocalSimState");
		static FName NAME_InternalSimData("InternalSimData");
		static FName NAME_DebugSimData("DebugSimData");
		static FName NAME_AdditionalOutputData("AdditionalOutputData");
		UE::MoverUtils::NamedDataCollections LocalSimDataCollections (
			{
				{ NAME_LocalSimInput, &LocalSimInput},
				{ NAME_LocalSimState, &LocalSimStateHistory.Current()},
				{ NAME_InternalSimData, &InternalSimData},
				{ NAME_DebugSimData, &DebugSimData},
				{ NAME_AdditionalOutputData, &OutputData.AdditionalOutputData}
			});

		Chaos::FReadPhysicsObjectInterface_Internal Interface = Chaos::FPhysicsObjectInternalInterface::GetRead();
		const Chaos::FGeometryParticleHandle* ParticleHandle = Interface.AreAllValid({ &PhysicsObject, 1 }) ? Interface.GetParticle(PhysicsObject) : nullptr;
		int32 ParticleID = ParticleHandle ? ParticleHandle->UniqueIdx().Idx : INDEX_NONE;

		int32 SolverID = CVD_TRACE_GET_SOLVER_ID_FROM_WORLD(World);

		// Populate reflected mirrors of TSharedPtr move arrays so CVD can display active layered moves.
		OutputData.SyncState.LayeredMoves.PrepareCVDMirror();

		UE::MoverUtils::FMoverCVDRuntimeTrace::TraceMoverData(SolverID, ParticleID, &OutputData.LastUsedInputCmd, &OutputData.SyncState, &LocalSimDataCollections);

		// Clear debug sim data to avoid recording past debug data as current on the next frame
		DebugSimData.Empty();

		// Let the state machine know we have traced data. From this point on, the state machine no longer records instant movement effects directly into DebugSimData
		// but instead will log all its unprocessed instant movement effects into DebugSimData at the beginning of the next OnSimulationTick. This allows
		// us to capture both the instant movement effects that were added outside of SimulationTick AND any scheduled movement effects which are waiting for their
		// execution server frame to arrive
		StateMachine.OnEndTraceMoverData();
	}
#endif
}

void UChaosMoverSimulation::OnModifyContacts(const FMoverTimeStep& TimeStep, const UE::ChaosMover::FSimulationInputData& InputData, const UE::ChaosMover::FSimulationOutputData& OutputData, Chaos::FCollisionContactModifier& Modifier)
{
}


void UChaosMoverSimulation::ProcessSimulationEvent(const FMoverSimulationEventData& EventData)
{
	if (const FMovementModeChangedEventData* ModeChangedEventData = EventData.CastTo<FMovementModeChangedEventData>())
	{
		OnMovementModeChanged(*ModeChangedEventData);
	}
}

void UChaosMoverSimulation::OnMovementModeChanged(const FMovementModeChangedEventData& ModeChangedData)
{
	TStrongObjectPtr<UBaseMovementMode> PreviousModePtr = StateMachine.FindMovementMode(ModeChangedData.PreviousModeName).Pin();
	TStrongObjectPtr<UBaseMovementMode> NextModePtr = StateMachine.FindMovementMode(ModeChangedData.NewModeName).Pin();

	if (PreviousModePtr && NextModePtr)
	{
		if (IChaosCharacterFloorInterface* NextCharacterConstraintMode = UE::ChaosMover::GetModeInterface<IChaosCharacterFloorInterface>(NextModePtr.Get()))
		{
			if (CharacterGroundConstraintHandle)
			{
				// Character constraint modes require a dynamic particle.
				if (!IsControlledParticleDynamic())
				{
					SetControlledParticleDynamic();
				}
			}
		}

		if (IChaosMovementActuationInterface* NextMovementActuationInterface = UE::ChaosMover::GetModeInterface<IChaosMovementActuationInterface>(NextModePtr.Get()))
		{
			// Reset the pathed movement state
			FChaosPathedMovementState* PresimPathedMovementState = CurrentState.SyncState.SyncStateCollection.FindMutableDataByType<FChaosPathedMovementState>();
			if (PresimPathedMovementState)
			{
				*PresimPathedMovementState = FChaosPathedMovementState();
			}

			if (ActuationConstraintHandle)
			{
				if (NextMovementActuationInterface->ShouldUseConstraint())
				{
					// Enable the constraint
					if (!ActuationConstraintHandle->IsEnabled())
					{
						EnableActuationConstraint();
					}
					// Set the controlled particle dynamic
					if (!IsControlledParticleDynamic())
					{
						SetControlledParticleDynamic();
					}
					// Apply movement actuation constraint settings
					// Bug: if we didn't also call SetSettings every frame in UChaosMoverSimulation::PostSimulationTickMovementActuation,
					// the settings wouldn't apply correctly from this call only if this mode is the first active mode (OnMovementModeChanged called on the very first OnSimulationTick)
					ActuationConstraintHandle->SetSettings(NextMovementActuationInterface->GetConstraintSettings());

					// If the mode was also a pathed mode, let's teleport to the position on the path
					// we're supposed to be at, using CurrentPathProgress
					IChaosPathedMovementModeInterface* NextPathedMovementMode = Cast<IChaosPathedMovementModeInterface>(NextMovementActuationInterface);
					if (NextPathedMovementMode)
					{	
						const float PathProgress = PresimPathedMovementState ? PresimPathedMovementState->LastChangePathProgress : 0.0f;
						// We resume the path at the reset progress
						// (if not 0, CurrentPathProgress was either not reset properly when the movement mode changed, or deliberately set to a different value)
						FTransform TargetLastFrame = NextPathedMovementMode->CalcTargetTransform(PathProgress, MovementBasisTransform);
						TeleportActuationTarget(TargetLastFrame);
					}
				}
				else
				{
					if (ActuationConstraintHandle->IsEnabled())
					{
						DisableActuationConstraint();
					}
					if (!IsControlledParticleKinematic())
					{
						SetControlledParticleKinematic();
					}
				}
			}
		}
	}
}

Chaos::FPBDRigidParticleHandle* UChaosMoverSimulation::GetControlledParticle() const
{
	if (!ControlledParticleProxyHandle.IsValid())
	{
		return nullptr;
	}
	Chaos::FReadPhysicsObjectInterface_Internal Interface = Chaos::FPhysicsObjectInternalInterface::GetRead();
	if (Interface.AreAllValid({ &PhysicsObject, 1 }))
	{
		return Interface.GetRigidParticle(PhysicsObject);
	}
	return nullptr;
}

Chaos::FCharacterGroundConstraintHandle* UChaosMoverSimulation::GetCharacterGroundConstraintHandle() const
{
	return CharacterGroundConstraintHandle;
}

Chaos::FPBDJointConstraintHandle* UChaosMoverSimulation::GetActuationConstraintHandle() const
{
	return ActuationConstraintHandle;
}

bool UChaosMoverSimulation::IsNonResimSimProxy() const
{
	const FChaosMoverSimulationDefaultInputs* SimInputs =
		LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>();
	return SimInputs && SimInputs->AsyncNetworkPhysicsComponent &&
		SimInputs->AsyncNetworkPhysicsComponent->IsNonResimSimProxy();
}

void UChaosMoverSimulation::SetControlledParticleDynamic()
{
	if (Chaos::FPBDRigidParticleHandle* ControlledParticle = GetControlledParticle())
	{
		check(Solver);
		Chaos::FPBDRigidsEvolution& Evolution = *Solver->GetEvolution();
		Evolution.SetParticleObjectState(ControlledParticle, Chaos::EObjectStateType::Dynamic);
	}
}

void UChaosMoverSimulation::SetControlledParticleKinematic()
{
	if (Chaos::FPBDRigidParticleHandle* ControlledParticle = GetControlledParticle())
	{
		check(Solver);
		Chaos::FPBDRigidsEvolution& Evolution = *Solver->GetEvolution();
		Evolution.SetParticleObjectState(ControlledParticle, Chaos::EObjectStateType::Kinematic);

		if (const Chaos::TPBDRigidParticleHandleImp<Chaos::FReal, 3, true>* ControlledRigidParticle = ControlledParticle->CastToRigidParticle())
		{
			if (ControlledRigidParticle->UpdateKinematicFromSimulation() == true)
			{
				// Should we instead call SetUpdateKinematicFromSimulation on the GT when some of the modes may animate kinematically?
				UE_LOGF(LogChaosMover, Warning, "The updated component for %ls is not set to Update Kinematic from Simulation but is being moved kinematically", *GetClass()->GetName());
			}
		}
	}
}

bool UChaosMoverSimulation::IsControlledParticleDynamic() const
{
	const Chaos::FPBDRigidParticleHandle* ControlledParticle = GetControlledParticle();
	return ControlledParticle ? ControlledParticle->IsDynamic() : false;
}

bool UChaosMoverSimulation::IsControlledParticleKinematic() const
{
	const Chaos::FPBDRigidParticleHandle* ControlledParticle = GetControlledParticle();
	return ControlledParticle ? ControlledParticle->IsKinematic() : false;
}

void UChaosMoverSimulation::EnableCharacterGroundConstraint()
{
	if (CharacterGroundConstraintHandle)
	{
		if (CharacterGroundConstraintHandle->GetCharacterParticle())
		{
			CharacterGroundConstraintHandle->SetEnabled(true);
		}
	}
}

void UChaosMoverSimulation::DisableCharacterGroundConstraint()
{
	if (CharacterGroundConstraintHandle)
	{
		CharacterGroundConstraintHandle->SetEnabled(false);
	}
}

bool UChaosMoverSimulation::IsCharacterGroundConstraintEnabled() const
{
	return (CharacterGroundConstraintHandle && CharacterGroundConstraintHandle->IsEnabled());
}

void UChaosMoverSimulation::EnableActuationConstraint()
{
	if (ActuationConstraintHandle)
	{
		ActuationConstraintHandle->SetConstraintEnabled(true);
	}
}

void UChaosMoverSimulation::DisableActuationConstraint()
{

	if (ActuationConstraintHandle)
	{
		ActuationConstraintHandle->SetConstraintEnabled(false);
	}
}

bool UChaosMoverSimulation::IsActuationConstraintEnabled() const
{
	return (ActuationConstraintHandle && ActuationConstraintHandle->IsEnabled());
}

void UChaosMoverSimulation::K2_QueueInstantMovementEffect(const int32& EffectAsRawData)
{
	// This will never be called, the exec version below will be hit instead
	checkNoEntry();
}

DEFINE_FUNCTION(UChaosMoverSimulation::execK2_QueueInstantMovementEffect)
{
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* EffectPtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);

	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FInstantMovementEffect::StaticStruct());
	if (!bHasValidStructProp || !EffectPtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverSimulation_QueueInstantMovementEffect_BadType", "Queue Instant Movement Effect: Effect must be a struct derived from FInstantMovementEffect. No movement effect will be queued.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		return;
	}

	P_NATIVE_BEGIN;

	// Could we steal this instead of cloning? (move semantics)
	FInstantMovementEffect* EffectAsBasePtr = reinterpret_cast<FInstantMovementEffect*>(EffectPtr);
	FInstantMovementEffect* ClonedMove = EffectAsBasePtr->Clone();

	P_THIS->QueueInstantMovementEffect_Internal(TSharedPtr<FInstantMovementEffect>(ClonedMove), /*bShouldRollBack =*/ true); // Worker Thread emitted effects can be rolled back because we expect resim to rerun all Worker Thread logic

	P_NATIVE_END;
}

void UChaosMoverSimulation::QueueInstantMovementEffect_Internal(TSharedPtr<FInstantMovementEffect> InstantMovementEffect, bool bShouldRollBack)
{
	// We always use a server frame to schedule, never a time. This is because ChaosMover is always in async mode
    // (if we're not, UChaosMoverBackend::StartBackend should have warned us to fix that)
	QueueInstantMovementEffect_Internal(FScheduledInstantMovementEffect{
									FMoverSchedulingInfo{
										/* ServerIssuanceTime  = */ FMoverTime{InternalServerFrame, 0.0},
										/* ServerExecutionTime = */ FMoverTime{InternalServerFrame, 0.0},
										/* bIsFixedDt          = */ true},
									InstantMovementEffect },
								bShouldRollBack);
}

void UChaosMoverSimulation::QueueInstantMovementEffect_Internal(const FScheduledInstantMovementEffect& ScheduledInstantMovementEffect, bool bShouldRollBack)
{
	StateMachine.QueueInstantMovementEffect(FChaosScheduledInstantMovementEffect{ bShouldRollBack, ScheduledInstantMovementEffect });
}

void UChaosMoverSimulation::QueueInstantMovementEffect_Internal(const FMoverTimeStep& TimeStep, TSharedPtr<FInstantMovementEffect> Effect)
{
	// The base version stages the effect for the game thread, which this backend only drains between ticks, turning it into input.
	// Rolled back because a resimulation runs whatever queued it again. Scheduled for the caller's frame rather than InternalServerFrame,
	// which a rollback's callbacks run before SimulationTick updates.
	const FMoverTime CallerTime{ TimeStep.ServerFrame, 0.0 };
	QueueInstantMovementEffect_Internal(FScheduledInstantMovementEffect{
									FMoverSchedulingInfo{
										/* ServerIssuanceTime  = */ CallerTime,
										/* ServerExecutionTime = */ CallerTime,
										/* bIsFixedDt          = */ true},
									MoveTemp(Effect) },
								/*bShouldRollBack*/ true);
}

void UChaosMoverSimulation::K2_QueueLayeredMove(const int32& MoveAsRawData)
{
	// This will never be called, the exec version below will be hit instead
	checkNoEntry();
}

DEFINE_FUNCTION(UChaosMoverSimulation::execK2_QueueLayeredMove)
{
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* MovePtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);

	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FLayeredMoveBase::StaticStruct());
	if (!bHasValidStructProp || !MovePtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverSimulation_QueueLayeredMove_BadType", "Queue Layered Move: Move must be a struct derived from FLayeredMoveBase. No move will be queued.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		return;
	}

	P_NATIVE_BEGIN;

	// Could we steal this instead of cloning? (move semantics)
	FLayeredMoveBase* MoveAsBasePtr = reinterpret_cast<FLayeredMoveBase*>(MovePtr);
	FLayeredMoveBase* ClonedMove = MoveAsBasePtr->Clone();

	P_THIS->QueueLayeredMove_Internal(TSharedPtr<FLayeredMoveBase>(ClonedMove), /*bShouldRollBack =*/ true); // Worker Thread moves can be rolled back because we expect resim to rerun all Worker Thread logic

	P_NATIVE_END;
}

void UChaosMoverSimulation::QueueLayeredMove_Internal(TSharedPtr<FLayeredMoveBase> LayeredMove, bool bShouldRollBack)
{
	// We always use a server frame to schedule, never a time. This is because ChaosMover is always in async mode
	// (if we're not, UChaosMoverBackend::StartBackend should have warned us to fix that)
	QueueLayeredMove_Internal(FScheduledLayeredMove{
						FMoverSchedulingInfo{
							/* ServerIssuanceTime  = */ FMoverTime{InternalServerFrame, 0.0},
							/* ServerExecutionTime = */ FMoverTime{InternalServerFrame, 0.0},
							/* bIsFixedDt          = */ true},
						LayeredMove },
					 bShouldRollBack);
}

void UChaosMoverSimulation::QueueLayeredMove_Internal(const FScheduledLayeredMove& ScheduledLayeredMove, bool bShouldRollBack)
{
	StateMachine.QueueLayeredMove(FChaosScheduledLayeredMove{ bShouldRollBack, ScheduledLayeredMove });
}

void UChaosMoverSimulation::QueueLayeredMoveInstance_Internal(TSubclassOf<ULayeredMoveLogic> MoveLogicClass, TSharedRef<FLayeredMoveInstancedData> Data, bool bShouldRollBack)
{
	// Actions can be applied before this frame's SimulationTick has processed pending registrations, so the logic
	// object is bound later, when the state machine flushes the move into the sync state.
	TSharedPtr<FLayeredMoveInstance> MoveInst = MakeShared<FLayeredMoveInstance>(Data, MoveLogicClass);
	FChaosScheduledLayeredMoveInstance Scheduled;
	Scheduled.bShouldRollBack  = bShouldRollBack;
	Scheduled.SchedulingInfo   = FMoverSchedulingInfo(
		/* ServerIssuanceTime  = */ FMoverTime{InternalServerFrame, 0.0},
		/* ServerExecutionTime = */ FMoverTime{InternalServerFrame, 0.0},
		/* bIsFixedDt          = */ true);
	Scheduled.Move = MoveInst;
	StateMachine.QueueLayeredMoveInstance(Scheduled);
}

DEFINE_FUNCTION(UChaosMoverSimulation::execK2_QueueMovementModifier)
{
	UE::Mover::Private::StepWildcardParameter(Stack);
	void* MovePtr = Stack.MostRecentPropertyAddress;
	FStructProperty* StructProp = CastField<FStructProperty>(Stack.MostRecentProperty);

	P_FINISH;

	const bool bHasValidStructProp = StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(FMovementModifierBase::StaticStruct());
	if (!bHasValidStructProp || !MovePtr)
	{
		FBlueprintExceptionInfo ExceptionInfo(
			EBlueprintExceptionType::AbortExecution,
			LOCTEXT("ChaosMoverSimulation_QueueMovementModifier_BadType", "Queue Movement Modifier: Move must be a struct derived from FMovementModifierBase. No modifier will be queued.")
		);

		FBlueprintCoreDelegates::ThrowScriptException(P_THIS, Stack, ExceptionInfo);
		*static_cast<FMovementModifierHandle*>(RESULT_PARAM) = FMovementModifierHandle();
		return;
	}

	P_NATIVE_BEGIN;

	// Could we steal this instead of cloning? (move semantics)
	FMovementModifierBase* MoveAsBasePtr = reinterpret_cast<FMovementModifierBase*>(MovePtr);
	FMovementModifierBase* ClonedMove = MoveAsBasePtr->Clone();

	FMovementModifierHandle ModifierID = P_THIS->QueueMovementModifier(TSharedPtr<FMovementModifierBase>(ClonedMove));
	*static_cast<FMovementModifierHandle*>(RESULT_PARAM) = ModifierID;

	P_NATIVE_END;
}

FMovementModifierHandle UChaosMoverSimulation::QueueMovementModifier(TSharedPtr<FMovementModifierBase> Modifier)
{
	return StateMachine.QueueMovementModifier(Modifier);
}

void UChaosMoverSimulation::CancelModifierFromHandle(FMovementModifierHandle ModifierHandle)
{
	StateMachine.CancelModifierFromHandle(ModifierHandle);
}

FMoverInstanceHandle UChaosMoverSimulation::QueueInstancedMovementModifier_Internal(const FQueueInstancedMovementModifierParams& Params)
{
	Chaos::EnsureIsInPhysicsThreadContext();

	const TSharedPtr<FMovementModifierInstance> Modifier = MakeInstancedMovementModifier(Params);
	if (!Modifier.IsValid())
	{
		return FMoverInstanceHandle();
	}

	// The state machine drops activations it can't run (logic not registered, or not async-safe), and a dropped activation's
	// handle must not be handed out.
	if (!StateMachine.QueueInstancedModifier(Modifier))
	{
		return FMoverInstanceHandle();
	}

	return Modifier->GetHandle();
}

void UChaosMoverSimulation::CancelInstancedMovementModifier_Internal(const FMoverInstanceHandle& Handle)
{
	Chaos::EnsureIsInPhysicsThreadContext();
	StateMachine.CancelInstancedModifier(Handle);
}

void UChaosMoverSimulation::CancelInstancedMovementModifiersWithTag_Internal(FGameplayTag TagToCancel, bool bRequireExactMatch)
{
	Chaos::EnsureIsInPhysicsThreadContext();
	StateMachine.CancelInstancedModifiersWithTag(TagToCancel, bRequireExactMatch);
}

bool UChaosMoverSimulation::HasGameplayTag(FGameplayTag TagToFind, bool bExactMatch) const
{
	const TStrongObjectPtr<const UBaseMovementMode> ActiveMovementMode = FindMovementModeByName(CurrentState.SyncState.MovementMode).Pin();
	return UE::Mover::HasGameplayTagInSyncState(CurrentState.SyncState, ActiveMovementMode.Get(), TagToFind, bExactMatch);
}

const FMovementModifierBase* UChaosMoverSimulation::FindMovementModifierByType(const UScriptStruct* DataStructType) const
{
	// Check active modifiers for modifier handle
	for (auto ActiveModifierFromSyncStateIt = CurrentState.SyncState.MovementModifiers.GetActiveModifiersIterator(); ActiveModifierFromSyncStateIt; ++ActiveModifierFromSyncStateIt)
	{
		const TSharedPtr<FMovementModifierBase> ActiveModifierFromSyncState = *ActiveModifierFromSyncStateIt;

		if (ActiveModifierFromSyncState->GetScriptStruct()->IsChildOf(DataStructType))
		{
			return ActiveModifierFromSyncState.Get();
		}
	}

	return StateMachine.FindQueuedModifierByType(DataStructType);
}

void UChaosMoverSimulation::AttemptTeleport(const FMoverTimeStep& TimeStep, const FTransform& TargetTransform, bool bUseActorRotation, FMoverSyncState& OutputState)
{
	const FMoverDefaultSyncState* DefaultSyncState = OutputState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();

	FTransform FromTransform = DefaultSyncState ? DefaultSyncState->GetTransform_WorldSpace() : FTransform::Identity;
	const FVector& ToLocation = TargetTransform.GetLocation();
	FQuat ToRotation = (DefaultSyncState && bUseActorRotation) ? FromTransform.GetRotation() : TargetTransform.GetRotation();
	FTransform TeleportTransform(ToRotation, TargetTransform.GetLocation());
	if (CanTeleport(TeleportTransform, false, OutputState))
	{
		// Then we need to teleport
		Teleport(TeleportTransform, TimeStep, OutputState);

		AddEvent(MakeShared<FTeleportSucceededEventData>(TimeStep, FromTransform.GetLocation(), FromTransform.GetRotation(), ToLocation, ToRotation));

#if !UE_BUILD_SHIPPING
		const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>();
		if (SimInputs && SimInputs->OwningActor)
		{
			UE_LOGF(LogChaosMover, Log, "%ls: Actor %ls teleported to %ls, %ls, teleport frame = %d)",
				*ToString(SimInputs->OwningActor->GetNetMode()), *GetNameSafe(SimInputs->OwningActor),
				*ToLocation.ToString(), *FRotator(ToRotation).ToString(), TimeStep.ServerFrame);
		}
#endif // !UE_BUILD_SHIPPING
	}
	else
	{
		ETeleportFailureReason FailureReason = ETeleportFailureReason::Reason_NotAvailable;
		AddEvent(MakeShared<FTeleportFailedEventData>(TimeStep, FromTransform.GetLocation(), FromTransform.GetRotation(), ToLocation, ToRotation, FailureReason));

#if !UE_BUILD_SHIPPING
		const FChaosMoverSimulationDefaultInputs* SimInputs = LocalSimInput.FindDataByType<FChaosMoverSimulationDefaultInputs>();
		if (SimInputs && SimInputs->OwningActor)
		{
			UE_LOGF(LogChaosMover, Log, "%ls: Actor %ls could NOT teleport to %ls, %ls, teleport frame = %d. Reason = %ls",
				*ToString(SimInputs->OwningActor->GetNetMode()), *GetNameSafe(SimInputs->OwningActor),
				*ToLocation.ToString(), *FRotator(ToRotation).ToString(), TimeStep.ServerFrame,
				*StaticEnum<ETeleportFailureReason>()->GetNameStringByValue(static_cast<int64>(FailureReason)));
		}
#endif // !UE_BUILD_SHIPPING
	}
}

void UChaosMoverSimulation::ApplyAction_Internal(const TInstancedStruct<FNetworkPhysicsActionPayload>& ActionInstance)
{
	if (const FChaosMoverInstantMovementEffectAction* Action = ActionInstance.GetPtr<FChaosMoverInstantMovementEffectAction>())
	{
		if (ensure(Action->Effect.IsValid()))
		{
			TSharedPtr<FInstantMovementEffect> Effect(Action->Effect.Get().Clone());
			QueueInstantMovementEffect_Internal(MoveTemp(Effect), /* bShouldRollBack = */ true);
		}
		return;
	}

	if (const FChaosMoverLayeredMoveAction* Action = ActionInstance.GetPtr<FChaosMoverLayeredMoveAction>())
	{
		if (ensure(Action->Move.IsValid()))
		{
			TSharedPtr<FLayeredMoveBase> Move(Action->Move.Get().Clone());
			QueueLayeredMove_Internal(MoveTemp(Move), /* bShouldRollBack = */ true);
		}
		return;
	}

	if (const FChaosMoverLayeredMoveInstanceAction* Action = ActionInstance.GetPtr<FChaosMoverLayeredMoveInstanceAction>())
	{
		if (ensure(Action->MoveLogicClass && Action->InstancedData.IsValid()))
		{
			TSharedRef<FLayeredMoveInstancedData> Data(Action->InstancedData.Get().Clone());
			QueueLayeredMoveInstance_Internal(Action->MoveLogicClass, MoveTemp(Data), /* bShouldRollBack = */ true);
		}
		return;
	}
}

#undef LOCTEXT_NAMESPACE
