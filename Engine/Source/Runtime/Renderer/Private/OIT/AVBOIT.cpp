// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*
	Adaptive Voxel-Based Order Independent Transparency.

	Implementation of Adaptive Voxel-Based Order Independent Transparency for both Nanite and non-Nanite translucency.
	
	Reference:
	  [Drobot 2025, "Adaptive Voxel-Based Order Independent Transparency", Advances in Real-Time Rendering, SIGGRAPH 2025]
*/

#include "AVBOIT.h"
#include "ShaderFeatureMask.h"
#include "AVBOITExtinctionPass.h"
#include "OIT.h"
#include "BasePassRendering.h"
#include "ComponentRecreateRenderStateContext.h"
#include "DeferredShadingRenderer.h"
#include "Materials/MaterialRenderProxy.h"
#include "Nanite/NaniteTranslucency.h"
#include "PixelShaderUtils.h"
#include "RenderGraphUtils.h"
#include "RenderUtils.h"
#include "ScenePrivate.h"
#include "SceneRendering.h"
#include "SceneTextures.h"
#include "ScreenPass.h"
#include "SystemTextures.h"
#include "TranslucentRendering.h"

#include <atomic>

DECLARE_GPU_STAT(AVBOIT);

static TAutoConsoleVariable<int32> CVarAVBOITSupport(
	TEXT("r.AVBOIT.Support"),
	1,
	TEXT("Whether the AVBOIT shader permutations are compiled (enabled by default). Read-only, requires restart.\n")
	TEXT("With this off, r.OIT.Method 1 falls back to standard sorted translucency."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe
);

// Per-path runtime opt-in. Either path can use OIT while the other renders conventionally; both off falls back to
// standard translucency. Default: Nanite on, non-Nanite off.
static TAutoConsoleVariable<int32> CVarAVBOITNanite(
	TEXT("r.AVBOIT.Nanite"),
	1,
	TEXT("Apply AVBOIT to Nanite translucency (1 = on, default). When off, Nanite translucency uses conventional blending."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITNonNanite(
	TEXT("r.AVBOIT.NonNanite"),
	0,
	TEXT("Apply AVBOIT to non-Nanite translucency (0 = off, default). When off, non-Nanite translucency uses conventional blending."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITPixelSize(
	TEXT("r.AVBOIT.PixelSize"),
	8,
	TEXT("Froxel XY footprint in pixels (extinction prepass resolution divider)."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITPhysicalSlices(
	TEXT("r.AVBOIT.PhysicalSlices"),
	128,
	TEXT("Physical froxel slice count. Rounded to a multiple of 4 (scalar volume packs 4 slices per uint32)."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITVirtualSlices(
	TEXT("r.AVBOIT.VirtualSlices"),
	2048,
	TEXT("Maximum virtual slice count for the adaptive depth warp. Halved until occupied slices fit the physical budget."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITAdaptive(
	TEXT("r.AVBOIT.Adaptive"),
	1,
	TEXT("1 = adaptive depth-warp LUT packs occupied virtual slices into the physical volume (AVBOIT).\n")
	TEXT("0 = plain logarithmic distribution over the physical slices (VBOIT)."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITRGB(
	TEXT("r.AVBOIT.RGB"),
	1,
	TEXT("Enable the chromatic (colored) transmittance volume for tinted glass / modulate materials."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarAVBOITMaxDistance(
	TEXT("r.AVBOIT.MaxDistance"),
	20000.0f,
	TEXT("Far plane clamp for the froxel depth curve, in cm. The effective far plane also shrinks to the farthest visible translucent bounds."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarAVBOITDepthDistributionScale(
	TEXT("r.AVBOIT.DepthDistributionScale"),
	32.0f,
	TEXT("Linearization factor of the logarithmic slice distribution (higher = more uniform slice spacing)."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarAVBOITSampleBias(
	TEXT("r.AVBOIT.SampleBias"),
	0.0f,
	TEXT("Transmittance LUT sample bias in physical slices. The LUT already excludes the sampled slice, so 0 is\n")
	TEXT("self-occlusion free; negative values skip real occluders in front."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITSamplePointZ(
	TEXT("r.AVBOIT.SamplePointZ"),
	0,
	TEXT("Transmittance LUT filtering along depth.\n")
	TEXT(" 0: linear (default). Keeps occluders sharing the sampled slice; loses depth order within it.\n")
	TEXT(" 1: point. No own-slice contribution, but the weight steps at slice boundaries."),
	ECVF_RenderThreadSafe
);

#if AVBOIT_SPLAT_COVERAGE
static TAutoConsoleVariable<int32> CVarAVBOITSplatCoverage(
	TEXT("r.AVBOIT.SplatCoverage"),
	1,
	TEXT("Weight the extinction splat by the covered froxel fraction (requires AVBOIT_SPLAT_COVERAGE).\n")
	TEXT(" 0: binary froxel coverage\n")
	TEXT(" 1: coverage weighted (default)"),
	ECVF_RenderThreadSafe
);
#endif

static TAutoConsoleVariable<int32> CVarAVBOITEarlyOut(
	TEXT("r.AVBOIT.EarlyOut"),
	1,
	TEXT("Populate scene depth with tile quads at the zero-transmittance depth so HiZ culls translucent pixels behind opaque smoke.\n")
	TEXT("Note: this intentionally moves scene depth to the zero-transmittance plane for fully extinct pixels."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarAVBOITEarlyOutThreshold(
	TEXT("r.AVBOIT.EarlyOutThreshold"),
	0.004f,
	TEXT("Transmittance below this value is treated as fully opaque for early-out and integration cut-off."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITHighPrecisionLUT(
	TEXT("r.AVBOIT.HighPrecisionLUT"),
	0,
	TEXT("1 = FP16 transmittance integral LUT (banding comparisons), 0 = RGBA8 (paper default)."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITAsyncCompute(
	TEXT("r.AVBOIT.AsyncCompute"),
	1,
	TEXT("Run the froxel volume clears and the transmittance integration on the async compute queue, overlapping the deferred lighting work between the extinction prepass and translucency."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITWaveMergeSplat(
	TEXT("r.AVBOIT.WaveMergeSplat"),
	0,
	TEXT("Merge extinction splat contributions across wave lanes that target the same froxel word before the atomic (SM6 wave ops). Reduces atomic contention under heavy particle overdraw."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITGPUOccupancy(
	TEXT("r.AVBOIT.GPUOccupancy"),
	1,
	TEXT("Build the adaptive depth-warp occupancy on the GPU from per-instance GPUScene bounds (tighter slice allocation for instanced content, no CPU marking loop).\n")
	TEXT("0 falls back to the CPU primitive-bounds path for A/B comparison. Only applies when r.AVBOIT.Adaptive is on."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITCompositeBackChromatic(
	TEXT("r.AVBOIT.CompositeBackChromatic"),
	1,
	TEXT("How the immediate composite-back path (main translucency drawn to a separate target and composited straight back\n")
	TEXT("to scene color, e.g. downsampled translucency with AllowTranslucencyAfterDOF off) applies AVBOIT transmittance.\n")
	TEXT(" 1: Chromatic. Compose into a fresh scene color reading real scene color + the per-channel modulate texture\n")
	TEXT("    (Scene*T + Color per channel) then copy back. Keeps colored transmittance; costs one extra full-res copy.\n")
	TEXT(" 0: Monochrome. Fold per-channel transmittance to a single alpha and use the in-place single-source blend.\n")
	TEXT("    Cheaper, but tinted glass attenuates the background achromatically in this path only."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITChromaSkew(
	TEXT("r.AVBOIT.ChromaSkew"),
	0,
	TEXT("Memory-constrained colored transmittance (Drobot 2025, \"Adaptive Voxel-Based OIT\", p.132).\n")
	TEXT("Drops the RGB froxel volume (monochrome transmittance integral) and instead recovers color at\n")
	TEXT("resolve from the per-pixel accumulated RGB extinction: the resolved transparency is tinted by the\n")
	TEXT("luma-normalized transmittance chromaticity while the background is attenuated monochromatically.\n")
	TEXT("Cheaper than the full RGB volume; cannot resolve depth-dependent color occlusion. Overrides r.AVBOIT.RGB."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAVBOITDebugWeightOutput(
	TEXT("r.AVBOIT.DebugWeightOutput"),
	0,
	TEXT("Debug: translucent draws output one accumulation term raw:\n")
	TEXT(" 1: Sampled transmittance weight (white = 1)\n")
	TEXT(" 2: EventAdd (lit color before weighting)\n")
	TEXT(" 3: EventMul (transmittance filter)\n")
	TEXT(" 4: physical slice coordinate heat gradient (red = near .. blue = far)"),
	ECVF_RenderThreadSafe
);

namespace AVBOIT
{

bool IsSupportedForProject(EShaderPlatform Platform)
{
	// Single source of truth shared with the PROJECT_AVBOIT shader define and
	// the shader map DDC key (see RenderUtils.cpp).
	return DoesProjectSupportAVBOIT(Platform);
}

bool ShouldCompositeBackChromatic()
{
	return CVarAVBOITCompositeBackChromatic.GetValueOnRenderThread() != 0;
}

bool IsChromaSkewEnabled()
{
	return CVarAVBOITChromaSkew.GetValueOnRenderThread() != 0;
}

bool IsNaniteTranslucencyEnabled()
{
	return CVarAVBOITNanite.GetValueOnAnyThread() != 0;
}

bool IsNonNaniteTranslucencyEnabled()
{
	return CVarAVBOITNonNanite.GetValueOnAnyThread() != 0;
}

bool IsEnabledForView(const FSceneViewFamily& ViewFamily, EShaderPlatform Platform)
{
	if (IsShaderFeatureDisabledForTarget(Platform, UE::ShaderFeatureMask::DesktopMiscExtras))
	{
		return false;
	}
	// AnyThread: called from parallel relevance tasks as well as the render thread.
	return OIT::GetMethod() == EOITMethod::AVBOIT
		&& IsSupportedForProject(Platform)
		&& ViewFamily.EngineShowFlags.Translucency
		&& !ViewFamily.UseDebugViewPS()
		&& (IsNaniteTranslucencyEnabled() || IsNonNaniteTranslucencyEnabled());	// Both paths off = fall back to standard translucency.
}

bool IsEnabled(const FViewInfo& View)
{
	// The accumulation targets are single-sample. Mirror the MLAB OIT path (OIT::IsSortedPixelsEnabled) and disable
	// under MSAA rather than binding single-sample color against the MSAA translucency depth target.
	return IsEnabledForView(*View.Family, View.GetShaderPlatform())
		&& View.AntiAliasingMethod != EAntiAliasingMethod::AAM_MSAA;
}

FRHIBlendState* GetAccumulationBlendState()
{
	// MRT0 = sum(Ci * wi), MRT1 = sum(ai * wi), MRT2 = sum(-log(1 - ai)):
	// pure additive accumulation on all three targets (all R11G11B10, no alpha).
	return TStaticBlendState<
		CW_RGB, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_One,
		CW_RGB, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_One,
		CW_RGB, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_One>::GetRHI();
}

bool ShouldApplyToTranslucencyPass(ETranslucencyPass::Type TranslucencyPass)
{
	switch (TranslucencyPass)
	{
	case ETranslucencyPass::TPT_TranslucencyStandard:
	case ETranslucencyPass::TPT_TranslucencyAfterDOF:
	case ETranslucencyPass::TPT_TranslucencyAfterMotionBlur:
	case ETranslucencyPass::TPT_AllTranslucency:
		return true;
	default:
		// Modulate buckets keep dual blending against the parent bucket's color texture.
		// Holdout keeps its background-visibility accumulation.
		return false;
	}
}

int32 GetPixelSize()
{
	return FMath::Clamp(CVarAVBOITPixelSize.GetValueOnRenderThread(), 1, 32);
}

float GetEarlyOutThreshold()
{
	return FMath::Clamp(CVarAVBOITEarlyOutThreshold.GetValueOnRenderThread(), 1.0f / 1024.0f, 0.5f);
}

// Volume clears and integration have no graphics-pass dependencies besides the extinction splat, so on 
// hardware with a real async queue they overlap the opaque/lighting work recorded around them.
static ERDGPassFlags GetComputePassFlags()
{
	const bool bAsyncCompute = GSupportsEfficientAsyncCompute && CVarAVBOITAsyncCompute.GetValueOnRenderThread() != 0;
	return bAsyncCompute ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::Compute;
}

// Matches AVBOITVirtualSliceFromDepth in AVBOITCommon.ush.
static float VirtualSliceFromDepth(float SceneDepth, const FVector4f& DepthCurve, int32 SliceCount)
{
	const float Slice = FMath::Log2(FMath::Max(SceneDepth * DepthCurve.X + DepthCurve.Y, 1e-8f)) * DepthCurve.Z;
	return FMath::Clamp(Slice, 0.0f, float(SliceCount) - 0.001f);
}

// CalculateGridZParams' distribution scale is slices per octave, tuned for ~128 slices; at thousands of virtual slices
// it degenerates (exp2(2048 / 32) = 2^64). Shape the curve at the reference count and subdivide it uniformly.
static constexpr int32 DepthCurveReferenceSliceCount = 128;

static FVector4f MakeDepthCurve(float NearPlane, float FarPlane, int32 SliceCount)
{
	const FVector ZParams = CalculateGridZParams(NearPlane, FarPlane, CVarAVBOITDepthDistributionScale.GetValueOnRenderThread(), DepthCurveReferenceSliceCount);
	const double SliceScale = double(SliceCount) / double(DepthCurveReferenceSliceCount);
	return FVector4f(float(ZParams.X), float(ZParams.Y), float(ZParams.Z * SliceScale), FarPlane);
}

// GPU occupancy voxelization (r.AVBOIT.GPUOccupancy).
// Marks virtual slice coverage from per-instance GPUScene bounds.
class FAVBOITOccupancyMarkCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FAVBOITOccupancyMarkCS);
	SHADER_USE_PARAMETER_STRUCT(FAVBOITOccupancyMarkCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, PrimitiveIDs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWOccupancyBits)
		SHADER_PARAMETER(FVector4f, DepthCurve)
		SHADER_PARAMETER(uint32, VirtualSliceCount)
		SHADER_PARAMETER(uint32, NumPrimitives)
		SHADER_PARAMETER(float, NearPlane)
		SHADER_PARAMETER(float, FarPlane)
		SHADER_PARAMETER(FVector3f, TranslatedWorldCameraOrigin)
		SHADER_PARAMETER(FVector3f, ViewForward)
		SHADER_PARAMETER(FVector3f, PreViewTranslation)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return AVBOIT::IsSupportedForProject(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		// Route SceneData.ush primitive/instance fetches through the GPUScene
		// buffers in the Scene uniform buffer instead of the per-draw Primitive
		// uniform buffer (same pattern as FGPUSceneDebugRenderCS).
		OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAVBOITOccupancyMarkCS, "/Engine/Private/AVBOIT/AVBOITOccupancy.usf", "OccupancyMarkCS", SF_Compute);

// Adaptive halving + prefix sum -> depth warp LUT, single group.
class FAVBOITWarpBuildCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FAVBOITWarpBuildCS);
	SHADER_USE_PARAMETER_STRUCT(FAVBOITWarpBuildCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, OccupancyBits)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWDepthWarpLUT)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWPhysicalToVirtual)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWOccupancyStats)
		SHADER_PARAMETER(uint32, VirtualSliceCount)
		SHADER_PARAMETER(uint32, PhysicalSliceCount)
		SHADER_PARAMETER(uint32, bAdaptive)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return AVBOIT::IsSupportedForProject(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAVBOITWarpBuildCS, "/Engine/Private/AVBOIT/AVBOITOccupancy.usf", "WarpBuildCS", SF_Compute);

// A purely dynamic primitive's mesh batches are already gathered, so unlike static ones it can be filtered at material level.
// Its translucency relevance is often conservative: e.g. FLineBatcherSceneProxy always reports translucency with HALF_WORLD_MAX
// bounds, yet its lines and points are PDI simple elements that never reach the extinction pass.
static bool HasAnyDynamicExtinctionMesh(const FViewInfo& View, int32 PrimitiveIndex)
{
	const FInt32Range Range = View.GetDynamicMeshElementRange(PrimitiveIndex);
	for (int32 ElementIndex = Range.GetLowerBoundValue(); ElementIndex < Range.GetUpperBoundValue(); ++ElementIndex)
	{
		if (!View.DynamicMeshElementsPassRelevance[ElementIndex].Get(EMeshPass::AVBOITExtinction))
		{
			continue;
		}

		const FMeshBatchAndRelevance& Element = View.DynamicMeshElements[ElementIndex];
		const FMaterial& Material = Element.Mesh->MaterialRenderProxy->GetIncompleteMaterialWithFallback(View.GetFeatureLevel());
		if (ShouldRenderInAVBOITExtinctionPass(Element.GetRenderInMainPass(), Material))
		{
			return true;
		}
	}
	return false;
}

DEFINE_LOG_CATEGORY_STATIC(LogAVBOIT, Log, All);

// r.AVBOIT.DumpGather arms a request; the render thread claims it for its current frame, so every view in that frame dumps.
static constexpr uint32 DumpGatherPending = MAX_uint32;
static std::atomic<uint32> GAVBOITDumpGatherFrame{ 0 };

static FAutoConsoleCommand CmdAVBOITDumpGather(
	TEXT("r.AVBOIT.DumpGather"),
	TEXT("Log every translucent primitive the AVBOIT occupancy gather considers in the next rendered frame, with its depth range or skip reason."),
	FConsoleCommandDelegate::CreateLambda([]() { GAVBOITDumpGatherFrame.store(DumpGatherPending); }));

static bool ShouldDumpGather()
{
	uint32 Expected = DumpGatherPending;
	GAVBOITDumpGatherFrame.compare_exchange_strong(Expected, GFrameNumberRenderThread);
	return GAVBOITDumpGatherFrame.load() == GFrameNumberRenderThread;
}

void InitViewResources(FRDGBuilder& GraphBuilder, const FScene* Scene, FViewInfo& View, const Nanite::FRasterResults* NaniteRasterResults)
{
	View.AVBOIT = FAVBOITViewResources();

	if (!Scene || !IsEnabled(View) || !View.ShouldRenderView())
	{
		return;
	}

	// Gather view-space depth ranges of everything translucent that is visible.
	// This drives the far plane, and on the CPU path also the virtual slice
	// occupancy (deliberately conservative: whole primitive bounds mark
	// slices). The GPU path (r.AVBOIT.GPUOccupancy) re-marks occupancy from
	// per-instance GPUScene bounds and only consumes the primitive ID list.
	const FVector ViewOrigin = View.ViewMatrices.GetViewOrigin();
	const FVector ViewForward = View.GetViewDirection();
	const float NearPlane = FMath::Max(View.NearClippingDistance, 1.0f);
	const float MaxDistance = FMath::Max(CVarAVBOITMaxDistance.GetValueOnRenderThread(), NearPlane * 4.0f);
	const bool bGPUOccupancyRequested = CVarAVBOITGPUOccupancy.GetValueOnRenderThread() != 0;

	// Only geometry that will actually splat should drive occupancy - otherwise a view whose translucency cannot
	// splat still builds and integrates a froxel volume nothing ever writes to. Both tests mirror their splat side:
	// the Nanite replays need translucent bins in this view's raster results, the mesh pass needs draws.
	const bool bNaniteEnabled = IsNaniteTranslucencyEnabled()
		&& NaniteTranslucencySupported()
		&& NaniteRasterResults != nullptr
		&& NaniteRasterResults->TranslucencyContext.TranslucencyBins.Num() > 0;
	const bool bNonNaniteEnabled = IsNonNaniteTranslucencyEnabled() && HasAnyDraw(View.ParallelMeshDrawCommandPasses[EMeshPass::AVBOITExtinction]);

	const bool bDumpGather = ShouldDumpGather();
	if (bDumpGather)
	{
		UE_LOG(LogAVBOIT, Log, TEXT("AVBOIT gather: view rect %s, origin %s, near %.1f, max distance %.1f, Nanite path %d, non-Nanite path %d, GPU occupancy %d"),
			*View.ViewRect.ToString(), *ViewOrigin.ToString(), NearPlane, MaxDistance, bNaniteEnabled, bNonNaniteEnabled, bGPUOccupancyRequested);
	}

	// Only primitives with translucency relevance are logged.
	auto DumpPrimitive = [&](int32 PrimitiveIndex, const TCHAR* Result, float MinZ = 0.0f, float MaxZ = 0.0f)
	{
		const FPrimitiveSceneInfo* PrimitiveSceneInfo = Scene->Primitives[PrimitiveIndex];
		const FPrimitiveSceneProxy* Proxy = PrimitiveSceneInfo ? PrimitiveSceneInfo->Proxy : nullptr;
		const FBoxSphereBounds& Bounds = Scene->PrimitiveBounds[PrimitiveIndex].BoxSphereBounds;
		UE_LOG(LogAVBOIT, Log, TEXT("  [%d] %s (%s)%s radius %.0f: %s depth %.0f .. %.0f"),
			PrimitiveIndex,
			Proxy ? *Proxy->GetOwnerName().ToString() : TEXT("?"),
			Proxy ? *Proxy->GetResourceName().ToString() : TEXT("?"),
			Proxy && Proxy->IsNaniteMesh() ? TEXT(" Nanite") : TEXT(""),
			Bounds.SphereRadius, Result, MinZ, MaxZ);
	};

	TArray<FVector2f, SceneRenderingAllocator> DepthRanges;
	TArray<uint32, SceneRenderingAllocator> PrimitiveIDs;
	float FarthestZ = 0.0f;

	for (FSceneSetBitIterator BitIt(View.PrimitiveVisibilityMap); BitIt; ++BitIt)
	{
		const int32 PrimitiveIndex = BitIt.GetIndex();
		const FPrimitiveViewRelevance& Relevance = View.PrimitiveViewRelevanceMap[PrimitiveIndex];
		// Mirrors ShouldRenderInAVBOITExtinctionPass as closely as primitive
		// granularity allows: the material-level filters there (domain,
		// non-additive blend mode) cannot apply here because one primitive can
		// mix materials, so those primitives stay conservatively occupied.
		// Purely dynamic primitives are the exception, see HasAnyDynamicExtinctionMesh.
		if (!Relevance.HasTranslucency())
		{
			continue;
		}
		if (!Relevance.bDrawRelevance || !Relevance.bRenderInMainPass || Relevance.bEditorPrimitiveRelevance)
		{
			if (bDumpGather)
			{
				DumpPrimitive(PrimitiveIndex, !Relevance.bDrawRelevance ? TEXT("skipped (not drawn / hidden)")
					: !Relevance.bRenderInMainPass ? TEXT("skipped (not in main pass)") : TEXT("skipped (editor primitive)"));
			}
			continue;
		}

		// A Nanite proxy can splat through either path - its translucency falls back to mesh draw commands whenever
		// Nanite translucency is off for the material or at runtime - so it only needs one of the two. A non-Nanite
		// proxy never produces translucent raster bins, so the mesh pass is its only way in.
		const FPrimitiveSceneInfo* PrimitiveSceneInfo = Scene->Primitives[PrimitiveIndex];
		const bool bIsNanite = PrimitiveSceneInfo && PrimitiveSceneInfo->Proxy && PrimitiveSceneInfo->Proxy->IsNaniteMesh();
		if (!(bIsNanite ? (bNaniteEnabled || bNonNaniteEnabled) : bNonNaniteEnabled))
		{
			if (bDumpGather)
			{
				DumpPrimitive(PrimitiveIndex, TEXT("skipped (no splat path)"));
			}
			continue;
		}

		if (!bIsNanite && Relevance.bDynamicRelevance && !Relevance.bStaticRelevance && !HasAnyDynamicExtinctionMesh(View, PrimitiveIndex))
		{
			if (bDumpGather)
			{
				DumpPrimitive(PrimitiveIndex, TEXT("skipped (no dynamic extinction mesh)"));
			}
			continue;
		}

		const FBoxSphereBounds& Bounds = Scene->PrimitiveBounds[PrimitiveIndex].BoxSphereBounds;
		const float CenterZ = float(FVector::DotProduct(Bounds.Origin - ViewOrigin, ViewForward));
		const float Radius = float(Bounds.SphereRadius);
		const float MinZ = FMath::Max(CenterZ - Radius, NearPlane);
		const float MaxZ = FMath::Min(CenterZ + Radius, MaxDistance);
		if (MaxZ <= NearPlane)
		{
			if (bDumpGather)
			{
				DumpPrimitive(PrimitiveIndex, TEXT("skipped (behind near plane)"));
			}
			continue;
		}

		if (bDumpGather)
		{
			DumpPrimitive(PrimitiveIndex, TEXT("KEPT"), MinZ, MaxZ);
		}
		DepthRanges.Emplace(MinZ, MaxZ);
		if (bGPUOccupancyRequested && PrimitiveSceneInfo)
		{
			// GPUScene is keyed by the persistent primitive index, not the packed scene index.
			PrimitiveIDs.Add(uint32(PrimitiveSceneInfo->GetPersistentIndex().Index));
		}
		FarthestZ = FMath::Max(FarthestZ, MaxZ);
	}

	if (bDumpGather)
	{
		UE_LOG(LogAVBOIT, Log, TEXT("AVBOIT gather: %d kept, farthest %.0f"), DepthRanges.Num(), FarthestZ);
	}

	if (DepthRanges.IsEmpty())
	{
		return;
	}

	FAVBOITViewResources& Resources = View.AVBOIT;
	Resources.PixelSize = GetPixelSize();
	Resources.PhysicalSliceCount = FMath::Clamp((CVarAVBOITPhysicalSlices.GetValueOnRenderThread() + 3) & ~3, 8, 1024);
	Resources.NearPlane = NearPlane;
	Resources.FarPlane = FMath::Clamp(FarthestZ, NearPlane * 4.0f, MaxDistance);
	Resources.SampleBias = CVarAVBOITSampleBias.GetValueOnRenderThread();
	Resources.Flags = EAVBOITFlags::Enabled;

	const bool bAdaptive = CVarAVBOITAdaptive.GetValueOnRenderThread() != 0;
	// Chromaticity skew is the memory-constrained alternative to the RGB volume: it keeps the
	// froxel transmittance integral monochrome and recovers color at resolve, so it overrides r.AVBOIT.RGB.
	const bool bChromaSkew = CVarAVBOITChromaSkew.GetValueOnRenderThread() != 0;
	const bool bRGB = !bChromaSkew && CVarAVBOITRGB.GetValueOnRenderThread() != 0;
	if (bChromaSkew)
	{
		Resources.Flags |= EAVBOITFlags::ChromaSkew;
	}
	if (bRGB)
	{
		Resources.Flags |= EAVBOITFlags::RGB;
	}
	if (CVarAVBOITSamplePointZ.GetValueOnRenderThread() != 0)
	{
		Resources.Flags |= EAVBOITFlags::SamplePointZ;
	}
#if AVBOIT_SPLAT_COVERAGE
	if (CVarAVBOITSplatCoverage.GetValueOnRenderThread() != 0)
	{
		Resources.Flags |= EAVBOITFlags::SplatCoverage;
	}
#endif

	const int32 PhysicalSliceCount = Resources.PhysicalSliceCount;
	int32 VirtualSliceCount = bAdaptive
		? FMath::Clamp(CVarAVBOITVirtualSlices.GetValueOnRenderThread(), PhysicalSliceCount, 65536)
		: PhysicalSliceCount;

	const bool bGPUOccupancy = bGPUOccupancyRequested && bAdaptive;
	if (bGPUOccupancy)
	{
		// GPU voxelization: the depth curve keeps the finest virtual
		// parametrization (every uniform constant stays CPU-known); marking
		// uses per-instance GPUScene bounds and the warp build encodes its
		// halving shift into the LUT entries, so nothing is read back.
		VirtualSliceCount = (VirtualSliceCount + 31) & ~31;
		Resources.Flags |= EAVBOITFlags::Adaptive;
		Resources.VirtualSliceCount = VirtualSliceCount;
		Resources.DepthCurve = MakeDepthCurve(Resources.NearPlane, Resources.FarPlane, VirtualSliceCount);
		// GPU-side values: the visualizer HUD reads OccupancyStats instead.
		Resources.OccupiedVirtualSlices = -1;
		Resources.UsedPhysicalSlices = -1;
		Resources.AdaptiveIterations = -1;

		FRDGBufferRef OccupancyBits = GraphBuilder.CreateBuffer(
			FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), VirtualSliceCount / 32), TEXT("AVBOIT.OccupancyBits"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(OccupancyBits, PF_R32_UINT), 0u, GetComputePassFlags());

		Resources.DepthWarpLUT = GraphBuilder.CreateBuffer(
			FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), VirtualSliceCount), TEXT("AVBOIT.DepthWarpLUT"));
		Resources.PhysicalToVirtual = GraphBuilder.CreateBuffer(
			FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), PhysicalSliceCount), TEXT("AVBOIT.PhysicalToVirtual"));
		// Only occupied entries are written by the warp build.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Resources.PhysicalToVirtual, PF_R32_UINT), 0u, GetComputePassFlags());
		Resources.OccupancyStats = GraphBuilder.CreateBuffer(
			FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 4), TEXT("AVBOIT.OccupancyStats"));

		FRDGBufferRef PrimitiveIDBuffer = CreateVertexBuffer(GraphBuilder, TEXT("AVBOIT.OccupancyPrimitiveIDs"),
			FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), PrimitiveIDs.Num()),
			PrimitiveIDs.GetData(), PrimitiveIDs.Num() * sizeof(uint32));

		{
			FAVBOITOccupancyMarkCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FAVBOITOccupancyMarkCS::FParameters>();
			PassParameters->Scene = View.GetSceneUniforms().GetBuffer(GraphBuilder);
			PassParameters->PrimitiveIDs = GraphBuilder.CreateSRV(PrimitiveIDBuffer, PF_R32_UINT);
			PassParameters->RWOccupancyBits = GraphBuilder.CreateUAV(OccupancyBits, PF_R32_UINT);
			PassParameters->DepthCurve = Resources.DepthCurve;
			PassParameters->VirtualSliceCount = uint32(VirtualSliceCount);
			PassParameters->NumPrimitives = uint32(PrimitiveIDs.Num());
			PassParameters->NearPlane = Resources.NearPlane;
			PassParameters->FarPlane = Resources.FarPlane;
			PassParameters->TranslatedWorldCameraOrigin = FVector3f(ViewOrigin + View.ViewMatrices.GetPreViewTranslation());
			PassParameters->ViewForward = FVector3f(ViewForward);
			PassParameters->PreViewTranslation = FVector3f(View.ViewMatrices.GetPreViewTranslation());

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("AVBOIT::OccupancyMark %d primitives", PrimitiveIDs.Num()),
				GetComputePassFlags(),
				View.ShaderMap->GetShader<FAVBOITOccupancyMarkCS>(),
				PassParameters,
				FComputeShaderUtils::GetGroupCount(PrimitiveIDs.Num(), 64));
		}

		{
			FAVBOITWarpBuildCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FAVBOITWarpBuildCS::FParameters>();
			PassParameters->OccupancyBits = GraphBuilder.CreateSRV(OccupancyBits, PF_R32_UINT);
			PassParameters->RWDepthWarpLUT = GraphBuilder.CreateUAV(Resources.DepthWarpLUT, PF_R32_UINT);
			PassParameters->RWPhysicalToVirtual = GraphBuilder.CreateUAV(Resources.PhysicalToVirtual, PF_R32_UINT);
			PassParameters->RWOccupancyStats = GraphBuilder.CreateUAV(Resources.OccupancyStats, PF_R32_UINT);
			PassParameters->VirtualSliceCount = uint32(VirtualSliceCount);
			PassParameters->PhysicalSliceCount = uint32(PhysicalSliceCount);
			PassParameters->bAdaptive = 1;

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("AVBOIT::WarpBuild %d virtual -> %d physical", VirtualSliceCount, PhysicalSliceCount),
				GetComputePassFlags(),
				View.ShaderMap->GetShader<FAVBOITWarpBuildCS>(),
				PassParameters,
				FIntVector(1, 1, 1));
		}
	}
	else
	{
	// Iterate the paper's re-parametrization: start at the finest virtual resolution and halve until the occupied slices fit the physical budget.
	TBitArray<SceneRenderingBitArrayAllocator> Occupancy;
	int32 OccupiedCount = 0;
	FVector4f DepthCurve;
	int32 Iterations = 0;

	while (true)
	{
		++Iterations;
		DepthCurve = MakeDepthCurve(Resources.NearPlane, Resources.FarPlane, VirtualSliceCount);
		Occupancy.Init(false, VirtualSliceCount);

		for (const FVector2f& Range : DepthRanges)
		{
			// One slice of padding on each side keeps the linear splat straddle
			// and boundary filtering inside occupied slices.
			const int32 FirstSlice = FMath::Max(int32(VirtualSliceFromDepth(Range.X, DepthCurve, VirtualSliceCount)) - 1, 0);
			const int32 LastSlice = FMath::Min(int32(VirtualSliceFromDepth(Range.Y, DepthCurve, VirtualSliceCount)) + 1, VirtualSliceCount - 1);
			Occupancy.SetRange(FirstSlice, LastSlice - FirstSlice + 1, true);
		}

		OccupiedCount = Occupancy.CountSetBits();
		if (!bAdaptive || OccupiedCount <= PhysicalSliceCount || VirtualSliceCount <= PhysicalSliceCount)
		{
			break;
		}
		VirtualSliceCount >>= 1;
	}

	if (bAdaptive)
	{
		Resources.Flags |= EAVBOITFlags::Adaptive;
	}

	Resources.VirtualSliceCount = VirtualSliceCount;
	Resources.DepthCurve = DepthCurve;
	Resources.OccupiedVirtualSlices = OccupiedCount;
	Resources.UsedPhysicalSlices = FMath::Min(OccupiedCount, PhysicalSliceCount);
	Resources.AdaptiveIterations = Iterations;

	// Build the packed warp LUT (virtual -> physical) and its inverse for depth reconstruction.
	// Occupied slices land at their occupancy prefix sum; empty slices collapse onto the boundary
	// after the previous occupied slice, so a linear sample there returns the previous slice's (constant) integral.
	TArray<uint32, SceneRenderingAllocator> WarpData;
	WarpData.SetNumUninitialized(VirtualSliceCount);
	TArray<uint32, SceneRenderingAllocator> PhysicalToVirtualData;
	PhysicalToVirtualData.Init(0, PhysicalSliceCount);

	uint32 PrefixSum = 0;
	for (int32 VirtualSlice = 0; VirtualSlice < VirtualSliceCount; ++VirtualSlice)
	{
		const bool bOccupied = Occupancy[VirtualSlice];
		if (bOccupied)
		{
			// Overflowing slices alias the last physical slice (only possible
			// when the adaptive loop bottomed out at the physical resolution).
			const uint32 PhysicalIndex = FMath::Min(PrefixSum, uint32(PhysicalSliceCount - 1));
			WarpData[VirtualSlice] = PhysicalIndex | AVBOIT_WARP_OCCUPIED_BIT;
			PhysicalToVirtualData[PhysicalIndex] = uint32(VirtualSlice);
			++PrefixSum;
		}
		else
		{
			WarpData[VirtualSlice] = FMath::Min(PrefixSum, uint32(PhysicalSliceCount));
		}
	}

	// Non-adaptive shaders map slices 1:1, so the early-out needs the identity inverse.
	if (!bAdaptive)
	{
		for (int32 PhysicalSlice = 0; PhysicalSlice < PhysicalSliceCount; ++PhysicalSlice)
		{
			PhysicalToVirtualData[PhysicalSlice] = uint32(PhysicalSlice);
		}
	}

	Resources.DepthWarpLUT = CreateVertexBuffer(GraphBuilder, TEXT("AVBOIT.DepthWarpLUT"),
		FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), VirtualSliceCount),
		WarpData.GetData(), WarpData.Num() * sizeof(uint32));

	Resources.PhysicalToVirtual = CreateVertexBuffer(GraphBuilder, TEXT("AVBOIT.PhysicalToVirtual"),
		FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), PhysicalSliceCount),
		PhysicalToVirtualData.GetData(), PhysicalToVirtualData.Num() * sizeof(uint32));

	// The visualizer HUD reads occupancy statistics from a buffer so the CPU
	// and GPU paths share one code path there.
	const uint32 StatsData[4] = { uint32(OccupiedCount), uint32(Resources.UsedPhysicalSlices), uint32(Iterations), uint32(VirtualSliceCount) };
	Resources.OccupancyStats = CreateVertexBuffer(GraphBuilder, TEXT("AVBOIT.OccupancyStats"),
		FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 4),
		StatsData, sizeof(StatsData));
	}

	// Froxel volumes. Scalar packs 4 x 8-bit slices per uint32; RGB packs
	// 10|10|10 per slice. Overflow tracks the first saturated slice per source.
	Resources.GridSizeXY = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), Resources.PixelSize);
	const FIntPoint GridSizeXY = Resources.GridSizeXY;

	const ETextureCreateFlags VolumeFlags = TexCreate_ShaderResource | TexCreate_UAV | TexCreate_3DTiling | TexCreate_ReduceMemoryWithTilingMode;

	// Clear the extinction/overflow volumes on the graphics queue, even when async compute is enabled.
	Resources.ScalarExtinction = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create3D(FIntVector(GridSizeXY.X, GridSizeXY.Y, PhysicalSliceCount / 4), PF_R32_UINT, FClearValueBinding::None, VolumeFlags),
		TEXT("AVBOIT.ScalarExtinction"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Resources.ScalarExtinction), 0u, ERDGPassFlags::Compute);

	if (bRGB)
	{
		Resources.RGBExtinction = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create3D(FIntVector(GridSizeXY.X, GridSizeXY.Y, PhysicalSliceCount), PF_R32_UINT, FClearValueBinding::None, VolumeFlags),
			TEXT("AVBOIT.RGBExtinction"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Resources.RGBExtinction), 0u, ERDGPassFlags::Compute);
	}

	Resources.OverflowSlice = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2DArray(GridSizeXY, PF_R32_UINT, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV, 4),
		TEXT("AVBOIT.OverflowSlice"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Resources.OverflowSlice), 0xFFFFFFFFu, ERDGPassFlags::Compute);

	const EPixelFormat LUTFormat = CVarAVBOITHighPrecisionLUT.GetValueOnRenderThread() != 0 ? PF_FloatRGBA : PF_R8G8B8A8;
	Resources.TransmittanceLUT = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create3D(FIntVector(GridSizeXY.X, GridSizeXY.Y, PhysicalSliceCount), LUTFormat, FClearValueBinding::None, VolumeFlags),
		TEXT("AVBOIT.TransmittanceLUT"));

	Resources.ZeroTransmittanceSlice = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(GridSizeXY, PF_R32_UINT, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV),
		TEXT("AVBOIT.ZeroTransmittanceSlice"));

	// Debug-only per-froxel SW/HW splat marker. Allocated (and cleared to 0) only while the raster-mode
	// overlay is selected, so the splat write and this texture cost nothing during normal rendering.
	if (IsRasterModeVisualizeActive())
	{
		Resources.RasterModeMarker = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(GridSizeXY, PF_R32_UINT, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV),
			TEXT("AVBOIT.RasterModeMarker"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Resources.RasterModeMarker), 0u, ERDGPassFlags::Compute);
	}

	// Full resolution SvPosition (view rect relative) -> froxel grid UV.
	const FVector2f GridFullResSize(GridSizeXY.X * Resources.PixelSize, GridSizeXY.Y * Resources.PixelSize);
	Resources.SVPositionToGridUV = FVector4f(
		1.0f / GridFullResSize.X,
		1.0f / GridFullResSize.Y,
		-View.ViewRect.Min.X / GridFullResSize.X,
		-View.ViewRect.Min.Y / GridFullResSize.Y);
}

void SetParameters(FRDGBuilder& GraphBuilder, const FViewInfo& View, FAVBOITParameters& OutParameters)
{
	const FAVBOITViewResources& Resources = View.AVBOIT;

	OutParameters.TransmittanceSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

	if (Resources.IsValid())
	{
		EAVBOITFlags Flags = Resources.Flags;
		switch (CVarAVBOITDebugWeightOutput.GetValueOnRenderThread())
		{
		case 1: Flags |= EAVBOITFlags::DebugWeight; break;
		case 2: Flags |= EAVBOITFlags::DebugAdd; break;
		case 3: Flags |= EAVBOITFlags::DebugMul; break;
		case 4: Flags |= EAVBOITFlags::DebugSlice; break;
		default: break;
		}

		if (CVarAVBOITWaveMergeSplat.GetValueOnRenderThread() != 0)
		{
			Flags |= EAVBOITFlags::WaveMerge;
		}

		OutParameters.GridSize = FIntVector4(Resources.GridSizeXY.X, Resources.GridSizeXY.Y, Resources.PhysicalSliceCount, Resources.VirtualSliceCount);
		OutParameters.DepthCurve = Resources.DepthCurve;
		OutParameters.SVPositionToGridUV = Resources.SVPositionToGridUV;
		OutParameters.SampleBias = Resources.SampleBias;
		OutParameters.Flags = uint32(Flags);
		OutParameters.DepthWarpLUT = GraphBuilder.CreateSRV(Resources.DepthWarpLUT, PF_R32_UINT);
		OutParameters.TransmittanceLUT = Resources.TransmittanceLUT;
	}
	else
	{
		OutParameters.GridSize = FIntVector4(1, 1, 1, 1);
		OutParameters.DepthCurve = FVector4f(1.0f, 0.0f, 1.0f, 1.0f);
		OutParameters.SVPositionToGridUV = FVector4f(0, 0, 0, 0);
		OutParameters.SampleBias = 0.0f;
		OutParameters.Flags = 0;
		OutParameters.DepthWarpLUT = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultBuffer(GraphBuilder, sizeof(uint32), 1u), PF_R32_UINT);
		OutParameters.TransmittanceLUT = GSystemTextures.GetVolumetricBlackDummy(GraphBuilder);
	}
}

class FAVBOITIntegrateCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FAVBOITIntegrateCS);
	SHADER_USE_PARAMETER_STRUCT(FAVBOITIntegrateCS, FGlobalShader);

	class FRGBDim : SHADER_PERMUTATION_BOOL("PERMUTATION_RGB");
	using FPermutationDomain = TShaderPermutationDomain<FRGBDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector4, GridSize)
		SHADER_PARAMETER(float, EarlyOutThreshold)
		SHADER_PARAMETER_RDG_TEXTURE(Texture3D<uint>, ScalarExtinction)
		SHADER_PARAMETER_RDG_TEXTURE(Texture3D<uint>, RGBExtinction)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray<uint>, OverflowSlice)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture3D<float4>, RWTransmittanceLUT)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<uint>, RWZeroTransmittanceSlice)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return AVBOIT::IsSupportedForProject(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAVBOITIntegrateCS, "/Engine/Private/AVBOIT/AVBOITIntegrate.usf", "IntegrateCS", SF_Compute);

static void AddIntegrationPass(FRDGBuilder& GraphBuilder, const FViewInfo& View)
{
	const FAVBOITViewResources& Resources = View.AVBOIT;
	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);

	FAVBOITIntegrateCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FAVBOITIntegrateCS::FParameters>();
	PassParameters->GridSize = FIntVector4(Resources.GridSizeXY.X, Resources.GridSizeXY.Y, Resources.PhysicalSliceCount, Resources.VirtualSliceCount);
	PassParameters->EarlyOutThreshold = GetEarlyOutThreshold();
	PassParameters->ScalarExtinction = Resources.ScalarExtinction;
	PassParameters->RGBExtinction = Resources.RGBExtinction ? Resources.RGBExtinction : SystemTextures.VolumetricBlackUint;
	PassParameters->OverflowSlice = Resources.OverflowSlice;
	PassParameters->RWTransmittanceLUT = GraphBuilder.CreateUAV(Resources.TransmittanceLUT);
	PassParameters->RWZeroTransmittanceSlice = GraphBuilder.CreateUAV(Resources.ZeroTransmittanceSlice);

	FAVBOITIntegrateCS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FAVBOITIntegrateCS::FRGBDim>(Resources.RGBExtinction != nullptr);

	auto ComputeShader = View.ShaderMap->GetShader<FAVBOITIntegrateCS>(PermutationVector);
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("AVBOIT::Integrate %dx%dx%d", Resources.GridSizeXY.X, Resources.GridSizeXY.Y, Resources.PhysicalSliceCount),
		GetComputePassFlags(),
		ComputeShader,
		PassParameters,
		FComputeShaderUtils::GetGroupCount(Resources.GridSizeXY, 8));
}

class FAVBOITEarlyOutSpawnCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FAVBOITEarlyOutSpawnCS);
	SHADER_USE_PARAMETER_STRUCT(FAVBOITEarlyOutSpawnCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER(FIntVector4, GridSize)
		SHADER_PARAMETER(FVector4f, DepthCurve)
		SHADER_PARAMETER(FIntPoint, TileGridSize)
		SHADER_PARAMETER(int32, TileSizeInPixels)
		SHADER_PARAMETER(int32, PixelSize)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<uint>, ZeroTransmittanceSlice)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, PhysicalToVirtual)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, DepthWarpLUT)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, RWQuads)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWIndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return AVBOIT::IsSupportedForProject(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAVBOITEarlyOutSpawnCS, "/Engine/Private/AVBOIT/AVBOITIntegrate.usf", "EarlyOutSpawnCS", SF_Compute);

