// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The SF_WEBGPU_ES3_1 shader format.
//
// Compile path: UE's preprocessing and parameter parser -> DXC (ShaderConductor) to SPIR-V for Vulkan 1.1 -> SPIRV-Reflect:
// descriptor set = stage group (vertex 0, pixel 1, compute 0), bindings numbered by kind (uniform buffers with the packed
// globals first, then sampled textures and read-only storage buffers, samplers, storage buffers and storage textures) ->
// UE's parameter map and resource table -> strip the reflection extensions -> Tint (SPIR-V to WGSL, in process through the
// linked ue_tint) -> the WGSL
// declarations give each binding's WebGPU type (texture dimension and sample type, comparison samplers, storage formats) ->
// the container of WebGPUShaderCode.h.

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/IShaderFormat.h"
#include "Interfaces/IShaderFormatModule.h"
#include "HAL/Event.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"
#include "ShaderCore.h"
#include "ShaderCompilerCore.h"
#include "ShaderCompilerCommon.h"
#include "ShaderParameterParser.h"
#include "ShaderPreprocessTypes.h"
#include "ShaderConductorContext.h"
#include "SpirvReflectCommon.h"
#include "DXCWrapper.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "WebGPUShaderCode.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#else
#include <pthread.h>
#endif
#include <atomic>
// ue_tint's C API (Tint/chromium-8059/include, from dawn-tint-0022): plain C, no Tint or SPIRV-Tools header
THIRD_PARTY_INCLUDES_START
#include "ue_tint.h"
THIRD_PARTY_INCLUDES_END

DEFINE_LOG_CATEGORY_STATIC(LogWGSLShaderCompiler, Log, All);

static const FName NAME_SF_WEBGPU_ES3_1(TEXT("SF_WEBGPU_ES3_1"));
// The desktop tier, SP_WEBGPU_SM5, through the same compile path. Every error
// of an SF_WEBGPU_SM5 shader ends in a stub, and WEBGPU_SWEEP_DIR makes each compile write a sweep record.
static const FName NAME_SF_WEBGPU_SM5(TEXT("SF_WEBGPU_SM5"));
// The mobile tier on the deferred shading path, SP_WEBGPU_ES3_1_DEFERRED. It compiles exactly as SF_WEBGPU_ES3_1 (see
// WGSL::FFormatRow) and is keyed apart by its own version, so SF_WEBGPU_ES3_1's shaders and keys do not change
static const FName NAME_SF_WEBGPU_ES3_1_DEFERRED(TEXT("SF_WEBGPU_ES3_1_DEFERRED"));
// The WebGL2 (ESSL 300) mobile forward fallback tier, SP_WEBGL2. Compiled by ShaderFormatWebGL2.cpp via SPIRV-Cross Essl 300.
static const FName NAME_SF_WEBGL2(TEXT("SF_WEBGL2"));
static const FGuid UE_SHADER_WEBGL2_VER = FGuid("A7E4C912-3B58-4F21-9D60-1E8A4B3C0006");
extern void CompileWebGL2Shader(const FShaderCompilerInput& Input, const FShaderPreprocessOutput& PreprocessOutput, FShaderCompilerOutput& Output);

// Change to recompile every SF_WEBGPU_ES3_1 shader
// This branch's own base value (other web ports use ...5D7F and ...5D8x), so its DDC entries never mix with theirs;
// bumped for the barrier-scope fix, the constant-operand retry and the switch forwarders,
// which change WGSL output; ...04: identical overloads after the typed-buffer rewrite are dropped; ...05: review
// fixes (global-scope duplicates only, phi-safe switch forwarders, stub containers reset); ...06: stub and
// "minify rejected" lines keep no absolute paths (cached stubs carried <dawn>\src\tint\... into a staged .ucas)
// ...07: storage images without a format get one in both tiers, loop-carried values and vector atomics are retried, texture
// atomics are named in the stub; ...08: compute shaders over the per-stage storage buffer limit read some read-only arrays
// through one gathered binding; ...09: a Tint that cannot run fails the compile instead of making a stub, and stubs keep the
// shader's parameter map, resource table and resource counts; ...0A: the version includes this tier's Tint (by content),
// so a new Tint recompiles these shaders; ...0B: fragment inputs' interpolation decorations are normalized (none on
// built-ins, Flat on integers); ...0C: no -2147483648 literal outside a private variable's initialiser (the iOS browser's Metal
// translation); ...0D: Tint writes a struct's leading padding as one sized member and gives internal declarations short
// names (--short-internal-names); ...10 (...0E and ...0F were only ever in shelves): a stub's first line names the compile
// input's source file and entry point, not the job's shader name, so cached stubs drop the name that varied between cooks;
// ...11: a function declared to return RWBuffer<T> returns each ?: (as if/else) and each other return that is not a plain
// reference through a local (ReturnChosenRWBuffersThroughIf: Niagara's GPU data channel writes were stubs); ...12: a dynamic
// store into a local vector or small array that leaves a loop stores through constant element addresses (SelectDynamicLocalStores);
// ...5A020010 (Dev-Release-5.9's range): float textures the shader only loads, and the engine's depth-holding texture parameters
// (WGSL::HoldsDepth), are declared unfilterable-float
// ...5A020011: memory-only barriers in compute shaders are written as workgroup control barriers (PromoteMemoryBarriers)
// ...5A020012: a shader whose device-scope barriers are written at workgroup scope carries that in its code
// (WebGPUNarrowedBarriersOptionalDataKey), so cached results without it are compiled again
// ...5A020013: a stub's compile output names the shader in one more warning and is always logged (bForceLogDiagnosticMessages)
static const FGuid UE_SHADER_WGSL_VER = FGuid("8F0E2C61-5B3D-4C1A-9E7F-59A05A020013");
// Change to recompile every SF_WEBGPU_ES3_1 shader (and only those); ...01: the mobile tier's compute shaders over 8 or 10
// storage buffers carry a gathered variant for devices with fewer than 16 per stage (Chrome on Apple GPUs has 10); ...03:
// no dual-source blending slots in this tier again (...02 had them); ...05: stencil reads use the .x component
// (STENCIL_COMPONENT_SWIZZLE); ...06: the gather also takes arrays read through Tint's pointer lets (GPU Scene in the
// instance culling shaders), so those reach the 8-buffer variant (Firefox on a Mac allows 9)
static const FGuid UE_SHADER_WGSL_ES31_VER = FGuid("D3A57B19-6E2C-4F80-9B14-7C0E5A000006");
// Change to recompile every SF_WEBGPU_SM5 shader (and only those); ...04: dual-source blending slots; ...05: as ES3_1's ...07;
// ...06: as ES3_1's ...08; ...07: as ES3_1's ...09;
// ...08: PLATFORM_SUPPORTS_SM6_0_WAVE_OPERATIONS follows CFLAG_WaveOperations (wave helpers on); ...09: as ES3_1's ...0C; ...0A: as ES3_1's ...0D;
// ...0B: as UE_SHADER_WGSL_ES31_VER's ...06 (the 16-buffer gather, which this tier runs too, also takes pointer-let arrays)
static const FGuid UE_SHADER_WGSL_SM5_VER = FGuid("4C9A1E37-77B2-4E0D-8A3F-2B6D1C5E0A0B");
// Change to recompile every SF_WEBGPU_ES3_1_DEFERRED shader (and only those); added to SF_WEBGPU_ES3_1's version;
// ...02: the CSM-receiving distance field shadow lightmap permutation of translucent surface-lit materials (LightMapRendering.cpp)
static const FGuid UE_SHADER_WGSL_ES31_DEFERRED_VER = FGuid("6B2D9E44-1A7C-4E35-8C61-3F9B0D000002");

namespace WGSL
{
	/** What a web shader format compiles as. Every compile-behaviour check reads its format's row, never the format's name */
	struct FFormatRow
	{
		FName Format;
		/** The desktop profile (SM5_PROFILE, dual-source blending, wave operations), subgroups outside uniform control flow,
		 *  Tint's time limit, no low-limit variants, and stubs instead of global shader map failures. False: the mobile profile */
		bool bDesktopTier;
	};

	static const FFormatRow GFormatRows[] =
	{
		{ NAME_SF_WEBGPU_ES3_1, false },
		{ NAME_SF_WEBGPU_SM5, true },
		{ NAME_SF_WEBGPU_ES3_1_DEFERRED, false },
		{ NAME_SF_WEBGL2, false },
	};

	const FFormatRow* FindFormatRow(FName Format)
	{
		for (const FFormatRow& Row : GFormatRows)
		{
			if (Row.Format == Format)
			{
				return &Row;
			}
		}
		return nullptr;
	}

	bool IsDesktopTier(FName Format)
	{
		const FFormatRow* Row = FindFormatRow(Format);
		return Row && Row->bDesktopTier;
	}

	EWebGPUShaderStage StageOf(EShaderFrequency Frequency)
	{
		switch (Frequency)
		{
		case SF_Pixel: return EWebGPUShaderStage::Pixel;
		case SF_Compute: return EWebGPUShaderStage::Compute;
		default: return EWebGPUShaderStage::Vertex;
		}
	}

	uint32 GroupOf(EShaderFrequency Frequency)
	{
		return Frequency == SF_Pixel ? 1u : 0u;
	}

	/**
	 * In-process Tint (dawn-tint-0022): ue_tint, linked into this module (libue_tint.a / ue_tint.lib), the only Tint the
	 * shader format runs. One call per shader in memory returns Tint's WGSL, its diagnostics and its status (an internal
	 * compiler error included); the retry ladder and the failure classification read that status. A call the library could
	 * not make (UETINT_STATUS_INTERNAL) fails the compile with the library's reason.
	 */
	struct FTintLibrary
	{
		FString Path;      // for messages: what made the call
		FString Version;   // UETint_Version(): the Dawn and SPIRV-Tools sources it was built from
		uint32 Stamp = 0;  // GetVersion's: the version's hash
		decltype(&UETint_SpirvToWgsl) SpirvToWgsl = nullptr;
		decltype(&UETint_ValidateWgsl) ValidateWgsl = nullptr;
		decltype(&UETint_FreeResult) FreeResult = nullptr;
	};

	/** The linked library for both tiers; null where the module links no ue_tint (WITH_UE_TINT=0), which cannot compile web
	 *  shaders */
	const FTintLibrary* FindTintLibrary()
	{
#if WITH_UE_TINT
		static const FTintLibrary Library = []()
		{
			FTintLibrary Linked;
			Linked.Path = TEXT("ue_tint");
			Linked.Version = UTF8_TO_TCHAR(UETint_Version());
			Linked.Stamp = GetTypeHash(Linked.Version);
			Linked.SpirvToWgsl = &UETint_SpirvToWgsl;
			Linked.ValidateWgsl = &UETint_ValidateWgsl;
			Linked.FreeResult = &UETint_FreeResult;
			UE_LOG(LogWGSLShaderCompiler, Log, TEXT("WGSL: Tint in process: %s"), *Linked.Version);
			return Linked;
		}();
		return &Library;
#else
		return nullptr;
#endif
	}

	/**
	 * The thread a compiling thread's library calls run on, with an 8 MiB stack: Tint recurses with a shader's nesting (the
	 * deepest of 12,850 UE modules takes 655 KiB), and the compiling thread's own stack is not this module's choice (a worker's
	 * main thread, a task thread). Created on the compiling thread's first call and kept for the process; a call is a handoff
	 * through two events (microseconds, against 0.5-120 ms for the call).
	 */
	class FTintCallThread final : public FRunnable
	{
	public:
		static constexpr uint32 StackBytes = 8u << 20;

		FTintCallThread()
		{
			Thread = FRunnableThread::Create(this, TEXT("WGSLTintCall"), StackBytes, TPri_Normal);
		}
		virtual ~FTintCallThread() override
		{
			if (Thread)
			{
				Thread->Kill(true);
				delete Thread;
			}
			FPlatformProcess::ReturnSynchEventToPool(Start);
			FPlatformProcess::ReturnSynchEventToPool(Done);
		}
		bool IsValid() const
		{
			return Thread != nullptr;
		}
		void Call(TFunctionRef<void()> InWork)
		{
			Work = &InWork;
			Start->Trigger();
			Done->Wait();
			Work = nullptr;
		}
		virtual uint32 Run() override
		{
			for (;;)
			{
				Start->Wait();
				if (bStop)
				{
					return 0;
				}
				(*Work)();
				Done->Trigger();
			}
		}
		virtual void Stop() override
		{
			bStop = true;
			Start->Trigger();
		}

	private:
		FEvent* Start = FPlatformProcess::GetSynchEventFromPool(false);
		FEvent* Done = FPlatformProcess::GetSynchEventFromPool(false);
		TFunctionRef<void()>* Work = nullptr;
		std::atomic<bool> bStop { false };
		FRunnableThread* Thread = nullptr;
	};

	/** The current thread's stack size (its reservation) in bytes, 0 when it cannot be read; read once per thread */
	uint64 CurrentThreadStackBytes()
	{
		thread_local const uint64 Bytes = []() -> uint64
		{
#if PLATFORM_WINDOWS
			ULONG_PTR Low = 0, High = 0;
			::GetCurrentThreadStackLimits(&Low, &High);
			return uint64(High - Low);
#elif PLATFORM_MAC
			return uint64(pthread_get_stacksize_np(pthread_self()));
#else
			size_t Size = 0;
			pthread_attr_t Attr;
			if (pthread_getattr_np(pthread_self(), &Attr) == 0)
			{
				pthread_attr_getstacksize(&Attr, &Size);
				pthread_attr_destroy(&Attr);
			}
			return uint64(Size);
#endif
		}();
		return Bytes;
	}

#if !PLATFORM_WINDOWS
	/**
	 * Runs Work on a thread of its own with FTintCallThread's stack and waits for it to end. For a process without UE threads
	 * (-nothreading, as ShaderCompileWorker runs) whose compiling thread has less stack: a Mac or Linux main thread gets the
	 * stack limit, on Mac launchd's 8,372,224 bytes (8 MiB less 16 KiB) unless raised. Under -nothreading FRunnableThread::Create
	 * makes no thread for FTintCallThread and FEvents do not block, so this thread is joined, not signalled; the caller waits,
	 * so nothing runs concurrently with it. A thread start costs tens of microseconds, against 0.5-120 ms for the call. False
	 * when the thread could not be created.
	 */
	bool RunOnOwnThread(TFunctionRef<void()> Work)
	{
		pthread_attr_t Attr;
		if (pthread_attr_init(&Attr) != 0)
		{
			return false;
		}
		pthread_attr_setstacksize(&Attr, FTintCallThread::StackBytes);
		pthread_t Thread;
		const int Error = pthread_create(&Thread, &Attr, [](void* Arg) -> void*
		{
			(*static_cast<TFunctionRef<void()>*>(Arg))();
			return nullptr;
		}, &Work);
		pthread_attr_destroy(&Attr);
		if (Error != 0)
		{
			return false;
		}
		pthread_join(Thread, nullptr);
		return true;
	}
#endif

	/**
	 * Runs Work on a thread with at least FTintCallThread::StackBytes of stack: in place when the compiling thread has that much
	 * (the Mac editor's game thread, ShaderCompileWorker.exe's main thread with its 12 MB /STACK), else on this compiling
	 * thread's FTintCallThread, or without UE threads on Mac and Linux on a thread of its own. False when no such thread could
	 * be had (the compile fails).
	 */
	bool RunOnTintThread(TFunctionRef<void()> Work)
	{
		if (CurrentThreadStackBytes() >= FTintCallThread::StackBytes)
		{
			Work();
			return true;
		}
#if !PLATFORM_WINDOWS
		if (!FPlatformProcess::SupportsMultithreading())
		{
			return RunOnOwnThread(Work);
		}
#endif
		// Never destroyed: a compiling thread's call thread lives as long as the process, and no join runs at exit
		thread_local FTintCallThread* CallThread = nullptr;
		if (!CallThread)
		{
			CallThread = new FTintCallThread();
			if (!CallThread->IsValid())
			{
				delete CallThread;
				CallThread = nullptr;
				return false;
			}
		}
		CallThread->Call(Work);
		return true;
	}

	/** A library result's text (UTF-8) */
	FString TintText(const char* Text, size_t Len)
	{
		if (!Text || Len == 0)
		{
			return FString();
		}
		const FUTF8ToTCHAR Converted(Text, int32(Len));
		return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
	}

	/** A time limit (TintTimeoutFor) as a library deadline: 0 (none) without one */
	uint32 TintDeadlineMs(double TimeoutSeconds)
	{
		return TimeoutSeconds > 0.0 ? uint32(FMath::Clamp(TimeoutSeconds * 1000.0, 1.0, double(MAX_uint32))) : 0u;
	}

	/**
	 * A library call as the status codes the classification reads (DescribeTintRun, a stub's error text): whether it ran, its
	 * exit code, and its stdout and stderr. They are the codes the Tint executable of the same build ended with, kept so a
	 * stub's error text and the derived-data keys stay as they were: an internal compiler error is 0xC0000409 on Windows
	 * (the MSVC CRT's abort) and -1 elsewhere (not run without a time limit), the deadline is -2 ("Tint timed out after N s.").
	 * An error that printed nothing gets a "Tint wrote no diagnostic" stderr.
	 * False for UETINT_STATUS_INTERNAL (the library could not make the call; the compile fails with its reason).
	 */
	bool TintResultToExec(const UETintResult& Result, double TimeoutSeconds, bool& bOutLaunched, int32& OutReturnCode, FString& OutStdOut, FString& OutStdErr)
	{
		OutStdOut = TintText(Result.out_text, Result.out_len);
		OutStdErr = TintText(Result.err_text, Result.err_len);
		if ((Result.status == UETINT_STATUS_ERROR || Result.status == UETINT_STATUS_ICE)
			&& OutStdOut.TrimStartAndEnd().IsEmpty() && OutStdErr.TrimStartAndEnd().IsEmpty())
		{
			OutStdErr = FString::Printf(TEXT("Tint wrote no diagnostic (library status %d, %s)"), int32(Result.status),
				Result.status == UETINT_STATUS_ICE ? TEXT("internal compiler error") : TEXT("rejected"));
		}
		switch (Result.status)
		{
		case UETINT_STATUS_OK:
			bOutLaunched = true;
			OutReturnCode = 0;
			return true;
		case UETINT_STATUS_ERROR:
			bOutLaunched = true;
			OutReturnCode = 1;
			return true;
		case UETINT_STATUS_ICE:
#if PLATFORM_WINDOWS
			bOutLaunched = true;
			OutReturnCode = int32(0xC0000409);
#else
			bOutLaunched = TimeoutSeconds > 0.0;
			OutReturnCode = -1;
#endif
			return true;
		case UETINT_STATUS_DEADLINE:
			// The timeout text with nothing after it
			bOutLaunched = true;
			OutReturnCode = -2;
			OutStdOut = FString::Printf(TEXT("Tint timed out after %.0f s. "), TimeoutSeconds);
			OutStdErr.Reset();
			return true;
		default:
			return false;
		}
	}

	/** GetVersion's stamp of the Tint both tiers use: the linked library's UETint_Version() (its sources), the same on every
	 *  host, so new library sources recompile every web shader. 0 where the module links no library (it compiles nothing). */
	uint32 TintStamp()
	{
		if (const FTintLibrary* Library = FindTintLibrary())
		{
			return HashCombine(Library->Stamp, GetTypeHash(FString(TEXT("ue_tint"))));
		}
		return 0u;
	}

	/** An empty module of the stage with the shader's entry point: it reads no bindings and no inputs; pixels come out magenta */
	FString StubSource(EShaderFrequency Frequency, const FString& EntryPoint)
	{
		switch (Frequency)
		{
		case SF_Vertex:
			return FString::Printf(TEXT("@vertex fn %s() -> @builtin(position) vec4f { return vec4f(0.0, 0.0, 0.0, 1.0); }\n"), *EntryPoint);
		case SF_Pixel:
			return FString::Printf(TEXT("@fragment fn %s() -> @location(0) vec4f { return vec4f(1.0, 0.0, 1.0, 1.0); }\n"), *EntryPoint);
		default:
			return FString::Printf(TEXT("@compute @workgroup_size(1) fn %s() {}\n"), *EntryPoint);
		}
	}

