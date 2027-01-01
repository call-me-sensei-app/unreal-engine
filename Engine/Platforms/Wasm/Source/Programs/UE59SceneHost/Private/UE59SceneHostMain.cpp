// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Floor 0 Real Unreal Engine 5.9 RHI/RenderCore Scene Host (Core + ApplicationCore + RHI + RenderCore + WebGPURHI + WebGL2RHI).
// Implements the full game scene renderer strictly via UE 5.9 FRHICommandList / FDynamicRHI with automatic WebGPU -> WebGL2 fallback,
// zero pthreads/SharedArrayBuffer/COOP/COEP, zero WasmFS, and zero direct WebGL/WebGPU driver calls outside UE's RHI modules.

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
#include "HAL/PlatformTime.h"
#include "WebGPURHI.h"
#include "WebGL2RHI.h"
#include "UE59SceneShaders.h"

#if PLATFORM_WASM
#include <emscripten/emscripten.h>
#include <emscripten/em_js.h>
#endif

IMPLEMENT_APPLICATION(UE59SceneHost, "UE59SceneHost");

using namespace UE59Scene;

namespace
{
	static constexpr int32 UE59_SCENE_ABI_VERSION = 2;
	static constexpr int32 UE59_BACKEND_NONE   = 0;
	static constexpr int32 UE59_BACKEND_WEBGL2 = 1;
	static constexpr int32 UE59_BACKEND_WEBGPU = 2;

	static constexpr uint32 UE59_FEAT_BIT_SHADOWS      = 1u << 0;
	static constexpr uint32 UE59_FEAT_BIT_BLOOM        = 1u << 1;
	static constexpr uint32 UE59_FEAT_BIT_MOTES        = 1u << 2;
	static constexpr uint32 UE59_FEAT_BIT_EMBED_BRIDGE = 1u << 3;
	static constexpr uint32 UE59_FEAT_BIT_SKINNING     = 1u << 4;
	static constexpr uint32 UE59_FEAT_BIT_PLANAR_REFL  = 1u << 5;
	static constexpr uint32 UE59_FEAT_BIT_LOD          = 1u << 6;

	static constexpr uint32 UE59_TEX_SRGB    = 1u << 0;
	static constexpr uint32 UE59_TEX_REPEAT  = 1u << 1;
	static constexpr uint32 UE59_TEX_MIPMAP  = 1u << 2;
	static constexpr uint32 UE59_TEX_FLIP_Y  = 1u << 3;
	static constexpr uint32 UE59_TEX_NEAREST = 1u << 4;

	static constexpr uint32 UE59_MAT_ALPHA_CUTOUT   = 1u << 0;
	static constexpr uint32 UE59_MAT_TRANSLUCENT    = 1u << 1;
	static constexpr uint32 UE59_MAT_DOUBLE_SIDED   = 1u << 2;
	static constexpr uint32 UE59_MAT_RECEIVE_SHADOW = 1u << 3;
	static constexpr uint32 UE59_MAT_UNLIT          = 1u << 5;
	static constexpr uint32 UE59_MAT_ADDITIVE       = 1u << 6;
	static constexpr uint32 UE59_MAT_NO_DEPTH_WRITE = 1u << 7;
	static constexpr uint32 UE59_MAT_FRONT_CULL     = 1u << 10;
	static constexpr uint32 UE59_MAT_PLANAR_REFL    = 1u << 11;

	static constexpr uint32 UE59_INST_VISIBLE     = 1u << 0;
	static constexpr uint32 UE59_INST_CAST_SHADOW = 1u << 1;

	static constexpr int32 MaxHardSlots = 65536;
	static constexpr int32 MaxLodLevels = 4;

#pragma pack(push, 1)
	struct FSceneVert
	{
		float px, py, pz;
		float nx, ny, nz;
		float u, v;
	};
	static_assert(sizeof(FSceneVert) == 32);

	struct FSkinnedVert
	{
		float px, py, pz;
		float nx, ny, nz;
		float u, v;
		uint8 joints[4];
		uint8 weights[4];
	};
	static_assert(sizeof(FSkinnedVert) == 40);

	struct FVfxBillboard
	{
		float px, py, pz;
		float sizeX, sizeY;
		float angle;
		float r, g, b, a;
	};
	static_assert(sizeof(FVfxBillboard) == 40);
#pragma pack(pop)

	struct FInstanceGpu
	{
		float M[16];
		float Color[4];
	};
	static_assert(sizeof(FInstanceGpu) == 80);

	struct FMeshLod
	{
		FBufferRHIRef VB;
		FBufferRHIRef IB;
		FBufferRHIRef ColorVB;
		int32 VertCount = 0;
		int32 IndexCount = 0;
		bool bIsU32 = false;
		bool bDynamicVerts = false;
		bool bValid = false;
	};

	struct FMeshSlot
	{
		FMeshLod Lods[MaxLodLevels];
		float LodDistSq[3] = { 25.0f * 25.0f, 60.0f * 60.0f, 120.0f * 120.0f };
		bool bSkinned = false;
		bool bValid = false;
	};

	struct FTexSlot
	{
		FTextureRHIRef Tex;
		int32 Width = 0;
		int32 Height = 0;
		int32 NumMips = 1;
		uint32 Flags = 0;
		bool bValid = false;
	};

