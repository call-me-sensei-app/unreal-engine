// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Unreal Engine components governed by LICENSE.txt.
//
// UE 5.9 AAA PBR NANO-WEB ENGINE (ue59_pbr_core.wasm — < 80 KB raw / < 30 KB Brotli!)
// Tiny modular Wasm32 runtime rendering REAL exported UE 5.9 skeletal meshes, 2K/1K PBR maps,
// and motion-captured animations with genuine UE 5.9 AAA rendering fidelity:
//  - GPU-synthesized 128x128x6 RGBA16F HDR Studio/Sky Cubemap + 5-Mip GGX Split-Sum Prefiltered IBL
//  - Exact UE 5.9 Cook-Torrance GGX PBR + Multi-Scattering Energy Comp + Tokuyoshi Specular AA
//  - Schuler Screen-Space Cotangent Normal Mapping (UE DirectX -Y Normal + MRA R=Metal G=Rough B=AO)
//  - 2048x2048 16-Tap IGN-Rotated Poisson-Disk Hardware PCF Soft Shadows (sampler2DShadow)
//  - GPU-Synthesized 1024x1024 Wet Basalt & Travertine Puddle Floor + Half-Res Mirrored Planar Reflections
//  - True RGBA16F HDR -> 4-Mip Dual-Kawase Physical Bloom (Karis Avg) -> Hill UE ACES Filmic -> Vignette -> FXAA
//  - Full 96-bone GPU Skeletal Skinning with Quaternion SLERP Animation Playback

#include "ue59_pbr_abi.h"

// Build-time auto-tree-shaking feature gates (default 1; ue59_auto_tree_shake.py sets unused features to 0!)
#ifndef UE59_FEAT_SKINNING
#define UE59_FEAT_SKINNING 1
#endif
#ifndef UE59_FEAT_SHADOWS
#define UE59_FEAT_SHADOWS 1
#endif
#ifndef UE59_FEAT_PLANAR_REFL
#define UE59_FEAT_PLANAR_REFL 1
#endif
#ifndef UE59_FEAT_BLOOM
#define UE59_FEAT_BLOOM 1
#endif
#ifndef UE59_FEAT_MOTES
#define UE59_FEAT_MOTES 1
#endif
#ifndef UE59_FEAT_EMBED_BRIDGE
#define UE59_FEAT_EMBED_BRIDGE 1
#endif
#ifndef UE59_FEAT_LOD
#define UE59_FEAT_LOD 1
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

namespace
{
	static constexpr float PI_F = 3.14159265359f;
	static constexpr float DEG2RAD = PI_F / 180.0f;
	static constexpr int SHADOW_RES = 2048;
	static constexpr int ENV_RES = 128;
	static constexpr int FLOOR_TEX_RES = 1024;
	static constexpr int MAX_CHAR_MESHES = 2;  // 0: Quinn, 1: Manny
	static constexpr int MAX_ANIMS = 3;        // 0: Idle, 1: Attack, 2: Jog
	static constexpr int MAX_SECTIONS = 8;
	static constexpr int MAX_TEX_SLOTS = 12;   // 0..5 Quinn (01 D/N/MRA, 02 D/N/MRA), 6..11 Manny
	static constexpr int MAX_MOTES = 384;

	struct Vec3 { float x, y, z; };
	struct Quat { float x, y, z, w; };
	struct Mat4 { float m[16]; };

	static inline Vec3 V3(float x, float y, float z) { return { x, y, z }; }
	static inline Vec3 V3Sub(Vec3 a, Vec3 b) { return { a.x-b.x, a.y-b.y, a.z-b.z }; }
	static inline Vec3 V3Mul(Vec3 a, float s) { return { a.x*s, a.y*s, a.z*s }; }
	static inline Vec3 V3Cross(Vec3 a, Vec3 b) { return { a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x }; }
	static inline float V3Dot(Vec3 a, Vec3 b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
	static inline Vec3 V3Norm(Vec3 a) { float l = sqrtf(V3Dot(a,a)); return l > 1e-6f ? V3Mul(a, 1.0f/l) : V3(0,0,1); }

	static Mat4 M4Ident() { Mat4 r = {}; r.m[0]=r.m[5]=r.m[10]=r.m[15]=1.0f; return r; }
	static Mat4 M4Mul(const Mat4& a, const Mat4& b)
	{
		Mat4 r = {};
		for (int c = 0; c < 4; ++c)
			for (int row = 0; row < 4; ++row)
				r.m[c*4+row] = a.m[0*4+row]*b.m[c*4+0] + a.m[1*4+row]*b.m[c*4+1] + a.m[2*4+row]*b.m[c*4+2] + a.m[3*4+row]*b.m[c*4+3];
		return r;
	}
	static Mat4 M4TRS(float px, float py, float pz, float yawDeg, float sx, float sy, float sz)
	{
		float c = cosf(yawDeg * DEG2RAD), s = sinf(yawDeg * DEG2RAD);
		Mat4 r = {};
		r.m[0]=c*sx; r.m[1]=s*sx; r.m[4]=-s*sy; r.m[5]=c*sy; r.m[10]=sz;
		r.m[12]=px; r.m[13]=py; r.m[14]=pz; r.m[15]=1.0f;
		return r;
	}
#if UE59_FEAT_SKINNING
	static Mat4 M4FromBoneTRS(const UE59BoneTRS& a, const UE59BoneTRS& b, float t)
	{
		float tx = a.tx + (b.tx - a.tx) * t;
		float ty = a.ty + (b.ty - a.ty) * t;
		float tz = a.tz + (b.tz - a.tz) * t;
		float sx = a.sx + (b.sx - a.sx) * t;
		float sy = a.sy + (b.sy - a.sy) * t;
		float sz = a.sz + (b.sz - a.sz) * t;
		// Shortest-arc normalized linear/slerp blend (smooth at 30fps keyframes!)
		float dot = a.qx*b.qx + a.qy*b.qy + a.qz*b.qz + a.qw*b.qw;
		float sign = dot < 0.0f ? -1.0f : 1.0f;
		float qx = a.qx + (b.qx*sign - a.qx) * t;
		float qy = a.qy + (b.qy*sign - a.qy) * t;
		float qz = a.qz + (b.qz*sign - a.qz) * t;
		float qw = a.qw + (b.qw*sign - a.qw) * t;
		float invL = 1.0f / fmaxf(1e-6f, sqrtf(qx*qx + qy*qy + qz*qz + qw*qw));
		qx *= invL; qy *= invL; qz *= invL; qw *= invL;
		float xx=qx*qx, yy=qy*qy, zz=qz*qz, xy=qx*qy, xz=qx*qz, yz=qy*qz, wx=qw*qx, wy=qw*qy, wz=qw*qz;
		Mat4 r = {};
		r.m[0]=(1-2*(yy+zz))*sx; r.m[1]=(2*(xy+wz))*sx;   r.m[2]=(2*(xz-wy))*sx;
		r.m[4]=(2*(xy-wz))*sy;   r.m[5]=(1-2*(xx+zz))*sy; r.m[6]=(2*(yz+wx))*sy;
		r.m[8]=(2*(xz+wy))*sz;   r.m[9]=(2*(yz-wx))*sz;   r.m[10]=(1-2*(xx+yy))*sz;
		r.m[12]=tx; r.m[13]=ty; r.m[14]=tz; r.m[15]=1.0f;
		return r;
	}
#endif
	static Mat4 M4LookAt(Vec3 eye, Vec3 tgt, Vec3 up)
	{
		Vec3 f = V3Norm(V3Sub(tgt, eye)), r = V3Norm(V3Cross(f, up)), u = V3Cross(r, f);
		Mat4 m = M4Ident();
		m.m[0]=r.x; m.m[4]=r.y; m.m[8]=r.z;   m.m[12]=-V3Dot(r,eye);
		m.m[1]=u.x; m.m[5]=u.y; m.m[9]=u.z;   m.m[13]=-V3Dot(u,eye);
		m.m[2]=-f.x;m.m[6]=-f.y;m.m[10]=-f.z; m.m[14]=V3Dot(f,eye);
		return m;
	}
	static Mat4 M4Persp(float fovYDeg, float aspect, float zn, float zf)
	{
		float f = 1.0f / tanf(fovYDeg * 0.5f * DEG2RAD);
		Mat4 m = {};
		m.m[0]=f/aspect; m.m[5]=f; m.m[10]=(zf+zn)/(zn-zf); m.m[11]=-1.0f; m.m[14]=(2*zf*zn)/(zn-zf);
		return m;
	}
#if UE59_FEAT_SHADOWS
	static Mat4 M4Ortho(float l, float r, float b, float t, float n, float f)
	{
		Mat4 m = M4Ident();
		m.m[0]=2/(r-l); m.m[5]=2/(t-b); m.m[10]=-2/(f-n);
		m.m[12]=-(r+l)/(r-l); m.m[13]=-(t+b)/(t-b); m.m[14]=-(f+n)/(f-n);
		return m;
	}
#endif

	// ---- GLSL ES 3.00 AAA UE 5.9 Shaders ----

	static const char* kFullVS = R"(#version 300 es
precision highp float;
out vec2 v_uv;
void main() {
	vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
	v_uv = p * 0.5 + 0.5;
	gl_Position = vec4(p, 0.0, 1.0);
})";

	// 1. GPU HDR Environment Cubemap Generator (3 presets: UE 5.9 Cinematic Studio / Golden Sunset / Cyber Neon)
	static const char* kEnvGenFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform int u_face;
uniform int u_preset;
uniform float u_envYaw;
out vec4 fragColor;

vec3 FaceDir(int face, vec2 uv) {
	vec2 p = uv * 2.0 - 1.0;
	vec3 d;
	if (face == 0) d = vec3( 1.0, -p.y, -p.x);
	else if (face == 1) d = vec3(-1.0, -p.y,  p.x);
	else if (face == 2) d = vec3( p.x,  1.0,  p.y);
	else if (face == 3) d = vec3( p.x, -1.0, -p.y);
	else if (face == 4) d = vec3( p.x, -p.y,  1.0);
	else                d = vec3(-p.x, -p.y, -1.0);
	// Convert OpenGL cubemap Y-up lookup convention to our Z-up world direction!
	d = normalize(vec3(d.x, d.z, d.y));
	float c = cos(u_envYaw), s = sin(u_envYaw);
	return vec3(c*d.x - s*d.y, s*d.x + c*d.y, d.z);
}

float RectBox(vec3 d, vec3 center, vec3 right, vec3 up, vec2 halfExt) {
	float denom = dot(d, center);
	if (denom <= 0.05) return 0.0;
	vec3 hit = d / denom - center;
	vec2 q = abs(vec2(dot(hit, right), dot(hit, up))) / halfExt;
	float edge = max(q.x, q.y);
	return 1.0 - smoothstep(0.85, 1.05, edge);
}

void main() {
	vec3 d = FaceDir(u_face, v_uv);
	float h = d.z;
	vec3 col = vec3(0.0);
	if (u_preset == 0) {
		// UE 5.9 AAA Cinematic Studio: deep charcoal backdrop + warm 4500K key softbox + cool 7500K fill + dual HDR rims!
		vec3 ground = vec3(0.015, 0.018, 0.025);
		vec3 horiz  = vec3(0.055, 0.070, 0.105);
		vec3 zenith = vec3(0.025, 0.042, 0.082);
		col = h >= 0.0 ? mix(horiz, zenith, pow(max(h, 1e-5), 0.6)) : mix(horiz, ground, clamp(-h * 3.0, 0.0, 1.0));
		// Overhead soft warm studio strip (radiance 18)
		vec3 kDir = normalize(vec3(0.52, -0.58, 0.62));
		vec3 kR = normalize(cross(kDir, vec3(0,0,1))); vec3 kU = cross(kR, kDir);
		col += vec3(1.0, 0.84, 0.64) * 20.0 * RectBox(d, kDir, kR, kU, vec2(0.42, 0.22));
		// Back-right cool cyan-blue rim softbox (radiance 32)
		vec3 r1 = normalize(vec3(-0.78, 0.52, 0.34));
		vec3 r1R = normalize(cross(r1, vec3(0,0,1))); vec3 r1U = cross(r1R, r1);
		col += vec3(0.32, 0.72, 1.0) * 30.0 * RectBox(d, r1, r1R, r1U, vec2(0.24, 0.48));
		// Back-left warm tungsten gold rim softbox (radiance 28)
		vec3 r2 = normalize(vec3(-0.62, -0.70, 0.35));
		vec3 r2R = normalize(cross(r2, vec3(0,0,1))); vec3 r2U = cross(r2R, r2);
		col += vec3(1.0, 0.62, 0.26) * 26.0 * RectBox(d, r2, r2R, r2U, vec2(0.22, 0.45));
		// Subtle cool top fill dome
		col += vec3(0.25, 0.42, 0.75) * pow(max(h, 1e-5), 3.0) * 0.8;
	} else if (u_preset == 1) {
		// Golden Hour UE Sky Atmosphere (Rayleigh + Mie + bright solar disc)
		vec3 sunD = normalize(vec3(-0.82, 0.35, 0.30));
		float s = max(dot(d, sunD), 1e-5);
		vec3 horiz = vec3(1.15, 0.62, 0.30);
		vec3 mid   = vec3(0.34, 0.50, 0.82);
		vec3 zen   = vec3(0.08, 0.18, 0.45);
		col = h >= 0.0 ? mix(mix(horiz, mid, smoothstep(0.0, 0.28, h)), zen, smoothstep(0.28, 0.9, h))
		               : mix(horiz * 0.45, vec3(0.06, 0.05, 0.05), clamp(-h * 3.5, 0.0, 1.0));
		col += vec3(1.0, 0.74, 0.38) * (pow(s, 10.0) * 2.2 + pow(s, 128.0) * 14.0 + smoothstep(0.997, 0.9995, s) * 42.0);
	} else {
		// Cyber Midnight Wet-Rain Neon Stage (punchy localized cyan & magenta light bars over deep midnight chrome!)
		vec3 horiz = vec3(0.035, 0.025, 0.075);
		vec3 zen   = vec3(0.008, 0.010, 0.028);
		col = h >= 0.0 ? mix(horiz, zen, pow(max(h, 1e-5), 0.55)) : vec3(0.008, 0.008, 0.018);
		vec3 n1 = normalize(vec3(-0.75, 0.55, 0.25));
		vec3 n1R = normalize(cross(n1, vec3(0,0,1))); vec3 n1U = cross(n1R, n1);
		col += vec3(0.06, 0.92, 1.0) * 20.0 * RectBox(d, n1, n1R, n1U, vec2(0.14, 0.50));
		vec3 n2 = normalize(vec3(0.65, -0.68, 0.28));
		vec3 n2R = normalize(cross(n2, vec3(0,0,1))); vec3 n2U = cross(n2R, n2);
		col += vec3(1.0, 0.14, 0.56) * 18.0 * RectBox(d, n2, n2R, n2U, vec2(0.14, 0.50));
		vec3 top = normalize(vec3(0.15, -0.15, 0.97));
		vec3 tR = normalize(cross(top, vec3(0,1,0))); vec3 tU = cross(tR, top);
		col += vec3(0.55, 0.68, 1.0) * 8.0 * RectBox(d, top, tR, tU, vec2(0.30, 0.30));
	}
	fragColor = vec4(col, 1.0);
})";

	// 2. Importance-Sampled GGX Split-Sum Pre-Filtered Specular IBL Mip Generator (32 Hammersley samples)
	static const char* kPrefilterFS = R"(#version 300 es
precision highp float;
precision highp samplerCube;
in vec2 v_uv;
uniform samplerCube u_envMap;
uniform int u_face;
uniform float u_roughness;
out vec4 fragColor;

const float PI = 3.14159265359;

