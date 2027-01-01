// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "UnrealEmbedSubsystem.generated.h"

DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(
	FOnUnrealEmbedHostMessage,
	const FString&, Target,
	const FString&, Method,
	const FString&, Payload);

/**
 * GameInstance subsystem exposing bidirectional Host <-> Unreal messaging and
 * lifecycle controls to both C++ and Blueprints when running via Unreal-as-a-Library.
 */
UCLASS()
class UNREALEMBED_API UUnrealEmbedSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	/** Send a message from Unreal (C++ or Blueprint) to the host application (Android/iOS/React Native). */
	UFUNCTION(BlueprintCallable, Category = "UnrealEmbed")
	void SendMessageToHost(const FString& Target, const FString& Method, const FString& Payload);

	/** Returns true when Unreal is running embedded inside a host mobile or desktop app. */
	UFUNCTION(BlueprintPure, Category = "UnrealEmbed")
	bool IsEmbeddedMode() const;

	/** Pause or resume embedded rendering/ticking. */
	UFUNCTION(BlueprintCallable, Category = "UnrealEmbed")
	void SetRenderingPaused(bool bPaused);

	/** Returns true when embedded rendering is currently paused. */
	UFUNCTION(BlueprintPure, Category = "UnrealEmbed")
	bool IsRenderingPaused() const;

	/** Trim engine caches and run garbage collection (recommended when host hides the 3D view). */
	UFUNCTION(BlueprintCallable, Category = "UnrealEmbed")
	void TrimMemoryForBackground();

	/**
	 * Flush async loading and resource streaming, trim GPU/engine caches, and run GC during
	 * heavy open-world <-> mini-game or native-view transitions.
	 */
	UFUNCTION(BlueprintCallable, Category = "UnrealEmbed")
	void PurgeMemoryForTransition(const FString& TransitionTag);

	/** Returns live runtime metrics (FPS, frame time, RAM usage, RHI) as a JSON string. */
	UFUNCTION(BlueprintCallable, Category = "UnrealEmbed")
	FString GetRuntimeMetricsJson() const;

	/** Flush any host messages that arrived before game actors bound to OnHostMessage. */
	UFUNCTION(BlueprintCallable, Category = "UnrealEmbed")
	void FlushPendingHostMessages();

	/** Fired on the Game Thread whenever the native/JS host sends a message into Unreal. */
	UPROPERTY(BlueprintAssignable, Category = "UnrealEmbed")
	FOnUnrealEmbedHostMessage OnHostMessage;

	/** Internal dispatch helper invoked by FUnrealEmbedBridge on the Game Thread. */
	void HandleHostMessage(const FString& Target, const FString& Method, const FString& Payload);
};
