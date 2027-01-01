// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	PostProcessAmbientOcclusionMobile.h
=============================================================================*/

#pragma once
#include "CoreMinimal.h"
#include "RendererInterface.h"
#include "RenderGraphFwd.h"

class FScene;
struct FSceneTextures;
struct FScreenPassRenderTarget;

bool RequiresMobileAmbientOcclusionPass(class FScene* Scene, const FViewInfo& View);

/** r.AmbientOcclusion.Method 1 selects mobile GTAO, otherwise mobile SSAO renders. Reads the render-thread cvar value */
bool IsMobileGTAOEnabled();

/** False for views mobile GTAO can't render (orthographic, mobile multi-view, half-res view rect under 4x4); mobile SSAO renders those */
bool IsMobileGTAOViewSupported(const FViewInfo& View);

/** Renders mobile GTAO for one view into Output's view rect with fragment passes only; the temporal history lives in the scene's mobile GTAO extension */
void AddMobileGTAOPasses(FRDGBuilder& GraphBuilder, FScene& Scene, const FViewInfo& View, const FSceneTextures& SceneTextures, const FScreenPassRenderTarget& Output);

/** Compute SSAO (r.AmbientOcclusion.Compute) when mobile GTAO, which is fragment only, isn't enabled */
bool MobileAmbientOcclusionUsesCompute();

/** Mobile SSAO reads the HZB and mobile GTAO doesn't, so only views that render SSAO request it */
bool DoesMobileAmbientOcclusionRequireHZB(FScene* Scene, TConstArrayView<FViewInfo> Views);
