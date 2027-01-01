// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Framework/Text/SlateTextLayout.h"
#include "Framework/Text/SlateAsyncFontLoadingTypes.h"
#include "Rendering/DrawElements.h"
#include "Fonts/FontCache.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Text/ILayoutBlock.h"
#include "Framework/Text/ISlateRun.h"
#include "Framework/Text/ISlateRunRenderer.h"
#include "Framework/Text/ISlateLineHighlighter.h"
#include "Framework/Text/SlateTextRun.h"
#include "Framework/Text/SlateTextUtils.h"
#include "Framework/Text/SlatePasswordRun.h"
#include "Trace/SlateMemoryTags.h"

TSharedRef< FSlateTextLayout > FSlateTextLayout::Create(SWidget* InOwner, FTextBlockStyle InDefaultTextStyle, bool bInLazyViewGeneration)
{
	LLM_SCOPE_BYTAG(UI_Text);
	TSharedRef< FSlateTextLayout > Layout = MakeShareable( new FSlateTextLayout(InOwner, MoveTemp(InDefaultTextStyle), bInLazyViewGeneration) );
	Layout->AggregateChildren();

	return Layout;
}

FSlateTextLayout::FSlateTextLayout(SWidget* InOwner, FTextBlockStyle InDefaultTextStyle, bool bInLazyViewGeneration)
	: FTextLayout(bInLazyViewGeneration)
	, DefaultTextStyle(MoveTemp(InDefaultTextStyle))
	, Children(InOwner, false)
	, bIsPassword(false)
	, FontFacesLoadingPaintPolicy(EFontFacesLoadingPaintPolicy::DoNotPaint)
{

}

FChildren* FSlateTextLayout::GetChildren()
{
	return &Children;
}

void FSlateTextLayout::ArrangeChildren( const FGeometry& AllottedGeometry, FArrangedChildren& ArrangedChildren ) const
{
	const float InverseScale = Inverse(AllottedGeometry.Scale);
	for (int32 LineIndex = 0; LineIndex < LineViews.Num(); LineIndex++)
	{
		const FLineView& LineView = LineViews[ LineIndex ];
		const FVector2f LineDisplayOffset(GetLineViewHorizontalDisplayOffset(LineView), GetVerticalDisplayOffset());
		// We need to adjust the geometry to handle margin and scrolling
		const FGeometry LineAdjustedGeometry = AllottedGeometry.MakeChild(AllottedGeometry.GetLocalSize() - LineDisplayOffset,
			FSlateLayoutTransform(LineDisplayOffset * InverseScale));
		for (int32 BlockIndex = 0; BlockIndex < LineView.Blocks.Num(); BlockIndex++)
		{
			const TSharedRef< ILayoutBlock > Block = LineView.Blocks[ BlockIndex ];
			const TSharedRef< ISlateRun > Run = StaticCastSharedRef< ISlateRun >( Block->GetRun() );
			Run->ArrangeChildren( Block, LineAdjustedGeometry, ArrangedChildren );
		}
	}
}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)

int32 GShowTextDebugging = 0;
static FAutoConsoleVariableRef CVarSlateShowTextDebugging(TEXT("Slate.ShowTextDebugging"), GShowTextDebugging, TEXT("Show debugging painting for text rendering."), ECVF_Default);

#endif

