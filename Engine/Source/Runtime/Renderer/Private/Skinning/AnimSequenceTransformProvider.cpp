// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimSequenceTransformProvider.h"
#include "ShaderFeatureMask.h"
#include "AnimSequenceTransformProviderBoundsDispatch.h"
#include "Animation/AnimBoneCompressionCodec.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimSequenceBoundsShapes.h"
#include "Animation/AnimSequenceDecompressionContext.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/SkeletonRemapping.h"
#include "Animation/SkeletonRemappingRegistry.h"
#include "Animation/Skeleton.h"
#include "Animation/BlendProfile.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "AnimationRuntime.h"
#include "AnimEncoding.h"
#include "ComponentRecreateRenderStateContext.h"
#include "GlobalRenderResources.h"
#include "GlobalShader.h"
#include "LogRenderer.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphResources.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "SceneInterface.h"
#include "ScenePrivate.h"
#include "SceneView.h"
#include "SkeletalRenderPublic.h"
#include "SkinningDefinitions.h"
#include "SkinningSceneExtension.h"
#include "GPUSceneWriter.h"
#include "GPUScene.h"
#include "RenderCaptureInterface.h"
#if UE_ENABLE_DEBUG_DRAWING
#include "AnimSequenceTransformProviderDebugView.h"
#endif

IMPLEMENT_SCENE_EXTENSION(FAnimSequenceTransformProvider);

DECLARE_STATS_GROUP(TEXT("AnimSequenceTransformProvider"), STATGROUP_AnimSequenceTransformProvider, STATCAT_Advanced);

DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Sequences"), STAT_AnimSequenceTransformProvider_Sequences, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Mappings"), STAT_AnimSequenceTransformProvider_Mappings, STATGROUP_AnimSequenceTransformProvider);

DECLARE_MEMORY_STAT(TEXT("Sequence Transform Buffer"), STAT_AnimSequenceTransformProvider_SequenceTransformMemory, STATGROUP_AnimSequenceTransformProvider);
DECLARE_MEMORY_STAT(TEXT("Retargeting Data Buffer"), STAT_AnimSequenceTransformProvider_RetargetingDataMemory, STATGROUP_AnimSequenceTransformProvider);
DECLARE_MEMORY_STAT(TEXT("Proxy Data"), STAT_AnimSequenceTransformProvider_ProxyDataMemory, STATGROUP_AnimSequenceTransformProvider);
DECLARE_MEMORY_STAT(TEXT("Mapping Data"), STAT_AnimSequenceTransformProvider_MappingDataMemory, STATGROUP_AnimSequenceTransformProvider);
DECLARE_MEMORY_STAT(TEXT("Sequence Data"), STAT_AnimSequenceTransformProvider_SequenceDataMemory, STATGROUP_AnimSequenceTransformProvider);

DECLARE_DWORD_COUNTER_STAT(TEXT("Active Tracks"), STAT_AnimSequenceTransformProvider_ActiveTracks, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_COUNTER_STAT(TEXT("Evaluate Blocks"), STAT_AnimSequenceTransformProvider_EvaluateBlocks, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_COUNTER_STAT(TEXT("Evaluate Blend Blocks"), STAT_AnimSequenceTransformProvider_EvaluateBlendBlocks, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_COUNTER_STAT(TEXT("Current Transform Updates"), STAT_AnimSequenceTransformProvider_CurrentTransformUpdates, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_COUNTER_STAT(TEXT("Previous Transform Updates"), STAT_AnimSequenceTransformProvider_PreviousTransformUpdates, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_COUNTER_STAT(TEXT("Sequence Frame Uploads"), STAT_AnimSequenceTransformProvider_SequenceFrameUploads, STATGROUP_AnimSequenceTransformProvider);
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Registered Proxies"), STAT_AnimSequenceTransformProvider_RegisteredProxies, STATGROUP_AnimSequenceTransformProvider);

DECLARE_GPU_STAT(AnimSequenceTransformProvider);

static TConstArrayView<FTransform> GetAnimRetargetBasis(const UAnimSequence* AnimSequence)
{
	const TArray<FTransform>& SkeletonRefPose = AnimSequence->GetSkeleton()->GetRefLocalPoses();
	const TArray<FTransform>& RetargetTransforms = AnimSequence->GetRetargetTransforms();

	return RetargetTransforms.Num() == SkeletonRefPose.Num() ? TConstArrayView<FTransform>(RetargetTransforms) : TConstArrayView<FTransform>(SkeletonRefPose);
}

static uint32 EncodeBoundsFloat(float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return (Bits & 0x80000000u) != 0u ? ~Bits : (Bits ^ 0x80000000u);
}

static void EncodeBoundsSeed(const FBoxSphereBounds& Bounds, bool bExact, UE::HLSL::FBoundsSequenceData& Out)
{
	if (!bExact)
	{
		Out.Valid = 0u;
		Out.MinStore[0] = 0u;
		Out.MinStore[1] = 0u;
		Out.MinStore[2] = 0u;
		Out.MaxStore[0] = 0u;
		Out.MaxStore[1] = 0u;
		Out.MaxStore[2] = 0u;
		Out.Padding = 0;
		return;
	}

	Out.Valid = 1u;
	Out.MinStore[0] = ~EncodeBoundsFloat(Bounds.Origin.X - Bounds.BoxExtent.X);
	Out.MinStore[1] = ~EncodeBoundsFloat(Bounds.Origin.Y - Bounds.BoxExtent.Y);
	Out.MinStore[2] = ~EncodeBoundsFloat(Bounds.Origin.Z - Bounds.BoxExtent.Z);
	Out.MaxStore[0] = EncodeBoundsFloat(Bounds.Origin.X + Bounds.BoxExtent.X);
	Out.MaxStore[1] = EncodeBoundsFloat(Bounds.Origin.Y + Bounds.BoxExtent.Y);
	Out.MaxStore[2] = EncodeBoundsFloat(Bounds.Origin.Z + Bounds.BoxExtent.Z);
	Out.Padding = 0;
}

static FGuid AnimSequenceProviderId(ANIM_SEQUENCE_GPU_TRANSFORM_PROVIDER_GUID);

static TAutoConsoleVariable<float> CVarAnimSequenceTransformProviderTimeScale(
	TEXT("r.AnimSequenceTransformProvider.TimeScale"),
	1.0f,
	TEXT(""),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static constexpr uint32 Float4sPerTransformFull = sizeof(FAnimSequenceTransformProvider::FBoneTransformWithUniformScale) / sizeof(FVector4f);
static_assert(Float4sPerTransformFull == 2, "FBoneTransformWithUniformScale must be exactly 2 float4s");

static TAutoConsoleVariable<int32> CVarAnimSequenceTransformProviderUploadBudget(
	TEXT("r.AnimSequenceTransformProvider.UploadBudget"),
	32,
	TEXT("Maximum number of sequence frames to upload per frame across all sequences.\n")
	TEXT("Higher values reduce time to full quality but increase per-frame cost."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAnimSequenceTransformProviderMaxSampleRateLevels(
	TEXT("r.AnimSequenceTransformProvider.MaxSampleRateLevels"),
	3,
	TEXT("Number of sample rate levels for progressive sequence upload.\n")
	TEXT("1 = no progressive upload (full rate immediately)\n")
	TEXT("2 = two levels (half rate, then full)\n")
	TEXT("3 = three levels (quarter, half, full) [default]"),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
	{
		FGlobalComponentRecreateRenderStateContext Context;
	}),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAnimSequenceTransformProviderForceSampleRateLevel(
	TEXT("r.AnimSequenceTransformProvider.ForceSampleRateLevel"),
	-1,
	TEXT("Force a minimum sample rate level for debugging.\n")
	TEXT("-1 = disabled (use actual completed level)\n")
	TEXT("0 = full rate\n")
	TEXT("1 = half rate\n")
	TEXT("2 = quarter rate"),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarAnimSequenceTransformProviderForceSampleRateMax(
	TEXT("r.AnimSequenceTransformProvider.ForceSampleRateMax"),
	30,
	TEXT("Force a maximum sample rate for every anim sequence in frames. Clamped from 0 to the sequence sample rate.\n"),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
	{
		FGlobalComponentRecreateRenderStateContext Context;
	}),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

#if !UE_BUILD_SHIPPING
static TAutoConsoleVariable<bool> CVarAnimSequenceTransformProviderValidatePreviousPoses(
	TEXT("r.AnimSequenceTransformProvider.ValidatePreviousPoses"),
	false,
	TEXT("Development only. Each frame, checks that the previous-frame pose of every track (used when previous transforms are ")
	TEXT("re-evaluated) equals the pose displayed on the previous frame, and logs mismatches. Interrupted blends are expected mismatches."),
	ECVF_RenderThreadSafe
);
#endif

static TAutoConsoleVariable<bool> CVarAnimSequenceTransformProviderHalfPrecision(
	TEXT("r.AnimSequenceTransformProvider.HalfPrecision"),
	false,
	TEXT("Pack sequence transforms as 16-bit floats. Halves sequence buffer memory with minor precision loss.\n")
	TEXT("Read-only: must be set at startup. Requires shader recompile in editor, cook for client builds."),
	ECVF_ReadOnly
);

static TAutoConsoleVariable<bool> CVarAnimSequenceTransformProviderAnimCompactBones(
	TEXT("r.AnimSequenceTransformProvider.AnimCompactBones"),
	true,
	TEXT("Only upload animation bone tracks that are referenced by registered proxies.\n")
	TEXT("Reduces sequence buffer memory when the skeleton has fewer bones than the source animation."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
	{
		FGlobalComponentRecreateRenderStateContext Context;
	}),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

FFrameRate GetAnimSequenceSampleRate(const UAnimSequence* AnimSequence)
{
	const int32 ForcedSampleRate = CVarAnimSequenceTransformProviderForceSampleRateMax.GetValueOnRenderThread();
	if (ForcedSampleRate > 0)
	{
		FFrameRate SampleRate(ForcedSampleRate, 1);
		SampleRate.Numerator = FMath::Min(SampleRate.Numerator, AnimSequence->GetSamplingFrameRate().Numerator);
		return SampleRate;
	}
	return AnimSequence->GetSamplingFrameRate();
}

uint32 GetMaxSampleRateLevels(uint32 NumFrames)
{
	if (NumFrames <= 1)
	{
		return 1;
	}

	const uint32 MaxLevels = FMath::Max(1, CVarAnimSequenceTransformProviderMaxSampleRateLevels.GetValueOnRenderThread());

	return FMath::Min(MaxLevels, FMath::FloorLog2(NumFrames - 1) + 1);
}

uint32 FAnimSequenceTransformProvider::FSequence::GetSampleStep() const
{
	const uint32 ForcedSampleRateLevel = CVarAnimSequenceTransformProviderForceSampleRateLevel.GetValueOnRenderThread();
	const uint32 InitialSampleRateLevel = NumSampleRateLevels > 0 ? NumSampleRateLevels - 1 : 0;
	const uint32 SampleRateLevel = ForcedSampleRateLevel != INDEX_NONE
		? FMath::Clamp<uint32>(ForcedSampleRateLevel, CurrentSampleRateLevel < NumSampleRateLevels ? CurrentSampleRateLevel : 0u, InitialSampleRateLevel)
		: (CurrentSampleRateLevel >= NumSampleRateLevels ? InitialSampleRateLevel : CurrentSampleRateLevel);
	return 1u << SampleRateLevel;
}

void FAnimSequenceTransformProvider::FSequence::GetKeyIndicesFromTime(int32& OutKey0, int32& OutKey1, float& OutAlpha, float Time, EAnimSequenceTrackLoopMode LoopMode) const
{
	const auto AlignDown = [] (int32 Value, int32 Alignment)
	{
		return (Value / Alignment) * Alignment;
	};

	const int32 Step = GetSampleStep();
	const float ExactFrame = Time * NumFrames / PlayLength;
	const int32 LastAlignedFrame = AlignDown((int32)NumFrames - 1, Step);

	OutKey0 = FMath::Min(AlignDown((int32)ExactFrame, Step), LastAlignedFrame);
	OutKey1 = OutKey0 + Step;

	if (OutKey1 > LastAlignedFrame)
	{
		OutKey1 = (LoopMode == EAnimSequenceTrackLoopMode::Loop) ? 0 : LastAlignedFrame;
	}

	OutAlpha = (OutKey1 != OutKey0) ? (ExactFrame - (float)OutKey0) / (float)Step : 0.0f;
}

class FEvaluateConcatenateScatterCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FEvaluateConcatenateScatterCS);
	SHADER_USE_PARAMETER_STRUCT(FEvaluateConcatenateScatterCS, FGlobalShader);

	class FBonesPerGroupDim : SHADER_PERMUTATION_SPARSE_INT("BONES_PER_GROUP", 64, 128, 256, 512, 1024);
	class FSingleLayerDim : SHADER_PERMUTATION_BOOL("SINGLE_LAYER");
	class FMeshSpaceBlend : SHADER_PERMUTATION_BOOL("HAS_MESH_SPACE_LAYERS");
	class FDynamicBounds : SHADER_PERMUTATION_BOOL("EVALUATE_BOUNDS");
	class FPoseMirroring : SHADER_PERMUTATION_BOOL("HAS_POSE_MIRRORING");
	using FPermutationDomain = TShaderPermutationDomain<FBonesPerGroupDim, FSingleLayerDim, FMeshSpaceBlend, FDynamicBounds, FPoseMirroring>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		const int32 BonesPerGroup = PermutationVector.Get<FBonesPerGroupDim>();
		const bool bSingleLayer = PermutationVector.Get<FSingleLayerDim>();
		const bool bMeshSpace = PermutationVector.Get<FMeshSpaceBlend>();
		const bool bDynamicBounds = PermutationVector.Get<FDynamicBounds>();

		// Single-layer can't have mesh-space (layer 0 is always local-space override)
		if (bSingleLayer && bMeshSpace)
		{
			return false;
		}

		// Mesh-space requires 2x groupshared
		if (bMeshSpace && BonesPerGroup > ASTP_MAX_BONES_PER_GROUP_MESHSPACE)
		{
			return false;
		}

		if (bDynamicBounds && (!IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) || BonesPerGroup > 256))
		{
			return false;
		}

		// Groups larger than the platform holds (the WebGPU shader platforms stop at 512); IsValidFor rejects a LOD that
		// needs more (GetRuntimeMaxBonesPerGroup), so no dispatch uses a group size this platform does not compile
		if (BonesPerGroup > UE::AnimSequenceTransformProvider::GetMaxBonesPerGroup(Parameters.Platform, bMeshSpace))
		{
			return false;
		}

		return true;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
		OutEnvironment.SetDefine(TEXT("HALF_PRECISION_SEQUENCES"), CVarAnimSequenceTransformProviderHalfPrecision.GetValueOnAnyThread() ? 1 : 0);
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, NumTotalHeaders)
		SHADER_PARAMETER(uint32, HeaderBaseOffset)
		SHADER_PARAMETER(uint32, SlotsPerInstance)
		SHADER_PARAMETER(uint32, NumCompactBones)
		SHADER_PARAMETER(uint32, NumLayers)
		SHADER_PARAMETER(uint32, MeshSpaceMask)
		SHADER_PARAMETER(uint32, LayerModeMask)

		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, RetargetingDataBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FVector4f>, SequenceTransformBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FEvaluateLayerHeader>, LayerHeaderBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FSamplePoseData>, SamplePoseBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoneMapBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoneMaskBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsShapeData>, BoundsShapeBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoundsShapeRangeBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsHeaderData>, BoundsHeaderDataBuffer)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<UE::HLSL::FBoundsTrackResult>, BoundsTrackResultUAV)
		SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_UAV(SkinningTransformBufferUAV)
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FEvaluateConcatenateScatterCS, "/Engine/Private/Skinning/AnimSequenceTransformProvider.usf", "EvaluateConcatenateScatterCS", SF_Compute);

class FApplyPerSequenceBoundsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FApplyPerSequenceBoundsCS);
	SHADER_USE_PARAMETER_STRUCT(FApplyPerSequenceBoundsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, InstanceSceneDataOffset)
		SHADER_PARAMETER(uint32, NumInstances)
		SHADER_PARAMETER(uint32, NumTrackEntries)
		SHADER_PARAMETER(uint32, ResultBaseOffset)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsSequenceReference>, BoundsSequenceReferenceBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsSequenceData>, BoundsSequenceBuffer)
		SHADER_PARAMETER_STRUCT_INCLUDE(FGPUSceneWriterParameters, GPUSceneWriterParameters)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
		OutEnvironment.SetDefine(TEXT("BONES_PER_GROUP"), 64);
		OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FApplyPerSequenceBoundsCS, "/Engine/Private/Skinning/AnimSequenceTransformProvider.usf", "ApplyPerSequenceBoundsCS", SF_Compute);

class FApplyPerPoseBoundsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FApplyPerPoseBoundsCS);
	SHADER_USE_PARAMETER_STRUCT(FApplyPerPoseBoundsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, InstanceSceneDataOffset)
		SHADER_PARAMETER(uint32, NumInstances)
		SHADER_PARAMETER(uint32, NumTrackEntries)
		SHADER_PARAMETER(uint32, PerPoseResultBaseOffset)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsTrackResult>, BoundsTrackResultBuffer)
		SHADER_PARAMETER_STRUCT_INCLUDE(FGPUSceneWriterParameters, GPUSceneWriterParameters)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
		OutEnvironment.SetDefine(TEXT("BONES_PER_GROUP"), 64);
		OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FApplyPerPoseBoundsCS, "/Engine/Private/Skinning/AnimSequenceTransformProvider.usf", "ApplyPerPoseBoundsCS", SF_Compute);

BEGIN_SHADER_PARAMETER_STRUCT(FEvaluateAndApplyPerSequenceBoundsParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FEvaluateConcatenateScatterCS::FParameters, Evaluate)
	SHADER_PARAMETER_STRUCT_INCLUDE(FApplyPerSequenceBoundsCS::FParameters, Apply)
END_SHADER_PARAMETER_STRUCT()

class FEvaluateBoundsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FEvaluateBoundsCS);
	SHADER_USE_PARAMETER_STRUCT(FEvaluateBoundsCS, FGlobalShader);

	class FBonesPerGroupDim : SHADER_PERMUTATION_SPARSE_INT("BONES_PER_GROUP", 64, 128, 256);
	class FHalfPrecisionDim : SHADER_PERMUTATION_BOOL("HALF_PRECISION_SEQUENCES");
	using FPermutationDomain = TShaderPermutationDomain<FBonesPerGroupDim, FHalfPrecisionDim>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		return PermutationVector.Get<FBonesPerGroupDim>() <= 256;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
		OutEnvironment.SetDefine(TEXT("HAS_MESH_SPACE_LAYERS"), 0);
		OutEnvironment.SetDefine(TEXT("SINGLE_LAYER"), 1);
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, NumBoundsRequests)
		SHADER_PARAMETER(uint32, RequestBaseOffset)
		SHADER_PARAMETER(uint32, ResultBaseOffset)
		SHADER_PARAMETER(uint32, NumInstancesPerGroup)
		SHADER_PARAMETER(uint32, NumDenseBonesPerInstance)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FVector4f>, SequenceTransformBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, RetargetingDataBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoneMapBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoundsBoneBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsShapeData>, BoundsShapeBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FBoundsRequest>, BoundsRequestBuffer)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<UE::HLSL::FBoundsResult>, BoundsResultBuffer)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<UE::HLSL::FBoundsSequenceData>, SequenceBoundsUAV)
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FEvaluateBoundsCS, "/Engine/Private/Skinning/AnimSequenceTransformProvider.usf", "EvaluateBoundsCS", SF_Compute);

bool FAnimSequenceTransformProvider::FProxyUserData::ShouldEvaluatePerPoseBounds(const FLOD& LOD) const
{
	return ShouldBuildPerPoseBounds()
		&& LOD.BoundsShapeSet
		&& LOD.BoundsShapeSet->RangeBufferAllocation.IsValid()
		&& LOD.BoneTables.NumCompactBones <= MaxDynamicBoundsCompactBones;
}

FAnimSequenceTransformProvider::FProxyUserData::FProxyUserData(FAnimSequenceTransformProviderProxy* Proxy)
	: RenderData(Proxy->GetRenderData())
	, BoundsOwner(Proxy->GetBoundsOwner())
	, SceneExtensionProxy(*Proxy->GetSceneExtensionProxy())
	, bPoseMirroringEnabled(Proxy->IsPoseMirroringEnabled())
	, BoundsQuality(Proxy->GetBoundsQuality())
	, BoundsRevision(Proxy->GetSequences().IsEmpty() ? 0u : Proxy->GetSequences()[0].BoundsRevision)
	, MirrorSnapshotKey(Proxy->GetMirrorSnapshot().Key)
{
	check(RenderData);
}

FAnimSequenceTransformProvider::FAnimSequenceTransformProvider(FScene& InScene)
	: ISceneExtension(InScene)
	, SequenceTransformPersistentBuffer(0, TEXT("AnimSequenceTransformProvider.SequenceTransformBuffer"))
	, BoundsShapePersistentBuffer(0, TEXT("AnimSequenceTransformProvider.BoundsShapeBuffer"))
	, BoundsBonePersistentBuffer(4u, TEXT("AnimSequenceTransformProvider.BoundsBoneBuffer"))
	, BoundsShapeRangePersistentBuffer(4u, TEXT("AnimSequenceTransformProvider.BoundsShapeRangeBuffer"))
	, BoundsHeaderDataPersistentBuffer(0, TEXT("AnimSequenceTransformProvider.BoundsHeaderDataBuffer"))
	, BoundsTrackResultPersistentBuffer(0, TEXT("AnimSequenceTransformProvider.BoundsTrackResults"))
	, BoundsSequencePersistentBuffer(0, TEXT("AnimSequenceTransformProvider.BoundsSequenceBuffer"))
	, BoundsSequenceReferencePersistentBuffer(0, TEXT("AnimSequenceTransformProvider.BoundsSequenceReferences"))
	, RetargetingDataPersistentBuffer(0, TEXT("AnimSequenceTransformProvider.RetargetingDataBuffer"))
	, BoneHierarchyPersistentBuffer(0, TEXT("AnimSequenceTransformProvider.BoneHierarchyBuffer"))
	, BoneMaskPersistentBuffer(1024u, TEXT("AnimSequenceTransformProvider.BoneMaskBuffer"))
	, bHalfPrecisionSequences(CVarAnimSequenceTransformProviderHalfPrecision.GetValueOnAnyThread())
{}

void FAnimSequenceTransformProvider::WriteBoneTransform(TArrayView<FVector4f>& DstFloat4s, uint32 Index, const FBoneTransformWithUniformScale& Transform) const
{
	if (bHalfPrecisionSequences)
	{
		FVector4f Packed;
		Packed.X = BitCast<float>(uint32(FFloat16(Transform.Rotation[0]).Encoded) | (uint32(FFloat16(Transform.Rotation[1]).Encoded) << 16));
		Packed.Y = BitCast<float>(uint32(FFloat16(Transform.Rotation[2]).Encoded) | (uint32(FFloat16(Transform.Rotation[3]).Encoded) << 16));
		Packed.Z = BitCast<float>(uint32(FFloat16(Transform.Translation[0]).Encoded) | (uint32(FFloat16(Transform.Translation[1]).Encoded) << 16));
		Packed.W = BitCast<float>(uint32(FFloat16(Transform.Translation[2]).Encoded) | (uint32(FFloat16(Transform.Scale).Encoded) << 16));
		DstFloat4s[Index] = Packed;
	}
	else
	{
		DstFloat4s[Index * 2]     = FVector4f(Transform.Rotation[0], Transform.Rotation[1], Transform.Rotation[2], Transform.Rotation[3]);
		DstFloat4s[Index * 2 + 1] = FVector4f(Transform.Translation[0], Transform.Translation[1], Transform.Translation[2], Transform.Scale);
	}
}

bool FAnimSequenceTransformProvider::ShouldCreateExtension(FScene& InScene)
{
	return IsGPUSkinSceneExtensionEnabled();
}

void FAnimSequenceTransformProvider::InitExtension(FScene& InScene)
{
	if (auto TransformProvider = InScene.GetExtensionPtr<FSkinningTransformProvider>())
	{
		const bool bProviderDisabled = IsShaderFeatureDisabledForTarget(InScene.GetShaderPlatform(), UE::ShaderFeatureMask::GpuAnimSequenceProvider);
		TransformProvider->RegisterProvider(
			AnimSequenceProviderId,
			bProviderDisabled
				? FSkinningTransformProvider::FOnProvideTransforms::CreateStatic(&FSkinningSceneExtension::ProvideRefPoseTransforms)
				: FSkinningTransformProvider::FOnProvideTransforms::CreateRaw(this, &FAnimSequenceTransformProvider::ProvideTransforms),
			false /* Use skeleton batching */,
			ESkinningProviderPhase::SceneUpdate
		);
	}
}

