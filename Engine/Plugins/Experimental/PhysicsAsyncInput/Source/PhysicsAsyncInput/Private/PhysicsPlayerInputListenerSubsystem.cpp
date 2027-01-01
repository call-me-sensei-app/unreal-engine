// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PhysicsPlayerInputListenerSubsystem.h"

#include "CoreGlobals.h"
#include "Engine/World.h"
#include "EnhancedInputAsyncListener.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputSubsystems.h"
#include "HAL/IConsoleManager.h"
#include "HAL/InputThread.h"
#include "Misc/CoreMisc.h"
#include "PBDRigidsSolver.h"
#include "Physics/Experimental/PhysScene_Chaos.h"
#include "PhysicsAsyncInputLog.h"
#include "PhysicsAsyncInputSettings.h"
#include "PhysicsAsyncInputSimCallback.h"
#include "Stats/Stats.h"

namespace PhysicsAsyncInputCVars
{
	static bool bEnablePhysicsThreadInput = true;
	static FAutoConsoleVariableRef CVarEnablePhysicsThreadInput(
		TEXT("PhysicsAsyncInput.Enable"),
		bEnablePhysicsThreadInput,
		TEXT("When true, input components pushed onto the Physics Player Input Listener subsystem are evaluated on the physics thread"));

	static bool bRestrictMirrorToListenedActions = true;
	static FAutoConsoleVariableRef CVarRestrictMirrorToListenedActions(
		TEXT("PhysicsAsyncInput.RestrictMirrorToListenedActions"),
		bRestrictMirrorToListenedActions,
		TEXT("When true, the physics-thread player input only keeps the key mappings of actions bound on its pushed input components (plus their chord dependencies), instead of every mapping of the authoritative player"));

	static bool bForwardSimulatedKeys = true;
	static FAutoConsoleVariableRef CVarForwardSimulatedKeys(
		TEXT("PhysicsAsyncInput.ForwardSimulatedKeys"),
		bForwardSimulatedKeys,
		TEXT("When true, simulated key events a registered player input receives on the game thread (synthetic touch keys, key injection) are forwarded to its physics-thread player input"));
}

UPhysicsPlayerInputListenerSubsystem* UPhysicsPlayerInputListenerSubsystem::Get(const UWorld* World)
{
	return World ? World->GetSubsystem<UPhysicsPlayerInputListenerSubsystem>() : nullptr;
}

bool UPhysicsPlayerInputListenerSubsystem::ShouldCreateSubsystem(UObject* Outer) const
{
	if (!Super::ShouldCreateSubsystem(Outer))
	{
		return false;
	}

	// Input consumers are meaningless without a local player pumping real devices.
	return !IsRunningCommandlet() && !IsRunningDedicatedServer();
}

bool UPhysicsPlayerInputListenerSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void UPhysicsPlayerInputListenerSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	Listener = NewObject<UEnhancedInputAsyncListener>(this);
	Listener->Initialize(*this);
}

void UPhysicsPlayerInputListenerSubsystem::Deinitialize()
{
	if (Listener)
	{
		Listener->ReleaseSources();
	}

	DeactivatePhysicsRoute(/*bBlockOnInFlightEvaluation*/ true);

	if (Listener)
	{
		Listener->Reset();
	}

	Super::Deinitialize();
}

const TCHAR* UPhysicsPlayerInputListenerSubsystem::GetConsumerNamePrefix() const
{
	return TEXT("PhysicsAsyncInputConsumer");
}

bool UPhysicsPlayerInputListenerSubsystem::ShouldRestrictMirrorToListenedActions() const
{
	return PhysicsAsyncInputCVars::bRestrictMirrorToListenedActions;
}

bool UPhysicsPlayerInputListenerSubsystem::ShouldForwardSimulatedKeys() const
{
	return PhysicsAsyncInputCVars::bForwardSimulatedKeys;
}

void UPhysicsPlayerInputListenerSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);
	
	ReconcileRoute();
}