	/**
	 * Drops a global-scope function definition that is identical (text, whitespace ignored) to an earlier one.
	 * RewriteTypedBuffers turns overloads that differ only by Buffer<T> / StructuredBuffer<T> into the same definition
	 * (ShaderPrintCommon.ush's ClearCounters and ReadSymbol), which DXC rejects as a redefinition. Only a head
	 * at brace depth 0 (never inside a function, namespace or struct) that parses as `<type> <name>(<parameters>)` and is not a
	 * control-flow keyword counts; the template<...> or [attribute] lines right above a dropped definition go with it.
	 * Returns how many were dropped.
	 */
	int32 DropDuplicateFunctions(FString& Source)
	{
		auto Squash = [](const FString& Text)
		{
			FString Out;
			Out.Reserve(Text.Len());
			for (TCHAR C : Text)
			{
				if (!FChar::IsWhitespace(C))
				{
					Out.AppendChar(C);
				}
			}
			return Out;
		};
		auto IsIdent = [](TCHAR C) { return FChar::IsAlnum(C) || C == TEXT('_'); };
		// `<type tokens> <name> ( ... )`: the text before '(' ends in an identifier preceded by at least one type token, and that
		// name is not a keyword that takes a parenthesis
		auto IsFunctionHead = [&IsIdent](const FString& Head)
		{
			if (Head.Len() < 4 || !(FChar::IsAlpha(Head[0]) || Head[0] == TEXT('_')) || !Head.EndsWith(TEXT(")")))
			{
				return false;
			}
			const int32 Paren = Head.Find(TEXT("("));
			if (Paren <= 0)
			{
				return false;
			}
			FString Before = Head.Left(Paren).TrimEnd();
			int32 NameStart = Before.Len();
			while (NameStart > 0 && IsIdent(Before[NameStart - 1]))
			{
				--NameStart;
			}
			const FString Name = Before.Mid(NameStart);
			const FString Type = Before.Left(NameStart).TrimStartAndEnd();
			static const TCHAR* const Keywords[] = { TEXT("if"), TEXT("for"), TEXT("while"), TEXT("switch"), TEXT("return"), TEXT("else"),
				TEXT("do"), TEXT("struct"), TEXT("class"), TEXT("namespace"), TEXT("cbuffer"), TEXT("define"), TEXT("sizeof") };
			FString FirstToken = Type;
			int32 Space = INDEX_NONE;
			if (FirstToken.FindChar(TEXT(' '), Space))
			{
				FirstToken.LeftInline(Space);
			}
			for (const TCHAR* Keyword : Keywords)
			{
				if (Name == Keyword || FirstToken == Keyword)
				{
					return false;
				}
			}
			return !Name.IsEmpty() && !Type.IsEmpty() && !FChar::IsDigit(Name[0]) && !Type.Contains(TEXT("=")) && !Type.Contains(TEXT(";"));
		};
		TSet<FString> Seen;
		TArray<TPair<int32, int32>> Drop;
		int32 Depth = 0;   // braces open at the start of the line being read
		int32 Line = 0, PrevLine = INDEX_NONE;
		while (Line < Source.Len())
		{
			int32 End = Source.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Line);
			if (End == INDEX_NONE)
			{
				End = Source.Len();
			}
			const FString Head = Source.Mid(Line, End - Line).TrimEnd();
			int32 Next = End + 1;
			bool bConsumed = false;
			if (Depth == 0 && IsFunctionHead(Head))
			{
				int32 Brace = Next;
				while (Brace < Source.Len() && FChar::IsWhitespace(Source[Brace]))
				{
					++Brace;
				}
				if (Brace < Source.Len() && Source[Brace] == TEXT('{'))
				{
					int32 BlockDepth = 0, Close = Brace;
					for (; Close < Source.Len(); ++Close)
					{
						BlockDepth += Source[Close] == TEXT('{') ? 1 : (Source[Close] == TEXT('}') ? -1 : 0);
						if (BlockDepth == 0)
						{
							break;
						}
					}
					if (Close < Source.Len())
					{
						const FString Key = Squash(Source.Mid(Line, Close + 1 - Line));
						bool bAlready = false;
						Seen.Add(Key, &bAlready);
						if (bAlready)
						{
							int32 From = Line;
							if (PrevLine != INDEX_NONE)
							{
								const FString Prev = Source.Mid(PrevLine, Line - PrevLine).TrimStartAndEnd();
								if (Prev.StartsWith(TEXT("template")) || Prev.StartsWith(TEXT("[")))
								{
									From = PrevLine;
								}
							}
							Drop.Add({ From, Close + 1 });
						}
						Next = Close + 1;
						bConsumed = true;
					}
				}
			}
			if (!bConsumed)
			{
				for (TCHAR C : Head)
				{
					Depth += C == TEXT('{') ? 1 : (C == TEXT('}') ? -1 : 0);
				}
				Depth = FMath::Max(Depth, 0);
			}
			PrevLine = Line;
			Line = Next;
		}
		for (int32 Index = Drop.Num() - 1; Index >= 0; --Index)
		{
			Source.RemoveAt(Drop[Index].Key, Drop[Index].Value - Drop[Index].Key);
		}
		return Drop.Num();
	}

	/** Buffer<T> -> StructuredBuffer<T>, RWBuffer<T> -> RWStructuredBuffer<T>: whole words followed by '<', with any spaces
	    between (UE's macros write `RWBuffer        <uint>`); true when any changed */
	bool RewriteTypedBuffers(FString& Source)
	{
		auto IsIdent = [](TCHAR C) { return FChar::IsAlnum(C) || C == TEXT('_'); };
		FString Out;
		Out.Reserve(Source.Len() + 1024);
		bool bChanged = false;
		int32 Cursor = 0;
		for (int32 At = Source.Find(TEXT("Buffer"), ESearchCase::CaseSensitive); At != INDEX_NONE; At = Source.Find(TEXT("Buffer"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 6))
		{
			int32 Start = At;
			if (At >= 2 && Source[At - 2] == TEXT('R') && Source[At - 1] == TEXT('W'))
			{
				Start = At - 2;
			}
			if (Start > 0 && IsIdent(Source[Start - 1]))
			{
				continue;
			}
			int32 After = At + 6;
			while (After < Source.Len() && (Source[After] == TEXT(' ') || Source[After] == TEXT('\t')))
			{
				++After;
			}
			if (After >= Source.Len() || Source[After] != TEXT('<'))
			{
				continue;
			}
			Out.Append(Source.Mid(Cursor, Start - Cursor));
			Out.Append(Start < At ? TEXT("RWStructuredBuffer") : TEXT("StructuredBuffer"));
			Cursor = At + 6;
			bChanged = true;
		}
		if (bChanged)
		{
			Out.Append(Source.Mid(Cursor));
			Source = MoveTemp(Out);
		}
		return bChanged;
	}

	namespace ChosenBuffer
	{
		bool IsIdentifierChar(TCHAR C)
		{
			return FChar::IsAlnum(C) || C == TEXT('_');
		}

		/** 1 for an opening bracket, -1 for a closing one, else 0 */
		int32 BracketStep(TCHAR C)
		{
			return (C == TEXT('(') || C == TEXT('[') || C == TEXT('{')) ? 1 : ((C == TEXT(')') || C == TEXT(']') || C == TEXT('}')) ? -1 : 0);
		}

		int32 SkipWhitespace(const FString& Text, int32 At)
		{
			while (At < Text.Len() && FChar::IsWhitespace(Text[At]))
			{
				++At;
			}
			return At;
		}

		/** Where the bracket that closes the one at Open is, or INDEX_NONE */
		int32 FindClosing(const FString& Text, int32 Open, TCHAR OpenChar, TCHAR CloseChar)
		{
			int32 Depth = 0;
			for (int32 At = Open; At < Text.Len(); ++At)
			{
				if (Text[At] == OpenChar)
				{
					++Depth;
				}
				else if (Text[At] == CloseChar && --Depth == 0)
				{
					return At;
				}
			}
			return INDEX_NONE;
		}

		/** The condition and the operands of an expression that is one ?: as a whole (outer parentheses aside): not a ?: inside
		 *  brackets, nor one under an assignment or a comma */
		bool SplitConditional(const FString& Expression, FString& OutCondition, FString& OutIfTrue, FString& OutIfFalse)
		{
			FString Text = Expression.TrimStartAndEnd();
			while (Text.StartsWith(TEXT("(")) && FindClosing(Text, 0, TEXT('('), TEXT(')')) == Text.Len() - 1)
			{
				Text = Text.Mid(1, Text.Len() - 2).TrimStartAndEnd();
			}
			int32 Depth = 0;
			int32 Question = INDEX_NONE;
			for (int32 At = 0; At < Text.Len(); ++At)
			{
				const TCHAR C = Text[At];
				const int32 Step = BracketStep(C);
				Depth += Step;
				if (Step != 0 || Depth != 0)
				{
					continue;
				}
				if (C == TEXT(','))
				{
					return false;
				}
				if (C == TEXT('=') && Question == INDEX_NONE)
				{
					const TCHAR Prev = At > 0 ? Text[At - 1] : TEXT(' ');
					const TCHAR Next = At + 1 < Text.Len() ? Text[At + 1] : TEXT(' ');
					if (Next != TEXT('=') && Prev != TEXT('=') && Prev != TEXT('!') && Prev != TEXT('<') && Prev != TEXT('>'))
					{
						return false;   // an assignment, which takes the whole ?: as its value
					}
				}
				if (C == TEXT('?') && Question == INDEX_NONE)
				{
					Question = At;
				}
			}
			if (Question == INDEX_NONE)
			{
				return false;
			}
			// The ':' of this '?': a nested ?: takes the ones before it, and '::' is the scope operator
			int32 Nested = 0;
			Depth = 0;
			for (int32 At = Question + 1; At < Text.Len(); ++At)
			{
				const TCHAR C = Text[At];
				const int32 Step = BracketStep(C);
				Depth += Step;
				if (Step != 0 || Depth != 0)
				{
					continue;
				}
				if (C == TEXT('?'))
				{
					++Nested;
				}
				else if (C == TEXT(':') && At + 1 < Text.Len() && Text[At + 1] == TEXT(':'))
				{
					++At;
				}
				else if (C == TEXT(':') && Nested-- == 0)
				{
					OutCondition = Text.Left(Question).TrimStartAndEnd();
					OutIfTrue = Text.Mid(Question + 1, At - Question - 1);
					OutIfFalse = Text.Mid(At + 1);
					return true;
				}
			}
			return false;
		}

		/** True for an expression that is a plain reference as a whole (outer parentheses aside): a name, or names joined by '.'
		 *  or '::', with no call and no index. DXC finds the counter of such a return by itself */
		bool IsPlainReference(const FString& Expression)
		{
			FString Text = Expression.TrimStartAndEnd();
			while (Text.StartsWith(TEXT("(")) && FindClosing(Text, 0, TEXT('('), TEXT(')')) == Text.Len() - 1)
			{
				Text = Text.Mid(1, Text.Len() - 2).TrimStartAndEnd();
			}
			int32 At = 0;
			while (At < Text.Len() && (FChar::IsAlpha(Text[At]) || Text[At] == TEXT('_')))
			{
				while (At < Text.Len() && IsIdentifierChar(Text[At]))
				{
					++At;
				}
				At = SkipWhitespace(Text, At);
				if (At == Text.Len())
				{
					return true;
				}
				if (At + 1 < Text.Len() && Text[At] == TEXT(':') && Text[At + 1] == TEXT(':'))
				{
					At = SkipWhitespace(Text, At + 2);
				}
				else if (Text[At] == TEXT('.'))
				{
					At = SkipWhitespace(Text, At + 1);
				}
				else
				{
					return false;
				}
			}
			return false;
		}

		/** `return <Expression>;` as statements that return a local of Type initialised from the operand each ?: picks. The
		 *  initialiser is parenthesised, so a comma expression stays one initialiser */
		FString ReturnThroughLocals(const FString& Expression, const FString& Type, const FString& Name)
		{
			FString Condition, IfTrue, IfFalse;
			if (SplitConditional(Expression, Condition, IfTrue, IfFalse))
			{
				return FString::Printf(TEXT("if (%s) { %s } else { %s }"), *Condition, *ReturnThroughLocals(IfTrue, Type, Name), *ReturnThroughLocals(IfFalse, Type, Name));
			}
			return FString::Printf(TEXT("%s %s = (%s); return %s;"), *Type, *Name, *Expression.TrimStartAndEnd(), *Name);
		}

		/** The identifier that ends right before At, whitespace aside (empty for none); OutStart is where it starts */
		FString WordBefore(const FString& Text, int32 At, int32& OutStart)
		{
			int32 End = At;
			while (End > 0 && FChar::IsWhitespace(Text[End - 1]))
			{
				--End;
			}
			OutStart = End;
			while (OutStart > 0 && IsIdentifierChar(Text[OutStart - 1]))
			{
				--OutStart;
			}
			return Text.Mid(OutStart, End - OutStart);
		}

		/** Where the qualified name ending with the name that starts at At begins (`A::B::Name`, `::Name`; At when unqualified) */
		int32 QualifiedNameStart(const FString& Text, int32 At)
		{
			int32 Start = At;
			for (;;)
			{
				int32 Colons = Start;
				while (Colons > 0 && FChar::IsWhitespace(Text[Colons - 1]))
				{
					--Colons;
				}
				if (Colons < 2 || Text[Colons - 1] != TEXT(':') || Text[Colons - 2] != TEXT(':'))
				{
					return Start;
				}
				Colons -= 2;
				int32 WordStart = Colons;
				const FString Word = WordBefore(Text, Colons, WordStart);
				if (Word.IsEmpty() || !(FChar::IsAlpha(Word[0]) || Word[0] == TEXT('_')))
				{
					return Colons;   // `::Name`, the global scope
				}
				Start = WordStart;
			}
		}

		/** The end of a name, or names joined by '::', that starts at At (At itself when none starts there) */
		int32 SkipQualifiedName(const FString& Text, int32 At)
		{
			int32 End = At;
			while (End < Text.Len() && (FChar::IsAlpha(Text[End]) || Text[End] == TEXT('_')))
			{
				while (End < Text.Len() && IsIdentifierChar(Text[End]))
				{
					++End;
				}
				const int32 Scope = SkipWhitespace(Text, End);
				const int32 Next = SkipWhitespace(Text, Scope + 2);
				if (Scope + 1 >= Text.Len() || Text[Scope] != TEXT(':') || Text[Scope + 1] != TEXT(':') || Next >= Text.Len()
					|| !(FChar::IsAlpha(Text[Next]) || Text[Next] == TEXT('_')))
				{
					break;
				}
				End = Next;
			}
			return End;
		}

		int32 CountNewlines(const FString& Text)
		{
			int32 Count = 0;
			for (int32 At = 0; At < Text.Len(); ++At)
			{
				Count += Text[At] == TEXT('\n') ? 1 : 0;
			}
			return Count;
		}
	}

	/**
	 * A function declared to return RWBuffer<T> can return one of two buffers through ?:, as Niagara's data channel writes do
	 * (`return bReadGPUOrCPU ? GetGPUBuffer_Float() : GetCPUBuffer_Float();`). RewriteTypedBuffers makes that a
	 * RWStructuredBuffer<T>, which DXC's SPIR-V backend pairs with a counter, and DXC looks for the counter of whatever such a
	 * function returns: it finds none for a ?: ("cannot find the associated counter variable"), nor for a call it has not
	 * translated yet. A typed buffer has no counter, so its own compile never looks. On the source as written (before
	 * RewriteTypedBuffers), each `return <condition> ? <a> : <b>;` of such a function becomes
	 * `{ if (<condition>) { RWBuffer<T> UEChosenBuffer = (<a>); return UEChosenBuffer; } else { ...<b>... } }`, and every
	 * other return that is not a plain reference (a name, or names joined by '.' or '::', with no call and no index) becomes
	 * `{ RWBuffer<T> UEChosenBuffer = (<expression>); return UEChosenBuffer; }`: DXC translates a local's initialiser before
	 * it pairs the local with a counter, and finds a local's. A plain reference, such as Niagara's buffer getters, stays as
	 * written. A ?: in an operand becomes a nested if; only the chosen operand is evaluated (HLSL 2021's rule for ?:; at HLSL
	 * 2018 ?: evaluates both operands, which is the same for operands without side effects, such as Niagara's buffer getters).
	 * Such functions are found by their declared return type, RWBuffer<T> with any globallycoherent before it or a name a
	 * `typedef RWBuffer<T> Name;` gives it, and their name may be qualified (`FStruct::Name`); the local takes the declared
	 * type as written, scope qualifiers included. A changed return keeps its line count (the newlines it loses follow the replacement), so DXC and Tint report the
	 * lines after it where they are. A ?: of such buffers anywhere else (a local's initialiser, an assignment, an argument)
	 * stays as it is. Nothing else changes, so a shader without such a return compiles from the same text as before. Returns
	 * how many returns changed.
	 */
	int32 ReturnChosenRWBuffersThroughIf(FString& Source)
	{
		using namespace ChosenBuffer;
		// The declared types to look for, in source order: RWBuffer<T> as RewriteTypedBuffers matches it (spaces or tabs before
		// the '<'), with any globallycoherent before it, and the names a typedef gives it
		struct FType
		{
			int32 Start;
			int32 End;
		};
		TArray<FType> Types;
		TArray<FString> Aliases;
		for (int32 At = Source.Find(TEXT("RWBuffer"), ESearchCase::CaseSensitive); At != INDEX_NONE; At = Source.Find(TEXT("RWBuffer"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 8))
		{
			int32 Open = At + 8;
			while (Open < Source.Len() && (Source[Open] == TEXT(' ') || Source[Open] == TEXT('\t')))
			{
				++Open;
			}
			if ((At > 0 && IsIdentifierChar(Source[At - 1])) || Open >= Source.Len() || Source[Open] != TEXT('<'))
			{
				continue;
			}
			const int32 TypeClose = FindClosing(Source, Open, TEXT('<'), TEXT('>'));
			if (TypeClose == INDEX_NONE)
			{
				continue;
			}
			int32 Start = At;
			int32 WordStart = At;
			FString Word = WordBefore(Source, At, WordStart);
			while (Word == TEXT("globallycoherent"))
			{
				Start = WordStart;
				Word = WordBefore(Source, Start, WordStart);
			}
			if (Word == TEXT("typedef"))
			{
				const int32 AliasStart = SkipWhitespace(Source, TypeClose + 1);
				int32 AliasEnd = AliasStart;
				while (AliasEnd < Source.Len() && IsIdentifierChar(Source[AliasEnd]))
				{
					++AliasEnd;
				}
				const int32 Semicolon = SkipWhitespace(Source, AliasEnd);
				if (AliasEnd > AliasStart && Semicolon < Source.Len() && Source[Semicolon] == TEXT(';'))
				{
					Aliases.AddUnique(Source.Mid(AliasStart, AliasEnd - AliasStart));
					continue;
				}
			}
			Types.Add({ Start, TypeClose + 1 });
		}
		for (const FString& Alias : Aliases)
		{
			for (int32 At = Source.Find(Alias, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Source.Find(Alias, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Alias.Len()))
			{
				const int32 End = At + Alias.Len();
				if ((At == 0 || !IsIdentifierChar(Source[At - 1])) && (End == Source.Len() || !IsIdentifierChar(Source[End])))
				{
					// As written, qualifiers included: the local names the function's own type (a type of another scope that only
					// shares the alias's name keeps that type)
					Types.Add({ QualifiedNameStart(Source, At), End });
				}
			}
		}
		Types.Sort([](const FType& A, const FType& B) { return A.Start < B.Start; });

		struct FEdit
		{
			int32 Start;
			int32 End;
			FString Text;
		};
		TArray<FEdit> Edits;
		FString Name;
		int32 Next = 0;
		for (const FType& Declared : Types)
		{
			if (Declared.Start < Next)
			{
				continue;   // in the body of a function already read
			}
			// `<type> Name(<parameters>) {`, the name possibly qualified (`FStruct::Name`)
			const int32 NameStart = SkipWhitespace(Source, Declared.End);
			const int32 NameEnd = SkipQualifiedName(Source, NameStart);
			if (NameEnd == NameStart)
			{
				continue;
			}
			const int32 ParamsOpen = SkipWhitespace(Source, NameEnd);
			const int32 ParamsClose = ParamsOpen < Source.Len() && Source[ParamsOpen] == TEXT('(') ? FindClosing(Source, ParamsOpen, TEXT('('), TEXT(')')) : INDEX_NONE;
			const int32 BodyOpen = ParamsClose == INDEX_NONE ? Source.Len() : SkipWhitespace(Source, ParamsClose + 1);
			const int32 BodyClose = BodyOpen < Source.Len() && Source[BodyOpen] == TEXT('{') ? FindClosing(Source, BodyOpen, TEXT('{'), TEXT('}')) : INDEX_NONE;
			if (BodyClose == INDEX_NONE)
			{
				continue;   // a variable, a parameter, or a declaration without a body
			}
			// The local's type: the declared type as written, on one line
			FString Type = Source.Mid(Declared.Start, Declared.End - Declared.Start);
			Type.ReplaceCharInline(TEXT('\r'), TEXT(' '));
			Type.ReplaceCharInline(TEXT('\n'), TEXT(' '));
			int32 Return = Source.Find(TEXT("return"), ESearchCase::CaseSensitive, ESearchDir::FromStart, BodyOpen);
			while (Return != INDEX_NONE && Return < BodyClose)
			{
				int32 After = Return + 6;
				if (!IsIdentifierChar(Source[Return - 1]) && Source[Return - 1] != TEXT('.') && !IsIdentifierChar(Source[After]))
				{
					// The statement ends at the first ';' outside brackets
					int32 Depth = 0;
					int32 Semicolon = INDEX_NONE;
					for (int32 Pos = After; Pos < BodyClose; ++Pos)
					{
						Depth += BracketStep(Source[Pos]);
						if (Source[Pos] == TEXT(';') && Depth == 0)
						{
							Semicolon = Pos;
							break;
						}
					}
					if (Semicolon == INDEX_NONE)
					{
						break;
					}
					const FString Expression = Source.Mid(After, Semicolon - After);
					if (!Expression.TrimStartAndEnd().IsEmpty() && !IsPlainReference(Expression))
					{
						if (Name.IsEmpty())
						{
							// A name the shader does not use
							Name = TEXT("UEChosenBuffer");
							for (int32 Suffix = 1; Source.Contains(Name, ESearchCase::CaseSensitive); ++Suffix)
							{
								Name = FString::Printf(TEXT("UEChosenBuffer%d"), Suffix);
							}
						}
						FString Text = TEXT("{ ") + ReturnThroughLocals(Expression, Type, Name) + TEXT(" }");
						// The newlines the trimmed condition and operands lose follow the replacement
						for (int32 Lost = CountNewlines(Source.Mid(Return, Semicolon + 1 - Return)) - CountNewlines(Text); Lost > 0; --Lost)
						{
							Text += TEXT("\n");
						}
						Edits.Add({ Return, Semicolon + 1, MoveTemp(Text) });
					}
					After = Semicolon + 1;
				}
				Return = Source.Find(TEXT("return"), ESearchCase::CaseSensitive, ESearchDir::FromStart, After);
			}
			Next = BodyClose + 1;
		}
		for (int32 Index = Edits.Num() - 1; Index >= 0; --Index)
		{
			Source.RemoveAt(Edits[Index].Start, Edits[Index].End - Edits[Index].Start);
			Source.InsertAt(Edits[Index].Start, Edits[Index].Text);
		}
		return Edits.Num();
	}

	/** What the text steps before DXC changed */
	struct FDxcSourceChanges
	{
		bool bTypedBuffers = false;
		bool bEarlyDepth = false;
	};

	/** The text steps between the parameter parser and DXC, in the order CompileWGSLShaderFrom and its test run them */
	FDxcSourceChanges PrepareSourceForDxc(FString& Source)
	{
		FDxcSourceChanges Changes;
		// WebGPU has no typed buffers: Buffer<T> and RWBuffer<T> become structured buffers of T (storage buffers). Exact for the
		// 32-bit-per-component views UE uses with them (R32_FLOAT, R32_UINT, R32G32B32A32...); the RHI binds the view's byte
		// range. A narrower view format (R16F, RGBA8) would read wrong data: the RHI warns once per view format.
		// A function declared to return RWBuffer<T> first returns each ?: (as if/else) and each other return that is not a
		// plain reference through a local (DXC finds no counter for a ?: of the structured buffers they become, nor for a call
		// it has not translated yet); this has to run on RWBuffer<T>, before the rewrite
		ReturnChosenRWBuffersThroughIf(Source);
		Changes.bTypedBuffers = RewriteTypedBuffers(Source);
		if (Changes.bTypedBuffers)
		{
			DropDuplicateFunctions(Source);   // overloads the rewrite made identical
		}
		// WGSL has no early-fragment-tests mode (Tint rejects the SPIR-V execution mode): the attribute is only a hint
		Changes.bEarlyDepth = Source.ReplaceInline(TEXT("[earlydepthstencil]"), TEXT(""), ESearchCase::CaseSensitive) > 0;
		return Changes;
	}

	/** The arguments DXC takes besides the options, for CompileWGSLShaderFrom and its test */
	void AddDxcArguments(TArray<FString>& ExtraDxcArgs)
	{
		ExtraDxcArgs.Add(TEXT("-fspv-use-legacy-buffer-matrix-order"));
	}

	/** The DXC options for a shader with these compiler flags (the HLSL version among them), for CompileWGSLShaderFrom and its test */
	CrossCompiler::FShaderConductorOptions GetDxcOptions(const FShaderCompilerFlags& CompilerFlags)
	{
		CrossCompiler::FShaderConductorOptions Options(CompilerFlags);
		Options.TargetEnvironment = CrossCompiler::FShaderConductorOptions::ETargetEnvironment::Vulkan_1_1;
		Options.bDisableScalarBlockLayout = true;
		Options.bEnable16bitTypes = false;
		Options.bForceStorageImageFormat = true;
		return Options;
	}

	/** One `@group(g) @binding(b) var<...> Name : Type;` declaration of Tint's output */
	struct FDecl
	{
		uint32 Group = 0;
		uint32 Binding = 0;
		FString AddressSpace; // "uniform", "storage, read", "storage, read_write" or empty for handles
		FString Name;
		FString Type;
	};

	TArray<FDecl> ParseDeclarations(const FString& Wgsl)
	{
		TArray<FDecl> Out;
		TArray<FString> Lines;
		Wgsl.ParseIntoArrayLines(Lines);
		for (FString Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (!Line.StartsWith(TEXT("@group(")))
			{
				continue;
			}
			FDecl Decl;
			int32 Cursor = 7;
			Decl.Group = FCString::Atoi(*Line + Cursor);
			const int32 BindingAt = Line.Find(TEXT("@binding("));
			if (BindingAt == INDEX_NONE)
			{
				continue;
			}
			Decl.Binding = FCString::Atoi(*Line + BindingAt + 9);
			const int32 VarAt = Line.Find(TEXT(" var"), ESearchCase::CaseSensitive, ESearchDir::FromStart, BindingAt);
			if (VarAt == INDEX_NONE)
			{
				continue;
			}
			Cursor = VarAt + 4;
			if (Line[Cursor] == TEXT('<'))
			{
				const int32 Close = Line.Find(TEXT(">"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Cursor);
				Decl.AddressSpace = Line.Mid(Cursor + 1, Close - Cursor - 1).TrimStartAndEnd();
				Cursor = Close + 1;
			}
			const int32 Colon = Line.Find(TEXT(":"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Cursor);
			if (Colon == INDEX_NONE)
			{
				continue;
			}
			Decl.Name = Line.Mid(Cursor, Colon - Cursor).TrimStartAndEnd();
			Decl.Type = Line.Mid(Colon + 1).TrimStartAndEnd();
			Decl.Type.RemoveFromEnd(TEXT(";"));
			Decl.Type.TrimEndInline();
			Out.Add(MoveTemp(Decl));
		}
		return Out;
	}

	/**
	 * The engine's texture parameters that hold depth (scene, custom and shadow depth; the HZB build reads scene depth through
	 * ParentTextureMip, and its own mips with the same point sampler), by the last part of the WGSL name (a uniform buffer
	 * member's name follows its buffer's and "_": MobileBasePass_SceneTextures_SceneDepthTexture) without trailing digits
	 * (CubeFaceShadowDepthTexture0-5). A depth view binds only as depth or unfilterable-float and samples only through a
	 * non-filtering sampler, so these are declared unfilterable-float, and the bind group layout no longer waits for the draw to
	 * know (M1 of the web PSO plan). The names are exact: StaticShadowDepthTexture is an R16F map that is sampled bilinearly
	 */
	bool HoldsDepth(const FString& Name)
	{
		static const TCHAR* const DepthNames[] = { TEXT("SceneDepthTexture"), TEXT("CustomDepthTexture"), TEXT("ShadowDepthTexture"),
			TEXT("CubeFaceShadowDepthTexture"), TEXT("ShadowDepthCubeTexture"), TEXT("SourceDepthAtlas"), TEXT("DirectionalLightShadowmapAtlas"),
			TEXT("DirectionalLightShadowTexture"), TEXT("ParentTextureMip"), TEXT("SceneDepthCopyTexture"), TEXT("LocalLightShadowTexture") };
		int32 Underscore = INDEX_NONE;
		Name.FindLastChar(TEXT('_'), Underscore);
		int32 End = Name.Len();
		while (End > Underscore + 1 && FChar::IsDigit(Name[End - 1]))
		{
			--End;
		}
		const FString Leaf = Name.Mid(Underscore + 1, End - Underscore - 1);
		for (const TCHAR* DepthName : DepthNames)
		{
			if (Leaf.Equals(DepthName, ESearchCase::CaseSensitive))
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * The module-scope textures the shader samples or gathers through a sampler: the texture of each textureSample* /
	 * textureGather* call (a gather's component comes first), as the RHI pairs them with their samplers (WebGPUBindGroups.cpp
	 * SamplerPairs). False when a call passes a texture or sampler that is not a module-scope one (Textures, Samplers): the RHI
	 * cannot pair that module's calls either and makes all its samplers non-filtering once one of its textures is unfilterable,
	 * so such a module declares nothing and keeps the layout the draw decides, as before
	 */
	bool SampledTextures(const FString& Wgsl, const TSet<FString>& Textures, const TSet<FString>& Samplers, TSet<FString>& Out,
		TMap<FString, TSet<FString>>* OutSamplersOf = nullptr)
	{
		auto IsIdent = [](TCHAR C) { return FChar::IsAlnum(C) || C == TEXT('_'); };
		for (int32 At = Wgsl.Find(TEXT("texture"), ESearchCase::CaseSensitive); At != INDEX_NONE;
			At = Wgsl.Find(TEXT("texture"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 7))
		{
			if (At > 0 && IsIdent(Wgsl[At - 1]))
			{
				continue;
			}
			const bool bGather = FCString::Strncmp(*Wgsl + At + 7, TEXT("Gather"), 6) == 0;
			if (!bGather && FCString::Strncmp(*Wgsl + At + 7, TEXT("Sample"), 6) != 0)
			{
				continue;
			}
			int32 Cursor = At + 7;
			while (Cursor < Wgsl.Len() && IsIdent(Wgsl[Cursor])) { ++Cursor; }
			while (Cursor < Wgsl.Len() && FChar::IsWhitespace(Wgsl[Cursor])) { ++Cursor; }
			if (Cursor >= Wgsl.Len() || Wgsl[Cursor] != TEXT('('))
			{
				continue;   // a name that starts like the builtins, not a call
			}
			// the first three arguments as written (nested brackets kept)
			FString Args[3];
			int32 NumArgs = 0;
			int32 Depth = 0;
			int32 ArgStart = Cursor + 1;
			for (int32 Index = Cursor + 1; Index < Wgsl.Len() && NumArgs < 3; ++Index)
			{
				const TCHAR C = Wgsl[Index];
				if (C == TEXT('(') || C == TEXT('[')) { ++Depth; }
				else if ((C == TEXT(')') || C == TEXT(']')) && Depth > 0) { --Depth; }
				else if ((C == TEXT(',') || C == TEXT(')')) && Depth == 0)
				{
					Args[NumArgs++] = Wgsl.Mid(ArgStart, Index - ArgStart).TrimStartAndEnd();
					ArgStart = Index + 1;
					if (C == TEXT(')')) { break; }
				}
			}
			const int32 First = bGather && NumArgs == 3 && !Textures.Contains(Args[0]) ? 1 : 0;
			if (First + 1 >= NumArgs || !Textures.Contains(Args[First]) || !Samplers.Contains(Args[First + 1]))
			{
				return false;
			}
			Out.Add(Args[First]);
			if (OutSamplersOf)
			{
				OutSamplersOf->FindOrAdd(Args[First]).Add(Args[First + 1]);
			}
		}
		return true;
	}

	/**
	 * WebGPU binds at most maxStorageBuffersPerShaderStage storage buffers per stage, and the desktop adapters of the browsers
	 * report 16 (the device asks for what the adapter has). Compute shaders can declare more: a Niagara simulation with a
	 * skeletal mesh data interface binds 17-21, the hair strands interpolation 17-18. Such a shader reads some of its read-only
	 * arrays through one gathered binding instead: before the dispatch the RHI copies the bound range of each of them into one
	 * storage buffer, behind a header of (word offset, word count) pairs, one pair per gathered array, and the shader's loads
	 * from those arrays become loads from that buffer (an index past the array's end reads zero, as WebGPU allows; an empty
	 * array reads zero, never the next array's words). Candidates are read-only arrays of
	 * 32-bit scalars or vectors that the shader only indexes or takes the length of, or reads through Tint's pointer lets
	 * (`let P = &(Name.Field[i]);` used only as `*(P)`, which the gather turns into a load at the let). Arrays without pointer
	 * lets go first, then the least used, as they cost the fewest extra loads. Returns the number of gathered arrays: 0 when the stage is within the limit, -1 when too few arrays
	 * qualify (OutWhy says why; the text is unchanged).
	 */
	namespace Gather
	{
		bool IsIdentifierChar(TCHAR C)
		{
			return FChar::IsAlnum(C) || C == TEXT('_');
		}

		/** Whole-word occurrences of Name (not after an identifier character or a '.', not before an identifier character) */
		int32 CountWord(const FString& Text, const FString& Name)
		{
			int32 Count = 0;
			for (int32 At = Text.Find(Name, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Text.Find(Name, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Name.Len()))
			{
				const bool bStart = At == 0 || (!IsIdentifierChar(Text[At - 1]) && Text[At - 1] != TEXT('.'));
				const bool bEnd = At + Name.Len() >= Text.Len() || !IsIdentifierChar(Text[At + Name.Len()]);
				Count += bStart && bEnd ? 1 : 0;
			}
			return Count;
		}

		/** Where an index access `Name.Field[` starts at At, as a value (not after `&` or `&(`, which take its address) */
		bool IsValueAccess(const FString& Text, int32 At)
		{
			if (At > 0 && (IsIdentifierChar(Text[At - 1]) || Text[At - 1] == TEXT('.')))
			{
				return false;
			}
			int32 Before = At - 1;
			while (Before >= 0 && Text[Before] == TEXT(' ')) { --Before; }
			if (Before >= 0 && Text[Before] == TEXT('('))
			{
				--Before;
				while (Before >= 0 && Text[Before] == TEXT(' ')) { --Before; }
			}
			return !(Before >= 0 && Text[Before] == TEXT('&'));
		}

		/** The element type of `struct S { Field : array<T>, }` when T is a 32-bit scalar or a vector of them: its words per element */
		bool ArrayStruct(const FString& Wgsl, const FString& Struct, FString& OutField, FString& OutType, int32& OutWords, int32& OutComponents)
		{
			const FString Head = TEXT("struct ") + Struct + TEXT(" {");
			int32 At = Wgsl.Find(Head, ESearchCase::CaseSensitive);
			while (At != INDEX_NONE && At > 0 && IsIdentifierChar(Wgsl[At - 1]))
			{
				At = Wgsl.Find(Head, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Head.Len());
			}
			const int32 Close = At == INDEX_NONE ? INDEX_NONE : Wgsl.Find(TEXT("}"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Head.Len());
			if (Close == INDEX_NONE)
			{
				return false;
			}
			FString Body = Wgsl.Mid(At + Head.Len(), Close - At - Head.Len()).TrimStartAndEnd();
			Body.RemoveFromEnd(TEXT(","));
			FString Field, Type;
			if (Body.Contains(TEXT(",")) || Body.Contains(TEXT("@")) || !Body.Split(TEXT(":"), &Field, &Type))
			{
				return false;   // more than one member, or a member attribute (@size, @align, @stride)
			}
			Field.TrimStartAndEndInline();
			Type.TrimStartAndEndInline();
			if (!Type.StartsWith(TEXT("array<")) || !Type.EndsWith(TEXT(">")))
			{
				return false;
			}
			const FString Element = Type.Mid(6, Type.Len() - 7);
			for (const TCHAR* Scalar : { TEXT("u32"), TEXT("i32"), TEXT("f32") })
			{
				if (Element == Scalar)
				{
					OutField = Field; OutType = Element; OutWords = 1; OutComponents = 1;
					return true;
				}
				for (int32 N = 2; N <= 4; ++N)
				{
					if (Element == FString::Printf(TEXT("vec%d<%s>"), N, Scalar))
					{
						OutField = Field; OutType = Element; OutWords = N == 3 ? 4 : N; OutComponents = N;   // vec3 arrays have a 16-byte stride
						return true;
					}
				}
			}
			return false;
		}

		struct FCandidate
		{
			int32 TableIndex = INDEX_NONE;
			FDecl Decl;
			FString Field;
			FString Type;
			int32 Words = 1;
			int32 Components = 1;
			int32 Uses = 0;
			/** Tint's pointer lets into the array (`let P = &(Name.Field[i]);`, read only as `*(P)`) */
			TArray<FString> Pointers;
		};
	}

	int32 GatherReadOnlyStorageBuffers(FString& Wgsl, TArray<FWebGPUShaderBinding>& Table, int32 MaxStorageBuffers, FString& OutWhy)
	{
		using namespace Gather;
		int32 NumStorage = 0;
		uint32 MaxBinding = 0;
		for (const FWebGPUShaderBinding& Entry : Table)
		{
			NumStorage += Entry.Kind == EWebGPUBindingKind::StorageBuffer || Entry.Kind == EWebGPUBindingKind::StorageBufferRead ? 1 : 0;
			MaxBinding = FMath::Max<uint32>(MaxBinding, Entry.Binding);
		}
		if (NumStorage <= MaxStorageBuffers || Table.Num() == 0)
		{
			return 0;
		}
		const int32 Needed = NumStorage - MaxStorageBuffers + 1;   // the gathered binding takes one slot
		const uint32 Group = Table[0].Group;
		TArray<FCandidate> Candidates;
		for (const FDecl& Decl : ParseDeclarations(Wgsl))
		{
			const int32 Index = Table.IndexOfByPredicate([&Decl](const FWebGPUShaderBinding& B) { return B.Group == Decl.Group && B.Binding == Decl.Binding; });
			if (Index == INDEX_NONE || Table[Index].Kind != EWebGPUBindingKind::StorageBufferRead || Decl.AddressSpace != TEXT("storage, read"))
			{
				continue;
			}
			FCandidate Candidate;
			Candidate.TableIndex = Index;
			Candidate.Decl = Decl;
			if (!ArrayStruct(Wgsl, Decl.Type, Candidate.Field, Candidate.Type, Candidate.Words, Candidate.Components))
			{
				continue;
			}
			// every use of the variable is an indexed load or its length
			const FString Access = Decl.Name + TEXT(".") + Candidate.Field + TEXT("[");
			int32 Loads = 0;
			for (int32 At = Wgsl.Find(Access, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Wgsl.Find(Access, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Access.Len()))
			{
				Loads += IsValueAccess(Wgsl, At) ? 1 : 0;
			}
			int32 LengthCount = 0;
			for (const FString& Form : { TEXT("arrayLength(&(") + Decl.Name + TEXT(".") + Candidate.Field + TEXT("))"), TEXT("arrayLength(&") + Decl.Name + TEXT(".") + Candidate.Field + TEXT(")") })
			{
				for (int32 At = Wgsl.Find(Form, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Wgsl.Find(Form, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Form.Len()))
				{
					++LengthCount;
				}
			}
			// Tint's pointer lets into the array, `let P = &(Name.Field[i]);` read only as `*(P)` (GPU Scene's loads in the instance
			// culling shaders): the buffer is read-only, so the let can load the value instead. Each P must be used nowhere else
			// (a short name reused in another function for anything other than this array's pointer leaves the array ungathered)
			const FString PointerForm = TEXT(" = &(") + Access;
			int32 PointerLets = 0;
			bool bPointersReadOnly = true;
			for (int32 At = Wgsl.Find(PointerForm, ESearchCase::CaseSensitive); At != INDEX_NONE && bPointersReadOnly; At = Wgsl.Find(PointerForm, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + PointerForm.Len()))
			{
				int32 NameStart = At;
				while (NameStart > 0 && IsIdentifierChar(Wgsl[NameStart - 1]))
				{
					--NameStart;
				}
				if (NameStart == At || NameStart < 4 || !Wgsl.Mid(NameStart - 4, 4).Equals(TEXT("let "), ESearchCase::CaseSensitive) || (NameStart > 4 && IsIdentifierChar(Wgsl[NameStart - 5])))
				{
					bPointersReadOnly = false;
					break;
				}
				++PointerLets;
				// WGSL names are case-sensitive (FString's AddUnique and == are not)
				const FString Pointer = Wgsl.Mid(NameStart, At - NameStart);
				if (!Candidate.Pointers.ContainsByPredicate([&Pointer](const FString& P) { return P.Equals(Pointer, ESearchCase::CaseSensitive); }))
				{
					Candidate.Pointers.Add(Pointer);
				}
			}
			int32 PointerLetsByName = 0;   // every let the scan found must be one of a listed name's
			for (const FString& Pointer : Candidate.Pointers)
			{
				if (!bPointersReadOnly)
				{
					break;
				}
				const FString Let = TEXT("let ") + Pointer + PointerForm;
				const FString Deref = TEXT("*(") + Pointer + TEXT(")");
				int32 Lets = 0, Derefs = 0;
				for (int32 At = Wgsl.Find(Let, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Wgsl.Find(Let, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Let.Len()))
				{
					Lets += At == 0 || !IsIdentifierChar(Wgsl[At - 1]) ? 1 : 0;
				}
				for (int32 At = Wgsl.Find(Deref, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Wgsl.Find(Deref, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Deref.Len()))
				{
					++Derefs;
				}
				bPointersReadOnly = CountWord(Wgsl, Pointer) == Lets + Derefs;
				PointerLetsByName += Lets;
			}
			bPointersReadOnly = bPointersReadOnly && PointerLetsByName == PointerLets;
			if (!bPointersReadOnly || CountWord(Wgsl, Decl.Name) != 1 + Loads + LengthCount + PointerLets)
			{
				continue;   // also passed by pointer, or used whole
			}
			Candidate.Uses = Loads + LengthCount + PointerLets;
			Candidates.Add(MoveTemp(Candidate));
		}
		if (Candidates.Num() < Needed || MaxBinding + 1 > 255)
		{
			OutWhy = FString::Printf(TEXT("%d storage buffers in one stage (WebGPU allows %d): %d read-only arrays can be gathered, %d are needed"),
				NumStorage, MaxStorageBuffers, Candidates.Num(), Needed);
			return -1;
		}
		// arrays read through pointer lets only after the others, so a shader the gather already covered keeps its gathered set
		Candidates.StableSort([](const FCandidate& A, const FCandidate& B) { return A.Pointers.IsEmpty() != B.Pointers.IsEmpty() ? A.Pointers.IsEmpty() : A.Uses < B.Uses; });
		Candidates.SetNum(Needed);

		const uint32 GatherBinding = MaxBinding + 1;
		FString Helpers = FString::Printf(TEXT("\nstruct UEGatherWords {\n  d : array<u32>,\n}\n\n@group(%uu) @binding(%uu) var<storage, read> ue_gather : UEGatherWords;\n"), Group, GatherBinding);
		for (int32 Slot = 0; Slot < Candidates.Num(); ++Slot)
		{
			const FCandidate& C = Candidates[Slot];
			// the declaration goes; its struct may stay unused
			const FString DeclLine = FString::Printf(TEXT("@group(%uu) @binding(%uu) var<storage, read> %s : %s;"), C.Decl.Group, C.Decl.Binding, *C.Decl.Name, *C.Decl.Type);
			if (Wgsl.ReplaceInline(*DeclLine, TEXT(""), ESearchCase::CaseSensitive) != 1)
			{
				OutWhy = TEXT("internal error: a gathered declaration was not found as Tint writes it: ") + DeclLine;
				return -1;
			}
			const FString Length = FString::Printf(TEXT("ue_gather_len_%d()"), Slot);
			Wgsl.ReplaceInline(*(TEXT("arrayLength(&(") + C.Decl.Name + TEXT(".") + C.Field + TEXT("))")), *Length, ESearchCase::CaseSensitive);
			Wgsl.ReplaceInline(*(TEXT("arrayLength(&") + C.Decl.Name + TEXT(".") + C.Field + TEXT(")")), *Length, ESearchCase::CaseSensitive);
			const FString Access = C.Decl.Name + TEXT(".") + C.Field + TEXT("[");
			// a pointer let becomes a let of the loaded value (its access is then an ordinary load, rewritten below)
			for (const FString& Pointer : C.Pointers)
			{
				Wgsl.ReplaceInline(*(TEXT("let ") + Pointer + TEXT(" = &(") + Access), *(TEXT("let ") + Pointer + TEXT(" = (") + Access), ESearchCase::CaseSensitive);
				Wgsl.ReplaceInline(*(TEXT("*(") + Pointer + TEXT(")")), *(TEXT("(") + Pointer + TEXT(")")), ESearchCase::CaseSensitive);
			}
			const FString Load = FString::Printf(TEXT("ue_gather_ld_%d(u32("), Slot);
			for (int32 At = Wgsl.Find(Access, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Wgsl.Find(Access, ESearchCase::CaseSensitive, ESearchDir::FromStart, At))
			{
				if (!IsValueAccess(Wgsl, At))
				{
					At += Access.Len();
					continue;
				}
				int32 Depth = 1, End = At + Access.Len();
				for (; End < Wgsl.Len() && Depth > 0; ++End)
				{
					Depth += Wgsl[End] == TEXT('[') ? 1 : (Wgsl[End] == TEXT(']') ? -1 : 0);
				}
				if (Depth != 0)
				{
					OutWhy = TEXT("internal error: an unbalanced index of ") + C.Decl.Name;
					return -1;
				}
				const FString Inner = Wgsl.Mid(At + Access.Len(), End - 1 - At - Access.Len());
				const FString Replacement = Load + Inner + TEXT("))");
				Wgsl = Wgsl.Left(At) + Replacement + Wgsl.Mid(End);
				At += Load.Len();   // the inner expression may index another gathered array
			}
			// the load: header words 2 * Slot (offset) and 2 * Slot + 1 (count). The address is clamped into the array and the
			// value selected to zero past its end, without a branch (the caller's uniformity stays as it was); an empty array
			// (count 0) so reads zero instead of the first word of the next array
			const bool bScalar = C.Components == 1;
			const FString Scalar = C.Type.Right(4).Left(3);   // u32, i32 or f32 of vecN<T>
			FString Words = TEXT("ue_gather.d[o]");
			for (int32 Component = 1; Component < C.Components; ++Component)
			{
				Words += FString::Printf(TEXT(", ue_gather.d[(o + %du)]"), Component);
			}
			const FString Raw = bScalar ? Words : FString::Printf(TEXT("vec%d<u32>(%s)"), C.Components, *Words);
			const FString Value = (bScalar ? C.Type == TEXT("u32") : Scalar == TEXT("u32")) ? Raw : FString::Printf(TEXT("bitcast<%s>(%s)"), *C.Type, *Raw);
			Helpers += FString::Printf(TEXT("\nfn ue_gather_len_%d() -> u32 {\n  return (ue_gather.d[%du] / %du);\n}\n"), Slot, 2 * Slot + 1, C.Words);
			Helpers += FString::Printf(TEXT("\nfn ue_gather_ld_%d(i : u32) -> %s {\n  let n = (ue_gather.d[%du] / %du);\n  let o = (ue_gather.d[%du] + (min(i, (max(n, 1u) - 1u)) * %du));\n  return select(%s(), %s, (i < n));\n}\n"),
				Slot, *C.Type, 2 * Slot + 1, C.Words, 2 * Slot, C.Words, *C.Type, *Value);

			FWebGPUShaderBinding& Entry = Table[C.TableIndex];
			Entry.Kind = EWebGPUBindingKind::StorageBufferGathered;
			Entry.UniformSize = uint32(Slot);
		}
		Wgsl += Helpers;
		FWebGPUShaderBinding& Gathered = Table.AddDefaulted_GetRef();
		Gathered.Group = uint8(Group);
		Gathered.Binding = uint8(GatherBinding);
		Gathered.Kind = EWebGPUBindingKind::StorageBufferGather;
		Gathered.UniformSize = uint32(Candidates.Num());
		OutWhy = FString::Printf(TEXT("%d storage buffers in one stage (WebGPU allows %d): %d read-only arrays read through one gathered binding"),
			NumStorage, MaxStorageBuffers, Candidates.Num());
		return Candidates.Num();
	}

	EPixelFormat StorageFormat(const FString& Texel)
	{
		struct FEntry { const TCHAR* Name; EPixelFormat Format; };
		static const FEntry Entries[] =
		{
			{ TEXT("rgba8unorm"), PF_R8G8B8A8 }, { TEXT("rgba8snorm"), PF_R8G8B8A8_SNORM }, { TEXT("rgba8uint"), PF_R8G8B8A8_UINT },
			{ TEXT("rgba16float"), PF_FloatRGBA }, { TEXT("rgba16uint"), PF_R16G16B16A16_UINT }, { TEXT("rgba16sint"), PF_R16G16B16A16_SINT },
			{ TEXT("rgba32float"), PF_A32B32G32R32F }, { TEXT("rgba32uint"), PF_R32G32B32A32_UINT },
			{ TEXT("r32float"), PF_R32_FLOAT }, { TEXT("r32uint"), PF_R32_UINT }, { TEXT("r32sint"), PF_R32_SINT },
			{ TEXT("rg32float"), PF_G32R32F }, { TEXT("rg32uint"), PF_R32G32_UINT },
			{ TEXT("bgra8unorm"), PF_B8G8R8A8 },
		};
		for (const FEntry& Entry : Entries)
		{
			if (Texel == Entry.Name)
			{
				return Entry.Format;
			}
		}
		return PF_Unknown;
	}

	/** Fills the WebGPU-side type of a binding from its WGSL declaration */
	bool DescribeFromWgsl(const FDecl& Decl, FWebGPUShaderBinding& Binding, FString& OutError)
	{
		const FString& T = Decl.Type;
		if (Decl.AddressSpace == TEXT("uniform"))
		{
			Binding.Kind = EWebGPUBindingKind::UniformBuffer;
			return true;
		}
		if (Decl.AddressSpace.StartsWith(TEXT("storage")))
		{
			Binding.Kind = Decl.AddressSpace.Contains(TEXT("read_write")) ? EWebGPUBindingKind::StorageBuffer : EWebGPUBindingKind::StorageBufferRead;
			return true;
		}
		if (T == TEXT("sampler"))
		{
			Binding.Kind = EWebGPUBindingKind::Sampler;
			return true;
		}
		if (T == TEXT("sampler_comparison"))
		{
			Binding.Kind = EWebGPUBindingKind::ComparisonSampler;
			return true;
		}
		auto Dimension = [](const FString& Name) -> EWebGPUTextureDim
		{
			if (Name.Contains(TEXT("cube_array"))) { return EWebGPUTextureDim::CubeArray; }
			if (Name.Contains(TEXT("cube"))) { return EWebGPUTextureDim::Cube; }
			if (Name.Contains(TEXT("2d_array"))) { return EWebGPUTextureDim::D2Array; }
			if (Name.Contains(TEXT("3d"))) { return EWebGPUTextureDim::D3; }
			if (Name.Contains(TEXT("1d"))) { return EWebGPUTextureDim::D1; }
			return EWebGPUTextureDim::D2;
		};
		if (T.StartsWith(TEXT("texture_storage_")))
		{
			Binding.Kind = EWebGPUBindingKind::StorageTexture;
			const int32 Open = T.Find(TEXT("<"));
			Binding.Dimension = Dimension(T.Left(Open));
			FString Texel = T.Mid(Open + 1);
			const FString Access = Texel.Mid(Texel.Find(TEXT(",")) + 1).Replace(TEXT(">"), TEXT("")).TrimStartAndEnd();
			Binding.bMultisampled = Access == TEXT("read_write") ? 2 : (Access == TEXT("read") ? 1 : 0);
			Texel = Texel.Left(Texel.Find(TEXT(","))).TrimStartAndEnd();
			Binding.StorageFormat = uint16(StorageFormat(Texel));
			return true;
		}
		if (T.StartsWith(TEXT("texture_depth_")))
		{
			Binding.Kind = EWebGPUBindingKind::SampledTexture;
			Binding.SampleType = EWebGPUSampleType::Depth;
			Binding.bMultisampled = T.Contains(TEXT("multisampled")) ? 1 : 0;
			Binding.Dimension = Dimension(T);
			return true;
		}
		if (T.StartsWith(TEXT("texture_")))
		{
			Binding.Kind = EWebGPUBindingKind::SampledTexture;
			Binding.bMultisampled = T.Contains(TEXT("multisampled")) ? 1 : 0;
			const int32 Open = T.Find(TEXT("<"));
			Binding.Dimension = Dimension(Open == INDEX_NONE ? T : T.Left(Open));
			const FString Sampled = Open == INDEX_NONE ? FString() : T.Mid(Open + 1).LeftChop(1).TrimStartAndEnd();
			Binding.SampleType = Sampled == TEXT("i32") ? EWebGPUSampleType::Sint : (Sampled == TEXT("u32") ? EWebGPUSampleType::Uint : EWebGPUSampleType::Float);
			return true;
		}
		OutError = FString::Printf(TEXT("unsupported WGSL binding type '%s' at @group(%u) @binding(%u)"), *T, Decl.Group, Decl.Binding);
		return false;
	}

	void VertexInputOf(const SpvReflectInterfaceVariable& Attribute, FWebGPUVertexInput& Out)
	{
		Out.Location = uint8(Attribute.location);
		Out.NumComponents = uint8(FMath::Clamp<uint32>(Attribute.numeric.vector.component_count, 1, 4));
		const SpvReflectTypeFlags Flags = Attribute.type_description ? Attribute.type_description->type_flags : 0;
		if (Flags & SPV_REFLECT_TYPE_FLAG_FLOAT)
		{
			Out.ComponentType = 0;
		}
		else
		{
			Out.ComponentType = Attribute.numeric.scalar.signedness ? 1 : 2;
		}
	}

	/**
	 * WGSL has no infinite or NaN constants (Tint asserts on one): 32-bit float constants that are not finite become the largest
	 * finite value of their sign (NaN becomes 0). UE writes infinity as asfloat(0x7F800000) for "no limit" sentinels, where the
	 * largest float behaves the same.
	 */
	void ClampNonFiniteConstants(TArray<uint32>& Spirv)
	{
		TSet<uint32> Float32Types;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0)
			{
				break;
			}
			if (Opcode == 22 /* OpTypeFloat */ && Count >= 3 && Spirv[Word + 2] == 32)
			{
				Float32Types.Add(Spirv[Word + 1]);
			}
			else if ((Opcode == 43 /* OpConstant */ || Opcode == 50 /* OpSpecConstant */) && Count == 4 && Float32Types.Contains(Spirv[Word + 1]))
			{
				uint32& Bits = Spirv[Word + 3];
				if ((Bits & 0x7F800000u) == 0x7F800000u)
				{
					Bits = (Bits & 0x007FFFFFu) ? 0u : ((Bits & 0x80000000u) | 0x7F7FFFFFu);
				}
			}
			Word += Count;
		}
	}

	/**
	 * DXC declares ImageGatherExtended when an image offset is not a literal at the front end (TemporalAA.usf passes a
	 * function's int2 PixelOffset to SampleLevel), and keeps the capability after inlining has made every offset a
	 * ConstOffset. Tint rejects the capability itself. An Offset operand that names a constant becomes a ConstOffset; when no
	 * Offset or ConstOffsets operand is left, the capability goes. Returns true when the module changed.
	 */
	bool DropImageGatherExtended(TArray<uint32>& Spirv)
	{
		constexpr uint32 CapabilityImageGatherExtended = 25;
		constexpr uint32 OperandConstOffset = 0x8, OperandOffset = 0x10, OperandConstOffsets = 0x20;
		// The image operands mask's word in each image instruction (OpImageSampleImplicitLod 87 .. OpImageWrite 99)
		auto MaskWord = [](uint32 Opcode) -> int32
		{
			switch (Opcode)
			{
			case 87: case 88: case 91: case 92: case 95: case 98: return 5;
			case 89: case 90: case 93: case 94: case 96: case 97: return 6;
			case 99: return 4;
			default: return 0;
			}
		};
		// The operand words that precede Offset: Bias, Lod (one each), Grad (two), ConstOffset (one)
		auto OffsetOperandWord = [](uint32 Mask) -> int32
		{
			return int32((Mask & 0x1) != 0) + int32((Mask & 0x2) != 0) + 2 * int32((Mask & 0x4) != 0) + int32((Mask & OperandConstOffset) != 0);
		};
		int32 CapabilityAt = INDEX_NONE;
		TSet<uint32> Constants;
		bool bNeeded = false, bChanged = false;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return false;
			}
			if (Opcode == 17 /* OpCapability */ && Spirv[Word + 1] == CapabilityImageGatherExtended)
			{
				CapabilityAt = Word;
			}
			else if ((Opcode == 43 /* OpConstant */ || Opcode == 44 /* OpConstantComposite */ || Opcode == 46 /* OpConstantNull */) && Count >= 3)
			{
				Constants.Add(Spirv[Word + 2]);
			}
			else if (Opcode >= 305 && Opcode <= 320)
			{
				// OpImageSparse*: not scanned for offsets, so the capability stays (Tint rejects sparse images anyway)
				bNeeded = true;
			}
			else if (const int32 At = MaskWord(Opcode); At && int32(Count) > At)
			{
				uint32& Mask = Spirv[Word + At];
				const int32 OffsetAt = At + 1 + OffsetOperandWord(Mask);
				if ((Mask & OperandOffset) && !(Mask & OperandConstOffset) && OffsetAt < int32(Count) && Constants.Contains(Spirv[Word + OffsetAt]))
				{
					// ConstOffset is the bit below Offset, so the operand keeps its position
					Mask = (Mask & ~OperandOffset) | OperandConstOffset;
					bChanged = true;
				}
				bNeeded |= (Mask & (OperandOffset | OperandConstOffsets)) != 0;
			}
			Word += Count;
		}
		if (CapabilityAt == INDEX_NONE || bNeeded)
		{
			return bChanged;
		}
		Spirv.RemoveAt(CapabilityAt, Spirv[CapabilityAt] >> 16);
		return true;
	}

	/**
	 * DXC leaves a storage image with no format it can infer (a RWTexture of float3, or a view the shader only writes)
	 * as Unknown and declares StorageImageWriteWithoutFormat / StorageImageReadWithoutFormat; Tint rejects both (1,298
	 * SF_WEBGPU_SM5 shaders in the sweep, Lumen's screen probes, TSR, the sky LUTs). WGSL needs a texel format, but the RHI
	 * rewrites each texture_storage_ declaration to the bound texture's format when it creates the pipeline
	 * (WebGPUBindGroups.cpp), so the module's format is a placeholder of the image's sampled type (float, int or uint).
	 * SPIR-V allows no two identical image types, so each Unknown image takes the first format of its type (rgba32, rgba16,
	 * r32, rg32, rgba8) that no other image type of the module has. The capabilities go once no Unknown storage image is
	 * left. Returns true when the module changed.
	 */
	bool GiveStorageImagesAFormat(TArray<uint32>& Spirv)
	{
		constexpr uint32 CapabilityReadWithoutFormat = 55, CapabilityWriteWithoutFormat = 56;
		constexpr uint32 FormatUnknown = 0;
		// SPIR-V ImageFormat candidates by sampled type: Rgba32f Rgba16f R32f Rg32f Rgba8 Rgba8Snorm; Rgba32i Rgba16i R32i
		// Rg32i Rgba8i; Rgba32ui Rgba16ui R32ui Rg32ui Rgba8ui
		static const TArray<uint32> FloatFormats = { 1, 2, 3, 6, 4, 5 }, IntFormats = { 21, 22, 24, 25, 23 }, UintFormats = { 30, 31, 33, 35, 32 };
		TMap<uint32, const TArray<uint32>*> ScalarFormats; // OpTypeFloat / OpTypeInt result id -> its candidates
		TArray<int32> Capabilities, Images;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return false;
			}
			if (Opcode == 17 /* OpCapability */ && (Spirv[Word + 1] == CapabilityReadWithoutFormat || Spirv[Word + 1] == CapabilityWriteWithoutFormat))
			{
				Capabilities.Add(Word);
			}
			else if (Opcode == 22 /* OpTypeFloat */ && Count >= 3)
			{
				ScalarFormats.Add(Spirv[Word + 1], &FloatFormats);
			}
			else if (Opcode == 21 /* OpTypeInt */ && Count >= 4)
			{
				ScalarFormats.Add(Spirv[Word + 1], Spirv[Word + 3] ? &IntFormats : &UintFormats);
			}
			else if (Opcode == 25 /* OpTypeImage */ && Count >= 9)
			{
				Images.Add(Word);
			}
			Word += Count;
		}
		// An image type's operands without its result id: two declarations with the same signature are a duplicate
		auto Signature = [&Spirv](int32 Word) { return TArray<uint32>(&Spirv[Word + 2], int32(Spirv[Word] >> 16) - 2); };
		auto IsUnknownStorage = [&Spirv](int32 Word) { return Spirv[Word + 7] == 2 /* storage */ && Spirv[Word + 8] == FormatUnknown; };
		TArray<TArray<uint32>> Used;
		for (const int32 Word : Images)
		{
			if (!IsUnknownStorage(Word))
			{
				Used.Add(Signature(Word));
			}
		}
		bool bChanged = false, bUnknownLeft = false;
		for (const int32 Word : Images)
		{
			if (!IsUnknownStorage(Word))
			{
				continue;
			}
			const TArray<uint32>* const* Candidates = ScalarFormats.Find(Spirv[Word + 2]);
			bool bFound = false;
			for (const uint32 Format : Candidates ? **Candidates : TArray<uint32>())
			{
				Spirv[Word + 8] = Format;
				if (!Used.Contains(Signature(Word)))
				{
					Used.Add(Signature(Word));
					bFound = true;
					break;
				}
			}
			if (bFound)
			{
				bChanged = true;
			}
			else
			{
				Spirv[Word + 8] = FormatUnknown;
				bUnknownLeft = true;
			}
		}
		if (bUnknownLeft)
		{
			return bChanged;
		}
		for (int32 Index = Capabilities.Num() - 1; Index >= 0; --Index)
		{
			Spirv.RemoveAt(Capabilities[Index], Spirv[Capabilities[Index]] >> 16);
			bChanged = true;
		}
		return bChanged;
	}

	/** Function-body opcodes that have no result type and id (every other function instruction has its type in word 1 and its
	 *  id in word 2): line info, stores and copies, control flow and merges, barriers, atomic store, image write, primitives,
	 *  interlocks, demote and terminate */
	bool HasNoTypedResult(uint32 Opcode)
	{
		switch (Opcode)
		{
		case 0: case 8: case 56: case 62: case 63: case 64: case 99: case 218: case 219: case 220: case 221: case 224: case 225:
		case 228: case 246: case 247: case 248: case 249: case 250: case 251: case 252: case 253: case 254: case 255: case 256:
		case 257: case 317: case 4416: case 5364: case 5365: case 5380: case 5630:
			return true;
		default:
			return false;
		}
	}

	/** The words of one instruction: its opcode and word count first */
	void AppendInstruction(TArray<uint32>& Out, uint32 Opcode, std::initializer_list<uint32> Operands)
	{
		Out.Add((uint32(Operands.size() + 1) << 16) | Opcode);
		Out.Append(Operands);
	}

	/**
	 * Tint's SPIR-V reader loses a value that a loop body defines inside a nested construct when the back edge carries it to
	 * the loop header (an OpPhi of the header whose value from the continue construct is defined elsewhere in the body): the
	 * exit_loop and the next_iteration then name the loop's own result, an internal compiler error ("exit_loop: %N is not in
	 * scope"; GPU feedback compaction's BuildFeedbackHashTableCS, whose linear-probing loop returns the bucket it stopped at).
	 * On that failure the module is compiled again with each such value carried through a function variable: stored right
	 * after its definition, loaded at the start of the back-edge block. The same values, one store and one load more. Returns
	 * the values carried.
	 */
	int32 CarryLoopValuesThroughVariables(TArray<uint32>& Spirv)
	{
		struct FDef { int32 Word; uint32 Type; uint32 Block; bool bPhi; };
		struct FBlock { int32 Label; int32 AfterPhis; int32 Function; };
		TMap<uint32, uint32> FunctionPointer; // type -> OpTypePointer Function
		TMap<uint32, FDef> Defs;              // function-body result -> its definition
		TMap<uint32, FBlock> Blocks;          // label -> its block
		TArray<int32> EntryInsert;            // per function: where its entry block's variables end
		TArray<TPair<uint32, int32>> Headers; // loop header label, word of the OpLoopMerge
		int32 FirstFunction = INDEX_NONE, Function = -1;
		uint32 Block = 0;
		bool bEntry = false;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return 0;
			}
			if (Opcode == 54 /* OpFunction */)
			{
				FirstFunction = FirstFunction == INDEX_NONE ? Word : FirstFunction;
				++Function;
				EntryInsert.Add(INDEX_NONE);
				bEntry = true;
				Block = 0;
			}
			else if (Function < 0)
			{
				if (Opcode == 32 /* OpTypePointer */ && Count == 4 && Spirv[Word + 2] == 7 /* Function */)
				{
					FunctionPointer.Add(Spirv[Word + 3], Spirv[Word + 1]);
				}
			}
			else if (Opcode == 248 /* OpLabel */ && Count >= 2)
			{
				if (Block != 0)
				{
					bEntry = false;
				}
				Block = Spirv[Word + 1];
				Blocks.Add(Block, { Word, Word + int32(Count), Function });
				if (bEntry)
				{
					EntryInsert[Function] = Word + int32(Count);
				}
			}
			else if (Block != 0)
			{
				FBlock& Current = Blocks[Block];
				if (Opcode == 245 /* OpPhi */ && Current.AfterPhis == Word)
				{
					Current.AfterPhis = Word + int32(Count);
				}
				if (Opcode == 59 /* OpVariable */ && bEntry && EntryInsert[Function] == Word)
				{
					EntryInsert[Function] = Word + int32(Count);
				}
				if (Opcode == 246 /* OpLoopMerge */)
				{
					Headers.Add({ Block, Word });
				}
				if (!HasNoTypedResult(Opcode) && Count >= 3)
				{
					if (Defs.Contains(Spirv[Word + 2]))
					{
						return 0; // not a module this pass reads correctly
					}
					Defs.Add(Spirv[Word + 2], { Word, Spirv[Word + 1], Block, Opcode == 245 });
				}
			}
			Word += Count;
		}
		if (FirstFunction == INDEX_NONE || Headers.Num() == 0)
		{
			return 0;
		}

		uint32 Bound = Spirv[3];
		TArray<uint32> Globals;
		TMap<int32, TArray<uint32>> InsertBefore; // word -> instructions placed before it
		TMap<uint32, uint32> Carried;             // value -> its variable
		TMap<TPair<uint32, uint32>, uint32> Loaded; // (value, block) -> the value loaded there
		int32 Count = 0;
		for (const TPair<uint32, int32>& Header : Headers)
		{
			const FBlock& HeaderBlock = Blocks[Header.Key];
			for (int32 Word = HeaderBlock.Label + int32(Spirv[HeaderBlock.Label] >> 16); Word < HeaderBlock.AfterPhis; Word += int32(Spirv[Word] >> 16))
			{
				const int32 Words = int32(Spirv[Word] >> 16);
				for (int32 Pair = 3; Pair + 1 < Words; Pair += 2)
				{
					const uint32 Value = Spirv[Word + Pair], Pred = Spirv[Word + Pair + 1];
					const FDef* Def = Defs.Find(Value);
					const FBlock* PredBlock = Blocks.Find(Pred);
					// The back edge comes from a block laid out after the header; the value is defined in the body, neither in
					// the header nor in the back-edge block itself
					if (!Def || !PredBlock || PredBlock->Label <= HeaderBlock.Label || PredBlock->Function != HeaderBlock.Function
						|| Def->Block == Pred || Def->Block == Header.Key || Blocks[Def->Block].Label <= HeaderBlock.Label)
					{
						continue;
					}
					uint32* Variable = Carried.Find(Value);
					if (!Variable)
					{
						uint32 Pointer = 0;
						if (const uint32* Found = FunctionPointer.Find(Def->Type))
						{
							Pointer = *Found;
						}
						else
						{
							Pointer = Bound++;
							FunctionPointer.Add(Def->Type, Pointer);
							AppendInstruction(Globals, 32 /* OpTypePointer */, { Pointer, 7u, Def->Type });
						}
						const uint32 NewVariable = Bound++;
						AppendInstruction(InsertBefore.FindOrAdd(EntryInsert[HeaderBlock.Function]), 59 /* OpVariable */, { Pointer, NewVariable, 7u });
						const int32 StoreAt = Def->bPhi ? Blocks[Def->Block].AfterPhis : Def->Word + int32(Spirv[Def->Word] >> 16);
						AppendInstruction(InsertBefore.FindOrAdd(StoreAt), 62 /* OpStore */, { NewVariable, Value });
						Variable = &Carried.Add(Value, NewVariable);
					}
					uint32& Load = Loaded.FindOrAdd({ Value, Pred });
					if (Load == 0)
					{
						Load = Bound++;
						AppendInstruction(InsertBefore.FindOrAdd(PredBlock->AfterPhis), 61 /* OpLoad */, { Def->Type, Load, *Variable });
					}
					Spirv[Word + Pair] = Load;
					++Count;
				}
			}
		}
		if (Count == 0)
		{
			return 0;
		}
		TArray<uint32> Out;
		Out.Reserve(Spirv.Num() + Globals.Num() + 64 * Count);
		Out.Append(Spirv.GetData(), FirstFunction);
		Out.Append(Globals);
		for (int32 Word = FirstFunction; Word < Spirv.Num(); Word += int32(Spirv[Word] >> 16))
		{
			if (const TArray<uint32>* Before = InsertBefore.Find(Word))
			{
				Out.Append(*Before);
			}
			Out.Append(&Spirv[Word], int32(Spirv[Word] >> 16));
		}
		Spirv = MoveTemp(Out);
		Spirv[3] = Bound;
		return Count;
	}

	/** Whether operand word Operand of the function-body instruction at Word is a literal, not an id: line info, extended
	 *  instruction numbers, memory access and image operand masks, composite and shuffle indices, switch case values, merge
	 *  controls, storage classes, function controls, group operations. Operands of other opcodes count as ids, which only
	 *  makes a caller that rejects unknown uses more cautious. */
	bool IsLiteralOperand(const TArray<uint32>& Spirv, int32 Word, uint32 Operand)
	{
		const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
		switch (Opcode)
		{
		case 8: // OpLine
			return Operand >= 2;
		case 12: // OpExtInst: type, result, set, instruction
			return Operand == 4;
		case 54: // OpFunction: type, result, control, function type
			return Operand == 3;
		case 59: // OpVariable: type, result, storage class, initializer
			return Operand == 3;
		case 61: // OpLoad: type, result, pointer, memory access...
			return Operand >= 4;
		case 62: case 63: // OpStore, OpCopyMemory: pointer, object/source, memory access...
			return Operand >= 3;
		case 79: // OpVectorShuffle: type, result, vector 1, vector 2, components...
			return Operand >= 5;
		case 81: // OpCompositeExtract: type, result, composite, indexes...
			return Operand >= 4;
		case 82: // OpCompositeInsert: type, result, object, composite, indexes...
			return Operand >= 5;
		case 87: case 88: case 91: case 92: case 95: case 98: // Sample(Proj)Implicit/ExplicitLod, Fetch, Read: mask after the coordinate
			return Operand == 5;
		case 89: case 90: case 93: case 94: case 96: case 97: // the Dref samples, Gather, DrefGather: mask after the reference or component
			return Operand == 6;
		case 99: // OpImageWrite: image, coordinate, texel, mask
			return Operand == 4;
		case 246: // OpLoopMerge: merge, continue, control...
			return Operand >= 3;
		case 247: // OpSelectionMerge: merge, control
			return Operand == 2;
		case 251: // OpSwitch: selector, default, (literal, label)...
			return Operand >= 3 && (Operand - 3) % 2 == 0;
		default:
			// OpGroupNonUniform reductions and ballot bit counts: type, result, scope, operation, ...
			return ((Opcode >= 349 && Opcode <= 366) || Opcode == 342) && Operand == 4 && Count > 4;
		}
	}

	/**
	 * An atomic on one component of a structured buffer of vectors (InterlockedAdd(Buffer[0].x, ...): GPU feedback
	 * compaction's CompactFeedbackHashTableCS counts its output in the first uint2) has no WGSL form: WGSL atomics are scalar
	 * atomic<u32>/atomic<i32> types, and Tint's SPIR-V reader stops with an internal compiler error ("Switch() matched no
	 * cases", vector_element_pointer.cc). On that failure the module is compiled again with every buffer of that vector type
	 * as a buffer of its 32-bit components: Buffer[i].c becomes Buffer[i * N + c], a vector load or store becomes N scalar
	 * ones, OpArrayLength is divided by N. The bytes the shader reads and writes are the same; the WebGPU binding is the same
	 * byte range. Returns the buffers rewritten, 0 when the module has a use this pass does not handle (left unchanged).
	 */
	int32 ScalarizeAtomicVectorBuffers(TArray<uint32>& Spirv)
	{
		TSet<uint32> Int32Types;
		TMap<uint32, TPair<uint32, uint32>> Vectors;      // 32-bit integer vector -> (component type, component count)
		TMap<uint32, uint32> RuntimeArrays;               // runtime array -> its element
		TMap<uint32, int32> StrideWord;                   // runtime array -> the word of its ArrayStride literal
		TMap<uint32, uint32> StructArray;                 // single-member struct -> its runtime array member
		TMap<uint32, TPair<uint32, uint32>> Pointers;     // pointer -> (storage class, pointee)
		TMap<TPair<uint32, uint32>, uint32> PointerOf;    // (storage class, pointee) -> pointer
		TMap<uint32, uint32> Variables;                   // Uniform or StorageBuffer variable -> its pointer type
		TMap<uint32, uint32> TypeOf;                      // result -> its type
		TMap<TPair<uint32, uint32>, uint32> IntConstants; // (type, value) -> constant
		TMap<uint32, int32> AccessChains;                 // access chain result -> its word
		TArray<uint32> AtomicPointers;
		int32 FirstFunction = INDEX_NONE;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return 0;
			}
			if (Opcode == 54 /* OpFunction */ && FirstFunction == INDEX_NONE)
			{
				FirstFunction = Word;
			}
			if (FirstFunction == INDEX_NONE)
			{
				switch (Opcode)
				{
				case 71: // OpDecorate %id ArrayStride n
					if (Count == 4 && Spirv[Word + 2] == 6)
					{
						StrideWord.Add(Spirv[Word + 1], Word + 3);
					}
					break;
				case 21: // OpTypeInt
					if (Count == 4 && Spirv[Word + 2] == 32)
					{
						Int32Types.Add(Spirv[Word + 1]);
					}
					break;
				case 23: // OpTypeVector
					if (Count == 4 && Int32Types.Contains(Spirv[Word + 2]))
					{
						Vectors.Add(Spirv[Word + 1], { Spirv[Word + 2], Spirv[Word + 3] });
					}
					break;
				case 29: // OpTypeRuntimeArray
					if (Count == 3)
					{
						RuntimeArrays.Add(Spirv[Word + 1], Spirv[Word + 2]);
					}
					break;
				case 30: // OpTypeStruct
					if (Count == 3 && RuntimeArrays.Contains(Spirv[Word + 2]))
					{
						StructArray.Add(Spirv[Word + 1], Spirv[Word + 2]);
					}
					break;
				case 32: // OpTypePointer
					if (Count == 4)
					{
						Pointers.Add(Spirv[Word + 1], { Spirv[Word + 2], Spirv[Word + 3] });
						PointerOf.Add({ Spirv[Word + 2], Spirv[Word + 3] }, Spirv[Word + 1]);
					}
					break;
				case 43: // OpConstant
					if (Count == 4 && Int32Types.Contains(Spirv[Word + 1]))
					{
						IntConstants.Add({ Spirv[Word + 1], Spirv[Word + 3] }, Spirv[Word + 2]);
					}
					break;
				case 59: // OpVariable
					if (Count >= 4 && (Spirv[Word + 3] == 2 /* Uniform */ || Spirv[Word + 3] == 12 /* StorageBuffer */))
					{
						Variables.Add(Spirv[Word + 2], Spirv[Word + 1]);
					}
					break;
				default:
					break;
				}
			}
			else if (Opcode == 65 || Opcode == 66) // OpAccessChain, OpInBoundsAccessChain
			{
				AccessChains.Add(Spirv[Word + 2], Word);
			}
			else if (Opcode == 228 /* OpAtomicStore */ && Count >= 2)
			{
				AtomicPointers.Add(Spirv[Word + 1]);
			}
			else if (Opcode >= 227 && Opcode <= 242 && Count >= 4) // OpAtomicLoad .. OpAtomicXor: the pointer in word 3
			{
				AtomicPointers.Add(Spirv[Word + 3]);
			}
			if (FirstFunction == INDEX_NONE ? (Opcode >= 41 && Opcode <= 52) || Opcode == 59 || Opcode == 1 : !HasNoTypedResult(Opcode) && Count >= 3)
			{
				TypeOf.Add(Spirv[Word + 2], Spirv[Word + 1]);
			}
			Word += Count;
		}
		if (FirstFunction == INDEX_NONE || AtomicPointers.Num() == 0)
		{
			return 0;
		}

		// The vector element arrays of the buffers an atomic addresses one component of (a three-index access chain)
		auto ArrayOfVariable = [&](uint32 Variable) -> uint32
		{
			const uint32* Pointer = Variables.Find(Variable);
			const TPair<uint32, uint32>* Pointee = Pointer ? Pointers.Find(*Pointer) : nullptr;
			const uint32* Array = Pointee ? StructArray.Find(Pointee->Value) : nullptr;
			return Array ? *Array : 0u;
		};
		auto Scalarizable = [&](uint32 Array) -> bool
		{
			const TPair<uint32, uint32>* Vector = Vectors.Find(RuntimeArrays.FindRef(Array));
			const int32* Stride = StrideWord.Find(Array);
			return Vector && Stride && Vector->Value >= 2 && Vector->Value <= 4 && Spirv[*Stride] == 4 * Vector->Value;
		};
		TSet<uint32> Arrays;
		for (const uint32 Pointer : AtomicPointers)
		{
			const int32* Chain = AccessChains.Find(Pointer);
			if (Chain && (Spirv[*Chain] >> 16) == 7)
			{
				const uint32 Array = ArrayOfVariable(Spirv[*Chain + 3]);
				if (Array && Scalarizable(Array))
				{
					Arrays.Add(Array);
				}
			}
		}
		if (Arrays.Num() == 0)
		{
			return 0;
		}
		TMap<uint32, uint32> Affected; // variable -> its storage class
		for (const TPair<uint32, uint32>& Variable : Variables)
		{
			if (Arrays.Contains(ArrayOfVariable(Variable.Key)))
			{
				Affected.Add(Variable.Key, Pointers[Variable.Value].Key);
			}
		}

		// Every use of an affected variable must be an access chain to an element or a component, or OpArrayLength; every use
		// of an element pointer must be a whole-vector load or store
		TSet<uint32> ElementPointers;
		for (int32 Word = FirstFunction; Word < Spirv.Num(); Word += int32(Spirv[Word] >> 16))
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if ((Opcode == 65 || Opcode == 66) && Affected.Contains(Spirv[Word + 3]))
			{
				if (Count == 6)
				{
					ElementPointers.Add(Spirv[Word + 2]);
				}
				else if (Count != 7)
				{
					return 0;
				}
			}
		}
		for (int32 Word = FirstFunction; Word < Spirv.Num(); Word += int32(Spirv[Word] >> 16))
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			for (uint32 Operand = 1; Operand < Count; ++Operand)
			{
				if (IsLiteralOperand(Spirv, Word, Operand))
				{
					continue;
				}
				const uint32 Id = Spirv[Word + Operand];
				const bool bVariable = Affected.Contains(Id), bElement = ElementPointers.Contains(Id);
				if (!bVariable && !bElement)
				{
					continue;
				}
				const bool bChainBase = (Opcode == 65 || Opcode == 66) && Operand == 3;
				const bool bDefinition = (Opcode == 65 || Opcode == 66) && Operand == 2;
				const bool bAllowed = bVariable ? (bChainBase || (Opcode == 68 /* OpArrayLength */ && Operand == 3))
					: (bDefinition || (Opcode == 61 /* OpLoad */ && Operand == 3) || (Opcode == 62 /* OpStore */ && Operand == 1));
				if (!bAllowed)
				{
					return 0;
				}
			}
		}

		uint32 Bound = Spirv[3];
		TArray<uint32> Globals;
		auto Constant = [&](uint32 Type, uint32 Value) -> uint32
		{
			uint32& Id = IntConstants.FindOrAdd({ Type, Value });
			if (Id == 0)
			{
				Id = Bound++;
				AppendInstruction(Globals, 43 /* OpConstant */, { Type, Id, Value });
			}
			return Id;
		};
		auto Pointer = [&](uint32 StorageClass, uint32 Type) -> uint32
		{
			uint32& Id = PointerOf.FindOrAdd({ StorageClass, Type });
			if (Id == 0)
			{
				Id = Bound++;
				AppendInstruction(Globals, 32 /* OpTypePointer */, { Id, StorageClass, Type });
			}
			return Id;
		};
		// An integer constant's (type, value), or null for an id that is not one
		auto ConstantOf = [&](uint32 Id) -> const TPair<uint32, uint32>*
		{
			for (const TPair<TPair<uint32, uint32>, uint32>& Pair : IntConstants)
			{
				if (Pair.Value == Id)
				{
					return &Pair.Key;
				}
			}
			return nullptr;
		};
		struct FElement { uint32 Variable, First, Index, Vector; };
		TMap<uint32, FElement> Elements;
		TArray<uint32> Body;
		Body.Reserve(Spirv.Num() - FirstFunction + 256);
		// Index * N (+ Component): the element's first component, in the type of the element index
		auto ComponentIndex = [&](uint32 Index, uint32 Components, uint32 Component) -> uint32
		{
			const uint32 IndexType = TypeOf.FindRef(Index);
			const uint32 Scaled = Bound++;
			AppendInstruction(Body, 132 /* OpIMul */, { IndexType, Scaled, Index, Constant(IndexType, Components) });
			if (Component == 0)
			{
				return Scaled;
			}
			// OpIAdd takes operands of its result type: a component of another integer type is converted first (a constant is
			// made again in the index type, anything else is bitcast; both are 32-bit)
			uint32 Addend = Component;
			if (const TPair<uint32, uint32>* Known = ConstantOf(Component))
			{
				if (Known->Value == 0)
				{
					return Scaled;
				}
				const uint32 Value = Known->Value;
				Addend = Known->Key == IndexType ? Component : Constant(IndexType, Value);
			}
			else if (TypeOf.FindRef(Component) != IndexType)
			{
				Addend = Bound++;
				AppendInstruction(Body, 124 /* OpBitcast */, { IndexType, Addend, Component });
			}
			const uint32 Sum = Bound++;
			AppendInstruction(Body, 128 /* OpIAdd */, { IndexType, Sum, Scaled, Addend });
			return Sum;
		};
		for (int32 Word = FirstFunction; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			const uint32* StorageClass = (Opcode == 65 || Opcode == 66 || Opcode == 68) ? Affected.Find(Spirv[Word + 3]) : nullptr;
			if (StorageClass && Opcode != 68 && Count == 7)
			{
				// Buffer[i].c: Buffer[i * N + c]
				const uint32 Array = ArrayOfVariable(Spirv[Word + 3]);
				const uint32 N = Vectors[RuntimeArrays[Array]].Value;
				if (TypeOf.FindRef(Spirv[Word + 5]) == 0)
				{
					return 0;
				}
				const uint32 Index = ComponentIndex(Spirv[Word + 5], N, Spirv[Word + 6]);
				AppendInstruction(Body, Opcode, { Spirv[Word + 1], Spirv[Word + 2], Spirv[Word + 3], Spirv[Word + 4], Index });
			}
			else if (StorageClass && Opcode != 68)
			{
				// Buffer[i] (a whole vector): its loads and stores below
				if (TypeOf.FindRef(Spirv[Word + 5]) == 0)
				{
					return 0;
				}
				Elements.Add(Spirv[Word + 2], { Spirv[Word + 3], Spirv[Word + 4], Spirv[Word + 5], RuntimeArrays[ArrayOfVariable(Spirv[Word + 3])] });
			}
			else if (StorageClass)
			{
				// OpArrayLength counts components now
				const uint32 N = Vectors[RuntimeArrays[ArrayOfVariable(Spirv[Word + 3])]].Value;
				const uint32 Components = Bound++;
				AppendInstruction(Body, 68, { Spirv[Word + 1], Components, Spirv[Word + 3], Spirv[Word + 4] });
				AppendInstruction(Body, 134 /* OpUDiv */, { Spirv[Word + 1], Spirv[Word + 2], Components, Constant(Spirv[Word + 1], N) });
			}
			else if ((Opcode == 61 && Elements.Contains(Spirv[Word + 3])) || (Opcode == 62 && Elements.Contains(Spirv[Word + 1])))
			{
				const FElement& Element = Elements[Spirv[Word + (Opcode == 61 ? 3 : 1)]];
				const TPair<uint32, uint32> Vector = Vectors[Element.Vector];
				const uint32 ScalarPointer = Pointer(Affected[Element.Variable], Vector.Key);
				const uint32 First = ComponentIndex(Element.Index, Vector.Value, 0);
				const uint32 IndexType = TypeOf.FindRef(Element.Index);
				TArray<uint32> Components;
				for (uint32 Component = 0; Component < Vector.Value; ++Component)
				{
					uint32 At = First;
					if (Component > 0)
					{
						At = Bound++;
						AppendInstruction(Body, 128 /* OpIAdd */, { IndexType, At, First, Constant(IndexType, Component) });
					}
					const uint32 ComponentPointer = Bound++;
					AppendInstruction(Body, 65 /* OpAccessChain */, { ScalarPointer, ComponentPointer, Element.Variable, Element.First, At });
					if (Opcode == 61)
					{
						const uint32 Value = Bound++;
						AppendInstruction(Body, 61, { Vector.Key, Value, ComponentPointer });
						Components.Add(Value);
					}
					else
					{
						const uint32 Value = Bound++;
						AppendInstruction(Body, 81 /* OpCompositeExtract */, { Vector.Key, Value, Spirv[Word + 2], Component });
						AppendInstruction(Body, 62, { ComponentPointer, Value });
					}
				}
				if (Opcode == 61)
				{
					Body.Add(((3u + uint32(Components.Num())) << 16) | 80u /* OpCompositeConstruct */);
					Body.Append({ Spirv[Word + 1], Spirv[Word + 2] });
					Body.Append(Components);
				}
			}
			else
			{
				Body.Append(&Spirv[Word], Count);
			}
			Word += Count;
		}
		// The arrays: elements of the component type, four bytes apart
		for (const uint32 Array : Arrays)
		{
			for (int32 Word = 5; Word < FirstFunction; Word += int32(Spirv[Word] >> 16))
			{
				if ((Spirv[Word] & 0xFFFF) == 29 && Spirv[Word + 1] == Array)
				{
					Spirv[Word + 2] = Vectors[Spirv[Word + 2]].Key;
				}
			}
			Spirv[StrideWord[Array]] = 4;
		}
		Spirv.SetNum(FirstFunction);
		Spirv.Append(Globals);
		Spirv.Append(Body);
		Spirv[3] = Bound;
		return Arrays.Num();
	}

	/**
	 * Interpolation decorations as Tint and Vulkan's validation rules want them, in fragment shaders:
	 * - DXC keeps HLSL interpolation modifiers on system values (a noperspective SV_Position, for example) as NoPerspective,
	 *   Centroid or Sample on the built-in input. WGSL allows interpolation attributes only on inputs with a location, and Tint
	 *   stops with an internal compiler error. A built-in's value does not depend on them (the fragment position is always in
	 *   window coordinates), so they are dropped from built-ins.
	 * - An integer fragment input must be Flat (VUID-StandaloneSpirv-Flat-04744), built-ins such as SV_SampleIndex included;
	 *   Tint validates the module and rejects one without it. The missing Flat is added (integers are not interpolated).
	 * Returns the number of decorations dropped or added.
	 */
	int32 NormalizeFragmentInterpolation(TArray<uint32>& Spirv)
	{
		constexpr uint32 OpEntryPoint = 15, OpTypeInt = 21, OpTypeVector = 23, OpTypePointer = 32, OpVariable = 59, OpDecorate = 71;
		constexpr uint32 ExecutionModelFragment = 4, StorageClassInput = 1;
		constexpr uint32 DecorationBuiltIn = 11, NoPerspective = 13, Flat = 14, Centroid = 16, Sample = 17;
		TSet<uint32> FragmentInterface, BuiltIns, Flats, IntegerTypes;
		TMap<uint32, uint32> PointeeOf;
		TArray<TPair<uint32, uint32>> Inputs;   // pointer type, variable
		int32 FirstDecorate = INDEX_NONE;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return 0;
			}
			if (Opcode == OpEntryPoint && Count >= 4 && Spirv[Word + 1] == ExecutionModelFragment)
			{
				// The name is a nul-terminated literal string from word 3; the interface ids follow it
				int32 At = Word + 3;
				while (At < Word + int32(Count))
				{
					const uint32 Chars = Spirv[At++];
					if ((Chars & 0xFFu) == 0 || (Chars & 0xFF00u) == 0 || (Chars & 0xFF0000u) == 0 || (Chars & 0xFF000000u) == 0)
					{
						break;
					}
				}
				for (; At < Word + int32(Count); ++At)
				{
					FragmentInterface.Add(Spirv[At]);
				}
			}
			else if (Opcode == OpDecorate && Count >= 3)
			{
				FirstDecorate = FirstDecorate == INDEX_NONE ? Word : FirstDecorate;
				if (Spirv[Word + 2] == DecorationBuiltIn)
				{
					BuiltIns.Add(Spirv[Word + 1]);
				}
				else if (Spirv[Word + 2] == Flat)
				{
					Flats.Add(Spirv[Word + 1]);
				}
			}
			else if (Opcode == OpTypeInt && Count >= 2)
			{
				IntegerTypes.Add(Spirv[Word + 1]);
			}
			else if (Opcode == OpTypeVector && Count >= 3 && IntegerTypes.Contains(Spirv[Word + 2]))
			{
				IntegerTypes.Add(Spirv[Word + 1]);
			}
			else if (Opcode == OpTypePointer && Count >= 4)
			{
				PointeeOf.Add(Spirv[Word + 1], Spirv[Word + 3]);
			}
			else if (Opcode == OpVariable && Count >= 4 && Spirv[Word + 3] == StorageClassInput)
			{
				Inputs.Emplace(Spirv[Word + 1], Spirv[Word + 2]);
			}
			Word += Count;
		}
		if (FirstDecorate == INDEX_NONE || FragmentInterface.IsEmpty())
		{
			return 0;
		}
		TArray<uint32> NeedFlat;
		for (const TPair<uint32, uint32>& Input : Inputs)
		{
			const uint32* Pointee = PointeeOf.Find(Input.Key);
			if (Pointee && IntegerTypes.Contains(*Pointee) && FragmentInterface.Contains(Input.Value) && !Flats.Contains(Input.Value))
			{
				NeedFlat.Add(Input.Value);
			}
		}
		int32 Changed = 0;
		for (int32 Word = FirstDecorate; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Opcode == OpDecorate && Count == 3 && BuiltIns.Contains(Spirv[Word + 1]))
			{
				const uint32 Decoration = Spirv[Word + 2];
				if (Decoration == NoPerspective || Decoration == Centroid || Decoration == Sample)
				{
					Spirv.RemoveAt(Word, Count);
					++Changed;
					continue;
				}
			}
			Word += Count;
		}
		TArray<uint32> Added;
		for (uint32 Id : NeedFlat)
		{
			Added.Append({ (3u << 16) | OpDecorate, Id, Flat });
		}
		Spirv.Insert(Added, FirstDecorate);
		return Changed + NeedFlat.Num();
	}

	/**
	 * A store through a dynamic index into one element of a function variable's vector or small array, in a block that leaves a
	 * loop (a break to an enclosing loop's merge, or a return inside a loop), becomes a store with constant element addresses
	 * only: the whole vector (each lane selects its old value or the stored one), or every element of the array (each selects
	 * its old value or the stored one). Dawn's D3D12 backend compiles the WGSL with DXC -O3, which unrolls such a loop: each
	 * unrolled iteration's exit then carries its own element pointer to one shared store, and DXC merges the stores behind a
	 * pointer phi into the local array (%p = phi i32* [ %e0, ... ], ...; store i32 %v, i32* %p; the replace-and-break loop of
	 * AddToObjectGridCell in GlobalDistanceFieldObjectGrid.ush). AMD's DX12 driver compiler crashes on that DXIL (amdxc64.dll;
	 * the GPU process is lost seconds after load, UE-411441). The index is clamped to the last element as Tint's robustness
	 * clamps the original store (min(u32(index), N - 1)), so each lane and element ends with the value the original store gave
	 * it, in range or not. Vectors, and arrays of 2 to MaxArrayElements scalars or vectors. Returns the stores rewritten.
	 */
	int32 SelectDynamicLocalStores(TArray<uint32>& Spirv)
	{
		constexpr uint32 MaxArrayElements = 8;
		constexpr uint32 StorageFunction = 7;
		struct FComposite { uint32 Element; uint32 Count; bool bVector; };
		struct FStore { int32 Word; int32 Chain; uint32 Container; };
		TMap<uint32, uint32> IntSigned;                  // 32-bit OpTypeInt -> signedness
		TSet<uint32> Scalars;                            // OpTypeBool, OpTypeInt, OpTypeFloat
		TMap<uint32, FComposite> Composites;             // OpTypeVector, OpTypeArray of a constant length
		TMap<uint32, TArray<uint32>> Structs;            // OpTypeStruct -> member types
		TMap<uint32, TPair<uint32, uint32>> Pointers;    // OpTypePointer -> storage class, pointee
		TMap<TPair<uint32, uint32>, uint32> PointerOf;   // storage class, pointee -> OpTypePointer
		TMap<uint32, uint32> Constants;                  // 32-bit integer OpConstant -> value
		TMap<TPair<uint32, uint32>, uint32> ConstantOf;  // type, value -> OpConstant
		TMap<TPair<uint32, uint32>, uint32> VectorOf;    // component, count -> OpTypeVector
		uint32 Bool = 0, Uint = 0;
		TMap<uint32, uint32> ResultType;                 // function-body result -> its type
		TMap<uint32, int32> Chains;                      // OpAccessChain / OpInBoundsAccessChain result -> its word
		TArray<FStore> Stores;
		TArray<FStore> BlockStores;                      // the current block's candidates, kept if the block leaves a loop
		TArray<uint32> OpenLoops;                        // merge labels of the loops the current block is laid out in
		int32 FirstFunction = INDEX_NONE;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return 0;
			}
			if (Opcode == 54 /* OpFunction */)
			{
				FirstFunction = FirstFunction == INDEX_NONE ? Word : FirstFunction;
				OpenLoops.Reset();
			}
			else if (FirstFunction == INDEX_NONE)
			{
				switch (Opcode)
				{
				case 20: // OpTypeBool
					Bool = Spirv[Word + 1];
					Scalars.Add(Spirv[Word + 1]);
					break;
				case 21: // OpTypeInt: result, width, signedness
					Scalars.Add(Spirv[Word + 1]);
					if (Spirv[Word + 2] == 32)
					{
						IntSigned.Add(Spirv[Word + 1], Spirv[Word + 3]);
						Uint = Spirv[Word + 3] == 0 ? Spirv[Word + 1] : Uint;
					}
					break;
				case 22: // OpTypeFloat
					Scalars.Add(Spirv[Word + 1]);
					break;
				case 23: // OpTypeVector: result, component, count
					Composites.Add(Spirv[Word + 1], { Spirv[Word + 2], Spirv[Word + 3], true });
					VectorOf.Add({ Spirv[Word + 2], Spirv[Word + 3] }, Spirv[Word + 1]);
					break;
				case 28: // OpTypeArray: result, element, length
					if (const uint32* Length = Constants.Find(Spirv[Word + 3]))
					{
						Composites.Add(Spirv[Word + 1], { Spirv[Word + 2], *Length, false });
					}
					break;
				case 30: // OpTypeStruct: result, members
					Structs.Add(Spirv[Word + 1], TArray<uint32>(&Spirv[Word + 2], int32(Count) - 2));
					break;
				case 32: // OpTypePointer: result, storage class, pointee
					if (Count == 4)
					{
						Pointers.Add(Spirv[Word + 1], { Spirv[Word + 2], Spirv[Word + 3] });
						PointerOf.Add({ Spirv[Word + 2], Spirv[Word + 3] }, Spirv[Word + 1]);
					}
					break;
				case 43: // OpConstant: type, result, value
					if (Count == 4 && IntSigned.Contains(Spirv[Word + 1]))
					{
						Constants.Add(Spirv[Word + 2], Spirv[Word + 3]);
						ConstantOf.Add({ Spirv[Word + 1], Spirv[Word + 3] }, Spirv[Word + 2]);
					}
					break;
				default:
					break;
				}
			}
			else if (Opcode == 248 /* OpLabel */ && Count == 2)
			{
				// A loop's blocks are laid out after its header and before its merge block (SPIR-V's structured order)
				OpenLoops.Remove(Spirv[Word + 1]);
				BlockStores.Reset();
			}
			else if (Opcode == 249 /* OpBranch */ || Opcode == 253 /* OpReturn */ || Opcode == 254 /* OpReturnValue */)
			{
				// The block leaves a loop: a branch to an enclosing loop's merge (a break), or a return inside a loop
				if (Opcode != 249 || (Count == 2 && OpenLoops.Contains(Spirv[Word + 1])))
				{
					Stores.Append(BlockStores);
				}
				BlockStores.Reset();
			}
			else if (Opcode == 246 /* OpLoopMerge */ && Count >= 3)
			{
				OpenLoops.Add(Spirv[Word + 1]);
			}
			else if (Opcode == 62 /* OpStore */ && Count >= 3)
			{
				const int32* Chain = Chains.Find(Spirv[Word + 1]);
				if (!Chain || OpenLoops.Num() == 0)
				{
					Word += Count;
					continue;
				}
				const int32 ChainWord = *Chain;
				const uint32* BaseType = ResultType.Find(Spirv[ChainWord + 3]);
				const TPair<uint32, uint32>* Base = BaseType ? Pointers.Find(*BaseType) : nullptr;
				const int32 Indices = int32(Spirv[ChainWord] >> 16) - 4;
				if (!Base || Base->Key != StorageFunction || Indices < 1)
				{
					Word += Count;
					continue;
				}
				// The composite the last index selects in, through the chain's other indices (struct members by constant)
				uint32 Container = Base->Value;
				for (int32 Index = 0; Index + 1 < Indices && Container != 0; ++Index)
				{
					if (const FComposite* Outer = Composites.Find(Container))
					{
						Container = Outer->Element;
					}
					else if (const TArray<uint32>* Members = Structs.Find(Container))
					{
						const uint32* Member = Constants.Find(Spirv[ChainWord + 4 + Index]);
						Container = Member && *Member < uint32(Members->Num()) ? (*Members)[*Member] : 0;
					}
					else
					{
						Container = 0;
					}
				}
				const uint32 Last = Spirv[ChainWord + 4 + Indices - 1];
				const uint32* LastType = ResultType.Find(Last);
				const FComposite* Composite = Composites.Find(Container);
				const FComposite* ElementVector = Composite ? Composites.Find(Composite->Element) : nullptr;
				const bool bElement = Composite && (Composite->bVector || (Composite->Count >= 2 && Composite->Count <= MaxArrayElements
					&& (Scalars.Contains(Composite->Element) || (ElementVector && ElementVector->bVector))));
				// A dynamic 32-bit integer index (a constant one already addresses its element)
				if (bElement && LastType && IntSigned.Contains(*LastType) && !Constants.Contains(Last))
				{
					BlockStores.Add({ Word, ChainWord, Container });
				}
			}
			else if (!HasNoTypedResult(Opcode) && Count >= 3)
			{
				ResultType.Add(Spirv[Word + 2], Spirv[Word + 1]);
				if ((Opcode == 65 /* OpAccessChain */ || Opcode == 66 /* OpInBoundsAccessChain */) && Count >= 5)
				{
					Chains.Add(Spirv[Word + 2], Word);
				}
			}
			Word += Count;
		}
		if (FirstFunction == INDEX_NONE || Stores.Num() == 0)
		{
			return 0;
		}

		// Types and constants the rewrite needs, declared before the first function when the module has none
		uint32 Bound = Spirv[3];
		TArray<uint32> Globals;
		auto GetUint = [&]() -> uint32
		{
			if (Uint == 0)
			{
				Uint = Bound++;
				AppendInstruction(Globals, 21 /* OpTypeInt */, { Uint, 32u, 0u });
			}
			return Uint;
		};
		auto GetBool = [&]() -> uint32
		{
			if (Bool == 0)
			{
				Bool = Bound++;
				AppendInstruction(Globals, 20 /* OpTypeBool */, { Bool });
			}
			return Bool;
		};
		auto GetVector = [&](uint32 Component, uint32 Lanes) -> uint32
		{
			uint32& Vector = VectorOf.FindOrAdd({ Component, Lanes });
			if (Vector == 0)
			{
				Vector = Bound++;
				AppendInstruction(Globals, 23 /* OpTypeVector */, { Vector, Component, Lanes });
			}
			return Vector;
		};
		auto GetConstant = [&](uint32 Value) -> uint32
		{
			const uint32 Type = GetUint();
			uint32& Constant = ConstantOf.FindOrAdd({ Type, Value });
			if (Constant == 0)
			{
				Constant = Bound++;
				AppendInstruction(Globals, 43 /* OpConstant */, { Type, Constant, Value });
			}
			return Constant;
		};
		auto GetPointer = [&](uint32 Pointee) -> uint32
		{
			uint32& Pointer = PointerOf.FindOrAdd({ StorageFunction, Pointee });
			if (Pointer == 0)
			{
				Pointer = Bound++;
				AppendInstruction(Globals, 32 /* OpTypePointer */, { Pointer, StorageFunction, Pointee });
			}
			return Pointer;
		};
		TMap<uint32, uint32> Iotas; // lanes -> OpConstantComposite (0, 1, ...) of a uint vector

		TMap<int32, TArray<uint32>> Replace; // store word -> its replacement
		for (const FStore& Store : Stores)
		{
			const int32 ChainWord = Store.Chain;
			const int32 Indices = int32(Spirv[ChainWord] >> 16) - 4;
			const uint32 Base = Spirv[ChainWord + 3], Last = Spirv[ChainWord + 4 + Indices - 1], Value = Spirv[Store.Word + 2];
			const FComposite& Composite = Composites[Store.Container];
			TArray<uint32>& Out = Replace.Add(Store.Word);
			// The index as Tint's robustness clamps it: min(u32(index), N - 1)
			const uint32 Max = GetConstant(Composite.Count - 1);
			uint32 Index = Last;
			if (IntSigned[ResultType[Last]] != 0)
			{
				Index = Bound++;
				AppendInstruction(Out, 124 /* OpBitcast */, { GetUint(), Index, Last });
			}
			const uint32 InRange = Bound++, Clamped = Bound++;
			AppendInstruction(Out, 176 /* OpULessThan */, { GetBool(), InRange, Index, Max });
			AppendInstruction(Out, 169 /* OpSelect */, { GetUint(), Clamped, InRange, Index, Max });
			// The chain's indices before the last one, which name the vector or array
			TArray<uint32> Prefix(&Spirv[ChainWord + 4], Indices - 1);
			if (Composite.bVector)
			{
				uint32 Vector = Base;
				if (Indices > 1)
				{
					Vector = Bound++;
					Out.Add((uint32(4 + Prefix.Num()) << 16) | 65 /* OpAccessChain */);
					Out.Append({ GetPointer(Store.Container), Vector, Base });
					Out.Append(Prefix);
				}
				const uint32 Lanes = Composite.Count, UintVector = GetVector(GetUint(), Lanes), BoolVector = GetVector(GetBool(), Lanes);
				uint32& Iota = Iotas.FindOrAdd(Lanes);
				if (Iota == 0)
				{
					TArray<uint32> Lane;
					for (uint32 Element = 0; Element < Lanes; ++Element)
					{
						Lane.Add(GetConstant(Element));
					}
					Iota = Bound++;
					Globals.Add((uint32(3 + Lanes) << 16) | 44 /* OpConstantComposite */);
					Globals.Append({ UintVector, Iota });
					Globals.Append(Lane);
				}
				const uint32 Old = Bound++, Splat = Bound++, Lane = Bound++, Values = Bound++, New = Bound++;
				AppendInstruction(Out, 61 /* OpLoad */, { Store.Container, Old, Vector });
				Out.Add((uint32(3 + Lanes) << 16) | 80 /* OpCompositeConstruct */);
				Out.Append({ UintVector, Splat });
				for (uint32 Element = 0; Element < Lanes; ++Element) { Out.Add(Clamped); }
				AppendInstruction(Out, 170 /* OpIEqual */, { BoolVector, Lane, Splat, Iota });
				Out.Add((uint32(3 + Lanes) << 16) | 80 /* OpCompositeConstruct */);
				Out.Append({ Store.Container, Values });
				for (uint32 Element = 0; Element < Lanes; ++Element) { Out.Add(Value); }
				AppendInstruction(Out, 169 /* OpSelect */, { Store.Container, New, Lane, Values, Old });
				AppendInstruction(Out, 62 /* OpStore */, { Vector, New });
			}
			else
			{
				// Before SPIR-V 1.4 a vector select takes a vector condition: an element vector selects with the test splatted
				const FComposite* ElementVector = Composites.Find(Composite.Element);
				const uint32 ElementPointer = Spirv[ChainWord + 1];
				for (uint32 Element = 0; Element < Composite.Count; ++Element)
				{
					const uint32 Constant = GetConstant(Element);
					const uint32 Pointer = Bound++, Old = Bound++, Hit = Bound++, New = Bound++;
					Out.Add((uint32(5 + Prefix.Num()) << 16) | 65 /* OpAccessChain */);
					Out.Append({ ElementPointer, Pointer, Base });
					Out.Append(Prefix);
					Out.Add(Constant);
					AppendInstruction(Out, 61 /* OpLoad */, { Composite.Element, Old, Pointer });
					AppendInstruction(Out, 170 /* OpIEqual */, { GetBool(), Hit, Clamped, Constant });
					uint32 Condition = Hit;
					if (ElementVector)
					{
						Condition = Bound++;
						Out.Add((uint32(3 + ElementVector->Count) << 16) | 80 /* OpCompositeConstruct */);
						Out.Append({ GetVector(GetBool(), ElementVector->Count), Condition });
						for (uint32 Lane = 0; Lane < ElementVector->Count; ++Lane) { Out.Add(Hit); }
					}
					AppendInstruction(Out, 169 /* OpSelect */, { Composite.Element, New, Condition, Value, Old });
					AppendInstruction(Out, 62 /* OpStore */, { Pointer, New });
				}
			}
		}

		TArray<uint32> Result;
		Result.Reserve(Spirv.Num() + Globals.Num() + 64 * Stores.Num());
		Result.Append(Spirv.GetData(), FirstFunction);
		Result.Append(Globals);
		for (int32 Word = FirstFunction; Word < Spirv.Num(); Word += int32(Spirv[Word] >> 16))
		{
			if (const TArray<uint32>* Instead = Replace.Find(Word))
			{
				Result.Append(*Instead);
				continue;
			}
			Result.Append(&Spirv[Word], int32(Spirv[Word] >> 16));
		}
		Spirv = MoveTemp(Result);
		Spirv[3] = Bound;
		return Stores.Num();
	}

	/** Whether the module takes a pointer to a texel (OpTypePointer of storage class Image: an Interlocked* call on a RWTexture).
	 *  WGSL has no texture atomics, and Tint's SPIR-V reader stops at the type ("unhandled SPIR-V storage class: Image"). */
	bool UsesTextureAtomics(const TArray<uint32>& Spirv)
	{
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num() || Opcode == 54 /* OpFunction */)
			{
				return false;
			}
			if (Opcode == 32 /* OpTypePointer */ && Count == 4 && Spirv[Word + 2] == 11 /* Image */)
			{
				return true;
			}
			Word += Count;
		}
		return false;
	}

	/**
	 * DXC writes DeviceMemoryBarrierWithGroupSync and AllMemoryBarrierWithGroupSync as OpControlBarrier with a
	 * Device memory scope; Tint rejects that ("control barrier requires workgroup memory scope", Niagara's fused ribbon
	 * generation). WGSL's barriers all have workgroup scope, so the memory scope becomes the execution scope (Workgroup) and the
	 * semantics stay: Tint then emits workgroupBarrier, storageBarrier and textureBarrier per semantics bit. Cross-workgroup
	 * visibility at the barrier, which WGSL cannot express, is the difference. Returns the number of barriers narrowed.
	 */
	int32 NarrowBarrierMemoryScope(TArray<uint32>& Spirv)
	{
		constexpr uint32 ScopeDevice = 1, ScopeWorkgroup = 2;
		TMap<uint32, uint32> Constants;
		int32 NumNarrowed = 0;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return NumNarrowed;
			}
			if (Opcode == 43 /* OpConstant */ && Count == 4)
			{
				Constants.Add(Spirv[Word + 2], Spirv[Word + 3]);
			}
			else if (Opcode == 224 /* OpControlBarrier: execution, memory, semantics */ && Count == 4)
			{
				const uint32* Execution = Constants.Find(Spirv[Word + 1]);
				const uint32* Memory = Constants.Find(Spirv[Word + 2]);
				if (Execution && Memory && *Execution == ScopeWorkgroup && *Memory == ScopeDevice)
				{
					Spirv[Word + 2] = Spirv[Word + 1];
					++NumNarrowed;
				}
			}
			Word += Count;
		}
		return NumNarrowed;
	}

	/**
	 * Rewrites each OpMemoryBarrier (WGSL has no memory-only barrier) in a compute module as a Workgroup OpControlBarrier.
	 * Limits: non-uniform control flow is still rejected by Tint; a Device memory scope is written at Workgroup scope.
	 * Returns the barriers rewritten; OutDeviceScope counts the device-scope ones.
	 */
	int32 PromoteMemoryBarriers(TArray<uint32>& Spirv, int32& OutDeviceScope, int32* OutGroupSyncBarriers = nullptr)
	{
		constexpr uint32 OpEntryPoint = 15, OpTypeInt = 21, OpConstant = 43, OpControlBarrier = 224, OpMemoryBarrier = 225;
		constexpr uint32 ScopeDevice = 1, ScopeWorkgroup = 2, ExecutionModelGLCompute = 5;
		OutDeviceScope = 0;
		int32 NumGroupSync = 0;
		ON_SCOPE_EXIT
		{
			if (OutGroupSyncBarriers)
			{
				*OutGroupSyncBarriers = NumGroupSync;
			}
		};
		if (Spirv.Num() < 5)
		{
			return 0;
		}
		TMap<uint32, uint32> Constants;
		uint32 UintType = 0, WorkgroupScope = 0;
		int32 UintTypeWord = -1, NumBarriers = 0;
		bool bCompute = false;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return 0;
			}
			if (Opcode == OpEntryPoint && Count >= 2)
			{
				if (Spirv[Word + 1] != ExecutionModelGLCompute)
				{
					return 0;
				}
				bCompute = true;
			}
			else if (Opcode == OpTypeInt && Count == 4 && Spirv[Word + 2] == 32 && Spirv[Word + 3] == 0 && UintTypeWord < 0)
			{
				UintType = Spirv[Word + 1];
				UintTypeWord = Word;
			}
			else if (Opcode == OpConstant && Count == 4)
			{
				Constants.Add(Spirv[Word + 2], Spirv[Word + 3]);
				if (WorkgroupScope == 0 && UintTypeWord >= 0 && Spirv[Word + 1] == UintType && Spirv[Word + 3] == ScopeWorkgroup)
				{
					WorkgroupScope = Spirv[Word + 2];
				}
			}
			else if (Opcode == OpMemoryBarrier && Count == 3)
			{
				++NumBarriers;
			}
			else if (Opcode == OpControlBarrier && Count == 4)
			{
				++NumGroupSync;
			}
			Word += Count;
		}
		if (NumBarriers == 0 || UintTypeWord < 0 || !bCompute)
		{
			return 0;
		}
		const bool bAddScope = WorkgroupScope == 0;
		if (bAddScope)
		{
			WorkgroupScope = Spirv[3];   // the module's id bound: a new id
		}
		TArray<uint32> Out;
		Out.Reserve(Spirv.Num() + NumBarriers + 4);
		Out.Append(Spirv.GetData(), 5);
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Opcode == OpMemoryBarrier && Count == 3)
			{
				const uint32* Memory = Constants.Find(Spirv[Word + 1]);
				if (Memory && *Memory == ScopeDevice)
				{
					++OutDeviceScope;
				}
				Out.Append({ (4u << 16) | OpControlBarrier, WorkgroupScope, WorkgroupScope, Spirv[Word + 2] });
			}
			else
			{
				Out.Append(Spirv.GetData() + Word, int32(Count));
				if (bAddScope && Word == UintTypeWord)
				{
					// A constant follows its type in the types and constants section
					Out.Append({ (4u << 16) | OpConstant, UintType, WorkgroupScope, ScopeWorkgroup });
				}
			}
			Word += Count;
		}
		if (bAddScope)
		{
			Out[3] = WorkgroupScope + 1;
		}
		Spirv = MoveTemp(Out);
		return NumBarriers;
	}

	/**
	 * Tint evaluates constant expressions while it converts SPIR-V and rejects what WGSL forbids at compile time
	 * (`1.0 / 0.0` not representable, smoothstep with equal constant edges, normalize of a zero vector), where HLSL gives
	 * inf or NaN at run time: material graphs produce these (base pass, depth, velocity and Slate material shaders). On
	 * that failure the module is compiled again with every constant operand of float arithmetic and of GLSL.std.450 calls
	 * read from a private variable initialised to the constant, which Tint cannot fold. Returns the operands hidden.
	 */
	int32 HideConstantOperands(TArray<uint32>& Spirv)
	{
		if (Spirv.Num() < 5)
		{
			return 0;
		}
		// Operand words (from the opcode word) that may be constants: FNegate, FAdd, FSub, FMul, FDiv, FRem, FMod,
		// VectorTimesScalar, Dot; OpExtInst of GLSL.std.450 from word 5
		auto ArithmeticOperands = [](uint32 Opcode, uint32& OutFirst, uint32& OutLast) -> bool
		{
			switch (Opcode)
			{
			case 127: OutFirst = 3; OutLast = 3; return true;
			case 129: case 131: case 133: case 136: case 140: case 141: case 142: case 148: OutFirst = 3; OutLast = 4; return true;
			default: return false;
			}
		};
		TSet<uint32> FloatTypes;
		TMap<uint32, uint32> ConstantType; // constant id -> its float scalar or vector type
		TMap<uint32, uint32> PrivatePointer; // type -> OpTypePointer Private
		uint32 Glsl = 0;
		int32 FirstFunction = INDEX_NONE;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return 0;
			}
			if (Opcode == 11 /* OpExtInstImport */ && Count >= 3 && FCStringAnsi::Strncmp(reinterpret_cast<const ANSICHAR*>(&Spirv[Word + 2]), "GLSL.std.450", 12) == 0)
			{
				Glsl = Spirv[Word + 1];
			}
			else if (Opcode == 22 /* OpTypeFloat */)
			{
				FloatTypes.Add(Spirv[Word + 1]);
			}
			else if (Opcode == 23 /* OpTypeVector */ && Count >= 4 && FloatTypes.Contains(Spirv[Word + 2]))
			{
				FloatTypes.Add(Spirv[Word + 1]);
			}
			else if ((Opcode == 43 || Opcode == 44 || Opcode == 46) /* OpConstant, OpConstantComposite, OpConstantNull */ && Count >= 3 && FloatTypes.Contains(Spirv[Word + 1]))
			{
				ConstantType.Add(Spirv[Word + 2], Spirv[Word + 1]);
			}
			else if (Opcode == 32 /* OpTypePointer */ && Count == 4 && Spirv[Word + 2] == 6 /* Private */)
			{
				PrivatePointer.Add(Spirv[Word + 3], Spirv[Word + 1]);
			}
			else if (Opcode == 54 /* OpFunction */ && FirstFunction == INDEX_NONE)
			{
				FirstFunction = Word;
			}
			Word += Count;
		}
		if (FirstFunction == INDEX_NONE || ConstantType.Num() == 0)
		{
			return 0;
		}
		uint32 Bound = Spirv[3];
		TArray<uint32> Globals; // new pointer types and variables, placed before the first function
		TMap<uint32, uint32> Variables; // constant -> private variable
		auto VariableFor = [&](uint32 Constant) -> uint32
		{
			if (const uint32* Existing = Variables.Find(Constant))
			{
				return *Existing;
			}
			const uint32 Type = ConstantType[Constant];
			uint32 Pointer = 0;
			if (const uint32* Found = PrivatePointer.Find(Type))
			{
				Pointer = *Found;
			}
			else
			{
				Pointer = Bound++;
				PrivatePointer.Add(Type, Pointer);
				Globals.Append({ (4u << 16) | 32u, Pointer, 6u, Type });
			}
			const uint32 Variable = Bound++;
			Globals.Append({ (5u << 16) | 59u, Pointer, Variable, 6u, Constant });
			Variables.Add(Constant, Variable);
			return Variable;
		};
		TArray<uint32> Body;
		Body.Reserve(Spirv.Num() - FirstFunction + 1024);
		int32 Hidden = 0;
		for (int32 Word = FirstFunction; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			uint32 First = 0, Last = 0;
			bool bCandidate = ArithmeticOperands(Opcode, First, Last);
			if (Opcode == 12 /* OpExtInst */ && Count >= 5 && Glsl != 0 && Spirv[Word + 3] == Glsl)
			{
				First = 5;
				Last = Count - 1;
				bCandidate = true;
			}
			const int32 Start = Body.Num();
			Body.Append(&Spirv[Word], Count);
			if (bCandidate)
			{
				TArray<uint32> Loads;
				for (uint32 Operand = First; Operand <= Last && Operand < Count; ++Operand)
				{
					const uint32 Id = Body[Start + Operand];
					if (ConstantType.Contains(Id))
					{
						const uint32 Loaded = Bound++;
						Loads.Append({ (4u << 16) | 61u /* OpLoad */, ConstantType[Id], Loaded, VariableFor(Id) });
						Body[Start + Operand] = Loaded;
						++Hidden;
					}
				}
				if (Loads.Num())
				{
					Body.Insert(Loads, Start);
				}
			}
			Word += Count;
		}
		if (Hidden == 0)
		{
			return 0;
		}
		Spirv.SetNum(FirstFunction);
		Spirv.Append(Globals);
		Spirv.Append(Body);
		Spirv[3] = Bound;
		return Hidden;
	}

	/**
	 * For grouped case labels (`case 1: case 10: case 11:` in ShadingModels.ush's IntegrateBxDF) DXC sometimes gives
	 * each label its own empty block that only branches to the next label's block; Tint's SPIR-V reader rejects that as a
	 * switch fallthrough (140 mobile light-function shaders, LF_AthenaClouds among them). A case target that is just
	 * OpLabel + OpBranch to another target of the same switch is retargeted to where that chain ends; the empty blocks become
	 * unreachable, which Tint accepts. Returns true when the module changed.
	 */
	bool CollapseSwitchForwarders(TArray<uint32>& Spirv)
	{
		TMap<uint32, uint32> Forward; // label of a block that only branches -> its successor
		TSet<uint32> PhiBlocks;        // Blocks whose first instruction is an OpPhi (never a new case target)
		uint32 Current = 0;
		int32 LabelAt = INDEX_NONE;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Count == 0 || Word + int32(Count) > Spirv.Num())
			{
				return false;
			}
			if (Opcode == 248 /* OpLabel */ && Count == 2)
			{
				Current = Spirv[Word + 1];
				LabelAt = Word;
			}
			else if (Opcode == 249 /* OpBranch */ && Count == 2 && LabelAt != INDEX_NONE && LabelAt + 2 == Word)
			{
				Forward.Add(Current, Spirv[Word + 1]);
			}
			else if (Opcode == 245 /* OpPhi */ && LabelAt != INDEX_NONE && LabelAt + 2 == Word)
			{
				PhiBlocks.Add(Current);
			}
			Word += Count;
		}
		bool bChanged = false;
		uint32 Merge = 0;
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Opcode == 247 /* OpSelectionMerge */ && Count >= 2)
			{
				Merge = Spirv[Word + 1];
			}
			else if (Opcode == 251 /* OpSwitch: selector, default, (literal, label)* */ && Count >= 3)
			{
				TSet<uint32> Targets;
				Targets.Add(Spirv[Word + 2]);
				for (uint32 Operand = 4; Operand < Count; Operand += 2)
				{
					Targets.Add(Spirv[Word + Operand]);
				}
				// A default that is the merge block is not a case body: a case retargeted to the merge crashes Tint (0xC0000005,
				// AnimSequenceTransformProvider's EvalConcatenateScatterCS)
				Targets.Remove(Merge);
				auto Retarget = [&](uint32& Label)
				{
					uint32 Target = Label;
					for (int32 Steps = 0; Steps < 64; ++Steps)
					{
						const uint32* Next = Forward.Find(Target);
						if (!Next || !Targets.Contains(*Next) || *Next == Label || PhiBlocks.Contains(*Next))   // Keep phis valid
						{
							break;
						}
						Target = *Next;
					}
					bChanged |= Target != Label;
					Label = Target;
				};
				Retarget(Spirv[Word + 2]);
				for (uint32 Operand = 4; Operand < Count; Operand += 2)
				{
					Retarget(Spirv[Word + Operand]);
				}
			}
			Word += Count;
		}
		return bChanged;
	}

	int32 ParenDepth(const FString& Line)
	{
		int32 Depth = 0, Max = 0;
		for (TCHAR C : Line)
		{
			if (C == TEXT('('))
			{
				Max = FMath::Max(Max, ++Depth);
			}
			else if (C == TEXT(')'))
			{
				--Depth;
			}
		}
		return Max;
	}

	/** Replaces the first parenthesized expression group that opens at nesting Target (not a call's argument list and
	 *  without a top-level comma) with a new name; OutLet declares it */
	bool HoistGroupAt(FString& Line, int32 Target, int32& Counter, FString& OutLet)
	{
		int32 Depth = 0;
		for (int32 Open = 0; Open < Line.Len(); ++Open)
		{
			if (Line[Open] == TEXT(')'))
			{
				--Depth;
				continue;
			}
			if (Line[Open] != TEXT('(') || ++Depth != Target)
			{
				continue;
			}
			int32 Before = Open - 1;
			while (Before >= 0 && Line[Before] == TEXT(' '))
			{
				--Before;
			}
			const bool bCall = Before >= 0 && (FChar::IsAlnum(Line[Before]) || Line[Before] == TEXT('_') || Line[Before] == TEXT('>'));
			int32 Close = Open, Inner = 0;
			bool bTopComma = false;
			for (; Close < Line.Len(); ++Close)
			{
				const TCHAR C = Line[Close];
				if (C == TEXT('(') || C == TEXT('['))
				{
					++Inner;
				}
				else if (C == TEXT(')') || C == TEXT(']'))
				{
					if (--Inner == 0)
					{
						break;
					}
				}
				else if (C == TEXT(',') && Inner == 1)
				{
					bTopComma = true;
				}
			}
			if (Close >= Line.Len())
			{
				return false;
			}
			const FString Expression = Line.Mid(Open + 1, Close - Open - 1);
			if (!bCall && !bTopComma && !Expression.TrimStartAndEnd().IsEmpty())
			{
				const FString Name = FString::Printf(TEXT("ue_nest_%d"), Counter++);
				OutLet = FString::Printf(TEXT("let %s = %s;"), *Name, *Expression);
				Line = Line.Left(Open) + Name + Line.Mid(Close + 1);
				return true;
			}
		}
		return false;
	}

	void FlattenStatement(FString Statement, int32 MaxDepth, int32& Counter, TArray<FString>& Out)
	{
		for (int32 Depth = ParenDepth(Statement); Depth > MaxDepth; Depth = ParenDepth(Statement))
		{
			FString Let;
			bool bHoisted = false;
			for (int32 Target = MaxDepth / 2; Target <= Depth && !bHoisted; ++Target)
			{
				bHoisted = HoistGroupAt(Statement, Target, Counter, Let);
			}
			if (!bHoisted)
			{
				break;
			}
			FlattenStatement(Let, MaxDepth, Counter, Out);
		}
		Out.Add(MoveTemp(Statement));
	}

	/**
	 * Chrome's WGSL parser stops at a fixed recursion depth ("maximum parser recursive depth reached"); the desktop Tint that
	 * wrote the WGSL has no such limit. Tint folds single-use values into one expression, so an unrolled sum (the eye
	 * adaptation histogram) nests a hundred parentheses deep. Statements nested deeper than MaxDepth get their inner groups
	 * hoisted into lets just before them. Evaluation order within a statement does not change what a pure expression yields;
	 * statements with short-circuit operators are left alone.
	 */
	/**
	 * WGSL text minify. Dawn creates a shader module synchronously
	 * on the GPU process's main thread at about 0.14 ms per KB of WGSL (a module benchmark, the 5080), ahead of
	 * the pipeline compiles: 185 modules held a cold start 1.09 s. Rewrites that keep the meaning: indentation and
	 * blank lines go (a declaration stays on its line, which the RHI's storage-format rewrite reads); a float literal takes the
	 * shortest decimal that reads back as the same f32. Tint's pad members are left alone: packing them into vec4 arrays cost
	 * Tint's SPIR-V generation 2.7 ms a module more on an NVIDIA L4 (a game's compute shader set: 581 ms as cooked, 688 packed,
	 * 563 unpacked). The caller validates the result with Tint and keeps Tint's own text when it fails.
	 */
	FString ShortestFloat(const FString& Text)
	{
		const float Value = float(FCString::Atod(*Text));
		uint32 Bits = 0;
		FMemory::Memcpy(&Bits, &Value, 4);
		for (int32 Digits = 1; Digits <= 9; ++Digits)
		{
			ANSICHAR Buffer[64];
			FCStringAnsi::Snprintf(Buffer, UE_ARRAY_COUNT(Buffer), "%.*g", Digits, double(Value));
			const double Back = FCStringAnsi::Atod(Buffer);
			const float BackF = float(Back);
			uint32 BackBits = 0;
			FMemory::Memcpy(&BackBits, &BackF, 4);
			// WGSL reads the decimal exactly: a shorter text above the largest f32 is an error even though it rounds to it
			if (BackBits == Bits && FMath::Abs(Back) <= 3.4028234663852886e38)
			{
				FString Out(ANSI_TO_TCHAR(Buffer));
				if (!Out.Contains(TEXT(".")) && !Out.Contains(TEXT("e")))
				{
					Out += TEXT(".0");
				}
				return Out + TEXT("f");
			}
		}
		return Text + TEXT("f");
	}

	FString ShortenFloats(const FString& In)
	{
		FString Out;
		Out.Reserve(In.Len());
		const int32 N = In.Len();
		auto IsWord = [](TCHAR C) { return FChar::IsAlnum(C) || C == TEXT('_'); };
		int32 i = 0;
		while (i < N)
		{
			const TCHAR C = In[i];
			if (FChar::IsDigit(C))
			{
				// a literal d+.d+[e[+-]d+]f (an identifier is copied whole below, so this starts no identifier)
				int32 j = i;
				while (j < N && FChar::IsDigit(In[j])) ++j;
				if (j + 1 < N && In[j] == TEXT('.') && FChar::IsDigit(In[j + 1]))
				{
					int32 k = j + 1;
					while (k < N && FChar::IsDigit(In[k])) ++k;
					if (k < N && In[k] == TEXT('e'))
					{
						int32 e = k + 1;
						if (e < N && (In[e] == TEXT('-') || In[e] == TEXT('+'))) ++e;
						if (e < N && FChar::IsDigit(In[e]))
						{
							while (e < N && FChar::IsDigit(In[e])) ++e;
							k = e;
						}
					}
					if (k < N && In[k] == TEXT('f') && (k + 1 >= N || !IsWord(In[k + 1])))
					{
						Out += ShortestFloat(In.Mid(i, k - i));
						i = k + 1;
						continue;
					}
					Out += In.Mid(i, k - i);
					i = k;
					continue;
				}
				Out += In.Mid(i, j - i);
				i = j;
				continue;
			}
			if (IsWord(C))
			{
				int32 j = i;
				while (j < N && IsWord(In[j])) ++j;
				Out += In.Mid(i, j - i);
				i = j;
				continue;
			}
			Out.AppendChar(C);
			++i;
		}
		return Out;
	}

	FString Minify(const FString& Wgsl)
	{
		TArray<FString> Lines;
		Wgsl.ParseIntoArray(Lines, TEXT("\n"), true);
		TArray<FString> Trimmed;
		Trimmed.Reserve(Lines.Num());
		for (FString& Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (!Line.IsEmpty())
			{
				Trimmed.Add(MoveTemp(Line));
			}
		}
		// (Tint's pad members stay as they are: packed into vec4 arrays they cost Tint's SPIR-V generation 2.7 ms a module more
		// on the L4, though the text shrinks)
		return ShortenFloats(FString::Join(Trimmed, TEXT("\n")) + TEXT("\n"));
	}

	bool MinifyEnabled()
	{
		return FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_WGSL_MINIFY")) != TEXT("0");
	}

	/**
	 * Safari writes an i32 literal into Metal as it is, and in Metal -2147483648 is minus a long, so select(0, -2147483648, c)
	 * has no single overload and the module fails to compile there (the light grid's injection shader). Returns true when it changed the text
	 */
	bool AvoidIntMinLiteral(FString& Wgsl)
	{
		// Safari folds constant expressions back into the literal, so the value comes from a private variable: the literal
		// stays only in its initialiser, which Metal accepts. The caller validates the result and keeps the original if Tint rejects it
		static const FString IntMin = TEXT("-2147483648");
		static const FString Var = TEXT("ue_int_min");
		bool bChanged = false;
		int32 From = 0;
		for (int32 At = Wgsl.Find(IntMin, ESearchCase::CaseSensitive, ESearchDir::FromStart, From); At != INDEX_NONE;
			At = Wgsl.Find(IntMin, ESearchCase::CaseSensitive, ESearchDir::FromStart, From))
		{
			const int32 End = At + IntMin.Len();
			const bool bDigitBefore = At > 0 && FChar::IsAlnum(Wgsl[At - 1]);
			const bool bSuffix = End < Wgsl.Len() && Wgsl[End] == TEXT('i');
			const int32 After = End + (bSuffix ? 1 : 0);
			const bool bDigitAfter = After < Wgsl.Len() && (FChar::IsAlnum(Wgsl[After]) || Wgsl[After] == TEXT('.'));
			if (bDigitBefore || bDigitAfter)
			{
				From = End;
				continue;
			}
			Wgsl = Wgsl.Left(At) + Var + Wgsl.Mid(After);
			From = At + Var.Len();
			bChanged = true;
		}
		if (!bChanged)
		{
			return false;
		}
		// The declaration goes after the leading directives (enable, requires, diagnostic), which WGSL wants first
		int32 Insert = 0;
		for (;;)
		{
			int32 Probe = Insert;
			while (Probe < Wgsl.Len() && FChar::IsWhitespace(Wgsl[Probe])) { ++Probe; }
			if (Wgsl.Mid(Probe, 2) == TEXT("//"))
			{
				const int32 Eol = Wgsl.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Probe);
				Insert = Eol == INDEX_NONE ? Wgsl.Len() : Eol + 1;
				continue;
			}
			const FString Rest = Wgsl.Mid(Probe, 11);
			if (Rest.StartsWith(TEXT("enable ")) || Rest.StartsWith(TEXT("requires ")) || Rest.StartsWith(TEXT("diagnostic")))
			{
				const int32 Semi = Wgsl.Find(TEXT(";"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Probe);
				if (Semi == INDEX_NONE) { break; }
				Insert = Semi + 1;
				continue;
			}
			break;
		}
		Wgsl = Wgsl.Left(Insert) + TEXT("\nvar<private> ") + Var + TEXT(" : i32 = (-2147483647i - 1i);\n") + Wgsl.Mid(Insert);
		return true;
	}

	bool FlattenDeepExpressions(FString& Wgsl, int32 MaxDepth = 24)
	{
		TArray<FString> Lines;
		Wgsl.ParseIntoArray(Lines, TEXT("\n"), false);
		TArray<FString> Out;
		Out.Reserve(Lines.Num());
		int32 Counter = 0;
		bool bChanged = false;
		for (FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			const bool bStatement = Line.StartsWith(TEXT(" ")) && Trimmed.EndsWith(TEXT(";")) && !Trimmed.StartsWith(TEXT("for"))
				&& !Line.Contains(TEXT("&&")) && !Line.Contains(TEXT("||"));
			if (!bStatement || ParenDepth(Line) <= MaxDepth)
			{
				Out.Add(MoveTemp(Line));
				continue;
			}
			const FString Indent = Line.Left(Line.Len() - Line.TrimStart().Len());
			TArray<FString> Statements;
			FlattenStatement(Trimmed, MaxDepth, Counter, Statements);
			for (const FString& Statement : Statements)
			{
				Out.Add(Indent + Statement);
			}
			bChanged = true;
		}
		if (bChanged)
		{
			Wgsl = FString::Join(Out, TEXT("\n"));
		}
		return bChanged;
	}

	/**
	 * Set on this thread when Tint could not do its job for reasons outside the shader: no in-process Tint on this host, a
	 * call the library could not make (its call thread, UETINT_STATUS_INTERNAL), a time limit reached. The compile then
	 * fails with that reason, in both tiers and never as a stub: a failed compile is not cached, so the shader compiles again
	 * once Tint runs, and a shader with mandatory parameters is reported as a compile error instead of failing to bind them.
	 * Reset at the start of each compile.
	 */
	thread_local bool GTintUnavailable = false;

	/** A Tint run that did not work, for a compile error: the Tint, how it ended and what it printed */
	FString DescribeTintRun(const FString& Tint, bool bLaunched, int32 ReturnCode, const FString& Text)
	{
		if (!bLaunched)
		{
			return FString::Printf(TEXT("'%s' could not be started"), *Tint);
		}
		if (ReturnCode == -2)
		{
			return FString::Printf(TEXT("'%s': %s"), *Tint, *Text.TrimStartAndEnd());
		}
		if (ReturnCode == 0)
		{
			return FString::Printf(TEXT("'%s' exited with code 0 but wrote no output. %s"), *Tint, *Text.TrimStartAndEnd().Left(2000));
		}
		return FString::Printf(TEXT("'%s' exited with code %d (0x%08X)%s%s"), *Tint, ReturnCode, uint32(ReturnCode),
			Text.TrimStartAndEnd().IsEmpty() ? TEXT(" and printed nothing") : TEXT(": "), *Text.TrimStartAndEnd().Left(2000));
	}

	/** The compile error of a Tint that could not run (GTintUnavailable) */
	FString TintUnavailableError(const FString& Reason)
	{
		return FString::Printf(TEXT("WGSL: Tint could not run, so this shader was not translated: %s. The compile fails (no stub is made) and runs again in the next compile."), *Reason);
	}

	/** Tint's time limit for an SF_WEBGPU_SM5 shader (WEBGPU_TINT_TIMEOUT seconds, default 120; 0 = none) and none for ES3_1 */
	double TintTimeoutFor(const FShaderCompilerInput& Input)
	{
		if (!WGSL::IsDesktopTier(Input.ShaderFormat))
		{
			return 0.0;
		}
		const FString Value = FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_TINT_TIMEOUT"));
		return Value.IsEmpty() ? 120.0 : FCString::Atod(*Value);
	}

	/** Compiler text that goes into a cooked module (a stub's first line, "// minify rejected") keeps no
	 *  absolute path: Tint's internal compiler errors quote its own sources (<dawn>\src\tint\...), its parse errors the
	 *  temp file under the user's folder, and the Shipping stage shipped six of them. A drive path (C:\ or C:/, spaces
	 *  allowed between backslashed folders) or a POSIX path under a machine folder (/home/, /Users/, /tmp/, ...) keeps its file
	 *  name; virtual shader paths (/Engine/Private/...) and the line numbers stay. The log and Output.Errors keep the full text. */
	FString ScrubPaths(const FString& In)
	{
		static const TCHAR* const PosixRoots[] = { TEXT("home/"), TEXT("Users/"), TEXT("tmp/"), TEXT("mnt/"), TEXT("opt/"),
			TEXT("var/"), TEXT("private/"), TEXT("build/"), TEXT("Volumes/"), TEXT("root/"), TEXT("usr/"), TEXT("src/"), TEXT("work/") };
		auto IsSep = [](TCHAR C) { return C == TEXT('\\') || C == TEXT('/'); };
		auto Ends = [](TCHAR C) { return FChar::IsWhitespace(C) || C == TEXT('"') || C == TEXT('\'') || C == TEXT(':') || C == TEXT('(') || C == TEXT(')') || C == TEXT('|') || C == TEXT('<') || C == TEXT('>'); };
		FString Out;
		Out.Reserve(In.Len());
		const int32 Len = In.Len();
		for (int32 I = 0; I < Len;)
		{
			const TCHAR Prev = I > 0 ? In[I - 1] : TEXT(' ');
			const bool bDrive = !FChar::IsAlnum(Prev) && I + 2 < Len && FChar::IsAlpha(In[I]) && In[I + 1] == TEXT(':') && IsSep(In[I + 2]);
			bool bPosix = false;
			if (!bDrive && In[I] == TEXT('/') && (FChar::IsWhitespace(Prev) || Prev == TEXT('"') || Prev == TEXT('\'') || Prev == TEXT('(') || I == 0))
			{
				for (const TCHAR* Root : PosixRoots)
				{
					bPosix |= FCString::Strnicmp(*In + I + 1, Root, FCString::Strlen(Root)) == 0;
				}
			}
			if (!bDrive && !bPosix)
			{
				Out.AppendChar(In[I++]);
				continue;
			}
			int32 End = I + (bDrive ? 3 : 1);
			int32 Name = End;
			while (End < Len)
			{
				if (IsSep(In[End]))
				{
					Name = End + 1;
				}
				else if (Ends(In[End]))
				{
					// "C:\Program Files\x\y.cc": a space followed by a word that holds a backslash is still the path
					int32 Next = End + 1;
					while (bDrive && In[End] == TEXT(' ') && Next < Len && !Ends(In[Next]) && In[Next] != TEXT('\\'))
					{
						++Next;
					}
					if (!(bDrive && In[End] == TEXT(' ') && Next < Len && In[Next] == TEXT('\\')))
					{
						break;
					}
				}
				++End;
			}
			if (End > Name)
			{
				Out.Append(*In + Name, End - Name);
			}
			I = End;
		}
		return Out;
	}

	/** Whether a finished library call failed on the shader rather than the host: Tint rejected it (an error) or hit an internal
	 *  compiler error on it, which the library survives and repeats for the same input. A deadline is the host's. */
	bool LibraryFailedOnShader(const UETintResult& Result)
	{
		return Result.status == UETINT_STATUS_ERROR || Result.status == UETINT_STATUS_ICE;
	}

	/** The compile error where the module links no ue_tint (WITH_UE_TINT=0): no Tint, so no web shader compiles */
	FString NoTintLibraryError()
	{
		return TintUnavailableError(TEXT("this shader format links no in-process Tint (ue_tint) on this host; it is linked on Win64, Mac and Linux"));
	}

	/**
	 * Parses and validates WGSL text with the in-process Tint (a WGSL round trip), without the reprint UE does not read
	 * (UETINT_FLAG_VALIDATE_SKIP_GENERATE: the same status and text). SF_WEBGPU_SM5 text with --allow-non-uniform-subgroups,
	 * as RunTint made it. Diagnostics quote the input as "wgslcheck.wgsl". A Tint that cannot run, or a call the library could
	 * not make, sets GTintUnavailable and says why in OutError: the caller fails the compile rather than keep another text.
	 */
	bool ValidateWgsl(const FString& Wgsl, FString& OutError, double TimeoutSeconds = 0.0, bool bSM5 = false)
	{
		const FTintLibrary* Library = FindTintLibrary();
		if (!Library)
		{
			GTintUnavailable = true;
			OutError = NoTintLibraryError();
			return false;
		}
		const FTCHARToUTF8 Utf8(*Wgsl);
		UETintOptions Options = {};
		Options.struct_size = sizeof(Options);
		Options.flags = UETINT_FLAG_VALIDATE_SKIP_GENERATE | (bSM5 ? UETINT_FLAG_ALLOW_NON_UNIFORM_SUBGROUPS : 0u);
		Options.deadline_ms = TintDeadlineMs(TimeoutSeconds);
		UETintResult Result = {};
		if (!RunOnTintThread([&]() { Library->ValidateWgsl(Utf8.Get(), size_t(Utf8.Length()), "wgslcheck.wgsl", &Options, &Result); }))
		{
			GTintUnavailable = true;
			OutError = TintUnavailableError(FString::Printf(TEXT("%s could not validate this module: its call thread did not start"), *Library->Path));
			return false;
		}
		bool bLaunched = false;
		int32 ReturnCode = -1;
		FString StdOut, StdErr;
		const bool bMapped = TintResultToExec(Result, TimeoutSeconds, bLaunched, ReturnCode, StdOut, StdErr);
		const bool bShaderFailed = LibraryFailedOnShader(Result);
		Library->FreeResult(&Result);
		if (!bMapped)
		{
			GTintUnavailable = true;
			OutError = TintUnavailableError(FString::Printf(TEXT("%s could not validate this module (%s)"), *Library->Path, *StdErr.TrimStartAndEnd()));
			return false;
		}
		OutError = StdOut + StdErr;
		const bool bValid = bLaunched && ReturnCode == 0;
		if (!bValid && !bShaderFailed)
		{
			GTintUnavailable = true;
			OutError = TintUnavailableError(DescribeTintRun(Library->Path, bLaunched, ReturnCode, OutError));
		}
		return bValid;
	}

	/** <WEBGPU_SWEEP_DIR>/<format>-<pid>.now names the shader and the step this worker is in (dxc, tint,
	 *  tint-flatten, validate, done), so a stalled sweep shows which shader and which tool hung */
	void SweepStage(const FShaderCompilerInput& Input, const TCHAR* Stage)
	{
		static const FString Dir = FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_SWEEP_DIR"));
		if (Dir.IsEmpty())
		{
			return;
		}
		const FString Path = FPaths::Combine(Dir, FString::Printf(TEXT("%s-%u.now"), *Input.ShaderFormat.ToString(), FPlatformProcess::GetCurrentProcessId()));
		FFileHelper::SaveStringToFile(FString::Printf(TEXT("%s %s %s|%s|%s\n"), *FDateTime::UtcNow().ToIso8601(), Stage, *Input.DebugGroupName,
			*Input.GenerateShaderName(), *Input.VirtualSourceFilePath), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	}

	/** What a stub keeps of the shader once its bindings are known: the parameter map stays in the output, with the resource
	 *  table and the resource counts it goes with, so that every parameter the shader declares binds (a shader with a
	 *  mandatory parameter cannot load from a stub without it). The stub's module reads none of them. */
	struct FStubBindings
	{
		bool bValid = false;   // set once the parameter map and the resource table are final
		TArray<uint8> ResourceTable;
		FShaderCodePackedResourceCounts Counts = {};
	};

	/** Sweep: what one compile produced, for its record */
	struct FSweepInfo
	{
		FString Why;   // the stub's class, empty for a translated shader
		FString Wgsl;  // the translated module
		FStubBindings StubBindings;
		int32 MemoryBarriers = 0;
		int32 DeviceScopeBarriers = 0;
	};

	FString JsonEscape(const FString& In)
	{
		FString Out;
		Out.Reserve(In.Len() + 8);
		for (const TCHAR C : In)
		{
			switch (C)
			{
			case TEXT('"'): Out += TEXT("\\\""); break;
			case TEXT('\\'): Out += TEXT("\\\\"); break;
			case TEXT('\n'): Out += TEXT("\\n"); break;
			case TEXT('\r'): break;
			case TEXT('\t'): Out += TEXT(" "); break;
			default: if (C >= 32) { Out.AppendChar(C); } break;
			}
		}
		return Out;
	}

	/** One JSON line per compile in <WEBGPU_SWEEP_DIR>/<format>-<pid>.jsonl: the shader, stub or not and why, its
	 *  first error, its WGSL bindings by kind, its rewritten barriers (mem_barriers, dev_barriers), and a Tint WGSL round trip
	 *  of the module (the resolver's checks, uniformity included, which the SPIR-V-to-WGSL pass does not run). Each translated
	 *  module is kept as wgsl/<md5>.wgsl. */
	void WriteSweepRecord(const FShaderCompilerInput& Input, const FShaderCompilerOutput& Output, const FSweepInfo& Info)
	{
		static const FString Dir = FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_SWEEP_DIR"));
		if (Dir.IsEmpty())
		{
			return;
		}
		int32 NumUB = 0, NumTex = 0, NumSampler = 0, NumStorageRead = 0, NumStorage = 0, NumStorageTex = 0;
		for (const FDecl& Decl : ParseDeclarations(Info.Wgsl))
		{
			if (Decl.AddressSpace == TEXT("uniform")) { ++NumUB; }
			else if (Decl.AddressSpace.StartsWith(TEXT("storage")))
			{
				(Decl.AddressSpace.Contains(TEXT("read_write")) ? NumStorage : NumStorageRead)++;
			}
			else if (Decl.Type.StartsWith(TEXT("texture_storage"))) { ++NumStorageTex; }
			else if (Decl.Type.StartsWith(TEXT("sampler"))) { ++NumSampler; }
			else if (Decl.Type.StartsWith(TEXT("texture"))) { ++NumTex; }
		}
		FString TintError;
		bool bTintOk = false;
		FString Md5;
		if (!Info.Wgsl.IsEmpty())
		{
			SweepStage(Input, TEXT("validate"));
			bTintOk = ValidateWgsl(Info.Wgsl, TintError, FMath::Max(TintTimeoutFor(Input), 120.0), WGSL::IsDesktopTier(Input.ShaderFormat));
			const FTCHARToUTF8 Utf8(*Info.Wgsl);
			FMD5 Hash;
			Hash.Update(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
			uint8 Digest[16];
			Hash.Final(Digest);
			Md5 = BytesToHex(Digest, 16);
			const FString WgslPath = FPaths::Combine(Dir, TEXT("wgsl"), Md5 + TEXT(".wgsl"));
			if (!IFileManager::Get().FileExists(*WgslPath))
			{
				FFileHelper::SaveStringToFile(Info.Wgsl, *WgslPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
			}
		}
		// A stub's first error is its first "WGSL stub" line (the preprocessor's warnings come before it); otherwise the first
		// line that is not the format's own note
		FString FirstError;
		for (const FShaderCompilerError& Error : Output.Errors)
		{
			if (Info.Why.IsEmpty() ? !Error.StrippedErrorMessage.StartsWith(TEXT("warning: WGSL: ")) : Error.StrippedErrorMessage.StartsWith(TEXT("warning: WGSL stub (")))
			{
				FirstError = Error.StrippedErrorMessage.Left(600);
				break;
			}
		}
		const FString Line = FString::Printf(TEXT("{\"format\":\"%s\",\"group\":\"%s\",\"name\":\"%s\",\"source\":\"%s\",\"entry\":\"%s\",\"freq\":%d,\"ok\":%s,\"stub\":%s,\"why\":\"%s\",")
			TEXT("\"error\":\"%s\",\"wgsl_bytes\":%d,\"md5\":\"%s\",\"ub\":%d,\"tex\":%d,\"smp\":%d,\"sb_ro\":%d,\"sb_rw\":%d,\"stex\":%d,")
			TEXT("\"mem_barriers\":%d,\"dev_barriers\":%d,\"tint\":%s,\"tint_error\":\"%s\"}\n"),
			*Input.ShaderFormat.ToString(), *JsonEscape(Input.DebugGroupName), *JsonEscape(Input.GenerateShaderName()), *JsonEscape(Input.VirtualSourceFilePath), *JsonEscape(Input.EntryPointName), int32(Input.Target.Frequency),
			Output.bSucceeded ? TEXT("true") : TEXT("false"), Info.Why.IsEmpty() ? TEXT("false") : TEXT("true"), *JsonEscape(Info.Why),
			*JsonEscape(FirstError), FTCHARToUTF8(*Info.Wgsl).Length(), *Md5, NumUB, NumTex, NumSampler, NumStorageRead, NumStorage, NumStorageTex,
			Info.MemoryBarriers, Info.DeviceScopeBarriers, Info.Wgsl.IsEmpty() ? TEXT("null") : (bTintOk ? TEXT("true") : TEXT("false")), *JsonEscape(TintError.Left(600)));
		static FCriticalSection Lock;
		FScopeLock Scope(&Lock);
		const FString Path = FPaths::Combine(Dir, FString::Printf(TEXT("%s-%u.jsonl"), *Input.ShaderFormat.ToString(), FPlatformProcess::GetCurrentProcessId()));
		FFileHelper::SaveStringToFile(Line, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM, &IFileManager::Get(), FILEWRITE_Append);
		SweepStage(Input, TEXT("done"));
	}

	/**
	 * SPIR-V to WGSL with the in-process Tint: --allow-non-uniform-derivatives (derivatives in non-uniform control flow are
	 * legal in HLSL; WGSL rejects them unless the module says otherwise), for SF_WEBGPU_SM5 also --allow-non-uniform-subgroups
	 * (wave operations, which HLSL runs on the active lanes in divergent flow: Lumen's screen probes, VSM; a Tint patch in this
	 * kit; ES3_1 output is unchanged), --disable-ir-validation-asserts (Tint's IR validation after every transform only checks
	 * Tint's own passes: off, a translation takes about half the time and the output is byte-identical over 12,850 UE modules;
	 * Tint still validates its IR after the SPIR-V reader and before WGSL output) and --short-internal-names (function
	 * parameters, function-scope variables, module-scope private and workgroup variables, constants and helper functions get
	 * the shortest free names; entry points, resources, structures, members and overrides keep theirs, the only names this
	 * file's text passes and the RHI's WGSL readers match on). It also skips the writer's re-validation of the reader's already
	 * validated IR (UETINT_FLAG_SKIP_REDUNDANT_IR_VALIDATION, about a tenth of the translate time); the output is the same.
	 * A shader Tint rejects adds its error text, for the caller's rewrites and retries (or a stub); a Tint that cannot run, or a
	 * call the library could not make, sets GTintUnavailable and the compile fails.
	 */
	bool RunTint(const FShaderCompilerInput& Input, const TArray<uint32>& Spirv, FString& OutWgsl, FShaderCompilerOutput& Output)
	{
		const FTintLibrary* Library = FindTintLibrary();
		if (!Library)
		{
			GTintUnavailable = true;
			Output.Errors.Add(FShaderCompilerError(*NoTintLibraryError()));
			return false;
		}
		const bool bSM5 = WGSL::IsDesktopTier(Input.ShaderFormat);
		const double Timeout = TintTimeoutFor(Input);
		UETintOptions Options = {};
		Options.struct_size = sizeof(Options);
		Options.flags = UETINT_FLAG_ALLOW_NON_UNIFORM_DERIVATIVES | UETINT_FLAG_DISABLE_IR_VALIDATION_ASSERTS | UETINT_FLAG_SHORT_INTERNAL_NAMES
			| UETINT_FLAG_SKIP_REDUNDANT_IR_VALIDATION | (bSM5 ? UETINT_FLAG_ALLOW_NON_UNIFORM_SUBGROUPS : 0u);
		Options.deadline_ms = TintDeadlineMs(Timeout);
		UETintResult Result = {};
		if (!RunOnTintThread([&]() { Library->SpirvToWgsl(Spirv.GetData(), size_t(Spirv.Num()), &Options, &Result); }))
		{
			GTintUnavailable = true;
			Output.Errors.Add(FShaderCompilerError(*TintUnavailableError(FString::Printf(TEXT("%s could not translate this shader: its call thread did not start"), *Library->Path))));
			return false;
		}
		bool bLaunched = false;
		int32 ReturnCode = -1;
		FString StdOut, StdErr;
		const bool bMapped = TintResultToExec(Result, Timeout, bLaunched, ReturnCode, StdOut, StdErr);
		if (bMapped && ReturnCode == 0)
		{
			OutWgsl = TintText(Result.wgsl, Result.wgsl_len);
		}
		const bool bShaderFailed = LibraryFailedOnShader(Result);
		Library->FreeResult(&Result);
		if (!bMapped)
		{
			GTintUnavailable = true;
			Output.Errors.Add(FShaderCompilerError(*TintUnavailableError(FString::Printf(TEXT("%s could not translate this shader (%s)"), *Library->Path, *StdErr.TrimStartAndEnd()))));
			return false;
		}
		const bool bOk = bLaunched && ReturnCode == 0;
		if (!bOk && bShaderFailed)
		{
			Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("WGSL: Tint failed (%d): %s%s"), ReturnCode, *StdOut, *StdErr)));
		}
		else if (!bOk)
		{
			GTintUnavailable = true;
			Output.Errors.Add(FShaderCompilerError(*TintUnavailableError(DescribeTintRun(Library->Path, bLaunched, ReturnCode, StdOut + StdErr))));
		}
		if (Input.DumpDebugInfoEnabled())
		{
			const TArrayView<const uint8> Bytes(reinterpret_cast<const uint8*>(Spirv.GetData()), Spirv.Num() * sizeof(uint32));
			FFileHelper::SaveArrayToFile(Bytes, *FPaths::Combine(Input.DumpDebugInfoPath, TEXT("Output.spv")));
			if (bOk)
			{
				FFileHelper::SaveStringToFile(OutWgsl, *FPaths::Combine(Input.DumpDebugInfoPath, TEXT("Output.wgsl")));
			}
		}
		return bOk;
	}
}

