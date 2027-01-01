// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonButtonBase.h"
#include "CommonWidgetCarousel.h"
#include "CommonWidgetCarouselNavBar.h"
#include "Groups/CommonButtonGroupBase.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace UE::CommonUI::Test::CarouselNavBar
{
	/** ButtonGroup is protected and has no getter. */
	UCommonButtonGroupBase* GetButtonGroup(const UCommonWidgetCarouselNavBar& NavBar)
	{
		const FObjectProperty* ButtonGroupProperty = FindFProperty<FObjectProperty>(UCommonWidgetCarouselNavBar::StaticClass(), TEXT("ButtonGroup"));
		return ButtonGroupProperty ? Cast<UCommonButtonGroupBase>(ButtonGroupProperty->GetObjectPropertyValue_InContainer(&NavBar)) : nullptr;
	}
}

// SetLinkedCarousel is public and can be called while the nav bar has no Slate widget: before it is built, and after ReleaseSlateResources.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonWidgetCarouselNavBarLinkWithoutSlateWidgetTest,
	"CommonUI.Carousel.CommonWidgetCarouselNavBar.LinkCarouselWithoutSlateWidget", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonWidgetCarouselNavBarLinkWithoutSlateWidgetTest::RunTest(const FString& Parameters)
{
	UCommonWidgetCarouselNavBar* NavBar = NewObject<UCommonWidgetCarouselNavBar>(GetTransientPackage());
	UCommonWidgetCarousel* Carousel = NewObject<UCommonWidgetCarousel>(GetTransientPackage());
	NavBar->SetLinkedCarousel(Carousel);

	// Once built, rebuilding the buttons repeatedly is fine as well.
	TSharedPtr<SWidget> SlateWidget = NavBar->TakeWidget();
	NavBar->SetLinkedCarousel(Carousel);
	NavBar->SetLinkedCarousel(nullptr);

	SlateWidget.Reset();
	NavBar->ReleaseSlateResources(true);
	NavBar->SetLinkedCarousel(Carousel);

	TestEqual(TEXT("The nav bar builds its button container again after linking a carousel while released"),
		NavBar->TakeWidget()->GetType(), FName(TEXT("SHorizontalBox")));
	NavBar->ReleaseSlateResources(true);
	return true;
}

// RebuildWidget creates a new button group, so the previous one must stop driving the linked carousel.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonWidgetCarouselNavBarRebuildDetachesButtonGroupTest,
	"CommonUI.Carousel.CommonWidgetCarouselNavBar.RebuildDetachesPreviousButtonGroup", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonWidgetCarouselNavBarRebuildDetachesButtonGroupTest::RunTest(const FString& Parameters)
{
	using namespace UE::CommonUI::Test::CarouselNavBar;

	UCommonWidgetCarouselNavBar* NavBar = NewObject<UCommonWidgetCarouselNavBar>(GetTransientPackage());
	UCommonWidgetCarousel* Carousel = NewObject<UCommonWidgetCarousel>(GetTransientPackage());
	NavBar->SetLinkedCarousel(Carousel);

	// The returned Slate widget is not retained, so the next TakeWidget after the release rebuilds.
	NavBar->TakeWidget();
	UCommonButtonGroupBase* PreviousGroup = GetButtonGroup(*NavBar);
	if (!TestNotNull(TEXT("Setup: the built nav bar has a button group"), PreviousGroup))
	{
		return false;
	}

	// The nav bar binds its click handler once the carousel has pages, which needs an owning player: bind it the same way.
	FSimpleButtonBaseGroupDelegate::FDelegate ClickHandler;
	ClickHandler.BindUFunction(NavBar, TEXT("HandleButtonClicked"));
	PreviousGroup->OnButtonBaseClicked.Add(ClickHandler);

	NavBar->ReleaseSlateResources(true);
	NavBar->TakeWidget();
	const UCommonButtonGroupBase* RebuiltGroup = GetButtonGroup(*NavBar);
	TestTrue(TEXT("The rebuilt nav bar has a new button group"), RebuiltGroup && RebuiltGroup != PreviousGroup);
	TestFalse(TEXT("The previous button group no longer drives the linked carousel"),
		PreviousGroup->OnButtonBaseClicked.Contains(NavBar, TEXT("HandleButtonClicked")));
	NavBar->ReleaseSlateResources(true);
	return true;
}

