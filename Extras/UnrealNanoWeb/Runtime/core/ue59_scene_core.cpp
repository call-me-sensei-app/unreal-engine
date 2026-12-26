// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UE 5.9 Cross-Platform Tree-Grown Scene Core (ue59_scene_core.{wasm,so,dylib,a})
// Game-agnostic Tier 1 UnrealNano 3D WebGL2 / GLES 3.0 / OpenGL 3.3 Core forward renderer.
// Starts from a minimal seed and grows ONLY the #ifdef UE59_FEAT_* render passes proven required
// by Engine/Extras/AgentTools/ue59_auto_trim.py (Tree-Growing):
//   - UE59_FEAT_SHADOWS      : Hardware sampler2DShadow 16-tap IGN-rotated Poisson PCF shadows
//   - UE59_FEAT_BLOOM        : RGBA16F HDR framebuffer + 4-mip Dual-Kawase bloom + Filmic tonemap
//   - UE59_FEAT_MOTES        : GPU-instanced additive glow + alpha paper billboard particle passes
//   - UE59_FEAT_EMBED_BRIDGE : Live host telemetry (FPS, frame ms, draw calls, triangles, heap)
//   - UE59_FEAT_SKINNING / UE59_FEAT_PLANAR_REFL / UE59_FEAT_LOD : 0 B when unused

#include "../include/ue59_scene_abi.h"

#ifndef UE59_FEAT_SHADOWS
#define UE59_FEAT_SHADOWS 1
#endif
#ifndef UE59_FEAT_BLOOM
#define UE59_FEAT_BLOOM 0
#endif
#ifndef UE59_FEAT_MOTES
#define UE59_FEAT_MOTES 1
#endif
#ifndef UE59_FEAT_EMBED_BRIDGE
#define UE59_FEAT_EMBED_BRIDGE 1
#endif
#ifndef UE59_FEAT_SKINNING
#define UE59_FEAT_SKINNING 0
#endif
#ifndef UE59_FEAT_PLANAR_REFL
#define UE59_FEAT_PLANAR_REFL 0
#endif
#ifndef UE59_FEAT_LOD
#define UE59_FEAT_LOD 0
#endif

#if defined(__EMSCRIPTEN__)
#include <GLES3/gl3.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#elif defined(__ANDROID__)
#include <GLES3/gl3.h>
#include <android/log.h>
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <OpenGLES/ES3/gl.h>
#else
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#define UE59_DESKTOP_GL33 1
#endif
#include <stdio.h>
#else
#include <GLES3/gl3.h>
#include <stdio.h>
#endif

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

namespace
{
	static constexpr float PI_F = 3.14159265359f;
	static constexpr float DEG2RAD = PI_F / 180.0f;

	static constexpr int MAX_MESHES = 48;
	static constexpr int MAX_TEXTURES = 32;
	static constexpr int MAX_MATERIALS = 32;
	static constexpr int MAX_INSTANCES = 256;
	static constexpr int MAX_POINT_LIGHTS = 4;
	static constexpr int MAX_SPOT_LIGHTS = 2;
	static constexpr int MAX_VFX = 384;

	struct Vec3 { float x, y, z; };
	struct Mat4 { float m[16]; };

	static inline Vec3 V3(float x, float y, float z) { return { x, y, z }; }
	static inline Vec3 V3Sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	static inline Vec3 V3Add(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	static inline Vec3 V3Mul(Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
	static inline float V3Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	static inline Vec3 V3Cross(Vec3 a, Vec3 b)
	{
		return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
	}
	static inline Vec3 V3Norm(Vec3 a)
	{
		float l = sqrtf(V3Dot(a, a));
		return l > 1e-6f ? V3Mul(a, 1.0f / l) : V3(0.0f, 1.0f, 0.0f);
	}

	static Mat4 M4Ident() { Mat4 r = {}; r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f; return r; }

	static Mat4 M4Mul(const Mat4& a, const Mat4& b)
	{
		Mat4 r = {};
		for (int c = 0; c < 4; ++c)
			for (int row = 0; row < 4; ++row)
				r.m[c * 4 + row] =
					a.m[0 * 4 + row] * b.m[c * 4 + 0] +
					a.m[1 * 4 + row] * b.m[c * 4 + 1] +
					a.m[2 * 4 + row] * b.m[c * 4 + 2] +
					a.m[3 * 4 + row] * b.m[c * 4 + 3];
		return r;
	}

	static Mat4 M4LookAt(Vec3 eye, Vec3 tgt, Vec3 up)
	{
		Vec3 f = V3Norm(V3Sub(tgt, eye));
		Vec3 r = V3Norm(V3Cross(f, up));
		Vec3 u = V3Cross(r, f);
		Mat4 m = M4Ident();
		m.m[0] = r.x;  m.m[4] = r.y;  m.m[8]  = r.z;  m.m[12] = -V3Dot(r, eye);
		m.m[1] = u.x;  m.m[5] = u.y;  m.m[9]  = u.z;  m.m[13] = -V3Dot(u, eye);
		m.m[2] = -f.x; m.m[6] = -f.y; m.m[10] = -f.z; m.m[14] =  V3Dot(f, eye);
		return m;
	}

	static Mat4 M4Persp(float fovYDeg, float aspect, float zn, float zf)
	{
		float f = 1.0f / tanf(fovYDeg * 0.5f * DEG2RAD);
		Mat4 m = {};
		m.m[0] = f / aspect;
		m.m[5] = f;
		m.m[10] = (zf + zn) / (zn - zf);
		m.m[11] = -1.0f;
		m.m[14] = (2.0f * zf * zn) / (zn - zf);
		return m;
	}

#if UE59_FEAT_SHADOWS
	static Mat4 M4Ortho(float l, float r, float b, float t, float n, float f)
	{
		Mat4 m = M4Ident();
		m.m[0] = 2.0f / (r - l);
		m.m[5] = 2.0f / (t - b);
		m.m[10] = -2.0f / (f - n);
		m.m[12] = -(r + l) / (r - l);
		m.m[13] = -(t + b) / (t - b);
		m.m[14] = -(f + n) / (f - n);
		return m;
	}
#endif

	// ---- GLSL ES 3.00 Shaders (auto-patched to GLSL 330 core on macOS Desktop GL) ----

	// 1. Sky Dome Gradient (full-screen triangle, zero geometry)
	static const char* kSkyVS = R"(#version 300 es
precision highp float;
out vec2 v_ndc;
void main() {
	vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
	v_ndc = p;
	gl_Position = vec4(p, 0.9999, 1.0);
})";

	static const char* kSkyFS = R"(#version 300 es
precision highp float;
in vec2 v_ndc;
uniform vec3 u_camFwd, u_camRight, u_camUp;
uniform float u_tanHalfFov, u_aspect;
uniform vec3 u_zenith, u_horizon;
out vec4 fragColor;
void main() {
	vec3 dir = normalize(u_camFwd + v_ndc.x * u_aspect * u_tanHalfFov * u_camRight + v_ndc.y * u_tanHalfFov * u_camUp);
	float h = smoothstep(0.0, 0.6, dir.y);
	vec3 col = mix(u_horizon, u_zenith, h);
	// Dither prevents 8-bit sky gradient banding
	float d = (fract(sin(dot(gl_FragCoord.xy, vec2(12.9898, 78.233))) * 43758.5453) - 0.5) / 255.0;
	fragColor = vec4(clamp(col + d, 0.0, 1.0), 1.0);
})";

	// 2. Dual-Layer Crossfading Panoramic Backdrop Cylinder
	static const char* kBackdropVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec2 a_uv;
uniform mat4 u_viewProj;
uniform vec3 u_camPos;
out vec2 v_uv;
void main() {
	v_uv = a_uv;
	gl_Position = u_viewProj * vec4(a_pos + u_camPos, 1.0);
})";

	static const char* kBackdropFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_texA;
uniform sampler2D u_texB;
uniform float u_blendB;
uniform int u_hasB;
out vec4 fragColor;
void main() {
	vec3 col = texture(u_texA, v_uv).rgb;
	if (u_hasB != 0 && u_blendB > 0.001) {
		vec3 colB = texture(u_texB, v_uv).rgb;
		col = mix(col, colB, u_blendB);
	}
	// Smooth vertical fade at top edge (v_uv.y = 0 at top -> 1 at bottom) into the sky dome
	float alpha = smoothstep(0.0, 0.12, v_uv.y);
	fragColor = vec4(col, alpha);
})";

#if UE59_FEAT_SHADOWS
	// 3. Hardware Shadow Map Pass (instanced, supports alpha-cutout net shadows)
	static const char* kShadowVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
uniform mat4 u_lightVP;
out vec2 v_uv;
void main() {
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	v_uv = a_uv;
	gl_Position = u_lightVP * (M * vec4(a_pos, 1.0));
})";

	static const char* kShadowFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_albedo;
uniform float u_alphaTest;
void main() {
	if (u_alphaTest > 0.0) {
		float a = texture(u_albedo, v_uv).a;
		if (a < u_alphaTest) discard;
	}
})";
#endif

	// 4. Stylized Outdoor Anime PBR / ToonLab-Grade Surface Shader (Instanced)
	static const char* kSceneVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
uniform mat4 u_viewProj;
#if UE59_FEAT_SHADOWS
uniform mat4 u_lightVP;
out vec4 v_lightPos;
#endif
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
void main() {
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	vec4 wp = M * vec4(a_pos, 1.0);
	v_worldPos = wp.xyz;
	// Uniform/non-uniform safe normal matrix via cofactor for rigid+scale transforms
	mat3 N3 = mat3(M);
	v_worldNorm = normalize(N3 * a_norm);
	v_uv = a_uv;
#if UE59_FEAT_SHADOWS
	v_lightPos = u_lightVP * vec4(wp.xyz + v_worldNorm * 0.025, 1.0);
#endif
	gl_Position = u_viewProj * wp;
})";

	static const char* kSceneFS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
#if UE59_FEAT_SHADOWS
precision highp sampler2DShadow;
#endif

in vec3 v_worldPos;
in vec3 v_worldNorm;
in vec2 v_uv;
#if UE59_FEAT_SHADOWS
in vec4 v_lightPos;
uniform sampler2DShadow u_shadowMap;
uniform float u_shadowTexel;
#endif

uniform sampler2D u_albedo;
uniform int u_hasTex;
uniform int u_texSrgb;
uniform int u_matFlags;
uniform vec3 u_baseColor;
uniform float u_roughness;
uniform float u_metalness;
uniform vec3 u_emissiveColor;
uniform float u_emissiveIntensity;
uniform float u_alphaTest;

uniform vec3 u_camPos;
uniform vec3 u_sunDir;
uniform vec3 u_sunColor;
uniform float u_sunIntensity;
uniform vec3 u_ambColor;
uniform float u_ambIntensity;
uniform vec3 u_skyColor;

