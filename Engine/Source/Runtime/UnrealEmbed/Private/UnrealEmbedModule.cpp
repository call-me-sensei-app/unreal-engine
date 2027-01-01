// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UnrealEmbedModule.h"
#include "UnrealEmbedSubsystem.h"

#include "Async/Async.h"
#include "Async/TaskGraphInterfaces.h"
#include "ContentStreaming.h"
#include "CoreGlobals.h"
#include "Engine/Engine.h"
#include "HAL/MemoryBase.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "HAL/UnrealMemory.h"
#include "Misc/App.h"
#include "Misc/EmbeddedCommunication.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "RenderTargetPool.h"
#include "RenderingThread.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "RHIGlobals.h"
#include "UObject/GarbageCollection.h"
#include "UObject/UObjectArray.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtr.h"

#include <atomic>
#include <type_traits>

extern ENGINE_API float GAverageFPS;
extern ENGINE_API float GAverageMS;

DEFINE_LOG_CATEGORY_STATIC(LogUnrealEmbed, Log, All);

namespace UnrealEmbedPrivate
{
	struct FPendingHostMessage
	{
		FString Target;
		FString Method;
		FString Payload;
	};

	static FCriticalSection GBridgeLock;
	static std::atomic<bool> GIsEmbeddedMode{ false };
	static std::atomic<bool> GIsRenderingPaused{ false };
	static std::atomic<bool> GIsTrimmingMemory{ false };

	// Guarded by GBridgeLock.
	static bool GHasNotifiedReady = false;
	static bool GDrainScheduled = false;
	static bool GPauseDispatchInProgress = false;
	static uint64 GPauseRevision = 0;
	static uint64 GDispatchedPauseRevision = 0;
	static FString GLastMetricsJsonSnapshot;

	static TFunction<void(const FString&, const FString&, const FString&)> GHostMessageSender;
	static TFunction<void()> GHostReadyCallback;
	static TFunction<void(bool)> GPlatformPauseHandler;

	static TArray<TWeakObjectPtr<UUnrealEmbedSubsystem>> GSubsystems;
	static TArray<FPendingHostMessage> GIncomingMessages;
	static TArray<FPendingHostMessage> GPendingMessages;
	static FOnUnrealEmbedNativeMessage GOnHostMessageNative;

	// Game-Thread-only re-entrancy guard.
	static bool GIsDeliveringOnGameThread = false;

	static constexpr int32 MaxPendingMessages = 128;

	static bool IsOnInitializedGameThread()
	{
		return GIsGameThreadIdInitialized && GGameThreadId != 0 && IsInGameThread();
	}

	static bool CanPostToGameThread()
	{
		if (IsEngineExitRequested() || !GIsGameThreadIdInitialized || GGameThreadId == 0)
		{
			return false;
		}
#if BUILD_EMBEDDED_APP
		return true;
#else
		return FTaskGraphInterface::IsRunning();
#endif
	}

	static bool PostToGameThread(TFunction<void()>&& Task)
	{
		if (!CanPostToGameThread())
		{
			return false;
		}
#if BUILD_EMBEDDED_APP
		// On embedded iOS (BUILD_EMBEDDED_APP=1), FEmbeddedCommunication::TickGameThread()
		// is pumped during both active ticks (FTSTicker) and FAppEntry::SuspendTick(),
		// whereas ENamedThreads::GameThread TaskGraph tasks stall while suspended.
		FEmbeddedCommunication::RunOnGameThread(0, MoveTemp(Task));
		FEmbeddedCommunication::WakeGameThread();
		return true;
#else
		AsyncTask(ENamedThreads::GameThread, MoveTemp(Task));
		FEmbeddedCommunication::WakeGameThread();
		return true;
#endif
	}

	static void AppendUInt64Decimal(FString& Out, uint64 Value)
	{
		TCHAR Digits[24];
		int32 Count = 0;
		do
		{
			Digits[Count++] = static_cast<TCHAR>(TEXT('0') + (Value % 10));
			Value /= 10;
		} while (Value > 0);
		while (Count > 0)
		{
			Out.AppendChar(Digits[--Count]);
		}
	}

	static const TCHAR* GetMetricsPlatformName()
	{
#if PLATFORM_ANDROID
		return TEXT("android");
#elif PLATFORM_TVOS
		return TEXT("tvos");
#elif PLATFORM_VISIONOS
		return TEXT("visionos");
#elif PLATFORM_IOS
		return TEXT("ios");
#elif PLATFORM_MAC
		return TEXT("macos");
#elif PLATFORM_WINDOWS
		return TEXT("windows");
#elif PLATFORM_WASM
		return TEXT("wasm");
#else
		return TEXT("other");
#endif
	}

