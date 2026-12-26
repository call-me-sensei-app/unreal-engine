// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

/** Lifecycle status of the per-(GPU, Driver, OS) hardware capability micro-probe. */
enum class ERHIHardwareProbeStatus : uint8
{
	NotRun = 0,
	InProgress = 1,
	Passed = 2,
	FailedDriverCrash = 3,
	Unsupported = 4
};

/** Tunable policy thresholds used to gate runtime RHI capabilities from measured probe metrics. */
struct RHI_API FRHIHardwareProbeThresholds
{
	/** Minimum measured dual-queue overlap savings (%) required to enable Async Compute. */
	float MinAsyncOverlapSpeedupPct = 5.0f;

	/** Minimum measured multi-thread vs single-thread speedup required to enable Parallel Recording. */
	float MinParallelRecordSpeedup = 1.15f;

	/** Minimum logical/physical core count required to enable Parallel Recording. */
	int32 MinCoresForParallelRecord = 6;

	/** Maximum acceptable absolute error between FP16 and FP32 probe reference outputs. */
	float MaxFP16AbsError = 0.05f;
};

/** Persistent per-device probe result cached across launches in Saved/Config/HardwareProbeCache_<Hash>.ini. */
struct RHI_API FRHIHardwareProbeResult
{
	static constexpr uint32 CurrentSchemaVersion = 3;

	uint32 SchemaVersion = CurrentSchemaVersion;
	ERHIHardwareProbeStatus Status = ERHIHardwareProbeStatus::NotRun;
	FString Fingerprint;
	int32 NumCores = 0;

	// Gated hardware optimization flags (strictly false unless Status == Passed and policy recomputation passes)
	bool bAsyncComputeBeneficial = false;
	bool bParallelRecordingBeneficial = false;
	bool bFP16RealTypesVerified = false; // Diagnostic hardware telemetry (does not toggle cook-time shader flags)
	bool bHostImageCopyVerified = false; // True only after vkCreateDevice succeeded with VK_EXT_host_image_copy enabled

	// Measured hardware telemetry (persisted for diagnostics & before/after impact tracking)
	bool bAsyncProbeExecuted = false;
	float AsyncSerialMs = 0.0f;
	float AsyncConcurrentMs = 0.0f;
	float AsyncOverlapSpeedupPct = 0.0f;

	bool bParallelProbeExecuted = false;
	float SingleThreadRecordMs = 0.0f;
	float ParallelRecordMs = 0.0f;
	float ParallelRecordSpeedup = 0.0f;

	bool bFP16ProbeExecuted = false;
	bool bFP16Finite = false;
	float FP32AluMs = 0.0f;
	float FP16AluMs = 0.0f;
	float FP16SpeedupRatio = 0.0f;
	float FP16MaxAbsError = 0.0f;

	float TotalProbeDurationMs = 0.0f;
};

/**
 * Crash-safe persistent cache for the first-launch GPU/driver micro-probe.
 *
 * Lives in RHI (without being included by RHI.h) so MetalRHI and VulkanRHI can query
 * cached probe verdicts during DynamicRHI::Init() before Engine initializes.
 *
 * Crash-safety protocol (fail-closed):
 *   1. Each unique (RHI, ShaderPlatform, Vendor, Device, Adapter, Driver, OS, Cores) fingerprint
 *      maps to its own persistent file so switching backends never clobbers another backend's crash history.
 *   2. Writes use PID-scoped temporary files + fsync + POSIX atomic rename (or MoveFileExW write-through),
 *      never delete-before-move.
 *   3. Device-init protection (BeginDeviceInitSentinel / EndDeviceInitSentinel) is explicitly separated
 *      from the Engine GPU micro-probe (BeginProbe / CommitResult). A successful vkCreateDevice disarms
 *      its own sentinel immediately so the same launch (or a skipped-probe exit) never self-poisons to
 *      FailedDriverCrash.
 *   4. If BeginDeviceInitSentinel() or BeginProbe() fails to persist to disk (e.g. full/read-only storage),
 *      callers fail closed and skip risky auto-probing rather than running unprotected.
 */
class RHI_API FRHIHardwareProbeCache
{
public:
	/** Builds a deterministic, unambiguous hardware/driver fingerprint string (stripping RHI _Validation suffixes). */
	static FString BuildCanonicalFingerprint(
		const TCHAR* RhiName,
		const FString& AdapterName,
		uint32 VendorId,
		uint32 DeviceId,
		const FString& DriverVersion,
		const FString& OSVersion,
		int32 ShaderPlatform,
		int32 NumCores);

	/** Legacy convenience wrapper forwarding to BuildCanonicalFingerprint. */
	static FString BuildFingerprint(
		const TCHAR* RhiName,
		const FString& AdapterName,
		const FString& DriverOrOSVersion,
		const TCHAR* ShaderPlatformName,
		int32 NumCores);

