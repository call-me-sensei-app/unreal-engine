// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Shared uniform layouts + paired WGSL (WebGPURHI) and MSL 3.0 (MetalRHI) shaders for ThreeBloodStressRHI.
#pragma once

#include "CoreMinimal.h"
#include "RHI.h"

namespace StressShaders
{
	static constexpr uint32 NumWalkers = 120;
	static constexpr uint32 NumJoints = 65;

	struct alignas(16) FMat4Col
	{
		float M[16];
	};
	static_assert(sizeof(FMat4Col) == 64);

	struct alignas(16) FAnimCSGlobals
	{
		FVector4f TimeParams; // x = timeSec, y = duration, z = numWalkers, w = numJoints
	};
	static_assert(sizeof(FAnimCSGlobals) == 16);

	struct alignas(16) FShadowVSGlobals
	{
		FMat4Col LightVP;
	};
	static_assert(sizeof(FShadowVSGlobals) == 64);

	struct alignas(16) FMainStaticVSGlobals
	{
		FMat4Col ViewProj;
		FMat4Col View;
	};
	static_assert(sizeof(FMainStaticVSGlobals) == 128);

	struct alignas(16) FMainSkinnedVSGlobals
	{
		FMat4Col ViewProj;
		FMat4Col View;
		FVector4f BaseColorRough; // rgb = linear base color, a = roughness
		FVector4f MetalPad;       // x = metalness
	};
	static_assert(sizeof(FMainSkinnedVSGlobals) == 160);

	struct alignas(16) FMainPSGlobals
	{
		FMat4Col CascadeVP[4];    // Light view-proj for each of 4 2048x2048 CSM cascades (static or live)
		FMat4Col DynamicVP;       // Tight dynamic shadow VP for the 120 walking humanoids (when shadowCache=1)
		FVector4f CascadeSplits;  // [16, 48, 96, 160]
		FVector4f CamPosMode;     // xyz = camPos, w = shadowCacheMode (0=live 4-cascade, 1=static 4-cascade + dynamic)
		FVector4f SunDirInt;      // xyz = sunDir (toward sun), w = sunIntensity (3.0)
		FVector4f SunColor;       // rgb = linear sun color (#fff2e0), w = 0
		FVector4f AmbColorInt;    // rgb = linear ambient (#ffffff), w = ambientIntensity (0.6)
		FVector4f ShadowParams;   // x = bias (-0.0005), y = normalBias (0.05), z = 1/4096, w = 1/2048
	};
	static_assert(sizeof(FMainPSGlobals) == 64 * 5 + 16 * 6);

	// ==============================================================================================================
	// WGSL Shaders (WebGPURHI — depth [0, 1], top-left UV (0,0), storage buffer GPU skeletal animation)
	// ==============================================================================================================

