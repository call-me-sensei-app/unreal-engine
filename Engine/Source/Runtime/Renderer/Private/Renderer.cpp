// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	Renderer.cpp: Renderer module implementation.
=============================================================================*/

#include "CoreMinimal.h"
#include "Misc/CoreMisc.h"
#include "StateStreamCreator.h"
#include "StateStreamDebugRenderer.h"
#include "StateStreamManagerImpl.h"
#include "Stats/Stats.h"
#include "Modules/ModuleManager.h"
#include "Async/TaskGraphInterfaces.h"
#include "EngineDefines.h"
#include "EngineGlobals.h"
#include "RenderingThread.h"
#include "RHIStaticStates.h"
#include "SceneView.h"
#include "RenderTargetPool.h"
#include "PostProcess/SceneRenderTargets.h"
#include "VisualizeTexture.h"
#include "SceneCore.h"
#include "SceneHitProxyRendering.h"
#include "SceneRendering.h"
#include "BasePassRendering.h"
#include "MobileBasePassRendering.h"
#include "TranslucentRendering.h"
#include "RendererModule.h"
#include "GPUBenchmark.h"
#include "SystemSettings.h"
#include "VisualizeTexturePresent.h"
#include "MeshPassProcessor.inl"
#include "DebugViewModeRendering.h"
#if UE_ENABLE_DEBUG_DRAWING
#include "Skinning/AnimSequenceTransformProviderDebugView.h"
#endif
#include "EditorPrimitivesRendering.h"
#include "VisualizeTexturePresent.h"
#include "ScreenSpaceDenoise.h"
#include "VT/VirtualTextureFeedbackResource.h"
#include "VT/VirtualTextureSystem.h"
#include "PostProcess/TemporalAA.h"
#include "CanvasRender.h"
#include "RendererOnScreenNotification.h"
#include "Nanite/NaniteRayTracing.h"
#include "Lumen/Lumen.h"
#include "Lumen/LumenSceneData.h"
#include "VirtualShadowMaps/VirtualShadowMapCacheManager.h"
#include "ScenePrivate.h"
#include "SceneUniformBuffer.h"
#include "SceneRenderTargetParameters.h"
#include "EngineModule.h"
#include "RendererInterface.h"
#include "PrimitiveSceneShaderData.h"
#include "MeshDrawCommandStats.h"
#include "LocalFogVolumeRendering.h"
#include "AmbientLightingVolumeRendering.h"
#include "Rendering/RayTracingGeometryManager.h"
#include "PathTracing.h"
#include "LightFunctionAtlas.h"
#include "SceneRenderBuilder.h"
#include "MeshEdgesRendering.h"
#include "PostProcess/VisualizeColorGrading.h"
#include "MaterialCache/MaterialCacheTagProvider.h"
#include "Skinning/SkinnedMeshDebugView.h"
#include "InstanceDataSceneProxy.h"
#include "SceneViewState.h"
#include "LogRenderer.h"
#include "MaterialCache/MaterialCacheVirtualTextureAllocator.h"

DEFINE_LOG_CATEGORY(LogRenderer);

IMPLEMENT_MODULE(FRendererModule, Renderer);

#if !IS_MONOLITHIC
	// visual studio cannot find cross dll data for visualizers
	// thus as a workaround for now, copy and paste this into every module
	// where we need to visualize SystemSettings
	FSystemSettings* GSystemSettingsForVisualizers = &GSystemSettings;
#endif

static int32 bFlushRenderTargetsOnWorldCleanup = 1;
FAutoConsoleVariableRef CVarFlushRenderTargetsOnWorldCleanup(TEXT("r.bFlushRenderTargetsOnWorldCleanup"), bFlushRenderTargetsOnWorldCleanup, TEXT(""));

static int32 bBindTileMeshDrawingDummyRenderTarget = 0;
static FAutoConsoleVariableRef CVarBindTileMeshDrawingDummyRenderTarget(
	TEXT("r.DrawTileMesh.DummyRT"),
	bBindTileMeshDrawingDummyRenderTarget,
	TEXT("Enable binding of a dummy render target for tile mesh drawing to workaround driver bugs.")
);

#if WITH_STATE_STREAM
class FRendererModule::FRendererStateStreamManager : public FStateStreamManagerImpl
{
public:
	virtual void Game_DebugRender(IStateStreamDebugRenderer& Renderer, uint32 LaneId) override
	{
		FStateStreamManagerImpl::Game_DebugRender(Renderer, LaneId);

		TStringBuilder<1024> DebugLine;

		FScopeLock Lock(&ProxyTypeAndCountLock);
		const int32 NumElementCounts = ProxyTypeAndCount.Num();
		if (NumElementCounts == 0)
		{
			return;
		}
		const float NumElementColumns = FMath::Min(10.0f, NumElementCounts);
		const int32 NumElementRows = FMath::CeilToInt32(NumElementCounts / NumElementColumns);

		// Display the number of elements
		DebugLine.Reset();
		DebugLine.Appendf(TEXT("Num Render proxies = %d"), NumElementCounts);
		Renderer.DrawText(*DebugLine, FColor::Blue);

		// Display per element informations
		auto ElementIterator = ProxyTypeAndCount.CreateConstIterator();
		for (int32 ColumnIndex = 0; ColumnIndex < NumElementColumns; ++ColumnIndex)
		{
			DebugLine.Reset();
			//DebugLine.Appendf(TEXT("%s : "), *DebugName);
			for (int32 RowIndex = 0; RowIndex < NumElementRows; ++RowIndex)
			{
				if (ElementIterator)
				{
					DebugLine.Appendf(TEXT("[%s | %d]"), *ElementIterator.Key().ToString(), ElementIterator.Value());
					//UE_LOGF(LogTemp, Log, "%ls : [%ls | %d]", *DebugName, *ElementIterator.Key(), ElementIterator.Value());
					++ElementIterator;
				}
			}
			Renderer.DrawText(*DebugLine, FColor::Orange);
		}
	}

	FCriticalSection ProxyTypeAndCountLock;
	TMap<FName, uint32> ProxyTypeAndCount;
};
#endif

