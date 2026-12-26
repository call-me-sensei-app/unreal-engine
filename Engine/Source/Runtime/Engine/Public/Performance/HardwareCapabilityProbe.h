// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RHIHardwareProbeCache.h"

/**
 * First-launch GPU/driver capability micro-probe runner.
 *
 * Measures three hardware characteristics once per (GPU, Driver, OS) fingerprint and persists
 * verdicts to Saved/Config/HardwareProbeCache_<Hash>.ini:
 *   1. Parallel task-pool scaling on multi-core CPUs (detects big.LITTLE stragglers vs clean scaling).
 *   2. Native FP16 (CFLAG_AllowRealTypes) ALU telemetry: numerical finiteness, error vs FP32, and speedup.
 *   3. Matched-submit GPU dual-queue Async Compute overlap (only when RDG async compute is actually
 *      active and not mutually excluded by TBDR render-pass merging).
 *
 * Crash-safe & fail-closed: BeginProbe() persists an fsynced InProgress watchdog sentinel before
 * dispatching any GPU workload. If BeginProbe() fails, the probe aborts without touching the GPU.
 * Global RHI capability flags are never mutated live mid-session; cached verdicts apply cleanly
 * on subsequent launches during DynamicRHI initialization.
 */
class ENGINE_API FHardwareCapabilityProbe
{
public:
	static FHardwareCapabilityProbe& Get();

	/** Returns the canonical device fingerprint published by the active RHI backend (or builds a fallback). */
	static FString GetCurrentDeviceFingerprint();

	/**
	 * Loads the cached probe verdict for the current device/driver, or executes the micro-probe
	 * once on standalone games when no cache entry exists yet.
	 */
	void InitAndRunIfNeeded();

	/** Forces an immediate micro-probe run (subject to unconditional rendering/NullRHI safety guards). */
	FRHIHardwareProbeResult RunProbeNow(bool bIgnoreCache = true);

	/** Returns the active session's probe verdict and measured metrics. */
	FRHIHardwareProbeResult GetResult() const;

private:
	FHardwareCapabilityProbe() = default;

	bool CanSafelyExecuteGpuProbe() const;
	bool ShouldAutoRunProbe() const;
	bool IsRDGAsyncComputeActuallyActive() const;
	void RunParallelRecordingProbe(FRHIHardwareProbeResult& InOutResult) const;
	void RunGpuAsyncAndFP16Probe(FRHIHardwareProbeResult& InOutResult) const;

	bool bInitialized = false;
};