class FAVBOITEarlyOutDepthVS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FAVBOITEarlyOutDepthVS);
	SHADER_USE_PARAMETER_STRUCT(FAVBOITEarlyOutDepthVS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, Quads)
		RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return AVBOIT::IsSupportedForProject(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAVBOITEarlyOutDepthVS, "/Engine/Private/AVBOIT/AVBOITIntegrate.usf", "EarlyOutDepthVS", SF_Vertex);

static void AddEarlyOutDepthPass(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const FMinimalSceneTextures& SceneTextures)
{
	const FAVBOITViewResources& Resources = View.AVBOIT;

	// 16x16 pixel tiles guarantee compressed depth output and HiZ benefits.
	const int32 TileSizeInPixels = 16;
	const FIntPoint TileGridSize = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), TileSizeInPixels);
	const int32 MaxQuads = TileGridSize.X * TileGridSize.Y;

	FRDGBufferRef QuadBuffer = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), MaxQuads), TEXT("AVBOIT.EarlyOutQuads"));
	FRDGBufferRef IndirectArgs = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateIndirectDesc<FRHIDrawIndirectParameters>(1), TEXT("AVBOIT.EarlyOutIndirectArgs"));

	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(IndirectArgs, PF_R32_UINT), 0u);

	{
		FAVBOITEarlyOutSpawnCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FAVBOITEarlyOutSpawnCS::FParameters>();
		PassParameters->View = View.ViewUniformBuffer;
		PassParameters->GridSize = FIntVector4(Resources.GridSizeXY.X, Resources.GridSizeXY.Y, Resources.PhysicalSliceCount, Resources.VirtualSliceCount);
		PassParameters->DepthCurve = Resources.DepthCurve;
		PassParameters->TileGridSize = TileGridSize;
		PassParameters->TileSizeInPixels = TileSizeInPixels;
		PassParameters->PixelSize = Resources.PixelSize;
		PassParameters->ZeroTransmittanceSlice = Resources.ZeroTransmittanceSlice;
		PassParameters->PhysicalToVirtual = GraphBuilder.CreateSRV(Resources.PhysicalToVirtual, PF_R32_UINT);
		PassParameters->DepthWarpLUT = GraphBuilder.CreateSRV(Resources.DepthWarpLUT, PF_R32_UINT);
		PassParameters->RWQuads = GraphBuilder.CreateUAV(QuadBuffer);
		PassParameters->RWIndirectArgs = GraphBuilder.CreateUAV(IndirectArgs, PF_R32_UINT);

		auto ComputeShader = View.ShaderMap->GetShader<FAVBOITEarlyOutSpawnCS>();
		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("AVBOIT::EarlyOutSpawn %dx%d tiles", TileGridSize.X, TileGridSize.Y),
			ComputeShader,
			PassParameters,
			FComputeShaderUtils::GetGroupCount(TileGridSize, 8));
	}

	{
		FAVBOITEarlyOutDepthVS::FParameters* PassParameters = GraphBuilder.AllocParameters<FAVBOITEarlyOutDepthVS::FParameters>();
		PassParameters->View = View.ViewUniformBuffer;
		PassParameters->Quads = GraphBuilder.CreateSRV(QuadBuffer);
		PassParameters->IndirectArgs = IndirectArgs;
		PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(
			SceneTextures.Depth.Target, ERenderTargetLoadAction::ELoad, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthWrite_StencilNop);

		TShaderMapRef<FAVBOITEarlyOutDepthVS> VertexShader(View.ShaderMap);

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("AVBOIT::EarlyOutDepth"),
			PassParameters,
			ERDGPassFlags::Raster,
			[PassParameters, VertexShader, &View](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0.0f, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1.0f);

				FGraphicsPipelineStateInitializer GraphicsPSOInit;
				RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
				GraphicsPSOInit.BlendState = TStaticBlendState<>::GetRHI();
				GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<true, CF_DepthNearOrEqual>::GetRHI();
				GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
				GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
				GraphicsPSOInit.BoundShaderState.PixelShaderRHI = nullptr;
				// TODO: use PT_RectList on platforms with GRHISupportsRectTopology (one rect per tile instead of two triangles).
				GraphicsPSOInit.PrimitiveType = PT_TriangleList;
				SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

				SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), *PassParameters);

				PassParameters->IndirectArgs->MarkResourceAsUsed();
				RHICmdList.DrawPrimitiveIndirect(PassParameters->IndirectArgs->GetIndirectRHICallBuffer(), 0);
			});
	}
}

