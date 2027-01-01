// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RenderGraphDefinitions.h"
#include "SceneRendering.h"

enum class EMobileSSRQuality;
class FMobileSceneTextureUniformParameters;
class FRDGBuilder;
class FRHICommandListImmediate;
class FScene;
class FViewInfo;
struct FRenderTargetBindingSlots;
struct FSortedLightSetSceneInfo;

extern int32 GMobileUseClusteredDeferredShading;

/** Lumen GI of one view (irradiance field gather output, full resolution, pre-exposed), applied by the reflection and sky lighting pass. */
struct FMobileLumenGI
{
	FRDGTextureRef DiffuseIndirect = nullptr;
	FRDGTextureRef RoughSpecularIndirect = nullptr;

	bool IsValid() const { return DiffuseIndirect != nullptr && RoughSpecularIndirect != nullptr; }
};

void MobileDeferredRenderLocalLight(
	FRHICommandList& RHICmdList,
	const FScene& Scene,
	const FViewInfo& View,
	const FLightSceneInfo& LightSceneInfo,
	const FVisibleLightInfoArray& VisibleLightInfos);

void MobileDeferredShadingPass(
	FRHICommandList& RHICmdList,
	int32 ViewIndex,
	int32 NumViews,
	const FViewInfo& View,
	const FScene& Scene,
	const FSortedLightSetSceneInfo& SortedLightSet,
	const FVisibleLightInfoArray& VisibleLightInfos,
	EMobileSSRQuality MobileSSRQuality,
	FRDGTextureRef DynamicBentNormalAOTexture = nullptr,
	const FMobileLumenGI& LumenGI = FMobileLumenGI());
