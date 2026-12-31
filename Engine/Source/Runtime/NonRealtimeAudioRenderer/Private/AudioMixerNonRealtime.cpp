// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AudioMixer.h"
#include "AudioMixerDevice.h"
#include "AudioMixerPlatformNonRealtime.h"
#include "Modules/ModuleManager.h"

class FAudioMixerModuleNonRealtime : public IAudioDeviceModule
{
public:
	virtual bool IsAudioMixerModule() const override { return true; }

	virtual FAudioDevice* CreateAudioDevice() override
	{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		return new Audio::FMixerDevice(new Audio::FMixerPlatformNonRealtime());
#else
		return nullptr;
#endif
	}
};

IMPLEMENT_MODULE(FAudioMixerModuleNonRealtime, NonRealtimeAudioRenderer);