void RenderExtinctionPrepass(
	FRDGBuilder& GraphBuilder,
	const FSceneRenderer& SceneRenderer,
	FViewInfo& View,
	int32 ViewIndex,
	const TArrayView<Nanite::FRasterResults>& NaniteRasterResults)
{
	if (!View.AVBOIT.IsValid())
	{
		return;
	}

	RDG_EVENT_SCOPE_STAT(GraphBuilder, AVBOIT, "AVBOIT");

	TRDGUniformBufferRef<FAVBOITExtinctionPassUniformParameters> ExtinctionPassUniformBuffer =
		CreateAVBOITExtinctionPassUniformBuffer(GraphBuilder, SceneRenderer.Scene, View, ViewIndex, NaniteRasterResults);

	// Non-Nanite splat (EMeshPass::AVBOITExtinction); only when non-Nanite OIT is on, else it stays out of the shared volume.
	if (IsNonNaniteTranslucencyEnabled())
	{
		RenderAVBOITExtinctionMeshPass(GraphBuilder, SceneRenderer, View, ExtinctionPassUniformBuffer);
	}

	// Nanite translucent extinction splat. Two paths, selected by r.AVBOIT.NaniteSWExtinction:
	//  - SW (compute) rasterizer: a dedicated grid-resolution cull that routes translucent clusters through the
	//    EXTINCTION_SPLAT permutation. Independent of the main cull's raster results, so it runs even without them.
	//  - HW replay (default): replays the main cull's translucent raster bins at grid resolution.
	if (IsNaniteTranslucencyEnabled())
	{
		// The main cull's translucent bins tell us whether this view has any translucent Nanite geometry at all.
		// Without them the SW path would still pay a full instance and cluster cull to splat nothing.
		const bool bViewHasTranslucentBins = NaniteRasterResults.IsValidIndex(ViewIndex)
			&& NaniteRasterResults[ViewIndex].TranslucencyContext.TranslucencyBins.Num() > 0;

		if (Nanite::UseNaniteSWExtinction())
		{
			if (bViewHasTranslucentBins)
			{
				Nanite::RenderTranslucencyExtinctionSW(GraphBuilder, SceneRenderer, View, ExtinctionPassUniformBuffer);
			}
		}
		else if (NaniteRasterResults.IsValidIndex(ViewIndex))
		{
			Nanite::RenderTranslucencyExtinction(GraphBuilder, SceneRenderer, View, ExtinctionPassUniformBuffer, NaniteRasterResults[ViewIndex]);

			// HW-only extinction has no dedicated cull, so its stats come from the main cull's translucent bins.
			Nanite::AddNaniteExtinctionStats(GraphBuilder, View, NaniteRasterResults[ViewIndex]);
		}
	}

	AddIntegrationPass(GraphBuilder, View);
}