uniform vec4 u_ptPosRange[4];
uniform vec4 u_ptColInt[4];
uniform vec4 u_spPosRange[2];
uniform vec4 u_spDirCosO[2];
uniform vec4 u_spColInt[2];
uniform float u_spCosI[2];

out vec4 fragColor;

vec3 srgbToLinear(vec3 c) {
	return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

vec3 linearToSrgb(vec3 c) {
	c = max(c, vec3(0.0));
	return pow(c, vec3(1.0 / 2.2));
}

// Fast value noise for stylized park lawn grass shader
float hash21(vec2 p) {
	p = fract(p * vec2(123.34, 456.21));
	p += dot(p, p + 45.32);
	return fract(p.x * p.y);
}

float vnoise(vec2 p) {
	vec2 i = floor(p);
	vec2 f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	float a = hash21(i);
	float b = hash21(i + vec2(1.0, 0.0));
	float c = hash21(i + vec2(0.0, 1.0));
	float d = hash21(i + vec2(1.0, 1.0));
	return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float fbm2(vec2 p) {
	float v = 0.55 * vnoise(p);
	v += 0.30 * vnoise(p * 2.13 + vec2(17.1, 9.2));
	v += 0.15 * vnoise(p * 4.61 + vec2(3.7, 29.4));
	return v;
}

#if UE59_FEAT_SHADOWS
// 16-tap IGN-rotated Poisson-disk hardware PCF shadow
float sampleSunShadow(vec4 lp) {
	vec3 sc = lp.xyz / lp.w * 0.5 + 0.5;
	if (sc.x <= 0.002 || sc.x >= 0.998 || sc.y <= 0.002 || sc.y >= 0.998 || sc.z >= 1.0) return 1.0;
	float z = sc.z - 0.0005;
	float ang = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) * 6.2831853;
	float ca = cos(ang), sa = sin(ang);
	mat2 rot = mat2(ca, -sa, sa, ca);
	float r = u_shadowTexel * 1.85;
	float sum = 0.0;
	const vec2 kPoisson[8] = vec2[8](
		vec2(-0.613,  0.617), vec2( 0.170, -0.040),
		vec2(-0.299,  0.791), vec2( 0.645,  0.532),
		vec2(-0.818, -0.130), vec2( 0.366, -0.715),
		vec2(-0.275, -0.627), vec2( 0.854, -0.178)
	);
	for (int i = 0; i < 8; ++i) {
		vec2 o = rot * kPoisson[i] * r;
		sum += texture(u_shadowMap, vec3(sc.xy + o, z));
	}
	return sum * 0.125;
}
#endif

void main() {
	bool isAlphaCutout = (u_matFlags & 1) != 0;
	bool isTranslucent = (u_matFlags & 2) != 0;
	bool isDoubleSided = (u_matFlags & 4) != 0;
	bool recvShadow    = (u_matFlags & 8) != 0;
	bool isGroundLawn  = (u_matFlags & 16) != 0;
	bool isUnlit       = (u_matFlags & 32) != 0;

	vec4 texel = (u_hasTex != 0) ? texture(u_albedo, v_uv) : vec4(1.0);
	if (isAlphaCutout && texel.a < u_alphaTest) discard;

	vec3 albedo = (u_hasTex != 0 && u_texSrgb != 0) ? srgbToLinear(texel.rgb) : texel.rgb;
	albedo *= u_baseColor;

	if (isGroundLawn) {
		// Stylized Call Me Sensei park lawn: warm sunlit blades + cool shadow pockets + fine tuft grain
		float macro = fbm2(v_worldPos.xz * 0.14);
		float mid   = fbm2(v_worldPos.xz * 0.72 + vec2(4.3, 1.9));
		float blade = vnoise(v_worldPos.xz * 6.5);
		vec3 grassCool = vec3(0.085, 0.165, 0.082);
		vec3 grassWarm = vec3(0.155, 0.255, 0.105);
		vec3 grassTip  = vec3(0.225, 0.315, 0.130);
		vec3 g = mix(grassCool, grassWarm, smoothstep(0.22, 0.78, macro * 0.7 + mid * 0.3));
		g = mix(g, grassTip, smoothstep(0.58, 0.92, blade) * 0.38);
		float dist = length(v_worldPos.xz - u_camPos.xz);
		float distFade = smoothstep(22.0, 68.0, dist);
		albedo = mix(g, mix(grassCool, grassWarm, 0.45), distFade * 0.55);
	}

	if (isUnlit) {
		vec3 outC = albedo + u_emissiveColor * u_emissiveIntensity;
		fragColor = vec4(linearToSrgb(outC), isTranslucent ? texel.a : 1.0);
		return;
	}

	vec3 N = normalize(v_worldNorm);
	if ((isDoubleSided || isAlphaCutout || isTranslucent) && !gl_FrontFacing) N = -N;
	vec3 V = normalize(u_camPos - v_worldPos);
	vec3 L = normalize(u_sunDir);
	vec3 H = normalize(V + L);

	float NdotL = dot(N, L);
	float NdotV = max(dot(N, V), 0.001);
	float NdotH = max(dot(N, H), 0.0);

	float shadow = 1.0;
#if UE59_FEAT_SHADOWS
	if (recvShadow) {
		float rawSh = sampleSunShadow(v_lightPos);
		// ToonLab sunShadowStrength (0.78): retain subtle skylight bounce inside shadows
		shadow = mix(1.0, rawSh, 0.78);
	}
#endif

	// Stylized anime outdoor diffuse: crisp lit side with soft shadow-lift terminator
	float wrapDiffuse = clamp((NdotL + 0.12) / 1.12, 0.0, 1.0);
	float litTerm = smoothstep(0.0, 0.18, wrapDiffuse) * (0.28 + 0.72 * max(NdotL, 0.0));
	float directMask = litTerm * shadow;

	// Energy-conserving specular (GGX approximation matching ToonLab DirectBRDFSpecular)
	float rough = clamp(u_roughness, 0.08, 1.0);
	float a = rough * rough;
	float a2 = a * a;
	float dDen = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
	float specD = a2 / (3.14159265 * dDen * dDen + 1e-4);
	vec3 F0 = mix(vec3(0.04), albedo, u_metalness);
	vec3 F = F0 + (1.0 - F0) * pow(1.0 - max(dot(H, V), 0.0), 5.0);
	vec3 spec = (specD * 0.25) * F * max(NdotL, 0.0) * shadow * u_sunColor * (u_sunIntensity * 0.42);

	vec3 diffAlbedo = albedo * (1.0 - u_metalness * 0.75);
	vec3 directSun = diffAlbedo * u_sunColor * (u_sunIntensity * 0.48) * directMask;

	// Cool-sky / warm-bounce hemisphere ambient + ToonLab shadowLift (0.34)
	float hemi = N.y * 0.5 + 0.5;
	vec3 ambGround = u_ambColor * 0.48;
	vec3 ambSky = mix(u_ambColor, u_skyColor, 0.35);
	vec3 ambient = diffAlbedo * mix(ambGround, ambSky, hemi) * (u_ambIntensity * 0.92 + 0.20);
	// Subtle blue-violet cool tint in shadow pockets
	ambient += diffAlbedo * u_skyColor * (1.0 - directMask) * 0.10;

	// Subtle sunset rim accent on curved silhouettes (basketball, pole, rim)
	float rim = pow(1.0 - NdotV, 3.2) * (0.35 + 0.65 * max(dot(N, L) * 0.5 + 0.5, 0.0));
	vec3 rimCol = mix(u_skyColor, u_sunColor, 0.65) * rim * (0.08 + 0.12 * (1.0 - rough)) * (u_sunIntensity * 0.35);

	vec3 lighting = directSun + spec + ambient + rimCol;

	// Dynamic Point Lights (park lanterns at dusk & night)
	for (int i = 0; i < 4; ++i) {
		float intensity = u_ptColInt[i].w;
		if (intensity <= 0.001) continue;
		vec3 toL = u_ptPosRange[i].xyz - v_worldPos;
		float d2 = dot(toL, toL);
		float range = u_ptPosRange[i].w;
		if (d2 >= range * range) continue;
		float d = sqrt(d2);
		vec3 pL = toL / max(d, 0.001);
		float att = clamp(1.0 - d / range, 0.0, 1.0);
		att = att * att / (1.0 + 0.25 * d2);
		float pNdL = max(dot(N, pL), 0.0);
		lighting += diffAlbedo * u_ptColInt[i].rgb * (intensity * 0.22 * att * pNdL);
	}

	// Dynamic Spot Lights (rear court night floodlights)
	for (int i = 0; i < 2; ++i) {
		float intensity = u_spColInt[i].w;
		if (intensity <= 0.001) continue;
		vec3 toL = u_spPosRange[i].xyz - v_worldPos;
		float d2 = dot(toL, toL);
		float range = u_spPosRange[i].w;
		if (d2 >= range * range) continue;
		float d = sqrt(d2);
		vec3 sL = toL / max(d, 0.001);
		float cone = dot(-sL, normalize(u_spDirCosO[i].xyz));
		float spot = smoothstep(u_spDirCosO[i].w, u_spCosI[i], cone);
		if (spot <= 0.001) continue;
		float att = clamp(1.0 - d / range, 0.0, 1.0);
		att = att * att / (1.0 + 0.04 * d2);
		float sNdL = max(dot(N, sL), 0.0);
		lighting += diffAlbedo * u_spColInt[i].rgb * (intensity * 0.045 * att * spot * sNdL);
	}

	// Emissive lantern glass / glow
	lighting += u_emissiveColor * u_emissiveIntensity;

	// Mild saturation & soft shoulder highlight compression (matches ToonLab exposure=1.02, sat=1.06)
	vec3 col = lighting * 1.04;
	float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));
	col = mix(vec3(luma), col, 1.06);
	// Soft knee prevents harsh highlight clipping while keeping bright white backboard clean
	col = col / (1.0 + max(col - vec3(0.88), vec3(0.0)) * 0.55);

#if UE59_FEAT_BLOOM
	fragColor = vec4(max(col, vec3(0.0)), isTranslucent ? texel.a : 1.0);
#else
	fragColor = vec4(linearToSrgb(col), isTranslucent ? texel.a : 1.0);
#endif
})";

#if UE59_FEAT_MOTES
	// 5. GPU-Instanced Billboard Particles (Additive Glow + Alpha Paper/Confetti/Dust)
	static const char* kVfxVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec2 a_corner;     // [-0.5, 0.5] quad
layout(location = 1) in vec3 a_pos;        // instance center
layout(location = 2) in vec3 a_sizeAngle;  // sizeX, sizeY, angle
layout(location = 3) in vec4 a_color;      // rgba
uniform mat4 u_viewProj;
uniform vec3 u_camRight;
uniform vec3 u_camUp;
out vec2 v_uv;
out vec4 v_color;
void main() {
	float c = cos(a_sizeAngle.z), s = sin(a_sizeAngle.z);
	vec2 q = a_corner * a_sizeAngle.xy;
	vec2 rq = vec2(q.x * c - q.y * s, q.x * s + q.y * c);
	vec3 wp = a_pos + u_camRight * rq.x + u_camUp * rq.y;
	v_uv = a_corner * 2.0; // [-1, 1]
	v_color = a_color;
	gl_Position = u_viewProj * vec4(wp, 1.0);
})";

	static const char* kVfxFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
