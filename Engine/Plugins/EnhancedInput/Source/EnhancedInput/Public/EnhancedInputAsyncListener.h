// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Delegates/IDelegateInstance.h"
#include "EnhancedPlayerInput.h"
#include "HAL/CriticalSection.h"
#include "InputActionValue.h"
#include "Misc/CoreMiscDefines.h"
#include "Templates/SharedPointer.h"
#include "UObject/Object.h"
#include "UObject/ObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <atomic>

#include "EnhancedInputAsyncListener.generated.h"

#define UE_API ENHANCEDINPUT_API

class APlayerController;
class FEnhancedInputAsyncListenerConsumer;
class IEnhancedPlayerInputAsyncMirror;
class UEnhancedInputAsyncListener;
class UEnhancedInputComponent;
class UEnhancedInputLocalPlayerSubsystem;
class UInputAction;
class UInputComponent;
class UPlayerInput;
class UWorld;
enum class EInputEventChannel : uint8;
enum class EInputFlushReason : uint8;
struct FEnhancedInputAsyncListenerRegistration;
struct FInputKeyEventArgs;

// The types below refer to each other. Without this guard, each module that includes this header gets a warning.
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS

/**
 * The interface that an async lane gives to its UEnhancedInputAsyncListener.
 * The lane decides when the listener evaluates, and on which thread. The listener keeps the state of each player.
 * The listener calls each function on the game thread, unless the function says a different thread.
 * The lane must stay alive until the listener's Reset.
 *
 * The game thread takes the evaluation lock for most listener calls.
 * Thus the game thread must not wait for the lane's thread while it holds that lock.
 * DeactivateAsyncRoute releases the held keys with one last evaluation on the game thread.
 * Thus the handlers bound on pushed components can also run on the game thread.
 *
 * HandleKeyEvent, HandleFlush and EvaluateRegistrations run during an evaluation.
 * Do not call the listener from these functions.
 */
class UE_EXPERIMENTAL(6.0, "Async input listening is experimental") IEnhancedInputAsyncListenerLane
{
public:
	virtual ~IEnhancedInputAsyncListenerLane() = default;

	/** The prefix of the input pump consumer names. Traces and logs show these names, thus they identify the lane. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	virtual const TCHAR* GetConsumerNamePrefix() const = 0;

	/**
	 * Return true to mirror only the mappings of the actions that the pushed components bind.
	 * The listener reads this value each time it mirrors the mappings.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	virtual bool ShouldRestrictMirrorToListenedActions() const = 0;

	/** Return true to send the simulated key events of the source to the mirror while the async route is on. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	virtual bool ShouldForwardSimulatedKeys() const = 0;

	/**
	 * Receives one key event of Registration during the drain of its consumers.
	 * The consumer translated the event and filtered it by user before this call.
	 * The default gives the event to the mirror with Registration.PlayerInput->InputKey.
	 * The thread that drains calls this function and holds the evaluation lock.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API virtual void HandleKeyEvent(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, const FInputKeyEventArgs& Args);

	/**
	 * Receives a flush at its position in the event stream of Registration.
	 * The default releases the pressed keys of the mirror with Registration.PlayerInput->FlushPressedKeys.
	 * The thread that drains calls this function and holds the evaluation lock.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API virtual void HandleFlush(FEnhancedInputAsyncListenerRegistration& Registration, EInputEventChannel Channel, uint64 EventTimestamp, EInputFlushReason Reason);

	/**
	 * Does one async evaluation of all registrations.
	 * The lane's thread calls this function and holds the evaluation lock. Garbage collection cannot run during the call.
	 * Registrations is valid only during the call.
	 * For each registration, the default drains the Platform consumer, then the Game consumer, then evaluates the mirror once.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API virtual void EvaluateRegistrations(TArrayView<FEnhancedInputAsyncListenerRegistration> Registrations, float DeltaSeconds, bool bGamePaused);

protected:
	/**
	 * Call this from EvaluateRegistrations. It drains the Platform consumer of Registration, then its Game consumer.
	 * Each event goes to HandleKeyEvent or HandleFlush. Registration must have the two consumers.
	 * @param bCoalesceGameAnalogAxes  True keeps only the latest sample of each analog axis on the Game channel.
	 * @return The earlier FPlatformTime::Cycles64 time of the two drains. Each event that the drains gave out was queued before this time.
	 *         An event that was queued almost at this time can stay in the queue until the next drain.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API uint64 DrainConsumers(FEnhancedInputAsyncListenerRegistration& Registration, float DeltaSeconds, bool bCoalesceGameAnalogAxes);
};

/**
 * One local player that is registered with a UEnhancedInputAsyncListener.
 * Use each member on the game thread only, unless the member says a different rule.
 */
USTRUCT()
struct UE_EXPERIMENTAL(6.0, "Async input listening is experimental") FEnhancedInputAsyncListenerRegistration
{
	GENERATED_BODY()

