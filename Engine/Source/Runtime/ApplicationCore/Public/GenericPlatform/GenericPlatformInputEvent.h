// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "GenericPlatform/GenericApplicationMessageHandler.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"
#include "Misc/Optional.h"
#include "Misc/TVariant.h"
#include "Templates/SharedPointer.h"

class FGenericWindow;

/**
 * Which dispatch "lane" an input event belongs to. 
 *
 * Good defaults may depend on your device type. For gamepads, you probably want to stick with the "Game" channel.
 * For keyboard, mouse, and touch (which may interact with the actual platform/window of the application) you probably
 * want to use the "Platform" channel.
 */
enum class EInputEventChannel : uint8
{
	/**
	 * Platform: keyboard/mouse from the Win32 message pump, plus any IInputDevice emitting via SendPlatformInputEvents().
	 *   
	 * This is input that should reach Slate regardless of modal-window / focus / intra-frame-debug state.
	 */
	Platform,
	
	/**
	* This is for input from IInputDevice::SendControllerEvents(). Drained INSIDE the
	*  FSlateApplication::PollGameDeviceState guard (no modal && !GIntraFrameDebuggingGameThread &&
	*  (!Slate.RequireFocusForGamepadInput || IsActive())), so it is suppressed during modals / when
	*  unfocused / at a breakpoint.
	*/
	Game,
};

/**
 * Plain-data payload types for every input event that flows through
 * FMultiThreadedInputMessageHandler. Wrapped in a TVariant inside FGenericPlatformInputEvent.
 *
 * Most structs map 1:1 to a single FGenericApplicationMessageHandler method; a few collapse
 * several related methods using a phase/flag discriminator (e.g. FInputEventControllerButton::bPressed,
 * FInputEventNativeGesture::Phase, FInputEventTouch::Phase) or fold optional-argument overloads
 * into a TOptional field (the mouse CursorPos payloads). The wrapper event carries a timestamp
 * captured at enqueue time so consumers can reason about input latency on their own thread.
 */

struct FInputEventKeyChar
{
	TCHAR Character = 0;
	bool  bRepeat   = false;
};

struct FInputEventKeyDown
{
	int32  KeyCode       = 0;
	uint32 CharacterCode = 0;
	bool   bRepeat       = false;
};

struct FInputEventKeyUp
{
	int32  KeyCode       = 0;
	uint32 CharacterCode = 0;
	bool   bRepeat       = false;
};

struct FInputEventMouseDown
{
	TWeakPtr<FGenericWindow> Window;
	EMouseButtons::Type      Button = EMouseButtons::Invalid;
	TOptional<FVector2D>     CursorPos;
};

struct FInputEventMouseUp
{
	EMouseButtons::Type  Button = EMouseButtons::Invalid;
	TOptional<FVector2D> CursorPos;
};

struct FInputEventMouseDoubleClick
{
	TWeakPtr<FGenericWindow> Window;
	EMouseButtons::Type      Button = EMouseButtons::Invalid;
	TOptional<FVector2D>     CursorPos;
};

struct FInputEventMouseWheel
{
	float                Delta = 0.0f;
	TOptional<FVector2D> CursorPos;
};

struct FInputEventMouseMove
{
	/**
	 * Absolute cursor position for the OnMouseMove(CursorPos) overload. Unset for the positionless
	 */
	TOptional<FVector2D> CursorPos;
};

struct FInputEventRawMouseMove
{
	int32 X = 0;
	int32 Y = 0;
};

struct FInputEventCursorSet
{
};

struct FInputEventControllerAnalog
{
	FGamepadKeyNames::Type KeyName     = FGamepadKeyNames::Invalid;
	FPlatformUserId        PlatformUser;
	FInputDeviceId         InputDevice;
	float                  AnalogValue = 0.0f;
};

struct FInputEventControllerButton
{
	FGamepadKeyNames::Type KeyName    = FGamepadKeyNames::Invalid;
	FPlatformUserId        PlatformUser;
	FInputDeviceId         InputDevice;
	bool                   bRepeat    = false;
	bool                   bPressed   = false;   // true = pressed (OnControllerButtonPressed), false = released (OnControllerButtonReleased)
};

struct FInputEventBeginGesture
{
};

struct FInputEventEndGesture
{
};

struct FInputEventTouchGesture
{
	EGestureEvent GestureType                 = EGestureEvent::None;
	FVector2D     Delta                       = FVector2D::ZeroVector;
	float         WheelDelta                  = 0.0f;
	bool          bIsDirectionInvertedFromDevice = false;
};

enum class ENativeGesturePhase : uint8
{
	Begin,
	Update,
	End,
};

struct FInputEventNativeGesture
{
	ENativeGesturePhase Phase                       = ENativeGesturePhase::Begin;
	EGestureEvent       GestureType                 = EGestureEvent::None;
	FVector2D           Delta                       = FVector2D::ZeroVector;
	float               Value                       = 0.0f;
	bool                bIsDirectionInvertedFromDevice = false;
	FPlatformUserId     PlatformUser;
	FInputDeviceId      InputDevice;
};

enum class ETouchEventPhase : uint8
{
	Started,
	Moved,
	Ended,
	ForceChanged,
	FirstMove,
};

