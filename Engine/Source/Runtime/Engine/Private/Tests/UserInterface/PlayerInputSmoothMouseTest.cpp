// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#include "Components/InputComponent.h"
#include "Engine/World.h"
#include "GameFramework/InputSettings.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInput.h"
#include "InputCoreTypes.h"
#include "Misc/App.h"
#include "Tests/AutomationCommon.h"

#if WITH_DEV_AUTOMATION_TESTS

// Regression tests for UE-416949 / UE-306317:
// FKeyState::SampleCountAccumulator is a uint8, whereas FInputKeyParams::NumSamples (and FSceneViewport's
// NumMouseSamplesX/Y) is an int32. Receiving 256 (or a multiple of 256) mouse samples in a single frame
// wrapped SampleCountAccumulator back to 0 while RawValueAccumulator remained non-zero, causing
// UPlayerInput::SmoothMouse to fire ensureMsgf(SampleCount > 0) and EvaluateKeyMapState to synthesize a
// spurious IE_Released event.

namespace UE::PlayerInputSmoothMouseTest::Private
{
	constexpr float TestDeltaTime = 1.0f / 60.0f;

	/**
	 * Enables mouse smoothing and pins FApp's delta time for the lifetime of the fixture, then spawns a player
	 * controller with a player input and a one-component input stack in a test world.
	 */
	class FSmoothMouseTestFixture
	{
	public:
		FSmoothMouseTestFixture()
			: InputSettings(GetMutableDefault<UInputSettings>())
			, bPrevMouseSmoothing(InputSettings->bEnableMouseSmoothing)
			, bPrevFOVScaling(InputSettings->bEnableFOVScaling)
			, PrevDeltaTime(FApp::GetDeltaTime())
		{
			InputSettings->bEnableMouseSmoothing = true;
			InputSettings->bEnableFOVScaling = false;
			FApp::SetDeltaTime(TestDeltaTime);
		}

		~FSmoothMouseTestFixture()
		{
			InputSettings->bEnableMouseSmoothing = bPrevMouseSmoothing;
			InputSettings->bEnableFOVScaling = bPrevFOVScaling;
			FApp::SetDeltaTime(PrevDeltaTime);
		}

		/** Creates the world and player input. Returns false (and reports why) on failure. */
		bool Init(FAutomationTestBase& Test)
		{
			if (!WorldWrapper.CreateTestWorld(EWorldType::Game) || !WorldWrapper.BeginPlayInTestWorld())
			{
				WorldWrapper.ForwardErrorMessages(&Test);
				return false;
			}

			APlayerController* PlayerController = WorldWrapper.GetTestWorld()->SpawnActor<APlayerController>();
			if (!Test.TestNotNull(TEXT("PlayerController"), PlayerController))
			{
				return false;
			}

			PlayerInput = NewObject<UPlayerInput>(PlayerController);
			InputStack.Add(NewObject<UInputComponent>(PlayerController));
			return true;
		}

		void InputMouseX(const float Delta, const int32 NumSamples, const float DeltaTime = TestDeltaTime)
		{
			PlayerInput->InputKey(FInputKeyEventArgs(
				/*Viewport=*/nullptr,
				INPUTDEVICEID_NONE,
				EKeys::MouseX,
				Delta,
				DeltaTime,
				NumSamples,
				/*Timestamp=*/0u));
		}

		void ProcessFrame(const float DeltaTime = TestDeltaTime)
		{
			FApp::SetDeltaTime(DeltaTime);
			PlayerInput->ProcessInputStack(InputStack, DeltaTime, /*bGamePaused=*/false);
		}

		/** Frame with mouse movement, so SmoothedMouse[0] is non-zero going into the next frame. */
		void PrimeSmoothing()
		{
			InputMouseX(/*Delta=*/10.0f, /*NumSamples=*/4);
			ProcessFrame();
		}

		const FKeyState* GetMouseXState() const
		{
			return PlayerInput->GetKeyState(EKeys::MouseX);
		}

		UPlayerInput* PlayerInput = nullptr;

	private:
		UInputSettings* InputSettings;
		bool bPrevMouseSmoothing;
		bool bPrevFOVScaling;
		double PrevDeltaTime;
		FTestWorldWrapper WorldWrapper;
		TArray<UInputComponent*> InputStack;
	};

