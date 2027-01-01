// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EnhancedInputAsyncListener.h"

#include "Algo/StableSort.h"
#include "Engine/Engine.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "EnhancedInputAsyncListenerConsumer.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputModule.h"
#include "EnhancedInputSubsystems.h"
#include "EnhancedPlayerInputAsyncMirror.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInput.h"
#include "GameFramework/WorldSettings.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "GenericPlatform/GenericPlatformInputPump.h"
#include "HAL/PlatformTime.h"
#include "InputCoreTypes.h"
#include "Logging/LogMacros.h"
#include "Misc/Optional.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopeTryLock.h"
#include "UObject/GarbageCollection.h"

void IEnhancedInputAsyncListenerLane::HandleKeyEvent(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, const FInputKeyEventArgs& Args)
{
	Registration.PlayerInput->InputKey(Args);
}

void IEnhancedInputAsyncListenerLane::HandleFlush(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, uint64 EventTimestamp, EInputFlushReason Reason)
{
	Registration.PlayerInput->FlushPressedKeys();
}

uint64 IEnhancedInputAsyncListenerLane::DrainConsumers(FEnhancedInputAsyncListenerRegistration& Registration, const float DeltaSeconds, const bool bCoalesceGameAnalogAxes)
{
	Registration.PlatformConsumer->DrainToPlayerInput(*this, Registration, EInputEventChannel::Platform, DeltaSeconds);

	Registration.GameConsumer->SetCoalesceAnalogAxis(bCoalesceGameAnalogAxes);
	Registration.GameConsumer->DrainToPlayerInput(*this, Registration, EInputEventChannel::Game, DeltaSeconds);

	return FMath::Min(Registration.PlatformConsumer->GetLastDrainStamp().DrainCycles, Registration.GameConsumer->GetLastDrainStamp().DrainCycles);
}

void IEnhancedInputAsyncListenerLane::EvaluateRegistrations(TArrayView<FEnhancedInputAsyncListenerRegistration> Registrations, const float DeltaSeconds, const bool bGamePaused)
{
	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		if (Registration.PlayerInput == nullptr || Registration.Mirror == nullptr || !Registration.PlatformConsumer.IsValid() || !Registration.GameConsumer.IsValid())
		{
			continue;
		}

		DrainConsumers(Registration, DeltaSeconds, /*bCoalesceGameAnalogAxes*/ true);

		// Apply the simulated key events after both drains. Then a flush that the consumers replay cannot
		// clear a simulated press that followed it on the game thread.
		Registration.Mirror->ApplySimulatedKeyEvents();

		Registration.Mirror->ApplyContinuousInjections();
		Registration.PlayerInput->Tick(DeltaSeconds);
		Registration.PlayerInput->ProcessInputStack(ObjectPtrDecay(Registration.StackSnapshot), DeltaSeconds, bGamePaused);
	}
}

void FEnhancedInputAsyncListenerThreadState::Evaluate(float DeltaSeconds)
{
	if (!bEvaluationActive.load(std::memory_order_acquire))
	{
		return;
	}

	FScopeLock Lock(&EvaluationLock);

	// Check the flag again under the evaluation lock. Deactivation changes the flag while it holds the lock.
	if (!bEvaluationActive.load(std::memory_order_relaxed))
	{
		return;
	}

	FGCScopeTryGuard GCGuard;
	if (!GCGuard.LockSucceeded())
	{
		return;
	}

	Owner->EvaluateInput(DeltaSeconds);
}

bool FEnhancedInputAsyncListenerThreadState::TryEvaluate(float DeltaSeconds)
{
	if (!bEvaluationActive.load(std::memory_order_acquire))
	{
		return false;
	}

	FScopeTryLock Lock(&EvaluationLock);
	if (!Lock.IsLocked())
	{
		return false;
	}

	// Check the flag again under the evaluation lock. Deactivation changes the flag while it holds the lock.
	if (!bEvaluationActive.load(std::memory_order_relaxed))
	{
		return false;
	}

	FGCScopeTryGuard GCGuard;
	if (!GCGuard.LockSucceeded())
	{
		return false;
	}

	Owner->EvaluateInput(DeltaSeconds);
	return true;
}

