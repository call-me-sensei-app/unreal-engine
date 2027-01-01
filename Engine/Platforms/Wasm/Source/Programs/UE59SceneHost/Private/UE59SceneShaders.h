// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Shared 16-byte-aligned shader parameter blocks and paired WGSL (WebGPURHI) / ESSL 300 (WebGL2RHI) shaders
// for the Floor 0 real Unreal Engine 5.9 RHI scene runtime.

#pragma once

#include "CoreMinimal.h"
#include "RHI.h"
#include "WebGPUShaderCode.h"
#include "WebGL2ShaderCode.h"

namespace UE59Scene
{
	static constexpr int32 MaxPointLights = 8;
	static constexpr int32 MaxSpotLights  = 4;
	static constexpr int32 MaxSkinBones   = 80;

	// Column-major 4x4 float matrix stored directly as 16 floats for identical WGSL / GLSL std140 layout
	struct alignas(16) FMat4Col
	{
		float M[16];
	};
	static_assert(sizeof(FMat4Col) == 64);

	struct alignas(16) FSkyPSGlobals
	{
		FVector4f CamFwdTan;       // xyz = camFwd, w = tanHalfFov
		FVector4f CamRightAspect;  // xyz = camRight, w = aspect
		FVector4f CamUpHdr;        // xyz = camUp, w = hdrMode (0 or 1)
		FVector4f Zenith;          // rgb = sky zenith
		FVector4f Horizon;         // rgb = sky horizon
	};
	static_assert(sizeof(FSkyPSGlobals) == 80);

	struct alignas(16) FBackdropVSGlobals
	{
		FMat4Col ViewProj;
		FVector4f CamPos;
	};
	static_assert(sizeof(FBackdropVSGlobals) == 80);

	struct alignas(16) FBackdropPSGlobals
	{
		FVector4f Params; // x = blendB, y = hasB, z = hdrMode, w = 0
	};
	static_assert(sizeof(FBackdropPSGlobals) == 16);

	struct alignas(16) FShadowVSGlobals
	{
		FMat4Col LightVP;
	};
	static_assert(sizeof(FShadowVSGlobals) == 64);

	struct alignas(16) FShadowSkinVSGlobals
	{
		FMat4Col LightVP;
		FVector4f Bones[MaxSkinBones * 3];
	};
	static_assert(sizeof(FShadowSkinVSGlobals) == 64 + 240 * 16);

	struct alignas(16) FShadowPSGlobals
	{
		FVector4f Params; // x = alphaTest, y = hasTex, z = 0, w = 0
	};
	static_assert(sizeof(FShadowPSGlobals) == 16);

	struct alignas(16) FSceneVSGlobals
	{
		FMat4Col ViewProj;
		FMat4Col LightVP;
	};
	static_assert(sizeof(FSceneVSGlobals) == 128);

	struct alignas(16) FSceneSkinVSGlobals
	{
		FMat4Col ViewProj;
		FMat4Col LightVP;
		FVector4f Bones[MaxSkinBones * 3];
	};
	static_assert(sizeof(FSceneSkinVSGlobals) == 128 + 240 * 16);

	struct alignas(16) FScenePSGlobals
	{
		FVector4f BaseColor;      // rgb = linear base color, a = opacity
		FVector4f UvXform;        // xy = uvOffset, zw = uvScale
		FVector4f PbrParams;      // x = roughness, y = metalness, z = alphaTest, w = normalScale
		FVector4f EmissiveParams; // rgb = emissiveColor, a = emissiveIntensity
		uint32 Flags0[4];         // x = matFlags, y = hasTex, z = texSrgb, w = hdrMode
		uint32 MapFlags[4];       // x = hasNormal, y = hasMR, z = hasEmissive, w = emissiveSrgb
		FVector4f CamPosTime;     // xyz = camPos, w = elapsedTime
		FVector4f SunDirShadow;   // xyz = sunDir, w = shadowTexel
		FVector4f SunColInt;      // rgb = sunColor, w = sunIntensity
		FVector4f AmbColInt;      // rgb = ambColor, w = ambIntensity
		FVector4f SkyColShadow;   // rgb = skyColor, w = hasShadows (0 or 1)
		FVector4f FogColorMode;   // rgb = fogColor, w = fogMode (0=off, 1=linear, 2=exp2)
		FVector4f FogParams;      // x = near, y = far, z = expDensity, w = texInvW (for packed alpha edge clamp)
		FVector4f ClipPlane;      // xyz = planeNormal, w = planeD
		FVector4f ReflParams;     // x = strength, y = invW, z = invH, w = reflActive
		FVector4f ReflTint;       // rgb = tint, w = hdrModeRefl
		FVector4f PtPosRange[MaxPointLights];
		FVector4f PtColInt[MaxPointLights];
		FVector4f SpPosRange[MaxSpotLights];
		FVector4f SpDirCosO[MaxSpotLights];
		FVector4f SpColInt[MaxSpotLights];
		FVector4f SpCosI;         // x,y,z,w = cosInner for spots 0..3
	};
	static_assert(sizeof(FScenePSGlobals) == 16 * (16 + 8 + 8 + 4 + 4 + 4 + 1));

	struct alignas(16) FVfxVSGlobals
	{
		FMat4Col ViewProj;
		FVector4f CamRight;
		FVector4f CamUp;
	};
	static_assert(sizeof(FVfxVSGlobals) == 96);

	struct alignas(16) FVfxPSGlobals
	{
		FVector4f Params; // x = mode (0=glow, 1=paper), yzw = 0
	};
	static_assert(sizeof(FVfxPSGlobals) == 16);

	struct alignas(16) FBloomDownPSGlobals
	{
		FVector4f Params; // xy = texel, z = first (0/1), w = threshold
	};
	static_assert(sizeof(FBloomDownPSGlobals) == 16);

	struct alignas(16) FBloomUpPSGlobals
	{
		FVector4f Params; // xy = texel, zw = 0
	};
	static_assert(sizeof(FBloomUpPSGlobals) == 16);

	struct alignas(16) FCompositePSGlobals
	{
		FVector4f Params; // x = bloomIntensity, yzw = 0
	};
	static_assert(sizeof(FCompositePSGlobals) == 16);

	// ==================================================================================================================
	// WGSL Shaders (WebGPURHI — [0, 1] clip Z, top-down UV (0,0)=top-left)
	// ==================================================================================================================

	static const char* kFullVS_WGSL = R"WGSL(
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) Uv : vec2f,
	@location(1) Ndc : vec2f,
};
@vertex fn main(@builtin(vertex_index) Id : u32) -> Out {
	var Pts = array<vec2f, 3>(vec2f(-1.0, -1.0), vec2f(3.0, -1.0), vec2f(-1.0, 3.0));
	let p = Pts[Id];
	var O : Out;
	O.Pos = vec4f(p.x, p.y, 0.9999, 1.0);
	O.Uv = vec2f(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
	O.Ndc = p;
	return O;
}
)WGSL";

	static const char* kSkyPS_WGSL = R"WGSL(
struct SkyG {
	CamFwdTan : vec4f,
	CamRightAspect : vec4f,
	CamUpHdr : vec4f,
	Zenith : vec4f,
	Horizon : vec4f,
};
@group(1) @binding(0) var<uniform> P : SkyG;

@fragment fn main(
	@builtin(position) FragPos : vec4f,
	@location(0) Uv : vec2f,
	@location(1) Ndc : vec2f
) -> @location(0) vec4f {
	let dir = normalize(P.CamFwdTan.xyz + Ndc.x * P.CamRightAspect.w * P.CamFwdTan.w * P.CamRightAspect.xyz + Ndc.y * P.CamFwdTan.w * P.CamUpHdr.xyz);
	let h = smoothstep(0.0, 0.6, dir.y);
	var col = mix(P.Horizon.rgb, P.Zenith.rgb, h);
	if (P.CamUpHdr.w > 0.5) {
		col = col * (col * (col * 0.305306011 + 0.682171111) + 0.012522878);
		return vec4f(max(col, vec3f(0.0)), P.Zenith.a);
	}
	let d = (fract(sin(dot(FragPos.xy, vec2f(12.9898, 78.233))) * 43758.5453) - 0.5) / 255.0;
	let outA = P.Zenith.a;
	return vec4f(clamp(col + d * outA, vec3f(0.0), vec3f(1.0)), outA);
}
)WGSL";

	static const char* kBackdropVS_WGSL = R"WGSL(
struct BdVS {
	ViewProj : mat4x4f,
	CamPos : vec4f,
};
@group(0) @binding(0) var<uniform> V : BdVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) Uv : vec2f,
};
@vertex fn main(@location(0) a_pos : vec3f, @location(2) a_uv : vec2f) -> Out {
	var O : Out;
	O.Uv = a_uv;
	O.Pos = V.ViewProj * vec4f(a_pos + V.CamPos.xyz, 1.0);
	return O;
}
)WGSL";

	static const char* kBackdropPS_WGSL = R"WGSL(
struct BdPS {
	Params : vec4f,
};
@group(1) @binding(0) var<uniform> P : BdPS;
@group(1) @binding(1) var u_texA : texture_2d<f32>;
@group(1) @binding(2) var u_sampA : sampler;
@group(1) @binding(3) var u_texB : texture_2d<f32>;
@group(1) @binding(4) var u_sampB : sampler;

@fragment fn main(@location(0) Uv : vec2f) -> @location(0) vec4f {
	var col = textureSample(u_texA, u_sampA, Uv).rgb;
	let colB = textureSample(u_texB, u_sampB, Uv).rgb;
	if (P.Params.y > 0.5 && P.Params.x > 0.001) {
		col = mix(col, colB, P.Params.x);
	}
	if (P.Params.z > 0.5) {
		col = col * (col * (col * 0.305306011 + 0.682171111) + 0.012522878);
	}
	let alpha = smoothstep(0.0, 0.12, Uv.y);
	return vec4f(col, alpha);
}
)WGSL";

	static const char* kShadowVS_WGSL = R"WGSL(
struct ShVS {
	LightVP : mat4x4f,
};
@group(0) @binding(0) var<uniform> V : ShVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) Uv : vec2f,
};
@vertex fn main(
	@location(0) a_pos : vec3f,
	@location(2) a_uv : vec2f,
	@location(3) a_m0 : vec4f,
	@location(4) a_m1 : vec4f,
	@location(5) a_m2 : vec4f,
	@location(6) a_m3 : vec4f
) -> Out {
	let M = mat4x4f(a_m0, a_m1, a_m2, a_m3);
	var O : Out;
	O.Uv = a_uv;
	O.Pos = V.LightVP * (M * vec4f(a_pos, 1.0));
	return O;
}
)WGSL";

	static const char* kShadowSkinVS_WGSL = R"WGSL(
