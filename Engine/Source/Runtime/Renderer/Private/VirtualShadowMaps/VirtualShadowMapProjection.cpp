// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS
#undef UE_DISABLE_SHADER_REGISTRATION
#define UE_DISABLE_SHADER_REGISTRATION 1
#undef UE_DISABLE_SCENE_EXTENSION_REGISTRATION
#define UE_DISABLE_SCENE_EXTENSION_REGISTRATION 1
#endif
/*=============================================================================
	VirtualShadowMapProjection.cpp
=============================================================================*/

#include "VirtualShadowMapProjection.h"
#include "CoreMinimal.h"
#include "BasePassRendering.h"
#include "BlueNoise.h"
#include "CanvasTypes.h"
#include "CommonRenderResources.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HairStrands/HairStrandsData.h"
#include "HAL/IConsoleManager.h"
#include "LightSceneInfo.h"
#include "LightSceneProxy.h"
#include "Logging/LogMacros.h"
#include "Math/Color.h"
#include "PipelineStateCache.h"
#include "PixelShaderUtils.h"
#include "PostProcess/DiaphragmDOF.h"
#include "PSOPrecache.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphParameter.h"
#include "RenderGraphUtils.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "RHIResources.h"
#include "RHIStaticStates.h"
#include "SceneManagement.h"
#include "SceneRendering.h"
#include "SceneTextures.h"
#include "SceneTexturesConfig.h"
#include "SceneTypes.h"
#include "SceneView.h"
#include "Shader.h"
#include "ShaderParameterMacros.h"
#include "ShaderParameterStruct.h"
#include "ShaderParameterUtils.h"
#include "ShadowRendering.h"
#include "Stats/Stats.h"
#include "Substrate/Substrate.h"
#include "SystemTextures.h"
#include "UniformBuffer.h"
#include "VirtualShadowMaps/VirtualShadowMapArray.h"
#include "VirtualShadowMapCacheManager.h"
#include "VirtualShadowMaps/VirtualShadowMapClipmap.h"
#include "VirtualShadowMaps/VirtualShadowMapShaders.h"
#include "VirtualShadowMapVisualizationData.h"
#include "HAL/Platform.h"


#define MAX_TEST_PERMUTATION 0