	static const char* kAnimCS_WGSL = R"WGSL(
struct CSGlobals {
	TimeParams : vec4f, // x=time, y=duration, z=numWalkers, w=numJoints
};
struct TrackDesc {
	TimeOff : u32,
	ValOff  : u32,
	Count   : u32,
	Pad     : u32,
};
struct WalkerDesc {
	Radius     : f32,
	Speed      : f32,
	Phase      : f32,
	ClipOffset : f32,
};

@group(0) @binding(0) var<uniform> G : CSGlobals;
@group(0) @binding(1) var<storage, read> Walkers     : array<WalkerDesc>;
@group(0) @binding(2) var<storage, read> Parents     : array<i32>;
@group(0) @binding(3) var<storage, read> IBMs        : array<mat4x4f>;
@group(0) @binding(4) var<storage, read> TrackDescs  : array<TrackDesc>;
@group(0) @binding(5) var<storage, read> AnimTimes   : array<f32>;
@group(0) @binding(6) var<storage, read> AnimVals    : array<vec4f>;
@group(0) @binding(7) var<storage, read_write> BonesOut : array<vec4f>;

fn sampleTrack(trackIdx : u32, t : f32, isQuat : bool) -> vec4f {
	let td = TrackDescs[trackIdx];
	let cnt = td.Count;
	if (cnt <= 1u) {
		return AnimVals[td.ValOff];
	}
	let t0 = AnimTimes[td.TimeOff];
	if (t <= t0) {
		return AnimVals[td.ValOff];
	}
	let tLast = AnimTimes[td.TimeOff + cnt - 1u];
	if (t >= tLast) {
		return AnimVals[td.ValOff + cnt - 1u];
	}
	var lo : u32 = 0u;
	if (cnt > 2u) {
		var hi : u32 = cnt - 1u;
		while (lo + 1u < hi) {
			let mid = (lo + hi) >> 1u;
			if (AnimTimes[td.TimeOff + mid] <= t) { lo = mid; } else { hi = mid; }
		}
	}
	let ta = AnimTimes[td.TimeOff + lo];
	let tb = AnimTimes[td.TimeOff + lo + 1u];
	let alpha = clamp((t - ta) / max(tb - ta, 1e-6), 0.0, 1.0);
	let a = AnimVals[td.ValOff + lo];
	var b = AnimVals[td.ValOff + lo + 1u];
	if (isQuat) {
		let d = dot(a, b);
		if (d < 0.0) { b = -b; }
		let q = mix(a, b, alpha);
		return q * inverseSqrt(max(dot(q, q), 1e-12));
	}
	return mix(a, b, alpha);
}

fn composeTRS(t : vec3f, q : vec4f, s : vec3f) -> mat4x4f {
	let x = q.x; let y = q.y; let z = q.z; let w = q.w;
	let x2 = x + x; let y2 = y + y; let z2 = z + z;
	let xx = x * x2; let xy = x * y2; let xz = x * z2;
	let yy = y * y2; let yz = y * z2; let zz = z * z2;
	let wx = w * x2; let wy = w * y2; let wz = w * z2;
	let c0 = vec4f((1.0 - (yy + zz)) * s.x, (xy + wz) * s.x, (xz - wy) * s.x, 0.0);
	let c1 = vec4f((xy - wz) * s.y, (1.0 - (xx + zz)) * s.y, (yz + wx) * s.y, 0.0);
	let c2 = vec4f((xz + wy) * s.z, (yz - wx) * s.z, (1.0 - (xx + yy)) * s.z, 0.0);
	let c3 = vec4f(t.x, t.y, t.z, 1.0);
	return mat4x4f(c0, c1, c2, c3);
}

@compute @workgroup_size(64, 1, 1)
fn main(@builtin(global_invocation_id) gid : vec3u) {
	let wi = gid.x;
	if (wi >= 120u) { return; }
	let timeSec = G.TimeParams.x;
	let dur = G.TimeParams.y;
	let w = Walkers[wi];

	let a = w.Phase + (timeSec * w.Speed) / w.Radius;
	let wx = cos(a) * w.Radius;
	let wz = sin(a) * w.Radius;
	let ry = -a;
	let cr = cos(ry);
	let sr = sin(ry);
	// Three.js RotateY(ry) * Translate: col0=(cr,0,-sr,0), col1=(0,1,0,0), col2=(sr,0,cr,0), col3=(wx,0,wz,1)
	let walkerWorld = mat4x4f(
		vec4f(cr, 0.0, -sr, 0.0),
		vec4f(0.0, 1.0, 0.0, 0.0),
		vec4f(sr, 0.0, cr, 0.0),
		vec4f(wx, 0.0, wz, 1.0)
	);

	var clipT = w.ClipOffset * dur + timeSec;
	clipT = clipT - floor(clipT / dur) * dur;

	var worldM : array<mat4x4f, 65>;
	let baseOut = wi * 65u * 3u;
	for (var j : u32 = 0u; j < 65u; j = j + 1u) {
		let tr = sampleTrack(j * 3u + 0u, clipT, false).xyz;
		let rq = sampleTrack(j * 3u + 1u, clipT, true);
		let sc = sampleTrack(j * 3u + 2u, clipT, false).xyz;
		let localM = composeTRS(tr, rq, sc);
		let p = Parents[j];
		var gM : mat4x4f;
		if (p >= 0) { gM = worldM[u32(p)] * localM; } else { gM = walkerWorld * localM; }
		worldM[j] = gM;
		let skinM = gM * IBMs[j];
		// Store 3 rows of skinM (transpose of 3x4 affine part)
		let o = baseOut + j * 3u;
		BonesOut[o + 0u] = vec4f(skinM[0].x, skinM[1].x, skinM[2].x, skinM[3].x);
		BonesOut[o + 1u] = vec4f(skinM[0].y, skinM[1].y, skinM[2].y, skinM[3].y);
		BonesOut[o + 2u] = vec4f(skinM[0].z, skinM[1].z, skinM[2].z, skinM[3].z);
	}
}
)WGSL";

	static const char* kShadowStaticVS_WGSL = R"WGSL(
struct VSG { LightVP : mat4x4f };
@group(0) @binding(0) var<uniform> G : VSG;
@vertex
fn main(
	@location(0) Pos : vec3f,
	@location(2) C0 : vec4f,
	@location(3) C1 : vec4f,
	@location(4) C2 : vec4f,
	@location(5) C3 : vec4f
) -> @builtin(position) vec4f {
	let world = mat4x4f(C0, C1, C2, C3) * vec4f(Pos, 1.0);
	return G.LightVP * world;
}
)WGSL";

	static const char* kShadowSkinnedVS_WGSL = R"WGSL(
struct VSG { LightVP : mat4x4f };
@group(0) @binding(0) var<uniform> G : VSG;
@group(0) @binding(1) var<storage, read> Bones : array<vec4f>;
@vertex
fn main(
	@location(0) Pos : vec3f,
	@location(2) Joints : vec4u,
	@location(3) Weights : vec4f,
	@builtin(instance_index) InstIdx : u32
) -> @builtin(position) vec4f {
	let base = InstIdx * 65u * 3u;
	let i0 = base + Joints.x * 3u;
	let i1 = base + Joints.y * 3u;
	let i2 = base + Joints.z * 3u;
	let i3 = base + Joints.w * 3u;
	let r0 = Bones[i0] * Weights.x + Bones[i1] * Weights.y + Bones[i2] * Weights.z + Bones[i3] * Weights.w;
	let r1 = Bones[i0+1u] * Weights.x + Bones[i1+1u] * Weights.y + Bones[i2+1u] * Weights.z + Bones[i3+1u] * Weights.w;
	let r2 = Bones[i0+2u] * Weights.x + Bones[i1+2u] * Weights.y + Bones[i2+2u] * Weights.z + Bones[i3+2u] * Weights.w;
	let p4 = vec4f(Pos, 1.0);
	let world = vec4f(dot(r0, p4), dot(r1, p4), dot(r2, p4), 1.0);
	return G.LightVP * world;
}
)WGSL";

	static const char* kMainStaticVS_WGSL = R"WGSL(