struct ShSkinVS {
	LightVP : mat4x4f,
	Bones : array<vec4f, 240>,
};
@group(0) @binding(0) var<uniform> V : ShSkinVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) Uv : vec2f,
};
@vertex fn main(
	@location(0) a_pos : vec3f,
	@location(2) a_uv : vec2f,
	@location(3) a_m0 : vec4f,
	@location(4) a_m1 : vec4f,
	@location(5) a_m2 : vec4f,
	@location(6) a_m3 : vec4f,
	@location(8) a_joints : vec4<u32>,
	@location(9) a_weights : vec4f
) -> Out {
	var w = a_weights;
	let wsum = w.x + w.y + w.z + w.w;
	w = select(vec4f(1.0, 0.0, 0.0, 0.0), w / max(wsum, 1e-4), wsum > 1e-4);
	let j0 = min(a_joints.x, 79u) * 3u;
	let j1 = min(a_joints.y, 79u) * 3u;
	let j2 = min(a_joints.z, 79u) * 3u;
	let j3 = min(a_joints.w, 79u) * 3u;
	let r0 = w.x * V.Bones[j0]      + w.y * V.Bones[j1]      + w.z * V.Bones[j2]      + w.w * V.Bones[j3];
	let r1 = w.x * V.Bones[j0 + 1u] + w.y * V.Bones[j1 + 1u] + w.z * V.Bones[j2 + 1u] + w.w * V.Bones[j3 + 1u];
	let r2 = w.x * V.Bones[j0 + 2u] + w.y * V.Bones[j1 + 2u] + w.z * V.Bones[j2 + 2u] + w.w * V.Bones[j3 + 2u];
	let p = vec4f(a_pos, 1.0);
	let sp = vec3f(dot(r0, p), dot(r1, p), dot(r2, p));
	let M = mat4x4f(a_m0, a_m1, a_m2, a_m3);
	var O : Out;
	O.Uv = a_uv;
	O.Pos = V.LightVP * (M * vec4f(sp, 1.0));
	return O;
}
)WGSL";

	static const char* kShadowPS_WGSL = R"WGSL(
struct ShPS {
	Params : vec4f,
};
@group(1) @binding(0) var<uniform> P : ShPS;
@group(1) @binding(1) var u_albedo : texture_2d<f32>;
@group(1) @binding(2) var u_albedoSamp : sampler;

@fragment fn main(@location(0) Uv : vec2f) {
	let a = textureSample(u_albedo, u_albedoSamp, Uv).a;
	if (P.Params.x > 0.0 && P.Params.y > 0.5 && a < P.Params.x) {
		discard;
	}
}
)WGSL";

	static const char* kSceneVS_WGSL = R"WGSL(
struct ScVS {
	ViewProj : mat4x4f,
	LightVP : mat4x4f,
};
@group(0) @binding(0) var<uniform> V : ScVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNorm : vec3f,
	@location(2) Uv : vec2f,
	@location(3) InstColor : vec4f,
	@location(4) LightPos : vec4f,
};
@vertex fn main(
	@location(0) a_pos : vec3f,
	@location(1) a_norm : vec3f,
	@location(2) a_uv : vec2f,
	@location(3) a_m0 : vec4f,
	@location(4) a_m1 : vec4f,
	@location(5) a_m2 : vec4f,
	@location(6) a_m3 : vec4f,
	@location(7) a_instColor : vec4f
) -> Out {
	let M = mat4x4f(a_m0, a_m1, a_m2, a_m3);
	let wp = M * vec4f(a_pos, 1.0);
	var N3 = mat3x3f(
		cross(M[1].xyz, M[2].xyz),
		cross(M[2].xyz, M[0].xyz),
		cross(M[0].xyz, M[1].xyz)
	);
	if (dot(M[0].xyz, N3[0]) < 0.0) {
		N3 = mat3x3f(-N3[0], -N3[1], -N3[2]);
	}
	let wn = N3 * a_norm;
	let worldNorm = select(vec3f(0.0, 1.0, 0.0), normalize(wn), dot(wn, wn) > 1e-12);
	var O : Out;
	O.WorldPos = wp.xyz;
	O.WorldNorm = worldNorm;
	O.Uv = a_uv;
	O.InstColor = a_instColor;
	O.LightPos = V.LightVP * vec4f(wp.xyz + worldNorm * 0.025, 1.0);
	O.Pos = V.ViewProj * wp;
	return O;
}
)WGSL";

	static const char* kSceneVColorVS_WGSL = R"WGSL(
struct ScVS {
	ViewProj : mat4x4f,
	LightVP : mat4x4f,
};
@group(0) @binding(0) var<uniform> V : ScVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNorm : vec3f,
	@location(2) Uv : vec2f,
	@location(3) InstColor : vec4f,
	@location(4) LightPos : vec4f,
};
@vertex fn main(
	@location(0) a_pos : vec3f,
	@location(1) a_norm : vec3f,
	@location(2) a_uv : vec2f,
	@location(3) a_m0 : vec4f,
	@location(4) a_m1 : vec4f,
	@location(5) a_m2 : vec4f,
	@location(6) a_m3 : vec4f,
	@location(7) a_instColor : vec4f,
	@location(10) a_vcolor : vec4f
) -> Out {
	let M = mat4x4f(a_m0, a_m1, a_m2, a_m3);
	let wp = M * vec4f(a_pos, 1.0);
	var N3 = mat3x3f(
		cross(M[1].xyz, M[2].xyz),
		cross(M[2].xyz, M[0].xyz),
		cross(M[0].xyz, M[1].xyz)
	);
	if (dot(M[0].xyz, N3[0]) < 0.0) {
		N3 = mat3x3f(-N3[0], -N3[1], -N3[2]);
	}
	let wn = N3 * a_norm;
	let worldNorm = select(vec3f(0.0, 1.0, 0.0), normalize(wn), dot(wn, wn) > 1e-12);
	var O : Out;
	O.WorldPos = wp.xyz;
	O.WorldNorm = worldNorm;
	O.Uv = a_uv;
	O.InstColor = a_instColor * a_vcolor;
	O.LightPos = V.LightVP * vec4f(wp.xyz + worldNorm * 0.025, 1.0);
	O.Pos = V.ViewProj * wp;
	return O;
}
)WGSL";

	static const char* kSceneSkinVS_WGSL = R"WGSL(
struct ScSkinVS {
	ViewProj : mat4x4f,
	LightVP : mat4x4f,
	Bones : array<vec4f, 240>,
};
@group(0) @binding(0) var<uniform> V : ScSkinVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNorm : vec3f,
	@location(2) Uv : vec2f,
	@location(3) InstColor : vec4f,
	@location(4) LightPos : vec4f,
};
@vertex fn main(
	@location(0) a_pos : vec3f,
	@location(1) a_norm : vec3f,
	@location(2) a_uv : vec2f,
	@location(3) a_m0 : vec4f,
	@location(4) a_m1 : vec4f,
	@location(5) a_m2 : vec4f,
	@location(6) a_m3 : vec4f,
	@location(7) a_instColor : vec4f,
	@location(8) a_joints : vec4<u32>,
	@location(9) a_weights : vec4f
) -> Out {
	var w = a_weights;
	let wsum = w.x + w.y + w.z + w.w;
	w = select(vec4f(1.0, 0.0, 0.0, 0.0), w / max(wsum, 1e-4), wsum > 1e-4);
	let j0 = min(a_joints.x, 79u) * 3u;
	let j1 = min(a_joints.y, 79u) * 3u;
	let j2 = min(a_joints.z, 79u) * 3u;
	let j3 = min(a_joints.w, 79u) * 3u;
	let r0 = w.x * V.Bones[j0]      + w.y * V.Bones[j1]      + w.z * V.Bones[j2]      + w.w * V.Bones[j3];
	let r1 = w.x * V.Bones[j0 + 1u] + w.y * V.Bones[j1 + 1u] + w.z * V.Bones[j2 + 1u] + w.w * V.Bones[j3 + 1u];
	let r2 = w.x * V.Bones[j0 + 2u] + w.y * V.Bones[j1 + 2u] + w.z * V.Bones[j2 + 2u] + w.w * V.Bones[j3 + 2u];
	let p = vec4f(a_pos, 1.0);
	let sp = vec3f(dot(r0, p), dot(r1, p), dot(r2, p));
	let sn = vec3f(dot(r0.xyz, a_norm), dot(r1.xyz, a_norm), dot(r2.xyz, a_norm));
	let M = mat4x4f(a_m0, a_m1, a_m2, a_m3);
	let wp = M * vec4f(sp, 1.0);
	var N3 = mat3x3f(
		cross(M[1].xyz, M[2].xyz),
		cross(M[2].xyz, M[0].xyz),
		cross(M[0].xyz, M[1].xyz)
	);
	if (dot(M[0].xyz, N3[0]) < 0.0) {
		N3 = mat3x3f(-N3[0], -N3[1], -N3[2]);
	}
	let wn = N3 * sn;
	let worldNorm = select(vec3f(0.0, 1.0, 0.0), normalize(wn), dot(wn, wn) > 1e-12);
	var O : Out;
	O.WorldPos = wp.xyz;
	O.WorldNorm = worldNorm;
	O.Uv = a_uv;
	O.InstColor = a_instColor;
	O.LightPos = V.LightVP * vec4f(wp.xyz + worldNorm * 0.025, 1.0);
	O.Pos = V.ViewProj * wp;
	return O;
}
)WGSL";

	static const char* kSceneSkinVColorVS_WGSL = R"WGSL(
