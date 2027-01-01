// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "CoreTypes.h"

/** Budget of the virtual texture update: the time window of the update task. Pure math and cross frame state. */
namespace UE::VirtualTextureUpdate
{
	inline constexpr int32 UpdateWindowHistorySize = 32;
	/**
	 * Index into the sorted history: the 16th smallest of 32 is the median. The 10th percentile left the task too little time on CitySample PS5
	 * (streaming production halved), the median accepts a short render thread wait in half of the frames.
	 */
	inline constexpr int32 UpdateWindowPercentileIndex = 15;
	/** The window never drops below this fraction of the cap, so streaming keeps going when the render thread is light. */
	inline constexpr float UpdateWindowFloorFraction = 0.25f;
	/** Gather always leaves at least half of the window to submit at most, see ComputeSubmitReserve. */
	inline constexpr float SubmitReserveMaxFraction = 0.5f;
	inline constexpr float BudgetSmoothingWeight = 0.125f;

	/** Exponential moving average. The first sample is taken as is. */
	float SmoothValue(float InCurrent, float InSample, bool bInHasCurrent);

	/** Seconds the update task may use. InCapSeconds until the history holds UpdateWindowHistorySize samples, 0 for a cap of 0. */
	float ComputeUpdateWindow(TConstArrayView<float> InIntervals, float InCapSeconds);

	/**
	 * FPlatformTime::Seconds() after which the feedback gather stops making load requests, 0 for no cut. Pages from recorded playback are not
	 * requested again by later feedback, so a gather that holds them is never cut.
	 */
	double ComputeGatherLoadRequestEnd(double InWindowEndSeconds, double InGatherEndSeconds, bool bInHasPlaybackPages);

	/** Seconds kept back from the gather for submit: the smoothed essential time, at most SubmitReserveMaxFraction of the window. */
	float ComputeSubmitReserve(float InSmoothedEssentialSeconds, float InWindowSeconds);

	/**
	 * Cross frame state of the update budget, for the main view family. The render thread adds the intervals and reads the state when it launches
	 * the update. The update task writes the submit time, which the render thread only reads after it has waited for the task.
	 */
	struct FUpdateBudgetState
	{
		float Intervals[UpdateWindowHistorySize] = {};
		int32 NumIntervals = 0;
		int32 NextInterval = 0;
		float SubmitEssentialSeconds = 0.0f;
		bool bHasSubmitEssentialSeconds = false;

		void AddInterval(float InSeconds);
		TConstArrayView<float> GetIntervals() const;
	};
}
