// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "EngineDefines.h"
#include "HAL/LowLevelMemTracker.h"
#include "Math/Vector.h"
#include "RHIShaderPlatform.h"

class FRDGBuilder;
class FScene;
class FSceneView;
class FSceneViewFamily;
class FViewFamilyInfo;
class FViewInfo;
struct FEngineShowFlags;
enum class EDiffuseIndirectMethod;
struct FScreenMessageWriter;
enum EPixelFormat : uint8;

extern bool ShouldRenderLumenDiffuseGI(const FScene* Scene, const FSceneView& View, bool bSkipTracingDataCheck = false, bool bSkipProjectCheck = false);
extern bool ShouldRenderLumenReflections(const FSceneView& View, bool bSkipTracingDataCheck = false, bool bSkipProjectCheck = false, bool bIncludeStandalone = true);
extern bool ShouldRenderLumenReflectionsWater(const FViewInfo& View, bool bSkipTracingDataCheck = false, bool bSkipProjectCheck = false);
extern bool ShouldRenderLumenDirectLighting(const FScene* Scene, const FSceneView& View);
extern bool ShouldRenderAOWithLumenGI();
extern bool ShouldUseStereoLumenOptimizations();


class FLumenSceneData;

inline double BoxSurfaceArea(FVector Extent)
{
	return 2.0 * (Extent.X * Extent.Y + Extent.Y * Extent.Z + Extent.Z * Extent.X);
}

enum class ELumenFinalGatherMethod
{
	ScreenProbeGather,
	IrradianceFieldGather,
	ReSTIRGather
};

namespace Lumen
{
	// Must match usf
	constexpr uint32 PhysicalPageSize = 128;
	constexpr uint32 VirtualPageSize = PhysicalPageSize - 1; // 0.5 texel border around page
	constexpr uint32 MinCardResolution = 8;
	constexpr uint32 MinResLevel = 3; // 2^3 = MinCardResolution
	constexpr uint32 MaxResLevel = 11; // 2^11 = 2048 texels
	constexpr uint32 SubAllocationResLevel = 7; // log2(PHYSICAL_PAGE_SIZE)
	constexpr uint32 NumResLevels = MaxResLevel - MinResLevel + 1;
	constexpr uint32 MaxMipSizeInPages = 1u << (MaxResLevel - SubAllocationResLevel);
	constexpr uint32 CardTileSize = 8;
	constexpr uint32 CardTileShadowDownsampleFactorDwords = 8;
	constexpr uint32 NumDistanceBuckets = 16;

	constexpr float MaxTraceDistance = 0.5f * UE_OLD_WORLD_MAX;

	enum class ETracingPermutation
	{
		Cards,
		VoxelsAfterCards,
		Voxels,
		MAX
	};

	ELumenFinalGatherMethod GetFinalGatherMethod(const FSceneViewFamily& ViewFamily, EShaderPlatform ShaderPlatform);
	bool UseIrradianceFieldGather();
	bool UseIrradianceFieldGather(EShaderPlatform ShaderPlatform);

	void DebugResetSurfaceCache();

	float GetMaxTraceDistance(const FViewInfo& View);
	bool IsLumenFeatureAllowedForView(const FScene* Scene, const FSceneView& View, bool bSkipTracingDataCheck = false, bool bSkipProjectCheck = false);
	bool ShouldVisualizeScene(const FEngineShowFlags& ShowFlags);
	bool ShouldHandleSkyLight(const FScene* Scene, const FSceneViewFamily& ViewFamily);

	bool ShouldUpdateLumenSceneViewOrigin();
	FVector GetLumenSceneViewOrigin(const FViewInfo& View, int32 ClipmapIndex);

	// Global Distance Field
	int32 GetGlobalDFResolution();
	float GetGlobalDFClipmapExtent(int32 ClipmapIndex);
	int32 GetNumGlobalDFClipmaps(const FSceneView& View);

	// Features
	bool UseAsyncCompute(const FViewFamilyInfo& ViewFamily);
	bool UseWaveOps(EShaderPlatform ShaderPlatform);
	bool UseThreadGroupSize32();
	bool UseThreadGroupSize32(EShaderPlatform ShaderPlatform);
	EPixelFormat GetLightingDataFormat();
	FVector3f GetLightingQuantizationError();
	float GetCachedLightingPreExposure();

