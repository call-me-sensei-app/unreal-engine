// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Settings of the Wasm target platform: cooked data only, the mobile forward shader format (SF_WEBGPU_ES3_1, from
// ShaderFormatWGSL) plus the formats of the tiers the project targets (mobile deferred, desktop), no ray tracing, encoded
// HDR reflection captures for the mobile renderer.

#pragma once

#include "CoreMinimal.h"
#include "Common/TargetPlatformSettingsBase.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Parse.h"
#if WITH_ENGINE
#include "StaticMeshResources.h"
#endif
#include "WasmPlatformProperties.h"

class UTextureLODSettings;

class FWasmTargetPlatformSettings : public TTargetPlatformSettingsBase<FWasmPlatformProperties<false>>
{
public:
	typedef TTargetPlatformSettingsBase<FWasmPlatformProperties<false>> TSuper;

	FWasmTargetPlatformSettings()
		: TSuper(nullptr, nullptr)
	{
#if WITH_ENGINE
		StaticMeshLODSettings.Initialize(this);
#endif
	}

	virtual bool SupportsFeature(ETargetPlatformFeatures Feature) const override
	{
		switch (Feature)
		{
		case ETargetPlatformFeatures::Packaging:
		case ETargetPlatformFeatures::MobileRendering:
			return true;
		case ETargetPlatformFeatures::UserCredentials:
		case ETargetPlatformFeatures::CanCookPackages:
			return false;
		case ETargetPlatformFeatures::DistanceFieldAO:
			// Mesh distance fields (StaticMesh.cpp strips them when this or UsesDistanceFields is false) for a
			// desktop-tier cook, which uses them (Lumen's software tracing, DF shadows and AO, UsesDistanceFields below); a
			// mobile-tier cook strips them, as before
			return TargetsDesktopTier();
		case ETargetPlatformFeatures::DeferredRendering:
			// A desktop-tier cook keeps the deferred renderer's data (Lumen cards, the desktop
			// landscape data) that SP_WEBGPU_SM5 uses; the mobile tier alone strips it, as before
		case ETargetPlatformFeatures::LumenGI:
			// A desktop-tier cook keeps the static meshes' Lumen cards (StaticMesh.cpp strips them unless the target reports
			// both DeferredRendering and LumenGI): without them the surface cache is empty and Lumen returns almost no light
		case ETargetPlatformFeatures::HighQualityLightmaps:
			// High-quality lightmaps (and volume lighting samples) are what SP_WEBGPU_SM5 reads, so a desktop-tier
			// cook keeps them beside the low-quality ones; a mobile-tier cook strips them, as before (Android does the same for
			// Vulkan SM5)
			return TargetsDesktopTier();
		case ETargetPlatformFeatures::GrayscaleSRGB:
			// WebGPU has no sRGB single-channel format (PF_G8 is R8Unorm, the sRGB flag is dropped) and the material's
			// greyscale lookup does not decode for WGSL, so an sRGB G8 texture read as linear (EngineTest MaterialLayer_Decals:
			// the decal's roughness noise). False: the cook expands sRGB grayscale to BGRA8 with an sRGB view, as for Windows
			return false;
		default:
			return TSuper::SupportsFeature(Feature);
		}
	}

	/**
	 * Whether the project targets the desktop tier (SP_WEBGPU_SM5, cooked beside SP_WEBGPU_ES3_1):
	 * [/Script/WasmTargetPlatform.WasmTargetSettings] bTargetDesktopTier in the project's Engine ini for Wasm (default
	 * False: the mobile tier only, as before). -WebGPUSM5 forces it on (the shader sweep), -WebGPUNoSM5 off. Read once per
	 * process (a changed setting applies to the next cook). The project settings class exposes the same key.
	 */
	static bool TargetsDesktopTier()
	{
		static const bool bDesktop = []()
		{
			if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUSM5")))
			{
				return true;
			}
			if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoSM5")))
			{
				return false;
			}
			bool bValue = false;
			if (FConfigCacheIni* Config = FConfigCacheIni::ForPlatform(FName(TEXT("Wasm"))))
			{
				Config->GetBool(TEXT("/Script/WasmTargetPlatform.WasmTargetSettings"), TEXT("bTargetDesktopTier"), bValue, GEngineIni);
			}
			return bValue;
		}();
		return bDesktop;
	}

