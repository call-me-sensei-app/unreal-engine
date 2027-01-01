// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ScenePrivate.h"
#include "SceneUtils.h"
#include "PipelineStateCache.h"
#include "ShaderParameterStruct.h"
#include "PixelShaderUtils.h"
#include "ReflectionEnvironment.h"
#include "DistanceFieldAmbientOcclusion.h"
#include "SceneTextureParameters.h"
#include "IndirectLightRendering.h"
#include "LumenRadianceCache.h"
#include "LumenRadianceCacheInternal.h"
#include "RayTracing/RaytracingOptions.h"
#include "RayTracing/RayTracingLighting.h"
#include "LumenHardwareRayTracingCommon.h"
#include "LumenScreenProbeGather.h"
#include "DeferredShadingRenderer.h"
#include "Rendering/NaniteResources.h"

static TAutoConsoleVariable<int32> CVarLumenRadianceCacheHardwareRayTracingFarField(
	TEXT("r.Lumen.RadianceCache.HardwareRayTracing.FarField"),
	1,
	TEXT("Determines whether a second trace will be fired for far-field contribution (Default = 1)"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

bool LumenRadianceCache::UseHitLighting(const FViewInfo& View, EDiffuseIndirectMethod DiffuseIndirectMethod)
{
	if (LumenHardwareRayTracing::IsRayGenSupported(View.GetShaderPlatform()))
	{
		return LumenHardwareRayTracing::GetHitLightingMode(View, DiffuseIndirectMethod) == LumenHardwareRayTracing::EHitLightingMode::HitLighting;
	}

	return false;
}

#if RHI_RAYTRACING

namespace LumenRadianceCache
{
	static constexpr int32 MaxBatchSize = 2;

	enum class ERayTracingPass
	{
		Default,
		FarField,
		HitLighting,

		MAX
	};

	BEGIN_SHADER_PARAMETER_STRUCT(FRadianceCacheTracingParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float4>, ProbeTraceData)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float4>, ProbeWorldOffset)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, ProbeTraceTileAllocator)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint2>, ProbeTraceTileData)
		SHADER_PARAMETER_ARRAY(FVector4f, RadianceProbeSettings, [LumenRadianceCache::MaxClipmaps])
		SHADER_PARAMETER(uint32, RadianceProbeResolution)
		SHADER_PARAMETER(uint32, ProbeAtlasResolutionModuloMask)
		SHADER_PARAMETER(uint32, ProbeAtlasResolutionDivideShift)
		SHADER_PARAMETER(uint32, FarField)
		SHADER_PARAMETER(uint32, SkyVisibility)
		SHADER_PARAMETER(uint32, SkylightLeaking)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, CompactedTraceTexelAllocator)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, CompactedTraceTexelData)
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FBatchRadianceCacheTracingParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenIndirectTracingParameters, IndirectTracingParameters)
		SHADER_PARAMETER_STRUCT_ARRAY(FRadianceCacheTracingParameters, RadianceCache, [MaxBatchSize])
		SHADER_PARAMETER(FVector3f, TargetFormatQuantizationError)
	END_SHADER_PARAMETER_STRUCT()
}

class FLumenRadianceCacheHardwareRayTracing : public FLumenHardwareRayTracingShaderBase
{
	DECLARE_LUMEN_RAYTRACING_SHADER(FLumenRadianceCacheHardwareRayTracing)

	// Parameters
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		RDG_BUFFER_ACCESS(HardwareRayTracingIndirectArgs, ERHIAccess::IndirectArgs | ERHIAccess::SRVCompute)
		SHADER_PARAMETER_RDG_TEXTURE_UAV_ARRAY(RWTexture2D, RWRadianceProbeAtlasTexture, [LumenRadianceCache::MaxBatchSize])
		SHADER_PARAMETER_RDG_TEXTURE_UAV_ARRAY(RWTexture2D, RWSkyVisibilityProbeAtlasTexture, [LumenRadianceCache::MaxBatchSize])
		SHADER_PARAMETER_RDG_TEXTURE_UAV_ARRAY(RWTexture2D, RWDepthProbeAtlasTexture, [LumenRadianceCache::MaxBatchSize])
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenHardwareRayTracingShaderBase::FSharedParameters, SharedParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(LumenRadianceCache::FBatchRadianceCacheTracingParameters, BatchTracingParameters)
		SHADER_PARAMETER(uint32, HitLightingForceOpaque)
		SHADER_PARAMETER(uint32, HitLightingShadowMode)
		SHADER_PARAMETER(uint32, HitLightingShadowTranslucencyMode)
		SHADER_PARAMETER(uint32, HitLightingDirectLighting)
		SHADER_PARAMETER(uint32, HitLightingSkylight)
		SHADER_PARAMETER(float, NearFieldMaxTraceDistance)
		SHADER_PARAMETER(float, NearFieldSceneRadius)
		SHADER_PARAMETER(float, FarFieldMaxTraceDistance)
		SHADER_PARAMETER(float, PullbackBias)
	END_SHADER_PARAMETER_STRUCT()

