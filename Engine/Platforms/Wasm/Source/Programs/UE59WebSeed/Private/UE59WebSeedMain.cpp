// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Minimal real Unreal Engine 5.9 WebGPU PBR showcase running directly on UE 5.9 Core + ApplicationCore + RHI + RenderCore + WebGPURHI.

#include "CoreMinimal.h"
#include "RequiredProgramMainCPPInclude.h"
#include "DynamicRHI.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "RHIResourceUtils.h"
#include "RHIStaticStates.h"
#include "PipelineStateCache.h"
#include "RenderResource.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Modules/ModuleManager.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "HAL/PlatformTime.h"
#include "HAL/PlatformProcess.h"
#include "WebGPUShaderCode.h"
#include "WebGPURHI.h"
#if PLATFORM_WASM
#include "WasmStartup.h"
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#endif

IMPLEMENT_APPLICATION(UE59WebSeed, "UE59WebSeed");

namespace
{
	struct FPBRVertex
	{
		FVector3f Position;
		FVector3f Normal;
		FVector2f UV;
	};
	static_assert(sizeof(FPBRVertex) == 32);

	struct FMeshGPU
	{
		FBufferRHIRef VertexBuffer;
		FBufferRHIRef IndexBuffer;
		uint32 NumTriangles = 0;
	};

	struct FVSGlobals
	{
		FMatrix44f Model;
		FMatrix44f ViewProj;
		FMatrix44f NormalMat;
	};
	static_assert(sizeof(FVSGlobals) == 192);

	struct FPSGlobals
	{
		FVector4f CameraPosTime;      // xyz = camera world pos, w = time
		FVector4f BaseColorRough;     // rgb = linear albedo, a = roughness
		FVector4f MetalCoatModeAO;    // x = metallic, y = clearcoat, z = mode (0=object, 1=floor, 2=ring), w = ao
		FVector4f LightDir0;          // xyz = key light dir (to light), w = intensity
		FVector4f LightColor0;        // rgb = warm key color
		FVector4f LightDir1;          // xyz = rim light dir (to light), w = intensity
		FVector4f LightColor1;        // rgb = cool rim color
		FVector4f Sphere0;            // xyz = pos, w = radius
		FVector4f Sphere1;            // xyz = pos, w = radius
		FVector4f Sphere2;            // xyz = pos, w = radius
	};
	static_assert(sizeof(FPSGlobals) == 160);

	// Backdrop fullscreen triangle WGSL (smooth studio HDR dome + ACES filmic + vignette)
	const char* VSBackdropWGSL = R"WGSL(
struct Out {
	@builtin(position) Pos : vec4f,
	@location(0) Uv : vec2f,
};
@vertex fn main(@builtin(vertex_index) Id : u32) -> Out {
	var Pts = array<vec2f, 3>(vec2f(-1.0, -1.0), vec2f(3.0, -1.0), vec2f(-1.0, 3.0));
	var O : Out;
	O.Pos = vec4f(Pts[Id], 0.0, 1.0);
	O.Uv = Pts[Id] * 0.5 + 0.5;
	return O;
}
)WGSL";

	const char* PSBackdropWGSL = R"WGSL(
struct Globals {
	CameraPosTime : vec4f,
	BaseColorRough : vec4f,
	MetalCoatModeAO : vec4f,
	LightDir0 : vec4f,
	LightColor0 : vec4f,
	LightDir1 : vec4f,
	LightColor1 : vec4f,
	Sphere0 : vec4f,
	Sphere1 : vec4f,
	Sphere2 : vec4f,
};
@group(1) @binding(0) var<uniform> P : Globals;

fn ACESFilm(x : vec3f) -> vec3f {
	let a = 2.51;
	let b = 0.03;
	let c = 2.43;
	let d = 0.59;
	let e = 0.14;
	return clamp((x * (a * x + b)) / (x * (c * x + d) + e), vec3f(0.0), vec3f(1.0));
}

@fragment fn main(@location(0) Uv : vec2f) -> @location(0) vec4f {
	let p = Uv * 2.0 - 1.0;
	let radial = length(p * vec2f(0.95, 1.15));
	let gradY = clamp(Uv.y, 0.0, 1.0);
	let zenith = vec3f(0.015, 0.022, 0.042);
	let horizon = vec3f(0.048, 0.062, 0.098);
	let floorFog = vec3f(0.018, 0.020, 0.028);
	var col = mix(floorFog, mix(horizon, zenith, pow(gradY, 0.85)), smoothstep(0.0, 0.65, gradY));
	// Soft studio key/rim atmospheric halo behind centerpiece
	let centerGlow = exp(-radial * radial * 2.2) * vec3f(0.11, 0.085, 0.14);
	let warmHalo = exp(-dot(p - vec2f(-0.42, 0.35), p - vec2f(-0.42, 0.35)) * 2.6) * vec3f(0.10, 0.065, 0.035);
	let coolHalo = exp(-dot(p - vec2f(0.48, 0.25), p - vec2f(0.48, 0.25)) * 3.0) * vec3f(0.025, 0.08, 0.13);
	col = col + centerGlow + warmHalo + coolHalo;
	let vig = 1.0 - smoothstep(0.55, 1.45, radial) * 0.42;
	col = ACESFilm(col * vig * 1.15);
	col = pow(col, vec3f(1.0 / 2.2));
	return vec4f(col, 1.0);
}
)WGSL";

	// Full Cook-Torrance GGX PBR + Clearcoat + Studio Softbox IBL + Analytical Contact Shadows + ACES Filmic
	const char* VSPBRWGSL = R"WGSL(
