// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Performance/HardwareCapabilityProbe.h"

#include "Async/ParallelFor.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "DynamicRHI.h"
#include "Engine/Engine.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "IXRTrackingSystem.h"
#include "Logging/LogMacros.h"
#include "Misc/AgentMode.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "RHI.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderCompilerCore.h"
#include "ShaderParameterStruct.h"

DEFINE_LOG_CATEGORY_STATIC(LogHardwareProbe, Log, All);

namespace
{
	class FHardwareProbeAluCS : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FHardwareProbeAluCS);
		SHADER_USE_PARAMETER_STRUCT(FHardwareProbeAluCS, FGlobalShader);

		static constexpr uint32 ThreadGroupSize = 64;

		class FUseFP16 : SHADER_PERMUTATION_BOOL("PROBE_USE_FP16");
		using FPermutationDomain = TShaderPermutationDomain<FUseFP16>;

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(uint32, NumElements)
			SHADER_PARAMETER(uint32, NumIterations)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, OutResults)
		END_SHADER_PARAMETER_STRUCT()

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			if (!IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5))
			{
				return false;
			}

			FPermutationDomain Domain(Parameters.PermutationId);
			if (Domain.Get<FUseFP16>())
			{
				return FDataDrivenShaderPlatformInfo::GetSupportsRealTypes(Parameters.Platform) == ERHIFeatureSupport::RuntimeGuaranteed;
			}
			return true;
		}

		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
		{
			FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
			FPermutationDomain Domain(Parameters.PermutationId);
			if (Domain.Get<FUseFP16>())
			{
				OutEnvironment.CompilerFlags.Add(CFLAG_AllowRealTypes);
			}
		}
	};

	/** Memory/bandwidth-heavy compute shader paired against ALU-bound work to measure genuine dual-queue overlap. */
	class FHardwareProbeMemCS : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FHardwareProbeMemCS);
		SHADER_USE_PARAMETER_STRUCT(FHardwareProbeMemCS, FGlobalShader);

		static constexpr uint32 ThreadGroupSize = 64;

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(uint32, NumElements)
			SHADER_PARAMETER(uint32, NumIterations)
			SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, InDependency)
			SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, OutResults)
		END_SHADER_PARAMETER_STRUCT()

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
		}
	};

	IMPLEMENT_GLOBAL_SHADER(FHardwareProbeAluCS, "/Engine/Private/HardwareCapabilityProbe.usf", "HardwareProbeAluCS", SF_Compute);
	IMPLEMENT_GLOBAL_SHADER(FHardwareProbeMemCS, "/Engine/Private/HardwareCapabilityProbe.usf", "HardwareProbeMemCS", SF_Compute);

	static float ComputeMedian(TArray<float>& Samples)
	{
		if (Samples.IsEmpty())
		{
			return 0.0f;
		}
		Samples.Sort();
		const int32 Mid = Samples.Num() / 2;
		return (Samples.Num() & 1) ? Samples[Mid] : 0.5f * (Samples[Mid - 1] + Samples[Mid]);
	}

	static FAutoConsoleCommand CmdDumpHardwareProbeStatus(
		TEXT("r.HardwareProbe.DumpStatus"),
		TEXT("Logs the current per-(GPU, Driver, OS) hardware capability probe verdict and measured metrics."),
		FConsoleCommandDelegate::CreateLambda([]()
		{
			const FRHIHardwareProbeResult R = FHardwareCapabilityProbe::Get().GetResult();
			UE_LOG(LogHardwareProbe, Display,
				TEXT("HardwareProbe: Status=%s Fingerprint=[%s] AsyncCompute=%d (exec=%d overlap=%.1f%% serial=%.2fms conc=%.2fms) ParallelRecord=%d (%.2fx, 1T=%.2fms MT=%.2fms) FP16Telemetry=%d (%.2fx, fp32=%.2fms fp16=%.2fms maxErr=%.5f) ProbeMs=%.1f"),
				FRHIHardwareProbeCache::LexToString(R.Status),
				*R.Fingerprint,
				R.bAsyncComputeBeneficial ? 1 : 0, R.bAsyncProbeExecuted ? 1 : 0, R.AsyncOverlapSpeedupPct, R.AsyncSerialMs, R.AsyncConcurrentMs,
				R.bParallelRecordingBeneficial ? 1 : 0, R.ParallelRecordSpeedup, R.SingleThreadRecordMs, R.ParallelRecordMs,
				R.bFP16RealTypesVerified ? 1 : 0, R.FP16SpeedupRatio, R.FP32AluMs, R.FP16AluMs, R.FP16MaxAbsError,
				R.TotalProbeDurationMs);
		}));

	static FAutoConsoleCommand CmdRunHardwareProbeNow(
		TEXT("r.HardwareProbe.RunNow"),
		TEXT("Forces an immediate GPU/driver hardware capability micro-probe and persists results to Saved/Config/HardwareProbeCache_<Hash>.ini."),
		FConsoleCommandDelegate::CreateLambda([]()
		{
			FHardwareCapabilityProbe::Get().RunProbeNow(/*bIgnoreCache=*/true);
		}));

	static FAutoConsoleCommand CmdResetHardwareProbeCache(
		TEXT("r.HardwareProbe.ResetCache"),
		TEXT("Clears persisted HardwareProbeCache*.ini files so the next launch re-calibrates."),
		FConsoleCommandDelegate::CreateLambda([]()
		{
			FRHIHardwareProbeCache::ResetCache();
			UE_LOG(LogHardwareProbe, Display, TEXT("HardwareProbe: Cleared cached fingerprint(s); next launch will re-probe."));
		}));
} // namespace

