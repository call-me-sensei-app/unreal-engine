// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AutoRTFM.h"
#include "AutoRTFMTestUtils.h"
#include "AutoRTFM/Testing.h"
#include "MyAutoRTFMTestObject.h"
#include "Misc/PackageName.h"
#include "Serialization/AsyncPackageLoader.h"
#include "UObject/LinkerInstancingContext.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobalsInternal.h"

#include "Catch2Includes.h"

TEST_CASE("UPackage.SetPackageFlagsTo")
{
	SECTION("Commit")
	{
		UPackage* Package = NewObject<UPackage>();
		Package->SetPackageFlagsTo(PKG_None);

		AutoRTFM::Testing::Commit([&]
		{
			Package->SetPackageFlagsTo(PKG_TransientFlags);
		});

		REQUIRE(Package->GetPackageFlags() == PKG_TransientFlags);
	}

	SECTION("Abort")
	{
		UPackage* Package = NewObject<UPackage>();
		Package->SetPackageFlagsTo(PKG_None);

		AutoRTFM::Testing::Abort([&]
		{
			Package->SetPackageFlagsTo(PKG_TransientFlags);
			REQUIRE(Package->GetPackageFlags() == PKG_TransientFlags);
			AutoRTFM::AbortTransaction();
		});

		REQUIRE(Package->GetPackageFlags() == PKG_None);
	}
}

TEST_CASE("UPackage.SetPackageFlags")
{
	SECTION("Commit")
	{
		UPackage* Package = NewObject<UPackage>();
		Package->SetPackageFlagsTo(PKG_RuntimeGenerated);

		AutoRTFM::Testing::Commit([&]
		{
			Package->SetPackageFlags(PKG_TransientFlags);
		});

		REQUIRE(Package->GetPackageFlags() == (PKG_RuntimeGenerated | PKG_TransientFlags));
	}

	SECTION("Abort")
	{
		UPackage* Package = NewObject<UPackage>();
		Package->SetPackageFlagsTo(PKG_RuntimeGenerated);

		AutoRTFM::Testing::Abort([&]
		{
			Package->SetPackageFlags(PKG_TransientFlags);
			REQUIRE(Package->GetPackageFlags() == (PKG_RuntimeGenerated | PKG_TransientFlags));
			AutoRTFM::AbortTransaction();
		});

		REQUIRE(Package->GetPackageFlags() == PKG_RuntimeGenerated);
	}
}

TEST_CASE("UPackage.ClearPackageFlags")
{
	SECTION("Commit")
	{
		UPackage* Package = NewObject<UPackage>();
		Package->SetPackageFlagsTo(PKG_RuntimeGenerated | PKG_TransientFlags);

		AutoRTFM::Testing::Commit([&]
		{
			Package->ClearPackageFlags(PKG_TransientFlags);
		});

		REQUIRE(Package->GetPackageFlags() == PKG_RuntimeGenerated);
	}

	SECTION("Abort")
	{
		UPackage* Package = NewObject<UPackage>();
		Package->SetPackageFlagsTo(PKG_RuntimeGenerated | PKG_TransientFlags);

		AutoRTFM::Testing::Abort([&]
		{
			Package->ClearPackageFlags(PKG_TransientFlags);
			REQUIRE(Package->GetPackageFlags() == PKG_RuntimeGenerated);
			AutoRTFM::AbortTransaction();
		});

		REQUIRE(Package->GetPackageFlags() == (PKG_RuntimeGenerated | PKG_TransientFlags));
	}
}

static const TCHAR* ObjectName = TEXT("TestObject");

// Based on `Engine\Private\Tests\Loading\AsyncLoadingTests_Shared.h`, we use similar logic
// here to make a package that the loader will see and be able to actually load!
enum class EShouldDeferPackageCreation : bool
{
	Yes = true,
	No = false,
};

struct AUTORTFM_DISABLE FPackageScopedMaker final
{
	FString PackageName;
	FString PackagePath;
	EShouldDeferPackageCreation ShouldDeferPackageCreation;

	FPackageScopedMaker(FString InPackageName, EShouldDeferPackageCreation InShouldDeferPackageCreation = EShouldDeferPackageCreation::No) :
		PackageName(InPackageName),
		PackagePath(FPackageName::LongPackageNameToFilename(*InPackageName, FPackageName::GetAssetPackageExtension())),
		ShouldDeferPackageCreation(InShouldDeferPackageCreation)
	{
		// We need to remove any previous package of the same name (could have occurred if a previous test ran segfaulted for instance).
		if (FPackageName::DoesPackageExist(PackageName))
		{
			REQUIRE(IPlatformFile::GetPlatformPhysical().SetReadOnly(*PackagePath, false));
			REQUIRE(IPlatformFile::GetPlatformPhysical().DeleteFile(*PackagePath));
		}

		if (ShouldDeferPackageCreation == EShouldDeferPackageCreation::No)
		{
			// `MakePackage` will assert that we were deferring package creation (so that if a user calls it later,
			// they actually asked to defer package creation before hand!). So we just switch it to yes to let
			// `MakePackage` succeed, which will switch it back anyways.
			ShouldDeferPackageCreation = EShouldDeferPackageCreation::Yes;
			MakePackage();
		}
	}

