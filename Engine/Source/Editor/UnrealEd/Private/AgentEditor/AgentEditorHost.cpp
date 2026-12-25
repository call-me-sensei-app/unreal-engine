// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AgentEditor/AgentEditorHost.h"
#include "AgentEditor/AgentEditorSaveGuard.h"
#include "AgentEditor/AgentEditorCli.h"

#include "AssetCompilingManager.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Editor/UnrealEdEngine.h"
#include "EditorModeManager.h"
#include "Elements/Framework/TypedElementSelectionSet.h"
#include "Engine/GameViewportClient.h"
#include "Engine/Selection.h"
#include "Engine/World.h"
#include "Features/IModularFeatures.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformTime.h"
#include "HAL/UnrealMemory.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Input/Events.h"
#include "InputKeyEventArgs.h"
#include "Interfaces/IEditorMainFrameProvider.h"
#include "Misc/AgentMode.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "RenderingThread.h"
#include "RenderTargetPool.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "ShaderCompiler.h"
#include "Slate/SGameLayerManager.h"
#include "Slate/SceneViewport.h"
#include "UnrealClient.h"
#include "UnrealEdGlobals.h"
#include "UObject/UObjectGlobals.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentEditor, Log, All);

namespace UE::AgentEditor
{
	namespace Private
	{
		static TAutoConsoleVariable<int32> CVarAgentEditorRealtime(
			TEXT("AgentEditor.Realtime"),
			0,
			TEXT("When 1, the -AgentEditor viewport renders continuously in Edit Mode. When 0 (default), it renders on demand when dirty or during PIE."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorGrid(
			TEXT("AgentEditor.Grid"),
			0,
			TEXT("When 1, draws the editor floor grid in the -AgentEditor viewport (default 0 for clean agent renders)."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorSettleFrames(
			TEXT("AgentEditor.SettleFrames"),
			2,
			TEXT("Default number of on-demand frames rendered after scene/camera mutations in -AgentEditor mode."),
			ECVF_Default);

		static TAutoConsoleVariable<float> CVarAgentEditorIdleTickRate(
			TEXT("AgentEditor.IdleTickRate"),
			15.0f,
			TEXT("Max engine tick rate (Hz) while -AgentEditor is idle in Edit Mode (not in PIE, not realtime, no connected streaming peers, no pending settle frames or CLI work). 0 disables throttling."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorLowMem(
			TEXT("AgentEditor.LowMem"),
			0,
			TEXT("When 1 (or -AgentEditorLowMem), applies tighter VRAM/texture/render-target pool caps while preserving full visual parity."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorLowQuality(
			TEXT("AgentEditor.LowQuality"),
			0,
			TEXT("When 1 (or -AgentEditorLowQuality), additionally lowers shadow CSM resolution and disables Lumen reflections to further cut GPU cost (trades visual parity)."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorTexturePoolSizeMB(
			TEXT("AgentEditor.TexturePoolSizeMB"),
			0,
			TEXT("Optional texture streaming pool cap in MB for -AgentEditor mode (CLI: -AgentEditorTexturePoolMB=<N>; 0 leaves project default untouched unless -AgentEditorLowMem is active)."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorTrimMemoryOnTransition(
			TEXT("AgentEditor.TrimMemoryOnTransition"),
			1,
			TEXT("When 1, runs allocator trim after stop_pie and load_map in -AgentEditor mode."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorGPUBudgets(
			TEXT("AgentEditor.GPUBudgets"),
			1,
			TEXT("When 1, -AgentEditor drops the hidden edit scene during PIE, grows the Nanite pool on demand and uses a 2048-page shadow pool up to 1080p, so several editors fit on one GPU. 0 keeps project defaults."),
			ECVF_Default);

		static TAutoConsoleVariable<float> CVarAgentEditorIdleReleaseSeconds(
			TEXT("AgentEditor.IdleReleaseSeconds"),
#if PLATFORM_LINUX
			5.0f,
#else
			0.0f,
#endif
			TEXT("Seconds without CLI work after which an idle -AgentEditor in Edit Mode frees its scene GPU memory. The next command restores it. 0 disables (default 5s on Linux, 0 on other platforms)."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorGPUSlots(
			TEXT("AgentEditor.GPUSlots"),
			-1,
			TEXT("How many -AgentEditor processes may render at the same time on this machine. Others wait for a slot. -1 derives it from video memory, 0 disables."),
			ECVF_Default);

		static TAutoConsoleVariable<float> CVarAgentEditorGPUSlotTimeout(
			TEXT("AgentEditor.GPUSlotTimeout"),
			120.0f,
			TEXT("Seconds to wait for a GPU slot before rendering without one."),
			ECVF_Default);

		static TAutoConsoleVariable<int32> CVarAgentEditorConvergenceFrames(
			TEXT("AgentEditor.ConvergenceFrames"),
			32,
			TEXT("Minimum settle frames for the first capture after the edit scene was rebuilt (after PIE or an idle release), so Lumen, shadows and exposure match a warm viewport."),
			ECVF_Default);

		static const FText DisableRealtimeOnPIEText = NSLOCTEXT("AgentEditor", "DisableRealtimeOnPIE", "Disable AgentEditor Viewport Realtime for PIE");
		static const FText StreamingRealtimeOverrideText = NSLOCTEXT("AgentEditor", "StreamingRealtimeOverride", "AgentEditor PixelStreaming2 Active Peer");
	}

	// =========================================================================
	// FAgentEditorMainFrameProvider
	// =========================================================================

	class FAgentEditorMainFrameProvider : public IEditorMainFrameProvider
	{
	public:
		explicit FAgentEditorMainFrameProvider(FAgentEditorHost& InHost)
			: Host(InHost)
		{
		}

		virtual bool IsRequestingMainFrameControl() const override
		{
			return UE::AgentMode::IsAgentEditorEnabled();
		}

		virtual FMainFrameWindowOverrides GetDesiredWindowConfiguration() const override
		{
			FMainFrameWindowOverrides Overrides;
			const FString ProjectName = FApp::HasProjectName() ? FString(FApp::GetProjectName()) : TEXT("UnrealEngine");
			Overrides.WindowTitle = FText::FromString(FString::Printf(TEXT("Unreal Agent Editor - %s"), *ProjectName));
			const FIntPoint Res = Host.GetDesiredResolution();
			Overrides.WindowSize = FVector2D(static_cast<double>(Res.X), static_cast<double>(Res.Y));
			Overrides.bInitiallyMaximized = false;
			Overrides.CenterRules = EAutoCenter::PreferredWorkArea;
			const bool bOffScreen = FSlateApplication::IsInitialized() && FSlateApplication::Get().IsRenderingOffScreen();
			Overrides.bEmbedTitleAreaContent = bOffScreen;
			Overrides.bIsUserSizable = !bOffScreen;
			Overrides.bSupportsMaximize = !bOffScreen;
			Overrides.bSupportsMinimize = !bOffScreen;
			return Overrides;
		}

		virtual TSharedRef<SWidget> CreateMainFrameContentWidget() const override
		{
			TSharedRef<SAgentEditorViewport> NewViewport = SNew(SAgentEditorViewport);
			Host.SetViewportWidget(NewViewport);
			return NewViewport;
		}

	private:
		FAgentEditorHost& Host;
	};

	// =========================================================================
	// FAgentEditorViewportClient
	// =========================================================================

	FAgentEditorViewportClient::FAgentEditorViewportClient(const TSharedPtr<SEditorViewport>& InViewport)
		: FLevelEditorViewportClient(nullptr)
	{
		EditorViewportWidget = InViewport;

		SetViewportType(LVT_Perspective);
		SetViewModes(VMI_Lit, VMI_Lit);
		SetViewLocation(FVector(-400.0, 0.0, 200.0));
		SetViewRotation(FRotator(-15.0, 0.0, 0.0));

		// Clean visual defaults for agentic rendering (toggleable via CVar or CLI).
		DrawHelper.bDrawGrid = (Private::CVarAgentEditorGrid.GetValueOnGameThread() != 0);
		DrawHelper.bDrawPivot = false;
		DrawHelper.bDrawBaseInfo = false;
		DrawHelper.bDrawWorldBox = false;
		DrawHelper.bDrawKillZ = false;
		EngineShowFlags.SetGrid(DrawHelper.bDrawGrid);
		EngineShowFlags.SetSelectionOutline(false);
		bSetListenerPosition = true;

		// Default to on-demand rendering in Edit Mode unless explicitly enabled.
		const bool bStartRealtime =
			FParse::Param(FCommandLine::Get(), TEXT("AgentEditorRealtime")) ||
			(Private::CVarAgentEditorRealtime.GetValueOnGameThread() != 0);
		SetRealtime(bStartRealtime);

		// Register as the active level editing viewport so built-in toolsets
		// (SceneCaptureToolset, EditorToolset, RedrawAllViewports) find us immediately.
		GCurrentLevelEditingViewportClient = this;

		// Bind selection-change notifications & gizmo interaction customizations (mirrors SLevelViewport).
		if (GUnrealEd && GUnrealEd->GetSelectedActors() && GUnrealEd->GetSelectedActors()->GetElementSelectionSet())
		{
			InitializeViewportInteraction();
		}

		// Render initial settle frames once Slate lays out the viewport.
		RequestSettleFrames(FMath::Max(2, Private::CVarAgentEditorSettleFrames.GetValueOnGameThread()));
	}

	FAgentEditorViewportClient::~FAgentEditorViewportClient()
	{
		if (GCurrentLevelEditingViewportClient == this)
		{
			GCurrentLevelEditingViewportClient = nullptr;
		}
		if (GLastKeyLevelEditingViewportClient == this)
		{
			GLastKeyLevelEditingViewportClient = nullptr;
		}
	}

	void FAgentEditorViewportClient::Tick(float DeltaSeconds)
	{
		FLevelEditorViewportClient::Tick(DeltaSeconds);
	}

	bool FAgentEditorViewportClient::InputKey(const FInputKeyEventArgs& InEventArgs)
	{
		// Wake on-demand rendering and unthrottle ticks when a local user interacts with the viewport window.
		LastInputTimeSeconds = FPlatformTime::Seconds();
		RequestSettleFrames(2);
		return FLevelEditorViewportClient::InputKey(InEventArgs);
	}

	bool FAgentEditorViewportClient::InputAxis(const FInputKeyEventArgs& InEventArgs)
	{
		LastInputTimeSeconds = FPlatformTime::Seconds();
		RequestSettleFrames(2);
		return FLevelEditorViewportClient::InputAxis(InEventArgs);
	}

	void FAgentEditorViewportClient::RequestSettleFrames(int32 NumFrames)
	{
		PendingSettleFrames = FMath::Max(PendingSettleFrames, FMath::Max(1, NumFrames));
		Invalidate(true, false);
		if (TSharedPtr<SEditorViewport> ViewportPtr = EditorViewportWidget.Pin())
		{
			ViewportPtr->Invalidate();
		}
	}

	bool FAgentEditorViewportClient::ConsumeSettleFrame()
	{
		if (PendingSettleFrames > 0)
		{
			--PendingSettleFrames;
			Invalidate(false, false);
			if (TSharedPtr<SEditorViewport> ViewportPtr = EditorViewportWidget.Pin())
			{
				ViewportPtr->Invalidate();
			}
		}
		return PendingSettleFrames > 0;
	}

	void FAgentEditorViewportClient::HandleMapChanged(UWorld* InWorld, EMapChangeType MapChangeType)
	{
		OnMapChanged(InWorld, MapChangeType);
	}

	void FAgentEditorViewportClient::ResetViewHistory()
	{
		ViewState.Destroy();
		ViewState.Allocate(GetWorld() ? GetWorld()->GetFeatureLevel() : GMaxRHIFeatureLevel);
	}

	void FAgentEditorViewportClient::SetGridEnabled(bool bEnabled)
	{
		DrawHelper.bDrawGrid = bEnabled;
		EngineShowFlags.SetGrid(bEnabled);
		RequestSettleFrames(2);
	}

	// =========================================================================
	// SAgentEditorViewport
	// =========================================================================

	void SAgentEditorViewport::Construct(const FArguments& InArgs)
	{
		SEditorViewport::Construct(SEditorViewport::FArguments());

		ActiveViewport = SceneViewport;

		if (AgentViewportClient.IsValid())
		{
			// Always report visible in -AgentEditor mode so -RenderOffScreen and
			// on-demand rendering never get suppressed by idle LastTickTime thresholds.
			AgentViewportClient->VisibilityDelegate.BindSP(this, &SAgentEditorViewport::IsVisible);
		}
	}

	SAgentEditorViewport::~SAgentEditorViewport()
	{
		if (PIEPreviewFeatureLevelChangedHandle.IsValid() && GEditor)
		{
			GEditor->OnPreviewShaderPlatformChanged().Remove(PIEPreviewFeatureLevelChangedHandle);
			PIEPreviewFeatureLevelChangedHandle.Reset();
		}

		if (HasPlayInEditorViewport() && FSlateApplication::IsInitialized())
		{
			FSlateApplication::Get().UnregisterGameViewport();
		}

		// Release extra references to SceneViewport before ~SEditorViewport() asserts SceneViewport.IsUnique().
		InactiveViewportWidgetEditorContent.Reset();
		InactiveViewport.Reset();
		ActiveViewport.Reset();
		PlayClient.Reset();
		AgentViewportClient.Reset();
	}

	TSharedRef<FEditorViewportClient> SAgentEditorViewport::MakeEditorViewportClient()
	{
		AgentViewportClient = MakeShared<FAgentEditorViewportClient>(SharedThis(this));
		return AgentViewportClient.ToSharedRef();
	}

	bool SAgentEditorViewport::IsVisible() const
	{
		return true;
	}

	void SAgentEditorViewport::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
	{
		SEditorViewport::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);

		if (!IsPlayInEditorViewportActive() && AgentViewportClient.IsValid())
		{
			if (!AgentViewportClient->IsRealtime() && AgentViewportClient->GetPendingSettleFrames() > 0)
			{
				AgentViewportClient->ConsumeSettleFrame();
			}
		}
	}

	void SAgentEditorViewport::StartPlayInEditorSession(UGameViewportClient* InPlayClient, const bool bInSimulateInEditor)
	{
		check(!HasPlayInEditorViewport());
		check(!InactiveViewport.IsValid());
		check(ActiveViewport.IsValid() && AgentViewportClient.IsValid());
		check(ActiveViewport->GetClient() == AgentViewportClient.Get());

		SavedPrePIELocation = AgentViewportClient->GetViewLocation();
		SavedPrePIERotation = AgentViewportClient->GetViewRotation();
		SavedPrePIEFOV = AgentViewportClient->ViewFOV;
		bHasSavedPrePIECamera = true;

		AgentViewportClient->PrepareCameraForPIE();
		if (Private::CVarAgentEditorGPUBudgets.GetValueOnGameThread() != 0)
		{
			AgentViewportClient->ResetViewHistory();
		}
		PlayClient = InPlayClient;

		InactiveViewport = ActiveViewport;
		InactiveViewportWidgetEditorContent = ViewportWidget->GetContent();

		FSlateApplication::Get().ClearKeyboardFocus(EFocusCause::SetDirectly);

		ActiveViewport = FSceneViewport::Create(PlayClient.Get(), ViewportWidget.ToSharedRef());
		ActiveViewport->SetPlayInEditorViewport(true);

		const ULevelEditorPlaySettings* PlaySettings = GetDefault<ULevelEditorPlaySettings>();
		const bool bGameGetsMouseControl = PlaySettings ? PlaySettings->GameGetsMouseControl : false;
		ActiveViewport->SetPlayInEditorGetsMouseControl(bGameGetsMouseControl);
		ActiveViewport->SetPlayInEditorIsSimulate(bInSimulateInEditor);
		ActiveViewport->OnPlayWorldViewportSwapped(*InactiveViewport);

		AgentViewportClient->AddRealtimeOverride(false, Private::DisableRealtimeOnPIEText);

		FSlateApplication::Get().RegisterGameViewport(ViewportWidget.ToSharedRef());

		if (GEngine)
		{
			GEngine->BroadcastLevelActorListChanged();
		}

		if (GEditor)
		{
			PIEPreviewFeatureLevelChangedHandle = GEditor->OnPreviewShaderPlatformChanged().AddLambda(
				[WeakPlayClient = TWeakObjectPtr<UGameViewportClient>(InPlayClient)](EShaderPlatform NewShaderPlatform)
				{
					if (UGameViewportClient* PinnedClient = WeakPlayClient.Get())
					{
						if (UWorld* PlayWorld = PinnedClient->GetWorld())
						{
							PlayWorld->ShaderPlatformChanged(NewShaderPlatform, true);
						}
					}
				});
		}

		UE_LOG(LogAgentEditor, Log, TEXT("Started in-window %s session in SAgentEditorViewport."),
			bInSimulateInEditor ? TEXT("SIE") : TEXT("PIE"));
	}

	void SAgentEditorViewport::EndPlayInEditorSession()
	{
		if (!HasPlayInEditorViewport())
		{
			return;
		}

		if (FSlateApplication::IsInitialized())
		{
			FSlateApplication::Get().UnregisterGameViewport();
		}

		if (AgentViewportClient.IsValid())
		{
			AgentViewportClient->RemoveRealtimeOverride(Private::DisableRealtimeOnPIEText, /*bCheckMissingOverride=*/false);
		}

		PlayClient.Reset();

		if (IsPlayInEditorViewportActive() && InactiveViewport.IsValid())
		{
			TSharedPtr<FSceneViewport> EndingGameViewport = ActiveViewport;
			ActiveViewport = InactiveViewport;
			ActiveViewport->OnPlayWorldViewportSwapped(*EndingGameViewport);
		}

		// Restore pre-PIE/SIE editor camera unconditionally (in SIE, ActiveViewport was already swapped back).
		if (AgentViewportClient.IsValid())
		{
			AgentViewportClient->RestoreCameraFromPIE();
			AgentViewportClient->RemoveCameraRoll();
			if (bHasSavedPrePIECamera)
			{
				AgentViewportClient->SetViewLocation(SavedPrePIELocation);
				AgentViewportClient->SetViewRotation(SavedPrePIERotation);
				AgentViewportClient->ViewFOV = SavedPrePIEFOV;
				AgentViewportClient->FOVAngle = SavedPrePIEFOV;
			}
			if (AgentViewportClient->Viewport)
			{
				AgentViewportClient->Viewport->InvalidateHitProxy();
			}
		}
		bHasSavedPrePIECamera = false;

		InactiveViewport.Reset();

		if (ViewportWidget.IsValid() && ActiveViewport.IsValid())
		{
			ViewportWidget->SetViewportInterface(ActiveViewport.ToSharedRef());
			ViewportWidget->SetContent(InactiveViewportWidgetEditorContent);
		}
		InactiveViewportWidgetEditorContent.Reset();

		if (PIEPreviewFeatureLevelChangedHandle.IsValid() && GEditor)
		{
			GEditor->OnPreviewShaderPlatformChanged().Remove(PIEPreviewFeatureLevelChangedHandle);
			PIEPreviewFeatureLevelChangedHandle.Reset();
		}

		if (GEngine)
		{
			GEngine->BroadcastLevelActorListChanged();
		}

		// Force fresh frames back in Edit Mode.
		RequestRenderFrames(FMath::Max(2, Private::CVarAgentEditorSettleFrames.GetValueOnGameThread()));

		// Defer allocator trim until after EndPlayMap() completes its own teardown and GC.
		if (Private::CVarAgentEditorTrimMemoryOnTransition.GetValueOnGameThread() != 0)
		{
			FAgentEditorHost::Get().SchedulePostTransitionMemoryTrim();
		}

		UE_LOG(LogAgentEditor, Log, TEXT("Ended in-window PIE session; restored SAgentEditorViewport to Edit Mode."));
	}

	void SAgentEditorViewport::SwapViewportsForSimulateInEditor()
	{
		if (!IsPlayInEditorViewportActive() || !InactiveViewport.IsValid())
		{
			return;
		}

		FSlateApplication::Get().UnregisterGameViewport();

		TSharedPtr<FSceneViewport> TempViewport = ActiveViewport;
		ActiveViewport = InactiveViewport;
		InactiveViewport = TempViewport;

		ViewportWidget->SetContent(InactiveViewportWidgetEditorContent);
		ActiveViewport->OnPlayWorldViewportSwapped(*InactiveViewport);

		if (TSharedPtr<IGameLayerManager> GameLayerManager = PlayClient.IsValid() ? PlayClient->GetGameLayerManager() : nullptr)
		{
			GameLayerManager->SetSceneViewport(ActiveViewport.Get());
		}

		ViewportWidget->SetViewportInterface(ActiveViewport.ToSharedRef());
		RequestRenderFrames(2);
	}

	void SAgentEditorViewport::SwapViewportsForPlayInEditor()
	{
		if (IsPlayInEditorViewportActive() || !HasPlayInEditorViewport() || !InactiveViewport.IsValid())
		{
			return;
		}

		TSharedPtr<FSceneViewport> TempViewport = ActiveViewport;
		ActiveViewport = InactiveViewport;
		InactiveViewport = TempViewport;

		ActiveViewport->OnPlayWorldViewportSwapped(*InactiveViewport);

		if (TSharedPtr<IGameLayerManager> GameLayerManager = PlayClient.IsValid() ? PlayClient->GetGameLayerManager() : nullptr)
		{
			GameLayerManager->SetSceneViewport(ActiveViewport.Get());
		}

		InactiveViewportWidgetEditorContent = ViewportWidget->GetContent();
		ViewportWidget->SetViewportInterface(ActiveViewport.ToSharedRef());
		FSlateApplication::Get().RegisterGameViewport(ViewportWidget.ToSharedRef());
	}

	void SAgentEditorViewport::OnSimulateSessionStarted()
	{
		if (AgentViewportClient.IsValid())
		{
			AgentViewportClient->SetIsSimulateInEditorViewport(true);
			if (AgentViewportClient->Viewport)
			{
				AgentViewportClient->Viewport->InvalidateHitProxy();
			}
		}
	}

	void SAgentEditorViewport::OnSimulateSessionFinished()
	{
		if (AgentViewportClient.IsValid())
		{
			AgentViewportClient->SetIsSimulateInEditorViewport(false);
			if (AgentViewportClient->Viewport)
			{
				AgentViewportClient->Viewport->InvalidateHitProxy();
			}
		}
	}

	void SAgentEditorViewport::RegisterGameViewportIfPIE()
	{
		if (ActiveViewport.IsValid() && ActiveViewport->IsPlayInEditorViewport())
		{
			FSlateApplication::Get().RegisterGameViewport(ViewportWidget.ToSharedRef());
		}
	}

	bool SAgentEditorViewport::HasPlayInEditorViewport() const
	{
		return (ActiveViewport.IsValid() && ActiveViewport->IsPlayInEditorViewport()) ||
			(InactiveViewport.IsValid() && InactiveViewport->IsPlayInEditorViewport());
	}

	bool SAgentEditorViewport::IsPlayInEditorViewportActive() const
	{
		return ActiveViewport.IsValid() && ActiveViewport->IsPlayInEditorViewport();
	}

	TSharedPtr<FSceneViewport> SAgentEditorViewport::GetSharedActiveViewport() const
	{
		return ActiveViewport;
	}

	FEditorViewportClient& SAgentEditorViewport::GetAssetViewportClient()
	{
		check(AgentViewportClient.IsValid());
		return *AgentViewportClient;
	}

	FViewport* SAgentEditorViewport::GetActiveViewport()
	{
		return ActiveViewport.Get();
	}

	void SAgentEditorViewport::MakeImmersive(const bool bWantImmersive, const bool bAllowAnimation)
	{
		bImmersive = bWantImmersive;
	}

	bool SAgentEditorViewport::IsImmersive() const
	{
		return bImmersive;
	}

	void SAgentEditorViewport::ToggleGameView()
	{
		if (AgentViewportClient.IsValid())
		{
			AgentViewportClient->SetGameView(!AgentViewportClient->IsInGameView());
			RequestRenderFrames(2);
		}
	}

	bool SAgentEditorViewport::IsInGameView() const
	{
		return AgentViewportClient.IsValid() && AgentViewportClient->IsInGameView();
	}

	void SAgentEditorViewport::AddOverlayWidget(TSharedRef<SWidget> OverlaidWidget, int32 ZOrder)
	{
		SEditorViewport::AddOverlayWidget(OverlaidWidget, ZOrder);
	}

	void SAgentEditorViewport::RemoveOverlayWidget(TSharedRef<SWidget> OverlaidWidget)
	{
		SEditorViewport::RemoveOverlayWidget(OverlaidWidget);
	}

	TSharedRef<const SWidget> SAgentEditorViewport::AsWidget() const
	{
		return SharedThis(this);
	}

	TSharedRef<SWidget> SAgentEditorViewport::AsWidget()
	{
		return SharedThis(this);
	}

	TWeakPtr<SViewport> SAgentEditorViewport::GetViewportWidget()
	{
		return ViewportWidget;
	}

	void SAgentEditorViewport::RequestRenderFrames(int32 NumFrames)
	{
		if (AgentViewportClient.IsValid())
		{
			AgentViewportClient->RequestSettleFrames(NumFrames);
		}
		Invalidate();
	}

	void SAgentEditorViewport::SetRealtimeEnabled(bool bEnabled)
	{
		if (!AgentViewportClient.IsValid())
		{
			return;
		}
		// Never stack realtime overrides while PIE is active; just update the underlying base preference.
		AgentViewportClient->SetRealtime(bEnabled);
		if (bEnabled && !IsPlayInEditorViewportActive())
		{
			Invalidate();
		}
	}

	void SAgentEditorViewport::SetStreamingRealtimeForced(bool bForced)
	{
		if (!AgentViewportClient.IsValid())
		{
			return;
		}
		AgentViewportClient->RemoveRealtimeOverride(Private::StreamingRealtimeOverrideText, /*bCheckMissingOverride=*/false);
		if (bForced && !IsPlayInEditorViewportActive())
		{
			AgentViewportClient->AddRealtimeOverride(true, Private::StreamingRealtimeOverrideText);
			Invalidate();
		}
	}

	bool SAgentEditorViewport::IsRealtimeEnabled() const
	{
		return AgentViewportClient.IsValid() && AgentViewportClient->IsRealtime();
	}

	FAgentCaptureResult SAgentEditorViewport::CaptureFrameToPng(const FString& OutputPath) const
	{
		FAgentCaptureResult Result;
		Result.OutputPath = OutputPath;

		FSceneViewport* TargetViewport = ActiveViewport.Get();
		if (!TargetViewport)
		{
			Result.ErrorMessage = TEXT("No active FSceneViewport available");
			return Result;
		}

		// Ensure viewport has valid non-zero dimensions and a freshly drawn backbuffer.
		FIntPoint Size = TargetViewport->GetSizeXY();
		if (Size.X <= 0 || Size.Y <= 0)
		{
			const FIntPoint FallbackRes = FAgentEditorHost::Get().GetDesiredResolution();
			TargetViewport->UpdateViewportRHI(false, FallbackRes.X, FallbackRes.Y, EWindowMode::Windowed, PF_Unknown);
			Size = TargetViewport->GetSizeXY();
		}

		if (Size.X <= 0 || Size.Y <= 0)
		{
			Result.ErrorMessage = TEXT("Viewport size is zero (cannot capture)");
			return Result;
		}

		// Synchronously draw the active viewport (Edit or PIE) and flush GPU commands before ReadPixels.
		TargetViewport->Draw(true);
		FlushRenderingCommands();

		TArray<FColor> Pixels;
		if (!TargetViewport->ReadPixels(Pixels))
		{
			Result.ErrorMessage = TEXT("FViewport::ReadPixels returned false");
			return Result;
		}

		if (Pixels.Num() != Size.X * Size.Y)
		{
			Result.ErrorMessage = FString::Printf(TEXT("Pixel count mismatch: got %d expected %d (%dx%d)"),
				Pixels.Num(), Size.X * Size.Y, Size.X, Size.Y);
			return Result;
		}

		int64 NonBlackPixels = 0;
		for (FColor& Pixel : Pixels)
		{
			if (Pixel.R > 2 || Pixel.G > 2 || Pixel.B > 2)
			{
				++NonBlackPixels;
			}
			Pixel.A = 255;
		}

		IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
		TSharedPtr<IImageWrapper> ImageWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
		if (!ImageWrapper.IsValid() ||
			!ImageWrapper->SetRaw(Pixels.GetData(), Pixels.Num() * sizeof(FColor), Size.X, Size.Y, ERGBFormat::BGRA, 8))
		{
			Result.ErrorMessage = TEXT("Failed to initialize PNG ImageWrapper");
			return Result;
		}

		const TArray64<uint8> CompressedPng = ImageWrapper->GetCompressed(0);
		if (CompressedPng.Num() == 0)
		{
			Result.ErrorMessage = TEXT("PNG compression produced 0 bytes");
			return Result;
		}

		FString FullPath = FPaths::ConvertRelativePathToFull(OutputPath);
		FPaths::CollapseRelativeDirectories(FullPath);
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(FullPath), true);

		if (!FFileHelper::SaveArrayToFile(CompressedPng, *FullPath))
		{
			Result.ErrorMessage = FString::Printf(TEXT("Failed to write PNG file: %s"), *FullPath);
			return Result;
		}

		Result.bSuccess = true;
		Result.OutputPath = FullPath;
		Result.Width = Size.X;
		Result.Height = Size.Y;
		Result.FileSizeBytes = CompressedPng.Num();
		Result.NonBlackRatio = Pixels.Num() > 0 ? static_cast<double>(NonBlackPixels) / static_cast<double>(Pixels.Num()) : 0.0;
		return Result;
	}

	// =========================================================================
	// FAgentEditorHost
	// =========================================================================

	FAgentEditorHost& FAgentEditorHost::Get()
	{
		static FAgentEditorHost Instance;
		return Instance;
	}

	FAgentEditorHost::~FAgentEditorHost()
	{
		Shutdown();
	}

	void FAgentEditorHost::Initialize()
	{
		if (bInitialized || !UE::AgentMode::IsAgentEditorEnabled())
		{
			return;
		}

		int32 ResX = 1280;
		int32 ResY = 720;
		FParse::Value(FCommandLine::Get(), TEXT("ResX="), ResX);
		FParse::Value(FCommandLine::Get(), TEXT("ResY="), ResY);
		DesiredResolution = FIntPoint(FMath::Clamp(ResX, 320, 7680), FMath::Clamp(ResY, 240, 4320));

		float CmdIdleHz = -1.0f;
		if (FParse::Value(FCommandLine::Get(), TEXT("AgentEditorIdleHz="), CmdIdleHz) && CmdIdleHz >= 0.0f)
		{
			Private::CVarAgentEditorIdleTickRate->Set(CmdIdleHz, ECVF_SetByCommandline);
		}

		if (FParse::Param(FCommandLine::Get(), TEXT("AgentEditorRealtime")))
		{
			Private::CVarAgentEditorRealtime->Set(1, ECVF_SetByCommandline);
		}
		LastSeenRealtimeCVar = Private::CVarAgentEditorRealtime.GetValueOnGameThread();
		bExplicitRealtime = (LastSeenRealtimeCVar != 0);
		LastSeenGridCVar = Private::CVarAgentEditorGrid.GetValueOnGameThread();

		if (FParse::Param(FCommandLine::Get(), TEXT("AgentEditorLowMem")))
		{
			Private::CVarAgentEditorLowMem->Set(1, ECVF_SetByCommandline);
		}
		bLowMemMode = (Private::CVarAgentEditorLowMem.GetValueOnGameThread() != 0);

		if (FParse::Param(FCommandLine::Get(), TEXT("AgentEditorLowQuality")))
		{
			Private::CVarAgentEditorLowQuality->Set(1, ECVF_SetByCommandline);
		}
		bLowQualityMode = (Private::CVarAgentEditorLowQuality.GetValueOnGameThread() != 0);

		int32 CmdTexPoolMB = 0;
		if (FParse::Value(FCommandLine::Get(), TEXT("AgentEditorTexturePoolMB="), CmdTexPoolMB) && CmdTexPoolMB > 0)
		{
			Private::CVarAgentEditorTexturePoolSizeMB->Set(CmdTexPoolMB, ECVF_SetByCommandline);
		}

		if (FParse::Param(FCommandLine::Get(), TEXT("AgentEditorNoTrimMemory")))
		{
			Private::CVarAgentEditorTrimMemoryOnTransition->Set(0, ECVF_SetByCommandline);
		}

		ApplyGPUBudgets();
		StartSaveGuard();

		// SLevelEditor normally creates and binds the editor's UTypedElementSelectionSet.
		// Since -AgentEditor bypasses SLevelEditor, bind our own lightweight selection set so
		// UEdMode::Enter(), FEditorModeTools, and EditorActorSubsystem never dereference null.
		if (GUnrealEd && (!GUnrealEd->GetSelectedActors()->GetElementSelectionSet()))
		{
			UTypedElementSelectionSet* NewSelectionSet = NewObject<UTypedElementSelectionSet>(GetTransientPackage(), NAME_None, RF_Transactional);
			SelectionSet.Reset(NewSelectionSet);
			GUnrealEd->GetSelectedActors()->SetElementSelectionSet(NewSelectionSet);
			GUnrealEd->GetSelectedComponents()->SetElementSelectionSet(NewSelectionSet);
		}

		MainFrameProvider = MakeUnique<FAgentEditorMainFrameProvider>(*this);
		IModularFeatures::Get().RegisterModularFeature(
			IEditorMainFrameProvider::GetModularFeatureName(),
			MainFrameProvider.Get());

		TickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateRaw(this, &FAgentEditorHost::TickHost),
			0.0f);

		bInitialized = true;

		UE_LOG(LogAgentEditor, Log, TEXT("Initialized -AgentEditor single-viewport host (%dx%d, RenderOffScreen=%s)."),
			DesiredResolution.X,
			DesiredResolution.Y,
			FParse::Param(FCommandLine::Get(), TEXT("RenderOffScreen")) ? TEXT("true") : TEXT("false"));
	}

	void FAgentEditorHost::OnEditorInitialized()
	{
		if (!bInitialized)
		{
			return;
		}

		ApplyLowMemoryBudgets();

		// Sync CVar realtime state if toggled via CLI/ini.
		if (TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin())
		{
			Viewport->RequestRenderFrames(FMath::Max(2, Private::CVarAgentEditorSettleFrames.GetValueOnGameThread()));
		}

		// Start CLI JSON-RPC bridge if requested (parse both flags independently to avoid short-circuiting ScriptPath).
		FString ScriptPath;
		const bool bHasScript = FParse::Value(FCommandLine::Get(), TEXT("AgentEditorScript="), ScriptPath);
		const bool bHasCli = FParse::Param(FCommandLine::Get(), TEXT("AgentEditorCLI"));

		if (bHasCli || bHasScript)
		{
			CliBridge = MakeUnique<FAgentEditorCli>(*this);
			CliBridge->Start(ScriptPath);
		}
	}

	void FAgentEditorHost::Shutdown()
	{
		if (CliBridge)
		{
			CliBridge->Stop();
			CliBridge.Reset();
		}

		if (TickerHandle.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
			TickerHandle.Reset();
		}

		if (MainFrameProvider)
		{
			IModularFeatures::Get().UnregisterModularFeature(
				IEditorMainFrameProvider::GetModularFeatureName(),
				MainFrameProvider.Get());
			MainFrameProvider.Reset();
		}

		if (SelectionSet.IsValid())
		{
			if (GUnrealEd && UObjectInitialized())
			{
				if (USelection* SelectedActors = GUnrealEd->GetSelectedActors())
				{
					if (SelectedActors->GetElementSelectionSet() == SelectionSet.Get())
					{
						SelectedActors->SetElementSelectionSet(nullptr);
					}
				}
				if (USelection* SelectedComponents = GUnrealEd->GetSelectedComponents())
				{
					if (SelectedComponents->GetElementSelectionSet() == SelectionSet.Get())
					{
						SelectedComponents->SetElementSelectionSet(nullptr);
					}
				}
			}
			SelectionSet.Reset();
		}

		ViewportWidget.Reset();
		bInitialized = false;
	}

	void FAgentEditorHost::SetViewportWidget(const TSharedPtr<SAgentEditorViewport>& InViewport)
	{
		ViewportWidget = InViewport;
	}

	TSharedPtr<IAssetViewport> FAgentEditorHost::GetAssetViewport() const
	{
		return ViewportWidget.Pin();
	}

	TSharedPtr<FAgentEditorViewportClient> FAgentEditorHost::GetViewportClient() const
	{
		if (TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin())
		{
			return Viewport->GetAgentViewportClient();
		}
		return nullptr;
	}

	FViewport* FAgentEditorHost::GetActiveViewport() const
	{
		if (TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin())
		{
			return Viewport->GetActiveViewport();
		}
		return nullptr;
	}

	void FAgentEditorHost::NotifyMapChanged(UWorld* InWorld, EMapChangeType MapChangeType)
	{
		if (TSharedPtr<FAgentEditorViewportClient> Client = GetViewportClient())
		{
			Client->HandleMapChanged(InWorld, MapChangeType);
			if (MapChangeType == EMapChangeType::LoadMap || MapChangeType == EMapChangeType::NewMap)
			{
				Client->RequestSettleFrames(FMath::Max(3, Private::CVarAgentEditorSettleFrames.GetValueOnGameThread()));
			}
		}
	}

	void FAgentEditorHost::RequestRedraw(bool bInvalidateHitProxies, int32 NumSettleFrames)
	{
		if (TSharedPtr<FAgentEditorViewportClient> Client = GetViewportClient())
		{
			if (bInvalidateHitProxies && Client->Viewport)
			{
				Client->Viewport->InvalidateHitProxy();
			}
			Client->RequestSettleFrames(NumSettleFrames);
		}
	}

	void FAgentEditorHost::TakeHighResScreenShot()
	{
		if (FViewport* ActiveVp = GetActiveViewport())
		{
			ActiveVp->TakeHighResScreenShot();
		}
	}

	void FAgentEditorHost::SetRealtime(bool bEnabled)
	{
		bExplicitRealtime = bEnabled;
		if (TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin())
		{
			Viewport->SetRealtimeEnabled(bEnabled);
		}
	}

	bool FAgentEditorHost::IsRealtime() const
	{
		if (TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin())
		{
			return Viewport->IsRealtimeEnabled();
		}
		return false;
	}

	bool FAgentEditorHost::IsInPIE() const
	{
		return GEditor != nullptr && GEditor->PlayWorld != nullptr;
	}

	bool FAgentEditorHost::IsInSIE() const
	{
		return GEditor != nullptr && GEditor->bIsSimulatingInEditor;
	}

	bool FAgentEditorHost::ShouldTrimMemoryOnTransition() const
	{
		return Private::CVarAgentEditorTrimMemoryOnTransition.GetValueOnGameThread() != 0;
	}

	bool FAgentEditorHost::IsCompilingAssetsOrShaders() const
	{
		if (GShaderCompilingManager && GShaderCompilingManager->IsCompiling())
		{
			return true;
		}
		if (IsAsyncLoading() || FAssetCompilingManager::Get().GetNumRemainingAssets() > 0)
		{
			return true;
		}
		if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
		{
			if (AssetRegistry->IsLoadingAssets())
			{
				return true;
			}
		}
		return false;
	}

	void FAgentEditorHost::ApplyLowMemoryBudgets()
	{
		bLowMemMode = (Private::CVarAgentEditorLowMem.GetValueOnGameThread() != 0);
		bLowQualityMode = (Private::CVarAgentEditorLowQuality.GetValueOnGameThread() != 0);
		int32 TargetTexPoolMB = Private::CVarAgentEditorTexturePoolSizeMB.GetValueOnGameThread();
		if (bLowMemMode && TargetTexPoolMB <= 0)
		{
			TargetTexPoolMB = 384;
		}

		auto SetCVarInt = [](const TCHAR* Name, int32 Value)
		{
			if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name))
			{
				Var->Set(Value, ECVF_SetByCode);
			}
		};

		if (TargetTexPoolMB > 0)
		{
			SetCVarInt(TEXT("r.Streaming.PoolSize"), FMath::Clamp(TargetTexPoolMB, 64, 8192));
			SetCVarInt(TEXT("r.Streaming.LimitPoolSizeToVRAM"), 1);
		}

		if (bLowMemMode)
		{
			// Memory-only budgets preserving full visual parity: shrink scene RTs to exact requested size
			// (resize method 0 = Exact + ForceOverride = 1; method 2 is Grow/peak memory).
			SetCVarInt(TEXT("r.RenderTargetPoolMin"), 128);
			SetCVarInt(TEXT("r.SceneRenderTargetResizeMethodForceOverride"), 1);
			SetCVarInt(TEXT("r.SceneRenderTargetResizeMethod"), 0);
		}

		if (bLowQualityMode)
		{
			// Separate explicit quality trade-off opt-in (-AgentEditorLowQuality / AgentEditor.LowQuality=1).
			SetCVarInt(TEXT("r.Shadow.MaxCSMResolution"), 1024);
			SetCVarInt(TEXT("r.Lumen.Reflections.Allow"), 0);
		}

		if (bLowMemMode || bLowQualityMode || TargetTexPoolMB > 0)
		{
			UE_LOG(LogAgentEditor, Display, TEXT("Applied AgentEditor budgets (LowMem=%s, LowQuality=%s, TexturePoolSizeMB=%d)."),
				bLowMemMode ? TEXT("true") : TEXT("false"),
				bLowQualityMode ? TEXT("true") : TEXT("false"),
				TargetTexPoolMB);
		}
	}

	void FAgentEditorHost::TrimMemory(bool bFlushRendering, double& OutBeforeMB, double& OutAfterMB, bool bCollectGarbage)
	{
		const FPlatformMemoryStats BeforeStats = FPlatformMemory::GetStats();
		OutBeforeMB = static_cast<double>(BeforeStats.UsedPhysical) / (1024.0 * 1024.0);

		if (bCollectGarbage)
		{
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		}

		if (bFlushRendering)
		{
			FlushRenderingCommands();
		}

		FMemory::Trim(/*bTrimThreadCaches=*/true);

		const FPlatformMemoryStats AfterStats = FPlatformMemory::GetStats();
		OutAfterMB = static_cast<double>(AfterStats.UsedPhysical) / (1024.0 * 1024.0);

		UE_LOG(LogAgentEditor, Log, TEXT("AgentEditor TrimMemory (gc=%s, flush=%s): %.1f MB -> %.1f MB."),
			bCollectGarbage ? TEXT("true") : TEXT("false"),
			bFlushRendering ? TEXT("true") : TEXT("false"),
			OutBeforeMB, OutAfterMB);
	}

	void FAgentEditorHost::SchedulePostTransitionMemoryTrim()
	{
		bPendingPostPIEMemoryTrim = true;
	}

	bool FAgentEditorHost::InjectKeyEvent(const FKey& Key, EInputEvent EventType, bool* OutHandled)
	{
		if (OutHandled)
		{
			*OutHandled = false;
		}
		if (!Key.IsValid())
		{
			return false;
		}
		TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin();
		TSharedPtr<FSceneViewport> ActiveSceneVp = Viewport.IsValid() ? Viewport->GetSharedActiveViewport() : nullptr;
		if (!ActiveSceneVp.IsValid() || ActiveSceneVp->GetSizeXY() == FIntPoint::ZeroValue)
		{
			return false;
		}

		// Route through FSceneViewport::OnKeyDown / OnKeyUp so KeyStateMap, FScopedConditionalWorldSwitcher,
		// and the active viewport client (PIE UGameViewportClient vs SIE/Edit FAgentEditorViewportClient)
		// all receive consistent state (fixing Edit Mode drag & SIE routing).
		const FKeyEvent KeyEvent(
			Key,
			FModifierKeysState(),
			/*InUserIndex=*/0,
			/*bInIsRepeat=*/EventType == IE_Repeat,
			/*InCharacterCode=*/0,
			/*InKeyCode=*/0);

		const FReply Reply = (EventType == IE_Released)
			? ActiveSceneVp->OnKeyUp(FGeometry(), KeyEvent)
			: ActiveSceneVp->OnKeyDown(FGeometry(), KeyEvent);

		if (OutHandled)
		{
			*OutHandled = Reply.IsEventHandled();
		}
		if (!Viewport->IsPlayInEditorViewportActive())
		{
			if (TSharedPtr<FAgentEditorViewportClient> Client = Viewport->GetAgentViewportClient())
			{
				Client->RequestSettleFrames(2);
			}
		}
		return true;
	}

	bool FAgentEditorHost::InjectAxisEvent(const FKey& Key, float Delta, float DeltaTime, int32 NumSamples, bool* OutHandled)
	{
		if (OutHandled)
		{
			*OutHandled = false;
		}
		if (!Key.IsValid())
		{
			return false;
		}
		TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin();
		TSharedPtr<FSceneViewport> ActiveSceneVp = Viewport.IsValid() ? Viewport->GetSharedActiveViewport() : nullptr;
		if (!ActiveSceneVp.IsValid() || ActiveSceneVp->GetSizeXY() == FIntPoint::ZeroValue)
		{
			return false;
		}

		const FInputKeyEventArgs Args(
			ActiveSceneVp.Get(),
			FInputDeviceId::CreateFromInternalId(0),
			Key,
			Delta,
			DeltaTime > 0.0f ? DeltaTime : (1.0f / 60.0f),
			FMath::Max(1, NumSamples),
			FPlatformTime::Cycles64());

		// Only route to UGameViewportClient when the PIE game viewport is actively displayed (never during SIE).
		if (Viewport->IsPlayInEditorViewportActive() && GEditor && GEditor->PlayWorld)
		{
			if (UGameViewportClient* GameViewport = GEditor->PlayWorld->GetGameViewport())
			{
				FScopedConditionalWorldSwitcher WorldSwitcher(GameViewport);
				const bool bHandled = GameViewport->InputAxis(Args);
				if (OutHandled)
				{
					*OutHandled = bHandled;
				}
				return true;
			}
		}

		if (TSharedPtr<FAgentEditorViewportClient> Client = Viewport->GetAgentViewportClient())
		{
			FScopedConditionalWorldSwitcher WorldSwitcher(Client.Get());
			const bool bHandled = Client->InputAxis(Args);
			if (OutHandled)
			{
				*OutHandled = bHandled;
			}
			Client->RequestSettleFrames(2);
			return true;
		}
		return false;
	}

	bool FAgentEditorHost::IsIdle() const
	{
		if (!bInitialized || IsInPIE() || IsInSIE() || IsRealtime())
		{
			return false;
		}
		if (UE::AgentMode::IsStreamingActive() && UE::AgentMode::GetStreamingPeerCount() > 0)
		{
			return false;
		}
		if (IsCompilingAssetsOrShaders())
		{
			return false;
		}
		if (CliBridge && CliBridge->HasPendingWork())
		{
			return false;
		}
		if (TSharedPtr<FAgentEditorViewportClient> Client = GetViewportClient())
		{
			if (Client->GetPendingSettleFrames() > 0)
			{
				return false;
			}
			const double LastInput = Client->GetLastInputTimeSeconds();
			if (LastInput > 0.0 && (FPlatformTime::Seconds() - LastInput) < 1.0)
			{
				return false;
			}
		}
		return true;
	}

	void FAgentEditorHost::ApplyGPUBudgets()
	{
		if (Private::CVarAgentEditorGPUBudgets.GetValueOnGameThread() == 0)
		{
			return;
		}

		auto SetCVarInt = [](const TCHAR* Name, int32 Value)
		{
			if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name))
			{
				Var->Set(Value, ECVF_SetByConsoleVariablesIni);
			}
		};

		AcquireGPUSlot();
		SetCVarInt(TEXT("r.PurgeEditorSceneDuringPIE"), 1);
		SetCVarInt(TEXT("r.Nanite.Streaming.InitialStreamingPoolSize"), 64);
		if (DesiredResolution.X * DesiredResolution.Y <= 1920 * 1080)
		{
			SetCVarInt(TEXT("r.Shadow.Virtual.MaxPhysicalPages"), 2048);
		}
	}

	bool FAgentEditorHost::AcquireGPUSlot(double SecondsLeft)
	{
		if (GUsingNullRHI)
		{
			return true;
		}

		int32 EditorMB = 2300;
		int32 NumSlots = Private::CVarAgentEditorGPUSlots.GetValueOnGameThread();
		if (NumSlots < 0)
		{
			FTextureMemoryStats Stats;
			RHIGetTextureMemoryStats(Stats);
			const int32 TotalMB = static_cast<int32>(Stats.DedicatedVideoMemory / (1024 * 1024));
			NumSlots = TotalMB > 0 ? FMath::Clamp((TotalMB - 1024) / 2048, 1, 32) : 0;
			EditorMB = FMath::Min(EditorMB, TotalMB / 2);
		}
		const double Timeout = Private::CVarAgentEditorGPUSlotTimeout.GetValueOnGameThread();
		return GPUSlot.Acquire(NumSlots, EditorMB, static_cast<float>(FMath::Min(Timeout, SecondsLeft))) || SecondsLeft > Timeout;
	}

	bool FAgentEditorHost::NotifyActivity(double SecondsLeft)
	{
		LastActivitySeconds = FPlatformTime::Seconds();
		if (!bGPUMemoryReleased)
		{
			return true;
		}

		if (!AcquireGPUSlot(SecondsLeft))
		{
			return false;
		}
		bGPUMemoryReleased = false;
		bNeedsConvergence = true;
		if (UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr)
		{
			World->RestoreScene();
		}
		UE_LOG(LogAgentEditor, Log, TEXT("Restored scene GPU memory in %.2f s."), FPlatformTime::Seconds() - LastActivitySeconds);
		return true;
	}

	int32 FAgentEditorHost::ConsumeConvergenceFrames()
	{
		if (!bNeedsConvergence || IsInPIE())
		{
			return 0;
		}
		bNeedsConvergence = false;
		return FMath::Clamp(Private::CVarAgentEditorConvergenceFrames.GetValueOnGameThread(), 0, 120);
	}

	void FAgentEditorHost::ReleaseGPUMemory()
	{
		UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
		if (!World)
		{
			return;
		}

		World->PurgeScene();
		if (TSharedPtr<FAgentEditorViewportClient> Client = GetViewportClient())
		{
			Client->ResetViewHistory();
		}
		ENQUEUE_RENDER_COMMAND(ReleaseAgentEditorTargets)(
			[](FRHICommandListImmediate&)
			{
				GRenderTargetPool.FreeUnusedResources();
			});
		GPUSlot.Release();
		bGPUMemoryReleased = true;
		UE_LOG(LogAgentEditor, Log, TEXT("Released scene GPU memory while idle."));
	}

	void FAgentEditorHost::TickIdleRelease()
	{
		const bool bInPIE = IsInPIE();
		const bool bBudgets = Private::CVarAgentEditorGPUBudgets.GetValueOnGameThread() != 0;
		if (bWasInPIE && !bInPIE && bBudgets)
		{
			bNeedsConvergence = true;
		}
		bWasInPIE = bInPIE;

		if (bGPUMemoryReleased && (IsRealtime() || (UE::AgentMode::IsStreamingActive() && UE::AgentMode::GetStreamingPeerCount() > 0)))
		{
			NotifyActivity();
			return;
		}

		const float ReleaseSeconds = Private::CVarAgentEditorIdleReleaseSeconds.GetValueOnGameThread();
		if (bGPUMemoryReleased || !bBudgets || ReleaseSeconds <= 0.0f || !CliBridge)
		{
			return;
		}
		if (!IsIdle() || FModuleManager::Get().IsModuleLoaded(TEXT("ModelContextProtocol")))
		{
			LastActivitySeconds = FPlatformTime::Seconds();
			return;
		}
		if (FPlatformTime::Seconds() - LastActivitySeconds > ReleaseSeconds)
		{
			ReleaseGPUMemory();
		}
	}

	float FAgentEditorHost::GetDesiredMaxTickRate() const
	{
		if (!IsIdle())
		{
			return 0.0f;
		}
		const float IdleHz = Private::CVarAgentEditorIdleTickRate.GetValueOnGameThread();
		return IdleHz > 0.0f ? FMath::Clamp(IdleHz, 1.0f, 120.0f) : 0.0f;
	}

	bool FAgentEditorHost::TickHost(float DeltaTime)
	{
		// Execute deferred post-PIE/SIE allocator trim safely outside EndPlayMap() teardown.
		if (bPendingPostPIEMemoryTrim && !IsInPIE())
		{
			bPendingPostPIEMemoryTrim = false;
			double BeforeMB = 0.0;
			double AfterMB = 0.0;
			TrimMemory(/*bFlushRendering=*/false, BeforeMB, AfterMB, /*bCollectGarbage=*/false);
		}

		if (TSharedPtr<SAgentEditorViewport> Viewport = ViewportWidget.Pin())
		{
			// Peer-aware streaming wake/sleep via temporary realtime override (never mutates user CVar or bExplicitRealtime).
			const bool bHasStreamingPeers = UE::AgentMode::IsStreamingActive() && UE::AgentMode::GetStreamingPeerCount() > 0;
			const bool bWantStreamingForce = bHasStreamingPeers && !Viewport->IsPlayInEditorViewportActive();
			if (bWantStreamingForce != bStreamingForcedRealtime)
			{
				bStreamingForcedRealtime = bWantStreamingForce;
				Viewport->SetStreamingRealtimeForced(bStreamingForcedRealtime);
			}

			// React only when CVars actually change (prevents overwriting CLI set_view_mode/set_realtime on next tick
			// and avoids fighting ECVF_SetByConsole priority).
			const int32 CurrentGridCVar = Private::CVarAgentEditorGrid.GetValueOnGameThread();
			if (CurrentGridCVar != LastSeenGridCVar)
			{
				LastSeenGridCVar = CurrentGridCVar;
				if (TSharedPtr<FAgentEditorViewportClient> Client = Viewport->GetAgentViewportClient())
				{
					Client->SetGridEnabled(CurrentGridCVar != 0);
				}
			}

			const int32 CurrentRealtimeCVar = Private::CVarAgentEditorRealtime.GetValueOnGameThread();
			if (CurrentRealtimeCVar != LastSeenRealtimeCVar)
			{
				LastSeenRealtimeCVar = CurrentRealtimeCVar;
				bExplicitRealtime = (CurrentRealtimeCVar != 0);
				Viewport->SetRealtimeEnabled(bExplicitRealtime);
			}

			if (!Viewport->IsPlayInEditorViewportActive() && Viewport->IsRealtimeEnabled())
			{
				Viewport->Invalidate();
			}
		}

		if (CliBridge)
		{
			CliBridge->Tick(DeltaTime);
		}

		TickIdleRelease();

		return true;
	}
}