FHardwareCapabilityProbe& FHardwareCapabilityProbe::Get()
{
	static FHardwareCapabilityProbe Instance;
	return Instance;
}

FString FHardwareCapabilityProbe::GetCurrentDeviceFingerprint()
{
	// Always prefer the canonical fingerprint published by the active RHI backend during Init()
	// so RHI init and Engine probe keys are guaranteed byte-identical across Mac/iOS/Android/Linux/Windows.
	const FString Canonical = FRHIHardwareProbeCache::GetCanonicalFingerprint();
	if (!Canonical.IsEmpty())
	{
		return Canonical;
	}

	const TCHAR* RhiName = GDynamicRHI ? GDynamicRHI->GetName() : TEXT("NoRHI");
	return FRHIHardwareProbeCache::BuildCanonicalFingerprint(
		RhiName,
		GRHIAdapterName,
		GRHIVendorId,
		GRHIDeviceId,
		GRHIAdapterInternalDriverVersion.IsEmpty() ? TEXT("0") : GRHIAdapterInternalDriverVersion,
		FPlatformMisc::GetOSVersion(),
		static_cast<int32>(GMaxRHIShaderPlatform),
		FPlatformMisc::NumberOfCores());
}

bool FHardwareCapabilityProbe::CanSafelyExecuteGpuProbe() const
{
	return FApp::CanEverRender()
		&& !GUsingNullRHI
		&& GDynamicRHI != nullptr
		&& GIsRHIInitialized
		&& IsFeatureLevelSupported(GMaxRHIShaderPlatform, ERHIFeatureLevel::SM5);
}

bool FHardwareCapabilityProbe::ShouldAutoRunProbe() const
{
	if (!FRHIHardwareProbeCache::ShouldAutoProbeEarly())
	{
		return false;
	}
	if (UE::AgentMode::IsAgentEditorEnabled())
	{
		return false;
	}
	if (GEngine && GEngine->XRSystem.IsValid())
	{
		// XR headsets manage their own tuned multi-view/compositor profile
		return false;
	}
	return CanSafelyExecuteGpuProbe();
}

