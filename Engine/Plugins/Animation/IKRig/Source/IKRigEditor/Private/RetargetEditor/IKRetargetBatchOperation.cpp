// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RetargetEditor/IKRetargetBatchOperation.h"
#include "IKRigEditor.h"

#include "Engine/SkeletalMesh.h"
#include "Animation/AnimSequence.h"
#include "AnimationBlueprintLibrary.h"
#include "AnimPose.h"
#include "AssetCompilingManager.h"
#include "AssetToolsModule.h"
#include "AsyncFunctionResult/AsyncFunctionResultUtils.h"
#include "Containers/Ticker.h"
#include "ContentBrowserDataSubsystem.h"
#include "ContentBrowserModule.h"
#include "Editor.h"
#include "Editor/EditorEngineDelegates.h"
#include "EditorReimportHandler.h"
#include "EditorUndoClient.h"
#include "IContentBrowserDataModule.h"
#include "Misc/ITransaction.h"
#include "Misc/TransactionObjectEvent.h"
#include "RetargetEditor/IKRetargetEvaluationSubsystem.h"
#include "UObject/ObjectSaveContext.h"
#include "IContentBrowserSingleton.h"
#include "IKRigAssetVisibility.h"
#include "SSkeletonWidget.h"
#include "EditorFramework/AssetImportData.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/ScopedSlowTask.h"
#include "Retargeter/IKRetargeter.h"
#include "Retargeter/IKRetargetProcessor.h"
#include "RetargetEditor/IKRetargetFrameEvaluator.h"
#include "RetargetEditor/IKRetargetScopedEditorInstances.h"
#include "RetargetEditor/IKRetargeterController.h"
#include "RigEditor/IKRigAutoCharacterizer.h"
#include "RigEditor/IKRigAutoFBIK.h"
#include "RigEditor/IKRigController.h"
#include "Retargeter/RetargetOps/FKChainsOp.h"
#include "Retargeter/RetargetOps/PinBoneOp.h"
#include "Retargeter/RetargetOps/RootMotionGeneratorOp.h"
#include "Retargeter/RetargetOps/RunIKRigOp.h"
#include "ScopedTransaction.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Animation/AnimMontage.h"
#include "Retargeter/IKRetargetOps.h"
#include "ObjectTools.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Retargeter/RetargetOps/SpeedPlantingOp.h"
#include "CurveUtils.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimCurveTypes.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(IKRetargetBatchOperation)

#define LOCTEXT_NAMESPACE "RetargetBatchOperation"

namespace UE::IKRigEditor::Private
{
	// Returns why a batch retarget with these inputs could only produce static reference pose animations, or an empty string if
	// something can retarget. That is the case when no op is enabled, or when none of the enabled ops can run with these meshes.
	// Ops that retarget chains cannot run without source and target IK Rigs that match the meshes, but others (pin bone, curve remap, ...)
	// do not need an IK Rig, so this asks the ops rather than asking for IK Rigs.
	// The batch applies the override sets it names, and a set can override an op's bEnabled, so an op that is disabled in the asset can still run.
	static FString GetBatchRetargetBlocker(const FIKRetargetBatchOperationInputs& InInputs)
	{
		const UIKRetargeter& Retargeter = *InInputs.IKRetargetAsset;

		// The ops that an applied override set could change. A set brings its parents, as in the processor. The values are not looked at
		// (an override can be bound to a curve), because refusing a batch that would have retargeted is worse than letting one through.
		TSet<FName> OpsAnOverrideCanEnable;
		TSet<FName> OpsWithAnOverride;
		for (const FName& OverrideSetName : InInputs.InOverrideSetNames)
		{
			TSet<FName> VisitedSets;
			FName CurrentSetName = OverrideSetName;
			while (CurrentSetName != NAME_None && !VisitedSets.Contains(CurrentSetName))
			{
				VisitedSets.Add(CurrentSetName);
				const FRetargetOverrideSet* OverrideSet = Retargeter.GetOverrideSetByName(CurrentSetName);
				if (!OverrideSet)
				{
					break;
				}

				for (const FRetargetOpOverrides& OpOverrides : OverrideSet->OpOverrides)
				{
					if (OpOverrides.GetNumPropertyOverrides() > 0)
					{
						OpsWithAnOverride.Add(OpOverrides.OpName);
					}
					if (OpOverrides.HasPropertyOverride(GET_MEMBER_NAME_STRING_CHECKED(FIKRetargetOpSettingsBase, bEnabled)))
					{
						OpsAnOverrideCanEnable.Add(OpOverrides.OpName);
					}
				}
				CurrentSetName = OverrideSet->ParentName;
			}
		}
		const auto CanBeEnabled = [&OpsAnOverrideCanEnable](const FIKRetargetOpBase& Op)
		{
			return Op.IsEnabled() || OpsAnOverrideCanEnable.Contains(Op.GetName());
		};
		// a set can also change what an op needs to initialize, such as the IK Rig it uses, and the processor re-initializes after applying them
		const auto CanBeReady = [&OpsWithAnOverride](const FIKRetargetOpBase& Op)
		{
			return Op.IsInitialized() || OpsWithAnOverride.Contains(Op.GetName());
		};

		bool bAnyOpEnabled = false;
		for (const FInstancedStruct& OpStruct : Retargeter.GetRetargetOps())
		{
			const FIKRetargetOpBase* Op = OpStruct.GetPtr<FIKRetargetOpBase>();
			if (Op && CanBeEnabled(*Op))
			{
				bAnyOpEnabled = true;
				break;
			}
		}
		if (!bAnyOpEnabled)
		{
			return TEXT("it has no enabled ops");
		}

		// the meshes the batch will use (RunRetarget falls back to the IK Rigs' meshes the same way, and aborts by itself if it still has none)
		const UIKRigDefinition* SourceIKRig = Retargeter.GetIKRig(ERetargetSourceOrTarget::Source);
		const UIKRigDefinition* TargetIKRig = Retargeter.GetIKRig(ERetargetSourceOrTarget::Target);
		const USkeletalMesh* SourceMesh = InInputs.SourceMesh ? InInputs.SourceMesh.Get() : (SourceIKRig ? SourceIKRig->GetPreviewMesh() : nullptr);
		const USkeletalMesh* TargetMesh = InInputs.TargetMesh ? InInputs.TargetMesh.Get() : (TargetIKRig ? TargetIKRig->GetPreviewMesh() : nullptr);
		if (!SourceMesh || !TargetMesh)
		{
			return FString();
		}

		// initialize a processor the way the batch will, and look for an enabled op that is ready to run
		FRetargetProfile Profile;
		Profile.FillProfileWithAssetSettings(&Retargeter);
		FRetargetInitParameters Params;
		Params.SourceSkeletalMesh = SourceMesh;
		Params.TargetSkeletalMesh = TargetMesh;
		Params.RetargeterAsset = &Retargeter;
		Params.CustomProfile = &Profile;
		Params.bSuppressWarnings = true;
		const FScopedEditorInstancePointers KeepEditorInstances(Retargeter);
		FIKRetargetProcessor Processor;
		Processor.Initialize(Params);
		for (const FInstancedStruct& OpStruct : Processor.GetRetargetOps())
		{
			const FIKRetargetOpBase* Op = OpStruct.GetPtr<FIKRetargetOpBase>();
			if (Op && CanBeEnabled(*Op) && CanBeReady(*Op))
			{
				return FString();
			}
		}

		return TEXT("none of its enabled ops can run with these meshes (ops that retarget chains need source and target IK Rigs that match them)");
	}

	// The package path a batch's target path stands for. A path under a mount point is used as it is, so a package path behaves as it always
	// has; the Content Browser's virtual paths (/All/Game/...) are not under one, and are converted to the package path they stand for (the
	// first one when they stand for several, as in the Content Browser). Returns false if the path is in no content folder.
	static bool ResolveBatchTargetPath(const FString& InTargetPath, FString& OutPackagePath, bool& bOutWasVirtual)
	{
		bOutWasVirtual = false;
		if (FPackageName::IsValidPath(InTargetPath))
		{
			OutPackagePath = InTargetPath;
			return true;
		}

		const IContentBrowserDataModule* ContentBrowserDataModule = IContentBrowserDataModule::GetPtr();
		const UContentBrowserDataSubsystem* ContentBrowserData = ContentBrowserDataModule ? ContentBrowserDataModule->GetSubsystem() : nullptr;
		if (!ContentBrowserData)
		{
			return false;
		}

		// the Content Browser's virtual folders have no trailing slash
		FString VirtualPath = InTargetPath;
		while (VirtualPath.Len() > 1 && VirtualPath.EndsWith(TEXT("/")))
		{
			VirtualPath.LeftChopInline(1);
		}
		FString ConvertedPath;
		// other Content Browser data sources (classes, for example) also convert to an internal path that is not a package path
		if (ContentBrowserData->TryConvertVirtualPath(VirtualPath, ConvertedPath) != EContentBrowserPathType::Internal
			|| !FPackageName::IsValidPath(ConvertedPath))
		{
			return false;
		}
		OutPackagePath = ConvertedPath;
		bOutWasVirtual = true;
		return true;
	}

	// The object path the Content Browser shows for an asset, under the virtual folder it shows for the asset's package path
	static FString GetVirtualObjectPath(const FAssetData& InAsset)
	{
		const IContentBrowserDataModule* ContentBrowserDataModule = IContentBrowserDataModule::GetPtr();
		UContentBrowserDataSubsystem* ContentBrowserData = ContentBrowserDataModule ? ContentBrowserDataModule->GetSubsystem() : nullptr;
		if (!ContentBrowserData)
		{
			return InAsset.GetObjectPathString();
		}

		TStringBuilder<256> VirtualFolder;
		ContentBrowserData->ConvertInternalPathToVirtual(InAsset.PackagePath.ToString(), VirtualFolder);
		return FString::Printf(TEXT("%s/%s.%s"), *FString(VirtualFolder.ToView()), *FPackageName::GetShortName(InAsset.PackageName), *InAsset.AssetName.ToString());
	}

	// The folders, of InFolders, that the project's writable folder permissions do not let anyone write to (which UEFN restricts), checked as
	// AssetTools checks the folder of a new asset. Trailing slashes are ignored, and each folder is given once.
	static TArray<FString> GetFoldersThatAreNotWritable(const TArray<FString>& InFolders)
	{
		const IAssetTools& AssetTools = IAssetTools::Get();
		TArray<FString> NotWritable;
		for (FString Folder : InFolders)
		{
			while (Folder.Len() > 1 && Folder.EndsWith(TEXT("/")))
			{
				Folder.LeftChopInline(1);
			}
			if (!AssetTools.AllPassWritableFolderFilter({ Folder }))
			{
				NotWritable.AddUnique(Folder);
			}
		}
		return NotWritable;
	}

	// warns about the speed curves the sequences a batch retargeted did not have
	static void LogMissingSpeedCurves(const FRetargetFrameEvaluator& InEvaluator)
	{
		for (const TPair<FString, TSet<FName>>& Pair : InEvaluator.GetMissingSpeedCurves())
		{
			for (const FName& MissingCurve : Pair.Value)
			{
				UE_LOGF(LogIKRigEditor, Warning, "IK Retarget Batch Operation: Missing speed curve, %ls on sequence %ls.", *MissingCurve.ToString(), *Pair.Key);
			}
		}
	}
}

int32 UIKRetargetBatchOperation::GenerateAssetLists(const FIKRetargetBatchOperationContext& Context)
{
	// re-generate lists of selected and referenced assets
	AnimationAssetsToRetarget.Reset();
	AnimBlueprintsToRetarget.Reset();
	SkippedAssets.Reset();

	// an Anim Blueprint without a compiled class (ie, its parent class or a dependency is missing) cannot be duplicated, retargeted or compiled
	auto AddAnimBlueprint = [this](UAnimBlueprint* InAnimBlueprint)
	{
		if (InAnimBlueprint->GetAnimBlueprintGeneratedClass() == nullptr)
		{
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget skipped Anim Blueprint %ls. It has no compiled class, its parent class or an asset it depends on may be missing.", *InAnimBlueprint->GetPathName());
			RecordSkippedAsset(InAnimBlueprint, TEXT("It is an Animation Blueprint with no compiled class; its parent class or an asset it depends on may be missing."));
			return;
		}
		AnimBlueprintsToRetarget.AddUnique(InAnimBlueprint);
	};

	for (TWeakObjectPtr<UObject> AssetPtr : Context.AssetsToRetarget)
	{
		if (!AssetPtr.IsValid())
		{
			continue;
		}
		UObject* Asset = AssetPtr.Get();
		if (UAnimationAsset* AnimAsset = Cast<UAnimationAsset>(Asset))
		{
			AnimationAssetsToRetarget.AddUnique(AnimAsset);

			// sequences that are used within the montage need to be added as well to be duplicated. They will then
			// be replaced in UAnimMontage::ReplaceReferredAnimations
			if (UAnimMontage* AnimMontage = Cast<UAnimMontage>(AnimAsset))
			{
				// add segments
				for (const FSlotAnimationTrack& Track: AnimMontage->SlotAnimTracks)
				{
					for (const FAnimSegment& Segment: Track.AnimTrack.AnimSegments)
					{
						if (Segment.IsValid() && Segment.GetAnimReference())
						{
							AnimationAssetsToRetarget.AddUnique(Segment.GetAnimReference());
						}
					}
				}

				// add preview pose
				if (AnimMontage->PreviewBasePose)
				{
					AnimationAssetsToRetarget.AddUnique(AnimMontage->PreviewBasePose);
				}
			}
		}
		else if (UAnimBlueprint* AnimBlueprint = Cast<UAnimBlueprint>(Asset))
		{
			// Add parents blueprint. 
			UAnimBlueprint* ParentBP = (AnimBlueprint->ParentClass && AnimBlueprint->ParentClass->ClassGeneratedBy)
				? Cast<UAnimBlueprint>(AnimBlueprint->ParentClass->ClassGeneratedBy)
				: nullptr;
			while (ParentBP)
			{
				AddAnimBlueprint(ParentBP);
				ParentBP = (ParentBP->ParentClass && ParentBP->ParentClass->ClassGeneratedBy)
					? Cast<UAnimBlueprint>(ParentBP->ParentClass->ClassGeneratedBy)
					: nullptr;
			}
				
			AddAnimBlueprint(AnimBlueprint);
		}
		else
		{
			RecordSkippedAsset(Asset, TEXT("It is not an animation asset or an Animation Blueprint."));
		}
	}

	if (Context.bIncludeReferencedAssets)
	{
		// Grab assets from the blueprint.
		// Do this first as it can add complex assets to the retarget array which will need to be processed next.
		for (UAnimBlueprint* AnimBlueprint : AnimBlueprintsToRetarget)
		{
			if (IsValid(AnimBlueprint) && AnimBlueprint->GetAnimBlueprintGeneratedClass() != nullptr)
			{
				GetAllAnimationSequencesReferredInBlueprint(AnimBlueprint, AnimationAssetsToRetarget);
			}
		}

		int32 AssetIndex = 0;
		while (AssetIndex < AnimationAssetsToRetarget.Num())
		{
			UAnimationAsset* AnimAsset = AnimationAssetsToRetarget[AssetIndex++];
			if (IsValid(AnimAsset))
			{
				AnimAsset->HandleAnimReferenceCollection(AnimationAssetsToRetarget, true);
			}
		}
	}

	return AnimationAssetsToRetarget.Num() + AnimBlueprintsToRetarget.Num();
}

TArray<FString> UIKRetargetBatchOperation::GetAnimationsThatWouldComeOutEmpty() const
{
	// A sequence is evaluated on the source mesh to get the poses to retarget. With no frames there is nothing to evaluate, and with no skeleton
	// the evaluation gives no pose at all. Either way its duplicate would come out empty and look like a success.
	// NOTE: a sequence on a skeleton that is not compatible with the source mesh's is not counted: its bones are matched by name, so it comes out
	// animated (if not as intended), not empty.
	TArray<FString> EmptyAnimations;
	for (const UAnimationAsset* Asset : AnimationAssetsToRetarget)
	{
		const UAnimSequence* Sequence = Cast<UAnimSequence>(Asset);
		if (!Sequence)
		{
			continue; // other animation assets only have their skeleton swapped
		}

		if (!Sequence->GetSkeleton())
		{
			EmptyAnimations.Add(FString::Printf(TEXT("%s (has no skeleton)"), *Sequence->GetName()));
		}
		else if (Sequence->GetNumberOfSampledKeys() <= 0)
		{
			EmptyAnimations.Add(FString::Printf(TEXT("%s (has no frames)"), *Sequence->GetName()));
		}
	}
	return EmptyAnimations;
}

