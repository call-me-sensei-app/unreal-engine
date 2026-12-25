// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UnrealNanoWeb Core Micro-Runtime (nano_core.wasm)
// - Pure Wasm32 (zero Memory64, zero pthreads, zero COOP/COEP, zero WasmFS, zero UObject)
// - Native C++ WebGL2 (GLES 3.0) forward PBR/stylized renderer + 1-cascade 4-tap PCF shadow map
// - Real 14-bone hierarchical GPU skeletal animation (Attack / Jog / Idle)
// - 100% protocol-compatible UnrealEmbed JS <-> Native bidirectional host bridge
// - Zero-cost optional hooks for standalone side-modules (physics, particles, net, audio)

#include "../include/nano_abi.h"

#include <GLES3/gl3.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace
{
	static constexpr float PI_F = 3.14159265359f;
	static constexpr float DEG2RAD = PI_F / 180.0f;
	static constexpr int MAX_MESHES = 16;
	static constexpr int MAX_INSTANCES = 128;
	static constexpr int MAX_DYN_BODIES = 48;
	static constexpr int MAX_PARTICLES = 512;
	static constexpr int SHADOW_RES = 1024;

	struct Vec3
	{
		float x, y, z;
	};

	struct Mat4
	{
		float m[16]; // Column-major for OpenGL ES 3.0
	};

	static inline Vec3 V3(float x, float y, float z) { return { x, y, z }; }
	static inline Vec3 V3Sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	static inline Vec3 V3Add(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	static inline Vec3 V3Mul(Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
	static inline float V3Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	static inline Vec3 V3Cross(Vec3 a, Vec3 b)
	{
		return {
			a.y * b.z - a.z * b.y,
			a.z * b.x - a.x * b.z,
			a.x * b.y - a.y * b.x
		};
	}
	static inline Vec3 V3Norm(Vec3 a)
	{
		const float len = sqrtf(V3Dot(a, a));
		return len > 1e-6f ? V3Mul(a, 1.0f / len) : V3(0.0f, 0.0f, 1.0f);
	}

	static Mat4 M4Identity()
	{
		Mat4 r = {};
		r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
		return r;
	}

	static Mat4 M4Mul(const Mat4& a, const Mat4& b)
	{
		Mat4 r = {};
		for (int c = 0; c < 4; ++c)
		{
			for (int row = 0; row < 4; ++row)
			{
				r.m[c * 4 + row] =
					a.m[0 * 4 + row] * b.m[c * 4 + 0] +
					a.m[1 * 4 + row] * b.m[c * 4 + 1] +
					a.m[2 * 4 + row] * b.m[c * 4 + 2] +
					a.m[3 * 4 + row] * b.m[c * 4 + 3];
			}
		}
		return r;
	}

	static Mat4 M4Translate(float x, float y, float z)
	{
		Mat4 r = M4Identity();
		r.m[12] = x; r.m[13] = y; r.m[14] = z;
		return r;
	}

	static Mat4 M4Scale(float x, float y, float z)
	{
		Mat4 r = {};
		r.m[0] = x; r.m[5] = y; r.m[10] = z; r.m[15] = 1.0f;
		return r;
	}

	static Mat4 M4RotX(float rad)
	{
		Mat4 r = M4Identity();
		const float c = cosf(rad), s = sinf(rad);
		r.m[5] = c;  r.m[6] = s;
		r.m[9] = -s; r.m[10] = c;
		return r;
	}

	static Mat4 M4RotY(float rad)
	{
		Mat4 r = M4Identity();
		const float c = cosf(rad), s = sinf(rad);
		r.m[0] = c; r.m[2] = -s;
		r.m[8] = s; r.m[10] = c;
		return r;
	}

	static Mat4 M4RotZ(float rad)
	{
		Mat4 r = M4Identity();
		const float c = cosf(rad), s = sinf(rad);
		r.m[0] = c;  r.m[1] = s;
		r.m[4] = -s; r.m[5] = c;
		return r;
	}

	static Mat4 M4TRS(float px, float py, float pz, float yawDeg, float sx, float sy, float sz)
	{
		const float c = cosf(yawDeg * DEG2RAD);
		const float s = sinf(yawDeg * DEG2RAD);
		Mat4 r = {};
		r.m[0] = c * sx;  r.m[1] = s * sx;  r.m[2] = 0.0f;
		r.m[4] = -s * sy; r.m[5] = c * sy;  r.m[6] = 0.0f;
		r.m[8] = 0.0f;    r.m[9] = 0.0f;    r.m[10] = sz;
		r.m[12] = px;     r.m[13] = py;     r.m[14] = pz;
		r.m[15] = 1.0f;
		return r;
	}

	static Mat4 M4LookAt(Vec3 eye, Vec3 target, Vec3 up)
	{
		const Vec3 f = V3Norm(V3Sub(target, eye));
		const Vec3 r = V3Norm(V3Cross(f, up));
		const Vec3 u = V3Cross(r, f);
		Mat4 m = M4Identity();
		m.m[0] = r.x;  m.m[4] = r.y;  m.m[8]  = r.z;  m.m[12] = -V3Dot(r, eye);
		m.m[1] = u.x;  m.m[5] = u.y;  m.m[9]  = u.z;  m.m[13] = -V3Dot(u, eye);
		m.m[2] = -f.x; m.m[6] = -f.y; m.m[10] = -f.z; m.m[14] = V3Dot(f, eye);
		return m;
	}

	static Mat4 M4Perspective(float fovYDeg, float aspect, float zNear, float zFar)
	{
		const float f = 1.0f / tanf(fovYDeg * 0.5f * DEG2RAD);
		Mat4 m = {};
		m.m[0] = f / aspect;
		m.m[5] = f;
		m.m[10] = (zFar + zNear) / (zNear - zFar);
		m.m[11] = -1.0f;
		m.m[14] = (2.0f * zFar * zNear) / (zNear - zFar);
		return m;
	}

	static Mat4 M4Ortho(float l, float r, float b, float t, float n, float f)
	{
		Mat4 m = M4Identity();
		m.m[0] = 2.0f / (r - l);
		m.m[5] = 2.0f / (t - b);
		m.m[10] = -2.0f / (f - n);
		m.m[12] = -(r + l) / (r - l);
		m.m[13] = -(t + b) / (t - b);
		m.m[14] = -(f + n) / (f - n);
		return m;
	}

	// ---- GLSL ES 3.00 Shaders ----

	static const char* kSkyVS = R"(#version 300 es
precision highp float;
out vec2 v_ndc;
void main() {
	vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
	v_ndc = p;
	gl_Position = vec4(p, 0.9999, 1.0);
})";

	static const char* kSkyFS = R"(#version 300 es
precision mediump float;
in vec2 v_ndc;
uniform vec3 u_sunDir;
uniform vec3 u_camForward;
uniform vec3 u_camRight;
uniform vec3 u_camUp;
uniform float u_tanHalfFov;
uniform float u_aspect;
out vec4 fragColor;
void main() {
	vec3 dir = normalize(u_camForward + v_ndc.x * u_aspect * u_tanHalfFov * u_camRight + v_ndc.y * u_tanHalfFov * u_camUp);
	float h = clamp(dir.z, 0.0, 1.0);
	vec3 horizon = vec3(0.76, 0.88, 0.98);
	vec3 midSky  = vec3(0.32, 0.62, 0.94);
	vec3 zenith  = vec3(0.14, 0.36, 0.78);
	vec3 col = mix(horizon, midSky, pow(h, 0.45));
	col = mix(col, zenith, smoothstep(0.28, 0.95, h));
	if (dir.z < 0.0) {
		col = mix(horizon, vec3(0.45, 0.54, 0.52), clamp(-dir.z * 4.0, 0.0, 1.0));
	}
	float sunAmt = max(dot(dir, normalize(u_sunDir)), 0.0);
	col += vec3(1.0, 0.92, 0.72) * pow(sunAmt, 24.0) * 0.45;
	col += vec3(1.0, 0.97, 0.88) * smoothstep(0.9975, 0.9994, sunAmt) * 1.4;
	fragColor = vec4(col, 1.0);
})";

	static const char* kStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
uniform mat4 u_model;
uniform mat4 u_vp;
uniform mat4 u_lightVP;
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
out vec4 v_lightPos;
void main() {
	vec4 wp = u_model * vec4(a_pos, 1.0);
	v_worldPos = wp.xyz;
	v_worldNorm = normalize(mat3(u_model) * a_norm);
	v_uv = a_uv;
	v_lightPos = u_lightVP * vec4(wp.xyz + v_worldNorm * 3.0, 1.0);
	gl_Position = u_vp * wp;
})";

	static const char* kSkinnedVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec4 a_joints;
