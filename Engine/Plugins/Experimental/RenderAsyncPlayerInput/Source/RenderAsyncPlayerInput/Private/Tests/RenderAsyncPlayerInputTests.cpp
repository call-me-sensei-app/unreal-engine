// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Delegates/IDelegateInstance.h"
#include "Engine/Engine.h"
#include "Engine/Level.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "EnhancedActionKeyMapping.h"
#include "EnhancedInputAsyncListener.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputDeveloperSettings.h"
#include "EnhancedInputSubsystems.h"
#include "EnhancedPlayerInput.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/PlayerController.h"
#include "GameplayTagContainer.h"
#include "GenericPlatform/GenericApplication.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "GenericPlatform/GenericPlatformInputPump.h"
#include "HAL/Event.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTLS.h"
#include "HAL/PlatformTime.h"
#include "HAL/Thread.h"
#include "InputAction.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "InputMappingContext.h"
#include "InputModifiers.h"
#include "InputTriggers.h"
#include "Math/Rotator.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "PlayerMappableKeySettings.h"
#include "RenderAsyncLocalPlayerInput.h"
#include "RenderAsyncPlayerInputComponent.h"
#include "RenderAsyncPlayerInputDriver.h"
#include "RenderAsyncPlayerInputLane.h"
#include "RenderAsyncPlayerInputMirror.h"
#include "RenderAsyncPlayerInputState.h"
#include "Templates/Casts.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "UserSettings/EnhancedInputUserSettings.h"

#include <atomic>
#include <type_traits>

#if WITH_DEV_AUTOMATION_TESTS

// The render lane end to end, without a world tick or a renderer: the test plays the game thread (it ticks the
// lane, which publishes) and the driver (it runs the frames), and sends device events through the input pump with
// capture times it chooses, so that every comparison is exact and nothing depends on how long anything takes.
//
// The pump is the process's own, so real devices feed the same consumers. The tests keep them out:
// - Gamepad events carry platform users no real device is mapped to (FirstTestUserId, SecondTestUserId).
// - Keyboard and mouse events captured after the test's timeline are dropped by the lane (SetPlatformInputEndForTests);
//   the tests stamp theirs inside the timeline, which lies in the past.

constexpr EAutomationTestFlags RenderAsyncPlayerInputTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

namespace UE::RenderAsyncPlayerInput::Tests
{
	constexpr int32 FirstTestUserId = 51;
	constexpr int32 SecondTestUserId = 52;

	/** A predicted state: yaw from the mouse (a delta), pitch from a stick (a rate), and an input-driven freeze. */
	struct FTestLookState
	{
		double YawDegrees = 0.0;
		double PitchDegrees = 0.0;
		double DegreesPerCount = 1.0;
		double DegreesPerSecond = 90.0;
		bool bFrozen = false;
	};

	static void ApplyMouseLook(const FPredictedInputParams& Input, FTestLookState& State)
	{
		if (!State.bFrozen)
		{
			State.YawDegrees += double(Input.Value.Get<float>()) * State.DegreesPerCount;
		}
	}

	static void ApplyStickLook(const FPredictedInputParams& Input, FTestLookState& State)
	{
		if (!State.bFrozen)
		{
			State.PitchDegrees += double(Input.Value.Get<float>()) * State.DegreesPerSecond * double(Input.DeltaTime);
		}
	}

	static void ToggleFreeze(const FPredictedInputParams& Input, FTestLookState& State)
	{
		State.bFrozen = !State.bFrozen;
	}

	static void CountPress(const FPredictedInputParams& Input, FTestLookState& State)
	{
		State.YawDegrees += 1.0;
	}

	/** Counts calls and records whether params carried valid values (no UObjects exist on FPredictedInputParams). */
	struct FTestObjectAccessState
	{
		int32 NumCalls = 0;
		int32 NumDeltaCalls = 0;
	};

	static void RecordObjectAccess(const FPredictedInputParams& Input, FTestObjectAccessState& State)
	{
		++State.NumCalls;
		State.NumDeltaCalls += Input.bIsDelta ? 1 : 0;
	}

	static bool IsSameLook(const FTestLookState& A, const FTestLookState& B)
	{
		return A.YawDegrees == B.YawDegrees && A.PitchDegrees == B.PitchDegrees && A.DegreesPerCount == B.DegreesPerCount
			&& A.DegreesPerSecond == B.DegreesPerSecond && A.bFrozen == B.bFrozen;
	}

	/** Helper forwarding to URenderAsyncEnhancedInputComponent::BindPredictedAction. */
	template<CRenderInputState TState>
	FEnhancedInputActionEventBinding& BindTestAction(URenderAsyncEnhancedInputComponent* Input, const UInputAction* Action, const ETriggerEvent TriggerEvent,
		const EPredictedInputKind InputKind, const TPredictedInputStateHandle<TState>& State, TIdentity_T<TPredictedStateHandler<TState>> Handler)
	{
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
		return Input->BindPredictedAction(Action, TriggerEvent, InputKind, State, Handler);
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
	}

	struct FStateWithString
	{
		FString Name;
	};

	struct FStateWithVirtual
	{
		virtual ~FStateWithVirtual() = default;
		float Value = 0.0f;
	};

	struct FNestedPlain
	{
		FTestLookState Look;
		FRotator Rotation;
	};

	static_assert(CRenderInputState<FTestLookState>, "Plain data is a predicted state");
	static_assert(CRenderInputState<FNestedPlain>, "Nested plain data is a predicted state");
	static_assert(!CRenderInputState<FStateWithString>, "A state that allocates is refused");
	static_assert(!CRenderInputState<FStateWithVirtual>, "A polymorphic state is refused");

	// Compile-time checks: only stateless function pointers / non-capturing lambdas with CRenderInputState bind.
	template<typename THandler, typename TState>
	concept CBindsPredictedAction = requires(URenderAsyncEnhancedInputComponent* Input, const UInputAction* Action, const TPredictedInputStateHandle<TState>& State, THandler Handler)
	{
		Input->BindPredictedAction(Action, ETriggerEvent::Triggered, EPredictedInputKind::Delta, State, Handler);
	};

	struct FMemberHandlerHelper : public UObject
	{
		void OnLook(const FPredictedInputParams&, FTestLookState&);
	};

	static_assert(CBindsPredictedAction<decltype(&ApplyMouseLook), FTestLookState>, "A stateless function pointer binds");
	static_assert(CBindsPredictedAction<decltype([](const FPredictedInputParams&, FTestLookState&) {}), FTestLookState>, "A non-capturing lambda binds");
	static_assert(!CBindsPredictedAction<decltype(&FMemberHandlerHelper::OnLook), FTestLookState>, "A UObject member function is rejected at compile time");
	static_assert(!std::is_copy_constructible_v<TPredictedInputStateHandle<FTestLookState>>, "State handles are move-only");
	static_assert(std::is_move_constructible_v<TPredictedInputStateHandle<FTestLookState>>, "State handles are movable");
	static_assert(!CBindsPredictedAction<void (*)(const FPredictedInputParams&, FTestLookState&), FNestedPlain>, "A handler of another state does not bind");

	/** A driver the test steps by hand: OnPublished does nothing, the test calls RunFrame. */
	class FManualDriver final : public IRenderAsyncPlayerInputDriver
	{
	public:
		virtual void Start(URenderAsyncPlayerInputLane& Lane) override
		{
		}

		virtual void Stop() override
		{
		}
	};

	/** A driver on a thread of its own: each RunOnce runs one frame there and waits for it, so the test stays exact. */
	class FThreadDriver final : public IRenderAsyncPlayerInputDriver
	{
	public:
		FThreadDriver()
			: FrameRequested(FPlatformProcess::GetSynchEventFromPool())
			, FrameDone(FPlatformProcess::GetSynchEventFromPool())
		{
		}

		virtual ~FThreadDriver() override
		{
			Stop();
			FPlatformProcess::ReturnSynchEventToPool(FrameRequested);
			FPlatformProcess::ReturnSynchEventToPool(FrameDone);
		}

		virtual void Start(URenderAsyncPlayerInputLane& Lane) override
		{
			Stop();
			bStopRequested = false;
			Thread = MakeUnique<FThread>(TEXT("RenderAsyncPlayerInputTestDriver"),
				[this, &Lane]()
				{
					for (;;)
					{
						FrameRequested->Wait();
						if (bStopRequested.load())
						{
							break;
						}
						FrameThreadId = FPlatformTLS::GetCurrentThreadId();
						Lane.RunFrame();
						FrameDone->Trigger();
					}
				});
		}

		virtual void Stop() override
		{
			if (Thread.IsValid())
			{
				bStopRequested = true;
				FrameRequested->Trigger();
				Thread->Join();
				Thread.Reset();
			}
		}

		void RunOnce()
		{
			if (!Thread.IsValid())
			{
				// Not started: there is no frame to wait for.
				return;
			}
			FrameRequested->Trigger();
			FrameDone->Wait();
		}

		uint32 FrameThreadId = 0;

	private:
		FEvent* FrameRequested;
		FEvent* FrameDone;
		TUniquePtr<FThread> Thread;
		std::atomic<bool> bStopRequested { false };
	};

	/** A driver that runs frames back to back on its own thread until stopped, while the game thread goes on. */
	class FFreeRunningDriver final : public IRenderAsyncPlayerInputDriver
	{
	public:
		FFreeRunningDriver()
			: FrameDone(FPlatformProcess::GetSynchEventFromPool())
		{
		}

		virtual ~FFreeRunningDriver() override
		{
			Stop();
			FPlatformProcess::ReturnSynchEventToPool(FrameDone);
		}

		virtual void Start(URenderAsyncPlayerInputLane& Lane) override
		{
			Stop();
			bStopRequested = false;
			Thread = MakeUnique<FThread>(TEXT("RenderAsyncPlayerInputTestFreeRunningDriver"),
				[this, &Lane]()
				{
					while (!bStopRequested.load())
					{
						Lane.RunFrame();
						NumFrames.fetch_add(1);
						FrameDone->Trigger();
						FPlatformProcess::YieldThread();
					}
				});
		}

		virtual void Stop() override
		{
			if (Thread.IsValid())
			{
				bStopRequested = true;
				Thread->Join();
				Thread.Reset();
			}
		}

		/** Returns once a frame has started and ended after the call. */
		void WaitForNextFrame()
		{
			FrameDone->Reset();
			FrameDone->Wait();
			FrameDone->Reset();
			FrameDone->Wait();
		}

		std::atomic<int32> NumFrames { 0 };

	private:
		FEvent* FrameDone;
		TUniquePtr<FThread> Thread;
		std::atomic<bool> bStopRequested { false };
	};

	/** A world for the test's objects, never ticked and never rendered, released when the test ends. */
	struct FTestWorld
	{
		UWorld* World = nullptr;

		FTestWorld()
		{
			const FName WorldName = MakeUniqueObjectName(GetTransientPackage(), UWorld::StaticClass(), TEXT("RenderAsyncPlayerInputTestWorld"));
			const UWorld::InitializationValues Values = UWorld::InitializationValues()
				.InitializeScenes(false)
				.AllowAudioPlayback(false)
				.RequiresHitProxies(false)
				.CreatePhysicsScene(false)
				.CreateNavigation(false)
				.CreateAISystem(false)
				.ShouldSimulatePhysics(false)
				.CreateFXSystem(false)
				.SetTransactional(false);
			World = UWorld::CreateWorld(EWorldType::Game, /*bInformEngineOfWorld*/ false, WorldName, GetTransientPackage(), /*bAddToRoot*/ true, ERHIFeatureLevel::Num, &Values, /*bInSkipInitWorld*/ true);
		}

		~FTestWorld()
		{
			// Never initialized, so not cleaned up either: unrooted, it goes with the next garbage collection.
			World->RemoveFromRoot();
			World->MarkAsGarbage();
		}
	};

