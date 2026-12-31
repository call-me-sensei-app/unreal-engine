// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LumenScreenProbeGather.h"
#include "ShaderFeatureMask.h"
#include "BasePassRendering.h"
#include "Lumen/LumenRadianceCache.h"
#include "SceneUtils.h"
#include "PipelineStateCache.h"
#include "ShaderParameterStruct.h"
#include "PixelShaderUtils.h"
#include "ReflectionEnvironment.h"
#include "DistanceFieldAmbientOcclusion.h"
#include "ScreenSpaceDenoise.h"
#include "HairStrands/HairStrandsEnvironment.h"
#include "Substrate/Substrate.h"
#include "LumenReflections.h"
#include "LumenShortRangeAO.h"
#include "ShaderPrintParameters.h"
#include "SceneViewState.h"
#include "../StochasticLighting/StochasticLighting.h"
#include "DeferredShadingRenderer.h"
#include "LogRenderer.h"

extern FLumenGatherCvarState GLumenGatherCvars;

int32 GLumenScreenProbeGather = 1;
FAutoConsoleVariableRef GVarLumenScreenProbeGather(
	TEXT("r.Lumen.ScreenProbeGather"),
	GLumenScreenProbeGather,
	TEXT("Whether to use the Screen Probe Final Gather"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarLumenScreenProbeGatherWaveOps(
	TEXT("r.Lumen.ScreenProbeGather.WaveOps"),
	true,
	TEXT("Whether to use wave ops for Lumen Screen Probe Gather."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

FAutoConsoleVariableRef CVarLumenScreenProbeGatherTraceMeshSDFs(
	TEXT("r.Lumen.ScreenProbeGather.TraceMeshSDFs"),
	GLumenGatherCvars.TraceMeshSDFs,
	TEXT("Whether to trace against Mesh Signed Distance fields for Lumen's Screen Probe Gather."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarLumenScreenProbeGatherNumAdaptiveProbes(
	TEXT("r.Lumen.ScreenProbeGather.NumAdaptiveProbes"),
	8,
	TEXT("Number of adaptive probes to try to place per default placed uniform screen probe."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GLumenScreenProbeGatherAdaptiveProbeAllocationFraction = .5f;
FAutoConsoleVariableRef GVarAdaptiveProbeAllocationFraction(
	TEXT("r.Lumen.ScreenProbeGather.AdaptiveProbeAllocationFraction"),
	GLumenScreenProbeGatherAdaptiveProbeAllocationFraction,
	TEXT("Fraction of uniform probes to allow for adaptive probe placement."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeGatherReferenceMode = 0;
FAutoConsoleVariableRef GVarLumenScreenProbeGatherReferenceMode(
	TEXT("r.Lumen.ScreenProbeGather.ReferenceMode"),
	GLumenScreenProbeGatherReferenceMode,
	TEXT("When enabled, traces 1024 uniform rays per probe with no filtering, Importance Sampling or Radiance Caching."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarMetalIOSSM6AllowAuditedFP16(
	TEXT("r.Metal.IOS.SM6AllowAuditedFP16"),
	0,
	TEXT("Opt-in: allow native fp16 (CFLAG_AllowRealTypes) on METAL_SM6_IOS for audited half-ALU shaders free of Texture<half> DXIL/MSC ops (default 0 pending physical A19 Pro soak validation)."),
	ECVF_ReadOnly);

bool IsMetalIOSSM6AuditedFP16Allowed()
{
	return CVarMetalIOSSM6AllowAuditedFP16.GetValueOnAnyThread() != 0;
}

int32 GLumenScreenProbeTracingOctahedronResolution = 8;
FAutoConsoleVariableRef GVarLumenScreenProbeTracingOctahedronResolution(
	TEXT("r.Lumen.ScreenProbeGather.TracingOctahedronResolution"),
	GLumenScreenProbeTracingOctahedronResolution,
	TEXT("Resolution of the tracing octahedron.  Determines how many traces are done per probe."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GLumenScreenProbeGatherOctahedronResolutionScale = 1.0f;
FAutoConsoleVariableRef GVarLumenScreenProbeGatherOctahedronResolutionScale(
	TEXT("r.Lumen.ScreenProbeGather.GatherOctahedronResolutionScale"),
	GLumenScreenProbeGatherOctahedronResolutionScale,
	TEXT("Resolution that probe filtering and integration will happen at, as a scale of TracingOctahedronResolution"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeDownsampleFactor = 16;
FAutoConsoleVariableRef GVarLumenScreenProbeDownsampleFactor(
	TEXT("r.Lumen.ScreenProbeGather.DownsampleFactor"),
	GLumenScreenProbeDownsampleFactor,
	TEXT("Pixel size of the screen tile that a screen probe will be placed on."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GLumenScreenProbeFullResolutionJitterWidth = 1;
FAutoConsoleVariableRef GVarLumenScreenProbeFullResolutionJitterWidth(
	TEXT("r.Lumen.ScreenProbeGather.FullResolutionJitterWidth"),
	GLumenScreenProbeFullResolutionJitterWidth,
	TEXT("Size of the full resolution jitter applied to Screen Probe upsampling, as a fraction of a screen tile.  A width of 1 results in jittering by DownsampleFactor number of pixels."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeIntegrationTileClassification = 1;
FAutoConsoleVariableRef CVarLumenScreenProbeIntegrationTileClassification(
	TEXT("r.Lumen.ScreenProbeGather.IntegrationTileClassification"),
	GLumenScreenProbeIntegrationTileClassification,
	TEXT("Whether to use tile classification during diffuse integration.  Tile Classification splits compute dispatches by VGPRs for better occupancy, but can introduce errors if implemented incorrectly."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeSupportTwoSidedFoliageBackfaceDiffuse = 1;
FAutoConsoleVariableRef CVarLumenScreenProbeSupportBackfaceDiffuse(
	TEXT("r.Lumen.ScreenProbeGather.TwoSidedFoliageBackfaceDiffuse"),
	GLumenScreenProbeSupportTwoSidedFoliageBackfaceDiffuse,
	TEXT("Whether to gather lighting along the backface for the Two Sided Foliage shading model, which adds some GPU cost.  The final lighting is then DiffuseColor * FrontfaceLighting + SubsurfaceColor * BackfaceLighting.  When disabled, SubsurfaceColor will simply be added to DiffuseColor instead."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeDiffuseIntegralMethod = 0;
FAutoConsoleVariableRef CVarLumenScreenProbeDiffuseIntegralMethod(
	TEXT("r.Lumen.ScreenProbeGather.DiffuseIntegralMethod"),
	GLumenScreenProbeDiffuseIntegralMethod,
	TEXT("Preintegrated for probe (see IrradianceFormat) = 0, Importance Sample BRDF = 1, Numerical Integral Reference = 2"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeMaterialAO = 1;
FAutoConsoleVariableRef CVarLumenScreenProbeMaterialAO(
	TEXT("r.Lumen.ScreenProbeGather.MaterialAO"),
	GLumenScreenProbeMaterialAO,
	TEXT("Whether to apply Material Ambient Occlusion or Material Bent Normal to Lumen GI."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

TAutoConsoleVariable<float> CVarLumenScreenProbeInterpolationDepthWeight(
	TEXT("r.Lumen.ScreenProbeGather.InterpolationDepthWeight"),
	1.0f,
	TEXT("Strength of a distance test when interpolating probes.")
	TEXT("Higher values will make lighting sharper on small elements, but somewhat less stable and will spawn more adaptive probes."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

TAutoConsoleVariable<float> CVarLumenScreenProbeInterpolationDepthWeightFoliage(
	TEXT("r.Lumen.ScreenProbeGather.InterpolationDepthWeight.Foliage"),
	0.25f,
	TEXT("Strength of a distance test when interpolating probes on foliage pixels.")
	TEXT("Higher values will make lighting sharper on small elements, but somewhat less stable and will spawn more adaptive probes.")
	TEXT("Usually can be relaxed on foliage in order to spawn less adaptive probes, as light leaking is less visible on foliage."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

TAutoConsoleVariable<float> CVarLumenScreenProbeInterpolationDepthWeightFallback(
	TEXT("r.Lumen.ScreenProbeGather.InterpolationDepthWeight.Fallback"),
	0.1f,
	TEXT("Strength of a fallback distance test when normal probe interpolation fails. Allows to fill black areas with approximate lighting."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeTemporalFilter = 1;
FAutoConsoleVariableRef CVarLumenScreenProbeTemporalFilter(
	TEXT("r.Lumen.ScreenProbeGather.Temporal"),
	GLumenScreenProbeTemporalFilter,
	TEXT("Whether to use a temporal filter"),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

int32 GLumenScreenProbeClearHistoryEveryFrame = 0;
FAutoConsoleVariableRef CVarLumenScreenProbeClearHistoryEveryFrame(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.ClearHistoryEveryFrame"),
	GLumenScreenProbeClearHistoryEveryFrame,
	TEXT("Whether to clear the history every frame for debugging"),
	ECVF_RenderThreadSafe
	);

TAutoConsoleVariable<float> CVarLumenScreenProbeHistoryDistanceThreshold(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.DistanceThreshold"),
	0.01f,
	TEXT("Relative distance threshold needed to discard last frame's lighting results.  Lower values reduce ghosting from characters when near a wall but increase flickering artifacts."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

TAutoConsoleVariable<float> CVarLumenScreenProbeHistoryDistanceThresholdForFoliage(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.DistanceThresholdForFoliage"),
	0.03f,
	TEXT("r.Lumen.ScreenProbeGather.Temporal.DistanceThreshold which only affects foliage pixels. Often foliage has lots of discontinuities and edges and it's beneficial to be more agressive with keeping history there."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

float GLumenScreenProbeFractionOfLightingMovingForFastUpdateMode = .1f;
FAutoConsoleVariableRef CVarLumenScreenProbeFractionOfLightingMovingForFastUpdateMode(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.FractionOfLightingMovingForFastUpdateMode"),
	GLumenScreenProbeFractionOfLightingMovingForFastUpdateMode,
	TEXT(""),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

float GLumenScreenProbeTemporalMaxFastUpdateModeAmount = .9f;
FAutoConsoleVariableRef CVarLumenScreenProbeTemporalMaxFastUpdateModeAmount(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.MaxFastUpdateModeAmount"),
	GLumenScreenProbeTemporalMaxFastUpdateModeAmount,
	TEXT("Maximum amount of fast-responding temporal filter to use when traces hit a moving object.  Values closer to 1 cause more noise, but also faster reaction to scene changes."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

int32 GLumenScreenProbeTemporalFastUpdateModeUseNeighborhoodClamp = 0;
FAutoConsoleVariableRef CVarLumenScreenProbeTemporalFastUpdateModeUseNeighborhoodClamp(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.FastUpdateModeUseNeighborhoodClamp"),
	GLumenScreenProbeTemporalFastUpdateModeUseNeighborhoodClamp,
	TEXT("Whether to clamp history values to the current frame's screen space neighborhood, in areas around moving objects."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

static TAutoConsoleVariable<int32> CVarLumenScreenProbeTemporalRejectBasedOnNormal(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.RejectBasedOnNormal"),
	0,
	TEXT("Whether to reject history lighting based on their normal.  Increases cost of the temporal filter but can reduce streaking especially around character feet."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

float GLumenScreenProbeRelativeSpeedDifferenceToConsiderLightingMoving = .005f;
FAutoConsoleVariableRef CVarLumenScreenProbeRelativeSpeedDifferenceToConsiderLightingMoving(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.RelativeSpeedDifferenceToConsiderLightingMoving"),
	GLumenScreenProbeRelativeSpeedDifferenceToConsiderLightingMoving,
	TEXT(""),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

float GLumenScreenProbeTemporalMaxFramesAccumulated = 10.0f;
FAutoConsoleVariableRef CVarLumenScreenProbeTemporalMaxFramesAccumulated(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.MaxFramesAccumulated"),
	GLumenScreenProbeTemporalMaxFramesAccumulated,
	TEXT("Lower values cause the temporal filter to propagate lighting changes faster, but also increase flickering from noise."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

TAutoConsoleVariable<int32> CVarLumenScreenProbeTemporalMaxRayDirections(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.MaxRayDirections"),
	8,
	TEXT("Number of possible random directions per pixel. Should be tweaked based on MaxFramesAccumulated."),
	ECVF_Scalability | ECVF_RenderThreadSafe);

float GLumenScreenProbeTemporalHistoryNormalThreshold = 45.0f;
FAutoConsoleVariableRef CVarLumenScreenProbeTemporalHistoryNormalThreshold(
	TEXT("r.Lumen.ScreenProbeGather.Temporal.NormalThreshold"),
	GLumenScreenProbeTemporalHistoryNormalThreshold,
	TEXT("Maximum angle that the history texel's normal can be from the current pixel to accept it's history lighting, in degrees."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

float GLumenScreenProbeScreenTracesThicknessScaleWhenNoFallback = 2;
FAutoConsoleVariableRef CVarLumenScreenProbeScreenTracesThicknessScaleWhenNoFallback(
	TEXT("r.Lumen.ScreenProbeGather.ScreenTraces.ThicknessScaleWhenNoFallback"),
	GLumenScreenProbeScreenTracesThicknessScaleWhenNoFallback,
	TEXT("Larger scales effectively treat depth buffer surfaces as thicker for screen traces when there is no Distance Field present to resume the occluded ray."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

int32 GLumenScreenProbeSpatialFilter = 1;
FAutoConsoleVariableRef GVarLumenScreenProbeFilter(
	TEXT("r.Lumen.ScreenProbeGather.SpatialFilterProbes"),
	GLumenScreenProbeSpatialFilter,
	TEXT("Whether to spatially filter probe traces to reduce noise."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeTemporalFilterProbes = 0;
FAutoConsoleVariableRef GVarLumenScreenProbeTemporalFilter(
	TEXT("r.Lumen.ScreenProbeGather.TemporalFilterProbes"),
	GLumenScreenProbeTemporalFilterProbes,
	TEXT("Whether to temporally filter probe traces to reduce noise."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeExtraAmbientOcclusion = 0;
FAutoConsoleVariableRef GVarLumenScreenProbeExtraAmbientOcclusion(
	TEXT("r.Lumen.ScreenProbeGather.ExtraAmbientOcclusion"),
	GLumenScreenProbeExtraAmbientOcclusion,
	TEXT("Indirect Occlusion is already included in Lumen's Global Illumination, but Ambient Occlusion can also be calculated cheaply if desired for non-physically based art direction.\n")
	TEXT("0: Extra AO off\n")
	TEXT("1: Extra AO on"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GLumenScreenProbeExtraAmbientOcclusionMaxDistanceWorldSpace = 500.0f;
FAutoConsoleVariableRef GVarLumenScreenProbeExtraAmbientOcclusionMaxDistanceWorldSpace(
	TEXT("r.Lumen.ScreenProbeGather.ExtraAmbientOcclusion.MaxDistanceWorldSpace"),
	GLumenScreenProbeExtraAmbientOcclusionMaxDistanceWorldSpace,
	TEXT("Maximum distance from the receiver surface that another surface in the world should cause ambient occlusion."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GLumenScreenProbeExtraAmbientOcclusionExponent = .5f;
FAutoConsoleVariableRef GVarLumenScreenProbeExtraAmbientOcclusionExponent(
	TEXT("r.Lumen.ScreenProbeGather.ExtraAmbientOcclusion.Exponent"),
	GLumenScreenProbeExtraAmbientOcclusionExponent,
	TEXT("Exponent applied to the distance fraction of an occluder to calculate its occlusion. Values smaller than one reduce the occlusion of nearby objects, while values larger than one increase the occlusion of nearby objects."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenShortRangeAmbientOcclusion = 1;
FAutoConsoleVariableRef GVarLumenScreenSpaceShortRangeAO(
	TEXT("r.Lumen.ScreenProbeGather.ShortRangeAO"),
	GLumenShortRangeAmbientOcclusion,
	TEXT("Whether to compute a short range, full resolution AO to add high frequency occlusion (contact shadows) which Screen Probes lack due to downsampling."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeFixedJitterIndex = -1;
FAutoConsoleVariableRef CVarLumenScreenProbeUseJitter(
	TEXT("r.Lumen.ScreenProbeGather.FixedJitterIndex"),
	GLumenScreenProbeFixedJitterIndex,
	TEXT("If zero or greater, overrides the temporal jitter index with a fixed index.  Useful for debugging and inspecting sampling patterns."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarLumenScreenProbeFixedStateFrameIndex(
	TEXT("r.Lumen.ScreenProbeGather.FixedStateFrameIndex"),
	-1,
	TEXT("Whether to override View.StateFrameIndex for debugging."),
	ECVF_RenderThreadSafe
);

int32 GLumenRadianceCache = 1;
FAutoConsoleVariableRef CVarRadianceCache(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache"),
	GLumenRadianceCache,
	TEXT("Whether to enable the Persistent world space Radiance Cache"),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

int32 GLumenScreenProbeIrradianceFormat = 1;
FAutoConsoleVariableRef CVarLumenScreenProbeIrradianceFormat(
	TEXT("r.Lumen.ScreenProbeGather.IrradianceFormat"),
	GLumenScreenProbeIrradianceFormat,
	TEXT("Preintegrated irradiance format\n")
	TEXT("0 - Full 3rd order SH. Higher quality but slower\n")
	TEXT("1 - Octahedral probe. Faster, but reverts to SH3 when ShortRangeAO.ApplyDuringIntegration is enabled together with BentNormal"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeStochasticInterpolation = 1;
FAutoConsoleVariableRef CVarLumenScreenProbeStochasticInterpolation(
	TEXT("r.Lumen.ScreenProbeGather.StochasticInterpolation"),
	GLumenScreenProbeStochasticInterpolation,
	TEXT("Where to interpolate screen probes stochastically (1 sample) or bilinearly (4 samples)"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarLumenScreenProbeIntegrateDownsampleFactor(
	TEXT("r.Lumen.ScreenProbeGather.IntegrateDownsampleFactor"),
	1,
	TEXT("Downsampling factor for Screen Probe Integration. 2 makes this pass faster, but can blur some of the fine indirect lighting details on normal maps."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> GVarLumenScreenProbeMaxRoughnessToEvaluateRoughSpecular(
	TEXT("r.Lumen.ScreenProbeGather.MaxRoughnessToEvaluateRoughSpecular"),
	0.8f,
	TEXT("Maximum roughness value to evaluate rough specular in Screen Probe Gather. Lower values reduce GPU cost of integration, but also lose rough specular."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> GVarLumenScreenProbeMaxRoughnessToEvaluateRoughSpecularForFoliage(
	TEXT("r.Lumen.ScreenProbeGather.MaxRoughnessToEvaluateRoughSpecularForFoliage"),
	0.8f,
	TEXT("Maximum roughness value to evaluate rough specular in Screen Probe Gather for foliage pixels, where foliage pixel is a pixel with two sided or subsurface shading model. Lower values reduce GPU cost of integration, but also lose rough specular."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GLumenScreenProbeTileDebugMode = 0;
FAutoConsoleVariableRef GVarLumenScreenProbeTileDebugMode(
	TEXT("r.Lumen.ScreenProbeGather.TileDebugMode"),
	GLumenScreenProbeTileDebugMode,
	TEXT("Display Lumen screen probe tile classification."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> GVarLumenScreenProbeGatherDebug(
	TEXT("r.Lumen.ScreenProbeGather.Debug"),
	0,
	TEXT("Whether to enable debug mode, which prints various extra debug information from shaders."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> GVarLumenScreenProbeGatherDebugProbePlacement(
	TEXT("r.Lumen.ScreenProbeGather.Debug.ProbePlacement"),
	0,
	TEXT("Whether visualize screen probe placement."),
	ECVF_RenderThreadSafe);

namespace LumenScreenProbeGather 
{
	// Keep in sync with LumenScreenProbeGather.usf
	const FIntPoint AdaptiveSamplesPerPassXY(2, 2);

	uint32 GetStateFrameIndex(const FSceneViewState* ViewState)
	{
		uint32 StateFrameIndex = ViewState ? ViewState->GetFrameIndex() : 0;

		if (CVarLumenScreenProbeFixedStateFrameIndex.GetValueOnRenderThread() >= 0)
		{
			StateFrameIndex = CVarLumenScreenProbeFixedStateFrameIndex.GetValueOnRenderThread();
		}

		if (StochasticLighting::IsStateFrameIndexOverridden())
		{
			StateFrameIndex = StochasticLighting::GetStateFrameIndex(ViewState);
		}

		return StateFrameIndex;
	}

	bool UseShortRangeAmbientOcclusion(const FEngineShowFlags& ShowFlags, float LumenAmbientOcclusionIntensity, EShaderPlatform ShaderPlatform)
	{
		if (IsShaderFeatureDisabledForTarget(ShaderPlatform, UE::ShaderFeatureMask::LumenShortRangeAO))
		{
			return false;
		}
		return GLumenShortRangeAmbientOcclusion != 0 && ShowFlags.LumenShortRangeAmbientOcclusion && GLumenScreenProbeGatherReferenceMode == 0 && LumenAmbientOcclusionIntensity > 0.0f;
	}

	bool UseShortRangeAmbientOcclusion(const FEngineShowFlags& ShowFlags, float LumenAmbientOcclusionIntensity)
	{
		return UseShortRangeAmbientOcclusion(ShowFlags, LumenAmbientOcclusionIntensity, GMaxRHIShaderPlatform);
	}

	uint32 GetRequestedIntegrateDownsampleFactor(EShaderPlatform ShaderPlatform)
	{
		if (IsShaderFeatureDisabledForTarget(ShaderPlatform, UE::ShaderFeatureMask::LumenLeanPermutations))
		{
			return 1;
		}
		return FMath::Clamp(CVarLumenScreenProbeIntegrateDownsampleFactor.GetValueOnAnyThread(), 1, 2);
	}

	uint32 GetRequestedIntegrateDownsampleFactor()
	{
		return GetRequestedIntegrateDownsampleFactor(GMaxRHIShaderPlatform);
	}

	uint32 GetIntegrateDownsampleFactor(const FViewInfo& View)
	{
		const EShaderPlatform ViewShaderPlatform = View.GetShaderPlatform();
		uint32 IntegrateDownsampleFactor = GetRequestedIntegrateDownsampleFactor(ViewShaderPlatform);

		if (GLumenScreenProbeIntegrationTileClassification == 0
			// For now, we don't support ScreenProbeGather integrate downsample factor !=1.
			// Substrate overflow tiles are randomly scatter (i.e.,  not grouped in 2x2 8px-Tile), which causes a lot of complication. 
			// * Classification: this can be handled by loading 4 8x8-subtile to mark correctly the type of integration. 
			// * BuildTileList: the BuildTileList output a single 8x8 tile, which makes difficult to use the 4 8x8-subtile approch. The 8x8 tile is mapped onto a 16x16 pixel region during the Integrate step.
			// * Integrate: 8x8 pixels out of the 16x16 area are selected with a jitter for the actual shading.
			|| (Substrate::IsSubstrateEnabled() && !Substrate::IsSubstrateBlendableGBufferEnabled(ViewShaderPlatform)))
		{
			return 1;
		}

		// For now downsampling is only supported on a specific rendering path
		if (UseShortRangeAmbientOcclusion(View.Family->EngineShowFlags, View.FinalPostProcessSettings.LumenAmbientOcclusionIntensity, ViewShaderPlatform)
			&& LumenShortRangeAO::ShouldApplyDuringIntegration(ViewShaderPlatform)
			&& LumenShortRangeAO::GetRequestedDownsampleFactor(ViewShaderPlatform) != IntegrateDownsampleFactor)
		{
			return 1;
		}

		return IntegrateDownsampleFactor;
	}

	bool IsUsingDownsampledDepthAndNormal(const FViewInfo& View)
	{
		return GetIntegrateDownsampleFactor(View) != 1 || LumenShortRangeAO::GetDownsampleFactor(View.GetShaderPlatform()) != 1;
	}

	int32 GetTracingOctahedronResolution(const FViewInfo& View)
	{
		const float SqrtQuality = FMath::Sqrt(FMath::Max(View.FinalPostProcessSettings.LumenFinalGatherQuality, 0.0f));
		const int32 TracingOctahedronResolution = FMath::Clamp(FMath::RoundUpToPowerOfTwo(SqrtQuality * GLumenScreenProbeTracingOctahedronResolution), 4, 16);
		ensureMsgf(IsProbeTracingResolutionSupportedForImportanceSampling(TracingOctahedronResolution), TEXT("Tracing resolution %u requested that is not supported by importance sampling"), TracingOctahedronResolution);
		const bool bLeanLumen = IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::LumenLeanPermutations);
		return (!bLeanLumen && GLumenScreenProbeGatherReferenceMode) ? 32 : TracingOctahedronResolution;
	}

	int32 GetGatherOctahedronResolution(int32 TracingOctahedronResolution)
	{
		if (GLumenScreenProbeGatherReferenceMode)
		{
			return 8;
		}

		if (GLumenScreenProbeGatherOctahedronResolutionScale >= 1.0f)
		{
			const int32 Multiplier = FMath::RoundToInt(GLumenScreenProbeGatherOctahedronResolutionScale);
			return TracingOctahedronResolution * Multiplier;
		}
		else
		{
			const int32 Divisor = FMath::RoundToInt(1.0f / FMath::Max(GLumenScreenProbeGatherOctahedronResolutionScale, .1f));
			return TracingOctahedronResolution / Divisor;
		}
	}
	
	int32 GetScreenDownsampleFactor(const FViewInfo& View, const FSceneTextures& SceneTextures)
	{
		if (GLumenScreenProbeGatherReferenceMode)
		{
			return 16;
		}

		const int32 UnclampedDownsampleFactor = GLumenScreenProbeDownsampleFactor / (View.FinalPostProcessSettings.LumenFinalGatherQuality >= 6.0f ? 2 : 1);

		FIntPoint MaxScreenProbeAtlasSize = SceneTextures.Config.Extent;
		MaxScreenProbeAtlasSize.Y += FMath::TruncToInt(MaxScreenProbeAtlasSize.Y * GLumenScreenProbeGatherAdaptiveProbeAllocationFraction);

		// Includes probe border for filtering
		FIntPoint MaxScreenProbeResolution = LumenScreenProbeGather::GetTracingOctahedronResolution(View) + 2 * (1 << (GLumenScreenProbeGatherNumMips - 1));

		// Clamp screen probe downsample factor so the trace atlas doesn't overflow the maximum texture resolution, which can happen with high screen percentage + high res screenshot
		const FIntPoint MinDownsampleFactorVector = FIntPoint::DivideAndRoundUp(MaxScreenProbeAtlasSize * MaxScreenProbeResolution, FIntPoint(GetMax2DTextureDimension(), GetMax2DTextureDimension()));
		const int32 MinDownsampleFactor = FMath::Max(4, (int32)FMath::RoundUpToPowerOfTwo(FMath::Max(MinDownsampleFactorVector.X, MinDownsampleFactorVector.Y)));

		if (MinDownsampleFactor > 4 && UnclampedDownsampleFactor < MinDownsampleFactor)
		{
			static bool bLogged = false;

			if (!bLogged)
			{
				UE_LOGF(LogRenderer, Warning, "Increased Lumen ScreenProbeGather DownsampleFactor to %u (%u requested) to avoid overflowing max 2d texture size, quality loss.", MinDownsampleFactor, UnclampedDownsampleFactor);
				bLogged = true;
			}
		}

		return FMath::Clamp(UnclampedDownsampleFactor, MinDownsampleFactor, 64);
	}

	bool UseProbeSpatialFilter()
	{
		return GLumenScreenProbeGatherReferenceMode ? false : GLumenScreenProbeSpatialFilter != 0;
	}

	bool UseProbeTemporalFilter()
	{
		return GLumenScreenProbeGatherReferenceMode ? false : GLumenScreenProbeTemporalFilterProbes != 0;
	}

	int32 GetDiffuseIntegralMethod()
	{
		return GLumenScreenProbeGatherReferenceMode ? 2 : GLumenScreenProbeDiffuseIntegralMethod;
	}

	EScreenProbeIrradianceFormat GetScreenProbeIrradianceFormat(const FEngineShowFlags& ShowFlags, float LumenAmbientOcclusionIntensity, EShaderPlatform ShaderPlatform)
	{
		if (IsShaderFeatureDisabledForTarget(ShaderPlatform, UE::ShaderFeatureMask::LumenLeanPermutations))
		{
			return EScreenProbeIrradianceFormat::Octahedral;
		}
		const bool bApplyShortRangeAOBentNormal = UseShortRangeAmbientOcclusion(ShowFlags, LumenAmbientOcclusionIntensity, ShaderPlatform) && LumenShortRangeAO::ShouldApplyDuringIntegration(ShaderPlatform) && LumenShortRangeAO::UseBentNormal(ShaderPlatform);
		if (bApplyShortRangeAOBentNormal)
		{
			// At the moment only SH3 support bent normal path
			return EScreenProbeIrradianceFormat::SH3;
		}

		return (EScreenProbeIrradianceFormat)FMath::Clamp(GLumenScreenProbeIrradianceFormat, 0, 1);
	}

	EScreenProbeIrradianceFormat GetScreenProbeIrradianceFormat(const FEngineShowFlags& ShowFlags, float LumenAmbientOcclusionIntensity)
	{
		return GetScreenProbeIrradianceFormat(ShowFlags, LumenAmbientOcclusionIntensity, GMaxRHIShaderPlatform);
	}

	bool UseScreenProbeExtraAO(EShaderPlatform ShaderPlatform)
	{
		if (IsShaderFeatureDisabledForTarget(ShaderPlatform, UE::ShaderFeatureMask::LumenLeanPermutations))
		{
			return false;
		}
		return GLumenScreenProbeExtraAmbientOcclusion != 0;
	}

	bool UseScreenProbeExtraAO()
	{
		return UseScreenProbeExtraAO(GMaxRHIShaderPlatform);
	}

	float GetScreenProbeFullResolutionJitterWidth(const FViewInfo& View)
	{
		return GLumenScreenProbeFullResolutionJitterWidth * (View.FinalPostProcessSettings.LumenFinalGatherQuality >= 4.0f ? .5f : 1.0f);
	}

	bool UseWaveOps(EShaderPlatform ShaderPlatform)
	{
		return Lumen::UseWaveOps(ShaderPlatform) && CVarLumenScreenProbeGatherWaveOps.GetValueOnRenderThread() != 0;
	}

	FIntPoint GetNumSamplesPerUniformProbe2D(uint32 NumSamplesPerUniformProbe)
	{
		if (NumSamplesPerUniformProbe >= 16)
		{
			return FIntPoint(4, 4);
		}
		else if (NumSamplesPerUniformProbe >= 8)
		{
			return FIntPoint(4, 2);
		}
		else
		{
			return FIntPoint(2, 2);
		}
	}

	float GetMaxFramesAccumulated(const FViewInfo& View)
	{
		const float MaxFramesAccumulatedScale = 1.0f / FMath::Sqrt(FMath::Clamp(View.FinalPostProcessSettings.LumenFinalGatherLightingUpdateSpeed, .5f, 8.0f));
		const float EditingScale = View.Family->bCurrentlyBeingEdited ? .5f : 1.0f;
		return FMath::RoundToInt(GLumenScreenProbeTemporalMaxFramesAccumulated * MaxFramesAccumulatedScale * EditingScale);
	}
}

void LumenScreenProbeGather::SetupTileClassifyParameters(const FViewInfo& View, LumenScreenProbeGather::FTileClassifyParameters& OutParameters)
{
	OutParameters.DefaultDiffuseIntegrationMethod = (uint32)GetDiffuseIntegralMethod();
	OutParameters.MaxRoughnessToEvaluateRoughSpecular = GVarLumenScreenProbeMaxRoughnessToEvaluateRoughSpecular.GetValueOnRenderThread();
	OutParameters.MaxRoughnessToEvaluateRoughSpecularForFoliage = GVarLumenScreenProbeMaxRoughnessToEvaluateRoughSpecularForFoliage.GetValueOnRenderThread();
	OutParameters.LumenHistoryDistanceThreshold = CVarLumenScreenProbeHistoryDistanceThreshold.GetValueOnRenderThread();
	OutParameters.LumenHistoryDistanceThresholdForFoliage = CVarLumenScreenProbeHistoryDistanceThresholdForFoliage.GetValueOnRenderThread();
	OutParameters.LumenHistoryNormalCosThreshold = FMath::Cos(GLumenScreenProbeTemporalHistoryNormalThreshold * (float)PI / 180.0f);
}

bool LumenScreenProbeGather::UseRejectBasedOnNormal()
{
	return GLumenScreenProbeGather != 0
		&& CVarLumenScreenProbeTemporalRejectBasedOnNormal.GetValueOnRenderThread() != 0;
}

static TAutoConsoleVariable<int32> CVarScreenProbeGatherRadianceCacheSkyVisibility(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.SkyVisibility"),
	0,
	TEXT("Whether to separate sky from radiance cache using separate sky visibility channel, or bake sky into the probe itself.\n")
	TEXT("Separate visibility can be later used to reconstruct high-quality sky reflections when using `r.Lumen.Reflections.RadianceCache 1`"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GRadianceCacheNumClipmaps = 4;
FAutoConsoleVariableRef CVarRadianceCacheNumClipmaps(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.NumClipmaps"),
	GRadianceCacheNumClipmaps,
	TEXT("Number of radiance cache clipmaps."),
	ECVF_RenderThreadSafe
);

float GLumenRadianceCacheClipmapWorldExtent = 2500.0f;
FAutoConsoleVariableRef CVarLumenRadianceCacheClipmapWorldExtent(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ClipmapWorldExtent"),
	GLumenRadianceCacheClipmapWorldExtent,
	TEXT("World space extent of the first clipmap"),
	ECVF_RenderThreadSafe
);

float GLumenRadianceCacheClipmapDistributionBase = 2.0f;
FAutoConsoleVariableRef CVarLumenRadianceCacheClipmapDistributionBase(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ClipmapDistributionBase"),
	GLumenRadianceCacheClipmapDistributionBase,
	TEXT("Base of the Pow() that controls the size of each successive clipmap relative to the first."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarRadianceCacheNumProbesToTraceBudget(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.NumProbesToTraceBudget"),
	100,
	TEXT("Number of radiance cache probes that can be updated per frame."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GRadianceCacheGridResolution = 48;
FAutoConsoleVariableRef CVarRadianceCacheResolution(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.GridResolution"),
	GRadianceCacheGridResolution,
	TEXT("Resolution of the probe placement grid within each clipmap"),
	ECVF_RenderThreadSafe
);

int32 GRadianceCacheProbeResolution = 32;
FAutoConsoleVariableRef CVarRadianceCacheProbeResolution(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ProbeResolution"),
	GRadianceCacheProbeResolution,
	TEXT("Resolution of the probe's 2d radiance layout.  The number of rays traced for the probe will be ProbeResolution ^ 2"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarRadianceCacheNumMipmaps(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.NumMipmaps"),
	1,
	TEXT("Number of radiance cache mipmaps."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarRadianceCacheProbeAtlasResolutionInProbes(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ProbeAtlasResolutionInProbes"),
	128,
	TEXT("Number of probes along one dimension of the probe atlas cache texture. This controls the memory usage of the cache. Overflow currently results in incorrect rendering. Aligned to the next power of two."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GRadianceCacheReprojectionRadiusScale = 1.5f;
FAutoConsoleVariableRef CVarRadianceCacheProbeReprojectionRadiusScale(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ReprojectionRadiusScale"),
	GRadianceCacheReprojectionRadiusScale,
	TEXT(""),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarRadianceCacheNumFramesToKeepCachedProbes(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.NumFramesToKeepCachedProbes"),
	8,
	TEXT("Number of frames to keep unused probes in cache. Higher values enable more reuse between frames, but too high values will cause filtering from stale probes."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

int32 GRadianceCacheStats = 0;
FAutoConsoleVariableRef CVarRadianceCacheStats(
	TEXT("r.Lumen.ScreenProbeGather.RadianceCache.Stats"),
	GRadianceCacheStats,
	TEXT("GPU print out Radiance Cache update stats."),
	ECVF_RenderThreadSafe
);

bool LumenScreenProbeGather::UseRadianceCache(EShaderPlatform ShaderPlatform)
{
	if (IsShaderFeatureDisabledForTarget(ShaderPlatform, UE::ShaderFeatureMask::LumenLeanPermutations))
	{
		return true;
	}
	return GLumenScreenProbeGatherReferenceMode ? false : GLumenRadianceCache != 0;
}

bool LumenScreenProbeGather::UseRadianceCache()
{
	return UseRadianceCache(GMaxRHIShaderPlatform);
}

bool LumenScreenProbeGather::UseRadianceCacheSkyVisibility()
{
	return UseRadianceCache() && CVarScreenProbeGatherRadianceCacheSkyVisibility.GetValueOnAnyThread() != 0;
}

namespace LumenScreenProbeGatherRadianceCache
{
	int32 GetNumClipmaps()
	{
		return FMath::Clamp(GRadianceCacheNumClipmaps, 1, LumenRadianceCache::MaxClipmaps);
	}

	int32 GetClipmapGridResolution()
	{
		const int32 GridResolution = GRadianceCacheGridResolution / (GLumenFastCameraMode ? 2 : 1);
		return FMath::Clamp(GridResolution, 1, 256);
	}

	int32 GetProbeResolution()
	{
		return GRadianceCacheProbeResolution / (GLumenFastCameraMode ? 2 : 1);
	}

	int32 GetNumMipmaps()
	{
		return FMath::Clamp(CVarRadianceCacheNumMipmaps.GetValueOnRenderThread(), 1, LumenRadianceCache::MaxMipmaps);
	}

	int32 GetFinalProbeResolution()
	{
		return GetProbeResolution() + 2 * (1 << (GetNumMipmaps() - 1));
	}

	FIntVector GetProbeIndirectionTextureSize()
	{
		return FIntVector(GetClipmapGridResolution() * GRadianceCacheNumClipmaps, GetClipmapGridResolution(), GetClipmapGridResolution());
	}

	LumenRadianceCache::FRadianceCacheInputs SetupRadianceCacheInputs(const FViewInfo& View)
	{
		LumenRadianceCache::FRadianceCacheInputs Parameters = LumenRadianceCache::GetDefaultRadianceCacheInputs();
		Parameters.ReprojectionRadiusScale = GRadianceCacheReprojectionRadiusScale;
		Parameters.ClipmapWorldExtent = GLumenRadianceCacheClipmapWorldExtent;
		Parameters.ClipmapDistributionBase = GLumenRadianceCacheClipmapDistributionBase;
		Parameters.RadianceProbeClipmapResolution = GetClipmapGridResolution();
		Parameters.ProbeAtlasResolutionInProbes = LumenRadianceCache::GetProbeAtlasResolutionInProbes(CVarRadianceCacheProbeAtlasResolutionInProbes.GetValueOnRenderThread());
		Parameters.InvProbeAtlasResolutionInProbes = FVector2f(1.0f / Parameters.ProbeAtlasResolutionInProbes.X, 1.0f / Parameters.ProbeAtlasResolutionInProbes.Y);
		Parameters.NumRadianceProbeClipmaps = GetNumClipmaps();
		Parameters.RadianceProbeResolution = FMath::Max(GetProbeResolution(), LumenRadianceCache::MinRadianceProbeResolution);
		Parameters.FinalProbeResolution = GetFinalProbeResolution();
		Parameters.FinalRadianceAtlasMaxMip = GetNumMipmaps() - 1;
		const float LightingUpdateSpeed = FMath::Clamp(View.FinalPostProcessSettings.LumenFinalGatherLightingUpdateSpeed, .5f, 4.0f);
		const float EditingBudgetScale = View.Family->bCurrentlyBeingEdited ? 10.0f : 1.0f;
		Parameters.NumProbesToTraceBudget = FMath::RoundToInt(CVarRadianceCacheNumProbesToTraceBudget.GetValueOnRenderThread() * LightingUpdateSpeed * EditingBudgetScale);
		Parameters.RadianceCacheStats = GRadianceCacheStats;
		Parameters.UseSkyVisibility = LumenScreenProbeGather::UseRadianceCacheSkyVisibility() ? 1 : 0;
		// We need to keep radiance cache probes for many frames since they are only placed on screen probes which are jittered, to avoid invalidating the cache constantly
		Parameters.NumFramesToKeepCachedProbes = CVarRadianceCacheNumFramesToKeepCachedProbes.GetValueOnRenderThread();
		return Parameters;
	}
};

// Used for all Lumen Screen Probe Gather shaders
BEGIN_SHADER_PARAMETER_STRUCT(FScreenProbeGatherCommonParameters, )
	SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
	SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrintUniformBuffer)
END_SHADER_PARAMETER_STRUCT()

class FScreenProbeDownsampleDepthUniformCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeDownsampleDepthUniformCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeDownsampleDepthUniformCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<uint>, RWScreenProbeSceneDepth)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RWScreenProbeWorldNormal)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RWScreenProbeWorldSpeed)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWScreenProbeTranslatedWorldPosition)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static int32 GetGroupSize() 
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
		OutEnvironment.CompilerFlags.Add(CFLAG_Wave32);
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeDownsampleDepthUniformCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeDownsampleDepthUniformCS", SF_Compute);

class FScreenProbeAdaptivePlacementMarkCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeAdaptivePlacementMarkCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeAdaptivePlacementMarkCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<uint>, RWAdaptiveProbePlacementMask)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeGatherCommonParameters, ScreenProbeGatherCommonParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
	END_SHADER_PARAMETER_STRUCT()

	class FNumSamplesPerUniformProbe : SHADER_PERMUTATION_SPARSE_INT("NUM_SAMPLES_PER_UNIFORM_PROBE", 4, 8, 16);
	using FPermutationDomain = TShaderPermutationDomain<FNumSamplesPerUniformProbe>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static int32 GetGroupSize()
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 NumSamplesPerUniformProbe = PermutationVector.Get<FNumSamplesPerUniformProbe>();
		const FIntPoint NumSamplesPerUniformProbe2D = LumenScreenProbeGather::GetNumSamplesPerUniformProbe2D(NumSamplesPerUniformProbe);
		OutEnvironment.SetDefine(TEXT("NUM_SAMPLES_PER_UNIFORM_PROBE_X"), NumSamplesPerUniformProbe2D.X);
		OutEnvironment.SetDefine(TEXT("NUM_SAMPLES_PER_UNIFORM_PROBE_Y"), NumSamplesPerUniformProbe2D.Y);

		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeAdaptivePlacementMarkCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeAdaptivePlacementMarkCS", SF_Compute);

class FScreenProbeAdaptivePlacementSpawnCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeAdaptivePlacementSpawnCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeAdaptivePlacementSpawnCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RWScreenProbeSceneDepth)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RWScreenProbeWorldNormal)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RWScreenProbeWorldSpeed)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWScreenProbeTranslatedWorldPosition)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWNumAdaptiveScreenProbes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWAdaptiveScreenProbeData)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<uint>, RWScreenTileAdaptiveProbeHeader)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<uint>, RWScreenTileAdaptiveProbeIndices)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<uint>, AdaptiveProbePlacementMask)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureParameters, SceneTextures)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeGatherCommonParameters, ScreenProbeGatherCommonParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
	END_SHADER_PARAMETER_STRUCT()

	class FNumSamplesPerUniformProbe : SHADER_PERMUTATION_SPARSE_INT("NUM_SAMPLES_PER_UNIFORM_PROBE", 4, 8, 16);
	using FPermutationDomain = TShaderPermutationDomain<FNumSamplesPerUniformProbe>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static int32 GetGroupSize()
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 NumSamplesPerUniformProbe = PermutationVector.Get<FNumSamplesPerUniformProbe>();
		const FIntPoint NumSamplesPerUniformProbe2D = LumenScreenProbeGather::GetNumSamplesPerUniformProbe2D(NumSamplesPerUniformProbe);
		OutEnvironment.SetDefine(TEXT("NUM_SAMPLES_PER_UNIFORM_PROBE_X"), NumSamplesPerUniformProbe2D.X);
		OutEnvironment.SetDefine(TEXT("NUM_SAMPLES_PER_UNIFORM_PROBE_Y"), NumSamplesPerUniformProbe2D.Y);

		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeAdaptivePlacementSpawnCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeAdaptivePlacementSpawnCS", SF_Compute);

class FSetupAdaptiveProbeIndirectArgsCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FSetupAdaptiveProbeIndirectArgsCS)
	SHADER_USE_PARAMETER_STRUCT(FSetupAdaptiveProbeIndirectArgsCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWScreenProbeIndirectArgs)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FSetupAdaptiveProbeIndirectArgsCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "SetupAdaptiveProbeIndirectArgsCS", SF_Compute);


class FMarkRadianceProbesUsedByScreenProbesCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FMarkRadianceProbesUsedByScreenProbesCS)
	SHADER_USE_PARAMETER_STRUCT(FMarkRadianceProbesUsedByScreenProbesCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(LumenRadianceCache::FRadianceCacheMarkParameters, RadianceCacheMarkParameters)
	END_SHADER_PARAMETER_STRUCT()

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

IMPLEMENT_GLOBAL_SHADER(FMarkRadianceProbesUsedByScreenProbesCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "MarkRadianceProbesUsedByScreenProbesCS", SF_Compute);

class FMarkRadianceProbesUsedByHairStrandsCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FMarkRadianceProbesUsedByHairStrandsCS)
	SHADER_USE_PARAMETER_STRUCT(FMarkRadianceProbesUsedByHairStrandsCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntPoint, HairStrandsResolution)
		SHADER_PARAMETER(FVector2f, HairStrandsInvResolution)
		SHADER_PARAMETER(uint32, HairStrandsMip)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FHairStrandsViewUniformParameters, HairStrands)
		SHADER_PARAMETER_STRUCT_INCLUDE(LumenRadianceCache::FRadianceCacheMarkParameters, RadianceCacheMarkParameters)
		RDG_BUFFER_ACCESS(IndirectBufferArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

public:

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static int32 GetGroupSize()
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FMarkRadianceProbesUsedByHairStrandsCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "MarkRadianceProbesUsedByHairStrandsCS", SF_Compute);

class FInitScreenProbeTileIndirectArgsCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FInitScreenProbeTileIndirectArgsCS)
	SHADER_USE_PARAMETER_STRUCT(FInitScreenProbeTileIndirectArgsCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWIntegrateIndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWClearUnusedIntegrateTileIndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FInitScreenProbeTileIndirectArgsCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "InitScreenProbeTileIndirectArgsCS", SF_Compute);


// Must match usf INTEGRATE_TILE_SIZE
const int32 GScreenProbeIntegrateTileSize = 8;

class FScreenProbeTileClassificationBuildListsCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeTileClassificationBuildListsCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeTileClassificationBuildListsCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWIntegrateIndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWIntegrateTileData)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWClearUnusedIntegrateTileIndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWClearUnusedIntegrateTileData)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray<uint>, LumenTileBitmask)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER(FIntPoint, ViewportTileMin)
		SHADER_PARAMETER(FIntPoint, ViewportTileDimensions)
		SHADER_PARAMETER(FIntPoint, ViewportTileDimensionsWithOverflow)
		SHADER_PARAMETER(FIntPoint, ViewportIntegrateTileMin)
		SHADER_PARAMETER(FIntPoint, ViewportIntegrateTileDimensions)
		SHADER_PARAMETER(uint32, MaxClosurePerPixel)
		RDG_BUFFER_ACCESS(TileIndirectBuffer, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	class FIntegrateDownsampleFactor : SHADER_PERMUTATION_RANGE_INT("INTEGRATE_DOWNSAMPLE_FACTOR", 1, 2);
	class FWaveOps : SHADER_PERMUTATION_BOOL("WAVE_OPS");
	class FOverflowTile : SHADER_PERMUTATION_BOOL("PERMUTATION_OVERFLOW_TILE");
	using FPermutationDomain = TShaderPermutationDomain<FIntegrateDownsampleFactor, FWaveOps, FOverflowTile>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);

		if (PermutationVector.Get<FWaveOps>() && !RHISupportsWaveOperations(Parameters.Platform))
		{
			return false;
		}

		if (PermutationVector.Get<FOverflowTile>() && !Lumen::SupportsMultipleClosureEvaluation(Parameters.Platform))
		{
			return false;
		}

		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());

		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (PermutationVector.Get<FWaveOps>())
		{
			OutEnvironment.CompilerFlags.Add(CFLAG_WaveOperations);
		}
	}

	static int32 GetGroupSize()
	{
		return 64;
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeTileClassificationBuildListsCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeTileClassificationBuildListsCS", SF_Compute);

class FScreenProbeIntegrateClearUnusedTileDataCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeIntegrateClearUnusedTileDataCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeIntegrateClearUnusedTileDataCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<UNORM float>, RWLightIsMoving)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWBackfaceDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWRoughSpecularIndirect)
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenUpsampleParameters, UpsampleParameters)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, ClearUnusedIntegrateTileData)
		RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	class FIntegrateDownsampleFactor : SHADER_PERMUTATION_RANGE_INT("INTEGRATE_DOWNSAMPLE_FACTOR", 1, 2);
	class FSupportBackfaceDiffuse : SHADER_PERMUTATION_BOOL("SUPPORT_BACKFACE_DIFFUSE");
	using FPermutationDomain = TShaderPermutationDomain<FIntegrateDownsampleFactor, FSupportBackfaceDiffuse>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeIntegrateClearUnusedTileDataCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeIntegrateClearUnusedTileDataCS", SF_Compute);

class FScreenProbeIntegrateCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeIntegrateCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeIntegrateCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<UNORM float>, RWLightIsMoving)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWBackfaceDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWRoughSpecularIndirect)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, IntegrateTileData)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeGatherParameters, GatherParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenUpsampleParameters, UpsampleParameters)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenScreenSpaceBentNormalParameters, ScreenSpaceBentNormalParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(LumenReflections::FCompositeParameters, ReflectionsCompositeParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(LumenScreenProbeGather::FTileClassifyParameters, TileClassifyParameters)
		SHADER_PARAMETER(float, FullResolutionJitterWidth)
		SHADER_PARAMETER(uint32, ApplyMaterialAO)
		SHADER_PARAMETER(float, MaxAOMultibounceAlbedo)
		SHADER_PARAMETER(uint32, ShortRangeGI)
		SHADER_PARAMETER(float, LumenFoliageOcclusionStrength)
		SHADER_PARAMETER(float, LumenAmbientOcclusionIntensity)
		SHADER_PARAMETER(FIntPoint, ViewportTileDimensions)
		SHADER_PARAMETER(FIntPoint, ViewportTileDimensionsWithOverflow)
		SHADER_PARAMETER(uint32, MaxClosurePerPixel)
		RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (RemapPermutation(PermutationVector) != PermutationVector)
		{
			return false;
		}
		if (PermutationVector.Get<FOverflowTile>() && !Lumen::SupportsMultipleClosureEvaluation(Parameters.Platform))
		{
			return false;
		}
		if (IsShaderFeatureDisabledForTarget(Parameters.Platform, UE::ShaderFeatureMask::LumenLeanPermutations))
		{
			if (PermutationVector.Get<FTileClassificationMode>() != (uint32)EScreenProbeIntegrateTileClassification::Num
				|| PermutationVector.Get<FShortRangeAO>()
				|| PermutationVector.Get<FShortRangeAOBentNormal>()
				|| PermutationVector.Get<FProbeIrradianceFormat>() != EScreenProbeIrradianceFormat::Octahedral
				|| !PermutationVector.Get<FStochasticProbeInterpolation>()
				|| PermutationVector.Get<FSupportBackfaceDiffuse>()
				|| PermutationVector.Get<FIntegrateDownsampleFactor>() != 1
				|| PermutationVector.Get<FScreenProbeExtraAO>())
			{
				return false;
			}
			return DoesPlatformSupportLumenGI(Parameters.Platform);
		}
		const bool bIsMobileTarget = IsAndroidPlatform(Parameters.Platform)
			|| IsMetalMobilePlatform(Parameters.Platform)
			|| IsMetalMobileSM5Platform(Parameters.Platform)
			|| IsMetalMobileSM6Platform(Parameters.Platform);
		if (bIsMobileTarget && !EnumHasAllFlags(Parameters.Flags, EShaderPermutationFlags::HasEditorOnlyData))
		{
			if (!PermutationVector.Get<FStochasticProbeInterpolation>()
				|| PermutationVector.Get<FTileClassificationMode>() == (uint32)EScreenProbeIntegrateTileClassification::Num)
			{
				return false;
			}
		}
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (PermutationVector.Get<FOverflowTile>() && !Lumen::SupportsMultipleClosureEvaluation(Parameters.Platform))
		{
			return EShaderPermutationPrecacheRequest::NotUsed;
		}

		const bool bLeanLumen = IsShaderFeatureDisabledForTarget(Parameters.Platform, UE::ShaderFeatureMask::LumenLeanPermutations);
		if (PermutationVector.Get<FStochasticProbeInterpolation>() != (bLeanLumen || (GLumenScreenProbeStochasticInterpolation != 0)))
		{
			return EShaderPermutationPrecacheRequest::NotUsed;
		}

		const bool bUseTileClassification = !bLeanLumen && GLumenScreenProbeIntegrationTileClassification != 0 && LumenScreenProbeGather::GetDiffuseIntegralMethod() != 2;
		int TileClassificationMode = PermutationVector.Get<FTileClassificationMode>();
		if (bUseTileClassification)
		{
			if (TileClassificationMode == (uint32)EScreenProbeIntegrateTileClassification::Num)
			{
				return EShaderPermutationPrecacheRequest::NotUsed;
			}
		}
		else if (TileClassificationMode != (uint32)EScreenProbeIntegrateTileClassification::Num)
		{
			return EShaderPermutationPrecacheRequest::NotUsed;
		}

		const bool bApplyShortRangeAO = LumenShortRangeAO::ShouldApplyDuringIntegration(Parameters.Platform);
		if (PermutationVector.Get<FShortRangeAO>() && !bApplyShortRangeAO)
		{
			return EShaderPermutationPrecacheRequest::NotUsed;
		}

		// If derived from engine show flags then precache request is optional if not set because debug modes may allow those permutations to be used
		FEngineShowFlags DefaultShowEngineFlags(ESFIM_Game);
		if (PermutationVector.Get<FProbeIrradianceFormat>() != LumenScreenProbeGather::GetScreenProbeIrradianceFormat(DefaultShowEngineFlags, 1.0f, Parameters.Platform))
		{
			return EShaderPermutationPrecacheRequest::NotPrecached;
		}

		return EShaderPermutationPrecacheRequest::Precached;
	}

	class FShortRangeAO : SHADER_PERMUTATION_BOOL("SHORT_RANGE_AO");
	class FShortRangeAOBentNormal : SHADER_PERMUTATION_BOOL("SHORT_RANGE_AO_BENT_NORMAL");
	class FTileClassificationMode : SHADER_PERMUTATION_INT("INTEGRATE_TILE_CLASSIFICATION_MODE", 4);
	class FProbeIrradianceFormat : SHADER_PERMUTATION_ENUM_CLASS("PROBE_IRRADIANCE_FORMAT", EScreenProbeIrradianceFormat);
	class FStochasticProbeInterpolation : SHADER_PERMUTATION_BOOL("STOCHASTIC_PROBE_INTERPOLATION");
	class FOverflowTile : SHADER_PERMUTATION_BOOL("PERMUTATION_OVERFLOW_TILE");
	class FSupportBackfaceDiffuse : SHADER_PERMUTATION_BOOL("SUPPORT_BACKFACE_DIFFUSE");
	class FIntegrateDownsampleFactor : SHADER_PERMUTATION_RANGE_INT("INTEGRATE_DOWNSAMPLE_FACTOR", 1, 2);
	class FScreenProbeExtraAO : SHADER_PERMUTATION_BOOL("SCREEN_PROBE_EXTRA_AO");
	using FPermutationDomain = TShaderPermutationDomain<FTileClassificationMode, FShortRangeAO, FShortRangeAOBentNormal, FProbeIrradianceFormat, FStochasticProbeInterpolation, FOverflowTile, FSupportBackfaceDiffuse, FScreenProbeExtraAO, FIntegrateDownsampleFactor>;

	static FPermutationDomain RemapPermutation(FPermutationDomain PermutationVector)
	{
		if (!PermutationVector.Get<FShortRangeAO>())
		{
			PermutationVector.Set<FShortRangeAOBentNormal>(false);
		}

		return PermutationVector;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_Wave32);
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeIntegrateCS, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeIntegrateCS", SF_Compute);


class FScreenProbeTemporalReprojectionCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeTemporalReprojectionCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeTemporalReprojectionCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWNewHistoryDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWNewHistoryBackfaceDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWNewHistoryRoughSpecularIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<UNORM float>, RWNewHistoryFastUpdateMode_NumFramesAccumulated)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<UNORM float>, RWNewHistoryShortRangeAO)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float3>, RWNewHistoryShortRangeGI)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeGatherCommonParameters, ScreenProbeGatherCommonParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureParameters, SceneTextures)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenUpsampleParameters, UpsampleParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(StochasticLighting::FHistoryScreenParameters, HistoryScreenParameters)
		SHADER_PARAMETER_STRUCT_REF(FBlueNoise, BlueNoise)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, DiffuseIndirectHistory)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, BackfaceDiffuseIndirectHistory)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, RoughSpecularIndirectHistory)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, ShortRangeAOHistory)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, ShortRangeGIHistory)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, HistoryFastUpdateMode_NumFramesAccumulated)
		SHADER_PARAMETER(float, PrevSceneColorPreExposureCorrection)
		SHADER_PARAMETER(float, InvFractionOfLightingMovingForFastUpdateMode)
		SHADER_PARAMETER(float, MaxFastUpdateModeAmount)
		SHADER_PARAMETER(float, MaxFramesAccumulated)
		SHADER_PARAMETER(FIntPoint, ShortRangeAOViewMin)
		SHADER_PARAMETER(FIntPoint, ShortRangeAOViewSize)
		SHADER_PARAMETER(float, ShortRangeAOTemporalNeighborhoodClampScale)
		SHADER_PARAMETER(FVector3f, TargetFormatQuantizationError)
		SHADER_PARAMETER(uint32, bIsSubstrateTileHistoryValid)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, DiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, LightIsMoving)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, BackfaceDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, RoughSpecularIndirect)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, ShortRangeAOTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, ShortRangeGI)
		RDG_BUFFER_ACCESS(TileIndirectBuffer, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	class FValidHistory : SHADER_PERMUTATION_BOOL("VALID_HISTORY");
	class FFastUpdateModeNeighborhoodClamp : SHADER_PERMUTATION_BOOL("FAST_UPDATE_MODE_NEIGHBORHOOD_CLAMP");
	class FOverflowTile : SHADER_PERMUTATION_BOOL("PERMUTATION_OVERFLOW_TILE");
	class FSupportBackfaceDiffuse : SHADER_PERMUTATION_BOOL("SUPPORT_BACKFACE_DIFFUSE");
	class FIntegrateDownsampleFactor : SHADER_PERMUTATION_RANGE_INT("INTEGRATE_DOWNSAMPLE_FACTOR", 1, 2);
	class FShortRangeAOMode : SHADER_PERMUTATION_RANGE_INT("SHORT_RANGE_AO_MODE", 0, 3);
	class FShortRangeAODownsampleFactor : SHADER_PERMUTATION_RANGE_INT("SHORT_RANGE_AO_DOWNSAMPLE_FACTOR", 1, 2);
	class FShortRangeGI : SHADER_PERMUTATION_BOOL("SHORT_RANGE_GI");
	using FPermutationDomain = TShaderPermutationDomain<FValidHistory, FFastUpdateModeNeighborhoodClamp, FOverflowTile, FSupportBackfaceDiffuse, FIntegrateDownsampleFactor, FShortRangeAOMode, FShortRangeAODownsampleFactor, FShortRangeGI>;

	static FPermutationDomain RemapPermutation(FPermutationDomain PermutationVector, EShaderPlatform ShaderPlatform)
	{
		if (PermutationVector.Get<FShortRangeAOMode>() == 0)
		{
			PermutationVector.Set<FShortRangeAODownsampleFactor>(1);
		}

		if (!Lumen::SupportsMultipleClosureEvaluation(ShaderPlatform))
		{
			PermutationVector.Set<FOverflowTile>(false);
		}

		return PermutationVector;
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (RemapPermutation(PermutationVector, Parameters.Platform) != PermutationVector)
		{
			return false;
		}

		if (IsShaderFeatureDisabledForTarget(Parameters.Platform, UE::ShaderFeatureMask::LumenLeanPermutations))
		{
			const int32 ShortRangeAOMode = PermutationVector.Get<FShortRangeAOMode>();
			if (PermutationVector.Get<FFastUpdateModeNeighborhoodClamp>()
				|| PermutationVector.Get<FSupportBackfaceDiffuse>()
				|| PermutationVector.Get<FIntegrateDownsampleFactor>() != 1
				|| (ShortRangeAOMode != 0 && ShortRangeAOMode != 2)
				|| PermutationVector.Get<FShortRangeAODownsampleFactor>() != 1
				|| PermutationVector.Get<FShortRangeGI>())
			{
				return false;
			}
		}

		const bool bCompile = DoesPlatformSupportLumenGI(Parameters.Platform);

#if WITH_EDITOR
		if (bCompile)
		{
			ensureMsgf(VelocityEncodeDepth(Parameters.Platform), TEXT("Platform did not return true from VelocityEncodeDepth().  Lumen requires velocity depth."));
		}
#endif

		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static int32 GetGroupSize() 
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());

		if (FDataDrivenShaderPlatformInfo::GetSupportsRealTypes(Parameters.Platform) == ERHIFeatureSupport::RuntimeGuaranteed
			&& (Parameters.Platform != SP_METAL_SM6_IOS || IsMetalIOSSM6AuditedFP16Allowed()))
		{
			OutEnvironment.CompilerFlags.Add(CFLAG_AllowRealTypes);
		}
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeTemporalReprojectionCS, "/Engine/Private/Lumen/LumenScreenProbeGatherTemporal.usf", "ScreenProbeTemporalReprojectionCS", SF_Compute);

class FLumenScreenProbeSubstrateDebugPass : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FLumenScreenProbeSubstrateDebugPass)
	SHADER_USE_PARAMETER_STRUCT(FLumenScreenProbeSubstrateDebugPass, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, LayerCount)
		SHADER_PARAMETER(uint32, MaxClosurePerPixel)
		SHADER_PARAMETER(FIntPoint, ViewportIntegrateTileDimensions)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, IntegrateTileData)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, IntegrateIndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static int32 GetGroupSize()
	{
		return 8;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FLumenScreenProbeSubstrateDebugPass, "/Engine/Private/Lumen/LumenScreenProbeGather.usf", "ScreenProbeDebugMain", SF_Compute);

class FScreenProbeGatherDebugCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FScreenProbeGatherDebugCS)
	SHADER_USE_PARAMETER_STRUCT(FScreenProbeGatherDebugCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWSceneColor)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeGatherCommonParameters, ScreenProbeGatherCommonParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FScreenProbeParameters, ScreenProbeParameters)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER(uint32, VisualizeProbePlacement)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportLumenGI(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetGroupSize());
	}

public:

	static uint32 GetGroupSize()
	{
		return 8;
	}
};

IMPLEMENT_GLOBAL_SHADER(FScreenProbeGatherDebugCS, "/Engine/Private/Lumen/LumenScreenProbeDebug.usf", "ScreenProbeGatherDebugCS", SF_Compute);

void AddLumenScreenProbeDebugPass(
	FRDGBuilder& GraphBuilder, 
	FViewInfo& View,
	const FIntPoint& ViewportIntegrateTileDimensions,
	const FIntPoint& ViewportIntegrateTileDimensionsWithOverflow,
	FRDGBufferRef IntegrateTileData,
	FRDGBufferRef IntegrateIndirectArgs)
{
	// Force ShaderPrint on.
	ShaderPrint::SetEnabled(true);

	ShaderPrint::RequestSpaceForCharacters(1024);
	ShaderPrint::RequestSpaceForLines(1024);
	ShaderPrint::RequestSpaceForTriangles(ViewportIntegrateTileDimensionsWithOverflow.X * ViewportIntegrateTileDimensionsWithOverflow.Y * 2);

	FLumenScreenProbeSubstrateDebugPass::FParameters* PassParameters = GraphBuilder.AllocParameters<FLumenScreenProbeSubstrateDebugPass::FParameters>();
	PassParameters->View = View.ViewUniformBuffer;
	PassParameters->MaxClosurePerPixel = Substrate::GetSubstrateMaxClosureCount(View);
	PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
	PassParameters->LayerCount = Substrate::GetSubstrateMaxClosureCount(View);
	PassParameters->ViewportIntegrateTileDimensions = ViewportIntegrateTileDimensions;
	PassParameters->IntegrateTileData = GraphBuilder.CreateSRV(IntegrateTileData);
	PassParameters->IntegrateIndirectArgs = GraphBuilder.CreateSRV(IntegrateIndirectArgs, PF_R32_UINT);
	ShaderPrint::SetParameters(GraphBuilder, View.ShaderPrintData, PassParameters->ShaderPrint);

	FLumenScreenProbeSubstrateDebugPass::FPermutationDomain PermutationVector;
	auto ComputeShader = View.ShaderMap->GetShader<FLumenScreenProbeSubstrateDebugPass>(PermutationVector);
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("ScreenProbeDebug"),
		ComputeShader,
		PassParameters,
		FIntVector(ViewportIntegrateTileDimensions.X, ViewportIntegrateTileDimensions.Y, 1));
}

const TCHAR* GetClassificationModeString(EScreenProbeIntegrateTileClassification Mode)
{
	if (Mode == EScreenProbeIntegrateTileClassification::SimpleDiffuse)
	{
		return TEXT("SimpleDiffuse");
	}
	else if (Mode == EScreenProbeIntegrateTileClassification::SupportImportanceSampleBRDF)
	{
		return TEXT("SupportImportanceSampleBRDF");
	}
	else if (Mode == EScreenProbeIntegrateTileClassification::SupportAll)
	{
		return TEXT("SupportAll");
	}

	return TEXT("");
}

extern float GLumenMaxShortRangeAOMultibounceAlbedo;

void InterpolateAndIntegrate(
	FRDGBuilder& GraphBuilder,
	const FSceneTextures& SceneTextures,
	FViewInfo& View,
	const FLumenSceneFrameTemporaries& FrameTemporaries,
	const FScreenProbeParameters& ScreenProbeParameters,
	const FScreenProbeGatherParameters& GatherParameters,
	const FLumenUpsampleParameters& UpsampleParameters,
	const FLumenScreenSpaceBentNormalParameters& ScreenSpaceBentNormalParameters,
	EReflectionsMethod ReflectionsMethod,
	FRDGTextureRef DiffuseIndirect,
	FRDGTextureRef LightIsMoving,
	FRDGTextureRef BackfaceDiffuseIndirect,
	FRDGTextureRef RoughSpecularIndirect,
	ERDGPassFlags ComputePassFlags)
{
	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
	const EShaderPlatform ViewShaderPlatform = View.GetShaderPlatform();
	const bool bApplyShortRangeAO = LumenScreenProbeGather::UseShortRangeAmbientOcclusion(View.Family->EngineShowFlags, View.FinalPostProcessSettings.LumenAmbientOcclusionIntensity, ViewShaderPlatform)
		&& ScreenSpaceBentNormalParameters.ShortRangeAOTexture != SystemTextures.Black 
		&& LumenShortRangeAO::ShouldApplyDuringIntegration(ViewShaderPlatform);
	const bool bForceCookedMobileIntegrate =
#if !WITH_EDITORONLY_DATA
		(IsAndroidPlatform(View.GetShaderPlatform())
			|| IsMetalMobilePlatform(View.GetShaderPlatform())
			|| IsMetalMobileSM5Platform(View.GetShaderPlatform())
			|| IsMetalMobileSM6Platform(View.GetShaderPlatform()));
#else
		false;
#endif
	const bool bLeanLumen = IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::LumenLeanPermutations);
	const bool bUseTileClassification = !bLeanLumen && (bForceCookedMobileIntegrate || (GLumenScreenProbeIntegrationTileClassification != 0 && LumenScreenProbeGather::GetDiffuseIntegralMethod() != 2));
	const bool bStochasticProbeInterpolation = bLeanLumen || bForceCookedMobileIntegrate || (GLumenScreenProbeStochasticInterpolation != 0);
	const bool bSupportBackfaceDiffuse = BackfaceDiffuseIndirect != nullptr;
	const int32 IntegrateDownsampleFactor = LumenScreenProbeGather::GetIntegrateDownsampleFactor(View);
	const FIntPoint IntegrateBufferSize = FIntPoint::DivideAndRoundUp(SceneTextures.Config.Extent, IntegrateDownsampleFactor);
	const FIntPoint IntegrateViewMin = FIntPoint::DivideAndRoundUp(View.ViewRect.Min, IntegrateDownsampleFactor);
	const FIntPoint IntegrateViewSize = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), IntegrateDownsampleFactor);

	const FIntPoint ViewportTileMin = FIntPoint::DivideAndRoundUp(View.ViewRect.Min, GScreenProbeIntegrateTileSize);
	const FIntPoint ViewportTileDimensions = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), GScreenProbeIntegrateTileSize);
	const FIntPoint ViewportIntegrateTileMin = FIntPoint::DivideAndRoundUp(IntegrateViewMin, GScreenProbeIntegrateTileSize);
	const FIntPoint ViewportIntegrateTileDimensions = FIntPoint::DivideAndRoundUp(IntegrateViewSize, GScreenProbeIntegrateTileSize);

	LumenReflections::FCompositeParameters ReflectionsCompositeParameters;
	LumenReflections::SetupCompositeParameters(View, ReflectionsMethod, ReflectionsCompositeParameters);

	LumenScreenProbeGather::FTileClassifyParameters TileClassifyParameters;
	LumenScreenProbeGather::SetupTileClassifyParameters(View, TileClassifyParameters);

	if (bUseTileClassification)
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Integrate");

		const uint32 ClassificationScaleFactor = Substrate::IsSubstrateEnabled() ? 2u : 1u;
		FRDGBufferRef IntegrateIndirectArgs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(ClassificationScaleFactor * (uint32)EScreenProbeIntegrateTileClassification::Num), TEXT("Lumen.ScreenProbeGather.IntegrateIndirectArgs"));
		FRDGBufferRef ClearUnusedIntegrateTileIndirectArgs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(1), TEXT("Lumen.ScreenProbeGather.ClearUnusedIntegrateTileIndirectArgs"));

		{
			FInitScreenProbeTileIndirectArgsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FInitScreenProbeTileIndirectArgsCS::FParameters>();
			PassParameters->View = View.ViewUniformBuffer;
			PassParameters->RWIntegrateIndirectArgs = GraphBuilder.CreateUAV(IntegrateIndirectArgs, PF_R32_UINT);
			PassParameters->RWClearUnusedIntegrateTileIndirectArgs = GraphBuilder.CreateUAV(ClearUnusedIntegrateTileIndirectArgs, PF_R32_UINT);
			auto ComputeShader = View.ShaderMap->GetShader<FInitScreenProbeTileIndirectArgsCS>(0);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("InitScreenProbeTileIndirectArgs"),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				FIntVector(1, 1, 1));
		}

		checkf(ViewportIntegrateTileDimensions.X > 0 && ViewportIntegrateTileDimensions.Y > 0, TEXT("Compute shader needs non-zero dispatch to clear next pass's indirect args"));

		const FIntPoint EffectiveBufferResolution = Substrate::GetSubstrateTextureResolution(View, SceneTextures.Config.Extent);
		const uint32 ClosureCount = Substrate::GetSubstrateMaxClosureCount(View);
		const FIntPoint TileClassificationBufferDimensions(
			FMath::DivideAndRoundUp(EffectiveBufferResolution.X, GScreenProbeIntegrateTileSize),
			FMath::DivideAndRoundUp(EffectiveBufferResolution.Y, GScreenProbeIntegrateTileSize));

		// Opaque was already tile classified
		FRDGTextureRef LumenTileBitmask = FrameTemporaries.StochasticLighting.LumenTileBitmask.GetRenderTarget();

		// * Closure 0 is always present, and the max tile data count is TileClassificationDimensions.X x TileClassificationDimensions.Y
		// * Closures 1-N are optional. The number of tiles dependent on the max. closure count per pixel, and are multiplied by TileClassificationDimensions.X x TileClassificationDimensions.Y.
		// For each integration techniques, we preallocate a convervative number of tile count, to ensure there is no overflow.
		const uint32 MaxClosurePerPixel = Substrate::GetSubstrateMaxClosureCount(View);
		const uint32 TileDataCount_Closure0  = TileClassificationBufferDimensions.X * TileClassificationBufferDimensions.Y;
		const uint32 TileDataCount_Closure1N = TileClassificationBufferDimensions.X * TileClassificationBufferDimensions.Y * (MaxClosurePerPixel-1u);

		FRDGBufferRef IntegrateTileData = GraphBuilder.CreateBuffer(
			FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), (TileDataCount_Closure0 + TileDataCount_Closure1N) * (uint32)EScreenProbeIntegrateTileClassification::Num),
			TEXT("Lumen.ScreenProbeGather.IntegrateTileData"));

		FRDGBufferRef ClearUnusedIntegrateTileData = GraphBuilder.CreateBuffer(
			FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), TileDataCount_Closure0 + TileDataCount_Closure1N),
			TEXT("Lumen.ScreenProbeGather.ClearUnusedIntegrateTileData"));

		{
			FRDGBufferUAVRef RWIntegrateIndirectArgs = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(IntegrateIndirectArgs, PF_R32_UINT), ERDGUnorderedAccessViewFlags::SkipBarrier );
			FRDGBufferUAVRef RWIntegrateTileData = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(IntegrateTileData, PF_R32_UINT), ERDGUnorderedAccessViewFlags::SkipBarrier);
			FRDGBufferUAVRef RWClearUnusedIntegrateTileIndirectArgs = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(ClearUnusedIntegrateTileIndirectArgs, PF_R32_UINT), ERDGUnorderedAccessViewFlags::SkipBarrier);
			FRDGBufferUAVRef RWClearUnusedIntegrateTileData = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(ClearUnusedIntegrateTileData, PF_R32_UINT), ERDGUnorderedAccessViewFlags::SkipBarrier);

			auto ScreenProbeTileClassificationBuildLists = [&](bool bOverflow)
			{
				FScreenProbeTileClassificationBuildListsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeTileClassificationBuildListsCS::FParameters>();
				PassParameters->RWIntegrateIndirectArgs = RWIntegrateIndirectArgs;
				PassParameters->RWIntegrateTileData = RWIntegrateTileData;
				PassParameters->RWClearUnusedIntegrateTileIndirectArgs = RWClearUnusedIntegrateTileIndirectArgs;
				PassParameters->RWClearUnusedIntegrateTileData = RWClearUnusedIntegrateTileData;
				PassParameters->LumenTileBitmask = LumenTileBitmask;
				PassParameters->View = View.ViewUniformBuffer;
				PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
				PassParameters->ViewportTileMin = ViewportTileMin;
				PassParameters->ViewportTileDimensions = ViewportTileDimensions;
				PassParameters->ViewportTileDimensionsWithOverflow = TileClassificationBufferDimensions;
				PassParameters->ViewportIntegrateTileMin = ViewportIntegrateTileMin;
				PassParameters->ViewportIntegrateTileDimensions = ViewportIntegrateTileDimensions;
				PassParameters->MaxClosurePerPixel = MaxClosurePerPixel;

				FScreenProbeTileClassificationBuildListsCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FScreenProbeTileClassificationBuildListsCS::FIntegrateDownsampleFactor>(IntegrateDownsampleFactor);
				PermutationVector.Set<FScreenProbeTileClassificationBuildListsCS::FWaveOps>(LumenScreenProbeGather::UseWaveOps(View.GetShaderPlatform()));
				PermutationVector.Set<FScreenProbeTileClassificationBuildListsCS::FOverflowTile>(bOverflow);
				auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeTileClassificationBuildListsCS>(PermutationVector);

				if (bOverflow)
				{
					PassParameters->TileIndirectBuffer = View.SubstrateViewData.ClosureTilePerThreadDispatchIndirectBuffer;
					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("TileClassificationBuildLists(Overflow)"),
						ComputePassFlags,
						ComputeShader,
						PassParameters,
						View.SubstrateViewData.ClosureTilePerThreadDispatchIndirectBuffer, 0u);
				}
				else
				{
					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("TileClassificationBuildLists"),
						ComputePassFlags,
						ComputeShader,
						PassParameters,
						FComputeShaderUtils::GetGroupCount(ViewportIntegrateTileDimensions, 8));
				}
			};
		
			ScreenProbeTileClassificationBuildLists(false);
			if (Lumen::SupportsMultipleClosureEvaluation(View))
			{
				ScreenProbeTileClassificationBuildLists(true);
			}
		}

		// Allow integration passes to overlap
		FRDGTextureUAVRef DiffuseIndirectUAV = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(DiffuseIndirect), ERDGUnorderedAccessViewFlags::SkipBarrier);
		FRDGTextureUAVRef LightIsMovingUAV = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(LightIsMoving), ERDGUnorderedAccessViewFlags::SkipBarrier);
		FRDGTextureUAVRef BackfaceDiffuseIndirectUAV = bSupportBackfaceDiffuse ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(BackfaceDiffuseIndirect), ERDGUnorderedAccessViewFlags::SkipBarrier) : nullptr;
		FRDGTextureUAVRef RoughSpecularIndirectUAV = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(RoughSpecularIndirect), ERDGUnorderedAccessViewFlags::SkipBarrier);

		// Clear tiles which won't be processed by FScreenProbeIntegrateCS
		{
			FScreenProbeIntegrateClearUnusedTileDataCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeIntegrateClearUnusedTileDataCS::FParameters>();
			PassParameters->RWDiffuseIndirect = DiffuseIndirectUAV;
			PassParameters->RWLightIsMoving = LightIsMovingUAV;
			PassParameters->RWBackfaceDiffuseIndirect = BackfaceDiffuseIndirectUAV;
			PassParameters->RWRoughSpecularIndirect = RoughSpecularIndirectUAV;
			PassParameters->ClearUnusedIntegrateTileData = GraphBuilder.CreateSRV(ClearUnusedIntegrateTileData, PF_R32_UINT);
			PassParameters->UpsampleParameters = UpsampleParameters;
			PassParameters->IndirectArgs = ClearUnusedIntegrateTileIndirectArgs;

			FScreenProbeIntegrateClearUnusedTileDataCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FScreenProbeIntegrateClearUnusedTileDataCS::FIntegrateDownsampleFactor>(IntegrateDownsampleFactor);
			PermutationVector.Set<FScreenProbeIntegrateClearUnusedTileDataCS::FSupportBackfaceDiffuse>(bSupportBackfaceDiffuse);
			auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeIntegrateClearUnusedTileDataCS>(PermutationVector);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("ScreenProbeIntegrateClearUnusedTileData"),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				ClearUnusedIntegrateTileIndirectArgs,
				0);
		}

		for (uint32 ClassificationMode = 0; ClassificationMode < (uint32)EScreenProbeIntegrateTileClassification::Num; ClassificationMode++)
		{
			auto ScreenProbeIntegrate = [&](bool bOverflow)
			{
				FScreenProbeIntegrateCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeIntegrateCS::FParameters>();
				PassParameters->RWDiffuseIndirect = DiffuseIndirectUAV;
				PassParameters->RWLightIsMoving = LightIsMovingUAV;
				PassParameters->RWBackfaceDiffuseIndirect = BackfaceDiffuseIndirectUAV;
				PassParameters->RWRoughSpecularIndirect = RoughSpecularIndirectUAV;
				PassParameters->IntegrateTileData = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(IntegrateTileData));
				PassParameters->GatherParameters = GatherParameters;
				PassParameters->UpsampleParameters = UpsampleParameters;
				PassParameters->ScreenProbeParameters = ScreenProbeParameters;
				PassParameters->View = View.ViewUniformBuffer;
				PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
				PassParameters->FullResolutionJitterWidth = LumenScreenProbeGather::GetScreenProbeFullResolutionJitterWidth(View);
				PassParameters->ReflectionsCompositeParameters = ReflectionsCompositeParameters;
				PassParameters->TileClassifyParameters = TileClassifyParameters;
				PassParameters->ApplyMaterialAO = GLumenScreenProbeMaterialAO;
				PassParameters->MaxAOMultibounceAlbedo = GLumenMaxShortRangeAOMultibounceAlbedo;
				PassParameters->ShortRangeGI = ScreenSpaceBentNormalParameters.ShortRangeGITexture != nullptr;
				PassParameters->LumenFoliageOcclusionStrength = LumenShortRangeAO::GetFoliageOcclusionStrength();
				PassParameters->LumenAmbientOcclusionIntensity = FMath::Clamp<float>(View.FinalPostProcessSettings.LumenAmbientOcclusionIntensity, 0.0f, 1.0f);
				PassParameters->ScreenSpaceBentNormalParameters = ScreenSpaceBentNormalParameters;
				PassParameters->ViewportTileDimensions = ViewportIntegrateTileDimensions;
				PassParameters->ViewportTileDimensionsWithOverflow = TileClassificationBufferDimensions;
				PassParameters->IndirectArgs = IntegrateIndirectArgs;
				PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
				PassParameters->MaxClosurePerPixel = MaxClosurePerPixel;

				FScreenProbeIntegrateCS::FPermutationDomain PermutationVector;
				PermutationVector.Set< FScreenProbeIntegrateCS::FOverflowTile >(bOverflow);
				PermutationVector.Set< FScreenProbeIntegrateCS::FTileClassificationMode >(ClassificationMode);
				PermutationVector.Set< FScreenProbeIntegrateCS::FShortRangeAO >(bApplyShortRangeAO);
				PermutationVector.Set< FScreenProbeIntegrateCS::FShortRangeAOBentNormal >(bApplyShortRangeAO && LumenShortRangeAO::UseBentNormal(ViewShaderPlatform));
				PermutationVector.Set< FScreenProbeIntegrateCS::FProbeIrradianceFormat >(LumenScreenProbeGather::GetScreenProbeIrradianceFormat(View.Family->EngineShowFlags, View.FinalPostProcessSettings.LumenAmbientOcclusionIntensity, ViewShaderPlatform));
				PermutationVector.Set< FScreenProbeIntegrateCS::FStochasticProbeInterpolation >(bStochasticProbeInterpolation);
				PermutationVector.Set< FScreenProbeIntegrateCS::FSupportBackfaceDiffuse >(bSupportBackfaceDiffuse);
				PermutationVector.Set< FScreenProbeIntegrateCS::FIntegrateDownsampleFactor >(IntegrateDownsampleFactor);
				PermutationVector.Set< FScreenProbeIntegrateCS::FScreenProbeExtraAO >(GatherParameters.ScreenProbeExtraAOWithBorder != nullptr);
				auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeIntegrateCS>(PermutationVector);

				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("ScreenProbeIntegrate %s%s DownsampleFactor:%d", 
						GetClassificationModeString((EScreenProbeIntegrateTileClassification)ClassificationMode),
						bOverflow ? TEXT("(Overflow)") : TEXT(""),
						IntegrateDownsampleFactor),
					ComputePassFlags,
					ComputeShader,
					PassParameters,
					IntegrateIndirectArgs,
					((bOverflow ? uint32(EScreenProbeIntegrateTileClassification::Num) : 0u) + ClassificationMode) * sizeof(FRHIDispatchIndirectParameters));
			};

			ScreenProbeIntegrate(false);
			if (Lumen::SupportsMultipleClosureEvaluation(View))
			{
				ScreenProbeIntegrate(true);
			}
		}

		// Debug pass
		if (GLumenScreenProbeTileDebugMode > 0
			&& !IsShaderFeatureDisabledForTarget(ViewShaderPlatform, UE::ShaderFeatureMask::DebugVisualize))
		{
			AddLumenScreenProbeDebugPass(GraphBuilder, View, ViewportIntegrateTileDimensions, TileClassificationBufferDimensions, IntegrateTileData, IntegrateIndirectArgs);
		}
	}
	else // No tile classification
	{
		const uint32 ClosureCount = Substrate::GetSubstrateMaxClosureCount(View);

		auto ScreenProbeIntegrate = [&](bool bOverflow)
		{
			FScreenProbeIntegrateCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeIntegrateCS::FParameters>();
			PassParameters->RWDiffuseIndirect = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(DiffuseIndirect));
			PassParameters->RWLightIsMoving = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(LightIsMoving));
			PassParameters->RWBackfaceDiffuseIndirect = bSupportBackfaceDiffuse ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(BackfaceDiffuseIndirect)) : nullptr;
			PassParameters->RWRoughSpecularIndirect =  GraphBuilder.CreateUAV(FRDGTextureUAVDesc(RoughSpecularIndirect));
			PassParameters->GatherParameters = GatherParameters;

			const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
			if (!PassParameters->GatherParameters.ScreenProbeRadianceSHAmbient)
			{
				PassParameters->GatherParameters.ScreenProbeRadianceSHAmbient = SystemTextures.Black;
				PassParameters->GatherParameters.ScreenProbeRadianceSHDirectional = SystemTextures.Black;
			}

			PassParameters->ScreenProbeParameters = ScreenProbeParameters;
			PassParameters->UpsampleParameters = UpsampleParameters;
			PassParameters->View = View.ViewUniformBuffer;
			PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
			PassParameters->FullResolutionJitterWidth = LumenScreenProbeGather::GetScreenProbeFullResolutionJitterWidth(View);
			PassParameters->ReflectionsCompositeParameters = ReflectionsCompositeParameters;
			PassParameters->TileClassifyParameters = TileClassifyParameters;
			PassParameters->ApplyMaterialAO = GLumenScreenProbeMaterialAO;
			PassParameters->MaxAOMultibounceAlbedo = GLumenMaxShortRangeAOMultibounceAlbedo;
			PassParameters->ScreenSpaceBentNormalParameters = ScreenSpaceBentNormalParameters;
			PassParameters->ViewportTileDimensions = FIntPoint(0, 0);
			PassParameters->ViewportTileDimensionsWithOverflow = FIntPoint(0, 0);
			PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);

			FScreenProbeIntegrateCS::FPermutationDomain PermutationVector;
			PermutationVector.Set< FScreenProbeIntegrateCS::FOverflowTile >(bOverflow);
			PermutationVector.Set< FScreenProbeIntegrateCS::FTileClassificationMode >((uint32)EScreenProbeIntegrateTileClassification::Num);
			PermutationVector.Set< FScreenProbeIntegrateCS::FShortRangeAO >(bApplyShortRangeAO);
			PermutationVector.Set< FScreenProbeIntegrateCS::FShortRangeAOBentNormal >(bApplyShortRangeAO&& LumenShortRangeAO::UseBentNormal(ViewShaderPlatform));
			PermutationVector.Set< FScreenProbeIntegrateCS::FProbeIrradianceFormat >(LumenScreenProbeGather::GetScreenProbeIrradianceFormat(View.Family->EngineShowFlags, View.FinalPostProcessSettings.LumenAmbientOcclusionIntensity, ViewShaderPlatform));
			PermutationVector.Set< FScreenProbeIntegrateCS::FStochasticProbeInterpolation >(bStochasticProbeInterpolation);
			PermutationVector.Set< FScreenProbeIntegrateCS::FSupportBackfaceDiffuse >(bSupportBackfaceDiffuse);
			PermutationVector.Set< FScreenProbeIntegrateCS::FIntegrateDownsampleFactor >(IntegrateDownsampleFactor);
			PermutationVector.Set< FScreenProbeIntegrateCS::FScreenProbeExtraAO >(GatherParameters.ScreenProbeExtraAOWithBorder != nullptr);
			auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeIntegrateCS>(PermutationVector);

			const FIntPoint DispatchViewRect = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), IntegrateDownsampleFactor);
			FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(DispatchViewRect, GScreenProbeIntegrateTileSize);
			DispatchCount.Z = ClosureCount;

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("Integrate%s DownsampleFactor:%d", bOverflow ? TEXT("(Overflow)") : TEXT(""), IntegrateDownsampleFactor),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				DispatchCount);
		};

		ScreenProbeIntegrate(false);
		if (Lumen::SupportsMultipleClosureEvaluation(View))
		{
			ScreenProbeIntegrate(true);
		}

	}
}

void UpdateHistoryScreenProbeGather(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	int32 ViewIndex,
	const FSceneTextures& SceneTextures,
	FLumenSceneFrameTemporaries& FrameTemporaries,
	const FScreenProbeGatherCommonParameters& ScreenProbeGatherCommonParameters,
	const FLumenUpsampleParameters& UpsampleParameters,
	FLumenScreenSpaceBentNormalParameters& ScreenSpaceBentNormalParameters,
	bool bIsHistoryValid,
	FRDGTextureRef& DiffuseIndirect,
	FRDGTextureRef LightIsMoving,
	FRDGTextureRef& BackfaceDiffuseIndirect,
	FRDGTextureRef& RoughSpecularIndirect,
	ERDGPassFlags ComputePassFlags)
{
	LLM_SCOPE_BYTAG(Lumen);
	
	const EShaderPlatform ViewShaderPlatform = View.GetShaderPlatform();
	const bool bLeanLumen = IsShaderFeatureDisabledForTarget(ViewShaderPlatform, UE::ShaderFeatureMask::LumenLeanPermutations);
	const bool bSupportBackfaceDiffuse = !bLeanLumen && BackfaceDiffuseIndirect != nullptr;
	const bool bSupportShortRangeAO = ScreenSpaceBentNormalParameters.ShortRangeAOMode != 0 && LumenShortRangeAO::UseTemporal(ViewShaderPlatform);
	const bool bSupportShortRangeGI = !bLeanLumen && ScreenSpaceBentNormalParameters.ShortRangeGITexture != nullptr && LumenShortRangeAO::UseTemporal(ViewShaderPlatform);
	const uint32 ClosureCount = Substrate::GetSubstrateMaxClosureCount(View);
	const EPixelFormat LightingDataFormat = Lumen::GetLightingDataFormat();
	const EPixelFormat ShortRangeAOFormat = LumenShortRangeAO::GetTextureFormat(ViewShaderPlatform);

	bool bOverflowTileHistoryValid = false;
	FIntPoint HistoryEffectiveResolution(0, 0);
	FRDGTextureRef OldDepthHistory = nullptr;
	FRDGTextureRef OldNormalHistory = nullptr;
	FRDGTextureRef OldClosureHistory = nullptr;
	FRDGTextureRef OldDiffuseIndirectHistory = nullptr;
	FRDGTextureRef OldBackfaceDiffuseIndirectHistory = nullptr;
	FRDGTextureRef OldRoughSpecularIndirectHistory = nullptr;
	FRDGTextureRef OldFastUpdateMode_NumFramesAccumulatedHistory = nullptr;
	FRDGTextureRef OldShortRangeAOHistory = nullptr;
	FRDGTextureRef OldShortRangeGIHistory = nullptr;

	// Load last frame's history
	if (bIsHistoryValid)
	{
		const FScreenProbeGatherTemporalState& ScreenProbeGatherState = View.ViewState->Lumen.ScreenProbeGatherState;

		if ((ScreenProbeGatherState.RoughSpecularIndirectHistoryRT && LightingDataFormat == ScreenProbeGatherState.RoughSpecularIndirectHistoryRT->GetDesc().Format)
			&& (!bSupportBackfaceDiffuse || ScreenProbeGatherState.BackfaceDiffuseIndirectHistoryRT)
			&& (!bSupportShortRangeAO || (ScreenProbeGatherState.ShortRangeAOHistoryRT && ScreenProbeGatherState.ShortRangeAOHistoryRT->GetDesc().Format == ShortRangeAOFormat)))
		{
			OldDiffuseIndirectHistory = GraphBuilder.RegisterExternalTexture(ScreenProbeGatherState.DiffuseIndirectHistoryRT);
			OldBackfaceDiffuseIndirectHistory = bSupportBackfaceDiffuse ? GraphBuilder.RegisterExternalTexture(ScreenProbeGatherState.BackfaceDiffuseIndirectHistoryRT) : nullptr;

			OldDepthHistory = View.ViewState->StochasticLighting.SceneDepthHistory ? GraphBuilder.RegisterExternalTexture(View.ViewState->StochasticLighting.SceneDepthHistory) : nullptr;
			OldNormalHistory = View.ViewState->StochasticLighting.SceneNormalHistory ? GraphBuilder.RegisterExternalTexture(View.ViewState->StochasticLighting.SceneNormalHistory) : nullptr;
			OldClosureHistory = View.ViewState->StochasticLighting.SceneClosureHistory ? GraphBuilder.RegisterExternalTexture(View.ViewState->StochasticLighting.SceneClosureHistory) : nullptr;

			OldRoughSpecularIndirectHistory = GraphBuilder.RegisterExternalTexture(ScreenProbeGatherState.RoughSpecularIndirectHistoryRT);
			OldFastUpdateMode_NumFramesAccumulatedHistory = GraphBuilder.RegisterExternalTexture(ScreenProbeGatherState.FastUpdateMode_NumFramesAccumulatedHistoryRT);
			OldShortRangeAOHistory = ScreenProbeGatherState.ShortRangeAOHistoryRT ? GraphBuilder.RegisterExternalTexture(ScreenProbeGatherState.ShortRangeAOHistoryRT) : nullptr;

			bOverflowTileHistoryValid = Substrate::IsSubstrateEnabled() ? ClosureCount == ScreenProbeGatherState.HistorySubstrateMaxClosureCount : true;
			HistoryEffectiveResolution = ScreenProbeGatherState.HistoryEffectiveResolution;

			if (ScreenProbeGatherState.ShortRangeGIHistoryRT)
			{
				OldShortRangeGIHistory = GraphBuilder.RegisterExternalTexture(ScreenProbeGatherState.ShortRangeGIHistoryRT);
			}
			else if (bSupportShortRangeGI)
			{
				OldShortRangeGIHistory = GraphBuilder.CreateTexture(
					ScreenSpaceBentNormalParameters.ShortRangeGITexture->Desc,
					TEXT("Lumen.ScreenProbeGather.ShortRangeGI"));

				// Allow toggling ShortRangeGI without resetting all ScreenProbeGather temporal state, but ShortRangeGI fades in from black
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OldShortRangeGIHistory)), FLinearColor::Black);
			}
		}
	}

	StochasticLighting::FHistoryScreenParameters HistoryScreenParameters = StochasticLighting::GetHistoryScreenParameters(View);
	HistoryScreenParameters.EncodedHistoryScreenCoordTexture = FrameTemporaries.StochasticLighting.EncodedHistoryScreenCoord.GetRenderTarget();
	HistoryScreenParameters.PackedPixelDataTexture = FrameTemporaries.StochasticLighting.LumenPackedPixelData.GetRenderTarget();
	
	// If the scene render targets reallocate, toss the history so we don't read uninitialized data
	const FIntPoint EffectiveResolution = Substrate::GetSubstrateTextureResolution(View, SceneTextures.Config.Extent);
	const FIntPoint EffectiveViewExtent = FrameTemporaries.ViewExtent;

	FRDGTextureDesc DiffuseIndirectDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, LightingDataFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);
	FRDGTextureDesc RoughSpecularIndirectDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, LightingDataFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);

	FRDGTextureRef NewDiffuseIndirect = FrameTemporaries.NewDiffuseIndirect.CreateSharedRT(GraphBuilder, DiffuseIndirectDesc, EffectiveViewExtent, TEXT("Lumen.ScreenProbeGather.DiffuseIndirect"));
	FRDGTextureRef NewBackfaceDiffuseIndirect = bSupportBackfaceDiffuse ? FrameTemporaries.NewBackfaceDiffuseIndirect.CreateSharedRT(GraphBuilder, RoughSpecularIndirectDesc, EffectiveViewExtent, TEXT("Lumen.ScreenProbeGather.BackfaceDiffuseIndirect")) : nullptr;
	FRDGTextureRef NewRoughSpecularIndirect = FrameTemporaries.NewRoughSpecularIndirect.CreateSharedRT(GraphBuilder, RoughSpecularIndirectDesc, EffectiveViewExtent, TEXT("Lumen.ScreenProbeGather.RoughSpecularIndirect"));

	FRDGTextureRef NewShortRangeAO = nullptr;
	if (bSupportShortRangeAO)
	{
		NewShortRangeAO = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2DArray(EffectiveResolution, ShortRangeAOFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount),
			TEXT("Lumen.ScreenProbeGather.ShortRangeAO"));
	}

	FRDGTextureRef NewShortRangeGI = nullptr;
	if (bSupportShortRangeGI)
	{
		NewShortRangeGI = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2DArray(EffectiveResolution, PF_FloatRGB, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount),
			TEXT("Lumen.ScreenProbeGather.ShortRangeGI"));
	}

	FRDGTextureDesc HistoryFastUpdateMode_NumFramesAccumulatedDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, PF_R8, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);
	FRDGTextureRef NewHistoryFastUpdateMode_NumFramesAccumulated = FrameTemporaries.NewHistoryFastUpdateMode_NumFramesAccumulated.CreateSharedRT(GraphBuilder, HistoryFastUpdateMode_NumFramesAccumulatedDesc, EffectiveViewExtent, TEXT("Lumen.ScreenProbeGather.HistoryFastUpdateMode_NumFramesAccumulated"));

	FBlueNoise BlueNoise = GetBlueNoiseGlobalParameters();
	TUniformBufferRef<FBlueNoise> BlueNoiseUniformBuffer = CreateUniformBufferImmediate(BlueNoise, EUniformBufferUsage::UniformBuffer_SingleDraw);

	FRDGTextureUAVRef RWNewHistoryDiffuseIndirect = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(NewDiffuseIndirect), ERDGUnorderedAccessViewFlags::SkipBarrier);
	FRDGTextureUAVRef RWNewHistoryBackfaceDiffuseIndirect = bSupportBackfaceDiffuse ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(NewBackfaceDiffuseIndirect), ERDGUnorderedAccessViewFlags::SkipBarrier) : nullptr;
	FRDGTextureUAVRef RWNewHistoryRoughSpecularIndirect = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(NewRoughSpecularIndirect), ERDGUnorderedAccessViewFlags::SkipBarrier);
	FRDGTextureUAVRef RWHistoryFastUpdateMode_NumFramesAccumulated = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(NewHistoryFastUpdateMode_NumFramesAccumulated), ERDGUnorderedAccessViewFlags::SkipBarrier);
	FRDGTextureUAVRef RWNewShortRangeAO = NewShortRangeAO ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(NewShortRangeAO), ERDGUnorderedAccessViewFlags::SkipBarrier) : nullptr;
	FRDGTextureUAVRef RWNewShortRangeGI = NewShortRangeGI ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(NewShortRangeGI), ERDGUnorderedAccessViewFlags::SkipBarrier) : nullptr;
	
	const bool bSupportShortRangeAOBentNormalInTemporal = LumenShortRangeAO::UseBentNormal(ViewShaderPlatform) && !LumenShortRangeAO::ShouldApplyDuringIntegration(ViewShaderPlatform);

	auto ScreenProbeTemporalReprojection = [&](bool bOverflow)
	{
		FScreenProbeTemporalReprojectionCS::FPermutationDomain PermutationVector;
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FValidHistory >(OldDiffuseIndirectHistory != nullptr && OldDepthHistory != nullptr);
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FOverflowTile>(bOverflow);
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FFastUpdateModeNeighborhoodClamp>(!bLeanLumen && GLumenScreenProbeTemporalFastUpdateModeUseNeighborhoodClamp != 0);
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FSupportBackfaceDiffuse >(bSupportBackfaceDiffuse);
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FIntegrateDownsampleFactor >(LumenScreenProbeGather::GetIntegrateDownsampleFactor(View));
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FShortRangeAOMode >(bSupportShortRangeAO ? (bSupportShortRangeAOBentNormalInTemporal ? 2 : 1) : 0);
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FShortRangeAODownsampleFactor >(LumenShortRangeAO::GetDownsampleFactor(ViewShaderPlatform));
		PermutationVector.Set< FScreenProbeTemporalReprojectionCS::FShortRangeGI >(bSupportShortRangeGI);
		PermutationVector = FScreenProbeTemporalReprojectionCS::RemapPermutation(PermutationVector, View.GetShaderPlatform());
		auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeTemporalReprojectionCS>(PermutationVector);

		FScreenProbeTemporalReprojectionCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeTemporalReprojectionCS::FParameters>();
		PassParameters->RWNewHistoryDiffuseIndirect = RWNewHistoryDiffuseIndirect;
		PassParameters->RWNewHistoryBackfaceDiffuseIndirect = RWNewHistoryBackfaceDiffuseIndirect;
		PassParameters->RWNewHistoryRoughSpecularIndirect = RWNewHistoryRoughSpecularIndirect;
		PassParameters->RWNewHistoryFastUpdateMode_NumFramesAccumulated = RWHistoryFastUpdateMode_NumFramesAccumulated;
		PassParameters->RWNewHistoryShortRangeAO = RWNewShortRangeAO;
		PassParameters->RWNewHistoryShortRangeGI = RWNewShortRangeGI;

		PassParameters->ScreenProbeGatherCommonParameters = ScreenProbeGatherCommonParameters;
		PassParameters->SceneTextures = GetSceneTextureParameters(GraphBuilder, SceneTextures.UniformBuffer);
		PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
		PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
		PassParameters->UpsampleParameters = UpsampleParameters;
		PassParameters->HistoryScreenParameters = HistoryScreenParameters;
		PassParameters->BlueNoise = BlueNoiseUniformBuffer;

		PassParameters->DiffuseIndirectHistory = OldDiffuseIndirectHistory;
		PassParameters->BackfaceDiffuseIndirectHistory = OldBackfaceDiffuseIndirectHistory;
		PassParameters->RoughSpecularIndirectHistory = OldRoughSpecularIndirectHistory;
		PassParameters->HistoryFastUpdateMode_NumFramesAccumulated = OldFastUpdateMode_NumFramesAccumulatedHistory;
		PassParameters->ShortRangeAOTexture = ScreenSpaceBentNormalParameters.ShortRangeAOTexture;
		PassParameters->ShortRangeGI = ScreenSpaceBentNormalParameters.ShortRangeGITexture;
		PassParameters->ShortRangeAOHistory = OldShortRangeAOHistory;
		PassParameters->ShortRangeGIHistory = OldShortRangeGIHistory;

		PassParameters->PrevSceneColorPreExposureCorrection = View.PreExposure / View.PrevViewInfo.SceneColorPreExposure;
		PassParameters->InvFractionOfLightingMovingForFastUpdateMode = 1.0f / FMath::Max(GLumenScreenProbeFractionOfLightingMovingForFastUpdateMode, .001f);
		PassParameters->MaxFastUpdateModeAmount = GLumenScreenProbeTemporalMaxFastUpdateModeAmount;
		PassParameters->MaxFramesAccumulated = LumenScreenProbeGather::GetMaxFramesAccumulated(View);
		PassParameters->bIsSubstrateTileHistoryValid = bOverflowTileHistoryValid ? 1u : 0u;

		PassParameters->ShortRangeAOViewMin = ScreenSpaceBentNormalParameters.ShortRangeAOViewMin;
		PassParameters->ShortRangeAOViewSize = ScreenSpaceBentNormalParameters.ShortRangeAOViewSize;
		PassParameters->ShortRangeAOTemporalNeighborhoodClampScale = LumenShortRangeAO::GetTemporalNeighborhoodClampScale();

		PassParameters->DiffuseIndirect = DiffuseIndirect;
		PassParameters->LightIsMoving = LightIsMoving;
		PassParameters->BackfaceDiffuseIndirect = BackfaceDiffuseIndirect;
		PassParameters->RoughSpecularIndirect = RoughSpecularIndirect;
		PassParameters->TargetFormatQuantizationError = Lumen::GetLightingQuantizationError();

		// SUBSTRATE_TODO: Reenable once history tracking is correct
		#if 0
		if (bOverflow)
		{
			PassParameters->TileIndirectBuffer = View.SubstrateViewData.ClosureTileDispatchIndirectBuffer;
			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("TemporalReprojection(Overflow)"),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				View.SubstrateViewData.ClosureTileDispatchIndirectBuffer,
				Substrate::GetClosureTileIndirectArgsOffset(1u /*DownsampleFactor*/));
		}
		else
		#endif
		{
			FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(View.ViewRect.Size(), FScreenProbeTemporalReprojectionCS::GetGroupSize());
			DispatchCount.Z = Lumen::SupportsMultipleClosureEvaluation(View) ? ClosureCount : 1u;
			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("TemporalReprojection(%ux%u)", View.ViewRect.Width(), View.ViewRect.Height()),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				DispatchCount);
		}
	};

	ScreenProbeTemporalReprojection(false);
	// SUBSTRATE_TODO: Reenable once history tracking is correct
	#if 0
	if (SupportsMultipleClosureEvaluation(View))
	{
		ScreenProbeTemporalReprojection(true);
	}
	#endif

	// Store history for the next frame
	if (View.ViewState && !View.bStatePrevViewInfoIsReadOnly)
	{
		FScreenProbeGatherTemporalState& ScreenProbeGatherState = View.ViewState->Lumen.ScreenProbeGatherState;

		ScreenProbeGatherState.DiffuseIndirectHistoryRT = nullptr;
		ScreenProbeGatherState.BackfaceDiffuseIndirectHistoryRT = nullptr;
		ScreenProbeGatherState.RoughSpecularIndirectHistoryRT = nullptr;
		ScreenProbeGatherState.FastUpdateMode_NumFramesAccumulatedHistoryRT = nullptr;

		ScreenProbeGatherState.LumenGatherCvars = GLumenGatherCvars;
		ScreenProbeGatherState.HistoryEffectiveResolution = EffectiveResolution;
		ScreenProbeGatherState.HistorySubstrateMaxClosureCount = ClosureCount;

		if (GLumenScreenProbeTemporalFilter != 0)
		{
			// Queue updating the view state's render target reference with the new history
			GraphBuilder.QueueTextureExtraction(NewDiffuseIndirect, &ScreenProbeGatherState.DiffuseIndirectHistoryRT);

			if (bSupportBackfaceDiffuse)
			{
				GraphBuilder.QueueTextureExtraction(NewBackfaceDiffuseIndirect, &ScreenProbeGatherState.BackfaceDiffuseIndirectHistoryRT);
			}

			GraphBuilder.QueueTextureExtraction(NewRoughSpecularIndirect, &ScreenProbeGatherState.RoughSpecularIndirectHistoryRT);
			GraphBuilder.QueueTextureExtraction(NewHistoryFastUpdateMode_NumFramesAccumulated, &ScreenProbeGatherState.FastUpdateMode_NumFramesAccumulatedHistoryRT);

			if (bSupportShortRangeAO)
			{
				GraphBuilder.QueueTextureExtraction(NewShortRangeAO, &ScreenProbeGatherState.ShortRangeAOHistoryRT);
			}
			else
			{
				ScreenProbeGatherState.ShortRangeAOHistoryRT = nullptr;
			}

			if (bSupportShortRangeGI)
			{
				GraphBuilder.QueueTextureExtraction(NewShortRangeGI, &ScreenProbeGatherState.ShortRangeGIHistoryRT);
			}
			else
			{
				ScreenProbeGatherState.ShortRangeGIHistoryRT = nullptr;
			}
		}
	}

	RoughSpecularIndirect = NewRoughSpecularIndirect;
	DiffuseIndirect = NewDiffuseIndirect;
	BackfaceDiffuseIndirect = NewBackfaceDiffuseIndirect;

	if (bSupportShortRangeAO)
	{
		ScreenSpaceBentNormalParameters.ShortRangeAOTexture = NewShortRangeAO;
	}

	if (bSupportShortRangeGI)
	{
		ScreenSpaceBentNormalParameters.ShortRangeGITexture = NewShortRangeGI;
	}
}