int32 FSlateTextLayout::OnPaint( const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect, FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled ) const
{
	// The layout pass would have already started shaping all of the text in this text layout and caching the shaped text as part of measurement 
	// We should know by this point whether any of the text runs are waiting on a font to load
	if (AreAnyFontFacesLoading())
	{
		if (GetFontFacesLoadingPaintPolicy() == EFontFacesLoadingPaintPolicy::DoNotPaint)
		{
			return LayerId;
		}
	}

	const ESlateDrawEffect DrawEffects = bParentEnabled ? ESlateDrawEffect::None : ESlateDrawEffect::DisabledEffect;

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	FLinearColor BlockDebugHue( 0, 1.0f, 1.0f, 0.5 );
#endif

	// The block size and offset values are pre-scaled, so we need to account for that when converting the block offsets into paint geometry
	const float InverseScale = Inverse(AllottedGeometry.Scale);
	const float VerticalDisplayOffset = GetVerticalDisplayOffset();

	int32 HighestLayerId = LayerId;

	auto IsAtLeastPartiallyVisible = [&AllottedGeometry, &InverseScale, &MyCullingRect](FVector2f Offset, FVector2f Size)
	{
		// Is this line visible?  This checks if the culling rect, which represents the AABB around the last clipping rect, intersects the 
		// line of text, this requires that we get the text line into render space.
		// TODO perhaps save off this line view rect during text layout?
		const FVector2f LocalLineOffset = Offset * InverseScale;
		FSlateRect Rect(AllottedGeometry.GetRenderBoundingRect(FSlateRect(LocalLineOffset, LocalLineOffset + (Size * InverseScale))));

		return FSlateRect::DoRectanglesIntersect(Rect, MyCullingRect);
	};

	auto IsFullyVisibleOnVerticalAxis = [&AllottedGeometry, &InverseScale, &MyCullingRect](float OffsetY, FVector2f Size)
	{
		const FVector2f LocalLineOffset = FVector2f(0.f, OffsetY) * InverseScale;
		FSlateRect Rect(AllottedGeometry.GetRenderBoundingRect(FSlateRect(LocalLineOffset, LocalLineOffset + (Size * InverseScale))));

		//Clamp on the horizontal axis because we care only about vertical one.
		Rect.Left = MyCullingRect.Left;
		Rect.Right = MyCullingRect.Right;
		return FSlateRect::IsRectangleContained(MyCullingRect, Rect);
	};


	const ETextOverflowPolicy OverflowPolicy = GetOverflowPolicy();
	const bool bIsMultiline = LineViews.Num() > 1;

	int32 LineToDisplayNum = LineViews.Num();
	int32 LastLineIndexToDisplay = 0;
	if (bIsMultiline)
	{
		if (OverflowPolicy == ETextOverflowPolicy::MultilineEllipsis)
		{
			for (int32 LineIndex = 0; LineIndex < LineViews.Num(); ++LineIndex)
			{	//Depending on their length, some lines can be invisible, but following ones could be visible, so we have to parse all of them to get the real last one.
				if (IsFullyVisibleOnVerticalAxis(LineViews[LineIndex].OffsetY + VerticalDisplayOffset, LineViews[LineIndex].Size))
				{
					LastLineIndexToDisplay = LineIndex;
				}
			}
			LineToDisplayNum = LastLineIndexToDisplay + 1;
		}
		else if (OverflowPolicy == ETextOverflowPolicy::Ellipsis)
		{
			for (int32 LineIndex = 0; LineIndex < LineViews.Num(); ++LineIndex)
			{	//Depending on their length, some lines can be invisible, but following ones could be visible, so we have to parse all of them to get the real last one.
				const FVector2f RealOffset(GetLineViewHorizontalDisplayOffset(LineViews[LineIndex]), LineViews[LineIndex].OffsetY + VerticalDisplayOffset);
				if (IsAtLeastPartiallyVisible(RealOffset, LineViews[LineIndex].Size))
				{
					LastLineIndexToDisplay = LineIndex;
				}
			}
			LineToDisplayNum = LastLineIndexToDisplay + 1;
		}
		else
		{
			LastLineIndexToDisplay = LineToDisplayNum - 1;
		}
	}

	for (int32 LineIndex = 0; LineIndex < LineToDisplayNum; ++LineIndex)
	{
		const FTextLayout::FLineView& LineView = LineViews[LineIndex];
		ETextOverflowPolicy LineOverflowPolicy = OverflowPolicy;
		ETextOverflowDirection LineOverflowDirection = ETextOverflowDirection::NoOverflow;

		const FVector2f LineDisplayOffset(GetLineViewHorizontalDisplayOffset(LineView), VerticalDisplayOffset);
		if (!IsAtLeastPartiallyVisible(LineDisplayOffset + FVector2f(0.f, LineView.OffsetY), LineView.Size))
		{
			continue;
		}
		const FGeometry LineAdjustedGeometry = AllottedGeometry.MakeChild(AllottedGeometry.GetLocalSize() - LineDisplayOffset,
			FSlateLayoutTransform(LineDisplayOffset * InverseScale));

		// Render any underlays for this line
		const int32 HighestUnderlayLayerId = OnPaintHighlights( Args, LineView, LineView.UnderlayHighlights, DefaultTextStyle, AllottedGeometry, MyCullingRect, OutDrawElements, LayerId, InWidgetStyle, bParentEnabled );

		const int32 BlockDebugLayer = HighestUnderlayLayerId;
		const int32 TextLayer = BlockDebugLayer + 1;
		int32 HighestBlockLayerId = TextLayer;

		bool bIsLastVisibleLine = false;
		bool bIsNextLineClipped = false;
		if (SlateTextUtils::IsEllipsisPolicy(LineOverflowPolicy))
		{
			// Middle Ellipsis currently do not support multiline
			if (bIsMultiline)
			{
				if (LineOverflowPolicy != ETextOverflowPolicy::MiddleEllipsis)
				{
					bIsLastVisibleLine = LineIndex == LastLineIndexToDisplay;
					bIsNextLineClipped = LineViews.IsValidIndex(LineIndex + 1) ? bIsLastVisibleLine : false;

					//When wrapping/multiline text, we have to use the reading direction of the text, not the justification.
					LineOverflowDirection = LineView.TextBaseDirection == TextBiDi::ETextDirection::LeftToRight ? ETextOverflowDirection::LeftToRight : ETextOverflowDirection::RightToLeft;
				}
			}
			else
			{
				bIsLastVisibleLine = true;
				const ETextJustify::Type VisualJustification = CalculateLineViewVisualJustification(LineView);
				if (VisualJustification == ETextJustify::Center)
				{
					// A centered line has no aligned edge, so like wrapping/multiline text it uses the reading direction of the text.
					LineOverflowDirection = LineView.TextBaseDirection == TextBiDi::ETextDirection::LeftToRight ? ETextOverflowDirection::LeftToRight : ETextOverflowDirection::RightToLeft;
				}
				else
				{
					LineOverflowDirection = VisualJustification == ETextJustify::Left ? ETextOverflowDirection::LeftToRight : ETextOverflowDirection::RightToLeft;
				}
			}
		}

		int32 LastVisibleBlockIndex = -1;
		int32 NextBlockOffset = 0;
		if (bIsLastVisibleLine)
		{
			int32 StartValue = 0;
			int32 EndValue = 0;
			if (LineOverflowDirection == ETextOverflowDirection::LeftToRight)
			{
				EndValue = LineView.Blocks.Num();
				NextBlockOffset = 1;
			}
			else if (LineOverflowDirection == ETextOverflowDirection::RightToLeft)
			{
				StartValue = LineView.Blocks.Num() - 1;
				EndValue = -1;
				NextBlockOffset = -1;
			}

			for (int32 BlockIndex = StartValue; BlockIndex != EndValue; BlockIndex += NextBlockOffset)
			{	//Depending on their position, some blocks can be invisible, but a following one could be visible, so we have to parse all of them.
				const TSharedRef< ILayoutBlock >& Block = LineView.Blocks[BlockIndex];
				if (IsAtLeastPartiallyVisible(Block->GetLocation() + LineDisplayOffset, Block->GetBlockSize()))
				{
					LastVisibleBlockIndex = BlockIndex;
				}
			}
		}
		else
		{
			LineOverflowDirection = ETextOverflowDirection::NoOverflow;
			LineOverflowPolicy = ETextOverflowPolicy::Clip;
		}

		// Render every block for this line
		for (int32 BlockIndex = 0; BlockIndex < LineView.Blocks.Num(); ++BlockIndex)
		{
			const TSharedRef< ILayoutBlock >& Block = LineView.Blocks[BlockIndex];
			if (!IsAtLeastPartiallyVisible(Block->GetLocation() + LineDisplayOffset, Block->GetBlockSize()))
			{
				continue;
			}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
			if ( GShowTextDebugging)
			{
				BlockDebugHue.R += 50.0f;

				FSlateDrawElement::MakeBox(
					OutDrawElements, 
					BlockDebugLayer,
					LineAdjustedGeometry.ToPaintGeometry(TransformVector(InverseScale, Block->GetBlockSize()), FSlateLayoutTransform(TransformPoint(InverseScale, Block->GetLocation()))),
					&DefaultTextStyle.HighlightShape,
					DrawEffects,
					InWidgetStyle.GetColorAndOpacityTint() * BlockDebugHue.HSVToLinearRGB()
					);
			}
#endif

			FTextArgs TextArgs(LineView, Block, DefaultTextStyle, LineOverflowPolicy, LineOverflowDirection);
			TextArgs.bIsLastVisibleBlock = bIsLastVisibleLine && BlockIndex == LastVisibleBlockIndex;
			TextArgs.bIsNextBlockClipped = bIsNextLineClipped && (LineView.Blocks.IsValidIndex(BlockIndex + NextBlockOffset) ? TextArgs.bIsLastVisibleBlock : true);

			const TSharedRef< ISlateRun > Run = StaticCastSharedRef< ISlateRun >( Block->GetRun() );

			int32 HighestRunLayerId = TextLayer;
			const TSharedPtr< ISlateRunRenderer > RunRenderer = StaticCastSharedPtr< ISlateRunRenderer >( Block->GetRenderer() );
			if ( RunRenderer.IsValid() )
			{
				HighestRunLayerId = RunRenderer->OnPaint( Args, LineView, Run, Block, DefaultTextStyle, LineAdjustedGeometry, MyCullingRect, OutDrawElements, TextLayer, InWidgetStyle, bParentEnabled );
			}
			else
			{
				HighestRunLayerId = Run->OnPaint( Args, TextArgs, LineAdjustedGeometry, MyCullingRect, OutDrawElements, TextLayer, InWidgetStyle, bParentEnabled );
			}

			HighestBlockLayerId = FMath::Max( HighestBlockLayerId, HighestRunLayerId );
		}

		// Render any overlays for this line
		const int32 HighestOverlayLayerId = OnPaintHighlights(Args, LineView, LineView.OverlayHighlights, DefaultTextStyle, AllottedGeometry, MyCullingRect, OutDrawElements, HighestBlockLayerId, InWidgetStyle, bParentEnabled);
		HighestLayerId = FMath::Max(HighestLayerId, HighestOverlayLayerId);
	}

	return HighestLayerId;
}