	/** Returns the per-fingerprint persistent cache path under ProjectSavedDir/Config/HardwareProbeCache_<CRC32>.ini. */
	static FString GetCacheFilePathForFingerprint(const FString& Fingerprint);

	/** Reads live policy thresholds from r.HardwareProbe.* CVars (safe during RHI init and Engine runtime). */
	static FRHIHardwareProbeThresholds ReadThresholds();

	/**
	 * Early RHI-safe eligibility predicate checked before arming any Launch-1 watchdog sentinel.
	 * Honors -NoHardwareProbe, r.HardwareProbe.Enable, Editor suppression, Commandlet/Server, and CanEverRender/NullRHI.
	 */
	static bool ShouldAutoProbeEarly();

	/** Pure deterministic policy evaluator converting raw probe measurements into feature verdicts. */
	static void EvaluatePolicy(FRHIHardwareProbeResult& InOutResult, const FRHIHardwareProbeThresholds& Thresholds);

	/**
	 * Loads cached result for Fingerprint, promoting stale previous-launch InProgress -> FailedDriverCrash
	 * and re-evaluating Passed verdicts against current Thresholds. Returns true if a matching valid entry exists.
	 */
	static bool LoadForFingerprint(
		const FString& Fingerprint,
		FRHIHardwareProbeResult& OutResult,
		const FString& OverrideFilePath = FString());

	/**
	 * Arms a temporary crash-watchdog sentinel around RHI device creation (e.g. Vulkan dual-queue vkCreateDevice).
	 * Must be paired with EndDeviceInitSentinel() as soon as device creation succeeds.
	 * Returns false if persistence failed (callers must fail closed).
	 */
	static bool BeginDeviceInitSentinel(const FString& Fingerprint, const FString& OverrideFilePath = FString());

	/** Disarms the device-init sentinel after successful device creation so same-launch reads see a clean slate. */
	static void EndDeviceInitSentinel(const FString& Fingerprint, const FString& OverrideFilePath = FString());

	/**
	 * Best-effort cleanup of an active InProgress sentinel (used when device init succeeds or when a completed
	 * benchmark fails final persistence, avoiding a false FailedDriverCrash blacklist on next launch).
	 * Returns true if no stale InProgress sentinel remains for Fingerprint.
	 */
	static bool ClearInProgressSentinel(const FString& Fingerprint, const FString& OverrideFilePath = FString());

	/** Atomically writes Status=InProgress watchdog sentinel before executing GPU probe kernels. Fail-closed on false. */
	static bool BeginProbe(const FString& Fingerprint, const FString& OverrideFilePath = FString());

	/** Atomically persists a completed probe result and updates the active session snapshot only when persistence succeeds. */
	static bool CommitResult(const FRHIHardwareProbeResult& Result, const FString& OverrideFilePath = FString());

	/** Deletes all persisted HardwareProbeCache*.ini files (or OverrideFilePath) and resets the in-memory session snapshot. */
	static void ResetCache(const FString& OverrideFilePath = FString());

	/**
	 * RAII helper for automation tests: redirects default HardwareProbeCache*.ini storage into an isolated
	 * directory and saves/restores live session state and active sentinel keys so tests never delete or
	 * modify real project probe caches or live runtime telemetry.
	 */
	struct RHI_API FScopedTestIsolation
	{
		explicit FScopedTestIsolation(const FString& InIsolatedCacheDir);
		~FScopedTestIsolation();
		FScopedTestIsolation(const FScopedTestIsolation&) = delete;
		FScopedTestIsolation& operator=(const FScopedTestIsolation&) = delete;

	private:
		FRHIHardwareProbeResult SavedActiveResult;
		FString SavedCanonicalFingerprint;
		FString SavedCacheDirOverride;
		TSet<FString> SavedSentinelKeys;
		bool bSavedHostImageCopyVerified = false;
	};

	/** Stores/queries the canonical fingerprint published by the active RHI backend during initialization. */
	static void SetCanonicalFingerprint(const FString& Fingerprint);
	static FString GetCanonicalFingerprint();

	/** Stores/queries the active session's cached probe snapshot (loaded during RHI init, updated after probe). */
	static void SetActiveSessionResult(const FRHIHardwareProbeResult& Result);
	static FRHIHardwareProbeResult GetActiveSessionResult();

	/** Records whether the active RHI device successfully initialized with VK_EXT_host_image_copy enabled. */
	static void SetHostImageCopyDeviceVerified(bool bVerified);
	static bool IsHostImageCopyDeviceVerified();

	static const TCHAR* LexToString(ERHIHardwareProbeStatus Status);
};