void ModifyWGSLCompilerInput(FShaderCompilerInput& Input)
{
	// An engine source (/Engine/...): the cook's depth-name rule applies to it (CompileWGSLShaderFrom). A compile argument, so the
	// job's input hash, which does not hash the source path, tells engine and project shaders with the same text apart
	if (Input.VirtualSourceFilePath.StartsWith(TEXT("/Engine/")))
	{
		Input.Environment.SetCompileArgument(TEXT("WGSL_ENGINE_SOURCE"), true);
	}
	Input.Environment.SetDefine(TEXT("COMPILER_HLSLCC"), 1);
	Input.Environment.SetDefine(TEXT("COMPILER_WGSL"), 1);
	Input.Environment.SetDefine(TEXT("WEBGPU_PROFILE"), 1);
	if (Input.ShaderFormat == NAME_SF_WEBGL2)
	{
		Input.Environment.SetDefine(TEXT("COMPILER_WEBGL2"), 1);
	}
	if (WGSL::IsDesktopTier(Input.ShaderFormat))
	{
		// The desktop renderer's profile (Platform.ush: FEATURE_LEVEL_SM5); stencil reads as WebGPU's r8uint stencil view
		Input.Environment.SetDefine(TEXT("SM5_PROFILE"), 1);
		Input.Environment.SetDefine(TEXT("WEBGPU_PROFILE_SM5"), 1);
		Input.Environment.SetDefine(TEXT("STENCIL_COMPONENT_SWIZZLE"), TEXT(".x"));
		// Dual-source outputs as [[vk::location(0), vk::index(N)]] (Platform.ush DUAL_SOURCE_BLENDING_SLOT): DXC writes the SPIR-V
		// Index decoration and Tint turns it into @location(0) @blend_src(N) with `enable dual_source_blending;`. Desktop tier only:
		// the mobile tier (SP_WEBGPU_ES3_1) sets bSupportsDualSourceBlending=false in DataDrivenPlatformInfo.ini, so its base pass
		// never writes a second blend source and takes the single-source thin translucency permutations
		Input.Environment.SetDefine(TEXT("COMPILER_SUPPORTS_DUAL_SOURCE_BLENDING_SLOT_DECORATION"), 1);
		// A shader that asks for wave operations gets the SM6 wave intrinsics (as ShaderFormatD3D does for SM5 with them): DXC
		// emits subgroup operations and the kit's Tint accepts them outside uniform control flow. Without this,
		// WaveBroadcastIntrinsics.ush has no broadcast and WaveBroadcast returns the lane's own value (TSR's wave convolution)
		Input.Environment.SetDefine(TEXT("PLATFORM_SUPPORTS_SM6_0_WAVE_OPERATIONS"), Input.Environment.CompilerFlags.Contains(CFLAG_WaveOperations) ? 1 : 0);
	}
	else
	{
		Input.Environment.SetDefine(TEXT("ES3_1_PROFILE"), 1);
		// The mobile tier reads stencil through the same r8uint stencil view: the stencil is in .x. Without this, Platform.ush's
		// default .g read 0, so custom stencil lookups (post-process materials, single layer water) saw no stencil at all
		Input.Environment.SetDefine(TEXT("STENCIL_COMPONENT_SWIZZLE"), TEXT(".x"));
	}
	Input.Environment.SetDefine(TEXT("OVERRIDE_PLATFORMCOMMON_USH"), 1);
	Input.Environment.SetDefine(TEXT("row_major"), TEXT(""));
	Input.Environment.SetDefine(TEXT("COMPILER_SUPPORTS_ATTRIBUTES"), 1);
	Input.Environment.SetDefine(TEXT("PLATFORM_SUPPORTS_ROV"), 0);
	if (Input.Environment.FullPrecisionInPS || (Input.SharedEnvironment.IsValid() && Input.SharedEnvironment->FullPrecisionInPS))
	{
		Input.Environment.SetDefine(TEXT("FORCE_FLOATS"), 1);
	}
}