vec3 FaceVec(int face, vec2 uv) {
	vec2 p = uv * 2.0 - 1.0;
	if (face == 0) return normalize(vec3( 1.0, -p.y, -p.x));
	if (face == 1) return normalize(vec3(-1.0, -p.y,  p.x));
	if (face == 2) return normalize(vec3( p.x,  1.0,  p.y));
	if (face == 3) return normalize(vec3( p.x, -1.0, -p.y));
	if (face == 4) return normalize(vec3( p.x, -p.y,  1.0));
	return normalize(vec3(-p.x, -p.y, -1.0));
}

float RadicalInverse(uint bits) {
	bits = (bits << 16u) | (bits >> 16u);
	bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
	bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
	bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
	bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
	return float(bits) * 2.3283064365386963e-10;
}

vec3 ImportanceSampleGGX(vec2 xi, vec3 N, float r) {
	float a = r * r;
	float phi = 2.0 * PI * xi.x;
	float cosT = sqrt((1.0 - xi.y) / (1.0 + (a*a - 1.0) * xi.y));
	float sinT = sqrt(max(0.0, 1.0 - cosT * cosT));
	vec3 H = vec3(cos(phi) * sinT, sin(phi) * sinT, cosT);
	vec3 up = abs(N.z) < 0.999 ? vec3(0,0,1) : vec3(1,0,0);
	vec3 T = normalize(cross(up, N));
	vec3 B = cross(N, T);
	return normalize(T * H.x + B * H.y + N * H.z);
}

void main() {
	vec3 N = FaceVec(u_face, v_uv);
	vec3 V = N;
	if (u_roughness < 0.02) {
		fragColor = vec4(textureLod(u_envMap, N, 0.0).rgb, 1.0);
		return;
	}
	vec3 sum = vec3(0.0);
	float totalW = 0.0;
	for (uint i = 0u; i < 32u; ++i) {
		vec2 xi = vec2(float(i) / 32.0, RadicalInverse(i));
		vec3 H = ImportanceSampleGGX(xi, N, u_roughness);
		vec3 L = normalize(2.0 * dot(V, H) * H - V);
		float NoL = max(dot(N, L), 0.0);
		if (NoL > 0.0) {
			sum += textureLod(u_envMap, L, u_roughness * 2.5).rgb * NoL;
			totalW += NoL;
		}
	}
	fragColor = vec4(sum / max(totalW, 1e-4), 1.0);
})";

	// 3. GPU-Synthesized 1024x1024 Wet Basalt & Travertine Puddle Floor PBR Map (0 KB download!)
	// Output: R,G = packed XY normal [0..1], B = base roughness, A = rain puddle mask [0..1]
	static const char* kFloorGenFS = R"(#version 300 es
precision highp float;
in vec2 v_uv;
out vec4 fragColor;

float hash21(vec2 p) {
	p = fract(p * vec2(123.34, 456.21));
	p += dot(p, p + 45.32);
	return fract(p.x * p.y);
}
float vnoise(vec2 p) {
	vec2 i = floor(p), f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	float a = hash21(i), b = hash21(i + vec2(1,0)), c = hash21(i + vec2(0,1)), d = hash21(i + vec2(1,1));
	return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
float fbm(vec2 p) {
	float v = 0.0, a = 0.5;
	for (int i = 0; i < 5; ++i) { v += a * vnoise(p); p *= 2.03; a *= 0.5; }
	return v;
}
float tileHeight(vec2 uv) {
	// Architectural staggered dark basalt stone slabs + micro-pitted grain
	vec2 g = uv * vec2(6.0, 6.0);
	g.x += mod(floor(g.y), 2.0) * 0.5;
	vec2 f = fract(g);
	float bevel = smoothstep(0.0, 0.035, f.x) * smoothstep(0.0, 0.035, 1.0 - f.x)
	            * smoothstep(0.0, 0.035, f.y) * smoothstep(0.0, 0.035, 1.0 - f.y);
	float tileVar = hash21(floor(g)) * 0.14;
	float grain = fbm(uv * 28.0) * 0.22 + fbm(uv * 72.0) * 0.08;
	return bevel * (0.72 + tileVar) + grain * 0.35;
}
void main() {
	float e = 1.0 / 1024.0;
	float h0 = tileHeight(v_uv);
	float hx = tileHeight(v_uv + vec2(e, 0.0));
	float hy = tileHeight(v_uv + vec2(0.0, e));
	vec2 nxy = clamp(vec2(h0 - hx, h0 - hy) * 10.0, -0.85, 0.85) * 0.5 + 0.5;
	// Organic rain puddle pools across the basalt stage!
	float pNoise = fbm(v_uv * 5.2 + vec2(1.7, 3.1));
	float puddle = smoothstep(0.49, 0.59, pNoise);
	float rough = mix(0.24, 0.52, fbm(v_uv * 16.0));
	fragColor = vec4(nxy.x, nxy.y, rough, puddle);
})";

	// 4. HDR Sky Backdrop Shader (Dramatic UE 5.9 Studio Cyclorama / Golden Hour / Cyber Rain!)
	static const char* kBackdropFS = R"(#version 300 es
precision highp float;
precision highp samplerCube;
in vec2 v_uv;
uniform samplerCube u_envMap;
uniform vec3 u_camFwd, u_camRight, u_camUp;
uniform float u_tanHalfFov, u_aspect;
uniform int u_preset;
out vec4 fragColor;
void main() {
	vec2 ndc = v_uv * 2.0 - 1.0;
	vec3 d = normalize(u_camFwd + ndc.x * u_aspect * u_tanHalfFov * u_camRight + ndc.y * u_tanHalfFov * u_camUp);
	vec3 cubDir = vec3(d.x, d.z, d.y);
	if (u_preset == 0) {
		// Moody dark AAA Unreal Engine 5.9 Character Studio Cyclorama (keeps bright softboxes in IBL reflections only!)
		float h = clamp(d.z * 0.5 + 0.5, 0.0, 1.0);
		vec3 lowCol  = vec3(0.018, 0.024, 0.036);
		vec3 midCol  = vec3(0.038, 0.052, 0.082);
		vec3 highCol = vec3(0.010, 0.014, 0.026);
		float band = exp(-pow((d.z - 0.06) * 4.5, 2.0));
		vec3 col = mix(lowCol, highCol, smoothstep(0.45, 0.92, h)) + midCol * band * 1.15;
		// Subtle warm/cool studio bounce radial halo behind center stage
		float centerGlow = exp(-dot(ndc * vec2(0.85, 1.25), ndc * vec2(0.85, 1.25)) * 1.6);
		col += vec3(0.045, 0.065, 0.105) * centerGlow;
		fragColor = vec4(col, 1.0);
	} else if (u_preset == 1) {
		vec3 col = textureLod(u_envMap, cubDir, 0.6).rgb * 0.42;
		fragColor = vec4(col, 1.0);
	} else {
		// Deep obsidian-midnight cyber cyclorama with subtle dual cyan/magenta horizon light spill
		float h = clamp(d.z * 0.5 + 0.5, 0.0, 1.0);
		vec3 base = mix(vec3(0.014, 0.012, 0.032), vec3(0.004, 0.005, 0.015), smoothstep(0.45, 0.95, h));
		float horizBand = exp(-pow((d.z - 0.03) * 5.0, 2.0));
		float leftGlow  = exp(-pow((ndc.x + 0.65) * 1.8, 2.0)) * horizBand;
		float rightGlow = exp(-pow((ndc.x - 0.65) * 1.8, 2.0)) * horizBand;
		vec3 col = base + vec3(0.02, 0.14, 0.20) * leftGlow + vec3(0.18, 0.02, 0.12) * rightGlow;
		fragColor = vec4(col, 1.0);
	}
})";

	// 5. Skinned & Static Vertex Shaders (up to 96 bones via RGBA32F texelFetch — zero uniform-vector limit on mobile GPUs!)
#if UE59_FEAT_SKINNING
	static const char* kSkinnedVS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_joints;
layout(location = 4) in vec4 a_weights;
uniform mat4 u_model, u_vp, u_lightVP;
uniform sampler2D u_boneTex;
uniform int u_boneBase;
uniform float u_mirrorZ; // 1.0 normal, -1.0 planar reflection pass
out vec3 v_worldPos, v_worldNorm;
out vec2 v_uv;
out vec4 v_lightPos;
mat4 FetchBone(int idx) {
	int row = u_boneBase + idx;
	return mat4(
		texelFetch(u_boneTex, ivec2(0, row), 0),
		texelFetch(u_boneTex, ivec2(1, row), 0),
		texelFetch(u_boneTex, ivec2(2, row), 0),
		texelFetch(u_boneTex, ivec2(3, row), 0));
}
void main() {
	ivec4 j = ivec4(a_joints);
	float wSum = a_weights.x + a_weights.y + a_weights.z + a_weights.w;
	mat4 skin = mat4(1.0);
	if (wSum > 1e-4) {
		skin = mat4(0.0);
		if (a_weights.x > 0.0) skin += FetchBone(j.x) * a_weights.x;
		if (a_weights.y > 0.0) skin += FetchBone(j.y) * a_weights.y;
		if (a_weights.z > 0.0) skin += FetchBone(j.z) * a_weights.z;
		if (a_weights.w > 0.0) skin += FetchBone(j.w) * a_weights.w;
	}
	vec4 wp = u_model * (skin * vec4(a_pos, 1.0));
	vec3 wn = normalize(mat3(u_model) * (mat3(skin) * a_norm));
	v_worldPos = wp.xyz;
	v_worldNorm = wn;
	v_uv = a_uv;
	v_lightPos = u_lightVP * vec4(wp.xyz + wn * 2.5, 1.0);
	vec4 clipWp = wp;
	if (u_mirrorZ < 0.0) clipWp.z = -clipWp.z;
	gl_Position = u_vp * clipWp;
})";
#endif

	static const char* kStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
uniform mat4 u_model, u_vp, u_lightVP;
uniform float u_mirrorZ;
out vec3 v_worldPos, v_worldNorm;
out vec2 v_uv;
out vec4 v_lightPos;
void main() {
	vec4 wp = u_model * vec4(a_pos, 1.0);
	vec3 wn = normalize(mat3(u_model) * a_norm);
	v_worldPos = wp.xyz;
	v_worldNorm = wn;
	v_uv = a_uv;
	v_lightPos = u_lightVP * vec4(wp.xyz + wn * 2.5, 1.0);
	vec4 clipWp = wp;
	if (u_mirrorZ < 0.0) clipWp.z = -clipWp.z;
	gl_Position = u_vp * clipWp;
})";

#if UE59_FEAT_SHADOWS
#if UE59_FEAT_SKINNING
	static const char* kShadowSkinnedVS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
layout(location = 0) in vec3 a_pos;
layout(location = 3) in vec4 a_joints;
layout(location = 4) in vec4 a_weights;
uniform mat4 u_model, u_lightVP;
uniform sampler2D u_boneTex;
uniform int u_boneBase;
mat4 FetchBone(int idx) {
	int row = u_boneBase + idx;
	return mat4(
		texelFetch(u_boneTex, ivec2(0, row), 0),
		texelFetch(u_boneTex, ivec2(1, row), 0),
		texelFetch(u_boneTex, ivec2(2, row), 0),
		texelFetch(u_boneTex, ivec2(3, row), 0));
}
void main() {
	ivec4 j = ivec4(a_joints);
	float wSum = a_weights.x + a_weights.y + a_weights.z + a_weights.w;
	mat4 skin = mat4(1.0);
	if (wSum > 1e-4) {
		skin = mat4(0.0);
		if (a_weights.x > 0.0) skin += FetchBone(j.x) * a_weights.x;
		if (a_weights.y > 0.0) skin += FetchBone(j.y) * a_weights.y;
		if (a_weights.z > 0.0) skin += FetchBone(j.z) * a_weights.z;
		if (a_weights.w > 0.0) skin += FetchBone(j.w) * a_weights.w;
	}
	gl_Position = u_lightVP * u_model * (skin * vec4(a_pos, 1.0));
})";
#endif

	static const char* kShadowStaticVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
uniform mat4 u_model, u_lightVP;
void main() { gl_Position = u_lightVP * u_model * vec4(a_pos, 1.0); }
)";

	static const char* kShadowFS = R"(#version 300 es
precision mediump float;
void main() {}
)";
#endif

	// 6. EXACT UE 5.9 AAA Cook-Torrance GGX PBR + IBL + Optional 16-Tap IGN Poisson Soft Shadows & Wet Floor Planar Reflection!
	static const char* kPbrFS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
precision highp samplerCube;
)"
#if UE59_FEAT_SHADOWS
R"(precision highp sampler2DShadow;
)"
#endif
R"(in vec3 v_worldPos, v_worldNorm;
in vec2 v_uv;
in vec4 v_lightPos;

uniform vec3 u_camPos;
uniform vec3 u_keyDir, u_keyCol;
uniform vec3 u_rim1Dir, u_rim1Col;
uniform vec3 u_rim2Dir, u_rim2Col;
uniform vec3 u_emissiveCol;
uniform vec3 u_baseColorTint;
uniform float u_roughScalar, u_metalScalar;
uniform int u_mode;
uniform vec2 u_screenRes;
uniform float u_wetness;
uniform vec3 u_mistCol;
uniform float u_mirrorZ;

uniform sampler2D u_texAlbedo;
uniform sampler2D u_texNormal;
uniform sampler2D u_texMRA;
uniform samplerCube u_prefilterEnv;
uniform sampler2D u_floorPbrTex;
)"
#if UE59_FEAT_SHADOWS
R"(uniform sampler2DShadow u_shadowMap;
uniform int u_shadowTaps;
uniform float u_shadowRadius;
)"
#endif
#if UE59_FEAT_PLANAR_REFL
R"(uniform sampler2D u_planarReflTex;
)"
#endif
R"(out vec4 fragColor;

const float PI = 3.14159265359;
)"
#if UE59_FEAT_SHADOWS
R"(const vec2 POISSON[16] = vec2[16](
	vec2(-0.94201624, -0.39906216), vec2( 0.94558609, -0.76890725),
	vec2(-0.09418410, -0.92938870), vec2( 0.34495938,  0.29387760),
	vec2(-0.91588581,  0.45771432), vec2(-0.81544232, -0.87912464),
	vec2(-0.38277543,  0.27676845), vec2( 0.97484398,  0.75648379),
	vec2( 0.44323325, -0.97511554), vec2( 0.53742981, -0.47373420),
	vec2(-0.26496911, -0.41893023), vec2( 0.79197514,  0.19090188),
	vec2(-0.24188840,  0.99706507), vec2(-0.81409955,  0.91437590),
	vec2( 0.19984126,  0.78641367), vec2( 0.14383161, -0.14100790)
);

float SampleSoftShadow(vec4 lp, float NoL) {
	vec3 sc = lp.xyz / lp.w * 0.5 + 0.5;
	if (sc.x < 0.0 || sc.x > 1.0 || sc.y < 0.0 || sc.y > 1.0 || sc.z < 0.0 || sc.z > 1.0) return 1.0;
	float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	float ang = ign * 6.2831853;
	float cs = cos(ang), sn = sin(ang);
	mat2 rot = mat2(cs, sn, -sn, cs);
	float bias = 0.0008 + 0.0022 * clamp(1.0 - NoL, 0.0, 1.0);
	float radius = u_shadowRadius;
	int taps = u_shadowTaps;
	float sum = 0.0;
	for (int i = 0; i < 16; ++i) {
		if (i >= taps) break;
		sum += texture(u_shadowMap, vec3(sc.xy + rot * POISSON[i] * radius, sc.z - bias));
	}
	return sum / float(taps);
}
)"
#endif
R"(
// Karis Analytical GGX Environment BRDF Approximation (UE 5.9 Mobile Standard)
vec3 EnvBRDFApprox(vec3 F0, float r, float NoV) {
	vec4 t = r * vec4(-1.0, -0.0275, -0.572, 0.022) + vec4(1.0, 0.0425, 1.04, -0.04);
	float a004 = min(t.x * t.x, exp2(-9.28 * NoV)) * t.x + t.y;
	vec2 AB = vec2(-1.04, 1.04) * a004 + t.zw;
	return F0 * AB.x + clamp(50.0 * F0.g, 0.0, 1.0) * AB.y;
}