in vec4 v_color;
uniform int u_mode; // 0 = radial additive glow, 1 = paper shard/dust
out vec4 fragColor;
void main() {
	if (u_mode == 0) {
		float r2 = dot(v_uv, v_uv);
		if (r2 > 1.0) discard;
		float g = exp(-r2 * 4.2) * (1.0 - r2);
		fragColor = vec4(v_color.rgb * g, g * v_color.a);
	} else {
		// Soft-edged shard (confetti) or soft puff (dust when alpha < 0.75)
		float a = v_color.a;
		if (a < 0.75) {
			float r2 = dot(v_uv, v_uv);
			if (r2 > 1.0) discard;
			float soft = (1.0 - r2) * (1.0 - r2);
			fragColor = vec4(v_color.rgb, soft * a);
		} else {
			fragColor = vec4(v_color.rgb, a);
		}
	}
})";
#endif

#if UE59_FEAT_BLOOM
	// 6. Optional Dual-Kawase Bloom + Filmic sRGB Composite (0 B when UE59_FEAT_BLOOM=0)
	static const char* kFullVS = R"(#version 300 es
precision highp float;
out vec2 v_uv;
void main() {
	vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
	v_uv = p * 0.5 + 0.5;
	gl_Position = vec4(p, 0.0, 1.0);
})";

	static const char* kBloomDownFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_texel;
uniform int u_first;
out vec4 fragColor;
void main() {
	vec3 c = texture(u_tex, v_uv).rgb * 4.0;
	c += texture(u_tex, v_uv + u_texel * vec2(-1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + u_texel * vec2( 1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + u_texel * vec2(-1.0,  1.0)).rgb;
	c += texture(u_tex, v_uv + u_texel * vec2( 1.0,  1.0)).rgb;
	c *= 0.125;
	if (u_first != 0) {
		float br = max(c.r, max(c.g, c.b));
		float soft = clamp((br - 0.92) / 0.55, 0.0, 1.0);
		c *= soft * soft;
	}
	fragColor = vec4(c, 1.0);
})";

	static const char* kBloomUpFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_texel;
out vec4 fragColor;
void main() {
	vec3 c = texture(u_tex, v_uv + u_texel * vec2(-1.0,  0.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + u_texel * vec2( 1.0,  0.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + u_texel * vec2( 0.0, -1.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + u_texel * vec2( 0.0,  1.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + u_texel * vec2(-1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + u_texel * vec2( 1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + u_texel * vec2(-1.0,  1.0)).rgb;
	c += texture(u_tex, v_uv + u_texel * vec2( 1.0,  1.0)).rgb;
	fragColor = vec4(c * (1.0 / 12.0), 1.0);
})";

	static const char* kCompositeFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_scene;
uniform sampler2D u_bloom;
out vec4 fragColor;
void main() {
	vec3 col = texture(u_scene, v_uv).rgb + texture(u_bloom, v_uv).rgb * 0.22;
	col = pow(max(col, vec3(0.0)), vec3(1.0 / 2.2));
	fragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
})";
#endif

	// ---- Runtime State ----

	struct MeshSlot
	{
		GLuint vao = 0;
		GLuint vbo = 0;
		GLuint ibo = 0;
		int vertCount = 0;
		int indexCount = 0;
		int dynamicVerts = 0;
		bool valid = false;
	};

	struct TexSlot
	{
		GLuint id = 0;
		int w = 0, h = 0;
		uint32_t flags = 0;
		bool valid = false;
	};

	struct MatSlot
	{
		int texSlot = -1;
		uint32_t flags = UE59_MAT_OPAQUE | UE59_MAT_RECEIVE_SHADOW;
		float base[3] = { 1.0f, 1.0f, 1.0f };
		float roughness = 0.7f;
		float metalness = 0.0f;
		float emissive[3] = { 0.0f, 0.0f, 0.0f };
		float emissiveIntensity = 0.0f;
		float alphaTest = 0.0f;
		bool valid = false;
	};

	struct InstanceSlot
	{
		int meshSlot = -1;
		int matSlot = -1;
		uint32_t flags = 0;
		float mat[16];
		bool used = false;
	};

	struct PointLight { float pos[3], range, col[3], intensity; };
	struct SpotLight  { float pos[3], range, dir[3], cosOuter, col[3], intensity, cosInner; };

#if defined(__EMSCRIPTEN__)
	static EMSCRIPTEN_WEBGL_CONTEXT_HANDLE GWebGL = 0;
#endif
	static bool GInited = false;
	static int GWidth = 1, GHeight = 1;
	static float GMaxAniso = 1.0f;

	static MeshSlot GMeshes[MAX_MESHES];
	static TexSlot  GTextures[MAX_TEXTURES];
	static MatSlot  GMats[MAX_MATERIALS];
	static InstanceSlot GInstances[MAX_INSTANCES];

	// Shared instanced transform VBO
	static GLuint GInstMatVBO = 0;
	static float  GInstStaging[MAX_INSTANCES * 16];
	static int    GInstBatchIdx[MAX_INSTANCES];

	// Sky & Backdrop
	static GLuint GProgSky = 0, GProgBackdrop = 0, GProgScene = 0;
	static GLuint GEmptyVAO = 0;
	static GLuint GBackdropVAO = 0, GBackdropVBO = 0, GBackdropIBO = 0;
	static int    GBackdropIndices = 0;
	static float  GBackdropArc = 0.0f, GBackdropRadius = 0.0f, GBackdropHorizonV = 0.0f;
	static int    GBackdropTexA = -1, GBackdropTexB = -1;
	static float  GBackdropBlendB = 0.0f;
	static Vec3   GSkyZenith = { 0.247f, 0.498f, 0.816f };
	static Vec3   GSkyHorizon = { 0.624f, 0.769f, 0.925f };

	// Cached uniform locations (zero per-frame glGetUniformLocation string hashing!)
	static struct {
		GLint camFwd, camRight, camUp, tanHalfFov, aspect, zenith, horizon;
	} U_Sky;
	static struct {
		GLint viewProj, camPos, texA, texB, blendB, hasB;
	} U_Bd;
	static struct {
		GLint viewProj, lightVP, shadowMap, shadowTexel;
		GLint albedo, hasTex, texSrgb, matFlags, baseColor, roughness, metalness;
		GLint emissiveColor, emissiveIntensity, alphaTest;
		GLint camPos, sunDir, sunColor, sunIntensity, ambColor, ambIntensity, skyColor;
		GLint ptPosRange, ptColInt, spPosRange, spDirCosO, spColInt, spCosI;
	} U_Sc;

#if UE59_FEAT_SHADOWS
	static GLuint GProgShadow = 0;
	static GLuint GShadowFBO = 0, GShadowTex = 0;
	static int    GShadowRes = 1024;
	static Vec3   GShadowTarget = { 0.0f, 0.0f, 3.0f };
	static float  GShadowHalf = 15.0f, GShadowDist = 45.0f, GShadowNear = 1.0f, GShadowFar = 90.0f;
	static GLint  U_ShLightVP = -1, U_ShAlbedo = -1, U_ShAlphaTest = -1;
#endif

#if UE59_FEAT_MOTES
	static GLuint GProgVfx = 0, GVfxVAO = 0, GVfxQuadVBO = 0, GVfxInstVBO = 0;
	static UE59VfxBillboard GGlowBuf[MAX_VFX];
	static UE59VfxBillboard GPaperBuf[MAX_VFX];
	static int GGlowCount = 0, GPaperCount = 0;
	static GLint U_VfxVP = -1, U_VfxRight = -1, U_VfxUp = -1, U_VfxMode = -1;
#endif

#if UE59_FEAT_BLOOM
	static GLuint GProgBloomDown = 0, GProgBloomUp = 0, GProgComp = 0;
	static GLuint GSceneFBO = 0, GSceneColorTex = 0, GSceneDepthRB = 0;
	static GLuint GBloomFBO[4] = {}, GBloomTex[4] = {};
	static int    GBloomW[4] = {}, GBloomH[4] = {};
	static bool   GHdr16F = false;
#endif

	// Lighting state
	static Vec3 GSunDir = { -0.84f, 0.29f, -0.45f };
	static Vec3 GSunCol = { 1.0f, 0.8f, 0.56f };
	static float GSunInt = 2.35f;
	static Vec3 GAmbCol = { 0.62f, 0.72f, 0.9f };
	static float GAmbInt = 0.62f;
	static Vec3 GSkyLightCol = { 0.66f, 0.78f, 0.95f };
	static PointLight GPointLights[MAX_POINT_LIGHTS];
	static SpotLight  GSpotLights[MAX_SPOT_LIGHTS];

	// Camera state
	static Vec3 GCamEye = { 0.0f, 1.8f, 5.5f };
	static Vec3 GCamTgt = { 0.0f, 2.6f, 0.0f };
	static float GCamFov = 60.0f, GCamNear = 0.05f, GCamFar = 200.0f;
	static Mat4 GView = M4Ident(), GProj = M4Ident(), GViewProj = M4Ident();

	// Stats & Telemetry
	static int GStatDraws = 0, GStatTris = 0, GStatInstances = 0;
#if UE59_FEAT_EMBED_BRIDGE
	static float GStatAccumTime = 0.0f;
	static int   GStatFrames = 0;
#endif

	// ---- Shader Compiler (with automatic Desktop GL 3.3 Core patching + feature defines) ----

	static char* AppendStr(char* dst, const char* s)
	{
		while (*s) *dst++ = *s++;
		return dst;
	}

	static GLuint CompileShader(GLenum type, const char* src)
	{
		char* buf = (char*)malloc(strlen(src) + 512);
		if (!buf) return 0;
		char* dst = buf;
#if defined(UE59_DESKTOP_GL33)
		dst = AppendStr(dst, "#version 330 core\n");
#else
		dst = AppendStr(dst, "#version 300 es\n");
#endif
		dst = AppendStr(dst, UE59_FEAT_SHADOWS ? "#define UE59_FEAT_SHADOWS 1\n" : "#define UE59_FEAT_SHADOWS 0\n");
		dst = AppendStr(dst, UE59_FEAT_BLOOM ? "#define UE59_FEAT_BLOOM 1\n" : "#define UE59_FEAT_BLOOM 0\n");

		const char* p = src;
		// Skip original #version line
		if (strncmp(p, "#version", 8) == 0)
		{
			while (*p && *p != '\n') ++p;
			if (*p == '\n') ++p;
		}
		while (*p)
		{
#if defined(UE59_DESKTOP_GL33)
			if (strncmp(p, "precision ", 10) == 0)
			{
				while (*p && *p != '\n') ++p;
				if (*p == '\n') ++p;
				continue;
			}
#endif
			*dst++ = *p++;
		}
		*dst = '\0';

		GLuint s = glCreateShader(type);
		const char* csrc = buf;
		glShaderSource(s, 1, &csrc, nullptr);
		glCompileShader(s);
		free(buf);

		GLint ok = 0;
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok)
		{
			char log[512];
			glGetShaderInfoLog(s, sizeof(log), nullptr, log);
#if defined(__EMSCRIPTEN__)
			emscripten_log(EM_LOG_ERROR, "[UE59Scene] Shader compile error: %s", log);
#elif defined(__ANDROID__)
			__android_log_print(ANDROID_LOG_ERROR, "UE59Scene", "Shader compile error: %s", log);
#else
			fprintf(stderr, "[UE59Scene] Shader compile error: %s\n", log);
#endif
			glDeleteShader(s);
			return 0;
		}
		return s;
	}

	static GLuint LinkProgram(const char* vsSrc, const char* fsSrc)
	{
		GLuint vs = CompileShader(GL_VERTEX_SHADER, vsSrc);
		GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fsSrc);
		if (!vs || !fs) { if (vs) glDeleteShader(vs); if (fs) glDeleteShader(fs); return 0; }
		GLuint prog = glCreateProgram();
		glAttachShader(prog, vs);
		glAttachShader(prog, fs);
		glLinkProgram(prog);
		glDeleteShader(vs);
		glDeleteShader(fs);
		GLint ok = 0;
		glGetProgramiv(prog, GL_LINK_STATUS, &ok);
		if (!ok)
		{
			glDeleteProgram(prog);
			return 0;
		}
		return prog;
	}

	static void UpdateCameraMatrices()
	{
		float aspect = (GHeight > 0) ? ((float)GWidth / (float)GHeight) : 1.0f;
		GView = M4LookAt(GCamEye, GCamTgt, V3(0.0f, 1.0f, 0.0f));
		GProj = M4Persp(GCamFov, aspect, GCamNear, GCamFar);
		GViewProj = M4Mul(GProj, GView);
	}

	static void RebuildBackdropCylinder(float arcDeg, float radius, float horizonV)
	{
		if (GBackdropVAO && fabsf(arcDeg - GBackdropArc) < 0.01f &&
			fabsf(radius - GBackdropRadius) < 0.01f && fabsf(horizonV - GBackdropHorizonV) < 0.001f)
		{
			return;
		}
		GBackdropArc = arcDeg;
		GBackdropRadius = radius;
		GBackdropHorizonV = horizonV;

		const int segs = 64;
		const float arc = arcDeg * DEG2RAD;
		const float height = (arc * radius) / 3.0f;
		const float yShift = height * 0.5f - height * horizonV;
		const float thetaStart = PI_F - arc * 0.5f;

		UE59SceneVert verts[(segs + 1) * 2];
		uint16_t indices[segs * 6];
		for (int i = 0; i <= segs; ++i)
		{
			float frac = (float)i / (float)segs;
			float theta = thetaStart + frac * arc;
			float x = sinf(theta) * radius;
			float z = cosf(theta) * radius;
			// Mirror U so seen from inside the painting reads left-to-right (matches Backdrop.ts)
			float u = 1.0f - frac;
			// Top vertex (v = 0)
			verts[i * 2 + 0] = { x,  height * 0.5f + yShift, z, -sinf(theta), 0.0f, -cosf(theta), u, 0.0f };
			// Bottom vertex (v = 1)
			verts[i * 2 + 1] = { x, -height * 0.5f + yShift, z, -sinf(theta), 0.0f, -cosf(theta), u, 1.0f };
		}
		int idx = 0;
		for (int i = 0; i < segs; ++i)
		{
			uint16_t t0 = (uint16_t)(i * 2);
			uint16_t b0 = (uint16_t)(t0 + 1);
			uint16_t t1 = (uint16_t)(t0 + 2);
			uint16_t b1 = (uint16_t)(t0 + 3);
			indices[idx++] = t0; indices[idx++] = t1; indices[idx++] = b0;
			indices[idx++] = t1; indices[idx++] = b1; indices[idx++] = b0;
		}
		GBackdropIndices = idx;

		if (!GBackdropVAO) glGenVertexArrays(1, &GBackdropVAO);
		if (!GBackdropVBO) glGenBuffers(1, &GBackdropVBO);
		if (!GBackdropIBO) glGenBuffers(1, &GBackdropIBO);
		glBindVertexArray(GBackdropVAO);
		glBindBuffer(GL_ARRAY_BUFFER, GBackdropVBO);
		glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(UE59SceneVert), (void*)0);
		glEnableVertexAttribArray(2);
		glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(UE59SceneVert), (void*)24);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, GBackdropIBO);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
		glBindVertexArray(0);
	}

