// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncPlayerInputLane.h"

#include "Containers/Map.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputSubsystems.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GenericPlatform/AsyncInputConsumer.h"
#include "GenericPlatform/GenericApplication.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "GenericPlatform/GenericPlatformInputPump.h"
#include "HAL/IConsoleManager.h"
#include "HAL/InputThread.h"
#include "HAL/PlatformTime.h"
#include "InputAction.h"
#include "InputKeyEventArgs.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopeTryLock.h"
#include "RenderAsyncLocalPlayerInput.h"
#include "RenderAsyncPlayerInputDriver.h"
#include "GameFramework/PlayerInput.h"
#include "RenderAsyncPlayerInputLog.h"
#include "RenderAsyncPlayerInputMirror.h"
#include "Templates/AlignmentTemplates.h"
#include "Templates/Casts.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/ObjectKey.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(RenderAsyncPlayerInputLane)

namespace UE::RenderAsyncPlayerInput::Private
{
	static bool bEnableRenderAsyncPlayerInput = false;
	static FAutoConsoleVariableRef CVarEnableRenderAsyncPlayerInput(
		TEXT("RenderAsyncPlayerInput.Enable"),
		bEnableRenderAsyncPlayerInput,
		TEXT("When true, actions bound via BindPredictedAction / BindPredictedEvent also run on the render input lane for input no game tick has consumed yet. Needs the input thread (input.UseInputThread)."));

	/** The lane of each world. Game thread. */
	static TMap<TObjectKey<UWorld>, TWeakObjectPtr<URenderAsyncPlayerInputLane>> GLanes;
}

URenderAsyncPlayerInputLane::URenderAsyncPlayerInputLane()
	: Driver(UE::RenderAsyncPlayerInput::Private::MakeDefaultDriver())
{
}

URenderAsyncPlayerInputLane::~URenderAsyncPlayerInputLane() = default;

void URenderAsyncPlayerInputLane::BeginDestroy()
{
	UPlayerInput::OnInputStackEvaluated.Remove(StackEvaluatedHandle);
	if (!ensure(Listener == nullptr))
	{
		ShutdownListener();
	}

	Super::BeginDestroy();
}

URenderAsyncPlayerInputLane* URenderAsyncPlayerInputLane::FindForWorld(const UWorld* World)
{
	check(IsInGameThread());
	const TWeakObjectPtr<URenderAsyncPlayerInputLane>* Lane = UE::RenderAsyncPlayerInput::Private::GLanes.Find(World);
	return Lane ? Lane->Get() : nullptr;
}

void URenderAsyncPlayerInputLane::Initialize()
{
	check(IsInGameThread());
	SecondsPerCycle = FPlatformTime::GetSecondsPerCycle64();
	UE::RenderAsyncPlayerInput::Private::GLanes.Add(GetWorld(), this);
}

void URenderAsyncPlayerInputLane::Deinitialize()
{
	check(IsInGameThread());

	ShutdownListener();

	for (const FPredictedBinding& Binding : Bindings)
	{
		Binding.Storage->InvalidatePresented();
	}
	Bindings.Reset();
	UpdateStackSubscription();
	BoundActions.Reset();

	UE::RenderAsyncPlayerInput::Private::GLanes.Remove(GetWorld());
}

void URenderAsyncPlayerInputLane::SetDriver(TSharedPtr<IRenderAsyncPlayerInputDriver> InDriver)
{
	check(IsInGameThread());

	const bool bWasLive = IsLive();
	if (bWasLive)
	{
		DeactivateRoute();
	}
	if (InDriver.IsValid())
	{
		Driver = MoveTemp(InDriver);
	}
	else
	{
		Driver = UE::RenderAsyncPlayerInput::Private::MakeDefaultDriver();
	}
	if (bWasLive)
	{
		ActivateRoute();
	}
}

bool URenderAsyncPlayerInputLane::IsEnabled() const
{
	return UE::RenderAsyncPlayerInput::Private::bEnableRenderAsyncPlayerInput;
}

