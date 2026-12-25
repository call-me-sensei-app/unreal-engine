// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Chidori Shrine Optional Side-Module: Niagara-Lite Sakura Petals + Lightning Sparks + Spirit Motes.
// Standalone zero-import Wasm32 (~2.4 KB raw / ~1.2 KB Brotli). 0 bytes when omitted.

#include "chidori_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_VFX = 640;

	enum VfxKind : uint8_t
	{
		VFX_PETAL = 0,
		VFX_SPARK = 1,
		VFX_MOTE  = 2,
	};

	struct VfxItem
	{
		float px, py, pz;
		float vx, vy, vz;
		float age, maxAge;
		float s0, s1;
		float r, g, b;
		uint8_t kind;
		uint8_t alive;
	};

	static VfxItem GItems[MAX_VFX];
	static ChidoriParticle GOut[MAX_VFX];
	static uint32_t GRng = 0x5A1C0707u;
	static float GTime = 0.0f;
	static float GPetalAcc = 0.0f;
	static float GMoteAcc = 0.0f;
	static int GCount = 0;

	static inline uint32_t NextRand()
	{
		uint32_t x = GRng;
		x ^= x << 13; x ^= x >> 17; x ^= x << 5;
		GRng = x;
		return x;
	}

	static inline float RandF(float lo, float hi)
	{
		return lo + (hi - lo) * ((float)(NextRand() & 0xFFFFu) * (1.0f / 65535.0f));
	}

	static inline float FastSin(float x)
	{
		const float pi = 3.14159265f, twoPi = 6.28318530f;
		while (x > pi) x -= twoPi;
		while (x < -pi) x += twoPi;
		const float y = (4.0f / pi) * x - (4.0f / (pi * pi)) * x * (x < 0.0f ? -x : x);
		return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
	}

	static inline float FastCos(float x) { return FastSin(x + 1.57079632f); }

	static void Spawn(uint8_t kind, float px, float py, float pz, float vx, float vy, float vz,
		float maxAge, float s0, float s1, float r, float g, float b)
	{
		for (int i = 0; i < MAX_VFX; ++i)
		{
			if (!GItems[i].alive)
			{
				VfxItem& p = GItems[i];
				p.alive = 1; p.kind = kind;
				p.px = px; p.py = py; p.pz = pz;
				p.vx = vx; p.vy = vy; p.vz = vz;
				p.age = 0.0f; p.maxAge = maxAge;
				p.s0 = s0; p.s1 = s1;
				p.r = r; p.g = g; p.b = b;
				return;
			}
		}
	}
}