#if UE59_FEAT_SHADOWS
	static void InitShadowTarget(int res)
	{
		if (res < 256) res = 512;
		if (res > 2048) res = 2048;
		GShadowRes = res;
		if (!GShadowFBO) glGenFramebuffers(1, &GShadowFBO);
		if (!GShadowTex) glGenTextures(1, &GShadowTex);
		glBindTexture(GL_TEXTURE_2D, GShadowTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, GShadowRes, GShadowRes, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
		glBindFramebuffer(GL_FRAMEBUFFER, GShadowFBO);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, GShadowTex, 0);
		GLenum none = GL_NONE;
		glDrawBuffers(1, &none);
		glReadBuffer(GL_NONE);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}
#endif

#if UE59_FEAT_BLOOM
	static void ResizeBloomTargets(int w, int h)
	{
		if (!GSceneFBO) glGenFramebuffers(1, &GSceneFBO);
		if (!GSceneColorTex) glGenTextures(1, &GSceneColorTex);
		if (!GSceneDepthRB) glGenRenderbuffers(1, &GSceneDepthRB);

		GLenum intFmt = GL_RGBA16F;
		GLenum pixType = GL_HALF_FLOAT;
		glBindTexture(GL_TEXTURE_2D, GSceneColorTex);
		glTexImage2D(GL_TEXTURE_2D, 0, intFmt, w, h, 0, GL_RGBA, pixType, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

		glBindRenderbuffer(GL_RENDERBUFFER, GSceneDepthRB);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);

		glBindFramebuffer(GL_FRAMEBUFFER, GSceneFBO);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, GSceneColorTex, 0);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, GSceneDepthRB);
		GHdr16F = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
		if (!GHdr16F)
		{
			intFmt = GL_RGBA8;
			pixType = GL_UNSIGNED_BYTE;
			glBindTexture(GL_TEXTURE_2D, GSceneColorTex);
			glTexImage2D(GL_TEXTURE_2D, 0, intFmt, w, h, 0, GL_RGBA, pixType, nullptr);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, GSceneColorTex, 0);
		}
		int bw = w, bh = h;
		for (int i = 0; i < 4; ++i)
		{
			bw = bw > 2 ? bw / 2 : 1;
			bh = bh > 2 ? bh / 2 : 1;
			GBloomW[i] = bw; GBloomH[i] = bh;
			if (!GBloomFBO[i]) glGenFramebuffers(1, &GBloomFBO[i]);
			if (!GBloomTex[i]) glGenTextures(1, &GBloomTex[i]);
			glBindTexture(GL_TEXTURE_2D, GBloomTex[i]);
			glTexImage2D(GL_TEXTURE_2D, 0, intFmt, bw, bh, 0, GL_RGBA, pixType, nullptr);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glBindFramebuffer(GL_FRAMEBUFFER, GBloomFBO[i]);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, GBloomTex[i], 0);
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}
#endif

	struct BatchKey
	{
		int meshSlot;
		int matSlot;
		int offset;
		int count;
	};
	static BatchKey GBatches[MAX_INSTANCES];

	// Packs visible instances filtered by pass into GInstStaging and emits grouped draw batches
	static int GatherBatches(bool shadowPass, bool translucentPass)
	{
		int count = 0;
		for (int i = 0; i < MAX_INSTANCES; ++i)
		{
			const InstanceSlot& inst = GInstances[i];
			if (!inst.used || !(inst.flags & UE59_INST_VISIBLE)) continue;
			if (inst.meshSlot < 0 || inst.meshSlot >= MAX_MESHES || !GMeshes[inst.meshSlot].valid) continue;
			if (inst.matSlot < 0 || inst.matSlot >= MAX_MATERIALS || !GMats[inst.matSlot].valid) continue;
			const MatSlot& mat = GMats[inst.matSlot];
			const bool isTrans = (mat.flags & UE59_MAT_TRANSLUCENT) != 0;
			if (shadowPass)
			{
				if (!(inst.flags & UE59_INST_CAST_SHADOW) || isTrans) continue;
			}
			else
			{
				if (isTrans != translucentPass) continue;
			}
			GInstBatchIdx[count++] = i;
		}
		if (count == 0) return 0;

		// Insertion sort by (matSlot, meshSlot) — fast for <= 256 instances, zero heap alloc
		for (int i = 1; i < count; ++i)
		{
			int key = GInstBatchIdx[i];
			int km = GInstances[key].matSlot * 64 + GInstances[key].meshSlot;
			int j = i - 1;
			while (j >= 0)
			{
				int jm = GInstances[GInstBatchIdx[j]].matSlot * 64 + GInstances[GInstBatchIdx[j]].meshSlot;
				if (jm <= km) break;
				GInstBatchIdx[j + 1] = GInstBatchIdx[j];
				--j;
			}
			GInstBatchIdx[j + 1] = key;
		}

		int batchCount = 0;
		for (int i = 0; i < count; ++i)
		{
			const InstanceSlot& inst = GInstances[GInstBatchIdx[i]];
			memcpy(&GInstStaging[i * 16], inst.mat, 64);
			if (batchCount > 0 &&
				GBatches[batchCount - 1].meshSlot == inst.meshSlot &&
				GBatches[batchCount - 1].matSlot == inst.matSlot)
			{
				GBatches[batchCount - 1].count++;
			}
			else
			{
				GBatches[batchCount++] = { inst.meshSlot, inst.matSlot, i, 1 };
			}
		}

		// Upload all instance matrices for this pass in ONE contiguous glBufferData call
		glBindBuffer(GL_ARRAY_BUFFER, GInstMatVBO);
		glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(count * 64), GInstStaging, GL_STREAM_DRAW);
		return batchCount;
	}

	static void BindInstanceMatOffset(int baseInstance)
	{
		glBindBuffer(GL_ARRAY_BUFFER, GInstMatVBO);
		const uintptr_t baseByte = (uintptr_t)baseInstance * 64u;
		for (int col = 0; col < 4; ++col)
		{
			glVertexAttribPointer((GLuint)(3 + col), 4, GL_FLOAT, GL_FALSE, 64, (const void*)(baseByte + (uintptr_t)(col * 16)));
		}
	}

	static void ApplyMaterialUniforms(const MatSlot& mat)
	{
		int hasTex = (mat.texSlot >= 0 && mat.texSlot < MAX_TEXTURES && GTextures[mat.texSlot].valid) ? 1 : 0;
		glUniform1i(U_Sc.hasTex, hasTex);
		if (hasTex)
		{
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, GTextures[mat.texSlot].id);
			glUniform1i(U_Sc.texSrgb, (GTextures[mat.texSlot].flags & UE59_TEX_SRGB) ? 1 : 0);
		}
		glUniform1i(U_Sc.matFlags, (int)mat.flags);
		glUniform3fv(U_Sc.baseColor, 1, mat.base);
		glUniform1f(U_Sc.roughness, mat.roughness);
		glUniform1f(U_Sc.metalness, mat.metalness);
		glUniform3fv(U_Sc.emissiveColor, 1, mat.emissive);
		glUniform1f(U_Sc.emissiveIntensity, mat.emissiveIntensity);
		glUniform1f(U_Sc.alphaTest, mat.alphaTest);

		if (mat.flags & (UE59_MAT_DOUBLE_SIDED | UE59_MAT_ALPHA_CUTOUT | UE59_MAT_TRANSLUCENT))
			glDisable(GL_CULL_FACE);
		else
			glEnable(GL_CULL_FACE);
	}
}

