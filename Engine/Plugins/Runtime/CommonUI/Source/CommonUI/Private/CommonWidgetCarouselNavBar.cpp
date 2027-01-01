// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CommonWidgetCarouselNavBar.h"
#include "CommonWidgetPaletteCategories.h"
#include "CommonWidgetCarousel.h"
#include "Groups/CommonButtonGroupBase.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(CommonWidgetCarouselNavBar)

UCommonWidgetCarouselNavBar::UCommonWidgetCarouselNavBar(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, ButtonPadding(0)
{
}

void UCommonWidgetCarouselNavBar::ReleaseSlateResources(bool bReleaseChildren)
{
	Super::ReleaseSlateResources(bReleaseChildren);

	// The button group stays: TakeWidget reuses a Slate widget retained elsewhere without a rebuild, and its buttons still use the group
	Buttons.Reset();
	MyContainer.Reset();
}

void UCommonWidgetCarouselNavBar::SetLinkedCarousel(UCommonWidgetCarousel* CommonCarousel)
{
	if (LinkedCarousel)
	{
		LinkedCarousel->OnCurrentPageIndexChanged.RemoveAll(this);
	}

	LinkedCarousel = CommonCarousel;

	if (LinkedCarousel)
	{
		LinkedCarousel->OnCurrentPageIndexChanged.AddDynamic(this, &UCommonWidgetCarouselNavBar::HandlePageChanged);
	}

	RebuildButtons();
}

void UCommonWidgetCarouselNavBar::RebuildButtons()
{
	// Buttons only exist while the Slate widget does; RebuildWidget builds them for the linked carousel
	if (!ButtonGroup || !MyContainer)
	{
		return;
	}

	UCommonButtonGroupBase* const RemovedFromGroup = ButtonGroup;
	RemovedFromGroup->RemoveAll();
	// RemoveAll runs hover and selection listeners, which can release this widget or rebuild it with a new button group
	if (ButtonGroup != RemovedFromGroup || !MyContainer)
	{
		return;
	}
	ButtonGroup->OnSelectedButtonBaseChanged.RemoveAll(this);
	// HandleButtonClicked is (re)bound below, so unbind it first to avoid a duplicate binding on every rebuild
	ButtonGroup->OnButtonBaseClicked.RemoveDynamic(this, &UCommonWidgetCarouselNavBar::HandleButtonClicked);
	Buttons.Reset();
	// Also without a linked carousel: the previous buttons are no longer in the group and drive nothing
	MyContainer->ClearChildren();

	if (LinkedCarousel)
	{
		const int32 NumPages = LinkedCarousel->GetChildrenCount();
		for (int32 CurPage = 0; CurPage < NumPages; CurPage++)
		{
			UCommonButtonBase* ButtonUserWidget = Cast<UCommonButtonBase>(CreateWidget(GetOwningPlayer(), ButtonWidgetType));
			if (ensure(ButtonUserWidget))
			{
				Buttons.Add(ButtonUserWidget);
				ButtonGroup->AddWidget(ButtonUserWidget);

				TSharedRef<SWidget> ButtonSWidget = ButtonUserWidget->TakeWidget();
				MyContainer->AddSlot()
					.Padding(ButtonPadding)
					[
						ButtonSWidget
					];
			}
		}

		if (NumPages > 0)
		{
			// An unbuilt carousel does not clamp its active index to the page count
			ButtonGroup->SelectButtonAtIndex(FMath::Clamp(LinkedCarousel->GetActiveWidgetIndex(), 0, NumPages - 1));
			
			ButtonGroup->OnButtonBaseClicked.AddDynamic(this, &UCommonWidgetCarouselNavBar::HandleButtonClicked);
		}
	}
}

TSharedRef<SWidget> UCommonWidgetCarouselNavBar::RebuildWidget()
{
	// A new button group replaces this one: detach it so its buttons no longer drive the linked carousel
	if (ButtonGroup)
	{
		ButtonGroup->OnSelectedButtonBaseChanged.RemoveAll(this);
		ButtonGroup->OnButtonBaseClicked.RemoveAll(this);
	}
	ButtonGroup = NewObject<UCommonButtonGroupBase>();
	ButtonGroup->SetSelectionRequired(true);
	
	MyContainer = SNew(SHorizontalBox);

	// SetLinkedCarousel may have been called before the widget was built (or before a rebuild after ReleaseSlateResources)
	if (LinkedCarousel)
	{
		RebuildButtons();
	}

	return MyContainer.ToSharedRef();
}

void UCommonWidgetCarouselNavBar::HandlePageChanged(UCommonWidgetCarousel* CommonCarousel, int32 PageIndex)
{
	if (ButtonGroup && ButtonGroup->GetSelectedButtonIndex() != PageIndex)
	{
		ButtonGroup->SelectButtonAtIndex(PageIndex);
	}
}

void UCommonWidgetCarouselNavBar::HandleButtonClicked(UCommonButtonBase* AssociatedButton, int32 ButtonIndex)
{
	if (LinkedCarousel && LinkedCarousel->GetActiveWidgetIndex() != ButtonIndex)
	{
		LinkedCarousel->EndAutoScrolling();
		LinkedCarousel->SetActiveWidgetIndex(ButtonIndex);
	}
}

#if WITH_EDITOR

const FText UCommonWidgetCarouselNavBar::GetPaletteCategory()
{
	return CommonWidgetPaletteCategories::Default;
}

#endif