static TAutoConsoleVariable<int32> CVarForcePerLightShadowMaskClear(
	TEXT( "r.Shadow.Virtual.ForcePerLightShadowMaskClear" ),
	0,
	TEXT( "For debugging purposes. When enabled, the shadow mask texture is cleared before the projection pass writes to it. Projection pass writes all relevant pixels, so clearing should be unnecessary." ),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarVSMTranslucentQuality(
	TEXT("r.Shadow.Virtual.TranslucentQuality"),
	0,
	TEXT("Quality of shadow for lit translucent surfaces. This will be applied on all translucent surfaces, and has high-performance impact.\n")
	TEXT("Set to 1 to enable the high-quality mode."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarSubsurfaceShadowMinSourceAngle(
	TEXT("r.Shadow.Virtual.SubsurfaceShadowMinSourceAngle"),
	5,
	TEXT("Minimum source angle (in degrees) used for shadow & transmittance of sub-surface materials with directional lights.\n")
	TEXT("To emulate light diffusion with sub-surface materials, VSM can increase the light source radius depending on the material opacity.\n")
	TEXT("The higher this value, the more diffuse the shadowing with these materials will appear."),
	ECVF_RenderThreadSafe
);

extern TAutoConsoleVariable<float> CVarMaxDOFResolutionBias;
extern bool GVirtualShadowMapPrefilteredDistantProjectEnable;

#if MAX_TEST_PERMUTATION > 0
static TAutoConsoleVariable<int32> CVarTestPermutation(
	TEXT( "r.Shadow.Virtual.ProjectionTestPermutation" ),
	0,
	TEXT( "Used for A/B testing projection shader changes. " ),
	ECVF_RenderThreadSafe
);
#endif

static TAutoConsoleVariable<int32> CVarVSMAsyncProjection(
	TEXT( "r.Shadow.Virtual.AsyncProjection" ),
	0,
	TEXT( "Run the virtual shadow map projection on the async compute queue" ),
	ECVF_RenderThreadSafe
);

int32 GVisualizeCachedPagesOnly = 0;
FAutoConsoleVariableRef CVarVisualizeCachedPagesOnly(
	TEXT("r.Shadow.Virtual.Visualize.ShowCachedPagesOnly"),
	GVisualizeCachedPagesOnly,
	TEXT("When true, shows the cached pages for all lights and hides uncached pages."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMProjectionResolutionScale(
	TEXT("r.Shadow.Virtual.ProjectionResolutionScale"),
	1.0f,
	TEXT("Resolution scale of shadow projection, clamped to [0.1, 1]. E.g. 0.5 = half resolution, 1 = full resolution (default).\n")
	TEXT("Below 1, the projection output is depth-aware upsampled when compositing. This is skipped when rendering at full resolution.\n")
	TEXT("Not applied to one pass projection, hair strands input, tiled projection or visualization."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarVSMProjectionMethodDirectional(
	TEXT("r.Shadow.Virtual.ProjectionMethodDirectional"),
	0,
	TEXT("Selects the soft-shadow algorithm used for directional light VSM projection.\n")
	TEXT("0 = SMRT (Shadow Map Ray Tracing, default): higher quality, slower.\n")
	TEXT("1 = SPCSS (Stochastic Percentage-Closer Soft Shadows): lower quality, faster. Applies to directional lights only."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSSharpening(
	TEXT("r.Shadow.Virtual.PCSS.Sharpening"),
	0.15f,
	TEXT("Sharpening strength. The PCF result is sharpened based on the average distance between occluder and receiver.\n")
	TEXT("  0.0  = no sharpening.\n")
	TEXT("  0.15 = moderate sharpening (default).\n")
	TEXT("  1.0  = strong sharpening over the full kernel radius."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSRadiusScale(
	TEXT("r.Shadow.Virtual.PCSS.RadiusScale"),
	300.0f,
	TEXT("World-space maximum penumbra distance as a multiple of light's radius.\n")
	TEXT("Default: 300\n"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSMinRadiusTexels(
	TEXT("r.Shadow.Virtual.PCSS.MinRadiusTexels"),
	2.0f,
	TEXT("Minimum PCSS kernel radius, in shadow-map texels.\n")
	TEXT("This guarantees the kernel always covers at least this many texels of the resolved clipmap level.\n")
	TEXT("This avoids aliasing due to shadowmap resolution or kernel radius instability.\n")
	TEXT("0 = disabled. Default: 2"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSMaxRadiusTexels(
	TEXT("r.Shadow.Virtual.PCSS.MaxRadiusTexels"),
	16.0f,
	TEXT("Maximum PCSS kernel radius, in shadow-map texels.\n")
	TEXT("This limits the penumbra size in addition to r.Shadow.Virtual.PCSS.RadiusScale.\n")
	TEXT("This avoids noise that occurs with large kernels due to bias issues or insufficient samples.\n")
	TEXT("The actual limit is twice this, as the max radius is blended between clipmap levels to avoid sharp transitions.\n")
	TEXT("Default: 16"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSBias(
	TEXT("r.Shadow.Virtual.PCSS.Bias"),
	0.0001f,
	TEXT("Adds a kernel-radius-proportional depth bias.\n")
	TEXT("Higher values reduce acne but cause peter-panning.\n")
	TEXT("Default: 0.0001"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarVSMPCSSSampleCountDirectional(
	TEXT("r.Shadow.Virtual.PCSS.SampleCountDirectional"),
	8,
	TEXT("Sample count for PCSS. Default: 8"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSLitEdgePull(
	TEXT("r.Shadow.Virtual.PCSS.LitEdgePull"),
	0.25f,
	TEXT("Pulls penumbra shadows that are nearly-lit towards lit.\n")
	TEXT("Reduces noise at the lit edge of penumbrae caused by few filter hits. Shadowed samples stay shadowed.\n")
	TEXT("0 = off, 1 = full. Default: 0.25"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarVSMPCSSBlockerConeBias(
	TEXT("r.Shadow.Virtual.PCSS.BlockerConeBias"),
	0.25f,
	TEXT("Blocker search bias that grows with the distance of the blocker sample from the receiver.\n")
	TEXT("This helps avoid false occluded blocker samples.\n")
	TEXT("Higher values mean more blocker samples rejected. 0 = off.\n")
	TEXT("Default: 0.25"),
	ECVF_RenderThreadSafe
);

BEGIN_SHADER_PARAMETER_STRUCT(FVirtualShadowMapPCSSParameters, )
	SHADER_PARAMETER(float, Sharpening)
	SHADER_PARAMETER(float, LitEdgePull)
	SHADER_PARAMETER(float, Bias)
	SHADER_PARAMETER(float, BlockerConeBias)
	SHADER_PARAMETER(float, MinRadiusTexels)
	SHADER_PARAMETER(float, MaxRadiusTexels)
	SHADER_PARAMETER(float, RadiusScale)
	SHADER_PARAMETER(uint32, SampleCount)
END_SHADER_PARAMETER_STRUCT()

// Whether directional lights project with PCSS instead of SMRT (r.Shadow.Virtual.ProjectionMethodDirectional)
static bool IsVirtualShadowMapPCSSDirectionalEnabled()
{
	return CVarVSMProjectionMethodDirectional.GetValueOnRenderThread() == 1;
}

static FVirtualShadowMapPCSSParameters GetVirtualShadowMapPCSSParameters()
{
	FVirtualShadowMapPCSSParameters Parameters;
	Parameters.Sharpening      = FMath::Max(CVarVSMPCSSSharpening.GetValueOnRenderThread(), 1e-10f);
	Parameters.LitEdgePull = FMath::Max(CVarVSMPCSSLitEdgePull.GetValueOnRenderThread(), 0.0f);
	Parameters.Bias            = CVarVSMPCSSBias.GetValueOnRenderThread();
	Parameters.BlockerConeBias  = FMath::Max(CVarVSMPCSSBlockerConeBias.GetValueOnRenderThread(), 0.0f);
	Parameters.MinRadiusTexels = CVarVSMPCSSMinRadiusTexels.GetValueOnRenderThread();
	Parameters.MaxRadiusTexels  = FMath::Max(CVarVSMPCSSMaxRadiusTexels.GetValueOnRenderThread(), 0.0f);
	Parameters.RadiusScale     = CVarVSMPCSSRadiusScale.GetValueOnRenderThread();
	Parameters.SampleCount     = uint32(FMath::Max(CVarVSMPCSSSampleCountDirectional.GetValueOnRenderThread(), 1));

	// A single sample means the blocker sample is used as the shadowfactor, so the cone bias would only cause light leaking.
	if (Parameters.SampleCount == 1)
	{
		Parameters.BlockerConeBias = 0.0f;
	}

	return Parameters;
}

// The tile size in pixels for VSM projection with tile list.
// Is also used as the workgroup size for the CS without tile list.
static constexpr int32 VSMProjectionWorkTileSize = 8;

static float GetProjectionResolutionScale(
	const FVirtualShadowMapArray& VirtualShadowMapArray,
	int32 ViewIndex,
	EVirtualShadowMapProjectionInputType InputType,
	const FTiledVSMProjection* TiledVSMProjection)
{
	if (InputType != EVirtualShadowMapProjectionInputType::GBuffer
		|| TiledVSMProjection != nullptr)
	{
		return 1.0f;
	}

#if VSM_ENABLE_VISUALIZATION
	// Visualization output is written per full resolution pixel
	if (ViewIndex < VirtualShadowMapArray.ViewDebugData.Num()
		&& VirtualShadowMapArray.ViewDebugData[ViewIndex].VisualizationOutput != nullptr)
	{
		return 1.0f;
	}
#endif

	return FMath::Clamp(CVarVSMProjectionResolutionScale.GetValueOnRenderThread(), 0.1f, 1.0f);
}

static FIntRect GetScaledProjectionRect(const FIntRect& ProjectionRect, float ResolutionScale)
{
	if (ResolutionScale >= 1.0f)
	{
		return ProjectionRect;
	}

	FIntRect ScaledRect(
		FIntPoint(FMath::FloorToInt32(float(ProjectionRect.Min.X) * ResolutionScale), FMath::FloorToInt32(float(ProjectionRect.Min.Y) * ResolutionScale)),
		FIntPoint(FMath::CeilToInt32(float(ProjectionRect.Max.X) * ResolutionScale), FMath::CeilToInt32(float(ProjectionRect.Max.Y) * ResolutionScale)));

	ScaledRect.Min = ScaledRect.Min.ComponentMin(ScaledRect.Max - FIntPoint(2, 2)).ComponentMax(FIntPoint::ZeroValue);
	return ScaledRect;
}

bool IsVSMTranslucentHighQualityEnabled()
{
	return CVarVSMTranslucentQuality.GetValueOnRenderThread() > 0;
}

const TCHAR* ToString(EVirtualShadowMapProjectionInputType In)
{
	switch (In)
	{
	case EVirtualShadowMapProjectionInputType::HairStrands: return TEXT("HairStrands");
	case EVirtualShadowMapProjectionInputType::GBuffer:     return Substrate::IsSubstrateEnabled() ? TEXT("Substrate") : TEXT("GBuffer");
	}
	return TEXT("Invalid");
}


class FVirtualShadowMapProjectionCS : public FVirtualShadowMapGlobalShader
{
	DECLARE_GLOBAL_SHADER(FVirtualShadowMapProjectionCS);
	SHADER_USE_PARAMETER_STRUCT(FVirtualShadowMapProjectionCS, FVirtualShadowMapGlobalShader)
	
	class FDirectionalLightDim			: SHADER_PERMUTATION_BOOL("DIRECTIONAL_LIGHT");
	class FOnePassProjectionDim			: SHADER_PERMUTATION_BOOL("ONE_PASS_PROJECTION");
	class FHairStrandsDim				: SHADER_PERMUTATION_BOOL("HAS_HAIR_STRANDS");
	class FVisualizeOutputDim			: SHADER_PERMUTATION_BOOL("VISUALIZE_OUTPUT");
	class FExtrapolateSlopeDim			: SHADER_PERMUTATION_BOOL("SMRT_EXTRAPOLATE_SLOPE");
	class FUseTileList					: SHADER_PERMUTATION_BOOL("USE_TILE_LIST");
	class FFirstPersonShadow			: SHADER_PERMUTATION_BOOL("FIRST_PERSON_SHADOW");
	class FPrefilteredDistantClipmap	: SHADER_PERMUTATION_BOOL("PREFILTERED_DISTANT_CLIPMAP");
	class FUbershader					: SHADER_PERMUTATION_BOOL("UBERSHADER");
	class FPCSSProjectionDim				: SHADER_PERMUTATION_BOOL("VIRTUAL_SHADOW_MAP_PCSS");
	
	// -1 means dynamic count
	class FSMRTStaticSampleCount	: SHADER_PERMUTATION_SPARSE_INT("SMRT_TEMPLATE_STATIC_SAMPLES_PER_RAY", -1, 2, 4);
	// Used for A/B testing a change that affects reg allocation, etc.
	class FTestDim					: SHADER_PERMUTATION_INT("TEST_PERMUTATION", MAX_TEST_PERMUTATION+1);

	using FPermutationDomain = TShaderPermutationDomain<
		FDirectionalLightDim,
		FOnePassProjectionDim,
		FHairStrandsDim,
		FVisualizeOutputDim,
		FExtrapolateSlopeDim,
		FUseTileList,
		FFirstPersonShadow,
		FPrefilteredDistantClipmap,
		FSMRTStaticSampleCount,
		FPCSSProjectionDim,
		FUbershader
#if MAX_TEST_PERMUTATION > 0
		, FTestDim
#endif
	>;

	static constexpr uint32 FlagCullBackfacingPixels      = 1u << 0;
	static constexpr uint32 FlagOnePassProjection         = 1u << 1;
	static constexpr uint32 FlagDirectWrite               = 1u << 2;
	static constexpr uint32 FlagModulateRGB               = 1u << 3;
	static constexpr uint32 FlagVisualizeOutput           = 1u << 4;
	static constexpr uint32 FlagVisualizeCachedPagesOnly  = 1u << 5;
	static constexpr uint32 FlagSMRTExtrapolateSlope      = 1u << 6;
	static constexpr uint32 FlagUseTileList               = 1u << 7;
	static constexpr uint32 FlagFirstPersonShadow         = 1u << 8;
	static constexpr uint32 FlagPrefilteredDistantClipmap = 1u << 9;
	static constexpr uint32 FlagPCSS                      = 1u << 10;
	static constexpr uint32 FlagScaledResolution          = 1u << 11;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FVirtualShadowMapSamplingParameters, SamplingParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FVSMProjectionDataUBParameters, ProjectionDataUBParameters)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FHairStrandsViewUniformParameters, HairStrands)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FVirtualVoxelParameters, HairStrandsVoxel)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSubstrateGlobalUniformParameters, Substrate)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT_REF(FBlueNoise, BlueNoise)
		SHADER_PARAMETER(FIntVector4, ProjectionRect)
		SHADER_PARAMETER(float, InvResolutionScale)
		SHADER_PARAMETER(float, SubsurfaceMinSourceRadius)
		SHADER_PARAMETER(uint32, InputType)
		SHADER_PARAMETER(uint32, Flags) // See Flag constants above
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer< FPhysicalPageMetaData >, PhysicalPageMetaData)
		SHADER_PARAMETER_STRUCT(FVirtualShadowMapPCSSParameters, PCSS)
		// One pass projection parameters
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FForwardLightUniformParameters, ForwardLightStruct)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutShadowMaskBits)
		// Pass per light parameters
		SHADER_PARAMETER_STRUCT(FLightShaderParameters, Light)
		SHADER_PARAMETER(int32, LightUniformVirtualShadowMapId)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutShadowFactor)
		// Direct write output (see FlagDirectWrite)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutDirectShadowMask)
		// First Person shadow parameters
		SHADER_PARAMETER(int32, FirstPersonVirtualShadowMapId)		
		// Visualization output
		SHADER_PARAMETER(int32, VisualizeModeId)
		SHADER_PARAMETER(int32, VisualizeVirtualShadowMapId)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutVisualize)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutVisualizationPackedDataA)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutVisualizationPackedDataB)
		// Optional tile list
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer, TileListData)
		RDG_BUFFER_ACCESS(IndirectDispatchArgs, ERHIAccess::IndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutStatsBuffer)
		// PrefilteredDistant
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float>, PrefilteredDistantPhysicalPagePool)
		// DoF
		SHADER_PARAMETER(float, DOFBiasStrength)
		SHADER_PARAMETER_STRUCT_INCLUDE(DiaphragmDOF::FDOFCocModelShaderParameters, CocModel)
		SHADER_PARAMETER(int32, SMRTSamplePerRay)
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment( const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment )
	{
		FVirtualShadowMapGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		FForwardLightingParameters::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

		FPermutationDomain PermutationVector(Parameters.PermutationId);
		// TODO: We may no longer need this with SM6 requirement, but shouldn't hurt
		OutEnvironment.CompilerFlags.Add(CFLAG_WaveOperations);

		OutEnvironment.CompilerFlags.Add(CFLAG_Wave32);
		if (FDataDrivenShaderPlatformInfo::GetSupportsRealTypes(Parameters.Platform) == ERHIFeatureSupport::RuntimeGuaranteed)
		{
			OutEnvironment.CompilerFlags.Add(CFLAG_AllowRealTypes);
		}

		OutEnvironment.SetDefine(TEXT("WORK_TILE_SIZE"), VSMProjectionWorkTileSize);

		OutEnvironment.SetDefine(TEXT("VSM_WITH_DOF_BIAS"), 1);

		OutEnvironment.SetDefine(TEXT("FLAG_CULL_BACKFACING_PIXELS"),      FlagCullBackfacingPixels);
		OutEnvironment.SetDefine(TEXT("FLAG_ONE_PASS_PROJECTION"),         FlagOnePassProjection);
		OutEnvironment.SetDefine(TEXT("FLAG_DIRECT_WRITE"),                FlagDirectWrite);
		OutEnvironment.SetDefine(TEXT("FLAG_MODULATE_RGB"),                FlagModulateRGB);
		OutEnvironment.SetDefine(TEXT("FLAG_VISUALIZE_OUTPUT"),            FlagVisualizeOutput);
		OutEnvironment.SetDefine(TEXT("FLAG_VISUALIZE_CACHED_PAGES_ONLY"), FlagVisualizeCachedPagesOnly);
		OutEnvironment.SetDefine(TEXT("FLAG_SMRT_EXTRAPOLATE_SLOPE"),      FlagSMRTExtrapolateSlope);
		OutEnvironment.SetDefine(TEXT("FLAG_USE_TILE_LIST"),               FlagUseTileList);
		OutEnvironment.SetDefine(TEXT("FLAG_FIRST_PERSON_SHADOW"),         FlagFirstPersonShadow);
		OutEnvironment.SetDefine(TEXT("FLAG_PREFILTERED_DISTANT_CLIPMAP"), FlagPrefilteredDistantClipmap);
		OutEnvironment.SetDefine(TEXT("FLAG_PCSS"),                        FlagPCSS);
		OutEnvironment.SetDefine(TEXT("FLAG_SCALED_RESOLUTION"),           FlagScaledResolution);

		const bool bUseProjectionDataUB = ShouldUseProjectionDataUB(Parameters.Platform, PermutationVector.Get<FOnePassProjectionDim>());
		OutEnvironment.SetDefine(FVSMProjectionDataUniformBuffer::ShaderPrecompilerFlag, bUseProjectionDataUB);
	}

	// The projection data UB holds a single contiguous range of VSMs (see FVSMProjectionDataUniformBuffer).
	// One-pass projection reads the VSMs of arbitrary local lights, and we may not be able to fit all of them in the uniform buffer.
	static bool ShouldUseProjectionDataUB(EShaderPlatform Platform, bool bOnePassProjection)
	{
		return FDataDrivenShaderPlatformInfo::GetSupportsUniformBufferObjects(Platform) && !bOnePassProjection;
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);

		if (PermutationVector.Get<FUbershader>())
		{
			if (!PermutationVector.Get<FPCSSProjectionDim>())
			{
				return false;
			}
			if (PermutationVector.Get<FOnePassProjectionDim>() &&
				PermutationVector.Get<FHairStrandsDim>() &&
				PermutationVector.Get<FVisualizeOutputDim>() &&
				PermutationVector.Get<FExtrapolateSlopeDim>() &&
				PermutationVector.Get<FUseTileList>() &&
				PermutationVector.Get<FFirstPersonShadow>() &&
				PermutationVector.Get<FPrefilteredDistantClipmap>() &&
				PermutationVector.Get<FSMRTStaticSampleCount>() == 4
				#if MAX_TEST_PERMUTATION > 0
				&& !PermutationVector.Get<FTestDim>(false)
				#endif
			)
			{
				return DoesPlatformSupportVirtualShadowMaps(Parameters.Platform);
			}
			else
			{
				return false;
			}
		}

		// Directional lights are always in separate passes as forward light data structure currently
		// only contains a single directional light.
		if( PermutationVector.Get< FDirectionalLightDim >() && PermutationVector.Get< FOnePassProjectionDim >() )
		{
			return false;
		}
		
		// Only need the first person permutation for directional lights.
		if( PermutationVector.Get< FFirstPersonShadow >() && !PermutationVector.Get< FDirectionalLightDim >() )
		{
			return false;
		}

		// PCSS is only implemented for directional lights.
		if( PermutationVector.Get< FPCSSProjectionDim >() && !PermutationVector.Get< FDirectionalLightDim >() )
		{
			return false;
		}
		
		// FOnePassProjectionDim is not used together with the tile list
		if( PermutationVector.Get< FUseTileList >() && PermutationVector.Get< FOnePassProjectionDim >() )
		{
			return false;
		}
		
		// Only need the far Prefiltered Distant Clipmap permutation for directional lights.
		if( PermutationVector.Get< FPrefilteredDistantClipmap >() && (!GVirtualShadowMapPrefilteredDistantProjectEnable || !PermutationVector.Get< FDirectionalLightDim >()) )
		{
			return false;
		}

		// PCSS doesn't use SMRT's slope extrapolation or static samples per ray. Must match RemapPermutation.
		if( PermutationVector.Get< FPCSSProjectionDim >() && (PermutationVector.Get< FExtrapolateSlopeDim >() || PermutationVector.Get< FSMRTStaticSampleCount >() != -1) )
		{
			return false;
		}

		// Strip HairStrands permutations when hair strands are disabled for this shader platform.
		if (PermutationVector.Get<FHairStrandsDim>() && !IsHairStrandsSupported(EHairStrandsShaderType::All, Parameters.Platform))
		{
			return false;
		}

		const bool bIsMobileTarget = IsAndroidPlatform(Parameters.Platform)
			|| IsMetalMobilePlatform(Parameters.Platform)
			|| IsMetalMobileSM5Platform(Parameters.Platform)
			|| IsMetalMobileSM6Platform(Parameters.Platform);

		// Strip debug visualization output permutations in cooked mobile builds (desktop cooked Dev/Test untouched).
		if (PermutationVector.Get<FVisualizeOutputDim>() && bIsMobileTarget && !EnumHasAllFlags(Parameters.Flags, EShaderPermutationFlags::HasEditorOnlyData))
		{
			return false;
		}

		// On mobile platforms (SM5/SM6/ES3.1), retain static unrolled SMRT sample counts 2 and 4 (plus dynamic -1)
		// for inner-loop UNROLL speed while still stripping rarer desktop static counts (e.g. 8).
		const int32 StaticSamples = PermutationVector.Get<FSMRTStaticSampleCount>();
		if (bIsMobileTarget && StaticSamples != -1 && StaticSamples != 2 && StaticSamples != 4)
		{
			return false;
		}

		return DoesPlatformSupportVirtualShadowMaps(Parameters.Platform);
	}

	static FPermutationDomain RemapPermutation(FPermutationDomain PermutationVector)
	{		
		if (PermutationVector.Get< FUbershader>())
		{
			// Actual permutation 
			// - FDirectionalLightDim
			PermutationVector.Set<FOnePassProjectionDim>(true);
			PermutationVector.Set<FHairStrandsDim>(true);
			PermutationVector.Set<FVisualizeOutputDim>(true);
			PermutationVector.Set<FExtrapolateSlopeDim>(true);
			PermutationVector.Set<FUseTileList>(true);
			PermutationVector.Set<FFirstPersonShadow>(true);
			PermutationVector.Set<FPrefilteredDistantClipmap>(true);
			PermutationVector.Set<FSMRTStaticSampleCount>(4);
			PermutationVector.Set<FPCSSProjectionDim>(true);
			#if MAX_TEST_PERMUTATION > 0
			PermutationVector.Set<FTestDim>(false);
			#endif
		}
		else if (PermutationVector.Get<FPCSSProjectionDim>())
		{
			// PCSS ignores these SMRT dims; collapse them to the single compiled variant.
			PermutationVector.Set<FExtrapolateSlopeDim>(false);
			PermutationVector.Set<FSMRTStaticSampleCount>(-1);
		}
		return PermutationVector;
	}

	static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (PermutationVector.Get<FVisualizeOutputDim>())
		{
			return EShaderPermutationPrecacheRequest::NotPrecached;
		}

		if (!PermutationVector.Get<FUbershader>())
		{
			return EShaderPermutationPrecacheRequest::NotPrecached;
		}

		return EShaderPermutationPrecacheRequest::Precached;
	}
};
IMPLEMENT_GLOBAL_SHADER(FVirtualShadowMapProjectionCS, "/Engine/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf", "VirtualShadowMapProjection", SF_Compute);

/**
 * Dedicated uniform buffer for VSM projection data.
 * On UBO-capable platforms we can use the constant cache (cbuffer) to get faster access to projection data.
* On non-UBO platforms, we don't use FVSMProjectionDataUB and we use the regular ByteAddressBuffer instead.
 */
BEGIN_GLOBAL_SHADER_PARAMETER_STRUCT(FVSMProjectionDataUB, )
	SHADER_PARAMETER_RDG_UNIFORM_BLOCK(uint4, Data, PLATFORM_MAX_UNIFORM_BUFFER_RANGE_VEC4)
END_GLOBAL_SHADER_PARAMETER_STRUCT()
IMPLEMENT_GLOBAL_SHADER_PARAMETER_STRUCT(FVSMProjectionDataUB, "ProjectionDataUB");

FVSMProjectionDataUniformBuffer FVSMProjectionDataUniformBuffer::Create(FRDGBuilder& GraphBuilder, int32 MaxNumVSMs)
{
	check(MaxNumVSMs <= int32(MaxSupportedNumVSMs));

	FRDGBufferDesc UBODesc = FRDGBufferDesc::CreateStructuredDesc(16u, MaxUBOSizeInFloat4s); // size required by SHADER_PARAMETER_RDG_UNIFORM_BLOCK
	UBODesc.Usage |= EBufferUsageFlags::UniformBuffer;

	FVSMProjectionDataUniformBuffer Result;
	Result.MaxNumVSMs = uint32(MaxNumVSMs);
	Result.Buffer = GraphBuilder.CreateBuffer(UBODesc, TEXT("VSM.ProjectionDataUBO"));
	Result.UniformBufferStruct = GraphBuilder.AllocParameters<FVSMProjectionDataUB>();
	Result.UniformBufferStruct->Data = GraphBuilder.CreateSRV(Result.Buffer, PF_R32G32B32A32_UINT);
	return Result;
}

class FVSMCopyProjectionDataCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVSMCopyProjectionDataCS);
	SHADER_USE_PARAMETER_STRUCT(FVSMCopyProjectionDataCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, SrcProjectionData)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, DstProjectionData)
		SHADER_PARAMETER(uint32, NumFloat4s)
		SHADER_PARAMETER(uint32, SrcByteOffset)
	END_SHADER_PARAMETER_STRUCT()

	// Only used to fill the projection data UB, see FVirtualShadowMapProjectionCS::ShouldUseProjectionDataUB
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportVirtualShadowMaps(Parameters.Platform)
			&& FDataDrivenShaderPlatformInfo::GetSupportsUniformBufferObjects(Parameters.Platform);
	}
};
IMPLEMENT_GLOBAL_SHADER(FVSMCopyProjectionDataCS, "/Engine/Private/VirtualShadowMaps/VirtualShadowMapCopyProjectionData.usf", "CopyProjectionDataCS", SF_Compute);

void FVSMProjectionDataUniformBuffer::CopyEntries(FRDGBuilder& GraphBuilder, const FGlobalShaderMap* ShaderMap, FRDGBufferRef ProjectionDataRDG, int32 BaseVSMId, int32 NumVSMs)
{
	check(BaseVSMId >= 0);
	check(NumVSMs >= 0 && uint32(NumVSMs) <= MaxNumVSMs);

	const uint32 NumFloat4s = Float4sPerEntry * NumVSMs;
	const uint32 SrcByteOffset = BaseVSMId * Float4sPerEntry * 16u;

	// copy Buffer[SrcByteOffset..] into UBO[0..]
	FVSMCopyProjectionDataCS::FParameters* CopyParams = GraphBuilder.AllocParameters<FVSMCopyProjectionDataCS::FParameters>();
	CopyParams->SrcProjectionData = GraphBuilder.CreateSRV(ProjectionDataRDG);
	CopyParams->DstProjectionData = GraphBuilder.CreateUAV(Buffer);
	CopyParams->NumFloat4s = NumFloat4s;
	CopyParams->SrcByteOffset = SrcByteOffset;

	TShaderMapRef<FVSMCopyProjectionDataCS> CopyShader(ShaderMap);
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("VSM CopyProjectionData(Base:%d Num:%d)", BaseVSMId, NumVSMs),
		CopyShader,
		CopyParams,
		FIntVector(FMath::DivideAndRoundUp(NumFloat4s, 64u), 1, 1)
	);

	CurrentBaseId = BaseVSMId;
	CurrentNumVSMs = NumVSMs;
}

FVSMProjectionDataUBParameters FVSMProjectionDataUniformBuffer::GetParameters(FRDGBuilder& GraphBuilder) const
{
	check(CurrentBaseId != INDEX_NONE);

	FVSMProjectionDataUBParameters Parameters {};
	Parameters.ProjectionDataUB = GraphBuilder.CreateUniformBuffer(UniformBufferStruct);
	Parameters.ProjectionDataUBBaseId = CurrentBaseId;
	Parameters.ProjectionDataUBNumEntries = CurrentNumVSMs;
	return Parameters;
}

// Dispatches the VSM projection compute shader. The output is written to one of two textures:
//  - IntermediateVSMMask: receives OutShadowFactor (per-light path) or OutShadowMaskBits (one-pass path).
//  - FinalShadowMask: receives the encoded shadow directly (DirectWrite path, directional lights only).
// Returns true if DirectWrite was used (output in FinalShadowMask, no composite needed).
// Returns false if the standard path was used (output in IntermediateVSMMask, caller must composite).
static bool RenderVirtualShadowMapProjectionCommon(
	FRDGBuilder& GraphBuilder,
	const FMinimalSceneTextures& SceneTextures,
	const FViewInfo& View, int32 ViewIndex,
	FVirtualShadowMapArray& VirtualShadowMapArray,
	const FIntRect ProjectionRect,
	EVirtualShadowMapProjectionInputType InputType,
	FRDGTextureRef IntermediateVSMMask,
	const FLightSceneProxy* LightProxy,
	int32 VirtualShadowMapId,
	FTiledVSMProjection* TiledVSMProjection,
	int32 FirstPersonVirtualShadowMapId,
	bool bPrefilteredDistantClipmap,
	int32 NumVirtualShadowMaps = 0, // Consecutive VSMs read by the pass starting at VirtualShadowMapId: clipmap levels (including first-person), cube faces or spot partitions
	float ResolutionScale = 1.0f,
	bool bDirectWrite = false,
	bool bModulateRGB = false,
	FRDGTextureRef FinalShadowMask = nullptr)
{
	check(GRHISupportsWaveOperations);

	const bool bUseTileList = TiledVSMProjection != nullptr;
	check(!bUseTileList || TiledVSMProjection->TileSize == VSMProjectionWorkTileSize);
	const bool bScaledResolution = ResolutionScale < 1.0f;
	check(!bScaledResolution || (!bUseTileList && LightProxy != nullptr));

	// Use hair strands data (i.e., hair voxel tracing) only for Gbuffer input for casting hair shadow onto opaque geometry.
	const bool bHasHairStrandsData = HairStrands::HasViewHairStrandsData(View);

	FVirtualShadowMapProjectionCS::FParameters* PassParameters = GraphBuilder.AllocParameters< FVirtualShadowMapProjectionCS::FParameters >();
	PassParameters->SamplingParameters = VirtualShadowMapArray.GetSamplingParameters(GraphBuilder, ViewIndex);
	PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
	PassParameters->View = View.ViewUniformBuffer;
	const FIntRect OutputRect = GetScaledProjectionRect(ProjectionRect, ResolutionScale);
	PassParameters->ProjectionRect = FIntVector4(OutputRect.Min.X, OutputRect.Min.Y, OutputRect.Max.X, OutputRect.Max.Y);
	PassParameters->InvResolutionScale = 1.0f / ResolutionScale;
	PassParameters->SubsurfaceMinSourceRadius = FMath::Sin(0.5f * FMath::DegreesToRadians(CVarSubsurfaceShadowMinSourceAngle.GetValueOnRenderThread()));
	PassParameters->InputType = uint32(InputType);
	uint32 Flags = 0;
	Flags |= VirtualShadowMapArray.ShouldCullBackfacingPixels() ? FVirtualShadowMapProjectionCS::FlagCullBackfacingPixels : 0u;
	PassParameters->Substrate = Substrate::BindSubstrateGlobalUniformParameters(View);
	if (bUseTileList)
	{
		PassParameters->TileListData = TiledVSMProjection->TileListDataBufferSRV;
		PassParameters->IndirectDispatchArgs = TiledVSMProjection->DispatchIndirectParametersBuffer;
	}
	if (bHasHairStrandsData)
	{
		PassParameters->HairStrands = HairStrands::BindHairStrandsViewUniformParameters(View);
		PassParameters->HairStrandsVoxel = HairStrands::BindHairStrandsVoxelUniformParameters(View);
	}

	FBlueNoise BlueNoise = GetBlueNoiseGlobalParameters();
	PassParameters->BlueNoise = CreateUniformBufferImmediate(BlueNoise, EUniformBufferUsage::UniformBuffer_SingleDraw);
	PassParameters->FirstPersonVirtualShadowMapId = FirstPersonVirtualShadowMapId;
	bool bHasFirstPersonShadow = FirstPersonVirtualShadowMapId != INDEX_NONE;

	bool bDirectionalLight = false;
	bool bOnePassProjection = LightProxy == nullptr;
	PassParameters->ForwardLightStruct = View.ForwardLightingResources.ForwardLightUniformBuffer;
	if (!bOnePassProjection)
	{
		// Pass per light
		bDirectionalLight = LightProxy->GetLightType() == LightType_Directional;
		FLightRenderParameters LightParameters;
		LightProxy->GetLightShaderParameters(LightParameters);
		LightParameters.MakeShaderParameters(View.ViewMatrices, View.GetLastEyeAdaptationExposure(), PassParameters->Light);
		PassParameters->LightUniformVirtualShadowMapId = VirtualShadowMapId;
	}

	DiaphragmDOF::FPhysicalCocModel CocModel;
	CocModel.Compile(View);
	DiaphragmDOF::SetCocModelParameters(GraphBuilder, &PassParameters->CocModel, CocModel, View.ViewRect.Size().X);
	PassParameters->DOFBiasStrength = FMath::Max(0.0f, DiaphragmDOF::IsEnabled(View) ? CVarMaxDOFResolutionBias.GetValueOnRenderThread() : 0.0f);
 	
	PassParameters->PhysicalPageMetaData = GraphBuilder.CreateSRV( VirtualShadowMapArray.PhysicalPageMetaDataRDG );

	bool bDebugOutput = false;
#if VSM_ENABLE_VISUALIZATION
	const bool bHasDebugData = ViewIndex < VirtualShadowMapArray.ViewDebugData.Num()
		&& VirtualShadowMapArray.ViewDebugData[ViewIndex].VisualizationOutput != nullptr;
	if (bHasDebugData && InputType == EVirtualShadowMapProjectionInputType::GBuffer)
	{
		const FVirtualShadowMapVisualizationData& VisualizationData = GetVirtualShadowMapVisualizationData();
		const FVirtualShadowMapArray::FViewVSMDebugData& Debug = VirtualShadowMapArray.ViewDebugData[ViewIndex];

		int VisualizeVirtualShadowMapId = Debug.VisualizeLight.GetVirtualShadowMapId();

		bDebugOutput = true;
		PassParameters->VisualizeModeId = VisualizationData.GetActiveModeID();
		Flags |= GVisualizeCachedPagesOnly ? FVirtualShadowMapProjectionCS::FlagVisualizeCachedPagesOnly : 0u;
		PassParameters->VisualizeVirtualShadowMapId = VisualizeVirtualShadowMapId;

		if (VSMVisualizeModeNeedsPostPass(VisualizationData.GetActiveModeID()) && Debug.PackedDataA && Debug.PackedDataB)
		{
			PassParameters->OutVisualizationPackedDataA = GraphBuilder.CreateUAV(Debug.PackedDataA);
			PassParameters->OutVisualizationPackedDataB = GraphBuilder.CreateUAV(Debug.PackedDataB);
		}
		else
		{
			// Bind dummy UAVs so shader parameter validation passes when not in overview mode
			FRDGTextureDesc DummyDesc = FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_R32G32B32A32_UINT, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV);
			FRDGTextureRef DummyUintVec4 = GraphBuilder.CreateTexture(DummyDesc, TEXT("Shadow.Virtual.DummyVisualizeIntermediate"));
			PassParameters->OutVisualizationPackedDataA = GraphBuilder.CreateUAV(DummyUintVec4);
			PassParameters->OutVisualizationPackedDataB = GraphBuilder.CreateUAV(DummyUintVec4);
		}

		PassParameters->OutVisualize = GraphBuilder.CreateUAV(Debug.VisualizationOutput);
	}
#endif

	PassParameters->OutStatsBuffer = VirtualShadowMapArray.StatsBufferUAV;
	PassParameters->PrefilteredDistantPhysicalPagePool = VirtualShadowMapArray.PrefilteredDistantPhysicalPagePoolMergedRDG;

	const bool bUseProjectionDataUB = FVirtualShadowMapProjectionCS::ShouldUseProjectionDataUB(View.GetShaderPlatform(), bOnePassProjection);
	if (bUseProjectionDataUB)
	{
		check(VirtualShadowMapId >= 0 && NumVirtualShadowMaps > 0);
		FVSMProjectionDataUniformBuffer ProjectionDataUBO = FVSMProjectionDataUniformBuffer::Create(GraphBuilder, NumVirtualShadowMaps);
		ProjectionDataUBO.CopyEntries(GraphBuilder, View.ShaderMap, VirtualShadowMapArray.ProjectionDataRDG, VirtualShadowMapId, NumVirtualShadowMaps);
		PassParameters->ProjectionDataUBParameters = ProjectionDataUBO.GetParameters(GraphBuilder);
	}
	
	// If the requested samples per ray matches one of our static permutations, pick that one
	// Otherwise use the dynamic samples per ray permutation (-1).
	const int SamplesPerRay = (bDirectionalLight ? VirtualShadowMapArray.UniformParameters.SMRTSamplesPerRayDirectional : VirtualShadowMapArray.UniformParameters.SMRTSamplesPerRayLocal);
	const bool bIsMobileTarget = IsAndroidPlatform(View.GetShaderPlatform())
		|| IsMetalMobilePlatform(View.GetShaderPlatform())
		|| IsMetalMobileSM5Platform(View.GetShaderPlatform())
		|| IsMetalMobileSM6Platform(View.GetShaderPlatform());
	const int StaticSamplesPerRay = bIsMobileTarget
		? ((SamplesPerRay == 2 || SamplesPerRay == 4) ? SamplesPerRay : -1)
		: (UE::ShaderPermutationUtils::DoesDimensionContainValue<FVirtualShadowMapProjectionCS::FSMRTStaticSampleCount>(SamplesPerRay) ? SamplesPerRay : -1);
	const float ExtrapolateMaxSlope = (bDirectionalLight ? VirtualShadowMapArray.UniformParameters.SMRTExtrapolateMaxSlopeDirectional : VirtualShadowMapArray.UniformParameters.SMRTExtrapolateMaxSlopeLocal);
	const bool bSMRTExtrapolateSlope = ExtrapolateMaxSlope > 0.0f;
	// SMRT-only dims are collapsed for PCSS by RemapPermutation.
	const bool bPCSSProjection = bDirectionalLight && IsVirtualShadowMapPCSSDirectionalEnabled();
#if !WITH_EDITORONLY_DATA
	if (bIsMobileTarget)
	{
		bDebugOutput = false;
	}
#endif

	FVirtualShadowMapProjectionCS::FPermutationDomain PermutationVector;
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FDirectionalLightDim >( bDirectionalLight );
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FOnePassProjectionDim >( bOnePassProjection );
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FHairStrandsDim >( bHasHairStrandsData );
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FVisualizeOutputDim >( bDebugOutput );
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FExtrapolateSlopeDim >(bSMRTExtrapolateSlope);
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FUseTileList >(bUseTileList);
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FSMRTStaticSampleCount >(StaticSamplesPerRay);
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FPCSSProjectionDim >(bPCSSProjection);
	
	if (bHasFirstPersonShadow && !ensureMsgf(bDirectionalLight, TEXT("First person shadow can only be used with pass-per light direction shadow projection and will be disabled.")))
	{
		bHasFirstPersonShadow = false;
	}	
	if (bPrefilteredDistantClipmap && !ensureMsgf(bDirectionalLight, TEXT("Prefiltered Distant shadow can only be used with pass-per light directional shadow projection and will be disabled.")))
	{
		bPrefilteredDistantClipmap = false;
	}
	if (bPrefilteredDistantClipmap && !ensureMsgf(VirtualShadowMapArray.PrefilteredDistantPhysicalPagePoolMergedRDG != nullptr, TEXT("Prefiltered Distant page pool not allocated.")))
	{
		bPrefilteredDistantClipmap = false;
	}
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FFirstPersonShadow >(bHasFirstPersonShadow);
	PermutationVector.Set< FVirtualShadowMapProjectionCS::FPrefilteredDistantClipmap >(bPrefilteredDistantClipmap);
#if MAX_TEST_PERMUTATION > 0
	{
		int32 TestPermutation = FMath::Clamp(CVarTestPermutation.GetValueOnRenderThread(), 0, MAX_TEST_PERMUTATION);
		PermutationVector.Set< FVirtualShadowMapProjectionCS::FTestDim >( TestPermutation );
	}
#endif

	// Disable DirectWrite in unsupported configurations
	bDirectWrite = bDirectWrite
		&& FinalShadowMask != nullptr
		&& bDirectionalLight
		&& !bOnePassProjection
		&& !bUseTileList
		&& !bScaledResolution;

	if (bOnePassProjection)
	{
		// These are mutually exclusive in practice, enforce to cut down on permutations
		check(!bUseTileList);

		// One pass projection
		PassParameters->OutShadowMaskBits = GraphBuilder.CreateUAV(IntermediateVSMMask);
	}
	else
	{
		if (bDirectWrite)
		{
			PassParameters->OutDirectShadowMask = GraphBuilder.CreateUAV(FinalShadowMask);
		}
		else
		{
			PassParameters->OutShadowFactor = GraphBuilder.CreateUAV(IntermediateVSMMask);
		}
		Flags |= bModulateRGB ? FVirtualShadowMapProjectionCS::FlagModulateRGB : 0u;

		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutDirectShadowMask);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutShadowFactor);
	}

	PassParameters->SMRTSamplePerRay = StaticSamplesPerRay;
	Flags |= bOnePassProjection         ? FVirtualShadowMapProjectionCS::FlagOnePassProjection : 0u;
	Flags |= bDebugOutput               ? FVirtualShadowMapProjectionCS::FlagVisualizeOutput : 0u;
	Flags |= bSMRTExtrapolateSlope      ? FVirtualShadowMapProjectionCS::FlagSMRTExtrapolateSlope : 0u;
	Flags |= bUseTileList               ? FVirtualShadowMapProjectionCS::FlagUseTileList : 0u;
	Flags |= bHasFirstPersonShadow      ? FVirtualShadowMapProjectionCS::FlagFirstPersonShadow : 0u;
	Flags |= bPrefilteredDistantClipmap ? FVirtualShadowMapProjectionCS::FlagPrefilteredDistantClipmap : 0u;
	Flags |= bDirectWrite               ? FVirtualShadowMapProjectionCS::FlagDirectWrite : 0u;
	Flags |= bPCSSProjection            ? FVirtualShadowMapProjectionCS::FlagPCSS : 0u;
	Flags |= bScaledResolution          ? FVirtualShadowMapProjectionCS::FlagScaledResolution : 0u;
	PassParameters->Flags = Flags;
	
	PassParameters->PCSS = bPCSSProjection ? GetVirtualShadowMapPCSSParameters() : FVirtualShadowMapPCSSParameters();
	
	PermutationVector = FVirtualShadowMapProjectionCS::RemapPermutation(PermutationVector);
	auto ComputeShader = View.ShaderMap->GetShader< FVirtualShadowMapProjectionCS >( PermutationVector );

	// Ubershader default parameters and feature dynamic branching
	if (!PrecachePSO(FComputePipelineStateInitializer(ComputeShader.GetComputeShader())))
	{
		PermutationVector.Set< FVirtualShadowMapProjectionCS::FUbershader >(true);
		PermutationVector = FVirtualShadowMapProjectionCS::RemapPermutation(PermutationVector);
		ComputeShader = View.ShaderMap->GetShader< FVirtualShadowMapProjectionCS >( PermutationVector );

		// Ubershader default parameters and feature dynamic branching
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->PrefilteredDistantPhysicalPagePool);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutShadowMaskBits);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutShadowFactor);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutDirectShadowMask);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->TileListData);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->IndirectDispatchArgs);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutStatsBuffer);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutVisualize);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutVisualizationPackedDataA);
		GSystemTextures.SetDefaultIfNull(GraphBuilder, PassParameters->OutVisualizationPackedDataB);

		if (!bHasHairStrandsData)
		{
			PassParameters->HairStrands = HairStrands::CreateDefaultHairStrandsViewUniformBuffer(GraphBuilder);
			PassParameters->HairStrandsVoxel = HairStrands::CreateDefaultHairStrandsVoxelUniformBuffer(GraphBuilder);
		}
	}
	ClearUnusedGraphResources( ComputeShader, PassParameters );
	ValidateShaderParameters( ComputeShader, *PassParameters );

	const ERDGPassFlags ProjectionPassFlags = CVarVSMAsyncProjection.GetValueOnRenderThread() != 0 ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::Compute;
	const TCHAR* ProjectionMethodName = bPCSSProjection ? TEXT("PCSS") : TEXT("SMRT");

	if (bUseTileList)
	{
		GraphBuilder.AddPass(
			RDG_EVENT_NAME("VirtualShadowMapProjection(%s,Input:%s%s%s%s%s,TileList)",
				ProjectionMethodName,
				ToString(InputType),
				bDebugOutput ? TEXT(",Debug") : TEXT(""),
				bOnePassProjection ? TEXT(",OPP") : TEXT(""),
				bDirectWrite ? TEXT(",DirectWrite") : TEXT(""),
				bHasHairStrandsData ? TEXT(",Hair") : TEXT("")),
			PassParameters,
			ProjectionPassFlags,
			[PassParameters, ComputeShader](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				FComputeShaderUtils::DispatchIndirect(RHICmdList, ComputeShader, *PassParameters, PassParameters->IndirectDispatchArgs->GetIndirectRHICallBuffer(), 0);
			});
	}
	else
	{
		const FIntPoint GroupCount = FIntPoint::DivideAndRoundUp(OutputRect.Size(), VSMProjectionWorkTileSize);
		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("VirtualShadowMapProjection(%s,Input:%s%s%s%s%s%s)",
				ProjectionMethodName,
				ToString(InputType),
				bDebugOutput ? TEXT(",Debug") : TEXT(""),
				bOnePassProjection ? TEXT(",OPP") : TEXT(""),
				bDirectWrite ? TEXT(",DirectWrite") : TEXT(""),
				bHasHairStrandsData ? TEXT(",Hair") : TEXT(""),
				bScaledResolution ? TEXT(",Scaled") : TEXT("")),
			ProjectionPassFlags,
			ComputeShader,
			PassParameters,
			FIntVector(GroupCount.X, GroupCount.Y, 1)
		);
	}

	return bDirectWrite;
}