void FSlateTextLayout::UpdateLayout()
{
	// Our goal here is to keep the same line in view after rebuilding, so we need to save some data
	struct FPreviousData
	{
		int32 FirstVisibleLineModelIndex;
		// The index of the first visible line in all the LineViews making the same LineModel. This will be the line to try to keep into view
		int32 LineViewIndexForModel;
		float FirstVisibleLineViewVerticalOffset;
	};
	TOptional<FPreviousData> PreviousData;

	if (!LineModels.IsEmpty() && !FMath::IsNearlyZero(ScrollOffset.Y))
	{
		const int32 LineModelIndex = FMath::Max( 0, Algo::UpperBoundBy(LineModels, -GetVerticalDisplayOffset(), &FLineModel::EstimatedVerticalOffset) - 1);
		int32 LineViewIndex = EnsureLineViewIsCreatedForLineModel(LineModelIndex, INDEX_NONE);

		int32 LineViewIndexForModel = -1;
		// Find the first LineView of this model that was at least partially visible
		for (; LineViewIndex < LineViews.Num(); ++LineViewIndex)
		{
			const FLineView& LineView = LineViews[LineViewIndex];

			if (LineView.ModelIndex != LineModelIndex)
			{
				break;
			}
			++LineViewIndexForModel;

			if (LineView.GetBottomOffset() + GetVerticalDisplayOffset() > 0.f || LineViewIndex == LineViews.Num()-1) // if this line of text was visible, or if it is the last line, save their position
			{
				// We save the relevant data to be able to reposition the first line in the same position once recreated
				PreviousData = FPreviousData{LineView.ModelIndex, LineViewIndexForModel, LineView.OffsetY};
				break;
			}
		}
	}

	// The actual layout code
	FTextLayout::UpdateLayout();

	// Reposition the scroll offset to restore the saved line to its original visual position
	if (PreviousData.IsSet())
	{
		int32 LineViewIndex = INDEX_NONE;
		int32 LineViewIndexForModel = -1;
		for (FLineViewIterator It = FLineViewIterator::FromFirstViewOfLineModelIndex(*this, PreviousData->FirstVisibleLineModelIndex); It; ++It)
		{
			++LineViewIndexForModel;
			if (It->ModelIndex != PreviousData->FirstVisibleLineModelIndex || LineViewIndexForModel == PreviousData->LineViewIndexForModel)
			{
				LineViewIndex = It.GetLineViewIndex();
				break;
			}
		}
		if (!LineViews.IsValidIndex(LineViewIndex)) // if none were found, put the last line in this position
		{
			LineViewIndex = LineViews.Num() - 1;
		}
		const float VerticalOffset = -LineViews[LineViewIndex].OffsetY + PreviousData->FirstVisibleLineViewVerticalOffset;
		if (!FMath::IsNearlyZero(VerticalOffset))
		{
			ScrollOffset.Y -= VerticalOffset;
		}

		// The code above does not handle the case where we might not fully fill the textbox area, and need to move
		// everything down, or everything up. SlateEditableTextLayout handles this on tick.
	}
}

