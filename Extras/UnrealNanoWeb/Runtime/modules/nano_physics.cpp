// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Optional Side-Module: Chaos-Lite Rigid-Body Physics (nano_physics.wasm).
// Compiled as a standalone zero-import Wasm32 module (~3 KB Brotli).
// When a game does not select "physics" in its manifest, 0 bytes of this module are shipped.

#include "../include/nano_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_BODIES = 48;
	static constexpr int MAX_PILLARS = 16;

	struct RigidSphere
	{
		float px, py, pz;
		float vx, vy, vz;
		float radius;
		float r, g, b;
		float life;
		float restitution;
		uint32_t active;
	};

	struct PillarCollider
	{
		float x, y, radius, height;
	};

	static RigidSphere GBodies[MAX_BODIES];
	static NanoDynBody GRenderOut[MAX_BODIES];
	static PillarCollider GPillars[MAX_PILLARS];
	static int GPillarCount = 0;
	static uint32_t GRngState = 0x13579BDFu;
	static int GActiveCount = 0;
	static float GGravity = -980.0f; // cm/s^2 matching UE Z-up coordinate space

	static inline uint32_t NextRand()
	{
		uint32_t x = GRngState;
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		GRngState = x;
		return x;
	}

	static inline float RandRange(float lo, float hi)
	{
		const float t = (float)(NextRand() & 0xFFFFu) * (1.0f / 65535.0f);
		return lo + (hi - lo) * t;
	}

	static inline float FastSqrt(float x)
	{
		return x > 0.0f ? __builtin_sqrtf(x) : 0.0f;
	}
}