FRDGTextureRef CreateVirtualShadowMapMaskBits(
	FRDGBuilder& GraphBuilder,
	const FMinimalSceneTextures& SceneTextures,
	FVirtualShadowMapArray& VirtualShadowMapArray,
	const TCHAR* Name)
{
	const FRDGTextureDesc ShadowMaskDesc = FRDGTextureDesc::Create2D(
		SceneTextures.Config.Extent,
		VirtualShadowMapArray.GetPackedShadowMaskFormat(),
		FClearValueBinding::None,
		TexCreate_ShaderResource | TexCreate_UAV);

	return GraphBuilder.CreateTexture(ShadowMaskDesc, Name);
}

void RenderVirtualShadowMapProjectionOnePass(
	FRDGBuilder& GraphBuilder,
	const FMinimalSceneTextures& SceneTextures,
	const FViewInfo& View, int32 ViewIndex,
	FVirtualShadowMapArray& VirtualShadowMapArray,
	EVirtualShadowMapProjectionInputType InputType,
	FRDGTextureRef ShadowMaskBits)
{
	FIntRect ProjectionRect = View.ViewRect;

	RenderVirtualShadowMapProjectionCommon(
		GraphBuilder,
		SceneTextures,
		View, ViewIndex,
		VirtualShadowMapArray,
		ProjectionRect,
		InputType,
		ShadowMaskBits,
		nullptr,
		INDEX_NONE,
		nullptr,
		INDEX_NONE,
		false,
		0);
}