int32 FSlateTextLayout::OnPaintHighlights( const FPaintArgs& Args, const FTextLayout::FLineView& LineView, const TArray<FLineViewHighlight>& Highlights, const FTextBlockStyle& InDefaultTextStyle, const FGeometry& AllottedGeometry, const FSlateRect& CullingRect, FSlateWindowElementList& OutDrawElements, const int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled ) const
{
	int32 CurrentLayerId = LayerId;

	// Highlight offsets are stored as content-space positions relative to the line start (no scroll, margin, or justification).
	const float LineHorizontalDisplayOffset = GetLineViewHorizontalDisplayOffset(LineView);

	for (const FLineViewHighlight& Highlight : Highlights)
	{
		const TSharedPtr< ISlateLineHighlighter > LineHighlighter = StaticCastSharedPtr< ISlateLineHighlighter >( Highlight.Highlighter );
		if (LineHighlighter.IsValid())
		{
			const FVector2D AdjustedOffset( Highlight.Offset.X + LineHorizontalDisplayOffset, Highlight.Offset.Y + LineView.OffsetY + GetVerticalDisplayOffset() );
			CurrentLayerId = LineHighlighter->OnPaint( Args, LineView, AdjustedOffset, Highlight.Width, InDefaultTextStyle, AllottedGeometry, CullingRect, OutDrawElements, CurrentLayerId, InWidgetStyle, bParentEnabled );
		}
	}

	return CurrentLayerId;
}

