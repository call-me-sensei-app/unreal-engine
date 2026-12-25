// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Chidori Shrine Optional Side-Module: Chaos-Lite Crystal Shatter & Rigid-Body Physics.
// Standalone zero-import Wasm32 (~2.5 KB raw / ~1.4 KB Brotli). 0 bytes when omitted.

#include "chidori_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_SHARDS = 64;

	struct ShardBody
	{
		float px, py, pz;
		float vx, vy, vz;
		float yaw, pitch, vyaw, vpitch;
		float scale;
		float r, g;
		float life;
		uint32_t active;
	};

	static ShardBody GShards[MAX_SHARDS];
	static ChidoriShard GOut[MAX_SHARDS];
	static uint32_t GRng = 0x98765431u;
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

	static inline float FastSqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }
}

extern "C"
{
	NANO_EXPORT void cphys_init()
	{
		for (int i = 0; i < MAX_SHARDS; ++i) GShards[i].active = 0;
		GCount = 0;
		GRng = 0x1A2B3C4Du;
	}

	NANO_EXPORT void cphys_shatter(float cx, float cy, float cz, float dirX, float dirY, int count)
	{
		static const float Colors[4][2] = {
			{ 0.25f, 0.92f }, // Electric cyan
			{ 0.98f, 0.62f }, // Warm sakura gold
			{ 0.62f, 0.42f }, // Mystic violet-blue
			{ 0.40f, 0.98f }, // Emerald spirit
		};
		int spawned = 0;
		for (int i = 0; i < MAX_SHARDS && spawned < count; ++i)
		{
			if (!GShards[i].active)
			{
				ShardBody& s = GShards[i];
				s.active = 1;
				s.px = cx + RandF(-32.0f, 32.0f);
				s.py = cy + RandF(-32.0f, 32.0f);
				s.pz = cz + RandF(-10.0f, 55.0f);
				s.vx = dirX * RandF(180.0f, 440.0f) + RandF(-240.0f, 240.0f);
				s.vy = dirY * RandF(180.0f, 440.0f) + RandF(-240.0f, 240.0f);
				s.vz = RandF(240.0f, 560.0f);
				s.yaw = RandF(0.0f, 6.28f);
				s.pitch = RandF(0.0f, 6.28f);
				s.vyaw = RandF(-8.0f, 8.0f);
				s.vpitch = RandF(-9.0f, 9.0f);
				s.scale = RandF(0.32f, 0.68f);
				const int c = (int)(NextRand() & 3u);
				s.r = Colors[c][0];
				s.g = Colors[c][1];
				s.life = RandF(5.5f, 9.0f);
				spawned++;
			}
		}
	}

	NANO_EXPORT void cphys_shockwave(float cx, float cy, float radius, float impulse)
	{
		for (int i = 0; i < MAX_SHARDS; ++i)
		{
			ShardBody& s = GShards[i];
			if (!s.active) continue;
			const float dx = s.px - cx;
			const float dy = s.py - cy;
			const float d2 = dx * dx + dy * dy;
			if (d2 < radius * radius && d2 > 1e-2f)
			{
				const float d = FastSqrt(d2);
				const float falloff = 1.0f - (d / radius);
				s.vx += (dx / d) * impulse * falloff;
				s.vy += (dy / d) * impulse * falloff;
				s.vz += impulse * 0.65f * falloff;
			}
		}
	}

	NANO_EXPORT int cphys_step(float dt)
	{
		if (dt > 0.05f) dt = 0.05f;
		if (dt <= 0.0f) return GCount;

		int outN = 0;
		for (int i = 0; i < MAX_SHARDS; ++i)
		{
			ShardBody& s = GShards[i];
			if (!s.active) continue;
			s.life -= dt;
			if (s.life <= 0.0f || s.pz < -600.0f)
			{
				s.active = 0;
				continue;
			}

			s.vz -= 1050.0f * dt;
			s.px += s.vx * dt;
			s.py += s.vy * dt;
			s.pz += s.vz * dt;
			s.yaw += s.vyaw * dt;
			s.pitch += s.vpitch * dt;

			// Floating island surface check (radius ~760 cm; beyond edge shards tumble off the sky cliff!)
			const float r2 = s.px * s.px + s.py * s.py;
			if (r2 < 755.0f * 755.0f)
			{
				float floorZ = 0.0f;
				if (r2 < 230.0f * 230.0f) floorZ = 18.0f; // Raised inner shrine dais
				const float rad = s.scale * 24.0f;
				if (s.pz - rad < floorZ && s.pz > floorZ - 40.0f)
				{
					s.pz = floorZ + rad;
					if (s.vz < -35.0f)
					{
						s.vz = -s.vz * 0.56f;
						s.vyaw *= 0.85f;
						s.vpitch *= 0.85f;
					}
					else
					{
						s.vz = 0.0f;
						s.vyaw *= (1.0f - 4.0f * dt);
						s.vpitch *= (1.0f - 4.0f * dt);
					}
					s.vx *= (1.0f - 2.2f * dt);
					s.vy *= (1.0f - 2.2f * dt);
				}
			}

			const float fade = s.life < 1.0f ? s.life : 1.0f;
			ChidoriShard& o = GOut[outN++];
			o.px = s.px; o.py = s.py; o.pz = s.pz;
			o.scale = s.scale * fade;
			o.yaw = s.yaw; o.pitch = s.pitch;
			o.r = s.r; o.g = s.g;
		}
		GCount = outN;
		return outN;
	}

	NANO_EXPORT const ChidoriShard* cphys_get_buffer() { return GOut; }
	NANO_EXPORT int cphys_get_count() { return GCount; }
}