struct VSG {
	ViewProj : mat4x4f,
	View     : mat4x4f,
};
@group(0) @binding(0) var<uniform> G : VSG;
struct VOut {
	@builtin(position) Pos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNrm : vec3f,
	@location(2) BaseColorRough : vec4f,
	@location(3) ViewDepthMetal : vec2f,
};
@vertex
fn main(
	@location(0) Pos : vec3f,
	@location(1) Nrm : vec3f,
	@location(2) C0 : vec4f,
	@location(3) C1 : vec4f,
	@location(4) C2 : vec4f,
	@location(5) C3 : vec4f,
	@location(6) ColorRough : vec4f
) -> VOut {
	let M = mat4x4f(C0, C1, C2, C3);
	let wp = (M * vec4f(Pos, 1.0)).xyz;
	// Inverse-transpose of upper 3x3 for non-uniform scale (trees, rocks, houses!)
	let a = C0.xyz; let b = C1.xyz; let c = C2.xyz;
	let adj0 = cross(b, c);
	let adj1 = cross(c, a);
	let adj2 = cross(a, b);
	let wn = normalize(adj0 * Nrm.x + adj1 * Nrm.y + adj2 * Nrm.z);
	let viewPos = G.View * vec4f(wp, 1.0);
	var o : VOut;
	o.Pos = G.ViewProj * vec4f(wp, 1.0);
	o.WorldPos = wp;
	o.WorldNrm = wn;
	o.BaseColorRough = ColorRough;
	o.ViewDepthMetal = vec2f(-viewPos.z, 0.0);
	return o;
}
)WGSL";

	static const char* kMainSkinnedVS_WGSL = R"WGSL(
struct VSG {
	ViewProj       : mat4x4f,
	View           : mat4x4f,
	BaseColorRough : vec4f,
	MetalPad       : vec4f,
};
@group(0) @binding(0) var<uniform> G : VSG;
@group(0) @binding(1) var<storage, read> Bones : array<vec4f>;
struct VOut {
	@builtin(position) Pos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNrm : vec3f,
	@location(2) BaseColorRough : vec4f,
	@location(3) ViewDepthMetal : vec2f,
};
@vertex
fn main(
	@location(0) Pos : vec3f,
	@location(1) Nrm : vec3f,
	@location(2) Joints : vec4u,
	@location(3) Weights : vec4f,
	@builtin(instance_index) InstIdx : u32
) -> VOut {
	let base = InstIdx * 65u * 3u;
	let i0 = base + Joints.x * 3u;
	let i1 = base + Joints.y * 3u;
	let i2 = base + Joints.z * 3u;
	let i3 = base + Joints.w * 3u;
	let r0 = Bones[i0] * Weights.x + Bones[i1] * Weights.y + Bones[i2] * Weights.z + Bones[i3] * Weights.w;
	let r1 = Bones[i0+1u] * Weights.x + Bones[i1+1u] * Weights.y + Bones[i2+1u] * Weights.z + Bones[i3+1u] * Weights.w;
	let r2 = Bones[i0+2u] * Weights.x + Bones[i1+2u] * Weights.y + Bones[i2+2u] * Weights.z + Bones[i3+2u] * Weights.w;
	let p4 = vec4f(Pos, 1.0);
	let wp = vec3f(dot(r0, p4), dot(r1, p4), dot(r2, p4));
	let wn = normalize(vec3f(dot(r0.xyz, Nrm), dot(r1.xyz, Nrm), dot(r2.xyz, Nrm)));
	let viewPos = G.View * vec4f(wp, 1.0);
	var o : VOut;
	o.Pos = G.ViewProj * vec4f(wp, 1.0);
	o.WorldPos = wp;
	o.WorldNrm = wn;
	o.BaseColorRough = G.BaseColorRough;
	o.ViewDepthMetal = vec2f(-viewPos.z, G.MetalPad.x);
	return o;
}
)WGSL";

	static const char* kMainPS_WGSL = R"WGSL(
struct PSG {
	CascadeVP     : array<mat4x4f, 4>,
	DynamicVP     : mat4x4f,
	CascadeSplits : vec4f,
	CamPosMode    : vec4f,
	SunDirInt     : vec4f,
	SunColor      : vec4f,
	AmbColorInt   : vec4f,
	ShadowParams  : vec4f, // x=bias, y=normalBias, z=1/4096, w=1/2048
};
@group(1) @binding(0) var<uniform> G : PSG;
@group(1) @binding(1) var ShadowAtlas : texture_depth_2d;
@group(1) @binding(2) var ShadowSamp  : sampler_comparison;
@group(1) @binding(3) var DynShadow   : texture_depth_2d;

fn linearToSrgb(c : vec3f) -> vec3f {
	let lo = c * 12.92;
	let hi = pow(max(c, vec3f(0.0)), vec3f(1.0 / 2.4)) * 1.055 - 0.055;
	return select(lo, hi, c > vec3f(0.0031308));
}