	struct FMatSlot
	{
		int32 TexSlot = -1;
		int32 NormalTexSlot = -1;
		int32 MrTexSlot = -1;
		int32 EmissiveTexSlot = -1;
		float NormalScale = 1.0f;
		uint32 Flags = UE59_MAT_RECEIVE_SHADOW;
		float Base[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		float UvXform[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
		float Roughness = 0.7f;
		float Metalness = 0.0f;
		float Emissive[3] = { 0.0f, 0.0f, 0.0f };
		float EmissiveIntensity = 0.0f;
		float AlphaTest = 0.0f;
		int32 RenderOrder = 0;
		bool bValid = false;
	};

	struct FInstanceSlot
	{
		int32 MeshSlot = -1;
		int32 MatSlot = -1;
		uint32 Flags = 0;
		float Mat[16] = {};
		float Color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		int32 SkinSlot = -1;
		bool bUsed = false;
	};

	struct FBatchKey
	{
		int32 MeshSlot = 0;
		int32 LodLevel = 0;
		int32 MatSlot = 0;
		int32 Offset = 0;
		int32 Count = 0;
		int32 SkinSlot = -1;
		bool bNegDet = false;
		bool bHasVColor = false;
	};

	struct FSkinPalette
	{
		FVector4f Rows[MaxSkinBones * 3];
		int32 BoneCount = 1;
	};

	struct FPointLightData { float Pos[3] = {}; float Range = 0.0f; float Col[3] = {}; float Intensity = 0.0f; };
	struct FSpotLightData  { float Pos[3] = {}; float Range = 0.0f; float Dir[3] = { 0.0f, -1.0f, 0.0f }; float CosOuter = 0.0f; float Col[3] = {}; float Intensity = 0.0f; float CosInner = 0.5f; };

	// Column-major math helpers (Z in [0, 1] for both WebGPU and WebGL2-remapped shaders)
	static inline FVector3f SafeNorm3(const FVector3f& V, const FVector3f& Fallback = FVector3f(0.0f, 1.0f, 0.0f))
	{
		const float L2 = V.SizeSquared();
		return (L2 > 1e-12f) ? (V * FMath::InvSqrt(L2)) : Fallback;
	}

	static FMat4Col M4Ident()
	{
		FMat4Col R = {};
		R.M[0] = R.M[5] = R.M[10] = R.M[15] = 1.0f;
		return R;
	}

	static FMat4Col M4Mul(const FMat4Col& A, const FMat4Col& B)
	{
		FMat4Col R = {};
		for (int32 c = 0; c < 4; ++c)
		{
			for (int32 r = 0; r < 4; ++r)
			{
				R.M[c * 4 + r] =
					A.M[0 * 4 + r] * B.M[c * 4 + 0] +
					A.M[1 * 4 + r] * B.M[c * 4 + 1] +
					A.M[2 * 4 + r] * B.M[c * 4 + 2] +
					A.M[3 * 4 + r] * B.M[c * 4 + 3];
			}
		}
		return R;
	}

	static FMat4Col M4LookAt(const FVector3f& Eye, const FVector3f& Tgt, const FVector3f& UpIn)
	{
		const FVector3f F = SafeNorm3(Tgt - Eye, FVector3f(0.0f, 0.0f, -1.0f));
		FVector3f U = SafeNorm3(UpIn);
		if (FMath::Abs(FVector3f::DotProduct(F, U)) > 0.998f)
		{
			U = (FMath::Abs(F.Z) < 0.9f) ? FVector3f(0.0f, 0.0f, -1.0f) : FVector3f(1.0f, 0.0f, 0.0f);
		}
		const FVector3f R = SafeNorm3(FVector3f::CrossProduct(F, U), FVector3f(1.0f, 0.0f, 0.0f));
		const FVector3f TrueUp = FVector3f::CrossProduct(R, F);
		FMat4Col M = M4Ident();
		M.M[0] = R.X;      M.M[4] = R.Y;      M.M[8]  = R.Z;      M.M[12] = -FVector3f::DotProduct(R, Eye);
		M.M[1] = TrueUp.X; M.M[5] = TrueUp.Y; M.M[9]  = TrueUp.Z; M.M[13] = -FVector3f::DotProduct(TrueUp, Eye);
		M.M[2] = -F.X;     M.M[6] = -F.Y;     M.M[10] = -F.Z;     M.M[14] =  FVector3f::DotProduct(F, Eye);
		return M;
	}

	// Right-handed Perspective with [0, 1] depth (near -> 0, far -> 1)
	static FMat4Col M4Persp01(float FovYDeg, float Aspect, float Zn, float Zf)
	{
		const float F = 1.0f / FMath::Tan(FMath::DegreesToRadians(FovYDeg * 0.5f));
		FMat4Col M = {};
		M.M[0]  = F / FMath::Max(Aspect, 1e-4f);
		M.M[5]  = F;
		M.M[10] = Zf / (Zn - Zf);
		M.M[11] = -1.0f;
		M.M[14] = (Zf * Zn) / (Zn - Zf);
		return M;
	}

	// Right-handed Ortho with [0, 1] depth (near -> 0, far -> 1)
	static FMat4Col M4Ortho01(float L, float R, float B, float T, float N, float F)
	{
		if (FMath::Abs(R - L) < 1e-5f) R = L + 1.0f;
		if (FMath::Abs(T - B) < 1e-5f) T = B + 1.0f;
		if (FMath::Abs(F - N) < 1e-5f) F = N + 1.0f;
		FMat4Col M = M4Ident();
		M.M[0]  =  2.0f / (R - L);
		M.M[5]  =  2.0f / (T - B);
		M.M[10] = -1.0f / (F - N);
		M.M[12] = -(R + L) / (R - L);
		M.M[13] = -(T + B) / (T - B);
		M.M[14] = -N / (F - N);
		return M;
	}

	static inline float Det3(const float* M)
	{
		return M[0] * (M[5] * M[10] - M[9] * M[6])
		     - M[4] * (M[1] * M[10] - M[9] * M[2])
		     + M[8] * (M[1] * M[6]  - M[5] * M[2]);
	}

	// ---- Global Host State ----
	static bool GEnginePreInited = false;
	static bool GInited = false;
	static int32 GActiveBackend = UE59_BACKEND_NONE;
	static int32 GWidth = 1, GHeight = 1;
	static float GElapsedTime = 0.0f;

	static FViewportRHIRef GViewport;
	static FTextureRHIRef GMainDepthTex;
	static FTextureRHIRef GShadowDepthTex;
	static FTextureRHIRef GReflColorTex;
	static FTextureRHIRef GReflDepthTex;
	static FTextureRHIRef GHdrColorTex;
	static FTextureRHIRef GBloomTex[4];
	static int32 GBloomW[4] = {}, GBloomH[4] = {};
	static int32 GReflW = 1, GReflH = 1;
	static int32 GShadowRes = 1024;
	static bool GBloomTargetsReady = false;
	static bool GReflTargetsReady = false;

	static FTextureRHIRef GDummyWhiteTex;
	static FSamplerStateRHIRef GSamplers[8]; // bit0=repeat, bit1=mipmap, bit2=nearest
	static FSamplerStateRHIRef GShadowCompareSampler;
	static FSamplerStateRHIRef GLinearClampSampler;

	static FVertexShaderRHIRef GFullVS, GBackdropVS, GShadowVS, GShadowSkinVS, GSceneVS, GSceneVColorVS, GSceneSkinVS, GSceneSkinVColorVS, GVfxVS;
	static FPixelShaderRHIRef  GSkyPS, GBackdropPS, GShadowPS, GScenePS, GVfxPS, GBloomDownPS, GBloomUpPS, GCompositePS, GMipGenPS;

	static FVertexDeclarationRHIRef GEmptyDecl, GBackdropDecl, GShadowDecl, GShadowSkinDecl, GSceneDecl, GSceneVColorDecl, GSceneSkinDecl, GSceneSkinVColorDecl, GVfxDecl;

	static FBufferRHIRef GBackdropVB, GBackdropIB;
	static int32 GBackdropIndexCount = 0;
	static float GBackdropArc = 0.0f, GBackdropRadius = 0.0f, GBackdropHorizonV = 0.0f;
	static int32 GBackdropTexA = -1, GBackdropTexB = -1;
	static float GBackdropBlendB = 0.0f;

	static FBufferRHIRef GInstVB;
	static int32 GInstVBCap = 0;
	static FBufferRHIRef GVfxQuadVB, GVfxInstVB;
	static int32 GVfxInstVBCap = 0;

	static TArray<FMeshSlot> GMeshes;
	static TArray<FTexSlot> GTextures;
	static TArray<FMatSlot> GMats;
	static TArray<FInstanceSlot> GInstances;
	static TArray<FSkinPalette> GSkinPalettes;
	static TArray<FInstanceGpu> GInstStaging;
	static TArray<int32> GInstOrder;
	static TArray<float> GInstDistSq;
	static TArray<int32> GInstLodSel;
	static TArray<FBatchKey> GBatches;
	static TArray<FVfxBillboard> GGlowBuf;
	static TArray<FVfxBillboard> GPaperBuf;

	// Scene params
	static FVector3f GSkyZenith(0.247f, 0.498f, 0.816f);
	static FVector3f GSkyHorizon(0.624f, 0.769f, 0.925f);
	static FLinearColor GClearColor(0.624f, 0.769f, 0.925f, 1.0f);
	static bool GUseCustomClear = false;
	static bool GDrawSky = true;
	static FVector4f GFogColorMode(0.7f, 0.78f, 0.88f, 0.0f);
	static FVector3f GFogParams(20.0f, 120.0f, 0.0f);

	static bool GReflEnabled = false;
	static float GReflPlaneY = 0.0f, GReflStrength = 0.65f;
	static FVector3f GReflTint(1.0f, 1.0f, 1.0f);

	static bool GBloomRequested = false;
	static float GBloomThreshold = 0.92f, GBloomIntensity = 0.0f;

	static float GLodDistScale = 1.0f;
	static int32 GForcedLod = -1;

	static FVector3f GSunDir(-0.84f, 0.29f, -0.45f);
	static FVector3f GSunCol(1.0f, 0.8f, 0.56f);
	static float GSunInt = 2.35f;
	static FVector3f GAmbCol(0.62f, 0.72f, 0.9f);
	static float GAmbInt = 0.62f;
	static FVector3f GSkyLightCol(0.66f, 0.78f, 0.95f);
	static FVector3f GShadowTarget(0.0f, 0.0f, 3.0f);
	static float GShadowHalf = 15.0f, GShadowDist = 45.0f, GShadowNear = 1.0f, GShadowFar = 90.0f;
	static FPointLightData GPointLights[MaxPointLights];
	static FSpotLightData GSpotLights[MaxSpotLights];

	static FVector3f GCamEye(0.0f, 1.8f, 5.5f);
	static FVector3f GCamTgt(0.0f, 2.6f, 0.0f);
	static FVector3f GCamUp(0.0f, 1.0f, 0.0f);
	static float GCamFov = 60.0f, GCamNear = 0.05f, GCamFar = 200.0f;
	static float GFrustumOffX = 0.0f, GFrustumOffY = 0.0f;
	static bool GCamOrtho = false;
	static float GOrthoL = -10.0f, GOrthoR = 10.0f, GOrthoB = -10.0f, GOrthoT = 10.0f;
	static FMat4Col GView = M4Ident(), GProj = M4Ident(), GViewProj = M4Ident();

	static int32 GStatDraws = 0, GStatTris = 0, GStatInstances = 0;
	static float GStatAccumTime = 0.0f;
	static int32 GStatFrames = 0;

#if PLATFORM_WASM
	EM_JS(void, UE59SceneEmitMetricsJS, (float Fps, float AvgMs, int Draws, int Tris, int Insts, int ShadowRes, int Backend), {
		var m = {
			"fps": Number(Fps.toFixed(1)),
			"avgMs": Number(AvgMs.toFixed(2)),
			"drawCalls": Draws,
			"triangles": Tris,
			"instances": Insts,
			"shadowRes": ShadowRes,
			"gpu": Backend === 2 ? "WebGPU (UE5.9 RHI)" : (Backend === 1 ? "WebGL2 (UE5.9 RHI)" : "None"),
			"wasmHeapBytes": (typeof HEAPU8 !== 'undefined' && HEAPU8 && HEAPU8.buffer) ? HEAPU8.buffer.byteLength : 0
		};
		globalThis["__ue59SceneMetrics"] = m;
		if (typeof globalThis["__ue59Emit"] === "function") {
			globalThis["__ue59Emit"]("__embed", "metrics", JSON.stringify(m));
		}
	});

	EM_JS(int, UE59SceneWantsWebGL2JS, (), {
		try {
			if (typeof location !== 'undefined') {
				var q = new URLSearchParams(location.search).get('rhi');
				if (q === 'webgl2') return 1;
			}
			if (typeof Module !== 'undefined' && !Module['preinitializedWebGPUDevice']) return 1;
		} catch (e) {}
		return 0;
	});
#endif

	static void UpdateCameraMatrices()
	{
		const float Aspect = (GHeight > 0) ? (float(GWidth) / float(GHeight)) : 1.0f;
		GView = M4LookAt(GCamEye, GCamTgt, GCamUp);
		if (GCamOrtho)
		{
			GProj = M4Ortho01(GOrthoL, GOrthoR, GOrthoB, GOrthoT, GCamNear, GCamFar);
		}
		else
		{
			GProj = M4Persp01(GCamFov, Aspect, GCamNear, GCamFar);
			GProj.M[8] = GFrustumOffX;
			GProj.M[9] = GFrustumOffY;
		}
		GViewProj = M4Mul(GProj, GView);
	}

	static FSamplerStateRHIRef GetSamplerForFlags(uint32 Flags)
	{
		const int32 Idx = ((Flags & UE59_TEX_REPEAT) ? 1 : 0)
			| ((Flags & UE59_TEX_MIPMAP) ? 2 : 0)
			| ((Flags & UE59_TEX_NEAREST) ? 4 : 0);
		return GSamplers[Idx];
	}

	static void CreateCommonSamplers()
	{
		for (int32 i = 0; i < 8; ++i)
		{
			const bool bRepeat  = (i & 1) != 0;
			const bool bMipmap  = (i & 2) != 0;
			const bool bNearest = (i & 4) != 0;
			const ESamplerAddressMode Addr = bRepeat ? AM_Wrap : AM_Clamp;
			const ESamplerFilter Filter = bNearest ? SF_Point : (bMipmap ? SF_AnisotropicLinear : SF_Bilinear);
			const int32 MaxAniso = (!bNearest && bMipmap) ? 8 : 1;
			GSamplers[i] = RHICreateSamplerState(FSamplerStateInitializerRHI(Filter, Addr, Addr, Addr, 0.0f, MaxAniso));
		}
		GLinearClampSampler = GSamplers[0];
		GShadowCompareSampler = RHICreateSamplerState(FSamplerStateInitializerRHI(
			SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp, 0.0f, 1, 0.0f, FLT_MAX, 0, SCF_Less));
	}

	static void CreateVertexDeclarations()
	{
		FVertexDeclarationElementList Empty;
		GEmptyDecl = PipelineStateCache::GetOrCreateVertexDeclaration(Empty);

		FVertexDeclarationElementList Bd;
		Bd.Add(FVertexElement(0, offsetof(FSceneVert, px), VET_Float3, 0, sizeof(FSceneVert)));
		Bd.Add(FVertexElement(0, offsetof(FSceneVert, u),  VET_Float2, 2, sizeof(FSceneVert)));
		GBackdropDecl = PipelineStateCache::GetOrCreateVertexDeclaration(Bd);

		auto AddInstElements = [](FVertexDeclarationElementList& L, bool bWithColor)
		{
			L.Add(FVertexElement(1, 0,  VET_Float4, 3, sizeof(FInstanceGpu), true));
			L.Add(FVertexElement(1, 16, VET_Float4, 4, sizeof(FInstanceGpu), true));
			L.Add(FVertexElement(1, 32, VET_Float4, 5, sizeof(FInstanceGpu), true));
			L.Add(FVertexElement(1, 48, VET_Float4, 6, sizeof(FInstanceGpu), true));
			if (bWithColor)
			{
				L.Add(FVertexElement(1, 64, VET_Float4, 7, sizeof(FInstanceGpu), true));
			}
		};

		FVertexDeclarationElementList Sh;
		Sh.Add(FVertexElement(0, offsetof(FSceneVert, px), VET_Float3, 0, sizeof(FSceneVert)));
		Sh.Add(FVertexElement(0, offsetof(FSceneVert, u),  VET_Float2, 2, sizeof(FSceneVert)));
		AddInstElements(Sh, false);
		GShadowDecl = PipelineStateCache::GetOrCreateVertexDeclaration(Sh);

		FVertexDeclarationElementList ShSkin;
		ShSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, px),      VET_Float3,  0, sizeof(FSkinnedVert)));
		ShSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, u),       VET_Float2,  2, sizeof(FSkinnedVert)));
		ShSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, joints),  VET_UByte4,  8, sizeof(FSkinnedVert)));
		ShSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, weights), VET_UByte4N, 9, sizeof(FSkinnedVert)));
		AddInstElements(ShSkin, false);
		GShadowSkinDecl = PipelineStateCache::GetOrCreateVertexDeclaration(ShSkin);

		FVertexDeclarationElementList Sc;
		Sc.Add(FVertexElement(0, offsetof(FSceneVert, px), VET_Float3, 0, sizeof(FSceneVert)));
		Sc.Add(FVertexElement(0, offsetof(FSceneVert, nx), VET_Float3, 1, sizeof(FSceneVert)));
		Sc.Add(FVertexElement(0, offsetof(FSceneVert, u),  VET_Float2, 2, sizeof(FSceneVert)));
		AddInstElements(Sc, true);
		GSceneDecl = PipelineStateCache::GetOrCreateVertexDeclaration(Sc);

		FVertexDeclarationElementList ScVC = Sc;
		ScVC.Add(FVertexElement(2, 0, VET_Float4, 10, 16, false));
		GSceneVColorDecl = PipelineStateCache::GetOrCreateVertexDeclaration(ScVC);

		FVertexDeclarationElementList ScSkin;
		ScSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, px),      VET_Float3,  0, sizeof(FSkinnedVert)));
		ScSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, nx),      VET_Float3,  1, sizeof(FSkinnedVert)));
		ScSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, u),       VET_Float2,  2, sizeof(FSkinnedVert)));
		ScSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, joints),  VET_UByte4,  8, sizeof(FSkinnedVert)));
		ScSkin.Add(FVertexElement(0, offsetof(FSkinnedVert, weights), VET_UByte4N, 9, sizeof(FSkinnedVert)));
		AddInstElements(ScSkin, true);
		GSceneSkinDecl = PipelineStateCache::GetOrCreateVertexDeclaration(ScSkin);

		FVertexDeclarationElementList ScSkinVC = ScSkin;
		ScSkinVC.Add(FVertexElement(2, 0, VET_Float4, 10, 16, false));
		GSceneSkinVColorDecl = PipelineStateCache::GetOrCreateVertexDeclaration(ScSkinVC);

		FVertexDeclarationElementList Vfx;
		Vfx.Add(FVertexElement(0, 0, VET_Float2, 0, 8, false));
		Vfx.Add(FVertexElement(1, 0,  VET_Float3, 1, sizeof(FVfxBillboard), true));
		Vfx.Add(FVertexElement(1, 12, VET_Float3, 2, sizeof(FVfxBillboard), true));
		Vfx.Add(FVertexElement(1, 24, VET_Float4, 3, sizeof(FVfxBillboard), true));
		GVfxDecl = PipelineStateCache::GetOrCreateVertexDeclaration(Vfx);
	}

	static bool CompileAllShaders()
	{
		if (GActiveBackend == UE59_BACKEND_WEBGPU)
		{
			GFullVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kFullVS_WGSL, {}, {});
			GSkyPS  = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kSkyPS_WGSL,
				{ MakeWgpuUniform(1, 0, sizeof(FSkyPSGlobals)) }, {});

			const FWebGPUVertexInput BdIn[] = { { 0, 0, 3, 0 }, { 2, 0, 2, 0 } };
			GBackdropVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kBackdropVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FBackdropVSGlobals)) }, BdIn);
			const FWebGPUShaderBinding BdPSB[] = {
				MakeWgpuUniform(1, 0, sizeof(FBackdropPSGlobals)),
				MakeWgpuTex(1, 1, 0), MakeWgpuSamp(1, 2, 0),
				MakeWgpuTex(1, 3, 1), MakeWgpuSamp(1, 4, 1),
			};
			GBackdropPS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kBackdropPS_WGSL, BdPSB, {});

			const FWebGPUVertexInput ShIn[] = { { 0, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 } };
			GShadowVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kShadowVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FShadowVSGlobals)) }, ShIn);

			const FWebGPUVertexInput ShSkinIn[] = { { 0, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 8, 2, 4, 0 }, { 9, 0, 4, 0 } };
			GShadowSkinVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kShadowSkinVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FShadowSkinVSGlobals)) }, ShSkinIn);

			const FWebGPUShaderBinding ShPSB[] = {
				MakeWgpuUniform(1, 0, sizeof(FShadowPSGlobals)),
				MakeWgpuTex(1, 1, 0), MakeWgpuSamp(1, 2, 0),
			};
			GShadowPS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kShadowPS_WGSL, ShPSB, {});

			const FWebGPUVertexInput ScIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 } };
			GSceneVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kSceneVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FSceneVSGlobals)) }, ScIn);

			const FWebGPUVertexInput ScVCIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 }, { 10, 0, 4, 0 } };
			GSceneVColorVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kSceneVColorVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FSceneVSGlobals)) }, ScVCIn);

			const FWebGPUVertexInput ScSkinIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 }, { 8, 2, 4, 0 }, { 9, 0, 4, 0 } };
			GSceneSkinVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kSceneSkinVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FSceneSkinVSGlobals)) }, ScSkinIn);

			const FWebGPUVertexInput ScSkinVCIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 }, { 8, 2, 4, 0 }, { 9, 0, 4, 0 }, { 10, 0, 4, 0 } };
			GSceneSkinVColorVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kSceneSkinVColorVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FSceneSkinVSGlobals)) }, ScSkinVCIn);

			const FWebGPUShaderBinding ScPSB[] = {
				MakeWgpuUniform(1, 0, sizeof(FScenePSGlobals)),
				MakeWgpuTex(1, 1, 0), MakeWgpuSamp(1, 2, 0),
				MakeWgpuTex(1, 3, 1, EWebGPUSampleType::Depth), MakeWgpuSamp(1, 4, 1, true),
				MakeWgpuTex(1, 5, 2), MakeWgpuSamp(1, 6, 2),
				MakeWgpuTex(1, 7, 3), MakeWgpuSamp(1, 8, 3),
				MakeWgpuTex(1, 9, 4), MakeWgpuSamp(1, 10, 4),
				MakeWgpuTex(1, 11, 5), MakeWgpuSamp(1, 12, 5),
			};
			GScenePS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kScenePS_WGSL, ScPSB, {});

			const FWebGPUVertexInput VfxIn[] = { { 0, 0, 2, 0 }, { 1, 0, 3, 0 }, { 2, 0, 3, 0 }, { 3, 0, 4, 0 } };
			GVfxVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kVfxVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FVfxVSGlobals)) }, VfxIn);
			GVfxPS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kVfxPS_WGSL,
				{ MakeWgpuUniform(1, 0, sizeof(FVfxPSGlobals)) }, {});

			const FWebGPUShaderBinding BloomB[] = {
				MakeWgpuUniform(1, 0, sizeof(FBloomDownPSGlobals)),
				MakeWgpuTex(1, 1, 0), MakeWgpuSamp(1, 2, 0),
			};
			GBloomDownPS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kBloomDownPS_WGSL, BloomB, {});
			GBloomUpPS   = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kBloomUpPS_WGSL, BloomB, {});

			const FWebGPUShaderBinding CompB[] = {
				MakeWgpuUniform(1, 0, sizeof(FCompositePSGlobals)),
				MakeWgpuTex(1, 1, 0), MakeWgpuSamp(1, 2, 0),
				MakeWgpuTex(1, 3, 1), MakeWgpuSamp(1, 4, 1),
			};
			GCompositePS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kCompositePS_WGSL, CompB, {});

			const FWebGPUShaderBinding MipB[] = { MakeWgpuTex(1, 1, 0), MakeWgpuSamp(1, 2, 0) };
			GMipGenPS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kMipGenPS_WGSL, MipB, {});
		}
		else
		{
			GFullVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kFullVS_GL2, {}, {});
			const FGL2BindingSpec SkyPSB[] = { { "PSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FSkyPSGlobals) } };
			GSkyPS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kSkyPS_GL2, SkyPSB, {});

			const FWebGL2VertexInput BdIn[] = { { 0, 0, 3, 0 }, { 2, 0, 2, 0 } };
			const FGL2BindingSpec BdVSB[] = { { "VSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FBackdropVSGlobals) } };
			GBackdropVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kBackdropVS_GL2, BdVSB, BdIn);
			const FGL2BindingSpec BdPSB[] = {
				{ "PSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FBackdropPSGlobals) },
				{ "u_texA", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float, 0, 0, 0 },
				{ "u_texB", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float, 1, 1, 0 },
			};
			GBackdropPS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kBackdropPS_GL2, BdPSB, {});

			const FWebGL2VertexInput ShIn[] = { { 0, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 } };
			const FGL2BindingSpec ShVSB[] = { { "VSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FShadowVSGlobals) } };
			GShadowVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kShadowVS_GL2, ShVSB, ShIn);

			const FWebGL2VertexInput ShSkinIn[] = { { 0, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 8, 2, 4, 0 }, { 9, 0, 4, 0 } };
			const FGL2BindingSpec ShSkinVSB[] = { { "VSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FShadowSkinVSGlobals) } };
			GShadowSkinVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kShadowSkinVS_GL2, ShSkinVSB, ShSkinIn);

			const FGL2BindingSpec ShPSB[] = {
				{ "PSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FShadowPSGlobals) },
				{ "u_albedo", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float, 0, 0, 0 },
			};
			GShadowPS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kShadowPS_GL2, ShPSB, {});

			const FWebGL2VertexInput ScIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 } };
			const FGL2BindingSpec ScVSB[] = { { "VSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FSceneVSGlobals) } };
			GSceneVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kSceneVS_GL2, ScVSB, ScIn);

			const FWebGL2VertexInput ScVCIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 }, { 10, 0, 4, 0 } };
			GSceneVColorVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kSceneVColorVS_GL2, ScVSB, ScVCIn);

			const FWebGL2VertexInput ScSkinIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 }, { 8, 2, 4, 0 }, { 9, 0, 4, 0 } };
			const FGL2BindingSpec ScSkinVSB[] = { { "VSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FSceneSkinVSGlobals) } };
			GSceneSkinVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kSceneSkinVS_GL2, ScSkinVSB, ScSkinIn);

			const FWebGL2VertexInput ScSkinVCIn[] = { { 0, 0, 3, 0 }, { 1, 0, 3, 0 }, { 2, 0, 2, 0 }, { 3, 0, 4, 0 }, { 4, 0, 4, 0 }, { 5, 0, 4, 0 }, { 6, 0, 4, 0 }, { 7, 0, 4, 0 }, { 8, 2, 4, 0 }, { 9, 0, 4, 0 }, { 10, 0, 4, 0 } };
			GSceneSkinVColorVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kSceneSkinVColorVS_GL2, ScSkinVSB, ScSkinVCIn);

			const FGL2BindingSpec ScPSB[] = {
				{ "PSGlobals",     EWebGL2BindingKind::UniformBuffer,   1, EWebGL2SampleType::Float,  0, 0xFFFF, sizeof(FScenePSGlobals) },
				{ "u_albedo",      EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float,  0, 0, 0 },
				{ "u_shadowMap",   EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Shadow, 1, 1, 0 },
				{ "u_reflTex",     EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float,  2, 2, 0 },
				{ "u_normalMap",   EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float,  3, 3, 0 },
				{ "u_mrMap",       EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float,  4, 4, 0 },
				{ "u_emissiveMap", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float,  5, 5, 0 },
			};
			GScenePS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kScenePS_GL2, ScPSB, {});

			const FWebGL2VertexInput VfxIn[] = { { 0, 0, 2, 0 }, { 1, 0, 3, 0 }, { 2, 0, 3, 0 }, { 3, 0, 4, 0 } };
			const FGL2BindingSpec VfxVSB[] = { { "VSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FVfxVSGlobals) } };
			const FGL2BindingSpec VfxPSB[] = { { "PSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FVfxPSGlobals) } };
			GVfxVS = CompileGL2Shader<FVertexShaderRHIRef>(EWebGL2ShaderStage::Vertex, kVfxVS_GL2, VfxVSB, VfxIn);
			GVfxPS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kVfxPS_GL2, VfxPSB, {});

			const FGL2BindingSpec BloomB[] = {
				{ "PSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FBloomDownPSGlobals) },
				{ "u_tex", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float, 0, 0, 0 },
			};
			GBloomDownPS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kBloomDownPS_GL2, BloomB, {});
			GBloomUpPS   = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kBloomUpPS_GL2, BloomB, {});

			const FGL2BindingSpec CompB[] = {
				{ "PSGlobals", EWebGL2BindingKind::UniformBuffer, 1, EWebGL2SampleType::Float, 0, 0xFFFF, sizeof(FCompositePSGlobals) },
				{ "u_scene", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float, 0, 0, 0 },
				{ "u_bloom", EWebGL2BindingKind::CombinedSampler, 0, EWebGL2SampleType::Float, 1, 1, 0 },
			};
			GCompositePS = CompileGL2Shader<FPixelShaderRHIRef>(EWebGL2ShaderStage::Pixel, kCompositePS_GL2, CompB, {});
		}
		return GFullVS.IsValid() && GSkyPS.IsValid() && GBackdropVS.IsValid() && GBackdropPS.IsValid()
			&& GShadowVS.IsValid() && GShadowSkinVS.IsValid() && GShadowPS.IsValid()
			&& GSceneVS.IsValid() && GSceneVColorVS.IsValid() && GSceneSkinVS.IsValid() && GSceneSkinVColorVS.IsValid() && GScenePS.IsValid()
			&& GVfxVS.IsValid() && GVfxPS.IsValid() && GBloomDownPS.IsValid() && GBloomUpPS.IsValid() && GCompositePS.IsValid();
	}

	static void RecreateMainDepth(FRHICommandListImmediate& RHICmdList)
	{
		const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("MainDepth"), GWidth, GHeight, PF_DepthStencil)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite);
		GMainDepthTex = RHICmdList.CreateTexture(Desc);
	}

	static void RecreateShadowTarget(FRHICommandListImmediate& RHICmdList)
	{
		const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("SunShadow"), GShadowRes, GShadowRes, PF_ShadowDepth)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite);
		GShadowDepthTex = RHICmdList.CreateTexture(Desc);
	}

	static void EnsureReflTargets(FRHICommandListImmediate& RHICmdList)
	{
		const int32 RW = FMath::Max(64, GWidth / 2);
		const int32 RH = FMath::Max(64, GHeight / 2);
		if (GReflTargetsReady && GReflW == RW && GReflH == RH && GReflColorTex.IsValid())
		{
			return;
		}
		GReflW = RW;
		GReflH = RH;
		const EPixelFormat ColorFmt = (GBloomRequested && GSupportsRenderTargetFormat_PF_FloatRGBA) ? PF_FloatRGBA : PF_R8G8B8A8;
		GReflColorTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("PlanarRefl"), RW, RH, ColorFmt)
			.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding::Transparent)
			.SetInitialState(ERHIAccess::SRVGraphics));
		GReflDepthTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("PlanarReflDepth"), RW, RH, PF_DepthStencil)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite));
		GReflTargetsReady = true;
	}

	static void EnsureBloomTargets(FRHICommandListImmediate& RHICmdList)
	{
		if (GBloomTargetsReady && GHdrColorTex.IsValid() && GHdrColorTex->GetDesc().Extent.X == GWidth && GHdrColorTex->GetDesc().Extent.Y == GHeight)
		{
			return;
		}
		const EPixelFormat HdrFmt = GSupportsRenderTargetFormat_PF_FloatRGBA ? PF_FloatRGBA : PF_R8G8B8A8;
		GHdrColorTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("SceneHDR"), GWidth, GHeight, HdrFmt)
			.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding::Transparent)
			.SetInitialState(ERHIAccess::SRVGraphics));
		int32 W = GWidth, H = GHeight;
		for (int32 i = 0; i < 4; ++i)
		{
			W = FMath::Max(1, W / 2);
			H = FMath::Max(1, H / 2);
			GBloomW[i] = W;
			GBloomH[i] = H;
			GBloomTex[i] = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("BloomMip"), W, H, HdrFmt)
				.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::ShaderResource)
				.SetClearValue(FClearValueBinding::Black)
				.SetInitialState(ERHIAccess::SRVGraphics));
		}
		GBloomTargetsReady = true;
		// Planar reflection color format depends on HDR mode
		GReflTargetsReady = false;
	}

	static void RebuildBackdropCylinder(FRHICommandListImmediate& RHICmdList, float ArcDeg, float Radius, float HorizonV)
	{
		if (GBackdropVB.IsValid() && FMath::Abs(ArcDeg - GBackdropArc) < 0.01f
			&& FMath::Abs(Radius - GBackdropRadius) < 0.01f && FMath::Abs(HorizonV - GBackdropHorizonV) < 0.001f)
		{
			return;
		}
		GBackdropArc = ArcDeg;
		GBackdropRadius = Radius;
		GBackdropHorizonV = HorizonV;

		constexpr int32 Segs = 64;
		const float Arc = FMath::DegreesToRadians(ArcDeg);
		const float Height = (Arc * Radius) / 3.0f;
		const float YShift = Height * 0.5f - Height * HorizonV;
		const float ThetaStart = UE_PI - Arc * 0.5f;

		TArray<FSceneVert> Verts;
		Verts.SetNum((Segs + 1) * 2);
		for (int32 i = 0; i <= Segs; ++i)
		{
			const float Frac = float(i) / float(Segs);
			const float Theta = ThetaStart + Frac * Arc;
			const float X = FMath::Sin(Theta) * Radius;
			const float Z = FMath::Cos(Theta) * Radius;
			const float U = 1.0f - Frac;
			Verts[i * 2 + 0] = { X,  Height * 0.5f + YShift, Z, -FMath::Sin(Theta), 0.0f, -FMath::Cos(Theta), U, 0.0f };
			Verts[i * 2 + 1] = { X, -Height * 0.5f + YShift, Z, -FMath::Sin(Theta), 0.0f, -FMath::Cos(Theta), U, 1.0f };
		}
		TArray<uint16> Indices;
		Indices.Reserve(Segs * 6);
		for (int32 i = 0; i < Segs; ++i)
		{
			const uint16 Base = uint16(i * 2);
			Indices.Add(Base + 0); Indices.Add(Base + 1); Indices.Add(Base + 2);
			Indices.Add(Base + 2); Indices.Add(Base + 1); Indices.Add(Base + 3);
		}
		GBackdropVB = UE::RHIResourceUtils::CreateVertexBufferFromArray(RHICmdList, TEXT("BackdropVB"), TConstArrayView<FSceneVert>(Verts));
		GBackdropIB = UE::RHIResourceUtils::CreateIndexBufferFromArray(RHICmdList, TEXT("BackdropIB"), TConstArrayView<uint16>(Indices));
		GBackdropIndexCount = Indices.Num();
	}

	static void GenerateWebGPUMips(FRHICommandListImmediate& RHICmdList, FTextureRHIRef Tex, int32 BaseW, int32 BaseH, int32 NumMips)
	{
		if (GActiveBackend != UE59_BACKEND_WEBGPU || !GMipGenPS.IsValid() || NumMips <= 1)
		{
			return;
		}
		for (int32 Mip = 1; Mip < NumMips; ++Mip)
		{
			const int32 MW = FMath::Max(1, BaseW >> Mip);
			const int32 MH = FMath::Max(1, BaseH >> Mip);
			FShaderResourceViewRHIRef SrcSrv = RHICmdList.CreateShaderResourceView(Tex, FRHIViewDesc::CreateTextureSRV().SetDimensionFromTexture(Tex).SetMipRange(uint8(Mip - 1), 1));
			FRHIRenderPassInfo Pass(Tex, ERenderTargetActions::DontLoad_Store, nullptr, uint8(Mip), 0);
			RHICmdList.BeginRenderPass(Pass, TEXT("GenMip"));
			RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(MW), float(MH), 1.0f);
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GEmptyDecl;
			Init.BoundShaderState.VertexShaderRHI = GFullVS;
			Init.BoundShaderState.PixelShaderRHI = GMipGenPS;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);
			FRHIBatchedShaderParameters& PSParams = RHICmdList.GetScratchShaderParameters();
			PSParams.SetShaderResourceViewParameter(0, SrcSrv);
			PSParams.SetShaderSampler(0, GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GMipGenPS.GetReference(), PSParams);
			RHICmdList.DrawPrimitive(0, 1, 1);
			RHICmdList.EndRenderPass();
		}
	}

	static int32 CalcMipCount(int32 W, int32 H, bool bMipmap)
	{
		if (!bMipmap) return 1;
		int32 M = 1;
		int32 D = FMath::Max(W, H);
		while (D > 1) { D >>= 1; ++M; }
		return M;
	}

	static int32 SelectLodLevel(const FMeshSlot& Mesh, float DistSq)
	{
		if (GForcedLod >= 0)
		{
			for (int32 l = FMath::Min(GForcedLod, MaxLodLevels - 1); l >= 0; --l)
			{
				if (Mesh.Lods[l].bValid) return l;
			}
			return 0;
		}
		const float Scaled = DistSq * GLodDistScale * GLodDistScale;
		int32 Want = 0;
		if (Scaled >= Mesh.LodDistSq[2]) Want = 3;
		else if (Scaled >= Mesh.LodDistSq[1]) Want = 2;
		else if (Scaled >= Mesh.LodDistSq[0]) Want = 1;
		for (int32 l = Want; l >= 0; --l)
		{
			if (Mesh.Lods[l].bValid) return l;
		}
		return 0;
	}

	static int32 GatherBatches(FRHICommandListImmediate& RHICmdList, bool bShadowPass, bool bTranslucentPass, bool bSkipPlanarRefl, const FVector3f& SortOrigin)
	{
		GInstOrder.Reset();
		if (GInstDistSq.Num() < GInstances.Num()) GInstDistSq.SetNum(GInstances.Num());
		if (GInstLodSel.Num() < GInstances.Num()) GInstLodSel.SetNum(GInstances.Num());

		for (int32 i = 0; i < GInstances.Num(); ++i)
		{
			const FInstanceSlot& Inst = GInstances[i];
			if (!Inst.bUsed || !(Inst.Flags & UE59_INST_VISIBLE)) continue;
			if (bShadowPass && !(Inst.Flags & UE59_INST_CAST_SHADOW)) continue;
			if (!GMeshes.IsValidIndex(Inst.MeshSlot) || !GMeshes[Inst.MeshSlot].bValid) continue;
			if (!GMats.IsValidIndex(Inst.MatSlot) || !GMats[Inst.MatSlot].bValid) continue;
			const FMatSlot& Mat = GMats[Inst.MatSlot];
			if (bSkipPlanarRefl && (Mat.Flags & UE59_MAT_PLANAR_REFL)) continue;
			const bool bTrans = (Mat.Flags & (UE59_MAT_TRANSLUCENT | UE59_MAT_ADDITIVE)) != 0;
			if (bShadowPass && bTrans) continue;
			if (!bShadowPass && bTrans != bTranslucentPass) continue;

			const float dx = Inst.Mat[12] - SortOrigin.X;
			const float dy = Inst.Mat[13] - SortOrigin.Y;
			const float dz = Inst.Mat[14] - SortOrigin.Z;
			const float DistSq = dx * dx + dy * dy + dz * dz;
			GInstDistSq[i] = DistSq;
			GInstLodSel[i] = SelectLodLevel(GMeshes[Inst.MeshSlot], DistSq);
			GInstOrder.Add(i);
		}
		if (GInstOrder.Num() == 0) return 0;

		if (bTranslucentPass)
		{
			GInstOrder.Sort([](int32 A, int32 B)
			{
				const int32 OA = GMats[GInstances[A].MatSlot].RenderOrder;
				const int32 OB = GMats[GInstances[B].MatSlot].RenderOrder;
				if (OA != OB) return OA < OB;
				return GInstDistSq[A] > GInstDistSq[B]; // back-to-front
			});
		}
		else
		{
			GInstOrder.Sort([](int32 A, int32 B)
			{
				const FInstanceSlot& IA = GInstances[A];
				const FInstanceSlot& IB = GInstances[B];
				const int32 OA = GMats[IA.MatSlot].RenderOrder;
				const int32 OB = GMats[IB.MatSlot].RenderOrder;
				if (OA != OB) return OA < OB;
				if (IA.SkinSlot != IB.SkinSlot) return IA.SkinSlot < IB.SkinSlot;
				if (IA.MatSlot != IB.MatSlot) return IA.MatSlot < IB.MatSlot;
				if (IA.MeshSlot != IB.MeshSlot) return IA.MeshSlot < IB.MeshSlot;
				if (GInstLodSel[A] != GInstLodSel[B]) return GInstLodSel[A] < GInstLodSel[B];
				return (Det3(IA.Mat) < 0.0f) < (Det3(IB.Mat) < 0.0f);
			});
		}

		GInstStaging.SetNumUninitialized(GInstOrder.Num());
		GBatches.Reset();
		for (int32 i = 0; i < GInstOrder.Num(); ++i)
		{
			const int32 Id = GInstOrder[i];
			const FInstanceSlot& Inst = GInstances[Id];
			const int32 Lod = GInstLodSel[Id];
			const bool bNeg = Det3(Inst.Mat) < 0.0f;
			const int32 EffSkin = (GMeshes[Inst.MeshSlot].bSkinned && GSkinPalettes.IsValidIndex(Inst.SkinSlot)) ? Inst.SkinSlot : -1;
			const bool bHasVColor = GMeshes[Inst.MeshSlot].Lods[Lod].ColorVB.IsValid();

			FMemory::Memcpy(GInstStaging[i].M, Inst.Mat, 64);
			FMemory::Memcpy(GInstStaging[i].Color, Inst.Color, 16);

			if (GBatches.Num() > 0)
			{
				FBatchKey& Prev = GBatches.Last();
				if (Prev.MeshSlot == Inst.MeshSlot && Prev.LodLevel == Lod && Prev.MatSlot == Inst.MatSlot
					&& Prev.SkinSlot == EffSkin && Prev.bNegDet == bNeg && Prev.bHasVColor == bHasVColor)
				{
					Prev.Count++;
					continue;
				}
			}
			GBatches.Add({ Inst.MeshSlot, Lod, Inst.MatSlot, i, 1, EffSkin, bNeg, bHasVColor });
		}

		// Upload packed instance buffer via real UE RHI
		const int32 NeededCount = GInstStaging.Num();
		if (NeededCount > GInstVBCap || !GInstVB.IsValid())
		{
			GInstVBCap = FMath::Max(64, int32(FMath::RoundUpToPowerOfTwo(uint32(NeededCount))));
			const FRHIBufferCreateDesc Desc = FRHIBufferCreateDesc::CreateVertex(TEXT("InstVB"), uint32(GInstVBCap) * sizeof(FInstanceGpu))
				.AddUsage(EBufferUsageFlags::Dynamic)
				.SetInitialState(ERHIAccess::VertexOrIndexBuffer);
			GInstVB = RHICmdList.CreateBuffer(Desc);
		}
		const uint32 UploadBytes = uint32(NeededCount) * sizeof(FInstanceGpu);
		void* Dst = RHICmdList.LockBuffer(GInstVB, 0, UploadBytes, RLM_WriteOnly);
		if (Dst)
		{
			FMemory::Memcpy(Dst, GInstStaging.GetData(), UploadBytes);
			RHICmdList.UnlockBuffer(GInstVB);
		}
		return GBatches.Num();
	}

	static FRHIRasterizerState* GetRasterState(uint32 MatFlags, bool bFlipWinding, bool bShadowSlopeBias = false)
	{
		if (bShadowSlopeBias)
		{
			if (MatFlags & (UE59_MAT_ALPHA_CUTOUT | UE59_MAT_DOUBLE_SIDED))
			{
				return TStaticRasterizerState<FM_Solid, CM_None, ERasterizerDepthClipMode::DepthClip, false>::GetRHI();
			}
			return bFlipWinding
				? TStaticRasterizerState<FM_Solid, CM_CCW, ERasterizerDepthClipMode::DepthClip, false>::GetRHI()
				: TStaticRasterizerState<FM_Solid, CM_CW, ERasterizerDepthClipMode::DepthClip, false>::GetRHI();
		}
		if (MatFlags & (UE59_MAT_DOUBLE_SIDED | UE59_MAT_ALPHA_CUTOUT | UE59_MAT_ADDITIVE))
		{
			return TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
		}
		bool bCullFront = (MatFlags & UE59_MAT_FRONT_CULL) != 0;
		if (bFlipWinding) bCullFront = !bCullFront;
		return bCullFront
			? TStaticRasterizerState<FM_Solid, CM_CCW>::GetRHI()
			: TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI();
	}

	static FRHIBlendState* GetBlendState(uint32 MatFlags, bool bTranslucentPass)
	{
		if (!bTranslucentPass)
		{
			return TStaticBlendState<>::GetRHI();
		}
		if (MatFlags & UE59_MAT_ADDITIVE)
		{
			return TStaticBlendState<CW_RGBA, BO_Add, BF_SourceAlpha, BF_One, BO_Add, BF_Zero, BF_One>::GetRHI();
		}
		return TStaticBlendState<CW_RGBA, BO_Add, BF_SourceAlpha, BF_InverseSourceAlpha, BO_Add, BF_One, BF_InverseSourceAlpha>::GetRHI();
	}

	static FRHIDepthStencilState* GetDepthState(uint32 MatFlags, bool bTranslucentPass)
	{
		const bool bWrite = !bTranslucentPass && !(MatFlags & (UE59_MAT_NO_DEPTH_WRITE | UE59_MAT_ADDITIVE));
		return bWrite
			? TStaticDepthStencilState<true, CF_LessEqual>::GetRHI()
			: TStaticDepthStencilState<false, CF_LessEqual>::GetRHI();
	}

	static int32 UploadMeshLodInternal(int32 Slot, int32 LodLevel, const void* Verts, int32 VertCount, uint32 VertStride, bool bSkinned, const void* Indices, int32 IndexCount, bool bIsU32, bool bDynamicVerts)
	{
		if (!GInited || Slot < 0 || Slot >= MaxHardSlots || LodLevel < 0 || LodLevel >= MaxLodLevels || !Verts || VertCount <= 0 || !Indices || IndexCount <= 0)
		{
			return 0;
		}
		if (GMeshes.Num() <= Slot) GMeshes.SetNum(Slot + 1);
		FMeshSlot& Mesh = GMeshes[Slot];
		if (LodLevel == 0 && Mesh.bValid)
		{
			for (int32 l = 1; l < MaxLodLevels; ++l)
			{
				Mesh.Lods[l] = FMeshLod{};
			}
		}
		FMeshLod& Lod = Mesh.Lods[LodLevel];
		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

		const uint32 VBytes = uint32(VertCount) * VertStride;
		const EBufferUsageFlags VUsage = bDynamicVerts ? EBufferUsageFlags::Dynamic : EBufferUsageFlags::Static;
		Lod.VB = RHICmdList.CreateBuffer(FRHIBufferCreateDesc::CreateVertex(TEXT("MeshVB"), VBytes)
			.AddUsage(VUsage).SetInitialState(ERHIAccess::VertexOrIndexBuffer));
		if (void* Dst = RHICmdList.LockBuffer(Lod.VB, 0, VBytes, RLM_WriteOnly))
		{
			FMemory::Memcpy(Dst, Verts, VBytes);
			RHICmdList.UnlockBuffer(Lod.VB);
		}

		const uint32 IStride = bIsU32 ? 4u : 2u;
		const uint32 IBytes = uint32(IndexCount) * IStride;
		Lod.IB = RHICmdList.CreateBuffer(FRHIBufferCreateDesc::CreateIndex(TEXT("MeshIB"), IBytes, IStride)
			.AddUsage(EBufferUsageFlags::Static).SetInitialState(ERHIAccess::VertexOrIndexBuffer));
		if (void* Dst = RHICmdList.LockBuffer(Lod.IB, 0, IBytes, RLM_WriteOnly))
		{
			FMemory::Memcpy(Dst, Indices, IBytes);
			RHICmdList.UnlockBuffer(Lod.IB);
		}

		Lod.ColorVB.SafeRelease();
		Lod.VertCount = VertCount;
		Lod.IndexCount = IndexCount;
		Lod.bIsU32 = bIsU32;
		Lod.bDynamicVerts = bDynamicVerts;
		Lod.bValid = true;
		if (LodLevel == 0)
		{
			Mesh.bSkinned = bSkinned;
			Mesh.bValid = true;
		}
		return 1;
	}

	static int32 UploadMeshColorsInternal(int32 Slot, int32 LodLevel, const float* Rgba, int32 VertCount, bool bDynamic)
	{
		if (!GInited || !GMeshes.IsValidIndex(Slot) || !GMeshes[Slot].bValid || LodLevel < 0 || LodLevel >= MaxLodLevels) return 0;
		FMeshLod& Lod = GMeshes[Slot].Lods[LodLevel];
		if (!Lod.bValid) return 0;
		if (!Rgba || VertCount <= 0)
		{
			Lod.ColorVB.SafeRelease();
			return 1;
		}
		if (VertCount != Lod.VertCount) return 0;
		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
		const uint32 Bytes = uint32(VertCount) * 16u;
		if (!Lod.ColorVB.IsValid() || !bDynamic)
		{
			Lod.ColorVB = RHICmdList.CreateBuffer(FRHIBufferCreateDesc::CreateVertex(TEXT("MeshColorVB"), Bytes)
				.AddUsage(bDynamic ? EBufferUsageFlags::Dynamic : EBufferUsageFlags::Static)
				.SetInitialState(ERHIAccess::VertexOrIndexBuffer));
		}
		if (void* Dst = RHICmdList.LockBuffer(Lod.ColorVB, 0, Bytes, RLM_WriteOnly))
		{
			FMemory::Memcpy(Dst, Rgba, Bytes);
			RHICmdList.UnlockBuffer(Lod.ColorVB);
		}
		return 1;
	}

	static void EmitMetricsNow(float Fps, float AvgMs)
	{
#if PLATFORM_WASM
		UE59SceneEmitMetricsJS(Fps, AvgMs, GStatDraws, GStatTris, GStatInstances, GShadowRes, GActiveBackend);
#endif
	}

	static inline const void* PtrFromU32(uint32 Addr) { return reinterpret_cast<const void*>(UPTRINT(Addr)); }
	static inline void* MutPtrFromU32(uint32 Addr) { return reinterpret_cast<void*>(UPTRINT(Addr)); }
}

