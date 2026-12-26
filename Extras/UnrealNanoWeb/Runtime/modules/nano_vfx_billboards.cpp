// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UnrealNanoWeb Optional Side-Module: Niagara-Lite Pooled Billboard VFX (nano_vfx_billboards.wasm).
// Compiled as a standalone zero-import -nostdlib Wasm32 (or native ARM64) module (~2.6 KB raw / ~1.4 KB Brotli).
// Supports additive glow particles (sparks, streaks, flames) AND alpha-blended paper particles (dust, confetti).

#include "../include/ue59_scene_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_PARTICLES = 384;

	// Particle kind flags
	enum VfxKind : uint32_t
	{
		VFX_SPARK    = 0, // Glow
		VFX_FLAME    = 1, // Glow
		VFX_STREAK   = 2, // Glow stretched vertically
		VFX_DUST     = 3, // Paper alpha-blended soft puff
		VFX_CONFETTI = 4, // Paper spinning shard
	};

	struct Particle
	{
		float px, py, pz;
		float vx, vy, vz;
		float life, maxLife;
		float size0, size1;
		float r0, g0, b0;
		float r1, g1, b1;
		float gravity, drag;
		float spin, angle;
		uint32_t kind;
		uint32_t alive;
	};

	static Particle GPool[MAX_PARTICLES];
	static UE59VfxBillboard GGlowOut[MAX_PARTICLES];
	static UE59VfxBillboard GPaperOut[MAX_PARTICLES];
	static int GGlowCount = 0;
	static int GPaperCount = 0;
	static uint32_t GRng = 0x5A17BEEFu;

	static inline uint32_t NextRand()
	{
		uint32_t x = GRng;
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		GRng = x;
		return x;
	}

	static inline float Rand01()
	{
		return (float)(NextRand() & 0xFFFFu) * (1.0f / 65535.0f);
	}

	static inline float FastSqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }

	// Fast rational approximation for exp(-x), x >= 0 (accurate < 0.3% for drag factors)
	static inline float FastExpNeg(float x)
	{
		if (x <= 0.0f) return 1.0f;
		if (x > 12.0f) return 0.0f;
		float t = 1.0f + x * (1.0f + x * (0.5f + x * (0.1666667f + x * 0.0416667f)));
		return 1.0f / t;
	}
}