void FSlateTextLayout::BeginLayout()
{
	// Clear widget children before re-layout; EndLineLayout repopulates them as lines are generated
	Children.Empty();
	FTextLayout::BeginLayout();
}

void FSlateTextLayout::EndLayout()
{
	FTextLayout::EndLayout();
	// Children are already populated incrementally via EndLineLayout; just notify the widget to re-arrange
	Children.GetOwner().Invalidate(EInvalidateWidgetReason::Layout);
}

void FSlateTextLayout::SetDefaultTextStyle(FTextBlockStyle InDefaultTextStyle)
{
	DefaultTextStyle = MoveTemp(InDefaultTextStyle);
}

const FTextBlockStyle& FSlateTextLayout::GetDefaultTextStyle() const
{
	return DefaultTextStyle;
}

void FSlateTextLayout::SetIsPassword(const TAttribute<bool>& InIsPassword)
{
	bIsPassword = InIsPassword;
}

void FSlateTextLayout::ForEachLineModelWidget(const FLineModel& LineModel, TFunction<void(const TSharedRef<SWidget>&)> Function)
{
	for (const FRunModel& LineRun : LineModel.Runs)
	{
		const TSharedRef<ISlateRun> SlateRun = StaticCastSharedRef<ISlateRun>(LineRun.GetRun());
		for (const TSharedRef< SWidget >& Child : SlateRun->GetChildren())
		{
			Function(Child);
		}
	}
}