// ======================================================================================================================
// Exported C ABI (uint32 byte-offset pointers for clean Number interop under Emscripten MEMORY64=2)
// ======================================================================================================================

#if PLATFORM_WASM
#define UE59H_API extern "C" EMSCRIPTEN_KEEPALIVE
#else
#define UE59H_API extern "C"
#endif

UE59H_API uint32 ue59s_alloc(uint32 Bytes)
{
	return uint32(UPTRINT(FMemory::Malloc(Bytes ? Bytes : 1)));
}

UE59H_API void ue59s_free(uint32 Ptr)
{
	if (Ptr) FMemory::Free(MutPtrFromU32(Ptr));
}

UE59H_API int32 ue59s_get_abi_version(void) { return UE59_SCENE_ABI_VERSION; }

UE59H_API uint32 ue59s_get_feature_mask(void)
{
	return UE59_FEAT_BIT_SHADOWS | UE59_FEAT_BIT_BLOOM | UE59_FEAT_BIT_MOTES
		| UE59_FEAT_BIT_EMBED_BRIDGE | UE59_FEAT_BIT_SKINNING | UE59_FEAT_BIT_PLANAR_REFL | UE59_FEAT_BIT_LOD;
}

UE59H_API int32 ue59s_get_backend(void) { return GActiveBackend; }
UE59H_API void ue59s_set_default_fbo(uint32) {}

