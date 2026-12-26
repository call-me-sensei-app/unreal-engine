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

#if PLATFORM_WINDOWS
#include "Windows/WindowsPlatformMisc.h"
#endif

#if PLATFORM_LINUX
#include "Async/Async.h"
#include "Containers/StringConv.h"
#include "HAL/PlatformProcess.h"
#include <atomic>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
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
		const float EffectiveDriftRatio = Sample.bBatteryMode
			? FMath::Max(1.02f, Config.GpuDriftRatioThreshold - Config.BatteryModeHeadroomBias)
			: Config.GpuDriftRatioThreshold;
		const float Ratio = Sample.GpuFrameTimeMs / Sample.TargetFrameBudgetMs;
		if (Ratio >= EffectiveDriftRatio)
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

float FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(int32 CurrentMilliC, int32 TripMilliC, int32 AmbientBaselineMilliC)
{
	// Reject bogus/uninitialized sysfs readings (e.g. 0 mC, negative, or > 150C sensor faults)
	if (CurrentMilliC <= 0 || CurrentMilliC > 150000 || TripMilliC <= AmbientBaselineMilliC + 10000 || TripMilliC > 150000)
	{
		return -1.0f;
	}
	const float Span = static_cast<float>(TripMilliC - AmbientBaselineMilliC);
	const float Normalized = static_cast<float>(CurrentMilliC - AmbientBaselineMilliC) / Span;
	return FMath::Clamp(Normalized, 0.0f, 1.25f);
}

bool FAdaptiveThermalGovernor::IsEligibleLinuxThermalZoneType(const FString& ZoneType)
{
	const FString Lower = ZoneType.TrimStartAndEnd().ToLower();
	if (Lower.IsEmpty())
	{
		return false;
	}
	// Explicitly exclude non-SoC peripherals & noisy board/Wi-Fi/NVMe/skin sensors
	if (Lower.Contains(TEXT("wifi")) || Lower.Contains(TEXT("iwl")) || Lower.Contains(TEXT("nvme"))
		|| Lower.Contains(TEXT("battery")) || Lower.Contains(TEXT("charger")) || Lower.Contains(TEXT("skin"))
		|| Lower.Contains(TEXT("ambient")) || Lower.Contains(TEXT("pch")) || Lower.Contains(TEXT("b0d4")))
	{
		return false;
	}
	return Lower.Contains(TEXT("x86_pkg")) || Lower.Contains(TEXT("coretemp")) || Lower.Contains(TEXT("k10temp"))
		|| Lower.Contains(TEXT("zenpower")) || Lower.Contains(TEXT("amdgpu")) || Lower.Contains(TEXT("radeon"))
		|| Lower.Contains(TEXT("nouveau")) || Lower.Contains(TEXT("cpu")) || Lower.Contains(TEXT("gpu"))
		|| Lower.Contains(TEXT("soc")) || Lower.Contains(TEXT("apu")) || Lower.Contains(TEXT("tdie"))
		|| Lower.Contains(TEXT("tctl")) || Lower.Contains(TEXT("tsens"));
}

bool FAdaptiveThermalGovernor::IsSystemBatteryPowerSupply(const FString& SupplyType, const FString& Scope)
{
	if (!SupplyType.TrimStartAndEnd().Equals(TEXT("Battery"), ESearchCase::IgnoreCase))
	{
		return false;
	}
	const FString TrimmedScope = Scope.TrimStartAndEnd();
	// Exclude wireless mice/controllers/headsets (scope == "Device"); accept empty or "System"
	return TrimmedScope.IsEmpty() || TrimmedScope.Equals(TEXT("System"), ESearchCase::IgnoreCase);
}

#if PLATFORM_LINUX
namespace LinuxThermalAsync
{
	struct FCachedLinuxThermalZone
	{
		FString TempPath;
		int32 TripMilliC = 95000;
	};

	static TArray<FCachedLinuxThermalZone> GCachedZones;
	static TArray<FString> GCachedSystemBatteryStatusPaths;
	static std::atomic<bool> GLinuxDiscoveryDone{ false };
	static std::atomic<bool> GLinuxPollInFlight{ false };
	static std::atomic<bool> GLinuxShutdown{ false };
	static std::atomic<float> GLinuxCachedHeadroom{ -1.0f };
	static std::atomic<bool> GLinuxCachedBattery{ false };

