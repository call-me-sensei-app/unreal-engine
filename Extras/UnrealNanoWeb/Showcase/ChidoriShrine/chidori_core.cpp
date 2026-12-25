// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// CHIDORI SHRINE — Sub-1 MB Modular UE 5.9 Nano-Web Showcase Core (chidori_core.wasm)
// Features:
//  - Stylized Sky Dome + Layered Cloud Sea + Live 3-Preset Time-of-Day (Golden Hour / Sunset / Moonlit)
//  - 1024x1024 4-tap PCF Directional Shadow Map
//  - 2-Band Anime Cel-Shading + Complementary Warm/Cool Shadow Tint + Backlit Sakura SSS
//  - Clip-space Clamped Inverted-Hull Anime Ink Outlines (tinted albedo * shadowTint * 0.45)
//  - 1,600 GPU-Instanced Wind-Wave Grass Blades (1 draw call!) with Player & Slash Shockwave Bending
//  - Reflective Sky-Mirror Koi Pond with Animated Caustics & Shoreline Foam
//  - 14-Bone GPU-Skinned Playable Anime Swordfighter ('Chidori') + 3-Hit Lightning Combo + Dash
//  - Dynamic Luminous Plasma Katana Ribbon Trail (additive triangle strip)
//  - Zero-cost hooks for opt-in standalone Wasm32 side-modules:
//      nano_spring.wasm (Verlet scarf), chidori_physics.wasm (Chaos-Lite crystal shatter),
//      chidori_particles.wasm (Niagara-Lite sakura/sparks/fireflies), chidori_audio.wasm (Koto/blade synth)

#include "chidori_abi.h"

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
	static constexpr int MAX_INSTANCES = 64;
	static constexpr int MAX_GRASS = 2400;
	static constexpr int MAX_SHARDS = 64;
	static constexpr int MAX_PARTICLES = 640;
	static constexpr int MAX_SCARF_VERTS = 24;
	static constexpr int TRAIL_SEGS = 20;
	static constexpr int SHADOW_RES = 1024;
	static constexpr int MAX_BONES = 16;

	struct Vec3 { float x, y, z; };
	struct Mat4 { float m[16]; };

	static inline Vec3 V3(float x, float y, float z) { return { x, y, z }; }
	static inline Vec3 V3Sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	static inline Vec3 V3Add(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	static inline Vec3 V3Mul(Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
	static inline Vec3 V3Lerp(Vec3 a, Vec3 b, float t) { return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t }; }
	static inline float V3Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	static inline Vec3 V3Cross(Vec3 a, Vec3 b)
	{
		return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
	}
	static inline Vec3 V3Norm(Vec3 a)
	{
		const float l = sqrtf(V3Dot(a, a));
		return l > 1e-6f ? V3Mul(a, 1.0f / l) : V3(0.0f, 0.0f, 1.0f);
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
	static Vec3 M4MulPt(const Mat4& m, Vec3 p)
	{
		return {
			m.m[0] * p.x + m.m[4] * p.y + m.m[8]  * p.z + m.m[12],
			m.m[1] * p.x + m.m[5] * p.y + m.m[9]  * p.z + m.m[13],
			m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14]
		};
	}
	static Mat4 M4Trans(float x, float y, float z) { Mat4 r = M4Ident(); r.m[12] = x; r.m[13] = y; r.m[14] = z; return r; }
	static Mat4 M4RotX(float a) { Mat4 r = M4Ident(); float c = cosf(a), s = sinf(a); r.m[5]=c; r.m[6]=s; r.m[9]=-s; r.m[10]=c; return r; }
	static Mat4 M4RotY(float a) { Mat4 r = M4Ident(); float c = cosf(a), s = sinf(a); r.m[0]=c; r.m[2]=-s; r.m[8]=s; r.m[10]=c; return r; }
	static Mat4 M4RotZ(float a) { Mat4 r = M4Ident(); float c = cosf(a), s = sinf(a); r.m[0]=c; r.m[1]=s; r.m[4]=-s; r.m[5]=c; return r; }
	static Mat4 M4TRS(float px, float py, float pz, float yawDeg, float sx, float sy, float sz)
	{
		const float c = cosf(yawDeg * DEG2RAD), s = sinf(yawDeg * DEG2RAD);
		Mat4 r = {};
		r.m[0] = c * sx;  r.m[1] = s * sx;
		r.m[4] = -s * sy; r.m[5] = c * sy;
		r.m[10] = sz;
		r.m[12] = px; r.m[13] = py; r.m[14] = pz; r.m[15] = 1.0f;
		return r;
	}
	static Mat4 M4LookAt(Vec3 eye, Vec3 tgt, Vec3 up)
	{
		Vec3 f = V3Norm(V3Sub(tgt, eye));
		Vec3 r = V3Norm(V3Cross(f, up));
		Vec3 u = V3Cross(r, f);
		Mat4 m = M4Ident();
		m.m[0]=r.x; m.m[4]=r.y; m.m[8]=r.z;   m.m[12]=-V3Dot(r,eye);
		m.m[1]=u.x; m.m[5]=u.y; m.m[9]=u.z;   m.m[13]=-V3Dot(u,eye);
		m.m[2]=-f.x; m.m[6]=-f.y; m.m[10]=-f.z; m.m[14]=V3Dot(f,eye);
		return m;
	}
	static Mat4 M4Persp(float fovYDeg, float aspect, float zn, float zf)
	{
		float f = 1.0f / tanf(fovYDeg * 0.5f * DEG2RAD);
		Mat4 m = {};
		m.m[0] = f / aspect; m.m[5] = f;
		m.m[10] = (zf + zn) / (zn - zf); m.m[11] = -1.0f;
		m.m[14] = (2.0f * zf * zn) / (zn - zf);
		return m;
	}
	static Mat4 M4Ortho(float l, float r, float b, float t, float n, float f)
	{
		Mat4 m = M4Ident();
		m.m[0]=2.0f/(r-l); m.m[5]=2.0f/(t-b); m.m[10]=-2.0f/(f-n);
		m.m[12]=-(r+l)/(r-l); m.m[13]=-(t+b)/(t-b); m.m[14]=-(f+n)/(f-n);
		return m;
	}

	// ---- Exact 3-Preset Stylized Anime Palettes (Claude Opus High Art Direction!) ----
	struct TodPalette
	{
		Vec3 zenith, midSky, horizon, cloudLit, cloudShadow, sunColor, shadowTint, fogColor, lanternGlow, sunDir;
		float nightBlend;
	};

	static const TodPalette kPalettes[3] = {
		// 0: Golden Hour (Sun peeking right behind Torii gate kasagi!)
		{
			{ 0.227f, 0.435f, 0.690f }, // zenith      #3A6FB0
			{ 0.553f, 0.722f, 0.878f }, // midSky      #8DB8E0
			{ 1.000f, 0.827f, 0.604f }, // horizon     #FFD39A
			{ 1.000f, 0.945f, 0.839f }, // cloudLit    #FFF1D6
			{ 0.604f, 0.561f, 0.722f }, // cloudShadow #9A8FB8
			{ 1.000f, 0.784f, 0.451f }, // sunColor    #FFC873
			{ 0.353f, 0.435f, 0.659f }, // shadowTint  #5A6FA8
			{ 0.949f, 0.788f, 0.627f }, // fogColor    #F2C9A0
			{ 1.000f, 0.702f, 0.278f }, // lanternGlow #FFB347
			{ -0.960f, 0.080f, 0.268f },// sunDir (low golden sun behind Torii!)
			0.12f
		},
		// 1: Crimson Sunset
		{
			{ 0.169f, 0.118f, 0.310f }, // zenith      #2B1E4F
			{ 0.635f, 0.251f, 0.416f }, // midSky      #A2406A
			{ 1.000f, 0.478f, 0.239f }, // horizon     #FF7A3D
			{ 1.000f, 0.702f, 0.541f }, // cloudLit    #FFB38A
			{ 0.369f, 0.227f, 0.431f }, // cloudShadow #5E3A6E
			{ 1.000f, 0.353f, 0.180f }, // sunColor    #FF5A2E
			{ 0.290f, 0.165f, 0.416f }, // shadowTint  #4A2A6A
			{ 0.851f, 0.400f, 0.478f }, // fogColor    #D9667A
			{ 1.000f, 0.541f, 0.227f }, // lanternGlow #FF8A3A
			{ -0.975f, 0.095f, 0.195f },// sunDir (dramatic sunset behind Torii beam!)
			0.52f
		},
		// 2: Moonlit Shrine (Lanterns + plasma katana become the glowing focal point!)
		{
			{ 0.027f, 0.043f, 0.122f }, // zenith      #070B1F
			{ 0.106f, 0.165f, 0.333f }, // midSky      #1B2A55
			{ 0.243f, 0.353f, 0.549f }, // horizon     #3E5A8C
			{ 0.663f, 0.769f, 0.941f }, // cloudLit    #A9C4F0
			{ 0.102f, 0.133f, 0.251f }, // cloudShadow #1A2240
			{ 0.749f, 0.831f, 1.000f }, // sunColor    #BFD4FF (moon)
			{ 0.082f, 0.125f, 0.282f }, // shadowTint  #152048
			{ 0.137f, 0.204f, 0.369f }, // fogColor    #23345E
			{ 1.000f, 0.639f, 0.278f }, // lanternGlow #FFA347
			{ -0.930f, 0.140f, 0.340f },// moonDir
			1.00f
		},
	};

	static TodPalette LerpPalette(const TodPalette& a, const TodPalette& b, float t)
	{
		return {
			V3Lerp(a.zenith, b.zenith, t),
			V3Lerp(a.midSky, b.midSky, t),
			V3Lerp(a.horizon, b.horizon, t),
			V3Lerp(a.cloudLit, b.cloudLit, t),
			V3Lerp(a.cloudShadow, b.cloudShadow, t),
			V3Lerp(a.sunColor, b.sunColor, t),
			V3Lerp(a.shadowTint, b.shadowTint, t),
			V3Lerp(a.fogColor, b.fogColor, t),
			V3Lerp(a.lanternGlow, b.lanternGlow, t),
			V3Norm(V3Lerp(a.sunDir, b.sunDir, t)),
			a.nightBlend + (b.nightBlend - a.nightBlend) * t
		};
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

	// Opus Sky + Cloud Sea + Starfield (Moonlit) + Sun Halo in 1 single pass (~28 ALU)!
	static const char* kSkyFS = R"(#version 300 es
precision highp float;
in vec2 v_ndc;
uniform vec3 u_camFwd, u_camRight, u_camUp;
uniform float u_tanHalfFov, u_aspect, u_time, u_night;
uniform vec3 u_sunDir, u_zenith, u_midSky, u_horizon, u_cloudLit, u_cloudShadow, u_sunColor, u_fogColor;
out vec4 fragColor;
void main() {
	vec3 d = normalize(u_camFwd + v_ndc.x * u_aspect * u_tanHalfFov * u_camRight + v_ndc.y * u_tanHalfFov * u_camUp);
	float h = d.z;
	float s = max(dot(d, normalize(u_sunDir)), 0.0);
	vec3 c = mix(u_horizon, u_midSky, smoothstep(0.0, 0.25, max(h, 0.0)));
	c = mix(c, u_zenith, smoothstep(0.25, 0.90, max(h, 0.0)));
	// Sun / Moon disc & warm atmospheric halo behind Torii gate
	c += u_sunColor * (pow(s, 9.0) * 0.45 + pow(s, 96.0) * 0.65 + smoothstep(0.9985, 0.9996, s) * 1.35);
	// Subtle upper-sky drifting clouds
	if (h > 0.03) {
		vec2 cp = d.xy / (h + 0.18) * 1.15 + vec2(u_time * 0.014, u_time * 0.006);
		float cn = sin(cp.x * 2.2 + sin(cp.y * 1.7)) * sin(cp.y * 2.1 + sin(cp.x * 1.4));
		float cmask = smoothstep(0.32, 0.78, cn) * smoothstep(0.03, 0.22, h) * (1.0 - smoothstep(0.55, 0.95, h));
		c = mix(c, mix(u_cloudShadow, u_cloudLit, 0.55 + 0.45 * s), cmask * 0.42);
	}
	// Moonlit shrine twinkling stars
	if (u_night > 0.35 && h > 0.12) {
		vec2 st = floor(d.xy / (h + 0.3) * 140.0);
		float rnd = fract(sin(dot(st, vec2(127.1, 311.7))) * 43758.5453);
		float star = step(0.994, rnd) * (0.6 + 0.4 * sin(u_time * 3.0 + rnd * 60.0));
		c += vec3(0.85, 0.92, 1.0) * star * smoothstep(0.35, 0.9, u_night) * smoothstep(0.12, 0.45, h);
	}
	// Stylized floating cloud sea BELOW the island horizon!
	if (h < 0.0) {
		vec2 p = d.xy / (0.025 - h) * 0.36 + vec2(u_time * 0.022, -u_time * 0.011);
		float n = sin(p.x * 3.0 + sin(p.y * 2.1)) * sin(p.y * 2.7 + sin(p.x * 1.7));
		vec3 cl = mix(u_cloudShadow, u_cloudLit, smoothstep(-0.22, 0.60, n) * (0.62 + 0.38 * s));
		c = mix(cl, u_fogColor, exp(h * 11.0));
	}
	// Kill 8-bit sky gradient banding
	c += (fract(sin(dot(gl_FragCoord.xy, vec2(12.9898, 78.233))) * 43758.5453) - 0.5) / 255.0;
	fragColor = vec4(clamp(c, 0.0, 1.0), 1.0);
})";

	static const char* kStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
uniform mat4 u_model, u_vp, u_lightVP;
out vec3 v_worldPos, v_worldNorm;
out vec2 v_uv;
out vec4 v_lightPos;
void main() {
	vec4 wp = u_model * vec4(a_pos, 1.0);
	v_worldPos = wp.xyz;
	v_worldNorm = normalize(mat3(u_model) * a_norm);
	v_uv = a_uv;
	v_lightPos = u_lightVP * vec4(wp.xyz + v_worldNorm * 8.0, 1.0);
	gl_Position = u_vp * wp;
})";

	static const char* kSkinnedVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec4 a_joints;