	/**
	 * Whether the project targets the mobile deferred tier (SP_WEBGPU_ES3_1_DEFERRED, the mobile renderer's deferred shading
	 * path, cooked beside SP_WEBGPU_ES3_1): [/Script/WasmTargetPlatform.WasmTargetSettings] bTargetMobileDeferredTier in the
	 * project's Engine ini for Wasm (on by default from BaseWasmEngine.ini; False cooks the forward tier only, as before this
	 * tier existed). -WebGPUMobileDeferred forces it on,
	 * -WebGPUNoMobileDeferred off. Read once per process. The tier is the mobile renderer, so every other cook choice (no
	 * distance fields, low-quality lightmaps, mobile landscape data, encoded HDR captures) is the forward tier's.
	 */
	static bool TargetsMobileDeferredTier()
	{
		static const bool bDeferred = []()
		{
			if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUMobileDeferred")))
			{
				return true;
			}
			if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoMobileDeferred")))
			{
				return false;
			}
			bool bValue = false;
			if (FConfigCacheIni* Config = FConfigCacheIni::ForPlatform(FName(TEXT("Wasm"))))
			{
				Config->GetBool(TEXT("/Script/WasmTargetPlatform.WasmTargetSettings"), TEXT("bTargetMobileDeferredTier"), bValue, GEngineIni);
			}
			return bValue;
		}();
		return bDeferred;
	}

	/**
	 * Whether the project targets the WebGL2 fallback tier (SP_WEBGL2 / SF_WEBGL2, mobile forward ESSL 300):
	 * [/Script/WasmTargetPlatform.WasmTargetSettings] bTargetWebGL2Fallback in the project's Engine ini for Wasm (default False).
	 * -WebGL2Fallback forces it on, -NoWebGL2Fallback forces it off.
	 */
	static bool TargetsWebGL2Fallback()
	{
		static const bool bWebGL2 = []()
		{
			if (FParse::Param(FCommandLine::Get(), TEXT("WebGL2Fallback")))
			{
				return true;
			}
			if (FParse::Param(FCommandLine::Get(), TEXT("NoWebGL2Fallback")))
			{
				return false;
			}
			bool bValue = false;
			if (FConfigCacheIni* Config = FConfigCacheIni::ForPlatform(FName(TEXT("Wasm"))))
			{
				Config->GetBool(TEXT("/Script/WasmTargetPlatform.WasmTargetSettings"), TEXT("bTargetWebGL2Fallback"), bValue, GEngineIni);
			}
			return bValue;
		}();
		return bWebGL2;
	}

	virtual void GetAllPossibleShaderFormats(TArray<FName>& OutFormats) const override
	{
		OutFormats.AddUnique(FName(TEXT("SF_WEBGPU_ES3_1")));
		// The mobile deferred tier likewise, when the project targets it (TargetsMobileDeferredTier)
		if (TargetsMobileDeferredTier())
		{
			OutFormats.AddUnique(FName(TEXT("SF_WEBGPU_ES3_1_DEFERRED")));
		}
		// The desktop tier is cooked beside the mobile tier when the project targets it (TargetsDesktopTier), so a
		// project without the setting targets exactly what it did before
		if (TargetsDesktopTier())
		{
			OutFormats.AddUnique(FName(TEXT("SF_WEBGPU_SM5")));
		}
		// The WebGL2 fallback tier (mobile forward ESSL 300) for browsers without WebGPU
		if (TargetsWebGL2Fallback())
		{
			OutFormats.AddUnique(FName(TEXT("SF_WEBGL2")));
		}
	}

	virtual void GetAllTargetedShaderFormats(TArray<FName>& OutFormats) const override
	{
		GetAllPossibleShaderFormats(OutFormats);
	}

#if WITH_ENGINE
	virtual void GetShaderFormatModuleHints(TArray<FName>& OutModuleNames) const override
	{
		OutModuleNames.Add(FName(TEXT("ShaderFormatWGSL")));
	}

	virtual void GetReflectionCaptureFormats(TArray<FName>& OutFormats) const override
	{
		OutFormats.Add(FName(TEXT("EncodedHDR")));
		OutFormats.Add(FName(TEXT("FullHDR")));
	}

	virtual const FStaticMeshLODSettings& GetStaticMeshLODSettings() const override { return StaticMeshLODSettings; }
	virtual const UTextureLODSettings& GetTextureLODSettings() const override { return *TextureLODSettings; }
	virtual void RegisterTextureLODSettings(const UTextureLODSettings* InTextureLODSettings) override { TextureLODSettings = InTextureLODSettings; }
#endif

	virtual bool UsesRayTracing() const override { return false; }
	virtual ERayTracingRuntimeMode GetRayTracingMode() const override { return ERayTracingRuntimeMode::Disabled; }
	// The desktop tier uses distance fields (Lumen's software tracing, DF shadows and AO); RenderUtils builds
	// GDistanceFieldsPlatformMask from this for every shader platform of the target, so without it no DF shader compiles.
	// From the project setting (this moves ES3_1 shader keys, not their output: the DF mask is per target)
	virtual bool UsesDistanceFields() const override { return TargetsDesktopTier(); }

private:
#if WITH_ENGINE
	const UTextureLODSettings* TextureLODSettings = nullptr;
	FStaticMeshLODSettings StaticMeshLODSettings;
#endif
};
