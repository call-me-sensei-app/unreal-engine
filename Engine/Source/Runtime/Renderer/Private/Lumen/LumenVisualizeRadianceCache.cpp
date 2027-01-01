// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LumenRadianceCache.h"
#include "ShaderFeatureMask.h"
#include "DeferredShadingRenderer.h"
#include "LumenScreenProbeGather.h"
#include "LumenTranslucencyVolumeLighting.h"
#include "SceneViewState.h"
#include "ShaderPrintParameters.h"

static TAutoConsoleVariable<int32> CVarLumenRadianceCacheVisualize(
	TEXT("r.Lumen.RadianceCache.Visualize"),
	0,
	TEXT("Whether to visualize radiance cache probes.\n")
	TEXT("0 - Disabled\n")
	TEXT("1 - Radiance\n")
	TEXT("2 - Irradiance\n")
	TEXT("3 - Sky Visibility\n")
	TEXT("4 - Update Rate"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarLumenRadianceCacheDebugSource(
	TEXT("r.Lumen.RadianceCache.Debug.Source"),
	0,
	TEXT("Which radiance cache r.Lumen.RadianceCache.Visualize and r.Lumen.RadianceCache.Stats show.\n")
	TEXT("0 - Final Gather (Screen Probe Gather or Irradiance Field Gather)\n")
	TEXT("1 - Translucency Volume"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarLumenRadianceCacheStats(
	TEXT("r.Lumen.RadianceCache.Stats"),
	false,
	TEXT("GPU print out update stats and the priority histogram of the radiance cache selected by r.Lumen.RadianceCache.Debug.Source."),
	ECVF_RenderThreadSafe
);

namespace LumenRadianceCache
{
	enum class EDebugSource : uint8
	{
		FinalGather,
		TranslucencyVolume
	};

	static EDebugSource GetDebugSource()
	{
		return CVarLumenRadianceCacheDebugSource.GetValueOnRenderThread() == 1 ? EDebugSource::TranslucencyVolume : EDebugSource::FinalGather;
	}

	static const FRadianceCacheState& GetDebugRadianceCacheState(const FSceneViewState& ViewState)
	{
		return GetDebugSource() == EDebugSource::TranslucencyVolume ? ViewState.Lumen.TranslucencyVolumeRadianceCacheState : ViewState.Lumen.RadianceCacheState;
	}
}

bool LumenRadianceCache::ShouldPrintStats(const FViewInfo& View, const FRadianceCacheState& RadianceCacheState)
{
	return CVarLumenRadianceCacheStats.GetValueOnRenderThread()
		&& View.ViewState
		&& &RadianceCacheState == &GetDebugRadianceCacheState(*View.ViewState);
}

static TAutoConsoleVariable<int32> CVarLumenRadianceCacheVisualizeUpdateRateMaxFrames(
	TEXT("r.Lumen.RadianceCache.Visualize.UpdateRateMaxFrames"),
	64,
	TEXT("Number of frames since the last probe update which maps to the end of the color gradient in r.Lumen.RadianceCache.Visualize 4."),
	ECVF_RenderThreadSafe
);

float GLumenRadianceCacheVisualizeRadiusScale = 1.0f;
FAutoConsoleVariableRef CVarLumenRadianceCacheVisualizeRadiusScale(
	TEXT("r.Lumen.RadianceCache.Visualize.RadiusScale"),
	GLumenRadianceCacheVisualizeRadiusScale,
	TEXT("Scales the size of the spheres used to visualize radiance cache samples."),
	ECVF_RenderThreadSafe
);

int32 GLumenRadianceCacheVisualizeClipmapIndex = -1;
FAutoConsoleVariableRef CVarLumenRadianceCacheVisualizeClipmapIndex(
	TEXT("r.Lumen.RadianceCache.Visualize.ClipmapIndex"),
	GLumenRadianceCacheVisualizeClipmapIndex,
	TEXT("Selects which radiance cache clipmap should be visualized. -1 visualizes all clipmaps at once."),
	ECVF_RenderThreadSafe
);

BEGIN_SHADER_PARAMETER_STRUCT(FVisualizeRadianceCacheCommonParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(LumenRadianceCache::FRadianceCacheInterpolationParameters, RadianceCacheParameters)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FReflectionUniformParameters, ReflectionStruct)
	SHADER_PARAMETER(FVector4f, ClipmapCornerTWSAndCellSizeForVisualization)
	SHADER_PARAMETER(float, VisualizeProbeRadiusScale)
	SHADER_PARAMETER(uint32, ProbeClipmapIndex)
END_SHADER_PARAMETER_STRUCT()

class FClearProbeVisualizeBufferCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FClearProbeVisualizeBufferCS)
	SHADER_USE_PARAMETER_STRUCT(FClearProbeVisualizeBufferCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWProbeVisualizeBufferIndirectArguments)
	END_SHADER_PARAMETER_STRUCT()

public:

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static uint32 GetGroupSize()
	{
		return 64;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FClearProbeVisualizeBufferCS, "/Engine/Private/Lumen/LumenVisualizeRadianceCache.usf", "ClearProbeVisualizeBufferCS", SF_Compute);

class FBuildProbeVisualizeBufferCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FBuildProbeVisualizeBufferCS)
	SHADER_USE_PARAMETER_STRUCT(FBuildProbeVisualizeBufferCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWProbeVisualizeBufferIndirectArguments)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint4>, RWProbeVisualizeBuffer)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FVisualizeRadianceCacheCommonParameters, VisualizeCommonParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrintUniformBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, ProbeAdaptiveIndices)
	END_SHADER_PARAMETER_STRUCT()

	class FAdaptiveProbes : SHADER_PERMUTATION_BOOL("ADAPTIVE_PROBES");
	using FPermutationDomain = TShaderPermutationDomain<FAdaptiveProbes>;

