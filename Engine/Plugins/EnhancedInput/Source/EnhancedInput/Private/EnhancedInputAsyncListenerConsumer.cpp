// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EnhancedInputAsyncListenerConsumer.h"

#include "EnhancedInputAsyncListener.h"
#include "EnhancedInputModule.h"
#include "EnhancedPlayerInput.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "HAL/PlatformTime.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "Logging/LogMacros.h"
#include "Templates/UnrealTemplate.h"

namespace UE::EnhancedInput::AsyncListener
{
	static FKey MouseButtonToKey(const EMouseButtons::Type Button)
	{
		switch (Button)
		{
		case EMouseButtons::Left:    return EKeys::LeftMouseButton;
		case EMouseButtons::Right:   return EKeys::RightMouseButton;
		case EMouseButtons::Middle:  return EKeys::MiddleMouseButton;
		case EMouseButtons::Thumb01: return EKeys::ThumbMouseButton;
		case EMouseButtons::Thumb02: return EKeys::ThumbMouseButton2;
		default:                     return EKeys::Invalid;
		}
	}
}

FEnhancedInputAsyncListenerConsumer::FEnhancedInputAsyncListenerConsumer(FString&& InDebugName, bool bInCoalesceAnalogAxis)
	: DebugName(MoveTemp(InDebugName))
	, DefaultKeyboardMouseDevice(IPlatformInputDeviceMapper::Get().GetDefaultInputDevice())
{
	bCoalesceAnalogAxisInput = bInCoalesceAnalogAxis;
}

void FEnhancedInputAsyncListenerConsumer::SetTargetPlayerInput(UEnhancedPlayerInput* InPlayerInput)
{
	TargetPlayerInput = InPlayerInput;
}

void FEnhancedInputAsyncListenerConsumer::SetUserFilter(FPlatformUserId InFilterUser, bool bInAcceptUserlessEvents)
{
	FilterUser = InFilterUser;
	bAcceptUserlessEvents = bInAcceptUserlessEvents;
}

void FEnhancedInputAsyncListenerConsumer::SetCoalesceAnalogAxis(bool bInCoalesceAnalogAxis)
{
	bCoalesceAnalogAxisInput = bInCoalesceAnalogAxis;
}

void FEnhancedInputAsyncListenerConsumer::DrainToPlayerInput(IEnhancedInputAsyncListenerLane& InLane, FEnhancedInputAsyncListenerRegistration& InRegistration, EInputEventChannel InChannel, float InDrainDeltaSeconds)
{
	// A drain can start during a different drain of this consumer. The guards give the outer drain its values back.
	TGuardValue<float> DrainDeltaSecondsGuard(DrainDeltaSeconds, InDrainDeltaSeconds);
	TGuardValue<IEnhancedInputAsyncListenerLane*> DrainLaneGuard(DrainLane, &InLane);
	TGuardValue<FEnhancedInputAsyncListenerRegistration*> DrainRegistrationGuard(DrainRegistration, &InRegistration);
	TGuardValue<EInputEventChannel> DrainChannelGuard(DrainChannel, InChannel);

	UE::Input::FScopedAllowOffGameThreadInputEvaluation AllowOffGameThreadEvaluation;

	// A lane can run each evaluation on a different worker thread. The evaluation lock of the owning
	// listener serializes the drains, so it is safe to claim the consumer thread again for each drain.
	ResetConsumerThreadClaim();
	ProcessQueuedEvents();
}

void FEnhancedInputAsyncListenerConsumer::DiscardQueuedInput()
{
	ResetConsumerThreadClaim();
	DiscardQueuedEvents();
}

uint64 FEnhancedInputAsyncListenerConsumer::GetLastPressEventCycles() const
{
	return LastPressEventCycles.load(std::memory_order_relaxed);
}

const TCHAR* FEnhancedInputAsyncListenerConsumer::GetConsumerName() const
{
	return *DebugName;
}

void FEnhancedInputAsyncListenerConsumer::DispatchKeyEvent(const FInputKeyEventArgs& Args, bool bIsPressEdge)
{
	if (TargetPlayerInput == nullptr)
	{
		return;
	}

	DrainLane->HandleKeyEvent(*DrainRegistration, DrainChannel, Args);

	if (bIsPressEdge)
	{
		LastPressEventCycles.store(Args.EventTimestamp, std::memory_order_relaxed);
	}
}

bool FEnhancedInputAsyncListenerConsumer::AcceptsDeviceUser(FPlatformUserId EventUser) const
{
	if (!EventUser.IsValid())
	{
		return bAcceptUserlessEvents;
	}
	return FilterUser.IsValid() && EventUser == FilterUser;
}

void FEnhancedInputAsyncListenerConsumer::OnKeyDown(uint64 EventTimestamp, const FInputEventKeyDown& Event)
{
	if (!bAcceptUserlessEvents)
	{
		return;
	}

	const FKey Key = FInputKeyManager::Get().GetKeyFromCodes(static_cast<uint32>(Event.KeyCode), Event.CharacterCode);
	if (Key.IsValid())
	{
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, Key, Event.bRepeat ? IE_Repeat : IE_Pressed, 1.0f, false, EventTimestamp),
			/*bIsPressEdge*/ !Event.bRepeat);
	}
}