bool URenderAsyncPlayerInputLane::CanListen() const
{
	bool bInputThreadRunning = FInputThread::IsRunning();
#if WITH_DEV_AUTOMATION_TESTS
	if (InputThreadRunningOverrideForTests.IsSet())
	{
		bInputThreadRunning = InputThreadRunningOverrideForTests.GetValue();
	}
#endif
	const UWorld* World = GetWorld();
	return IsEnabled()
		&& !Bindings.IsEmpty()
		&& bInputThreadRunning
		&& World != nullptr && World->GetNetMode() != NM_DedicatedServer;
}

void URenderAsyncPlayerInputLane::UpdateStackSubscription()
{
	if (Bindings.IsEmpty())
	{
		UPlayerInput::OnInputStackEvaluated.Remove(StackEvaluatedHandle);
		StackEvaluatedHandle.Reset();
	}
	else if (!StackEvaluatedHandle.IsValid())
	{
		StackEvaluatedHandle = UPlayerInput::OnInputStackEvaluated.AddUObject(this, &ThisClass::HandleInputStackEvaluated);
	}
}

void URenderAsyncPlayerInputLane::HandleInputStackEvaluated(UPlayerInput& Input, TConstArrayView<UInputComponent*> Stack)
{
	const APlayerController* PC = Input.GetOuterAPlayerController();
	if (!PC || PC->PlayerInput != &Input || PC->GetWorld() != GetWorld())
	{
		return;
	}

	for (FPredictedBinding& Binding : Bindings)
	{
		const UEnhancedInputComponent* Source = Binding.SourceComponent.Get();
		if (Source && Stack.Contains(Source))
		{
			Binding.EvaluatedBy = &Input;
		}
		else if (Binding.EvaluatedBy.Get() == &Input)
		{
			// An empty or blocked pass replaces only this player's previous result.
			Binding.EvaluatedBy.Reset();
		}
	}
}

void URenderAsyncPlayerInputLane::AddStateBinding(
	UEnhancedInputLocalPlayerSubsystem* Player,
	const UEnhancedInputComponent& SourceComponent,
	const uint32 GameBindingHandle,
	const UInputAction& Action,
	const ETriggerEvent TriggerEvent,
	const UE::RenderAsyncPlayerInput::EPredictedInputKind InputKind,
	TSharedRef<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> Storage,
	const UE::RenderAsyncPlayerInput::Private::FPredictedStateHandlerErased Handler)
{
	check(IsInGameThread());

	Bindings.Add(FPredictedBinding{
		NextBindingId++,
		Player,
		&SourceComponent,
		GameBindingHandle,
		&Action,
		TriggerEvent,
		InputKind,
		/*bIsEvent*/ false,
		MoveTemp(Storage),
		Handler,
		{} });
	UpdateStackSubscription();
	BoundActions.AddUnique(&Action);
}

uint64 URenderAsyncPlayerInputLane::AddEventBinding(
	UEnhancedInputLocalPlayerSubsystem* Player,
	const UEnhancedInputComponent& SourceComponent,
	const UInputAction& Action,
	const ETriggerEvent TriggerEvent,
	TSharedRef<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> EligibilityStorage,
	const UE::RenderAsyncPlayerInput::Private::FPredictedEventHandlerErased Handler)
{
	check(IsInGameThread());

	const uint64 Id = NextBindingId++;
	Bindings.Add(FPredictedBinding{
		Id,
		Player,
		&SourceComponent,
		/*GameBindingHandle*/ 0,
		&Action,
		TriggerEvent,
		UE::RenderAsyncPlayerInput::EPredictedInputKind::Delta,
		/*bIsEvent*/ true,
		MoveTemp(EligibilityStorage),
		{},
		Handler });
	UpdateStackSubscription();
	BoundActions.AddUnique(&Action);
	return Id;
}

void URenderAsyncPlayerInputLane::RemoveEventBinding(const UEnhancedInputComponent& SourceComponent, const uint64 BindingId)
{
	check(IsInGameThread());

	RemoveBindings(
		[&SourceComponent, BindingId](const FPredictedBinding& Binding)
		{
			return Binding.bIsEvent && Binding.Id == BindingId && Binding.SourceComponent.Get() == &SourceComponent;
		});
}

