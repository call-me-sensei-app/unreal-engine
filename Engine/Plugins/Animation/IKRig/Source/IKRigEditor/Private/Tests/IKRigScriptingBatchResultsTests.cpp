// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

#include "Animation/AnimBlueprint.h"
#include "Animation/AnimMontage.h"
#include "Animation/AnimSequence.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ContentBrowserDataSubsystem.h"
#include "IContentBrowserDataModule.h"
#include "Misc/PathViews.h"
#include "Settings/ContentBrowserSettings.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#include "RetargetEditor/IKRetargetBatchOperation.h"
#include "RetargetEditor/IKRetargeterController.h"
#include "Retargeter/IKRetargeter.h"
#include "Retargeter/RetargetOps/PinBoneOp.h"

#include "IKRigScriptingTestUtils.h"

// These tests cover RunBatchRetargetWithResults, which returns what happened to each asset of a batch retarget. The batches that run
// duplicate into a folder mounted only for the test (see FScopedTestMount), so nothing is written to the project.

namespace UE::IKRigEditor::Tests
{
	// Raised errors, the warnings the batch logs for the assets it leaves out, and the one animation compression logs when it compresses a
	// copy of a sequence that was made in memory (it has no import data to load), registered as expected so the tests also pass where log
	// warnings are errors. The patterns also apply to the text of a failed assertion, so do not quote a raised message in one.
	inline void ExpectBatchResultsWarnings(FAutomationTestBase& Test)
	{
		static const TCHAR* const Warnings[] = { TEXT("RunBatchRetargetWithResults: "), TEXT("Batch retarget skipped Anim Blueprint"),
			TEXT("IKRigNoSuchAsset"), TEXT("EnsureDependenciesAreLoaded: [ConditionalPostLoad Dependency]") };
		for (const TCHAR* Warning : Warnings)
		{
			Test.AddExpectedMessagePlain(Warning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
		}
	}

	// A batch that runs makes the target mesh the retarget source of each copy, which the engine refuses (with an ensure) for a transient
	// mesh, and the test characters are transient. Clears the flag on the target mesh for the scope of the run.
	struct FScopedNonTransientTargetMesh
	{
		TObjectPtr<USkeletalMesh> Mesh;
		explicit FScopedNonTransientTargetMesh(USkeletalMesh* InMesh) : Mesh(InMesh) { if (Mesh) { Mesh->ClearFlags(RF_Transient); } }
		~FScopedNonTransientTargetMesh() { if (Mesh) { Mesh->SetFlags(RF_Transient); } }
	};

	// a one-frame sequence like MakeSequence, but in a package of its own under the test mount, known to the asset registry, so an overwrite
	// in the source folder can find it and replace it
	inline UAnimSequence* MakeSequenceInMount(USkeleton* Skeleton, const TCHAR* Name)
	{
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/IKRigScriptingTests/%s"), Name));
		UAnimSequence* Sequence = NewObject<UAnimSequence>(Package, Name, RF_Public | RF_Standalone);
		Sequence->SetSkeleton(Skeleton);

		const TArray<FVector3f> Positions = { FVector3f(0.0f, 0.0f, 100.0f), FVector3f(0.0f, 0.0f, 101.0f) };
		const TArray<FQuat4f> Rotations = { FQuat4f::Identity, FQuat4f::Identity };
		const TArray<FVector3f> Scales = { FVector3f::OneVector, FVector3f::OneVector };
		IAnimationDataController& DataController = Sequence->GetController();
		DataController.OpenBracket(NSLOCTEXT("IKRigScriptingTests", "MakeSequenceInMount", "Create sequence"), false);
		DataController.InitializeModel();
		DataController.SetFrameRate(FFrameRate(30, 1), false);
		DataController.SetNumberOfFrames(1, false);
		DataController.AddBoneCurve(TEXT("Pelvis"), false);
		DataController.SetBoneTrackKeys(TEXT("Pelvis"), Positions, Rotations, Scales, false);
		DataController.NotifyPopulated();
		DataController.CloseBracket(false);
		FAssetRegistryModule::AssetCreated(Sequence);
		return Sequence;
	}

	// a montage with one segment playing Sequence
	inline UAnimMontage* MakeMontage(USkeleton* Skeleton, UAnimSequence* Sequence)
	{
		UAnimMontage* Montage = NewObject<UAnimMontage>(GetTransientPackage(), NAME_None, RF_Transient);
		Montage->SetSkeleton(Skeleton);
		FSlotAnimationTrack& Slot = Montage->SlotAnimTracks.AddDefaulted_GetRef();
		Slot.SlotName = FAnimSlotGroup::DefaultSlotName;
		FAnimSegment Segment;
		Segment.SetAnimReference(Sequence);
		Segment.AnimStartTime = 0.0f;
		Segment.AnimEndTime = Sequence->GetPlayLength();
		Segment.AnimPlayRate = 1.0f;
		Segment.LoopingCount = 1;
		Slot.AnimTrack.AnimSegments.Add(Segment);
		return Montage;
	}

	// a batch input set up to retarget from the fixture's source character to its target, into the test mount
	inline FIKRetargetBatchOperationInputs MakeBatchInputs(const FTestRetargeter& Fixture, const TArray<FAssetData>& Assets)
	{
		FIKRetargetBatchOperationInputs Inputs;
		Inputs.AssetsToRetarget = Assets;
		Inputs.SourceMesh = Fixture.Source.Mesh.Get();
		Inputs.TargetMesh = Fixture.Target.Mesh.Get();
		Inputs.IKRetargetAsset = Fixture.Retargeter.Get();
		Inputs.TargetPath = TEXT("/IKRigScriptingTests");
		Inputs.bIncludeReferencedAssets = false;
		return Inputs;
	}

	// The virtual path the Content Browser shows for the test mount depends on the user's Content Browser settings and on the virtual path
	// prefix a project may generate. For the scope of a test this shows the All folder, organizes folders, and puts the test mount under
	// /IKRigVirtualTests, so the test mount's folder is /All/IKRigVirtualTests/IKRigScriptingTests. The settings and the previous prefix
	// delegate are restored when the scope ends, however the test returns. Declare it after the FScopedTestMount, so the mount goes last.
	struct FScopedTestVirtualPaths
	{
		static constexpr const TCHAR* VirtualTestFolder = TEXT("/All/IKRigVirtualTests/IKRigScriptingTests");

		UContentBrowserDataSubsystem* ContentBrowserData = nullptr;
		FContentBrowserGenerateVirtualPathDelegate PreviousPrefixDelegate;
		bool bPreviousShowAllFolder = true;
		bool bPreviousOrganizeFolders = true;

		FScopedTestVirtualPaths()
		{
			IContentBrowserDataModule* ContentBrowserDataModule = IContentBrowserDataModule::GetPtr();
			ContentBrowserData = ContentBrowserDataModule ? ContentBrowserDataModule->GetSubsystem() : nullptr;
			if (!ContentBrowserData)
			{
				return;
			}

			UContentBrowserSettings* Settings = GetMutableDefault<UContentBrowserSettings>();
			bPreviousShowAllFolder = Settings->bShowAllFolder;
			bPreviousOrganizeFolders = Settings->bOrganizeFolders;
			Settings->bShowAllFolder = true;
			Settings->bOrganizeFolders = true;

			// other mounts keep the prefix the previous delegate gave them
			PreviousPrefixDelegate = ContentBrowserData->OnGenerateVirtualPathPrefix();
			ContentBrowserData->SetGenerateVirtualPathPrefixDelegate(FContentBrowserGenerateVirtualPathDelegate::CreateLambda(
				[Previous = PreviousPrefixDelegate](const FStringView InPath, FStringBuilderBase& OutPath)
				{
					if (FPathViews::GetMountPointNameFromPath(InPath).Equals(TEXT("IKRigScriptingTests")))
					{
						OutPath.Append(TEXT("/IKRigVirtualTests"));
					}
					else if (Previous.IsBound())
					{
						Previous.Execute(InPath, OutPath);
					}
				}));
		}

		~FScopedTestVirtualPaths()
		{
			if (!ContentBrowserData)
			{
				return;
			}
			UContentBrowserSettings* Settings = GetMutableDefault<UContentBrowserSettings>();
			Settings->bShowAllFolder = bPreviousShowAllFolder;
			Settings->bOrganizeFolders = bPreviousOrganizeFolders;
			// rebuilds the virtual path tree with the restored settings too
			ContentBrowserData->SetGenerateVirtualPathPrefixDelegate(PreviousPrefixDelegate);
		}

		// the virtual path the Content Browser shows for an internal folder
		FString ToVirtual(const FString& InInternalPath) const
		{
			if (!ContentBrowserData)
			{
				return FString();
			}
			TStringBuilder<256> VirtualPath;
			ContentBrowserData->ConvertInternalPathToVirtual(InInternalPath, VirtualPath);
			return FString(VirtualPath.ToView());
		}
	};

	// whether any asset is in the given folder, in memory or on disk
	inline bool IsAnyAssetInFolder(const FString& InFolder)
	{
		TArray<FAssetData> Assets;
		FAssetRegistryModule::GetRegistry().GetAssetsByPath(FName(*InFolder), Assets, true);
		return !Assets.IsEmpty();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchResultsPerAssetTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsSayWhatHappenedToEachAsset", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchResultsPerAssetTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsSayWhatHappenedToEachAsset", TEXT("[Retargeting]"))

bool FIKRigBatchResultsPerAssetTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;

	// a retargeter that can run: a pin bone op is always ready, with or without chains
	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// two sequences that retarget, an asset that is not an animation, and an Animation Blueprint with no compiled class
	TStrongObjectPtr<UAnimSequence> First(MakeSequence(Fixture.Source.Skeleton.Get()));
	TStrongObjectPtr<UAnimSequence> Second(MakeSequence(Fixture.Source.Skeleton.Get()));
	TStrongObjectPtr<UAnimBlueprint> NoClass(NewObject<UAnimBlueprint>(GetTransientPackage(), NAME_None, RF_Transient));
	const FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture,
		{ FAssetData(First.Get()), FAssetData(Fixture.Source.Skeleton.Get()), FAssetData(NoClass.Get()), FAssetData(Second.Get()) });

