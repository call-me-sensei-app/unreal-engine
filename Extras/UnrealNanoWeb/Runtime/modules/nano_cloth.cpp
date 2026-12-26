// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UnrealNanoWeb Optional Side-Module: Verlet Cloth Mesh Solver (nano_cloth.wasm).
// Compiled as a standalone zero-import -nostdlib Wasm32 (or native ARM64) module (~2.4 KB raw / ~1.3 KB Brotli).
// When a project does not require SECONDARY_MOTION, 0 bytes of this module are shipped.
//
// Supports any cylindrical / tapered hanging cloth funnel (nets, banners, skirts, drapes)
// with fixed-step Verlet integration, distance relaxation constraints, spherical collider pushing,
// dynamic anchor translation/rescaling, impulse whip, and smooth per-vertex normal generation.

#include "../include/ue59_scene_abi.h"

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_COLS = 24;
	static constexpr int MAX_ROWS = 12;
	static constexpr int MAX_NODES = MAX_COLS * MAX_ROWS;
	static constexpr int MAX_CONSTRAINTS = MAX_NODES * 4;
	static constexpr int MAX_VERTS = (MAX_COLS + 1) * MAX_ROWS;
	static constexpr int MAX_INDICES = MAX_COLS * (MAX_ROWS - 1) * 6;
	static constexpr float FIXED_STEP = 1.0f / 120.0f;

	struct Constraint
	{
		uint16_t a, b;
		float rest;
		float restSq;
		float wa, wb;
	};

	static int GCols = 16;
	static int GRows = 7;
	static int GConstraintCount = 0;
	static int GVertCount = 0;
	static int GIndexCount = 0;

	static float GTopRadius = 0.2376f;
	static float GBotRadius = 0.16f;
	static float GDepth = 0.42f;
	static float GBelly = 0.018f;
	static float GAnchorX = 0.0f;
	static float GAnchorY = 3.038f;
	static float GAnchorZ = 0.0f;
	static float GScale = 1.0f;
	static float GAccum = 0.0f;

	static float GPos[MAX_NODES * 3];
	static float GPrev[MAX_NODES * 3];
	static float GRest[MAX_NODES * 3];
	static Constraint GConstraints[MAX_CONSTRAINTS];
	static UE59SceneVert GVerts[MAX_VERTS];
	static uint16_t GIndices[MAX_INDICES];

	static inline float FastSqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }

	static inline float FastSin(float x)
	{
		const float pi = 3.14159265359f;
		const float twoPi = 6.28318530718f;
		x -= twoPi * __builtin_floorf((x + pi) * (1.0f / twoPi));
		const float y = (4.0f / pi) * x - (4.0f / (pi * pi)) * x * (x < 0.0f ? -x : x);
		return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
	}

	static inline float FastCos(float x) { return FastSin(x + 1.57079632679f); }

	static inline int NodeIndex(int row, int col)
	{
		int c = col % GCols;
		if (c < 0) c += GCols;
		return row * GCols + c;
	}

	static void BuildRestLayout()
	{
		const float topR = GTopRadius * GScale;
		const float botR = GBotRadius * GScale;
		for (int row = 0; row < GRows; ++row)
		{
			const float t = (GRows > 1) ? ((float)row / (float)(GRows - 1)) : 0.0f;
			const float radius = topR + (botR - topR) * t + FastSin(t * 3.14159265f) * GBelly * GScale;
			const float y = GAnchorY - t * GDepth;
			for (int col = 0; col < GCols; ++col)
			{
				const float angle = (((float)col + ((row & 1) ? 0.5f : 0.0f)) / (float)GCols) * 6.28318530718f;
				const int i = (row * GCols + col) * 3;
				GRest[i + 0] = GAnchorX + FastCos(angle) * radius;
				GRest[i + 1] = y;
				GRest[i + 2] = GAnchorZ + FastSin(angle) * radius;
			}
		}
	}

	static void RebuildConstraints()
	{
		GConstraintCount = 0;
		auto AddC = [](int a, int b, float stretch) {
			if (GConstraintCount >= MAX_CONSTRAINTS) return;
			const int ia = a * 3, ib = b * 3;
			const float dx = GRest[ia + 0] - GRest[ib + 0];
			const float dy = GRest[ia + 1] - GRest[ib + 1];
			const float dz = GRest[ia + 2] - GRest[ib + 2];
			const float d = FastSqrt(dx * dx + dy * dy + dz * dz) * stretch;
			const bool pinA = a < GCols;
			const bool pinB = b < GCols;
			Constraint& c = GConstraints[GConstraintCount++];
			c.a = (uint16_t)ia;
			c.b = (uint16_t)ib;
			c.rest = d;
			c.restSq = d * d;
			c.wa = pinA ? 0.0f : (pinB ? 1.0f : 0.5f);
			c.wb = pinB ? 0.0f : (pinA ? 1.0f : 0.5f);
		};
		for (int row = 0; row < GRows; ++row)
		{
			for (int col = 0; col < GCols; ++col)
			{
				const int here = NodeIndex(row, col);
				AddC(here, NodeIndex(row, col + 1), 1.0f);
				if (row < GRows - 1)
				{
					AddC(here, NodeIndex(row + 1, col), 1.02f);
					AddC(here, NodeIndex(row + 1, col + 1), 1.03f);
					AddC(here, NodeIndex(row + 1, col - 1), 1.03f);
				}
			}
		}
	}

	static void WriteRenderMesh()
	{
		const int vCols = GCols + 1;
		for (int row = 0; row < GRows; ++row)
		{
			const float v = 1.0f - (float)row / (float)(GRows - 1);
			for (int col = 0; col < vCols; ++col)
			{
				const int src = (row * GCols + (col % GCols)) * 3;
				const int dst = row * vCols + col;
				UE59SceneVert& out = GVerts[dst];
				out.px = GPos[src + 0];
				out.py = GPos[src + 1];
				out.pz = GPos[src + 2];
				out.nx = 0.0f;
				out.ny = 0.0f;
				out.nz = 0.0f;
				out.u = (float)col / (float)GCols;
				out.v = v;
			}
		}
		// Accumulate smooth triangle normals
		for (int i = 0; i < GIndexCount; i += 3)
		{
			UE59SceneVert& va = GVerts[GIndices[i + 0]];
			UE59SceneVert& vb = GVerts[GIndices[i + 1]];
			UE59SceneVert& vc = GVerts[GIndices[i + 2]];
			const float e1x = vb.px - va.px, e1y = vb.py - va.py, e1z = vb.pz - va.pz;
			const float e2x = vc.px - va.px, e2y = vc.py - va.py, e2z = vc.pz - va.pz;
			const float nx = e1y * e2z - e1z * e2y;
			const float ny = e1z * e2x - e1x * e2z;
			const float nz = e1x * e2y - e1y * e2x;
			va.nx += nx; va.ny += ny; va.nz += nz;
			vb.nx += nx; vb.ny += ny; vb.nz += nz;
			vc.nx += nx; vc.ny += ny; vc.nz += nz;
		}
		for (int i = 0; i < GVertCount; ++i)
		{
			UE59SceneVert& v = GVerts[i];
			const float l = FastSqrt(v.nx * v.nx + v.ny * v.ny + v.nz * v.nz);
			if (l > 1e-6f) { v.nx /= l; v.ny /= l; v.nz /= l; }
			else { v.nx = 0.0f; v.ny = 1.0f; v.nz = 0.0f; }
		}
	}

	static void IntegrateStep(const float* spheresXYZR, int sphereCount)
	{
		const int totalFloats = GCols * GRows * 3;
		const float gravity = -9.81f * FIXED_STEP * FIXED_STEP * 0.6f;

		for (int i = GCols * 3; i < totalFloats; i += 3)
		{
			const float x = GPos[i + 0];
			const float y = GPos[i + 1];
			const float z = GPos[i + 2];
			GPos[i + 0] = x + (x - GPrev[i + 0]) * 0.975f;
			GPos[i + 1] = y + (y - GPrev[i + 1]) * 0.975f + gravity;
			GPos[i + 2] = z + (z - GPrev[i + 2]) * 0.975f;
			GPrev[i + 0] = x;
			GPrev[i + 1] = y;
			GPrev[i + 2] = z;
			GPos[i + 0] += (GRest[i + 0] - GPos[i + 0]) * 0.018f;
			GPos[i + 1] += (GRest[i + 1] - GPos[i + 1]) * 0.018f;
			GPos[i + 2] += (GRest[i + 2] - GPos[i + 2]) * 0.018f;
		}
		// Pin top ring to anchor
		for (int i = 0; i < GCols * 3; ++i)
		{
			GPos[i] = GRest[i];
			GPrev[i] = GRest[i];
		}

		for (int iter = 0; iter < 4; ++iter)
		{
			for (int ci = 0; ci < GConstraintCount; ++ci)
			{
				const Constraint& c = GConstraints[ci];
				const float dx = GPos[c.b + 0] - GPos[c.a + 0];
				const float dy = GPos[c.b + 1] - GPos[c.a + 1];
				const float dz = GPos[c.b + 2] - GPos[c.a + 2];
				const float d2 = dx * dx + dy * dy + dz * dz;
				if (d2 <= c.restSq) continue;
				const float len = FastSqrt(d2);
				if (len < 1e-6f) continue;
				const float corr = (len - c.rest) / len;
				GPos[c.a + 0] += dx * corr * c.wa;
				GPos[c.a + 1] += dy * corr * c.wa;
				GPos[c.a + 2] += dz * corr * c.wa;
				GPos[c.b + 0] -= dx * corr * c.wb;
				GPos[c.b + 1] -= dy * corr * c.wb;
				GPos[c.b + 2] -= dz * corr * c.wb;
			}
			for (int s = 0; s < sphereCount; ++s)
			{
				const float bx = spheresXYZR[s * 4 + 0];
				const float by = spheresXYZR[s * 4 + 1];
				const float bz = spheresXYZR[s * 4 + 2];
				const float reach = spheresXYZR[s * 4 + 3];
				const float midY = GAnchorY - GDepth * 0.5f;
				const float dyRange = by - midY;
				if (dyRange > GDepth + reach || dyRange < -(GDepth + reach)) continue;
				const float reachSq = reach * reach;
				for (int i = GCols * 3; i < totalFloats; i += 3)
				{
					const float dx = GPos[i + 0] - bx;
					const float dy = GPos[i + 1] - by;
					const float dz = GPos[i + 2] - bz;
					const float d2 = dx * dx + dy * dy + dz * dz;
					if (d2 >= reachSq || d2 < 1e-12f) continue;
					const float d = FastSqrt(d2);
					const float push = (reach - d) / d;
					GPos[i + 0] += dx * push;
					GPos[i + 1] += dy * push;
					GPos[i + 2] += dz * push;
				}
			}
		}
	}
}