void UPhysicsPlayerInputListenerSubsystem::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	const UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return;
	}

	Listener->BeginUpdate(World->IsPaused());

	ReconcileRoute();

	Listener->EndUpdate();

	// Judged here, after every BeginPlay, rather than at registration or route activation:
	// level-scoped setup like a placed actor forcing input.UseInputThread on in its BeginPlay runs
	// in between and would make an earlier check a false positive.
	if (!PhysicsAsyncInputCVars::bEnablePhysicsThreadInput || FInputThread::IsRunning())
	{
		// Re-arm the diagnostics: pending bind-time checks predate the disable or the thread start.
		bWarnedMissingInputThread = false;
		PendingStarvationChecks.Reset();
	}
	else
	{
		for (const FString& BindingContextName : PendingStarvationChecks)
		{
			UE_LOGF(LogPhysicsAsyncInput, Error,
				"'%ls' was registered with the physics input listener while the input thread is not running - it rides the game-thread route until the thread is up. "
				"Enable input.UseInputThread for physics-thread evaluation, or set PhysicsAsyncInput.Enable 0 to silence this.",
				*BindingContextName);
		}
		PendingStarvationChecks.Reset();

		if (!bWarnedMissingInputThread)
		{
			UE_LOGF(LogPhysicsAsyncInput, Warning,
				"PhysicsAsyncInput.Enable is set but the input thread is not running - pushed components ride the game-thread route until it is. Enable input.UseInputThread for physics-thread evaluation.");
			bWarnedMissingInputThread = true;
		}
	}
}

bool UPhysicsPlayerInputListenerSubsystem::IsTickableWhenPaused() const
{
	return true;
}

TStatId UPhysicsPlayerInputListenerSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UPhysicsPlayerInputListenerSubsystem, STATGROUP_Tickables);
}

void UPhysicsPlayerInputListenerSubsystem::QueueInputThreadStarvationCheck(const UObject* BindingContext)
{
	if (PhysicsAsyncInputCVars::bEnablePhysicsThreadInput)
	{
		PendingStarvationChecks.Add(GetNameSafe(BindingContext));
	}
}

void UPhysicsPlayerInputListenerSubsystem::RegisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem)
{
	UClass* MirrorClass = GetDefault<UPhysicsAsyncInputSettings>()->GetPhysicsPlayerInputClass();
	if (!Listener->RegisterEnhancedInputSubsystem(Subsystem, MirrorClass))
	{
		return;
	}

	QueueInputThreadStarvationCheck(Subsystem);

	UE_LOGF(LogPhysicsAsyncInput, Log, "Registered %ls with the physics input listener (%d registration(s)).", *GetNameSafe(Subsystem), Listener->GetNumRegistrations());

	// The first registration is what arms the route (activation is registration-gated).
	ReconcileRoute();

	// Late-arriving registrations can change who the engine considers primary relative to the
	// consumers latched at earlier activations (e.g. the fallback path ran with no first player).
	Listener->RefreshPrimaryConsumerRouting();
}

void UPhysicsPlayerInputListenerSubsystem::UnregisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem)
{
	if (Listener->UnregisterEnhancedInputSubsystem(Subsystem))
	{
		// The route needs a minimum of one registration. Thus the last unregistration turns the route off.
		ReconcileRoute();
	}
}

void UPhysicsPlayerInputListenerSubsystem::PushInputComponent(UEnhancedInputComponent* Component, UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	check(IsInGameThread());

	if (Component == nullptr)
	{
		return;
	}

	if (!Listener->HasTargetRegistration(ForPlayer))
	{
		UE_LOGF(LogPhysicsAsyncInput, Error, "PushInputComponent('%ls') with no matching registration - call RegisterEnhancedInputSubsystem first.", *GetNameSafe(Component));
		return;
	}

	if (Listener->PushInputComponent(Component, ForPlayer))
	{
		QueueInputThreadStarvationCheck(Component);
	}
}

void UPhysicsPlayerInputListenerSubsystem::PopInputComponent(UEnhancedInputComponent* Component)
{
	Listener->PopInputComponent(Component);
}

void UPhysicsPlayerInputListenerSubsystem::StartContinuousInputInjectionForAction(const UInputAction* Action, FInputActionValue RawValue, UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	Listener->StartContinuousInputInjectionForAction(Action, RawValue, ForPlayer);
}

