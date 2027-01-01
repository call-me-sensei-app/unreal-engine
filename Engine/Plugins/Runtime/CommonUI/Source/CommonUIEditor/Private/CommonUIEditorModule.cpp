// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CommonUIEditorModule.h"
#include "CommonVideoPlayerCustomization.h"

#include "GameplayTagsEditorModule.h"
#include "PropertyEditorModule.h"
#include "UITag.h"

IMPLEMENT_MODULE(FCommonUIEditorModule, CommonUIEditor);

void FCommonUIEditorModule::StartupModule() 
{
	FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
	PropertyModule.RegisterCustomClassLayout(
		TEXT("CommonVideoPlayer"),
		FOnGetDetailCustomizationInstance::CreateStatic(&FCommonVideoPlayerCustomization::MakeInstance));
	
	PropertyModule.RegisterCustomPropertyTypeLayout(FUITag::StaticStruct()->GetFName(), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FGameplayTagCustomizationPublic::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout(FUIActionTag::StaticStruct()->GetFName(), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FGameplayTagCustomizationPublic::MakeInstance));
}

void FCommonUIEditorModule::ShutdownModule()
{
	if (!UObjectInitialized())
	{
		return;
	}

	// Unregister the details customization
	if (FModuleManager::Get().IsModuleLoaded("PropertyEditor"))
	{
		FPropertyEditorModule& PropertyModule = FModuleManager::GetModuleChecked<FPropertyEditorModule>("PropertyEditor");
		PropertyModule.UnregisterCustomClassLayout(TEXT("CommonVideoPlayer"));
		PropertyModule.UnregisterCustomPropertyTypeLayout(TEXT("UITag"));
		PropertyModule.UnregisterCustomPropertyTypeLayout(TEXT("UIActionTag"));
	}
}