void RenderEarlyOutDepth(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const FMinimalSceneTextures& SceneTextures)
{
	if (!View.AVBOIT.IsValid() || CVarAVBOITEarlyOut.GetValueOnRenderThread() == 0)
	{
		return;
	}

	RDG_EVENT_SCOPE_STAT(GraphBuilder, AVBOIT, "AVBOIT");

	AddEarlyOutDepthPass(GraphBuilder, View, SceneTextures);
}

void BeginAccumulation(FRDGBuilder& GraphBuilder, FViewInfo& View, FIntPoint Extent)
{
	FAVBOITViewResources& Resources = View.AVBOIT;
	check(Resources.IsValid());

	const ETextureCreateFlags Flags = TexCreate_ShaderResource | TexCreate_RenderTargetable;
	
	Resources.AccumColor = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(Extent, PF_FloatR11G11B10, FClearValueBinding::Black, Flags), TEXT("AVBOIT.AccumColor"));
	
	Resources.AccumNorm = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(Extent, PF_FloatR11G11B10, FClearValueBinding::Black, Flags), TEXT("AVBOIT.AccumNorm"));
	
	Resources.AccumExtinction = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(Extent, PF_FloatR11G11B10, FClearValueBinding::Black, Flags), TEXT("AVBOIT.AccumExtinction"));

	AddClearRenderTargetPass(GraphBuilder, Resources.AccumColor);
	AddClearRenderTargetPass(GraphBuilder, Resources.AccumNorm);
	AddClearRenderTargetPass(GraphBuilder, Resources.AccumExtinction);

	// Only buckets with mesh draws reach here (empty buckets skip accumulation and resolve entirely), so this is 
	// always the newest interesting bucket for the visualizer.
	Resources.DebugAccumColor = Resources.AccumColor;
	Resources.DebugAccumNorm = Resources.AccumNorm;
	Resources.DebugAccumExtinction = Resources.AccumExtinction;
}

