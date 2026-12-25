// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Skeletal Mesh Mobile LOD Generator (Garland-Heckbert QEM Half-Edge Collapse).
//
// Reads any .ue59mesh binary (LOD0) and generates a crisp, seam-safe, skin-weight-preserving
// mobile LOD (.ue59mesh) with exact skeleton, inverse-bind matrices, material sections, and UVs.
//
// Usage:
//   ue59_lod_gen <input.ue59mesh> <output_lod.ue59mesh> <target_tris>

#include "../Showcase/UE59StudioPBR/ue59_pbr_abi.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
	struct Vec3
	{
		double x, y, z;
	};

	static inline Vec3 Sub(const Vec3& a, const Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	static inline Vec3 Cross(const Vec3& a, const Vec3& b)
	{
		return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
	}
	static inline double Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	static inline double Len(const Vec3& a) { return std::sqrt(Dot(a, a)); }

	// Symmetric 4x4 Quadric matrix (10 unique entries)
	struct SymMat4
	{
		double m[10] = {};
		void AddPlane(double a, double b, double c, double d, double w = 1.0)
		{
			m[0] += w * a * a; m[1] += w * a * b; m[2] += w * a * c; m[3] += w * a * d;
			m[4] += w * b * b; m[5] += w * b * c; m[6] += w * b * d;
			m[7] += w * c * c; m[8] += w * c * d;
			m[9] += w * d * d;
		}
		void Add(const SymMat4& o)
		{
			for (int i = 0; i < 10; ++i) m[i] += o.m[i];
		}
		double Eval(const Vec3& p) const
		{
			double x = p.x, y = p.y, z = p.z;
			double e = m[0]*x*x + 2*m[1]*x*y + 2*m[2]*x*z + 2*m[3]*x
			         + m[4]*y*y + 2*m[5]*y*z + 2*m[6]*y
			         + m[7]*z*z + 2*m[8]*z + m[9];
			return e > 0.0 ? e : 0.0;
		}
	};

	struct PosKey
	{
		int32_t x, y, z;
		bool operator==(const PosKey& o) const { return x == o.x && y == o.y && z == o.z; }
	};
	struct PosKeyHash
	{
		size_t operator()(const PosKey& k) const
		{
			uint64_t h = (uint64_t)(uint32_t)k.x * 73856093ULL
			           ^ (uint64_t)(uint32_t)k.y * 19349663ULL
			           ^ (uint64_t)(uint32_t)k.z * 83492791ULL;
			return (size_t)h;
		}
	};

	struct Tri
	{
		uint32_t v[3];
		uint32_t matSlot;
		bool alive = true;
	};

	struct Candidate
	{
		double cost;
		uint32_t u; // vertex to collapse away
		uint32_t v; // surviving target vertex
		uint32_t uGen;
		uint32_t vGen;
		bool operator>(const Candidate& o) const { return cost > o.cost; }
	};

	static inline uint64_t EdgeKey(uint32_t a, uint32_t b)
	{
		if (a > b) std::swap(a, b);
		return ((uint64_t)a << 32) | (uint64_t)b;
	}
}

