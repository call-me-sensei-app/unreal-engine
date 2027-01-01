// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CommonUITypes.h"
#include "CommonUserWidget.h"
#include "Containers/Ticker.h"
#include "Engine/DataTable.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "Input/CommonUIActionRouterBase.h"
#include "Input/CommonUIInputTypes.h"
#include "Input/UIActionBinding.h"
#include "Misc/ScopedCVar.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::CommonUI::Test::ActionRouter
{
	/**
	 * A local player with its action router, in a world without a player controller, and a user widget holding two persistent bindings
	 * that are not added to it yet. The destructor tears everything down.
	 */
	struct FRouterTestFixture
	{
		UWorld* World = nullptr;
		// Held strongly: the router is a subsystem of this player
		TStrongObjectPtr<ULocalPlayer> LocalPlayer;
		UCommonUIActionRouterBase* Router = nullptr;
		UCommonUserWidget* Holder = nullptr;
		// The only reference to the Slate widget: dropping it destructs the user widget
		TSharedPtr<SWidget> HolderSlate;
		FUIActionBindingHandle FirstHandle;
		FUIActionBindingHandle SecondHandle;

		explicit FRouterTestFixture(FAutomationTestBase& Test)
		{
			const FName WorldName = MakeUniqueObjectName(GetTransientPackage(), UWorld::StaticClass(), TEXT("CommonUIActionRouterTestWorld"));
			World = UWorld::CreateWorld(EWorldType::PIE, false, WorldName);
			World->SetShouldTick(false);
			GEngine->CreateNewWorldContext(EWorldType::PIE).SetCurrentWorld(World);
			World->SetGameInstance(NewObject<UGameInstance>(GEngine));
			// The fake world has no player controller, so an input config the router applies has no player input to take its tags
			Test.AddExpectedError(TEXT("Null player input, unable to"), EAutomationExpectedErrorFlags::Contains, -1);

			{
				const FScopedCVar<bool> SkipViewportClientCheck(TEXT("CommonUI.Debug.CheckGameViewportClientValid"), false);
				LocalPlayer.Reset(NewObject<ULocalPlayer>(GEngine));
				LocalPlayer->PlayerAdded(nullptr, FPlatformUserId::CreateFromInternalId(0));
			}
			Router = LocalPlayer->GetSubsystem<UCommonUIActionRouterBase>();

			Holder = CreateWidget<UCommonUserWidget>(World, UCommonUserWidget::StaticClass());
			Holder->SetPlayerContext(FLocalPlayerContext(LocalPlayer.Get(), World));
			HolderSlate = Holder->TakeWidget();

			UDataTable* Actions = NewObject<UDataTable>(GetTransientPackage());
			Actions->RowStruct = FCommonInputActionDataBase::StaticStruct();
			Actions->AddRow(TEXT("FirstAction"), FCommonInputActionDataBase());
			Actions->AddRow(TEXT("SecondAction"), FCommonInputActionDataBase());
			FirstHandle = CreatePersistentBinding(Actions, TEXT("FirstAction"));
			SecondHandle = CreatePersistentBinding(Actions, TEXT("SecondAction"));
		}

		~FRouterTestFixture()
		{
			FirstHandle.Unregister();
			SecondHandle.Unregister();
			HolderSlate.Reset();
			LocalPlayer->PlayerRemoved();
			LocalPlayer.Reset();
			GEngine->DestroyWorldContext(World);
			World->DestroyWorld(false);
		}

		bool IsReady(FAutomationTestBase& Test) const
		{
			return Test.TestNotNull(TEXT("Setup: the router"), Router)
				&& Test.TestTrue(TEXT("Setup: both bindings exist"), FirstHandle.IsValid() && SecondHandle.IsValid());
		}

	private:
		FUIActionBindingHandle CreatePersistentBinding(UDataTable* Actions, FName RowName) const
		{
			FDataTableRowHandle ActionRow;
			ActionRow.DataTable = Actions;
			ActionRow.RowName = RowName;
			FBindUIActionArgs Args(ActionRow, FSimpleDelegate::CreateLambda([]() {}));
			Args.bIsPersistent = true;
			return FUIActionBinding::TryCreate(*Holder, Args, 0);
		}
	};
}