public:

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static uint32 GetGroupSize()
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FBuildProbeVisualizeBufferCS, "/Engine/Private/Lumen/LumenVisualizeRadianceCache.usf", "BuildProbeVisualizeBufferCS", SF_Compute);

class FVisualizeRadianceCacheVS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FVisualizeRadianceCacheVS);
	SHADER_USE_PARAMETER_STRUCT(FVisualizeRadianceCacheVS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FVisualizeRadianceCacheCommonParameters, VisualizeCommonParameters)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint4>, ProbeVisualizeBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, LastFrameProbeInterpolationMisses)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, ProbeAdaptiveIndices)
		SHADER_PARAMETER(uint32, MaxNumProbes)
		RDG_BUFFER_ACCESS(IndirectDrawParameter, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	class FAdaptiveProbes : SHADER_PERMUTATION_BOOL("ADAPTIVE_PROBES");
	using FPermutationDomain = TShaderPermutationDomain<FAdaptiveProbes>;

public:
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FVisualizeRadianceCacheVS,"/Engine/Private/Lumen/LumenVisualizeRadianceCache.usf", "VisualizeRadianceCacheVS", SF_Vertex);

class FVisualizeRadianceCachePS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FVisualizeRadianceCachePS);
	SHADER_USE_PARAMETER_STRUCT(FVisualizeRadianceCachePS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(FVisualizeRadianceCacheCommonParameters, VisualizeCommonParameters)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, ProbeAdaptiveIndices)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float>, ProbeValid)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ProbeLastTracedFrame)
		SHADER_PARAMETER(uint32, VisualizeFrameIndex)
		SHADER_PARAMETER(float, VisualizeUpdateRateInvMaxFrames)
	END_SHADER_PARAMETER_STRUCT()

