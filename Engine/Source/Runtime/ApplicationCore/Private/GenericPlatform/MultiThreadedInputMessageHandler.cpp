// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GenericPlatform/MultiThreadedInputMessageHandler.h"

#include "GenericPlatform/GenericPlatformInputPump.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "HAL/PlatformTime.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"

namespace UE::MultiThreadedInputMessageHandler::Private
{
	// Push the given event to the consumers registered on the producer's current channel.
	// The channel is read from FGenericPlatformInputPump (thread-local, scoped by the producer) so the
	// lane is single-sourced at the producer and never inferred from the payload type. Keyboard/mouse
	// from the Win32 pump run in no explicit scope, so they take the default Platform channel.
	template <typename PayloadT, typename... ArgTs>
	FORCEINLINE void PropagateEventToConsumers(ArgTs&&... Args)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = FPlatformTime::Cycles64();
		Event.Channel        = FGenericPlatformInputPump::GetCurrentChannel();
		Event.Payload.template Emplace<PayloadT>(PayloadT{ Forward<ArgTs>(Args)... });
		FGenericPlatformInputPump::Get().EnqueueToAllConsumers(Event);
	}
}

using UE::MultiThreadedInputMessageHandler::Private::PropagateEventToConsumers;

FMultiThreadedInputMessageHandler::FMultiThreadedInputMessageHandler(const TSharedRef<FGenericApplicationMessageHandler>& InInnerHandler)
	: InnerHandler(InInnerHandler)
{
}

FMultiThreadedInputMessageHandler::~FMultiThreadedInputMessageHandler() = default;

// -- Input events (Propagate to FGenericPlatformInputPump) ------------------------------------------------------

