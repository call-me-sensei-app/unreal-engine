// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Framework/Application/AnalogCursor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"

namespace UE::Slate::Test::AnalogCursorInput
{
	constexpr EAutomationTestFlags TestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	/** Exposes the stick state and the cursor position step of the base cursor. */
	class FTestAnalogCursor : public FAnalogCursor
	{
	public:
		using FAnalogCursor::GetAnalogValues;
		using FAnalogCursor::CalculateTickedCursorPosition;
	};

	FAnalogInputEvent MakeAnalogEvent(const FKey& Key, int32 SlateUserIndex, float Value)
	{
		return FAnalogInputEvent(Key, FModifierKeysState(), static_cast<uint32>(SlateUserIndex), /*bIsRepeat*/false, 0, 0, Value);
	}
}

// FAnalogCursor::HandleAnalogInputEvent does not consume analog input of a user that does not own the cursor,
// so another split-screen user's stick input is not swallowed. Key down/up events of such a user pass through the same way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateAnalogCursorOtherUserAnalogInputTest,
	"Slate.Input.AnalogCursor.OtherUserAnalogInputIsNotConsumed",
	UE::Slate::Test::AnalogCursorInput::TestFlags)
bool FSlateAnalogCursorOtherUserAnalogInputTest::RunTest(const FString& Parameters)
{
	using namespace UE::Slate::Test::AnalogCursorInput;

	if (!FSlateApplication::IsInitialized())
	{
		AddError(TEXT("Slate is not initialized"));
		return false;
	}
	FSlateApplication& SlateApp = FSlateApplication::Get();

	// The base cursor is owned by user 0.
	TSharedRef<FTestAnalogCursor> Cursor = MakeShared<FTestAnalogCursor>();
	TestEqual(TEXT("The default cursor is owned by user 0"), Cursor->GetOwnerUserIndex(), 0);

	TestTrue(TEXT("The test event is attributed to user 1"), MakeAnalogEvent(EKeys::Gamepad_LeftX, 1, 0.75f).GetUserIndex() == 1u);

	// Another user's stick input passes through and does not move this cursor's stick state.
	TestFalse(TEXT("Left stick input of user 1 is not consumed"),
		Cursor->HandleAnalogInputEvent(SlateApp, MakeAnalogEvent(EKeys::Gamepad_LeftX, 1, 0.75f)));
	TestFalse(TEXT("Right stick input of user 1 is not consumed"),
		Cursor->HandleAnalogInputEvent(SlateApp, MakeAnalogEvent(EKeys::Gamepad_RightY, 1, 0.75f)));
	TestTrue(TEXT("User 1's input did not change the left stick value"), Cursor->GetAnalogValues(EAnalogStick::Left).IsZero());
	TestTrue(TEXT("User 1's input did not change the right stick value"), Cursor->GetAnalogValues(EAnalogStick::Right).IsZero());

	// The owner's stick input is consumed and recorded.
	TestTrue(TEXT("Left stick input of the owner is consumed"),
		Cursor->HandleAnalogInputEvent(SlateApp, MakeAnalogEvent(EKeys::Gamepad_LeftX, 0, 0.75f)));
	TestTrue(TEXT("The owner's input updated the left stick X value"), FMath::IsNearlyEqual(Cursor->GetAnalogValues(EAnalogStick::Left).X, 0.75));

	// A non-stick analog key of the owner is not consumed.
	TestFalse(TEXT("A non-stick analog key of the owner is not consumed"),
		Cursor->HandleAnalogInputEvent(SlateApp, MakeAnalogEvent(EKeys::Gamepad_LeftTriggerAxis, 0, 0.75f)));

	return true;
}

// FAnalogCursor::CalculateTickedCursorPosition treats a dead zone covering the whole stick range (>= 1) as no stick movement,
// instead of dividing by zero (NaN cursor position) or flipping the stick direction.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateAnalogCursorFullDeadZoneTest,
	"Slate.Input.AnalogCursor.FullDeadZoneDoesNotMoveCursor",
	UE::Slate::Test::AnalogCursorInput::TestFlags)
bool FSlateAnalogCursorFullDeadZoneTest::RunTest(const FString& Parameters)
{
	using namespace UE::Slate::Test::AnalogCursorInput;

	if (!FSlateApplication::IsInitialized())
	{
		AddError(TEXT("Slate is not initialized"));
		return false;
	}
	FSlateApplication& SlateApp = FSlateApplication::Get();

	// The cursor is never registered as an input processor, so this only reads the user's cursor position and never moves it.
	const TSharedPtr<FSlateUser> SlateUser = SlateApp.GetUser(0);
	if (!SlateUser.IsValid())
	{
		AddError(TEXT("Slate user 0 does not exist"));
		return false;
	}
	const FVector2D CursorPosition = FVector2D(SlateUser->GetCursorPosition());

	struct FCase
	{
		const TCHAR* Name;
		float DeadZone;
		float StickX;
		float StickY;
	};
	// A dead zone of exactly 1 gives 0 / 0; above 1 the length is negative and would flip the direction.
	const FCase Cases[] = {
		{ TEXT("DeadZone 1, stick inside the dead zone"), 1.0f, 0.75f, 0.0f },
		{ TEXT("DeadZone 1.2, diagonal stick past the dead zone"), 1.2f, 1.0f, 1.0f },
	};

	for (const FCase& Case : Cases)
	{
		TSharedRef<FTestAnalogCursor> Cursor = MakeShared<FTestAnalogCursor>();
		Cursor->SetMode(AnalogCursorMode::Direct);
		Cursor->SetDeadZone(Case.DeadZone);
		Cursor->HandleAnalogInputEvent(SlateApp, MakeAnalogEvent(EKeys::Gamepad_LeftX, 0, Case.StickX));
		Cursor->HandleAnalogInputEvent(SlateApp, MakeAnalogEvent(EKeys::Gamepad_LeftY, 0, Case.StickY));

		const FVector2D NewPosition = Cursor->CalculateTickedCursorPosition(0.1f, SlateApp, SlateUser);
		TestFalse(FString::Printf(TEXT("%s: the new cursor position is not NaN"), Case.Name), NewPosition.ContainsNaN());
		TestTrue(FString::Printf(TEXT("%s: the cursor does not move"), Case.Name), NewPosition.Equals(CursorPosition, UE_KINDA_SMALL_NUMBER));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