void FAnimSequenceTransformProvider::BuildBoneTables(
	FBoneTables& BoneTables,
	const USkinnedAsset* SkinnedMesh,
	const FSkeletalMeshLODRenderData& LODRenderData,
	TConstArrayView<FBoneIndexType> BoneMap,
	bool bHasSocketsInBoneMap,
	const FAnimSequenceMirrorSnapshot& MirrorSnapshot)
{
	const FReferenceSkeleton& MeshRefSkeleton = SkinnedMesh->GetRefSkeleton();
	const FReferenceSkeleton& TargetSkeletonRefSkeleton = SkinnedMesh->GetSkeleton()->GetReferenceSkeleton();
	const uint32 NumMeshBones = MeshRefSkeleton.GetNum();

	TArray<FBoneIndexType> RequiredBonesScratch;
	const TConstArrayView<FBoneIndexType> RequiredBones = UE::AnimSequenceTransformProvider::GatherLODBones(*SkinnedMesh, LODRenderData, bHasSocketsInBoneMap, MirrorSnapshot, RequiredBonesScratch);
	const uint32 NumCompactBones = RequiredBones.Num();
	BoneTables.MeshToCompact.Init(INVALID_BONE_INDEX, NumMeshBones);
	BoneTables.CompactToMesh.SetNumUninitialized(NumCompactBones);
	BoneTables.CompactToParent.SetNumUninitialized(NumCompactBones);
	BoneTables.CompactToTargetSkeleton.SetNumUninitialized(NumCompactBones);
	BoneTables.NumMeshBones = NumMeshBones;
	BoneTables.NumCompactBones = NumCompactBones;

	for (uint32 CompactBoneIndex = 0; CompactBoneIndex < NumCompactBones; ++CompactBoneIndex)
	{
		BoneTables.MeshToCompact[RequiredBones[CompactBoneIndex]] = CompactBoneIndex;
	}

	for (uint32 CompactBoneIndex = 0; CompactBoneIndex < NumCompactBones; ++CompactBoneIndex)
	{
		const uint16 MeshBoneIndex = RequiredBones[CompactBoneIndex];
		BoneTables.CompactToMesh[CompactBoneIndex] = MeshBoneIndex;

		const uint16 MeshParentBoneIndex = MeshRefSkeleton.GetParentIndex(MeshBoneIndex);
		const uint16 CompactParentBoneIndex = MeshParentBoneIndex != INVALID_BONE_INDEX
			? BoneTables.MeshToCompact[MeshParentBoneIndex]
			: INVALID_BONE_INDEX;
		BoneTables.CompactToParent[CompactBoneIndex] = CompactParentBoneIndex;

		const FName BoneName = MeshRefSkeleton.GetBoneName(MeshBoneIndex);
		const uint16 TargetSkeletonBoneIndex = TargetSkeletonRefSkeleton.FindBoneIndex(BoneName);
		BoneTables.CompactToTargetSkeleton[CompactBoneIndex] = TargetSkeletonBoneIndex;
	}
}

void FAnimSequenceTransformProvider::BuildRetargetingTables(
	FRetargetingTables& RetargetingTables,
	USkeleton* AnimSkeleton,
	TConstArrayView<FTransform> AnimRefPose,
	const USkinnedAsset* MeshAsset,
	const FBoneTables& BoneTables,
	FAnimCompactBoneTable& AnimCompactBoneTable,
	EAnimSequenceRootMotionMode RootMotionMode)
{
	const USkeleton* TargetSkeleton = MeshAsset->GetSkeleton();
	const FReferenceSkeleton& MeshRefSkeleton = MeshAsset->GetRefSkeleton();
	const FReferenceSkeleton& TargetSkeletonRefSkeleton = TargetSkeleton->GetReferenceSkeleton();

	const TArray<FTransform>& MeshRefPose = MeshRefSkeleton.GetRefBonePose();
	const bool bUseSourceRetargetModes = TargetSkeleton->GetUseRetargetModesFromCompatibleSkeleton();

	const FSkeletonRemapping& SkeletonRemapping = UE::Anim::FSkeletonRemappingRegistry::Get().GetRemapping(AnimSkeleton, TargetSkeleton);
	const bool bRequiresRefPoseRetarget = SkeletonRemapping.IsValid() && SkeletonRemapping.RequiresReferencePoseRetarget();
	const uint32 NumAnimBones = AnimSkeleton->GetReferenceSkeleton().GetNum();

	RetargetingTables.Mode.Reset(BoneTables.NumCompactBones);
	RetargetingTables.Transform.Reset(BoneTables.NumCompactBones);
	RetargetingTables.AnimToCompact.Init(INVALID_BONE_INDEX, NumAnimBones);
	RetargetingTables.bRequiresRefPoseRetarget = bRequiresRefPoseRetarget;

	if (bRequiresRefPoseRetarget)
	{
		RetargetingTables.RefPoseRetargetQuats.Reset(BoneTables.NumCompactBones);
	}

	for (uint32 CompactBoneIndex = 0; CompactBoneIndex < BoneTables.NumCompactBones; ++CompactBoneIndex)
	{
		EBoneTranslationRetargetingMode::Type Mode = EBoneTranslationRetargetingMode::Animation;

		const uint16 MeshBoneIndex = BoneTables.CompactToMesh[CompactBoneIndex];
		const uint16 TargetSkeletonBoneIndex = BoneTables.CompactToTargetSkeleton[CompactBoneIndex];

		const uint16 AnimBoneIndex = TargetSkeletonBoneIndex != INVALID_BONE_INDEX && SkeletonRemapping.IsValid()
			? SkeletonRemapping.GetSourceSkeletonBoneIndex(TargetSkeletonBoneIndex)
			: TargetSkeletonBoneIndex;

		const FTransform& MeshRefTransform = MeshRefPose[MeshBoneIndex];
		TTuple<FQuat, FQuat> RefPoseRetargetQuats(FQuat::Identity, FQuat::Identity);
		FTransform3f Transform;

		if (AnimBoneIndex != INVALID_BONE_INDEX)
		{
			if (bRequiresRefPoseRetarget)
			{
				RefPoseRetargetQuats = SkeletonRemapping.GetRetargetingQuaternions(TargetSkeletonBoneIndex);
			}

			Mode = FAnimationRuntime::GetBoneTranslationRetargetingMode(
				bUseSourceRetargetModes,
				AnimBoneIndex,
				TargetSkeletonBoneIndex,
				AnimSkeleton,
				TargetSkeleton,
				false);

			const bool bLockRootBone = MeshBoneIndex == 0 && RootMotionMode == EAnimSequenceRootMotionMode::RefPose;
			if (MeshBoneIndex == 0)
			{
				Mode = bLockRootBone
					? EBoneTranslationRetargetingMode::Skeleton
					: EBoneTranslationRetargetingMode::Animation;
			}

			const FTransform& AnimRefTransform = AnimRefPose[AnimBoneIndex];

			switch (Mode)
			{
				case EBoneTranslationRetargetingMode::Animation:
					break;
				case EBoneTranslationRetargetingMode::Skeleton:
					// A locked root takes the whole mesh reference root, like the CPU root lock; the shader returns it as is.
					Transform = bLockRootBone
						? FTransform3f(MeshRefTransform)
						: FTransform3f(FQuat4f::Identity, FVector3f(MeshRefTransform.GetTranslation()));
					break;
				case EBoneTranslationRetargetingMode::AnimationScaled:
				{
					const float AnimTranslationLength = AnimRefTransform.GetTranslation().Size();
					const float MeshTranslationLength = MeshRefTransform.GetTranslation().Size();
					if (AnimTranslationLength > UE_KINDA_SMALL_NUMBER)
					{
						Transform.SetScale3D(FVector3f(MeshTranslationLength / AnimTranslationLength));
					}
				}
				break;
				case EBoneTranslationRetargetingMode::AnimationRelative:
				{
					FTransform RetargetedAnimRefTransform = AnimRefTransform;

					if (bRequiresRefPoseRetarget)
					{
						FQuat RetargetedRotation = RefPoseRetargetQuats.Get<0>() * AnimRefTransform.GetRotation() * RefPoseRetargetQuats.Get<1>();
						RetargetedRotation.Normalize();
						RetargetedAnimRefTransform.SetRotation(RetargetedRotation);
						RetargetedAnimRefTransform.SetTranslation(RefPoseRetargetQuats.Get<0>().RotateVector(AnimRefTransform.GetTranslation()));
					}

					FQuat DeltaRotation = RetargetedAnimRefTransform.GetRotation().Inverse() * MeshRefTransform.GetRotation();
					DeltaRotation.Normalize();

					const float ReciprocalScale = FMath::Abs(RetargetedAnimRefTransform.GetScale3D().X) < UE_SMALL_NUMBER ? 0.0f : RetargetedAnimRefTransform.GetScale3D().X;

					Transform.SetRotation(FQuat4f(DeltaRotation));
					Transform.SetTranslation(FVector3f(MeshRefTransform.GetTranslation() - RetargetedAnimRefTransform.GetTranslation()));
					Transform.SetScale3D(FVector3f(MeshRefTransform.GetScale3D().X * ReciprocalScale));
				}
				break;
				case EBoneTranslationRetargetingMode::OrientAndScale:
				{
					const FVector AnimTranslation = AnimRefTransform.GetTranslation();
					const FVector MeshTranslation = MeshRefTransform.GetTranslation();

					if (!AnimTranslation.Equals(MeshTranslation, BONE_TRANS_RT_ORIENT_AND_SCALE_PRECISION))
					{
						const float AnimTranslationLength = AnimTranslation.Size();
						const float MeshTranslationLength = MeshTranslation.Size();

						if (!FMath::IsNearlyZero(AnimTranslationLength * MeshTranslationLength))
						{
							const FVector AnimDir = AnimTranslation / AnimTranslationLength;
							const FVector MeshDir = MeshTranslation / MeshTranslationLength;
							const FQuat DeltaRotation = FQuat::FindBetweenNormals(AnimDir, MeshDir);
							const float Scale = MeshTranslationLength / AnimTranslationLength;

							Transform.SetRotation(FQuat4f(DeltaRotation));
							Transform.SetScale3D(FVector3f(Scale));
						}
					}
				}
				break;
			}

			RetargetingTables.AnimToCompact[AnimBoneIndex] = CompactBoneIndex;
		}
		else
		{
			Transform = FTransform3f(MeshRefTransform);
		}

		if (bRequiresRefPoseRetarget)
		{
			RetargetingTables.RefPoseRetargetQuats.Emplace(TTuple<FQuat4f, FQuat4f>(RefPoseRetargetQuats.Get<0>(), RefPoseRetargetQuats.Get<1>()));
		}

		RetargetingTables.Mode.Emplace(Mode);
		RetargetingTables.Transform.Emplace(Transform);
		RetargetingTables.CompactToAnim.Emplace(AnimBoneIndex);
	}

	if (AccumulateAnimCompactBones(RetargetingTables, BoneTables.NumCompactBones, AnimCompactBoneTable))
	{
		AnimCompactBoneTablesToUpload.Add(&AnimCompactBoneTable);
	}

	RetargetingTables.AnimCompactBoneTable = &AnimCompactBoneTable;
}

bool FAnimSequenceTransformProvider::AccumulateAnimCompactBones(const FRetargetingTables& RetargetingTables, uint32 NumCompactBones, FAnimCompactBoneTable& Remap)
{
	if (!CVarAnimSequenceTransformProviderAnimCompactBones.GetValueOnRenderThread())
	{
		const bool bWasAlreadyFull = (Remap.NumAnimCompactBones == Remap.NumAnimBones);
		if (!bWasAlreadyFull)
		{
			Remap.UsedAnimBones.Init(true, Remap.NumAnimBones);
			Remap.bDirty = true;
			return true;
		}
		return false;
	}

	bool bAddedNewBones = false;
	for (uint32 CompactBoneIndex = 0; CompactBoneIndex < NumCompactBones; ++CompactBoneIndex)
	{
		const uint16 AnimBone = RetargetingTables.CompactToAnim[CompactBoneIndex];
		if (AnimBone != INVALID_BONE_INDEX && !Remap.UsedAnimBones[AnimBone])
		{
			Remap.UsedAnimBones[AnimBone] = true;
			bAddedNewBones = true;
		}
	}

	if (bAddedNewBones)
	{
		Remap.bDirty = true;
	}

	return bAddedNewBones;
}

void FAnimSequenceTransformProvider::RegisterProxySequenceInternal(
	const FProxyRegistrationContext& Context,
	int32 SequenceIndex,
	const FAnimSequenceTransformProviderRenderSequence& ProviderSequence)
{
	FProxyUserData& ProxyUserData = *Context.ProxyUserData;
	FInstancedSkinningSceneExtensionProxy* ExtensionProxy = Context.ExtensionProxy;
	const USkinnedAsset* SkinnedAsset = Context.SkinnedAsset;

	const UAnimSequence* AnimSequence = ProviderSequence.Sequence.Get();
	check(AnimSequence);
	USkeleton* SourceSkeleton = AnimSequence->GetSkeleton();
	check(SourceSkeleton);
	const EAnimSequenceRootMotionMode SequenceRootMotionMode = ProviderSequence.RootMotionMode;

	TUniquePtr<FSequence>& Sequence = SequenceRegistry.FindOrAdd(AnimSequence);
	const bool bIsNewSequence = !Sequence;
	if (bIsNewSequence)
	{
		Sequence = MakeUnique<FSequence>();
		Sequence->RegistryKey         = AnimSequence;
		Sequence->Sequence            = AnimSequence;
		Sequence->Skeleton            = SourceSkeleton;
		Sequence->PlayLength          = AnimSequence->GetPlayLength();
		Sequence->SampleRate          = GetAnimSequenceSampleRate(AnimSequence);
		Sequence->NumFrames           = FMath::Min(Sequence->SampleRate.AsFrameTime(Sequence->PlayLength).RoundToFrame().Value, ASTP_MAX_KEY_INDEX);
		Sequence->NumAnimBones        = SourceSkeleton->GetReferenceSkeleton().GetNum();
		Sequence->NumSampleRateLevels = GetMaxSampleRateLevels(Sequence->NumFrames);
		Sequence->InitUploadState();
	}

	TUniquePtr<FAnimCompactBoneTable>& AnimCompactBoneTable = AnimCompactBoneTableRegistry.FindOrAdd(SourceSkeleton);
	if (!AnimCompactBoneTable)
	{
		AnimCompactBoneTable = MakeUnique<FAnimCompactBoneTable>();
		AnimCompactBoneTable->Init(Sequence->NumAnimBones);
	}

	if (!Sequence->AnimCompactBoneTable)
	{
		Sequence->AnimCompactBoneTable = AnimCompactBoneTable.Get();
		AnimCompactBoneTable->ReferencingSequences.Add(Sequence.Get());
	}

	++AnimCompactBoneTable->RefCount;
	++Sequence->RefCount;

	if (bIsNewSequence)
	{
		check(!SequencesToUpload.Contains(Sequence.Get()));
		SequencesToUpload.Add(Sequence.Get());
		TotalSequenceMemory += Sequence->GetAllocatedSize();
		INC_DWORD_STAT(STAT_AnimSequenceTransformProvider_Sequences);
	}

	const int32 NumLODs = Context.NumLODs;
	const int32 MinLODIndex = Context.MinLODIndex;

	ProxyUserData.GrowSlots(SequenceIndex + 1);
	ProxyUserData.ResetBoundsFit(SequenceIndex, ProviderSequence.BoundsGeneration);

	if (ProxyUserData.bPoseMirroringEnabled)
	{
		const bool bOppositeMirror = true;
		ProxyUserData.ResetBoundsFit(SequenceIndex, ProviderSequence.OppositeMirrorBoundsGeneration, bOppositeMirror);
	}

	for (int32 LODIndex = 0; LODIndex < MinLODIndex; ++LODIndex)
	{
		ProxyUserData.SequenceToMappingTable[SequenceIndex * NumLODs + LODIndex] = nullptr;
	}

	for (int32 LODIndex = MinLODIndex; LODIndex < NumLODs; ++LODIndex)
	{
		FProxyUserData::FLOD& LOD = ProxyUserData.LODs[LODIndex];
		const FMappingRegistryKey MappingRegistryKey(SourceSkeleton, SkinnedAsset, LODIndex, SequenceRootMotionMode, ExtensionProxy->HasSocketsInBoneMap(), AnimSequence->GetRetargetTransformsSourceName(), ProxyUserData.MirrorSnapshotKey);
		TUniquePtr<FMapping>& Mapping = MappingRegistry.FindOrAdd(MappingRegistryKey);
		if (!Mapping)
		{
			Mapping = MakeUnique<FMapping>();
			Mapping->SourceSkeleton = SourceSkeleton;
			Mapping->SkinnedAsset = SkinnedAsset;
			Mapping->RetargetSourceName = AnimSequence->GetRetargetTransformsSourceName();
			Mapping->NumMeshBones = ProxyUserData.NumMeshBones;
			Mapping->LODIndex = LODIndex;
			Mapping->RootMotionMode = SequenceRootMotionMode;
			Mapping->bHasSocketsInBoneMap = ExtensionProxy->HasSocketsInBoneMap();
			Mapping->MirrorSnapshotKey = ProxyUserData.MirrorSnapshotKey;
			Mapping->NumCompactBones = LOD.BoneTables.NumCompactBones;
			BuildRetargetingTables(Mapping->RetargetingTables, SourceSkeleton, GetAnimRetargetBasis(AnimSequence), SkinnedAsset, LOD.BoneTables, *Sequence->AnimCompactBoneTable, SequenceRootMotionMode);

			Mapping->InvGlobalRefPoseTransforms.Reserve(Mapping->NumCompactBones);
			for (uint32 CompactBoneIndex = 0; CompactBoneIndex < Mapping->NumCompactBones; ++CompactBoneIndex)
			{
				const uint32 MeshBoneIndex = LOD.BoneTables.CompactToMesh[CompactBoneIndex];
				Mapping->InvGlobalRefPoseTransforms.Emplace(Context.InvGlobalRefPoseTransforms[MeshBoneIndex]);
			}

			Sequence->AnimCompactBoneTable->ReferencingMappings.Add(Mapping.Get());

			MappingsToUpload.Add(Mapping.Get());
			TotalMappingMemory += Mapping->GetAllocatedSize();
			INC_DWORD_STAT(STAT_AnimSequenceTransformProvider_Mappings);
		}

		if ((ProxyUserData.ShouldBuildDynamicBounds() || ProviderSequence.BoundsGeneration != 0u || ProviderSequence.OppositeMirrorBoundsGeneration != 0u) && !LOD.BoundsShapeSet)
		{
			const FBoundsShapeRegistryKey ShapeKey(Mapping->SkinnedAsset, Mapping->LODIndex, Mapping->bHasSocketsInBoneMap, Mapping->MirrorSnapshotKey);
			TUniquePtr<FBoundsShapeSet>& ShapeSet = BoundsShapeRegistry.FindOrAdd(ShapeKey);
			if (!ShapeSet)
			{
				ShapeSet = MakeUnique<FBoundsShapeSet>(BuildBoundsShapeSet(*Mapping, LOD.BoneTables));
			}

			LOD.BoundsShapeSet = ShapeSet.Get();
			++ShapeSet->RefCount;
			BoundsShapeSetsToUpload.Add(LOD.BoundsShapeSet);
		}

		if (AccumulateAnimCompactBones(Mapping->RetargetingTables, Mapping->NumCompactBones, *Sequence->AnimCompactBoneTable))
		{
			AnimCompactBoneTablesToUpload.Add(Sequence->AnimCompactBoneTable);
		}

		Sequence->AnimCompactBoneTable->ReferencingMappings.Add(Mapping.Get());
		++Mapping->RefCount;
		ProxyUserData.Mappings.AddUnique(Mapping.Get());
		ProxyUserData.SequenceToMappingTable[SequenceIndex * NumLODs + LODIndex] = Mapping.Get();
	}

	ProxyUserData.Sequences[SequenceIndex] = Sequence.Get();
	ProxyUserData.SequenceMirrored[SequenceIndex] = ProviderSequence.bMirrored;

	if (ProxyUserData.BoundsQuality == EAnimSequenceBoundsQuality::PerSequence)
	{
		const uint32 BoundsLODIndex = GetBoundsLODIndex(ProxyUserData);
		if (ProxyUserData.LODs.IsValidIndex(BoundsLODIndex))
		{
			const FProxyUserData::FLOD& BoundsLOD = ProxyUserData.LODs[BoundsLODIndex];
			if (FBoundsShapeSet* ShapeSet = BoundsLOD.BoundsShapeSet)
			{
				// When the bounds LOD cannot mirror, the opposite pose is the declared pose and needs no record of its own. A pending
				// opposite fit still completes; it just has no record to write.
				const int32 NumMirrorVariants = ProxyUserData.bPoseMirroringEnabled && BoundsLOD.bHasValidMirrorData ? 2 : 1;
				for (int32 VariantIndex = 0; VariantIndex < NumMirrorVariants; ++VariantIndex)
				{
					const bool bOppositeMirror = VariantIndex == 1;
					const bool bPoseMirrored = BoundsLOD.ShouldMirror(ProviderSequence.bMirrored != bOppositeMirror);
					TArray<FSequenceBounds*>& VariantBounds = bOppositeMirror ? ProxyUserData.OppositeMirrorSequenceBounds : ProxyUserData.SequenceBounds;
					VariantBounds[SequenceIndex] = AcquirePerSequenceBounds(*Sequence, *ShapeSet, ProviderSequence, bOppositeMirror, bPoseMirrored);
				}
			}
		}
	}
}

void FAnimSequenceTransformProvider::BuildLODMirrorTables(
	FProxyUserData::FLOD& LOD,
	const USkinnedAsset* SkinnedAsset,
	const FAnimSequenceMirrorSnapshot& MirrorSnapshot,
	TConstArrayView<FTransform> ComponentRefPose) const
{
	if (!MirrorSnapshot.IsValid())
	{
		return;
	}

	const USkeleton* Skeleton = SkinnedAsset->GetSkeleton();
	const FReferenceSkeleton& MeshRefSkeleton = SkinnedAsset->GetRefSkeleton();
	const FReferenceSkeleton& SkeletonRefSkeleton = Skeleton->GetReferenceSkeleton();
	TConstArrayView<int32> MirrorBoneIndices = MirrorSnapshot.SkeletonMirrorBoneIndices;

	const uint32 NumCompactBones = LOD.BoneTables.NumCompactBones;
	LOD.CompactToMirrorCompact.SetNumUninitialized(NumCompactBones);
	LOD.ComponentSpaceRefRotations.SetNumUninitialized(NumCompactBones);

	LOD.MirrorAxis = MirrorSnapshot.MirrorAxis;
	for (uint32 CompactBoneIndex = 0; CompactBoneIndex < NumCompactBones; ++CompactBoneIndex)
	{
		const uint16 MeshBoneIndex = LOD.BoneTables.CompactToMesh[CompactBoneIndex];
		const int32 TargetBoneIndex = LOD.BoneTables.CompactToTargetSkeleton[CompactBoneIndex];
		const int32 PartnerTargetIndex = MirrorBoneIndices.IsValidIndex(TargetBoneIndex) ? MirrorBoneIndices[TargetBoneIndex] : INDEX_NONE;

		int32 PartnerMeshIndex = INDEX_NONE;
		if (SkeletonRefSkeleton.IsValidIndex(PartnerTargetIndex))
		{
			const FName PartnerBoneName = SkeletonRefSkeleton.GetBoneName(PartnerTargetIndex);
			PartnerMeshIndex = MeshRefSkeleton.FindBoneIndex(PartnerBoneName);
		}

		LOD.CompactToMirrorCompact[CompactBoneIndex] = LOD.BoneTables.MeshToCompact.IsValidIndex(PartnerMeshIndex) ? LOD.BoneTables.MeshToCompact[PartnerMeshIndex] : INVALID_BONE_INDEX;
		LOD.ComponentSpaceRefRotations[CompactBoneIndex] = FQuat4f(ComponentRefPose[MeshBoneIndex].GetRotation());
	}

	LOD.bHasValidMirrorData = !LOD.CompactToMirrorCompact.IsEmpty();
}

