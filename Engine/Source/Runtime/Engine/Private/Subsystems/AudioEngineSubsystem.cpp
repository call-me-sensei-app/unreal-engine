// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Subsystems/AudioEngineSubsystem.h"
#include "AudioDeviceManager.h"
#include "AudioMixerDevice.h"
#include "Subsystems/Subsystem.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(AudioEngineSubsystem)

UAudioEngineSubsystem::UAudioEngineSubsystem()
	: UDynamicSubsystem()
{
}

Audio::FDeviceId UAudioEngineSubsystem::GetAudioDeviceId() const
{
	const UAudioSubsystemCollectionRoot* SubsystemRoot = Cast<UAudioSubsystemCollectionRoot>(GetOuter());
	check(SubsystemRoot);

	return SubsystemRoot->GetAudioDeviceID();
}

FAudioDeviceHandle UAudioEngineSubsystem::GetAudioDeviceHandle() const
{
	Audio::FDeviceId DeviceId = GetAudioDeviceId();

	if (FAudioDeviceManager* AudioDeviceManager = FAudioDeviceManager::Get())
	{
		return AudioDeviceManager->GetAudioDevice(DeviceId);
	}

	return FAudioDeviceHandle();
}

Audio::FMixerSourceManager* UAudioEngineSubsystem::GetMutableSourceManager()
{
#if defined(UE_COMPILE_AUDIO_MIXER) && !UE_COMPILE_AUDIO_MIXER
	return nullptr;
#else
	Audio::FMixerDevice* MixerDevice = GetMutableMixerDevice();
	if (MixerDevice)
	{
		return MixerDevice->GetSourceManager();
	}
	return nullptr;
#endif
}

const Audio::FMixerSourceManager* UAudioEngineSubsystem::GetSourceManager() const
{
#if defined(UE_COMPILE_AUDIO_MIXER) && !UE_COMPILE_AUDIO_MIXER
	return nullptr;
#else
	const Audio::FMixerDevice* MixerDevice = GetMixerDevice();
	if (MixerDevice)
	{
		return MixerDevice->GetSourceManager();
	}
	return nullptr;
#endif
}

Audio::FMixerDevice* UAudioEngineSubsystem::GetMutableMixerDevice()
{
	Audio::FMixerDevice* MixerDevice = static_cast<Audio::FMixerDevice*>(GetAudioDeviceHandle().GetAudioDevice());
	return MixerDevice;
}

const Audio::FMixerDevice* UAudioEngineSubsystem::GetMixerDevice() const
{
	const Audio::FMixerDevice* MixerDevice = static_cast<Audio::FMixerDevice*>(GetAudioDeviceHandle().GetAudioDevice());
	return MixerDevice;
}

