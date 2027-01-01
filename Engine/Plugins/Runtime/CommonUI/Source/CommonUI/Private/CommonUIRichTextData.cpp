// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CommonUIRichTextData.h"

#include "CommonUISettings.h"
#include "ICommonUIModule.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(CommonUIRichTextData)

UCommonUIRichTextData* UCommonUIRichTextData::Get()
{
	return ICommonUIModule::GetSettings().GetRichTextData();
}

const FRichTextIconData* UCommonUIRichTextData::FindIcon(const FName& InKey)
{
	if (!InlineIconSet)
	{
		return nullptr;
	}

	FString ContextString = TEXT("UCommonUIRichTextData::FindIcon");
	return InlineIconSet->FindRow<FRichTextIconData>(InKey, ContextString);
}