static FRDGTextureRef CreateShadowMaskTexture(FRDGBuilder& GraphBuilder, const FViewInfo& View, float ResolutionScale)
{
	const FLinearColor ClearColor(0.0f, 0.0f, 0.0f, 0.0f);

	const bool bScaledResolution = ResolutionScale < 1.0f;
	const FIntPoint Extent = bScaledResolution
		? FIntPoint(FMath::CeilToInt32(float(View.ViewRect.Max.X) * ResolutionScale), FMath::CeilToInt32(float(View.ViewRect.Max.Y) * ResolutionScale))
		: View.ViewRect.Max;

	FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(
		Extent,
		bScaledResolution ? PF_G16R16F : PF_G16R16,
		FClearValueBinding(ClearColor),
		TexCreate_ShaderResource | TexCreate_UAV);

	FRDGTextureRef Texture = GraphBuilder.CreateTexture(Desc, TEXT("Shadow.Virtual.ShadowMask"));

	// NOTE: Projection pass writes all relevant pixels, so should not need to clear here
	if (CVarForcePerLightShadowMaskClear.GetValueOnRenderThread() != 0)
	{
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Texture), ClearColor);
	}

	return Texture;
}

void RenderVirtualShadowMapProjection(
	FRDGBuilder& GraphBuilder,
	const FMinimalSceneTextures& SceneTextures,
	const FViewInfo& View, int32 ViewIndex,
	FVirtualShadowMapArray& VirtualShadowMapArray,
	const FIntRect ScissorRect,
	EVirtualShadowMapProjectionInputType InputType,
	const FLightSceneInfo& LightSceneInfo,
	int32 VirtualShadowMapId,
	int32 NumVirtualShadowMaps,
	FRDGTextureRef OutputShadowMaskTexture)
{
	const float ResolutionScale = GetProjectionResolutionScale(VirtualShadowMapArray, ViewIndex, InputType, nullptr);
	FRDGTextureRef VirtualShadowMaskTexture = CreateShadowMaskTexture(GraphBuilder, View, ResolutionScale);

	RenderVirtualShadowMapProjectionCommon(
		GraphBuilder,
		SceneTextures,
		View, ViewIndex,
		VirtualShadowMapArray,
		ScissorRect,
		InputType,
		VirtualShadowMaskTexture,
		LightSceneInfo.Proxy,
		VirtualShadowMapId,
		nullptr,
		INDEX_NONE,
		false,
		NumVirtualShadowMaps,
		ResolutionScale);

	CompositeVirtualShadowMapMask(
		GraphBuilder,
		View,
		ScissorRect,
		VirtualShadowMaskTexture,
		false,	// bDirectionalLight
		false, // bModulateRGB
		nullptr, //TiledVSMProjection
		OutputShadowMaskTexture,
		ResolutionScale,
		SceneTextures.Depth.Resolve);
}