	// Surface cache
	bool IsSurfaceCacheFrozen();
	bool IsSurfaceCacheUpdateFrameFrozen();

	/**
	 * The surface cache keeps what its raster passes write (card copies, page resamples, lighting clears) and marks those pages
	 * as up to date, so none of their draws may be dropped. An RHI that skips draws whose pipeline is still compiling
	 * (GRHIKeptWorkScopeHook) draws everything between the passes this scope adds, in command order. No passes are added on
	 * other RHIs.
	 */
	class FSurfaceCacheKeptWorkScope
	{
	public:
		explicit FSurfaceCacheKeptWorkScope(FRDGBuilder& InGraphBuilder);
		~FSurfaceCacheKeptWorkScope();

	private:
		FRDGBuilder& GraphBuilder;
		bool bActive;
	};

	// Software ray tracing
	bool IsSoftwareRayTracingSupported(EShaderPlatform ShaderPlatform);
	bool UseMeshSDFTracing(const FEngineShowFlags& EngineShowFlags);
	bool UseGlobalSDFTracing(const FEngineShowFlags& EngineShowFlags);
	bool UseGlobalSDFSimpleCoverageBasedExpand();
	bool UseGlobalSDFSimpleCoverageBasedExpand(EShaderPlatform ShaderPlatform);
	bool UseGlobalSDFObjectGrid(const FSceneViewFamily& ViewFamily);
	bool UseHeightfieldTracing(const FSceneViewFamily& ViewFamily, const FLumenSceneData& LumenSceneData);
	bool UseHeightfieldTracingForVoxelLighting(const FLumenSceneData& LumenSceneData);
	bool UseHeightfieldTracingForVoxelLighting(const FLumenSceneData& LumenSceneData, EShaderPlatform ShaderPlatform);
	int32 GetHeightfieldMaxTracingSteps();
	bool IsUsingGlobalSDF(const FSceneViewFamily& ViewFamily);
	bool IsUsingDistanceFieldRepresentationBit(const FViewInfo& View);

	// Hardware ray tracing
	bool AnyLumenHardwareRayTracingPassEnabled(const FScene* Scene, const FViewInfo& View);
	bool UseHardwareRayTracing(const FSceneViewFamily& ViewFamily);
	bool UseReSTIRGather(const FSceneViewFamily& ViewFamily, EShaderPlatform ShaderPlatform);
	bool UseHardwareRayTracedShortRangeAO(const FSceneViewFamily& ViewFamily);
	bool IsUsingRayTracingLightingGrid(const FSceneViewFamily& ViewFamily, const FViewInfo& View, EDiffuseIndirectMethod DiffuseIndirectMethod);

	bool ShouldPrecachePSOs(EShaderPlatform Platform);
	
	bool IsHardwareRayTracedHitLightingSupported(EShaderPlatform ShaderPlatform);

	enum class ESurfaceCacheSampling
	{
		AlwaysResidentPagesWithoutFeedback,
		AlwaysResidentPages,
		HighResPages,
	};

	float GetHardwareRayTracingPullbackBias();

	bool UseFarField(const FSceneViewFamily& ViewFamily);
	bool UseFarFieldOcclusionOnly();
	float GetFarFieldMaxTraceDistance();
	float GetNearFieldMaxTraceDistanceDitherScale(bool bUseFarField);
	float GetNearFieldSceneRadius(const FViewInfo& View, bool bUseFarField);

	uint32 GetMeshCardDistanceBin(float Distance);

	float GetHeightfieldReceiverBias();
	void Shutdown();

	bool WriteWarnings(const FScene* Scene, const FEngineShowFlags& ShowFlags, const TArray<FViewInfo>& Views, FScreenMessageWriter* Writer);

	bool SupportsMultipleClosureEvaluation(EShaderPlatform ShaderPlatform);
	bool SupportsMultipleClosureEvaluation(const FViewInfo& View);
};

extern int32 GLumenFastCameraMode;

LLM_DECLARE_TAG(Lumen);