struct ScSkinVS {
	ViewProj : mat4x4f,
	LightVP : mat4x4f,
	Bones : array<vec4f, 240>,
};
@group(0) @binding(0) var<uniform> V : ScSkinVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNorm : vec3f,
	@location(2) Uv : vec2f,
	@location(3) InstColor : vec4f,
	@location(4) LightPos : vec4f,
};
@vertex fn main(
	@location(0) a_pos : vec3f,
	@location(1) a_norm : vec3f,
	@location(2) a_uv : vec2f,
	@location(3) a_m0 : vec4f,
	@location(4) a_m1 : vec4f,
	@location(5) a_m2 : vec4f,
	@location(6) a_m3 : vec4f,
	@location(7) a_instColor : vec4f,
	@location(8) a_joints : vec4<u32>,
	@location(9) a_weights : vec4f,
	@location(10) a_vcolor : vec4f
) -> Out {
	var w = a_weights;
	let wsum = w.x + w.y + w.z + w.w;
	w = select(vec4f(1.0, 0.0, 0.0, 0.0), w / max(wsum, 1e-4), wsum > 1e-4);
	let j0 = min(a_joints.x, 79u) * 3u;
	let j1 = min(a_joints.y, 79u) * 3u;
	let j2 = min(a_joints.z, 79u) * 3u;
	let j3 = min(a_joints.w, 79u) * 3u;
	let r0 = w.x * V.Bones[j0]      + w.y * V.Bones[j1]      + w.z * V.Bones[j2]      + w.w * V.Bones[j3];
	let r1 = w.x * V.Bones[j0 + 1u] + w.y * V.Bones[j1 + 1u] + w.z * V.Bones[j2 + 1u] + w.w * V.Bones[j3 + 1u];
	let r2 = w.x * V.Bones[j0 + 2u] + w.y * V.Bones[j1 + 2u] + w.z * V.Bones[j2 + 2u] + w.w * V.Bones[j3 + 2u];
	let p = vec4f(a_pos, 1.0);
	let sp = vec3f(dot(r0, p), dot(r1, p), dot(r2, p));
	let sn = vec3f(dot(r0.xyz, a_norm), dot(r1.xyz, a_norm), dot(r2.xyz, a_norm));
	let M = mat4x4f(a_m0, a_m1, a_m2, a_m3);
	let wp = M * vec4f(sp, 1.0);
	var N3 = mat3x3f(
		cross(M[1].xyz, M[2].xyz),
		cross(M[2].xyz, M[0].xyz),
		cross(M[0].xyz, M[1].xyz)
	);
	if (dot(M[0].xyz, N3[0]) < 0.0) {
		N3 = mat3x3f(-N3[0], -N3[1], -N3[2]);
	}
	let wn = N3 * sn;
	let worldNorm = select(vec3f(0.0, 1.0, 0.0), normalize(wn), dot(wn, wn) > 1e-12);
	var O : Out;
	O.WorldPos = wp.xyz;
	O.WorldNorm = worldNorm;
	O.Uv = a_uv;
	O.InstColor = a_instColor * a_vcolor;
	O.LightPos = V.LightVP * vec4f(wp.xyz + worldNorm * 0.025, 1.0);
	O.Pos = V.ViewProj * wp;
	return O;
}
)WGSL";

	static const char* kScenePS_WGSL = R"WGSL(
struct ScPS {
	BaseColor : vec4f,
	UvXform : vec4f,
	PbrParams : vec4f,
	EmissiveParams : vec4f,
	Flags0 : vec4<u32>,
	MapFlags : vec4<u32>,
	CamPosTime : vec4f,
	SunDirShadow : vec4f,
	SunColInt : vec4f,
	AmbColInt : vec4f,
	SkyColShadow : vec4f,
	FogColorMode : vec4f,
	FogParams : vec4f,
	ClipPlane : vec4f,
	ReflParams : vec4f,
	ReflTint : vec4f,
	PtPosRange : array<vec4f, 8>,
	PtColInt : array<vec4f, 8>,
	SpPosRange : array<vec4f, 4>,
	SpDirCosO : array<vec4f, 4>,
	SpColInt : array<vec4f, 4>,
	SpCosI : vec4f,
};
@group(1) @binding(0) var<uniform> P : ScPS;
@group(1) @binding(1) var u_albedo : texture_2d<f32>;
@group(1) @binding(2) var u_albedoSamp : sampler;
@group(1) @binding(3) var u_shadowMap : texture_depth_2d;
@group(1) @binding(4) var u_shadowSamp : sampler_comparison;
@group(1) @binding(5) var u_reflTex : texture_2d<f32>;
@group(1) @binding(6) var u_reflSamp : sampler;
@group(1) @binding(7) var u_normalMap : texture_2d<f32>;
@group(1) @binding(8) var u_normalSamp : sampler;
@group(1) @binding(9) var u_mrMap : texture_2d<f32>;
@group(1) @binding(10) var u_mrSamp : sampler;
@group(1) @binding(11) var u_emissiveMap : texture_2d<f32>;
@group(1) @binding(12) var u_emissiveSamp : sampler;

fn safeNorm(v : vec3f, fb : vec3f) -> vec3f {
	let d = dot(v, v);
	return select(fb, v * inverseSqrt(max(d, 1e-10)), d > 1e-10);
}
fn srgbToLinear(c : vec3f) -> vec3f {
	return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}