void RenderVirtualShadowMapProjection(
	FRDGBuilder& GraphBuilder,
	const FMinimalSceneTextures& SceneTextures,
	const FViewInfo& View, int32 ViewIndex,
	FVirtualShadowMapArray& VirtualShadowMapArray,
	const FIntRect ScissorRect,
	EVirtualShadowMapProjectionInputType InputType,
	const TSharedPtr<FVirtualShadowMapClipmap>& Clipmap,
	bool bModulateRGB,
	FTiledVSMProjection* TiledVSMProjection,
	FRDGTextureRef OutputShadowMaskTexture,
	const TSharedPtr<FVirtualShadowMapClipmap>& FirstPersonClipmap,
	bool bDirectWrite)
{
	const float ResolutionScale = GetProjectionResolutionScale(VirtualShadowMapArray, ViewIndex, InputType, TiledVSMProjection);
	FRDGTextureRef VirtualShadowMaskTexture = CreateShadowMaskTexture(GraphBuilder, View, ResolutionScale);

	const int32 FirstPersonVirtualShadowMapId = FirstPersonClipmap.IsValid() ? FirstPersonClipmap->GetVirtualShadowMapId() : INDEX_NONE;
	int32 NumVirtualShadowMaps = Clipmap->GetLevelCount();
	if (FirstPersonVirtualShadowMapId != INDEX_NONE)
	{
		check(FirstPersonVirtualShadowMapId == Clipmap->GetVirtualShadowMapId() + Clipmap->GetLevelCount());
		NumVirtualShadowMaps += FirstPersonClipmap->GetLevelCount();
	}

	const bool bWroteDirectlyToFinalMask = RenderVirtualShadowMapProjectionCommon(
		GraphBuilder,
		SceneTextures,
		View, ViewIndex,
		VirtualShadowMapArray,		
		ScissorRect,
		InputType,
		VirtualShadowMaskTexture,
		Clipmap->GetLightSceneInfo().Proxy,
		Clipmap->GetVirtualShadowMapId(),
		TiledVSMProjection,
		FirstPersonVirtualShadowMapId,
		Clipmap->GetConfig().bHasPrefilteredDistant,
		NumVirtualShadowMaps,
		ResolutionScale,
		bDirectWrite, bModulateRGB,
		OutputShadowMaskTexture);

	if (!bWroteDirectlyToFinalMask)
	{
		CompositeVirtualShadowMapMask(
			GraphBuilder,
			View,
			ScissorRect,
			VirtualShadowMaskTexture,
			true,	// bDirectionalLight
			bModulateRGB,
			TiledVSMProjection,
			OutputShadowMaskTexture,
			ResolutionScale,
			SceneTextures.Depth.Resolve);
	}
}