	/**
	 * A bare local player starts every local player subsystem. One of them reports an error without its own viewport
	 * client, which these players never have; its check is off while one exists.
	 */
	struct FScopedBareLocalPlayerSupport
	{
		IConsoleVariable* CheckViewportClient = IConsoleManager::Get().FindConsoleVariable(TEXT("CommonUI.Debug.CheckGameViewportClientValid"));
		int32 PreviousValue = 0;
		EConsoleVariableFlags PreviousSetBy = ECVF_SetByConstructor;

		FScopedBareLocalPlayerSupport()
		{
			if (CheckViewportClient != nullptr)
			{
				PreviousValue = CheckViewportClient->GetInt();
				PreviousSetBy = EConsoleVariableFlags(CheckViewportClient->GetFlags() & ECVF_SetByMask);
				CheckViewportClient->Set(0, PreviousSetBy);
			}
		}

		~FScopedBareLocalPlayerSupport()
		{
			if (CheckViewportClient != nullptr)
			{
				CheckViewportClient->Set(PreviousValue, PreviousSetBy);
			}
		}
	};

	/** A local player with a real Enhanced Input subsystem and its controller's Enhanced Input component. */
	struct FTestPlayer
	{
		FScopedBareLocalPlayerSupport BareLocalPlayerSupport;
		APlayerController* Controller = nullptr;
		ULocalPlayer* LocalPlayer = nullptr;
		UEnhancedInputLocalPlayerSubsystem* Subsystem = nullptr;
		URenderAsyncEnhancedInputComponent* Input = nullptr;
		UInputMappingContext* Context = nullptr;

		FTestPlayer(UWorld& World, const int32 UserId)
		{
			Controller = NewObject<APlayerController>(World.GetCurrentLevel());
			Controller->PlayerInput = NewObject<UEnhancedPlayerInput>(Controller);
			Input = NewObject<URenderAsyncEnhancedInputComponent>(Controller);
			Controller->InputComponent = Input;
			LocalPlayer = NewObject<ULocalPlayer>(GEngine);
			LocalPlayer->PlayerController = Controller;
			Controller->Player = LocalPlayer;
			LocalPlayer->PlayerAdded(nullptr, FPlatformUserId::CreateFromInternalId(UserId));
			// Listed in the world as a spawned controller is, so the local player finds it there.
			World.AddController(Controller);
			Subsystem = ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(LocalPlayer);
			Context = NewObject<UInputMappingContext>(Controller);
		}

		~FTestPlayer()
		{
			Controller->GetWorld()->RemoveController(Controller);
			LocalPlayer->PlayerRemoved();
			Controller->Player = nullptr;
			LocalPlayer->PlayerController = nullptr;
		}

		UInputAction* MapAction(const FKey& Key, const EInputActionValueType ValueType)
		{
			UInputAction* Action = NewObject<UInputAction>(Controller);
			Action->ValueType = ValueType;
			Context->MapKey(Action, Key);
			return Action;
		}

		void ApplyContext()
		{
			FModifyContextOptions Options;
			Options.bForceImmediately = true;
			Subsystem->AddMappingContext(Context, 0, Options);
		}

		void RebuildMappings()
		{
			FModifyContextOptions Options;
			Options.bForceImmediately = true;
			Subsystem->RequestRebuildControlMappings(Options);
			// The Enhanced Input module tells the listeners on its next tick; the test has no tick.
			Subsystem->ControlMappingsRebuiltDelegate.Broadcast();
		}

		/**
		 * What one mouse count is worth to an action: the player input's axis sensitivity for the mouse, which the
		 * game thread applies and the mirror copies with the rest of the axis configuration.
		 */
		double MouseScale() const
		{
			return double(Controller->PlayerInput->GetMouseSensitivityX());
		}

		/** One evaluation of the game thread's own player input, as a game frame makes it. */
		void EvaluateGameInput()
		{
			UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Controller->PlayerInput);
			const TArray<UInputComponent*> Stack = { Input };
			PlayerInput->Tick(1.0f / 30.0f);
			PlayerInput->ProcessInputStack(Stack, 1.0f / 30.0f, false);
		}
	};

	/** Capture times in the past, a millisecond apart, so every drain takes them and no two coincide by accident. */
	struct FTimeline
	{
		uint64 Base = 0;
		uint64 Millisecond = 0;

		FTimeline()
		{
			Millisecond = FMath::Max<uint64>(1, uint64(0.001 / FPlatformTime::GetSecondsPerCycle64()));
			Base = FPlatformTime::Cycles64() - 2000 * Millisecond;
		}

		uint64 At(const int32 Milliseconds) const
		{
			return Base + uint64(Milliseconds) * Millisecond;
		}

		double Seconds(const int32 FromMilliseconds, const int32 ToMilliseconds) const
		{
			return double(At(ToMilliseconds) - At(FromMilliseconds)) * FPlatformTime::GetSecondsPerCycle64();
		}
	};

	static void ReleaseTestInput();

	/**
	 * A lane for a test world, enabled, live without the input thread (the test sends its events through the pump
	 * itself), with the cut set by the test. Puts every setting it changes back on exit.
	 */
	struct FTestLane
	{
		/** The test's capture times. Keyboard and mouse events captured after At(LastPlatformMillisecond) are not the test's. */
		static constexpr int32 LastPlatformMillisecond = 1000;

		const FTimeline Time;
		TStrongObjectPtr<URenderAsyncPlayerInputLane> Lane;
		uint64 Cut = 0;
		IConsoleVariable* EnableVariable = nullptr;
		bool bWasEnabled = false;
		EConsoleVariableFlags EnableSetBy = ECVF_SetByConstructor;
		bool bWasFilteringInputModes = false;

		explicit FTestLane(UWorld& World, const bool bEnabled = true)
			: Lane(NewObject<URenderAsyncPlayerInputLane>(&World))
		{
			EnableVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("RenderAsyncPlayerInput.Enable"));
			bWasEnabled = EnableVariable->GetBool();
			EnableSetBy = EConsoleVariableFlags(EnableVariable->GetFlags() & ECVF_SetByMask);
			EnableVariable->Set(bEnabled, EnableSetBy);

			// The test contexts are not filtered by input mode: the mirrors evaluate them in no mode.
			UEnhancedInputDeveloperSettings* Settings = GetMutableDefault<UEnhancedInputDeveloperSettings>();
			bWasFilteringInputModes = Settings->bEnableInputModeFiltering;
			Settings->bEnableInputModeFiltering = false;

			Lane->Initialize();
			Lane->SetInputThreadRunningOverrideForTests(true);
			Lane->SetPlatformInputEndForTests(Time.At(LastPlatformMillisecond));
			Lane->SetCutSourceForTests(
				[this]()
				{
					return Cut;
				});
		}

		~FTestLane()
		{
			ReleaseTestInput();
			if (FSlateApplication::IsInitialized())
			{
				if (const TSharedPtr<GenericApplication> PlatformApplication = FSlateApplication::Get().GetPlatformApplication())
				{
					PlatformApplication->DiscardGameInputEvents();
				}
			}
			Lane->Deinitialize();
			EnableVariable->Set(bWasEnabled, EnableSetBy);
			GetMutableDefault<UEnhancedInputDeveloperSettings>()->bEnableInputModeFiltering = bWasFilteringInputModes;
		}

		void SetEnabled(const bool bEnabled)
		{
			EnableVariable->Set(bEnabled, EnableSetBy);
		}

		/** The game thread's tick: publishes the bound states with Cut. */
		void Publish(const uint64 InCut)
		{
			Cut = InCut;
			Lane->Tick();
		}
	};

	static void SendMouseX(const int32 Counts, const uint64 Cycles)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = Cycles;
		Event.Channel = EInputEventChannel::Platform;
		Event.Payload.Emplace<FInputEventRawMouseMove>(FInputEventRawMouseMove{ Counts, 0 });
		FGenericPlatformInputPump::Get().EnqueueToAllConsumers(Event);
	}

	static void SendStick(const FKey& Axis, const float Value, const int32 UserId, const uint64 Cycles)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = Cycles;
		Event.Channel = EInputEventChannel::Game;
		Event.Payload.Emplace<FInputEventControllerAnalog>(FInputEventControllerAnalog{ Axis.GetFName(), FPlatformUserId::CreateFromInternalId(UserId), FInputDeviceId::CreateFromInternalId(UserId), Value });
		FGenericPlatformInputPump::Get().EnqueueToAllConsumers(Event);
	}

	static void SendButton(const FKey& Key, const bool bPressed, const int32 UserId, const uint64 Cycles)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = Cycles;
		Event.Channel = EInputEventChannel::Game;
		Event.Payload.Emplace<FInputEventControllerButton>(FInputEventControllerButton{ Key.GetFName(), FPlatformUserId::CreateFromInternalId(UserId), FInputDeviceId::CreateFromInternalId(UserId), false, bPressed });
		FGenericPlatformInputPump::Get().EnqueueToAllConsumers(Event);
	}

	/**
	 * The pump is the process's: what a test pressed or deflected must be let go again, or the game thread's own
	 * consumers would hold it after the test.
	 */
	static void ReleaseTestInput()
	{
		const uint64 Now = FPlatformTime::Cycles64();
		for (const int32 UserId : { FirstTestUserId, SecondTestUserId })
		{
			SendButton(EKeys::Gamepad_FaceButton_Right, false, UserId, Now);
			SendButton(EKeys::Gamepad_FaceButton_Bottom, false, UserId, Now);
			for (const FKey& Axis : { EKeys::Gamepad_RightX, EKeys::Gamepad_RightY, EKeys::Gamepad_LeftX })
			{
				SendStick(Axis, 0.0f, UserId, Now);
			}
		}
	}

	/** The look bindings of one player on one move-only state handle. */
	struct FTestLook
	{
		TPredictedInputStateHandle<FTestLookState> Handle = TPredictedInputStateHandle<FTestLookState>::Create();
		FTestLookState& State = Handle.Game();
		UInputAction* Mouse = nullptr;
		UInputAction* Stick = nullptr;
		UInputAction* Freeze = nullptr;

		void Bind(FTestPlayer& Player)
		{
			Mouse = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
			Stick = Player.MapAction(EKeys::Gamepad_RightY, EInputActionValueType::Axis1D);
			Freeze = Player.MapAction(EKeys::Gamepad_FaceButton_Right, EInputActionValueType::Boolean);
			Player.ApplyContext();
			BindTestAction(Player.Input, Mouse, ETriggerEvent::Triggered, EPredictedInputKind::Delta, Handle, &ApplyMouseLook);
			BindTestAction(Player.Input, Stick, ETriggerEvent::Triggered, EPredictedInputKind::Rate, Handle, &ApplyStickLook);
			BindTestAction(Player.Input, Freeze, ETriggerEvent::Started, EPredictedInputKind::Delta, Handle, &ToggleFreeze);
			Player.EvaluateGameInput();
		}

		FTestLookState Shown() const
		{
			FTestLookState Out;
			Out.YawDegrees = -12345.0;
			Handle.ReadPresented(Out);
			return Out;
		}
	};
}