fn linearToSrgb(c : vec3f) -> vec3f {
	return pow(max(c, vec3f(0.0)), vec3f(1.0 / 2.2));
}
fn hash21(pIn : vec2f) -> f32 {
	var p = fract(pIn * vec2f(123.34, 456.21));
	p = p + dot(p, p + 45.32);
	return fract(p.x * p.y);
}
fn vnoise(p : vec2f) -> f32 {
	let i = floor(p);
	var f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	let a = hash21(i);
	let b = hash21(i + vec2f(1.0, 0.0));
	let c = hash21(i + vec2f(0.0, 1.0));
	let d = hash21(i + vec2f(1.0, 1.0));
	return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
fn fbm2(p : vec2f) -> f32 {
	var v = 0.55 * vnoise(p);
	v = v + 0.30 * vnoise(p * 2.13 + vec2f(17.1, 9.2));
	v = v + 0.15 * vnoise(p * 4.61 + vec2f(3.7, 29.4));
	return v;
}
fn sampleSunShadow(lp : vec4f, fragXY : vec2f) -> f32 {
	let invW = 1.0 / max(abs(lp.w), 1e-6);
	let sc = vec3f(lp.x * invW * 0.5 + 0.5, 0.5 - lp.y * invW * 0.5, lp.z * invW);
	let inBounds = (sc.x > 0.002 && sc.x < 0.998 && sc.y > 0.002 && sc.y < 0.998 && sc.z > 0.0 && sc.z < 1.0);
	let z = clamp(sc.z - 0.0005, 0.0, 1.0);
	let ang = fract(52.9829189 * fract(dot(fragXY, vec2f(0.06711056, 0.00583715)))) * 6.2831853;
	let ca = cos(ang);
	let sa = sin(ang);
	let rot = mat2x2f(ca, sa, -sa, ca);
	let r = P.SunDirShadow.w * 1.85;
	let kPoisson = array<vec2f, 8>(
		vec2f(-0.613,  0.617), vec2f( 0.170, -0.040),
		vec2f(-0.299,  0.791), vec2f( 0.645,  0.532),
		vec2f(-0.818, -0.130), vec2f( 0.366, -0.715),
		vec2f(-0.275, -0.627), vec2f( 0.854, -0.178)
	);
	var sum = 0.0;
	for (var i = 0; i < 8; i = i + 1) {
		let o = rot * kPoisson[i] * r;
		sum = sum + textureSampleCompareLevel(u_shadowMap, u_shadowSamp, clamp(sc.xy + o, vec2f(0.0), vec2f(1.0)), z);
	}
	return select(1.0, sum * 0.125, inBounds);
}

@fragment fn main(
	@builtin(position) FragPos : vec4f,
	@builtin(front_facing) FrontFacing : bool,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNorm : vec3f,
	@location(2) UvIn : vec2f,
	@location(3) InstColor : vec4f,
	@location(4) LightPos : vec4f
) -> @location(0) vec4f {
	let matFlags      = P.Flags0.x;
	let hasTex        = P.Flags0.y != 0u;
	let texSrgb       = P.Flags0.z != 0u;
	let hdrMode       = P.Flags0.w != 0u;
	let isAlphaCutout = (matFlags & 1u) != 0u;
	let isTranslucent = (matFlags & 2u) != 0u;
	let isDoubleSided = (matFlags & 4u) != 0u;
	let recvShadow    = (matFlags & 8u) != 0u;
	let isGroundLawn  = (matFlags & 16u) != 0u;
	let isUnlit       = (matFlags & 32u) != 0u;
	let isAdditive    = (matFlags & 64u) != 0u;
	let noTonemap     = (matFlags & 256u) != 0u;
	let isWater       = (matFlags & 512u) != 0u;
	let isPlanarRefl  = (matFlags & 2048u) != 0u;
	let isPackedAlpha = (matFlags & 4096u) != 0u;

	let uv = UvIn * P.UvXform.zw + P.UvXform.xy;
	let hx = max(P.FogParams.w, 1.0 / 2048.0);
	let cx = clamp(uv.x, hx, 1.0 - hx) * 0.5;
	let uvMain = select(uv, vec2f(cx, uv.y), isPackedAlpha);

	// Sample textures and derivatives in uniform control flow (WGSL uniformity requirement)
	let rawTex   = textureSample(u_albedo, u_albedoSamp, uvMain);
	let matteTex = textureSample(u_albedo, u_albedoSamp, vec2f(cx + 0.5, uv.y)).r;
	let emTexRaw = textureSample(u_emissiveMap, u_emissiveSamp, uv).rgb;
	let normTex  = textureSample(u_normalMap, u_normalSamp, uv).xyz;
	let mrTex    = textureSample(u_mrMap, u_mrSamp, uv).rgb;
	let dp1      = dpdx(WorldPos);
	let dp2      = dpdy(WorldPos);
	let duv1     = dpdx(uv);
	let duv2     = dpdy(uv);

	if (P.ClipPlane.w != 0.0 || dot(P.ClipPlane.xyz, P.ClipPlane.xyz) > 0.0) {
		if (dot(WorldPos, P.ClipPlane.xyz) + P.ClipPlane.w < 0.0) {
			discard;
		}
	}

	var texel = vec4f(1.0);
	if (hasTex) {
		if (isPackedAlpha) {
			texel = vec4f(rawTex.rgb, smoothstep(0.06, 0.94, matteTex));
		} else {
			texel = rawTex;
		}
	}

	let rawAlpha = texel.a * P.BaseColor.a * InstColor.a;
	if (isAlphaCutout && rawAlpha < P.PbrParams.z) {
		discard;
	}
	let outAlpha = select(1.0, clamp(rawAlpha, 0.0, 1.0), isTranslucent || isAdditive);

	var albedo = select(texel.rgb, srgbToLinear(texel.rgb), hasTex && texSrgb);
	albedo = albedo * (P.BaseColor.rgb * InstColor.rgb);

	if (isGroundLawn) {
		let macroN = fbm2(WorldPos.xz * 0.14);
		let midN   = fbm2(WorldPos.xz * 0.72 + vec2f(4.3, 1.9));
		let blade  = vnoise(WorldPos.xz * 6.5);
		let grassCool = vec3f(0.085, 0.165, 0.082);
		let grassWarm = vec3f(0.155, 0.255, 0.105);
		let grassTip  = vec3f(0.225, 0.315, 0.130);
		var g = mix(grassCool, grassWarm, smoothstep(0.22, 0.78, macroN * 0.7 + midN * 0.3));
		g = mix(g, grassTip, smoothstep(0.58, 0.92, blade) * 0.38);
		let dist = length(WorldPos.xz - P.CamPosTime.xz);
		let distFade = smoothstep(22.0, 68.0, dist);
		albedo = mix(g, mix(grassCool, grassWarm, 0.45), distFade * 0.55);
	}

	var emissiveTerm = P.EmissiveParams.rgb * P.EmissiveParams.w;
	if (P.MapFlags.z != 0u) {
		let emTex = select(emTexRaw, srgbToLinear(emTexRaw), P.MapFlags.w != 0u);
		emissiveTerm = emissiveTerm * emTex;
	}

	if (isUnlit) {
		var outC = albedo + emissiveTerm;
		if (P.FogColorMode.w > 0.5 && !noTonemap) {
			let fd = length(P.CamPosTime.xyz - WorldPos);
			let ff = select(
				1.0 - exp(-(fd * P.FogParams.z) * (fd * P.FogParams.z)),
				clamp((fd - P.FogParams.x) / max(P.FogParams.y - P.FogParams.x, 0.001), 0.0, 1.0),
				P.FogColorMode.w < 1.5
			);
			outC = select(mix(outC, P.FogColorMode.rgb, ff), outC * (1.0 - ff), isAdditive);
		}
		if (hdrMode) {
			if (noTonemap && !texSrgb) { outC = srgbToLinear(clamp(outC, vec3f(0.0), vec3f(1.0))); }
			return vec4f(max(outC, vec3f(0.0)), outAlpha);
		}
		let finalC = select(linearToSrgb(outC), clamp(outC, vec3f(0.0), vec3f(1.0)), noTonemap && !texSrgb);
		return vec4f(finalC, outAlpha);
	}

	var N = safeNorm(WorldNorm, vec3f(0.0, 1.0, 0.0));
	if ((isDoubleSided || isAlphaCutout || isTranslucent || isAdditive) && !FrontFacing) {
		N = -N;
	}
	if (P.MapFlags.x != 0u) {
		var mapN = normTex * 2.0 - 1.0;
		mapN = vec3f(mapN.xy * P.PbrParams.w, mapN.z);
		let dp2perp = cross(dp2, N);
		let dp1perp = cross(N, dp1);
		let T = dp2perp * duv1.x + dp1perp * duv2.x;
		let B = dp2perp * duv1.y + dp1perp * duv2.y;
		let invmax = max(dot(T, T), dot(B, B));
		if (invmax > 1e-10) {
			let s = inverseSqrt(invmax);
			N = safeNorm(mat3x3f(T * s, B * s, N) * mapN, N);
		}
	}

	let V = safeNorm(P.CamPosTime.xyz - WorldPos, vec3f(0.0, 0.0, 1.0));
	let L = safeNorm(P.SunDirShadow.xyz, vec3f(0.0, 1.0, 0.0));

	if (isWater) {
		let t = P.CamPosTime.w;
		let wp1 = WorldPos.xz * 1.45 + vec2f(t * 0.32, t * 0.18);
		let wp2 = WorldPos.xz * 2.35 - vec2f(t * 0.24, -t * 0.28);
		let h0 = fbm2(wp1);
		let h1 = fbm2(wp2);
		let caustic = smoothstep(0.60, 0.88, (h0 + h1) * 0.58);
		N = safeNorm(N + vec3f((h0 - 0.5) * 0.26, 0.0, (h1 - 0.5) * 0.26), vec3f(0.0, 1.0, 0.0));
		let fres = pow(1.0 - max(dot(N, V), 0.0), 3.0);
		albedo = mix(albedo, mix(albedo * 1.35, P.SkyColShadow.rgb, 0.55), fres * 0.55);
		albedo = albedo + P.SunColInt.rgb * caustic * 0.14;
	}

	let H = safeNorm(V + L, N);
	let NdotL = dot(N, L);
	let NdotV = max(dot(N, V), 0.001);
	let NdotH = max(dot(N, H), 0.0);

	var shadow = 1.0;
	if (recvShadow && P.SkyColShadow.w > 0.5) {
		shadow = mix(1.0, sampleSunShadow(LightPos, FragPos.xy), 0.78);
	}

	var rough = clamp(P.PbrParams.x, 0.08, 1.0);
	var metal = clamp(P.PbrParams.y, 0.0, 1.0);
	var ao = 1.0;
	if (P.MapFlags.y != 0u) {
		ao = clamp(mrTex.r, 0.0, 1.0);
		rough = clamp(rough * mrTex.g, 0.08, 1.0);
		metal = clamp(metal * mrTex.b, 0.0, 1.0);
	}

	let wrapDiffuse = clamp((NdotL + 0.12) / 1.12, 0.0, 1.0);
	let litTerm = smoothstep(0.0, 0.18, wrapDiffuse) * (0.28 + 0.72 * max(NdotL, 0.0));
	let directMask = litTerm * shadow;

	let a = rough * rough;
	let a2 = a * a;
	let dDen = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
	let specD = a2 / (3.14159265 * dDen * dDen + 1e-4);
	let F0 = mix(vec3f(0.04), albedo, metal);
	let F = F0 + (vec3f(1.0) - F0) * pow(1.0 - max(dot(H, V), 0.0), 5.0);
	let spec = (specD * 0.25) * F * max(NdotL, 0.0) * shadow * P.SunColInt.rgb * (P.SunColInt.w * 0.42);

	let diffAlbedo = albedo * (1.0 - metal * 0.75);
	let directSun = diffAlbedo * P.SunColInt.rgb * (P.SunColInt.w * 0.48) * directMask;

	let hemi = N.y * 0.5 + 0.5;
	let ambGround = P.AmbColInt.rgb * 0.48;
	let ambSky = mix(P.AmbColInt.rgb, P.SkyColShadow.rgb, 0.35);
	var ambient = diffAlbedo * mix(ambGround, ambSky, hemi) * (P.AmbColInt.w * 0.92 + 0.20) * ao;
	ambient = ambient + diffAlbedo * P.SkyColShadow.rgb * (1.0 - directMask) * 0.10 * ao;

	let rim = pow(1.0 - NdotV, 3.2) * (0.35 + 0.65 * max(dot(N, L) * 0.5 + 0.5, 0.0));
	let rimCol = mix(P.SkyColShadow.rgb, P.SunColInt.rgb, 0.65) * rim * (0.08 + 0.12 * (1.0 - rough)) * (P.SunColInt.w * 0.35);

	var lighting = directSun + spec + ambient + rimCol;

	for (var i = 0; i < 8; i = i + 1) {
		let intensity = P.PtColInt[i].w;
		if (intensity <= 0.001) { continue; }
		let toL = P.PtPosRange[i].xyz - WorldPos;
		let d2 = dot(toL, toL);
		let range = P.PtPosRange[i].w;
		if (d2 >= range * range) { continue; }
		let d = sqrt(d2);
		let pL = toL / max(d, 0.001);
		var att = clamp(1.0 - d / range, 0.0, 1.0);
		att = att * att / (1.0 + 0.25 * d2);
		lighting = lighting + diffAlbedo * P.PtColInt[i].rgb * (intensity * 0.22 * att * max(dot(N, pL), 0.0));
	}

	let cosIArr = array<f32, 4>(P.SpCosI.x, P.SpCosI.y, P.SpCosI.z, P.SpCosI.w);
	for (var i = 0; i < 4; i = i + 1) {
		let intensity = P.SpColInt[i].w;
		if (intensity <= 0.001) { continue; }
		let toL = P.SpPosRange[i].xyz - WorldPos;
		let d2 = dot(toL, toL);
		let range = P.SpPosRange[i].w;
		if (d2 >= range * range) { continue; }
		let d = sqrt(d2);
		let sL = toL / max(d, 0.001);
		let cone = dot(-sL, safeNorm(P.SpDirCosO[i].xyz, vec3f(0.0, -1.0, 0.0)));
		let spot = smoothstep(P.SpDirCosO[i].w, cosIArr[i], cone);
		if (spot <= 0.001) { continue; }
		var att = clamp(1.0 - d / range, 0.0, 1.0);
		att = att * att / (1.0 + 0.04 * d2);
		lighting = lighting + diffAlbedo * P.SpColInt[i].rgb * (intensity * 0.045 * att * spot * max(dot(N, sL), 0.0));
	}

	if (P.ReflParams.w > 0.5 && (isPlanarRefl || isWater)) {
		var ruv = FragPos.xy * P.ReflParams.yz;
		if (isWater) { ruv = ruv + N.xz * 0.025; }
		ruv = clamp(ruv, vec2f(0.002), vec2f(0.998));
		var reflCol = textureSampleLevel(u_reflTex, u_reflSamp, ruv, 0.0).rgb;
		if (!hdrMode) {
			reflCol = srgbToLinear(reflCol);
		}
		let rFres = clamp(0.18 + 0.82 * pow(1.0 - NdotV, 4.0), 0.0, 1.0);
		let rAmt = clamp(P.ReflParams.x * rFres * (1.0 - rough * 0.65), 0.0, 0.92);
		lighting = mix(lighting, reflCol * P.ReflTint.rgb, rAmt);
	}

	lighting = lighting + emissiveTerm;
	var col = lighting;
	if (!noTonemap) {
		col = lighting * 1.04;
		let luma = dot(col, vec3f(0.2126, 0.7152, 0.0722));
		col = mix(vec3f(luma), col, 1.06);
		col = col / (vec3f(1.0) + max(col - vec3f(0.88), vec3f(0.0)) * 0.55);
	}
	if (P.FogColorMode.w > 0.5) {
		let fd = length(P.CamPosTime.xyz - WorldPos);
		let ff = select(
			1.0 - exp(-(fd * P.FogParams.z) * (fd * P.FogParams.z)),
			clamp((fd - P.FogParams.x) / max(P.FogParams.y - P.FogParams.x, 0.001), 0.0, 1.0),
			P.FogColorMode.w < 1.5
		);
		col = select(mix(col, P.FogColorMode.rgb, ff), col * (1.0 - ff), isAdditive);
	}

	if (hdrMode) {
		return vec4f(max(col, vec3f(0.0)), outAlpha);
	}
	return vec4f(linearToSrgb(col), outAlpha);
}
)WGSL";

	static const char* kVfxVS_WGSL = R"WGSL(
struct VfxVS {
	ViewProj : mat4x4f,
	CamRight : vec4f,
	CamUp : vec4f,
};
@group(0) @binding(0) var<uniform> V : VfxVS;
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) Uv : vec2f,
	@location(1) Color : vec4f,
};
@vertex fn main(
	@location(0) a_corner : vec2f,
	@location(1) a_pos : vec3f,
	@location(2) a_sizeAngle : vec3f,
	@location(3) a_color : vec4f
) -> Out {
	let c = cos(a_sizeAngle.z);
	let s = sin(a_sizeAngle.z);
	let q = a_corner * a_sizeAngle.xy;
	let rq = vec2f(q.x * c - q.y * s, q.x * s + q.y * c);
	let wp = a_pos + V.CamRight.xyz * rq.x + V.CamUp.xyz * rq.y;
	var O : Out;
	O.Uv = a_corner * 2.0;
	O.Color = a_color;
	O.Pos = V.ViewProj * vec4f(wp, 1.0);
	return O;
}
)WGSL";

	static const char* kVfxPS_WGSL = R"WGSL(
