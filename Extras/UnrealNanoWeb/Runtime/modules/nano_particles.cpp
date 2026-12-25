// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Optional Side-Module: Niagara-Lite GPU Particle Emitter (nano_particles.wasm).
// Compiled as a standalone zero-import Wasm32 module (~2.5 KB Brotli).
// When a game does not select "particles" in its manifest, 0 bytes of this module are shipped.

#include "../include/nano_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_PARTICLES = 512;

	struct Particle
	{
		float px, py, pz;
		float vx, vy, vz;
		float age, maxAge;
		float startSize, endSize;
		float r0, g0, b0;
		float r1, g1, b1;
		float gravityScale;
		uint32_t alive;
	};

	static Particle GParticles[MAX_PARTICLES];
	static NanoParticleVert GVertOut[MAX_PARTICLES];
	static uint32_t GRng = 0xCAFEBABEu;
	static float GAmbientAccum = 0.0f;
	static int GAliveCount = 0;
	static float GTime = 0.0f;

	static inline uint32_t NextRand()
	{
		uint32_t x = GRng;
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		GRng = x;
		return x;
	}

	static inline float RandF(float lo, float hi)
	{
		return lo + (hi - lo) * ((float)(NextRand() & 0xFFFFu) * (1.0f / 65535.0f));
	}

	static inline float FastSin(float x)
	{
		if (!(x == x && (x - x) == 0.0f)) return 0.0f;
		// O(1) range-reduction to [-pi, pi] via single Wasm f32.floor opcode (zero infinite loop!)
		const float pi = 3.14159265f;
		const float twoPi = 6.28318530f;
		x -= twoPi * __builtin_floorf((x + pi) * (1.0f / twoPi));
		const float b = 4.0f / pi;
		const float c = -4.0f / (pi * pi);
		const float y = b * x + c * x * (x < 0.0f ? -x : x);
		return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
	}

	static inline float FastCos(float x)
	{
		return FastSin(x + 1.57079632f);
	}

	static void SpawnOne(float px, float py, float pz, float vx, float vy, float vz,
		float maxAge, float s0, float s1,
		float r0, float g0, float b0, float r1, float g1, float b1, float gravScale)
	{
		for (int i = 0; i < MAX_PARTICLES; ++i)
		{
			if (!GParticles[i].alive)
			{
				Particle& p = GParticles[i];
				p.px = px; p.py = py; p.pz = pz;
				p.vx = vx; p.vy = vy; p.vz = vz;
				p.age = 0.0f; p.maxAge = maxAge;
				p.startSize = s0; p.endSize = s1;
				p.r0 = r0; p.g0 = g0; p.b0 = b0;
				p.r1 = r1; p.g1 = g1; p.b1 = b1;
				p.gravityScale = gravScale;
				p.alive = 1;
				return;
			}
		}
	}
}

extern "C"
{
	NANO_EXPORT void vfx_init()
	{
		for (int i = 0; i < MAX_PARTICLES; ++i)
		{
			GParticles[i].alive = 0;
		}
		GAliveCount = 0;
		GAmbientAccum = 0.0f;
		GTime = 0.0f;
		GRng = 0x51A7BEEFu;
	}

	NANO_EXPORT void vfx_spawn_burst(float cx, float cy, float cz, int count)
	{
		if (count <= 0) return;
		if (count > MAX_PARTICLES) count = MAX_PARTICLES;
		for (int i = 0; i < count; ++i)
		{
			const float ang = RandF(0.0f, 6.2831853f);
			const float spd = RandF(110.0f, 360.0f);
			const float vz = RandF(120.0f, 420.0f);
			const bool cyan = (NextRand() & 1u) != 0u;
			SpawnOne(
				cx + RandF(-20.0f, 20.0f),
				cy + RandF(-20.0f, 20.0f),
				cz + RandF(-10.0f, 30.0f),
				FastCos(ang) * spd,
				FastSin(ang) * spd,
				vz,
				RandF(0.65f, 1.45f),
				RandF(18.0f, 30.0f),
				RandF(2.0f, 6.0f),
				cyan ? 0.35f : 1.00f, cyan ? 0.92f : 0.85f, cyan ? 1.00f : 0.35f,
				cyan ? 0.15f : 1.00f, cyan ? 0.40f : 0.25f, cyan ? 0.95f : 0.10f,
				0.42f);
		}
	}

	NANO_EXPORT int vfx_step(float dt)
	{
		if (!(dt == dt && (dt - dt) == 0.0f) || dt <= 0.0f) return GAliveCount;
		if (dt > 0.05f) dt = 0.05f;
		GTime += dt;
		if (GTime > 6283.1853f) GTime -= 6283.1853f;

		// Continuous ambient golden/cyan aura rising around Hero dais (Niagara ribbon/aura feel)
		GAmbientAccum += dt * 42.0f;
		while (GAmbientAccum >= 1.0f)
		{
			GAmbientAccum -= 1.0f;
			const float ringAngle = GTime * 2.4f + RandF(0.0f, 6.2831853f);
			const float rad = RandF(65.0f, 165.0f);
			const bool gold = (NextRand() % 3u) != 0u;
			SpawnOne(
				FastCos(ringAngle) * rad,
				FastSin(ringAngle) * rad,
				26.0f + RandF(0.0f, 25.0f),
				-FastSin(ringAngle) * 45.0f + RandF(-12.0f, 12.0f),
				FastCos(ringAngle) * 45.0f + RandF(-12.0f, 12.0f),
				RandF(55.0f, 125.0f),
				RandF(1.2f, 2.4f),
				RandF(9.0f, 16.0f),
				2.0f,
				gold ? 1.00f : 0.35f, gold ? 0.86f : 0.90f, gold ? 0.42f : 1.00f,
				gold ? 1.00f : 0.20f, gold ? 0.45f : 0.55f, gold ? 0.15f : 1.00f,
				-0.04f);
		}

		int outCount = 0;
		for (int i = 0; i < MAX_PARTICLES; ++i)
		{
			Particle& p = GParticles[i];
			if (!p.alive) continue;
			p.age += dt;
			if (p.age >= p.maxAge)
			{
				p.alive = 0;
				continue;
			}
			p.vz -= 980.0f * p.gravityScale * dt;
			const float drag = 1.0f - 0.85f * dt;
			p.vx *= drag;
			p.vy *= drag;
			p.px += p.vx * dt;
			p.py += p.vy * dt;
			p.pz += p.vz * dt;
			if (p.pz < 12.0f)
			{
				p.pz = 12.0f;
				p.vz = -p.vz * 0.35f;
			}

			const float t = p.age / p.maxAge;
			const float fadeIn = t < 0.15f ? (t / 0.15f) : 1.0f;
			const float fadeOut = 1.0f - t;
			NanoParticleVert& o = GVertOut[outCount++];
			o.px = p.px;
			o.py = p.py;
			o.pz = p.pz;
			o.size = p.startSize + (p.endSize - p.startSize) * t;
			o.r = p.r0 + (p.r1 - p.r0) * t;
			o.g = p.g0 + (p.g1 - p.g0) * t;
			o.b = p.b0 + (p.b1 - p.b0) * t;
			o.a = fadeIn * fadeOut * 0.92f;
		}
		GAliveCount = outCount;
		return outCount;
	}

	NANO_EXPORT const NanoParticleVert* vfx_get_buffer()
	{
		return GVertOut;
	}

	NANO_EXPORT int vfx_get_count()
	{
		return GAliveCount;
	}
}