namespace UE::RenderAsyncPlayerInput::Private
{
	struct FPresentedStorageTestAccess
	{
		static void CheckReservations(FAutomationTestBase& Test)
		{
			FPredictedStateStorage Storage(sizeof(uint64), alignof(uint64));
			const uint64 First = 123;
			const uint64 Next = 456;
			Test.TestTrue(TEXT("Initial presentation"), Storage.WritePresented(&First, First));
			const uint32 Active = Storage.PresentedActiveIdx.load();
			auto& A = Storage.PresentedSlotState[(Active + 1) % 3];
			auto& B = Storage.PresentedSlotState[(Active + 2) % 3];
			A.store(1);
			B.store(1);
			Test.TestFalse(TEXT("Pinned inactive slots skip the write"), Storage.WritePresented(&Next, Next));
			uint64 Value = 0;
			uint64 Stamp = 0;
			Test.TestTrue(TEXT("Previous presentation remains readable"), Storage.ReadPresented(&Value, sizeof(Value), &Stamp));
			Test.TestEqual(TEXT("Payload unchanged"), Value, First);
			Test.TestEqual(TEXT("Timestamp unchanged"), Stamp, First);
			B.store(0);
			Test.TestTrue(TEXT("One free slot permits progress"), Storage.WritePresented(&Next, Next));
			A.store(0);
			Test.TestTrue(TEXT("New presentation readable"), Storage.ReadPresented(&Value, sizeof(Value), &Stamp));
			Test.TestEqual(TEXT("Updated payload"), Value, Next);
			Test.TestEqual(TEXT("Updated timestamp"), Stamp, Next);
		}

		static void StressReaders(FAutomationTestBase& Test)
		{
			struct FPayload
			{
				uint64 Words[256];
			};
			FPredictedStateStorage Storage(sizeof(FPayload), alignof(FPayload));
			std::atomic<int32> Ready { 0 };
			std::atomic<int32> Reads { 0 };
			std::atomic<bool> Torn { false };
			std::atomic<bool> Done { false };
			TArray<TUniquePtr<FThread>> Threads;
			for (int32 Index = 0; Index < 4; ++Index)
			{
				Threads.Add(MakeUnique<FThread>(TEXT("PresentedStateReaderTest"), [&]()
				{
					FPayload Copy;
					uint64 Stamp = 0;
					++Ready;
					do
					{
						if (Storage.ReadPresented(&Copy, sizeof(Copy), &Stamp))
						{
							for (int32 Word = 0; Word < 256; ++Word)
							{
								if (Copy.Words[Word] != (Stamp ^ uint64(Word)))
								{
									Torn.store(true);
								}
							}
							++Reads;
						}
					} while (!Done.load());
				}));
			}
			while (Ready.load() < Threads.Num())
			{
				FPlatformProcess::YieldThread();
			}
			FPayload Payload;
			for (uint64 Generation = 1; Generation <= 20000; ++Generation)
			{
				for (int32 Word = 0; Word < 256; ++Word)
				{
					Payload.Words[Word] = Generation ^ uint64(Word);
				}
				Storage.WritePresented(&Payload, Generation);
			}
			Done.store(true);
			for (const TUniquePtr<FThread>& Thread : Threads)
			{
				Thread->Join();
			}
			Test.TestTrue(TEXT("Readers acquired presentations"), Reads.load() > 0);
			Test.TestFalse(TEXT("Every payload word matches its generation"), Torn.load());
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderInputReservationsTest, "Input.RenderAsyncPlayerInput.PinnedReadersSkipWrite", RenderAsyncPlayerInputTestFlags)

bool FRenderInputReservationsTest::RunTest(const FString& Parameters)
{
	UE::RenderAsyncPlayerInput::Private::FPresentedStorageTestAccess::CheckReservations(*this);
	UE::RenderAsyncPlayerInput::Private::FPresentedStorageTestAccess::StressReaders(*this);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputIdentityTest, "Input.RenderAsyncPlayerInput.HandlerIdentityOverEverySplit", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputIdentityTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);

	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);
	TestTrue(TEXT("The lane is live"), Test.Lane->IsLive());

	Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
	if (!TestNotNull(TEXT("The player has a render mirror"), LanePlayer))
	{
		return false;
	}

	// A scripted range: mouse deltas, a stick that moves and holds, and a freeze that toggles in the middle. In two
	// frames, so that no frame has more capture times than it evaluates one by one.
	SendMouseX(3, Time.At(10));
	SendStick(EKeys::Gamepad_RightY, 0.5f, FirstTestUserId, Time.At(12));
	SendMouseX(-1, Time.At(15));
	SendMouseX(4, Time.At(20));
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(25));
	SendMouseX(7, Time.At(27));
	Test.Lane->RunFrame();
	SendButton(EKeys::Gamepad_FaceButton_Right, false, FirstTestUserId, Time.At(30));
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(33));
	SendStick(EKeys::Gamepad_RightY, -1.0f, FirstTestUserId, Time.At(35));
	SendMouseX(2, Time.At(40));
	SendStick(EKeys::Gamepad_RightY, 0.0f, FirstTestUserId, Time.At(45));
	SendMouseX(5, Time.At(50));
	const uint64 ReadCycles = Time.At(60);

	// The whole range on the initial state: the frame evaluates the rest and presents up to the read time.
	const FTestLookState Initial = Look.State;
	LanePlayer->SetReadCyclesOverrideForTests(ReadCycles);
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	const FTestLookState Whole = Look.Shown();
	const Private::FRenderAsyncLocalPlayerInput::FFrameStateForTests Evaluated = LanePlayer->SaveFrameStateForTests();
	TestEqual(TEXT("Every capture time made a batch"), Evaluated.Batches.Num(), 12);

	// Mouse: 3 - 1 + 4, then 7 while frozen, then 2 + 5.
	TestEqual(TEXT("The mouse turned the view by the counts that were not frozen"), Whole.YawDegrees, 13.0 * Player.MouseScale(), 1.0e-5);
	// Stick: 0.5 from 12 to 25 ms and, after the freeze, from 33 to 35 ms; -1 from 35 to 45 ms. At 90 degrees a second.
	const double ExpectedPitch = 90.0 * (0.5 * Time.Seconds(12, 25) + 0.5 * Time.Seconds(33, 35) - 1.0 * Time.Seconds(35, 45));
	TestEqual(TEXT("The stick turned the view for the time it was held and not frozen"), Whole.PitchDegrees, ExpectedPitch, 1.0e-4);
	TestEqual(TEXT("That is -0.225 degrees"), ExpectedPitch, -0.225, 1.0e-4);
	TestFalse(TEXT("The second press took the freeze off again"), Whole.bFrozen);

	// Every split: the game consumed the input up to Split (its state shows that part), published it
	// with Split as the cut, and the next frame presents the rest. The result is the whole range's.
	int32 NumSplits = 0;
	for (int32 SplitMilliseconds = 0; SplitMilliseconds <= 60; ++SplitMilliseconds)
	{
		const uint64 Split = Time.At(SplitMilliseconds);

		LanePlayer->RestoreFrameStateForTests(Evaluated);
		LanePlayer->SetReadCyclesOverrideForTests(Split);
		Look.State = Initial;
		Test.Publish(Time.At(0));
		Test.Lane->RunFrame();
		const FTestLookState Consumed = Look.Shown();

		LanePlayer->RestoreFrameStateForTests(Evaluated);
		LanePlayer->SetReadCyclesOverrideForTests(ReadCycles);
		Look.State = Consumed;
		Test.Publish(Split);
		Test.Lane->RunFrame();
		const FTestLookState Rest = Look.Shown();

		// Deltas and toggles are applied once each, in the same order: the same operations, the same bits.
		TestEqual(*FString::Printf(TEXT("Split at %d ms: mouse yaw is exact"), SplitMilliseconds), Rest.YawDegrees, Whole.YawDegrees);
		TestEqual(*FString::Printf(TEXT("Split at %d ms: freeze is exact"), SplitMilliseconds), Rest.bFrozen, Whole.bFrozen);
		// A held rate cut in two is v*a + v*b against v*(a + b): rounding only.
		TestEqual(*FString::Printf(TEXT("Split at %d ms: stick pitch within rounding"), SplitMilliseconds), Rest.PitchDegrees, Whole.PitchDegrees, 1.0e-6);
		++NumSplits;
	}
	TestEqual(TEXT("Every split was checked"), NumSplits, 61);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputCutTest, "Input.RenderAsyncPlayerInput.PendingStartsAfterTheCut", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputCutTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);

	SendMouseX(1, Time.At(10));
	SendMouseX(10, Time.At(20));
	SendMouseX(100, Time.At(30));

	// The game consumed up to the second event: the frame shows the state plus the third, once.
	Look.State.YawDegrees = 0.0;
	Test.Publish(Time.At(20));
	Test.Lane->RunFrame();
	const double MouseScale = Player.MouseScale();
	TestTrue(TEXT("A mouse count is worth something"), MouseScale > 0.0);
	TestEqual(TEXT("Only the event after the cut is pending"), Look.Shown().YawDegrees, 100.0 * MouseScale, 1.0e-5);
	uint64 NewestInputCycles = 0;
	FTestLookState Unused;
	Look.Handle.ReadPresented(Unused, &NewestInputCycles);
	TestTrue(TEXT("The view stands at an input time that includes the newest event"), NewestInputCycles >= Time.At(30));

	// Another frame on the same publish shows the same: the render lane keeps nothing across frames.
	Test.Lane->RunFrame();
	TestEqual(TEXT("A second frame on the same cut shows the same"), Look.Shown().YawDegrees, 100.0 * MouseScale, 1.0e-5);

	// The game consumes the third event and publishes: nothing is pending, and nothing is applied twice.
	Look.State.YawDegrees = 100.0 * MouseScale;
	Test.Publish(Time.At(30));
	Test.Lane->RunFrame();
	TestEqual(TEXT("After the cut passes the event, it is in the state only"), Look.Shown().YawDegrees, 100.0 * MouseScale);

	// An event exactly at the cut belongs to the state.
	SendMouseX(1000, Time.At(40));
	Look.State.YawDegrees = 0.0;
	Test.Publish(Time.At(40));
	Test.Lane->RunFrame();
	TestEqual(TEXT("An event at the cut is not pending"), Look.Shown().YawDegrees, 0.0);
	return true;
}