layout(location = 3) in vec4 a_weights;
layout(location = 4) in vec2 a_uv;
uniform mat4 u_model;
uniform mat4 u_vp;
uniform mat4 u_lightVP;
uniform mat4 u_bones[16];
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
out vec4 v_lightPos;
void main() {
	ivec4 j = ivec4(a_joints);
	mat4 skin =
		u_bones[j.x] * a_weights.x +
		u_bones[j.y] * a_weights.y +
		u_bones[j.z] * a_weights.z +
		u_bones[j.w] * a_weights.w;
	vec4 lp = skin * vec4(a_pos, 1.0);
	vec3 ln = mat3(skin) * a_norm;
	vec4 wp = u_model * lp;
	v_worldPos = wp.xyz;
	v_worldNorm = normalize(mat3(u_model) * ln);
	v_uv = a_uv;
	v_lightPos = u_lightVP * vec4(wp.xyz + v_worldNorm * 3.0, 1.0);
	gl_Position = u_vp * wp;
})";

	static const char* kShadowStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
uniform mat4 u_model;
uniform mat4 u_lightVP;
void main() {
	gl_Position = u_lightVP * u_model * vec4(a_pos, 1.0);
})";

	static const char* kShadowSkinnedVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec4 a_joints;
layout(location = 3) in vec4 a_weights;
uniform mat4 u_model;
uniform mat4 u_lightVP;
uniform mat4 u_bones[16];
void main() {
	ivec4 j = ivec4(a_joints);
	mat4 skin =
		u_bones[j.x] * a_weights.x +
		u_bones[j.y] * a_weights.y +
		u_bones[j.z] * a_weights.z +
		u_bones[j.w] * a_weights.w;
	gl_Position = u_lightVP * u_model * (skin * vec4(a_pos, 1.0));
})";

	static const char* kShadowFS = R"(#version 300 es
precision mediump float;
void main() {}
)";

	static const char* kLitFS = R"(#version 300 es
precision highp float;
in vec3 v_worldPos;
in vec3 v_worldNorm;
in vec2 v_uv;
in vec4 v_lightPos;

uniform vec3 u_color;
uniform float u_roughness;
uniform int u_flags;
uniform vec3 u_camPos;
uniform vec3 u_sunDir;
uniform vec3 u_sunColor;
uniform vec3 u_skyColor;
uniform int u_shadowsEnabled;
uniform sampler2D u_shadowMap;

out vec4 fragColor;

float SampleShadowPCF(vec4 lp) {
	if (u_shadowsEnabled == 0) return 1.0;
	vec3 proj = lp.xyz / lp.w;
	proj = proj * 0.5 + 0.5;
	if (proj.x < 0.0 || proj.x > 1.0 || proj.y < 0.0 || proj.y > 1.0 || proj.z > 1.0) {
		return 1.0;
	}
	float bias = 0.0022;
	float texel = 1.0 / 1024.0;
	float sum = 0.0;
	sum += (proj.z - bias <= texture(u_shadowMap, proj.xy + vec2(-texel, -texel)).r) ? 1.0 : 0.0;
	sum += (proj.z - bias <= texture(u_shadowMap, proj.xy + vec2( texel, -texel)).r) ? 1.0 : 0.0;
	sum += (proj.z - bias <= texture(u_shadowMap, proj.xy + vec2(-texel,  texel)).r) ? 1.0 : 0.0;
	sum += (proj.z - bias <= texture(u_shadowMap, proj.xy + vec2( texel,  texel)).r) ? 1.0 : 0.0;
	return mix(0.28, 1.0, sum * 0.25);
}

vec3 AcesToneMap(vec3 x) {
	return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);
}

void main() {
	vec3 N = normalize(v_worldNorm);
	vec3 V = normalize(u_camPos - v_worldPos);
	vec3 L = normalize(u_sunDir);

	vec3 baseCol = u_color;

	// Stylized anime grass / plaza tiles
	if ((u_flags & 4) != 0) {
		vec2 cell = floor(v_worldPos.xy / 120.0);
		float chk = mod(cell.x + cell.y, 2.0);
		float radial = length(v_worldPos.xy);
		float ring = smoothstep(580.0, 620.0, radial) * (1.0 - smoothstep(820.0, 860.0, radial));
		baseCol = mix(baseCol * (0.86 + 0.14 * chk), vec3(0.76, 0.72, 0.62), ring * 0.75);
	}
	// Distant skyline illuminated window bands
	if ((u_flags & 8) != 0) {
		float bands = step(0.45, fract(v_worldPos.z / 38.0)) * step(0.35, fract((v_worldPos.x + v_worldPos.y) / 44.0));
		baseCol = mix(baseCol * 0.85, baseCol * 1.15 + vec3(0.06, 0.08, 0.12), bands * 0.55);
	}
	// Character stylized suit accent banding (chest/belt/boots contrast)
	if ((u_flags & 48) != 0) {
		float belt = smoothstep(88.0, 94.0, v_worldPos.z) * (1.0 - smoothstep(104.0, 110.0, v_worldPos.z));
		float boots = 1.0 - smoothstep(32.0, 44.0, v_worldPos.z);
		baseCol = mix(baseCol, vec3(0.14, 0.18, 0.26), max(belt * 0.75, boots * 0.65));
	}

	float ndl = max(dot(N, L), 0.0);
	float wrapped = clamp((dot(N, L) + 0.15) / 1.15, 0.0, 1.0);
	float shadow = SampleShadowPCF(v_lightPos);

	vec3 H = normalize(L + V);
	float specPow = mix(96.0, 18.0, clamp(u_roughness, 0.05, 1.0));
	float spec = pow(max(dot(N, H), 0.0), specPow) * mix(0.55, 0.06, u_roughness) * ndl * shadow;

	vec3 groundBounce = vec3(0.18, 0.24, 0.18);
	vec3 hemi = mix(groundBounce, u_skyColor * 0.68, N.z * 0.5 + 0.5) * 0.42;
	vec3 direct = u_sunColor * (wrapped * 0.92 * shadow);

	// Stylized anime Fresnel rim light on characters & hero props
	float rimMask = ((u_flags & 48) != 0) ? 0.48 : 0.12;
	float rim = pow(1.0 - max(dot(N, V), 0.0), 3.4) * rimMask * (0.30 + 0.70 * shadow);
	vec3 rimCol = mix(u_skyColor, u_sunColor, 0.45) * rim;

	vec3 lit = baseCol * (hemi + direct) + u_sunColor * spec + rimCol;

	// Emissive orbs / glowing physics spheres
	if ((u_flags & 2) != 0) {
		lit = baseCol * 0.95 + lit * 0.45;
	}

	// Distance aerial fog into sky horizon (kept light so foreground plaza stays rich & crisp)
	float dist = length(u_camPos - v_worldPos);
	float fog = clamp(1.0 - exp(-pow(max(0.0, dist - 450.0) * 0.00032, 1.6)), 0.0, 0.78);
	vec3 fogColor = vec3(0.68, 0.82, 0.95);
	lit = mix(lit, fogColor, fog);

	vec3 finalCol = pow(AcesToneMap(lit * 0.95), vec3(1.0 / 2.2));
	fragColor = vec4(finalCol, 1.0);
})";

	static const char* kParticleVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec4 a_posSize;
