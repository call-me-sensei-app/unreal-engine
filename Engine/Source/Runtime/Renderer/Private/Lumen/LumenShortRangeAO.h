// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "RHIDefinitions.h"

enum EPixelFormat : uint8;

namespace LumenShortRangeAO
{
	bool ShouldCompileShaders(EShaderPlatform Platform);
	bool ShouldApplyDuringIntegration();
	bool ShouldApplyDuringIntegration(EShaderPlatform ShaderPlatform);
	bool UseBentNormal();
	bool UseBentNormal(EShaderPlatform ShaderPlatform);
	EPixelFormat GetTextureFormat();
	EPixelFormat GetTextureFormat(EShaderPlatform ShaderPlatform);
	uint32 GetDownsampleFactor();
	uint32 GetDownsampleFactor(EShaderPlatform ShaderPlatform);
	uint32 GetRequestedDownsampleFactor();
	uint32 GetRequestedDownsampleFactor(EShaderPlatform ShaderPlatform);
	bool UseTemporal();
	bool UseTemporal(EShaderPlatform ShaderPlatform);
	float GetTemporalNeighborhoodClampScale();
	float GetFoliageOcclusionStrength();
};