fn sampleAtlasNdc(cIdx : i32, ndc : vec3f) -> f32 {
	let localUv = vec2f(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	let zRef = ndc.z + G.ShadowParams.x;
	if (localUv.x < 0.0 || localUv.x > 1.0 || localUv.y < 0.0 || localUv.y > 1.0 || zRef < 0.0 || zRef > 1.0) {
		return 1.0;
	}
	let qx = f32(cIdx & 1) * 0.5;
	let qy = f32((cIdx >> 1) & 1) * 0.5;
	let uv = vec2f(qx, qy) + clamp(localUv, vec2f(0.001), vec2f(0.999)) * 0.5;
	let tx = G.ShadowParams.z;
	let s0 = textureSampleCompareLevel(ShadowAtlas, ShadowSamp, uv + vec2f(-tx, -tx), zRef);
	let s1 = textureSampleCompareLevel(ShadowAtlas, ShadowSamp, uv + vec2f( tx, -tx), zRef);
	let s2 = textureSampleCompareLevel(ShadowAtlas, ShadowSamp, uv + vec2f(-tx,  tx), zRef);
	let s3 = textureSampleCompareLevel(ShadowAtlas, ShadowSamp, uv + vec2f( tx,  tx), zRef);
	return (s0 + s1 + s2 + s3) * 0.25;
}

fn sampleAtlasCascade(cIdx : i32, wp : vec3f) -> f32 {
	let lp = G.CascadeVP[cIdx] * vec4f(wp, 1.0);
	return sampleAtlasNdc(cIdx, lp.xyz / max(lp.w, 1e-6));
}

fn sampleDynamicShadow(wp : vec3f) -> f32 {
	let lp = G.DynamicVP * vec4f(wp, 1.0);
	let ndc = lp.xyz / max(lp.w, 1e-6);
	let uv = vec2f(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	let zRef = ndc.z + G.ShadowParams.x;
	if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0 || zRef < 0.0 || zRef > 1.0) {
		return 1.0;
	}
	let tx = G.ShadowParams.w;
	let s0 = textureSampleCompareLevel(DynShadow, ShadowSamp, clamp(uv + vec2f(-tx, -tx), vec2f(0.0), vec2f(1.0)), zRef);
	let s1 = textureSampleCompareLevel(DynShadow, ShadowSamp, clamp(uv + vec2f( tx, -tx), vec2f(0.0), vec2f(1.0)), zRef);
	let s2 = textureSampleCompareLevel(DynShadow, ShadowSamp, clamp(uv + vec2f(-tx,  tx), vec2f(0.0), vec2f(1.0)), zRef);
	let s3 = textureSampleCompareLevel(DynShadow, ShadowSamp, clamp(uv + vec2f( tx,  tx), vec2f(0.0), vec2f(1.0)), zRef);
	return (s0 + s1 + s2 + s3) * 0.25;
}

@fragment
fn main(
	@location(0) WorldPos : vec3f,
	@location(1) WorldNrm : vec3f,
	@location(2) BaseColorRough : vec4f,
	@location(3) ViewDepthMetal : vec2f
) -> @location(0) vec4f {
	let N = normalize(WorldNrm);
	let V = normalize(G.CamPosMode.xyz - WorldPos);
	let L = normalize(G.SunDirInt.xyz);
	let NdotL = max(dot(N, L), 0.0);
	let NdotV = max(dot(N, V), 1e-4);

	let albedo = BaseColorRough.rgb;
	let rough = clamp(BaseColorRough.a, 0.045, 1.0);
	let metal = clamp(ViewDepthMetal.y, 0.0, 1.0);
	let F0 = mix(vec3f(0.04), albedo, metal);

	var direct = vec3f(0.0);
	if (NdotL > 0.0) {
		let wp = WorldPos + N * G.ShadowParams.y;
		var shadow : f32 = 1.0;
		if (G.CamPosMode.w > 0.5) {
			// Single-matrix concentric 4-cascade static atlas lookup (28m, 60m, 120m, 220m share origin & light view!)
			let lp0 = G.CascadeVP[0] * vec4f(wp, 1.0);
			let ndc0 = lp0.xyz;
			let m = max(abs(ndc0.x), abs(ndc0.y));
			var scIdx : i32 = 3;
			var scale : f32 = 28.0 / 220.0;
			if (m < 0.98) { scIdx = 0; scale = 1.0; }
			else if (m < 0.98 * (60.0 / 28.0)) { scIdx = 1; scale = 28.0 / 60.0; }
			else if (m < 0.98 * (120.0 / 28.0)) { scIdx = 2; scale = 28.0 / 120.0; }
			shadow = min(sampleAtlasNdc(scIdx, vec3f(ndc0.xy * scale, ndc0.z)), sampleDynamicShadow(wp));
		} else if (ViewDepthMetal.x < G.CascadeSplits.w) {
			var cIdx : i32 = 3;
			if (ViewDepthMetal.x < G.CascadeSplits.x) { cIdx = 0; }
			else if (ViewDepthMetal.x < G.CascadeSplits.y) { cIdx = 1; }
			else if (ViewDepthMetal.x < G.CascadeSplits.z) { cIdx = 2; }
			shadow = sampleAtlasCascade(cIdx, wp);
		}

		if (shadow > 0.0) {
			let H = normalize(V + L);
			let NdotH = max(dot(N, H), 0.0);
			let VdotH = max(dot(V, H), 0.0);

			let a = rough * rough;
			let a2 = a * a;
			let denom = NdotH * NdotH * (a2 - 1.0) + 1.0;
			let D = a2 / max(3.14159265 * denom * denom, 1e-6);

			let k = (rough + 1.0);
			let k2 = (k * k) * 0.125;
			let Gv = NdotV / (NdotV * (1.0 - k2) + k2);
			let Gl = NdotL / (NdotL * (1.0 - k2) + k2);
			let vis = (Gv * Gl) / max(4.0 * NdotV * NdotL, 1e-4);

			let oneMinusVH = 1.0 - VdotH;
			let om2 = oneMinusVH * oneMinusVH;
			let F = F0 + (vec3f(1.0) - F0) * (om2 * om2 * oneMinusVH);
			let kD = (vec3f(1.0) - F) * (1.0 - metal);

			let sunRad = G.SunColor.rgb * G.SunDirInt.w;
			direct = (kD * albedo * 0.318309886 + D * vis * F) * sunRad * (NdotL * shadow);
		}
	}

	// Three.js r188 AmbientLightNode: uniform diffuse irradiance + uniform indirect specular radiance = color/PI
	let ambRad = G.AmbColorInt.rgb * (G.AmbColorInt.w * 0.318309886);
	let omV = 1.0 - NdotV;
	let omV2 = omV * omV;
	let F_amb = F0 + (max(vec3f(1.0 - rough), F0) - F0) * (omV2 * omV2 * omV);
	let ambient = (albedo * (1.0 - metal) * (vec3f(1.0) - F_amb) + F_amb) * ambRad;
	let color = linearToSrgb(clamp(direct + ambient, vec3f(0.0), vec3f(1.0)));
	return vec4f(color, 1.0);
}
)WGSL";

	// ==============================================================================================================
	// Metal Shading Language 3.0 Shaders (MetalRHI — exact parity with WGSL above)
	// Note: Entry point placeholder `ENTRY_NAME` is replaced with Main_<len>_<crc> at runtime per FMetalBaseShader.
	// ==============================================================================================================

	static const char* kAnimCS_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct CSGlobals {
	float4 TimeParams;
};
struct TrackDesc {
	uint TimeOff;
	uint ValOff;
	uint Count;
	uint Pad;
};
struct WalkerDesc {
	float Radius;
	float Speed;
	float Phase;
	float ClipOffset;
};