void UIKRetargetBatchOperation::DuplicateRetargetAssets(
	const FIKRetargetBatchOperationContext& Context,
	FScopedSlowTask& Progress)
{
	Progress.EnterProgressFrame(1.f, FText(LOCTEXT("DuplicatingBatchRetarget", "Duplicating animation assets...")));
	
	UPackage* DestinationPackage = Context.TargetMesh->GetOutermost();

	TArray<UAnimationAsset*> AnimationAssetsToDuplicate = AnimationAssetsToRetarget;
	TArray<UAnimBlueprint*> AnimBlueprintsToDuplicate = AnimBlueprintsToRetarget;

	// We only want to duplicate unmapped assets, so we remove mapped assets from the list we're duplicating
	for (TPair<UAnimationAsset*, UAnimationAsset*>& Pair : RemappedAnimAssets)
	{
		AnimationAssetsToDuplicate.Remove(Pair.Key);
	}

	// duplicate each asset individually (not done as a batch so user can cancel)
	for (UAnimationAsset* Asset : AnimationAssetsToDuplicate)
	{
		if (Progress.ShouldCancel())
		{
			return;
		}

		FString AssetName = Asset->GetName();
		Progress.EnterProgressFrame(1.f, FText::Format(LOCTEXT("DuplicatingAnimation", "Duplicating animation: {0}"), FText::FromString(AssetName)));

		// if user wants to export files to the same location as the source, then replace the FolderPath in the duplication rule
		FNameDuplicationRule NameRule = Context.NameRule;
		if (Context.bUseSourcePath)
		{
			NameRule.FolderPath = FPackageName::GetLongPackagePath(Asset->GetPathName()) / TEXT("");
		}
		
		TMap<UAnimationAsset*, UAnimationAsset*> DuplicateMap = DuplicateAssets<UAnimationAsset>({Asset}, DestinationPackage, &NameRule);
		DuplicatedAnimAssets.Append(DuplicateMap);
	}
	for (UAnimBlueprint* Asset : AnimBlueprintsToDuplicate)
	{
		if (Progress.ShouldCancel())
		{
			return;
		}

		FString AssetName = Asset->GetName();
		Progress.EnterProgressFrame(1.f, FText::Format(LOCTEXT("DuplicatingBlueprint", "Duplicating blueprint: {0}"), FText::FromString(AssetName)));

		// if user wants to export files to the same location as the source, then replace the FolderPath in the duplication rule
		FNameDuplicationRule NameRule = Context.NameRule;
		if (Context.bUseSourcePath)
		{
			NameRule.FolderPath = FPackageName::GetLongPackagePath(Asset->GetPathName()) / TEXT("");
		}
		
		TMap<UAnimBlueprint*, UAnimBlueprint*> DuplicateMap = DuplicateAssets<UAnimBlueprint>({Asset}, DestinationPackage, &NameRule);
		DuplicatedBlueprints.Append(DuplicateMap);
	}

	// If we are moving the new asset to a different directory we need to fixup the reimport path.
	// This should only effect source FBX paths within the project.
	if (!Context.NameRule.FolderPath.IsEmpty())
	{
		for (TPair<UAnimationAsset*, UAnimationAsset*>& Pair : DuplicatedAnimAssets)
		{
			UAnimSequence* SourceSequence = Cast<UAnimSequence>(Pair.Key);
			UAnimSequence* DestinationSequence = Cast<UAnimSequence>(Pair.Value);
			if (!(SourceSequence && DestinationSequence))
			{
				continue;
			}
			
			for (int index = 0; index < SourceSequence->AssetImportData->SourceData.SourceFiles.Num(); index++)
			{
				const FString& RelativeFilename = SourceSequence->AssetImportData->SourceData.SourceFiles[index].RelativeFilename;
				const FString OldPackagePath = FPackageName::GetLongPackagePath(SourceSequence->GetPathName()) / TEXT("");
				const FString NewPackagePath = FPackageName::GetLongPackagePath(DestinationSequence->GetPathName()) / TEXT("");
				const FString AbsoluteSrcPath = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(OldPackagePath));
				const FString SrcFile = AbsoluteSrcPath / RelativeFilename;
				const bool bSrcFileExists = FPlatformFileManager::Get().GetPlatformFile().FileExists(*SrcFile);
				if (!bSrcFileExists || (NewPackagePath == OldPackagePath))
				{
					continue;
				}

				FString BasePath = FPackageName::LongPackageNameToFilename(OldPackagePath);
				FString OldSourceFilePath = FPaths::ConvertRelativePathToFull(BasePath, RelativeFilename);
				TArray<FString> Paths;
				Paths.Add(OldSourceFilePath);
				
				// update the FBX reimport file path
				FReimportManager::Instance()->UpdateReimportPaths(DestinationSequence, Paths);
			}
		}
	}

	// Remapped assets needs the duplicated ones added
	RemappedAnimAssets.Append(DuplicatedAnimAssets);

	DuplicatedAnimAssets.GenerateValueArray(AnimationAssetsToRetarget);
	DuplicatedBlueprints.GenerateValueArray(AnimBlueprintsToRetarget);
}

namespace UE::IKRigEditor::Private
{
	static void DeleteCopiesOfARun(const TArray<UObject*>& InCopies);

#if WITH_DEV_AUTOMATION_TESTS
	// Lets a test make InitializeBatchProcessor fail after the checks that run before anything is duplicated, which no real setup does.
	bool GFailBatchProcessorForTests = false;
#endif

	// Why a run that duplicated its assets retargeted none of them: the retargeter could not be initialized with the meshes. The sync and async
	// runs both delete their copies then.
	static FString GetRetargeterNotInitializedReason(const UIKRetargeter* InRetargeter)
	{
		return FString::Printf(TEXT("The IK Retargeter%s could not be initialized with these meshes, so nothing was retargeted, and the copies the run made were deleted."),
			InRetargeter ? *FString::Printf(TEXT(", %s,"), *InRetargeter->GetName()) : TEXT(""));
	}
}

void UIKRetargetBatchOperation::RetargetAssets(
	const FIKRetargetBatchOperationContext& Context,
	FScopedSlowTask& Progress)
{
	TArray<FAdditiveRetargetSettings> SettingsToRestoreAfterRetarget;
	if (!PrepareDuplicatesForRetarget(Context, Progress, SettingsToRestoreAfterRetarget))
	{
		return;
	}

	// convert the animation using the IK retargeter. Initializing the processor points the retargeter's ops at the processor's copies (the
	// Retarget Editor reads them), so the pointers are put back after the processor goes away.
	TOptional<UE::IKRigEditor::Private::FScopedEditorInstancePointers> KeepEditorInstances;
	if (Context.IKRetargetAsset)
	{
		KeepEditorInstances.Emplace(*Context.IKRetargetAsset);
	}
	FIKRetargetProcessor Processor;
	FRetargetProfile RetargetProfile;
	if (!InitializeBatchProcessor(Context, RetargetProfile, Processor))
	{
		FailRunWithoutRetargeting(UE::IKRigEditor::Private::GetRetargeterNotInitializedReason(Context.IKRetargetAsset));
		return;
	}

	ConvertAnimation(Context, Processor, Progress);

	FinishRetargetAssets(Context, Processor, SettingsToRestoreAfterRetarget, Progress);
}

bool UIKRetargetBatchOperation::PrepareDuplicatesForRetarget(
	const FIKRetargetBatchOperationContext& Context,
	FScopedSlowTask& Progress,
	TArray<FAdditiveRetargetSettings>& OutSettingsToRestore)
{
	USkeleton* NewSkeleton = Context.TargetMesh->GetSkeleton();

	for (UAnimationAsset* AssetToRetarget : AnimationAssetsToRetarget)
	{
		if (Progress.ShouldCancel())
		{
			return false;
		}
		
		// prepare animation sequence asset to receive retargeted animation
		if (UAnimSequence* AnimSequenceToRetarget = Cast<UAnimSequence>(AssetToRetarget))
		{
			FString AssetName = AnimSequenceToRetarget->GetName();
			Progress.EnterProgressFrame(1.f, FText::Format(LOCTEXT("PreparingAsset", "Preparing asset: {0}"), FText::FromString(AssetName)));

			// reset all additive animation properties to ensure WYSIWYG playback of additive anims between retargeter and sequence
			// (before the bracket below, because the reset compresses the sequence again and must not read a partly edited model)
			FAdditiveRetargetSettings SequenceSettings;
			SequenceSettings.PrepareForRetarget(AnimSequenceToRetarget);
			OutSettingsToRestore.Add(SequenceSettings);

			// clear transform curves since those curves won't work in new skeleton
			IAnimationDataController& Controller = AnimSequenceToRetarget->GetController();
			constexpr bool bShouldTransact = false;
			Controller.OpenBracket(FText::FromString("Preparing for retargeted animation."), bShouldTransact);
			Controller.RemoveAllCurvesOfType(ERawCurveTrackTypes::RCT_Transform, bShouldTransact);
			
			// set the retarget source to the target skeletal mesh
			AnimSequenceToRetarget->RetargetSource = NAME_None;
			AnimSequenceToRetarget->SetRetargetSourceAsset(Context.TargetMesh);

			// removes all bone tracks and add those that exist in the target skeleton
			Controller.RemoveAllBoneTracks(bShouldTransact);
			Controller.UpdateWithSkeleton(NewSkeleton, bShouldTransact);

			// done editing sequence data, close bracket
			Controller.CloseBracket(bShouldTransact);
		}

		// replace references to other animation
		AssetToRetarget->ReplaceReferredAnimations(RemappedAnimAssets);
		AssetToRetarget->SetSkeleton(NewSkeleton);
		AssetToRetarget->SetPreviewMesh(Context.TargetMesh);
	}

	// Call PostEditChange after the references of all assets were replaced, to prevent order dependence of post edit
	// change hooks. If PostEditChange is called right after ReplaceReferredAnimations it can access references that are
	// still queued for retarget and follow the current asset in the array.
	for (UAnimationAsset* AssetToRetarget : AnimationAssetsToRetarget)
	{
		if (Progress.ShouldCancel())
		{
			return false;
		}

		// force updating of the retarget pose, this is normally done on PreSave() but is guarded against procedural saves
		if (UAnimSequence* AnimSequenceToRetarget = Cast<UAnimSequence>(AssetToRetarget))
		{
			AnimSequenceToRetarget->UpdateRetargetSourceAssetData();
		}

		AssetToRetarget->PostEditChange();
		AssetToRetarget->MarkPackageDirty();
	}
	return true;
}

bool UIKRetargetBatchOperation::InitializeBatchProcessor(
	const FIKRetargetBatchOperationContext& Context,
	FRetargetProfile& OutProfile,
	FIKRetargetProcessor& OutProcessor)
{
	OutProfile.FillProfileWithAssetSettings(Context.IKRetargetAsset);
	// initialize the retarget processor
	FRetargetInitParameters Params;
	Params.SourceSkeletalMesh = Context.SourceMesh;
	Params.TargetSkeletalMesh = Context.TargetMesh;
	Params.RetargeterAsset = Context.IKRetargetAsset;
	Params.CustomProfile = &OutProfile;
	Params.bSuppressWarnings = false;
	OutProcessor.Initialize(Params);
	bool bIsInitialized = OutProcessor.IsInitialized();
#if WITH_DEV_AUTOMATION_TESTS
	bIsInitialized = bIsInitialized && !UE::IKRigEditor::Private::GFailBatchProcessorForTests;
#endif
	if (!bIsInitialized)
	{
		UE_LOGF(LogIKRigEditor, Warning, "Unable to initialize the IK Retargeter. Newly created animations were not retargeted!");
		return false;
	}
	return true;
}

void UIKRetargetBatchOperation::FailRunWithoutRetargeting(const FString& InReason)
{
	RunFailure = InReason;

	// each asset that was duplicated fails with the reason, and its copy, which nothing was retargeted onto, is deleted
	for (const TPair<UAnimationAsset*, UAnimationAsset*>& Pair : DuplicatedAnimAssets)
	{
		RecordFailedAsset(Pair.Key, InReason);
	}
	for (const TPair<UAnimBlueprint*, UAnimBlueprint*>& Pair : DuplicatedBlueprints)
	{
		RecordFailedAsset(Pair.Key, InReason);
	}
	TArray<UObject*> Copies;
	GetNewAssets(Copies);
	// the lists hold the copies too, so they are cleared before the copies go
	AnimationAssetsToRetarget.Reset();
	AnimBlueprintsToRetarget.Reset();
	DuplicatedAnimAssets.Reset();
	DuplicatedBlueprints.Reset();
	RemappedAnimAssets.Reset();
	UE::IKRigEditor::Private::DeleteCopiesOfARun(Copies);

	// the batch window shows no other result for a run that stops here
	if (!IsRunningCommandlet() && !FApp::IsUnattended())
	{
		FNotificationInfo Notification(FText::Format(LOCTEXT("RetargeterNotInitialized", "Nothing was retargeted. {0}"), FText::FromString(InReason)));
		Notification.ExpireDuration = 8.0f;
		FSlateNotificationManager::Get().AddNotification(Notification);
	}
}

void UIKRetargetBatchOperation::FinishRetargetAssets(
	const FIKRetargetBatchOperationContext& Context,
	const FIKRetargetProcessor& InProcessor,
	const TArray<FAdditiveRetargetSettings>& InSettingsToRestore,
	FScopedSlowTask& Progress)
{
	USkeleton* NewSkeleton = Context.TargetMesh->GetSkeleton();

	// optionally restore the additive flags
	if (Context.bRetainAdditiveFlags)
	{
		for (const FAdditiveRetargetSettings& SettingsToRestore : InSettingsToRestore)
		{
			SettingsToRestore.RestoreOnAsset();
		}
	}

	// convert all Animation Blueprints and compile
	for (UAnimBlueprint* AnimBlueprint : AnimBlueprintsToRetarget)
	{
		if (Progress.ShouldCancel())
		{
			return;
		}
		
		// replace skeleton
		AnimBlueprint->TargetSkeleton = NewSkeleton;
		// replace preview mesh (uses skeleton default otherwise)
		AnimBlueprint->SetPreviewMesh(Context.TargetMesh);

		// if they have parent blueprint, make sure to re-link to the new one also
		UAnimBlueprint* CurrentParentBP = AnimBlueprint->ParentClass
			? Cast<UAnimBlueprint>(AnimBlueprint->ParentClass->ClassGeneratedBy)
			: nullptr;
		if (CurrentParentBP)
		{
			UAnimBlueprint* const * ParentBP = DuplicatedBlueprints.Find(CurrentParentBP);
			if (ParentBP)
			{
				AnimBlueprint->ParentClass = (*ParentBP)->GeneratedClass;
			}
		}

		if(RemappedAnimAssets.Num() > 0)
		{
			ReplaceReferredAnimationsInBlueprint(AnimBlueprint, RemappedAnimAssets);
		}

		FBlueprintEditorUtils::RefreshAllNodes(AnimBlueprint);
		FKismetEditorUtilities::CompileBlueprint(AnimBlueprint, EBlueprintCompileOptions::SkipGarbageCollection);
		AnimBlueprint->PostEditChange();
		AnimBlueprint->MarkPackageDirty();
	}

	// apply any curve operations to duplicate sequences
	ApplyCurveOps(Context, InProcessor, Progress);
}

void UIKRetargetBatchOperation::ConvertAnimation(
	const FIKRetargetBatchOperationContext& Context,
	FIKRetargetProcessor& OutProcessor,
	FScopedSlowTask& Progress)
{
	// allocate target keyframe data
	TArray<FRawAnimSequenceTrack> BoneTracks;
	BoneTracks.SetNumZeroed(OutProcessor.GetSkeleton(ERetargetSourceOrTarget::Target).BoneNames.Num());

	// retargets each frame the same way as the scripting evaluation does (speed curves, bound curves, profile and override sets)
	UE::IKRigEditor::Private::FRetargetFrameEvaluator Evaluator(OutProcessor, *Context.IKRetargetAsset, Context.OverrideSetNames);

	// for each pair of source / target animation sequences
	for (TPair<UAnimationAsset*, UAnimationAsset*>& Pair : DuplicatedAnimAssets)
	{
		if (Progress.ShouldCancel())
		{
			return;
		}

		UAnimSequence* SourceSequence = Cast<UAnimSequence>(Pair.Key);
		UAnimSequence* TargetSequence = Cast<UAnimSequence>(Pair.Value);
		if (!(SourceSequence && TargetSequence))
		{
			continue;
		}

		if (!ConvertSequence(OutProcessor, Evaluator, BoneTracks, *SourceSequence, *TargetSequence, Progress))
		{
			return;
		}
	}

	UE::IKRigEditor::Private::LogMissingSpeedCurves(Evaluator);
}