void URenderAsyncPlayerInputLane::RemoveBindingsOfComponent(const UEnhancedInputComponent& SourceComponent)
{
	check(IsInGameThread());

	RemoveBindings(
		[&SourceComponent](const FPredictedBinding& Binding)
		{
			return Binding.SourceComponent.Get() == &SourceComponent;
		});
}

void URenderAsyncPlayerInputLane::PruneBindings()
{
	RemoveBindings(
		[](const FPredictedBinding& Binding)
		{
			const UEnhancedInputComponent* Component = Binding.SourceComponent.Get();
			if (Component == nullptr || !Binding.Action.IsValid() || Binding.Storage->IsReleased())
			{
				return true;
			}
			// If the linked GT binding was removed via RemoveBindingByHandle / ClearActionBindings, prune the RT half too.
			if (Binding.GameBindingHandle != 0)
			{
				const bool bGameBindingAlive = Component->GetActionEventBindings().ContainsByPredicate(
					[Handle = Binding.GameBindingHandle](const TUniquePtr<FEnhancedInputActionEventBinding>& Entry)
					{
						return Entry.IsValid() && Entry->GetHandle() == Handle;
					});
				if (!bGameBindingAlive)
				{
					return true;
				}
			}
			return false;
		});
}

void URenderAsyncPlayerInputLane::RemoveBindings(TFunctionRef<bool(const FPredictedBinding& Binding)> ShouldRemove)
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	TArray<TSharedRef<FPredictedStateStorage>, TInlineAllocator<4>> AffectedStorages;
	Bindings.RemoveAll(
		[&AffectedStorages, &ShouldRemove](const FPredictedBinding& Binding)
		{
			const bool bRemove = ShouldRemove(Binding);
			if (bRemove)
			{
				AffectedStorages.Add(Binding.Storage);
			}
			return bRemove;
		});

	if (AffectedStorages.IsEmpty())
	{
		return;
	}

	UpdateStackSubscription();
	BoundActions.Reset();
	for (const FPredictedBinding& Binding : Bindings)
	{
		BoundActions.AddUnique(Binding.Action.Get());
	}

	for (const TSharedRef<FPredictedStateStorage>& Storage : AffectedStorages)
	{
		const bool bStillHasStateBinding = Bindings.ContainsByPredicate(
			[&Storage](const FPredictedBinding& Binding)
			{
				return !Binding.bIsEvent && Binding.Storage == Storage;
			});
		if (!bStillHasStateBinding)
		{
			Storage->InvalidatePresented();
		}
	}
}

void URenderAsyncPlayerInputLane::Tick()
{
	using namespace UE::RenderAsyncPlayerInput::Private;
	check(IsInGameThread());

	PruneBindings();

	// The async listener discards paused input. Drop the route once at the boundary
	// so no paused subframe dispatches an edge or replays a held rate.
	const UWorld* World = GetWorld();
	FWantedPlayerArray Wanted;
	if (CanListen() && World && !World->IsPaused())
	{
		FindWantedPlayers(Wanted);
	}
	if (Wanted.IsEmpty())
	{
		ShutdownListener();
		return;
	}

	if (Listener == nullptr)
	{
		Listener = NewObject<UEnhancedInputAsyncListener>(this);
		Listener->Initialize(*this);

		FScopeLock Lock(&FrameLock);
		ListenerThreadState = Listener->GetThreadState();
	}

	Listener->BeginUpdate(/*bGamePaused*/ false);

	UpdatePlayers(MoveTemp(Wanted));
	if (!IsLive())
	{
		ActivateRoute();
	}

	Listener->EndUpdate();

	Publish();
	Driver->OnPublished(*this);
}

void URenderAsyncPlayerInputLane::ShutdownListener()
{
	if (Listener == nullptr)
	{
		return;
	}

	Listener->ReleaseSources();
	if (IsLive())
	{
		DeactivateRoute();
	}
	for (int32 PlayerIndex = Players.Num() - 1; PlayerIndex >= 0; --PlayerIndex)
	{
		RemovePlayer(PlayerIndex);
	}
	Listener->Reset();
	{
		FScopeLock Lock(&FrameLock);
		ListenerThreadState.Reset();
	}
	Listener = nullptr;
}

