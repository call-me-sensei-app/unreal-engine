// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AITestsCommon.h"
#include "Engine/World.h"
#include "GameFramework/WorldSettings.h"
#include "MassLODSubsystem.h"

UE_DISABLE_OPTIMIZATION_SHIP

namespace UE::Mass::LOD::Tests
{

/** UMassLODSubsystem reuses the slot of a removed viewer, and the paths that fill a slot write only the fields of their own viewer kind. */
struct FViewerInfo_ResetLeavesNothingBehind : FAITestBase
{
	virtual bool InstantTest() override
	{
		const FViewerInfo DefaultViewerInfo{};

		FViewerInfo ViewerInfo;
		ViewerInfo.Handle.SetIndex(3);
		ViewerInfo.Handle.SetSerialNumber(7);
		AITEST_TRUE("The handle is expected to be valid before the reset", ViewerInfo.Handle.IsValid());
		ViewerInfo.ActorViewer = GetWorld().GetWorldSettings();
		ViewerInfo.StreamingSourceName = TEXT("TestStreamingSource");
		ViewerInfo.Location = FVector(100., 200., 300.);
		ViewerInfo.Rotation = FRotator(10., 20., 30.);
		ViewerInfo.HashValue = 42;
		ViewerInfo.FOV = 30.f;
		ViewerInfo.AspectRatio = 1.f;
		ViewerInfo.bEnabled = false;
#if WITH_EDITOR
		ViewerInfo.EditorViewportClientIndex = 2;
#endif // WITH_EDITOR

		ViewerInfo.Reset();

		AITEST_TRUE("The handle is expected to be back at its default", ViewerInfo.Handle == DefaultViewerInfo.Handle);
		AITEST_NULL("The viewer actor is expected to be cleared", ViewerInfo.ActorViewer.Get());
		AITEST_TRUE("The streaming source name is expected to be cleared", ViewerInfo.StreamingSourceName.IsNone());
		AITEST_EQUAL("The location is expected to be cleared", ViewerInfo.Location, FVector::ZeroVector);
		AITEST_EQUAL("The rotation is expected to be cleared", ViewerInfo.Rotation, FRotator::ZeroRotator);
		AITEST_EQUAL("The hash is expected to be cleared", ViewerInfo.HashValue, DefaultViewerInfo.HashValue);
		AITEST_EQUAL("The field of view is expected to be back at its default", ViewerInfo.FOV, DefaultViewerInfo.FOV);
		AITEST_EQUAL("The aspect ratio is expected to be back at its default", ViewerInfo.AspectRatio, DefaultViewerInfo.AspectRatio);
		AITEST_TRUE("The viewer is expected to be enabled again", ViewerInfo.bEnabled);
#if WITH_EDITOR
		AITEST_EQUAL("The editor viewport index is expected to be cleared"
			, ViewerInfo.EditorViewportClientIndex, DefaultViewerInfo.EditorViewportClientIndex);
#endif // WITH_EDITOR

		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FViewerInfo_ResetLeavesNothingBehind, "System.Mass.LOD.ViewerInfo.ResetLeavesNothingBehind");

} // UE::Mass::LOD::Tests

UE_ENABLE_OPTIMIZATION_SHIP
