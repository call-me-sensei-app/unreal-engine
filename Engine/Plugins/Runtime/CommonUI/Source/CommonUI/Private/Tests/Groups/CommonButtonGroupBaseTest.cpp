// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonButtonBase.h"
#include "Groups/CommonButtonGroupBase.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/Package.h"

// DeselectAll only deselects the buttons selected when it is called: a button that a deselection callback selects stays selected.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonButtonGroupBaseDeselectAllKeepsCallbackSelectionTest,
	"CommonUI.Groups.CommonButtonGroupBase.DeselectAllKeepsSelectionMadeByCallback", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonButtonGroupBaseDeselectAllKeepsCallbackSelectionTest::RunTest(const FString& Parameters)
{
	UCommonButtonGroupBase* Group = NewObject<UCommonButtonGroupBase>(GetTransientPackage());
	UCommonButtonBase* FirstButton = UE::CommonUI::Test::NewTestButton(true);
	UCommonButtonBase* SecondButton = UE::CommonUI::Test::NewTestButton(true);
	Group->AddWidget(FirstButton);
	Group->AddWidget(SecondButton);

	Group->SelectButtonAtIndex(0);
	if (!TestTrue(TEXT("Setup: the first button is selected"), FirstButton->GetSelected() && !SecondButton->GetSelected()))
	{
		return false;
	}

	// A game listener selects the second button when the first one is deselected.
	FirstButton->OnIsSelectedChanged().AddLambda([Group](bool bIsSelected)
	{
		if (!bIsSelected)
		{
			Group->SelectButtonAtIndex(1);
		}
	});
	Group->DeselectAll();

	TestFalse(TEXT("The first button is deselected"), FirstButton->GetSelected());
	TestTrue(TEXT("The button selected by the deselection callback stays selected"), SecondButton->GetSelected());
	TestEqual(TEXT("The group reports the button selected by the callback"), Group->GetSelectedButtonIndex(), 1);

	FirstButton->OnIsSelectedChanged().Clear();
	Group->RemoveAll();
	return true;
}

// A listener of OnSelectedButtonLostSelection that selects another button keeps that selection: the group must report it, not clear it.
// The listener is a second group whose hover handler (a UFUNCTION taking a button) runs a native callback that selects the other button.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonButtonGroupBaseLostSelectionListenerSelectsTest,
	"CommonUI.Groups.CommonButtonGroupBase.LostSelectionListenerSelectionIsKept", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonButtonGroupBaseLostSelectionListenerSelectsTest::RunTest(const FString& Parameters)
{
	UCommonButtonGroupBase* Group = NewObject<UCommonButtonGroupBase>(GetTransientPackage());
	UCommonButtonGroupBase* Relay = NewObject<UCommonButtonGroupBase>(GetTransientPackage());
	UCommonButtonBase* FirstButton = UE::CommonUI::Test::NewTestButton(true);
	UCommonButtonBase* SecondButton = UE::CommonUI::Test::NewTestButton(true);
	Group->AddWidget(FirstButton);
	Group->AddWidget(SecondButton);
	// The relay only reports a hover for a button it contains
	Relay->AddWidget(FirstButton);

	Group->SelectButtonAtIndex(0);
	if (!TestTrue(TEXT("Setup: the first button is selected"), FirstButton->GetSelected() && !SecondButton->GetSelected()))
	{
		return false;
	}

	bool bListenerSelected = false;
	const FDelegateHandle HoverHandle = Relay->NativeOnHoveredButtonBaseChanged.AddLambda(
		[Group, FirstButton, &bListenerSelected](UCommonButtonBase* Button, int32)
	{
		if (Button == FirstButton && !bListenerSelected)
		{
			bListenerSelected = true;
			Group->SelectButtonAtIndex(1);
		}
	});
	FScriptDelegate LostSelectionListener;
	LostSelectionListener.BindUFunction(Relay, TEXT("OnButtonBaseHovered"));
	Group->OnSelectedButtonLostSelection.Add(LostSelectionListener);

	Group->DeselectAll();

	TestTrue(TEXT("Setup: the lost-selection listener selected the second button"), bListenerSelected);
	TestFalse(TEXT("The first button is deselected"), FirstButton->GetSelected());
	TestTrue(TEXT("The button selected by the listener stays selected"), SecondButton->GetSelected());
	TestEqual(TEXT("The group reports the button selected by the listener"), Group->GetSelectedButtonIndex(), 1);

	Group->OnSelectedButtonLostSelection.Clear();
	Relay->NativeOnHoveredButtonBaseChanged.Remove(HoverHandle);
	Relay->RemoveAll();
	Group->RemoveAll();
	return true;
}