#if UE59_FEAT_EMBED_BRIDGE && defined(__EMSCRIPTEN__)
EM_JS(void, ue59s_js_emit_metrics, (float fps, float avgMs, int draws, int tris, int insts, int shadowRes), {
	var m = {
		"fps": Number(fps.toFixed(1)),
		"avgMs": Number(avgMs.toFixed(2)),
		"drawCalls": draws,
		"triangles": tris,
		"instances": insts,
		"shadowRes": shadowRes,
		"wasmHeapBytes": HEAPU8.buffer.byteLength
	};
	globalThis["__ue59SceneMetrics"] = m;
	globalThis["__ue59SunsetMetrics"] = m;
	if (typeof globalThis["__ue59Emit"] === "function") {
		globalThis["__ue59Emit"]("__embed", "metrics", JSON.stringify(m));
	}
});
#endif

#if defined(__EMSCRIPTEN__)
EM_JS(int, ue59s_js_tex_image_2d_dom, (int texId), {
	var src = globalThis["__ue59TexSource"];
	if (!src) return 0;
	var tex = GL.textures[texId];
	if (!tex) return 0;
	GLctx.bindTexture(0x0DE1 /* GL_TEXTURE_2D */, tex);
	GLctx.pixelStorei(0x0CF5 /* GL_UNPACK_ALIGNMENT */, 1);
	GLctx.texImage2D(0x0DE1, 0, 0x8058 /* GL_RGBA8 */, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, src);
	globalThis["__ue59TexSource"] = null;
	return 1;
});
#endif

extern "C"
{
UE59S_API int ue59s_init(const char* canvasSelector, int width, int height, int shadowRes)
{
	if (GInited) ue59s_dispose();

	GWidth = width > 0 ? width : 1;
	GHeight = height > 0 ? height : 1;

#if defined(__EMSCRIPTEN__)
	EmscriptenWebGLContextAttributes attrs;
	emscripten_webgl_init_context_attributes(&attrs);
	attrs.majorVersion = 2;
	attrs.minorVersion = 0;
	attrs.alpha = EM_FALSE;
	attrs.depth = EM_TRUE;
	attrs.stencil = EM_FALSE;
	attrs.antialias = EM_TRUE;
	attrs.premultipliedAlpha = EM_FALSE;
	attrs.preserveDrawingBuffer = EM_FALSE;
	attrs.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
	GWebGL = emscripten_webgl_create_context(canvasSelector ? canvasSelector : "#canvas", &attrs);
	if (GWebGL <= 0) return -1;
	emscripten_webgl_make_context_current(GWebGL);
	// Query anisotropic filtering extension
	if (emscripten_webgl_enable_extension(GWebGL, "EXT_texture_filter_anisotropic") ||
		emscripten_webgl_enable_extension(GWebGL, "WEBKIT_EXT_texture_filter_anisotropic"))
	{
		glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &GMaxAniso);
		if (GMaxAniso > 8.0f) GMaxAniso = 8.0f;
		if (GMaxAniso < 1.0f) GMaxAniso = 1.0f;
	}
#if UE59_FEAT_BLOOM
	emscripten_webgl_enable_extension(GWebGL, "EXT_color_buffer_float");
	emscripten_webgl_enable_extension(GWebGL, "EXT_color_buffer_half_float");
#endif
#else
	(void)canvasSelector;
	GMaxAniso = 4.0f;
#endif

	memset(GMeshes, 0, sizeof(GMeshes));
	memset(GTextures, 0, sizeof(GTextures));
	memset(GMats, 0, sizeof(GMats));
	memset(GInstances, 0, sizeof(GInstances));
	memset(GPointLights, 0, sizeof(GPointLights));
	memset(GSpotLights, 0, sizeof(GSpotLights));

	GProgSky = LinkProgram(kSkyVS, kSkyFS);
	GProgBackdrop = LinkProgram(kBackdropVS, kBackdropFS);
	GProgScene = LinkProgram(kSceneVS, kSceneFS);
	if (!GProgSky || !GProgBackdrop || !GProgScene) return -2;

	U_Sky.camFwd     = glGetUniformLocation(GProgSky, "u_camFwd");
	U_Sky.camRight   = glGetUniformLocation(GProgSky, "u_camRight");
	U_Sky.camUp      = glGetUniformLocation(GProgSky, "u_camUp");
	U_Sky.tanHalfFov = glGetUniformLocation(GProgSky, "u_tanHalfFov");
	U_Sky.aspect     = glGetUniformLocation(GProgSky, "u_aspect");
	U_Sky.zenith     = glGetUniformLocation(GProgSky, "u_zenith");
	U_Sky.horizon    = glGetUniformLocation(GProgSky, "u_horizon");

	U_Bd.viewProj = glGetUniformLocation(GProgBackdrop, "u_viewProj");
	U_Bd.camPos   = glGetUniformLocation(GProgBackdrop, "u_camPos");
	U_Bd.texA     = glGetUniformLocation(GProgBackdrop, "u_texA");
	U_Bd.texB     = glGetUniformLocation(GProgBackdrop, "u_texB");
	U_Bd.blendB   = glGetUniformLocation(GProgBackdrop, "u_blendB");
	U_Bd.hasB     = glGetUniformLocation(GProgBackdrop, "u_hasB");

	U_Sc.viewProj          = glGetUniformLocation(GProgScene, "u_viewProj");
	U_Sc.lightVP           = glGetUniformLocation(GProgScene, "u_lightVP");
	U_Sc.shadowMap         = glGetUniformLocation(GProgScene, "u_shadowMap");
	U_Sc.shadowTexel       = glGetUniformLocation(GProgScene, "u_shadowTexel");
	U_Sc.albedo            = glGetUniformLocation(GProgScene, "u_albedo");
	U_Sc.hasTex            = glGetUniformLocation(GProgScene, "u_hasTex");
	U_Sc.texSrgb           = glGetUniformLocation(GProgScene, "u_texSrgb");
	U_Sc.matFlags          = glGetUniformLocation(GProgScene, "u_matFlags");
	U_Sc.baseColor         = glGetUniformLocation(GProgScene, "u_baseColor");
	U_Sc.roughness         = glGetUniformLocation(GProgScene, "u_roughness");
	U_Sc.metalness         = glGetUniformLocation(GProgScene, "u_metalness");
	U_Sc.emissiveColor     = glGetUniformLocation(GProgScene, "u_emissiveColor");
	U_Sc.emissiveIntensity = glGetUniformLocation(GProgScene, "u_emissiveIntensity");
	U_Sc.alphaTest         = glGetUniformLocation(GProgScene, "u_alphaTest");
	U_Sc.camPos            = glGetUniformLocation(GProgScene, "u_camPos");
	U_Sc.sunDir            = glGetUniformLocation(GProgScene, "u_sunDir");
	U_Sc.sunColor          = glGetUniformLocation(GProgScene, "u_sunColor");
	U_Sc.sunIntensity      = glGetUniformLocation(GProgScene, "u_sunIntensity");
	U_Sc.ambColor          = glGetUniformLocation(GProgScene, "u_ambColor");
	U_Sc.ambIntensity      = glGetUniformLocation(GProgScene, "u_ambIntensity");
	U_Sc.skyColor          = glGetUniformLocation(GProgScene, "u_skyColor");
	U_Sc.ptPosRange        = glGetUniformLocation(GProgScene, "u_ptPosRange");
	U_Sc.ptColInt          = glGetUniformLocation(GProgScene, "u_ptColInt");
	U_Sc.spPosRange        = glGetUniformLocation(GProgScene, "u_spPosRange");
	U_Sc.spDirCosO         = glGetUniformLocation(GProgScene, "u_spDirCosO");
	U_Sc.spColInt          = glGetUniformLocation(GProgScene, "u_spColInt");
	U_Sc.spCosI            = glGetUniformLocation(GProgScene, "u_spCosI");

	glUseProgram(GProgScene);
	glUniform1i(U_Sc.albedo, 0);
#if UE59_FEAT_SHADOWS
	glUniform1i(U_Sc.shadowMap, 1);
	GProgShadow = LinkProgram(kShadowVS, kShadowFS);
	if (!GProgShadow) return -3;
	U_ShLightVP   = glGetUniformLocation(GProgShadow, "u_lightVP");
	U_ShAlbedo    = glGetUniformLocation(GProgShadow, "u_albedo");
	U_ShAlphaTest = glGetUniformLocation(GProgShadow, "u_alphaTest");
	glUseProgram(GProgShadow);
	glUniform1i(U_ShAlbedo, 0);
	InitShadowTarget(shadowRes > 0 ? shadowRes : 1024);
#else
	(void)shadowRes;
#endif

	glGenVertexArrays(1, &GEmptyVAO);
	glGenBuffers(1, &GInstMatVBO);
	glBindBuffer(GL_ARRAY_BUFFER, GInstMatVBO);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GInstStaging), nullptr, GL_STREAM_DRAW);