UE59H_API void ue59s_dispose(void)
{
	if (!GInited) return;
	if (GDynamicRHI)
	{
		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
		RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);
	}
	GMeshes.Empty();
	GTextures.Empty();
	GMats.Empty();
	GInstances.Empty();
	GSkinPalettes.Empty();
	GInstStaging.Empty();
	GInstOrder.Empty();
	GInstDistSq.Empty();
	GInstLodSel.Empty();
	GBatches.Empty();
	GGlowBuf.Empty();
	GPaperBuf.Empty();
	GInstVB.SafeRelease(); GInstVBCap = 0;
	GVfxQuadVB.SafeRelease(); GVfxInstVB.SafeRelease(); GVfxInstVBCap = 0;
	GBackdropVB.SafeRelease(); GBackdropIB.SafeRelease(); GBackdropIndexCount = 0;
	GBackdropArc = GBackdropRadius = GBackdropHorizonV = 0.0f;
	GMainDepthTex.SafeRelease();
	GShadowDepthTex.SafeRelease();
	GReflColorTex.SafeRelease(); GReflDepthTex.SafeRelease(); GReflTargetsReady = false;
	GHdrColorTex.SafeRelease();
	for (int32 i = 0; i < 4; ++i) GBloomTex[i].SafeRelease();
	GBloomTargetsReady = false;
	GDummyWhiteTex.SafeRelease();
	for (int32 i = 0; i < 8; ++i) GSamplers[i].SafeRelease();
	GShadowCompareSampler.SafeRelease();
	GLinearClampSampler.SafeRelease();
	GFullVS.SafeRelease(); GBackdropVS.SafeRelease(); GShadowVS.SafeRelease(); GShadowSkinVS.SafeRelease();
	GSceneVS.SafeRelease(); GSceneVColorVS.SafeRelease(); GSceneSkinVS.SafeRelease(); GSceneSkinVColorVS.SafeRelease(); GVfxVS.SafeRelease();
	GSkyPS.SafeRelease(); GBackdropPS.SafeRelease(); GShadowPS.SafeRelease(); GScenePS.SafeRelease(); GVfxPS.SafeRelease();
	GBloomDownPS.SafeRelease(); GBloomUpPS.SafeRelease(); GCompositePS.SafeRelease(); GMipGenPS.SafeRelease();
	GEmptyDecl.SafeRelease(); GBackdropDecl.SafeRelease(); GShadowDecl.SafeRelease(); GShadowSkinDecl.SafeRelease();
	GSceneDecl.SafeRelease(); GSceneVColorDecl.SafeRelease(); GSceneSkinDecl.SafeRelease(); GSceneSkinVColorDecl.SafeRelease(); GVfxDecl.SafeRelease();
	GViewport.SafeRelease();
	GInited = false;
}

UE59H_API void ue59s_on_context_lost(void)
{
	ue59s_dispose();
}