struct FInputEventTouch
{
	ETouchEventPhase         Phase        = ETouchEventPhase::Started;
	TWeakPtr<FGenericWindow> Window;        // set only for the Started phase (null for the rest), and even then may have expired by drain time - see FGenericPlatformInputEvent
	FVector2D                  Location     = FVector2D::ZeroVector;
	float                      Force        = 0.0f;
	int32                      TouchIndex   = 0;
	FPlatformUserId            PlatformUser;
	FInputDeviceId             InputDevice;
};

struct FInputEventMotion
{
	FVector         Tilt         = FVector::ZeroVector;
	FVector         RotationRate = FVector::ZeroVector;
	FVector         Gravity      = FVector::ZeroVector;
	FVector         Acceleration = FVector::ZeroVector;
	FPlatformUserId PlatformUser;
	FInputDeviceId  InputDevice;
};

/**
 * A timestamped event record of when a device connection or pairing change occurs.
 * (IPlatformInputDeviceMapper connection or pairing change).
 *
 * the FAsyncInputConsumer::ProcessQueuedEvents function will use this event data to re-map any input events
 * if needed, to maintain input reporting to the correct user if a device connection/pairing has happened while the
 * input thread is polling.
 */
struct FInputEventDeviceMappingChange
{
	FInputDeviceId              InputDevice;
	FPlatformUserId             NewPlatformUser;
	FPlatformUserId             OldPlatformUser;
	EInputDeviceConnectionState ConnectionState = EInputDeviceConnectionState::Unknown;

	// ID used to maintain the order of device connection sequences across threads so we process
	// them in the right order.
	uint64                      ConsumerSequence = 0;
};

/** Why an FInputEventFlush was issued, for logs/traces. */
enum class EInputFlushReason : uint8
{
	/** The window receiving this application's input was deactivated. */
	WindowDeactivated,

	/** The whole application was deactivated (e.g. alt-tab away). */
	ApplicationDeactivated,

	/** The authoritative game-thread UPlayerInput had its pressed keys flushed (focus loss, level transition, ...). */
	PlayerInputFlushed,

	/** A caller explicitly requested the flush. */
	Requested,
};

inline const TCHAR* LexToString(const EInputFlushReason Reason)
{
	switch (Reason)
	{
	case EInputFlushReason::WindowDeactivated: return TEXT("WindowDeactivated");
	case EInputFlushReason::ApplicationDeactivated: return TEXT("ApplicationDeactivated");
	case EInputFlushReason::PlayerInputFlushed: return TEXT("PlayerInputFlushed");
	case EInputFlushReason::Requested: return TEXT("Requested");
	default: return TEXT("Unknown");
	}
}

/**
 * A "drop your accumulated input state" request that stays ordered behind the events already
 * queued ahead of it: state produced by those events is cleared, events queued after it survive.
 * Enqueued by FGenericPlatformInputPump::NotifyInputFlushAllConsumers or synthesized directly by
 * a consumer's owner, never produced by an input device.
 */
struct FInputEventFlush
{
	EInputFlushReason Reason = EInputFlushReason::Requested;
};

/** Discriminated payload of any single input event the proxy intercepts. */
using FInputEventPayload = TVariant<
	FInputEventKeyChar,
	FInputEventKeyDown,
	FInputEventKeyUp,
	FInputEventMouseDown,
	FInputEventMouseUp,
	FInputEventMouseDoubleClick,
	FInputEventMouseWheel,
	FInputEventMouseMove,
	FInputEventRawMouseMove,
	FInputEventCursorSet,
	FInputEventControllerAnalog,
	FInputEventControllerButton,
	FInputEventBeginGesture,
	FInputEventEndGesture,
	FInputEventTouchGesture,
	FInputEventNativeGesture,
	FInputEventTouch,
	FInputEventMotion,
	FInputEventDeviceMappingChange,
	FInputEventFlush>;

/**
 * Wrapper passed between FMultiThreadedInputMessageHandler and FAsyncInputConsumer instances.
 *
 * EventTimestamp is captured at enqueue time on the producing thread (typically the game
 * thread for the existing Windows message pump, the input thread later) using
 * FPlatformTime::Cycles64(). Consumers can compare against another Cycles64() reading on
 * their own thread to measure input latency, or call FPlatformTime::ToSeconds64() to convert
 * to seconds for logging.
 *
 * Matches FInputKeyEventArgs::EventTimestamp (Engine/Public/InputKeyEventArgs.h) so events
 * captured here can be forwarded into the gameplay framework without conversion.
 *
 * A value of 0u means uninitialized.
 *
 * Window references (FInputEventMouseDown, FInputEventMouseDoubleClick, FInputEventTouch) are
 * WEAK, because destroying an FGenericWindow off the game thread touches HWND state that is
 * thread-affine to the game thread on Windows. Weak storage removes the passive hazard only:
 * queued events and consumer queues never own a window, so holding or dropping them on any
 * thread cannot run the window's destructor. Pin() reintroduces ownership, so pin only on the
 * game thread, where the canonical strong refs (Slate) live - nothing enforces this, and a pin
 * held on another thread becomes the last reference if the game thread drops the window
 * mid-pin. A failed pin means the window died between enqueue and drain, making the event
 * equivalent to one that never carried a window; forward the null pin.
 */
struct FGenericPlatformInputEvent
{
	uint64             EventTimestamp = 0u;
	EInputEventChannel Channel        = EInputEventChannel::Platform;
	FInputEventPayload Payload;
};
