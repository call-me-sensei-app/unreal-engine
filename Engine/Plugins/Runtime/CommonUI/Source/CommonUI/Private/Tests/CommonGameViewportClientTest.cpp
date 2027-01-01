// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonGameViewportClient.h"
#include "Engine/Console.h"
#include "Engine/Engine.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "Input/Reply.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/StrongObjectPtr.h"

// Without a viewport console (none created yet, or a custom setup), key input is rerouted to the UI first, as in builds without ALLOW_CONSOLE.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonGameViewportClientRerouteWithoutConsoleTest,
	"CommonUI.Input.CommonGameViewportClient.RerouteInputWithoutConsole",
	UE::CommonUI::Test::DefaultTestFlags)
bool FCommonGameViewportClientRerouteWithoutConsoleTest::RunTest(const FString& Parameters)
{
	if (!TestNotNull(TEXT("Setup: GEngine"), GEngine))
	{
		return false;
	}

	TStrongObjectPtr<UCommonGameViewportClient> ViewportClient(NewObject<UCommonGameViewportClient>(GEngine));
	if (!TestNull(TEXT("Setup: the viewport client has no console"), ViewportClient->ViewportConsole.Get()))
	{
		return false;
	}

	int32 NumReroutedKeys = 0;
	ViewportClient->OnRerouteInput().BindLambda([&NumReroutedKeys](FInputDeviceId, FKey, EInputEvent, FReply& Reply)
	{
		++NumReroutedKeys;
		Reply = FReply::Handled();
	});

	const FInputKeyEventArgs EventArgs(
		static_cast<FViewport*>(nullptr), FInputDeviceId::CreateFromInternalId(0), EKeys::A, IE_Pressed, 0);
	const bool bHandled = ViewportClient->InputKey(EventArgs);

	TestEqual(TEXT("The key is rerouted to the UI without a console"), NumReroutedKeys, 1);
	TestTrue(TEXT("The UI handled the key"), bHandled);

	ViewportClient->OnRerouteInput().Unbind();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