/** Replaces a failed compile with an empty stub of its stage; the errors from FirstError0 on become warnings naming the class */
/** Bindings: once the shader's parameter map is final (WGSL::FStubBindings), the stub keeps it with its resource table and
 *  counts, so every declared parameter binds; before that (DXC or reflection failed) it has none. */
static void FinishWGSLStub(const FShaderCompilerInput& Input, FShaderCompilerOutput& Output, EShaderFrequency Frequency, int32 FirstError0, const TCHAR* Why,
	const WGSL::FStubBindings& Bindings)
{
	for (int32 Index = FirstError0; Index < Output.Errors.Num(); ++Index)
	{
		Output.Errors[Index].StrippedErrorMessage = FString::Printf(TEXT("warning: WGSL stub (%s): %s"), Why, *Output.Errors[Index].StrippedErrorMessage);
	}
	// The first line names the shader's source file and entry point and the first error, for the RHI's log (and the sweep).
	// Only what the compile input decides: jobs with the same input share one result, so the shader's name (its permutation
	// or material) made the stub's bytes depend on which of them was compiled first
	// No absolute path goes into the cooked module (WGSL::ScrubPaths)
	FString FirstError = WGSL::ScrubPaths(Output.Errors.IsValidIndex(FirstError0) ? Output.Errors[FirstError0].StrippedErrorMessage : FString(Why));
	FirstError.ReplaceInline(TEXT("\r"), TEXT(" "));
	FirstError.ReplaceInline(TEXT("\n"), TEXT(" "));
	const FString Wgsl = FString::Printf(TEXT("// stub %s|%s: %s\n"), *Input.VirtualSourceFilePath, *Input.EntryPointName, *FirstError.Left(300)) + WGSL::StubSource(Frequency, Input.EntryPointName);
	if (Input.DumpDebugInfoEnabled())
	{
		// The debug dump names each stub (Stub.wgsl beside the .usf), so a sweep of r.DumpShaderDebugInfo lists
		// them by shader; the log's warnings carry no shader name
		FFileHelper::SaveStringToFile(Wgsl, *FPaths::Combine(Input.DumpDebugInfoPath, TEXT("Stub.wgsl")));
	}
	const FTCHARToUTF8 WgslUtf8(*Wgsl);
	const FTCHARToUTF8 EntryUtf8(*Input.EntryPointName);
	// No binding table: the module reads nothing, so the RHI binds nothing. The resource table goes with the kept parameter map.
	const uint32 WorkgroupSize[3] = { 1, 1, 1 };
	TArray<uint8> Container = WebGPUWriteShaderCode(WGSL::StageOf(Frequency), {}, {},
		FAnsiStringView(EntryUtf8.Get(), EntryUtf8.Length()), FAnsiStringView(WgslUtf8.Get(), WgslUtf8.Length()), WorkgroupSize,
		Bindings.bValid ? TConstArrayView<uint8>(Bindings.ResourceTable) : TConstArrayView<uint8>());
	Container[offsetof(FWebGPUShaderHeader, Pad)] = 1;
	if (!Bindings.bValid)
	{
		// A partial map (resources not yet moved into the resource table) would leave parameters no shader binds
		Output.ParameterMap = FShaderParameterMap();
	}
	// The SM5 fallback can run after the real container, its optional data and the validation
	// block were written (a failure in ValidateShaderParameterTypes): start from an empty code, so the stub is the only one
	Output.ShaderCode = FShaderCode();
	Output.ShaderCode.GetWriteAccess().Append(Container);
	Output.ShaderCode.AddOptionalData(Bindings.bValid ? Bindings.Counts : FShaderCodePackedResourceCounts{});
	Output.Target = Input.Target;
	Output.bSucceeded = true;
	Output.SerializeShaderCodeValidation();
	// The cook prints a successful job's warnings only with r.ShowShaderCompilerWarnings or r.ShaderDevelopmentMode: without
	// this, a stub was silent in a cook. One line per stub naming the shader (the warnings above carry no file or entry point;
	// added after the stub's first line was taken, so the stub's bytes do not change)
	Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL stub shader %s|%s (%s, %s): compiled to an empty shader, the pass that runs it does nothing on this tier"),
		*Input.VirtualSourceFilePath, *Input.EntryPointName, *Input.ShaderFormat.ToString(), Why)));
	Output.bForceLogDiagnosticMessages = true;
}

