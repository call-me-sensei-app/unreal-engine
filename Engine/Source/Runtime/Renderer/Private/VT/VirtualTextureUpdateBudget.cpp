// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VT/VirtualTextureUpdateBudget.h"

#include "Algo/Sort.h"
#include "Containers/Array.h"
#include "Math/UnrealMathUtility.h"

namespace UE::VirtualTextureUpdate
{
	float SmoothValue(float InCurrent, float InSample, bool bInHasCurrent)
	{
		if (!bInHasCurrent)
		{
			return InSample;
		}
		return InCurrent + (InSample - InCurrent) * BudgetSmoothingWeight;
	}

	float ComputeUpdateWindow(TConstArrayView<float> InIntervals, float InCapSeconds)
	{
		if (InCapSeconds <= 0.0f)
		{
			return 0.0f;
		}
		if (InIntervals.Num() < UpdateWindowHistorySize)
		{
			return InCapSeconds;
		}

		TArray<float, TInlineAllocator<UpdateWindowHistorySize>> Sorted(InIntervals);
		Algo::Sort(Sorted);
		return FMath::Clamp(Sorted[UpdateWindowPercentileIndex], InCapSeconds * UpdateWindowFloorFraction, InCapSeconds);
	}

	double ComputeGatherLoadRequestEnd(double InWindowEndSeconds, double InGatherEndSeconds, bool bInHasPlaybackPages)
	{
		if (InWindowEndSeconds <= 0.0 || bInHasPlaybackPages)
		{
			return 0.0;
		}
		return InGatherEndSeconds;
	}

	float ComputeSubmitReserve(float InSmoothedEssentialSeconds, float InWindowSeconds)
	{
		return FMath::Clamp(InSmoothedEssentialSeconds, 0.0f, InWindowSeconds * SubmitReserveMaxFraction);
	}

	void FUpdateBudgetState::AddInterval(float InSeconds)
	{
		Intervals[NextInterval] = InSeconds;
		NextInterval = (NextInterval + 1) % UpdateWindowHistorySize;
		NumIntervals = FMath::Min(NumIntervals + 1, UpdateWindowHistorySize);
	}

	TConstArrayView<float> FUpdateBudgetState::GetIntervals() const
	{
		return TConstArrayView<float>(Intervals, NumIntervals);
	}
}