UE59H_API int32 ue59s_init(uint32 CanvasSelectorPtr, int32 Width, int32 Height, int32 ShadowRes)
{
	if (GInited) ue59s_dispose();

	GWidth = FMath::Max(1, Width);
	GHeight = FMath::Max(1, Height);
	GShadowRes = (ShadowRes <= 0) ? 0 : FMath::Clamp(ShadowRes, 256, 2048);
	const ANSICHAR* Selector = CanvasSelectorPtr ? static_cast<const ANSICHAR*>(PtrFromU32(CanvasSelectorPtr)) : "#canvas";

	// Reset scene state
	FMemory::Memzero(GPointLights, sizeof(GPointLights));
	FMemory::Memzero(GSpotLights, sizeof(GSpotLights));
	GElapsedTime = 0.0f;
	GUseCustomClear = false;
	GDrawSky = true;
	GFogColorMode = FVector4f(0.7f, 0.78f, 0.88f, 0.0f);
	GBackdropTexA = -1; GBackdropTexB = -1; GBackdropBlendB = 0.0f;
	GCamUp = FVector3f(0.0f, 1.0f, 0.0f);
	GFrustumOffX = GFrustumOffY = 0.0f;
	GCamOrtho = false;
	GLodDistScale = 1.0f; GForcedLod = -1;
	GReflEnabled = false; GReflPlaneY = 0.0f; GReflStrength = 0.65f; GReflTint = FVector3f(1.0f, 1.0f, 1.0f);
	GBloomRequested = false; GBloomThreshold = 0.92f; GBloomIntensity = 0.0f;
	GGlowBuf.Reset(); GPaperBuf.Reset();

	FTaskTagScope Scope(ETaskTag::EGameThread);
	if (!GEnginePreInited)
	{
		TCHAR Arg0[] = TEXT("UE59SceneHost");
		TCHAR Arg1[] = TEXT("-nothreading");
		TCHAR Arg2[] = TEXT("-WebGPUSyncPipelines");
		TCHAR Arg3[] = TEXT("-NODEFAULTLOG");
		TCHAR* ArgV[] = { Arg0, Arg1, Arg2, Arg3 };
		if (GEngineLoop.PreInit(4, ArgV) != 0)
		{
			return -10;
		}
		FGenericDataDrivenShaderPlatformInfo::Initialize();
		GEnginePreInited = true;
	}

	if (!GDynamicRHI)
	{
		GActiveBackend = UE59_BACKEND_NONE;
#if PLATFORM_WASM
		const bool bForceWebGL2 = UE59SceneWantsWebGL2JS() != 0;
#else
		const bool bForceWebGL2 = false;
#endif
		if (!bForceWebGL2)
		{
			WebGPUSetCanvasSelector(Selector);
			WebGPUSetCanvasAlpha(true);
			FWebGPUDynamicRHIModule& WgpuMod = FModuleManager::LoadModuleChecked<FWebGPUDynamicRHIModule>(TEXT("WebGPURHI"));
			if (WgpuMod.IsSupported())
			{
				GDynamicRHI = WgpuMod.CreateRHI(ERHIFeatureLevel::ES3_1);
				GDynamicRHI->Init();
				if (WebGPUIsDeviceReady())
				{
					GActiveBackend = UE59_BACKEND_WEBGPU;
				}
				else
				{
					GDynamicRHI->Shutdown();
					delete GDynamicRHI;
					GDynamicRHI = nullptr;
				}
			}
		}

		if (GActiveBackend == UE59_BACKEND_NONE)
		{
			WebGL2SetCanvasSelector(Selector);
			WebGL2SetCanvasAlpha(true);
			FWebGL2DynamicRHIModule& GlMod = FModuleManager::LoadModuleChecked<FWebGL2DynamicRHIModule>(TEXT("WebGL2RHI"));
			if (!GlMod.IsSupported())
			{
				return -1;
			}
			GDynamicRHI = GlMod.CreateRHI(ERHIFeatureLevel::ES3_1);
			GDynamicRHI->Init();
			if (!WebGL2IsContextReady())
			{
				GDynamicRHI->Shutdown();
				delete GDynamicRHI;
				GDynamicRHI = nullptr;
				return -1;
			}
			GActiveBackend = UE59_BACKEND_WEBGL2;
		}

		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
		RHICmdList.SetGPUMask(FRHIGPUMask::All());
		TArray<uint32> PixelFormatByteWidth;
		PixelFormatByteWidth.AddZeroed(PF_MAX);
		for (int32 i = 0; i < PF_MAX; ++i)
		{
			PixelFormatByteWidth[i] = GPixelFormats[i].BlockBytes;
		}
		RHIPostInit(PixelFormatByteWidth);
		FRenderResource::InitPreRHIResources();
	}
	else
	{
		if (GActiveBackend == UE59_BACKEND_WEBGPU) { WebGPUSetCanvasSelector(Selector); WebGPUSetCanvasAlpha(true); }
		else if (GActiveBackend == UE59_BACKEND_WEBGL2) { WebGL2SetCanvasSelector(Selector); WebGL2SetCanvasAlpha(true); }
	}

	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
	CreateCommonSamplers();
	CreateVertexDeclarations();
	if (!CompileAllShaders())
	{
		return -2;
	}

	// 1x1 white dummy texture
	{
		static const uint8 WhitePx[4] = { 255, 255, 255, 255 };
		GDummyWhiteTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("DummyWhite"), 1, 1, PF_R8G8B8A8)
			.SetFlags(ETextureCreateFlags::ShaderResource).SetInitialState(ERHIAccess::SRVGraphics));
		RHICmdList.UpdateTexture2D(GDummyWhiteTex, 0, FUpdateTextureRegion2D(0, 0, 0, 0, 1, 1), 4, WhitePx);
	}

	// VFX billboard unit quad
	{
		static const float Quad[8] = { -0.5f, -0.5f,  0.5f, -0.5f, -0.5f,  0.5f,  0.5f,  0.5f };
		GVfxQuadVB = UE::RHIResourceUtils::CreateVertexBufferFromArray(RHICmdList, TEXT("VfxQuadVB"), TConstArrayView<float>(Quad, 8));
	}

	GViewport = RHICreateViewport(nullptr, uint32(GWidth), uint32(GHeight), false, PF_B8G8R8A8);
	RecreateMainDepth(RHICmdList);
	if (GShadowRes > 0)
	{
		RecreateShadowTarget(RHICmdList);
	}
	else
	{
		// Minimal 1x1 shadow dummy so depth binding is always valid
		GShadowDepthTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("DummyShadow"), 1, 1, PF_ShadowDepth)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite));
		FRHIRenderPassInfo ClearPass(GShadowDepthTex, EDepthStencilTargetActions::ClearDepthStencil_StoreDepthStencil);
		RHICmdList.BeginRenderPass(ClearPass, TEXT("ClearDummyShadow"));
		RHICmdList.EndRenderPass();
	}

	RebuildBackdropCylinder(RHICmdList, 180.0f, 60.0f, 0.215f);
	UpdateCameraMatrices();
	GInited = true;
	return 1;
}

UE59H_API void ue59s_resize(int32 Width, int32 Height)
{
	const int32 NewW = FMath::Max(1, Width);
	const int32 NewH = FMath::Max(1, Height);
	if (GInited && NewW == GWidth && NewH == GHeight) return;
	GWidth = NewW;
	GHeight = NewH;
	if (!GInited) return;
	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
	RHIResizeViewport(GViewport, uint32(GWidth), uint32(GHeight), false, PF_B8G8R8A8);
	RecreateMainDepth(RHICmdList);
	GBloomTargetsReady = false;
	GReflTargetsReady = false;
	UpdateCameraMatrices();
}

UE59H_API int32 ue59s_upload_mesh(int32 Slot, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount, int32 DynamicVerts)
{
	return UploadMeshLodInternal(Slot, 0, PtrFromU32(VertsPtr), VertCount, sizeof(FSceneVert), false, PtrFromU32(IndicesPtr), IndexCount, false, DynamicVerts != 0);
}

UE59H_API int32 ue59s_upload_mesh_u32(int32 Slot, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount, int32 DynamicVerts)
{
	return UploadMeshLodInternal(Slot, 0, PtrFromU32(VertsPtr), VertCount, sizeof(FSceneVert), false, PtrFromU32(IndicesPtr), IndexCount, true, DynamicVerts != 0);
}

UE59H_API int32 ue59s_upload_mesh_colors(int32 Slot, uint32 RgbaPtr, int32 VertCount, int32 Dynamic)
{
	return UploadMeshColorsInternal(Slot, 0, static_cast<const float*>(PtrFromU32(RgbaPtr)), VertCount, Dynamic != 0);
}

UE59H_API int32 ue59s_upload_skinned_mesh(int32 Slot, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount)
{
	return UploadMeshLodInternal(Slot, 0, PtrFromU32(VertsPtr), VertCount, sizeof(FSkinnedVert), true, PtrFromU32(IndicesPtr), IndexCount, false, false);
}

UE59H_API int32 ue59s_upload_skinned_mesh_u32(int32 Slot, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount)
{
	return UploadMeshLodInternal(Slot, 0, PtrFromU32(VertsPtr), VertCount, sizeof(FSkinnedVert), true, PtrFromU32(IndicesPtr), IndexCount, true, false);
}

UE59H_API int32 ue59s_upload_mesh_lod(int32 Slot, int32 Lod, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount)
{
	return UploadMeshLodInternal(Slot, Lod, PtrFromU32(VertsPtr), VertCount, sizeof(FSceneVert), false, PtrFromU32(IndicesPtr), IndexCount, false, false);
}

UE59H_API int32 ue59s_upload_mesh_lod_u32(int32 Slot, int32 Lod, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount)
{
	return UploadMeshLodInternal(Slot, Lod, PtrFromU32(VertsPtr), VertCount, sizeof(FSceneVert), false, PtrFromU32(IndicesPtr), IndexCount, true, false);
}

UE59H_API int32 ue59s_upload_mesh_lod_colors(int32 Slot, int32 Lod, uint32 RgbaPtr, int32 VertCount, int32 Dynamic)
{
	return UploadMeshColorsInternal(Slot, Lod, static_cast<const float*>(PtrFromU32(RgbaPtr)), VertCount, Dynamic != 0);
}

UE59H_API int32 ue59s_upload_skinned_mesh_lod(int32 Slot, int32 Lod, uint32 VertsPtr, int32 VertCount, uint32 IndicesPtr, int32 IndexCount)
{
	return UploadMeshLodInternal(Slot, Lod, PtrFromU32(VertsPtr), VertCount, sizeof(FSkinnedVert), true, PtrFromU32(IndicesPtr), IndexCount, false, false);
}

UE59H_API void ue59s_set_mesh_lod_distances(int32 Slot, float D1, float D2, float D3)
{
	if (Slot < 0 || Slot >= MaxHardSlots) return;
	if (GMeshes.Num() <= Slot) GMeshes.SetNum(Slot + 1);
	D1 = FMath::Max(0.0f, D1);
	D2 = FMath::Max(D1, D2);
	D3 = FMath::Max(D2, D3);
	GMeshes[Slot].LodDistSq[0] = D1 * D1;
	GMeshes[Slot].LodDistSq[1] = D2 * D2;
	GMeshes[Slot].LodDistSq[2] = D3 * D3;
}

UE59H_API void ue59s_set_lod_bias(float DistScale, int32 ForcedLod)
{
	GLodDistScale = FMath::Max(0.01f, DistScale);
	GForcedLod = ForcedLod;
}

UE59H_API void ue59s_update_mesh_verts(int32 Slot, uint32 VertsPtr, int32 VertCount)
{
	if (!GInited || !GMeshes.IsValidIndex(Slot) || !GMeshes[Slot].bValid || GMeshes[Slot].bSkinned || !VertsPtr || VertCount <= 0) return;
	FMeshLod& Lod = GMeshes[Slot].Lods[0];
	if (!Lod.bValid || !Lod.VB.IsValid()) return;
	const int32 N = FMath::Min(VertCount, Lod.VertCount);
	const uint32 Bytes = uint32(N) * sizeof(FSceneVert);
	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
	if (void* Dst = RHICmdList.LockBuffer(Lod.VB, 0, Bytes, RLM_WriteOnly))
	{
		FMemory::Memcpy(Dst, PtrFromU32(VertsPtr), Bytes);
		RHICmdList.UnlockBuffer(Lod.VB);
	}
}

UE59H_API void ue59s_set_skin_palette(int32 PaletteSlot, uint32 BoneMatPtr, int32 BoneCount)
{
	if (PaletteSlot < 0 || PaletteSlot >= MaxHardSlots || !BoneMatPtr || BoneCount <= 0) return;
	if (GSkinPalettes.Num() <= PaletteSlot)
	{
		const int32 Old = GSkinPalettes.Num();
		GSkinPalettes.SetNum(PaletteSlot + 1);
		for (int32 p = Old; p < GSkinPalettes.Num(); ++p)
		{
			for (int32 b = 0; b < MaxSkinBones; ++b)
			{
				GSkinPalettes[p].Rows[b * 3 + 0] = FVector4f(1, 0, 0, 0);
				GSkinPalettes[p].Rows[b * 3 + 1] = FVector4f(0, 1, 0, 0);
				GSkinPalettes[p].Rows[b * 3 + 2] = FVector4f(0, 0, 1, 0);
			}
		}
	}
	const int32 Cnt = FMath::Min(MaxSkinBones, BoneCount);
	GSkinPalettes[PaletteSlot].BoneCount = Cnt;
	const float* Src = static_cast<const float*>(PtrFromU32(BoneMatPtr));
	for (int32 b = 0; b < Cnt; ++b)
	{
		const float* M = Src + b * 16;
		GSkinPalettes[PaletteSlot].Rows[b * 3 + 0] = FVector4f(M[0], M[4], M[8],  M[12]);
		GSkinPalettes[PaletteSlot].Rows[b * 3 + 1] = FVector4f(M[1], M[5], M[9],  M[13]);
		GSkinPalettes[PaletteSlot].Rows[b * 3 + 2] = FVector4f(M[2], M[6], M[10], M[14]);
	}
}

UE59H_API void ue59s_set_instance_skin(int32 Id, int32 PaletteSlot)
{
	if (Id < 0 || Id >= MaxHardSlots) return;
	if (GInstances.Num() <= Id) GInstances.SetNum(Id + 1);
	GInstances[Id].SkinSlot = PaletteSlot;
}

UE59H_API int32 ue59s_upload_tex(int32 Slot, int32 Width, int32 Height, uint32 RgbaPtr, uint32 Flags)
{
	if (!GInited || Slot < 0 || Slot >= MaxHardSlots || Width <= 0 || Height <= 0 || !RgbaPtr) return 0;
	if (GTextures.Num() <= Slot) GTextures.SetNum(Slot + 1);
	FTexSlot& T = GTextures[Slot];
	const bool bMip = (Flags & UE59_TEX_MIPMAP) != 0 && !(Flags & UE59_TEX_NEAREST);
	const int32 Mips = CalcMipCount(Width, Height, bMip);
	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

	if (!T.bValid || !T.Tex.IsValid() || T.Width != Width || T.Height != Height || T.NumMips != Mips)
	{
		ETextureCreateFlags CreateFlags = ETextureCreateFlags::ShaderResource;
		if (GActiveBackend == UE59_BACKEND_WEBGPU && Mips > 1)
		{
			CreateFlags |= ETextureCreateFlags::RenderTargetable;
		}
		T.Tex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("SceneTex"), Width, Height, PF_R8G8B8A8)
			.SetNumMips(uint8(Mips))
			.SetFlags(CreateFlags)
			.SetInitialState(ERHIAccess::SRVGraphics));
		T.Width = Width;
		T.Height = Height;
		T.NumMips = Mips;
	}

	const uint8* Src = static_cast<const uint8*>(PtrFromU32(RgbaPtr));
	TArray<uint8> Flipped;
	if (Flags & UE59_TEX_FLIP_Y)
	{
		const SIZE_T RowBytes = SIZE_T(Width) * 4u;
		Flipped.SetNumUninitialized(int32(RowBytes * SIZE_T(Height)));
		for (int32 y = 0; y < Height; ++y)
		{
			FMemory::Memcpy(Flipped.GetData() + SIZE_T(y) * RowBytes, Src + SIZE_T(Height - 1 - y) * RowBytes, RowBytes);
		}
		Src = Flipped.GetData();
	}
	RHICmdList.UpdateTexture2D(T.Tex, 0, FUpdateTextureRegion2D(0, 0, 0, 0, uint32(Width), uint32(Height)), uint32(Width) * 4u, Src);
	if (Mips > 1)
	{
		if (GActiveBackend == UE59_BACKEND_WEBGPU) GenerateWebGPUMips(RHICmdList, T.Tex, Width, Height, Mips);
		else WebGL2GenerateMips(T.Tex);
	}
	T.Flags = Flags;
	T.bValid = true;
	return 1;
}

UE59H_API int32 ue59s_upload_tex_js(int32 Slot, int32 Width, int32 Height, uint32 Flags)
{
	if (!GInited || Slot < 0 || Slot >= MaxHardSlots || Width <= 0 || Height <= 0) return 0;
	if (GTextures.Num() <= Slot) GTextures.SetNum(Slot + 1);
	FTexSlot& T = GTextures[Slot];
	const bool bMip = (Flags & UE59_TEX_MIPMAP) != 0 && !(Flags & UE59_TEX_NEAREST);
	const int32 Mips = CalcMipCount(Width, Height, bMip);
	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

	if (!T.bValid || !T.Tex.IsValid() || T.Width != Width || T.Height != Height || T.NumMips != Mips)
	{
		// WebGPU copyExternalImageToTexture requires RenderAttachment + CopyDst on the target texture
		ETextureCreateFlags CreateFlags = ETextureCreateFlags::ShaderResource;
		if (GActiveBackend == UE59_BACKEND_WEBGPU)
		{
			CreateFlags |= ETextureCreateFlags::RenderTargetable;
		}
		T.Tex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("SceneDomTex"), Width, Height, PF_R8G8B8A8)
			.SetNumMips(uint8(Mips))
			.SetFlags(CreateFlags)
			.SetInitialState(ERHIAccess::SRVGraphics));
		T.Width = Width;
		T.Height = Height;
		T.NumMips = Mips;
	}

	const bool bFlipY = (Flags & UE59_TEX_FLIP_Y) != 0;
	bool bOk = false;
	if (GActiveBackend == UE59_BACKEND_WEBGPU)
	{
		bOk = WebGPUUploadExternalTexture2D(T.Tex, uint32(Width), uint32(Height), bFlipY);
		if (bOk && Mips > 1)
		{
			GenerateWebGPUMips(RHICmdList, T.Tex, Width, Height, Mips);
		}
	}
	else
	{
		bOk = WebGL2UploadExternalTexture2D(T.Tex, uint32(Width), uint32(Height), bFlipY, Mips > 1);
	}
	if (!bOk) return 0;
	T.Flags = Flags;
	T.bValid = true;
	return 1;
}