extern "C"
{
	NANO_EXPORT void cvfx_init()
	{
		for (int i = 0; i < MAX_VFX; ++i) GItems[i].alive = 0;
		GTime = 0.0f; GPetalAcc = 0.0f; GMoteAcc = 0.0f; GCount = 0;
		// Pre-seed drifting sakura petals across the courtyard for instant frame-1 beauty!
		for (int i = 0; i < 90; ++i)
		{
			Spawn(VFX_PETAL,
				RandF(-620.0f, 620.0f), RandF(-620.0f, 620.0f), RandF(60.0f, 440.0f),
				RandF(35.0f, 80.0f), RandF(-25.0f, 30.0f), RandF(-38.0f, -18.0f),
				RandF(4.0f, 8.0f), RandF(10.0f, 16.0f), RandF(8.0f, 13.0f),
				1.00f, RandF(0.68f, 0.84f), RandF(0.80f, 0.92f));
		}
	}

	NANO_EXPORT void cvfx_slash_burst(float cx, float cy, float cz, float dirX, float dirY, int count)
	{
		for (int i = 0; i < count; ++i)
		{
			const float ang = RandF(0.0f, 6.2831853f);
			const float spd = RandF(160.0f, 520.0f);
			const bool electric = (NextRand() % 3u) != 0u;
			Spawn(VFX_SPARK,
				cx + dirX * RandF(10.0f, 90.0f) + RandF(-25.0f, 25.0f),
				cy + dirY * RandF(10.0f, 90.0f) + RandF(-25.0f, 25.0f),
				cz + RandF(20.0f, 110.0f),
				FastCos(ang) * spd + dirX * 180.0f,
				FastSin(ang) * spd + dirY * 180.0f,
				RandF(60.0f, 340.0f),
				RandF(0.45f, 1.05f),
				RandF(14.0f, 26.0f), 2.0f,
				electric ? 0.30f : 1.00f,
				electric ? 0.90f : 0.78f,
				electric ? 1.00f : 0.35f);
		}
		// Gust of swirling sakura petals kicked up by the katana shockwave
		for (int i = 0; i < 24; ++i)
		{
			const float ang = RandF(0.0f, 6.2831853f);
			const float spd = RandF(120.0f, 300.0f);
			Spawn(VFX_PETAL,
				cx + FastCos(ang) * RandF(30.0f, 120.0f),
				cy + FastSin(ang) * RandF(30.0f, 120.0f),
				cz + RandF(15.0f, 80.0f),
				FastCos(ang) * spd, FastSin(ang) * spd, RandF(90.0f, 210.0f),
				RandF(2.5f, 4.8f), RandF(11.0f, 17.0f), RandF(9.0f, 14.0f),
				1.00f, 0.72f, 0.86f);
		}
	}

	NANO_EXPORT int cvfx_step(float dt, float nightBlend)
	{
		if (dt > 0.05f) dt = 0.05f;
		if (dt <= 0.0f) return GCount;
		GTime += dt;

		// Continuous gentle sakura snowfall from the two ancient shrine sakura trees
		GPetalAcc += dt * 26.0f;
		while (GPetalAcc >= 1.0f)
		{
			GPetalAcc -= 1.0f;
			const bool leftTree = (NextRand() & 1u) != 0u;
			const float tx = leftTree ? -360.0f : 340.0f;
			const float ty = leftTree ? 280.0f : -260.0f;
			Spawn(VFX_PETAL,
				tx + RandF(-170.0f, 170.0f), ty + RandF(-170.0f, 170.0f), RandF(260.0f, 410.0f),
				RandF(40.0f, 95.0f), RandF(-30.0f, 35.0f), RandF(-42.0f, -18.0f),
				RandF(5.0f, 8.5f), RandF(10.0f, 16.0f), RandF(9.0f, 14.0f),
				1.00f, RandF(0.68f, 0.84f), RandF(0.82f, 0.94f));
		}

		// Golden/cyan floating spirit fireflies (brighter at Sunset & Moonlit Shrine!)
		GMoteAcc += dt * (12.0f + 22.0f * nightBlend);
		while (GMoteAcc >= 1.0f)
		{
			GMoteAcc -= 1.0f;
			const float a = RandF(0.0f, 6.2831853f);
			const float r = RandF(90.0f, 620.0f);
			const bool cyan = (NextRand() % 3u) == 0u;
			Spawn(VFX_MOTE,
				FastCos(a) * r, FastSin(a) * r, RandF(24.0f, 150.0f),
				RandF(-18.0f, 18.0f), RandF(-18.0f, 18.0f), RandF(22.0f, 58.0f),
				RandF(2.2f, 4.2f), RandF(8.0f, 15.0f), 3.0f,
				cyan ? 0.38f : 1.00f, cyan ? 0.92f : 0.84f, cyan ? 1.00f : 0.35f);
		}

		int outN = 0;
		for (int i = 0; i < MAX_VFX; ++i)
		{
			VfxItem& p = GItems[i];
			if (!p.alive) continue;
			p.age += dt;
			if (p.age >= p.maxAge || p.pz < -120.0f) { p.alive = 0; continue; }

			if (p.kind == VFX_PETAL)
			{
				const float sway = FastSin(GTime * 2.8f + (float)i * 0.7f);
				p.px += (p.vx + sway * 35.0f) * dt;
				p.py += (p.vy + FastCos(GTime * 2.1f + (float)i) * 28.0f) * dt;
				p.vz += (-26.0f - p.vz) * 1.4f * dt; // Fluttering terminal fall speed
				p.pz += p.vz * dt;
			}
			else if (p.kind == VFX_SPARK)
			{
				p.vz -= 620.0f * dt;
				p.vx *= (1.0f - 1.8f * dt);
				p.vy *= (1.0f - 1.8f * dt);
				p.px += p.vx * dt; p.py += p.vy * dt; p.pz += p.vz * dt;
				if (p.pz < 12.0f) { p.pz = 12.0f; p.vz = -p.vz * 0.45f; }
			}
			else // VFX_MOTE
			{
				p.px += (p.vx + FastSin(GTime * 1.9f + (float)i) * 16.0f) * dt;
				p.py += (p.vy + FastCos(GTime * 1.5f + (float)i) * 16.0f) * dt;
				p.pz += p.vz * dt;
			}

			const float t = p.age / p.maxAge;
			const float fade = (t < 0.12f ? t / 0.12f : 1.0f) * (1.0f - t);
			ChidoriParticle& o = GOut[outN++];
			o.px = p.px; o.py = p.py; o.pz = p.pz;
			o.size = p.s0 + (p.s1 - p.s0) * t;
			o.r = p.r; o.g = p.g; o.b = p.b;
			// Negative alpha encodes soft sakura petal tint; positive encodes additive lightning/firefly glow
			o.a = (p.kind == VFX_PETAL) ? -(0.88f * fade) : (0.95f * fade);
		}
		GCount = outN;
		return outN;
	}

	NANO_EXPORT const ChidoriParticle* cvfx_get_buffer() { return GOut; }
	NANO_EXPORT int cvfx_get_count() { return GCount; }
}
