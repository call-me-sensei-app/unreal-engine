// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AgentEditor/AgentEditorGPUSlot.h"
#include "CoreMinimal.h"
#include "IAssetViewport.h"
#include "LevelEditorViewport.h"
#include "SEditorViewport.h"
#include "UnrealEdMisc.h"
#include "UObject/StrongObjectPtr.h"

class FViewport;
class FSceneViewport;
class SWindow;
class UGameViewportClient;
class UTypedElementSelectionSet;
class UWorld;

namespace UE::AgentEditor
{
	class FAgentEditorMainFrameProvider;
	class FAgentEditorCli;

	struct FAgentCaptureResult
	{
		bool bSuccess = false;
		FString OutputPath;
		FString ErrorMessage;
		int32 Width = 0;
		int32 Height = 0;
		int64 FileSizeBytes = 0;
		double NonBlackRatio = 0.0;
	};

	/**
	 * Lightweight LevelEditorViewportClient used by -AgentEditor mode.
	 * Runs without constructing SLevelEditor UI chrome, supports on-demand rendering
	 * when idle, and registers itself as GCurrentLevelEditingViewportClient so
	 * SceneCaptureToolset, EditorToolset, and PixelStreaming2 work out of the box.
	 */
	class FAgentEditorViewportClient : public FLevelEditorViewportClient
	{
	public:
		explicit FAgentEditorViewportClient(const TSharedPtr<SEditorViewport>& InViewport);
		virtual ~FAgentEditorViewportClient() override;

		// FEditorViewportClient / FLevelEditorViewportClient interface
		virtual bool IsLevelEditorClient() const override { return true; }
		virtual bool WantsDrawWhenAppIsHidden() const override { return true; }
		virtual void Tick(float DeltaSeconds) override;
		virtual bool InputKey(const FInputKeyEventArgs& InEventArgs) override;
		virtual bool InputAxis(const FInputKeyEventArgs& InEventArgs) override;

		/** Request N settle frames to be rendered on demand while not in continuous realtime mode. */
		void RequestSettleFrames(int32 NumFrames = 2);

		/** Consume one pending settle frame; returns true if more frames remain. */
		bool ConsumeSettleFrame();

		int32 GetPendingSettleFrames() const { return PendingSettleFrames; }
		double GetLastInputTimeSeconds() const { return LastInputTimeSeconds; }

		void HandleMapChanged(UWorld* InWorld, EMapChangeType MapChangeType);
		void SetGridEnabled(bool bEnabled);
		void ResetViewHistory();
		bool IsGridEnabled() const { return DrawHelper.bDrawGrid; }

	private:
		int32 PendingSettleFrames = 0;
		double LastInputTimeSeconds = 0.0;
	};

