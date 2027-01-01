// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "InputLookFold.h"
#include "Containers/Array.h"
#include "Misc/AutomationTest.h"

namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private
{
	/** One cycle is one microsecond in these tests. */
	constexpr double SecondsPerCycle = 1.0e-6;

	/** The split tolerance the Fold documentation states, in degrees. */
	constexpr double SplitToleranceDegrees = 1.0e-9;

	FLookCamera MakeCamera(double YawDegrees, double PitchDegrees)
	{
		FLookCamera Camera;
		Camera.State.YawDegrees = YawDegrees;
		Camera.State.PitchDegrees = PitchDegrees;
		Camera.Policy.RateDegreesPerSecond = FVector2f(300.0f, 165.0f);
		Camera.Policy.DegreesPerCount = FVector2f(0.07f, -0.07f);
		Camera.Policy.PitchMinDegrees = -89.0f;
		Camera.Policy.PitchMaxDegrees = 89.0f;
		return Camera;
	}

	FLookSample MakeSample(uint64 TimestampCycles, float X, float Y, ELookSampleKind Kind)
	{
		FLookSample Sample;
		Sample.TimestampCycles = TimestampCycles;
		Sample.Value = FVector2f(X, Y);
		Sample.Kind = Kind;
		return Sample;
	}

	FLookSpan MakeSpan(uint64 BeginCycles, uint64 EndCycles, const FVector2f& HeldRateAtBegin = FVector2f::ZeroVector)
	{
		FLookSpan Span;
		Span.BeginCycles = BeginCycles;
		Span.EndCycles = EndCycles;
		Span.SecondsPerCycle = SecondsPerCycle;
		Span.HeldRateAtBegin = HeldRateAtBegin;
		return Span;
	}

	/**
	 * One second of input, a sample every 4 ms: a stick that flicks up past the pitch limit and back while it turns,
	 * mouse deltas in between, and a few presses that block and unblock look.
	 */
	TArray<FLookSample> MakeScript()
	{
		TArray<FLookSample> Samples;
		for (int32 Index = 0; Index < 250; ++Index)
		{
			const uint64 TimestampCycles = uint64(Index) * 4000 + 1000;
			if (Index == 60 || Index == 70 || Index == 150 || Index == 151)
			{
				Samples.Add(MakeSample(TimestampCycles, 1.0f, 0.0f, ELookSampleKind::ToggleBlock));
			}
			else if (Index % 5 == 4)
			{
				Samples.Add(MakeSample(TimestampCycles, float(3 + Index % 7), float((Index % 9) - 4), ELookSampleKind::Delta));
			}
			else
			{
				const float Pitch = Index < 100 ? 1.0f : (Index < 200 ? -0.8f : 0.0f);
				Samples.Add(MakeSample(TimestampCycles, 0.25f + 0.01f * float(Index % 11), Pitch, ELookSampleKind::Rate));
			}
		}
		return Samples;
	}

	/**
	 * Folds the samples over [0, EndCycles] in pieces that end at each of SplitCycles, the way a game thread and the
	 * reader ahead of it do: each piece starts from the cut the piece before it left.
	 */
	FLookCamera FoldInPieces(FLookCamera Camera, TConstArrayView<FLookSample> Samples, TConstArrayView<uint64> SplitCycles, uint64 EndCycles)
	{
		FLookCut Cut;
		const auto FoldPiece = [&Camera, &Samples, &Cut](uint64 PieceEndCycles)
		{
			const TConstArrayView<FLookSample> Pending = GetSamplesAfterCut(Samples, Cut);
			const FLookSpan Span = MakeSpanAfterCut(Cut, PieceEndCycles, SecondsPerCycle);
			Camera = Fold(Camera, Pending, Span);
			Cut = MakeCutAfterFold(Cut, Pending, Span);
		};

		for (const uint64 Split : SplitCycles)
		{
			FoldPiece(Split);
		}
		FoldPiece(EndCycles);
		return Camera;
	}
}

