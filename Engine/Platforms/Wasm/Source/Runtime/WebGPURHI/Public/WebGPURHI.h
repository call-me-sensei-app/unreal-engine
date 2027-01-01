// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The WebGPU RHI module.

#pragma once

#include "CoreMinimal.h"
#include "DynamicRHI.h"
#include "Modules/ModuleInterface.h"

/** Uncaptured WebGPU device errors so far (the harness and the tests read it; 0 is the pass condition) */
extern WEBGPURHI_API std::atomic<int32> GWebGPUErrorCount;

/** Configure the target HTML canvas CSS selector (default "#canvas") and premultiplied alpha compositing before Init(). */
WEBGPURHI_API void WebGPUSetCanvasSelector(const ANSICHAR* Selector);
WEBGPURHI_API void WebGPUSetCanvasAlpha(bool bPremultipliedAlpha);
/** Returns true after FWebGPUDynamicRHI::Init() has a live device & queue (safe to probe before falling back to WebGL2RHI). */
WEBGPURHI_API bool WebGPUIsDeviceReady();
/** Zero-copy GPU upload from globalThis.__ue59TexSource (HTMLVideoElement / Canvas / ImageBitmap / Image) into TextureRHI. */
WEBGPURHI_API bool WebGPUUploadExternalTexture2D(FRHITexture* TextureRHI, uint32 Width, uint32 Height, bool bFlipY);

class FWebGPUDynamicRHIModule : public IDynamicRHIModule
{
public:
	virtual bool SupportsDynamicReloading() override { return false; }
	virtual bool IsSupported() override;
	virtual bool IsSupported(ERHIFeatureLevel::Type RequestedFeatureLevel) override;
	virtual FDynamicRHI* CreateRHI(ERHIFeatureLevel::Type RequestedFeatureLevel = ERHIFeatureLevel::Num) override;
};