// Removing the selected button unbinds the group from it before deselecting it, so the group's own deselection handler does not run:
// no NativeOnSelectionCleared from it, and the button is no longer reported as selected.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonButtonGroupBaseRemoveSelectedButtonTest,
	"CommonUI.Groups.CommonButtonGroupBase.RemovingSelectedButtonSkipsDeselectionHandler", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonButtonGroupBaseRemoveSelectedButtonTest::RunTest(const FString& Parameters)
{
	UCommonButtonGroupBase* Group = NewObject<UCommonButtonGroupBase>(GetTransientPackage());
	UCommonButtonBase* FirstButton = UE::CommonUI::Test::NewTestButton(true);
	UCommonButtonBase* SecondButton = UE::CommonUI::Test::NewTestButton(true);
	Group->AddWidget(FirstButton);
	Group->AddWidget(SecondButton);
	Group->SelectButtonAtIndex(0);
	if (!TestTrue(TEXT("Setup: the first button is selected"), FirstButton->GetSelected()))
	{
		return false;
	}

	int32 NativeSelectionClearedCount = 0;
	const FDelegateHandle ClearedHandle =
		Group->NativeOnSelectionCleared.AddLambda([&NativeSelectionClearedCount]() { ++NativeSelectionClearedCount; });
	Group->RemoveWidget(FirstButton);

	TestFalse(TEXT("The removed button is deselected"), FirstButton->GetSelected());
	TestEqual(TEXT("The group's deselection handler did not run for the removed button"), NativeSelectionClearedCount, 0);
	TestEqual(TEXT("The group reports no selection"), Group->GetSelectedButtonIndex(), INDEX_NONE);

	Group->NativeOnSelectionCleared.Remove(ClearedHandle);
	Group->RemoveAll();
	return true;
}

// Removing the hovered button (alone or through RemoveAll) tells the hover listeners that nothing is hovered,
// as the group no longer receives that button's unhover.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonButtonGroupBaseRemoveHoveredButtonTest,
	"CommonUI.Groups.CommonButtonGroupBase.RemovingHoveredButtonClearsHover", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonButtonGroupBaseRemoveHoveredButtonTest::RunTest(const FString& Parameters)
{
	UCommonButtonGroupBase* Group = NewObject<UCommonButtonGroupBase>(GetTransientPackage());
	UCommonButtonBase* FirstButton = UE::CommonUI::Test::NewTestButton(false);
	UCommonButtonBase* SecondButton = UE::CommonUI::Test::NewTestButton(false);
	Group->AddWidget(FirstButton);
	Group->AddWidget(SecondButton);

	TArray<int32> ReportedHoverIndices;
	Group->NativeOnHoveredButtonBaseChanged.AddLambda([&ReportedHoverIndices](UCommonButtonBase*, int32 ButtonIndex)
	{
		ReportedHoverIndices.Add(ButtonIndex);
	});

	if (!TestTrue(TEXT("Setup: the group's hover handler"), UE::CommonUI::Test::HoverButton(*Group, FirstButton))
		|| !TestEqual(TEXT("Setup: the first button is hovered"), Group->GetHoveredButtonIndex(), 0))
	{
		return false;
	}
	ReportedHoverIndices.Reset();
	Group->RemoveWidget(FirstButton);
	TestEqual(TEXT("Removing the hovered button leaves nothing hovered"), Group->GetHoveredButtonIndex(), INDEX_NONE);
	TestTrue(TEXT("Removing the hovered button reports that nothing is hovered"),
		ReportedHoverIndices.Num() == 1 && ReportedHoverIndices[0] == INDEX_NONE);

	UE::CommonUI::Test::HoverButton(*Group, SecondButton);
	ReportedHoverIndices.Reset();
	Group->RemoveAll();
	TestEqual(TEXT("RemoveAll leaves nothing hovered"), Group->GetHoveredButtonIndex(), INDEX_NONE);
	TestTrue(TEXT("RemoveAll reports that nothing is hovered"), ReportedHoverIndices.Num() == 1 && ReportedHoverIndices[0] == INDEX_NONE);

	Group->NativeOnHoveredButtonBaseChanged.Clear();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