#if ALLOW_CONSOLE
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputGateTest, "Input.RenderAsyncPlayerInput.GameplayInputBlockStopsDeliveryAndFlushesOnce", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputGateTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FGenericPlatformInputPump& Pump = FGenericPlatformInputPump::Get();
	if (Pump.IsGameplayInputBlocked())
	{
		// The developer console is open: the block this test adds would not be the first, so it has nothing to show.
		AddInfo(TEXT("Skipped: gameplay input is already blocked (the developer console is open)."));
		return true;
	}

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);
	Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
	if (!TestNotNull(TEXT("The player has a render mirror"), LanePlayer))
	{
		return false;
	}

	// The stick is held: it turns the view up to the read time.
	SendStick(EKeys::Gamepad_RightY, 1.0f, FirstTestUserId, Time.At(10));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	TestTrue(TEXT("The held stick turns the view"), Look.Shown().PitchDegrees > 0.0);
	TestEqual(TEXT("No flush yet"), LanePlayer->GetNumFlushesForTests(), 0);

	// The block flushes both consumers once, and holds back what comes after it.
	Pump.AddGameplayInputBlock();
	ON_SCOPE_EXIT
	{
		Pump.RemoveGameplayInputBlock();
	};
	Pump.AddGameplayInputBlock();
	Pump.RemoveGameplayInputBlock();
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, FPlatformTime::Cycles64());
	Test.Lane->RunFrame();
	TestEqual(TEXT("One flush per consumer, from the first block only"), LanePlayer->GetNumFlushesForTests(), 2);
	TestFalse(TEXT("The press sent while blocked never arrives"), Look.Shown().bFrozen);

	// The flush released the stick: the view stops where the flush was, and a publish past it shows the state alone.
	Look.State.PitchDegrees = 0.0;
	Test.Publish(FPlatformTime::Cycles64());
	Test.Lane->RunFrame();
	TestEqual(TEXT("After the flush the released stick turns nothing"), Look.Shown().PitchDegrees, 0.0);
	return true;
}
#endif // ALLOW_CONSOLE

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputRebuildTest, "Input.RenderAsyncPlayerInput.RebuildAndPlayerMappedKeyReachTheMirror", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputRebuildTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	UEnhancedInputDeveloperSettings* Settings = GetMutableDefault<UEnhancedInputDeveloperSettings>();
	const bool bHadUserSettings = Settings->bEnableUserSettings;
	Settings->bEnableUserSettings = true;
	ON_SCOPE_EXIT
	{
		Settings->bEnableUserSettings = bHadUserSettings;
	};

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Mouse = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	UPlayerMappableKeySettings* MappableSettings = NewObject<UPlayerMappableKeySettings>(Look.Mouse);
	MappableSettings->Name = TEXT("RenderAsyncPlayerInputTestLook");
	// The action's settings are protected: set through reflection, as the editor does.
	FindFProperty<FObjectProperty>(UInputAction::StaticClass(), TEXT("PlayerMappableKeySettings"))->SetObjectPropertyValue_InContainer(Look.Mouse, MappableSettings);
	Player.ApplyContext();
	BindTestAction(Player.Input, Look.Mouse, ETriggerEvent::Triggered, EPredictedInputKind::Delta, Look.Handle, &ApplyMouseLook);
	Player.EvaluateGameInput();

	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);

	// A rebuild after the lane went live: the stick now also drives the look action.
	Player.Context->MapKey(Look.Mouse, EKeys::Gamepad_RightX);
	Player.RebuildMappings();
	SendStick(EKeys::Gamepad_RightX, 1.0f, FirstTestUserId, Time.At(10));
	Test.Lane->RunFrame();
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	TestEqual(TEXT("Before the game thread's next tick the mirror has the old mappings"), Look.Shown().YawDegrees, 0.0);

	Test.Publish(Time.At(10));
	SendStick(EKeys::Gamepad_RightX, 0.5f, FirstTestUserId, Time.At(20));
	Test.Lane->RunFrame();
	TestTrue(TEXT("After it, the rebuilt mapping drives the predicted action"), Look.Shown().YawDegrees > 0.0);

	// Release the stick, so only the key mapped next can turn the view.
	SendStick(EKeys::Gamepad_RightX, 0.0f, FirstTestUserId, Time.At(25));
	Test.Lane->RunFrame();

	// A key the player mapped: the user settings the mirror rebuilds against carry it.
	Player.Subsystem->InitalizeUserSettings();
	UEnhancedInputUserSettings* UserSettings = Player.Subsystem->GetUserSettings();
	if (!TestNotNull(TEXT("The player has user settings"), UserSettings))
	{
		return false;
	}
	UserSettings->RegisterInputMappingContext(Player.Context);
	FMapPlayerKeyArgs Args;
	Args.MappingName = MappableSettings->Name;
	Args.Slot = EPlayerMappableKeySlot::First;
	Args.NewKey = EKeys::Gamepad_LeftX;
	FGameplayTagContainer Failure;
	UserSettings->MapPlayerKey(Args, Failure);
	Player.RebuildMappings();
	Test.Publish(Time.At(30));

	Look.State.YawDegrees = 0.0;
	SendStick(EKeys::Gamepad_LeftX, 1.0f, FirstTestUserId, Time.At(40));
	Test.Publish(Time.At(30));
	Test.Lane->RunFrame();
	TestTrue(TEXT("The player-mapped key drives the predicted action"), Look.Shown().YawDegrees > 0.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputFallbackTest, "Input.RenderAsyncPlayerInput.FallbackIsTheDefaultBinding", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputFallbackTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	for (const bool bLaneEnabled : { true, false })
	{
		FTestWorld TestWorld;
		UWorld* World = TestWorld.World;
		FTestPlayer Player(*World, FirstTestUserId);
		FTestLane Test(*World, bLaneEnabled);
		// The input thread is off: the lane must not go live, and the predicted bindings must be plain bindings.
		Test.Lane->SetInputThreadRunningOverrideForTests(false);

		FTestLook Predicted;
		Predicted.Bind(Player);
		FTestLookState DefaultState;
		UEnhancedInputComponent* DefaultInput = NewObject<UEnhancedInputComponent>(Player.Controller);
		DefaultInput->BindActionInstanceLambda(Predicted.Mouse, ETriggerEvent::Triggered,
			[&DefaultState](const FInputActionInstance& Instance)
			{
				ApplyMouseLook(FPredictedInputParams{ Instance.GetValue(), Instance.GetTriggerEvent(), 0.0f, true }, DefaultState);
			});
		DefaultInput->BindActionInstanceLambda(Predicted.Freeze, ETriggerEvent::Started,
			[&DefaultState](const FInputActionInstance& Instance)
			{
				ToggleFreeze(FPredictedInputParams{ Instance.GetValue(), Instance.GetTriggerEvent(), 0.0f, true }, DefaultState);
			});

		Test.Publish(0);
		TestFalse(TEXT("Without the input thread the lane is not live"), Test.Lane->IsLive());
		TestNull(TEXT("Without the input thread the lane makes no listener, mirror or pump consumer"), Test.Lane->GetListenerForTests());

		// The game thread's own evaluation, a few frames of mouse and a freeze in the middle.
		UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Player.Controller->PlayerInput);
		const TArray<UInputComponent*> Stack = { DefaultInput, Player.Input };
		const auto Frame = [PlayerInput, &Stack]()
		{
			PlayerInput->Tick(1.0f / 30.0f);
			PlayerInput->ProcessInputStack(Stack, 1.0f / 30.0f, false);
		};
		PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 4.0f, 1.0f / 30.0f, 1, 0));
		Frame();
		PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::Gamepad_FaceButton_Right, IE_Pressed, 1.0f, false, 0));
		Frame();
		PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 9.0f, 1.0f / 30.0f, 1, 0));
		Frame();
		PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::Gamepad_FaceButton_Right, IE_Released, 0.0f, false, 0));
		Frame();
		PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, -2.0f, 1.0f / 30.0f, 1, 0));
		Frame();

		const TCHAR* Variant = bLaneEnabled ? TEXT("enabled, no input thread") : TEXT("disabled");
		TestTrue(*FString::Printf(TEXT("%s: the mouse turned the game's view"), Variant), Predicted.State.YawDegrees != 0.0);
		TestEqual(*FString::Printf(TEXT("%s: same yaw as a default binding"), Variant), Predicted.State.YawDegrees, DefaultState.YawDegrees);
		TestEqual(*FString::Printf(TEXT("%s: same freeze as a default binding"), Variant), Predicted.State.bFrozen, DefaultState.bFrozen);
		FTestLookState Unused;
		TestFalse(*FString::Printf(TEXT("%s: the view has no presented state and shows the game's"), Variant), Predicted.Handle.ReadPresented(Unused));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputSplitScreenTest, "Input.RenderAsyncPlayerInput.EachLocalPlayerGetsOnlyItsOwnDevices", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputSplitScreenTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer First(*World, FirstTestUserId);
	FTestPlayer Second(*World, SecondTestUserId);
	FTestLook FirstLook;
	FTestLook SecondLook;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	FirstLook.Bind(First);
	SecondLook.Bind(Second);

	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);
	TestNotNull(TEXT("The first player has a mirror"), Test.Lane->FindPlayerForTests(First.Subsystem));
	TestNotNull(TEXT("The second player has a mirror"), Test.Lane->FindPlayerForTests(Second.Subsystem));

	SendButton(EKeys::Gamepad_FaceButton_Right, true, SecondTestUserId, Time.At(10));
	SendStick(EKeys::Gamepad_RightY, 1.0f, FirstTestUserId, Time.At(10));
	SendMouseX(5, Time.At(20));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();

	TestTrue(TEXT("The second player's gamepad freezes the second view"), SecondLook.Shown().bFrozen);
	TestFalse(TEXT("The second player's gamepad does not freeze the first view"), FirstLook.Shown().bFrozen);
	TestTrue(TEXT("The first player's stick turns the first view"), FirstLook.Shown().PitchDegrees > 0.0);
	TestEqual(TEXT("The first player's stick does not turn the second view"), SecondLook.Shown().PitchDegrees, 0.0);
	TestEqual(TEXT("The mouse (no user) turns the primary player's view"), FirstLook.Shown().YawDegrees, 5.0 * First.MouseScale(), 1.0e-5);
	TestEqual(TEXT("The mouse does not turn the other player's view"), SecondLook.Shown().YawDegrees, 0.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputThreadTest, "Input.RenderAsyncPlayerInput.DrivenFromAnotherThread", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputThreadTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);
	TSharedRef<FThreadDriver> Driver = MakeShared<FThreadDriver>();
	Test.Lane->SetDriver(Driver);
	Test.Publish(0);
	TestTrue(TEXT("The lane is live on the thread driver"), Test.Lane->IsLive());

	SendMouseX(6, Time.At(10));
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(20));
	SendMouseX(6, Time.At(30));
	Test.Publish(Time.At(0));
	Driver->RunOnce();

	const FTestLookState Shown = Look.Shown();
	TestTrue(TEXT("The frame ran on the driver's thread"), Driver->FrameThreadId != 0 && Driver->FrameThreadId != FPlatformTLS::GetCurrentThreadId());
	TestEqual(TEXT("The mouse before the freeze turned the view, the mouse after it did not"), Shown.YawDegrees, 6.0 * Player.MouseScale(), 1.0e-5);
	TestTrue(TEXT("The freeze applied at its place"), Shown.bFrozen);

	// Gameplay changes its own state meanwhile (the game thread keeps ticking while the driver runs frames).
	for (int32 Tick = 0; Tick < 50; ++Tick)
	{
		Look.State.DegreesPerCount = 1.0 + double(Tick);
		Test.Publish(Time.At(0));
		Driver->RunOnce();
	}
	TestEqual(TEXT("Frames keep running against new publishes"), Look.Shown().DegreesPerCount, 50.0);

	// Switching back to the game-thread driver stops the thread before the lane carries on.
	Test.Lane->SetDriver(nullptr);
	TestTrue(TEXT("The lane stays live on the game-thread driver"), Test.Lane->IsLive());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputConcurrentTest, "Input.RenderAsyncPlayerInput.DrivenFromAnotherThreadWhileTheGameTicks", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputConcurrentTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	UInputAction* Count = Player.MapAction(EKeys::Gamepad_FaceButton_Bottom, EInputActionValueType::Boolean);
	Look.Bind(Player);
	BindTestAction(Player.Input, Count, ETriggerEvent::Started, EPredictedInputKind::Delta, Look.Handle, &CountPress);
	Player.EvaluateGameInput();
	TSharedRef<FFreeRunningDriver> Driver = MakeShared<FFreeRunningDriver>();
	Test.Lane->SetDriver(Driver);
	Test.Publish(0);
	if (!TestTrue(TEXT("The lane is live on the free-running driver"), Test.Lane->IsLive()))
	{
		return false;
	}

	// Frames run back to back on the driver's thread: they record samples and run the count handler, while the game
	// thread presses a button once per tick, publishes a new state, reads the view and, half way, adds a predicted
	// binding (the player is rebuilt under the running frames). The presses carry the real time, because a frame that
	// finds nothing to evaluate stands at its real read time, and nothing older than that keeps its place.
	//
	// Tick k publishes yaw = pitch = rate = k with the cut at the previous tick's release, so the press of tick k is
	// pending. A presented state is whole when its pitch and rate are the same published number, and its yaw is that
	// number plus a whole number of pending presses.
	constexpr int32 NumTicks = 400;
	int32 NumBroken = 0;
	uint64 PreviousReleaseCycles = FPlatformTime::Cycles64();
	const auto Tick = [&Look, &Test, &Player, &PreviousReleaseCycles, &NumBroken](const int32 TickIndex, const bool bRelease)
	{
		Look.State.YawDegrees = double(TickIndex);
		Look.State.PitchDegrees = double(TickIndex);
		Look.State.DegreesPerSecond = double(TickIndex);

		const uint64 PressCycles = FMath::Max(FPlatformTime::Cycles64(), PreviousReleaseCycles + 1);
		SendButton(EKeys::Gamepad_FaceButton_Bottom, true, FirstTestUserId, PressCycles);
		if (bRelease)
		{
			SendButton(EKeys::Gamepad_FaceButton_Bottom, false, FirstTestUserId, PressCycles + 1);
		}
		Test.Publish(PreviousReleaseCycles);
		PreviousReleaseCycles = PressCycles + 1;

		FTestLookState Shown;
		if (Look.Handle.ReadPresented(Shown))
		{
			const double NumPending = Shown.YawDegrees - Shown.PitchDegrees;
			const bool bPublishIsWhole = Shown.PitchDegrees == Shown.DegreesPerSecond && Shown.PitchDegrees >= 1.0 && Shown.PitchDegrees <= double(TickIndex);
			const bool bPendingIsWhole = NumPending == FMath::FloorToDouble(NumPending) && NumPending >= 0.0 && NumPending <= double(TickIndex);
			if (!bPublishIsWhole || !bPendingIsWhole)
			{
				++NumBroken;
			}
		}
	};

	for (int32 TickIndex = 1; TickIndex < NumTicks; ++TickIndex)
	{
		if (TickIndex == NumTicks / 2)
		{
			UInputAction* Extra = Player.MapAction(EKeys::Gamepad_LeftX, EInputActionValueType::Axis1D);
			Player.RebuildMappings();
			BindTestAction(Player.Input, Extra, ETriggerEvent::Triggered, EPredictedInputKind::Rate, Look.Handle, &ApplyStickLook);
			Player.EvaluateGameInput();
		}
		Tick(TickIndex, /*bRelease*/ true);
	}

	// The last tick's press comes alone, after every earlier event was evaluated, and stays down: a frame that started
	// after its publish has it pending, so the handler ran for it on the driver's thread.
	Driver->WaitForNextFrame();
	Tick(NumTicks, /*bRelease*/ false);
	Driver->WaitForNextFrame();
	TestEqual(TEXT("No presented state mixed two publishes or half a handler"), NumBroken, 0);
	FTestLookState AfterLastTick;
	TestTrue(TEXT("A frame after the last publish presented it"), Look.Handle.ReadPresented(AfterLastTick) && AfterLastTick.PitchDegrees == double(NumTicks));
	TestTrue(TEXT("That frame ran the count handler for the pending press"), AfterLastTick.YawDegrees - AfterLastTick.PitchDegrees >= 1.0);

	// The game consumes everything: nothing is pending, and the view is the published state.
	SendButton(EKeys::Gamepad_FaceButton_Bottom, false, FirstTestUserId, PreviousReleaseCycles);
	Driver->WaitForNextFrame();
	Test.Publish(FPlatformTime::Cycles64());
	Driver->WaitForNextFrame();
	FTestLookState Last;
	TestTrue(TEXT("A frame presented the last publish"), Look.Handle.ReadPresented(Last));
	TestEqual(TEXT("Nothing is pending after the last cut"), Last.YawDegrees, double(NumTicks));
	TestTrue(TEXT("The driver ran frames"), Driver->NumFrames.load() > 0);

	// Back to the game-thread driver: the thread is stopped before the lane goes on.
	Test.Lane->SetDriver(nullptr);
	TestTrue(TEXT("The lane stays live on the game-thread driver"), Test.Lane->IsLive());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputSkippedFrameTest, "Input.RenderAsyncPlayerInput.FrameSkippedByGarbageCollectionLosesNoTime", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputSkippedFrameTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);

	// The test collects garbage: what only the test references must survive it.
	const TStrongObjectPtr<APlayerController> ControllerRoot(Player.Controller);
	const TStrongObjectPtr<ULocalPlayer> LocalPlayerRoot(Player.LocalPlayer);
	const TStrongObjectPtr<UInputMappingContext> ContextRoot(Player.Context);

	TSharedRef<FThreadDriver> Driver = MakeShared<FThreadDriver>();
	Test.Lane->SetDriver(Driver);
	Test.Publish(0);
	Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
	if (!TestTrue(TEXT("The lane is live on the thread driver"), Test.Lane->IsLive()) || !TestNotNull(TEXT("The player has a render mirror"), LanePlayer))
	{
		return false;
	}

	// The stick is deflected, then a frame runs on the driver's thread while garbage collection holds its lock.
	SendStick(EKeys::Gamepad_RightY, 1.0f, FirstTestUserId, Time.At(10));
	Test.Publish(Time.At(0));

	const UEnhancedInputAsyncListener* Listener = Test.Lane->GetListenerForTests();
	const uint64 NumEvaluationsBefore = Listener->GetEvaluationCount();
	bool bFrameRanDuringCollection = false;
	const FDelegateHandle CollectionStarted = FCoreUObjectDelegates::GetGarbageCollectStartedDelegate().AddLambda(
		[&Driver, &bFrameRanDuringCollection]()
		{
			Driver->RunOnce();
			bFrameRanDuringCollection = true;
		});
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	FCoreUObjectDelegates::GetGarbageCollectStartedDelegate().Remove(CollectionStarted);

	TestTrue(TEXT("A frame was asked for during the collection"), bFrameRanDuringCollection);
	TestEqual(TEXT("That frame evaluated nothing"), Listener->GetEvaluationCount(), NumEvaluationsBefore);
	FTestLookState Unused;
	TestFalse(TEXT("That frame presented nothing"), Look.Handle.ReadPresented(Unused));

	// The next frame: the deflection kept its capture time, so the view turns for the whole time since then.
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(110));
	Driver->RunOnce();
	TestEqual(TEXT("The next frame evaluates"), Listener->GetEvaluationCount(), NumEvaluationsBefore + 1);
	TestEqual(TEXT("The held stick covers the skipped frame's time too"), Look.Shown().PitchDegrees, 90.0 * Time.Seconds(10, 110), 1.0e-4);

	Test.Lane->SetDriver(nullptr);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputDeactivationTest, "Input.RenderAsyncPlayerInput.DeactivationNeverRunsAHandlerOnTheGameState", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputDeactivationTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);
	// Fires when the stick is let go, which is what the listener's last evaluation does to a held key.
	BindTestAction(Player.Input, Look.Stick, ETriggerEvent::Completed, EPredictedInputKind::Delta, Look.Handle, &ToggleFreeze);
	Player.EvaluateGameInput();
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);

	// The stick and the button are held on the mirror when the lane goes off.
	SendStick(EKeys::Gamepad_RightY, 1.0f, FirstTestUserId, Time.At(10));
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(20));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	TestTrue(TEXT("The held stick turns the view"), Look.Shown().PitchDegrees > 0.0);
	TestTrue(TEXT("The press froze the view"), Look.Shown().bFrozen);

	// Off: the listener releases the held keys with one last evaluation on the game thread.
	const FTestLookState Before = Look.State;
	Test.SetEnabled(false);
	Test.Publish(Time.At(0));
	TestFalse(TEXT("The lane went off"), Test.Lane->IsLive());
	TestTrue(TEXT("The release changed nothing in the game's state"), IsSameLook(Look.State, Before));
	FTestLookState Unused;
	TestFalse(TEXT("The view has no presented state while the lane is off"), Look.Handle.ReadPresented(Unused));

	// On again: the release is not shown later either. The frame presents the published state alone.
	Test.SetEnabled(true);
	Test.Publish(Time.At(30));
	Test.Lane->RunFrame();
	FTestLookState Shown;
	TestTrue(TEXT("The lane presents again"), Look.Handle.ReadPresented(Shown));
	TestTrue(TEXT("Nothing of the release reaches the presented state"), IsSameLook(Shown, Before));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputStateOwnerTest, "Input.RenderAsyncPlayerInput.StateIsNotTouchedOnceItsOwnerIsGone", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputStateOwnerTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;

	// A move-only state handle owns the storage. Releasing it stops both GT and RT from touching it, with no UAF.
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	TPredictedInputStateHandle<FTestLookState> State = Player.Input->CreatePredictedState<FTestLookState>();
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
	UInputAction* Mouse = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	Player.ApplyContext();
	BindTestAction(Player.Input, Mouse, ETriggerEvent::Triggered, EPredictedInputKind::Delta, State, &ApplyMouseLook);
	Player.EvaluateGameInput();
	TestEqual(TEXT("The game-thread binding exists"), Player.Input->GetActionEventBindings().Num(), 1);

	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);

	// While the handle lives, both sides run the handler.
	UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Player.Controller->PlayerInput);
	PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 4.0f, 1.0f / 30.0f, 1, 0));
	Player.EvaluateGameInput();
	TestEqual(TEXT("The game thread ran the handler on the state"), State.Game().YawDegrees, 4.0 * Player.MouseScale(), 1.0e-5);

	State.Game().YawDegrees = 0.0;
	SendMouseX(5, Time.At(10));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	FTestLookState Shown;
	TestTrue(TEXT("The lane presents the state"), State.ReadPresented(Shown));
	TestEqual(TEXT("The render side ran the handler on a copy, with the game thread's mouse scale"), Shown.YawDegrees, 5.0 * Player.MouseScale(), 1.0e-5);

	// Release the handle: neither GT nor RT touches it, and the next tick tears down the player and listener.
	State.Release();
	PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 4.0f, 1.0f / 30.0f, 1, 0));
	Player.EvaluateGameInput();
	SendMouseX(5, Time.At(20));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	TestNull(TEXT("The player without bindings is gone"), Test.Lane->FindPlayerForTests(Player.Subsystem));
	TestNull(TEXT("So is the listener"), Test.Lane->GetListenerForTests());
	TestFalse(TEXT("The released handle has no presented state"), State.ReadPresented(Shown));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputBacklogTest, "Input.RenderAsyncPlayerInput.BacklogIsEvaluatedInABoundedNumberOfPasses", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputBacklogTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);
	Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
	if (!TestNotNull(TEXT("The player has a render mirror"), LanePlayer))
	{
		return false;
	}

	// One frame's backlog, five times the limit: a mouse count on each of 40 milliseconds, and a stick that moved
	// twice among the oldest of them.
	constexpr int32 NumCaptureTimes = 40;
	constexpr int32 MaxBatches = Private::FRenderAsyncLocalPlayerInput::MaxBatchesPerFrame;
	static_assert(NumCaptureTimes == 5 * MaxBatches, "The backlog is five times what a frame evaluates one by one");
	for (int32 Milliseconds = 1; Milliseconds <= NumCaptureTimes; ++Milliseconds)
	{
		SendMouseX(1, Time.At(Milliseconds));
	}
	SendStick(EKeys::Gamepad_RightY, 0.25f, FirstTestUserId, Time.At(5));
	SendStick(EKeys::Gamepad_RightY, 1.0f, FirstTestUserId, Time.At(20));

	const int32 NumPassesBefore = LanePlayer->GetNumPassesForTests();
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(50));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();

	// The oldest 33 capture times share the first batch, the newest 7 have one each. Every batch has the held stick,
	// so every batch takes its second pass.
	TestEqual(TEXT("The frame evaluated the limit of batches"), LanePlayer->SaveFrameStateForTests().Batches.Num(), MaxBatches);
	TestEqual(TEXT("Two passes per batch"), LanePlayer->GetNumPassesForTests() - NumPassesBefore, 2 * MaxBatches);

	// Nothing is lost by the merge: every mouse count is applied once, and of the stick's two positions in the merged
	// batch the newer one is held (the two would otherwise add up to 1.25), from the merged batch's time on.
	const FTestLookState Shown = Look.Shown();
	TestEqual(TEXT("Every mouse count turned the view once"), Shown.YawDegrees, double(NumCaptureTimes) * Player.MouseScale(), 1.0e-4);
	const int32 MergedBatchMilliseconds = NumCaptureTimes - MaxBatches + 1;
	TestEqual(TEXT("The stick's newest position is held from the merged batch on"), Shown.PitchDegrees, 90.0 * Time.Seconds(MergedBatchMilliseconds, 50), 1.0e-4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputGameFlushTest, "Input.RenderAsyncPlayerInput.GameThreadFlushStandsAtTheGameCut", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputGameFlushTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLook Look;
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	Look.Bind(Player);
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);
	Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
	if (!TestNotNull(TEXT("The player has a render mirror"), LanePlayer))
	{
		return false;
	}

	// A game tick: it drained its input at 20 ms. The stick is deflected at 30 ms, which the game has not drained.
	// Then the game flushes its player input (the flush is stamped with the time of the call, well after 30 ms), and
	// the tick publishes with its drain as the cut.
	//
	// The game applies the deflection at its next drain, after its flush: there the stick is held. Ordered by its
	// stamp the flush would come after the deflection and let the mirror's stick go.
	SendStick(EKeys::Gamepad_RightY, 1.0f, FirstTestUserId, Time.At(30));
	Player.Controller->PlayerInput->FlushPressedKeys();
	Test.Publish(Time.At(20));

	// Read well after the flush's stamp, so that a stick let go at the flush would show.
	constexpr int32 ReadMilliseconds = 4000;
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(ReadMilliseconds));
	Test.Lane->RunFrame();

	TestEqual(TEXT("The flush reached the mirror, once per consumer"), LanePlayer->GetNumFlushesForTests(), 2);
	TestEqual(TEXT("The stick is held past the flush, as it is in the game"), Look.Shown().PitchDegrees, 90.0 * Time.Seconds(30, ReadMilliseconds), 1.0e-3);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputNothingBoundTest, "Input.RenderAsyncPlayerInput.NothingBoundMeansNoListenerAndNoFrames", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputNothingBoundTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	/** Counts what the lane asks of its driver. */
	class FCountingDriver final : public IRenderAsyncPlayerInputDriver
	{
	public:
		virtual void Start(URenderAsyncPlayerInputLane& Lane) override
		{
			++NumStarts;
		}

		virtual void Stop() override
		{
			++NumStops;
		}

		virtual void OnPublished(URenderAsyncPlayerInputLane& Lane) override
		{
			++NumPublishes;
		}

		int32 NumStarts = 0;
		int32 NumStops = 0;
		int32 NumPublishes = 0;
	};

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	// Enabled, and with the input thread: everything the lane needs to go live except a predicted binding.
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;
	const TSharedRef<FCountingDriver> Driver = MakeShared<FCountingDriver>();
	Test.Lane->SetDriver(Driver);

	// A player that uses Enhanced Input the usual way: a mapped action with a default binding.
	UInputAction* Mouse = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	Player.ApplyContext();
	FTestLookState DefaultState;
	Player.Input->BindActionInstanceLambda(Mouse, ETriggerEvent::Triggered,
		[&DefaultState](const FInputActionInstance& Instance)
		{
			ApplyMouseLook(FPredictedInputParams{ Instance.GetValue(), Instance.GetTriggerEvent(), 0.0f, true }, DefaultState);
		});

	const auto TestIdle = [this, &Test, &Player, &Driver](const TCHAR* When)
	{
		TestFalse(*FString::Printf(TEXT("%s: the lane has nothing to tick for"), When), Test.Lane->HasBindings());
		TestNull(*FString::Printf(TEXT("%s: no listener, so no mirror and no pump consumer"), When), Test.Lane->GetListenerForTests());
		TestNull(*FString::Printf(TEXT("%s: no player"), When), Test.Lane->FindPlayerForTests(Player.Subsystem));
		TestFalse(*FString::Printf(TEXT("%s: the lane is not live"), When), Test.Lane->IsLive());
	};

	// Game ticks with input arriving, and a frame someone runs anyway.
	UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Player.Controller->PlayerInput);
	for (int32 TickIndex = 0; TickIndex < 3; ++TickIndex)
	{
		SendMouseX(5, Time.At(10 * (TickIndex + 1)));
		PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 4.0f, 1.0f / 30.0f, 1, 0));
		Player.EvaluateGameInput();
		Test.Publish(Time.At(10 * (TickIndex + 1)));
		Test.Lane->RunFrame();
	}
	TestIdle(TEXT("Nothing bound"));
	TestEqual(TEXT("Nothing bound: the driver was never started"), Driver->NumStarts, 0);
	TestEqual(TEXT("Nothing bound: the driver was never told of a publish"), Driver->NumPublishes, 0);
	TestEqual(TEXT("The default binding works as it always does"), DefaultState.YawDegrees, 3.0 * 4.0 * Player.MouseScale(), 1.0e-5);

	// The first predicted binding is what brings the lane up.
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	TPredictedInputStateHandle<FTestLookState> PredictedState = Player.Input->CreatePredictedState<FTestLookState>();
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
	BindTestAction(Player.Input, Mouse, ETriggerEvent::Triggered, EPredictedInputKind::Delta, PredictedState, &ApplyMouseLook);
	Player.EvaluateGameInput();
	Test.Publish(Time.At(40));
	TestTrue(TEXT("One binding: the lane has something to tick for"), Test.Lane->HasBindings());
	TestNotNull(TEXT("One binding: the listener exists"), Test.Lane->GetListenerForTests());
	TestTrue(TEXT("One binding: the lane is live"), Test.Lane->IsLive());
	TestEqual(TEXT("One binding: the driver was started once"), Driver->NumStarts, 1);
	TestEqual(TEXT("One binding: the driver was told of the publish"), Driver->NumPublishes, 1);

	// The last predicted binding going takes it all down again, at the lane's next tick.
	Player.Input->ClearPredictedBindings();
	const int32 NumStopsBefore = Driver->NumStops;
	TestFalse(TEXT("Binding removed: the lane has no bindings"), Test.Lane->HasBindings());
	TestTrue(TEXT("Binding removed: the lane still needs the tick that shuts the listener down"), Test.Lane->NeedsTick());
	Test.Publish(Time.At(50));
	TestIdle(TEXT("Binding removed"));
	TestFalse(TEXT("Binding removed: the lane needs no more ticks"), Test.Lane->NeedsTick());
	TestEqual(TEXT("Binding removed: the driver was stopped"), Driver->NumStops, NumStopsBefore + 1);
	TestEqual(TEXT("Binding removed: the driver was not told of another publish"), Driver->NumPublishes, 1);
	FTestLookState Unused;
	TestFalse(TEXT("Binding removed: the handle has no presented state"), PredictedState.ReadPresented(Unused));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputObjectAccessTest, "Input.RenderAsyncPlayerInput.PresentedHandlerGetsNoObjectFromItsAction", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputObjectAccessTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;

	// An action with a trigger of its own, so that the mirror's instance has an object a careless copy would carry over.
	UInputAction* Mouse = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	UInputTriggerDown* Down = NewObject<UInputTriggerDown>(Mouse);
	// Below what one mouse count is worth after the axis sensitivity.
	Down->ActuationThreshold = 0.01f;
	Mouse->Triggers.Add(Down);
	Player.ApplyContext();
PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	TPredictedInputStateHandle<FTestObjectAccessState> State = Player.Input->CreatePredictedState<FTestObjectAccessState>();
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
	BindTestAction(Player.Input, Mouse, ETriggerEvent::Triggered, EPredictedInputKind::Delta, State, &RecordObjectAccess);
	Player.EvaluateGameInput();
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);

	// The game thread: receives UObject-free FPredictedInputParams with bIsDelta = true for mouse.
	UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Player.Controller->PlayerInput);
	PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 4.0f, 1.0f / 30.0f, 1, 0));
	Player.EvaluateGameInput();
	TestEqual(TEXT("Game thread: the handler ran once"), State.Game().NumCalls, 1);
	TestEqual(TEXT("Game thread: mouse input reported bIsDelta = true"), State.Game().NumDeltaCalls, 1);

	// The render side: the exact same stateless handler runs on a copy, with no UObjects reachable.
	State.Game() = FTestObjectAccessState();
	SendMouseX(5, Time.At(10));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	FTestObjectAccessState Shown;
	if (!TestTrue(TEXT("The lane presents the state"), State.ReadPresented(Shown)))
	{
		return false;
	}
	TestEqual(TEXT("Render lane: the handler ran once"), Shown.NumCalls, 1);
	TestEqual(TEXT("Render lane: mouse input reported bIsDelta = true"), Shown.NumDeltaCalls, 1);
	TestEqual(TEXT("The game's own state was not touched by the frame"), State.Game().NumCalls, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputAllowedClassesTest, "Input.RenderAsyncPlayerInput.ActionWithOtherTriggerOrModifierIsNotEvaluated", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputAllowedClassesTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;

	// The list itself: exact classes of Enhanced Input, nothing else.
	{
		UInputTriggerDown* Down = NewObject<UInputTriggerDown>(Player.Controller);
		UInputTriggerHold* Hold = NewObject<UInputTriggerHold>(Player.Controller);
		UInputModifierNegate* Negate = NewObject<UInputModifierNegate>(Player.Controller);
		UInputModifierFOVScaling* FOVScaling = NewObject<UInputModifierFOVScaling>(Player.Controller);
		UInputModifierResponseCurveUser* UserCurve = NewObject<UInputModifierResponseCurveUser>(Player.Controller);
		const auto NotEvaluated = [](UInputTrigger* Trigger, UInputModifier* Modifier)
		{
			const TArray<TObjectPtr<UInputTrigger>> Triggers = { Trigger };
			const TArray<TObjectPtr<UInputModifier>> Modifiers = { Modifier };
			return URenderAsyncPlayerInputMirror::FindClassNotEvaluatedOffGameThread(Triggers, Modifiers);
		};
		TestNull(TEXT("Down and Negate are evaluated"), NotEvaluated(Down, Negate));
		TestNull(TEXT("Null entries are skipped"), NotEvaluated(nullptr, nullptr));
		TestTrue(TEXT("A timed trigger is not evaluated"), NotEvaluated(Hold, Negate) == UInputTriggerHold::StaticClass());
		TestTrue(TEXT("FOV scaling is not evaluated"), NotEvaluated(Down, FOVScaling) == UInputModifierFOVScaling::StaticClass());
		TestTrue(TEXT("A user response curve is not evaluated"), NotEvaluated(nullptr, UserCurve) == UInputModifierResponseCurveUser::StaticClass());
	}

	// Two actions on the mouse. One has a trigger from the list. The other has a hold trigger that fires at once,
	// so it would call its handler in the frame below if the mirror evaluated it.
	UInputAction* Allowed = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	UInputTriggerDown* Down = NewObject<UInputTriggerDown>(Allowed);
	Down->ActuationThreshold = 0.01f;
	Allowed->Triggers.Add(Down);
	UInputAction* NotAllowed = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	UInputTriggerHold* Hold = NewObject<UInputTriggerHold>(NotAllowed);
	Hold->ActuationThreshold = 0.01f;
	Hold->HoldTimeThreshold = 0.0f;
	NotAllowed->Triggers.Add(Hold);
	Player.ApplyContext();

	// Logged once, however often the mappings are mirrored.
	AddExpectedMessagePlain(TEXT("is not predicted"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	TPredictedInputStateHandle<FTestLookState> AllowedState = Player.Input->CreatePredictedState<FTestLookState>();
	TPredictedInputStateHandle<FTestObjectAccessState> NotAllowedState = Player.Input->CreatePredictedState<FTestObjectAccessState>();
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
	BindTestAction(Player.Input, Allowed, ETriggerEvent::Triggered, EPredictedInputKind::Delta, AllowedState, &ApplyMouseLook);
	BindTestAction(Player.Input, NotAllowed, ETriggerEvent::Triggered, EPredictedInputKind::Delta, NotAllowedState, &RecordObjectAccess);
	Player.EvaluateGameInput();
	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Test.Publish(0);
	Player.RebuildMappings();
	Test.Publish(0);

	const URenderAsyncPlayerInputMirror* Mirror = nullptr;
	for (TObjectIterator<URenderAsyncPlayerInputMirror> It; It; ++It)
	{
		if (It->GetTypedOuter<URenderAsyncPlayerInputLane>() == Test.Lane.Get())
		{
			Mirror = *It;
		}
	}
	if (!TestNotNull(TEXT("The lane has a mirror"), Mirror))
	{
		return false;
	}
	int32 NumAllowedMappings = 0;
	int32 NumNotAllowedMappings = 0;
	for (const FEnhancedActionKeyMapping& Mapping : Mirror->GetEnhancedActionMappingsView())
	{
		NumAllowedMappings += Mapping.Action == Allowed ? 1 : 0;
		NumNotAllowedMappings += Mapping.Action == NotAllowed ? 1 : 0;
	}
	TestEqual(TEXT("The mirror keeps the mapping of the action it may evaluate"), NumAllowedMappings, 1);
	TestEqual(TEXT("The mirror has no mapping of the other action"), NumNotAllowedMappings, 0);

	// The game thread runs both, as it runs any binding.
	UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Player.Controller->PlayerInput);
	PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::MouseX, 4.0f, 1.0f / 30.0f, 1, 0));
	Player.EvaluateGameInput();
	TestEqual(TEXT("Game thread: the first action's handler ran"), AllowedState.Game().YawDegrees, 4.0 * Player.MouseScale(), 1.0e-5);
	TestEqual(TEXT("Game thread: the other action's handler ran"), NotAllowedState.Game().NumCalls, 1);

	// The render side runs only the first.
	NotAllowedState.Game() = FTestObjectAccessState();
	SendMouseX(5, Time.At(10));
	Test.Publish(Time.At(0));
	Test.Lane->RunFrame();
	FTestLookState ShownAllowed;
	if (!TestTrue(TEXT("The lane presents the first action's state"), AllowedState.ReadPresented(ShownAllowed)))
	{
		return false;
	}
	TestEqual(TEXT("Render lane: the first action moved the view"), ShownAllowed.YawDegrees, AllowedState.Game().YawDegrees + 5.0 * Player.MouseScale(), 1.0e-5);
	FTestObjectAccessState ShownNotAllowed;
	if (NotAllowedState.ReadPresented(ShownNotAllowed))
	{
		TestEqual(TEXT("Render lane: the other action's handler did not run, the view has the game's state"), ShownNotAllowed.NumCalls, 0);
	}

	// A continuous injection is not mirrored either.
	UEnhancedInputAsyncListener* Listener = Test.Lane->GetListenerForTests();
	Listener->StartContinuousInputInjectionForAction(Allowed, FInputActionValue(1.0f), Player.Subsystem);
	Test.Publish(Time.At(0));
	TestEqual(TEXT("The mirror holds no injection"), Mirror->GetNumContinuousInjectionsForTests(), 0);
	Listener->StopContinuousInputInjectionForAction(Allowed, Player.Subsystem);
	return true;
}