static void ScreenGatherMarkUsedProbes(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const FSceneTextures& SceneTextures,
	FScreenProbeParameters& ScreenProbeParameters,
	const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters,
	ERDGPassFlags ComputePassFlags)
{
	FMarkRadianceProbesUsedByScreenProbesCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMarkRadianceProbesUsedByScreenProbesCS::FParameters>();
	PassParameters->View = View.ViewUniformBuffer;
	PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
	PassParameters->ScreenProbeParameters = ScreenProbeParameters;
	PassParameters->RadianceCacheMarkParameters = RadianceCacheMarkParameters;

	auto ComputeShader = View.ShaderMap->GetShader<FMarkRadianceProbesUsedByScreenProbesCS>(0);

	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("MarkRadianceProbes(ScreenProbes) %ux%u", PassParameters->ScreenProbeParameters.ScreenProbeAtlasViewSize.X, PassParameters->ScreenProbeParameters.ScreenProbeAtlasViewSize.Y),
		ComputePassFlags,
		ComputeShader,
		PassParameters,
		PassParameters->ScreenProbeParameters.ProbeIndirectArgs,
		(uint32)EScreenProbeIndirectArgs::ThreadPerProbe * sizeof(FRHIDispatchIndirectParameters));
}

void HairStrandsMarkUsedProbes(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters,
	ERDGPassFlags ComputePassFlags)
{
	check(View.HairStrandsViewData.VisibilityData.TileData.IsValid());
	const uint32 TileMip = 3u; // 8x8 tiles
	const int32 TileSize = 1u<<TileMip;
	const FIntPoint Resolution(View.ViewRect.Width(), View.ViewRect.Height());
	const FIntPoint TileResolution = FIntPoint(
		FMath::DivideAndRoundUp(Resolution.X, TileSize), 
		FMath::DivideAndRoundUp(Resolution.Y, TileSize));

	FMarkRadianceProbesUsedByHairStrandsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMarkRadianceProbesUsedByHairStrandsCS::FParameters>();
	PassParameters->View = View.ViewUniformBuffer;
	PassParameters->HairStrandsResolution = TileResolution;
	PassParameters->HairStrandsInvResolution = FVector2f(1.f / float(TileResolution.X), 1.f / float(TileResolution.Y));
	PassParameters->HairStrandsMip = TileMip;
	PassParameters->HairStrands = HairStrands::BindHairStrandsViewUniformParameters(View);
	PassParameters->RadianceCacheMarkParameters = RadianceCacheMarkParameters;
	PassParameters->IndirectBufferArgs = View.HairStrandsViewData.VisibilityData.TileData.TilePerThreadIndirectDispatchBuffer;

	auto ComputeShader = View.ShaderMap->GetShader<FMarkRadianceProbesUsedByHairStrandsCS>();
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("MarkRadianceProbes(HairStrands,Tile)"),
		ComputePassFlags,
		ComputeShader,
		PassParameters,
		View.HairStrandsViewData.VisibilityData.TileData.TilePerThreadIndirectDispatchBuffer,
		0);
}

