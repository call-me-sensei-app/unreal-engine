// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PostProcess/PostProcessAmbientOcclusionMobile.h"
#include "CompositionLighting/PostProcessAmbientOcclusion.h"
#include "Containers/SparseArray.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "LogRenderer.h"
#include "PixelFormat.h"
#include "PixelShaderUtils.h"
#include "RenderGraphBuilder.h"
#include "RHIStaticStates.h"
#include "SceneExtensions.h"
#include "ScenePrivate.h"
#include "SceneRendering.h"
#include "SceneViewState.h"
#include "SceneTextures.h"
#include "ScreenPass.h"
#include "ShaderParameterStruct.h"
#include "SystemTextures.h"
#include "Templates/UniquePtr.h"

static TAutoConsoleVariable<float> CVarMobileGTAOBilateralDepthTolerance(
	TEXT("r.Mobile.GTAO.BilateralDepthTolerance"),
	0.1f,
	TEXT("Advanced: relative depth difference at which the half-res filter stops blending a neighbour"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileGTAOTaps(
	TEXT("r.Mobile.GTAO.Taps"),
	-1,
	TEXT("Advanced: horizon taps per slice side, 3 or 4. -1: from the quality preset (default)"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileGTAOBitmask(
	TEXT("r.Mobile.GTAO.Bitmask"),
	-1,
	TEXT("Advanced: 1 uses the visibility bitmask, fewer leaks behind thin occluders at a higher cost. 0: off. -1: from the quality preset (default)"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOBitmaskFadePixels(
	TEXT("r.Mobile.GTAO.BitmaskFadePixels"),
	48.0f,
	TEXT("Advanced: with the bitmask, fades taps near the radius edge when the on-screen radius is small (fully below this many pixels, none above twice it),\n")
	TEXT("so distant occluders don't pop as the camera moves. 0: no fade"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileGTAOHalfPrecisionFilter(
	TEXT("r.Mobile.GTAO.HalfPrecisionFilter"),
	-1,
	TEXT("Advanced: 1 runs the half-res filter in fp16, 0 in fp32, which is slightly more stable on some GPUs. -1: from the quality preset (default)"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileGTAOTemporal(
	TEXT("r.Mobile.GTAO.Temporal"),
	-1,
	TEXT("Advanced: 1 blends a reprojected history, so a still camera averages all 16 noise directions. 0: off. -1: from the quality preset (default)"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOTemporalBlendWeight(
	TEXT("r.Mobile.GTAO.Temporal.BlendWeight"),
	0.1f,
	TEXT("Advanced: weight of the new frame while the camera moves (0.05 to 1). A still camera lowers it to 1/32"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOTemporalDepthTolerance(
	TEXT("r.Mobile.GTAO.Temporal.DepthTolerance"),
	0.05f,
	TEXT("Advanced: relative depth difference above which history is treated as disoccluded"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOTemporalVelocityRejectionStart(
	TEXT("r.Mobile.GTAO.Temporal.VelocityRejectionStart"),
	0.5f,
	TEXT("Advanced: motion in half-res texels where the new-frame weight starts rising towards 1"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOTemporalVelocityRejectionEnd(
	TEXT("r.Mobile.GTAO.Temporal.VelocityRejectionEnd"),
	2.0f,
	TEXT("Advanced: motion in half-res texels where the new-frame weight reaches 1"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileGTAOUpsampleFastPath(
	TEXT("r.Mobile.GTAO.UpsampleFastPath"),
	1,
	TEXT("Advanced: 1 gives pixels without a depth edge one bilinear sample (default). 0 uses the bilateral upsample everywhere, which is more accurate on thin foreground"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOMaxScreenRadius(
	TEXT("r.Mobile.GTAO.MaxScreenRadius"),
	0.0f,
	TEXT("Advanced: largest on-screen AO radius as a fraction of the view height, at least 8 pixels. 0: fixed 256-pixel cap (default).\n")
	TEXT("The world radius is r.GTAO.FalloffEnd"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMobileGTAOPowerScale(
	TEXT("r.Mobile.GTAO.PowerScale"),
	1.0f,
	TEXT("Multiplies the post-process AO Power for mobile GTAO only. 1: unchanged (default), above 1 darker, below 1 lighter"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

namespace MobileGTAO
{
	/** Screen-space radius cap in full-res pixels when r.Mobile.GTAO.MaxScreenRadius is 0 */
	constexpr float DefaultMaxScreenRadiusPixels = 256.0f;
	/** Smallest cap: MobileGTAO.usf spaces taps at least 2 full-res pixels apart, so 4 taps reach 8 pixels whatever the cap */
	constexpr float MinScreenRadiusPixels = 8.0f;
	/** Fade distance limit, below the R16F depth limit (64992) at which the shader drops AO */
	constexpr float MaxFadeDistance = 64000.0f;
	/** Accumulated frames while the camera is still; MobileGTAO.usf floors the new-frame weight at the same 1/32 */
	constexpr float MaxStillAccumulation = 32.0f;
	/** Frames in one held still cycle, the 4x4 noise tile's offset count; MobileGTAO.usf's STILL_CYCLE_LAST_PHASE is one less */
	constexpr uint32 StillCycleLength = 16;

	static FIntRect GetHalfViewRect(const FIntRect& ViewRect)
	{
		return FIntRect(FIntPoint::DivideAndRoundUp(ViewRect.Min, 2), FIntPoint::DivideAndRoundUp(ViewRect.Max, 2));
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FCommonParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneDepthTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, PointClampSampler)
		SHADER_PARAMETER(FVector4f, GTAOParams0)
		SHADER_PARAMETER(FVector4f, GTAOParams1)
		SHADER_PARAMETER(FVector4f, HalfDepthUVScaleAndTexelSize)
		SHADER_PARAMETER(float, BilateralDepthTolerance)
		SHADER_PARAMETER(FIntPoint, HalfViewMin)
		SHADER_PARAMETER(FIntPoint, HalfViewMax)
		SHADER_PARAMETER(FVector4f, ViewBufferUVMinMax)
	END_SHADER_PARAMETER_STRUCT()

	struct FSettings
	{
		int32 Taps = 3;
		bool bBitmask = false;
		bool bHalfPrecisionFilter = true;
		bool bTemporal = true;
	};

	// The bitmask only pays off at 4 taps and is register heavy, so it starts at High; every preset filters in fp16 for occupancy
	static const FSettings GQualityPresets[] =
	{
		/* 0 Low    */ { 3, false, true, true },
		/* 1 Medium */ { 4, false, true, true },
		/* 2 High   */ { 4, true, true, true },
	};

	/** The preset follows the AO quality as SSAO's shader level does (PPV quality clamped by r.AmbientOcclusionMaxQuality): up to 55 Low, up to 75 Medium, above High */
	static FSettings GetSettings(const FViewInfo& View)
	{
		const float QualityPercent = FSSAOHelper::GetAmbientOcclusionQualityRT(View);
		const int32 Preset = (QualityPercent > 75.0f) ? 2 : (QualityPercent > 55.0f) ? 1 : 0;
		FSettings Settings = GQualityPresets[Preset];
		// Advanced overrides, -1 keeps the preset value
		const int32 Taps = CVarMobileGTAOTaps.GetValueOnRenderThread();
		const int32 Bitmask = CVarMobileGTAOBitmask.GetValueOnRenderThread();
		const int32 HalfPrecisionFilter = CVarMobileGTAOHalfPrecisionFilter.GetValueOnRenderThread();
		const int32 Temporal = CVarMobileGTAOTemporal.GetValueOnRenderThread();
		if (Taps >= 0)
		{
			Settings.Taps = FMath::Clamp(Taps, 3, 4);
		}
		if (Bitmask >= 0)
		{
			Settings.bBitmask = Bitmask != 0;
		}
		if (HalfPrecisionFilter >= 0)
		{
			Settings.bHalfPrecisionFilter = HalfPrecisionFilter != 0;
		}
		if (Temporal >= 0)
		{
			Settings.bTemporal = Temporal != 0;
		}
		return Settings;
	}

	/** Shares desktop GTAO's r.GTAO.FalloffEnd, which is file-static in the desktop renderer, so it's looked up by name */
	static float GetWorldRadius()
	{
		static const TConsoleVariableData<float>* const CVarFalloffEnd = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.GTAO.FalloffEnd"));
		return FMath::Max(CVarFalloffEnd ? CVarFalloffEnd->GetValueOnRenderThread() : 200.0f, 1.0f);
	}

	static float GetMaxScreenRadiusHeightFraction()
	{
		return FMath::Clamp(CVarMobileGTAOMaxScreenRadius.GetValueOnRenderThread(), 0.0f, 1.0f);
	}

	static float GetMaxScreenRadiusPixels(const FIntRect& ViewRect)
	{
		const float HeightFraction = GetMaxScreenRadiusHeightFraction();
		return HeightFraction > 0.0f ? FMath::Max(HeightFraction * float(ViewRect.Height()), MinScreenRadiusPixels) : DefaultMaxScreenRadiusPixels;
	}

	/** Upper bound from the fp16 filter: 1 / (sky depth * tolerance) turns subnormal for tolerances >= 0.252 */
	static float GetBilateralDepthTolerance()
	{
		return FMath::Clamp(CVarMobileGTAOBilateralDepthTolerance.GetValueOnRenderThread(), 0.001f, 0.25f);
	}

	/** Fade distance and radius as the passes use them: the shader drops AO at the R16F depth limit (64992), so the fade ends before it */
	static FVector2f GetFadeDistanceAndRadius(const FFinalPostProcessSettings& PostProcess)
	{
		return FVector2f(FMath::Min(PostProcess.AmbientOcclusionFadeDistance, MaxFadeDistance), FMath::Max(1.0f, PostProcess.AmbientOcclusionFadeRadius));
	}

	/** Even, so the quarter-res depth is exactly half of it */
	static FIntPoint GetHalfExtent(const FIntPoint& BufferExtent)
	{
		return FIntPoint::DivideAndRoundUp(BufferExtent, 4) * 2;
	}
}

class FMobileGTAOShader : public FGlobalShader
{
public:
	FMobileGTAOShader() = default;
	FMobileGTAOShader(const ShaderMetaType::CompiledShaderInitializerType& Initializer)
		: FGlobalShader(Initializer)
	{}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsMobilePlatform(Parameters.Platform);
	}

	/** Keeps half as fp16 under r.Mobile.FloatPrecisionMode=2: the kernels are built for fp16 and fp32 costs them occupancy */
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.FullPrecisionInPS = false;
	}
};

class FMobileGTAODownsampleDepthPS : public FMobileGTAOShader
{
	DECLARE_GLOBAL_SHADER(FMobileGTAODownsampleDepthPS);
	SHADER_USE_PARAMETER_STRUCT(FMobileGTAODownsampleDepthPS, FMobileGTAOShader);

	class FQuarterRes : SHADER_PERMUTATION_BOOL("DOWNSAMPLE_QUARTER_RES");
	using FPermutationDomain = TShaderPermutationDomain<FQuarterRes>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(MobileGTAO::FCommonParameters, Common)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		// fp32 only (linear depth), so it keeps the project's float precision flags
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("DOWNSAMPLE_DEPTH_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMobileGTAODownsampleDepthPS, "/Engine/Private/MobileGTAO.usf", "DownsampleDepthPS", SF_Pixel);

class FMobileGTAOHorizonPS : public FMobileGTAOShader
{
	DECLARE_GLOBAL_SHADER(FMobileGTAOHorizonPS);
	SHADER_USE_PARAMETER_STRUCT(FMobileGTAOHorizonPS, FMobileGTAOShader);

	class FTaps : SHADER_PERMUTATION_RANGE_INT("MOBILE_GTAO_TAPS", 3, 2);
	class FBitmask : SHADER_PERMUTATION_BOOL("MOBILE_GTAO_BITMASK");
	using FPermutationDomain = TShaderPermutationDomain<FTaps, FBitmask>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(MobileGTAO::FCommonParameters, Common)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, QuarterDepthTexture)
		SHADER_PARAMETER(FVector2f, BitmaskFadeScaleBias)
		SHADER_PARAMETER(FIntPoint, NoiseShift)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FMobileGTAOShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HORIZON_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMobileGTAOHorizonPS, "/Engine/Private/MobileGTAO.usf", "HorizonPS", SF_Pixel);

class FMobileGTAOFilterPS : public FMobileGTAOShader
{
	DECLARE_GLOBAL_SHADER(FMobileGTAOFilterPS);
	SHADER_USE_PARAMETER_STRUCT(FMobileGTAOFilterPS, FMobileGTAOShader);

	class FHalfPrecision : SHADER_PERMUTATION_BOOL("MOBILE_GTAO_HALF_PRECISION");
	class FTemporal : SHADER_PERMUTATION_BOOL("MOBILE_GTAO_TEMPORAL");
	using FPermutationDomain = TShaderPermutationDomain<FHalfPrecision, FTemporal>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(MobileGTAO::FCommonParameters, Common)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, AOTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryAOTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryDepthTexture)
		SHADER_PARAMETER(FVector4f, TemporalReprojX)
		SHADER_PARAMETER(FVector4f, TemporalReprojY)
		SHADER_PARAMETER(FVector4f, TemporalReprojC)
		SHADER_PARAMETER(FVector4f, TemporalParams)
		SHADER_PARAMETER(FVector4f, TemporalHistoryMinMax)
		SHADER_PARAMETER(FVector4f, TemporalMotion)
		SHADER_PARAMETER(FVector2f, TemporalJitterDelta)
		SHADER_PARAMETER(FVector4f, TemporalHistoryToCurrent)
		SHADER_PARAMETER(FVector4f, TemporalChangeParams)
		SHADER_PARAMETER(FUintVector4, StillCycleParams)
		SHADER_PARAMETER(FVector2f, StillCycleRcp)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		// Not the FMobileGTAOShader base: only the fp16 permutation drops the forced full precision
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("FILTER_PASS"), 1);
		if (FPermutationDomain(Parameters.PermutationId).Get<FHalfPrecision>())
		{
			// fp32 costs occupancy here; R16F / R8 inputs lose little in fp16
			OutEnvironment.FullPrecisionInPS = false;
		}
		else
		{
			// The project default is only full precision with r.Mobile.FloatPrecisionMode 2
			OutEnvironment.FullPrecisionInPS = true;
		}
	}
};
IMPLEMENT_GLOBAL_SHADER(FMobileGTAOFilterPS, "/Engine/Private/MobileGTAO.usf", "FilterPS", SF_Pixel);

class FMobileGTAOUpsamplePS : public FMobileGTAOShader
{
	DECLARE_GLOBAL_SHADER(FMobileGTAOUpsamplePS);
	SHADER_USE_PARAMETER_STRUCT(FMobileGTAOUpsamplePS, FMobileGTAOShader);

	class FFastPath : SHADER_PERMUTATION_BOOL("MOBILE_GTAO_UPSAMPLE_FAST_PATH");
	class FPow : SHADER_PERMUTATION_BOOL("MOBILE_GTAO_UPSAMPLE_POW");
	using FPermutationDomain = TShaderPermutationDomain<FFastPath, FPow>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(MobileGTAO::FCommonParameters, Common)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HalfDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, AOTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, LinearClampSampler)
		SHADER_PARAMETER(FVector2f, UpsampleGatherMin)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FMobileGTAOShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("UPSAMPLE_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMobileGTAOUpsamplePS, "/Engine/Private/MobileGTAO.usf", "UpsamplePS", SF_Pixel);

bool IsMobileGTAOEnabled()
{
	// Shared with desktop GTAO, whose cvar is file-static in the desktop renderer, so it's looked up by name
	static const TConsoleVariableData<int32>* const CVarAOMethod = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.AmbientOcclusion.Method"));
	return CVarAOMethod && CVarAOMethod->GetValueOnRenderThread() == 1;
}

DECLARE_GPU_STAT_NAMED(MobileGTAODownsample, TEXT("MobileGTAO Downsample"));
DECLARE_GPU_STAT_NAMED(MobileGTAOHorizon, TEXT("MobileGTAO Horizon"));
DECLARE_GPU_STAT_NAMED(MobileGTAOFilter, TEXT("MobileGTAO Filter"));
DECLARE_GPU_STAT_NAMED(MobileGTAOUpsample, TEXT("MobileGTAO Upsample"));

namespace MobileGTAO
{
	/** Settings the history was accumulated with, compared against the last reset so slow post-process blends can't drift without bound */
	struct FEstimatorKey
	{
		uint32 DiscreteKey = 0;
		float Radius = 0.0f;
		float MaxScreenRadius = 0.0f;
		float Tolerance = 0.0f;
		float FadeDistance = 0.0f;
		float FadeRadius = 0.0f;
		float BitmaskFadePixels = 0.0f;

		/** Fade values are compared against the fade radius (the ramp width), so the fade weight moves by at most ~0.04 */
		bool IsCompatible(const FEstimatorKey& Current) const
		{
			constexpr float MaxRelativeChange = 0.02f;
			const float FadeSlack = MaxRelativeChange * FadeRadius;
			return DiscreteKey == Current.DiscreteKey
				&& FMath::Abs(Current.BitmaskFadePixels - BitmaskFadePixels) <= MaxRelativeChange * BitmaskFadePixels
				&& FMath::Abs(Current.Radius - Radius) <= MaxRelativeChange * Radius
				&& FMath::Abs(Current.MaxScreenRadius - MaxScreenRadius) <= MaxRelativeChange * MaxScreenRadius
				&& FMath::Abs(Current.Tolerance - Tolerance) <= MaxRelativeChange * Tolerance
				&& FMath::Abs(Current.FadeDistance - FadeDistance) <= FadeSlack
				&& FMath::Abs(Current.FadeRadius - FadeRadius) <= FadeSlack;
		}
	};

	struct FHistory
	{
		TRefCountPtr<IPooledRenderTarget> AO;
		TRefCountPtr<IPooledRenderTarget> Depth;
		FIntPoint HalfExtent = FIntPoint::ZeroValue;
		FIntRect ViewRect;
		float AccumulationCount = 1.0f;
		// Scene render of the last write; not the view state frame index, which frozen sequences and frame index overrides decouple from rendering
		uint64 WrittenRender = 0;
		uint64 LastUsedFrameCounter = 0;
		// Settings the stored AO was accumulated with, anchored at the last reset
		FEstimatorKey Estimator;
		// Still frames so far: picks the noise tile offset
		uint32 NoiseCycleIndex = 0;
		// Held cycle: this frame was still with the cycle running, its phase (0-15) and the cycles published since it restarted (capped at 2)
		bool bStillCycleActive = false;
		uint32 StillCyclePhase = 0;
		uint32 StillCyclePublishes = 0;

		/** A queued extraction leaves the targets null until its graph executes, so only an earlier render's write is readable */
		bool IsReadable(uint64 FrameCounter) const
		{
			return AO.IsValid() && Depth.IsValid() && !IsStale(FrameCounter);
		}

		/** Unused for more than one engine frame: the view skipped frames, so the history no longer matches its previous frame */
		bool IsStale(uint64 FrameCounter) const
		{
			return FrameCounter > LastUsedFrameCounter + 1;
		}
	};
}

class FMobileGTAOSceneExtension : public ISceneExtension
{
	DECLARE_SCENE_EXTENSION(, FMobileGTAOSceneExtension);

public:
	using ISceneExtension::ISceneExtension;

	static bool ShouldCreateExtension(FScene& Scene);

	//~ Begin ISceneExtension Interface
	virtual ISceneExtensionUpdater* CreateUpdater() override;
	virtual ISceneExtensionRenderer* CreateRenderer(FSceneRendererBase& InSceneRenderer, const FEngineShowFlags& EngineShowFlags) override;
	//~ End ISceneExtension Interface

	const MobileGTAO::FHistory* FindHistory(const FViewInfo& View) const
	{
		return Histories.IsValidIndex(View.PersistentViewId.Index) ? Histories[View.PersistentViewId.Index].Get() : nullptr;
	}

	MobileGTAO::FHistory& FindOrAddHistory(const FViewInfo& View)
	{
		if (!Histories.IsValidIndex(View.PersistentViewId.Index))
		{
			Histories.EmplaceAt(View.PersistentViewId.Index, MakeUnique<MobileGTAO::FHistory>());
		}
		return *Histories[View.PersistentViewId.Index];
	}

	void RemoveHistory(int32 PersistentViewIndex)
	{
		if (Histories.IsValidIndex(PersistentViewIndex))
		{
			Histories.RemoveAt(PersistentViewIndex);
		}
	}

	/** A read-only render that reads the history keeps it alive without writing it */
	void MarkHistoryRead(const FViewInfo& View)
	{
		if (Histories.IsValidIndex(View.PersistentViewId.Index))
		{
			Histories[View.PersistentViewId.Index]->LastUsedFrameCounter = View.Family->FrameCounter;
		}
	}

	void BeginRender()
	{
		++CurrentRender;
	}

	uint64 GetCurrentRender() const
	{
		return CurrentRender;
	}

	/** Frees the histories of views that stopped rendering; this frame's writes are never stale, so no pending extraction loses its target */
	void RemoveStaleHistories(uint64 FrameCounter)
	{
		for (TSparseArray<TUniquePtr<MobileGTAO::FHistory>>::TIterator It = Histories.CreateIterator(); It; ++It)
		{
			if ((*It)->IsStale(FrameCounter))
			{
				It.RemoveCurrent();
			}
		}
	}

private:
	// Heap-allocated so RDG's extraction pointers stay valid when later views add entries before the graph executes
	TSparseArray<TUniquePtr<MobileGTAO::FHistory>> Histories;
	// Scene renders of this scene so far, advanced on the render thread before each render's views run
	uint64 CurrentRender = 0;
};

IMPLEMENT_SCENE_EXTENSION(FMobileGTAOSceneExtension);

class FMobileGTAOSceneExtensionUpdater : public ISceneExtensionUpdater
{
	DECLARE_SCENE_EXTENSION_UPDATER(FMobileGTAOSceneExtensionUpdater, FMobileGTAOSceneExtension);

public:
	explicit FMobileGTAOSceneExtensionUpdater(FMobileGTAOSceneExtension& InSceneExtension)
		: SceneExtension(InSceneExtension)
	{}

	virtual void PreSceneUpdate(FRDGBuilder& GraphBuilder, const FScenePreUpdateChangeSet& ChangeSet) override
	{
		if (ChangeSet.ViewUpdateChangeSet)
		{
			for (FPersistentViewId ViewId : ChangeSet.ViewUpdateChangeSet->RemovedViewIds)
			{
				SceneExtension.RemoveHistory(ViewId.Index);
			}
		}
	}

private:
	FMobileGTAOSceneExtension& SceneExtension;
};

/** Frees the histories of its views that the next frame can't read: GTAO or its temporal filter didn't run, or the view isn't supported */
class FMobileGTAOSceneRenderer final : public ISceneExtensionRenderer
{
	DECLARE_SCENE_EXTENSION_RENDERER(FMobileGTAOSceneRenderer, FMobileGTAOSceneExtension);

public:
	FMobileGTAOSceneRenderer(FSceneRendererBase& InSceneRenderer, FMobileGTAOSceneExtension& InSceneExtension)
		: ISceneExtensionRenderer(InSceneRenderer)
		, SceneExtension(InSceneExtension)
	{}

	virtual void PreInitViews(FRDGBuilder& GraphBuilder) override
	{
		SceneExtension.BeginRender();
	}

	virtual void PostRender(FRDGBuilder& GraphBuilder) override
	{
		const FSceneRendererBase& SceneRenderer = GetSceneRenderer();
		if (const FViewFamilyInfo* ViewFamily = GetSceneRenderer().GetViewFamily())
		{
			SceneExtension.RemoveStaleHistories(ViewFamily->FrameCounter);
		}
		for (const FViewInfo& View : SceneRenderer.Views)
		{
			const MobileGTAO::FHistory* History = View.ViewState ? SceneExtension.FindHistory(View) : nullptr;
			// A writable render that didn't write the history broke its continuity; read-only renders leave it to the next write
			if (History && !View.bStatePrevViewInfoIsReadOnly && History->WrittenRender != SceneExtension.GetCurrentRender())
			{
				SceneExtension.RemoveHistory(View.PersistentViewId.Index);
			}
		}
	}

private:
	FMobileGTAOSceneExtension& SceneExtension;
};

bool FMobileGTAOSceneExtension::ShouldCreateExtension(FScene& Scene)
{
	const EShaderPlatform Platform = GetFeatureLevelShaderPlatform(Scene.GetFeatureLevel());
	return IsMobilePlatform(Platform);
}

ISceneExtensionUpdater* FMobileGTAOSceneExtension::CreateUpdater()
{
	return new FMobileGTAOSceneExtensionUpdater(*this);
}

ISceneExtensionRenderer* FMobileGTAOSceneExtension::CreateRenderer(FSceneRendererBase& InSceneRenderer, const FEngineShowFlags& EngineShowFlags)
{
	// The bare base renderer has no views
	return InSceneRenderer.GetViewFamily() ? new FMobileGTAOSceneRenderer(InSceneRenderer, *this) : nullptr;
}

namespace MobileGTAO
{

	static const FHistory GEmptyHistory{};

	struct FTemporalSetup
	{
		bool bEnabled = false;
		bool bHistoryValid = false;
		// False while the previous-view state is read-only: the frozen matrices still match the stored history, so it's only read
		bool bWriteHistory = true;
		const FHistory* InHistory = &GEmptyHistory;
		FVector4f ReprojectionRows[3];
		// Previous minus current TAA jitter in half-res texels: the jittered reprojection's offset from the camera motion
		FVector2f JitterDelta = FVector2f::ZeroVector;
		// Previous half-res texel to the same screen position in this frame's half-res grid: xy scale, zw offset (identity at the same view rect)
		FVector4f HistoryToCurrent = FVector4f(1.0f, 1.0f, 0.0f, 0.0f);
		float AccumulationCount = 1.0f;
		float BlendWeight = 0.1f;
		FEstimatorKey Estimator;
		uint32 NoiseCycleIndex = 0;
		FIntPoint NoiseShift = FIntPoint::ZeroValue;
		bool bStillCycleActive = false;
		uint32 StillCyclePhase = 0;
		uint32 StillCyclePublishes = 0;
	};

	static FEstimatorKey MakeEstimatorKey(const FViewInfo& View, const FSettings& Settings)
	{
		// The same clamps as the passes, so equivalent settings compare equal
		const FVector2f Fade = GetFadeDistanceAndRadius(View.FinalPostProcessSettings);
		FEstimatorKey Key;
		Key.DiscreteKey = uint32(Settings.Taps) | (uint32(Settings.bBitmask) << 8) | (uint32(Settings.bHalfPrecisionFilter) << 9);
		Key.Radius = GetWorldRadius();
		// The height fraction rather than pixels, so equivalent settings compare equal at any view size; the fixed cap stays above any fraction
		const float HeightFraction = GetMaxScreenRadiusHeightFraction();
		Key.MaxScreenRadius = HeightFraction > 0.0f ? HeightFraction : DefaultMaxScreenRadiusPixels;
		Key.Tolerance = GetBilateralDepthTolerance();
		Key.FadeDistance = Fade.X;
		Key.FadeRadius = Fade.Y;
		Key.BitmaskFadePixels = Settings.bBitmask ? FMath::Max(CVarMobileGTAOBitmaskFadePixels.GetValueOnRenderThread(), 0.0f) : 0.0f;
		return Key;
	}

	/** Folds a clip-to-previous-clip matrix into rows giving Z * (P.x * X + P.y * Y + Z) + W for half-res texel P at linear depth Z (previous texel x, y, depth) */
	static void FoldClipToPrevHalfTexel(const FMatrix44f& ClipMatrix, const FIntRect& ViewRect, const FIntRect& PrevViewRect, float DeviceZScale, float DeviceZBias,
		FVector4f (&OutRows)[3])
	{
		const FVector2f ViewMin(ViewRect.Min);
		const FVector2f ViewSize(ViewRect.Size());
		const FVector2f PrevMin(PrevViewRect.Min);
		const FVector2f PrevSize(PrevViewRect.Size());
		const float TexelToClipScaleX = 4.0f / ViewSize.X;
		const float TexelToClipBiasX = 2.0f * (0.5f - ViewMin.X) / ViewSize.X - 1.0f;
		const float TexelToClipScaleY = -4.0f / ViewSize.Y;
		const float TexelToClipBiasY = 1.0f - 2.0f * (0.5f - ViewMin.Y) / ViewSize.Y;
		// Previous screen position to previous half-res texel: h = ((s * 0.5 + 0.5) * PrevSize + PrevMin - 0.5) / 2
		const FVector4f ClipToPrevTexel[3] = {
			FVector4f(0.25f * PrevSize.X, 0.0f, 0.0f, 0.5f * (0.5f * PrevSize.X + PrevMin.X - 0.5f)),
			FVector4f(0.0f, -0.25f * PrevSize.Y, 0.0f, 0.5f * (0.5f * PrevSize.Y + PrevMin.Y - 0.5f)),
			FVector4f(0.0f, 0.0f, 0.0f, 1.0f) };
		for (int32 Component = 0; Component < 3; ++Component)
		{
			float RowToPrevTexel[4];
			for (int32 Row = 0; Row < 4; ++Row)
			{
				const FVector4f& Target = ClipToPrevTexel[Component];
				RowToPrevTexel[Row] = ClipMatrix.M[Row][0] * Target.X + ClipMatrix.M[Row][1] * Target.Y + ClipMatrix.M[Row][2] * Target.Z + ClipMatrix.M[Row][3] * Target.W;
			}
			const float DepthTerm = RowToPrevTexel[2] / DeviceZScale;
			OutRows[Component] = FVector4f(TexelToClipScaleX * RowToPrevTexel[0], TexelToClipScaleY * RowToPrevTexel[1],
				TexelToClipBiasX * RowToPrevTexel[0] + TexelToClipBiasY * RowToPrevTexel[1] + RowToPrevTexel[3] + DepthTerm * DeviceZBias, DepthTerm);
		}
	}

	static float EstimateCameraMotion(const FVector4f (&MotionRows)[3], const FIntRect& HalfViewRect)
	{
		const FVector2f HalfMin(HalfViewRect.Min);
		const FVector2f HalfLast = HalfMin + FVector2f(HalfViewRect.Size()) - FVector2f(1.0f, 1.0f);
		const FVector2f Points[5] = { HalfMin, FVector2f(HalfLast.X, HalfMin.Y), FVector2f(HalfMin.X, HalfLast.Y), HalfLast, (HalfMin + HalfLast) * 0.5f };
		// Sample depth (cm) for the probe points: near enough that camera translation shows up as texel motion
		constexpr float ProbeDepth = 300.0f;
		float CameraMotion = 0.0f;
		for (const FVector2f& TexelPos : Points)
		{
			float Reprojected[3];
			for (int32 Component = 0; Component < 3; ++Component)
			{
				Reprojected[Component] = ProbeDepth * (TexelPos.X * MotionRows[Component].X + TexelPos.Y * MotionRows[Component].Y + MotionRows[Component].Z) + MotionRows[Component].W;
			}
			// A probe behind the previous camera can't be reprojected: the camera moved far, never still
			if (Reprojected[2] <= UE_SMALL_NUMBER)
			{
				return UE_BIG_NUMBER;
			}
			CameraMotion = FMath::Max(CameraMotion, FVector2f(Reprojected[0] / Reprojected[2] - TexelPos.X, Reprojected[1] / Reprojected[2] - TexelPos.Y).Size());
		}
		return CameraMotion;
	}

	static FTemporalSetup SetupTemporal(const FMobileGTAOSceneExtension* Extension, const FViewInfo& View, const FIntPoint& HalfExtent, const FIntRect& HalfViewRect,
		const FSettings& Settings)
	{
		FTemporalSetup Setup;
		// Linear depth is 1 / (DeviceZ * DeviceZScale - DeviceZBias); a scale near 0 can't be inverted
		const FVector4f InvDeviceZToWorldZ = FVector4f(View.CachedViewUniformShaderParameters->InvDeviceZToWorldZTransform);
		const float DeviceZScale = InvDeviceZToWorldZ.Z;
		const float DeviceZBias = InvDeviceZToWorldZ.W;
		// Without a persistent view or an invertible projection, run without history; FMobileGTAOSceneRenderer frees an unused one
		// Scene captures run without history too: it would be sized to the main scene textures for every capture view
		Setup.bEnabled = Settings.bTemporal && Extension && View.ViewState && View.PersistentViewId.IsValid() && !View.bIsSceneCapture
			&& FMath::Abs(DeviceZScale) > UE_SMALL_NUMBER;
		if (!Setup.bEnabled)
		{
			return Setup;
		}
		if (const FHistory* History = Extension->FindHistory(View))
		{
			Setup.InHistory = History;
		}
		Setup.bWriteHistory = !View.bStatePrevViewInfoIsReadOnly;
		const FEstimatorKey CurrentEstimator = MakeEstimatorKey(View, Settings);
		// A view size change (dynamic resolution) keeps the history: the reprojection reads it through the previous view rect, and only the still cycle restarts
		const bool bHistoryReadable = Setup.InHistory->IsReadable(View.Family->FrameCounter) && Setup.InHistory->HalfExtent == HalfExtent;
		const bool bCameraContinuous = !View.bCameraCut && !View.bPrevTransformsReset;
		Setup.bHistoryValid = bHistoryReadable && bCameraContinuous && Setup.InHistory->Estimator.IsCompatible(CurrentEstimator);
		Setup.Estimator = Setup.bHistoryValid ? Setup.InHistory->Estimator : CurrentEstimator;
		Setup.BlendWeight = FMath::Clamp(CVarMobileGTAOTemporalBlendWeight.GetValueOnRenderThread(), 0.05f, 1.0f);

		// History reads use the jittered matrix to match raster positions; motion excludes jitter (exact, each jitter is a constant NDC offset)
		const FIntRect PrevViewRect = Setup.bHistoryValid ? Setup.InHistory->ViewRect : View.ViewRect;
		FVector4f MotionRows[3];
		FoldClipToPrevHalfTexel(View.CachedViewUniformShaderParameters->ClipToPrevClipWithAA, View.ViewRect, PrevViewRect, DeviceZScale, DeviceZBias, Setup.ReprojectionRows);
		// Motion is measured in this frame's grid, so a view size change alone isn't camera motion
		FoldClipToPrevHalfTexel(View.CachedViewUniformShaderParameters->ClipToPrevClip, View.ViewRect, View.ViewRect, DeviceZScale, DeviceZBias, MotionRows);
		// NDC jitter to half-res texels (y flipped) in this frame's grid, where the shader compares positions
		const FVector2f CurrentJitter(View.ViewMatrices.GetTemporalAAJitter());
		const FVector2f PrevJitter(View.PrevViewInfo.ViewMatrices.GetTemporalAAJitter());
		const FVector2f ViewSize(View.ViewRect.Size());
		const FVector2f PrevViewSize(PrevViewRect.Size());
		Setup.JitterDelta = FVector2f((PrevJitter.X - CurrentJitter.X) * ViewSize.X, (CurrentJitter.Y - PrevJitter.Y) * ViewSize.Y) * 0.25f;
		// h = ((s * 0.5 + 0.5) * Size + Min - 0.5) / 2 in both grids, so hCurrent = hPrev * Scale + ((0.5 - PrevMin) * Scale + Min - 0.5) / 2
		const FVector2f HistoryScale = ViewSize / PrevViewSize;
		const FVector2f HistoryOffset = ((FVector2f(0.5f, 0.5f) - FVector2f(PrevViewRect.Min)) * HistoryScale + FVector2f(View.ViewRect.Min) - FVector2f(0.5f, 0.5f)) * 0.5f;
		Setup.HistoryToCurrent = FVector4f(HistoryScale.X, HistoryScale.Y, HistoryOffset.X, HistoryOffset.Y);

		constexpr float StillMotionTexels = 0.01f;
		const float CameraMotionTexels = EstimateCameraMotion(MotionRows, HalfViewRect);
		const bool bStill = Setup.bHistoryValid && CameraMotionTexels < StillMotionTexels;
		const float MovingCount = FMath::RoundToFloat(1.0f / Setup.BlendWeight);
		Setup.AccumulationCount = Setup.bHistoryValid ? FMath::Min(Setup.InHistory->AccumulationCount + 1.0f, bStill ? MaxStillAccumulation : MovingCount) : 1.0f;

		// Consecutive offsets far apart so a partial cycle spreads the slice directions; moving frames hold the offset, a jump changes every texel at once
		static constexpr FIntPoint NoiseCycleOffsets[StillCycleLength] = {
			{0, 0}, {2, 2}, {2, 0}, {0, 2}, {1, 1}, {3, 3}, {3, 1}, {1, 3}, {1, 0}, {3, 2}, {3, 0}, {1, 2}, {0, 1}, {2, 3}, {2, 1}, {0, 3} };
		Setup.NoiseCycleIndex = Setup.InHistory->NoiseCycleIndex + (bStill ? 1u : 0u);
		Setup.NoiseShift = NoiseCycleOffsets[Setup.NoiseCycleIndex % StillCycleLength];

		// Any 16 consecutive offsets cover the tile, so the cycle starts at any still frame; it needs the same view rect and a jitter period dividing 16
		const int32 JitterLength = View.TemporalJitterSequenceLength;
		const bool bJitterRepeats = JitterLength <= 1 || (int32(StillCycleLength) % JitterLength) == 0;
		Setup.bStillCycleActive = bStill && bJitterRepeats && Setup.InHistory->ViewRect == View.ViewRect;
		const bool bCycleContinues = Setup.bStillCycleActive && Setup.InHistory->bStillCycleActive;
		Setup.StillCyclePhase = bCycleContinues ? (Setup.InHistory->StillCyclePhase + 1) % StillCycleLength : 0;
		const bool bPublishedLastFrame = bCycleContinues && Setup.InHistory->StillCyclePhase == StillCycleLength - 1;
		Setup.StillCyclePublishes = bCycleContinues ? FMath::Min(Setup.InHistory->StillCyclePublishes + (bPublishedLastFrame ? 1u : 0u), 2u) : 0;
		return Setup;
	}

	static void SetTemporalParameters(FRDGBuilder& GraphBuilder, const FTemporalSetup& Temporal, FMobileGTAOFilterPS::FParameters& PassParameters)
	{
		// An invalid history still binds valid textures; TemporalParams.z = 0 makes the blend weight 1 (non-temporal output)
		const FRDGTextureRef HistoryAO = Temporal.bHistoryValid ? GraphBuilder.RegisterExternalTexture(Temporal.InHistory->AO, TEXT("MobileGTAO.HistoryAO")) : GSystemTextures.GetWhiteDummy(GraphBuilder);
		const FRDGTextureRef HistoryDepth = Temporal.bHistoryValid ? GraphBuilder.RegisterExternalTexture(Temporal.InHistory->Depth, TEXT("MobileGTAO.HistoryDepth")) : GSystemTextures.GetBlackDummy(GraphBuilder);
		PassParameters.HistoryAOTexture = HistoryAO;
		PassParameters.HistoryDepthTexture = HistoryDepth;
		// Shader: Val = Z * (P.x * X.xyz + P.y * Y.xyz + C.xyz) + (X.w, Y.w, C.w), components (history texel x, y, previous depth)
		const FVector4f* Rows = Temporal.ReprojectionRows;
		PassParameters.TemporalReprojX = FVector4f(Rows[0].X, Rows[1].X, Rows[2].X, Rows[0].W);
		PassParameters.TemporalReprojY = FVector4f(Rows[0].Y, Rows[1].Y, Rows[2].Y, Rows[1].W);
		PassParameters.TemporalReprojC = FVector4f(Rows[0].Z, Rows[1].Z, Rows[2].Z, Rows[2].W);
		PassParameters.TemporalParams = FVector4f(Temporal.BlendWeight, FMath::Clamp(CVarMobileGTAOTemporalDepthTolerance.GetValueOnRenderThread(), 0.005f, 1.0f),
			Temporal.bHistoryValid ? 1.0f : 0.0f, Temporal.AccumulationCount);
		// The bilinear footprint (floor, floor + 1) must lie inside the previous frame's written half-res rect
		const FIntRect HistoryHalfViewRect = GetHalfViewRect(Temporal.InHistory->ViewRect);
		PassParameters.TemporalHistoryMinMax = Temporal.bHistoryValid
			? FVector4f(float(HistoryHalfViewRect.Min.X), float(HistoryHalfViewRect.Min.Y), float(HistoryHalfViewRect.Max.X - 1), float(HistoryHalfViewRect.Max.Y - 1))
			: FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
		// x: inverse motion (half-res texels) where the moving floor reaches BlendWeight; w: one fp16 step near 1, smaller steps stall the history at 1/32
		constexpr float MotionFloorScale = 4.0f;
		constexpr float MinHistoryStep = 1.0f / 2048.0f;
		const float RejectStart = FMath::Max(CVarMobileGTAOTemporalVelocityRejectionStart.GetValueOnRenderThread(), 0.0f);
		const float RejectEnd = FMath::Max(CVarMobileGTAOTemporalVelocityRejectionEnd.GetValueOnRenderThread(), RejectStart + 0.01f);
		PassParameters.TemporalMotion = FVector4f(MotionFloorScale, RejectStart, 1.0f / (RejectEnd - RejectStart), MinHistoryStep);
		PassParameters.TemporalJitterDelta = Temporal.JitterDelta;
		PassParameters.TemporalHistoryToCurrent = Temporal.HistoryToCurrent;
		// Constants rather than cvars: tuned values no preset changes
		PassParameters.TemporalChangeParams = FVector4f(0.5f, 1.0f, 0.0f, 0.0f);
		// x = cycle phase, y = cycles published since the restart (0, 1, 2+), z unused, w = 1 runs the cycle
		PassParameters.StillCycleParams = FUintVector4(Temporal.StillCyclePhase, Temporal.StillCyclePublishes, 0u, Temporal.bStillCycleActive ? 1u : 0u);
		PassParameters.StillCycleRcp = FVector2f(1.0f / float(Temporal.StillCyclePhase + 1), 0.0f);
	}

	static void QueueHistoryWrite(FRDGBuilder& GraphBuilder, FMobileGTAOSceneExtension& Extension, const FViewInfo& View, const FTemporalSetup& Temporal,
		FRDGTextureRef FilteredAO, FRDGTextureRef HalfDepth, const FIntPoint& HalfExtent)
	{
		FHistory& OutHistory = Extension.FindOrAddHistory(View);
		GraphBuilder.QueueTextureExtraction(FilteredAO, &OutHistory.AO);
		GraphBuilder.QueueTextureExtraction(HalfDepth, &OutHistory.Depth);
		OutHistory.HalfExtent = HalfExtent;
		OutHistory.ViewRect = View.ViewRect;
		OutHistory.AccumulationCount = Temporal.AccumulationCount;
		OutHistory.WrittenRender = Extension.GetCurrentRender();
		OutHistory.LastUsedFrameCounter = View.Family->FrameCounter;
		OutHistory.Estimator = Temporal.Estimator;
		OutHistory.NoiseCycleIndex = Temporal.NoiseCycleIndex;
		OutHistory.bStillCycleActive = Temporal.bStillCycleActive;
		OutHistory.StillCyclePhase = Temporal.StillCyclePhase;
		OutHistory.StillCyclePublishes = Temporal.StillCyclePublishes;
	}
}

bool IsMobileGTAOViewSupported(const FViewInfo& View)
{
	// The radius and upsample assume perspective, the targets have no multi-view slices and the 4x4 filter needs 4x4 half-res texels
	const FIntRect HalfViewRect = MobileGTAO::GetHalfViewRect(View.ViewRect);
	const TCHAR* Unsupported = nullptr;
	uint32 UnsupportedBit = 0;
	if (!View.IsPerspectiveProjection())
	{
		Unsupported = TEXT("an orthographic projection");
		UnsupportedBit = 1u << 0;
	}
	else if (View.bIsMobileMultiViewEnabled)
	{
		Unsupported = TEXT("mobile multi-view");
		UnsupportedBit = 1u << 1;
	}
	else if (HalfViewRect.Width() < 4 || HalfViewRect.Height() < 4)
	{
		Unsupported = TEXT("a view whose half-res rect is under 4x4 pixels");
		UnsupportedBit = 1u << 2;
	}
	if (!Unsupported)
	{
		return true;
	}
	// Once per reason: views of one process can be unsupported for different reasons
	static uint32 LoggedUnsupportedReasons = 0;
	if ((LoggedUnsupportedReasons & UnsupportedBit) == 0)
	{
		LoggedUnsupportedReasons |= UnsupportedBit;
		UE_LOGF(LogRenderer, Log, "Mobile GTAO does not support %ls: mobile SSAO renders those views.", Unsupported);
	}
	return false;
}

void AddMobileGTAOPasses(FRDGBuilder& GraphBuilder, FScene& Scene, const FViewInfo& View, const FSceneTextures& SceneTextures, const FScreenPassRenderTarget& Output)
{
	RDG_EVENT_SCOPE(GraphBuilder, "MobileGTAO");
	// Scene texture extent rather than the view size, so the targets don't resize with the view rect; each view's history pair is that size too
	const FIntPoint BufferExtent = SceneTextures.Config.Extent;
	const FIntPoint HalfExtent = MobileGTAO::GetHalfExtent(BufferExtent);
	const FIntRect HalfViewRect = MobileGTAO::GetHalfViewRect(View.ViewRect);

	const MobileGTAO::FSettings GTAOSettings = MobileGTAO::GetSettings(View);
	FMobileGTAOSceneExtension* Extension = Scene.GetExtensionPtr<FMobileGTAOSceneExtension>();
	const MobileGTAO::FTemporalSetup Temporal = MobileGTAO::SetupTemporal(Extension, View, HalfExtent, HalfViewRect, GTAOSettings);
	const FFinalPostProcessSettings& PostProcess = View.FinalPostProcessSettings;
	const FIntRect QuarterViewRect(FIntPoint::DivideAndRoundUp(HalfViewRect.Min, 2), FIntPoint::DivideAndRoundUp(HalfViewRect.Max, 2));

	// Render targets only, so nothing forces framebuffer compression off
	FRDGTextureRef HalfDepth = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(HalfExtent, PF_R16F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_RenderTargetable),
		TEXT("MobileGTAO.HalfLinearDepth"));
	FRDGTextureRef QuarterDepth = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(HalfExtent / 2, PF_R16F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_RenderTargetable),
		TEXT("MobileGTAO.QuarterLinearDepth"));
	FRDGTextureRef HalfAO = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(HalfExtent, PF_G8, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_RenderTargetable),
		TEXT("MobileGTAO.HalfAO"));
	// RGBA16F when it's also next frame's history: it holds the still cycle, and 8 bits can't step below 1/255
	FRDGTextureDesc FilteredDesc = HalfAO->Desc;
	FilteredDesc.Format = Temporal.bEnabled ? PF_FloatRGBA : PF_G8;
	FRDGTextureRef HalfAOFiltered = GraphBuilder.CreateTexture(FilteredDesc, TEXT("MobileGTAO.HalfAOFiltered"));

	MobileGTAO::FCommonParameters Common;
	Common.View = View.ViewUniformBuffer;
	Common.SceneDepthTexture = SceneTextures.Depth.Resolve;
	Common.PointClampSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	{
		const float WorldRadius = MobileGTAO::GetWorldRadius();
		// From the view rect, so it's aspect-correct and follows dynamic resolution. 0.95 is the tap extent of the tuned presets
		constexpr float RadiusPixelScale = 0.95f;
		const float FOVScale = RadiusPixelScale * 0.5f * float(View.ViewRect.Width()) * float(View.ViewMatrices.GetInvTanHalfFov().X);
		// zw: desktop GTAO's remap 1 - (1 - AO^(Power / 2)) * Intensity. Applied after the history, so it doesn't affect accumulation
		const float Power = FMath::Max(PostProcess.AmbientOcclusionPower * CVarMobileGTAOPowerScale.GetValueOnRenderThread(), 0.1f);
		Common.GTAOParams0 = FVector4f(FOVScale, WorldRadius, PostProcess.AmbientOcclusionIntensity, Power * 0.5f);
		const FVector2f Fade = MobileGTAO::GetFadeDistanceAndRadius(PostProcess);
		Common.GTAOParams1 = FVector4f(1.0f / Fade.Y, -(Fade.X - Fade.Y) / Fade.Y, Fade.X, MobileGTAO::GetMaxScreenRadiusPixels(View.ViewRect));
	}
	Common.HalfDepthUVScaleAndTexelSize = FVector4f(
		float(BufferExtent.X) / float(2 * HalfExtent.X), float(BufferExtent.Y) / float(2 * HalfExtent.Y), 1.0f / float(HalfExtent.X), 1.0f / float(HalfExtent.Y));
	Common.BilateralDepthTolerance = MobileGTAO::GetBilateralDepthTolerance();
	// Texels outside the half-res view are never written (possibly NaN) in split screen or atlas captures, so reads clamp to it
	Common.HalfViewMin = HalfViewRect.Min;
	Common.HalfViewMax = HalfViewRect.Max - FIntPoint(1, 1);
	// Keep horizon taps where the quarter-res depth is written: past its first partial texel, and two full-res pixels inside the max
	Common.ViewBufferUVMinMax = FVector4f(
		(4.0f * QuarterViewRect.Min.X + 1.0f) / BufferExtent.X, (4.0f * QuarterViewRect.Min.Y + 1.0f) / BufferExtent.Y,
		(View.ViewRect.Max.X - 2.0f) / BufferExtent.X, (View.ViewRect.Max.Y - 2.0f) / BufferExtent.Y);

	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, MobileGTAODownsample, "Downsample");
		auto AddDownsamplePass = [&GraphBuilder, &View, &Common, HalfDepth](bool bQuarterRes, FRDGTextureRef Target, const FIntRect& Rect)
		{
			FMobileGTAODownsampleDepthPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMobileGTAODownsampleDepthPS::FParameters>();
			PassParameters->Common = Common;
			PassParameters->HalfDepthTexture = bQuarterRes ? HalfDepth : nullptr;
			PassParameters->RenderTargets[0] = FRenderTargetBinding(Target, ERenderTargetLoadAction::ENoAction);
			FMobileGTAODownsampleDepthPS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FMobileGTAODownsampleDepthPS::FQuarterRes>(bQuarterRes);
			TShaderMapRef<FMobileGTAODownsampleDepthPS> PixelShader(View.ShaderMap, PermutationVector);
			FPixelShaderUtils::AddFullscreenPass(GraphBuilder, View.ShaderMap, RDG_EVENT_NAME("DownsampleDepth %s %dx%d", bQuarterRes ? TEXT("Quarter") : TEXT("Half"),
				Rect.Width(), Rect.Height()), PixelShader, PassParameters, Rect);
		};
		AddDownsamplePass(false, HalfDepth, HalfViewRect);
		AddDownsamplePass(true, QuarterDepth, QuarterViewRect);
	}

	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, MobileGTAOHorizon, "Horizon");
		FMobileGTAOHorizonPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMobileGTAOHorizonPS::FParameters>();
		PassParameters->Common = Common;
		PassParameters->HalfDepthTexture = HalfDepth;
		PassParameters->QuarterDepthTexture = QuarterDepth;
		// Fade amount saturate(RadiusPixels * x + y): 1 below FadePixels, 0 from twice FadePixels; (0, 0) keeps the binary radius
		const float FadePixels = FMath::Max(CVarMobileGTAOBitmaskFadePixels.GetValueOnRenderThread(), 0.0f);
		PassParameters->BitmaskFadeScaleBias = FadePixels > 0.0f ? FVector2f(-1.0f / FadePixels, 2.0f) : FVector2f::ZeroVector;
		PassParameters->NoiseShift = Temporal.NoiseShift;
		PassParameters->RenderTargets[0] = FRenderTargetBinding(HalfAO, ERenderTargetLoadAction::ENoAction);
		FMobileGTAOHorizonPS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FMobileGTAOHorizonPS::FTaps>(GTAOSettings.Taps);
		PermutationVector.Set<FMobileGTAOHorizonPS::FBitmask>(GTAOSettings.bBitmask);
		TShaderMapRef<FMobileGTAOHorizonPS> PixelShader(View.ShaderMap, PermutationVector);
		FPixelShaderUtils::AddFullscreenPass(GraphBuilder, View.ShaderMap, RDG_EVENT_NAME("Horizon %dx%d taps=%d%s", HalfViewRect.Width(), HalfViewRect.Height(),
			GTAOSettings.Taps, GTAOSettings.bBitmask ? TEXT(" bitmask") : TEXT("")), PixelShader, PassParameters, HalfViewRect);
	}

	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, MobileGTAOFilter, "Filter");
		FMobileGTAOFilterPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMobileGTAOFilterPS::FParameters>();
		PassParameters->Common = Common;
		PassParameters->HalfDepthTexture = HalfDepth;
		PassParameters->AOTexture = HalfAO;
		if (Temporal.bEnabled)
		{
			MobileGTAO::SetTemporalParameters(GraphBuilder, Temporal, *PassParameters);
		}
		PassParameters->RenderTargets[0] = FRenderTargetBinding(HalfAOFiltered, ERenderTargetLoadAction::ENoAction);
		FMobileGTAOFilterPS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FMobileGTAOFilterPS::FHalfPrecision>(GTAOSettings.bHalfPrecisionFilter);
		PermutationVector.Set<FMobileGTAOFilterPS::FTemporal>(Temporal.bEnabled);
		TShaderMapRef<FMobileGTAOFilterPS> PixelShader(View.ShaderMap, PermutationVector);
		FPixelShaderUtils::AddFullscreenPass(GraphBuilder, View.ShaderMap, RDG_EVENT_NAME("Filter %dx%d", HalfViewRect.Width(), HalfViewRect.Height()), PixelShader, PassParameters, HalfViewRect);
	}

	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, MobileGTAOUpsample, "Upsample");
		FMobileGTAOUpsamplePS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMobileGTAOUpsamplePS::FParameters>();
		PassParameters->Common = Common;
		PassParameters->HalfDepthTexture = HalfDepth;
		PassParameters->AOTexture = HalfAOFiltered;
		PassParameters->LinearClampSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		PassParameters->UpsampleGatherMin = FVector2f(HalfViewRect.Min.X > 0 ? HalfViewRect.Min.X + 0.5f : 0.25f, HalfViewRect.Min.Y > 0 ? HalfViewRect.Min.Y + 0.5f : 0.25f);
		PassParameters->RenderTargets[0] = Output.GetRenderTargetBinding();
		FMobileGTAOUpsamplePS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FMobileGTAOUpsamplePS::FFastPath>(CVarMobileGTAOUpsampleFastPath.GetValueOnRenderThread() != 0);
		// The default Power 2 gives exponent 1, so the remap skips pow
		PermutationVector.Set<FMobileGTAOUpsamplePS::FPow>(FMath::Abs(Common.GTAOParams0.W - 1.0f) > UE_KINDA_SMALL_NUMBER);
		TShaderMapRef<FMobileGTAOUpsamplePS> PixelShader(View.ShaderMap, PermutationVector);
		FPixelShaderUtils::AddFullscreenPass(GraphBuilder, View.ShaderMap, RDG_EVENT_NAME("Upsample %dx%d", View.ViewRect.Width(), View.ViewRect.Height()), PixelShader, PassParameters, View.ViewRect);
	}

	if (Temporal.bEnabled && Temporal.bWriteHistory)
	{
		MobileGTAO::QueueHistoryWrite(GraphBuilder, *Extension, View, Temporal, HalfAOFiltered, HalfDepth, HalfExtent);
	}
	else if (Temporal.bHistoryValid)
	{
		Extension->MarkHistoryRead(View);
	}
}
