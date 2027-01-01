// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonUITypes.h"
#include "Styling/SlateBrush.h"
#include "Styling/StyleDefaults.h"
#include "Tests/CommonUITestHelpers.h"

// Widgets query the brush before (or without) a local player input subsystem, e.g. at design time.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonUITypesIconForEnhancedInputActionNullSubsystemTest,
	"CommonUI.Input.CommonUITypes.IconForEnhancedInputActionNullSubsystem", UE::CommonUI::Test::DefaultTestFlags)
bool FCommonUITypesIconForEnhancedInputActionNullSubsystemTest::RunTest(const FString& Parameters)
{
	const FSlateBrush Brush = CommonUI::GetIconForEnhancedInputAction(nullptr, nullptr);
	TestTrue(TEXT("A null input subsystem yields the empty brush"), Brush == *FStyleDefaults::GetNoBrush());
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