	static bool TryParseStrictBoolPayload(const FString& Payload, bool& bOutValue)
	{
		FString Trimmed = Payload;
		Trimmed.TrimStartAndEndInline();

		if (Trimmed.Equals(TEXT("true"), ESearchCase::IgnoreCase) || Trimmed.Equals(TEXT("1")))
		{
			bOutValue = true;
			return true;
		}
		if (Trimmed.Equals(TEXT("false"), ESearchCase::IgnoreCase) || Trimmed.Equals(TEXT("0")))
		{
			bOutValue = false;
			return true;
		}

		// Accept JSON object {"paused":true} / {"paused":false} with optional whitespace.
		if (Trimmed.StartsWith(TEXT("{")) && Trimmed.EndsWith(TEXT("}")))
		{
			FString Inner = Trimmed.Mid(1, Trimmed.Len() - 2);
			Inner.TrimStartAndEndInline();
			if (Inner.StartsWith(TEXT("\"paused\"")))
			{
				FString Rest = Inner.Mid(8);
				Rest.TrimStartAndEndInline();
				if (Rest.StartsWith(TEXT(":")))
				{
					FString Val = Rest.Mid(1);
					Val.TrimStartAndEndInline();
					if (Val.Equals(TEXT("true"), ESearchCase::CaseSensitive))
					{
						bOutValue = true;
						return true;
					}
					if (Val.Equals(TEXT("false"), ESearchCase::CaseSensitive))
					{
						bOutValue = false;
						return true;
					}
				}
			}
		}

		return false;
	}

	static bool TryHandleSetPauseMessage(const FString& Target, const FString& Method, const FString& Payload)
	{
		if (!Target.Equals(TEXT("__embed"), ESearchCase::IgnoreCase)
			|| !Method.Equals(TEXT("setPause"), ESearchCase::IgnoreCase))
		{
			return false;
		}

		bool bPause = false;
		if (!TryParseStrictBoolPayload(Payload, bPause))
		{
			UE_LOG(LogUnrealEmbed, Warning, TEXT("Rejected invalid __embed.setPause payload: '%s'"), *Payload);
			FUnrealEmbedBridge::SendMessageToHost(
				TEXT("__embed"),
				TEXT("error"),
				FString::Printf(
					TEXT("{\"method\":\"setPause\",\"error\":\"invalid_boolean_payload\",\"payload\":\"%s\"}"),
					*FUnrealEmbedBridge::EscapeJsonString(Payload)));
			return true;
		}

		FUnrealEmbedBridge::SetRenderingPaused(bPause);
		const bool bEffectivePaused = FUnrealEmbedBridge::IsRenderingPaused();
		FUnrealEmbedBridge::SendMessageToHost(
			TEXT("__embed"),
			TEXT("pauseChanged"),
			FString::Printf(TEXT("{\"paused\":%s}"), bEffectivePaused ? TEXT("true") : TEXT("false")));
		return true;
	}

	static void DispatchPendingPauseTransitions()
	{
		for (;;)
		{
			TFunction<void(bool)> HandlerCopy;
			bool bTargetPaused = false;
			{
				FScopeLock Lock(&GBridgeLock);
				if (!GPlatformPauseHandler || GDispatchedPauseRevision == GPauseRevision)
				{
					GPauseDispatchInProgress = false;
					return;
				}
				HandlerCopy = GPlatformPauseHandler;
				bTargetPaused = GIsRenderingPaused.load(std::memory_order_acquire);
				GDispatchedPauseRevision = GPauseRevision;
			}

			HandlerCopy(bTargetPaused);
		}
	}

	static FString ExtractTransitionTag(const FString& Payload)
	{
		static constexpr int32 MaxTransitionTagLen = 128;
		FString Trimmed = Payload;
		Trimmed.TrimStartAndEndInline();
		if (Trimmed.IsEmpty())
		{
			return FString();
		}

		// Accept either a plain string tag ("minigame_enter") or a small JSON object ({"tag":"minigame_enter"}).
		if (Trimmed.StartsWith(TEXT("{")) && Trimmed.EndsWith(TEXT("}")))
		{
			const int32 KeyPos = Trimmed.Find(TEXT("\"tag\""), ESearchCase::CaseSensitive);
			if (KeyPos != INDEX_NONE)
			{
				const int32 ColonPos = Trimmed.Find(TEXT(":"), ESearchCase::CaseSensitive, ESearchDir::FromStart, KeyPos + 5);
				if (ColonPos != INDEX_NONE)
				{
					const int32 OpenQuote = Trimmed.Find(TEXT("\""), ESearchCase::CaseSensitive, ESearchDir::FromStart, ColonPos + 1);
					if (OpenQuote != INDEX_NONE)
					{
						FString Extracted;
						Extracted.Reserve(FMath::Min(MaxTransitionTagLen, Trimmed.Len() - OpenQuote));
						for (int32 i = OpenQuote + 1; i < Trimmed.Len() && Extracted.Len() < MaxTransitionTagLen; ++i)
						{
							const TCHAR Ch = Trimmed[i];
							if (Ch == TEXT('\\') && (i + 1) < Trimmed.Len())
							{
								Extracted.AppendChar(Trimmed[++i]);
							}
							else if (Ch == TEXT('"'))
							{
								break;
							}
							else
							{
								Extracted.AppendChar(Ch);
							}
						}
						return Extracted;
					}
				}
			}
			return FString();
		}

		return Trimmed.Len() > MaxTransitionTagLen ? Trimmed.Left(MaxTransitionTagLen) : Trimmed;
	}