void FRendererModule::StartupModule()
{
#if MESH_DRAW_COMMAND_STATS
	FMeshDrawCommandStatsManager::CreateInstance();
#endif

	GScreenSpaceDenoiser = IScreenSpaceDenoiser::GetDefaultDenoiser();

	FRendererOnScreenNotification::Get();
#if !defined(UE_COMPILE_VIRTUAL_TEXTURING) || UE_COMPILE_VIRTUAL_TEXTURING
	FVirtualTextureSystem::Initialize();
	FMaterialCacheTagProvider::Initialize();
	FMaterialCacheVirtualTextureAllocator::Initialize();
#endif

#if RHI_RAYTRACING
	GRayTracingGeometryManager = new FRayTracingGeometryManager();

	Nanite::GRayTracingManager.Initialize();
#endif

	StopRenderingThreadDelegate = RegisterStopRenderingThreadDelegate(FStopRenderingThreadDelegate::CreateLambda([this]
	{
		ENQUEUE_RENDER_COMMAND(FSceneRendererCleanUp)(
			[](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder::WaitForAsyncDeleteTask();
			FSceneRenderBuilder::WaitForAsyncDeleteTask();
		});
	}));

	static TAutoConsoleVariable<int32> CVarReleaseCachesOnMemoryPressure(
		TEXT("r.Mobile.ReleaseCachesOnMemoryPressure"),
		(PLATFORM_IOS || PLATFORM_ANDROID) ? 1 : 0,
		TEXT("When enabled, releases persistent VSM physical pools and Lumen surface cache atlases when ApplicationShouldUnloadResourcesDelegate fires (backgrounding / critical memory pressure). Rebuilt cleanly on resume."),
		ECVF_Default);

	MemoryTrimDelegateHandle = FCoreDelegates::ApplicationShouldUnloadResourcesDelegate.AddLambda([this]()
	{
		if (!IsInGameThread())
		{
			return;
		}
		static const auto CVarRelease = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.Mobile.ReleaseCachesOnMemoryPressure"));
		if (!CVarRelease || CVarRelease->GetValueOnGameThread() == 0)
		{
			return;
		}
		static double LastCacheReleaseTime = -100.0;
		const double NowSeconds = FPlatformTime::Seconds();
		if ((NowSeconds - LastCacheReleaseTime) < 30.0)
		{
			return;
		}
		LastCacheReleaseTime = NowSeconds;
		for (FSceneInterface* SceneInterface : AllocatedScenes)
		{
			if (FScene* Scene = static_cast<FScene*>(SceneInterface))
			{
				ENQUEUE_RENDER_COMMAND(FSceneReleaseCachesOnMemoryPressure)(
					[Scene](FRHICommandListImmediate& RHICmdList)
					{
						if (FVirtualShadowMapArrayCacheManager* VSMCache = Scene->GetVirtualShadowMapCache())
						{
							VSMCache->ReleasePhysicalPoolsOnMemoryPressure();
						}
						for (FLumenSceneDataIterator LumenSceneData = Scene->GetLumenSceneDataIterator(); LumenSceneData; ++LumenSceneData)
						{
							LumenSceneData->ReleaseAtlas();
						}
					});
			}
		}
	});

	// Needs to run on startup, after static init.
	GIdentityPrimitiveUniformBuffer.InitContents();
	GDistanceCullFadedInUniformBuffer.InitContents();
	GDitherFadedInUniformBuffer.InitContents();

#if RHI_RAYTRACING && WITH_EDITOR
	if (FApp::CanEverRender() && !FApp::IsUnattended())
	{
		FCoreDelegates::GetOnPostEngineInit().AddLambda([]() {
			// We add this step via the PostEngineInit delegate so that it can run after PostInitRHI has run,
			// and the rendering thread has been started so that we are able to create RTPSOs.
			// For now, we only attempt to create the PathTracer RTPSO as it is the most expensive to compile by far.
			// See UE-190955 for example timings.
			PreparePathTracingRTPSO();
		});
	}
#endif

	if (FApp::CanEverRender() && !FApp::IsUnattended())
	{
		FCoreDelegates::GetOnPostEngineInit().AddLambda([]()
		{
			InitMeshEdgesViewExtension();
			InitSkinnedMeshDebugViewExtension();
			InitVisualizeColorGradingExtension();
#if UE_ENABLE_DEBUG_DRAWING
			FAnimSequenceTransformProviderDebugView::Init();
#endif
		});
	}

#if WITH_STATE_STREAM
	StateStreamManager = new FRendererStateStreamManager();
	FStateStreamCreator::RegisterStateStreams(FStateStreamRegisterContext{*StateStreamManager});
	//uint32 RenderCommandsLane = StateStreamManager->Game_CreateLane(); // Create the lane that non-tick based render commands can be stored in
	//check(RenderCommandsLane == 0);(void)RenderCommandsLane;
#endif
}

void FRendererModule::ShutdownModule()
{
#if UE_ENABLE_DEBUG_DRAWING
	FAnimSequenceTransformProviderDebugView::Shutdown();
#endif

	if (MemoryTrimDelegateHandle.IsValid())
	{
		FCoreDelegates::ApplicationShouldUnloadResourcesDelegate.Remove(MemoryTrimDelegateHandle);
		MemoryTrimDelegateHandle.Reset();
	}

	UnregisterStopRenderingThreadDelegate(StopRenderingThreadDelegate);

#if WITH_STATE_STREAM
	delete StateStreamManager;
#endif

#if RHI_RAYTRACING
	Nanite::GRayTracingManager.Shutdown();

	delete GRayTracingGeometryManager;
	GRayTracingGeometryManager = nullptr;
#endif

#if !defined(UE_COMPILE_VIRTUAL_TEXTURING) || UE_COMPILE_VIRTUAL_TEXTURING
	FVirtualTextureSystem::Shutdown();
	FMaterialCacheTagProvider::Shutdown();
	FMaterialCacheVirtualTextureAllocator::Shutdown();
#endif
	FRendererOnScreenNotification::TearDown();

	// Free up the memory of the default denoiser. Responsibility of the plugin to free up theirs.
	delete IScreenSpaceDenoiser::GetDefaultDenoiser();

	// Free up global resources in Lumen
	Lumen::Shutdown();

	VisualizeLightShape::Shutdown();

	void CleanupOcclusionSubmittedFence();
	CleanupOcclusionSubmittedFence();
}

