// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"
#include "UniversalSuperResolutionUpscaler.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FUniversalSuperResolutionPolicyTest,
	"System.Rendering.UniversalSuperResolution.PolicyAndValidation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::SmokeFilter)

bool FUniversalSuperResolutionPolicyTest::RunTest(const FString& Parameters)
{
	using namespace UniversalSuperResolution;

	// 1. Mode selection matrix (Auto / Temporal / Spatial2Pass / SpatialFast1Pass)
	TestEqual(TEXT("Auto selects Temporal for temporal-eligible view"),
		SelectEffectivePath(0, true, true, false, true), EUSRQualityPath::Temporal);
	TestEqual(TEXT("Auto selects Fast 1-pass on mobile TBDR for spatial view"),
		SelectEffectivePath(0, false, false, true, true), EUSRQualityPath::SpatialFastSinglePass);
	TestEqual(TEXT("Auto selects 2-pass EASU+RCAS on desktop for spatial view"),
		SelectEffectivePath(0, false, false, true, false), EUSRQualityPath::SpatialTwoPass);
	TestEqual(TEXT("Explicit Temporal refuses ineligible view cleanly"),
		SelectEffectivePath(1, false, true, false, false), EUSRQualityPath::None);
	TestEqual(TEXT("Explicit Spatial 2-pass always picks SpatialTwoPass"),
		SelectEffectivePath(2, true, true, false, true), EUSRQualityPath::SpatialTwoPass);
	TestEqual(TEXT("Explicit Spatial Fast always picks SpatialFastSinglePass"),
		SelectEffectivePath(3, true, true, false, false), EUSRQualityPath::SpatialFastSinglePass);

	// 2. Extent & scale validation (including non-zero offset rects and quantized padding)
	TestTrue(TEXT("Valid 67% 1440p upscale"),
		ValidateUpscaleExtents(FIntRect(0, 0, 1715, 965), FIntPoint(1728, 976), FIntRect(0, 0, 2560, 1440), 1.0f, 4.0f));
	TestTrue(TEXT("Valid split-screen offset rect"),
		ValidateUpscaleExtents(FIntRect(640, 0, 1280, 720), FIntPoint(1280, 720), FIntRect(960, 0, 1920, 1080), 1.0f, 4.0f));
	TestFalse(TEXT("Rejects downscale below 1.0x"),
		ValidateUpscaleExtents(FIntRect(0, 0, 1920, 1080), FIntPoint(1920, 1080), FIntRect(0, 0, 1280, 720), 1.0f, 4.0f));
	TestFalse(TEXT("Rejects rect exceeding texture extent"),
		ValidateUpscaleExtents(FIntRect(0, 0, 1920, 1080), FIntPoint(1280, 720), FIntRect(0, 0, 3840, 2160), 1.0f, 4.0f));
	TestFalse(TEXT("Rejects extreme >4x scale"),
		ValidateUpscaleExtents(FIntRect(0, 0, 320, 180), FIntPoint(320, 180), FIntRect(0, 0, 3840, 2160), 1.0f, 4.0f));
	TestFalse(TEXT("Rejects zero-size rect"),
		ValidateUpscaleExtents(FIntRect(0, 0, 0, 720), FIntPoint(1280, 720), FIntRect(0, 0, 1920, 1080), 1.0f, 4.0f));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
