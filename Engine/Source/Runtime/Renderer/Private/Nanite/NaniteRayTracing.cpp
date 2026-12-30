// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE
#undef UE_DISABLE_SHADER_REGISTRATION
#define UE_DISABLE_SHADER_REGISTRATION 1
#undef UE_DISABLE_SCENE_EXTENSION_REGISTRATION
#define UE_DISABLE_SCENE_EXTENSION_REGISTRATION 1
#endif
#include "NaniteRayTracing.h"

#if RHI_RAYTRACING

#include "Rendering/NaniteStreamingManager.h"

#include "NaniteStreamOut.h"
#include "NaniteSceneProxy.h"
#include "NaniteShared.h"

#include "ShaderPrintParameters.h"
#include "GPUScene.h"
#include "Math/DoubleFloat.h"

#include "PrimitiveSceneInfo.h"
#include "ScenePrivate.h"
#include "SceneInterface.h"
#include "LogRenderer.h"

#include "RenderGraphUtils.h"

#include "RendererOnScreenNotification.h"
#include "Math/UnitConversion.h"

#include "NaniteRayTracingDefinitions.h"
#include "RayTracingInstanceBuffer.h"
#include "GPUMessaging.h"
#include "Misc/ScopeLock.h"

/*
* TODO:
* - StagingAuxiliaryDataBuffer
*	- Keep track of how many pages/clusters are streamed-in per resource
*		and allocate less staging memory than the very conservative (Data.NumClusters * NANITE_MAX_CLUSTER_TRIANGLES)
* 
* - Defragment AuxiliaryDataBuffer
* 
* - VB/IB Buffers
*	- Resize VB/IB buffers dynamically instead of always allocating max size
*	- Store vertices and indices in the same buffer in a single allocation
* 
* - Support reserved resources to avoid copy when resizing auxiliary data buffer
*/

static bool GNaniteRayTracingUpdate = true;
static FAutoConsoleVariableRef CVarNaniteRayTracingUpdate(
	TEXT("r.RayTracing.Nanite.Update"),
	GNaniteRayTracingUpdate,
	TEXT("Whether to process Nanite RayTracing update requests."),
	ECVF_RenderThreadSafe
);

static bool GNaniteRayTracingForceUpdateVisible = false;
static FAutoConsoleVariableRef CVarNaniteRayTracingForceUpdateVisible(
	TEXT("r.RayTracing.Nanite.ForceUpdateVisible"),
	GNaniteRayTracingForceUpdateVisible,
	TEXT("Force BLAS of visible primitives to be updated next frame."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarNaniteRayTracingLodBias(
	TEXT("r.RayTracing.Nanite.LODBias"), 0.0f,
	TEXT("LOD bias for nanite geometry in ray tracing. 0 = full detail. >0 = reduced detail."),
	ECVF_RenderThreadSafe);

// With ReferenceInstances, this is a world-space error. Otherwise it is in mesh local space and ignores instance scale.
static float GNaniteRayTracingMinCutError = 0.0f;
static FAutoConsoleVariableRef CVarNaniteRayTracingMinCutError(
	TEXT("r.RayTracing.Nanite.MinCutError"),
	GNaniteRayTracingMinCutError,
	TEXT("Global minimum cut error to control quality in the ray tracing scene."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarNaniteRayTracingOffscreenLodBias(
	TEXT("r.RayTracing.Nanite.Offscreen.LODBias"), 1.0f,
	TEXT("LOD bias for offscreen nanite geometry in ray tracing. 0 = full detail. >0 = reduced detail."),
	ECVF_RenderThreadSafe);

// With ReferenceInstances, this is a world-space error. Otherwise it is in mesh local space and ignores instance scale.
static float GNaniteRayTracingOffscreenMinCutError = 4.0f;
static FAutoConsoleVariableRef CVarNaniteRayTracingOffscreenMinCutError(
	TEXT("r.RayTracing.Nanite.Offscreen.MinCutError"),
	GNaniteRayTracingOffscreenMinCutError,
	TEXT("Global minimum cut error to control quality for offscreen instances in the ray tracing scene."),
	ECVF_RenderThreadSafe
);

static bool GNaniteRayTracingReferenceInstances = true;
static FAutoConsoleVariableRef CVarNaniteRayTracingReferenceInstances(
	TEXT("r.RayTracing.Nanite.ReferenceInstances"),
	GNaniteRayTracingReferenceInstances,
	TEXT("Whether streaming requests and BLAS LOD should be based on a per-resource 'reference instance'."),
	ECVF_RenderThreadSafe
);

static float GNaniteRayTracingReferenceErrorMinDistance = 100.0f;
static FAutoConsoleVariableRef CVarNaniteRayTracingReferenceErrorMinDistance(
	TEXT("r.RayTracing.Nanite.ReferenceInstances.MinDistance"),
	GNaniteRayTracingReferenceErrorMinDistance,
	TEXT("Minimum distance (in world units) from the camera used when calculating the per-resource reference error. Requires ReferenceInstances.\n")
	TEXT("The reference error is driven by the closest point of the instance bounds, so instances overlapping the camera would otherwise always select full detail regardless of LOD bias or quality scaling.\n")
	TEXT("0 = use the view near plane."),
	ECVF_RenderThreadSafe
);

static bool GNaniteRayTracingBLASCache = true;
static FAutoConsoleVariableRef CVarNaniteRayTracingBLASCache(
	TEXT("r.RayTracing.Nanite.BLAS.Cache"),
	GNaniteRayTracingBLASCache,
	TEXT("Whether to enable the BLAS cache for Nanite Ray Tracing. Requires ReferenceInstances."),
	ECVF_RenderThreadSafe
);

static float GNaniteRayTracingBLASCacheRelativeErrorTolerance = 0.5f;
static FAutoConsoleVariableRef CVarNaniteRayTracingBLASCacheRelativeErrorTolerance(
	TEXT("r.RayTracing.Nanite.BLAS.Cache.RelativeErrorTolerance"),
	GNaniteRayTracingBLASCacheRelativeErrorTolerance,
	TEXT("Relative error tolerance for BLAS cache hits (0 = exact match, >=1 frozen).\n")
	TEXT("Note that cluster streaming can still trigger BLAS rebuilds regardless of this tolerance."),
	ECVF_RenderThreadSafe
);

static int32 GNaniteRayTracingBLASCacheSizeMB = 64;
static FAutoConsoleVariableRef CVarNaniteRayTracingBLASCacheSizeMB(
	TEXT("r.RayTracing.Nanite.BLAS.Cache.Size"),
	GNaniteRayTracingBLASCacheSizeMB,
	TEXT("Size of the BLAS cache buffer in MB."),
	ECVF_RenderThreadSafe
);

static bool GNaniteRayTracingDriveStreaming = false;
static FAutoConsoleVariableRef CVarNaniteRayTracingDriveStreaming(
	TEXT("r.RayTracing.Nanite.DriveStreaming"),
	GNaniteRayTracingDriveStreaming,
	TEXT("Whether to drive Nanite streaming based on instances in ray tracing scene using Nanite Ray Tracing."),
	ECVF_RenderThreadSafe
);

static int32 GNaniteRayTracingMaxNumVertices = 16 * 1024 * 1024;
static FAutoConsoleVariableRef CVarNaniteRayTracingMaxNumVertices(
	TEXT("r.RayTracing.Nanite.StreamOut.MaxNumVertices"),
	GNaniteRayTracingMaxNumVertices,
	TEXT("Max number of vertices to stream out per frame."),
	ECVF_RenderThreadSafe
);

static int32 GNaniteRayTracingMaxNumIndices = 64 * 1024 * 1024;
static FAutoConsoleVariableRef CVarNaniteRayTracingMaxNumIndices(
	TEXT("r.RayTracing.Nanite.StreamOut.MaxNumIndices"),
	GNaniteRayTracingMaxNumIndices,
	TEXT("Max number of indices to stream out per frame."),
	ECVF_RenderThreadSafe
);

static int32 GNaniteRayTracingMaxBuiltPrimitivesPerFrame = 8 * 1024 * 1024;
static FAutoConsoleVariableRef CVarNaniteRayTracingMaxBuiltPrimitivesPerFrame(
	TEXT("r.RayTracing.Nanite.MaxBuiltPrimitivesPerFrame"),
	GNaniteRayTracingMaxBuiltPrimitivesPerFrame,
	TEXT("Limit number of BLAS built per frame based on a budget defined in terms of maximum number of triangles."),
	ECVF_RenderThreadSafe
);

static int32 GNaniteRayTracingMaxStagingBufferSizeMB = 1024;
static FAutoConsoleVariableRef CVarNaniteRayTracingMaxStagingBufferSizeMB(
	TEXT("r.RayTracing.Nanite.MaxStagingBufferSizeMB"),
	GNaniteRayTracingMaxStagingBufferSizeMB,
	TEXT("Limit the size of the staging buffer used during stream out (lower values can cause updates to be throttled)\n")
	TEXT("Default   = 1024 MB.\n")
	TEXT("Max value = 2048 MB."),
	FConsoleVariableDelegate::CreateLambda(
		[](IConsoleVariable*)
		{
			// D3D12 limits resources to 2048MB.
			GNaniteRayTracingMaxStagingBufferSizeMB = FMath::Min(GNaniteRayTracingMaxStagingBufferSizeMB, 2048);
		}
	),
	ECVF_RenderThreadSafe
);

static int32 GNaniteRayTracingBLASScratchSizeMultipleMB = 64;
static FAutoConsoleVariableRef CVarNaniteRayTracingBLASScratchSizeMultipleMB(
	TEXT("r.RayTracing.Nanite.BLASScratchSizeMultipleMB"),
	GNaniteRayTracingBLASScratchSizeMultipleMB,
	TEXT("Round the size of the BLAS build scratch buffer to be a multiple of this value.\n")
	TEXT("This helps maintain consistent memory usage and prevent memory usage spikes.\n")
	TEXT("Default = 64 MB."),
	ECVF_RenderThreadSafe
);

static bool GNaniteRayTracingProfileStreamOut = false;
static FAutoConsoleVariableRef CVarNaniteRayTracingProfileStreamOut(
	TEXT("r.RayTracing.Nanite.ProfileStreamOut"),
	GNaniteRayTracingProfileStreamOut,
	TEXT("[Development only] Stream out pending requests every frame in order to measure performance."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteRayTracingCLASBufferSizeMB(
	TEXT("r.RayTracing.Nanite.CLASBufferSize"),
	512,
	TEXT("Limit the size of the CLAS Buffer\n")
	TEXT("Max value = 2048 MB."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteRayTracingCLASAllocationSize(
	TEXT("r.RayTracing.Nanite.CLASAllocationSize"),
	16384,
	TEXT("Size of allocated chunks in the CLAS buffer. CLASes will be greedily fit into these chunks.\n")
	TEXT("Clamped and aligned internally to minimum required CLAS size."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteRayTracingCLASInitialMaxGeometryIndex(
	TEXT("r.RayTracing.Nanite.CLASInitialMaxGeometryIndex"),
	4,
	TEXT("Initial highest geometry index the Nanite ray tracing CLAS pool is sized for.\n")
	TEXT("Growing it at runtime can lead to expensive CLAS pool resizes that invalidate all resident CLAS - set this high enough to cover your content to avoid that."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteRayTracingCLASInitialMaxUniqueGeometryCount(
	TEXT("r.RayTracing.Nanite.CLASInitialMaxUniqueGeometryCount"),
	4,
	TEXT("Initial maximum number of unique geometries (material sections) referenced by a single Nanite cluster the CLAS pool is sized for.\n")
	TEXT("Growing it at runtime can lead to expensive CLAS pool resizes that invalidate all resident CLAS - set this high enough to cover your content to avoid that."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarNaniteRayTracingVoxelBillboardCoverageScale(
	TEXT("r.RayTracing.Nanite.VoxelBillboardCoverageScale"),
	1.0f,
	TEXT("Scales the estimated coverage the billboards standing in for voxel clusters are sized to (0..1 after scaling).\n")
	TEXT("Applied when the CLAS are built, so changes only show up for newly streamed pages (see r.Nanite.Streaming.ResetStreamingPool)."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteRayTracingMaxPageInstallBatchSize(
	TEXT("r.RayTracing.Nanite.MaxPageInstallBatchSize"),
	32,
	TEXT("Max number of pages to install per batch (clamped to minimum 1).\n")
	TEXT("Higher allows more potential parallelism for the GPU, but requires (often significantly) more scratch VRAM space."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarNaniteRayTracingCLASQualityScaling(
	TEXT("r.RayTracing.Nanite.CLAS.QualityScaling"),
	true,
	TEXT("Automatically scale ray tracing LOD when the CLAS pool cannot satisfy demand."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarNaniteRayTracingCLASQualityScalingMinScale(
	TEXT("r.RayTracing.Nanite.CLAS.QualityScaling.MinScale"),
	0.3f,
	TEXT("Quality scaling will never go below this limit. 1.0 disables any scaling."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarNaniteRayTracingCLASQualityScalingLowThresholdPercentage(
	TEXT("r.RayTracing.Nanite.CLAS.QualityScaling.LowThresholdPercentage"),
	70.0f,
	TEXT("Adjust quality up whenever the CLAS pool load percentage goes below this threshold."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarNaniteRayTracingCLASQualityScalingHighThresholdPercentage(
	TEXT("r.RayTracing.Nanite.CLAS.QualityScaling.HighThresholdPercentage"),
	85.0f,
	TEXT("Adjust quality down whenever the CLAS pool load percentage goes above this threshold."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteRayTracingMaxAppendInstances(
	TEXT("r.RayTracing.Nanite.MaxAppendInstances"),
	10000,
	TEXT("Number of TLAS instance slots reserved per layer/view for Nanite assembly part instances.\n")
	TEXT("Part instances beyond this budget are dropped for the frame."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarNaniteRayTracingDebug(
	TEXT("r.RayTracing.Nanite.Debug"),
	false,
	TEXT("Whether to show Nanite Ray Tracing debug info."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarNaniteRayTracingDebugHistograms(
	TEXT("r.RayTracing.Nanite.Debug.Histograms"),
	false,
	TEXT("Whether to show size distribution histograms in debug output."),
	ECVF_RenderThreadSafe
);

#if DO_CHECK
static TAutoConsoleVariable<int32> CVarNaniteRayTracingDebugVerificationLevel(
	TEXT("r.RayTracing.Nanite.Debug.VerificationLevel"),
	1,
	TEXT("Additional debug verification. 0: Off, 1: Light, 2: Heavy."),
	ECVF_RenderThreadSafe
);
#endif // DO_CHECK

static float GetCLASQualityScalingMinScale()
{
	return FMath::Clamp(CVarNaniteRayTracingCLASQualityScalingMinScale.GetValueOnRenderThread(), 0.01f, 1.0f);
}

DECLARE_GPU_STAT(NaniteRayTracing);

DECLARE_STATS_GROUP(TEXT("Nanite RayTracing"), STATGROUP_NaniteRayTracing, STATCAT_Advanced);

DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("In-flight Updates"), STAT_NaniteRayTracingInFlightUpdates, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Stream Out Requests"), STAT_NaniteRayTracingStreamOutRequests, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Failed Stream Out Requests"), STAT_NaniteRayTracingFailedStreamOutRequests, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Scheduled Builds"), STAT_NaniteRayTracingScheduledBuilds, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Scheduled Builds - Num Primitives"), STAT_NaniteRayTracingScheduledBuildsNumPrimitives, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Pending Builds"), STAT_NaniteRayTracingPendingBuilds, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("Auxiliary Data Buffer"), STAT_NaniteRayTracingAuxiliaryDataBuffer, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("Staging Auxiliary Data Buffer"), STAT_NaniteRayTracingStagingAuxiliaryDataBuffer, STATGROUP_NaniteRayTracing);

DECLARE_MEMORY_STAT(TEXT("CLAS Allocated Size"), STAT_NaniteRayTracingCLASAllocatedSize, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("CLAS Required Size"), STAT_NaniteRayTracingCLASRequiredSize, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("CLAS Requested Size"), STAT_NaniteRayTracingCLASRequestedSize, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("CLAS Buffer Size"), STAT_NaniteRayTracingCLASBufferSize, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("Staging Size"), STAT_NaniteRayTracingStagingSize, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("Scratch Size"), STAT_NaniteRayTracingScratchSize, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("CLAS Builds"), STAT_NaniteRayTracingCLASBuilds, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("CLAS Allocation Failures"), STAT_NaniteRayTracingCLASAllocationFailures, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("CLAS Budget Deferrals"), STAT_NaniteRayTracingCLASBudgetDeferrals, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("CLAS Reclaimed"), STAT_NaniteRayTracingCLASReclaimed, STATGROUP_NaniteRayTracing);
DECLARE_FLOAT_COUNTER_STAT(TEXT("CLAS Quality Scale"), STAT_NaniteRayTracingCLASQualityScale, STATGROUP_NaniteRayTracing);

DECLARE_DWORD_COUNTER_STAT(TEXT("BLAS Builds"), STAT_NaniteRayTracingBLASBuilds, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("BLAS Resident Clusters"), STAT_NaniteRayTracingBLASResidentClusters, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("BLAS Max Cut Clusters"), STAT_NaniteRayTracingBLASMaxCutClusters, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("BLAS Max Total CLAS Count"), STAT_NaniteRayTracingBLASMaxTotalCLASCount, STATGROUP_NaniteRayTracing);
DECLARE_DWORD_COUNTER_STAT(TEXT("BLAS Max CLAS Per BLAS Count"), STAT_NaniteRayTracingBLASMaxCLASPerBLASCount, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("BLAS Build Result Max Size"), STAT_NaniteRayTracingBLASBuildResultMaxSize, STATGROUP_NaniteRayTracing);
DECLARE_MEMORY_STAT(TEXT("BLAS Build Scratch Size"), STAT_NaniteRayTracingBLASBuildScratchSize, STATGROUP_NaniteRayTracing);

static constexpr uint32 GMinAuxiliaryBufferEntries = 4 * 1024 * 1024; // buffer size will be 16MB
static constexpr uint32 GDisabledMinAuxiliaryBufferEntries = 8; // used when Nanite Ray Tracing is not enabled

static constexpr uint32 GResourceLimitSizeMB = 2 * 1024;
static constexpr uint32 GResourceLimitSize = GResourceLimitSizeMB * 1024 * 1024;

namespace Nanite
{
	// Helper for setting required permutations and parameters for debug stats
	template <typename ShaderType>
	static void SetStatsArgsAndPermutation(FRDGBufferUAVRef StatsBufferUAV, typename ShaderType::FParameters* OutPassParameters, typename ShaderType::FPermutationDomain& OutPermutationVector)
	{
		OutPassParameters->OutStatsBuffer = StatsBufferUAV;
		OutPermutationVector.template Set<typename ShaderType::FGenerateStatsDim>(StatsBufferUAV != nullptr);
	}

	class FNaniteRayTracingGlobalShader : public FNaniteGlobalShader
	{
	public:
		FNaniteRayTracingGlobalShader() = default;
		FNaniteRayTracingGlobalShader(const ShaderMetaType::CompiledShaderInitializerType& Initializer)
			: FNaniteGlobalShader(Initializer)
		{
		}

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			return IsRayTracingEnabledForProject(Parameters.Platform)
				&& !FDataDrivenShaderPlatformInfo::GetSupportsNaniteVisBufferAtomics32(Parameters.Platform)
				&& FNaniteGlobalShader::ShouldCompilePermutation(Parameters);
		}
	};

	class FNaniteRayTracingCLASGlobalShader : public FNaniteRayTracingGlobalShader
	{
	public:
		FNaniteRayTracingCLASGlobalShader() = default;
		FNaniteRayTracingCLASGlobalShader(const ShaderMetaType::CompiledShaderInitializerType& Initializer)
			: FNaniteRayTracingGlobalShader(Initializer)
		{
		}

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			if (!FDataDrivenShaderPlatformInfo::GetSupportsRayTracingClusterOps(Parameters.Platform))
			{
				return false;
			}

			return FNaniteRayTracingGlobalShader::ShouldCompilePermutation(Parameters);
		}
	};

	BEGIN_SHADER_PARAMETER_STRUCT(FRayTracingQueueParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FQueueState>, QueueState)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, Nodes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, CandidateClusters)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, CandidateRangeHeaders)
		SHADER_PARAMETER(uint32, MaxNodes)
		SHADER_PARAMETER(uint32, MaxCandidateClusters)
	END_SHADER_PARAMETER_STRUCT()

	class FRayTracingStreamingInitQueueCS : public FNaniteRayTracingGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FRayTracingStreamingInitQueueCS);
		SHADER_USE_PARAMETER_STRUCT(FRayTracingStreamingInitQueueCS, FNaniteRayTracingGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_INCLUDE(FRayTracingQueueParameters, QueueParameters)
			SHADER_PARAMETER_STRUCT_INCLUDE(FRayTracingLoadBalancer::FShaderParameters, LoadBalancerParameters)

			SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FStreamingTraversalRequest>, StreamingTraversalRequests)
			SHADER_PARAMETER(uint32, NumStreamingTraversalRequests)
		END_SHADER_PARAMETER_STRUCT()

		class FUseReferenceInstancesDim : SHADER_PERMUTATION_BOOL("USE_REFERENCE_INSTANCES");
		using FPermutationDomain = TShaderPermutationDomain<FUseReferenceInstancesDim>;

		static int32 GetThreadGroupSize(FPermutationDomain PermutationVector)
		{
			if (PermutationVector.Get<FUseReferenceInstancesDim>())
			{
				return 64;
			}
			else
			{
				return FRayTracingLoadBalancer::ThreadGroupSize;
			}
		}

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			FRayTracingLoadBalancer::SetShaderDefines(OutEnvironment);

			const FPermutationDomain PermutationVector(Parameters.PermutationId);
			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), GetThreadGroupSize(PermutationVector));
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FRayTracingStreamingInitQueueCS, "/Engine/Private/Nanite/NaniteRayTracing.usf", "InitQueueCS", SF_Compute);

	struct FNaniteRayTracingStreamingTraversalCS : public FNaniteRayTracingGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingStreamingTraversalCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingStreamingTraversalCS, FNaniteRayTracingGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, HierarchyBuffer)
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, ClusterPageData)
			SHADER_PARAMETER(FIntVector4, PageConstants)

			SHADER_PARAMETER_STRUCT_INCLUDE(FRayTracingQueueParameters, QueueParameters)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, CurrentNodeIndirectArgs)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, NextNodeIndirectArgs)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, OutStreamingRequests)
			SHADER_PARAMETER(uint32, StreamingRequestsBufferVersion)
			SHADER_PARAMETER(uint32, StreamingRequestsBufferSize)

			SHADER_PARAMETER(uint32, RenderFlags)

			SHADER_PARAMETER(float, MinCutError)
			SHADER_PARAMETER(float, OffscreenMinCutError)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ReferenceErrors)
			SHADER_PARAMETER(uint32, UseReferenceErrors)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FStreamingTraversalRequest>, StreamingTraversalRequests)
			SHADER_PARAMETER(uint32, NumStreamingTraversalRequests)

			SHADER_PARAMETER(uint32, NodeLevel)
			SHADER_PARAMETER(uint32, NodeCullAdaptiveFanoutGroupBudget)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FPackedNaniteView>, PackedNaniteViews)

			SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)

			RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
		END_SHADER_PARAMETER_STRUCT()

		class FUseReferenceInstancesDim : SHADER_PERMUTATION_BOOL("USE_REFERENCE_INSTANCES");
		using FPermutationDomain = TShaderPermutationDomain<FUseReferenceInstancesDim>;

		static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("NANITE_HIERARCHY_TRAVERSAL"), 1);
			OutEnvironment.SetDefine(TEXT("CULLING_TYPE"), NANITE_CULLING_TYPE_NODES);
			OutEnvironment.SetDefine(TEXT("NANITE_TRAVERSAL_OUTPUT_CLUSTERS"), 0);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingStreamingTraversalCS, "/Engine/Private/Nanite/NaniteRayTracing.usf", "NaniteRayTracingStreamingTraversalCS", SF_Compute);

	class FNaniteRayTracingCalculateReferenceErrorCS : public FNaniteRayTracingGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingCalculateReferenceErrorCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingCalculateReferenceErrorCS, FNaniteRayTracingGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
			SHADER_PARAMETER_STRUCT_INCLUDE(FRayTracingLoadBalancer::FShaderParameters, LoadBalancerParameters)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FPackedNaniteView>, PackedNaniteViews)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWReferenceErrors)

			SHADER_PARAMETER(float, MinCutError)
			SHADER_PARAMETER(float, OffscreenMinCutError)
			SHADER_PARAMETER(float, ReferenceErrorMinDistance)
			SHADER_PARAMETER(float, RcpQualityScale)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static constexpr int32 ThreadGroupSize = FRayTracingLoadBalancer::ThreadGroupSize;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			FRayTracingLoadBalancer::SetShaderDefines(OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingCalculateReferenceErrorCS, "/Engine/Private/Nanite/NaniteRayTracing.usf", "CalculateReferenceErrorCS", SF_Compute);

	class FNaniteRayTracingStreamOutClusterCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingStreamOutClusterCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingStreamOutClusterCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FClusterStreamOutRequest>, StreamOutRequests)
			SHADER_PARAMETER(uint32, NumStreamOutRequests)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, ResourceAddresses)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, SegmentMappingBuffer)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWVertexBuffer)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWIndexBuffer)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWGeometryIndexAndFlagsBuffer)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWClusterCount)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<RAYTRACING_CLUSTER_OPS_BUILD_CLAS_DESC>, RWCLASBuildDescs)

			SHADER_PARAMETER(uint32, MaxGeometryIndex)
			SHADER_PARAMETER(float, VoxelBillboardCoverageScale)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, ClusterPageData)
			SHADER_PARAMETER(FIntVector4, PageConstants)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutStatsBuffer)
		END_SHADER_PARAMETER_STRUCT()

		class FGenerateStatsDim : SHADER_PERMUTATION_BOOL("NANITERT_GENERATE_STATS");
		using FPermutationDomain = TShaderPermutationDomain<FGenerateStatsDim>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingStreamOutClusterCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "StreamOutClusterCS", SF_Compute);

	class FNaniteRayTracingResetAllocatorCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingResetAllocatorCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingResetAllocatorCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RWAllocator)
			SHADER_PARAMETER(uint32, NumBlocks)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingResetAllocatorCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "ResetAllocatorCS", SF_Compute);

	class FNaniteRayTracingClampAllocatorCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingClampAllocatorCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingClampAllocatorCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RWAllocator)
			SHADER_PARAMETER(uint32, NumBlocks)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingClampAllocatorCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "ClampAllocatorCS", SF_Compute);

	class FNaniteRayTracingAllocateClusterCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingAllocateClusterCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingAllocateClusterCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FAllocateClustersRequest>, AllocateClustersRequests)
			SHADER_PARAMETER(uint32, NumAllocateClustersRequests)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CLASSizes)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, CLASAddresses)
			SHADER_PARAMETER(uint32, NumCLAS)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, ResourceAddresses)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RWAllocator)
			SHADER_PARAMETER(uint32, BlockSize)
			SHADER_PARAMETER(uint32, PoolNumBlocks)
			SHADER_PARAMETER(uint32, CLASBufferSize)
			SHADER_PARAMETER(uint32, CLASAlignment)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWMoveCount)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<GPU_VIRTUAL_ADDRESS>, RWSrcAddresses)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<GPU_VIRTUAL_ADDRESS>, RWDstAddresses)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWPageDataBuffer)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWCLASData)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FNaniteRayTracingPageAllocationResult>, RWPageAllocationResults)
			SHADER_PARAMETER(uint32, MaxPageAllocationResults)
			SHADER_PARAMETER(uint32, BaseResultIndex)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingAllocateClusterCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "AllocateClusterCS", SF_Compute);

	class FNaniteRayTracingFreeClusterCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingFreeClusterCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingFreeClusterCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFreeClustersRequest>, FreeClustersRequests)
			SHADER_PARAMETER(uint32, NumFreeClustersRequests)

			SHADER_PARAMETER(uint32, NumCLAS)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RWAllocator)
			SHADER_PARAMETER(uint32, BlockSize)
			SHADER_PARAMETER(uint32, PoolNumBlocks)
			SHADER_PARAMETER(uint32, CLASBufferSize)
			SHADER_PARAMETER(uint32, CLASAlignment)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWPageDataBuffer)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWCLASData)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingFreeClusterCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "FreeClusterCS", SF_Compute);

	class FRayTracingGeometryClusterCutInitQueueCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FRayTracingGeometryClusterCutInitQueueCS);
		SHADER_USE_PARAMETER_STRUCT(FRayTracingGeometryClusterCutInitQueueCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_INCLUDE(FRayTracingQueueParameters, QueueParameters)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FGeometryClusterCutRequest>, CutRequests)
			SHADER_PARAMETER(uint32, NumCutRequests)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, ResourceAddressesBuffer)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FNaniteRayTracingASCacheEntry>, BLASCacheAllocationTable)
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BLASRebuildFlags)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWBLASData)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWBLASClusterCounts)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ReferenceErrors)

			SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutStatsBuffer)
		END_SHADER_PARAMETER_STRUCT()

		class FGenerateStatsDim : SHADER_PERMUTATION_BOOL("NANITERT_GENERATE_STATS");
		using FPermutationDomain = TShaderPermutationDomain<FGenerateStatsDim>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FRayTracingGeometryClusterCutInitQueueCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "InitQueueCS", SF_Compute);

	class FNaniteRayTracingMarkBLASCacheMissesCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingMarkBLASCacheMissesCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingMarkBLASCacheMissesCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FGeometryClusterCutRequest>, CutRequests)
			SHADER_PARAMETER(uint32, NumCutRequests)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FNaniteRayTracingASCacheEntry>, BLASCacheAllocationTable)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FNaniteRayTracingASCacheMetadata>, BLASCacheMetadata)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ReferenceErrors)
			SHADER_PARAMETER(uint32, BLASCacheEnabled)
			SHADER_PARAMETER(float, CacheRelativeErrorTolerance)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWBLASRebuildFlags)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingMarkBLASCacheMissesCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "MarkBLASCacheMissesCS", SF_Compute);

	struct FNaniteRayTracingGeometryClusterCutTraversalCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingGeometryClusterCutTraversalCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingGeometryClusterCutTraversalCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, HierarchyBuffer)
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, ClusterPageData)
			SHADER_PARAMETER(FIntVector4, PageConstants)

			SHADER_PARAMETER_STRUCT_INCLUDE(FRayTracingQueueParameters, QueueParameters)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, CurrentNodeIndirectArgs)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, NextNodeIndirectArgs)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, OutClusterCullArgs)

			SHADER_PARAMETER(float, MinCutError)
			SHADER_PARAMETER(uint32, NodeLevel)
			SHADER_PARAMETER(uint32, NodeCullAdaptiveFanoutGroupBudget)

			SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)

			RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FGeometryClusterCutRequest>, CutRequests)
			SHADER_PARAMETER(uint32, NumCutRequests)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, PageDataBuffer)
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, CLASDataBuffer)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ReferenceErrors)
			SHADER_PARAMETER(uint32, UseReferenceErrors)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<GPU_VIRTUAL_ADDRESS>, RWCLASAddresses)
			SHADER_PARAMETER(uint32, MaxCLASAddresses)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWBLASClusterCounts)
		END_SHADER_PARAMETER_STRUCT()

		class FCullingTypeDim : SHADER_PERMUTATION_SPARSE_INT("CULLING_TYPE", NANITE_CULLING_TYPE_NODES, NANITE_CULLING_TYPE_CLUSTERS); // don't need cluster permutation
		using FPermutationDomain = TShaderPermutationDomain<FCullingTypeDim>;

		static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("NANITE_HIERARCHY_TRAVERSAL"), 1);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingGeometryClusterCutTraversalCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "HierarchyTraversalCS", SF_Compute);

	class FNaniteRayTracingCompactBLASBuildsCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingCompactBLASBuildsCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingCompactBLASBuildsCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FGeometryClusterCutRequest>, CutRequests)
			SHADER_PARAMETER(uint32, NumCutRequests)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, ResourceAddressesBuffer)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BLASClusterCounts)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWBLASData)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWBLASCountBuffer)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<RAYTRACING_CLUSTER_OPS_BUILD_BLAS_DESC>, RWBLASBuildBuffer)

			SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutStatsBuffer)
		END_SHADER_PARAMETER_STRUCT()

		class FGenerateStatsDim : SHADER_PERMUTATION_BOOL("NANITERT_GENERATE_STATS");
		using FPermutationDomain = TShaderPermutationDomain<FGenerateStatsDim>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingCompactBLASBuildsCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "CompactBLASBuildsCS", SF_Compute);

	class FNaniteRayTracingAllocateBLASCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingAllocateBLASCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingAllocateBLASCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BLASSizes)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, BLASAddresses)
			SHADER_PARAMETER(uint32, NumBLAS)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<GPU_VIRTUAL_ADDRESS>, ResourceAddresses)

			SHADER_PARAMETER(uint32, BLASAlignment)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWMoveCount)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<GPU_VIRTUAL_ADDRESS>, RWSrcAddresses)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<GPU_VIRTUAL_ADDRESS>, RWDstAddresses)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FGeometryClusterCutRequest>, CutRequests)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ReferenceErrors)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWBLASData)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWBLASCacheRequest)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, RWResourceData)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FNaniteRayTracingASCacheMetadata>, RWBLASCacheMetadata)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FNaniteRayTracingASCacheEntry>, BLASCacheAllocationTable)
			SHADER_PARAMETER(uint32, BLASCacheEnabled)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutStatsBuffer)
		END_SHADER_PARAMETER_STRUCT()

		class FGenerateStatsDim : SHADER_PERMUTATION_BOOL("NANITERT_GENERATE_STATS");
		using FPermutationDomain = TShaderPermutationDomain<FGenerateStatsDim>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingAllocateBLASCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "AllocateBLASCS", SF_Compute);

	class FNaniteRayTracingDebugCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingDebugCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingDebugCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_INCLUDE(ShaderPrint::FShaderParameters, ShaderPrint)

			SHADER_PARAMETER(uint32, CLASPoolBlockSize)
			SHADER_PARAMETER(uint32, CLASPoolNumBlocks)
			SHADER_PARAMETER(uint32, CLASNumRequiredBlocks)
			SHADER_PARAMETER(uint32, CLASBufferSize)
			SHADER_PARAMETER(uint32, NumCLAS)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, CLASAllocator)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CLASHistogram)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CLASSizeSum)

			SHADER_PARAMETER(uint32, BLASCacheBufferSize)
			SHADER_PARAMETER(uint32, BLASStagingBufferSize)
			SHADER_PARAMETER(uint32, NumBLAS)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BLASHistogram)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, StatsBuffer)

			SHADER_PARAMETER(uint32, MaxAppendInstances)

			SHADER_PARAMETER(uint32, ShowHistograms)

			SHADER_PARAMETER(float, QualityScale)
			SHADER_PARAMETER(float, MinQualityScale)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingDebugCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "DebugCS", SF_Compute);

	class FNaniteRayTracingDebugHistogramCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingDebugHistogramCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingDebugHistogramCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, ASDataBuffer)
			SHADER_PARAMETER(uint32, NumAS)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWHistogram)
			SHADER_PARAMETER(FVector2f, HistogramScaleBias)
			SHADER_PARAMETER(uint32, HistogramSize)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWSizeSum)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;

		static const uint32 ThreadGroupSize = 64;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			ShaderPrint::ModifyCompilationEnvironment(Parameters.Platform, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingDebugHistogramCS, "/Engine/Private/Nanite/NaniteClusterRayTracing.usf", "DebugHistogramCS", SF_Compute);

