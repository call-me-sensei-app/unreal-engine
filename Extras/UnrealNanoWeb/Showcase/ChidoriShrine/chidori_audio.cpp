// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Chidori Shrine Optional Side-Module: Procedural Japanese Koto + Katana Lightning + Crystal Synth.
// Standalone zero-import Wasm32 (~1.5 KB raw / ~0.8 KB Brotli). 0 MP3/WAV files! 0 bytes when omitted.

#include <stdint.h>

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int SAMPLES = 16384; // ~0.37s @ 44.1 kHz
	static float GPcm[SAMPLES];
	static uint32_t GRng = 0x71717171u;

	static inline uint32_t NextRand()
	{
		uint32_t x = GRng;
		x ^= x << 13; x ^= x >> 17; x ^= x << 5;
		GRng = x;
		return x;
	}

	static inline float FastSin(float x)
	{
		const float pi = 3.14159265f, twoPi = 6.28318530f;
		while (x > pi) x -= twoPi;
		while (x < -pi) x += twoPi;
		const float y = (4.0f / pi) * x - (4.0f / (pi * pi)) * x * (x < 0.0f ? -x : x);
		return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
	}
}

extern "C"
{
	// kind: 0 = Katana Lightning Slash, 1 = Pentatonic Koto/Crystal Chime, 2 = Dash Whoosh
	NANO_EXPORT const float* caudio_synth(int kind, int comboStep, float sampleRate)
	{
		const float sr = sampleRate > 8000.0f ? sampleRate : 44100.0f;
		// Japanese Yo pentatonic scale (D4, E4, G4, A4, B4, D5, E5)
		static const float Scale[7] = { 293.66f, 329.63f, 392.00f, 440.00f, 493.88f, 587.33f, 659.25f };
		const float baseF = Scale[(comboStep >= 0 ? comboStep : 0) % 7];

		float lp = 0.0f;
		float phase = 0.0f;
		float phase2 = 0.0f;
		for (int i = 0; i < SAMPLES; ++i)
		{
			const float t = (float)i / sr;
			const float noise = ((float)(NextRand() & 0xFFFFu) * (2.0f / 65535.0f)) - 1.0f;
			float s = 0.0f;
			if (kind == 0) // Lightning Katana Slash + resonant harmonic chime
			{
				const float freq = baseF * 2.0f * (1.35f - 0.65f * (t / 0.37f));
				phase += 6.2831853f * freq / sr;
				phase2 += 6.2831853f * (baseF * 3.0f) / sr;
				lp += (noise - lp) * (0.28f - 0.20f * (t / 0.37f));
				const float env = (t < 0.012f ? (t / 0.012f) : 1.0f) * (1.0f - t / 0.37f);
				const float env2 = env * env;
				s = (lp * 0.65f + FastSin(phase + FastSin(phase2) * 1.4f) * 0.42f) * env2 * 0.55f;
			}
			else if (kind == 1) // Crystalline Koto Pluck
			{
				phase += 6.2831853f * baseF / sr;
				phase2 += 6.2831853f * (baseF * 2.01f) / sr;
				const float env = (1.0f - t / 0.37f);
				const float decay = env * env * env;
				s = (FastSin(phase) * 0.62f + FastSin(phase2) * 0.38f + FastSin(phase * 3.0f) * 0.16f * decay) * decay * 0.45f;
			}
			else // Lightning Wind Dash Whoosh
			{
				lp += (noise - lp) * (0.14f + 0.22f * (1.0f - t / 0.37f));
				const float env = FastSin(3.14159265f * (t / 0.37f));
				s = lp * env * 0.45f;
			}
			GPcm[i] = s;
		}
		return GPcm;
	}

	NANO_EXPORT int caudio_num_samples() { return SAMPLES; }
}