	static bool TryHandleBuiltInSystemMessage(const FString& Target, const FString& Method, const FString& Payload)
	{
		if (!Target.Equals(TEXT("__embed"), ESearchCase::IgnoreCase))
		{
			return false;
		}

		if (TryHandleSetPauseMessage(Target, Method, Payload))
		{
			return true;
		}
		if (Method.Equals(TEXT("ping"), ESearchCase::IgnoreCase))
		{
			FUnrealEmbedBridge::SendMessageToHost(TEXT("__embed"), TEXT("pong"), FUnrealEmbedBridge::GetRuntimeMetricsJson());
			return true;
		}
		if (Method.Equals(TEXT("getMetrics"), ESearchCase::IgnoreCase))
		{
			FUnrealEmbedBridge::SendMessageToHost(TEXT("__embed"), TEXT("metrics"), FUnrealEmbedBridge::GetRuntimeMetricsJson());
			return true;
		}
		if (Method.Equals(TEXT("trimMemory"), ESearchCase::IgnoreCase))
		{
			FUnrealEmbedBridge::TrimMemoryForBackground();
			FUnrealEmbedBridge::SendMessageToHost(TEXT("__embed"), TEXT("memoryTrimmed"), FUnrealEmbedBridge::GetRuntimeMetricsJson());
			return true;
		}
		if (Method.Equals(TEXT("purgeForTransition"), ESearchCase::IgnoreCase))
		{
			FUnrealEmbedBridge::PurgeMemoryForTransition(ExtractTransitionTag(Payload));
			return true;
		}

		return false;
	}

	static void AppendBoundedLocked(TArray<FPendingHostMessage>& Queue, const TCHAR* QueueName, FPendingHostMessage&& Msg)
	{
		if (Queue.Num() >= MaxPendingMessages)
		{
			UE_LOG(LogUnrealEmbed, Warning, TEXT("UnrealEmbed %s queue full (%d); dropping oldest message %s.%s"),
				QueueName, MaxPendingMessages, *Queue[0].Target, *Queue[0].Method);
			Queue.RemoveAt(0);
		}
		Queue.Add(MoveTemp(Msg));
	}

	static bool HasAnyLiveListenerOnGameThread()
	{
		check(IsInGameThread());
		if (GOnHostMessageNative.IsBound())
		{
			return true;
		}

		TArray<TWeakObjectPtr<UUnrealEmbedSubsystem>> SubsystemsSnapshot;
		{
			FScopeLock Lock(&GBridgeLock);
			GSubsystems.RemoveAll([](const TWeakObjectPtr<UUnrealEmbedSubsystem>& Ptr) { return !Ptr.IsValid(); });
			SubsystemsSnapshot = GSubsystems;
		}

		for (const TWeakObjectPtr<UUnrealEmbedSubsystem>& WeakSub : SubsystemsSnapshot)
		{
			if (UUnrealEmbedSubsystem* Sub = WeakSub.Get())
			{
				Sub->OnHostMessage.RemoveAll(nullptr);
				if (Sub->OnHostMessage.IsBound() && Sub->OnHostMessage.GetAllObjects().Num() > 0)
				{
					return true;
				}
			}
		}

		return false;
	}

	static bool DeliverSingleMessageOnGameThread(const FPendingHostMessage& Msg)
	{
		check(IsInGameThread());
		if (IsEngineExitRequested())
		{
			return true;
		}

		if (TryHandleBuiltInSystemMessage(Msg.Target, Msg.Method, Msg.Payload))
		{
			return true;
		}

		bool bDelivered = false;
		if (GOnHostMessageNative.IsBound())
		{
			GOnHostMessageNative.Broadcast(Msg.Target, Msg.Method, Msg.Payload);
			bDelivered = true;
		}

		TArray<TWeakObjectPtr<UUnrealEmbedSubsystem>> SubsystemsSnapshot;
		{
			FScopeLock Lock(&GBridgeLock);
			GSubsystems.RemoveAll([](const TWeakObjectPtr<UUnrealEmbedSubsystem>& Ptr) { return !Ptr.IsValid(); });
			SubsystemsSnapshot = GSubsystems;
		}

		for (const TWeakObjectPtr<UUnrealEmbedSubsystem>& WeakSub : SubsystemsSnapshot)
		{
			if (UUnrealEmbedSubsystem* Sub = WeakSub.Get())
			{
				// Compact expired bindings and verify at least one live (non-garbage) UObject is bound.
				Sub->OnHostMessage.RemoveAll(nullptr);
				if (Sub->OnHostMessage.IsBound() && Sub->OnHostMessage.GetAllObjects().Num() > 0)
				{
					Sub->HandleHostMessage(Msg.Target, Msg.Method, Msg.Payload);
					bDelivered = true;
				}
			}
		}

		return bDelivered;
	}

	static void DrainPendingMessagesIfListenersReady()
	{
		check(IsInGameThread());
		if (IsEngineExitRequested())
		{
			return;
		}

		bool bHasPending = false;
		{
			FScopeLock Lock(&GBridgeLock);
			bHasPending = !GPendingMessages.IsEmpty();
		}
		if (!bHasPending || !HasAnyLiveListenerOnGameThread())
		{
			return;
		}

		TArray<FPendingHostMessage> PendingBatch;
		{
			FScopeLock Lock(&GBridgeLock);
			PendingBatch = MoveTemp(GPendingMessages);
			GPendingMessages.Reset();
		}

		for (int32 Index = 0; Index < PendingBatch.Num(); ++Index)
		{
			if (IsEngineExitRequested())
			{
				return;
			}
			if (!DeliverSingleMessageOnGameThread(PendingBatch[Index]))
			{
				// Listener unbound mid-drain: preserve strict FIFO order by prepending undelivered tail.
				FScopeLock Lock(&GBridgeLock);
				TArray<FPendingHostMessage> Reordered;
				const int32 TailCount = PendingBatch.Num() - Index;
				Reordered.Reserve(FMath::Min(MaxPendingMessages, TailCount + GPendingMessages.Num()));
				for (int32 TailIdx = Index; TailIdx < PendingBatch.Num(); ++TailIdx)
				{
					AppendBoundedLocked(Reordered, TEXT("pending"), MoveTemp(PendingBatch[TailIdx]));
				}
				for (FPendingHostMessage& Existing : GPendingMessages)
				{
					AppendBoundedLocked(Reordered, TEXT("pending"), MoveTemp(Existing));
				}
				GPendingMessages = MoveTemp(Reordered);
				return;
			}
		}
	}

