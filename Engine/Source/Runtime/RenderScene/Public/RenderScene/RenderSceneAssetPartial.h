// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RenderAssets/RenderAssetPartial.h"
#include "RenderSceneAssetPartial.generated.h"

/**
 * Cross-module UPARTIAL extending RenderAssets' URenderAssetDescriptor from RenderScene.
 */
UPARTIAL(URenderAssetDescriptor)
struct FRenderSceneAssetPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 SceneProxyVersion = 101;
};

/**
 * Cross-module UPARTIAL extending the derived URenderAssetDerivedDescriptor (which inherits EClassFlags::Partial).
 */
UPARTIAL(URenderAssetDerivedDescriptor)
struct FRenderSceneDerivedAssetPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 DerivedViewMask = 777;
};