void FRendererModule::OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources, bool bWorldChanged)
{
	FSceneInterface* Scene = World->Scene;
	ENQUEUE_RENDER_COMMAND(OnWorldCleanup)(
	[Scene, bWorldChanged](FRHICommandListImmediate& RHICmdList)
	{
		if(bFlushRenderTargetsOnWorldCleanup > 0)
		{
			GRenderTargetPool.FreeUnusedResources();
		}
		if(bWorldChanged && Scene)
		{
			Scene->OnWorldCleanup();
		}
	});

}

#if WITH_STATE_STREAM
IStateStreamManager* FRendererModule::GetStateStreamManager()
{
	return StateStreamManager;
}

void FRendererModule::DebugLogRenderProxies(FName Type, uint32 Num)
{
	FScopeLock Lock(&StateStreamManager->ProxyTypeAndCountLock);
	StateStreamManager->ProxyTypeAndCount.FindOrAdd(Type, 0) += Num;
}
#endif

void FRendererModule::InitializeSystemTextures(FRHICommandListImmediate& RHICmdList)
{
	GSystemTextures.InitializeTextures(RHICmdList, GMaxRHIFeatureLevel);
}

BEGIN_SHADER_PARAMETER_STRUCT(FDrawTileMeshPassParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceCullingDrawParams, InstanceCullingDrawParams)
	SHADER_PARAMETER_STRUCT_INCLUDE(FVirtualShadowMapSamplingParameters, VirtualShadowMap)
	SHADER_PARAMETER_STRUCT_REF(FReflectionCaptureShaderData, ReflectionCapture)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FDebugViewModePassUniformParameters, DebugViewMode)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FTranslucentBasePassUniformParameters, TranslucentBasePass)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FOpaqueBasePassUniformParameters, OpaqueBasePass)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileBasePassUniformParameters, MobileBasePass)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(LightFunctionAtlas::FMobileLightFunctionAtlasUniformParameters, MobileLightFunctionAtlas)	// null unless r.Mobile.LightFunctionAtlas
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

FSceneUniformBuffer* FRendererModule::CreateSinglePrimitiveSceneUniformBuffer(FRDGBuilder& GraphBuilder, const FViewInfo& SceneView, FMeshBatch& Mesh)
{
	return CreateSinglePrimitiveSceneUniformBuffer(GraphBuilder, SceneView.FeatureLevel, Mesh);
}

FSceneUniformBuffer* FRendererModule::CreateSinglePrimitiveSceneUniformBuffer(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type FeatureLevel, FMeshBatch& Mesh)
{
	return CreateSinglePrimitiveSceneUniformBuffer(GraphBuilder, nullptr, FeatureLevel, Mesh);
}

