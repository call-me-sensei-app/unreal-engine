// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RHIDefinitions.h"
#include "RenderUtils.h"

#if RHI_RAYTRACING

#include "RenderCore.h"
#include "GlobalShader.h"
#include "ShaderParameterStruct.h"
#include "RayTracing/RayTracingScene.h"
#include "RayTracing/RayTracingMaterialHitShaders.h"
#include "RayTracing/RayTracing.h"
#include "RenderGraphUtils.h"
#include "DeferredShadingRenderer.h"
#include "PipelineStateCache.h"
#include "ScenePrivate.h"
#include "ShaderCompilerCore.h"
#include "Lumen/LumenHardwareRayTracingCommon.h"
#include "Nanite/NaniteRayTracing.h"
#include "Lumen/LumenReflections.h"
#include "Lumen/RayTracedTranslucency.h"

static TAutoConsoleVariable<float> CVarLumenHardwareRayTracingSkipBackFaceHitDistance(
	TEXT("r.Lumen.HardwareRayTracing.SkipBackFaceHitDistance"),
	5.0f,
	TEXT("Distance to trace with backface culling enabled, useful when the Ray Tracing geometry doesn't match the GBuffer (Nanite Proxy geometry)."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<float> CVarLumenHardwareRayTracingSkipTwoSidedHitDistance(
	TEXT("r.Lumen.HardwareRayTracing.SkipTwoSidedHitDistance"),
	1.0f,
	TEXT("When the SkipBackFaceHitDistance is enabled, the first two-sided material hit within this distance will be skipped. This is useful for avoiding self-intersections with the Nanite fallback mesh on foliage, as SkipBackFaceHitDistance doesn't work on two sided materials."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

IMPLEMENT_UNIFORM_BUFFER_STRUCT(FLumenHardwareRayTracingUniformBufferParameters, "LumenHardwareRayTracingUniformBuffer");

void FDeferredShadingSceneRenderer::SetupLumenHardwareRayTracingUniformBuffer(FViewInfo& View)
{
	FLumenHardwareRayTracingUniformBufferParameters LumenHardwareRayTracingUniformBufferParameters;
	LumenHardwareRayTracingUniformBufferParameters.SkipBackFaceHitDistance	= CVarLumenHardwareRayTracingSkipBackFaceHitDistance.GetValueOnRenderThread();
	LumenHardwareRayTracingUniformBufferParameters.SkipTwoSidedHitDistance	= CVarLumenHardwareRayTracingSkipTwoSidedHitDistance.GetValueOnRenderThread();
	LumenHardwareRayTracingUniformBufferParameters.SkipTranslucent			= LumenReflections::UseTranslucentRayTracing(View) || RayTracedTranslucency::IsEnabled(View) ? 0.0f : 1.0f;
	LumenHardwareRayTracingUniformBufferParameters.DiffuseColorBoost		= 1.0f / FMath::Max(View.FinalPostProcessSettings.LumenDiffuseColorBoost, 1.0f);
	View.LumenHardwareRayTracingUniformBuffer = TUniformBufferRef<FLumenHardwareRayTracingUniformBufferParameters>::CreateUniformBufferImmediate(LumenHardwareRayTracingUniformBufferParameters, UniformBuffer_SingleFrame);
}

uint32 CalculateLumenHardwareRayTracingUserData(const FRayTracingMeshCommand& MeshCommand, bool bDynamicGeometry)
{
	return (MeshCommand.MaterialShaderIndex & LUMEN_MATERIAL_SHADER_INDEX_MASK)
		| (((bDynamicGeometry != 0) & 0x01) << 27)
		| (((MeshCommand.bAlphaMasked != 0) & 0x01) << 28)
		| (((MeshCommand.bCastRayTracedShadows != 0) & 0x01) << 29)
		| (((MeshCommand.bTwoSided != 0) & 0x01) << 30)
		| (((MeshCommand.bIsTranslucent != 0) & 0x01) << 31);
}

// TODO: This should be moved into FRayTracingScene and used as a base for other effects. There is not need for it to be Lumen specific.
FRDGBufferRef FDeferredShadingSceneRenderer::SetupLumenHardwareRayTracingHitGroupBuffer(FRDGBuilder& GraphBuilder, TConstArrayView<FRayTracingShaderBindingData> VisibleRayTracingShaderBindings)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FDeferredShadingSceneRenderer::BuildLumenHardwareRayTracingHitGroupData);

	const uint32 NumTotalSegments = FMath::Max(Scene->RayTracingSBT.GetNumGeometrySegments(), 1u);

	FRDGUploadData<Lumen::FHitGroupRootConstants> HitGroupData(GraphBuilder, NumTotalSegments);

	// if buffer is persistent then dirty bindings could be used to perform partial update
	const int32 NumTotalShaderBindings = VisibleRayTracingShaderBindings.Num();

	if(NumTotalShaderBindings > 0)
	{
		const int32 TargetBindingsPerTask = 512;

		const int32 NumThreads = FMath::Min<int32>(FTaskGraphInterface::Get().GetNumWorkerThreads(), CVarRHICmdWidth.GetValueOnRenderThread());
		const FParallelTaskRanges TaskRanges(NumTotalShaderBindings, FMath::Min(NumThreads, FMath::DivideAndRoundUp(NumTotalShaderBindings, TargetBindingsPerTask)));

		for (int32 TaskIndex = 0; TaskIndex < TaskRanges.NumTasks; ++TaskIndex)
		{
			const FRayTracingShaderBindingData* RTShaderBindings = VisibleRayTracingShaderBindings.GetData() + TaskRanges.GetFirstItem(TaskIndex);
			const uint32 NumBindings = TaskRanges.GetNumItems(TaskIndex);

			GraphBuilder.AddSetupTask([RTShaderBindings, NumBindings, HitGroupData, &RayTracingMeshCommands = Scene->CachedRayTracingMeshCommands]()
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(BuildLumenHardwareRayTracingHitGroupDataTask);

					for (uint32 BindingIndex = 0; BindingIndex < NumBindings; ++BindingIndex)
					{
						const FRayTracingShaderBindingData& RTShaderBinding = RTShaderBindings[BindingIndex];
						const FRayTracingMeshCommand& MeshCommand = RTShaderBinding.GetRayTracingMeshCommand(RayTracingMeshCommands);

						// Only store hit group data for a single shader slot per material
						// NOTE: InstanceContributionToHitGroupIndex stored in instance data is also divided by RAY_TRACING_NUM_SHADER_SLOTS in the shader
						const uint32 HitGroupIndex = RTShaderBinding.SBTRecordIndex / RAY_TRACING_NUM_SHADER_SLOTS;
						HitGroupData[HitGroupIndex].UserData = CalculateLumenHardwareRayTracingUserData(MeshCommand, RTShaderBinding.bDynamicRayTracingGeometry);
					}
				});
		}
	}
	
	return CreateStructuredBuffer(GraphBuilder, TEXT("LumenHardwareRayTracingHitDataBuffer"), HitGroupData);
}

#endif // RHI_RAYTRACING