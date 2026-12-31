// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AudioMixerModule.h"
#include "Modules/ModuleManager.h"

class FAudioMixerModule : public IModuleInterface
{
public:

	virtual void StartupModule() override
	{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixerCore"));
		FModuleManager::Get().LoadModuleChecked(TEXT("SignalProcessing"));
#endif
	}
};

IMPLEMENT_MODULE(FAudioMixerModule, AudioMixer);