void UPhysicsPlayerInputListenerSubsystem::StopContinuousInputInjectionForAction(const UInputAction* Action, UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	Listener->StopContinuousInputInjectionForAction(Action, ForPlayer);
}

uint64 UPhysicsPlayerInputListenerSubsystem::GetLastPressEventCycles() const
{
	return Listener->GetLastPressEventCycles();
}

void UPhysicsPlayerInputListenerSubsystem::ReconcileRoute()
{
	const UWorld* World = GetWorld();

	// Route viability is the actual pipeline state, not just the CVar: without a running input
	// thread the pump proxy is never installed and the consumers receive nothing (keyboard/mouse
	// AND gamepad), so pushed components would be evaluated nowhere - including when an unrelated
	// hotfix flips input.UseInputThread off. Falling back keeps them on the always-working
	// game-thread route; the Tick diagnostics still name the why. Registrations gate activation so
	// idle worlds (and dedicated-server PIE worlds, which never register a local player) don't pay
	// a sim callback and a per-step lock for nothing.
	const bool bWantPhysicsRoute = PhysicsAsyncInputCVars::bEnablePhysicsThreadInput
		&& FInputThread::IsRunning()
		&& Listener->GetNumRegistrations() > 0
		&& World != nullptr && World->GetNetMode() != NM_DedicatedServer;

	const bool bPhysicsRouteActive = Listener->IsAsyncRouteActive();
	if (bWantPhysicsRoute && !bPhysicsRouteActive)
	{
		Listener->RemoveGameThreadForwarding();
		ActivatePhysicsRoute();
	}
	else if (!bWantPhysicsRoute && bPhysicsRouteActive)
	{
		DeactivatePhysicsRoute(/*bBlockOnInFlightEvaluation*/ false);
	}
}

bool UPhysicsPlayerInputListenerSubsystem::ActivatePhysicsRoute()
{
	UWorld* World = GetWorld();
	FPhysScene* PhysScene = World ? World->GetPhysicsScene() : nullptr;
	Chaos::FPhysicsSolver* Solver = PhysScene ? PhysScene->GetSolver() : nullptr;
	if (Solver == nullptr)
	{
		if (!bWarnedMissingSolver)
		{
			UE_LOGF(LogPhysicsAsyncInput, Warning, "PhysicsAsyncInput.Enable is set but %ls has no physics solver; will retry.", *GetNameSafe(World));
			bWarnedMissingSolver = true;
		}
		return false;
	}
	bWarnedMissingSolver = false;

	Listener->ActivateAsyncRoute();

	// Safe to publish the state after creation: the registration only reaches the physics thread
	// with the next solver advance, later this frame.
	SimCallback = Solver->CreateAndRegisterSimCallbackObject_External<FPhysicsAsyncInputSimCallback>();
	SimCallback->SetThreadState(Listener->GetThreadState());

	UE_LOGF(LogPhysicsAsyncInput, Log, "Physics-thread input route activated for %ls.", *GetNameSafe(World));
	return true;
}

void UPhysicsPlayerInputListenerSubsystem::DeactivatePhysicsRoute(const bool bBlockOnInFlightEvaluation)
{
	const bool bWasPhysicsRouteActive = Listener && Listener->IsAsyncRouteActive();

	// False means that a physics-thread evaluation holds the lock. ReconcileRoute tries again on the next tick.
	if (Listener && !Listener->DeactivateAsyncRoute(bBlockOnInFlightEvaluation))
	{
		return;
	}

	if (SimCallback != nullptr)
	{
		// The solver owns the callback; if it is already gone (world teardown) it freed it.
		UWorld* World = GetWorld();
		FPhysScene* PhysScene = World ? World->GetPhysicsScene() : nullptr;
		if (Chaos::FPhysicsSolver* Solver = PhysScene ? PhysScene->GetSolver() : nullptr)
		{
			Solver->UnregisterAndFreeSimCallbackObject_External(SimCallback);
		}
		SimCallback = nullptr;
	}

	if (bWasPhysicsRouteActive)
	{
		UE_LOGF(LogPhysicsAsyncInput, Log, "Physics-thread input route deactivated for %ls.", *GetNameSafe(GetWorld()));
	}
}