	TArray<FIKRetargetBatchAssetResult> Results;
	const FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
	TestRaisedNothing(*this, TEXT("A batch where some assets are left out raises nothing"), Raised);
	if (!TestEqual(TEXT("One result per requested asset"), Results.Num(), 4))
	{
		return false;
	}

	// the results come in the order the inputs gave the assets
	TestTrue(TEXT("Result 1 is the first sequence"), Results[0].SourceAsset == FAssetData(First.Get()));
	TestTrue(TEXT("Result 2 is the skeleton"), Results[1].SourceAsset == FAssetData(Fixture.Source.Skeleton.Get()));
	TestTrue(TEXT("Result 3 is the Animation Blueprint"), Results[2].SourceAsset == FAssetData(NoClass.Get()));
	TestTrue(TEXT("Result 4 is the second sequence"), Results[3].SourceAsset == FAssetData(Second.Get()));
	for (const FIKRetargetBatchAssetResult& Result : Results)
	{
		TestTrue(*FString::Printf(TEXT("%s was requested"), *Result.SourceAsset.AssetName.ToString()), Result.bWasRequested);
	}

	// the sequences were retargeted onto the target skeleton, into the target path, with no reason
	for (const int32 Index : { 0, 3 })
	{
		const FIKRetargetBatchAssetResult& Result = Results[Index];
		const FString Name = Result.SourceAsset.AssetName.ToString();
		TestEqual(*FString::Printf(TEXT("%s is retargeted"), *Name), Result.Status, EIKRetargetBatchAssetStatus::Retargeted);
		TestTrue(*FString::Printf(TEXT("%s has no reason"), *Name), Result.Reason.IsEmpty());
		const UAnimSequence* Copy = Cast<UAnimSequence>(Result.RetargetedAsset.GetAsset());
		if (TestNotNull(*FString::Printf(TEXT("%s's copy is an animation sequence"), *Name), Copy))
		{
			TestTrue(*FString::Printf(TEXT("%s's copy uses the target skeleton"), *Name), Copy->GetSkeleton() == Fixture.Target.Skeleton.Get());
			TestTrue(*FString::Printf(TEXT("%s's copy is in the target path"), *Name), Result.RetargetedAsset.PackagePath.ToString().StartsWith(TEXT("/IKRigScriptingTests")));
		}
	}