	static void DrainMessagesOnGameThread()
	{
		if (IsEngineExitRequested() || !IsOnInitializedGameThread())
		{
			FScopeLock Lock(&GBridgeLock);
			GDrainScheduled = false;
			return;
		}

		if (GIsDeliveringOnGameThread)
		{
			return;
		}
		GIsDeliveringOnGameThread = true;
		ON_SCOPE_EXIT
		{
			GIsDeliveringOnGameThread = false;
		};

		for (;;)
		{
			if (IsEngineExitRequested())
			{
				FScopeLock Lock(&GBridgeLock);
				GDrainScheduled = false;
				return;
			}

			// Always drain buffered startup messages before newer incoming messages (strict FIFO).
			DrainPendingMessagesIfListenersReady();

			TArray<FPendingHostMessage> IncomingBatch;
			{
				FScopeLock Lock(&GBridgeLock);
				if (GIncomingMessages.IsEmpty())
				{
					GDrainScheduled = false;
					return;
				}
				IncomingBatch = MoveTemp(GIncomingMessages);
				GIncomingMessages.Reset();
			}

			for (FPendingHostMessage& Msg : IncomingBatch)
			{
				if (IsEngineExitRequested())
				{
					FScopeLock Lock(&GBridgeLock);
					GDrainScheduled = false;
					return;
				}

				if (!Msg.Target.Equals(TEXT("__embed"), ESearchCase::IgnoreCase))
				{
					DrainPendingMessagesIfListenersReady();
				}

				if (!DeliverSingleMessageOnGameThread(Msg))
				{
					FScopeLock Lock(&GBridgeLock);
					AppendBoundedLocked(GPendingMessages, TEXT("pending"), MoveTemp(Msg));
				}
			}
		}
	}
}

class FUnrealEmbedModule : public IUnrealEmbedModule
{
public:
	virtual void StartupModule() override
	{
		UE_LOG(LogUnrealEmbed, Log, TEXT("UnrealEmbed module initialized (embedded=%s)"),
			FUnrealEmbedBridge::IsEmbeddedMode() ? TEXT("true") : TEXT("false"));
	}

	virtual void ShutdownModule() override
	{
		TFunction<void(const FString&, const FString&, const FString&)> OldSender;
		TFunction<void()> OldReadyCallback;
		TFunction<void(bool)> OldPauseHandler;
		{
			FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
			OldSender = MoveTemp(UnrealEmbedPrivate::GHostMessageSender);
			OldReadyCallback = MoveTemp(UnrealEmbedPrivate::GHostReadyCallback);
			OldPauseHandler = MoveTemp(UnrealEmbedPrivate::GPlatformPauseHandler);
			UnrealEmbedPrivate::GSubsystems.Empty();
			UnrealEmbedPrivate::GIncomingMessages.Empty();
			UnrealEmbedPrivate::GPendingMessages.Empty();
			UnrealEmbedPrivate::GLastMetricsJsonSnapshot.Empty();
			UnrealEmbedPrivate::GHasNotifiedReady = false;
			UnrealEmbedPrivate::GDrainScheduled = false;
			UnrealEmbedPrivate::GPauseDispatchInProgress = false;
			UnrealEmbedPrivate::GPauseRevision = 0;
			UnrealEmbedPrivate::GDispatchedPauseRevision = 0;
			UnrealEmbedPrivate::GIsRenderingPaused.store(false, std::memory_order_release);
			UnrealEmbedPrivate::GIsEmbeddedMode.store(false, std::memory_order_release);
		}
		UnrealEmbedPrivate::GOnHostMessageNative.Clear();
		UnrealEmbedPrivate::GIsTrimmingMemory.store(false, std::memory_order_release);
		UnrealEmbedPrivate::GIsDeliveringOnGameThread = false;
		// OldSender, OldReadyCallback, OldPauseHandler are destroyed outside GBridgeLock.
	}
};

IMPLEMENT_MODULE(FUnrealEmbedModule, UnrealEmbed)

void FUnrealEmbedBridge::SetEmbeddedMode(bool bInEmbedded)
{
	UnrealEmbedPrivate::GIsEmbeddedMode.store(bInEmbedded, std::memory_order_release);
}

bool FUnrealEmbedBridge::IsEmbeddedMode()
{
	return UnrealEmbedPrivate::GIsEmbeddedMode.load(std::memory_order_acquire);
}

