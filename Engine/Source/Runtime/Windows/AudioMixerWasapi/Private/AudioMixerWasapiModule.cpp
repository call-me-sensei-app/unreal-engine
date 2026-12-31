// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AudioMixerWasapiModule.h"
#include "AudioMixerWasapi.h"
#include "AudioMixerWasapiLog.h"
#include "Features/IModularFeatures.h"
#include "Misc/ConfigCacheIni.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogAudioMixerWasapi);

namespace Audio
{
	// AudioMixerWasapiDeviceListener.cpp
	void ReleaseWasapiNotificationClient();
}

void FAudioMixerModuleWasapi::StartupModule()
{
	IAudioDeviceModule::StartupModule();

#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
	FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixer"));
	FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixerCore"));
	FModuleManager::Get().LoadModuleChecked(TEXT("WindowsMMDeviceEnumeration"));
#endif
}

void FAudioMixerModuleWasapi::ShutdownModule()
{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
	// The shared device-notification client goes with the module at exit, while COM and MMDevAPI are loaded
	// Only at engine exit: a module unloaded or abandoned while the engine runs (hot reload) leaves its mixers' client alone
	if (IsEngineExitRequested())
	{
		Audio::ReleaseWasapiNotificationClient();
	}
#endif

	IAudioDeviceModule::ShutdownModule();
}

bool FAudioMixerModuleWasapi::IsAudioMixerModule() const
{
	return true;
}

Audio::IAudioMixerPlatformInterface* FAudioMixerModuleWasapi::CreateAudioMixerPlatformInterface()
{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
	return new Audio::FAudioMixerWasapi();
#else
	return nullptr;
#endif
}

#if PLATFORM_WINDOWS
IMPLEMENT_MODULE(FAudioMixerModuleWasapi, AudioMixerWasapi);
#endif //PLATFORM_WINDOWS