layout(location = 3) in vec4 a_weights;
layout(location = 4) in vec2 a_uv;
uniform mat4 u_model, u_vp, u_lightVP;
uniform mat4 u_bones[16];
out vec3 v_worldPos, v_worldNorm;
out vec2 v_uv;
out vec4 v_lightPos;
void main() {
	ivec4 j = ivec4(a_joints);
	mat4 skin = u_bones[j.x]*a_weights.x + u_bones[j.y]*a_weights.y + u_bones[j.z]*a_weights.z + u_bones[j.w]*a_weights.w;
	vec4 wp = u_model * (skin * vec4(a_pos, 1.0));
	v_worldPos = wp.xyz;
	v_worldNorm = normalize(mat3(u_model) * (mat3(skin) * a_norm));
	v_uv = a_uv;
	v_lightPos = u_lightVP * vec4(wp.xyz + v_worldNorm * 8.0, 1.0);
	gl_Position = u_vp * wp;
})";

	// Clip-space clamped inverted-hull anime ink outline (Static + Skinned)
	static const char* kOutlineStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
uniform mat4 u_model, u_vp;
uniform vec2 u_res;
uniform float u_pxWidth;
void main() {
	vec4 wp = u_model * vec4(a_pos, 1.0);
	vec3 wn = normalize(mat3(u_model) * a_norm);
	vec4 cp = u_vp * wp;
	vec2 cn = (u_vp * vec4(wn, 0.0)).xy;
	float cl = length(cn);
	if (cl > 1e-4) cn /= cl;
	float px = u_pxWidth * clamp(520.0 / max(cp.w, 1.0), 0.65, 1.45);
	cp.xy += cn * (px * 2.0 / u_res) * cp.w;
	gl_Position = cp;
})";

	static const char* kOutlineSkinnedVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec4 a_joints;
layout(location = 3) in vec4 a_weights;
uniform mat4 u_model, u_vp;
uniform mat4 u_bones[16];
uniform vec2 u_res;
uniform float u_pxWidth;
void main() {
	ivec4 j = ivec4(a_joints);
	mat4 skin = u_bones[j.x]*a_weights.x + u_bones[j.y]*a_weights.y + u_bones[j.z]*a_weights.z + u_bones[j.w]*a_weights.w;
	vec4 wp = u_model * (skin * vec4(a_pos, 1.0));
	vec3 wn = normalize(mat3(u_model) * (mat3(skin) * a_norm));
	vec4 cp = u_vp * wp;
	vec2 cn = (u_vp * vec4(wn, 0.0)).xy;
	float cl = length(cn);
	if (cl > 1e-4) cn /= cl;
	float px = u_pxWidth * clamp(480.0 / max(cp.w, 1.0), 0.70, 1.50);
	cp.xy += cn * (px * 2.0 / u_res) * cp.w;
	gl_Position = cp;
})";

	static const char* kOutlineFS = R"(#version 300 es
precision mediump float;
uniform vec3 u_outlineColor;
out vec4 fragColor;
void main() { fragColor = vec4(u_outlineColor, 1.0); }
)";

	static const char* kShadowStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
uniform mat4 u_model, u_lightVP;
void main() { gl_Position = u_lightVP * u_model * vec4(a_pos, 1.0); }
)";

	static const char* kShadowSkinnedVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec4 a_joints;
layout(location = 3) in vec4 a_weights;
uniform mat4 u_model, u_lightVP;
uniform mat4 u_bones[16];
void main() {
	ivec4 j = ivec4(a_joints);
	mat4 skin = u_bones[j.x]*a_weights.x + u_bones[j.y]*a_weights.y + u_bones[j.z]*a_weights.z + u_bones[j.w]*a_weights.w;
	gl_Position = u_lightVP * u_model * (skin * vec4(a_pos, 1.0));
})";

	static const char* kShadowFS = R"(#version 300 es
precision mediump float;
void main() {}
)";

	// Stylized Anime Cel + Complementary Shadow Tint + Sakura SSS + Reflective Koi Pond!
	static const char* kLitFS = R"(#version 300 es
precision highp float;
in vec3 v_worldPos, v_worldNorm;
in vec2 v_uv;
in vec4 v_lightPos;

uniform vec3 u_color, u_camPos, u_sunDir, u_sunColor, u_shadowTint, u_fogColor, u_horizon, u_zenith, u_lanternGlow;
uniform float u_roughness, u_time, u_night;
uniform int u_flags;
uniform sampler2D u_shadowMap;
out vec4 fragColor;

float SamplePCF(vec4 lp, float ndl) {
	vec3 p = lp.xyz / lp.w * 0.5 + 0.5;
	if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0 || p.z > 1.0) return 1.0;
	float b = max(0.0055 * (1.0 - max(ndl, 0.0)), 0.0028);
	float t = 1.0 / 1024.0;
	float s = 0.0;
	s += (p.z - b <= texture(u_shadowMap, p.xy + vec2(-t,-t)).r) ? 1.0 : 0.0;
	s += (p.z - b <= texture(u_shadowMap, p.xy + vec2( t,-t)).r) ? 1.0 : 0.0;
	s += (p.z - b <= texture(u_shadowMap, p.xy + vec2(-t, t)).r) ? 1.0 : 0.0;
	s += (p.z - b <= texture(u_shadowMap, p.xy + vec2( t, t)).r) ? 1.0 : 0.0;
	return s * 0.25;
}