int main(int argc, char** argv)
{
	if (argc < 4)
	{
		std::fprintf(stderr, "Usage: %s <input.ue59mesh> <output_lod.ue59mesh> <target_tris>\n", argv[0]);
		return 2;
	}
	const char* inPath = argv[1];
	const char* outPath = argv[2];
	char* endPtr = nullptr;
	errno = 0;
	const char* trisArg = argv[3];
	if (!trisArg || trisArg[0] == '\0' || trisArg[0] == '-')
	{
		std::fprintf(stderr, "Invalid target_tris (must be positive integer): %s\n", trisArg ? trisArg : "");
		return 2;
	}
	const unsigned long parsedTris = std::strtoul(trisArg, &endPtr, 10);
	if (errno == ERANGE || endPtr == trisArg || *endPtr != '\0' || parsedTris == 0 || parsedTris > UINT32_MAX)
	{
		std::fprintf(stderr, "Invalid target_tris (must be positive 32-bit integer): %s\n", trisArg);
		return 2;
	}
	const uint32_t targetTris = (uint32_t)parsedTris;

	std::ifstream ifs(inPath, std::ios::binary | std::ios::ate);
	if (!ifs)
	{
		std::fprintf(stderr, "Failed to open input: %s\n", inPath);
		return 1;
	}
	const std::streamoff rawSize = ifs.tellg();
	if (rawSize < (std::streamoff)sizeof(UE59SkelMeshHeader))
	{
		std::fprintf(stderr, "Invalid or unreadable .ue59mesh file: %s\n", inPath);
		return 1;
	}
	const size_t fileSize = (size_t)rawSize;
	ifs.seekg(0, std::ios::beg);
	std::vector<uint8_t> raw(fileSize);
	if (!ifs.read(reinterpret_cast<char*>(raw.data()), (std::streamsize)fileSize))
	{
		std::fprintf(stderr, "Failed to read input: %s\n", inPath);
		return 1;
	}

	UE59SkelMeshHeader hdr;
	std::memcpy(&hdr, raw.data(), sizeof(hdr));
	if (hdr.magic != UE59_MESH_MAGIC)
	{
		std::fprintf(stderr, "Bad UE59_MESH_MAGIC: 0x%08x\n", hdr.magic);
		return 1;
	}
	if (hdr.sectionCount == 0 || hdr.sectionCount > 8 || hdr.boneCount > UE59_MAX_BONES || hdr.vertexCount == 0 || hdr.indexCount < 3)
	{
		std::fprintf(stderr, "Invalid .ue59mesh counts (sections=%u bones=%u verts=%u indices=%u)\n",
			hdr.sectionCount, hdr.boneCount, hdr.vertexCount, hdr.indexCount);
		return 1;
	}

	const uint64_t secBytes64  = (uint64_t)hdr.sectionCount * sizeof(UE59SectionDesc);
	const uint64_t boneBytes64 = (uint64_t)hdr.boneCount * (sizeof(int32_t) + 2ULL * 16ULL * sizeof(float));
	const uint64_t vertBytes64 = (uint64_t)hdr.vertexCount * sizeof(UE59SkinnedVert);
	const uint64_t idxBytes64  = (uint64_t)hdr.indexCount * sizeof(uint32_t);
	const uint64_t totalNeed64 = (uint64_t)sizeof(hdr) + secBytes64 + boneBytes64 + vertBytes64 + idxBytes64;
	if (totalNeed64 > (uint64_t)fileSize || vertBytes64 > 0x10000000ULL || idxBytes64 > 0x10000000ULL)
	{
		std::fprintf(stderr, "Truncated or corrupt .ue59mesh: need %llu bytes, file is %zu bytes\n",
			(unsigned long long)totalNeed64, fileSize);
		return 1;
	}

	size_t off = sizeof(hdr);
	std::vector<UE59SectionDesc> sections(hdr.sectionCount);
	std::memcpy(sections.data(), raw.data() + off, (size_t)secBytes64);
	off += (size_t)secBytes64;

	for (const auto& s : sections)
	{
		if ((uint64_t)s.indexOffset + (uint64_t)s.indexCount > (uint64_t)hdr.indexCount)
		{
			std::fprintf(stderr, "Corrupt .ue59mesh section bounds (offset=%u count=%u > indexCount=%u)\n",
				s.indexOffset, s.indexCount, hdr.indexCount);
			return 1;
		}
	}

	const size_t boneBlobSize = (size_t)boneBytes64;
	std::vector<uint8_t> boneBlob(boneBlobSize);
	if (boneBlobSize > 0) std::memcpy(boneBlob.data(), raw.data() + off, boneBlobSize);
	off += boneBlobSize;

	std::vector<UE59SkinnedVert> verts(hdr.vertexCount);
	std::memcpy(verts.data(), raw.data() + off, (size_t)vertBytes64);
	off += (size_t)vertBytes64;

	std::vector<uint32_t> indices(hdr.indexCount);
	std::memcpy(indices.data(), raw.data() + off, (size_t)idxBytes64);
	for (uint32_t idx : indices)
	{
		if (idx >= hdr.vertexCount)
		{
			std::fprintf(stderr, "Corrupt .ue59mesh index out of range (%u >= %u)\n", idx, hdr.vertexCount);
			return 1;
		}
	}

	const uint32_t origTris = hdr.indexCount / 3;
	if (targetTris >= origTris)
	{
		std::ofstream ofs(outPath, std::ios::binary);
		if (!ofs || !ofs.write(reinterpret_cast<const char*>(raw.data()), (std::streamsize)raw.size()) || !ofs.flush())
		{
			std::fprintf(stderr, "Failed to write output: %s\n", outPath);
			return 1;
		}
		std::printf("[UE59 LOD] %s already <= target (%u tris) -> copied verbatim\n", inPath, origTris);
		return 0;
	}

	// Build triangle list preserving exact materialSlot per triangle
	std::vector<Tri> tris;
	tris.reserve(origTris);
	for (const auto& s : sections)
	{
		for (uint32_t i = 0; i + 2 < s.indexCount; i += 3)
		{
			uint32_t i0 = indices[s.indexOffset + i + 0];
			uint32_t i1 = indices[s.indexOffset + i + 1];
			uint32_t i2 = indices[s.indexOffset + i + 2];
			if (i0 == i1 || i1 == i2 || i2 == i0) continue;
			tris.push_back({ { i0, i1, i2 }, s.materialSlot, true });
		}
	}

	const uint32_t nv = hdr.vertexCount;
	std::vector<Vec3> pos(nv);
	for (uint32_t i = 0; i < nv; ++i) pos[i] = { verts[i].px, verts[i].py, verts[i].pz };

	// Detect spatial duplicates (UV/normal/material seams) & topological boundary edges!
	std::unordered_map<PosKey, uint32_t, PosKeyHash> posCount;
	posCount.reserve(nv);
	for (uint32_t i = 0; i < nv; ++i)
	{
		PosKey k{ (int32_t)std::llround(pos[i].x * 100.0), (int32_t)std::llround(pos[i].y * 100.0), (int32_t)std::llround(pos[i].z * 100.0) };
		posCount[k]++;
	}

	std::vector<uint8_t> isSeam(nv, 0);
	std::vector<uint8_t> isBoundary(nv, 0);
	std::vector<int32_t> vertMat(nv, -1);
	std::unordered_map<uint64_t, uint32_t> edgeTriCount;
	edgeTriCount.reserve(tris.size() * 2);
	std::vector<std::vector<uint32_t>> vertTris(nv);

	for (uint32_t ti = 0; ti < tris.size(); ++ti)
	{
		const Tri& t = tris[ti];
		for (int k = 0; k < 3; ++k)
		{
			uint32_t a = t.v[k], b = t.v[(k + 1) % 3];
			vertTris[a].push_back(ti);
			edgeTriCount[EdgeKey(a, b)]++;
			if (vertMat[a] == -1) vertMat[a] = (int32_t)t.matSlot;
			else if (vertMat[a] != (int32_t)t.matSlot) isSeam[a] = 1;
		}
	}

	for (uint32_t i = 0; i < nv; ++i)
	{
		PosKey k{ (int32_t)std::llround(pos[i].x * 100.0), (int32_t)std::llround(pos[i].y * 100.0), (int32_t)std::llround(pos[i].z * 100.0) };
		if (posCount[k] > 1) isSeam[i] = 1;
	}
	for (const auto& kv : edgeTriCount)
	{
		if (kv.second == 1)
		{
			uint32_t a = (uint32_t)(kv.first >> 32);
			uint32_t b = (uint32_t)(kv.first & 0xFFFFFFFFu);
			isBoundary[a] = 1;
			isBoundary[b] = 1;
		}
	}

	// Initialize Garland-Heckbert quadrics from triangle planes + boundary/seam penalty planes
	std::vector<SymMat4> Q(nv);
	for (const auto& t : tris)
	{
		Vec3 p0 = pos[t.v[0]], p1 = pos[t.v[1]], p2 = pos[t.v[2]];
		Vec3 n = Cross(Sub(p1, p0), Sub(p2, p0));
		double area2 = Len(n);
		if (area2 < 1e-12) continue;
		n.x /= area2; n.y /= area2; n.z /= area2;
		double d = -Dot(n, p0);
		double w = std::sqrt(area2 * 0.5); // area-weighted plane keeps large silhouettes crisp
		for (int k = 0; k < 3; ++k)
			Q[t.v[k]].AddPlane(n.x, n.y, n.z, d, w);

		// Add perpendicular boundary planes on open/seam edges to protect silhouette & UV island borders
		for (int k = 0; k < 3; ++k)
		{
			uint32_t a = t.v[k], b = t.v[(k + 1) % 3];
			if (edgeTriCount[EdgeKey(a, b)] == 1)
			{
				Vec3 e = Sub(pos[b], pos[a]);
				Vec3 bn = Cross(e, n);
				double bl = Len(bn);
				if (bl > 1e-12)
				{
					bn.x /= bl; bn.y /= bl; bn.z /= bl;
					double bd = -Dot(bn, pos[a]);
					Q[a].AddPlane(bn.x, bn.y, bn.z, bd, 50.0);
					Q[b].AddPlane(bn.x, bn.y, bn.z, bd, 50.0);
				}
			}
		}
	}

	// Build initial vertex adjacency & collapse rules:
	// - NEVER collapse a UV/material seam or open boundary vertex away from its seam (100% crack-free!)
	// - Interior vertices may collapse to ANY neighbor (interior or seam) in the same material slot!
	std::vector<uint32_t> vertGen(nv, 0);
	std::vector<uint8_t> vertAlive(nv, 1);

	auto CanCollapse = [&](uint32_t u, uint32_t v) -> bool
	{
		if (u == v || !vertAlive[u] || !vertAlive[v]) return false;
		if (vertMat[u] != vertMat[v]) return false;
		// Lock UV/material seam & open-boundary vertices from moving off-seam so ZERO cracks ever open!
		if (isSeam[u] || isBoundary[u]) return false;
		return true;
	};

	auto EvalHalfEdge = [&](uint32_t u, uint32_t v, double& outCost) -> bool
	{
		if (!CanCollapse(u, v)) return false;

		// Reject collapses that flip any incident triangle normal or create extreme sliver triangles
		const Vec3& pu = pos[u];
		const Vec3& pv = pos[v];
		for (uint32_t ti : vertTris[u])
		{
			const Tri& t = tris[ti];
			if (!t.alive) continue;
			if (t.v[0] == v || t.v[1] == v || t.v[2] == v) continue; // triangle gets removed cleanly

			Vec3 p0 = pos[t.v[0]], p1 = pos[t.v[1]], p2 = pos[t.v[2]];
			Vec3 oldN = Cross(Sub(p1, p0), Sub(p2, p0));
			double oldL = Len(oldN);
			Vec3 q0 = (t.v[0] == u) ? pv : p0;
			Vec3 q1 = (t.v[1] == u) ? pv : p1;
			Vec3 q2 = (t.v[2] == u) ? pv : p2;
			Vec3 newN = Cross(Sub(q1, q0), Sub(q2, q0));
			double newL = Len(newN);
			if (oldL > 1e-10 && newL > 1e-10)
			{
				double cosA = Dot(oldN, newN) / (oldL * newL);
				if (cosA < 0.25) return false; // prevent normal flip / foldover
			}
			else if (newL < 1e-12)
			{
				return false;
			}
		}

		// Quadric geometric error + mild bone-weight & normal divergence penalty (keeps joints & creases sharp!)
		SymMat4 Qsum = Q[u];
		Qsum.Add(Q[v]);
		double geoErr = Qsum.Eval(pv);

		// Edge length tie-breaker so flat areas decimate evenly instead of creating long thin fans
		Vec3 d = Sub(pu, pv);
		double len2 = Dot(d, d);

		// Normal smoothness term
		double ndot = verts[u].nx * verts[v].nx + verts[u].ny * verts[v].ny + verts[u].nz * verts[v].nz;
		double normPen = (1.0 - std::max(-1.0, std::min(1.0, ndot))) * 0.25;

		// Primary bone match penalty so joint articulation rings survive longer
		double bonePen = (verts[u].j0 != verts[v].j0) ? 0.5 : 0.0;

		outCost = geoErr + len2 * 1e-4 + normPen + bonePen;
		return true;
	};

	std::priority_queue<Candidate, std::vector<Candidate>, std::greater<Candidate>> pq;

	auto PushNeighbors = [&](uint32_t u)
	{
		if (!vertAlive[u]) return;
		std::vector<uint32_t> nbrs;
		nbrs.reserve(16);
		for (uint32_t ti : vertTris[u])
		{
			const Tri& t = tris[ti];
			if (!t.alive) continue;
			for (int k = 0; k < 3; ++k)
			{
				uint32_t w = t.v[k];
				if (w != u) nbrs.push_back(w);
			}
		}
		std::sort(nbrs.begin(), nbrs.end());
		nbrs.erase(std::unique(nbrs.begin(), nbrs.end()), nbrs.end());
		for (uint32_t v : nbrs)
		{
			double c = 0.0;
			if (EvalHalfEdge(u, v, c)) pq.push({ c, u, v, vertGen[u], vertGen[v] });
			if (EvalHalfEdge(v, u, c)) pq.push({ c, v, u, vertGen[v], vertGen[u] });
		}
	};

	// Seed priority queue across all valid edges
	std::unordered_set<uint64_t> seeded;
	seeded.reserve(tris.size() * 2);
	for (const auto& t : tris)
	{
		for (int k = 0; k < 3; ++k)
		{
			uint32_t a = t.v[k], b = t.v[(k + 1) % 3];
			uint64_t ek = EdgeKey(a, b);
			if (!seeded.insert(ek).second) continue;
			double c = 0.0;
			if (EvalHalfEdge(a, b, c)) pq.push({ c, a, b, 0, 0 });
			if (EvalHalfEdge(b, a, c)) pq.push({ c, b, a, 0, 0 });
		}
	}

	uint32_t aliveTris = (uint32_t)tris.size();
	uint32_t collapses = 0;

	// Helper: prevent non-manifold collapse (shared third vertices != 2 on interior edge)
	auto CheckLinkCondition = [&](uint32_t u, uint32_t v) -> bool
	{
		std::vector<uint32_t> nu, nv2;
		for (uint32_t ti : vertTris[u])
		{
			const Tri& t = tris[ti];
			if (!t.alive) continue;
			for (int k = 0; k < 3; ++k) if (t.v[k] != u) nu.push_back(t.v[k]);
		}
		for (uint32_t ti : vertTris[v])
		{
			const Tri& t = tris[ti];
			if (!t.alive) continue;
			for (int k = 0; k < 3; ++k) if (t.v[k] != v) nv2.push_back(t.v[k]);
		}
		std::sort(nu.begin(), nu.end()); nu.erase(std::unique(nu.begin(), nu.end()), nu.end());
		std::sort(nv2.begin(), nv2.end()); nv2.erase(std::unique(nv2.begin(), nv2.end()), nv2.end());
		uint32_t common = 0;
		size_t i = 0, j = 0;
		while (i < nu.size() && j < nv2.size())
		{
			if (nu[i] == nv2[j]) { common++; i++; j++; }
			else if (nu[i] < nv2[j]) i++;
			else j++;
		}
		// Count triangles containing BOTH u and v
		uint32_t edgeTris = 0;
		for (uint32_t ti : vertTris[u])
		{
			const Tri& t = tris[ti];
			if (!t.alive) continue;
			if (t.v[0] == v || t.v[1] == v || t.v[2] == v) edgeTris++;
		}
		return edgeTris >= 1 && common == edgeTris;
	};

	while (!pq.empty() && aliveTris > targetTris)
	{
		Candidate cur = pq.top();
		pq.pop();
		if (!vertAlive[cur.u] || !vertAlive[cur.v]) continue;
		if (vertGen[cur.u] != cur.uGen || vertGen[cur.v] != cur.vGen) continue;
		if (!CheckLinkCondition(cur.u, cur.v)) continue;
		double checkCost = 0.0;
		if (!EvalHalfEdge(cur.u, cur.v, checkCost)) continue;

		// Execute half-edge collapse u -> v
		vertAlive[cur.u] = 0;
		Q[cur.v].Add(Q[cur.u]);
		vertGen[cur.v]++;

		std::vector<uint32_t> affectedVerts;
		affectedVerts.push_back(cur.v);
		for (uint32_t ti : vertTris[cur.u])
		{
			Tri& t = tris[ti];
			if (!t.alive) continue;
			if (t.v[0] == cur.v || t.v[1] == cur.v || t.v[2] == cur.v)
			{
				t.alive = false;
				aliveTris--;
				continue;
			}
			for (int k = 0; k < 3; ++k)
			{
				if (t.v[k] == cur.u) t.v[k] = cur.v;
				else affectedVerts.push_back(t.v[k]);
			}
			vertTris[cur.v].push_back(ti);
		}
		vertTris[cur.u].clear();

		// Compact dead triangles from v periodically
		if (vertTris[cur.v].size() > 32)
		{
			auto& vt = vertTris[cur.v];
			vt.erase(std::remove_if(vt.begin(), vt.end(), [&](uint32_t ti) { return !tris[ti].alive; }), vt.end());
		}

		std::sort(affectedVerts.begin(), affectedVerts.end());
		affectedVerts.erase(std::unique(affectedVerts.begin(), affectedVerts.end()), affectedVerts.end());
		for (uint32_t av : affectedVerts)
		{
			if (vertAlive[av]) vertGen[av]++;
		}
		for (uint32_t av : affectedVerts)
		{
			PushNeighbors(av);
		}
		collapses++;
	}

	// Note: UV/material seams and open boundaries stay locked to guarantee crack-free silhouettes;
	// if locked seams keep surviving triangles above targetTris, the actual triangle count is logged below.

	// Compact surviving vertices & rebuild contiguous per-material sections
	std::vector<int32_t> remap(nv, -1);
	std::vector<UE59SkinnedVert> outVerts;
	outVerts.reserve(nv / 3);

	std::unordered_map<uint32_t, std::vector<uint32_t>> secTris;
	for (const auto& t : tris)
	{
		if (!t.alive) continue;
		if (t.v[0] == t.v[1] || t.v[1] == t.v[2] || t.v[2] == t.v[0]) continue;
		auto& dst = secTris[t.matSlot];
		for (int k = 0; k < 3; ++k)
		{
			uint32_t ov = t.v[k];
			if (remap[ov] < 0)
			{
				remap[ov] = (int32_t)outVerts.size();
				outVerts.push_back(verts[ov]);
			}
			dst.push_back((uint32_t)remap[ov]);
		}
	}

	std::vector<UE59SectionDesc> outSections;
	std::vector<uint32_t> outIndices;
	std::vector<uint32_t> matKeys;
	for (const auto& kv : secTris) matKeys.push_back(kv.first);
	std::sort(matKeys.begin(), matKeys.end());
	for (uint32_t ms : matKeys)
	{
		const auto& idxs = secTris[ms];
		if (idxs.empty()) continue;
		outSections.push_back({ (uint32_t)outIndices.size(), (uint32_t)idxs.size(), ms });
		outIndices.insert(outIndices.end(), idxs.begin(), idxs.end());
	}

	if (outIndices.empty() || outSections.empty() || outVerts.empty())
	{
		std::fprintf(stderr, "Decimation produced empty mesh for %s\n", inPath);
		return 1;
	}

	UE59SkelMeshHeader outHdr = hdr;
	outHdr.vertexCount = (uint32_t)outVerts.size();
	outHdr.indexCount = (uint32_t)outIndices.size();
	outHdr.sectionCount = (uint32_t)outSections.size();

	std::ofstream ofs(outPath, std::ios::binary);
	if (!ofs)
	{
		std::fprintf(stderr, "Failed to open output: %s\n", outPath);
		return 1;
	}
	ofs.write(reinterpret_cast<const char*>(&outHdr), sizeof(outHdr));
	ofs.write(reinterpret_cast<const char*>(outSections.data()), (std::streamsize)(outSections.size() * sizeof(UE59SectionDesc)));
	if (!boneBlob.empty()) ofs.write(reinterpret_cast<const char*>(boneBlob.data()), (std::streamsize)boneBlob.size());
	ofs.write(reinterpret_cast<const char*>(outVerts.data()), (std::streamsize)(outVerts.size() * sizeof(UE59SkinnedVert)));
	ofs.write(reinterpret_cast<const char*>(outIndices.data()), (std::streamsize)(outIndices.size() * sizeof(uint32_t)));
	ofs.flush();
	if (!ofs.good())
	{
		std::fprintf(stderr, "Failed while writing output: %s\n", outPath);
		return 1;
	}
	ofs.close();

	const uint32_t outTris = outHdr.indexCount / 3;
	const size_t outBytes = sizeof(outHdr) + outSections.size() * sizeof(UE59SectionDesc)
		+ boneBlob.size() + outVerts.size() * sizeof(UE59SkinnedVert) + outIndices.size() * sizeof(uint32_t);
	std::printf("[UE59 LOD] %s -> %s: %u -> %u verts, %u -> %u tris (%u collapses, %.1f KB -> %.1f KB, %.1fx smaller)%s\n",
		inPath, outPath, hdr.vertexCount, outHdr.vertexCount, origTris, outTris,
		collapses, fileSize / 1024.0, outBytes / 1024.0, (double)fileSize / std::max<size_t>(1, outBytes),
		outTris > targetTris ? " [seam-locked floor above target]" : "");
	return 0;
}