void URenderAsyncPlayerInputLane::FindWantedPlayers(FWantedPlayerArray& OutWanted)
{
	TMap<const UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage*, UEnhancedInputLocalPlayerSubsystem*> StorageOwners;

	for (FPredictedBinding& Binding : Bindings)
	{
		// Always reconcile against the component's current owning controller/pawn and input stack eligibility so
		// deferred attachment, pawn re-possession, and PopInputComponent() stay in sync.
		UEnhancedInputLocalPlayerSubsystem* Subsystem = nullptr;
		if (const UEnhancedInputComponent* Component = Binding.SourceComponent.Get())
		{
			const APlayerController* PC = Cast<APlayerController>(Component->GetOwner());
			bool bComponentActive = false;
			if (PC != nullptr)
			{
				bComponentActive = (PC->InputEnabled() && PC->InputComponent == Component)
					|| PC->IsInputComponentInStack(Component);
			}
			else if (const APawn* Pawn = Cast<APawn>(Component->GetOwner()))
			{
				PC = Pawn->GetController<APlayerController>();
				if (PC != nullptr)
				{
					bComponentActive = (Pawn->InputEnabled() && (Pawn->InputComponent == Component || Component->IsRegistered()))
						|| PC->IsInputComponentInStack(Component);
				}
			}

			if (PC && bComponentActive && Binding.EvaluatedBy.IsValid() && Binding.EvaluatedBy.Get() == PC->PlayerInput && Binding.Storage->AcceptsSource(*Component))
			{
				if (const ULocalPlayer* LP = PC->GetLocalPlayer())
				{
					Subsystem = ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(LP);
				}
			}
		}

		// Enforce single-player ownership per storage across deferred attachment, reassignment, and event bindings.
		if (Subsystem != nullptr)
		{
			const UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage* StorageKey = &Binding.Storage.Get();
			if (UEnhancedInputLocalPlayerSubsystem* const* ExistingOwner = StorageOwners.Find(StorageKey))
			{
				if (*ExistingOwner != Subsystem)
				{
					UE_LOGF(LogRenderAsyncPlayerInput, Warning, "URenderAsyncPlayerInputLane: ignoring binding that shares a TPredictedInputStateHandle across two different local players.");
					Subsystem = nullptr;
				}
			}
			else
			{
				StorageOwners.Add(StorageKey, Subsystem);
			}
		}

		Binding.Player = Subsystem;
		if (Subsystem == nullptr)
		{
			continue;
		}
		FWantedPlayer* Entry = OutWanted.FindByPredicate(
			[Subsystem](const FWantedPlayer& Candidate)
			{
				return Candidate.Key == Subsystem;
			});
		if (Entry == nullptr)
		{
			Entry = &OutWanted.Emplace_GetRef(Subsystem, TArray<const FPredictedBinding*>());
		}
		Entry->Value.Add(&Binding);
	}
}

