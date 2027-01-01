// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "SkeletalMeshBuildSettings.generated.h"

// Moved from Engine/Classes/Engine/EngineTypes.h into Layer 1 RenderAssets.
// ScriptPackage=Engine preserves /Script/Engine.SkeletalMeshBuildSettings for saved assets and Blueprints.

/**
 * Settings applied when building a mesh.
 */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FSkeletalMeshBuildSettings
{
	GENERATED_BODY()

	/** If true, normals in the raw mesh are ignored and recomputed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings)
	uint8 bRecomputeNormals:1;

	/** If true, tangents in the raw mesh are ignored and recomputed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings)
	uint8 bRecomputeTangents:1;
	
	/** If true, degenerate triangles will be removed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings)
	uint8 bUseMikkTSpace:1;
	
	/** If true, we will use the surface area and the corner angle of the triangle as a ratio when computing the normals. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	uint8 bComputeWeightedNormals : 1;

	/** If true, degenerate triangles will be removed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings)
	uint8 bRemoveDegenerates:1;
	
	/** If true, Tangents will be stored at 16 bit vs 8 bit precision. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	uint8 bUseHighPrecisionTangentBasis:1;

	/** Use 16-bit precision for rendering skin weights, instead of 8-bit precision. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	uint8 bUseHighPrecisionSkinWeights:1;

	/** If true, UVs will be stored at full floating point precision. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings)
	uint8 bUseFullPrecisionUVs:1;

	/** If true, UVs will use backwards-compatible F16 conversion with truncation for legacy meshes. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings, AdvancedDisplay)
	uint8 bUseBackwardsCompatibleF16TruncUVs:1;

	/** If true, optimizes the bone map for lower transform storage memory costs for instancing and enables GPU instanced LOD. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=BuildSettings, AdvancedDisplay)
	uint8 bOptimizeForInstancing:1;

	/** Threshold use to decide if two vertex position are equal. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	float ThresholdPosition;

	/** Threshold use to decide if two normal, tangents or bi-normals are equal. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	float ThresholdTangentNormal;

	/** Threshold use to decide if two UVs are equal. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	float ThresholdUV;

	/** Threshold to compare vertex position equality when computing morph target deltas. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	float MorphThresholdPosition;

	/**
	 * The maximum number of bone influences to allow each vertex in this mesh to use.
	 * 
	 * If set higher than the limit determined by the project settings, it has no effect.
	 * 
	 * If set to 0, the value is taken from the DefaultBoneInfluenceLimit project setting.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings)
	int32 BoneInfluenceLimit;

	/** Default settings. */
	FSkeletalMeshBuildSettings()
		: bRecomputeNormals(true)
		, bRecomputeTangents(true)
		, bUseMikkTSpace(true)
		, bComputeWeightedNormals(false)
		, bRemoveDegenerates(true)
		, bUseHighPrecisionTangentBasis(false)
		, bUseHighPrecisionSkinWeights(false)
		, bUseFullPrecisionUVs(false)
		, bUseBackwardsCompatibleF16TruncUVs(false)
		, bOptimizeForInstancing(false)
		, ThresholdPosition(0.00002f)
		, ThresholdTangentNormal(0.00002f)
		, ThresholdUV(0.0009765625f)
		, MorphThresholdPosition(0.015f)
		, BoneInfluenceLimit(0)
	{}

	/** Equality operator. */
	bool operator==(const FSkeletalMeshBuildSettings& Other) const
	{
		return bRecomputeNormals == Other.bRecomputeNormals
			&& bRecomputeTangents == Other.bRecomputeTangents
			&& bUseMikkTSpace == Other.bUseMikkTSpace
			&& bComputeWeightedNormals == Other.bComputeWeightedNormals
			&& bRemoveDegenerates == Other.bRemoveDegenerates
			&& bUseHighPrecisionTangentBasis == Other.bUseHighPrecisionTangentBasis
			&& bUseHighPrecisionSkinWeights == Other.bUseHighPrecisionSkinWeights
			&& bUseFullPrecisionUVs == Other.bUseFullPrecisionUVs
			&& bUseBackwardsCompatibleF16TruncUVs == Other.bUseBackwardsCompatibleF16TruncUVs
			&& bOptimizeForInstancing == Other.bOptimizeForInstancing
			&& ThresholdPosition == Other.ThresholdPosition
			&& ThresholdTangentNormal == Other.ThresholdTangentNormal
			&& ThresholdUV == Other.ThresholdUV
			&& MorphThresholdPosition == Other.MorphThresholdPosition
			&& BoneInfluenceLimit == Other.BoneInfluenceLimit;
	}

	/** Inequality. */
	bool operator!=(const FSkeletalMeshBuildSettings& Other) const
	{
		return !(*this == Other);
	}
};