DECLARE_GPU_STAT(LumenScreenProbeGather);

FSSDSignalTextures FDeferredShadingSceneRenderer::RenderLumenFinalGather(
	FRDGBuilder& GraphBuilder,
	const FSceneTextures& SceneTextures,
	FLumenSceneFrameTemporaries& FrameTemporaries,
	FRDGTextureRef LightingChannelsTexture,
	FViewInfo& View,
	int32 ViewIndex,
	FPreviousViewInfo* PreviousViewInfos,
	FLumenMeshSDFGridParameters& MeshSDFGridParameters,
	LumenRadianceCache::FRadianceCacheInterpolationParameters& RadianceCacheParameters,
	FLumenScreenSpaceBentNormalParameters& ScreenSpaceBentNormalParameters,
	FLumenUpsampleParameters& UpsampleParameters,
	ERDGPassFlags ComputePassFlags)
{
	LLM_SCOPE_BYTAG(Lumen);

	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
	ScreenSpaceBentNormalParameters.ShortRangeAOMode = 0;
	ScreenSpaceBentNormalParameters.ShortRangeAOTexture = SystemTextures.Black;
	ScreenSpaceBentNormalParameters.ShortRangeGITexture = nullptr;
	RadianceCacheParameters.RadianceProbeIndirectionTexture = nullptr;
	UpsampleParameters.DownsampleFactor = 1;
	UpsampleParameters.DownsampledSceneDepth = nullptr;
	UpsampleParameters.DownsampledSceneWorldNormal = nullptr;
	UpsampleParameters.LumenPackedPixelDataTexture = nullptr;

	FSSDSignalTextures Outputs;
	LumenRadianceCache::FRadianceCacheInterpolationParameters TranslucencyVolumeRadianceCacheParameters;
	const ELumenFinalGatherMethod FinalGatherMethod = Lumen::GetFinalGatherMethod(*View.Family, ShaderPlatform);

	if (FinalGatherMethod == ELumenFinalGatherMethod::IrradianceFieldGather)
	{
		Outputs = RenderLumenIrradianceFieldGather(
			GraphBuilder, 
			SceneTextures, 
			FrameTemporaries, 
			LightingChannelsTexture, 
			View,
			ViewIndex,
			ScreenSpaceBentNormalParameters, 
			UpsampleParameters,
			TranslucencyVolumeRadianceCacheParameters, 
			ComputePassFlags);
	}
	else if (FinalGatherMethod == ELumenFinalGatherMethod::ReSTIRGather)
	{
		Outputs = RenderLumenReSTIRGather(
			GraphBuilder,
			SceneTextures,
			FrameTemporaries,
			LightingChannelsTexture,
			View,
			ViewIndex,
			PreviousViewInfos,
			ComputePassFlags,
			ScreenSpaceBentNormalParameters);
	}
	else
	{
		Outputs = RenderLumenScreenProbeGather(
			GraphBuilder, 
			SceneTextures, 
			FrameTemporaries, 
			LightingChannelsTexture, 
			View,
			ViewIndex,
			PreviousViewInfos, 
			MeshSDFGridParameters, 
			RadianceCacheParameters, 
			ScreenSpaceBentNormalParameters,
			TranslucencyVolumeRadianceCacheParameters,
			ComputePassFlags);
	}

	ComputeLumenTranslucencyGIVolume(GraphBuilder, View, ViewIndex, SceneTextures, FrameTemporaries, TranslucencyVolumeRadianceCacheParameters, ComputePassFlags);

	return Outputs;
}