bool FHardwareCapabilityProbe::IsRDGAsyncComputeActuallyActive() const
{
	// Mirror RenderGraphPrivate.h::IsAsyncComputeSupported() exactly so we never benchmark
	// or report async compute when RDG silently folds AsyncCompute passes back onto Graphics.
	if (!GSupportsEfficientAsyncCompute || !GRHISupportsSeparateDepthStencilCopyAccess)
	{
		return false;
	}

	IConsoleVariable* ImmediateModeVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RDG.ImmediateMode"));
	if (ImmediateModeVar && ImmediateModeVar->GetInt() != 0)
	{
		return false;
	}

	IConsoleVariable* RDGAsyncVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RDG.AsyncCompute"));
	if (!RDGAsyncVar || RDGAsyncVar->GetInt() <= 0)
	{
		return false;
	}

	IConsoleVariable* MergeRenderPassesVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RDG.MergeRenderPasses"));
	IConsoleVariable* DebugFlushVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RDG.Debug.FlushGPU"));
	const bool bMergeEnabled =
		(!MergeRenderPassesVar || MergeRenderPassesVar->GetInt() != 0)
		&& (!DebugFlushVar || DebugFlushVar->GetInt() == 0)
		&& FDataDrivenShaderPlatformInfo::IsValid(GMaxRHIShaderPlatform)
		&& (RHIHasTiledGPU(GMaxRHIShaderPlatform) || IsMetalMobileSM6Platform(GMaxRHIShaderPlatform));

	return !bMergeEnabled;
}

void FHardwareCapabilityProbe::InitAndRunIfNeeded()
{
	if (bInitialized)
	{
		return;
	}
	bInitialized = true;

	if (!FApp::CanEverRender() || GUsingNullRHI || !GDynamicRHI || !GIsRHIInitialized)
	{
		return;
	}

	const FString Fingerprint = GetCurrentDeviceFingerprint();
	FRHIHardwareProbeResult Cached;
	if (FRHIHardwareProbeCache::LoadForFingerprint(Fingerprint, Cached))
	{
		FRHIHardwareProbeCache::SetActiveSessionResult(Cached);
		const bool bHasEngineBenchmarkData = Cached.bParallelProbeExecuted || Cached.bAsyncProbeExecuted || Cached.bFP16ProbeExecuted;
		UE_LOG(LogHardwareProbe, Log,
			TEXT("HardwareProbe: Cache hit [%s] Status=%s AsyncCompute=%d (exec=%d %.1f%%) ParallelRecord=%d (%.2fx) FP16Telemetry=%d (%.2fx) HostImageCopy=%d"),
			*Fingerprint,
			FRHIHardwareProbeCache::LexToString(Cached.Status),
			Cached.bAsyncComputeBeneficial ? 1 : 0, Cached.bAsyncProbeExecuted ? 1 : 0, Cached.AsyncOverlapSpeedupPct,
			Cached.bParallelRecordingBeneficial ? 1 : 0, Cached.ParallelRecordSpeedup,
			Cached.bFP16RealTypesVerified ? 1 : 0, Cached.FP16SpeedupRatio,
			Cached.bHostImageCopyVerified ? 1 : 0);
		// If the cache entry only captured early device-init verification (e.g. Vulkan host-image-copy)
		// and this session can run the full engine benchmark suite, continue on to populate full metrics.
		const bool bNeedsInitialEngineBenchmark = (Cached.Status == ERHIHardwareProbeStatus::Passed) && !bHasEngineBenchmarkData;
		if (!bNeedsInitialEngineBenchmark && !FParse::Param(FCommandLine::Get(), TEXT("RunHardwareProbe")))
		{
			return;
		}
	}

	if (ShouldAutoRunProbe())
	{
		RunProbeNow(/*bIgnoreCache=*/true);
	}
}

FRHIHardwareProbeResult FHardwareCapabilityProbe::GetResult() const
{
	return FRHIHardwareProbeCache::GetActiveSessionResult();
}