void URenderAsyncPlayerInputLane::UpdatePlayers(FWantedPlayerArray&& Wanted)
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	for (int32 PlayerIndex = Players.Num() - 1; PlayerIndex >= 0; --PlayerIndex)
	{
		const UEnhancedInputLocalPlayerSubsystem* Subsystem = Players[PlayerIndex]->Subsystem.Get();
		const bool bWanted = Subsystem != nullptr && Wanted.ContainsByPredicate(
			[Subsystem](const FWantedPlayer& Candidate)
			{
				return Candidate.Key == Subsystem;
			});
		if (!bWanted)
		{
			RemovePlayer(PlayerIndex);
		}
	}

	for (FWantedPlayer& Entry : Wanted)
	{
		const UEnhancedInputLocalPlayerSubsystem* Subsystem = Entry.Key;
		TSharedRef<FRenderAsyncLocalPlayerInput>* Existing = Players.FindByPredicate(
			[Subsystem](const TSharedRef<FRenderAsyncLocalPlayerInput>& Player)
			{
				return Player->Subsystem.Get() == Subsystem;
			});
		if (Existing == nullptr)
		{
			Listener->RegisterEnhancedInputSubsystem(Entry.Key, URenderAsyncPlayerInputMirror::StaticClass());
			TSharedRef<FRenderAsyncLocalPlayerInput> NewPlayer = MakeShared<FRenderAsyncLocalPlayerInput>();
			NewPlayer->Subsystem = Entry.Key;
			{
				FScopeLock Lock(&FrameLock);
				Players.Add(NewPlayer);
			}
			RebuildPlayer(*NewPlayer, MoveTemp(Entry.Value));
			UE_LOGF(LogRenderAsyncPlayerInput, Verbose, "Render async player input lane: %ls has %d predicted binding(s).", *GetNameSafe(Entry.Key), NewPlayer->Bindings.Num());
			continue;
		}

		// Zero-allocation comparison against Existing->BindingIds.
		const TArray<uint64>& ExistingIds = (*Existing)->BindingIds;
		bool bSameBindings = Entry.Value.Num() == ExistingIds.Num();
		for (int32 Index = 0; bSameBindings && Index < Entry.Value.Num(); ++Index)
		{
			bSameBindings = Entry.Value[Index]->Id == ExistingIds[Index];
		}
		if (!bSameBindings)
		{
			RebuildPlayer(Existing->Get(), MoveTemp(Entry.Value));
		}
	}
}

void URenderAsyncPlayerInputLane::RebuildPlayer(UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput& Player, TArray<const FPredictedBinding*>&& PlayerBindings)
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	if (Player.Capture != nullptr)
	{
		Listener->PopInputComponent(Player.Capture);
		CaptureComponents.Remove(Player.Capture);
	}

	UEnhancedInputComponent* Capture = NewObject<UEnhancedInputComponent>(this);
	FRenderAsyncLocalPlayerInput* PlayerPtr = &Player;
	for (int32 BindingIndex = 0; BindingIndex < PlayerBindings.Num(); ++BindingIndex)
	{
		Capture->BindActionInstanceLambda(PlayerBindings[BindingIndex]->Action.Get(), PlayerBindings[BindingIndex]->TriggerEvent,
			[PlayerPtr, BindingIndex](const FInputActionInstance& Instance)
			{
				PlayerPtr->RecordSample(BindingIndex, Instance);
			});
	}
	CaptureComponents.Add(Capture);

	{
		FScopeLock Lock(&FrameLock);

		// Collect previous slot storages under FrameLock so removed storages are invalidated atomically with the swap
		// (prevents an in-flight WritePresented from re-validating a removed storage).
		TArray<TSharedPtr<FPredictedStateStorage>, TInlineAllocator<4>> PreviousStorages;
		for (const FStateSlot& OldSlot : Player.Slots)
		{
			if (OldSlot.bHasStateBindings && OldSlot.Storage.IsValid())
			{
				PreviousStorages.Add(OldSlot.Storage);
			}
		}

		Player.Capture = Capture;
		const TArray<FPlayerBinding> PreviousBindings = MoveTemp(Player.Bindings);
		const TArray<uint64> PreviousIds = MoveTemp(Player.BindingIds);
		Player.Slots.Reset();
		Player.NumStateBytes = 0;
		for (const FPredictedBinding* Binding : PlayerBindings)
		{
			int32 SlotIndex = Player.Slots.IndexOfByPredicate(
				[Binding](const FStateSlot& Slot)
				{
					return Slot.Storage == Binding->Storage;
				});
			if (SlotIndex == INDEX_NONE)
			{
				FStateSlot& Slot = Player.Slots.AddDefaulted_GetRef();
				Slot.Storage = Binding->Storage;
				Slot.Size = Binding->Storage->GetNumBytes();
				Slot.Offset = Align(Player.NumStateBytes, Binding->Storage->GetAlignment());
				Slot.bHasStateBindings = !Binding->bIsEvent;
				Player.NumStateBytes = Slot.Offset + Slot.Size;
				SlotIndex = Player.Slots.Num() - 1;
			}
			else if (!Binding->bIsEvent)
			{
				Player.Slots[SlotIndex].bHasStateBindings = true;
			}

			FPlayerBinding PlayerBinding;
			PlayerBinding.Slot = SlotIndex;
			PlayerBinding.Mode = Binding->bIsEvent ? EPredictedBindingMode::Event : EPredictedBindingMode::State;
			PlayerBinding.InputKind = Binding->InputKind;
			PlayerBinding.TriggerEvent = Binding->TriggerEvent;
			PlayerBinding.StateHandler = Binding->StateHandler;
			PlayerBinding.EventHandler = Binding->EventHandler;
			Player.Bindings.Add(MoveTemp(PlayerBinding));
			Player.BindingIds.Add(Binding->Id);
		}
		Player.RemapHistory(PreviousIds, PreviousBindings);

		for (const TSharedPtr<FPredictedStateStorage>& OldStorage : PreviousStorages)
		{
			OldStorage->InvalidatePresented();
		}
		for (const FStateSlot& Slot : Player.Slots)
		{
			if (Slot.bHasStateBindings && Slot.Storage.IsValid())
			{
				Slot.Storage->InvalidatePresented();
			}
		}
	}

	Listener->PushInputComponent(Capture, Player.Subsystem.Get());

	FScopeLock Lock(&FrameLock);
	Player.RequestHeldEvaluation();
}