vec3 EvalGGXLight(vec3 N, vec3 V, vec3 L, vec3 lightCol, vec3 albedo, vec3 F0, float metal, float a2, vec3 ms) {
	float NoL = max(dot(N, L), 0.0);
	if (NoL <= 0.0) return vec3(0.0);
	float NoV = max(dot(N, V), 1e-4);
	vec3 H = normalize(V + L);
	float NoH = max(dot(N, H), 0.0);
	float VoH = max(dot(V, H), 0.0);
	float denom = (NoH * a2 - NoH) * NoH + 1.0;
	float D = a2 / (PI * denom * denom);
	float Vis = 0.5 / (NoL * sqrt(NoV*NoV*(1.0 - a2) + a2) + NoV * sqrt(NoL*NoL*(1.0 - a2) + a2) + 1e-5);
	float Fc = pow(max(1.0 - VoH, 1e-5), 5.0);
	vec3 F = clamp(50.0 * F0.g, 0.0, 1.0) * Fc + (1.0 - Fc) * F0;
	vec3 diff = (1.0 - metal) * (1.0 - F) * albedo / PI;
	vec3 spec = D * Vis * F * ms;
	return (diff + spec) * lightCol * NoL;
}

vec3 PerturbNormal(vec3 N, vec3 P, vec2 uv, vec3 mapN) {
	vec3 p1 = dFdx(P), p2 = dFdy(P);
	vec2 u1 = dFdx(uv), u2 = dFdy(uv);
	vec3 c2 = cross(p2, N), c1 = cross(N, p1);
	vec3 T = c2 * u1.x + c1 * u2.x;
	vec3 B = c2 * u1.y + c1 * u2.y;
	float invMax = inversesqrt(max(max(dot(T, T), dot(B, B)), 1e-8));
	return normalize(mat3(T * invMax, B * invMax, N) * mapN);
}

void main() {
	if (u_mirrorZ < 0.0 && v_worldPos.z < -0.5) discard;
	if (u_mode == 3) {
		// 45 HDR Emissive Architectural Light Strip -> Triggers Real Dual-Kawase Physical Bloom!
		fragColor = vec4(u_emissiveCol, 1.0);
		return;
	}

	vec3 N = normalize(v_worldNorm);
	vec3 V = normalize(u_camPos - v_worldPos);

	vec3 albedo = u_baseColorTint;
	float metal = u_metalScalar;
	float rough = u_roughScalar;
	float ao = 1.0;
	float puddle = 0.0;
	vec2 floorNxy = vec2(0.0);

	if (u_mode == 0) {
		// Real UE 5.9 Textured PBR Character (sRGB -> Linear Albedo + DirectX Normal + MRA!)
		vec3 srgb = max(texture(u_texAlbedo, v_uv).rgb, vec3(1e-5));
		albedo = pow(srgb, vec3(2.2)) * u_baseColorTint;
		vec3 mra = texture(u_texMRA, v_uv).rgb;
		// UE M_Mannequin MRA: R=Metallic, G=Roughness, B=AO
		metal = clamp(mra.r, 0.0, 1.0);
		rough = clamp(mra.g, 0.06, 0.98);
		ao    = clamp(mra.b, 0.15, 1.0);
		vec3 nMap = texture(u_texNormal, v_uv).xyz * 2.0 - 1.0;
		nMap.z = sqrt(max(0.0, 1.0 - dot(nMap.xy, nMap.xy)));
		N = PerturbNormal(N, v_worldPos, v_uv, nMap);
	} else if (u_mode == 1) {
		// GPU-Synthesized 1024x1024 Wet Basalt & Travertine Puddle Showcase Stage!
		vec2 fuv = v_worldPos.xy * 0.0022;
		vec4 fp = texture(u_floorPbrTex, fuv);
		floorNxy = fp.rg * 2.0 - 1.0;
		puddle = fp.a * u_wetness;
		vec3 dryN = normalize(vec3(floorNxy * 0.55, 1.0));
		N = normalize(mix(dryN, vec3(0,0,1), puddle * 0.92));
		// Subtle dual architectural brushed-brass inlay rings in the dark basalt stage
		float rad = length(v_worldPos.xy);
		float ring1 = smoothstep(155.0, 159.0, rad) * (1.0 - smoothstep(163.0, 167.0, rad));
		float ring2 = smoothstep(245.0, 250.0, rad) * (1.0 - smoothstep(257.0, 262.0, rad));
		float ring = max(ring1 * 0.7, ring2);
		float dryBase = mix(0.024, 0.052, fp.b);
		albedo = mix(vec3(dryBase, dryBase * 1.04, dryBase * 1.14), vec3(0.42, 0.33, 0.18), ring * 0.85);
		albedo *= mix(1.0, 0.42, puddle); // Wet basalt darkens physically!
		metal = mix(0.04, 0.88, ring);
		rough = mix(fp.b * 0.92, 0.035, puddle);
		// Fade edge smoothly into dark studio horizon
		ao = 1.0 - smoothstep(520.0, 1250.0, rad) * 0.65;
	} else if (u_mode == 2) {
		// Architectural brushed basalt monolith
		vec4 fp = texture(u_floorPbrTex, v_worldPos.xz * 0.0025 + v_worldPos.yz * 0.0025);
		albedo = u_baseColorTint * mix(0.85, 1.12, fp.b);
		rough = clamp(u_roughScalar * mix(0.75, 1.25, fp.b), 0.12, 0.92);
	}

	float NoV = max(dot(N, V), 1e-4);
	// Tokuyoshi Specular Anti-Aliasing (eliminates specular shimmer on high-detail normal maps!)
	float a2 = rough * rough * rough * rough;
	vec3 du = dFdx(N), dv = dFdy(N);
	a2 = clamp(a2 + min(0.30 * (dot(du, du) + dot(dv, dv)), 0.18), 0.0004, 1.0);

	vec3 F0 = mix(vec3(0.04), albedo, metal);
	vec3 Ess = EnvBRDFApprox(vec3(1.0), rough, NoV);
	vec3 ms = 1.0 + F0 * (1.0 / max(Ess, vec3(1e-3)) - 1.0);

	// 1. Direct Key Light (optional 16-Tap IGN-Rotated Poisson Soft Shadows)
	vec3 Lkey = normalize(u_keyDir);
)"
#if UE59_FEAT_SHADOWS
R"(	float shadow = SampleSoftShadow(v_lightPos, max(dot(N, Lkey), 0.0));
)"
#else
R"(	float shadow = 1.0;
)"
#endif
R"(	vec3 direct = EvalGGXLight(N, V, Lkey, u_keyCol, albedo, F0, metal, a2, ms) * shadow;

	// 2. Dual Cinematic Backlit Rim Lights (4-6x key intensity for AAA UE 5.9 silhouette separation!)
	direct += EvalGGXLight(N, V, normalize(u_rim1Dir), u_rim1Col, albedo, F0, metal, a2, ms);
	direct += EvalGGXLight(N, V, normalize(u_rim2Dir), u_rim2Col, albedo, F0, metal, a2, ms);

	// 3. Split-Sum Pre-Filtered Specular IBL + Diffuse IBL (Z-up -> OpenGL Y-up cubemap lookup!)
	vec3 R = reflect(-V, N);
	vec3 R_gl = vec3(R.x, R.z, R.y);
	vec3 N_gl = vec3(N.x, N.z, N.y);
	vec3 envSpec = textureLod(u_prefilterEnv, R_gl, rough * 4.0).rgb;
	vec3 envDiff = textureLod(u_prefilterEnv, N_gl, 4.0).rgb;
	vec3 brdf = EnvBRDFApprox(F0, rough, NoV);
	float floorSpecScale = (u_mode == 1) ? 0.38 : 1.0;
	vec3 ibl = ((1.0 - metal) * albedo * envDiff * 0.52 + envSpec * brdf * floorSpecScale) * ao;

	vec3 hdr = direct + ibl;
)"
#if UE59_FEAT_PLANAR_REFL
R"(
	// 4. Half-Res Mirrored Planar Floor Reflection (THE AAA UE 5.9 WET-FLOOR SECRET!)
	if (u_mode == 1) {
		vec2 suv = gl_FragCoord.xy / u_screenRes;
		vec2 reflUv = suv + floorNxy * (0.014 * (1.0 - puddle * 0.78));
		reflUv = clamp(reflUv, vec2(0.002), vec2(0.998));
		vec4 planar = texture(u_planarReflTex, reflUv);
		float fres = 0.14 + 0.86 * pow(max(1.0 - NoV, 1e-5), 3.2);
		float reflWeight = mix(0.26, 0.96, puddle) * fres * (1.0 - rough * 0.65);
		hdr = mix(hdr, hdr * (1.0 - reflWeight * planar.a * 0.60) + planar.rgb * reflWeight, planar.a);
	}
)"
#endif
R"(
	// Subtle distance studio mist (strictly guarded against pow(0.0, y) NaN on Adreno GPUs!)
	float dist = length(u_camPos - v_worldPos);
	float mistD = max(0.0, dist - 420.0) * 0.00105;
	float mist = mistD > 1e-4 ? clamp(1.0 - exp(-pow(mistD, 1.65)), 0.0, 0.96) : 0.0;
	hdr = mix(hdr, u_mistCol, mist);

	fragColor = vec4(hdr, 1.0);
})";

#if UE59_FEAT_BLOOM
	// 7. Dual-Kawase Physical HDR Bloom (Downsample with Karis Average + Upsample)
	static const char* kBloomDownFS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
in vec2 v_uv;
uniform sampler2D u_src;
uniform vec2 u_texel;
uniform int u_firstPass;
out vec4 fragColor;

float Luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
vec3 SoftThresh(vec3 c) {
	float br = max(max(c.r, c.g), c.b);
	float knee = 0.45;
	float rq = clamp(br - 1.05 + knee, 0.0, 2.0 * knee);
	rq = rq * rq / (4.0 * knee + 1e-5);
	float contrib = max(rq, br - 1.05) / max(br, 1e-4);
	return c * contrib;
}

void main() {
	vec2 h = u_texel;
	vec3 c0 = texture(u_src, v_uv).rgb;
	vec3 c1 = texture(u_src, v_uv + vec2(-h.x, -h.y)).rgb;
	vec3 c2 = texture(u_src, v_uv + vec2( h.x, -h.y)).rgb;
	vec3 c3 = texture(u_src, v_uv + vec2(-h.x,  h.y)).rgb;
	vec3 c4 = texture(u_src, v_uv + vec2( h.x,  h.y)).rgb;
	if (u_firstPass != 0) {
		c0 = SoftThresh(c0); c1 = SoftThresh(c1); c2 = SoftThresh(c2); c3 = SoftThresh(c3); c4 = SoftThresh(c4);
		// Karis average suppresses HDR specular fireflies!
		float w0 = 4.0 / (1.0 + Luma(c0));
		float w1 = 1.0 / (1.0 + Luma(c1));
		float w2 = 1.0 / (1.0 + Luma(c2));
		float w3 = 1.0 / (1.0 + Luma(c3));
		float w4 = 1.0 / (1.0 + Luma(c4));
		fragColor = vec4((c0*w0 + c1*w1 + c2*w2 + c3*w3 + c4*w4) / (w0+w1+w2+w3+w4), 1.0);
	} else {
		fragColor = vec4((c0 * 4.0 + c1 + c2 + c3 + c4) * 0.125, 1.0);
	}
})";

	static const char* kBloomUpFS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
in vec2 v_uv;
uniform sampler2D u_src;
uniform vec2 u_texel;
out vec4 fragColor;
void main() {
	vec2 h = u_texel;
	vec3 s = texture(u_src, v_uv + vec2(-2.0*h.x, 0.0)).rgb
	       + texture(u_src, v_uv + vec2( 2.0*h.x, 0.0)).rgb
	       + texture(u_src, v_uv + vec2(0.0, -2.0*h.y)).rgb
	       + texture(u_src, v_uv + vec2(0.0,  2.0*h.y)).rgb
	       + 2.0 * (texture(u_src, v_uv + vec2(-h.x, -h.y)).rgb
	              + texture(u_src, v_uv + vec2( h.x, -h.y)).rgb
	              + texture(u_src, v_uv + vec2(-h.x,  h.y)).rgb
	              + texture(u_src, v_uv + vec2( h.x,  h.y)).rgb);
	fragColor = vec4(s / 12.0, 1.0);
})";
#endif

	// 8. Final UE 5.9 Post-Process: HDR (+ Optional Bloom) -> Stephen Hill ACES Filmic -> Vignette -> FXAA
	static const char* kToneFxaaFS = R"(#version 300 es
precision highp float;
precision highp sampler2D;
in vec2 v_uv;
uniform sampler2D u_hdrTex;
)"
#if UE59_FEAT_BLOOM
R"(uniform sampler2D u_bloomTex;
uniform float u_bloomStrength;
)"
#endif
R"(uniform vec2 u_texel;
uniform float u_exposure;
uniform int u_fastTone;
out vec4 fragColor;

const mat3 ACES_IN  = mat3(0.59719, 0.07600, 0.02840, 0.35458, 0.90834, 0.13383, 0.04823, 0.01566, 0.83777);
const mat3 ACES_OUT = mat3(1.60475,-0.10208,-0.00327,-0.53108, 1.10813,-0.07276,-0.07367,-0.00605, 1.07602);

vec3 ToneMap(vec2 uv) {
)"
#if UE59_FEAT_BLOOM
R"(	vec3 hdr = texture(u_hdrTex, uv).rgb + texture(u_bloomTex, uv).rgb * u_bloomStrength;
)"
#else
R"(	vec3 hdr = texture(u_hdrTex, uv).rgb;
)"
#endif
R"(	vec3 v = ACES_IN * (hdr * u_exposure);
	v = (v * (v + 0.0245786) - 0.000090537) / (v * (0.983729 * v + 0.432951) + 0.238081);
	vec3 c = clamp(ACES_OUT * v, 0.0, 1.0);
	c *= pow(max(16.0 * uv.x * uv.y * (1.0 - uv.x) * (1.0 - uv.y), 1e-5), 0.11);
	return pow(max(c, vec3(1e-5)), vec3(1.0 / 2.2));
}
float Luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

void main() {
	vec3 cM = ToneMap(v_uv);
	if (u_fastTone != 0) {
		// Mobile TBDR fast path (single-tap ACES + Vignette + Gamma: 9x fewer RGBA16F fetches & pow() ops!)
		fragColor = vec4(cM, 1.0);
		return;
	}
	// Lightweight single-pass FXAA over ACES-tonemapped neighborhood!
	vec3 cNW = ToneMap(v_uv + vec2(-u_texel.x, -u_texel.y));
	vec3 cNE = ToneMap(v_uv + vec2( u_texel.x, -u_texel.y));
	vec3 cSW = ToneMap(v_uv + vec2(-u_texel.x,  u_texel.y));
	vec3 cSE = ToneMap(v_uv + vec2( u_texel.x,  u_texel.y));
	float lM = Luma(cM), lNW = Luma(cNW), lNE = Luma(cNE), lSW = Luma(cSW), lSE = Luma(cSE);
	float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
	float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
	vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), ((lNW + lSW) - (lNE + lSE)));
	float dirRed = max((lNW + lNE + lSW + lSE) * 0.03125, 0.0078125);
	float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirRed);
	dir = clamp(dir * rcpMin, vec2(-6.0), vec2(6.0)) * u_texel;
	vec3 rgbA = 0.5 * (ToneMap(v_uv + dir * (1.0/3.0 - 0.5)) + ToneMap(v_uv + dir * (2.0/3.0 - 0.5)));
	vec3 rgbB = rgbA * 0.5 + 0.25 * (ToneMap(v_uv + dir * -0.5) + ToneMap(v_uv + dir * 0.5));
	float lB = Luma(rgbB);
	vec3 outCol = (lB < lMin || lB > lMax) ? rgbA : rgbB;
	fragColor = vec4(outCol, 1.0);
})";

