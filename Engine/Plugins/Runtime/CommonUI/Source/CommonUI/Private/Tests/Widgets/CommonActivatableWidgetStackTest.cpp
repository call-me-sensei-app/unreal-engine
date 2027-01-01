// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Blueprint/WidgetTree.h"
#include "CommonActivatableWidget.h"
#include "Components/Visual.h"
#include "Slate/SCommonAnimatedSwitcher.h"
#include "Tests/CommonUITestHelpers.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "Widgets/CommonActivatableWidgetContainer.h"

// ReleaseSlateResources keeps the stack's RootContentWidget but drops the Slate switcher,
// so the rebuilt switcher shows the same root content in its 0th slot.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonActivatableWidgetStackRootContentAfterReleaseTest,
	"CommonUI.ActivatableWidgets.CommonActivatableWidgetStack.RootContentAfterReleaseSlateResources", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonActivatableWidgetStackRootContentAfterReleaseTest::RunTest(const FString& Parameters)
{
	// CreateWidget with a UWidget owner needs the owner to be in the widget tree of a user widget.
	UCommonActivatableWidget* OwnerWidget = NewObject<UCommonActivatableWidget>(GetTransientPackage(), NAME_None, RF_Transient);
	OwnerWidget->WidgetTree = NewObject<UWidgetTree>(OwnerWidget, NAME_None, RF_Transient);
	UCommonActivatableWidgetStack* Stack =
		OwnerWidget->WidgetTree->ConstructWidget<UCommonActivatableWidgetStack>(UCommonActivatableWidgetStack::StaticClass());

	// RootContentWidgetClass is private and only editable in the details panel.
	FClassProperty* RootContentClassProperty =
		FindFProperty<FClassProperty>(UCommonActivatableWidgetStack::StaticClass(), TEXT("RootContentWidgetClass"));
	if (!TestNotNull(TEXT("Setup: RootContentWidgetClass property"), RootContentClassProperty))
	{
		return false;
	}
	RootContentClassProperty->SetObjectPropertyValue_InContainer(Stack, UCommonActivatableWidget::StaticClass());

	Stack->TakeWidget();
	UCommonActivatableWidget* RootContent = Stack->GetRootContent();
	if (!TestNotNull(TEXT("Setup: the root content is created"), RootContent)
		|| !TestTrue(TEXT("Setup: the root content is built"), RootContent->GetCachedWidget().IsValid()))
	{
		return false;
	}

	// ReleaseSlateResources is protected on the container and public on UVisual.
	UVisual* StackVisual = Stack;
	StackVisual->ReleaseSlateResources(true);
	const TSharedRef<SWidget> RebuiltRoot = Stack->TakeWidget();

	TestTrue(TEXT("The stack keeps the same root content"), Stack->GetRootContent() == RootContent);
	const TSharedPtr<SWidget> RootContentSlateWidget = RootContent->GetCachedWidget();
	TestTrue(TEXT("The root content is built again after ReleaseSlateResources"), RootContentSlateWidget.IsValid());

	const TSharedPtr<SCommonAnimatedSwitcher> SlateSwitcher = UE::CommonUI::Test::FindRootAnimatedSwitcher(RebuiltRoot);
	if (TestTrue(TEXT("The first child of the rebuilt root is the Slate animated switcher"), SlateSwitcher.IsValid()))
	{
		TestTrue(TEXT("The root content is in the 0th slot of the rebuilt switcher"),
			SlateSwitcher->GetNumWidgets() > 0 && RootContentSlateWidget.IsValid() && SlateSwitcher->GetWidget(0) == RootContentSlateWidget);
	}

	StackVisual->ReleaseSlateResources(true);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
