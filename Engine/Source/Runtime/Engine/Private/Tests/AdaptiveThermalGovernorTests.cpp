// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Performance/AdaptiveThermalGovernor.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAdaptiveThermalGovernorTransitionsTest,
	"System.Engine.Performance.AdaptiveThermalGovernor.TransitionsAndHysteresis",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::SmokeFilter)

bool FAdaptiveThermalGovernorTransitionsTest::RunTest(const FString& Parameters)
{
	FAdaptiveThermalGovernorStateMachine SM;
	FThermalGovernorConfig Config;
	Config.AttackSeconds = 3.0;
	Config.EmergencyAttackSeconds = 1.0;
	Config.CooldownSeconds = 15.0;
	Config.HysteresisDeadband = 0.06f;
	Config.BatteryModeHeadroomBias = 0.08f;

	// 1. Cool baseline remains Nominal
	FThermalGovernorSample Sample;
	Sample.HeadroomForecast = 0.50f;
	Sample.DeviceThermalState = EDeviceThermalState::None;
	TestEqual(TEXT("Cool sample stays Nominal"), SM.Update(Sample, 0.0, Config), EThermalGovernorLevel::Nominal);

	// 2. Attack timer prevents single-sample spike from triggering prematurely
	Sample.HeadroomForecast = 0.78f;
	TestEqual(TEXT("t=1.0s spike below attack timer stays Nominal"), SM.Update(Sample, 1.0, Config), EThermalGovernorLevel::Nominal);
	TestEqual(TEXT("t=3.5s below 1.0+3.0 stays Nominal"), SM.Update(Sample, 3.5, Config), EThermalGovernorLevel::Nominal);
	TestEqual(TEXT("t=4.1s completes 3s attack -> EarlyHeadroom"), SM.Update(Sample, 4.1, Config), EThermalGovernorLevel::EarlyHeadroom);

	// 3. Anti-pumping deadband: dropping to 0.72 (above 0.75 - 0.06 = 0.69) must NOT cool down
	Sample.HeadroomForecast = 0.72f;
	TestEqual(TEXT("t=10.0s within deadband stays EarlyHeadroom"), SM.Update(Sample, 10.0, Config), EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("t=30.0s still within deadband stays EarlyHeadroom"), SM.Update(Sample, 30.0, Config), EThermalGovernorLevel::EarlyHeadroom);

	// 4. Escalate to PreCliff -> Emergency (fast 1s emergency attack)
	Sample.HeadroomForecast = 0.88f;
	TestEqual(TEXT("t=31.0s starts PreCliff attack"), SM.Update(Sample, 31.0, Config), EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("t=34.5s enters PreCliff"), SM.Update(Sample, 34.5, Config), EThermalGovernorLevel::PreCliff);

	Sample.HeadroomForecast = 0.97f;
	TestEqual(TEXT("t=35.0s starts fast Emergency attack"), SM.Update(Sample, 35.0, Config), EThermalGovernorLevel::PreCliff);
	TestEqual(TEXT("t=36.1s enters Emergency after 1s"), SM.Update(Sample, 36.1, Config), EThermalGovernorLevel::Emergency);

	// 5. Step-by-step cooldown (Emergency -> PreCliff -> EarlyHeadroom -> Nominal)
	Sample.HeadroomForecast = 0.40f;
	TestEqual(TEXT("t=40.0s starts cooldown from Emergency"), SM.Update(Sample, 40.0, Config), EThermalGovernorLevel::Emergency);
	TestEqual(TEXT("t=54.0s not yet cooled"), SM.Update(Sample, 54.0, Config), EThermalGovernorLevel::Emergency);
	TestEqual(TEXT("t=55.5s steps down one rung to PreCliff"), SM.Update(Sample, 55.5, Config), EThermalGovernorLevel::PreCliff);
	TestEqual(TEXT("t=56.0s starts PreCliff cooldown"), SM.Update(Sample, 56.0, Config), EThermalGovernorLevel::PreCliff);
	TestEqual(TEXT("t=71.5s steps down to EarlyHeadroom"), SM.Update(Sample, 71.5, Config), EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("t=72.0s starts EarlyHeadroom cooldown"), SM.Update(Sample, 72.0, Config), EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("t=87.5s returns cleanly to Nominal"), SM.Update(Sample, 87.5, Config), EThermalGovernorLevel::Nominal);

	// 6. Apple/discrete thermal state mapping (when HeadroomForecast < 0)
	SM.Reset();
	FThermalGovernorSample AppleSample;
	AppleSample.HeadroomForecast = -1.0f;
	AppleSample.DeviceThermalState = EDeviceThermalState::Severe;
	TestEqual(TEXT("Discrete Severe starts Emergency attack"), SM.Update(AppleSample, 100.0, Config), EThermalGovernorLevel::Nominal);
	TestEqual(TEXT("Discrete Severe enters Emergency after 1s"), SM.Update(AppleSample, 101.2, Config), EThermalGovernorLevel::Emergency);

	// 7. Battery mode bias lowers Light threshold (0.75 - 0.08 = 0.67)
	SM.Reset();
	FThermalGovernorSample BatterySample;
	BatterySample.HeadroomForecast = 0.70f;
	BatterySample.bBatteryMode = true;
	TestEqual(TEXT("Battery bias triggers EarlyHeadroom raw level at 0.70"),
		FAdaptiveThermalGovernorStateMachine::EvaluateRawLevel(BatterySample, Config),
		EThermalGovernorLevel::EarlyHeadroom);

	// 8. Sustained GPU drift fallback on platforms without OS thermal telemetry
	SM.Reset();
	FThermalGovernorConfig DriftConfig = Config;
	DriftConfig.bEnableGpuDriftFallback = true;
	DriftConfig.GpuDriftRatioThreshold = 1.15f;
	DriftConfig.GpuDriftHoldSeconds = 10.0;
	DriftConfig.AttackSeconds = 2.0;

	FThermalGovernorSample DriftSample;
	DriftSample.HeadroomForecast = -1.0f;
	DriftSample.DeviceThermalState = EDeviceThermalState::Unsupported;
	DriftSample.GpuFrameTimeMs = 20.0f;
	DriftSample.TargetFrameBudgetMs = 16.67f;
	TestEqual(TEXT("t=0 starts drift timer"), SM.Update(DriftSample, 0.0, DriftConfig), EThermalGovernorLevel::Nominal);
	TestEqual(TEXT("t=10.5 drift triggers raw EarlyHeadroom and starts attack"), SM.Update(DriftSample, 10.5, DriftConfig), EThermalGovernorLevel::Nominal);
	TestEqual(TEXT("t=13.0 drift completes attack -> EarlyHeadroom"), SM.Update(DriftSample, 13.0, DriftConfig), EThermalGovernorLevel::EarlyHeadroom);
	// Sustained overload must NOT oscillate back to Nominal while GPU drift remains active
	TestEqual(TEXT("t=20.0 sustained drift stays EarlyHeadroom"), SM.Update(DriftSample, 20.0, DriftConfig), EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("t=40.0 sustained drift still stays EarlyHeadroom"), SM.Update(DriftSample, 40.0, DriftConfig), EThermalGovernorLevel::EarlyHeadroom);
	// Once GPU frame time drops back within budget, cooldown returns to Nominal after CooldownSeconds
	DriftSample.GpuFrameTimeMs = 12.0f;
	TestEqual(TEXT("t=41.0 cool GPU starts cooldown"), SM.Update(DriftSample, 41.0, DriftConfig), EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("t=57.0 cool GPU completes cooldown -> Nominal"), SM.Update(DriftSample, 57.0, DriftConfig), EThermalGovernorLevel::Nominal);

	// 9. Linux sysfs millidegree-Celsius headroom conversion & sensor/battery filtering
	TestTrue(TEXT("Cool 45C -> 0.0 headroom"), FMath::IsNearlyEqual(FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(45000, 95000), 0.0f, 1e-4f));
	TestTrue(TEXT("Warm 70C / 95C -> 0.5 headroom"), FMath::IsNearlyEqual(FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(70000, 95000), 0.5f, 1e-4f));
	TestTrue(TEXT("Hot 95C / 95C -> 1.0 headroom"), FMath::IsNearlyEqual(FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(95000, 95000), 1.0f, 1e-4f));
	TestTrue(TEXT("Invalid sensor reading returns -1"), FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(0, 95000) < 0.0f);
	TestTrue(TEXT("Invalid trip point returns -1"), FAdaptiveThermalGovernor::ComputeThermalHeadroomFromMilliC(70000, 40000) < 0.0f);
	TestTrue(TEXT("x86_pkg_temp is eligible"), FAdaptiveThermalGovernor::IsEligibleLinuxThermalZoneType(TEXT("x86_pkg_temp")));
	TestTrue(TEXT("amdgpu is eligible"), FAdaptiveThermalGovernor::IsEligibleLinuxThermalZoneType(TEXT("amdgpu")));
	TestFalse(TEXT("iwlwifi_1 is excluded"), FAdaptiveThermalGovernor::IsEligibleLinuxThermalZoneType(TEXT("iwlwifi_1")));
	TestFalse(TEXT("nvme sensor is excluded"), FAdaptiveThermalGovernor::IsEligibleLinuxThermalZoneType(TEXT("nvme-composite")));
	TestTrue(TEXT("System battery accepted"), FAdaptiveThermalGovernor::IsSystemBatteryPowerSupply(TEXT("Battery"), TEXT("System")));
	TestTrue(TEXT("Battery without scope file accepted"), FAdaptiveThermalGovernor::IsSystemBatteryPowerSupply(TEXT("Battery"), TEXT("")));
	TestFalse(TEXT("Wireless peripheral battery excluded"), FAdaptiveThermalGovernor::IsSystemBatteryPowerSupply(TEXT("Battery"), TEXT("Device")));
	TestFalse(TEXT("Mains supply excluded"), FAdaptiveThermalGovernor::IsSystemBatteryPowerSupply(TEXT("Mains"), TEXT("System")));

	// 10. Windows SYSTEM_POWER_STATUS interpretation (AC charging laptop must NOT be classified as on-battery)
	TestFalse(TEXT("Windows AC online + Battery Saver off -> not battery mode"), FAdaptiveThermalGovernor::IsWindowsOnBatteryOrSaver(1, 0));
	TestTrue(TEXT("Windows AC online + Battery Saver on -> battery mode"), FAdaptiveThermalGovernor::IsWindowsOnBatteryOrSaver(1, 1));
	TestTrue(TEXT("Windows DC offline + Battery Saver off -> battery mode"), FAdaptiveThermalGovernor::IsWindowsOnBatteryOrSaver(0, 0));
	TestTrue(TEXT("Windows DC offline + Battery Saver on -> battery mode"), FAdaptiveThermalGovernor::IsWindowsOnBatteryOrSaver(0, 1));
	TestFalse(TEXT("Windows AC unknown + Battery Saver off -> conservative false"), FAdaptiveThermalGovernor::IsWindowsOnBatteryOrSaver(255, 0));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAdaptiveThermalGovernorCVarRestoreTest,
	"System.Engine.Performance.AdaptiveThermalGovernor.CVarSnapshotRestore",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::SmokeFilter)