class FAVBOITResolvePS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FAVBOITResolvePS);
	SHADER_USE_PARAMETER_STRUCT(FAVBOITResolvePS, FGlobalShader);

	class FSeparateTargetDim : SHADER_PERMUTATION_BOOL("PERMUTATION_SEPARATE_TARGET");
	class FMonoAlphaDim : SHADER_PERMUTATION_BOOL("PERMUTATION_MONO_ALPHA");
	class FChromaSkewDim : SHADER_PERMUTATION_BOOL("PERMUTATION_CHROMA_SKEW");
	class FHasBackgroundDim : SHADER_PERMUTATION_BOOL("PERMUTATION_HAS_BACKGROUND");
	using FPermutationDomain = TShaderPermutationDomain<FSeparateTargetDim, FMonoAlphaDim, FChromaSkewDim, FHasBackgroundDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, AccumColor)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, AccumNorm)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, AccumExtinction)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, BackgroundColor)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return AVBOIT::IsSupportedForProject(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAVBOITResolvePS, "/Engine/Private/AVBOIT/AVBOITResolve.usf", "ResolvePS", SF_Pixel);

static void AddResolvePassInternal(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	FRDGTextureRef TargetTexture,
	FRDGTextureRef ModulateTexture,
	ERenderTargetLoadAction ModulateLoadAction,
	FIntRect ViewRect,
	bool bSeparateTarget,
	bool bMonoAlpha,
	FRDGTextureRef BackgroundTexture
)
{
	FAVBOITViewResources& Resources = View.AVBOIT;
	check(Resources.HasAccumulationTargets());

	FAVBOITResolvePS::FParameters* PassParameters = GraphBuilder.AllocParameters<FAVBOITResolvePS::FParameters>();
	if (IsPixelOverlayVisualizeActive())
	{
		// Resolve to color 0, T = 1 so the later translucency composite cannot cover the visualizer overlay.
		const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
		PassParameters->AccumColor = SystemTextures.Black;
		PassParameters->AccumNorm = SystemTextures.Black;
		PassParameters->AccumExtinction = SystemTextures.Black;
	}
	else
	{
		PassParameters->AccumColor = Resources.AccumColor;
		PassParameters->AccumNorm = Resources.AccumNorm;
		PassParameters->AccumExtinction = Resources.AccumExtinction;
	}
	// With no background the shader uses a constant (0,0,0,1) via FHasBackgroundDim; the dummy is bound only to
	// satisfy RDG (a full-res Load of it reads back 0 and would wipe the opaque background).
	const bool bHasBackground = BackgroundTexture != nullptr;
	PassParameters->BackgroundColor = bHasBackground ? BackgroundTexture : GSystemTextures.GetBlackAlphaOneDummy(GraphBuilder);
	PassParameters->RenderTargets[0] = FRenderTargetBinding(TargetTexture, ERenderTargetLoadAction::ELoad);
	// Mono mode folds per-channel T into RT0.a and binds a single target (no modulate).
	if (bSeparateTarget && !bMonoAlpha)
	{
		check(ModulateTexture);
		PassParameters->RenderTargets[1] = FRenderTargetBinding(ModulateTexture, ModulateLoadAction);
	}

	const bool bChromaSkew = IsChromaSkewEnabled();

	FAVBOITResolvePS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FAVBOITResolvePS::FSeparateTargetDim>(bSeparateTarget);
	PermutationVector.Set<FAVBOITResolvePS::FMonoAlphaDim>(bMonoAlpha);
	PermutationVector.Set<FAVBOITResolvePS::FChromaSkewDim>(bChromaSkew);
	PermutationVector.Set<FAVBOITResolvePS::FHasBackgroundDim>(bHasBackground);
	TShaderMapRef<FAVBOITResolvePS> PixelShader(View.ShaderMap, PermutationVector);

	// Scene color: Target = Add + Target * Src1Color (per-channel T via dual-source blend). Separate/mono: replace
	// (conventional content is composited from the BackgroundColor snapshot in-shader, so the opaque write is safe).
	FRHIBlendState* BlendState = (bSeparateTarget || bMonoAlpha)
		? TStaticBlendState<>::GetRHI()
		: TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_Source1Color, BO_Add, BF_Zero, BF_One>::GetRHI();

	const TCHAR* ModeName = bMonoAlpha ? TEXT("(SeparateMono)") : (bSeparateTarget ? TEXT("(Separate)") : TEXT("(SceneColor)"));
	FPixelShaderUtils::AddFullscreenPass<FAVBOITResolvePS>(
		GraphBuilder,
		View.ShaderMap,
		RDG_EVENT_NAME("AVBOIT::Resolve%s %dx%d", ModeName, ViewRect.Width(), ViewRect.Height()),
		PixelShader,
		PassParameters,
		ViewRect,
		BlendState);

	// Consume the targets so a bucket that skips rendering can never resolve a previous bucket's accumulation twice.
	Resources.AccumColor = nullptr;
	Resources.AccumNorm = nullptr;
	Resources.AccumExtinction = nullptr;
}