namespace UE::RenderAsyncPlayerInput::Tests
{
	struct FTestFireEligibility
	{
		bool bCanFire = true;
		int32 Ammo = 10;
	};

	static std::atomic<int32> GPredictedMuzzleFlashCount { 0 };
	static std::atomic<int32> GPredictedMuzzleFlashRTCount { 0 };
	static std::atomic<int32> GPredictedMuzzleFlashGTCount { 0 };
	static std::atomic<uint64> GLastPredictedEventCycles { 0 };
	static std::atomic<uint64> GLastPredictedEventSequence { 0 };
	static std::atomic<int32> GCompletedEdgeCount { 0 };
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderAsyncPlayerInputUnifiedAndEventTest, "Input.RenderAsyncPlayerInput.PredictedEventsLinkedLifetimesAndEdges", RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputUnifiedAndEventTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

	FTestWorld TestWorld;
	UWorld* World = TestWorld.World;
	FTestPlayer Player(*World, FirstTestUserId);
	FTestLane Test(*World);
	const FTimeline& Time = Test.Time;

	UInputAction* MouseLook = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
	UInputAction* StickLook = Player.MapAction(EKeys::Gamepad_RightX, EInputActionValueType::Axis1D);
	UInputAction* Fire = Player.MapAction(EKeys::Gamepad_FaceButton_Right, EInputActionValueType::Boolean);
	Player.ApplyContext();

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	TPredictedInputStateHandle<FTestLookState> LookState = Player.Input->CreatePredictedState<FTestLookState>();
	TPredictedInputStateReader<FTestLookState> LookReader = LookState.CreateReader();
	LookState.Game().YawDegrees = 10.0;

