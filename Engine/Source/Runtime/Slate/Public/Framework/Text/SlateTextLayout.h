// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "CoreMinimal.h"
#include "Misc/Attribute.h"
#include "Styling/SlateTypes.h"
#include "Framework/Text/IRun.h"
#include "Framework/Text/TextLayout.h"
#include "Widgets/SWidget.h"
#include "Layout/Children.h"


class FArrangedChildren;
class FPaintArgs;
class FSlateWindowElementList;
enum class EFontFacesLoadingPaintPolicy : uint8;

class FSlateTextLayout : public FTextLayout
{
public:

	static SLATE_API TSharedRef< FSlateTextLayout > Create(SWidget* InOwner, FTextBlockStyle InDefaultTextStyle, bool bInLazyViewGeneration = false);

	SLATE_API FChildren* GetChildren();

	SLATE_API virtual void ArrangeChildren( const FGeometry& AllottedGeometry, FArrangedChildren& ArrangedChildren ) const;

	SLATE_API virtual int32 OnPaint( const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect, FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled ) const;

	SLATE_API virtual void UpdateLayout() override;

	SLATE_API virtual void EndLayout() override;

	SLATE_API void SetDefaultTextStyle(FTextBlockStyle InDefaultTextStyle);
	SLATE_API const FTextBlockStyle& GetDefaultTextStyle() const;

	/** The overflow policy in effect: the override if one is set, else the default text style's. */
	inline ETextOverflowPolicy GetOverflowPolicy() const { return TextOverflowPolicyOverride.Get(DefaultTextStyle.OverflowPolicy); }

	SLATE_API void SetIsPassword(const TAttribute<bool>& InIsPassword);

	/** Sets the delegate that is Called when all font faces for the text have finished loading asynchronously. */
	SLATE_API void SetOnAllFontFacesFinishLoading(const FSimpleDelegate& InAllFontFacesFinishLoading);

	/** Gets the paint policy to be used for text if the font faces are still async loading. */
	SLATE_API EFontFacesLoadingPaintPolicy GetFontFacesLoadingPaintPolicy() const;

	/** Sets the paint policy to use for text if the font faces are still async loading. */
	SLATE_API void SetFontFacesLoadingPaintPolicy(EFontFacesLoadingPaintPolicy InFontFacesLoadingPaintPolicy);

protected:
	SLATE_API FSlateTextLayout(SWidget* InOwner, FTextBlockStyle InDefaultTextStyle, bool bInLazyViewGeneration = false);

	SLATE_API virtual void BeginLayout() override;

	SLATE_API virtual void EndLineLayout(FLineModel& LineModel) override;

	SLATE_API virtual void OnLineRemoved(FLineModel& LineModel) override;

	SLATE_API virtual int32 OnPaintHighlights(const FPaintArgs& Args, const FTextLayout::FLineView& LineView, const TArray<FLineViewHighlight>& Highlights, const FTextBlockStyle& DefaultTextStyle, const FGeometry& AllottedGeometry, const FSlateRect& ClippingRect, FSlateWindowElementList& OutDrawElements, const int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const;

	SLATE_API virtual void AggregateChildren();

	SLATE_API virtual TSharedRef<IRun> CreateDefaultTextRun(const TSharedRef<FString>& NewText, const FTextRange& NewRange) const override;

	virtual void HandleAllFontFacesFinishLoading() override;

	/** Calls the given Function for each SWidget child of every run in LineModel. */
	void ForEachLineModelWidget(const FLineModel& LineModel, TFunction<void(const TSharedRef<SWidget>&)> Function);

protected:
	/** Default style used by the TextLayout */
	FTextBlockStyle DefaultTextStyle;

private:

	TSlotlessChildren< SWidget > Children;

	/** This this layout displaying a password? */
	TAttribute<bool> bIsPassword;

	/** The paint policy to use for the text layout if any of the font faces are still async loading. */
	EFontFacesLoadingPaintPolicy FontFacesLoadingPaintPolicy;
	friend class FSlateTextLayoutFactory;
};
