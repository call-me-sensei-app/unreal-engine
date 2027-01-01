// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include <spirv-tools/libspirv.hpp>
#include <spirv-tools/optimizer.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{
	constexpr uint32_t kAngeloSpirvOptVersion = 0x414E4707u; // angelo/main SPIRV-Tools 8eb6de52 (post-driver-patch Android Mode 2/3 + RegisterPressureSchedulePass, E3/volatile/alias/dominance/IEEE-754/occupancy fixes, strict symbol export isolation, debug-preserve mode)

	bool IsRpScheduleEnabled()
	{
		static const bool bEnableRpSchedule = []() -> bool {
			const char* Env = std::getenv("UE_ANGELO_SPIRV_OPT_RP_SCHEDULE");
			return !(Env && Env[0] == '0' && Env[1] == '\0');
		}();
		return bEnableRpSchedule;
	}

	const std::string& GetStatsFilePath()
	{
		static const std::string CachedPath = []() -> std::string {
			const char* Env = std::getenv("ANGELO_SPIRV_OPT_STATS_FILE");
			return (Env && Env[0]) ? std::string(Env) : std::string();
		}();
		return CachedPath;
	}

	const std::string& GetValLogFilePath()
	{
		static const std::string CachedPath = []() -> std::string {
			const char* Env = std::getenv("ANGELO_SPIRV_OPT_VAL_LOG");
			return (Env && Env[0]) ? std::string(Env) : std::string();
		}();
		return CachedPath;
	}

	bool IsStatsEnabled()
	{
		return !GetStatsFilePath().empty();
	}

	std::atomic<uint64_t> GOptimizedCount{0};
	std::atomic<uint64_t> GOptFailCount{0};
	std::atomic<uint64_t> GValFailCount{0};
	std::atomic<uint64_t> GTotalInWords{0};
	std::atomic<uint64_t> GTotalOutWords{0};
	std::atomic<uint64_t> GPendingCalls{0};

	void FlushStatsNow()
	{
		const std::string& StatsPath = GetStatsFilePath();
		if (StatsPath.empty())
		{
			return;
		}
		const uint64_t Opt = GOptimizedCount.exchange(0, std::memory_order_relaxed);
		const uint64_t OptFail = GOptFailCount.exchange(0, std::memory_order_relaxed);
		const uint64_t ValFail = GValFailCount.exchange(0, std::memory_order_relaxed);
		const uint64_t InW = GTotalInWords.exchange(0, std::memory_order_relaxed);
		const uint64_t OutW = GTotalOutWords.exchange(0, std::memory_order_relaxed);
		if (Opt == 0 && OptFail == 0 && ValFail == 0)
		{
			return;
		}
		if (FILE* F = std::fopen(StatsPath.c_str(), "a"))
		{
			std::fprintf(F, "optimized=%llu opt_fail=%llu val_fail=%llu in_words=%llu out_words=%llu\n",
				static_cast<unsigned long long>(Opt),
				static_cast<unsigned long long>(OptFail),
				static_cast<unsigned long long>(ValFail),
				static_cast<unsigned long long>(InW),
				static_cast<unsigned long long>(OutW));
			std::fclose(F);
		}
	}

	void MaybeFlushStats()
	{
		if (!IsStatsEnabled())
		{
			return;
		}
		if ((GPendingCalls.fetch_add(1, std::memory_order_relaxed) & 31u) == 31u)
		{
			FlushStatsNow();
		}
	}

	struct FStatsDumper
	{
		~FStatsDumper()
		{
			FlushStatsNow();
		}
	};

	FStatsDumper GStatsDumper;

	spv_target_env ResolveTargetEnv(int TargetEnv, const uint32_t* InWords, size_t InWordCount)
	{
		const uint32_t SpvVersion = (InWordCount >= 2) ? InWords[1] : 0x00010300u;
		if (TargetEnv == 3)
		{
			if (SpvVersion >= 0x00010600u)
			{
				return SPV_ENV_UNIVERSAL_1_6;
			}
			return SPV_ENV_UNIVERSAL_1_5;
		}
		if (TargetEnv == 2 || SpvVersion >= 0x00010600u)
		{
			return SPV_ENV_VULKAN_1_3;
		}
		if (TargetEnv == 1 || SpvVersion >= 0x00010500u)
		{
			return SPV_ENV_VULKAN_1_2;
		}
		if (SpvVersion >= 0x00010400u)
		{
			return SPV_ENV_VULKAN_1_1_SPIRV_1_4;
		}
		return SPV_ENV_VULKAN_1_1;
	}
}