	class FRayTracingPass : SHADER_PERMUTATION_ENUM_CLASS("RAY_TRACING_PASS", LumenRadianceCache::ERayTracingPass);
	class FUseShaderExecutionReordering : SHADER_PERMUTATION_BOOL("RAY_TRACING_USE_SER");
	class FFarFieldOcclusionOnly : SHADER_PERMUTATION_BOOL("FAR_FIELD_OCCLUSION_ONLY");
	class FRadianceCacheSkyVisibility : SHADER_PERMUTATION_BOOL("RADIANCE_CACHE_SKY_VISIBILITY");
	class FRadianceCacheBatchSize : SHADER_PERMUTATION_RANGE_INT("RADIANCE_CACHE_BATCH_SIZE", 1, LumenRadianceCache::MaxBatchSize);
	class FLumenWorldCache : SHADER_PERMUTATION_BOOL("LUMEN_WORLD_CACHE");
	using FPermutationDomain = TShaderPermutationDomain<FLumenHardwareRayTracingShaderBase::FBasePermutationDomain, FRayTracingPass, FUseShaderExecutionReordering, FFarFieldOcclusionOnly, FRadianceCacheSkyVisibility, FRadianceCacheBatchSize, FLumenWorldCache>;

	static FPermutationDomain RemapPermutation(FPermutationDomain PermutationVector)
	{
		if (PermutationVector.Get<FRayTracingPass>() != LumenRadianceCache::ERayTracingPass::FarField)
		{
			PermutationVector.Set<FFarFieldOcclusionOnly>(false);
		}

		if (PermutationVector.Get<FRayTracingPass>() != LumenRadianceCache::ERayTracingPass::HitLighting)
		{
			PermutationVector.Set<FUseShaderExecutionReordering>(false);
		}

		return PermutationVector;
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters, Lumen::ERayTracingShaderDispatchType ShaderDispatchType)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (RemapPermutation(PermutationVector) != PermutationVector)
		{
			return false;
		}

		const bool bHitLighting = PermutationVector.Get<FRayTracingPass>() == LumenRadianceCache::ERayTracingPass::HitLighting;
		if ((ShaderDispatchType == Lumen::ERayTracingShaderDispatchType::Inline) == bHitLighting)
		{
			return false;
		}

		// Does platform support SER?
		if (PermutationVector.Get<FUseShaderExecutionReordering>() && !FDataDrivenShaderPlatformInfo::GetSupportsShaderExecutionReordering(Parameters.Platform))
		{
			return false;
		}

		if (PermutationVector.Get<FLumenWorldCache>() && !LumenWorldCache::ShouldCompileShaders(Parameters.Platform))
		{
			return false;
		}

		return DoesPlatformSupportLumenGI(Parameters.Platform)
			&& LumenHardwareRayTracing::ShouldCompileLumenHardwareRayTracingShaders(Parameters.Platform)
			&& FLumenHardwareRayTracingShaderBase::ShouldCompilePermutation(Parameters, ShaderDispatchType);
	}
		
	static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		return FLumenHardwareRayTracingShaderBase::ShouldPrecachePermutation(Parameters);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, Lumen::ERayTracingShaderDispatchType ShaderDispatchType, FShaderCompilerEnvironment& OutEnvironment)
	{
		FLumenHardwareRayTracingShaderBase::ModifyCompilationEnvironment(Parameters, ShaderDispatchType, Lumen::ESurfaceCacheSampling::AlwaysResidentPagesWithoutFeedback, OutEnvironment);

		FPermutationDomain PermutationVector(Parameters.PermutationId);
		OutEnvironment.SetDefine(TEXT("ENABLE_NEAR_FIELD_TRACING"), PermutationVector.Get<FRayTracingPass>() == LumenRadianceCache::ERayTracingPass::Default ? 1 : 0);
		OutEnvironment.SetDefine(TEXT("ENABLE_FAR_FIELD_TRACING"), PermutationVector.Get<FRayTracingPass>() == LumenRadianceCache::ERayTracingPass::FarField ? 1 : 0);
	}

	static ERayTracingPayloadType GetRayTracingPayloadType(const int32 PermutationId)
	{
		return ERayTracingPayloadType::RayTracingMaterial;
	}

	static uint32 GetGroupSize()
	{
		return LumenRadianceCache::TRACE_TILE_SIZE_2D;
	}
};