static inline float4 sampleTrack(
	device const TrackDesc* TrackDescs,
	device const float* AnimTimes,
	device const float4* AnimVals,
	uint trackIdx, float t, bool isQuat)
{
	TrackDesc td = TrackDescs[trackIdx];
	uint cnt = td.Count;
	if (cnt <= 1u) return AnimVals[td.ValOff];
	float t0 = AnimTimes[td.TimeOff];
	if (t <= t0) return AnimVals[td.ValOff];
	float tLast = AnimTimes[td.TimeOff + cnt - 1u];
	if (t >= tLast) return AnimVals[td.ValOff + cnt - 1u];
	uint lo = 0u;
	if (cnt > 2u) {
		uint hi = cnt - 1u;
		while (lo + 1u < hi) {
			uint mid = (lo + hi) >> 1u;
			if (AnimTimes[td.TimeOff + mid] <= t) lo = mid; else hi = mid;
		}
	}
	float ta = AnimTimes[td.TimeOff + lo];
	float tb = AnimTimes[td.TimeOff + lo + 1u];
	float alpha = clamp((t - ta) / max(tb - ta, 1e-6f), 0.0f, 1.0f);
	float4 a = AnimVals[td.ValOff + lo];
	float4 b = AnimVals[td.ValOff + lo + 1u];
	if (isQuat) {
		if (dot(a, b) < 0.0f) b = -b;
		float4 q = mix(a, b, alpha);
		return q * rsqrt(max(dot(q, q), 1e-12f));
	}
	return mix(a, b, alpha);
}

static inline float4x4 composeTRS(float3 t, float4 q, float3 s) {
	float x = q.x, y = q.y, z = q.z, w = q.w;
	float x2 = x + x, y2 = y + y, z2 = z + z;
	float xx = x * x2, xy = x * y2, xz = x * z2;
	float yy = y * y2, yz = y * z2, zz = z * z2;
	float wx = w * x2, wy = w * y2, wz = w * z2;
	return float4x4(
		float4((1.0f - (yy + zz)) * s.x, (xy + wz) * s.x, (xz - wy) * s.x, 0.0f),
		float4((xy - wz) * s.y, (1.0f - (xx + zz)) * s.y, (yz + wx) * s.y, 0.0f),
		float4((xz + wy) * s.z, (yz - wx) * s.z, (1.0f - (xx + yy)) * s.z, 0.0f),
		float4(t.x, t.y, t.z, 1.0f)
	);
}