	// 1 - Explicit Delta / Rate bindings + deferred LocalPlayer resolution on tick.
	Player.Controller->Player = nullptr;
	FEnhancedInputActionEventBinding& MouseBinding = Player.Input->BindPredictedAction(MouseLook, ETriggerEvent::Triggered, EPredictedInputKind::Delta, LookState, &ApplyMouseLook);
	Player.Input->BindPredictedAction(StickLook, ETriggerEvent::Triggered, EPredictedInputKind::Rate, LookState, &ApplyStickLook);
	Player.Controller->Player = Player.LocalPlayer;

	// M1 regression: Completed edge on MouseLook while StickLook is held in the same batch must NOT be swallowed by the hold pass.
	GCompletedEdgeCount.store(0);
	Player.Input->BindPredictedAction(MouseLook, ETriggerEvent::Completed, EPredictedInputKind::Delta, LookState,
		[](const FPredictedInputParams& Input, FTestLookState& State)
		{
			GCompletedEdgeCount.fetch_add(1, std::memory_order_relaxed);
		});

	// 2 - One-shot predicted event (muzzle flash): strictly GT -> RT, independent of CutCycles, with EventCycles + EventSequence.
	GPredictedMuzzleFlashCount.store(0);
	GPredictedMuzzleFlashRTCount.store(0);
	GPredictedMuzzleFlashGTCount.store(0);
	GLastPredictedEventCycles.store(0);
	GLastPredictedEventSequence.store(0);
	Player.Input->BindActionInstanceLambda(Fire, ETriggerEvent::Started,
		[](const FInputActionInstance&)
		{
			GPredictedMuzzleFlashGTCount.fetch_add(1, std::memory_order_relaxed);
		});
	TPredictedInputStateHandle<FTestFireEligibility> FireEligibility = Player.Input->CreatePredictedState<FTestFireEligibility>();
	const uint64 FireEventHandle = Player.Input->BindPredictedEvent(Fire, ETriggerEvent::Started, FireEligibility,
		[](const FPredictedInputParams& Input, const FTestFireEligibility& Eligibility)
		{
			if (Eligibility.bCanFire && Eligibility.Ammo > 0)
			{
				GPredictedMuzzleFlashCount.fetch_add(1, std::memory_order_relaxed);
				GLastPredictedEventCycles.store(Input.EventCycles, std::memory_order_relaxed);
				GLastPredictedEventSequence.store(Input.EventSequence, std::memory_order_relaxed);
				if (Input.bIsPredicted)
				{
					GPredictedMuzzleFlashRTCount.fetch_add(1, std::memory_order_relaxed);
				}
			}
		});
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS

	Test.Lane->SetDriver(MakeShared<FManualDriver>());
	Player.EvaluateGameInput();
	Test.Publish(Time.At(10));
	TestTrue(TEXT("Deferred LocalPlayer resolved: the lane is live"), Test.Lane->IsLive());

	// H1 regression: Fire press at t=5ms is BEFORE PublishedCut=10ms, yet must STILL dispatch once on RT with exact identity!
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(5));
	SendStick(EKeys::Gamepad_RightX, 1.0f, FirstTestUserId, Time.At(15));
	SendMouseX(5, Time.At(15));

	Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
	if (!TestNotNull(TEXT("Lane player exists"), LanePlayer))
	{
		return false;
	}
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(20));
	Test.Lane->RunFrame();
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(25));
	Test.Lane->RunFrame();
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(30));
	Test.Lane->RunFrame();

	FTestLookState Shown;
	if (!TestTrue(TEXT("Independent reader reads presented look"), LookReader.ReadPresented(Shown)))
	{
		return false;
	}
	TestEqual(TEXT("Mouse delta applied"), Shown.YawDegrees, 10.0 + 5.0 * Player.MouseScale(), 1.0e-3);
	TestEqual(TEXT("Stick rate integrated over 15ms"), Shown.PitchDegrees, 0.015 * 90.0, 1.0e-3);
	TestTrue(TEXT("M1 regression: Completed edge on MouseLook was not swallowed by hold pass"), GCompletedEdgeCount.load() >= 1);

	// H1 + R7 regression: Fire press before the cut fired ONCE across 3 subframes with EventCycles and EventSequence populated.
	TestEqual(TEXT("H1 regression: pre-cut Fire press fired exactly once across 3 subframes"), GPredictedMuzzleFlashCount.load(), 1);
	TestEqual(TEXT("Fire RT count is 1"), GPredictedMuzzleFlashRTCount.load(), 1);
	TestEqual(TEXT("R7 regression: EventCycles matches capture time"), GLastPredictedEventCycles.load(), Time.At(5));
	TestTrue(TEXT("R7 regression: EventSequence is nonzero"), GLastPredictedEventSequence.load() > 0);

	// H4 / R5 regression: RemoveBindingByHandle on the GT binding automatically prunes the RT half on next tick.
	const uint32 MouseHandle = MouseBinding.GetHandle();
	TestTrue(TEXT("RemoveBindingByHandle removes GT MouseLook binding"), Player.Input->RemoveBindingByHandle(MouseHandle));
	Test.Publish(Time.At(32));
	SendMouseX(10, Time.At(35));
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(40));
	Test.Lane->RunFrame();
	FTestLookState AfterRemove;
	if (TestTrue(TEXT("Lane still presents remaining StickLook binding"), LookReader.ReadPresented(AfterRemove)))
	{
		TestEqual(TEXT("H4 regression: removed MouseLook no longer moves presented yaw"), AfterRemove.YawDegrees, 10.0, 1.0e-5);
	}

	// H4 regression: RemovePredictedEvent removes the event binding cleanly.
	Player.Input->RemovePredictedEvent(FireEventHandle);
	SendButton(EKeys::Gamepad_FaceButton_Right, false, FirstTestUserId, Time.At(42));
	SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(45));
	Test.Publish(Time.At(44));
	LanePlayer->SetReadCyclesOverrideForTests(Time.At(50));
	Test.Lane->RunFrame();
	TestEqual(TEXT("H4 regression: removed Fire event no longer fires on RT"), GPredictedMuzzleFlashCount.load(), 1);

	// R4 regression: ClearPredictedBindings removes BOTH GT and RT halves (GT evaluation no longer mutates LookState).
	Player.Input->ClearPredictedBindings();
	TestFalse(TEXT("Cleared: the lane has no bindings"), Test.Lane->HasBindings());
	UEnhancedPlayerInput* PlayerInput = CastChecked<UEnhancedPlayerInput>(Player.Controller->PlayerInput);
	PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0), EKeys::Gamepad_RightX, 1.0f, 1.0f / 30.0f, 1, 0));
	Player.EvaluateGameInput();
	TestEqual(TEXT("R4 regression: GT StickLook was also removed by ClearPredictedBindings"), LookState.Game().PitchDegrees, 0.0, 1.0e-5);

	// R9 regression: Release() invalidates independent reader cleanly with no crash.
	LookState.Release();
	TestFalse(TEXT("R9 regression: reader sees false after owner Release()"), LookReader.ReadPresented(Shown));
	Test.Publish(Time.At(60));
	TestNull(TEXT("Cleared: the listener is gone after the next tick"), Test.Lane->GetListenerForTests());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FRenderAsyncPlayerInputOwnershipStackAndLateEventCyclesTest,
	"Input.RenderAsyncPlayerInput.OwnershipStackAndLateEventCycles",
	RenderAsyncPlayerInputTestFlags)