	/** The Enhanced Input subsystem that this registration mirrors. This subsystem is the source. */
	UPROPERTY(Transient)
	TWeakObjectPtr<UEnhancedInputLocalPlayerSubsystem> Source;

	/** The mirror player input. The async lane evaluates it. Hold the evaluation lock to change it. */
	UPROPERTY(Transient)
	TObjectPtr<UEnhancedPlayerInput> PlayerInput;

	/**
	 * The IEnhancedPlayerInputAsyncMirror interface of PlayerInput. PlayerInput keeps the object alive.
	 * The game thread sets this pointer one time, when it creates PlayerInput.
	 * Hold the evaluation lock for each call through this pointer, on any thread.
	 */
	IEnhancedPlayerInputAsyncMirror* Mirror = nullptr;

	/**
	 * The components that PushInputComponent added.
	 * The pointers are weak because the owner of a component controls its lifetime.
	 * The owner must pop a component before it destroys the component. The listener removes stale entries.
	 */
	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<UEnhancedInputComponent>> ComponentStack;

	/**
	 * The input pump consumers for this player. PlatformConsumer reads the Platform channel (keyboard and mouse).
	 * GameConsumer reads the Game channel (gamepad). They are valid only while the async route is on.
	 * Hold the evaluation lock to use them.
	 */
	TSharedPtr<FEnhancedInputAsyncListenerConsumer> PlatformConsumer;
	TSharedPtr<FEnhancedInputAsyncListenerConsumer> GameConsumer;

	/**
	 * A copy of ComponentStack that the async lane evaluates.
	 * The game thread builds it again while it holds the evaluation lock.
	 * The pointers are strong because ComponentStack is weak. This UPROPERTY keeps each component in the copy
	 * reachable for garbage collection until the game thread builds the copy again.
	 */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UInputComponent>> StackSnapshot;

	/** The platform user of the registered player. The consumers use it to give each device event to the correct registration. */
	FPlatformUserId PlatformUser = PLATFORMUSERID_NONE;

	/** The player controller that holds the components of this registration while the game-thread fallback is on. */
	TWeakObjectPtr<APlayerController> ForwardedToController;

	/**
	 * Shallow copies of the continuous injections of the source, from the last sync.
	 * Each copy refers to the modifier and trigger instances of the source.
	 * If the instances are new at the next sync, the injection started again and the mirror duplicates them again.
	 * If the instances are the same, only the value changed and the mirror keeps its trigger state.
	 */
	UPROPERTY(Transient)
	TMap<TObjectPtr<const UInputAction>, FInjectedInput> MirroredInjections;

	/** The source player input that sends its simulated key events to Mirror, if there is one. Hold the evaluation lock to use it. */
	TWeakObjectPtr<UEnhancedPlayerInput> SimulatedKeySource;

	/** True after the source rebuilt its mappings. The next update mirrors the mappings and clears this flag. */
	bool bMirrorPending = false;

