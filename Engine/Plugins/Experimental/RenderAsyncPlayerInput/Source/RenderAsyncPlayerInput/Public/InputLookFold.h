// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Math/Rotator.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector2D.h"

/**
 * Experimental: the rule that turns look input into a view direction, as one pure function.
 * This API can change or be removed in a future release.
 *
 * The game thread calls Fold on the look input it consumed this frame. Code that shows the view ahead of the game
 * thread (a render-side look prediction) calls the same function on the input after that, from the state, policy and
 * cut the game published. Because both sides run the same rule on the same samples, the predicted view is the view
 * the game thread makes when it consumes that input. Where the two sides do not have the same samples (an input event
 * that reached one side late, a modifier whose value depends on how often it is evaluated) the prediction is off by
 * that input until the next published state replaces it.
 *
 * Everything here is a value type with no engine object access, so any thread can use it.
 */
namespace UE::RenderAsyncPlayerInput::LookFold
{
	/** What the game has made from the look input it consumed. Pitch is in [-180, 180] so that it clamps linearly. */
	struct FLookState
	{
		double YawDegrees = 0.0;
		double PitchDegrees = 0.0;
	};

	/**
	 * How look input turns the view. The game owns it and publishes it with the state. A reader ahead of the game
	 * treats it as plain data: it does not know why a field changed.
	 */
	struct FLookPolicy
	{
		/** For rate samples (a stick): degrees per second at value 1. X turns yaw, Y turns pitch. Signed. */
		FVector2f RateDegreesPerSecond = FVector2f::ZeroVector;

		/** For delta samples (a mouse): degrees per unit of value. X turns yaw, Y turns pitch. Signed. */
		FVector2f DegreesPerCount = FVector2f::ZeroVector;

		float PitchMinDegrees = -89.9f;
		float PitchMaxDegrees = 89.9f;

		/** The game's time dilation for look. Scales the time a rate sample is held, not delta samples. */
		float TimeScale = 1.0f;

		/** Gameplay scale on all look input. 0 blocks look input. Only the game changes it, between folds. */
		float InputScale = 1.0f;

		/**
		 * The player's own block on look input. An ELookSampleKind::ToggleBlock sample flips it at its place in the
		 * input, so Fold changes it on both sides at the same sample.
		 */
		bool bBlockedByInput = false;

		bool operator==(const FLookPolicy& Other) const = default;
	};

	/** The look state of a control rotation: its yaw as it is, its pitch brought into [-180, 180]. */
	inline FLookState MakeLookState(const FRotator& ControlRotation)
	{
		FLookState State;
		State.YawDegrees = ControlRotation.Yaw;
		State.PitchDegrees = FRotator::NormalizeAxis(ControlRotation.Pitch);
		return State;
	}

	/** The state and the policy that produced it. The game publishes them together, and Fold advances them together. */
	struct FLookCamera
	{
		FLookState State;
		FLookPolicy Policy;
	};

	enum class ELookSampleKind : uint8
	{
		/** A rate that holds until the next rate sample (a stick). */
		Rate,

		/** A one-time delta (a mouse). */
		Delta,

		/** A press that flips FLookPolicy::bBlockedByInput. Its value is not used. */
		ToggleBlock,
	};

	/** One evaluated look sample: an input action's value after its modifiers, at the time of the input event. */
	struct FLookSample
	{
		/** FPlatformTime::Cycles64 of the input event that produced the value. */
		uint64 TimestampCycles = 0;

		FVector2f Value = FVector2f::ZeroVector;

		ELookSampleKind Kind = ELookSampleKind::Rate;
	};

	/**
	 * Where in the input a published state stands. The game publishes it in the same tick as the state and the
	 * policy: a cut from one tick with a state from another counts some input twice or not at all.
	 */
	struct FLookCut
	{
		/** FPlatformTime::Cycles64 the state stands at: held rates are applied up to here. 0 when there is no cut yet. */
		uint64 Cycles = 0;

		/**
		 * How many samples the state includes, counted from the first sample of the list. The count identifies the
		 * samples by their place in the list and not by their timestamp. Thus a sample that arrives after the cut
		 * stays pending, also when its timestamp is older than a sample the state includes.
		 */
		int32 NumSamplesIncluded = 0;

		/** The rate value in effect at Cycles: the last rate sample the state includes. */
		FVector2f HeldRate = FVector2f::ZeroVector;

		bool IsValid() const
		{
			return Cycles != 0;
		}
	};

	/** The stretch of time one Fold call covers. */
	struct FLookSpan
	{
		/** Where the state stands: the end of the span that produced it. */
		uint64 BeginCycles = 0;

		/** Where the result stands. */
		uint64 EndCycles = 0;

		/** FPlatformTime::GetSecondsPerCycle64(). Passed in so that Fold reads no clock. */
		double SecondsPerCycle = 0.0;

		/** The rate value in effect at BeginCycles: the last rate sample at or before it. */
		FVector2f HeldRateAtBegin = FVector2f::ZeroVector;
	};

	/** The span that continues from a cut to EndCycles. */
	inline FLookSpan MakeSpanAfterCut(const FLookCut& Cut, uint64 EndCycles, double SecondsPerCycle)
	{
		FLookSpan Span;
		Span.BeginCycles = Cut.Cycles;
		Span.EndCycles = FMath::Max(Cut.Cycles, EndCycles);
		Span.SecondsPerCycle = SecondsPerCycle;
		Span.HeldRateAtBegin = Cut.HeldRate;
		return Span;
	}

	/** How many samples at the start of Samples are stamped at or before TimestampCycles. */
	inline int32 GetNumSamplesThrough(TConstArrayView<FLookSample> Samples, uint64 TimestampCycles)
	{
		int32 Num = 0;
		while (Num < Samples.Num() && Samples[Num].TimestampCycles <= TimestampCycles)
		{
			++Num;
		}
		return Num;
	}