#if UE59_FEAT_MOTES
	GProgVfx = LinkProgram(kVfxVS, kVfxFS);
	if (!GProgVfx) return -4;
	U_VfxVP    = glGetUniformLocation(GProgVfx, "u_viewProj");
	U_VfxRight = glGetUniformLocation(GProgVfx, "u_camRight");
	U_VfxUp    = glGetUniformLocation(GProgVfx, "u_camUp");
	U_VfxMode  = glGetUniformLocation(GProgVfx, "u_mode");

	static const float kQuad[8] = { -0.5f, -0.5f,  0.5f, -0.5f, -0.5f,  0.5f,  0.5f,  0.5f };
	glGenVertexArrays(1, &GVfxVAO);
	glGenBuffers(1, &GVfxQuadVBO);
	glGenBuffers(1, &GVfxInstVBO);
	glBindVertexArray(GVfxVAO);
	glBindBuffer(GL_ARRAY_BUFFER, GVfxQuadVBO);
	glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void*)0);
	glBindBuffer(GL_ARRAY_BUFFER, GVfxInstVBO);
	glBufferData(GL_ARRAY_BUFFER, sizeof(UE59VfxBillboard) * MAX_VFX, nullptr, GL_STREAM_DRAW);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(UE59VfxBillboard), (void*)0);
	glVertexAttribDivisor(1, 1);
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(UE59VfxBillboard), (void*)12);
	glVertexAttribDivisor(2, 1);
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(UE59VfxBillboard), (void*)24);
	glVertexAttribDivisor(3, 1);
	glBindVertexArray(0);
	GGlowCount = 0;
	GPaperCount = 0;
#endif

#if UE59_FEAT_BLOOM
	GProgBloomDown = LinkProgram(kFullVS, kBloomDownFS);
	GProgBloomUp   = LinkProgram(kFullVS, kBloomUpFS);
	GProgComp      = LinkProgram(kFullVS, kCompositeFS);
	if (!GProgBloomDown || !GProgBloomUp || !GProgComp) return -5;
	ResizeBloomTargets(GWidth, GHeight);
#endif

	RebuildBackdropCylinder(180.0f, 60.0f, 0.215f);
	UpdateCameraMatrices();

	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glFrontFace(GL_CCW);

	GInited = true;
	return 1;
}

UE59S_API void ue59s_resize(int width, int height)
{
	if (width < 1) width = 1;
	if (height < 1) height = 1;
	GWidth = width;
	GHeight = height;
	if (!GInited) return;
#if UE59_FEAT_BLOOM
	ResizeBloomTargets(GWidth, GHeight);
#endif
	UpdateCameraMatrices();
}

UE59S_API void ue59s_dispose(void)
{
	if (!GInited) return;
	for (int i = 0; i < MAX_MESHES; ++i)
	{
		if (GMeshes[i].vao) glDeleteVertexArrays(1, &GMeshes[i].vao);
		if (GMeshes[i].vbo) glDeleteBuffers(1, &GMeshes[i].vbo);
		if (GMeshes[i].ibo) glDeleteBuffers(1, &GMeshes[i].ibo);
		GMeshes[i] = {};
	}
	for (int i = 0; i < MAX_TEXTURES; ++i)
	{
		if (GTextures[i].id) glDeleteTextures(1, &GTextures[i].id);
		GTextures[i] = {};
	}
	if (GInstMatVBO) { glDeleteBuffers(1, &GInstMatVBO); GInstMatVBO = 0; }
	if (GEmptyVAO) { glDeleteVertexArrays(1, &GEmptyVAO); GEmptyVAO = 0; }
	if (GBackdropVAO) { glDeleteVertexArrays(1, &GBackdropVAO); GBackdropVAO = 0; }
	if (GBackdropVBO) { glDeleteBuffers(1, &GBackdropVBO); GBackdropVBO = 0; }
	if (GBackdropIBO) { glDeleteBuffers(1, &GBackdropIBO); GBackdropIBO = 0; }
	if (GProgSky) { glDeleteProgram(GProgSky); GProgSky = 0; }
	if (GProgBackdrop) { glDeleteProgram(GProgBackdrop); GProgBackdrop = 0; }
	if (GProgScene) { glDeleteProgram(GProgScene); GProgScene = 0; }
#if UE59_FEAT_SHADOWS
	if (GProgShadow) { glDeleteProgram(GProgShadow); GProgShadow = 0; }
	if (GShadowFBO) { glDeleteFramebuffers(1, &GShadowFBO); GShadowFBO = 0; }
	if (GShadowTex) { glDeleteTextures(1, &GShadowTex); GShadowTex = 0; }
#endif
#if UE59_FEAT_MOTES
	if (GProgVfx) { glDeleteProgram(GProgVfx); GProgVfx = 0; }
	if (GVfxVAO) { glDeleteVertexArrays(1, &GVfxVAO); GVfxVAO = 0; }
	if (GVfxQuadVBO) { glDeleteBuffers(1, &GVfxQuadVBO); GVfxQuadVBO = 0; }
	if (GVfxInstVBO) { glDeleteBuffers(1, &GVfxInstVBO); GVfxInstVBO = 0; }
#endif
#if UE59_FEAT_BLOOM
	if (GProgBloomDown) { glDeleteProgram(GProgBloomDown); GProgBloomDown = 0; }
	if (GProgBloomUp) { glDeleteProgram(GProgBloomUp); GProgBloomUp = 0; }
	if (GProgComp) { glDeleteProgram(GProgComp); GProgComp = 0; }
	if (GSceneFBO) { glDeleteFramebuffers(1, &GSceneFBO); GSceneFBO = 0; }
	if (GSceneColorTex) { glDeleteTextures(1, &GSceneColorTex); GSceneColorTex = 0; }
	if (GSceneDepthRB) { glDeleteRenderbuffers(1, &GSceneDepthRB); GSceneDepthRB = 0; }
	for (int i = 0; i < 4; ++i)
	{
		if (GBloomFBO[i]) { glDeleteFramebuffers(1, &GBloomFBO[i]); GBloomFBO[i] = 0; }
		if (GBloomTex[i]) { glDeleteTextures(1, &GBloomTex[i]); GBloomTex[i] = 0; }
	}
#endif
#if defined(__EMSCRIPTEN__)
	if (GWebGL > 0) { emscripten_webgl_destroy_context(GWebGL); GWebGL = 0; }
#endif
	GInited = false;
}

UE59S_API int ue59s_upload_mesh(int slot, const UE59SceneVert* verts, int vertCount,
                                const uint16_t* indices, int indexCount, int dynamicVerts)
{
	if (!GInited || slot < 0 || slot >= MAX_MESHES || !verts || vertCount <= 0 || !indices || indexCount <= 0)
		return 0;

	MeshSlot& m = GMeshes[slot];
	if (!m.vao) glGenVertexArrays(1, &m.vao);
	if (!m.vbo) glGenBuffers(1, &m.vbo);
	if (!m.ibo) glGenBuffers(1, &m.ibo);

	glBindVertexArray(m.vao);
	glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(vertCount * (int)sizeof(UE59SceneVert)), verts,
		dynamicVerts ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(UE59SceneVert), (void*)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(UE59SceneVert), (void*)12);
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(UE59SceneVert), (void*)24);

	// Attach shared instanced mat4 attributes at locations 3..6
	glBindBuffer(GL_ARRAY_BUFFER, GInstMatVBO);
	for (int col = 0; col < 4; ++col)
	{
		glEnableVertexAttribArray((GLuint)(3 + col));
		glVertexAttribPointer((GLuint)(3 + col), 4, GL_FLOAT, GL_FALSE, 64, (void*)(uintptr_t)(col * 16));
		glVertexAttribDivisor((GLuint)(3 + col), 1);
	}

	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m.ibo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(indexCount * (int)sizeof(uint16_t)), indices, GL_STATIC_DRAW);
	glBindVertexArray(0);

	m.vertCount = vertCount;
	m.indexCount = indexCount;
	m.dynamicVerts = dynamicVerts;
	m.valid = true;
	return 1;
}

UE59S_API void ue59s_update_mesh_verts(int slot, const UE59SceneVert* verts, int vertCount)
{
	if (!GInited || slot < 0 || slot >= MAX_MESHES || !GMeshes[slot].valid || !verts || vertCount <= 0) return;
	MeshSlot& m = GMeshes[slot];
	int n = vertCount < m.vertCount ? vertCount : m.vertCount;
	glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
	glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(n * (int)sizeof(UE59SceneVert)), verts);
}

UE59S_API int ue59s_upload_tex(int slot, int width, int height, const uint8_t* rgba, uint32_t flags)
{
	if (!GInited || slot < 0 || slot >= MAX_TEXTURES || width <= 0 || height <= 0 || !rgba) return 0;
	TexSlot& t = GTextures[slot];
	if (!t.id) glGenTextures(1, &t.id);
	glBindTexture(GL_TEXTURE_2D, t.id);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	const uint8_t* src = rgba;
	uint8_t* flipped = nullptr;
	if (flags & UE59_TEX_FLIP_Y)
	{
		size_t rowBytes = (size_t)width * 4u;
		flipped = (uint8_t*)malloc(rowBytes * (size_t)height);
		if (flipped)
		{
			for (int y = 0; y < height; ++y)
				memcpy(flipped + (size_t)y * rowBytes, rgba + (size_t)(height - 1 - y) * rowBytes, rowBytes);
			src = flipped;
		}
	}

	// Always upload as GL_RGBA8 so glGenerateMipmap is 100% legal in WebGL2/GLES3 (sRGB decoded in shader)
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
	if (flipped) free(flipped);

	GLenum wrap = (flags & UE59_TEX_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE;
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	if (flags & UE59_TEX_MIPMAP)
	{
		glGenerateMipmap(GL_TEXTURE_2D);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		if (GMaxAniso > 1.0f)
			glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, GMaxAniso);
	}
	else
	{
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	}

	t.w = width; t.h = height; t.flags = flags; t.valid = true;
	return 1;
}

#if defined(__EMSCRIPTEN__)
UE59S_API int ue59s_upload_tex_js(int slot, int width, int height, uint32_t flags)
{
	if (!GInited || slot < 0 || slot >= MAX_TEXTURES || width <= 0 || height <= 0) return 0;
	TexSlot& t = GTextures[slot];
	if (!t.id) glGenTextures(1, &t.id);
	if (!ue59s_js_tex_image_2d_dom((int)t.id)) return 0;

	GLenum wrap = (flags & UE59_TEX_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE;
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	if (flags & UE59_TEX_MIPMAP)
	{
		glGenerateMipmap(GL_TEXTURE_2D);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		if (GMaxAniso > 1.0f)
			glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, GMaxAniso);
	}
	else
	{
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	}

	t.w = width; t.h = height; t.flags = flags; t.valid = true;
	return 1;
}
#endif

UE59S_API void ue59s_set_material(int slot, int texSlot, uint32_t flags,
                                  float baseR, float baseG, float baseB,
                                  float roughness, float metalness,
                                  float emissiveR, float emissiveG, float emissiveB,
                                  float emissiveIntensity, float alphaTest)
{
	if (slot < 0 || slot >= MAX_MATERIALS) return;
	MatSlot& m = GMats[slot];
	m.texSlot = texSlot;
	m.flags = flags;
	m.base[0] = baseR; m.base[1] = baseG; m.base[2] = baseB;
	m.roughness = roughness;
	m.metalness = metalness;
	m.emissive[0] = emissiveR; m.emissive[1] = emissiveG; m.emissive[2] = emissiveB;
	m.emissiveIntensity = emissiveIntensity;
	m.alphaTest = alphaTest;
	m.valid = true;
}