	/** Checks that a saturated frame was processed as movement: finite value, no synthesized release. */
	void TestSaturatedFrameProcessed(FAutomationTestBase& Test, FSmoothMouseTestFixture& Fixture)
	{
		Fixture.ProcessFrame();

		const FKeyState* const KeyState = Fixture.GetMouseXState();
		if (Test.TestNotNull(TEXT("MouseX KeyState after processing"), KeyState))
		{
			Test.TestTrue(TEXT("Smoothed MouseX value is finite"), FMath::IsFinite(Fixture.PlayerInput->GetKeyValue(EKeys::MouseX)));
			Test.TestEqual(TEXT("No spurious IE_Released synthesized when the sample count saturates"), KeyState->EventCounts[IE_Released].Num(), 0);
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayerInputSmoothMouseSampleCountOverflowSingleCallTest,
	"System.Engine.Input.SmoothMouse.SampleCountOverflowSingleCall",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FPlayerInputSmoothMouseSampleCountOverflowSingleCallTest::RunTest(const FString& Parameters)
{
	using namespace UE::PlayerInputSmoothMouseTest::Private;

	FSmoothMouseTestFixture Fixture;
	if (!Fixture.Init(*this))
	{
		return false;
	}

	Fixture.PrimeSmoothing();

	// 256 samples in one InputKey call: this used to wrap the uint8 sample count to 0.
	Fixture.InputMouseX(/*Delta=*/256.0f, /*NumSamples=*/256);

	const FKeyState* const KeyState = Fixture.GetMouseXState();
	if (!TestNotNull(TEXT("MouseX KeyState"), KeyState))
	{
		return false;
	}
	TestEqual(TEXT("Sample count preserves exact count >= 256 instead of wrapping to 0"), KeyState->GetSampleCount(), 256);

	TestSaturatedFrameProcessed(*this, Fixture);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayerInputSmoothMouseSampleCountOverflowAccumulatedCallsTest,
	"System.Engine.Input.SmoothMouse.SampleCountOverflowAccumulatedCalls",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FPlayerInputSmoothMouseSampleCountOverflowAccumulatedCallsTest::RunTest(const FString& Parameters)
{
	using namespace UE::PlayerInputSmoothMouseTest::Private;

	FSmoothMouseTestFixture Fixture;
	if (!Fixture.Init(*this))
	{
		return false;
	}

	Fixture.PrimeSmoothing();

	// 256 separate 1-sample InputKey calls in the same frame.
	for (int32 Index = 0; Index < 256; ++Index)
	{
		Fixture.InputMouseX(/*Delta=*/1.0f, /*NumSamples=*/1);
	}

	const FKeyState* const KeyState = Fixture.GetMouseXState();
	if (!TestNotNull(TEXT("MouseX KeyState"), KeyState))
	{
		return false;
	}
	TestEqual(TEXT("Accumulated sample count preserves exact count >= 256"), KeyState->GetSampleCount(), 256);

	TestSaturatedFrameProcessed(*this, Fixture);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayerInputSmoothMouseZeroSampleFrameTest,
	"System.Engine.Input.SmoothMouse.ZeroSampleFrameAfterMovement",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FPlayerInputSmoothMouseZeroSampleFrameTest::RunTest(const FString& Parameters)
{
	using namespace UE::PlayerInputSmoothMouseTest::Private;

	FSmoothMouseTestFixture Fixture;
	if (!Fixture.Init(*this))
	{
		return false;
	}

	Fixture.PrimeSmoothing();

	const FKeyState* const MovedState = Fixture.GetMouseXState();
	if (!TestNotNull(TEXT("MouseX KeyState after movement"), MovedState))
	{
		return false;
	}
	TestEqual(TEXT("A frame with movement synthesizes no release"), MovedState->EventCounts[IE_Released].Num(), 0);

	// A frame with no mouse samples (the UpdateAxisWithoutSamples path) still means the mouse stopped:
	// saturating the sample count must not change that.
	Fixture.ProcessFrame();

	const FKeyState* const IdleState = Fixture.GetMouseXState();
	if (TestNotNull(TEXT("MouseX KeyState after idle frame"), IdleState))
	{
		TestEqual(TEXT("A frame with no samples synthesizes one release"), IdleState->EventCounts[IE_Released].Num(), 1);
		TestTrue(TEXT("Zero-sample frame produces a finite MouseX value"), FMath::IsFinite(Fixture.PlayerInput->GetKeyValue(EKeys::MouseX)));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayerInputSmoothMouseHighPollingRateFramerateTransitionTest,
	"System.Engine.Input.SmoothMouse.HighPollingRateFramerateTransition",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FPlayerInputSmoothMouseHighPollingRateFramerateTransitionTest::RunTest(const FString& Parameters)
{
	using namespace UE::PlayerInputSmoothMouseTest::Private;

	FSmoothMouseTestFixture Fixture;
	if (!Fixture.Init(*this))
	{
		return false;
	}

	// Simulate an 8000 Hz mouse at 20 FPS (400 samples per 50 ms frame), then switch to 30 FPS (267 samples per 33.33 ms frame).
	// Uncapped int32 sample counts keep MouseSamplingTime accurate at ~0.000125 s/sample so the 30 FPS frame is not scaled down.
	constexpr float Dt20Fps = 1.0f / 20.0f;
	for (int32 Frame = 0; Frame < 10; ++Frame)
	{
		Fixture.InputMouseX(/*Delta=*/400.0f, /*NumSamples=*/400, Dt20Fps);
		Fixture.ProcessFrame(Dt20Fps);
	}

	constexpr float Dt30Fps = 1.0f / 30.0f;
	Fixture.InputMouseX(/*Delta=*/267.0f, /*NumSamples=*/267, Dt30Fps);
	Fixture.ProcessFrame(Dt30Fps);

	FInputAxisProperties MouseXProps;
	const float Sensitivity = Fixture.PlayerInput->GetAxisProperties(EKeys::MouseX, MouseXProps) ? MouseXProps.Sensitivity : 1.0f;
	const float ExpectedValue = 267.0f * Sensitivity;
	const float ActualValue = Fixture.PlayerInput->GetKeyValue(EKeys::MouseX);
	TestTrue(TEXT("High-polling-rate 20->30 FPS transition does not suppress mouse movement"),
		FMath::IsNearlyEqual(ActualValue, ExpectedValue, ExpectedValue * 0.05f));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