	// Linux /sys/ pseudo-files report st_size == PAGE_SIZE (4096) via fstat() while returning only
	// a few bytes from read(). UE's FFileHelper::LoadFileToString treats short reads vs cached st_size
	// as errors and logs ReadFile warnings; read sysfs directly with POSIX open/read like UnixPlatformMisc.
	static bool ReadLinuxSysfsSmallFile(const FString& Path, FString& OutText)
	{
		OutText.Reset();
		FTCHARToUTF8 PathUtf8(*Path);
		const int Fd = ::open(PathUtf8.Get(), O_RDONLY | O_CLOEXEC);
		if (Fd < 0)
		{
			return false;
		}
		char Buffer[256];
		const ssize_t BytesRead = ::read(Fd, Buffer, sizeof(Buffer) - 1);
		::close(Fd);
		if (BytesRead <= 0)
		{
			return false;
		}
		Buffer[BytesRead] = '\0';
		OutText = FString(UTF8_TO_TCHAR(Buffer));
		OutText.TrimStartAndEndInline();
		return !OutText.IsEmpty();
	}

	static void ListLinuxSysfsDirectoryEntries(const char* DirPath, const char* PrefixFilter, TArray<FString>& OutNames)
	{
		OutNames.Reset();
		DIR* Dir = ::opendir(DirPath);
		if (!Dir)
		{
			return;
		}
		const size_t PrefixLen = PrefixFilter ? FCStringAnsi::Strlen(PrefixFilter) : 0;
		while (struct dirent* Entry = ::readdir(Dir))
		{
			if (!Entry->d_name[0] || Entry->d_name[0] == '.')
			{
				continue;
			}
			if (PrefixLen > 0 && FCStringAnsi::Strncmp(Entry->d_name, PrefixFilter, PrefixLen) != 0)
			{
				continue;
			}
			OutNames.Add(FString(UTF8_TO_TCHAR(Entry->d_name)));
		}
		::closedir(Dir);
	}

	static void DiscoverLinuxSysfsOnce()
	{
		if (GLinuxDiscoveryDone.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}
		GCachedZones.Reset();
		GCachedSystemBatteryStatusPaths.Reset();

		TArray<FString> Zones;
		ListLinuxSysfsDirectoryEntries("/sys/class/thermal", "thermal_zone", Zones);
		for (const FString& ZoneName : Zones)
		{
			const FString ZoneDir = FString::Printf(TEXT("/sys/class/thermal/%s"), *ZoneName);
			FString ZoneType;
			if (!ReadLinuxSysfsSmallFile(ZoneDir + TEXT("/type"), ZoneType)
				|| !FAdaptiveThermalGovernor::IsEligibleLinuxThermalZoneType(ZoneType))
			{
				continue;
			}

			int32 HighestPassiveTrip = 0;
			int32 LowestCriticalTrip = 0;
			for (int32 TripIdx = 0; TripIdx < 8; ++TripIdx)
			{
				FString TripType;
				FString TripTempStr;
				if (!ReadLinuxSysfsSmallFile(FString::Printf(TEXT("%s/trip_point_%d_type"), *ZoneDir, TripIdx), TripType)
					|| !ReadLinuxSysfsSmallFile(FString::Printf(TEXT("%s/trip_point_%d_temp"), *ZoneDir, TripIdx), TripTempStr))
				{
					continue;
				}
				const int32 TripMilliC = FCString::Atoi(*TripTempStr);
				// Ignore low fan-ramp trip points (< 75C) so normal desktop temps never trigger false Emergency throttling
				if (TripMilliC < 75000 || TripMilliC > 125000)
				{
					continue;
				}
				if (TripType.Equals(TEXT("passive"), ESearchCase::IgnoreCase))
				{
					HighestPassiveTrip = FMath::Max(HighestPassiveTrip, TripMilliC);
				}
				else if (TripType.Equals(TEXT("critical"), ESearchCase::IgnoreCase) || TripType.Equals(TEXT("hot"), ESearchCase::IgnoreCase))
				{
					LowestCriticalTrip = (LowestCriticalTrip == 0) ? TripMilliC : FMath::Min(LowestCriticalTrip, TripMilliC);
				}
			}

			const int32 SelectedTrip = (HighestPassiveTrip > 0) ? HighestPassiveTrip
				: ((LowestCriticalTrip > 0) ? LowestCriticalTrip : 95000);
			GCachedZones.Add({ ZoneDir + TEXT("/temp"), SelectedTrip });
		}

		TArray<FString> Supplies;
		ListLinuxSysfsDirectoryEntries("/sys/class/power_supply", nullptr, Supplies);
		for (const FString& SupplyName : Supplies)
		{
			const FString SupplyDir = FString::Printf(TEXT("/sys/class/power_supply/%s"), *SupplyName);
			FString TypeStr;
			if (!ReadLinuxSysfsSmallFile(SupplyDir + TEXT("/type"), TypeStr))
			{
				continue;
			}
			FString ScopeStr;
			ReadLinuxSysfsSmallFile(SupplyDir + TEXT("/scope"), ScopeStr);
			if (FAdaptiveThermalGovernor::IsSystemBatteryPowerSupply(TypeStr, ScopeStr))
			{
				GCachedSystemBatteryStatusPaths.Add(SupplyDir + TEXT("/status"));
			}
		}
	}

