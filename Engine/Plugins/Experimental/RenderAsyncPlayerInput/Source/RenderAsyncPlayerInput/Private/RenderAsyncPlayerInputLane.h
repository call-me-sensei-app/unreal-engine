// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "EnhancedInputAsyncListener.h"
#include "HAL/CriticalSection.h"
#include "InputTriggers.h"
#include "Misc/CoreMiscDefines.h"
#include "Misc/Optional.h"
#include "RenderAsyncPlayerInputState.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/Tuple.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/Object.h"
#include "UObject/ObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <atomic>

#include "RenderAsyncPlayerInputLane.generated.h"

class IRenderAsyncPlayerInputDriver;
class UInputComponent;
class UPlayerInput;
class UEnhancedInputComponent;
class UEnhancedInputLocalPlayerSubsystem;
class UInputAction;
class UWorld;

namespace UE::RenderAsyncPlayerInput::Private
{
	class FRenderAsyncLocalPlayerInput;
}

// The lane interface and the listener are experimental, and so is this lane.
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS

/**
 * The render lane of one world: predicted bindings, one render mirror per local player that has any
 * (through UEnhancedInputAsyncListener), lock-free published/presented state storages, and the frame a driver
 * runs once per rendered frame. URenderAsyncPlayerInputSubsystem owns and ticks it.
 *
 * Threads:
 * - Game thread: bindings, players, mirrors, Publish, and the stand-in game-thread driver.
 * - Lane driver / RenderLoop thread: RunFrame (non-blocking: uses FScopeTryLock on FrameLock and TryEvaluate on
 *   ListenerThreadState, so the render thread never stalls or deadlocks waiting on the game thread).
 * - Handlers are stateless (no UObject `this`), so Present() requires neither EvaluationLock nor FGCScopeTryGuard.
 */
UCLASS(Transient)
class URenderAsyncPlayerInputLane final : public UObject, public IEnhancedInputAsyncListenerLane
{
	GENERATED_BODY()

public:
	URenderAsyncPlayerInputLane();
	virtual ~URenderAsyncPlayerInputLane() override;

	//~ Begin UObject interface
	virtual void BeginDestroy() override;
	//~ End UObject interface

	/** The lane of the world, or null. Game thread. */
	static URenderAsyncPlayerInputLane* FindForWorld(const UWorld* World);

	/** Makes the lane findable for its outer's world. Game thread. */
	void Initialize();

	/** Stops the driver, drops every player and unregisters the lane. Call before the lane is released. Game thread. */
	void Deinitialize();

	/**
	 * Once per world tick, after gameplay has ticked and before the camera updates: resolves the bound players, keeps
	 * their mirrors current, publishes every bound state together with the game's cut, and lets the driver know.
	 * Game thread.
	 */
	void Tick();

	/**
	 * One frame of the render lane: non-blocking (skips without draining if FrameLock, EvaluationLock, or GC is held,
	 * leaving queued input with its capture times for the next frame). Called by the driver from one thread at a time.
	 */
	void RunFrame();

	/** Replaces the driver; null restores the game-thread driver. Game thread. */
	void SetDriver(TSharedPtr<IRenderAsyncPlayerInputDriver> InDriver);

	/** Whether the render lane runs: the frames move the bound states. Game thread. */
	bool IsLive() const
	{
		return Listener != nullptr && Listener->IsAsyncRouteActive();
	}

	/** Whether a predicted binding exists. Game thread. */
	bool HasBindings() const
	{
		return !Bindings.IsEmpty();
	}

	/** Whether Tick has anything to do: a binding to serve, or a listener left to shut down. Game thread. */
	bool NeedsTick() const
	{
		return Listener != nullptr || (HasBindings() && IsEnabled());
	}

	/** Registers a continuous predicted state binding (from BindPredictedAction). Player may be null for deferred resolution. Game thread. */
	void AddStateBinding(
		UEnhancedInputLocalPlayerSubsystem* Player,
		const UEnhancedInputComponent& SourceComponent,
		uint32 GameBindingHandle,
		const UInputAction& Action,
		ETriggerEvent TriggerEvent,
		UE::RenderAsyncPlayerInput::EPredictedInputKind InputKind,
		TSharedRef<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> Storage,
		UE::RenderAsyncPlayerInput::Private::FPredictedStateHandlerErased Handler);

	/** Registers a one-shot predicted event binding (from BindPredictedEvent). Returns its binding id (0 on failure). Game thread. */
	uint64 AddEventBinding(
		UEnhancedInputLocalPlayerSubsystem* Player,
		const UEnhancedInputComponent& SourceComponent,
		const UInputAction& Action,
		ETriggerEvent TriggerEvent,
		TSharedRef<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> EligibilityStorage,
		UE::RenderAsyncPlayerInput::Private::FPredictedEventHandlerErased Handler);

	/** Removes a single binding by its id (used by RemovePredictedEvent). Game thread. */
	void RemoveEventBinding(const UEnhancedInputComponent& SourceComponent, uint64 BindingId);

	/** Removes all render-side predicted bindings registered for SourceComponent. Game thread. */
	void RemoveBindingsOfComponent(const UEnhancedInputComponent& SourceComponent);

#if WITH_DEV_AUTOMATION_TESTS
	/** Tests only: what the lane takes for FInputThread::IsRunning; unset restores the real answer. */
	void SetInputThreadRunningOverrideForTests(TOptional<bool> bRunning)
	{
		InputThreadRunningOverrideForTests = bRunning;
	}