void FAnimSequenceTransformProvider::WriteMirrorTableData(
	TArrayView<UE::HLSL::FBoneHierarchyData> Buffer,
	const FProxyUserData::FLOD& LOD)
{
	if (!LOD.bHasValidMirrorData)
	{
		return;
	}

	const uint32 NumCompactBones = LOD.BoneTables.NumCompactBones;
	check(LOD.CompactToMirrorCompact.Num() == NumCompactBones);
	check(LOD.ComponentSpaceRefRotations.Num() == NumCompactBones);
	check(Buffer.Num() * sizeof(UE::HLSL::FBoneHierarchyData) >= (NumCompactBones + ASTP_MIRROR_DATA_WORD_COUNT(NumCompactBones)) * sizeof(uint32));

	uint32* RawData = reinterpret_cast<uint32*>(Buffer.GetData());
	const uint32 MirrorIndexOffset = NumCompactBones;
	const uint32 NumMirrorIndexWords = ASTP_MIRROR_PARTNER_WORD_COUNT(NumCompactBones);
	const uint32 ReferenceRotationOffset = MirrorIndexOffset + NumMirrorIndexWords;

	for (uint32 MirrorIndexWord = 0; MirrorIndexWord < NumMirrorIndexWords; ++MirrorIndexWord)
	{
		const uint32 BoneIndex0 = MirrorIndexWord * 2u;
		const uint32 BoneIndex1 = BoneIndex0 + 1u;
		const uint32 PartnerIndex0 = LOD.CompactToMirrorCompact[BoneIndex0];
		const uint32 PartnerIndex1 = BoneIndex1 < NumCompactBones ? LOD.CompactToMirrorCompact[BoneIndex1] : INVALID_BONE_INDEX;
		RawData[MirrorIndexOffset + MirrorIndexWord] = PartnerIndex0 | (PartnerIndex1 << 16u);
	}

	for (uint32 CompactBoneIndex = 0; CompactBoneIndex < NumCompactBones; ++CompactBoneIndex)
	{
		const FQuat4f& Rotation = LOD.ComponentSpaceRefRotations[CompactBoneIndex];
		uint32* PackedRotation = RawData + ReferenceRotationOffset + CompactBoneIndex * 2u;
		PackedRotation[0] = uint32(FFloat16(Rotation.X).Encoded) | (uint32(FFloat16(Rotation.Y).Encoded) << 16u);
		PackedRotation[1] = uint32(FFloat16(Rotation.Z).Encoded) | (uint32(FFloat16(Rotation.W).Encoded) << 16u);
	}
}

void FAnimSequenceTransformProvider::RegisterProxy(FAnimSequenceTransformProviderProxy* Proxy)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::RegisterProxy);
	TConstArrayView<FAnimSequenceTransformProviderRenderSequence> ProviderSequences = Proxy->GetSequences();
	FInstancedSkinningSceneExtensionProxy* ExtensionProxy = Proxy->GetSceneExtensionProxy();
	const USkinnedAsset* SkinnedAsset = ExtensionProxy->GetSkinnedAsset();
	const FSkeletalMeshRenderData* MeshRenderData = SkinnedAsset->GetResourceForRendering();
	const FSkeletalMeshObject* MeshObject = ExtensionProxy->GetMeshObject();
	TConstArrayView<FMatrix44f> InvGlobalRefPoseTransforms = SkinnedAsset->GetRefBasesInvMatrix();

	FProxyUserData* ProxyUserData = new FProxyUserData(Proxy);
	check(Proxy->GetNumLayers() >= 1);
	ProxyUserData->NumMeshBones = InvGlobalRefPoseTransforms.Num();

	// Nanite performs its own per-cluster LOD selection at render time and always reads LOD0
	// bone transforms. For Nanite proxies, build only LOD0 and treat MinLODLevel as 0 — evaluating
	// at any other LOD would leave bones that LOD0 needs but the active LOD doesn't process stuck
	// at stale values, causing visual artifacts.
	const bool bIsNaniteMesh = MeshObject->IsNaniteMesh();
	ProxyUserData->bIsNaniteMesh = bIsNaniteMesh;
	ProxyUserData->BoundsQuality = Proxy->GetBoundsQuality();

	// Build with the skinned asset MinLOD because the streamer doesn't guarantee a recreation of render state.
	const int32 NumLODs = bIsNaniteMesh ? 1 : MeshRenderData->LODRenderData.Num();
	const int32 MinLODIndex = bIsNaniteMesh ? 0 : SkinnedAsset->GetMinLodIdx();
	ProxyUserData->MinLODLevel = MinLODIndex;

	ProxyUserData->LODs.SetNum(NumLODs);

	ProxyUserData->GrowSlots(ProviderSequences.Num());

	const FAnimSequenceMirrorSnapshot& MirrorSnapshot = Proxy->GetMirrorSnapshot();
	const int32 MaxBonesPerGroup = UE::AnimSequenceTransformProvider::GetRuntimeMaxBonesPerGroup(ProxyUserData->RenderData->GetMeshSpaceMask() != 0);
	TArray<FTransform> ComponentRefPose;
	if (MirrorSnapshot.IsValid())
	{
		const FReferenceSkeleton& MeshRefSkeleton = SkinnedAsset->GetRefSkeleton();
		FAnimationRuntime::FillUpComponentSpaceTransforms(MeshRefSkeleton, MeshRefSkeleton.GetRefBonePose(), ComponentRefPose);
	}

	for (int32 LODIndex = MinLODIndex; LODIndex < NumLODs; ++LODIndex)
	{
		FProxyUserData::FLOD& LOD = ProxyUserData->LODs[LODIndex];
		BuildBoneTables(LOD.BoneTables, SkinnedAsset, MeshRenderData->LODRenderData[LODIndex], ExtensionProxy->GetBoneMap(), ExtensionProxy->HasSocketsInBoneMap(), MirrorSnapshot);
		ensureMsgf(LOD.BoneTables.NumCompactBones <= uint32(MaxBonesPerGroup), TEXT("AnimSequenceTransformProvider: LOD %d of '%s' evaluates %u bones; IsValidFor should have rejected it."), LODIndex, *SkinnedAsset->GetPathName(), LOD.BoneTables.NumCompactBones);
		if (MirrorSnapshot.IsValid())
		{
			BuildLODMirrorTables(LOD, SkinnedAsset, MirrorSnapshot, ComponentRefPose);
		}
		ComputeGroupParams(LOD.BoneTables.NumCompactBones, LOD.GroupSize, LOD.InstancesPerGroup, LOD.SlotsPerInstance);
	}

	const FProxyRegistrationContext RegistrationContext
	{
		.ProxyUserData = ProxyUserData,
		.ExtensionProxy = ExtensionProxy,
		.SkinnedAsset = SkinnedAsset,
		.InvGlobalRefPoseTransforms = InvGlobalRefPoseTransforms,
		.MinLODIndex = MinLODIndex,
		.NumLODs = NumLODs
	};

	for (int32 SequenceIndex = 0; SequenceIndex < ProviderSequences.Num(); ++SequenceIndex)
	{
		if (ProviderSequences[SequenceIndex].Sequence)
		{
			RegisterProxySequenceInternal(RegistrationContext, SequenceIndex, ProviderSequences[SequenceIndex]);
		}
	}

	const USkeleton* Skeleton = SkinnedAsset->GetSkeleton();
	FAnimSequenceTransformProviderRenderData& RenderData = *ProxyUserData->GetRenderData();
	const int32 NumLayers = RenderData.GetNumLayers();

	for (FProxyUserData::FLOD& LOD : ProxyUserData->LODs)
	{
		LOD.BoneMaskBufferOffsets.SetNum(NumLayers);
		for (int32 LayerIndex = 0; LayerIndex < NumLayers; LayerIndex++)
		{
			LOD.BoneMaskBufferOffsets[LayerIndex] = FProxyUserData::InvalidBoneMaskOffset;
		}
	}

	ProxyUserData->BlendProfiles.SetNum(NumLayers);

	for (int32 LayerIndex = 0; LayerIndex < NumLayers; LayerIndex++)
	{
		const FAnimSequenceTransformProviderLayer& Layer = RenderData.GetLayers()[LayerIndex].Layer;
		if (Layer.BoneMaskProfileName.IsNone())
		{
			continue;
		}

		const UBlendProfile* BlendProfile = Skeleton ? const_cast<USkeleton*>(Skeleton)->GetBlendProfile(Layer.BoneMaskProfileName) : nullptr;
		if (!BlendProfile || BlendProfile->GetMode() != EBlendProfileMode::BlendMask)
		{
			continue;
		}

		ProxyUserData->BlendProfiles[LayerIndex] = BlendProfile;

		for (int32 LODIndex = ProxyUserData->MinLODLevel; LODIndex < ProxyUserData->LODs.Num(); LODIndex++)
		{
			FProxyUserData::FLOD& LOD = ProxyUserData->LODs[LODIndex];
			if (!LOD.IsValid())
			{
				continue;
			}

			const uint32 NumCompactBones = LOD.BoneTables.NumCompactBones;
			const uint32 AllocationOffset = BoneMaskAllocator.Allocate(NumCompactBones);
			LOD.BoneMaskBufferOffsets[LayerIndex] = AllocationOffset * sizeof(float);
		}

		ProxyUserDatasToUpload.Add(ProxyUserData);
	}

	ExtensionProxy->SetUserData(ProxyUserData);

	TotalProxyMemory += ProxyUserData->GetAllocatedSize();
	INC_DWORD_STAT(STAT_AnimSequenceTransformProvider_RegisteredProxies);
}

void FAnimSequenceTransformProvider::RegisterProxySequence(FAnimSequenceTransformProviderProxy* Proxy, int32 SequenceIndex)
{
	FInstancedSkinningSceneExtensionProxy* ExtensionProxy = Proxy->GetSceneExtensionProxy();
	FProxyUserData* ProxyUserData = static_cast<FProxyUserData*>(ExtensionProxy->GetUserData());
	check(ProxyUserData);
	check(Proxy->GetSequences().IsValidIndex(SequenceIndex));

	const USkinnedAsset* SkinnedAsset = ExtensionProxy->GetSkinnedAsset();
	check(SkinnedAsset);
	const FProxyRegistrationContext Context
	{
		.ProxyUserData = ProxyUserData,
		.ExtensionProxy = ExtensionProxy,
		.SkinnedAsset = SkinnedAsset,
		.InvGlobalRefPoseTransforms = SkinnedAsset->GetRefBasesInvMatrix(),
		.MinLODIndex = static_cast<int32>(ProxyUserData->MinLODLevel),
		.NumLODs = ProxyUserData->LODs.Num()
	};
	RegisterProxySequenceInternal(Context, SequenceIndex, Proxy->GetSequences()[SequenceIndex]);
}

void FAnimSequenceTransformProvider::UnregisterProxySequence(FAnimSequenceTransformProviderProxy* Proxy, int32 SequenceIndex)
{
	FInstancedSkinningSceneExtensionProxy* ExtensionProxy = Proxy->GetSceneExtensionProxy();
	FProxyUserData* ProxyUserData = static_cast<FProxyUserData*>(ExtensionProxy->GetUserData());
	check(ProxyUserData);
	DetachBoundsReadbacks(*ProxyUserData, SequenceIndex);
	UnregisterProxySequenceInternal(*ProxyUserData, SequenceIndex, ProxyUserData->LODs.Num());
}

void FAnimSequenceTransformProvider::DetachBoundsReadbacks(const FProxyUserData& ProxyUserData, int32 SequenceIndex)
{
	const bool bDetachProxy = SequenceIndex == INDEX_NONE;
	for (FBoundsReadback& Readback : BoundsReadbacks)
	{
		for (FBoundsDispatchRequest& Request : Readback.Requests)
		{
			if (Request.ProxyUserData != &ProxyUserData || (!bDetachProxy && Request.SlotIndex != static_cast<uint32>(SequenceIndex)))
			{
				continue;
			}

			// A null instance makes PollBoundsReadbacks drop the result; the fit pass generation is already stale.
			if (bDetachProxy)
			{
				Request.ProxyUserData = nullptr;
			}

			Request.Mapping = nullptr;
			Request.Sequence = nullptr;
			Request.SequenceBounds = nullptr;
			Request.BoundsShapeSet = nullptr;
			Request.Instance = nullptr;
		}
	}
}

void FAnimSequenceTransformProvider::UnregisterProxySequenceInternal(
	FProxyUserData& ProxyUserData,
	int32 SequenceIndex,
	int32 NumLODs)
{
	check(ProxyUserData.Sequences.IsValidIndex(SequenceIndex));
	FSequence* Sequence = ProxyUserData.Sequences[SequenceIndex];
	FSequenceBounds* SequenceBounds = ProxyUserData.SequenceBounds.IsValidIndex(SequenceIndex) ? ProxyUserData.SequenceBounds[SequenceIndex] : nullptr;
	FSequenceBounds* OppositeMirrorBounds = ProxyUserData.OppositeMirrorSequenceBounds.IsValidIndex(SequenceIndex) ? ProxyUserData.OppositeMirrorSequenceBounds[SequenceIndex] : nullptr;
	ProxyUserData.ResetBoundsFit(SequenceIndex, 0u);

	if (ProxyUserData.bPoseMirroringEnabled)
	{
		const bool bOppositeMirror = true;
		ProxyUserData.ResetBoundsFit(SequenceIndex, 0u, bOppositeMirror);
	}

	if (!Sequence)
	{
		return;
	}

	ProxyUserData.Sequences[SequenceIndex] = nullptr;

	if (ProxyUserData.SequenceMirrored.IsValidIndex(SequenceIndex))
	{
		ProxyUserData.SequenceMirrored[SequenceIndex] = false;
	}

	if (ProxyUserData.SequenceBounds.IsValidIndex(SequenceIndex))
	{
		ProxyUserData.SequenceBounds[SequenceIndex] = nullptr;
	}

	if (ProxyUserData.OppositeMirrorSequenceBounds.IsValidIndex(SequenceIndex))
	{
		ProxyUserData.OppositeMirrorSequenceBounds[SequenceIndex] = nullptr;
	}

	if (SequenceBounds)
	{
		ReleasePerSequenceBounds(*SequenceBounds);
	}

	if (OppositeMirrorBounds)
	{
		ReleasePerSequenceBounds(*OppositeMirrorBounds);
	}

	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		const int32 MappingIndex = SequenceIndex * NumLODs + LODIndex;
		check(ProxyUserData.SequenceToMappingTable.IsValidIndex(MappingIndex));
		FMapping* Mapping = ProxyUserData.SequenceToMappingTable[MappingIndex];
		ProxyUserData.SequenceToMappingTable[MappingIndex] = nullptr;
		if (!Mapping)
		{
			continue;
		}

		check(Mapping->RefCount > 0);
		--Mapping->RefCount;
		if (Mapping->RefCount == 0)
		{
			if (Mapping->MappingTransformBufferAllocation.IsValid())
			{
				SequenceTransformAllocator.Free(Mapping->MappingTransformBufferAllocation.Offset, Mapping->MappingTransformBufferAllocation.Count);
				Mapping->MappingTransformBufferAllocation = {};
				Mapping->InvGlobalRefPoseTransformBufferOffset = 0;
			}

			if (Mapping->RetargetingDataBufferAllocation.IsValid())
			{
				RetargetingDataAllocator.Free(Mapping->RetargetingDataBufferAllocation.Offset, Mapping->RetargetingDataBufferAllocation.Count);
				Mapping->RetargetingDataBufferAllocation = {};
			}

			if (Mapping->RetargetingTables.AnimCompactBoneTable)
			{
				const_cast<FAnimCompactBoneTable*>(Mapping->RetargetingTables.AnimCompactBoneTable)->ReferencingMappings.Remove(Mapping);
			}

			ProxyUserData.Mappings.Remove(Mapping);
			TotalMappingMemory -= Mapping->GetAllocatedSize();
			MappingsToUpload.Remove(Mapping);
			MappingRegistry.Remove(FMappingRegistryKey(Mapping->SourceSkeleton, Mapping->SkinnedAsset, Mapping->LODIndex, Mapping->RootMotionMode, Mapping->bHasSocketsInBoneMap, Mapping->RetargetSourceName, Mapping->MirrorSnapshotKey));

			DEC_DWORD_STAT(STAT_AnimSequenceTransformProvider_Mappings);
		}
	}

	FAnimCompactBoneTable* AnimCompactBoneTable = Sequence->AnimCompactBoneTable;
	const USkeleton* Skeleton = Sequence->Skeleton;

	check(Sequence->RefCount > 0);
	--Sequence->RefCount;
	if (Sequence->RefCount == 0)
	{
		if (Sequence->BufferAllocation.IsValid())
		{
			SequenceTransformAllocator.Free(Sequence->BufferAllocation.Offset, Sequence->BufferAllocation.Count);
			Sequence->BufferAllocation = {};
		}

		if (AnimCompactBoneTable)
		{
			AnimCompactBoneTable->ReferencingSequences.Remove(Sequence);
		}

		TotalSequenceMemory -= Sequence->GetAllocatedSize();
		SequencesToUpload.Remove(Sequence);
		SequenceRegistry.Remove(Sequence->RegistryKey);
		DEC_DWORD_STAT(STAT_AnimSequenceTransformProvider_Sequences);
	}

	if (AnimCompactBoneTable)
	{
		check(AnimCompactBoneTable->RefCount > 0);
		if (--AnimCompactBoneTable->RefCount == 0)
		{
			AnimCompactBoneTablesToUpload.Remove(AnimCompactBoneTable);
			AnimCompactBoneTableRegistry.Remove(Skeleton);
		}
	}
}

void FAnimSequenceTransformProvider::UnregisterProxy(FAnimSequenceTransformProviderProxy* Proxy)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::UnregisterProxy);
	FInstancedSkinningSceneExtensionProxy* ExtensionProxy = Proxy->GetSceneExtensionProxy();

	FProxyUserData* ProxyUserData = static_cast<FProxyUserData*>(ExtensionProxy->GetUserData());
	check(ProxyUserData);
	ExtensionProxy->SetUserData(nullptr);
	DetachBoundsReadbacks(*ProxyUserData, INDEX_NONE);

	TotalProxyMemory -= ProxyUserData->GetAllocatedSize();
	DEC_DWORD_STAT(STAT_AnimSequenceTransformProvider_RegisteredProxies);

	for (FProxyUserData::FLOD& LOD : ProxyUserData->LODs)
	{
		for (int32 LayerIndex = 0; LayerIndex < LOD.BoneMaskBufferOffsets.Num(); LayerIndex++)
		{
			if (LOD.BoneMaskBufferOffsets[LayerIndex] != FProxyUserData::InvalidBoneMaskOffset)
			{
				BoneMaskAllocator.Free(LOD.BoneMaskBufferOffsets[LayerIndex] / sizeof(float), LOD.BoneTables.NumCompactBones);
			}
		}
	}

	for (FProxyUserData::FLOD& LOD : ProxyUserData->LODs)
	{
		if (LOD.BoneMapBufferAllocation.IsValid())
		{
			BoneHierarchyAllocator.Free(LOD.BoneMapBufferAllocation.Offset, LOD.BoneMapBufferAllocation.Count);
			LOD.BoneMapBufferAllocation = {};
		}
	}

	const int32 NumLODs = ProxyUserData->LODs.Num();
	for (int32 SequenceIndex = 0; SequenceIndex < ProxyUserData->Sequences.Num(); ++SequenceIndex)
	{
		UnregisterProxySequenceInternal(*ProxyUserData, SequenceIndex, NumLODs);
	}

	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FBoundsShapeSet* ShapeSet = ProxyUserData->LODs[LODIndex].BoundsShapeSet;
		if (!ShapeSet)
		{
			continue;
		}

		ProxyUserData->LODs[LODIndex].BoundsShapeSet = nullptr;
		check(ShapeSet->RefCount > 0);
		if (--ShapeSet->RefCount == 0)
		{
			const FBoundsShapeRegistryKey ShapeKey(ExtensionProxy->GetSkinnedAsset(), LODIndex, ExtensionProxy->HasSocketsInBoneMap(), ProxyUserData->MirrorSnapshotKey);
			ReleaseBoundsShapeSpans(*ShapeSet, ShapeKey);
		}
	}

	ProxyUserDatasToUpload.Remove(ProxyUserData);
	
	delete ProxyUserData;
}

template <typename T>
FRDGBuffer* CreateByteAddressBuffer(FRDGBuilder& GraphBuilder, uint32 MaxNumElements, const TCHAR* Name)
{
	if (MaxNumElements > 0)
	{
		FRDGBuffer* Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateByteAddressDesc(MaxNumElements * sizeof(T)), Name);
		GraphBuilder.ConvertToExternalBuffer(Buffer);
		return Buffer;
	}
	return nullptr;
}

template <typename T>
TArrayView<T> Lock(FRHICommandList& RHICmdList, FRDGBuffer* Buffer)
{
	if (Buffer)
	{
		return TArrayView<T>(reinterpret_cast<T*>(RHICmdList.LockBuffer(Buffer->GetRHIUnchecked(), 0, Buffer->Desc.GetSize(), RLM_WriteOnly)), Buffer->Desc.GetSize() / sizeof(T));
	}
	return {};
}

void Unlock(FRHICommandList& RHICmdList, FRDGBuffer* Buffer)
{
	if (Buffer)
	{
		RHICmdList.UnlockBuffer(Buffer->GetRHIUnchecked());
	}
}

struct FAnimSequenceTransformProvider::FTrackUpdateRequest
{
	uint8 bNeedsCurrent : 1;
	uint8 UpdateMode    : 7;

	void SetUpdateMode(EPreviousBoneTransformUpdateMode InUpdateMode)
	{
		UpdateMode = static_cast<uint8>(InUpdateMode);
	}

	EPreviousBoneTransformUpdateMode GetUpdateMode() const
	{
		return static_cast<EPreviousBoneTransformUpdateMode>(UpdateMode);
	}
};

struct FAnimSequenceTransformProvider::FDispatchGroupKey
{
	uint32 NumCompactBones  = 0;
	uint32 NumLayers        = 0;
	uint32 MeshSpaceMask    = 0;
	uint32 LayerModeMask    = 0;
	bool bDynamicBounds     = false;
	bool bHasPoseMirroring = false;

	friend bool operator==(const FDispatchGroupKey& A, const FDispatchGroupKey& B)
	{
		return A.NumCompactBones == B.NumCompactBones && A.NumLayers == B.NumLayers
			&& A.MeshSpaceMask == B.MeshSpaceMask && A.LayerModeMask == B.LayerModeMask
			&& A.bDynamicBounds == B.bDynamicBounds && A.bHasPoseMirroring == B.bHasPoseMirroring;
	}

	friend uint32 GetTypeHash(const FDispatchGroupKey& Key)
	{
		uint32 Hash = GetTypeHash(Key.NumCompactBones);
		Hash = HashCombine(Hash, GetTypeHash(Key.NumLayers));
		Hash = HashCombine(Hash, GetTypeHash(Key.MeshSpaceMask));
		Hash = HashCombine(Hash, GetTypeHash(Key.LayerModeMask));
		Hash = HashCombine(Hash, GetTypeHash(Key.bDynamicBounds));
		Hash = HashCombine(Hash, GetTypeHash(Key.bHasPoseMirroring));
		return Hash;
	}
};

struct FAnimSequenceTransformProvider::FDispatchGroup
{
	uint32 GroupSize                      = 0;
	uint32 InstancesPerGroup              = 1;
	uint32 SlotsPerInstance               = 0;
	uint32 NumCompactBones                = 0;
	uint32 NumLayers                      = 0;
	uint32 MeshSpaceMask                  = 0;
	uint32 LayerModeMask                  = 0;
	bool bDynamicBounds                   = false;
	bool bHasPoseMirroring              = false;

	uint32 NumHeaders                     = 0;
	uint32 NumSamples                     = 0;
	uint32 HeaderBaseOffset               = 0;
	uint32 SampleBaseOffset               = 0;
	uint32 NextHeaderWriteIndex           = 0;
	uint32 NextSampleWriteIndex           = 0;
};