	/**
	 * Chromeless single-viewport widget for -AgentEditor mode.
	 * Implements IAssetViewport so Play-In-Editor (PIE) and Simulate-In-Editor (SIE)
	 * run seamlessly inside the same single SWindow without creating or destroying extra windows.
	 */
	class SAgentEditorViewport
		: public SEditorViewport
		, public IAssetViewport
	{
	public:
		SLATE_BEGIN_ARGS(SAgentEditorViewport) {}
		SLATE_END_ARGS()

		void Construct(const FArguments& InArgs);
		virtual ~SAgentEditorViewport() override;

		// SEditorViewport interface
		virtual TSharedRef<FEditorViewportClient> MakeEditorViewportClient() override;
		virtual TSharedPtr<SWidget> BuildViewportToolbar() override { return nullptr; }
		virtual const FSlateBrush* OnGetViewportBorderBrush() const override { return nullptr; }
		virtual EVisibility OnGetFocusedViewportIndicatorVisibility() const override { return EVisibility::Collapsed; }
		virtual bool IsVisible() const override;
		virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override;

		// IAssetViewport interface
		virtual void StartPlayInEditorSession(UGameViewportClient* PlayClient, const bool bInSimulateInEditor) override;
		virtual void EndPlayInEditorSession() override;
		virtual void SwapViewportsForSimulateInEditor() override;
		virtual void SwapViewportsForPlayInEditor() override;
		virtual void OnSimulateSessionStarted() override;
		virtual void OnSimulateSessionFinished() override;
		virtual void RegisterGameViewportIfPIE() override;
		virtual bool HasPlayInEditorViewport() const override;
		virtual TSharedPtr<FSceneViewport> GetSharedActiveViewport() const override;
		virtual FEditorViewportClient& GetAssetViewportClient() override;
		virtual FViewport* GetActiveViewport() override;
		virtual void MakeImmersive(const bool bWantImmersive, const bool bAllowAnimation) override;
		virtual bool IsImmersive() const override;
		virtual void ToggleGameView() override;
		virtual bool IsInGameView() const override;
		virtual void AddOverlayWidget(TSharedRef<SWidget> OverlaidWidget, int32 ZOrder = INDEX_NONE) override;
		virtual void RemoveOverlayWidget(TSharedRef<SWidget> OverlaidWidget) override;
		virtual TSharedRef<const SWidget> AsWidget() const override;
		virtual TSharedRef<SWidget> AsWidget() override;
		virtual TWeakPtr<SViewport> GetViewportWidget() override;

		bool IsPlayInEditorViewportActive() const;
		TSharedPtr<FAgentEditorViewportClient> GetAgentViewportClient() const { return AgentViewportClient; }
		void RequestRenderFrames(int32 NumFrames = 2);
		void SetRealtimeEnabled(bool bEnabled);
		void SetStreamingRealtimeForced(bool bForced);
		bool IsRealtimeEnabled() const;

		/** Read pixels from the currently active viewport (Edit or PIE) and encode to PNG. */
		FAgentCaptureResult CaptureFrameToPng(const FString& OutputPath) const;

	private:
		TSharedPtr<FAgentEditorViewportClient> AgentViewportClient;
		TSharedPtr<FSceneViewport> ActiveViewport;
		TSharedPtr<FSceneViewport> InactiveViewport;
		TSharedPtr<SWidget> InactiveViewportWidgetEditorContent;
		TWeakObjectPtr<UGameViewportClient> PlayClient;
		FDelegateHandle PIEPreviewFeatureLevelChangedHandle;
		FVector SavedPrePIELocation = FVector::ZeroVector;
		FRotator SavedPrePIERotation = FRotator::ZeroRotator;
		float SavedPrePIEFOV = 90.0f;
		bool bHasSavedPrePIECamera = false;
		bool bImmersive = false;
	};

	/**
	 * Process-wide host for -AgentEditor mode.
	 * Owns the IEditorMainFrameProvider registration, single SAgentEditorViewport reference,
	 * on-demand render pump, and optional stdin/stdout JSON-RPC CLI bridge.
	 */
	class FAgentEditorHost
	{
	public:
		static FAgentEditorHost& Get();

		/** Register IEditorMainFrameProvider before MainFrame creates the main window. */
		void Initialize();

		/** Called once EditorInit has finished creating the main window and loading startup state. */
		void OnEditorInitialized();

		/** Tear down CLI bridge, ticker, and MainFrame provider on EditorExit. */
		void Shutdown();

		bool IsInitialized() const { return bInitialized; }

		TSharedPtr<SAgentEditorViewport> GetAgentViewport() const { return ViewportWidget.Pin(); }
		TSharedPtr<IAssetViewport> GetAssetViewport() const;
		TSharedPtr<FAgentEditorViewportClient> GetViewportClient() const;
		FViewport* GetActiveViewport() const;
		FIntPoint GetDesiredResolution() const { return DesiredResolution; }

		void SetViewportWidget(const TSharedPtr<SAgentEditorViewport>& InViewport);

		/** Forwarded from EditorServer when LevelEditor is not loaded. */
		void NotifyMapChanged(UWorld* InWorld, EMapChangeType MapChangeType);

