// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InstanceCullingManager.h"
#include "CoreMinimal.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "RHI.h"
#include "ShaderParameterMacros.h"
#include "RenderGraphResources.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "SceneRendering.h"
#include "ScenePrivate.h"
#include "ViewData.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

#include "InstanceCulling/InstanceCullingContext.h"

static int32 GAllowBatchedBuildRenderingCommands = 1;
static FAutoConsoleVariableRef CVarAllowBatchedBuildRenderingCommands(
	TEXT("r.InstanceCulling.AllowBatchedBuildRenderingCommands"),
	GAllowBatchedBuildRenderingCommands,
	TEXT("Whether to allow batching BuildRenderingCommands for GPU instance culling"),
	ECVF_RenderThreadSafe);

FInstanceCullingManager::FInstanceCullingManager(FRDGBuilder& GraphBuilder, const FScene& InScene, FSceneUniformBuffer& InSceneUniforms, FRendererViewDataManager& InViewDataManager)
	: Scene(InScene), GPUScene(InScene.GPUScene), SceneUniforms(InSceneUniforms), ViewDataManager(InViewDataManager)
{
	DummyUniformBuffer = FInstanceCullingContext::CreateDummyInstanceCullingUniformBuffer(GraphBuilder);
	
	for (FViewInfo *ViewInfo : ViewDataManager.GetRegisteredPrimaryViews())
	{
		if (ViewInfo->PrevViewInfo.HZB != nullptr)
		{
			check(IsInRenderingThread());

			ViewPrevHZBs.AddUnique(ViewInfo->PrevViewInfo.HZB);
		}
	}
}

FInstanceCullingManager::~FInstanceCullingManager()
{
}

void FInstanceCullingManager::AllocateViews(int32 NumViews)
{
	return ViewDataManager.AllocateViews(NumViews);
}

int32 FInstanceCullingManager::RegisterView(const Nanite::FPackedViewParams& Params)
{
	return ViewDataManager.RegisterView(Params);
}

void FInstanceCullingManager::RegisterViewStaticMinDepthGrid(int32 ViewId, TConstArrayView<float> GridSlice, uint32 GridDim, float TexelPad, float SpotMinZOverMaxZ)
{
	if (ViewId < 0 || GridDim == 0 || GridSlice.Num() != (int32)(GridDim * GridDim))
	{
		return;
	}

	UE::TUniqueLock Lock(StaticMinDepthMutex);
	if (ViewStaticMinDepthMeta.Num() <= ViewId)
	{
		const int32 OldNum = ViewStaticMinDepthMeta.Num();
		ViewStaticMinDepthMeta.SetNumUninitialized(ViewId + 1);
		for (int32 i = OldNum; i <= ViewId; ++i)
		{
			ViewStaticMinDepthMeta[i] = FUintVector4(0xFFFFFFFFu, 0u, 0u, 0u);
		}
	}

	const uint32 GridOffset = (uint32)StaticMinDepthGridData.Num();
	StaticMinDepthGridData.Append(GridSlice.GetData(), GridSlice.Num());

	uint32 TexelPadBits = 0;
	uint32 SpotRatioBits = 0;
	FMemory::Memcpy(&TexelPadBits, &TexelPad, sizeof(uint32));
	FMemory::Memcpy(&SpotRatioBits, &SpotMinZOverMaxZ, sizeof(uint32));
	ViewStaticMinDepthMeta[ViewId] = FUintVector4(GridOffset, GridDim, TexelPadBits, SpotRatioBits);
}