void FAnimSequenceTransformProvider::UploadSequences(FRDGScatterUploader& ScatterUploader, uint32 NumTotalFramesRequested)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::UploadSequences);

	for (const FMapping* Mapping : MappingsToUpload)
	{
		TArrayView<FVector4f> DstFloat4s = ScatterUploader.Add_GetRef<FVector4f>(Mapping->MappingTransformBufferAllocation.Offset, Mapping->MappingTransformBufferAllocation.Count);

		for (uint32 CompactBoneIndex = 0; CompactBoneIndex < Mapping->NumCompactBones; ++CompactBoneIndex)
		{
			FBoneTransformWithUniformScale InvRefPose;
			InvRefPose.SetTransform(Mapping->InvGlobalRefPoseTransforms[CompactBoneIndex]);
			WriteBoneTransform(DstFloat4s, CompactBoneIndex, InvRefPose);

			const uint32 RetargetTransformIndex = Mapping->NumCompactBones + CompactBoneIndex * (Mapping->RetargetingTables.bRequiresRefPoseRetarget ? 2 : 1);
			FBoneTransformWithUniformScale RetargetTransform;
			RetargetTransform.SetTransform(Mapping->RetargetingTables.Transform[CompactBoneIndex]);
			WriteBoneTransform(DstFloat4s, RetargetTransformIndex, RetargetTransform);

			if (Mapping->RetargetingTables.bRequiresRefPoseRetarget)
			{
				const FQuat4f& Q0 = Mapping->RetargetingTables.RefPoseRetargetQuats[CompactBoneIndex].Get<0>();
				const FQuat4f& Q1 = Mapping->RetargetingTables.RefPoseRetargetQuats[CompactBoneIndex].Get<1>();

				FBoneTransformWithUniformScale RefPoseTransform;
				RefPoseTransform.Rotation[0] = Q0.X;
				RefPoseTransform.Rotation[1] = Q0.Y;
				RefPoseTransform.Rotation[2] = Q0.Z;
				RefPoseTransform.Rotation[3] = Q0.W;
				RefPoseTransform.Translation[0] = Q1.X;
				RefPoseTransform.Translation[1] = Q1.Y;
				RefPoseTransform.Translation[2] = Q1.Z;
				RefPoseTransform.Scale = Q1.W;
				WriteBoneTransform(DstFloat4s, RetargetTransformIndex + 1, RefPoseTransform);
			}
		}
	}

	BoneTrackArray TrackToBoneIndexMap;
	FMemMark Mark(FMemStack::Get());
	TArray<FTransform, TMemStackAllocator<>> AnimLocalPoses;
	uint32 NumSequenceFrameUploads = 0;
	int32 SequenceIndex = 0;
	int32 NumActiveSequences = 0;

	const int32 UploadBudget = FMath::Max(0, CVarAnimSequenceTransformProviderUploadBudget.GetValueOnRenderThread() - (int32)NumTotalFramesRequested);

	for (const FSequence* Sequence : SequencesToUpload)
	{
		if (Sequence->NumFramesUploaded > 0 || Sequence->bBoundsUploadDemand)
		{
			NumActiveSequences++;
		}
	}

	const int32 UploadBudgetDivisor = FMath::Max(1, NumActiveSequences);
	const int32 FramesPerSequence   = UploadBudget / UploadBudgetDivisor;
	int32 NumFramesLeftover         = UploadBudget % UploadBudgetDivisor;

	TArray<FSequence*> CompletedSequences;

	for (FSequence* SequencePtr : SequencesToUpload)
	{
		FSequence& Sequence = *SequencePtr;
		const bool bHasUploadDemand = Sequence.bPlaybackDemand || Sequence.bBoundsUploadDemand;

		if (!bHasUploadDemand && Sequence.NextFrameToUpload >= Sequence.NumFrames && Sequence.NumFramesRequested == 0)
		{
			// Skipping the body also skips the retirement check below, so retire here instead.
			if (Sequence.NumFramesUploaded == Sequence.NumFrames)
			{
				CompletedSequences.Add(SequencePtr);
			}
			continue;
		}

		// Budget-limited progressive upload. Only for sequences that have been touched by at least one track or need bounds.
		if (Sequence.NumFramesUploaded > 0 || Sequence.bBoundsUploadDemand)
		{
			int32 NumBudgetFramesToUpload = FramesPerSequence + (NumFramesLeftover > 0 ? 1 : 0);
			NumFramesLeftover = FMath::Max(NumFramesLeftover - 1, 0);

			while (Sequence.NextFrameToUpload < Sequence.NumFrames && NumBudgetFramesToUpload > 0)
			{
				const int32 FrameStep = 1u << Sequence.TargetSampleRateLevel;

				if (Sequence.FramesUploaded[Sequence.NextFrameToUpload] || Sequence.FramesRequested[Sequence.NextFrameToUpload])
				{
					Sequence.NextFrameToUpload += FrameStep;
					continue;
				}

				Sequence.FramesRequested[Sequence.NextFrameToUpload] = true;
				Sequence.NumFramesRequested++;
				Sequence.NextFrameToUpload += FrameStep;
				NumBudgetFramesToUpload--;
			}
		}

		if (bHasUploadDemand && Sequence.NextFrameToUpload >= Sequence.NumFrames && Sequence.TargetSampleRateLevel > 0)
		{
			Sequence.TargetSampleRateLevel--;
			Sequence.CurrentSampleRateLevel--;
			Sequence.NextFrameToUpload = 1u << Sequence.TargetSampleRateLevel;
		}

		if (Sequence.NumFramesRequested > 0)
		{
			const UAnimSequence* AnimSequence = Sequence.Sequence;
			UAnimSequence::FScopedCompressedAnimSequence CompressedAnimSequence = AnimSequence->GetCompressedData();
			const FCompressedAnimSequence& PlatformCompressedData = CompressedAnimSequence.Get();

			const TArray<FTransform>& AnimRefLocalPoses = AnimSequence->GetSkeleton()->GetRefLocalPoses();
			const TConstArrayView<FTransform> AuthoredOnRefSkeleton = GetAnimRetargetBasis(AnimSequence);
			check(Sequence.NumAnimBones <= (uint16)AnimRefLocalPoses.Num());
			check(AuthoredOnRefSkeleton.Num() == AnimRefLocalPoses.Num());

			const int32 NumTracks = PlatformCompressedData.CompressedTrackToSkeletonMapTable.Num();
			TrackToBoneIndexMap.Reset(NumTracks);

			for (int32 TrackIndex = 0; TrackIndex < NumTracks; ++TrackIndex)
			{
				const uint16 BoneIndex = PlatformCompressedData.GetSkeletonIndexFromTrackIndex(TrackIndex);

				if (BoneIndex < (uint16)AnimRefLocalPoses.Num())
				{
					TrackToBoneIndexMap.Add(BoneTrackPair(BoneIndex, TrackIndex));
				}
			}

			FAnimSequenceDecompressionContext DecompressionContext(
				  Sequence.SampleRate
				, Sequence.NumFrames
				, AnimSequence->Interpolation
				, AnimSequence->GetRetargetTransformsSourceName()
				, *PlatformCompressedData.CompressedDataStructure
				, AnimRefLocalPoses
				, PlatformCompressedData.CompressedTrackToSkeletonMapTable
				, AnimSequence->GetSkeleton()
				, AnimSequence->IsValidAdditive()
				, AnimSequence->GetAdditiveAnimType()
			);

			AnimLocalPoses.Reset(AuthoredOnRefSkeleton.Num());
			AnimLocalPoses.Append(AuthoredOnRefSkeleton);

			for (TConstSetBitIterator<> BitIt(Sequence.FramesRequested); BitIt; ++BitIt)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::DecompressPose);
				const int32 FrameIndex = BitIt.GetIndex();

				const double SeekTime = Sequence.SampleRate.AsSeconds(FFrameTime(FrameIndex));
				DecompressionContext.Seek(SeekTime);

				if (PlatformCompressedData.BoneCompressionCodec)
				{
					TArrayView<FTransform> AnimLocalPosesView(AnimLocalPoses);
					PlatformCompressedData.BoneCompressionCodec->DecompressPose(DecompressionContext, TrackToBoneIndexMap, TrackToBoneIndexMap, TrackToBoneIndexMap, AnimLocalPosesView);
				}

				const uint32 Float4sPerBone = GetFloat4sPerBone();
				const uint32 FrameFloat4Offset = Sequence.BufferAllocation.Offset + Sequence.GetNumAnimCompactBones() * FrameIndex * Float4sPerBone;
				TArrayView<FVector4f> DstFloat4s = ScatterUploader.Add_GetRef<FVector4f>(FrameFloat4Offset, Sequence.GetNumAnimCompactBones() * Float4sPerBone);

				for (uint16 AnimCompactBoneIndex = 0; AnimCompactBoneIndex < Sequence.GetNumAnimCompactBones(); ++AnimCompactBoneIndex)
				{
					const uint16 AnimBoneIndex = Sequence.AnimCompactBoneTable->AnimCompactToAnimBone[AnimCompactBoneIndex];
					FBoneTransformWithUniformScale Transform;
					Transform.SetTransform(FTransform3f(AnimLocalPoses[AnimBoneIndex]));
					WriteBoneTransform(DstFloat4s, AnimCompactBoneIndex, Transform);
				}

				Sequence.NumFramesUploaded++;
				Sequence.FramesUploaded[FrameIndex] = true;
				Sequence.FramesRequested[FrameIndex] = false;
				NumSequenceFrameUploads++;
			}

			Sequence.NumFramesRequested = 0;
		}

		if (Sequence.NumFramesUploaded == Sequence.NumFrames)
		{
			CompletedSequences.Add(SequencePtr);
		}
	}

	for (FSequence* Completed : CompletedSequences)
	{
		// Every frame is resident, so sample at full rate. The ladder only marks a level resident once the next one starts,
		// so it never marks level 0 itself.
		Completed->CurrentSampleRateLevel = 0;
		Completed->TargetSampleRateLevel = 0;
		SequencesToUpload.Remove(Completed);
	}

	INC_DWORD_STAT_BY(STAT_AnimSequenceTransformProvider_SequenceFrameUploads, NumSequenceFrameUploads);
}

void FAnimSequenceTransformProvider::UploadBlockHeaders(
	FRHICommandList& RHICmdList,
	TConstArrayView<FSkinningTransformProvider::FProviderIndirection> Indirections,
	TConstArrayView<FSkinningSceneExtensionProxy*> Proxies,
	uint32& NumTotalFramesRequested,
	uint32& NumTotalSequenceTransforms,
	TConstArrayView<FTrackUpdateRequest> TrackUpdateRequests,
	FRDGBuffer* LayerHeaderBuffer,
	FRDGBuffer* SamplePoseBuffer,
	FRDGBuffer* BoundsHeaderDataBuffer,
	FRDGBuffer* BoundsSequenceReferenceBuffer,
	uint32 NumTotalEntries,
	uint32 NumTotalSamples,
	uint32 BoundsSequenceReferenceCount,
	uint32 NumPerPoseBounds,
	TMap<FDispatchGroupKey, FDispatchGroup>& DispatchGroups)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::UploadBlockHeaders);

	UE::HLSL::FEvaluateLayerHeader* HeaderUpload = reinterpret_cast<UE::HLSL::FEvaluateLayerHeader*>(
		RHICmdList.LockBuffer(LayerHeaderBuffer->GetRHIUnchecked(), 0, NumTotalEntries * sizeof(UE::HLSL::FEvaluateLayerHeader), RLM_WriteOnly));

	UE::HLSL::FSamplePoseData* SampleUpload = reinterpret_cast<UE::HLSL::FSamplePoseData*>(
		RHICmdList.LockBuffer(SamplePoseBuffer->GetRHIUnchecked(), 0, NumTotalSamples * sizeof(UE::HLSL::FSamplePoseData), RLM_WriteOnly));

	UE::HLSL::FBoundsHeaderData* BoundsHeaderUpload = (BoundsHeaderDataBuffer && NumPerPoseBounds > 0) ? reinterpret_cast<UE::HLSL::FBoundsHeaderData*>(
		RHICmdList.LockBuffer(BoundsHeaderDataBuffer->GetRHIUnchecked(), 0, NumTotalEntries * sizeof(UE::HLSL::FBoundsHeaderData), RLM_WriteOnly)) : nullptr;

	UE::HLSL::FBoundsSequenceReference* BoundsSequenceReferenceUpload = (BoundsSequenceReferenceBuffer && BoundsSequenceReferenceCount > 0) ? reinterpret_cast<UE::HLSL::FBoundsSequenceReference*>(
		RHICmdList.LockBuffer(BoundsSequenceReferenceBuffer->GetRHIUnchecked(), 0, BoundsSequenceReferenceCount * sizeof(UE::HLSL::FBoundsSequenceReference), RLM_WriteOnly)) : nullptr;

	if (BoundsSequenceReferenceUpload)
	{
		for (uint32 EntryIndex = 0; EntryIndex < BoundsSequenceReferenceCount; ++EntryIndex)
		{
			BoundsSequenceReferenceUpload[EntryIndex] = UE::HLSL::FBoundsSequenceReference{0u, 0u, 0u, 0u};
		}
	}

	const auto BuildSequenceReference = [](auto DualMirrorBoundsTag, const FProxyUserData& ProxyUserData, const FAnimSequenceTransformProviderRenderData& RenderData, int32 TrackIndex, TConstArrayView<FAnimSequenceTrackEvaluation> Evaluations, UE::HLSL::FBoundsSequenceReference& OutReference)
	{
		constexpr bool bDualMirrorBounds = decltype(DualMirrorBoundsTag)::Value;
		OutReference = {};

		const bool bPoseMirrored = Evaluations[0].bPoseMirrored;
		if constexpr (!bDualMirrorBounds)
		{
			if (bPoseMirrored)
			{
				OutReference.NumReferences = ASTP_BOUNDS_SEQUENCE_REFERENCES_INVALID;
				return;
			}
		}

		const auto AddSequence = [&](uint32 SlotIndex)
		{
			check(ProxyUserData.SequenceBounds.IsValidIndex(SlotIndex));

			// A released slot has no bounds record and falls back to conservative bounds.
			const FSequenceBounds* SequenceBounds = nullptr;
			if constexpr (bDualMirrorBounds)
			{
				SequenceBounds = UE::AnimSequenceTransformProvider::SelectMirrorBoundsVariant<FSequenceBounds>(
					ProxyUserData.SequenceBounds, ProxyUserData.OppositeMirrorSequenceBounds, SlotIndex, bPoseMirrored);
			}
			else
			{
				SequenceBounds = ProxyUserData.SequenceBounds[SlotIndex];
			}
			if (!SequenceBounds || !SequenceBounds->Allocation.IsValid())
			{
				OutReference.NumReferences = ASTP_BOUNDS_SEQUENCE_REFERENCES_INVALID;
				return false;
			}

			// References are packed into 16 bits with 0xFFFF reserved, so an out-of-range record cannot be addressed.
			const uint32 BoundsOffset = SequenceBounds->Allocation.Offset;
			if (BoundsOffset >= ASTP_BOUNDS_SEQUENCE_REFERENCES_INVALID)
			{
				OutReference.NumReferences = ASTP_BOUNDS_SEQUENCE_REFERENCES_INVALID;
				return false;
			}

			for (uint32 Existing = 0; Existing < OutReference.NumReferences; ++Existing)
			{
				if (GetBoundsSequenceReferenceIndex(OutReference, Existing) == BoundsOffset)
				{
					return true;
				}
			}

			if (OutReference.NumReferences == ASTP_BOUNDS_MAX_SEQUENCE_REFERENCES)
			{
				OutReference.NumReferences = ASTP_BOUNDS_SEQUENCE_REFERENCES_INVALID;
				return false;
			}

			SetBoundsSequenceReferenceIndex(OutReference, OutReference.NumReferences++, BoundsOffset);
			return true;
		};

		const auto AddPackedData = [&](const FAnimSequenceTrackPackedData& PackedData)
		{
			if (PackedData.IsBlendSpace())
			{
				for (uint32 SampleIndex = 0; SampleIndex < PackedData.GetNumSamples(); ++SampleIndex)
				{
					if (!AddSequence(PackedData.GetSampleSequenceIndex(SampleIndex)))
					{
						return false;
					}
				}

				return true;
			}

			return AddSequence(PackedData.GetSequenceIndex());
		};

		for (int32 LayerIndex = 0; LayerIndex < RenderData.GetNumLayers(); ++LayerIndex)
		{
			if (!RenderData.IsTrackActive(TrackIndex, LayerIndex))
			{
				continue;
			}

			const FAnimSequenceTransformProviderRenderLayer& Layer = RenderData.GetLayers()[LayerIndex];
			if (Layer.Layer.BlendMode == EAnimSequenceTransformProviderLayerBlendMode::Additive)
			{
				OutReference.NumReferences = ASTP_BOUNDS_SEQUENCE_REFERENCES_INVALID;
				return;
			}

			const FAnimSequenceTrackEvaluation& Evaluation = Evaluations[LayerIndex];
			for (int32 RequestIndex = 0; RequestIndex < Evaluation.NumRequests; ++RequestIndex)
			{
				if (!AddPackedData(*Evaluation.Requests[RequestIndex]))
				{
					return;
				}
			}
		}
	};

	uint32 NumActiveTracks = 0;
	uint32 NumCurrentTransformUpdates = 0;
	uint32 NumPreviousTransformUpdates = 0;

	struct FWriteSamplesResult
	{
		uint32 NumSamples = 0;
		uint32 InvGlobalRefPoseTransformBufferOffset = 0;
	};

	const auto WriteSamples = [&](
		const FProxyUserData& ProxyUserData,
		const FAnimSequenceTrackPackedData& PackedData,
		double TimePosition,
		uint32 LODIndex,
		FDispatchGroup& Group) -> FWriteSamplesResult
	{
		FWriteSamplesResult Result;

		if (PackedData.IsBlendSpace())
		{
			Result.NumSamples = PackedData.GetNumSamples();

			if (Result.NumSamples == 0)
			{
				return Result;
			}

			for (uint32 SampleIndex = 0; SampleIndex < Result.NumSamples; SampleIndex++)
			{
				if (!ProxyUserData.TryGetSequence(PackedData.GetSampleSequenceIndex(SampleIndex)))
				{
					Result.NumSamples = 0;
					return Result;
				}
			}

			const float CycleLength = UE::AnimSequenceTrack::GetBlendSpaceCycleLength(PackedData, [&ProxyUserData](uint16 SequenceIndex)
			{
				return ProxyUserData.GetSequence(SequenceIndex).PlayLength;
			});

			for (uint32 SampleIndex = 0; SampleIndex < Result.NumSamples; SampleIndex++)
			{
				const uint16 SequenceIndex = PackedData.GetSampleSequenceIndex(SampleIndex);
				const double SampleTime = UE::AnimSequenceTrack::GetBlendSpaceSampleTime(PackedData, TimePosition, CycleLength, ProxyUserData.GetSequence(SequenceIndex).PlayLength);
				const FTrackData TrackData = ProxyUserData.GetTrackDataForSequence(SequenceIndex, SampleTime, LODIndex, PackedData.GetLoopMode());
				const bool bMirrored = ProxyUserData.SequenceMirrored.IsValidIndex(SequenceIndex)
					&& ProxyUserData.SequenceMirrored[SequenceIndex];

				int32 KeyIndex0, KeyIndex1;
				float Alpha;
				TrackData.Sequence.GetKeyIndicesFromTime(KeyIndex0, KeyIndex1, Alpha, TrackData.Position, TrackData.LoopMode);
				TrackData.Sequence.RequestFrame(KeyIndex0, NumTotalFramesRequested, NumTotalSequenceTransforms);
				TrackData.Sequence.RequestFrame(KeyIndex1, NumTotalFramesRequested, NumTotalSequenceTransforms);

				UE::HLSL::FSamplePoseData& Sample = SampleUpload[Group.SampleBaseOffset + Group.NextSampleWriteIndex++];
				Sample.Alpha                            = Alpha;
				Sample.KeyIndex0                        = KeyIndex0;
				Sample.KeyIndex1                        = KeyIndex1;
				Sample.SequenceTransformBufferOffset    = TrackData.Sequence.BufferAllocation.Offset;
				Sample.RetargetingTransformBufferOffset = TrackData.Mapping.RetargetingTransformBufferOffset;
				Sample.RetargetingDataBufferOffset      = TrackData.Mapping.RetargetingDataBufferAllocation.Offset * sizeof(UE::HLSL::FBoneRetargetingData);
				SetSampleNumAnimBonesAndMirrored(Sample, TrackData.NumAnimCompactBones, bMirrored);

				Sample.Weight                           = PackedData.GetSampleWeight(SampleIndex).GetFloat();

				if (SampleIndex == 0)
				{
					Result.InvGlobalRefPoseTransformBufferOffset = TrackData.Mapping.InvGlobalRefPoseTransformBufferOffset;
				}
			}
		}
		else
		{
			const uint16 SequenceIndex = static_cast<uint16>(PackedData.GetSequenceIndex());
			if (!ProxyUserData.TryGetSequence(SequenceIndex))
			{
				return Result;
			}

			const FTrackData TrackData = ProxyUserData.GetTrackDataForSequence(SequenceIndex, TimePosition, LODIndex, PackedData.GetLoopMode());
			const bool bMirrored = ProxyUserData.SequenceMirrored.IsValidIndex(SequenceIndex) && ProxyUserData.SequenceMirrored[SequenceIndex];

			int32 KeyIndex0, KeyIndex1;
			float Alpha;
			TrackData.Sequence.GetKeyIndicesFromTime(KeyIndex0, KeyIndex1, Alpha, TrackData.Position, TrackData.LoopMode);
			TrackData.Sequence.RequestFrame(KeyIndex0, NumTotalFramesRequested, NumTotalSequenceTransforms);
			TrackData.Sequence.RequestFrame(KeyIndex1, NumTotalFramesRequested, NumTotalSequenceTransforms);

			UE::HLSL::FSamplePoseData& Sample = SampleUpload[Group.SampleBaseOffset + Group.NextSampleWriteIndex++];
			Sample.Alpha                            = Alpha;
			Sample.KeyIndex0                        = KeyIndex0;
			Sample.KeyIndex1                        = KeyIndex1;
			Sample.SequenceTransformBufferOffset    = TrackData.Sequence.BufferAllocation.Offset;
			Sample.RetargetingTransformBufferOffset = TrackData.Mapping.RetargetingTransformBufferOffset;
			Sample.RetargetingDataBufferOffset      = TrackData.Mapping.RetargetingDataBufferAllocation.Offset * sizeof(UE::HLSL::FBoneRetargetingData);
			SetSampleNumAnimBonesAndMirrored(Sample, TrackData.NumAnimCompactBones, bMirrored);
			Sample.Weight                           = 1.0f;

			Result.NumSamples = 1;
			Result.InvGlobalRefPoseTransformBufferOffset = TrackData.Mapping.InvGlobalRefPoseTransformBufferOffset;
		}

		return Result;
	};

	const auto WriteTrackLayers = [&](
		auto DualMirrorBoundsTag,
		const FProxyUserData& ProxyUserData,
		const FProxyUserData::FLOD& LOD,
		FAnimSequenceTransformProviderRenderData& RenderData,
		TConstArrayView<uint32> BoneMaskOffsets,
		FDispatchGroup& Group,
		int32 LODIndex,
		int32 TrackIndex,
		uint32 DstOffset1,
		uint32 DstOffset2,
		bool bPrevious)
	{
		const uint32 BoneMapOffset = LOD.BoneMapBufferOffset * sizeof(uint32);

		TArray<FAnimSequenceTrackEvaluation, TInlineAllocator<4>> Evaluations;
		Evaluations.SetNum(RenderData.GetNumLayers());
		for (int32 LayerIndex = 0; LayerIndex < RenderData.GetNumLayers(); LayerIndex++)
		{
			if (RenderData.IsTrackActive(TrackIndex, LayerIndex))
			{
				Evaluations[LayerIndex] = RenderData.EvaluateTrack(TrackIndex, LayerIndex, bPrevious);
			}
		}

		if (!bPrevious && BoundsSequenceReferenceUpload && static_cast<uint32>(TrackIndex) < ProxyUserData.PerSequenceBounds.Count)
		{
			const uint32 BoundsReferenceIndex = ProxyUserData.PerSequenceBounds.BaseOffset + static_cast<uint32>(TrackIndex);
			BuildSequenceReference(DualMirrorBoundsTag, ProxyUserData, RenderData, TrackIndex, Evaluations, BoundsSequenceReferenceUpload[BoundsReferenceIndex]);
		}

		for (int32 LayerIndex = 0; LayerIndex < RenderData.GetNumLayers(); LayerIndex++)
		{
			const uint32 CurrentHeaderIndex = Group.HeaderBaseOffset + Group.NextHeaderWriteIndex++;
			UE::HLSL::FEvaluateLayerHeader& Header = HeaderUpload[CurrentHeaderIndex];

			const bool bWritePerPoseBounds = Group.bDynamicBounds && !bPrevious && LayerIndex == 0
				&& static_cast<uint32>(TrackIndex) < ProxyUserData.PerPoseBounds.Count;

			if (BoundsHeaderUpload)
			{
				BoundsHeaderUpload[CurrentHeaderIndex] = UE::HLSL::FBoundsHeaderData{
					LOD.BoundsShapeSet ? LOD.BoundsShapeSet->RangeBufferAllocation.Offset : 0u,
					LOD.BoundsShapeSet ? LOD.BoundsShapeSet->BufferAllocation.Offset : 0u,
					bWritePerPoseBounds ? ProxyUserData.PerPoseBounds.BaseOffset + static_cast<uint32>(TrackIndex) : 0xFFFFFFFFu,
					0u
				};
			}

			// Samples and the pose carry their own mirror requests; the header axis is shared by all of them.
			SetBoneMapBufferOffsetAndMirrorAxis(Header, BoneMapOffset, LOD.GetMirrorAxisFor());
			Header.DstTransformBufferOffset1 = DstOffset1;
			Header.DstTransformBufferOffset2 = DstOffset2;

			if (RenderData.IsTrackActive(TrackIndex, LayerIndex))
			{
				const FAnimSequenceTransformProviderRenderLayer& Layer = RenderData.GetLayers()[LayerIndex];
				const FAnimSequenceTrackEvaluation& Evaluation = Evaluations[LayerIndex];

				const uint32 SampleOffset = Group.SampleBaseOffset + Group.NextSampleWriteIndex;

				const FWriteSamplesResult SourceResult = WriteSamples(ProxyUserData, *Evaluation.Requests[0], Evaluation.TimePositions[0], LODIndex, Group);
				FWriteSamplesResult TargetResult;

				if (Evaluation.NumRequests > 1)
				{
					TargetResult = WriteSamples(ProxyUserData, *Evaluation.Requests[1], Evaluation.TimePositions[1], LODIndex, Group);
				}

				Header.SampleDataOffset = SampleOffset;
				Header.BlendWeight      = Evaluation.BlendWeight;
				Header.LayerWeight      = Layer.Weight * Evaluation.LayerWeight;
				SetInvGlobalRefPoseTransformBufferOffsetAndPoseMirrored(
					Header,
					SourceResult.NumSamples > 0 ? SourceResult.InvGlobalRefPoseTransformBufferOffset : TargetResult.InvGlobalRefPoseTransformBufferOffset,
					LayerIndex == 0 && Evaluation.bPoseMirrored);
				SetBoneMaskAndSampleCounts(Header, BoneMaskOffsets[LayerIndex], SourceResult.NumSamples, TargetResult.NumSamples);
			}
			else
			{
				Header.SampleDataOffset                      = 0;
				Header.BlendWeight                           = 0.0f;
				Header.LayerWeight                           = 0.0f;
				const bool bPoseMirrored = false;
				SetInvGlobalRefPoseTransformBufferOffsetAndPoseMirrored(Header, 0, bPoseMirrored);
				SetBoneMaskAndSampleCounts(Header, ASTP_INVALID_BONE_MASK_OFFSET, 0, 0);
			}
		}
	};

	uint32 UpdateResultIndex = 0;

	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Indirections)
	{
		FInstancedSkinningSceneExtensionProxy* ExtensionProxy = static_cast<FInstancedSkinningSceneExtensionProxy*>(Proxies[Indirection.Index]);
		FProxyUserData& ProxyUserData = static_cast<FProxyUserData&>(ExtensionProxy->GetUserDataChecked());
		FAnimSequenceTransformProviderRenderData& RenderData = *ProxyUserData.GetRenderData();
		const uint32 LODIndex = FMath::Max<uint32>(ProxyUserData.bIsNaniteMesh ? 0u : ExtensionProxy->GetLOD(), ProxyUserData.MinLODLevel);
		const uint32 NumTransforms = ExtensionProxy->GetMaxBoneTransformCount();
		FProxyUserData::FLOD& LOD = ProxyUserData.LODs[LODIndex];
		FAnimSequenceTrackRenderPool& Tracks = RenderData.GetLayers()[0].Tracks;
		TConstArrayView<uint32> BoneMaskOffsets = LOD.BoneMaskBufferOffsets;

		FDispatchGroupKey GroupKey;
		GroupKey.NumCompactBones = LOD.BoneTables.NumCompactBones;
		GroupKey.NumLayers       = RenderData.GetNumLayers();
		GroupKey.MeshSpaceMask   = RenderData.GetMeshSpaceMask();
		GroupKey.LayerModeMask   = RenderData.GetLayerModeMask();
		GroupKey.bDynamicBounds  = ProxyUserData.ShouldEvaluatePerPoseBounds(LOD);
		GroupKey.bHasPoseMirroring = LOD.ShouldMirror(ProxyUserData.bPoseMirroringEnabled);

		FDispatchGroup& DispatchGroup = DispatchGroups.FindChecked(GroupKey);

		const uint32 CurrentTransformOffset  = Indirection.CurrentTransformOffset;
		const uint32 PreviousTransformOffset = Indirection.PreviousTransformOffset;

		check(Tracks.GetNumActiveTracks() <= (int32)ExtensionProxy->GetUniqueAnimationCount());

		const auto WriteProxyTracks = [&](auto DualMirrorBoundsTag)
		{
			Tracks.EnumerateActiveTracks([&] (int32 TrackIndex)
			{
				const FTrackUpdateRequest UpdateRequest = TrackUpdateRequests[UpdateResultIndex++];
				const uint32 TrackTransformOffset         = TrackIndex * NumTransforms * 2 * sizeof(FCompressedBoneTransform);
				const uint32 TrackCurrentTransformOffset  = TrackTransformOffset + CurrentTransformOffset;
				const uint32 TrackPreviousTransformOffset = TrackTransformOffset + PreviousTransformOffset;
				const bool bNeedsPrevious                 = UpdateRequest.GetUpdateMode() == EPreviousBoneTransformUpdateMode::UpdatePrevious;

				if (UpdateRequest.bNeedsCurrent)
				{
					const bool bPrevious = false;
					uint32 OutputTransformOffset1 = TrackCurrentTransformOffset;
					uint32 OutputTransformOffset2 = UpdateRequest.GetUpdateMode() == EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious ? TrackPreviousTransformOffset : TrackCurrentTransformOffset;
					WriteTrackLayers(DualMirrorBoundsTag, ProxyUserData, LOD, RenderData, BoneMaskOffsets, DispatchGroup, LODIndex, TrackIndex, OutputTransformOffset1, OutputTransformOffset2, bPrevious);
					NumCurrentTransformUpdates++;
				}

				if (bNeedsPrevious)
				{
					const bool bPrevious = true;
					WriteTrackLayers(DualMirrorBoundsTag, ProxyUserData, LOD, RenderData, BoneMaskOffsets, DispatchGroup, LODIndex, TrackIndex, TrackPreviousTransformOffset, TrackPreviousTransformOffset, bPrevious);
					NumPreviousTransformUpdates++;
				}
				NumActiveTracks++;
			});
		};

		if (ProxyUserData.bPoseMirroringEnabled)
		{
			WriteProxyTracks(TIntegralConstant<bool, true>());
		}
		else
		{
			WriteProxyTracks(TIntegralConstant<bool, false>());
		}
	}

	RHICmdList.UnlockBuffer(LayerHeaderBuffer->GetRHIUnchecked());
	RHICmdList.UnlockBuffer(SamplePoseBuffer->GetRHIUnchecked());
	if (BoundsHeaderUpload)
	{
		RHICmdList.UnlockBuffer(BoundsHeaderDataBuffer->GetRHIUnchecked());
	}
	if (BoundsSequenceReferenceUpload)
	{
		RHICmdList.UnlockBuffer(BoundsSequenceReferenceBuffer->GetRHIUnchecked());
	}

	INC_DWORD_STAT_BY(STAT_AnimSequenceTransformProvider_ActiveTracks, NumActiveTracks);
	INC_DWORD_STAT_BY(STAT_AnimSequenceTransformProvider_CurrentTransformUpdates, NumCurrentTransformUpdates);
	INC_DWORD_STAT_BY(STAT_AnimSequenceTransformProvider_PreviousTransformUpdates, NumPreviousTransformUpdates);
}