UE59S_API void ue59s_set_instance(int id, int meshSlot, int matSlot, uint32_t flags, const float* mat4ColMajor)
{
	if (id < 0 || id >= MAX_INSTANCES || !mat4ColMajor) return;
	InstanceSlot& inst = GInstances[id];
	inst.meshSlot = meshSlot;
	inst.matSlot = matSlot;
	inst.flags = flags;
	memcpy(inst.mat, mat4ColMajor, 64);
	inst.used = true;
}

UE59S_API void ue59s_set_instance_visible(int id, int visible)
{
	if (id < 0 || id >= MAX_INSTANCES || !GInstances[id].used) return;
	if (visible) GInstances[id].flags |= UE59_INST_VISIBLE;
	else GInstances[id].flags &= ~UE59_INST_VISIBLE;
}

UE59S_API void ue59s_clear_instances(void)
{
	memset(GInstances, 0, sizeof(GInstances));
}

UE59S_API void ue59s_set_sky(float zenithR, float zenithG, float zenithB,
                             float horizonR, float horizonG, float horizonB)
{
	GSkyZenith  = { zenithR, zenithG, zenithB };
	GSkyHorizon = { horizonR, horizonG, horizonB };
}

UE59S_API void ue59s_set_backdrop(int texSlotA, int texSlotB, float blendB,
                                  float arcDeg, float radius, float horizonV)
{
	GBackdropTexA = texSlotA;
	GBackdropTexB = texSlotB;
	GBackdropBlendB = blendB;
	if (GInited && arcDeg > 1.0f && radius > 1.0f)
		RebuildBackdropCylinder(arcDeg, radius, horizonV);
}

UE59S_API void ue59s_set_sun(float dirX, float dirY, float dirZ,
                             float sunR, float sunG, float sunB, float sunIntensity,
                             float ambR, float ambG, float ambB, float ambIntensity,
                             float skyR, float skyG, float skyB)
{
	GSunDir = V3Norm(V3(dirX, dirY, dirZ));
	GSunCol = { sunR, sunG, sunB };
	GSunInt = sunIntensity;
	GAmbCol = { ambR, ambG, ambB };
	GAmbInt = ambIntensity;
	GSkyLightCol = { skyR, skyG, skyB };
}

UE59S_API void ue59s_set_shadow_bounds(float targetX, float targetY, float targetZ,
                                       float halfExtent, float dist, float nearZ, float farZ)
{
#if UE59_FEAT_SHADOWS
	GShadowTarget = { targetX, targetY, targetZ };
	GShadowHalf = halfExtent;
	GShadowDist = dist;
	GShadowNear = nearZ;
	GShadowFar  = farZ;
#else
	(void)targetX; (void)targetY; (void)targetZ; (void)halfExtent; (void)dist; (void)nearZ; (void)farZ;
#endif
}

UE59S_API void ue59s_set_point_light(int idx, float x, float y, float z,
                                     float r, float g, float b, float intensity, float range)
{
	if (idx < 0 || idx >= MAX_POINT_LIGHTS) return;
	GPointLights[idx] = { { x, y, z }, range, { r, g, b }, intensity };
}

UE59S_API void ue59s_set_spot_light(int idx, float x, float y, float z,
                                    float dirX, float dirY, float dirZ,
                                    float r, float g, float b, float intensity,
                                    float range, float cosOuter, float cosInner)
{
	if (idx < 0 || idx >= MAX_SPOT_LIGHTS) return;
	Vec3 d = V3Norm(V3(dirX, dirY, dirZ));
	GSpotLights[idx] = { { x, y, z }, range, { d.x, d.y, d.z }, cosOuter, { r, g, b }, intensity, cosInner };
}

UE59S_API void ue59s_set_camera(float eyeX, float eyeY, float eyeZ,
                                float tgtX, float tgtY, float tgtZ,
                                float fovYDeg, float nearZ, float farZ)
{
	GCamEye = { eyeX, eyeY, eyeZ };
	GCamTgt = { tgtX, tgtY, tgtZ };
	GCamFov = fovYDeg;
	GCamNear = nearZ;
	GCamFar = farZ;
	UpdateCameraMatrices();
}

UE59S_API int ue59s_project(float wx, float wy, float wz, float* outNdcXyz)
{
	if (!outNdcXyz) return 0;
	const float* m = GViewProj.m;
	float cx = m[0] * wx + m[4] * wy + m[8]  * wz + m[12];
	float cy = m[1] * wx + m[5] * wy + m[9]  * wz + m[13];
	float cz = m[2] * wx + m[6] * wy + m[10] * wz + m[14];
	float cw = m[3] * wx + m[7] * wy + m[11] * wz + m[15];
	if (fabsf(cw) < 1e-6f) { outNdcXyz[0] = outNdcXyz[1] = outNdcXyz[2] = 0.0f; return 0; }
	float invW = 1.0f / cw;
	outNdcXyz[0] = cx * invW;
	outNdcXyz[1] = cy * invW;
	outNdcXyz[2] = cz * invW;
	return (cw > 0.0f && outNdcXyz[2] > -1.0f && outNdcXyz[2] < 1.0f) ? 1 : 0;
}

UE59S_API void ue59s_set_vfx_buffers(const UE59VfxBillboard* glowPtr, int glowCount,
                                     const UE59VfxBillboard* paperPtr, int paperCount)
{
#if UE59_FEAT_MOTES
	GGlowCount = (glowPtr && glowCount > 0) ? (glowCount > MAX_VFX ? MAX_VFX : glowCount) : 0;
	if (GGlowCount > 0) memcpy(GGlowBuf, glowPtr, (size_t)GGlowCount * sizeof(UE59VfxBillboard));
	GPaperCount = (paperPtr && paperCount > 0) ? (paperCount > MAX_VFX ? MAX_VFX : paperCount) : 0;
	if (GPaperCount > 0) memcpy(GPaperBuf, paperPtr, (size_t)GPaperCount * sizeof(UE59VfxBillboard));
#else
	(void)glowPtr; (void)glowCount; (void)paperPtr; (void)paperCount;
#endif
}

UE59S_API void ue59s_render(float dtSeconds)
{
	if (!GInited) return;
	GStatDraws = 0;
	GStatTris = 0;
	GStatInstances = 0;

	// ---- Pass 1: Directional Sun Hardware PCF Shadow Map ----
#if UE59_FEAT_SHADOWS
	Mat4 lightVP = M4Ident();
	{
		Vec3 lightEye = V3Add(GShadowTarget, V3Mul(GSunDir, GShadowDist));
		Vec3 up = (fabsf(GSunDir.y) > 0.96f) ? V3(0.0f, 0.0f, 1.0f) : V3(0.0f, 1.0f, 0.0f);
		Mat4 lView = M4LookAt(lightEye, GShadowTarget, up);
		Mat4 lProj = M4Ortho(-GShadowHalf, GShadowHalf, -GShadowHalf, GShadowHalf, GShadowNear, GShadowFar);
		lightVP = M4Mul(lProj, lView);

		glBindFramebuffer(GL_FRAMEBUFFER, GShadowFBO);
		glViewport(0, 0, GShadowRes, GShadowRes);
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
		glDepthMask(GL_TRUE);
		glEnable(GL_DEPTH_TEST);
		glClear(GL_DEPTH_BUFFER_BIT);
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(2.2f, 4.0f);

		glUseProgram(GProgShadow);
		glUniformMatrix4fv(U_ShLightVP, 1, GL_FALSE, lightVP.m);

		int batches = GatherBatches(true, false);
		for (int b = 0; b < batches; ++b)
		{
			const BatchKey& bk = GBatches[b];
			const MeshSlot& mesh = GMeshes[bk.meshSlot];
			const MatSlot& mat = GMats[bk.matSlot];
			const bool isCutout = (mat.flags & UE59_MAT_ALPHA_CUTOUT) != 0;
			glUniform1f(U_ShAlphaTest, isCutout ? mat.alphaTest : 0.0f);
			if (isCutout && mat.texSlot >= 0 && GTextures[mat.texSlot].valid)
			{
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, GTextures[mat.texSlot].id);
				glDisable(GL_CULL_FACE);
			}
			else
			{
				glEnable(GL_CULL_FACE);
			}
			glBindVertexArray(mesh.vao);
			BindInstanceMatOffset(bk.offset);
			glDrawElementsInstanced(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_SHORT, 0, bk.count);
			GStatDraws++;
			GStatTris += (mesh.indexCount / 3) * bk.count;
		}
		glDisable(GL_POLYGON_OFFSET_FILL);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}
#endif

	// ---- Pass 2: Main Forward Scene ----
#if UE59_FEAT_BLOOM
	glBindFramebuffer(GL_FRAMEBUFFER, GSceneFBO);
