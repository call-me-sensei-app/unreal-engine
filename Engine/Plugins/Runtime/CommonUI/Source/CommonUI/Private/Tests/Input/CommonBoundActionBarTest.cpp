// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Input/CommonBoundActionBar.h"
#include "Tests/AutomationCommon.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

// The deferred display update runs from the core ticker and can fire for an action bar that is not (or no longer) in a game world.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonBoundActionBarNoGameInstanceTest, "CommonUI.Input.CommonBoundActionBar.DeferredUpdateWithoutGameInstance",
	UE::CommonUI::Test::DefaultTestFlags)
bool FCommonBoundActionBarNoGameInstanceTest::RunTest(const FString& Parameters)
{
	TSharedRef<TStrongObjectPtr<UCommonBoundActionBar>> ActionBar =
		MakeShared<TStrongObjectPtr<UCommonBoundActionBar>>(NewObject<UCommonBoundActionBar>(GetTransientPackage()));
	if (!TestNull(TEXT("Setup: the action bar has no game instance"), (*ActionBar)->GetGameInstance()))
	{
		return false;
	}

	// Either call changes the setting, which queues a deferred display update on the core ticker.
	(*ActionBar)->SetDisplayOwningPlayerActionsOnly(false);
	(*ActionBar)->SetDisplayOwningPlayerActionsOnly(true);

	// Let the core ticker run the deferred update.
	ADD_LATENT_AUTOMATION_COMMAND(FEngineWaitLatentCommand(0.2f));
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, ActionBar]()
	{
		TestTrue(TEXT("The deferred display update ran without a game instance"), ActionBar->IsValid());
		ActionBar->Reset();
		return true;
	}));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
