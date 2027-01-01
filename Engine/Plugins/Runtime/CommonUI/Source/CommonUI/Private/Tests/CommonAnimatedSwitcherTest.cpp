// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonAnimatedSwitcher.h"
#include "Components/Spacer.h"
#include "Slate/SCommonAnimatedSwitcher.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/Package.h"

// The Slate switcher keeps its OnIsTransitioningChanged binding to the UMG switcher after ReleaseSlateResources,
// so a transition started on a Slate switcher that outlives the release reaches the UMG switcher after its input guard is gone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonAnimatedSwitcherTransitionAfterReleaseTest,
	"CommonUI.AnimatedSwitcher.CommonAnimatedSwitcher.TransitionAfterReleaseSlateResources", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonAnimatedSwitcherTransitionAfterReleaseTest::RunTest(const FString& Parameters)
{
	UCommonAnimatedSwitcher* Switcher = NewObject<UCommonAnimatedSwitcher>(GetTransientPackage());
	Switcher->AddChild(NewObject<USpacer>(GetTransientPackage()));
	Switcher->AddChild(NewObject<USpacer>(GetTransientPackage()));

	// Keep the Slate hierarchy alive past ReleaseSlateResources, as a parent widget or a pending transition would.
	const TSharedRef<SWidget> SlateRoot = Switcher->TakeWidget();
	const TSharedPtr<SCommonAnimatedSwitcher> SlateSwitcher = UE::CommonUI::Test::FindRootAnimatedSwitcher(SlateRoot);
	if (!TestTrue(TEXT("Setup: the first child of the root is the Slate animated switcher"), SlateSwitcher.IsValid()))
	{
		return false;
	}

	bool bTransitioningBroadcast = false;
	const FDelegateHandle TransitioningHandle = Switcher->OnTransitioningChanged.AddLambda([&bTransitioningBroadcast](bool bIsTransitioning)
	{
		bTransitioningBroadcast |= bIsTransitioning;
	});

	Switcher->ReleaseSlateResources(true);

	// Starts a (non-instant) transition, which fires OnIsTransitioningChanged(true) synchronously into the released UMG switcher.
	SlateSwitcher->SetTransition(1.0f, ETransitionCurve::Linear);
	SlateSwitcher->TransitionToIndex(1, false);

	TestTrue(TEXT("The transition started"), SlateSwitcher->IsTransitionPlaying());
	TestTrue(TEXT("OnTransitioningChanged is still broadcast after ReleaseSlateResources"), bTransitioningBroadcast);

	SlateSwitcher->TransitionToIndex(1, true);
	Switcher->OnTransitioningChanged.Remove(TransitioningHandle);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
