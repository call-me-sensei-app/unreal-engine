// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GenericPlatform/GameThreadInputEventConsumer.h"

#include "GenericPlatform/GenericApplicationMessageHandler.h"
#include "Misc/TVariant.h"

FGameThreadInputEventConsumer::FGameThreadInputEventConsumer(const TSharedRef<FGenericApplicationMessageHandler>& InInnerHandler, bool bInCoalesceAnalogAxis)
	: InnerHandler(InInnerHandler)
{
	bCoalesceAnalogAxisInput = bInCoalesceAnalogAxis;
}

FGameThreadInputEventConsumer::~FGameThreadInputEventConsumer() = default;

const TCHAR* FGameThreadInputEventConsumer::GetConsumerName() const
{
	return TEXT("FGameThreadInputEventConsumer");
}

void FGameThreadInputEventConsumer::HandleInputEvent(const FGenericPlatformInputEvent& InEvent)
{
	// Forward the input events on to the associated inner message handler (Slate) 

	check(IsInGameThread());

	FGenericApplicationMessageHandler& Handler = InnerHandler.Get();

	::Visit([&Handler](const auto& Payload)
	{
		using T = std::decay_t<decltype(Payload)>;

		if constexpr (std::is_same_v<T, FInputEventKeyChar>)
		{
			Handler.OnKeyChar(Payload.Character, Payload.bRepeat);
		}
		else if constexpr (std::is_same_v<T, FInputEventKeyDown>)
		{
			Handler.OnKeyDown(Payload.KeyCode, Payload.CharacterCode, Payload.bRepeat);
		}
		else if constexpr (std::is_same_v<T, FInputEventKeyUp>)
		{
			Handler.OnKeyUp(Payload.KeyCode, Payload.CharacterCode, Payload.bRepeat);
		}
		else if constexpr (std::is_same_v<T, FInputEventMouseDown>)
		{
			const TSharedPtr<FGenericWindow> Window = Payload.Window.Pin();
			if (Payload.CursorPos.IsSet())
			{
				Handler.OnMouseDown(Window, Payload.Button, Payload.CursorPos.GetValue());
			}
			else
			{
				Handler.OnMouseDown(Window, Payload.Button);
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventMouseUp>)
		{
			if (Payload.CursorPos.IsSet())
			{
				Handler.OnMouseUp(Payload.Button, Payload.CursorPos.GetValue());
			}
			else
			{
				Handler.OnMouseUp(Payload.Button);
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventMouseDoubleClick>)
		{
			const TSharedPtr<FGenericWindow> Window = Payload.Window.Pin();
			if (Payload.CursorPos.IsSet())
			{
				Handler.OnMouseDoubleClick(Window, Payload.Button, Payload.CursorPos.GetValue());
			}
			else
			{
				Handler.OnMouseDoubleClick(Window, Payload.Button);
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventMouseWheel>)
		{
			if (Payload.CursorPos.IsSet())
			{
				Handler.OnMouseWheel(Payload.Delta, Payload.CursorPos.GetValue());
			}
			else
			{
				Handler.OnMouseWheel(Payload.Delta);
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventMouseMove>)
		{
			Handler.OnMouseMove();
		}
		else if constexpr (std::is_same_v<T, FInputEventRawMouseMove>)
		{
			Handler.OnRawMouseMove(Payload.X, Payload.Y);
		}
		else if constexpr (std::is_same_v<T, FInputEventCursorSet>)
		{
			Handler.OnCursorSet();
		}
		else if constexpr (std::is_same_v<T, FInputEventControllerAnalog>)
		{
			Handler.OnControllerAnalog(Payload.KeyName, Payload.PlatformUser, Payload.InputDevice, Payload.AnalogValue);
		}
		else if constexpr (std::is_same_v<T, FInputEventControllerButton>)
		{
			if (Payload.bPressed)
			{
				Handler.OnControllerButtonPressed(Payload.KeyName, Payload.PlatformUser, Payload.InputDevice, Payload.bRepeat);
			}
			else
			{
				Handler.OnControllerButtonReleased(Payload.KeyName, Payload.PlatformUser, Payload.InputDevice, Payload.bRepeat);
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventBeginGesture>)
		{
			Handler.OnBeginGesture();
		}
		else if constexpr (std::is_same_v<T, FInputEventEndGesture>)
		{
			Handler.OnEndGesture();
		}
		else if constexpr (std::is_same_v<T, FInputEventTouchGesture>)
		{
			Handler.OnTouchGesture(Payload.GestureType, Payload.Delta, Payload.WheelDelta, Payload.bIsDirectionInvertedFromDevice);
		}
		else if constexpr (std::is_same_v<T, FInputEventNativeGesture>)
		{
			switch (Payload.Phase)
			{
			case ENativeGesturePhase::Begin:
				Handler.OnNativeGestureBegin(Payload.GestureType, Payload.Delta, Payload.Value, Payload.bIsDirectionInvertedFromDevice, Payload.PlatformUser, Payload.InputDevice);
				break;
			case ENativeGesturePhase::Update:
				Handler.OnNativeGestureUpdate(Payload.GestureType, Payload.Delta, Payload.Value, Payload.bIsDirectionInvertedFromDevice, Payload.PlatformUser, Payload.InputDevice);
				break;
			case ENativeGesturePhase::End:
				Handler.OnNativeGestureEnd(Payload.GestureType, Payload.Delta, Payload.Value, Payload.bIsDirectionInvertedFromDevice, Payload.PlatformUser, Payload.InputDevice);
				break;
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventTouch>)
		{
			switch (Payload.Phase)
			{
			case ETouchEventPhase::Started:
				Handler.OnTouchStarted(Payload.Window.Pin(), Payload.Location, Payload.Force, Payload.TouchIndex, Payload.PlatformUser, Payload.InputDevice);
				break;
			case ETouchEventPhase::Moved:
				Handler.OnTouchMoved(Payload.Location, Payload.Force, Payload.TouchIndex, Payload.PlatformUser, Payload.InputDevice);
				break;
			case ETouchEventPhase::Ended:
				Handler.OnTouchEnded(Payload.Location, Payload.TouchIndex, Payload.PlatformUser, Payload.InputDevice);
				break;
			case ETouchEventPhase::ForceChanged:
				Handler.OnTouchForceChanged(Payload.Location, Payload.Force, Payload.TouchIndex, Payload.PlatformUser, Payload.InputDevice);
				break;
			case ETouchEventPhase::FirstMove:
				Handler.OnTouchFirstMove(Payload.Location, Payload.Force, Payload.TouchIndex, Payload.PlatformUser, Payload.InputDevice);
				break;
			}
		}
		else if constexpr (std::is_same_v<T, FInputEventMotion>)
		{
			Handler.OnMotionDetected(Payload.Tilt, Payload.RotationRate, Payload.Gravity, Payload.Acceleration, Payload.PlatformUser, Payload.InputDevice);
		}
		else if constexpr (std::is_same_v<T, FInputEventDeviceMappingChange> || std::is_same_v<T, FInputEventFlush>)
		{
			// In-band markers handled by async consumers / pump; Slate does not replay them.
		}
		else
		{
			static_assert(sizeof(T) == 0, "FGameThreadInputEventConsumer::HandleInputEvent missing a variant case");
		}
	}, InEvent.Payload);
}