kernel void ENTRY_NAME(
	constant CSGlobals& G [[buffer(0)]],
	device const WalkerDesc* Walkers [[buffer(1)]],
	device const int* Parents [[buffer(2)]],
	device const float4x4* IBMs [[buffer(3)]],
	device const TrackDesc* TrackDescs [[buffer(4)]],
	device const float* AnimTimes [[buffer(5)]],
	device const float4* AnimVals [[buffer(6)]],
	device float4* BonesOut [[buffer(7)]],
	uint3 gid [[thread_position_in_grid]])
{
	uint wi = gid.x;
	if (wi >= 120u) return;
	float timeSec = G.TimeParams.x;
	float dur = G.TimeParams.y;
	WalkerDesc w = Walkers[wi];

	float a = w.Phase + (timeSec * w.Speed) / w.Radius;
	float wx = cos(a) * w.Radius;
	float wz = sin(a) * w.Radius;
	float ry = -a;
	float cr = cos(ry), sr = sin(ry);
	float4x4 walkerWorld(
		float4(cr, 0.0f, -sr, 0.0f),
		float4(0.0f, 1.0f, 0.0f, 0.0f),
		float4(sr, 0.0f, cr, 0.0f),
		float4(wx, 0.0f, wz, 1.0f)
	);

	float clipT = w.ClipOffset * dur + timeSec;
	clipT = clipT - floor(clipT / dur) * dur;

	float4x4 worldM[65];
	uint baseOut = wi * 65u * 3u;
	for (uint j = 0u; j < 65u; ++j) {
		float3 tr = sampleTrack(TrackDescs, AnimTimes, AnimVals, j * 3u + 0u, clipT, false).xyz;
		float4 rq = sampleTrack(TrackDescs, AnimTimes, AnimVals, j * 3u + 1u, clipT, true);
		float3 sc = sampleTrack(TrackDescs, AnimTimes, AnimVals, j * 3u + 2u, clipT, false).xyz;
		float4x4 localM = composeTRS(tr, rq, sc);
		int p = Parents[j];
		float4x4 gM = (p >= 0) ? (worldM[uint(p)] * localM) : (walkerWorld * localM);
		worldM[j] = gM;
		float4x4 skinM = gM * IBMs[j];
		uint o = baseOut + j * 3u;
		BonesOut[o + 0u] = float4(skinM[0].x, skinM[1].x, skinM[2].x, skinM[3].x);
		BonesOut[o + 1u] = float4(skinM[0].y, skinM[1].y, skinM[2].y, skinM[3].y);
		BonesOut[o + 2u] = float4(skinM[0].z, skinM[1].z, skinM[2].z, skinM[3].z);
	}
}
)MSL";

	static const char* kShadowStaticVS_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VSG { float4x4 LightVP; };
struct VIn {
	float3 Pos [[attribute(0)]];
	float4 C0  [[attribute(2)]];
	float4 C1  [[attribute(3)]];
	float4 C2  [[attribute(4)]];
	float4 C3  [[attribute(5)]];
};
struct VOut { float4 Pos [[position]]; };
vertex VOut ENTRY_NAME(VIn In [[stage_in]], constant VSG& G [[buffer(0)]]) {
	float4x4 M(In.C0, In.C1, In.C2, In.C3);
	VOut o;
	o.Pos = G.LightVP * (M * float4(In.Pos, 1.0f));
	return o;
}
)MSL";

	static const char* kShadowSkinnedVS_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VSG { float4x4 LightVP; };