	// the other two were skipped, with the reason, and have no copy
	TestEqual(TEXT("The skeleton is skipped"), Results[1].Status, EIKRetargetBatchAssetStatus::Skipped);
	TestTrue(TEXT("The skeleton is skipped because it is not an animation"), Results[1].Reason.Contains(TEXT("not an animation asset")));
	TestFalse(TEXT("The skeleton has no copy"), Results[1].RetargetedAsset.IsValid());
	TestEqual(TEXT("The Animation Blueprint is skipped"), Results[2].Status, EIKRetargetBatchAssetStatus::Skipped);
	TestTrue(TEXT("The Animation Blueprint is skipped because it has no compiled class"), Results[2].Reason.Contains(TEXT("no compiled class")));
	TestFalse(TEXT("The Animation Blueprint has no copy"), Results[2].RetargetedAsset.IsValid());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchResultsNotLoadedTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsNameAnAssetThatCouldNotBeLoaded", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchResultsNotLoadedTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsNameAnAssetThatCouldNotBeLoaded", TEXT("[Retargeting]"))

bool FIKRigBatchResultsNotLoadedTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// an asset that does not exist, then a sequence that retargets, then the missing asset again (an asset given twice gets one result)
	const FAssetData Missing(FName(TEXT("/IKRigScriptingTests/IKRigNoSuchAsset")), FName(TEXT("/IKRigScriptingTests")), FName(TEXT("IKRigNoSuchAsset")), UAnimSequence::StaticClass()->GetClassPathName());
	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	const FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { Missing, FAssetData(Sequence.Get()), Missing });

	TArray<FIKRetargetBatchAssetResult> Results;
	const FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
	TestRaisedNothing(*this, TEXT("A batch with an asset that could not be loaded raises nothing"), Raised);
	if (!TestEqual(TEXT("One result per requested asset, the missing one given twice included"), Results.Num(), 2))
	{
		return false;
	}
	TestTrue(TEXT("The first result is the missing asset, in input order"), Results[0].SourceAsset == Missing);
	TestEqual(TEXT("The missing asset is skipped"), Results[0].Status, EIKRetargetBatchAssetStatus::Skipped);
	TestTrue(TEXT("The missing asset is skipped because it could not be loaded"), Results[0].Reason.Contains(TEXT("could not be loaded")));
	TestEqual(TEXT("The sequence is retargeted"), Results[1].Status, EIKRetargetBatchAssetStatus::Retargeted);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchResultsReferencedTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsIncludeReferencedAssets", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchResultsReferencedTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsIncludeReferencedAssets", TEXT("[Retargeting]"))

bool FIKRigBatchResultsReferencedTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// only the montage is requested; the batch takes in the sequence its segment plays
	TStrongObjectPtr<UAnimSequence> Segment(MakeSequence(Fixture.Source.Skeleton.Get()));
	TStrongObjectPtr<UAnimMontage> Montage(MakeMontage(Fixture.Source.Skeleton.Get(), Segment.Get()));
	TArray<FIKRetargetBatchAssetResult> Results;
	const FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(MakeBatchInputs(Fixture, { FAssetData(Montage.Get()) })); });
	TestRaisedNothing(*this, TEXT("A batch of a montage raises nothing"), Raised);
	if (!TestEqual(TEXT("A result for the montage and one for its segment's sequence"), Results.Num(), 2))
	{
		return false;
	}
	TestTrue(TEXT("The montage comes first"), Results[0].SourceAsset == FAssetData(Montage.Get()));
	TestTrue(TEXT("The montage was requested"), Results[0].bWasRequested);
	TestEqual(TEXT("The montage is retargeted"), Results[0].Status, EIKRetargetBatchAssetStatus::Retargeted);
	TestTrue(TEXT("The segment's sequence comes after it"), Results[1].SourceAsset == FAssetData(Segment.Get()));
	TestFalse(TEXT("The segment's sequence was not requested"), Results[1].bWasRequested);
	TestEqual(TEXT("The segment's sequence is retargeted too"), Results[1].Status, EIKRetargetBatchAssetStatus::Retargeted);
	TestTrue(TEXT("The segment's sequence has its own copy"), Results[1].RetargetedAsset.IsValid() && Results[1].RetargetedAsset != Results[0].RetargetedAsset);

	// an asset given twice gets one result
	Results.Reset();
	TStrongObjectPtr<UAnimSequence> Twice(MakeSequence(Fixture.Source.Skeleton.Get()));
	CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(MakeBatchInputs(Fixture, { FAssetData(Twice.Get()), FAssetData(Twice.Get()) })); });
	TestEqual(TEXT("An asset given twice gets one result"), Results.Num(), 1);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchResultsOverwriteTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsKeepASourceAnOverwriteReplaced", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchResultsOverwriteTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsKeepASourceAnOverwriteReplaced", TEXT("[Retargeting]"))

bool FIKRigBatchResultsOverwriteTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	// the delete and rename of the overwrite look the packages up on disk, which warns under FScopedTestMount (it is registered without a
	// trailing slash); the packages only ever exist in memory here
	AddExpectedMessagePlain(TEXT("DoesPackageExist called on PackageName that will always return false"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
	FScopedTestMount Mount;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// copy into the source's own folder with the same name and overwrite: the batch deletes the source and gives the copy its name
	UAnimSequence* Source = MakeSequenceInMount(Fixture.Source.Skeleton.Get(), TEXT("IKRigOverwriteWalk"));
	const FAssetData SourceData(Source);
	FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { SourceData });
	Inputs.bUseSourcePath = true;
	Inputs.bOverwriteExistingFiles = true;

	TArray<FIKRetargetBatchAssetResult> Results;
	const FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
	TestRaisedNothing(*this, TEXT("An overwrite in the source folder raises nothing"), Raised);
	if (!TestEqual(TEXT("The source the overwrite replaced still has its result"), Results.Num(), 1))
	{
		return false;
	}
	TestTrue(TEXT("The result names the source as it was"), Results[0].SourceAsset.PackageName == SourceData.PackageName);
	TestEqual(TEXT("The source is retargeted"), Results[0].Status, EIKRetargetBatchAssetStatus::Retargeted);
	TestEqual(TEXT("The copy took the source's name"), Results[0].RetargetedAsset.AssetName, SourceData.AssetName);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchResultsRefusalTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsRefuseLikeRunBatchRetarget", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchResultsRefusalTest, "Animation.IKRig.Scripting.BatchRetarget.ResultsRefuseLikeRunBatchRetarget", TEXT("[Retargeting]"))

bool FIKRigBatchResultsRefusalTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());

	// a sequence with no frames refuses the whole batch, up front
	TStrongObjectPtr<UAnimSequence> NoFrames(NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	NoFrames->SetSkeleton(Fixture.Source.Skeleton.Get());
	TStrongObjectPtr<UAnimSequence> Good(MakeSequence(Fixture.Source.Skeleton.Get()));
	TArray<FIKRetargetBatchAssetResult> Results;
	FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(MakeBatchInputs(Fixture, { FAssetData(Good.Get()), FAssetData(NoFrames.Get()) })); });
	TestTrue(TEXT("An empty animation raises a script error named for RunBatchRetargetWithResults"), Raised.Contains(TEXT("RunBatchRetargetWithResults")) && Raised.Contains(TEXT("would come out empty")));
	TestEqual(TEXT("An empty animation returns no results"), Results.Num(), 0);

	// a retargeter none of whose ops can run refuses too
	FTestRetargeter NoOps;
	Results.Reset();
	Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(MakeBatchInputs(NoOps, { FAssetData(Good.Get()) })); });
	TestTrue(TEXT("A retargeter that cannot run raises a script error named for RunBatchRetargetWithResults"), Raised.Contains(TEXT("RunBatchRetargetWithResults")) && Raised.Contains(TEXT("cannot retarget anything")));
	TestEqual(TEXT("A retargeter that cannot run returns no results"), Results.Num(), 0);

	// a batch of only assets that are left out creates nothing, which raises as RunBatchRetarget does
	Results.Reset();
	Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(MakeBatchInputs(Fixture, { FAssetData(Fixture.Source.Skeleton.Get()) })); });
	TestTrue(TEXT("A batch that creates nothing raises a script error named for RunBatchRetargetWithResults"), Raised.Contains(TEXT("RunBatchRetargetWithResults")) && Raised.Contains(TEXT("No animations were retargeted")));
	TestEqual(TEXT("A batch that creates nothing returns no results"), Results.Num(), 0);

	// and RunBatchRetarget still names itself
	Raised = CaptureScriptErrors([&]() { UIKRetargetBatchOperation::RunBatchRetarget(MakeBatchInputs(Fixture, { FAssetData(NoFrames.Get()) })); });
	TestTrue(TEXT("RunBatchRetarget's script errors are still named for RunBatchRetarget"), Raised.Contains(TEXT("RunBatchRetarget:")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetVirtualTargetTest, "Animation.IKRig.Scripting.BatchRetarget.AcceptsVirtualTargetPath", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchRetargetVirtualTargetTest, "Animation.IKRig.Scripting.BatchRetarget.AcceptsVirtualTargetPath", TEXT("[Retargeting]"))

bool FIKRigBatchRetargetVirtualTargetTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;
	const FScopedTestVirtualPaths VirtualPaths;
	if (!TestNotNull(TEXT("Content Browser data subsystem"), VirtualPaths.ContentBrowserData) || !VirtualPaths.ContentBrowserData)
	{
		return false;
	}
	const FString VirtualFolder = VirtualPaths.ToVirtual(TEXT("/IKRigScriptingTests"));
	AddInfo(FString::Printf(TEXT("The test mount /IKRigScriptingTests shows as %s"), *VirtualFolder));
	if (!TestTrue(TEXT("The test mount shows under the forced virtual folder"), VirtualFolder == FScopedTestVirtualPaths::VirtualTestFolder))
	{
		return false;
	}

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller) || !Fixture.Controller)
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// the virtual folder, with and without a trailing slash, puts the copy in the internal folder it stands for, and RunBatchRetarget returns
	// the copy's internal asset data, as it always has
	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	for (const FString& TargetPath : { VirtualFolder, VirtualFolder + TEXT("/") })
	{
		FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { FAssetData(Sequence.Get()) });
		Inputs.TargetPath = TargetPath;
		TArray<FAssetData> NewAssets;
		const FString Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestRaisedNothing(*this, *FString::Printf(TEXT("A batch into %s raises nothing"), *TargetPath), Raised);
		if (!TestEqual(*FString::Printf(TEXT("A batch into %s creates one copy"), *TargetPath), NewAssets.Num(), 1))
		{
			continue;
		}
		AddInfo(FString::Printf(TEXT("A batch into %s created %s"), *TargetPath, *NewAssets[0].GetObjectPathString()));
		TestEqual(*FString::Printf(TEXT("A batch into %s puts the copy in the internal folder it stands for"), *TargetPath), NewAssets[0].PackagePath.ToString(), FString(TEXT("/IKRigScriptingTests")));
		const UAnimSequence* Copy = Cast<UAnimSequence>(NewAssets[0].GetAsset());
		if (TestNotNull(*FString::Printf(TEXT("A batch into %s returns a copy that loads"), *TargetPath), Copy) && Copy)
		{
			TestTrue(*FString::Printf(TEXT("A batch into %s retargets the copy onto the target skeleton"), *TargetPath), Copy->GetSkeleton() == Fixture.Target.Skeleton.Get());
		}
	}
	TestFalse(TEXT("Nothing is created under the virtual folder's name"), IsAnyAssetInFolder(VirtualFolder));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetVirtualResultsTest, "Animation.IKRig.Scripting.BatchRetarget.ReturnsVirtualPathsForAVirtualTarget", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchRetargetVirtualResultsTest, "Animation.IKRig.Scripting.BatchRetarget.ReturnsVirtualPathsForAVirtualTarget", TEXT("[Retargeting]"))

