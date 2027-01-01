// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Math/UnrealMathUtility.h"
#include "Misc/AutomationTest.h"
#include "VT/VirtualTextureUpdateBudget.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVirtualTextureUpdateSmoothValueTest, "System.Renderer.VirtualTextureUpdate.SmoothValue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FVirtualTextureUpdateSmoothValueTest::RunTest(const FString& Parameters)
{
	using namespace UE::VirtualTextureUpdate;
	TestEqual(TEXT("The first sample is taken as is"), SmoothValue(0.0f, 16.0f, false), 16.0f, 1e-7f);
	TestEqual(TEXT("A sample moves the value by the smoothing weight"), SmoothValue(8.0f, 16.0f, true), 9.0f, 1e-7f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVirtualTextureUpdateWindowTest, "System.Renderer.VirtualTextureUpdate.UpdateWindow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FVirtualTextureUpdateWindowTest::RunTest(const FString& Parameters)
{
	using namespace UE::VirtualTextureUpdate;
	const float Cap = 0.002f;

	auto MakeIntervals = [](int32 InNumShort, float InShort, int32 InNumLong, float InLong)
	{
		TArray<float> Intervals;
		Intervals.Init(InShort, InNumShort);
		for (int32 Index = 0; Index < InNumLong; ++Index)
		{
			Intervals.Add(InLong);
		}
		return Intervals;
	};

	TestEqual(TEXT("The cap until the history is full"), ComputeUpdateWindow(MakeIntervals(31, 0.001f, 0, 0.0f), Cap), 0.002f, 1e-7f);
	TestEqual(TEXT("A full history of equal samples"), ComputeUpdateWindow(MakeIntervals(32, 0.001f, 0, 0.0f), Cap), 0.001f, 1e-7f);
	TestEqual(TEXT("Fifteen short frames do not move it"), ComputeUpdateWindow(MakeIntervals(15, 0.0001f, 17, 0.0015f), Cap), 0.0015f, 1e-7f);
	TestEqual(TEXT("Sixteen short frames clamp to the floor"), ComputeUpdateWindow(MakeIntervals(16, 0.0001f, 16, 0.0015f), Cap), 0.0005f, 1e-7f);
	TestEqual(TEXT("Clamped to the cap"), ComputeUpdateWindow(MakeIntervals(32, 0.010f, 0, 0.0f), Cap), 0.002f, 1e-7f);
	TestEqual(TEXT("A hitch does not move it"), ComputeUpdateWindow(MakeIntervals(31, 0.001f, 1, 0.2f), Cap), 0.001f, 1e-7f);
	TestEqual(TEXT("A cap of 0 is no window"), ComputeUpdateWindow(MakeIntervals(32, 0.001f, 0, 0.0f), 0.0f), 0.0f, 1e-7f);

	FUpdateBudgetState State;
	for (int32 Index = 0; Index < 40; ++Index)
	{
		State.AddInterval((float)Index * 0.0001f);
	}
	const TConstArrayView<float> Intervals = State.GetIntervals();
	TestEqual(TEXT("The history keeps the last samples"), Intervals.Num(), UpdateWindowHistorySize);
	float Smallest = MAX_flt;
	for (const float Interval : Intervals)
	{
		Smallest = FMath::Min(Smallest, Interval);
	}
	TestEqual(TEXT("The oldest samples are dropped"), Smallest, 8.0f * 0.0001f, 1e-7f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVirtualTextureUpdateSubmitReserveTest, "System.Renderer.VirtualTextureUpdate.SubmitReserve",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FVirtualTextureUpdateSubmitReserveTest::RunTest(const FString& Parameters)
{
	using namespace UE::VirtualTextureUpdate;
	TestEqual(TEXT("The smoothed essential time"), ComputeSubmitReserve(0.0003f, 0.002f), 0.0003f, 1e-7f);
	TestEqual(TEXT("At most half of the window"), ComputeSubmitReserve(0.0015f, 0.002f), 0.001f, 1e-7f);
	TestEqual(TEXT("No window, no reserve"), ComputeSubmitReserve(0.0015f, 0.0f), 0.0f, 1e-7f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVirtualTextureUpdateWindowOffTest, "System.Renderer.VirtualTextureUpdate.WindowOff",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FVirtualTextureUpdateWindowOffTest::RunTest(const FString& Parameters)
{
	using namespace UE::VirtualTextureUpdate;
	TestEqual(TEXT("The gather is cut at the gather end"), ComputeGatherLoadRequestEnd(10.0, 9.5, false), 9.5);
	TestEqual(TEXT("No window, no cut"), ComputeGatherLoadRequestEnd(0.0, 0.0, false), 0.0);
	TestEqual(TEXT("Playback pages are never cut"), ComputeGatherLoadRequestEnd(10.0, 9.5, true), 0.0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
