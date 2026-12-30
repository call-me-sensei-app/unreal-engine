// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The WebGL2 (OpenGL ES 3.0) fallback RHI module for Wasm browsers without WebGPU.

#pragma once

#include "CoreMinimal.h"
#include "DynamicRHI.h"
#include "Modules/ModuleInterface.h"
#include <atomic>

/** Uncaptured WebGL2 GL/shader errors so far (0 is the verification pass condition) */
extern WEBGL2RHI_API std::atomic<int32> GWebGL2ErrorCount;
extern WEBGL2RHI_API std::atomic<uint64> GWebGL2RejectedDrawCount;

class FWebGL2DynamicRHIModule : public IDynamicRHIModule
{
public:
	virtual bool SupportsDynamicReloading() override { return false; }
	virtual bool IsSupported() override;
	virtual bool IsSupported(ERHIFeatureLevel::Type RequestedFeatureLevel) override;
	virtual FDynamicRHI* CreateRHI(ERHIFeatureLevel::Type RequestedFeatureLevel = ERHIFeatureLevel::Num) override;
};