IMPLEMENT_LUMEN_RAYGEN_AND_COMPUTE_RAYTRACING_SHADERS(FLumenRadianceCacheHardwareRayTracing)

IMPLEMENT_GLOBAL_SHADER(FLumenRadianceCacheHardwareRayTracingCS, "/Engine/Private/Lumen/LumenRadianceCacheHardwareRayTracing.usf", "LumenRadianceCacheHardwareRayTracingCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FLumenRadianceCacheHardwareRayTracingRGS, "/Engine/Private/Lumen/LumenRadianceCacheHardwareRayTracing.usf", "LumenRadianceCacheHardwareRayTracingRGS", SF_RayGen);

class FLumenRadianceCacheHardwareRayTracingIndirectArgsCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FLumenRadianceCacheHardwareRayTracingIndirectArgsCS)
	SHADER_USE_PARAMETER_STRUCT(FLumenRadianceCacheHardwareRayTracingIndirectArgsCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV_ARRAY(Buffer<uint>, CompactedTraceTexelAllocator, [LumenRadianceCache::MaxBatchSize])
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWHardwareRayTracingIndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWResolveIndirectArgs)
		SHADER_PARAMETER(FIntPoint, OutputThreadGroupSize)
		SHADER_PARAMETER(int32, bIsTileAllocator)
	END_SHADER_PARAMETER_STRUCT()

	class FResolveIndirectArgs : SHADER_PERMUTATION_BOOL("RESOLVE_INDIRECT_ARGS");
	class FRadianceCacheBatchSize : SHADER_PERMUTATION_RANGE_INT("RADIANCE_CACHE_BATCH_SIZE", 1, LumenRadianceCache::MaxBatchSize);
	using FPermutationDomain = TShaderPermutationDomain<FResolveIndirectArgs, FRadianceCacheBatchSize>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}
};

IMPLEMENT_GLOBAL_SHADER(FLumenRadianceCacheHardwareRayTracingIndirectArgsCS, "/Engine/Private/Lumen/LumenRadianceCacheHardwareRayTracing.usf", "LumenRadianceCacheHardwareRayTracingIndirectArgsCS", SF_Compute);

class FRadianceCacheCompactTracesCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FRadianceCacheCompactTracesCS)
	SHADER_USE_PARAMETER_STRUCT(FRadianceCacheCompactTracesCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		RDG_BUFFER_ACCESS(ResolveIndirectArgs, ERHIAccess::IndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_UAV_ARRAY(RWBuffer<uint>, RWCompactedTraceTexelAllocator, [LumenRadianceCache::MaxBatchSize])
		SHADER_PARAMETER_RDG_BUFFER_UAV_ARRAY(RWBuffer<uint>, RWCompactedTraceTexelData, [LumenRadianceCache::MaxBatchSize])
		SHADER_PARAMETER_STRUCT_INCLUDE(LumenRadianceCache::FBatchRadianceCacheTracingParameters, BatchTracingParameters)
		SHADER_PARAMETER_RDG_TEXTURE_ARRAY(Texture2D<uint>, DepthProbeAtlasTexture, [LumenRadianceCache::MaxBatchSize])
	END_SHADER_PARAMETER_STRUCT()

	class FRadianceCacheBatchSize : SHADER_PERMUTATION_RANGE_INT("RADIANCE_CACHE_BATCH_SIZE", 1, LumenRadianceCache::MaxBatchSize);
	using FPermutationDomain = TShaderPermutationDomain<FRadianceCacheBatchSize>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}
};

IMPLEMENT_GLOBAL_SHADER(FRadianceCacheCompactTracesCS, "/Engine/Private/Lumen/LumenRadianceCacheHardwareRayTracing.usf", "RadianceCacheCompactTracesCS", SF_Compute);

bool UseFarFieldForRadianceCache(const FSceneViewFamily& ViewFamily)
{
	return Lumen::UseFarField(ViewFamily) && CVarLumenRadianceCacheHardwareRayTracingFarField.GetValueOnRenderThread();
}

