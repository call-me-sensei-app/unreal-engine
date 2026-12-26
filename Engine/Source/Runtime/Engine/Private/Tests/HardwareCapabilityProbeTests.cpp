// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RHIHardwareProbeCache.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FHardwareProbeCacheLifecycleTest,
	"System.Engine.Performance.HardwareCapabilityProbe.WatchdogAndPolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::SmokeFilter)

bool FHardwareProbeCacheLifecycleTest::RunTest(const FString& Parameters)
{
	const FString TestDir = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Config"), TEXT("HardwareProbeUnitTests"));
	const FString FileA = FPaths::Combine(TestDir, TEXT("DeviceA.ini"));
	const FString FileB = FPaths::Combine(TestDir, TEXT("DeviceB.ini"));
	const FString FingerprintA = FRHIHardwareProbeCache::BuildCanonicalFingerprint(
		TEXT("Vulkan_Validation"), TEXT("Adreno 750"), 0x5143, 0x0750, TEXT("drv512_api1.3.275"), TEXT("Android 15"), 15, 8);
	const FString FingerprintB = FRHIHardwareProbeCache::BuildCanonicalFingerprint(
		TEXT("Metal"), TEXT("Apple A19 Pro"), 0x106B, 0x0001, TEXT("0"), TEXT("iOS 26.6"), 44, 6);

	FRHIHardwareProbeCache::ResetCache(FileA);
	FRHIHardwareProbeCache::ResetCache(FileB);

	// 1. Canonical fingerprint strips _Validation suffix deterministically
	const FString FingerprintAPlain = FRHIHardwareProbeCache::BuildCanonicalFingerprint(
		TEXT("Vulkan"), TEXT("Adreno 750"), 0x5143, 0x0750, TEXT("drv512_api1.3.275"), TEXT("Android 15"), 15, 8);
	TestEqual(TEXT("Validation suffix stripped consistently"), FingerprintA, FingerprintAPlain);

	// 2. Same-launch device-init sentinel arms cleanly and disarms cleanly without self-poisoning to FailedDriverCrash
	TestTrue(TEXT("BeginDeviceInitSentinel succeeds"), FRHIHardwareProbeCache::BeginDeviceInitSentinel(FingerprintA, FileA));
	FRHIHardwareProbeResult Loaded;
	TestFalse(TEXT("In-process LoadForFingerprint ignores own live sentinel"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileA));
	FRHIHardwareProbeCache::EndDeviceInitSentinel(FingerprintA, FileA);
	TestFalse(TEXT("Disarmed device-init sentinel leaves clean cache"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileA));

	// 3. Normal probe completion persists Passed metrics and re-evaluates policy cleanly
	TestTrue(TEXT("BeginProbe succeeds"), FRHIHardwareProbeCache::BeginProbe(FingerprintA, FileA));
	FRHIHardwareProbeResult PassedResult;
	PassedResult.Status = ERHIHardwareProbeStatus::Passed;
	PassedResult.Fingerprint = FingerprintA;
	PassedResult.NumCores = 8;
	PassedResult.bAsyncProbeExecuted = true;
	PassedResult.AsyncSerialMs = 2.00f;
	PassedResult.AsyncConcurrentMs = 1.40f; // +30% overlap
	PassedResult.bParallelProbeExecuted = true;
	PassedResult.SingleThreadRecordMs = 1.00f;
	PassedResult.ParallelRecordMs = 0.50f; // 2.0x speedup
	PassedResult.bFP16ProbeExecuted = true;
	PassedResult.bFP16Finite = true;
	PassedResult.FP32AluMs = 1.00f;
	PassedResult.FP16AluMs = 0.65f;
	PassedResult.FP16MaxAbsError = 0.008f;

	FRHIHardwareProbeThresholds Thresholds;
	FRHIHardwareProbeCache::EvaluatePolicy(PassedResult, Thresholds);
	TestTrue(TEXT("Policy enables AsyncCompute on +30% overlap"), PassedResult.bAsyncComputeBeneficial);
	TestTrue(TEXT("Policy enables ParallelRecording on 2.0x scaling & 8 cores"), PassedResult.bParallelRecordingBeneficial);
	TestTrue(TEXT("Policy verifies FP16 telemetry"), PassedResult.bFP16RealTypesVerified);
	TestTrue(TEXT("CommitResult persists durably"), FRHIHardwareProbeCache::CommitResult(PassedResult, FileA));

	TestTrue(TEXT("Warm load finds Passed entry"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileA));
	TestEqual(TEXT("Warm status is Passed"), Loaded.Status, ERHIHardwareProbeStatus::Passed);
	TestTrue(TEXT("Warm AsyncCompute enabled"), Loaded.bAsyncComputeBeneficial);
	TestTrue(TEXT("Warm ParallelRecording enabled"), Loaded.bParallelRecordingBeneficial);

	// 4. Simulated previous-launch crash (stale InProgress on disk from a different process) demotes permanently to FailedDriverCrash
	const FString StaleCrashIni = FString::Printf(
		TEXT("SchemaVersion=%u\nStatus=InProgress\nFingerprint=%s\nNumCores=6\n"),
		FRHIHardwareProbeResult::CurrentSchemaVersion,
		*FingerprintB);
	TestTrue(TEXT("Write simulated crashed sentinel"), FFileHelper::SaveStringToFile(StaleCrashIni, *FileB, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestTrue(TEXT("Load detects stale InProgress sentinel"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintB, Loaded, FileB));
	TestEqual(TEXT("Stale sentinel demoted to FailedDriverCrash"), Loaded.Status, ERHIHardwareProbeStatus::FailedDriverCrash);
	TestFalse(TEXT("FailedDriverCrash disables AsyncCompute"), Loaded.bAsyncComputeBeneficial);
	TestFalse(TEXT("FailedDriverCrash disables ParallelRecording"), Loaded.bParallelRecordingBeneficial);
	TestFalse(TEXT("FailedDriverCrash disables FP16 flag"), Loaded.bFP16RealTypesVerified);

	// 5. Device A's cache remains untouched by Device B's crash (separate per-fingerprint files)
	TestTrue(TEXT("Device A remains Passed independently"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileA));
	TestEqual(TEXT("Device A status preserved"), Loaded.Status, ERHIHardwareProbeStatus::Passed);

	// Cleanup test files
	FRHIHardwareProbeCache::ResetCache(FileA);
	FRHIHardwareProbeCache::ResetCache(FileB);
	IFileManager::Get().DeleteDirectory(*TestDir, false, true);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