UE59H_API void ue59s_set_material(int32 Slot, int32 TexSlot, uint32 Flags, float BaseR, float BaseG, float BaseB, float Roughness, float Metalness, float EmR, float EmG, float EmB, float EmInt, float AlphaTest)
{
	if (Slot < 0 || Slot >= MaxHardSlots) return;
	if (GMats.Num() <= Slot) GMats.SetNum(Slot + 1);
	FMatSlot& M = GMats[Slot];
	M.TexSlot = TexSlot;
	M.NormalTexSlot = M.MrTexSlot = M.EmissiveTexSlot = -1;
	M.NormalScale = 1.0f;
	M.Flags = Flags;
	M.Base[0] = BaseR; M.Base[1] = BaseG; M.Base[2] = BaseB; M.Base[3] = 1.0f;
	M.UvXform[0] = 0.0f; M.UvXform[1] = 0.0f; M.UvXform[2] = 1.0f; M.UvXform[3] = 1.0f;
	M.Roughness = Roughness;
	M.Metalness = Metalness;
	M.Emissive[0] = EmR; M.Emissive[1] = EmG; M.Emissive[2] = EmB;
	M.EmissiveIntensity = EmInt;
	M.AlphaTest = AlphaTest;
	M.RenderOrder = 0;
	M.bValid = true;
}

UE59H_API void ue59s_set_material_ext(int32 Slot, float Opacity, float UvOffU, float UvOffV, float UvScaleU, float UvScaleV)
{
	if (Slot < 0 || Slot >= MaxHardSlots) return;
	if (GMats.Num() <= Slot) GMats.SetNum(Slot + 1);
	FMatSlot& M = GMats[Slot];
	M.Base[3] = Opacity;
	M.UvXform[0] = UvOffU; M.UvXform[1] = UvOffV; M.UvXform[2] = UvScaleU; M.UvXform[3] = UvScaleV;
}

UE59H_API void ue59s_set_material_maps(int32 Slot, int32 NormalTex, int32 MrTex, int32 EmissiveTex, float NormalScale)
{
	if (Slot < 0 || Slot >= MaxHardSlots) return;
	if (GMats.Num() <= Slot) GMats.SetNum(Slot + 1);
	FMatSlot& M = GMats[Slot];
	M.NormalTexSlot = NormalTex; M.MrTexSlot = MrTex; M.EmissiveTexSlot = EmissiveTex; M.NormalScale = NormalScale;
}

UE59H_API void ue59s_set_material_order(int32 Slot, int32 RenderOrder)
{
	if (Slot < 0 || Slot >= MaxHardSlots) return;
	if (GMats.Num() <= Slot) GMats.SetNum(Slot + 1);
	GMats[Slot].RenderOrder = RenderOrder;
}

UE59H_API void ue59s_set_instance(int32 Id, int32 MeshSlot, int32 MatSlot, uint32 Flags, uint32 MatPtr)
{
	if (Id < 0 || Id >= MaxHardSlots || !MatPtr) return;
	if (GInstances.Num() <= Id) GInstances.SetNum(Id + 1);
	FInstanceSlot& Inst = GInstances[Id];
	Inst.MeshSlot = MeshSlot;
	Inst.MatSlot = MatSlot;
	Inst.Flags = Flags;
	FMemory::Memcpy(Inst.Mat, PtrFromU32(MatPtr), 64);
	Inst.bUsed = true;
}

UE59H_API void ue59s_set_instance_xform(int32 Id, uint32 MatPtr)
{
	if (!GInstances.IsValidIndex(Id) || !GInstances[Id].bUsed || !MatPtr) return;
	FMemory::Memcpy(GInstances[Id].Mat, PtrFromU32(MatPtr), 64);
}

UE59H_API void ue59s_set_instance_color(int32 Id, float R, float G, float B, float A)
{
	if (Id < 0 || Id >= MaxHardSlots) return;
	if (GInstances.Num() <= Id) GInstances.SetNum(Id + 1);
	GInstances[Id].Color[0] = R; GInstances[Id].Color[1] = G; GInstances[Id].Color[2] = B; GInstances[Id].Color[3] = A;
}

UE59H_API void ue59s_set_instance_visible(int32 Id, int32 Visible)
{
	if (!GInstances.IsValidIndex(Id) || !GInstances[Id].bUsed) return;
	if (Visible) GInstances[Id].Flags |= UE59_INST_VISIBLE;
	else GInstances[Id].Flags &= ~UE59_INST_VISIBLE;
}

UE59H_API void ue59s_clear_instances(void)
{
	for (FInstanceSlot& Inst : GInstances)
	{
		Inst = FInstanceSlot{};
	}
}

UE59H_API void ue59s_set_sky(float ZR, float ZG, float ZB, float HR, float HG, float HB)
{
	GSkyZenith = FVector3f(ZR, ZG, ZB);
	GSkyHorizon = FVector3f(HR, HG, HB);
}

UE59H_API void ue59s_set_clear(float R, float G, float B, float A, int32 DrawSky)
{
	GClearColor = FLinearColor(R * A, G * A, B * A, A);
	GUseCustomClear = true;
	GDrawSky = (DrawSky != 0);
}

UE59H_API void ue59s_set_fog(int32 Enabled, float R, float G, float B, float NearDist, float FarDist, float ExpDensity)
{
	GFogColorMode = FVector4f(R, G, B, !Enabled ? 0.0f : (ExpDensity > 0.0f ? 2.0f : 1.0f));
	GFogParams = FVector3f(NearDist, FarDist, ExpDensity);
}

UE59H_API void ue59s_set_backdrop(int32 TexA, int32 TexB, float BlendB, float ArcDeg, float Radius, float HorizonV)
{
	GBackdropTexA = TexA;
	GBackdropTexB = TexB;
	GBackdropBlendB = BlendB;
	if (GInited && ArcDeg > 1.0f && Radius > 1.0f)
	{
		RebuildBackdropCylinder(FRHICommandListImmediate::Get(), ArcDeg, Radius, HorizonV);
	}
}

UE59H_API void ue59s_set_planar_reflection(int32 Enabled, float PlaneY, float Strength, float TR, float TG, float TB)
{
	GReflEnabled = (Enabled != 0);
	GReflPlaneY = PlaneY;
	GReflStrength = FMath::Clamp(Strength, 0.0f, 1.0f);
	GReflTint = FVector3f(TR, TG, TB);
}

UE59H_API void ue59s_set_bloom(float Threshold, float Intensity)
{
	GBloomThreshold = Threshold;
	GBloomIntensity = FMath::Max(0.0f, Intensity);
	const bool bWant = (GBloomIntensity > 0.001f);
	if (bWant != GBloomRequested)
	{
		GBloomRequested = bWant;
		GReflTargetsReady = false;
	}
}

UE59H_API void ue59s_set_sun(float DX, float DY, float DZ, float SR, float SG, float SB, float SInt, float AR, float AG, float AB, float AInt, float KR, float KG, float KB)
{
	GSunDir = SafeNorm3(FVector3f(DX, DY, DZ));
	GSunCol = FVector3f(SR, SG, SB);
	GSunInt = SInt;
	GAmbCol = FVector3f(AR, AG, AB);
	GAmbInt = AInt;
	GSkyLightCol = FVector3f(KR, KG, KB);
}

UE59H_API void ue59s_set_shadow_bounds(float TX, float TY, float TZ, float Half, float Dist, float NearZ, float FarZ)
{
	GShadowTarget = FVector3f(TX, TY, TZ);
	GShadowHalf = FMath::Max(0.1f, Half);
	GShadowDist = FMath::Max(0.1f, Dist);
	GShadowNear = FMath::Max(0.001f, NearZ);
	GShadowFar = FMath::Max(GShadowNear + 0.1f, FarZ);
}

UE59H_API void ue59s_set_point_light(int32 Idx, float X, float Y, float Z, float R, float G, float B, float Intensity, float Range)
{
	if (Idx < 0 || Idx >= MaxPointLights) return;
	GPointLights[Idx] = { { X, Y, Z }, Range, { R, G, B }, Intensity };
}

UE59H_API void ue59s_set_spot_light(int32 Idx, float X, float Y, float Z, float DX, float DY, float DZ, float R, float G, float B, float Intensity, float Range, float CosOuter, float CosInner)
{
	if (Idx < 0 || Idx >= MaxSpotLights) return;
	if (CosInner < CosOuter + 1e-4f) CosInner = CosOuter + 1e-4f;
	const FVector3f D = SafeNorm3(FVector3f(DX, DY, DZ), FVector3f(0.0f, -1.0f, 0.0f));
	GSpotLights[Idx] = { { X, Y, Z }, Range, { D.X, D.Y, D.Z }, CosOuter, { R, G, B }, Intensity, CosInner };
}

UE59H_API void ue59s_set_camera(float EX, float EY, float EZ, float TX, float TY, float TZ, float FovYDeg, float NearZ, float FarZ)
{
	GCamEye = FVector3f(EX, EY, EZ);
	GCamTgt = FVector3f(TX, TY, TZ);
	GCamFov = FMath::Clamp(FovYDeg, 1.0f, 175.0f);
	GCamNear = FMath::Max(0.001f, NearZ);
	GCamFar = FMath::Max(GCamNear + 0.01f, FarZ);
	GCamOrtho = false;
	UpdateCameraMatrices();
}

UE59H_API void ue59s_set_camera_up(float UX, float UY, float UZ)
{
	GCamUp = SafeNorm3(FVector3f(UX, UY, UZ));
	UpdateCameraMatrices();
}

UE59H_API void ue59s_set_camera_view_offset(float ShiftX, float ShiftY)
{
	GFrustumOffX = ShiftX;
	GFrustumOffY = ShiftY;
	UpdateCameraMatrices();
}

UE59H_API void ue59s_set_camera_ortho(float EX, float EY, float EZ, float TX, float TY, float TZ, float L, float R, float B, float T, float NearZ, float FarZ)
{
	GCamEye = FVector3f(EX, EY, EZ);
	GCamTgt = FVector3f(TX, TY, TZ);
	GOrthoL = L; GOrthoR = R; GOrthoB = B; GOrthoT = T;
	GCamNear = NearZ; GCamFar = FarZ;
	GCamOrtho = true;
	UpdateCameraMatrices();
}

UE59H_API int32 ue59s_project(float WX, float WY, float WZ, uint32 OutNdcPtr)
{
	if (!OutNdcPtr) return 0;
	float* Out = static_cast<float*>(MutPtrFromU32(OutNdcPtr));
	const float* M = GViewProj.M;
	const float CX = M[0] * WX + M[4] * WY + M[8]  * WZ + M[12];
	const float CY = M[1] * WX + M[5] * WY + M[9]  * WZ + M[13];
	const float CZ = M[2] * WX + M[6] * WY + M[10] * WZ + M[14];
	const float CW = M[3] * WX + M[7] * WY + M[11] * WZ + M[15];
	if (FMath::Abs(CW) < 1e-6f) { Out[0] = Out[1] = Out[2] = 0.0f; return 0; }
	const float InvW = 1.0f / CW;
	Out[0] = CX * InvW;
	Out[1] = CY * InvW;
	// Map [0, 1] clip Z back to [-1, 1] NDC Z for compatibility with existing game projection math
	const float Z01 = CZ * InvW;
	Out[2] = Z01 * 2.0f - 1.0f;
	return (CW > 0.0f && Z01 > 0.0f && Z01 < 1.0f) ? 1 : 0;
}

UE59H_API void ue59s_unproject_ray(float NdcX, float NdcY, uint32 OutRayPtr)
{
	if (!OutRayPtr) return;
	float* Out = static_cast<float*>(MutPtrFromU32(OutRayPtr));
	const FVector3f Fwd = SafeNorm3(GCamTgt - GCamEye, FVector3f(0, 0, -1));
	FVector3f U = SafeNorm3(GCamUp);
	if (FMath::Abs(FVector3f::DotProduct(Fwd, U)) > 0.998f)
	{
		U = (FMath::Abs(Fwd.Z) < 0.9f) ? FVector3f(0, 0, -1) : FVector3f(1, 0, 0);
	}
	const FVector3f Right = SafeNorm3(FVector3f::CrossProduct(Fwd, U), FVector3f(1, 0, 0));
	const FVector3f Up = FVector3f::CrossProduct(Right, Fwd);
	if (GCamOrtho)
	{
		const float OX = 0.5f * (GOrthoL + GOrthoR) + NdcX * 0.5f * (GOrthoR - GOrthoL);
		const float OY = 0.5f * (GOrthoB + GOrthoT) + NdcY * 0.5f * (GOrthoT - GOrthoB);
		const FVector3f O = GCamEye + Right * OX + Up * OY;
		Out[0] = O.X; Out[1] = O.Y; Out[2] = O.Z;
		Out[3] = Fwd.X; Out[4] = Fwd.Y; Out[5] = Fwd.Z;
	}
	else
	{
		const float Aspect = (GHeight > 0) ? (float(GWidth) / float(GHeight)) : 1.0f;
		const float Th = FMath::Tan(FMath::DegreesToRadians(GCamFov * 0.5f));
		const FVector3f D = SafeNorm3(Fwd + Right * ((NdcX + GFrustumOffX) * Aspect * Th) + Up * ((NdcY + GFrustumOffY) * Th));
		Out[0] = GCamEye.X; Out[1] = GCamEye.Y; Out[2] = GCamEye.Z;
		Out[3] = D.X; Out[4] = D.Y; Out[5] = D.Z;
	}
}

UE59H_API void ue59s_set_vfx_buffers(uint32 GlowPtr, int32 GlowCount, uint32 PaperPtr, int32 PaperCount)
{
	if (GlowPtr && GlowCount > 0)
	{
		const int32 N = FMath::Min(GlowCount, MaxHardSlots);
		GGlowBuf.SetNumUninitialized(N);
		FMemory::Memcpy(GGlowBuf.GetData(), PtrFromU32(GlowPtr), SIZE_T(N) * sizeof(FVfxBillboard));
	}
	else GGlowBuf.Reset();

	if (PaperPtr && PaperCount > 0)
	{
		const int32 N = FMath::Min(PaperCount, MaxHardSlots);
		GPaperBuf.SetNumUninitialized(N);
		FMemory::Memcpy(GPaperBuf.GetData(), PtrFromU32(PaperPtr), SIZE_T(N) * sizeof(FVfxBillboard));
	}
	else GPaperBuf.Reset();
}

UE59H_API void ue59s_get_stats(uint32 DrawsPtr, uint32 TrisPtr, uint32 InstsPtr)
{
	if (DrawsPtr) *static_cast<int32*>(MutPtrFromU32(DrawsPtr)) = GStatDraws;
	if (TrisPtr)  *static_cast<int32*>(MutPtrFromU32(TrisPtr))  = GStatTris;
	if (InstsPtr) *static_cast<int32*>(MutPtrFromU32(InstsPtr)) = GStatInstances;
}

UE59H_API void ue59s_emit_metrics(void)
{
	const float AvgMs = (GStatFrames > 0 && GStatAccumTime > 0.0f) ? ((GStatAccumTime / float(GStatFrames)) * 1000.0f) : 16.67f;
	const float Fps = (AvgMs > 0.01f) ? (1000.0f / AvgMs) : 60.0f;
	EmitMetricsNow(Fps, AvgMs);
}

