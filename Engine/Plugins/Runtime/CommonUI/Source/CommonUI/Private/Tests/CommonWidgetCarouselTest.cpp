// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonWidgetCarousel.h"
#include "Components/Spacer.h"
#include "SWidgetCarousel.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/Package.h"

// The live carousel ignores a new move speed while it transitions, so asking for that speed again afterwards must still apply it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonWidgetCarouselMoveSpeedAfterTransitionTest,
	"CommonUI.Carousel.CommonWidgetCarousel.SetMoveSpeedAfterTransition", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonWidgetCarouselMoveSpeedAfterTransitionTest::RunTest(const FString& Parameters)
{
	UCommonWidgetCarousel* Carousel = NewObject<UCommonWidgetCarousel>(GetTransientPackage());
	Carousel->AddChild(NewObject<USpacer>(Carousel));
	Carousel->AddChild(NewObject<USpacer>(Carousel));

	// RebuildWidget returns the SWidgetCarousel itself.
	const TSharedRef<SWidgetCarousel<UPanelSlot*>> LiveCarousel = StaticCastSharedRef<SWidgetCarousel<UPanelSlot*>>(Carousel->TakeWidget());
	const float InitialSpeed = Carousel->GetMoveSpeed();
	const float NewSpeed = InitialSpeed + 2.0f;

	Carousel->NextPage();
	Carousel->SetMoveSpeed(NewSpeed);
	if (TestEqual(TEXT("Setup: the live carousel keeps its speed during the transition"), Carousel->GetMoveSpeed(), InitialSpeed))
	{
		LiveCarousel->ResetTransition();
		Carousel->SetMoveSpeed(NewSpeed);
		TestEqual(TEXT("Asking again once the transition is over applies the speed"), Carousel->GetMoveSpeed(), NewSpeed);
	}

	Carousel->ReleaseSlateResources(true);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
