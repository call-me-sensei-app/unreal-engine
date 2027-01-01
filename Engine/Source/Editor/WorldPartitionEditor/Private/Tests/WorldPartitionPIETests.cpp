// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "GameFramework/GameModeBase.h"
#include "GameFramework/PlayerStart.h"
#include "GameFramework/WorldSettings.h"
#include "HAL/FileManager.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Tests/AutomationCommon.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionSubsystem.h"

#define TEST_NAME_ROOT "System.Engine.WorldPartition.PIE"

namespace WorldPartitionPIETests
{
	constexpr float PlayInEditorTimeoutSeconds = 60.0f;

	UWorld* NewMap(bool bIsPartitioned)
	{
		TGuardValue<bool> UnattendedScriptGuard(GIsRunningUnattendedScript, true);
		return GEditor->NewMap(bIsPartitioned);
	}

	void CleanupTempMapFolder(const FString& InFolderPackageName)
	{
		NewMap(/*bIsPartitioned=*/false);

		// Clear RF_Standalone on transient assets saved alongside the temporary map (e.g. HLODLayer assets) so GC releases their file handles.
		const FString FolderPrefix = InFolderPackageName + TEXT("/");
		for (TObjectIterator<UPackage> It; It; ++It)
		{
			UPackage* Package = *It;
			if (Package && Package->GetName().StartsWith(FolderPrefix))
			{
				ForEachObjectWithPackage(Package, [](UObject* Object)
				{
					Object->ClearFlags(RF_Standalone);
					return true;
				}, EGetObjectsFlags::IncludeNestedObjects);
			}
		}

		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

		FString MountPoint = FPackageName::GetPackageMountPoint(InFolderPackageName).ToString();
		if (MountPoint.IsEmpty())
		{
			MountPoint = TEXT("/Game");
		}
		else if (!MountPoint.StartsWith(TEXT("/")))
		{
			MountPoint = TEXT("/") + MountPoint;
		}
		const FString FolderRelativePath = InFolderPackageName.RightChop(MountPoint.Len());
		const TArray<FString> FoldersToDelete =
		{
			InFolderPackageName,
			MountPoint + TEXT("/__ExternalActors__") + FolderRelativePath,
			MountPoint + TEXT("/__ExternalObjects__") + FolderRelativePath
		};
		for (const FString& FolderToDelete : FoldersToDelete)
		{
			IFileManager::Get().DeleteDirectory(*FPackageName::LongPackageNameToFilename(FolderToDelete), false, true);
		}
	}

	struct FReopenMapTestState
	{
		FString FolderPackageName;
		FString MapPackageName;
		TWeakObjectPtr<AActor> UnsavedActorToDelete;
		FName DeletedActorName;
		FName KeptActorName;
		TWeakObjectPtr<UWorld> InitialPlayWorld;
	};