extern "C"
{
	NANO_EXPORT void phys_init()
	{
		for (int i = 0; i < MAX_BODIES; ++i)
		{
			GBodies[i].active = 0;
		}
		GPillarCount = 0;
		GActiveCount = 0;
		GRngState = 0x2468ACE1u;
	}

	NANO_EXPORT void phys_add_pillar(float x, float y, float radius, float height)
	{
		if (GPillarCount < MAX_PILLARS)
		{
			GPillars[GPillarCount++] = { x, y, radius, height };
		}
	}

	NANO_EXPORT void phys_spawn_burst(float cx, float cy, float cz, int count)
	{
		static const float Palette[5][3] = {
			{ 0.98f, 0.42f, 0.32f },
			{ 0.30f, 0.85f, 0.98f },
			{ 0.98f, 0.82f, 0.28f },
			{ 0.56f, 0.95f, 0.48f },
			{ 0.88f, 0.45f, 0.98f },
		};
		int spawned = 0;
		for (int i = 0; i < MAX_BODIES && spawned < count; ++i)
		{
			if (!GBodies[i].active)
			{
				RigidSphere& b = GBodies[i];
				b.active = 1;
				b.px = cx + RandRange(-70.0f, 70.0f);
				b.py = cy + RandRange(-70.0f, 70.0f);
				b.pz = cz + RandRange(40.0f, 180.0f);
				b.vx = RandRange(-340.0f, 340.0f);
				b.vy = RandRange(-340.0f, 340.0f);
				b.vz = RandRange(220.0f, 520.0f);
				b.radius = RandRange(16.0f, 28.0f);
				const int p = (int)(NextRand() % 5u);
				b.r = Palette[p][0];
				b.g = Palette[p][1];
				b.b = Palette[p][2];
				b.restitution = RandRange(0.58f, 0.78f);
				b.life = RandRange(12.0f, 18.0f);
				spawned++;
			}
		}
	}

	NANO_EXPORT int phys_step(float dt)
	{
		if (!__builtin_isfinite(dt)) return GActiveCount;
		if (dt > 0.05f) dt = 0.05f;
		if (dt <= 0.0f) return GActiveCount;

		// Substep twice for crisp low-jitter dais/pillar collisions
		const float h = dt * 0.5f;
		for (int sub = 0; sub < 2; ++sub)
		{
			for (int i = 0; i < MAX_BODIES; ++i)
			{
				RigidSphere& b = GBodies[i];
				if (!b.active) continue;

				b.vz += GGravity * h;
				b.px += b.vx * h;
				b.py += b.vy * h;
				b.pz += b.vz * h;

				// Air damping
				b.vx *= (1.0f - 0.12f * h);
				b.vy *= (1.0f - 0.12f * h);

				// Stepped plaza floor height (matches LowSpecBench dais geometry in UE cm)
				const float r2 = b.px * b.px + b.py * b.py;
				float floorZ = 0.0f;
				if (r2 < 160.0f * 160.0f) floorZ = 22.0f;
				else if (r2 < 600.0f * 600.0f) floorZ = 11.0f;

				if (b.pz - b.radius < floorZ)
				{
					b.pz = floorZ + b.radius;
					if (b.vz < -25.0f)
					{
						b.vz = -b.vz * b.restitution;
					}
					else
					{
						b.vz = 0.0f;
					}
					// Ground rolling friction
					b.vx *= (1.0f - 1.2f * h);
					b.vy *= (1.0f - 1.2f * h);
				}

				// Collide with colonnade pillars
				for (int p = 0; p < GPillarCount; ++p)
				{
					const PillarCollider& pil = GPillars[p];
					if (b.pz - b.radius > pil.height) continue;
					const float dx = b.px - pil.x;
					const float dy = b.py - pil.y;
					const float minDist = b.radius + pil.radius;
					const float d2 = dx * dx + dy * dy;
					if (d2 < minDist * minDist && d2 > 1e-4f)
					{
						const float d = FastSqrt(d2);
						const float nx = dx / d;
						const float ny = dy / d;
						b.px = pil.x + nx * minDist;
						b.py = pil.y + ny * minDist;
						const float vn = b.vx * nx + b.vy * ny;
						if (vn < 0.0f)
						{
							b.vx -= (1.0f + b.restitution) * vn * nx;
							b.vy -= (1.0f + b.restitution) * vn * ny;
						}
					}
				}

				// Soft arena containment ring so spheres stay visible on screen (recompute after pillar resolution!)
				const float maxArena = 720.0f;
				const float postR2 = b.px * b.px + b.py * b.py;
				if (postR2 > maxArena * maxArena)
				{
					const float d = FastSqrt(postR2);
					const float nx = b.px / d;
					const float ny = b.py / d;
					b.px = nx * maxArena;
					b.py = ny * maxArena;
					const float vn = b.vx * nx + b.vy * ny;
					if (vn > 0.0f)
					{
						b.vx -= (1.0f + b.restitution) * vn * nx;
						b.vy -= (1.0f + b.restitution) * vn * ny;
					}
				}
			}

			// Sphere-sphere elastic collisions
			for (int i = 0; i < MAX_BODIES; ++i)
			{
				if (!GBodies[i].active) continue;
				for (int j = i + 1; j < MAX_BODIES; ++j)
				{
					if (!GBodies[j].active) continue;
					RigidSphere& a = GBodies[i];
					RigidSphere& b = GBodies[j];
					const float dx = b.px - a.px;
					const float dy = b.py - a.py;
					const float dz = b.pz - a.pz;
					const float minD = a.radius + b.radius;
					const float d2 = dx * dx + dy * dy + dz * dz;
					if (d2 < minD * minD && d2 > 1e-4f)
					{
						const float d = FastSqrt(d2);
						const float nx = dx / d, ny = dy / d, nz = dz / d;
						const float pen = (minD - d) * 0.5f;
						a.px -= nx * pen; a.py -= ny * pen; a.pz -= nz * pen;
						b.px += nx * pen; b.py += ny * pen; b.pz += nz * pen;
						const float rvx = b.vx - a.vx;
						const float rvy = b.vy - a.vy;
						const float rvz = b.vz - a.vz;
						const float vn = rvx * nx + rvy * ny + rvz * nz;
						if (vn < 0.0f)
						{
							const float imp = -0.85f * vn;
							a.vx -= imp * nx; a.vy -= imp * ny; a.vz -= imp * nz;
							b.vx += imp * nx; b.vy += imp * ny; b.vz += imp * nz;
						}
					}
				}
			}
		}

		// Pack active bodies into contiguous render output buffer
		int outCount = 0;
		for (int i = 0; i < MAX_BODIES; ++i)
		{
			RigidSphere& b = GBodies[i];
			if (!b.active) continue;
			b.life -= dt;
			if (b.life <= 0.0f)
			{
				b.active = 0;
				continue;
			}
			const float fade = b.life < 1.5f ? (b.life / 1.5f) : 1.0f;
			NanoDynBody& o = GRenderOut[outCount++];
			o.px = b.px;
			o.py = b.py;
			o.pz = b.pz;
			o.radius = b.radius * fade;
			o.r = b.r;
			o.g = b.g;
			o.b = b.b;
			o.glow = 0.25f + 0.4f * fade;
		}
		GActiveCount = outCount;
		return outCount;
	}

	NANO_EXPORT const NanoDynBody* phys_get_buffer()
	{
		return GRenderOut;
	}

	NANO_EXPORT int phys_get_count()
	{
		return GActiveCount;
	}
}