bool FMultiThreadedInputMessageHandler::OnKeyChar(const TCHAR Character, const bool IsRepeat)
{
	PropagateEventToConsumers<FInputEventKeyChar>(Character, IsRepeat);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnKeyDown(const int32 KeyCode, const uint32 CharacterCode, const bool IsRepeat)
{
	PropagateEventToConsumers<FInputEventKeyDown>(KeyCode, CharacterCode, IsRepeat);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnKeyUp(const int32 KeyCode, const uint32 CharacterCode, const bool IsRepeat)
{
	PropagateEventToConsumers<FInputEventKeyUp>(KeyCode, CharacterCode, IsRepeat);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseDown(const TSharedPtr<FGenericWindow>& Window, const EMouseButtons::Type Button)
{
	PropagateEventToConsumers<FInputEventMouseDown>(Window, Button, TOptional<FVector2D>{});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseDown(const TSharedPtr<FGenericWindow>& Window, const EMouseButtons::Type Button, const FVector2D CursorPos)
{
	PropagateEventToConsumers<FInputEventMouseDown>(Window, Button, TOptional<FVector2D>{CursorPos});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseUp(const EMouseButtons::Type Button)
{
	PropagateEventToConsumers<FInputEventMouseUp>(Button, TOptional<FVector2D>{});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseUp(const EMouseButtons::Type Button, const FVector2D CursorPos)
{
	PropagateEventToConsumers<FInputEventMouseUp>(Button, TOptional<FVector2D>{CursorPos});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseDoubleClick(const TSharedPtr<FGenericWindow>& Window, const EMouseButtons::Type Button)
{
	PropagateEventToConsumers<FInputEventMouseDoubleClick>(Window, Button, TOptional<FVector2D>{});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseDoubleClick(const TSharedPtr<FGenericWindow>& Window, const EMouseButtons::Type Button, const FVector2D CursorPos)
{
	PropagateEventToConsumers<FInputEventMouseDoubleClick>(Window, Button, TOptional<FVector2D>{CursorPos});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseWheel(const float Delta)
{
	PropagateEventToConsumers<FInputEventMouseWheel>(Delta, TOptional<FVector2D>{});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseWheel(const float Delta, const FVector2D CursorPos)
{
	PropagateEventToConsumers<FInputEventMouseWheel>(Delta, TOptional<FVector2D>{CursorPos});
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMouseMove()
{
	PropagateEventToConsumers<FInputEventMouseMove>();
	return false;
}

bool FMultiThreadedInputMessageHandler::OnRawMouseMove(const int32 X, const int32 Y)
{
	PropagateEventToConsumers<FInputEventRawMouseMove>(X, Y);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnCursorSet()
{
	PropagateEventToConsumers<FInputEventCursorSet>();
	return false;
}

bool FMultiThreadedInputMessageHandler::OnControllerAnalog(FGamepadKeyNames::Type KeyName, FPlatformUserId PlatformUserId, FInputDeviceId InputDeviceId, float AnalogValue)
{
	PropagateEventToConsumers<FInputEventControllerAnalog>(KeyName, PlatformUserId, InputDeviceId, AnalogValue);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnControllerButtonPressed(FGamepadKeyNames::Type KeyName, FPlatformUserId PlatformUserId, FInputDeviceId InputDeviceId, bool IsRepeat)
{
	PropagateEventToConsumers<FInputEventControllerButton>(KeyName, PlatformUserId, InputDeviceId, IsRepeat, /* bPressed */ true);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnControllerButtonReleased(FGamepadKeyNames::Type KeyName, FPlatformUserId PlatformUserId, FInputDeviceId InputDeviceId, bool IsRepeat)
{
	PropagateEventToConsumers<FInputEventControllerButton>(KeyName, PlatformUserId, InputDeviceId, IsRepeat, /* bPressed */ false);
	return false;
}

void FMultiThreadedInputMessageHandler::OnBeginGesture()
{
	PropagateEventToConsumers<FInputEventBeginGesture>();
}

bool FMultiThreadedInputMessageHandler::OnTouchGesture(EGestureEvent GestureType, const FVector2D& Delta, float WheelDelta, bool bIsDirectionInvertedFromDevice)
{
	PropagateEventToConsumers<FInputEventTouchGesture>(GestureType, Delta, WheelDelta, bIsDirectionInvertedFromDevice);
	return false;
}

void FMultiThreadedInputMessageHandler::OnEndGesture()
{
	PropagateEventToConsumers<FInputEventEndGesture>();
}

bool FMultiThreadedInputMessageHandler::OnNativeGestureBegin(EGestureEvent GestureType, const FVector2D& Delta, float Value, bool bIsDirectionInvertedFromDevice, FPlatformUserId PlatformUserId, FInputDeviceId DeviceId)
{
	PropagateEventToConsumers<FInputEventNativeGesture>(ENativeGesturePhase::Begin, GestureType, Delta, Value, bIsDirectionInvertedFromDevice, PlatformUserId, DeviceId);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnNativeGestureUpdate(EGestureEvent GestureType, const FVector2D& Delta, float Value, bool bIsDirectionInvertedFromDevice, FPlatformUserId PlatformUserId, FInputDeviceId DeviceId)
{
	PropagateEventToConsumers<FInputEventNativeGesture>(ENativeGesturePhase::Update, GestureType, Delta, Value, bIsDirectionInvertedFromDevice, PlatformUserId, DeviceId);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnNativeGestureEnd(EGestureEvent GestureType, const FVector2D& Delta, float Value, bool bIsDirectionInvertedFromDevice, FPlatformUserId PlatformUserId, FInputDeviceId DeviceId)
{
	PropagateEventToConsumers<FInputEventNativeGesture>(ENativeGesturePhase::End, GestureType, Delta, Value, bIsDirectionInvertedFromDevice, PlatformUserId, DeviceId);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnTouchStarted(const TSharedPtr<FGenericWindow>& Window, const FVector2D& Location, float Force, int32 TouchIndex, FPlatformUserId PlatformUserId, FInputDeviceId DeviceId)
{
	PropagateEventToConsumers<FInputEventTouch>(ETouchEventPhase::Started, Window, Location, Force, TouchIndex, PlatformUserId, DeviceId);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnTouchMoved(const FVector2D& Location, float Force, int32 TouchIndex, FPlatformUserId PlatformUserId, FInputDeviceId DeviceID)
{
	PropagateEventToConsumers<FInputEventTouch>(ETouchEventPhase::Moved, TSharedPtr<FGenericWindow>{}, Location, Force, TouchIndex, PlatformUserId, DeviceID);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnTouchEnded(const FVector2D& Location, int32 TouchIndex, FPlatformUserId PlatformUserId, FInputDeviceId DeviceID)
{
	PropagateEventToConsumers<FInputEventTouch>(ETouchEventPhase::Ended, TSharedPtr<FGenericWindow>{}, Location, /* Force */ 0.0f, TouchIndex, PlatformUserId, DeviceID);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnTouchForceChanged(const FVector2D& Location, float Force, int32 TouchIndex, FPlatformUserId PlatformUserId, FInputDeviceId DeviceID)
{
	PropagateEventToConsumers<FInputEventTouch>(ETouchEventPhase::ForceChanged, TSharedPtr<FGenericWindow>{}, Location, Force, TouchIndex, PlatformUserId, DeviceID);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnTouchFirstMove(const FVector2D& Location, float Force, int32 TouchIndex, FPlatformUserId PlatformUserId, FInputDeviceId DeviceID)
{
	PropagateEventToConsumers<FInputEventTouch>(ETouchEventPhase::FirstMove, TSharedPtr<FGenericWindow>{}, Location, Force, TouchIndex, PlatformUserId, DeviceID);
	return false;
}

bool FMultiThreadedInputMessageHandler::OnMotionDetected(const FVector& Tilt, const FVector& RotationRate, const FVector& Gravity, const FVector& Acceleration, FPlatformUserId PlatformUserId, FInputDeviceId InputDeviceId)
{
	PropagateEventToConsumers<FInputEventMotion>(Tilt, RotationRate, Gravity, Acceleration, PlatformUserId, InputDeviceId);
	return false;
}

// -- Query / passthrough --------------------------------------------------------------------

bool FMultiThreadedInputMessageHandler::ShouldProcessUserInputMessages(const TSharedPtr<FGenericWindow>& PlatformWindow) const
{
	return InnerHandler->ShouldProcessUserInputMessages(PlatformWindow);
}

bool FMultiThreadedInputMessageHandler::ShouldUsePlatformUserId() const
{
	return InnerHandler->ShouldUsePlatformUserId();
}

void FMultiThreadedInputMessageHandler::ShouldSimulateGesture(EGestureEvent Gesture, bool bEnable)
{
	InnerHandler->ShouldSimulateGesture(Gesture, bEnable);
}

void FMultiThreadedInputMessageHandler::OnInputLanguageChanged()
{
	InnerHandler->OnInputLanguageChanged();
}

// -- Window / system (synchronous forwarders) -----------------------------------------------

bool FMultiThreadedInputMessageHandler::OnSizeChanged(const TSharedRef<FGenericWindow>& Window, const int32 Width, const int32 Height, bool bWasMinimized)
{
	return InnerHandler->OnSizeChanged(Window, Width, Height, bWasMinimized);
}

void FMultiThreadedInputMessageHandler::OnOSPaint(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->OnOSPaint(Window);
}

FWindowSizeLimits FMultiThreadedInputMessageHandler::GetSizeLimitsForWindow(const TSharedRef<FGenericWindow>& Window) const
{
	return InnerHandler->GetSizeLimitsForWindow(Window);
}

void FMultiThreadedInputMessageHandler::OnResizingWindow(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->OnResizingWindow(Window);
}

bool FMultiThreadedInputMessageHandler::BeginReshapingWindow(const TSharedRef<FGenericWindow>& Window)
{
	return InnerHandler->BeginReshapingWindow(Window);
}

void FMultiThreadedInputMessageHandler::FinishedReshapingWindow(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->FinishedReshapingWindow(Window);
}

void FMultiThreadedInputMessageHandler::HandleDPIScaleChanged(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->HandleDPIScaleChanged(Window);
}

void FMultiThreadedInputMessageHandler::SignalSystemDPIChanged(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->SignalSystemDPIChanged(Window);
}

void FMultiThreadedInputMessageHandler::OnRegularWindowMovedOrResized(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->OnRegularWindowMovedOrResized(Window);
}

void FMultiThreadedInputMessageHandler::OnMovedWindow(const TSharedRef<FGenericWindow>& Window, const int32 X, const int32 Y)
{
	InnerHandler->OnMovedWindow(Window, X, Y);
}

bool FMultiThreadedInputMessageHandler::OnWindowActivationChanged(const TSharedRef<FGenericWindow>& Window, const EWindowActivation ActivationType)
{
	// Deactivation is the async lane's equivalent of Slate's flush-on-focus-loss: consumers stop
	// receiving releases for keys held across the deactivation, so tell them to drop held state.
	if (ActivationType == EWindowActivation::Deactivate)
	{
		FGenericPlatformInputPump::Get().NotifyInputFlushAllConsumers(EInputFlushReason::WindowDeactivated);
	}
	return InnerHandler->OnWindowActivationChanged(Window, ActivationType);
}

bool FMultiThreadedInputMessageHandler::OnApplicationActivationChanged(const bool IsActive)
{
	if (!IsActive)
	{
		FGenericPlatformInputPump::Get().NotifyInputFlushAllConsumers(EInputFlushReason::ApplicationDeactivated);
	}
	return InnerHandler->OnApplicationActivationChanged(IsActive);
}

bool FMultiThreadedInputMessageHandler::OnConvertibleLaptopModeChanged()
{
	return InnerHandler->OnConvertibleLaptopModeChanged();
}

EWindowZone::Type FMultiThreadedInputMessageHandler::GetWindowZoneForPoint(const TSharedRef<FGenericWindow>& Window, const int32 X, const int32 Y)
{
	return InnerHandler->GetWindowZoneForPoint(Window, X, Y);
}

void FMultiThreadedInputMessageHandler::OnWindowClose(const TSharedRef<FGenericWindow>& Window)
{
	InnerHandler->OnWindowClose(Window);
}

EDropEffect::Type FMultiThreadedInputMessageHandler::OnDragEnterText(const TSharedRef<FGenericWindow>& Window, const FString& Text)
{
	return InnerHandler->OnDragEnterText(Window, Text);
}

EDropEffect::Type FMultiThreadedInputMessageHandler::OnDragEnterFiles(const TSharedRef<FGenericWindow>& Window, const TArray<FString>& Files)
{
	return InnerHandler->OnDragEnterFiles(Window, Files);
}

EDropEffect::Type FMultiThreadedInputMessageHandler::OnDragEnterExternal(const TSharedRef<FGenericWindow>& Window, const FString& Text, const TArray<FString>& Files)
{
	return InnerHandler->OnDragEnterExternal(Window, Text, Files);
}

EDropEffect::Type FMultiThreadedInputMessageHandler::OnDragOver(const TSharedPtr<FGenericWindow>& Window)
{
	return InnerHandler->OnDragOver(Window);
}

void FMultiThreadedInputMessageHandler::OnDragLeave(const TSharedPtr<FGenericWindow>& Window)
{
	InnerHandler->OnDragLeave(Window);
}

EDropEffect::Type FMultiThreadedInputMessageHandler::OnDragDrop(const TSharedPtr<FGenericWindow>& Window)
{
	return InnerHandler->OnDragDrop(Window);
}

bool FMultiThreadedInputMessageHandler::OnWindowAction(const TSharedRef<FGenericWindow>& Window, const EWindowAction::Type InActionType)
{
	return InnerHandler->OnWindowAction(Window, InActionType);
}

void FMultiThreadedInputMessageHandler::SetCursorPos(const FVector2D& MouseCoordinate)
{
	InnerHandler->SetCursorPos(MouseCoordinate);
}