void FDeferredShadingSceneRenderer::PrepareLumenHardwareRayTracingRadianceCache(const FViewInfo& View, TArray<FRHIRayTracingShader*>& OutRayGenShaders)
{
	const bool bUseHitLighting = LumenRadianceCache::UseHitLighting(View, GetViewPipelineState(View).DiffuseIndirectMethod);

	if (Lumen::UseHardwareRayTracing(*View.Family) && bUseHitLighting)
	{
		for (int32 BatchSize = 1; BatchSize <= LumenRadianceCache::MaxBatchSize; ++BatchSize)
		{
			FLumenRadianceCacheHardwareRayTracingRGS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingRGS::FLumenWorldCache>(LumenWorldCache::IsEnabled(*View.Family));
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingRGS::FRayTracingPass>(LumenRadianceCache::ERayTracingPass::HitLighting);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingRGS::FUseShaderExecutionReordering>(LumenHardwareRayTracing::UseShaderExecutionReordering(View.GetShaderPlatform()));
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingRGS::FFarFieldOcclusionOnly>(false);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingRGS::FRadianceCacheSkyVisibility>(LumenScreenProbeGather::UseRadianceCacheSkyVisibility());
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingRGS::FRadianceCacheBatchSize>(BatchSize);
			PermutationVector = FLumenRadianceCacheHardwareRayTracingRGS::RemapPermutation(PermutationVector);

			TShaderRef<FLumenRadianceCacheHardwareRayTracingRGS> RayGenerationShader = View.ShaderMap->GetShader<FLumenRadianceCacheHardwareRayTracingRGS>(PermutationVector);
			OutRayGenShaders.Add(RayGenerationShader.GetRayTracingShader());
		}
	}
}

namespace LumenRadianceCache
{
	struct FHardwareRayTracingIndirectArgs
	{
		FRDGBufferRef TracingIndirectArgs = nullptr;
		FRDGBufferRef ResolveIndirectArgs = nullptr;
	};

	struct FHardwareRayTracingWriteResources
	{
		FRDGTextureRef RadianceProbeAtlasTextures[MaxBatchSize] = {};
		FRDGTextureRef SkyVisibilityProbeAtlasTextures[MaxBatchSize] = {};
		FRDGTextureRef DepthProbeAtlasTextures[MaxBatchSize] = {};
	};

	void DispatchRayGenOrComputeShader(
		FRDGBuilder& GraphBuilder,
		const FScene* Scene,
		const FViewInfo& View,
		const FSceneTextureParameters& SceneTextures,
		const FLumenCardTracingParameters& TracingParameters,
		LumenRadianceCache::FBatchRadianceCacheTracingParameters& BatchTracingParameters,
		const FLumenRadianceCacheHardwareRayTracing::FPermutationDomain& PermutationVector,
		EDiffuseIndirectMethod DiffuseIndirectMethod,
		bool bUseFarField,
		FRDGBufferRef HardwareRayTracingIndirectArgsBuffer,
		const FHardwareRayTracingWriteResources& WriteResources,
		ERDGPassFlags ComputePassFlags)
	{
		const int32 BatchSize = PermutationVector.Get<FLumenRadianceCacheHardwareRayTracing::FRadianceCacheBatchSize>();
		FLumenRadianceCacheHardwareRayTracing::FParameters* PassParameters = GraphBuilder.AllocParameters<FLumenRadianceCacheHardwareRayTracing::FParameters>();

		for (int32 IndexInBatch = 0; IndexInBatch < BatchSize; ++IndexInBatch)
		{
			PassParameters->RWRadianceProbeAtlasTexture[IndexInBatch] = GraphBuilder.CreateUAV(WriteResources.RadianceProbeAtlasTextures[IndexInBatch]);
			PassParameters->RWSkyVisibilityProbeAtlasTexture[IndexInBatch] = WriteResources.SkyVisibilityProbeAtlasTextures[IndexInBatch] ? GraphBuilder.CreateUAV(WriteResources.SkyVisibilityProbeAtlasTextures[IndexInBatch]) : nullptr;
			PassParameters->RWDepthProbeAtlasTexture[IndexInBatch] = GraphBuilder.CreateUAV(WriteResources.DepthProbeAtlasTextures[IndexInBatch]);
		}

		SetLumenHardwareRayTracingSharedParameters(
			GraphBuilder,
			SceneTextures,
			View,
			TracingParameters,
			&PassParameters->SharedParameters);

		PassParameters->HardwareRayTracingIndirectArgs = HardwareRayTracingIndirectArgsBuffer;
		PassParameters->BatchTracingParameters = BatchTracingParameters;
		PassParameters->HitLightingForceOpaque = LumenHardwareRayTracing::UseHitLightingForceOpaque();
		PassParameters->HitLightingShadowMode = LumenHardwareRayTracing::GetHitLightingShadowMode();
		PassParameters->HitLightingShadowTranslucencyMode = LumenHardwareRayTracing::GetHitLightingShadowTranslucencyMode();
		PassParameters->HitLightingDirectLighting = LumenHardwareRayTracing::UseHitLightingDirectLighting() ? 1 : 0;
		PassParameters->HitLightingSkylight = LumenHardwareRayTracing::UseHitLightingSkylight(DiffuseIndirectMethod) ? 1 : 0;
		PassParameters->NearFieldMaxTraceDistance = PassParameters->BatchTracingParameters.IndirectTracingParameters.MaxTraceDistance;
		PassParameters->NearFieldSceneRadius = Lumen::GetNearFieldSceneRadius(View, bUseFarField);
		PassParameters->FarFieldMaxTraceDistance = Lumen::GetFarFieldMaxTraceDistance();
		PassParameters->PullbackBias = Lumen::GetHardwareRayTracingPullbackBias();

		const LumenRadianceCache::ERayTracingPass RayTracingPass = PermutationVector.Get<FLumenRadianceCacheHardwareRayTracing::FRayTracingPass>();
		const bool bInlineRayTracing = RayTracingPass != LumenRadianceCache::ERayTracingPass::HitLighting;
		const FString RayTracingPassName = RayTracingPass == LumenRadianceCache::ERayTracingPass::HitLighting ? TEXT("hit-lighting") : (RayTracingPass == LumenRadianceCache::ERayTracingPass::FarField ? TEXT("far-field") : TEXT("default"));

		if (bInlineRayTracing)
		{
			// Inline always runs as an indirect compute shader
			FLumenRadianceCacheHardwareRayTracingCS::AddLumenRayTracingDispatchIndirect(
				GraphBuilder,
				RDG_EVENT_NAME("HardwareRayTracingCS %s", *RayTracingPassName),
				View,
				PermutationVector,
				PassParameters,
				PassParameters->HardwareRayTracingIndirectArgs,
				0,
				ComputePassFlags);
		}
		else
		{
			FLumenRadianceCacheHardwareRayTracingRGS::AddLumenRayTracingDispatchIndirect(
				GraphBuilder,
				RDG_EVENT_NAME("HardwareRayTracingRGS %s", *RayTracingPassName),
				View,
				PermutationVector,
				PassParameters,
				PassParameters->HardwareRayTracingIndirectArgs,
				0,
				ComputePassFlags);
		}
	}