void main() {
	vec3 N = normalize(v_worldNorm);
	vec3 V = normalize(u_camPos - v_worldPos);
	vec3 L = normalize(u_sunDir);
	float sh = SamplePCF(v_lightPos, dot(N, L));

	// ---- Reflective Sky-Mirror Koi Pond (~22 ALU, Opus shader!) ----
	if ((u_flags & 8) != 0) {
		vec2 p = v_worldPos.xy * 0.045;
		float c = sin(p.x + u_time * 1.4 + sin(p.y * 1.3)) + sin(p.y * 1.1 - u_time * 1.1 + sin(p.x * 0.9));
		vec3 nw = normalize(vec3(c * 0.045, c * 0.035, 1.0));
		vec3 R = reflect(-V, nw);
		vec3 sky = mix(u_horizon, u_zenith, sqrt(max(R.z, 0.0)));
		float fres = 0.08 + 0.92 * pow(1.0 - max(V.z, 0.0), 4.0);
		float shore = clamp(1.0 - length(v_uv - 0.5) * 2.0, 0.0, 1.0);
		vec3 deep = mix(vec3(0.06, 0.22, 0.34), vec3(0.14, 0.46, 0.58), shore) * mix(1.0, 0.45, u_night);
		vec3 col = mix(deep + smoothstep(1.35, 1.9, abs(c)) * u_sunColor * 0.35, sky, fres);
		col += vec3(0.95, 0.98, 1.0) * step(fract(shore * 4.0 - u_time * 0.35), 0.14) * (1.0 - shore) * 0.72;
		// Subtle warm golden koi fish silhouettes gliding under surface!
		float koi = smoothstep(0.92, 0.98, sin(v_worldPos.x * 0.03 + u_time) * cos(v_worldPos.y * 0.03 - u_time * 0.7));
		col = mix(col, vec3(1.0, 0.45, 0.16), koi * 0.45 * shore);
		fragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
		return;
	}

	vec3 albedo = u_color;
	bool isKatanaBlade = false;

	// Hero multi-part stylized anime palette decoded from UV.x (0 textures!)
	if ((u_flags & 128) != 0) {
		if (v_uv.x < 0.25) {
			albedo = vec3(0.11, 0.13, 0.23); // Deep indigo hakama / ronin shadow cloth
		} else if (v_uv.x < 0.50) {
			albedo = vec3(0.95, 0.94, 0.90); // Crisp ivory haori tunic
		} else if (v_uv.x < 0.75) {
			albedo = vec3(0.86, 0.66, 0.26); // Lacquered shrine gold kasa & obi trim
		} else {
			albedo = vec3(0.32, 0.95, 1.00); // Electric plasma katana blade!
			isKatanaBlade = true;
		}
	}
	// Emerald plateau rolling sun patches & stone rim
	if ((u_flags & 32) != 0) {
		float gwave = sin(v_worldPos.x * 0.006 + v_worldPos.y * 0.004 - u_time * 1.4) * 0.5 + 0.5;
		float rad = length(v_worldPos.xy);
		albedo = mix(vec3(0.14, 0.44, 0.22), vec3(0.30, 0.66, 0.26), gwave * 0.65 + 0.2);
		float rim = smoothstep(690.0, 755.0, rad);
		albedo = mix(albedo, vec3(0.42, 0.44, 0.48), rim);
	}
	// Floating cliff rock strata shading
	if ((u_flags & 64) != 0) {
		float strata = smoothstep(-280.0, 0.0, v_worldPos.z);
		albedo = mix(u_shadowTint * 0.65, albedo * (0.85 + 0.2 * sin(v_worldPos.z * 0.04)), strata);
	}

	// 2-Band Anime Cel Shading with Complementary Cool/Warm Shadow Tint!
	float ndl = dot(N, L);
	float cel = smoothstep(-0.02, 0.06, ndl) * mix(0.22, 1.0, sh);
	vec3 shadowCol = albedo * mix(u_shadowTint, albedo, 0.30) * mix(0.92, 0.55, u_night);
	vec3 litCol = albedo * mix(u_sunColor * 1.15, u_sunColor * 0.72, u_night);
	vec3 c = mix(shadowCol, litCol, cel);

	// Crisp specular + Anime Rim Light
	vec3 H = normalize(L + V);
	float spec = pow(max(dot(N, H), 0.0), mix(72.0, 14.0, u_roughness)) * (1.0 - u_roughness) * 0.55 * cel;
	float rim = pow(1.0 - max(dot(N, V), 0.0), 3.6) * (0.25 + 0.75 * cel);
	c += u_sunColor * (spec + rim * (((u_flags & 128) != 0) ? 0.65 : 0.28));

	// Backlit translucent Sakura Cherry Blossom Canopy SSS!
	if ((u_flags & 16) != 0) {
		float sss = pow(max(dot(V, -L), 0.0), 3.5);
		c += vec3(1.0, 0.58, 0.76) * sss * (0.55 + 0.35 * (1.0 - cel));
		c = mix(c, vec3(1.0, 0.86, 0.92), smoothstep(0.4, 0.95, N.z) * 0.22);
	}

	// Warm lantern fireboxes & glowing spirit crystals / plasma katana!
	if ((u_flags & 1024) != 0) {
		float pulse = 0.88 + 0.12 * sin(u_time * 6.5 + v_worldPos.x);
		c = u_lanternGlow * (1.25 + 0.95 * u_night) * pulse;
	} else if ((u_flags & 4) != 0 || isKatanaBlade) {
		c = mix(c, albedo * 1.35 + vec3(0.25, 0.35, 0.45), isKatanaBlade ? 0.85 : 0.62);
	}

	// Warm proximity point glow from the 4 shrine lanterns at Sunset/Moonlit!
	if (u_night > 0.25 && (u_flags & 1024) == 0) {
		float d1 = length(v_worldPos.xy - vec2(-385.0, -165.0));
		float d2 = length(v_worldPos.xy - vec2(-385.0,  165.0));
		float d3 = length(v_worldPos.xy - vec2( 210.0, -245.0));
		float d4 = length(v_worldPos.xy - vec2(-110.0,  315.0));
		float dmin = min(min(d1, d2), min(d3, d4));
		float lg = exp(-dmin * 0.0075) * u_night * 0.85;
		c += albedo * u_lanternGlow * lg;
	}

	// Atmospheric distance fog into live horizon
	float dist = length(u_camPos - v_worldPos);
	float fog = clamp(1.0 - exp(-pow(max(0.0, dist - 720.0) * 0.00038, 1.55)), 0.0, 0.88);
	c = mix(c, u_fogColor, fog);

	// Soft filmic shoulder rolloff
	c = c / (vec3(1.0) + c * 0.18);
	fragColor = vec4(clamp(c, 0.0, 1.0), 1.0);
})";

	// ---- GPU-Instanced 1,600-Blade BotW Wind-Wave Grass Shader (1 Draw Call!) ----
	static const char* kGrassVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_bladePos; // x: width, y: height t [0..1], z: curve
layout(location = 1) in vec4 a_inst;     // xyz: world root, w: floor(scale*100)*10 + yawRad

uniform mat4 u_vp, u_lightVP;
uniform float u_time, u_shockR, u_shockAmp, u_night;
uniform vec2 u_playerXY, u_shockXY;
uniform vec3 u_sunColor, u_shadowTint, u_fogColor, u_camPos;
out vec3 v_col;
out vec4 v_lightPos;
out float v_fog;

void main() {
	float t = a_bladePos.y;
	float hScale = floor(a_inst.w * 0.1) * 0.01;
	float ang = a_inst.w - floor(a_inst.w * 0.1) * 10.0;
	float c = cos(ang), s = sin(ang);
	float width = a_bladePos.x * (1.0 - t * 0.80) * 10.5;
	float height = t * 52.0 * hScale;

	vec3 wp = a_inst.xyz;
	wp.x += c * width;
	wp.y += s * width;
	wp.z += height;

	// Opus BotW Wind-Gust Wave Stripes + Radial Player & Shockwave Bending!
	vec2 windDir = normalize(vec2(0.85, 0.52));
	float gust = sin(dot(a_inst.xy, windDir) * 0.0075 - u_time * 2.4) * 0.5 + 0.5;
	vec2 wind = windDir * (gust * 16.0 + 5.5 * sin(a_inst.x * 0.025 + u_time * 4.2));

	// Player feet bend
	vec2 dp = a_inst.xy - u_playerXY;
	float dl = length(dp) + 0.01;
	vec2 push = (dp / dl) * (1.0 - smoothstep(0.0, 115.0, dl)) * 34.0;

	// Expanding golden katana slash shockwave ripple through the meadow!
	vec2 ds = a_inst.xy - u_shockXY;
	float dsl = length(ds) + 0.01;
	float ringDist = (dsl - u_shockR) * 0.015;
	push += (ds / dsl) * exp(-ringDist * ringDist * 3.2) * u_shockAmp * 42.0;

	wp.xy += (wind + push) * (t * t);
	wp.z -= min(length(push) * 0.35, 16.0) * t;

	float seed = fract(sin(dot(a_inst.xy, vec2(12.9898, 78.233))) * 43758.5453);
	vec3 baseG = vec3(0.09, 0.30, 0.15);
	vec3 tipG  = vec3(0.36, 0.72, 0.22);
	vec3 col = mix(baseG, tipG, t) * (0.84 + 0.32 * seed);
	col = mix(col * u_shadowTint * 1.15, col * mix(vec3(1.0), u_sunColor, 0.45), 0.35 + 0.65 * t);
	col += u_sunColor * gust * t * 0.24 * (1.0 - 0.65 * u_night);
	col += vec3(0.35, 0.92, 1.0) * exp(-ringDist * ringDist * 3.2) * u_shockAmp * t * 0.45;

	v_col = col;
	v_lightPos = u_lightVP * vec4(wp, 1.0);
	float dist = length(u_camPos - wp);
	v_fog = clamp(1.0 - exp(-pow(max(0.0, dist - 720.0) * 0.00038, 1.55)), 0.0, 0.85);
	gl_Position = u_vp * vec4(wp, 1.0);
})";

	static const char* kGrassFS = R"(#version 300 es
precision highp float;
in vec3 v_col;
in vec4 v_lightPos;
in float v_fog;
uniform vec3 u_shadowTint, u_fogColor;
uniform sampler2D u_shadowMap;
out vec4 fragColor;
void main() {
	vec3 p = v_lightPos.xyz / v_lightPos.w * 0.5 + 0.5;
	float sh = 1.0;
	if (p.x >= 0.0 && p.x <= 1.0 && p.y >= 0.0 && p.y <= 1.0 && p.z <= 1.0) {
		sh = (p.z - 0.004 <= texture(u_shadowMap, p.xy).r) ? 1.0 : 0.45;
	}
	vec3 c = mix(v_col * mix(u_shadowTint, vec3(1.0), 0.25), v_col, sh);
	c = mix(c, u_fogColor, v_fog);
	fragColor = vec4(clamp(c, 0.0, 1.0), 1.0);
})";

	// ---- Flowing Plasma Katana Slash Ribbon & Sakura/Spark Particle Shaders ----
	static const char* kTrailVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec4 a_posAlpha;
layout(location = 1) in vec2 a_uv;
uniform mat4 u_vp;
out float v_alpha;
out vec2 v_uv;
void main() {
	v_alpha = a_posAlpha.w;
	v_uv = a_uv;
	gl_Position = u_vp * vec4(a_posAlpha.xyz, 1.0);
})";

	static const char* kTrailFS = R"(#version 300 es