void URenderAsyncPlayerInputLane::RemovePlayer(const int32 PlayerIndex)
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	TSharedRef<FRenderAsyncLocalPlayerInput> Player = Players[PlayerIndex];
	if (Player->Capture != nullptr)
	{
		Listener->PopInputComponent(Player->Capture);
		CaptureComponents.Remove(Player->Capture);
	}
	{
		FScopeLock Lock(&FrameLock);
		Players.RemoveAt(PlayerIndex);
	}
	if (UEnhancedInputLocalPlayerSubsystem* Subsystem = Player->Subsystem.Get())
	{
		Listener->UnregisterEnhancedInputSubsystem(Subsystem);
	}
	for (const FStateSlot& Slot : Player->Slots)
	{
		if (Slot.bHasStateBindings && Slot.Storage.IsValid())
		{
			Slot.Storage->InvalidatePresented();
		}
	}
}

UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput* URenderAsyncPlayerInputLane::FindPlayer(const FEnhancedInputAsyncListenerRegistration& Registration) const
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	const TSharedRef<FRenderAsyncLocalPlayerInput>* Player = Players.FindByPredicate(
		[&Registration](const TSharedRef<FRenderAsyncLocalPlayerInput>& Candidate)
		{
			return Candidate->Subsystem.HasSameIndexAndSerialNumber(Registration.Source);
		});
	return Player ? &Player->Get() : nullptr;
}

void URenderAsyncPlayerInputLane::ActivateRoute()
{
	Listener->RemoveGameThreadForwarding();
	Listener->ActivateAsyncRoute();
	Driver->Start(*this);
	UE_LOGF(LogRenderAsyncPlayerInput, Verbose, "Render async player input lane live for %ls (%d player(s)).", *GetNameSafe(GetWorld()), Players.Num());
}

void URenderAsyncPlayerInputLane::DeactivateRoute()
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	Driver->Stop();
	{
		FScopeLock Lock(&FrameLock);
		Listener->DeactivateAsyncRoute(/*bBlockOnInFlightEvaluation*/ true);

		for (const TSharedRef<FRenderAsyncLocalPlayerInput>& Player : Players)
		{
			Player->ResetFrameState();
		}
	}

	for (const FPredictedBinding& Binding : Bindings)
	{
		Binding.Storage->InvalidatePresented();
	}
	UE_LOGF(LogRenderAsyncPlayerInput, Verbose, "Render async player input lane off for %ls.", *GetNameSafe(GetWorld()));
}

uint64 URenderAsyncPlayerInputLane::ReadGameCut() const
{
#if WITH_DEV_AUTOMATION_TESTS
	if (CutSourceForTests)
	{
		return CutSourceForTests();
	}
#endif
	if (FSlateApplication::IsInitialized())
	{
		return FGenericPlatformInputPump::Get().GetGameInputDrainStamp().DrainCycles;
	}
	return 0;
}