FSceneUniformBuffer* FRendererModule::CreateSinglePrimitiveSceneUniformBuffer(FRDGBuilder& GraphBuilder, const FPrimitiveSceneProxy* PrimitiveSceneProxy, ERHIFeatureLevel::Type FeatureLevel, FMeshBatch& Mesh)
{
	FSceneUniformBuffer& SceneUniforms = *GraphBuilder.AllocObject<FSceneUniformBuffer>();

	if (Mesh.VertexFactory->SupportsGPUScene(FeatureLevel))
	{
		FMeshBatchElement& MeshElement = Mesh.Elements[0];

		checkf(Mesh.Elements.Num() == 1, TEXT("Only 1 batch element currently supported by CreateSinglePrimitiveSceneUniformBuffer"));
		checkf(MeshElement.PrimitiveUniformBuffer == nullptr, TEXT("CreateSinglePrimitiveSceneUniformBuffer does not currently support an explicit primitive uniform buffer on vertex factories which manually fetch primitive data.  Use PrimitiveUniformBufferResource instead."));

		if (MeshElement.PrimitiveUniformBufferResource)
		{
			checkf(MeshElement.NumInstances == 1, TEXT("CreateSinglePrimitiveSceneUniformBuffer does not currently support instancing"));
			// Force PrimitiveId to be 0 in the shader
			MeshElement.PrimitiveIdMode = PrimID_ForceZero;

			// Set the LightmapID to 0, since that's where our light map data resides for this primitive
			FPrimitiveUniformShaderParameters PrimitiveParams = *(const FPrimitiveUniformShaderParameters*)MeshElement.PrimitiveUniformBufferResource->GetContents();
			PrimitiveParams.LightmapDataIndex = 0;
			PrimitiveParams.LightmapUVIndex = 0;

			// Set up reference to the single-instance 
			PrimitiveParams.InstanceSceneDataOffset = 0;
			PrimitiveParams.NumInstanceSceneDataEntries = 1;
			PrimitiveParams.InstancePayloadDataOffset = INDEX_NONE;
			PrimitiveParams.InstancePayloadDataStride = 0;

			FRDGBufferRef InstancePayloadDataBuffer = nullptr;

			uint32 InstancePayloadFlags = 0;
			uint32 CustomDataCount = 0;
			float InstanceRandomID = 0.0f;

			// If a primitive scene proxy is provided, add any extra instance data that this proxy needs.
			if(PrimitiveSceneProxy)
			{
				if (const FInstanceSceneDataBuffers* InstanceSceneDataBuffersPtr = PrimitiveSceneProxy->GetInstanceSceneDataBuffers())
				{
					checkf(InstanceSceneDataBuffersPtr->GetNumInstances() == 1, TEXT("CreateSinglePrimitiveSceneUniformBuffer does not currently support instancing"));

					FInstanceUploadInfo InstanceUploadInfo;
					InstanceUploadInfo.SetInstancePayloadData(InstanceSceneDataBuffersPtr);
					
					uint32 PayloadFloat4Size = InstanceUploadInfo.CalculatePayloadStrideFloat4();
					if (PayloadFloat4Size > 0)
					{
						TArray<FVector4f, SceneRenderingAllocator> InstanceUploadInfoBufferData = GraphBuilder.AllocArray<FVector4f>();
						InstanceUploadInfoBufferData.SetNum(PayloadFloat4Size);
						InstanceUploadInfo.WritePayloadData(InstanceUploadInfoBufferData, 0);
						InstancePayloadDataBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("InstancePayloadDataBuffer"), TConstArrayView<FVector4f>(InstanceUploadInfoBufferData));

						PrimitiveParams.InstancePayloadDataOffset = 0;
						PrimitiveParams.InstancePayloadDataStride = PayloadFloat4Size;

						InstancePayloadFlags = InstanceUploadInfo.InstanceFlags;
						CustomDataCount = InstanceUploadInfo.InstanceCustomDataCount;
					}
				}
			}
			
			// Now we just need to fill out the first entry of primitive data in a buffer and bind it
			FPrimitiveSceneShaderData PrimitiveSceneData(PrimitiveParams);

			// Also fill out correct single-primitive instance data, derived from the primitive.
			FInstanceSceneShaderData InstanceSceneData{};
			InstanceSceneData.BuildInternal
			(
				0 /* Primitive Id */,
				0 /* Relative Instance Id */,
				InstancePayloadFlags /* Payload Data Flags */,
				INVALID_LAST_UPDATE_FRAME,
				CustomDataCount /* Custom Data Count */,
				0.0f /* Random ID */,
				PrimitiveParams.LocalToRelativeWorld,
				true,
				FInstanceSceneShaderData::SupportsCompressedTransforms()
			);

			// Set up the parameters for the LightmapSceneData from the given LCI data 
			FPrecomputedLightingUniformParameters LightmapParams;
			GetPrecomputedLightingParameters(FeatureLevel, LightmapParams, Mesh.LCI);
			FLightmapSceneShaderData LightmapSceneData(LightmapParams);

			FRDGBufferRef PrimitiveSceneDataBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("PrimitiveSceneDataBuffer"), TConstArrayView<FVector4f>(PrimitiveSceneData.Data));
			FRDGBufferRef LightmapSceneDataBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("LightmapSceneDataBuffer"), TConstArrayView<FVector4f>(LightmapSceneData.Data));
			FRDGBufferRef InstanceSceneDataBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("InstanceSceneDataBuffer"), TConstArrayView<FVector4f>(InstanceSceneData.Data));
			InstancePayloadDataBuffer = InstancePayloadDataBuffer ? InstancePayloadDataBuffer : GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(FVector4f));
			FRDGBufferRef DummyBufferLight = GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, sizeof(FLightSceneData));

			FGPUSceneResourceParameters ShaderParameters;
			ShaderParameters.GPUScenePrimitiveSceneData = GraphBuilder.CreateSRV(PrimitiveSceneDataBuffer);
			ShaderParameters.GPUSceneInstanceSceneData = GraphBuilder.CreateSRV(InstanceSceneDataBuffer);
			ShaderParameters.GPUSceneInstancePayloadData = GraphBuilder.CreateSRV(InstancePayloadDataBuffer);
			ShaderParameters.GPUSceneLightmapData = GraphBuilder.CreateSRV(LightmapSceneDataBuffer);
			ShaderParameters.GPUSceneLightData = GraphBuilder.CreateSRV(DummyBufferLight);
			ShaderParameters.CommonParameters.GPUSceneMaxAllocatedInstanceId = 1;
			ShaderParameters.CommonParameters.GPUSceneMaxPersistentPrimitiveIndex = 1;
			ShaderParameters.CommonParameters.GPUSceneInstanceDataTileSizeLog2 = 0;
			ShaderParameters.CommonParameters.GPUSceneInstanceDataTileSizeMask = 1;
			ShaderParameters.CommonParameters.GPUSceneInstanceDataTileStride = 0;
	
			SceneUniforms.Set(SceneUB::GPUScene, ShaderParameters);
		}
	}

	return &SceneUniforms;
}

