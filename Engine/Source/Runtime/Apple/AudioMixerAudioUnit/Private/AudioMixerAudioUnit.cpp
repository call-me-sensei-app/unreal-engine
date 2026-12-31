// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/**
	Concrete implementation of FAudioDevice for Apple's CoreAudio

*/

#include "AudioMixer.h"
#include "AudioMixerPlatformAudioUnit.h"
#include "Modules/ModuleManager.h"

class FAudioMixerModuleAudioUnit : public IAudioDeviceModule
{
public:

	virtual void StartupModule() override
	{
		IAudioDeviceModule::StartupModule();

#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixerCore"));
#endif
	}

	virtual bool IsAudioMixerModule() const override { return true; }

    virtual Audio::IAudioMixerPlatformInterface* CreateAudioMixerPlatformInterface() override
    {
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
        return new Audio::FMixerPlatformAudioUnit();
#else
        return nullptr;
#endif
    }
};

IMPLEMENT_MODULE(FAudioMixerModuleAudioUnit, AudioMixerAudioUnit);
