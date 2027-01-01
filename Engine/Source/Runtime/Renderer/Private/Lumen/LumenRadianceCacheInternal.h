// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Lumen/LumenRadianceCache.h"
#include "Lumen/LumenViewState.h"

namespace LumenRadianceCache
{
	// Must match *.usf
	const int32 TRACE_TILE_SIZE_2D = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FRadianceCacheUpdateParameters, )
		SHADER_PARAMETER(FIntPoint, TempProbeAtlasSizeInProbes)
		SHADER_PARAMETER(uint32, TempProbeAtlasResolutionModuloMask)
		SHADER_PARAMETER(uint32, TempProbeAtlasResolutionDivideShift)
		SHADER_PARAMETER(uint32, FinalRadianceProbeBorder)
	END_SHADER_PARAMETER_STRUCT()

	class FRadianceCacheSetup
	{
	public:
		TArray<FRadianceCacheClipmap> LastFrameClipmaps;
		FRDGTextureRef DepthProbeAtlasTexture;
		FRDGTextureRef FinalIrradianceAtlas;
		FRDGTextureRef ProbeOcclusionAtlas;
		FRDGTextureRef FinalRadianceAtlas;
		FRDGTextureRef FinalSkyVisibilityAtlas;
		FRDGTextureRef RadianceProbeAtlasTextureSource;
		FRDGTextureRef SkyVisibilityProbeAtlasTextureSource;

		FRDGTextureRef TempRadianceAtlas = nullptr;
		FRDGTextureRef TempSkyVisibilityAtlas = nullptr;

		FRadianceCacheUpdateParameters UpdateParameters;

		bool bPersistentCache;
		bool bAdaptiveProbes;
	};

	void RenderLumenHardwareRayTracingRadianceCache(
		FRDGBuilder& GraphBuilder,
		const FScene* Scene,
		const FLumenSceneFrameTemporaries& FrameTemporaries,
		const TInlineArray<FUpdateInputs>& InputArray,
		TInlineArray<FUpdateOutputs>& OutputArray,
		const TInlineArray<FRadianceCacheSetup>& SetupOutputArray,
		const TInlineArray<FRDGBufferRef>& ProbeTraceTileAllocatorArray,
		const TInlineArray<FRDGBufferRef>& ProbeTraceTileDataArray,
		const TInlineArray<FRDGBufferRef>& ProbeTraceDataArray,
		const TInlineArray<FRDGBufferRef>& ProbeWorldOffsetArray,
		ERDGPassFlags ComputePassFlags);

	bool ShouldFilterProbes();
	int32 GetForcedUniformTraceTileLevel();
};