struct VfxPS {
	Params : vec4f,
};
@group(1) @binding(0) var<uniform> P : VfxPS;
@fragment fn main(@location(0) Uv : vec2f, @location(1) Color : vec4f) -> @location(0) vec4f {
	if (P.Params.x < 0.5) {
		let r2 = dot(Uv, Uv);
		if (r2 > 1.0) { discard; }
		let g = exp(-r2 * 4.2) * (1.0 - r2);
		return vec4f(Color.rgb * g, g * Color.a);
	}
	let a = Color.a;
	if (a < 0.75) {
		let r2 = dot(Uv, Uv);
		if (r2 > 1.0) { discard; }
		let soft = (1.0 - r2) * (1.0 - r2);
		return vec4f(Color.rgb, soft * a);
	}
	return vec4f(Color.rgb, a);
}
)WGSL";

	static const char* kBloomDownPS_WGSL = R"WGSL(
struct BD {
	Params : vec4f,
};
@group(1) @binding(0) var<uniform> P : BD;
@group(1) @binding(1) var u_tex : texture_2d<f32>;
@group(1) @binding(2) var u_samp : sampler;

@fragment fn main(@location(0) Uv : vec2f, @location(1) Ndc : vec2f) -> @location(0) vec4f {
	let tx = P.Params.xy;
	var c = textureSample(u_tex, u_samp, Uv).rgb * 4.0;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f(-1.0, -1.0)).rgb;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 1.0, -1.0)).rgb;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f(-1.0,  1.0)).rgb;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 1.0,  1.0)).rgb;
	c = c * 0.125;
	if (P.Params.z > 0.5) {
		let br = max(c.r, max(c.g, c.b));
		let soft = clamp((br - P.Params.w) / 0.55, 0.0, 1.0);
		c = c * (soft * soft);
	}
	return vec4f(c, 1.0);
}
)WGSL";

	static const char* kBloomUpPS_WGSL = R"WGSL(
struct BU {
	Params : vec4f,
};
@group(1) @binding(0) var<uniform> P : BU;
@group(1) @binding(1) var u_tex : texture_2d<f32>;
@group(1) @binding(2) var u_samp : sampler;

@fragment fn main(@location(0) Uv : vec2f, @location(1) Ndc : vec2f) -> @location(0) vec4f {
	let tx = P.Params.xy;
	var c = textureSample(u_tex, u_samp, Uv + tx * vec2f(-1.0,  0.0)).rgb * 2.0;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 1.0,  0.0)).rgb * 2.0;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 0.0, -1.0)).rgb * 2.0;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 0.0,  1.0)).rgb * 2.0;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f(-1.0, -1.0)).rgb;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 1.0, -1.0)).rgb;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f(-1.0,  1.0)).rgb;
	c = c + textureSample(u_tex, u_samp, Uv + tx * vec2f( 1.0,  1.0)).rgb;
	return vec4f(c * (1.0 / 12.0), 1.0);
}
)WGSL";

	static const char* kCompositePS_WGSL = R"WGSL(
struct Comp {
	Params : vec4f,
};
@group(1) @binding(0) var<uniform> P : Comp;
@group(1) @binding(1) var u_scene : texture_2d<f32>;
@group(1) @binding(2) var u_sceneSamp : sampler;
@group(1) @binding(3) var u_bloom : texture_2d<f32>;
@group(1) @binding(4) var u_bloomSamp : sampler;

@fragment fn main(@location(0) Uv : vec2f, @location(1) Ndc : vec2f) -> @location(0) vec4f {
	let sc = textureSample(u_scene, u_sceneSamp, Uv);
	let bl = max(textureSample(u_bloom, u_bloomSamp, Uv).rgb * P.Params.x, vec3f(0.0));
	let a = clamp(sc.a, 0.0, 1.0);
	if (a > 0.999) {
		let col = pow(max(sc.rgb + bl, vec3f(0.0)), vec3f(1.0 / 2.2));
		return vec4f(clamp(col, vec3f(0.0), vec3f(1.0)), 1.0);
	}
	let straight = select(vec3f(0.0), max(sc.rgb / max(a, 1e-4), vec3f(0.0)), a > 1e-4);
	let srgbPremul = pow(straight, vec3f(1.0 / 2.2)) * a;
	let bloomSrgb = pow(bl, vec3f(1.0 / 2.2));
	return vec4f(clamp(srgbPremul + bloomSrgb, vec3f(0.0), vec3f(1.0)), a);
}
)WGSL";

	static const char* kMipGenPS_WGSL = R"WGSL(
@group(1) @binding(1) var u_tex : texture_2d<f32>;
@group(1) @binding(2) var u_samp : sampler;
@fragment fn main(@location(0) Uv : vec2f, @location(1) Ndc : vec2f) -> @location(0) vec4f {
	return textureSampleLevel(u_tex, u_samp, Uv, 0.0);
}
)WGSL";

	// ==================================================================================================================
	// ESSL 300 Shaders (WebGL2RHI — flips Y and remaps [0,1] Z -> [-1,1] in VS for 1:1 parity with WebGPURHI)
	// ==================================================================================================================

	static const char* kFullVS_GL2 = R"GLSL(#version 300 es
precision highp float;
out vec2 v_uv;
out vec2 v_ndc;
void main() {
	vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
	v_uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
	v_ndc = p;
	gl_Position = vec4(p.x, -p.y, 0.9998, 1.0);
}
)GLSL";

	static const char* kSkyPS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 CamFwdTan;
	vec4 CamRightAspect;
	vec4 CamUpHdr;
	vec4 Zenith;
	vec4 Horizon;
} P;
in vec2 v_uv;
in vec2 v_ndc;
out vec4 fragColor;
void main() {
	vec3 dir = normalize(P.CamFwdTan.xyz + v_ndc.x * P.CamRightAspect.w * P.CamFwdTan.w * P.CamRightAspect.xyz + v_ndc.y * P.CamFwdTan.w * P.CamUpHdr.xyz);
	float h = smoothstep(0.0, 0.6, dir.y);
	vec3 col = mix(P.Horizon.rgb, P.Zenith.rgb, h);
	if (P.CamUpHdr.w > 0.5) {
		col = col * (col * (col * 0.305306011 + 0.682171111) + 0.012522878);
		fragColor = vec4(max(col, vec3(0.0)), P.Zenith.a);
		return;
	}
	float d = (fract(sin(dot(gl_FragCoord.xy, vec2(12.9898, 78.233))) * 43758.5453) - 0.5) / 255.0;
	float outA = P.Zenith.a;
	fragColor = vec4(clamp(col + d * outA, 0.0, 1.0), outA);
}
)GLSL";

	static const char* kBackdropVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec2 a_uv;
layout(std140) uniform VSGlobals {
	mat4 ViewProj;
	vec4 CamPos;
} V;
out vec2 v_uv;
void main() {
	v_uv = a_uv;
	vec4 clip = V.ViewProj * vec4(a_pos + V.CamPos.xyz, 1.0);
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kBackdropPS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 Params;
} P;
uniform sampler2D u_texA;
uniform sampler2D u_texB;
in vec2 v_uv;
out vec4 fragColor;
void main() {
	vec3 col = texture(u_texA, v_uv).rgb;
	if (P.Params.y > 0.5 && P.Params.x > 0.001) {
		col = mix(col, texture(u_texB, v_uv).rgb, P.Params.x);
	}
	if (P.Params.z > 0.5) {
		col = col * (col * (col * 0.305306011 + 0.682171111) + 0.012522878);
	}
	float alpha = smoothstep(0.0, 0.12, v_uv.y);
	fragColor = vec4(col, alpha);
}
)GLSL";

	static const char* kShadowVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
layout(std140) uniform VSGlobals {
	mat4 LightVP;
} V;
out vec2 v_uv;
void main() {
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	v_uv = a_uv;
	vec4 clip = V.LightVP * (M * vec4(a_pos, 1.0));
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kShadowSkinVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
layout(location = 8) in uvec4 a_joints;
layout(location = 9) in vec4 a_weights;
layout(std140) uniform VSGlobals {
	mat4 LightVP;
	vec4 Bones[240];
} V;
out vec2 v_uv;
void main() {
	vec4 w = a_weights;
	float wsum = w.x + w.y + w.z + w.w;
	w = (wsum > 1e-4) ? (w / wsum) : vec4(1.0, 0.0, 0.0, 0.0);
	int j0 = min(int(a_joints.x), 79) * 3;
	int j1 = min(int(a_joints.y), 79) * 3;
	int j2 = min(int(a_joints.z), 79) * 3;
	int j3 = min(int(a_joints.w), 79) * 3;
	vec4 r0 = w.x * V.Bones[j0]     + w.y * V.Bones[j1]     + w.z * V.Bones[j2]     + w.w * V.Bones[j3];
	vec4 r1 = w.x * V.Bones[j0 + 1] + w.y * V.Bones[j1 + 1] + w.z * V.Bones[j2 + 1] + w.w * V.Bones[j3 + 1];
	vec4 r2 = w.x * V.Bones[j0 + 2] + w.y * V.Bones[j1 + 2] + w.z * V.Bones[j2 + 2] + w.w * V.Bones[j3 + 2];
	vec4 p = vec4(a_pos, 1.0);
	vec3 sp = vec3(dot(r0, p), dot(r1, p), dot(r2, p));
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	v_uv = a_uv;
	vec4 clip = V.LightVP * (M * vec4(sp, 1.0));
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kShadowPS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 Params;
} P;
uniform sampler2D u_albedo;
in vec2 v_uv;
void main() {
	if (P.Params.x > 0.0 && P.Params.y > 0.5) {
		if (texture(u_albedo, v_uv).a < P.Params.x) discard;
	}
}
)GLSL";

	static const char* kSceneVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