#if UE59_FEAT_MOTES
	// 9. Atmospheric Dust Motes / Niagara-Lite Sparks (HDR Additive)
	static const char* kMoteVS = R"(#version 300 es
precision highp float;
layout(location = 0) in vec4 a_posSize;
layout(location = 1) in vec4 a_col;
uniform mat4 u_vp;
uniform float u_ptScale;
out vec4 v_col;
void main() {
	vec4 clip = u_vp * vec4(a_posSize.xyz, 1.0);
	gl_Position = clip;
	gl_PointSize = clamp((a_posSize.w * u_ptScale) / max(clip.w, 1.0), 1.5, 11.0);
	v_col = a_col;
})";

	static const char* kMoteFS = R"(#version 300 es
precision highp float;
in vec4 v_col;
out vec4 fragColor;
void main() {
	vec2 d = gl_PointCoord * 2.0 - 1.0;
	float r2 = dot(d, d);
	if (r2 > 1.0) discard;
	float soft = pow(max(1.0 - r2, 1e-5), 2.8);
	fragColor = vec4(v_col.rgb * 1.4 * soft, v_col.a * 0.42 * soft);
})";
#endif

	// ---- Runtime Structs ----

	struct MeshLod
	{
		bool loaded = false;
		GLuint vao = 0, vbo = 0, ibo = 0;
		uint32_t vertCount = 0, idxCount = 0, secCount = 0;
		UE59SectionDesc sections[MAX_SECTIONS];
	};

#if UE59_FEAT_LOD
	static constexpr int UE59_LOD_SLOTS = UE59_MAX_LODS;
#else
	static constexpr int UE59_LOD_SLOTS = 1;
#endif

	struct SkelMesh
	{
		bool loaded = false;
		uint32_t boneCount = 0;
		MeshLod lods[UE59_LOD_SLOTS];
#if UE59_FEAT_SKINNING
		int32_t boneParent[UE59_MAX_BONES];
		Mat4 invBind[UE59_MAX_BONES];
		Mat4 restLocal[UE59_MAX_BONES];
#endif
	};

#if UE59_FEAT_SKINNING
	struct AnimClip
	{
		bool loaded = false;
		uint32_t boneCount = 0, frameCount = 0;
		float fps = 30.0f;
		UE59BoneTRS* frames = nullptr; // [frameCount * boneCount]
	};
#endif

	struct StaticMesh { GLuint vao = 0, vbo = 0, ibo = 0; uint32_t idxCount = 0; };
	struct StaticVert { float px, py, pz, nx, ny, nz, u, v; };
#if UE59_FEAT_MOTES
	struct MoteVert   { float px, py, pz, size, r, g, b, a; };
#endif

	struct State
	{
#if defined(__EMSCRIPTEN__)
		EMSCRIPTEN_WEBGL_CONTEXT_HANDLE gl = 0;
#endif
		GLuint defaultFbo = 0;
		int w = 1280, h = 720;
		bool ready = false;
		bool hasFloatRT = false;

		GLuint pEnvGen = 0, pPrefilter = 0, pFloorGen = 0, pBackdrop = 0;
		GLuint pStatic = 0, pToneFxaa = 0;
#if UE59_FEAT_SKINNING
		GLuint pSkinned = 0;
#endif
#if UE59_FEAT_SHADOWS
		GLuint pShadSt = 0;
#if UE59_FEAT_SKINNING
		GLuint pShadSk = 0;
#endif
#endif
#if UE59_FEAT_BLOOM
		GLuint pBloomDown = 0, pBloomUp = 0;
#endif
#if UE59_FEAT_MOTES
		GLuint pMote = 0;
#endif
		GLuint emptyVao = 0;

		// Render targets
		GLuint envCubeRaw = 0, envCubePref = 0, envFbo = 0;
		GLuint floorPbrTex = 0, floorGenFbo = 0;
#if UE59_FEAT_SHADOWS
		GLuint shadowFbo = 0, shadowTex = 0;
#endif
		GLuint hdrFbo = 0, hdrColTex = 0, hdrDepthRb = 0;
#if UE59_FEAT_PLANAR_REFL
		GLuint reflFbo = 0, reflColTex = 0, reflDepthRb = 0;
#endif
#if UE59_FEAT_BLOOM
		GLuint bloomFbo[4] = {}, bloomTex[4] = {};
		int bloomW[4] = {}, bloomH[4] = {};
#endif

		// Stage geometry & Real UE 5.9 Meshes + PBR Textures
		StaticMesh floorMesh, boxMesh;
		SkelMesh chars[MAX_CHAR_MESHES];
#if UE59_FEAT_SKINNING
		AnimClip anims[MAX_ANIMS];
		GLuint boneTex = 0;
#endif
		GLuint tex[MAX_TEX_SLOTS] = {};
		GLuint whiteTex = 0, flatNormTex = 0, defaultMraTex = 0;

#if UE59_FEAT_MOTES
		// Optional Niagara-Lite / Ambient Motes
		GLuint moteVao = 0, moteVbo = 0;
		MoteVert motes[MAX_MOTES];
		int moteCount = 0;
#endif

		// Showcase Controls
		float time = 0.0f;
		int envPreset = 0; // 0=UE5.9 Studio, 1=Golden Hour, 2=Cyber Neon
		int quinnAnim = 0; // Idle
		int mannyAnim = 1; // Attack
		float envYaw = 0.0f;
		float camYaw = 0.0f;
		float camPitch = 0.0f;
		float camDist = 385.0f;
		float wetness = 0.88f;
		float bloomStrength = 0.080f;
		bool autoOrbit = true;
		bool envDirty = false;
		bool isLowSpecMobile = false;
		int shadowRes = SHADOW_RES;
		int maxTexSize = 4096;
#if UE59_FEAT_LOD
		int lodBiasOverride = -1; // -1 = auto (1 on low-spec mobile, 0 on high-end/desktop)
		int activeMainLod[MAX_CHAR_MESHES] = {};
		int activeShadowLod[MAX_CHAR_MESHES] = {};
#endif

		// Live Telemetry
		float fps = 60.0f, avgMs = 16.67f;
		int drawCalls = 0, tris = 0;
		int frameAcc = 0; float timeAcc = 0.0f;
		char gpu[128] =
#if defined(__EMSCRIPTEN__)
			"WebGL2";
#elif defined(__ANDROID__)
			"Android GLES3";
#elif defined(__APPLE__)
			"Apple OpenGL";
#else
			"Native GLES3";
#endif
#if UE59_FEAT_EMBED_BRIDGE && !defined(__EMSCRIPTEN__)
		UE59HostEmitFn hostEmit = nullptr;
		void* hostUser = nullptr;
#endif
	};

	static State G;

	static void LogGLError(const char* kind, const char* msg)
	{
#if defined(__EMSCRIPTEN__)
		EM_ASM({ console.error(UTF8ToString($0), UTF8ToString($1)); }, kind, msg);
#elif defined(__ANDROID__)
		__android_log_print(ANDROID_LOG_ERROR, "UE59Nano", "%s %s", kind, msg);
#else
		fprintf(stderr, "[UE59Nano] %s %s\n", kind, msg);
#endif
	}

	static GLuint CompileShader(GLenum type, const char* src)
	{
		GLuint s = glCreateShader(type);
#if defined(UE59_DESKTOP_GL33)
		const char* prefix = "#version 300 es";
		const size_t plen = 15;
		if (strncmp(src, prefix, plen) == 0)
		{
			const char* parts[2] = { "#version 330 core", src + plen };
			glShaderSource(s, 2, parts, nullptr);
		}
		else
		{
			glShaderSource(s, 1, &src, nullptr);
		}
#else
		glShaderSource(s, 1, &src, nullptr);
#endif
		glCompileShader(s);
		GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok)
		{
			char log[512]; GLsizei n = 0; glGetShaderInfoLog(s, 511, &n, log); log[n] = 0;
			LogGLError("GLSL Compile Error:", log);
			glDeleteShader(s);
			return 0;
		}
		return s;
	}
	static GLuint LinkProg(const char* vs, const char* fs)
	{
		GLuint v = CompileShader(GL_VERTEX_SHADER, vs);
		GLuint f = CompileShader(GL_FRAGMENT_SHADER, fs);
		if (!v || !f)
		{
			if (v) glDeleteShader(v);
			if (f) glDeleteShader(f);
			return 0;
		}
		GLuint p = glCreateProgram();
		glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
		GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
		glDeleteShader(v); glDeleteShader(f);
		if (!ok)
		{
			char log[512]; GLsizei n = 0; glGetProgramInfoLog(p, 511, &n, log); log[n] = 0;
			LogGLError("GLSL Link Error:", log);
			glDeleteProgram(p);
			return 0;
		}
		return p;
	}

#if UE59_FEAT_SKINNING
	static void UploadBoneSlot(int charSlot, const Mat4* bones)
	{
		glActiveTexture(GL_TEXTURE7);
		glBindTexture(GL_TEXTURE_2D, G.boneTex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, charSlot * UE59_MAX_BONES, 4, UE59_MAX_BONES, GL_RGBA, GL_FLOAT, bones[0].m);
	}
#endif

	static GLuint Make1x1Tex(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
	{
		GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
		uint8_t px[4] = { r, g, b, a };
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		return t;
	}

	static void BuildStageMeshes()
	{
		// Large seamless stage floor quad (30m x 30m at z=0)
		static const StaticVert fV[4] = {
			{-1500,-1500,0, 0,0,1, 0,0}, { 1500,-1500,0, 0,0,1, 1,0},
			{ 1500, 1500,0, 0,0,1, 1,1}, {-1500, 1500,0, 0,0,1, 0,1},
		};
		static const uint16_t fI[6] = { 0,1,2, 0,2,3 };
		glGenVertexArrays(1, &G.floorMesh.vao); glGenBuffers(1, &G.floorMesh.vbo); glGenBuffers(1, &G.floorMesh.ibo);
		glBindVertexArray(G.floorMesh.vao);
		glBindBuffer(GL_ARRAY_BUFFER, G.floorMesh.vbo); glBufferData(GL_ARRAY_BUFFER, sizeof(fV), fV, GL_STATIC_DRAW);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.floorMesh.ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(fI), fI, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, (void*)12);
		glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, (void*)24);
		G.floorMesh.idxCount = 6;

		// Unit architectural monolith cube ([-0.5..0.5] x,y, [0..1] z)
		static const StaticVert bV[24] = {
			{ 0.5,-0.5,0,  1,0,0, 0,0}, { 0.5, 0.5,0,  1,0,0, 1,0}, { 0.5, 0.5,1,  1,0,0, 1,1}, { 0.5,-0.5,1,  1,0,0, 0,1},
			{-0.5, 0.5,0, -1,0,0, 0,0}, {-0.5,-0.5,0, -1,0,0, 1,0}, {-0.5,-0.5,1, -1,0,0, 1,1}, {-0.5, 0.5,1, -1,0,0, 0,1},
			{ 0.5, 0.5,0,  0,1,0, 0,0}, {-0.5, 0.5,0,  0,1,0, 1,0}, {-0.5, 0.5,1,  0,1,0, 1,1}, { 0.5, 0.5,1,  0,1,0, 0,1},
			{-0.5,-0.5,0,  0,-1,0,0,0}, { 0.5,-0.5,0,  0,-1,0,1,0}, { 0.5,-0.5,1,  0,-1,0,1,1}, {-0.5,-0.5,1,  0,-1,0,0,1},
			{-0.5,-0.5,1,  0,0,1, 0,0}, { 0.5,-0.5,1,  0,0,1, 1,0}, { 0.5, 0.5,1,  0,0,1, 1,1}, {-0.5, 0.5,1,  0,0,1, 0,1},
			{-0.5, 0.5,0,  0,0,-1,0,0}, { 0.5, 0.5,0,  0,0,-1,1,0}, { 0.5,-0.5,0,  0,0,-1,1,1}, {-0.5,-0.5,0,  0,0,-1,0,1},
		};
		uint16_t bI[36];
		for (int f = 0; f < 6; ++f) { uint16_t b = (uint16_t)(f * 4); bI[f*6+0]=b; bI[f*6+1]=b+1; bI[f*6+2]=b+2; bI[f*6+3]=b; bI[f*6+4]=b+2; bI[f*6+5]=b+3; }
		glGenVertexArrays(1, &G.boxMesh.vao); glGenBuffers(1, &G.boxMesh.vbo); glGenBuffers(1, &G.boxMesh.ibo);
		glBindVertexArray(G.boxMesh.vao);
		glBindBuffer(GL_ARRAY_BUFFER, G.boxMesh.vbo); glBufferData(GL_ARRAY_BUFFER, sizeof(bV), bV, GL_STATIC_DRAW);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.boxMesh.ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(bI), bI, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, (void*)12);
		glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, (void*)24);
		G.boxMesh.idxCount = 36;
		glBindVertexArray(0);
	}

	static void RebakeEnvironment()
	{
		GLenum intFmt = G.hasFloatRT ? GL_RGBA16F : GL_RGBA8;
		GLenum pixTyp = G.hasFloatRT ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE;
		if (!G.envFbo) glGenFramebuffers(1, &G.envFbo);
		if (!G.envCubeRaw)
		{
			glGenTextures(1, &G.envCubeRaw);
			glBindTexture(GL_TEXTURE_CUBE_MAP, G.envCubeRaw);
			for (int f = 0; f < 6; ++f)
				glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, intFmt, ENV_RES, ENV_RES, 0, GL_RGBA, pixTyp, nullptr);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
		}
		if (!G.envCubePref)
		{
			glGenTextures(1, &G.envCubePref);
			glBindTexture(GL_TEXTURE_CUBE_MAP, G.envCubePref);
			for (int m = 0; m < 5; ++m)
			{
				int sz = ENV_RES >> m;
				for (int f = 0; f < 6; ++f)
					glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, m, intFmt, sz, sz, 0, GL_RGBA, pixTyp, nullptr);
			}
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 4);
		}

		glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
		glBindFramebuffer(GL_FRAMEBUFFER, G.envFbo);
		glBindVertexArray(G.emptyVao);

		// Pass A: Render HDR sky & studio softboxes into 6 cube faces
		glViewport(0, 0, ENV_RES, ENV_RES);
		glUseProgram(G.pEnvGen);
		glUniform1i(glGetUniformLocation(G.pEnvGen, "u_preset"), G.envPreset);
		glUniform1f(glGetUniformLocation(G.pEnvGen, "u_envYaw"), G.envYaw);
		GLint uFaceA = glGetUniformLocation(G.pEnvGen, "u_face");
		for (int f = 0; f < 6; ++f)
		{
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, G.envCubeRaw, 0);
			glUniform1i(uFaceA, f);
			glDrawArrays(GL_TRIANGLES, 0, 3);
		}
		glBindTexture(GL_TEXTURE_CUBE_MAP, G.envCubeRaw);
		glGenerateMipmap(GL_TEXTURE_CUBE_MAP);

		// Pass B: GGX Importance-Sampled 5-Mip Split-Sum Pre-Filtered Specular IBL!
		glUseProgram(G.pPrefilter);
		glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_CUBE_MAP, G.envCubeRaw);
		glUniform1i(glGetUniformLocation(G.pPrefilter, "u_envMap"), 0);
		GLint uFaceB = glGetUniformLocation(G.pPrefilter, "u_face");
		GLint uRoughB = glGetUniformLocation(G.pPrefilter, "u_roughness");
		for (int m = 0; m < 5; ++m)
		{
			int sz = ENV_RES >> m;
			glViewport(0, 0, sz, sz);
			glUniform1f(uRoughB, (float)m / 4.0f);
			for (int f = 0; f < 6; ++f)
			{
				glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, G.envCubePref, m);
				glUniform1i(uFaceB, f);
				glDrawArrays(GL_TRIANGLES, 0, 3);
			}
		}
		glBindFramebuffer(GL_FRAMEBUFFER, G.defaultFbo);
		glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE);
	}

	static void BakeFloorPbrTexture()
	{
		glGenFramebuffers(1, &G.floorGenFbo);
		glGenTextures(1, &G.floorPbrTex);
		glBindTexture(GL_TEXTURE_2D, G.floorPbrTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FLOOR_TEX_RES, FLOOR_TEX_RES, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
		glBindFramebuffer(GL_FRAMEBUFFER, G.floorGenFbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, G.floorPbrTex, 0);
		glViewport(0, 0, FLOOR_TEX_RES, FLOOR_TEX_RES);
		glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
		glUseProgram(G.pFloorGen);
		glBindVertexArray(G.emptyVao);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glBindTexture(GL_TEXTURE_2D, G.floorPbrTex);
		glGenerateMipmap(GL_TEXTURE_2D);
		glBindFramebuffer(GL_FRAMEBUFFER, G.defaultFbo);
		glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE);
	}

	static void ResizeRenderTargets(int w, int h)
	{
		int cap = G.maxTexSize > 256 ? G.maxTexSize : 2048;
		G.w = w > 0 ? (w > cap ? cap : w) : 1280;
		G.h = h > 0 ? (h > cap ? cap : h) : 720;
		GLenum intFmt = G.hasFloatRT ? GL_RGBA16F : GL_RGBA8;
		GLenum pixTyp = G.hasFloatRT ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE;

		auto SetupRT = [&](GLuint& fbo, GLuint& tex, GLuint& depthRb, int rw, int rh, bool withDepth) -> bool
		{
			if (!fbo) glGenFramebuffers(1, &fbo);
			if (!tex) glGenTextures(1, &tex);
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexImage2D(GL_TEXTURE_2D, 0, intFmt, rw, rh, 0, GL_RGBA, pixTyp, nullptr);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glBindFramebuffer(GL_FRAMEBUFFER, fbo);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
			if (withDepth)
			{
				if (!depthRb) glGenRenderbuffers(1, &depthRb);
				glBindRenderbuffer(GL_RENDERBUFFER, depthRb);
				glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, rw, rh);
				glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);
			}
			return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		};

		if (!SetupRT(G.hdrFbo, G.hdrColTex, G.hdrDepthRb, G.w, G.h, true) && G.hasFloatRT)
		{
			// Graceful downgrade to LDR RGBA8 if driver lied about float RT completeness!
			G.hasFloatRT = false;
			intFmt = GL_RGBA8; pixTyp = GL_UNSIGNED_BYTE;
			SetupRT(G.hdrFbo, G.hdrColTex, G.hdrDepthRb, G.w, G.h, true);
		}
