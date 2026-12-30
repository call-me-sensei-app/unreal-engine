// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// PlatformCreateDynamicRHI for Wasm: prefers WebGPU (SM5 / Mobile Deferred / Mobile Forward),
// and automatically falls back to WebGL2RHI (OpenGL ES 3.0 Mobile Forward) when -WebGL2 is passed
// or when the browser exposes no usable WebGPU adapter.

#include "DynamicRHI.h"
#include "RHI.h"
#include "HAL/FileManager.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"

FDynamicRHI* PlatformCreateDynamicRHI()
{
#ifndef WITH_WEBGL2_RHI
#define WITH_WEBGL2_RHI 0
#endif

	const bool bForceWebGL2 = FParse::Param(FCommandLine::Get(), TEXT("WebGL2"));

	if (!bForceWebGL2)
	{
		IDynamicRHIModule* WebGPUModule = FModuleManager::LoadModulePtr<IDynamicRHIModule>(TEXT("WebGPURHI"));
		if (WebGPUModule && WebGPUModule->IsSupported(ERHIFeatureLevel::ES3_1))
		{
			FApp::SetGraphicsRHI(TEXT("WebGPU"));
			return WebGPUModule->CreateRHI(ERHIFeatureLevel::ES3_1);
		}
#if WITH_WEBGL2_RHI
		const FString WebGL2CachePath = FPaths::EngineDir() / TEXT("GlobalShaderCache-SP_WEBGL2.bin");
		if (!IFileManager::Get().FileExists(*WebGL2CachePath))
		{
			UE_LOG(LogRHI, Fatal, TEXT("WebGPU is unavailable in this browser and this build was not cooked with SP_WEBGL2 fallback shaders (%s missing)"), *WebGL2CachePath);
			return nullptr;
		}
		UE_LOGF(LogRHI, Warning, "WebGPU unavailable in this browser; falling back automatically to WebGL2RHI");
#endif
	}

#if WITH_WEBGL2_RHI
	IDynamicRHIModule* WebGL2Module = FModuleManager::LoadModulePtr<IDynamicRHIModule>(TEXT("WebGL2RHI"));
	if (WebGL2Module && WebGL2Module->IsSupported(ERHIFeatureLevel::ES3_1))
	{
		FApp::SetGraphicsRHI(TEXT("WebGL2"));
		return WebGL2Module->CreateRHI(ERHIFeatureLevel::ES3_1);
	}
#endif

	UE_LOGF(LogRHI, Fatal, "This browser has neither a usable WebGPU adapter nor a usable WebGL2 context");
	return nullptr;
}