#if !UE_BUILD_SHIPPING

	class FNaniteRayTracingAppendInstancesFeedbackCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingAppendInstancesFeedbackCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingAppendInstancesFeedbackCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AppendInstanceAllocator)
			SHADER_PARAMETER(uint32, MaxAppendInstances)

			SHADER_PARAMETER_STRUCT_INCLUDE(GPUMessage::FParameters, GPUMessageParams)
			SHADER_PARAMETER(uint32, StatusMessageId)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutStatsBuffer)
		END_SHADER_PARAMETER_STRUCT()

		class FGenerateStatsDim : SHADER_PERMUTATION_BOOL("NANITERT_GENERATE_STATS");
		using FPermutationDomain = TShaderPermutationDomain<FGenerateStatsDim>;
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingAppendInstancesFeedbackCS, "/Engine/Private/Nanite/NaniteRayTracingInstances.usf", "NaniteRayTracingAppendInstancesFeedbackCS", SF_Compute);

	class FNaniteRayTracingAppendInstancesFeedbackStatus : public FRenderResource
	{
	public:
		virtual void InitRHI(FRHICommandListBase& RHICmdList) override;
		virtual void ReleaseRHI() override;

		uint32 GetStatusMessageId() const { return StatusFeedbackSocket.GetMessageId().GetIndex(); }

	private:
		static constexpr double OverflowWarningSeconds = 2.0;

		// Tracks the worst append instance overflow seen recently. 
		// One sample arrives per layer/view instance buffer build, so keep track of overflow rather than keeping the lastest sample
		// otherwise a layer that fits could overwrite a layer that overflowed in the same frame.
		struct FOverflowState
		{
			double LatestOverflowTime = -MAX_dbl;
			uint32 LatestOverflowPeak = 0;
			uint32 LatestCapacity = 0;
			uint32 HighWaterMark = 0;

			// Returns true when this sample raises the overflow high water mark, ie. it is worth logging once.
			bool Update(const uint32 AllocatedEntries, const uint32 MaxEntries)
			{
				bool bNewHighWaterMark = false;

				if (AllocatedEntries > MaxEntries)
				{
					LatestOverflowTime = FPlatformTime::Seconds();
					LatestOverflowPeak = AllocatedEntries;
					LatestCapacity = MaxEntries;
					bNewHighWaterMark = AllocatedEntries > HighWaterMark;
				}

				HighWaterMark = FMath::Max(HighWaterMark, AllocatedEntries);

				return bNewHighWaterMark;
			}
		};

		GPUMessage::FSocket StatusFeedbackSocket;
		FDelegateHandle ScreenMessageDelegate;

		FOverflowState OverflowState;

		// Messages are received on the render thread while the on screen message delegate is broadcast from the game thread.
		FCriticalSection OverflowStateSection;
	};

	TGlobalResource<FNaniteRayTracingAppendInstancesFeedbackStatus> GNaniteRayTracingAppendInstancesFeedbackStatus;

	void FNaniteRayTracingAppendInstancesFeedbackStatus::InitRHI(FRHICommandListBase& RHICmdList)
	{
		if (!ScreenMessageDelegate.IsValid())
		{
			// TODO: Should be FRendererOnScreenNotification::Get(). Temporary workaround for singleton initialization issue.
			//		The problem is that this status object is a global resource, released by the system after the FRendererOnScreenNotification singleton is destroyed.
			// WARNING: FCoreDelegates::OnGetOnScreenMessages is invoked from the Game Thread!
			ScreenMessageDelegate = FCoreDelegates::OnGetOnScreenMessages.AddLambda([this](TMultiMap<FCoreDelegates::EOnScreenMessageSeverity, FText>& OutMessages)
				{
					const double CurrentTime = FPlatformTime::Seconds();

					FScopeLock Lock(&OverflowStateSection);

					if (CurrentTime - OverflowState.LatestOverflowTime < OverflowWarningSeconds)
					{
						OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(
							TEXT("Ray tracing scene append instances overflow detected: %u / %u (high water mark %u), ")
							TEXT("increase 'r.RayTracing.Nanite.MaxAppendInstances' to prevent potential visual artifacts."),
							OverflowState.LatestOverflowPeak, OverflowState.LatestCapacity, OverflowState.HighWaterMark)));
					}
				});
		}

		StatusFeedbackSocket = GPUMessage::RegisterHandler(TEXT("NaniteRayTracing.AppendInstancesFeedback"),
			[this](GPUMessage::FReader Message)
			{
				const uint32 AllocatedEntries = Message.Read<uint32>(0);
				const uint32 MaxEntries = Message.Read<uint32>(0);

				bool bNewHighWaterMark = false;
				{
					FScopeLock Lock(&OverflowStateSection);
					bNewHighWaterMark = OverflowState.Update(AllocatedEntries, MaxEntries);
				}

				if (bNewHighWaterMark)
				{
					UE_LOGF(LogRenderer, Warning, "Limit of ray tracing scene append instances exceeded (%u / %u). Increase r.RayTracing.Nanite.MaxAppendInstances to prevent potential visual artifacts.", AllocatedEntries, MaxEntries);
				}
			});
	}

	void FNaniteRayTracingAppendInstancesFeedbackStatus::ReleaseRHI()
	{
		StatusFeedbackSocket.Reset();

		FCoreDelegates::OnGetOnScreenMessages.Remove(ScreenMessageDelegate);
		ScreenMessageDelegate.Reset();
	}

	void NaniteRayTracingAppendInstancesFeedback(FRDGBuilder& GraphBuilder, FGlobalShaderMap* ShaderMap, FRDGBufferRef AppendInstanceAllocator, uint32 MaxAppendInstances, FRDGBufferUAVRef OutStatsBufferUAV, ERDGPassFlags ComputePassFlags)
	{
		FNaniteRayTracingAppendInstancesFeedbackCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingAppendInstancesFeedbackCS::FParameters>();
		PassParameters->AppendInstanceAllocator = GraphBuilder.CreateSRV(AppendInstanceAllocator);
		PassParameters->MaxAppendInstances = MaxAppendInstances;
		PassParameters->GPUMessageParams = GPUMessage::GetShaderParameters(GraphBuilder);
		PassParameters->StatusMessageId = GNaniteRayTracingAppendInstancesFeedbackStatus.GetStatusMessageId();

		FNaniteRayTracingAppendInstancesFeedbackCS::FPermutationDomain PermutationVector;
		SetStatsArgsAndPermutation<FNaniteRayTracingAppendInstancesFeedbackCS>(OutStatsBufferUAV, PassParameters, PermutationVector);

		auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingAppendInstancesFeedbackCS>(PermutationVector);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::AppendInstancesFeedback"), ComputePassFlags, ComputeShader, PassParameters, FIntVector(1, 1, 1));
	}

#endif // !UE_BUILD_SHIPPING

	/*
	* Stream out nanite mesh data into buffers in a uncompressed format
	*/
	void FRayTracingManager::StreamOutClusters(
		FRDGBuilder& GraphBuilder,
		FGlobalShaderMap* ShaderMap,
		uint32 NumRequests,
		FRDGBufferRef RequestBuffer,
		FRDGBufferRef ResourceAddressesBuffer,
		FRDGBufferRef SegmentMappingBufferRDG)
	{
		check(StreamOutBuffers);

		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(StreamOutBuffers->ClusterCountBuffer), 0);

		FNaniteRayTracingStreamOutClusterCS::FParameters* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingStreamOutClusterCS::FParameters>();
		PassParams->StreamOutRequests = GraphBuilder.CreateSRV(RequestBuffer);
		PassParams->NumStreamOutRequests = NumRequests;

		PassParams->ResourceAddresses = GraphBuilder.CreateSRV(ResourceAddressesBuffer);
		PassParams->SegmentMappingBuffer = GraphBuilder.CreateSRV(SegmentMappingBufferRDG);

		PassParams->RWVertexBuffer = GraphBuilder.CreateUAV(StreamOutBuffers->ClusterVertexBuffer);
		PassParams->RWIndexBuffer = GraphBuilder.CreateUAV(StreamOutBuffers->ClusterIndexBuffer);
		PassParams->RWGeometryIndexAndFlagsBuffer = GraphBuilder.CreateUAV(StreamOutBuffers->ClusterGeometryIndexAndFlagsBuffer);

		PassParams->RWClusterCount = GraphBuilder.CreateUAV(StreamOutBuffers->ClusterCountBuffer);
		PassParams->RWCLASBuildDescs = GraphBuilder.CreateUAV(StreamOutBuffers->ClusterBuildDescBuffer);

		PassParams->MaxGeometryIndex = MaxGeometryIndex;
		PassParams->VoxelBillboardCoverageScale = FMath::Max(0.0f, CVarNaniteRayTracingVoxelBillboardCoverageScale.GetValueOnRenderThread());

		PassParams->ClusterPageData = Nanite::GStreamingManager.GetClusterPageDataSRV(GraphBuilder);
		PassParams->PageConstants.X = 0;
		PassParams->PageConstants.Y = Nanite::GStreamingManager.GetMaxStreamingPages();

		FNaniteRayTracingStreamOutClusterCS::FPermutationDomain PermutationVector;
		SetStatsArgsAndPermutation<FNaniteRayTracingStreamOutClusterCS>(StatsBufferUAV, PassParams, PermutationVector);

		auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingStreamOutClusterCS>(PermutationVector);
		FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(NumRequests, FNaniteRayTracingStreamOutClusterCS::ThreadGroupSize);

		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::StreamOutClusters"), ComputeShader, PassParams, GroupCount);
	}

	static FRDGBufferRef ResizeBufferIfNeeded(FRDGBuilder& GraphBuilder, TRefCountPtr<FRDGPooledBuffer>& ExternalBuffer, FRDGBufferDesc BufferDesc, const TCHAR* Name, bool bCopy, EAllowShrinking AllowShrinking)
	{
		if (!ExternalBuffer)
		{
			FRDGBuffer* InternalBufferNew = GraphBuilder.CreateBuffer(BufferDesc, Name);
			ExternalBuffer = GraphBuilder.ConvertToExternalBuffer(InternalBufferNew);
			return InternalBufferNew;
		}

		FRDGBufferRef BufferRDG = GraphBuilder.RegisterExternalBuffer(ExternalBuffer);

		if (BufferDesc.GetSize() > BufferRDG->GetSize()) // grow
		{
			FRDGBufferRef SrcBufferRDG = BufferRDG;

			BufferRDG = GraphBuilder.CreateBuffer(BufferDesc, Name);
			ExternalBuffer = GraphBuilder.ConvertToExternalBuffer(BufferRDG);

			if (bCopy)
			{
				AddCopyBufferPass(GraphBuilder, BufferRDG, SrcBufferRDG);
			}
		}
		else if (AllowShrinking == EAllowShrinking::Yes && BufferDesc.GetSize() < BufferRDG->GetSize() / 2) // shrink
		{
			FRDGBufferRef SrcBufferRDG = BufferRDG;

			BufferRDG = GraphBuilder.CreateBuffer(BufferDesc, Name);
			ExternalBuffer = GraphBuilder.ConvertToExternalBuffer(BufferRDG);

			if (bCopy)
			{
				AddCopyBufferPass(GraphBuilder, BufferRDG, 0, SrcBufferRDG, 0, BufferDesc.GetSize());
			}
		}

		return BufferRDG;
	}

	static FRDGBufferRef ResizeStructuredBufferIfNeeded(FRDGBuilder& GraphBuilder, TRefCountPtr<FRDGPooledBuffer>& ExternalBuffer, uint32 BytesPerElement, uint32 NumElements, const TCHAR* Name, bool bCopy, EAllowShrinking AllowShrinking)
	{
		return ResizeBufferIfNeeded(GraphBuilder, ExternalBuffer, FRDGBufferDesc::CreateStructuredDesc(BytesPerElement, NumElements), Name, bCopy, AllowShrinking);
	}

	static FRDGBufferRef ResizeByteAddressBufferIfNeeded(FRDGBuilder& GraphBuilder, TRefCountPtr<FRDGPooledBuffer>& ExternalBuffer, uint32 ByteAddressBufferSize, const TCHAR* Name, bool bCopy, EAllowShrinking AllowShrinking)
	{
		return ResizeBufferIfNeeded(GraphBuilder, ExternalBuffer, FRDGBufferDesc::CreateByteAddressDesc(ByteAddressBufferSize), Name, bCopy, AllowShrinking);
	}

	static uint32 GetAuxiliaryEntrySize()
	{
		return NaniteAssembliesSupported() ? sizeof(FUintVector2) : sizeof(uint32);
	}

	static uint32 CalculateAuxiliaryDataSizeInUints(uint32 NumTriangles)
	{
		return NumTriangles; // (one uint per triangle)
	}

	FRayTracingManager::FRayTracingManager()
	{

	}

	FRayTracingManager::~FRayTracingManager()
	{

	}

	void FRayTracingManager::Initialize()
	{
#if !UE_BUILD_SHIPPING
		ScreenMessageDelegate = FRendererOnScreenNotification::Get().AddLambda([this](TMultiMap<FCoreDelegates::EOnScreenMessageSeverity, FText >& OutMessages)
			{
				if (NumVerticesHighWaterMark >= GNaniteRayTracingMaxNumVertices)
				{
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT("Nanite Ray Tracing vertex buffer overflow detected, increase 'r.RayTracing.Nanite.StreamOut.MaxNumVertices' to avoid rendering artifacts."))));
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT(" Required max num vertices for update = %d, currently = %d"), NumVerticesHighWaterMark, GNaniteRayTracingMaxNumVertices)));
					if (NumVerticesHighWaterMark > NumVerticesHighWaterMarkPrev)
					{
						UE_LOGF(LogRenderer, Warning, "Nanite Ray Tracing vertex buffer overflow detected, increase 'r.RayTracing.Nanite.StreamOut.MaxNumVertices' to avoid rendering artifacts.\n"
							" Required max num vertices for update = %d, currently = %d", NumVerticesHighWaterMark, GNaniteRayTracingMaxNumVertices);
						NumVerticesHighWaterMarkPrev = NumVerticesHighWaterMark;
					}
				}

				if (NumIndicesHighWaterMark >= GNaniteRayTracingMaxNumIndices)
				{
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT("Nanite Ray Tracing index buffer overflow detected, increase 'r.RayTracing.Nanite.StreamOut.MaxNumIndices' to avoid rendering artifacts."))));
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT(" Required max num indices for update = %d, currently = %d"), NumIndicesHighWaterMark, GNaniteRayTracingMaxNumIndices)));
					if (NumIndicesHighWaterMark > NumIndicesHighWaterMarkPrev)
					{
						UE_LOGF(LogRenderer, Warning, "Nanite Ray Tracing index buffer overflow detected, increase 'r.RayTracing.Nanite.StreamOut.MaxNumIndices' to avoid rendering artifacts.\n"
							" Required max num indices for update = %d, currently = %d", NumIndicesHighWaterMark, GNaniteRayTracingMaxNumIndices);
						NumIndicesHighWaterMarkPrev = NumIndicesHighWaterMark;
					}
				}

				if (StagingBufferSizeHighWaterMark >= GNaniteRayTracingMaxStagingBufferSizeMB * (1024ull * 1024ull))
				{
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT("Nanite Ray Tracing staging buffer overflow detected, increase 'r.RayTracing.Nanite.MaxStagingBufferSizeMB' to avoid rendering artifacts."))));
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT(" Required for update = %lld, currently = %d"), StagingBufferSizeHighWaterMark / (1024ull * 1024ull), GNaniteRayTracingMaxStagingBufferSizeMB)));
					if (StagingBufferSizeHighWaterMark > StagingBufferSizeHighWaterMarkPrev)
					{
						UE_LOGF(LogRenderer, Warning, "Nanite Ray Tracing staging buffer overflow detected, increase 'r.RayTracing.Nanite.MaxStagingBufferSizeMB' to avoid rendering artifacts.\n"
							" Required for update = %lld, currently = %d", StagingBufferSizeHighWaterMark / (1024ull * 1024ull), GNaniteRayTracingMaxStagingBufferSizeMB);
						StagingBufferSizeHighWaterMarkPrev = StagingBufferSizeHighWaterMark;
					}
				}

				const uint32 NumFreeBlocks = CLASPoolNumBlocks - CLASNumBlocksAllocated;
				const bool bPageCannotFit = MaxDeferredPageBlocks > NumFreeBlocks;

				if (PagesFailedAllocation.Num() > 0 || bPageCannotFit)
				{
					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT("Nanite Ray Tracing CLAS Buffer is over budget, increase 'r.RayTracing.Nanite.CLASBufferSize' to avoid rendering artifacts."))));

					const double RequiredMB = FUnitConversion::Convert(double(CLASNumRequiredBlocks) * CLASPoolBlockSize, EUnit::Bytes, EUnit::Megabytes);
					const double AvailableMB = FUnitConversion::Convert(double(CLASPoolNumBlocks) * CLASPoolBlockSize, EUnit::Bytes, EUnit::Megabytes);
					const double EstimatedDeferredMB = FUnitConversion::Convert(double(GetEstimatedNumBlocksForClusters(CLASNumDeferredClusters)) * CLASPoolBlockSize, EUnit::Bytes, EUnit::Megabytes);

					OutMessages.Add(FCoreDelegates::EOnScreenMessageSeverity::Warning, FText::FromString(FString::Printf(TEXT(" Required = %.2f MB (%.2f MB measured + %.2f MB estimated for deferred pages), buffer limited to %.2f MB"),
						RequiredMB + EstimatedDeferredMB, RequiredMB, EstimatedDeferredMB, AvailableMB)));
				}
			});
