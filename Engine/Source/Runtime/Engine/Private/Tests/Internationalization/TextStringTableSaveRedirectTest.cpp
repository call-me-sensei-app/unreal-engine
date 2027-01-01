// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Internationalization/StringTable.h"
#include "Internationalization/StringTableCoreFwd.h"
#include "Internationalization/StringTableRegistry.h"
#include "Internationalization/Text.h"
#include "Internationalization/TextKey.h"
#include "Misc/PackageName.h"
#include "Misc/RedirectCollector.h"
#include "Misc/ScopeExit.h"
#include "Serialization/ArchiveUObject.h"
#include "UObject/NameTypes.h"
#include "UObject/Object.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/UObjectGlobals.h"

namespace TextStringTableSaveRedirectTest
{
	// Saving archive with the flags of a package save pass that records every name and object it is given.
	class FReferenceRecordingArchive final : public FArchiveUObject
	{
	public:
		explicit FReferenceRecordingArchive(bool bInIsObjectReferenceCollector)
		{
			SetIsSaving(true);
			SetIsPersistent(true);
			ArIsObjectReferenceCollector = bInIsObjectReferenceCollector;
		}

		using FArchiveUObject::operator<<;

		virtual FArchive& operator<<(FName& Value) override
		{
			Names.Add(Value);
			return *this;
		}

		virtual FArchive& operator<<(UObject*& Value) override
		{
			Objects.Add(Value);
			return *this;
		}

		virtual FString GetArchiveName() const override
		{
			return TEXT("FReferenceRecordingArchive");
		}

		TArray<FName> Names;
		TArray<UObject*> Objects;
	};
}

// A table id redirected while saving must be given to the reference-collecting pass, which maps the names later passes may write,
// and that pass must be given the string table asset the id redirects to.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTextStringTableSaveRedirectTest,
	"System.Engine.Internationalization.StringTable.SaveCollectsRedirectedTableId",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FTextStringTableSaveRedirectTest::RunTest(const FString& Parameters)
{
	using namespace TextStringTableSaveRedirectTest;

	// Asset references are only collected for a table id whose package exists, so the old id names an engine content package; it is never loaded.
	const FName OldTableId("/Engine/EngineDamageTypes/DmgTypeBP_Environmental.DmgTypeBP_Environmental");
	const FSoftObjectPath OldPath(OldTableId.ToString());
	const FSoftObjectPath NewPath("/Engine/EngineDamageTypes/DmgTypeBP_SaveRedirectTest.DmgTypeBP_SaveRedirectTest");
	const FName NewTableId(*NewPath.ToString());
	const FTextKey Key(TEXTVIEW("SaveCollectsRedirectedTableIdKey"));

	if (!TestTrue(TEXT("The package of the old table id exists"), FPackageName::DoesPackageExist(OldPath.GetLongPackageName())))
	{
		return false;
	}

	// The redirect is process-wide while the test runs and is removed afterwards, so it must not replace a real one
	if (!TestTrue(TEXT("The old table id has no asset path redirect"), GRedirectCollector.GetAssetPathRedirection(OldPath).IsNull()))
	{
		return false;
	}

	// The old id is not a registered string table and the new one has no entries. A missing entry is logged once per process.
	AddExpectedErrorPlain(TEXT("SaveCollectsRedirectedTableIdKey"), EAutomationExpectedErrorFlags::Contains, -1);

	// A string table object in the transient package is not registered by itself: register its table under the new id
	UStringTable* NewTableAsset = NewObject<UStringTable>(GetTransientPackage());
	FStringTableRegistry::Get().RegisterStringTable(NewTableId, NewTableAsset->GetMutableStringTable());
	GRedirectCollector.AddAssetPathRedirection(OldPath, NewPath);
	ON_SCOPE_EXIT
	{
		GRedirectCollector.RemoveAssetPathRedirection(OldPath);
		FStringTableRegistry::Get().UnregisterStringTable(NewTableId);
	};

	FText Text = FText::FromStringTable(OldTableId, Key, EStringTableLoadingPolicy::Find);

	FReferenceRecordingArchive HarvestArchive(/*bInIsObjectReferenceCollector*/ true);
	HarvestArchive << Text;

	FReferenceRecordingArchive ExportArchive(/*bInIsObjectReferenceCollector*/ false);
	ExportArchive << Text;

	// The table id is the only name a text writes to an archive that is not a reference collector.
	if (!TestEqual(TEXT("Number of names the export pass wrote"), ExportArchive.Names.Num(), 1))
	{
		return false;
	}

	const FName ExportedTableId = ExportArchive.Names[0];
	TestEqual(TEXT("Table id the export pass wrote"), ExportedTableId.ToString(), NewTableId.ToString());
	TestTrue(TEXT("The harvest pass saw the table id the export pass wrote"), HarvestArchive.Names.Contains(ExportedTableId));
	TestTrue(TEXT("The harvest pass saw the string table asset of the redirected id"), HarvestArchive.Objects.Contains(NewTableAsset));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