void FHardwareCapabilityProbe::RunParallelRecordingProbe(FRHIHardwareProbeResult& InOutResult) const
{
	// Synthetic UE ParallelFor task-pool scaling workload (8 buckets x 512 items) modeled after
	// parallel scene/mesh-draw task preparation. Detects big.LITTLE thread-migration/straggler stalls.
	constexpr int32 NumBuckets = 8;
	constexpr int32 ItemsPerBucket = 512;
	constexpr int32 InnerRounds = 64;
	constexpr int32 WarmupRuns = 1;
	constexpr int32 TimedRuns = 5;

	TArray<uint64> BucketChecksums;
	BucketChecksums.SetNumZeroed(NumBuckets);

	auto ExecuteBucket = [&BucketChecksums](int32 BucketIdx)
	{
		uint64 Hash = 0x9E3779B97F4A7C15ULL ^ static_cast<uint64>(BucketIdx * 1315423911u);
		float StateAcc = static_cast<float>(BucketIdx + 1) * 0.125f;
		for (int32 Item = 0; Item < ItemsPerBucket; ++Item)
		{
			uint64 SortKey = (static_cast<uint64>(BucketIdx) << 32) | static_cast<uint64>(Item);
			for (int32 R = 0; R < InnerRounds; ++R)
			{
				SortKey ^= (SortKey << 13);
				SortKey ^= (SortKey >> 7);
				SortKey ^= (SortKey << 17);
				StateAcc = StateAcc * 0.99991f + static_cast<float>((SortKey & 255ULL)) * 0.0001f;
			}
			Hash ^= SortKey + 0x9E3779B97F4A7C15ULL + (Hash << 6) + (Hash >> 2);
		}
		BucketChecksums[BucketIdx] = Hash ^ static_cast<uint64>(FMath::RoundToInt(StateAcc * 1024.0f));
	};

	TArray<float> SingleSamples;
	TArray<float> ParallelSamples;
	SingleSamples.Reserve(TimedRuns);
	ParallelSamples.Reserve(TimedRuns);

	for (int32 Run = 0; Run < WarmupRuns + TimedRuns; ++Run)
	{
		const double T0 = FPlatformTime::Seconds();
		for (int32 b = 0; b < NumBuckets; ++b)
		{
			ExecuteBucket(b);
		}
		const double T1 = FPlatformTime::Seconds();

		const double P0 = FPlatformTime::Seconds();
		ParallelFor(NumBuckets, ExecuteBucket, EParallelForFlags::None);
		const double P1 = FPlatformTime::Seconds();

		if (Run >= WarmupRuns)
		{
			SingleSamples.Add(static_cast<float>((T1 - T0) * 1000.0));
			ParallelSamples.Add(static_cast<float>((P1 - P0) * 1000.0));
		}
	}

	InOutResult.bParallelProbeExecuted = true;
	InOutResult.SingleThreadRecordMs = ComputeMedian(SingleSamples);
	InOutResult.ParallelRecordMs = ComputeMedian(ParallelSamples);
}