bool UIKRetargetBatchOperation::ConvertSequence(
	FIKRetargetProcessor& InProcessor,
	UE::IKRigEditor::Private::FRetargetFrameEvaluator& InEvaluator,
	TArray<FRawAnimSequenceTrack>& InOutBoneTracks,
	UAnimSequence& InSourceSequence,
	UAnimSequence& InTargetSequence,
	FScopedSlowTask& Progress)
{
	// target skeleton data
	const FRetargetSkeleton& TargetSkeleton = InProcessor.GetSkeleton(ERetargetSourceOrTarget::Target);
	const TArray<FName>& TargetBoneNames = TargetSkeleton.BoneNames;
	const int32 NumTargetBones = TargetBoneNames.Num();
	InOutBoneTracks.SetNumZeroed(NumTargetBones);

	// increment progress bar
	FString AssetName = InTargetSequence.GetName();
	Progress.EnterProgressFrame(1.f, FText::Format(LOCTEXT("RunningBatchRetarget", "Retargeting animation asset: {0}"), FText::FromString(AssetName)));

	// update the sequence to use the new skeleton
	IAnimationDataController& TargetSeqController = InTargetSequence.GetController();
	constexpr bool bShouldTransact = false;
	TargetSeqController.OpenBracket(FText::FromString("Generating Retargeted Animation Data"), bShouldTransact);
	TargetSeqController.NotifyPopulated(); // must set bIsPopulated=true otherwise "UpdateWithSkeleton" will early out
	// this removes all bone tracks and reinitializes the FKControlRig to use the new skeleton.
	// NOTE: we do NOT ResetModel() because we want to keep curves and attributes from the source
	TargetSeqController.RemoveAllBoneTracks(bShouldTransact);
	TargetSeqController.UpdateWithSkeleton(const_cast<USkeleton*>(TargetSkeleton.SkeletalMesh->GetSkeleton()), bShouldTransact);

	// number of frames in this animation
	const int32 NumFrames = InSourceSequence.GetNumberOfSampledKeys();

	// BoneTracks arrays allocation
	for (int32 TargetBoneIndex=0; TargetBoneIndex<NumTargetBones; ++TargetBoneIndex)
	{
		InOutBoneTracks[TargetBoneIndex].PosKeys.SetNum(NumFrames);
		InOutBoneTracks[TargetBoneIndex].RotKeys.SetNum(NumFrames);
		InOutBoneTracks[TargetBoneIndex].ScaleKeys.SetNum(NumFrames);
	}

	// evaluate the source with the source mesh and reset playback of ops
	InEvaluator.BeginSequence(InSourceSequence);

	// retarget each frame's pose from source to target
	for (int32 FrameIndex=0; FrameIndex<NumFrames; ++FrameIndex)
	{
		if (Progress.ShouldCancel())
		{
			TargetSeqController.CloseBracket(bShouldTransact);
			return false;
		}

		// retarget this frame's pose from source to target
		const TArray<FTransform>& TargetComponentPose = InEvaluator.EvaluateFrame(FrameIndex);

		// convert to a local-space pose
		TArray<FTransform> TargetLocalPose = TargetComponentPose;
		TargetSkeleton.UpdateLocalTransformsBelowBone(0,TargetLocalPose, TargetComponentPose);

		// store key data for each bone
		for (int32 TargetBoneIndex=0; TargetBoneIndex<NumTargetBones; ++TargetBoneIndex)
		{
			const FTransform& LocalPose = TargetLocalPose[TargetBoneIndex];

			FRawAnimSequenceTrack& BoneTrack = InOutBoneTracks[TargetBoneIndex];

			BoneTrack.PosKeys[FrameIndex] = FVector3f(LocalPose.GetLocation());
			BoneTrack.RotKeys[FrameIndex] = FQuat4f(LocalPose.GetRotation().GetNormalized());
			BoneTrack.ScaleKeys[FrameIndex] = FVector3f(LocalPose.GetScale3D());
		}

	} // END for each frame

	// add keys to bone tracks
	for (int32 TargetBoneIndex=0; TargetBoneIndex<NumTargetBones; ++TargetBoneIndex)
	{
		const FName& TargetBoneName = TargetBoneNames[TargetBoneIndex];

		const FRawAnimSequenceTrack& RawTrack = InOutBoneTracks[TargetBoneIndex];
		TargetSeqController.AddBoneCurve(TargetBoneName, bShouldTransact);
		TargetSeqController.SetBoneTrackKeys(TargetBoneName, RawTrack.PosKeys, RawTrack.RotKeys, RawTrack.ScaleKeys, bShouldTransact);
	}

	TargetSeqController.CloseBracket(bShouldTransact);
	return true;
}

void UIKRetargetBatchOperation::ApplyCurveOps(const FIKRetargetBatchOperationContext& Context, const FIKRetargetProcessor& InProcessor, FScopedSlowTask& Progress)
{
	USkeleton* SourceSkeleton = Context.SourceMesh->GetSkeleton();
	USkeleton* TargetSkeleton = Context.TargetMesh->GetSkeleton();

	// update progress bar
	Progress.EnterProgressFrame(1.f, FText(LOCTEXT("ApplyCurveOps", "Applying Curve Operations")));

	auto NoCurveOps = [](const TArray<FInstancedStruct>&InOpStack)
		{
			for (const FInstancedStruct& OpStruct : InOpStack)
			{
				const UStruct* StructType = OpStruct.GetScriptStruct();
				if (StructType && StructType->IsChildOf(FIKRetargetCurvesOpBase::StaticStruct()) &&
					OpStruct.Get<FIKRetargetCurvesOpBase>().HasCurveProcessing())
				{
					return false;
				}
			}

			return true;
		};

	const TArray<FInstancedStruct>& OpStack = Context.IKRetargetAsset->GetRetargetOps();

	// for each exported animation, apply any required operations to curves, but if no curve ops, skip entirely for efficiency
	if (NoCurveOps(OpStack))
	{
		return;
	}
	
	for (TPair<UAnimationAsset*, UAnimationAsset*>& Pair : DuplicatedAnimAssets)
	{
		UAnimSequence* SourceSequence = Cast<UAnimSequence>(Pair.Key);
		UAnimSequence* TargetSequence = Cast<UAnimSequence>(Pair.Value);
		if (!(SourceSequence && TargetSequence))
		{
			continue;
		}

		// increment progress bar
		if (Progress.ShouldCancel())
		{
			return;
		}

		// all curves were copied when we duplicated the animation sequence, so now we have to modify curves based upon the operations in the Op Stack
		IAnimationDataController& TargetSeqController = TargetSequence->GetController();
		constexpr bool bShouldTransact = false;
		TargetSeqController.OpenBracket(FText::FromString("Applying Curve Operations"), bShouldTransact);

		FIKRetargetCurvesOpBase::FFrameValues InputCurveFrameValues;
		FIKRetargetCurvesOpBase::FCurveData InputCurveMetaData;

		TArray<FFrameTime> InputFrameTimes;
		bool bLoadedData = FCurveUtils::LoadCurveValuesFromAnimSequence(SourceSequence, SourceSkeleton, InputCurveMetaData.Names, InputFrameTimes, InputCurveFrameValues, InputCurveMetaData.Flags, InputCurveMetaData.Colors);
		if (bLoadedData)
		{
			// Save a copy of the original (pre-op) per-frame values so we can detect which
			// curves were actually modified by a curve op. Unmodified curves will be copied
			// directly from source to preserve tangents and exact key times.
			const FIKRetargetCurvesOpBase::FFrameValues OriginalCurveFrameValues = InputCurveFrameValues;

			FIKRetargetCurvesOpBase::FFrameValues OutputCurveFrameValues;
			FIKRetargetCurvesOpBase::FCurveData OutputCurveMetaData;

			for (const FInstancedStruct& OpStruct : InProcessor.GetRetargetOps())
			{
				const UStruct* StructType = OpStruct.GetScriptStruct();
				if (StructType && StructType->IsChildOf(FIKRetargetCurvesOpBase::StaticStruct()))
				{
					const FIKRetargetCurvesOpBase& Op = OpStruct.Get<FIKRetargetCurvesOpBase>();
					if (Op.IsEnabled())
					{
						Op.ProcessAnimSequenceCurves(InputCurveMetaData, InputCurveFrameValues, OutputCurveMetaData, OutputCurveFrameValues);

						// Move everything so that it is input for the next stack op
						InputCurveMetaData = MoveTemp(OutputCurveMetaData);
						InputCurveFrameValues = MoveTemp(OutputCurveFrameValues);
					}
				}
			}

			// set the output values and metadata into the anim sequence
			// note that outputs are contained in the Input data variables since they are moved there after each operation
			const FFrameRate InputFrameRate = FCurveUtils::GetAnimSequenceRate(SourceSequence);
			AddCurveValuesToAnimSequence(SourceSequence, SourceSkeleton, TargetSkeleton, InputCurveMetaData, InputCurveFrameValues, OriginalCurveFrameValues, InputFrameRate, InputFrameTimes, bShouldTransact, TargetSeqController);
		}
			
		if(!bLoadedData)
		{
			UE_LOGF(LogIKRigEditor, Warning, "No animation curves found for retargeting in Anim Sequence: %ls", *SourceSequence->GetName());
		}

		TargetSeqController.CloseBracket(bShouldTransact);
	}
}


void UIKRetargetBatchOperation::AddCurveValuesToAnimSequence(
	const UAnimSequence* InSourceSequence,
	USkeleton* InSourceSkeleton,
	USkeleton* InTargetSkeleton,
	const FIKRetargetCurvesOpBase::FCurveData& InCurveMetaData,
	const FIKRetargetCurvesOpBase::FFrameValues& InCurveValuesPerFrame,
	const FIKRetargetCurvesOpBase::FFrameValues& InOriginalCurveValuesPerFrame,
	const FFrameRate& InFrameRate,
	const TArray<FFrameTime>& InFrameTimes,
	bool bInShouldTransact,
	IAnimationDataController& OutTargetSeqController) const
{
	// remove existing float curves, as we will replace them all
	OutTargetSeqController.RemoveAllCurvesOfType(ERawCurveTrackTypes::RCT_Float, bInShouldTransact);

	const IAnimationDataModel* SourceDataModel = InSourceSequence->GetDataModel();

	for (int32 CurveIndex = 0; CurveIndex < InCurveMetaData.Names.Num(); CurveIndex++)
	{
		const FName& CurveName = InCurveMetaData.Names[CurveIndex];
		FAnimationCurveIdentifier CurveId = UAnimationCurveIdentifierExtensions::GetCurveIdentifier(InTargetSkeleton, CurveName, ERawCurveTrackTypes::RCT_Float);

		if (!CurveId.IsValid())
		{
			continue;
		}

		OutTargetSeqController.AddCurve(CurveId, InCurveMetaData.Flags[CurveIndex], bInShouldTransact);

		// Detect whether this curve was modified by any curve op by comparing the final
		// per-frame values against the original values loaded from source.
		bool bCurveWasModified = InCurveValuesPerFrame.Num() != InOriginalCurveValuesPerFrame.Num();
		if (!bCurveWasModified)
		{
			for (int32 FrameIndex = 0; FrameIndex < InCurveValuesPerFrame.Num() && !bCurveWasModified; FrameIndex++)
			{
				const TOptional<float> Original = InOriginalCurveValuesPerFrame[FrameIndex].IsValidIndex(CurveIndex) ? InOriginalCurveValuesPerFrame[FrameIndex][CurveIndex] : TOptional<float>();
				const TOptional<float> Modified = InCurveValuesPerFrame[FrameIndex].IsValidIndex(CurveIndex) ? InCurveValuesPerFrame[FrameIndex][CurveIndex] : TOptional<float>();
				if (Original.IsSet() != Modified.IsSet() || (Original.IsSet() && !FMath::IsNearlyEqual(Original.GetValue(), Modified.GetValue())))
				{
					bCurveWasModified = true;
				}
			}
		}

		if (!bCurveWasModified)
		{
			// Curve was not modified by any op — copy keys directly from source to preserve
			// tangents and exact key times (including negative-frame keys).
			const FAnimationCurveIdentifier SourceCurveId = UAnimationCurveIdentifierExtensions::FindCurveIdentifier(InSourceSkeleton, CurveName, ERawCurveTrackTypes::RCT_Float);
			if (const FFloatCurve* SourceCurve = SourceDataModel->FindFloatCurve(SourceCurveId))
			{
				for (const FRichCurveKey& Key : SourceCurve->FloatCurve.Keys)
				{
					OutTargetSeqController.SetCurveKey(CurveId, Key, bInShouldTransact);
				}
			}
		}
		else
		{
			// Curve was modified by a curve op — write baked per-frame values.
			// Tangent data is not preserved in this path as the op pipeline works on
			// sampled values rather than spline keys.
			for (int32 FrameIndex = 0; FrameIndex < InFrameTimes.Num(); FrameIndex++)
			{
				const double Time = InFrameRate.AsSeconds(InFrameTimes[FrameIndex]);
				const TOptional<float> Value = InCurveValuesPerFrame[FrameIndex][CurveIndex];
				if (Value.IsSet())
				{
					OutTargetSeqController.SetCurveKey(CurveId, FRichCurveKey(static_cast<float>(Time), Value.GetValue()), bInShouldTransact);
				}
			}
		}

		OutTargetSeqController.SetCurveColor(CurveId, InCurveMetaData.Colors[CurveIndex], bInShouldTransact);
	}
}