TRDGUniformBufferRef<FInstanceCullingGlobalUniforms> FRendererModule::CreateSinglePrimitiveInstanceCullingUniformBuffer(FRDGBuilder& GraphBuilder, FStaticShaderPlatform ShaderPlatform, FMeshBatch& Mesh)
{
	if (!PlatformGPUSceneUsesUniformBufferView(ShaderPlatform) ||
		!Mesh.VertexFactory->SupportsGPUScene(GetMaxSupportedFeatureLevel(ShaderPlatform)))
	{
		return FInstanceCullingContext::CreateDummyInstanceCullingUniformBuffer(GraphBuilder);
	}

	FMeshBatchElement& MeshElement = Mesh.Elements[0];
	checkf(Mesh.Elements.Num() == 1, TEXT("Only 1 batch element currently supported by CreateSinglePrimitiveInstanceCullingUniformBuffer"));
	checkf(MeshElement.PrimitiveUniformBuffer == nullptr, TEXT("CreateSinglePrimitiveInstanceCullingUniformBuffer does not currently support an explicit primitive uniform buffer on vertex factories which manually fetch primitive data.  Use PrimitiveUniformBufferResource instead."));

	FInstanceCullingGlobalUniforms* InstanceCullingGlobalUniforms = GraphBuilder.AllocParameters<FInstanceCullingGlobalUniforms>();
	FRDGBufferRef DummyBuffer = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, 4);
	InstanceCullingGlobalUniforms->InstanceIdsBuffer = GraphBuilder.CreateSRV(DummyBuffer);
	InstanceCullingGlobalUniforms->PageInfoBuffer = GraphBuilder.CreateSRV(DummyBuffer);
	InstanceCullingGlobalUniforms->BufferCapacity = 0;

	FRDGBufferDesc UBODesc = FRDGBufferDesc::CreateStructuredDesc(16u, (PLATFORM_MAX_UNIFORM_BUFFER_RANGE / 16u));
	UBODesc.Usage |= EBufferUsageFlags::UniformBuffer | EBufferUsageFlags::ShaderResource;
	FRDGBufferRef SinglePrimitiveBuffer = GraphBuilder.CreateBuffer(UBODesc, TEXT("SinglePrimitiveData"));
	FRDGBufferRef SingleInstanceBuffer = GraphBuilder.CreateBuffer(UBODesc, TEXT("SingleInstanceData"));

	// Identity parameters
	FBatchedPrimitiveShaderData PrimitiveShaderData{};
	FBatchedInstanceShaderData InstanceShaderData{};
	if (MeshElement.PrimitiveUniformBufferResource)
	{
		checkf(MeshElement.NumInstances == 1, TEXT("CreateSinglePrimitiveInstanceCullingUniformBuffer does not currently support instancing"));
		// Force PrimitiveId to be 0 in the shader
		MeshElement.PrimitiveIdMode = PrimID_ForceZero;
		FPrimitiveUniformShaderParameters PrimitiveParams = *(const FPrimitiveUniformShaderParameters*)MeshElement.PrimitiveUniformBufferResource->GetContents();
		// Now we just need to fill out the first entry of a batched primitive data in a buffer
		PrimitiveShaderData = FBatchedPrimitiveShaderData(PrimitiveParams);
		InstanceShaderData = FBatchedInstanceShaderData(PrimitiveParams, 0);
	}
	GraphBuilder.QueueBufferUpload(SinglePrimitiveBuffer, PrimitiveShaderData.Data.GetData(), PrimitiveShaderData.Data.Num() * sizeof(FVector4f));
	GraphBuilder.QueueBufferUpload(SingleInstanceBuffer, InstanceShaderData.Data.GetData(), InstanceShaderData.Data.Num() * sizeof(FVector4f));
	
	InstanceCullingGlobalUniforms->BatchedPrimitiveData = GraphBuilder.CreateSRV(SinglePrimitiveBuffer, PF_A32B32G32R32F);
	InstanceCullingGlobalUniforms->BatchedInstanceData = GraphBuilder.CreateSRV(SingleInstanceBuffer, PF_A32B32G32R32F);
	return GraphBuilder.CreateUniformBuffer(InstanceCullingGlobalUniforms);
}

static float GetEmissiveMaxValueForPixelFormat(EPixelFormat PixelFormat)
{
	switch (PixelFormat)
	{
	// R11G11B10
	case PF_FloatR11G11B10:
	case PF_FloatRGB:
		return 64512.0f; // Max10BitsFloat

	// FP16
	case PF_FloatRGBA:
	case PF_G16R16F:
	case PF_G16R16F_FILTER:
	case PF_R16F:
	case PF_R16F_FILTER:
		return FFloat16::MaxF16Float;

	// FP32
	//case PF_R32_FLOAT:
	//case PF_G32R32F:
	//case PF_A32B32G32R32F:
	//default:
		// fall through
	}

	return UE_MAX_FLT; // default for FP32 and all other formats for now
}