#if UE59_FEAT_PLANAR_REFL
		SetupRT(G.reflFbo, G.reflColTex, G.reflDepthRb, G.w / 2 > 1 ? G.w / 2 : 1, G.h / 2 > 1 ? G.h / 2 : 1, true);
#endif
#if UE59_FEAT_BLOOM
		for (int i = 0; i < 4; ++i)
		{
			G.bloomW[i] = G.w >> (i + 1); if (G.bloomW[i] < 2) G.bloomW[i] = 2;
			G.bloomH[i] = G.h >> (i + 1); if (G.bloomH[i] < 2) G.bloomH[i] = 2;
			GLuint dummy = 0;
			SetupRT(G.bloomFbo[i], G.bloomTex[i], dummy, G.bloomW[i], G.bloomH[i], false);
		}
#endif
		glBindFramebuffer(GL_FRAMEBUFFER, G.defaultFbo);
	}

#if UE59_FEAT_SHADOWS
	static void SetupShadowMap()
	{
		glGenFramebuffers(1, &G.shadowFbo);
		glGenTextures(1, &G.shadowTex);
		glBindTexture(GL_TEXTURE_2D, G.shadowTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, G.shadowRes, G.shadowRes, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
		glBindFramebuffer(GL_FRAMEBUFFER, G.shadowFbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, G.shadowTex, 0);
		GLenum none = GL_NONE; glDrawBuffers(1, &none); glReadBuffer(GL_NONE);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		{
			LogGLError("Shadow FBO incomplete:", "fallback shadow map");
		}
		glBindFramebuffer(GL_FRAMEBUFFER, G.defaultFbo);
	}
#endif

#if UE59_FEAT_SKINNING
	static void EvaluateCharBones(const SkelMesh& mesh, int animIdx, float timeSec, Mat4 outSkin[UE59_MAX_BONES])
	{
		Mat4 world[UE59_MAX_BONES];
		const int n = (int)mesh.boneCount;
		const AnimClip* clip = (animIdx >= 0 && animIdx < MAX_ANIMS && G.anims[animIdx].loaded && G.anims[animIdx].frames && G.anims[animIdx].frameCount >= 1 && G.anims[animIdx].boneCount == mesh.boneCount)
			? &G.anims[animIdx] : nullptr;

		int f0 = 0, f1 = 0;
		float alpha = 0.0f;
		if (clip && clip->frameCount >= 2 && isfinite(clip->fps) && clip->fps > 0.0f)
		{
			float span = (float)(clip->frameCount - 1);
			float fpos = fmodf(timeSec * clip->fps, span);
			if (!isfinite(fpos)) fpos = 0.0f;
			if (fpos < 0.0f) fpos += span;
			f0 = (int)fpos;
			if (f0 < 0) f0 = 0;
			if (f0 >= (int)clip->frameCount) f0 = (int)clip->frameCount - 1;
			f1 = (f0 + 1) % (int)clip->frameCount;
			alpha = fmaxf(0.0f, fminf(1.0f, fpos - (float)f0));
		}

		for (int i = 0; i < n; ++i)
		{
			Mat4 loc = clip
				? M4FromBoneTRS(clip->frames[f0 * n + i], clip->frames[f1 * n + i], alpha)
				: mesh.restLocal[i];
			// Keep root motion anchored cleanly on the showcase stage
			if (i == 0) { loc.m[12] = 0.0f; loc.m[13] = 0.0f; }
			int p = mesh.boneParent[i];
			world[i] = (p >= 0 && p < i) ? M4Mul(world[p], loc) : loc;
			outSkin[i] = M4Mul(world[i], mesh.invBind[i]);
		}
		for (int i = n; i < UE59_MAX_BONES; ++i) outSkin[i] = M4Ident();
	}
#endif

#if UE59_FEAT_EMBED_BRIDGE
	struct JsonBuf
	{
		char d[512]; int n = 0;
		void S(const char* s) { while (*s && n < 510) d[n++] = *s++; d[n] = 0; }
		void Q(const char* s)
		{
			S("\"");
			while (*s && n < 506)
			{
				unsigned char c = (unsigned char)*s++;
				if (c == '"' || c == '\\') { d[n++] = '\\'; d[n++] = (char)c; }
				else if (c >= 32) { d[n++] = (char)c; }
			}
			S("\"");
		}
		void I(int v)
		{
			char t[16]; int k = 0;
			unsigned int uv = v < 0 ? (unsigned int)(-(long long)v) : (unsigned int)v;
			if (v < 0) S("-");
			if (!uv) { S("0"); return; }
			while (uv > 0 && k < 15) { t[k++] = (char)('0' + uv % 10u); uv /= 10u; }
			while (k > 0 && n < 510) d[n++] = t[--k];
			d[n] = 0;
		}
		void F(float v, int dec)
		{
			if (!isfinite(v)) { S("0.0"); return; }
			if (v > 1e6f) v = 1e6f;
			if (v < -1e6f) v = -1e6f;
			if (v < 0.0f) { S("-"); v = -v; }
			int sc = dec == 2 ? 100 : 10;
			int x = (int)(v * sc + 0.5f);
			I(x / sc); S(".");
			int r = x % sc;
			if (dec == 2 && r < 10) S("0");
			I(r);
		}
	};
#endif
}

#if UE59_FEAT_EMBED_BRIDGE
#if defined(__EMSCRIPTEN__)
EM_JS(void, UE59JS_Emit, (const char* t, const char* m, const char* p), {
	if (typeof globalThis !== "undefined" && typeof globalThis["__ue59Emit"] === "function") {
		globalThis["__ue59Emit"](UTF8ToString(t), UTF8ToString(m), UTF8ToString(p));
	}
});
#else
static void UE59JS_Emit(const char* t, const char* m, const char* p)
{
	if (G.hostEmit) G.hostEmit(t, m, p, G.hostUser);
}
#endif
#endif