precision mediump float;
in float v_alpha;
in vec2 v_uv;
out vec4 fragColor;
void main() {
	float edge = smoothstep(0.0, 0.35, v_uv.x);
	vec3 core = mix(vec3(0.30, 0.48, 1.0), vec3(0.85, 0.98, 1.0), edge);
	float a = v_alpha * edge * (1.0 - v_uv.y * 0.85);
	fragColor = vec4(core * 1.4, a);
})";

	static const char* kVfxVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec4 a_posSize;
layout(location = 1) in vec4 a_color;
uniform mat4 u_vp;
uniform float u_ptScale;
out vec4 v_color;
void main() {
	vec4 clip = u_vp * vec4(a_posSize.xyz, 1.0);
	gl_Position = clip;
	gl_PointSize = clamp((a_posSize.w * u_ptScale) / max(clip.w, 1.0), 2.5, 58.0);
	v_color = a_color;
})";

	static const char* kVfxFS = R"(#version 300 es
precision mediump float;
in vec4 v_color;
out vec4 fragColor;
void main() {
	vec2 d = gl_PointCoord * 2.0 - 1.0;
	if (v_color.a < 0.0) {
		// Elongated soft pink sakura petal shape!
		vec2 q = vec2(d.x * 1.35, d.y * 0.85);
		float r2 = dot(q, q);
		if (r2 > 1.0) discard;
		float a = (1.0 - r2 * 0.65) * (-v_color.a);
		fragColor = vec4(v_color.rgb, a);
	} else {
		float r2 = dot(d, d);
		if (r2 > 1.0) discard;
		float soft = pow(1.0 - r2, 1.9);
		fragColor = vec4(v_color.rgb * (1.2 + 0.9 * soft), v_color.a * soft);
	}
})";

	struct GpuMesh { GLuint vao = 0, vbo = 0, ibo = 0; uint32_t idxCount = 0, flags = 0; };

	struct TrailPt { Vec3 hilt, tip; float age; };

	struct State
	{
		EMSCRIPTEN_WEBGL_CONTEXT_HANDLE gl = 0;
		int w = 1280, h = 720;
		bool ready = false;
		bool autoDemo = true;
		uint32_t activeModMask = 0x1Fu; // bit0:core bit1:spring bit2:physics bit3:particles bit4:audio

		GLuint pSky = 0, pStatic = 0, pSkinned = 0, pOutS = 0, pOutSk = 0, pShadS = 0, pShadSk = 0;
		GLuint pGrass = 0, pTrail = 0, pVfx = 0;
		GLuint emptyVao = 0, shadowFbo = 0, shadowTex = 0;
		GLuint grassVao = 0, grassBladeVbo = 0, grassInstVbo = 0;
		GLuint scarfVao = 0, scarfVbo = 0;
		GLuint trailVao = 0, trailVbo = 0;
		GLuint vfxVao = 0, vfxVbo = 0;

		GpuMesh meshes[MAX_MESHES];
		int meshCount = 0;
		ChidoriInstance instances[MAX_INSTANCES];
		int instCount = 0;
		int grassCount = 0;
		int crystalMeshIdx = 9;
		int heroInstIdx = -1;

		// Dynamic side-module data
		ChidoriSpringVert scarfVerts[MAX_SCARF_VERTS];
		int scarfVertCount = 0;
		ChidoriShard shards[MAX_SHARDS];
		int shardCount = 0;
		ChidoriParticle particles[MAX_PARTICLES];
		int particleCount = 0;

		// Sword slash trail ring
		TrailPt trail[TRAIL_SEGS];
		int trailCount = 0;

		// Playable Chidori state
		float time = 0.0f;
		float heroX = 0.0f, heroY = 0.0f, heroZ = 22.0f, heroYaw = 180.0f;
		float moveInX = 0.0f, moveInY = 0.0f;
		float slashTimer = 0.0f;
		int comboStep = 0;
		float dashTimer = 0.0f;
		float hitStop = 0.0f;
		float camShake = 0.0f;
		float autoSlashCd = 1.15f; // Auto-triggers dramatic slash shortly after boot!
		float shockX = 0.0f, shockY = 0.0f, shockR = 999.0f, shockAmp = 0.0f;
		float crystalCooldown[6] = {};

		// Camera & Time-of-Day morphing
		float todTarget = 0.0f; // 0=Golden Hour, 1=Sunset, 2=Moonlit
		float todCur = 0.0f;
		float userYaw = 0.0f;
		float userPitch = 0.0f;

		// Metrics
		float fps = 60.0f, avgMs = 16.67f;
		int drawCalls = 0, tris = 0;
		int frameAcc = 0; float timeAcc = 0.0f;
		char gpu[128] = "WebGL2";
	};

	static State G;

	// ---- 14-Bone Skeletal Rig & 3-Hit Lightning Katana Combo Animator ----
	static constexpr int kParent[14] = { -1,0,1,2, 2,4,2,6, 0,8,9, 0,11,12 };
	static constexpr float kBind[14][3] = {
		{0,0,92},{0,0,110},{0,0,134},{0,0,156},
		{0,21,144},{0,23,116},{0,-21,144},{0,-23,116},
		{0,11,88},{0,11,46},{0,11,8},
		{0,-11,88},{0,-11,46},{0,-11,8},
	};

	static void EvalChidoriBones(Mat4 outSkin[MAX_BONES], Mat4& outHandWorld)
	{
		float rx[14] = {}, ry[14] = {}, rz[14] = {};
		float dz = 0.0f, dx = 0.0f;
		const float speed = sqrtf(G.moveInX * G.moveInX + G.moveInY * G.moveInY);

		if (G.slashTimer > 0.0f)
		{
			// Explosive 3-Hit Anime Lightning Katana Combo!
			const float p = 1.0f - (G.slashTimer / 0.44f); // 0 -> 1
			const float arc = sinf(p * PI_F);
			const float sweep = -1.35f + 2.85f * (1.0f - powf(1.0f - p, 2.6f));
			const float dir = (G.comboStep % 2 == 0) ? 1.0f : -1.0f;
			dz = -12.0f * arc;
			dx = 22.0f * arc;
			rz[0] = 0.45f * sweep * dir;
			rz[1] = 0.35f * sweep * dir;
			rz[2] = 0.55f * sweep * dir;
			ry[1] = 0.24f * arc;
			rz[3] = -0.75f * sweep * dir; // Head stays locked onto target
			// Sword arm sweeping slash!
			ry[6] = -1.45f + 0.55f * cosf(p * PI_F);
			rz[6] = sweep * 1.15f * dir;
			rx[6] = (G.comboStep == 2) ? 0.65f * arc : -0.35f * dir;
			ry[7] = -0.32f;
			// Left counter-balance guard arm
			ry[4] = -0.65f - 0.35f * arc;
			rx[4] = 0.55f;
			ry[5] = -1.10f;
			// Deep athletic lunge stance
			ry[8]  = -0.52f * arc; ry[9]  = 0.68f * arc;
			ry[11] =  0.48f * arc; ry[12] = 0.45f * arc;
		}
		else if (G.dashTimer > 0.0f || speed > 0.1f)
		{
			const float w = G.time * 9.5f;
			const float s = sinf(w), c = cosf(w);
			dz = -4.0f + 7.5f * fabsf(s);
			ry[1] = 0.28f; // Dramatic anime sprint lean!
			rz[2] = -0.25f * s;
			ry[4] =  0.85f * s; ry[5] = -1.15f;
			ry[6] = -0.55f - 0.35f * s; ry[7] = -0.35f; // Trailing katana swept back!
			ry[8] = -0.82f * s; ry[9]  = 0.20f + 0.90f * fmaxf(0.0f,  c);
			ry[11]=  0.82f * s; ry[12] = 0.20f + 0.90f * fmaxf(0.0f, -c);
		}
		else
		{
			// Iconic Ronin Ready Stance (gentle breathing + lowered poised katana!)
			const float b = sinf(G.time * 2.0f);
			dz = -4.0f + 1.8f * b;
			rz[0] = 0.22f; rz[2] = 0.18f; rz[3] = -0.36f;
			ry[1] = 0.08f;
			ry[4] = -0.32f; rx[4] = 0.28f; ry[5] = -0.85f;
			ry[6] = -0.42f + 0.05f * b; rx[6] = -0.22f; rz[6] = -0.28f; ry[7] = -0.35f;
			ry[8] = -0.18f; ry[9] = 0.28f;
			ry[11]=  0.16f; ry[12]= 0.24f;
		}

		Mat4 world[14];
		for (int i = 0; i < 14; ++i)
		{
			int p = kParent[i];
			float ox = kBind[i][0] - (p >= 0 ? kBind[p][0] : 0.0f);
			float oy = kBind[i][1] - (p >= 0 ? kBind[p][1] : 0.0f);
			float oz = kBind[i][2] - (p >= 0 ? kBind[p][2] : 0.0f);
			if (p < 0) { ox += dx; oz += dz; }
			Mat4 loc = M4Trans(ox, oy, oz);
			if (rz[i] != 0.0f) loc = M4Mul(loc, M4RotZ(rz[i]));
			if (ry[i] != 0.0f) loc = M4Mul(loc, M4RotY(ry[i]));
			if (rx[i] != 0.0f) loc = M4Mul(loc, M4RotX(rx[i]));
			world[i] = p >= 0 ? M4Mul(world[p], loc) : loc;
			outSkin[i] = M4Mul(world[i], M4Trans(-kBind[i][0], -kBind[i][1], -kBind[i][2]));
		}
		outSkin[14] = outSkin[15] = M4Ident();
		outHandWorld = outSkin[7];
	}

	static GLuint CompileShader(GLenum type, const char* src)
	{
		GLuint s = glCreateShader(type);
		glShaderSource(s, 1, &src, nullptr);
		glCompileShader(s);
		return s;
	}
	static GLuint LinkProg(const char* vs, const char* fs)
	{
		GLuint v = CompileShader(GL_VERTEX_SHADER, vs);
		GLuint f = CompileShader(GL_FRAGMENT_SHADER, fs);
		GLuint p = glCreateProgram();
		glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
		glDeleteShader(v); glDeleteShader(f);
		return p;
	}

	static void SetupShadow()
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
		GLenum none = GL_NONE; glDrawBuffers(1, &none); glReadBuffer(GL_NONE);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}

	static void SetupDynamicBuffers()
	{
		// Single tapered curved grass blade geometry (5 verts, triangle strip)
		static const float kBlade[5 * 3] = {
			-1.0f, 0.00f, 0.0f,
			 1.0f, 0.00f, 0.0f,
			-0.7f, 0.50f, 0.0f,
			 0.7f, 0.50f, 0.0f,
			 0.0f, 1.00f, 0.0f,
		};
		glGenVertexArrays(1, &G.grassVao);
		glGenBuffers(1, &G.grassBladeVbo);
		glGenBuffers(1, &G.grassInstVbo);
		glBindVertexArray(G.grassVao);
		glBindBuffer(GL_ARRAY_BUFFER, G.grassBladeVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(kBlade), kBlade, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 12, (void*)0);
		glBindBuffer(GL_ARRAY_BUFFER, G.grassInstVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(ChidoriGrassBlade) * MAX_GRASS, nullptr, GL_STATIC_DRAW);
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(ChidoriGrassBlade), (void*)0);
		glVertexAttribDivisor(1, 1);

		// Scarf dynamic ribbon VAO
		glGenVertexArrays(1, &G.scarfVao);
		glGenBuffers(1, &G.scarfVbo);
		glBindVertexArray(G.scarfVao);
		glBindBuffer(GL_ARRAY_BUFFER, G.scarfVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(ChidoriSpringVert) * MAX_SCARF_VERTS, nullptr, GL_DYNAMIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, (void*)12);
		glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, (void*)24);

		// Katana slash trail VAO
		glGenVertexArrays(1, &G.trailVao);
		glGenBuffers(1, &G.trailVbo);
		glBindVertexArray(G.trailVao);
		glBindBuffer(GL_ARRAY_BUFFER, G.trailVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(float) * 6 * TRAIL_SEGS * 2, nullptr, GL_DYNAMIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 24, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 24, (void*)16);

		// Niagara-Lite particles VAO
		glGenVertexArrays(1, &G.vfxVao);
		glGenBuffers(1, &G.vfxVbo);
		glBindVertexArray(G.vfxVao);
		glBindBuffer(GL_ARRAY_BUFFER, G.vfxVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(ChidoriParticle) * MAX_PARTICLES, nullptr, GL_DYNAMIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void*)16);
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

	struct JsonBuf
	{
		char d[512]; int n = 0;
		void S(const char* s) { while (*s && n < 510) d[n++] = *s++; d[n] = 0; }
		void Q(const char* s) { S("\""); while (*s && n < 508) { char c = *s++; if (c == '"' || c == '\\') d[n++] = '\\'; if (c >= 32) d[n++] = c; } S("\""); }
		void I(int v) { char t[16]; int k = 0; if (v < 0) { S("-"); v = -v; } if (!v) { S("0"); return; } while (v > 0 && k < 15) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k > 0 && n < 510) d[n++] = t[--k]; d[n] = 0; }
		void F(float v, int dec) { if (v < 0) { S("-"); v = -v; } int sc = dec == 2 ? 100 : 10; int x = (int)(v * sc + 0.5f); I(x / sc); S("."); int r = x % sc; if (dec == 2 && r < 10) S("0"); I(r); }
	};
}