void UEnhancedInputAsyncListener::Initialize(IEnhancedInputAsyncListenerLane& InLane)
{
	check(Lane == nullptr);

	Lane = &InLane;
	ThreadState = MakeShared<FEnhancedInputAsyncListenerThreadState>();

	// Make sure that the FKey details are loaded on the game thread.
	FInputKeyManager::Get();

	PlayerInputFlushedHandle = UPlayerInput::OnPlayerInputFlushed.AddUObject(
		this, &UEnhancedInputAsyncListener::HandleAuthoritativePlayerInputFlushed);
}

void UEnhancedInputAsyncListener::ReleaseSources()
{
	UPlayerInput::OnPlayerInputFlushed.Remove(PlayerInputFlushedHandle);
	PlayerInputFlushedHandle.Reset();

	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		if (UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get())
		{
			Source->ControlMappingsRebuiltDelegate.RemoveDynamic(this, &UEnhancedInputAsyncListener::HandleAuthoritativeMappingsRebuilt);
		}
		RemoveGameThreadForwarding(Registration);
	}
}

void UEnhancedInputAsyncListener::Reset()
{
	// The lane deactivates the async route before it calls Reset. If it did not, stop the evaluation here.
	// The driver of the evaluation can hold the thread state longer than this listener lives.
	ensure(!bAsyncRouteActive);

	if (ThreadState.IsValid())
	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		ThreadState->bEvaluationActive.store(false, std::memory_order_release);
		ThreadState->Owner = nullptr;
		Registrations.Empty();
	}
	ThreadState.Reset();
	RetiredConsumers.Reset();
	bAsyncRouteActive = false;
	Lane = nullptr;
}

UWorld* UEnhancedInputAsyncListener::GetListenerWorld() const
{
	const UObject* Outer = GetOuter();
	return Outer ? Outer->GetWorld() : nullptr;
}

void UEnhancedInputAsyncListener::HandleAuthoritativePlayerInputFlushed(UPlayerInput& FlushedPlayerInput)
{
	// Tell the consumers of each matching registration that the source player input was flushed.
	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		const UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get();
		if (Source == nullptr || Source->GetPlayerInput() != &FlushedPlayerInput)
		{
			continue;
		}

		FGenericPlatformInputEvent FlushEvent;
		FlushEvent.EventTimestamp = FPlatformTime::Cycles64();
		FlushEvent.Payload.Emplace<FInputEventFlush>(FInputEventFlush{ EInputFlushReason::PlayerInputFlushed });

		if (Registration.PlatformConsumer.IsValid())
		{
			FGenericPlatformInputEvent EventCopy = FlushEvent;
			Registration.PlatformConsumer->EnqueueEvent(MoveTemp(EventCopy));
		}
		if (Registration.GameConsumer.IsValid())
		{
			FGenericPlatformInputEvent EventCopy = FlushEvent;
			Registration.GameConsumer->EnqueueEvent(MoveTemp(EventCopy));
		}
	}
}

void UEnhancedInputAsyncListener::BeginUpdate(const bool bGamePaused)
{
	// UnregisterConsumers keeps the retired consumers until this point, one tick later. By then, any
	// input-thread dispatch that held a reference to them is complete. Thus the game thread releases
	// the last reference.
	RetiredConsumers.Reset();

	ThreadState->bGamePaused.store(bGamePaused, std::memory_order_relaxed);

	// Snapshot world time dilation and real-time clock on the game thread so async mirror evaluation never reads UWorld / AWorldSettings off-GT.
	// Async lanes supply a world-time delta (e.g. physics solver dt), not a player-controller custom-dilated delta, so use world effective time dilation.
	const UWorld* ListenerWorld = GetListenerWorld();
	const AWorldSettings* WorldSettings = ListenerWorld ? ListenerWorld->GetWorldSettings() : nullptr;
	const float WorldTimeDilation = WorldSettings ? WorldSettings->GetEffectiveTimeDilation() : 1.0f;
	const float WorldRealTimeSeconds = ListenerWorld ? static_cast<float>(ListenerWorld->GetRealTimeSeconds()) : 0.0f;
	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		if (Registration.PlayerInput != nullptr)
		{
			Registration.PlayerInput->SetCachedAsyncTimeDilation(WorldTimeDilation);
			Registration.PlayerInput->SetCachedAsyncRealTimeSeconds(WorldRealTimeSeconds);
		}
	}
}