	static void KickAsyncPoll()
	{
		if (GLinuxShutdown.load(std::memory_order_acquire) || GLinuxPollInFlight.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}
		AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, []()
		{
			DiscoverLinuxSysfsOnce();
			if (!GLinuxShutdown.load(std::memory_order_acquire))
			{
				float WorstHeadroom = -1.0f;
				for (const FCachedLinuxThermalZone& Zone : GCachedZones)
				{
					FString TempStr;
					if (!ReadLinuxSysfsSmallFile(Zone.TempPath, TempStr))
					{
						continue;
					}
					const int32 MilliC = FCString::Atoi(*TempStr);
					const float ZoneHeadroom = FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(MilliC, Zone.TripMilliC);
					if (ZoneHeadroom > WorstHeadroom)
					{
						WorstHeadroom = ZoneHeadroom;
					}
				}
				GLinuxCachedHeadroom.store(WorstHeadroom, std::memory_order_release);

				bool bDischarging = false;
				for (const FString& StatusPath : GCachedSystemBatteryStatusPaths)
				{
					FString StatusStr;
					if (ReadLinuxSysfsSmallFile(StatusPath, StatusStr)
						&& StatusStr.Equals(TEXT("Discharging"), ESearchCase::IgnoreCase))
					{
						bDischarging = true;
						break;
					}
				}
				GLinuxCachedBattery.store(bDischarging, std::memory_order_release);
			}
			GLinuxPollInFlight.store(false, std::memory_order_release);
		});
	}

	static void ShutdownAsyncPoll()
	{
		GLinuxShutdown.store(true, std::memory_order_release);
		while (GLinuxPollInFlight.load(std::memory_order_acquire))
		{
			FPlatformProcess::SleepNoStats(0.001f);
		}
		GCachedZones.Reset();
		GCachedSystemBatteryStatusPaths.Reset();
		GLinuxDiscoveryDone.store(false, std::memory_order_release);
		GLinuxCachedHeadroom.store(-1.0f, std::memory_order_release);
		GLinuxCachedBattery.store(false, std::memory_order_release);
	}
}
#endif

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
#if PLATFORM_LINUX
	LinuxThermalAsync::GLinuxShutdown.store(false, std::memory_order_release);
	if (ShouldGovernCurrentSession())
	{
		LinuxThermalAsync::KickAsyncPoll();
	}
#endif
}

void FAdaptiveThermalGovernor::Shutdown()
{
	if (!bInitialized)
	{
		return;
	}

#if PLATFORM_LINUX
	LinuxThermalAsync::ShutdownAsyncPoll();
#endif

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
#elif PLATFORM_WINDOWS
	Sample.bBatteryMode = FPlatformMisc::IsRunningOnBattery() || FWindowsPlatformMisc::IsUsingBatterySaver();
#elif PLATFORM_LINUX
	Sample.HeadroomForecast = LinuxThermalAsync::GLinuxCachedHeadroom.load(std::memory_order_acquire);
	Sample.bBatteryMode = LinuxThermalAsync::GLinuxCachedBattery.load(std::memory_order_acquire);
	// Refresh cached sysfs sensors asynchronously on a background thread (zero GameThread ACPI stall).
	LinuxThermalAsync::KickAsyncPoll();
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
