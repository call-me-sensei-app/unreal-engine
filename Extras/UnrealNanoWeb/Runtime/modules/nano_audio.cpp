// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Optional Side-Module: Spatial Audio Synth/Mixer (nano_audio.wasm).
// Compiled as a standalone zero-import Wasm32 module (~1.5 KB Brotli).
// When the host mobile app owns audio (or game is muted), 0 bytes are shipped.

#include <stdint.h>

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int AUDIO_BLOCK = 256;
	static float GPcmStereo[AUDIO_BLOCK * 2];
	static float GPhase = 0.0f;
	static float GEnv = 0.0f;
	static float GFreq = 440.0f;
	static float GPan = 0.0f;

	static inline bool IsFinite(float x) { return (x == x) && ((x - x) == 0.0f); }

	static inline float FastSin(float x)
	{
		if (!IsFinite(x)) return 0.0f;
		const float pi = 3.14159265f;
		const float twoPi = 6.28318530f;
		x -= twoPi * __builtin_floorf((x + pi) * (1.0f / twoPi));
		const float y = (4.0f / pi) * x - (4.0f / (pi * pi)) * x * (x < 0.0f ? -x : x);
		return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
	}
}

extern "C"
{
	NANO_EXPORT void audio_trigger(float freqHz, float pan, float gain)
	{
		if (!IsFinite(freqHz)) freqHz = 440.0f;
		if (!IsFinite(pan)) pan = 0.0f;
		if (!IsFinite(gain)) gain = 0.0f;
		GFreq = freqHz < 20.0f ? 20.0f : (freqHz > 20000.0f ? 20000.0f : freqHz);
		GPan = pan < -1.0f ? -1.0f : (pan > 1.0f ? 1.0f : pan);
		GEnv = gain < 0.0f ? 0.0f : (gain > 1.0f ? 1.0f : gain);
	}

	NANO_EXPORT const float* audio_render_block(float sampleRate)
	{
		const float sr = (IsFinite(sampleRate) && sampleRate >= 8000.0f && sampleRate <= 192000.0f) ? sampleRate : 44100.0f;
		const float step = 6.2831853f * GFreq / sr;
		const float gainL = 0.5f * (1.0f - GPan);
		const float gainR = 0.5f * (1.0f + GPan);
		for (int i = 0; i < AUDIO_BLOCK; ++i)
		{
			const float s = FastSin(GPhase) * GEnv * 0.35f;
			GPcmStereo[i * 2 + 0] = s * gainL;
			GPcmStereo[i * 2 + 1] = s * gainR;
			GPhase += step;
			if (GPhase >= 6.2831853f) GPhase -= 6.2831853f * __builtin_floorf(GPhase * (1.0f / 6.2831853f));
			GEnv *= 0.9965f;
		}
		return GPcmStereo;
	}

	NANO_EXPORT int audio_block_frames() { return AUDIO_BLOCK; }
}