void UEnhancedInputAsyncListener::EndUpdate()
{
	UpdateRegistrations();

	if (!bAsyncRouteActive)
	{
		UpdateGameThreadForwarding();
	}

	// Discard any input received while the game is paused and the async route is on.
	if (ThreadState->bGamePaused.load(std::memory_order_relaxed) && bAsyncRouteActive)
	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
		{
			if (Registration.PlatformConsumer.IsValid())
			{
				Registration.PlatformConsumer->DiscardQueuedInput();
			}
			if (Registration.GameConsumer.IsValid())
			{
				Registration.GameConsumer->DiscardQueuedInput();
			}
			if (Registration.Mirror != nullptr)
			{
				Registration.Mirror->DiscardSimulatedKeyEvents();
			}
			if (Registration.PlayerInput)
			{
				Registration.PlayerInput->FlushPressedKeys();
			}
		}
	}
}

FEnhancedInputAsyncListenerRegistration* UEnhancedInputAsyncListener::FindRegistration(const UEnhancedInputLocalPlayerSubsystem* Subsystem)
{
	return const_cast<FEnhancedInputAsyncListenerRegistration*>(AsConst(*this).FindRegistration(Subsystem));
}

const FEnhancedInputAsyncListenerRegistration* UEnhancedInputAsyncListener::FindRegistration(const UEnhancedInputLocalPlayerSubsystem* Subsystem) const
{
	return Registrations.FindByPredicate(
		[Subsystem](const FEnhancedInputAsyncListenerRegistration& Registration)
		{
			return Registration.Source.Get() == Subsystem;
		});
}

FEnhancedInputAsyncListenerRegistration* UEnhancedInputAsyncListener::ResolveTargetRegistration(UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	if (ForPlayer != nullptr)
	{
		return FindRegistration(ForPlayer);
	}
	return Registrations.IsEmpty() ? nullptr : &Registrations[0];
}

bool UEnhancedInputAsyncListener::HasTargetRegistration(UEnhancedInputLocalPlayerSubsystem* ForPlayer) const
{
	return ForPlayer != nullptr ? FindRegistration(ForPlayer) != nullptr : !Registrations.IsEmpty();
}

bool UEnhancedInputAsyncListener::RegisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem, UClass* MirrorClass)
{
	check(IsInGameThread());

	if (Subsystem == nullptr || FindRegistration(Subsystem) != nullptr)
	{
		return false;
	}

	const ULocalPlayer* LocalPlayer = Subsystem->GetLocalPlayer<ULocalPlayer>();

	FEnhancedInputAsyncListenerRegistration NewRegistration;
	NewRegistration.Source = Subsystem;
	NewRegistration.PlatformUser = LocalPlayer ? LocalPlayer->GetPlatformUserId() : PLATFORMUSERID_NONE;

	// The lane's object is the Outer, so the mirror resolves its world through the lane.
	NewRegistration.PlayerInput = NewObject<UEnhancedPlayerInput>(GetOuter(), MirrorClass);
	NewRegistration.Mirror = CastChecked<IEnhancedPlayerInputAsyncMirror>(NewRegistration.PlayerInput);

	Subsystem->ControlMappingsRebuiltDelegate.AddUniqueDynamic(this, &UEnhancedInputAsyncListener::HandleAuthoritativeMappingsRebuilt);

	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		FEnhancedInputAsyncListenerRegistration& Registration = Registrations.Add_GetRef(MoveTemp(NewRegistration));

		// Mirror the source now, so that input flows before the next rebuild of the source.
		MirrorRegistration(Registration, *Subsystem);
		SyncContinuousInjections(Registration);

		if (bAsyncRouteActive)
		{
			RegisterConsumers(Registration);
		}
	}

	return true;
}

bool UEnhancedInputAsyncListener::UnregisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem)
{
	check(IsInGameThread());

	const int32 RegistrationIndex = Registrations.IndexOfByPredicate(
		[Subsystem](const FEnhancedInputAsyncListenerRegistration& Registration)
		{
			return Registration.Source.Get() == Subsystem;
		});
	if (RegistrationIndex == INDEX_NONE)
	{
		return false;
	}

	if (Subsystem != nullptr)
	{
		Subsystem->ControlMappingsRebuiltDelegate.RemoveDynamic(this, &UEnhancedInputAsyncListener::HandleAuthoritativeMappingsRebuilt);
	}

	RemoveGameThreadForwarding(Registrations[RegistrationIndex]);
	UnregisterConsumers(Registrations[RegistrationIndex]);

	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		Registrations.RemoveAt(RegistrationIndex);
	}

	RefreshPrimaryConsumerRouting();

	return true;
}

