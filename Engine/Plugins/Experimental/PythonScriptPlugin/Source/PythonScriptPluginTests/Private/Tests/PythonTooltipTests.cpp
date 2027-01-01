// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "IPythonScriptPlugin.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "PythonScriptTypes.h"
#include "UObject/Package.h"

#if WITH_AUTOMATION_TESTS

namespace UE::PythonScriptPlugin::Tests::Tooltips
{
	constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	/** Create a transient Blueprint class with the given tooltip, have Python generate its wrapped type, and check the docstring holds the expected text. */
	static void TestWrappedClassTooltip(FAutomationTestBase& Test, const TCHAR* Description, const TCHAR* Tooltip, const TCHAR* ExpectedDocText)
	{
		UPackage* Package = CreatePackage(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/PyTooltipTestBlueprint")).ToString());
		Package->SetFlags(RF_Transient);
		UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(UObject::StaticClass(), Package, TEXT("PyTooltipTestBlueprint"), BPTYPE_Normal,
			UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
		if (!Test.TestNotNull(FString::Printf(TEXT("%s: the Blueprint is created"), Description), Blueprint)
			|| !Test.TestNotNull(FString::Printf(TEXT("%s: and compiled"), Description), Blueprint->GeneratedClass.Get()))
		{
			return;
		}

		UClass* BlueprintClass = Blueprint->GeneratedClass;
		BlueprintClass->SetMetaData(TEXT("ToolTip"), Tooltip);
		if (Test.TestEqual(FString::Printf(TEXT("%s: the class reports the tooltip"), Description), BlueprintClass->GetToolTipText().ToString(), FString(Tooltip)))
		{
			FPythonCommandEx Command;
			Command.ExecutionMode = EPythonCommandExecutionMode::ExecuteFile;
			Command.Command = FString::Printf(TEXT(
				"import unreal\n"
				"wrapped_type = unreal.get_type_from_class(unreal.find_object(None, '%s'))\n"
				"assert '%s' in (wrapped_type.__doc__ or ''), repr(wrapped_type.__doc__)\n"),
				*BlueprintClass->GetPathName(), ExpectedDocText);

			const bool bRan = IPythonScriptPlugin::Get()->ExecPythonCommandEx(Command);
			Test.TestTrue(FString::Printf(TEXT("%s: the wrapped type's docstring holds the tooltip [%s]"), Description, *Command.CommandResult), bRan);
		}

		Blueprint->MarkAsGarbage();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPythonTooltipTrailingAtTest, "System.Plugins.PythonScriptPlugin.Tooltips.TrailingAt", UE::PythonScriptPlugin::Tests::Tooltips::TestFlags)
bool FPythonTooltipTrailingAtTest::RunTest(const FString& Parameters)
{
	using namespace UE::PythonScriptPlugin::Tests::Tooltips;

	IPythonScriptPlugin* Python = IPythonScriptPlugin::Get();
	if (Python == nullptr || !Python->IsPythonAvailable())
	{
		AddInfo(TEXT("Python is not available."));
		return true;
	}

	TestWrappedClassTooltip(*this, TEXT("A tooltip ending in @"), TEXT("Trailing @"), TEXT("Trailing @"));
	TestWrappedClassTooltip(*this, TEXT("A tooltip ending in @@"), TEXT("Trailing @@"), TEXT("Trailing @"));
	return true;
}

#endif // WITH_AUTOMATION_TESTS