void UIKRetargetBatchOperation::OverwriteExistingAssets(const FIKRetargetBatchOperationContext& Context, FScopedSlowTask& Progress)
{
	if (!Context.bOverwriteExistingFiles)
	{
		return;
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::Get().LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	FAssetToolsModule& AssetToolsModule = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");

	// for each retargeted asset, check if we need to replace an existing asset (one with the desired name, same location, same type)
	for (TPair<UAnimationAsset*, UAnimationAsset*>& Pair : DuplicatedAnimAssets)
	{
		UAnimationAsset* OldAsset = Pair.Key;
		UAnimationAsset* NewAsset = Pair.Value;
		
		// get desired name
		FString DesiredObjectName = Context.NameRule.Rename(OldAsset);
		if (NewAsset->GetName() == DesiredObjectName)
		{
			// asset was not renamed due to collision with existing asset, so there's nothing to replace
			continue;
		}

		// destination path
		FString PathName = FPackageName::GetLongPackagePath(NewAsset->GetPathName());
		FString DesiredPackageName = PathName + "/" + DesiredObjectName;
		FString DesiredObjectPath = DesiredPackageName + "." + DesiredObjectName;
		FAssetData AssetDataToReplace = AssetRegistryModule.Get().GetAssetByObjectPath(FSoftObjectPath(DesiredObjectPath));
		const bool bHasDuplicateToReplace = AssetDataToReplace.IsValid() && AssetDataToReplace.GetAsset()->GetClass() == OldAsset->GetClass();
		if (!bHasDuplicateToReplace)
		{
			// this could happen if the desired name was already in use by a different asset type
			continue;
		}

		// reroute all references from old asset to new asset
		UObject* AssetToReplace = AssetDataToReplace.GetAsset();
		TArray<UObject*> AssetsToReplace = {AssetToReplace};
		ObjectTools::ForceReplaceReferences(NewAsset, AssetsToReplace);
		
		// delete the old asset
		ObjectTools::ForceDeleteObjects({AssetToReplace}, false /*bShowConfirmation*/);
			
		// rename the new asset with the desired name
		FString CurrentAssetPath = NewAsset->GetPathName();
		TArray<FAssetRenameData> AssetsToRename = { FAssetRenameData(CurrentAssetPath, DesiredObjectPath) };
		AssetToolsModule.Get().RenameAssets(AssetsToRename);
	}
}

void UIKRetargetBatchOperation::NotifyUserOfResults(
	const FIKRetargetBatchOperationContext& Context,
	FScopedSlowTask& Progress) const
{
	// skip UI interaction if batch retargeter is ran in headless mode
	if (IsRunningCommandlet() || FApp::IsUnattended() )
	{
		return;
	}

	// a run that failed before retargeting has told the user why, and has no copies to show (see FailRunWithoutRetargeting)
	if (!RunFailure.IsEmpty())
	{
		return;
	}
	
	// gather newly created objects
	TArray<UObject*> NewAssets;
	GetNewAssets(NewAssets);
	
	// select all new assets and show in the content browser
	TArray<FAssetData> CurrentSelection;
	for(UObject* NewObject : NewAssets)
	{
		if (NewObject)
		{
			CurrentSelection.Add(FAssetData(NewObject));
		}
	}
	const FContentBrowserModule& ContentBrowserModule = FModuleManager::Get().LoadModuleChecked<FContentBrowserModule>("ContentBrowser");
	ContentBrowserModule.Get().SyncBrowserToAssets(CurrentSelection);

	// create pop-up notification in editor UI
	constexpr float NotificationDuration = 5.0f;
	if (Progress.ShouldCancel())
	{
		Progress.EnterProgressFrame(1.f, FText(LOCTEXT("CancelledBatchRetarget", "Cancelled.")));
		
		// notify user that retarget was cancelled
		FNotificationInfo Notification(FText::GetEmpty());
		Notification.ExpireDuration = NotificationDuration;
		Notification.Text = FText(LOCTEXT("BatchRetargetCancelled", "Batch retarget cancelled."));
		FSlateNotificationManager::Get().AddNotification(Notification);
	}
	else
	{
		Progress.EnterProgressFrame(1.f, FText(LOCTEXT("DoneBatchRetarget", "Duplicate and retarget complete!")));
		
		// log details of what assets were created
		for (const UObject* NewAsset : NewAssets)
		{
			if (NewAsset)
			{
				UE_LOGF(LogIKRigEditor, Verbose, "Duplicate and Retarget - New Asset Created: %ls", *NewAsset->GetName());
			}
		}
	
		// notify user that retarget completed
		// Guard against a null TargetMesh so the notification does not crash even
		// if the batch context was populated without a target mesh set.
		const FString TargetMeshName = Context.TargetMesh
			? Context.TargetMesh->GetName()
			: FString(TEXT("Unknown"));
		FNotificationInfo Notification(FText::GetEmpty());
		Notification.ExpireDuration = NotificationDuration;
		Notification.Text = FText::Format(
			LOCTEXT("MultiNonDuplicatedAsset", "{0} assets were retargeted to new skeleton {1}. See Output for details."),
			FText::AsNumber(NewAssets.Num()),
			FText::FromString(TargetMeshName));
		FSlateNotificationManager::Get().AddNotification(Notification);
	}
}

void UIKRetargetBatchOperation::GetNewAssets(TArray<UObject*>& NewAssets) const
{
	// Filter nulls at the source so every consumer (NotifyUserOfResults's two
	// loops, CleanupIfCancelled, etc.) is automatically protected. Null values
	// can appear in DuplicatedAnimAssets / DuplicatedBlueprints when
	// EditorAnimUtils::DuplicateAssets<AssetType> does Cast<AssetType>(Value)
	// on a duplicated object of a different type and inserts the resulting
	// nullptr into the return map. Consumers subsequently dereferencing that
	// entry (e.g. FAssetData(NewObject) -> UObject::GetAssetRegistryTags, or
	// NewAsset->GetName()) crashed reading address 0x0 (UE-368234).
	TArray<UAnimationAsset*> NewAnims;
	DuplicatedAnimAssets.GenerateValueArray(NewAnims);
	for (UAnimationAsset* NewAnim : NewAnims)
	{
		if (NewAnim)
		{
			NewAssets.Add(NewAnim);
		}
	}

	TArray<UAnimBlueprint*> NewBlueprints;
	DuplicatedBlueprints.GenerateValueArray(NewBlueprints);
	for (UAnimBlueprint* NewBlueprint : NewBlueprints)
	{
		if (NewBlueprint)
		{
			NewAssets.Add(NewBlueprint);
		}
	}
}

void UIKRetargetBatchOperation::CleanupIfCancelled(const FScopedSlowTask& Progress) const
{
	if (!Progress.ShouldCancel())
	{
		return;
	}

	// get list of all the assets that were created
	// (to be removed after being cancelled)
	TArray<UObject*> NewAssets;
	GetNewAssets(NewAssets);
	
	// delete any newly created assets
	constexpr bool bShowConfirmation = true;
	ObjectTools::DeleteObjects(NewAssets, bShowConfirmation);
}

void FAdditiveRetargetSettings::PrepareForRetarget(UAnimSequence* InSequenceAsset)
{
	if (!ensure(InSequenceAsset))
	{
		return;
	}

	SequenceAsset = InSequenceAsset;

	// store setting values
	AdditiveAnimType = SequenceAsset->AdditiveAnimType;
	RefPoseType = SequenceAsset->RefPoseType;
	RefFrameIndex = SequenceAsset->RefFrameIndex;
	RefPoseSeq = SequenceAsset->RefPoseSeq;

	// remove all additive settings so that retarget happens on base motion
	// (the setter waits for the compression in flight, which reads the additive settings)
	SequenceAsset->SetAdditiveSettings(AAT_None, ABPT_None, 0, nullptr);
}

void FAdditiveRetargetSettings::RestoreOnAsset() const
{
	if (!ensure(SequenceAsset))
	{
		return;
	}
		
	// the setter waits for the compression in flight, which reads the additive settings
	SequenceAsset->SetAdditiveSettings(AdditiveAnimType, RefPoseType, RefFrameIndex, RefPoseSeq);
}

TArray<FAssetData> UIKRetargetBatchOperation::RunBatchRetarget(const FIKRetargetBatchOperationInputs& Inputs)
{
	return RunBatchRetargetInternal(Inputs, TEXT("RunBatchRetarget"), nullptr);
}

TArray<FIKRetargetBatchAssetResult> UIKRetargetBatchOperation::RunBatchRetargetWithResults(const FIKRetargetBatchOperationInputs& Inputs)
{
	TArray<FIKRetargetBatchAssetResult> Results;
	RunBatchRetargetInternal(Inputs, TEXT("RunBatchRetargetWithResults"), &Results);
	return Results;
}

void UIKRetargetBatchOperation::RecordSkippedAsset(const UObject* InAsset, const FString& InReason)
{
	if (!SkippedAssets.ContainsByPredicate([InAsset](const FBatchAssetRecord& Record) { return Record.Asset == InAsset; }))
	{
		SkippedAssets.Add({ InAsset, FAssetData(InAsset), InReason });
	}
}

void UIKRetargetBatchOperation::RecordFailedAsset(const UObject* InAsset, const FString& InReason)
{
	// the asset may be deleted already, so the data comes from the record made while it was loaded
	if (FailedAssets.ContainsByPredicate([InAsset](const FBatchAssetRecord& Record) { return Record.Asset == InAsset; }))
	{
		return;
	}
	const FBatchAssetRecord* Source = SourceAssets.FindByPredicate([InAsset](const FBatchAssetRecord& Record) { return Record.Asset == InAsset; });
	FailedAssets.Add({ InAsset, Source ? Source->Data : FAssetData(), InReason });
}

void UIKRetargetBatchOperation::GetAssetResults(TArray<TPair<const UObject*, FIKRetargetBatchAssetResult>>& OutResults) const
{
	// the requested assets first, then the ones the batch took in because they are referenced
	TArray<const FBatchAssetRecord*> Handled;
	auto AddRecord = [&Handled](const FBatchAssetRecord& Record)
	{
		if (!Handled.ContainsByPredicate([&Record](const FBatchAssetRecord* Other) { return Other->Asset == Record.Asset; }))
		{
			Handled.Add(&Record);
		}
	};
	for (const FBatchAssetRecord& Record : RequestedAssets)
	{
		AddRecord(Record);
	}
	const int32 NumRequested = Handled.Num();
	for (const FBatchAssetRecord& Record : SourceAssets)
	{
		AddRecord(Record);
	}
	for (const FBatchAssetRecord& Record : SkippedAssets)
	{
		AddRecord(Record);
	}

	for (int32 Index = 0; Index < Handled.Num(); ++Index)
	{
		const FBatchAssetRecord& Record = *Handled[Index];
		FIKRetargetBatchAssetResult Result;
		Result.SourceAsset = Record.Data;
		Result.bWasRequested = Index < NumRequested;

		// the source is only compared: an overwrite in the source folder may have deleted it
		const FBatchAssetRecord* Skipped = SkippedAssets.FindByPredicate([&Record](const FBatchAssetRecord& Entry) { return Entry.Asset == Record.Asset; });
		const FBatchAssetRecord* Failed = FailedAssets.FindByPredicate([&Record](const FBatchAssetRecord& Entry) { return Entry.Asset == Record.Asset; });
		const UObject* Copy = nullptr;
		for (const TPair<UAnimationAsset*, UAnimationAsset*>& Pair : DuplicatedAnimAssets)
		{
			Copy = Pair.Key == Record.Asset ? Pair.Value : Copy;
		}
		for (const TPair<UAnimBlueprint*, UAnimBlueprint*>& Pair : DuplicatedBlueprints)
		{
			Copy = Pair.Key == Record.Asset ? Pair.Value : Copy;
		}

		if (Skipped)
		{
			Result.Status = EIKRetargetBatchAssetStatus::Skipped;
			Result.Reason = Skipped->SkipReason;
		}
		else if (Failed)
		{
			Result.Status = EIKRetargetBatchAssetStatus::Failed;
			Result.Reason = Failed->SkipReason;
		}
		else if (Copy)
		{
			Result.Status = EIKRetargetBatchAssetStatus::Retargeted;
			Result.RetargetedAsset = FAssetData(Copy);
			Result.RetargetedAssetPath = Result.RetargetedAsset.GetObjectPathString();
		}
		else
		{
			Result.Status = EIKRetargetBatchAssetStatus::Failed;
			Result.Reason = TEXT("It could not be duplicated.");
		}
		OutResults.Emplace(Record.Asset, MoveTemp(Result));
	}
}

FIKRetargetAutoGeneratedAssets UIKRetargetBatchOperation::AutoGenerateRetargetAssets(
	USkeletalMesh* SourceMesh,
	USkeletalMesh* TargetMesh,
	UIKRigDefinition* SourceIKRig,
	UIKRigDefinition* TargetIKRig,
	UIKRetargeter* Retargeter)
{
	auto Refuse = [](const FString& InReason)
	{
		UE_LOGF(LogIKRigEditor, Warning, "Could not auto-generate retarget assets. %ls", *InReason);
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("AutoGenerateRetargetAssets: %s"), *InReason));
		return FIKRetargetAutoGeneratedAssets();
	};

	// everything that can be checked without changing the assets is checked first, so a refusal leaves them as they were. An asset in a folder the
	// project's folder permissions do not let anyone see (which UEFN restricts) is refused before anything is read from it.
	{
		TArray<FString> HiddenAssets;
		const UObject* const Assets[] = { SourceMesh, TargetMesh, SourceIKRig, TargetIKRig, Retargeter };
		for (const UObject* Asset : Assets)
		{
			if (Asset && !UE::IKRigEditor::Private::IsAssetVisible(Asset))
			{
				HiddenAssets.AddUnique(Asset->GetPathName());
			}
		}
		if (!HiddenAssets.IsEmpty())
		{
			return Refuse(UE::IKRigEditor::Private::GetHiddenAssetsReason(HiddenAssets));
		}
	}
	for (const USkeletalMesh* Mesh : { SourceMesh, TargetMesh })
	{
		const TCHAR* Side = Mesh == SourceMesh ? TEXT("source") : TEXT("target");
		if (!Mesh)
		{
			return Refuse(FString::Printf(TEXT("There is no %s mesh."), Side));
		}
		if (!Mesh->GetSkeleton())
		{
			return Refuse(FString::Printf(TEXT("The %s mesh, %s, has no skeleton."), Side, *Mesh->GetName()));
		}
	}
	if (!SourceIKRig || !TargetIKRig || !Retargeter)
	{
		return Refuse(TEXT("Pass a new IK Rig for each mesh and a new IK Retargeter to set up (create them with AssetTools.create_asset to save them, or with unreal.new_object to keep them in memory)."));
	}
	if (SourceIKRig == TargetIKRig)
	{
		return Refuse(FString::Printf(TEXT("Each mesh needs its own IK Rig, but %s was passed for both."), *SourceIKRig->GetName()));
	}
	for (const UIKRigDefinition* IKRig : { SourceIKRig, TargetIKRig })
	{
		const UIKRigController* IKRigController = UIKRigController::GetController(IKRig);
		if (IKRigController->GetSkeletalMesh() || !IKRigController->GetRetargetChains().IsEmpty() || IKRigController->GetNumSolvers() > 0 || !IKRigController->GetAllGoals().IsEmpty())
		{
			return Refuse(FString::Printf(TEXT("The %s IK Rig, %s, is already set up (it has a mesh, retarget chains, solvers or goals). Pass a new, empty IK Rig."),
				IKRig == SourceIKRig ? TEXT("source") : TEXT("target"), *IKRig->GetName()));
		}
	}
	const UIKRetargeterController* Controller = UIKRetargeterController::GetController(Retargeter);
	if (Controller->GetIKRig(ERetargetSourceOrTarget::Source) || Controller->GetIKRig(ERetargetSourceOrTarget::Target))
	{
		return Refuse(FString::Printf(TEXT("The IK Retargeter, %s, already has IK Rigs. Pass a new, empty IK Retargeter."), *Retargeter->GetName()));
	}
	// a current profile or an override set would change the settings of the ops set up here, so the retargeter must have neither
	if (Retargeter->GetCurrentProfile() || !Controller->GetOverrideSetNames().IsEmpty())
	{
		return Refuse(FString::Printf(TEXT("The IK Retargeter, %s, already has a current profile or override sets, which would change the settings of the ops set up here. Pass a new, empty IK Retargeter."), *Retargeter->GetName()));
	}

	// characterize both skeletons as the window does; without a template an IK Rig gets no retarget chains, so the retargeter could only
	// output the reference pose
	const FAutoCharacterizer Characterizer;
	FAutoCharacterizeResults SourceResults;
	FAutoCharacterizeResults TargetResults;
	Characterizer.GenerateRetargetDefinitionFromMesh(SourceMesh, SourceResults);
	Characterizer.GenerateRetargetDefinitionFromMesh(TargetMesh, TargetResults);
	for (const FAutoCharacterizeResults* Results : { &SourceResults, &TargetResults })
	{
		if (!Results->bUsedTemplate)
		{
			const bool bIsSource = Results == &SourceResults;
			return Refuse(FString::Printf(TEXT("No characterization template fits the skeleton of the %s mesh, %s, so its IK Rig would have no retarget chains."),
				bIsSource ? TEXT("source") : TEXT("target"), *(bIsSource ? SourceMesh : TargetMesh)->GetName()));
		}
	}

	// The chains are mapped by exact name only, and the FK Chains op is what carries the source motion over. With no chain name in common,
	// the other ops (a Pin Bone op, for one) could still count as ready, but the retargeter would only output a static pose.
	const TArray<FBoneChain>& SourceChains = SourceResults.AutoRetargetDefinition.RetargetDefinition.BoneChains;
	const bool bAnyChainInCommon = TargetResults.AutoRetargetDefinition.RetargetDefinition.BoneChains.ContainsByPredicate([&SourceChains](const FBoneChain& TargetChain)
	{
		return SourceChains.ContainsByPredicate([&TargetChain](const FBoneChain& SourceChain) { return SourceChain.ChainName == TargetChain.ChainName; });
	});
	if (!bAnyChainInCommon)
	{
		return Refuse(FString::Printf(TEXT("No retarget chain of the target mesh, %s, has a source chain of the same name on %s, so the generated IK Retargeter would not transfer any motion."),
			*TargetMesh->GetName(), *SourceMesh->GetName()));
	}

	FScopedTransaction Transaction(LOCTEXT("AutoGenerateRetargetAssets", "Auto Generate Retarget Assets"));
	// the controllers record each change too; recording all three assets first makes the whole setup one undo step from their state now
	SourceIKRig->Modify();
	TargetIKRig->Modify();
	Retargeter->Modify();

	// each IK Rig gets the template's retarget chains and full body IK, as the window's Auto Generate Retargeter sets them up
	auto SetUpIKRig = [](UIKRigDefinition* IKRig, USkeletalMesh* Mesh, const FAutoCharacterizeResults& Results)
	{
		const UIKRigController* IKRigController = UIKRigController::GetController(IKRig);
		IKRigController->SetSkeletalMesh(Mesh);
		IKRigController->SetRetargetDefinition(Results.AutoRetargetDefinition.RetargetDefinition);
		FAutoFBIKResults IKResults;
		IKRigController->AutoGenerateFBIK(IKResults);
		return IKResults;
	};
	const FAutoFBIKResults SourceIKResults = SetUpIKRig(SourceIKRig, SourceMesh, SourceResults);
	const FAutoFBIKResults TargetIKResults = SetUpIKRig(TargetIKRig, TargetMesh, TargetResults);

	// the retargeter, as the window sets it up
	{
		FScopedReinitializeIKRetargeter Reinitialize(Controller, ERetargetRefreshMode::ProcessorAndOpStack);
		// whatever ops the retargeter came with go first: SetIKRig updates the existing ops, and one whose type no longer exists (from a plugin
		// that is not loaded) cannot be updated
		Controller->RemoveAllOps();
		Controller->SetIKRig(ERetargetSourceOrTarget::Source, SourceIKRig);
		Controller->SetIKRig(ERetargetSourceOrTarget::Target, TargetIKRig);

		// the default ops, which must come before the retarget pose, since the pose uses the first op's chain mapping
		Controller->AddDefaultOps();

		// exact chain mapping only (the default, fuzzy, can map toes to fingers)
		if (FIKRetargetFKChainsOp* FKChainsOp = Controller->GetFirstRetargetOpOfType<FIKRetargetFKChainsOp>())
		{
			constexpr bool bForceRemap = true;
			FKChainsOp->Settings.ChainMapping.AutoMapChains(EAutoMapChainType::Exact, bForceRemap);
		}

		// The template lists the bones to pin and to keep out of the auto pose by its own names, but the target skeleton can name them otherwise:
		// the characterizer matches a skeleton to a template by their names without each one's common prefix (Char_pelvis matches pelvis). Each
		// listed name is resolved to the target skeleton's own name, in the order below.
		const FAbstractHierarchy TargetHierarchy(TargetMesh);
		const FTemplateHierarchy* TargetTemplate = Characterizer.GetKnownTemplateHierarchy(TargetResults.BestTemplateName);
		auto ResolveTargetBone = [&TargetHierarchy, TargetTemplate](const FName TemplateBoneName)
		{
			auto TargetFullName = [&TargetHierarchy](const int32 BoneIndex) { return TargetHierarchy.GetBoneName(BoneIndex, ECleanOrFullName::Full); };
			auto TargetIndexOfTemplateBone = [&TargetHierarchy, TargetTemplate](const int32 TemplateIndex)
			{
				return TargetHierarchy.GetBoneIndex(TargetTemplate->Hierarchy.GetBoneName(TemplateIndex, ECleanOrFullName::Clean), ECleanOrFullName::Clean);
			};

			// 1. a bone of the template's hierarchy: the target bone it matches, as the characterizer matched them
			const int32 TemplateIndex = TargetTemplate ? TargetTemplate->Hierarchy.GetBoneIndex(TemplateBoneName, ECleanOrFullName::Full) : INDEX_NONE;
			if (TemplateIndex != INDEX_NONE)
			{
				// (and none other if the target does not have it: a helper bone such as ik_foot_l must not stand in for a missing foot_l)
				const int32 MatchedIndex = TargetIndexOfTemplateBone(TemplateIndex);
				return MatchedIndex != INDEX_NONE ? TargetFullName(MatchedIndex) : TemplateBoneName;
			}

			// 2. a bone the template's hierarchy leaves out (the UE4 Mannequin's ik_ bones): the target bone of that name, with or without its prefix
			int32 BoneIndex = TargetHierarchy.GetBoneIndex(TemplateBoneName, ECleanOrFullName::Clean);
			if (BoneIndex == INDEX_NONE)
			{
				BoneIndex = TargetHierarchy.GetBoneIndex(TemplateBoneName, ECleanOrFullName::Full);
			}
			if (BoneIndex != INDEX_NONE)
			{
				return TargetFullName(BoneIndex);
			}

			// 3. a longer name for a bone of the template's hierarchy (the CC4 template lists CC_Base_L_Foot for its L_Foot): the template's bone
			// with the longest name that ends the listed name at an underscore, then the target bone it matches
			if (TargetTemplate)
			{
				const FString ListedName = TemplateBoneName.ToString();
				const TArray<FName>& TemplateNames = TargetTemplate->Hierarchy.GetBoneNames(ECleanOrFullName::Full);
				int32 AliasIndex = INDEX_NONE;
				for (int32 Index = 0; Index < TemplateNames.Num(); ++Index)
				{
					const FString TemplateName = TemplateNames[Index].ToString();
					const int32 Start = ListedName.Len() - TemplateName.Len();
					const bool bLonger = AliasIndex == INDEX_NONE || TemplateName.Len() > TemplateNames[AliasIndex].ToString().Len();
					if (Start > 0 && bLonger && ListedName.EndsWith(TemplateName) && ListedName[Start - 1] == TEXT('_'))
					{
						AliasIndex = Index;
					}
				}
				if (AliasIndex != INDEX_NONE && TargetIndexOfTemplateBone(AliasIndex) != INDEX_NONE)
				{
					return TargetFullName(TargetIndexOfTemplateBone(AliasIndex));
				}
			}

			// otherwise the name as listed: a bone the target skeleton does not have, which validation then reports
			return TemplateBoneName;
		};

		// the target retarget pose, aligned to the source, but for the bones the template keeps out of it (biped feet stay flat)
		// (aligned against the source's reference pose, as in the window's new retargeter, so the current source pose is reset too)
		Controller->ResetRetargetPose(Controller->GetCurrentRetargetPoseName(ERetargetSourceOrTarget::Source), TArray<FName>() /* all bones */, ERetargetSourceOrTarget::Source);
		const FName TargetRetargetPoseName = Controller->GetCurrentRetargetPoseName(ERetargetSourceOrTarget::Target);
		Controller->ResetRetargetPose(TargetRetargetPoseName, TArray<FName>() /* all bones */, ERetargetSourceOrTarget::Target);
		Controller->AutoAlignAllBones(ERetargetSourceOrTarget::Target);
		TArray<FName> BonesToExcludeFromAutoPose;
		for (const FName& TemplateBoneName : TargetResults.AutoRetargetDefinition.BonesToExcludeFromAutoPose)
		{
			BonesToExcludeFromAutoPose.Add(ResolveTargetBone(TemplateBoneName));
		}
		if (!BonesToExcludeFromAutoPose.IsEmpty())
		{
			Controller->ResetRetargetPose(Controller->GetCurrentRetargetPoseName(ERetargetSourceOrTarget::Target), BonesToExcludeFromAutoPose, ERetargetSourceOrTarget::Target);
		}

		// the IK pass is off, as in the window (the auto full body IK is not robust enough to run by default)
		if (FIKRetargetRunIKRigOp* RunIKRigOp = Controller->GetFirstRetargetOpOfType<FIKRetargetRunIKRigOp>())
		{
			RunIKRigOp->SetEnabled(false);
		}

		// root motion: generated from the pelvis when only the target has a root bone apart from its pelvis; off when the target's pelvis is its root
		if (FIKRetargetRootMotionOp* RootMotionOp = Controller->GetFirstRetargetOpOfType<FIKRetargetRootMotionOp>())
		{
			const TArray<FName>& SourceBones = SourceIKRig->GetSkeleton().BoneNames;
			const TArray<FName>& TargetBones = TargetIKRig->GetSkeleton().BoneNames;
			const FName SourcePelvis = SourceResults.AutoRetargetDefinition.RetargetDefinition.PelvisBone;
			const FName TargetPelvis = TargetResults.AutoRetargetDefinition.RetargetDefinition.PelvisBone;
			if (!TargetBones.IsEmpty() && TargetBones[0] == TargetPelvis)
			{
				RootMotionOp->SetEnabled(false);
			}
			else if (!SourceBones.IsEmpty() && SourceBones[0] == SourcePelvis)
			{
				RootMotionOp->Settings.RootMotionSource = ERootMotionSource::GenerateFromTargetPelvis;
				RootMotionOp->Settings.RootHeightSource = ERootMotionHeightSource::SnapToGround;
				RootMotionOp->Settings.bRotateWithPelvis = true;
				RootMotionOp->Settings.bMaintainOffsetFromPelvis = true;
			}
		}

		// a Pin Bone op that pins the IK bones to their new target locations
		Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct());
		if (FIKRetargetPinBoneOp* PinBoneOp = Controller->GetFirstRetargetOpOfType<FIKRetargetPinBoneOp>())
		{
			PinBoneOp->Settings.TranslationMode = EPinBoneTranslationMode::CopyGlobalPosition;
			PinBoneOp->Settings.RotationMode = EPinBoneRotationMode::CopyGlobalRotation;
			for (const FBoneToPin& BoneToPin : TargetResults.AutoRetargetDefinition.BonesToPin.GetBonesToPin())
			{
				FPinBoneData PinBoneData;
				PinBoneData.BoneToCopyFrom.BoneName = ResolveTargetBone(BoneToPin.BoneToPinTo);
				PinBoneData.BoneToCopyTo.BoneName = ResolveTargetBone(BoneToPin.BoneToPin);
				PinBoneOp->Settings.BonesToPin.Add(PinBoneData);
			}
		}
	}

	// the same check RunBatchRetarget's callers can make; it can only be made once the retargeter is set up, so the assets keep the setup
	const FIKRetargeterValidationReport Report = Controller->ValidateRetargeter(SourceMesh, TargetMesh);
	if (!Report.bIsReady)
	{
		return Refuse(FString::Printf(TEXT("The IK Retargeter set up for %s and %s would not retarget anything (the assets keep the setup, to look into): %s"),
			*SourceMesh->GetName(), *TargetMesh->GetName(), Report.Errors.IsEmpty() ? TEXT("no op is ready to run.") : *FString::Join(Report.Errors, TEXT(" "))));
	}

	// Generation goes ahead when only part of the setup falls short (on a skeleton that matches a template but for its pelvis bone, say), since
	// the rest of the retargeting works; a warning says what falls short. First the full body IK, which the retargeter does not use (its IK pass
	// is off) but the IK Rig keeps.
	for (const FAutoFBIKResults* IKResults : { &SourceIKResults, &TargetIKResults })
	{
		const bool bIsSource = IKResults == &SourceIKResults;
		const TCHAR* Problem = nullptr;
		switch (IKResults->Outcome)
		{
		case EAutoFBIKResult::AllOk: break;
		case EAutoFBIKResult::MissingMesh: Problem = TEXT("it has no mesh"); break;
		case EAutoFBIKResult::UnknownSkeletonType: Problem = TEXT("no characterization template fits its skeleton"); break;
		case EAutoFBIKResult::MissingChains: Problem = TEXT("it is missing retarget chains the template expects"); break;
		case EAutoFBIKResult::MissingPelvisBone: Problem = TEXT("its skeleton has no pelvis bone for the solver to start at"); break;
		default: Problem = TEXT("the setup did not finish"); break;
		}
		if (Problem)
		{
			UE_LOGF(LogIKRigEditor, Warning, "The full body IK of the %ls IK Rig, for %ls, could not be set up fully, because %ls. The IK Retargeter does not run the IK pass, so it does not use it.",
				bIsSource ? TEXT("source") : TEXT("target"), *(bIsSource ? SourceMesh : TargetMesh)->GetName(), Problem);
		}
	}
	// and the template's limb chains (those with an IK goal) that a skeleton lacks: the characterizer leaves them out, so the IK Rig has no
	// chain or goal for that limb, and the full body IK setup does not report it
	for (const FAutoCharacterizeResults* Results : { &SourceResults, &TargetResults })
	{
		const FTemplateHierarchy* Template = Characterizer.GetKnownTemplateHierarchy(Results->BestTemplateName);
		if (!Template)
		{
			continue;
		}
		TArray<FString> MissingLimbs;
		for (const FBoneChain& TemplateChain : Template->AutoRetargetDefinition.RetargetDefinition.BoneChains)
		{
			if (TemplateChain.IKGoalName != NAME_None && !Results->AutoRetargetDefinition.RetargetDefinition.BoneChains.ContainsByPredicate([&TemplateChain](const FBoneChain& Chain) { return Chain.ChainName == TemplateChain.ChainName; }))
			{
				MissingLimbs.Add(TemplateChain.ChainName.ToString());
			}
		}
		if (!MissingLimbs.IsEmpty())
		{
			const bool bIsSource = Results == &SourceResults;
			UE_LOGF(LogIKRigEditor, Warning, "The %ls mesh, %ls, lacks these limb chains of the %ls template, so its IK Rig has no retarget chain or IK goal for them: %ls.",
				bIsSource ? TEXT("source") : TEXT("target"), *(bIsSource ? SourceMesh : TargetMesh)->GetName(), *Results->BestTemplateName.ToString(), *FString::Join(MissingLimbs, TEXT(", ")));
		}
	}
	// then the ops: each enabled op that cannot run with these meshes has no effect (with no pelvis bone, the Pelvis Motion op moves no hips)
	if (!Report.OpsThatCannotRun.IsEmpty())
	{
		TArray<FString> OpNames;
		for (const FName& OpName : Report.OpsThatCannotRun)
		{
			OpNames.Add(OpName.ToString());
		}
		UE_LOGF(LogIKRigEditor, Warning, "These ops of the IK Retargeter set up for %ls and %ls cannot run with the meshes, so they have no effect: %ls. %ls",
			*SourceMesh->GetName(), *TargetMesh->GetName(), *FString::Join(OpNames, TEXT(", ")), *FString::Join(Report.Errors, TEXT(" ")));
	}

	// and what else validation warned about (a pinned bone the target skeleton does not have, for one), which leaves part of the setup without effect
	if (!Report.Warnings.IsEmpty())
	{
		UE_LOGF(LogIKRigEditor, Warning, "Setting up the IK Retargeter for %ls and %ls left part of it without effect: %ls",
			*SourceMesh->GetName(), *TargetMesh->GetName(), *FString::Join(Report.Warnings, TEXT(" ")));
	}

	FIKRetargetAutoGeneratedAssets Result;
	Result.SourceIKRig = SourceIKRig;
	Result.TargetIKRig = TargetIKRig;
	Result.Retargeter = Retargeter;
	Result.SourceTemplateName = SourceResults.BestTemplateName;
	Result.TargetTemplateName = TargetResults.BestTemplateName;
	return Result;
}

