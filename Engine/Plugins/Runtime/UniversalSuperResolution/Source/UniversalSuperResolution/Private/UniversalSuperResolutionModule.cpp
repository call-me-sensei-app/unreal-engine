// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UniversalSuperResolutionUpscaler.h"

#include "Interfaces/IPluginManager.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ShaderCore.h"

class FUniversalSuperResolutionModule final : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		if (TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UniversalSuperResolution")))
		{
			const FString PluginShaderDir = FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders"));
			AddShaderSourceDirectoryMapping(TEXT("/Plugin/UniversalSuperResolution"), PluginShaderDir);
		}

		PostEngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FUniversalSuperResolutionModule::OnPostEngineInit);
	}

	virtual void ShutdownModule() override
	{
		if (PostEngineInitHandle.IsValid())
		{
			FCoreDelegates::GetOnPostEngineInit().Remove(PostEngineInitHandle);
			PostEngineInitHandle.Reset();
		}

		SceneViewExtension.Reset();
	}

private:
	void OnPostEngineInit()
	{
		SceneViewExtension = FSceneViewExtensions::NewExtension<UniversalSuperResolution::FUSRSceneViewExtension>();
	}

	FDelegateHandle PostEngineInitHandle;
	TSharedPtr<UniversalSuperResolution::FUSRSceneViewExtension, ESPMode::ThreadSafe> SceneViewExtension;
};

IMPLEMENT_MODULE(FUniversalSuperResolutionModule, UniversalSuperResolution)
