// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Performance/AdaptiveThermalGovernor.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Engine.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "IXRTrackingSystem.h"
#include "Logging/LogMacros.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/AgentMode.h"
#include "Misc/App.h"
#include "Misc/CoreDelegates.h"
#include "RHI.h"
#include "RenderTimer.h"
#include "RenderingThread.h"
#include "UObject/UObjectGlobals.h"

#if WITH_APPLICATION_CORE
#include "HAL/PlatformFramePacer.h"
#endif

#if PLATFORM_ANDROID
#include "Android/AndroidPlatformPerformanceHint.h"
#include "Android/AndroidPlatformThermal.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogThermalGovernor, Log, All);

namespace
{
	// Enabled by default on mobile (phones/tablets); opt-in on desktop workstations unless configured.
	static TAutoConsoleVariable<int32> CVarThermalGovernorEnable(
		TEXT("r.ThermalGovernor.Enable"),
#if PLATFORM_ANDROID || PLATFORM_IOS
		1,
#else
		0,
#endif
		TEXT("Enable the cross-platform proactive thermal & power governor (default 1 on mobile, 0 on desktop). At Nominal thermal state zero CVars are touched."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorPollIntervalSeconds(
		TEXT("r.ThermalGovernor.PollIntervalSeconds"),
		1.0f,
		TEXT("Minimum seconds between thermal governor sensor polls (default 1.0)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorAttackSeconds(
		TEXT("r.ThermalGovernor.AttackSeconds"),
		3.0f,
		TEXT("Seconds thermal stress must persist before escalating to EarlyHeadroom or PreCliff (default 3.0)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorEmergencyAttackSeconds(
		TEXT("r.ThermalGovernor.EmergencyAttackSeconds"),
		1.0f,
		TEXT("Seconds severe/critical thermal stress must persist before escalating to Emergency (default 1.0)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorCooldownSeconds(
		TEXT("r.ThermalGovernor.CooldownSeconds"),
		15.0f,
		TEXT("Seconds conditions must remain below threshold - deadband before stepping down one thermal level (default 15.0)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorDeadband(
		TEXT("r.ThermalGovernor.HysteresisDeadband"),
		0.06f,
		TEXT("Headroom hysteresis margin required before stepping down on Android (default 0.06)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorEarlyMaxSP(
		TEXT("r.ThermalGovernor.EarlyMaxScreenPercentage"),
		85.0f,
		TEXT("Dynamic resolution throttling max screen percentage applied at Level 1 EarlyHeadroom (0 = don't modify, default 85)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorPreCliffMaxSP(
		TEXT("r.ThermalGovernor.PreCliffMaxScreenPercentage"),
		72.0f,
		TEXT("Dynamic resolution throttling max screen percentage applied at Level 2 PreCliff (0 = don't modify, default 72)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarThermalGovernorEmergencyMaxSP(
		TEXT("r.ThermalGovernor.EmergencyMaxScreenPercentage"),
		60.0f,
		TEXT("Dynamic resolution throttling max screen percentage applied at Level 3 Emergency (0 = don't modify, default 60)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorEarlyLumenInterval(
		TEXT("r.ThermalGovernor.EarlyLumenUpdateInterval"),
		2,
		TEXT("Minimum r.LumenScene.Lighting.UpdateInterval at Level 1 EarlyHeadroom (0 = don't modify, default 2)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorPreCliffLumenInterval(
		TEXT("r.ThermalGovernor.PreCliffLumenUpdateInterval"),
		3,
		TEXT("Minimum r.LumenScene.Lighting.UpdateInterval at Level 2 PreCliff (0 = don't modify, default 3)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorEmergencyLumenInterval(
		TEXT("r.ThermalGovernor.EmergencyLumenUpdateInterval"),
		4,
		TEXT("Minimum r.LumenScene.Lighting.UpdateInterval at Level 3 Emergency (0 = don't modify, default 4)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorAllowPowerEfficientThreads(
		TEXT("r.ThermalGovernor.AllowPowerEfficientThreads"),
		1,
		TEXT("Allow Level 2+ to hint ADPF PreferPowerEfficiency (Android 15+) and Level 3 to hint Apple PowerEfficientQoS (default 1)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorEnableVRSOnThermal(
		TEXT("r.ThermalGovernor.EnableVRSOnThermal"),
		1,
		TEXT("Allow Level 1+ to activate hardware Contrast-Adaptive VRS (r.VRS.Enable + r.VRS.ContrastAdaptiveShading) when the GPU supports 8x8/16x16 palette attachment VRS (default 1)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorAllowFramePaceStepDown(
		TEXT("r.ThermalGovernor.AllowFramePaceStepDown"),
		1,
		TEXT("Allow Level 3 Emergency to smoothly step down display frame pace rather than stuttering under OS thermal throttling (default 1)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorEmergencyFramePace(
		TEXT("r.ThermalGovernor.EmergencyFramePace"),
		30,
		TEXT("Target frame pace (FPS) stepped down to during Level 3 Emergency when baseline pace is higher (default 30)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarThermalGovernorEnableDriftFallback(
		TEXT("r.ThermalGovernor.EnableDriftFallback"),
		0,
		TEXT("Enable sustained GPU-over-budget drift detection on platforms lacking OS thermal APIs (default 0)."),
		ECVF_Default);

	static FAutoConsoleCommand CmdDumpThermalGovernorStatus(
		TEXT("r.ThermalGovernor.DumpStatus"),
		TEXT("Logs current FAdaptiveThermalGovernor state, sensor readings, and active mitigation level."),
		FConsoleCommandDelegate::CreateLambda([]()
		{
			const FAdaptiveThermalGovernor& Gov = FAdaptiveThermalGovernor::Get();
			const FThermalGovernorSample& S = Gov.GetLastSample();
			UE_LOG(LogThermalGovernor, Display,
				TEXT("ThermalGovernor: Active=%d Level=%s DeviceState=%d Headroom=%.3f (Thresholds L=%.2f M=%.2f S=%.2f) BatteryMode=%d GpuMs=%.2f/%.2f"),
				Gov.IsActive() ? 1 : 0,
				FAdaptiveThermalGovernor::LexToString(Gov.GetCurrentLevel()),
				static_cast<int32>(S.DeviceThermalState),
				S.HeadroomForecast,
				S.ThresholdLight,
				S.ThresholdModerate,
				S.ThresholdSevere,
				S.bBatteryMode ? 1 : 0,
				S.GpuFrameTimeMs,
				S.TargetFrameBudgetMs);
		}));

	static EThermalGovernorLevel LevelFromDeviceState(EDeviceThermalState State)
	{
		switch (State)
		{
		case EDeviceThermalState::Light:
			return EThermalGovernorLevel::EarlyHeadroom;
		case EDeviceThermalState::Moderate:
			return EThermalGovernorLevel::PreCliff;
		case EDeviceThermalState::Severe:
		case EDeviceThermalState::Critical:
		case EDeviceThermalState::Emergency:
			return EThermalGovernorLevel::Emergency;
		case EDeviceThermalState::None:
		case EDeviceThermalState::Unsupported:
		default:
			return EThermalGovernorLevel::Nominal;
		}
	}

	static void ComputeEffectiveThresholds(
		const FThermalGovernorSample& Sample,
		const FThermalGovernorConfig& Config,
		float& OutLight,
		float& OutModerate,
		float& OutSevere)
	{
		const float Bias = Sample.bBatteryMode ? FMath::Max(0.0f, Config.BatteryModeHeadroomBias) : 0.0f;
		OutSevere = FMath::Clamp(Sample.ThresholdSevere - Bias, 0.50f, 1.0f);
		OutModerate = FMath::Clamp(Sample.ThresholdModerate - Bias, 0.40f, OutSevere);
		OutLight = FMath::Clamp(Sample.ThresholdLight - Bias, 0.30f, OutModerate);
	}
} // namespace

// ============================================================================
// FAdaptiveThermalGovernorStateMachine
// ============================================================================

void FAdaptiveThermalGovernorStateMachine::Reset()
{
	CurrentLevel = EThermalGovernorLevel::Nominal;
	LastRawLevel = EThermalGovernorLevel::Nominal;
	PendingEscalationLevel = EThermalGovernorLevel::Nominal;
	EscalationStartTime = -1.0;
	CooldownStartTime = -1.0;
	GpuDriftStartTime = -1.0;
}

EThermalGovernorLevel FAdaptiveThermalGovernorStateMachine::EvaluateRawLevel(
	const FThermalGovernorSample& Sample,
	const FThermalGovernorConfig& Config)
{
	EThermalGovernorLevel Result = LevelFromDeviceState(Sample.DeviceThermalState);

	if (Sample.HeadroomForecast >= 0.0f)
	{
		float LightT = 0.75f;
		float ModT = 0.85f;
		float SevT = 0.95f;
		ComputeEffectiveThresholds(Sample, Config, LightT, ModT, SevT);

		EThermalGovernorLevel HeadroomLevel = EThermalGovernorLevel::Nominal;
		if (Sample.HeadroomForecast >= SevT)
		{
			HeadroomLevel = EThermalGovernorLevel::Emergency;
		}
		else if (Sample.HeadroomForecast >= ModT)
		{
			HeadroomLevel = EThermalGovernorLevel::PreCliff;
		}
		else if (Sample.HeadroomForecast >= LightT)
		{
			HeadroomLevel = EThermalGovernorLevel::EarlyHeadroom;
		}

		if (static_cast<uint8>(HeadroomLevel) > static_cast<uint8>(Result))
		{
			Result = HeadroomLevel;
		}
	}

	return Result;
}

bool FAdaptiveThermalGovernorStateMachine::IsBelowCooldownBoundary(
	EThermalGovernorLevel Level,
	EThermalGovernorLevel EffectiveRawLevel,
	const FThermalGovernorSample& Sample,
	const FThermalGovernorConfig& Config)
{
	if (Level == EThermalGovernorLevel::Nominal)
	{
		return false;
	}

	// Effective raw level (including GPU drift fallback) must be strictly lower than current Level
	if (static_cast<uint8>(EffectiveRawLevel) >= static_cast<uint8>(Level))
	{
		return false;
	}

	// Discrete OS thermal state must already be strictly lower than Level
	const EThermalGovernorLevel StateLevel = LevelFromDeviceState(Sample.DeviceThermalState);
	if (static_cast<uint8>(StateLevel) >= static_cast<uint8>(Level))
	{
		return false;
	}

	// If continuous headroom is available, require headroom below (LevelThreshold - HysteresisDeadband)
	if (Sample.HeadroomForecast >= 0.0f)
	{
		float LightT = 0.75f;
		float ModT = 0.85f;
		float SevT = 0.95f;
		ComputeEffectiveThresholds(Sample, Config, LightT, ModT, SevT);

		const float Deadband = FMath::Max(0.0f, Config.HysteresisDeadband);
		float Threshold = LightT;
		if (Level == EThermalGovernorLevel::Emergency)
		{
			Threshold = SevT;
		}
		else if (Level == EThermalGovernorLevel::PreCliff)
		{
			Threshold = ModT;
		}

		if (Sample.HeadroomForecast > (Threshold - Deadband))
		{
			return false;
		}
	}

	return true;
}

EThermalGovernorLevel FAdaptiveThermalGovernorStateMachine::Update(
	const FThermalGovernorSample& Sample,
	double NowSeconds,
	const FThermalGovernorConfig& Config)
{
	EThermalGovernorLevel RawLevel = EvaluateRawLevel(Sample, Config);

	// Optional sustained GPU-over-budget fallback for platforms without OS thermal telemetry
	if (Config.bEnableGpuDriftFallback
		&& Sample.HeadroomForecast < 0.0f
		&& Sample.DeviceThermalState == EDeviceThermalState::Unsupported
		&& Sample.TargetFrameBudgetMs > 0.0f
		&& Sample.GpuFrameTimeMs > 0.0f)
	{
		const float Ratio = Sample.GpuFrameTimeMs / Sample.TargetFrameBudgetMs;
		if (Ratio >= Config.GpuDriftRatioThreshold)
		{
			if (GpuDriftStartTime < 0.0)
			{
				GpuDriftStartTime = NowSeconds;
			}
			else if ((NowSeconds - GpuDriftStartTime) >= Config.GpuDriftHoldSeconds)
			{
				RawLevel = EThermalGovernorLevel::EarlyHeadroom;
			}
		}
		else
		{
			GpuDriftStartTime = -1.0;
		}
	}
	else
	{
		GpuDriftStartTime = -1.0;
	}

	LastRawLevel = RawLevel;

	// 1. Escalation path (with attack timer; Emergency uses faster attack timer)
	if (static_cast<uint8>(RawLevel) > static_cast<uint8>(CurrentLevel))
	{
		CooldownStartTime = -1.0;

		if (EscalationStartTime < 0.0 || RawLevel != PendingEscalationLevel)
		{
			// Preserve earlier timer if escalating even further (e.g. PreCliff -> Emergency)
			if (EscalationStartTime < 0.0 || static_cast<uint8>(RawLevel) < static_cast<uint8>(PendingEscalationLevel))
			{
				EscalationStartTime = NowSeconds;
			}
			PendingEscalationLevel = RawLevel;
		}

		const double RequiredAttack = (RawLevel == EThermalGovernorLevel::Emergency)
			? FMath::Max(0.0, Config.EmergencyAttackSeconds)
			: FMath::Max(0.0, Config.AttackSeconds);

		if ((NowSeconds - EscalationStartTime) >= RequiredAttack)
		{
			CurrentLevel = RawLevel;
			EscalationStartTime = -1.0;
			PendingEscalationLevel = CurrentLevel;
		}
		return CurrentLevel;
	}

	// Not escalating
	EscalationStartTime = -1.0;
	PendingEscalationLevel = CurrentLevel;

	// 2. De-escalation path (one rung at a time, guarded by deadband + CooldownSeconds)
	if (CurrentLevel != EThermalGovernorLevel::Nominal && IsBelowCooldownBoundary(CurrentLevel, RawLevel, Sample, Config))
	{
		if (CooldownStartTime < 0.0)
		{
			CooldownStartTime = NowSeconds;
		}
		else if ((NowSeconds - CooldownStartTime) >= FMath::Max(0.0, Config.CooldownSeconds))
		{
			CurrentLevel = static_cast<EThermalGovernorLevel>(static_cast<uint8>(CurrentLevel) - 1u);
			CooldownStartTime = -1.0;
		}
	}
	else
	{
		CooldownStartTime = -1.0;
	}

	return CurrentLevel;
}

// ============================================================================
// FAdaptiveThermalGovernor
// ============================================================================

FAdaptiveThermalGovernor& FAdaptiveThermalGovernor::Get()
{
	static FAdaptiveThermalGovernor Instance;
	return Instance;
}

const TCHAR* FAdaptiveThermalGovernor::LexToString(EThermalGovernorLevel Level)
{
	switch (Level)
	{
	case EThermalGovernorLevel::Nominal:       return TEXT("Nominal");
	case EThermalGovernorLevel::EarlyHeadroom: return TEXT("EarlyHeadroom");
	case EThermalGovernorLevel::PreCliff:      return TEXT("PreCliff");
	case EThermalGovernorLevel::Emergency:     return TEXT("Emergency");
	default:                                   return TEXT("Unknown");
	}
}

void FAdaptiveThermalGovernor::Init()
{
	if (bInitialized)
	{
		return;
	}
	bInitialized = true;
	bFirstGameplayFrameSignaled = false;
	LastPollTimeSeconds = -1.0;
	StateMachine.Reset();

#if PLATFORM_ANDROID
	// Signal loading state to Android 13+ GameManager so cold boot / map loads / PSO warmup get full CPU boost
	if (ShouldGovernCurrentSession())
	{
		FAndroidPlatformPerformanceHint::SetGameState(true, FAndroidPlatformPerformanceHint::EGameStateMode::GameplayInterruptible);
	}

	PreLoadMapHandle = FCoreUObjectDelegates::PreLoadMap.AddLambda([this](const FString&)
	{
		if (ShouldGovernCurrentSession())
		{
			FAndroidPlatformPerformanceHint::SetGameState(true, FAndroidPlatformPerformanceHint::EGameStateMode::GameplayInterruptible);
		}
	});
	PostLoadMapHandle = FCoreUObjectDelegates::PostLoadMapWithWorld.AddLambda([this](UWorld*)
	{
		if (ShouldGovernCurrentSession())
		{
			FAndroidPlatformPerformanceHint::SetGameState(false, FAndroidPlatformPerformanceHint::EGameStateMode::GameplayInterruptible);
		}
	});
#endif
}

void FAdaptiveThermalGovernor::Shutdown()
{
	if (!bInitialized)
	{
		return;
	}

	if (PreLoadMapHandle.IsValid())
	{
		FCoreUObjectDelegates::PreLoadMap.Remove(PreLoadMapHandle);
		PreLoadMapHandle.Reset();
	}
	if (PostLoadMapHandle.IsValid())
	{
		FCoreUObjectDelegates::PostLoadMapWithWorld.Remove(PostLoadMapHandle);
		PostLoadMapHandle.Reset();
	}

	ResetToNominal();
	bInitialized = false;
}

bool FAdaptiveThermalGovernor::ShouldGovernCurrentSession() const
{
	if (CVarThermalGovernorEnable.GetValueOnGameThread() == 0)
	{
		return false;
	}

	if (GIsEditor || IsRunningDedicatedServer() || IsRunningCommandlet())
	{
		return false;
	}

	if (UE::AgentMode::IsAgentEditorEnabled())
	{
		return false;
	}

	// Defer cleanly to XR runtimes (e.g. OpenXRMetaQuest AdaptiveScaler) whenever an XR system is present
	if (GEngine && GEngine->XRSystem.IsValid())
	{
		return false;
	}

	return true;
}

FThermalGovernorSample FAdaptiveThermalGovernor::CollectSample() const
{
	FThermalGovernorSample Sample;
	Sample.DeviceThermalState = FPlatformMisc::GetDeviceThermalState();

#if PLATFORM_ANDROID
	// Prefer 10-second forecast so we trim GPU load proactively before the OS hard-throttles
	float Headroom = FAndroidPlatformThermal::GetThermalStress(FAndroidPlatformThermal::EForecastPeriod::TEN_SEC);
	if (Headroom < 0.0f)
	{
		Headroom = FAndroidPlatformThermal::GetThermalStress(FAndroidPlatformThermal::EForecastPeriod::FIVE_SEC);
	}
	Sample.HeadroomForecast = Headroom;

	const FAndroidPlatformThermal::FThermalHeadroomThresholds Thresholds = FAndroidPlatformThermal::GetThermalHeadroomThresholds();
	Sample.ThresholdLight = Thresholds.Light;
	Sample.ThresholdModerate = Thresholds.Moderate;
	// Trigger Emergency slightly ahead of hard Severe=1.0 (0.95) unless OEM severe threshold is already lower
	Sample.ThresholdSevere = FMath::Min(Thresholds.Severe, 0.95f);

	Sample.bBatteryMode = (FAndroidPlatformPerformanceHint::GetGameMode() == FAndroidPlatformPerformanceHint::EGameMode::Battery);
#endif

	const uint32 GpuCycles = RHIGetGPUFrameCycles();
	if (GpuCycles > 0)
	{
		Sample.GpuFrameTimeMs = static_cast<float>(FPlatformTime::ToMilliseconds(GpuCycles));
	}

	if (IConsoleVariable* BudgetCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DynamicRes.FrameTimeBudget")))
	{
		Sample.TargetFrameBudgetMs = BudgetCVar->GetFloat();
	}

	return Sample;
}

FThermalGovernorConfig FAdaptiveThermalGovernor::ReadConfig() const
{
	FThermalGovernorConfig Config;
	Config.AttackSeconds = FMath::Max(0.0f, CVarThermalGovernorAttackSeconds.GetValueOnGameThread());
	Config.EmergencyAttackSeconds = FMath::Max(0.0f, CVarThermalGovernorEmergencyAttackSeconds.GetValueOnGameThread());
	Config.CooldownSeconds = FMath::Max(0.0f, CVarThermalGovernorCooldownSeconds.GetValueOnGameThread());
	Config.HysteresisDeadband = FMath::Clamp(CVarThermalGovernorDeadband.GetValueOnGameThread(), 0.0f, 0.25f);
	Config.bEnableGpuDriftFallback = (CVarThermalGovernorEnableDriftFallback.GetValueOnGameThread() != 0);
	return Config;
}

void FAdaptiveThermalGovernor::Tick(float DeltaSeconds)
{
	(void)DeltaSeconds;
	if (!bInitialized)
	{
		return;
	}

	if (!ShouldGovernCurrentSession())
	{
		if (bIsActive || StateMachine.GetCurrentLevel() != EThermalGovernorLevel::Nominal)
		{
			ResetToNominal();
		}
		bIsActive = false;
		return;
	}

#if PLATFORM_ANDROID
	if (!bFirstGameplayFrameSignaled)
	{
		bFirstGameplayFrameSignaled = true;
		FAndroidPlatformPerformanceHint::SetGameState(false, FAndroidPlatformPerformanceHint::EGameStateMode::GameplayInterruptible);
	}
#endif

	bIsActive = true;

	const double NowSeconds = FPlatformTime::Seconds();
	const double PollInterval = FMath::Max<double>(0.25, static_cast<double>(CVarThermalGovernorPollIntervalSeconds.GetValueOnGameThread()));
	if (LastPollTimeSeconds >= 0.0 && (NowSeconds - LastPollTimeSeconds) < PollInterval)
	{
		return;
	}
	LastPollTimeSeconds = NowSeconds;

	LastSample = CollectSample();
	const FThermalGovernorConfig Config = ReadConfig();
	const EThermalGovernorLevel OldLevel = StateMachine.GetCurrentLevel();
	const EThermalGovernorLevel NewLevel = StateMachine.Update(LastSample, NowSeconds, Config);

	if (NewLevel != OldLevel)
	{
		ApplyLevel(NewLevel);
		UE_LOG(LogThermalGovernor, Log,
			TEXT("ThermalGovernor transition: %s -> %s (DeviceState=%d, Headroom=%.3f, GpuMs=%.2f)"),
			LexToString(OldLevel),
			LexToString(NewLevel),
			static_cast<int32>(LastSample.DeviceThermalState),
			LastSample.HeadroomForecast,
			LastSample.GpuFrameTimeMs);
		OnLevelChanged.Broadcast(OldLevel, NewLevel);
	}
	else if (NewLevel != EThermalGovernorLevel::Nominal)
	{
		// Reconcile live actuator toggle changes (e.g. r.ThermalGovernor.EnableVRSOnThermal=0) without waiting for another transition
		ApplyLevel(NewLevel);
	}
}

void FAdaptiveThermalGovernor::ResetToNominal()
{
	const EThermalGovernorLevel OldLevel = StateMachine.GetCurrentLevel();
	StateMachine.Reset();
	RestoreAllActuators();
	bIsActive = false;
	if (OldLevel != EThermalGovernorLevel::Nominal)
	{
		OnLevelChanged.Broadcast(OldLevel, EThermalGovernorLevel::Nominal);
	}
}

void FAdaptiveThermalGovernor::ApplyLevelForTesting(EThermalGovernorLevel TargetLevel)
{
	const EThermalGovernorLevel OldLevel = StateMachine.GetCurrentLevel();
	StateMachine.SetLevelForTesting(TargetLevel);
	ApplyLevel(TargetLevel);
	if (TargetLevel != OldLevel)
	{
		OnLevelChanged.Broadcast(OldLevel, TargetLevel);
	}
}

namespace
{
	static const FName GThermalGovernorCVarTag(TEXT("AdaptiveThermalGovernor"));
}

void FAdaptiveThermalGovernor::SnapshotAndSetFloat(FSavedCVar& Slot, const TCHAR* Name, float NewValue)
{
	if (!Slot.CVar)
	{
		Slot.CVar = IConsoleManager::Get().FindConsoleVariable(Name);
	}
	if (!Slot.CVar)
	{
		return;
	}

	// Never override explicit command-line, code, or console overrides set by users/developers
	const uint32 CurrentSetBy = Slot.CVar->GetFlags() & ECVF_SetByMask;
	if (!Slot.bModified && CurrentSetBy >= ECVF_SetByCommandline)
	{
		return;
	}
	if (Slot.bModified && CurrentSetBy >= ECVF_SetByConsole)
	{
		return;
	}

	if (!Slot.bModified)
	{
		Slot.BaselineFloat = Slot.CVar->GetFloat();
		Slot.bModified = true;
	}
	else if (FMath::IsNearlyEqual(Slot.LastAppliedFloat, NewValue, 1e-4f))
	{
		return;
	}

	// Layer cleanly using ECVF_SetByTemp with a dedicated tag so Unset() restores the exact underlying
	// value, priority, tag history, and any intervening scalability/settings changes without SETBY_ERROR.
	Slot.CVar->Set(NewValue, static_cast<EConsoleVariableFlags>(ECVF_SetByTemp | ECVF_Set_ReplaceExistingTag), GThermalGovernorCVarTag);
	Slot.LastAppliedFloat = NewValue;
}

void FAdaptiveThermalGovernor::SnapshotAndSetInt(FSavedCVar& Slot, const TCHAR* Name, int32 NewValue)
{
	if (!Slot.CVar)
	{
		Slot.CVar = IConsoleManager::Get().FindConsoleVariable(Name);
	}
	if (!Slot.CVar)
	{
		return;
	}

	const uint32 CurrentSetBy = Slot.CVar->GetFlags() & ECVF_SetByMask;
	if (!Slot.bModified && CurrentSetBy >= ECVF_SetByCommandline)
	{
		return;
	}
	if (Slot.bModified && CurrentSetBy >= ECVF_SetByConsole)
	{
		return;
	}

	if (!Slot.bModified)
	{
		Slot.BaselineInt = Slot.CVar->GetInt();
		Slot.bModified = true;
	}
	else if (Slot.LastAppliedInt == NewValue)
	{
		return;
	}

	Slot.CVar->Set(NewValue, static_cast<EConsoleVariableFlags>(ECVF_SetByTemp | ECVF_Set_ReplaceExistingTag), GThermalGovernorCVarTag);
	Slot.LastAppliedInt = NewValue;
}

void FAdaptiveThermalGovernor::RestoreSlot(FSavedCVar& Slot)
{
	if (Slot.bModified && Slot.CVar)
	{
		Slot.CVar->Unset(ECVF_SetByTemp, GThermalGovernorCVarTag);
	}
	Slot.bModified = false;
}

void FAdaptiveThermalGovernor::RestoreAllActuators()
{
	RestoreSlot(SavedDrsThrottlingMaxSP);
	RestoreSlot(SavedWorkerSpinCycles);
	RestoreSlot(SavedLumenUpdateInterval);
	const bool bWasApplePowerEff = SavedApplePowerEfficientQoS.bModified;
	RestoreSlot(SavedApplePowerEfficientQoS);
#if PLATFORM_MAC || PLATFORM_IOS
	if (bWasApplePowerEff && GIsThreadedRendering)
	{
		ENQUEUE_RENDER_COMMAND(RestoreAppleRenderThreadQoS)([](FRHICommandListImmediate&)
		{
			FPlatformProcess::SetupRenderThread();
		});
	}
#else
	(void)bWasApplePowerEff;
#endif
	RestoreSlot(SavedVRSEnable);
	RestoreSlot(SavedVRSContrastAdaptiveShading);

#if PLATFORM_ANDROID
	if (bAppliedAdpfPowerEfficiency)
	{
		FAndroidPlatformPerformanceHint::SetPreferPowerEfficiency(false);
		bAppliedAdpfPowerEfficiency = false;
	}
#endif

#if WITH_APPLICATION_CORE
	if (bModifiedFramePace)
	{
		FPlatformRHIFramePacer::SetFramePace(BaselineFramePace);
		bModifiedFramePace = false;
		BaselineFramePace = 0;
	}
#endif
}

void FAdaptiveThermalGovernor::ApplyLevel(EThermalGovernorLevel NewLevel)
{
	if (NewLevel == EThermalGovernorLevel::Nominal)
	{
		RestoreAllActuators();
		return;
	}

	// 1. Dynamic Resolution throttling ceiling (zero render-target reallocation)
	float TargetMaxSP = 0.0f;
	if (NewLevel == EThermalGovernorLevel::EarlyHeadroom)
	{
		TargetMaxSP = CVarThermalGovernorEarlyMaxSP.GetValueOnGameThread();
	}
	else if (NewLevel == EThermalGovernorLevel::PreCliff)
	{
		TargetMaxSP = CVarThermalGovernorPreCliffMaxSP.GetValueOnGameThread();
	}
	else
	{
		TargetMaxSP = CVarThermalGovernorEmergencyMaxSP.GetValueOnGameThread();
	}

	if (TargetMaxSP > 0.0f)
	{
		IConsoleVariable* DrsThrottleVar = SavedDrsThrottlingMaxSP.CVar
			? SavedDrsThrottlingMaxSP.CVar
			: IConsoleManager::Get().FindConsoleVariable(TEXT("r.DynamicRes.ThrottlingMaxScreenPercentage"));
		const float ExistingCeiling = SavedDrsThrottlingMaxSP.bModified
			? SavedDrsThrottlingMaxSP.BaselineFloat
			: (DrsThrottleVar ? DrsThrottleVar->GetFloat() : 0.0f);
		// Never raise a tighter pre-existing throttling ceiling
		const float EffectiveMaxSP = (ExistingCeiling > 0.0f) ? FMath::Min(ExistingCeiling, TargetMaxSP) : TargetMaxSP;
		SnapshotAndSetFloat(SavedDrsThrottlingMaxSP, TEXT("r.DynamicRes.ThrottlingMaxScreenPercentage"), EffectiveMaxSP);
	}
	else
	{
		RestoreSlot(SavedDrsThrottlingMaxSP);
	}

	// 2. Eliminate CPU worker busy-spin under any thermal pressure (Level 1+)
	SnapshotAndSetInt(SavedWorkerSpinCycles, TEXT("TaskGraph.WorkerSpinCycles"), 0);

	// 2b. Engage hardware Contrast-Adaptive VRS under thermal pressure (Level 1+) when supported by GPU & renderer.
	// Exclude ES3.1 mobile forward platforms (where ContrastAdaptiveImageGenerator rejects IsMobilePlatform) so we
	// never flip r.VRS.Enable=1 and trigger a needless static-mesh update hitch.
	const bool bCanUseHardwareCASVRS =
		(CVarThermalGovernorEnableVRSOnThermal.GetValueOnGameThread() != 0)
		&& !IsMobilePlatform(GMaxRHIShaderPlatform)
		&& GRHISupportsAttachmentVariableRateShading
		&& (GRHIVariableRateShadingImageDataType == VRSImage_Palette)
		&& (GRHIVariableRateShadingImageTileMinWidth == GRHIVariableRateShadingImageTileMinHeight)
		&& (GRHIVariableRateShadingImageTileMinWidth == 8 || GRHIVariableRateShadingImageTileMinWidth == 16);
	if (bCanUseHardwareCASVRS)
	{
		SnapshotAndSetInt(SavedVRSEnable, TEXT("r.VRS.Enable"), 1);
		SnapshotAndSetInt(SavedVRSContrastAdaptiveShading, TEXT("r.VRS.ContrastAdaptiveShading"), 1);
	}
	else
	{
		RestoreSlot(SavedVRSEnable);
		RestoreSlot(SavedVRSContrastAdaptiveShading);
	}

	// 3. Widen Lumen Surface Cache update stride if Lumen CVar is present
	int32 TargetLumenInterval = 0;
	if (NewLevel == EThermalGovernorLevel::EarlyHeadroom)
	{
		TargetLumenInterval = CVarThermalGovernorEarlyLumenInterval.GetValueOnGameThread();
	}
	else if (NewLevel == EThermalGovernorLevel::PreCliff)
	{
		TargetLumenInterval = CVarThermalGovernorPreCliffLumenInterval.GetValueOnGameThread();
	}
	else
	{
		TargetLumenInterval = CVarThermalGovernorEmergencyLumenInterval.GetValueOnGameThread();
	}

	if (TargetLumenInterval > 1)
	{
		IConsoleVariable* LumenVar = SavedLumenUpdateInterval.CVar
			? SavedLumenUpdateInterval.CVar
			: IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumenScene.Lighting.UpdateInterval"));
		const int32 BaselineInterval = SavedLumenUpdateInterval.bModified
			? SavedLumenUpdateInterval.BaselineInt
			: (LumenVar ? LumenVar->GetInt() : 1);
		SnapshotAndSetInt(SavedLumenUpdateInterval, TEXT("r.LumenScene.Lighting.UpdateInterval"), FMath::Max(BaselineInterval, TargetLumenInterval));
	}
	else
	{
		RestoreSlot(SavedLumenUpdateInterval);
	}

	// 4. OS scheduler efficiency hints (Android API 35 ADPF at Level 2+, Apple QoS at Level 3)
	const bool bAllowPowerEff = (CVarThermalGovernorAllowPowerEfficientThreads.GetValueOnGameThread() != 0);
#if PLATFORM_ANDROID
	const bool bWantAdpfPowerEff = bAllowPowerEff && (static_cast<uint8>(NewLevel) >= static_cast<uint8>(EThermalGovernorLevel::PreCliff));
	if (bWantAdpfPowerEff != bAppliedAdpfPowerEfficiency)
	{
		FAndroidPlatformPerformanceHint::SetPreferPowerEfficiency(bWantAdpfPowerEff);
		bAppliedAdpfPowerEfficiency = bWantAdpfPowerEff;
	}
#endif

	const bool bPrevApplePowerEff = SavedApplePowerEfficientQoS.bModified;
	if (bAllowPowerEff && NewLevel == EThermalGovernorLevel::Emergency)
	{
		SnapshotAndSetInt(SavedApplePowerEfficientQoS, TEXT("r.AppleSilicon.PowerEfficientQoS"), 1);
	}
	else
	{
		RestoreSlot(SavedApplePowerEfficientQoS);
	}
#if PLATFORM_MAC || PLATFORM_IOS
	if (SavedApplePowerEfficientQoS.bModified != bPrevApplePowerEff && GIsThreadedRendering)
	{
		ENQUEUE_RENDER_COMMAND(UpdateAppleRenderThreadQoS)([](FRHICommandListImmediate&)
		{
			FPlatformProcess::SetupRenderThread();
		});
	}
#else
	(void)bPrevApplePowerEff;
#endif

	// 5. Smooth emergency frame-pace step-down (Level 3 only, only when baseline pace is known & strictly higher)
#if WITH_APPLICATION_CORE
	if (NewLevel == EThermalGovernorLevel::Emergency && CVarThermalGovernorAllowFramePaceStepDown.GetValueOnGameThread() != 0)
	{
		if (!bModifiedFramePace)
		{
			BaselineFramePace = FPlatformRHIFramePacer::GetFramePace();
		}
		const int32 RequestedEmergencyPace = FMath::Clamp(CVarThermalGovernorEmergencyFramePace.GetValueOnGameThread(), 20, 60);
		if (BaselineFramePace > RequestedEmergencyPace && !bModifiedFramePace)
		{
			const int32 AppliedPace = FPlatformRHIFramePacer::SetFramePace(RequestedEmergencyPace);
			if (AppliedPace > 0 && AppliedPace < BaselineFramePace)
			{
				bModifiedFramePace = true;
			}
			else if (AppliedPace == 0 && BaselineFramePace > 0)
			{
				// Restore immediately if the platform rejected the requested emergency pace
				FPlatformRHIFramePacer::SetFramePace(BaselineFramePace);
				BaselineFramePace = 0;
			}
		}
	}
	else if (bModifiedFramePace)
	{
		if (BaselineFramePace > 0)
		{
			FPlatformRHIFramePacer::SetFramePace(BaselineFramePace);
		}
		bModifiedFramePace = false;
		BaselineFramePace = 0;
	}
#endif
}