bool UEnhancedInputAsyncListener::PushInputComponent(UEnhancedInputComponent* Component, UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	check(IsInGameThread());

	if (Component == nullptr)
	{
		return false;
	}

	FEnhancedInputAsyncListenerRegistration* Registration = ResolveTargetRegistration(ForPlayer);
	if (Registration == nullptr || Registration->ComponentStack.Contains(Component))
	{
		return false;
	}

	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		Registration->ComponentStack.Add(Component);
		RebuildStackSnapshot(*Registration);

		// The mirror can be restricted to the actions that the stack listens to. Thus a stack change re-mirrors
		// immediately, not on the next update, so that the input of the component does not miss the evaluations
		// between them. Do not gate this on the restriction setting. A mirror that was restricted while the
		// setting was on must widen again after the setting is turned off.
		if (UEnhancedInputLocalPlayerSubsystem* Source = Registration->Source.Get())
		{
			MirrorRegistration(*Registration, *Source);
		}
	}

	// When the async route is off, the game-thread fallback also needs the component on the controller stack
	// immediately.
	if (!bAsyncRouteActive)
	{
		if (APlayerController* ForwardedController = Registration->ForwardedToController.Get())
		{
			ForwardedController->PushInputComponent(Component);
		}
	}

	return true;
}

void UEnhancedInputAsyncListener::PopInputComponent(UEnhancedInputComponent* Component)
{
	check(IsInGameThread());

	if (Component == nullptr)
	{
		return;
	}

	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		if (Registration.ComponentStack.Remove(Component) > 0)
		{
			{
				FScopeLock Lock(&ThreadState->EvaluationLock);
				RebuildStackSnapshot(Registration);

				if (UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get())
				{
					MirrorRegistration(Registration, *Source);
				}
			}

			if (!bAsyncRouteActive)
			{
				if (APlayerController* ForwardedController = Registration.ForwardedToController.Get())
				{
					ForwardedController->PopInputComponent(Component);
				}
			}

			Component->ClearBindingValues();
			return;
		}
	}
}

void UEnhancedInputAsyncListener::StartContinuousInputInjectionForAction(const UInputAction* Action, FInputActionValue RawValue, UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	check(IsInGameThread());

	FEnhancedInputAsyncListenerRegistration* Registration = ResolveTargetRegistration(ForPlayer);
	UEnhancedInputLocalPlayerSubsystem* Source = Registration ? Registration->Source.Get() : nullptr;
	if (Source == nullptr)
	{
		return;
	}

	// The source stays the only owner of the injection, so that the game-thread fallback also sees it.
	Source->StartContinuousInputInjectionForAction(Action, RawValue, {}, {});

	FScopeLock Lock(&ThreadState->EvaluationLock);
	SyncContinuousInjections(*Registration);
}

void UEnhancedInputAsyncListener::StopContinuousInputInjectionForAction(const UInputAction* Action, UEnhancedInputLocalPlayerSubsystem* ForPlayer)
{
	check(IsInGameThread());

	FEnhancedInputAsyncListenerRegistration* Registration = ResolveTargetRegistration(ForPlayer);
	UEnhancedInputLocalPlayerSubsystem* Source = Registration ? Registration->Source.Get() : nullptr;
	if (Source == nullptr)
	{
		return;
	}

	Source->StopContinuousInputInjectionForAction(Action);

	FScopeLock Lock(&ThreadState->EvaluationLock);
	SyncContinuousInjections(*Registration);
}

uint64 UEnhancedInputAsyncListener::GetLastPressEventCycles() const
{
	uint64 LatestCycles = 0;
	for (const FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		if (Registration.PlatformConsumer.IsValid())
		{
			LatestCycles = FMath::Max(LatestCycles, Registration.PlatformConsumer->GetLastPressEventCycles());
		}
		if (Registration.GameConsumer.IsValid())
		{
			LatestCycles = FMath::Max(LatestCycles, Registration.GameConsumer->GetLastPressEventCycles());
		}
	}
	return LatestCycles;
}

void UEnhancedInputAsyncListener::HandleAuthoritativeMappingsRebuilt()
{
	// The delegate has no payload, so every registration re-mirrors. Mirrors are cheap and rare.
	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		Registration.bMirrorPending = true;
	}

	if (Lane != nullptr)
	{
		UE_LOGF(LogEnhancedInput, Log, "%ls: authoritative mappings rebuilt; %d registration(s) marked for re-mirror.", Lane->GetConsumerNamePrefix(), Registrations.Num());
	}
}

