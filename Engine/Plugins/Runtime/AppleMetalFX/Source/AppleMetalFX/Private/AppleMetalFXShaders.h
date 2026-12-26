// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "GlobalShader.h"
#include "SceneView.h"
#include "ShaderParameterStruct.h"

class FMetalFXPrepareInputsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMetalFXPrepareInputsCS);
	SHADER_USE_PARAMETER_STRUCT(FMetalFXPrepareInputsCS, FGlobalShader);

	static constexpr uint32 ThreadGroupSize = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float>, SceneDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, SceneVelocityTexture)
		SHADER_PARAMETER(FIntPoint, InputViewRectMin)
		SHADER_PARAMETER(FIntPoint, VelocityViewRectMin)
		SHADER_PARAMETER(FIntPoint, InputViewSize)
		SHADER_PARAMETER(FVector2f, InvInputViewSize)
		SHADER_PARAMETER(uint32, bHasVelocityTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, OutDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float2>, OutMotionTexture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters);
};
