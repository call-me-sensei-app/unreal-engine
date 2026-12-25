// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UE 5.9 AAA PBR Nano Binary Asset ABI (.ue59mesh / .ue59anim)
// Engine code stays < 100 KB across Wasm32 WebGL2, Android ARM64 GLES 3.0 (.so), macOS/Linux/Win64 (.dylib/.so/.dll), and iOS (.a);
// scene assets carry REAL exported UE 5.9 USkeletalMesh (up to 96 bones), real 2K/1K PBR textures
// (Albedo, Tangent-Space Normal, Metallic/Roughness/AO), and real motion-captured UAnimSequence clips.

#pragma once

#include <stdint.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#define UE59_API EMSCRIPTEN_KEEPALIVE
#elif defined(_WIN32)
#define UE59_API __declspec(dllexport)
#else
#define UE59_API __attribute__((visibility("default")))
#endif

typedef void (*UE59HostEmitFn)(const char* target, const char* method, const char* payload, void* userData);

#define UE59_MESH_MAGIC 0x55453539u /* "UE59" */
#define UE59_ANIM_MAGIC 0x55414E4Du /* "UANM" */
#define UE59_MAX_BONES  96
#define UE59_MAX_LODS   3

#ifdef __cplusplus
extern "C" {
#endif

#pragma pack(push, 1)

// Skinned PBR vertex: 40 bytes (pos3 + norm3 + uv2 + joints4 u8 + weights4 u8)
struct UE59SkinnedVert
{
	float   px, py, pz;
	float   nx, ny, nz;
	float   u, v;
	uint8_t j0, j1, j2, j3;
	uint8_t w0, w1, w2, w3;
};

struct UE59SectionDesc
{
	uint32_t indexOffset;
	uint32_t indexCount;
	uint32_t materialSlot; // 0 = Primary Armor/Chassis (_01), 1 = Secondary Joints/Trim (_02)
};

struct UE59SkelMeshHeader
{
	uint32_t magic;        // UE59_MESH_MAGIC
	uint32_t vertexCount;
	uint32_t indexCount;   // uint32 indices (supports >65k verts!)
	uint32_t sectionCount;
	uint32_t boneCount;
	// Followed by:
	// - UE59SectionDesc[sectionCount]
	// - int32_t boneParent[boneCount]
	// - float invBindMat[boneCount * 16]   (column-major mat4)
	// - float restLocalMat[boneCount * 16] (column-major mat4)
	// - UE59SkinnedVert[vertexCount]
	// - uint32_t indices[indexCount]
};

struct UE59AnimHeader
{
	uint32_t magic;        // UE59_ANIM_MAGIC
	uint32_t boneCount;
	uint32_t frameCount;
	float    fps;
	// Followed by:
	// - float frameLocalMat[frameCount * boneCount * 16] (or compact TRS: 10 floats per bone per frame: tx,ty,tz, qx,qy,qz,qw, sx,sy,sz -> 60% smaller!)
	// Wait: TRS (10 floats/bone/frame) lets us SLERP smoothly between frames at 120 FPS!
};

struct UE59BoneTRS
{
	float tx, ty, tz;
	float qx, qy, qz, qw;
	float sx, sy, sz;
};

#pragma pack(pop)

#ifdef __cplusplus
}
#endif