/** The compile path from preprocessed source; returns the WGSL bytes of a translated shader (0 for an error or a stub) */
static int32 CompileWGSLShaderFrom(const FShaderCompilerInput& Input, FString Source, FShaderCompilerOutput& Output, WGSL::FSweepInfo& Sweep)
{
	const EShaderFrequency Frequency = static_cast<EShaderFrequency>(Input.Target.Frequency);
	if (Frequency != SF_Vertex && Frequency != SF_Pixel && Frequency != SF_Compute)
	{
		Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("WGSL: unsupported shader frequency %d"), int32(Frequency))));
		return 0;
	}

	FShaderParameterParser::FPlatformConfiguration ParserConfig;
	FShaderParameterParser Parser(ParserConfig);
	if (!Parser.ParseAndModify(Input, Output.Errors, Source))
	{
		return 0;
	}
	// Typed buffers to structured buffers, returns of chosen RWBuffer<T> through locals, [earlydepthstencil] removed
	const WGSL::FDxcSourceChanges Changes = WGSL::PrepareSourceForDxc(Source);
	if (Parser.DidModifyShader() || Changes.bTypedBuffers || Changes.bEarlyDepth)
	{
		Output.ModifiedShaderSource = Source;
	}

	// A shader WebGPU cannot run as written (classes 1-3: a construct Tint cannot translate, a typed-buffer overload
	// the rewrite above collides, a desktop-only permutation): unless WEBGPU_NO_STUB_SHADERS is set, it compiles to an empty
	// stub of its stage, so that the global shader map (fatal on any error) and the materials still load. Its errors become
	// warnings naming the shader; the header marks the stub and the RHI logs each one it creates. The sweep lists them.
	// Only the shader's own failures are stubs: a Tint that cannot run (WGSL::GTintUnavailable) fails the compile.
	const bool bAllowStubs = FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_NO_STUB_SHADERS")).IsEmpty();
	auto FinishAsStub = [&Input, &Output, &Sweep, Frequency](int32 FirstError0, const TCHAR* Why)
	{
		Sweep.Why = Why;
		FinishWGSLStub(Input, Output, Frequency, FirstError0, Why, Sweep.StubBindings);
	};

	// HLSL to SPIR-V
	CrossCompiler::FShaderConductorContext Compiler;
	const FShaderSource::FStringType Ansi(Source);
	TArray<FString> ExtraDxcArgs;
	WGSL::AddDxcArguments(ExtraDxcArgs);
	if (!Compiler.LoadSource(Ansi, Input.VirtualSourceFilePath, Input.EntryPointName, Frequency, nullptr, &ExtraDxcArgs))
	{
		Compiler.FlushErrors(Output.Errors);
		return 0;
	}
	const CrossCompiler::FShaderConductorOptions Options = WGSL::GetDxcOptions(Input.Environment.CompilerFlags);
	TArray<uint32> Spirv;
	WGSL::SweepStage(Input, TEXT("dxc"));
	if (!Compiler.CompileHlslToSpirv(Options, Spirv))
	{
		const int32 FirstError = Output.Errors.Num();
		Compiler.FlushErrors(Output.Errors);
		if (bAllowStubs)
		{
			FinishAsStub(FirstError, TEXT("DXC failed on the WebGPU variant"));
		}
		return 0;
	}

	// Reflection: assign the WebGPU bindings and fill UE's parameter map
	spv_reflect::ShaderModule Reflection(Spirv.Num() * sizeof(uint32), Spirv.GetData(), SPV_REFLECT_MODULE_FLAG_SAMPLER_IMAGE_USAGE);
	if (Reflection.GetResult() != SPV_REFLECT_RESULT_SUCCESS)
	{
		Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: SPIRV-Reflect failed")));
		return 0;
	}
	FSpirvReflectBindings Bindings;
	Bindings.GatherInputAttributes(Reflection);
	Bindings.GatherOutputAttributes(Reflection);
	Bindings.GatherDescriptorBindings(Reflection);
	if (Frequency == SF_Vertex)
	{
		Bindings.AssignInputAttributeLocationsBySemanticIndex(Reflection, CrossCompiler::FShaderConductorContext::GetIdentifierTable().InputAttribute);
	}
	if (Bindings.TBufferSRVs.Num() || Bindings.TBufferUAVs.Num())
	{
		const SpvReflectDescriptorBinding* First = Bindings.TBufferSRVs.Num() ? Bindings.TBufferSRVs[0] : Bindings.TBufferUAVs[0];
		Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("WGSL: typed buffers (Buffer<>/RWBuffer<>) have no WebGPU equivalent: %hs"), First->name)));
		if (bAllowStubs)
		{
			FinishAsStub(Output.Errors.Num() - 1, TEXT("typed buffer"));
		}
		return 0;
	}
	if (Bindings.InputAttachments.Num() || Bindings.AccelerationStructures.Num())
	{
		Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: subpass inputs and acceleration structures are not supported")));
		if (bAllowStubs)
		{
			FinishAsStub(Output.Errors.Num() - 1, TEXT("subpass input or acceleration structure"));
		}
		return 0;
	}

	const uint32 Group = WGSL::GroupOf(Frequency);
	const FString GlobalsName(CrossCompiler::FShaderConductorContext::GetIdentifierTable().GlobalsUniformBuffer);
	TArray<FWebGPUShaderBinding> Table;
	TBitArray<> UsedUniformBufferSlots;
	UsedUniformBufferSlots.Init(false, 32);
	uint32 NextBinding = 0;
	auto Assign = [&](const SpvReflectDescriptorBinding* Binding, EWebGPUBindingKind Kind, uint16 UEIndex) -> FWebGPUShaderBinding&
	{
		const uint32 Number = NextBinding++;
		Reflection.ChangeDescriptorBindingNumbers(Binding, Number, Group);
		FWebGPUShaderBinding& Entry = Table.AddDefaulted_GetRef();
		Entry.Group = uint8(Group);
		Entry.Binding = uint8(Number);
		Entry.Kind = Kind;
		Entry.UEIndex = UEIndex;
		return Entry;
	};

	// Uniform buffers: the packed globals first (UE buffer index 0), then the others in order
	int32 NumCBs = 0;
	uint32 PackedGlobalsSize = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.UniformBuffers)
	{
		if (GlobalsName != Binding->name)
		{
			continue;
		}
		for (uint32 MemberIndex = 0; MemberIndex < Binding->block.member_count; ++MemberIndex)
		{
			const SpvReflectBlockVariable& Member = Binding->block.members[MemberIndex];
			HandleReflectedGlobalConstantBufferMember(Input, Parser, FString(Member.name), 0, Member.absolute_offset, Member.size, Output);
			PackedGlobalsSize = FMath::Max<uint32>(PackedGlobalsSize, Member.absolute_offset + Member.size);
		}
		FWebGPUShaderBinding& Entry = Assign(Binding, EWebGPUBindingKind::UniformBuffer, 0);
		Entry.bPackedGlobals = 1;
		Entry.UniformSize = Align(FMath::Max<uint32>(PackedGlobalsSize, Binding->block.padded_size), 16u);
		UsedUniformBufferSlots[0] = true;
		NumCBs = 1;
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.UniformBuffers)
	{
		if (GlobalsName == Binding->name)
		{
			continue;
		}
		const FString Name(Binding->name);
		const int32 Slot = NumCBs++;
		HandleReflectedUniformBuffer(Input, Name, Slot, Output);
		AddShaderValidationUBSize(uint16(Slot), Binding->block.padded_size, Output);
		const EUniformBufferMemberReflectionReason Reason = ShouldReflectUniformBufferMembers(Input, Name);
		if (Reason != EUniformBufferMemberReflectionReason::None)
		{
			for (uint32 MemberIndex = 0; MemberIndex < Binding->block.member_count; ++MemberIndex)
			{
				const SpvReflectBlockVariable& Member = Binding->block.members[MemberIndex];
				if ((Member.flags & SPV_REFLECT_VARIABLE_FLAGS_UNUSED) == 0)
				{
					HandleReflectedUniformBufferConstantBufferMember(Input, Reason, Name, Slot, FString(Member.name), Member.absolute_offset, Member.size, Output);
				}
			}
		}
		UsedUniformBufferSlots[Slot] = true;
		FWebGPUShaderBinding& Entry = Assign(Binding, EWebGPUBindingKind::UniformBuffer, uint16(Slot));
		Entry.UniformSize = Align(Binding->block.padded_size, 16u);
	}

	// Shader resources (sampled textures and read-only storage buffers share UE's SRV indices)
	int32 NumSRVs = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.TextureSRVs)
	{
		HandleReflectedShaderResource(FString(Binding->name), NumSRVs, Output);
		Assign(Binding, EWebGPUBindingKind::SampledTexture, uint16(NumSRVs++));
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.SBufferSRVs)
	{
		HandleReflectedShaderResource(FString(Binding->name), NumSRVs, Output);
		Assign(Binding, EWebGPUBindingKind::StorageBufferRead, uint16(NumSRVs++));
	}
	// WebGPU allows 16 samplers per stage (maxSamplersPerShaderStage; Chrome's adapters report no more). A material with many
	// own-sampler textures plus the pass's samplers can declare more: the extra material samplers read through a kept one
	// (a shared wrap sampler where the stage has one), their loads rewritten in the SPIR-V below and the variables dropped.
	constexpr int32 MaxStageSamplers = 16;
	TMap<uint32, uint32> SamplerAlias; // SPIR-V variable id -> the kept variable it reads through
	{
		TArray<const SpvReflectDescriptorBinding*> Kept(Bindings.Samplers);
		auto IsMaterialSampler = [](const SpvReflectDescriptorBinding* B)
		{
			const FAnsiStringView Name(B->name ? B->name : "");
			return Name.StartsWith("Material_") && Name.EndsWith("Sampler") && !Name.Contains("WorldGroupSettings");
		};
		for (int32 Index = Kept.Num() - 1; Index >= 0 && Kept.Num() > MaxStageSamplers; --Index)
		{
			if (IsMaterialSampler(Kept[Index]))
			{
				Kept.RemoveAt(Index);
			}
		}
		if (Kept.Num() < Bindings.Samplers.Num() && Kept.Num() <= MaxStageSamplers)
		{
			// The target: a shared wrap sampler, else the first kept material sampler, else the first kept one
			const SpvReflectDescriptorBinding* Target = nullptr;
			for (const SpvReflectDescriptorBinding* B : Kept)
			{
				const FAnsiStringView Name(B->name ? B->name : "");
				if (!Target && (Name.Contains("Wrap_WorldGroupSettings") || Name.Contains("SharedBilinearWrapped") || Name.Contains("BilinearWraped")))
				{
					Target = B;
				}
			}
			for (const SpvReflectDescriptorBinding* B : Kept)
			{
				if (!Target && IsMaterialSampler(B)) { Target = B; }
			}
			Target = Target ? Target : Kept[0];
			for (const SpvReflectDescriptorBinding* B : Bindings.Samplers)
			{
				if (!Kept.Contains(B))
				{
					SamplerAlias.Add(B->spirv_id, Target->spirv_id);
				}
			}
			Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: %d samplers in one stage (WebGPU allows %d): %d material samplers read through '%s'"),
				Bindings.Samplers.Num(), MaxStageSamplers, SamplerAlias.Num(), ANSI_TO_TCHAR(Target->name))));
		}
	}
	int32 NumSamplers = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.Samplers)
	{
		if (SamplerAlias.Contains(Binding->spirv_id))
		{
			// Out of the binding table: a binding number no entry uses, until the variable is dropped below
			Reflection.ChangeDescriptorBindingNumbers(Binding, 250, Group);
			continue;
		}
		HandleReflectedShaderSampler(FString(Binding->name), NumSamplers, Output);
		Assign(Binding, EWebGPUBindingKind::Sampler, uint16(NumSamplers++));
	}
	int32 NumUAVs = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.SBufferUAVs)
	{
		HandleReflectedShaderUAV(FString(Binding->name), NumUAVs, Output);
		Assign(Binding, EWebGPUBindingKind::StorageBuffer, uint16(NumUAVs++));
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.TextureUAVs)
	{
		HandleReflectedShaderUAV(FString(Binding->name), NumUAVs, Output);
		Assign(Binding, EWebGPUBindingKind::StorageTexture, uint16(NumUAVs++));
	}
	Output.NumTextureSamplers = NumSamplers;
	if (NextBinding > 255)
	{
		Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: too many bindings in one stage")));
		return 0;
	}

	// The resource table: resources inside uniform buffers move from the parameter map into it
	FShaderCompilerResourceTable CompilerSRT;
	if (!BuildResourceTableMapping(Input.Environment.ResourceTableMap, Input.Environment.UniformBufferMap, UsedUniformBufferSlots, Output.ParameterMap, CompilerSRT))
	{
		Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: internal error in BuildResourceTableMapping")));
		return 0;
	}
	FShaderResourceTable ResourceTable;
	UE::ShaderCompilerCommon::BuildShaderResourceTable(CompilerSRT, ResourceTable);
	CullGlobalUniformBuffers(Input.Environment.UniformBufferMap, Output.ParameterMap);
	// From here on the parameter map is final: a stub made below keeps it (FinishWGSLStub)
	{
		FMemoryWriter Ar(Sweep.StubBindings.ResourceTable);
		Ar << ResourceTable;
		Sweep.StubBindings.Counts.NumSamplers = uint8(NumSamplers);
		Sweep.StubBindings.Counts.NumSRVs = uint8(NumSRVs);
		Sweep.StubBindings.Counts.NumCBs = uint8(NumCBs);
		Sweep.StubBindings.Counts.NumUAVs = uint8(NumUAVs);
		Sweep.StubBindings.bValid = true;
	}

	// Vertex inputs and workgroup size
	TArray<FWebGPUVertexInput> VertexInputs;
	if (Frequency == SF_Vertex)
	{
		for (const SpvReflectInterfaceVariable* Attribute : Bindings.InputAttributes)
		{
			if ((Attribute->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) != 0)
			{
				continue;
			}
			WGSL::VertexInputOf(*Attribute, VertexInputs.AddDefaulted_GetRef());
		}
	}
	uint32 WorkgroupSize[3] = { 1, 1, 1 };
	if (Frequency == SF_Compute && Reflection.GetEntryPointCount() > 0)
	{
		const SpvReflectEntryPoint* EntryPoint = &Reflection.GetShaderModule().entry_points[0];
		WorkgroupSize[0] = FMath::Max<uint32>(EntryPoint->local_size.x, 1);
		WorkgroupSize[1] = FMath::Max<uint32>(EntryPoint->local_size.y, 1);
		WorkgroupSize[2] = FMath::Max<uint32>(EntryPoint->local_size.z, 1);
	}

	// The patched module, without the HLSL reflection extensions Tint rejects
	Spirv = TArray<uint32>(Reflection.GetCode(), Reflection.GetCodeSize() / sizeof(uint32));
	{
		const ANSICHAR* StripArgs[] = { "--strip-reflect" };
		if (!Compiler.OptimizeSpirv(Spirv, StripArgs, UE_ARRAY_COUNT(StripArgs)))
		{
			Compiler.FlushErrors(Output.Errors);
			Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: failed to strip the reflection instructions")));
			return 0;
		}
	}

	// Fork optimization: run libAngeloSpirvOpt mobile SPIR-V optimization passes BEFORE Tint translates SPIR-V -> WGSL
	// (LocalImageRedundancy, LateShader, InsertExtractElim, VectorDCE, RegisterPressureScheduling, CompactIds).
	// Shrinks generated WGSL text, cuts browser GPU-process Tint parse stalls, reduces Vulkan SPIR-V footprint inside
	// Chrome Android's 2 MiB WebGPU pipeline cache, and lowers Adreno 610 / Mali-G5x register pressure.
	// Disable with UE_ANGELO_SPIRV_OPT=0 for controlled A/B baselines.
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("UE_ANGELO_SPIRV_OPT")) != TEXT("0")
		&& CrossCompiler::FShaderConductorContext::GetAngeloSpirvOptVersion() != 0)
	{
		// Preserve interface variables & decorations so Tint emits exact WGSL group/binding/location signatures.
		Compiler.OptimizeSpirvAngeloMobile(Spirv, /*TargetEnv=*/0, /*Mode=*/2, /*bPreserveInterface=*/true, /*bValidate=*/true);
	}

	if (SamplerAlias.Num() > 0)
	{
		// OpLoad (61): [opcode, result type, result id, pointer, ...]: loads of an aliased sampler read the kept one
		for (int32 Word = 5; Word < Spirv.Num();)
		{
			const uint32 Count = Spirv[Word] >> 16;
			if ((Spirv[Word] & 0xFFFFu) == 61u && Count >= 4)
			{
				if (const uint32* Alias = SamplerAlias.Find(Spirv[Word + 3]))
				{
					Spirv[Word + 3] = *Alias;
				}
			}
			Word += FMath::Max<uint32>(Count, 1u);
		}
		const ANSICHAR* DeadArgs[] = { "--eliminate-dead-variables" };
		if (!Compiler.OptimizeSpirv(Spirv, DeadArgs, UE_ARRAY_COUNT(DeadArgs)))
		{
			Compiler.FlushErrors(Output.Errors);
			Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: failed to drop the aliased samplers")));
			return 0;
		}
	}

	WGSL::CollapseSwitchForwarders(Spirv);
	WGSL::DropImageGatherExtended(Spirv);
	// The barrier warnings are added once the module is kept (after the last check that can fail it)
	int32 DeviceScopeBarriers = 0, GroupSyncBarriers = 0;
	const int32 MemoryBarriers = WGSL::PromoteMemoryBarriers(Spirv, DeviceScopeBarriers, &GroupSyncBarriers);
	DeviceScopeBarriers += WGSL::NarrowBarrierMemoryScope(Spirv);
	Sweep.MemoryBarriers = MemoryBarriers;
	Sweep.DeviceScopeBarriers = DeviceScopeBarriers;
	if (DeviceScopeBarriers > 0)
	{
		Output.bForceLogDiagnosticMessages = true;
	}
	WGSL::ClampNonFiniteConstants(Spirv);
	WGSL::NormalizeFragmentInterpolation(Spirv);
	// Both tiers: without it every storage image DXC left without a format is a stub (Substrate's specular profiles)
	WGSL::GiveStorageImagesAFormat(Spirv);
	// Both tiers: no store through a pointer phi into a local array after DXC unrolls a replace-and-break loop (AMD, UE-411441)
	WGSL::SelectDynamicLocalStores(Spirv);
	if (WGSL::UsesTextureAtomics(Spirv))
	{
		Output.Errors.Add(FShaderCompilerError(TEXT("WGSL: texture atomics (Interlocked* on a RWTexture) have no WGSL equivalent: use a buffer, or a COMPILER_WGSL path without them")));
		if (bAllowStubs)
		{
			FinishAsStub(Output.Errors.Num() - 1, TEXT("texture atomics"));
		}
		return 0;
	}
	FString Wgsl;
	const int32 ErrorsBeforeTint = Output.Errors.Num();
	WGSL::SweepStage(Input, TEXT("tint"));
	bool bTranslated = WGSL::RunTint(Input, Spirv, Wgsl, Output);
	if (!bTranslated && Output.Errors.Num() > ErrorsBeforeTint && Output.Errors.Last().StrippedErrorMessage.Contains(TEXT("Failed to convert IR to Program")))
	{
		// Constant evaluation errors (see HideConstantOperands): once more with the constants out of Tint's reach
		TArray<uint32> Hidden = Spirv;
		if (WGSL::HideConstantOperands(Hidden) > 0)
		{
			FShaderCompilerOutput Retry;
			if (WGSL::RunTint(Input, Hidden, Wgsl, Retry))
			{
				Output.Errors.SetNum(ErrorsBeforeTint);
				Output.Errors.Add(FShaderCompilerError(TEXT("warning: WGSL: constant operands read from private variables (Tint rejected a constant expression)")));
				bTranslated = true;
			}
			else if (WGSL::GTintUnavailable)
			{
				Output.Errors.Append(Retry.Errors);   // the reason Tint could not run
			}
		}
	}
	if (!bTranslated && !WGSL::GTintUnavailable && Output.Errors.Num() > ErrorsBeforeTint)
	{
		// Internal compiler errors of Tint's SPIR-V reader that a rewrite of the module avoids (CarryLoopValuesThroughVariables,
		// ScalarizeAtomicVectorBuffers): once more with each rewrite the latest error asks for, each at most once
		TArray<uint32> Rewritten = Spirv;
		TArray<const TCHAR*> Notes;
		FString LastError = Output.Errors.Last().StrippedErrorMessage;
		bool bCarried = false, bScalarized = false;
		while (!bTranslated)
		{
			if (!bCarried && LastError.Contains(TEXT("is not in scope")) && WGSL::CarryLoopValuesThroughVariables(Rewritten) > 0)
			{
				bCarried = true;
				Notes.Add(TEXT("warning: WGSL: loop-carried values passed through function variables (Tint lost a value the loop body defines)"));
			}
			else if (!bScalarized && LastError.Contains(TEXT("vector_element_pointer")) && WGSL::ScalarizeAtomicVectorBuffers(Rewritten) > 0)
			{
				bScalarized = true;
				Notes.Add(TEXT("warning: WGSL: buffers of vectors with component atomics read as buffers of their components"));
			}
			else
			{
				break;
			}
			FShaderCompilerOutput Retry;
			if (WGSL::RunTint(Input, Rewritten, Wgsl, Retry))
			{
				Output.Errors.SetNum(ErrorsBeforeTint);
				for (const TCHAR* Note : Notes)
				{
					Output.Errors.Add(FShaderCompilerError(Note));
				}
				bTranslated = true;
			}
			else if (WGSL::GTintUnavailable)
			{
				Output.Errors.Append(Retry.Errors);   // the reason Tint could not run
				break;
			}
			else
			{
				LastError = Retry.Errors.Num() ? Retry.Errors.Last().StrippedErrorMessage : FString();
			}
		}
	}
	if (!bTranslated)
	{
		// Tint names only the WGSL builtin: prefix the HLSL barriers it was promoted from
		if (!WGSL::GTintUnavailable && MemoryBarriers > 0 && Output.Errors.IsValidIndex(ErrorsBeforeTint)
			&& Output.Errors[ErrorsBeforeTint].StrippedErrorMessage.Contains(TEXT("Barrier' must only be called from uniform control flow")))
		{
			const FString Cause = GroupSyncBarriers == 0
				? FString::Printf(TEXT("WGSL: %d memory-only barrier(s) written with group sync (WGSL allows barriers only in uniform control flow): "), MemoryBarriers)
				: FString::Printf(TEXT("WGSL: %d memory-only barrier(s) written with group sync, %d with group sync in the source (WGSL allows barriers only in uniform control flow): "), MemoryBarriers, GroupSyncBarriers);
			Output.Errors[ErrorsBeforeTint].StrippedErrorMessage = Cause + Output.Errors[ErrorsBeforeTint].StrippedErrorMessage;
		}
		// Tint read the module and rejected it: a stub. A Tint that could not run is a compile error to retry,
		// never a stub, whatever the reason.
		if (bAllowStubs && !WGSL::GTintUnavailable)
		{
			FinishAsStub(ErrorsBeforeTint, TEXT("Tint cannot translate this shader"));
		}
		return 0;
	}
	{
		FString Flat = Wgsl;
		if (WGSL::FlattenDeepExpressions(Flat))
		{
			FString Error;
			WGSL::SweepStage(Input, TEXT("tint-flatten"));
			if (WGSL::ValidateWgsl(Flat, Error, WGSL::TintTimeoutFor(Input), WGSL::IsDesktopTier(Input.ShaderFormat)))
			{
				Wgsl = MoveTemp(Flat);
			}
			else if (WGSL::GTintUnavailable)
			{
				Output.Errors.Add(FShaderCompilerError(*Error));
				return 0;
			}
			else
			{
				Output.Errors.Add(FShaderCompilerError(*(TEXT("WGSL: flattening the nested expressions broke the shader: ") + Error.Left(400))));
				if (bAllowStubs)
				{
					FinishAsStub(ErrorsBeforeTint, TEXT("expressions nest deeper than the browser parses"));
				}
				return 0;
			}
		}
	}

	// WebGPU types from the WGSL declarations (Tint keeps the group and binding numbers)
	const TArray<WGSL::FDecl> Decls = WGSL::ParseDeclarations(Wgsl);
	TSet<FString> TextureNames;
	TSet<FString> SamplerNames;
	for (const WGSL::FDecl& Decl : Decls)
	{
		if (Decl.Type.StartsWith(TEXT("texture_")))
		{
			TextureNames.Add(Decl.Name);
		}
		else if (Decl.Type.StartsWith(TEXT("sampler")))
		{
			SamplerNames.Add(Decl.Name);
		}
	}
	TSet<FString> SampledTextureNames;
	TMap<FString, TSet<FString>> SamplersOf;   // texture name: the samplers it is sampled through
	const bool bSampledKnown = WGSL::SampledTextures(Wgsl, TextureNames, SamplerNames, SampledTextureNames, &SamplersOf);
	// The depth-name rule's scope (below), from a compile argument so the job's input hash and the DDC key carry it
	const bool bEngineShader = Input.Environment.GetCompileArgument(TEXT("WGSL_ENGINE_SOURCE"), false);
	TSet<FString> NonFilteringSamplers;
	TMap<FString, int32> SamplerEntries;   // sampler name: its table index
	TSet<int32> Declared;
	for (const WGSL::FDecl& Decl : Decls)
	{
		const int32 Index = Table.IndexOfByPredicate([&Decl](const FWebGPUShaderBinding& B) { return B.Group == Decl.Group && B.Binding == Decl.Binding; });
		if (Index == INDEX_NONE)
		{
			Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("WGSL: @group(%u) @binding(%u) has no reflected binding"), Decl.Group, Decl.Binding)));
			return 0;
		}
		FWebGPUShaderBinding& Entry = Table[Index];
		const EWebGPUBindingKind Reflected = Entry.Kind;
		FString Error;
		if (!WGSL::DescribeFromWgsl(Decl, Entry, Error))
		{
			Output.Errors.Add(FShaderCompilerError(*(TEXT("WGSL: ") + Error)));
			return 0;
		}
		// Storage buffers keep UE's view type (the RHI looks SRVs and UAVs up separately); the declaration's access follows
		// it, which is valid either way: an SRV is never written, and a UAV the shader only reads may be declared read_write
		if (Reflected == EWebGPUBindingKind::StorageBuffer || Reflected == EWebGPUBindingKind::StorageBufferRead)
		{
			if (Entry.Kind != EWebGPUBindingKind::StorageBuffer && Entry.Kind != EWebGPUBindingKind::StorageBufferRead)
			{
				Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("WGSL: @binding(%u) reflected as a storage buffer but declared as '%s'"), Decl.Binding, *Decl.Type)));
				return 0;
			}
			if (Entry.Kind != Reflected)
			{
				const FString From = FString::Printf(TEXT("var<%s>"), *Decl.AddressSpace);
				const FString To = Reflected == EWebGPUBindingKind::StorageBuffer ? TEXT("var<storage, read_write>") : TEXT("var<storage, read>");
				const FString Prefix = FString::Printf(TEXT("@group(%uu) @binding(%uu) "), Decl.Group, Decl.Binding);
				Wgsl.ReplaceInline(*(Prefix + From), *(Prefix + To), ESearchCase::CaseSensitive);
				Entry.Kind = Reflected;
			}
		}
		else if (Entry.Kind == EWebGPUBindingKind::StorageTexture && Entry.bMultisampled == 2 && !Wgsl.Contains(TEXT("textureLoad(") + Decl.Name))
		{
			// DXC leaves write-only images undecorated, so Tint declares them read_write, which WebGPU allows for r32 formats only:
			// a texture the shader never loads from is declared write-only
			const FString Prefix = FString::Printf(TEXT("@group(%uu) @binding(%uu) var %s : "), Decl.Group, Decl.Binding, *Decl.Name);
			const FString From = Prefix + Decl.Type;
			FString To = Prefix + Decl.Type;
			To.ReplaceInline(TEXT(", read_write>"), TEXT(", write>"), ESearchCase::CaseSensitive);
			Wgsl.ReplaceInline(*From, *To, ESearchCase::CaseSensitive);
			Entry.bMultisampled = 0;
		}
		else
		{
			const bool bCompatible = Reflected == Entry.Kind || (Reflected == EWebGPUBindingKind::Sampler && Entry.Kind == EWebGPUBindingKind::ComparisonSampler);
			if (!bCompatible)
			{
				Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("WGSL: @binding(%u) reflected as kind %d but declared as '%s'"), Decl.Binding, int32(Reflected), *Decl.Type)));
				return 0;
			}
		}
		// A float texture's sample type from the module, so its bind group layout entry does not wait for the draw (M1 of the
		// web PSO plan): one the shader only loads takes unfilterable-float, to which every float format and depth view binds,
		// and so does a depth-holding parameter, whose samplers the RHI then declares non-filtering. The names are the engine's
		// (WGSL::HoldsDepth), so the depth rule applies to engine shaders only: a project or plugin shader reusing a name for
		// colour data, through a sampler it shares with other textures, keeps the draw-decided layout
		if (bSampledKnown && Entry.Kind == EWebGPUBindingKind::SampledTexture && Entry.SampleType == EWebGPUSampleType::Float && !Entry.bMultisampled
			&& ((bEngineShader && WGSL::HoldsDepth(Decl.Name)) || !SampledTextureNames.Contains(Decl.Name)))
		{
			Entry.SampleType = EWebGPUSampleType::UnfilterableFloat;
			if (const TSet<FString>* Through = SamplersOf.Find(Decl.Name))
			{
				NonFilteringSamplers.Append(*Through);
			}
		}
		// An integer texture's type is the module's too: its samplers are non-filtering whatever binds
		if (bSampledKnown && Entry.Kind == EWebGPUBindingKind::SampledTexture && (Entry.SampleType == EWebGPUSampleType::Sint || Entry.SampleType == EWebGPUSampleType::Uint))
		{
			if (const TSet<FString>* Through = SamplersOf.Find(Decl.Name))
			{
				NonFilteringSamplers.Append(*Through);
			}
		}
		if (Entry.Kind == EWebGPUBindingKind::Sampler)
		{
			SamplerEntries.Add(Decl.Name, Index);
		}
		Declared.Add(Index);
	}
	// The samplers of the textures declared unfilterable-float above are non-filtering, decided here once from the same text
	// (a sampler binding's SampleType UnfilterableFloat; the RHI reads it and keeps its own pairing for textures that only the
	// draw makes unfilterable)
	for (const FString& Sampler : NonFilteringSamplers)
	{
		if (const int32* SamplerIndex = SamplerEntries.Find(Sampler))
		{
			Table[*SamplerIndex].SampleType = EWebGPUSampleType::UnfilterableFloat;
		}
	}
	// Bindings Tint removed (unused after its own passes) leave the table: the bind group layout must match the module
	TArray<FWebGPUShaderBinding> Kept;
	for (int32 Index = 0; Index < Table.Num(); ++Index)
	{
		if (Declared.Contains(Index))
		{
			Kept.Add(Table[Index]);
		}
	}
	Table = MoveTemp(Kept);

	// More storage buffers than a stage may bind (WebGPU's per-stage limit, 16 on the browsers' desktop adapters): a compute
	// shader reads some read-only arrays through one gathered binding, which the RHI fills before the dispatch. A draw stage
	// cannot (the copies would split its render pass), nor a shader with too few such arrays: the RHI then skips the stage and
	// says so, and the warning below names it in the cook log.
	constexpr int32 MaxStageStorageBuffers = 16;
	// Devices with fewer (Chrome on Apple GPUs: Dawn's Metal backend reports 10; WebGPU's default is 8): the mobile tier's
	// compute shaders over such a limit also carry a variant that gathers down to it, after its container
	// (FWebGPUShaderHeader::Pad[2] == 2), and the RHI takes it only on such a device, so the devices with 16 keep the code above
	constexpr int32 LowStageStorageBuffers[] = { 8, 10 };
	FString LowWgsl;
	TArray<FWebGPUShaderBinding> LowTable;
	int32 LowBudget = 0;
	// The desktop tier needs 16 storage buffers per stage (WebGPUDevice.cpp), so only the mobile tier's shaders carry the variant
	const bool bLowLimitTier = !WGSL::IsDesktopTier(Input.ShaderFormat);
	if (Frequency == SF_Compute && bLowLimitTier)
	{
		FString LowWhy;
		// the fewest storage buffers per stage a device may have and run this stage: its own count, or a variant's budget below it
		const int32 NumStorage = Table.FilterByPredicate([](const FWebGPUShaderBinding& B) { return B.Kind == EWebGPUBindingKind::StorageBuffer || B.Kind == EWebGPUBindingKind::StorageBufferRead; }).Num();
		int32 Covered = FMath::Min(NumStorage, MaxStageStorageBuffers);
		for (const int32 Budget : LowStageStorageBuffers)
		{
			FString Gathered = Wgsl;
			TArray<FWebGPUShaderBinding> GatheredTable = Table;
			FString Why;
			const int32 NumGathered = WGSL::GatherReadOnlyStorageBuffers(Gathered, GatheredTable, Budget, Why);
			if (NumGathered == 0)
			{
				break;   // within this budget (Covered is the stage's own count), so within the larger ones
			}
			FString Error;
			if (NumGathered > 0)
			{
				WGSL::FlattenDeepExpressions(Gathered);
				if (WGSL::ValidateWgsl(Gathered, Error, WGSL::TintTimeoutFor(Input), WGSL::IsDesktopTier(Input.ShaderFormat)))
				{
					LowWgsl = MoveTemp(Gathered);
					LowTable = MoveTemp(GatheredTable);
					LowBudget = Covered = Budget;
					Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: a variant for devices with %d to 15 storage buffers per stage: %s"), Budget, *Why)));
					break;
				}
				if (WGSL::GTintUnavailable)
				{
					Output.Errors.Add(FShaderCompilerError(*Error));   // not a result to cache: the compile fails
					return 0;
				}
				Why = TEXT("gathering the read-only storage buffers broke the shader: ") + Error.Left(400);
			}
			LowWhy = MoveTemp(Why);
		}
		if (Covered > LowStageStorageBuffers[0])
		{
			Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: the RHI skips this stage on devices with fewer than %d storage buffers per stage: %s"),
				Covered, *LowWhy)));
		}
	}
	else if (Frequency != SF_Compute && bLowLimitTier)
	{
		const int32 NumStorage = Table.FilterByPredicate([](const FWebGPUShaderBinding& B) { return B.Kind == EWebGPUBindingKind::StorageBuffer || B.Kind == EWebGPUBindingKind::StorageBufferRead; }).Num();
		if (NumStorage > LowStageStorageBuffers[0] && NumStorage <= MaxStageStorageBuffers)
		{
			Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: the RHI skips this stage on devices with fewer than %d storage buffers per stage: a draw stage cannot gather"), NumStorage)));
		}
	}
	{
		FString Gathered = Wgsl;
		TArray<FWebGPUShaderBinding> GatheredTable = Table;
		FString Why;
		const int32 NumGathered = Frequency == SF_Compute ? WGSL::GatherReadOnlyStorageBuffers(Gathered, GatheredTable, MaxStageStorageBuffers, Why) : 0;
		if (NumGathered > 0)
		{
			WGSL::FlattenDeepExpressions(Gathered);
			FString Error;
			if (WGSL::ValidateWgsl(Gathered, Error, WGSL::TintTimeoutFor(Input), WGSL::IsDesktopTier(Input.ShaderFormat)))
			{
				Wgsl = MoveTemp(Gathered);
				Table = MoveTemp(GatheredTable);
				Output.Errors.Add(FShaderCompilerError(*(TEXT("warning: WGSL: ") + Why)));
			}
			else if (WGSL::GTintUnavailable)
			{
				Output.Errors.Add(FShaderCompilerError(*Error));   // not a result to cache: the compile fails
				return 0;
			}
			else
			{
				Output.Errors.Add(FShaderCompilerError(*(TEXT("warning: WGSL: gathering the read-only storage buffers broke the shader, so the RHI skips it on devices with 16 per stage: ") + Error.Left(400))));
			}
		}
		else if (NumGathered < 0 || (Frequency != SF_Compute && Table.FilterByPredicate([](const FWebGPUShaderBinding& B) { return B.Kind == EWebGPUBindingKind::StorageBuffer || B.Kind == EWebGPUBindingKind::StorageBufferRead; }).Num() > MaxStageStorageBuffers))
		{
			Output.Errors.Add(FShaderCompilerError(*(TEXT("warning: WGSL: the RHI skips this stage on devices with 16 storage buffers per stage: ") + (Why.IsEmpty() ? FString(TEXT("a draw stage over the limit")) : Why))));
		}
	}

	TArray<uint8> ResourceTableBytes;
	{
		FMemoryWriter Ar(ResourceTableBytes);
		Ar << ResourceTable;
	}
	// The minified text, when Tint accepts it (WEBGPU_WGSL_MINIFY=0 keeps Tint's text for debugging)
	if (WGSL::MinifyEnabled() && LowBudget > 0)
	{
		FString Small = WGSL::Minify(LowWgsl);
		FString MinifyError;
		if (WGSL::ValidateWgsl(Small, MinifyError, 0.0, WGSL::IsDesktopTier(Input.ShaderFormat)))
		{
			LowWgsl = MoveTemp(Small);
		}
		else if (WGSL::GTintUnavailable)
		{
			Output.Errors.Add(FShaderCompilerError(*MinifyError));   // not a result to cache: the compile fails
			return 0;
		}
	}
	if (WGSL::MinifyEnabled())
	{
		FString Small = WGSL::Minify(Wgsl);
		FString MinifyError;
		if (WGSL::ValidateWgsl(Small, MinifyError, 0.0, WGSL::IsDesktopTier(Input.ShaderFormat)))
		{
			Wgsl = MoveTemp(Small);
		}
		else if (WGSL::GTintUnavailable)
		{
			Output.Errors.Add(FShaderCompilerError(*MinifyError));   // not a result to cache: the compile fails
			return 0;
		}
		else
		{
			// the module records the fallback in its first line, so a sweep of the cook finds it (a worker's log may never reach
			// the cooker's): extract the cooked shaders, then grep "// minify rejected"
			// Tint's error names its temp input under the user's folder; the cooked line keeps no absolute path
			Wgsl = FString::Printf(TEXT("// minify rejected: %s\n"), *WGSL::ScrubPaths(MinifyError).Left(200).Replace(TEXT("\n"), TEXT(" "))) + Wgsl;
			UE_LOG(LogTemp, Warning, TEXT("WGSL minify of %s rejected by Tint (the unminified text is kept): %s"), *Input.GenerateShaderName(), *MinifyError.Left(300));
		}
	}
	{
		FString NoIntMin = Wgsl;
		if (WGSL::AvoidIntMinLiteral(NoIntMin))
		{
			FString IntMinError;
			if (WGSL::ValidateWgsl(NoIntMin, IntMinError, 0.0, WGSL::IsDesktopTier(Input.ShaderFormat)))
			{
				Wgsl = MoveTemp(NoIntMin);
			}
			else if (WGSL::GTintUnavailable)
			{
				Output.Errors.Add(FShaderCompilerError(*IntMinError));   // as the minify above: not a result to cache
				return 0;
			}
			else
			{
				UE_LOG(LogTemp, Warning, TEXT("WGSL: %s keeps its -2147483648 literal (Safari cannot compile it): %s"), *Input.GenerateShaderName(), *IntMinError.Left(300));
			}
		}
	}
	// The low-limit variant gets the same rewrite (it was captured before the main module's)
	if (LowBudget > 0)
	{
		FString NoIntMin = LowWgsl;
		if (WGSL::AvoidIntMinLiteral(NoIntMin))
		{
			FString IntMinError;
			if (WGSL::ValidateWgsl(NoIntMin, IntMinError, 0.0, WGSL::IsDesktopTier(Input.ShaderFormat)))
			{
				LowWgsl = MoveTemp(NoIntMin);
			}
			else if (WGSL::GTintUnavailable)
			{
				Output.Errors.Add(FShaderCompilerError(*IntMinError));   // as the minify above: not a result to cache
				return 0;
			}
			else
			{
				UE_LOG(LogTemp, Warning, TEXT("WGSL: %s's low-limit variant keeps its -2147483648 literal (Safari cannot compile it): %s"), *Input.GenerateShaderName(), *IntMinError.Left(300));
			}
		}
	}
	if (Input.DumpDebugInfoEnabled())
	{
		// The text the container holds (flattened and minified); Output.wgsl is Tint's text before both
		FFileHelper::SaveStringToFile(Wgsl, *FPaths::Combine(Input.DumpDebugInfoPath, TEXT("Final.wgsl")));
	}
	const FTCHARToUTF8 WgslUtf8(*Wgsl);
	const FTCHARToUTF8 EntryUtf8(*Input.EntryPointName);
	const TArray<uint8> Container = WebGPUWriteShaderCode(WGSL::StageOf(Frequency), Table, VertexInputs,
		FAnsiStringView(EntryUtf8.Get(), EntryUtf8.Length()), FAnsiStringView(WgslUtf8.Get(), WgslUtf8.Length()), WorkgroupSize, ResourceTableBytes);
	Output.ShaderCode.GetWriteAccess().Append(Container);
	if (LowBudget > 0)
	{
		// FWebGPUShaderHeader::Pad[2] == 2: the low-limit variant's container follows, gathered down to Pad[1] storage buffers
		const FTCHARToUTF8 LowUtf8(*LowWgsl);
		const TArray<uint8> LowContainer = WebGPUWriteShaderCode(WGSL::StageOf(Frequency), LowTable, VertexInputs,
			FAnsiStringView(EntryUtf8.Get(), EntryUtf8.Length()), FAnsiStringView(LowUtf8.Get(), LowUtf8.Length()), WorkgroupSize, ResourceTableBytes);
		Output.ShaderCode.GetWriteAccess().Append(LowContainer);
		Output.ShaderCode.GetWriteAccess()[offsetof(FWebGPUShaderHeader, Pad) + 1] = uint8(LowBudget);
		Output.ShaderCode.GetWriteAccess()[offsetof(FWebGPUShaderHeader, Pad) + 2] = 2;
	}
	if (Frequency == SF_Pixel)
	{
		// FWebGPUShaderHeader::Pad[1]: the color targets the pixel shader writes (WebGPU rejects a written-to target without one)
		uint8 TargetMask = 0;
		for (const SpvReflectInterfaceVariable* Attribute : Bindings.OutputAttributes)
		{
			if (Attribute->semantic && FCStringAnsi::Strnicmp(Attribute->semantic, "SV_Target", 9) == 0)
			{
				const int32 Target = FCStringAnsi::Atoi(Attribute->semantic + 9);
				const int32 Count = FMath::Max<int32>(1, Attribute->array.dims_count ? int32(Attribute->array.dims[0]) : 1);
				for (int32 Index = Target; Index < Target + Count && Index < 8; ++Index)
				{
					TargetMask |= uint8(1u << Index);
				}
			}
		}
		Output.ShaderCode.GetWriteAccess()[offsetof(FWebGPUShaderHeader, Pad) + 1] = TargetMask;
		Output.ShaderCode.GetWriteAccess()[offsetof(FWebGPUShaderHeader, Pad) + 2] = 1;   // Pad[1] is valid
	}

	FShaderCodePackedResourceCounts Counts = {};
	Counts.NumSamplers = uint8(NumSamplers);
	Counts.NumSRVs = uint8(NumSRVs);
	Counts.NumCBs = uint8(NumCBs);
	Counts.NumUAVs = uint8(NumUAVs);
	Output.ShaderCode.AddOptionalData(Counts);
	if (Input.Environment.CompilerFlags.Contains(CFLAG_ExtraShaderData))
	{
		Output.ShaderCode.AddOptionalData(FShaderCodeName::Key, TCHAR_TO_UTF8(*Input.GenerateShaderName()));
	}
	if (DeviceScopeBarriers > 0)
	{
		// The device-scope note below is a compile message, which the shader cache and the DDC do not keep: this copy goes
		// with the code, so the WebGPU RHI names the shader whichever way the cook got it. Shaders with identical code share
		// this output (the job cache does not hash the source path; shader maps share resources by output hash), so the name
		// is the first of them to compile, which the RHI's line says; the count is the code's, the same for each
		Output.ShaderCode.AddOptionalData(EShaderOptionalDataKey(WebGPUNarrowedBarriersOptionalDataKey),
			TCHAR_TO_UTF8(*WebGPUFormatNarrowedBarriers(Input.VirtualSourceFilePath, Input.EntryPointName, DeviceScopeBarriers)));
	}

	Output.Target = Input.Target;
	Output.bSucceeded = true;
	Output.SerializeShaderCodeValidation();
	Parser.ValidateShaderParameterTypes(Input, true, Output);
	Compiler.FlushErrors(Output.Errors);
	if (Output.bSucceeded && MemoryBarriers > 0)
	{
		// Named as the device-scope note below: equal lines of different shaders merge
		Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: %s|%s: %d memory barrier(s) without group sync (GroupMemoryBarrier, DeviceMemoryBarrier, AllMemoryBarrier) written as barriers with group sync: WGSL has no memory-only barrier, so every invocation of the workgroup waits there"),
			*Input.VirtualSourceFilePath, *Input.EntryPointName, MemoryBarriers)));
	}
	if (Output.bSucceeded && DeviceScopeBarriers > 0)
	{
		// Named: a forced line of a global shader has no header naming the shader, and equal lines of different shaders merge
		Output.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: %s|%s: %d device-scope barrier(s) (DeviceMemoryBarrier, AllMemoryBarrier and their WithGroupSync forms) written at workgroup scope: storageBarrier and textureBarrier order storage and texture memory within the workgroup only, and WGSL has no barrier across workgroups"),
			*Input.VirtualSourceFilePath, *Input.EntryPointName, DeviceScopeBarriers)));
	}
	Sweep.Wgsl = Wgsl;
	return WgslUtf8.Length();
}