void AddResolveToSceneColorPass(FRDGBuilder& GraphBuilder, FViewInfo& View, FRDGTextureRef SceneColorTexture)
{
	// Scene-color path composites over the target via the dual-source blend, so no separate background snapshot.
	AddResolvePassInternal(GraphBuilder, View, SceneColorTexture, nullptr, ERenderTargetLoadAction::ENoAction, View.ViewRect, false, false, nullptr);
}

void AddResolveToSeparateTargetPass(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	FRDGTextureRef TargetTexture,
	FRDGTextureRef ModulateTexture,
	ERenderTargetLoadAction ModulateLoadAction,
	FIntRect ScaledViewRect,
	FRDGTextureRef BackgroundTexture)
{
	AddResolvePassInternal(GraphBuilder, View, TargetTexture, ModulateTexture, ModulateLoadAction, ScaledViewRect, true, false, BackgroundTexture);
}

void AddResolveToSeparateTargetMonochromePass(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	FRDGTextureRef TargetTexture,
	FIntRect ScaledViewRect,
	FRDGTextureRef BackgroundTexture)
{
	// Single-target: RT0 = (premult color, a = average T). No modulate texture, so the composite stays in-place.
	AddResolvePassInternal(GraphBuilder, View, TargetTexture, nullptr, ERenderTargetLoadAction::ENoAction, ScaledViewRect, true, true, BackgroundTexture);
}

} // namespace AVBOIT
