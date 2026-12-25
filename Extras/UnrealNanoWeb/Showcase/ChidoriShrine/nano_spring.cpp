// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Chidori Shrine Optional Side-Module: Verlet Spring-Bone Scarf / Cape Physics (nano_spring.wasm).
// Standalone zero-import Wasm32 (~2 KB raw / ~1 KB Brotli). 0 bytes when omitted.

#include "chidori_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int NODES = 10;
	static constexpr float SEG_LEN = 15.5f;

	struct SpringNode
	{
		float x, y, z;
		float px, py, pz;
	};

	static SpringNode GNodes[NODES];
	static ChidoriSpringVert GVerts[NODES * 2];
	static float GTime = 0.0f;
	static float GFlare = 0.0f;
	static bool GInited = false;

	static inline float FastSqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }

	static inline float FastSin(float x)
	{
		if (!(x == x && (x - x) == 0.0f)) return 0.0f;
		const float pi = 3.14159265f, twoPi = 6.28318530f;
		x -= twoPi * __builtin_floorf((x + pi) * (1.0f / twoPi));
		const float y = (4.0f / pi) * x - (4.0f / (pi * pi)) * x * (x < 0.0f ? -x : x);
		return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
	}

	static inline float FastCos(float x) { return FastSin(x + 1.57079632f); }
}

extern "C"
{
	NANO_EXPORT void spring_init(float ax, float ay, float az)
	{
		for (int i = 0; i < NODES; ++i)
		{
			GNodes[i].x = GNodes[i].px = ax - (float)i * SEG_LEN;
			GNodes[i].y = GNodes[i].py = ay;
			GNodes[i].z = GNodes[i].pz = az - (float)i * 2.5f;
		}
		GTime = 0.0f;
		GFlare = 0.0f;
		GInited = true;
	}

	NANO_EXPORT void spring_impulse(float strength)
	{
		GFlare = strength;
	}

	NANO_EXPORT int spring_step(float dt, float ax, float ay, float az, float backX, float backY, float windStrength)
	{
		if (!GInited) spring_init(ax, ay, az);
		if (!__builtin_isfinite(dt)) dt = 0.016f;
		if (dt > 0.04f) dt = 0.04f;
		if (dt <= 0.0f) dt = 0.016f;
		GTime += dt;
		GFlare *= (1.0f - 4.5f * dt);
		if (GFlare < 0.0f) GFlare = 0.0f;

		// Pin root node to Chidori's shoulder/collar
		GNodes[0].x = GNodes[0].px = ax;
		GNodes[0].y = GNodes[0].py = ay;
		GNodes[0].z = GNodes[0].pz = az;

		const float dt2 = dt * dt;
		const float windBase = 340.0f * windStrength + GFlare * 620.0f;

		for (int i = 1; i < NODES; ++i)
		{
			SpringNode& n = GNodes[i];
			const float vx = (n.x - n.px) * 0.91f;
			const float vy = (n.y - n.py) * 0.91f;
			const float vz = (n.z - n.pz) * 0.91f;
			n.px = n.x; n.py = n.y; n.pz = n.z;

			const float phase = GTime * 5.8f - (float)i * 0.65f;
			const float gust = 1.0f + 0.45f * FastSin(phase);
			const float flutter = FastCos(phase * 1.4f) * (150.0f + GFlare * 350.0f);
			const float perpX = -backY;
			const float perpY =  backX;

			const float fx = backX * windBase * gust + perpX * flutter;
			const float fy = backY * windBase * gust + perpY * flutter;
			const float fz = -460.0f + 160.0f * FastSin(phase * 0.9f) + GFlare * 280.0f;

			n.x += vx + fx * dt2;
			n.y += vy + fy * dt2;
			n.z += vz + fz * dt2;
			if (n.z < 18.0f) n.z = 18.0f;
		}

		// 4 relaxation iterations for taut silk-like scarf length constraints
		for (int iter = 0; iter < 4; ++iter)
		{
			GNodes[0].x = ax; GNodes[0].y = ay; GNodes[0].z = az;
			for (int i = 1; i < NODES; ++i)
			{
				SpringNode& a = GNodes[i - 1];
				SpringNode& b = GNodes[i];
				const float dx = b.x - a.x;
				const float dy = b.y - a.y;
				const float dz = b.z - a.z;
				const float d = FastSqrt(dx * dx + dy * dy + dz * dz);
				if (d > 1e-4f)
				{
					const float diff = (d - SEG_LEN) / d;
					if (i == 1)
					{
						b.x -= dx * diff; b.y -= dy * diff; b.z -= dz * diff;
					}
					else
					{
						a.x += dx * diff * 0.35f; a.y += dy * diff * 0.35f; a.z += dz * diff * 0.35f;
						b.x -= dx * diff * 0.65f; b.y -= dy * diff * 0.65f; b.z -= dz * diff * 0.65f;
					}
				}
			}
		}

		// Build sleek tapered ribbon strip (NODES * 2 vertices)
		for (int i = 0; i < NODES; ++i)
		{
			const float t = (float)i / (float)(NODES - 1);
			// Scarf tapers out slightly like an iconic anime hero sash, then forks/tapers at tail
			const float halfW = (10.5f + 8.5f * FastSin(t * 2.5f)) * (1.0f - 0.35f * t * t);
			const int prev = i > 0 ? i - 1 : 0;
			const int next = i < NODES - 1 ? i + 1 : NODES - 1;
			float tx = GNodes[next].x - GNodes[prev].x;
			float ty = GNodes[next].y - GNodes[prev].y;
			float tz = GNodes[next].z - GNodes[prev].z;
			const float tl = FastSqrt(tx * tx + ty * ty + tz * tz);
			if (tl > 1e-4f) { tx /= tl; ty /= tl; tz /= tl; } else { tx = 1.0f; ty = 0.0f; tz = 0.0f; }

			// Side vector = cross(tangent, up) with subtle twist wave
			float sx = -ty, sy = tx, sz = 0.18f * FastSin(GTime * 4.2f - (float)i * 0.5f);
			const float sl = FastSqrt(sx * sx + sy * sy + sz * sz);
			if (sl > 1e-4f) { sx /= sl; sy /= sl; sz /= sl; } else { sx = 0.0f; sy = 1.0f; sz = 0.0f; }

			// Normal = cross(side, tangent)
			float nx = sy * tz - sz * ty;
			float ny = sz * tx - sx * tz;
			float nz = sx * ty - sy * tx;
			const float nl = FastSqrt(nx * nx + ny * ny + nz * nz);
			if (nl > 1e-4f) { nx /= nl; ny /= nl; nz /= nl; } else { nx = 0.0f; ny = 0.0f; nz = 1.0f; }

			ChidoriSpringVert& v0 = GVerts[i * 2 + 0];
			v0.px = GNodes[i].x - sx * halfW;
			v0.py = GNodes[i].y - sy * halfW;
			v0.pz = GNodes[i].z - sz * halfW;
			v0.nx = nx; v0.ny = ny; v0.nz = nz;
			v0.u = 0.0f; v0.v = t;

			ChidoriSpringVert& v1 = GVerts[i * 2 + 1];
			v1.px = GNodes[i].x + sx * halfW;
			v1.py = GNodes[i].y + sy * halfW;
			v1.pz = GNodes[i].z + sz * halfW;
			v1.nx = nx; v1.ny = ny; v1.nz = nz;
			v1.u = 1.0f; v1.v = t;
		}
		return NODES * 2;
	}

	NANO_EXPORT const ChidoriSpringVert* spring_get_verts() { return GVerts; }
	NANO_EXPORT int spring_get_vert_count() { return NODES * 2; }
}