#endif
	}

	void FRayTracingManager::Shutdown()
	{
#if !UE_BUILD_SHIPPING
		FRendererOnScreenNotification::Get().Remove(ScreenMessageDelegate);
#endif
	}

	void FRayTracingManager::InitRHI(FRHICommandListBase&)
	{
		AuxiliaryDataBuffer = AllocatePooledBuffer(FRDGBufferDesc::CreateByteAddressDesc(GetAuxiliaryEntrySize() * GDisabledMinAuxiliaryBufferEntries), TEXT("NaniteRayTracing.AuxiliaryDataBuffer"));
		SET_MEMORY_STAT(STAT_NaniteRayTracingAuxiliaryDataBuffer, AuxiliaryDataBuffer->GetSize());

		SegmentMappingBuffer = AllocatePooledBuffer(FRDGBufferDesc::CreateByteAddressDesc(sizeof(uint32) * 8), TEXT("NaniteRayTracing.SegmentMappingBuffer"));

		if (!DoesPlatformSupportNanite(GMaxRHIShaderPlatform))
		{
			return;
		}

		if (GRHIGlobals.RayTracing.SupportsClusterOps)
		{
			MaxGeometryIndex = FMath::Max(MaxGeometryIndex, (uint32)FMath::Max(0, CVarNaniteRayTracingCLASInitialMaxGeometryIndex.GetValueOnRenderThread()));
			MaxUniqueGeometryCount = FMath::Max(MaxUniqueGeometryCount, (uint32)FMath::Max(1, CVarNaniteRayTracingCLASInitialMaxUniqueGeometryCount.GetValueOnRenderThread()));

			{
				FRDGBufferDesc ResourceAddressesBufferDesc = FRDGBufferDesc::CreateStructuredUploadDesc(sizeof(GPU_VIRTUAL_ADDRESS), 4);
				ResourceAddressesBufferDesc.Usage |= EBufferUsageFlags::MultiGPUAllocate | EBufferUsageFlags::Volatile;
				CLASResourceAddressesBuffer = AllocatePooledBuffer(ResourceAddressesBufferDesc, TEXT("NaniteRayTracing.CLASResourceAddressesBuffer"));
			}
			{
				FRDGBufferDesc ResourceAddressesBufferDesc = FRDGBufferDesc::CreateStructuredUploadDesc(sizeof(GPU_VIRTUAL_ADDRESS), 3);
				ResourceAddressesBufferDesc.Usage |= EBufferUsageFlags::MultiGPUAllocate | EBufferUsageFlags::Volatile;
				BLASResourceAddressesBuffer = AllocatePooledBuffer(ResourceAddressesBufferDesc, TEXT("NaniteRayTracing.BLASResourceAddressesBuffer"));
			}

			CLASReadbackDatas.SetNum(MaxReadbackBuffers);

			for (auto& ReadbackData : CLASReadbackDatas)
			{
				ReadbackData.ReadbackBuffer = new FRHIGPUBufferReadback(TEXT("NaniteRayTracing.CLASReadbackBuffer"));
			}

			PageAllocationReadbackDatas.SetNum(MaxReadbackBuffers);

			for (auto& ReadbackData : PageAllocationReadbackDatas)
			{
				ReadbackData.ReadbackBuffer = new FRHIGPUBufferReadback(TEXT("NaniteRayTracing.PageAllocationResultsReadbackBuffer"));
			}

			BLASClusterCountReadbackDatas.SetNum(MaxReadbackBuffers);
			for (auto& ReadbackData : BLASClusterCountReadbackDatas)
			{
				ReadbackData.ReadbackBuffer = new FRHIGPUBufferReadback(TEXT("NaniteRayTracing.BLASClusterCountReadbackBuffer"));
			}
		}

		StreamOutReadbackBuffers.SetNum(MaxReadbackBuffers);

		for (auto& ReadbackData : StreamOutReadbackBuffers)
		{
			ReadbackData.MeshDataReadbackBuffer = new FRHIGPUBufferReadback(TEXT("NaniteRayTracing.MeshDataReadbackBuffer"));
		}
		
		bInitialized = true;
	}

	void FRayTracingManager::ReleaseRHI()
	{
		AuxiliaryDataBuffer.SafeRelease();
		SegmentMappingBuffer.SafeRelease();

		if (!bInitialized)
		{
			return;
		}

		bInitialized = false;

		VertexBuffer.SafeRelease();
		IndexBuffer.SafeRelease();

		for (auto& ReadbackData : StreamOutReadbackBuffers)
		{
			delete ReadbackData.MeshDataReadbackBuffer;
			ReadbackData.MeshDataReadbackBuffer = nullptr;
		}

		StreamOutReadbackBuffers.Empty();
		StreamOutReadbackBuffersWriteIndex = 0;
		StreamOutReadbackBuffersNumPending = 0;

		for (auto& ReadbackData : CLASReadbackDatas)
		{
			delete ReadbackData.ReadbackBuffer;
			ReadbackData.ReadbackBuffer = nullptr;
		}

		CLASReadbackDatas.Empty();
		CLASReadbackBuffersWriteIndex = 0;
		CLASReadbackBuffersNumPending = 0;

		for (auto& ReadbackData : BLASClusterCountReadbackDatas)
		{
			delete ReadbackData.ReadbackBuffer;
			ReadbackData.ReadbackBuffer = nullptr;
		}

		BLASClusterCountReadbackDatas.Empty();
		BLASClusterCountReadbackBuffersWriteIndex = 0;
		BLASClusterCountReadbackBuffersNumPending = 0;

		for (auto& ReadbackData : PageAllocationReadbackDatas)
		{
			delete ReadbackData.ReadbackBuffer;
			ReadbackData.ReadbackBuffer = nullptr;
		}

		PageAllocationReadbackDatas.Empty();
		PageAllocationReadbackBuffersWriteIndex = 0;
		PageAllocationReadbackBuffersNumPending = 0;

		CLASResourceAddressesBuffer.SafeRelease();
		BLASResourceAddressesBuffer.SafeRelease();

		StagingAuxiliaryDataBuffer.SafeRelease();		
	}

	void FRayTracingManager::Add(FPrimitiveSceneInfo* SceneInfo)
	{
		if (!IsRayTracingEnabled() || (GetRayTracingMode() == ERayTracingMode::Fallback))
		{
			return;
		}

		auto NaniteProxy = static_cast<Nanite::FSceneProxyBase*>(SceneInfo->Proxy);
		Nanite::FResourcePrimitiveInfo PrimitiveInfo = NaniteProxy->GetResourcePrimitiveInfo();

		// TODO: Should use both RuntimeResourceID and HierarchyOffset as identifier for raytracing geometry
		// For example, FNaniteGeometryCollectionSceneProxy can use the same RuntimeResourceID with different HierarchyOffsets
		// (FNaniteGeometryCollectionSceneProxy are not supported in raytracing yet)
		uint32& Id = ResourceToRayTracingIdMap.FindOrAdd(PrimitiveInfo.ResourceID, INDEX_NONE);

		FInternalData* Data;

		if (Id == INDEX_NONE)
		{
			Nanite::FResourceMeshInfo MeshInfo = NaniteProxy->GetResourceMeshInfo();
			check(MeshInfo.NumClusters);

			Data = new FInternalData;

			Data->RuntimeResourceID = PrimitiveInfo.ResourceID;
			Data->GeometryGeneration = NextGeometryGeneration++;
			Data->HierarchyOffset = PrimitiveInfo.HierarchyOffset;
			Data->AssemblyTransformOffset = PrimitiveInfo.AssemblyTransformOffset;
			Data->NumClusters = MeshInfo.NumClusters;
			Data->NumNodes = MeshInfo.NumNodes;
			Data->NumVertices = MeshInfo.NumVertices;
			Data->NumTriangles = MeshInfo.NumTriangles;
			Data->NumMaterials = MeshInfo.NumMaterials;
			Data->NumSegments = MeshInfo.NumSegments;
			Data->SegmentMapping = MeshInfo.SegmentMapping;
			Data->SegmentMappingOffset = SegmentMappingAllocator.Allocate(Data->SegmentMapping.Num());
			Data->NumAssemblyTransforms = MeshInfo.NumAssemblyTransforms;
			Data->BLASDataOffset = BLASDataAllocator.Allocate(Data->GetNumBLAS());
			Data->DebugName = MeshInfo.DebugName;

			Data->NumResidentClusters = 0;
			Data->NumResidentClustersUpdate = MeshInfo.NumResidentClusters;
			Data->MaxCutClusters = MeshInfo.MaxRayTracingCutClusters;
			Data->BLASClusterCapacities.SetNumZeroed(Data->GetNumBLAS());

			Data->PrimitiveId = INDEX_NONE;

			Id = Geometries.Add(Data);

			if (Data->NumResidentClustersUpdate > 0)
			{
				// some clusters are already streamed in and RequestUpdates(...) is only called when new pages are streamed in/out
				// so request an update here to make sure we build ray tracing geometry with the currently available data
				GeometriesPendingUpdate.Add(Id);
			}

			PendingSegmentMappingUpload.Add(Id);
			PendingSegmentMappingUploadCount += Data->SegmentMapping.Num();
		}
		else
		{
			Data = Geometries[Id];
		}

		Data->Primitives.Add(SceneInfo);

		GeometriesPendingRemove.Remove(Id);

		NaniteProxy->SetRayTracingId(Id);
		NaniteProxy->SetRayTracingDataOffset(Data->GetPrimitiveShaderDataOffset());

		// Mask off the version bits (high bits above NANITE_MAX_GPU_PAGES_BITS) so per-resource buffers are
		// sized by the root-page index space rather than the unbounded versioned RuntimeResourceID range.
		MaxRootPageIndex = FMath::Max(MaxRootPageIndex, PrimitiveInfo.ResourceID & NANITE_MAX_GPU_PAGES_MASK);
	}

	void FRayTracingManager::Remove(FPrimitiveSceneInfo* SceneInfo)
	{
		if (!IsRayTracingAllowed())
		{
			return;
		}

		auto NaniteProxy = static_cast<Nanite::FSceneProxyBase*>(SceneInfo->Proxy);

		const uint32 GeometryId = NaniteProxy->GetRayTracingId();

		if(GeometryId == INDEX_NONE)
		{
			check(NaniteProxy->GetRayTracingDataOffset() == INDEX_NONE);
			return;
		}

		FInternalData* Data = Geometries[GeometryId];

		Data->Primitives.Remove(SceneInfo);
		if (Data->Primitives.IsEmpty())
		{
			GeometriesPendingRemove.Add(GeometryId);
		}

		NaniteProxy->SetRayTracingId(INDEX_NONE);
		NaniteProxy->SetRayTracingDataOffset(INDEX_NONE);
	}

	void FRayTracingManager::RequestUpdates(const TMap<uint32, uint32>& InUpdateRequests, const TSet<FPageInfo>& InInstalledPages, const TSet<FPageInfo>& InUninstalledPages)
	{
		for (auto& PageInfo : InUninstalledPages)
		{
			PagesPendingCLASBuild.Remove(PageInfo);

			if (PagesPendingAdd.Remove(PageInfo) > 0)
			{
				continue;
			}

			PagesPendingRemove.Add(PageInfo);
		}

		PagesPendingAdd.Append(InInstalledPages);

		if (!IsRayTracingEnabled() || (GetRayTracingMode() == ERayTracingMode::Fallback))
		{
			return;
		}

		for (auto& Elem : InUpdateRequests)
		{
			uint32 RuntimeResourceID = Elem.Key;
			uint32* GeometryId = ResourceToRayTracingIdMap.Find(RuntimeResourceID);

			if (GeometryId != nullptr)
			{
				FInternalData& Data = *Geometries[*GeometryId];
				Data.NumResidentClustersUpdate = Elem.Value;
				check(Data.NumResidentClustersUpdate > 0);

				GeometriesPendingUpdate.Add(*GeometryId);
			}
		}
	}

	void FRayTracingManager::AddVisiblePrimitives(const FViewInfo& View, TConstArrayView<const FPrimitiveSceneInfo*> SceneInfos)
	{
		if (SceneInfos.IsEmpty())
		{
			return;
		}

		check(GetRayTracingMode() != ERayTracingMode::Fallback);
		checkf(!VisibleViews.Contains(&View), TEXT("Visible primitives must be added once per view."));
		// The streaming traversal packs the view index into its candidate nodes.
		checkf(VisibleViews.Num() < NANITE_MAX_VIEWS_PER_CULL_RASTERIZE_PASS, TEXT("Too many ray tracing views (%d)"), VisibleViews.Num() + 1);

		const uint32 ViewIndex = VisibleViews.Add(&View);

		VisiblePrimitives.Reserve(VisiblePrimitives.Num() + SceneInfos.Num());

		for (const FPrimitiveSceneInfo* SceneInfo : SceneInfos)
		{
			auto NaniteProxy = static_cast<Nanite::FSceneProxyBase*>(SceneInfo->Proxy);

			const uint32 Id = NaniteProxy->GetRayTracingId();
			check(Id != INDEX_NONE);

			FInternalData* Data = Geometries[Id];
			Data->PrimitiveId = SceneInfo->GetPersistentIndex().Index;

			VisibleGeometries.Add(Id);

			VisiblePrimitives.Add({ SceneInfo, ViewIndex });
		}
	}

	void AddPass_InitNodeCullArgs(FRDGBuilder& GraphBuilder, FGlobalShaderMap* ShaderMap, FRDGEventName&& PassName, FRDGBufferUAVRef QueueState, FRDGBufferRef NodeCullArgs0, FRDGBufferRef NodeCullArgs1, uint32 NodeCullAdaptiveFanoutGroupBudget);

	static void AddInitQueuePass(
		FRDGBuilder& GraphBuilder,
		FGlobalShaderMap* ShaderMap,
		FRayTracingQueueParameters& QueueParameters,
		const FRayTracingLoadBalancer::FGPUData& LoadBalancerGPUData,
		bool bUseReferenceErrors,
		FRDGBufferSRVRef RequestSRV,
		uint32 NumRequests)
	{
		// Reset queue to empty state
		AddClearUAVPass(GraphBuilder, QueueParameters.QueueState, 0);

		// Init queue with requests
		{
			FRayTracingStreamingInitQueueCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FRayTracingStreamingInitQueueCS::FParameters>();
			PassParameters->QueueParameters = QueueParameters;
			PassParameters->StreamingTraversalRequests = RequestSRV;
			PassParameters->NumStreamingTraversalRequests = NumRequests;

			ShaderPrint::SetParameters(GraphBuilder, PassParameters->ShaderPrint);

			FRayTracingStreamingInitQueueCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FRayTracingStreamingInitQueueCS::FUseReferenceInstancesDim>(bUseReferenceErrors);

			auto ComputeShader = ShaderMap->GetShader<FRayTracingStreamingInitQueueCS>(PermutationVector);

			if (bUseReferenceErrors)
			{
				FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(NumRequests, FRayTracingStreamingInitQueueCS::GetThreadGroupSize(PermutationVector));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::StreamingInitQueue"), ComputeShader, PassParameters, GroupCount);
			}
			else
			{
				LoadBalancerGPUData.AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::StreamingInitQueue"), ComputeShader, PassParameters);
			}
		}
	}

	static void GetQueueParams(FRDGBuilder& GraphBuilder, FGlobalShaderMap* ShaderMap, bool bStreamingRequestsOnly, FRayTracingQueueParameters& OutQueueParameters)
	{
		const uint32 MaxNodes = Nanite::FGlobalResources::GetMaxNodes();
		const uint32 MaxCandidateClusters = bStreamingRequestsOnly ? 0 : Nanite::FGlobalResources::GetMaxCandidateClusters();

		FRDGBufferRef QueueState = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FQueueState), 1), TEXT("NaniteRayTracing.QueueState"));

		// Allocate buffer for nodes
		FRDGBufferRef NodesBuffer = nullptr;
		{
			const uint32 CandidateNodeSizeInUints = 3;
			FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), MaxNodes * CandidateNodeSizeInUints);
			Desc.Usage = EBufferUsageFlags(Desc.Usage | BUF_ByteAddressBuffer);
			NodesBuffer = GraphBuilder.CreateBuffer(Desc, TEXT("NaniteRayTracing.NodesBuffer"));
		}

		// Allocate candidate cluster buffer
		FRDGBufferRef CandidateClustersBuffer = nullptr;
		FRDGBufferRef CandidateRangeHeaders = nullptr;
		if (MaxCandidateClusters > 0)
		{
			const uint32 CandidateClusterSizeInUints = 3;
			FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), MaxCandidateClusters * CandidateClusterSizeInUints);
			Desc.Usage = EBufferUsageFlags(Desc.Usage | BUF_ByteAddressBuffer);
			CandidateClustersBuffer = GraphBuilder.CreateBuffer(Desc, TEXT("NaniteRayTracing.CandidateClustersBuffer"));

			const uint32 CandidateClusterHeaderCount = NANITE_CANDIDATE_HEADER_COUNT(MaxCandidateClusters);
			CandidateRangeHeaders = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateByteAddressDesc(CandidateClusterHeaderCount * NANITE_CANDIDATE_HEADER_SIZE_DWORDS * sizeof(uint32)), TEXT("NaniteRayTracing.CandidateRangeHeaders"));
		}

		OutQueueParameters.QueueState = GraphBuilder.CreateUAV(QueueState);
		OutQueueParameters.Nodes = GraphBuilder.CreateUAV(NodesBuffer);
		OutQueueParameters.CandidateClusters = CandidateClustersBuffer ? GraphBuilder.CreateUAV(CandidateClustersBuffer) : nullptr;
		OutQueueParameters.CandidateRangeHeaders = CandidateRangeHeaders ? GraphBuilder.CreateUAV(CandidateRangeHeaders) : nullptr;
		OutQueueParameters.MaxNodes = MaxNodes;
		OutQueueParameters.MaxCandidateClusters = MaxCandidateClusters;
	}

	static void AddPass_StreamingTraversal(
		FRDGBuilder& GraphBuilder,
		FGlobalShaderMap* ShaderMap,
		FSceneUniformBuffer& SceneUniformBuffer,
		const FRayTracingLoadBalancer::FGPUData& LoadBalancerGPUData,
		FRDGBufferSRVRef PackedNaniteViews,
		bool bUseReferenceErrors,
		FRDGBufferSRVRef ReferenceErrorsSRV,
		FRDGBufferSRVRef RequestSRV,
		uint32 NumRequests,
		FRayTracingQueueParameters& QueueParameters
	)
	{
		AddInitQueuePass(
			GraphBuilder,
			ShaderMap,
			QueueParameters,
			LoadBalancerGPUData,
			bUseReferenceErrors,
			RequestSRV,
			NumRequests);

		FNaniteRayTracingStreamingTraversalCS::FParameters SharedParameters;

		SharedParameters.Scene = SceneUniformBuffer.GetBuffer(GraphBuilder);

		SharedParameters.QueueParameters = QueueParameters;

		SharedParameters.HierarchyBuffer = Nanite::GStreamingManager.GetHierarchySRV(GraphBuilder);
		SharedParameters.ClusterPageData = Nanite::GStreamingManager.GetClusterPageDataSRV(GraphBuilder);
		SharedParameters.PageConstants.X = 0;
		SharedParameters.PageConstants.Y = Nanite::GStreamingManager.GetMaxStreamingPages();

		SharedParameters.MinCutError = GNaniteRayTracingMinCutError;
		SharedParameters.OffscreenMinCutError = GNaniteRayTracingOffscreenMinCutError;

		SharedParameters.ReferenceErrors = ReferenceErrorsSRV;
		SharedParameters.UseReferenceErrors = bUseReferenceErrors;

		SharedParameters.StreamingTraversalRequests = RequestSRV;
		SharedParameters.NumStreamingTraversalRequests = NumRequests;

		FRDGBufferRef StreamingRequests = Nanite::GStreamingManager.GetStreamingRequestsBuffer(GraphBuilder);

		SharedParameters.OutStreamingRequests = GraphBuilder.CreateUAV(StreamingRequests);
		SharedParameters.StreamingRequestsBufferVersion = GStreamingManager.GetStreamingRequestsBufferVersion();
		SharedParameters.StreamingRequestsBufferSize = StreamingRequests->Desc.NumElements;

		SharedParameters.RenderFlags = 0;
		SharedParameters.RenderFlags |= NANITE_RENDER_FLAG_OUTPUT_STREAMING_REQUESTS;

		ShaderPrint::SetParameters(GraphBuilder, SharedParameters.ShaderPrint);

		const uint32 NodeCullAdaptiveFanoutGroupBudget = FGlobalResources::GetNodeCullAdaptiveFanoutGroupBudget();

		FNaniteRayTracingStreamingTraversalCS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FNaniteRayTracingStreamingTraversalCS::FUseReferenceInstancesDim>(bUseReferenceErrors);

		{
			RDG_EVENT_SCOPE(GraphBuilder, "StreamingTraversal");

			// Node passes
			{
				FRDGBufferRef NodeCullArgs0 = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateRawIndirectDesc(NANITE_NODE_CULLING_ARG_LEVEL_COUNT * NANITE_NODE_CULLING_ARG_COUNT * sizeof(uint32)), TEXT("Nanite.CullArgs0"));
				FRDGBufferRef NodeCullArgs1 = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateRawIndirectDesc(NANITE_NODE_CULLING_ARG_LEVEL_COUNT * NANITE_NODE_CULLING_ARG_COUNT * sizeof(uint32)), TEXT("Nanite.CullArgs1"));

				AddPass_InitNodeCullArgs(GraphBuilder, ShaderMap, RDG_EVENT_NAME("InitNodeCullArgs"), QueueParameters.QueueState, NodeCullArgs0, NodeCullArgs1, NodeCullAdaptiveFanoutGroupBudget);

				auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingStreamingTraversalCS>(PermutationVector);

				const uint32 MaxLevels = Nanite::GStreamingManager.GetMaxHierarchyLevels();
				for (uint32 NodeLevel = 0; NodeLevel < MaxLevels; NodeLevel++)
				{
					auto* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingStreamingTraversalCS::FParameters>(&SharedParameters);

					FRDGBufferRef CurrentIndirectArgs = (NodeLevel & 1) ? NodeCullArgs1 : NodeCullArgs0;
					FRDGBufferRef NextIndirectArgs = (NodeLevel & 1) ? NodeCullArgs0 : NodeCullArgs1;

					PassParameters->CurrentNodeIndirectArgs = GraphBuilder.CreateSRV(CurrentIndirectArgs);
					PassParameters->NextNodeIndirectArgs = GraphBuilder.CreateUAV(NextIndirectArgs);
					PassParameters->IndirectArgs = CurrentIndirectArgs;
					PassParameters->NodeLevel = NodeLevel;
					PassParameters->NodeCullAdaptiveFanoutGroupBudget = NodeCullAdaptiveFanoutGroupBudget;
					PassParameters->PackedNaniteViews = PackedNaniteViews;

					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("NodeCull_%d", NodeLevel),
						ComputeShader,
						PassParameters,
						CurrentIndirectArgs,
						NodeLevel * NANITE_NODE_CULLING_ARG_COUNT * sizeof(uint32)
					);
				}
			}
		}
	}

	FRDGBufferRef FRayTracingManager::PreparePackedNaniteViewsBuffer(FRDGBuilder& GraphBuilder, FIntPoint RasterTextureSize)
	{
		// TODO: MaxPixelsPerEdgeMultipler should match rasterization + LOD bias (ie: FDeferredShadingSceneRenderer::RenderNanite(...))

		float LODScaleFactor = FMath::Exp2(-CVarNaniteRayTracingLodBias.GetValueOnRenderThread());
		float LODScaleFactorOffscreen = FMath::Exp2(-CVarNaniteRayTracingOffscreenLodBias.GetValueOnRenderThread());

		LODScaleFactor *= Nanite::GStreamingManager.GetQualityScaleFactor() * QualityScaleFactor;
		LODScaleFactorOffscreen *= Nanite::GStreamingManager.GetQualityScaleFactor() * QualityScaleFactor;

		float MaxPixelsPerEdgeMultipler = 1.0f / LODScaleFactor;
		float MaxPixelsPerEdgeMultiplerOffscreen = 1.0f / LODScaleFactorOffscreen;

		FRDGUploadData<Nanite::FPackedView> PackedViews(GraphBuilder, VisibleViews.Num() * 2);

		for (int32 ViewIndex = 0; ViewIndex < VisibleViews.Num(); ++ViewIndex)
		{
			PackedViews[ViewIndex * 2 + 0] = Nanite::CreatePackedViewFromViewInfo(
				*VisibleViews[ViewIndex],
				RasterTextureSize,
				NANITE_VIEW_FLAG_NEAR_CLIP, // TODO: HZB test
				/* StreamingPriorityCategory = */ 2,
				/* MinBoundsRadius = */ 0.0f,
				MaxPixelsPerEdgeMultipler,
				nullptr // TODO: HZB test
			);

			PackedViews[ViewIndex * 2 + 1] = Nanite::CreatePackedViewFromViewInfo(
				*VisibleViews[ViewIndex],
				RasterTextureSize,
				NANITE_VIEW_FLAG_NEAR_CLIP,
				/* StreamingPriorityCategory = */ 0,
				/* MinBoundsRadius = */ 0.0f,
				MaxPixelsPerEdgeMultiplerOffscreen,
				nullptr
			);
		}

		return CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.Views"), PackedViews);
	}
	
	void FRayTracingManager::UpdateStreaming(FRDGBuilder& GraphBuilder, FSceneUniformBuffer& SceneUniformBuffer, FIntPoint RasterTextureSize)
	{
		// Demand-driven CLAS force enables DriveStreaming since the signal "this page is referenced by ray tracing" is produced from the ray tracing streaming traversal.
		const bool bRunStreamingTraversal = GNaniteRayTracingDriveStreaming || Nanite::GStreamingManager.IsRayTracingClasDemandDriven();
		const bool bUseReferenceErrors = GNaniteRayTracingReferenceInstances != 0;

		// ReferenceErrorsBuffer is persistent and consumed by UpdateBLAS, so every path below must leave it valid for this frame.
		if (!bUseReferenceErrors)
		{
			ReferenceErrorsBuffer = nullptr;
		}

		if ((!bRunStreamingTraversal && !bUseReferenceErrors) || VisiblePrimitives.IsEmpty())
		{
			if (bUseReferenceErrors)
			{
				// No instance needs a BLAS this frame. Publish the clear value rather than keeping errors from a previous frame or scene renderer,
				// which may also be smaller than the current MaxRootPageIndex.
				ResetReferenceErrors(GraphBuilder);
			}

			return;
		}

		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		FRDGBufferRef PackedNaniteViewsBuffer = PreparePackedNaniteViewsBuffer(GraphBuilder, RasterTextureSize);
		FRDGBufferSRVRef PackedNaniteViewsSRV = GraphBuilder.CreateSRV(PackedNaniteViewsBuffer);

		// One work item per (view, instance) with the view index as payload, since each view's TLAS only contains its own instances.
		FRayTracingLoadBalancer LoadBalancer;

		// TODO: move this to tasks
		for (const FVisiblePrimitive& VisiblePrimitive : VisiblePrimitives)
		{
			const int32 NumInstanceSceneDataEntries = VisiblePrimitive.SceneInfo->GetNumInstanceSceneDataEntries();

			if (NumInstanceSceneDataEntries > 0)
			{
				LoadBalancer.Add(VisiblePrimitive.SceneInfo->GetInstanceSceneDataOffset(), NumInstanceSceneDataEntries, VisiblePrimitive.ViewIndex);
			}
		}

		FRayTracingLoadBalancer::FGPUData LoadBalancerGPUData = LoadBalancer.Upload(GraphBuilder);

		if (bUseReferenceErrors)
		{
			CalculateReferenceErrors(GraphBuilder, SceneUniformBuffer, PackedNaniteViewsSRV, LoadBalancerGPUData);
		}

		if (bRunStreamingTraversal)
		{
			FRayTracingQueueParameters QueueParameters;
			GetQueueParams(GraphBuilder, ShaderMap, /*bStreamingRequestsOnly*/ true, QueueParameters);

			FRDGBufferRef ReferenceErrorsBufferRDG = bUseReferenceErrors ? GraphBuilder.RegisterExternalBuffer(ReferenceErrorsBuffer) : GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32));

			uint32 NumRequests = 0;
			FRDGBufferRef RequestBuffer = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(FStreamingTraversalRequest));
			
			if (bUseReferenceErrors)
			{
				FRDGUploadData<FStreamingTraversalRequest> UploadData(GraphBuilder, Geometries.Num());

				for (FInternalData* Data : Geometries)
				{
					FStreamingTraversalRequest& Request = UploadData[NumRequests];
					Request.HierarchyOffset = Data->HierarchyOffset;
					Request.RuntimeResourceID = Data->RuntimeResourceID;
					Request.AssemblyTransformOffset = Data->AssemblyTransformOffset;

					++NumRequests;
				}

				RequestBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.StreamingTraversalRequestBuffer"), UploadData);
			}

			// Without reference errors, every (view, instance) work item seeds its own traversal and the view index is carried in the candidate nodes.
			// Instances in several views are therefore traversed (and request their pages) once per view, repeating the shared nodes.
			// Views overlap heavily since ray tracing culling is mostly distance based, so if this gets expensive, traverse once per instance instead
			// and carry the set of views containing it in the candidate nodes, evaluating only those.
			AddPass_StreamingTraversal(
				GraphBuilder,
				ShaderMap,
				SceneUniformBuffer,
				LoadBalancerGPUData,
				PackedNaniteViewsSRV,
				bUseReferenceErrors,
				GraphBuilder.CreateSRV(ReferenceErrorsBufferRDG),
				GraphBuilder.CreateSRV(RequestBuffer),
				NumRequests,
				QueueParameters);
		}
	}

	FRDGBufferRef FRayTracingManager::ResetReferenceErrors(FRDGBuilder& GraphBuilder)
	{
		FRDGBufferRef ReferenceErrorsBufferRDG = ResizeStructuredBufferIfNeeded(GraphBuilder, ReferenceErrorsBuffer, sizeof(uint32), MaxRootPageIndex + 1, TEXT("NaniteRayTracing.ReferenceErrorsBuffer"), /*bCopy*/ false, EAllowShrinking::Yes);

		// MAX_uint32 means no instance needs the resource's BLAS this frame.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ReferenceErrorsBufferRDG), MAX_uint32);

		return ReferenceErrorsBufferRDG;
	}

	void FRayTracingManager::CalculateReferenceErrors(
		FRDGBuilder& GraphBuilder,
		FSceneUniformBuffer& SceneUniformBuffer,
		FRDGBufferSRVRef PackedNaniteViews,
		const FRayTracingLoadBalancer::FGPUData& LoadBalancerGPUData)
	{
		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		FRDGBufferUAVRef ReferenceErrorsBufferUAV = GraphBuilder.CreateUAV(ResetReferenceErrors(GraphBuilder));

		{
			FNaniteRayTracingCalculateReferenceErrorCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingCalculateReferenceErrorCS::FParameters>();
			PassParameters->Scene = SceneUniformBuffer.GetBuffer(GraphBuilder);
			PassParameters->PackedNaniteViews = PackedNaniteViews;
			PassParameters->MinCutError = GNaniteRayTracingMinCutError;
			PassParameters->OffscreenMinCutError = GNaniteRayTracingOffscreenMinCutError;
			PassParameters->ReferenceErrorMinDistance = FMath::Max(GNaniteRayTracingReferenceErrorMinDistance, 0.0f);
			// Must match the quality scale folded into the packed views' LODScale (see PreparePackedNaniteViewsBuffer).
			PassParameters->RcpQualityScale = 1.0f / FMath::Max(Nanite::GStreamingManager.GetQualityScaleFactor() * QualityScaleFactor, UE_SMALL_NUMBER);
			PassParameters->RWReferenceErrors = ReferenceErrorsBufferUAV;

			FNaniteRayTracingCalculateReferenceErrorCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingCalculateReferenceErrorCS>(PermutationVector);

			LoadBalancerGPUData.AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::CalculateReferenceError"), ComputeShader, PassParameters);
		}
	}

	void FRayTracingManager::ProcessPendingSegmentMappingUploads(FRDGBuilder& GraphBuilder)
	{
		if (PendingSegmentMappingUpload.IsEmpty())
		{
			return;
		}

		SegmentMappingUploadBuffer.Init(GraphBuilder, PendingSegmentMappingUploadCount, sizeof(uint32), false, TEXT("NaniteRayTracing.SegmentMappingUploadBuffer"));

		for (uint32 GeometryId : PendingSegmentMappingUpload)
		{
			FInternalData& Data = *Geometries[GeometryId];

			uint32 NumValidSegments = 0;

			for (int32 SegmentIndex = 0; SegmentIndex < Data.SegmentMapping.Num(); ++SegmentIndex)
			{
				const uint32 SegmentValue = Data.SegmentMapping[SegmentIndex];

				SegmentMappingUploadBuffer.Add(Data.SegmentMappingOffset + SegmentIndex, &Data.SegmentMapping[SegmentIndex]);

				if (SegmentValue != (uint32)INDEX_NONE)
				{
					MaxGeometryIndex = FMath::Max(MaxGeometryIndex, SegmentValue);
					++NumValidSegments;
				}
			}

			MaxUniqueGeometryCount = FMath::Max(MaxUniqueGeometryCount, NumValidSegments);
		}

		// TODO: Replace RoundUpToPowerOfTwo
		FRDGBufferRef SegmentMappingBufferRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, SegmentMappingBuffer, sizeof(uint32) * SegmentMappingAllocator.GetMaxSize(), TEXT("NaniteRayTracing.SegmentMappingBuffer"), /*bCopy*/ true, EAllowShrinking::No);

		SegmentMappingUploadBuffer.ResourceUploadTo(GraphBuilder, SegmentMappingBufferRDG);

		PendingSegmentMappingUpload.Empty();
		PendingSegmentMappingUploadCount = 0;
	}

	void FRayTracingManager::ProcessUpdateRequestsModeStreamOut(FRDGBuilder& GraphBuilder, FSceneUniformBuffer &SceneUniformBuffer)
	{
		if (GNaniteRayTracingForceUpdateVisible)
		{
			GeometriesPendingUpdate.Append(VisibleGeometries);
			GNaniteRayTracingForceUpdateVisible = false;
		}

		if (GetRayTracingMode() != ERayTracingMode::StreamOut || bUpdating || GeometriesPendingUpdate.IsEmpty())
		{
			// TODO: shrink staging buffer and other unused resources?
			return;
		}

		TSet<uint32> ToUpdate;

		uint32 NumMeshDataEntries = 0;
		uint32 NumAuxiliaryDataEntries = 0;

		const uint64 AuxiliaryEntrySize = GetAuxiliaryEntrySize();

		for (uint32 GeometryId : VisibleGeometries)
		{
			if (GeometriesPendingUpdate.Contains(GeometryId))
			{
				FInternalData& Data = *Geometries[GeometryId];

				check(Data.NumResidentClustersUpdate > 0);
 				//check(Data.NumResidentClustersUpdate <= Data.NumClusters); // Temporary workaround: NumClusters from cooked data is not always correct for Geometry Collections: UE-194917

				// TODO: Investigate a more conservative MaxNumTriangles for assemblies
				const uint32 MaxNumTriangles = Data.NumAssemblyTransforms > 0 ? Data.NumTriangles : (Data.NumResidentClustersUpdate * NANITE_MAX_CLUSTER_TRIANGLES);
				const uint64 MaxNumAuxiliaryDataEntries = CalculateAuxiliaryDataSizeInUints(MaxNumTriangles);
				const uint64 NewNumAuxiliaryDataEntries = NumAuxiliaryDataEntries + MaxNumAuxiliaryDataEntries;
				const uint64 NewAuxiliaryDataBufferSize = NewNumAuxiliaryDataEntries * AuxiliaryEntrySize;

#if !UE_BUILD_SHIPPING
				StagingBufferSizeHighWaterMark = FMath::Max(StagingBufferSizeHighWaterMark, MaxNumAuxiliaryDataEntries * AuxiliaryEntrySize);
#endif

				if (NewAuxiliaryDataBufferSize >= (uint64)GNaniteRayTracingMaxStagingBufferSizeMB * (1024ull * 1024ull))
				{
					break;
				}

				check(NewAuxiliaryDataBufferSize <= (1u << 31)); // D3D12 limits resources to 2048MB.

				if (!GNaniteRayTracingProfileStreamOut) // don't remove request when profiling stream out
				{
					GeometriesPendingUpdate.Remove(GeometryId);
				}
				ToUpdate.Add(GeometryId);

				Data.NumResidentClusters = Data.NumResidentClustersUpdate;

				check(!Data.bUpdating);
				Data.bUpdating = true;

				check(Data.BaseMeshDataOffset == -1);
				Data.BaseMeshDataOffset = NumMeshDataEntries;

				check(Data.StagingAuxiliaryDataOffset == INDEX_NONE);
				Data.StagingAuxiliaryDataOffset = NumAuxiliaryDataEntries;

				NumMeshDataEntries += (sizeof(FStreamOutMeshDataHeader) + sizeof(FStreamOutMeshDataSegment) * Data.NumSegments);
				NumAuxiliaryDataEntries = NewNumAuxiliaryDataEntries;
			}
		}

		if (ToUpdate.IsEmpty())
		{
			return;
		}

		RDG_EVENT_SCOPE(GraphBuilder, "NaniteRayTracing::UpdateModeStreamOut");

		bUpdating = true;

		TArray<uint32> RequestGeometryIds;
		RequestGeometryIds.Reserve(ToUpdate.Num());

		// Upload geometry data
		FRDGBufferRef RequestBuffer = nullptr;
		FRDGBufferRef SegmentMappingBufferRDG = GraphBuilder.RegisterExternalBuffer(SegmentMappingBuffer);
		
		{
			FRDGUploadData<FStreamOutRequest> UploadData(GraphBuilder, ToUpdate.Num());

			uint32 Index = 0;

			for (auto GeometryId : ToUpdate)
			{
				const FInternalData& Data = *Geometries[GeometryId];

				FStreamOutRequest& Request = UploadData[Index];
				Request.PrimitiveId = Data.PrimitiveId;
				Request.NumMaterials = Data.NumMaterials;
				Request.NumSegments = Data.NumSegments;
				Request.SegmentMappingOffset = Data.SegmentMappingOffset;
				Request.AuxiliaryDataOffset = Data.StagingAuxiliaryDataOffset;
				Request.MeshDataOffset = Data.BaseMeshDataOffset;

				RequestGeometryIds.Add(GeometryId);

				++Index;
			}

			INC_DWORD_STAT_BY(STAT_NaniteRayTracingInFlightUpdates, ToUpdate.Num());

			RequestBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.RequestBuffer"), UploadData);
		}

		FRDGBufferDesc MeshDataBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(NumMeshDataEntries, 32U));
		MeshDataBufferDesc.Usage |= BUF_SourceCopy;

		FRDGBufferRef MeshDataBuffer = GraphBuilder.CreateBuffer(MeshDataBufferDesc, TEXT("NaniteRayTracing.MeshDataBuffer"));

		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(MeshDataBuffer), 0);

		FRDGBufferRef StagingAuxiliaryDataBufferRDG;

		{
			const uint32 BufferNumAuxiliaryDataEntries = FMath::Max(NumAuxiliaryDataEntries, GMinAuxiliaryBufferEntries);
			const bool bCopy = false;
			StagingAuxiliaryDataBufferRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, StagingAuxiliaryDataBuffer, AuxiliaryEntrySize * BufferNumAuxiliaryDataEntries, TEXT("NaniteRayTracing.StagingAuxiliaryDataBuffer"), bCopy, EAllowShrinking::Yes);

			SET_MEMORY_STAT(STAT_NaniteRayTracingStagingAuxiliaryDataBuffer, StagingAuxiliaryDataBufferRDG->GetSize());
		}
		
		FRDGBufferRef VertexBufferRDG = ResizeStructuredBufferIfNeeded(GraphBuilder, VertexBuffer, sizeof(float), GNaniteRayTracingMaxNumVertices * 3, TEXT("NaniteRayTracing.VertexBuffer"), /*bCopy*/ false, EAllowShrinking::Yes);
		FRDGBufferRef IndexBufferRDG = ResizeStructuredBufferIfNeeded(GraphBuilder, IndexBuffer, sizeof(uint32), GNaniteRayTracingMaxNumIndices, TEXT("NaniteRayTracing.IndexBuffer"), /*bCopy*/ false, EAllowShrinking::Yes);

		StreamOutData(
			GraphBuilder,
			//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
			GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]),
			SceneUniformBuffer,
			GNaniteRayTracingMinCutError,
			ToUpdate.Num(),
			RequestBuffer,
			SegmentMappingBufferRDG,
			MeshDataBuffer,
			StagingAuxiliaryDataBufferRDG,
			VertexBufferRDG,
			GNaniteRayTracingMaxNumVertices,
			IndexBufferRDG,
			GNaniteRayTracingMaxNumIndices);

		INC_DWORD_STAT_BY(STAT_NaniteRayTracingStreamOutRequests, ToUpdate.Num());

		if (!GNaniteRayTracingProfileStreamOut)
		{
			FStreamOutReadbackData& ReadbackData = StreamOutReadbackBuffers[StreamOutReadbackBuffersWriteIndex];
			check(ReadbackData.RequestGeometryIds.IsEmpty());

			Swap(ReadbackData.RequestGeometryIds, RequestGeometryIds);

			AddReadbackBufferPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::MeshDataReadback"), MeshDataBuffer,
				[MeshDataReadbackBuffer = ReadbackData.MeshDataReadbackBuffer, MeshDataBuffer](FRDGAsyncTask, FRHICommandList& RHICmdList)
				{
					MeshDataReadbackBuffer->EnqueueCopy(RHICmdList, MeshDataBuffer->GetRHI(), 0u);
				});

			ReadbackData.NumMeshDataEntries = NumMeshDataEntries;

			StreamOutReadbackBuffersWriteIndex = (StreamOutReadbackBuffersWriteIndex + 1u) % MaxReadbackBuffers;
			StreamOutReadbackBuffersNumPending = FMath::Min(StreamOutReadbackBuffersNumPending + 1u, MaxReadbackBuffers);
		}
		else
		{
			// if running profile mode, clear state for next frame

			bUpdating = false;

			for (auto GeometryId : ToUpdate)
			{
				FInternalData& Data = *Geometries[GeometryId];
				Data.bUpdating = false;
				Data.BaseMeshDataOffset = -1;
				Data.StagingAuxiliaryDataOffset = INDEX_NONE;
			}
		}

		ToUpdate.Empty();
	}

	void FRayTracingManager::ProcessUpdateRequestsModeCLAS(FRDGBuilder& GraphBuilder, FSceneUniformBuffer& SceneUniformBuffer)
	{
		if (GetRayTracingMode() == ERayTracingMode::CLAS)
		{
			ResizeBLASCacheIfNeeded(GraphBuilder);

			if (BLASCache)
			{
				BLASCache->ProcessReadbacks();
			}
			
			{
				const TSet<uint32> ModifiedRayTracingResources = Nanite::GStreamingManager.GetAndClearModifiedRayTracingResources();
				if (BLASCache)
				{
					for (uint32 RuntimeResourceID : ModifiedRayTracingResources)
					{
						// The cache is keyed by BLAS data index, so resolve the geometry and invalidate every BLAS slot.
						const uint32* GeometryId = ResourceToRayTracingIdMap.Find(RuntimeResourceID);
						if (GeometryId && Geometries.IsValidIndex(*GeometryId))
						{
							const FInternalData* Data = Geometries[*GeometryId];
							if (Data->BLASDataOffset != INDEX_NONE)
							{
								const uint32 NumBLAS = Data->GetNumBLAS();
								for (uint32 BLASIndex = 0; BLASIndex < NumBLAS; ++BLASIndex)
								{
									BLASCache->InvalidateEntry(Data->BLASDataOffset + BLASIndex);
								}
							}
						}
					}
				}
			}

			{
				// Pulled after all of this frame's ray tracing fixups were applied, so the counts never undershoot the hierarchy state the cut traverses.
				const TMap<uint32, uint32> ModifiedMaxCutClusters = Nanite::GStreamingManager.GetAndClearModifiedMaxRayTracingCutClusters();
				for (const TPair<uint32, uint32>& Entry : ModifiedMaxCutClusters)
				{
					const uint32* GeometryId = ResourceToRayTracingIdMap.Find(Entry.Key);
					if (GeometryId && Geometries.IsValidIndex(*GeometryId))
					{
						Geometries[*GeometryId]->MaxCutClusters = Entry.Value;
					}
				}
			}

			UpdateBLAS(GraphBuilder);

			// A Nanite assembly primitive expands into one TLAS instance per assembly part instance, and how far the ray tracing cut reached is only known on the GPU. 
			// Reserve a range at the end of the buffer for those appended instances.
			// (must be updated after UpdateBLAS(...) once bHasAssemblyGeometries is calculated).
			MaxAppendInstances = bHasAssemblyGeometries ? uint32(FMath::Max(0, CVarNaniteRayTracingMaxAppendInstances.GetValueOnRenderThread())) : 0;
		}
		else
		{
			BLASStagingBuffer = nullptr;
			BLASDataBuffer = nullptr;
			BLASCache = nullptr;

			ResourceDataBuffer = nullptr;

			bHasAssemblyGeometries = false;
			MaxAppendInstances = 0;
		}
	}

	void FRayTracingManager::PostSceneUpdate(FRDGBuilder& GraphBuilder)
	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, NaniteRayTracing, "NaniteRayTracing::PostSceneUpdate");

		const bool bUsingNaniteRayTracing = GetRayTracingMode() != ERayTracingMode::Fallback;

		ProcessPendingSegmentMappingUploads(GraphBuilder);

		if (BLASCache)
		{
			BLASCache->GrowToNumSlots((uint32)BLASDataAllocator.GetMaxSize());
		}

		// process GeometriesPendingRemove
		{
			TSet<uint32> CurrentGeometriesPendingRemove;
			Swap(CurrentGeometriesPendingRemove, GeometriesPendingRemove);

			for (uint32 GeometryId : CurrentGeometriesPendingRemove)
			{
				FInternalData* Data = Geometries[GeometryId];

				if (Data->bUpdating)
				{
					// can't remove until update is finished, delay to next frame
					GeometriesPendingRemove.Add(GeometryId);
				}
				else
				{
					if (Data->AuxiliaryDataOffset != INDEX_NONE)
					{
						AuxiliaryDataAllocator.Free(Data->AuxiliaryDataOffset, Data->AuxiliaryDataSize);
					}

					if (Data->BLASDataOffset != INDEX_NONE)
					{
						// Invalidate the cache slots before freeing them so a later geometry that reuses this BLAS data range
						// cannot pick up a stale (false) cache hit on its first frame.
						if (BLASCache)
						{
							const uint32 NumBLAS = Data->GetNumBLAS();
							for (uint32 BLASIndex = 0; BLASIndex < NumBLAS; ++BLASIndex)
							{
								BLASCache->InvalidateEntry(Data->BLASDataOffset + BLASIndex);
							}
						}

						BLASDataAllocator.Free(Data->BLASDataOffset, Data->GetNumBLAS());
					}

					if (Data->SegmentMappingOffset != INDEX_NONE)
					{
						SegmentMappingAllocator.Free(Data->SegmentMappingOffset, Data->SegmentMapping.Num());
					}

					if (PendingSegmentMappingUpload.Remove(GeometryId) > 0)
					{
						PendingSegmentMappingUploadCount -= Data->SegmentMapping.Num();
					}

					GeometriesPendingUpdate.Remove(GeometryId);

					ResourceToRayTracingIdMap.Remove(Data->RuntimeResourceID);
					Geometries.RemoveAt(GeometryId);
					delete (Data);
				}
			}
		}

		// StreamOut mode builds are scheduled in PostSceneUpdate since the logic can modify primitive data which must be done before GPUScene update

		const uint32 PrevScheduledBuildsNumPrimitives = ScheduledBuildsNumPrimitives;

		// scheduling pending builds
		{
			const uint32 PrevNumScheduled = ScheduledBuilds.Num();
			
			for (const FPendingBuild& PendingBuild : PendingBuilds)
			{
				if (ScheduledBuildsNumPrimitives >= GNaniteRayTracingMaxBuiltPrimitivesPerFrame)
				{
					break;
				}

				FInternalData& Data = *Geometries[PendingBuild.GeometryId];
				Data.RayTracingGeometryRHI = PendingBuild.RayTracingGeometryRHI;

				const FRayTracingGeometryInitializer& Initializer = Data.RayTracingGeometryRHI->GetInitializer();

				ScheduledBuildsNumPrimitives += Initializer.TotalPrimitiveCount;

				if (Data.AuxiliaryDataOffset != INDEX_NONE)
				{
					AuxiliaryDataAllocator.Free(Data.AuxiliaryDataOffset, Data.AuxiliaryDataSize);
				}
				Data.AuxiliaryDataSize = Initializer.TotalPrimitiveCount;
				Data.AuxiliaryDataOffset = AuxiliaryDataAllocator.Allocate(Data.AuxiliaryDataSize);

				for (auto& Primitive : Data.Primitives)
				{
					if (bUsingNaniteRayTracing)
					{
						Primitive->SetCachedRayTracingInstanceGeometryRHI(Data.RayTracingGeometryRHI, Data.NumSegments);
					}

					auto NaniteProxy = static_cast<Nanite::FSceneProxyBase*>(Primitive->Proxy);
					NaniteProxy->SetRayTracingDataOffset(Data.GetPrimitiveShaderDataOffset());

					Primitive->Scene->GPUScene.AddPrimitiveToUpdate(Primitive->GetPersistentIndex(), EPrimitiveDirtyState::ChangedOther);
				}

				ScheduledBuilds.Add(PendingBuild.GeometryId);
			}

			// not using RemoveAtSwap to avoid starving requests in the middle
			// not expecting significant number of elements remaining anyway
			PendingBuilds.RemoveAt(0, ScheduledBuilds.Num() - PrevNumScheduled);

			DEC_DWORD_STAT_BY(STAT_NaniteRayTracingPendingBuilds, ScheduledBuilds.Num() - PrevNumScheduled);
		}

		while (StreamOutReadbackBuffersNumPending > 0)
		{
			uint32 Index = (StreamOutReadbackBuffersWriteIndex + MaxReadbackBuffers - StreamOutReadbackBuffersNumPending) % MaxReadbackBuffers;
			FStreamOutReadbackData& ReadbackData = StreamOutReadbackBuffers[Index];
			if (ReadbackData.MeshDataReadbackBuffer->IsReady())
			{
				StreamOutReadbackBuffersNumPending--;

				auto MeshDataReadbackBufferPtr = (const uint32*)ReadbackData.MeshDataReadbackBuffer->Lock(ReadbackData.NumMeshDataEntries * sizeof(uint32));

				for (int32 GeometryIndex = 0; GeometryIndex < ReadbackData.RequestGeometryIds.Num(); ++GeometryIndex)
				{
					const uint32 GeometryId = ReadbackData.RequestGeometryIds[GeometryIndex];
					FInternalData& Data = *Geometries[GeometryId];

					auto Header = (const FStreamOutMeshDataHeader*)(MeshDataReadbackBufferPtr + Data.BaseMeshDataOffset);
					auto Segments = (const FStreamOutMeshDataSegment*)(Header + 1);

					if (Data.NumAssemblyTransforms == 0)
					{
						check(Header->NumClusters <= Data.NumResidentClusters);
					}

					const uint32 VertexBufferOffset = Header->VertexBufferOffset;
					const uint32 IndexBufferOffset = Header->IndexBufferOffset;
					const uint32 NumVertices = Header->NumVertices;

					if (VertexBufferOffset == 0xFFFFFFFFu || IndexBufferOffset == 0xFFFFFFFFu)
					{
						// ran out of space in StreamOut buffers
						Data.bUpdating = false;
						Data.BaseMeshDataOffset = -1;

						check(Data.StagingAuxiliaryDataOffset != INDEX_NONE);
						Data.StagingAuxiliaryDataOffset = INDEX_NONE;

						GeometriesPendingUpdate.Add(GeometryId); // request update again

						DEC_DWORD_STAT_BY(STAT_NaniteRayTracingInFlightUpdates, 1);
						INC_DWORD_STAT_BY(STAT_NaniteRayTracingFailedStreamOutRequests, 1);

#if !UE_BUILD_SHIPPING
						NumVerticesHighWaterMark = FMath::Max(NumVerticesHighWaterMark, (int32)Header->NumVertices);
						NumIndicesHighWaterMark = FMath::Max(NumIndicesHighWaterMark, (int32)Header->NumIndices);
#endif

						continue;
					}

					FRayTracingGeometryInitializer Initializer;
					Initializer.DebugName = Data.DebugName;
// 					Initializer.bFastBuild = false;
// 					Initializer.bAllowUpdate = false;
					Initializer.bAllowCompaction = false;

					Initializer.IndexBuffer = IndexBuffer->GetRHI();
					Initializer.IndexBufferStride = sizeof(uint32);
					Initializer.IndexBufferOffset = IndexBufferOffset * sizeof(uint32);

					Initializer.TotalPrimitiveCount = 0;

					Initializer.Segments.SetNum(Data.NumSegments);

					for (uint32 SegmentIndex = 0; SegmentIndex < Data.NumSegments; ++SegmentIndex)
					{
						const uint32 NumIndices = Segments[SegmentIndex].NumIndices;
						const uint32 FirstIndex = Segments[SegmentIndex].FirstIndex;

						FRayTracingGeometrySegment& Segment = Initializer.Segments[SegmentIndex];
						Segment.FirstPrimitive = FirstIndex / 3;
						Segment.NumPrimitives = NumIndices / 3;
						Segment.VertexBuffer = VertexBuffer->GetRHI();
						Segment.VertexBufferOffset = VertexBufferOffset * sizeof(FVector3f);
						Segment.MaxVertices = NumVertices;

						Initializer.TotalPrimitiveCount += Segment.NumPrimitives;
					}

					FRayTracingGeometryRHIRef RayTracingGeometryRHI = GraphBuilder.RHICmdList.CreateRayTracingGeometry(Initializer);

					if (ScheduledBuildsNumPrimitives < GNaniteRayTracingMaxBuiltPrimitivesPerFrame)
					{
						ScheduledBuildsNumPrimitives += RayTracingGeometryRHI->GetInitializer().TotalPrimitiveCount;

						Data.RayTracingGeometryRHI = MoveTemp(RayTracingGeometryRHI);

						if (Data.AuxiliaryDataOffset != INDEX_NONE)
						{
							AuxiliaryDataAllocator.Free(Data.AuxiliaryDataOffset, Data.AuxiliaryDataSize);
						}
						// allocate persistent auxiliary range
						Data.AuxiliaryDataSize = CalculateAuxiliaryDataSizeInUints(Initializer.TotalPrimitiveCount);
						Data.AuxiliaryDataOffset = AuxiliaryDataAllocator.Allocate(Data.AuxiliaryDataSize);

						for (auto& Primitive : Data.Primitives)
						{
							if (bUsingNaniteRayTracing)
							{
								Primitive->SetCachedRayTracingInstanceGeometryRHI(Data.RayTracingGeometryRHI, Data.NumSegments);
							}

							auto NaniteProxy = static_cast<Nanite::FSceneProxyBase*>(Primitive->Proxy);
							NaniteProxy->SetRayTracingDataOffset(Data.GetPrimitiveShaderDataOffset());

							Primitive->Scene->GPUScene.AddPrimitiveToUpdate(Primitive->GetPersistentIndex(), EPrimitiveDirtyState::ChangedOther);
						}

						ScheduledBuilds.Add(GeometryId);
					}
					else
					{
						FPendingBuild PendingBuild;
						PendingBuild.GeometryId = GeometryId;
						PendingBuild.RayTracingGeometryRHI = MoveTemp(RayTracingGeometryRHI);
						PendingBuilds.Add(MoveTemp(PendingBuild));

						INC_DWORD_STAT_BY(STAT_NaniteRayTracingPendingBuilds, 1);
					}
				}

				ReadbackData.RequestGeometryIds.Empty();
				ReadbackData.MeshDataReadbackBuffer->Unlock();
			}
			else
			{
				break;
			}
		}

		INC_DWORD_STAT_BY(STAT_NaniteRayTracingScheduledBuildsNumPrimitives, ScheduledBuildsNumPrimitives - PrevScheduledBuildsNumPrimitives);
	}

	void FRayTracingManager::PostStreamingUpdate(FRDGBuilder& GraphBuilder)
	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, NaniteRayTracing, "NaniteRayTracing::PostStreamingUpdate");

		const TMap<uint32, uint32> NewModifiedResources = Nanite::GStreamingManager.GetAndClearModifiedResources();

		TSet<Nanite::FPageInfo> NewInstalledPages;
		TSet<Nanite::FPageInfo> NewUninstalledPages;
		Nanite::GStreamingManager.GetAndClearModifiedPages(NewInstalledPages, NewUninstalledPages);

		RequestUpdates(NewModifiedResources, NewInstalledPages, NewUninstalledPages);

		if (GetRayTracingMode() == ERayTracingMode::CLAS)
		{
			if (CVarNaniteRayTracingDebug.GetValueOnRenderThread())
			{
				StatsBufferRDG = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NANITERT_STAT_NUM), TEXT("NaniteRayTracing.StatsBuffer"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(StatsBufferRDG), 0);
				StatsBufferUAV = GraphBuilder.CreateUAV(StatsBufferRDG, ERDGUnorderedAccessViewFlags::SkipBarrier);
			}

			if (GNaniteRayTracingUpdate)
			{
				UpdateCLASMaxSize();

				// Allocate buffers for the worst case cluster counts we may need
				const uint32 MaxClustersPerBuild = GetMaxPageInstallBatchSize() * NANITE_MAX_CLUSTERS_PER_PAGE;
				check(MaxClustersPerBuild > 0);
				if (!StreamOutBuffers || StreamOutBuffers->MaxClusters != MaxClustersPerBuild)
				{
					StreamOutBuffers = MakeShared<FClusterStreamOutBuffers>((uint32)MaxClustersPerBuild);
				}
				StreamOutBuffers->Initialize(GraphBuilder, MaxGeometryIndex, MaxUniqueGeometryCount);

				ResizeCLASBufferIfNeeded(GraphBuilder);

				ProcessPendingPages(GraphBuilder);
			}
		}
		else
		{
			ResetPageState(GraphBuilder);

			CLASBuffer = nullptr;
			CLASAllocatorBuffer = nullptr;

			PageDataBuffer = nullptr;
			PageDataUploadBuffer.Release();

			CLASDataBuffer = nullptr;
			CLASDataAllocator.Empty();

			StreamOutBuffers = nullptr;

			CLASPoolBlockSize = 0;
			CLASPoolNumBlocks = 0;
			CLASNumRequiredBlocks = 0;
			CLASNumRootClusters = 0;
			CLASNumBlocksAllocated = 0;
			CLASNumPagesAllocated = 0;
			CLASNumReservedBlocksInFlight = 0;
			bPendingCLASAllocatorReadback = false;

			MaxGPUPageIndex = 0;

			SET_MEMORY_STAT(STAT_NaniteRayTracingCLASBufferSize, 0);
			SET_MEMORY_STAT(STAT_NaniteRayTracingStagingSize, 0);
			SET_MEMORY_STAT(STAT_NaniteRayTracingScratchSize, 0);
		}

		SET_MEMORY_STAT(STAT_NaniteRayTracingCLASAllocatedSize, uint64(CLASNumBlocksAllocated) * CLASPoolBlockSize);
		SET_MEMORY_STAT(STAT_NaniteRayTracingCLASRequiredSize, (uint64(CLASNumRequiredBlocks) + GetEstimatedNumBlocksForClusters(CLASNumDeferredClusters)) * CLASPoolBlockSize);
	}

	void FRayTracingManager::PreRender(FRDGBuilder& GraphBuilder, FSceneUniformBuffer& SceneUniformBuffer, FIntPoint RasterTextureSize)
	{
		RDG_EVENT_SCOPE_STAT(GraphBuilder, NaniteRayTracing, "NaniteRayTracing::PreRender");

		if (!GNaniteRayTracingUpdate)
		{
			return;
		}

		UpdateStreaming(GraphBuilder, SceneUniformBuffer, RasterTextureSize);

		ProcessUpdateRequestsModeStreamOut(GraphBuilder, SceneUniformBuffer);
		
		ProcessUpdateRequestsModeCLAS(GraphBuilder, SceneUniformBuffer);
	}

	void FRayTracingManager::PostRender(FRDGBuilder& GraphBuilder)
	{
		VisibleGeometries.Empty();
		VisibleViews.Reset();
		VisiblePrimitives.Reset();

		// clear RDG resources since they can't be reused over multiple frames

		if (StreamOutBuffers)
		{
			StreamOutBuffers->Cleanup();
		}

		StatsBufferRDG = nullptr;
		StatsBufferUAV = nullptr;
		LastUniformBuffer = nullptr;
	}

	void FRayTracingManager::RenderDebugInfo(FRDGBuilder& GraphBuilder)
	{
		if (GetRayTracingMode() == ERayTracingMode::CLAS)
		{
			DebugModeCLAS(GraphBuilder);
		}
	}

	void FRayTracingManager::ResetPageState(FRDGBuilder& GraphBuilder)
	{
		//UE_LOGF(LogRenderer, Warning, "FRayTracingManager::ResetPageState()\n");

		// Drop all per-page CLAS state and requeue every tracked page for a fresh add + CLAS build.

		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		if (CLASAllocatorBuffer != nullptr)
		{
			FRDGBufferRef CLASAllocatorBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASAllocatorBuffer);
			FRDGBufferUAVRef CLASAllocatorBufferUAV = GraphBuilder.CreateUAV(CLASAllocatorBufferRDG);

			FNaniteRayTracingResetAllocatorCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingResetAllocatorCS::FParameters>();
			PassParameters->RWAllocator = CLASAllocatorBufferUAV;
			PassParameters->NumBlocks = CLASPoolNumBlocks;

			FNaniteRayTracingResetAllocatorCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingResetAllocatorCS>(PermutationVector);
			FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(CLASPoolNumBlocks, FNaniteRayTracingResetAllocatorCS::ThreadGroupSize);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::ResetCLASAllocator"), ComputeShader, PassParameters, GroupCount);
		}

		if (!PageDataMap.IsEmpty())
		{
			Nanite::GStreamingManager.UninstallAllClas(GraphBuilder);
		}

		for (auto& PageInfo : PagesPendingRemove)
		{
			PageDataMap.Remove(PageInfo.GPUPageIndex);
			++GPUPageIndexToVersion.FindChecked(PageInfo.GPUPageIndex);
		}

		PagesPendingRemove.Reset();

		for (const auto& PageDataPair : PageDataMap)
		{
			FPageInfo PageInfo;
			PageInfo.GPUPageIndex = PageDataPair.Key;
			PageInfo.NumClusters = PageDataPair.Value.NumClusters;
			PageInfo.RuntimeResourceID = PageDataPair.Value.RuntimeResourceID;

			PagesPendingAdd.Add(PageInfo);
		}

		PageDataMap.Reset();
		CLASDataAllocator.Reset();
		PagesPendingCLASBuild.Reset();
		PagesFailedAllocation.Reset();
		CLASNumRequiredBlocks = 0;
		CLASNumRootClusters = 0;
		CLASNumBlocksAllocated = 0;
		CLASNumPagesAllocated = 0;
		CLASNumClustersInRequiredBlocks = 0;
		NumPagesDeferredForCLASBudget = 0;
		MaxDeferredPageBlocks = 0;
		CLASNumDeferredClusters = 0;

		QualityScalingManager.Reset();
		QualityScaleFactor = 1.0f;

		// CLASPoolNumBlocks can change here, so allow a page to warn again against the new pool.
		EstimatedPageBlocksHighWaterMark = 0;

		// Every reservation is owned by an installed page, and PageDataMap was just emptied.
		CLASNumReservedBlocksInFlight = 0;

		for (FBLASClusterCountReadbackData& ReadbackData : BLASClusterCountReadbackDatas)
		{
			ReadbackData.Requests.Reset();
		}
	}

	uint32 FRayTracingManager::GetRequestedCLASBlockSize() const
	{
		int32 RequestedSize = CVarNaniteRayTracingCLASAllocationSize.GetValueOnRenderThread();
		check(CLASMaxSize > 0);
		uint32 Size = RequestedSize > 0 ? FMath::Max((uint32)RequestedSize, CLASMaxSize) : CLASMaxSize;
		Size = AlignArbitrary(Size, GRHIGlobals.RayTracing.ClusterAccelerationStructureAlignment);
		return Size;
	}

	void FRayTracingManager::ResizeCLASBufferIfNeeded(FRDGBuilder& GraphBuilder)
	{
		// D3D12 limits resources to 2048MB.
		const uint32 CLASBufferSizeMB = FMath::Clamp(CVarNaniteRayTracingCLASBufferSizeMB.GetValueOnRenderThread(), 16, GResourceLimitSizeMB);
		const uint32 CLASBufferSize = CLASBufferSizeMB * 1024 * 1024;

		FRDGBufferDesc CLASBufferDesc;
		CLASBufferDesc.Usage = EBufferUsageFlags::AccelerationStructure;
		CLASBufferDesc.BytesPerElement = GRHIGlobals.RayTracing.ClusterAccelerationStructureAlignment;
		CLASBufferDesc.NumElements = FMath::DivideAndRoundUp(CLASBufferSize, CLASBufferDesc.BytesPerElement);

		const bool bReallocated = AllocatePooledBuffer(CLASBufferDesc, CLASBuffer, TEXT("NaniteRayTracing.CLASBuffer"));

		uint32 RequestedBlockSize = GetRequestedCLASBlockSize();

		const bool bBlockSizeChanged = (RequestedBlockSize != CLASPoolBlockSize);

		if (bReallocated || bBlockSizeChanged)
		{
			if (bBlockSizeChanged && CLASPoolBlockSize != 0)
			{
				UE_LOGF(LogRenderer, Warning,
					"Nanite Ray Tracing CLAS pool per-slot size changed from (%u) to (%u) bytes at runtime "
					"(MaxGeometryIndex %u, MaxUniqueGeometryCount %u). This resize is expensive since it invalidates all resident CLAS. "
					"Increase r.RayTracing.Nanite.CLASAllocationSize to cover your content and avoid runtime resizes.",
					CLASPoolBlockSize, RequestedBlockSize, MaxGeometryIndex, MaxUniqueGeometryCount);
			}

			CLASPoolBlockSize = RequestedBlockSize;
			CLASPoolNumBlocks = FMath::DivideAndRoundDown(CLASBufferSize, CLASPoolBlockSize);

			// 1 uint for count + N for free list
			{
				FRDGBufferDesc BufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(int32), 1 + CLASPoolNumBlocks);
				BufferDesc.Usage = EBufferUsageFlags(BufferDesc.Usage | BUF_SourceCopy);
				AllocatePooledBuffer(BufferDesc, CLASAllocatorBuffer, TEXT("NaniteRayTracing.CLASAllocator"));
			}
			
			ResetPageState(GraphBuilder);

			SET_MEMORY_STAT(STAT_NaniteRayTracingCLASBufferSize, CLASBuffer->GetSize());
		}
	}

	void FRayTracingManager::ResizeBLASCacheIfNeeded(FRDGBuilder& GraphBuilder)
	{
		const bool bEnableBLASCache = GNaniteRayTracingBLASCache && GNaniteRayTracingReferenceInstances;
		if (bEnableBLASCache)
		{
			const int32 BLASCacheSizeMB = FMath::Clamp(GNaniteRayTracingBLASCacheSizeMB, 1, 2048);
			const uint32 DesiredBLASCacheSize = AlignArbitrary((uint32)(BLASCacheSizeMB * 1024 * 1024), GRHIGlobals.RayTracing.AccelerationStructureAlignment);
			if (!BLASCache || BLASCache->GetMaxSizeBytes() != DesiredBLASCacheSize)
			{
				BLASCache = MakeShared<FNaniteRayTracingBLASCache>(DesiredBLASCacheSize);
			}

			BLASCache->GrowToNumSlots((uint32)BLASDataAllocator.GetMaxSize());
		}
		else
		{
			BLASCache = nullptr;
		}
	}

	void FRayTracingManager::UpdateCLASMaxSize()
	{
		const bool bNeedsUpdate = (CLASMaxSize <= 0)
			|| (CLASMaxSizeMaxGeometryIndex != MaxGeometryIndex)
			|| (CLASMaxSizeMaxUniqueGeometryCount != MaxUniqueGeometryCount);

		if (!bNeedsUpdate)
		{
			return;
		}

		FRayTracingClusterOperationInitializer ClusterOpInitializer = {};
		ClusterOpInitializer.MaxResultCount = 1;
		ClusterOpInitializer.Type = ERayTracingClusterOperationType::CLAS_BUILD;
		ClusterOpInitializer.Mode = ERayTracingClusterOperationMode::EXPLICIT_DESTINATIONS;
		ClusterOpInitializer.Flags = ERayTracingClusterOperationFlags::FAST_TRACE;
		ClusterOpInitializer.Operation.CLAS.VertexFormat = VET_Float3;
		ClusterOpInitializer.Operation.CLAS.MaxGeometryIndex = MaxGeometryIndex;
		ClusterOpInitializer.Operation.CLAS.MaxUniqueGeometryCount = MaxUniqueGeometryCount;
		ClusterOpInitializer.Operation.CLAS.MaxTriangleCount = NANITE_MAX_CLUSTER_TRIANGLES;
		ClusterOpInitializer.Operation.CLAS.MaxVertexCount = NANITE_MAX_CLUSTER_VERTICES;
		ClusterOpInitializer.Operation.CLAS.MaxTotalTriangleCount = NANITE_MAX_CLUSTER_TRIANGLES;
		ClusterOpInitializer.Operation.CLAS.MaxTotalVertexCount = NANITE_MAX_CLUSTER_VERTICES;

		FRayTracingClusterOperationSize CLASSize = RHICalcRayTracingClusterOperationSize(ClusterOpInitializer);
		CLASMaxSize = CLASSize.ResultMaxSizeInBytes;

		CLASMaxSizeMaxGeometryIndex = MaxGeometryIndex;
		CLASMaxSizeMaxUniqueGeometryCount = MaxUniqueGeometryCount;
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FNaniteRayTracingResourceAddressesParams, )
		// TODO: Need way to specify buffer parameters so resources are created and address queried
		// Currently using UAVCompute to avoid asserts related to resources not yet produced...
		RDG_BUFFER_ACCESS(ResourceAddressesBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(VertexBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(IndexBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(GeometryIndexAndFlagsBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(CLASBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(BLASStagingBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(CLASAddressesBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(BLASCacheBuffer, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FNaniteRayTracingBuildCLASesParams, )
		RDG_BUFFER_ACCESS(ScratchBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(ClusterCountBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(DescriptorsBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(CLASSizesBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(CLASAddressesBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(CLASBuffer, ERHIAccess::BVHWrite)

		RDG_BUFFER_ACCESS(VertexBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(IndexBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(GeometryIndexAndFlagsBuffer, ERHIAccess::SRVCompute)
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FNaniteRayTracingMoveASesParams, )
		RDG_BUFFER_ACCESS(ScratchBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(CountBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(SrcAddressesBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(DstAddressesBuffer, ERHIAccess::SRVCompute)

		RDG_BUFFER_ACCESS(StagingBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(DstBuffer, ERHIAccess::BVHWrite)
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FNaniteRayTracingBuildBLASesParams, )
		RDG_BUFFER_ACCESS(ScratchBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(BLASCountBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(DescriptorsBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(BLASSizesBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(BLASAddressesBuffer, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(BLASStagingBuffer, ERHIAccess::BVHWrite)

		RDG_BUFFER_ACCESS(CLASAddressesBuffer, ERHIAccess::SRVCompute)
		RDG_BUFFER_ACCESS(CLASBuffer, ERHIAccess::SRVCompute)
	END_SHADER_PARAMETER_STRUCT()

	FRayTracingManager::FClusterStreamOutBuffers::FClusterStreamOutBuffers(uint32 MaxClusters)
		: MaxClusters(MaxClusters)
		, MaxNumVertices(MaxClusters * NANITE_MAX_CLUSTER_VERTICES)
		, MaxNumIndices(MaxClusters * NANITE_MAX_CLUSTER_TRIANGLES * 3)
		, MaxNumTriangles(MaxClusters * NANITE_MAX_CLUSTER_TRIANGLES)
	{

	}

	void FRayTracingManager::FClusterStreamOutBuffers::Initialize(FRDGBuilder& GraphBuilder, uint32 InMaxGeometryIndex, uint32 InMaxUniqueGeometryCount)
	{
		if ((MaxGeometryIndex != InMaxGeometryIndex) || (MaxUniqueGeometryCount != InMaxUniqueGeometryCount))
		{
			bUpdateClusterBuildOpSize = true;
		}

		if (bUpdateClusterBuildOpSize)
		{
			MaxGeometryIndex = InMaxGeometryIndex;
			MaxUniqueGeometryCount = InMaxUniqueGeometryCount;

			// Query sizes for CLAS build
			ClusterBuildOpInitializer.MaxResultCount = MaxClusters;
			ClusterBuildOpInitializer.Type = ERayTracingClusterOperationType::CLAS_BUILD;
			ClusterBuildOpInitializer.Mode = ERayTracingClusterOperationMode::IMPLICIT_DESTINATIONS;
			ClusterBuildOpInitializer.Flags = ERayTracingClusterOperationFlags::FAST_TRACE;
			ClusterBuildOpInitializer.Operation.CLAS.VertexFormat = VET_Float3;
			ClusterBuildOpInitializer.Operation.CLAS.MaxGeometryIndex = MaxGeometryIndex;
			ClusterBuildOpInitializer.Operation.CLAS.MaxUniqueGeometryCount = MaxUniqueGeometryCount;
			ClusterBuildOpInitializer.Operation.CLAS.MaxTriangleCount = NANITE_MAX_CLUSTER_TRIANGLES;
			ClusterBuildOpInitializer.Operation.CLAS.MaxVertexCount = NANITE_MAX_CLUSTER_VERTICES;
			ClusterBuildOpInitializer.Operation.CLAS.MaxTotalTriangleCount = NANITE_MAX_CLUSTER_TRIANGLES * MaxClusters;
			ClusterBuildOpInitializer.Operation.CLAS.MaxTotalVertexCount = NANITE_MAX_CLUSTER_VERTICES * MaxClusters;

			ClusterBuildOpSize = RHICalcRayTracingClusterOperationSize(ClusterBuildOpInitializer);
			bUpdateClusterBuildOpSize = false;
		}

		FRDGBufferDesc ClusterVertexBufferDesc = FRDGBufferDesc::CreateByteAddressDesc(sizeof(float) * 3 * FMath::Max(MaxNumVertices, 32U));
		ClusterVertexBuffer = GraphBuilder.CreateBuffer(ClusterVertexBufferDesc, TEXT("NaniteRayTracing.CLASVertexBuffer"));

		FRDGBufferDesc ClusterIndexBufferDesc = FRDGBufferDesc::CreateByteAddressDesc(sizeof(uint32) * FMath::Max(MaxNumIndices, 32U));
		ClusterIndexBuffer = GraphBuilder.CreateBuffer(ClusterIndexBufferDesc, TEXT("NaniteRayTracing.CLASIndexBuffer"));

		FRDGBufferDesc ClusterGeometryIndexAndFlagsBufferDesc = FRDGBufferDesc::CreateByteAddressDesc(sizeof(uint32) * FMath::Max(MaxNumTriangles, 32U));
		ClusterGeometryIndexAndFlagsBuffer = GraphBuilder.CreateBuffer(ClusterGeometryIndexAndFlagsBufferDesc, TEXT("NaniteRayTracing.CLASGeometryIndexAndFlagsBuffer"));

		FRDGBufferDesc ClusterCountBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1);
		ClusterCountBuffer = GraphBuilder.CreateBuffer(ClusterCountBufferDesc, TEXT("NaniteRayTracing.CLASCountBuffer"));

		FRDGBufferDesc ClusterBuildDescBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(RAYTRACING_CLUSTER_OPS_BUILD_CLAS_DESC), MaxClusters);
		ClusterBuildDescBuffer = GraphBuilder.CreateBuffer(ClusterBuildDescBufferDesc, TEXT("NaniteRayTracing.CLASBuildDescBuffer"));

		// For CLAS build we have a fixed size so can ensure we have at least enough scratch/staging for that up front
		RequestScratch(GraphBuilder, ClusterBuildOpSize.ScratchSizeInBytes);
		RequestStaging(GraphBuilder, ClusterBuildOpSize.ResultMaxSizeInBytes);
	}

	void FRayTracingManager::FClusterStreamOutBuffers::RequestScratch(FRDGBuilder& GraphBuilder, uint32 Size)
	{
		if (Size > ScratchSize)
		{
			const uint32 OldScratchSize = ScratchSize;

			// TODO: Experiment with this heuristic
			ScratchSize = FMath::RoundUpToPowerOfTwo(Size);

			if (ScratchBuffer)
			{
				UE_LOGF(LogRenderer, Display, "Resizing Nanite Ray Tracing stream out scratch buffer from (%u) to (%u) MBs.",
					FUnitConversion::Convert(OldScratchSize, EUnit::Bytes, EUnit::Megabytes), FUnitConversion::Convert(ScratchSize, EUnit::Bytes, EUnit::Megabytes));
			}
			ScratchBuffer = nullptr;
		}

		if (!ScratchBuffer)
		{
			FRDGBufferDesc BufferDesc;
			BufferDesc.Usage = EBufferUsageFlags::RayTracingScratch | EBufferUsageFlags::StructuredBuffer;
			BufferDesc.BytesPerElement = GRHIGlobals.RayTracing.ScratchBufferAlignment;
			BufferDesc.NumElements = FMath::DivideAndRoundUp<uint32>(ScratchSize, BufferDesc.BytesPerElement);

			ScratchBuffer = GraphBuilder.CreateBuffer(BufferDesc, TEXT("NaniteRayTracing.ScratchBuffer"));
		}
	}

	void FRayTracingManager::FClusterStreamOutBuffers::RequestStaging(FRDGBuilder& GraphBuilder, uint32 Size)
	{
		if (Size > StagingSize)
		{
			const uint32 OldStagingSize = StagingSize;

			// TODO: Experiment with this heuristic
			StagingSize = FMath::RoundUpToPowerOfTwo(Size);

			if (StagingBuffer)
			{
				UE_LOGF(LogRenderer, Display, "Resizing Nanite Ray Tracing stream out staging buffer from (%u) to (%u) MBs.",
					FUnitConversion::Convert(OldStagingSize, EUnit::Bytes, EUnit::Megabytes), FUnitConversion::Convert(StagingSize, EUnit::Bytes, EUnit::Megabytes));
			}
			StagingBuffer = nullptr;
		}

		if (!StagingBuffer)
		{
			// This buffer may store CLASes or BLASes so take the most restrictive of the two alignments
			const uint32 Alignment = FMath::Max(GRHIGlobals.RayTracing.AccelerationStructureAlignment, GRHIGlobals.RayTracing.ClusterAccelerationStructureAlignment);

			FRDGBufferDesc BufferDesc;
			BufferDesc.Usage = EBufferUsageFlags::AccelerationStructure;
			BufferDesc.BytesPerElement = Alignment;
			BufferDesc.NumElements = FMath::DivideAndRoundUp<uint32>(StagingSize, BufferDesc.BytesPerElement);

			StagingBuffer = GraphBuilder.CreateBuffer(BufferDesc, TEXT("NaniteRayTracing.StagingBuffer"));
		}
	}

	void FRayTracingManager::FClusterStreamOutBuffers::Cleanup()
	{
		SET_MEMORY_STAT(STAT_NaniteRayTracingScratchSize, ScratchBuffer ? ScratchBuffer->GetSize() : 0U);
		SET_MEMORY_STAT(STAT_NaniteRayTracingStagingSize, StagingBuffer ? StagingBuffer->GetSize() : 0U);

		// Drop references to the RDG buffers
		ClusterVertexBuffer 				= nullptr;
		ClusterIndexBuffer 					= nullptr;
		ClusterGeometryIndexAndFlagsBuffer	= nullptr;
		ClusterCountBuffer 					= nullptr;
		ClusterBuildDescBuffer 				= nullptr;
		ScratchBuffer 						= nullptr;
		StagingBuffer 						= nullptr;
	}

	uint32 FRayTracingManager::GetEstimatedNumBlocksForClusters(uint32 NumClusters) const
	{
		checkSlow(IsInRenderingThread());

		if (NumClusters == 0)
		{
			return 0;
		}

		if (CLASNumClustersInRequiredBlocks == 0)
		{
			// When we don't have actual build results to estimate the size from, use worse case based on CLASMaxSize.
			const uint32 CLASAlignment = GRHIGlobals.RayTracing.ClusterAccelerationStructureAlignment;
			check(CLASAlignment > 0 && CLASMaxSize > 0);
			const uint32 MaxClusterAlignedSize = AlignArbitrary(CLASMaxSize, CLASAlignment);
			const uint32 MaxClustersPerBlock = FMath::Max(1u, CLASPoolBlockSize / MaxClusterAlignedSize);

			return FMath::DivideAndRoundUp(NumClusters, MaxClustersPerBlock);
		}

		return FMath::Max(1u, uint32((uint64(NumClusters) * CLASNumRequiredBlocks) / CLASNumClustersInRequiredBlocks));
	}

	uint32 FRayTracingManager::GetMaxPageInstallBatchSize() const
	{
		return FMath::Max(1, CVarNaniteRayTracingMaxPageInstallBatchSize.GetValueOnRenderThread());
	}

	void FRayTracingManager::BuildCLASForPages(
		FRDGBuilder& GraphBuilder,
		const TArray<FPageInfo>& Pages,
		FRDGBufferRef ResourceAddressesBufferRDG,
		FRDGBufferRef PageAllocationResultsBuffer,
		uint32 MaxPageAllocationResults,
		uint32 BaseResultIndex)
	{
		check(StreamOutBuffers);
		check(StreamOutBuffers->MaxClusters >= (uint32)Pages.Num() * NANITE_MAX_CLUSTERS_PER_PAGE);

		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		FRDGBufferRef CLASBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASBuffer);

		FRDGBufferRef CLASAllocatorBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASAllocatorBuffer);
		FRDGBufferUAVRef CLASAllocatorBufferUAV = GraphBuilder.CreateUAV(CLASAllocatorBufferRDG);

		uint32 NumInstalledClusters = 0;

		for (const FPageInfo& PageInfo : Pages)
		{
			NumInstalledClusters += PageInfo.NumClusters;
		}

		FRDGBufferRef CLASDataBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASDataBuffer);
		FRDGBufferRef PageDataBufferRDG = GraphBuilder.RegisterExternalBuffer(PageDataBuffer);
		FRDGBufferRef SegmentMappingBufferRDG = GraphBuilder.RegisterExternalBuffer(SegmentMappingBuffer);

		// Upload cluster stream out request buffer

		FRDGBufferRef StreamOutRequestBuffer = nullptr;
		FRDGBufferRef AllocateClustersRequestBuffer = nullptr;

		{
			FRDGUploadData<FClusterStreamOutRequest> StreamOutUploadData(GraphBuilder, NumInstalledClusters);
			FRDGUploadData<FAllocateClustersRequest> AllocateClustersUploadData(GraphBuilder, Pages.Num());

			uint32 StreamOutIndex = 0;
			uint32 AllocateClustersIndex = 0;

			uint32 BaseCLASIndex = 0;

			for (const FPageInfo& PageInfo : Pages)
			{
				const uint32 GeometryId = ResourceToRayTracingIdMap.FindChecked(PageInfo.RuntimeResourceID);
				const FInternalData& Data = *Geometries[GeometryId];

				for (uint32 ClusterIndex = 0; ClusterIndex < PageInfo.NumClusters; ++ClusterIndex)
				{
					FClusterStreamOutRequest& Request = StreamOutUploadData[StreamOutIndex];
					Request.GPUPageIndex = PageInfo.GPUPageIndex;
					Request.ClusterIndex = ClusterIndex;
					Request.VertexBufferOffset = StreamOutIndex * NANITE_MAX_CLUSTER_VERTICES * 3 * sizeof(float);
					Request.IndexBufferOffset = StreamOutIndex * NANITE_MAX_CLUSTER_TRIANGLES * 3 * sizeof(uint32);
					Request.GeometryIndexAndFlagsBufferOffset = StreamOutIndex * NANITE_MAX_CLUSTER_TRIANGLES * sizeof(uint32);
					Request.SegmentMappingOffset = Data.SegmentMappingOffset;

					++StreamOutIndex;
				}

				FPageData& PageData = PageDataMap.FindChecked(PageInfo.GPUPageIndex);
				check(PageData.NumClusters == PageInfo.NumClusters);

				FAllocateClustersRequest& Request = AllocateClustersUploadData[AllocateClustersIndex];
				Request.BaseCLASIndex = BaseCLASIndex;
				Request.NumClusters = PageData.NumClusters;
				Request.GPUPageIndex = PageInfo.GPUPageIndex;
				Request.Version = GPUPageIndexToVersion[PageInfo.GPUPageIndex];

				++AllocateClustersIndex;

				BaseCLASIndex += PageData.NumClusters; // one entry per cluster
			}

			StreamOutRequestBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.StreamOutRequestBuffer"), StreamOutUploadData);
			AllocateClustersRequestBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.AllocateClustersRequestBuffer"), AllocateClustersUploadData);
		}

		StreamOutClusters(
			GraphBuilder,
			ShaderMap,
			NumInstalledClusters,
			StreamOutRequestBuffer,
			ResourceAddressesBufferRDG,
			SegmentMappingBufferRDG);

		FRDGBufferDesc CLASSizesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumInstalledClusters);
		FRDGBufferRef CLASSizesBuffer = GraphBuilder.CreateBuffer(CLASSizesBufferDesc, TEXT("NaniteRayTracing.CLASSizesBuffer"));

		FRDGBufferDesc CLASAddressesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(GPU_VIRTUAL_ADDRESS), NumInstalledClusters);
		FRDGBufferRef CLASAddressesBuffer = GraphBuilder.CreateBuffer(CLASAddressesBufferDesc, TEXT("NaniteRayTracing.CLASAddressesBuffer"));

		{
			FNaniteRayTracingBuildCLASesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingBuildCLASesParams>();
			PassParams->ScratchBuffer = StreamOutBuffers->ScratchBuffer;
			PassParams->ClusterCountBuffer = StreamOutBuffers->ClusterCountBuffer;
			PassParams->DescriptorsBuffer = StreamOutBuffers->ClusterBuildDescBuffer;
			PassParams->CLASSizesBuffer = CLASSizesBuffer;
			PassParams->CLASAddressesBuffer = CLASAddressesBuffer;
			PassParams->CLASBuffer = StreamOutBuffers->StagingBuffer;
			PassParams->VertexBuffer = StreamOutBuffers->ClusterVertexBuffer;
			PassParams->IndexBuffer = StreamOutBuffers->ClusterIndexBuffer;
			PassParams->GeometryIndexAndFlagsBuffer = StreamOutBuffers->ClusterGeometryIndexAndFlagsBuffer;

			GraphBuilder.AddPass(RDG_EVENT_NAME("NaniteRayTracing::BuildCLASes"), PassParams, ERDGPassFlags::Compute,
				[PassParams, ClusterOpInitializer = StreamOutBuffers->ClusterBuildOpInitializer](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
				{
					FRayTracingClusterOperationParams OpParams = {};
					OpParams.Initializer = ClusterOpInitializer;

					OpParams.Resources.In.Scratch = PassParams->ScratchBuffer->GetRHI();
					OpParams.Resources.In.Descriptors = PassParams->DescriptorsBuffer->GetRHI();
					OpParams.Resources.In.ResultCount = PassParams->ClusterCountBuffer->GetRHI();

					OpParams.Resources.InOut.Addresses = PassParams->CLASAddressesBuffer->GetRHI();
					OpParams.Resources.Out.Sizes = PassParams->CLASSizesBuffer->GetRHI();
					OpParams.Resources.Out.AccelerationStructures = PassParams->CLASBuffer->GetRHI();

					OpParams.Resources.In.AdditionalResources.Add(PassParams->VertexBuffer->GetRHI());
					OpParams.Resources.In.AdditionalResources.Add(PassParams->IndexBuffer->GetRHI());
					OpParams.Resources.In.AdditionalResources.Add(PassParams->GeometryIndexAndFlagsBuffer->GetRHI());

					RHICmdList.ExecuteMultiIndirectClusterOperation(OpParams);
				});
		}

		FRDGBufferRef MoveCountBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("NaniteRayTracing.CLAS.MoveCountBuffer"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(MoveCountBuffer), 0);

		FRDGBufferDesc AddressesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(GPU_VIRTUAL_ADDRESS), NumInstalledClusters);
		FRDGBufferRef SrcAddressesBuffer = GraphBuilder.CreateBuffer(AddressesBufferDesc, TEXT("NaniteRayTracing.CLAS.SrcAddressesBuffer"));
		FRDGBufferRef DstAddressesBuffer = GraphBuilder.CreateBuffer(AddressesBufferDesc, TEXT("NaniteRayTracing.CLAS.DstAddressesBuffer"));

		{
			FNaniteRayTracingAllocateClusterCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingAllocateClusterCS::FParameters>();
			PassParameters->AllocateClustersRequests = GraphBuilder.CreateSRV(AllocateClustersRequestBuffer);
			PassParameters->NumAllocateClustersRequests = Pages.Num();
			PassParameters->CLASSizes = GraphBuilder.CreateSRV(CLASSizesBuffer);
			PassParameters->CLASAddresses = GraphBuilder.CreateSRV(CLASAddressesBuffer);
			PassParameters->NumCLAS = NumInstalledClusters;
			PassParameters->ResourceAddresses = GraphBuilder.CreateSRV(ResourceAddressesBufferRDG);
			PassParameters->RWAllocator = CLASAllocatorBufferUAV;
			PassParameters->BlockSize = CLASPoolBlockSize;
			PassParameters->PoolNumBlocks = CLASPoolNumBlocks;
			PassParameters->CLASBufferSize = CLASBuffer->GetSize();
			PassParameters->CLASAlignment = GRHIGlobals.RayTracing.ClusterAccelerationStructureAlignment;
			PassParameters->RWMoveCount = GraphBuilder.CreateUAV(MoveCountBuffer);
			PassParameters->RWSrcAddresses = GraphBuilder.CreateUAV(SrcAddressesBuffer);
			PassParameters->RWDstAddresses = GraphBuilder.CreateUAV(DstAddressesBuffer);
			PassParameters->RWPageDataBuffer = GraphBuilder.CreateUAV(PageDataBufferRDG);
			PassParameters->RWCLASData = GraphBuilder.CreateUAV(CLASDataBufferRDG);

			PassParameters->RWPageAllocationResults = GraphBuilder.CreateUAV(PageAllocationResultsBuffer);
			PassParameters->MaxPageAllocationResults = MaxPageAllocationResults;
			PassParameters->BaseResultIndex = BaseResultIndex;

			FNaniteRayTracingAllocateClusterCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingAllocateClusterCS>(PermutationVector);

			FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(Pages.Num(), FNaniteRayTracingAllocateClusterCS::ThreadGroupSize);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::AllocateClusters"), ComputeShader, PassParameters, GroupCount);
		}

		{
			FRayTracingClusterOperationInitializer MoveOpInitializer = {};
			MoveOpInitializer.MaxResultCount = NumInstalledClusters;
			MoveOpInitializer.Type = ERayTracingClusterOperationType::MOVE;
			MoveOpInitializer.Mode = ERayTracingClusterOperationMode::EXPLICIT_DESTINATIONS;
			MoveOpInitializer.Flags = ERayTracingClusterOperationFlags::NONE;
			MoveOpInitializer.Operation.Move.Type = ERayTracingClusterOperationMoveType::CLUSTER_LEVEL;
			MoveOpInitializer.Operation.Move.MaxBytes = StreamOutBuffers->ClusterBuildOpSize.ResultMaxSizeInBytes;

			FRayTracingClusterOperationSize MoveOpSize = RHICalcRayTracingClusterOperationSize(MoveOpInitializer);
			StreamOutBuffers->RequestScratch(GraphBuilder, MoveOpSize.ScratchSizeInBytes);

			FNaniteRayTracingMoveASesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingMoveASesParams>();
			PassParams->ScratchBuffer = StreamOutBuffers->ScratchBuffer;
			PassParams->CountBuffer = MoveCountBuffer;
			PassParams->SrcAddressesBuffer = SrcAddressesBuffer;
			PassParams->DstAddressesBuffer = DstAddressesBuffer;
			PassParams->StagingBuffer = StreamOutBuffers->StagingBuffer;
			PassParams->DstBuffer = CLASBufferRDG;

			GraphBuilder.AddPass(RDG_EVENT_NAME("NaniteRayTracing::MoveCLASes"), PassParams, ERDGPassFlags::Compute,
				[PassParams, MoveOpInitializer](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
				{
					FRayTracingClusterOperationParams OpParams = {};
					OpParams.Initializer = MoveOpInitializer;

					OpParams.Resources.In.Scratch = PassParams->ScratchBuffer->GetRHI();
					OpParams.Resources.In.Descriptors = PassParams->SrcAddressesBuffer->GetRHI();
					OpParams.Resources.In.ResultCount = PassParams->CountBuffer->GetRHI();

					OpParams.Resources.InOut.Addresses = PassParams->DstAddressesBuffer->GetRHI();
					//OpParams.Resources.Out.Sizes = PassParams->CLASSizesBuffer->GetRHI();

					OpParams.Resources.In.AdditionalResources.Add(PassParams->StagingBuffer->GetRHI());
					OpParams.Resources.In.AdditionalResources.Add(PassParams->DstBuffer->GetRHI());

					RHICmdList.ExecuteMultiIndirectClusterOperation(OpParams);
				});
		}

		// TODO: This can maybe move to ProcessPagesPendingAdd? Not sure if it needs to happen every iteration
		{
			FNaniteRayTracingClampAllocatorCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingClampAllocatorCS::FParameters>();
			PassParameters->RWAllocator = CLASAllocatorBufferUAV;
			PassParameters->NumBlocks = CLASPoolNumBlocks;

			FNaniteRayTracingClampAllocatorCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingClampAllocatorCS>(PermutationVector);
			FIntVector GroupCount = FIntVector(1, 1, 1);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::ClampCLASAllocator"), ComputeShader, PassParameters, GroupCount);
		}

		INC_DWORD_STAT_BY(STAT_NaniteRayTracingCLASBuilds, NumInstalledClusters);
	}

	void FRayTracingManager::ProcessPagesPendingAdd(FRDGBuilder& GraphBuilder)
	{
		if (PagesPendingAdd.IsEmpty())
		{
			return;
		}
		
		uint32 NumInstalledClusters = 0;

		for (const FPageInfo& PageInfo : PagesPendingAdd)
		{
			NumInstalledClusters += PageInfo.NumClusters;
		}

		FNaniteRayTracingASData NullCLASData;
		NullCLASData.Address = 0;
		NullCLASData.Size = 0;
		NullCLASData.AllocationIndex = uint32(-1);

		PagesPendingCLASBuild.Reserve(PagesPendingCLASBuild.Num() + PagesPendingAdd.Num());

		PageDataUploadBuffer.Init(GraphBuilder, PagesPendingAdd.Num(), sizeof(FNaniteRayTracingPageData), false, TEXT("NaniteRayTracing.PageDataUploadBuffer"));
		CLASDataUploadBuffer.Init(GraphBuilder, NumInstalledClusters, sizeof(FNaniteRayTracingASData), false, TEXT("NaniteRayTracing.CLASDataUploadBuffer"));

		const uint32 MaxStreamingPages = Nanite::GStreamingManager.GetMaxStreamingPages();

		for (const FPageInfo& PageInfo : PagesPendingAdd)
		{
			check(!PageDataMap.Contains(PageInfo.GPUPageIndex));

			FPageData& PageData = PageDataMap.FindOrAdd(PageInfo.GPUPageIndex, {});
			PageData.BaseCLASDataIndex = CLASDataAllocator.Allocate(PageInfo.NumClusters);
			PageData.NumClusters = PageInfo.NumClusters;
			PageData.RuntimeResourceID = PageInfo.RuntimeResourceID;
			PageData.bIsRootPage = PageInfo.GPUPageIndex >= MaxStreamingPages;

			CLASNumRootClusters += PageData.bIsRootPage ? PageData.NumClusters : 0;

			// Bump the slot generation so any in-flight CLAS readback from a prior install of this slot is rejected.
			{
				uint32& SlotVersion = GPUPageIndexToVersion.FindOrAdd(PageInfo.GPUPageIndex, 0u);
				++SlotVersion;
			}

			FNaniteRayTracingPageData GPUPageData;
			GPUPageData.BaseCLASDataIndex = PageData.BaseCLASDataIndex;
			GPUPageData.NumClusters = PageData.NumClusters;
			GPUPageData.NumAllocatedBlocks = 0;

			PageDataUploadBuffer.Add(PageInfo.GPUPageIndex, &GPUPageData);

			MaxGPUPageIndex = FMath::Max(MaxGPUPageIndex, PageInfo.GPUPageIndex);

			PagesPendingCLASBuild.Add(PageInfo);

			for (uint32 Index = 0; Index < PageInfo.NumClusters; ++Index)
			{
				CLASDataUploadBuffer.Add(PageData.BaseCLASDataIndex + Index, &NullCLASData);
			}
		}

		// TODO: Replace RoundUpToPowerOfTwo
		FRDGBufferRef PageDataBufferRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, PageDataBuffer, sizeof(FNaniteRayTracingPageData) * FMath::RoundUpToPowerOfTwo(MaxGPUPageIndex + 1), TEXT("NaniteRayTracing.PageDataBuffer"), /*bCopy*/ true, EAllowShrinking::No);
		
		PageDataUploadBuffer.ResourceUploadTo(GraphBuilder, PageDataBufferRDG);

		// Ensure CLASDataBuffer is large enough for all new allocations
		FRDGBufferRef CLASDataBufferRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, CLASDataBuffer, sizeof(FNaniteRayTracingASData) * CLASDataAllocator.GetMaxSize(), TEXT("NaniteRayTracing.CLASDataBuffer"), /*bCopy*/ true, EAllowShrinking::No);

		CLASDataUploadBuffer.ResourceUploadTo(GraphBuilder, CLASDataBufferRDG);

		PagesPendingAdd.Empty();
	}

	void FRayTracingManager::ProcessPagesPendingRemove(FRDGBuilder& GraphBuilder)
	{
		if (PagesPendingRemove.IsEmpty())
		{
			return;
		}

		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		FRDGBufferRef PageDataBufferRDG = GraphBuilder.RegisterExternalBuffer(PageDataBuffer);
		FRDGBufferRef CLASDataBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASDataBuffer);
		FRDGBufferRef CLASBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASBuffer);

		FRDGBufferRef CLASAllocatorBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASAllocatorBuffer);
		FRDGBufferUAVRef CLASAllocatorBufferUAV = GraphBuilder.CreateUAV(CLASAllocatorBufferRDG);

		// Upload page uninstall request buffer

		FRDGBufferRef RequestBuffer = nullptr;
		uint32 NumUninstalledClusters = 0;

		{
			FRDGUploadData<FFreeClustersRequest> UploadData(GraphBuilder, PagesPendingRemove.Num());

			uint32 Index = 0;

			for (const FPageInfo& PageInfo : PagesPendingRemove)
			{
				const FPageData& PageData = PageDataMap.FindChecked(PageInfo.GPUPageIndex);
				check(PageData.NumClusters == PageInfo.NumClusters);

				FFreeClustersRequest& Request = UploadData[Index];
				Request.GPUPageIndex = PageInfo.GPUPageIndex;

				NumUninstalledClusters += PageData.NumClusters;

				++Index;
			}

			RequestBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.UninstallRequestBuffer"), UploadData);
		}

		{
			FNaniteRayTracingFreeClusterCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingFreeClusterCS::FParameters>();
			PassParameters->FreeClustersRequests = GraphBuilder.CreateSRV(RequestBuffer);
			PassParameters->NumFreeClustersRequests = PagesPendingRemove.Num();
			PassParameters->NumCLAS = NumUninstalledClusters;
			PassParameters->RWAllocator = CLASAllocatorBufferUAV;
			PassParameters->BlockSize = CLASPoolBlockSize;
			PassParameters->PoolNumBlocks = CLASPoolNumBlocks;
			PassParameters->CLASBufferSize = CLASBufferRDG->GetSize();
			PassParameters->CLASAlignment = GRHIGlobals.RayTracing.ClusterAccelerationStructureAlignment;
			PassParameters->RWPageDataBuffer = GraphBuilder.CreateUAV(PageDataBufferRDG);
			PassParameters->RWCLASData = GraphBuilder.CreateUAV(CLASDataBufferRDG);

			FNaniteRayTracingFreeClusterCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingFreeClusterCS>(PermutationVector);
			FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(PassParameters->NumFreeClustersRequests, FNaniteRayTracingFreeClusterCS::ThreadGroupSize);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::FreeClusters"), ComputeShader, PassParameters, GroupCount);
		}

		PageDataUploadBuffer.Init(GraphBuilder, PagesPendingRemove.Num(), sizeof(FNaniteRayTracingPageData), false, TEXT("NaniteRayTracing.PageDataUploadBuffer"));

		for (FPageInfo& PageInfo : PagesPendingRemove)
		{
			FPageData& PageData = PageDataMap.FindChecked(PageInfo.GPUPageIndex);

			CLASNumClustersInRequiredBlocks -= (PageData.NumRequiredBlocks > 0) ? PageData.NumClusters : 0;
			CLASNumRequiredBlocks -= PageData.NumRequiredBlocks;
			CLASNumRootClusters -= PageData.bIsRootPage ? PageData.NumClusters : 0;
			CLASNumBlocksAllocated -= PageData.NumAllocatedBlocks;
			if (PageData.NumAllocatedBlocks > 0)
			{
				--CLASNumPagesAllocated;
			}
			CLASNumReservedBlocksInFlight -= PageData.NumReservedBlocks;

			CLASDataAllocator.Free(PageData.BaseCLASDataIndex, PageData.NumClusters);

			PageData.BaseCLASDataIndex = MAX_uint32;
			PageData.NumClusters = 0;

			FNaniteRayTracingPageData GPUPageData;
			GPUPageData.BaseCLASDataIndex = PageData.BaseCLASDataIndex;
			GPUPageData.NumClusters = PageData.NumClusters;
			GPUPageData.NumAllocatedBlocks = 0;

			PageDataUploadBuffer.Add(PageInfo.GPUPageIndex, &GPUPageData);

			// Bump the slot generation so any in-flight CLAS readback from a prior install of this slot is rejected
			++GPUPageIndexToVersion.FindChecked(PageInfo.GPUPageIndex);

			PageDataMap.Remove(PageInfo.GPUPageIndex);
			PagesFailedAllocation.Remove(PageInfo.GPUPageIndex);
		}

		PageDataUploadBuffer.ResourceUploadTo(GraphBuilder, PageDataBufferRDG);

		PagesPendingRemove.Reset();

		bPendingCLASAllocatorReadback = true;
	}

	void FRayTracingManager::ProcessPagesPendingCLASBuild(FRDGBuilder& GraphBuilder)
	{
		NumPagesDeferredForCLASBudget = 0;
		MaxDeferredPageBlocks = 0;
		CLASNumDeferredClusters = 0;

		if (PagesPendingCLASBuild.IsEmpty())
		{
			return;
		}

		// We must be able to enqueue a page allocation result readback to confirm every page we dispatch this frame.
		// If the readback ring is saturated, skip building this frame; pages stay pending.
		if (PageAllocationReadbackBuffersNumPending >= MaxReadbackBuffers)
		{
			ensureMsgf(false, TEXT("Skipping ProcessPagesPendingCLASBuild(...) due to readback ring buffer being saturated."));
			return;
		}

		FRDGBufferRef CLASBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASBuffer);
		FRDGBufferRef CLASAllocatorBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASAllocatorBuffer);

		const uint32 MaxPageAllocationResults = PagesPendingCLASBuild.Num();
		FRDGBufferDesc PageAllocationResultsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FNaniteRayTracingPageAllocationResult), MaxPageAllocationResults);
		PageAllocationResultsDesc.Usage = EBufferUsageFlags(PageAllocationResultsDesc.Usage | BUF_SourceCopy);
		FRDGBufferRef PageAllocationResultsBuffer = GraphBuilder.CreateBuffer(PageAllocationResultsDesc, TEXT("NaniteRayTracing.PageAllocationResults"));

		// Update our addresses buffer
		// NOTE: This is only allowed to happen one time per frame/GraphBuilder due to constraints on
		// how RDG and the RHI handle the WriteResourceGPUAddresses pass below!
		FRDGBufferRef CLASResourceAddressesBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASResourceAddressesBuffer);
		{
			FNaniteRayTracingResourceAddressesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingResourceAddressesParams>();
			PassParams->ResourceAddressesBuffer = CLASResourceAddressesBufferRDG;
			PassParams->VertexBuffer = StreamOutBuffers->ClusterVertexBuffer;
			PassParams->IndexBuffer = StreamOutBuffers->ClusterIndexBuffer;
			PassParams->GeometryIndexAndFlagsBuffer = StreamOutBuffers->ClusterGeometryIndexAndFlagsBuffer;
			PassParams->CLASBuffer = CLASBufferRDG;

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("NaniteRayTracing::WriteCLASResourceGPUAddresses"),
				PassParams,
				ERDGPassFlags::Compute,
				[PassParams](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
				{
					FRHIResource* Tmp[4] =
					{
						PassParams->VertexBuffer->GetRHI(),
						PassParams->IndexBuffer->GetRHI(),
						PassParams->GeometryIndexAndFlagsBuffer->GetRHI(),
						PassParams->CLASBuffer->GetRHI()
					};
					TConstArrayView<FRHIResource*> ReferencedResources = MakeConstArrayView(Tmp, sizeof(Tmp) / sizeof(FRHIResource*));
					RHICmdList.WriteResourceGPUAddresses(ReferencedResources, PassParams->ResourceAddressesBuffer->GetRHI());
				});
		}

		uint32 NumDispatchedPages = 0;

		{
			const uint32 BatchSize = GetMaxPageInstallBatchSize();

			TArray<FPageInfo> PagesToBuild;
			PagesToBuild.Reserve(BatchSize);

			const uint32 NumFreeBlocks = CLASPoolNumBlocks - CLASNumBlocksAllocated;

			for (auto It = PagesPendingCLASBuild.CreateIterator(); It; ++It)
			{
				if (!ResourceToRayTracingIdMap.Contains(It->RuntimeResourceID))
				{
					continue;
				}

				const FPageInfo PageInfo = *It;

				FPageData& PageData = PageDataMap.FindChecked(PageInfo.GPUPageIndex);
				check(PageData.NumClusters == PageInfo.NumClusters);

				// CLAS builds are only dispatched when we are able to reserve enough blocks in the CLAS pool to reduce the likelihood of building CLAS and then failing to allocate space for them.
				// Pages whose block count doesn't fit are deferred for retry next frame when space frees up.
				// We reserve enough space for the estimated number of blocks based on the results of previous CLAS builds.

				const uint32 EstimatedNumBlocks = PageData.NumRequiredBlocks > 0 ? PageData.NumRequiredBlocks : GetEstimatedNumBlocksForClusters(PageData.NumClusters);

				if (EstimatedNumBlocks > CLASPoolNumBlocks)
				{
					// The estimate can never fit the pool, so no amount of waiting admits this page.
					// Dispatch it and let the GPU allocator pack it for real rather than deferring it forever.
					if (EstimatedNumBlocks > EstimatedPageBlocksHighWaterMark)
					{
						UE_LOGF(LogRenderer, Warning,
							"Nanite Ray Tracing page %u requires up to %u CLAS blocks but the pool only holds %u. Increase r.RayTracing.Nanite.CLASBufferSize.",
							PageInfo.GPUPageIndex, EstimatedNumBlocks, CLASPoolNumBlocks);

						EstimatedPageBlocksHighWaterMark = EstimatedNumBlocks;
					}
				}
				else if (CLASNumReservedBlocksInFlight + EstimatedNumBlocks > NumFreeBlocks)
				{
					// Not enough estimated room this update. The page stays in PagesPendingCLASBuild.
					++NumPagesDeferredForCLASBudget;
					MaxDeferredPageBlocks = FMath::Max(MaxDeferredPageBlocks, EstimatedNumBlocks);

					if (PageData.NumRequiredBlocks == 0)
					{
						// only add to CLASNumDeferredClusters if not already included in CLASNumRequiredBlocks
						CLASNumDeferredClusters += PageData.NumClusters;
					}
					continue;
				}

				check(PageData.NumReservedBlocks == 0);
				PageData.NumReservedBlocks = EstimatedNumBlocks;
				CLASNumReservedBlocksInFlight += EstimatedNumBlocks;

				PagesToBuild.Add(PageInfo);
				It.RemoveCurrent();

				if ((uint32)PagesToBuild.Num() >= BatchSize)
				{
					BuildCLASForPages(GraphBuilder, PagesToBuild, CLASResourceAddressesBufferRDG, PageAllocationResultsBuffer, MaxPageAllocationResults, NumDispatchedPages);
					NumDispatchedPages += (uint32)PagesToBuild.Num();
					PagesToBuild.Reset();
				}
			}

			if (!PagesToBuild.IsEmpty())
			{
				BuildCLASForPages(GraphBuilder, PagesToBuild, CLASResourceAddressesBufferRDG, PageAllocationResultsBuffer, MaxPageAllocationResults, NumDispatchedPages);
				NumDispatchedPages += (uint32)PagesToBuild.Num();
				PagesToBuild.Reset();
			}
		}

		check(NumDispatchedPages <= MaxPageAllocationResults);

		check(PageAllocationReadbackBuffersNumPending < MaxReadbackBuffers);

		{
			FPageAllocationReadbackData& ReadbackData = PageAllocationReadbackDatas[PageAllocationReadbackBuffersWriteIndex];

			check(!ReadbackData.ReadbackBuffer->IsReady());

			ReadbackData.NumDispatchedPages = NumDispatchedPages;

			AddReadbackBufferPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::PageAllocationReadback"), PageAllocationResultsBuffer,
				[ReadbackBuffer = ReadbackData.ReadbackBuffer, PageAllocationResultsBuffer](FRDGAsyncTask, FRHICommandList& RHICmdList)
				{
					ReadbackBuffer->EnqueueCopy(RHICmdList, PageAllocationResultsBuffer->GetRHI(), 0u);
				});

			PageAllocationReadbackBuffersWriteIndex = (PageAllocationReadbackBuffersWriteIndex + 1u) % MaxReadbackBuffers;
			PageAllocationReadbackBuffersNumPending = FMath::Min(PageAllocationReadbackBuffersNumPending + 1u, MaxReadbackBuffers);
		}

		bPendingCLASAllocatorReadback = true;

		SET_DWORD_STAT(STAT_NaniteRayTracingCLASBudgetDeferrals, NumPagesDeferredForCLASBudget);
	}

	void FRayTracingManager::ProcessReadbackResults(FRDGBuilder& GraphBuilder)
	{
		while (CLASReadbackBuffersNumPending > 0)
		{
			uint32 Index = (CLASReadbackBuffersWriteIndex + MaxReadbackBuffers - CLASReadbackBuffersNumPending) % MaxReadbackBuffers;
			FCLASReadbackData& CLASReadbackData = CLASReadbackDatas[Index];
			if (CLASReadbackData.ReadbackBuffer->IsReady())
			{
				CLASReadbackBuffersNumPending--;

				auto ReadbackBufferPtr = (const uint32*)CLASReadbackData.ReadbackBuffer->Lock(1 * sizeof(uint32));

				const uint32 NumFreeBlocks = ReadbackBufferPtr[0];
				const uint32 GPUBlocksAllocated = CLASReadbackData.PoolNumBlocks - NumFreeBlocks;

				// The mirror is allowed to lag behind the GPU, since an allocation is only booked once its result lands, but it must never exceed it.
				ensureMsgf(CLASReadbackData.NumBlocksAllocated <= GPUBlocksAllocated,
					TEXT("Nanite Ray Tracing CLAS occupancy mirror exceeds the GPU allocator: CPU %u blocks, GPU %u blocks"),
					CLASReadbackData.NumBlocksAllocated, GPUBlocksAllocated);

				CLASReadbackData.ReadbackBuffer->Unlock();

				CLASReadbackData.ReadbackBuffer->ResetReady();
			}
			else
			{
				break;
			}
		}

		TArray<uint32> GPUPagesWithClasResident;
		uint32 NumClasBuildFailuresThisUpdate = 0;
		bool bAnyPageAllocationReadbackConsumed = false;

		while (PageAllocationReadbackBuffersNumPending > 0)
		{
			uint32 Index = (PageAllocationReadbackBuffersWriteIndex + MaxReadbackBuffers - PageAllocationReadbackBuffersNumPending) % MaxReadbackBuffers;
			FPageAllocationReadbackData& ReadbackData = PageAllocationReadbackDatas[Index];
			if (ReadbackData.ReadbackBuffer->IsReady())
			{
				PageAllocationReadbackBuffersNumPending--;
				bAnyPageAllocationReadbackConsumed = true;

				const uint32 NumResults = ReadbackData.NumDispatchedPages;

				// Nothing was dispatched into this slot, so there is no result buffer range to map.
				if (NumResults > 0)
				{
					auto ReadbackBufferPtr = (const FNaniteRayTracingPageAllocationResult*)ReadbackData.ReadbackBuffer->Lock(NumResults * sizeof(FNaniteRayTracingPageAllocationResult));

					for (uint32 ResultIndex = 0; ResultIndex < NumResults; ++ResultIndex)
					{
						const FNaniteRayTracingPageAllocationResult& Result = ReadbackBufferPtr[ResultIndex];
						const uint32 GPUPageIndex = Result.GPUPageIndex;

						// Ignore results for slots that have been reused
						check(GPUPageIndexToVersion.Contains(GPUPageIndex));
						if (GPUPageIndexToVersion.FindRef(GPUPageIndex) != Result.Version)
						{
							continue;
						}

						// A matching version implies the slot is still installed in the same generation.
						FPageData* PageData = PageDataMap.Find(GPUPageIndex);
						if (!ensure(PageData != nullptr))
						{
							continue;
						}

						checkf(PageData->NumAllocatedBlocks == 0,
							TEXT("NumAllocatedBlocks for page (%u) was expected to be zero but is currently (%u). Was the page not properly freed before or allocated twice?"),
							GPUPageIndex, PageData->NumAllocatedBlocks);

						CLASNumRequiredBlocks -= PageData->NumRequiredBlocks;
						CLASNumClustersInRequiredBlocks -= (PageData->NumRequiredBlocks > 0) ? PageData->NumClusters : 0;

						PageData->NumRequiredBlocks = Result.NumRequiredBlocks;

						CLASNumRequiredBlocks += PageData->NumRequiredBlocks;
						CLASNumClustersInRequiredBlocks += (PageData->NumRequiredBlocks > 0) ? PageData->NumClusters : 0;

						const bool bAllocated = (Result.Flags & NANITE_RAYTRACING_PAGE_ALLOC_FLAG_ALLOCATED) != 0;

						// The real allocation is booked now, so the estimated reservation taken at dispatch can go.
						CLASNumReservedBlocksInFlight -= PageData->NumReservedBlocks;
						PageData->NumReservedBlocks = 0;

						if (bAllocated)
						{
							GPUPagesWithClasResident.Add(GPUPageIndex);
							PagesFailedAllocation.Remove(GPUPageIndex);

							PageData->NumAllocatedBlocks = PageData->NumRequiredBlocks;

							CLASNumBlocksAllocated += PageData->NumAllocatedBlocks;
							if (PageData->NumAllocatedBlocks > 0)
							{
								++CLASNumPagesAllocated;
							}
						}
						else
						{
							++NumClasBuildFailuresThisUpdate;
							PagesFailedAllocation.Add(GPUPageIndex);

							PagesPendingCLASBuild.Add(FPageInfo{ .GPUPageIndex = GPUPageIndex, .NumClusters = PageData->NumClusters, .RuntimeResourceID = PageData->RuntimeResourceID });
						}
					}

					ReadbackData.ReadbackBuffer->Unlock();
				}

				ReadbackData.ReadbackBuffer->ResetReady();
				ReadbackData.NumDispatchedPages = 0;
			}
			else
			{
				break;
			}
		}

		if (!GPUPagesWithClasResident.IsEmpty() || Nanite::GStreamingManager.HasDelayedRayTracingPageInstalls())
		{
			Nanite::GStreamingManager.ProcessModifiedClasStatus(GraphBuilder, GPUPagesWithClasResident);
		}

		if (bAnyPageAllocationReadbackConsumed)
		{
			SET_DWORD_STAT(STAT_NaniteRayTracingCLASAllocationFailures, NumClasBuildFailuresThisUpdate);
		}
	}

	void FRayTracingManager::EnqueueCLASAllocatorReadback(FRDGBuilder& GraphBuilder)
	{
		if (!bPendingCLASAllocatorReadback)
		{
			return;
		}

		if (CLASReadbackBuffersNumPending >= MaxReadbackBuffers)
		{
			ensureMsgf(false, TEXT("Skipping readback for CLAS Allocator."));
			return;
		}

		FRDGBufferRef CLASAllocatorBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASAllocatorBuffer);

		FCLASReadbackData& CLASReadbackData = CLASReadbackDatas[CLASReadbackBuffersWriteIndex];

		check(!CLASReadbackData.ReadbackBuffer->IsReady());

		AddReadbackBufferPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::CLASAllocatorReadback"), CLASAllocatorBufferRDG,
			[ReadbackBuffer = CLASReadbackData.ReadbackBuffer, CLASAllocatorBufferRDG](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				ReadbackBuffer->EnqueueCopy(RHICmdList, CLASAllocatorBufferRDG->GetRHI(), 0u);
			});

		CLASReadbackData.PoolNumBlocks = CLASPoolNumBlocks;
		CLASReadbackData.BlockSize = CLASPoolBlockSize;
		CLASReadbackData.NumBlocksAllocated = CLASNumBlocksAllocated;

		CLASReadbackBuffersWriteIndex = (CLASReadbackBuffersWriteIndex + 1u) % MaxReadbackBuffers;
		CLASReadbackBuffersNumPending = FMath::Min(CLASReadbackBuffersNumPending + 1u, MaxReadbackBuffers);

		bPendingCLASAllocatorReadback = false;
	}

	void FRayTracingManager::ReclaimCLASIfNeeded(FRDGBuilder& GraphBuilder)
	{
		// Calculate blocks balance based on PagesPendingAdd, PagesPendingCLASBuild, PagesPendingRemove
		int32 PendingBlocksBalance = (int32)CLASPoolNumBlocks - (int32)CLASNumBlocksAllocated - (int32)CLASNumReservedBlocksInFlight;

		for (const FPageInfo& PageInfo : PagesPendingAdd)
		{
			const uint32 EstimatedNumBlocks = GetEstimatedNumBlocksForClusters(PageInfo.NumClusters);
			PendingBlocksBalance -= (int32)EstimatedNumBlocks;
		}

		for (const FPageInfo& PageInfo : PagesPendingCLASBuild)
		{
			const FPageData& PageData = PageDataMap.FindChecked(PageInfo.GPUPageIndex);
			const uint32 EstimatedNumBlocks = PageData.NumRequiredBlocks > 0 ? PageData.NumRequiredBlocks : GetEstimatedNumBlocksForClusters(PageData.NumClusters);
			PendingBlocksBalance -= (int32)EstimatedNumBlocks;
		}

		for (const FPageInfo& PageInfo : PagesPendingRemove)
		{
			const FPageData& PageData = PageDataMap.FindChecked(PageInfo.GPUPageIndex);
			PendingBlocksBalance += (int32)PageData.NumAllocatedBlocks;
		}

		// Estimate how many pages to reclaim to free the number of blocks we need for pages pending add/build.
		// TODO: Better integrate with GStreamingManager so we don't need to do this estimate.
		const uint32 NumBlocksToReclaim = FMath::Max(0, -PendingBlocksBalance);
		const uint32 NumPagesToReclaim = FMath::DivideAndRoundUp(NumBlocksToReclaim, GetAverageBlocksPerPage());

		// Reclaim stale CLAS (resident pages no longer referenced by ray tracing) to make room for new CLAS.
		const uint32 NumReclaimed = Nanite::GStreamingManager.ReclaimRayTracingClas(GraphBuilder, NumPagesToReclaim);
		SET_DWORD_STAT(STAT_NaniteRayTracingCLASReclaimed, NumReclaimed);

		if (NumReclaimed > 0)
		{
			// Get resources/pages modified by the reclaim step so they're processed this frame
			const TMap<uint32, uint32> NewModifiedResources = Nanite::GStreamingManager.GetAndClearModifiedResources();

			TSet<Nanite::FPageInfo> NewInstalledPages;
			TSet<Nanite::FPageInfo> NewUninstalledPages;
			Nanite::GStreamingManager.GetAndClearModifiedPages(NewInstalledPages, NewUninstalledPages);

			RequestUpdates(NewModifiedResources, NewInstalledPages, NewUninstalledPages);
		}
	}

	uint32 FRayTracingManager::GetAverageBlocksPerPage() const
	{
		// Derived from actual allocations, so it converges on the true average as builds land.
		return CLASNumPagesAllocated > 0 ? FMath::Max(1u, CLASNumBlocksAllocated / CLASNumPagesAllocated) : 1u;
	}

	void FRayTracingManager::UpdateRayTracingQualityScale()
	{
		const bool bQualityScaling = CVarNaniteRayTracingCLASQualityScaling.GetValueOnRenderThread() && Nanite::GStreamingManager.IsRayTracingClasDemandDriven();

		if (!bQualityScaling)
		{
			// Reset the manager while it's disabled so enabling it mid-session starts from full detail.
			QualityScalingManager.Reset();
			QualityScaleFactor = 1.0f;
			SET_FLOAT_STAT(STAT_NaniteRayTracingCLASQualityScale, QualityScaleFactor);
			return;
		}

		// Until at least one CLAS build has reported back we can't get a good estimate for converting number of clusters to number of blocks.
		// Hold the current scale until real build results exist.
		if (CLASNumClustersInRequiredBlocks == 0)
		{
			SET_FLOAT_STAT(STAT_NaniteRayTracingCLASQualityScale, QualityScaleFactor);
			return;
		}

		const uint32 DesiredClusters = CLASNumRootClusters + Nanite::GStreamingManager.GetNumRequestedClustersRayTracing();
		const uint32 DesiredBlocks = GetEstimatedNumBlocksForClusters(DesiredClusters);
		const float DemandPercentage = CLASPoolNumBlocks > 0u ? (DesiredBlocks / float(CLASPoolNumBlocks)) * 100.0f : 0.0f;

		SET_MEMORY_STAT(STAT_NaniteRayTracingCLASRequestedSize, uint64(DesiredBlocks) * CLASPoolBlockSize);

		FQualityScalingSettings Settings;
		Settings.LowThresholdPercentage = CVarNaniteRayTracingCLASQualityScalingLowThresholdPercentage.GetValueOnRenderThread();
		Settings.HighThresholdPercentage = CVarNaniteRayTracingCLASQualityScalingHighThresholdPercentage.GetValueOnRenderThread();
		Settings.MinScale = GetCLASQualityScalingMinScale();

		QualityScaleFactor = QualityScalingManager.Update(DemandPercentage, Settings);

		SET_FLOAT_STAT(STAT_NaniteRayTracingCLASQualityScale, QualityScaleFactor);
	}

	void FRayTracingManager::ProcessPendingPages(FRDGBuilder& GraphBuilder)
	{
		RDG_EVENT_SCOPE(GraphBuilder, "NaniteRayTracing::ProcessPendingPages");

		ReclaimCLASIfNeeded(GraphBuilder);

		ProcessPagesPendingRemove(GraphBuilder);

		ProcessPagesPendingAdd(GraphBuilder);

		ProcessReadbackResults(GraphBuilder);

		ProcessPagesPendingCLASBuild(GraphBuilder);

		EnqueueCLASAllocatorReadback(GraphBuilder);

		// Must run after ProcessPagesPendingAdd/Remove which maintain the root cluster count,
		// and after ProcessReadbackResults which refreshes the cluster to block ratio the demand estimate is built from.
		UpdateRayTracingQualityScale();

		VerifyState();
	}

	void FRayTracingManager::ProcessBLASClusterCountReadbacks()
	{
		while (BLASClusterCountReadbackBuffersNumPending > 0)
		{
			const uint32 Index = (BLASClusterCountReadbackBuffersWriteIndex + MaxReadbackBuffers - BLASClusterCountReadbackBuffersNumPending) % MaxReadbackBuffers;
			FBLASClusterCountReadbackData& ReadbackData = BLASClusterCountReadbackDatas[Index];
			if (!ReadbackData.ReadbackBuffer->IsReady())
			{
				break;
			}

			--BLASClusterCountReadbackBuffersNumPending;

			const uint32 NumRequests = ReadbackData.Requests.Num();
			if (NumRequests > 0)
			{
				const uint32* Counts = static_cast<const uint32*>(ReadbackData.ReadbackBuffer->Lock(NumRequests * sizeof(uint32)));

				for (uint32 RequestIndex = 0; RequestIndex < NumRequests; ++RequestIndex)
				{
					const FBLASClusterCountRequestSnapshot& Request = ReadbackData.Requests[RequestIndex];
					const uint32* GeometryId = ResourceToRayTracingIdMap.Find(Request.RuntimeResourceID);
					if (GeometryId == nullptr || !Geometries.IsValidIndex(*GeometryId))
					{
						continue;
					}

					FInternalData* Data = Geometries[*GeometryId];
					if (Data == nullptr || Data->GeometryGeneration != Request.GeometryGeneration)
					{
						continue;
					}

					const uint32 BLASIndex = Request.BLASIndex;
					if (!ensure(BLASIndex < uint32(Data->BLASClusterCapacities.Num())))
					{
						continue;
					}

					const uint32 ObservedClusters = Counts[RequestIndex];

					if (ObservedClusters == NANITE_RAYTRACING_CLUSTER_COUNT_NOT_EMITTED)
					{
						// The request was not seeded into the traversal (cache hit), so this is not a measurement.
						continue;
					}

					Data->BLASClusterCapacities[BLASIndex] = ObservedClusters;
				}

				ReadbackData.ReadbackBuffer->Unlock();
			}

			ReadbackData.ReadbackBuffer->ResetReady();
			ReadbackData.Requests.Reset();
		}
	}

	void FRayTracingManager::EnqueueBLASClusterCountReadback(FRDGBuilder& GraphBuilder, FRDGBufferRef BLASClusterCountBuffer, TArray<FBLASClusterCountRequestSnapshot> Requests)
	{
		checkf(Requests.Num() > 0, TEXT("Readback should be skipped if there were no requests."));

		if (BLASClusterCountReadbackBuffersNumPending >= MaxReadbackBuffers)
		{
			return;
		}

		FBLASClusterCountReadbackData& ReadbackData = BLASClusterCountReadbackDatas[BLASClusterCountReadbackBuffersWriteIndex];
		check(!ReadbackData.ReadbackBuffer->IsReady());

		AddReadbackBufferPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::BLASClusterCountReadback"), BLASClusterCountBuffer,
			[ReadbackBuffer = ReadbackData.ReadbackBuffer, BLASClusterCountBuffer](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				ReadbackBuffer->EnqueueCopy(RHICmdList, BLASClusterCountBuffer->GetRHI(), 0u);
			});

		ReadbackData.Requests = MoveTemp(Requests);

		BLASClusterCountReadbackBuffersWriteIndex = (BLASClusterCountReadbackBuffersWriteIndex + 1u) % MaxReadbackBuffers;
		++BLASClusterCountReadbackBuffersNumPending;
	}

	void FRayTracingManager::UpdateBLAS(FRDGBuilder& GraphBuilder)
	{
		ProcessBLASClusterCountReadbacks();

		bHasAssemblyGeometries = false;

		if (Geometries.IsEmpty())
		{
			return;
		}

		RDG_EVENT_SCOPE(GraphBuilder, "NaniteRayTracing::UpdateBLAS");

		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		auto GetMaxEmittedClusters = [](const FInternalData& Data, uint32 BLASIndex) -> uint32
			{
				// Clamped to 1 as requests must reserve at least one address (the cut emits nothing until the root page is installed).
				const uint32 CutClusterBound = FMath::Max(Data.MaxCutClusters, 1u);

				if (BLASIndex == 0)
				{
					// MaxCutClusters doesn't bound the base mesh cut of an assembly: base groups can contain instanced assembly part root clusters,
					// so refining one can replace its base parent clusters with fewer base clusters. The base mesh emits each resident cluster at most once.
					if (Data.NumAssemblyTransforms > 0)
					{
						return FMath::Max(Data.NumResidentClustersUpdate, 1u);
					}

					return CutClusterBound;
				}
				else
				{
					const uint32 ExpectedNumberOfClusters = Data.BLASClusterCapacities[BLASIndex];
					const uint32 Headroom = FMath::Max(8u, ExpectedNumberOfClusters / 4u);
					return FMath::Min(ExpectedNumberOfClusters + Headroom, CutClusterBound);
				}
			};

		uint32 MaxCLASPerBLASCount = 0;
		uint32 MaxTotalCLASCount = 0;
		uint32 TotalBLAS = 0;
		uint32 TotalResidentClusters = 0;
		uint32 TotalMaxCutClusters = 0;

		// TODO: Only process VisibleGeometries?
		// However BLASDataBuffer and ResourceDataBuffer are currently cleared every frame and rely on all geometries being processed.
		for (FInternalData* Data : Geometries)
		{
			check(Data->NumResidentClustersUpdate > 0);

			uint32 MaxEmittedClusters = 0;
			for (uint32 BLASIndex = 0; BLASIndex < Data->GetNumBLAS(); ++BLASIndex)
			{
				const uint32 MaxClusters = GetMaxEmittedClusters(*Data, BLASIndex);

				MaxEmittedClusters += MaxClusters;
				MaxCLASPerBLASCount = FMath::Max(MaxCLASPerBLASCount, MaxClusters);
			}
			MaxTotalCLASCount += MaxEmittedClusters;

			// One BLAS build slot (and one cut request) per assembly part.
			TotalBLAS += Data->GetNumBLAS();

			TotalResidentClusters += Data->NumResidentClustersUpdate;
			TotalMaxCutClusters += Data->MaxCutClusters;
		}

		SET_DWORD_STAT(STAT_NaniteRayTracingBLASResidentClusters, TotalResidentClusters);
		SET_DWORD_STAT(STAT_NaniteRayTracingBLASMaxCutClusters, TotalMaxCutClusters);
		SET_DWORD_STAT(STAT_NaniteRayTracingBLASMaxTotalCLASCount, MaxTotalCLASCount);
		SET_DWORD_STAT(STAT_NaniteRayTracingBLASMaxCLASPerBLASCount, MaxCLASPerBLASCount);

		// Every geometry contributes at least its base part, so any excess means at least one geometry is an assembly.
		bHasAssemblyGeometries = TotalBLAS > uint32(Geometries.Num());

		FRDGBufferDesc CLASAddressesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(GPU_VIRTUAL_ADDRESS), MaxTotalCLASCount);
		FRDGBufferRef CLASAddressesBuffer = GraphBuilder.CreateBuffer(CLASAddressesBufferDesc, TEXT("NaniteRayTracing.CLASAddressesBuffer"));

		FRDGBufferDesc BLASBuildBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(RAYTRACING_CLUSTER_OPS_BUILD_BLAS_DESC), TotalBLAS);
		FRDGBufferRef BLASBuildBuffer = GraphBuilder.CreateBuffer(BLASBuildBufferDesc, TEXT("NaniteRayTracing.BLASBuildBuffer"));

		FRDGBufferDesc BLASCountBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1);
		FRDGBufferRef BLASCountBuffer = GraphBuilder.CreateBuffer(BLASCountBufferDesc, TEXT("NaniteRayTracing.BLASCountBuffer"));

		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BLASCountBuffer), 0u);

		// One cluster counter per cut request.
		// ProcessCluster accumulates into it during the cut and CompactBLASBuildsCS turns the non-zero counts into compacted BLAS build descriptors afterwards.
		FRDGBufferDesc BLASClusterCountBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), TotalBLAS);
		BLASClusterCountBufferDesc.Usage |= EBufferUsageFlags::SourceCopy; // required for readback in EnqueueBLASClusterCountReadback.
		FRDGBufferRef BLASClusterCountBuffer = GraphBuilder.CreateBuffer(BLASClusterCountBufferDesc, TEXT("NaniteRayTracing.BLASClusterCountBuffer"));

		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BLASClusterCountBuffer), 0u);

		FRDGBufferRef ReferenceErrorsBufferRDG = ReferenceErrorsBuffer ? GraphBuilder.RegisterExternalBuffer(ReferenceErrorsBuffer) : GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32));

		FRDGBufferRef CLASBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASBuffer);

		FRDGBufferRef PageDataBufferRDG = GraphBuilder.RegisterExternalBuffer(PageDataBuffer);
		FRDGBufferRef CLASDataBufferRDG = GraphBuilder.RegisterExternalBuffer(CLASDataBuffer);
				
		FRDGBufferRef RequestBuffer = nullptr;
		uint32 NumRequests = 0;
		TArray<FBLASClusterCountRequestSnapshot> ReadbackRequests;

		{
			// One cut request per assembly part.
			// Each request records its geometry's base (part 0) BLAS data index so InitQueueCS can look up the base part's cache state from any part.
			FRDGUploadData<FGeometryClusterCutRequest> UploadData(GraphBuilder, TotalBLAS);

			uint32 BaseAddressIndex = 0;
			ReadbackRequests.Reserve(TotalBLAS);

			for (FInternalData* Data : Geometries)
			{
				const uint32 NumBLAS = Data->GetNumBLAS();

				for (uint32 BLASIndex = 0; BLASIndex < NumBLAS; ++BLASIndex)
				{
					const uint32 MaxClusters = GetMaxEmittedClusters(*Data, BLASIndex);

					// Each part reserves its measured capacity. The summed capacities match CLASAddressesBuffer,
					// so a part's clusters never overrun another part's or geometry's address slice.
					FGeometryClusterCutRequest& Request = UploadData[NumRequests];
					Request.HierarchyOffset = Data->HierarchyOffset;
					Request.BaseAddressIndex = BaseAddressIndex;
					Request.BLASDataIndex = Data->BLASDataOffset + BLASIndex;
					Request.BaseBLASDataIndex = Data->BLASDataOffset;
					Request.RuntimeResourceID = Data->RuntimeResourceID;
					Request.MaxClusters = MaxClusters;
					check(MaxClusters > 0);
					Request.NumBLAS = NumBLAS;
					Request.AssemblyTransformOffset = Data->AssemblyTransformOffset;

					ReadbackRequests.Add(FBLASClusterCountRequestSnapshot{
						Data->RuntimeResourceID,
						Data->GeometryGeneration,
						BLASIndex,
						MaxClusters});

					BaseAddressIndex += MaxClusters;
					++NumRequests;
				}
			}

			check(NumRequests == TotalBLAS);
			check(NumRequests < (1ull << NANITE_RAYTRACING_CUT_REQUEST_INDEX_BITS) - 1);

			RequestBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.GeometryClusterCutRequestBuffer"), UploadData);
		}

		FRDGBufferRef BLASDataBufferRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, BLASDataBuffer, sizeof(FNaniteRayTracingASData) * BLASDataAllocator.GetMaxSize(), TEXT("NaniteRayTracing.BLASDataBuffer"), /*bCopy*/ false, EAllowShrinking::No);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BLASDataBufferRDG), 0);

		FRDGBufferRef ResourceDataRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, ResourceDataBuffer, sizeof(FNaniteRayTracingResourceData) * (MaxRootPageIndex + 1), TEXT("NaniteRayTracing.ResourceDataBuffer"), /*bCopy*/ false, EAllowShrinking::No);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ResourceDataRDG), 0);

		const uint32 NumBLASRebuildFlags = FMath::Max((uint32)BLASDataAllocator.GetMaxSize(), 1u);
		FRDGBufferRef BLASRebuildFlagsRDG = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateByteAddressDesc(sizeof(uint32) * NumBLASRebuildFlags), TEXT("NaniteRayTracing.BLAS.RebuildFlags"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BLASRebuildFlagsRDG), 0);

		// Cache buffer setup with dummies for when the cache is disabled
		const bool bCacheEnabled = BLASCache != nullptr;
		FRDGBufferRef BLASCacheRequestBuffer;
		FRDGBufferSRV* BLASCacheAllocationTableSRV;
		FRDGBufferRef BLASCacheMetadataBufferRDG;
		FRDGBufferSRV* BLASCacheMetadataSRV;
		FRDGBufferRef BLASCacheBufferRDG;
		if (bCacheEnabled)
		{
			checkf(BLASCache->GetNumSlots() >= (uint32)BLASDataAllocator.GetMaxSize(), TEXT("RequestBuffer must cover the whole allocator."));

			BLASCacheRequestBuffer = BLASCache->CreateRequestBuffer(GraphBuilder);
			BLASCacheAllocationTableSRV = BLASCache->UploadAllocationTable(GraphBuilder);
			BLASCacheMetadataBufferRDG = BLASCache->GetMetadataBuffer(GraphBuilder);
			BLASCacheMetadataSRV = GraphBuilder.CreateSRV(BLASCacheMetadataBufferRDG);
			BLASCacheBufferRDG = GraphBuilder.RegisterExternalBuffer(BLASCache->GetBuffer());
		}
		else
		{
			BLASCacheRequestBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateByteAddressDesc(sizeof(FNaniteRayTracingASCacheRequest)), TEXT("NaniteRayTracing.BLAS.CacheRequest.Dummy"));
			BLASCacheAllocationTableSRV = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(FNaniteRayTracingASCacheEntry)));
			BLASCacheMetadataBufferRDG = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FNaniteRayTracingASCacheMetadata), 1), TEXT("NaniteRayTracing.BLASCache.Metadata.Dummy"));
			// Create SRV from default structured buffer to avoid RDG read-before-write warnings due to the dummy buffer being bound as SRV before any pass binds it as UAV.
			BLASCacheMetadataSRV = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, BLASCacheMetadataBufferRDG->Desc.BytesPerElement));
			// Use CLASBufferRDG as a dummy; it will not be referenced in the cache disabled path
			BLASCacheBufferRDG = CLASBufferRDG;
		}

		FRDGBufferRef ResourceAddressesBufferRDG = GraphBuilder.RegisterExternalBuffer(BLASResourceAddressesBuffer);

		FRayTracingClusterOperationInitializer BLASOpInitializer = {};
		BLASOpInitializer.MaxResultCount = TotalBLAS;
		BLASOpInitializer.Type = ERayTracingClusterOperationType::BLAS_BUILD;
		BLASOpInitializer.Mode = ERayTracingClusterOperationMode::IMPLICIT_DESTINATIONS;
		BLASOpInitializer.Flags = ERayTracingClusterOperationFlags::FAST_TRACE;
		BLASOpInitializer.Operation.BLAS.MaxCLASPerBLASCount = MaxCLASPerBLASCount;
		BLASOpInitializer.Operation.BLAS.MaxTotalCLASCount = MaxTotalCLASCount;

		FRayTracingClusterOperationSize BLASOpSize = RHICalcRayTracingClusterOperationSize(BLASOpInitializer);
		SET_MEMORY_STAT(STAT_NaniteRayTracingBLASBuildResultMaxSize, BLASOpSize.ResultMaxSizeInBytes);
		SET_MEMORY_STAT(STAT_NaniteRayTracingBLASBuildScratchSize, BLASOpSize.ScratchSizeInBytes);
		// TODO: properly handle this
		check(BLASOpSize.ResultMaxSizeInBytes < GResourceLimitSize);
		check(BLASOpSize.ScratchSizeInBytes < GResourceLimitSize);

		check(StreamOutBuffers);
		StreamOutBuffers->RequestScratch(GraphBuilder, BLASOpSize.ScratchSizeInBytes);

		// Grow the persistent BLAS staging buffer to fit the build output (round up to power of two, never shrink)
		{
			const uint32 RequiredSize = BLASOpSize.ResultMaxSizeInBytes;
			if (!BLASStagingBuffer || BLASStagingBuffer->GetSize() < RequiredSize)
			{
				const uint32 NewSize = FMath::RoundUpToPowerOfTwo(RequiredSize);
				FRDGBufferDesc Desc;
				Desc.Usage = EBufferUsageFlags::AccelerationStructure;
				Desc.BytesPerElement = GRHIGlobals.RayTracing.AccelerationStructureAlignment;
				Desc.NumElements = FMath::DivideAndRoundUp<uint32>(NewSize, Desc.BytesPerElement);
				AllocatePooledBuffer(Desc, BLASStagingBuffer, TEXT("NaniteRayTracing.BLASStagingBuffer"));
			}
		}
		FRDGBufferRef BLASStagingBufferRDG = GraphBuilder.RegisterExternalBuffer(BLASStagingBuffer);

		{
			FNaniteRayTracingResourceAddressesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingResourceAddressesParams>();
			PassParams->ResourceAddressesBuffer = ResourceAddressesBufferRDG;
			PassParams->BLASStagingBuffer = BLASStagingBufferRDG;
			PassParams->CLASAddressesBuffer = CLASAddressesBuffer;
			PassParams->BLASCacheBuffer = BLASCacheBufferRDG;

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("NaniteRayTracing::WriteResourceGPUAddresses_BLAS"),
				PassParams,
				ERDGPassFlags::Compute,
				[PassParams](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
				{
					FRHIResource* Tmp[3] = { PassParams->BLASStagingBuffer->GetRHI(), PassParams->CLASAddressesBuffer->GetRHI(), PassParams->BLASCacheBuffer->GetRHI() };
					TConstArrayView<FRHIResource*> ReferencedResources = MakeConstArrayView(Tmp, sizeof(Tmp) / sizeof(FRHIResource*));
					RHICmdList.WriteResourceGPUAddresses(ReferencedResources, PassParams->ResourceAddressesBuffer->GetRHI());
				});
		}

		// Vote each BLAS slot's cache state into its geometry's rebuild flag.
		{
			FNaniteRayTracingMarkBLASCacheMissesCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingMarkBLASCacheMissesCS::FParameters>();

			PassParameters->CutRequests = GraphBuilder.CreateSRV(RequestBuffer);
			PassParameters->NumCutRequests = NumRequests;

			PassParameters->BLASCacheAllocationTable = BLASCacheAllocationTableSRV;
			PassParameters->BLASCacheMetadata = BLASCacheMetadataSRV;
			PassParameters->ReferenceErrors = GraphBuilder.CreateSRV(ReferenceErrorsBufferRDG);
			PassParameters->BLASCacheEnabled = bCacheEnabled ? 1 : 0;
			PassParameters->CacheRelativeErrorTolerance = GNaniteRayTracingBLASCacheRelativeErrorTolerance;

			PassParameters->RWBLASRebuildFlags = GraphBuilder.CreateUAV(BLASRebuildFlagsRDG);

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingMarkBLASCacheMissesCS>();

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::MarkBLASCacheMisses"), ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCountWrapped(NumRequests, FNaniteRayTracingMarkBLASCacheMissesCS::ThreadGroupSize));
		}

		FRayTracingQueueParameters QueueParameters;
		GetQueueParams(GraphBuilder, ShaderMap, /*bStreamingRequestsOnly*/ false, QueueParameters);

		// Reset queue to empty state
		AddClearUAVPass(GraphBuilder, QueueParameters.QueueState, 0);

		// Init queue with requests
		{
			FRayTracingGeometryClusterCutInitQueueCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FRayTracingGeometryClusterCutInitQueueCS::FParameters>();
			PassParameters->QueueParameters = QueueParameters;

			PassParameters->CutRequests = GraphBuilder.CreateSRV(RequestBuffer);
			PassParameters->NumCutRequests = NumRequests;

			PassParameters->ResourceAddressesBuffer = GraphBuilder.CreateSRV(ResourceAddressesBufferRDG);

			PassParameters->BLASCacheAllocationTable = BLASCacheAllocationTableSRV;
			PassParameters->RWBLASData = GraphBuilder.CreateUAV(BLASDataBufferRDG);
			PassParameters->RWBLASClusterCounts = GraphBuilder.CreateUAV(BLASClusterCountBuffer);

			PassParameters->BLASRebuildFlags = GraphBuilder.CreateSRV(BLASRebuildFlagsRDG);

			PassParameters->ReferenceErrors = GraphBuilder.CreateSRV(ReferenceErrorsBufferRDG);

			ShaderPrint::SetParameters(GraphBuilder, PassParameters->ShaderPrint);

			FRayTracingGeometryClusterCutInitQueueCS::FPermutationDomain PermutationVector;
			SetStatsArgsAndPermutation<FRayTracingGeometryClusterCutInitQueueCS>(StatsBufferUAV, PassParameters, PermutationVector);

			auto ComputeShader = ShaderMap->GetShader<FRayTracingGeometryClusterCutInitQueueCS>(PermutationVector);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::InitQueue"), ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCountWrapped(NumRequests, FRayTracingGeometryClusterCutInitQueueCS::ThreadGroupSize));
		}

		{
			RDG_EVENT_SCOPE(GraphBuilder, "HierarchyTraversal");

			FNaniteRayTracingGeometryClusterCutTraversalCS::FParameters SharedParameters;

			SharedParameters.QueueParameters = QueueParameters;
			const uint32 InitialClusterCullArgs[3] = { 0u, 1u, 1u };
			FRDGBufferRef ClusterCullArgs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateRawIndirectDesc(sizeof(InitialClusterCullArgs)), TEXT("Nanite.ClusterCullArgs"));
			GraphBuilder.QueueBufferUpload(ClusterCullArgs, InitialClusterCullArgs, sizeof(InitialClusterCullArgs));
			SharedParameters.OutClusterCullArgs = GraphBuilder.CreateUAV(ClusterCullArgs, ERDGUnorderedAccessViewFlags::SkipBarrier);

			SharedParameters.HierarchyBuffer = Nanite::GStreamingManager.GetHierarchySRV(GraphBuilder);
			SharedParameters.ClusterPageData = Nanite::GStreamingManager.GetClusterPageDataSRV(GraphBuilder);
			SharedParameters.PageConstants.X = 0;
			SharedParameters.PageConstants.Y = Nanite::GStreamingManager.GetMaxStreamingPages();

			SharedParameters.CutRequests = GraphBuilder.CreateSRV(RequestBuffer);
			SharedParameters.NumCutRequests = NumRequests;
			
			SharedParameters.ReferenceErrors = GraphBuilder.CreateSRV(ReferenceErrorsBufferRDG);
			SharedParameters.UseReferenceErrors = ReferenceErrorsBuffer ? 1 : 0;

			SharedParameters.MinCutError = GNaniteRayTracingMinCutError;

			ShaderPrint::SetParameters(GraphBuilder, SharedParameters.ShaderPrint);

			// Node passes
			{
				FRDGBufferRef NodeCullArgs0 = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateRawIndirectDesc(NANITE_NODE_CULLING_ARG_LEVEL_COUNT * NANITE_NODE_CULLING_ARG_COUNT * sizeof(uint32)), TEXT("Nanite.CullArgs0"));
				FRDGBufferRef NodeCullArgs1 = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateRawIndirectDesc(NANITE_NODE_CULLING_ARG_LEVEL_COUNT * NANITE_NODE_CULLING_ARG_COUNT * sizeof(uint32)), TEXT("Nanite.CullArgs1"));

				const uint32 NodeCullAdaptiveFanoutGroupBudget = FGlobalResources::GetNodeCullAdaptiveFanoutGroupBudget();

				AddPass_InitNodeCullArgs(GraphBuilder, ShaderMap, RDG_EVENT_NAME("InitNodeCullArgs"), QueueParameters.QueueState, NodeCullArgs0, NodeCullArgs1, NodeCullAdaptiveFanoutGroupBudget);

				FNaniteRayTracingGeometryClusterCutTraversalCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FNaniteRayTracingGeometryClusterCutTraversalCS::FCullingTypeDim>(NANITE_CULLING_TYPE_NODES);
				auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingGeometryClusterCutTraversalCS>(PermutationVector);

				const uint32 MaxLevels = Nanite::GStreamingManager.GetMaxHierarchyLevels();
				for (uint32 NodeLevel = 0; NodeLevel < MaxLevels; NodeLevel++)
				{
					auto* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingGeometryClusterCutTraversalCS::FParameters>(&SharedParameters);

					FRDGBufferRef CurrentIndirectArgs = (NodeLevel & 1) ? NodeCullArgs1 : NodeCullArgs0;
					FRDGBufferRef NextIndirectArgs = (NodeLevel & 1) ? NodeCullArgs0 : NodeCullArgs1;

					PassParameters->CurrentNodeIndirectArgs = GraphBuilder.CreateSRV(CurrentIndirectArgs);
					PassParameters->NextNodeIndirectArgs = GraphBuilder.CreateUAV(NextIndirectArgs);
					PassParameters->IndirectArgs = CurrentIndirectArgs;
					PassParameters->NodeLevel = NodeLevel;
					PassParameters->NodeCullAdaptiveFanoutGroupBudget = NodeCullAdaptiveFanoutGroupBudget;

					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("NodeCull_%d", NodeLevel),
						ComputeShader,
						PassParameters,
						CurrentIndirectArgs,
						NodeLevel * NANITE_NODE_CULLING_ARG_COUNT * sizeof(uint32)
					);
				}
			}

			// Cluster culling pass
			{
				FNaniteRayTracingGeometryClusterCutTraversalCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FNaniteRayTracingGeometryClusterCutTraversalCS::FCullingTypeDim>(NANITE_CULLING_TYPE_CLUSTERS);
				auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingGeometryClusterCutTraversalCS>(PermutationVector);

				auto* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingGeometryClusterCutTraversalCS::FParameters>(&SharedParameters);
				PassParameters->IndirectArgs = ClusterCullArgs;
				PassParameters->OutClusterCullArgs = nullptr;

				PassParameters->PageDataBuffer = GraphBuilder.CreateSRV(PageDataBufferRDG);
				PassParameters->CLASDataBuffer = GraphBuilder.CreateSRV(CLASDataBufferRDG);

				PassParameters->RWCLASAddresses = GraphBuilder.CreateUAV(CLASAddressesBuffer);
				PassParameters->MaxCLASAddresses = MaxTotalCLASCount;
				PassParameters->RWBLASClusterCounts = GraphBuilder.CreateUAV(BLASClusterCountBuffer);

				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("ClusterCull"),
					ComputeShader,
					PassParameters,
					ClusterCullArgs,
					0
				);
			}
		}

		EnqueueBLASClusterCountReadback(GraphBuilder, BLASClusterCountBuffer, MoveTemp(ReadbackRequests));

		// The cut is complete, so hand out compacted build slots to the requests that actually emitted clusters.
		// Requests with no clusters get no build slot, and therefore no BLAS build, staging allocation or cache request.
		{
			FNaniteRayTracingCompactBLASBuildsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingCompactBLASBuildsCS::FParameters>();
			PassParameters->CutRequests = GraphBuilder.CreateSRV(RequestBuffer);
			PassParameters->NumCutRequests = NumRequests;

			PassParameters->ResourceAddressesBuffer = GraphBuilder.CreateSRV(ResourceAddressesBufferRDG);
			PassParameters->BLASClusterCounts = GraphBuilder.CreateSRV(BLASClusterCountBuffer);

			PassParameters->RWBLASData = GraphBuilder.CreateUAV(BLASDataBufferRDG);
			PassParameters->RWBLASCountBuffer = GraphBuilder.CreateUAV(BLASCountBuffer);
			PassParameters->RWBLASBuildBuffer = GraphBuilder.CreateUAV(BLASBuildBuffer);

			ShaderPrint::SetParameters(GraphBuilder, PassParameters->ShaderPrint);

			FNaniteRayTracingCompactBLASBuildsCS::FPermutationDomain PermutationVector;
			SetStatsArgsAndPermutation<FNaniteRayTracingCompactBLASBuildsCS>(StatsBufferUAV, PassParameters, PermutationVector);

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingCompactBLASBuildsCS>(PermutationVector);
			const FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(NumRequests, FNaniteRayTracingCompactBLASBuildsCS::ThreadGroupSize);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::CompactBLASBuilds"), ComputeShader, PassParameters, GroupCount);
		}

		{
			FRDGBufferDesc BLASSizesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), TotalBLAS);
			FRDGBufferRef BLASSizesBuffer = GraphBuilder.CreateBuffer(BLASSizesBufferDesc, TEXT("NaniteRayTracing.BLASSizesBuffer"));

			FRDGBufferDesc BLASAddressesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(GPU_VIRTUAL_ADDRESS), TotalBLAS);
			FRDGBufferRef BLASAddressesBuffer = GraphBuilder.CreateBuffer(BLASAddressesBufferDesc, TEXT("NaniteRayTracing.BLASAddressesBuffer"));

			{
				FNaniteRayTracingBuildBLASesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingBuildBLASesParams>();
				PassParams->ScratchBuffer = StreamOutBuffers->ScratchBuffer;
				PassParams->BLASCountBuffer = BLASCountBuffer;
				PassParams->DescriptorsBuffer = BLASBuildBuffer;
				PassParams->BLASSizesBuffer = BLASSizesBuffer;
				PassParams->BLASAddressesBuffer = BLASAddressesBuffer;
				PassParams->BLASStagingBuffer = BLASStagingBufferRDG;
				PassParams->CLASAddressesBuffer = CLASAddressesBuffer;
				PassParams->CLASBuffer = CLASBufferRDG;

				GraphBuilder.AddPass(RDG_EVENT_NAME("NaniteRayTracing::BuildBLASes"), PassParams, ERDGPassFlags::Compute,
					[PassParams, BLASOpInitializer](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
					{
						FRayTracingClusterOperationParams OpParams = {};
						OpParams.Initializer = BLASOpInitializer;

						OpParams.Resources.In.Scratch = PassParams->ScratchBuffer->GetRHI();
						OpParams.Resources.In.Descriptors = PassParams->DescriptorsBuffer->GetRHI();
						OpParams.Resources.In.ResultCount = PassParams->BLASCountBuffer->GetRHI();

						OpParams.Resources.InOut.Addresses = PassParams->BLASAddressesBuffer->GetRHI();
						OpParams.Resources.Out.Sizes = PassParams->BLASSizesBuffer->GetRHI();
						OpParams.Resources.Out.AccelerationStructures = PassParams->BLASStagingBuffer->GetRHI();

						OpParams.Resources.In.AdditionalResources.Add(PassParams->CLASAddressesBuffer->GetRHI());
						OpParams.Resources.In.AdditionalResources.Add(PassParams->CLASBuffer->GetRHI());

						RHICmdList.ExecuteMultiIndirectClusterOperation(OpParams);
					});
			}

			FRDGBufferRef MoveCountBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("NaniteRayTracing.BLAS.MoveCountBuffer"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(MoveCountBuffer), 0);

			FRDGBufferDesc AddressesBufferDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(GPU_VIRTUAL_ADDRESS), TotalBLAS);
			FRDGBufferRef SrcAddressesBuffer = GraphBuilder.CreateBuffer(AddressesBufferDesc, TEXT("NaniteRayTracing.BLAS.SrcAddressesBuffer"));
			FRDGBufferRef DstAddressesBuffer = GraphBuilder.CreateBuffer(AddressesBufferDesc, TEXT("NaniteRayTracing.BLAS.DstAddressesBuffer"));

			{
				FNaniteRayTracingAllocateBLASCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingAllocateBLASCS::FParameters>();
				PassParameters->BLASSizes = GraphBuilder.CreateSRV(BLASSizesBuffer);
				PassParameters->BLASAddresses = GraphBuilder.CreateSRV(BLASAddressesBuffer);
				PassParameters->NumBLAS = TotalBLAS;
				PassParameters->ResourceAddresses = GraphBuilder.CreateSRV(ResourceAddressesBufferRDG);
				PassParameters->BLASAlignment = GRHIGlobals.RayTracing.AccelerationStructureAlignment;
				PassParameters->RWMoveCount = GraphBuilder.CreateUAV(MoveCountBuffer);
				PassParameters->RWSrcAddresses = GraphBuilder.CreateUAV(SrcAddressesBuffer);
				PassParameters->RWDstAddresses = GraphBuilder.CreateUAV(DstAddressesBuffer);
				PassParameters->CutRequests = GraphBuilder.CreateSRV(RequestBuffer);
				PassParameters->ReferenceErrors = GraphBuilder.CreateSRV(ReferenceErrorsBufferRDG);
				PassParameters->RWBLASData = GraphBuilder.CreateUAV(BLASDataBufferRDG);
				PassParameters->RWResourceData = GraphBuilder.CreateUAV(ResourceDataRDG);
				PassParameters->RWBLASCacheRequest = GraphBuilder.CreateUAV(BLASCacheRequestBuffer);
				PassParameters->RWBLASCacheMetadata = GraphBuilder.CreateUAV(BLASCacheMetadataBufferRDG);
				PassParameters->BLASCacheAllocationTable = BLASCacheAllocationTableSRV;
				PassParameters->BLASCacheEnabled = bCacheEnabled ? 1 : 0;

				FNaniteRayTracingAllocateBLASCS::FPermutationDomain PermutationVector;
				SetStatsArgsAndPermutation<FNaniteRayTracingAllocateBLASCS>(StatsBufferUAV, PassParameters, PermutationVector);

				auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingAllocateBLASCS>(PermutationVector);
				FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(TotalBLAS, FNaniteRayTracingAllocateBLASCS::ThreadGroupSize);

				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::AllocateBLAS"), ComputeShader, PassParameters, GroupCount);

				if (bCacheEnabled)
				{
					BLASCache->SubmitRequestBuffer(GraphBuilder, BLASCacheRequestBuffer);
				}
			}

			// Move cache-bound BLASes from staging to cache buffer
			{
				FRayTracingClusterOperationInitializer MoveOpInitializer = {};
				MoveOpInitializer.MaxResultCount = TotalBLAS;
				MoveOpInitializer.Type = ERayTracingClusterOperationType::MOVE;
				MoveOpInitializer.Mode = ERayTracingClusterOperationMode::EXPLICIT_DESTINATIONS;
				MoveOpInitializer.Flags = ERayTracingClusterOperationFlags::NONE;
				MoveOpInitializer.Operation.Move.Type = ERayTracingClusterOperationMoveType::BOTTOM_LEVEL;
				MoveOpInitializer.Operation.Move.MaxBytes = BLASOpSize.ResultMaxSizeInBytes;

				FRayTracingClusterOperationSize MoveOpSize = RHICalcRayTracingClusterOperationSize(MoveOpInitializer);
				StreamOutBuffers->RequestScratch(GraphBuilder, MoveOpSize.ScratchSizeInBytes);

				FNaniteRayTracingMoveASesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingMoveASesParams>();
				PassParams->ScratchBuffer = StreamOutBuffers->ScratchBuffer;
				PassParams->CountBuffer = MoveCountBuffer;
				PassParams->SrcAddressesBuffer = SrcAddressesBuffer;
				PassParams->DstAddressesBuffer = DstAddressesBuffer;
				PassParams->StagingBuffer = BLASStagingBufferRDG;
				PassParams->DstBuffer = BLASCacheBufferRDG;

				GraphBuilder.AddPass(RDG_EVENT_NAME("NaniteRayTracing::MoveBLASes"), PassParams, ERDGPassFlags::Compute,
					[PassParams, MoveOpInitializer](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
					{
						FRayTracingClusterOperationParams OpParams = {};
						OpParams.Initializer = MoveOpInitializer;

						OpParams.Resources.In.Scratch = PassParams->ScratchBuffer->GetRHI();
						OpParams.Resources.In.Descriptors = PassParams->SrcAddressesBuffer->GetRHI();
						OpParams.Resources.In.ResultCount = PassParams->CountBuffer->GetRHI();

						OpParams.Resources.InOut.Addresses = PassParams->DstAddressesBuffer->GetRHI();

						OpParams.Resources.In.AdditionalResources.Add(PassParams->StagingBuffer->GetRHI());
						OpParams.Resources.In.AdditionalResources.Add(PassParams->DstBuffer->GetRHI());

						RHICmdList.ExecuteMultiIndirectClusterOperation(OpParams);
					});
			}

			INC_DWORD_STAT_BY(STAT_NaniteRayTracingBLASBuilds, TotalBLAS);
		}

	}

	void FRayTracingManager::DebugModeCLAS(FRDGBuilder& GraphBuilder)
	{
		if (!CVarNaniteRayTracingDebug.GetValueOnRenderThread())
		{
			return;
		}

		RDG_EVENT_SCOPE(GraphBuilder, "NaniteRayTracing::DebugModeCLAS");

		ShaderPrint::SetEnabled(true);

		//ue-todo: Refactor to use EShaderPlatform directly instead of converting from FeatureLevel
		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		const bool bShowHistograms = CVarNaniteRayTracingDebugHistograms.GetValueOnRenderThread();
		const uint32 HistogramSize = 32;

		FRDGBufferRef CLASHistogramBuffer;
		FRDGBufferRef CLASSizeSumBuffer;
		FRDGBufferRef BLASHistogramBuffer;

		if (bShowHistograms)
		{
			CLASHistogramBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), HistogramSize), TEXT("CLASHistogram"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CLASHistogramBuffer), 0);

			CLASSizeSumBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("CLASSizeSum"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CLASSizeSumBuffer), 0);

			FRDGBufferRef CLASDataBufferRDG = CLASDataBuffer ? GraphBuilder.RegisterExternalBuffer(CLASDataBuffer) : GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, sizeof(FNaniteRayTracingASData));

			{
				FNaniteRayTracingDebugHistogramCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingDebugHistogramCS::FParameters>();

				PassParameters->ASDataBuffer = GraphBuilder.CreateSRV(CLASDataBufferRDG);
				PassParameters->NumAS = CLASDataAllocator.GetMaxSize();

				PassParameters->RWHistogram = GraphBuilder.CreateUAV(CLASHistogramBuffer);
				PassParameters->HistogramScaleBias = FVector2f(0, 0);
				PassParameters->HistogramSize = HistogramSize;

				PassParameters->RWSizeSum = GraphBuilder.CreateUAV(CLASSizeSumBuffer);

				FNaniteRayTracingDebugHistogramCS::FPermutationDomain PermutationVector;

				auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingDebugHistogramCS>(PermutationVector);
				FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(CLASDataAllocator.GetMaxSize(), FNaniteRayTracingDebugHistogramCS::ThreadGroupSize);

				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::DebugHistogramCLAS"), ComputeShader, PassParameters, GroupCount);
			}

			BLASHistogramBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), HistogramSize), TEXT("BLASHistogram"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BLASHistogramBuffer), 0);

			FRDGBufferRef BLASSizeSumBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("BLASSizeSum"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BLASSizeSumBuffer), 0);

			FRDGBufferRef BLASDataBufferRDG = BLASDataBuffer ? GraphBuilder.RegisterExternalBuffer(BLASDataBuffer) : GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, sizeof(FNaniteRayTracingASData));

			{
				FNaniteRayTracingDebugHistogramCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingDebugHistogramCS::FParameters>();

				PassParameters->ASDataBuffer = GraphBuilder.CreateSRV(BLASDataBufferRDG);
				PassParameters->NumAS = BLASDataAllocator.GetMaxSize();

				PassParameters->RWHistogram = GraphBuilder.CreateUAV(BLASHistogramBuffer);
				PassParameters->HistogramScaleBias = FVector2f(0, 0);
				PassParameters->HistogramSize = HistogramSize;

				PassParameters->RWSizeSum = GraphBuilder.CreateUAV(BLASSizeSumBuffer);

				FNaniteRayTracingDebugHistogramCS::FPermutationDomain PermutationVector;

				auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingDebugHistogramCS>(PermutationVector);
				FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(BLASDataAllocator.GetMaxSize(), FNaniteRayTracingDebugHistogramCS::ThreadGroupSize);

				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::DebugHistogramBLAS"), ComputeShader, PassParameters, GroupCount);
			}
		}
		else
		{
			CLASHistogramBuffer = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32));
			CLASSizeSumBuffer = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32));
			BLASHistogramBuffer = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32));
		}

		FRDGBufferRef CLASAllocatorBufferRDG = CLASAllocatorBuffer ? GraphBuilder.RegisterExternalBuffer(CLASAllocatorBuffer) : GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32), 0u);

		{
			FNaniteRayTracingDebugCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingDebugCS::FParameters>();
			ShaderPrint::SetParameters(GraphBuilder, PassParameters->ShaderPrint);

			PassParameters->CLASPoolBlockSize = CLASPoolBlockSize;
			PassParameters->CLASPoolNumBlocks = CLASPoolNumBlocks;
			PassParameters->CLASNumRequiredBlocks = CLASNumRequiredBlocks + GetEstimatedNumBlocksForClusters(CLASNumDeferredClusters);
			PassParameters->CLASBufferSize = CLASBuffer->GetSize();
			PassParameters->NumCLAS = CLASDataAllocator.GetSparselyAllocatedSize();
			PassParameters->CLASAllocator = GraphBuilder.CreateSRV(CLASAllocatorBufferRDG);
			PassParameters->CLASHistogram = GraphBuilder.CreateSRV(CLASHistogramBuffer);
			PassParameters->CLASSizeSum = GraphBuilder.CreateSRV(CLASSizeSumBuffer);

			PassParameters->BLASCacheBufferSize = BLASCache ? BLASCache->GetBuffer()->GetSize() : 0;
			PassParameters->BLASStagingBufferSize = BLASStagingBuffer ? BLASStagingBuffer->GetSize() : 0;
			PassParameters->NumBLAS = Geometries.Num();
			PassParameters->BLASHistogram = GraphBuilder.CreateSRV(BLASHistogramBuffer);

			PassParameters->StatsBuffer = GraphBuilder.CreateSRV(StatsBufferRDG ? StatsBufferRDG : GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(uint32), 0u));

			// The matching peak count is accumulated into StatsBuffer[NANITERT_STAT_APPEND_INSTANCE_PEAK].
			PassParameters->MaxAppendInstances = MaxAppendInstances;

			PassParameters->ShowHistograms = bShowHistograms ? 1 : 0;

			PassParameters->QualityScale = QualityScaleFactor;
			PassParameters->MinQualityScale = GetCLASQualityScalingMinScale();

			FNaniteRayTracingDebugCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingDebugCS>(PermutationVector);
			FIntVector GroupCount = FIntVector(1, 1, 1);

			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("NaniteRayTracing::Debug"), ComputeShader, PassParameters, GroupCount);
		}
	}

	class FNaniteRayTracingBuildInstanceBufferCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingBuildInstanceBufferCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingBuildInstanceBufferCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_INCLUDE(FGPUSceneResourceParameters, GPUSceneParameters)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWPlatformInstanceDescriptors)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWHitGroupContributions)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWInstanceExtraData)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer, InstanceGroupDescriptors)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer, InstanceDescriptors)

			SHADER_PARAMETER(uint32, MaxNumInstances)
			SHADER_PARAMETER(uint32, NumGroups)
			SHADER_PARAMETER(uint32, NumInstanceDescriptors)
			SHADER_PARAMETER(uint32, BaseOutputInstanceIndex)

			SHADER_PARAMETER(FVector3f, PreViewTranslationHigh)
			SHADER_PARAMETER(FVector3f, PreViewTranslationLow)

			// Instance culling params
			SHADER_PARAMETER(float, CullingRadius)
			SHADER_PARAMETER(float, FarFieldCullingRadius)
			SHADER_PARAMETER(float, AngleThresholdRatioSq)
			SHADER_PARAMETER(FVector3f, ViewOrigin)
			SHADER_PARAMETER(uint32, CullingMode)
			SHADER_PARAMETER(uint32, CullUsingGroups)
			SHADER_PARAMETER(int32, bUseDistanceToBox)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, NaniteBLASData)

			// Assembly part expansion.
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, ResourceDataBuffer)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWAssemblyInstanceRuns)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWAssemblyInstanceRunAllocator)
			SHADER_PARAMETER(uint32, MaxAssemblyInstanceRuns)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWOutputStats)
			SHADER_PARAMETER(uint32, OutputStatsOffset)
		END_SHADER_PARAMETER_STRUCT()

		class FGpuCullingDim : SHADER_PERMUTATION_BOOL("GPU_CULLING");
		class FOutputStatsDim : SHADER_PERMUTATION_BOOL("OUTPUT_STATS");
		class FCompactOutputDim : SHADER_PERMUTATION_BOOL("COMPACT_OUTPUT");
		class FUseWaveOpsDim : SHADER_PERMUTATION_BOOL("USE_WAVE_OPS");
		class FOutputInstanceExtraDataDim : SHADER_PERMUTATION_BOOL("OUTPUT_INSTANCE_EXTRA_DATA");
		class FOutputSeparateHitContributionBufferDim : SHADER_PERMUTATION_BOOL("OUTPUT_SEPARATE_HIT_CONTRIBUTION_BUFFER");
		class FAppendAssemblyInstancesDim : SHADER_PERMUTATION_BOOL("APPEND_ASSEMBLY_INSTANCES");
		using FPermutationDomain = TShaderPermutationDomain<FGpuCullingDim, FOutputStatsDim, FCompactOutputDim, FOutputInstanceExtraDataDim, FOutputSeparateHitContributionBufferDim, FUseWaveOpsDim, FAppendAssemblyInstancesDim>;

		static constexpr uint32 ThreadGroupSize = GRayTracingInstanceGroupSize;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
			OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
			OutEnvironment.SetDefine(TEXT("USE_GLOBAL_GPU_SCENE_DATA"), 1);

			// Force DXC to avoid shader reflection issues.
			OutEnvironment.CompilerFlags.Add(CFLAG_ForceDXC);
		}

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			FPermutationDomain PermutationVector(Parameters.PermutationId);

			if (PermutationVector.Get<FUseWaveOpsDim>() && !RHISupportsWaveOperations(Parameters.Platform))
			{
				return false;
			}

			if (PermutationVector.Get<FOutputSeparateHitContributionBufferDim>() != IsMetalPlatform(Parameters.Platform))
			{
				return false;
			}

			return FNaniteRayTracingCLASGlobalShader::ShouldCompilePermutation(Parameters);
		}

		static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			FPermutationDomain PermutationVector(Parameters.PermutationId);

			if (PermutationVector.Get<FUseWaveOpsDim>() != GRHIGlobals.SupportsWaveOperations)
			{
				return EShaderPermutationPrecacheRequest::NotPrecached;
			}

			if (PermutationVector.Get<FOutputSeparateHitContributionBufferDim>() != GRHIGlobals.RayTracing.RequiresSeparateHitGroupContributionsBuffer)
			{
				return EShaderPermutationPrecacheRequest::NotPrecached;
			}

			return FNaniteRayTracingCLASGlobalShader::ShouldPrecachePermutation(Parameters);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingBuildInstanceBufferCS, "/Engine/Private/Nanite/NaniteRayTracingInstances.usf", "NaniteRayTracingBuildInstanceBufferCS", SF_Compute);

	class FNaniteRayTracingAppendAssemblyInstancesCS : public FNaniteRayTracingCLASGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingAppendAssemblyInstancesCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingAppendAssemblyInstancesCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_INCLUDE(FGPUSceneResourceParameters, GPUSceneParameters)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWPlatformInstanceDescriptors)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWHitGroupContributions)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer, RWInstanceExtraData)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer, InstanceGroupDescriptors)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer, InstanceDescriptors)

			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer, AssemblyInstanceRuns)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AssemblyInstanceRunAllocator)
			SHADER_PARAMETER(uint32, MaxAssemblyInstanceRuns)

			SHADER_PARAMETER(uint32, MaxNumInstances)
			SHADER_PARAMETER(uint32, AppendBaseOutputInstanceIndex)
			SHADER_PARAMETER(uint32, MaxAppendInstances)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWAppendInstanceAllocator)

			SHADER_PARAMETER(FVector3f, PreViewTranslationHigh)
			SHADER_PARAMETER(FVector3f, PreViewTranslationLow)

			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, NaniteBLASData)
			SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, HierarchyBuffer)

			SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)

			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWOutputStats)
			SHADER_PARAMETER(uint32, OutputStatsOffset)

			RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
		END_SHADER_PARAMETER_STRUCT()

		// No culling permutation: a part inherits the visibility decision already made for its primitive instance.
		class FOutputStatsDim : SHADER_PERMUTATION_BOOL("OUTPUT_STATS");
		class FCompactOutputDim : SHADER_PERMUTATION_BOOL("COMPACT_OUTPUT");
		class FUseWaveOpsDim : SHADER_PERMUTATION_BOOL("USE_WAVE_OPS");
		class FOutputInstanceExtraDataDim : SHADER_PERMUTATION_BOOL("OUTPUT_INSTANCE_EXTRA_DATA");
		class FOutputSeparateHitContributionBufferDim : SHADER_PERMUTATION_BOOL("OUTPUT_SEPARATE_HIT_CONTRIBUTION_BUFFER");
		using FPermutationDomain = TShaderPermutationDomain<FOutputStatsDim, FCompactOutputDim, FOutputInstanceExtraDataDim, FOutputSeparateHitContributionBufferDim, FUseWaveOpsDim>;

		static constexpr uint32 ThreadGroupSize = GRayTracingInstanceGroupSize;

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FNaniteRayTracingCLASGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
			OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
			OutEnvironment.SetDefine(TEXT("USE_GLOBAL_GPU_SCENE_DATA"), 1);
			OutEnvironment.SetDefine(TEXT("APPEND_ASSEMBLY_INSTANCES"), 1);

			// Force DXC to avoid shader reflection issues.
			OutEnvironment.CompilerFlags.Add(CFLAG_ForceDXC);
		}

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			FPermutationDomain PermutationVector(Parameters.PermutationId);

			if (PermutationVector.Get<FUseWaveOpsDim>() && !RHISupportsWaveOperations(Parameters.Platform))
			{
				return false;
			}

			if (PermutationVector.Get<FOutputSeparateHitContributionBufferDim>() != IsMetalPlatform(Parameters.Platform))
			{
				return false;
			}

			return FNaniteRayTracingCLASGlobalShader::ShouldCompilePermutation(Parameters);
		}

		static EShaderPermutationPrecacheRequest ShouldPrecachePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			FPermutationDomain PermutationVector(Parameters.PermutationId);

			if (PermutationVector.Get<FUseWaveOpsDim>() != GRHIGlobals.SupportsWaveOperations)
			{
				return EShaderPermutationPrecacheRequest::NotPrecached;
			}

			if (PermutationVector.Get<FOutputSeparateHitContributionBufferDim>() != GRHIGlobals.RayTracing.RequiresSeparateHitGroupContributionsBuffer)
			{
				return EShaderPermutationPrecacheRequest::NotPrecached;
			}

			return FNaniteRayTracingCLASGlobalShader::ShouldPrecachePermutation(Parameters);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingAppendAssemblyInstancesCS, "/Engine/Private/Nanite/NaniteRayTracingInstances.usf", "NaniteRayTracingAppendAssemblyInstancesCS", SF_Compute);

	class FNaniteRayTracingInitIndirectArgsCS : public FNaniteRayTracingCLASGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FNaniteRayTracingInitIndirectArgsCS);
		SHADER_USE_PARAMETER_STRUCT(FNaniteRayTracingInitIndirectArgsCS, FNaniteRayTracingCLASGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer, RWIndirectArgs)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer, Allocator)
			SHADER_PARAMETER(uint32, ThreadGroupSize)
			SHADER_PARAMETER(uint32, MaxNum)
		END_SHADER_PARAMETER_STRUCT()

		using FPermutationDomain = TShaderPermutationDomain<>;
	};

	IMPLEMENT_GLOBAL_SHADER(FNaniteRayTracingInitIndirectArgsCS, "/Engine/Private/Nanite/NaniteRayTracingInstances.usf", "NaniteRayTracingInitIndirectArgsCS", SF_Compute);

	void FRayTracingManager::AddInstancesToScene(
		FRDGBuilder& GraphBuilder,
		const FRayTracingInstanceStreamData& StreamData,
		const FRayTracingInstanceBufferBuildParams& Params,
		FSceneUniformBuffer& SceneUniformBuffer)
	{
		check(GetRayTracingMode() == ERayTracingMode::CLAS);
		check(Params.GPUScene != nullptr);

		// Nanite instances always come from GPUScene, so this stream has no CPU section and no transforms to upload.
		check(StreamData.NumCPUInstanceDescriptors == 0 && StreamData.NumTransformsToUpload == 0);

		if (StreamData.NumGPUInstanceDescriptors == 0)
		{
			return;
		}

		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GShaderPlatformForFeatureLevel[GetFeatureLevel()]);

		FRDGUploadData<FRayTracingInstanceGroup> InstanceGroupUploadData(GraphBuilder, StreamData.NumGPUInstanceGroups);
		FRDGUploadData<FRayTracingInstanceDescriptor> InstanceUploadData(GraphBuilder, StreamData.NumGPUInstanceDescriptors);

		GraphBuilder.AddSetupTask([&StreamData, InstanceGroupUploadData, InstanceUploadData]()
			{
				FillRayTracingInstanceUploadBuffer(StreamData, InstanceGroupUploadData, InstanceUploadData, {});
			});

		FRDGBufferRef InstanceGroupBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.InstanceGroupBuffer"), InstanceGroupUploadData);
		FRDGBufferRef InstanceBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("NaniteRayTracing.InstanceBuffer"), InstanceUploadData);

		const FDFVector3 PreViewTranslation(StreamData.PreViewTranslation);

		checkf(BLASDataBuffer.IsValid() && ResourceDataBuffer.IsValid(), TEXT("Nanite ray tracing instances require UpdateBLAS(...) to have run this frame."));

		FRDGBufferRef BLASDataBufferRDG = GraphBuilder.RegisterExternalBuffer(BLASDataBuffer);

		// A run covers at least one part, so one run per reserved append slot bounds how many can ever be needed.
		const uint32 MaxAssemblyInstanceRuns = Params.AppendInstanceAllocatorUAV != nullptr ? Params.MaxAppendInstances : 0;
		const bool bAppendAssemblyInstances = MaxAssemblyInstanceRuns > 0;

		FRDGBufferRef AssemblyInstanceRunBuffer = nullptr;
		FRDGBufferRef AssemblyInstanceRunAllocatorBuffer = nullptr;

		if (bAppendAssemblyInstances)
		{
			AssemblyInstanceRunBuffer = GraphBuilder.CreateBuffer(
				FRDGBufferDesc::CreateStructuredDesc(sizeof(FNaniteRayTracingAssemblyInstanceRun), MaxAssemblyInstanceRuns),
				TEXT("NaniteRayTracing.AssemblyInstanceRunBuffer"));

			AssemblyInstanceRunAllocatorBuffer = GraphBuilder.CreateBuffer(
				FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1),
				TEXT("NaniteRayTracing.AssemblyInstanceRunAllocator"));

			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AssemblyInstanceRunAllocatorBuffer), 0, Params.ComputePassFlags);
		}

		{
			FNaniteRayTracingBuildInstanceBufferCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingBuildInstanceBufferCS::FParameters>();
			PassParameters->GPUSceneParameters = Params.GPUScene->GetShaderParameters(GraphBuilder);

			PassParameters->RWPlatformInstanceDescriptors = Params.InstancesUAV;
			PassParameters->RWHitGroupContributions = Params.HitGroupContributionsUAV;
			PassParameters->RWInstanceExtraData = Params.InstanceExtraDataUAV;

			PassParameters->InstanceGroupDescriptors = GraphBuilder.CreateSRV(InstanceGroupBuffer);
			PassParameters->InstanceDescriptors = GraphBuilder.CreateSRV(InstanceBuffer);

			PassParameters->MaxNumInstances = Params.MaxNumInstances;
			PassParameters->NumGroups = StreamData.NumGPUInstanceGroups;
			PassParameters->NumInstanceDescriptors = StreamData.NumGPUInstanceDescriptors;
			PassParameters->BaseOutputInstanceIndex = Params.BaseOutputInstanceIndex;

			PassParameters->PreViewTranslationHigh = PreViewTranslation.High;
			PassParameters->PreViewTranslationLow = PreViewTranslation.Low;

			if (Params.CullingParameters)
			{
				PassParameters->CullingRadius = Params.CullingParameters->CullingRadius;
				PassParameters->FarFieldCullingRadius = Params.CullingParameters->FarFieldCullingRadius;
				PassParameters->AngleThresholdRatioSq = Params.CullingParameters->AngleThresholdRatioSq;
				PassParameters->ViewOrigin = Params.CullingParameters->TranslatedViewOrigin;
				PassParameters->CullingMode = uint32(Params.CullingParameters->CullingMode);
				PassParameters->CullUsingGroups = uint32(Params.CullingParameters->bCullUsingGroupIds);
				PassParameters->bUseDistanceToBox = Params.CullingParameters->bUseDistanceToBox ? 1 : 0;
			}

			PassParameters->NaniteBLASData = GraphBuilder.CreateSRV(BLASDataBufferRDG);

			PassParameters->RWOutputStats = Params.OutputStatsUAV;
			PassParameters->OutputStatsOffset = Params.OutputStatsOffset;

			if (bAppendAssemblyInstances)
			{
				PassParameters->ResourceDataBuffer = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(ResourceDataBuffer));
				PassParameters->RWAssemblyInstanceRuns = GraphBuilder.CreateUAV(AssemblyInstanceRunBuffer);
				PassParameters->RWAssemblyInstanceRunAllocator = GraphBuilder.CreateUAV(AssemblyInstanceRunAllocatorBuffer);
				PassParameters->MaxAssemblyInstanceRuns = MaxAssemblyInstanceRuns;
			}

			FNaniteRayTracingBuildInstanceBufferCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FGpuCullingDim>(Params.CullingParameters != nullptr);
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FOutputStatsDim>(Params.OutputStatsUAV != nullptr);
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FCompactOutputDim>(Params.bCompactOutput);
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FOutputInstanceExtraDataDim>(Params.InstanceExtraDataUAV != nullptr);
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FUseWaveOpsDim>(GRHIGlobals.SupportsWaveOperations);
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FOutputSeparateHitContributionBufferDim>(GRHIGlobals.RayTracing.RequiresSeparateHitGroupContributionsBuffer);
			PermutationVector.Set<FNaniteRayTracingBuildInstanceBufferCS::FAppendAssemblyInstancesDim>(bAppendAssemblyInstances);

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingBuildInstanceBufferCS>(PermutationVector);

			const FIntVector GroupCount = FComputeShaderUtils::GetGroupCountWrapped(StreamData.NumGPUInstanceGroups);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("NaniteRayTracing::AddInstancesToScene"),
				Params.ComputePassFlags,
				ComputeShader,
				PassParameters,
				GroupCount);
		}

		if (!bAppendAssemblyInstances)
		{
			return;
		}

		FRDGBufferRef AppendAssemblyInstancesIndirectArgs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(1), TEXT("NaniteRayTracing.AppendAssemblyInstancesIndirectArgs"));

		{
			auto* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingInitIndirectArgsCS::FParameters>();
			PassParameters->RWIndirectArgs = GraphBuilder.CreateUAV(AppendAssemblyInstancesIndirectArgs);
			PassParameters->Allocator = GraphBuilder.CreateSRV(AssemblyInstanceRunAllocatorBuffer);
			PassParameters->ThreadGroupSize = 1; // allocator counts runs and run is a group
			PassParameters->MaxNum = MaxAssemblyInstanceRuns;

			FNaniteRayTracingInitIndirectArgsCS::FPermutationDomain PermutationVector;

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingInitIndirectArgsCS>(PermutationVector);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("NaniteRayTracing::AppendAssemblyInstancesInitIndirectArgs"),
				Params.ComputePassFlags,
				ComputeShader,
				PassParameters,
				FIntVector(1, 1, 1));
		}

		// Expand the recorded assembly part runs.
		{
			FNaniteRayTracingAppendAssemblyInstancesCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteRayTracingAppendAssemblyInstancesCS::FParameters>();
			PassParameters->GPUSceneParameters = Params.GPUScene->GetShaderParameters(GraphBuilder);

			PassParameters->RWPlatformInstanceDescriptors = Params.InstancesUAV;
			PassParameters->RWHitGroupContributions = Params.HitGroupContributionsUAV;
			PassParameters->RWInstanceExtraData = Params.InstanceExtraDataUAV;

			PassParameters->InstanceGroupDescriptors = GraphBuilder.CreateSRV(InstanceGroupBuffer);
			PassParameters->InstanceDescriptors = GraphBuilder.CreateSRV(InstanceBuffer);

			PassParameters->AssemblyInstanceRuns = GraphBuilder.CreateSRV(AssemblyInstanceRunBuffer);
			PassParameters->AssemblyInstanceRunAllocator = GraphBuilder.CreateSRV(AssemblyInstanceRunAllocatorBuffer);
			PassParameters->MaxAssemblyInstanceRuns = MaxAssemblyInstanceRuns;

			PassParameters->MaxNumInstances = Params.MaxNumInstances;
			PassParameters->AppendBaseOutputInstanceIndex = Params.AppendBaseOutputInstanceIndex;
			PassParameters->MaxAppendInstances = Params.MaxAppendInstances;
			PassParameters->RWAppendInstanceAllocator = Params.AppendInstanceAllocatorUAV;

			PassParameters->PreViewTranslationHigh = PreViewTranslation.High;
			PassParameters->PreViewTranslationLow = PreViewTranslation.Low;

			PassParameters->NaniteBLASData = GraphBuilder.CreateSRV(BLASDataBufferRDG);
			PassParameters->HierarchyBuffer = Nanite::GStreamingManager.GetHierarchySRV(GraphBuilder);

			PassParameters->Scene = SceneUniformBuffer.GetBuffer(GraphBuilder);

			PassParameters->RWOutputStats = Params.OutputStatsUAV;
			PassParameters->OutputStatsOffset = Params.OutputStatsOffset;

			PassParameters->IndirectArgs = AppendAssemblyInstancesIndirectArgs;

			FNaniteRayTracingAppendAssemblyInstancesCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FNaniteRayTracingAppendAssemblyInstancesCS::FOutputStatsDim>(Params.OutputStatsUAV != nullptr);
			PermutationVector.Set<FNaniteRayTracingAppendAssemblyInstancesCS::FCompactOutputDim>(Params.bCompactOutput);
			PermutationVector.Set<FNaniteRayTracingAppendAssemblyInstancesCS::FOutputInstanceExtraDataDim>(Params.InstanceExtraDataUAV != nullptr);
			PermutationVector.Set<FNaniteRayTracingAppendAssemblyInstancesCS::FUseWaveOpsDim>(GRHIGlobals.SupportsWaveOperations);
			PermutationVector.Set<FNaniteRayTracingAppendAssemblyInstancesCS::FOutputSeparateHitContributionBufferDim>(GRHIGlobals.RayTracing.RequiresSeparateHitGroupContributionsBuffer);

			auto ComputeShader = ShaderMap->GetShader<FNaniteRayTracingAppendAssemblyInstancesCS>(PermutationVector);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("NaniteRayTracing::AppendAssemblyInstancesToScene"),
				Params.ComputePassFlags,
				ComputeShader,
				PassParameters,
				AppendAssemblyInstancesIndirectArgs,
				0);
		}