#if !UE_BUILD_SHIPPING
void FAnimSequenceTransformProvider::ValidatePreviousPoses(const FSkinningTransformProvider::FProviderContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::ValidatePreviousPoses);

	constexpr double TimeTolerance = 1.0e-3;
	constexpr float WeightTolerance = 1.0e-3f;
	constexpr int32 MaxLoggedMismatchesPerFrame = 8;

	const auto FlattenPose = [](const FProxyUserData& ProxyUserData, const FAnimSequenceTrackEvaluation& Evaluation, bool bBaseLayer)
	{
		FPoseAuditPose Pose;
		Pose.LayerWeight = Evaluation.LayerWeight;
		Pose.bPoseMirrored = bBaseLayer && Evaluation.bPoseMirrored;
		Pose.bBlending = Evaluation.NumRequests > 1;

		for (int32 RequestIndex = 0; RequestIndex < Evaluation.NumRequests; ++RequestIndex)
		{
			const FAnimSequenceTrackPackedData& Request = *Evaluation.Requests[RequestIndex];
			const float RoleWeight = Evaluation.NumRequests == 1 ? 1.0f : (RequestIndex == 0 ? 1.0f - Evaluation.BlendWeight : Evaluation.BlendWeight);
			const float CycleLength = Request.IsBlendSpace()
				? UE::AnimSequenceTrack::GetBlendSpaceCycleLength(Request, [&ProxyUserData](uint16 SequenceIndex)
				{
					const FSequence* Sequence = ProxyUserData.TryGetSequence(SequenceIndex);
					return Sequence ? Sequence->PlayLength : 0.0f;
				})
				: 0.0f;

			for (uint32 SampleIndex = 0; SampleIndex < Request.GetNumSamples(); ++SampleIndex)
			{
				FPoseAuditSample& Sample = Pose.Samples.AddDefaulted_GetRef();
				Sample.SequenceIndex = Request.IsBlendSpace() ? Request.GetSampleSequenceIndex(SampleIndex) : Request.GetSequenceIndex();
				Sample.Weight = RoleWeight * (Request.IsBlendSpace() ? Request.GetSampleWeight(SampleIndex).GetFloat() : 1.0f);
				Sample.bLoop = Request.GetLoopMode() == EAnimSequenceTrackLoopMode::Loop;
				if (ProxyUserData.Sequences.IsValidIndex(Sample.SequenceIndex) && ProxyUserData.Sequences[Sample.SequenceIndex])
				{
					Sample.Length = ProxyUserData.Sequences[Sample.SequenceIndex]->PlayLength;
				}
				const double TimePosition = Request.IsBlendSpace()
					? UE::AnimSequenceTrack::GetBlendSpaceSampleTime(Request, Evaluation.TimePositions[RequestIndex], CycleLength, Sample.Length)
					: Evaluation.TimePositions[RequestIndex];
				Sample.TimePosition = FAnimSequenceTrackPackedData::WrapPosition(Request.GetLoopMode(), TimePosition, Sample.Length);
			}
		}

		Pose.Samples.Sort([](const FPoseAuditSample& A, const FPoseAuditSample& B)
		{
			return A.SequenceIndex != B.SequenceIndex ? A.SequenceIndex < B.SequenceIndex : A.TimePosition < B.TimePosition;
		});
		return Pose;
	};

	const auto PosesMatch = [&](const FPoseAuditPose& A, const FPoseAuditPose& B)
	{
		if (A.Samples.Num() != B.Samples.Num() || A.bPoseMirrored != B.bPoseMirrored || !FMath::IsNearlyEqual(A.LayerWeight, B.LayerWeight, WeightTolerance))
		{
			return false;
		}

		for (int32 SampleIndex = 0; SampleIndex < A.Samples.Num(); ++SampleIndex)
		{
			const FPoseAuditSample& SampleA = A.Samples[SampleIndex];
			const FPoseAuditSample& SampleB = B.Samples[SampleIndex];
			const float Distance = FMath::Abs(SampleA.TimePosition - SampleB.TimePosition);
			const bool bWraps = SampleA.bLoop && SampleB.bLoop && SampleA.Length > 0.0f && SampleA.Length == SampleB.Length;
			if (SampleA.SequenceIndex != SampleB.SequenceIndex
				|| !FMath::IsNearlyEqual(SampleA.Weight, SampleB.Weight, WeightTolerance)
				|| (bWraps ? FMath::Min(Distance, SampleA.Length - Distance) : Distance) > TimeTolerance)
			{
				return false;
			}
		}
		return true;
	};

	int32 NumLoggedMismatches = 0;

	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		const FInstancedSkinningSceneExtensionProxy* ExtensionProxy = static_cast<const FInstancedSkinningSceneExtensionProxy*>(Context.Proxies[Indirection.Index]);
		const FProxyUserData& ProxyUserData = static_cast<const FProxyUserData&>(ExtensionProxy->GetUserDataChecked());
		const FAnimSequenceTransformProviderRenderData& RenderData = *ProxyUserData.GetRenderData();

		FPoseAudit& Audit = PoseAudits.FindOrAdd(&RenderData);
		if (Audit.FrameNumber == GFrameCounterRenderThread)
		{
			continue;
		}

		// Only compare against poses displayed on the frame immediately before this one.
		const bool bConsecutive = Audit.FrameNumber != MAX_uint64 && Audit.EvaluationTime == RenderData.GetPreviousEvaluationTime();
		TMap<uint64, FPoseAuditPose> DisplayedPoses;

		RenderData.GetLayers()[0].Tracks.EnumerateActiveTracks([&](int32 TrackIndex)
		{
			for (int32 LayerIndex = 0; LayerIndex < RenderData.GetNumLayers(); ++LayerIndex)
			{
				if (!RenderData.IsTrackActive(TrackIndex, LayerIndex))
				{
					continue;
				}

				const uint64 Key = (static_cast<uint64>(TrackIndex) << 8) | static_cast<uint64>(LayerIndex);
				const bool bBaseLayer = LayerIndex == 0;
				const FPoseAuditPose* Displayed = bConsecutive ? Audit.DisplayedPoses.Find(Key) : nullptr;

				if (Displayed && RenderData.HasPreviousPose(TrackIndex, LayerIndex))
				{
					++NumPoseAuditComparisons;
					const FPoseAuditPose Previous = FlattenPose(ProxyUserData, RenderData.EvaluateTrack(TrackIndex, LayerIndex, true), bBaseLayer);

					// A replacement during a blend drops the blend's Source, so the displayed mix is not reproducible (documented).
					const bool bInterrupted = Displayed->bBlending && RenderData.HasBlendStartedThisWindow(TrackIndex, LayerIndex);
					const bool bMatch = PosesMatch(Previous, *Displayed);
					if (!bMatch && bInterrupted)
					{
						++NumPoseAuditInterrupts;
					}
					else if (!bMatch)
					{
						++NumPoseAuditMismatches;
						if (NumLoggedMismatches++ < MaxLoggedMismatchesPerFrame)
						{
							const FPoseAuditSample FirstPrevious = Previous.Samples.IsEmpty() ? FPoseAuditSample() : Previous.Samples[0];
							const FPoseAuditSample FirstDisplayed = Displayed->Samples.IsEmpty() ? FPoseAuditSample() : Displayed->Samples[0];
							UE_LOGF(LogRenderer, Warning, "AnimSequenceTransformProvider previous pose mismatch: track %d layer %d, %d vs %d samples, first sample seq %d/%d time %.5f/%.5f weight %.4f/%.4f, patched %d.",
								TrackIndex, LayerIndex, Previous.Samples.Num(), Displayed->Samples.Num(),
								FirstPrevious.SequenceIndex, FirstDisplayed.SequenceIndex, FirstPrevious.TimePosition, FirstDisplayed.TimePosition, FirstPrevious.Weight, FirstDisplayed.Weight,
								RenderData.IsPatchedThisWindow(TrackIndex, LayerIndex) ? 1 : 0);
						}
					}
				}

				DisplayedPoses.Add(Key, FlattenPose(ProxyUserData, RenderData.EvaluateTrack(TrackIndex, LayerIndex, false), bBaseLayer));
			}
		});

		Audit.DisplayedPoses = MoveTemp(DisplayedPoses);
		Audit.EvaluationTime = RenderData.GetEvaluationTime();
		Audit.FrameNumber = GFrameCounterRenderThread;
	}

	// Several calls can each see some proxies in one frame; only audits missing for a whole frame are stale.
	for (auto It = PoseAudits.CreateIterator(); It; ++It)
	{
		if (It.Value().FrameNumber + 1 < GFrameCounterRenderThread)
		{
			It.RemoveCurrent();
		}
	}

	if (GFrameCounterRenderThread % 300 == 0 && LastPoseAuditLogFrame != GFrameCounterRenderThread)
	{
		LastPoseAuditLogFrame = GFrameCounterRenderThread;
		UE_LOGF(LogRenderer, Display, "AnimSequenceTransformProvider previous pose audit: %llu comparisons, %llu mismatches, %llu interrupted blends.", NumPoseAuditComparisons, NumPoseAuditMismatches, NumPoseAuditInterrupts);
	}
}
#endif

void FAnimSequenceTransformProvider::ProvideTransforms(FSkinningTransformProvider::FProviderContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::ProvideTransforms);
	PollBoundsReadbacks();

	FRDGBuilder& GraphBuilder = Context.GraphBuilder;

	SequenceTransformAllocator.Consolidate();
	BoundsShapeAllocator.Consolidate();
	BoundsBoneAllocator.Consolidate();
	BoundsShapeRangeAllocator.Consolidate();
	BoundsSequenceAllocator.Consolidate();
	RetargetingDataAllocator.Consolidate();
	BoneHierarchyAllocator.Consolidate();
	BoneMaskAllocator.Consolidate();

	// Per-pose bounds exist only once their shape set has spans; allocate them before anything decides whether to evaluate them.
	for (FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
	{
		AllocateBoundsShapeSpans(*ShapeSet);
	}

	uint32 MaxTotalActiveTracks = 0;
	uint32 BoundsSequenceReferenceCount = 0;
	uint32 NumPerPoseBounds = 0;

	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		FInstancedSkinningSceneExtensionProxy* ExtensionProxy = static_cast<FInstancedSkinningSceneExtensionProxy*>(Context.Proxies[Indirection.Index]);
		FProxyUserData& ProxyUserData = static_cast<FProxyUserData&>(ExtensionProxy->GetUserDataChecked());
		FAnimSequenceTransformProviderRenderData& RenderData = *ProxyUserData.GetRenderData();
		FAnimSequenceTrackRenderPool& Tracks = RenderData.GetLayers()[0].Tracks;
		MaxTotalActiveTracks += Tracks.GetNumActiveTracks();
		ProxyUserData.PerSequenceBounds.BaseOffset = BoundsSequenceReferenceCount;
		ProxyUserData.PerPoseBounds.BaseOffset = NumPerPoseBounds;
		ProxyUserData.PerSequenceBounds.Count = ProxyUserData.BoundsQuality == EAnimSequenceBoundsQuality::PerSequence ? Tracks.GetNumTracks() : 0u;
		const uint32 ActiveLODIndex = ProxyUserData.bIsNaniteMesh ? 0u : FMath::Max<uint32>(ExtensionProxy->GetLOD(), ProxyUserData.MinLODLevel);
		ProxyUserData.PerPoseBounds.Count = ProxyUserData.ShouldEvaluatePerPoseBounds(ProxyUserData.LODs[ActiveLODIndex]) ? Tracks.GetNumTracks() : 0u;
		BoundsSequenceReferenceCount += ProxyUserData.PerSequenceBounds.Count;
		NumPerPoseBounds += ProxyUserData.PerPoseBounds.Count;
	}

	if (!MaxTotalActiveTracks)
	{
		return;
	}

	TArray<FTrackUpdateRequest, SceneRenderingAllocator> TrackUpdateRequests;
	TrackUpdateRequests.Reserve(MaxTotalActiveTracks);
	TArray<FBoundsDispatchRequest, SceneRenderingAllocator> BoundsRequests;
	TArray<FBoundsDispatchRequest, SceneRenderingAllocator> FailedBoundsRequests;

	struct FLODUploadRequest
	{
		FProxyUserData::FLOD& LOD;
		const FInstancedSkinningSceneExtensionProxy& ExtensionProxy;
	};

	TArray<FLODUploadRequest, SceneRenderingAllocator> LODUploadRequests;
	const auto RequestLODUpload = [&LODUploadRequests, &Context](FProxyUserData::FLOD& UploadLOD, const FInstancedSkinningSceneExtensionProxy& UploadExtensionProxy)
	{
		if (UploadLOD.bUploaded)
		{
			return;
		}

		UploadLOD.bUploaded = true;
		if (LODUploadRequests.IsEmpty())
		{
			LODUploadRequests.Reserve(Context.Indirections.Num());
		}

		LODUploadRequests.Add(FLODUploadRequest
		{
			  .LOD = UploadLOD
			, .ExtensionProxy = UploadExtensionProxy
		});
	};

	const float GlobalTimeScale = CVarAnimSequenceTransformProviderTimeScale.GetValueOnRenderThread();
	const double WorldTime = Context.CurrentTime.GetWorldTimeSeconds() * GlobalTimeScale;

	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		FInstancedSkinningSceneExtensionProxy* ExtensionProxy = static_cast<FInstancedSkinningSceneExtensionProxy*>(Context.Proxies[Indirection.Index]);
		FProxyUserData& ProxyUserData = static_cast<FProxyUserData&>(ExtensionProxy->GetUserDataChecked());
		ProxyUserData.GetRenderData()->BeginEvaluation(WorldTime, GFrameCounterRenderThread);
	}

#if !UE_BUILD_SHIPPING
	if (CVarAnimSequenceTransformProviderValidatePreviousPoses.GetValueOnRenderThread())
	{
		ValidatePreviousPoses(Context);
	}
	else
	{
		PoseAudits.Reset();
	}
