// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/DataTable.h"

#include "CommonUIRichTextData.generated.h"

#define UE_API COMMONUI_API

USTRUCT(BlueprintType)
struct FRichTextIconData : public FTableRowBase
{
	GENERATED_BODY()

	UPROPERTY(EditDefaultsOnly, Category = "RichText Icon")
	FText DisplayName;

	UPROPERTY(EditDefaultsOnly, Category = "RichText Icon", meta = (DisplayThumbnail = "true", DisplayName = "Image", AllowedClasses = "/Script/Engine.Texture2D,/Script/Engine.MaterialInterface,/Script/Engine.SlateTextureAtlasInterface", DisallowedClasses = "/Script/MediaAssets.MediaTexture"))
	TSoftObjectPtr<UObject> ResourceObject;

	UPROPERTY(EditDefaultsOnly, Category = "RichText Icon")
	FVector2D ImageSize = FVector2D(64.f, 64.f);
};

/** 
 * Derive from this class for rich text data per game
 * it is referenced in Common UI Settings, found in project settings UI
 */
UCLASS(MinimalAPI, Abstract, Blueprintable, meta = (Category = "Common UI"))
class UCommonUIRichTextData : public UObject
{
	GENERATED_BODY()

public:
	static UE_API UCommonUIRichTextData* Get();

	UE_API const FRichTextIconData* FindIcon(const FName& InKey);
	const TMap<FName, uint8*>& GetIconMap() const
	{
		// InlineIconSet is content data and may be unset
		static const TMap<FName, uint8*> EmptyIconMap;
		return InlineIconSet ? InlineIconSet->GetRowMap() : EmptyIconMap;
	}

private:
	UPROPERTY(EditDefaultsOnly, Category = "Inline Icons", meta = (RowType = "/Script/CommonUI.RichTextIconData"))
	TObjectPtr<UDataTable> InlineIconSet;
};

#undef UE_API
