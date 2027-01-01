// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#include "CommonUIEditorSettings.h"


#include UE_INLINE_GENERATED_CPP_BY_NAME(CommonUIEditorSettings)

UCommonUIEditorSettings::UCommonUIEditorSettings(const FObjectInitializer& Initializer)
	: Super(Initializer)
	, bDefaultDataLoaded(false)
{}

#if WITH_EDITOR
void UCommonUIEditorSettings::LoadData()
{
	LoadEditorData();
}

void UCommonUIEditorSettings::PostEditChangeProperty(struct FPropertyChangedEvent& PropertyChangedEvent)
{
	bDefaultDataLoaded = false;
	LoadData();

	// Super broadcasts OnObjectPropertyChanged, so call it after reloading for listeners to see the new data
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UCommonUIEditorSettings::LoadEditorData()
{
	if (!bDefaultDataLoaded)
	{

		TemplateTextStyleClass = TemplateTextStyle.LoadSynchronous();
		TemplateButtonStyleClass = TemplateButtonStyle.LoadSynchronous();
		TemplateBorderStyleClass = TemplateBorderStyle.LoadSynchronous();

		if (GUObjectArray.IsDisregardForGC(this))
		{
			if (TemplateTextStyleClass)
			{
				TemplateTextStyleClass->AddToRoot();
			}
			if (TemplateButtonStyleClass)
			{
				TemplateButtonStyleClass->AddToRoot();
			}
			if (TemplateBorderStyleClass)
			{
				TemplateBorderStyleClass->AddToRoot();
			}
		}

		bDefaultDataLoaded = true;
	}
}

const TSubclassOf<UCommonTextStyle>& UCommonUIEditorSettings::GetTemplateTextStyle() const
{
	ensure(bDefaultDataLoaded);

	return TemplateTextStyleClass;
}

const TSubclassOf<UCommonButtonStyle>& UCommonUIEditorSettings::GetTemplateButtonStyle() const
{
	ensure(bDefaultDataLoaded);

	return TemplateButtonStyleClass;
}

const TSubclassOf<UCommonBorderStyle>& UCommonUIEditorSettings::GetTemplateBorderStyle() const
{
	ensure(bDefaultDataLoaded);

	return TemplateBorderStyleClass;
}

const TArray<FCommonUIEditorPassthroughCommand>& UCommonUIEditorSettings::GetEditorPassthroughCommands() const
{
	return EditorPassthroughCommands;
}

bool UCommonUIEditorSettings::GetPassthroughStopPlaySession() const
{
	return bPassthroughStopPlaySession;
}
#endif