public:

	// r.Lumen.RadianceCache.Visualize - 1. Must match VISUALIZE_MODE_* in LumenVisualizeRadianceCache.usf
	enum class EVisualizeMode : uint8
	{
		Radiance,
		Irradiance,
		SkyVisibility,
		UpdateRate,
		MAX
	};

	class FVisualizeMode : SHADER_PERMUTATION_ENUM_CLASS("VISUALIZE_MODE", EVisualizeMode);
	class FRadianceCacheSkyVisibility : SHADER_PERMUTATION_BOOL("RADIANCE_CACHE_SKY_VISIBILITY");
	class FAdaptiveProbes : SHADER_PERMUTATION_BOOL("ADAPTIVE_PROBES");
	using FPermutationDomain = TShaderPermutationDomain<FVisualizeMode, FRadianceCacheSkyVisibility, FAdaptiveProbes>;

	static FPermutationDomain RemapPermutation(FPermutationDomain PermutationVector)
	{
		const EVisualizeMode VisualizeMode = PermutationVector.Get<FVisualizeMode>();
		if (VisualizeMode == EVisualizeMode::SkyVisibility)
		{
			PermutationVector.Set<FRadianceCacheSkyVisibility>(true);
		}
		else if (VisualizeMode != EVisualizeMode::Radiance)
		{
			PermutationVector.Set<FRadianceCacheSkyVisibility>(false);
		}

		// Only the screen probe gather radiance cache has sky visibility, and only the irradiance field uses adaptive probes
		if (PermutationVector.Get<FRadianceCacheSkyVisibility>())
		{
			PermutationVector.Set<FAdaptiveProbes>(false);
		}

		return PermutationVector;
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (RemapPermutation(PermutationVector) != PermutationVector)
		{
			return false;
		}

		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FVisualizeRadianceCachePS, "/Engine/Private/Lumen/LumenVisualizeRadianceCache.usf", "VisualizeRadianceCachePS", SF_Pixel);

BEGIN_SHADER_PARAMETER_STRUCT(FVisualizeRadianceCacheParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FVisualizeRadianceCacheVS::FParameters, VS)
	SHADER_PARAMETER_STRUCT_INCLUDE(FVisualizeRadianceCachePS::FParameters, PS)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

