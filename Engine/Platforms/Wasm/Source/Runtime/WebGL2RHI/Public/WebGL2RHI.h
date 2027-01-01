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

/** Configure the target HTML canvas CSS selector (default "#canvas") and premultiplied alpha compositing before Init(). */
WEBGL2RHI_API void WebGL2SetCanvasSelector(const ANSICHAR* Selector);
WEBGL2RHI_API void WebGL2SetCanvasAlpha(bool bAlpha);
/** Returns true after FWebGL2DynamicRHI::Init() created a live WebGL2 context. */
WEBGL2RHI_API bool WebGL2IsContextReady();
/** Zero-copy GPU upload from globalThis.__ue59TexSource (HTMLVideoElement / Canvas / ImageBitmap / Image) into TextureRHI. */
WEBGL2RHI_API bool WebGL2UploadExternalTexture2D(FRHITexture* TextureRHI, uint32 Width, uint32 Height, bool bFlipY, bool bGenMips);
/** Generate hardware mipmaps on an already-uploaded WebGL2 RHI texture. */
WEBGL2RHI_API void WebGL2GenerateMips(FRHITexture* TextureRHI);

class FWebGL2DynamicRHIModule : public IDynamicRHIModule
{
public:
	virtual bool SupportsDynamicReloading() override { return false; }
	virtual bool IsSupported() override;
	virtual bool IsSupported(ERHIFeatureLevel::Type RequestedFeatureLevel) override;
	virtual FDynamicRHI* CreateRHI(ERHIFeatureLevel::Type RequestedFeatureLevel = ERHIFeatureLevel::Num) override;
};