// Bracket-safe EM_JS callbacks (survive Closure Compiler --closure 1!)
EM_JS(void, ChidoriJS_EmitHost, (const char* t, const char* m, const char* p), {
	if (typeof globalThis !== "undefined" && typeof globalThis["__chidoriEmit"] === "function") {
		globalThis["__chidoriEmit"](UTF8ToString(t), UTF8ToString(m), UTF8ToString(p));
	}
});

EM_JS(void, ChidoriJS_OnSlashImpact, (float x, float y, float z, float dx, float dy, int combo, int shattered), {
	if (typeof globalThis !== "undefined" && typeof globalThis["__chidoriOnSlash"] === "function") {
		globalThis["__chidoriOnSlash"](x, y, z, dx, dy, combo, shattered);
	}
});

static void DoTriggerSlash()
{
	G.slashTimer = 0.44f;
	G.comboStep = (G.comboStep + 1) % 3;
	G.hitStop = 0.032f;
	G.camShake = 0.24f;
	G.shockX = G.heroX;
	G.shockY = G.heroY;
	G.shockR = 15.0f;
	G.shockAmp = 1.0f;

	const float rad = G.heroYaw * DEG2RAD;
	const float dx = cosf(rad), dy = sinf(rad);

	// Check if any orbiting crystal monolith is within slash shockwave range (or always shatter nearest in showcase!)
	int shattered = 0;
	int cIdx = 0;
	for (int i = 0; i < G.instCount; ++i)
	{
		if ((G.instances[i].flags & CINST_CRYSTAL) == 0) continue;
		if (cIdx < 6 && G.crystalCooldown[cIdx] <= 0.0f)
		{
			const float cx = G.instances[i].pos[0] - G.heroX;
			const float cy = G.instances[i].pos[1] - G.heroY;
			if (cx * cx + cy * cy < 480.0f * 480.0f)
			{
				G.crystalCooldown[cIdx] = 5.5f;
				shattered++;
				if (shattered >= 2) break;
			}
		}
		cIdx++;
	}
	ChidoriJS_OnSlashImpact(G.heroX, G.heroY, G.heroZ + 75.0f, dx, dy, G.comboStep, shattered);
}