UE59H_API void ue59s_render(float DtSeconds)
{
	if (!GInited || !GViewport.IsValid()) return;
	if (DtSeconds > 0.0f && DtSeconds < 1.0f) GElapsedTime += DtSeconds;
	GStatDraws = GStatTris = GStatInstances = 0;

	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

	const FVector3f CamFwd = SafeNorm3(GCamTgt - GCamEye, FVector3f(0, 0, -1));
	FVector3f CamUpIn = SafeNorm3(GCamUp);
	if (FMath::Abs(FVector3f::DotProduct(CamFwd, CamUpIn)) > 0.998f)
	{
		CamUpIn = (FMath::Abs(CamFwd.Z) < 0.9f) ? FVector3f(0, 0, -1) : FVector3f(1, 0, 0);
	}
	const FVector3f CamRight = SafeNorm3(FVector3f::CrossProduct(CamFwd, CamUpIn), FVector3f(1, 0, 0));
	const FVector3f CamUp = FVector3f::CrossProduct(CamRight, CamFwd);
	const float Aspect = (GHeight > 0) ? (float(GWidth) / float(GHeight)) : 1.0f;
	const float TanHalfFov = FMath::Tan(FMath::DegreesToRadians(GCamFov * 0.5f));
	const bool bUseHdrBloom = GBloomRequested && GBloomIntensity > 0.001f;
	if (bUseHdrBloom) EnsureBloomTargets(RHICmdList);
	if (GReflEnabled) EnsureReflTargets(RHICmdList);

	// ---- Pass 1: Directional Sun Hardware PCF Shadow Map ----
	FMat4Col LightVP = M4Ident();
	if (GShadowRes > 0 && GShadowDepthTex.IsValid())
	{
		const FVector3f LightEye = GShadowTarget + GSunDir * GShadowDist;
		const FVector3f Up = (FMath::Abs(GSunDir.Y) > 0.96f) ? FVector3f(0, 0, 1) : FVector3f(0, 1, 0);
		LightVP = M4Mul(M4Ortho01(-GShadowHalf, GShadowHalf, -GShadowHalf, GShadowHalf, GShadowNear, GShadowFar), M4LookAt(LightEye, GShadowTarget, Up));

		const int32 ShadowBatches = GatherBatches(RHICmdList, true, false, false, GCamEye);
		FRHIRenderPassInfo ShadowPass(GShadowDepthTex, EDepthStencilTargetActions::ClearDepthStencil_StoreDepthStencil);
		RHICmdList.BeginRenderPass(ShadowPass, TEXT("SunShadow"));
		RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GShadowRes), float(GShadowRes), 1.0f);

		for (int32 b = 0; b < ShadowBatches; ++b)
		{
			const FBatchKey& BK = GBatches[b];
			const FMeshLod& Lod = GMeshes[BK.MeshSlot].Lods[BK.LodLevel];
			const FMatSlot& Mat = GMats[BK.MatSlot];
			const bool bSkin = (BK.SkinSlot >= 0);
			const bool bCutout = (Mat.Flags & UE59_MAT_ALPHA_CUTOUT) != 0;

			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = bSkin ? GShadowSkinDecl : GShadowDecl;
			Init.BoundShaderState.VertexShaderRHI = bSkin ? GShadowSkinVS : GShadowVS;
			Init.BoundShaderState.PixelShaderRHI = GShadowPS;
			Init.BlendState = TStaticBlendState<CW_NONE>::GetRHI();
			Init.RasterizerState = GetRasterState(Mat.Flags, BK.bNegDet, true);
			Init.DepthStencilState = TStaticDepthStencilState<true, CF_LessEqual>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			if (bSkin)
			{
				static FShadowSkinVSGlobals VData;
				VData.LightVP = LightVP;
				FMemory::Memcpy(VData.Bones, GSkinPalettes[BK.SkinSlot].Rows, sizeof(VData.Bones));
				FRHIBatchedShaderParameters& VP = RHICmdList.GetScratchShaderParameters();
				VP.SetShaderParameter(0, 0, sizeof(VData), &VData);
				RHICmdList.SetBatchedShaderParameters(GShadowSkinVS.GetReference(), VP);
			}
			else
			{
				FShadowVSGlobals VData;
				VData.LightVP = LightVP;
				FRHIBatchedShaderParameters& VP = RHICmdList.GetScratchShaderParameters();
				VP.SetShaderParameter(0, 0, sizeof(VData), &VData);
				RHICmdList.SetBatchedShaderParameters(GShadowVS.GetReference(), VP);
			}

			const bool bValidTex = bCutout && GTextures.IsValidIndex(Mat.TexSlot) && GTextures[Mat.TexSlot].bValid;
			FShadowPSGlobals PData;
			PData.Params = FVector4f(bCutout ? Mat.AlphaTest : 0.0f, bValidTex ? 1.0f : 0.0f, 0.0f, 0.0f);
			FRHIBatchedShaderParameters& PP = RHICmdList.GetScratchShaderParameters();
			PP.SetShaderParameter(0, 0, sizeof(PData), &PData);
			PP.SetShaderTexture(0, bValidTex ? GTextures[Mat.TexSlot].Tex : GDummyWhiteTex);
			PP.SetShaderSampler(0, bValidTex ? GetSamplerForFlags(GTextures[Mat.TexSlot].Flags) : GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GShadowPS.GetReference(), PP);

			RHICmdList.SetStreamSource(0, Lod.VB, 0);
			RHICmdList.SetStreamSource(1, GInstVB, uint32(BK.Offset) * sizeof(FInstanceGpu));
			RHICmdList.DrawIndexedPrimitive(Lod.IB, 0, 0, uint32(Lod.VertCount), 0, uint32(Lod.IndexCount / 3), uint32(BK.Count));
			GStatDraws++;
			GStatTris += (Lod.IndexCount / 3) * BK.Count;
		}
		RHICmdList.EndRenderPass();
	}

	// Helpers to draw sky+backdrop and scene geometry inside any open render pass
	auto DrawSkyAndBackdrop = [&](const FMat4Col& VP, const FVector3f& Eye, const FVector3f& Fwd, const FVector3f& Right, const FVector3f& Up, bool bHdr)
	{
		const bool bHasSolidClear = !GDrawSky && (GClearColor.R > 0.0f || GClearColor.G > 0.0f || GClearColor.B > 0.0f || GClearColor.A > 0.0f);
		if (GDrawSky || bHasSolidClear)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GEmptyDecl;
			Init.BoundShaderState.VertexShaderRHI = GFullVS;
			Init.BoundShaderState.PixelShaderRHI = GSkyPS;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FSkyPSGlobals PData;
			PData.CamFwdTan = FVector4f(Fwd.X, Fwd.Y, Fwd.Z, TanHalfFov);
			PData.CamRightAspect = FVector4f(Right.X, Right.Y, Right.Z, Aspect);
			PData.CamUpHdr = FVector4f(Up.X, Up.Y, Up.Z, (GDrawSky && bHdr) ? 1.0f : 0.0f);
			if (GDrawSky)
			{
				PData.Zenith = FVector4f(GSkyZenith.X, GSkyZenith.Y, GSkyZenith.Z, 1.0f);
				PData.Horizon = FVector4f(GSkyHorizon.X, GSkyHorizon.Y, GSkyHorizon.Z, 1.0f);
			}
			else
			{
				PData.Zenith = FVector4f(GClearColor.R, GClearColor.G, GClearColor.B, GClearColor.A);
				PData.Horizon = FVector4f(GClearColor.R, GClearColor.G, GClearColor.B, GClearColor.A);
			}
			FRHIBatchedShaderParameters& PP = RHICmdList.GetScratchShaderParameters();
			PP.SetShaderParameter(0, 0, sizeof(PData), &PData);
			RHICmdList.SetBatchedShaderParameters(GSkyPS.GetReference(), PP);
			RHICmdList.DrawPrimitive(0, 1, 1);
			GStatDraws++;
		}
		if (GBackdropVB.IsValid() && GBackdropIndexCount > 0 && GTextures.IsValidIndex(GBackdropTexA) && GTextures[GBackdropTexA].bValid)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GBackdropDecl;
			Init.BoundShaderState.VertexShaderRHI = GBackdropVS;
			Init.BoundShaderState.PixelShaderRHI = GBackdropPS;
			Init.BlendState = TStaticBlendState<CW_RGBA, BO_Add, BF_SourceAlpha, BF_InverseSourceAlpha, BO_Add, BF_One, BF_InverseSourceAlpha>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FBackdropVSGlobals VData;
			VData.ViewProj = VP;
			VData.CamPos = FVector4f(Eye.X, Eye.Y, Eye.Z, 0.0f);
			FRHIBatchedShaderParameters& VPar = RHICmdList.GetScratchShaderParameters();
			VPar.SetShaderParameter(0, 0, sizeof(VData), &VData);
			RHICmdList.SetBatchedShaderParameters(GBackdropVS.GetReference(), VPar);

			const bool bHasB = GTextures.IsValidIndex(GBackdropTexB) && GTextures[GBackdropTexB].bValid;
			FBackdropPSGlobals PData;
			PData.Params = FVector4f(GBackdropBlendB, bHasB ? 1.0f : 0.0f, bHdr ? 1.0f : 0.0f, 0.0f);
			FRHIBatchedShaderParameters& PPar = RHICmdList.GetScratchShaderParameters();
			PPar.SetShaderParameter(0, 0, sizeof(PData), &PData);
			PPar.SetShaderTexture(0, GTextures[GBackdropTexA].Tex);
			PPar.SetShaderSampler(0, GetSamplerForFlags(GTextures[GBackdropTexA].Flags));
			PPar.SetShaderTexture(1, bHasB ? GTextures[GBackdropTexB].Tex : GDummyWhiteTex);
			PPar.SetShaderSampler(1, bHasB ? GetSamplerForFlags(GTextures[GBackdropTexB].Flags) : GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GBackdropPS.GetReference(), PPar);

			RHICmdList.SetStreamSource(0, GBackdropVB, 0);
			RHICmdList.DrawIndexedPrimitive(GBackdropIB, 0, 0, 130, 0, uint32(GBackdropIndexCount / 3), 1);
			GStatDraws++;
			GStatTris += GBackdropIndexCount / 3;
		}
	};

	// Pre-fill constant frame portion of FScenePSGlobals
	static FScenePSGlobals BasePS;
	BasePS.SunDirShadow = FVector4f(GSunDir.X, GSunDir.Y, GSunDir.Z, (GShadowRes > 0) ? (1.0f / float(GShadowRes)) : 0.0f);
	BasePS.SunColInt = FVector4f(GSunCol.X, GSunCol.Y, GSunCol.Z, GSunInt);
	BasePS.AmbColInt = FVector4f(GAmbCol.X, GAmbCol.Y, GAmbCol.Z, GAmbInt);
	BasePS.SkyColShadow = FVector4f(GSkyLightCol.X, GSkyLightCol.Y, GSkyLightCol.Z, (GShadowRes > 0) ? 1.0f : 0.0f);
	BasePS.FogColorMode = GFogColorMode;
	for (int32 i = 0; i < MaxPointLights; ++i)
	{
		BasePS.PtPosRange[i] = FVector4f(GPointLights[i].Pos[0], GPointLights[i].Pos[1], GPointLights[i].Pos[2], GPointLights[i].Range);
		BasePS.PtColInt[i] = FVector4f(GPointLights[i].Col[0], GPointLights[i].Col[1], GPointLights[i].Col[2], GPointLights[i].Intensity);
	}
	for (int32 i = 0; i < MaxSpotLights; ++i)
	{
		BasePS.SpPosRange[i] = FVector4f(GSpotLights[i].Pos[0], GSpotLights[i].Pos[1], GSpotLights[i].Pos[2], GSpotLights[i].Range);
		BasePS.SpDirCosO[i] = FVector4f(GSpotLights[i].Dir[0], GSpotLights[i].Dir[1], GSpotLights[i].Dir[2], GSpotLights[i].CosOuter);
		BasePS.SpColInt[i] = FVector4f(GSpotLights[i].Col[0], GSpotLights[i].Col[1], GSpotLights[i].Col[2], GSpotLights[i].Intensity);
	}
	BasePS.SpCosI = FVector4f(GSpotLights[0].CosInner, GSpotLights[1].CosInner, GSpotLights[2].CosInner, GSpotLights[3].CosInner);

	auto DrawBatches = [&](int32 BatchCount, bool bTranslucentPass, bool bInvertWinding, const FMat4Col& VP, const FVector3f& CamPos, const FVector4f& ClipPlane, bool bReflActive, bool bHdr)
	{
		if (BatchCount <= 0) return;
		BasePS.CamPosTime = FVector4f(CamPos.X, CamPos.Y, CamPos.Z, GElapsedTime);
		BasePS.ClipPlane = ClipPlane;
		BasePS.ReflParams = FVector4f(GReflStrength, 1.0f / float(GWidth), 1.0f / float(GHeight), bReflActive ? 1.0f : 0.0f);
		BasePS.ReflTint = FVector4f(GReflTint.X, GReflTint.Y, GReflTint.Z, bHdr ? 1.0f : 0.0f);

		for (int32 b = 0; b < BatchCount; ++b)
		{
			const FBatchKey& BK = GBatches[b];
			const FMeshLod& Lod = GMeshes[BK.MeshSlot].Lods[BK.LodLevel];
			const FMatSlot& Mat = GMats[BK.MatSlot];
			const bool bSkin = (BK.SkinSlot >= 0);
			const bool bVC = BK.bHasVColor;
			const bool bFlipWinding = bInvertWinding ? !BK.bNegDet : BK.bNegDet;

			FVertexShaderRHIRef VS = bSkin ? (bVC ? GSceneSkinVColorVS : GSceneSkinVS) : (bVC ? GSceneVColorVS : GSceneVS);
			FVertexDeclarationRHIRef Decl = bSkin ? (bVC ? GSceneSkinVColorDecl : GSceneSkinDecl) : (bVC ? GSceneVColorDecl : GSceneDecl);

			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = Decl;
			Init.BoundShaderState.VertexShaderRHI = VS;
			Init.BoundShaderState.PixelShaderRHI = GScenePS;
			Init.BlendState = GetBlendState(Mat.Flags, bTranslucentPass);
			Init.RasterizerState = GetRasterState(Mat.Flags, bFlipWinding, false);
			Init.DepthStencilState = GetDepthState(Mat.Flags, bTranslucentPass);
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			if (bSkin)
			{
				static FSceneSkinVSGlobals VData;
				VData.ViewProj = VP;
				VData.LightVP = LightVP;
				FMemory::Memcpy(VData.Bones, GSkinPalettes[BK.SkinSlot].Rows, sizeof(VData.Bones));
				FRHIBatchedShaderParameters& VPar = RHICmdList.GetScratchShaderParameters();
				VPar.SetShaderParameter(0, 0, sizeof(VData), &VData);
				RHICmdList.SetBatchedShaderParameters(VS.GetReference(), VPar);
			}
			else
			{
				FSceneVSGlobals VData;
				VData.ViewProj = VP;
				VData.LightVP = LightVP;
				FRHIBatchedShaderParameters& VPar = RHICmdList.GetScratchShaderParameters();
				VPar.SetShaderParameter(0, 0, sizeof(VData), &VData);
				RHICmdList.SetBatchedShaderParameters(VS.GetReference(), VPar);
			}

			const bool bHasAlbedo = GTextures.IsValidIndex(Mat.TexSlot) && GTextures[Mat.TexSlot].bValid;
			const bool bHasNormal = GTextures.IsValidIndex(Mat.NormalTexSlot) && GTextures[Mat.NormalTexSlot].bValid;
			const bool bHasMR     = GTextures.IsValidIndex(Mat.MrTexSlot) && GTextures[Mat.MrTexSlot].bValid;
			const bool bHasEm     = GTextures.IsValidIndex(Mat.EmissiveTexSlot) && GTextures[Mat.EmissiveTexSlot].bValid;

			BasePS.BaseColor = FVector4f(Mat.Base[0], Mat.Base[1], Mat.Base[2], Mat.Base[3]);
			BasePS.UvXform = FVector4f(Mat.UvXform[0], Mat.UvXform[1], Mat.UvXform[2], Mat.UvXform[3]);
			BasePS.PbrParams = FVector4f(Mat.Roughness, Mat.Metalness, Mat.AlphaTest, Mat.NormalScale);
			BasePS.EmissiveParams = FVector4f(Mat.Emissive[0], Mat.Emissive[1], Mat.Emissive[2], Mat.EmissiveIntensity);
			BasePS.Flags0[0] = Mat.Flags;
			BasePS.Flags0[1] = bHasAlbedo ? 1u : 0u;
			BasePS.Flags0[2] = (bHasAlbedo && (GTextures[Mat.TexSlot].Flags & UE59_TEX_SRGB)) ? 1u : 0u;
			BasePS.Flags0[3] = bHdr ? 1u : 0u;
			BasePS.MapFlags[0] = bHasNormal ? 1u : 0u;
			BasePS.MapFlags[1] = bHasMR ? 1u : 0u;
			BasePS.MapFlags[2] = bHasEm ? 1u : 0u;
			BasePS.MapFlags[3] = (bHasEm && (GTextures[Mat.EmissiveTexSlot].Flags & UE59_TEX_SRGB)) ? 1u : 0u;
			const float TexInvW = bHasAlbedo ? (1.0f / float(FMath::Max(2, GTextures[Mat.TexSlot].Width))) : (1.0f / 2048.0f);
			BasePS.FogParams = FVector4f(GFogParams.X, GFogParams.Y, GFogParams.Z, TexInvW);

			FRHIBatchedShaderParameters& PPar = RHICmdList.GetScratchShaderParameters();
			PPar.SetShaderParameter(0, 0, sizeof(BasePS), &BasePS);
			PPar.SetShaderTexture(0, bHasAlbedo ? GTextures[Mat.TexSlot].Tex : GDummyWhiteTex);
			PPar.SetShaderSampler(0, bHasAlbedo ? GetSamplerForFlags(GTextures[Mat.TexSlot].Flags) : GLinearClampSampler);
			PPar.SetShaderTexture(1, GShadowDepthTex);
			PPar.SetShaderSampler(1, GShadowCompareSampler);
			PPar.SetShaderTexture(2, (bReflActive && GReflColorTex.IsValid()) ? GReflColorTex : GDummyWhiteTex);
			PPar.SetShaderSampler(2, GLinearClampSampler);
			PPar.SetShaderTexture(3, bHasNormal ? GTextures[Mat.NormalTexSlot].Tex : GDummyWhiteTex);
			PPar.SetShaderSampler(3, bHasNormal ? GetSamplerForFlags(GTextures[Mat.NormalTexSlot].Flags) : GLinearClampSampler);
			PPar.SetShaderTexture(4, bHasMR ? GTextures[Mat.MrTexSlot].Tex : GDummyWhiteTex);
			PPar.SetShaderSampler(4, bHasMR ? GetSamplerForFlags(GTextures[Mat.MrTexSlot].Flags) : GLinearClampSampler);
			PPar.SetShaderTexture(5, bHasEm ? GTextures[Mat.EmissiveTexSlot].Tex : GDummyWhiteTex);
			PPar.SetShaderSampler(5, bHasEm ? GetSamplerForFlags(GTextures[Mat.EmissiveTexSlot].Flags) : GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GScenePS.GetReference(), PPar);

			RHICmdList.SetStreamSource(0, Lod.VB, 0);
			RHICmdList.SetStreamSource(1, GInstVB, uint32(BK.Offset) * sizeof(FInstanceGpu));
			if (bVC) RHICmdList.SetStreamSource(2, Lod.ColorVB, 0);
			RHICmdList.DrawIndexedPrimitive(Lod.IB, 0, 0, uint32(Lod.VertCount), 0, uint32(Lod.IndexCount / 3), uint32(BK.Count));
			GStatDraws++;
			GStatTris += (Lod.IndexCount / 3) * BK.Count;
			GStatInstances += BK.Count;
		}
	};

	const FLinearColor EffClear = GUseCustomClear
		? GClearColor
		: FLinearColor(GSkyHorizon.X, GSkyHorizon.Y, GSkyHorizon.Z, 1.0f);

	// ---- Pass 1.5: Optional Half-Res Mirrored Planar Reflection Pass ----
	if (GReflEnabled && GReflColorTex.IsValid() && GReflDepthTex.IsValid())
	{
		FMat4Col MirrorY = M4Ident();
		MirrorY.M[5] = -1.0f;
		MirrorY.M[13] = 2.0f * GReflPlaneY;
		const FMat4Col ReflVP = M4Mul(GProj, M4Mul(GView, MirrorY));
		const FVector3f ReflEye(GCamEye.X, 2.0f * GReflPlaneY - GCamEye.Y, GCamEye.Z);
		const FVector3f ReflFwd(CamFwd.X, -CamFwd.Y, CamFwd.Z);
		const FVector3f ReflRight(CamRight.X, -CamRight.Y, CamRight.Z);
		const FVector3f ReflUp(CamUp.X, -CamUp.Y, CamUp.Z);
		const FVector4f ReflClip(0.0f, 1.0f, 0.0f, -GReflPlaneY);

		const int32 ReflBatches = GatherBatches(RHICmdList, false, false, true, ReflEye);
		FRHIRenderPassInfo ReflPass(GReflColorTex, ERenderTargetActions::Clear_Store, GReflDepthTex, EDepthStencilTargetActions::ClearDepthStencil_DontStoreDepthStencil);
		RHICmdList.BeginRenderPass(ReflPass, TEXT("PlanarRefl"));
		RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GReflW), float(GReflH), 1.0f);
		DrawSkyAndBackdrop(ReflVP, ReflEye, ReflFwd, ReflRight, ReflUp, bUseHdrBloom);
		DrawBatches(ReflBatches, false, true, ReflVP, ReflEye, ReflClip, false, bUseHdrBloom);
		RHICmdList.EndRenderPass();
	}

	// ---- Pass 2: Main Forward Scene (into HDR RT when bloom active, or directly into BackBuffer) ----
	FTextureRHIRef BackBuffer = RHIGetViewportBackBuffer(GViewport);
	FTextureRHIRef MainTarget = bUseHdrBloom ? GHdrColorTex : BackBuffer;

	// Gather opaque & translucent batches upfront (so we don't LockBuffer GInstVB while a WebGPU render pass is open!)
	// Note: upload opaque pass first, then translucent pass in a separate Load_Store pass if translucent exists, so GInstVB never collides mid-pass.
	const int32 OpaqueBatches = GatherBatches(RHICmdList, false, false, false, GCamEye);
	{
		FRHIRenderPassInfo MainPass(MainTarget, ERenderTargetActions::Clear_Store, GMainDepthTex, EDepthStencilTargetActions::ClearDepthStencil_StoreDepthStencil);
		RHICmdList.BeginRenderPass(MainPass, TEXT("MainOpaque"));
		RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GWidth), float(GHeight), 1.0f);
		DrawSkyAndBackdrop(GViewProj, GCamEye, CamFwd, CamRight, CamUp, bUseHdrBloom);
		DrawBatches(OpaqueBatches, false, false, GViewProj, GCamEye, FVector4f(0, 0, 0, 0), GReflEnabled && GReflColorTex.IsValid(), bUseHdrBloom);
		RHICmdList.EndRenderPass();
	}

	const int32 TransBatches = GatherBatches(RHICmdList, false, true, false, GCamEye);
	const bool bHasVfx = (GGlowBuf.Num() > 0 || GPaperBuf.Num() > 0);
	if (TransBatches > 0 || bHasVfx)
	{
		// Upload VFX instance buffer before opening translucent pass
		if (bHasVfx)
		{
			const int32 TotalVfx = GPaperBuf.Num() + GGlowBuf.Num();
			if (TotalVfx > GVfxInstVBCap || !GVfxInstVB.IsValid())
			{
				GVfxInstVBCap = FMath::Max(64, int32(FMath::RoundUpToPowerOfTwo(uint32(TotalVfx))));
				GVfxInstVB = RHICmdList.CreateBuffer(FRHIBufferCreateDesc::CreateVertex(TEXT("VfxInstVB"), uint32(GVfxInstVBCap) * sizeof(FVfxBillboard))
					.AddUsage(EBufferUsageFlags::Dynamic).SetInitialState(ERHIAccess::VertexOrIndexBuffer));
			}
			const uint32 TotalBytes = uint32(TotalVfx) * sizeof(FVfxBillboard);
			if (uint8* Dst = static_cast<uint8*>(RHICmdList.LockBuffer(GVfxInstVB, 0, TotalBytes, RLM_WriteOnly)))
			{
				if (GPaperBuf.Num() > 0) FMemory::Memcpy(Dst, GPaperBuf.GetData(), SIZE_T(GPaperBuf.Num()) * sizeof(FVfxBillboard));
				if (GGlowBuf.Num() > 0)  FMemory::Memcpy(Dst + SIZE_T(GPaperBuf.Num()) * sizeof(FVfxBillboard), GGlowBuf.GetData(), SIZE_T(GGlowBuf.Num()) * sizeof(FVfxBillboard));
				RHICmdList.UnlockBuffer(GVfxInstVB);
			}
		}

		FRHIRenderPassInfo TransPass(MainTarget, ERenderTargetActions::Load_Store, GMainDepthTex, EDepthStencilTargetActions::LoadDepthStencil_DontStoreDepthStencil);
		RHICmdList.BeginRenderPass(TransPass, TEXT("MainTranslucentVfx"));
		RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GWidth), float(GHeight), 1.0f);
		if (TransBatches > 0)
		{
			DrawBatches(TransBatches, true, false, GViewProj, GCamEye, FVector4f(0, 0, 0, 0), GReflEnabled && GReflColorTex.IsValid(), bUseHdrBloom);
		}
		if (bHasVfx)
		{
			FVfxVSGlobals VData;
			VData.ViewProj = GViewProj;
			VData.CamRight = FVector4f(CamRight.X, CamRight.Y, CamRight.Z, 0.0f);
			VData.CamUp = FVector4f(CamUp.X, CamUp.Y, CamUp.Z, 0.0f);

			auto DrawVfxBatch = [&](int32 Offset, int32 Count, bool bGlow)
			{
				if (Count <= 0) return;
				FGraphicsPipelineStateInitializer Init;
				RHICmdList.ApplyCachedRenderTargets(Init);
				Init.BoundShaderState.VertexDeclarationRHI = GVfxDecl;
				Init.BoundShaderState.VertexShaderRHI = GVfxVS;
				Init.BoundShaderState.PixelShaderRHI = GVfxPS;
				Init.BlendState = bGlow
					? TStaticBlendState<CW_RGBA, BO_Add, BF_One, BF_One, BO_Add, BF_Zero, BF_One>::GetRHI()
					: TStaticBlendState<CW_RGBA, BO_Add, BF_SourceAlpha, BF_InverseSourceAlpha, BO_Add, BF_One, BF_InverseSourceAlpha>::GetRHI();
				Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				Init.DepthStencilState = TStaticDepthStencilState<false, CF_LessEqual>::GetRHI();
				Init.PrimitiveType = PT_TriangleStrip;
				SetGraphicsPipelineState(RHICmdList, Init, 0);

				FRHIBatchedShaderParameters& VPar = RHICmdList.GetScratchShaderParameters();
				VPar.SetShaderParameter(0, 0, sizeof(VData), &VData);
				RHICmdList.SetBatchedShaderParameters(GVfxVS.GetReference(), VPar);

				FVfxPSGlobals PData;
				PData.Params = FVector4f(bGlow ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f);
				FRHIBatchedShaderParameters& PPar = RHICmdList.GetScratchShaderParameters();
				PPar.SetShaderParameter(0, 0, sizeof(PData), &PData);
				RHICmdList.SetBatchedShaderParameters(GVfxPS.GetReference(), PPar);

				RHICmdList.SetStreamSource(0, GVfxQuadVB, 0);
				RHICmdList.SetStreamSource(1, GVfxInstVB, uint32(Offset) * sizeof(FVfxBillboard));
				RHICmdList.DrawPrimitive(0, 2, uint32(Count));
				GStatDraws++;
				GStatTris += 2 * Count;
			};
			DrawVfxBatch(0, GPaperBuf.Num(), false);
			DrawVfxBatch(GPaperBuf.Num(), GGlowBuf.Num(), true);
		}
		RHICmdList.EndRenderPass();
	}

	// ---- Pass 3: Optional 4-Mip Dual-Kawase Bloom + Composite to BackBuffer ----
	if (bUseHdrBloom && GHdrColorTex.IsValid())
	{
		FTextureRHIRef SrcTex = GHdrColorTex;
		int32 SW = GWidth, SH = GHeight;
		for (int32 i = 0; i < 4; ++i)
		{
			FRHIRenderPassInfo Pass(GBloomTex[i], ERenderTargetActions::DontLoad_Store);
			RHICmdList.BeginRenderPass(Pass, TEXT("BloomDown"));
			RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GBloomW[i]), float(GBloomH[i]), 1.0f);
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GEmptyDecl;
			Init.BoundShaderState.VertexShaderRHI = GFullVS;
			Init.BoundShaderState.PixelShaderRHI = GBloomDownPS;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FBloomDownPSGlobals PData;
			PData.Params = FVector4f(1.0f / float(SW), 1.0f / float(SH), (i == 0) ? 1.0f : 0.0f, GBloomThreshold);
			FRHIBatchedShaderParameters& PP = RHICmdList.GetScratchShaderParameters();
			PP.SetShaderParameter(0, 0, sizeof(PData), &PData);
			PP.SetShaderTexture(0, SrcTex);
			PP.SetShaderSampler(0, GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GBloomDownPS.GetReference(), PP);
			RHICmdList.DrawPrimitive(0, 1, 1);
			RHICmdList.EndRenderPass();
			SrcTex = GBloomTex[i]; SW = GBloomW[i]; SH = GBloomH[i];
			GStatDraws++;
		}
		for (int32 i = 2; i >= 0; --i)
		{
			FRHIRenderPassInfo Pass(GBloomTex[i], ERenderTargetActions::Load_Store);
			RHICmdList.BeginRenderPass(Pass, TEXT("BloomUp"));
			RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GBloomW[i]), float(GBloomH[i]), 1.0f);
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GEmptyDecl;
			Init.BoundShaderState.VertexShaderRHI = GFullVS;
			Init.BoundShaderState.PixelShaderRHI = GBloomUpPS;
			Init.BlendState = TStaticBlendState<CW_RGBA, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_One>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FBloomUpPSGlobals PData;
			PData.Params = FVector4f(1.0f / float(GBloomW[i + 1]), 1.0f / float(GBloomH[i + 1]), 0.0f, 0.0f);
			FRHIBatchedShaderParameters& PP = RHICmdList.GetScratchShaderParameters();
			PP.SetShaderParameter(0, 0, sizeof(PData), &PData);
			PP.SetShaderTexture(0, GBloomTex[i + 1]);
			PP.SetShaderSampler(0, GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GBloomUpPS.GetReference(), PP);
			RHICmdList.DrawPrimitive(0, 1, 1);
			RHICmdList.EndRenderPass();
			GStatDraws++;
		}
		{
			FRHIRenderPassInfo Pass(BackBuffer, ERenderTargetActions::DontLoad_Store);
			RHICmdList.BeginRenderPass(Pass, TEXT("BloomComposite"));
			RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GWidth), float(GHeight), 1.0f);
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GEmptyDecl;
			Init.BoundShaderState.VertexShaderRHI = GFullVS;
			Init.BoundShaderState.PixelShaderRHI = GCompositePS;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FCompositePSGlobals PData;
			PData.Params = FVector4f(GBloomIntensity, 0.0f, 0.0f, 0.0f);
			FRHIBatchedShaderParameters& PP = RHICmdList.GetScratchShaderParameters();
			PP.SetShaderParameter(0, 0, sizeof(PData), &PData);
			PP.SetShaderTexture(0, GHdrColorTex);
			PP.SetShaderSampler(0, GLinearClampSampler);
			PP.SetShaderTexture(1, GBloomTex[0]);
			PP.SetShaderSampler(1, GLinearClampSampler);
			RHICmdList.SetBatchedShaderParameters(GCompositePS.GetReference(), PP);
			RHICmdList.DrawPrimitive(0, 1, 1);
			RHICmdList.EndRenderPass();
			GStatDraws++;
		}
	}

	RHICmdList.EndDrawingViewport(GViewport, FRHIPresentArgs(0, true, false));
	RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);

	GStatAccumTime += DtSeconds;
	GStatFrames++;
	if (GStatAccumTime >= 0.5f && GStatFrames > 0)
	{
		const float AvgMs = (GStatAccumTime / float(GStatFrames)) * 1000.0f;
		const float Fps = (AvgMs > 0.01f) ? (1000.0f / AvgMs) : 0.0f;
		EmitMetricsNow(Fps, AvgMs);
		GStatAccumTime = 0.0f;
		GStatFrames = 0;
	}
}

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	// Library-mode Floor 0 UE 5.9 RHI runtime: JS invokes _ue59s_init / _ue59s_render directly.
	return 0;
}