struct VSGlobals {
	Model : mat4x4f,
	ViewProj : mat4x4f,
	NormalMat : mat4x4f,
};
@group(0) @binding(0) var<uniform> V : VSGlobals;

struct VSOut {
	@builtin(position) ClipPos : vec4f,
	@location(0) WorldPos : vec3f,
	@location(1) WorldNormal : vec3f,
	@location(2) Uv : vec2f,
};

@vertex fn main(
	@location(0) Pos : vec3f,
	@location(1) Normal : vec3f,
	@location(2) Uv : vec2f
) -> VSOut {
	var O : VSOut;
	let wp = V.Model * vec4f(Pos, 1.0);
	O.WorldPos = wp.xyz;
	O.ClipPos = V.ViewProj * wp;
	O.WorldNormal = normalize((V.NormalMat * vec4f(Normal, 0.0)).xyz);
	O.Uv = Uv;
	return O;
}
)WGSL";

	const char* PSPBRWGSL = R"WGSL(
struct PSGlobals {
	CameraPosTime : vec4f,
	BaseColorRough : vec4f,
	MetalCoatModeAO : vec4f,
	LightDir0 : vec4f,
	LightColor0 : vec4f,
	LightDir1 : vec4f,
	LightColor1 : vec4f,
	Sphere0 : vec4f,
	Sphere1 : vec4f,
	Sphere2 : vec4f,
};
@group(1) @binding(0) var<uniform> P : PSGlobals;

const PI : f32 = 3.14159265359;

fn D_GGX(NoH : f32, a : f32) -> f32 {
	let a2 = a * a;
	let d = (NoH * NoH) * (a2 - 1.0) + 1.0;
	return a2 / max(PI * d * d, 1e-5);
}

fn G_Smith(NoV : f32, NoL : f32, roughness : f32) -> f32 {
	let r = roughness + 1.0;
	let k = (r * r) * 0.125;
	let gv = NoV / (NoV * (1.0 - k) + k);
	let gl = NoL / (NoL * (1.0 - k) + k);
	return gv * gl;
}

fn F_Schlick(VoH : f32, F0 : vec3f) -> vec3f {
	let f = pow(clamp(1.0 - VoH, 0.0, 1.0), 5.0);
	return F0 + (vec3f(1.0) - F0) * f;
}

// Analytical studio softbox HDR environment (overhead softbox + warm left strip + cool right strip + dark floor bounce)
fn SampleStudioIBL(R : vec3f, rough : f32) -> vec3f {
	let up = clamp(R.y * 0.5 + 0.5, 0.0, 1.0);
	let skyBase = mix(vec3f(0.035, 0.04, 0.055), vec3f(0.11, 0.14, 0.21), smoothstep(0.35, 0.95, up));
	let sharp = mix(42.0, 2.2, rough * rough);
	// Overhead softbox
	let boxTop = pow(max(dot(R, normalize(vec3f(0.0, 0.96, 0.28))), 0.0), sharp) * vec3f(2.4, 2.45, 2.6);
	// Warm key strip light (left-front)
	let stripWarm = pow(max(dot(R, normalize(vec3f(-0.76, 0.48, 0.44))), 0.0), sharp * 0.75) * vec3f(3.2, 2.15, 1.35);
	// Cool cyan rim strip (right-back)
	let stripCool = pow(max(dot(R, normalize(vec3f(0.78, 0.36, -0.51))), 0.0), sharp * 0.85) * vec3f(0.75, 2.15, 3.2);
	// Warm horizon ring bounce
	let horizonBand = exp(-abs(R.y) * mix(9.0, 2.0, rough)) * vec3f(0.22, 0.25, 0.34);
	// Floor reflection darkening for lower hemisphere
	let lower = mix(vec3f(0.02, 0.024, 0.034), vec3f(1.0), smoothstep(-0.22, 0.18, R.y));
	return (skyBase + boxTop + stripWarm + stripCool + horizonBand) * lower;
}

fn EvalLight(N : vec3f, V : vec3f, L : vec3f, radiance : vec3f, albedo : vec3f, metallic : f32, rough : f32, coat : f32, F0 : vec3f) -> vec3f {
	let NoL = max(dot(N, L), 0.0);
	if (NoL <= 0.0) { return vec3f(0.0); }
	let NoV = max(dot(N, V), 1e-4);
	let H = normalize(V + L);
	let NoH = max(dot(N, H), 0.0);
	let VoH = max(dot(V, H), 0.0);
	let a = max(rough * rough, 0.002);
	let D = D_GGX(NoH, a);
	let G = G_Smith(NoV, NoL, rough);
	let F = F_Schlick(VoH, F0);
	let spec = (D * G * F) / max(4.0 * NoV * NoL, 1e-4);
	let kD = (vec3f(1.0) - F) * (1.0 - metallic);
	var outCol = (kD * albedo / PI + spec) * radiance * NoL;
	if (coat > 0.01) {
		let Dc = D_GGX(NoH, 0.012);
		let Gc = G_Smith(NoV, NoL, 0.08);
		let Fc = 0.04 + 0.96 * pow(1.0 - VoH, 5.0);
		outCol = outCol + vec3f(Dc * Gc * Fc / max(4.0 * NoV * NoL, 1e-4)) * radiance * NoL * coat * 0.65;
	}
	return outCol;
}