void FRendererModule::DrawTileMesh(FCanvasRenderContext& RenderContext, FMeshPassProcessorRenderState& DrawRenderState, const FSceneView& SceneView, FMeshBatch& Mesh, bool bIsHitTesting, const FHitProxyId& HitProxyId, bool bUse128bitRT)
{
	if (!GUsingNullRHI)
	{
		// Create an FViewInfo so we can initialize its RHI resources
		//@todo - reuse this view for multiple tiles, this is going to be slow for each tile
		FViewInfo& View = *RenderContext.Alloc<FViewInfo>(&SceneView);
		View.ViewRect = View.UnscaledViewRect;
		FViewFamilyInfo* ViewFamily = RenderContext.Alloc<FViewFamilyInfo>(*SceneView.Family);
		ViewFamily->Views.Add(&View);
		ViewFamily->AllViews.Add(&View);
		View.Family = ViewFamily;

		// When rendering tiles, this may be to render data in a URenderTargetTexture. In this case we should not clamp so that all the expected values setup by the artists go through.
		if (RenderContext.GetRenderTarget())
		{
			View.MaterialMaxEmissiveValue = GetEmissiveMaxValueForPixelFormat(RenderContext.GetRenderTarget()->Desc.Format);
		}

		// Default init of SceneTexturesConfig will take extents from FSceneTextureExtentState.  We want the view extents, so explicitly
		// set that.  This will bypass scene texture extent caching logic, but this code path doesn't allocate scene textures (it renders
		// directly to RenderContext.GetRenderTarget()), so caching is irrelevant for purposes of avoiding render target pool thrashing.
		InitializeSceneTexturesConfig(ViewFamily->SceneTexturesConfig, *ViewFamily, View.ViewRect.Size());

		const auto FeatureLevel = View.GetFeatureLevel();
		const EShadingPath ShadingPath = GetFeatureLevelShadingPath(FeatureLevel);

		FScene* Scene = ViewFamily->Scene ? ViewFamily->Scene->GetRenderScene() : nullptr;

		Mesh.MaterialRenderProxy->UpdateUniformExpressionCacheIfNeeded(FeatureLevel);
		FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions();

		FRDGBuilder& GraphBuilder = RenderContext.GraphBuilder;
		
		FSceneUniformBuffer& SceneUniforms = *CreateSinglePrimitiveSceneUniformBuffer(GraphBuilder, FeatureLevel, Mesh);

		if (!FRDGSystemTextures::IsValid(GraphBuilder))
		{
			FRDGSystemTextures::Create(GraphBuilder);
		}

		const FMaterial& MeshMaterial = Mesh.MaterialRenderProxy->GetIncompleteMaterialWithFallback(FeatureLevel);
#if !defined(UE_COMPILE_VIRTUAL_TEXTURING) || UE_COMPILE_VIRTUAL_TEXTURING
		// Materials sampling VTs need FVirtualTextureSystem to be updated before being rendered.
		// Note that we any VTs dependent on having a SceneRenderer (eg RVT) cannot be warmed up here.
		const bool bUseVirtualTexturing = UseVirtualTexturing(View.GetShaderPlatform()) && !MeshMaterial.GetUniformVirtualTextureExpressions().IsEmpty();
		if (bUseVirtualTexturing)
		{
			FVirtualTextureUpdateSettings Settings;
			Settings.EnableThrottling(false);
			FVirtualTextureSystem::Get().Update(GraphBuilder, FeatureLevel, nullptr, Settings);
			FMaterialCacheTagProvider::Get().Update(GraphBuilder);

			VirtualTextureFeedbackBegin(GraphBuilder, TArrayView<const FViewInfo>(&View, 1), RenderContext.GetViewportRect().Size());
		}
#endif

		View.InitRHIResources();
		View.ForwardLightingResources.SetUniformBuffer(CreateDummyForwardLightUniformBuffer(GraphBuilder, View.GetShaderPlatform()));
		View.ForwardLightingResources.SetShadowUniformBuffer(CreateDummyForwardDirLightShadowUniformBuffer(GraphBuilder));
		SetDummyLocalFogVolumeForView(GraphBuilder, View);
		SetDummyAmbientLightingVolumeForView(GraphBuilder, View);

		// Create a disabled LightFunctionAtlas to be able to render base pass.
		LightFunctionAtlas::FLightFunctionAtlas LightFunctionAtlas;
		LightFunctionAtlas::FLightFunctionAtlasSceneData LightFunctionAtlasSceneData;
		LightFunctionAtlas.ClearEmptySceneFrame(&View, 0u, &LightFunctionAtlasSceneData);

		TUniformBufferRef<FReflectionCaptureShaderData> EmptyReflectionCaptureUniformBuffer;

		{
			FReflectionCaptureShaderData EmptyData;
			EmptyReflectionCaptureUniformBuffer = TUniformBufferRef<FReflectionCaptureShaderData>::CreateUniformBufferImmediate(EmptyData, UniformBuffer_SingleFrame);
		}

		RDG_EVENT_SCOPE(GraphBuilder, "DrawTileMesh");

		auto* PassParameters = GraphBuilder.AllocParameters<FDrawTileMeshPassParameters>();
		PassParameters->RenderTargets[0] = FRenderTargetBinding(RenderContext.GetRenderTarget(), ERenderTargetLoadAction::ELoad, /*MipIndex*/0, RenderContext.GetSliceIndex());
		PassParameters->View = View.GetShaderParameters();
		PassParameters->InstanceCullingDrawParams.Scene = SceneUniforms.GetBuffer(GraphBuilder);
		PassParameters->InstanceCullingDrawParams.InstanceCulling = FInstanceCullingContext::CreateDummyInstanceCullingUniformBuffer(GraphBuilder);
		PassParameters->ReflectionCapture = EmptyReflectionCaptureUniformBuffer;
		PassParameters->VirtualShadowMap = FVirtualShadowMapArray::CreateDummySamplingParameters(GraphBuilder);

		// FORT-702555, FORT-819709 It is done to workaround a GLES driver bug on old Adreno 6xx drivers.
		if (IsAndroidOpenGLESPlatform(ViewFamily->GetShaderPlatform()) && bBindTileMeshDrawingDummyRenderTarget)
		{
			// Unfortunately, this unused render-target should match the size of actually
			// used one to be GL spec conformant. It states the following:
			// "If the attachment sizes are not all identical, the results of rendering are de-
			// fined only within the largest area that can fit in all of the attachments."
			// Hence, this fix hogs some memory.
			FSceneTexturesConfig& Config = ViewFamily->SceneTexturesConfig;
			FRDGTextureDesc RenderTargetDesc = FRDGTextureDesc::Create2D(Config.Extent, PF_R16F, FClearValueBinding(FLinearColor::Transparent), TexCreate_RenderTargetable | TexCreate_ShaderResource | TexCreate_InputAttachmentRead);
			FRDGTextureRef DummyRenderTarget = GraphBuilder.CreateTexture(RenderTargetDesc, TEXT("DummyTileMeshRT"));
			PassParameters->RenderTargets[1] = FRenderTargetBinding(DummyRenderTarget, ERenderTargetLoadAction::ENoAction);
		}

		// Disable parallel setup tasks since we are only processing one mesh (not worth the task launch cost).
		const bool bForceStereoInstancingOff = false;
		const bool bForceParallelSetupOff = true;

		// handle translucent material blend modes, not relevant in MaterialTexCoordScalesAnalysis since it outputs the scales.
		if (ViewFamily->GetDebugViewShaderMode() == DVSM_OutputMaterialTextureScales)
		{
#if WITH_DEBUG_VIEW_MODES
			// make sure we are doing opaque drawing
			DrawRenderState.SetBlendState(TStaticBlendState<>::GetRHI());
			
			// is this path used on mobile?
			if (ShadingPath == EShadingPath::Deferred)
			{
				PassParameters->DebugViewMode = CreateDebugViewModePassUniformBuffer(GraphBuilder, View, nullptr);

				AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("OutputMaterialTextureScales"), PassParameters, View, RenderContext.GetViewportRect(), RenderContext.GetScissorRect(),
					[Scene, &View, &Mesh](FMeshPassDrawListContext* InDrawListContext)
				{
					FDebugViewModeMeshProcessor PassMeshProcessor(
						Scene,
						View.GetFeatureLevel(),
						&View,
						false,
						InDrawListContext);
					const uint64 DefaultBatchElementMask = ~0ull;
					PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);

				}, bForceStereoInstancingOff, bForceParallelSetupOff);
			}
#endif // WITH_DEBUG_VIEW_MODES
		}
		else if (IsTranslucentBlendMode(MeshMaterial))
		{
			if (ShadingPath == EShadingPath::Deferred)
			{
				if (TranslucentRenderStateNeedsStencilMask(MeshMaterial, ETranslucencyPass::TPT_AllTranslucency))
				{
					// SetTranslucentRenderState will select a depth-stencil state that writes stencil mask bits, bind a transient depth-stencil sink to absorb the stencil writes (mirrors AddEditorPrimitivePass).
					FRDGTextureDesc DepthStencilSinkDesc = FRDGTextureDesc::Create2D(
						RenderContext.GetRenderTarget()->Desc.Extent,
						PF_DepthStencil,
						FClearValueBinding::DepthFar,
						TexCreate_DepthStencilTargetable);

					FRDGTextureRef DepthStencilSink = GraphBuilder.CreateTexture(DepthStencilSinkDesc, TEXT("DrawTileMesh.DepthStencilSink"));

					// Fast clear for depth tests to work not cause black pixel due to uninitialised depth texture.
					AddClearDepthStencilPass(GraphBuilder, DepthStencilSink);

					PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(
						DepthStencilSink,
						ERenderTargetLoadAction::ELoad,
						ERenderTargetLoadAction::ELoad,
						FExclusiveDepthStencil::DepthRead_StencilWrite);
				}

				PassParameters->TranslucentBasePass = CreateTranslucentBasePassUniformBuffer(GraphBuilder, Scene, View);

				AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("TranslucentDeferred"), PassParameters, View, RenderContext.GetViewportRect(), RenderContext.GetScissorRect(),
					[Scene, &View, &Mesh, DrawRenderState, bUse128bitRT](FMeshPassDrawListContext* DynamicMeshPassContext)
				{
					FBasePassMeshProcessor PassMeshProcessor(
						EMeshPass::BasePass,
						Scene,
						View.GetFeatureLevel(),
						&View,
						DrawRenderState,
						DynamicMeshPassContext,
						bUse128bitRT ? FBasePassMeshProcessor::EFlags::bRequires128bitRT : FBasePassMeshProcessor::EFlags::None,
						ETranslucencyPass::TPT_AllTranslucency);

					const uint64 DefaultBatchElementMask = ~0ull;
					PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);
				}, bForceStereoInstancingOff, bForceParallelSetupOff);
			}
			else // Mobile
			{
				PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Translucent, EMobileSceneTextureSetupMode::None);
				PassParameters->MobileLightFunctionAtlas = LightFunctionAtlas::CreateMobileForwardUniformBuffer(GraphBuilder, View, false);

				AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("TranslucentMobile"), PassParameters, View, RenderContext.GetViewportRect(), RenderContext.GetScissorRect(),
					[Scene, &View, DrawRenderState, &Mesh](FDynamicPassMeshDrawListContext* DynamicMeshPassContext)
				{
					FMobileBasePassMeshProcessor PassMeshProcessor(
						EMeshPass::TranslucencyAll,
						Scene,
						&View,
						DrawRenderState,
						DynamicMeshPassContext,
						FMobileBasePassMeshProcessor::EFlags::None,
						ETranslucencyPass::TPT_AllTranslucency);

					const uint64 DefaultBatchElementMask = ~0ull;
					PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);
				}, bForceStereoInstancingOff, bForceParallelSetupOff);
			}
		}
		// handle opaque materials
		else
		{
			// make sure we are doing opaque drawing
			DrawRenderState.SetBlendState(TStaticBlendState<>::GetRHI());

			// draw the mesh
			if (bIsHitTesting)
			{
				ensureMsgf(HitProxyId == Mesh.BatchHitProxyId, TEXT("Only Mesh.BatchHitProxyId is used for hit testing."));

#if WITH_EDITOR
				AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("HitTesting"), PassParameters, View, RenderContext.GetViewportRect(), RenderContext.GetScissorRect(),
					[Scene, &View, DrawRenderState, &Mesh](FDynamicPassMeshDrawListContext* DynamicMeshPassContext)
				{
					FHitProxyMeshProcessor PassMeshProcessor(
						Scene,
						&View,
						false,
						DrawRenderState,
						DynamicMeshPassContext);

					const uint64 DefaultBatchElementMask = ~0ull;
					PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);
				}, bForceStereoInstancingOff, bForceParallelSetupOff);