extern "C"
{
	__attribute__((visibility("default")))
	uint32_t AngeloSpirvOpt_GetVersion()
	{
		return IsRpScheduleEnabled() ? kAngeloSpirvOptVersion : (kAngeloSpirvOptVersion ^ 0x00010000u);
	}

	__attribute__((visibility("default")))
	int AngeloSpirvOpt_Optimize(
		const uint32_t* InWords,
		size_t InWordCount,
		uint32_t** OutWords,
		size_t* OutWordCount,
		int TargetEnv,
		int Mode,
		int bPreserveInterface,
		int bValidate)
	{
		if (!InWords || InWordCount < 5 || !OutWords || !OutWordCount)
		{
			return -1;
		}
		*OutWords = nullptr;
		*OutWordCount = 0;

		const spv_target_env Env = ResolveTargetEnv(TargetEnv, InWords, InWordCount);
		spvtools::Optimizer Optimizer(Env);
		Optimizer.SetMessageConsumer([](spv_message_level_t, const char*, const spv_position_t&, const char*) {});

		if (Mode == 2 || Mode == 3)
		{
			// Safe post-driver-patch mobile GPU + IEEE-strict size/algebraic passes designed to run AFTER
			// Epic's -O and --android-driver-patch (preserves Epic's RemoveDuplicates(true), EliminateDeadMembers,
			// CFGCleanup, and avoids CFG mutations or passes like ShaderCleanupPass::NarrowDeadVectorLanes
			// that could re-introduce vec4->vec3 OpVectorShuffle or CFG rewrites after --android-driver-patch).
			// RegisterPressureSchedulePass emits zero new instructions, preserves CFG/Dominator/Loop/StructuredCFG,
			// and lowers cross-block & intra-block register pressure cleanly ahead of RegisterPressureSchedulingPass.
			// Mode 3 is identical to Mode 2 except debug instructions (OpName/OpLine) are preserved.
			if (Mode == 2)
			{
				Optimizer.RegisterPass(spvtools::CreateStripDebugInfoPass());
			}
			Optimizer.RegisterPass(spvtools::CreateStripNonSemanticInfoPass());
			Optimizer.RegisterPass(spvtools::CreateLocalImageRedundancyEliminationPass());
			if (!Optimizer.RegisterPassFromFlag("--late-shader"))
			{
				return -3;
			}
			Optimizer.RegisterPass(spvtools::CreateStrengthReductionPass());
			Optimizer.RegisterPass(spvtools::CreateCombineAccessChainsPass());
			Optimizer.RegisterPass(spvtools::CreateInsertExtractElimPass());
			Optimizer.RegisterPass(spvtools::CreateDeadInsertElimPass());
			Optimizer.RegisterPass(spvtools::CreateVectorDCEPass());
			if (IsRpScheduleEnabled())
			{
				// Verified in SPIRV-Tools 8eb6de52: RegisterPressureSchedulePass pins implicit-LOD, derivatives,
				// barriers, OpGroupNonUniform*, OpSampledImage, stores, and atomics (zero CFG mutations).
				Optimizer.RegisterPass(spvtools::CreateRegisterPressureSchedulePass());
			}
			Optimizer.RegisterPass(spvtools::CreateRegisterPressureSchedulingPass());
			Optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(bPreserveInterface != 0));
			Optimizer.RegisterPass(spvtools::CreateEliminateDeadConstantPass());
			Optimizer.RegisterPass(spvtools::CreateUnifyConstantPass());
			Optimizer.RegisterPass(spvtools::CreateRemoveDuplicatesPass());
			Optimizer.RegisterPass(spvtools::CreateCFGCleanupPass());
			Optimizer.RegisterPass(spvtools::CreateTrimCapabilitiesPass());
			Optimizer.RegisterPass(spvtools::CreateCompactIdsPass());
		}
		else if (Mode == 1)
		{
			// Full mobile quality & register-pressure passes (post-standard -O)
			Optimizer.RegisterPass(spvtools::CreateLocalImageRedundancyEliminationPass());
			Optimizer.RegisterPass(spvtools::CreateShaderCleanupPass());
			Optimizer.RegisterPass(spvtools::CreateLoopRerollPass());
			if (!Optimizer.RegisterPassFromFlag("--late-shader"))
			{
				return -3;
			}
			Optimizer.RegisterPass(spvtools::CreateRegisterPressureSchedulePass());
			Optimizer.RegisterPass(spvtools::CreateRegisterPressureSchedulingPass());
		}
		else
		{
			// Full angelo/main -O performance pipeline (includes all 6 mobile GPU passes)
			Optimizer.RegisterPerformancePasses(bPreserveInterface != 0);
		}

		spvtools::OptimizerOptions OptOptions;
		OptOptions.set_run_validator(false);
		OptOptions.set_preserve_bindings(true);
		OptOptions.set_preserve_spec_constants(true);

		std::vector<uint32_t> Output;
		Output.reserve(InWordCount);
		if (!Optimizer.Run(InWords, InWordCount, &Output, OptOptions) || Output.size() < 5)
		{
			if (IsStatsEnabled())
			{
				GOptFailCount.fetch_add(1, std::memory_order_relaxed);
				MaybeFlushStats();
			}
			return 1;
		}

		if (bValidate != 0)
		{
			spvtools::SpirvTools Tools(Env);
			const std::string& ValLogPath = GetValLogFilePath();
			Tools.SetMessageConsumer([&ValLogPath](spv_message_level_t, const char*, const spv_position_t&, const char* Msg) {
				if (!ValLogPath.empty() && Msg)
				{
					if (FILE* F = std::fopen(ValLogPath.c_str(), "a"))
					{
						std::fprintf(F, "val_err: %s\n", Msg);
						std::fclose(F);
					}
				}
			});
			spvtools::ValidatorOptions ValOptions;
			ValOptions.SetScalarBlockLayout(true);
			ValOptions.SetRelaxLogicalPointer(true);
			ValOptions.SetBeforeHlslLegalization(TargetEnv == 3);
			if (!Tools.Validate(Output.data(), Output.size(), ValOptions))
			{
				if (IsStatsEnabled())
				{
					GValFailCount.fetch_add(1, std::memory_order_relaxed);
					MaybeFlushStats();
				}
				return 2;
			}
		}

		uint32_t* Buf = static_cast<uint32_t*>(std::malloc(Output.size() * sizeof(uint32_t)));
		if (!Buf)
		{
			return -2;
		}
		std::memcpy(Buf, Output.data(), Output.size() * sizeof(uint32_t));
		*OutWords = Buf;
		*OutWordCount = Output.size();

		if (IsStatsEnabled())
		{
			GOptimizedCount.fetch_add(1, std::memory_order_relaxed);
			GTotalInWords.fetch_add(InWordCount, std::memory_order_relaxed);
			GTotalOutWords.fetch_add(Output.size(), std::memory_order_relaxed);
			MaybeFlushStats();
		}
		return 0;
	}

	__attribute__((visibility("default")))
	void AngeloSpirvOpt_Free(uint32_t* Words)
	{
		std::free(Words);
	}
}