class FVirtualShadowMapProjectionCompositeTileVS : public FVirtualShadowMapGlobalShader
{
	DECLARE_GLOBAL_SHADER(FVirtualShadowMapProjectionCompositeTileVS);
	SHADER_USE_PARAMETER_STRUCT(FVirtualShadowMapProjectionCompositeTileVS, FVirtualShadowMapGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, ViewUniformBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, TileListData)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportVirtualShadowMaps(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FVirtualShadowMapGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("WORK_TILE_SIZE"), VSMProjectionWorkTileSize);
	}
};
IMPLEMENT_GLOBAL_SHADER(FVirtualShadowMapProjectionCompositeTileVS, "/Engine/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf", "VirtualShadowMapCompositeTileVS", SF_Vertex);

// Composite denoised shadow projection mask onto the light's shadow mask
// Basically just a copy shader with a special blend mode
class FVirtualShadowMapProjectionCompositePS : public FVirtualShadowMapGlobalShader
{
	DECLARE_GLOBAL_SHADER(FVirtualShadowMapProjectionCompositePS);
	SHADER_USE_PARAMETER_STRUCT(FVirtualShadowMapProjectionCompositePS, FVirtualShadowMapGlobalShader);

	class FScaledResolutionUpsampleDim : SHADER_PERMUTATION_BOOL("SCALED_RESOLUTION_UPSAMPLE");
	using FPermutationDomain = TShaderPermutationDomain<FScaledResolutionUpsampleDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, InputShadowFactor)
		SHADER_PARAMETER(uint32, bModulateRGB)
		// Scaled resolution upsample
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float>, InputDepthTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, InputShadowFactorSampler)
		SHADER_PARAMETER(FVector2f, InputShadowFactorInvSize)
		SHADER_PARAMETER(FIntVector4, ScaledProjectionRect)
		SHADER_PARAMETER(float, ResolutionScale)
		SHADER_PARAMETER(float, InvResolutionScale)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportVirtualShadowMaps(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FVirtualShadowMapGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("WORK_TILE_SIZE"), VSMProjectionWorkTileSize);
	}
};
IMPLEMENT_GLOBAL_SHADER(FVirtualShadowMapProjectionCompositePS, "/Engine/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf", "VirtualShadowMapCompositePS", SF_Pixel);