#endif
			}
			else
			{
				if (ShadingPath == EShadingPath::Deferred)
				{
					const int32 ViewIndex = 0;
					const bool bEnableSkylight = Scene ? Scene->ShouldRenderSkylightInBasePass(/*bIsTranslucent*/false) : true;
					PassParameters->OpaqueBasePass = CreateOpaqueBasePassUniformBuffer(GraphBuilder, View, ViewIndex, {}, {}, bEnableSkylight);

					AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("OpaqueDeferred"), PassParameters, View, RenderContext.GetViewportRect(), RenderContext.GetScissorRect(),
						[Scene, &View, DrawRenderState, &Mesh, bUse128bitRT](FDynamicPassMeshDrawListContext* DynamicMeshPassContext)
					{
						FBasePassMeshProcessor PassMeshProcessor(
							EMeshPass::BasePass,
							Scene,
							View.GetFeatureLevel(),
							&View,
							DrawRenderState,
							DynamicMeshPassContext,
							bUse128bitRT ? FBasePassMeshProcessor::EFlags::bRequires128bitRT : FBasePassMeshProcessor::EFlags::None);

						const uint64 DefaultBatchElementMask = ~0ull;
						PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);
					});
				}
				else // Mobile
				{
					PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Opaque, EMobileSceneTextureSetupMode::None);
					PassParameters->MobileLightFunctionAtlas = LightFunctionAtlas::CreateMobileForwardUniformBuffer(GraphBuilder, View, false);

					AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("OpaqueMobile"), PassParameters, View, RenderContext.GetViewportRect(), RenderContext.GetScissorRect(),
						[Scene, &View, DrawRenderState, &Mesh](FDynamicPassMeshDrawListContext* DynamicMeshPassContext)
					{
						FMobileBasePassMeshProcessor PassMeshProcessor(
							EMeshPass::BasePass,
							Scene,
							&View,
							DrawRenderState,
							DynamicMeshPassContext,
							FMobileBasePassMeshProcessor::EFlags::CanReceiveCSM | FMobileBasePassMeshProcessor::EFlags::ForcePassDrawRenderState);

						const uint64 DefaultBatchElementMask = ~0ull;
						PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);
					}, bForceStereoInstancingOff, bForceParallelSetupOff);
				}
			}
		}