void UEnhancedInputAsyncListener::UpdateRegistrations()
{
	for (int32 RegistrationIndex = Registrations.Num() - 1; RegistrationIndex >= 0; --RegistrationIndex)
	{
		FEnhancedInputAsyncListenerRegistration& Registration = Registrations[RegistrationIndex];

		UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get();
		if (Source == nullptr)
		{
			// The local player is gone, for example after a logout or a seamless travel. Remove its registration.
			RemoveGameThreadForwarding(Registration);
			UnregisterConsumers(Registration);
			{
				FScopeLock Lock(&ThreadState->EvaluationLock);
				Registrations.RemoveAt(RegistrationIndex);
			}
			RefreshPrimaryConsumerRouting();
			continue;
		}

		// Keep the platform user of the registration current. The device filter forwards nothing for a stale
		// or unresolved user. A local player can get its platform user after registration.
		const ULocalPlayer* LocalPlayer = Source->GetLocalPlayer<ULocalPlayer>();
		const FPlatformUserId CurrentPlatformUser = LocalPlayer ? LocalPlayer->GetPlatformUserId() : PLATFORMUSERID_NONE;
		if (Registration.PlatformUser != CurrentPlatformUser)
		{
			Registration.PlatformUser = CurrentPlatformUser;
			RefreshPrimaryConsumerRouting();
		}

		// Prune the components whose owners were destroyed without a pop. This breaks the usage contract,
		// but do not crash.
		Registration.ComponentStack.RemoveAll(
			[](const TWeakObjectPtr<UEnhancedInputComponent>& Component)
			{
				return !Component.IsValid();
			});

		{
			FScopeLock Lock(&ThreadState->EvaluationLock);

			// Rebuild the snapshot on every update, not only when the stack membership changes. The game-thread
			// route sorts the controller stack again each frame, so Priority changes at runtime must reorder
			// this lane in the same way. Also, the strong snapshot must drop the pruned components immediately.
			RebuildStackSnapshot(Registration);

			// A change to the restriction setting at runtime must also re-mirror. A change from off to on prunes
			// the mappings. A change from on to off restores the full mapping set. It is possible that no other event
			// triggers either of these.
			if (Registration.bMirrorPending || Registration.bMirrorRestricted != Lane->ShouldRestrictMirrorToListenedActions())
			{
				Registration.bMirrorPending = false;
				MirrorRegistration(Registration, *Source);
			}

			// Poll the injections, because the subsystem has no event for injection changes. Also, UI
			// injectors, for example touch widgets, update their values every frame.
			SyncContinuousInjections(Registration);

			UpdateSimulatedKeyForwarding(Registration);
		}
	}
}

void UEnhancedInputAsyncListener::RebuildStackSnapshot(FEnhancedInputAsyncListenerRegistration& Registration)
{
	Registration.StackSnapshot.Reset();
	for (const TWeakObjectPtr<UEnhancedInputComponent>& Component : Registration.ComponentStack)
	{
		if (UEnhancedInputComponent* LiveComponent = Component.Get())
		{
			Registration.StackSnapshot.Add(LiveComponent);
		}
	}

	// Sort by ascending Priority to match APlayerController::BuildInputStack. Then a switch between the
	// async route and the game-thread fallback does not change how the same components consume input or
	// the order in which they get it.
	Algo::StableSort(Registration.StackSnapshot,
		[](const TObjectPtr<UInputComponent>& A, const TObjectPtr<UInputComponent>& B)
		{
			return A->Priority < B->Priority;
		});
}