struct VIn {
	float3 Pos     [[attribute(0)]];
	uint4  Joints  [[attribute(2)]];
	float4 Weights [[attribute(3)]];
};
struct VOut { float4 Pos [[position]]; };
vertex VOut ENTRY_NAME(
	VIn In [[stage_in]],
	constant VSG& G [[buffer(0)]],
	device const float4* Bones [[buffer(1)]],
	uint InstIdx [[instance_id]])
{
	uint base = InstIdx * 65u * 3u;
	uint i0 = base + In.Joints.x * 3u;
	uint i1 = base + In.Joints.y * 3u;
	uint i2 = base + In.Joints.z * 3u;
	uint i3 = base + In.Joints.w * 3u;
	float4 r0 = Bones[i0] * In.Weights.x + Bones[i1] * In.Weights.y + Bones[i2] * In.Weights.z + Bones[i3] * In.Weights.w;
	float4 r1 = Bones[i0+1u] * In.Weights.x + Bones[i1+1u] * In.Weights.y + Bones[i2+1u] * In.Weights.z + Bones[i3+1u] * In.Weights.w;
	float4 r2 = Bones[i0+2u] * In.Weights.x + Bones[i1+2u] * In.Weights.y + Bones[i2+2u] * In.Weights.z + Bones[i3+2u] * In.Weights.w;
	float4 p4 = float4(In.Pos, 1.0f);
	float4 world = float4(dot(r0, p4), dot(r1, p4), dot(r2, p4), 1.0f);
	VOut o;
	o.Pos = G.LightVP * world;
	return o;
}
)MSL";

	static const char* kMainStaticVS_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VSG {
	float4x4 ViewProj;
	float4x4 View;
};
struct VIn {
	float3 Pos        [[attribute(0)]];
	float3 Nrm        [[attribute(1)]];
	float4 C0         [[attribute(2)]];
	float4 C1         [[attribute(3)]];
	float4 C2         [[attribute(4)]];
	float4 C3         [[attribute(5)]];
	float4 ColorRough [[attribute(6)]];
};
struct VOut {
	float4 Pos [[position]];
	float3 WorldPos;
	float3 WorldNrm;
	float4 BaseColorRough;
	float2 ViewDepthMetal;
};
vertex VOut ENTRY_NAME(VIn In [[stage_in]], constant VSG& G [[buffer(0)]]) {
	float4x4 M(In.C0, In.C1, In.C2, In.C3);
	float3 wp = (M * float4(In.Pos, 1.0f)).xyz;
	float3 a = In.C0.xyz, b = In.C1.xyz, c = In.C2.xyz;
	float3 wn = normalize(cross(b, c) * In.Nrm.x + cross(c, a) * In.Nrm.y + cross(a, b) * In.Nrm.z);
	float4 vp = G.View * float4(wp, 1.0f);
	VOut o;
	o.Pos = G.ViewProj * float4(wp, 1.0f);
	o.WorldPos = wp;
	o.WorldNrm = wn;
	o.BaseColorRough = In.ColorRough;
	o.ViewDepthMetal = float2(-vp.z, 0.0f);
	return o;
}
)MSL";

	static const char* kMainSkinnedVS_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VSG {
	float4x4 ViewProj;
	float4x4 View;
	float4   BaseColorRough;
	float4   MetalPad;
};
struct VIn {
	float3 Pos     [[attribute(0)]];
	float3 Nrm     [[attribute(1)]];
	uint4  Joints  [[attribute(2)]];
	float4 Weights [[attribute(3)]];
};
struct VOut {
	float4 Pos [[position]];
	float3 WorldPos;
	float3 WorldNrm;
	float4 BaseColorRough;
	float2 ViewDepthMetal;
};
vertex VOut ENTRY_NAME(
	VIn In [[stage_in]],
	constant VSG& G [[buffer(0)]],
	device const float4* Bones [[buffer(1)]],
	uint InstIdx [[instance_id]])
{
	uint base = InstIdx * 65u * 3u;
	uint i0 = base + In.Joints.x * 3u;
	uint i1 = base + In.Joints.y * 3u;
	uint i2 = base + In.Joints.z * 3u;
	uint i3 = base + In.Joints.w * 3u;
	float4 r0 = Bones[i0] * In.Weights.x + Bones[i1] * In.Weights.y + Bones[i2] * In.Weights.z + Bones[i3] * In.Weights.w;
	float4 r1 = Bones[i0+1u] * In.Weights.x + Bones[i1+1u] * In.Weights.y + Bones[i2+1u] * In.Weights.z + Bones[i3+1u] * In.Weights.w;
	float4 r2 = Bones[i0+2u] * In.Weights.x + Bones[i1+2u] * In.Weights.y + Bones[i2+2u] * In.Weights.z + Bones[i3+2u] * In.Weights.w;
	float4 p4 = float4(In.Pos, 1.0f);
	float3 wp = float3(dot(r0, p4), dot(r1, p4), dot(r2, p4));
	float3 wn = normalize(float3(dot(r0.xyz, In.Nrm), dot(r1.xyz, In.Nrm), dot(r2.xyz, In.Nrm)));
	float4 vp = G.View * float4(wp, 1.0f);
	VOut o;
	o.Pos = G.ViewProj * float4(wp, 1.0f);
	o.WorldPos = wp;
	o.WorldNrm = wn;
	o.BaseColorRough = G.BaseColorRough;
	o.ViewDepthMetal = float2(-vp.z, G.MetalPad.x);
	return o;
}
)MSL";

	static const char* kMainPS_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct PSG {
	float4x4 CascadeVP[4];
	float4x4 DynamicVP;
	float4   CascadeSplits;
	float4   CamPosMode;
	float4   SunDirInt;
	float4   SunColor;
	float4   AmbColorInt;
	float4   ShadowParams;
};
struct VOut {
	float4 Pos [[position]];
	float3 WorldPos;
	float3 WorldNrm;
	float4 BaseColorRough;
	float2 ViewDepthMetal;
};

static inline float3 linearToSrgb(float3 c) {
	float3 lo = c * 12.92f;
	float3 hi = pow(max(c, float3(0.0f)), float3(1.0f / 2.4f)) * 1.055f - 0.055f;
	return select(lo, hi, c > float3(0.0031308f));
}

static inline float sampleAtlasNdc(constant PSG& G, depth2d<float> atlas, sampler samp, int cIdx, float3 ndc) {
	float2 localUv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
	float zRef = ndc.z + G.ShadowParams.x;
	if (localUv.x < 0.0f || localUv.x > 1.0f || localUv.y < 0.0f || localUv.y > 1.0f || zRef < 0.0f || zRef > 1.0f) return 1.0f;
	float qx = float(cIdx & 1) * 0.5f;
	float qy = float((cIdx >> 1) & 1) * 0.5f;
	float2 uv = float2(qx, qy) + clamp(localUv, float2(0.001f), float2(0.999f)) * 0.5f;
	float tx = G.ShadowParams.z;
	float s0 = atlas.sample_compare(samp, uv + float2(-tx, -tx), zRef);
	float s1 = atlas.sample_compare(samp, uv + float2( tx, -tx), zRef);
	float s2 = atlas.sample_compare(samp, uv + float2(-tx,  tx), zRef);
	float s3 = atlas.sample_compare(samp, uv + float2( tx,  tx), zRef);
	return (s0 + s1 + s2 + s3) * 0.25f;
}

static inline float sampleAtlasCascade(constant PSG& G, depth2d<float> atlas, sampler samp, int cIdx, float3 wp) {
	float4 lp = G.CascadeVP[cIdx] * float4(wp, 1.0f);
	return sampleAtlasNdc(G, atlas, samp, cIdx, lp.xyz / max(lp.w, 1e-6f));
}