// Rules 3 and 7: however the input is split into game frames and render sub-frames, the fold gives the same view.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldSplitIndependenceTest,
	"Input.LookFold.SplitIndependence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldSplitIndependenceTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	const TArray<FLookSample> Script = MakeScript();
	const uint64 EndCycles = 1'000'000;
	const FLookCamera Start = MakeCamera(10.0, 80.0);

	const FLookCamera Whole = Fold(Start, Script, MakeSpan(0, EndCycles));
	TestTrue(TEXT("The script turns the view"), FMath::Abs(Whole.State.YawDegrees - Start.State.YawDegrees) > 10.0);
	TestTrue(TEXT("The script ends below the pitch limit it reached"), Whole.State.PitchDegrees < double(Start.Policy.PitchMaxDegrees) - 1.0);
	TestFalse(TEXT("The script's block presses come in pairs"), Whole.Policy.bBlockedByInput);

	// Game frames at 30, 60, 144 and 240 per second.
	for (const uint64 FrameCycles : { uint64(33'333), uint64(16'667), uint64(6'944), uint64(4'167) })
	{
		TArray<uint64> Splits;
		for (uint64 Cycles = FrameCycles; Cycles < EndCycles; Cycles += FrameCycles)
		{
			Splits.Add(Cycles);
		}
		const FLookCamera Pieces = FoldInPieces(Start, Script, Splits, EndCycles);
		TestTrue(FString::Printf(TEXT("Frames of %llu us: yaw %.12f equals the whole fold's %.12f"), FrameCycles, Pieces.State.YawDegrees, Whole.State.YawDegrees),
			FMath::IsNearlyEqual(Pieces.State.YawDegrees, Whole.State.YawDegrees, SplitToleranceDegrees));
		TestTrue(FString::Printf(TEXT("Frames of %llu us: pitch %.12f equals the whole fold's %.12f"), FrameCycles, Pieces.State.PitchDegrees, Whole.State.PitchDegrees),
			FMath::IsNearlyEqual(Pieces.State.PitchDegrees, Whole.State.PitchDegrees, SplitToleranceDegrees));
		TestEqual(TEXT("The input block ends the same"), Pieces.Policy.bBlockedByInput, Whole.Policy.bBlockedByInput);
	}

	// An uneven split that cuts between samples, on sample timestamps, and inside the blocked stretches.
	const uint64 UnevenSplits[] = { 1000, 1001, 4999, 5000, 5001, 241'000, 243'000, 400'000, 400'500, 601'000, 605'000, 999'999 };
	const FLookCamera Uneven = FoldInPieces(Start, Script, UnevenSplits, EndCycles);
	TestTrue(TEXT("An uneven split gives the same yaw"), FMath::IsNearlyEqual(Uneven.State.YawDegrees, Whole.State.YawDegrees, SplitToleranceDegrees));
	TestTrue(TEXT("An uneven split gives the same pitch"), FMath::IsNearlyEqual(Uneven.State.PitchDegrees, Whole.State.PitchDegrees, SplitToleranceDegrees));
	return true;
}