void UEnhancedInputAsyncListener::MirrorRegistration(FEnhancedInputAsyncListenerRegistration& Registration, UEnhancedInputLocalPlayerSubsystem& Source)
{
	Registration.Mirror->MirrorFromAuthoritative(Source.GetPlayerInput(), Source.GetUserSettings());

	Registration.bMirrorRestricted = Lane->ShouldRestrictMirrorToListenedActions();
	if (!Registration.bMirrorRestricted)
	{
		return;
	}

	// The usage contract adds the bindings before the component is pushed. Thus the bindings of the stack
	// are the complete listener set for this lane.
	TSet<TObjectPtr<const UInputAction>> ListenedActions;
	for (const TWeakObjectPtr<UEnhancedInputComponent>& Component : Registration.ComponentStack)
	{
		const UEnhancedInputComponent* LiveComponent = Component.Get();
		if (LiveComponent == nullptr)
		{
			continue;
		}

		for (const TUniquePtr<FEnhancedInputActionEventBinding>& Binding : LiveComponent->GetActionEventBindings())
		{
			if (Binding.IsValid() && Binding->GetAction() != nullptr)
			{
				ListenedActions.Add(Binding->GetAction());
			}
		}
		for (const FEnhancedInputActionValueBinding& Binding : LiveComponent->GetAllActionValueBindings())
		{
			if (Binding.GetAction() != nullptr)
			{
				ListenedActions.Add(Binding.GetAction());
			}
		}
	}

	Registration.Mirror->RestrictMirroredMappingsToActions(ListenedActions);
}

void UEnhancedInputAsyncListener::SyncContinuousInjections(FEnhancedInputAsyncListenerRegistration& Registration)
{
	const UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get();
	if (Source == nullptr || Registration.Mirror == nullptr)
	{
		return;
	}

	const TMap<TObjectPtr<const UInputAction>, FInjectedInput>& SourceInjections = Source->GetActiveContinuousInputInjections();

	for (auto It = Registration.MirroredInjections.CreateIterator(); It; ++It)
	{
		if (!SourceInjections.Contains(It.Key()))
		{
			Registration.Mirror->StopContinuousInjection(It.Key());
			It.RemoveCurrent();
		}
	}

	for (const TPair<TObjectPtr<const UInputAction>, FInjectedInput>& SourcePair : SourceInjections)
	{
		const UInputAction* Action = SourcePair.Key;
		if (Action == nullptr)
		{
			continue;
		}

		const FInjectedInput& SourceInjection = SourcePair.Value;
		FInjectedInput* MirroredInjection = Registration.MirroredInjections.Find(Action);

		// A stop and a restart between two syncs leave the action present both times. But the source made
		// new instances of its modifiers and triggers. The mirror must reset its trigger state in the same way.
		if (MirroredInjection == nullptr
			|| MirroredInjection->Modifiers != SourceInjection.Modifiers
			|| MirroredInjection->Triggers != SourceInjection.Triggers)
		{
			Registration.Mirror->StartContinuousInjection(Action, SourceInjection.RawValue, ObjectPtrDecay(SourceInjection.Modifiers), ObjectPtrDecay(SourceInjection.Triggers));
			Registration.MirroredInjections.Add(Action, SourceInjection);
		}
		else
		{
			Registration.Mirror->UpdateContinuousInjectionValue(Action, SourceInjection.RawValue);
		}
	}
}

void UEnhancedInputAsyncListener::UpdateSimulatedKeyForwarding(FEnhancedInputAsyncListenerRegistration& Registration)
{
	UEnhancedPlayerInput* DesiredSource = nullptr;
	if (bAsyncRouteActive && Lane->ShouldForwardSimulatedKeys() && Registration.PlatformConsumer.IsValid())
	{
		if (const UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get())
		{
			DesiredSource = Source->GetPlayerInput();
		}
	}

	if (Registration.Mirror == nullptr || Registration.SimulatedKeySource.Get() == DesiredSource)
	{
		return;
	}

	StopSimulatedKeyForwarding(Registration);
	if (DesiredSource != nullptr)
	{
		Registration.Mirror->StartForwardingSimulatedKeys(DesiredSource);
		Registration.SimulatedKeySource = DesiredSource;
	}
}

void UEnhancedInputAsyncListener::StopSimulatedKeyForwarding(FEnhancedInputAsyncListenerRegistration& Registration)
{
	if (Registration.Mirror != nullptr)
	{
		Registration.Mirror->StopForwardingSimulatedKeys(Registration.SimulatedKeySource.Get());
	}
	Registration.SimulatedKeySource.Reset();
}

void UEnhancedInputAsyncListener::ActivateAsyncRoute()
{
	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
		{
			RegisterConsumers(Registration);
		}
		ThreadState->Owner = this;
		ThreadState->bEvaluationActive.store(true, std::memory_order_release);
	}

	bAsyncRouteActive = true;
}