void FUnrealEmbedBridge::RegisterHostMessageSender(TFunction<void(const FString&, const FString&, const FString&)> InSender)
{
	TFunction<void(const FString&, const FString&, const FString&)> OldSender;
	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		OldSender = MoveTemp(UnrealEmbedPrivate::GHostMessageSender);
		UnrealEmbedPrivate::GHostMessageSender = MoveTemp(InSender);
	}
	// OldSender destroyed outside GBridgeLock.
}

void FUnrealEmbedBridge::RegisterHostReadyCallback(TFunction<void()> InCallback)
{
	TFunction<void()> OldCallback;
	TFunction<void()> CallbackToInvoke;
	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		OldCallback = MoveTemp(UnrealEmbedPrivate::GHostReadyCallback);
		UnrealEmbedPrivate::GHostReadyCallback = MoveTemp(InCallback);
		if (UnrealEmbedPrivate::GHasNotifiedReady && UnrealEmbedPrivate::GHostReadyCallback)
		{
			CallbackToInvoke = UnrealEmbedPrivate::GHostReadyCallback;
		}
	}
	// OldCallback destroyed outside GBridgeLock.

	if (CallbackToInvoke)
	{
		CallbackToInvoke();
	}
}

void FUnrealEmbedBridge::RegisterPlatformPauseHandler(TFunction<void(bool)> InHandler)
{
	TFunction<void(bool)> OldHandler;
	bool bShouldDispatch = false;
	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		OldHandler = MoveTemp(UnrealEmbedPrivate::GPlatformPauseHandler);
		UnrealEmbedPrivate::GPlatformPauseHandler = MoveTemp(InHandler);

		if (UnrealEmbedPrivate::GPlatformPauseHandler)
		{
			if (UnrealEmbedPrivate::GIsRenderingPaused.load(std::memory_order_acquire))
			{
				// Replay latched pause state onto the newly registered platform handler.
				if (UnrealEmbedPrivate::GDispatchedPauseRevision == UnrealEmbedPrivate::GPauseRevision)
				{
					++UnrealEmbedPrivate::GPauseRevision;
				}
				if (!UnrealEmbedPrivate::GPauseDispatchInProgress)
				{
					UnrealEmbedPrivate::GPauseDispatchInProgress = true;
					bShouldDispatch = true;
				}
			}
			else
			{
				UnrealEmbedPrivate::GDispatchedPauseRevision = UnrealEmbedPrivate::GPauseRevision;
			}
		}
	}
	// OldHandler destroyed outside GBridgeLock.

	if (bShouldDispatch)
	{
		UnrealEmbedPrivate::DispatchPendingPauseTransitions();
	}
}

void FUnrealEmbedBridge::SendMessageToHost(const FString& Target, const FString& Method, const FString& Payload)
{
	TFunction<void(const FString&, const FString&, const FString&)> SenderCopy;
	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		SenderCopy = UnrealEmbedPrivate::GHostMessageSender;
	}

	if (SenderCopy)
	{
		SenderCopy(Target, Method, Payload);
	}
	else
	{
		UE_LOG(LogUnrealEmbed, Verbose, TEXT("SendMessageToHost dropped (no host sender registered): %s.%s"), *Target, *Method);
	}
}

void FUnrealEmbedBridge::DispatchHostMessage(const FString& Target, const FString& Method, const FString& Payload)
{
	if (IsEngineExitRequested())
	{
		return;
	}

	// Handle __embed.setPause directly on the caller's thread so unpause ("false") is never
	// blocked behind a suspended Game Thread queue.
	if (UnrealEmbedPrivate::TryHandleSetPauseMessage(Target, Method, Payload))
	{
		return;
	}

	const bool bOnInitializedGT = UnrealEmbedPrivate::IsOnInitializedGameThread();
	bool bShouldPostDrain = false;
	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		UnrealEmbedPrivate::AppendBoundedLocked(
			UnrealEmbedPrivate::GIncomingMessages,
			TEXT("incoming"),
			{ Target, Method, Payload });

		if (!bOnInitializedGT && !UnrealEmbedPrivate::GDrainScheduled && UnrealEmbedPrivate::CanPostToGameThread())
		{
			UnrealEmbedPrivate::GDrainScheduled = true;
			bShouldPostDrain = true;
		}
	}

	if (bOnInitializedGT)
	{
		UnrealEmbedPrivate::DrainMessagesOnGameThread();
	}
	else if (bShouldPostDrain)
	{
		if (!UnrealEmbedPrivate::PostToGameThread([]()
		{
			UnrealEmbedPrivate::DrainMessagesOnGameThread();
		}))
		{
			FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
			UnrealEmbedPrivate::GDrainScheduled = false;
		}
	}
}

