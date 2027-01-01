// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AutoRTFM.h"
#include "ControlRigGizmoLibrary.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreDelegates.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FControlRigBuildCachedShapeLibraryNamesTest,
	"Animation.ControlRig.Shape.BuildCachedShapeLibraryNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FControlRigBuildCachedShapeLibraryNamesTest::RunTest(const FString& Parameters)
{
	UControlRigShapeLibrary* LoadedLibrary = NewObject<UControlRigShapeLibrary>(GetTransientPackage(), TEXT("TestShapeLibraryLoaded"));
	LoadedLibrary->DefaultShape.ShapeName = TEXT("DefaultShape");
	LoadedLibrary->Shapes.AddDefaulted_GetRef().ShapeName = TEXT("Circle_Thin");
	LoadedLibrary->Shapes.AddDefaulted_GetRef().ShapeName = TEXT("Box_Thick");
	LoadedLibrary->Shapes.AddDefaulted_GetRef().ShapeName = TEXT("Circle_Thin"); // duplicate should be deduplicated

	const FSoftObjectPath LoadedPath(LoadedLibrary);
	const FSoftObjectPath UnloadedPath(TEXT("/Game/NonExistent/UnloadedShapeLib.UnloadedShapeLib"));

	TArray<TSoftObjectPtr<UControlRigShapeLibrary>> Libraries;
	Libraries.Add(TSoftObjectPtr<UControlRigShapeLibrary>()); // null entry should be skipped
	Libraries.Add(TSoftObjectPtr<UControlRigShapeLibrary>(LoadedLibrary));
	Libraries.Add(TSoftObjectPtr<UControlRigShapeLibrary>(UnloadedPath));

	// Seed a prior cache entry for the unloaded library; BuildCachedShapeLibraryNames must preserve it when bAllowLoad is false.
	TArray<FControlRigCachedShapeLibraryNames> CachedNames;
	{
		FControlRigCachedShapeLibraryNames& Prior = CachedNames.AddDefaulted_GetRef();
		Prior.LibraryPath = UnloadedPath;
		Prior.ShapeNames = { TEXT("PreservedShape") };
	}

	UControlRigShapeLibrary::BuildCachedShapeLibraryNames(Libraries, CachedNames, /*bAllowLoad=*/false, TEXT("BuildCachedShapeLibraryNamesTest"));

	TestEqual(TEXT("cache contains loaded and preserved entries"), CachedNames.Num(), 2);

	const FControlRigCachedShapeLibraryNames* LoadedEntry = CachedNames.FindByPredicate(
		[&LoadedPath](const FControlRigCachedShapeLibraryNames& Entry) { return Entry.LibraryPath == LoadedPath; });
	if (TestNotNull(TEXT("loaded library entry present"), LoadedEntry))
	{
		TestEqual(TEXT("deduplicated shape count"), LoadedEntry->ShapeNames.Num(), 3);
		TestTrue(TEXT("contains DefaultShape"), LoadedEntry->ShapeNames.Contains(TEXT("DefaultShape")));
		TestTrue(TEXT("contains Circle_Thin"), LoadedEntry->ShapeNames.Contains(TEXT("Circle_Thin")));
		TestTrue(TEXT("contains Box_Thick"), LoadedEntry->ShapeNames.Contains(TEXT("Box_Thick")));
	}

	const FControlRigCachedShapeLibraryNames* PreservedEntry = CachedNames.FindByPredicate(
		[&UnloadedPath](const FControlRigCachedShapeLibraryNames& Entry) { return Entry.LibraryPath == UnloadedPath; });
	if (TestNotNull(TEXT("unloaded library prior cache entry preserved"), PreservedEntry))
	{
		TestTrue(TEXT("preserved shape name kept"), PreservedEntry->ShapeNames.Contains(TEXT("PreservedShape")));
	}

	LoadedLibrary->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FControlRigDoesShapeExistNoSyncLoadTest,
	"Animation.ControlRig.Shape.DoesShapeExistNoSyncLoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FControlRigDoesShapeExistNoSyncLoadTest::RunTest(const FString& Parameters)
{
	int32 SyncLoadCount = 0;
	const FDelegateHandle SyncLoadHandle = FCoreDelegates::OnSyncLoadPackage.AddLambda(
		[&SyncLoadCount] AUTORTFM_ENABLE (const FString&)
		{
			++SyncLoadCount;
		});
	ON_SCOPE_EXIT
	{
		FCoreDelegates::OnSyncLoadPackage.Remove(SyncLoadHandle);
	};

	// Two unloaded libraries sharing the same short asset name in different directories must not collide in the cache.
	const FSoftObjectPath LibPathA(TEXT("/Game/DirA/SharedLib.SharedLib"));
	const FSoftObjectPath LibPathB(TEXT("/Game/DirB/SharedLib.SharedLib"));

	TArray<FControlRigCachedShapeLibraryNames> CachedNames;
	{
		FControlRigCachedShapeLibraryNames& EntryA = CachedNames.AddDefaulted_GetRef();
		EntryA.LibraryPath = LibPathA;
		EntryA.ShapeNames = { TEXT("Default"), TEXT("OnlyInA") };

		FControlRigCachedShapeLibraryNames& EntryB = CachedNames.AddDefaulted_GetRef();
		EntryB.LibraryPath = LibPathB;
		EntryB.ShapeNames = { TEXT("Default"), TEXT("OnlyInB") };
	}

	// Only reference LibPathA: OnlyInB from LibPathB must not match despite identical short name.
	{
		TArray<TSoftObjectPtr<UControlRigShapeLibrary>> LibrariesOnlyA;
		LibrariesOnlyA.Add(TSoftObjectPtr<UControlRigShapeLibrary>(LibPathA));

		const TMap<FString, FString> EmptyNameMap;
		TestTrue(TEXT("unqualified shape in DirA matches"), UControlRigShapeLibrary::DoesShapeExist(TEXT("OnlyInA"), LibrariesOnlyA, EmptyNameMap, CachedNames));
		TestTrue(TEXT("namespaced shape in DirA matches"), UControlRigShapeLibrary::DoesShapeExist(TEXT("SharedLib.OnlyInA"), LibrariesOnlyA, EmptyNameMap, CachedNames));
		TestFalse(TEXT("same-short-name shape from DirB does not match DirA"), UControlRigShapeLibrary::DoesShapeExist(TEXT("OnlyInB"), LibrariesOnlyA, EmptyNameMap, CachedNames));
		TestFalse(TEXT("unknown shape returns false"), UControlRigShapeLibrary::DoesShapeExist(TEXT("DoesNotExist"), LibrariesOnlyA, EmptyNameMap, CachedNames));

		TMap<FString, FString> RemappedNames;
		RemappedNames.Add(TEXT("SharedLib"), TEXT("CustomNS"));
		TestTrue(TEXT("remapped namespace matches"), UControlRigShapeLibrary::DoesShapeExist(TEXT("CustomNS.OnlyInA"), LibrariesOnlyA, RemappedNames, CachedNames));
	}

	// A loaded library should be queried live even when the cache is stale.
	{
		UControlRigShapeLibrary* LiveLibrary = NewObject<UControlRigShapeLibrary>(GetTransientPackage(), TEXT("LiveShapeLibrary"));
		LiveLibrary->DefaultShape.ShapeName = TEXT("LiveDefault");
		LiveLibrary->Shapes.AddDefaulted_GetRef().ShapeName = TEXT("AddedAfterSave");

		TArray<TSoftObjectPtr<UControlRigShapeLibrary>> LiveLibraries;
		LiveLibraries.Add(TSoftObjectPtr<UControlRigShapeLibrary>(LiveLibrary));

		TArray<FControlRigCachedShapeLibraryNames> StaleCache;
		FControlRigCachedShapeLibraryNames& StaleEntry = StaleCache.AddDefaulted_GetRef();
		StaleEntry.LibraryPath = FSoftObjectPath(LiveLibrary);
		StaleEntry.ShapeNames = { TEXT("RemovedShape") };

		const TMap<FString, FString> EmptyNameMap;
		TestTrue(TEXT("live loaded library finds newly added shape"), UControlRigShapeLibrary::DoesShapeExist(TEXT("AddedAfterSave"), LiveLibraries, EmptyNameMap, StaleCache));
		TestFalse(TEXT("live loaded library ignores stale cached shape"), UControlRigShapeLibrary::DoesShapeExist(TEXT("RemovedShape"), LiveLibraries, EmptyNameMap, StaleCache));

		LiveLibrary->MarkAsGarbage();
	}

	TestEqual(TEXT("DoesShapeExist triggered zero synchronous loads"), SyncLoadCount, 0);
	return true;
}

#endif