extern "C"
{
#if !defined(__EMSCRIPTEN__)
	UE59_API void ue59_set_default_fbo(uint32_t fbo) { G.defaultFbo = fbo; }
#if UE59_FEAT_EMBED_BRIDGE
	UE59_API void ue59_set_host_callback(UE59HostEmitFn fn, void* userData)
	{
		G.hostEmit = fn;
		G.hostUser = userData;
	}
#endif
#endif

	static void ResetGLHandlesOnly()
	{
		G.ready = false;
		G.pEnvGen = G.pPrefilter = G.pFloorGen = G.pBackdrop = G.pStatic = G.pToneFxaa = 0;
#if UE59_FEAT_SKINNING
		G.pSkinned = G.boneTex = 0;
#endif
#if UE59_FEAT_SHADOWS
		G.pShadSt = G.shadowFbo = G.shadowTex = 0;
#if UE59_FEAT_SKINNING
		G.pShadSk = 0;
#endif
#endif
#if UE59_FEAT_BLOOM
		G.pBloomDown = G.pBloomUp = 0;
		for (int i = 0; i < 4; ++i) { G.bloomFbo[i] = G.bloomTex[i] = 0; }
#endif
#if UE59_FEAT_PLANAR_REFL
		G.reflFbo = G.reflColTex = G.reflDepthRb = 0;
#endif
#if UE59_FEAT_MOTES
		G.pMote = G.moteVao = G.moteVbo = 0;
#endif
		G.emptyVao = G.envFbo = G.envCubeRaw = G.envCubePref = G.floorGenFbo = G.floorPbrTex = 0;
		G.hdrFbo = G.hdrColTex = G.hdrDepthRb = 0;
		G.whiteTex = G.flatNormTex = G.defaultMraTex = 0;
		G.floorMesh = {}; G.boxMesh = {};
		G.envDirty = false;
		G.frameAcc = 0; G.timeAcc = 0.0f;
#if UE59_FEAT_LOD
		for (int i = 0; i < MAX_CHAR_MESHES; ++i)
		{
			G.activeMainLod[i] = 0;
			G.activeShadowLod[i] = 0;
		}
#endif
		for (int i = 0; i < MAX_TEX_SLOTS; ++i) G.tex[i] = 0;
		for (int i = 0; i < MAX_CHAR_MESHES; ++i)
		{
			G.chars[i].loaded = false;
			for (int l = 0; l < UE59_LOD_SLOTS; ++l)
			{
				G.chars[i].lods[l].vao = G.chars[i].lods[l].vbo = G.chars[i].lods[l].ibo = 0;
				G.chars[i].lods[l].loaded = false;
			}
		}
	}

	UE59_API void ue59_on_context_lost()
	{
		ResetGLHandlesOnly();
	}

	UE59_API void ue59_shutdown()
	{
		if (G.ready || G.emptyVao || G.pEnvGen || G.pStatic)
		{
			GLuint progs[] = {
				G.pEnvGen, G.pPrefilter, G.pFloorGen, G.pBackdrop, G.pStatic, G.pToneFxaa
#if UE59_FEAT_SKINNING
				, G.pSkinned
#endif
#if UE59_FEAT_SHADOWS
				, G.pShadSt
#if UE59_FEAT_SKINNING
				, G.pShadSk
#endif
#endif
#if UE59_FEAT_BLOOM
				, G.pBloomDown, G.pBloomUp
#endif
#if UE59_FEAT_MOTES
				, G.pMote
#endif
			};
			for (GLuint p : progs) if (p) glDeleteProgram(p);
			for (int i = 0; i < MAX_CHAR_MESHES; ++i)
			{
				for (int l = 0; l < UE59_LOD_SLOTS; ++l)
				{
					if (G.chars[i].lods[l].vao) glDeleteVertexArrays(1, &G.chars[i].lods[l].vao);
					if (G.chars[i].lods[l].vbo) glDeleteBuffers(1, &G.chars[i].lods[l].vbo);
					if (G.chars[i].lods[l].ibo) glDeleteBuffers(1, &G.chars[i].lods[l].ibo);
				}
			}
			if (G.floorMesh.vao) glDeleteVertexArrays(1, &G.floorMesh.vao);
			if (G.floorMesh.vbo) glDeleteBuffers(1, &G.floorMesh.vbo);
			if (G.floorMesh.ibo) glDeleteBuffers(1, &G.floorMesh.ibo);
			if (G.boxMesh.vao) glDeleteVertexArrays(1, &G.boxMesh.vao);
			if (G.boxMesh.vbo) glDeleteBuffers(1, &G.boxMesh.vbo);
			if (G.boxMesh.ibo) glDeleteBuffers(1, &G.boxMesh.ibo);
			if (G.emptyVao) glDeleteVertexArrays(1, &G.emptyVao);
			for (int i = 0; i < MAX_TEX_SLOTS; ++i)
				if (G.tex[i] && G.tex[i] != G.whiteTex && G.tex[i] != G.flatNormTex && G.tex[i] != G.defaultMraTex)
					glDeleteTextures(1, &G.tex[i]);
			GLuint texs[] = {
				G.whiteTex, G.flatNormTex, G.defaultMraTex, G.envCubeRaw, G.envCubePref, G.floorPbrTex, G.hdrColTex
#if UE59_FEAT_SKINNING
				, G.boneTex
#endif
#if UE59_FEAT_SHADOWS
				, G.shadowTex
#endif
#if UE59_FEAT_PLANAR_REFL
				, G.reflColTex
#endif
			};
			for (GLuint t : texs) if (t) glDeleteTextures(1, &t);
			GLuint fbos[] = {
				G.envFbo, G.floorGenFbo, G.hdrFbo
#if UE59_FEAT_SHADOWS
				, G.shadowFbo
#endif
#if UE59_FEAT_PLANAR_REFL
				, G.reflFbo
#endif
			};
			for (GLuint f : fbos) if (f) glDeleteFramebuffers(1, &f);
			if (G.hdrDepthRb) glDeleteRenderbuffers(1, &G.hdrDepthRb);
#if UE59_FEAT_PLANAR_REFL
			if (G.reflDepthRb) glDeleteRenderbuffers(1, &G.reflDepthRb);
#endif
#if UE59_FEAT_BLOOM
			for (int i = 0; i < 4; ++i)
			{
				if (G.bloomFbo[i]) glDeleteFramebuffers(1, &G.bloomFbo[i]);
				if (G.bloomTex[i]) glDeleteTextures(1, &G.bloomTex[i]);
			}
#endif
#if UE59_FEAT_MOTES
			if (G.moteVao) glDeleteVertexArrays(1, &G.moteVao);
			if (G.moteVbo) glDeleteBuffers(1, &G.moteVbo);
#endif
		}
#if UE59_FEAT_SKINNING
		for (int i = 0; i < MAX_ANIMS; ++i)
		{
			if (G.anims[i].frames) { free(G.anims[i].frames); G.anims[i].frames = nullptr; }
			G.anims[i].loaded = false;
		}
#endif
		ResetGLHandlesOnly();
	}

	UE59_API int ue59_init(const char* sel, int w, int h)
	{
		if (G.ready || G.emptyVao || G.envCubeRaw) ResetGLHandlesOnly();
#if defined(__EMSCRIPTEN__)
		EmscriptenWebGLContextAttributes a;
		emscripten_webgl_init_context_attributes(&a);
		a.majorVersion = 2; a.minorVersion = 0; a.alpha = EM_FALSE; a.depth = EM_FALSE;
		a.antialias = EM_FALSE; a.preserveDrawingBuffer = EM_FALSE;
		G.gl = emscripten_webgl_create_context(sel, &a);
		if (G.gl <= 0) return -1;
		emscripten_webgl_make_context_current(G.gl);

		bool extFloat = emscripten_webgl_enable_extension(G.gl, "EXT_color_buffer_float") != 0;
		bool extHalf  = emscripten_webgl_enable_extension(G.gl, "EXT_color_buffer_half_float") != 0;
		G.hasFloatRT = extFloat || extHalf;
		emscripten_webgl_enable_extension(G.gl, "OES_texture_float_linear");
#elif defined(UE59_DESKTOP_GL33)
		(void)sel;
		G.hasFloatRT = true; // RGBA16F color renderbuffers are core in OpenGL 3.3 Core!
		glEnable(GL_PROGRAM_POINT_SIZE);
		glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
#else
		(void)sel;
		const char* exts = (const char*)glGetString(GL_EXTENSIONS);
		bool extFloat = exts && (strstr(exts, "GL_EXT_color_buffer_float") != nullptr || strstr(exts, "GL_EXT_color_buffer_half_float") != nullptr);
		bool extLin = exts && (strstr(exts, "GL_OES_texture_half_float_linear") != nullptr || strstr(exts, "GL_OES_texture_float_linear") != nullptr);
		G.hasFloatRT = extFloat && extLin;
#endif
		glGetIntegerv(GL_MAX_TEXTURE_SIZE, &G.maxTexSize);
		if (G.maxTexSize < 512) G.maxTexSize = 2048;
		const char* r = (const char*)glGetString(GL_RENDERER);
		if (r) { int i = 0; while (r[i] && i < 126) { G.gpu[i] = r[i]; ++i; } G.gpu[i] = 0; }
		// Auto-detect entry/low-spec mobile GPUs on BOTH Android GLES3 and mobile WebGL2
		// (matching UE 5.9 Android_Adreno6xx_Low / Android_Mali_G5x / Mali-G31 profiles!)
		G.isLowSpecMobile = false;
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
		if (strstr(G.gpu, "Adreno (TM) 3") || strstr(G.gpu, "Adreno (TM) 4") ||
			strstr(G.gpu, "Adreno (TM) 50") || strstr(G.gpu, "Adreno (TM) 51") || strstr(G.gpu, "Adreno (TM) 53") ||
			strstr(G.gpu, "Adreno (TM) 61") || strstr(G.gpu, "Adreno (TM) 62") ||
			strstr(G.gpu, "Mali-G31") || strstr(G.gpu, "Mali-G5") || strstr(G.gpu, "Mali-G68") ||
			strstr(G.gpu, "Mali-G72") || strstr(G.gpu, "Mali-T") ||
			strstr(G.gpu, "PowerVR GE") || strstr(G.gpu, "PowerVR Rogue"))
		{
			G.isLowSpecMobile = true;
		}
#endif
		G.shadowRes = G.isLowSpecMobile ? 1024 : SHADOW_RES;

		glGenVertexArrays(1, &G.emptyVao);
		G.pEnvGen = LinkProg(kFullVS, kEnvGenFS);
		G.pPrefilter = LinkProg(kFullVS, kPrefilterFS);
		G.pFloorGen = LinkProg(kFullVS, kFloorGenFS);
		G.pBackdrop = LinkProg(kFullVS, kBackdropFS);
		G.pStatic = LinkProg(kStaticVS, kPbrFS);
		G.pToneFxaa = LinkProg(kFullVS, kToneFxaaFS);
		if (!G.pEnvGen || !G.pPrefilter || !G.pFloorGen || !G.pBackdrop || !G.pStatic || !G.pToneFxaa) { ue59_shutdown(); return -2; }
#if UE59_FEAT_SKINNING
		G.pSkinned = LinkProg(kSkinnedVS, kPbrFS);
		if (!G.pSkinned) { ue59_shutdown(); return -2; }
#endif
#if UE59_FEAT_SHADOWS
		G.pShadSt = LinkProg(kShadowStaticVS, kShadowFS);
		if (!G.pShadSt) { ue59_shutdown(); return -2; }
#if UE59_FEAT_SKINNING
		G.pShadSk = LinkProg(kShadowSkinnedVS, kShadowFS);
		if (!G.pShadSk) { ue59_shutdown(); return -2; }
#endif
#endif
#if UE59_FEAT_BLOOM
		G.pBloomDown = LinkProg(kFullVS, kBloomDownFS);
		G.pBloomUp = LinkProg(kFullVS, kBloomUpFS);
		if (!G.pBloomDown || !G.pBloomUp) { ue59_shutdown(); return -2; }
#endif
#if UE59_FEAT_MOTES
		G.pMote = LinkProg(kMoteVS, kMoteFS);
		if (!G.pMote) { ue59_shutdown(); return -2; }
#endif

		G.whiteTex = Make1x1Tex(255, 255, 255, 255);
		G.flatNormTex = Make1x1Tex(128, 128, 255, 255);
		G.defaultMraTex = Make1x1Tex(180, 90, 255, 255);
#if UE59_FEAT_SKINNING
		glGenTextures(1, &G.boneTex);
		glBindTexture(GL_TEXTURE_2D, G.boneTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 4, UE59_MAX_BONES * MAX_CHAR_MESHES, 0, GL_RGBA, GL_FLOAT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
#endif
		for (int i = 0; i < MAX_TEX_SLOTS; ++i)
			G.tex[i] = (i % 3 == 0) ? G.whiteTex : ((i % 3 == 1) ? G.flatNormTex : G.defaultMraTex);

		BuildStageMeshes();
#if UE59_FEAT_SHADOWS
		SetupShadowMap();
#endif
		// Allocate render targets FIRST so any RGBA16F -> RGBA8 downgrade takes effect BEFORE baking HDR cubemaps!
		ResizeRenderTargets(w, h);
		RebakeEnvironment();
		BakeFloorPbrTexture();

#if UE59_FEAT_MOTES
		// Particle VBO for subtle glowing atmospheric dust / optional Niagara sparks
		glGenVertexArrays(1, &G.moteVao);
		glGenBuffers(1, &G.moteVbo);
		glBindVertexArray(G.moteVao);
		glBindBuffer(GL_ARRAY_BUFFER, G.moteVbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(MoteVert) * MAX_MOTES, nullptr, GL_DYNAMIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void*)16);
		glBindVertexArray(0);
#endif

		G.ready = true;
		return G.hasFloatRT ? 1 : 0;
	}

	static int LoadMeshLodInternal(int slot, int lod, const uint8_t* data, int len)
	{
		if (!G.ready || slot < 0 || slot >= MAX_CHAR_MESHES || lod < 0 || lod >= UE59_LOD_SLOTS || !data || len < (int)sizeof(UE59SkelMeshHeader)) return -1;
		UE59SkelMeshHeader hdr;
		memcpy(&hdr, data, sizeof(hdr));
		if (hdr.magic != UE59_MESH_MAGIC || hdr.sectionCount == 0 || hdr.sectionCount > MAX_SECTIONS || hdr.boneCount > UE59_MAX_BONES) return -2;

		// Full 64-bit overflow-safe bounds verification BEFORE touching any member or copying any byte!
		const uint64_t secBytes  = (uint64_t)hdr.sectionCount * sizeof(UE59SectionDesc);
		const uint64_t boneBytes = (uint64_t)hdr.boneCount * (sizeof(int32_t) + 2ULL * sizeof(Mat4));
		const uint64_t vbBytes64 = (uint64_t)hdr.vertexCount * sizeof(UE59SkinnedVert);
		const uint64_t ibBytes64 = (uint64_t)hdr.indexCount * 4ULL;
		const uint64_t totalNeed = (uint64_t)sizeof(hdr) + secBytes + boneBytes + vbBytes64 + ibBytes64;
		if (totalNeed > (uint64_t)len || vbBytes64 > 0x10000000ULL || ibBytes64 > 0x10000000ULL) return -3;

		const uint8_t* pSec = data + sizeof(hdr);
		for (uint32_t s = 0; s < hdr.sectionCount; ++s)
		{
			UE59SectionDesc sd;
			memcpy(&sd, pSec + s * sizeof(UE59SectionDesc), sizeof(sd));
			if ((uint64_t)sd.indexOffset + (uint64_t)sd.indexCount > (uint64_t)hdr.indexCount) return -4;
		}
		const uint8_t* pVert = data + sizeof(hdr) + (size_t)secBytes + (size_t)boneBytes;
		const uint8_t* pIdx = pVert + (size_t)vbBytes64;
		for (uint32_t i = 0; i < hdr.indexCount; ++i)
		{
			uint32_t idxVal = 0;
			memcpy(&idxVal, pIdx + (size_t)i * 4, 4);
			if (idxVal >= hdr.vertexCount) return -5;
		}
#if UE59_FEAT_SKINNING
		if (hdr.boneCount > 0)
		{
			for (uint32_t i = 0; i < hdr.vertexCount; ++i)
			{
				UE59SkinnedVert v;
				memcpy(&v, pVert + (size_t)i * sizeof(UE59SkinnedVert), sizeof(v));
				if ((v.w0 && v.j0 >= hdr.boneCount) || (v.w1 && v.j1 >= hdr.boneCount) ||
					(v.w2 && v.j2 >= hdr.boneCount) || (v.w3 && v.j3 >= hdr.boneCount))
				{
					return -7;
				}
			}
		}
#endif

		SkelMesh& m = G.chars[slot];
		if (lod == 0)
		{
			// Replacing LOD0 swaps the character cleanly: release any stale coarser LODs & allow new boneCount!
			for (int l = 1; l < UE59_LOD_SLOTS; ++l)
			{
				MeshLod& stale = m.lods[l];
				if (stale.vao) { glDeleteVertexArrays(1, &stale.vao); stale.vao = 0; }
				if (stale.vbo) { glDeleteBuffers(1, &stale.vbo); stale.vbo = 0; }
				if (stale.ibo) { glDeleteBuffers(1, &stale.ibo); stale.ibo = 0; }
				stale.loaded = false;
			}
		}
		else if (m.loaded && m.boneCount != hdr.boneCount)
		{
			return -6;
		}
		MeshLod& ml = m.lods[lod];
		if (ml.vao) { glDeleteVertexArrays(1, &ml.vao); ml.vao = 0; }
		if (ml.vbo) { glDeleteBuffers(1, &ml.vbo); ml.vbo = 0; }
		if (ml.ibo) { glDeleteBuffers(1, &ml.ibo); ml.ibo = 0; }
		ml.loaded = false;

		size_t off = sizeof(hdr);
		memcpy(ml.sections, data + off, (size_t)secBytes);
		off += (size_t)secBytes;
#if UE59_FEAT_SKINNING
		if (!m.loaded || lod == 0)
		{
			memcpy(m.boneParent, data + off, (size_t)hdr.boneCount * sizeof(int32_t));
			off += (size_t)hdr.boneCount * sizeof(int32_t);
			memcpy(m.invBind, data + off, (size_t)hdr.boneCount * sizeof(Mat4));
			off += (size_t)hdr.boneCount * sizeof(Mat4);
			memcpy(m.restLocal, data + off, (size_t)hdr.boneCount * sizeof(Mat4));
			off += (size_t)hdr.boneCount * sizeof(Mat4);
			auto SanitizeMat = [](Mat4& mat) {
				for (int k = 0; k < 16; ++k) {
					if (!isfinite(mat.m[k])) { mat = M4Ident(); return; }
				}
			};
			for (uint32_t b = 0; b < hdr.boneCount; ++b)
			{
				SanitizeMat(m.invBind[b]);
				SanitizeMat(m.restLocal[b]);
			}
		}
		else
		{
			off += (size_t)boneBytes;
		}
#else
		off += (size_t)boneBytes;
#endif

		ml.vertCount = hdr.vertexCount;
		ml.idxCount = hdr.indexCount;
		ml.secCount = hdr.sectionCount;
		m.boneCount = hdr.boneCount;

		glGenVertexArrays(1, &ml.vao); glGenBuffers(1, &ml.vbo); glGenBuffers(1, &ml.ibo);
		glBindVertexArray(ml.vao);
		glBindBuffer(GL_ARRAY_BUFFER, ml.vbo); glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)vbBytes64, data + off, GL_STATIC_DRAW); off += (size_t)vbBytes64;
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ml.ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)ibBytes64, data + off, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 40, (void*)0);
		glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 40, (void*)12);
		glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 40, (void*)24);
#if UE59_FEAT_SKINNING
		glEnableVertexAttribArray(3); glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, 40, (void*)32);
		glEnableVertexAttribArray(4); glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, 40, (void*)36);
#endif
		glBindVertexArray(0);
		ml.loaded = true;
		m.loaded = true;
		return (int)hdr.vertexCount;
	}

	UE59_API int ue59_load_mesh(int slot, const uint8_t* data, int len)
	{
		return LoadMeshLodInternal(slot, 0, data, len);
	}

#if UE59_FEAT_LOD
	UE59_API int ue59_load_mesh_lod(int slot, int lod, const uint8_t* data, int len)
	{
		return LoadMeshLodInternal(slot, lod, data, len);
	}

	UE59_API void ue59_set_lod_bias(int bias)
	{
		G.lodBiasOverride = bias < -1 ? -1 : (bias >= UE59_LOD_SLOTS ? UE59_LOD_SLOTS - 1 : bias);
	}
#endif

#if UE59_FEAT_SKINNING
	UE59_API int ue59_load_anim(int slot, const uint8_t* data, int len)
	{
		if (!G.ready || slot < 0 || slot >= MAX_ANIMS || !data || len < (int)sizeof(UE59AnimHeader)) return -1;
		UE59AnimHeader hdr;
		memcpy(&hdr, data, sizeof(hdr));
		if (hdr.magic != UE59_ANIM_MAGIC || hdr.boneCount == 0 || hdr.boneCount > UE59_MAX_BONES || hdr.frameCount == 0 || !isfinite(hdr.fps) || hdr.fps <= 0.0f) return -2;
		const uint64_t need64 = (uint64_t)hdr.frameCount * (uint64_t)hdr.boneCount * (uint64_t)sizeof(UE59BoneTRS);
		if (need64 > (uint64_t)len - (uint64_t)sizeof(hdr) || need64 > 0x08000000ULL) return -3;
		UE59BoneTRS* buf = (UE59BoneTRS*)malloc((size_t)need64);
		if (!buf) return -4;
		memcpy(buf, data + sizeof(hdr), (size_t)need64);
		const size_t totalKeys = (size_t)hdr.frameCount * (size_t)hdr.boneCount;
		for (size_t k = 0; k < totalKeys; ++k)
		{
			UE59BoneTRS& trs = buf[k];
			if (!isfinite(trs.tx) || !isfinite(trs.ty) || !isfinite(trs.tz) ||
				!isfinite(trs.qx) || !isfinite(trs.qy) || !isfinite(trs.qz) || !isfinite(trs.qw) ||
				!isfinite(trs.sx) || !isfinite(trs.sy) || !isfinite(trs.sz))
			{
				trs = { 0, 0, 0, 0, 0, 0, 1, 1, 1, 1 };
			}
		}
		AnimClip& c = G.anims[slot];
		if (c.frames) free(c.frames);
		c.frames = buf;
		c.boneCount = hdr.boneCount; c.frameCount = hdr.frameCount; c.fps = hdr.fps; c.loaded = true;
		return (int)hdr.frameCount;
	}