// A widget with no activatable parent keeps its bindings in a pending registration, which the router's next tick registers.
// Registering a persistent binding broadcasts OnBoundActionsUpdated, and a listener that removes another binding of the same widget
// must keep that binding out of the router.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonUIActionRouterRefreshSkipsRemovedBindingTest,
	"CommonUI.Input.ActionRouter.RefreshSkipsBindingRemovedByListener",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCommonUIActionRouterRefreshSkipsRemovedBindingTest::RunTest(const FString& Parameters)
{
	UE::CommonUI::Test::ActionRouter::FRouterTestFixture Fixture(*this);
	UCommonUIActionRouterBase* Router = Fixture.Router;
	UCommonUserWidget* Holder = Fixture.Holder;
	const FUIActionBindingHandle& FirstHandle = Fixture.FirstHandle;
	const FUIActionBindingHandle& SecondHandle = Fixture.SecondHandle;
	if (Fixture.IsReady(*this))
	{
		// The widget has no node, so both bindings wait in its pending registration, in this order
		Holder->AddActionBinding(FirstHandle);
		Holder->AddActionBinding(SecondHandle);
		TestFalse(TEXT("Setup: the router does not run the first binding before its tick"), Router->GatherActiveBindings().Contains(FirstHandle));

		bool bListenerRemovedSecond = false;
		const FDelegateHandle Listener = Router->OnBoundActionsUpdated().AddLambda([Holder, SecondHandle, &bListenerRemovedSecond]()
		{
			if (!bListenerRemovedSecond)
			{
				bListenerRemovedSecond = true;
				Holder->RemoveActionBinding(SecondHandle);
			}
		});
		FTSTicker::GetCoreTicker().Tick(0.0f);
		Router->OnBoundActionsUpdated().Remove(Listener);

		const TArray<FUIActionBindingHandle> ActiveBindings = Router->GatherActiveBindings();
		TestTrue(TEXT("Setup: registering the first binding notified the listener"), bListenerRemovedSecond);
		TestTrue(TEXT("The router runs the first binding"), ActiveBindings.Contains(FirstHandle));
		TestFalse(TEXT("The router does not run the binding the listener removed"), ActiveBindings.Contains(SecondHandle));
		TestFalse(TEXT("The widget no longer lists the removed binding"), Holder->GetActionBindings().Contains(SecondHandle));
	}
	return true;
}

// RefreshBoundActions registers a widget's pending bindings one by one, and each persistent one broadcasts OnBoundActionsUpdated.
// A listener that destructs the widget (here by dropping its Slate widget) must keep the bindings not registered yet out of the router.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCommonUIActionRouterRefreshSkipsDestructedWidgetTest,
	"CommonUI.Input.ActionRouter.RefreshSkipsBindingsOfWidgetDestructedByListener",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCommonUIActionRouterRefreshSkipsDestructedWidgetTest::RunTest(const FString& Parameters)
{
	UE::CommonUI::Test::ActionRouter::FRouterTestFixture Fixture(*this);
	UCommonUIActionRouterBase* Router = Fixture.Router;
	UCommonUserWidget* Holder = Fixture.Holder;
	const FUIActionBindingHandle& FirstHandle = Fixture.FirstHandle;
	const FUIActionBindingHandle& SecondHandle = Fixture.SecondHandle;
	if (Fixture.IsReady(*this))
	{
		// The widget has no node, so both bindings wait in its pending registration, in this order
		Holder->AddActionBinding(FirstHandle);
		Holder->AddActionBinding(SecondHandle);

		bool bListenerDestructedHolder = false;
		const FDelegateHandle Listener = Router->OnBoundActionsUpdated().AddLambda([&Fixture, &bListenerDestructedHolder]()
		{
			if (!bListenerDestructedHolder)
			{
				bListenerDestructedHolder = true;
				Fixture.HolderSlate.Reset();
			}
		});
		FTSTicker::GetCoreTicker().Tick(0.0f);
		Router->OnBoundActionsUpdated().Remove(Listener);

		const TArray<FUIActionBindingHandle> ActiveBindings = Router->GatherActiveBindings();
		TestTrue(TEXT("Setup: registering the first binding notified the listener"), bListenerDestructedHolder);
		TestFalse(TEXT("Setup: the widget lost its Slate widget"), Holder->GetCachedWidget().IsValid());
		TestFalse(TEXT("The router does not run the binding registered before the widget was destructed"), ActiveBindings.Contains(FirstHandle));
		TestFalse(TEXT("The router does not register the bindings left after the widget was destructed"), ActiveBindings.Contains(SecondHandle));
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