layout(location = 7) in vec4 a_instColor;
layout(std140) uniform VSGlobals {
	mat4 ViewProj;
	mat4 LightVP;
} V;
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
out vec4 v_instColor;
out vec4 v_lightPos;
void main() {
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	vec4 wp = M * vec4(a_pos, 1.0);
	v_worldPos = wp.xyz;
	mat3 N3 = mat3(cross(M[1].xyz, M[2].xyz), cross(M[2].xyz, M[0].xyz), cross(M[0].xyz, M[1].xyz));
	if (dot(M[0].xyz, N3[0]) < 0.0) N3 = -N3;
	vec3 wn = N3 * a_norm;
	v_worldNorm = (dot(wn, wn) > 1e-12) ? normalize(wn) : vec3(0.0, 1.0, 0.0);
	v_uv = a_uv;
	v_instColor = a_instColor;
	v_lightPos = V.LightVP * vec4(wp.xyz + v_worldNorm * 0.025, 1.0);
	vec4 clip = V.ViewProj * wp;
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kSceneVColorVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
layout(location = 7) in vec4 a_instColor;
layout(location = 10) in vec4 a_vcolor;
layout(std140) uniform VSGlobals {
	mat4 ViewProj;
	mat4 LightVP;
} V;
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
out vec4 v_instColor;
out vec4 v_lightPos;
void main() {
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	vec4 wp = M * vec4(a_pos, 1.0);
	v_worldPos = wp.xyz;
	mat3 N3 = mat3(cross(M[1].xyz, M[2].xyz), cross(M[2].xyz, M[0].xyz), cross(M[0].xyz, M[1].xyz));
	if (dot(M[0].xyz, N3[0]) < 0.0) N3 = -N3;
	vec3 wn = N3 * a_norm;
	v_worldNorm = (dot(wn, wn) > 1e-12) ? normalize(wn) : vec3(0.0, 1.0, 0.0);
	v_uv = a_uv;
	v_instColor = a_instColor * a_vcolor;
	v_lightPos = V.LightVP * vec4(wp.xyz + v_worldNorm * 0.025, 1.0);
	vec4 clip = V.ViewProj * wp;
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kSceneSkinVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
layout(location = 7) in vec4 a_instColor;
layout(location = 8) in uvec4 a_joints;
layout(location = 9) in vec4 a_weights;
layout(std140) uniform VSGlobals {
	mat4 ViewProj;
	mat4 LightVP;
	vec4 Bones[240];
} V;
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
out vec4 v_instColor;
out vec4 v_lightPos;
void main() {
	vec4 w = a_weights;
	float wsum = w.x + w.y + w.z + w.w;
	w = (wsum > 1e-4) ? (w / wsum) : vec4(1.0, 0.0, 0.0, 0.0);
	int j0 = min(int(a_joints.x), 79) * 3;
	int j1 = min(int(a_joints.y), 79) * 3;
	int j2 = min(int(a_joints.z), 79) * 3;
	int j3 = min(int(a_joints.w), 79) * 3;
	vec4 r0 = w.x * V.Bones[j0]     + w.y * V.Bones[j1]     + w.z * V.Bones[j2]     + w.w * V.Bones[j3];
	vec4 r1 = w.x * V.Bones[j0 + 1] + w.y * V.Bones[j1 + 1] + w.z * V.Bones[j2 + 1] + w.w * V.Bones[j3 + 1];
	vec4 r2 = w.x * V.Bones[j0 + 2] + w.y * V.Bones[j1 + 2] + w.z * V.Bones[j2 + 2] + w.w * V.Bones[j3 + 2];
	vec4 p = vec4(a_pos, 1.0);
	vec3 sp = vec3(dot(r0, p), dot(r1, p), dot(r2, p));
	vec3 sn = vec3(dot(r0.xyz, a_norm), dot(r1.xyz, a_norm), dot(r2.xyz, a_norm));
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	vec4 wp = M * vec4(sp, 1.0);
	v_worldPos = wp.xyz;
	mat3 N3 = mat3(cross(M[1].xyz, M[2].xyz), cross(M[2].xyz, M[0].xyz), cross(M[0].xyz, M[1].xyz));
	if (dot(M[0].xyz, N3[0]) < 0.0) N3 = -N3;
	vec3 wn = N3 * sn;
	v_worldNorm = (dot(wn, wn) > 1e-12) ? normalize(wn) : vec3(0.0, 1.0, 0.0);
	v_uv = a_uv;
	v_instColor = a_instColor;
	v_lightPos = V.LightVP * vec4(wp.xyz + v_worldNorm * 0.025, 1.0);
	vec4 clip = V.ViewProj * wp;
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kSceneSkinVColorVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_m0;
layout(location = 4) in vec4 a_m1;
layout(location = 5) in vec4 a_m2;
layout(location = 6) in vec4 a_m3;
layout(location = 7) in vec4 a_instColor;
layout(location = 8) in uvec4 a_joints;
layout(location = 9) in vec4 a_weights;
layout(location = 10) in vec4 a_vcolor;
layout(std140) uniform VSGlobals {
	mat4 ViewProj;
	mat4 LightVP;
	vec4 Bones[240];
} V;
out vec3 v_worldPos;
out vec3 v_worldNorm;
out vec2 v_uv;
out vec4 v_instColor;
out vec4 v_lightPos;
void main() {
	vec4 w = a_weights;
	float wsum = w.x + w.y + w.z + w.w;
	w = (wsum > 1e-4) ? (w / wsum) : vec4(1.0, 0.0, 0.0, 0.0);
	int j0 = min(int(a_joints.x), 79) * 3;
	int j1 = min(int(a_joints.y), 79) * 3;
	int j2 = min(int(a_joints.z), 79) * 3;
	int j3 = min(int(a_joints.w), 79) * 3;
	vec4 r0 = w.x * V.Bones[j0]     + w.y * V.Bones[j1]     + w.z * V.Bones[j2]     + w.w * V.Bones[j3];
	vec4 r1 = w.x * V.Bones[j0 + 1] + w.y * V.Bones[j1 + 1] + w.z * V.Bones[j2 + 1] + w.w * V.Bones[j3 + 1];
	vec4 r2 = w.x * V.Bones[j0 + 2] + w.y * V.Bones[j1 + 2] + w.z * V.Bones[j2 + 2] + w.w * V.Bones[j3 + 2];
	vec4 p = vec4(a_pos, 1.0);
	vec3 sp = vec3(dot(r0, p), dot(r1, p), dot(r2, p));
	vec3 sn = vec3(dot(r0.xyz, a_norm), dot(r1.xyz, a_norm), dot(r2.xyz, a_norm));
	mat4 M = mat4(a_m0, a_m1, a_m2, a_m3);
	vec4 wp = M * vec4(sp, 1.0);
	v_worldPos = wp.xyz;
	mat3 N3 = mat3(cross(M[1].xyz, M[2].xyz), cross(M[2].xyz, M[0].xyz), cross(M[0].xyz, M[1].xyz));
	if (dot(M[0].xyz, N3[0]) < 0.0) N3 = -N3;
	vec3 wn = N3 * sn;
	v_worldNorm = (dot(wn, wn) > 1e-12) ? normalize(wn) : vec3(0.0, 1.0, 0.0);
	v_uv = a_uv;
	v_instColor = a_instColor * a_vcolor;
	v_lightPos = V.LightVP * vec4(wp.xyz + v_worldNorm * 0.025, 1.0);
	vec4 clip = V.ViewProj * wp;
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kScenePS_GL2 = R"GLSL(#version 300 es
precision highp float;
precision highp sampler2D;
precision highp sampler2DShadow;

layout(std140) uniform PSGlobals {
	vec4 BaseColor;
	vec4 UvXform;
	vec4 PbrParams;
	vec4 EmissiveParams;
	uvec4 Flags0;
	uvec4 MapFlags;
	vec4 CamPosTime;
	vec4 SunDirShadow;
	vec4 SunColInt;
	vec4 AmbColInt;
	vec4 SkyColShadow;
	vec4 FogColorMode;
	vec4 FogParams;
	vec4 ClipPlane;
	vec4 ReflParams;
	vec4 ReflTint;
	vec4 PtPosRange[8];
	vec4 PtColInt[8];
	vec4 SpPosRange[4];
	vec4 SpDirCosO[4];
	vec4 SpColInt[4];
	vec4 SpCosI;
} P;

uniform sampler2D u_albedo;
uniform sampler2DShadow u_shadowMap;
uniform sampler2D u_reflTex;
uniform sampler2D u_normalMap;
uniform sampler2D u_mrMap;
uniform sampler2D u_emissiveMap;

in vec3 v_worldPos;
in vec3 v_worldNorm;
in vec2 v_uv;
in vec4 v_instColor;
in vec4 v_lightPos;
out vec4 fragColor;

vec3 safeNorm(vec3 v, vec3 fb) { float d = dot(v, v); return (d > 1e-10) ? (v * inversesqrt(d)) : fb; }
vec3 srgbToLinear(vec3 c) { return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878); }
vec3 linearToSrgb(vec3 c) { return pow(max(c, vec3(0.0)), vec3(1.0 / 2.2)); }
float hash21(vec2 p) { p = fract(p * vec2(123.34, 456.21)); p += dot(p, p + 45.32); return fract(p.x * p.y); }
float vnoise(vec2 p) {
	vec2 i = floor(p); vec2 f = fract(p); f = f * f * (3.0 - 2.0 * f);
	return mix(mix(hash21(i), hash21(i + vec2(1.0, 0.0)), f.x), mix(hash21(i + vec2(0.0, 1.0)), hash21(i + vec2(1.0, 1.0)), f.x), f.y);
}
float fbm2(vec2 p) { return 0.55 * vnoise(p) + 0.30 * vnoise(p * 2.13 + vec2(17.1, 9.2)) + 0.15 * vnoise(p * 4.61 + vec2(3.7, 29.4)); }

float sampleSunShadow(vec4 lp) {
	float invW = 1.0 / max(abs(lp.w), 1e-6);
	vec3 sc = vec3(lp.x * invW * 0.5 + 0.5, 0.5 - lp.y * invW * 0.5, lp.z * invW);
	if (sc.x <= 0.002 || sc.x >= 0.998 || sc.y <= 0.002 || sc.y >= 0.998 || sc.z <= 0.0 || sc.z >= 1.0) return 1.0;
	float z = clamp(sc.z - 0.0005, 0.0, 1.0);
	float ang = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) * 6.2831853;
	float ca = cos(ang), sa = sin(ang);
	mat2 rot = mat2(ca, -sa, sa, ca);
	float r = P.SunDirShadow.w * 1.85;
	float sum = 0.0;
	const vec2 kPoisson[8] = vec2[8](
		vec2(-0.613,  0.617), vec2( 0.170, -0.040),
		vec2(-0.299,  0.791), vec2( 0.645,  0.532),
		vec2(-0.818, -0.130), vec2( 0.366, -0.715),
		vec2(-0.275, -0.627), vec2( 0.854, -0.178)
	);
	for (int i = 0; i < 8; ++i) {
		vec2 o = rot * kPoisson[i] * r;
		sum += texture(u_shadowMap, vec3(clamp(sc.xy + o, vec2(0.0), vec2(1.0)), z));
	}
	return sum * 0.125;
}

void main() {
	if (P.ClipPlane.w != 0.0 || dot(P.ClipPlane.xyz, P.ClipPlane.xyz) > 0.0) {
		if (dot(v_worldPos, P.ClipPlane.xyz) + P.ClipPlane.w < 0.0) discard;
	}
	uint matFlags      = P.Flags0.x;
	bool hasTex        = P.Flags0.y != 0u;
	bool texSrgb       = P.Flags0.z != 0u;
	bool hdrMode       = P.Flags0.w != 0u;
	bool isAlphaCutout = (matFlags & 1u) != 0u;
	bool isTranslucent = (matFlags & 2u) != 0u;
	bool isDoubleSided = (matFlags & 4u) != 0u;
	bool recvShadow    = (matFlags & 8u) != 0u;
	bool isGroundLawn  = (matFlags & 16u) != 0u;
	bool isUnlit       = (matFlags & 32u) != 0u;
	bool isAdditive    = (matFlags & 64u) != 0u;
	bool noTonemap     = (matFlags & 256u) != 0u;
	bool isWater       = (matFlags & 512u) != 0u;
	bool isPlanarRefl  = (matFlags & 2048u) != 0u;
	bool isPackedAlpha = (matFlags & 4096u) != 0u;

	vec2 uv = v_uv * P.UvXform.zw + P.UvXform.xy;
	vec4 texel;
	if (!hasTex) {
		texel = vec4(1.0);
	} else if (isPackedAlpha) {
		float hx = max(P.FogParams.w, 1.0 / 2048.0);
		float cx = clamp(uv.x, hx, 1.0 - hx) * 0.5;
		vec3 pRgb = texture(u_albedo, vec2(cx, uv.y)).rgb;
		float pMatte = texture(u_albedo, vec2(cx + 0.5, uv.y)).r;
		texel = vec4(pRgb, smoothstep(0.06, 0.94, pMatte));
	} else {
		texel = texture(u_albedo, uv);
	}
	float rawAlpha = texel.a * P.BaseColor.a * v_instColor.a;
	if (isAlphaCutout && rawAlpha < P.PbrParams.z) discard;
	float outAlpha = (isTranslucent || isAdditive) ? clamp(rawAlpha, 0.0, 1.0) : 1.0;

	vec3 albedo = (hasTex && texSrgb) ? srgbToLinear(texel.rgb) : texel.rgb;
	albedo *= P.BaseColor.rgb * v_instColor.rgb;

	if (isGroundLawn) {
		float macroN = fbm2(v_worldPos.xz * 0.14);
		float midN   = fbm2(v_worldPos.xz * 0.72 + vec2(4.3, 1.9));
		float blade  = vnoise(v_worldPos.xz * 6.5);
		vec3 grassCool = vec3(0.085, 0.165, 0.082);
		vec3 grassWarm = vec3(0.155, 0.255, 0.105);
		vec3 grassTip  = vec3(0.225, 0.315, 0.130);
		vec3 g = mix(grassCool, grassWarm, smoothstep(0.22, 0.78, macroN * 0.7 + midN * 0.3));
		g = mix(g, grassTip, smoothstep(0.58, 0.92, blade) * 0.38);
		float dist = length(v_worldPos.xz - P.CamPosTime.xz);
		float distFade = smoothstep(22.0, 68.0, dist);
		albedo = mix(g, mix(grassCool, grassWarm, 0.45), distFade * 0.55);
	}

	vec3 emissiveTerm = P.EmissiveParams.rgb * P.EmissiveParams.w;
	if (P.MapFlags.z != 0u) {
		vec3 emTex = texture(u_emissiveMap, uv).rgb;
		if (P.MapFlags.w != 0u) emTex = srgbToLinear(emTex);
		emissiveTerm *= emTex;
	}

	if (isUnlit) {
		vec3 outC = albedo + emissiveTerm;
		if (P.FogColorMode.w > 0.5 && !noTonemap) {
			float fd = length(P.CamPosTime.xyz - v_worldPos);
			float ff = (P.FogColorMode.w < 1.5)
				? clamp((fd - P.FogParams.x) / max(P.FogParams.y - P.FogParams.x, 0.001), 0.0, 1.0)
				: (1.0 - exp(-(fd * P.FogParams.z) * (fd * P.FogParams.z)));
			outC = isAdditive ? (outC * (1.0 - ff)) : mix(outC, P.FogColorMode.rgb, ff);
		}
		if (hdrMode) {
			if (noTonemap && !texSrgb) outC = srgbToLinear(clamp(outC, 0.0, 1.0));
			fragColor = vec4(max(outC, vec3(0.0)), outAlpha);
		} else {
			fragColor = vec4((noTonemap && !texSrgb) ? clamp(outC, 0.0, 1.0) : linearToSrgb(outC), outAlpha);
		}
		return;
	}

	vec3 N = safeNorm(v_worldNorm, vec3(0.0, 1.0, 0.0));
	if ((isDoubleSided || isAlphaCutout || isTranslucent || isAdditive) && !gl_FrontFacing) N = -N;

	if (P.MapFlags.x != 0u) {
		vec3 mapN = texture(u_normalMap, uv).xyz * 2.0 - 1.0;
		mapN.xy *= P.PbrParams.w;
		vec3 dp1 = dFdx(v_worldPos);
		vec3 dp2 = dFdy(v_worldPos);
		vec2 duv1 = dFdx(uv);
		vec2 duv2 = dFdy(uv);
		vec3 dp2perp = cross(dp2, N);
		vec3 dp1perp = cross(N, dp1);
		vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
		vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
		float invmax = max(dot(T, T), dot(B, B));
		if (invmax > 1e-10) {
			float s = inversesqrt(invmax);
			N = safeNorm(mat3(T * s, B * s, N) * mapN, N);
		}
	}

	vec3 V = safeNorm(P.CamPosTime.xyz - v_worldPos, vec3(0.0, 0.0, 1.0));
	vec3 L = safeNorm(P.SunDirShadow.xyz, vec3(0.0, 1.0, 0.0));

	if (isWater) {
		float t = P.CamPosTime.w;
		vec2 wp1 = v_worldPos.xz * 1.45 + vec2(t * 0.32, t * 0.18);
		vec2 wp2 = v_worldPos.xz * 2.35 - vec2(t * 0.24, -t * 0.28);
		float h0 = fbm2(wp1);
		float h1 = fbm2(wp2);
		float caustic = smoothstep(0.60, 0.88, (h0 + h1) * 0.58);
		N = safeNorm(N + vec3((h0 - 0.5) * 0.26, 0.0, (h1 - 0.5) * 0.26), vec3(0.0, 1.0, 0.0));
		float fres = pow(1.0 - max(dot(N, V), 0.0), 3.0);
		albedo = mix(albedo, mix(albedo * 1.35, P.SkyColShadow.rgb, 0.55), fres * 0.55);
		albedo += P.SunColInt.rgb * caustic * 0.14;
	}

	vec3 H = safeNorm(V + L, N);
	float NdotL = dot(N, L);
	float NdotV = max(dot(N, V), 0.001);
	float NdotH = max(dot(N, H), 0.0);

	float shadow = 1.0;
	if (recvShadow && P.SkyColShadow.w > 0.5) {
		shadow = mix(1.0, sampleSunShadow(v_lightPos), 0.78);
	}

	float rough = clamp(P.PbrParams.x, 0.08, 1.0);
	float metal = clamp(P.PbrParams.y, 0.0, 1.0);
	float ao = 1.0;
	if (P.MapFlags.y != 0u) {
		vec3 mr = texture(u_mrMap, uv).rgb;
		ao = clamp(mr.r, 0.0, 1.0);
		rough = clamp(rough * mr.g, 0.08, 1.0);
		metal = clamp(metal * mr.b, 0.0, 1.0);
	}

	float wrapDiffuse = clamp((NdotL + 0.12) / 1.12, 0.0, 1.0);
	float litTerm = smoothstep(0.0, 0.18, wrapDiffuse) * (0.28 + 0.72 * max(NdotL, 0.0));
	float directMask = litTerm * shadow;

	float a = rough * rough;
	float a2 = a * a;
	float dDen = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
	float specD = a2 / (3.14159265 * dDen * dDen + 1e-4);
	vec3 F0 = mix(vec3(0.04), albedo, metal);
	vec3 F = F0 + (1.0 - F0) * pow(1.0 - max(dot(H, V), 0.0), 5.0);
	vec3 spec = (specD * 0.25) * F * max(NdotL, 0.0) * shadow * P.SunColInt.rgb * (P.SunColInt.w * 0.42);

	vec3 diffAlbedo = albedo * (1.0 - metal * 0.75);
	vec3 directSun = diffAlbedo * P.SunColInt.rgb * (P.SunColInt.w * 0.48) * directMask;

	float hemi = N.y * 0.5 + 0.5;
	vec3 ambGround = P.AmbColInt.rgb * 0.48;
	vec3 ambSky = mix(P.AmbColInt.rgb, P.SkyColShadow.rgb, 0.35);
	vec3 ambient = diffAlbedo * mix(ambGround, ambSky, hemi) * (P.AmbColInt.w * 0.92 + 0.20) * ao;
	ambient += diffAlbedo * P.SkyColShadow.rgb * (1.0 - directMask) * 0.10 * ao;

	float rim = pow(1.0 - NdotV, 3.2) * (0.35 + 0.65 * max(dot(N, L) * 0.5 + 0.5, 0.0));
	vec3 rimCol = mix(P.SkyColShadow.rgb, P.SunColInt.rgb, 0.65) * rim * (0.08 + 0.12 * (1.0 - rough)) * (P.SunColInt.w * 0.35);

	vec3 lighting = directSun + spec + ambient + rimCol;

	for (int i = 0; i < 8; ++i) {
		float intensity = P.PtColInt[i].w;
		if (intensity <= 0.001) continue;
		vec3 toL = P.PtPosRange[i].xyz - v_worldPos;
		float d2 = dot(toL, toL);
		float range = P.PtPosRange[i].w;
		if (d2 >= range * range) continue;
		float d = sqrt(d2);
		vec3 pL = toL / max(d, 0.001);
		float att = clamp(1.0 - d / range, 0.0, 1.0);
		att = att * att / (1.0 + 0.25 * d2);
		lighting += diffAlbedo * P.PtColInt[i].rgb * (intensity * 0.22 * att * max(dot(N, pL), 0.0));
	}

	float cosIArr[4] = float[4](P.SpCosI.x, P.SpCosI.y, P.SpCosI.z, P.SpCosI.w);
	for (int i = 0; i < 4; ++i) {
		float intensity = P.SpColInt[i].w;
		if (intensity <= 0.001) continue;
		vec3 toL = P.SpPosRange[i].xyz - v_worldPos;
		float d2 = dot(toL, toL);
		float range = P.SpPosRange[i].w;
		if (d2 >= range * range) continue;
		float d = sqrt(d2);
		vec3 sL = toL / max(d, 0.001);
		float cone = dot(-sL, safeNorm(P.SpDirCosO[i].xyz, vec3(0.0, -1.0, 0.0)));
		float spot = smoothstep(P.SpDirCosO[i].w, cosIArr[i], cone);
		if (spot <= 0.001) continue;
		float att = clamp(1.0 - d / range, 0.0, 1.0);
		att = att * att / (1.0 + 0.04 * d2);
		lighting += diffAlbedo * P.SpColInt[i].rgb * (intensity * 0.045 * att * spot * max(dot(N, sL), 0.0));
	}

	if (P.ReflParams.w > 0.5 && (isPlanarRefl || isWater)) {
		vec2 ruv = gl_FragCoord.xy * P.ReflParams.yz;
		if (isWater) ruv += N.xz * 0.025;
		ruv = clamp(ruv, vec2(0.002), vec2(0.998));
		vec3 reflCol = texture(u_reflTex, ruv).rgb;
		if (!hdrMode) reflCol = srgbToLinear(reflCol);
		float rFres = clamp(0.18 + 0.82 * pow(1.0 - NdotV, 4.0), 0.0, 1.0);
		float rAmt = clamp(P.ReflParams.x * rFres * (1.0 - rough * 0.65), 0.0, 0.92);
		lighting = mix(lighting, reflCol * P.ReflTint.rgb, rAmt);
	}

	lighting += emissiveTerm;
	vec3 col = lighting;
	if (!noTonemap) {
		col = lighting * 1.04;
		float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));
		col = mix(vec3(luma), col, 1.06);
		col = col / (1.0 + max(col - vec3(0.88), vec3(0.0)) * 0.55);
	}
	if (P.FogColorMode.w > 0.5) {
		float fd = length(P.CamPosTime.xyz - v_worldPos);
		float ff = (P.FogColorMode.w < 1.5)
			? clamp((fd - P.FogParams.x) / max(P.FogParams.y - P.FogParams.x, 0.001), 0.0, 1.0)
			: (1.0 - exp(-(fd * P.FogParams.z) * (fd * P.FogParams.z)));
		col = isAdditive ? (col * (1.0 - ff)) : mix(col, P.FogColorMode.rgb, ff);
	}
	if (hdrMode) {
		fragColor = vec4(max(col, vec3(0.0)), outAlpha);
	} else {
		fragColor = vec4(linearToSrgb(col), outAlpha);
	}
}
)GLSL";

	static const char* kVfxVS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec3 a_pos;