// A nav bar released while its Slate widget is retained elsewhere gets that widget back from TakeWidget, without a rebuild:
// the buttons in it must keep following the linked carousel.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonWidgetCarouselNavBarRetainedSlateWidgetTest,
	"CommonUI.Carousel.CommonWidgetCarouselNavBar.RetainedSlateWidgetFollowsCarousel", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonWidgetCarouselNavBarRetainedSlateWidgetTest::RunTest(const FString& Parameters)
{
	using namespace UE::CommonUI::Test::CarouselNavBar;

	UCommonWidgetCarouselNavBar* NavBar = NewObject<UCommonWidgetCarouselNavBar>(GetTransientPackage());
	UCommonWidgetCarousel* Carousel = NewObject<UCommonWidgetCarousel>(GetTransientPackage());
	NavBar->SetLinkedCarousel(Carousel);

	const TSharedRef<SWidget> RetainedSlateWidget = NavBar->TakeWidget();
	UCommonButtonGroupBase* Group = GetButtonGroup(*NavBar);
	if (!TestNotNull(TEXT("Setup: the built nav bar has a button group"), Group))
	{
		return false;
	}
	// Without an owning player the nav bar creates no buttons, so the test adds its own to the group
	UCommonButtonBase* FirstButton = UE::CommonUI::Test::NewTestButton(true);
	UCommonButtonBase* SecondButton = UE::CommonUI::Test::NewTestButton(true);
	Group->AddWidget(FirstButton);
	Group->AddWidget(SecondButton);

	NavBar->ReleaseSlateResources(true);
	if (TestTrue(TEXT("Setup: TakeWidget returns the retained Slate widget"), NavBar->TakeWidget() == RetainedSlateWidget))
	{
		Carousel->OnCurrentPageIndexChanged.Broadcast(Carousel, 1);
		TestTrue(TEXT("The retained nav bar selects the button of the carousel's new page"), SecondButton->GetSelected());
	}

	Group->RemoveAll();
	NavBar->ReleaseSlateResources(true);
	return true;
}

// RebuildButtons first empties the button group, which runs the group's hover and selection listeners: one can release the nav bar.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonWidgetCarouselNavBarReleasedWhileRebuildingButtonsTest,
	"CommonUI.Carousel.CommonWidgetCarouselNavBar.ReleasedWhileRebuildingButtons", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonWidgetCarouselNavBarReleasedWhileRebuildingButtonsTest::RunTest(const FString& Parameters)
{
	using namespace UE::CommonUI::Test::CarouselNavBar;

	UCommonWidgetCarouselNavBar* NavBar = NewObject<UCommonWidgetCarouselNavBar>(GetTransientPackage());
	UCommonWidgetCarousel* Carousel = NewObject<UCommonWidgetCarousel>(GetTransientPackage());
	NavBar->SetLinkedCarousel(Carousel);
	NavBar->TakeWidget();

	UCommonButtonGroupBase* Group = GetButtonGroup(*NavBar);
	if (!TestNotNull(TEXT("Setup: the built nav bar has a button group"), Group))
	{
		return false;
	}
	UCommonButtonBase* Button = UE::CommonUI::Test::NewTestButton(true);
	Group->AddWidget(Button);

	if (!TestTrue(TEXT("Setup: the group's hover handler"), UE::CommonUI::Test::HoverButton(*Group, Button))
		|| !TestEqual(TEXT("Setup: the button is hovered"), Group->GetHoveredButtonIndex(), 0))
	{
		return false;
	}

	// Removing the hovered button reports that nothing is hovered; this listener releases the nav bar then.
	bool bListenerReleasedNavBar = false;
	Group->NativeOnHoveredButtonBaseChanged.AddLambda([NavBar, &bListenerReleasedNavBar](UCommonButtonBase*, int32)
	{
		if (!bListenerReleasedNavBar)
		{
			bListenerReleasedNavBar = true;
			NavBar->ReleaseSlateResources(true);
		}
	});
	// Linking the carousel again rebuilds the buttons.
	NavBar->SetLinkedCarousel(Carousel);
	Group->NativeOnHoveredButtonBaseChanged.Clear();

	TestTrue(TEXT("Setup: the hover listener released the nav bar while its buttons were rebuilt"), bListenerReleasedNavBar);
	TestEqual(TEXT("The released nav bar builds its button container again"), NavBar->TakeWidget()->GetType(), FName(TEXT("SHorizontalBox")));
	NavBar->ReleaseSlateResources(true);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