/** WGSL bytes above which a shader with [unroll] loops is compiled again with them kept as loops (WEBGPU_LOOP_THRESHOLD; 0 = off).
 *  Mobile forward (SF_WEBGPU_ES3_1) defaults to 32 KiB so shaders fit comfortably in Chrome Android's 2 MiB WebGPU pipeline cache
 *  and avoid multi-second GPU main-thread WGSL parse stalls on low-spec mobile CPUs. Desktop/deferred keeps 256 KiB. */
static int32 LoopThresholdBytes(FName ShaderFormat = NAME_None)
{
	const FString Value = FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_LOOP_THRESHOLD"));
	if (!Value.IsEmpty())
	{
		return FCString::Atoi(*Value);
	}
	return (ShaderFormat == NAME_SF_WEBGPU_ES3_1) ? (32 * 1024) : (256 * 1024);
}

void CompileWGSLShader(const FShaderCompilerInput& Input, const FShaderPreprocessOutput& PreprocessOutput, FShaderCompilerOutput& Output)
{
	if (Input.ShaderFormat == NAME_SF_WEBGL2)
	{
		CompileWebGL2Shader(Input, PreprocessOutput, Output);
		return;
	}
	const FString Source(PreprocessOutput.GetSourceViewWide());
	// The caller has already added the preprocessor's warnings: the looped variant keeps them
	const TArray<FShaderCompilerError> PriorErrors = Output.Errors;
	WGSL::FSweepInfo Sweep;
	WGSL::GTintUnavailable = false;
	WGSL::SweepStage(Input, TEXT("parse"));
	const int32 Bytes = CompileWGSLShaderFrom(Input, Source, Output, Sweep);
	ON_SCOPE_EXIT
	{
		// An SF_WEBGPU_SM5 shader never fails the global shader map (the sweep compiles all of them); the errors that
		// have no stub class above (bindings, reflection, the WGSL declarations, a stage WebGPU lacks) end in one too. A Tint
		// that could not run stays a compile error.
		if (WGSL::IsDesktopTier(Input.ShaderFormat) && !Output.bSucceeded && !WGSL::GTintUnavailable
			&& FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_NO_STUB_SHADERS")).IsEmpty())
		{
			Sweep.Why = TEXT("other error");
			Sweep.Wgsl.Reset();
			FinishWGSLStub(Input, Output, static_cast<EShaderFrequency>(Input.Target.Frequency), PriorErrors.Num(), *Sweep.Why, Sweep.StubBindings);
		}
		WGSL::WriteSweepRecord(Input, Output, Sweep);
	};
	// Nested [unroll] loops (the sky dome's procedural noise) unroll to megabytes of WGSL, and Chrome compiles such a pipeline
	// for seconds. Over the threshold the shader compiles again with its loops kept; the looped
	// variant replaces it when it translates and is smaller. Loops whose index must be constant (offsets, resource arrays)
	// make that variant fail, so those shaders keep the unrolled code.
	const int32 Threshold = LoopThresholdBytes(Input.ShaderFormat);
	if (Threshold > 0 && Bytes > Threshold && Source.Contains(TEXT("[unroll]"), ESearchCase::IgnoreCase))
	{
		FString Looped = Source;
		Looped.ReplaceInline(TEXT("[unroll]"), TEXT("[loop]"), ESearchCase::IgnoreCase);
		FShaderCompilerOutput LoopedOutput;
		LoopedOutput.Errors = PriorErrors;
		WGSL::FSweepInfo LoopedSweep;
		const int32 LoopedBytes = CompileWGSLShaderFrom(Input, Looped, LoopedOutput, LoopedSweep);
		if (LoopedOutput.bSucceeded && LoopedBytes > 0 && LoopedBytes < Bytes)
		{
			if (LoopedOutput.ModifiedShaderSource.IsEmpty())
			{
				// Debug dumps show the source that was compiled
				LoopedOutput.ModifiedShaderSource = Looped;
			}
			LoopedOutput.Errors.Add(FShaderCompilerError(*FString::Printf(TEXT("warning: WGSL: %d bytes unrolled, %d with its loops kept: the looped variant is used"), Bytes, LoopedBytes)));
			Output = MoveTemp(LoopedOutput);
			Sweep = MoveTemp(LoopedSweep);
		}
		else if (WGSL::GTintUnavailable)
		{
			// Which variant is kept must not depend on whether Tint ran: the compile fails with the looped variant's reason
			Output = MoveTemp(LoopedOutput);
			Sweep = MoveTemp(LoopedSweep);
		}
	}
}

class FShaderFormatWGSL : public UE::ShaderCompilerCommon::FBaseShaderFormat
{
public:
	explicit FShaderFormatWGSL(uint32 InShaderConductorVersionHash) : ShaderConductorVersionHash(InShaderConductorVersionHash) {}

	virtual uint32 GetVersion(FName Format) const override
	{
		check(WGSL::FindFormatRow(Format));
		if (Format == NAME_SF_WEBGL2)
		{
			return HashCombine(HashCombine(GetTypeHash(UE_SHADER_WEBGL2_VER), GetTypeHash(ShaderConductorVersionHash)), GetTypeHash(Format.ToString()));
		}
		// The loop threshold and Angelo SPIR-V optimizer version change the emitted WGSL, so hash both into derived-data keys
		const uint32 AngeloVer = (FPlatformMisc::GetEnvironmentVariable(TEXT("UE_ANGELO_SPIRV_OPT")) != TEXT("0"))
			? CrossCompiler::FShaderConductorContext::GetAngeloSpirvOptVersion() : 0u;
		const uint32 Version = HashCombine(HashCombine(HashCombine(HashCombine(GetTypeHash(UE_SHADER_WGSL_VER), GetTypeHash(ShaderConductorVersionHash)), GetTypeHash(LoopThresholdBytes(Format))),
			GetTypeHash(WGSL::MinifyEnabled())), GetTypeHash(AngeloVer));
		if (Format != NAME_SF_WEBGPU_SM5)
		{
			// The in-process Tint's version, like the SM5 tier's below: new library sources recompile every ES3_1 shader
			static const uint32 ES31TintStamp = WGSL::TintStamp();
			const uint32 ES31Version = HashCombine(HashCombine(Version, ES31TintStamp), GetTypeHash(UE_SHADER_WGSL_ES31_VER));
			if (Format == NAME_SF_WEBGPU_ES3_1_DEFERRED)
			{
				// SF_WEBGPU_ES3_1's version and this format's own (by name, as SM5's below), so ES3_1's keys stay as they were
				return HashCombine(HashCombine(ES31Version, GetTypeHash(Format.ToString())), GetTypeHash(UE_SHADER_WGSL_ES31_DEFERRED_VER));
			}
			return ES31Version;
		}
		// SM5 is keyed apart: its own version, the sweep directory (a sweep never reads shaders compiled without one
		// from the DDC), and the in-process Tint's version (TintStamp)
		static const uint32 TintStamp = WGSL::TintStamp();
		// the format's name, not its FName: an FName's hash is its name-table index, which differs between the editor and each
		// shader compile worker (the workers refused every job: "Mismatched shader version")
		uint32 SM5Version = HashCombine(HashCombine(Version, GetTypeHash(Format.ToString())), GetTypeHash(UE_SHADER_WGSL_SM5_VER));
		SM5Version = HashCombine(SM5Version, TintStamp);
		return HashCombine(SM5Version, GetTypeHash(FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_SWEEP_DIR"))));
	}
	virtual void GetSupportedFormats(TArray<FName>& OutFormats) const override
	{
		OutFormats.Add(NAME_SF_WEBGPU_ES3_1);
		OutFormats.Add(NAME_SF_WEBGPU_SM5);
		OutFormats.Add(NAME_SF_WEBGPU_ES3_1_DEFERRED);
		OutFormats.Add(NAME_SF_WEBGL2);
	}
	virtual void ModifyShaderCompilerInput(FShaderCompilerInput& Input) const override
	{
		ModifyWGSLCompilerInput(Input);
	}
	virtual void CompilePreprocessedShader(const FShaderCompilerInput& Input, const FShaderPreprocessOutput& PreprocessOutput, FShaderCompilerOutput& Output) const override
	{
		CompileWGSLShader(Input, PreprocessOutput, Output);
	}
	virtual const TCHAR* GetPlatformIncludeDirectory() const override
	{
		// "/Platform/Wasm/Public/PlatformCommon.ush" (Engine/Platforms/Wasm/Shaders, mapped at module start-up)
		return TEXT("Wasm");
	}

private:
	uint32 ShaderConductorVersionHash;
};

class FShaderFormatWGSLModule : public IShaderFormatModule, public FShaderConductorModuleWrapper
{
public:
	virtual ~FShaderFormatWGSLModule() override
	{
		delete Singleton;
		Singleton = nullptr;
	}

	virtual void StartupModule() override
	{
		const FString Directory = FPaths::Combine(FPaths::EngineDir(), TEXT("Platforms/Wasm/Shaders"));
		if (IsInGameThread() && AllowShaderCompiling() && FPaths::DirectoryExists(Directory) && !AllShaderSourceDirectoryMappings().Contains(TEXT("/Platform/Wasm")))
		{
			AddShaderSourceDirectoryMapping(TEXT("/Platform/Wasm"), Directory);
		}
	}

	virtual IShaderFormat* GetShaderFormat() override
	{
		if (!Singleton)
		{
			Singleton = new FShaderFormatWGSL(FShaderConductorModuleWrapper::GetModuleVersionHash());
		}
		return Singleton;
	}

	virtual void ShutdownModule() override
	{
		CrossCompiler::FShaderConductorContext::Shutdown();
	}

private:
	IShaderFormat* Singleton = nullptr;
};

IMPLEMENT_MODULE(FShaderFormatWGSLModule, ShaderFormatWGSL);

#if WITH_TESTS

#include "Tests/TestHarnessAdapter.h"

// Run in the editor with `Automation RunTests Shaders.WGSL`
TEST_CASE_NAMED(FShaderFormatWGSLChosenBufferTest, "Shaders::WGSL::ReturnChosenRWBuffersThroughIf", "[EditorContext][EngineFilter]")
{
	// The text the pass makes of each return shape it takes, and functions it leaves alone
	struct FCase
	{
		const TCHAR* What;
		const TCHAR* Source;
		const TCHAR* Expected;   // null: left alone
	};
	static const FCase Cases[] =
	{
		{ TEXT("a ?: of two getters"),
			TEXT("RWBuffer<float> GetCurrBuffer() { return bGPU ? GetGPUBuffer() : GetCPUBuffer(); }"),
			TEXT("RWBuffer<float> GetCurrBuffer() { { if (bGPU) { RWBuffer<float> UEChosenBuffer = (GetGPUBuffer()); return UEChosenBuffer; } else { RWBuffer<float> UEChosenBuffer = (GetCPUBuffer()); return UEChosenBuffer; } } }") },
		{ TEXT("calls of every shape, an index and a comma expression"),
			TEXT("RWBuffer<float> GetCurrBuffer() { if (bA) return GetGPUBuffer(); if (bB) return Access.GetCPUBuffer(); if (bC) return Context.GetAccess().GetBuffer(); if (bD) return Getters[1].GetBuffer(); if (bE) return GetBuffer<float>(); if (bF) return ::GetGPUBuffer(); if (bG) return Buffers[1]; return Count++, GetCPUBuffer(); }"),
			TEXT("RWBuffer<float> GetCurrBuffer() { if (bA) { RWBuffer<float> UEChosenBuffer = (GetGPUBuffer()); return UEChosenBuffer; } if (bB) { RWBuffer<float> UEChosenBuffer = (Access.GetCPUBuffer()); return UEChosenBuffer; } if (bC) { RWBuffer<float> UEChosenBuffer = (Context.GetAccess().GetBuffer()); return UEChosenBuffer; } if (bD) { RWBuffer<float> UEChosenBuffer = (Getters[1].GetBuffer()); return UEChosenBuffer; } if (bE) { RWBuffer<float> UEChosenBuffer = (GetBuffer<float>()); return UEChosenBuffer; } if (bF) { RWBuffer<float> UEChosenBuffer = (::GetGPUBuffer()); return UEChosenBuffer; } if (bG) { RWBuffer<float> UEChosenBuffer = (Buffers[1]); return UEChosenBuffer; } { RWBuffer<float> UEChosenBuffer = (Count++, GetCPUBuffer()); return UEChosenBuffer; } }") },
		{ TEXT("a nested ?:"),
			TEXT("RWBuffer<int> GetBuffer() { return bA ? GetA() : bB ? GetB() : GetC(); }"),
			TEXT("RWBuffer<int> GetBuffer() { { if (bA) { RWBuffer<int> UEChosenBuffer = (GetA()); return UEChosenBuffer; } else { if (bB) { RWBuffer<int> UEChosenBuffer = (GetB()); return UEChosenBuffer; } else { RWBuffer<int> UEChosenBuffer = (GetC()); return UEChosenBuffer; } } } }") },
		{ TEXT("qualified names"),
			TEXT("RWBuffer<float> FAccess::GetCurrBuffer() { return bGPU ? GetGPUBuffer() : GetCPUBuffer(); }\nRWBuffer<int> NS::FAccess::GetBuffer() { return GetA(); }\n"),
			TEXT("RWBuffer<float> FAccess::GetCurrBuffer() { { if (bGPU) { RWBuffer<float> UEChosenBuffer = (GetGPUBuffer()); return UEChosenBuffer; } else { RWBuffer<float> UEChosenBuffer = (GetCPUBuffer()); return UEChosenBuffer; } } }\nRWBuffer<int> NS::FAccess::GetBuffer() { { RWBuffer<int> UEChosenBuffer = (GetA()); return UEChosenBuffer; } }\n") },
		{ TEXT("a typedef and a globallycoherent type"),
			TEXT("typedef RWBuffer<float> FFloatBuffer;\nFFloatBuffer GetCurrBuffer() { return bGPU ? GetGPUBuffer() : GetCPUBuffer(); }\ngloballycoherent RWBuffer<uint> GetCoherentBuffer() { return GetA(); }\n"),
			TEXT("typedef RWBuffer<float> FFloatBuffer;\nFFloatBuffer GetCurrBuffer() { { if (bGPU) { FFloatBuffer UEChosenBuffer = (GetGPUBuffer()); return UEChosenBuffer; } else { FFloatBuffer UEChosenBuffer = (GetCPUBuffer()); return UEChosenBuffer; } } }\ngloballycoherent RWBuffer<uint> GetCoherentBuffer() { { globallycoherent RWBuffer<uint> UEChosenBuffer = (GetA()); return UEChosenBuffer; } }\n") },
		{ TEXT("a typedef of a namespace, used qualified"),
			TEXT("namespace NS { typedef RWBuffer<float> FBuf; }\nNS::FBuf GetCurrBuffer() { return bGPU ? GetGPUBuffer() : GetCPUBuffer(); }\n"),
			TEXT("namespace NS { typedef RWBuffer<float> FBuf; }\nNS::FBuf GetCurrBuffer() { { if (bGPU) { NS::FBuf UEChosenBuffer = (GetGPUBuffer()); return UEChosenBuffer; } else { NS::FBuf UEChosenBuffer = (GetCPUBuffer()); return UEChosenBuffer; } } }\n") },
		{ TEXT("a qualified type that only shares an alias's name keeps its type"),
			TEXT("typedef RWBuffer<float> FBuffer;\nnamespace NS { typedef float FBuffer; }\nNS::FBuffer Scale(float X) { return X * 2; }\n"),
			TEXT("typedef RWBuffer<float> FBuffer;\nnamespace NS { typedef float FBuffer; }\nNS::FBuffer Scale(float X) { { NS::FBuffer UEChosenBuffer = (X * 2); return UEChosenBuffer; } }\n") },
		{ TEXT("a return over three lines keeps its line count"),
			TEXT("RWBuffer<float> GetCurrBuffer()\n{\n\treturn bGPU\n\t\t? GetGPUBuffer()\n\t\t: GetCPUBuffer();\n}\n"),
			TEXT("RWBuffer<float> GetCurrBuffer()\n{\n\t{ if (bGPU) { RWBuffer<float> UEChosenBuffer = (GetGPUBuffer()); return UEChosenBuffer; } else { RWBuffer<float> UEChosenBuffer = (GetCPUBuffer()); return UEChosenBuffer; } }\n\n\n}\n") },
		{ TEXT("plain references and other functions left alone"),
			TEXT("RWBuffer<float> Buffer;\nRWBuffer<float> GetBuffer() { return Buffer; }\nRWBuffer<float> GetMember() { return Access.Buffer; }\nRWBuffer<float> GetScoped() { return (FAccess::Buffer); }\nint GetStride() { return bGPU ? GPUStride : CPUStride; }\nRWBuffer<float> Declared(bool bGPU);\nvoid Write(RWBuffer<float> Target, uint Index) { Target[Index] = bGPU ? 1.0 : 2.0; }\n"),
			nullptr },
	};
	for (const FCase& Case : Cases)
	{
		FString Source(Case.Source);
		const int32 Changed = WGSL::ReturnChosenRWBuffersThroughIf(Source);
		const FString Expected(Case.Expected ? Case.Expected : Case.Source);
		CHECK_MESSAGE(FString::Printf(TEXT("%s: %d returns changed, text: %s"), Case.What, Changed, *Source),
			Source.Equals(Expected, ESearchCase::CaseSensitive) && ((Changed > 0) == (Case.Expected != nullptr)));
	}

	// The real compile: Niagara's data channel write template reduced to its return shapes (plus an out-of-line member through
	// a typedef, over three lines), through CompileWGSLShaderFrom's own text steps, DXC arguments and options, at HLSL 2018
	// (Niagara's default) and 2021 (CFLAG_HLSL2021): DXC makes SPIR-V of it (asserted; a failure there is what turns the shader
	// into a stub), and its result without the pass (reported). Each choice folds to a constant after inlining, as Niagara's
	// does (a buffer chosen at run time would need a pointer phi, which DXC's SPIR-V rejects with or without the pass)
	static const TCHAR* const Template = TEXT(R"(
typedef RWBuffer<float> FFloatBuffer;
RWBuffer<float> GPUBuffer;
RWBuffer<float> CPUBuffer;
RWBuffer<float> FirstBuffer;
RWBuffer<float> SecondBuffer;

struct FAccess
{
	bool bGPU;

	RWBuffer<float> GetGPUBuffer() { return GPUBuffer; }
	RWBuffer<float> GetCPUBuffer() { return CPUBuffer; }
	RWBuffer<float> GetCurrBuffer() { return bGPU ? GetGPUBuffer() : GetCPUBuffer(); }

	RWBuffer<float> GetFirstBuffer() { return FirstBuffer; }
	RWBuffer<float> GetSecondBuffer() { return SecondBuffer; }
	RWBuffer<float> GetCurrBufferByCalls() { if (bGPU) return GetFirstBuffer(); return GetSecondBuffer(); }

	FFloatBuffer GetCurrBufferOutOfLine();
};

FFloatBuffer FAccess::GetCurrBufferOutOfLine()
{
	return bGPU
		? GetFirstBuffer()
		: GetCPUBuffer();
}

void Write(RWBuffer<float> Buffer, uint Index, float Value)
{
	Buffer[Index] = Value;
}

[numthreads(64, 1, 1)]
void MainCS(uint3 DispatchThreadId : SV_DispatchThreadID)
{
	FAccess Access;
	Access.bGPU = true;
	Write(Access.GetCurrBuffer(), DispatchThreadId.x, 1.0);
	Write(Access.GetCurrBufferByCalls(), DispatchThreadId.x, 2.0);
	Write(Access.GetCurrBufferOutOfLine(), DispatchThreadId.x, 5.0);
	Access.bGPU = false;
	Write(Access.GetCurrBuffer(), DispatchThreadId.x, 3.0);
	Write(Access.GetCurrBufferByCalls(), DispatchThreadId.x, 4.0);
	Write(Access.GetCurrBufferOutOfLine(), DispatchThreadId.x, 6.0);
}
)");
	const FShaderConductorModuleWrapper Libraries;   // keeps DXC and ShaderConductor loaded, as the module does
	for (const bool bHlsl2021 : { false, true })
	{
		FShaderCompilerFlags CompilerFlags;
		if (bHlsl2021)
		{
			CompilerFlags.Add(CFLAG_HLSL2021);
		}
		const CrossCompiler::FShaderConductorOptions Options = WGSL::GetDxcOptions(CompilerFlags);
		const uint32 HlslVersion = Options.HlslVersion;
		for (const bool bWithPass : { true, false })
		{
			FString Source(Template);
			if (bWithPass)
			{
				WGSL::PrepareSourceForDxc(Source);
			}
			else
			{
				// The same steps without the pass
				if (WGSL::RewriteTypedBuffers(Source))
				{
					WGSL::DropDuplicateFunctions(Source);
				}
			}
			CrossCompiler::FShaderConductorContext Compiler;
			TArray<FString> ExtraDxcArgs;
			WGSL::AddDxcArguments(ExtraDxcArgs);
			const FShaderSource::FStringType Ansi(Source);
			TArray<uint32> Spirv;
			const bool bCompiled = Compiler.LoadSource(Ansi, TEXT("/Engine/Private/WGSLChosenBufferTest.usf"), TEXT("MainCS"), SF_Compute, nullptr, &ExtraDxcArgs)
				&& Compiler.CompileHlslToSpirv(Options, Spirv) && Spirv.Num() > 0;
			TArray<FShaderCompilerError> Errors;
			Compiler.FlushErrors(Errors);
			FString Messages;
			for (const FShaderCompilerError& Error : Errors)
			{
				Messages += Error.GetErrorString() + TEXT("\n");
			}
			if (bWithPass)
			{
				CHECK_MESSAGE(FString::Printf(TEXT("HLSL %u, with the pass: DXC compiles the template: %s"), HlslVersion, *Messages), bCompiled);
			}
			else
			{
				// Reported, not asserted: a DXC that finds the counter by itself would make the pass unnecessary, not wrong
				const FString Outcome = bCompiled ? FString(TEXT("compiles it too: the pass may no longer be needed")) : TEXT("fails as expected: ") + Messages;
				INFO(FString::Printf(TEXT("HLSL %u, without the pass: DXC %s"), HlslVersion, *Outcome));
			}
		}
	}
}

// Run in the editor with `Automation RunTests Shaders.WGSL`
TEST_CASE_NAMED(FShaderFormatWGSLSampleTypeTest, "Shaders::WGSL::DeclaredSampleTypes", "[EditorContext][EngineFilter]")
{
	// The engine's depth-holding parameters by name: uniform buffer prefixes and trailing digits drop, the rest matches exactly
	CHECK(WGSL::HoldsDepth(TEXT("MobileBasePass_SceneTextures_SceneDepthTexture")));
	CHECK(WGSL::HoldsDepth(TEXT("CubeFaceShadowDepthTexture3")));
	CHECK(WGSL::HoldsDepth(TEXT("MobileBasePass_SceneDepthCopyTexture")));
	CHECK(WGSL::HoldsDepth(TEXT("LocalLightShadowTexture")));
	CHECK_FALSE(WGSL::HoldsDepth(TEXT("StaticShadowDepthTexture")));
	CHECK_FALSE(WGSL::HoldsDepth(TEXT("SceneColorTexture")));

	// The textures a module samples through a sampler, as the RHI pairs them
	const TSet<FString> Textures = { TEXT("T0"), TEXT("T1"), TEXT("T2") };
	const TSet<FString> Samplers = { TEXT("S0") };
	TSet<FString> Sampled;
	TMap<FString, TSet<FString>> SamplersOf;
	CHECK(WGSL::SampledTextures(TEXT("let a = textureSample(T0, S0, uv); let b = textureLoad(T1, p, 0); let c = textureGather(0i, T2, S0, uv);"), Textures, Samplers, Sampled, &SamplersOf));
	CHECK(Sampled.Contains(TEXT("T0")));
	CHECK_FALSE(Sampled.Contains(TEXT("T1")));
	CHECK(Sampled.Contains(TEXT("T2")));
	// The pairs the cook marks the samplers from (a sampler of a texture declared unfilterable-float is non-filtering)
	CHECK(SamplersOf.Contains(TEXT("T0")) && SamplersOf[TEXT("T0")].Contains(TEXT("S0")));
	CHECK_FALSE(SamplersOf.Contains(TEXT("T1")));
	Sampled.Reset();
	CHECK(WGSL::SampledTextures(TEXT("let a = textureSampleLevel(T0, S0, f(uv[1], 2.0), 0.0);"), Textures, Samplers, Sampled));
	CHECK(Sampled.Contains(TEXT("T0")));
	// A texture or sampler passed in as a function parameter cannot be paired: the module declares nothing
	Sampled.Reset();
	CHECK_FALSE(WGSL::SampledTextures(TEXT("fn f(t : texture_2d<f32>, s : sampler) -> vec4f { return textureSample(t, s, vec2f()); }"), Textures, Samplers, Sampled));
}

// Run in the editor with `Automation RunTests Shaders.WGSL`
TEST_CASE_NAMED(FShaderFormatWGSLBarrierTest, "Shaders::WGSL::Barriers", "[EditorContext][EngineFilter]")
{
	if (!WGSL::FindTintLibrary())
	{
		return;
	}
	struct FBarrier
	{
		const TCHAR* Call;
		bool bMemoryOnly;
		bool bDeviceScope;
		int32 Workgroup, Storage, Texture;
	};
	static const FBarrier Barriers[] =
	{
		{ TEXT("GroupMemoryBarrier"), true, false, 1, 0, 0 },
		{ TEXT("DeviceMemoryBarrier"), true, true, 0, 1, 1 },
		{ TEXT("AllMemoryBarrier"), true, true, 1, 1, 1 },
		{ TEXT("GroupMemoryBarrierWithGroupSync"), false, false, 1, 0, 0 },
		{ TEXT("DeviceMemoryBarrierWithGroupSync"), false, true, 0, 1, 1 },
		{ TEXT("AllMemoryBarrierWithGroupSync"), false, true, 1, 1, 1 },
	};
	struct FFlow
	{
		const TCHAR* What;
		const TCHAR* Body;    // BARRIER: the barrier call
		bool bUniform;
	};
	static const FFlow Flows[] =
	{
		{ TEXT("uniform"), TEXT("Shared[Index] = Index; BARRIER(); Out[Index] = Shared[63 - Index];"), true },
		{ TEXT("under a uniform-buffer condition in a loop"),
			TEXT("Shared[Index] = Index; for (uint i = 0; i < NumIter; ++i) { if (Enable != 0) { BARRIER(); } Shared[Index] += Shared[(Index + 1) & 63]; } Out[Index] = Shared[63 - Index];"), true },
		{ TEXT("non-uniform (invocation index)"),
			TEXT("Shared[Index] = Index; if (Out[0] > Index) { BARRIER(); } Out[Index] = Shared[63 - Index];"), false },
		{ TEXT("non-uniform (a loop bounded by a wave value)"),
			TEXT("uint Tail = WaveReadLaneAt(Index * 3u, 0); for (uint Head = 0; Head < Tail; Head += 8) { Shared[Index] = Head; BARRIER(); Out[Index] += Shared[(Index + 1) & 63]; }"), false },
	};
	auto Count = [](const FString& Text, const TCHAR* What)
	{
		int32 N = 0;
		for (int32 At = Text.Find(What, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Text.Find(What, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 1))
		{
			++N;
		}
		return N;
	};

	const FShaderConductorModuleWrapper Libraries;   // keeps DXC and ShaderConductor loaded, as the module does
	const CrossCompiler::FShaderConductorOptions Options = WGSL::GetDxcOptions(FShaderCompilerFlags());
	for (const FBarrier& Barrier : Barriers)
	{
		for (const FFlow& Flow : Flows)
		{
			const FString Source = FString::Printf(TEXT("RWStructuredBuffer<uint> Out;\ncbuffer Params { uint NumIter; uint Enable; };\ngroupshared uint Shared[64];\n")
				TEXT("[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\t%s\n}\n"), *FString(Flow.Body).Replace(TEXT("BARRIER"), Barrier.Call, ESearchCase::CaseSensitive));
			const FString What = FString::Printf(TEXT("%s, %s"), Barrier.Call, Flow.What);
			CrossCompiler::FShaderConductorContext Compiler;
			TArray<FString> ExtraDxcArgs;
			WGSL::AddDxcArguments(ExtraDxcArgs);
			const FShaderSource::FStringType Ansi(Source);
			TArray<uint32> Spirv;
			const ANSICHAR* StripArgs[] = { "--strip-reflect" };
			const bool bCompiled = Compiler.LoadSource(Ansi, TEXT("/Engine/Private/WGSLBarrierTest.usf"), TEXT("MainCS"), SF_Compute, nullptr, &ExtraDxcArgs)
				&& Compiler.CompileHlslToSpirv(Options, Spirv) && Spirv.Num() > 0 && Compiler.OptimizeSpirv(Spirv, StripArgs, UE_ARRAY_COUNT(StripArgs));
			TArray<FShaderCompilerError> DxcErrors;
			Compiler.FlushErrors(DxcErrors);
			if (!bCompiled)
			{
				FString Messages;
				for (const FShaderCompilerError& Error : DxcErrors)
				{
					Messages += Error.GetErrorString() + TEXT("\n");
				}
				CHECK_MESSAGE(FString::Printf(TEXT("%s: DXC compiles the fixture: %s"), *What, *Messages), bCompiled);
				continue;
			}

			for (const FName Format : { NAME_SF_WEBGPU_ES3_1, NAME_SF_WEBGPU_SM5 })
			{
				FShaderCompilerInput Input;
				Input.ShaderFormat = Format;
				const FString Where = FString::Printf(TEXT("%s, %s"), *What, *Format.ToString());

				if (Barrier.bMemoryOnly)
				{
					FString Unused;
					FShaderCompilerOutput Raw;
					const bool bRawTranslated = WGSL::RunTint(Input, Spirv, Unused, Raw);
					const FString RawError = Raw.Errors.Num() ? Raw.Errors.Last().StrippedErrorMessage : FString();
					CHECK_MESSAGE(FString::Printf(TEXT("%s: without the passes Tint rejects OpMemoryBarrier: %s"), *Where, *RawError),
						!bRawTranslated && RawError.Contains(TEXT("OpMemoryBarrier")));
				}

				TArray<uint32> Rewritten = Spirv;
				int32 DeviceScope = 0;
				const int32 Promoted = WGSL::PromoteMemoryBarriers(Rewritten, DeviceScope);
				DeviceScope += WGSL::NarrowBarrierMemoryScope(Rewritten);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: %d memory-only barrier(s) rewritten"), *Where, Promoted), Promoted == (Barrier.bMemoryOnly ? 1 : 0));
				CHECK_MESSAGE(FString::Printf(TEXT("%s: %d device-scope barrier(s) written at workgroup scope"), *Where, DeviceScope), DeviceScope == (Barrier.bDeviceScope ? 1 : 0));

				FString Wgsl;
				FShaderCompilerOutput Output;
				const bool bTranslated = WGSL::RunTint(Input, Rewritten, Wgsl, Output);
				const FString Error = Output.Errors.Num() ? Output.Errors.Last().StrippedErrorMessage : FString();
				if (Flow.bUniform)
				{
					CHECK_MESSAGE(FString::Printf(TEXT("%s: translates: %s"), *Where, *Error), bTranslated);
					CHECK_MESSAGE(FString::Printf(TEXT("%s: WGSL barriers"), *Where),
						Count(Wgsl, TEXT("workgroupBarrier()")) == Barrier.Workgroup && Count(Wgsl, TEXT("storageBarrier()")) == Barrier.Storage
						&& Count(Wgsl, TEXT("textureBarrier()")) == Barrier.Texture);
					FString ValidateError;
					const bool bValid = !bTranslated || WGSL::ValidateWgsl(Wgsl, ValidateError, 0.0, WGSL::IsDesktopTier(Format));
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the WGSL validates: %s"), *Where, *ValidateError), bValid);
				}
				else
				{
					CHECK_MESSAGE(FString::Printf(TEXT("%s: refused as non-uniform: %s"), *Where, *Error),
						!bTranslated && Error.Contains(TEXT("must only be called from uniform control flow")));
				}
			}
		}
	}

	auto CompileFixture = [&Options](const TCHAR* Source, const TCHAR* Entry, EShaderFrequency Frequency, TArray<uint32>& OutSpirv)
	{
		CrossCompiler::FShaderConductorContext Compiler;
		TArray<FString> ExtraDxcArgs;
		WGSL::AddDxcArguments(ExtraDxcArgs);
		const FShaderSource::FStringType Ansi(Source);
		const ANSICHAR* StripArgs[] = { "--strip-reflect" };
		return Compiler.LoadSource(Ansi, TEXT("/Engine/Private/WGSLBarrierTest.usf"), Entry, Frequency, nullptr, &ExtraDxcArgs)
			&& Compiler.CompileHlslToSpirv(Options, OutSpirv) && OutSpirv.Num() > 5 && Compiler.OptimizeSpirv(OutSpirv, StripArgs, UE_ARRAY_COUNT(StripArgs));
	};
	auto HasWorkgroupScopeConstant = [](const TArray<uint32>& Spirv)
	{
		TSet<uint32> UintTypes;
		for (int32 Word = 5; Word < Spirv.Num() && (Spirv[Word] >> 16) > 0;)
		{
			const uint32 Words = Spirv[Word] >> 16, Opcode = Spirv[Word] & 0xFFFF;
			if (Opcode == 21 /* OpTypeInt */ && Words == 4 && Spirv[Word + 2] == 32 && Spirv[Word + 3] == 0)
			{
				UintTypes.Add(Spirv[Word + 1]);
			}
			else if (Opcode == 43 /* OpConstant */ && Words == 4 && UintTypes.Contains(Spirv[Word + 1]) && Spirv[Word + 3] == 2)
			{
				return true;
			}
			Word += Words;
		}
		return false;
	};

	{
		TArray<uint32> Spirv;
		if (CompileFixture(TEXT("RWStructuredBuffer<uint> Out;\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tOut[Index] = Index;\n\tDeviceMemoryBarrier();\n\tOut[63 - Index] += 1;\n}\n"),
			TEXT("MainCS"), SF_Compute, Spirv))
		{
			const bool bHadScope = HasWorkgroupScopeConstant(Spirv);
			CHECK_FALSE_MESSAGE(TEXT("the device-only fixture has no Workgroup scope constant, so the pass adds one"), bHadScope);
			const uint32 Bound = Spirv[3];
			TArray<uint32> Rewritten = Spirv;
			int32 DeviceScope = 0;
			CHECK(WGSL::PromoteMemoryBarriers(Rewritten, DeviceScope) == 1);
			CHECK(DeviceScope == 1);
			CHECK_MESSAGE(FString::Printf(TEXT("the id bound grows exactly when a constant is added (the module had one: %d)"), bHadScope ? 1 : 0),
				Rewritten[3] == (bHadScope ? Bound : Bound + 1));
			CHECK_MESSAGE(FString(TEXT("one word more for the barrier, four for an added constant")), Rewritten.Num() == Spirv.Num() + 1 + (bHadScope ? 0 : 4));
			CHECK(HasWorkgroupScopeConstant(Rewritten));
			for (const FName Format : { NAME_SF_WEBGPU_ES3_1, NAME_SF_WEBGPU_SM5 })
			{
				FShaderCompilerInput Input;
				Input.ShaderFormat = Format;
				FString Wgsl;
				FShaderCompilerOutput Output;
				const bool bTranslated = WGSL::RunTint(Input, Rewritten, Wgsl, Output);
				CHECK_MESSAGE(FString::Printf(TEXT("the device-only module translates (%s): %s"), *Format.ToString(), Output.Errors.Num() ? *Output.Errors.Last().StrippedErrorMessage : TEXT("")),
					bTranslated && Count(Wgsl, TEXT("storageBarrier()")) == 1 && Count(Wgsl, TEXT("textureBarrier()")) == 1);
			}
		}
		else
		{
			CHECK_MESSAGE(FString(TEXT("DXC compiles the device-scope fixture")), false);
		}
	}

	{
		struct FUntouched
		{
			const TCHAR* What;
			const TCHAR* Source;
			const TCHAR* Entry;
			EShaderFrequency Frequency;
		};
		static const FUntouched Untouched[] =
		{
			{ TEXT("a compute module with only group-sync barriers"),
				TEXT("RWStructuredBuffer<uint> Out;\ngroupshared uint Shared[64];\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tShared[Index] = Index;\n\tAllMemoryBarrierWithGroupSync();\n\tOut[Index] = Shared[63 - Index];\n}\n"),
				TEXT("MainCS"), SF_Compute },
			{ TEXT("a pixel module with DeviceMemoryBarrier"),
				TEXT("RWStructuredBuffer<uint> Out;\nfloat4 MainPS(float4 Position : SV_Position) : SV_Target0\n{\n\tOut[uint(Position.x)] = 1;\n\tDeviceMemoryBarrier();\n\tOut[uint(Position.y)] += 1;\n\treturn 1;\n}\n"),
				TEXT("MainPS"), SF_Pixel },
		};
		for (const FUntouched& Case : Untouched)
		{
			TArray<uint32> Spirv;
			if (!CompileFixture(Case.Source, Case.Entry, Case.Frequency, Spirv))
			{
				CHECK_MESSAGE(FString::Printf(TEXT("DXC compiles %s"), Case.What), false);
				continue;
			}
			TArray<uint32> Rewritten = Spirv;
			int32 DeviceScope = -1;
			CHECK_MESSAGE(FString::Printf(TEXT("%s: nothing rewritten"), Case.What), WGSL::PromoteMemoryBarriers(Rewritten, DeviceScope) == 0 && DeviceScope == 0);
			CHECK_MESSAGE(FString::Printf(TEXT("%s: the same words"), Case.What), Rewritten == Spirv);
		}
	}

	if (FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_NO_STUB_SHADERS")).IsEmpty())
	{
		struct FCompileCase
		{
			const TCHAR* What;
			const TCHAR* Source;
			const TCHAR* Entry;
			EShaderFrequency Frequency;
			bool bStub;
			int32 MemoryBarriers, DeviceScopeBarriers;
			const TCHAR* StubLine;
		};
		static const FCompileCase Cases[] =
		{
			{ TEXT("GroupMemoryBarrier, uniform"),
				TEXT("RWStructuredBuffer<uint> Out;\ngroupshared uint Shared[64];\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tShared[Index] = Index;\n\tGroupMemoryBarrier();\n\tOut[Index] = Shared[63 - Index];\n}\n"),
				TEXT("MainCS"), SF_Compute, false, 1, 0, nullptr },
			{ TEXT("DeviceMemoryBarrier, uniform"),
				TEXT("RWStructuredBuffer<uint> Out;\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tOut[Index] = Index;\n\tDeviceMemoryBarrier();\n\tOut[63 - Index] += 1;\n}\n"),
				TEXT("MainCS"), SF_Compute, false, 1, 1, nullptr },
			{ TEXT("AllMemoryBarrierWithGroupSync, uniform"),
				TEXT("RWStructuredBuffer<uint> Out;\ngroupshared uint Shared[64];\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tShared[Index] = Index;\n\tAllMemoryBarrierWithGroupSync();\n\tOut[Index] = Shared[63 - Index];\n}\n"),
				TEXT("MainCS"), SF_Compute, false, 0, 1, nullptr },
			{ TEXT("GroupMemoryBarrier, non-uniform"),
				TEXT("RWStructuredBuffer<uint> Out;\ngroupshared uint Shared[64];\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tShared[Index] = Index;\n\tif (Out[0] > Index) { GroupMemoryBarrier(); }\n\tOut[Index] = Shared[63 - Index];\n}\n"),
				TEXT("MainCS"), SF_Compute, true, 1, 0, TEXT("memory-only barrier(s) written with group sync (WGSL allows barriers only in uniform control flow)") },
			{ TEXT("DeviceMemoryBarrier, non-uniform"),
				TEXT("RWStructuredBuffer<uint> Out;\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tOut[Index] = Index;\n\tif (Out[0] > Index) { DeviceMemoryBarrier(); }\n\tOut[63 - Index] += 1;\n}\n"),
				TEXT("MainCS"), SF_Compute, true, 1, 1, TEXT("memory-only barrier(s) written with group sync (WGSL allows barriers only in uniform control flow)") },
			{ TEXT("L1 (known limit): GroupMemoryBarrier after a loop whose exit reads a read-write buffer"),
				TEXT("RWStructuredBuffer<uint> Out;\ngroupshared uint Shared[64];\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tShared[Index] = Index;\n\tuint Spin = 0;\n\twhile (Out[0] == 0) { Spin++; }\n\tGroupMemoryBarrier();\n\tOut[Index + 1] = Shared[63 - Index] + Spin;\n}\n"),
				TEXT("MainCS"), SF_Compute, false, 1, 0, nullptr },
			{ TEXT("L2: GroupMemoryBarrier inside a loop whose exit reads a read-write buffer"),
				TEXT("RWStructuredBuffer<uint> Out;\ngroupshared uint Shared[64];\n[numthreads(64, 1, 1)]\nvoid MainCS(uint Index : SV_GroupIndex)\n{\n\tShared[Index] = Index;\n\tuint Spin = 0;\n\twhile (Out[0] == 0) { GroupMemoryBarrier(); Spin++; }\n\tOut[Index + 1] = Shared[63 - Index] + Spin;\n}\n"),
				TEXT("MainCS"), SF_Compute, true, 1, 0, TEXT("memory-only barrier(s) written with group sync (WGSL allows barriers only in uniform control flow)") },
			{ TEXT("DeviceMemoryBarrier in a pixel shader"),
				TEXT("RWStructuredBuffer<uint> Out;\nfloat4 MainPS(float4 Position : SV_Position) : SV_Target0\n{\n\tOut[uint(Position.x)] = 1;\n\tDeviceMemoryBarrier();\n\tOut[uint(Position.y)] += 1;\n\treturn 1;\n}\n"),
				TEXT("MainPS"), SF_Pixel, true, 0, 0, TEXT("OpMemoryBarrier") },
		};
		auto IsBarrierNote = [](const FShaderCompilerError& Error, const TCHAR* What)
		{
			return Error.StrippedErrorMessage.StartsWith(TEXT("warning: WGSL: ")) && Error.StrippedErrorMessage.Contains(What);
		};
		for (const FCompileCase& Case : Cases)
		{
			for (const FName Format : { NAME_SF_WEBGPU_ES3_1, NAME_SF_WEBGPU_SM5 })
			{
				FShaderCompilerInput Input;
				Input.ShaderFormat = Format;
				Input.Target.Frequency = Case.Frequency;
				Input.EntryPointName = Case.Entry;
				Input.VirtualSourceFilePath = TEXT("/Engine/Private/WGSLBarrierTest.usf");
				FShaderCompilerOutput Output;
				WGSL::FSweepInfo Sweep;
				WGSL::GTintUnavailable = false;
				const int32 Bytes = CompileWGSLShaderFrom(Input, Case.Source, Output, Sweep);
				FString Messages;
				for (const FShaderCompilerError& Error : Output.Errors)
				{
					Messages += Error.StrippedErrorMessage + TEXT(" | ");
				}
				const FString Where = FString::Printf(TEXT("%s, %s (messages: %s)"), Case.What, *Format.ToString(), *Messages);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: compiles"), *Where), Output.bSucceeded);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: %s"), *Where, Case.bStub ? TEXT("a stub") : TEXT("translated")), Sweep.Why.IsEmpty() != Case.bStub && (Bytes > 0) != Case.bStub);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: sweep counts %d / %d"), *Where, Sweep.MemoryBarriers, Sweep.DeviceScopeBarriers),
					Sweep.MemoryBarriers == Case.MemoryBarriers && Sweep.DeviceScopeBarriers == Case.DeviceScopeBarriers);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: logs its messages exactly when a device scope was narrowed or it is a stub"), *Where),
					Output.bForceLogDiagnosticMessages == (Case.bStub || Case.DeviceScopeBarriers > 0));
				const bool bMemoryNote = Output.Errors.ContainsByPredicate([&IsBarrierNote](const FShaderCompilerError& Error) { return IsBarrierNote(Error, TEXT("memory barrier(s) without group sync")); });
				const bool bDeviceNote = Output.Errors.ContainsByPredicate([&IsBarrierNote](const FShaderCompilerError& Error) { return IsBarrierNote(Error, TEXT("device-scope barrier(s)")); });
				CHECK_MESSAGE(FString::Printf(TEXT("%s: the barrier notes only on a translated module"), *Where),
					bMemoryNote == (!Case.bStub && Case.MemoryBarriers > 0) && bDeviceNote == (!Case.bStub && Case.DeviceScopeBarriers > 0));
				if (bDeviceNote)
				{
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the device-scope note names the shader"), *Where),
						Output.Errors.ContainsByPredicate([](const FShaderCompilerError& Error) { return Error.StrippedErrorMessage.Contains(TEXT("/Engine/Private/WGSLBarrierTest.usf|MainCS: ")); }));
				}
				if (bMemoryNote)
				{
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the memory-only note names the shader"), *Where),
						Output.Errors.ContainsByPredicate([](const FShaderCompilerError& Error) { return Error.StrippedErrorMessage.Contains(TEXT("/Engine/Private/WGSLBarrierTest.usf|MainCS: ")) && Error.StrippedErrorMessage.Contains(TEXT("without group sync")); }));
				}
				// The device-scope report goes with the code, the part of a result the shader cache and the DDC keep
				{
					const TConstArrayView<uint8> Code = Output.ShaderCode.GetReadView();
					int32 MarkerSize = -1;
					const uint8* Marker = Code.Num() > 0 ? FShaderCodeReader(Code).FindOptionalDataAndSize(EShaderOptionalDataKey(WebGPUNarrowedBarriersOptionalDataKey), MarkerSize) : nullptr;
					FString MarkedShader;
					int32 MarkedCount = 0;
					const bool bMarked = Marker && MarkerSize > 1 && WebGPUParseNarrowedBarriers(FAnsiStringView(reinterpret_cast<const ANSICHAR*>(Marker), MarkerSize - 1), MarkedShader, MarkedCount);
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the code carries the device-scope report exactly when the note is there"), *Where), bMarked == bDeviceNote);
					if (bMarked)
					{
						CHECK_MESSAGE(FString::Printf(TEXT("%s: the report names the shader and the count (%s, %d)"), *Where, *MarkedShader, MarkedCount),
							MarkedShader == TEXT("/Engine/Private/WGSLBarrierTest.usf|MainCS") && MarkedCount == Case.DeviceScopeBarriers);
						// What the cache keeps of the result: its serialization for the cache drops the messages (so the note)
						TArray<uint8> Cached;
						FMemoryWriter Writer(Cached);
						Output.bSerializingForCache = true;
						Writer << Output;
						FShaderCompilerOutput FromCache;
						FMemoryReader Reader(Cached);
						Reader << FromCache;
						CHECK_MESSAGE(FString::Printf(TEXT("%s: a cached result has no notes"), *Where), FromCache.Errors.IsEmpty() && FromCache.bSucceeded);
					}
				}
				if (Case.bStub)
				{
					const FShaderCompilerError* First = Output.Errors.FindByPredicate([](const FShaderCompilerError& Error) { return Error.StrippedErrorMessage.StartsWith(TEXT("warning: WGSL stub (")); });
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the stub's first line names the cause (%s)"), *Where, Case.StubLine), First && First->StrippedErrorMessage.Contains(Case.StubLine));
					// FinishWGSLStub keeps the first 300 characters
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the cooked stub line keeps the translator's text"), *Where),
						Case.MemoryBarriers == 0 || (First && First->StrippedErrorMessage.Left(300).Contains(TEXT("must only be called from uniform control flow"))));
				}
				else
				{
					CHECK_MESSAGE(FString::Printf(TEXT("%s: the WGSL has the barrier"), *Where),
						Sweep.Wgsl.Contains(TEXT("workgroupBarrier()")) || Sweep.Wgsl.Contains(TEXT("storageBarrier()")));
				}
			}
		}
	}
}

