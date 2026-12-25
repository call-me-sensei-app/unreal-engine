// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// Shared binary scene format (.nscene) and zero-overhead modular ABI for UnrealNanoWeb.
// Every optional subsystem (physics, particles, networking, audio) compiles as an
// independent standalone Wasm32 side-module (0 bytes in the bundle when unused).

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static constexpr uint32_t NANO_SCENE_MAGIC   = 0x4E53434E; // "NSCN"
static constexpr uint32_t NANO_SCENE_VERSION = 1;

enum NanoMeshFlags : uint32_t
{
	NANO_MESH_STATIC  = 0,
	NANO_MESH_SKINNED = 1,
};

enum NanoInstanceFlags : uint32_t
{
	NANO_INST_CAST_SHADOW = 1u << 0,
	NANO_INST_EMISSIVE    = 1u << 1,
	NANO_INST_FLOOR_GRID  = 1u << 2,
	NANO_INST_SKYLINE     = 1u << 3,
	NANO_INST_HERO        = 1u << 4,
	NANO_INST_NPC         = 1u << 5,
};

enum NanoAnimClip : int32_t
{
	NANO_ANIM_ATTACK = 0,
	NANO_ANIM_JOG    = 1,
	NANO_ANIM_IDLE   = 2,
};

#pragma pack(push, 1)

struct NanoSceneHeader
{
	uint32_t magic;
	uint32_t version;
	uint32_t meshCount;
	uint32_t instanceCount;
	float    sunDir[3];
	float    sunIntensity;
	float    sunColor[3];
	float    skyIntensity;
	float    skyColor[3];
	float    cameraRadius;
	float    cameraHeight;
	float    cameraLookZ;
};

struct NanoMeshHeader
{
	uint32_t flags;       // NanoMeshFlags
	uint32_t vertexCount;
	uint32_t indexCount;
};

// Static vertex: 32 bytes (pos3, norm3, uv2)
struct NanoStaticVertex
{
	float px, py, pz;
	float nx, ny, nz;
	float u, v;
};

// Skinned vertex: 40 bytes (pos3, norm3, joints4 u8, weights4 u8, uv2)
struct NanoSkinnedVertex
{
	float   px, py, pz;
	float   nx, ny, nz;
	uint8_t j0, j1, j2, j3;
	uint8_t w0, w1, w2, w3;
	float   u, v;
};

// Scene instance: 64 bytes
struct NanoInstanceDesc
{
	uint32_t meshIndex;
	uint32_t flags;
	float    pos[3];
	float    rotYawDeg;
	float    scale[3];
	float    color[3];
	float    roughness;
	float    orbitRadius;
	float    orbitBaseAngle;
	float    orbitSpeed;
};

// Dynamic physics body render record written by optional nano_physics.wasm (32 bytes)
struct NanoDynBody
{
	float px, py, pz;
	float radius;
	float r, g, b, glow;
};

// Dynamic particle billboard record written by optional nano_particles.wasm (32 bytes)
struct NanoParticleVert
{
	float px, py, pz;
	float size;
	float r, g, b, a;
};

#pragma pack(pop)

static constexpr int NANO_MAX_BONES = 16;

#ifdef __cplusplus
}
#endif