bool FRenderAsyncPlayerInputOwnershipStackAndLateEventCyclesTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput;
	using namespace UE::RenderAsyncPlayerInput::Tests;

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
	// 1 - Late-arriving event preserves unclamped hardware CaptureCycles in EventCycles.
	{
		GPredictedMuzzleFlashCount.store(0);
		GLastPredictedEventCycles.store(0);
		GLastPredictedEventSequence.store(0);

		FTestWorld TestWorld;
		UWorld* World = TestWorld.World;
		FTestPlayer Player(*World, FirstTestUserId);
		FTestLane Test(*World);
		const FTimeline& Time = Test.Time;
		UInputAction* FireAction = Player.MapAction(EKeys::Gamepad_FaceButton_Right, EInputActionValueType::Boolean);
		UInputAction* StickAction = Player.MapAction(EKeys::Gamepad_RightX, EInputActionValueType::Axis1D);
		Player.ApplyContext();

		TPredictedInputStateHandle<FTestFireEligibility> FireEligibility = Player.Input->CreatePredictedState<FTestFireEligibility>();
		FireEligibility.Game().bCanFire = true;
		FireEligibility.Game().Ammo = 5;
		TPredictedInputStateHandle<FTestLookState> LookState = Player.Input->CreatePredictedState<FTestLookState>();
		Player.Input->BindPredictedAction(StickAction, ETriggerEvent::Triggered, EPredictedInputKind::Rate, LookState, &ApplyStickLook);
		Player.Input->BindPredictedEvent(FireAction, ETriggerEvent::Started, FireEligibility,
			[](const FPredictedInputParams& Input, const FTestFireEligibility& Eligibility)
			{
				if (Eligibility.bCanFire && Eligibility.Ammo > 0)
				{
					GPredictedMuzzleFlashCount.fetch_add(1, std::memory_order_relaxed);
					GLastPredictedEventCycles.store(Input.EventCycles, std::memory_order_relaxed);
					GLastPredictedEventSequence.store(Input.EventSequence, std::memory_order_relaxed);
				}
			});

		static std::atomic<int32> TriggeredEdges { 0 };
		TriggeredEdges.store(0);
		Player.Input->BindPredictedEvent(FireAction, ETriggerEvent::Triggered, FireEligibility,
			[](const FPredictedInputParams&, const FTestFireEligibility&)
			{
				TriggeredEdges.fetch_add(1, std::memory_order_relaxed);
			});
		Test.Lane->SetDriver(MakeShared<FManualDriver>());
		Player.EvaluateGameInput();
		Test.Publish(Time.At(10));
		Private::FRenderAsyncLocalPlayerInput* LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
		if (!TestNotNull(TEXT("Lane player registered"), LanePlayer))
		{
			return false;
		}

		// Advance LastEvaluationCycles to t=20 first.
		SendStick(EKeys::Gamepad_RightX, 0.5f, FirstTestUserId, Time.At(20));
		LanePlayer->SetReadCyclesOverrideForTests(Time.At(20));
		Test.Lane->RunFrame();

		// Now inject a late Fire press whose hardware capture time is t=15 (< LastEvaluationCycles=20).
		SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(15));
		LanePlayer->SetReadCyclesOverrideForTests(Time.At(25));
		Test.Lane->RunFrame();

		TestEqual(TEXT("Late Fire press fired once"), GPredictedMuzzleFlashCount.load(), 1);
		TestEqual(TEXT("R7 regression: late EventCycles carries unclamped hardware capture time t=15"), GLastPredictedEventCycles.load(), Time.At(15));

		// Equal timestamps and an axis backlog must not merge distinct digital edges.
		for (int32 Index = 0; Index < 2; ++Index)
		{
			SendButton(EKeys::Gamepad_FaceButton_Right, false, FirstTestUserId, Time.At(26));
			SendButton(EKeys::Gamepad_FaceButton_Right, true, FirstTestUserId, Time.At(26));
		}
		for (int32 Index = 1; Index <= 12; ++Index)
		{
			SendStick(EKeys::Gamepad_RightX, 0.5f, FirstTestUserId, Time.At(26) + Index);
		}
		LanePlayer->SetReadCyclesOverrideForTests(Time.At(29));
		Test.Lane->RunFrame();
		Test.Lane->RunFrame();
		TestEqual(TEXT("Sustained Triggered delivers only rising edges"), TriggeredEdges.load(), 3);
		TestEqual(TEXT("Two more edges, each dispatched once"), GPredictedMuzzleFlashCount.load(), 3);
		TestEqual(TEXT("Backlog preserves button arrival time"), GLastPredictedEventCycles.load(), Time.At(26));

		// 2 - Popped input component stops predicting on the render lane.
		URenderAsyncEnhancedInputComponent* PushedInput = NewObject<URenderAsyncEnhancedInputComponent>(Player.Controller);
		Player.Controller->PushInputComponent(PushedInput);
		TPredictedInputStateHandle<FTestLookState> PushedState = PushedInput->CreatePredictedState<FTestLookState>();
		PushedState.Game().YawDegrees = 5.0;
		UInputAction* MouseAction = Player.MapAction(EKeys::MouseX, EInputActionValueType::Axis1D);
		Player.ApplyContext();
		PushedInput->BindPredictedAction(MouseAction, ETriggerEvent::Triggered, EPredictedInputKind::Delta, PushedState, &ApplyMouseLook);
		const TArray<UInputComponent*> PushedStack = { Player.Input, PushedInput };
		Player.Controller->PlayerInput->ProcessInputStack(PushedStack, 1.0f / 30.0f, false);

		Test.Publish(Time.At(30));
		SendMouseX(4, Time.At(35));
		LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
		if (!TestNotNull(TEXT("Lane player active with pushed component"), LanePlayer))
		{
			return false;
		}
		LanePlayer->SetReadCyclesOverrideForTests(Time.At(40));
		Test.Lane->RunFrame();
		FTestLookState PushedShown;
		if (TestTrue(TEXT("Pushed component presents while on stack"), PushedState.ReadPresented(PushedShown)))
		{
			TestEqual(TEXT("Pushed component predicts mouse delta"), PushedShown.YawDegrees, 5.0 + 4.0 * Player.MouseScale(), 1.0e-3);
		}

		// Rebuilding for an unrelated binding before the cut must retain the mouse impulse.
		const uint64 Extra = PushedInput->BindPredictedEvent(FireAction, ETriggerEvent::Completed, FireEligibility,
			[](const FPredictedInputParams&, const FTestFireEligibility&) {});
		Player.Controller->PlayerInput->ProcessInputStack(PushedStack, 1.0f / 30.0f, false);
		Test.Publish(Time.At(31));
		Test.Lane->RunFrame();
		TestTrue(TEXT("Rebuilt player can still present"), PushedState.ReadPresented(PushedShown));
		TestEqual(TEXT("Rebuild retains pending delta"), PushedShown.YawDegrees, 5.0 + 4.0 * Player.MouseScale(), 1.0e-3);
		PushedInput->RemovePredictedEvent(Extra);

		PushedInput->bBlockInput = true;
		Player.Controller->PlayerInput->ProcessInputStack(PushedStack, 1.0f / 30.0f, false);
		Test.Publish(Time.At(41));
		Test.Lane->RunFrame();
		FTestLookState BlockedLook;
		TestTrue(TEXT("The blocker itself remains eligible"), PushedState.ReadPresented(PushedShown));
		TestFalse(TEXT("A higher blocker suppresses main component presentation"), LookState.ReadPresented(BlockedLook));
		Player.Controller->PopInputComponent(PushedInput);
		Player.EvaluateGameInput();
		Test.Publish(Time.At(45));
		SendMouseX(8, Time.At(50));
		LanePlayer = Test.Lane->FindPlayerForTests(Player.Subsystem);
		if (TestNotNull(TEXT("Lane player still active for main component"), LanePlayer))
		{
			LanePlayer->SetReadCyclesOverrideForTests(Time.At(55));
			Test.Lane->RunFrame();
		}
		TestFalse(TEXT("R6 regression: popped component no longer presents"), PushedState.ReadPresented(PushedShown));

		PushedInput->ClearPredictedBindings();
		UEnhancedInputComponent* BaseInput = Player.Input;
		BaseInput->ClearActionBindings();
		TestFalse(TEXT("Bulk clear removes event and state registrations"), Test.Lane->HasBindings());
	}

	// 3 - Two initially detached controllers sharing one state handle: second player is deterministically rejected on attach.
	{
		FTestWorld TestWorld;
		UWorld* World = TestWorld.World;
		FTestPlayer First(*World, FirstTestUserId);
		FTestPlayer Second(*World, SecondTestUserId);
		FTestLane Test(*World);
		const FTimeline& Time = Test.Time;
		UInputAction* FirstStick = First.MapAction(EKeys::Gamepad_RightX, EInputActionValueType::Axis1D);
		UInputAction* SecondStick = Second.MapAction(EKeys::Gamepad_RightX, EInputActionValueType::Axis1D);
		First.ApplyContext();
		Second.ApplyContext();

		// Temporarily detach both controllers from their LocalPlayers before binding the shared handle.
		First.Controller->Player = nullptr;
		Second.Controller->Player = nullptr;

		TPredictedInputStateHandle<FTestLookState> SharedState = First.Input->CreatePredictedState<FTestLookState>();
		SharedState.Game().PitchDegrees = 1.0;
		First.Input->BindPredictedAction(FirstStick, ETriggerEvent::Triggered, EPredictedInputKind::Rate, SharedState, &ApplyStickLook);
		Second.Input->BindPredictedAction(SecondStick, ETriggerEvent::Triggered, EPredictedInputKind::Rate, SharedState, &ApplyStickLook);

		// Reattach both controllers; FindWantedPlayers must accept First and deterministically reject Second.
		First.Controller->Player = First.LocalPlayer;
		Second.Controller->Player = Second.LocalPlayer;

		Test.Lane->SetDriver(MakeShared<FManualDriver>());
		First.EvaluateGameInput();
		Second.EvaluateGameInput();
		Test.Publish(Time.At(10));
		TestNotNull(TEXT("First player owns the shared handle"), Test.Lane->FindPlayerForTests(First.Subsystem));
		TestNull(TEXT("Second player is deterministically rejected when sharing a handle"), Test.Lane->FindPlayerForTests(Second.Subsystem));

		const auto EvaluateStick = [](FTestPlayer& Target)
		{
			Target.Controller->PlayerInput->InputKey(FInputKeyEventArgs(nullptr, FInputDeviceId::CreateFromInternalId(0),
				EKeys::Gamepad_RightX, 1.0f, 1.0f / 30.0f, 1, 0));
			Target.EvaluateGameInput();
		};
		EvaluateStick(Second);
		TestEqual(TEXT("Rejected player cannot mutate authoritative state"), SharedState.Game().PitchDegrees, 1.0);
		EvaluateStick(First);
		TestEqual(TEXT("Owner integrates the actual evaluation interval"), SharedState.Game().PitchDegrees, 4.0, 1.e-4);
		EvaluateStick(First);
		TestEqual(TEXT("A second evaluation in the same frame has its own interval"), SharedState.Game().PitchDegrees, 7.0, 1.e-4);

		First.Input->ClearPredictedBindings();
		Second.Input->ClearPredictedBindings();
	}
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