FString UIKRetargetBatchOperation::PrepareScriptBatch(const FIKRetargetBatchOperationInputs& Inputs, FScriptBatch& OutBatch)
{
	// A target path in no content folder is refused before anything is loaded or duplicated. A virtual path, as the Content Browser shows
	// it, is converted to the package path it stands for, and the per-asset results give the copies' paths in the same form.
	FString TargetPackagePath = Inputs.TargetPath;
	bool bTargetPathIsVirtual = false;
	if (!Inputs.TargetPath.IsEmpty() && !Inputs.bUseSourcePath
		&& !UE::IKRigEditor::Private::ResolveBatchTargetPath(Inputs.TargetPath, TargetPackagePath, bTargetPathIsVirtual))
	{
		const FString Reason = FString::Printf(TEXT("The target path %s is not in any content folder (it resolves to no mount point)."), *Inputs.TargetPath);
		UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *Reason);
		return Reason;
	}
	OutBatch.bTargetPathIsVirtual = bTargetPathIsVirtual;

	// An asset in a folder the project's folder permissions do not let anyone see (which UEFN restricts) is refused before anything is loaded
	// or duplicated, as the Content Browser would not show it: the assets to copy, the retargeter, its IK Rigs and the meshes
	{
		TArray<FString> HiddenAssets = UE::IKRigEditor::Private::GetHiddenAssets(Inputs.AssetsToRetarget);
		for (const FString& HiddenAsset : UE::IKRigEditor::Private::GetHiddenRetargetAssets(Inputs.IKRetargetAsset.Get(), Inputs.SourceMesh.Get(), Inputs.TargetMesh.Get()))
		{
			HiddenAssets.AddUnique(HiddenAsset);
		}
		if (!HiddenAssets.IsEmpty())
		{
			const FString Reason = UE::IKRigEditor::Private::GetHiddenAssetsReason(HiddenAssets);
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *Reason);
			return Reason;
		}
	}

	// fill the context with all the data needed to run a batch retarget
	FIKRetargetBatchOperationContext& Context = OutBatch.Context;
	TArray<const UObject*>& InputObjects = OutBatch.InputObjects;
	for (const FAssetData& Asset : Inputs.AssetsToRetarget)
	{
		UObject* Object = Asset.GetAsset();
		InputObjects.Add(Object);
		if (Object)
		{
			Context.AssetsToRetarget.Add(Object);
		}
	}

	Context.SourceMesh = Inputs.SourceMesh;
	Context.TargetMesh = Inputs.TargetMesh;
	Context.IKRetargetAsset = Inputs.IKRetargetAsset;
	
	Context.NameRule.Prefix = Inputs.Prefix;
	Context.NameRule.Suffix = Inputs.Suffix;
	Context.NameRule.ReplaceFrom = Inputs.Search;
	Context.NameRule.ReplaceTo = Inputs.Replace;
	
	if (!TargetPackagePath.IsEmpty())
	{
		Context.NameRule.FolderPath = TargetPackagePath;
	}

	// The copies go to the folder the target path stands for (the default folder when it is empty), so a folder the project's writable folder
	// permissions do not allow is refused before anything is duplicated, as the Content Browser would not offer it
	if (!Inputs.bUseSourcePath)
	{
		const TArray<FString> NotWritable = UE::IKRigEditor::Private::GetFoldersThatAreNotWritable({ Context.NameRule.FolderPath });
		if (!NotWritable.IsEmpty())
		{
			FString Reason = FString::Printf(TEXT("Cannot create assets in %s: the folder is not writable."), *NotWritable[0]);
			if (bTargetPathIsVirtual)
			{
				Reason += FString::Printf(TEXT(" The target path %s stands for it."), *Inputs.TargetPath);
			}
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *Reason);
			return Reason;
		}
	}

	Context.bUseSourcePath = Inputs.bUseSourcePath;
	Context.bIncludeReferencedAssets = Inputs.bIncludeReferencedAssets;
	Context.bOverwriteExistingFiles = Inputs.bOverwriteExistingFiles;
	Context.bRetainAdditiveFlags = Inputs.bRetainAdditiveFlags;
	Context.OverrideSetNames = Inputs.InOverrideSetNames;

	UIKRetargetBatchOperation* BatchOperation = NewObject<UIKRetargetBatchOperation>();
	BatchOperation->AddToRoot();

	// the lists include the sequences the inputs reference, and need no retargeter
	BatchOperation->GenerateAssetLists(Context);

	// The batch also copies the assets the given ones reference (a montage's sequences, an Animation Blueprint's parents and the animations it
	// plays), so each of those must be visible too, before anything is duplicated
	{
		TArray<FAssetData> AssetsToCopy;
		for (const UAnimationAsset* Asset : BatchOperation->AnimationAssetsToRetarget)
		{
			if (Asset)
			{
				AssetsToCopy.Add(FAssetData(Asset));
			}
		}
		for (const UAnimBlueprint* Asset : BatchOperation->AnimBlueprintsToRetarget)
		{
			if (Asset)
			{
				AssetsToCopy.Add(FAssetData(Asset));
			}
		}
		const TArray<FString> HiddenAssets = UE::IKRigEditor::Private::GetHiddenAssets(AssetsToCopy);
		if (!HiddenAssets.IsEmpty())
		{
			const FString Reason = UE::IKRigEditor::Private::GetHiddenAssetsReason(HiddenAssets)
				+ TEXT(" The batch would copy them because assets in the batch reference them; remove those assets from the batch.");
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *Reason);
			BatchOperation->RemoveFromRoot();
			return Reason;
		}
	}

	// With bUseSourcePath each copy goes next to the asset it copies, the referenced ones included, so every one of those folders must be
	// writable before anything is duplicated
	if (Inputs.bUseSourcePath)
	{
		TArray<FString> SourceFolders;
		for (const UAnimationAsset* Asset : BatchOperation->AnimationAssetsToRetarget)
		{
			if (Asset)
			{
				SourceFolders.Add(FPackageName::GetLongPackagePath(Asset->GetPathName()));
			}
		}
		for (const UAnimBlueprint* Asset : BatchOperation->AnimBlueprintsToRetarget)
		{
			if (Asset)
			{
				SourceFolders.Add(FPackageName::GetLongPackagePath(Asset->GetPathName()));
			}
		}
		const TArray<FString> NotWritable = UE::IKRigEditor::Private::GetFoldersThatAreNotWritable(SourceFolders);
		if (!NotWritable.IsEmpty())
		{
			const FString Reason = FString::Printf(
				TEXT("Cannot create assets in %s: %s not writable. With bUseSourcePath the copies are created next to the assets they copy; remove those assets from the batch, or set a writable TargetPath and turn bUseSourcePath off."),
				*FString::Join(NotWritable, TEXT(", ")), NotWritable.Num() == 1 ? TEXT("the folder is") : TEXT("the folders are"));
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *Reason);
			BatchOperation->RemoveFromRoot();
			return Reason;
		}
	}

	// A sequence that can only come out empty refuses the whole batch, before anything is duplicated, so a script never gets back an empty
	// animation as a success, nor assets that reference a sequence that was left out. This comes first, so the script is told which ones
	// even when there is no retargeter.
	const TArray<FString> EmptyAnimations = BatchOperation->GetAnimationsThatWouldComeOutEmpty();
	if (!EmptyAnimations.IsEmpty())
	{
		const FString EmptyList = FString::Join(EmptyAnimations, TEXT("; "));
		UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. These animations would come out empty: %ls. Remove them from the batch and run it again.", *EmptyList);
		BatchOperation->RemoveFromRoot();
		return FString::Printf(TEXT("Nothing was retargeted, because these animations would come out empty: %s. Remove them from the batch and run it again."), *EmptyList);
	}

	// A retargeter with nothing to retarget with only ever produces static reference pose animations, so refuse it up front, before
	// any assets are duplicated. Only sequences go through the retargeter's ops, so there is nothing to refuse when the batch holds
	// assets that all just need their skeleton swapped, such as Animation Blueprints.
	if (Inputs.IKRetargetAsset)
	{
		const bool bHasSequences = BatchOperation->AnimationAssetsToRetarget.ContainsByPredicate([](const UAnimationAsset* Asset)
		{
			return Asset && Asset->IsA<UAnimSequence>();
		});
		const bool bHasAssets = !BatchOperation->AnimationAssetsToRetarget.IsEmpty() || !BatchOperation->AnimBlueprintsToRetarget.IsEmpty();
		const bool bOnlySkeletonSwaps = bHasAssets && !bHasSequences;
		const FString Blocker = bOnlySkeletonSwaps ? FString() : UE::IKRigEditor::Private::GetBatchRetargetBlocker(Inputs);
		if (!Blocker.IsEmpty())
		{
			const FString Refusal = FString::Printf(TEXT("The IK Retargeter, %s, cannot retarget anything because %s."), *Inputs.IKRetargetAsset->GetName(), *Blocker);
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *Refusal);
			BatchOperation->RemoveFromRoot();
			return Refusal;
		}
	}

	OutBatch.BatchOperation = BatchOperation;
	return FString();
}

