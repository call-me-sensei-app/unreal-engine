// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UE 5.9 Cross-Platform Tree-Grown Scene Core ABI (ue59_scene_core.{wasm,so,dylib,a})
// Generic, game-agnostic Tier 1 UnrealNano 3D scene renderer with compile-time #ifdef UE59_FEAT_*
// Tree-Growing gates (shadows, bloom, instanced VFX billboards, embed telemetry, skinning, LOD).

#pragma once

#include <stdint.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#define UE59S_API EMSCRIPTEN_KEEPALIVE
#elif defined(_WIN32)
#define UE59S_API __declspec(dllexport)
#else
#define UE59S_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Texture upload flags
enum UE59TexFlags : uint32_t
{
	UE59_TEX_NONE       = 0,
	UE59_TEX_SRGB       = 1u << 0, // Decode sRGB -> Linear in hardware (GL_SRGB8_ALPHA8)
	UE59_TEX_REPEAT     = 1u << 1, // GL_REPEAT wrap (default: GL_CLAMP_TO_EDGE)
	UE59_TEX_MIPMAP     = 1u << 2, // Generate mipmaps + trilinear + max anisotropy
	UE59_TEX_FLIP_Y     = 1u << 3, // Flip texture rows vertically on upload
};

// Material flags
enum UE59MatFlags : uint32_t
{
	UE59_MAT_OPAQUE         = 0,
	UE59_MAT_ALPHA_CUTOUT   = 1u << 0, // Double-sided alpha test discard
	UE59_MAT_TRANSLUCENT    = 1u << 1, // Double-sided mipmapped alpha blend (drawn after opaque)
	UE59_MAT_DOUBLE_SIDED   = 1u << 2, // Disable backface culling
	UE59_MAT_RECEIVE_SHADOW = 1u << 3, // Sample hardware PCF directional shadow map
	UE59_MAT_GROUND_LAWN    = 1u << 4, // Stylized world-space procedural anime park grass shader
	UE59_MAT_UNLIT          = 1u << 5, // Bypass scene lighting
};

// Instance flags
enum UE59InstFlags : uint32_t
{
	UE59_INST_VISIBLE     = 1u << 0,
	UE59_INST_CAST_SHADOW = 1u << 1,
};

#pragma pack(push, 1)

// Generic static/dynamic 3D vertex (32 bytes: pos3 + norm3 + uv2)
struct UE59SceneVert
{
	float px, py, pz;
	float nx, ny, nz;
	float u, v;
};

// Pooled instanced billboard particle record (40 bytes, written by NIAGARA_VFX side-module)
// Matches both additive glow sprites and alpha-blended paper/confetti/dust sprites.
struct UE59VfxBillboard
{
	float px, py, pz;
	float sizeX, sizeY;
	float angle;
	float r, g, b, a;
};

#pragma pack(pop)

// Core lifecycle
UE59S_API int  ue59s_init(const char* canvasSelector, int width, int height, int shadowRes);
UE59S_API void ue59s_resize(int width, int height);
UE59S_API void ue59s_dispose(void);

// Asset upload (meshes & textures)
UE59S_API int  ue59s_upload_mesh(int slot, const UE59SceneVert* verts, int vertCount,
                                 const uint16_t* indices, int indexCount, int dynamicVerts);
UE59S_API void ue59s_update_mesh_verts(int slot, const UE59SceneVert* verts, int vertCount);
UE59S_API int  ue59s_upload_tex(int slot, int width, int height, const uint8_t* rgba, uint32_t flags);

// Material configuration
UE59S_API void ue59s_set_material(int slot, int texSlot, uint32_t flags,
                                  float baseR, float baseG, float baseB,
                                  float roughness, float metalness,
                                  float emissiveR, float emissiveG, float emissiveB,
                                  float emissiveIntensity, float alphaTest);

// Scene graph instances (column-major 4x4 world matrix)
UE59S_API void ue59s_set_instance(int id, int meshSlot, int matSlot, uint32_t flags, const float* mat4ColMajor);
UE59S_API void ue59s_set_instance_visible(int id, int visible);
UE59S_API void ue59s_clear_instances(void);

// Sky dome & dual-layer crossfading panoramic backdrop
UE59S_API void ue59s_set_sky(float zenithR, float zenithG, float zenithB,
                             float horizonR, float horizonG, float horizonB);
UE59S_API void ue59s_set_backdrop(int texSlotA, int texSlotB, float blendB,
                                  float arcDeg, float radius, float horizonV);

// Lighting (directional sun + hemisphere ambient + point lights + spot lights)
UE59S_API void ue59s_set_sun(float dirX, float dirY, float dirZ,
                             float sunR, float sunG, float sunB, float sunIntensity,
                             float ambR, float ambG, float ambB, float ambIntensity,
                             float skyR, float skyG, float skyB);
UE59S_API void ue59s_set_shadow_bounds(float targetX, float targetY, float targetZ,
                                       float halfExtent, float dist, float nearZ, float farZ);
UE59S_API void ue59s_set_point_light(int idx, float x, float y, float z,
                                     float r, float g, float b, float intensity, float range);
UE59S_API void ue59s_set_spot_light(int idx, float x, float y, float z,
                                    float dirX, float dirY, float dirZ,
                                    float r, float g, float b, float intensity,
                                    float range, float cosOuter, float cosInner);

// Camera & exact world-to-NDC projection
UE59S_API void ue59s_set_camera(float eyeX, float eyeY, float eyeZ,
                                float tgtX, float tgtY, float tgtZ,
                                float fovYDeg, float nearZ, float farZ);
UE59S_API int  ue59s_project(float wx, float wy, float wz, float* outNdcXyz);

// Optional NIAGARA_VFX instanced billboard particles (gated by UE59_FEAT_MOTES)
UE59S_API void ue59s_set_vfx_buffers(const UE59VfxBillboard* glowPtr, int glowCount,
                                     const UE59VfxBillboard* paperPtr, int paperCount);

// Frame render & optional telemetry
UE59S_API void ue59s_render(float dtSeconds);
UE59S_API void ue59s_get_stats(int* outDrawCalls, int* outTriangles, int* outInstances);

#ifdef __cplusplus
}
#endif
