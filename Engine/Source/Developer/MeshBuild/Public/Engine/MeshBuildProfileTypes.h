// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "MeshBuildProfileTypes.generated.h"

// Developer-module types sharing /Script/Engine via UE6 ScriptPackage=Engine.
// Cooked games have /Script/Engine without MeshBuild, so classes here are Optional and
// Engine only links MeshBuild when Target.bBuildWithEditorOnlyData is true.

UENUM(ScriptPackage=Engine)
enum class EMeshBuildProfileQuality : uint8
{
	Standard,
	HighPrecision,
};

USTRUCT(ScriptPackage=Engine)
struct FMeshBuildProfileSettings
{
	GENERATED_BODY()

	UPROPERTY()
	int32 MinLightmapResolution = 64;

	UPROPERTY()
	EMeshBuildProfileQuality Quality = EMeshBuildProfileQuality::Standard;
};

struct FMeshBuildProfileNoExport
{
	int32 HashVersion = 1;
};

#if !CPP
USTRUCT(noexport, ScriptPackage=Engine)
struct FMeshBuildProfileNoExport
{
	UPROPERTY()
	int32 HashVersion;
};
#endif

UCLASS(Optional, ScriptPackage=Engine, MinimalAPI)
class UMeshBuildProfileAsset : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY()
	FMeshBuildProfileSettings Settings;

	UPROPERTY()
	FMeshBuildProfileNoExport NoExportMeta;
};
