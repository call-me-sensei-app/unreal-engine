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
	const FString IsolatedDefaultDir = FPaths::Combine(TestDir, TEXT("IsolatedDefaultConfig"));
	IFileManager::Get().MakeDirectory(*IsolatedDefaultDir, true);
	FRHIHardwareProbeCache::FScopedTestIsolation TestIsolation(IsolatedDefaultDir);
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
	PassedResult.bHostImageCopyVerified = true;

	FRHIHardwareProbeThresholds Thresholds;
	FRHIHardwareProbeCache::EvaluatePolicy(PassedResult, Thresholds);
	TestTrue(TEXT("Policy enables AsyncCompute on +30% overlap"), PassedResult.bAsyncComputeBeneficial);
	TestTrue(TEXT("Policy enables ParallelRecording on 2.0x scaling & 8 cores"), PassedResult.bParallelRecordingBeneficial);
	TestTrue(TEXT("Policy verifies FP16 telemetry"), PassedResult.bFP16RealTypesVerified);
	const FRHIHardwareProbeResult ActiveBeforeOverrideCommit = FRHIHardwareProbeCache::GetActiveSessionResult();
	TestTrue(TEXT("CommitResult persists durably"), FRHIHardwareProbeCache::CommitResult(PassedResult, FileA));
	const FRHIHardwareProbeResult ActiveAfterOverrideCommit = FRHIHardwareProbeCache::GetActiveSessionResult();
	TestEqual(TEXT("Override-file CommitResult does not pollute live process session fingerprint"), ActiveAfterOverrideCommit.Fingerprint, ActiveBeforeOverrideCommit.Fingerprint);
	TestEqual(TEXT("Override-file CommitResult does not pollute live process session status"), ActiveAfterOverrideCommit.Status, ActiveBeforeOverrideCommit.Status);

	TestTrue(TEXT("Warm load finds Passed entry"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileA));
	TestEqual(TEXT("Warm status is Passed"), Loaded.Status, ERHIHardwareProbeStatus::Passed);
	TestTrue(TEXT("Warm AsyncCompute enabled"), Loaded.bAsyncComputeBeneficial);
	TestTrue(TEXT("Warm ParallelRecording enabled"), Loaded.bParallelRecordingBeneficial);
	TestTrue(TEXT("Warm HostImageCopyVerified preserved"), Loaded.bHostImageCopyVerified);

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
	TestFalse(TEXT("FailedDriverCrash disables HostImageCopyVerified"), Loaded.bHostImageCopyVerified);

	// 5. Device A's cache remains untouched by Device B's crash (separate per-fingerprint files)
	TestTrue(TEXT("Device A remains Passed independently"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileA));
	TestEqual(TEXT("Device A status preserved"), Loaded.Status, ERHIHardwareProbeStatus::Passed);

	// 6. SchemaVersion 2 -> 3 migration preserves FailedDriverCrash & stale InProgress sentinels and forces HostImageCopyVerified=false on Passed
	const FString FileV2Crash = FPaths::Combine(TestDir, TEXT("DeviceV2Crash.ini"));
	const FString FileV2Pass = FPaths::Combine(TestDir, TEXT("DeviceV2Pass.ini"));
	const FString FileV2InProgress = FPaths::Combine(TestDir, TEXT("DeviceV2InProgress.ini"));
	const FString V2CrashIni = FString::Printf(TEXT("SchemaVersion=2\nStatus=FailedDriverCrash\nFingerprint=%s\nNumCores=6\n"), *FingerprintB);
	const FString V2PassIni = FString::Printf(TEXT("SchemaVersion=2\nStatus=Passed\nFingerprint=%s\nNumCores=8\nAsyncProbeExecuted=1\nAsyncSerialMs=2.0\nAsyncConcurrentMs=1.4\n"), *FingerprintA);
	const FString V2InProgressIni = FString::Printf(TEXT("SchemaVersion=2\nStatus=InProgress\nFingerprint=%s\nNumCores=6\n"), *FingerprintB);
	TestTrue(TEXT("Write v2 crash cache"), FFileHelper::SaveStringToFile(V2CrashIni, *FileV2Crash, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestTrue(TEXT("Write v2 pass cache"), FFileHelper::SaveStringToFile(V2PassIni, *FileV2Pass, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestTrue(TEXT("Write v2 in-progress sentinel"), FFileHelper::SaveStringToFile(V2InProgressIni, *FileV2InProgress, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestTrue(TEXT("Load migrates v2 crash cache"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintB, Loaded, FileV2Crash));
	TestEqual(TEXT("Migrated v2 crash remains FailedDriverCrash"), Loaded.Status, ERHIHardwareProbeStatus::FailedDriverCrash);
	TestFalse(TEXT("Migrated v2 crash keeps HostImageCopyVerified=false"), Loaded.bHostImageCopyVerified);
	TestTrue(TEXT("Load migrates v2 pass cache"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileV2Pass));
	TestEqual(TEXT("Migrated v2 pass remains Passed"), Loaded.Status, ERHIHardwareProbeStatus::Passed);
	TestFalse(TEXT("Migrated v2 pass requires fresh HostImageCopy verification"), Loaded.bHostImageCopyVerified);
	TestTrue(TEXT("Load migrates v2 InProgress sentinel to FailedDriverCrash"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintB, Loaded, FileV2InProgress));
	TestEqual(TEXT("Migrated v2 InProgress demoted to FailedDriverCrash"), Loaded.Status, ERHIHardwareProbeStatus::FailedDriverCrash);
	TestFalse(TEXT("Migrated v2 InProgress keeps HostImageCopyVerified=false"), Loaded.bHostImageCopyVerified);
	FRHIHardwareProbeCache::ResetCache(FileV2Crash);
	FRHIHardwareProbeCache::ResetCache(FileV2Pass);
	FRHIHardwareProbeCache::ResetCache(FileV2InProgress);

	// 7. Simultaneous live default + override-file sentinel isolation across ResetCache() inside isolated cache root
	const FString FileIso = FPaths::Combine(IsolatedDefaultDir, TEXT("Subdir"), TEXT("DeviceIso.ini"));
	const FString DefaultIsoFingerprint = FRHIHardwareProbeCache::BuildCanonicalFingerprint(
		TEXT("Null"), TEXT("UnitTestIsoGPU"), 0x1234, 0x5678, TEXT("0"), TEXT("TestOS"), 0, 4);
	FRHIHardwareProbeCache::ResetCache(FileIso);
	TestTrue(TEXT("Arm default sentinel in isolated root"), FRHIHardwareProbeCache::BeginDeviceInitSentinel(DefaultIsoFingerprint));
	FString DefaultSentinelText;
	const FString DefaultIsoPath = FRHIHardwareProbeCache::GetCacheFilePathForFingerprint(DefaultIsoFingerprint);
	TestTrue(TEXT("Read default sentinel text"), FFileHelper::LoadFileToString(DefaultSentinelText, *DefaultIsoPath));
	TestTrue(TEXT("Arm override-file sentinel under isolated subdir"), FRHIHardwareProbeCache::BeginDeviceInitSentinel(FingerprintA, FileIso));
	FRHIHardwareProbeCache::ResetCache();
	TestFalse(TEXT("Override-file sentinel stays live after default ResetCache()"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileIso));
	TestFalse(TEXT("Default sentinel file was removed by default ResetCache()"), IFileManager::Get().FileExists(*DefaultIsoPath));
	// Rewrite stale InProgress at default path: since ResetCache() cleared the default live sentinel key, LoadForFingerprint must demote it to FailedDriverCrash.
	TestTrue(TEXT("Rewrite stale default InProgress after ResetCache()"), FFileHelper::SaveStringToFile(DefaultSentinelText, *DefaultIsoPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestTrue(TEXT("Cleared default sentinel key now demotes stale file to FailedDriverCrash"), FRHIHardwareProbeCache::LoadForFingerprint(DefaultIsoFingerprint, Loaded));
	TestEqual(TEXT("Demoted default sentinel status is FailedDriverCrash"), Loaded.Status, ERHIHardwareProbeStatus::FailedDriverCrash);
	FRHIHardwareProbeCache::ResetCache();
	FRHIHardwareProbeCache::EndDeviceInitSentinel(FingerprintA, FileIso);
	FRHIHardwareProbeCache::ResetCache(FileIso);

	// 8. Same-path failed CommitResult preserves live sentinel key; subsequent successful CommitResult clears it cleanly
	const FString FileFailCommit = FPaths::Combine(TestDir, TEXT("DeviceFailCommit.ini"));
	FRHIHardwareProbeCache::ResetCache(FileFailCommit);
	TestTrue(TEXT("Arm sentinel before same-path failed-commit test"), FRHIHardwareProbeCache::BeginDeviceInitSentinel(FingerprintA, FileFailCommit));
	FString SavedSentinelText;
	TestTrue(TEXT("Read armed sentinel text"), FFileHelper::LoadFileToString(SavedSentinelText, *FileFailCommit));
	// Replace the exact sentinel file path with a directory so CommitResult fails atomically on the SAME path.
	TestTrue(TEXT("Remove armed sentinel file to inject same-path directory collision"), IFileManager::Get().Delete(*FileFailCommit, false, true, true));
	TestTrue(TEXT("Create blocking directory at exact sentinel path"), IFileManager::Get().MakeDirectory(*FileFailCommit, true));
	TestFalse(TEXT("CommitResult fails cleanly on same-path directory collision"), FRHIHardwareProbeCache::CommitResult(PassedResult, FileFailCommit));
	// Remove blocking directory and restore original InProgress file: if CommitResult erroneously removed the live sentinel key,
	// LoadForFingerprint would demote this file to FailedDriverCrash (returning true) instead of treating it as live (returning false).
	TestTrue(TEXT("Remove blocking directory"), IFileManager::Get().DeleteDirectory(*FileFailCommit, false, true));
	TestTrue(TEXT("Restore armed InProgress sentinel file"), FFileHelper::SaveStringToFile(SavedSentinelText, *FileFailCommit, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestFalse(TEXT("Live sentinel remains active (not demoted) after same-path failed CommitResult"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileFailCommit));
	// Now verify successful CommitResult persists Passed and evicts the live sentinel key cleanly.
	TestTrue(TEXT("Subsequent successful CommitResult persists Passed"), FRHIHardwareProbeCache::CommitResult(PassedResult, FileFailCommit));
	TestTrue(TEXT("Committed result loads as Passed"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileFailCommit));
	TestEqual(TEXT("Committed result status is Passed"), Loaded.Status, ERHIHardwareProbeStatus::Passed);
	// Restore stale InProgress after key eviction -> must now be detected as FailedDriverCrash (confirming eviction happened on success).
	TestTrue(TEXT("Write stale InProgress after live sentinel eviction"), FFileHelper::SaveStringToFile(SavedSentinelText, *FileFailCommit, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	TestTrue(TEXT("Stale InProgress after eviction demotes to FailedDriverCrash"), FRHIHardwareProbeCache::LoadForFingerprint(FingerprintA, Loaded, FileFailCommit));
	TestEqual(TEXT("Demoted status is FailedDriverCrash"), Loaded.Status, ERHIHardwareProbeStatus::FailedDriverCrash);
	FRHIHardwareProbeCache::ResetCache(FileFailCommit);

	// Cleanup test files
	FRHIHardwareProbeCache::ResetCache(FileA);
	FRHIHardwareProbeCache::ResetCache(FileB);
	IFileManager::Get().DeleteDirectory(*TestDir, false, true);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
