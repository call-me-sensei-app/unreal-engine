// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Auto-generated baked geometry & Walk_Loop animation data from ThreeNativeHQ/threeblood (MIT).
#pragma once

#include "CoreMinimal.h"

namespace StressAssets
{
	struct FMeshSlice { uint32 VertOffset; uint32 VertCount; uint32 IndexOffset; uint32 IndexCount; };

	static constexpr uint32 NumStaticMeshes = 8;
	static constexpr uint32 NumSkinnedSubmeshes = 2;
	static constexpr uint32 NumJoints = 65;
	static constexpr float WalkDuration = 1.333333373f;

	enum EStaticMeshId : uint32
	{
		Mesh_Ground = 0,
		Mesh_Trunk  = 1,
		Mesh_Canopy = 2,
		Mesh_Rock   = 3,
		Mesh_House  = 4,
		Mesh_Roof   = 5,
		Mesh_Crate  = 6,
		Mesh_Barrel = 7,
	};

	extern const FMeshSlice GStaticSlices[NumStaticMeshes];
	extern const FMeshSlice GSkinnedSlices[NumSkinnedSubmeshes];
	extern const int32 GJointParents[NumJoints];

	extern const uint8 GStaticVertsRaw[];
	extern const uint32 GStaticVertsBytes;
	extern const uint8 GStaticIndicesRaw[];
	extern const uint32 GStaticIndicesBytes;

	extern const uint8 GSkinnedVertsRaw[];
	extern const uint32 GSkinnedVertsBytes;
	extern const uint8 GSkinnedIndicesRaw[];
	extern const uint32 GSkinnedIndicesBytes;

	extern const uint8 GJointIBMsRaw[];
	extern const uint32 GJointIBMsBytes;

	extern const uint8 GAnimDescsRaw[];
	extern const uint32 GAnimDescsBytes;
	extern const uint8 GAnimTimesRaw[];
	extern const uint32 GAnimTimesBytes;
	extern const uint8 GAnimValsRaw[];
	extern const uint32 GAnimValsBytes;
}
