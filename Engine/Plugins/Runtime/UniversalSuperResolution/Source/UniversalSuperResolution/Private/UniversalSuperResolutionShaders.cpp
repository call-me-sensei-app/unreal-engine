// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UniversalSuperResolutionShaders.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "RHIDefinitions.h"

namespace
{
	static bool ShouldCompileUSRShader(const FGlobalShaderPermutationParameters& Parameters)
	{
		if (!FDataDrivenShaderPlatformInfo::IsValid(Parameters.Platform)
			|| !IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::ES3_1))
		{
			return false;
		}

		const FUSRFastSpatialCS::FPermutationDomain PermutationVector(Parameters.PermutationId);
		const EUSRStorageFormat StorageFormat = PermutationVector.Get<FUSRStorageFormatDim>();
		if (StorageFormat == EUSRStorageFormat::RGBA32F)
		{
			// Only Vulkan SM5+ needs a dedicated Rgba32f storage-image permutation;
			// OpenGL/GLES uses RGBA16F (RGBA32F is non-filterable on ES3.1) and D3D/Metal UAVs are formatless.
			return IsVulkanPlatform(Parameters.Platform)
				&& IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
		}
		return true;
	}
}

bool FUSRFastSpatialCS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return ShouldCompileUSRShader(Parameters);
}

bool FUSRSpatialEASUCS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return ShouldCompileUSRShader(Parameters);
}

bool FUSRSpatialRCASCS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return ShouldCompileUSRShader(Parameters);
}

bool FUSRTemporalAccumCS::ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
{
	return ShouldCompileUSRShader(Parameters);
}

IMPLEMENT_GLOBAL_SHADER(FUSRFastSpatialCS,   "/Plugin/UniversalSuperResolution/Private/UniversalSuperResolution.usf", "USRFastSpatialCS",   SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FUSRSpatialEASUCS,   "/Plugin/UniversalSuperResolution/Private/UniversalSuperResolution.usf", "USRSpatialEASUCS",   SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FUSRSpatialRCASCS,   "/Plugin/UniversalSuperResolution/Private/UniversalSuperResolution.usf", "USRSpatialRCASCS",   SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FUSRTemporalAccumCS, "/Plugin/UniversalSuperResolution/Private/UniversalSuperResolution.usf", "USRTemporalAccumCS", SF_Compute);