void FInstanceCullingManager::GetStaticMinDepthBuffers(FRDGBuilder& GraphBuilder, FRDGBufferSRVRef& OutViewMetaSRV, FRDGBufferSRVRef& OutGridDataSRV, uint32& OutNumViews)
{
	UE::TUniqueLock Lock(StaticMinDepthMutex);
	if (ViewStaticMinDepthMeta.IsEmpty() || StaticMinDepthGridData.IsEmpty())
	{
		FRDGBufferRef DummyMeta = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(FUintVector4), FUintVector4(0xFFFFFFFFu, 0u, 0u, 0u));
		FRDGBufferRef DummyGrid = GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(float), 0.0f);
		OutViewMetaSRV = GraphBuilder.CreateSRV(DummyMeta);
		OutGridDataSRV = GraphBuilder.CreateSRV(DummyGrid);
		OutNumViews = 0u;
		return;
	}

	if (!CachedStaticMinDepthMetaBuffer || CachedStaticMinDepthMetaCount != ViewStaticMinDepthMeta.Num() || CachedStaticMinDepthGridCount != StaticMinDepthGridData.Num())
	{
		CachedStaticMinDepthMetaBuffer = CreateStructuredBuffer(
			GraphBuilder,
			TEXT("InstanceCulling.ViewStaticMinDepthMeta"),
			sizeof(FUintVector4),
			ViewStaticMinDepthMeta.Num(),
			ViewStaticMinDepthMeta.GetData(),
			ViewStaticMinDepthMeta.Num() * sizeof(FUintVector4));

		CachedStaticMinDepthGridBuffer = CreateStructuredBuffer(
			GraphBuilder,
			TEXT("InstanceCulling.StaticMinDepthGridData"),
			sizeof(float),
			StaticMinDepthGridData.Num(),
			StaticMinDepthGridData.GetData(),
			StaticMinDepthGridData.Num() * sizeof(float));

		CachedStaticMinDepthMetaCount = ViewStaticMinDepthMeta.Num();
		CachedStaticMinDepthGridCount = StaticMinDepthGridData.Num();
	}

	OutViewMetaSRV = GraphBuilder.CreateSRV(CachedStaticMinDepthMetaBuffer);
	OutGridDataSRV = GraphBuilder.CreateSRV(CachedStaticMinDepthGridBuffer);
	OutNumViews = (uint32)ViewStaticMinDepthMeta.Num();
}


int32 FInstanceCullingManager::GetBinIndex(EBatchProcessingMode Mode, const TRefCountPtr<IPooledRenderTarget>& HZB)
{
	if (Mode == EBatchProcessingMode::UnCulled)
	{
		return 0;
	}

	int32 BinIndex;
	// all contexts without a valid HZB go in the first bin, together with the first view's HZB
	if (!HZB.IsValid())
	{
		return 1;
	}

	if (!ViewPrevHZBs.Find(HZB, BinIndex))
	{
		// error: the HZB is not registered correctly
		return -1;
	}

	// bin 0 is used for EBatchProcessingMode::UnCulled batches
	BinIndex += 1;

	return BinIndex;
}

void FInstanceCullingManager::SetDummyCullingParams(FRDGBuilder& GraphBuilder, FInstanceCullingDrawParams& Parameters)
{
	Parameters.Scene = SceneUniforms.GetBuffer(GraphBuilder);
	Parameters.InstanceCulling = GetDummyInstanceCullingUniformBuffer();

	// Mobile renderer renders several mesh passes in a single RDG pass, however RDG pass can accept only a single FInstanceCullingDrawParams
	// This makes sure that merged culling parameters are always end up in a RDG pass struct for a mobile renderer (see BuildMeshRenderingCommands)
	if (DeferredContext && IsMobilePlatform(Scene.GetShaderPlatform()))
	{
		FInstanceCullingContext::SetDeferredContextCullingParams(*DeferredContext, Parameters);
	}
}

bool FInstanceCullingManager::AllowBatchedBuildRenderingCommands(const FGPUScene& GPUScene)
{
	return GAllowBatchedBuildRenderingCommands != 0 && !FRDGBuilder::IsImmediateMode() && !IsWebGL2ShaderPlatform(GPUScene.GetShaderPlatform());
}

void FInstanceCullingManager::BeginDeferredCulling(FRDGBuilder& GraphBuilder)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FInstanceCullingManager::BeginDeferredCulling);

	// We need the dynamic mesh bounds buffer for culling.
	Scene.AddGPUSkinCacheAsyncComputeWait(GraphBuilder);

	// TODO: is this needed(?)
	ViewDataManager.FlushRegisteredViews(GraphBuilder);

	// Cannot defer pass execution in immediate mode.
	if (!AllowBatchedBuildRenderingCommands(GPUScene))
	{
		return;
	}

	// If there are no instances, there can be no work to perform later.
	if (GPUScene.GetNumInstances() == 0 || ViewDataManager.GetNumCullingViews() == 0)
	{
		return;
	}

	DeferredContext = FInstanceCullingContext::CreateDeferredContext(GraphBuilder, GPUScene, *this);
}