extern "C"
{
	NANO_EXPORT void cloth_init(int cols, int rows, float anchorX, float anchorY, float anchorZ,
	                            float topRadius, float bottomRadius, float depth, float belly)
	{
		GCols = (cols >= 4 && cols <= MAX_COLS) ? cols : 16;
		GRows = (rows >= 2 && rows <= MAX_ROWS) ? rows : 7;
		GAnchorX = anchorX;
		GAnchorY = anchorY;
		GAnchorZ = anchorZ;
		GTopRadius = topRadius;
		GBotRadius = bottomRadius;
		GDepth = depth;
		GBelly = belly;
		GScale = 1.0f;
		GAccum = 0.0f;

		BuildRestLayout();
		const int totalFloats = GCols * GRows * 3;
		for (int i = 0; i < totalFloats; ++i)
		{
			GPos[i] = GRest[i];
			GPrev[i] = GRest[i];
		}
		RebuildConstraints();

		const int vCols = GCols + 1;
		GVertCount = vCols * GRows;
		GIndexCount = 0;
		for (int row = 0; row < GRows - 1; ++row)
		{
			for (int col = 0; col < GCols; ++col)
			{
				const uint16_t a = (uint16_t)(row * vCols + col);
				const uint16_t b = (uint16_t)(a + 1);
				const uint16_t c = (uint16_t)(a + vCols);
				const uint16_t d = (uint16_t)(c + 1);
				GIndices[GIndexCount++] = a;
				GIndices[GIndexCount++] = c;
				GIndices[GIndexCount++] = b;
				GIndices[GIndexCount++] = b;
				GIndices[GIndexCount++] = c;
				GIndices[GIndexCount++] = d;
			}
		}
		WriteRenderMesh();
	}

	NANO_EXPORT void cloth_set_anchor(float anchorX, float scale)
	{
		const float shift = anchorX - GAnchorX;
		const bool rescale = (scale != GScale);
		GAnchorX = anchorX;
		GScale = scale;
		const int totalFloats = GCols * GRows * 3;
		if (rescale)
		{
			BuildRestLayout();
			for (int i = 0; i < totalFloats; ++i)
			{
				GPos[i] = GRest[i];
				GPrev[i] = GRest[i];
			}
			RebuildConstraints();
			WriteRenderMesh();
			return;
		}
		if (shift != 0.0f)
		{
			for (int i = 0; i < totalFloats; i += 3) GRest[i] += shift;
		}
	}

	NANO_EXPORT void cloth_whip(float strength)
	{
		const int totalFloats = GCols * GRows * 3;
		for (int i = GCols * 3; i < totalFloats; i += 3)
		{
			const int row = (i / 3) / GCols;
			const float factor = ((float)row / (float)(GRows - 1)) * strength;
			GPrev[i + 1] += 0.05f * factor;
			const float dx = GPos[i + 0] - GAnchorX;
			const float dz = GPos[i + 2] - GAnchorZ;
			GPrev[i + 0] -= dx * 0.25f * factor;
			GPrev[i + 2] -= dz * 0.25f * factor;
		}
	}

	// Scratch collider buffer exposed in linear memory so JS writes zero-copy sphere colliders
	static float GSpheresScratch[16 * 4];

	NANO_EXPORT float* cloth_get_spheres_scratch() { return GSpheresScratch; }

	NANO_EXPORT int cloth_step(float dt, int sphereCount)
	{
		if (!(dt == dt && (dt - dt) == 0.0f) || dt < 0.0f) dt = 0.0f;
		GAccum += dt;
		if (GAccum > FIXED_STEP * 6.0f) GAccum = FIXED_STEP * 6.0f;
		if (sphereCount < 0) sphereCount = 0;
		if (sphereCount > 16) sphereCount = 16;
		while (GAccum >= FIXED_STEP)
		{
			GAccum -= FIXED_STEP;
			IntegrateStep(GSpheresScratch, sphereCount);
		}
		WriteRenderMesh();
		return GVertCount;
	}

	NANO_EXPORT const UE59SceneVert* cloth_get_verts() { return GVerts; }
	NANO_EXPORT int cloth_get_vert_count() { return GVertCount; }
	NANO_EXPORT const uint16_t* cloth_get_indices() { return GIndices; }
	NANO_EXPORT int cloth_get_index_count() { return GIndexCount; }
}