bool UEnhancedInputAsyncListener::DeactivateAsyncRoute(const bool bBlockOnInFlightEvaluation)
{
	if (ThreadState.IsValid())
	{
		// An evaluation in flight holds the evaluation lock while it runs each user-bound delegate. If the
		// game thread blocks on that lock, it stalls. It deadlocks if a handler waits on game-thread state.
		// Thus a route change waits until the next frame. Teardown has no next frame, so it must block.
		FScopeTryLock TryLock(&ThreadState->EvaluationLock);
		TOptional<FScopeLock> BlockingLock;
		if (!TryLock.IsLocked())
		{
			if (!bBlockOnInFlightEvaluation)
			{
				return false;
			}
			BlockingLock.Emplace(&ThreadState->EvaluationLock);
		}

		const bool bGamePaused = ThreadState->bGamePaused.load(std::memory_order_relaxed);
		for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
		{
			if (Registration.PlayerInput)
			{
				Registration.PlayerInput->FlushPressedKeys();
				Registration.PlayerInput->Tick(SMALL_NUMBER);
				Registration.PlayerInput->ProcessInputStack(ObjectPtrDecay(Registration.StackSnapshot), SMALL_NUMBER, bGamePaused);
			}
		}

		ThreadState->bEvaluationActive.store(false, std::memory_order_release);
		ThreadState->Owner = nullptr;
	}

	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		UnregisterConsumers(Registration);
	}

	bAsyncRouteActive = false;
	return true;
}

bool UEnhancedInputAsyncListener::IsPrimaryRegistration(const FEnhancedInputAsyncListenerRegistration& Registration) const
{
	if (const ULocalPlayer* FirstGamePlayer = GEngine ? GEngine->GetFirstGamePlayer(GetListenerWorld()) : nullptr)
	{
		return Registration.PlatformUser.IsValid() && Registration.PlatformUser == FirstGamePlayer->GetPlatformUserId();
	}

	// If there is no first player to compare with, use the first registration.
	return !Registrations.IsEmpty() && &Registrations[0] == &Registration;
}

void UEnhancedInputAsyncListener::RefreshPrimaryConsumerRouting()
{
	// The async drain reads the filter fields. Thus, as with all other consumer changes, writes hold
	// the evaluation lock.
	FScopeLock Lock(&ThreadState->EvaluationLock);

	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		const bool bIsPrimary = IsPrimaryRegistration(Registration);
		for (const TSharedPtr<FEnhancedInputAsyncListenerConsumer>& Consumer : { Registration.PlatformConsumer, Registration.GameConsumer })
		{
			if (Consumer.IsValid())
			{
				Consumer->SetUserFilter(Registration.PlatformUser, bIsPrimary);
			}
		}
	}
}

void UEnhancedInputAsyncListener::RegisterConsumers(FEnhancedInputAsyncListenerRegistration& Registration)
{
	if (Registration.PlatformConsumer.IsValid() || Registration.PlayerInput == nullptr)
	{
		return;
	}

	// Make new consumers for each activation, so that events which a previous activation did not drain
	// cannot replay. Keyboard and mouse events have no user, so only the registration of the primary
	// local player gets them. Device events go to the registration of their platform user.
	const bool bIsPrimary = IsPrimaryRegistration(Registration);
	const int32 UserIndex = Registration.PlatformUser.GetInternalId();
	const TCHAR* NamePrefix = Lane->GetConsumerNamePrefix();

	Registration.PlatformConsumer = MakeShared<FEnhancedInputAsyncListenerConsumer>(FString::Printf(TEXT("%s_Platform_User%d"), NamePrefix, UserIndex), /*bInCoalesceAnalogAxis*/ false);
	Registration.GameConsumer = MakeShared<FEnhancedInputAsyncListenerConsumer>(FString::Printf(TEXT("%s_Game_User%d"), NamePrefix, UserIndex), /*bInCoalesceAnalogAxis*/ true);

	for (const TSharedPtr<FEnhancedInputAsyncListenerConsumer>& Consumer : { Registration.PlatformConsumer, Registration.GameConsumer })
	{
		Consumer->SetTargetPlayerInput(Registration.PlayerInput);
		Consumer->SetUserFilter(Registration.PlatformUser, /*bInAcceptUserlessEvents*/ bIsPrimary);
	}

	// These consumers send device input to gameplay without the game-thread routing. Thus the pump must
	// hold back that input whenever the game-thread routing would hold it back, that is, when the
	// developer console is open.
	FGenericPlatformInputPump::Get().RegisterConsumer(Registration.PlatformConsumer.ToSharedRef(), EInputEventChannel::Platform, EInputConsumerRouting::DirectToGameplay);
	FGenericPlatformInputPump::Get().RegisterConsumer(Registration.GameConsumer.ToSharedRef(), EInputEventChannel::Game, EInputConsumerRouting::DirectToGameplay);
}