	/** True if the last mirror kept only the mappings of the actions that the pushed components bind. */
	bool bMirrorRestricted = false;
};

/**
 * The state that a UEnhancedInputAsyncListener on the game thread shares with the lane code on a different thread.
 * The lane code calls Evaluate. A shared pointer holds this state, thus the lane can keep it longer than the listener.
 */
struct UE_EXPERIMENTAL(6.0, "Async input listening is experimental") FEnhancedInputAsyncListenerThreadState
{
	/**
	 * The lane calls this function to drain the input consumers and evaluate Enhanced Input. Call it from any thread.
	 * It does nothing while the async route is off, or while garbage collection holds its lock.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void Evaluate(float DeltaSeconds);

	/**
	 * Non-blocking variant of Evaluate. Call it from a thread that must never block on the game thread
	 * (such as the render thread). Returns false without evaluating if the async route is off, the
	 * evaluation lock is currently held by another thread, or garbage collection holds its lock.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API bool TryEvaluate(float DeltaSeconds);

private:
	friend class UEnhancedInputAsyncListener;

	/**
	 * Keeps the async evaluation and the game thread apart when the game thread changes the state that the evaluation reads.
	 * That state is the mirrored mappings, the injections, the consumer routing, the component stack copy, and the teardown.
	 * The lock does not protect changes to the bindings of a pushed component. Bind before you push a component.
	 */
	FCriticalSection EvaluationLock;

	/** True while the async route is on and the lane's thread can call into Owner. Hold EvaluationLock to write it. */
	std::atomic<bool> bEvaluationActive { false };

	/** The pause state of the world. The game thread writes it each frame. ProcessInputStack reads it. */
	std::atomic<bool> bGamePaused { false };

	/**
	 * The game thread writes it while it holds EvaluationLock.
	 * The lane's thread reads it while it holds EvaluationLock and bEvaluationActive is true.
	 */
	TObjectPtr<UEnhancedInputAsyncListener> Owner = nullptr;
};

/**
 * Evaluates Enhanced Input on a thread that is not the game thread, for one world.
 * This class holds the part that is the same for each lane.
 *
 * For each registered local player, the listener owns:
 * - the mirror player input and its input pump consumers
 * - the filter of events by user and device
 * - the mirror of the mappings after a rebuild, and the sync of continuous injections
 * - the simulated key events from the source, and the flush of pressed keys
 * - the game-thread fallback while the async route is off
 *
 * The lane (see IEnhancedInputAsyncListenerLane) decides when the async route is on.
 * The lane calls FEnhancedInputAsyncListenerThreadState::Evaluate from its own thread.
 *
 * How a lane uses the listener:
 * 1. Initialize, then RegisterEnhancedInputSubsystem and PushInputComponent.
 * 2. Each frame: BeginUpdate, then ActivateAsyncRoute or DeactivateAsyncRoute if the route must change, then EndUpdate.
 * 3. Teardown: ReleaseSources, then DeactivateAsyncRoute(true), then Reset.
 *
 * Call each function on the game thread, unless the function says a different thread.
 * Create the listener with an Outer that can find its world.
 */
UCLASS(MinimalAPI, Transient, Experimental)
class UEnhancedInputAsyncListener final : public UObject
{
	GENERATED_BODY()

