// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "CoreMinimal.h"
#include "Features/IModularFeature.h"
#if WITH_COREUOBJECT
#include "UObject/SoftObjectPtr.h"
#endif

enum EShaderPlatform : uint16;

/**
 * Modular feature interface for mesh deformer providers. 
 * Modules that inherit from this need to be loaded before shader compilation starts (PostConfigInit)
 * so that the correct vertex factories can be created.
 */
class IMeshDeformerProvider : public IModularFeature
{
public:
	virtual ~IMeshDeformerProvider() = default;

	static RENDERCORE_API const FName ModularFeatureName; // "MeshDeformer"
	static RENDERCORE_API bool IsAvailable();
	static RENDERCORE_API IMeshDeformerProvider* Get();

	/** Returns true if the platform is supported. */
	virtual bool IsSupported(EShaderPlatform Platform) const = 0;

	/** Structure for passing to GetDefaultMeshDeformer(). */
	struct FDefaultMeshDeformerSetup
	{
		bool bIsRequestingDeformer = false;
		bool bIsRequestingRecomputeTangent = false;
	};

	/** 
	 * Returns a default mesh deformer. 
	 * This can allow a mesh deformer plugin to automatically replace the UE fixed function animation path.
	 */
#if WITH_COREUOBJECT
	virtual TObjectPtr<class UMeshDeformer> GetDefaultMeshDeformer(FDefaultMeshDeformerSetup const& Setup) = 0;
#endif
};