layout(location = 2) in vec3 a_sizeAngle;
layout(location = 3) in vec4 a_color;
layout(std140) uniform VSGlobals {
	mat4 ViewProj;
	vec4 CamRight;
	vec4 CamUp;
} V;
out vec2 v_uv;
out vec4 v_color;
void main() {
	float c = cos(a_sizeAngle.z), s = sin(a_sizeAngle.z);
	vec2 q = a_corner * a_sizeAngle.xy;
	vec2 rq = vec2(q.x * c - q.y * s, q.x * s + q.y * c);
	vec3 wp = a_pos + V.CamRight.xyz * rq.x + V.CamUp.xyz * rq.y;
	v_uv = a_corner * 2.0;
	v_color = a_color;
	vec4 clip = V.ViewProj * vec4(wp, 1.0);
	gl_Position = vec4(clip.x, -clip.y, clip.z * 2.0 - clip.w, clip.w);
}
)GLSL";

	static const char* kVfxPS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 Params;
} P;
in vec2 v_uv;
in vec4 v_color;
out vec4 fragColor;
void main() {
	if (P.Params.x < 0.5) {
		float r2 = dot(v_uv, v_uv);
		if (r2 > 1.0) discard;
		float g = exp(-r2 * 4.2) * (1.0 - r2);
		fragColor = vec4(v_color.rgb * g, g * v_color.a);
	} else {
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
}
)GLSL";

	static const char* kBloomDownPS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 Params;
} P;
uniform sampler2D u_tex;
in vec2 v_uv;
in vec2 v_ndc;
out vec4 fragColor;
void main() {
	vec2 tx = P.Params.xy;
	vec3 c = texture(u_tex, v_uv).rgb * 4.0;
	c += texture(u_tex, v_uv + tx * vec2(-1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + tx * vec2( 1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + tx * vec2(-1.0,  1.0)).rgb;
	c += texture(u_tex, v_uv + tx * vec2( 1.0,  1.0)).rgb;
	c *= 0.125;
	if (P.Params.z > 0.5) {
		float br = max(c.r, max(c.g, c.b));
		float soft = clamp((br - P.Params.w) / 0.55, 0.0, 1.0);
		c *= soft * soft;
	}
	fragColor = vec4(c, 1.0);
}
)GLSL";

	static const char* kBloomUpPS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 Params;
} P;
uniform sampler2D u_tex;
in vec2 v_uv;
in vec2 v_ndc;
out vec4 fragColor;
void main() {
	vec2 tx = P.Params.xy;
	vec3 c = texture(u_tex, v_uv + tx * vec2(-1.0,  0.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + tx * vec2( 1.0,  0.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + tx * vec2( 0.0, -1.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + tx * vec2( 0.0,  1.0)).rgb * 2.0;
	c += texture(u_tex, v_uv + tx * vec2(-1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + tx * vec2( 1.0, -1.0)).rgb;
	c += texture(u_tex, v_uv + tx * vec2(-1.0,  1.0)).rgb;
	c += texture(u_tex, v_uv + tx * vec2( 1.0,  1.0)).rgb;
	fragColor = vec4(c * (1.0 / 12.0), 1.0);
}
)GLSL";

	static const char* kCompositePS_GL2 = R"GLSL(#version 300 es
precision highp float;
layout(std140) uniform PSGlobals {
	vec4 Params;
} P;
uniform sampler2D u_scene;
uniform sampler2D u_bloom;
in vec2 v_uv;
in vec2 v_ndc;
out vec4 fragColor;
void main() {
	vec4 sc = texture(u_scene, v_uv);
	vec3 bl = max(texture(u_bloom, v_uv).rgb * P.Params.x, vec3(0.0));
	float a = clamp(sc.a, 0.0, 1.0);
	if (a > 0.999) {
		vec3 col = pow(max(sc.rgb + bl, vec3(0.0)), vec3(1.0 / 2.2));
		fragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
	} else {
		vec3 straight = (a > 1e-4) ? max(sc.rgb / a, vec3(0.0)) : vec3(0.0);
		vec3 srgbPremul = pow(straight, vec3(1.0 / 2.2)) * a;
		vec3 bloomSrgb = pow(bl, vec3(1.0 / 2.2));
		fragColor = vec4(clamp(srgbPremul + bloomSrgb, 0.0, 1.0), a);
	}
}
)GLSL";

	// ==================================================================================================================
	// Shader Container Builders (WebGPURHI & WebGL2RHI)
	// ==================================================================================================================

	inline FWebGPUShaderBinding MakeWgpuUniform(uint8 Group, uint8 Binding, uint32 Bytes)
	{
		FWebGPUShaderBinding B;
		B.Group = Group;
		B.Binding = Binding;
		B.Kind = EWebGPUBindingKind::UniformBuffer;
		B.bPackedGlobals = 1;
		B.UniformSize = Bytes;
		return B;
	}

	inline FWebGPUShaderBinding MakeWgpuTex(uint8 Group, uint8 Binding, uint16 UEIndex, EWebGPUSampleType SampleType = EWebGPUSampleType::Float)
	{
		FWebGPUShaderBinding B;
		B.Group = Group;
		B.Binding = Binding;
		B.Kind = EWebGPUBindingKind::SampledTexture;
		B.Dimension = EWebGPUTextureDim::D2;
		B.SampleType = SampleType;
		B.UEIndex = UEIndex;
		return B;
	}

	inline FWebGPUShaderBinding MakeWgpuSamp(uint8 Group, uint8 Binding, uint16 UEIndex, bool bComparison = false)
	{
		FWebGPUShaderBinding B;
		B.Group = Group;
		B.Binding = Binding;
		B.Kind = bComparison ? EWebGPUBindingKind::ComparisonSampler : EWebGPUBindingKind::Sampler;
		B.UEIndex = UEIndex;
		return B;
	}

	struct FGL2BindingSpec
	{
		const ANSICHAR* Name;
		EWebGL2BindingKind Kind;
		uint8 bPackedGlobals;
		EWebGL2SampleType SampleType;
		uint16 UEIndex;
		uint16 SamplerUEIndex;
		uint32 UniformSize;
	};

	template <typename TShaderRef>
	inline TShaderRef CompileWgpuShader(EWebGPUShaderStage Stage, const char* Wgsl, TConstArrayView<FWebGPUShaderBinding> Bindings, TConstArrayView<FWebGPUVertexInput> Inputs)
	{
		TArray<uint8> Code = WebGPUWriteShaderCode(Stage, Bindings, Inputs, FAnsiStringView("main"), FAnsiStringView(Wgsl));
		const int32 OptionalDataSize = sizeof(int32);
		Code.Append(reinterpret_cast<const uint8*>(&OptionalDataSize), sizeof(OptionalDataSize));
		const FRHICreateShaderDesc Desc(Code);
		TShaderRef Shader;
		if constexpr (std::is_same_v<TShaderRef, FVertexShaderRHIRef>)
		{
			Shader = RHICreateVertexShader(Desc);
		}
		else
		{
			Shader = RHICreatePixelShader(Desc);
		}
		if (Shader)
		{
			Shader->SetHash(FShaderHash(FXxHash64::HashBuffer(Code.GetData(), Code.Num())));
		}
		return Shader;
	}

	template <typename TShaderRef>
	inline TShaderRef CompileGL2Shader(EWebGL2ShaderStage Stage, const char* Glsl, TConstArrayView<FGL2BindingSpec> Specs, TConstArrayView<FWebGL2VertexInput> Inputs)
	{
		TArray<FWebGL2ShaderBinding> Bindings;
		TArray<ANSICHAR> Names;
		Bindings.Reserve(Specs.Num());
		for (const FGL2BindingSpec& S : Specs)
		{
			FWebGL2ShaderBinding B;
			B.Kind = S.Kind;
			B.bPackedGlobals = S.bPackedGlobals;
			B.TextureDim = EWebGL2TextureDim::D2;
			B.SampleType = S.SampleType;
			B.UEIndex = S.UEIndex;
			B.SamplerUEIndex = S.SamplerUEIndex;
			B.NameOffset = uint16(Names.Num());
			B.UniformSize = S.UniformSize;
			const int32 Len = FCStringAnsi::Strlen(S.Name);
			Names.Append(S.Name, Len + 1);
			Bindings.Add(B);
		}
		TArray<uint8> Code = WebGL2WriteShaderCode(Stage, false, Bindings, Inputs, Names, FAnsiStringView(Glsl));
		const int32 OptionalDataSize = sizeof(int32);
		Code.Append(reinterpret_cast<const uint8*>(&OptionalDataSize), sizeof(OptionalDataSize));
		const FRHICreateShaderDesc Desc(Code);
		TShaderRef Shader;
		if constexpr (std::is_same_v<TShaderRef, FVertexShaderRHIRef>)
		{
			Shader = RHICreateVertexShader(Desc);
		}
		else
		{
			Shader = RHICreatePixelShader(Desc);
		}
		if (Shader)
		{
			Shader->SetHash(FShaderHash(FXxHash64::HashBuffer(Code.GetData(), Code.Num())));
		}
		return Shader;
	}
}