BEGIN_SHADER_PARAMETER_STRUCT(FVirtualShadowMapProjectionCompositeTile, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FVirtualShadowMapProjectionCompositePS::FParameters, PS)
	SHADER_PARAMETER_STRUCT_INCLUDE(FVirtualShadowMapProjectionCompositeTileVS::FParameters, VS)
	RDG_BUFFER_ACCESS(IndirectDrawParameter, ERHIAccess::IndirectArgs)
END_SHADER_PARAMETER_STRUCT()

void CompositeVirtualShadowMapMask(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const FIntRect ScissorRect,
	const FRDGTextureRef Input,
	bool bDirectionalLight,
	bool bModulateRGB,
	FTiledVSMProjection* TiledVSMProjection,
	FRDGTextureRef OutputShadowMaskTexture,
	float ResolutionScale,
	FRDGTextureRef SceneDepthTexture)
{
	const bool bUseTileList = TiledVSMProjection != nullptr;
	check(!bUseTileList || TiledVSMProjection->TileSize == VSMProjectionWorkTileSize);

	const bool bScaledResolution = ResolutionScale < 1.0f;
	check(!bScaledResolution || (!bUseTileList && SceneDepthTexture != nullptr));

	FVirtualShadowMapProjectionCompositePS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FVirtualShadowMapProjectionCompositePS::FScaledResolutionUpsampleDim>(bScaledResolution);
	auto PixelShader = View.ShaderMap->GetShader<FVirtualShadowMapProjectionCompositePS>(PermutationVector);

	FRHIBlendState* BlendState;
	if (bModulateRGB)
	{
		// This has the shadow contribution modulate all the channels, e.g. used for water rendering to apply VSM on the main light RGB luminance for the updated depth buffer with water in it.
		BlendState = TStaticBlendState<CW_RGBA, BO_Add, BF_Zero, BF_SourceColor, BO_Add, BF_Zero, BF_One>::GetRHI();
	}
	else
	{
		BlendState = FProjectedShadowInfo::GetBlendStateForProjection(
			0,					// ShadowMapChannel
			bDirectionalLight,	// bIsWholeSceneDirectionalShadow,
			false,				// bUseFadePlane
			false,				// bProjectingForForwardShading, 
			false				// bMobileModulatedProjections
		);
	}

	if (bUseTileList)
	{
		FVirtualShadowMapProjectionCompositeTile* PassParameters = GraphBuilder.AllocParameters<FVirtualShadowMapProjectionCompositeTile>();
		PassParameters->VS.ViewUniformBuffer = View.ViewUniformBuffer;
		PassParameters->VS.TileListData = TiledVSMProjection->TileListDataBufferSRV;
		PassParameters->PS.InputShadowFactor = Input;
		PassParameters->PS.bModulateRGB = bModulateRGB;
		PassParameters->PS.RenderTargets[0] = FRenderTargetBinding(OutputShadowMaskTexture, ERenderTargetLoadAction::ELoad);
		PassParameters->IndirectDrawParameter = TiledVSMProjection->DrawIndirectParametersBuffer;

		auto VertexShader = View.ShaderMap->GetShader<FVirtualShadowMapProjectionCompositeTileVS>();

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("CompositeVirtualShadowMapMask(TileList)"),
			PassParameters,
			ERDGPassFlags::Raster,
			[BlendState, VertexShader, PixelShader, ScissorRect, PassParameters](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				RHICmdList.SetViewport(ScissorRect.Min.X, ScissorRect.Min.Y, 0.0f, ScissorRect.Max.X, ScissorRect.Max.Y, 1.0f);
				RHICmdList.SetScissorRect(true, ScissorRect.Min.X, ScissorRect.Min.Y, ScissorRect.Max.X, ScissorRect.Max.Y);

				FGraphicsPipelineStateInitializer GraphicsPSOInit;
				RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
				GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
				GraphicsPSOInit.BlendState = BlendState;
				GraphicsPSOInit.bDepthBounds = false;
				GraphicsPSOInit.PrimitiveType = GRHISupportsRectTopology ? PT_RectList : PT_TriangleList;
				GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GFilterVertexDeclaration.VertexDeclarationRHI;
				GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
				GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
				SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

				SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PassParameters->PS);
				SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), PassParameters->VS);

				RHICmdList.DrawPrimitiveIndirect(PassParameters->IndirectDrawParameter->GetIndirectRHICallBuffer(), 0);

				RHICmdList.SetScissorRect(false, 0, 0, 0, 0);
			});
	}
	else
	{
		FVirtualShadowMapProjectionCompositePS::FParameters* PassParameters = GraphBuilder.AllocParameters<FVirtualShadowMapProjectionCompositePS::FParameters>();
		PassParameters->InputShadowFactor = Input;
		PassParameters->bModulateRGB = bModulateRGB;
		if (bScaledResolution)
		{
			PassParameters->InputDepthTexture = SceneDepthTexture;
			PassParameters->InputShadowFactorSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			PassParameters->InputShadowFactorInvSize = FVector2f(1.0f / Input->Desc.Extent.X, 1.0f / Input->Desc.Extent.Y);
			const FIntRect ScaledRect = GetScaledProjectionRect(ScissorRect, ResolutionScale);
			PassParameters->ScaledProjectionRect = FIntVector4(ScaledRect.Min.X, ScaledRect.Min.Y, ScaledRect.Max.X, ScaledRect.Max.Y);
			PassParameters->ResolutionScale = ResolutionScale;
			PassParameters->InvResolutionScale = 1.0f / ResolutionScale;
		}
		PassParameters->RenderTargets[0] = FRenderTargetBinding(OutputShadowMaskTexture, ERenderTargetLoadAction::ELoad);

		ValidateShaderParameters(PixelShader, *PassParameters);

		FPixelShaderUtils::AddFullscreenPass(GraphBuilder,
			View.ShaderMap,
			RDG_EVENT_NAME("CompositeVirtualShadowMapMask"),
			PixelShader,
			PassParameters,
			ScissorRect,
			BlendState);
	}
}

