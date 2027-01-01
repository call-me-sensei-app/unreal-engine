// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "EnhancedInputAsyncListener.h"
#include "InputActionValue.h"
#include "Misc/CoreMiscDefines.h"
#include "Subsystems/WorldSubsystem.h"
#include "UObject/ObjectPtr.h"

#include "PhysicsPlayerInputListenerSubsystem.generated.h"

class FPhysicsAsyncInputSimCallback;
class UEnhancedInputComponent;
class UEnhancedInputLocalPlayerSubsystem;
class UInputAction;

/**
 * The physics player input subsystem provides an alternate way to enable input processing
 * for a UEnhancedInputComponent such that the delegates will execute on the physics thread.
 *
 * This can be desirable for games which are physics sandbox heavy. This system can reduce input
 * latency and allow you to have a fix polling rate for input which you can match to your fixed
 * tick rate of your physics simulation.
 *
 * Here is a summary of how the system works:
 * - You register an Enhanced Input local player subsystem to this in your game code.
 * - Push an input component to the stack here. This component should not have any game thread bindings
 *   or be on the Player Controller's "normal" input stack.
 * - An async input thread consumer is created for each local player you register, which will forward
 *   its input events to the associated input object on the physics thread.
 * - Before each sim step the enhanced input delegates will fire (see FPhysicsAsyncInputSimCallback)
 * - You utilize the normal Enhanced Input local player subsystem to add/remove mapping contexts, set input modes,
 *   etc. Each time you rebuild control mappings, the game thread will sync with physics thread and mirror any mappings
 *   so that they are processed correctly.
 * - Continuous input injections (StartContinuousInputInjectionForAction etc.) on the registered subsystem are
 *   mirrored every tick too, so touch controls and other injected input reach physics-thread bindings.
 * - Simulated key events (FInputKeyEventArgs::IsSimulatedInput, e.g. synthetic touch-button keys sent through
 *   APlayerController::InputKey) on the registered subsystem's player input are forwarded to the mirror, since
 *   they never pass through the platform input pump. PhysicsAsyncInput.ForwardSimulatedKeys turns this off.
 *
 * A UEnhancedInputAsyncListener keeps the state of each player: the mirrors, the input pump consumers,
 * the injections and the game-thread fallback. This subsystem is the physics lane of that listener.
 * It decides when the physics route is on, and it evaluates the listener before each sim step.
 *
 * Note: This requires that the input thread be enabled (input.UseInputThread 1) to function.
 */
// The lane interface and the listener are experimental, and this subsystem is also experimental.
// Without this guard, each module that includes this header gets a second warning for them.
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS

UCLASS(MinimalAPI, Experimental, DisplayName = "Physics Player Input Listener Subsystem (Experimental)")
class UPhysicsPlayerInputListenerSubsystem final : public UTickableWorldSubsystem, public IEnhancedInputAsyncListenerLane
{
	GENERATED_BODY()

public:
	PHYSICSASYNCINPUT_API static UPhysicsPlayerInputListenerSubsystem* Get(const UWorld* World);

	//~ Begin USubsystem interface
	virtual bool ShouldCreateSubsystem(UObject* Outer) const override;
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;
	//~ End USubsystem interface

	//~ Begin UWorldSubsystem interface
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;
	//~ End UWorldSubsystem interface

	//~ Begin UTickableWorldSubsystem interface
	virtual void Tick(float DeltaTime) override;
	virtual bool IsTickableWhenPaused() const override;
	virtual TStatId GetStatId() const override;
	//~ End UTickableWorldSubsystem interface

