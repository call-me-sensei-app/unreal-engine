// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Queue.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/CriticalSection.h"
#include "HAL/Runnable.h"
#include "InputCoreTypes.h"
#include "Templates/UniquePtr.h"
#include "Engine/EngineBaseTypes.h"

#include <atomic>

class FRunnableThread;
class UWorld;

namespace UE::AgentEditor
{
	class FAgentEditorHost;

	/**
	 * Line-delimited JSON-RPC 2.0 stdin/stdout (or script-file) control bridge for -AgentEditor mode.
	 * Reads commands on a background thread (or from -AgentEditorScript=<file>) and dispatches
	 * them on the Game Thread in FIFO order, supporting multi-frame async operations (capture,
	 * start_pie, stop_pie, wait_frames) without blocking Slate or the renderer.
	 */
	class FAgentEditorCli
	{
	public:
		explicit FAgentEditorCli(FAgentEditorHost& InHost);
		~FAgentEditorCli();

		void Start(const FString& InScriptPath);
		void Stop();
		void Tick(float DeltaTime);
		bool HasPendingWork() const { return ActivePendingCommand.IsSet() || !PendingLines.IsEmpty(); }

	private:
		enum class EPendingOpType : uint8
		{
			Capture,
			StartPIE,
			StopPIE,
			WaitFrames,
			ReleaseKey,
			HoldAxis
		};

		struct FPendingCommand
		{
			EPendingOpType Type = EPendingOpType::WaitFrames;
			TSharedPtr<FJsonValue> Id;
			bool bHasId = true;
			int32 RemainingFrames = 0;
			double StartTimeSeconds = 0.0;
			double TimeoutSeconds = 30.0;
			FString OutputPath;
			bool bSimulate = false;
			bool bWaitForPlayWorld = false;
			FKey InputKey;
			float AxisValue = 0.0f;
			bool bRestoreViewMode = false;
			EViewModeIndex SavedViewMode = VMI_Lit;
			FName SavedBufferVisualizationMode = NAME_None;
			int32 RemainingCompilePasses = 0;
			int32 FramesAfterCompile = 2;
		};

		class FStdinReaderRunnable : public FRunnable
		{
		public:
			explicit FStdinReaderRunnable(FAgentEditorCli& InOwner);
			virtual uint32 Run() override;
			virtual void Stop() override;

		private:
			FAgentEditorCli& Owner;
			std::atomic<bool> bStopRequested{false};
		};

		void EnqueueLine(FString&& Line);
		void OnStdinEof();

		void ProcessLine(const FString& Line);
		void DispatchCommand(const TSharedPtr<FJsonValue>& Id, bool bHasId, const FString& Method, const TSharedPtr<FJsonObject>& Params);
		void TickPendingCommand();

		TSharedRef<FJsonObject> BuildStatusObject() const;
		UWorld* GetActiveWorld() const;

		void EmitReadyNotification();
		void SendResult(const TSharedPtr<FJsonValue>& Id, bool bHasId, const TSharedRef<FJsonObject>& ResultObj);
		void SendError(const TSharedPtr<FJsonValue>& Id, bool bHasId, int32 Code, const FString& Message);
		void WriteJsonLine(const TSharedRef<FJsonObject>& JsonObj);

		FAgentEditorHost& Host;
		TUniquePtr<FStdinReaderRunnable> ReaderRunnable;
		FRunnableThread* ReaderThread = nullptr;

		TQueue<FString, EQueueMode::Mpsc> PendingLines;
		std::atomic<int32> QueuedLineCount{0};
		TOptional<FPendingCommand> ActivePendingCommand;

		FCriticalSection OutputMutex;
		FString OutputFilePath;
		FString ResponsePrefix;
		FString ConfinedCaptureDir;
		bool bExecDisabled = false;
		bool bStarted = false;
		bool bScriptMode = false;
		bool bScriptHadError = false;
		bool bQuitOnEof = false;
		std::atomic<bool> bInputEof{false};
	};
}