// Rule 7: the pitch clamps after each step. A sum that is clamped once gives another result, and one that depends on the split.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldClampPerSampleTest,
	"Input.LookFold.ClampPerSample",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldClampPerSampleTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	FLookCamera Start = MakeCamera(0.0, 80.0);
	Start.Policy.DegreesPerCount = FVector2f(1.0f, 1.0f);

	// Up 30 degrees (clamped at 89), then down 30: 59, not the 80 a summed delta gives.
	const FLookSample UpThenDown[] = { MakeSample(100, 0.0f, 30.0f, ELookSampleKind::Delta), MakeSample(200, 0.0f, -30.0f, ELookSampleKind::Delta) };
	const FLookCamera Whole = Fold(Start, UpThenDown, MakeSpan(0, 300));
	TestEqual(TEXT("Delta samples clamp one by one"), Whole.State.PitchDegrees, 59.0);

	const FLookCamera First = Fold(Start, MakeArrayView(UpThenDown, 1), MakeSpan(0, 150));
	TestEqual(TEXT("The first piece stops at the limit"), First.State.PitchDegrees, 89.0);
	const FLookCamera Split = Fold(First, MakeArrayView(UpThenDown + 1, 1), MakeSpan(150, 300));
	TestEqual(TEXT("Split in two calls, the result is the same"), Split.State.PitchDegrees, Whole.State.PitchDegrees);

	// A rate held past the limit, then reversed: the time spent pushing against the limit turns nothing.
	const FLookSample RateUpThenDown[] = { MakeSample(0, 0.0f, 1.0f, ELookSampleKind::Rate), MakeSample(500'000, 0.0f, -1.0f, ELookSampleKind::Rate) };
	const FLookCamera Rate = Fold(Start, RateUpThenDown, MakeSpan(0, 600'000));
	TestTrue(FString::Printf(TEXT("A rate clamps where it reaches the limit (pitch %.6f)"), Rate.State.PitchDegrees), FMath::IsNearlyEqual(Rate.State.PitchDegrees, 89.0 - 16.5, 1.0e-6));

	const FLookCamera RateFirst = Fold(Start, MakeArrayView(RateUpThenDown, 1), MakeSpan(0, 300'000));
	const FLookCamera RateSplit = Fold(RateFirst, MakeArrayView(RateUpThenDown + 1, 1), MakeSpan(300'000, 600'000, FVector2f(0.0f, 1.0f)));
	TestTrue(TEXT("A rate split at the limit gives the same pitch"), FMath::IsNearlyEqual(RateSplit.State.PitchDegrees, Rate.State.PitchDegrees, SplitToleranceDegrees));
	return true;
}

// A pitch that starts outside the limits goes to the limit before the first turn, thus the split does not change the result.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldPitchOutsideLimitsTest,
	"Input.LookFold.SplitIndependenceWithPitchOutsideLimits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldPitchOutsideLimitsTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	// The limit is 89 degrees. The rate is 165 degrees per second down for 0.2 seconds, which is 33 degrees.
	const FLookCamera Start = MakeCamera(0.0, 120.0);
	const FLookSample RateDown[] = { MakeSample(1000, 0.0f, -1.0f, ELookSampleKind::Rate) };

	const FLookCamera Whole = Fold(Start, RateDown, MakeSpan(0, 201'000));
	TestTrue(FString::Printf(TEXT("The turn starts at the limit (pitch %.6f)"), Whole.State.PitchDegrees), FMath::IsNearlyEqual(Whole.State.PitchDegrees, 89.0 - 33.0, 1.0e-6));

	const uint64 Splits[] = { 50'000, 100'000, 150'000 };
	const FLookCamera Pieces = FoldInPieces(Start, RateDown, Splits, 201'000);
	TestTrue(FString::Printf(TEXT("A split gives the same pitch (%.12f and %.12f)"), Pieces.State.PitchDegrees, Whole.State.PitchDegrees),
		FMath::IsNearlyEqual(Pieces.State.PitchDegrees, Whole.State.PitchDegrees, SplitToleranceDegrees));

	// No input does not move a pitch that is outside the limits.
	const FLookCamera Idle = Fold(Start, TConstArrayView<FLookSample>(), MakeSpan(0, 200'000));
	TestEqual(TEXT("No input keeps the pitch"), Idle.State.PitchDegrees, 120.0);
	return true;
}

// Rule 5: the policy is plain data that the fold obeys.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldPolicyTest,
	"Input.LookFold.Policy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldPolicyTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	const TArray<FLookSample> Script = MakeScript();
	const FLookCamera Start = MakeCamera(10.0, 20.0);

	{
		FLookCamera Blocked = Start;
		Blocked.Policy.InputScale = 0.0f;
		const FLookCamera Result = Fold(Blocked, Script, MakeSpan(0, 1'000'000, FVector2f(1.0f, 1.0f)));
		TestEqual(TEXT("InputScale 0 leaves the yaw unchanged"), Result.State.YawDegrees, Start.State.YawDegrees);
		TestEqual(TEXT("InputScale 0 leaves the pitch unchanged"), Result.State.PitchDegrees, Start.State.PitchDegrees);
	}

	{
		const FLookSample Stick[] = { MakeSample(0, 0.5f, 0.0f, ELookSampleKind::Rate) };
		const FLookSample Mouse[] = { MakeSample(0, 100.0f, 0.0f, ELookSampleKind::Delta) };
		FLookCamera Slow = Start;
		Slow.Policy.TimeScale = 0.5f;

		const FLookCamera StickNormal = Fold(Start, Stick, MakeSpan(0, 1'000'000));
		const FLookCamera StickSlow = Fold(Slow, Stick, MakeSpan(0, 1'000'000));
		TestTrue(TEXT("A held rate turns rate * value * seconds"), FMath::IsNearlyEqual(StickNormal.State.YawDegrees - Start.State.YawDegrees, 150.0, 1.0e-6));
		TestTrue(TEXT("TimeScale scales a held rate"), FMath::IsNearlyEqual(StickSlow.State.YawDegrees - Start.State.YawDegrees, 75.0, 1.0e-6));

		const FLookCamera MouseNormal = Fold(Start, Mouse, MakeSpan(0, 1'000'000));
		const FLookCamera MouseSlow = Fold(Slow, Mouse, MakeSpan(0, 1'000'000));
		TestEqual(TEXT("TimeScale does not scale a delta"), MouseSlow.State.YawDegrees, MouseNormal.State.YawDegrees);
	}

	{
		// Deltas only, no clamp reached: any split gives the same bits, because each delta is one addition in the same order.
		TArray<FLookSample> Deltas;
		for (int32 Index = 0; Index < 64; ++Index)
		{
			Deltas.Add(MakeSample(uint64(Index) * 1000 + 500, float(Index % 13) - 6.0f, float(Index % 5) - 2.0f, ELookSampleKind::Delta));
		}
		const FLookCamera Whole = Fold(Start, Deltas, MakeSpan(0, 64'000));
		const uint64 Splits[] = { 500, 7'000, 7'500, 33'333 };
		const FLookCamera Pieces = FoldInPieces(Start, Deltas, Splits, 64'000);
		TestTrue(TEXT("Delta samples sum to the same yaw bits in any split"), Pieces.State.YawDegrees == Whole.State.YawDegrees);
		TestTrue(TEXT("Delta samples sum to the same pitch bits in any split"), Pieces.State.PitchDegrees == Whole.State.PitchDegrees);
	}

	{
		// A sample stamped before the span applies at its begin; one stamped after its end is left for the next span.
		const FLookSample Late[] = { MakeSample(50, 1.0f, 0.0f, ELookSampleKind::Rate), MakeSample(2'000'000, -1.0f, 0.0f, ELookSampleKind::Rate) };
		const FLookCamera Result = Fold(Start, Late, MakeSpan(100, 1'000'100));
		TestTrue(TEXT("A late sample holds from the span's begin, and a sample after the end is ignored"), FMath::IsNearlyEqual(Result.State.YawDegrees - Start.State.YawDegrees, 300.0, 1.0e-6));
	}
	return true;
}

// An input-driven policy change takes effect at its place in the input: the samples before the press turn the view, the
// samples after it do not, whichever side folds them and however they are split.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldToggleBlockTest,
	"Input.LookFold.ToggleBlockAtItsPlace",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldToggleBlockTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	FLookCamera Start = MakeCamera(0.0, 0.0);
	Start.Policy.DegreesPerCount = FVector2f(1.0f, 1.0f);

	// 5 counts, press, 7 counts, then a stick held across a second press.
	const FLookSample Samples[] = {
		MakeSample(100, 5.0f, 0.0f, ELookSampleKind::Delta),
		MakeSample(200, 1.0f, 0.0f, ELookSampleKind::ToggleBlock),
		MakeSample(300, 7.0f, 0.0f, ELookSampleKind::Delta),
		MakeSample(400, 1.0f, 0.0f, ELookSampleKind::Rate),
		MakeSample(500'400, 1.0f, 0.0f, ELookSampleKind::ToggleBlock),
	};

	const FLookCamera BeforeSecondPress = Fold(Start, Samples, MakeSpan(0, 500'000));
	TestEqual(TEXT("The counts before the press turn the view, the counts and the stick after it do not"), BeforeSecondPress.State.YawDegrees, 5.0);
	TestTrue(TEXT("The policy is blocked after the press"), BeforeSecondPress.Policy.bBlockedByInput);

	const FLookCamera Whole = Fold(Start, Samples, MakeSpan(0, 1'000'400));
	TestTrue(FString::Printf(TEXT("After the second press the held stick turns the view again (yaw %.6f)"), Whole.State.YawDegrees), FMath::IsNearlyEqual(Whole.State.YawDegrees, 5.0 + 150.0, 1.0e-6));
	TestFalse(TEXT("The policy is unblocked after the second press"), Whole.Policy.bBlockedByInput);

	// The game consumed up to the first press; the reader ahead of it folds the rest from the published camera and cut.
	const uint64 Splits[] = { 250, 350, 500'400 };
	const FLookCamera Pieces = FoldInPieces(Start, Samples, Splits, 1'000'400);
	TestTrue(TEXT("Split at and around the presses, the yaw is the same"), FMath::IsNearlyEqual(Pieces.State.YawDegrees, Whole.State.YawDegrees, SplitToleranceDegrees));
	TestEqual(TEXT("Split at and around the presses, the block is the same"), Pieces.Policy.bBlockedByInput, Whole.Policy.bBlockedByInput);
	return true;
}

// Rule 6 in miniature: the cut says which samples a state includes. A reader that pairs a state with another fold's cut
// counts some input twice or not at all.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldCutTest,
	"Input.LookFold.Cut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldCutTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	FLookCamera Start = MakeCamera(0.0, 0.0);
	Start.Policy.DegreesPerCount = FVector2f(1.0f, 1.0f);
	const FLookSample Samples[] = {
		MakeSample(100, 10.0f, 0.0f, ELookSampleKind::Delta),
		MakeSample(150, 0.5f, 0.0f, ELookSampleKind::Rate),
		MakeSample(300, 5.0f, 0.0f, ELookSampleKind::Delta),
	};

	const FLookCut NoCut;
	TestFalse(TEXT("A default cut is not valid"), NoCut.IsValid());
	TestEqual(TEXT("Before any cut every sample is pending"), GetSamplesAfterCut(Samples, NoCut).Num(), 3);

	const FLookSpan FirstSpan = MakeSpanAfterCut(NoCut, 200, SecondsPerCycle);
	const FLookCamera First = Fold(Start, Samples, FirstSpan);
	const FLookCut FirstCut = MakeCutAfterFold(NoCut, Samples, FirstSpan);
	TestEqual(TEXT("The cut stands at the end of the span"), FirstCut.Cycles, uint64(200));
	TestEqual(TEXT("The cut counts the samples the state includes"), FirstCut.NumSamplesIncluded, 2);
	TestTrue(TEXT("The cut carries the rate that is held"), FirstCut.HeldRate == FVector2f(0.5f, 0.0f));
	TestEqual(TEXT("One sample is pending after the cut"), GetSamplesAfterCut(Samples, FirstCut).Num(), 1);

	const FLookCamera Shown = Fold(First, GetSamplesAfterCut(Samples, FirstCut), MakeSpanAfterCut(FirstCut, 400, SecondsPerCycle));
	const FLookCamera Whole = Fold(Start, Samples, MakeSpan(0, 400));
	TestTrue(TEXT("State and cut from one fold: the reader shows the whole fold"), FMath::IsNearlyEqual(Shown.State.YawDegrees, Whole.State.YawDegrees, SplitToleranceDegrees));

	const FLookCamera Torn = Fold(First, GetSamplesAfterCut(Samples, NoCut), MakeSpanAfterCut(NoCut, 400, SecondsPerCycle));
	TestTrue(TEXT("A newer state with an older cut counts input twice"), Torn.State.YawDegrees > Whole.State.YawDegrees + 9.0);
	return true;
}

// A sample that arrives after a cut stays pending, also when its timestamp is older than a sample the state includes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldCutKeepsLateSampleTest,
	"Input.LookFold.CutKeepsLateSample",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldCutKeepsLateSampleTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	FLookCamera Start = MakeCamera(0.0, 0.0);
	Start.Policy.DegreesPerCount = FVector2f(1.0f, 1.0f);

	TArray<FLookSample> Samples;
	Samples.Add(MakeSample(150, 10.0f, 0.0f, ELookSampleKind::Delta));

	const FLookCut NoCut;
	const FLookSpan FirstSpan = MakeSpanAfterCut(NoCut, 200, SecondsPerCycle);
	const FLookCamera First = Fold(Start, Samples, FirstSpan);
	const FLookCut FirstCut = MakeCutAfterFold(NoCut, Samples, FirstSpan);

	// The press arrives after the cut, with a timestamp before the delta that the state includes.
	Samples.Add(MakeSample(120, 1.0f, 0.0f, ELookSampleKind::ToggleBlock));
	Samples.Add(MakeSample(300, 5.0f, 0.0f, ELookSampleKind::Delta));

	const TConstArrayView<FLookSample> Pending = GetSamplesAfterCut(Samples, FirstCut);
	TestEqual(TEXT("The late press and the new delta are pending"), Pending.Num(), 2);

	const FLookSpan SecondSpan = MakeSpanAfterCut(FirstCut, 400, SecondsPerCycle);
	const FLookCamera Second = Fold(First, Pending, SecondSpan);
	TestTrue(TEXT("The late press blocks look input"), Second.Policy.bBlockedByInput);
	TestEqual(TEXT("The delta after the late press does not turn the view"), Second.State.YawDegrees, 10.0);

	const FLookCut SecondCut = MakeCutAfterFold(FirstCut, Pending, SecondSpan);
	TestEqual(TEXT("No sample is pending after the second cut"), GetSamplesAfterCut(Samples, SecondCut).Num(), 0);
	return true;
}

// A sample with timestamp 0 is pending before the first cut, the same as any other sample.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLookFoldCutKeepsSampleAtZeroTest,
	"Input.LookFold.CutKeepsSampleAtZero",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FLookFoldCutKeepsSampleAtZeroTest::RunTest(const FString& Parameters)
{
	using namespace UE::RenderAsyncPlayerInput::LookFold;
	using namespace UE::RenderAsyncPlayerInput::LookFold::Tests::Private;

	FLookCamera Start = MakeCamera(0.0, 0.0);
	Start.Policy.DegreesPerCount = FVector2f(1.0f, 1.0f);
	const FLookSample Samples[] = {
		MakeSample(0, 5.0f, 0.0f, ELookSampleKind::Delta),
	};

	TestEqual(TEXT("Before any cut the sample is pending"), GetSamplesAfterCut(Samples, FLookCut()).Num(), 1);

	const uint64 Splits[] = { 100 };
	const FLookCamera Pieces = FoldInPieces(Start, Samples, Splits, 200);
	TestEqual(TEXT("The sample turns the view one time"), Pieces.State.YawDegrees, 5.0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