void FSlateTextLayout::AggregateChildren()
{
	Children.Empty();
	const TArray< FLineModel >& LayoutLineModels = GetLineModels();
	for (const FLineModel& LineModel : LayoutLineModels)
	{
		ForEachLineModelWidget(LineModel,
			[this](const TSharedRef<SWidget>& Child)
			{
				Children.Add( Child );
			});
	}

	Children.GetOwner().Invalidate(EInvalidateWidgetReason::Layout);
}

void FSlateTextLayout::EndLineLayout(FLineModel& LineModel)
{
	FTextLayout::EndLineLayout(LineModel);

	ForEachLineModelWidget(LineModel,
		[this](const TSharedRef<SWidget>& Child)
		{
			// Guard against duplicate adds if this line is laid out more than once, if split for example
			if (Children.Find(Child) == INDEX_NONE)
			{
				Children.Add(Child);
			}
		});

	Children.GetOwner().Invalidate(EInvalidateWidgetReason::Layout);
}

void FSlateTextLayout::OnLineRemoved(FLineModel& LineModel)
{
	FTextLayout::OnLineRemoved(LineModel);

	ForEachLineModelWidget(LineModel,
		[this](const TSharedRef<SWidget>& Child)
		{
			Children.Remove( Child );
		});

	Children.GetOwner().Invalidate(EInvalidateWidgetReason::Layout);
}

TSharedRef<IRun> FSlateTextLayout::CreateDefaultTextRun(const TSharedRef<FString>& NewText, const FTextRange& NewRange) const
{
	if (bIsPassword.Get(false))
	{
		return FSlatePasswordRun::Create(FRunInfo(), NewText, DefaultTextStyle, NewRange);
	}
	return FSlateTextRun::Create(FRunInfo(), NewText, DefaultTextStyle, NewRange);
}

void FSlateTextLayout::SetOnAllFontFacesFinishLoading(const FSimpleDelegate& InAllFontFacesFinishLoading)
{
	SWidget& OwnerWidget = Children.GetOwner();
	TSharedPtr< FSlateTextLayoutPendingFontFacesLoadingMetaData> MetaData = OwnerWidget.GetMetaData<FSlateTextLayoutPendingFontFacesLoadingMetaData>();
	if (MetaData)
	{
		MetaData->OnAllFontFacesFinishLoading = InAllFontFacesFinishLoading;
	}
	// No point creating a new metadata and adding it to the widget if the passed in delegate isn't bound 
	else if (InAllFontFacesFinishLoading.IsBound())
	{
		TSharedRef<FSlateTextLayoutPendingFontFacesLoadingMetaData> NewMetaData = MakeShared<FSlateTextLayoutPendingFontFacesLoadingMetaData>();
		NewMetaData->OnAllFontFacesFinishLoading = InAllFontFacesFinishLoading;
		OwnerWidget.AddMetadata(NewMetaData);
	}
}

void FSlateTextLayout::HandleAllFontFacesFinishLoading()
{
	TSharedPtr<FSlateTextLayoutPendingFontFacesLoadingMetaData> MetaData = Children.GetOwner().GetMetaData<FSlateTextLayoutPendingFontFacesLoadingMetaData>();
	if (MetaData)
	{
		MetaData->OnAllFontFacesFinishLoading.ExecuteIfBound();
	}
}

EFontFacesLoadingPaintPolicy FSlateTextLayout::GetFontFacesLoadingPaintPolicy() const
{
	return FontFacesLoadingPaintPolicy;
}

void FSlateTextLayout::SetFontFacesLoadingPaintPolicy(EFontFacesLoadingPaintPolicy InFontFacesLoadingPaintPolicy)
{
	FontFacesLoadingPaintPolicy = InFontFacesLoadingPaintPolicy;
}