	/**
	 * The cut a state stands at after Fold(Camera, Samples, Span), when PreviousCut is the cut it stood at before
	 * and Samples is GetSamplesAfterCut for PreviousCut.
	 */
	inline FLookCut MakeCutAfterFold(const FLookCut& PreviousCut, TConstArrayView<FLookSample> Samples, const FLookSpan& Span)
	{
		const int32 NumSamplesFolded = GetNumSamplesThrough(Samples, Span.EndCycles);

		FLookCut Cut;
		Cut.Cycles = Span.EndCycles;
		Cut.NumSamplesIncluded = PreviousCut.NumSamplesIncluded + NumSamplesFolded;
		Cut.HeldRate = Span.HeldRateAtBegin;
		for (const FLookSample& Sample : Samples.Left(NumSamplesFolded))
		{
			if (Sample.Kind == ELookSampleKind::Rate)
			{
				Cut.HeldRate = Sample.Value;
			}
		}
		return Cut;
	}

	/**
	 * The part of Samples that a state at Cut does not include. Samples is the full list in arrival order, from the
	 * same first sample as the list that made the cut. The caller adds a new sample at the end of the list.
	 */
	inline TConstArrayView<FLookSample> GetSamplesAfterCut(TConstArrayView<FLookSample> Samples, const FLookCut& Cut)
	{
		return Samples.RightChop(Cut.NumSamplesIncluded);
	}

	/**
	 * Folds the samples onto the camera, in order, over the span. A rate value turns the view for as long as it is
	 * held: from its sample's timestamp to the next rate sample's timestamp, or to Span.EndCycles. A delta sample
	 * turns the view once, and a ToggleBlock sample flips the policy's input block, each at its place in the list.
	 * While the policy blocks look input (bBlockedByInput, or InputScale 0) nothing turns the view. The pitch clamps
	 * before and after every step that turns the view, so the result does not depend on how the samples are split
	 * into calls:
	 *
	 *     Fold(Fold(Camera, A, SpanA), B, SpanB) == Fold(Camera, A + B, SpanAB)
	 *
	 * when SpanB begins where SpanA ends and carries the rate that A leaves held (see MakeCutAfterFold). Delta and
	 * ToggleBlock samples make this exact. A held rate that the split cuts in two gives v*dt1 + v*dt2 against
	 * v*(dt1 + dt2), which differ by floating point rounding only (less than 1e-9 degrees over a second of input).
	 *
	 * Samples must be in arrival order, which is timestamp order unless a sample arrives late. A sample stamped
	 * before the time the fold stands at applies at that time: it is an event that arrived too late for its own
	 * time. Fold stops at the first sample stamped after Span.EndCycles and ignores that sample and all after it.
	 *
	 * Pure: no globals, no clock, no object access.
	 */
	[[nodiscard]] inline FLookCamera Fold(FLookCamera Camera, TConstArrayView<FLookSample> Samples, const FLookSpan& Span)
	{
		FLookState& State = Camera.State;
		FLookPolicy& Policy = Camera.Policy;

		const double RateSecondsScale = Span.SecondsPerCycle * double(Policy.TimeScale) * double(Policy.InputScale);
		FVector2f HeldRate = Span.HeldRateAtBegin;
		uint64 CursorCycles = Span.BeginCycles;

		const auto Turn = [&State, &Policy](double YawDegrees, double PitchDegrees)
		{
			// A step that turns nothing leaves the state as it is, also a pitch outside the limits: input clamps the
			// pitch, the absence of input does not.
			if (!Policy.bBlockedByInput && Policy.InputScale != 0.0f && (YawDegrees != 0.0 || PitchDegrees != 0.0))
			{
				// The turn starts from a pitch in the limits. If it started from a pitch outside the limits, the
				// result would depend on how the caller splits a held rate.
				const double PitchMin = double(Policy.PitchMinDegrees);
				const double PitchMax = double(Policy.PitchMaxDegrees);
				State.YawDegrees += YawDegrees;
				State.PitchDegrees = FMath::Clamp(FMath::Clamp(State.PitchDegrees, PitchMin, PitchMax) + PitchDegrees, PitchMin, PitchMax);
			}
		};

		const auto HoldUntil = [&CursorCycles, &HeldRate, &Policy, &Turn, RateSecondsScale](uint64 UntilCycles)
		{
			if (UntilCycles > CursorCycles)
			{
				const double Seconds = double(UntilCycles - CursorCycles) * RateSecondsScale;
				Turn(double(HeldRate.X) * double(Policy.RateDegreesPerSecond.X) * Seconds, double(HeldRate.Y) * double(Policy.RateDegreesPerSecond.Y) * Seconds);
				CursorCycles = UntilCycles;
			}
		};

		for (const FLookSample& Sample : Samples)
		{
			if (Sample.TimestampCycles > Span.EndCycles)
			{
				break;
			}

			HoldUntil(Sample.TimestampCycles);
			switch (Sample.Kind)
			{
			case ELookSampleKind::Rate:
				HeldRate = Sample.Value;
				break;
			case ELookSampleKind::Delta:
				Turn(double(Sample.Value.X) * double(Policy.DegreesPerCount.X) * double(Policy.InputScale), double(Sample.Value.Y) * double(Policy.DegreesPerCount.Y) * double(Policy.InputScale));
				break;
			case ELookSampleKind::ToggleBlock:
				Policy.bBlockedByInput = !Policy.bBlockedByInput;
				break;
			}
		}

		HoldUntil(Span.EndCycles);
		return Camera;
	}
}