#endif

	uint32 NumTotalSubTracks = 0;
	uint32& NumTotalFramesRequested = *GraphBuilder.AllocPOD<uint32>();
	NumTotalFramesRequested = 0;
	uint32& NumTotalSequenceTransforms = *GraphBuilder.AllocPOD<uint32>();
	NumTotalSequenceTransforms = 0;

	auto& DispatchGroups = *GraphBuilder.AllocObject<TMap<FDispatchGroupKey, FDispatchGroup>>();

	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		FInstancedSkinningSceneExtensionProxy* ExtensionProxy = static_cast<FInstancedSkinningSceneExtensionProxy*>(Context.Proxies[Indirection.Index]);
		FProxyUserData& ProxyUserData = static_cast<FProxyUserData&>(ExtensionProxy->GetUserDataChecked());

		uint32 LODIndex = ProxyUserData.bIsNaniteMesh ? 0u : ExtensionProxy->GetLOD();

		if (LODIndex < ProxyUserData.MinLODLevel)
		{
			static bool bLoggedLODFloorMismatch = false;
			if (!bLoggedLODFloorMismatch)
			{
				bLoggedLODFloorMismatch = true;
				UE_LOG(LogRenderer, Warning,
					TEXT("FAnimSequenceTransformProvider: ExtensionProxy->GetLOD() (%u) is below ProxyUserData.MinLODLevel (%u) for asset '%s'. ")
					TEXT("This indicates the renderer is requesting a lower LOD than the provider built tables for — ")
					TEXT("likely a streaming-floor or DynamicData->LODIndex update that bypassed proxy re-registration. ")
					TEXT("Clamping to MinLODLevel. Logging once."),
					LODIndex, ProxyUserData.MinLODLevel,
					*ExtensionProxy->GetSkinnedAsset()->GetPathName());
			}
			LODIndex = ProxyUserData.MinLODLevel;
		}

		FProxyUserData::FLOD& LOD = ProxyUserData.LODs[LODIndex];
		FAnimSequenceTransformProviderRenderData& RenderData = *ProxyUserData.GetRenderData();
		FAnimSequenceTrackRenderPool& Tracks = RenderData.GetLayers()[0].Tracks;

		const uint32 CurrentTransformSlot = Indirection.CurrentTransformOffset < Indirection.PreviousTransformOffset ? 0 : 1;
		const uint32 NumLayers = RenderData.GetNumLayers();
		const uint32 MeshSpaceMask = RenderData.GetMeshSpaceMask();
		const uint32 LayerModeMask = RenderData.GetLayerModeMask();

		FDispatchGroupKey GroupKey;
		GroupKey.NumCompactBones = LOD.BoneTables.NumCompactBones;
		GroupKey.NumLayers       = NumLayers;
		GroupKey.MeshSpaceMask   = MeshSpaceMask;
		GroupKey.LayerModeMask   = LayerModeMask;
		GroupKey.bDynamicBounds  = ProxyUserData.ShouldEvaluatePerPoseBounds(LOD);
		GroupKey.bHasPoseMirroring = LOD.ShouldMirror(ProxyUserData.bPoseMirroringEnabled);

		FDispatchGroup& DispatchGroup = DispatchGroups.FindOrAdd(GroupKey);
		if (DispatchGroup.GroupSize == 0)
		{
			DispatchGroup.NumCompactBones   = LOD.BoneTables.NumCompactBones;
			DispatchGroup.NumLayers         = NumLayers;
			DispatchGroup.MeshSpaceMask     = MeshSpaceMask;
			DispatchGroup.LayerModeMask     = LayerModeMask;
			DispatchGroup.bDynamicBounds    = GroupKey.bDynamicBounds;
			DispatchGroup.bHasPoseMirroring = GroupKey.bHasPoseMirroring;
			DispatchGroup.GroupSize         = LOD.GroupSize;
			DispatchGroup.SlotsPerInstance  = GroupKey.bDynamicBounds
				? FMath::Max(LOD.SlotsPerInstance, LOD.GroupSize / ASTP_MAX_DYNAMIC_BOUNDS_INSTANCES_PER_GROUP)
				: LOD.SlotsPerInstance;
			DispatchGroup.InstancesPerGroup = DispatchGroup.GroupSize / DispatchGroup.SlotsPerInstance;
		}

		uint32 NumSubTracks = 0;

		Tracks.EnumerateActiveTracks([&] (int32 TrackIndex)
		{
			FTrackUpdateRequest UpdateRequest;
			UpdateRequest.SetUpdateMode(EPreviousBoneTransformUpdateMode::None);
			const bool bForceUpdateAll = EnumHasAnyFlags(Indirection.DirtyBoneTransforms, EDirtyBoneTransforms::Previous);

			UpdateRequest.bNeedsCurrent = true;

			if (bForceUpdateAll)
			{
				UpdateRequest.SetUpdateMode(EPreviousBoneTransformUpdateMode::UpdatePrevious);
			}

			if (!RenderData.HasPreviousPose(TrackIndex))
			{
				UpdateRequest.SetUpdateMode(EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious);
			}

			for (int32 LayerIndex = 0; LayerIndex < (int32)NumLayers; LayerIndex++)
			{
				if (RenderData.IsTrackActive(TrackIndex, LayerIndex))
				{
					DispatchGroup.NumSamples += RenderData.GetNumSamples(TrackIndex, LayerIndex, false);

					if (UpdateRequest.GetUpdateMode() == EPreviousBoneTransformUpdateMode::UpdatePrevious)
					{
						DispatchGroup.NumSamples += RenderData.GetNumSamples(TrackIndex, LayerIndex, true);
					}
				}
			}

			const int32 NumLocalSubTracks = UpdateRequest.bNeedsCurrent + (UpdateRequest.GetUpdateMode() == EPreviousBoneTransformUpdateMode::UpdatePrevious ? 1 : 0);

			NumSubTracks += NumLocalSubTracks;
			DispatchGroup.NumHeaders += NumLocalSubTracks;

			TrackUpdateRequests.Emplace(UpdateRequest);
		});

		if (ProxyUserData.BoundsFits.GetNumPending() > 0 && NumSubTracks > 0)
		{
			const uint32 BoundsLODIndex = GetBoundsLODIndex(ProxyUserData);
			FProxyUserData::FLOD& BoundsLOD = ProxyUserData.LODs[BoundsLODIndex];
			if (BoundsLOD.bHasValidMirrorData)
			{
				// Mirrored fits read the bounds LOD's mirror table even when it never renders.
				RequestLODUpload(BoundsLOD, *ExtensionProxy);
			}

			for (int32 SequenceIndex = 0; SequenceIndex < ProxyUserData.Sequences.Num(); ++SequenceIndex)
			{
				const int32 NumMirrorVariants = ProxyUserData.bPoseMirroringEnabled ? 2 : 1;
				for (int32 VariantIndex = 0; VariantIndex < NumMirrorVariants; ++VariantIndex)
				{
					const bool bOppositeMirror = VariantIndex == 1;
					TryEnqueueBoundsRequest(ProxyUserData, SequenceIndex, BoundsLODIndex, BoundsRequests, FailedBoundsRequests, bOppositeMirror);
				}
			}
		}

		NumTotalSubTracks += NumSubTracks;

		if (NumSubTracks > 0)
		{
			RequestLODUpload(LOD, *ExtensionProxy);
		}
	}

	if (!NumTotalSubTracks)
	{
		return;
	}

	uint32 MaxTotalSequenceTransforms = 0;
	uint32 NumTotalRetargetingDatas = 0;
	uint32 NumTotalBoneHierarchyElements = 0;

	for (FAnimCompactBoneTable* Table : AnimCompactBoneTablesToUpload)
	{
		const uint16 PreviousNumAnimCompactBones = Table->NumAnimCompactBones;
		Table->Rebuild();
		Table->bDirty = false;

		MappingsToUpload.Append(Table->ReferencingMappings);

		if (PreviousNumAnimCompactBones != Table->NumAnimCompactBones)
		{
			for (FSequence* Sequence : Table->ReferencingSequences)
			{
				if (Sequence->BufferAllocation.IsValid())
				{
					SequenceTransformAllocator.Free(Sequence->BufferAllocation.Offset, Sequence->BufferAllocation.Count);
					Sequence->BufferAllocation = FBufferAllocation{};
					Sequence->InitUploadState();
				}
				SequencesToUpload.Add(Sequence);
			}
		}
	}
	AnimCompactBoneTablesToUpload.Empty();

	BoundsRequests.RemoveAll([](const FBoundsDispatchRequest& Request)
	{
		if (Request.Sequence && Request.Sequence->AreFramesUploadedAtStep(1u))
		{
			return false;
		}

		Request.ProxyUserData->BoundsFits.RequeuePass(static_cast<int32>(Request.SlotIndex), Request.bOppositeMirror, Request.Generation);
		return true;
	});

	SequenceTransformAllocator.Consolidate();

	const uint32 Float4sPerBone = GetFloat4sPerBone();
	uint32 MaxAnimCompactBones = 0;
	uint32 NumTotalRemainingFrames = 0;

	for (FSequence* Sequence : SequencesToUpload)
	{
		const bool bDormantUploadComplete = !Sequence->bPlaybackDemand && Sequence->NextFrameToUpload >= Sequence->NumFrames;
		const int32 NumFloat4s = Sequence->GetNumAnimCompactBones() * Sequence->NumFrames * Float4sPerBone;

		if (!Sequence->BufferAllocation.IsValid())
		{
			Sequence->BufferAllocation.Count  = NumFloat4s;
			Sequence->BufferAllocation.Offset = SequenceTransformAllocator.Allocate(NumFloat4s);
		}

		MaxTotalSequenceTransforms += Sequence->GetFirstMipUploadTransforms();
		MaxAnimCompactBones = FMath::Max(MaxAnimCompactBones, (uint32)Sequence->GetNumAnimCompactBones());

		if (!bDormantUploadComplete)
		{
			NumTotalRemainingFrames += Sequence->NumFrames - Sequence->NumFramesUploaded;
		}
	}

	if (!SequencesToUpload.IsEmpty())
	{
		const int32 UploadBudget = FMath::Clamp(CVarAnimSequenceTransformProviderUploadBudget.GetValueOnRenderThread(), 0, (int32)NumTotalRemainingFrames);
		const int32 NumBudgetTransforms = UploadBudget * MaxAnimCompactBones;
		MaxTotalSequenceTransforms += NumBudgetTransforms;
		NumTotalSequenceTransforms += NumBudgetTransforms;
	}

	for (FMapping* Mapping : MappingsToUpload)
	{
		if (Mapping->MappingTransformBufferAllocation.IsValid())
		{
			SequenceTransformAllocator.Free(Mapping->MappingTransformBufferAllocation.Offset, Mapping->MappingTransformBufferAllocation.Count);
		}

		if (Mapping->RetargetingDataBufferAllocation.IsValid())
		{
			RetargetingDataAllocator.Free(Mapping->RetargetingDataBufferAllocation.Offset, Mapping->RetargetingDataBufferAllocation.Count);
		}

		const uint32 NumInvGlobalRefPoses     = Mapping->NumCompactBones;
		const uint32 NumRetargetingTransforms = (Mapping->RetargetingTables.bRequiresRefPoseRetarget ? 2 : 1);
		const uint32 NumTransforms            = Mapping->NumCompactBones * NumRetargetingTransforms + NumInvGlobalRefPoses;
		const uint32 NumRetargetingDatas      = Mapping->NumCompactBones;

		Mapping->MappingTransformBufferAllocation.Count  = NumTransforms * Float4sPerBone;
		Mapping->MappingTransformBufferAllocation.Offset = SequenceTransformAllocator.Allocate(NumTransforms * Float4sPerBone);

		Mapping->InvGlobalRefPoseTransformBufferOffset = Mapping->MappingTransformBufferAllocation.Offset;
		Mapping->RetargetingTransformBufferOffset      = Mapping->MappingTransformBufferAllocation.Offset + NumInvGlobalRefPoses * Float4sPerBone;

		Mapping->RetargetingDataBufferAllocation.Count = NumRetargetingDatas;
		Mapping->RetargetingDataBufferAllocation.Offset = RetargetingDataAllocator.Allocate(NumRetargetingDatas);

		MaxTotalSequenceTransforms += NumTransforms;
		NumTotalSequenceTransforms += NumTransforms;
		NumTotalRetargetingDatas  += NumRetargetingDatas;
	}

	if (!MappingsToUpload.IsEmpty() || !ProxyUserDatasToUpload.IsEmpty() || !BoundsShapeSetsToUpload.IsEmpty() || !BoundsSequencesToUpload.IsEmpty())
	{
		GraphBuilder.AddPostExecuteCallback([this]
		{
			MappingsToUpload.Empty();
			ProxyUserDatasToUpload.Empty();
			BoundsShapeSetsToUpload.Empty();
			BoundsSequencesToUpload.Reset();
			bBoundsSequenceSeedsDirty = false;
		});
	}

	for (const FLODUploadRequest& Request : LODUploadRequests)
	{
		FProxyUserData::FLOD& LOD = Request.LOD;
		const uint32 NumCompactBones = LOD.BoneTables.NumCompactBones;
		const uint32 NumBoneMapEntries = NumCompactBones + (LOD.bHasValidMirrorData ? ASTP_MIRROR_DATA_WORD_COUNT(NumCompactBones) : 0u);
		LOD.BoneMapBufferAllocation.Count = NumBoneMapEntries;
		LOD.BoneMapBufferAllocation.Offset = BoneHierarchyAllocator.Allocate(NumBoneMapEntries);
		LOD.BoneMapBufferOffset = LOD.BoneMapBufferAllocation.Offset;
		NumTotalBoneHierarchyElements += NumBoneMapEntries;
	}

	uint32 NumTotalEntries = 0;
	uint32 NumTotalSamples = 0;

	for (auto& [Key, Group] : DispatchGroups)
	{
		Group.HeaderBaseOffset = NumTotalEntries;
		Group.SampleBaseOffset = NumTotalSamples;
		NumTotalEntries += Group.NumHeaders * Group.NumLayers;
		NumTotalSamples += Group.NumSamples;
	}

	FRDGBuffer* LayerHeaderBuffer = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(UE::HLSL::FEvaluateLayerHeader), NumTotalEntries),
		TEXT("AnimSequenceTransformProvider.LayerHeaders"));
	GraphBuilder.ConvertToExternalBuffer(LayerHeaderBuffer);

	FRDGBuffer* SamplePoseBuffer = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(UE::HLSL::FSamplePoseData), NumTotalSamples),
		TEXT("AnimSequenceTransformProvider.SamplePoseData"));
	GraphBuilder.ConvertToExternalBuffer(SamplePoseBuffer);

	const bool bHasPerPoseBounds = NumPerPoseBounds > 0;
	FRDGBuffer* BoundsHeaderDataBuffer = BoundsHeaderDataPersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, bHasPerPoseBounds ? FMath::Max(1u, NumTotalEntries) : 1u);
	FRDGBuffer* BoundsHeaderUploadBuffer = bHasPerPoseBounds ? BoundsHeaderDataBuffer : nullptr;
	FRDGBuffer* BoundsSequenceReferenceBuffer = BoundsSequenceReferencePersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(BoundsSequenceReferenceCount)));

	UE::Tasks::FTask ProcessTask = GraphBuilder.AddCommandListSetupTask(
		[
			  Indirections = Context.Indirections
			, Proxies = Context.Proxies
			, &NumTotalFramesRequested
			, &NumTotalSequenceTransforms
			, TrackUpdateRequests = MoveTemp(TrackUpdateRequests)
			, LayerHeaderBuffer
			, SamplePoseBuffer
			, BoundsHeaderUploadBuffer
			, BoundsSequenceReferenceBuffer
			, NumTotalEntries
			, NumTotalSamples
			, BoundsSequenceReferenceCount
			, NumPerPoseBounds
			, &DispatchGroups
		] (FRHICommandList& RHICmdList) mutable
	{
		UploadBlockHeaders(RHICmdList, Indirections, Proxies, NumTotalFramesRequested, NumTotalSequenceTransforms, TrackUpdateRequests, LayerHeaderBuffer, SamplePoseBuffer, BoundsHeaderUploadBuffer, BoundsSequenceReferenceBuffer, NumTotalEntries, NumTotalSamples, BoundsSequenceReferenceCount, NumPerPoseBounds, DispatchGroups);
	});

	FRDGBuffer* SequenceTransformBuffer = SequenceTransformPersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(SequenceTransformAllocator.GetMaxSize())));
	FRDGBuffer* BoundsShapeBuffer = BoundsShapePersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(BoundsShapeAllocator.GetMaxSize())));
	FRDGBuffer* BoundsBoneBuffer = BoundsBonePersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(BoundsBoneAllocator.GetMaxSize())));
	FRDGBuffer* BoundsShapeRangeBuffer = BoundsShapeRangePersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(BoundsShapeRangeAllocator.GetMaxSize())));
	FRDGBuffer* BoundsTrackResultBuffer = BoundsTrackResultPersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(NumPerPoseBounds)));
	FRDGBuffer* BoundsSequenceBuffer = BoundsSequencePersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, FMath::Max(1, static_cast<int32>(BoundsSequenceAllocator.GetMaxSize())));
	FRDGBufferUAVRef BoundsTrackResultUAV = GraphBuilder.CreateUAV(BoundsTrackResultBuffer);
	if (NumPerPoseBounds > 0)
	{
		AddClearUAVPass(GraphBuilder, BoundsTrackResultUAV, 0u);
	}
	FRDGBuffer* RetargetingDataBuffer = RetargetingDataPersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, RetargetingDataAllocator.GetMaxSize());
	FRDGBuffer* BoneHierarchyBuffer = BoneHierarchyPersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, BoneHierarchyAllocator.GetMaxSize());
	FRDGBuffer* BoneMaskBuffer = BoneMaskPersistentBuffer.ResizeBufferIfNeeded(GraphBuilder, BoneMaskAllocator.GetMaxSize());
	SET_MEMORY_STAT(STAT_AnimSequenceTransformProvider_SequenceTransformMemory, SequenceTransformBuffer->Desc.GetSize());
	SET_MEMORY_STAT(STAT_AnimSequenceTransformProvider_RetargetingDataMemory, RetargetingDataBuffer->Desc.GetSize());

	SET_MEMORY_STAT(STAT_AnimSequenceTransformProvider_ProxyDataMemory, TotalProxyMemory);
	SET_MEMORY_STAT(STAT_AnimSequenceTransformProvider_MappingDataMemory, TotalMappingMemory);
	SET_MEMORY_STAT(STAT_AnimSequenceTransformProvider_SequenceDataMemory, TotalSequenceMemory);

	bool bExecuteScatterUpload = false;
	bool bHasBoundsShapeUpload = false;
	bool bHasBoundsBoneUpload = false;
	bool bHasBoundsRangeUpload = false;

	for (const FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
	{
		bHasBoundsShapeUpload |= ShapeSet->BufferAllocation.IsValid() && ShapeSet->BufferAllocation.Count > 0;
		bHasBoundsBoneUpload  |= ShapeSet->DenseBoneBufferAllocation.IsValid() && ShapeSet->DenseBoneBufferAllocation.Count > 0;
		bHasBoundsRangeUpload |= ShapeSet->RangeBufferAllocation.IsValid() && ShapeSet->RangeBufferAllocation.Count > 0;
	}

	if (bHasBoundsShapeUpload)
	{
		Context.ScatterUploadBuilder.AddPass(GraphBuilder, BoundsShapeUploadBuffer, BoundsShapeBuffer, BoundsShapeAllocator.GetMaxSize(), sizeof(UE::HLSL::FBoundsShapeData), TEXT("AnimSequenceTransformProvider.BoundsShapes"),
			[this](FRDGScatterUploader& ScatterUploader)
		{
			for (const FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
			{
				if (ShapeSet->BufferAllocation.IsValid())
				{
					TArrayView<UE::HLSL::FBoundsShapeData> DstShapes = ScatterUploader.Add_GetRef<UE::HLSL::FBoundsShapeData>(ShapeSet->BufferAllocation.Offset, ShapeSet->BufferAllocation.Count);
					FMemory::Memcpy(DstShapes.GetData(), ShapeSet->UploadData.GetData(), ShapeSet->BufferAllocation.Count * sizeof(UE::HLSL::FBoundsShapeData));
				}
			}
		});

		bExecuteScatterUpload = true;
	}

	if (bHasBoundsBoneUpload)
	{
		uint32 NumBoundsBoneScatters = 0;
		for (const FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
		{
			if (ShapeSet->DenseBoneBufferAllocation.IsValid())
			{
				NumBoundsBoneScatters += ShapeSet->DenseBoneBufferAllocation.Count;
			}
		}

		Context.ScatterUploadBuilder.AddPass(GraphBuilder, BoundsBoneUploadBuffer, BoundsBoneBuffer, NumBoundsBoneScatters, sizeof(uint32), TEXT("AnimSequenceTransformProvider.BoundsBones"),
			[this](FRDGScatterUploader& ScatterUploader)
		{
			for (FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
			{
				if (ShapeSet->DenseBoneBufferAllocation.IsValid())
				{
					TArrayView<uint32> DstBones = ScatterUploader.Add_GetRef<uint32>(ShapeSet->DenseBoneBufferAllocation.Offset, ShapeSet->DenseBoneBufferAllocation.Count);
					FMemory::Memcpy(DstBones.GetData(), ShapeSet->DenseBoneData.GetData(), ShapeSet->DenseBoneData.Num() * sizeof(uint32));
				}
			}
		});

		bExecuteScatterUpload = true;
	}

	if (bHasBoundsRangeUpload)
	{
		uint32 NumBoundsRangeScatters = 0;
		for (const FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
		{
			if (ShapeSet->RangeBufferAllocation.IsValid())
			{
				NumBoundsRangeScatters += ShapeSet->RangeBufferAllocation.Count;
			}
		}

		Context.ScatterUploadBuilder.AddPass(GraphBuilder, BoundsShapeRangeUploadBuffer, BoundsShapeRangeBuffer, NumBoundsRangeScatters, sizeof(UE::HLSL::FBoundsShapeRange), TEXT("AnimSequenceTransformProvider.BoundsShapeRanges"),
			[this](FRDGScatterUploader& ScatterUploader)
		{
			for (const FBoundsShapeSet* ShapeSet : BoundsShapeSetsToUpload)
			{
				if (ShapeSet->RangeBufferAllocation.IsValid())
				{
					TArrayView<UE::HLSL::FBoundsShapeRange> DstRanges = ScatterUploader.Add_GetRef<UE::HLSL::FBoundsShapeRange>(ShapeSet->RangeBufferAllocation.Offset, ShapeSet->RangeBufferAllocation.Count);
					FMemory::Memcpy(DstRanges.GetData(), ShapeSet->ShapeRanges.GetData(), ShapeSet->ShapeRanges.Num() * sizeof(UE::HLSL::FBoundsShapeRange));
				}
			}
		});

		bExecuteScatterUpload = true;
	}

	if (!BoundsSequencesToUpload.IsEmpty())
	{
		Context.ScatterUploadBuilder.AddPass(GraphBuilder, BoundsSequenceUploadBuffer, BoundsSequenceBuffer, BoundsSequencesToUpload.Num(), sizeof(UE::HLSL::FBoundsSequenceData), TEXT("AnimSequenceTransformProvider.BoundsSequenceSeeds"),
			[this](FRDGScatterUploader& ScatterUploader)
		{
			for (const FSequenceBounds* SequenceBounds : BoundsSequencesToUpload)
			{
				if (SequenceBounds->Allocation.IsValid())
				{
					const UE::HLSL::FBoundsSequenceData& Seed = BoundsSequenceSeeds[SequenceBounds->Allocation.Offset];
					TArrayView<UE::HLSL::FBoundsSequenceData> DstSeeds = ScatterUploader.Add_GetRef<UE::HLSL::FBoundsSequenceData>(SequenceBounds->Allocation.Offset, 1);
					DstSeeds[0] = Seed;
				}
			}
		});

		bExecuteScatterUpload = true;
	}

	if (MaxTotalSequenceTransforms > 0)
	{
		Context.ScatterUploadBuilder.AddPrerequisiteTask(ProcessTask);

		Context.ScatterUploadBuilder.AddPass(GraphBuilder, SequenceTransformUploadBuffer, SequenceTransformBuffer, MaxTotalSequenceTransforms * Float4sPerBone, sizeof(FVector4f), TEXT("AnimSequenceTransformProvider.Sequences"),
			[&NumTotalSequenceTransforms, Float4sPerBone] () -> uint32
			{
				return NumTotalSequenceTransforms * Float4sPerBone;
			},
			[this, &NumTotalFramesRequested] (FRDGScatterUploader& ScatterUploader)
			{
				UploadSequences(ScatterUploader, NumTotalFramesRequested);
			}
		);

		bExecuteScatterUpload = true;
	}

	if (NumTotalRetargetingDatas > 0)
	{
		Context.ScatterUploadBuilder.AddPass(GraphBuilder, RetargetingDataUploadBuffer, RetargetingDataBuffer, NumTotalRetargetingDatas, sizeof(UE::HLSL::FBoneRetargetingData), TEXT("AnimSequenceTransformProvider.RetargetingData"),
			[this] (FRDGScatterUploader& ScatterUploader)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(FAnimSequenceTransformProvider::UploadRetargetingData);

			for (const FMapping* Mapping : MappingsToUpload)
			{
				TArrayView<UE::HLSL::FBoneRetargetingData> DstRetargetingDatas = ScatterUploader.Add_GetRef<UE::HLSL::FBoneRetargetingData>(Mapping->RetargetingDataBufferAllocation.Offset, Mapping->RetargetingDataBufferAllocation.Count);

				for (uint32 CompactBoneIndex = 0; CompactBoneIndex < Mapping->NumCompactBones; ++CompactBoneIndex)
				{
					UE::HLSL::FBoneRetargetingData& RetargetingData = DstRetargetingDatas[CompactBoneIndex];
					RetargetingData.RetargetMode  = Mapping->RetargetingTables.Mode[CompactBoneIndex];
					const uint16 AnimBone = Mapping->RetargetingTables.CompactToAnim[CompactBoneIndex];
					const FAnimCompactBoneTable* Table = Mapping->RetargetingTables.AnimCompactBoneTable;
					RetargetingData.AnimBoneIndex = (AnimBone != INVALID_BONE_INDEX && Table && Table->AnimBoneToAnimCompact.IsValidIndex(AnimBone))
						? Table->AnimBoneToAnimCompact[AnimBone]
						: INVALID_BONE_INDEX;
					RetargetingData.bRequiresRefPoseRetarget = Mapping->RetargetingTables.bRequiresRefPoseRetarget;
					RetargetingData.bLockRootBone = CompactBoneIndex == 0 && Mapping->RootMotionMode == EAnimSequenceRootMotionMode::RefPose;
				}
			}
		});

		bExecuteScatterUpload = true;
	}

	if (!ProxyUserDatasToUpload.IsEmpty() && BoneMaskBuffer)
	{
		uint32 NumTotalBoneMaskElements = 0;
		for (const FProxyUserData* UserData : ProxyUserDatasToUpload)
		{
			for (const FProxyUserData::FLOD& LOD : UserData->LODs)
			{
				for (int32 LayerIndex = 0; LayerIndex < LOD.BoneMaskBufferOffsets.Num(); LayerIndex++)
				{
					if (LOD.BoneMaskBufferOffsets[LayerIndex] != FProxyUserData::InvalidBoneMaskOffset)
					{
						NumTotalBoneMaskElements += LOD.BoneTables.NumCompactBones;
					}
				}
			}
		}

		if (NumTotalBoneMaskElements > 0)
		{
			Context.ScatterUploadBuilder.AddPass(GraphBuilder, BoneMaskUploadBuffer, BoneMaskBuffer, NumTotalBoneMaskElements, sizeof(float), TEXT("AnimSequenceTransformProvider.BoneMasks"),
				[this](FRDGScatterUploader& ScatterUploader)
			{
				for (const FProxyUserData* UserData : ProxyUserDatasToUpload)
				{
					for (const FProxyUserData::FLOD& LOD : UserData->LODs)
					{
						const uint32 NumCompactBones = LOD.BoneTables.NumCompactBones;

						for (int32 LayerIndex = 0; LayerIndex < LOD.BoneMaskBufferOffsets.Num(); LayerIndex++)
						{
							const uint32 MaskOffset = LOD.BoneMaskBufferOffsets[LayerIndex];
							if (MaskOffset == FProxyUserData::InvalidBoneMaskOffset)
							{
								continue;
							}

							const UBlendProfile* BlendMask = UserData->BlendProfiles[LayerIndex];
							check(BlendMask);

							const uint32 AllocationIndex = MaskOffset / sizeof(float);
							TArrayView<float> DstWeights = ScatterUploader.Add_GetRef<float>(AllocationIndex, NumCompactBones);

							for (uint32 CompactBoneIndex = 0; CompactBoneIndex < NumCompactBones; CompactBoneIndex++)
							{
								const uint16 TargetSkeletonBoneIndex = LOD.BoneTables.CompactToTargetSkeleton[CompactBoneIndex];
								DstWeights[CompactBoneIndex] = FMath::Clamp(BlendMask->GetBoneBlendScale(TargetSkeletonBoneIndex), 0.0f, 1.0f);
							}
						}
					}
				}
			});

			bExecuteScatterUpload = true;
		}
	}

	if (NumTotalBoneHierarchyElements > 0)
	{
		Context.ScatterUploadBuilder.AddPass(GraphBuilder, BoneHierarchyUploadBuffer, BoneHierarchyBuffer, NumTotalBoneHierarchyElements, sizeof(UE::HLSL::FBoneHierarchyData), TEXT("AnimSequenceTransformProvider.BoneHierarchy"),
			[this, LODUploadRequests = MoveTemp(LODUploadRequests)](FRDGScatterUploader& ScatterUploader)
		{
			TArray<uint16, SceneRenderingAllocator> CompactToTransform;

			for (const FLODUploadRequest& Request : LODUploadRequests)
			{
				FProxyUserData::FLOD& LOD = Request.LOD;
				TConstArrayView<FBoneIndexType> BoneMap = Request.ExtensionProxy.GetBoneMap();
				const FBoneTables& BoneTables = LOD.BoneTables;

				TArrayView<UE::HLSL::FBoneHierarchyData> DstBuffer = ScatterUploader.Add_GetRef<UE::HLSL::FBoneHierarchyData>(LOD.BoneMapBufferAllocation.Offset, LOD.BoneMapBufferAllocation.Count);

				CompactToTransform.Init(INVALID_BONE_INDEX, BoneTables.NumCompactBones);

				for (uint32 TransformIndex = 0; TransformIndex < (uint32)BoneMap.Num(); ++TransformIndex)
				{
					const uint16 CompactBoneIndex = BoneTables.MeshToCompact[BoneMap[TransformIndex]];

					if (CompactBoneIndex != INVALID_BONE_INDEX)
					{
						CompactToTransform[CompactBoneIndex] = TransformIndex;
					}
				}

				for (uint32 CompactBoneIndex = 0; CompactBoneIndex < BoneTables.NumCompactBones; ++CompactBoneIndex)
				{
					DstBuffer[CompactBoneIndex] = UE::HLSL::FBoneHierarchyData
					{
						  .ParentIndex    = (uint16)BoneTables.CompactToParent[CompactBoneIndex]
						, .TransformIndex = (uint16)CompactToTransform[CompactBoneIndex]
					};
				}

				WriteMirrorTableData(DstBuffer, LOD);
			}
		});

		bExecuteScatterUpload = true;
	}

	if (bExecuteScatterUpload)
	{
		Context.ScatterUploadBuilder.Execute(Context.GraphBuilder);
	}

	FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(Scene.GetShaderPlatform());

	RDG_EVENT_SCOPE_STAT(GraphBuilder, AnimSequenceTransformProvider, "AnimSequenceTransformProvider");

	if (!BoundsRequests.IsEmpty())
	{
		if (SequenceTransformBuffer && RetargetingDataBuffer && BoundsBoneBuffer && BoundsShapeBuffer && BoundsSequenceBuffer)
		{
			AddBoundsDispatch(GraphBuilder, BoundsRequests, SequenceTransformBuffer, RetargetingDataBuffer, BoneHierarchyBuffer, BoundsBoneBuffer, BoundsShapeBuffer, BoundsSequenceBuffer, FailedBoundsRequests);
		}
		else
		{
			// Nothing was dispatched, so ask for these fits again rather than leaving them in flight.
			for (const FBoundsDispatchRequest& Request : BoundsRequests)
			{
				Request.ProxyUserData->BoundsFits.RequeuePass(static_cast<int32>(Request.SlotIndex), Request.bOppositeMirror, Request.Generation);
			}
		}
	}

	CompleteFailedBoundsFits(FailedBoundsRequests);

	struct FApplyBoundsDispatch
	{
		int32 InstanceSceneDataOffset;
		int32 NumInstances;
		uint32 NumTrackEntries;
		uint32 BaseOffset;
		const FProxyUserData* ProxyUserData;
	};

	TArray<FApplyBoundsDispatch, SceneRenderingAllocator> PerSequenceDispatches;
	TArray<FApplyBoundsDispatch, SceneRenderingAllocator> PerPoseDispatches;
	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		FInstancedSkinningSceneExtensionProxy* ExtensionProxy = static_cast<FInstancedSkinningSceneExtensionProxy*>(Context.Proxies[Indirection.Index]);
		FProxyUserData& ProxyUserData = static_cast<FProxyUserData&>(ExtensionProxy->GetUserDataChecked());
		const FPrimitiveSceneInfo* Primitive = Context.Primitives[Indirection.Index];

		if (ProxyUserData.PerSequenceBounds.Count > 0)
		{
				PerSequenceDispatches.Add({
				Primitive->GetInstanceSceneDataOffset(),
				Primitive->GetNumInstanceSceneDataEntries(),
				ProxyUserData.PerSequenceBounds.Count,
				ProxyUserData.PerSequenceBounds.BaseOffset,
				&ProxyUserData
			});
		}
		else if (ProxyUserData.PerPoseBounds.Count > 0)
		{
			PerPoseDispatches.Add({
				Primitive->GetInstanceSceneDataOffset(),
				Primitive->GetNumInstanceSceneDataEntries(),
				ProxyUserData.PerPoseBounds.Count,
				ProxyUserData.PerPoseBounds.BaseOffset,
				&ProxyUserData
			});
		}
	}

	FGPUSceneWriteDelegateParams GPUSceneWriteParams;
	if (!PerSequenceDispatches.IsEmpty() || !PerPoseDispatches.IsEmpty())
	{
		const bool bSkipBarriers = true;
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		GPUSceneWriteParams.GPUSceneWriterUB = Scene.GPUScene.GetWriteParameters(GraphBuilder, &GPUSceneWriteParams.GPUWriteParams, bSkipBarriers);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	{
		FEvaluateAndApplyPerSequenceBoundsParameters* PassParameters = GraphBuilder.AllocParameters<FEvaluateAndApplyPerSequenceBoundsParameters>();
		PassParameters->Evaluate.RetargetingDataBuffer = RetargetingDataBuffer ? GraphBuilder.CreateSRV(RetargetingDataBuffer) : nullptr;
		PassParameters->Evaluate.SequenceTransformBuffer = SequenceTransformBuffer ? GraphBuilder.CreateSRV(SequenceTransformBuffer) : nullptr;
		PassParameters->Evaluate.LayerHeaderBuffer = GraphBuilder.CreateSRV(LayerHeaderBuffer);
		PassParameters->Evaluate.SamplePoseBuffer = GraphBuilder.CreateSRV(SamplePoseBuffer);
		PassParameters->Evaluate.BoneMapBuffer = GraphBuilder.CreateSRV(BoneHierarchyBuffer);
		PassParameters->Evaluate.BoneMaskBuffer = GraphBuilder.CreateSRV(BoneMaskBuffer);
		PassParameters->Evaluate.BoundsShapeBuffer = GraphBuilder.CreateSRV(BoundsShapeBuffer);
		PassParameters->Evaluate.BoundsShapeRangeBuffer = GraphBuilder.CreateSRV(BoundsShapeRangeBuffer);
		PassParameters->Evaluate.BoundsHeaderDataBuffer = GraphBuilder.CreateSRV(BoundsHeaderDataBuffer);
		PassParameters->Evaluate.BoundsTrackResultUAV = BoundsTrackResultUAV;
		PassParameters->Evaluate.SkinningTransformBufferUAV = GetCompressedBoneTransformUAV(GraphBuilder, Context.TransformBuffer);
		if (!PerSequenceDispatches.IsEmpty())
		{
			PassParameters->Apply.BoundsSequenceReferenceBuffer = GraphBuilder.CreateSRV(BoundsSequenceReferenceBuffer);
			PassParameters->Apply.BoundsSequenceBuffer = GraphBuilder.CreateSRV(BoundsSequenceBuffer);
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			PassParameters->Apply.GPUSceneWriterParameters = GPUSceneWriteParams.GPUWriteParams;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		}

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("EvaluateConcatenateScatter"),
			PassParameters,
			ERDGPassFlags::Compute,
			[ShaderMap, PassParameters, PerSequenceDispatches = MoveTemp(PerSequenceDispatches), &DispatchGroups](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
		{
			if (!PerSequenceDispatches.IsEmpty())
			{
				TShaderMapRef<FApplyPerSequenceBoundsCS> ApplyShader(ShaderMap);
				for (const FApplyBoundsDispatch& Dispatch : PerSequenceDispatches)
				{
					PassParameters->Apply.InstanceSceneDataOffset = Dispatch.InstanceSceneDataOffset;
					PassParameters->Apply.NumInstances = Dispatch.NumInstances;
					PassParameters->Apply.NumTrackEntries = Dispatch.NumTrackEntries;
					PassParameters->Apply.ResultBaseOffset = Dispatch.BaseOffset;
					FComputeShaderUtils::Dispatch(RHICmdList, ApplyShader, PassParameters->Apply, FComputeShaderUtils::GetGroupCount(Dispatch.NumInstances, 64));
				}
			}

			for (const auto& [Key, Group] : DispatchGroups)
			{
				FEvaluateConcatenateScatterCS::FPermutationDomain Permutation;
				Permutation.Set<FEvaluateConcatenateScatterCS::FBonesPerGroupDim>(Group.GroupSize);
				Permutation.Set<FEvaluateConcatenateScatterCS::FSingleLayerDim>(Group.NumLayers == 1);
				Permutation.Set<FEvaluateConcatenateScatterCS::FMeshSpaceBlend>(Group.MeshSpaceMask != 0);
				Permutation.Set<FEvaluateConcatenateScatterCS::FDynamicBounds>(Group.bDynamicBounds);
				Permutation.Set<FEvaluateConcatenateScatterCS::FPoseMirroring>(Group.bHasPoseMirroring);
				TShaderMapRef<FEvaluateConcatenateScatterCS> ComputeShader(ShaderMap, Permutation);

				PassParameters->Evaluate.NumTotalHeaders = Group.NumHeaders;
				PassParameters->Evaluate.HeaderBaseOffset = Group.HeaderBaseOffset;
				PassParameters->Evaluate.SlotsPerInstance = Group.SlotsPerInstance;
				PassParameters->Evaluate.NumCompactBones = Group.NumCompactBones;
				PassParameters->Evaluate.NumLayers = Group.NumLayers;
				PassParameters->Evaluate.MeshSpaceMask = Group.MeshSpaceMask;
				PassParameters->Evaluate.LayerModeMask = Group.LayerModeMask;

				const uint32 NumGroups = FMath::DivideAndRoundUp(Group.NumHeaders, Group.InstancesPerGroup);
				FComputeShaderUtils::Dispatch(RHICmdList, ComputeShader, PassParameters->Evaluate, FIntVector(NumGroups, 1, 1));
			}
		});
	}

	if (!PerPoseDispatches.IsEmpty())
	{
		FApplyPerPoseBoundsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FApplyPerPoseBoundsCS::FParameters>();
		PassParameters->BoundsTrackResultBuffer = GraphBuilder.CreateSRV(BoundsTrackResultBuffer);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		PassParameters->GPUSceneWriterParameters = GPUSceneWriteParams.GPUWriteParams;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("ApplyPerPoseBounds"),
			PassParameters,
			ERDGPassFlags::Compute,
			[ShaderMap, PassParameters, PerPoseDispatches = MoveTemp(PerPoseDispatches)](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
		{
			TShaderMapRef<FApplyPerPoseBoundsCS> ApplyShader(ShaderMap);
			for (const FApplyBoundsDispatch& Dispatch : PerPoseDispatches)
			{
				PassParameters->InstanceSceneDataOffset = Dispatch.InstanceSceneDataOffset;
				PassParameters->NumInstances = Dispatch.NumInstances;
				PassParameters->NumTrackEntries = Dispatch.NumTrackEntries;
				PassParameters->PerPoseResultBaseOffset = Dispatch.BaseOffset;
				FComputeShaderUtils::Dispatch(RHICmdList, ApplyShader, *PassParameters, FComputeShaderUtils::GetGroupCount(Dispatch.NumInstances, 64));
			}
		});
	}

	EnqueueBoundsReadbacks(GraphBuilder);
}

FAnimSequenceTransformProvider::FBoundsShapeSet FAnimSequenceTransformProvider::BuildBoundsShapeSet(
	const FMapping& Mapping,
	const FBoneTables& BoneTables) const
{
	FBoundsShapeSet ShapeSet;

	const UPhysicsAsset* PhysicsAsset = Mapping.SkinnedAsset ? Mapping.SkinnedAsset->GetPhysicsAsset() : nullptr;
	int32 NumShapes = 0;
	TArray<FAnimSequenceBoundsShape> Shapes;
	ShapeSet.bCanFitBounds = PhysicsAsset
		&& BuildAnimSequenceBoundsShapes(*PhysicsAsset, Mapping.SkinnedAsset->GetRefSkeleton(), BoneTables.MeshToCompact, &Shapes, NumShapes)
		&& NumShapes <= MAX_uint16;

	if (!ShapeSet.bCanFitBounds)
	{
		return ShapeSet;
	}

	ShapeSet.NumShapes = static_cast<uint16>(NumShapes);
	ShapeSet.ShapeRanges.SetNum(BoneTables.NumCompactBones);
	for (UE::HLSL::FBoundsShapeRange& Range : ShapeSet.ShapeRanges)
	{
		Range.FirstShape = 0;
		Range.NumShapes = 0;
	}

	TArray<uint16> DenseToCompact;
	for (const FAnimSequenceBoundsShape& Shape : Shapes)
	{
		uint16 CompactBoneIndex = Shape.CompactBoneIndex;
		while (CompactBoneIndex != INVALID_BONE_INDEX)
		{
			if (!DenseToCompact.Contains(CompactBoneIndex))
			{
				DenseToCompact.Add(CompactBoneIndex);
			}

			CompactBoneIndex = BoneTables.CompactToParent.IsValidIndex(CompactBoneIndex)
				? BoneTables.CompactToParent[CompactBoneIndex]
				: INVALID_BONE_INDEX;
		}
	}

	ShapeSet.NumDenseBones = static_cast<uint16>(DenseToCompact.Num());
	if (ShapeSet.NumDenseBones == 0 || DenseToCompact.Num() > MAX_uint16)
	{
		ShapeSet.bCanFitBounds = false;
		ShapeSet.NumShapes = 0;
		return ShapeSet;
	}

	ShapeSet.DenseBoneData.SetNum(DenseToCompact.Num());
	for (int32 DenseIndex = 0; DenseIndex < DenseToCompact.Num(); ++DenseIndex)
	{
		const uint16 CompactBoneIndex = DenseToCompact[DenseIndex];
		const uint16 CompactParent = BoneTables.CompactToParent.IsValidIndex(CompactBoneIndex)
			? BoneTables.CompactToParent[CompactBoneIndex]
			: INVALID_BONE_INDEX;
		const int32 DenseParent = DenseToCompact.Find(CompactParent);
		checkf(DenseParent == INDEX_NONE || (DenseParent >= 0 && DenseParent < DenseToCompact.Num()),
			TEXT("Invalid bounds parent index: dense=%d parent=%d count=%d"), DenseIndex, DenseParent, DenseToCompact.Num());
		ShapeSet.DenseBoneData[DenseIndex] = uint32(CompactBoneIndex) | (uint32(DenseParent == INDEX_NONE ? INVALID_BONE_INDEX : DenseParent) << 16);
	}

	TArray<int32> OrderedShapeIndices;
	OrderedShapeIndices.Reserve(NumShapes);
	for (int32 CompactBoneIndex = 0; CompactBoneIndex < static_cast<int32>(BoneTables.NumCompactBones); ++CompactBoneIndex)
	{
		UE::HLSL::FBoundsShapeRange& Range = ShapeSet.ShapeRanges[CompactBoneIndex];
		Range.FirstShape = OrderedShapeIndices.Num();
		for (int32 ShapeIndex = 0; ShapeIndex < NumShapes; ++ShapeIndex)
		{
			if (Shapes[ShapeIndex].CompactBoneIndex == static_cast<uint16>(CompactBoneIndex))
			{
				OrderedShapeIndices.Add(ShapeIndex);
				++Range.NumShapes;
			}
		}
	}

	ShapeSet.UploadData.SetNum(NumShapes);
	for (int32 OrderedIndex = 0; OrderedIndex < OrderedShapeIndices.Num(); ++OrderedIndex)
	{
		const FAnimSequenceBoundsShape& Source = Shapes[OrderedShapeIndices[OrderedIndex]];
		const int32 DenseBoneIndex = DenseToCompact.Find(Source.CompactBoneIndex);
		check(DenseBoneIndex != INDEX_NONE);

		UE::HLSL::FBoundsShapeData& Dest = ShapeSet.UploadData[OrderedIndex];
		Dest.Rotation[0] = Source.LocalRotation.X;
		Dest.Rotation[1] = Source.LocalRotation.Y;
		Dest.Rotation[2] = Source.LocalRotation.Z;
		Dest.Rotation[3] = Source.LocalRotation.W;
		Dest.Center[0] = Source.LocalCenter.X;
		Dest.Center[1] = Source.LocalCenter.Y;
		Dest.Center[2] = Source.LocalCenter.Z;
		Dest.Scale[0] = Source.LocalScale.X;
		Dest.Scale[1] = Source.LocalScale.Y;
		Dest.Scale[2] = Source.LocalScale.Z;
		Dest.Unused = 0.0f;
		FMemory::Memzero(Dest.Params0, sizeof(Dest.Params0));
		FMemory::Memzero(Dest.Params1, sizeof(Dest.Params1));
		UE::HLSL::SetBoundsShapeBoneIndexAndType(Dest, static_cast<uint32>(DenseBoneIndex), static_cast<uint32>(Source.Type));

		switch (Source.Type)
		{
		case EAnimSequenceBoundsShapeType::Sphere:
			Dest.Params0[0] = Source.Radius0;
			break;
		case EAnimSequenceBoundsShapeType::Box:
			Dest.Params0[0] = Source.BoxDimensions.X;
			Dest.Params0[1] = Source.BoxDimensions.Y;
			Dest.Params0[2] = Source.BoxDimensions.Z;
			break;
		case EAnimSequenceBoundsShapeType::Sphyl:
			Dest.Params0[0] = Source.Radius0;
			Dest.Params0[1] = Source.Length;
			break;
		case EAnimSequenceBoundsShapeType::TaperedCapsule:
			Dest.Params0[0] = Source.Radius0;
			Dest.Params0[1] = Source.Radius1;
			Dest.Params0[2] = Source.Length;
			Dest.Params0[3] = Source.Width;
			break;
		case EAnimSequenceBoundsShapeType::Convex:
			Dest.Params0[0] = Source.ConvexMin.X;
			Dest.Params0[1] = Source.ConvexMin.Y;
			Dest.Params0[2] = Source.ConvexMin.Z;
			Dest.Params1[0] = Source.ConvexMax.X;
			Dest.Params1[1] = Source.ConvexMax.Y;
			Dest.Params1[2] = Source.ConvexMax.Z;
			break;
		default:
			break;
		}
	}

	check(ShapeSet.NumShapes > 0);
	return ShapeSet;
}

uint32 FAnimSequenceTransformProvider::GetBoundsLODIndex(const FProxyUserData& ProxyUserData)
{
	if (ProxyUserData.LODs.IsEmpty())
	{
		return 0u;
	}

	return ProxyUserData.MinLODLevel;
}

void FAnimSequenceTransformProvider::AddBoundsDispatch(
	FRDGBuilder& GraphBuilder,
	const TArray<FBoundsDispatchRequest, SceneRenderingAllocator>& Requests,
	FRDGBuffer* SequenceTransformBuffer,
	FRDGBuffer* RetargetingDataBuffer,
	FRDGBuffer* BoneHierarchyBuffer,
	FRDGBuffer* BoundsBoneBuffer,
	FRDGBuffer* BoundsShapeBuffer,
	FRDGBuffer* BoundsSequenceBuffer,
	TArray<FBoundsDispatchRequest, SceneRenderingAllocator>& OutFailedRequests)
{
	constexpr uint32 MaxBoundsGroupSize = 256;
	constexpr uint32 MaxBoundsInstances = 32;

	if (Requests.IsEmpty())
	{
		return;
	}

#if UE_ENABLE_DEBUG_DRAWING
	TOptional<RenderCaptureInterface::FScopedCapture> BoundsCapture;
	if (IsAnimSequenceTransformProviderBoundsCaptureEnabled())
	{
		BoundsCapture.Emplace(true, GraphBuilder, TEXT("ASTP Bounds"));
	}
#endif

	TMap<uint32, TArray<FBoundsDispatchRequest, SceneRenderingAllocator>> Buckets;
	for (const FBoundsDispatchRequest& Request : Requests)
	{
		check(Request.ProxyUserData && Request.Mapping && Request.Sequence && Request.BoundsShapeSet);
		const uint32 NumDenseBones = Request.BoundsShapeSet->NumDenseBones;
		if (!ensureMsgf(NumDenseBones > 0 && NumDenseBones <= MaxBoundsGroupSize,
			TEXT("AnimSequenceTransformProvider bounds mapping has %u dense bones; supported range is 1 to %u"), NumDenseBones, MaxBoundsGroupSize))
		{
			OutFailedRequests.Add(Request);
			continue;
		}

		Buckets.FindOrAdd(NumDenseBones).Add(Request);
	}

	FRDGBufferSRVRef SequenceTransformSRV = GraphBuilder.CreateSRV(SequenceTransformBuffer);
	FRDGBufferSRVRef RetargetingDataSRV = GraphBuilder.CreateSRV(RetargetingDataBuffer);
	FRDGBufferSRVRef BoneHierarchySRV = GraphBuilder.CreateSRV(BoneHierarchyBuffer);
	FRDGBufferSRVRef BoundsBoneSRV = GraphBuilder.CreateSRV(BoundsBoneBuffer);
	FRDGBufferSRVRef BoundsShapeSRV = GraphBuilder.CreateSRV(BoundsShapeBuffer);

	struct FBucketInfo
	{
		uint32 RequestOffset = 0;
		uint32 ResultOffset = 0;
		uint32 ResultCount = 0;
		uint32 GroupSize = 0;
		uint32 InstancesPerGroup = 0;
	};
	TMap<uint32, FBucketInfo> BucketInfo;
	uint32 TotalRequestCount = 0;
	for (const auto& Bucket : Buckets)
	{
		FBucketInfo& Info = BucketInfo.Add(Bucket.Key);
		Info.RequestOffset = TotalRequestCount;
		for (const FBoundsDispatchRequest& Request : Bucket.Value)
		{
			Info.ResultCount += Request.Sequence->NumFrames;
		}
		TotalRequestCount += Info.ResultCount;
		Info.ResultOffset = Info.RequestOffset;
	}

	if (TotalRequestCount == 0)
	{
		return;
	}

	FRDGBufferRef AllRequestBuffer = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(UE::HLSL::FBoundsRequest), TotalRequestCount),
		TEXT("AnimSequenceTransformProvider.BoundsRequests"));

	FRDGBufferRef AllResultBuffer = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(UE::HLSL::FBoundsResult), TotalRequestCount),
		TEXT("AnimSequenceTransformProvider.BoundsResults"));

	FRDGBufferUAVRef AllResultUAV = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(AllResultBuffer), ERDGUnorderedAccessViewFlags::SkipBarrier);
	FRDGBufferSRVRef AllRequestSRV = GraphBuilder.CreateSRV(AllRequestBuffer);

	UE::HLSL::FBoundsRequest* Upload = GraphBuilder.AllocPODArray<UE::HLSL::FBoundsRequest>(TotalRequestCount);
	FBoundsReadback Readback;
	Readback.Requests.Reserve(TotalRequestCount);

	for (const auto& Bucket : Buckets)
	{
		const uint32 NumDenseBones = Bucket.Key;
		FBucketInfo& Info = BucketInfo.FindChecked(NumDenseBones);
		const uint32 MaxInstancesPerGroup = FMath::Min(MaxBoundsGroupSize / NumDenseBones, MaxBoundsInstances);

		uint64 BestLaneCount = MAX_uint64;
		for (const uint32 CandidateGroupSize : { 64u, 128u, 256u })
		{
			const uint32 CandidateInstancesPerGroup = FMath::Min(CandidateGroupSize / NumDenseBones, MaxInstancesPerGroup);
			if (CandidateInstancesPerGroup == 0)
			{
				continue;
			}

			const uint64 LaneCount = static_cast<uint64>(FMath::DivideAndRoundUp(Info.ResultCount, CandidateInstancesPerGroup)) * CandidateGroupSize;
			if (LaneCount < BestLaneCount)
			{
				BestLaneCount = LaneCount;
				Info.GroupSize = CandidateGroupSize;
			}
		}

		Info.InstancesPerGroup = FMath::Min(Info.GroupSize / NumDenseBones, MaxInstancesPerGroup);

		uint32 BucketRequestIndex = 0;
		for (const FBoundsDispatchRequest& Request : Bucket.Value)
		{
			// Fits run once at full rate, so every frame is evaluated.
			for (uint32 FrameIndex = 0; FrameIndex < Request.Sequence->NumFrames; ++FrameIndex)
			{
				Readback.Requests.Add(Request);

				UE::HLSL::FBoundsRequest& Header = Upload[Info.RequestOffset + BucketRequestIndex++];
				Header.SequenceTransformBufferOffset = Request.Sequence->BufferAllocation.Offset;
				Header.RetargetingTransformBufferOffset = Request.Mapping->RetargetingTransformBufferOffset;
				Header.RetargetingDataBufferOffset = Request.Mapping->RetargetingDataBufferAllocation.Offset * sizeof(UE::HLSL::FBoneRetargetingData);
				Header.DenseBoneBufferOffset = Request.BoundsShapeSet->DenseBoneBufferAllocation.Offset;
				Header.ShapeBufferOffset = Request.BoundsShapeSet->BufferAllocation.Offset;
				SetBoundsRequestBoneCounts(Header, Request.Sequence->GetNumAnimCompactBones(), NumDenseBones);
				SetBoundsRequestShapeData(Header, Request.BoundsShapeSet->NumShapes, FrameIndex);
				Header.SequenceBoundsOffset = Request.SequenceBounds ? Request.SequenceBounds->Allocation.Offset : ASTP_INVALID_BOUNDS_SEQUENCE_OFFSET;
				const FProxyUserData::FLOD& LOD = Request.ProxyUserData->LODs[Request.Mapping->LODIndex];
				Header.BoneMapBufferOffsetAndMirrorAxis = UE::HLSL::PackBoneMapBufferOffsetAndMirrorAxis(
					LOD.BoneMapBufferOffset * sizeof(uint32),
					LOD.GetMirrorAxisFor(Request.bMirrored));
				Header.NumCompactBones = LOD.BoneTables.NumCompactBones;
			}
		}
	}

	GraphBuilder.QueueBufferUpload(AllRequestBuffer, Upload, TotalRequestCount * sizeof(UE::HLSL::FBoundsRequest), ERDGInitialDataFlags::NoCopy);

	// Many fits can become ready in the same frame, so a bucket can need more thread groups than one dispatch allows.
	const uint32 MaxGroupsPerDispatch = static_cast<uint32>(GRHIMaxDispatchThreadGroupsPerDimension.X);

	for (const auto& Bucket : Buckets)
	{
		const uint32 NumDenseBones = Bucket.Key;
		const FBucketInfo& Info = BucketInfo.FindChecked(NumDenseBones);

		FEvaluateBoundsCS::FPermutationDomain Permutation;
		Permutation.Set<FEvaluateBoundsCS::FBonesPerGroupDim>(Info.GroupSize);
		Permutation.Set<FEvaluateBoundsCS::FHalfPrecisionDim>(bHalfPrecisionSequences);
		TShaderMapRef<FEvaluateBoundsCS> ComputeShader(GetGlobalShaderMap(Scene.GetShaderPlatform()), Permutation);
		FRDGBufferUAVRef SequenceBoundsUAV = GraphBuilder.CreateUAV(BoundsSequenceBuffer);

		using namespace UE::AnimSequenceTransformProvider;
		for (const FBoundsDispatchChunk& Chunk : SplitBoundsDispatch(Info.ResultCount, Info.InstancesPerGroup, MaxGroupsPerDispatch))
		{
			FEvaluateBoundsCS::FParameters* Parameters = GraphBuilder.AllocParameters<FEvaluateBoundsCS::FParameters>();
			Parameters->NumBoundsRequests = Chunk.NumRequests;
			Parameters->RequestBaseOffset = Info.RequestOffset + Chunk.FirstRequest;
			Parameters->ResultBaseOffset = Info.ResultOffset + Chunk.FirstRequest;
			Parameters->NumInstancesPerGroup = Info.InstancesPerGroup;
			Parameters->NumDenseBonesPerInstance = NumDenseBones;
			Parameters->SequenceTransformBuffer = SequenceTransformSRV;
			Parameters->RetargetingDataBuffer = RetargetingDataSRV;
			Parameters->BoneMapBuffer = BoneHierarchySRV;
			Parameters->BoundsBoneBuffer = BoundsBoneSRV;
			Parameters->BoundsShapeBuffer = BoundsShapeSRV;
			Parameters->BoundsRequestBuffer = AllRequestSRV;
			Parameters->BoundsResultBuffer = AllResultUAV;
			Parameters->SequenceBoundsUAV = SequenceBoundsUAV;

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("AnimSequenceTransformProvider.EvaluateBounds(%u Bones, %u Instances/Group, %u Requests)", NumDenseBones, Info.InstancesPerGroup, Chunk.NumRequests),
				ERDGPassFlags::Compute,
				ComputeShader,
				Parameters,
				FIntVector(Chunk.NumGroups, 1, 1));
		}
	}

	Readback.Buffer = MakeUnique<FRHIGPUBufferReadback>(TEXT("AnimSequenceTransformProvider.BoundsReadback"));
	Readback.ResultBuffer = GraphBuilder.ConvertToExternalBuffer(AllResultBuffer);
	Readback.NumResults = TotalRequestCount;
	BoundsReadbacks.Add(MoveTemp(Readback));
}