	FHardwareRayTracingIndirectArgs BuildHardwareRayTracingIndirectArgs(
		FRDGBuilder& GraphBuilder,
		const FViewInfo& View,
		TConstArrayView<FRDGBufferRef> TileOrRayAllocatorArray,
		bool bIsTileAllocator,
		bool bProduceResolveIndirectArgs,
		bool bInlineRayTracing,
		ERDGPassFlags ComputePassFlags,
		const TCHAR* PassNameExtra = TEXT(""))
	{
		const uint32 BatchSize = TileOrRayAllocatorArray.Num();
		check(BatchSize <= LumenRadianceCache::MaxBatchSize);

		FHardwareRayTracingIndirectArgs Out;
		Out.TracingIndirectArgs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(1), TEXT("Lumen.RadianceCache.HardwareRayTracing.IndirectArgsBuffer"));
		Out.ResolveIndirectArgs = bProduceResolveIndirectArgs ? GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(1), TEXT("Lumen.RadianceCache.HardwareRayTracing.ResolveIndirectArgs")) : nullptr;

		FLumenRadianceCacheHardwareRayTracingIndirectArgsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FLumenRadianceCacheHardwareRayTracingIndirectArgsCS::FParameters>();
		for (uint32 IndexInBatch = 0; IndexInBatch < BatchSize; ++IndexInBatch)
		{
			PassParameters->CompactedTraceTexelAllocator[IndexInBatch] = GraphBuilder.CreateSRV(TileOrRayAllocatorArray[IndexInBatch], PF_R32_UINT);
		}
		PassParameters->RWHardwareRayTracingIndirectArgs = GraphBuilder.CreateUAV(Out.TracingIndirectArgs);
		PassParameters->RWResolveIndirectArgs = bProduceResolveIndirectArgs ? GraphBuilder.CreateUAV(Out.ResolveIndirectArgs) : nullptr;
		PassParameters->OutputThreadGroupSize = bInlineRayTracing ? FLumenRadianceCacheHardwareRayTracingCS::GetThreadGroupSize(View.GetShaderPlatform()) : FLumenRadianceCacheHardwareRayTracingRGS::GetThreadGroupSize();
		PassParameters->bIsTileAllocator = bIsTileAllocator ? 1 : 0;

		FLumenRadianceCacheHardwareRayTracingIndirectArgsCS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingIndirectArgsCS::FResolveIndirectArgs>(bProduceResolveIndirectArgs);
		PermutationVector.Set<FLumenRadianceCacheHardwareRayTracingIndirectArgsCS::FRadianceCacheBatchSize>(BatchSize);
		TShaderRef<FLumenRadianceCacheHardwareRayTracingIndirectArgsCS> ComputeShader = View.ShaderMap->GetShader<FLumenRadianceCacheHardwareRayTracingIndirectArgsCS>(PermutationVector);

		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("HardwareRayTracingIndirectArgs %s%sBatchSize:%d", PassNameExtra, FCString::Strlen(PassNameExtra) > 0 ? TEXT(" ") : TEXT(""), BatchSize),
			ComputePassFlags,
			ComputeShader,
			PassParameters,
			FIntVector(1, 1, 1));

		return Out;
	}
}

