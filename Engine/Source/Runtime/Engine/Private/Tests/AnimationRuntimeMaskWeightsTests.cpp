// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimationRuntime.h"
#include "Animation/BlendProfile.h"
#include "Animation/Skeleton.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAnimationRuntimeCreateMaskWeightsNotPostLoadedTest,
	"System.Engine.Animation.AnimationRuntime.CreateMaskWeights.BlendMaskNotPostLoaded",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FAnimationRuntimeCreateMaskWeightsNotPostLoadedTest::RunTest(const FString& Parameters)
{
	USkeleton* Skeleton = NewObject<USkeleton>();
	{
		FReferenceSkeletonModifier Modifier(Skeleton);
		Modifier.Add(FMeshBoneInfo(TEXT("root"), TEXT("root"), INDEX_NONE), FTransform::Identity);
		Modifier.Add(FMeshBoneInfo(TEXT("spine"), TEXT("spine"), 0), FTransform::Identity);
		Modifier.Add(FMeshBoneInfo(TEXT("head"), TEXT("head"), 1), FTransform::Identity);
	}

	// Author a blend mask the usual way, so the entries have resolved bone indices.
	UBlendProfile* SourceMask = NewObject<UBlendProfile>(GetTransientPackage());
	SourceMask->SetSkeleton(Skeleton);
	SourceMask->Mode = EBlendProfileMode::BlendMask;
	SourceMask->SetBoneBlendScale(FName(TEXT("spine")), 0.75f, /*bRecurse*/ false, /*bCreate*/ true);
	SourceMask->SetBoneBlendScale(FName(TEXT("head")), 1.0f, /*bRecurse*/ false, /*bCreate*/ true);

	// Serialize it into a new mask without calling PostLoad. This is the state of a mask that is loaded but not yet
	// post-loaded (RF_LoadCompleted + RF_NeedPostLoad), as seen when an anim BP compiles during async loading.
	TArray<uint8> Bytes;
	FObjectWriter Writer(SourceMask, Bytes);
	UBlendProfile* LoadedMask = NewObject<UBlendProfile>(GetTransientPackage());
	FObjectReader Reader(LoadedMask, Bytes);

	if (!TestEqual(TEXT("Loaded mask keeps its entries"), LoadedMask->GetNumBlendEntries(), 2))
	{
		return false;
	}
	TestEqual(TEXT("Loaded mask keeps its owning skeleton"), LoadedMask->OwningSkeleton.Get(), Skeleton);
	TestEqual(TEXT("Bone index cache is unresolved before PostLoad"), LoadedMask->ProfileEntries[0].BoneReference.BoneIndex, static_cast<int32>(INDEX_NONE));

	TArray<FPerBoneBlendWeight> Weights;
	TArray<UBlendProfile*> Masks = { LoadedMask };
	TestTrue(TEXT("All mask bones are resolved by name"), FAnimationRuntime::CreateMaskWeights(Weights, Masks, Skeleton));

	if (!TestEqual(TEXT("One weight per skeleton bone"), Weights.Num(), 3))
	{
		return false;
	}
	TestEqual(TEXT("Unmasked root bone has zero weight"), Weights[0].BlendWeight, 0.0f);
	TestEqual(TEXT("Masked spine bone uses the mask weight"), Weights[1].BlendWeight, 0.75f);
	TestEqual(TEXT("Masked head bone uses the mask weight"), Weights[2].BlendWeight, 1.0f);
	TestEqual(TEXT("Masked spine bone uses the mask's pose index"), Weights[1].SourceIndex, 0);

	// A bone that cannot be resolved (here: not in the skeleton) reports failure, so the caller can rebuild later.
	LoadedMask->ProfileEntries[0].BoneReference.BoneName = FName(TEXT("missing"));
	TestFalse(TEXT("Unresolved mask bone reports failure"), FAnimationRuntime::CreateMaskWeights(Weights, Masks, Skeleton));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
