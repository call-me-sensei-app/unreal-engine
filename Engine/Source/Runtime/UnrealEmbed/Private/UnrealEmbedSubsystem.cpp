// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UnrealEmbedSubsystem.h"
#include "UnrealEmbedModule.h"
#include "Async/Async.h"
#include "CoreGlobals.h"
#include "Misc/EmbeddedCommunication.h"

void UUnrealEmbedSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	FUnrealEmbedBridge::RegisterSubsystem(this);

	// Skip startup ready notification & metrics collection completely when not running embedded
	// so standalone, Editor, PIE, and Dedicated Server targets incur zero overhead.
	if (!FUnrealEmbedBridge::IsEmbeddedMode())
	{
		return;
	}

	// Notify the native host once GameInstance initialization has finished on the Game Thread.
	TWeakObjectPtr<UUnrealEmbedSubsystem> WeakThis(this);
	auto NotifyTask = [WeakThis]()
	{
		if (WeakThis.IsValid() && !IsEngineExitRequested())
		{
			FUnrealEmbedBridge::NotifyHostReady();
		}
	};

#if BUILD_EMBEDDED_APP
	FEmbeddedCommunication::RunOnGameThread(0, MoveTemp(NotifyTask));
	FEmbeddedCommunication::WakeGameThread();
#else
	AsyncTask(ENamedThreads::GameThread, MoveTemp(NotifyTask));
	FEmbeddedCommunication::WakeGameThread();
#endif
}

void UUnrealEmbedSubsystem::Deinitialize()
{
	FUnrealEmbedBridge::UnregisterSubsystem(this);
	Super::Deinitialize();
}

void UUnrealEmbedSubsystem::SendMessageToHost(const FString& Target, const FString& Method, const FString& Payload)
{
	FUnrealEmbedBridge::SendMessageToHost(Target, Method, Payload);
}

bool UUnrealEmbedSubsystem::IsEmbeddedMode() const
{
	return FUnrealEmbedBridge::IsEmbeddedMode();
}

void UUnrealEmbedSubsystem::SetRenderingPaused(bool bPaused)
{
	FUnrealEmbedBridge::SetRenderingPaused(bPaused);
}

bool UUnrealEmbedSubsystem::IsRenderingPaused() const
{
	return FUnrealEmbedBridge::IsRenderingPaused();
}

void UUnrealEmbedSubsystem::TrimMemoryForBackground()
{
	FUnrealEmbedBridge::TrimMemoryForBackground();
}

void UUnrealEmbedSubsystem::PurgeMemoryForTransition(const FString& TransitionTag)
{
	FUnrealEmbedBridge::PurgeMemoryForTransition(TransitionTag);
}

FString UUnrealEmbedSubsystem::GetRuntimeMetricsJson() const
{
	return FUnrealEmbedBridge::GetRuntimeMetricsJson();
}

void UUnrealEmbedSubsystem::FlushPendingHostMessages()
{
	FUnrealEmbedBridge::FlushPendingHostMessages();
}

void UUnrealEmbedSubsystem::HandleHostMessage(const FString& Target, const FString& Method, const FString& Payload)
{
	OnHostMessage.Broadcast(Target, Method, Payload);
}
