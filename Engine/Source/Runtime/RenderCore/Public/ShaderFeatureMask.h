// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RenderUtils.h"

/**
 * Extended cross-platform opt-in disabled shader feature bitmask (bits 9-22) for r.Shaders.DisabledFeatureMask.
 * Kept in its own header outside RenderUtils.h to avoid unnecessary recompilation of SharedPCH consumers while
 * extending UE::ShaderFeatureMask (bits 0-8 live in RenderUtils.h).
 */
namespace UE::ShaderFeatureMask
{
	inline constexpr uint32 InlineLocalShadows            = 1u << 9;
	inline constexpr uint32 LumenReflections              = 1u << 10;
	inline constexpr uint32 LumenShortRangeAO             = 1u << 11;
	inline constexpr uint32 LumenLeanPermutations         = 1u << 12;
	inline constexpr uint32 GpuAnimSequenceProvider       = 1u << 13;
	inline constexpr uint32 DebugVisualize                = 1u << 14;
	inline constexpr uint32 DistanceFieldShadows          = 1u << 15;
	inline constexpr uint32 FFTBloom                      = 1u << 16;
	inline constexpr uint32 HeterogeneousVolumes          = 1u << 17;
	inline constexpr uint32 SingleLayerWater              = 1u << 18;
	inline constexpr uint32 TranslucencyVolume            = 1u << 19;
	inline constexpr uint32 DeferredLightLeanPermutations = 1u << 20;
	inline constexpr uint32 TSR                           = 1u << 21;
	inline constexpr uint32 DesktopMiscExtras             = 1u << 22;

	/** Mask of all implemented shader feature bits (bits 0-22). Unimplemented bits are ignored so they never pollute DDC keys. */
	inline constexpr uint32 AllSupportedExtended =
		AllSupported |
		InlineLocalShadows | LumenReflections | LumenShortRangeAO |
		LumenLeanPermutations | GpuAnimSequenceProvider | DebugVisualize | DistanceFieldShadows |
		FFTBloom | HeterogeneousVolumes | SingleLayerWater | TranslucencyVolume |
		DeferredLightLeanPermutations | TSR | DesktopMiscExtras;

	/**
	 * Reads r.DistanceFields.OffsetDataStructure for the active cook target (honoring FScopedTargetIniPlatformName
	 * during cross-platform cooks, unlike FShaderPlatformCachedIniValue which maps e.g. SP_VULKAN_SM5 to Windows).
	 */
	RENDERCORE_API int32 GetTargetDistanceFieldOffsetDataStructure(const FStaticShaderPlatform Platform);
}