	void MakePackage()
	{
		check(ShouldDeferPackageCreation == EShouldDeferPackageCreation::Yes);

		// Ensure that async loading is done.
		FlushAsyncLoading();

		// Create a package.
		UPackage* const Package = CreatePackage(*PackageName);

		UObject* const Object = NewObject<UMyAutoRTFMTestObject>(Package, ObjectName, RF_Public | RF_Standalone);

		// Need to mark it is loaded.
		Package->MarkAsFullyLoaded();

		// Save the package to the file-system.
		REQUIRE(UPackage::SavePackage(Package, Object, *PackagePath, FSavePackageArgs()));

		// Make sure the package existed in our tables before.
		REQUIRE(FindObject<UObject>(nullptr, *PackageName) != nullptr);

		// GC and make sure everything gets cleaned up before loading.
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

		// Then make sure the package is no longer loaded in our tables after.
		REQUIRE(FindObject<UObject>(nullptr, *PackageName) == nullptr);

		ShouldDeferPackageCreation = EShouldDeferPackageCreation::No;
	}
};

// Creates a .uasset on disk whose only export is a UObjectRedirector pointing
// at the given destination. Mirrors FPackageScopedMaker -- save, verify, then
// GC out of memory so subsequent loads exercise the real loader path.
struct AUTORTFM_DISABLE FRedirectorScopedMaker final
{
	FString PackageName;
	FString PackagePath;

	FRedirectorScopedMaker(FString InPackageName, UObject* DestinationObject) :
		PackageName(InPackageName),
		PackagePath(FPackageName::LongPackageNameToFilename(*InPackageName, FPackageName::GetAssetPackageExtension()))
	{
		if (FPackageName::DoesPackageExist(PackageName))
		{
			REQUIRE(IPlatformFile::GetPlatformPhysical().SetReadOnly(*PackagePath, false));
			REQUIRE(IPlatformFile::GetPlatformPhysical().DeleteFile(*PackagePath));
		}

		FlushAsyncLoading();

		UPackage* const Package = CreatePackage(*PackageName);
		UObjectRedirector* const Redirector = NewObject<UObjectRedirector>(Package, ObjectName, RF_Public | RF_Standalone);
		Redirector->DestinationObject = DestinationObject;
		Package->MarkAsFullyLoaded();

		REQUIRE(UPackage::SavePackage(Package, Redirector, *PackagePath, FSavePackageArgs()));
		REQUIRE(FindObject<UObject>(nullptr, *PackageName) != nullptr);

		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

		REQUIRE(FindObject<UObject>(nullptr, *PackageName) == nullptr);
	}
};