void FAnimSequenceTransformProvider::EnqueueBoundsReadbacks(FRDGBuilder& GraphBuilder)
{
	for (FBoundsReadback& Readback : BoundsReadbacks)
	{
		if (Readback.bCopyEnqueued || !Readback.ResultBuffer.IsValid())
		{
			continue;
		}

		Readback.bCopyEnqueued = true;

		FRDGBufferRef ResultBuffer = GraphBuilder.RegisterExternalBuffer(Readback.ResultBuffer);
				AddEnqueueCopyPass(
			GraphBuilder,
			Readback.Buffer.Get(),
			ResultBuffer,
			Readback.NumResults * sizeof(UE::HLSL::FBoundsResult));
	}
}

void FAnimSequenceTransformProvider::PollBoundsReadbacks()
{
	using namespace UE::AnimSequenceTransformProvider;

	for (int32 ReadbackIndex = BoundsReadbacks.Num() - 1; ReadbackIndex >= 0; --ReadbackIndex)
	{
		FBoundsReadback& Pending = BoundsReadbacks[ReadbackIndex];
		if (!Pending.Buffer->IsReady())
		{
			continue;
		}

		TArray<FBoundsDispatchRequest, SceneRenderingAllocator> Requests = MoveTemp(Pending.Requests);
		TArray<UE::HLSL::FBoundsResult, SceneRenderingAllocator> ResultCopy;
		const uint32 ReadbackResultCount = Pending.NumResults;
		if (ReadbackResultCount > 0)
		{
			const UE::HLSL::FBoundsResult* Results = static_cast<const UE::HLSL::FBoundsResult*>(Pending.Buffer->Lock(ReadbackResultCount * sizeof(UE::HLSL::FBoundsResult)));
			ResultCopy.Append(Results, ReadbackResultCount);
			Pending.Buffer->Unlock();
		}
		BoundsReadbacks.RemoveAtSwap(ReadbackIndex);

		// One entry was queued per sampled frame; entries of the same fit are contiguous.
		const auto IsSameFit = [&Requests](int32 PreviousIndex, int32 Index)
		{
			const FBoundsDispatchRequest& Previous = Requests[PreviousIndex];
			const FBoundsDispatchRequest& Request = Requests[Index];
			return Previous.ProxyUserData == Request.ProxyUserData
				&& Previous.Instance == Request.Instance
				&& Previous.SlotIndex == Request.SlotIndex
				&& Previous.Generation == Request.Generation
				&& Previous.bOppositeMirror == Request.bOppositeMirror;
		};

		const auto GetEntryBounds = [&ResultCopy](int32 Index, FBox& OutBounds)
		{
			if (!ResultCopy.IsValidIndex(Index))
			{
				return false;
			}

			const UE::HLSL::FBoundsResult& Result = ResultCopy[Index];
			const bool bValid = FMath::IsFinite(Result.Min[0])
				&& FMath::IsFinite(Result.Min[1])
				&& FMath::IsFinite(Result.Min[2])
				&& FMath::IsFinite(Result.Max[0])
				&& FMath::IsFinite(Result.Max[1])
				&& FMath::IsFinite(Result.Max[2])
				&& Result.Min[0] <= Result.Max[0]
				&& Result.Min[1] <= Result.Max[1]
				&& Result.Min[2] <= Result.Max[2];
			if (bValid)
			{
				OutBounds = FBox(
					FVector(Result.Min[0], Result.Min[1], Result.Min[2]),
					FVector(Result.Max[0], Result.Max[1], Result.Max[2]));
			}
			return bValid;
		};

		TArray<FBoundsFitRun> Runs;
		ReduceBoundsFitEntries(Requests.Num(), IsSameFit, GetEntryBounds, Runs);
		CompleteBoundsFits(Requests, Runs);
	}
}