#else
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
#endif
	glViewport(0, 0, GWidth, GHeight);
	glDepthMask(GL_TRUE);
	glClearColor(GSkyHorizon.x, GSkyHorizon.y, GSkyHorizon.z, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	Vec3 camFwd = V3Norm(V3Sub(GCamTgt, GCamEye));
	Vec3 camRight = V3Norm(V3Cross(camFwd, V3(0.0f, 1.0f, 0.0f)));
	Vec3 camUp = V3Cross(camRight, camFwd);
	float aspect = (GHeight > 0) ? ((float)GWidth / (float)GHeight) : 1.0f;

	// 2a. Sky Dome Gradient
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glUseProgram(GProgSky);
	glUniform3f(U_Sky.camFwd, camFwd.x, camFwd.y, camFwd.z);
	glUniform3f(U_Sky.camRight, camRight.x, camRight.y, camRight.z);
	glUniform3f(U_Sky.camUp, camUp.x, camUp.y, camUp.z);
	glUniform1f(U_Sky.tanHalfFov, tanf(GCamFov * 0.5f * DEG2RAD));
	glUniform1f(U_Sky.aspect, aspect);
	glUniform3f(U_Sky.zenith, GSkyZenith.x, GSkyZenith.y, GSkyZenith.z);
	glUniform3f(U_Sky.horizon, GSkyHorizon.x, GSkyHorizon.y, GSkyHorizon.z);
	glBindVertexArray(GEmptyVAO);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	GStatDraws++;

	// 2b. Dual-Layer Crossfading Panoramic Backdrop Cylinder
	if (GBackdropTexA >= 0 && GBackdropTexA < MAX_TEXTURES && GTextures[GBackdropTexA].valid)
	{
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glUseProgram(GProgBackdrop);
		glUniformMatrix4fv(U_Bd.viewProj, 1, GL_FALSE, GViewProj.m);
		glUniform3f(U_Bd.camPos, GCamEye.x, GCamEye.y, GCamEye.z);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, GTextures[GBackdropTexA].id);
		glUniform1i(U_Bd.texA, 0);
		int hasB = (GBackdropTexB >= 0 && GBackdropTexB < MAX_TEXTURES && GTextures[GBackdropTexB].valid) ? 1 : 0;
		if (hasB)
		{
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D, GTextures[GBackdropTexB].id);
			glUniform1i(U_Bd.texB, 1);
		}
		glUniform1i(U_Bd.hasB, hasB);
		glUniform1f(U_Bd.blendB, GBackdropBlendB);
		glBindVertexArray(GBackdropVAO);
		glDrawElements(GL_TRIANGLES, GBackdropIndices, GL_UNSIGNED_SHORT, 0);
		GStatDraws++;
		GStatTris += GBackdropIndices / 3;
	}

	// 2c. Opaque + Alpha-Cutout Scene Geometry (Instanced)
	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
	glDisable(GL_BLEND);
	glUseProgram(GProgScene);
	glUniformMatrix4fv(U_Sc.viewProj, 1, GL_FALSE, GViewProj.m);
	glUniform3f(U_Sc.camPos, GCamEye.x, GCamEye.y, GCamEye.z);
	glUniform3f(U_Sc.sunDir, GSunDir.x, GSunDir.y, GSunDir.z);
	glUniform3f(U_Sc.sunColor, GSunCol.x, GSunCol.y, GSunCol.z);
	glUniform1f(U_Sc.sunIntensity, GSunInt);
	glUniform3f(U_Sc.ambColor, GAmbCol.x, GAmbCol.y, GAmbCol.z);
	glUniform1f(U_Sc.ambIntensity, GAmbInt);
	glUniform3f(U_Sc.skyColor, GSkyLightCol.x, GSkyLightCol.y, GSkyLightCol.z);

	float ptPR[MAX_POINT_LIGHTS * 4], ptCI[MAX_POINT_LIGHTS * 4];
	for (int i = 0; i < MAX_POINT_LIGHTS; ++i)
	{
		ptPR[i * 4 + 0] = GPointLights[i].pos[0]; ptPR[i * 4 + 1] = GPointLights[i].pos[1];
		ptPR[i * 4 + 2] = GPointLights[i].pos[2]; ptPR[i * 4 + 3] = GPointLights[i].range;
		ptCI[i * 4 + 0] = GPointLights[i].col[0]; ptCI[i * 4 + 1] = GPointLights[i].col[1];
		ptCI[i * 4 + 2] = GPointLights[i].col[2]; ptCI[i * 4 + 3] = GPointLights[i].intensity;
	}
	glUniform4fv(U_Sc.ptPosRange, MAX_POINT_LIGHTS, ptPR);
	glUniform4fv(U_Sc.ptColInt, MAX_POINT_LIGHTS, ptCI);

	float spPR[MAX_SPOT_LIGHTS * 4], spDC[MAX_SPOT_LIGHTS * 4], spCI[MAX_SPOT_LIGHTS * 4], spI[MAX_SPOT_LIGHTS];
	for (int i = 0; i < MAX_SPOT_LIGHTS; ++i)
	{
		spPR[i * 4 + 0] = GSpotLights[i].pos[0]; spPR[i * 4 + 1] = GSpotLights[i].pos[1];
		spPR[i * 4 + 2] = GSpotLights[i].pos[2]; spPR[i * 4 + 3] = GSpotLights[i].range;
		spDC[i * 4 + 0] = GSpotLights[i].dir[0]; spDC[i * 4 + 1] = GSpotLights[i].dir[1];
		spDC[i * 4 + 2] = GSpotLights[i].dir[2]; spDC[i * 4 + 3] = GSpotLights[i].cosOuter;
		spCI[i * 4 + 0] = GSpotLights[i].col[0]; spCI[i * 4 + 1] = GSpotLights[i].col[1];
		spCI[i * 4 + 2] = GSpotLights[i].col[2]; spCI[i * 4 + 3] = GSpotLights[i].intensity;
		spI[i] = GSpotLights[i].cosInner;
	}
	glUniform4fv(U_Sc.spPosRange, MAX_SPOT_LIGHTS, spPR);
	glUniform4fv(U_Sc.spDirCosO, MAX_SPOT_LIGHTS, spDC);
	glUniform4fv(U_Sc.spColInt, MAX_SPOT_LIGHTS, spCI);
	glUniform1fv(U_Sc.spCosI, MAX_SPOT_LIGHTS, spI);

#if UE59_FEAT_SHADOWS
	glUniformMatrix4fv(U_Sc.lightVP, 1, GL_FALSE, lightVP.m);
	glUniform1f(U_Sc.shadowTexel, 1.0f / (float)GShadowRes);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, GShadowTex);
#endif

	{
		int batches = GatherBatches(false, false);
		int lastMat = -1;
		for (int b = 0; b < batches; ++b)
		{
			const BatchKey& bk = GBatches[b];
			if (bk.matSlot != lastMat)
			{
				ApplyMaterialUniforms(GMats[bk.matSlot]);
				lastMat = bk.matSlot;
			}
			const MeshSlot& mesh = GMeshes[bk.meshSlot];
			glBindVertexArray(mesh.vao);
			BindInstanceMatOffset(bk.offset);
			glDrawElementsInstanced(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_SHORT, 0, bk.count);
			GStatDraws++;
			GStatTris += (mesh.indexCount / 3) * bk.count;
			GStatInstances += bk.count;
		}
	}

	// 2d. Translucent Mipmapped Geometry (e.g. Chain-Link Fence)
	{
		int batches = GatherBatches(false, true);
		if (batches > 0)
		{
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			glDepthMask(GL_FALSE);
			int lastMat = -1;
			for (int b = 0; b < batches; ++b)
			{
				const BatchKey& bk = GBatches[b];
				if (bk.matSlot != lastMat)
				{
					ApplyMaterialUniforms(GMats[bk.matSlot]);
					lastMat = bk.matSlot;
				}
				const MeshSlot& mesh = GMeshes[bk.meshSlot];
				glBindVertexArray(mesh.vao);
				BindInstanceMatOffset(bk.offset);
				glDrawElementsInstanced(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_SHORT, 0, bk.count);
				GStatDraws++;
				GStatTris += (mesh.indexCount / 3) * bk.count;
				GStatInstances += bk.count;
			}
		}
	}

	// 2e. GPU-Instanced Billboard Particles (Additive Glow + Alpha Paper/Confetti/Dust)
#if UE59_FEAT_MOTES
	if (GGlowCount > 0 || GPaperCount > 0)
	{
		glDisable(GL_CULL_FACE);
		glDepthMask(GL_FALSE);
		glEnable(GL_BLEND);
		glUseProgram(GProgVfx);
		glUniformMatrix4fv(U_VfxVP, 1, GL_FALSE, GViewProj.m);
		glUniform3f(U_VfxRight, camRight.x, camRight.y, camRight.z);
		glUniform3f(U_VfxUp, camUp.x, camUp.y, camUp.z);
		glBindVertexArray(GVfxVAO);
		glBindBuffer(GL_ARRAY_BUFFER, GVfxInstVBO);

		if (GPaperCount > 0)
		{
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			glUniform1i(U_VfxMode, 1);
			glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(GPaperCount * (int)sizeof(UE59VfxBillboard)), GPaperBuf);
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, GPaperCount);
			GStatDraws++;
			GStatTris += 2 * GPaperCount;
		}
		if (GGlowCount > 0)
		{
			glBlendFunc(GL_ONE, GL_ONE);
			glUniform1i(U_VfxMode, 0);
			glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(GGlowCount * (int)sizeof(UE59VfxBillboard)), GGlowBuf);
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, GGlowCount);
			GStatDraws++;
			GStatTris += 2 * GGlowCount;
		}
	}
#endif

	glDepthMask(GL_TRUE);
	glDisable(GL_BLEND);

	// ---- Pass 3: Optional Dual-Kawase Bloom + Composite ----
#if UE59_FEAT_BLOOM
	{
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glBindVertexArray(GEmptyVAO);

		glUseProgram(GProgBloomDown);
		GLuint srcTex = GSceneColorTex;
		int sw = GWidth, sh = GHeight;
		for (int i = 0; i < 4; ++i)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, GBloomFBO[i]);
			glViewport(0, 0, GBloomW[i], GBloomH[i]);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, srcTex);
			glUniform1i(glGetUniformLocation(GProgBloomDown, "u_tex"), 0);
			glUniform2f(glGetUniformLocation(GProgBloomDown, "u_texel"), 1.0f / (float)sw, 1.0f / (float)sh);
			glUniform1i(glGetUniformLocation(GProgBloomDown, "u_first"), i == 0 ? 1 : 0);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			srcTex = GBloomTex[i];
			sw = GBloomW[i]; sh = GBloomH[i];
			GStatDraws++;
		}
		glUseProgram(GProgBloomUp);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE);
		for (int i = 2; i >= 0; --i)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, GBloomFBO[i]);
			glViewport(0, 0, GBloomW[i], GBloomH[i]);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, GBloomTex[i + 1]);
			glUniform1i(glGetUniformLocation(GProgBloomUp, "u_tex"), 0);
			glUniform2f(glGetUniformLocation(GProgBloomUp, "u_texel"), 1.0f / (float)GBloomW[i + 1], 1.0f / (float)GBloomH[i + 1]);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			GStatDraws++;
		}
		glDisable(GL_BLEND);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(0, 0, GWidth, GHeight);
		glUseProgram(GProgComp);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, GSceneColorTex);
		glUniform1i(glGetUniformLocation(GProgComp, "u_scene"), 0);
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, GBloomTex[0]);
		glUniform1i(glGetUniformLocation(GProgComp, "u_bloom"), 1);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		GStatDraws++;
	}
#endif

	glBindVertexArray(0);

#if UE59_FEAT_EMBED_BRIDGE && defined(__EMSCRIPTEN__)
	GStatAccumTime += dtSeconds;
	GStatFrames++;
	if (GStatAccumTime >= 0.5f && GStatFrames > 0)
	{
		float avgMs = (GStatAccumTime / (float)GStatFrames) * 1000.0f;
		float fps = (avgMs > 0.01f) ? (1000.0f / avgMs) : 0.0f;
		ue59s_js_emit_metrics(fps, avgMs, GStatDraws, GStatTris, GStatInstances,
#if UE59_FEAT_SHADOWS
			GShadowRes
#else
			0
#endif
		);
		GStatAccumTime = 0.0f;
		GStatFrames = 0;
	}
#else
	(void)dtSeconds;
#endif
}

UE59S_API void ue59s_get_stats(int* outDrawCalls, int* outTriangles, int* outInstances)
{
	if (outDrawCalls) *outDrawCalls = GStatDraws;
	if (outTriangles) *outTriangles = GStatTris;
	if (outInstances) *outInstances = GStatInstances;
}
} // extern "C"
