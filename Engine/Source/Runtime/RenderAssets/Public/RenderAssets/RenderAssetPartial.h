// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "RenderAssetPartial.generated.h"

/**
 * Layer 1 render asset descriptor supporting cross-module UPARTIAL extensions
 * (e.g. RenderScene attaching scene-layer data without introducing a RenderAssets -> RenderScene dependency).
 */
UCLASS(Partial, MinimalAPI)
class URenderAssetDescriptor : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY()
	int32 AssetLODCount = 1;
};

/**
 * Derived descriptor inheriting EClassFlags::Partial from URenderAssetDescriptor without re-specifying Partial.
 */
UCLASS(MinimalAPI)
class URenderAssetDerivedDescriptor : public URenderAssetDescriptor
{
	GENERATED_BODY()

public:
	UPROPERTY()
	int32 StreamingPriority = 0;
};

/**
 * Unrelated Partial class used to verify compile-time GetPartial<T>() owner-type safety.
 */
UCLASS(Partial, MinimalAPI)
class URenderAssetUnrelatedObject : public UObject
{
	GENERATED_BODY()
};