void FDeferredShadingSceneRenderer::RenderLumenRadianceCacheVisualization(FRDGBuilder& GraphBuilder, const FMinimalSceneTextures& SceneTextures)
{
	if (CVarLumenRadianceCacheVisualize.GetValueOnRenderThread() == 0)
	{
		return;
	}

	const LumenRadianceCache::EDebugSource DebugSource = LumenRadianceCache::GetDebugSource();

	for (const FViewInfo& View : Views)
	{
		const FPerViewPipelineState& ViewPipelineState = GetViewPipelineState(View);
		const bool bAnyLumenActive = ViewPipelineState.DiffuseIndirectMethod == EDiffuseIndirectMethod::Lumen;
		const bool bUseIrradianceField = Lumen::GetFinalGatherMethod(*View.Family, View.GetShaderPlatform()) == ELumenFinalGatherMethod::IrradianceFieldGather;
		const bool bSourceActive = DebugSource == LumenRadianceCache::EDebugSource::TranslucencyVolume
			? CVarLumenTranslucencyVolume.GetValueOnRenderThread() != 0 && !LumenTranslucencyVolumeRadianceCache::ShareWithOpaque()
			: LumenScreenProbeGather::UseRadianceCache(View.GetShaderPlatform()) || bUseIrradianceField;

		if (View.ViewState
			&& bAnyLumenActive
			&& bSourceActive
			&& !IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::DebugVisualize))
		{
			RDG_EVENT_SCOPE(GraphBuilder, "VisualizeLumenRadianceCache");

			const FRadianceCacheState& RadianceCacheState = LumenRadianceCache::GetDebugRadianceCacheState(*View.ViewState);

			FRDGTextureRef SceneColor = SceneTextures.Color.Resolve;
			FRDGTextureRef SceneDepth = SceneTextures.Depth.Resolve;

			const LumenRadianceCache::FRadianceCacheInputs RadianceCacheInputs = DebugSource == LumenRadianceCache::EDebugSource::TranslucencyVolume ? LumenTranslucencyVolumeRadianceCache::SetupRadianceCacheInputs(View)
				: bUseIrradianceField ? LumenIrradianceFieldGather::SetupRadianceCacheInputs(View)
				: LumenScreenProbeGatherRadianceCache::SetupRadianceCacheInputs(View);

			ShaderPrint::SetEnabled(true);
			ShaderPrint::RequestSpaceForLines(RadianceCacheInputs.ProbeAtlasResolutionInProbes.X * RadianceCacheInputs.ProbeAtlasResolutionInProbes.Y);

			const int32 VisualizationClipmapIndex = FMath::Clamp(GLumenRadianceCacheVisualizeClipmapIndex, -1, RadianceCacheState.Clipmaps.Num() - 1);
			for (int32 ClipmapIndex = 0; ClipmapIndex < RadianceCacheState.Clipmaps.Num(); ++ClipmapIndex)
			{
				if (VisualizationClipmapIndex != -1 && VisualizationClipmapIndex != ClipmapIndex)
				{
					continue;
				}

				const FRadianceCacheClipmap& Clipmap = RadianceCacheState.Clipmaps[ClipmapIndex];

				FVisualizeRadianceCacheCommonParameters VisualizeCommonParameters;
				LumenRadianceCache::GetInterpolationParameters(View, GraphBuilder, RadianceCacheState, RadianceCacheInputs, VisualizeCommonParameters.RadianceCacheParameters);
				VisualizeCommonParameters.VisualizeProbeRadiusScale = GLumenRadianceCacheVisualizeRadiusScale * 0.05f;
				VisualizeCommonParameters.ProbeClipmapIndex = ClipmapIndex;
				VisualizeCommonParameters.ClipmapCornerTWSAndCellSizeForVisualization = FVector4f(FVector3f(Clipmap.CornerWorldSpace + View.ViewMatrices.GetPreViewTranslation()), Clipmap.CellSize);
				VisualizeCommonParameters.ReflectionStruct = CreateReflectionUniformBuffer(GraphBuilder, View);

				const int32 MaxNumProbes = RadianceCacheInputs.ProbeAtlasResolutionInProbes.X * RadianceCacheInputs.ProbeAtlasResolutionInProbes.Y;
				FRDGBufferRef ProbeVisualizeBufferIndirectArguments = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDrawIndexedIndirectParameters>(1), TEXT("Lumen.RadianceCache.Visualize.ProbeVisualizeBufferIndirectArguments"));
				FRDGBufferRef ProbeVisualizeBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(FUintVector4), MaxNumProbes), TEXT("Lumen.RadianceCache.Visualize.ProbeVisualizeBuffer"));
				FRDGBufferUAVRef ProbeVisualizeBufferIndirectArgumentsUAV = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(ProbeVisualizeBufferIndirectArguments));
				FRDGBufferUAVRef ProbeVisualizeBufferUAV = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(ProbeVisualizeBuffer, PF_R32G32B32A32_UINT));

				{
					FClearProbeVisualizeBufferCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FClearProbeVisualizeBufferCS::FParameters>();
					PassParameters->RWProbeVisualizeBufferIndirectArguments = ProbeVisualizeBufferIndirectArgumentsUAV;

					auto ComputeShader = View.ShaderMap->GetShader<FClearProbeVisualizeBufferCS>();
					const FIntVector GroupSize = FComputeShaderUtils::GetGroupCount(1, FClearProbeVisualizeBufferCS::GetGroupSize());

					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("ClearProbeVisualizeBuffer"),
						ERDGPassFlags::Compute,
						ComputeShader,
						PassParameters,
						GroupSize);
				}

				{
					FBuildProbeVisualizeBufferCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FBuildProbeVisualizeBufferCS::FParameters>();
					PassParameters->RWProbeVisualizeBufferIndirectArguments = ProbeVisualizeBufferIndirectArgumentsUAV;
					PassParameters->RWProbeVisualizeBuffer = ProbeVisualizeBufferUAV;
					PassParameters->View = GetShaderBinding(View.ViewUniformBuffer);
					PassParameters->VisualizeCommonParameters = VisualizeCommonParameters;
					ShaderPrint::SetParameters(GraphBuilder, View.ShaderPrintData, PassParameters->ShaderPrintUniformBuffer);
					PassParameters->ProbeAdaptiveIndices = RadianceCacheInputs.UseAdaptiveProbes != 0 ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(RadianceCacheState.ProbeAdaptiveIndices), PF_R32_UINT)) : nullptr;

					FBuildProbeVisualizeBufferCS::FPermutationDomain PermutationVector;
					PermutationVector.Set<FBuildProbeVisualizeBufferCS::FAdaptiveProbes>(RadianceCacheInputs.UseAdaptiveProbes != 0);
					auto ComputeShader = View.ShaderMap->GetShader<FBuildProbeVisualizeBufferCS>(PermutationVector);

					const FIntVector GroupSize = FComputeShaderUtils::GetGroupCount(FIntVector(RadianceCacheInputs.RadianceProbeClipmapResolution), FBuildProbeVisualizeBufferCS::GetGroupSize());

					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("BuildProbeVisualizeBuffer"),
						ERDGPassFlags::Compute,
						ComputeShader,
						PassParameters,
						GroupSize);
				}

				const bool bAdaptiveProbes = RadianceCacheInputs.UseAdaptiveProbes != 0;
				const bool bIrradiance = RadianceCacheInputs.CalculateIrradiance != 0;
				const bool bSkyVisibility = RadianceCacheInputs.UseSkyVisibility != 0;

				using EVisualizeMode = FVisualizeRadianceCachePS::EVisualizeMode;
				EVisualizeMode VisualizeMode = (EVisualizeMode)(FMath::Clamp(CVarLumenRadianceCacheVisualize.GetValueOnRenderThread(), 1, (int32)EVisualizeMode::MAX) - 1);
				if ((VisualizeMode == EVisualizeMode::Irradiance && !bIrradiance)
					|| (VisualizeMode == EVisualizeMode::SkyVisibility && !bSkyVisibility))
				{
					VisualizeMode = EVisualizeMode::Radiance;
				}

				const bool bVisualizeIrradiance = VisualizeMode == EVisualizeMode::Irradiance;
				const bool bVisualizeUpdateRate = VisualizeMode == EVisualizeMode::UpdateRate;

				FVisualizeRadianceCacheParameters* PassParameters = GraphBuilder.AllocParameters<FVisualizeRadianceCacheParameters>();
				PassParameters->VS.VisualizeCommonParameters = VisualizeCommonParameters;
				PassParameters->VS.View = GetShaderBinding(View.ViewUniformBuffer);
				PassParameters->VS.IndirectDrawParameter = ProbeVisualizeBufferIndirectArguments;
				PassParameters->VS.ProbeVisualizeBuffer = GraphBuilder.CreateSRV(ProbeVisualizeBuffer, PF_R32G32B32A32_UINT);
				PassParameters->VS.LastFrameProbeInterpolationMisses = bAdaptiveProbes ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(RadianceCacheState.ProbeInterpolationMisses), PF_R32_UINT)) : nullptr;
				PassParameters->VS.MaxNumProbes = MaxNumProbes;
				PassParameters->VS.ProbeAdaptiveIndices = bAdaptiveProbes ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(RadianceCacheState.ProbeAdaptiveIndices), PF_R32_UINT)) : nullptr;

				PassParameters->PS.VisualizeCommonParameters = VisualizeCommonParameters;
				PassParameters->PS.View = GetShaderBinding(View.ViewUniformBuffer);
				PassParameters->PS.ProbeAdaptiveIndices = bAdaptiveProbes ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(RadianceCacheState.ProbeAdaptiveIndices), PF_R32_UINT)) : nullptr;
				PassParameters->PS.ProbeValid = bVisualizeIrradiance ? LumenRadianceCache::GetProbeValidSRV(GraphBuilder, GraphBuilder.RegisterExternalBuffer(RadianceCacheState.ProbeValid)) : nullptr;
				PassParameters->PS.ProbeLastTracedFrame = bVisualizeUpdateRate ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(RadianceCacheState.ProbeLastTracedFrame)) : nullptr;
				PassParameters->PS.VisualizeFrameIndex = View.ViewState->GetFrameIndex();
				PassParameters->PS.VisualizeUpdateRateInvMaxFrames = 1.0f / FMath::Max(CVarLumenRadianceCacheVisualizeUpdateRateMaxFrames.GetValueOnRenderThread(), 1);

				FVisualizeRadianceCacheVS::FPermutationDomain PermutationVectorVS;
				PermutationVectorVS.Set<FVisualizeRadianceCacheVS::FAdaptiveProbes>(bAdaptiveProbes);
				auto VertexShader = View.ShaderMap->GetShader<FVisualizeRadianceCacheVS>(PermutationVectorVS);

				FVisualizeRadianceCachePS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FVisualizeRadianceCachePS::FVisualizeMode>(VisualizeMode);
				PermutationVector.Set<FVisualizeRadianceCachePS::FRadianceCacheSkyVisibility>(bSkyVisibility);
				PermutationVector.Set<FVisualizeRadianceCachePS::FAdaptiveProbes>(bAdaptiveProbes);
				PermutationVector = FVisualizeRadianceCachePS::RemapPermutation(PermutationVector);
				auto PixelShader = View.ShaderMap->GetShader<FVisualizeRadianceCachePS>(PermutationVector);

				PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(
					SceneDepth,
					ERenderTargetLoadAction::ENoAction,
					ERenderTargetLoadAction::ELoad,
					FExclusiveDepthStencil::DepthWrite_StencilWrite);
				PassParameters->RenderTargets[0] = FRenderTargetBinding(SceneColor, ERenderTargetLoadAction::ELoad);

				ClearUnusedGraphResources(VertexShader, &PassParameters->VS);
				ClearUnusedGraphResources(PixelShader, &PassParameters->PS);

				GraphBuilder.AddPass(
					RDG_EVENT_NAME("Visualize Radiance Cache Clipmap:%d", ClipmapIndex),
					PassParameters,
					ERDGPassFlags::Raster,
					[PassParameters, &View, VertexShader, PixelShader](FRDGAsyncTask, FRHICommandList& RHICmdList)
					{
						RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0.0f, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1.0f);

						FGraphicsPipelineStateInitializer GraphicsPSOInit;
						RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
						GraphicsPSOInit.BlendState = TStaticBlendState<CW_RGB>::GetRHI();
						GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
						GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<true, CF_DepthNear>::GetRHI();
						GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
						GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
						GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
						GraphicsPSOInit.PrimitiveType = PT_TriangleList;

						SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

						SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), PassParameters->VS);
						SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PassParameters->PS);

						RHICmdList.SetStreamSource(0, NULL, 0);

						// Marks the indirect draw parameter as used by the pass, given it's not used directly by any of the shaders.
						//PassParameters->VS.IndirectDrawParameter->MarkResourceAsUsed();

						RHICmdList.DrawIndexedPrimitiveIndirect(
							GCubeIndexBuffer.IndexBufferRHI,
							PassParameters->VS.IndirectDrawParameter->GetIndirectRHICallBuffer(),
							0);
					});
			}
		}
	}
}
