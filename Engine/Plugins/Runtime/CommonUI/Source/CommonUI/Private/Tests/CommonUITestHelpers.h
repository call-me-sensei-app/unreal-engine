// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CommonButtonBase.h"
#include "Groups/CommonButtonGroupBase.h"
#include "Layout/Children.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Slate/SCommonAnimatedSwitcher.h"
#include "Templates/SharedPointer.h"
#include "UObject/Package.h"
#include "Widgets/SWidget.h"

namespace UE::CommonUI::Test
{
	inline constexpr EAutomationTestFlags DefaultTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	/** Returns the SCommonAnimatedSwitcher that a switcher-based CommonUI widget places first in its Slate root, or null if there is none. */
	inline TSharedPtr<SCommonAnimatedSwitcher> FindRootAnimatedSwitcher(const TSharedRef<SWidget>& SlateRoot)
	{
		FChildren* RootChildren = SlateRoot->GetChildren();
		if (!RootChildren || RootChildren->Num() == 0)
		{
			return nullptr;
		}

		const TSharedRef<SWidget> FirstChild = RootChildren->GetChildAt(0);
		if (FirstChild->GetType() != FName(TEXT("SCommonAnimatedSwitcher")))
		{
			return nullptr;
		}
		return StaticCastSharedRef<SCommonAnimatedSwitcher>(FirstChild);
	}

	/** Creates a UCommonButtonBase, which is abstract, for tests that only need its group, hover and selection state. */
	inline UCommonButtonBase* NewTestButton(bool bSelectable)
	{
		UClass* ButtonClass = UCommonButtonBase::StaticClass();
		const EClassFlags ButtonClassFlags = ButtonClass->ClassFlags;
		ButtonClass->ClassFlags &= ~CLASS_Abstract;
		ON_SCOPE_EXIT { ButtonClass->ClassFlags = ButtonClassFlags; };

		UCommonButtonBase* Button = NewObject<UCommonButtonBase>(GetTransientPackage(), ButtonClass);
		if (bSelectable)
		{
			Button->SetIsSelectable(true);
		}
		return Button;
	}

	/** Runs the group's hover handler for Button, as a hover of the button does. Returns false if the group has no such handler. */
	inline bool HoverButton(UCommonButtonGroupBase& Group, UCommonButtonBase* Button)
	{
		// The handler is a protected UFUNCTION bound to the button's protected OnButtonBaseHovered.
		UFunction* HoveredHandler = Group.FindFunction(TEXT("OnButtonBaseHovered"));
		if (!HoveredHandler)
		{
			return false;
		}
		UCommonButtonBase* Params = Button;
		Group.ProcessEvent(HoveredHandler, &Params);
		return true;
	}
}