void URenderAsyncPlayerInputLane::Publish()
{
	const uint64 CutCycles = ReadGameCut();
	for (const TSharedRef<UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput>& Player : Players)
	{
		Player->Publish(CutCycles);
	}
}

void URenderAsyncPlayerInputLane::RunFrame()
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	// Non-blocking on FrameLock so a RenderLoop caller never stalls or deadlocks waiting on the game thread.
	FScopeTryLock Lock(&FrameLock);
	if (!Lock.IsLocked() || !ListenerThreadState.IsValid())
	{
		return;
	}

	// Non-blocking TryEvaluate on the listener's EvaluationLock: skips cleanly if GT is rebuilding mappings or GC runs.
	bFrameEvaluated = false;
	if (!ListenerThreadState->TryEvaluate(0.0f) || !bFrameEvaluated)
	{
		return;
	}

	// Handlers are compile-time guaranteed stateless (no UObject `this` pointer and no UObjects in FPredictedInputParams),
	// so Present() runs lock-free against published snapshots with no GC lock needed.
	for (const TSharedRef<FRenderAsyncLocalPlayerInput>& Player : Players)
	{
		Player->Present(SecondsPerCycle);
	}
}

void URenderAsyncPlayerInputLane::EvaluateRegistrations(TArrayView<FEnhancedInputAsyncListenerRegistration> Registrations, float DeltaSeconds, bool bGamePaused)
{
	using namespace UE::RenderAsyncPlayerInput::Private;

	constexpr float UnusedAxisDeltaSeconds = 1.0f / 60.0f;

	for (FEnhancedInputAsyncListenerRegistration& Registration : Registrations)
	{
		FRenderAsyncLocalPlayerInput* Player = FindPlayer(Registration);
		if (Player == nullptr || Registration.PlayerInput == nullptr || !Registration.PlatformConsumer.IsValid() || !Registration.GameConsumer.IsValid())
		{
			continue;
		}

		const uint64 DrainCycles = DrainConsumers(Registration, UnusedAxisDeltaSeconds, /*bCoalesceGameAnalogAxes*/ false);
		Player->Evaluate(Registration, DrainCycles, bGamePaused, SecondsPerCycle);
	}
	bFrameEvaluated = true;
}

void URenderAsyncPlayerInputLane::HandleKeyEvent(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, const FInputKeyEventArgs& Args)
{
#if WITH_DEV_AUTOMATION_TESTS
	if (Channel == EInputEventChannel::Platform && PlatformInputEndCyclesForTests != 0 && Args.EventTimestamp > PlatformInputEndCyclesForTests)
	{
		return;
	}
#endif
	if (UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput* Player = FindPlayer(Registration))
	{
		Player->StageKeyEvent(Channel, Args);
	}
}

void URenderAsyncPlayerInputLane::HandleFlush(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, uint64 EventTimestamp, EInputFlushReason Reason)
{
	if (UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput* Player = FindPlayer(Registration))
	{
		Player->StageFlush(Channel, EventTimestamp, /*bFromGameThread*/ Reason == EInputFlushReason::PlayerInputFlushed);
	}
}

const TCHAR* URenderAsyncPlayerInputLane::GetConsumerNamePrefix() const
{
	return TEXT("RenderAsyncPlayerInputConsumer");
}

bool URenderAsyncPlayerInputLane::ShouldRestrictMirrorToListenedActions() const
{
	return true;
}

bool URenderAsyncPlayerInputLane::ShouldForwardSimulatedKeys() const
{
	return false;
}

#if WITH_DEV_AUTOMATION_TESTS
UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput* URenderAsyncPlayerInputLane::FindPlayerForTests(const UEnhancedInputLocalPlayerSubsystem* Subsystem) const
{
	const TSharedRef<UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput>* Player = Players.FindByPredicate(
		[Subsystem](const TSharedRef<UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput>& Candidate)
		{
			return Candidate->Subsystem.Get() == Subsystem;
		});
	return Player ? &Player->Get() : nullptr;
}
#endif