void FUnrealEmbedBridge::NotifyHostReady()
{
	if (IsEngineExitRequested())
	{
		return;
	}

	auto FinishReadyOnGameThread = []()
	{
		if (IsEngineExitRequested())
		{
			return;
		}

		FUnrealEmbedBridge::FlushPendingHostMessages();

		bool bFirstNotification = false;
		TFunction<void()> ReadyCopy;
		{
			FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
			if (!UnrealEmbedPrivate::GHasNotifiedReady)
			{
				UnrealEmbedPrivate::GHasNotifiedReady = true;
				bFirstNotification = true;
				ReadyCopy = UnrealEmbedPrivate::GHostReadyCallback;
			}
		}

		if (bFirstNotification)
		{
			if (ReadyCopy)
			{
				ReadyCopy();
			}

			bool bHasSender = false;
			{
				FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
				bHasSender = static_cast<bool>(UnrealEmbedPrivate::GHostMessageSender);
			}
			if (bHasSender)
			{
				SendMessageToHost(TEXT("__embed"), TEXT("ready"), GetRuntimeMetricsJson());
			}
		}
	};

	if (UnrealEmbedPrivate::IsOnInitializedGameThread())
	{
		FinishReadyOnGameThread();
	}
	else if (UnrealEmbedPrivate::CanPostToGameThread())
	{
		UnrealEmbedPrivate::PostToGameThread(MoveTemp(FinishReadyOnGameThread));
	}
}

void FUnrealEmbedBridge::SetRenderingPaused(bool bInPaused)
{
	if (!IsEmbeddedMode())
	{
		return;
	}

	bool bShouldDispatch = false;
	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		UnrealEmbedPrivate::GIsRenderingPaused.store(bInPaused, std::memory_order_release);
		++UnrealEmbedPrivate::GPauseRevision;
		if (UnrealEmbedPrivate::GPlatformPauseHandler && !UnrealEmbedPrivate::GPauseDispatchInProgress)
		{
			UnrealEmbedPrivate::GPauseDispatchInProgress = true;
			bShouldDispatch = true;
		}
	}

	if (bShouldDispatch)
	{
		UnrealEmbedPrivate::DispatchPendingPauseTransitions();
	}
}

void FUnrealEmbedBridge::SyncPlatformPauseState(bool bPaused)
{
	if (!IsEmbeddedMode())
	{
		return;
	}

	FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
	UnrealEmbedPrivate::GIsRenderingPaused.store(bPaused, std::memory_order_release);
}

bool FUnrealEmbedBridge::IsRenderingPaused()
{
	return UnrealEmbedPrivate::GIsRenderingPaused.load(std::memory_order_acquire);
}

void FUnrealEmbedBridge::TrimMemoryForBackground()
{
	if (IsEngineExitRequested() || !GIsGameThreadIdInitialized || GGameThreadId == 0)
	{
		return;
	}

	auto DoTrimOnGameThread = []()
	{
		if (IsEngineExitRequested() || !GIsGameThreadIdInitialized || GGameThreadId == 0 || !GEngine || IsGarbageCollecting())
		{
			return;
		}

		if (UnrealEmbedPrivate::GIsTrimmingMemory.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}
		ON_SCOPE_EXIT
		{
			UnrealEmbedPrivate::GIsTrimmingMemory.store(false, std::memory_order_release);
		};

		// UEngine::TrimMemory() runs synchronous full GC, flushes rendering commands/RHI resources,
		// and broadcasts FCoreDelegates::GetMemoryTrimDelegate() on the Game Thread.
		GEngine->TrimMemory();

		// Release unused GPU render target pools on RenderThread (GPU pools only; never call
		// FMemory::Trim() off the Game Thread).
		if (GIsThreadedRendering && GIsRHIInitialized && !IsEngineExitRequested())
		{
			ENQUEUE_RENDER_COMMAND(UnrealEmbedTrimRenderMemory)([](FRHICommandListImmediate& RHICmdList)
			{
				GRenderTargetPool.FreeUnusedResources();
				GRenderTargetPool.TickPoolElements();
				RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThreadFlushResources);
			});
			FlushRenderingCommands();
		}

		// Trim allocator thread caches once on the Game Thread without re-broadcasting GetMemoryTrimDelegate.
		if (FMalloc* Malloc = UE::Private::GMalloc)
		{
			Malloc->Trim(true);
		}
	};

	if (UnrealEmbedPrivate::IsOnInitializedGameThread())
	{
		DoTrimOnGameThread();
	}
	else if (UnrealEmbedPrivate::CanPostToGameThread())
	{
		UnrealEmbedPrivate::PostToGameThread(MoveTemp(DoTrimOnGameThread));
	}
}