#if !defined(UE_COMPILE_VIRTUAL_TEXTURING) || UE_COMPILE_VIRTUAL_TEXTURING
		if (bUseVirtualTexturing)
		{
			VirtualTexture::EndFeedback(GraphBuilder);
		}
#endif
	}
}

void FRendererModule::DebugLogOnCrash()
{
	GVisualizeTexture.DebugLogOnCrash();
	
	GEngine->Exec(NULL, TEXT("rhi.DumpMemory"), *GLog);

	// execute on main thread
	{
		struct FTest
		{
			void Thread()
			{
				GEngine->Exec(NULL, TEXT("Mem FromReport"), *GLog);
			}
		} Test;

		DECLARE_CYCLE_STAT(TEXT("FSimpleDelegateGraphTask.DumpDataAfterCrash"),
			STAT_FSimpleDelegateGraphTask_DumpDataAfterCrash,
			STATGROUP_TaskGraphTasks);

		FSimpleDelegateGraphTask::CreateAndDispatchWhenReady(
			FSimpleDelegateGraphTask::FDelegate::CreateRaw(&Test, &FTest::Thread),
			GET_STATID(STAT_FSimpleDelegateGraphTask_DumpDataAfterCrash), nullptr, ENamedThreads::GameThread
		);
	}
}

void FRendererModule::GPUBenchmark(FSynthBenchmarkResults& InOut, float WorkScale)
{
	check(IsInGameThread());

	FSceneViewInitOptions ViewInitOptions;
	FIntRect ViewRect(0, 0, 1, 1);

	FBox LevelBox(FVector(-UE_OLD_WORLD_MAX), FVector(+UE_OLD_WORLD_MAX));	// LWC_TODO: Scale to renderable world bounds?
	ViewInitOptions.SetViewRectangle(ViewRect);

	// Initialize Projection Matrix and ViewMatrix since FSceneView initialization is doing some math on them.
	// Otherwise it trips NaN checks.
	const FVector ViewPoint = LevelBox.GetCenter();
	ViewInitOptions.ViewOrigin = FVector(ViewPoint.X, ViewPoint.Y, 0.0f);
	ViewInitOptions.ViewRotationMatrix = FMatrix(
		FPlane(1, 0, 0, 0),
		FPlane(0, -1, 0, 0),
		FPlane(0, 0, -1, 0),
		FPlane(0, 0, 0, 1));

	const FVector::FReal ZOffset = UE_OLD_WORLD_MAX;
	ViewInitOptions.ProjectionMatrix = FReversedZOrthoMatrix(
		LevelBox.GetSize().X / 2.f,
		LevelBox.GetSize().Y / 2.f,
		0.5f / ZOffset,
		ZOffset
		);

	FSceneView DummyView(ViewInitOptions);
	FlushRenderingCommands();
	FSynthBenchmarkResults* InOutPtr = &InOut;
	ENQUEUE_RENDER_COMMAND(RendererGPUBenchmarkCommand)(
		[DummyView, WorkScale, InOutPtr](FRHICommandListImmediate& RHICmdList)
		{
			RendererGPUBenchmark(RHICmdList, *InOutPtr, DummyView, WorkScale);
		});
	FlushRenderingCommands();
}

void FRendererModule::ResetSceneTextureExtentHistory()
{
	::ResetSceneTextureExtentHistory();
}

static void VisualizeTextureExec( const TCHAR* Cmd, FOutputDevice &Ar )
{
	check(IsInGameThread());
	FlushRenderingCommands();
	GVisualizeTexture.ParseCommands(Cmd, Ar);
}

extern void NaniteStatsFilterExec(const TCHAR* Cmd, FOutputDevice& Ar);

static bool RendererExec( UWorld* InWorld, const TCHAR* Cmd, FOutputDevice& Ar )
{
#if SUPPORTS_VISUALIZE_TEXTURE
	if (FParse::Command(&Cmd, TEXT("VisualizeTexture")) || FParse::Command(&Cmd, TEXT("Vis")))
	{
		VisualizeTextureExec(Cmd, Ar);
		return true;
	}
#endif //SUPPORTS_VISUALIZE_TEXTURE
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	if (FParse::Command(&Cmd, TEXT("DumpUnbuiltLightInteractions")))
	{
		InWorld->Scene->DumpUnbuiltLightInteractions(Ar);
		return true;
	}
	else if (FParse::Command(&Cmd, TEXT("NaniteStats")))
	{
		NaniteStatsFilterExec(Cmd, Ar);
		return true;
	}
	else if(FParse::Command(&Cmd, TEXT("r.RHI.Name")))
	{
		Ar.Logf( TEXT( "Running on the %s RHI" ), GDynamicRHI 
			? (GDynamicRHI->GetName() ? GDynamicRHI->GetName() : TEXT("<NULL Name>"))
			: TEXT("<NULL DynamicRHI>"));
		return true;
	}
	else if (FParse::Command(&Cmd, TEXT("r.ResetRenderTargetsExtent")))
	{
		ResetSceneTextureExtentHistory();
		Ar.Logf(TEXT("Scene texture extent history reset. Next scene render will reallocate textures at the requested size."));
		return true;
	}
#endif

	return false;
}

ICustomCulling* GCustomCullingImpl = nullptr;

void FRendererModule::RegisterCustomCullingImpl(ICustomCulling* impl)
{
	check(GCustomCullingImpl == nullptr);
	GCustomCullingImpl = impl;
}

void FRendererModule::UnregisterCustomCullingImpl(ICustomCulling* impl)
{
	check(GCustomCullingImpl == impl);
	GCustomCullingImpl = nullptr;
}

FStaticSelfRegisteringExec RendererExecRegistration(RendererExec);

void FRendererModule::ExecVisualizeTextureCmd( const FString& Cmd )
{
	// @todo: Find a nicer way to call this
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	VisualizeTextureExec(*Cmd, *GLog);
#endif
}