	friend struct FEnhancedInputAsyncListenerThreadState;

public:
	/** Call this one time, before all other functions. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void Initialize(IEnhancedInputAsyncListenerLane& InLane);

	/**
	 * The first step of teardown. It removes the delegates on the registered sources and removes the game-thread fallback.
	 * Call it before the last DeactivateAsyncRoute.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void ReleaseSources();

	/**
	 * The last step of teardown. It removes all registrations and releases the thread state.
	 * Call it after the last DeactivateAsyncRoute.
	 * It also stops the async evaluation. Thus the listener does not call a lane that did not deactivate the route.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void Reset();

	/**
	 * Starts to mirror the Enhanced Input subsystem of a local player. For split screen, register each local player.
	 * @param MirrorClass  A subclass of UEnhancedPlayerInput that implements IEnhancedPlayerInputAsyncMirror.
	 * @return False if Subsystem is null or is already registered.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API bool RegisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem, UClass* MirrorClass);

	/**
	 * Stops the mirror of Subsystem and removes its pushed components.
	 * @return False if Subsystem was not registered.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API bool UnregisterEnhancedInputSubsystem(UEnhancedInputLocalPlayerSubsystem* Subsystem);

	/** Returns true if ForPlayer is registered. If ForPlayer is null, returns true if a minimum of one player is registered. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API bool HasTargetRegistration(UEnhancedInputLocalPlayerSubsystem* ForPlayer) const;

	/**
	 * Pushes an input component onto the async input stack of ForPlayer. The caller owns the component.
	 * If ForPlayer is null, the first registration gets the component.
	 * Do not also push the component on the stack of the player controller.
	 * @return False if the listener did not push the component.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API bool PushInputComponent(UEnhancedInputComponent* Component, UEnhancedInputLocalPlayerSubsystem* ForPlayer);

	/** Removes an input component that PushInputComponent added. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void PopInputComponent(UEnhancedInputComponent* Component);

	/**
	 * Starts a continuous injection on the source of ForPlayer and mirrors it immediately.
	 * An injection that you start on the source directly also reaches the mirror, but only at the next update.
	 * If ForPlayer is null, the first registration is used.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void StartContinuousInputInjectionForAction(const UInputAction* Action, FInputActionValue RawValue, UEnhancedInputLocalPlayerSubsystem* ForPlayer);

	/** Stops a continuous injection on the source of ForPlayer and on the mirror immediately. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void StopContinuousInputInjectionForAction(const UInputAction* Action, UEnhancedInputLocalPlayerSubsystem* ForPlayer);

	/**
	 * Turns the async route on. It registers the consumers of each registration with the input pump.
	 * After this call, FEnhancedInputAsyncListenerThreadState::Evaluate does evaluations.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void ActivateAsyncRoute();

	/**
	 * Turns the async route off. It releases the held keys on the mirrors, stops the async evaluation,
	 * and removes the consumers from the input pump.
	 * @param bBlockOnInFlightEvaluation  True waits for an async evaluation that holds the evaluation lock. Teardown uses true.
	 *                                    False does not wait. If an evaluation holds the lock, the route stays on.
	 * @return False if the route stays on. Call the function again on the next frame.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API bool DeactivateAsyncRoute(bool bBlockOnInFlightEvaluation);

	/** Returns true from ActivateAsyncRoute until a DeactivateAsyncRoute that returns true. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	bool IsAsyncRouteActive() const
	{
		return bAsyncRouteActive;
	}

	/** The first step of the update for each frame. Call it before the lane decides if the async route stays on. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void BeginUpdate(bool bGamePaused);

	/**
	 * The last step of the update for each frame. It mirrors pending registrations and removes stale ones.
	 * It keeps the game-thread fallback current, and it discards the input that arrived during a pause.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void EndUpdate();

	/** Removes the pushed components from their player controllers. Call it before ActivateAsyncRoute. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void RemoveGameThreadForwarding();

	/**
	 * Selects again the registration that receives the keyboard and mouse events that have no user.
	 * Call it after the set of local players changes.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API void RefreshPrimaryConsumerRouting();

	/** Returns the number of registered local players. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	int32 GetNumRegistrations() const
	{
		return Registrations.Num();
	}

	/** Returns the FPlatformTime::Cycles64 time of the newest press that a consumer passed on. Returns 0 before the first press. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	UE_API uint64 GetLastPressEventCycles() const;

	/**
	 * Returns the number of async evaluations that started. An evaluation increments the number before it calls a handler.
	 * Call it from any thread.
	 */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	uint64 GetEvaluationCount() const
	{
		return EvaluationCount.load(std::memory_order_relaxed);
	}

	/** Returns the state that the lane's thread uses to call Evaluate. It is null before Initialize and after Reset. */
	UE_EXPERIMENTAL(6.0, "Async input listening is experimental")
	const TSharedPtr<FEnhancedInputAsyncListenerThreadState>& GetThreadState() const
	{
		return ThreadState;
	}

private:
	UWorld* GetListenerWorld() const;

	FEnhancedInputAsyncListenerRegistration* FindRegistration(const UEnhancedInputLocalPlayerSubsystem* Subsystem);
	const FEnhancedInputAsyncListenerRegistration* FindRegistration(const UEnhancedInputLocalPlayerSubsystem* Subsystem) const;

