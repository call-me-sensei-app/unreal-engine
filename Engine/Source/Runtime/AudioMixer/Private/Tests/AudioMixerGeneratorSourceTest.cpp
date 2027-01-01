// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AudioDeviceHandle.h"
#include "AudioMixerDevice.h"
#include "Engine/Engine.h"
#include "HAL/PlatformTime.h"
#include "IAudioMixerGeneratorSource.h"
#include "Sound/SoundGenerator.h"

#include <atomic>

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS

namespace Audio::GeneratorSourceTest
{
	/** Mono silence, finished after a number of samples (never when it is negative). */
	class FTestGenerator final : public ISoundGenerator
	{
	public:
		explicit FTestGenerator(int64 InSamplesUntilFinished)
			: SamplesUntilFinished(InSamplesUntilFinished)
		{
		}

		virtual int32 OnGenerateAudio(float* OutAudio, int32 NumSamples) override
		{
			FMemory::Memzero(OutAudio, NumSamples * sizeof(float));
			SamplesGenerated.fetch_add(NumSamples, std::memory_order_relaxed);
			return NumSamples;
		}

		virtual bool IsFinished() const override
		{
			return SamplesUntilFinished >= 0 && SamplesGenerated.load(std::memory_order_relaxed) >= SamplesUntilFinished;
		}

		virtual int32 GetNumChannels() const override
		{
			return 1;
		}

		std::atomic<int64> SamplesGenerated{0};

	private:
		const int64 SamplesUntilFinished;
	};
}

// A generator source that finished on its own is freed and another one is created in the same frame, before the audio
// rendering thread has run the release: the new source must not be released with the old one's slot, and keeps playing.
// The engine ticks between the steps, as generator sources need.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAudioMixerGeneratorSourceSlotReuseTest,
	"System.Engine.Audio.AudioMixer.GeneratorSourceSlotReuse",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FAudioMixerGeneratorSourceSlotReuseTest::RunTest(const FString& Parameters)
{
	using namespace Audio::GeneratorSourceTest;

	FAudioDeviceHandle Device = GEngine ? GEngine->GetMainAudioDevice() : FAudioDeviceHandle();
	Audio::FMixerDevice* Mixer = Device.IsValid() ? static_cast<Audio::FMixerDevice*>(Device.GetAudioDevice()) : nullptr;
	if (!Mixer)
	{
		AddInfo(TEXT("Skipped: no audio mixer device (-nosound)."));
		return true;
	}

	struct FState
	{
		FAudioDeviceHandle Device;
		TSharedPtr<FTestGenerator, ESPMode::ThreadSafe> FirstGenerator;
		TSharedPtr<FTestGenerator, ESPMode::ThreadSafe> SecondGenerator;
		TUniquePtr<Audio::IAudioMixerGeneratorSource> First;
		TUniquePtr<Audio::IAudioMixerGeneratorSource> Second;
		double Deadline = 0.0;
	};
	const TSharedRef<FState> State = MakeShared<FState>();
	State->FirstGenerator = MakeShared<FTestGenerator, ESPMode::ThreadSafe>(256);
	State->First = Mixer->CreateGeneratorSource(State->FirstGenerator.ToSharedRef());
	// An allocated source is busy until it has played; without a free slot (au.NumGeneratorSources) it reports done.
	if (!State->First.IsValid() || State->First->IsDone())
	{
		AddInfo(TEXT("Skipped: the audio device has no free generator source (au.NumGeneratorSources)."));
		return true;
	}
	State->Device = MoveTemp(Device);
	State->First->Play();
	State->Deadline = FPlatformTime::Seconds() + 5.0;

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]()
	{
		if (!State->First->IsDone() && FPlatformTime::Seconds() < State->Deadline)
		{
			return false;
		}
		if (!TestTrue(TEXT("The first source plays to its end"), State->First->IsDone() && State->FirstGenerator->SamplesGenerated.load() >= 256))
		{
			State->First.Reset();
			return true;
		}
		// Its release is queued for the audio rendering thread; the next source is allocated before it runs.
		State->First.Reset();
		State->SecondGenerator = MakeShared<FTestGenerator, ESPMode::ThreadSafe>(-1);
		State->Second = static_cast<Audio::FMixerDevice*>(State->Device.GetAudioDevice())->CreateGeneratorSource(State->SecondGenerator.ToSharedRef());
		if (TestTrue(TEXT("The second source is allocated"), State->Second.IsValid() && !State->Second->IsDone()))
		{
			State->Second->Play();
		}
		State->Deadline = FPlatformTime::Seconds() + 5.0;
		return true;
	}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]()
	{
		if (!State->Second.IsValid())
		{
			return true;
		}
		if (State->SecondGenerator->SamplesGenerated.load() <= 4096 && FPlatformTime::Seconds() < State->Deadline)
		{
			return false;
		}
		TestTrue(TEXT("The second source renders"), State->SecondGenerator->SamplesGenerated.load() > 4096);
		TestFalse(TEXT("The second source still plays after the first one's release ran"), State->Second->IsDone());
		State->Second->Stop();
		State->Second.Reset();
		return true;
	}));
	return true;
}

PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS

#endif // WITH_DEV_AUTOMATION_TESTS