TEST_CASE("UPackage.AsyncLoading")
{
	SECTION("DoesPackageExist")
	{
		AutoRTFM::Testing::Commit([&]
		{
			FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
			REQUIRE(!FPackageName::DoesPackageExist(Name));
		});
		
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			REQUIRE(FPackageName::DoesPackageExist(Name));
		});
	}

	SECTION("LoadPackageAsync")
	{
		int32 RequestId = -1;

		AutoRTFM::Testing::Commit([&]
		{
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			RequestId = LoadPackageAsync(Name);
		});

		FlushAsyncLoading(RequestId);
	}

	SECTION("LoadPackageAsync With Unrelated Transactional Retry")
	{
		int32 RequestId = -1;

		bool bFirst = true;

		AutoRTFM::Testing::Commit([&]
		{
			REQUIRE(!IsAsyncLoading());
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			RequestId = LoadPackageAsync(Name);

			if (bFirst)
			{
				AutoRTFM::Open([&]
				{
					bFirst = false;
				});

				// Check that this unrelated cascading retry doesn't leave the transactionally safe
				// async loading code in a bad state.
				AutoRTFM::CascadingRetryTransaction();
			}
		});

		FlushAsyncLoading(RequestId);
		REQUIRE(!IsAsyncLoading());
	}

	SECTION("IsAsyncLoading")
	{
		REQUIRE(!IsAsyncLoading());

		int32 RequestId = -1;

		AutoRTFM::Testing::Commit([&]
		{
			REQUIRE(!IsAsyncLoading());

			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			RequestId = LoadPackageAsync(Name);

			REQUIRE(IsAsyncLoading());
		});

		FlushAsyncLoading(RequestId);
	}

	SECTION("FlushAsyncLoading")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);
		int32 RequestId = LoadPackageAsync(Name);

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading(RequestId);
		});

		REQUIRE(FindObject<UPackage>(nullptr, *Name) != nullptr);
	}

	SECTION("FlushAsyncLoading Package Missing")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name, EShouldDeferPackageCreation::Yes);
		int32 RequestId = LoadPackageAsync(Name);

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading(RequestId);
		});

		REQUIRE(FindObject<UPackage>(nullptr, *Name) == nullptr);
	}

	SECTION("FlushAsyncLoading With Unrelated Transactional Retry")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);
		int32 RequestId = LoadPackageAsync(Name);

		bool bFirst = true;

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading(RequestId);

			if (bFirst)
			{
				AutoRTFM::Open([&]
				{
					bFirst = false;
				});

				// Check that this unrelated cascading retry doesn't leave the transactionally safe
				// async loading code in a bad state.
				AutoRTFM::CascadingRetryTransaction();
			}
		});

		REQUIRE(FindObject<UPackage>(nullptr, *Name) != nullptr);
	}

	SECTION("FlushAsyncLoading Empty")
	{
		FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
		int32 RequestId = LoadPackageAsync(Name);

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading();
		});
	}

	SECTION("FlushAsyncLoading One In One Out")
	{
		FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
		int32 RequestId1 = LoadPackageAsync(Name);

		AutoRTFM::Testing::Commit([&]
		{
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			int32 RequestId2 = LoadPackageAsync(Name);
			TArray<int32> RequestIds;
			RequestIds.Add(RequestId1);
			RequestIds.Add(RequestId2);
			FlushAsyncLoading(RequestIds);
		});
	}

	SECTION("CompletionDelegate is called closed")
	{
		AutoRTFM::Testing::Abort([&]
		{
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type) { REQUIRE(AutoRTFM::IsClosed()); });
			int RequestId = LoadPackageAsync(Name, CompletionDelegate);
			FlushAsyncLoading(RequestId);
			AutoRTFM::AbortTransaction();
		});
	}
	
	SECTION("CompletionDelegate aborts")
	{
		AutoRTFM::Testing::Abort([&]
		{
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type) { AutoRTFM::AbortTransaction(); });
			int RequestId = LoadPackageAsync(Name, CompletionDelegate);
			FlushAsyncLoading(RequestId);
			FAIL("Unreachable!");
		});
	}
	
	SECTION("FLoadPackageAsyncOptionalParams::CompletionDelegate is called closed")
	{
		AutoRTFM::Testing::Abort([&]
		{
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			FLoadPackageAsyncOptionalParams Params;
			Params.CompletionDelegate.Reset(new FLoadPackageAsyncDelegate());
			Params.CompletionDelegate->BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type) { REQUIRE(AutoRTFM::IsClosed()); });
			int RequestId = LoadPackageAsync(Name, MoveTemp(Params));
			FlushAsyncLoading(RequestId);
			AutoRTFM::AbortTransaction();
		});
	}
	
	SECTION("FLoadPackageAsyncOptionalParams::CompletionDelegate aborts")
	{
		AutoRTFM::Testing::Abort([&]
		{
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			FLoadPackageAsyncOptionalParams Params;
			Params.CompletionDelegate.Reset(new FLoadPackageAsyncDelegate());
			Params.CompletionDelegate->BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type) { AutoRTFM::AbortTransaction(); });
			int RequestId = LoadPackageAsync(Name, MoveTemp(Params));
			FlushAsyncLoading(RequestId);
			FAIL("Unreachable!");
		});
	}
	
	SECTION("FLoadPackageAsyncOptionalParams::CompletionDelegate creates UObject")
	{
		UMyAutoRTFMTestObject* OpenObject = nullptr;
		UMyAutoRTFMTestObject* ClosedObject = nullptr;

		AutoRTFM::Testing::Abort([&]
		{
			ClosedObject = NewObject<UMyAutoRTFMTestObject>();
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			FLoadPackageAsyncOptionalParams Params;
			Params.CompletionDelegate.Reset(new FLoadPackageAsyncDelegate());
			Params.CompletionDelegate->BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type)
			{
				OpenObject = NewObject<UMyAutoRTFMTestObject>();
				AutoRTFM::AbortTransaction();
			});
			int RequestId = LoadPackageAsync(Name, MoveTemp(Params));
			FlushAsyncLoading(RequestId);
			FAIL("Unreachable!");
		});

		REQUIRE(nullptr == ClosedObject);
		REQUIRE(nullptr == OpenObject);
	}
	
	SECTION("FLoadPackageAsyncOptionalParams::CompletionDelegate calls another LoadPackageAsync")
	{
		AutoRTFM::Testing::Abort([&]
		{
			FLoadPackageAsyncOptionalParams Params;
			Params.CompletionDelegate.Reset(new FLoadPackageAsyncDelegate());
			Params.CompletionDelegate->BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type)
			{
				int RequestId = LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), MoveTemp(Params));
				AutoRTFM::AbortTransaction();
			});
			int RequestId = LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), MoveTemp(Params));
			FlushAsyncLoading(RequestId);
			FAIL("Unreachable!");
		});
	}

	SECTION("Multiple retries because of multiple loads with commit")
	{
		AutoRTFMTestUtils::FScopedRetry Retry(AutoRTFM::ForTheRuntime::EAutoRTFMRetryTransactionState::NoRetry);

		int NumCompletionCallbacks = 0;
		AutoRTFM::Testing::Commit([&]
		{
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type) 
			{
				// Do this open so we can check how many retries occurred.
				AutoRTFM::Open([&] { NumCompletionCallbacks++; });
			});

			TArray<int32> RequestIds;
			RequestIds.Add(LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), CompletionDelegate));
			RequestIds.Add(LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), CompletionDelegate));
			RequestIds.Add(LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), CompletionDelegate));

			FlushAsyncLoading(RequestIds);
			REQUIRE(3 == NumCompletionCallbacks);
		});
	}

	SECTION("Multiple retries because of multiple loads with abort")
	{
		AutoRTFMTestUtils::FScopedRetry Retry(AutoRTFM::ForTheRuntime::EAutoRTFMRetryTransactionState::NoRetry);

		int NumCompletionCallbacks = 0;
		AutoRTFM::Testing::Abort([&]
		{
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type) 
			{
				// Do this open so we can check how many retries occurred.
				AutoRTFM::Open([&] { NumCompletionCallbacks++; });
			});

			TArray<int32> RequestIds;
			RequestIds.Add(LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), CompletionDelegate));
			RequestIds.Add(LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), CompletionDelegate));
			RequestIds.Add(LoadPackageAsync(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__), CompletionDelegate));

			FlushAsyncLoading(RequestIds);
			REQUIRE(3 == NumCompletionCallbacks);

			AutoRTFM::AbortTransaction();
		});
	}

	SECTION("Stack Local Linker Instancing Context")
	{
		int32 RequestId = -1;

		AutoRTFM::Testing::Commit([&]
		{
			FLinkerInstancingContext Context;
			FLoadPackageAsyncOptionalParams Params;
			Params.InstancingContext = &Context;
			FString Name(FString::Printf(TEXT("/AutoRTFMTestPackage%d"), __LINE__));
			RequestId = LoadPackageAsync(Name, MoveTemp(Params));
		});

		FlushAsyncLoading(RequestId);
	}

	SECTION("Trashed Package")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
		REQUIRE(Package);
			
		TrashObject(Package);

		AutoRTFM::Testing::Commit([&]
		{
			UPackage* const ReloadedPackage = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(ReloadedPackage);
			REQUIRE(ReloadedPackage->GetFName() == Name);

			REQUIRE(Package != ReloadedPackage);
		});
	}

	SECTION("Find Package Loaded In Transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			// Make sure the package doesn't exist.
			REQUIRE(FindObject<UObject>(nullptr, *Name) == nullptr);

			UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(Package);

			TArray<UObject*> Objects;

			REQUIRE(StaticFindAllObjects(Objects, UObject::StaticClass(), *Name));
			REQUIRE(Objects.Num() == 1);
			REQUIRE(Objects[0] == Package);
		});
	}

	SECTION("Trash Package that was created in same transaction as reloaded")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(Package);
			
			TrashObject(Package);

			UPackage* const ReloadedPackage = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(ReloadedPackage);
			REQUIRE(ReloadedPackage->GetFName() == Name);

			REQUIRE(Package != ReloadedPackage);
		});
	}

	SECTION("Trash Package that was found in the same transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);
		UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
		REQUIRE(Package);

		AutoRTFM::Testing::Commit([&]
		{
			UPackage* const FoundPackage = FindObject<UPackage>(nullptr, *Name);
			REQUIRE(Package == FoundPackage);
			
			TrashObject(Package);

			UPackage* const ReloadedPackage = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(ReloadedPackage);
			REQUIRE(ReloadedPackage->GetFName() == Name);

			REQUIRE(Package != ReloadedPackage);
		});

		UPackage* const FoundPackage = FindObject<UPackage>(nullptr, *Name);
		REQUIRE(Package != FoundPackage);
	}

	SECTION("Multiple retries to load multiple packages")
	{
		FString Name1(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _1(Name1);

		FString Name2(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _2(Name2);

		FString Name3(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _3(Name3);

		FString Name4(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _4(Name4);

		TArray<FString> PackagesToLoad({Name1, Name2, Name3, Name4});

		AutoRTFM::Testing::Commit([&]
		{
			for (const FString& Name : PackagesToLoad)
			{
				UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
				REQUIRE(Package);
			}
		});
	}

	SECTION("Multiple retries to load multiple packages with trashing")
	{
		FString Name1(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _1(Name1);

		FString Name2(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _2(Name2);

		FString Name3(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _3(Name3);

		FString Name4(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _4(Name4);

		TArray<FString> PackagesToLoad({Name1, Name2, Name3, Name4});

		AutoRTFM::Testing::Commit([&]
		{
			for (const FString& Name : PackagesToLoad)
			{
				UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
				REQUIRE(Package);

				TrashObject(Package);

				UPackage* const ReloadedPackage = LoadPackage(nullptr, *Name, LOAD_None);
				REQUIRE(ReloadedPackage);
				REQUIRE(ReloadedPackage->GetFName() == Name);

				REQUIRE(Package != ReloadedPackage);
			}
		});
	}

	SECTION("Multiple async loads")
	{
		FString Name1(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _1(Name1);

		FString Name2(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _2(Name2);

		AutoRTFM::Testing::Commit([&]
		{
			REQUIRE(FindObject<UPackage>(nullptr, *Name1) == nullptr);
			REQUIRE(FindObject<UPackage>(nullptr, *Name2) == nullptr);

			FLoadPackageAsyncDelegate Delegate;
			const int32 Id1 = LoadPackageAsync(Name1, Delegate);
			const int32 Id2 = LoadPackageAsync(Name2, Delegate);
			FlushAsyncLoading(Id2);
			
			REQUIRE(FindObject<UPackage>(nullptr, *Name2) != nullptr);
		});
	}

	SECTION("Load With Custom Name")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			FName CustomName("CustomName", 1);

			FLoadPackageAsyncDelegate Delegate;

			Delegate.BindLambda([&](const FName& Name, UPackage* const Package, EAsyncLoadingResult::Type Result)
			{
				REQUIRE(EAsyncLoadingResult::Succeeded == Result);
				REQUIRE(Package->GetFName() == Name);
				REQUIRE(CustomName == Name);
			});

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), CustomName, Delegate));
		});
	}

	SECTION("Trash And Load With Custom Name")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		bool bHit = false;

		UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
		REQUIRE(Package);

		AutoRTFM::Testing::Commit([&]
		{
			TrashObject(Package);

			FName CustomName("CustomName", 2);

			FLoadPackageAsyncDelegate Delegate;

			Delegate.BindLambda([&](const FName& Name, UPackage* const Package, EAsyncLoadingResult::Type Result)
			{
				REQUIRE(AutoRTFM::IsClosed());
				REQUIRE(EAsyncLoadingResult::Succeeded == Result);
				REQUIRE(Package->GetFName() == Name);
				REQUIRE(CustomName == Name);
				bHit = true;
			});

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), CustomName, Delegate));
		});

		REQUIRE(bHit);
	}

	SECTION("Transactionally allocated shared pointer captured by value in completion delegate")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Transact([&]
		{
			TSharedRef<bool> TransactionallyCreatedPtr = MakeShared<bool>(false);

			bool bHit = false;
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&bHit, TransactionallyCreatedPtr](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});
	}

	SECTION("Transactionally allocated shared pointer to shared from this captured by value in completion delegate")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Transact([&]
		{
			struct FThing final : TSharedFromThis<FThing>
			{
				FThing(bool bInMember) : bMember(bInMember) {}
				bool bMember = false;
			};
			TSharedRef<FThing> TransactionallyCreatedPtr = MakeShared<FThing>(false);

			bool bHit = false;
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&bHit, TransactionallyCreatedPtr](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});
	}

	SECTION("Transactionally allocated weak pointer captured by value in completion delegate")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Transact([&]
		{
			TSharedRef<bool> TransactionallyCreatedPtr = MakeShared<bool>(false);

			TWeakPtr<bool> WeakPtr = TransactionallyCreatedPtr;

			bool bHit = false;
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&bHit, WeakPtr](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});
	}

	SECTION("Transactionally allocated weak pointer to shared from this captured by value in completion delegate")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Transact([&]
		{
			struct FThing final : TSharedFromThis<FThing>
			{
				FThing(bool bInMember) : bMember(bInMember) {}
				bool bMember = false;
			};
			TSharedRef<FThing> TransactionallyCreatedPtr = MakeShared<FThing>(false);

			TWeakPtr<FThing> WeakPtr = TransactionallyCreatedPtr;

			bool bHit = false;
			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&bHit, WeakPtr](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});
	}

	SECTION("Transactionally allocated shared pointer captured by value in completion delegate in a child")
	{
		FString Name1(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _1(Name1);

		FString Name2(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _2(Name2);

		AutoRTFM::Transact([&]
		{
			FLoadPackageAsyncDelegate CompletionDelegate;
			LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name1), NAME_None, CompletionDelegate);

			AutoRTFM::Transact([&]
			{
				TSharedRef<bool> TransactionallyCreatedPtr = MakeShared<bool>(false);

				FLoadPackageAsyncDelegate CompletionDelegate;
				CompletionDelegate.BindLambda([TransactionallyCreatedPtr](const FName&, UPackage*, EAsyncLoadingResult::Type Type) {});

				LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name2), NAME_None, CompletionDelegate);

				AutoRTFM::AbortTransaction();
			});

			AutoRTFM::AbortTransaction();
		});
	}

	SECTION("First Time Load Package, Second Time Don't")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		bool bHit = false;

		bool bFirst = true;

		FName CustomName("CustomName", 3);

		FLoadPackageAsyncDelegate Delegate;

		Delegate.BindLambda([&](const FName& Name, UPackage* const Package, EAsyncLoadingResult::Type Result)
		{
			REQUIRE(!AutoRTFM::IsTransactional());
			REQUIRE(EAsyncLoadingResult::Succeeded == Result);
			REQUIRE(Package->GetFName() == Name);
			REQUIRE(CustomName == Name);
			bHit = true;
		});

		AutoRTFM::Testing::Commit([&]
		{
			if (!bFirst)
			{
				return;
			}

			AutoRTFM::OnRetry([&] { bFirst = false; });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), CustomName, Delegate));
		});

		FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), CustomName, Delegate));

		REQUIRE(bHit);
	}

	SECTION("Object is correct during trashing")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
		REQUIRE(Package);

		UMyAutoRTFMTestObject* const Object = FindObject<UMyAutoRTFMTestObject>(Package, ObjectName);
		REQUIRE(Object);

		REQUIRE(Object->Value == 42);

		Object->Value = 13;

		AutoRTFM::Testing::Commit([&]
		{
			REQUIRE(Object->Value == 13);
			TrashObject(Package);

			UPackage* const ReloadedPackage = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(ReloadedPackage);

			UMyAutoRTFMTestObject* const ReloadedObject = FindObject<UMyAutoRTFMTestObject>(ReloadedPackage, ObjectName);
			REQUIRE(ReloadedObject);

			REQUIRE(ReloadedObject->Value == 42);
		});
	}

	SECTION("Object has correct name")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
		REQUIRE(Package);

		FString ObjectPath = Name;
		ObjectPath.Append(TEXT("."));
		ObjectPath.Append(ObjectName);

		UMyAutoRTFMTestObject* const Object = FindObject<UMyAutoRTFMTestObject>(nullptr, ObjectPath);
		REQUIRE(Object);
	}

	SECTION("Object has correct name in transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(Package);

			FString ObjectPath = Name;
			ObjectPath.Append(TEXT("."));
			ObjectPath.Append(ObjectName);

			UMyAutoRTFMTestObject* const Object = FindObject<UMyAutoRTFMTestObject>(nullptr, ObjectPath);
			REQUIRE(Object);
		});
	}

	SECTION("Create unrelated UObject's before package load")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			// A completely unrelated UObject to the package.
			UPackage* const UnrelatedPackage = NewObject<UPackage>();
			REQUIRE(UnrelatedPackage);

			UPackage* const Package = LoadPackage(nullptr, *Name, LOAD_None);
			REQUIRE(Package);
		});
	}

	SECTION("Flush In Child Transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker _(Name);

		AutoRTFM::Testing::Commit([&]
		{
			FLoadPackageAsyncDelegate Delegate;
			int32 RequestId = LoadPackageAsync(*Name, Delegate);

			AutoRTFM::Testing::Commit([&]
			{
				FlushAsyncLoading(RequestId);
			});
		});
	}

	const auto MakeCompletionDelegate = [](bool& bCompleted)
	{
		FLoadPackageAsyncDelegate Delegate;
		Delegate.BindLambda([&bCompleted] AUTORTFM_ENABLE (const FName&, UPackage* Package, EAsyncLoadingResult::Type Result)
		{
			REQUIRE(Package != nullptr);
			REQUIRE(Result == EAsyncLoadingResult::Succeeded);
			bCompleted = true;
		});
		return Delegate;
	};

	SECTION("Flush lower request id in transaction after flushing higher request id")
	{
		FString NameA(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackageA%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FString NameB(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackageB%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker ScopeA(NameA);
		FPackageScopedMaker ScopeB(NameB);
		const FPackagePath PathA = FPackagePath::FromPackageNameUnchecked(*NameA);
		const FPackagePath PathB = FPackagePath::FromPackageNameUnchecked(*NameB);

		bool bCompletedA = false;
		bool bCompletedB = false;

		ON_SCOPE_EXIT
		{
			FlushAsyncLoading();
		};

		const FLoadPackageAsyncDelegate DelegateA = MakeCompletionDelegate(bCompletedA);
		const FLoadPackageAsyncDelegate DelegateB = MakeCompletionDelegate(bCompletedB);

		// Queue both requests before loading resumes so B's higher priority can take effect.
		SuspendAsyncLoading();
		const int32 RequestIdA = LoadPackageAsync(PathA, NAME_None, DelegateA, PKG_None, INDEX_NONE, 0);
		const int32 RequestIdB = LoadPackageAsync(PathB, NAME_None, DelegateB, PKG_None, INDEX_NONE, 1000);
		ResumeAsyncLoading();

		REQUIRE(RequestIdA > 0);
		REQUIRE(RequestIdB > RequestIdA);

		FlushAsyncLoading(RequestIdB);
		REQUIRE(bCompletedB);
		REQUIRE(!bCompletedA);

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading(RequestIdA);
			REQUIRE(bCompletedA);
		});
	}

	SECTION("Full flush in transaction flushes pre-existing and deferred requests")
	{
		FString NameA(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackageA%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FString NameB(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackageB%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker ScopeA(NameA);
		FPackageScopedMaker ScopeB(NameB);
		const FPackagePath PathA = FPackagePath::FromPackageNameUnchecked(*NameA);
		const FPackagePath PathB = FPackagePath::FromPackageNameUnchecked(*NameB);

		bool bCompletedA = false;
		bool bCompletedB = false;

		ON_SCOPE_EXIT
		{
			FlushAsyncLoading();
		};

		const FLoadPackageAsyncDelegate DelegateA = MakeCompletionDelegate(bCompletedA);

		// Queue A outside the transaction so it is pending when the transaction starts.
		LoadPackageAsync(PathA, NAME_None, DelegateA);

		AutoRTFM::Testing::Commit([&]
		{
			FLoadPackageAsyncDelegate DelegateB;
			DelegateB.BindLambda([&](const FName&, UPackage* Package, EAsyncLoadingResult::Type Result)
			{
				REQUIRE(Package != nullptr);
				REQUIRE(Result == EAsyncLoadingResult::Succeeded);
				bCompletedB = true;
			});

			LoadPackageAsync(PathB, NAME_None, DelegateB);
			FlushAsyncLoading();
			REQUIRE(bCompletedA);
			REQUIRE(bCompletedB);
		});
	}

	SECTION("Flush request started in previous transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker Scope(Name);
		const FPackagePath Path = FPackagePath::FromPackageNameUnchecked(*Name);

		bool bCompleted = false;

		ON_SCOPE_EXIT
		{
			FlushAsyncLoading();
		};

		const FLoadPackageAsyncDelegate Delegate = MakeCompletionDelegate(bCompleted);

		int32 RequestId = INDEX_NONE;
		SuspendAsyncLoading();
		AutoRTFM::Testing::Commit([&]
		{
			RequestId = LoadPackageAsync(Path, NAME_None, Delegate);
		});
		const bool bCompletedWhileSuspended = bCompleted;
		ResumeAsyncLoading();
		REQUIRE(!bCompletedWhileSuspended);

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading(RequestId);
			REQUIRE(bCompleted);
		});
	}

	SECTION("HasPendingRequests reports pending for PackageCacheMiss after commit")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker Scope(Name);
		const FPackagePath Path = FPackagePath::FromPackageNameUnchecked(*Name);

		bool bCompleted = false;
		const FLoadPackageAsyncDelegate Delegate = MakeCompletionDelegate(bCompleted);

		ON_SCOPE_EXIT
		{
			FlushAsyncLoading();
		};

		int32 RequestId = INDEX_NONE;
		SuspendAsyncLoading();
		AutoRTFM::Testing::Commit([&]
		{
			RequestId = LoadPackageAsync(Path, NAME_None, Delegate);
		});

		const bool bPendingWhileSuspended = GetAsyncPackageLoader().HasPendingRequests(MakeArrayView(&RequestId, 1));
		ResumeAsyncLoading();
		REQUIRE(bPendingWhileSuspended);

		FlushAsyncLoading(RequestId);
		REQUIRE(bCompleted);
		REQUIRE(!GetAsyncPackageLoader().HasPendingRequests(MakeArrayView(&RequestId, 1)));
	}

	SECTION("Full flush in transaction does not cache failed pre-existing load")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker Scope(Name, EShouldDeferPackageCreation::Yes);
		const FPackagePath Path = FPackagePath::FromPackageNameUnchecked(*Name);

		bool bFailedMissing = false;
		FLoadPackageAsyncDelegate MissingDelegate;
		MissingDelegate.BindLambda([&bFailedMissing] AUTORTFM_ENABLE (const FName&, UPackage* Package, EAsyncLoadingResult::Type Result)
		{
			REQUIRE(Package == nullptr);
			REQUIRE(Result == EAsyncLoadingResult::FailedMissing);
			bFailedMissing = true;
		});

		ON_SCOPE_EXIT
		{
			FlushAsyncLoading();
		};

		// Queue a failing load outside the transaction while suspended so it is flushed during the retry.
		SuspendAsyncLoading();
		LoadPackageAsync(Path, NAME_None, MissingDelegate);
		ResumeAsyncLoading();

		AutoRTFM::Testing::Commit([&]
		{
			FlushAsyncLoading();
		});
		REQUIRE(bFailedMissing);

		Scope.MakePackage();

		bool bSucceeded = false;

		AutoRTFM::Testing::Commit([&]
		{
			// Bind the delegate in closed code so EpicClang emits a closed clone of the functor.
			FLoadPackageAsyncDelegate SucceededDelegate;
			SucceededDelegate.BindLambda([&](const FName&, UPackage* Package, EAsyncLoadingResult::Type Result)
			{
				REQUIRE(Package != nullptr);
				REQUIRE(Result == EAsyncLoadingResult::Succeeded);
				bSucceeded = true;
			});

			FlushAsyncLoading(LoadPackageAsync(Path, NAME_None, SucceededDelegate));
			REQUIRE(bSucceeded);
		});
	}

	SECTION("Packaged Load Fails First Time")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));

		FPackageScopedMaker Scope(Name, EShouldDeferPackageCreation::Yes);

		{
			bool bHit = false;

			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::FailedMissing); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		}

		Scope.MakePackage();

		{
			bool bHit = false;

			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		}
	}

	SECTION("Packaged Load Fails First Time, Second Try in Transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));

		FPackageScopedMaker Scope(Name, EShouldDeferPackageCreation::Yes);

		{
			bool bHit = false;

			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::FailedMissing); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		}

		Scope.MakePackage();

		AutoRTFM::Transact([&]
		{
			bool bHit = false;

			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});
	}

	SECTION("Packaged Load Fails First Time In Transaction, Second Try in Transaction")
	{
		FString Name(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d"), FPlatformProcess::GetCurrentProcessId(), __LINE__));

		FPackageScopedMaker Scope(Name, EShouldDeferPackageCreation::Yes);

		AutoRTFM::Transact([&]
		{
			bool bHit = false;

			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::FailedMissing); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});

		Scope.MakePackage();

		AutoRTFM::Transact([&]
		{
			bool bHit = false;

			FLoadPackageAsyncDelegate CompletionDelegate;
			CompletionDelegate.BindLambda([&](const FName&, UPackage*, EAsyncLoadingResult::Type Type) { bHit = true; REQUIRE(Type == EAsyncLoadingResult::Succeeded); });

			FlushAsyncLoading(LoadPackageAsync(FPackagePath::FromPackageNameUnchecked(*Name), NAME_None, CompletionDelegate));

			REQUIRE(bHit);
		});
	}

	SECTION("Redirect: sync-load a package that is itself a redirector")
	{
		FString RealName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Real"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker RealMaker(RealName);

		UPackage* const RealPackage = LoadPackage(nullptr, *RealName, LOAD_None);
		REQUIRE(RealPackage);
		UObject* const RealObject = FindObject<UObject>(RealPackage, ObjectName);
		REQUIRE(RealObject);

		FString RedirName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Redir"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FRedirectorScopedMaker RedirMaker(RedirName, RealObject);

		AutoRTFM::Testing::Commit([&]
		{
			UPackage* const Loaded = LoadPackage(nullptr, *RedirName, LOAD_None);
			REQUIRE(Loaded);
			REQUIRE(Loaded->GetFName() == FName(*RedirName));
		});
	}

	SECTION("Redirect: load a redirector inside a transaction and reach its destination")
	{
		FString RealName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Real"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker RealMaker(RealName);

		UPackage* const RealPackage = LoadPackage(nullptr, *RealName, LOAD_None);
		REQUIRE(RealPackage);
		UMyAutoRTFMTestObject* const RealObject = FindObject<UMyAutoRTFMTestObject>(RealPackage, ObjectName);
		REQUIRE(RealObject);

		FString RedirName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Redir"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FRedirectorScopedMaker RedirMaker(RedirName, RealObject);

		AutoRTFM::Testing::Commit([&]
		{
			UPackage* const LoadedRedir = LoadPackage(nullptr, *RedirName, LOAD_None);
			REQUIRE(LoadedRedir);
			REQUIRE(LoadedRedir->GetFName() == FName(*RedirName));

			UObjectRedirector* const Redirector = FindObject<UObjectRedirector>(LoadedRedir, ObjectName);
			REQUIRE(Redirector);
			REQUIRE(Redirector->DestinationObject);

			UMyAutoRTFMTestObject* const Destination = Cast<UMyAutoRTFMTestObject>(Redirector->DestinationObject);
			REQUIRE(Destination);
			REQUIRE(Destination->GetOutermost()->GetFName() == FName(*RealName));
			REQUIRE(Destination->Value == 42);
		});
	}

	SECTION("Redirect: concurrent load through redirector while sync-loading the target")
	{
		FString TargetName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Target"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker TargetMaker(TargetName);

		UPackage* const TargetPackage = LoadPackage(nullptr, *TargetName, LOAD_None);
		REQUIRE(TargetPackage);
		UObject* const TargetObject = FindObject<UObject>(TargetPackage, ObjectName);
		REQUIRE(TargetObject);

		FString RedirName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Redir"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FRedirectorScopedMaker RedirMaker(RedirName, TargetObject);

		AutoRTFM::Testing::Commit([&]
		{
			FLoadPackageAsyncDelegate Delegate;
			const int32 RedirReq = LoadPackageAsync(RedirName, Delegate);

			UPackage* const Loaded = LoadPackage(nullptr, *TargetName, LOAD_None);
			REQUIRE(Loaded);
			REQUIRE(Loaded->GetFName() == FName(*TargetName));

			FlushAsyncLoading(RedirReq);
		});
	}

	SECTION("Redirect: trash a redirector package then sync-load it again in a transaction")
	{
		FString RealName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Real"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FPackageScopedMaker RealMaker(RealName);

		UPackage* const RealPackage = LoadPackage(nullptr, *RealName, LOAD_None);
		REQUIRE(RealPackage);
		UObject* const RealObject = FindObject<UObject>(RealPackage, ObjectName);
		REQUIRE(RealObject);

		FString RedirName(FString::Printf(TEXT("/Game/%dAutoRTFMTestPackage%d_Redir"), FPlatformProcess::GetCurrentProcessId(), __LINE__));
		FRedirectorScopedMaker RedirMaker(RedirName, RealObject);

		UPackage* const RedirPackage = LoadPackage(nullptr, *RedirName, LOAD_None);
		REQUIRE(RedirPackage);

		AutoRTFM::Testing::Commit([&]
		{
			TrashObject(RedirPackage);

			UPackage* const Reloaded = LoadPackage(nullptr, *RedirName, LOAD_None);
			REQUIRE(Reloaded);
			REQUIRE(Reloaded->GetFName() == FName(*RedirName));
			REQUIRE(RedirPackage != Reloaded);
		});
	}
}
