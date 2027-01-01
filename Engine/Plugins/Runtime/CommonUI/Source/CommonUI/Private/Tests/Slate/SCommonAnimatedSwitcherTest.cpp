// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Slate/SCommonAnimatedSwitcher.h"
#include "Tests/CommonUITestHelpers.h"
#include "Widgets/Layout/SBox.h"

namespace UE::CommonUI::Test::SCommonAnimatedSwitcherTest
{
	/** Creates a switcher with three SBox slots, returned in OutChildren, and the first one active. */
	TSharedRef<SCommonAnimatedSwitcher> MakeSwitcherWithThreeSlots(TArray<TSharedRef<SWidget>>& OutChildren)
	{
		TSharedRef<SCommonAnimatedSwitcher> Switcher = SNew(SCommonAnimatedSwitcher).TransitionDuration(1.0f).InitialIndex(0);
		for (int32 Index = 0; Index < 3; ++Index)
		{
			TSharedRef<SWidget> Child = SNew(SBox);
			OutChildren.Add(Child);
			Switcher->AddSlot()[Child];
		}
		return Switcher;
	}
}

// Removing a slot before the pending widget shifts PendingActiveWidgetIndex down; removing one after it keeps the index.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSCommonAnimatedSwitcherPendingIndexTest,
	"CommonUI.AnimatedSwitcher.SCommonAnimatedSwitcher.PendingIndexAfterSlotRemoval",
	UE::CommonUI::Test::DefaultTestFlags)
bool FSCommonAnimatedSwitcherPendingIndexTest::RunTest(const FString& Parameters)
{
	using namespace UE::CommonUI::Test::SCommonAnimatedSwitcherTest;

	// Slot removed before the pending widget.
	{
		TArray<TSharedRef<SWidget>> Children;
		TSharedRef<SCommonAnimatedSwitcher> Switcher = MakeSwitcherWithThreeSlots(Children);

		Switcher->TransitionToIndex(2, false);
		if (!TestEqual(TEXT("Setup: the pending index is the transition target"),
			Switcher->GetPendingActiveWidgetIndex(), 2))
		{
			return false;
		}

		Switcher->RemoveSlot(Children[1]);
		TestEqual(TEXT("Removing a slot before the pending widget shifts the pending index"),
			Switcher->GetPendingActiveWidgetIndex(), 1);
		TestTrue(TEXT("The pending index still designates the pending widget"),
			Switcher->GetWidget(Switcher->GetPendingActiveWidgetIndex()) == Children[2]);

		Switcher->TransitionToIndex(Switcher->GetPendingActiveWidgetIndex(), true);
		TestTrue(TEXT("Completing the transition activates the originally requested widget"),
			Switcher->GetActiveWidget() == Children[2]);
	}

	// Slot removed after the pending widget.
	{
		TArray<TSharedRef<SWidget>> Children;
		TSharedRef<SCommonAnimatedSwitcher> Switcher = MakeSwitcherWithThreeSlots(Children);

		Switcher->TransitionToIndex(1, false);
		Switcher->RemoveSlot(Children[2]);
		TestEqual(TEXT("Removing a slot after the pending widget keeps the pending index"),
			Switcher->GetPendingActiveWidgetIndex(), 1);
		Switcher->TransitionToIndex(1, true);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