		/** Forwarded from UUnrealEdEngine::RedrawLevelEditingViewports when LevelEditor is not loaded. */
		void RequestRedraw(bool bInvalidateHitProxies = false, int32 NumSettleFrames = 2);

		/** Forwarded from UUnrealEdEngine::TakeHighResScreenShots when LevelEditor is not loaded. */
		void TakeHighResScreenShot();

		void SetRealtime(bool bEnabled);
		bool IsRealtime() const;

		bool IsInPIE() const;
		bool IsInSIE() const;
		bool IsLowMemEnabled() const { return bLowMemMode; }
		bool IsLowQualityEnabled() const { return bLowQualityMode; }
		bool ShouldTrimMemoryOnTransition() const;
		bool IsCompilingAssetsOrShaders() const;

		/** Apply -AgentEditorLowMem / -AgentEditorLowQuality / -AgentEditorTexturePoolMB= budgets. */
		void ApplyLowMemoryBudgets();

		/** Run GC + optional render flush + allocator trim to reclaim RAM & VRAM. */
		void TrimMemory(bool bFlushRendering, double& OutBeforeMB, double& OutAfterMB, bool bCollectGarbage = true);

		/** Defer allocator trim to the next tick after PIE/SIE teardown completes (avoids mid-teardown GC reentrancy). */
		void SchedulePostTransitionMemoryTrim();

		bool NotifyActivity(double SecondsLeft = MAX_dbl);

		int32 ConsumeConvergenceFrames();

		bool IsGPUMemoryReleased() const { return bGPUMemoryReleased; }

		/** Inject synthetic keyboard / mouse button input into active PIE, SIE, or Edit viewport. */
		bool InjectKeyEvent(const FKey& Key, EInputEvent EventType, bool* OutHandled = nullptr);

		/** Inject synthetic analog axis / mouse delta input into active PIE, SIE, or Edit viewport. */
		bool InjectAxisEvent(const FKey& Key, float Delta, float DeltaTime, int32 NumSamples = 1, bool* OutHandled = nullptr);

		/**
		 * Returns the desired max engine tick rate (Hz) for -AgentEditor mode:
		 * 0.0f (uncapped/normal) while active (PIE, SIE, realtime, connected streaming peers, shader/asset compilation, settle frames, CLI work, or recent user input),
		 * or AgentEditor.IdleTickRate (default 15 Hz) when idle in Edit Mode to cut idle CPU to ~8%.
		 */
		float GetDesiredMaxTickRate() const;

	private:
		FAgentEditorHost() = default;
		~FAgentEditorHost();

		bool TickHost(float DeltaTime);
		bool IsIdle() const;
		void ApplyGPUBudgets();
		void TickIdleRelease();
		void ReleaseGPUMemory();
		bool AcquireGPUSlot(double SecondsLeft = MAX_dbl);

		bool bInitialized = false;
		bool bLowMemMode = false;
		bool bLowQualityMode = false;
		bool bExplicitRealtime = false;
		bool bStreamingForcedRealtime = false;
		bool bPendingPostPIEMemoryTrim = false;
		bool bGPUMemoryReleased = false;
		bool bWasInPIE = false;
		bool bNeedsConvergence = false;
		double LastActivitySeconds = 0.0;
		FAgentGPUSlot GPUSlot;
		int32 LastSeenRealtimeCVar = 0;
		int32 LastSeenGridCVar = 0;
		FIntPoint DesiredResolution = FIntPoint(1280, 720);
		TStrongObjectPtr<UTypedElementSelectionSet> SelectionSet;
		TUniquePtr<FAgentEditorMainFrameProvider> MainFrameProvider;
		TUniquePtr<FAgentEditorCli> CliBridge;
		TWeakPtr<SAgentEditorViewport> ViewportWidget;
		FTSTicker::FDelegateHandle TickerHandle;
	};
}