extern "C"
{
	EMSCRIPTEN_KEEPALIVE int ch_init(const char* sel, int w, int h)
	{
		G.w = w > 0 ? w : 1280; G.h = h > 0 ? h : 720;
		EmscriptenWebGLContextAttributes a;
		emscripten_webgl_init_context_attributes(&a);
		a.majorVersion = 2; a.minorVersion = 0; a.alpha = EM_FALSE; a.depth = EM_TRUE;
		a.antialias = EM_TRUE; a.preserveDrawingBuffer = EM_FALSE;
		G.gl = emscripten_webgl_create_context(sel, &a);
		if (G.gl <= 0) return -1;
		emscripten_webgl_make_context_current(G.gl);

		const char* r = (const char*)glGetString(GL_RENDERER);
		if (r) { int i = 0; while (r[i] && i < 126) { G.gpu[i] = r[i]; ++i; } G.gpu[i] = 0; }

		glGenVertexArrays(1, &G.emptyVao);
		G.pSky = LinkProg(kSkyVS, kSkyFS);
		G.pStatic = LinkProg(kStaticVS, kLitFS);
		G.pSkinned = LinkProg(kSkinnedVS, kLitFS);
		G.pOutS = LinkProg(kOutlineStaticVS, kOutlineFS);
		G.pOutSk = LinkProg(kOutlineSkinnedVS, kOutlineFS);
		G.pShadS = LinkProg(kShadowStaticVS, kShadowFS);
		G.pShadSk = LinkProg(kShadowSkinnedVS, kShadowFS);
		G.pGrass = LinkProg(kGrassVS, kGrassFS);
		G.pTrail = LinkProg(kTrailVS, kTrailFS);
		G.pVfx = LinkProg(kVfxVS, kVfxFS);
		SetupShadow();
		SetupDynamicBuffers();
		glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);
		glEnable(GL_CULL_FACE); glCullFace(GL_BACK);
		G.ready = true;
		return 0;
	}

	EMSCRIPTEN_KEEPALIVE int ch_load_scene(const uint8_t* data, int len)
	{
		if (!G.ready || !data || len < (int)sizeof(ChidoriSceneHeader)) return -1;
		int off = 0;
		ChidoriSceneHeader hdr; memcpy(&hdr, data, sizeof(hdr)); off += sizeof(hdr);
		if (hdr.magic != CHIDORI_SCENE_MAGIC || hdr.version != CHIDORI_SCENE_VERSION) return -2;

		G.meshCount = (int)hdr.meshCount; if (G.meshCount > MAX_MESHES) G.meshCount = MAX_MESHES;
		for (int m = 0; m < G.meshCount; ++m)
		{
			ChidoriMeshHeader mh; memcpy(&mh, data + off, sizeof(mh)); off += sizeof(mh);
			int stride = mh.flags == CMESH_SKINNED ? (int)sizeof(ChidoriSkinnedVert) : (int)sizeof(ChidoriStaticVert);
			int vb = (int)mh.vertexCount * stride;
			int ib = (int)mh.indexCount * 2;
			GpuMesh& gm = G.meshes[m];
			gm.flags = mh.flags; gm.idxCount = mh.indexCount;
			glGenVertexArrays(1, &gm.vao); glGenBuffers(1, &gm.vbo); glGenBuffers(1, &gm.ibo);
			glBindVertexArray(gm.vao);
			glBindBuffer(GL_ARRAY_BUFFER, gm.vbo); glBufferData(GL_ARRAY_BUFFER, vb, data + off, GL_STATIC_DRAW); off += vb;
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gm.ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, ib, data + off, GL_STATIC_DRAW); off += ib;
			if (mh.flags == CMESH_SKINNED)
			{
				glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void*)0);
				glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (void*)12);
				glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, (void*)24);
				glEnableVertexAttribArray(3); glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void*)28);
				glEnableVertexAttribArray(4); glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, stride, (void*)32);
			}
			else
			{
				glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void*)0);
				glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (void*)12);
				glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (void*)24);
			}
		}
		glBindVertexArray(0);

		G.instCount = (int)hdr.instanceCount; if (G.instCount > MAX_INSTANCES) G.instCount = MAX_INSTANCES;
		memcpy(G.instances, data + off, G.instCount * sizeof(ChidoriInstance));
		off += G.instCount * sizeof(ChidoriInstance);
		G.heroInstIdx = -1;
		for (int i = 0; i < G.instCount; ++i)
			if (G.instances[i].flags & CINST_HERO) G.heroInstIdx = i;

		G.grassCount = (int)hdr.grassCount; if (G.grassCount > MAX_GRASS) G.grassCount = MAX_GRASS;
		glBindBuffer(GL_ARRAY_BUFFER, G.grassInstVbo);
		glBufferSubData(GL_ARRAY_BUFFER, 0, G.grassCount * sizeof(ChidoriGrassBlade), data + off);
		return G.instCount;
	}

	EMSCRIPTEN_KEEPALIVE void ch_resize(int w, int h) { if (w > 0 && h > 0) { G.w = w; G.h = h; } }
	EMSCRIPTEN_KEEPALIVE void ch_pointer_drag(float dx, float dy)
	{
		G.userYaw -= dx * 0.0055f;
		G.userPitch += dy * 1.1f;
		if (G.userPitch < -70.0f) G.userPitch = -70.0f;
		if (G.userPitch > 240.0f) G.userPitch = 240.0f;
	}
	EMSCRIPTEN_KEEPALIVE void ch_set_move_input(float ix, float iy) { G.moveInX = ix; G.moveInY = iy; if (fabsf(ix)+fabsf(iy) > 0.1f) G.autoDemo = false; }
	EMSCRIPTEN_KEEPALIVE void ch_trigger_slash() { DoTriggerSlash(); }
	EMSCRIPTEN_KEEPALIVE void ch_trigger_dash()
	{
		G.dashTimer = 0.24f;
		G.shockX = G.heroX; G.shockY = G.heroY; G.shockR = 10.0f; G.shockAmp = 0.75f;
	}
	EMSCRIPTEN_KEEPALIVE void ch_set_tod(int preset) { G.todTarget = (float)(preset < 0 ? 0 : (preset > 2 ? 2 : preset)); if (G.time < 0.25f) G.todCur = G.todTarget; }
	EMSCRIPTEN_KEEPALIVE void ch_set_auto_demo(int on) { G.autoDemo = on != 0; }
	EMSCRIPTEN_KEEPALIVE void ch_set_module_flags(uint32_t mask) { G.activeModMask = mask; }
	EMSCRIPTEN_KEEPALIVE void ch_set_scarf_verts(const ChidoriSpringVert* v, int n)
	{
		if (n > MAX_SCARF_VERTS) n = MAX_SCARF_VERTS;
		G.scarfVertCount = n > 0 ? n : 0;
		if (n > 0 && v) memcpy(G.scarfVerts, v, sizeof(ChidoriSpringVert) * n);
	}
	EMSCRIPTEN_KEEPALIVE void ch_set_shards(const ChidoriShard* s, int n)
	{
		if (n > MAX_SHARDS) n = MAX_SHARDS;
		G.shardCount = n > 0 ? n : 0;
		if (n > 0 && s) memcpy(G.shards, s, sizeof(ChidoriShard) * n);
	}
	EMSCRIPTEN_KEEPALIVE void ch_set_particles(const ChidoriParticle* p, int n)
	{
		if (n > MAX_PARTICLES) n = MAX_PARTICLES;
		G.particleCount = n > 0 ? n : 0;
		if (n > 0 && p) memcpy(G.particles, p, sizeof(ChidoriParticle) * n);
	}
	EMSCRIPTEN_KEEPALIVE void ch_get_hero_state(float* out6)
	{
		// Anchor collar position + backward wind vector for nano_spring.wasm!
		const float rad = G.heroYaw * DEG2RAD;
		out6[0] = G.heroX - cosf(rad) * 14.0f;
		out6[1] = G.heroY - sinf(rad) * 14.0f;
		out6[2] = G.heroZ + 142.0f;
		out6[3] = -cosf(rad);
		out6[4] = -sinf(rad);
		out6[5] = G.todCur * 0.5f;
	}

	EMSCRIPTEN_KEEPALIVE void ch_dispatch_embed(const char* target, const char* method, const char* payload)
	{
		if (StrEqI(target, "__embed"))
		{
			if (StrEqI(method, "ping"))
			{
				ChidoriJS_EmitHost("__embed", "pong", "{\"runtime\":\"ChidoriShrine-NanoWeb\",\"wasm32\":true}");
			}
			else if (StrEqI(method, "getMetrics"))
			{
				JsonBuf b;
				b.S("{\"fps\":"); b.F(G.fps, 1);
				b.S(",\"avgMs\":"); b.F(G.avgMs, 2);
				b.S(",\"resX\":"); b.I(G.w); b.S(",\"resY\":"); b.I(G.h);
				b.S(",\"drawCalls\":"); b.I(G.drawCalls); b.S(",\"triangles\":"); b.I(G.tris);
				b.S(",\"grassBlades\":"); b.I(G.grassCount);
				b.S(",\"shards\":"); b.I(G.shardCount);
				b.S(",\"particles\":"); b.I(G.particleCount);
				b.S(",\"tod\":"); b.I((int)(G.todTarget + 0.5f));
				b.S(",\"gpu\":"); b.Q(G.gpu);
				b.S("}");
				ChidoriJS_EmitHost("__embed", "metrics", b.d);
			}
			else if (StrEqI(method, "trimMemory"))
			{
				G.shardCount = 0; G.trailCount = 0; glFlush();
				ChidoriJS_EmitHost("__embed", "trimmed", "{\"ok\":true}");
			}
		}
		else if (StrEqI(target, "ChidoriShrine"))
		{
			if (StrEqI(method, "slash")) DoTriggerSlash();
			else if (StrEqI(method, "dash")) ch_trigger_dash();
			else if (StrEqI(method, "setTod")) ch_set_tod(atoi(payload ? payload : "0"));
		}
	}

	EMSCRIPTEN_KEEPALIVE void ch_frame(float dt)
	{
		if (!G.ready) return;
		if (dt <= 0.0f) dt = 1.0f / 60.0f;
		if (dt > 0.05f) dt = 0.05f;

		G.frameAcc++; G.timeAcc += dt;
		if (G.timeAcc >= 0.45f)
		{
			G.avgMs = (G.timeAcc * 1000.0f) / (float)G.frameAcc;
			G.fps = 1000.0f / (G.avgMs > 0.01f ? G.avgMs : 0.01f);
			G.frameAcc = 0; G.timeAcc = 0.0f;
		}

		// Hit-stop freeze-frame for crisp anime sword impact feel!
		if (G.hitStop > 0.0f) { G.hitStop -= dt; dt *= 0.15f; }
		G.time += dt;
		if (G.slashTimer > 0.0f) { G.slashTimer -= dt; if (G.slashTimer < 0.0f) G.slashTimer = 0.0f; }
		if (G.dashTimer > 0.0f) { G.dashTimer -= dt; if (G.dashTimer < 0.0f) G.dashTimer = 0.0f; }
		if (G.camShake > 0.0f) { G.camShake -= dt; if (G.camShake < 0.0f) G.camShake = 0.0f; }
		for (int i = 0; i < 6; ++i) if (G.crystalCooldown[i] > 0.0f) G.crystalCooldown[i] -= dt;

		// Smooth Time-of-Day morphing
		G.todCur += (G.todTarget - G.todCur) * fminf(1.0f, dt * 3.8f);
		TodPalette pal = (G.todCur <= 1.0f)
			? LerpPalette(kPalettes[0], kPalettes[1], G.todCur)
			: LerpPalette(kPalettes[1], kPalettes[2], G.todCur - 1.0f);

		// Shockwave ring expands across grass meadow!
		if (G.shockAmp > 0.005f)
		{
			G.shockR += dt * 760.0f;
			G.shockAmp *= (1.0f - dt * 2.2f);
		}
		else { G.shockAmp = 0.0f; }

		// Hero movement (Player WASD / Dash or Auto-Showcase graceful martial pacing)
		if (G.dashTimer > 0.0f)
		{
			float r = G.heroYaw * DEG2RAD;
			G.heroX += cosf(r) * 780.0f * dt;
			G.heroY += sinf(r) * 780.0f * dt;
		}
		else if (fabsf(G.moveInX) + fabsf(G.moveInY) > 0.05f)
		{
			float spd = 340.0f;
			G.heroX += G.moveInX * spd * dt;
			G.heroY += G.moveInY * spd * dt;
			G.heroYaw = atan2f(G.moveInY, G.moveInX) * (180.0f / PI_F);
		}
		else if (G.autoDemo)
		{
			// Graceful warrior facing toward camera-side & Torii dramatic angle
			G.heroYaw = -155.0f + sinf(G.time * 0.45f) * 32.0f;
			G.autoSlashCd -= dt;
			if (G.autoSlashCd <= 0.0f)
			{
				DoTriggerSlash();
				G.autoSlashCd = 2.8f;
			}
		}

		// Clamp hero safely inside floating island rim
		float hr = sqrtf(G.heroX * G.heroX + G.heroY * G.heroY);
		if (hr > 620.0f) { G.heroX *= 620.0f / hr; G.heroY *= 620.0f / hr; }
		G.heroZ = (hr < 185.0f) ? 22.0f : ((hr < 252.0f) ? 12.0f : 2.0f);

		// Opus Viral Frame-1 Camera Framing:
		// Low sweeping hero camera framing Chidori, 2,400 grass meadow, Koi Pond, Torii + Sun halo, and cloud sea!
		const float baseCamAngle = -0.24f + sinf(G.time * 0.16f) * 0.30f + G.userYaw;
		const float camDist = 525.0f;
		const float shake = G.camShake > 0.0f ? sinf(G.time * 95.0f) * G.camShake * 16.0f : 0.0f;
		const Vec3 camPos = V3(
			G.heroX + cosf(baseCamAngle) * camDist + shake,
			G.heroY + sinf(baseCamAngle) * camDist - shake * 0.5f,
			fmaxf(65.0f, G.heroZ + 128.0f + G.userPitch));
		const Vec3 lookTgt = V3(G.heroX - 90.0f, G.heroY + 35.0f, G.heroZ + 132.0f);
		const Vec3 up = V3(0, 0, 1);
		const float aspect = (float)G.w / (float)(G.h > 0 ? G.h : 1);
		const float fovY = 54.0f;
		const Mat4 view = M4LookAt(camPos, lookTgt, up);
		const Mat4 proj = M4Persp(fovY, aspect, 10.0f, 12000.0f);
		const Mat4 vp = M4Mul(proj, view);

		const Mat4 lightView = M4LookAt(V3Mul(pal.sunDir, 1650.0f), V3(-80.0f, 0.0f, 80.0f), up);
		const Mat4 lightProj = M4Ortho(-920.0f, 920.0f, -920.0f, 920.0f, 100.0f, 3600.0f);
		const Mat4 lightVP = M4Mul(lightProj, lightView);

		Mat4 heroBones[MAX_BONES], handSkin;
		EvalChidoriBones(heroBones, handSkin);
		Mat4 heroModel = M4TRS(G.heroX, G.heroY, G.heroZ, G.heroYaw, 1.0f, 1.0f, 1.0f);

		// Record luminous plasma katana blade trail during active slash or dash!
		for (int i = 0; i < G.trailCount; ++i) G.trail[i].age += dt;
		while (G.trailCount > 0 && G.trail[G.trailCount - 1].age > 0.28f) G.trailCount--;
		if (G.slashTimer > 0.04f || G.dashTimer > 0.0f)
		{
			Mat4 bladeM = M4Mul(heroModel, handSkin);
			Vec3 hiltW = M4MulPt(bladeM, V3(12.0f, -24.5f, 84.0f));
			Vec3 tipW  = M4MulPt(bladeM, V3(132.0f, -24.5f, 87.0f));
			int keep = G.trailCount < TRAIL_SEGS ? G.trailCount : TRAIL_SEGS - 1;
			for (int i = keep; i > 0; --i) G.trail[i] = G.trail[i - 1];
			G.trail[0] = { hiltW, tipW, 0.0f };
			G.trailCount = keep + 1;
		}

		int dc = 0, tri = 0;

		// ---- PASS 0: 1024x1024 PCF Shadow Map ----
		glBindFramebuffer(GL_FRAMEBUFFER, G.shadowFbo);
		glViewport(0, 0, SHADOW_RES, SHADOW_RES);
		glClear(GL_DEPTH_BUFFER_BIT);
		glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(1.8f, 2.4f);

		glUseProgram(G.pShadS);
		GLint uShLVP = glGetUniformLocation(G.pShadS, "u_lightVP");
		GLint uShMod = glGetUniformLocation(G.pShadS, "u_model");
		glUniformMatrix4fv(uShLVP, 1, GL_FALSE, lightVP.m);
		int cIdx = 0;
		for (int i = 0; i < G.instCount; ++i)
		{
			const ChidoriInstance& in = G.instances[i];
			if ((in.flags & CINST_CAST_SHADOW) == 0 || G.meshes[in.meshIndex].flags == CMESH_SKINNED) continue;
			if (in.flags & CINST_CRYSTAL) { bool dead = (cIdx < 6 && G.crystalCooldown[cIdx] > 0.0f); cIdx++; if (dead) continue; }
			float pz = in.pos[2] + (in.bobAmp > 0.0f ? sinf(G.time * 1.8f + in.bobPhase) * in.bobAmp : 0.0f);
			float yaw = in.rotYawDeg + in.spinSpeed * G.time * 57.3f;
			Mat4 mod = M4TRS(in.pos[0], in.pos[1], pz, yaw, in.scale[0], in.scale[1], in.scale[2]);
			glUniformMatrix4fv(uShMod, 1, GL_FALSE, mod.m);
			glBindVertexArray(G.meshes[in.meshIndex].vao);
			glDrawElements(GL_TRIANGLES, G.meshes[in.meshIndex].idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += G.meshes[in.meshIndex].idxCount / 3;
		}
		if (G.heroInstIdx >= 0)
		{
			glUseProgram(G.pShadSk);
			glUniformMatrix4fv(glGetUniformLocation(G.pShadSk, "u_lightVP"), 1, GL_FALSE, lightVP.m);
			glUniformMatrix4fv(glGetUniformLocation(G.pShadSk, "u_model"), 1, GL_FALSE, heroModel.m);
			glUniformMatrix4fv(glGetUniformLocation(G.pShadSk, "u_bones"), MAX_BONES, GL_FALSE, heroBones[0].m);
			const GpuMesh& hm = G.meshes[G.instances[G.heroInstIdx].meshIndex];
			glBindVertexArray(hm.vao);
			glDrawElements(GL_TRIANGLES, hm.idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += hm.idxCount / 3;
		}
		glDisable(GL_POLYGON_OFFSET_FILL);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		// ---- PASS 1: Stylized Anime Sky Dome + Cloud Sea + Sun Halo ----
		glViewport(0, 0, G.w, G.h);
		glClear(GL_DEPTH_BUFFER_BIT);
		glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
		{
			Vec3 fwd = V3Norm(V3Sub(lookTgt, camPos));
			Vec3 right = V3Norm(V3Cross(fwd, up));
			Vec3 camUp = V3Cross(right, fwd);
			glUseProgram(G.pSky);
			glUniform3f(glGetUniformLocation(G.pSky, "u_camFwd"), fwd.x, fwd.y, fwd.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_camRight"), right.x, right.y, right.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_camUp"), camUp.x, camUp.y, camUp.z);
			glUniform1f(glGetUniformLocation(G.pSky, "u_tanHalfFov"), tanf(fovY * 0.5f * DEG2RAD));
			glUniform1f(glGetUniformLocation(G.pSky, "u_aspect"), aspect);
			glUniform1f(glGetUniformLocation(G.pSky, "u_time"), G.time);
			glUniform1f(glGetUniformLocation(G.pSky, "u_night"), pal.nightBlend);
			glUniform3f(glGetUniformLocation(G.pSky, "u_sunDir"), pal.sunDir.x, pal.sunDir.y, pal.sunDir.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_zenith"), pal.zenith.x, pal.zenith.y, pal.zenith.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_midSky"), pal.midSky.x, pal.midSky.y, pal.midSky.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_horizon"), pal.horizon.x, pal.horizon.y, pal.horizon.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_cloudLit"), pal.cloudLit.x, pal.cloudLit.y, pal.cloudLit.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_cloudShadow"), pal.cloudShadow.x, pal.cloudShadow.y, pal.cloudShadow.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_sunColor"), pal.sunColor.x, pal.sunColor.y, pal.sunColor.z);
			glUniform3f(glGetUniformLocation(G.pSky, "u_fogColor"), pal.fogColor.x, pal.fogColor.y, pal.fogColor.z);
			glBindVertexArray(G.emptyVao);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			dc++; tri++;
		}
		glDepthMask(GL_TRUE); glEnable(GL_CULL_FACE);

		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, G.shadowTex);

		auto BindLitCommon = [&](GLuint prog)
		{
			glUseProgram(prog);
			glUniformMatrix4fv(glGetUniformLocation(prog, "u_vp"), 1, GL_FALSE, vp.m);
			glUniformMatrix4fv(glGetUniformLocation(prog, "u_lightVP"), 1, GL_FALSE, lightVP.m);
			glUniform3f(glGetUniformLocation(prog, "u_camPos"), camPos.x, camPos.y, camPos.z);
			glUniform3f(glGetUniformLocation(prog, "u_sunDir"), pal.sunDir.x, pal.sunDir.y, pal.sunDir.z);
			glUniform3f(glGetUniformLocation(prog, "u_sunColor"), pal.sunColor.x, pal.sunColor.y, pal.sunColor.z);
			glUniform3f(glGetUniformLocation(prog, "u_shadowTint"), pal.shadowTint.x, pal.shadowTint.y, pal.shadowTint.z);
			glUniform3f(glGetUniformLocation(prog, "u_fogColor"), pal.fogColor.x, pal.fogColor.y, pal.fogColor.z);
			glUniform3f(glGetUniformLocation(prog, "u_horizon"), pal.horizon.x, pal.horizon.y, pal.horizon.z);
			glUniform3f(glGetUniformLocation(prog, "u_zenith"), pal.zenith.x, pal.zenith.y, pal.zenith.z);
			glUniform3f(glGetUniformLocation(prog, "u_lanternGlow"), pal.lanternGlow.x, pal.lanternGlow.y, pal.lanternGlow.z);
			glUniform1f(glGetUniformLocation(prog, "u_time"), G.time);
			glUniform1f(glGetUniformLocation(prog, "u_night"), pal.nightBlend);
			glUniform1i(glGetUniformLocation(prog, "u_shadowMap"), 0);
		};

		// ---- PASS 2A: Static Lit World + Torii + Sakura + Koi Pond + Crystals ----
		BindLitCommon(G.pStatic);
		GLint uM = glGetUniformLocation(G.pStatic, "u_model");
		GLint uC = glGetUniformLocation(G.pStatic, "u_color");
		GLint uR = glGetUniformLocation(G.pStatic, "u_roughness");
		GLint uF = glGetUniformLocation(G.pStatic, "u_flags");
		cIdx = 0;
		for (int i = 0; i < G.instCount; ++i)
		{
			const ChidoriInstance& in = G.instances[i];
			const GpuMesh& gm = G.meshes[in.meshIndex];
			if (gm.flags == CMESH_SKINNED) continue;
			if (in.flags & CINST_CRYSTAL) { bool dead = (cIdx < 6 && G.crystalCooldown[cIdx] > 0.0f); cIdx++; if (dead) continue; }
			float pz = in.pos[2] + (in.bobAmp > 0.0f ? sinf(G.time * 1.8f + in.bobPhase) * in.bobAmp : 0.0f);
			float yaw = in.rotYawDeg + in.spinSpeed * G.time * 57.3f;
			Mat4 mod = M4TRS(in.pos[0], in.pos[1], pz, yaw, in.scale[0], in.scale[1], in.scale[2]);
			glUniformMatrix4fv(uM, 1, GL_FALSE, mod.m);
			glUniform3f(uC, in.color[0], in.color[1], in.color[2]);
			glUniform1f(uR, in.roughness);
			glUniform1i(uF, (int)in.flags);
			glBindVertexArray(gm.vao);
			glDrawElements(GL_TRIANGLES, gm.idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += gm.idxCount / 3;
		}

		// ---- PASS 2B: Chaos-Lite Shattered Crystal Shards (optional chidori_physics.wasm) ----
		if ((G.activeModMask & 4u) && G.shardCount > 0 && G.crystalMeshIdx < G.meshCount)
		{
			const GpuMesh& cm = G.meshes[G.crystalMeshIdx];
			glBindVertexArray(cm.vao);
			for (int i = 0; i < G.shardCount; ++i)
			{
				const ChidoriShard& sh = G.shards[i];
				Mat4 mod = M4Mul(M4Trans(sh.px, sh.py, sh.pz), M4Mul(M4RotZ(sh.yaw), M4Mul(M4RotX(sh.pitch), M4TRS(0,0,0,0,sh.scale,sh.scale,sh.scale))));
				glUniformMatrix4fv(uM, 1, GL_FALSE, mod.m);
				glUniform3f(uC, sh.r, sh.g, 1.0f);
				glUniform1f(uR, 0.15f);
				glUniform1i(uF, CINST_EMISSIVE);
				glDrawElements(GL_TRIANGLES, cm.idxCount, GL_UNSIGNED_SHORT, 0);
				dc++; tri += cm.idxCount / 3;
			}
		}

		// ---- PASS 2C: Verlet Spring-Bone Flowing Crimson Scarf (optional nano_spring.wasm) ----
		if ((G.activeModMask & 2u) && G.scarfVertCount >= 4)
		{
			glDisable(GL_CULL_FACE);
			Mat4 id = M4Ident();
			glUniformMatrix4fv(uM, 1, GL_FALSE, id.m);
			glUniform3f(uC, 0.92f, 0.16f, 0.18f); // Iconic crimson anime hero scarf!
			glUniform1f(uR, 0.45f);
			glUniform1i(uF, 0);
			glBindVertexArray(G.scarfVao);
			glBindBuffer(GL_ARRAY_BUFFER, G.scarfVbo);
			glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(ChidoriSpringVert) * G.scarfVertCount, G.scarfVerts);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, G.scarfVertCount);
			dc++; tri += G.scarfVertCount - 2;
			glEnable(GL_CULL_FACE);
		}

		// ---- PASS 2D: Hero GPU-Skinned Swordfighter ('Chidori') ----
		if (G.heroInstIdx >= 0)
		{
			const ChidoriInstance& hi = G.instances[G.heroInstIdx];
			const GpuMesh& hm = G.meshes[hi.meshIndex];
			BindLitCommon(G.pSkinned);
			glUniformMatrix4fv(glGetUniformLocation(G.pSkinned, "u_model"), 1, GL_FALSE, heroModel.m);
			glUniformMatrix4fv(glGetUniformLocation(G.pSkinned, "u_bones"), MAX_BONES, GL_FALSE, heroBones[0].m);
			glUniform3f(glGetUniformLocation(G.pSkinned, "u_color"), hi.color[0], hi.color[1], hi.color[2]);
			glUniform1f(glGetUniformLocation(G.pSkinned, "u_roughness"), hi.roughness);
			glUniform1i(glGetUniformLocation(G.pSkinned, "u_flags"), (int)hi.flags);
			glBindVertexArray(hm.vao);
			glDrawElements(GL_TRIANGLES, hm.idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += hm.idxCount / 3;

			// Inverted-hull anime ink outline (front-face culled, tinted shadow color — never flat black!)
			glCullFace(GL_FRONT);
			glUseProgram(G.pOutSk);
			glUniformMatrix4fv(glGetUniformLocation(G.pOutSk, "u_vp"), 1, GL_FALSE, vp.m);
			glUniformMatrix4fv(glGetUniformLocation(G.pOutSk, "u_model"), 1, GL_FALSE, heroModel.m);
			glUniformMatrix4fv(glGetUniformLocation(G.pOutSk, "u_bones"), MAX_BONES, GL_FALSE, heroBones[0].m);
			glUniform2f(glGetUniformLocation(G.pOutSk, "u_res"), (float)G.w, (float)G.h);
			glUniform1f(glGetUniformLocation(G.pOutSk, "u_pxWidth"), 2.1f);
			glUniform3f(glGetUniformLocation(G.pOutSk, "u_outlineColor"), pal.shadowTint.x * 0.25f, pal.shadowTint.y * 0.25f, pal.shadowTint.z * 0.35f);
			glDrawElements(GL_TRIANGLES, hm.idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += hm.idxCount / 3;
			glCullFace(GL_BACK);
		}

		// ---- PASS 2E: Inverted-Hull Ink Outlines on Torii & Crystals ----
		glCullFace(GL_FRONT);
		glUseProgram(G.pOutS);
		glUniformMatrix4fv(glGetUniformLocation(G.pOutS, "u_vp"), 1, GL_FALSE, vp.m);
		glUniform2f(glGetUniformLocation(G.pOutS, "u_res"), (float)G.w, (float)G.h);
		GLint uOM = glGetUniformLocation(G.pOutS, "u_model");
		GLint uOW = glGetUniformLocation(G.pOutS, "u_pxWidth");
		GLint uOC = glGetUniformLocation(G.pOutS, "u_outlineColor");
		cIdx = 0;
		for (int i = 0; i < G.instCount; ++i)
		{
			const ChidoriInstance& in = G.instances[i];
			if ((in.flags & CINST_OUTLINE) == 0 || G.meshes[in.meshIndex].flags == CMESH_SKINNED) continue;
			if (in.flags & CINST_CRYSTAL) { bool dead = (cIdx < 6 && G.crystalCooldown[cIdx] > 0.0f); cIdx++; if (dead) continue; }
			float pz = in.pos[2] + (in.bobAmp > 0.0f ? sinf(G.time * 1.8f + in.bobPhase) * in.bobAmp : 0.0f);
			float yaw = in.rotYawDeg + in.spinSpeed * G.time * 57.3f;
			Mat4 mod = M4TRS(in.pos[0], in.pos[1], pz, yaw, in.scale[0], in.scale[1], in.scale[2]);
			glUniformMatrix4fv(uOM, 1, GL_FALSE, mod.m);
			glUniform1f(uOW, (in.flags & CINST_CRYSTAL) ? 1.8f : 1.5f);
			glUniform3f(uOC, in.color[0] * pal.shadowTint.x * 0.42f, in.color[1] * pal.shadowTint.y * 0.42f, in.color[2] * pal.shadowTint.z * 0.45f);
			glBindVertexArray(G.meshes[in.meshIndex].vao);
			glDrawElements(GL_TRIANGLES, G.meshes[in.meshIndex].idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += G.meshes[in.meshIndex].idxCount / 3;
		}
		glCullFace(GL_BACK);

		// ---- PASS 3: 1,600 GPU-Instanced Wind-Wave Grass Blades (1 SINGLE DRAW CALL!) ----
		if (G.grassCount > 0)
		{
			glDisable(GL_CULL_FACE);
			glUseProgram(G.pGrass);
			glUniformMatrix4fv(glGetUniformLocation(G.pGrass, "u_vp"), 1, GL_FALSE, vp.m);
			glUniformMatrix4fv(glGetUniformLocation(G.pGrass, "u_lightVP"), 1, GL_FALSE, lightVP.m);
			glUniform1f(glGetUniformLocation(G.pGrass, "u_time"), G.time);
			glUniform1f(glGetUniformLocation(G.pGrass, "u_shockR"), G.shockR);
			glUniform1f(glGetUniformLocation(G.pGrass, "u_shockAmp"), G.shockAmp);
			glUniform1f(glGetUniformLocation(G.pGrass, "u_night"), pal.nightBlend);
			glUniform2f(glGetUniformLocation(G.pGrass, "u_playerXY"), G.heroX, G.heroY);
			glUniform2f(glGetUniformLocation(G.pGrass, "u_shockXY"), G.shockX, G.shockY);
			glUniform3f(glGetUniformLocation(G.pGrass, "u_sunColor"), pal.sunColor.x, pal.sunColor.y, pal.sunColor.z);
			glUniform3f(glGetUniformLocation(G.pGrass, "u_shadowTint"), pal.shadowTint.x, pal.shadowTint.y, pal.shadowTint.z);
			glUniform3f(glGetUniformLocation(G.pGrass, "u_fogColor"), pal.fogColor.x, pal.fogColor.y, pal.fogColor.z);
			glUniform3f(glGetUniformLocation(G.pGrass, "u_camPos"), camPos.x, camPos.y, camPos.z);
			glUniform1i(glGetUniformLocation(G.pGrass, "u_shadowMap"), 0);
			glBindVertexArray(G.grassVao);
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 5, G.grassCount);
			dc++; tri += G.grassCount * 3;
			glEnable(GL_CULL_FACE);
		}

		// ---- PASS 4: Luminous Plasma Katana Slash Ribbon ----
		if (G.trailCount >= 2)
		{
			float buf[TRAIL_SEGS * 2 * 6];
			for (int i = 0; i < G.trailCount; ++i)
			{
				const float v = (float)i / (float)(G.trailCount - 1);
				const float a = fmaxf(0.0f, 1.0f - G.trail[i].age / 0.28f);
				float* o0 = &buf[(i * 2 + 0) * 6];
				o0[0]=G.trail[i].hilt.x; o0[1]=G.trail[i].hilt.y; o0[2]=G.trail[i].hilt.z; o0[3]=a; o0[4]=0.0f; o0[5]=v;
				float* o1 = &buf[(i * 2 + 1) * 6];
				o1[0]=G.trail[i].tip.x;  o1[1]=G.trail[i].tip.y;  o1[2]=G.trail[i].tip.z;  o1[3]=a; o1[4]=1.0f; o1[5]=v;
			}
			glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
			glUseProgram(G.pTrail);
			glUniformMatrix4fv(glGetUniformLocation(G.pTrail, "u_vp"), 1, GL_FALSE, vp.m);
			glBindVertexArray(G.trailVao);
			glBindBuffer(GL_ARRAY_BUFFER, G.trailVbo);
			glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(float) * 6 * G.trailCount * 2, buf);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, G.trailCount * 2);
			dc++; tri += G.trailCount * 2 - 2;
			glEnable(GL_CULL_FACE); glDepthMask(GL_TRUE); glDisable(GL_BLEND);
		}

		// ---- PASS 5: Niagara-Lite Sakura Petals + Lightning Sparks + Fireflies (1 Draw Call!) ----
		if ((G.activeModMask & 8u) && G.particleCount > 0)
		{
			glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			glDepthMask(GL_FALSE);
			glUseProgram(G.pVfx);
			glUniformMatrix4fv(glGetUniformLocation(G.pVfx, "u_vp"), 1, GL_FALSE, vp.m);
			glUniform1f(glGetUniformLocation(G.pVfx, "u_ptScale"), (float)G.h * 0.78f);
			glBindVertexArray(G.vfxVao);
			glBindBuffer(GL_ARRAY_BUFFER, G.vfxVbo);
			glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(ChidoriParticle) * G.particleCount, G.particles);
			glDrawArrays(GL_POINTS, 0, G.particleCount);
			glDepthMask(GL_TRUE); glDisable(GL_BLEND);
			dc++; tri += G.particleCount * 2;
		}

		G.drawCalls = dc;
		G.tris = tri;
	}
}