void FHardwareCapabilityProbe::RunGpuAsyncAndFP16Probe(FRHIHardwareProbeResult& InOutResult) const
{
	if (!CanSafelyExecuteGpuProbe())
	{
		return;
	}

	const bool bCanTestFP16 =
		(FDataDrivenShaderPlatformInfo::GetSupportsRealTypes(GMaxRHIShaderPlatform) == ERHIFeatureSupport::RuntimeGuaranteed);
	const bool bCanTestAsyncCompute = IsRDGAsyncComputeActuallyActive();

	if (!bCanTestAsyncCompute && GSupportsEfficientAsyncCompute)
	{
		UE_LOG(LogHardwareProbe, Log,
			TEXT("HardwareProbe: Skipping RDG AsyncCompute probe because RDG render-pass merging (r.RDG.MergeRenderPasses=1 on TBDR) or r.RDG.AsyncCompute disables dual-queue execution."));
	}

	FlushRenderingCommands();

	ENQUEUE_RENDER_COMMAND(RunHardwareCapabilityGpuProbe)(
		[&InOutResult, bCanTestFP16, bCanTestAsyncCompute](FRHICommandListImmediate& RHICmdList)
		{
			FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
			if (!GlobalShaderMap)
			{
				return;
			}

			// Guard against empty global shader maps (e.g. NullRHI / stripped shader cook) before constructing TShaderMapRef
			FHardwareProbeAluCS::FPermutationDomain FP32Domain;
			FP32Domain.Set<FHardwareProbeAluCS::FUseFP16>(false);
			if (!GlobalShaderMap->HasShader(&FHardwareProbeAluCS::GetStaticType(), FP32Domain.ToDimensionValueId()))
			{
				UE_LOG(LogHardwareProbe, Verbose, TEXT("HardwareProbe: FHardwareProbeAluCS (FP32) not present in GlobalShaderMap; skipping GPU probe."));
				return;
			}

			constexpr uint32 NumElements = 65536; // 1024 threadgroups x 64 threads
			constexpr uint32 NumIterations = 192;
			constexpr uint32 BatchDispatches = 4; // Amortizes CPU submit/sync overhead cleanly
			constexpr uint32 ReadbackElems = NumElements;
			constexpr uint32 ReadbackBytes = ReadbackElems * sizeof(float);
			constexpr uint32 StridedSampleCount = 64;
			constexpr int32 WarmupIters = 1;
			constexpr int32 TimedIters = 3;

			TShaderMapRef<FHardwareProbeAluCS> FP32Shader(GlobalShaderMap, FP32Domain);
			const FIntVector GroupCount(FMath::DivideAndRoundUp(NumElements, FHardwareProbeAluCS::ThreadGroupSize), 1, 1);

			auto DispatchAluBatch = [&](TShaderMapRef<FHardwareProbeAluCS>& Shader, FRHIGPUBufferReadback* Readback) -> float
			{
				const double StartSec = FPlatformTime::Seconds();
				FRDGBuilder GraphBuilder(RHICmdList);
				FRDGBufferRef OutBuf = GraphBuilder.CreateBuffer(
					FRDGBufferDesc::CreateStructuredDesc(sizeof(float), NumElements),
					TEXT("HardwareProbe.Out"));

				for (uint32 Rep = 0; Rep < BatchDispatches; ++Rep)
				{
					auto* Params = GraphBuilder.AllocParameters<FHardwareProbeAluCS::FParameters>();
					Params->NumElements = NumElements;
					Params->NumIterations = NumIterations;
					Params->OutResults = GraphBuilder.CreateUAV(OutBuf);

					FComputeShaderUtils::AddPass(
						GraphBuilder,
						RDG_EVENT_NAME("HardwareProbe.Alu"),
						ERDGPassFlags::Compute | ERDGPassFlags::NeverCull,
						Shader,
						Params,
						GroupCount);
				}

				if (Readback)
				{
					AddEnqueueCopyPass(GraphBuilder, Readback, OutBuf, ReadbackBytes);
				}

				GraphBuilder.Execute();
				RHICmdList.SubmitAndBlockUntilGPUIdle();
				return static_cast<float>((FPlatformTime::Seconds() - StartSec) * 1000.0);
			};

			// 1. FP32 ALU baseline + strided finite reference verification
			TArray<float> FP32Samples;
			FP32Samples.Reserve(TimedIters);
			FRHIGPUBufferReadback FP32Readback(TEXT("HardwareProbe.FP32Readback"));
			for (int32 i = 0; i < WarmupIters + TimedIters; ++i)
			{
				const float Ms = DispatchAluBatch(FP32Shader, (i == WarmupIters + TimedIters - 1) ? &FP32Readback : nullptr);
				if (i >= WarmupIters)
				{
					FP32Samples.Add(Ms);
				}
			}
			InOutResult.FP32AluMs = ComputeMedian(FP32Samples);

			bool bFP32ReferenceValid = false;
			TArray<float> FP32StridedRef;
			FP32StridedRef.SetNumZeroed(StridedSampleCount);
			if (const float* Mapped = static_cast<const float*>(FP32Readback.Lock(ReadbackBytes)))
			{
				bFP32ReferenceValid = true;
				for (uint32 s = 0; s < StridedSampleCount; ++s)
				{
					const uint32 Idx = (s * (ReadbackElems / StridedSampleCount)) % ReadbackElems;
					const float Val = Mapped[Idx];
					if (!FMath::IsFinite(Val))
					{
						bFP32ReferenceValid = false;
						break;
					}
					FP32StridedRef[s] = Val;
				}
				FP32Readback.Unlock();
			}

			// 2. Native FP16 ALU telemetry (finiteness, strided accuracy vs FP32, relative throughput)
			FHardwareProbeAluCS::FPermutationDomain FP16Domain;
			FP16Domain.Set<FHardwareProbeAluCS::FUseFP16>(true);
			if (bCanTestFP16 && bFP32ReferenceValid
				&& GlobalShaderMap->HasShader(&FHardwareProbeAluCS::GetStaticType(), FP16Domain.ToDimensionValueId()))
			{
				TShaderMapRef<FHardwareProbeAluCS> FP16Shader(GlobalShaderMap, FP16Domain);
				TArray<float> FP16Samples;
				FP16Samples.Reserve(TimedIters);
				FRHIGPUBufferReadback FP16Readback(TEXT("HardwareProbe.FP16Readback"));
				for (int32 i = 0; i < WarmupIters + TimedIters; ++i)
				{
					const float Ms = DispatchAluBatch(FP16Shader, (i == WarmupIters + TimedIters - 1) ? &FP16Readback : nullptr);
					if (i >= WarmupIters)
					{
						FP16Samples.Add(Ms);
					}
				}
				InOutResult.bFP16ProbeExecuted = true;
				InOutResult.FP16AluMs = ComputeMedian(FP16Samples);

				bool bAllFinite = false;
				float MaxAbsErr = 0.0f;
				if (const float* Mapped = static_cast<const float*>(FP16Readback.Lock(ReadbackBytes)))
				{
					bAllFinite = true;
					for (uint32 s = 0; s < StridedSampleCount; ++s)
					{
						const uint32 Idx = (s * (ReadbackElems / StridedSampleCount)) % ReadbackElems;
						const float V = Mapped[Idx];
						if (!FMath::IsFinite(V))
						{
							bAllFinite = false;
						}
						else
						{
							MaxAbsErr = FMath::Max(MaxAbsErr, FMath::Abs(V - FP32StridedRef[s]));
						}
					}
					FP16Readback.Unlock();
				}
				InOutResult.bFP16Finite = bAllFinite;
				InOutResult.FP16MaxAbsError = MaxAbsErr;
			}

			// 3. Matched single-submit Dual-Queue Async Compute overlap probe
			// Both the serial baseline and concurrent candidate execute the EXACT same number of
			// RDG passes (BatchDispatches pairs of MemCS + AluCS) inside ONE FRDGBuilder and ONE
			// SubmitAndBlockUntilGPUIdle(), so CPU/submission overhead cancels identically (0% overlap
			// on any serialized single-queue GPU — zero false positive bias).
			// Never mutates GSupportsEfficientAsyncCompute live.
			if (bCanTestAsyncCompute && GlobalShaderMap->HasShader(&FHardwareProbeMemCS::GetStaticType(), 0))
			{
				TShaderMapRef<FHardwareProbeMemCS> MemShader(GlobalShaderMap);

				auto RunMatchedPairGraph = [&](bool bUseAsyncQueue) -> float
				{
					const double StartSec = FPlatformTime::Seconds();
					FRDGBuilder GraphBuilder(RHICmdList);
					FRDGBufferRef AluBuf = GraphBuilder.CreateBuffer(
						FRDGBufferDesc::CreateStructuredDesc(sizeof(float), NumElements), TEXT("HardwareProbe.OverlapAlu"));
					FRDGBufferRef MemBuf = GraphBuilder.CreateBuffer(
						FRDGBufferDesc::CreateStructuredDesc(sizeof(float), NumElements), TEXT("HardwareProbe.OverlapMem"));
					FRDGBufferRef DummyDepBuf = GraphBuilder.CreateBuffer(
						FRDGBufferDesc::CreateStructuredDesc(sizeof(float), 64), TEXT("HardwareProbe.DummyDep"));
					AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(DummyDepBuf), 0u);

					for (uint32 Rep = 0; Rep < BatchDispatches; ++Rep)
					{
						auto* AluParams = GraphBuilder.AllocParameters<FHardwareProbeAluCS::FParameters>();
						AluParams->NumElements = NumElements;
						AluParams->NumIterations = NumIterations;
						AluParams->OutResults = GraphBuilder.CreateUAV(AluBuf);

						// Serial baseline feeds AluBuf as SRV into MemCS so RDG strictly serializes them on
						// the Direct queue inside ONE submit; concurrent candidate binds independent DummyDepBuf
						// and dispatches AluCS on AsyncCompute so hardware queues can genuinely overlap Mem+ALU.
						auto* MemParams = GraphBuilder.AllocParameters<FHardwareProbeMemCS::FParameters>();
						MemParams->NumElements = NumElements;
						MemParams->NumIterations = 64;
						MemParams->InDependency = GraphBuilder.CreateSRV(bUseAsyncQueue ? DummyDepBuf : AluBuf);
						MemParams->OutResults = GraphBuilder.CreateUAV(MemBuf);

						const ERDGPassFlags AluFlags = (bUseAsyncQueue ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::Compute) | ERDGPassFlags::NeverCull;
						FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("HardwareProbe.OverlapAlu"), AluFlags, FP32Shader, AluParams, GroupCount);
						FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("HardwareProbe.OverlapMem"), ERDGPassFlags::Compute | ERDGPassFlags::NeverCull, MemShader, MemParams, GroupCount);
					}

					GraphBuilder.Execute();
					RHICmdList.SubmitAndBlockUntilGPUIdle();
					return static_cast<float>((FPlatformTime::Seconds() - StartSec) * 1000.0);
				};

				TArray<float> SerialSamples;
				TArray<float> ConcSamples;
				SerialSamples.Reserve(TimedIters);
				ConcSamples.Reserve(TimedIters);

				for (int32 i = 0; i < WarmupIters + TimedIters; ++i)
				{
					// Interleave order to neutralize thermal/clock drift bias
					const float SerialMs = RunMatchedPairGraph(/*bUseAsyncQueue=*/false);
					const float ConcMs = RunMatchedPairGraph(/*bUseAsyncQueue=*/true);
					if (i >= WarmupIters)
					{
						SerialSamples.Add(SerialMs);
						ConcSamples.Add(ConcMs);
					}
				}

				InOutResult.bAsyncProbeExecuted = true;
				InOutResult.AsyncSerialMs = ComputeMedian(SerialSamples);
				InOutResult.AsyncConcurrentMs = ComputeMedian(ConcSamples);
			}
		});

	FlushRenderingCommands();
}