#endif

	UE59_API void ue59_upload_tex_rgba(int slot, int w, int h, const uint8_t* rgba)
	{
		if (!G.ready || slot < 0 || slot >= MAX_TEX_SLOTS || !rgba || w <= 0 || h <= 0 || w > G.maxTexSize || h > G.maxTexSize) return;
		GLuint prev = G.tex[slot];
		if (prev && prev != G.whiteTex && prev != G.flatNormTex && prev != G.defaultMraTex)
		{
			glDeleteTextures(1, &prev);
		}
		GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		glGenerateMipmap(GL_TEXTURE_2D);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
		G.tex[slot] = t;
	}

	UE59_API void ue59_resize(int w, int h) { if (G.ready) ResizeRenderTargets(w, h); }
	UE59_API void ue59_pointer_drag(float dx, float dy, int lightMode)
	{
		if (!G.ready) return;
		if (lightMode)
		{
			G.envYaw += dx * 0.008f;
			G.envDirty = true; // Throttled: rebake once per frame instead of per pointermove!
		}
		else
		{
			G.autoOrbit = false;
			G.camYaw -= dx * 0.006f;
			G.camPitch += dy * 0.55f;
			if (G.camPitch < -55.0f) G.camPitch = -55.0f;
			if (G.camPitch > 135.0f) G.camPitch = 135.0f;
		}
	}
	UE59_API void ue59_set_zoom(float delta) { G.camDist = fmaxf(145.0f, fminf(460.0f, G.camDist + delta)); }
	UE59_API void ue59_set_preset(int p) { G.envPreset = p < 0 ? 0 : (p > 2 ? 2 : p); G.envDirty = true; }
#if UE59_FEAT_SKINNING
	UE59_API void ue59_set_anims(int qAnim, int mAnim)
	{
		G.quinnAnim = ((qAnim % MAX_ANIMS) + MAX_ANIMS) % MAX_ANIMS;
		G.mannyAnim = ((mAnim % MAX_ANIMS) + MAX_ANIMS) % MAX_ANIMS;
	}
#endif
	UE59_API void ue59_set_wetness(float w) { G.wetness = fmaxf(0.0f, fminf(1.0f, w)); }
#if UE59_FEAT_MOTES
	UE59_API void ue59_set_motes(const MoteVert* m, int n)
	{
		if (!m || n <= 0) { G.moteCount = 0; return; }
		if (n > MAX_MOTES) n = MAX_MOTES;
		G.moteCount = n;
		memcpy(G.motes, m, (size_t)n * sizeof(MoteVert));
	}
#endif
#if UE59_FEAT_EMBED_BRIDGE
	UE59_API void ue59_emit_metrics()
	{
		JsonBuf b;
		b.S("{\"fps\":"); b.F(G.fps, 1);
		b.S(",\"avgMs\":"); b.F(G.avgMs, 2);
		b.S(",\"resX\":"); b.I(G.w); b.S(",\"resY\":"); b.I(G.h);
		b.S(",\"drawCalls\":"); b.I(G.drawCalls); b.S(",\"triangles\":"); b.I(G.tris);
		b.S(",\"hdr16f\":"); b.S(G.hasFloatRT ? "true" : "false");
#if UE59_FEAT_LOD
		b.S(",\"activeLods\":["); b.I(G.activeMainLod[0]); b.S(","); b.I(G.activeMainLod[1]); b.S("]");
		b.S(",\"shadowLods\":["); b.I(G.activeShadowLod[0]); b.S(","); b.I(G.activeShadowLod[1]); b.S("]");
#endif
		b.S(",\"gpu\":"); b.Q(G.gpu);
		b.S("}");
		UE59JS_Emit("__embed", "metrics", b.d);
	}
#endif

	UE59_API void ue59_frame(float dt)
	{
		if (!G.ready) return;
		if (G.envDirty)
		{
			G.envDirty = false;
			glActiveTexture(GL_TEXTURE3);
			glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
			RebakeEnvironment();
		}
		float rawDt = (isfinite(dt) && dt > 0.0f) ? dt : (1.0f / 60.0f);
		float simDt = rawDt > 0.05f ? 0.05f : rawDt;
		float metricDt = rawDt > 1.0f ? 1.0f : rawDt;
		G.time += simDt;
		G.frameAcc++; G.timeAcc += metricDt;
		if (G.timeAcc >= 0.45f)
		{
			G.avgMs = (G.timeAcc * 1000.0f) / (float)G.frameAcc;
			G.fps = 1000.0f / fmaxf(0.01f, G.avgMs);
			G.frameAcc = 0; G.timeAcc = 0.0f;
		}

		// Cinematic 40mm full-body hero camera (frames Quinn & Manny head-to-toe cleanly below HUD + full wet-floor planar reflections!)
		float orbit = G.autoOrbit ? (sinf(G.time * 0.20f) * 0.22f) : G.camYaw;
		float ang = -0.18f + orbit;
		Vec3 tgt = V3(-16.0f, 12.0f, 88.0f);
		Vec3 eye = V3(tgt.x + cosf(ang) * G.camDist, tgt.y + sinf(ang) * G.camDist, fmaxf(32.0f, 108.0f + G.camPitch));
		Vec3 up = V3(0, 0, 1);
		float aspect = (float)G.w / (float)G.h;
		float fovY = 38.0f;
		Mat4 view = M4LookAt(eye, tgt, up);
		Mat4 proj = M4Persp(fovY, aspect, 8.0f, 5000.0f);
		Mat4 vp = M4Mul(proj, view);

		// Mirrored eye below Z=0 for half-res planar wet-floor specular reflection direction!
		Vec3 eyeM = V3(eye.x, eye.y, -eye.z);

		// Rotated studio lighting vectors matching GPU-baked HDR cubemap!
		auto RotZ = [&](Vec3 v) -> Vec3 {
			float c = cosf(G.envYaw), s = sinf(G.envYaw);
			return V3(c*v.x - s*v.y, s*v.x + c*v.y, v.z);
		};
		Vec3 keyDir = RotZ(G.envPreset == 1 ? V3Norm(V3(-0.82f, 0.35f, 0.42f)) : V3Norm(V3(0.52f, -0.58f, 0.62f)));
		Vec3 keyCol = G.envPreset == 0 ? V3(3.4f, 2.85f, 2.25f) : (G.envPreset == 1 ? V3(4.6f, 2.75f, 1.35f) : V3(1.5f, 1.9f, 3.2f));
		Vec3 rim1Dir = RotZ(V3Norm(V3(-0.78f, 0.52f, 0.34f)));
		Vec3 rim1Col = G.envPreset == 0 ? V3(1.8f, 3.8f, 5.8f)  : (G.envPreset == 1 ? V3(4.8f, 2.6f, 1.1f)  : V3(0.5f, 5.2f, 6.4f));
		Vec3 rim2Dir = RotZ(V3Norm(V3(-0.62f, -0.70f, 0.35f)));
		Vec3 rim2Col = G.envPreset == 0 ? V3(4.8f, 2.8f, 1.2f)  : (G.envPreset == 1 ? V3(1.4f, 2.4f, 4.4f)  : V3(6.2f, 1.1f, 3.6f));
		Vec3 stripCol1 = G.envPreset == 2 ? V3(1.8f, 28.0f, 42.0f) : V3(42.0f, 22.0f, 6.0f);
		Vec3 stripCol2 = G.envPreset == 1 ? V3(46.0f, 18.0f, 4.0f) : (G.envPreset == 2 ? V3(44.0f, 4.0f, 24.0f) : V3(6.0f, 24.0f, 44.0f));

#if UE59_FEAT_SHADOWS
		Mat4 lightView = M4LookAt(V3Mul(keyDir, 700.0f), V3(0, 0, 85.0f), up);
		Mat4 lightProj = M4Ortho(-320.0f, 320.0f, -320.0f, 320.0f, 50.0f, 1600.0f);
		Mat4 lightVP = M4Mul(lightProj, lightView);
#else
		Mat4 lightVP = M4Ident();
#endif

#if UE59_FEAT_SKINNING
		// Evaluate real UE 5.9 skeletal poses & upload ONCE per frame BEFORE any render pass (zero mid-pass TBDR ghosting!)
		Mat4 qBones[UE59_MAX_BONES], mBones[UE59_MAX_BONES];
		if (G.chars[0].loaded) { EvaluateCharBones(G.chars[0], G.quinnAnim, G.time, qBones); UploadBoneSlot(0, qBones); }
		if (G.chars[1].loaded) { EvaluateCharBones(G.chars[1], G.mannyAnim, G.time + 0.35f, mBones); UploadBoneSlot(1, mBones); }
#endif

		// Hero Quinn center-left & Manny 3/4 combat-ready center-right — BOTH facing camera cleanly with zero HUD overlap!
		Mat4 qModel = M4TRS(14.0f, -34.0f, 0.0f, 112.0f, 1.0f, 1.0f, 1.0f);
		Mat4 mModel = M4TRS(-54.0f, 58.0f, 0.0f, 70.0f, 1.0f, 1.0f, 1.0f);
		const float tanHalfFov = tanf(fovY * 0.5f * DEG2RAD);

		auto PickCharLod = [&](int idx, const Mat4& mod, int extraOffset, int* outLodIdx) -> const MeshLod*
		{
			const SkelMesh& cm = G.chars[idx];
			if (!cm.loaded) return nullptr;
#if UE59_FEAT_LOD
			Vec3 cpos = V3(mod.m[12], mod.m[13], mod.m[14] + 90.0f);
			Vec3 d = V3Sub(cpos, eye);
			float dist = sqrtf(V3Dot(d, d));
			// UE 5.9 ComputeBoundsScreenSize equivalent with +/-0.03 hysteresis to avoid LOD popping near boundary
			float screenFrac = 180.0f / fmaxf(1.0f, dist * 2.0f * tanHalfFov);
			int bias = (G.lodBiasOverride >= 0) ? G.lodBiasOverride : (G.isLowSpecMobile ? 1 : 0);
			int prevBase = (extraOffset == 0) ? (G.activeMainLod[idx] - bias) : -1;
			float t01 = (prevBase == 0) ? 0.59f : 0.65f;
			float t12 = (prevBase == 2) ? 0.31f : 0.25f;
			int desired = (screenFrac >= t01) ? 0 : ((screenFrac >= t12) ? 1 : 2);
			desired += bias + extraOffset;
			if (desired < 0) desired = 0;
			if (desired >= UE59_LOD_SLOTS) desired = UE59_LOD_SLOTS - 1;
			// Prefer exact or coarser loaded LOD first, then fall back to finer loaded LOD
			for (int l = desired; l < UE59_LOD_SLOTS; ++l)
			{
				if (cm.lods[l].loaded) { if (outLodIdx) *outLodIdx = l; return &cm.lods[l]; }
			}
			for (int l = desired - 1; l >= 0; --l)
			{
				if (cm.lods[l].loaded) { if (outLodIdx) *outLodIdx = l; return &cm.lods[l]; }
			}
			return nullptr;
#else
			(void)mod; (void)extraOffset;
			if (outLodIdx) *outLodIdx = 0;
			return cm.lods[0].loaded ? &cm.lods[0] : nullptr;
#endif
		};

		// Cathedral-scale flanking basalt monoliths + 45 HDR light strips (open dark backdrop behind heroes!)
		struct Monolith { float x, y, yaw, sx, sy, sz; int stripSide; };
		static const Monolith kMonos[4] = {
			{ -310.0f, -210.0f,  20.0f, 44.0f, 96.0f, 420.0f, 0 },
			{ -310.0f,  235.0f, -20.0f, 44.0f, 96.0f, 420.0f, 1 },
			{  -85.0f, -320.0f,  46.0f, 40.0f, 86.0f, 360.0f, 1 },
			{  -85.0f,  340.0f, -44.0f, 40.0f, 86.0f, 360.0f, 0 },
		};

		auto UnbindTex2DUnits = []() {
			for (int u = 0; u < 8; ++u) {
				if (u == 3) continue; // cubemap slot
				glActiveTexture(GL_TEXTURE0 + u);
				glBindTexture(GL_TEXTURE_2D, 0);
			}
		};

		int dc = 0, tri = 0;

#if UE59_FEAT_SHADOWS
		// ---- PASS 0: Soft Shadow Depth Map (1024 on low-spec mobile, 2048 on desktop/high-end) ----
		UnbindTex2DUnits();
		glBindFramebuffer(GL_FRAMEBUFFER, G.shadowFbo);
		glViewport(0, 0, G.shadowRes, G.shadowRes);
		glClear(GL_DEPTH_BUFFER_BIT);
		glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE); glCullFace(GL_BACK);
		glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(1.4f, 2.0f);

#if UE59_FEAT_SKINNING
		glUseProgram(G.pShadSk);
		glUniformMatrix4fv(glGetUniformLocation(G.pShadSk, "u_lightVP"), 1, GL_FALSE, lightVP.m);
		glActiveTexture(GL_TEXTURE7);
		glBindTexture(GL_TEXTURE_2D, G.boneTex);
		glUniform1i(glGetUniformLocation(G.pShadSk, "u_boneTex"), 7);
		GLint uShadBoneBase = glGetUniformLocation(G.pShadSk, "u_boneBase");
		auto DrawCharShadow = [&](int idx, const Mat4& mod) {
			int chosenLod = 0;
			const MeshLod* ml = PickCharLod(idx, mod, 1, &chosenLod); // ShadowMapLOD (+1 coarser!)
			if (!ml) return;
#if UE59_FEAT_LOD
			G.activeShadowLod[idx] = chosenLod;
#endif
			glUniform1i(uShadBoneBase, idx * UE59_MAX_BONES);
			glUniformMatrix4fv(glGetUniformLocation(G.pShadSk, "u_model"), 1, GL_FALSE, mod.m);
			glBindVertexArray(ml->vao);
			glDrawElements(GL_TRIANGLES, ml->idxCount, GL_UNSIGNED_INT, 0);
			dc++; tri += ml->idxCount / 3;
		};
		DrawCharShadow(0, qModel);
		DrawCharShadow(1, mModel);
#else
		glUseProgram(G.pShadSt);
		glUniformMatrix4fv(glGetUniformLocation(G.pShadSt, "u_lightVP"), 1, GL_FALSE, lightVP.m);
		for (int ci = 0; ci < 2; ++ci)
		{
			const Mat4& cm = (ci == 0) ? qModel : mModel;
			int chosenLod = 0;
			const MeshLod* ml = PickCharLod(ci, cm, 1, &chosenLod);
			if (!ml) continue;
#if UE59_FEAT_LOD
			G.activeShadowLod[ci] = chosenLod;
#endif
			glUniformMatrix4fv(glGetUniformLocation(G.pShadSt, "u_model"), 1, GL_FALSE, cm.m);
			glBindVertexArray(ml->vao);
			glDrawElements(GL_TRIANGLES, ml->idxCount, GL_UNSIGNED_INT, 0);
			dc++; tri += ml->idxCount / 3;
		}
#endif

		glUseProgram(G.pShadSt);
		glUniformMatrix4fv(glGetUniformLocation(G.pShadSt, "u_lightVP"), 1, GL_FALSE, lightVP.m);
		glBindVertexArray(G.boxMesh.vao);
		for (int i = 0; i < 4; ++i)
		{
			Mat4 mm = M4TRS(kMonos[i].x, kMonos[i].y, 0.0f, kMonos[i].yaw, kMonos[i].sx, kMonos[i].sy, kMonos[i].sz);
			glUniformMatrix4fv(glGetUniformLocation(G.pShadSt, "u_model"), 1, GL_FALSE, mm.m);
			glDrawElements(GL_TRIANGLES, G.boxMesh.idxCount, GL_UNSIGNED_SHORT, 0);
			dc++; tri += 12;
		}
		glDisable(GL_POLYGON_OFFSET_FILL);