TArray<FAssetData> UIKRetargetBatchOperation::RunBatchRetargetInternal(
	const FIKRetargetBatchOperationInputs& Inputs,
	const TCHAR* InFunctionName,
	TArray<FIKRetargetBatchAssetResult>* OutResults)
{
	// refuse what cannot run, before anything is duplicated
	FScriptBatch Batch;
	const FString Refusal = PrepareScriptBatch(Inputs, Batch);
	UIKRetargetBatchOperation* BatchOperation = Batch.BatchOperation;
	if (!Refusal.IsEmpty() || !BatchOperation)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: %s"), InFunctionName, *Refusal));
		return TArray<FAssetData>();
	}

	// actually run the batch operation
	BatchOperation->RunRetarget(Batch.Context);

	// the retargeter could not be initialized after the assets were duplicated: the run deleted its copies, and each asset failed with the reason
	if (!BatchOperation->RunFailure.IsEmpty())
	{
		if (OutResults)
		{
			BatchOperation->GetScriptResults(Inputs, Batch, *OutResults);
		}
		const FString Failure = BatchOperation->RunFailure;
		BatchOperation->RemoveFromRoot();
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: %s"), InFunctionName, *Failure));
		return TArray<FAssetData>();
	}

	// create array of FAssetData to return
	// NOTE: only the duplicates this run created. AnimationAssetsToRetarget holds the ORIGINAL assets until they are duplicated,
	// so a run that aborts early must not hand them back as if they were retargeted. A cancelled run has forgotten its duplicates
	// (see RunRetarget), so it returns nothing.
	TArray<FAssetData> Results;
	for (const TPair<UAnimationAsset*, UAnimationAsset*>& Pair : BatchOperation->DuplicatedAnimAssets)
	{
		if (Pair.Value)
		{
			Results.Add(FAssetData(Pair.Value));
		}
	}
	
	// Animation Blueprints are retargeted too but are not part of the results, so ask what the run created, not what it returns
	TArray<UObject*> NewAssets;
	BatchOperation->GetNewAssets(NewAssets);

	if (OutResults && !NewAssets.IsEmpty())
	{
		BatchOperation->GetScriptResults(Inputs, Batch, *OutResults);
	}

	BatchOperation->RemoveFromRoot();

	// a run that created nothing has usually logged why (no assets, no retargeter, no mesh, cancelled), so a script is told too
	// instead of getting back an empty result that looks like a run that had nothing to do
	if (NewAssets.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: No animations were retargeted. The Output Log may say why."), InFunctionName));
	}

	return Results;
}

void UIKRetargetBatchOperation::GetScriptResults(
	const FIKRetargetBatchOperationInputs& Inputs,
	const FScriptBatch& InBatch,
	TArray<FIKRetargetBatchAssetResult>& OutResults) const
{
	// the result for each asset, in the order the inputs gave them (matched by the loaded asset, so a redirector input keeps its place, and an
	// asset given twice gets one result), the ones that could not be loaded included, then the referenced ones
	TArray<TPair<const UObject*, FIKRetargetBatchAssetResult>> Handled;
	GetAssetResults(Handled);
	TSet<const UObject*> Reported;
	TSet<FSoftObjectPath> ReportedNotLoaded;
	for (int32 InputIndex = 0; InputIndex < Inputs.AssetsToRetarget.Num() && InputIndex < InBatch.InputObjects.Num(); ++InputIndex)
	{
		const UObject* Object = InBatch.InputObjects[InputIndex];
		if (!Object)
		{
			bool bAlreadyReported = false;
			ReportedNotLoaded.Add(Inputs.AssetsToRetarget[InputIndex].GetSoftObjectPath(), &bAlreadyReported);
			if (bAlreadyReported)
			{
				continue;
			}
			FIKRetargetBatchAssetResult& Result = OutResults.AddDefaulted_GetRef();
			Result.SourceAsset = Inputs.AssetsToRetarget[InputIndex];
			Result.Status = EIKRetargetBatchAssetStatus::Skipped;
			Result.Reason = TEXT("It could not be loaded.");
			continue;
		}
		const TPair<const UObject*, FIKRetargetBatchAssetResult>* Entry = Handled.FindByPredicate(
			[Object](const TPair<const UObject*, FIKRetargetBatchAssetResult>& Candidate) { return Candidate.Key == Object; });
		if (Entry && !Reported.Contains(Object))
		{
			OutResults.Add(Entry->Value);
			Reported.Add(Object);
		}
	}
	for (const TPair<const UObject*, FIKRetargetBatchAssetResult>& Entry : Handled)
	{
		if (!Reported.Contains(Entry.Key))
		{
			OutResults.Add(Entry.Value);
			Reported.Add(Entry.Key);
		}
	}

	// the copies' paths in the form the target path was given
	if (InBatch.bTargetPathIsVirtual)
	{
		for (FIKRetargetBatchAssetResult& Result : OutResults)
		{
			if (Result.RetargetedAsset.IsValid())
			{
				Result.RetargetedAssetPath = UE::IKRigEditor::Private::GetVirtualObjectPath(Result.RetargetedAsset);
			}
		}
	}
}

TArray<FAssetData> UIKRetargetBatchOperation::DuplicateAndRetarget(
	const TArray<FAssetData>& AssetsToRetarget,
	USkeletalMesh* SourceMesh,
	USkeletalMesh* TargetMesh,
	UIKRetargeter* IKRetargetAsset,
	const FString& Search,
	const FString& Replace,
	const FString& Prefix,
	const FString& Suffix,
	const FString& TargetPath,
	const bool bUseSourcePath,
	const bool bIncludeReferencedAssets,
	const bool bOverwriteExistingFiles)
{
	// pack parameters into the new struct
	FIKRetargetBatchOperationInputs Inputs;
	Inputs.AssetsToRetarget = AssetsToRetarget;
	Inputs.SourceMesh = SourceMesh;
	Inputs.TargetMesh = TargetMesh;
	Inputs.IKRetargetAsset = IKRetargetAsset;
	Inputs.Search = Search;
	Inputs.Replace = Replace;
	Inputs.Prefix = Prefix;
	Inputs.Suffix = Suffix;
	Inputs.TargetPath = TargetPath;
	Inputs.bUseSourcePath = bUseSourcePath;
	Inputs.bIncludeReferencedAssets = bIncludeReferencedAssets;
	Inputs.bOverwriteExistingFiles = bOverwriteExistingFiles;

	// route the call to the new consolidated function
	return RunBatchRetarget(Inputs);
}

int32 UIKRetargetBatchOperation::BeginRun(const FIKRetargetBatchOperationContext& Context)
{
	Reset();

	// record the requested assets and the assets the lists hold, while they are all loaded, for the per-asset results
	RequestedAssets.Reset();
	SourceAssets.Reset();
	FailedAssets.Reset();
	RunFailure.Reset();
	for (const TWeakObjectPtr<UObject>& Asset : Context.AssetsToRetarget)
	{
		const UObject* Object = Asset.Get();
		if (Object && !RequestedAssets.ContainsByPredicate([Object](const FBatchAssetRecord& Record) { return Record.Asset == Object; }))
		{
			RequestedAssets.Add({ Object, FAssetData(Object) });
		}
	}

	const int32 NumAssets = GenerateAssetLists(Context);
	for (UAnimationAsset* Asset : AnimationAssetsToRetarget)
	{
		SourceAssets.Add({ Asset, FAssetData(Asset) });
	}
	for (UAnimBlueprint* Blueprint : AnimBlueprintsToRetarget)
	{
		SourceAssets.Add({ Blueprint, FAssetData(Blueprint) });
	}
	return NumAssets;
}

void UIKRetargetBatchOperation::RunRetarget(FIKRetargetBatchOperationContext& Context)
{
	// validate animation assets were provided
	const int32 NumAssets = BeginRun(Context);
	if (NumAssets == 0)
	{
		UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. No animation assets were specified.");
		return;
	}

	// refuse a batch that holds a sequence that can only come out empty, before anything is duplicated (RunBatchRetarget refuses it first for scripts)
	const TArray<FString> EmptyAnimations = GetAnimationsThatWouldComeOutEmpty();
	if (!EmptyAnimations.IsEmpty())
	{
		UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. These animations would come out empty: %ls. Remove them from the batch and run it again.", *FString::Join(EmptyAnimations, TEXT("; ")));

		// the batch window shows no other result for a run that stops here
		if (!IsRunningCommandlet() && !FApp::IsUnattended())
		{
			FNotificationInfo Notification(FText::Format(
				LOCTEXT("EmptyAnimationsRefused", "Nothing was retargeted: {0} {0}|plural(one=animation,other=animations) would come out empty. See Output for details."),
				FText::AsNumber(EmptyAnimations.Num())));
			Notification.ExpireDuration = 5.0f;
			FSlateNotificationManager::Get().AddNotification(Notification);
		}
		return;
	}

	// validate a retarget asset was provided
	if (!Context.IKRetargetAsset)
	{
		UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. No IK Retargeter asset was specified.");
		return;
	}

	
	// validate a source mesh was provided
	if (!Context.SourceMesh)
	{
		// fallback to mesh provided by IK Rig
		const UIKRigDefinition* SrcIKRig = Context.IKRetargetAsset->GetIKRig(ERetargetSourceOrTarget::Source);
		if (SrcIKRig)
		{
			Context.SourceMesh = SrcIKRig->GetPreviewMesh();
		}
		
		if (!Context.SourceMesh)
		{
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. No source mesh was specified and the source IK Rig did not have one. ");
			return;	
		}
	}

	// validate a target mesh was provided
	if (!Context.TargetMesh)
	{
		// fallback to mesh provided by IK Rig
		const UIKRigDefinition* TgtIKRig = Context.IKRetargetAsset->GetIKRig(ERetargetSourceOrTarget::Target);
		if (TgtIKRig)
		{
			Context.TargetMesh = TgtIKRig->GetPreviewMesh();
		}
		
		if (!Context.TargetMesh)
		{
			UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. No target mesh was specified and the target IK Rig did not have one. ");
			return;
		}
	}
	
	// show progress bar
	constexpr int32 NumAdditionalProgressFrames = 4;
	constexpr int32 NumPassesOverAssets = 3;
	const int32 NumProgressSteps = (NumAssets * NumPassesOverAssets) + NumAdditionalProgressFrames;
	FScopedSlowTask Progress(static_cast<float>(NumProgressSteps), LOCTEXT("GatheringBatchRetarget", "Gathering animation assets..."));
	constexpr bool bShowCancelButton = true;
	Progress.MakeDialog(bShowCancelButton);
	
	DuplicateRetargetAssets(Context, Progress);
	RetargetAssets(Context, Progress);
	OverwriteExistingAssets(Context, Progress);
	NotifyUserOfResults(Context, Progress);

	// The cleanup deletes the duplicates, or leaves them half retargeted if the user declines, and these lists hold raw pointers to
	// them. A cancelled run forgets them, so nothing reads dangling pointers or hands an unfinished result back as a finished one.
	// The flag is read once and acted on here: the cleanup reads it again, and a click between the two reads would delete the
	// duplicates and still return them.
	if (Progress.ShouldCancel())
	{
		CleanupIfCancelled(Progress);
		UE_LOGF(LogIKRigEditor, Verbose, "Batch retarget cancelled.");
		Reset();
	}
}