fn SphereShadow(wp : vec3f, sp : vec4f) -> f32 {
	let d = length(wp.xz - sp.xz);
	let h = max(sp.y - wp.y, 0.15);
	let r = sp.w * (1.15 + h * 0.35);
	return mix(0.28, 1.0, smoothstep(r * 0.25, r * 1.45, d));
}

fn ACESFilm(x : vec3f) -> vec3f {
	let a = 2.51;
	let b = 0.03;
	let c = 2.43;
	let d = 0.59;
	let e = 0.14;
	return clamp((x * (a * x + b)) / (x * (c * x + d) + e), vec3f(0.0), vec3f(1.0));
}

@fragment fn main(
	@location(0) WorldPos : vec3f,
	@location(1) WorldNormal : vec3f,
	@location(2) Uv : vec2f
) -> @location(0) vec4f {
	var N = normalize(WorldNormal);
	let V = normalize(P.CameraPosTime.xyz - WorldPos);
	let NoV = max(dot(N, V), 1e-4);

	var albedo = P.BaseColorRough.rgb;
	var rough = clamp(P.BaseColorRough.a, 0.04, 0.98);
	var metallic = P.MetalCoatModeAO.x;
	let coat = P.MetalCoatModeAO.y;
	let mode = P.MetalCoatModeAO.z;
	var ao = P.MetalCoatModeAO.w;
	var emissive = vec3f(0.0);

	if (mode > 0.5 && mode < 1.5) {
		// Studio obsidian floor with architectural radial/cartesian grid + analytical contact shadows + soft caustic reflection
		let r = length(WorldPos.xz);
		let fade = 1.0 - smoothstep(3.2, 6.2, r);
		let gx = abs(fract(WorldPos.x * 1.25 + 0.5) - 0.5);
		let gz = abs(fract(WorldPos.z * 1.25 + 0.5) - 0.5);
		let gridLine = 1.0 - smoothstep(0.014, 0.036, min(gx, gz));
		let ringDist = abs(fract(r * 0.65) - 0.5);
		let ringLine = (1.0 - smoothstep(0.012, 0.030, ringDist)) * smoothstep(0.8, 1.5, r);
		// Subtle brushed puddle/micro-roughness variation
		let ripple = sin(WorldPos.x * 2.1 + WorldPos.z * 1.7) * cos(WorldPos.x * 1.3 - WorldPos.z * 2.4);
		rough = clamp(0.14 + ripple * 0.07 + gridLine * 0.15, 0.08, 0.45);
		albedo = mix(vec3f(0.025, 0.030, 0.042), vec3f(0.12, 0.17, 0.26), (gridLine * 0.45 + ringLine * 0.65) * fade);
		metallic = mix(0.22, 0.55, gridLine * 0.5 * fade);
		// Analytical contact shadow from central torus knot + 3 orbiting spheres
		let heroShadow = mix(0.20, 1.0, smoothstep(0.55, 2.35, r));
		let s0 = SphereShadow(WorldPos, P.Sphere0);
		let s1 = SphereShadow(WorldPos, P.Sphere1);
		let s2 = SphereShadow(WorldPos, P.Sphere2);
		ao = ao * heroShadow * s0 * s1 * s2;
		// Subtle warm golden floor bounce from hero torus knot + colored sphere bounce
		let heroBounce = exp(-r * r * 0.42) * vec3f(0.18, 0.095, 0.045) * (0.4 + 0.6 * heroShadow);
		let b0 = exp(-dot(WorldPos.xz - P.Sphere0.xz, WorldPos.xz - P.Sphere0.xz) * 1.8) * vec3f(0.09, 0.10, 0.12);
		let b1 = exp(-dot(WorldPos.xz - P.Sphere1.xz, WorldPos.xz - P.Sphere1.xz) * 1.8) * vec3f(0.03, 0.09, 0.22);
		let b2 = exp(-dot(WorldPos.xz - P.Sphere2.xz, WorldPos.xz - P.Sphere2.xz) * 1.8) * vec3f(0.22, 0.05, 0.04);
		emissive = (heroBounce + b0 + b1 + b2) * fade + vec3f(0.04, 0.12, 0.20) * ringLine * fade * 0.35;
	} else if (mode > 1.5) {
		// Glowing accent pedestal ring
		emissive = vec3f(0.85, 0.52, 0.18) * 1.25;
	} else {
		// Subtle brushed anisotropic roughness detail on hero metallic sculpture
		let brush = sin(Uv.x * 160.0) * 0.025 + sin(Uv.y * 48.0) * 0.015;
		rough = clamp(rough + brush * metallic, 0.05, 0.92);
	}

	let F0 = mix(vec3f(0.04), albedo, metallic);
	var color = vec3f(0.0);

	// Key light (warm studio softbox)
	color = color + EvalLight(N, V, normalize(P.LightDir0.xyz), P.LightColor0.rgb * P.LightDir0.w, albedo, metallic, rough, coat, F0);
	// Rim light (cool cyan studio kicker)
	color = color + EvalLight(N, V, normalize(P.LightDir1.xyz), P.LightColor1.rgb * P.LightDir1.w, albedo, metallic, rough, coat, F0);
	// Soft fill light (under/front violet-blue fill)
	color = color + EvalLight(N, V, normalize(vec3f(0.15, 0.22, 0.96)), vec3f(0.22, 0.26, 0.40), albedo, metallic, rough, coat, F0);

	// Analytical IBL diffuse + specular
	let R = reflect(-V, N);
	let envSpec = SampleStudioIBL(R, rough);
	let envDiff = SampleStudioIBL(N, 0.92);
	let F_env = F_Schlick(NoV, F0);
	let specScale = mix(1.0, 0.28, rough * rough);
	let kD_env = (vec3f(1.0) - F_env) * (1.0 - metallic);
	color = color + (kD_env * albedo * envDiff * 0.55 + envSpec * F_env * specScale) * ao;

	if (coat > 0.01) {
		let Fc_env = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
		color = color + SampleStudioIBL(R, 0.06) * Fc_env * coat * 0.55 * ao;
	}

	color = color + emissive;

	// Distance fog fade on floor perimeter into studio backdrop
	if (mode > 0.5 && mode < 1.5) {
		let dist = length(WorldPos.xz);
		let fogAmt = smoothstep(3.0, 6.0, dist);
		let fogCol = vec3f(0.025, 0.032, 0.052);
		color = mix(color, fogCol, fogAmt);
	}

	color = ACESFilm(color * 1.08);
	color = pow(color, vec3f(1.0 / 2.2));
	return vec4f(color, 1.0);
}
)WGSL";

	FWebGPUShaderBinding MakeUniformBinding(uint8 Group, uint8 Binding, uint32 Bytes)
	{
		FWebGPUShaderBinding B;
		B.Group = Group;
		B.Binding = Binding;
		B.Kind = EWebGPUBindingKind::UniformBuffer;
		B.bPackedGlobals = 1;
		B.UniformSize = Bytes;
		return B;
	}

	template <typename TShaderRef>
	TShaderRef CompileWGSL(EWebGPUShaderStage Stage, const char* Wgsl, TArray<FWebGPUShaderBinding> Bindings = {}, TArray<FWebGPUVertexInput> Inputs = {})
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

	FMeshGPU UploadMesh(FRHICommandListImmediate& RHICmdList, const TCHAR* Name, const TArray<FPBRVertex>& Verts, const TArray<uint32>& Indices)
	{
		FMeshGPU Out;
		Out.VertexBuffer = UE::RHIResourceUtils::CreateVertexBufferFromArray(RHICmdList, Name, TConstArrayView<FPBRVertex>(Verts));
		Out.IndexBuffer = UE::RHIResourceUtils::CreateIndexBufferFromArray(RHICmdList, Name, TConstArrayView<uint32>(Indices));
		Out.NumTriangles = Indices.Num() / 3;
		return Out;
	}

	// Procedural (p=2, q=3) Torus Knot with analytic Frenet frame
	FMeshGPU BuildTorusKnot(FRHICommandListImmediate& RHICmdList, int32 TubularSegs, int32 RadialSegs, float Radius, float TubeRadius)
	{
		auto KnotPoint = [Radius](float t) -> FVector3f
		{
			const float p = 2.0f, q = 3.0f;
			const float cq = FMath::Cos(q * t);
			const float sq = FMath::Sin(q * t);
			const float cp = FMath::Cos(p * t);
			const float sp = FMath::Sin(p * t);
			const float r = Radius * (0.62f + 0.32f * cq);
			return FVector3f(r * cp, Radius * 0.42f * sq, r * sp);
		};

		TArray<FPBRVertex> Verts;
		TArray<uint32> Indices;
		Verts.Reserve((TubularSegs + 1) * (RadialSegs + 1));
		Indices.Reserve(TubularSegs * RadialSegs * 6);

		const float Eps = 0.001f;
		for (int32 i = 0; i <= TubularSegs; ++i)
		{
			const float u = float(i) / float(TubularSegs);
			const float t = u * 2.0f * UE_PI;
			const FVector3f P0 = KnotPoint(t);
			const FVector3f P1 = KnotPoint(t + Eps);
			const FVector3f T = (P1 - P0).GetSafeNormal();
			const FVector3f Up = (FMath::Abs(T.Y) < 0.95f) ? FVector3f(0, 1, 0) : FVector3f(1, 0, 0);
			const FVector3f B = FVector3f::CrossProduct(T, Up).GetSafeNormal();
			const FVector3f N = FVector3f::CrossProduct(B, T).GetSafeNormal();

			for (int32 j = 0; j <= RadialSegs; ++j)
			{
				const float v = float(j) / float(RadialSegs);
				const float phi = v * 2.0f * UE_PI;
				const float cp = FMath::Cos(phi);
				const float sp = FMath::Sin(phi);
				// Gentle fluted lobe cross-section for richer specular catchlights
				const float lobe = 1.0f + 0.08f * FMath::Cos(3.0f * phi + t * 4.0f);
				const FVector3f Radial = (N * cp + B * sp).GetSafeNormal();
				const FVector3f Pos = P0 + Radial * (TubeRadius * lobe);
				Verts.Add({ Pos, Radial, FVector2f(u * 4.0f, v) });
			}
		}

		const int32 Stride = RadialSegs + 1;
		for (int32 i = 0; i < TubularSegs; ++i)
		{
			for (int32 j = 0; j < RadialSegs; ++j)
			{
				const uint32 a = i * Stride + j;
				const uint32 b = (i + 1) * Stride + j;
				const uint32 c = (i + 1) * Stride + (j + 1);
				const uint32 d = i * Stride + (j + 1);
				Indices.Add(a); Indices.Add(b); Indices.Add(d);
				Indices.Add(b); Indices.Add(c); Indices.Add(d);
			}
		}
		return UploadMesh(RHICmdList, TEXT("TorusKnot"), Verts, Indices);
	}

	FMeshGPU BuildSphere(FRHICommandListImmediate& RHICmdList, int32 SegsX, int32 SegsY, float Radius)
	{
		TArray<FPBRVertex> Verts;
		TArray<uint32> Indices;
		Verts.Reserve((SegsY + 1) * (SegsX + 1));
		Indices.Reserve(SegsY * SegsX * 6);
		for (int32 y = 0; y <= SegsY; ++y)
		{
			const float v = float(y) / float(SegsY);
			const float theta = v * UE_PI;
			const float st = FMath::Sin(theta);
			const float ct = FMath::Cos(theta);
			for (int32 x = 0; x <= SegsX; ++x)
			{
				const float u = float(x) / float(SegsX);
				const float phi = u * 2.0f * UE_PI;
				const FVector3f N(st * FMath::Cos(phi), ct, st * FMath::Sin(phi));
				Verts.Add({ N * Radius, N, FVector2f(u, v) });
			}
		}
		const int32 Stride = SegsX + 1;
		for (int32 y = 0; y < SegsY; ++y)
		{
			for (int32 x = 0; x < SegsX; ++x)
			{
				const uint32 a = y * Stride + x;
				const uint32 b = (y + 1) * Stride + x;
				const uint32 c = (y + 1) * Stride + (x + 1);
				const uint32 d = y * Stride + (x + 1);
				Indices.Add(a); Indices.Add(b); Indices.Add(d);
				Indices.Add(b); Indices.Add(c); Indices.Add(d);
			}
		}
		return UploadMesh(RHICmdList, TEXT("Sphere"), Verts, Indices);
	}

	FMeshGPU BuildTorusRing(FRHICommandListImmediate& RHICmdList, int32 MajorSegs, int32 MinorSegs, float MajorR, float MinorR)
	{
		TArray<FPBRVertex> Verts;
		TArray<uint32> Indices;
		for (int32 i = 0; i <= MajorSegs; ++i)
		{
			const float u = float(i) / float(MajorSegs);
			const float th = u * 2.0f * UE_PI;
			const float cth = FMath::Cos(th), sth = FMath::Sin(th);
			for (int32 j = 0; j <= MinorSegs; ++j)
			{
				const float v = float(j) / float(MinorSegs);
				const float ph = v * 2.0f * UE_PI;
				const float cph = FMath::Cos(ph), sph = FMath::Sin(ph);
				const float r = MajorR + MinorR * cph;
				const FVector3f Pos(r * cth, MinorR * sph, r * sth);
				const FVector3f N(cph * cth, sph, cph * sth);
				Verts.Add({ Pos, N.GetSafeNormal(), FVector2f(u, v) });
			}
		}
		const int32 Stride = MinorSegs + 1;
		for (int32 i = 0; i < MajorSegs; ++i)
		{
			for (int32 j = 0; j < MinorSegs; ++j)
			{
				const uint32 a = i * Stride + j;
				const uint32 b = (i + 1) * Stride + j;
				const uint32 c = (i + 1) * Stride + (j + 1);
				const uint32 d = i * Stride + (j + 1);
				Indices.Add(a); Indices.Add(b); Indices.Add(d);
				Indices.Add(b); Indices.Add(c); Indices.Add(d);
			}
		}
		return UploadMesh(RHICmdList, TEXT("Ring"), Verts, Indices);
	}

	FMeshGPU BuildFloorDisc(FRHICommandListImmediate& RHICmdList, int32 Segs, float Radius, float YLevel)
	{
		TArray<FPBRVertex> Verts;
		TArray<uint32> Indices;
		Verts.Add({ FVector3f(0.0f, YLevel, 0.0f), FVector3f(0.0f, 1.0f, 0.0f), FVector2f(0.5f, 0.5f) });
		for (int32 i = 0; i <= Segs; ++i)
		{
			const float a = (float(i) / float(Segs)) * 2.0f * UE_PI;
			const float c = FMath::Cos(a), s = FMath::Sin(a);
			Verts.Add({ FVector3f(c * Radius, YLevel, s * Radius), FVector3f(0.0f, 1.0f, 0.0f), FVector2f(c * 0.5f + 0.5f, s * 0.5f + 0.5f) });
		}
		for (int32 i = 0; i < Segs; ++i)
		{
			Indices.Add(0);
			Indices.Add(1 + i);
			Indices.Add(2 + i);
		}
		return UploadMesh(RHICmdList, TEXT("Floor"), Verts, Indices);
	}

	// Column-major matrix helpers (stored in FMatrix44f so WGSL's mat4x4f * vec4f uses standard math)
	FMatrix44f MakeColumnMajor(const float Cols[16])
	{
		FMatrix44f M;
		FMemory::Memcpy(&M.M[0][0], Cols, sizeof(float) * 16);
		return M;
	}

	FMatrix44f MakeLookAtRH(const FVector3f& Eye, const FVector3f& Target, const FVector3f& Up)
	{
		const FVector3f F = (Target - Eye).GetSafeNormal();
		const FVector3f R = FVector3f::CrossProduct(F, Up).GetSafeNormal();
		const FVector3f U = FVector3f::CrossProduct(R, F);
		const float C[16] = {
			R.X, U.X, -F.X, 0.0f,
			R.Y, U.Y, -F.Y, 0.0f,
			R.Z, U.Z, -F.Z, 0.0f,
			-FVector3f::DotProduct(R, Eye), -FVector3f::DotProduct(U, Eye), FVector3f::DotProduct(F, Eye), 1.0f
		};
		return MakeColumnMajor(C);
	}

	// Right-handed Infinite Reversed-Z Perspective for WebGPU [0, 1] depth (near -> 1.0, inf -> 0.0)
	FMatrix44f MakePerspectiveInfiniteReversedZ(float FovYRad, float Aspect, float NearZ)
	{
		const float f = 1.0f / FMath::Tan(FovYRad * 0.5f);
		const float C[16] = {
			f / Aspect, 0.0f, 0.0f,  0.0f,
			0.0f,       f,    0.0f,  0.0f,
			0.0f,       0.0f, 0.0f, -1.0f,
			0.0f,       0.0f, NearZ, 0.0f
		};
		return MakeColumnMajor(C);
	}

	FMatrix44f MulColMajor(const FMatrix44f& A, const FMatrix44f& B)
	{
		const float* a = &A.M[0][0];
		const float* b = &B.M[0][0];
		float r[16] = {};
		for (int32 col = 0; col < 4; ++col)
		{
			for (int32 row = 0; row < 4; ++row)
			{
				r[col * 4 + row] =
					a[0 * 4 + row] * b[col * 4 + 0] +
					a[1 * 4 + row] * b[col * 4 + 1] +
					a[2 * 4 + row] * b[col * 4 + 2] +
					a[3 * 4 + row] * b[col * 4 + 3];
			}
		}
		return MakeColumnMajor(r);
	}

	FMatrix44f MakeTRSColMajor(const FVector3f& Pos, const FQuat4f& Rot, float Scale)
	{
		const FVector3f X = Rot.RotateVector(FVector3f(1, 0, 0)) * Scale;
		const FVector3f Y = Rot.RotateVector(FVector3f(0, 1, 0)) * Scale;
		const FVector3f Z = Rot.RotateVector(FVector3f(0, 0, 1)) * Scale;
		const float C[16] = {
			X.X, X.Y, X.Z, 0.0f,
			Y.X, Y.Y, Y.Z, 0.0f,
			Z.X, Z.Y, Z.Z, 0.0f,
			Pos.X, Pos.Y, Pos.Z, 1.0f
		};
		return MakeColumnMajor(C);
	}
}

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
#if PLATFORM_WASM
	emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
		[](void*) { FTaskTagScope::SetTagNone(); }, nullptr);
	FWasmStartup::MountFileSystems("UE59WebSeed");