layout(location = 1) in vec4 a_color;
uniform mat4 u_vp;
uniform float u_pointScale;
out vec4 v_color;
void main() {
	vec4 clip = u_vp * vec4(a_posSize.xyz, 1.0);
	gl_Position = clip;
	gl_PointSize = clamp((a_posSize.w * u_pointScale) / max(clip.w, 1.0), 2.0, 64.0);
	v_color = a_color;
})";

	static const char* kParticleFS = R"(#version 300 es
precision mediump float;
in vec4 v_color;
out vec4 fragColor;
void main() {
	vec2 d = gl_PointCoord * 2.0 - 1.0;
	float r2 = dot(d, d);
	if (r2 > 1.0) discard;
	float soft = pow(1.0 - r2, 1.8);
	fragColor = vec4(v_color.rgb * (1.2 + 0.8 * soft), v_color.a * soft);
})";

	// ---- Runtime State ----

	struct GpuMesh
	{
		GLuint vao = 0;
		GLuint vbo = 0;
		GLuint ibo = 0;
		uint32_t indexCount = 0;
		uint32_t flags = 0;
	};

	struct EngineState
	{
		EMSCRIPTEN_WEBGL_CONTEXT_HANDLE glCtx = 0;
		int width = 800;
		int height = 600;
		bool initialized = false;
		bool paused = false;
		bool shadowsEnabled = true;
		bool hudVisible = true;

		GLuint progSky = 0;
		GLuint progStatic = 0;
		GLuint progSkinned = 0;
		GLuint progShadowStatic = 0;
		GLuint progShadowSkinned = 0;
		GLuint progParticle = 0;
		GLuint emptyVao = 0;

		GLuint shadowFbo = 0;
		GLuint shadowTex = 0;
		GLuint particleVao = 0;
		GLuint particleVbo = 0;

		NanoSceneHeader sceneHdr = {};
		GpuMesh meshes[MAX_MESHES];
		int meshCount = 0;
		NanoInstanceDesc instances[MAX_INSTANCES];
		int instanceCount = 0;
		int sphereMeshIndex = -1;

		// Dynamic side-module buffers (only populated when optional side-modules are enabled)
		NanoDynBody dynBodies[MAX_DYN_BODIES];
		int dynBodyCount = 0;
		NanoParticleVert particles[MAX_PARTICLES];
		int particleCount = 0;

		// Simulation / LowSpecBench state
		float elapsedTime = 0.0f;
		float orbitSpeed = 1.0f;
		float cameraRadius = 640.0f;
		float cameraHeight = 250.0f;
		float userYawOffset = 0.0f;
		float userPitchOffset = 0.0f;
		int currentAnim = NANO_ANIM_ATTACK;
		int heroAnim = NANO_ANIM_ATTACK;
		int npcAnim = NANO_ANIM_JOG;

		// Live metrics
		float smoothedFps = 60.0f;
		float avgMs = 16.67f;
		int lastDrawCalls = 0;
		int lastTriangles = 0;
		int frameAccumCount = 0;
		float frameAccumTime = 0.0f;
		char gpuRenderer[128] = "WebGL2";
		char activeModules[128] = "core";
	};

	static EngineState G;

	// ---- Skeleton Bind Pose & Procedural Keyframe Animator (14 Bones, UE Z-up cm) ----
	// Hierarchy: 0:Pelvis -> 1:Spine -> 2:Chest -> 3:Head, 4:UArmL->5:LArmL, 6:UArmR->7:LArmR
	//            0:Pelvis -> 8:ThighL->9:ShinL->10:FootL, 11:ThighR->12:ShinR->13:FootR
	static constexpr int kBoneParent[14] = {
		-1, 0, 1, 2,
		2, 4, 2, 6,
		0, 8, 9,
		0, 11, 12
	};

	static constexpr float kBoneBindPos[14][3] = {
		{ 0.0f,   0.0f,  92.0f }, // 0 Pelvis
		{ 0.0f,   0.0f, 110.0f }, // 1 Spine
		{ 0.0f,   0.0f, 134.0f }, // 2 Chest
		{ 0.0f,   0.0f, 156.0f }, // 3 Head
		{ 0.0f,  21.0f, 144.0f }, // 4 UpperArmL
		{ 0.0f,  23.0f, 116.0f }, // 5 LowerArmL
		{ 0.0f, -21.0f, 144.0f }, // 6 UpperArmR
		{ 0.0f, -23.0f, 116.0f }, // 7 LowerArmR
		{ 0.0f,  11.0f,  88.0f }, // 8 ThighL
		{ 0.0f,  11.0f,  46.0f }, // 9 ShinL
		{ 0.0f,  11.0f,   8.0f }, // 10 FootL
		{ 0.0f, -11.0f,  88.0f }, // 11 ThighR
		{ 0.0f, -11.0f,  46.0f }, // 12 ShinR
		{ 0.0f, -11.0f,   8.0f }, // 13 FootR
	};

	static void EvaluateSkeleton(int clip, float t, Mat4 outSkin[NANO_MAX_BONES])
	{
		float rx[14] = {}, ry[14] = {}, rz[14] = {};
		float pelvisDz = 0.0f;
		float pelvisDx = 0.0f;

		if (clip == NANO_ANIM_ATTACK)
		{
			const float w = t * 4.2f;
			const float swing = sinf(w);
			const float combo = sinf(w * 0.5f);
			pelvisDz = -6.0f + 5.0f * fabsf(swing);
			pelvisDx = 12.0f * swing;
			rz[0] = 0.35f * swing;
			rz[1] = 0.30f * swing;
			rz[2] = 0.45f * swing + 0.2f * combo;
			ry[1] = 0.14f + 0.10f * swing;
			rz[3] = -0.55f * swing; // Head tracks forward
			// Right sword/strike arm big diagonal slash
			ry[6] = -1.25f - 0.85f * swing;
			rx[6] = -0.35f + 0.55f * cosf(w);
			rz[6] = 0.65f * swing;
			ry[7] = -0.65f - 0.35f * cosf(w);
			// Left guard/balance arm
			ry[4] = -0.55f + 0.45f * swing;
			rx[4] = 0.42f;
			ry[5] = -0.95f;
			// Wide athletic stance
			ry[8]  = -0.32f - 0.18f * swing;
			ry[9]  =  0.42f + 0.15f * swing;
			ry[11] =  0.28f - 0.18f * swing;
			ry[12] =  0.34f - 0.12f * swing;
		}
		else if (clip == NANO_ANIM_JOG)
		{
			const float w = t * 7.8f;
			const float s = sinf(w);
			const float c = cosf(w);
			pelvisDz = -3.0f + 6.5f * fabsf(s);
			rz[0] = 0.14f * s;
			ry[1] = 0.16f; // Forward athletic lean
			rz[2] = -0.22f * s;
			rz[3] = 0.08f * s;
			// Opposite arm swing
			ry[4] =  0.75f * s;
			ry[5] = -1.05f - 0.25f * c;
			ry[6] = -0.75f * s;
			ry[7] = -1.05f + 0.25f * c;
			// Running legs (thigh + knee fold)
			ry[8]  = -0.78f * s;
			ry[9]  =  0.15f + 0.85f * fmaxf(0.0f,  c);
			ry[11] =  0.78f * s;
			ry[12] =  0.15f + 0.85f * fmaxf(0.0f, -c);
		}
		else // NANO_ANIM_IDLE
		{
			const float b = sinf(t * 2.1f);
			const float sway = sinf(t * 0.95f);
			pelvisDz = 1.5f * b;
			rz[0] = 0.06f * sway;
			ry[2] = -0.05f * b;
			rz[3] = 0.18f * sinf(t * 0.7f);
			rx[4] = 0.14f + 0.04f * b;
			ry[4] = 0.08f * sway;
			ry[5] = -0.24f;
			rx[6] = -0.14f - 0.04f * b;
			ry[6] = -0.08f * sway;
			ry[7] = -0.24f;
			ry[8] = -0.04f; ry[9] = 0.08f;
			ry[11] = 0.04f; ry[12] = 0.08f;
		}

		Mat4 world[14];
		for (int i = 0; i < 14; ++i)
		{
			const int p = kBoneParent[i];
			float ox = kBoneBindPos[i][0];
			float oy = kBoneBindPos[i][1];
			float oz = kBoneBindPos[i][2];
			if (p >= 0)
			{
				ox -= kBoneBindPos[p][0];
				oy -= kBoneBindPos[p][1];
				oz -= kBoneBindPos[p][2];
			}
			else
			{
				ox += pelvisDx;
				oz += pelvisDz;
			}
			Mat4 local = M4Translate(ox, oy, oz);
			if (rz[i] != 0.0f) local = M4Mul(local, M4RotZ(rz[i]));
			if (ry[i] != 0.0f) local = M4Mul(local, M4RotY(ry[i]));
			if (rx[i] != 0.0f) local = M4Mul(local, M4RotX(rx[i]));
			world[i] = (p >= 0) ? M4Mul(world[p], local) : local;
			outSkin[i] = M4Mul(world[i], M4Translate(-kBoneBindPos[i][0], -kBoneBindPos[i][1], -kBoneBindPos[i][2]));
		}
		outSkin[14] = M4Identity();
		outSkin[15] = M4Identity();
	}

	static GLuint CompileShader(GLenum type, const char* src)
	{
		GLuint s = glCreateShader(type);
		glShaderSource(s, 1, &src, nullptr);
		glCompileShader(s);
		return s;
	}

	static GLuint LinkProgram(const char* vsSrc, const char* fsSrc)
	{
		GLuint vs = CompileShader(GL_VERTEX_SHADER, vsSrc);
		GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fsSrc);
		GLuint p = glCreateProgram();
		glAttachShader(p, vs);
		glAttachShader(p, fs);
		glLinkProgram(p);
		glDeleteShader(vs);
		glDeleteShader(fs);
		return p;
	}

	static void SetupShadowMap()
	{
		glGenFramebuffers(1, &G.shadowFbo);
		glGenTextures(1, &G.shadowTex);
		glBindTexture(GL_TEXTURE_2D, G.shadowTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, SHADOW_RES, SHADOW_RES, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindFramebuffer(GL_FRAMEBUFFER, G.shadowFbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, G.shadowTex, 0);
		GLenum none = GL_NONE;
		glDrawBuffers(1, &none);
		glReadBuffer(GL_NONE);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}

	static void SetupParticleBuffer()
	{
		glGenVertexArrays(1, &G.particleVao);
		glGenBuffers(1, &G.particleVbo);
		glBindVertexArray(G.particleVao);
		glBindBuffer(GL_ARRAY_BUFFER, G.particleVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(NanoParticleVert) * MAX_PARTICLES, nullptr, GL_DYNAMIC_DRAW);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(NanoParticleVert), (void*)0);
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(NanoParticleVert), (void*)16);
		glBindVertexArray(0);
	}

	static inline bool StrEqI(const char* a, const char* b)
	{
		if (!a || !b) return false;
		while (*a && *b)
		{
			char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
			char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
			if (ca != cb) return false;
			++a; ++b;
		}
		return *a == 0 && *b == 0;
	}

	// Tiny zero-stdio integer/fixed-point serializer (saves ~20 KB vs snprintf!)
	struct JsonBuf
	{
		char data[512];
		int len = 0;

		void AddStr(const char* s)
		{
			while (*s && len < (int)sizeof(data) - 1) data[len++] = *s++;
			data[len] = 0;
		}
		void AddEscaped(const char* s)
		{
			AddStr("\"");
			while (*s && len < (int)sizeof(data) - 2)
			{
				char c = *s++;
				if (c == '"' || c == '\\') data[len++] = '\\';
				if (c >= 32) data[len++] = c;
			}
			AddStr("\"");
		}
		void AddInt(int v)
		{
			char tmp[16];
			int n = 0;
			if (v < 0) { AddStr("-"); v = -v; }
			if (v == 0) { AddStr("0"); return; }
			while (v > 0 && n < 15) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
			while (n > 0 && len < (int)sizeof(data) - 1) data[len++] = tmp[--n];
			data[len] = 0;
		}
		void AddFixed(float v, int decimals)
		{
			if (v < 0.0f) { AddStr("-"); v = -v; }
			int scale = (decimals == 2) ? 100 : 10;
			int scaled = (int)(v * (float)scale + 0.5f);
			AddInt(scaled / scale);
			if (decimals > 0)
			{
				AddStr(".");
				int frac = scaled % scale;
				if (decimals == 2 && frac < 10) AddStr("0");
				AddInt(frac);
			}
		}
	};

	static const char* AnimName(int anim)
	{
		if (anim == NANO_ANIM_JOG) return "jog";
		if (anim == NANO_ANIM_IDLE) return "idle";
		return "attack";
	}
}