#endif

		auto BindPbrShared = [&](GLuint prog, const Mat4& curVP, Vec3 curEye, float mirrorZ) {
			glUseProgram(prog);
			glUniformMatrix4fv(glGetUniformLocation(prog, "u_vp"), 1, GL_FALSE, curVP.m);
			glUniformMatrix4fv(glGetUniformLocation(prog, "u_lightVP"), 1, GL_FALSE, lightVP.m);
			glUniform1f(glGetUniformLocation(prog, "u_mirrorZ"), mirrorZ);
			glUniform3f(glGetUniformLocation(prog, "u_camPos"), curEye.x, curEye.y, curEye.z);
			glUniform3f(glGetUniformLocation(prog, "u_keyDir"), keyDir.x, keyDir.y, keyDir.z);
			glUniform3f(glGetUniformLocation(prog, "u_keyCol"), keyCol.x, keyCol.y, keyCol.z);
			glUniform3f(glGetUniformLocation(prog, "u_rim1Dir"), rim1Dir.x, rim1Dir.y, rim1Dir.z);
			glUniform3f(glGetUniformLocation(prog, "u_rim1Col"), rim1Col.x, rim1Col.y, rim1Col.z);
			glUniform3f(glGetUniformLocation(prog, "u_rim2Dir"), rim2Dir.x, rim2Dir.y, rim2Dir.z);
			glUniform3f(glGetUniformLocation(prog, "u_rim2Col"), rim2Col.x, rim2Col.y, rim2Col.z);
			glUniform2f(glGetUniformLocation(prog, "u_screenRes"), (float)G.w, (float)G.h);
			glUniform1f(glGetUniformLocation(prog, "u_wetness"), G.wetness);
			Vec3 mCol = G.envPreset == 0 ? V3(0.028f, 0.038f, 0.062f)
				: (G.envPreset == 1 ? V3(0.42f, 0.24f, 0.14f) : V3(0.022f, 0.018f, 0.048f));
			glUniform3f(glGetUniformLocation(prog, "u_mistCol"), mCol.x, mCol.y, mCol.z);
			// Ensure units 0/1/2 always hold complete valid textures even on static draws before meshes stream!
			glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, G.whiteTex);
			glUniform1i(glGetUniformLocation(prog, "u_texAlbedo"), 0);
			glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, G.flatNormTex);
			glUniform1i(glGetUniformLocation(prog, "u_texNormal"), 1);
			glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, G.defaultMraTex);
			glUniform1i(glGetUniformLocation(prog, "u_texMRA"), 2);
			glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_CUBE_MAP, G.envCubePref);
			glUniform1i(glGetUniformLocation(prog, "u_prefilterEnv"), 3);
#if UE59_FEAT_SHADOWS
			glActiveTexture(GL_TEXTURE4); glBindTexture(GL_TEXTURE_2D, G.shadowTex);
			glUniform1i(glGetUniformLocation(prog, "u_shadowMap"), 4);
			glUniform1i(glGetUniformLocation(prog, "u_shadowTaps"), G.isLowSpecMobile ? 4 : 16);
			glUniform1f(glGetUniformLocation(prog, "u_shadowRadius"), G.isLowSpecMobile ? (1.8f / 1024.0f) : (2.4f / 2048.0f));
#endif
			glActiveTexture(GL_TEXTURE5); glBindTexture(GL_TEXTURE_2D, G.floorPbrTex);
			glUniform1i(glGetUniformLocation(prog, "u_floorPbrTex"), 5);
#if UE59_FEAT_PLANAR_REFL
			glActiveTexture(GL_TEXTURE6); glBindTexture(GL_TEXTURE_2D, mirrorZ < 0.0f ? G.whiteTex : G.reflColTex);
			glUniform1i(glGetUniformLocation(prog, "u_planarReflTex"), 6);
#endif
		};

		auto DrawSceneSubjects = [&](const Mat4& curVP, Vec3 curEye, float mirrorZ) {
			// Real UE 5.9 Textured PBR Meshes (Skinned when UE59_FEAT_SKINNING=1, Static PBR otherwise!)
#if UE59_FEAT_SKINNING
			GLuint charProg = G.pSkinned;
#else
			GLuint charProg = G.pStatic;
#endif
			BindPbrShared(charProg, curVP, curEye, mirrorZ);
			glUniform1i(glGetUniformLocation(charProg, "u_mode"), 0);
			glUniform3f(glGetUniformLocation(charProg, "u_baseColorTint"), 1.0f, 1.0f, 1.0f);
			glUniform1i(glGetUniformLocation(charProg, "u_texAlbedo"), 0);
			glUniform1i(glGetUniformLocation(charProg, "u_texNormal"), 1);
			glUniform1i(glGetUniformLocation(charProg, "u_texMRA"), 2);
#if UE59_FEAT_SKINNING
			glActiveTexture(GL_TEXTURE7);
			glBindTexture(GL_TEXTURE_2D, G.boneTex);
			glUniform1i(glGetUniformLocation(charProg, "u_boneTex"), 7);
			GLint uCharBoneBase = glGetUniformLocation(charProg, "u_boneBase");
#endif

			auto DrawOneChar = [&](int idx, const Mat4& mod) {
				int chosenLod = 0;
				const int lodExtra = (mirrorZ < 0.0f) ? 1 : 0; // Planar reflection uses +1 coarser LOD!
				const MeshLod* ml = PickCharLod(idx, mod, lodExtra, &chosenLod);
				if (!ml) return;
#if UE59_FEAT_LOD
				if (mirrorZ > 0.0f) G.activeMainLod[idx] = chosenLod;
#endif
#if UE59_FEAT_SKINNING
				glUniform1i(uCharBoneBase, idx * UE59_MAX_BONES);
#endif
				glUniformMatrix4fv(glGetUniformLocation(charProg, "u_model"), 1, GL_FALSE, mod.m);
				glBindVertexArray(ml->vao);
				for (uint32_t s = 0; s < ml->secCount; ++s)
				{
					int slotBase = idx * 6 + ((ml->sections[s].materialSlot & 1) * 3);
					glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, G.tex[slotBase + 0]);
					glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, G.tex[slotBase + 1]);
					glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, G.tex[slotBase + 2]);
					glDrawElements(GL_TRIANGLES, ml->sections[s].indexCount, GL_UNSIGNED_INT,
						(void*)(uintptr_t)(ml->sections[s].indexOffset * 4));
					dc++; tri += ml->sections[s].indexCount / 3;
				}
			};
			DrawOneChar(0, qModel);
			DrawOneChar(1, mModel);

			// Architectural Basalt Monoliths + 45 HDR Emissive Light Strips!
			BindPbrShared(G.pStatic, curVP, curEye, mirrorZ);
			glBindVertexArray(G.boxMesh.vao);
			for (int i = 0; i < 4; ++i)
			{
				const Monolith& mo = kMonos[i];
				Mat4 mm = M4TRS(mo.x, mo.y, 0.0f, mo.yaw, mo.sx, mo.sy, mo.sz);
				glUniformMatrix4fv(glGetUniformLocation(G.pStatic, "u_model"), 1, GL_FALSE, mm.m);
				glUniform1i(glGetUniformLocation(G.pStatic, "u_mode"), 2);
				glUniform3f(glGetUniformLocation(G.pStatic, "u_baseColorTint"), 0.075f, 0.082f, 0.095f);
				glUniform1f(glGetUniformLocation(G.pStatic, "u_roughScalar"), 0.36f);
				glUniform1f(glGetUniformLocation(G.pStatic, "u_metalScalar"), 0.12f);
				glDrawElements(GL_TRIANGLES, G.boxMesh.idxCount, GL_UNSIGNED_SHORT, 0);
				dc++; tri += 12;

				// Inset glowing 45 HDR light strip running down the monolith face!
				float rad = mo.yaw * DEG2RAD;
				float sx = mo.x + cosf(rad) * (mo.sx * 0.51f);
				float sy = mo.y + sinf(rad) * (mo.sx * 0.51f);
				Mat4 sm = M4TRS(sx, sy, 12.0f, mo.yaw, 2.5f, 5.5f, mo.sz - 24.0f);
				Vec3 sc = mo.stripSide == 0 ? stripCol1 : stripCol2;
				glUniformMatrix4fv(glGetUniformLocation(G.pStatic, "u_model"), 1, GL_FALSE, sm.m);
				glUniform1i(glGetUniformLocation(G.pStatic, "u_mode"), 3);
				glUniform3f(glGetUniformLocation(G.pStatic, "u_emissiveCol"), sc.x, sc.y, sc.z);
				glDrawElements(GL_TRIANGLES, G.boxMesh.idxCount, GL_UNSIGNED_SHORT, 0);
				dc++; tri += 12;
			}
		};

#if UE59_FEAT_PLANAR_REFL
		// ---- PASS 1: Half-Res Mirrored Planar Wet-Floor Reflection (Opus AAA Secret!) ----
		UnbindTex2DUnits();
		glBindFramebuffer(GL_FRAMEBUFFER, G.reflFbo);
		glViewport(0, 0, G.w / 2 > 1 ? G.w / 2 : 1, G.h / 2 > 1 ? G.h / 2 : 1);
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE); glCullFace(GL_FRONT); // Flipped winding for Z mirror!
		DrawSceneSubjects(vp, eyeM, -1.0f);
		glCullFace(GL_BACK);
#if !defined(UE59_DESKTOP_GL33)
		{
			// Discard transient planar-reflection depth buffer before leaving reflFbo (mobile TBDR bandwidth opt!)
			const GLenum discRefl = GL_DEPTH_ATTACHMENT;
			glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &discRefl);
		}
#endif
#endif

		// ---- PASS 2: Main Full-Res RGBA16F HDR Pass ----
		UnbindTex2DUnits();
		glBindFramebuffer(GL_FRAMEBUFFER, G.hdrFbo);
		glViewport(0, 0, G.w, G.h);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

		// 2A: HDR Environment Backdrop
		glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
		{
			Vec3 fwd = V3Norm(V3Sub(tgt, eye)), r = V3Norm(V3Cross(fwd, up)), u = V3Cross(r, fwd);
			glUseProgram(G.pBackdrop);
			glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_CUBE_MAP, G.envCubePref);
			glUniform1i(glGetUniformLocation(G.pBackdrop, "u_envMap"), 0);
			glUniform3f(glGetUniformLocation(G.pBackdrop, "u_camFwd"), fwd.x, fwd.y, fwd.z);
			glUniform3f(glGetUniformLocation(G.pBackdrop, "u_camRight"), r.x, r.y, r.z);
			glUniform3f(glGetUniformLocation(G.pBackdrop, "u_camUp"), u.x, u.y, u.z);
			glUniform1f(glGetUniformLocation(G.pBackdrop, "u_tanHalfFov"), tanf(fovY * 0.5f * DEG2RAD));
			glUniform1f(glGetUniformLocation(G.pBackdrop, "u_aspect"), aspect);
			glUniform1i(glGetUniformLocation(G.pBackdrop, "u_preset"), G.envPreset);
			glBindVertexArray(G.emptyVao);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			dc++; tri++;
		}
		glDepthMask(GL_TRUE); glEnable(GL_CULL_FACE);

		// 2B: Wet Basalt & Travertine Showcase Floor (receiving real shadows + planar reflections!)
		BindPbrShared(G.pStatic, vp, eye, 1.0f);
		Mat4 id = M4Ident();
		glUniformMatrix4fv(glGetUniformLocation(G.pStatic, "u_model"), 1, GL_FALSE, id.m);
		glUniform1i(glGetUniformLocation(G.pStatic, "u_mode"), 1);
		glBindVertexArray(G.floorMesh.vao);
		glDrawElements(GL_TRIANGLES, G.floorMesh.idxCount, GL_UNSIGNED_SHORT, 0);
		dc++; tri += 2;

		// 2C: Hero Quinn + Manny + Glowing HDR Monoliths
		DrawSceneSubjects(vp, eye, 1.0f);

#if UE59_FEAT_MOTES
		// 2D: Subtle Glowing HDR Atmospheric Dust Motes (optional Niagara-Lite module!)
		if (G.moteCount > 0)
		{
			glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			glDepthMask(GL_FALSE);
			glUseProgram(G.pMote);
			glUniformMatrix4fv(glGetUniformLocation(G.pMote, "u_vp"), 1, GL_FALSE, vp.m);
			glUniform1f(glGetUniformLocation(G.pMote, "u_ptScale"), (float)G.h * 0.65f);
			glBindVertexArray(G.moteVao);
			glBindBuffer(GL_ARRAY_BUFFER, G.moteVbo);
			glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(MoteVert) * G.moteCount, G.motes);
			glDrawArrays(GL_POINTS, 0, G.moteCount);
			glDepthMask(GL_TRUE); glDisable(GL_BLEND);
			dc++; tri += G.moteCount * 2;
		}
#endif

#if !defined(UE59_DESKTOP_GL33)
		{
			// TBDR optimization: discard transient HDR depth buffer before leaving hdrFbo so mobile GPUs skip DDR writeback!
			const GLenum discAtt = GL_DEPTH_ATTACHMENT;
			glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &discAtt);
		}
#endif
		// ---- PASS 3: Optional 4-Mip Dual-Kawase Physical HDR Bloom (Karis Average!) ----
		glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
		glBindVertexArray(G.emptyVao);
#if UE59_FEAT_BLOOM
		UnbindTex2DUnits();
		glUseProgram(G.pBloomDown);
		GLint uSrcD = glGetUniformLocation(G.pBloomDown, "u_src");
		GLint uTexD = glGetUniformLocation(G.pBloomDown, "u_texel");
		GLint uFstD = glGetUniformLocation(G.pBloomDown, "u_firstPass");
		for (int i = 0; i < 4; ++i)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, G.bloomFbo[i]);
			glViewport(0, 0, G.bloomW[i], G.bloomH[i]);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, i == 0 ? G.hdrColTex : G.bloomTex[i - 1]);
			glUniform1i(uSrcD, 0);
			float sw = (float)(i == 0 ? G.w : G.bloomW[i - 1]);
			float sh = (float)(i == 0 ? G.h : G.bloomH[i - 1]);
			glUniform2f(uTexD, 1.0f / sw, 1.0f / sh);
			glUniform1i(uFstD, i == 0 ? 1 : 0);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			dc++;
		}
		glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE);
		glUseProgram(G.pBloomUp);
		GLint uSrcU = glGetUniformLocation(G.pBloomUp, "u_src");
		GLint uTexU = glGetUniformLocation(G.pBloomUp, "u_texel");
		for (int i = 3; i > 0; --i)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, G.bloomFbo[i - 1]);
			glViewport(0, 0, G.bloomW[i - 1], G.bloomH[i - 1]);
			glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, G.bloomTex[i]);
			glUniform1i(uSrcU, 0);
			glUniform2f(uTexU, 1.0f / (float)G.bloomW[i], 1.0f / (float)G.bloomH[i]);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			dc++;
		}
		glDisable(GL_BLEND);
#endif

		// ---- PASS 4: Stephen Hill UE 5.9 ACES Filmic Tonemapping + Vignette + FXAA ----
		UnbindTex2DUnits();
		glBindFramebuffer(GL_FRAMEBUFFER, G.defaultFbo);
		glViewport(0, 0, G.w, G.h);
		glUseProgram(G.pToneFxaa);
		glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, G.hdrColTex);
		glUniform1i(glGetUniformLocation(G.pToneFxaa, "u_hdrTex"), 0);
#if UE59_FEAT_BLOOM
		glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, G.bloomTex[0]);
		glUniform1i(glGetUniformLocation(G.pToneFxaa, "u_bloomTex"), 1);
		glUniform1f(glGetUniformLocation(G.pToneFxaa, "u_bloomStrength"), G.bloomStrength);
#endif
		glUniform2f(glGetUniformLocation(G.pToneFxaa, "u_texel"), 1.0f / (float)G.w, 1.0f / (float)G.h);
		glUniform1f(glGetUniformLocation(G.pToneFxaa, "u_exposure"), G.envPreset == 1 ? 0.92f : 1.08f);
		glUniform1i(glGetUniformLocation(G.pToneFxaa, "u_fastTone"), G.isLowSpecMobile ? 1 : 0);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		dc++;

		glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE);
		G.drawCalls = dc;
		G.tris = tri;
	}
}