	bool RunDeleteUnsavedActorAndReopenMapTest(FAutomationTestBase& Test, bool bRunGCBeforeReopen)
	{
		TSharedRef<FReopenMapTestState> State = MakeShared<FReopenMapTestState>();
		State->FolderPackageName = FString::Printf(TEXT("/Game/WorldPartitionTests/PIEDeleteUnsavedActor_%s"), *FGuid::NewGuid().ToString());
		State->MapPackageName = State->FolderPackageName + TEXT("/TestMap");

		UWorld* World = NewMap(/*bIsPartitioned=*/true);
		if (!Test.TestNotNull(TEXT("New partitioned map"), World))
		{
			return false;
		}

		World->GetWorldSettings()->DefaultGameMode = AGameModeBase::StaticClass();
		World->SpawnActor<APlayerStart>(FVector::ZeroVector, FRotator::ZeroRotator);

		if (!Test.TestTrue(TEXT("Save temporary partitioned map"), UEditorLoadingAndSavingUtils::SaveMap(World, State->MapPackageName)))
		{
			CleanupTempMapFolder(State->FolderPackageName);
			return false;
		}

		// Reopen the saved map to match the repro setup
		NewMap(/*bIsPartitioned=*/false);
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

		World = UEditorLoadingAndSavingUtils::LoadMap(State->MapPackageName);
		if (!Test.TestNotNull(TEXT("Reload saved partitioned map"), World))
		{
			CleanupTempMapFolder(State->FolderPackageName);
			return false;
		}

		// Use the canonical loaded package name (e.g. /Engine/... when running without a game project, /Game/... otherwise)
		// so that `open` matches the already-loaded EditorWorld and re-duplicates it via CreatePIEWorldByDuplication.
		State->MapPackageName = World->GetOutermost()->GetName();
		State->FolderPackageName = FPackageName::GetLongPackagePath(State->MapPackageName);

		// Spawn two unsaved spatially loaded actors near the PlayerStart so both land in the same streamed cell during PIE
		FActorSpawnParameters SpawnParams;
		SpawnParams.bCreateActorPackage = true;
		AStaticMeshActor* UnsavedActorToDelete = World->SpawnActor<AStaticMeshActor>(FVector::ZeroVector, FRotator::ZeroRotator, SpawnParams);
		AStaticMeshActor* UnsavedActorToKeep = World->SpawnActor<AStaticMeshActor>(FVector(100.0, 0.0, 0.0), FRotator::ZeroRotator, SpawnParams);
		if (!Test.TestNotNull(TEXT("Spawn unsaved actor to delete"), UnsavedActorToDelete) || !Test.TestNotNull(TEXT("Spawn unsaved actor to keep"), UnsavedActorToKeep))
		{
			CleanupTempMapFolder(State->FolderPackageName);
			return false;
		}

		UnsavedActorToDelete->SetIsSpatiallyLoaded(true);
		UnsavedActorToKeep->SetIsSpatiallyLoaded(true);
		Test.TestTrue(TEXT("Unsaved actor to delete has external package"), UnsavedActorToDelete->IsPackageExternal());
		Test.TestTrue(TEXT("Unsaved actor to keep has external package"), UnsavedActorToKeep->IsPackageExternal());
		State->UnsavedActorToDelete = UnsavedActorToDelete;
		State->DeletedActorName = UnsavedActorToDelete->GetFName();
		State->KeptActorName = UnsavedActorToKeep->GetFName();

		// Start PIE
		ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(/*bSimulateInEditor=*/false));

		ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand([State]()
		{
			return GEditor->PlayWorld != nullptr;
		},
		[&Test, State]()
		{
			Test.AddError(TEXT("Play In Editor didn't start in time."));
			return true;
		}, PlayInEditorTimeoutSeconds));

		// Delete the unsaved actor from the editor world during PIE, optionally GC, then reopen the map in PIE
		ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([&Test, State, bRunGCBeforeReopen]()
		{
			UWorld* PlayWorld = GEditor->PlayWorld;
			UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();
			if (!Test.TestNotNull(TEXT("PlayWorld"), PlayWorld) || !Test.TestNotNull(TEXT("EditorWorld"), EditorWorld))
			{
				return true;
			}

			State->InitialPlayWorld = PlayWorld;

			PlayWorld->BlockTillLevelStreamingCompleted();

			bool bFoundDeletedInInitialPIE = false;
			bool bFoundKeptInInitialPIE = false;
			for (TActorIterator<AStaticMeshActor> It(PlayWorld); It; ++It)
			{
				bFoundDeletedInInitialPIE |= (It->GetFName() == State->DeletedActorName);
				bFoundKeptInInitialPIE |= (It->GetFName() == State->KeptActorName);
			}
			Test.TestTrue(TEXT("Unsaved actor to delete is streamed into initial PIE world"), bFoundDeletedInInitialPIE);
			Test.TestTrue(TEXT("Unsaved actor to keep is streamed into initial PIE world"), bFoundKeptInInitialPIE);

			AActor* EditorActor = State->UnsavedActorToDelete.Get();
			if (Test.TestNotNull(TEXT("Unsaved editor actor exists before deletion"), EditorActor))
			{
				Test.TestTrue(TEXT("Delete unsaved actor from editor world during PIE"), EditorWorld->EditorDestroyActor(EditorActor, /*bShouldModifyLevel=*/false));
			}

			if (bRunGCBeforeReopen)
			{
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			}

			GEngine->Exec(PlayWorld, *FString::Printf(TEXT("open %s"), *State->MapPackageName));
			return true;
		}));

		// Wait for the PIE world to finish reloading into a new UWorld instance
		ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand([State]()
		{
			return GEditor->PlayWorld != nullptr && GEditor->PlayWorld != State->InitialPlayWorld.Get();
		},
		[&Test]()
		{
			Test.AddError(TEXT("PIE world didn't reopen map in time."));
			return true;
		}, PlayInEditorTimeoutSeconds));

		// Verify streaming completes cleanly and the deleted actor is absent (and wasn't moved out of the editor world)
		ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([&Test, State, bRunGCBeforeReopen]()
		{
			UWorld* ReopenedPlayWorld = GEditor->PlayWorld;
			if (!Test.TestNotNull(TEXT("Reopened PlayWorld"), ReopenedPlayWorld))
			{
				return true;
			}

			ReopenedPlayWorld->BlockTillLevelStreamingCompleted();

			bool bFoundKeptInReopenedPIE = false;
			for (TActorIterator<AStaticMeshActor> It(ReopenedPlayWorld); It; ++It)
			{
				Test.TestNotEqual(TEXT("Deleted unsaved actor should not exist in reopened PIE world"), It->GetFName(), State->DeletedActorName);
				bFoundKeptInReopenedPIE |= (It->GetFName() == State->KeptActorName);
			}
			Test.TestTrue(TEXT("Kept unsaved actor should still exist in reopened PIE world"), bFoundKeptInReopenedPIE);

			if (!bRunGCBeforeReopen)
			{
				if (AActor* DeletedEditorActor = State->UnsavedActorToDelete.Get(/*bEvenIfPendingKill=*/true))
				{
					Test.TestNotEqual(TEXT("Deleted garbage editor actor should not be renamed into the PIE package"), DeletedEditorActor->GetPackage(), ReopenedPlayWorld->GetPackage());
				}
			}

			return true;
		}));

		ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand());
		ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand([State]()
		{
			if (GEditor->PlayWorld != nullptr)
			{
				return false;
			}
			CleanupTempMapFolder(State->FolderPackageName);
			return true;
		},
		[&Test, State]()
		{
			Test.AddError(TEXT("Play In Editor didn't end in time."));
			CleanupTempMapFolder(State->FolderPackageName);
			return true;
		}, PlayInEditorTimeoutSeconds));

		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWorldPartitionPIEDeleteUnsavedActorAndReopenWithGCTest, TEST_NAME_ROOT ".DeleteUnsavedActorAndReopenMapWithGC", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FWorldPartitionPIEDeleteUnsavedActorAndReopenWithGCTest::RunTest(const FString& Parameters)
{
	return WorldPartitionPIETests::RunDeleteUnsavedActorAndReopenMapTest(*this, /*bRunGCBeforeReopen=*/true);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWorldPartitionPIEDeleteUnsavedActorAndReopenWithoutGCTest, TEST_NAME_ROOT ".DeleteUnsavedActorAndReopenMapWithoutGC", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FWorldPartitionPIEDeleteUnsavedActorAndReopenWithoutGCTest::RunTest(const FString& Parameters)
{
	return WorldPartitionPIETests::RunDeleteUnsavedActorAndReopenMapTest(*this, /*bRunGCBeforeReopen=*/false);
}

#undef TEST_NAME_ROOT

#endif