void FUnrealEmbedBridge::PurgeMemoryForTransition(const FString& TransitionTag)
{
	if (IsEngineExitRequested() || !GIsGameThreadIdInitialized || GGameThreadId == 0)
	{
		return;
	}

	auto DoTransitionPurgeOnGameThread = [TagCopy = TransitionTag]()
	{
		if (IsEngineExitRequested() || !GIsGameThreadIdInitialized || GGameThreadId == 0 || !GEngine || IsGarbageCollecting())
		{
			return;
		}

		if (UnrealEmbedPrivate::GIsTrimmingMemory.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}
		ON_SCOPE_EXIT
		{
			UnrealEmbedPrivate::GIsTrimmingMemory.store(false, std::memory_order_release);
		};

		const double StartSeconds = FPlatformTime::Seconds();
		const FPlatformMemoryStats MemBefore = FPlatformMemory::GetStats();
		const double UsedBeforeMB = static_cast<double>(MemBefore.UsedPhysical) / (1024.0 * 1024.0);

		// Finish in-flight async package loads so newly unloaded levels/mini-games do not retain
		// stale object references across the upcoming full GC purge.
		FlushAsyncLoading();

		// Release forced streaming requests and drain pending streaming I/O with a bounded wait
		// so open-world texture/mesh mips can be reclaimed cleanly before entering a mini-game.
		if (!IStreamingManager::HasShutdown())
		{
			FStreamingManagerCollection& StreamingManager = IStreamingManager::Get();
			StreamingManager.CancelForcedResources();
			StreamingManager.BlockTillAllRequestsFinished(1.0f, false);
		}

		// Run full synchronous GC, flush RHI/VT pending resources, and broadcast MemoryTrimDelegate.
		GEngine->TrimMemory();

		// Release unused GPU render target pools on RenderThread.
		if (GIsThreadedRendering && GIsRHIInitialized && !IsEngineExitRequested())
		{
			ENQUEUE_RENDER_COMMAND(UnrealEmbedTransitionPurgeRenderMemory)([](FRHICommandListImmediate& RHICmdList)
			{
				GRenderTargetPool.FreeUnusedResources();
				GRenderTargetPool.TickPoolElements();
				RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThreadFlushResources);
			});
			FlushRenderingCommands();
		}

		// Trim allocator thread caches once on the Game Thread.
		if (FMalloc* Malloc = UE::Private::GMalloc)
		{
			Malloc->Trim(true);
		}

		const double DurationMs = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
		const FPlatformMemoryStats MemAfter = FPlatformMemory::GetStats();
		const double UsedAfterMB = static_cast<double>(MemAfter.UsedPhysical) / (1024.0 * 1024.0);
		const double ReclaimedMB = UsedBeforeMB - UsedAfterMB;
		const FString MetricsJson = GetRuntimeMetricsJson();

		UE_LOG(LogUnrealEmbed, Log, TEXT("Transition memory purge [%s] completed in %.1f ms (%.1f MB -> %.1f MB, reclaimed %.1f MB)"),
			TagCopy.IsEmpty() ? TEXT("default") : *TagCopy, DurationMs, UsedBeforeMB, UsedAfterMB, ReclaimedMB);

		const FString ResponseJson = FString::Printf(
			TEXT("{\"tag\":\"%s\",\"durationMs\":%s,\"usedPhysicalMBBefore\":%s,\"usedPhysicalMBAfter\":%s,\"reclaimedMB\":%s,\"metrics\":%s}"),
			*EscapeJsonString(TagCopy),
			*FormatJsonNumber(DurationMs, 1),
			*FormatJsonNumber(UsedBeforeMB, 1),
			*FormatJsonNumber(UsedAfterMB, 1),
			*FormatJsonNumber(ReclaimedMB, 1),
			*MetricsJson);
		SendMessageToHost(TEXT("__embed"), TEXT("transitionPurged"), ResponseJson);
	};

	if (UnrealEmbedPrivate::IsOnInitializedGameThread())
	{
		DoTransitionPurgeOnGameThread();
	}
	else if (UnrealEmbedPrivate::CanPostToGameThread())
	{
		UnrealEmbedPrivate::PostToGameThread(MoveTemp(DoTransitionPurgeOnGameThread));
	}
}

FString FUnrealEmbedBridge::EscapeJsonString(const FString& In)
{
	FString Out;
	Out.Reserve(In.Len() + 8);
	for (const TCHAR Ch : In)
	{
		switch (Ch)
		{
		case TEXT('"'):  Out += TEXT("\\\""); break;
		case TEXT('\\'): Out += TEXT("\\\\"); break;
		case TEXT('\b'): Out += TEXT("\\b"); break;
		case TEXT('\f'): Out += TEXT("\\f"); break;
		case TEXT('\n'): Out += TEXT("\\n"); break;
		case TEXT('\r'): Out += TEXT("\\r"); break;
		case TEXT('\t'): Out += TEXT("\\t"); break;
		default:
		{
			const uint32 CodeUnit = static_cast<uint32>(static_cast<std::make_unsigned_t<TCHAR>>(Ch));
			if (CodeUnit < 0x20u)
			{
				static const TCHAR HexDigits[] = TEXT("0123456789abcdef");
				Out += TEXT("\\u00");
				Out.AppendChar(HexDigits[(CodeUnit >> 4) & 0x0Fu]);
				Out.AppendChar(HexDigits[CodeUnit & 0x0Fu]);
			}
			else
			{
				Out.AppendChar(Ch);
			}
			break;
		}
		}
	}
	return Out;
}

FString FUnrealEmbedBridge::FormatJsonNumber(double Value, int32 DecimalPlaces)
{
	if (!FMath::IsFinite(Value))
	{
		Value = 0.0;
	}

	const int32 ClampedDecimals = FMath::Clamp(DecimalPlaces, 0, 6);
	int64 Scale = 1;
	for (int32 i = 0; i < ClampedDecimals; ++i)
	{
		Scale *= 10;
	}

	const bool bNegative = Value < 0.0;
	const double ClampedAbs = FMath::Min(FMath::Abs(Value), 1e12);
	const int64 Scaled = FMath::RoundToInt64(ClampedAbs * static_cast<double>(Scale));
	if (Scaled == 0)
	{
		if (ClampedDecimals == 0)
		{
			return TEXT("0");
		}
		FString ZeroOut;
		ZeroOut.Reserve(ClampedDecimals + 2);
		ZeroOut += TEXT("0.");
		for (int32 i = 0; i < ClampedDecimals; ++i)
		{
			ZeroOut.AppendChar(TEXT('0'));
		}
		return ZeroOut;
	}

	const uint64 Whole = static_cast<uint64>(Scaled / Scale);
	const int64 Frac = Scaled % Scale;

	FString Out;
	Out.Reserve(24);
	if (bNegative)
	{
		Out.AppendChar(TEXT('-'));
	}
	UnrealEmbedPrivate::AppendUInt64Decimal(Out, Whole);

	if (ClampedDecimals > 0)
	{
		Out.AppendChar(TEXT('.'));
		int64 Divisor = Scale / 10;
		for (int32 i = 0; i < ClampedDecimals; ++i)
		{
			const int64 Digit = (Frac / Divisor) % 10;
			Out.AppendChar(static_cast<TCHAR>(TEXT('0') + Digit));
			Divisor /= 10;
		}
	}

	return Out;
}