bool FIKRigBatchRetargetVirtualResultsTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;
	const FScopedTestVirtualPaths VirtualPaths;
	if (!TestNotNull(TEXT("Content Browser data subsystem"), VirtualPaths.ContentBrowserData) || !VirtualPaths.ContentBrowserData)
	{
		return false;
	}
	const FString VirtualFolder = VirtualPaths.ToVirtual(TEXT("/IKRigScriptingTests"));
	if (!TestTrue(TEXT("The test mount shows under the forced virtual folder"), VirtualFolder == FScopedTestVirtualPaths::VirtualTestFolder))
	{
		return false;
	}

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller) || !Fixture.Controller)
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// a sequence that retargets and an asset that is skipped
	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { FAssetData(Sequence.Get()), FAssetData(Fixture.Source.Skeleton.Get()) });
	Inputs.TargetPath = VirtualFolder;
	TArray<FIKRetargetBatchAssetResult> Results;
	const FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
	TestRaisedNothing(*this, TEXT("A batch into a virtual folder raises nothing"), Raised);
	if (!TestEqual(TEXT("One result per requested asset"), Results.Num(), 2))
	{
		return false;
	}

	// the retargeted asset's path is the virtual one, and the asset data is the real, internal one, which loads
	const FIKRetargetBatchAssetResult& Retargeted = Results[0];
	TestEqual(TEXT("The sequence is retargeted"), Retargeted.Status, EIKRetargetBatchAssetStatus::Retargeted);
	const FString CopyName = Retargeted.RetargetedAsset.AssetName.ToString();
	const FString ExpectedVirtualPath = FString::Printf(TEXT("%s/%s.%s"), *VirtualFolder, *CopyName, *CopyName);
	AddInfo(FString::Printf(TEXT("RetargetedAssetPath is %s, the asset is %s"), *Retargeted.RetargetedAssetPath, *Retargeted.RetargetedAsset.GetObjectPathString()));
	TestEqual(TEXT("RetargetedAssetPath is the copy's virtual object path"), Retargeted.RetargetedAssetPath, ExpectedVirtualPath);
	TestEqual(TEXT("RetargetedAsset is in the internal folder"), Retargeted.RetargetedAsset.PackagePath.ToString(), FString(TEXT("/IKRigScriptingTests")));
	const UAnimSequence* Copy = Cast<UAnimSequence>(Retargeted.RetargetedAsset.GetAsset());
	if (TestNotNull(TEXT("RetargetedAsset loads"), Copy) && Copy)
	{
		TestTrue(TEXT("The copy uses the target skeleton"), Copy->GetSkeleton() == Fixture.Target.Skeleton.Get());
	}
	TestTrue(TEXT("SourceAsset is the internal source asset"), Retargeted.SourceAsset == FAssetData(Sequence.Get()));

	// an asset with no copy has no path
	TestEqual(TEXT("The skeleton is skipped"), Results[1].Status, EIKRetargetBatchAssetStatus::Skipped);
	TestTrue(TEXT("The skipped asset has no RetargetedAssetPath"), Results[1].RetargetedAssetPath.IsEmpty());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetInternalResultsTest, "Animation.IKRig.Scripting.BatchRetarget.InternalTargetPathReturnsInternalPaths", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchRetargetInternalResultsTest, "Animation.IKRig.Scripting.BatchRetarget.InternalTargetPathReturnsInternalPaths", TEXT("[Retargeting]"))

bool FIKRigBatchRetargetInternalResultsTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;
	// the virtual layout differs from the internal one, so an internal path that was taken for a virtual one would show
	const FScopedTestVirtualPaths VirtualPaths;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller) || !Fixture.Controller)
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	for (const TCHAR* TargetPath : { TEXT("/IKRigScriptingTests"), TEXT("/IKRigScriptingTests/") })
	{
		FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { FAssetData(Sequence.Get()) });
		Inputs.TargetPath = TargetPath;

		TArray<FIKRetargetBatchAssetResult> Results;
		FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
		TestRaisedNothing(*this, *FString::Printf(TEXT("RunBatchRetargetWithResults into %s raises nothing"), TargetPath), Raised);
		if (TestEqual(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s has one result"), TargetPath), Results.Num(), 1))
		{
			const FIKRetargetBatchAssetResult& Result = Results[0];
			TestEqual(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s retargets the sequence"), TargetPath), Result.Status, EIKRetargetBatchAssetStatus::Retargeted);
			TestEqual(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s puts the copy there"), TargetPath), Result.RetargetedAsset.PackagePath.ToString(), FString(TEXT("/IKRigScriptingTests")));
			TestEqual(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s returns the internal object path"), TargetPath), Result.RetargetedAssetPath, Result.RetargetedAsset.GetObjectPathString());
			TestTrue(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s returns a path in the internal folder"), TargetPath), Result.RetargetedAssetPath.StartsWith(TEXT("/IKRigScriptingTests/")));
		}

		TArray<FAssetData> NewAssets;
		Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestRaisedNothing(*this, *FString::Printf(TEXT("RunBatchRetarget into %s raises nothing"), TargetPath), Raised);
		if (TestEqual(*FString::Printf(TEXT("RunBatchRetarget into %s creates one copy"), TargetPath), NewAssets.Num(), 1))
		{
			TestEqual(*FString::Printf(TEXT("RunBatchRetarget into %s puts the copy there"), TargetPath), NewAssets[0].PackagePath.ToString(), FString(TEXT("/IKRigScriptingTests")));
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetUnmountedTargetTest, "Animation.IKRig.Scripting.BatchRetarget.RefusesUnmountedTargetPath", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
REGISTER_SIMPLE_AUTOMATION_TEST_TAGS(FIKRigBatchRetargetUnmountedTargetTest, "Animation.IKRig.Scripting.BatchRetarget.RefusesUnmountedTargetPath", TEXT("[Retargeting]"))

bool FIKRigBatchRetargetUnmountedTargetTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;
	const FScopedTestVirtualPaths VirtualPaths;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller) || !Fixture.Controller)
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	const FAssetData SourceData(Sequence.Get());

	// a path under no mount point, and a virtual folder that holds no content folder of its own
	for (const TCHAR* TargetPath : { TEXT("/IKRigNotMounted/Retargeted"), TEXT("/All/IKRigVirtualTests") })
	{
		FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { SourceData });
		Inputs.TargetPath = TargetPath;
		Inputs.Prefix = TEXT("IKRigRefused_");
		const FString ExpectedReason = FString::Printf(TEXT("The target path %s is not in any content folder (it resolves to no mount point)."), TargetPath);

		TArray<FIKRetargetBatchAssetResult> Results;
		FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
		TestTrue(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s raises a script error named for it that names the path"), TargetPath),
			Raised.Contains(TEXT("RunBatchRetargetWithResults:")) && Raised.Contains(ExpectedReason));
		TestEqual(*FString::Printf(TEXT("RunBatchRetargetWithResults into %s returns no results"), TargetPath), Results.Num(), 0);

		TArray<FAssetData> NewAssets;
		Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestTrue(*FString::Printf(TEXT("RunBatchRetarget into %s raises a script error named for it that names the path"), TargetPath),
			Raised.Contains(TEXT("RunBatchRetarget:")) && Raised.Contains(ExpectedReason));
		TestEqual(*FString::Printf(TEXT("RunBatchRetarget into %s returns nothing"), TargetPath), NewAssets.Num(), 0);

		// nothing was duplicated, anywhere
		const FString CopyName = Inputs.Prefix + Sequence->GetName();
		TestFalse(*FString::Printf(TEXT("Nothing is created under %s"), TargetPath), IsAnyAssetInFolder(TargetPath));
		TestNull(*FString::Printf(TEXT("No copy of the sequence is made for %s"), TargetPath), FindFirstObject<UAnimSequence>(*CopyName, EFindFirstObjectOptions::ExactClass));
	}

	// the source is as it was
	TestTrue(TEXT("The source sequence keeps its skeleton"), Sequence->GetSkeleton() == Fixture.Source.Skeleton.Get());
	TestTrue(TEXT("The source sequence keeps its asset data"), FAssetData(Sequence.Get()) == SourceData);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetAdditiveSettingsTest, "Animation.IKRig.Scripting.BatchRetarget.CopyKeepsAdditiveSettingsAndCompresses", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FIKRigBatchRetargetAdditiveSettingsTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);
	ExpectBatchResultsWarnings(*this);
	FScopedTestMount Mount;

	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
	FScopedNonTransientTargetMesh NonTransientTarget(Fixture.Target.Mesh.Get());

	// The batch clears the additive settings of the copy before it retargets it, and restores them after. Both changes
	// wait for the compression in flight, which reads the additive settings.
	TStrongObjectPtr<UAnimSequence> BaseSequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	Sequence->SetAdditiveSettings(AAT_LocalSpaceBase, ABPT_AnimFrame, 1, BaseSequence.Get());

	FIKRetargetBatchOperationInputs Inputs = MakeBatchInputs(Fixture, { FAssetData(Sequence.Get()) });
	Inputs.bRetainAdditiveFlags = true;

	TArray<FIKRetargetBatchAssetResult> Results;
	const FString Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(Inputs); });
	TestRaisedNothing(*this, TEXT("A batch of an additive sequence raises nothing"), Raised);
	if (!TestEqual(TEXT("One result"), Results.Num(), 1) || !TestEqual(TEXT("The sequence is retargeted"), Results[0].Status, EIKRetargetBatchAssetStatus::Retargeted))
	{
		return false;
	}

	UAnimSequence* Copy = Cast<UAnimSequence>(Results[0].RetargetedAsset.GetAsset());
	if (!TestNotNull(TEXT("The copy is an animation sequence"), Copy))
	{
		return false;
	}

	TestEqual(TEXT("The copy keeps AdditiveAnimType"), static_cast<int32>(Copy->AdditiveAnimType.GetValue()), static_cast<int32>(AAT_LocalSpaceBase));
	TestEqual(TEXT("The copy keeps RefPoseType"), static_cast<int32>(Copy->RefPoseType.GetValue()), static_cast<int32>(ABPT_AnimFrame));
	TestEqual(TEXT("The copy keeps RefFrameIndex"), Copy->RefFrameIndex, 1);
	TestTrue(TEXT("The copy keeps its base sequence"), Copy->RefPoseSeq.Get() == BaseSequence.Get());

	Copy->WaitOnExistingCompression();
	TestTrue(TEXT("The copy has valid compressed data"), Copy->IsCompressedDataValid());
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
