// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/HUD.h"
#include "LowSpecBenchHUD.generated.h"

UCLASS()
class ALowSpecBenchHUD : public AHUD
{
	GENERATED_BODY()

public:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void DrawHUD() override;

private:
	UFUNCTION()
	void HandleEmbedHostMessage(const FString& Target, const FString& Method, const FString& Payload);

	double LastLogTime = 0.0;
	double LastEmbedTelemetryTime = 0.0;
	double WindowStartTime = 0.0;
	int32 WindowFrames = 0;
	float SmoothedFPS = 0.0f;
	float WindowAvgMs = 0.0f;
	float WindowMinMs = 999.0f;
	float WindowMaxMs = 0.0f;
	float TotalFrames = 0.0f;
	double CachedUsedMB = 0.0;
	double CachedFreeMB = 0.0;
	double CachedTotalMB = 0.0;
	double LastMemSampleTime = -1.0;
	bool bShowDebugOverlay = true;
};
