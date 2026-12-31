// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AudioMixerXAudio2.h"
#include "AudioMixerPlatformXAudio2.h"
#include "AudioMixer.h"
#include "Modules/ModuleManager.h"

#if PLATFORM_WINDOWS
namespace Audio
{
	// AudioMixerPlatformWindows.cpp
	void ReleaseXAudio2NotificationClient();
}
#endif

void FAudioMixerModuleXAudio2::StartupModule() 
{
	IAudioDeviceModule::StartupModule();

#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
	FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixer"));
	FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixerCore"));
#endif
}

void FAudioMixerModuleXAudio2::ShutdownModule()
{
#if PLATFORM_WINDOWS && (!defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER)
	// The shared device-notification client goes with the module at exit, while COM and MMDevAPI are loaded
	// Only at engine exit: a module unloaded or abandoned while the engine runs (hot reload) leaves its mixers' client alone
	if (IsEngineExitRequested())
	{
		Audio::ReleaseXAudio2NotificationClient();
	}
#endif

	IAudioDeviceModule::ShutdownModule();
}

bool FAudioMixerModuleXAudio2::IsAudioMixerModule() const
{
	return true;
}

Audio::IAudioMixerPlatformInterface* FAudioMixerModuleXAudio2::CreateAudioMixerPlatformInterface() 
{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
	return new Audio::FMixerPlatformXAudio2();
#else
	return nullptr;
#endif
}

#if PLATFORM_WINDOWS
IMPLEMENT_MODULE(FAudioMixerModuleXAudio2, AudioMixerXAudio2);
#endif //PLATFORM_WINDOWS