// JS callback emitting UnrealEmbed host messages (bracket notation survives Closure Compiler!)
EM_JS(void, NanoJS_EmitToHost, (const char* targetPtr, const char* methodPtr, const char* payloadPtr), {
	var target = UTF8ToString(targetPtr);
	var method = UTF8ToString(methodPtr);
	var payload = UTF8ToString(payloadPtr);
	if (typeof globalThis !== "undefined" && typeof globalThis["__nanoEmitToHost"] === "function") {
		globalThis["__nanoEmitToHost"](target, method, payload);
	}
});

static void EmitStateChanged()
{
	JsonBuf b;
	b.AddStr("{\"animation\":\""); b.AddStr(AnimName(G.heroAnim));
	b.AddStr("\",\"orbitSpeed\":"); b.AddFixed(G.orbitSpeed, 2);
	b.AddStr(",\"cameraRadius\":"); b.AddInt((int)(G.cameraRadius + 0.5f));
	b.AddStr(",\"shadows\":"); b.AddStr(G.shadowsEnabled ? "true" : "false");
	b.AddStr("}");
	NanoJS_EmitToHost("LowSpecBench", "stateChanged", b.data);
}

static void BuildMetricsJson(JsonBuf& b)
{
	b.AddStr("{\"fps\":"); b.AddFixed(G.smoothedFps, 1);
	b.AddStr(",\"avgMs\":"); b.AddFixed(G.avgMs, 2);
	b.AddStr(",\"resX\":"); b.AddInt(G.width);
	b.AddStr(",\"resY\":"); b.AddInt(G.height);
	b.AddStr(",\"rhi\":\"WebGL2-Nano\"");
	b.AddStr(",\"gpu\":"); b.AddEscaped(G.gpuRenderer);
	b.AddStr(",\"drawCalls\":"); b.AddInt(G.lastDrawCalls);
	b.AddStr(",\"triangles\":"); b.AddInt(G.lastTriangles);
	b.AddStr(",\"uObjects\":0");
	b.AddStr(",\"modules\":"); b.AddEscaped(G.activeModules);
	b.AddStr(",\"dynBodies\":"); b.AddInt(G.dynBodyCount);
	b.AddStr(",\"particles\":"); b.AddInt(G.particleCount);
	b.AddStr("}");
}