#if !UE_BUILD_SHIPPING
		if (Params.AppendInstanceAllocatorUAV != nullptr)
		{
			NaniteRayTracingAppendInstancesFeedback(GraphBuilder, ShaderMap, Params.AppendInstanceAllocatorUAV->GetParent(), Params.MaxAppendInstances, StatsBufferUAV, Params.ComputePassFlags);
		}
#endif
	}

	uint32 FRayTracingManager::GetNumAppendInstances() const
	{
		return MaxAppendInstances;
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FNaniteRayTracingPrimitivesParams, )
		RDG_BUFFER_ACCESS(ScratchBuffer, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	bool FRayTracingManager::ProcessBuildRequests(FRDGBuilder& GraphBuilder)
	{
		if (!bInitialized)
		{
			return false;
		}

		RDG_EVENT_SCOPE_STAT(GraphBuilder, NaniteRayTracing, "NaniteRayTracing::ProcessBuildRequests");

		// resize AuxiliaryDataBuffer if necessary
		FRDGBufferRef AuxiliaryDataBufferRDG;
		{
			uint32 MinAuxiliaryBufferEntries;
			EAllowShrinking AllowShrinking;

			if (GetRayTracingMode() == ERayTracingMode::Fallback)
			{
				// when not using Nanite Ray Tracing allow AuxiliaryDataBuffer to shrink to initial size 
				MinAuxiliaryBufferEntries = GDisabledMinAuxiliaryBufferEntries;
				AllowShrinking = EAllowShrinking::Yes;
			}
			else
			{
				MinAuxiliaryBufferEntries = GMinAuxiliaryBufferEntries;
				AllowShrinking = EAllowShrinking::No;
			}

			const uint32 NumAuxiliaryDataEntries = FMath::Max((uint32)AuxiliaryDataAllocator.GetMaxSize(), MinAuxiliaryBufferEntries);
			AuxiliaryDataBufferRDG = ResizeByteAddressBufferIfNeeded(GraphBuilder, AuxiliaryDataBuffer, GetAuxiliaryEntrySize() * NumAuxiliaryDataEntries, TEXT("NaniteRayTracing.AuxiliaryDataBuffer"), /*bCopy*/ true, AllowShrinking);

			SET_MEMORY_STAT(STAT_NaniteRayTracingAuxiliaryDataBuffer, AuxiliaryDataBufferRDG->GetSize());
		}

		FRDGBufferRef StagingAuxiliaryDataBufferRDG = ScheduledBuilds.IsEmpty() ? nullptr : GraphBuilder.RegisterExternalBuffer(StagingAuxiliaryDataBuffer);

		TArray<FRayTracingGeometryBuildParams> BuildParams;
		uint32 BLASScratchSize = 0;

		const uint32 AuxiliaryEntrySize = GetAuxiliaryEntrySize();
		
		for (uint32 GeometryId : ScheduledBuilds)
		{
			FInternalData& Data = *Geometries[GeometryId];

			const FRayTracingGeometryInitializer& Initializer = Data.RayTracingGeometryRHI->GetInitializer();

			FRayTracingGeometryBuildParams Params;
			Params.Geometry = Data.RayTracingGeometryRHI;
			Params.BuildMode = EAccelerationStructureBuildMode::Build;

			BuildParams.Add(Params);

			FRayTracingAccelerationStructureSize SizeInfo = RHICalcRayTracingGeometrySize(Initializer);
			BLASScratchSize = AlignArbitrary(BLASScratchSize + SizeInfo.BuildScratchSize, GRHIGlobals.RayTracing.ScratchBufferAlignment);

			Data.bUpdating = false;
			Data.BaseMeshDataOffset = -1;

			DEC_DWORD_STAT_BY(STAT_NaniteRayTracingInFlightUpdates, 1);

			// copy from staging to persistent auxiliary data buffer
			AddCopyBufferPass(GraphBuilder, AuxiliaryDataBufferRDG, Data.AuxiliaryDataOffset * AuxiliaryEntrySize, StagingAuxiliaryDataBufferRDG, Data.StagingAuxiliaryDataOffset * AuxiliaryEntrySize, Data.AuxiliaryDataSize * AuxiliaryEntrySize);
			Data.StagingAuxiliaryDataOffset = INDEX_NONE;
		}

		const uint32 BLASScratchSizeMultiple = FMath::Max(GNaniteRayTracingBLASScratchSizeMultipleMB, 1) * 1024 * 1024;
		BLASScratchSize = FMath::DivideAndRoundUp(BLASScratchSize, BLASScratchSizeMultiple) * BLASScratchSizeMultiple;

		INC_DWORD_STAT_BY(STAT_NaniteRayTracingScheduledBuilds, ScheduledBuilds.Num());

		ScheduledBuilds.Empty();
		ScheduledBuildsNumPrimitives = 0;

		bool bAnyBlasRebuilt = false;

		if (BuildParams.Num() > 0)
		{
			FRDGBufferDesc ScratchBufferDesc;
			ScratchBufferDesc.Usage = EBufferUsageFlags::RayTracingScratch | EBufferUsageFlags::StructuredBuffer;
			ScratchBufferDesc.BytesPerElement = GRHIGlobals.RayTracing.ScratchBufferAlignment;
			ScratchBufferDesc.NumElements = FMath::DivideAndRoundUp(BLASScratchSize, ScratchBufferDesc.BytesPerElement);

			FRDGBufferRef ScratchBuffer = GraphBuilder.CreateBuffer(ScratchBufferDesc, TEXT("NaniteRayTracing.BLASSharedScratchBuffer"));

			FNaniteRayTracingPrimitivesParams* PassParams = GraphBuilder.AllocParameters<FNaniteRayTracingPrimitivesParams>();
			PassParams->ScratchBuffer = ScratchBuffer;

			GraphBuilder.AddPass(RDG_EVENT_NAME("NaniteRayTracing::UpdateBLASes"), PassParams, ERDGPassFlags::Compute | ERDGPassFlags::NeverCull,
				[PassParams, BuildParams = MoveTemp(BuildParams)](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
			{
				FRHIBufferRange ScratchBufferRange;
				ScratchBufferRange.Buffer = PassParams->ScratchBuffer->GetRHI();
				ScratchBufferRange.Offset = 0;
				RHICmdList.BuildAccelerationStructures(BuildParams, ScratchBufferRange);
			});

			bAnyBlasRebuilt = true;
		}

		return bAnyBlasRebuilt;
	}

	FRHIRayTracingGeometry* FRayTracingManager::GetRayTracingGeometry(const FPrimitiveSceneInfo* SceneInfo) const
	{
		auto NaniteProxy = static_cast<const Nanite::FSceneProxyBase*>(SceneInfo->Proxy);

		const uint32 Id = NaniteProxy->GetRayTracingId();

		if (Id == INDEX_NONE)
		{
			return nullptr;
		}

		const FInternalData* Data = Geometries[Id];

		return Data->RayTracingGeometryRHI;
	}

	uint32 FRayTracingManager::GetRayTracingGeometrySegmentCount(const FPrimitiveSceneInfo* SceneInfo) const
	{
		auto NaniteProxy = static_cast<const Nanite::FSceneProxyBase*>(SceneInfo->Proxy);

		const uint32 Id = NaniteProxy->GetRayTracingId();

		if (Id == INDEX_NONE)
		{
			return 0;
		}

		return Geometries[Id]->NumSegments;
	}


	void FRayTracingManager::GetTLASBuildDependencies(FRDGBuilder& GraphBuilder, FRDGBufferAccessArray& OutBufferAccesses) const
	{
		if (GetRayTracingMode() != ERayTracingMode::CLAS)
		{
			return;
		}

		if (BLASStagingBuffer)
		{
			OutBufferAccesses.Emplace(GraphBuilder.RegisterExternalBuffer(BLASStagingBuffer), ERHIAccess::BVHRead);
		}
		if (BLASCache)
		{
			OutBufferAccesses.Emplace(GraphBuilder.RegisterExternalBuffer(BLASCache->GetBuffer()), ERHIAccess::BVHRead);
		}
		if (CLASBuffer)
		{
			OutBufferAccesses.Emplace(GraphBuilder.RegisterExternalBuffer(CLASBuffer), ERHIAccess::BVHRead);
		}
	}

	bool FRayTracingManager::CheckModeChanged()
	{
		bPrevMode = bCurrentMode;
		bCurrentMode = GetRayTracingMode();
		return bPrevMode != bCurrentMode;
	}

	void FRayTracingManager::OnModeChanged()
	{
		// The value stored as NaniteRayTracingDataOffset in GPUScene depends on ray tracing mode so we need to reset it whenever the mode changes
		for (FInternalData* Data : Geometries)
		{
			const uint32 PrimitiveShaderDataOffset = Data->GetPrimitiveShaderDataOffset();

			for (FPrimitiveSceneInfo* Primitive : Data->Primitives)
			{
				auto NaniteProxy = static_cast<Nanite::FSceneProxyBase*>(Primitive->Proxy);
				NaniteProxy->SetRayTracingDataOffset(PrimitiveShaderDataOffset);

				Primitive->Scene->GPUScene.AddPrimitiveToUpdate(Primitive->GetPersistentIndex(), EPrimitiveDirtyState::ChangedOther);
			}
		}
	}

	void FRayTracingManager::EndFrame()
	{
		const ERayTracingMode RayTracingMode = GetRayTracingMode();

		if (StreamOutReadbackBuffersNumPending == 0 && PendingBuilds.IsEmpty() && ScheduledBuilds.IsEmpty())
		{
			bUpdating = false;
		}

		if (!bUpdating)
		{
			if (RayTracingMode == ERayTracingMode::Fallback)
			{
				SegmentMappingBuffer.SafeRelease();
			}

			if (RayTracingMode != ERayTracingMode::StreamOut)
			{
				StagingAuxiliaryDataBuffer.SafeRelease();
				SET_MEMORY_STAT(STAT_NaniteRayTracingStagingAuxiliaryDataBuffer, 0);

				VertexBuffer.SafeRelease();
				IndexBuffer.SafeRelease();

#if !UE_BUILD_SHIPPING
				NumVerticesHighWaterMark = 0;
				NumIndicesHighWaterMark = 0;
				StagingBufferSizeHighWaterMark = 0;
#endif // !UE_BUILD_SHIPPING
			}
		}
	}

	void FRayTracingManager::SetUniformParameters(FRDGBuilder& GraphBuilder, bool bShouldRenderNanite, FNaniteRayTracingUniformParameters& OutParameters) const
	{
		if (bShouldRenderNanite && bCurrentMode != ERayTracingMode::Fallback)
		{
			OutParameters.PageConstants.X = 0;
			OutParameters.PageConstants.Y = Nanite::GStreamingManager.GetMaxStreamingPages();
			OutParameters.MaxNodes = Nanite::FGlobalResources::GetMaxNodes();
			OutParameters.ClusterPageData = Nanite::GStreamingManager.GetClusterPageDataSRV(GraphBuilder);
			OutParameters.HierarchyBuffer = Nanite::GStreamingManager.GetHierarchySRV(GraphBuilder);
			OutParameters.RayTracingDataBuffer = GetAuxiliaryDataSRV(GraphBuilder);
			OutParameters.UsingCLAS = bCurrentMode == ERayTracingMode::CLAS ? 1 : 0;
		}
		else
		{
			OutParameters.PageConstants.X = 0;
			OutParameters.PageConstants.Y = 0;
			OutParameters.MaxNodes = 0;
			OutParameters.ClusterPageData = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
			OutParameters.HierarchyBuffer = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
			OutParameters.RayTracingDataBuffer = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 8u));
			OutParameters.UsingCLAS = 0;
		}
	}

	void FRayTracingManager::VerifyState()
	{
#if DO_CHECK
		TRACE_CPUPROFILER_EVENT_SCOPE(Nanite::FRayTracingManager::VerifyState);

		const int32 VerificationLevel = CVarNaniteRayTracingDebugVerificationLevel.GetValueOnRenderThread();

		if (VerificationLevel >= 1)
		{
			// Every owned slot has a live allocation + a version entry.
			uint32 NumGPUPageIndices = 0;
			for (const auto& PageDataPair : PageDataMap)
			{
				check(PageDataPair.Value.BaseCLASDataIndex != UINT32_MAX);
				check(GPUPageIndexToVersion.Contains(PageDataPair.Key));
				NumGPUPageIndices = FMath::Max(NumGPUPageIndices, PageDataPair.Key + 1u);
			}

			// Hand a dense GPUPageIndex->NumClusters view of the ownership map to the streaming verifier.
			// A flat array rather than a TMap: this runs every frame and hashing each installed page is measurable.
			TArray<uint32> RTInstalledNumClusters;
			RTInstalledNumClusters.Init(MAX_uint32, NumGPUPageIndices);
			for (const auto& PageDataPair : PageDataMap)
			{
				RTInstalledNumClusters[PageDataPair.Key] = PageDataPair.Value.NumClusters;
			}
			Nanite::GStreamingManager.VerifyRayTracingClasState(RTInstalledNumClusters, VerificationLevel);
		}

		if (VerificationLevel >= 2)
		{
			uint32 SumAllocatedBlocks = 0;
			uint32 SumAllocatedPages = 0;
			uint32 SumReservedBlocks = 0;
			uint32 SumClustersInRequiredBlocks = 0;
			for (const auto& PageDataPair : PageDataMap)
			{
				SumAllocatedBlocks += PageDataPair.Value.NumAllocatedBlocks;
				SumReservedBlocks += PageDataPair.Value.NumReservedBlocks;

				if (PageDataPair.Value.NumAllocatedBlocks > 0)
				{
					++SumAllocatedPages;
				}

				if (PageDataPair.Value.NumRequiredBlocks > 0)
				{
					SumClustersInRequiredBlocks += PageDataPair.Value.NumClusters;
				}
			}

			checkf(CLASNumBlocksAllocated == SumAllocatedBlocks,
				TEXT("Nanite Ray Tracing CLAS occupancy running total (%u) does not match the sum over pages (%u)"),
				CLASNumBlocksAllocated, SumAllocatedBlocks);

			checkf(CLASNumPagesAllocated == SumAllocatedPages,
				TEXT("Nanite Ray Tracing CLAS allocated-page running total (%u) does not match the sum over pages (%u)"),
				CLASNumPagesAllocated, SumAllocatedPages);

			checkf(CLASNumReservedBlocksInFlight == SumReservedBlocks,
				TEXT("Nanite Ray Tracing CLAS reservation running total (%u) does not match the sum over pages (%u)"),
				CLASNumReservedBlocksInFlight, SumReservedBlocks);

			checkf(CLASNumClustersInRequiredBlocks == SumClustersInRequiredBlocks,
				TEXT("Nanite Ray Tracing CLAS cluster in required blocks running total (%u) does not match the sum over pages (%u)"),
				CLASNumClustersInRequiredBlocks, SumClustersInRequiredBlocks);
		}
#endif // DO_CHECK
	}

	TGlobalResource<FRayTracingManager> GRayTracingManager;
} // namespace Nanite

