// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// Shared ABI for "Chidori Shrine" — Sub-1 MB Modular UE 5.9 Nano-Web Showcase.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static constexpr uint32_t CHIDORI_SCENE_MAGIC   = 0x43484453; // "CHDS"
static constexpr uint32_t CHIDORI_SCENE_VERSION = 1;

enum ChidoriMeshType : uint32_t
{
	CMESH_STATIC  = 0,
	CMESH_SKINNED = 1,
};

enum ChidoriInstFlags : uint32_t
{
	CINST_CAST_SHADOW = 1u << 0,
	CINST_OUTLINE     = 1u << 1, // Inverted-hull stylized anime ink outline
	CINST_EMISSIVE    = 1u << 2, // Warm lantern / glowing crystal core
	CINST_WATER       = 1u << 3, // Animated sky-mirror koi pond shader
	CINST_SAKURA      = 1u << 4, // Translucent backlit cherry blossom canopy
	CINST_GRASS_FLOOR = 1u << 5, // Emerald stylized courtyard top
	CINST_ROCK        = 1u << 6, // Floating island sculpted cliff stone
	CINST_HERO        = 1u << 7, // Chidori playable anime swordfighter
	CINST_CRYSTAL     = 1u << 8, // Floating target spirit crystal monolith
	CINST_ISLET       = 1u << 9, // Distant floating background islet
	CINST_LANTERN     = 1u << 10,// Lantern core (boosts glow at Sunset/Moonlit)
};

#pragma pack(push, 1)

struct ChidoriSceneHeader
{
	uint32_t magic;
	uint32_t version;
	uint32_t meshCount;
	uint32_t instanceCount;
	uint32_t grassCount;
};

struct ChidoriMeshHeader
{
	uint32_t flags;
	uint32_t vertexCount;
	uint32_t indexCount;
};

// 32-byte static vertex
struct ChidoriStaticVert
{
	float px, py, pz;
	float nx, ny, nz;
	float u, v;
};

// 40-byte skinned vertex (14-bone skeletal rig)
struct ChidoriSkinnedVert
{
	float   px, py, pz;
	float   nx, ny, nz;
	uint8_t j0, j1, j2, j3;
	uint8_t w0, w1, w2, w3;
	float   u, v;
};

// 64-byte scene instance
struct ChidoriInstance
{
	uint32_t meshIndex;
	uint32_t flags;
	float    pos[3];
	float    rotYawDeg;
	float    scale[3];
	float    color[3];
	float    roughness;
	float    bobAmp;
	float    bobPhase;
	float    spinSpeed;
};

// 16-byte GPU-instanced grass blade transform (1,600+ blades in 1 draw call!)
struct ChidoriGrassBlade
{
	float x, y, z;
	float angleScale; // packed: lower 16 bits = angle, upper 16 bits = height scale (or simple float)
};

// 32-byte dynamic ribbon/scarf vertex written by optional nano_spring.wasm
struct ChidoriSpringVert
{
	float px, py, pz;
	float nx, ny, nz;
	float u, v;
};

// 32-byte Chaos-Lite dynamic crystal shard written by optional chidori_physics.wasm
struct ChidoriShard
{
	float px, py, pz;
	float scale;
	float yaw, pitch;
	float r, g; // b computed or packed; keep 32 bytes compact!
};

// 32-byte Niagara-Lite particle (petals + lightning sparks + shrine fireflies)
struct ChidoriParticle
{
	float px, py, pz;
	float size;
	float r, g, b, a; // a < 0 signals soft opaque petal vs a > 0 additive glow spark!
};

#pragma pack(pop)

#ifdef __cplusplus
}
#endif