void UIKRetargetBatchOperation::Reset()
{
	AnimationAssetsToRetarget.Reset();
	AnimBlueprintsToRetarget.Reset();
	DuplicatedAnimAssets.Reset();
	DuplicatedBlueprints.Reset();
	RemappedAnimAssets.Reset();
}

namespace UE::IKRigEditor::Private
{
	// Deletes the copies an async run made, as the batch window's Cancel deletes its duplicates, but without asking: no one else made them or
	// refers to them yet, and a script that stops a run is not there to answer a dialog. The copies' animation compression, which the run
	// starts when it moves them onto the target skeleton, is finished first, so that nothing is still working on them.
	static void DeleteCopiesOfARun(const TArray<UObject*>& InCopies)
	{
		FAssetCompilingManager::Get().FinishCompilationForObjects(InCopies);
		constexpr bool bShowConfirmation = false;
		ObjectTools::ForceDeleteObjects(InCopies, bShowConfirmation);
	}

	// One RunBatchRetargetAsync call: the batch, run a step per editor frame by the core ticker, and what it watches between the frames.
	// The first step duplicates the assets and moves the copies onto the target skeleton, then each step retargets one animation, and the
	// last one finishes the batch as RetargetAssets does (Animation Blueprints, curve ops, overwrites). Between the steps the editor runs, so
	// before each step the run checks that what it uses is still there and unchanged; if not, it deletes its copies and fails with the reason.
	struct FBatchRetargetAsyncRun : public TSharedFromThis<FBatchRetargetAsyncRun>, public FSelfRegisteringEditorUndoClient
	{
		FBatchRetargetAsyncRun(
			const FIKRetargetBatchOperationInputs& InInputs,
			const TCHAR* InFunctionName,
			UAsyncFunctionResultIKRetargetBatchResults* InResult,
			UIKRetargetBatchOperation::FScriptBatch&& InBatch)
			: Inputs(InInputs)
			, FunctionName(InFunctionName)
			, Result(InResult)
			, Batch(MoveTemp(InBatch))
		{
			const FIKRetargetBatchOperationContext& Context = Batch.Context;
			if (const UIKRetargeter* Retargeter = Context.IKRetargetAsset)
			{
				RetargeterWeak = Retargeter;
				RetargeterVersion = Retargeter->GetVersion();
				Watch(Retargeter, FString::Printf(TEXT("The IK Retargeter, %s,"), *Retargeter->GetName()));
				for (const ERetargetSourceOrTarget SourceOrTarget : { ERetargetSourceOrTarget::Source, ERetargetSourceOrTarget::Target })
				{
					if (const UIKRigDefinition* IKRig = Retargeter->GetIKRig(SourceOrTarget))
					{
						Watch(IKRig, FString::Printf(TEXT("The IK Rig, %s,"), *IKRig->GetName()));
					}
				}
				// an op can run with its own IK Rig instead of the retargeter's target IK Rig
				for (const FInstancedStruct& OpStruct : Retargeter->GetRetargetOps())
				{
					const FIKRetargetOpBase* Op = OpStruct.GetPtr<FIKRetargetOpBase>();
					if (const UIKRigDefinition* OpIKRig = Op ? Op->GetCustomTargetIKRig() : nullptr)
					{
						Watch(OpIKRig, FString::Printf(TEXT("The IK Rig, %s,"), *OpIKRig->GetName()));
					}
				}
			}
			// a mesh's skeleton is an asset of its own, and evaluating the animations reads it
			if (const USkeletalMesh* SourceMesh = Context.SourceMesh)
			{
				Watch(SourceMesh, FString::Printf(TEXT("The source mesh, %s,"), *SourceMesh->GetName()));
				if (const USkeleton* SourceSkeleton = SourceMesh->GetSkeleton())
				{
					Watch(SourceSkeleton, FString::Printf(TEXT("The source skeleton, %s,"), *SourceSkeleton->GetName()));
				}
			}
			if (const USkeletalMesh* TargetMesh = Context.TargetMesh)
			{
				Watch(TargetMesh, FString::Printf(TEXT("The target mesh, %s,"), *TargetMesh->GetName()));
				if (const USkeleton* TargetSkeleton = TargetMesh->GetSkeleton())
				{
					Watch(TargetSkeleton, FString::Printf(TEXT("The target skeleton, %s,"), *TargetSkeleton->GetName()));
				}
			}
			if (const UIKRetargetBatchOperation* BatchOperation = Batch.BatchOperation)
			{
				for (UAnimationAsset* Asset : BatchOperation->AnimationAssetsToRetarget)
				{
					if (Asset)
					{
						FAssetCopy& Entry = Assets.AddDefaulted_GetRef();
						Entry.Source = Asset;
						Entry.SourceWeak = Asset;
						Entry.SourceAnimation = Asset;
						Entry.SourceName = Asset->GetName();
					}
				}
				for (UAnimBlueprint* Asset : BatchOperation->AnimBlueprintsToRetarget)
				{
					if (Asset)
					{
						FAssetCopy& Entry = Assets.AddDefaulted_GetRef();
						Entry.Source = Asset;
						Entry.SourceWeak = Asset;
						Entry.SourceBlueprint = Asset;
						Entry.SourceName = Asset->GetName();
					}
				}
			}
		}

		virtual ~FBatchRetargetAsyncRun() override
		{
			Release();
		}

		// starts watching the editor, and ticking from the next frame
		void Start()
		{
			ObjectModifiedHandle = FCoreUObjectDelegates::OnObjectModified.AddSP(this, &FBatchRetargetAsyncRun::OnObjectModified);
			PreBeginPIEHandle = UE::Editor::PIE::OnPreBegin.AddSP(this, &FBatchRetargetAsyncRun::OnPreBeginPIE);
			PreSaveHandle = UPackage::PreSavePackageWithContextEvent.AddSP(this, &FBatchRetargetAsyncRun::OnPreSavePackage);
			TickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSP(this, &FBatchRetargetAsyncRun::Tick));
		}

		// Stops a run that has not finished without deleting anything (the editor is shutting down), and fails its result with InReason
		void Abort(const FString& InReason)
		{
			Release();
			if (Result && !Result->bIsComplete)
			{
				Result->SetError(InReason);
			}
		}

		bool Tick(float InDeltaTime);

		// whether this run retargets with InRetargeter
		bool UsesRetargeter(const UIKRetargeter* InRetargeter) const
		{
			return InRetargeter && RetargeterWeak.Get() == InRetargeter;
		}

		// FEditorUndoClient: only an undo or redo that touches what the run uses stops it
		virtual bool MatchesContext(const FTransactionContext& InContext, const TArray<TPair<UObject*, FTransactionObjectEvent>>& TransactionObjectContexts) const override
		{
			for (const TPair<UObject*, FTransactionObjectEvent>& ObjectContext : TransactionObjectContexts)
			{
				if (!FindWatched(ObjectContext.Key, true).IsEmpty())
				{
					return true;
				}
			}
			return false;
		}

		virtual void PostUndo(bool bSuccess) override
		{
			Interrupt(TEXT("An undo changed the assets the batch uses during the run."));
		}

		virtual void PostRedo(bool bSuccess) override
		{
			Interrupt(TEXT("A redo changed the assets the batch uses during the run."));
		}

	private:
		enum class EStep : uint8
		{
			Duplicate,
			Convert,
			Finish,
		};

		// what the run uses for the whole batch: the retargeter, its IK Rigs and the meshes
		struct FWatched
		{
			TWeakObjectPtr<const UObject> Object;
			FString Description;
		};

		// An asset the batch copies, with the copy the run made of it. The raw pointers are kept to find the asset in the batch operation's
		// lists, which hold raw pointers, and are only compared once the asset is gone.
		struct FAssetCopy
		{
			const UObject* Source = nullptr;
			TWeakObjectPtr<UObject> SourceWeak;
			UAnimationAsset* SourceAnimation = nullptr;
			UAnimBlueprint* SourceBlueprint = nullptr;
			FString SourceName;
			const UObject* CopyRaw = nullptr;
			TWeakObjectPtr<UObject> Copy;
			bool bLeftOut = false;
		};

		void Watch(const UObject* InObject, const FString& InDescription)
		{
			if (!Watched.ContainsByPredicate([InObject](const FWatched& Entry) { return Entry.Object.Get() == InObject; }))
			{
				Watched.Add({ InObject, InDescription });
			}
		}

		// what InObject is, if the run uses it or it belongs to something the run uses (its copies too, when bIncludeCopies); empty otherwise
		FString FindWatched(const UObject* InObject, const bool bIncludeCopies) const
		{
			if (!InObject)
			{
				return FString();
			}
			for (const FWatched& Entry : Watched)
			{
				const UObject* Object = Entry.Object.Get();
				if (Object && (InObject == Object || InObject->IsIn(Object)))
				{
					return Entry.Description;
				}
			}
			for (const FAssetCopy& Asset : Assets)
			{
				const UObject* Source = Asset.SourceWeak.Get();
				if (Source && (InObject == Source || InObject->IsIn(Source)))
				{
					return FString::Printf(TEXT("The animation asset %s"), *Asset.SourceName);
				}
				const UObject* Copy = bIncludeCopies ? Asset.Copy.Get() : nullptr;
				if (Copy && (InObject == Copy || InObject->IsIn(Copy)))
				{
					return FString::Printf(TEXT("The copy %s"), *Copy->GetName());
				}
			}
			return FString();
		}

		// stops the run on its next frame, with the first reason given
		void Interrupt(const FString& InReason)
		{
			if (PendingInterrupt.IsEmpty())
			{
				PendingInterrupt = InReason;
			}
		}

		void OnObjectModified(UObject* InObject)
		{
			// the run's own edits are not edits from outside, and only the run edits its copies (an edit of one stops nothing)
			if (bInStep || !PendingInterrupt.IsEmpty())
			{
				return;
			}
			const FString Description = FindWatched(InObject, false);
			if (!Description.IsEmpty())
			{
				Interrupt(FString::Printf(TEXT("%s was edited during the run, so the animations would not all be retargeted the same way."), *Description));
			}
		}

		void OnPreBeginPIE(const bool bIsSimulating)
		{
			Interrupt(TEXT("Play In Editor started during the run."));
		}

		void OnPreSavePackage(UPackage* InPackage, FObjectPreSaveContext InSaveContext)
		{
			if (bInStep || !InPackage || (InSaveContext.GetSaveFlags() & SAVE_FromAutosave) != 0)
			{
				return;
			}
			for (const FAssetCopy& Asset : Assets)
			{
				const UObject* Copy = Asset.Copy.Get();
				if (Copy && Copy->GetPackage() == InPackage)
				{
					Interrupt(FString::Printf(TEXT("The copy %s was saved before it was retargeted."), *Copy->GetName()));
				}
			}
		}

		// Why the run cannot go on: something it uses for the whole batch was deleted, edited or undone, or Play In Editor runs. Empty if it can.
		FString GetReasonToStop() const
		{
			if (!PendingInterrupt.IsEmpty())
			{
				return PendingInterrupt;
			}
			for (const FWatched& Entry : Watched)
			{
				if (!Entry.Object.IsValid())
				{
					return FString::Printf(TEXT("%s was deleted during the run."), *Entry.Description);
				}
			}
			const UIKRetargeter* Retargeter = Batch.Context.IKRetargetAsset;
			if (Retargeter && Retargeter->GetVersion() != RetargeterVersion)
			{
				return FString::Printf(TEXT("The IK Retargeter, %s, was edited during the run, so the animations would not all be retargeted the same way."), *Retargeter->GetName());
			}
			if (GEditor && GEditor->IsPlaySessionInProgress())
			{
				return TEXT("Play In Editor started during the run.");
			}
			return FString();
		}

		// An asset whose source or copy was deleted between two frames is left out: its result is Failed, with the reason, its copy is deleted,
		// and the run goes on with the others
		void LeaveOutDeletedAssets(UIKRetargetBatchOperation& InBatchOperation)
		{
			TArray<UObject*> CopiesToDelete;
			for (FAssetCopy& Asset : Assets)
			{
				const bool bSourceDeleted = !Asset.SourceWeak.IsValid();
				const bool bCopyDeleted = Asset.CopyRaw && !Asset.Copy.IsValid();
				if (Asset.bLeftOut || (!bSourceDeleted && !bCopyDeleted))
				{
					continue;
				}
				Asset.bLeftOut = true;
				InBatchOperation.RecordFailedAsset(Asset.Source, bSourceDeleted ? TEXT("It was deleted during the run.") : TEXT("Its copy was deleted during the run."));
				if (UObject* Copy = Asset.Copy.Get())
				{
					CopiesToDelete.Add(Copy);
				}

				// forget the asset and its copy, so no later step reads them (before the copies are made, the lists hold the sources)
				const UObject* Source = Asset.Source;
				const UObject* CopyRaw = Asset.CopyRaw;
				InBatchOperation.AnimationAssetsToRetarget.RemoveAll([Source, CopyRaw](const UAnimationAsset* Entry) { return Entry == Source || (CopyRaw && Entry == CopyRaw); });
				InBatchOperation.AnimBlueprintsToRetarget.RemoveAll([Source, CopyRaw](const UAnimBlueprint* Entry) { return Entry == Source || (CopyRaw && Entry == CopyRaw); });
				SettingsToRestore.RemoveAll([CopyRaw](const FAdditiveRetargetSettings& Settings) { return CopyRaw && Settings.SequenceAsset == CopyRaw; });
				if (Asset.SourceAnimation)
				{
					InBatchOperation.DuplicatedAnimAssets.Remove(Asset.SourceAnimation);
					InBatchOperation.RemappedAnimAssets.Remove(Asset.SourceAnimation);
				}
				if (Asset.SourceBlueprint)
				{
					InBatchOperation.DuplicatedBlueprints.Remove(Asset.SourceBlueprint);
				}
				Asset.Copy.Reset();
				Asset.CopyRaw = nullptr;
			}
			SequencesToConvert.RemoveAll([this](const int32 AssetIndex) { return !Assets.IsValidIndex(AssetIndex) || Assets[AssetIndex].bLeftOut; });
			if (!CopiesToDelete.IsEmpty())
			{
				DeleteCopiesOfARun(CopiesToDelete);
			}
		}

		// deletes every copy the run made, as the batch window's Cancel does; returns a note about any that could not be deleted
		FString DeleteCopies()
		{
			TArray<UObject*> CopiesToDelete;
			TArray<TWeakObjectPtr<UObject>> ToDelete;
			for (FAssetCopy& Asset : Assets)
			{
				if (UObject* Copy = Asset.Copy.Get())
				{
					CopiesToDelete.Add(Copy);
					ToDelete.Add(Copy);
				}
				Asset.Copy.Reset();
				Asset.CopyRaw = nullptr;
			}
			if (CopiesToDelete.IsEmpty())
			{
				return FString();
			}
			DeleteCopiesOfARun(CopiesToDelete);
			TArray<FString> Left;
			for (const TWeakObjectPtr<UObject>& Copy : ToDelete)
			{
				if (const UObject* Remaining = Copy.Get())
				{
					Left.Add(Remaining->GetPathName());
				}
			}
			return Left.IsEmpty() ? FString() : FString::Printf(TEXT(" These copies could not be deleted: %s."), *FString::Join(Left, TEXT(", ")));
		}