	/** Returns the registration of ForPlayer. If ForPlayer is null, returns the first registration. */
	FEnhancedInputAsyncListenerRegistration* ResolveTargetRegistration(UEnhancedInputLocalPlayerSubsystem* ForPlayer);

	/** Creates the consumers of a registration and registers them with the input pump. Call it while the async route is on. */
	void RegisterConsumers(FEnhancedInputAsyncListenerRegistration& Registration);
	void UnregisterConsumers(FEnhancedInputAsyncListenerRegistration& Registration);

	bool IsPrimaryRegistration(const FEnhancedInputAsyncListenerRegistration& Registration) const;

	/** Mirrors the pending registrations again. Removes the registrations and components that are no longer valid. */
	void UpdateRegistrations();

	/** Keeps the pushed components on the stack of their player controller while the async route is off. */
	void UpdateGameThreadForwarding();
	void RemoveGameThreadForwarding(FEnhancedInputAsyncListenerRegistration& Registration);

	/** Builds again the component stack copy that the async lane evaluates. The caller must hold the evaluation lock. */
	void RebuildStackSnapshot(FEnhancedInputAsyncListenerRegistration& Registration);

	/**
	 * Mirrors the mappings of Source into the player input of the registration.
	 * If the lane asks for it, keeps only the mappings of the actions that the pushed components bind.
	 * The caller must hold the evaluation lock.
	 */
	void MirrorRegistration(FEnhancedInputAsyncListenerRegistration& Registration, UEnhancedInputLocalPlayerSubsystem& Source);

	/** Makes the continuous injections of the mirror equal to those of its source. The caller must hold the evaluation lock. */
	void SyncContinuousInjections(FEnhancedInputAsyncListenerRegistration& Registration);

	/**
	 * While the async route is on, makes the mirror receive the simulated key events of the current source player input.
	 * While the async route is off, stops these events. The caller must hold the evaluation lock.
	 */
	void UpdateSimulatedKeyForwarding(FEnhancedInputAsyncListenerRegistration& Registration);
	void StopSimulatedKeyForwarding(FEnhancedInputAsyncListenerRegistration& Registration);

	/** Bound to the ControlMappingsRebuiltDelegate of each registered subsystem. It marks all registrations as pending. */
	UFUNCTION()
	void HandleAuthoritativeMappingsRebuilt();

	/** Tells the consumers that a source player input flushed, thus they flush too. */
	void HandleAuthoritativePlayerInputFlushed(UPlayerInput& FlushedPlayerInput);

	/**
	 * Increments the evaluation count and gives the registrations to the lane.
	 * The lane's thread calls it and holds the evaluation lock.
	 */
	void EvaluateInput(float DeltaSeconds);

	/**
	 * The game thread holds the evaluation lock when it changes the size or the order of this array.
	 * The async evaluation holds the same lock when it reads the array.
	 */
	UPROPERTY(Transient)
	TArray<FEnhancedInputAsyncListenerRegistration> Registrations;

	/** Initialize sets it and Reset clears it. Use it on the game thread only. */
	TSharedPtr<FEnhancedInputAsyncListenerThreadState> ThreadState;

	/** The consumers that the next BeginUpdate deletes. Use it on the game thread only. */
	TArray<TSharedPtr<FEnhancedInputAsyncListenerConsumer>> RetiredConsumers;

	/**
	 * Initialize sets it. Reset clears it after the evaluation stops. Only the game thread writes it.
	 * The async evaluation reads it while it holds the evaluation lock.
	 */
	IEnhancedInputAsyncListenerLane* Lane = nullptr;

	/** The handle of the player input flush delegate. Use it on the game thread only. */
	FDelegateHandle PlayerInputFlushedHandle;

	/** True while the async route is on. Use it on the game thread only. */
	bool bAsyncRouteActive = false;

	/** Only EvaluateInput writes it, while it holds the evaluation lock. Any thread can read it. */
	std::atomic<uint64> EvaluationCount { 0 };
};

PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS

#undef UE_API