bool FAdaptiveThermalGovernorCVarRestoreTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* DrsThrottleVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DynamicRes.ThrottlingMaxScreenPercentage"));
	IConsoleVariable* SpinVar = IConsoleManager::Get().FindConsoleVariable(TEXT("TaskGraph.WorkerSpinCycles"));
	IConsoleVariable* LumenVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumenScene.Lighting.UpdateInterval"));

	if (!TestNotNull(TEXT("r.DynamicRes.ThrottlingMaxScreenPercentage exists"), DrsThrottleVar)
		|| !TestNotNull(TEXT("TaskGraph.WorkerSpinCycles exists"), SpinVar))
	{
		return false;
	}

	const FString OrigDrs = DrsThrottleVar->GetString();
	const uint32 OrigDrsSetBy = DrsThrottleVar->GetFlags() & ECVF_SetByMask;
	const FString OrigSpin = SpinVar->GetString();
	const uint32 OrigSpinSetBy = SpinVar->GetFlags() & ECVF_SetByMask;
	const FString OrigLumen = LumenVar ? LumenVar->GetString() : FString();

	FAdaptiveThermalGovernor& Gov = FAdaptiveThermalGovernor::Get();
	Gov.ResetToNominal();

	// Apply Level 1 EarlyHeadroom
	Gov.ApplyLevelForTesting(EThermalGovernorLevel::EarlyHeadroom);
	TestEqual(TEXT("ApplyLevelForTesting keeps GetCurrentLevel coherent"), Gov.GetCurrentLevel(), EThermalGovernorLevel::EarlyHeadroom);
	if (OrigDrsSetBy < ECVF_SetByCommandline)
	{
		TestTrue(TEXT("Level 1 clamps DRS throttling ceiling <= 85"), DrsThrottleVar->GetFloat() > 0.0f && DrsThrottleVar->GetFloat() <= 85.0f);
	}
	if (OrigSpinSetBy < ECVF_SetByCommandline)
	{
		TestEqual(TEXT("Level 1 zeroes WorkerSpinCycles"), SpinVar->GetInt(), 0);
	}
	if (LumenVar && (LumenVar->GetFlags() & ECVF_SetByMask) < ECVF_SetByCommandline)
	{
		TestTrue(TEXT("Level 1 widens Lumen update interval >= 2"), LumenVar->GetInt() >= 2);
	}

	// Apply Level 2 PreCliff
	Gov.ApplyLevelForTesting(EThermalGovernorLevel::PreCliff);
	TestEqual(TEXT("ApplyLevelForTesting advances to PreCliff"), Gov.GetCurrentLevel(), EThermalGovernorLevel::PreCliff);
	if (OrigDrsSetBy < ECVF_SetByCommandline)
	{
		TestTrue(TEXT("Level 2 tightens DRS throttling ceiling <= 72"), DrsThrottleVar->GetFloat() > 0.0f && DrsThrottleVar->GetFloat() <= 72.0f);
	}

	// Return to Nominal -> exact baseline value AND priority restoration via ECVF_SetByTemp Unset
	Gov.ResetToNominal();
	TestEqual(TEXT("Governor returns to Nominal"), Gov.GetCurrentLevel(), EThermalGovernorLevel::Nominal);
	TestEqual(TEXT("DRS throttling ceiling restored exactly"), DrsThrottleVar->GetString(), OrigDrs);
	TestEqual(TEXT("DRS throttling priority preserved"), static_cast<uint32>(DrsThrottleVar->GetFlags() & ECVF_SetByMask), OrigDrsSetBy);
	TestEqual(TEXT("WorkerSpinCycles restored exactly"), SpinVar->GetString(), OrigSpin);
	TestEqual(TEXT("WorkerSpinCycles priority preserved"), static_cast<uint32>(SpinVar->GetFlags() & ECVF_SetByMask), OrigSpinSetBy);
	if (LumenVar)
	{
		TestEqual(TEXT("Lumen update interval restored exactly"), LumenVar->GetString(), OrigLumen);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