		// Ends a run that did not finish: deletes the copies, stops watching, and fails the result with InError (when one is given; a result
		// completed from outside already has its outcome)
		void Stop(const FString& InError)
		{
			FString Error = InError;
			const FString NotDeleted = DeleteCopies();
			if (!Error.IsEmpty())
			{
				Error += NotDeleted;
				UE_LOGF(LogIKRigEditor, Warning, "%ls", *Error);
			}
			Release();
			if (Result && !Error.IsEmpty())
			{
				Result->SetError(Error);
			}
		}

		// stops watching the editor and ticking, and lets the batch operation go
		void Release()
		{
			FCoreUObjectDelegates::OnObjectModified.Remove(ObjectModifiedHandle);
			UE::Editor::PIE::OnPreBegin.Remove(PreBeginPIEHandle);
			UPackage::PreSavePackageWithContextEvent.Remove(PreSaveHandle);
			ObjectModifiedHandle.Reset();
			PreBeginPIEHandle.Reset();
			PreSaveHandle.Reset();
			if (TickerHandle.IsValid())
			{
				FTSTicker::RemoveTicker(TickerHandle);
				TickerHandle.Reset();
			}
			if (Batch.BatchOperation && UObjectInitialized())
			{
				Batch.BatchOperation->RemoveFromRoot();
			}
			Batch.BatchOperation = nullptr;
			Evaluator.Reset();
			// Before the processor goes, point the retargeter's ops that still point at its copies back where they pointed before it (see
			// DuplicateAssets). The retargeter can have changed during the run, so only its current ops are touched (see RestoreOpsPointingInto).
			if (KeepEditorInstances.IsSet())
			{
				// the context's pointer is raw and nothing keeps the retargeter alive, so a deleted one is only seen through the weak pointer
				const UIKRetargeter* Retargeter = UObjectInitialized() ? RetargeterWeak.Get() : nullptr;
				if (Processor && Retargeter)
				{
					KeepEditorInstances->RestoreOpsPointingInto(*Retargeter, Processor->GetRetargetOps());
				}
				KeepEditorInstances->Forget();
				KeepEditorInstances.Reset();
			}
			Processor.Reset();
			Profile.Reset();
		}

		// the first step: duplicates the assets and moves the copies onto the target skeleton. Returns an error if the run cannot go on.
		FString DuplicateAssets(UIKRetargetBatchOperation& InBatchOperation, FScopedSlowTask& InProgress)
		{
			const FIKRetargetBatchOperationContext& Context = Batch.Context;
			InBatchOperation.DuplicateRetargetAssets(Context, InProgress);
			for (FAssetCopy& Asset : Assets)
			{
				UAnimationAsset* const* CopyAnimation = Asset.SourceAnimation && !Asset.bLeftOut ? InBatchOperation.DuplicatedAnimAssets.Find(Asset.SourceAnimation) : nullptr;
				UAnimBlueprint* const* CopyBlueprint = Asset.SourceBlueprint && !Asset.bLeftOut ? InBatchOperation.DuplicatedBlueprints.Find(Asset.SourceBlueprint) : nullptr;
				UObject* Copy = CopyAnimation ? static_cast<UObject*>(*CopyAnimation) : (CopyBlueprint ? static_cast<UObject*>(*CopyBlueprint) : nullptr);
				Asset.CopyRaw = Copy;
				Asset.Copy = Copy;
			}

			InBatchOperation.PrepareDuplicatesForRetarget(Context, InProgress, SettingsToRestore);

			Profile = MakeUnique<FRetargetProfile>();
			// initializing the processor points the retargeter's ops at the processor's copies; Release puts them back
			if (Context.IKRetargetAsset && !KeepEditorInstances.IsSet())
			{
				KeepEditorInstances.Emplace(*Context.IKRetargetAsset);
			}
			Processor = MakeUnique<FIKRetargetProcessor>();
			if (!Context.IKRetargetAsset || !UIKRetargetBatchOperation::InitializeBatchProcessor(Context, *Profile, *Processor))
			{
				return UE::IKRigEditor::Private::GetRetargeterNotInitializedReason(Context.IKRetargetAsset);
			}
			Evaluator = MakeUnique<FRetargetFrameEvaluator>(*Processor, *Context.IKRetargetAsset, Context.OverrideSetNames);
			BoneTracks.SetNumZeroed(Processor->GetSkeleton(ERetargetSourceOrTarget::Target).BoneNames.Num());

			// the sequences in the order ConvertAnimation retargets them
			for (const TPair<UAnimationAsset*, UAnimationAsset*>& Pair : InBatchOperation.DuplicatedAnimAssets)
			{
				const int32 AssetIndex = Assets.IndexOfByPredicate([&Pair](const FAssetCopy& Asset) { return Asset.SourceAnimation == Pair.Key; });
				if (AssetIndex != INDEX_NONE && Cast<UAnimSequence>(Pair.Key) && Cast<UAnimSequence>(Pair.Value))
				{
					SequencesToConvert.Add(AssetIndex);
				}
			}
			return FString();
		}

		// retargets the next sequence into its copy, the step ConvertAnimation takes for each
		void ConvertNextSequence(UIKRetargetBatchOperation& InBatchOperation, FScopedSlowTask& InProgress)
		{
			if (SequencesToConvert.IsEmpty() || !Processor || !Evaluator)
			{
				return;
			}
			const int32 AssetIndex = SequencesToConvert[0];
			SequencesToConvert.RemoveAt(0);
			if (!Assets.IsValidIndex(AssetIndex))
			{
				return;
			}
			const FAssetCopy& Asset = Assets[AssetIndex];
			UAnimSequence* SourceSequence = Cast<UAnimSequence>(Asset.SourceWeak.Get());
			UAnimSequence* CopySequence = Cast<UAnimSequence>(Asset.Copy.Get());
			if (SourceSequence && CopySequence)
			{
				InBatchOperation.ConvertSequence(*Processor, *Evaluator, BoneTracks, *SourceSequence, *CopySequence, InProgress);
			}
		}

		// the last step: finishes the batch as RetargetAssets and RunRetarget do, and completes the result
		void Finish(UIKRetargetBatchOperation& InBatchOperation, FScopedSlowTask& InProgress)
		{
			const FIKRetargetBatchOperationContext& Context = Batch.Context;
			if (Evaluator)
			{
				LogMissingSpeedCurves(*Evaluator);
			}
			if (Processor)
			{
				InBatchOperation.FinishRetargetAssets(Context, *Processor, SettingsToRestore, InProgress);
			}
			InBatchOperation.OverwriteExistingAssets(Context, InProgress);
			InBatchOperation.NotifyUserOfResults(Context, InProgress);

			TArray<UObject*> NewAssets;
			InBatchOperation.GetNewAssets(NewAssets);
			TArray<FIKRetargetBatchAssetResult> Results;
			if (!NewAssets.IsEmpty())
			{
				InBatchOperation.GetScriptResults(Inputs, Batch, Results);
			}

			// the copies are finished, so they are no longer the run's to delete
			for (FAssetCopy& Asset : Assets)
			{
				Asset.Copy.Reset();
				Asset.CopyRaw = nullptr;
			}
			Release();
			if (!Result)
			{
				return;
			}
			if (NewAssets.IsEmpty())
			{
				const FString Error = FString::Printf(TEXT("%s: No animations were retargeted. The Output Log may say why."), *FunctionName);
				UE_LOGF(LogIKRigEditor, Warning, "%ls", *Error);
				Result->SetError(Error);
			}
			else
			{
				Result->SetValue(MoveTemp(Results));
			}
		}

		FIKRetargetBatchOperationInputs Inputs;
		FString FunctionName;
		TStrongObjectPtr<UAsyncFunctionResultIKRetargetBatchResults> Result;
		UIKRetargetBatchOperation::FScriptBatch Batch;

		TArray<FWatched> Watched;
		TWeakObjectPtr<const UIKRetargeter> RetargeterWeak;
		int32 RetargeterVersion = 0;
		TArray<FAssetCopy> Assets;
		// the sequences still to retarget (indices into Assets), in order
		TArray<int32> SequencesToConvert;

		EStep Step = EStep::Duplicate;
		TArray<FAdditiveRetargetSettings> SettingsToRestore;
		TUniquePtr<FRetargetProfile> Profile;
		TUniquePtr<FIKRetargetProcessor> Processor;
		TUniquePtr<FRetargetFrameEvaluator> Evaluator;
		TOptional<UE::IKRigEditor::Private::FScopedEditorInstancePointers> KeepEditorInstances;
		TArray<FRawAnimSequenceTrack> BoneTracks;

		// set while a step runs, so the run's own edits are not taken for edits from outside
		bool bInStep = false;
		FString PendingInterrupt;
		FDelegateHandle ObjectModifiedHandle;
		FDelegateHandle PreBeginPIEHandle;
		FDelegateHandle PreSaveHandle;
		FTSTicker::FDelegateHandle TickerHandle;
	};

	// the async runs that have not finished
	static TArray<TSharedRef<FBatchRetargetAsyncRun>> AsyncBatchRuns;

	bool FBatchRetargetAsyncRun::Tick(float InDeltaTime)
	{
		// the ticker keeps this run alive until the call returns, so it can let the list go
		const TSharedRef<FBatchRetargetAsyncRun> This = AsShared();
		auto End = [this, &This](const FString& InError)
		{
			Stop(InError);
			AsyncBatchRuns.Remove(This);
			return false;
		};

		UIKRetargetBatchOperation* BatchOperation = Batch.BatchOperation;
		if (!Result || !BatchOperation)
		{
			return End(FString());
		}

		// stopped from outside: completed by someone else (a script that stops the run with set_error), or cancelled through the token
		if (Result->bIsComplete)
		{
			return End(FString());
		}
		if (Result->IsCanceled())
		{
			return End(FString::Printf(TEXT("%s: %s The copies the run made were deleted."), *FunctionName, *UE::AsyncFunctionResult::CancelError));
		}

		const FString ReasonToStop = GetReasonToStop();
		if (!ReasonToStop.IsEmpty())
		{
			return End(FString::Printf(TEXT("%s: %s Nothing was retargeted, and the copies the run made were deleted."), *FunctionName, *ReasonToStop));
		}

		// the run's own edits, deletions included, are not edits from outside
		TGuardValue<bool> InStep(bInStep, true);
		LeaveOutDeletedAssets(*BatchOperation);

		// the batch's steps get no cancel button: the result is cancelled between them
		FScopedSlowTask Progress(0.0f, FText::GetEmpty(), false);
		switch (Step)
		{
		case EStep::Duplicate:
		{
			const FString Error = DuplicateAssets(*BatchOperation, Progress);
			if (!Error.IsEmpty())
			{
				return End(FString::Printf(TEXT("%s: %s"), *FunctionName, *Error));
			}
			Step = SequencesToConvert.IsEmpty() ? EStep::Finish : EStep::Convert;
			return true;
		}
		case EStep::Convert:
			ConvertNextSequence(*BatchOperation, Progress);
			Step = SequencesToConvert.IsEmpty() ? EStep::Finish : EStep::Convert;
			return true;
		case EStep::Finish:
		default:
			Finish(*BatchOperation, Progress);
			AsyncBatchRuns.Remove(This);
			return false;
		}
	}
}

UAsyncFunctionResultIKRetargetBatchResults* UIKRetargetBatchOperation::RunBatchRetargetAsync(const FIKRetargetBatchOperationInputs& Inputs, const TCHAR* InFunctionName)
{
	// a refused call raises a script error, as the synchronous functions do, and returns a result that has already failed with the same reason
	auto Refuse = [InFunctionName](const FString& InReason)
	{
		const FString Error = FString::Printf(TEXT("%s: %s"), InFunctionName, *InReason);
		UKismetSystemLibrary::RaiseScriptError(Error);
		return UE::AsyncFunctionResult::MakeErrorResult<UAsyncFunctionResultIKRetargetBatchResults>(Error);
	};
	auto RefuseAndLog = [&Refuse](const FString& InReason)
	{
		UE_LOGF(LogIKRigEditor, Warning, "Batch retarget aborted. %ls", *InReason);
		return Refuse(InReason);
	};

	// what the batch cannot start without
	if (!Inputs.IKRetargetAsset)
	{
		return RefuseAndLog(TEXT("No IK Retargeter was given (IKRetargetAsset is None)."));
	}
	if (Inputs.AssetsToRetarget.IsEmpty())
	{
		return RefuseAndLog(TEXT("There is nothing to retarget: no animation assets were given (AssetsToRetarget is empty)."));
	}
	if (GEditor && GEditor->IsPlaySessionInProgress())
	{
		return RefuseAndLog(TEXT("Play In Editor is running. Run the batch when it has stopped."));
	}
	// Each run points the retargeter's ops at its own processor and puts them back when it ends, so a second run that ended after the first
	// would put back pointers into the first run's processor, which is gone by then
	const UIKRetargeter* InputRetargeter = Inputs.IKRetargetAsset;
	if (UE::IKRigEditor::Private::AsyncBatchRuns.ContainsByPredicate([InputRetargeter](const TSharedRef<UE::IKRigEditor::Private::FBatchRetargetAsyncRun>& Run)
		{
			return Run->UsesRetargeter(InputRetargeter);
		}))
	{
		return RefuseAndLog(FString::Printf(TEXT("An earlier asynchronous batch with the IK Retargeter %s has not finished. Await its result first."),
			*InputRetargeter->GetName()));
	}

	// what RunBatchRetargetWithResults refuses, in its order
	FScriptBatch Batch;
	const FString Refusal = PrepareScriptBatch(Inputs, Batch);
	UIKRetargetBatchOperation* BatchOperation = Batch.BatchOperation;
	if (!Refusal.IsEmpty() || !BatchOperation)
	{
		return Refuse(Refusal);
	}

	// the meshes the batch uses, as RunRetarget falls back to them, and the assets it retargets
	FIKRetargetBatchOperationContext& Context = Batch.Context;
	const UIKRetargeter* Retargeter = Context.IKRetargetAsset;
	const UIKRigDefinition* SourceIKRig = Retargeter ? Retargeter->GetIKRig(ERetargetSourceOrTarget::Source) : nullptr;
	const UIKRigDefinition* TargetIKRig = Retargeter ? Retargeter->GetIKRig(ERetargetSourceOrTarget::Target) : nullptr;
	Context.SourceMesh = Context.SourceMesh ? Context.SourceMesh : (SourceIKRig ? SourceIKRig->GetPreviewMesh() : nullptr);
	Context.TargetMesh = Context.TargetMesh ? Context.TargetMesh : (TargetIKRig ? TargetIKRig->GetPreviewMesh() : nullptr);
	FString Missing;
	if (!Context.SourceMesh)
	{
		Missing = TEXT("No source mesh was given and the source IK Rig does not have one.");
	}
	else if (!Context.TargetMesh)
	{
		Missing = TEXT("No target mesh was given and the target IK Rig does not have one.");
	}
	else if (BatchOperation->BeginRun(Context) == 0)
	{
		Missing = TEXT("There is nothing to retarget: none of the given assets is an animation asset or Animation Blueprint that can be retargeted.");
	}
	if (!Missing.IsEmpty())
	{
		BatchOperation->RemoveFromRoot();
		return RefuseAndLog(Missing);
	}

	// the run starts on the next frame
	UAsyncFunctionResultIKRetargetBatchResults* Result = NewObject<UAsyncFunctionResultIKRetargetBatchResults>();
	const TSharedRef<UE::IKRigEditor::Private::FBatchRetargetAsyncRun> Run = MakeShared<UE::IKRigEditor::Private::FBatchRetargetAsyncRun>(Inputs, InFunctionName, Result, MoveTemp(Batch));
	UE::IKRigEditor::Private::AsyncBatchRuns.Add(Run);
	Run->Start();
	return Result;
}

void UIKRetargetBatchOperation::AbortAsyncBatches(const FString& InReason)
{
	const TArray<TSharedRef<UE::IKRigEditor::Private::FBatchRetargetAsyncRun>> Runs = MoveTemp(UE::IKRigEditor::Private::AsyncBatchRuns);
	UE::IKRigEditor::Private::AsyncBatchRuns.Reset();
	for (const TSharedRef<UE::IKRigEditor::Private::FBatchRetargetAsyncRun>& Run : Runs)
	{
		Run->Abort(InReason);
	}
}

#undef LOCTEXT_NAMESPACE