	/**
	 * Start mirroring a local player's Enhanced Input subsystem for physics-thread evaluation.
	 *
	 * Register each local player to support splitscreen.
	 *
	 * Call this on the Game thread.
	 */
	PHYSICSASYNCINPUT_API void RegisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem);

	/**
	 * Stop mirroring the given subsystem and drop its pushed components.
	 *
	 * Call this on the Game thread.
	 */
	PHYSICSASYNCINPUT_API void UnregisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem);

	/**
	 * Push a caller-owned input component onto the physics input stack.
	 *
	 * You should NOT push an input component to both the "normal" Player Controller input stack and this one. 
	 *
	 * Call on the Game thread.
	 */
	PHYSICSASYNCINPUT_API void PushInputComponent(UEnhancedInputComponent* Component, UEnhancedInputLocalPlayerSubsystem* ForPlayer = nullptr);

	/**
	 * Remove a previously pushed input component
	 *
	 * Game thread.
	 */
	PHYSICSASYNCINPUT_API void PopInputComponent(UEnhancedInputComponent* Component);
	
	/**
	 * Continuous injections made on a registered Enhanced Input subsystem are mirrored to the physics
	 * thread automatically, so callers can inject through that subsystem as usual. These forward to it
	 * and mirror immediately, saving the wait for the next tick's sync.
	 *
	 * Game thread.
	 */
	PHYSICSASYNCINPUT_API void StartContinuousInputInjectionForAction(const UInputAction* Action, FInputActionValue RawValue, UEnhancedInputLocalPlayerSubsystem* ForPlayer = nullptr);
	PHYSICSASYNCINPUT_API void StopContinuousInputInjectionForAction(const UInputAction* Action, UEnhancedInputLocalPlayerSubsystem* ForPlayer = nullptr);

	/** True while pushed components are evaluated on the physics thread (PhysicsAsyncInput.Enable route live). */
	bool IsPhysicsThreadRouteActive() const
	{
		return Listener && Listener->IsAsyncRouteActive();
	}

	PHYSICSASYNCINPUT_API uint64 GetLastPressEventCycles() const;

	/**
	 * The number of physics-thread input evaluations that have started. An evaluation increments it before any handler fires,
	 * so a handler can record which evaluation made a write. A physics step skips its evaluation while garbage collection
	 * holds its lock, during resimulation, and while the physics route is inactive, so the count does not advance on every
	 * step. Call from any thread.
	 */
	uint64 GetPhysicsThreadEvaluationCount() const
	{
		return Listener ? Listener->GetEvaluationCount() : 0;
	}

protected:
	//~ Begin UWorldSubsystem interface
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;
	//~ End UWorldSubsystem interface

private:
	//~ Begin IEnhancedInputAsyncListenerLane interface
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual const TCHAR* GetConsumerNamePrefix() const override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual bool ShouldRestrictMirrorToListenedActions() const override;
	UE_EXPERIMENTAL_OVERRIDE(6.0, "Async input listening is experimental")
	virtual bool ShouldForwardSimulatedKeys() const override;
	//~ End IEnhancedInputAsyncListenerLane interface

	void QueueInputThreadStarvationCheck(const UObject* BindingContext);

	/** Moves between the physics-thread and game-thread routes when route viability disagrees with the live state. */
	void ReconcileRoute();
	bool ActivatePhysicsRoute();

	/**
	 * bBlockOnInFlightEvaluation false returns without deactivating when a physics-thread
	 * evaluation holds the lock (ReconcileRoute retries next tick); teardown passes true.
	 */
	void DeactivatePhysicsRoute(bool bBlockOnInFlightEvaluation);

	/**
	 * Owns the registrations and the evaluation. It keeps alive each UObject that the physics thread uses.
	 * Initialize sets it. Use it on the game thread only.
	 */
	UPROPERTY(Transient)
	TObjectPtr<UEnhancedInputAsyncListener> Listener;

	/** The solver owns it. Use it on the game thread only. */
	FPhysicsAsyncInputSimCallback* SimCallback = nullptr;

	/** Contexts registered/pushed since the last tick, pending the deferred starvation check. */
	TArray<FString> PendingStarvationChecks;

	bool bWarnedMissingInputThread = false;
	bool bWarnedMissingSolver = false;
};

PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