void FEnhancedInputAsyncListenerConsumer::OnKeyUp(uint64 EventTimestamp, const FInputEventKeyUp& Event)
{
	const FKey Key = FInputKeyManager::Get().GetKeyFromCodes(static_cast<uint32>(Event.KeyCode), Event.CharacterCode);
	if (Key.IsValid())
	{
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, Key, IE_Released, 0.0f, false, EventTimestamp),
			/*bIsPressEdge*/ false);
	}
}

void FEnhancedInputAsyncListenerConsumer::OnMouseDown(uint64 EventTimestamp, const FInputEventMouseDown& Event)
{
	if (!bAcceptUserlessEvents)
	{
		return;
	}

	const FKey Key = UE::EnhancedInput::AsyncListener::MouseButtonToKey(Event.Button);
	if (Key.IsValid())
	{
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, Key, IE_Pressed, 1.0f, false, EventTimestamp),
			/*bIsPressEdge*/ true);
	}
}

void FEnhancedInputAsyncListenerConsumer::OnMouseUp(uint64 EventTimestamp, const FInputEventMouseUp& Event)
{
	const FKey Key = UE::EnhancedInput::AsyncListener::MouseButtonToKey(Event.Button);
	if (Key.IsValid())
	{
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, Key, IE_Released, 0.0f, false, EventTimestamp),
			/*bIsPressEdge*/ false);
	}
}

void FEnhancedInputAsyncListenerConsumer::OnMouseDoubleClick(uint64 EventTimestamp, const FInputEventMouseDoubleClick& Event)
{
	if (!bAcceptUserlessEvents)
	{
		return;
	}

	const FKey Key = UE::EnhancedInput::AsyncListener::MouseButtonToKey(Event.Button);
	if (Key.IsValid())
	{
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, Key, IE_DoubleClick, 1.0f, false, EventTimestamp),
			/*bIsPressEdge*/ true);
	}
}

void FEnhancedInputAsyncListenerConsumer::OnMouseWheel(uint64 EventTimestamp, const FInputEventMouseWheel& Event)
{
	if (!bAcceptUserlessEvents)
	{
		return;
	}

	// For a scroll wheel event, send a press and a release in the same frame. The viewport client does the same.
	const FKey PulseKey = (Event.Delta > 0.0f) ? EKeys::MouseScrollUp : EKeys::MouseScrollDown;
	DispatchKeyEvent(FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, PulseKey, IE_Pressed, 1.0f, false, EventTimestamp), /*bIsPressEdge*/ true);
	DispatchKeyEvent(FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, PulseKey, IE_Released, 0.0f, false, EventTimestamp), /*bIsPressEdge*/ false);

	DispatchKeyEvent(
		FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, EKeys::MouseWheelAxis, Event.Delta, DrainDeltaSeconds, /*NumSamples*/ 1, EventTimestamp),
		/*bIsPressEdge*/ false);
}

void FEnhancedInputAsyncListenerConsumer::OnRawMouseMove(uint64 EventTimestamp, const FInputEventRawMouseMove& Event)
{
	if (!bAcceptUserlessEvents)
	{
		return;
	}

	if (Event.X != 0)
	{
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, EKeys::MouseX, static_cast<float>(Event.X), DrainDeltaSeconds, /*NumSamples*/ 1, EventTimestamp),
			/*bIsPressEdge*/ false);
	}

	if (Event.Y != 0)
	{
		// Raw mouse Y is in screen space, where positive is down. The MouseY axis is positive up. This
		// matches the FSceneViewport delta accumulation that the game-thread route goes through.
		DispatchKeyEvent(
			FInputKeyEventArgs(nullptr, DefaultKeyboardMouseDevice, EKeys::MouseY, static_cast<float>(-Event.Y), DrainDeltaSeconds, /*NumSamples*/ 1, EventTimestamp),
			/*bIsPressEdge*/ false);
	}
}

void FEnhancedInputAsyncListenerConsumer::OnControllerAnalog(uint64 EventTimestamp, const FInputEventControllerAnalog& Event)
{
	if (!AcceptsDeviceUser(Event.PlatformUser))
	{
		return;
	}

	const FKey Key(Event.KeyName);
	DispatchKeyEvent(
		FInputKeyEventArgs(nullptr, Event.InputDevice, Key, Event.AnalogValue, DrainDeltaSeconds, /*NumSamples*/ 1, EventTimestamp),
		/*bIsPressEdge*/ false);
}

void FEnhancedInputAsyncListenerConsumer::OnControllerButton(uint64 EventTimestamp, const FInputEventControllerButton& Event)
{
	if (Event.bPressed && !AcceptsDeviceUser(Event.PlatformUser))
	{
		return;
	}

	const FKey Key(Event.KeyName);
	const EInputEvent InputEvent = Event.bPressed ? (Event.bRepeat ? IE_Repeat : IE_Pressed) : IE_Released;
	DispatchKeyEvent(
		FInputKeyEventArgs(nullptr, Event.InputDevice, Key, InputEvent, Event.bPressed ? 1.0f : 0.0f, false, EventTimestamp),
		/*bIsPressEdge*/ Event.bPressed && !Event.bRepeat);
}

void FEnhancedInputAsyncListenerConsumer::OnInputFlush(uint64 EventTimestamp, const FInputEventFlush& Event)
{
	if (TargetPlayerInput == nullptr)
	{
		return;
	}

	UE_LOGF(LogEnhancedInput, Log, "%ls: flushing pressed keys (%ls).", *DebugName, LexToString(Event.Reason));
	DrainLane->HandleFlush(*DrainRegistration, DrainChannel, EventTimestamp, Event.Reason);
}