FString FUnrealEmbedBridge::GetRuntimeMetricsJson()
{
	if (!UnrealEmbedPrivate::IsOnInitializedGameThread())
	{
		{
			FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
			if (!UnrealEmbedPrivate::GLastMetricsJsonSnapshot.IsEmpty())
			{
				return UnrealEmbedPrivate::GLastMetricsJsonSnapshot;
			}
		}

		return FString::Printf(
			TEXT("{\"platform\":\"%s\",\"embedded\":%s,\"paused\":%s,\"fps\":0.0,\"frameTimeMs\":0.00,\"usedPhysicalMB\":0.0,\"availablePhysicalMB\":0.0,\"totalPhysicalMB\":0.0,\"texturePoolMB\":0.0,\"uObjects\":0,\"rhi\":\"\",\"gpu\":\"\"}"),
			UnrealEmbedPrivate::GetMetricsPlatformName(),
			IsEmbeddedMode() ? TEXT("true") : TEXT("false"),
			IsRenderingPaused() ? TEXT("true") : TEXT("false"));
	}

	const FPlatformMemoryStats MemStats = FPlatformMemory::GetStats();
	const double UsedMB = static_cast<double>(MemStats.UsedPhysical) / (1024.0 * 1024.0);
	const double FreeMB = static_cast<double>(MemStats.AvailablePhysical) / (1024.0 * 1024.0);
	const double TotalMB = static_cast<double>(MemStats.TotalPhysical) / (1024.0 * 1024.0);
	const double TexPoolMB = static_cast<double>(GTexturePoolSize) / (1024.0 * 1024.0);
	const int32 NumUObjects = GUObjectArray.GetObjectArrayNum();
	const FString RHIName = EscapeJsonString(FApp::GetGraphicsRHI());
	const FString GPUName = EscapeJsonString(GRHIAdapterName);

	FString Result = FString::Printf(
		TEXT("{\"platform\":\"%s\",\"embedded\":%s,\"paused\":%s,\"fps\":%s,\"frameTimeMs\":%s,\"usedPhysicalMB\":%s,\"availablePhysicalMB\":%s,\"totalPhysicalMB\":%s,\"texturePoolMB\":%s,\"uObjects\":%d,\"rhi\":\"%s\",\"gpu\":\"%s\"}"),
		UnrealEmbedPrivate::GetMetricsPlatformName(),
		IsEmbeddedMode() ? TEXT("true") : TEXT("false"),
		IsRenderingPaused() ? TEXT("true") : TEXT("false"),
		*FormatJsonNumber(GAverageFPS, 1),
		*FormatJsonNumber(GAverageMS, 2),
		*FormatJsonNumber(UsedMB, 1),
		*FormatJsonNumber(FreeMB, 1),
		*FormatJsonNumber(TotalMB, 1),
		*FormatJsonNumber(TexPoolMB, 1),
		NumUObjects,
		*RHIName,
		*GPUName);

	{
		FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
		UnrealEmbedPrivate::GLastMetricsJsonSnapshot = Result;
	}

	return Result;
}

FOnUnrealEmbedNativeMessage& FUnrealEmbedBridge::OnHostMessage()
{
	return UnrealEmbedPrivate::GOnHostMessageNative;
}

void FUnrealEmbedBridge::FlushPendingHostMessages()
{
	if (IsEngineExitRequested())
	{
		return;
	}

	if (!UnrealEmbedPrivate::IsOnInitializedGameThread())
	{
		if (UnrealEmbedPrivate::CanPostToGameThread())
		{
			UnrealEmbedPrivate::PostToGameThread([]()
			{
				FUnrealEmbedBridge::FlushPendingHostMessages();
			});
		}
		return;
	}

	UnrealEmbedPrivate::DrainMessagesOnGameThread();
}

void FUnrealEmbedBridge::RegisterSubsystem(UUnrealEmbedSubsystem* Subsystem)
{
	if (!Subsystem)
	{
		return;
	}
	FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
	UnrealEmbedPrivate::GSubsystems.AddUnique(Subsystem);
}

void FUnrealEmbedBridge::UnregisterSubsystem(UUnrealEmbedSubsystem* Subsystem)
{
	if (!Subsystem)
	{
		return;
	}
	FScopeLock Lock(&UnrealEmbedPrivate::GBridgeLock);
	UnrealEmbedPrivate::GSubsystems.RemoveAll([Subsystem](const TWeakObjectPtr<UUnrealEmbedSubsystem>& Ptr)
	{
		return !Ptr.IsValid() || Ptr.Get() == Subsystem;
	});
}