FRHIHardwareProbeResult FHardwareCapabilityProbe::RunProbeNow(bool bIgnoreCache)
{
	if (!FApp::CanEverRender() || GUsingNullRHI || !GDynamicRHI || !GIsRHIInitialized)
	{
		FRHIHardwareProbeResult Unsupported;
		Unsupported.Status = ERHIHardwareProbeStatus::Unsupported;
		Unsupported.Fingerprint = GetCurrentDeviceFingerprint();
		Unsupported.NumCores = FPlatformMisc::NumberOfCores();
		return Unsupported;
	}

	const FString Fingerprint = GetCurrentDeviceFingerprint();
	FRHIHardwareProbeResult PreviousValidResult;
	bool bHadPreviousValidResult = false;
	{
		FRHIHardwareProbeResult Existing;
		if (FRHIHardwareProbeCache::LoadForFingerprint(Fingerprint, Existing))
		{
			if (!bIgnoreCache)
			{
				FRHIHardwareProbeCache::SetActiveSessionResult(Existing);
				return Existing;
			}
			if (Existing.Status == ERHIHardwareProbeStatus::Passed)
			{
				PreviousValidResult = MoveTemp(Existing);
				bHadPreviousValidResult = true;
			}
		}
	}

	const double ProbeStartSec = FPlatformTime::Seconds();

	// Fail-closed: if we cannot durably arm the crash-watchdog sentinel on disk (e.g. read-only or full storage),
	// refuse to dispatch GPU probe workloads so a buggy driver can never boot-loop unprotected.
	if (!FRHIHardwareProbeCache::BeginProbe(Fingerprint))
	{
		FRHIHardwareProbeResult Aborted;
		Aborted.Status = ERHIHardwareProbeStatus::Unsupported;
		Aborted.Fingerprint = Fingerprint;
		Aborted.NumCores = FPlatformMisc::NumberOfCores();
		return Aborted;
	}

	FRHIHardwareProbeResult Result;
	Result.Fingerprint = Fingerprint;
	Result.NumCores = FPlatformMisc::NumberOfCores();
	Result.bHostImageCopyVerified = FRHIHardwareProbeCache::IsHostImageCopyDeviceVerified();

	RunParallelRecordingProbe(Result);
	if (CanSafelyExecuteGpuProbe())
	{
		RunGpuAsyncAndFP16Probe(Result);
	}

	const bool bAnyGpuProbeRan = Result.bAsyncProbeExecuted || Result.bFP16ProbeExecuted;
	Result.Status = (Result.bParallelProbeExecuted || bAnyGpuProbeRan)
		? (CanSafelyExecuteGpuProbe() ? ERHIHardwareProbeStatus::Passed : ERHIHardwareProbeStatus::Unsupported)
		: ERHIHardwareProbeStatus::Unsupported;
	Result.TotalProbeDurationMs = static_cast<float>((FPlatformTime::Seconds() - ProbeStartSec) * 1000.0);

	FRHIHardwareProbeCache::EvaluatePolicy(Result, FRHIHardwareProbeCache::ReadThresholds());
	if (!FRHIHardwareProbeCache::CommitResult(Result))
	{
		// Benchmark completed without crashing, but final cache persistence failed.
		// Restore the previous valid record if one existed, or clear the InProgress sentinel so
		// the next launch never falsely blacklists this healthy GPU as FailedDriverCrash.
		bool bRecovered = false;
		if (bHadPreviousValidResult)
		{
			bRecovered = FRHIHardwareProbeCache::CommitResult(PreviousValidResult);
		}
		if (!bRecovered)
		{
			const bool bSentinelCleared = FRHIHardwareProbeCache::ClearInProgressSentinel(Fingerprint);
			UE_LOG(LogHardwareProbe, Warning,
				TEXT("HardwareProbe: Final cache commit failed for [%s]; in-progress sentinel cleanup %s."),
				*Fingerprint,
				bSentinelCleared ? TEXT("succeeded") : TEXT("failed"));
		}
	}

	UE_LOG(LogHardwareProbe, Display,
		TEXT("HardwareProbe completed in %.1f ms [%s] Status=%s: AsyncCompute=%d (exec=%d overlap=%.1f%%) ParallelRecord=%d (%.2fx) FP16Telemetry=%d (%.2fx, maxErr=%.5f)"),
		Result.TotalProbeDurationMs,
		*Result.Fingerprint,
		FRHIHardwareProbeCache::LexToString(Result.Status),
		Result.bAsyncComputeBeneficial ? 1 : 0, Result.bAsyncProbeExecuted ? 1 : 0, Result.AsyncOverlapSpeedupPct,
		Result.bParallelRecordingBeneficial ? 1 : 0, Result.ParallelRecordSpeedup,
		Result.bFP16RealTypesVerified ? 1 : 0, Result.FP16SpeedupRatio, Result.FP16MaxAbsError);

	return Result;
}