// A shader with atomics on a texture (the hair strands visibility raster's InterlockedMax/InterlockedAdd on its RWTexture2D)
// compiles to a stub whose compile output is always logged and names the shader; the same atomics on a buffer translate
TEST_CASE_NAMED(FShaderFormatWGSLTextureAtomicsStubTest, "Shaders::WGSL::TextureAtomicsStub", "[EditorContext][EngineFilter]")
{
	if (!WGSL::FindTintLibrary() || !FPlatformMisc::GetEnvironmentVariable(TEXT("WEBGPU_NO_STUB_SHADERS")).IsEmpty())
	{
		return;
	}
	struct FCase
	{
		const TCHAR* What;
		const TCHAR* Source;
		bool bStub;
	};
	static const FCase Cases[] =
	{
		{ TEXT("atomics on a RWTexture2D"),
			TEXT("RWTexture2D<uint> OutTex;\n[numthreads(8, 8, 1)]\nvoid MainCS(uint3 Id : SV_DispatchThreadID)\n{\n\tuint Old;\n\tInterlockedMax(OutTex[Id.xy], Id.x, Old);\n\tInterlockedAdd(OutTex[Id.xy + 1], 1);\n}\n"), true },
		{ TEXT("atomics on a RWStructuredBuffer"),
			TEXT("RWStructuredBuffer<uint> OutBuf;\n[numthreads(8, 8, 1)]\nvoid MainCS(uint3 Id : SV_DispatchThreadID)\n{\n\tuint Old;\n\tInterlockedMax(OutBuf[Id.y * 64 + Id.x], Id.x, Old);\n\tInterlockedAdd(OutBuf[Id.y * 64 + Id.x + 1], 1);\n}\n"), false },
	};
	for (const FCase& Case : Cases)
	{
		for (const FName Format : { NAME_SF_WEBGPU_ES3_1, NAME_SF_WEBGPU_SM5, NAME_SF_WEBGPU_ES3_1_DEFERRED })
		{
			FShaderCompilerInput Input;
			Input.ShaderFormat = Format;
			Input.Target.Frequency = SF_Compute;
			Input.EntryPointName = TEXT("MainCS");
			Input.VirtualSourceFilePath = TEXT("/Engine/Private/WGSLTextureAtomicsTest.usf");
			FShaderCompilerOutput Output;
			WGSL::FSweepInfo Sweep;
			WGSL::GTintUnavailable = false;
			const int32 Bytes = CompileWGSLShaderFrom(Input, Case.Source, Output, Sweep);
			FString Messages;
			for (const FShaderCompilerError& Error : Output.Errors)
			{
				Messages += Error.StrippedErrorMessage + TEXT(" | ");
			}
			const FString Where = FString::Printf(TEXT("%s, %s (messages: %s)"), Case.What, *Format.ToString(), *Messages);
			CHECK_MESSAGE(FString::Printf(TEXT("%s: compiles"), *Where), Output.bSucceeded);
			const FString Named = FString::Printf(TEXT("warning: WGSL stub shader /Engine/Private/WGSLTextureAtomicsTest.usf|MainCS (%s, texture atomics): "), *Format.ToString());
			const bool bNamed = Output.Errors.ContainsByPredicate([&Named](const FShaderCompilerError& Error) { return Error.StrippedErrorMessage.StartsWith(Named); });
			if (Case.bStub)
			{
				CHECK_MESSAGE(FString::Printf(TEXT("%s: a texture atomics stub"), *Where), Sweep.Why == TEXT("texture atomics") && Bytes == 0);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: the stub's messages are always logged"), *Where), Output.bForceLogDiagnosticMessages);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: one warning names the shader"), *Where), bNamed);
				const FShaderCompilerError* First = Output.Errors.FindByPredicate([](const FShaderCompilerError& Error) { return Error.StrippedErrorMessage.StartsWith(TEXT("warning: WGSL stub (")); });
				CHECK_MESSAGE(FString::Printf(TEXT("%s: the stub's first line names the cause"), *Where), First && First->StrippedErrorMessage.Contains(TEXT("have no WGSL equivalent")));
			}
			else
			{
				CHECK_MESSAGE(FString::Printf(TEXT("%s: translated"), *Where), Sweep.Why.IsEmpty() && Bytes > 0 && !bNamed && !Output.bForceLogDiagnosticMessages);
				CHECK_MESSAGE(FString::Printf(TEXT("%s: the WGSL has the buffer atomics"), *Where), Sweep.Wgsl.Contains(TEXT("atomicMax(")) && Sweep.Wgsl.Contains(TEXT("atomicAdd(")));
			}
		}
	}
}

#endif // WITH_TESTS