class FVirtualShadowMapProjectionCompositeFromMaskBitsPS : public FVirtualShadowMapGlobalShader
{
	DECLARE_GLOBAL_SHADER(FVirtualShadowMapProjectionCompositeFromMaskBitsPS);
	SHADER_USE_PARAMETER_STRUCT(FVirtualShadowMapProjectionCompositeFromMaskBitsPS, FVirtualShadowMapGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FVirtualShadowMapSamplingParameters, SamplingParameters)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FForwardLightUniformParameters, ForwardLightStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<uint4>, ShadowMaskBits)
		SHADER_PARAMETER(FIntVector4, ProjectionRect)
		SHADER_PARAMETER(int32, CompositeVirtualShadowMapId)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportVirtualShadowMaps(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		// Required right now due to where the shader function lives, but not actually used
		FVirtualShadowMapGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		FForwardLightingParameters::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);
	}
};
IMPLEMENT_GLOBAL_SHADER(FVirtualShadowMapProjectionCompositeFromMaskBitsPS, "/Engine/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf", "VirtualShadowMapCompositeFromMaskBitsPS", SF_Pixel);

void CompositeVirtualShadowMapFromMaskBits(
	FRDGBuilder& GraphBuilder,
	const FMinimalSceneTextures& SceneTextures,
	const FViewInfo& View, int32 ViewIndex,
	const FIntRect ScissorRect,
	FVirtualShadowMapArray& VirtualShadowMapArray,
	EVirtualShadowMapProjectionInputType InputType,
	int32 VirtualShadowMapId,
	FRDGTextureRef ShadowMaskBits,
	FRDGTextureRef OutputShadowMaskTexture)
{
	FIntRect ProjectionRect = View.ViewRect;

	FVirtualShadowMapProjectionCompositeFromMaskBitsPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FVirtualShadowMapProjectionCompositeFromMaskBitsPS::FParameters>();
	PassParameters->SamplingParameters = VirtualShadowMapArray.GetSamplingParameters(GraphBuilder, ViewIndex);
	PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
	PassParameters->ForwardLightStruct = View.ForwardLightingResources.ForwardLightUniformBuffer;
	PassParameters->View = View.ViewUniformBuffer;
	PassParameters->ProjectionRect = FIntVector4(ProjectionRect.Min.X, ProjectionRect.Min.Y, ProjectionRect.Max.X, ProjectionRect.Max.Y);
	PassParameters->InputDepthTexture = SceneTextures.UniformBuffer->GetParameters()->SceneDepthTexture;
	if (InputType == EVirtualShadowMapProjectionInputType::HairStrands)
	{
		PassParameters->InputDepthTexture = View.HairStrandsViewData.VisibilityData.HairOnlyDepthTexture;
	}
	PassParameters->ShadowMaskBits = ShadowMaskBits;
	PassParameters->CompositeVirtualShadowMapId = VirtualShadowMapId;

	PassParameters->RenderTargets[0] = FRenderTargetBinding(OutputShadowMaskTexture, ERenderTargetLoadAction::ELoad);

	FRHIBlendState* BlendState = FProjectedShadowInfo::GetBlendStateForProjection(
		0,					// ShadowMapChannel
		false,				// bIsWholeSceneDirectionalShadow,
		false,				// bUseFadePlane
		false,				// bProjectingForForwardShading, 
		false				// bMobileModulatedProjections
	);

	auto PixelShader = View.ShaderMap->GetShader<FVirtualShadowMapProjectionCompositeFromMaskBitsPS>();
	ValidateShaderParameters(PixelShader, *PassParameters);
	FPixelShaderUtils::AddFullscreenPass(GraphBuilder,
		View.ShaderMap,
		RDG_EVENT_NAME("CompositeVirtualShadowMapFromMaskBits"),
		PixelShader,
		PassParameters,
		ProjectionRect,
		BlendState);
}


#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS
#undef UE_DISABLE_SHADER_REGISTRATION
#define UE_DISABLE_SHADER_REGISTRATION 0
#undef UE_DISABLE_SCENE_EXTENSION_REGISTRATION
#define UE_DISABLE_SCENE_EXTENSION_REGISTRATION 0
#endif
