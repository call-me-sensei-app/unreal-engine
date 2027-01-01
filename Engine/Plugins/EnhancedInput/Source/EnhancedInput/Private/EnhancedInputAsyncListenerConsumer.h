// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "GenericPlatform/AsyncInputConsumer.h"
#include "Misc/CoreMiscDefines.h"
#include "UObject/ObjectPtr.h"

#include <atomic>

class IEnhancedInputAsyncListenerLane;
class UEnhancedPlayerInput;
struct FEnhancedInputAsyncListenerRegistration;
struct FInputKeyEventArgs;

/**
 * This FAsyncInputConsumer consumes queued events from the input thread and sends them to
 * the correct UEnhancedPlayerInput object for evaluation.
 *
 * UEnhancedInputAsyncListener drains it before each async evaluation.
 *
 * While the async route is on, each registration has two of these consumers: one for the Game channel and one for the Platform channel.
 */
class FEnhancedInputAsyncListenerConsumer final : public FAsyncInputConsumer
{
public:
	/**
	 * @param InDebugName            The name that traces and logs show for this instance.
	 * @param bInCoalesceAnalogAxis  If true, each drain collapses controller analog axes that are oversampled
	 *                               to the latest sample. The Game-channel instance sets this to true.
	 */
	FEnhancedInputAsyncListenerConsumer(FString&& InDebugName, bool bInCoalesceAnalogAxis);

	/**
	 * Set the mirror player input of this consumer. While it is null, the consumer dispatches no events.
	 */
	void SetTargetPlayerInput(UEnhancedPlayerInput* InPlayerInput);

	/**
	 * Set the platform user whose device events this consumer accepts. bInAcceptUserlessEvents also accepts events that have no user.
	 */
	void SetUserFilter(FPlatformUserId InFilterUser, bool bInAcceptUserlessEvents);

	/**
	 * Set whether the next drains collapse controller analog axes that are oversampled to the latest sample.
	 * This has the same serialization contract as DrainToPlayerInput.
	 */
	void SetCoalesceAnalogAxis(bool bInCoalesceAnalogAxis);

	/**
	 * Drain every queued event in FIFO order. When coalescing is on, the drain coalesces the analog axes.
	 * Each key event and flush goes to InLane. By default, InLane gives it to the target player input.
	 * Call this once per async evaluation, before the Enhanced Input evaluation.
	 *
	 * @param InLane               The lane that receives the events through HandleKeyEvent and HandleFlush.
	 * @param InRegistration       The registration that this consumer belongs to. The drain passes it on to InLane.
	 * @param InChannel            The pump channel that this consumer is registered on. The drain passes it on to InLane.
	 * @param InDrainDeltaSeconds  The delta time of the evaluation. The drain stamps it on the forwarded axis events.
	 */
	void DrainToPlayerInput(IEnhancedInputAsyncListenerLane& InLane, FEnhancedInputAsyncListenerRegistration& InRegistration, EInputEventChannel InChannel, float InDrainDeltaSeconds);

	/**
	 * Drop every queued event and dispatch none of them. Use this for a backlog during a pause and for a
	 * retired consumer. This has the same serialization contract as DrainToPlayerInput. The owning listener
	 * serializes both under its evaluation lock.
	 */
	void DiscardQueuedInput();

	/**
	 * Return the FPlatformTime::Cycles64 producer timestamp of the newest press.
	 *
	 * Some callers use it to measure latency.
	 *
	 * The value is 0 until the first press.
	 */
	uint64 GetLastPressEventCycles() const;

protected:
	virtual const TCHAR* GetConsumerName() const override;

	virtual void OnKeyDown(uint64 EventTimestamp, const FInputEventKeyDown& Event) override;
	virtual void OnKeyUp(uint64 EventTimestamp, const FInputEventKeyUp& Event) override;
	virtual void OnMouseDown(uint64 EventTimestamp, const FInputEventMouseDown& Event) override;
	virtual void OnMouseUp(uint64 EventTimestamp, const FInputEventMouseUp& Event) override;
	virtual void OnMouseDoubleClick(uint64 EventTimestamp, const FInputEventMouseDoubleClick& Event) override;
	virtual void OnMouseWheel(uint64 EventTimestamp, const FInputEventMouseWheel& Event) override;
	virtual void OnRawMouseMove(uint64 EventTimestamp, const FInputEventRawMouseMove& Event) override;
	virtual void OnControllerAnalog(uint64 EventTimestamp, const FInputEventControllerAnalog& Event) override;
	virtual void OnControllerButton(uint64 EventTimestamp, const FInputEventControllerButton& Event) override;
	virtual void OnInputFlush(uint64 EventTimestamp, const FInputEventFlush& Event) override;

private:
	/**
	 * Give a key event to the lane of the drain in flight.
	 */
	void DispatchKeyEvent(const FInputKeyEventArgs& Args, bool bIsPressEdge);

	/**
	 * Returns true if this consumer should forward events for this platform user.
	 */
	bool AcceptsDeviceUser(FPlatformUserId EventUser) const;

	/**
	 * The mirror player input of this consumer. While it is null, the consumer dispatches no events.
	 * The game thread writes it and the drain reads it, both under the evaluation lock of the owning listener.
	 */
	TObjectPtr<UEnhancedPlayerInput> TargetPlayerInput = nullptr;

	/**
	 * These fields select the events that this consumer forwards.
	 * The game thread writes them and the drain reads them, both under the evaluation lock.
	 */
	FPlatformUserId FilterUser = PLATFORMUSERID_NONE;
	bool bAcceptUserlessEvents = true;

	FString DebugName;

	/**
	 * The device id that this consumer stamps on keyboard and mouse events, because their payloads have none.
	 * The constructor caches it.
	 */
	FInputDeviceId DefaultKeyboardMouseDevice;

	/**
	 * The delta time of the drain in flight. This consumer stamps it on the forwarded axis events.
	 * Only the draining thread uses it, under the evaluation lock.
	 */
	float DrainDeltaSeconds = 1.0f / 60.0f;

	/**
	 * The destination of the events of the drain in flight. The two pointers are null outside a drain.
	 * Only the draining thread uses these fields, under the evaluation lock.
	 */
	IEnhancedInputAsyncListenerLane* DrainLane = nullptr;
	FEnhancedInputAsyncListenerRegistration* DrainRegistration = nullptr;
	EInputEventChannel DrainChannel = EInputEventChannel::Platform;

	std::atomic<uint64> LastPressEventCycles { 0 };
};