extern "C"
{
	EMSCRIPTEN_KEEPALIVE int nano_init(const char* canvasSelector, int width, int height, const char* activeModulesCsv)
	{
		G.width = width > 0 ? width : 800;
		G.height = height > 0 ? height : 600;
		if (activeModulesCsv && *activeModulesCsv)
		{
			int i = 0;
			while (activeModulesCsv[i] && i < 126) { G.activeModules[i] = activeModulesCsv[i]; ++i; }
			G.activeModules[i] = 0;
		}

		EmscriptenWebGLContextAttributes attrs;
		emscripten_webgl_init_context_attributes(&attrs);
		attrs.majorVersion = 2;
		attrs.minorVersion = 0;
		attrs.alpha = EM_FALSE;
		attrs.depth = EM_TRUE;
		attrs.stencil = EM_FALSE;
		attrs.antialias = EM_TRUE;
		attrs.powerPreference = EM_WEBGL_POWER_PREFERENCE_DEFAULT;
		attrs.preserveDrawingBuffer = EM_FALSE;

		G.glCtx = emscripten_webgl_create_context(canvasSelector, &attrs);
		if (G.glCtx <= 0)
		{
			return -1;
		}
		emscripten_webgl_make_context_current(G.glCtx);

		const char* renderer = (const char*)glGetString(GL_RENDERER);
		if (renderer && *renderer)
		{
			int i = 0;
			while (renderer[i] && i < 126) { G.gpuRenderer[i] = renderer[i]; ++i; }
			G.gpuRenderer[i] = 0;
		}

		glGenVertexArrays(1, &G.emptyVao);
		G.progSky = LinkProgram(kSkyVS, kSkyFS);
		G.progStatic = LinkProgram(kStaticVS, kLitFS);
		G.progSkinned = LinkProgram(kSkinnedVS, kLitFS);
		G.progShadowStatic = LinkProgram(kShadowStaticVS, kShadowFS);
		G.progShadowSkinned = LinkProgram(kShadowSkinnedVS, kShadowFS);
		G.progParticle = LinkProgram(kParticleVS, kParticleFS);

		SetupShadowMap();
		SetupParticleBuffer();

		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_LEQUAL);
		glEnable(GL_CULL_FACE);
		glCullFace(GL_BACK);

		G.initialized = true;
		return 0;
	}

	EMSCRIPTEN_KEEPALIVE int nano_load_scene(const uint8_t* data, int byteLen)
	{
		if (!G.initialized || !data || byteLen < (int)sizeof(NanoSceneHeader)) return -1;
		int offset = 0;
		memcpy(&G.sceneHdr, data + offset, sizeof(NanoSceneHeader));
		offset += sizeof(NanoSceneHeader);
		if (G.sceneHdr.magic != NANO_SCENE_MAGIC || G.sceneHdr.version != NANO_SCENE_VERSION) return -2;

		G.cameraRadius = G.sceneHdr.cameraRadius;
		G.cameraHeight = G.sceneHdr.cameraHeight;
		G.meshCount = (int)G.sceneHdr.meshCount;
		if (G.meshCount > MAX_MESHES) G.meshCount = MAX_MESHES;
		G.sphereMeshIndex = -1;

		for (int m = 0; m < G.meshCount; ++m)
		{
			if (offset + (int)sizeof(NanoMeshHeader) > byteLen) return -3;
			NanoMeshHeader mh;
			memcpy(&mh, data + offset, sizeof(NanoMeshHeader));
			offset += sizeof(NanoMeshHeader);

			const int vertStride = (mh.flags == NANO_MESH_SKINNED) ? (int)sizeof(NanoSkinnedVertex) : (int)sizeof(NanoStaticVertex);
			const int vbBytes = (int)mh.vertexCount * vertStride;
			const int ibBytes = (int)mh.indexCount * (int)sizeof(uint16_t);
			if (offset + vbBytes + ibBytes > byteLen) return -4;

			GpuMesh& gm = G.meshes[m];
			gm.flags = mh.flags;
			gm.indexCount = mh.indexCount;

			glGenVertexArrays(1, &gm.vao);
			glGenBuffers(1, &gm.vbo);
			glGenBuffers(1, &gm.ibo);
			glBindVertexArray(gm.vao);

			glBindBuffer(GL_ARRAY_BUFFER, gm.vbo);
			glBufferData(GL_ARRAY_BUFFER, vbBytes, data + offset, GL_STATIC_DRAW);
			offset += vbBytes;

			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gm.ibo);
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, ibBytes, data + offset, GL_STATIC_DRAW);
			offset += ibBytes;

			if (mh.flags == NANO_MESH_SKINNED)
			{
				glEnableVertexAttribArray(0);
				glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, vertStride, (void*)0);
				glEnableVertexAttribArray(1);
				glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, vertStride, (void*)12);
				glEnableVertexAttribArray(2);
				glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, vertStride, (void*)24);
				glEnableVertexAttribArray(3);
				glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, vertStride, (void*)28);
				glEnableVertexAttribArray(4);
				glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, vertStride, (void*)32);
			}
			else
			{
				glEnableVertexAttribArray(0);
				glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, vertStride, (void*)0);
				glEnableVertexAttribArray(1);
				glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, vertStride, (void*)12);
				glEnableVertexAttribArray(2);
				glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, vertStride, (void*)24);
			}
			glBindVertexArray(0);
		}

		// Mesh 2 by convention in LowSpecBench scene is unit sphere (used by optional physics side-module)
		if (G.meshCount >= 3) G.sphereMeshIndex = 2;

		G.instanceCount = (int)G.sceneHdr.instanceCount;
		if (G.instanceCount > MAX_INSTANCES) G.instanceCount = MAX_INSTANCES;
		const int instBytes = G.instanceCount * (int)sizeof(NanoInstanceDesc);
		if (offset + instBytes > byteLen) return -5;
		memcpy(G.instances, data + offset, instBytes);
		return G.instanceCount;
	}

	EMSCRIPTEN_KEEPALIVE void nano_resize(int width, int height)
	{
		if (width > 0 && height > 0)
		{
			G.width = width;
			G.height = height;
		}
	}

	EMSCRIPTEN_KEEPALIVE void nano_pointer_drag(float dx, float dy)
	{
		G.userYawOffset -= dx * 0.006f;
		G.userPitchOffset += dy * 1.4f;
		if (G.userPitchOffset < -120.0f) G.userPitchOffset = -120.0f;
		if (G.userPitchOffset > 280.0f) G.userPitchOffset = 280.0f;
	}

	// Hook called ONLY when optional nano_physics.wasm is active
	EMSCRIPTEN_KEEPALIVE void nano_set_physics_instances(const NanoDynBody* bodies, int count)
	{
		if (count < 0) count = 0;
		if (count > MAX_DYN_BODIES) count = MAX_DYN_BODIES;
		G.dynBodyCount = count;
		if (count > 0 && bodies)
		{
			memcpy(G.dynBodies, bodies, sizeof(NanoDynBody) * count);
		}
	}

	// Hook called ONLY when optional nano_particles.wasm is active
	EMSCRIPTEN_KEEPALIVE void nano_set_particle_buffer(const NanoParticleVert* verts, int count)
	{
		if (count < 0) count = 0;
		if (count > MAX_PARTICLES) count = MAX_PARTICLES;
		G.particleCount = count;
		if (count > 0 && verts)
		{
			memcpy(G.particles, verts, sizeof(NanoParticleVert) * count);
		}
	}

	// Hook for optional nano_net.wasm to read live actor transforms without bloating core
	EMSCRIPTEN_KEEPALIVE int nano_get_actor_pose(int index, float* outXYZYawAnim)
	{
		if (index < 0 || index >= G.instanceCount || !outXYZYawAnim) return 0;
		const NanoInstanceDesc& inst = G.instances[index];
		if ((inst.flags & (NANO_INST_HERO | NANO_INST_NPC)) == 0) return 0;
		float px = inst.pos[0], py = inst.pos[1], pz = inst.pos[2], yaw = inst.rotYawDeg;
		if (inst.orbitRadius > 0.0f)
		{
			const float ang = inst.orbitBaseAngle + G.elapsedTime * inst.orbitSpeed;
			px = cosf(ang) * inst.orbitRadius;
			py = sinf(ang) * inst.orbitRadius;
			yaw = ang * (180.0f / PI_F) + 90.0f;
		}
		outXYZYawAnim[0] = px;
		outXYZYawAnim[1] = py;
		outXYZYawAnim[2] = pz;
		outXYZYawAnim[3] = yaw;
		outXYZYawAnim[4] = (float)((inst.flags & NANO_INST_HERO) ? G.heroAnim : G.npcAnim);
		return 1;
	}

	EMSCRIPTEN_KEEPALIVE void nano_dispatch_embed(const char* target, const char* method, const char* payload)
	{
		if (StrEqI(target, "__embed"))
		{
			if (StrEqI(method, "ping"))
			{
				NanoJS_EmitToHost("__embed", "pong", "{\"runtime\":\"UnrealNanoWeb\",\"wasm32\":true}");
			}
			else if (StrEqI(method, "getMetrics"))
			{
				JsonBuf b;
				BuildMetricsJson(b);
				NanoJS_EmitToHost("__embed", "metrics", b.data);
			}
			else if (StrEqI(method, "trimMemory"))
			{
				G.dynBodyCount = 0;
				G.particleCount = 0;
				glFlush();
				NanoJS_EmitToHost("__embed", "trimmed", "{\"status\":\"ok\",\"freedCaches\":true}");
			}
			else if (StrEqI(method, "setPause"))
			{
				G.paused = StrEqI(payload, "true") || StrEqI(payload, "1");
				NanoJS_EmitToHost("__embed", "paused", G.paused ? "{\"paused\":true}" : "{\"paused\":false}");
			}
			return;
		}

		if (StrEqI(target, "LowSpecBench"))
		{
			if (StrEqI(method, "setAnimation"))
			{
				if (StrEqI(payload, "attack")) { G.heroAnim = G.npcAnim = NANO_ANIM_ATTACK; }
				else if (StrEqI(payload, "jog")) { G.heroAnim = G.npcAnim = NANO_ANIM_JOG; }
				else if (StrEqI(payload, "idle")) { G.heroAnim = G.npcAnim = NANO_ANIM_IDLE; }
				else
				{
					NanoJS_EmitToHost("LowSpecBench", "error", "{\"method\":\"setAnimation\",\"error\":\"unknown_animation\"}");
					return;
				}
				EmitStateChanged();
			}
			else if (StrEqI(method, "setCameraZoom"))
			{
				if (StrEqI(payload, "close")) { G.cameraRadius = 320.0f; G.cameraHeight = 165.0f; }
				else if (StrEqI(payload, "far")) { G.cameraRadius = 920.0f; G.cameraHeight = 360.0f; }
				else { G.cameraRadius = 640.0f; G.cameraHeight = 250.0f; }
				EmitStateChanged();
			}
			else if (StrEqI(method, "setOrbitSpeed"))
			{
				float s = (float)atof(payload ? payload : "1.0");
				if (s < 0.0f) s = 0.0f;
				if (s > 3.0f) s = 3.0f;
				G.orbitSpeed = s;
				EmitStateChanged();
			}
			else if (StrEqI(method, "setShadows"))
			{
				G.shadowsEnabled = StrEqI(payload, "true") || StrEqI(payload, "1");
				EmitStateChanged();
			}
			else if (StrEqI(method, "setHudVisible"))
			{
				G.hudVisible = StrEqI(payload, "true") || StrEqI(payload, "1");
			}
		}
	}

	EMSCRIPTEN_KEEPALIVE void nano_frame(float dt)
	{
		if (!G.initialized) return;
		if (dt <= 0.0f) dt = 1.0f / 60.0f;
		if (dt > 0.1f) dt = 0.1f;

		G.frameAccumCount++;
		G.frameAccumTime += dt;
		if (G.frameAccumTime >= 0.5f)
		{
			G.avgMs = (G.frameAccumTime * 1000.0f) / (float)G.frameAccumCount;
			G.smoothedFps = 1000.0f / (G.avgMs > 0.01f ? G.avgMs : 0.01f);
			G.frameAccumCount = 0;
			G.frameAccumTime = 0.0f;
		}

		if (G.paused) return;
		G.elapsedTime += dt * G.orbitSpeed;

		// Compute camera (matches LowSpecBenchActor::Tick + touch drag offset)
		const float camAng = G.elapsedTime * 0.35f + G.userYawOffset;
		const float camZ = fmaxf(45.0f, G.cameraHeight + sinf(G.elapsedTime * 0.5f) * 35.0f + G.userPitchOffset);
		const Vec3 camPos = V3(cosf(camAng) * G.cameraRadius, sinf(camAng) * G.cameraRadius, camZ);
		const Vec3 target = V3(0.0f, 0.0f, G.sceneHdr.cameraLookZ > 0.0f ? G.sceneHdr.cameraLookZ : 110.0f);
		const Vec3 up = V3(0.0f, 0.0f, 1.0f);
		const float aspect = (float)G.width / (float)(G.height > 0 ? G.height : 1);
		const float fovY = 58.0f;
		const Mat4 view = M4LookAt(camPos, target, up);
		const Mat4 proj = M4Perspective(fovY, aspect, 10.0f, 9000.0f);
		const Mat4 vp = M4Mul(proj, view);

		const Vec3 sunDir = V3Norm(V3(G.sceneHdr.sunDir[0], G.sceneHdr.sunDir[1], G.sceneHdr.sunDir[2]));
		const Mat4 lightView = M4LookAt(V3Mul(sunDir, 1500.0f), V3(0.0f, 0.0f, 80.0f), up);
		const Mat4 lightProj = M4Ortho(-960.0f, 960.0f, -960.0f, 960.0f, 100.0f, 3400.0f);
		const Mat4 lightVP = M4Mul(lightProj, lightView);

		// Precompute skin palettes (Hero + 5 staggered-phase NPCs)
		Mat4 heroBones[NANO_MAX_BONES];
		EvaluateSkeleton(G.heroAnim, G.elapsedTime, heroBones);

		int drawCalls = 0;
		int triangles = 0;

		// ---- PASS 0: 1-Cascade Shadow Map ----
		if (G.shadowsEnabled)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, G.shadowFbo);
			glViewport(0, 0, SHADOW_RES, SHADOW_RES);
			glClear(GL_DEPTH_BUFFER_BIT);
			glEnable(GL_POLYGON_OFFSET_FILL);
			glPolygonOffset(1.8f, 2.5f);

			glUseProgram(G.progShadowStatic);
			GLint uLightVP_S = glGetUniformLocation(G.progShadowStatic, "u_lightVP");
			GLint uModel_S = glGetUniformLocation(G.progShadowStatic, "u_model");
			glUniformMatrix4fv(uLightVP_S, 1, GL_FALSE, lightVP.m);

			for (int i = 0; i < G.instanceCount; ++i)
			{
				const NanoInstanceDesc& inst = G.instances[i];
				if ((inst.flags & NANO_INST_CAST_SHADOW) == 0) continue;
				const GpuMesh& gm = G.meshes[inst.meshIndex];
				if (gm.flags == NANO_MESH_SKINNED) continue;
				Mat4 model = M4TRS(inst.pos[0], inst.pos[1], inst.pos[2], inst.rotYawDeg, inst.scale[0], inst.scale[1], inst.scale[2]);
				glUniformMatrix4fv(uModel_S, 1, GL_FALSE, model.m);
				glBindVertexArray(gm.vao);
				glDrawElements(GL_TRIANGLES, gm.indexCount, GL_UNSIGNED_SHORT, 0);
				drawCalls++; triangles += (int)(gm.indexCount / 3);
			}

			// Optional physics bodies shadow casters
			if (G.dynBodyCount > 0 && G.sphereMeshIndex >= 0)
			{
				const GpuMesh& sp = G.meshes[G.sphereMeshIndex];
				glBindVertexArray(sp.vao);
				for (int i = 0; i < G.dynBodyCount; ++i)
				{
					const NanoDynBody& b = G.dynBodies[i];
					const float s = b.radius / 50.0f;
					Mat4 model = M4TRS(b.px, b.py, b.pz, 0.0f, s, s, s);
					glUniformMatrix4fv(uModel_S, 1, GL_FALSE, model.m);
					glDrawElements(GL_TRIANGLES, sp.indexCount, GL_UNSIGNED_SHORT, 0);
					drawCalls++; triangles += (int)(sp.indexCount / 3);
				}
			}

			// Skinned characters shadow casters
			glUseProgram(G.progShadowSkinned);
			GLint uLightVP_Sk = glGetUniformLocation(G.progShadowSkinned, "u_lightVP");
			GLint uModel_Sk = glGetUniformLocation(G.progShadowSkinned, "u_model");
			GLint uBones_Sk = glGetUniformLocation(G.progShadowSkinned, "u_bones");
			glUniformMatrix4fv(uLightVP_Sk, 1, GL_FALSE, lightVP.m);

			int npcIdx = 0;
			for (int i = 0; i < G.instanceCount; ++i)
			{
				const NanoInstanceDesc& inst = G.instances[i];
				if ((inst.flags & NANO_INST_CAST_SHADOW) == 0) continue;
				const GpuMesh& gm = G.meshes[inst.meshIndex];
				if (gm.flags != NANO_MESH_SKINNED) continue;

				float px = inst.pos[0], py = inst.pos[1], pz = inst.pos[2], yaw = inst.rotYawDeg;
				Mat4 bones[NANO_MAX_BONES];
				if (inst.flags & NANO_INST_HERO)
				{
					memcpy(bones, heroBones, sizeof(bones));
				}
				else
				{
					const float ang = inst.orbitBaseAngle + G.elapsedTime * inst.orbitSpeed;
					px = cosf(ang) * inst.orbitRadius;
					py = sinf(ang) * inst.orbitRadius;
					yaw = ang * (180.0f / PI_F) + 90.0f;
					EvaluateSkeleton(G.npcAnim, G.elapsedTime + (float)npcIdx * 0.45f, bones);
					npcIdx++;
				}
				Mat4 model = M4TRS(px, py, pz, yaw, inst.scale[0], inst.scale[1], inst.scale[2]);
				glUniformMatrix4fv(uModel_Sk, 1, GL_FALSE, model.m);
				glUniformMatrix4fv(uBones_Sk, NANO_MAX_BONES, GL_FALSE, bones[0].m);
				glBindVertexArray(gm.vao);
				glDrawElements(GL_TRIANGLES, gm.indexCount, GL_UNSIGNED_SHORT, 0);
				drawCalls++; triangles += (int)(gm.indexCount / 3);
			}
			glDisable(GL_POLYGON_OFFSET_FILL);
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
		}

		// ---- PASS 1: Stylized Anime Sky Dome ----
		glViewport(0, 0, G.width, G.height);
		glClear(GL_DEPTH_BUFFER_BIT);
		glDepthMask(GL_FALSE);
		glDisable(GL_CULL_FACE);
		{
			const Vec3 camFwd = V3Norm(V3Sub(target, camPos));
			const Vec3 camRight = V3Norm(V3Cross(camFwd, up));
			const Vec3 camUp = V3Cross(camRight, camFwd);
			glUseProgram(G.progSky);
			glUniform3f(glGetUniformLocation(G.progSky, "u_sunDir"), sunDir.x, sunDir.y, sunDir.z);
			glUniform3f(glGetUniformLocation(G.progSky, "u_camForward"), camFwd.x, camFwd.y, camFwd.z);
			glUniform3f(glGetUniformLocation(G.progSky, "u_camRight"), camRight.x, camRight.y, camRight.z);
			glUniform3f(glGetUniformLocation(G.progSky, "u_camUp"), camUp.x, camUp.y, camUp.z);
			glUniform1f(glGetUniformLocation(G.progSky, "u_tanHalfFov"), tanf(fovY * 0.5f * DEG2RAD));
			glUniform1f(glGetUniformLocation(G.progSky, "u_aspect"), aspect);
			glBindVertexArray(G.emptyVao);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			drawCalls++; triangles += 1;
		}
		glDepthMask(GL_TRUE);
		glEnable(GL_CULL_FACE);

		// Bind shadow map to unit 0
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, G.shadowTex);

		// ---- PASS 2A: Static Lit Meshes ----
		glUseProgram(G.progStatic);
		glUniformMatrix4fv(glGetUniformLocation(G.progStatic, "u_vp"), 1, GL_FALSE, vp.m);
		glUniformMatrix4fv(glGetUniformLocation(G.progStatic, "u_lightVP"), 1, GL_FALSE, lightVP.m);
		glUniform3f(glGetUniformLocation(G.progStatic, "u_camPos"), camPos.x, camPos.y, camPos.z);
		glUniform3f(glGetUniformLocation(G.progStatic, "u_sunDir"), sunDir.x, sunDir.y, sunDir.z);
		glUniform3f(glGetUniformLocation(G.progStatic, "u_sunColor"),
			G.sceneHdr.sunColor[0], G.sceneHdr.sunColor[1], G.sceneHdr.sunColor[2]);
		glUniform3f(glGetUniformLocation(G.progStatic, "u_skyColor"),
			G.sceneHdr.skyColor[0], G.sceneHdr.skyColor[1], G.sceneHdr.skyColor[2]);
		glUniform1i(glGetUniformLocation(G.progStatic, "u_shadowsEnabled"), G.shadowsEnabled ? 1 : 0);
		glUniform1i(glGetUniformLocation(G.progStatic, "u_shadowMap"), 0);

		GLint uModel = glGetUniformLocation(G.progStatic, "u_model");
		GLint uColor = glGetUniformLocation(G.progStatic, "u_color");
		GLint uRough = glGetUniformLocation(G.progStatic, "u_roughness");
		GLint uFlags = glGetUniformLocation(G.progStatic, "u_flags");

		for (int i = 0; i < G.instanceCount; ++i)
		{
			const NanoInstanceDesc& inst = G.instances[i];
			const GpuMesh& gm = G.meshes[inst.meshIndex];
			if (gm.flags == NANO_MESH_SKINNED) continue;
			Mat4 model = M4TRS(inst.pos[0], inst.pos[1], inst.pos[2], inst.rotYawDeg, inst.scale[0], inst.scale[1], inst.scale[2]);
			glUniformMatrix4fv(uModel, 1, GL_FALSE, model.m);
			glUniform3f(uColor, inst.color[0], inst.color[1], inst.color[2]);
			glUniform1f(uRough, inst.roughness);
			glUniform1i(uFlags, (int)inst.flags);
			glBindVertexArray(gm.vao);
			glDrawElements(GL_TRIANGLES, gm.indexCount, GL_UNSIGNED_SHORT, 0);
			drawCalls++; triangles += (int)(gm.indexCount / 3);
		}

		// ---- PASS 2B: Optional Chaos-Lite Dynamic Physics Bodies ----
		if (G.dynBodyCount > 0 && G.sphereMeshIndex >= 0)
		{
			const GpuMesh& sp = G.meshes[G.sphereMeshIndex];
			glBindVertexArray(sp.vao);
			for (int i = 0; i < G.dynBodyCount; ++i)
			{
				const NanoDynBody& b = G.dynBodies[i];
				const float s = b.radius / 50.0f;
				Mat4 model = M4TRS(b.px, b.py, b.pz, 0.0f, s, s, s);
				glUniformMatrix4fv(uModel, 1, GL_FALSE, model.m);
				glUniform3f(uColor, b.r, b.g, b.b);
				glUniform1f(uRough, 0.2f);
				glUniform1i(uFlags, NANO_INST_EMISSIVE);
				glDrawElements(GL_TRIANGLES, sp.indexCount, GL_UNSIGNED_SHORT, 0);
				drawCalls++; triangles += (int)(sp.indexCount / 3);
			}
		}

		// ---- PASS 2C: GPU-Skinned Animated Characters (1 Hero + 5 Orbiting NPCs) ----
		glUseProgram(G.progSkinned);
		glUniformMatrix4fv(glGetUniformLocation(G.progSkinned, "u_vp"), 1, GL_FALSE, vp.m);
		glUniformMatrix4fv(glGetUniformLocation(G.progSkinned, "u_lightVP"), 1, GL_FALSE, lightVP.m);
		glUniform3f(glGetUniformLocation(G.progSkinned, "u_camPos"), camPos.x, camPos.y, camPos.z);
		glUniform3f(glGetUniformLocation(G.progSkinned, "u_sunDir"), sunDir.x, sunDir.y, sunDir.z);
		glUniform3f(glGetUniformLocation(G.progSkinned, "u_sunColor"),
			G.sceneHdr.sunColor[0], G.sceneHdr.sunColor[1], G.sceneHdr.sunColor[2]);
		glUniform3f(glGetUniformLocation(G.progSkinned, "u_skyColor"),
			G.sceneHdr.skyColor[0], G.sceneHdr.skyColor[1], G.sceneHdr.skyColor[2]);
		glUniform1i(glGetUniformLocation(G.progSkinned, "u_shadowsEnabled"), G.shadowsEnabled ? 1 : 0);
		glUniform1i(glGetUniformLocation(G.progSkinned, "u_shadowMap"), 0);

		GLint uSkModel = glGetUniformLocation(G.progSkinned, "u_model");
		GLint uSkColor = glGetUniformLocation(G.progSkinned, "u_color");
		GLint uSkRough = glGetUniformLocation(G.progSkinned, "u_roughness");
		GLint uSkFlags = glGetUniformLocation(G.progSkinned, "u_flags");
		GLint uSkBones = glGetUniformLocation(G.progSkinned, "u_bones");

		int npcIdx = 0;
		for (int i = 0; i < G.instanceCount; ++i)
		{
			const NanoInstanceDesc& inst = G.instances[i];
			const GpuMesh& gm = G.meshes[inst.meshIndex];
			if (gm.flags != NANO_MESH_SKINNED) continue;

			float px = inst.pos[0], py = inst.pos[1], pz = inst.pos[2], yaw = inst.rotYawDeg;
			Mat4 bones[NANO_MAX_BONES];
			if (inst.flags & NANO_INST_HERO)
			{
				memcpy(bones, heroBones, sizeof(bones));
			}
			else
			{
				const float ang = inst.orbitBaseAngle + G.elapsedTime * inst.orbitSpeed;
				px = cosf(ang) * inst.orbitRadius;
				py = sinf(ang) * inst.orbitRadius;
				yaw = ang * (180.0f / PI_F) + 90.0f;
				EvaluateSkeleton(G.npcAnim, G.elapsedTime + (float)npcIdx * 0.45f, bones);
				npcIdx++;
			}
			Mat4 model = M4TRS(px, py, pz, yaw, inst.scale[0], inst.scale[1], inst.scale[2]);
			glUniformMatrix4fv(uSkModel, 1, GL_FALSE, model.m);
			glUniform3f(uSkColor, inst.color[0], inst.color[1], inst.color[2]);
			glUniform1f(uSkRough, inst.roughness);
			glUniform1i(uSkFlags, (int)inst.flags);
			glUniformMatrix4fv(uSkBones, NANO_MAX_BONES, GL_FALSE, bones[0].m);
			glBindVertexArray(gm.vao);
			glDrawElements(GL_TRIANGLES, gm.indexCount, GL_UNSIGNED_SHORT, 0);
			drawCalls++; triangles += (int)(gm.indexCount / 3);
		}

		// ---- PASS 3: Optional Niagara-Lite GPU Additive Billboard Particles (1 draw call!) ----
		if (G.particleCount > 0)
		{
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			glDepthMask(GL_FALSE);
			glUseProgram(G.progParticle);
			glUniformMatrix4fv(glGetUniformLocation(G.progParticle, "u_vp"), 1, GL_FALSE, vp.m);
			glUniform1f(glGetUniformLocation(G.progParticle, "u_pointScale"), (float)G.height * 0.82f);
			glBindVertexArray(G.particleVao);
			glBindBuffer(GL_ARRAY_BUFFER, G.particleVbo);
			glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(NanoParticleVert) * G.particleCount, G.particles);
			glDrawArrays(GL_POINTS, 0, G.particleCount);
			glDepthMask(GL_TRUE);
			glDisable(GL_BLEND);
			drawCalls++; triangles += G.particleCount * 2;
		}

		G.lastDrawCalls = drawCalls;
		G.lastTriangles = triangles;
	}
}