FAutoConsoleVariableDeprecated CVarNaniteRayTracingCutError(TEXT("r.RayTracing.Nanite.CutError"), TEXT("r.RayTracing.Nanite.MinCutError"), TEXT("5.8"));
FAutoConsoleVariableDeprecated CVarNaniteRayTracingStreaming(TEXT("r.RayTracing.Nanite.Streaming"), TEXT("r.RayTracing.Nanite.DriveStreaming"), TEXT("5.8"));
FAutoConsoleVariableDeprecated CVarNaniteRayTracingStreamingLodBias(TEXT("r.RayTracing.Nanite.Streaming.LODBias"), TEXT("r.RayTracing.Nanite.LODBias"), TEXT("5.8"));
FAutoConsoleVariableDeprecated CVarNaniteRayTracingStreamingOffscreenLodBias(TEXT("r.RayTracing.Nanite.Streaming.Offscreen.LODBias"), TEXT("r.RayTracing.Nanite.Offscreen.LODBias"), TEXT("5.8"));
FAutoConsoleVariableDeprecated CVarNaniteRayTracingStreamingOffscreenMinCutError(TEXT("r.RayTracing.Nanite.Streaming.Offscreen.MinCutError"), TEXT("r.RayTracing.Nanite.Offscreen.MinCutError"), TEXT("5.8"));

#endif // RHI_RAYTRACING

#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE
#undef UE_DISABLE_SHADER_REGISTRATION
#define UE_DISABLE_SHADER_REGISTRATION 0
#undef UE_DISABLE_SCENE_EXTENSION_REGISTRATION
#define UE_DISABLE_SCENE_EXTENSION_REGISTRATION 0
#endif