extern "C"
{
	NANO_EXPORT void vfx_b_init()
	{
		for (int i = 0; i < MAX_PARTICLES; ++i) GPool[i].alive = 0;
		GGlowCount = 0;
		GPaperCount = 0;
		GRng = 0x5A17BEEFu;
	}

	NANO_EXPORT void vfx_b_clear()
	{
		for (int i = 0; i < MAX_PARTICLES; ++i) GPool[i].alive = 0;
		GGlowCount = 0;
		GPaperCount = 0;
	}

	NANO_EXPORT void vfx_b_emit(
		uint32_t kind, int count,
		float ox, float oy, float oz,
		float speed, float spread, float upBias,
		float r0, float g0, float b0,
		float r1, float g1, float b1,
		float size0, float size1,
		float life, float gravity, float drag)
	{
		if (count <= 0) return;
		for (int c = 0; c < count; ++c)
		{
			int slot = -1;
			for (int i = 0; i < MAX_PARTICLES; ++i)
			{
				if (!GPool[i].alive) { slot = i; break; }
			}
			if (slot < 0) return;

			float dx = (Rand01() - 0.5f) * 2.0f * spread;
			float dy = 1.0f + (Rand01() - 0.5f) * 2.0f * spread + upBias;
			float dz = (Rand01() - 0.5f) * 2.0f * spread;
			const float len = FastSqrt(dx * dx + dy * dy + dz * dz);
			if (len > 1e-5f) { dx /= len; dy /= len; dz /= len; }
			else { dx = 0.0f; dy = 1.0f; dz = 0.0f; }

			const float spd = speed * (0.45f + Rand01() * 0.55f);
			Particle& p = GPool[slot];
			p.alive = 1;
			p.kind = kind;
			p.px = ox; p.py = oy; p.pz = oz;
			p.vx = dx * spd; p.vy = dy * spd; p.vz = dz * spd;
			p.maxLife = life * (0.7f + Rand01() * 0.6f);
			p.life = p.maxLife;
			p.size0 = size0 * (0.7f + Rand01() * 0.6f);
			p.size1 = size1;
			p.r0 = r0; p.g0 = g0; p.b0 = b0;
			p.r1 = r1; p.g1 = g1; p.b1 = b1;
			p.gravity = gravity;
			p.drag = drag;
			p.spin = (Rand01() - 0.5f) * 12.0f;
			p.angle = Rand01() * 6.28318530718f;
		}
	}

	NANO_EXPORT void vfx_b_step(float dt)
	{
		if (!(dt == dt && (dt - dt) == 0.0f) || dt <= 0.0f) return;
		if (dt > 0.05f) dt = 0.05f;

		int gi = 0;
		int pi = 0;
		for (int i = 0; i < MAX_PARTICLES; ++i)
		{
			Particle& p = GPool[i];
			if (!p.alive) continue;
			p.life -= dt;
			if (p.life <= 0.0f) { p.alive = 0; continue; }

			p.vy -= p.gravity * dt;
			const float damp = FastExpNeg(p.drag * dt);
			p.vx *= damp; p.vy *= damp; p.vz *= damp;
			p.px += p.vx * dt;
			p.py += p.vy * dt;
			p.pz += p.vz * dt;
			p.angle += p.spin * dt;

			const float t = 1.0f - (p.life / p.maxLife);
			const float sz = p.size0 + (p.size1 - p.size0) * t;
			const float safeSz = sz > 0.0001f ? sz : 0.0001f;
			const float r = p.r0 + (p.r1 - p.r0) * t;
			const float g = p.g0 + (p.g1 - p.g0) * t;
			const float b = p.b0 + (p.b1 - p.b0) * t;
			const float fade = (p.kind == VFX_CONFETTI)
				? (p.life * 3.0f < 1.0f ? p.life * 3.0f : 1.0f)
				: (1.0f - t * t);

			const bool isGlow = (p.kind == VFX_SPARK || p.kind == VFX_FLAME || p.kind == VFX_STREAK);
			if (isGlow)
			{
				UE59VfxBillboard& o = GGlowOut[gi++];
				o.px = p.px; o.py = p.py; o.pz = p.pz;
				if (p.kind == VFX_STREAK) { o.sizeX = safeSz * 0.25f; o.sizeY = safeSz * 3.0f; }
				else { o.sizeX = safeSz; o.sizeY = safeSz; }
				o.angle = p.angle;
				o.r = r * fade; o.g = g * fade; o.b = b * fade;
				o.a = fade;
			}
			else
			{
				UE59VfxBillboard& o = GPaperOut[pi++];
				o.px = p.px; o.py = p.py; o.pz = p.pz;
				o.sizeX = safeSz;
				o.sizeY = (p.kind == VFX_CONFETTI) ? safeSz * 0.55f : safeSz;
				o.angle = p.angle;
				o.r = r; o.g = g; o.b = b;
				o.a = (p.kind == VFX_DUST) ? (fade * 0.72f) : fade;
			}
		}
		GGlowCount = gi;
		GPaperCount = pi;
	}

	NANO_EXPORT const UE59VfxBillboard* vfx_b_get_glow_ptr() { return GGlowOut; }
	NANO_EXPORT int vfx_b_get_glow_count() { return GGlowCount; }
	NANO_EXPORT const UE59VfxBillboard* vfx_b_get_paper_ptr() { return GPaperOut; }
	NANO_EXPORT int vfx_b_get_paper_count() { return GPaperCount; }
}
