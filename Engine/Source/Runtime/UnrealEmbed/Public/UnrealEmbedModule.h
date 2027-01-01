// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"

class UUnrealEmbedSubsystem;

DECLARE_TS_MULTICAST_DELEGATE_ThreeParams(
	FOnUnrealEmbedNativeMessage,
	const FString& /*Target*/,
	const FString& /*Method*/,
	const FString& /*Payload*/);

/**
 * Runtime module providing generic, opt-in host-app embedding primitives
 * (bidirectional Host <-> Unreal JSON messaging, pause/resume, and memory trimming)
 * for Unreal-as-a-Library builds on Android, iOS, and desktop hosts.
 */
class IUnrealEmbedModule : public IModuleInterface
{
public:
	static inline IUnrealEmbedModule& Get()
	{
		return FModuleManager::LoadModuleChecked<IUnrealEmbedModule>("UnrealEmbed");
	}

	static inline bool IsAvailable()
	{
		return FModuleManager::Get().IsModuleLoaded("UnrealEmbed");
	}
};

/**
 * Thread-safe C++ bridge between native platform embedding hosts (Android JNI / iOS ObjC++)
 * and the Unreal Game Thread / UUnrealEmbedSubsystem.
 */
class UNREALEMBED_API FUnrealEmbedBridge
{
public:
	/** Set by platform startup code (e.g. Android UnrealEmbedHost / iOS UnrealEmbedHost) before Engine Init. */
	static void SetEmbeddedMode(bool bInEmbedded);

	/** Returns true when Unreal was launched as an embedded library inside a host application. */
	static bool IsEmbeddedMode();

	/** Register the platform callback used to deliver messages from Unreal to the native host. */
	static void RegisterHostMessageSender(TFunction<void(const FString&, const FString&, const FString&)> InSender);

	/** Register the platform callback notified once the engine and GameInstance are ready. */
	static void RegisterHostReadyCallback(TFunction<void()> InCallback);

	/** Register an optional platform callback to pause/resume platform render pacing and audio. */
	static void RegisterPlatformPauseHandler(TFunction<void(bool)> InHandler);

	/** Send a message from Unreal to the native host (safe to call from any thread). */
	static void SendMessageToHost(const FString& Target, const FString& Method, const FString& Payload);

	/**
	 * Enqueue a message from the native host into Unreal (safe to call from any thread).
	 * Built-in "__embed" system messages ("ping", "getMetrics", "trimMemory", "purgeForTransition", "setPause")
	 * are handled automatically; all other messages are dispatched on the Game Thread to
	 * FOnUnrealEmbedNativeMessage and every active UUnrealEmbedSubsystem.
	 */
	static void DispatchHostMessage(const FString& Target, const FString& Method, const FString& Payload);

	/** Notify the native host that Unreal is initialized and ready for bidirectional messaging. */
	static void NotifyHostReady();

	/** Pause or resume embedded rendering/ticking (safe to call from any thread; no-op outside embedded mode). */
	static void SetRenderingPaused(bool bInPaused);

	/**
	 * Synchronize the bridge's cached pause state from platform lifecycle code (e.g. view detach or
	 * backgrounding) without re-invoking the registered platform pause handler.
	 */
	static void SyncPlatformPauseState(bool bPaused);

	/** Returns true when embedded rendering is currently paused by the host. */
	static bool IsRenderingPaused();

	/**
	 * Trim engine memory (GC, GPU render target pools, malloc trim) when the host unmounts or
	 * backgrounds the embedded 3D view. Safe to call from any thread.
	 */
	static void TrimMemoryForBackground();

	/**
	 * Flush async loading and resource streaming, release unused GPU render targets, run GC,
	 * and trim allocator caches during heavy world <-> mini-game or native-view transitions.
	 * Safe to call from any thread. Emits "__embed.transitionPurged" with before/after memory
	 * telemetry when a host message sender is registered.
	 */
	static void PurgeMemoryForTransition(const FString& TransitionTag = FString());

	/**
	 * Returns a JSON object string with live FPS, frame time, physical memory, and RHI metadata.
	 * Live collection executes on the Game Thread; off-Game-Thread callers receive the last
	 * Game Thread snapshot (or safe defaults before first Game Thread collection).
	 */
	static FString GetRuntimeMetricsJson();

	/** Escape a string according to RFC 8259 for embedding inside a JSON string literal. */
	static FString EscapeJsonString(const FString& In);

	/** Format a finite floating-point value as a locale-independent JSON decimal string (non-finite -> 0). */
	static FString FormatJsonNumber(double Value, int32 DecimalPlaces = 1);

	/** Thread-safe native C++ delegate broadcast on the Game Thread for every host message. */
	static FOnUnrealEmbedNativeMessage& OnHostMessage();

	/** Replay any host messages received before a listener bound to OnHostMessage. */
	static void FlushPendingHostMessages();

	/** Internal registration helpers called by UUnrealEmbedSubsystem. */
	static void RegisterSubsystem(UUnrealEmbedSubsystem* Subsystem);
	static void UnregisterSubsystem(UUnrealEmbedSubsystem* Subsystem);
};