	/** Tests only: replaces the game's drain stamp as the source of the published cut. */
	void SetCutSourceForTests(TFunction<uint64()>&& InCutSource)
	{
		CutSourceForTests = MoveTemp(InCutSource);
	}

	/** Tests only: keyboard and mouse events captured after this time are dropped. 0 restores the default. */
	void SetPlatformInputEndForTests(uint64 InCycles)
	{
		PlatformInputEndCyclesForTests = InCycles;
	}

	/** Tests only: the player of the subsystem, or null. */
	UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput* FindPlayerForTests(const UEnhancedInputLocalPlayerSubsystem* Subsystem) const;

	/** Tests only: the listener, null while the lane has no player to listen for. */
	UEnhancedInputAsyncListener* GetListenerForTests() const
	{
		return Listener;
	}
#endif

private:
	//~ Begin IEnhancedInputAsyncListenerLane interface
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual const TCHAR* GetConsumerNamePrefix() const override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual bool ShouldRestrictMirrorToListenedActions() const override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual bool ShouldForwardSimulatedKeys() const override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual void HandleKeyEvent(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, const FInputKeyEventArgs& Args) override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual void HandleFlush(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, uint64 EventTimestamp, EInputFlushReason Reason) override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual void EvaluateRegistrations(TArrayView<FEnhancedInputAsyncListenerRegistration> Registrations, float DeltaSeconds, bool bGamePaused) override;
	//~ End IEnhancedInputAsyncListenerLane interface

	void HandleInputStackEvaluated(UPlayerInput& Input, TConstArrayView<UInputComponent*> Stack);
	void UpdateStackSubscription();
	FDelegateHandle StackEvaluatedHandle;

	/** A predicted binding registered via BindPredictedAction / BindPredictedEvent. Game thread. */
	struct FPredictedBinding
	{
		uint64 Id = 0;
		TWeakObjectPtr<UEnhancedInputLocalPlayerSubsystem> Player;
		TWeakObjectPtr<const UEnhancedInputComponent> SourceComponent;
		/** Linked GT handle on SourceComponent (0 for RT-only Event bindings). Pruned automatically if removed from SourceComponent. */
		uint32 GameBindingHandle = 0;
		TWeakObjectPtr<const UInputAction> Action;
		ETriggerEvent TriggerEvent = ETriggerEvent::None;
		UE::RenderAsyncPlayerInput::EPredictedInputKind InputKind = UE::RenderAsyncPlayerInput::EPredictedInputKind::Delta;
		bool bIsEvent = false;
		TSharedRef<UE::RenderAsyncPlayerInput::Private::FPredictedStateStorage> Storage;
		UE::RenderAsyncPlayerInput::Private::FPredictedStateHandlerErased StateHandler;
		UE::RenderAsyncPlayerInput::Private::FPredictedEventHandlerErased EventHandler;
		/** Game thread only. Cleared when this player no longer reaches the source component. */
		TWeakObjectPtr<UPlayerInput> EvaluatedBy = {};
	};

	using FWantedPlayer = TTuple<UEnhancedInputLocalPlayerSubsystem*, TArray<const FPredictedBinding*>>;
	using FWantedPlayerArray = TArray<FWantedPlayer, TInlineAllocator<4>>;

	bool IsEnabled() const;
	bool CanListen() const;
	void PruneBindings();
	void RemoveBindings(TFunctionRef<bool(const FPredictedBinding& Binding)> ShouldRemove);
	void FindWantedPlayers(FWantedPlayerArray& OutWanted);
	void UpdatePlayers(FWantedPlayerArray&& Wanted);
	void RebuildPlayer(UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput& Player, TArray<const FPredictedBinding*>&& PlayerBindings);
	void RemovePlayer(int32 PlayerIndex);
	UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput* FindPlayer(const FEnhancedInputAsyncListenerRegistration& Registration) const;
	void ActivateRoute();
	void DeactivateRoute();
	void ShutdownListener();
	void Publish();
	uint64 ReadGameCut() const;

	UPROPERTY(Transient)
	TObjectPtr<UEnhancedInputAsyncListener> Listener;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UEnhancedInputComponent>> CaptureComponents;

	UPROPERTY(Transient)
	TArray<TObjectPtr<const UInputAction>> BoundActions;

	TArray<FPredictedBinding> Bindings;
	uint64 NextBindingId = 1;

	/**
	 * Held by RunFrame via FScopeTryLock (non-blocking) and by the game thread for config/teardown changes.
	 * Lock order: FrameLock, then Listener EvaluationLock (never reversed).
	 */
	FCriticalSection FrameLock;

	TArray<TSharedRef<UE::RenderAsyncPlayerInput::Private::FRenderAsyncLocalPlayerInput>> Players;
	TSharedPtr<FEnhancedInputAsyncListenerThreadState> ListenerThreadState;
	bool bFrameEvaluated = false;

	TSharedPtr<IRenderAsyncPlayerInputDriver> Driver;
	double SecondsPerCycle = 0.0;

#if WITH_DEV_AUTOMATION_TESTS
	TFunction<uint64()> CutSourceForTests;
	TOptional<bool> InputThreadRunningOverrideForTests;
	uint64 PlatformInputEndCyclesForTests = 0;
#endif
};

PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