void FAnimSequenceTransformProvider::CompleteBoundsFits(
	TConstArrayView<FBoundsDispatchRequest> Requests,
	TConstArrayView<UE::AnimSequenceTransformProvider::FBoundsFitRun> Runs)
{
	struct FBoundsResultBatch
	{
		TWeakObjectPtr<UAnimSequenceTransformProviderDataInstance> Instance;
		TArray<FAnimSequenceTransformProviderBoundsResult> Results;
	};

	TArray<FBoundsResultBatch> Batches;
	for (const UE::AnimSequenceTransformProvider::FBoundsFitRun& Run : Runs)
	{
		const FBoundsDispatchRequest& Request = Requests[Run.FirstEntry];
		if (Request.ProxyUserData)
		{
			Request.ProxyUserData->CompleteBoundsFitPass(static_cast<int32>(Request.SlotIndex), Request.Generation, Request.bOppositeMirror);
		}

		// Rejected fits are reported too, so the instance stops waiting on a generation the renderer has finished.
		if (!Request.Instance.IsValid())
		{
			continue;
		}

		int32 BatchIndex = Batches.IndexOfByPredicate([&Request](const FBoundsResultBatch& Batch)
		{
			return Batch.Instance == Request.Instance;
		});

		if (BatchIndex == INDEX_NONE)
		{
			BatchIndex = Batches.AddDefaulted();
			Batches[BatchIndex].Instance = Request.Instance;
		}

		FAnimSequenceTransformProviderBoundsResult& OutResult = Batches[BatchIndex].Results.AddDefaulted_GetRef();
		OutResult.Bounds = Run.bAccepted ? FBoxSphereBounds(Run.Bounds) : FBoxSphereBounds(ForceInitToZero);
		OutResult.SequenceIndex = static_cast<int32>(Request.SlotIndex);
		OutResult.Generation = Request.Generation;
		OutResult.bMirrored = Request.bMirrored;
		OutResult.bPoseMirrored = Request.bPoseMirrored;
		OutResult.bHasAcceptedShapes = Run.bAccepted;
	}

	if (!Batches.IsEmpty())
	{
		AsyncTask(ENamedThreads::GameThread, [Batches = MoveTemp(Batches)]() mutable
		{
			for (FBoundsResultBatch& Batch : Batches)
			{
				if (UAnimSequenceTransformProviderDataInstance* InstanceObject = Batch.Instance.Get())
				{
					InstanceObject->EnqueueBoundsFromRenderThread(MoveTemp(Batch.Results));
				}
			}
		});
	}
}

void FAnimSequenceTransformProvider::CompleteFailedBoundsFits(TConstArrayView<FBoundsDispatchRequest> FailedRequests)
{
	TArray<UE::AnimSequenceTransformProvider::FBoundsFitRun> Runs;
	Runs.Reserve(FailedRequests.Num());
	for (int32 RequestIndex = 0; RequestIndex < FailedRequests.Num(); ++RequestIndex)
	{
		UE::AnimSequenceTransformProvider::FBoundsFitRun& Run = Runs.AddDefaulted_GetRef();
		Run.FirstEntry = RequestIndex;
		Run.NumEntries = 1;
		Run.bAccepted = false;
	}

	CompleteBoundsFits(FailedRequests, Runs);
}

FAnimSequenceTransformProvider::FSequenceBounds* FAnimSequenceTransformProvider::AcquirePerSequenceBounds(
	FSequence& Sequence,
	FBoundsShapeSet& ShapeSet,
	const FAnimSequenceTransformProviderRenderSequence& ProviderSequence,
	bool bOppositeMirror,
	bool bPoseMirrored)
{
	const bool bExact = bOppositeMirror ? ProviderSequence.bOppositeMirrorBoundsExact : ProviderSequence.bBoundsExact;
	const FBoxSphereBounds Seed = bOppositeMirror ? ProviderSequence.OppositeMirrorBounds : ProviderSequence.Bounds;
	const FSequenceBoundsKey Key{ &Sequence, &ShapeSet, ProviderSequence.RootMotionMode, ProviderSequence.BoundsRevision, bPoseMirrored };
	TUniquePtr<FSequenceBounds>& Entry = SequenceBoundsRegistry.FindOrAdd(Key);
	const bool bExactSeed = bExact && Seed.SphereRadius > 0.0f;

	if (!Entry)
	{
		Entry = MakeUnique<FSequenceBounds>();
		Entry->RegistryKey = Key;
		Entry->Allocation.Count = 1;
		Entry->Allocation.Offset = BoundsSequenceAllocator.Allocate(1);
		Entry->Seed = Seed;
		Entry->bSeedExact = bExactSeed;
		BoundsSequenceSeeds.SetNum(FMath::Max(BoundsSequenceSeeds.Num(), static_cast<int32>(BoundsSequenceAllocator.GetMaxSize())));
		EncodeBoundsSeed(Entry->Seed, Entry->bSeedExact, BoundsSequenceSeeds[Entry->Allocation.Offset]);
		BoundsSequencesToUpload.Add(Entry.Get());
		bBoundsSequenceSeedsDirty = true;
	}
	else if (bExactSeed && (!Entry->bSeedExact
		|| !Entry->Seed.Origin.Equals(Seed.Origin)
		|| !Entry->Seed.BoxExtent.Equals(Seed.BoxExtent)
		|| !FMath::IsNearlyEqual(Entry->Seed.SphereRadius, Seed.SphereRadius)))
	{
		Entry->Seed = Seed;
		Entry->bSeedExact = true;
		EncodeBoundsSeed(Entry->Seed, Entry->bSeedExact, BoundsSequenceSeeds[Entry->Allocation.Offset]);
		BoundsSequencesToUpload.Add(Entry.Get());
		bBoundsSequenceSeedsDirty = true;
	}

	++Entry->RefCount;
	return Entry.Get();
}

void FAnimSequenceTransformProvider::ReleasePerSequenceBounds(FSequenceBounds& SequenceBounds)
{
	check(SequenceBounds.RefCount > 0);
	if (--SequenceBounds.RefCount > 0)
	{
		return;
	}

	BoundsSequenceAllocator.Free(SequenceBounds.Allocation.Offset, SequenceBounds.Allocation.Count);
	if (BoundsSequenceSeeds.IsValidIndex(SequenceBounds.Allocation.Offset))
	{
		BoundsSequenceSeeds[SequenceBounds.Allocation.Offset] = {};
	}
	BoundsSequencesToUpload.Remove(&SequenceBounds);
	SequenceBoundsRegistry.Remove(SequenceBounds.RegistryKey);
}

void FAnimSequenceTransformProvider::AllocateBoundsShapeSpans(FBoundsShapeSet& ShapeSet)
{
	if (!ShapeSet.bCanFitBounds || ShapeSet.NumShapes == 0 || ShapeSet.DenseBoneData.IsEmpty())
	{
		return;
	}

	if (!ShapeSet.BufferAllocation.IsValid())
	{
		ShapeSet.BufferAllocation.Count = ShapeSet.NumShapes;
		ShapeSet.BufferAllocation.Offset = BoundsShapeAllocator.Allocate(ShapeSet.BufferAllocation.Count);
	}

	if (!ShapeSet.DenseBoneBufferAllocation.IsValid())
	{
		ShapeSet.DenseBoneBufferAllocation.Count = ShapeSet.DenseBoneData.Num();
		ShapeSet.DenseBoneBufferAllocation.Offset = BoundsBoneAllocator.Allocate(ShapeSet.DenseBoneBufferAllocation.Count);
	}

	if (!ShapeSet.ShapeRanges.IsEmpty() && !ShapeSet.RangeBufferAllocation.IsValid())
	{
		ShapeSet.RangeBufferAllocation.Count = ShapeSet.ShapeRanges.Num();
		ShapeSet.RangeBufferAllocation.Offset = BoundsShapeRangeAllocator.Allocate(ShapeSet.RangeBufferAllocation.Count);
	}
}

void FAnimSequenceTransformProvider::ReleaseBoundsShapeSpans(FBoundsShapeSet& ShapeSet, const FBoundsShapeRegistryKey& RegistryKey)
{
	if (ShapeSet.BufferAllocation.IsValid())
	{
		BoundsShapeAllocator.Free(ShapeSet.BufferAllocation.Offset, ShapeSet.BufferAllocation.Count);
		ShapeSet.BufferAllocation = {};
	}

	if (ShapeSet.DenseBoneBufferAllocation.IsValid())
	{
		BoundsBoneAllocator.Free(ShapeSet.DenseBoneBufferAllocation.Offset, ShapeSet.DenseBoneBufferAllocation.Count);
		ShapeSet.DenseBoneBufferAllocation = {};
	}

	if (ShapeSet.RangeBufferAllocation.IsValid())
	{
		BoundsShapeRangeAllocator.Free(ShapeSet.RangeBufferAllocation.Offset, ShapeSet.RangeBufferAllocation.Count);
		ShapeSet.RangeBufferAllocation = {};
	}

	BoundsShapeSetsToUpload.Remove(&ShapeSet);
	BoundsShapeRegistry.Remove(RegistryKey);
}

void FAnimSequenceTransformProvider::TryEnqueueBoundsRequest(
	FProxyUserData& ProxyUserData,
	int32 SequenceIndex,
	uint32 LODIndex,
	TArray<FBoundsDispatchRequest, SceneRenderingAllocator>& OutRequests,
	TArray<FBoundsDispatchRequest, SceneRenderingAllocator>& OutFailedRequests,
	bool bOppositeMirror)
{
	using namespace UE::AnimSequenceTransformProvider;

	const FBoundsFitState* FitState = ProxyUserData.BoundsFits.Find(SequenceIndex, bOppositeMirror);
	if (!FitState)
	{
		return;
	}

	FSequence* Sequence = ProxyUserData.Sequences[SequenceIndex];
	const FProxyUserData::FLOD& BoundsLOD = ProxyUserData.LODs[LODIndex];
	const bool bMirrored = (ProxyUserData.SequenceMirrored.IsValidIndex(SequenceIndex)
		&& ProxyUserData.SequenceMirrored[SequenceIndex]) != bOppositeMirror;
	const FMapping* Mapping = ProxyUserData.SequenceToMappingTable[SequenceIndex * ProxyUserData.LODs.Num() + LODIndex];
	const FBoundsShapeSet* BoundsShapeSet = BoundsLOD.BoundsShapeSet;

	FBoundsFitInputs Inputs;
	Inputs.Generation = FitState->Generation;
	Inputs.Stage = FitState->Stage;
	Inputs.bHasSequence = Sequence != nullptr;
	Inputs.bAdditive = Sequence && Sequence->Sequence && Sequence->Sequence->IsValidAdditive();
	Inputs.NumFrames = Sequence ? Sequence->NumFrames : 0u;
	Inputs.bAllFramesResident = Sequence && Sequence->AreFramesUploadedAtStep(1u);
	Inputs.bShapesResident = Mapping && BoundsShapeSet && BoundsShapeSet->IsResident();
	Inputs.bShapesCannotFit = !Mapping || !BoundsShapeSet || !BoundsShapeSet->bCanFitBounds;
	Inputs.bNeedsMirrorTable = BoundsLOD.ShouldMirror(bMirrored);
	Inputs.bMirrorTableResident = BoundsLOD.BoneMapBufferAllocation.IsValid();

	const EBoundsFitDecision Decision = DecideBoundsFit(Inputs);
	if (Decision == EBoundsFitDecision::None)
	{
		return;
	}

	if (Decision == EBoundsFitDecision::Wait)
	{
		// Frames are requested by the upload pass rather than here, because the scatter budget is sized after this point.
		if (Sequence && !Inputs.bAllFramesResident)
		{
			Sequence->bBoundsPending = true;
			Sequence->bBoundsUploadDemand = true;
			if (!SequencesToUpload.Contains(Sequence))
			{
				SequencesToUpload.Add(Sequence);
			}
		}
		return;
	}

	verify(ProxyUserData.BoundsFits.StartPass(SequenceIndex, bOppositeMirror, Inputs.Generation));

	const TArray<FSequenceBounds*>& VariantBounds = bOppositeMirror ? ProxyUserData.OppositeMirrorSequenceBounds : ProxyUserData.SequenceBounds;
	FSequenceBounds* SequenceBounds = VariantBounds.IsValidIndex(SequenceIndex) ? VariantBounds[SequenceIndex] : nullptr;

	FBoundsDispatchRequest& Request = Decision == EBoundsFitDecision::Dispatch ? OutRequests.AddDefaulted_GetRef() : OutFailedRequests.AddDefaulted_GetRef();
	Request.ProxyUserData = &ProxyUserData;
	Request.Instance = ProxyUserData.BoundsOwner;
	Request.Sequence = Sequence;
	// A released per-sequence entry has nothing to write into; the fit still produces the instance result.
	Request.SequenceBounds = SequenceBounds && SequenceBounds->Allocation.IsValid() ? SequenceBounds : nullptr;
	Request.Mapping = Mapping;
	Request.BoundsShapeSet = BoundsShapeSet;
	Request.SlotIndex = static_cast<uint32>(SequenceIndex);
	Request.Generation = Inputs.Generation;
	Request.bMirrored = bMirrored;
	Request.bOppositeMirror = bOppositeMirror;
	Request.bPoseMirrored = BoundsLOD.ShouldMirror(bMirrored);

	if (Sequence)
	{
		Sequence->bBoundsPending = false;
	}
}