FSSDSignalTextures FDeferredShadingSceneRenderer::RenderLumenScreenProbeGather(
	FRDGBuilder& GraphBuilder,
	const FSceneTextures& SceneTextures,
	FLumenSceneFrameTemporaries& FrameTemporaries,
	FRDGTextureRef LightingChannelsTexture,
	FViewInfo& View,
	int32 ViewIndex,
	FPreviousViewInfo* PreviousViewInfos,
	FLumenMeshSDFGridParameters& MeshSDFGridParameters,
	LumenRadianceCache::FRadianceCacheInterpolationParameters& RadianceCacheParameters,
	FLumenScreenSpaceBentNormalParameters& ScreenSpaceBentNormalParameters,
	LumenRadianceCache::FRadianceCacheInterpolationParameters& TranslucencyVolumeRadianceCacheParameters,
	ERDGPassFlags ComputePassFlags)
{
	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);

	RDG_EVENT_SCOPE_STAT(GraphBuilder, LumenScreenProbeGather, "LumenScreenProbeGather");

	check(ShouldRenderLumenDiffuseGI(Scene, View));

	if (!LightingChannelsTexture)
	{
		LightingChannelsTexture = SystemTextures.ZeroUIntDummy;
	}

	if (!GLumenScreenProbeGather)
	{
		FSSDSignalTextures ScreenSpaceDenoiserInputs;
		ScreenSpaceDenoiserInputs.Textures[0] = SystemTextures.Black;
		ScreenSpaceDenoiserInputs.Textures[1] = SystemTextures.Black;
		FRDGTextureDesc RoughSpecularIndirectDesc = FRDGTextureDesc::Create2D(SceneTextures.Config.Extent, PF_FloatRGB, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV);
		ScreenSpaceDenoiserInputs.Textures[2] = GraphBuilder.CreateTexture(RoughSpecularIndirectDesc, TEXT("Lumen.ScreenProbeGather.RoughSpecularIndirect"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenSpaceDenoiserInputs.Textures[2])), FLinearColor::Black);
		return ScreenSpaceDenoiserInputs;
	}

	// Pull from uniform buffer to get fallback textures.
	const FSceneTextureParameters SceneTextureParameters = GetSceneTextureParameters(GraphBuilder, SceneTextures.UniformBuffer);

	FScreenProbeGatherCommonParameters ScreenProbeGatherCommonParameters;
	ScreenProbeGatherCommonParameters.View = View.ViewUniformBuffer;
	if (GVarLumenScreenProbeGatherDebug.GetValueOnRenderThread() != 0
		&& !IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::DebugVisualize))
	{
		ShaderPrint::SetEnabled(true);
		ShaderPrint::RequestSpaceForLines(256 * 1024u);
		ShaderPrint::SetParameters(GraphBuilder, View.ShaderPrintData, ScreenProbeGatherCommonParameters.ShaderPrintUniformBuffer);
	}

	FScreenProbeParameters ScreenProbeParameters;
	ScreenProbeParameters.ScreenProbeTracingOctahedronResolution = LumenScreenProbeGather::GetTracingOctahedronResolution(View);
	ensureMsgf(ScreenProbeParameters.ScreenProbeTracingOctahedronResolution < (1 << 6) - 1, TEXT("Tracing resolution %u was larger than supported by PackRayInfo()"), ScreenProbeParameters.ScreenProbeTracingOctahedronResolution);
	ScreenProbeParameters.ScreenProbeGatherOctahedronResolution = LumenScreenProbeGather::GetGatherOctahedronResolution(ScreenProbeParameters.ScreenProbeTracingOctahedronResolution);
	if (IsAndroidPlatform(View.GetShaderPlatform()) && ScreenProbeParameters.ScreenProbeGatherOctahedronResolution > 16)
	{
		// Keep GatherOctahedronResolution <= 16 on Android so 16x16 workgroups fit Mali's 512-invocation limit.
		ScreenProbeParameters.ScreenProbeGatherOctahedronResolution = 16;
	}
	ScreenProbeParameters.ScreenProbeGatherOctahedronResolutionWithBorder = ScreenProbeParameters.ScreenProbeGatherOctahedronResolution + 2 * (1 << (GLumenScreenProbeGatherNumMips - 1));
	ScreenProbeParameters.ScreenProbeDownsampleFactor = LumenScreenProbeGather::GetScreenDownsampleFactor(View, SceneTextures);

	ScreenProbeParameters.ScreenProbeViewSize = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), (int32)ScreenProbeParameters.ScreenProbeDownsampleFactor);
	ScreenProbeParameters.ScreenProbeAtlasViewSize = ScreenProbeParameters.ScreenProbeViewSize;
	ScreenProbeParameters.ScreenProbeAtlasViewSize.Y += FMath::TruncToInt(ScreenProbeParameters.ScreenProbeViewSize.Y * GLumenScreenProbeGatherAdaptiveProbeAllocationFraction);

	ScreenProbeParameters.ScreenProbeAtlasBufferSize = FIntPoint::DivideAndRoundUp(SceneTextures.Config.Extent, (int32)ScreenProbeParameters.ScreenProbeDownsampleFactor);
	ScreenProbeParameters.ScreenProbeAtlasBufferSize.Y += FMath::TruncToInt(ScreenProbeParameters.ScreenProbeAtlasBufferSize.Y * GLumenScreenProbeGatherAdaptiveProbeAllocationFraction);

	ScreenProbeParameters.ScreenProbeGatherMaxMip = GLumenScreenProbeGatherNumMips - 1;
	ScreenProbeParameters.RelativeSpeedDifferenceToConsiderLightingMoving = GLumenScreenProbeRelativeSpeedDifferenceToConsiderLightingMoving;
	ScreenProbeParameters.ScreenTraceNoFallbackThicknessScale = Lumen::UseHardwareRayTracing(ViewFamily) ? 1.0f : GLumenScreenProbeScreenTracesThicknessScaleWhenNoFallback;
	ScreenProbeParameters.ExtraAOMaxDistanceWorldSpace = FMath::Clamp<float>(GLumenScreenProbeExtraAmbientOcclusionMaxDistanceWorldSpace, .0001f, 1000000.0f);
	ScreenProbeParameters.ExtraAOExponent = FMath::Clamp<float>(GLumenScreenProbeExtraAmbientOcclusionExponent, .01f, 100.0f);

	const float DepthWeightScale = -10000.0f;
	ScreenProbeParameters.ScreenProbeInterpolationDepthWeight = DepthWeightScale * CVarLumenScreenProbeInterpolationDepthWeight.GetValueOnRenderThread();
	ScreenProbeParameters.ScreenProbeInterpolationDepthWeightFoliage = DepthWeightScale * CVarLumenScreenProbeInterpolationDepthWeightFoliage.GetValueOnRenderThread();
	ScreenProbeParameters.ScreenProbeInterpolationDepthWeightFallback = DepthWeightScale * CVarLumenScreenProbeInterpolationDepthWeightFallback.GetValueOnRenderThread();

	ScreenProbeParameters.NumUniformScreenProbes = ScreenProbeParameters.ScreenProbeViewSize.X * ScreenProbeParameters.ScreenProbeViewSize.Y;
	ScreenProbeParameters.MaxNumAdaptiveProbes = FMath::TruncToInt(ScreenProbeParameters.NumUniformScreenProbes * GLumenScreenProbeGatherAdaptiveProbeAllocationFraction);
	
	ScreenProbeParameters.FixedJitterIndex = GLumenScreenProbeFixedJitterIndex;
	if (ScreenProbeParameters.FixedJitterIndex < 0)
	{
		ScreenProbeParameters.FixedJitterIndex = CVarLumenScreenProbeFixedStateFrameIndex.GetValueOnRenderThread();

		if (StochasticLighting::IsStateFrameIndexOverridden())
		{
			ScreenProbeParameters.FixedJitterIndex = StochasticLighting::GetStateFrameIndex(View.ViewState);
		}
	}

	{
		FVector2f InvAtlasWithBorderBufferSize = FVector2f(1.0f) / (FVector2f(ScreenProbeParameters.ScreenProbeGatherOctahedronResolutionWithBorder) * FVector2f(ScreenProbeParameters.ScreenProbeAtlasBufferSize));
		ScreenProbeParameters.SampleRadianceProbeUVMul = FVector2f(ScreenProbeParameters.ScreenProbeGatherOctahedronResolution) * InvAtlasWithBorderBufferSize;
		ScreenProbeParameters.SampleRadianceProbeUVAdd = FMath::Exp2(ScreenProbeParameters.ScreenProbeGatherMaxMip) * InvAtlasWithBorderBufferSize;
		ScreenProbeParameters.SampleRadianceAtlasUVMul = FVector2f(ScreenProbeParameters.ScreenProbeGatherOctahedronResolutionWithBorder) * InvAtlasWithBorderBufferSize;
	}

	extern int32 GLumenScreenProbeGatherVisualizeTraces;
	// Automatically set a fixed jitter if we are visualizing, but don't override existing fixed jitter
	if (GLumenScreenProbeGatherVisualizeTraces != 0 && ScreenProbeParameters.FixedJitterIndex < 0)
	{
		ScreenProbeParameters.FixedJitterIndex = 6;
	}

	uint32 StateFrameIndex = View.ViewState ? View.ViewState->GetFrameIndex() : 0;
	if (ScreenProbeParameters.FixedJitterIndex >= 0)
	{
		StateFrameIndex = ScreenProbeParameters.FixedJitterIndex;
	}
	ScreenProbeParameters.ScreenProbeRayDirectionFrameIndex = StateFrameIndex % FMath::Max(CVarLumenScreenProbeTemporalMaxRayDirections.GetValueOnRenderThread(), 1);
	ScreenProbeParameters.bSupportsHairScreenTraces = LumenScreenProbeGather::SupportsHairScreenTraces() ? 1u : 0u;
	ScreenProbeParameters.TargetFormatQuantizationError = Lumen::GetLightingQuantizationError();

	FRDGTextureDesc DownsampledDepthDesc(FRDGTextureDesc::Create2D(ScreenProbeParameters.ScreenProbeAtlasBufferSize, PF_R32_UINT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV));
	ScreenProbeParameters.ScreenProbeSceneDepth = GraphBuilder.CreateTexture(DownsampledDepthDesc, TEXT("Lumen.ScreenProbeGather.ScreenProbeSceneDepth"));

	FRDGTextureDesc DownsampledNormalDesc(FRDGTextureDesc::Create2D(ScreenProbeParameters.ScreenProbeAtlasBufferSize, PF_R8G8, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV));
	ScreenProbeParameters.ScreenProbeWorldNormal = GraphBuilder.CreateTexture(DownsampledNormalDesc, TEXT("Lumen.ScreenProbeGather.ScreenProbeWorldNormal"));

	FRDGTextureDesc DownsampledSpeedDesc(FRDGTextureDesc::Create2D(ScreenProbeParameters.ScreenProbeAtlasBufferSize, PF_R16_UINT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV));
	ScreenProbeParameters.ScreenProbeWorldSpeed = GraphBuilder.CreateTexture(DownsampledSpeedDesc, TEXT("Lumen.ScreenProbeGather.ScreenProbeWorldSpeed"));

	FRDGTextureDesc DownsampledWorldPositionDesc(FRDGTextureDesc::Create2D(ScreenProbeParameters.ScreenProbeAtlasBufferSize, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV));
	ScreenProbeParameters.ScreenProbeTranslatedWorldPosition = GraphBuilder.CreateTexture(DownsampledWorldPositionDesc, TEXT("Lumen.ScreenProbeGather.ScreenProbeTranslatedWorldPosition"));


	FBlueNoise BlueNoise = GetBlueNoiseGlobalParameters();
	ScreenProbeParameters.BlueNoise = CreateUniformBufferImmediate(BlueNoise, EUniformBufferUsage::UniformBuffer_SingleDraw);
	
	{
		FScreenProbeDownsampleDepthUniformCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeDownsampleDepthUniformCS::FParameters>();
		PassParameters->RWScreenProbeSceneDepth = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeSceneDepth));
		PassParameters->RWScreenProbeWorldNormal = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeWorldNormal));
		PassParameters->RWScreenProbeWorldSpeed = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeWorldSpeed));
		PassParameters->RWScreenProbeTranslatedWorldPosition = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeTranslatedWorldPosition));
		PassParameters->View = View.ViewUniformBuffer;
		PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
		PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
		PassParameters->SceneTextures = SceneTextureParameters;
		PassParameters->ScreenProbeParameters = ScreenProbeParameters;

		auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeDownsampleDepthUniformCS>(0);

		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("UniformPlacement DownsampleFactor=%u", ScreenProbeParameters.ScreenProbeDownsampleFactor),
			ComputePassFlags,
			ComputeShader,
			PassParameters,
			FComputeShaderUtils::GetGroupCount(ScreenProbeParameters.ScreenProbeViewSize, FScreenProbeDownsampleDepthUniformCS::GetGroupSize()));
	}

	FRDGBufferRef NumAdaptiveScreenProbes = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("Lumen.ScreenProbeGather.NumAdaptiveScreenProbes"));
	FRDGBufferRef AdaptiveScreenProbeData = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max<uint32>(ScreenProbeParameters.MaxNumAdaptiveProbes, 1)), TEXT("Lumen.ScreenProbeGather.AdaptiveScreenProbeData"));

	ScreenProbeParameters.NumAdaptiveScreenProbes = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(NumAdaptiveScreenProbes, PF_R32_UINT));
	ScreenProbeParameters.AdaptiveScreenProbeData = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(AdaptiveScreenProbeData, PF_R32_UINT));

	const FIntPoint ScreenProbeViewportBufferSize = FIntPoint::DivideAndRoundUp(SceneTextures.Config.Extent, (int32)ScreenProbeParameters.ScreenProbeDownsampleFactor);
	FRDGTextureDesc ScreenTileAdaptiveProbeHeaderDesc(FRDGTextureDesc::Create2D(ScreenProbeViewportBufferSize, PF_R32_UINT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV | TexCreate_AtomicCompatible));
	FIntPoint ScreenTileAdaptiveProbeIndicesBufferSize = FIntPoint(ScreenProbeViewportBufferSize.X * ScreenProbeParameters.ScreenProbeDownsampleFactor, ScreenProbeViewportBufferSize.Y * ScreenProbeParameters.ScreenProbeDownsampleFactor);
	FRDGTextureDesc ScreenTileAdaptiveProbeIndicesDesc(FRDGTextureDesc::Create2D(ScreenTileAdaptiveProbeIndicesBufferSize, PF_R16_UINT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV));
	ScreenProbeParameters.ScreenTileAdaptiveProbeHeader = GraphBuilder.CreateTexture(ScreenTileAdaptiveProbeHeaderDesc, TEXT("Lumen.ScreenProbeGather.ScreenTileAdaptiveProbeHeader"));
	ScreenProbeParameters.ScreenTileAdaptiveProbeIndices = GraphBuilder.CreateTexture(ScreenTileAdaptiveProbeIndicesDesc, TEXT("Lumen.ScreenProbeGather.ScreenTileAdaptiveProbeIndices"));

	FUintVector4 ClearValues(0, 0, 0, 0);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenTileAdaptiveProbeHeader)), ClearValues, ComputePassFlags);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(NumAdaptiveScreenProbes), 0, ComputePassFlags);

	int32 NumAdaptiveProbes = FMath::Clamp(CVarLumenScreenProbeGatherNumAdaptiveProbes.GetValueOnRenderThread(), 0, 64);

	if (ScreenProbeParameters.MaxNumAdaptiveProbes > 0 && NumAdaptiveProbes > 0)
	{ 
		const FIntPoint NumSamplesPerUniformProbe2D = LumenScreenProbeGather::GetNumSamplesPerUniformProbe2D(NumAdaptiveProbes);
		const uint32 NumSamplesPerUniformProbe = NumSamplesPerUniformProbe2D.X * NumSamplesPerUniformProbe2D.Y;

		const FIntPoint AdaptiveProbePlacementMaskSize = FIntPoint::DivideAndRoundUp(SceneTextures.Config.Extent, (int32)ScreenProbeParameters.ScreenProbeDownsampleFactor);

		FRDGTextureRef AdaptiveProbePlacementMask = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(AdaptiveProbePlacementMaskSize, PF_R16_UINT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV),
			TEXT("Lumen.ScreenProbeGather.AdaptiveProbePlacementMask"));

		const FIntPoint NumUniformScreenProbes = FIntPoint::DivideAndRoundDown(View.ViewRect.Size(), (int32)ScreenProbeParameters.ScreenProbeDownsampleFactor);
		const FIntVector GroupCount = FComputeShaderUtils::GetGroupCount(NumUniformScreenProbes * NumSamplesPerUniformProbe2D, FScreenProbeAdaptivePlacementMarkCS::GetGroupSize());

		// Mark probes to be placed
		{
			FScreenProbeAdaptivePlacementMarkCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeAdaptivePlacementMarkCS::FParameters>();
			PassParameters->RWAdaptiveProbePlacementMask = GraphBuilder.CreateUAV(AdaptiveProbePlacementMask);
			PassParameters->ScreenProbeGatherCommonParameters = ScreenProbeGatherCommonParameters;
			PassParameters->ScreenProbeParameters = ScreenProbeParameters;
			PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
			PassParameters->SceneTextures = SceneTextureParameters;
			PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
			PassParameters->ScreenProbeParameters = ScreenProbeParameters;

			FScreenProbeAdaptivePlacementMarkCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FScreenProbeAdaptivePlacementMarkCS::FNumSamplesPerUniformProbe>(NumSamplesPerUniformProbe);
			auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeAdaptivePlacementMarkCS>(PermutationVector);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("AdaptivePlacementMark %dx%d", NumSamplesPerUniformProbe2D.X, NumSamplesPerUniformProbe2D.Y),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				GroupCount);
		}

		// Spawn probes in previously marked locations
		{
			FScreenProbeAdaptivePlacementSpawnCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeAdaptivePlacementSpawnCS::FParameters>();
			PassParameters->RWScreenProbeSceneDepth = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeSceneDepth));
			PassParameters->RWScreenProbeWorldNormal = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeWorldNormal));
			PassParameters->RWScreenProbeWorldSpeed = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeWorldSpeed));
			PassParameters->RWScreenProbeTranslatedWorldPosition = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenProbeTranslatedWorldPosition));
			PassParameters->RWNumAdaptiveScreenProbes = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(NumAdaptiveScreenProbes, PF_R32_UINT));
			PassParameters->RWAdaptiveScreenProbeData = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(AdaptiveScreenProbeData, PF_R32_UINT));
			PassParameters->RWScreenTileAdaptiveProbeHeader = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenTileAdaptiveProbeHeader));
			PassParameters->RWScreenTileAdaptiveProbeIndices = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenTileAdaptiveProbeIndices));
			PassParameters->AdaptiveProbePlacementMask = AdaptiveProbePlacementMask;
			PassParameters->ScreenProbeGatherCommonParameters = ScreenProbeGatherCommonParameters;
			PassParameters->ScreenProbeParameters = ScreenProbeParameters;
			PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
			PassParameters->SceneTextures = SceneTextureParameters;
			PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
			PassParameters->ScreenProbeParameters = ScreenProbeParameters;

			FScreenProbeAdaptivePlacementSpawnCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FScreenProbeAdaptivePlacementSpawnCS::FNumSamplesPerUniformProbe>(NumSamplesPerUniformProbe);
			auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeAdaptivePlacementSpawnCS>(PermutationVector);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("AdaptivePlacementSpawn"),
				ComputePassFlags,
				ComputeShader,
				PassParameters,
				GroupCount);
		}
	}
	else
	{
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AdaptiveScreenProbeData), 0, ComputePassFlags);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.ScreenTileAdaptiveProbeIndices)), ClearValues, ComputePassFlags);
	}

	FRDGBufferRef ScreenProbeIndirectArgs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>((uint32)EScreenProbeIndirectArgs::Max), TEXT("Lumen.ScreenProbeGather.ScreenProbeIndirectArgs"));

	{
		FSetupAdaptiveProbeIndirectArgsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FSetupAdaptiveProbeIndirectArgsCS::FParameters>();
		PassParameters->RWScreenProbeIndirectArgs = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(ScreenProbeIndirectArgs, PF_R32_UINT));
		PassParameters->ScreenProbeParameters = ScreenProbeParameters;

		auto ComputeShader = View.ShaderMap->GetShader<FSetupAdaptiveProbeIndirectArgsCS>(0);

		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("SetupAdaptiveProbeIndirectArgs"),
			ComputePassFlags,
			ComputeShader,
			PassParameters,
			FIntVector(1, 1, 1));
	}

	ScreenProbeParameters.ProbeIndirectArgs = ScreenProbeIndirectArgs;

	bool bIsHistoryValid = false;
	if (View.ViewState)
	{
		ensureMsgf(SceneTextures.Velocity->Desc.Format != PF_G16R16, TEXT("Lumen requires 3d velocity.  Update Velocity format code."));

		const FScreenProbeGatherTemporalState& ScreenProbeGatherState = View.ViewState->Lumen.ScreenProbeGatherState;
		const EPixelFormat LightingDataFormat = Lumen::GetLightingDataFormat();
		const EPixelFormat ShortRangeAOFormat = LumenShortRangeAO::GetTextureFormat();

		if (GLumenScreenProbeTemporalFilter != 0
			&& !View.bCameraCut
			&& !View.bPrevTransformsReset
			&& !GLumenScreenProbeClearHistoryEveryFrame
			&& ScreenProbeGatherState.LumenGatherCvars == GLumenGatherCvars
			&& !LumenCardRenderer.bPropagateGlobalLightingChange)
		{
			bIsHistoryValid = true;
		}
	}

	FRDGTextureRef BRDFProbabilityDensityFunction = nullptr;
	FRDGBufferSRVRef BRDFProbabilityDensityFunctionSH = nullptr;
	ScreenProbeGatherScreenData(GraphBuilder, View, SceneTextures, FrameTemporaries, BRDFProbabilityDensityFunction, BRDFProbabilityDensityFunctionSH, ScreenProbeParameters, bIsHistoryValid, ComputePassFlags);

	const LumenRadianceCache::FRadianceCacheInputs RadianceCacheInputs = LumenScreenProbeGatherRadianceCache::SetupRadianceCacheInputs(View);

	FRadianceCacheConfiguration RadianceCacheConfiguration;
	RadianceCacheConfiguration.bSkyVisibility = CVarScreenProbeGatherRadianceCacheSkyVisibility.GetValueOnRenderThread() != 0;

	if (LumenScreenProbeGather::UseRadianceCache(View.GetShaderPlatform()))
	{
		// Using !View.IsInstancedSceneView() to skip actual secondary stereo views only, View.ShouldRenderView() returns false for empty views as well
		if (!ShouldUseStereoLumenOptimizations() || !View.IsInstancedSceneView())
		{
			const bool bTranslucencyVolumeShareRadianceCacheWithOpaque = LumenTranslucencyVolumeRadianceCache::ShareWithOpaque();

			FMarkUsedRadianceCacheProbes GraphicsMarkUsedRadianceCacheProbesCallbacks;
			FMarkUsedRadianceCacheProbes ComputeMarkUsedRadianceCacheProbesCallbacks;

			FRDGTextureRef RadianceProbeIndirectionTexture = nullptr;
			if (FrameTemporaries.ScreenProbeGatherRadianceCacheIndirectionTextures.IsValidIndex(ViewIndex))
			{
				RadianceProbeIndirectionTexture = FrameTemporaries.ScreenProbeGatherRadianceCacheIndirectionTextures[ViewIndex];
			}

			ComputeMarkUsedRadianceCacheProbesCallbacks.AddLambda([ComputePassFlags](
				FRDGBuilder& GraphBuilder,
				const FViewInfo& View,
				const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters)
				{
					MarkUsedProbesForVisualize(GraphBuilder, View, RadianceCacheMarkParameters, ComputePassFlags);
				});

			// Mark radiance caches for screen probes
			ComputeMarkUsedRadianceCacheProbesCallbacks.AddLambda([&SceneTextures, &ScreenProbeParameters, ComputePassFlags](
				FRDGBuilder& GraphBuilder,
				const FViewInfo& View,
				const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters)
				{
					ScreenGatherMarkUsedProbes(
						GraphBuilder,
						View,
						SceneTextures,
						ScreenProbeParameters,
						RadianceCacheMarkParameters,
						ComputePassFlags);
				});

			if (CVarLumenTranslucencyVolume.GetValueOnRenderThread()
				&& !IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::TranslucencyVolume)
				&& bTranslucencyVolumeShareRadianceCacheWithOpaque)
			{
				const FLumenTranslucencyLightingVolumeParameters VolumeParameters = GetTranslucencyLightingVolumeParameters(GraphBuilder, View);

				ComputeMarkUsedRadianceCacheProbesCallbacks.AddLambda([&SceneTextures, VolumeParameters, ComputePassFlags](
					FRDGBuilder& GraphBuilder,
					const FViewInfo& View,
					const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters)
					{
						MarkRadianceProbesUsedByTranslucencyVolume(
							GraphBuilder,
							View,
							VolumeParameters,
							RadianceCacheMarkParameters,
							LumenTranslucencyVolumeRadianceCache::GetClipmapBias(),
							ComputePassFlags);
					});
			}

			// Mark radiance caches for hair strands
			if (HairStrands::HasViewHairStrandsData(View))
			{
				ComputeMarkUsedRadianceCacheProbesCallbacks.AddLambda([ComputePassFlags](
					FRDGBuilder& GraphBuilder,
					const FViewInfo& View,
					const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters)
					{
						HairStrandsMarkUsedProbes(
							GraphBuilder,
							View,
							RadianceCacheMarkParameters,
							ComputePassFlags);
					});
			}

			if (!RadianceProbeIndirectionTexture && Lumen::UseLumenTranslucencyRadianceCacheReflections(ViewFamily))
			{
				const FSceneRenderer& SceneRenderer = *this;
				FViewInfo& ViewNonConst = View;

				GraphicsMarkUsedRadianceCacheProbesCallbacks.AddLambda([&SceneTextures, &SceneRenderer, &ViewNonConst](
					FRDGBuilder& GraphBuilder,
					const FViewInfo& View,
					const LumenRadianceCache::FRadianceCacheMarkParameters& RadianceCacheMarkParameters)
					{
						LumenTranslucencyReflectionsMarkUsedProbes(
							GraphBuilder,
							SceneRenderer,
							ViewNonConst,
							SceneTextures,
							&RadianceCacheMarkParameters);
					});
			}

			LumenRadianceCache::TInlineArray<LumenRadianceCache::FUpdateInputs> InputArray;
			LumenRadianceCache::TInlineArray<LumenRadianceCache::FUpdateOutputs> OutputArray;

			InputArray.Add(LumenRadianceCache::FUpdateInputs(
				RadianceCacheInputs,
				RadianceCacheConfiguration,
				View,
				ViewIndex,
				nullptr,
				nullptr,
				MoveTemp(GraphicsMarkUsedRadianceCacheProbesCallbacks),
				MoveTemp(ComputeMarkUsedRadianceCacheProbesCallbacks),
				RadianceProbeIndirectionTexture));

			OutputArray.Add(LumenRadianceCache::FUpdateOutputs(
				View.ViewState->Lumen.RadianceCacheState,
				RadianceCacheParameters));

			// Add the Translucency Volume radiance cache to the update so its dispatches can overlap
			if (!bTranslucencyVolumeShareRadianceCacheWithOpaque)
			{
				LumenRadianceCache::FUpdateInputs TranslucencyVolumeRadianceCacheUpdateInputs = GetLumenTranslucencyGIVolumeRadianceCacheInputs(
					GraphBuilder,
					View,
					ViewIndex,
					FrameTemporaries,
					ComputePassFlags);

				if (TranslucencyVolumeRadianceCacheUpdateInputs.IsAnyCallbackBound())
				{
					InputArray.Add(TranslucencyVolumeRadianceCacheUpdateInputs);
					OutputArray.Add(LumenRadianceCache::FUpdateOutputs(
						View.ViewState->Lumen.TranslucencyVolumeRadianceCacheState,
						TranslucencyVolumeRadianceCacheParameters));
				}
			}

			LumenRadianceCache::UpdateRadianceCaches(
				GraphBuilder,
				FrameTemporaries,
				InputArray,
				OutputArray,
				Scene,
				ViewFamily,
				SceneTextures,
				LumenCardRenderer.bPropagateGlobalLightingChange,
				ComputePassFlags);

			if (bTranslucencyVolumeShareRadianceCacheWithOpaque)
			{
				TranslucencyVolumeRadianceCacheParameters = RadianceCacheParameters;
			}

			if (Lumen::UseLumenTranslucencyRadianceCacheReflections(ViewFamily))
			{
				View.GetOwnLumenTranslucencyGIVolume().RadianceCacheInterpolationParameters = RadianceCacheParameters;

				extern float GLumenTranslucencyReflectionsRadianceCacheReprojectionRadiusScale;
				extern float GLumenTranslucencyVolumeRadianceCacheClipmapFadeSize;
				View.GetOwnLumenTranslucencyGIVolume().RadianceCacheInterpolationParameters.RadianceCacheInputs.ReprojectionRadiusScale = GLumenTranslucencyReflectionsRadianceCacheReprojectionRadiusScale;
				View.GetOwnLumenTranslucencyGIVolume().RadianceCacheInterpolationParameters.RadianceCacheInputs.InvClipmapFadeSize = 1.0f / FMath::Clamp(GLumenTranslucencyVolumeRadianceCacheClipmapFadeSize, .001f, 16.0f);
			}
		}
		else
		{
			RadianceCacheParameters = View.GetLumenTranslucencyGIVolume().RadianceCacheInterpolationParameters;
		}
	}

	if (LumenScreenProbeGather::UseImportanceSampling(View))
	{
		GenerateImportanceSamplingRays(
			GraphBuilder,
			View,
			SceneTextures,
			RadianceCacheParameters,
			BRDFProbabilityDensityFunction,
			BRDFProbabilityDensityFunctionSH,
			ScreenProbeParameters,
			ComputePassFlags);
	}

	const EPixelFormat LightingDataFormat = Lumen::GetLightingDataFormat();
	
	const FIntPoint ScreenProbeTraceBufferSize = ScreenProbeParameters.ScreenProbeAtlasBufferSize * ScreenProbeParameters.ScreenProbeTracingOctahedronResolution;
	FRDGTextureDesc TraceRadianceDesc(FRDGTextureDesc::Create2D(ScreenProbeTraceBufferSize, LightingDataFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV));
	ScreenProbeParameters.TraceRadiance = GraphBuilder.CreateTexture(TraceRadianceDesc, TEXT("Lumen.ScreenProbeGather.TraceRadiance"));
	ScreenProbeParameters.RWTraceRadiance = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(ScreenProbeParameters.TraceRadiance));

	ScreenProbeParameters.TraceHit = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(ScreenProbeTraceBufferSize, PF_R32_UINT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV),
		TEXT("Lumen.ScreenProbeGather.TraceHit"));
	ScreenProbeParameters.RWTraceHit = GraphBuilder.CreateUAV(ScreenProbeParameters.TraceHit);

	TraceScreenProbes(
		GraphBuilder, 
		Scene,
		View,
		ViewIndex,
		FrameTemporaries,
		GLumenGatherCvars.TraceMeshSDFs != 0 && Lumen::UseMeshSDFTracing(ViewFamily.EngineShowFlags),
		SceneTextures,
		LightingChannelsTexture,
		RadianceCacheParameters,
		ScreenProbeParameters,
		MeshSDFGridParameters,
		ComputePassFlags);
	
	FScreenProbeGatherParameters GatherParameters;
	FilterScreenProbes(GraphBuilder, View, SceneTextures, ScreenProbeParameters, GatherParameters, ComputePassFlags);

	if (LumenScreenProbeGather::UseShortRangeAmbientOcclusion(ViewFamily.EngineShowFlags, View.FinalPostProcessSettings.LumenAmbientOcclusionIntensity, View.GetShaderPlatform()))
	{
		const FVector2f MaxScreenTraceFraction = FVector2f(ScreenProbeParameters.ScreenProbeDownsampleFactor * 2.0f) / FVector2f(View.ViewRect.Size());
		const uint32 DownsampleFactor = LumenShortRangeAO::GetDownsampleFactor(View.GetShaderPlatform());
		ScreenSpaceBentNormalParameters = ComputeScreenSpaceShortRangeAO(GraphBuilder, Scene, View, FrameTemporaries, SceneTextures, LightingChannelsTexture, BlueNoise, MaxScreenTraceFraction, DownsampleFactor, ScreenProbeParameters.ScreenTraceNoFallbackThicknessScale, ComputePassFlags);
	}

	const FIntPoint EffectiveResolution = Substrate::GetSubstrateTextureResolution(View, SceneTextures.Config.Extent);
	const FIntPoint EffectiveViewExtent = FrameTemporaries.ViewExtent;
	const uint32 ClosureCount = Substrate::GetSubstrateMaxClosureCount(View);

	FRDGTextureRef DiffuseIndirect = FrameTemporaries.DiffuseIndirect.CreateSharedRT(
		GraphBuilder, 
		FRDGTextureDesc::Create2DArray(EffectiveResolution, LightingDataFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount),
		EffectiveViewExtent,
		TEXT("Lumen.ScreenProbeGather.DiffuseIndirect"));

	FRDGTextureRef LightIsMoving = FrameTemporaries.LightIsMoving.CreateSharedRT(
		GraphBuilder,
		FRDGTextureDesc::Create2DArray(EffectiveResolution, PF_R8, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount),
		EffectiveViewExtent,
		TEXT("Lumen.ScreenProbeGather.LightIsMoving"));

	const bool bSupportBackfaceDiffuse = !IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::LumenLeanPermutations)
		&& GLumenScreenProbeSupportTwoSidedFoliageBackfaceDiffuse != 0;
	FRDGTextureRef BackfaceDiffuseIndirect = nullptr;

	if (bSupportBackfaceDiffuse)
	{
		FRDGTextureDesc BackfaceDiffuseIndirectDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, LightingDataFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);
		BackfaceDiffuseIndirect = FrameTemporaries.BackfaceDiffuseIndirect.CreateSharedRT(GraphBuilder, BackfaceDiffuseIndirectDesc, EffectiveViewExtent, TEXT("Lumen.ScreenProbeGather.BackfaceDiffuseIndirect"));
	}

	FRDGTextureDesc RoughSpecularIndirectDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, LightingDataFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);
	FRDGTextureRef RoughSpecularIndirect = FrameTemporaries.RoughSpecularIndirect.CreateSharedRT(GraphBuilder, RoughSpecularIndirectDesc, EffectiveViewExtent, TEXT("Lumen.ScreenProbeGather.RoughSpecularIndirect"));

	FLumenUpsampleParameters UpsampleParameters;
	{
		const int32 IntegrateDownsampleFactor = LumenScreenProbeGather::GetIntegrateDownsampleFactor(View);
		const int32 ShortRangeAODownsampleFactor = LumenShortRangeAO::GetDownsampleFactor(View.GetShaderPlatform());

		UpsampleParameters.DownsampledSceneDepth = FrameTemporaries.StochasticLighting.DownsampledSceneDepth2x2.GetRenderTarget();
		UpsampleParameters.DownsampledSceneWorldNormal = FrameTemporaries.StochasticLighting.DownsampledWorldNormal2x2.GetRenderTarget();
		UpsampleParameters.IntegrateViewMin = FIntPoint::DivideAndRoundUp(View.ViewRect.Min, IntegrateDownsampleFactor);
		UpsampleParameters.IntegrateViewSize = FIntPoint::DivideAndRoundUp(View.ViewRect.Size(), IntegrateDownsampleFactor);
		UpsampleParameters.DownsampledBufferInvSize = FVector2f(1.0f) / FIntPoint::DivideAndRoundUp(SceneTextures.Config.Extent, FMath::Max(IntegrateDownsampleFactor, ShortRangeAODownsampleFactor));
		UpsampleParameters.ScreenProbeGatherStateFrameIndex = LumenScreenProbeGather::GetStateFrameIndex(View.ViewState);
	}

	InterpolateAndIntegrate(
		GraphBuilder,
		SceneTextures,
		View,
		FrameTemporaries,
		ScreenProbeParameters,
		GatherParameters,
		UpsampleParameters,
		ScreenSpaceBentNormalParameters,
		GetViewPipelineState(View).ReflectionsMethod,
		DiffuseIndirect,
		LightIsMoving,
		BackfaceDiffuseIndirect,
		RoughSpecularIndirect,
		ComputePassFlags);

	// Set for DiffuseIndirectComposite
	if (LumenShortRangeAO::ShouldApplyDuringIntegration(View.GetShaderPlatform()))
	{
		ScreenSpaceBentNormalParameters.ShortRangeAOMode = 0;
		ScreenSpaceBentNormalParameters.ShortRangeAOTexture = nullptr;
	}

	UpdateHistoryScreenProbeGather(
		GraphBuilder,
		View,
		ViewIndex,
		SceneTextures,
		FrameTemporaries,
		ScreenProbeGatherCommonParameters,
		UpsampleParameters,
		ScreenSpaceBentNormalParameters,
		bIsHistoryValid,
		DiffuseIndirect,
		LightIsMoving,
		BackfaceDiffuseIndirect,
		RoughSpecularIndirect,
		ComputePassFlags);

	FSSDSignalTextures DenoiserOutputs;
	DenoiserOutputs.Textures[0] = DiffuseIndirect;
	DenoiserOutputs.Textures[1] = bSupportBackfaceDiffuse ? BackfaceDiffuseIndirect : SystemTextures.Black;
	DenoiserOutputs.Textures[2] = RoughSpecularIndirect;

	if (GVarLumenScreenProbeGatherDebug.GetValueOnRenderThread() != 0
		&& !IsShaderFeatureDisabledForTarget(View.GetShaderPlatform(), UE::ShaderFeatureMask::DebugVisualize))
	{
		FScreenProbeGatherDebugCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FScreenProbeGatherDebugCS::FParameters>();
		PassParameters->RWSceneColor = GraphBuilder.CreateUAV(SceneTextures.Color.Target);
		PassParameters->ScreenProbeGatherCommonParameters = ScreenProbeGatherCommonParameters;
		PassParameters->ScreenProbeParameters = ScreenProbeParameters;
		PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
		PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
		PassParameters->VisualizeProbePlacement = GVarLumenScreenProbeGatherDebugProbePlacement.GetValueOnRenderThread();

		auto ComputeShader = View.ShaderMap->GetShader<FScreenProbeGatherDebugCS>();

		const FIntVector GroupCount = FComputeShaderUtils::GetGroupCount(View.ViewRect.Size(), FScreenProbeGatherDebugCS::GetGroupSize());

		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("ScreenProbeGatherDebug"),
			ComputeShader,
			PassParameters,
			GroupCount);
	}

	// Sample radiance caches for hair strands lighting. Only used wht radiance cache is enabled
	if (LumenScreenProbeGather::UseRadianceCache(View.GetShaderPlatform()) && HairStrands::HasViewHairStrandsData(View))
	{
		RenderHairStrandsLumenLighting(GraphBuilder, Scene, View);
	}

	return DenoiserOutputs;
}