static inline float sampleDynamicShadow(constant PSG& G, depth2d<float> dynTex, sampler samp, float3 wp) {
	float4 lp = G.DynamicVP * float4(wp, 1.0f);
	float3 ndc = lp.xyz / max(lp.w, 1e-6f);
	float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
	float zRef = ndc.z + G.ShadowParams.x;
	if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f || zRef < 0.0f || zRef > 1.0f) return 1.0f;
	float tx = G.ShadowParams.w;
	float s0 = dynTex.sample_compare(samp, clamp(uv + float2(-tx, -tx), float2(0.0f), float2(1.0f)), zRef);
	float s1 = dynTex.sample_compare(samp, clamp(uv + float2( tx, -tx), float2(0.0f), float2(1.0f)), zRef);
	float s2 = dynTex.sample_compare(samp, clamp(uv + float2(-tx,  tx), float2(0.0f), float2(1.0f)), zRef);
	float s3 = dynTex.sample_compare(samp, clamp(uv + float2( tx,  tx), float2(0.0f), float2(1.0f)), zRef);
	return (s0 + s1 + s2 + s3) * 0.25f;
}

fragment float4 ENTRY_NAME(
	VOut In [[stage_in]],
	constant PSG& G [[buffer(0)]],
	depth2d<float> ShadowAtlas [[texture(0)]],
	depth2d<float> DynShadow [[texture(1)]],
	sampler ShadowSamp [[sampler(0)]])
{
	float3 N = normalize(In.WorldNrm);
	float3 V = normalize(G.CamPosMode.xyz - In.WorldPos);
	float3 L = normalize(G.SunDirInt.xyz);
	float NdotL = max(dot(N, L), 0.0f);
	float NdotV = max(dot(N, V), 1e-4f);

	float3 albedo = In.BaseColorRough.rgb;
	float rough = clamp(In.BaseColorRough.a, 0.045f, 1.0f);
	float metal = clamp(In.ViewDepthMetal.y, 0.0f, 1.0f);
	float3 F0 = mix(float3(0.04f), albedo, metal);

	float3 direct = float3(0.0f);
	if (NdotL > 0.0f) {
		float3 wp = In.WorldPos + N * G.ShadowParams.y;
		float shadow = 1.0f;
		if (G.CamPosMode.w > 0.5f) {
			float4 lp0 = G.CascadeVP[0] * float4(wp, 1.0f);
			float3 ndc0 = lp0.xyz;
			float m = max(abs(ndc0.x), abs(ndc0.y));
			int scIdx = 3;
			float scale = 28.0f / 220.0f;
			if (m < 0.98f) { scIdx = 0; scale = 1.0f; }
			else if (m < 0.98f * (60.0f / 28.0f)) { scIdx = 1; scale = 28.0f / 60.0f; }
			else if (m < 0.98f * (120.0f / 28.0f)) { scIdx = 2; scale = 28.0f / 120.0f; }
			shadow = min(sampleAtlasNdc(G, ShadowAtlas, ShadowSamp, scIdx, float3(ndc0.xy * scale, ndc0.z)),
			             sampleDynamicShadow(G, DynShadow, ShadowSamp, wp));
		} else if (In.ViewDepthMetal.x < G.CascadeSplits.w) {
			int cIdx = 3;
			if (In.ViewDepthMetal.x < G.CascadeSplits.x) cIdx = 0;
			else if (In.ViewDepthMetal.x < G.CascadeSplits.y) cIdx = 1;
			else if (In.ViewDepthMetal.x < G.CascadeSplits.z) cIdx = 2;
			shadow = sampleAtlasCascade(G, ShadowAtlas, ShadowSamp, cIdx, wp);
		}

		if (shadow > 0.0f) {
			float3 H = normalize(V + L);
			float NdotH = max(dot(N, H), 0.0f);
			float VdotH = max(dot(V, H), 0.0f);

			float a = rough * rough;
			float a2 = a * a;
			float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
			float D = a2 / max(3.14159265f * denom * denom, 1e-6f);

			float k = rough + 1.0f;
			float k2 = (k * k) * 0.125f;
			float Gv = NdotV / (NdotV * (1.0f - k2) + k2);
			float Gl = NdotL / (NdotL * (1.0f - k2) + k2);
			float vis = (Gv * Gl) / max(4.0f * NdotV * NdotL, 1e-4f);

			float oneMinusVH = 1.0f - VdotH;
			float om2 = oneMinusVH * oneMinusVH;
			float3 F = F0 + (float3(1.0f) - F0) * (om2 * om2 * oneMinusVH);
			float3 kD = (float3(1.0f) - F) * (1.0f - metal);

			float3 sunRad = G.SunColor.rgb * G.SunDirInt.w;
			direct = (kD * albedo * 0.318309886f + D * vis * F) * sunRad * (NdotL * shadow);
		}
	}

	float3 ambRad = G.AmbColorInt.rgb * (G.AmbColorInt.w * 0.318309886f);
	float omV = 1.0f - NdotV;
	float omV2 = omV * omV;
	float3 F_amb = F0 + (max(float3(1.0f - rough), F0) - F0) * (omV2 * omV2 * omV);
	float3 ambient = (albedo * (1.0f - metal) * (float3(1.0f) - F_amb) + F_amb) * ambRad;
	float3 color = linearToSrgb(clamp(direct + ambient, float3(0.0f), float3(1.0f)));
	return float4(color, 1.0f);
}
)MSL";
}
