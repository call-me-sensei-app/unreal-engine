// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "AudioMixer.h"
#include "AudioMixerDevice.h"
#include "AudioMixerPlatformAudioLink.h"

class FAudioMixerPlatformAudioLinkModule : public IAudioDeviceModule
{
public:
	virtual bool IsAudioMixerModule() const override { return true; }

	virtual void StartupModule() override
	{
		IAudioDeviceModule::StartupModule();

#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixerCore"));
#endif
	}

	virtual FAudioDevice* CreateAudioDevice() override
	{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		return new Audio::FMixerDevice(CreateAudioMixerPlatformInterface());
#else
		return nullptr;
#endif
	}

	virtual Audio::IAudioMixerPlatformInterface* CreateAudioMixerPlatformInterface() override
	{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		return new Audio::FAudioMixerPlatformAudioLink();
#else
		return nullptr;
#endif
	}
};

IMPLEMENT_MODULE(FAudioMixerPlatformAudioLinkModule, AudioMixerPlatformAudioLink);