void FDeferredShadingSceneRenderer::MarkLumenRadianceCacheForTranslucencyReflections(
	FRDGBuilder& GraphBuilder,
	const FSceneTextures& SceneTextures,
	FLumenSceneFrameTemporaries& FrameTemporaries)
{
	extern int32 GRadianceCacheUpdate;

	if (ViewFamily.EngineShowFlags.VisualizeLightCulling
		|| Lumen::GetFinalGatherMethod(ViewFamily, ShaderPlatform) != ELumenFinalGatherMethod::ScreenProbeGather
		|| !GLumenScreenProbeGather
		|| !LumenScreenProbeGather::UseRadianceCache(ShaderPlatform)
		|| !Lumen::UseLumenTranslucencyRadianceCacheReflections(ViewFamily)
		|| !GRadianceCacheUpdate)
	{
		return;
	}

	RDG_EVENT_SCOPE_STAT(GraphBuilder, LumenScreenProbeGather, "LumenScreenProbeGather");

	check(FrameTemporaries.ScreenProbeGatherRadianceCacheIndirectionTextures.IsEmpty());

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
	{
		FViewInfo& View = Views[ViewIndex];

		RDG_GPU_MASK_SCOPE(GraphBuilder, View.GPUMask);
		RDG_EVENT_SCOPE_CONDITIONAL(GraphBuilder, Views.Num() > 1, "View%d", ViewIndex);

		const FPerViewPipelineState& ViewPipelineState = GetViewPipelineState(View);
		FRDGTextureRef RadianceProbeIndirectionTexture = nullptr;

		if (ViewPipelineState.DiffuseIndirectMethod == EDiffuseIndirectMethod::Lumen)
		{
			RadianceProbeIndirectionTexture = LumenRadianceCache::MarkForTranslucencyReflections(GraphBuilder, View, *this, SceneTextures);
		}

		FrameTemporaries.ScreenProbeGatherRadianceCacheIndirectionTextures.Add(RadianceProbeIndirectionTexture);
	}
}
