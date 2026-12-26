// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "GlobalShader.h"
#include "SceneView.h"
#include "ShaderParameterStruct.h"

enum class EUSRStorageFormat : uint8
{
	RGBA16F = 0,
	RGBA32F = 1,
	MAX
};

class FUSRStorageFormatDim : SHADER_PERMUTATION_ENUM_CLASS("USR_STORAGE_FORMAT", EUSRStorageFormat);

class FUSRFastSpatialCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FUSRFastSpatialCS);
	SHADER_USE_PARAMETER_STRUCT(FUSRFastSpatialCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<FUSRStorageFormatDim>;

	static constexpr uint32 ThreadGroupSize = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputTexture)
		SHADER_PARAMETER(FIntPoint, InputViewRectMin)
		SHADER_PARAMETER(FIntPoint, InputViewRectMax)
		SHADER_PARAMETER(FIntPoint, OutputViewRectMin)
		SHADER_PARAMETER(FIntPoint, OutputViewSize)
		SHADER_PARAMETER(FVector2f, InputViewSize)
		SHADER_PARAMETER(FVector2f, InvOutputViewSize)
		SHADER_PARAMETER(float, Sharpness)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutColorTexture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};

class FUSRSpatialEASUCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FUSRSpatialEASUCS);
	SHADER_USE_PARAMETER_STRUCT(FUSRSpatialEASUCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<FUSRStorageFormatDim>;

	static constexpr uint32 ThreadGroupSize = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputTexture)
		SHADER_PARAMETER(FIntPoint, InputViewRectMin)
		SHADER_PARAMETER(FIntPoint, InputViewRectMax)
		SHADER_PARAMETER(FIntPoint, OutputViewRectMin)
		SHADER_PARAMETER(FIntPoint, OutputViewSize)
		SHADER_PARAMETER(FVector2f, InputViewSize)
		SHADER_PARAMETER(FVector2f, InvOutputViewSize)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutColorTexture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};

class FUSRSpatialRCASCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FUSRSpatialRCASCS);
	SHADER_USE_PARAMETER_STRUCT(FUSRSpatialRCASCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<FUSRStorageFormatDim>;

	static constexpr uint32 ThreadGroupSize = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputTexture)
		SHADER_PARAMETER(FIntPoint, InputViewRectMin)
		SHADER_PARAMETER(FIntPoint, InputViewRectMax)
		SHADER_PARAMETER(FIntPoint, OutputViewRectMin)
		SHADER_PARAMETER(FIntPoint, OutputViewSize)
		SHADER_PARAMETER(float, Sharpness)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutColorTexture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};

class FUSRTemporalAccumCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FUSRTemporalAccumCS);
	SHADER_USE_PARAMETER_STRUCT(FUSRTemporalAccumCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<FUSRStorageFormatDim>;

	static constexpr uint32 ThreadGroupSize = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColorTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float>, SceneDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneVelocityTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryColorTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, LinearClampSampler)
		SHADER_PARAMETER(FIntPoint, InputViewRectMin)
		SHADER_PARAMETER(FIntPoint, InputViewRectMax)
		SHADER_PARAMETER(FIntPoint, DepthViewRectMin)
		SHADER_PARAMETER(FIntPoint, VelocityViewRectMin)
		SHADER_PARAMETER(FIntPoint, OutputViewRectMin)
		SHADER_PARAMETER(FIntPoint, OutputViewSize)
		SHADER_PARAMETER(FVector2f, InputViewSize)
		SHADER_PARAMETER(FVector2f, InvInputViewSize)
		SHADER_PARAMETER(FVector2f, InvOutputViewSize)
		SHADER_PARAMETER(FVector2f, InputTextureInvExtent)
		SHADER_PARAMETER(FVector2f, TemporalJitterPixels)
		SHADER_PARAMETER(FVector2f, HistoryInvSize)
		SHADER_PARAMETER(float, ExposureScale)
		SHADER_PARAMETER(float, BaseBlendWeight)
		SHADER_PARAMETER(uint32, bHasVelocityTexture)
		SHADER_PARAMETER(uint32, bResetHistory)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutHistoryTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutColorTexture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};