#endif
	FTaskTagScope Scope(ETaskTag::EGameThread);
	if (int32 Ret = GEngineLoop.PreInit(ArgC, ArgV))
	{
		FPlatformMisc::LocalPrint(TEXT("UE59WEBSEED FAIL preinit"));
		return Ret;
	}

	FCommandLine::Append(TEXT(" -WebGPUSyncPipelines"));
	FGenericDataDrivenShaderPlatformInfo::Initialize();
	FWebGPUDynamicRHIModule& Module = FModuleManager::LoadModuleChecked<FWebGPUDynamicRHIModule>(TEXT("WebGPURHI"));
	if (!Module.IsSupported())
	{
		FPlatformMisc::LocalPrint(TEXT("UE59WEBSEED FAIL rhi-not-supported"));
		return 2;
	}

	GDynamicRHI = Module.CreateRHI(ERHIFeatureLevel::ES3_1);
	GDynamicRHI->Init();
	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
	RHICmdList.SetGPUMask(FRHIGPUMask::All());

	TArray<uint32> PixelFormatByteWidth;
	PixelFormatByteWidth.AddZeroed(PF_MAX);
	for (int32 Index = 0; Index < PF_MAX; ++Index)
	{
		PixelFormatByteWidth[Index] = GPixelFormats[Index].BlockBytes;
	}
	RHIPostInit(PixelFormatByteWidth);
	FRenderResource::InitPreRHIResources();

	// Compile real UE 5.9 RHI shaders via WebGPURHI
	FVertexShaderRHIRef VSBackdrop = CompileWGSL<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, VSBackdropWGSL);
	FPixelShaderRHIRef PSBackdrop = CompileWGSL<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, PSBackdropWGSL, { MakeUniformBinding(1, 0, sizeof(FPSGlobals)) });

	TArray<FWebGPUVertexInput> PBRInputs;
	PBRInputs.Add({ 0, 0, 3, 0 });
	PBRInputs.Add({ 1, 0, 3, 0 });
	PBRInputs.Add({ 2, 0, 2, 0 });
	FVertexShaderRHIRef VSPBR = CompileWGSL<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, VSPBRWGSL, { MakeUniformBinding(0, 0, sizeof(FVSGlobals)) }, PBRInputs);
	FPixelShaderRHIRef PSPBR = CompileWGSL<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, PSPBRWGSL, { MakeUniformBinding(1, 0, sizeof(FPSGlobals)) });

	FVertexDeclarationElementList EmptyElems;
	FVertexDeclarationRHIRef EmptyDecl = PipelineStateCache::GetOrCreateVertexDeclaration(EmptyElems);

	FVertexDeclarationElementList PBRElems;
	PBRElems.Add(FVertexElement(0, offsetof(FPBRVertex, Position), VET_Float3, 0, sizeof(FPBRVertex)));
	PBRElems.Add(FVertexElement(0, offsetof(FPBRVertex, Normal),   VET_Float3, 1, sizeof(FPBRVertex)));
	PBRElems.Add(FVertexElement(0, offsetof(FPBRVertex, UV),       VET_Float2, 2, sizeof(FPBRVertex)));
	FVertexDeclarationRHIRef PBRDecl = PipelineStateCache::GetOrCreateVertexDeclaration(PBRElems);

	// Procedural 3D PBR scene geometry uploaded to GPU buffers via UE RHI
	FMeshGPU KnotMesh = BuildTorusKnot(RHICmdList, 192, 36, 1.05f, 0.23f);
	FMeshGPU SphereMesh = BuildSphere(RHICmdList, 36, 20, 1.0f);
	FMeshGPU RingMesh = BuildTorusRing(RHICmdList, 96, 16, 1.65f, 0.028f);
	FMeshGPU FloorMesh = BuildFloorDisc(RHICmdList, 96, 6.2f, -1.42f);

	constexpr uint32 Width = 960;
	constexpr uint32 Height = 640;
	FViewportRHIRef Viewport = RHICreateViewport(nullptr, Width, Height, false, PF_B8G8R8A8);

	const FRHITextureCreateDesc DepthDesc = FRHITextureCreateDesc::Create2D(TEXT("SceneDepth"), Width, Height, PF_DepthStencil)
		.SetFlags(ETextureCreateFlags::DepthStencilTargetable)
		.SetClearValue(FClearValueBinding::DepthZero)
		.SetInitialState(ERHIAccess::DSVWrite);
	FTextureRHIRef DepthTex = RHICmdList.CreateTexture(DepthDesc);

	int32 MaxFrames = 0; // 0 = run continuously
	FParse::Value(FCommandLine::Get(), TEXT("frames="), MaxFrames);

	const FMatrix44f Proj = MakePerspectiveInfiniteReversedZ(FMath::DegreesToRadians(40.0f), float(Width) / float(Height), 0.1f);
	const double StartTime = FPlatformTime::Seconds();

	auto DrawMesh = [&](const FMeshGPU& Mesh, const FMatrix44f& Model, const FMatrix44f& NormalMat, const FMatrix44f& ViewProj, const FPSGlobals& PSData)
	{
		FVSGlobals VSData;
		VSData.Model = Model;
		VSData.ViewProj = ViewProj;
		VSData.NormalMat = NormalMat;

		FRHIBatchedShaderParameters& VSParams = RHICmdList.GetScratchShaderParameters();
		VSParams.SetShaderParameter(0, 0, sizeof(VSData), &VSData);
		RHICmdList.SetBatchedShaderParameters(VSPBR.GetReference(), VSParams);

		FRHIBatchedShaderParameters& PSParams = RHICmdList.GetScratchShaderParameters();
		PSParams.SetShaderParameter(0, 0, sizeof(PSData), &PSData);
		RHICmdList.SetBatchedShaderParameters(PSPBR.GetReference(), PSParams);

		RHICmdList.SetStreamSource(0, Mesh.VertexBuffer, 0);
		RHICmdList.DrawIndexedPrimitive(Mesh.IndexBuffer, 0, 0, 0, 0, Mesh.NumTriangles, 1);
	};

	uint64 Frame = 0;
	while (!IsEngineExitRequested() && (MaxFrames <= 0 || Frame < uint64(MaxFrames)))
	{
		const float Time = float(FPlatformTime::Seconds() - StartTime);
		const float CamAngle = 0.45f + Time * 0.22f;
		const FVector3f Eye(FMath::Sin(CamAngle) * 4.75f, 1.38f + 0.18f * FMath::Sin(Time * 0.55f), FMath::Cos(CamAngle) * 4.75f);
		const FVector3f Target(0.0f, -0.08f, 0.0f);
		const FMatrix44f View = MakeLookAtRH(Eye, Target, FVector3f(0, 1, 0));
		const FMatrix44f ViewProj = MulColMajor(Proj, View);

		// Orbiting showcase spheres
		const float Orbit0 = Time * 0.72f;
		const float Orbit1 = Orbit0 + 2.094395f;
		const float Orbit2 = Orbit0 + 4.188790f;
		const FVector3f S0Pos(FMath::Cos(Orbit0) * 2.15f, -0.62f + 0.22f * FMath::Sin(Time * 1.4f),        FMath::Sin(Orbit0) * 2.15f);
		const FVector3f S1Pos(FMath::Cos(Orbit1) * 2.25f, -0.48f + 0.26f * FMath::Sin(Time * 1.1f + 1.5f), FMath::Sin(Orbit1) * 2.25f);
		const FVector3f S2Pos(FMath::Cos(Orbit2) * 2.05f, -0.72f + 0.18f * FMath::Sin(Time * 1.6f + 3.0f), FMath::Sin(Orbit2) * 2.05f);

		FPSGlobals BasePS;
		BasePS.CameraPosTime = FVector4f(Eye.X, Eye.Y, Eye.Z, Time);
		BasePS.LightDir0 = FVector4f(-0.62f, 0.72f, 0.36f, 3.6f);
		BasePS.LightColor0 = FVector4f(1.00f, 0.86f, 0.68f, 1.0f);
		BasePS.LightDir1 = FVector4f(0.75f, 0.38f, -0.58f, 3.1f);
		BasePS.LightColor1 = FVector4f(0.32f, 0.78f, 1.00f, 1.0f);
		BasePS.Sphere0 = FVector4f(S0Pos.X, S0Pos.Y, S0Pos.Z, 0.34f);
		BasePS.Sphere1 = FVector4f(S1Pos.X, S1Pos.Y, S1Pos.Z, 0.38f);
		BasePS.Sphere2 = FVector4f(S2Pos.X, S2Pos.Y, S2Pos.Z, 0.30f);

		FTextureRHIRef BackBuffer = RHIGetViewportBackBuffer(Viewport);
		FRHIRenderPassInfo Pass(BackBuffer, ERenderTargetActions::Clear_Store, DepthTex, EDepthStencilTargetActions::ClearDepthStencil_DontStoreDepthStencil);
		RHICmdList.BeginRenderPass(Pass, TEXT("UE59WebSeedMain"));
		RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(Width), float(Height), 1.0f);

		// 1. Studio HDR backdrop (fullscreen triangle, depth off)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = EmptyDecl;
			Init.BoundShaderState.VertexShaderRHI = VSBackdrop;
			Init.BoundShaderState.PixelShaderRHI = PSBackdrop;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FRHIBatchedShaderParameters& PSParams = RHICmdList.GetScratchShaderParameters();
			PSParams.SetShaderParameter(0, 0, sizeof(BasePS), &BasePS);
			RHICmdList.SetBatchedShaderParameters(PSBackdrop.GetReference(), PSParams);
			RHICmdList.DrawPrimitive(0, 1, 1);
		}

		// 2. PBR 3D Geometry pass (Reversed-Z depth write/test)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = PBRDecl;
			Init.BoundShaderState.VertexShaderRHI = VSPBR;
			Init.BoundShaderState.PixelShaderRHI = PSPBR;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<true, CF_Greater>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			const FMatrix44f Identity = MakeTRSColMajor(FVector3f::ZeroVector, FQuat4f::Identity, 1.0f);

			// Studio obsidian floor
			FPSGlobals FloorPS = BasePS;
			FloorPS.BaseColorRough = FVector4f(0.03f, 0.035f, 0.048f, 0.16f);
			FloorPS.MetalCoatModeAO = FVector4f(0.25f, 0.35f, 1.0f, 1.0f);
			DrawMesh(FloorMesh, Identity, Identity, ViewProj, FloorPS);

			// Glowing gold pedestal accent ring
			const FMatrix44f RingModel = MakeTRSColMajor(FVector3f(0.0f, -1.39f, 0.0f), FQuat4f::Identity, 1.0f);
			FPSGlobals RingPS = BasePS;
			RingPS.BaseColorRough = FVector4f(0.95f, 0.68f, 0.32f, 0.18f);
			RingPS.MetalCoatModeAO = FVector4f(1.0f, 0.0f, 2.0f, 1.0f);
			DrawMesh(RingMesh, RingModel, Identity, ViewProj, RingPS);

			// Hero sculpture: brushed rose-gold / copper twisted torus knot
			const FQuat4f KnotRot = FQuat4f(FVector3f(0, 1, 0), Time * 0.55f) * FQuat4f(FVector3f(1, 0, 0), 0.35f + 0.15f * FMath::Sin(Time * 0.7f));
			const FVector3f KnotPos(0.0f, 0.18f + 0.12f * FMath::Sin(Time * 1.15f), 0.0f);
			const FMatrix44f KnotModel = MakeTRSColMajor(KnotPos, KnotRot, 1.0f);
			const FMatrix44f KnotNorm = MakeTRSColMajor(FVector3f::ZeroVector, KnotRot, 1.0f);
			FPSGlobals KnotPS = BasePS;
			KnotPS.BaseColorRough = FVector4f(0.96f, 0.64f, 0.42f, 0.18f);
			KnotPS.MetalCoatModeAO = FVector4f(0.96f, 0.45f, 0.0f, 1.0f);
			DrawMesh(KnotMesh, KnotModel, KnotNorm, ViewProj, KnotPS);

			// Orbiting sphere 0: Mirror Chrome
			FPSGlobals S0PS = BasePS;
			S0PS.BaseColorRough = FVector4f(0.94f, 0.96f, 0.98f, 0.06f);
			S0PS.MetalCoatModeAO = FVector4f(1.0f, 0.3f, 0.0f, 1.0f);
			DrawMesh(SphereMesh, MakeTRSColMajor(S0Pos, FQuat4f::Identity, 0.34f), Identity, ViewProj, S0PS);

			// Orbiting sphere 1: Deep Sapphire Ceramic with Clearcoat
			FPSGlobals S1PS = BasePS;
			S1PS.BaseColorRough = FVector4f(0.05f, 0.24f, 0.88f, 0.16f);
			S1PS.MetalCoatModeAO = FVector4f(0.15f, 1.0f, 0.0f, 1.0f);
			DrawMesh(SphereMesh, MakeTRSColMajor(S1Pos, FQuat4f::Identity, 0.38f), Identity, ViewProj, S1PS);

			// Orbiting sphere 2: Satin Vermilion Lacquer with Clearcoat
			FPSGlobals S2PS = BasePS;
			S2PS.BaseColorRough = FVector4f(0.92f, 0.16f, 0.12f, 0.20f);
			S2PS.MetalCoatModeAO = FVector4f(0.08f, 0.85f, 0.0f, 1.0f);
			DrawMesh(SphereMesh, MakeTRSColMajor(S2Pos, FQuat4f::Identity, 0.30f), Identity, ViewProj, S2PS);
		}

		RHICmdList.EndRenderPass();
		RHICmdList.EndDrawingViewport(Viewport, FRHIPresentArgs(Frame, true, false));

		if (Frame == 1)
		{
			FPlatformMisc::LocalPrint(TEXT("UE59WEBSEED READY"));
		}
		++Frame;
	}

	RHICmdList.SubmitAndBlockUntilGPUIdle();
#if PLATFORM_WASM
	FWasmStartup::ExitProcess(0);
#else
	return 0;
#endif
}