#endif // RHI_RAYTRACING

extern int32 GRadianceCacheForceFullUpdate;

void LumenRadianceCache::RenderLumenHardwareRayTracingRadianceCache(
	FRDGBuilder& GraphBuilder,
	const FScene* Scene,
	const FLumenSceneFrameTemporaries& FrameTemporaries,
	const TInlineArray<FUpdateInputs>& InputArray,
	TInlineArray<FUpdateOutputs>& OutputArray,
	const TInlineArray<FRadianceCacheSetup>& SetupOutputArray,
	const TInlineArray<FRDGBufferRef>& ProbeTraceTileAllocatorArray,
	const TInlineArray<FRDGBufferRef>& ProbeTraceTileDataArray,
	const TInlineArray<FRDGBufferRef>& ProbeTraceDataArray,
	const TInlineArray<FRDGBufferRef>& ProbeWorldOffsetArray,
	ERDGPassFlags ComputePassFlags)
{
#if RHI_RAYTRACING
	// Update multiple radiance caches at once in order to overlap work in a common case - single view with an opaque and an translucent radiance cache
	// Normal draw overlap doesn't work with our D3D12 RHI, so need to do it manually inside every dispatch
	for (int32 BaseRadianceCacheIndex = 0; BaseRadianceCacheIndex < InputArray.Num(); BaseRadianceCacheIndex += LumenRadianceCache::MaxBatchSize)
	{
		const FViewInfo& View = InputArray[BaseRadianceCacheIndex].View;
		const int32 ViewIndex = InputArray[BaseRadianceCacheIndex].ViewIndex;
		const FSceneTextureParameters& SceneTextures = GetSceneTextureParameters(GraphBuilder, View);
		const uint32 BatchSize = FMath::Min(LumenRadianceCache::MaxBatchSize, InputArray.Num() - BaseRadianceCacheIndex);
		const EDiffuseIndirectMethod DiffuseIndirectMethod = EDiffuseIndirectMethod::Lumen;

		FLumenCardTracingParameters TracingParameters;
		GetLumenCardTracingParameters(GraphBuilder, View, ViewIndex, *Scene->GetLumenSceneData(View), FrameTemporaries, /*bSurfaceCacheFeedback*/ false, TracingParameters);

		LumenRadianceCache::FBatchRadianceCacheTracingParameters BatchTracingParameters;
		SetupLumenDiffuseTracingParametersForProbe(View, BatchTracingParameters.IndirectTracingParameters, /*DiffuseConeHalfAngle*/ -1.0f);
		BatchTracingParameters.TargetFormatQuantizationError = Lumen::GetLightingQuantizationError();

		FHardwareRayTracingWriteResources WriteResources;
		bool bUseFarField = false;
		const bool bSkyVisibility0 = InputArray[BaseRadianceCacheIndex + 0].Configuration.bSkyVisibility;
		const bool bSkyVisibility1 = BatchSize > 1 && InputArray[BaseRadianceCacheIndex + 1].Configuration.bSkyVisibility;

		for (uint32 IndexInBatch = 0; IndexInBatch < BatchSize; ++IndexInBatch)
		{
			const uint32 RadianceCacheIndex = BaseRadianceCacheIndex + IndexInBatch;
			const FUpdateInputs& Inputs = InputArray[RadianceCacheIndex];
			const FUpdateOutputs& Outputs = OutputArray[RadianceCacheIndex];
			const FRadianceCacheSetup& Setup = SetupOutputArray[RadianceCacheIndex];

			FRadianceCacheTracingParameters& RadianceCacheParameters = BatchTracingParameters.RadianceCache[IndexInBatch];
			RadianceCacheParameters.ProbeTraceData = GraphBuilder.CreateSRV(ProbeTraceDataArray[RadianceCacheIndex], PF_A32B32G32R32F);
			RadianceCacheParameters.ProbeWorldOffset = GraphBuilder.CreateSRV(ProbeWorldOffsetArray[RadianceCacheIndex], Outputs.RadianceCacheState.ProbeWorldOffsetFormat);
			RadianceCacheParameters.CompactedTraceTexelAllocator = nullptr;
			RadianceCacheParameters.CompactedTraceTexelData = nullptr;
			RadianceCacheParameters.ProbeTraceTileAllocator = GraphBuilder.CreateSRV(ProbeTraceTileAllocatorArray[RadianceCacheIndex], PF_R32_UINT);
			RadianceCacheParameters.ProbeTraceTileData = GraphBuilder.CreateSRV(ProbeTraceTileDataArray[RadianceCacheIndex], PF_R32G32_UINT);

			const FRadianceCacheInterpolationParameters& InterpolationParameters = Outputs.RadianceCacheParameters;
			RadianceCacheParameters.ProbeAtlasResolutionModuloMask = InterpolationParameters.ProbeAtlasResolutionModuloMask;
			RadianceCacheParameters.ProbeAtlasResolutionDivideShift = InterpolationParameters.ProbeAtlasResolutionDivideShift;
			RadianceCacheParameters.RadianceProbeResolution = Inputs.RadianceCacheInputs.RadianceProbeResolution;
			RadianceCacheParameters.FarField = 0;
			RadianceCacheParameters.SkyVisibility = Inputs.Configuration.bSkyVisibility ? 1 : 0;
			RadianceCacheParameters.SkylightLeaking = Inputs.RadianceCacheInputs.CalculateIrradiance;

			if (UseFarFieldForRadianceCache(*View.Family) && Inputs.Configuration.bFarField)
			{
				RadianceCacheParameters.FarField = 1;
				bUseFarField = true;
			}

			for (uint32 ClipmapIndex = 0; ClipmapIndex < LumenRadianceCache::MaxClipmaps; ++ClipmapIndex)
			{
				RadianceCacheParameters.RadianceProbeSettings[ClipmapIndex] = InterpolationParameters.RadianceProbeSettings[ClipmapIndex];
			}

			WriteResources.RadianceProbeAtlasTextures[IndexInBatch] = Setup.RadianceProbeAtlasTextureSource;
			WriteResources.SkyVisibilityProbeAtlasTextures[IndexInBatch] = Setup.SkyVisibilityProbeAtlasTextureSource;
			WriteResources.DepthProbeAtlasTextures[IndexInBatch] = Setup.DepthProbeAtlasTexture;

			if (!WriteResources.SkyVisibilityProbeAtlasTextures[IndexInBatch] && (bSkyVisibility0 || bSkyVisibility1))
			{
				WriteResources.SkyVisibilityProbeAtlasTextures[IndexInBatch] = GraphBuilder.CreateTexture(
					FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_G8, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV),
					TEXT("Lumen.RadianceCache.DummySkyVisibilityProbeAtlasTexture"));
			}
		}

		const bool bUseHitLighting = LumenRadianceCache::UseHitLighting(View, DiffuseIndirectMethod);
		const bool bInlineRayTracing = !bUseHitLighting;

		// Setup indirect parameters
		const FHardwareRayTracingIndirectArgs IndirectArgs = BuildHardwareRayTracingIndirectArgs(
			GraphBuilder,
			View,
			MakeConstArrayView(&ProbeTraceTileAllocatorArray[BaseRadianceCacheIndex], BatchSize),
			true /*bIsTileAllocator*/,
			true /*bProduceResolveIndirectArgs*/,
			bInlineRayTracing,
			ComputePassFlags);

		// Default tracing of near-field
		{
			FLumenRadianceCacheHardwareRayTracing::FPermutationDomain PermutationVector;
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FLumenWorldCache>(LumenWorldCache::IsEnabled(*View.Family));
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FRayTracingPass>(bUseHitLighting ? ERayTracingPass::HitLighting : ERayTracingPass::Default);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FUseShaderExecutionReordering>(bUseHitLighting && LumenHardwareRayTracing::UseShaderExecutionReordering(View.GetShaderPlatform()));
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FFarFieldOcclusionOnly>(false);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FRadianceCacheSkyVisibility>(bSkyVisibility0 || bSkyVisibility1);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FRadianceCacheBatchSize>(BatchSize);
			PermutationVector = FLumenRadianceCacheHardwareRayTracing::RemapPermutation(PermutationVector);

			DispatchRayGenOrComputeShader(
				GraphBuilder,
				Scene,
				View,
				SceneTextures,
				TracingParameters,
				BatchTracingParameters,
				PermutationVector,
				DiffuseIndirectMethod,
				bUseFarField,
				IndirectArgs.TracingIndirectArgs,
				WriteResources,
				ComputePassFlags);
		}

		if (bUseFarField)
		{
			TInlineArray<FRDGBufferRef> CompactedTraceTexelAllocatorArray(BatchSize);
			TInlineArray<FRDGBufferRef> CompactedTraceTexelDataArray(BatchSize);

			for (uint32 IndexInBatch = 0; IndexInBatch < BatchSize; ++IndexInBatch)
			{
				CompactedTraceTexelAllocatorArray[IndexInBatch] = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 2), TEXT("Lumen.RadianceCache.CompactedTraceTexelAllocator"));;
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CompactedTraceTexelAllocatorArray[IndexInBatch], PF_R32_UINT), 0, ComputePassFlags);

				int32 NumCompactedTraceTexelDataElements = 1;
				if (BatchTracingParameters.RadianceCache[IndexInBatch].FarField != 0)
				{
					const FRadianceCacheSetup& Setup = SetupOutputArray[BaseRadianceCacheIndex + IndexInBatch];
					const FIntPoint TempProbeAtlasSizeInTexels = Setup.UpdateParameters.TempProbeAtlasSizeInProbes * InputArray[BaseRadianceCacheIndex + IndexInBatch].RadianceCacheInputs.RadianceProbeResolution;
					NumCompactedTraceTexelDataElements = TempProbeAtlasSizeInTexels.X * TempProbeAtlasSizeInTexels.Y;
				}

				CompactedTraceTexelDataArray[IndexInBatch] = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), NumCompactedTraceTexelDataElements), TEXT("Lumen.RadianceCache.CompactedTraceTexelData"));
			}

			// Compact unfinished traces
			{
				FRadianceCacheCompactTracesCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FRadianceCacheCompactTracesCS::FParameters>();
				for (uint32 IndexInBatch = 0; IndexInBatch < BatchSize; ++IndexInBatch)
				{
					PassParameters->RWCompactedTraceTexelAllocator[IndexInBatch] = GraphBuilder.CreateUAV(CompactedTraceTexelAllocatorArray[IndexInBatch], PF_R32_UINT);
					PassParameters->RWCompactedTraceTexelData[IndexInBatch] = GraphBuilder.CreateUAV(CompactedTraceTexelDataArray[IndexInBatch], PF_R32_UINT);
					PassParameters->DepthProbeAtlasTexture[IndexInBatch] = WriteResources.DepthProbeAtlasTextures[IndexInBatch];
				}
				PassParameters->ResolveIndirectArgs = IndirectArgs.ResolveIndirectArgs;
				PassParameters->BatchTracingParameters = BatchTracingParameters;

				FRadianceCacheCompactTracesCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FRadianceCacheCompactTracesCS::FRadianceCacheBatchSize>(BatchSize);
				auto ComputeShader = View.ShaderMap->GetShader<FRadianceCacheCompactTracesCS>(PermutationVector);

				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("CompactTraces"),
					ComputePassFlags,
					ComputeShader,
					PassParameters,
					PassParameters->ResolveIndirectArgs,
					0);
			}

			for (uint32 IndexInBatch = 0; IndexInBatch < BatchSize; ++IndexInBatch)
			{
				FRadianceCacheTracingParameters& RadianceCache = BatchTracingParameters.RadianceCache[IndexInBatch];
				RadianceCache.CompactedTraceTexelAllocator = GraphBuilder.CreateSRV(CompactedTraceTexelAllocatorArray[IndexInBatch], PF_R32_UINT);
				RadianceCache.CompactedTraceTexelData = GraphBuilder.CreateSRV(CompactedTraceTexelDataArray[IndexInBatch], PF_R32_UINT);
			}

			// Setup indirect parameters for the Far Field re-trace
			const FHardwareRayTracingIndirectArgs FarFieldIndirectArgs = BuildHardwareRayTracingIndirectArgs(
				GraphBuilder,
				View,
				MakeConstArrayView(CompactedTraceTexelAllocatorArray.GetData(), BatchSize),
				false /*bIsTileAllocator*/,
				false /*bProduceResolveIndirectArgs*/,
				true /*bInlineRayTracing*/,
				ComputePassFlags,
				TEXT("FarField"));

			FLumenRadianceCacheHardwareRayTracing::FPermutationDomain PermutationVector;
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FLumenWorldCache>(LumenWorldCache::IsEnabled(*View.Family));
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FRayTracingPass>(ERayTracingPass::FarField);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FFarFieldOcclusionOnly>(Lumen::UseFarFieldOcclusionOnly());
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FRadianceCacheSkyVisibility>(bSkyVisibility0 || bSkyVisibility1);
			PermutationVector.Set<FLumenRadianceCacheHardwareRayTracing::FRadianceCacheBatchSize>(BatchSize);
			PermutationVector = FLumenRadianceCacheHardwareRayTracing::RemapPermutation(PermutationVector);

			DispatchRayGenOrComputeShader(
				GraphBuilder,
				Scene,
				View,
				SceneTextures,
				TracingParameters,
				BatchTracingParameters,
				PermutationVector,
				DiffuseIndirectMethod,
				bUseFarField,
				FarFieldIndirectArgs.TracingIndirectArgs,
				WriteResources,
				ComputePassFlags);
		}
	}
#else
	unimplemented();
#endif // RHI_RAYTRACING
}