void UEnhancedInputAsyncListener::UnregisterConsumers(FEnhancedInputAsyncListenerRegistration& Registration)
{
	if (Registration.PlatformConsumer.IsValid())
	{
		FGenericPlatformInputPump::Get().UnregisterConsumer(Registration.PlatformConsumer.ToSharedRef());
	}
	if (Registration.GameConsumer.IsValid())
	{
		FGenericPlatformInputPump::Get().UnregisterConsumer(Registration.GameConsumer.ToSharedRef());
	}

	auto RetireConsumer = [this](TSharedPtr<FEnhancedInputAsyncListenerConsumer>& Consumer)
	{
		if (Consumer.IsValid())
		{
			Consumer->DiscardQueuedInput();
			Consumer->SetTargetPlayerInput(nullptr);
			RetiredConsumers.Add(MoveTemp(Consumer));
		}
	};

	if (ThreadState.IsValid())
	{
		FScopeLock Lock(&ThreadState->EvaluationLock);
		StopSimulatedKeyForwarding(Registration);
		RetireConsumer(Registration.PlatformConsumer);
		RetireConsumer(Registration.GameConsumer);
	}
	else
	{
		// Only a second teardown can get here. Stay null-safe, as the callers do.
		StopSimulatedKeyForwarding(Registration);
		RetireConsumer(Registration.PlatformConsumer);
		RetireConsumer(Registration.GameConsumer);
	}
}

void UEnhancedInputAsyncListener::UpdateGameThreadForwarding()
{
	UWorld* World = GetListenerWorld();

	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		const UEnhancedInputLocalPlayerSubsystem* Source = Registration.Source.Get();
		const ULocalPlayer* LocalPlayer = Source ? Source->GetLocalPlayer<ULocalPlayer>() : nullptr;
		APlayerController* DesiredController = LocalPlayer ? LocalPlayer->GetPlayerController(World) : nullptr;

		if (Registration.ForwardedToController.Get() != DesiredController)
		{
			RemoveGameThreadForwarding(Registration);
		}

		if (DesiredController == nullptr || Registration.ForwardedToController.IsValid())
		{
			continue;
		}

		// The player input of the controller evaluates the authoritative contexts against each component
		// on its stack. Thus the game-thread fallback needs only a push of the components.
		for (const TWeakObjectPtr<UEnhancedInputComponent>& Component : Registration.ComponentStack)
		{
			if (UEnhancedInputComponent* LiveComponent = Component.Get())
			{
				DesiredController->PushInputComponent(LiveComponent);
			}
		}
		Registration.ForwardedToController = DesiredController;
	}
}

void UEnhancedInputAsyncListener::RemoveGameThreadForwarding()
{
	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		RemoveGameThreadForwarding(Registration);
	}
}

void UEnhancedInputAsyncListener::RemoveGameThreadForwarding(FEnhancedInputAsyncListenerRegistration& Registration)
{
	if (APlayerController* ForwardedController = Registration.ForwardedToController.Get())
	{
		for (const TWeakObjectPtr<UEnhancedInputComponent>& Component : Registration.ComponentStack)
		{
			if (UEnhancedInputComponent* LiveComponent = Component.Get())
			{
				ForwardedController->PopInputComponent(LiveComponent);
			}
		}
	}
	Registration.ForwardedToController.Reset();
}

void UEnhancedInputAsyncListener::EvaluateInput(float DeltaSeconds)
{
	// This runs on the lane thread, under ThreadState->EvaluationLock. The UPROPERTYs of this listener
	// root every UObject that this function touches. Game-thread evaluation never changes these objects.
	UE::Input::FScopedAllowOffGameThreadInputEvaluation AllowOffGameThreadEvaluation;

	const bool bGamePaused = ThreadState->bGamePaused.load(std::memory_order_relaxed);

	EvaluationCount.fetch_add(1, std::memory_order_relaxed);

	Lane->EvaluateRegistrations(Registrations, DeltaSeconds, bGamePaused);
}
