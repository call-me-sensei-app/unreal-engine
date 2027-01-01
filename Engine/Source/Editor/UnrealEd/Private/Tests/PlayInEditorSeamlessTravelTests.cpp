// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Delegates/IDelegateInstance.h"
#include "Editor.h"
#include "Editor/UnrealEdEngine.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameMapsSettings.h"
#include "LevelEditor.h"
#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"
#include "PlayInEditorDataTypes.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "Templates/UnrealTemplate.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UnrealEdGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

/** Requests a play session in this process with one client, whatever the editor's own play settings are. */
DEFINE_LATENT_AUTOMATION_COMMAND(FStartSingleProcessPlaySessionCommand);

bool FStartSingleProcessPlaySessionCommand::Update()
{
	// The editor's saved settings can ask for separate processes, which saves content first and can prompt.
	TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings(NewObject<ULevelEditorPlaySettings>());
	PlaySettings->SetRunUnderOneProcess(true);
	PlaySettings->SetPlayNumberOfClients(1);
	PlaySettings->SetPlayNetMode(EPlayNetMode::PIE_Standalone);
	PlaySettings->bLaunchSeparateServer = false;

	FLevelEditorModule& LevelEditorModule = FModuleManager::Get().GetModuleChecked<FLevelEditorModule>(TEXT("LevelEditor"));

	FRequestPlaySessionParams Params;
	Params.EditorPlaySettings = PlaySettings.Get();
	// An online login would make start-up asynchronous, and it could then outlast this test.
	Params.bAllowOnlineSubsystem = false;
	Params.DestinationSlateViewport = LevelEditorModule.GetFirstActiveViewport();
	if (GUnrealEd->CheckForPlayerStart() == nullptr)
	{
		FAutomationEditorCommonUtils::SetPlaySessionStartToActiveViewport(Params);
	}

	GUnrealEd->RequestPlaySession(Params);
	return true;
}

/** Waits for the play session to begin play, then ends it while a seamless travel is still pending. */
DEFINE_LATENT_AUTOMATION_COMMAND_ONE_PARAMETER(FEndPlaySessionWithPendingSeamlessTravelCommand, FAutomationTestBase*, Test);

bool FEndPlaySessionWithPendingSeamlessTravelCommand::Update()
{
	UWorld* PlayWorld = GEditor->PlayWorld;
	if (!PlayWorld || !PlayWorld->HasBegunPlay())
	{
		constexpr double TimeoutSeconds = 120.0;
		if (GetCurrentRunTime() <= TimeoutSeconds)
		{
			return false;
		}

		Test->AddError(TEXT("The play session did not begin play"));
		if (PlayWorld)
		{
			GEditor->EndPlayMap();
		}
		else if (GEditor->IsPlaySessionRequestQueued() && !GEditor->IsPlayingSessionInEditor())
		{
			// Only a request that has not started yet can be cancelled: a session that is already being set up still
			// needs the session info this would reset, and has no world yet for EndPlayMap to end.
			GEditor->CancelRequestPlaySession();
		}
		return true;
	}

	if (!Test->TestFalse(TEXT("the map started a seamless travel of its own"), PlayWorld->IsInSeamlessTravel()))
	{
		// Starting another travel would replace that one, and replacing does not tear down its transition world.
		GEditor->EndPlayMap();
		return true;
	}

	{
		// With no transition map the handler makes an empty transition world on the spot, so nothing is loaded. The
		// travel stays pending until the next tick, which never comes for this session.
		TGuardValue<FSoftObjectPath> TransitionMapGuard(GetMutableDefault<UGameMapsSettings>()->TransitionMap, FSoftObjectPath());
		PlayWorld->SeamlessTravel(TEXT("/Engine/Maps/Entry"), /*bAbsolute*/ true);
	}

	Test->TestTrue(TEXT("seamless travel pending"), PlayWorld->IsInSeamlessTravel());
	const UWorld* TransitionWorld = GEngine->SeamlessTravelHandlerForWorld(PlayWorld).GetLoadedWorld();
	Test->TestNotNull(TEXT("transition world created for the pending travel"), TransitionWorld);

	// EndPlayMap releases every world of the session either way, so whether the transition world survives says nothing.
	// What matters is that it was cleaned up first, and inside the window where the play world is the current world.
	bool bTransitionWorldCleanedUp = false;
	bool bCleanedUpAsPlayInEditorWorld = false;
	const FDelegateHandle WorldCleanupHandle = FWorldDelegates::OnWorldCleanup.AddLambda(
		[TransitionWorld, &bTransitionWorldCleanedUp, &bCleanedUpAsPlayInEditorWorld](UWorld* World, bool bSessionEnded, bool bCleanupResources)
		{
			if (World == TransitionWorld)
			{
				bTransitionWorldCleanedUp = true;
				bCleanedUpAsPlayInEditorWorld = GIsPlayInEditorWorld;
			}
		});

	GEditor->EndPlayMap();

	FWorldDelegates::OnWorldCleanup.Remove(WorldCleanupHandle);

	Test->TestTrue(TEXT("transition world cleaned up when the play session ended"), bTransitionWorldCleanedUp);
	Test->TestTrue(TEXT("transition world cleaned up while the play world was the current world"), bCleanedUpAsPlayInEditorWorld);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayInEditorEndWithPendingSeamlessTravelTest
	, "System.Editor.PlayInEditor.EndWithPendingSeamlessTravelCleansUpTransitionWorld"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPlayInEditorEndWithPendingSeamlessTravelTest::RunTest(const FString& Parameters)
{
	// Starting a play session in a project that enables CommonUI without its viewport client logs this error. It has
	// nothing to do with what is tested here.
	AddExpectedError(TEXT("Using CommonUI without a CommonGameViewportClient"), EAutomationExpectedErrorFlags::Contains, -1);

	// Requesting a play session ends one that is already running, so only run from a clean slate.
	if (GEditor->IsPlaySessionInProgress() || GEditor->IsPlayingOnLocalPCSession())
	{
		AddError(TEXT("This test requires no active or queued play session"));
		return false;
	}

	// Play on a new empty map, so the session starts quickly and the map cannot start a travel of its own.
	FAutomationEditorCommonUtils::CreateNewMap();

	ADD_LATENT_AUTOMATION_COMMAND(FStartSingleProcessPlaySessionCommand());
	ADD_LATENT_AUTOMATION_COMMAND(FEndPlaySessionWithPendingSeamlessTravelCommand(this));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
