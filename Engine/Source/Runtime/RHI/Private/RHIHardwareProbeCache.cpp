// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RHIHardwareProbeCache.h"

#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Logging/LogMacros.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Crc.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "RHI.h"

#if PLATFORM_APPLE || PLATFORM_ANDROID || PLATFORM_UNIX
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#elif PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogRHIHardwareProbeCache, Log, All);

namespace
{
	static TAutoConsoleVariable<int32> CVarHardwareProbeEnable(
		TEXT("r.HardwareProbe.Enable"),
		1,
		TEXT("Enable the first-launch GPU/driver capability micro-probe cached per (GPU, Driver, OS) (default 1 on standalone games)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarHardwareProbeEnableInEditor(
		TEXT("r.HardwareProbe.EnableInEditor"),
		0,
		TEXT("Allow automatic first-launch hardware probing inside Editor sessions (default 0; use r.HardwareProbe.RunNow to run manually)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarHardwareProbeMinAsyncOverlapPct(
		TEXT("r.HardwareProbe.MinAsyncOverlapPct"),
		5.0f,
		TEXT("Minimum dual-queue GPU overlap time reduction (%) required to enable auto Async Compute (default 5.0)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarHardwareProbeMinParallelSpeedup(
		TEXT("r.HardwareProbe.MinParallelSpeedup"),
		1.15f,
		TEXT("Minimum multi-threaded vs single-threaded CPU recording speedup required to enable auto Parallel Recording (default 1.15)."),
		ECVF_Default);

	static TAutoConsoleVariable<int32> CVarHardwareProbeMinCoresForParallel(
		TEXT("r.HardwareProbe.MinCoresForParallel"),
		6,
		TEXT("Minimum CPU core count required to enable auto Parallel Recording (default 6)."),
		ECVF_Default);

	static TAutoConsoleVariable<float> CVarHardwareProbeMaxFP16AbsError(
		TEXT("r.HardwareProbe.MaxFP16AbsError"),
		0.05f,
		TEXT("Maximum tolerated absolute error between fp16 and fp32 ALU verification outputs (default 0.05)."),
		ECVF_Default);

	static FCriticalSection GActiveProbeResultCS;
	static FRHIHardwareProbeResult GActiveProbeResult;
	static FString GCanonicalFingerprint;
	static FString GCacheDirectoryOverride;
	static TSet<FString> GActiveProcessSentinelKeys;
	static bool GHostImageCopyDeviceVerified = false;

	static FString GetDefaultCacheDirectory()
	{
		FScopeLock Lock(&GActiveProbeResultCS);
		if (!GCacheDirectoryOverride.IsEmpty())
		{
			return GCacheDirectoryOverride;
		}
		return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Config"));
	}

	static FString ResolveNativeWritablePath(const FString& InPath)
	{
		if (InPath.IsEmpty())
		{
			return InPath;
		}
		// Translate Unreal's virtual/relative Saved-directory paths to native OS writable paths
		// (essential on iOS & Android sandboxes before raw POSIX open/rename/unlink calls).
		FString NativePath = IFileManager::Get().ConvertToAbsolutePathForExternalAppForWrite(*InPath);
		if (NativePath.IsEmpty())
		{
			NativePath = FPaths::ConvertRelativePathToFull(InPath);
		}
		FPaths::NormalizeFilename(NativePath);
		return NativePath;
	}

	static FString MakeSentinelKey(const FString& CachePath, const FString& Fingerprint)
	{
		return ResolveNativeWritablePath(CachePath) + TEXT("|") + Fingerprint;
	}

	static FString EscapeToken(const FString& Input)
	{
		FString Trimmed = Input;
		Trimmed.TrimStartAndEndInline();
		if (Trimmed.IsEmpty())
		{
			return TEXT("Unknown");
		}

		FString Out;
		Out.Reserve(Trimmed.Len() + 8);
		for (TCHAR Ch : Trimmed)
		{
			if ((Ch >= TEXT('A') && Ch <= TEXT('Z'))
				|| (Ch >= TEXT('a') && Ch <= TEXT('z'))
				|| (Ch >= TEXT('0') && Ch <= TEXT('9'))
				|| Ch == TEXT('.') || Ch == TEXT('-') || Ch == TEXT('_') || Ch == TEXT(' '))
			{
				Out.AppendChar(Ch);
			}
			else
			{
				Out += FString::Printf(TEXT("%%%02X"), static_cast<uint32>(static_cast<uint8>(Ch)));
			}
		}
		return Out;
	}

	static FString StripValidationSuffix(const TCHAR* RhiName)
	{
		FString Name = RhiName ? FString(RhiName) : FString();
		if (Name.EndsWith(TEXT("_Validation"), ESearchCase::IgnoreCase))
		{
			Name.LeftChopInline(11, EAllowShrinking::No);
		}
		return Name;
	}

	static FString ResolveCachePath(const FString& Fingerprint, const FString& OverrideFilePath)
	{
		return OverrideFilePath.IsEmpty()
			? FRHIHardwareProbeCache::GetCacheFilePathForFingerprint(Fingerprint)
			: OverrideFilePath;
	}

	static bool ParseStatus(const FString& Value, ERHIHardwareProbeStatus& OutStatus)
	{
		if (Value.Equals(TEXT("NotRun"), ESearchCase::IgnoreCase))
		{
			OutStatus = ERHIHardwareProbeStatus::NotRun;
			return true;
		}
		if (Value.Equals(TEXT("InProgress"), ESearchCase::IgnoreCase))
		{
			OutStatus = ERHIHardwareProbeStatus::InProgress;
			return true;
		}
		if (Value.Equals(TEXT("Passed"), ESearchCase::IgnoreCase))
		{
			OutStatus = ERHIHardwareProbeStatus::Passed;
			return true;
		}
		if (Value.Equals(TEXT("FailedDriverCrash"), ESearchCase::IgnoreCase))
		{
			OutStatus = ERHIHardwareProbeStatus::FailedDriverCrash;
			return true;
		}
		if (Value.Equals(TEXT("Unsupported"), ESearchCase::IgnoreCase))
		{
			OutStatus = ERHIHardwareProbeStatus::Unsupported;
			return true;
		}
		return false;
	}

	static FString SerializeResult(const FRHIHardwareProbeResult& Result)
	{
		FString Text;
		Text.Reserve(1024);
		Text += FString::Printf(TEXT("SchemaVersion=%u\n"), Result.SchemaVersion);
		Text += FString::Printf(TEXT("Status=%s\n"), FRHIHardwareProbeCache::LexToString(Result.Status));
		Text += FString::Printf(TEXT("Fingerprint=%s\n"), *Result.Fingerprint);
		Text += FString::Printf(TEXT("NumCores=%d\n"), Result.NumCores);
		Text += FString::Printf(TEXT("AsyncComputeBeneficial=%d\n"), Result.bAsyncComputeBeneficial ? 1 : 0);
		Text += FString::Printf(TEXT("ParallelRecordingBeneficial=%d\n"), Result.bParallelRecordingBeneficial ? 1 : 0);
		Text += FString::Printf(TEXT("FP16RealTypesVerified=%d\n"), Result.bFP16RealTypesVerified ? 1 : 0);
		Text += FString::Printf(TEXT("HostImageCopyVerified=%d\n"), Result.bHostImageCopyVerified ? 1 : 0);
		Text += FString::Printf(TEXT("AsyncProbeExecuted=%d\n"), Result.bAsyncProbeExecuted ? 1 : 0);
		Text += FString::Printf(TEXT("AsyncSerialMs=%.4f\n"), Result.AsyncSerialMs);
		Text += FString::Printf(TEXT("AsyncConcurrentMs=%.4f\n"), Result.AsyncConcurrentMs);
		Text += FString::Printf(TEXT("AsyncOverlapSpeedupPct=%.2f\n"), Result.AsyncOverlapSpeedupPct);
		Text += FString::Printf(TEXT("ParallelProbeExecuted=%d\n"), Result.bParallelProbeExecuted ? 1 : 0);
		Text += FString::Printf(TEXT("SingleThreadRecordMs=%.4f\n"), Result.SingleThreadRecordMs);
		Text += FString::Printf(TEXT("ParallelRecordMs=%.4f\n"), Result.ParallelRecordMs);
		Text += FString::Printf(TEXT("ParallelRecordSpeedup=%.4f\n"), Result.ParallelRecordSpeedup);
		Text += FString::Printf(TEXT("FP16ProbeExecuted=%d\n"), Result.bFP16ProbeExecuted ? 1 : 0);
		Text += FString::Printf(TEXT("FP16Finite=%d\n"), Result.bFP16Finite ? 1 : 0);
		Text += FString::Printf(TEXT("FP32AluMs=%.4f\n"), Result.FP32AluMs);
		Text += FString::Printf(TEXT("FP16AluMs=%.4f\n"), Result.FP16AluMs);
		Text += FString::Printf(TEXT("FP16SpeedupRatio=%.4f\n"), Result.FP16SpeedupRatio);
		Text += FString::Printf(TEXT("FP16MaxAbsError=%.6f\n"), Result.FP16MaxAbsError);
		Text += FString::Printf(TEXT("TotalProbeDurationMs=%.2f\n"), Result.TotalProbeDurationMs);
		return Text;
	}

	static bool AreMeasurementsFinite(const FRHIHardwareProbeResult& R)
	{
		return FMath::IsFinite(R.AsyncSerialMs)
			&& FMath::IsFinite(R.AsyncConcurrentMs)
			&& FMath::IsFinite(R.AsyncOverlapSpeedupPct)
			&& FMath::IsFinite(R.SingleThreadRecordMs)
			&& FMath::IsFinite(R.ParallelRecordMs)
			&& FMath::IsFinite(R.ParallelRecordSpeedup)
			&& FMath::IsFinite(R.FP32AluMs)
			&& FMath::IsFinite(R.FP16AluMs)
			&& FMath::IsFinite(R.FP16SpeedupRatio)
			&& FMath::IsFinite(R.FP16MaxAbsError)
			&& FMath::IsFinite(R.TotalProbeDurationMs);
	}

	static bool DeserializeResult(const FString& Text, FRHIHardwareProbeResult& OutResult)
	{
		FRHIHardwareProbeResult Parsed;
		Parsed.SchemaVersion = 0;
		bool bHasStatus = false;

		TArray<FString> Lines;
		Text.ParseIntoArrayLines(Lines, true);
		for (const FString& RawLine : Lines)
		{
			FString Key, Value;
			if (!RawLine.Split(TEXT("="), &Key, &Value))
			{
				continue;
			}
			Key.TrimStartAndEndInline();
			Value.TrimStartAndEndInline();

			if (Key == TEXT("SchemaVersion")) { Parsed.SchemaVersion = static_cast<uint32>(FCString::Atoi(*Value)); }
			else if (Key == TEXT("Status"))
			{
				if (!ParseStatus(Value, Parsed.Status))
				{
					return false;
				}
				bHasStatus = true;
			}
			else if (Key == TEXT("Fingerprint")) { Parsed.Fingerprint = Value; }
			else if (Key == TEXT("NumCores")) { Parsed.NumCores = FCString::Atoi(*Value); }
			else if (Key == TEXT("AsyncComputeBeneficial")) { Parsed.bAsyncComputeBeneficial = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("ParallelRecordingBeneficial")) { Parsed.bParallelRecordingBeneficial = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("FP16RealTypesVerified")) { Parsed.bFP16RealTypesVerified = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("HostImageCopyVerified")) { Parsed.bHostImageCopyVerified = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("AsyncProbeExecuted")) { Parsed.bAsyncProbeExecuted = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("AsyncSerialMs")) { Parsed.AsyncSerialMs = FCString::Atof(*Value); }
			else if (Key == TEXT("AsyncConcurrentMs")) { Parsed.AsyncConcurrentMs = FCString::Atof(*Value); }
			else if (Key == TEXT("AsyncOverlapSpeedupPct")) { Parsed.AsyncOverlapSpeedupPct = FCString::Atof(*Value); }
			else if (Key == TEXT("ParallelProbeExecuted")) { Parsed.bParallelProbeExecuted = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("SingleThreadRecordMs")) { Parsed.SingleThreadRecordMs = FCString::Atof(*Value); }
			else if (Key == TEXT("ParallelRecordMs")) { Parsed.ParallelRecordMs = FCString::Atof(*Value); }
			else if (Key == TEXT("ParallelRecordSpeedup")) { Parsed.ParallelRecordSpeedup = FCString::Atof(*Value); }
			else if (Key == TEXT("FP16ProbeExecuted")) { Parsed.bFP16ProbeExecuted = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("FP16Finite")) { Parsed.bFP16Finite = (FCString::Atoi(*Value) != 0); }
			else if (Key == TEXT("FP32AluMs")) { Parsed.FP32AluMs = FCString::Atof(*Value); }
			else if (Key == TEXT("FP16AluMs")) { Parsed.FP16AluMs = FCString::Atof(*Value); }
			else if (Key == TEXT("FP16SpeedupRatio")) { Parsed.FP16SpeedupRatio = FCString::Atof(*Value); }
			else if (Key == TEXT("FP16MaxAbsError")) { Parsed.FP16MaxAbsError = FCString::Atof(*Value); }
			else if (Key == TEXT("TotalProbeDurationMs")) { Parsed.TotalProbeDurationMs = FCString::Atof(*Value); }
		}

		// Migrate SchemaVersion 2 records conservatively so previously recorded FailedDriverCrash
		// records and unfinished InProgress sentinels are NEVER forgotten across upgrades.
		const bool bSupportedSchema = (Parsed.SchemaVersion == FRHIHardwareProbeResult::CurrentSchemaVersion)
			|| (Parsed.SchemaVersion == 2u);
		if (!bHasStatus
			|| !bSupportedSchema
			|| Parsed.Fingerprint.IsEmpty()
			|| !AreMeasurementsFinite(Parsed))
		{
			return false;
		}
		if (Parsed.SchemaVersion < FRHIHardwareProbeResult::CurrentSchemaVersion)
		{
			Parsed.SchemaVersion = FRHIHardwareProbeResult::CurrentSchemaVersion;
			Parsed.bHostImageCopyVerified = false;
		}

		// Reject records with Status=NotRun on disk as invalid cache hits so they trigger normal probing
		if (Parsed.Status == ERHIHardwareProbeStatus::NotRun)
		{
			return false;
		}

		OutResult = MoveTemp(Parsed);
		return true;
	}

	/**
	 * Truly atomic, crash-durable file persistence:
	 *  - Ensures parent directory exists (checked).
	 *  - Writes UTF-8 payload to a PID-unique temporary file in the same directory.
	 *  - Flushes & fsyncs the temp file before atomically replacing TargetPath via POSIX rename()
	 *    (or MoveFileExW MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH on Windows), avoiding
	 *    UE's generic FileManagerGeneric::Move delete-before-move crash window.
	 */
	static bool WriteAtomicallyDurable(const FString& TargetPath, const FString& Content)
	{
		const FString Dir = FPaths::GetPath(TargetPath);
		if (!Dir.IsEmpty())
		{
			if (!IFileManager::Get().MakeDirectory(*Dir, true) && !IFileManager::Get().DirectoryExists(*Dir))
			{
				return false;
			}
		}

		const FString NativeTargetPath = ResolveNativeWritablePath(TargetPath);
		const FString NativeTempPath = FString::Printf(TEXT("%s.%u.tmp"), *NativeTargetPath, FPlatformProcess::GetCurrentProcessId());
		const FString NativeDir = FPaths::GetPath(NativeTargetPath);
		FTCHARToUTF8 Utf8(*Content);
		const char* DataPtr = Utf8.Get();
		const size_t DataLen = static_cast<size_t>(Utf8.Length());

#if PLATFORM_APPLE || PLATFORM_ANDROID || PLATFORM_UNIX
		FTCHARToUTF8 TempPathUtf8(*NativeTempPath);
		FTCHARToUTF8 TargetPathUtf8(*NativeTargetPath);

		const int Fd = ::open(TempPathUtf8.Get(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (Fd < 0)
		{
			return false;
		}

		size_t Written = 0;
		bool bWriteOk = true;
		while (Written < DataLen)
		{
			const ssize_t Rc = ::write(Fd, DataPtr + Written, DataLen - Written);
			if (Rc < 0)
			{
				if (errno == EINTR)
				{
					continue;
				}
				bWriteOk = false;
				break;
			}
			Written += static_cast<size_t>(Rc);
		}

		if (bWriteOk && ::fsync(Fd) != 0)
		{
			bWriteOk = false;
		}

		if (::close(Fd) != 0)
		{
			bWriteOk = false;
		}

		if (!bWriteOk)
		{
			::unlink(TempPathUtf8.Get());
			return false;
		}

		if (::rename(TempPathUtf8.Get(), TargetPathUtf8.Get()) != 0)
		{
			::unlink(TempPathUtf8.Get());
			return false;
		}

		// Best-effort parent directory fsync so the directory entry survives sudden watchdog reboot
		if (!NativeDir.IsEmpty())
		{
			FTCHARToUTF8 DirUtf8(*NativeDir);
			const int DirFd = ::open(DirUtf8.Get(), O_RDONLY);
			if (DirFd >= 0)
			{
				(void)::fsync(DirFd);
				::close(DirFd);
			}
		}
		return true;
#elif PLATFORM_WINDOWS
		HANDLE FileHandle = ::CreateFileW(*NativeTempPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (FileHandle == INVALID_HANDLE_VALUE)
		{
			return false;
		}

		DWORD BytesWritten = 0;
		const BOOL bOk = (DataLen == 0) || ::WriteFile(FileHandle, DataPtr, static_cast<DWORD>(DataLen), &BytesWritten, nullptr);
		const BOOL bFlushed = bOk && (BytesWritten == static_cast<DWORD>(DataLen)) && ::FlushFileBuffers(FileHandle);
		::CloseHandle(FileHandle);

		if (!bFlushed)
		{
			::DeleteFileW(*NativeTempPath);
			return false;
		}

		if (!::MoveFileExW(*NativeTempPath, *NativeTargetPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			::DeleteFileW(*NativeTempPath);
			return false;
		}
		return true;
#else
		const FString TempPath = FString::Printf(TEXT("%s.%u.tmp"), *TargetPath, FPlatformProcess::GetCurrentProcessId());
		if (!FFileHelper::SaveStringToFile(Content, *TempPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			return false;
		}
		if (!IFileManager::Get().Move(*TargetPath, *TempPath, /*bReplace=*/true, /*bEvenIfReadOnly=*/true, /*bAttributes=*/false, /*bDoNotRetryOrError=*/true))
		{
			IFileManager::Get().Delete(*TempPath, false, true, true);
			return false;
		}
		return true;
#endif
	}

	static void DeleteFileBestEffort(const FString& Path)
	{
		if (Path.IsEmpty())
		{
			return;
		}
#if PLATFORM_APPLE || PLATFORM_ANDROID || PLATFORM_UNIX
		const FString NativePath = ResolveNativeWritablePath(Path);
		FTCHARToUTF8 PathUtf8(*NativePath);
		::unlink(PathUtf8.Get());
#else
		IFileManager::Get().Delete(*Path, /*bRequireExists=*/false, /*bEvenIfReadOnly=*/true, /*bQuiet=*/true);
#endif
	}
} // namespace

FString FRHIHardwareProbeCache::BuildCanonicalFingerprint(
	const TCHAR* RhiName,
	const FString& AdapterName,
	uint32 VendorId,
	uint32 DeviceId,
	const FString& DriverVersion,
	const FString& OSVersion,
	int32 ShaderPlatform,
	int32 NumCores)
{
	return FString::Printf(
		TEXT("%s|SP%d|V%04X|D%04X|%s|%s|%s|%d"),
		*EscapeToken(StripValidationSuffix(RhiName)),
		ShaderPlatform,
		VendorId,
		DeviceId,
		*EscapeToken(AdapterName),
		*EscapeToken(DriverVersion),
		*EscapeToken(OSVersion),
		NumCores);
}

FString FRHIHardwareProbeCache::BuildFingerprint(
	const TCHAR* RhiName,
	const FString& AdapterName,
	const FString& DriverOrOSVersion,
	const TCHAR* ShaderPlatformName,
	int32 NumCores)
{
	return FString::Printf(
		TEXT("%s|%s|%s|%s|%d"),
		*EscapeToken(StripValidationSuffix(RhiName)),
		*EscapeToken(ShaderPlatformName ? FString(ShaderPlatformName) : FString()),
		*EscapeToken(AdapterName),
		*EscapeToken(DriverOrOSVersion),
		NumCores);
}

FString FRHIHardwareProbeCache::GetCacheFilePathForFingerprint(const FString& Fingerprint)
{
	const uint32 Hash = FCrc::StrCrc32(*Fingerprint);
	return FPaths::Combine(
		GetDefaultCacheDirectory(),
		FString::Printf(TEXT("HardwareProbeCache_%08X.ini"), Hash));
}

FRHIHardwareProbeThresholds FRHIHardwareProbeCache::ReadThresholds()
{
	FRHIHardwareProbeThresholds T;
	T.MinAsyncOverlapSpeedupPct = FMath::Clamp(CVarHardwareProbeMinAsyncOverlapPct.GetValueOnAnyThread(), 0.0f, 50.0f);
	T.MinParallelRecordSpeedup = FMath::Clamp(CVarHardwareProbeMinParallelSpeedup.GetValueOnAnyThread(), 1.0f, 4.0f);
	T.MinCoresForParallelRecord = FMath::Max(2, CVarHardwareProbeMinCoresForParallel.GetValueOnAnyThread());
	T.MaxFP16AbsError = FMath::Clamp(CVarHardwareProbeMaxFP16AbsError.GetValueOnAnyThread(), 1e-4f, 1.0f);
	return T;
}

bool FRHIHardwareProbeCache::ShouldAutoProbeEarly()
{
	if (!FApp::CanEverRender() || GUsingNullRHI)
	{
		return false;
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("NoHardwareProbe")))
	{
		return false;
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("RunHardwareProbe")))
	{
		return true;
	}
	if (CVarHardwareProbeEnable.GetValueOnAnyThread() == 0)
	{
		return false;
	}
	if (IsRunningCommandlet() || IsRunningDedicatedServer())
	{
		return false;
	}
#if WITH_EDITOR
	if (CVarHardwareProbeEnableInEditor.GetValueOnAnyThread() == 0)
	{
		return false;
	}
#endif
	return true;
}

void FRHIHardwareProbeCache::EvaluatePolicy(FRHIHardwareProbeResult& InOutResult, const FRHIHardwareProbeThresholds& Thresholds)
{
	InOutResult.bAsyncComputeBeneficial = false;
	InOutResult.bParallelRecordingBeneficial = false;
	InOutResult.bFP16RealTypesVerified = false;

	if (InOutResult.Status != ERHIHardwareProbeStatus::Passed || !AreMeasurementsFinite(InOutResult))
	{
		return;
	}

	if (InOutResult.bAsyncProbeExecuted && InOutResult.AsyncSerialMs > 0.0f && InOutResult.AsyncConcurrentMs > 0.0f)
	{
		InOutResult.AsyncOverlapSpeedupPct = (1.0f - (InOutResult.AsyncConcurrentMs / InOutResult.AsyncSerialMs)) * 100.0f;
		InOutResult.bAsyncComputeBeneficial = (InOutResult.AsyncOverlapSpeedupPct >= Thresholds.MinAsyncOverlapSpeedupPct);
	}

	if (InOutResult.bParallelProbeExecuted && InOutResult.SingleThreadRecordMs > 0.0f && InOutResult.ParallelRecordMs > 0.0f)
	{
		InOutResult.ParallelRecordSpeedup = InOutResult.SingleThreadRecordMs / InOutResult.ParallelRecordMs;
		InOutResult.bParallelRecordingBeneficial =
			(InOutResult.NumCores >= Thresholds.MinCoresForParallelRecord)
			&& (InOutResult.ParallelRecordSpeedup >= Thresholds.MinParallelRecordSpeedup);
	}

	if (InOutResult.bFP16ProbeExecuted && InOutResult.FP32AluMs > 0.0f && InOutResult.FP16AluMs > 0.0f)
	{
		InOutResult.FP16SpeedupRatio = InOutResult.FP32AluMs / InOutResult.FP16AluMs;
		InOutResult.bFP16RealTypesVerified =
			InOutResult.bFP16Finite
			&& (InOutResult.FP16MaxAbsError <= Thresholds.MaxFP16AbsError);
	}
}

bool FRHIHardwareProbeCache::LoadForFingerprint(
	const FString& Fingerprint,
	FRHIHardwareProbeResult& OutResult,
	const FString& OverrideFilePath)
{
	OutResult = FRHIHardwareProbeResult();
	if (Fingerprint.IsEmpty())
	{
		return false;
	}

	const FString CachePath = ResolveCachePath(Fingerprint, OverrideFilePath);
	const FString SentinelKey = MakeSentinelKey(CachePath, Fingerprint);

	// Never mistake this process's own currently armed sentinel for a previous-launch crash.
	// Scoped strictly by (CachePath | Fingerprint) so override-file tests never disturb the live watchdog.
	{
		FScopeLock Lock(&GActiveProbeResultCS);
		if (GActiveProcessSentinelKeys.Contains(SentinelKey))
		{
			return false;
		}
	}

	FString FileText;
	if (!FFileHelper::LoadFileToString(FileText, *CachePath))
	{
		return false;
	}

	FRHIHardwareProbeResult Parsed;
	if (!DeserializeResult(FileText, Parsed))
	{
		return false;
	}

	if (Parsed.Fingerprint != Fingerprint)
	{
		return false;
	}

	// Crash-watchdog recovery: if a PREVIOUS launch crashed/hung the GPU driver before CommitResult()
	// or EndDeviceInitSentinel(), permanently demote this exact fingerprint to FailedDriverCrash so we never boot-loop.
	if (Parsed.Status == ERHIHardwareProbeStatus::InProgress)
	{
		Parsed.Status = ERHIHardwareProbeStatus::FailedDriverCrash;
		Parsed.bAsyncComputeBeneficial = false;
		Parsed.bParallelRecordingBeneficial = false;
		Parsed.bFP16RealTypesVerified = false;
		Parsed.bHostImageCopyVerified = false;
		if (!WriteAtomicallyDurable(CachePath, SerializeResult(Parsed)))
		{
			UE_LOG(LogRHIHardwareProbeCache, Warning,
				TEXT("HardwareProbeCache: Failed to persist recovered FailedDriverCrash status to [%s]; keeping probe-gated features disabled for this session."),
				*CachePath);
		}
		else
		{
			UE_LOG(LogRHIHardwareProbeCache, Warning,
				TEXT("HardwareProbeCache: Detected incomplete previous-launch probe for [%s]; marking FailedDriverCrash and disabling probe-gated features."),
				*Fingerprint);
		}
	}
	else if (Parsed.Status == ERHIHardwareProbeStatus::Passed)
	{
		// Always recompute verdicts from raw telemetry against current CVar thresholds
		EvaluatePolicy(Parsed, ReadThresholds());
	}
	else
	{
		Parsed.bAsyncComputeBeneficial = false;
		Parsed.bParallelRecordingBeneficial = false;
		Parsed.bFP16RealTypesVerified = false;
		Parsed.bHostImageCopyVerified = false;
	}

	OutResult = MoveTemp(Parsed);
	return true;
}

bool FRHIHardwareProbeCache::BeginDeviceInitSentinel(const FString& Fingerprint, const FString& OverrideFilePath)
{
	if (Fingerprint.IsEmpty())
	{
		return false;
	}

	FRHIHardwareProbeResult Sentinel;
	Sentinel.Status = ERHIHardwareProbeStatus::InProgress;
	Sentinel.Fingerprint = Fingerprint;

	const FString CachePath = ResolveCachePath(Fingerprint, OverrideFilePath);
	if (!WriteAtomicallyDurable(CachePath, SerializeResult(Sentinel)))
	{
		UE_LOG(LogRHIHardwareProbeCache, Warning,
			TEXT("HardwareProbeCache: Failed to arm device-init watchdog sentinel at [%s]; failing closed."),
			*CachePath);
		return false;
	}

	FScopeLock Lock(&GActiveProbeResultCS);
	GActiveProcessSentinelKeys.Add(MakeSentinelKey(CachePath, Fingerprint));
	return true;
}

void FRHIHardwareProbeCache::EndDeviceInitSentinel(const FString& Fingerprint, const FString& OverrideFilePath)
{
	ClearInProgressSentinel(Fingerprint, OverrideFilePath);
}

bool FRHIHardwareProbeCache::ClearInProgressSentinel(const FString& Fingerprint, const FString& OverrideFilePath)
{
	if (Fingerprint.IsEmpty())
	{
		return false;
	}

	const FString CachePath = ResolveCachePath(Fingerprint, OverrideFilePath);
	{
		FScopeLock Lock(&GActiveProbeResultCS);
		GActiveProcessSentinelKeys.Remove(MakeSentinelKey(CachePath, Fingerprint));
	}

	// Verify the on-disk file is still our InProgress sentinel before removing it so we never clobber a newer valid cache.
	FString FileText;
	FRHIHardwareProbeResult Existing;
	if (FFileHelper::LoadFileToString(FileText, *CachePath)
		&& DeserializeResult(FileText, Existing)
		&& Existing.Fingerprint == Fingerprint
		&& Existing.Status == ERHIHardwareProbeStatus::InProgress)
	{
		DeleteFileBestEffort(CachePath);
		FString VerifyText;
		FRHIHardwareProbeResult VerifyExisting;
		if (FFileHelper::LoadFileToString(VerifyText, *CachePath)
			&& DeserializeResult(VerifyText, VerifyExisting)
			&& VerifyExisting.Fingerprint == Fingerprint
			&& VerifyExisting.Status == ERHIHardwareProbeStatus::InProgress)
		{
			return false;
		}
	}
	return true;
}

bool FRHIHardwareProbeCache::BeginProbe(const FString& Fingerprint, const FString& OverrideFilePath)
{
	if (Fingerprint.IsEmpty())
	{
		return false;
	}

	FRHIHardwareProbeResult Sentinel;
	Sentinel.Status = ERHIHardwareProbeStatus::InProgress;
	Sentinel.Fingerprint = Fingerprint;

	const FString CachePath = ResolveCachePath(Fingerprint, OverrideFilePath);
	if (!WriteAtomicallyDurable(CachePath, SerializeResult(Sentinel)))
	{
		UE_LOG(LogRHIHardwareProbeCache, Warning,
			TEXT("HardwareProbeCache: Failed to arm GPU probe watchdog sentinel at [%s]; skipping probe (fail-closed)."),
			*CachePath);
		return false;
	}

	FScopeLock Lock(&GActiveProbeResultCS);
	GActiveProcessSentinelKeys.Add(MakeSentinelKey(CachePath, Fingerprint));
	return true;
}

bool FRHIHardwareProbeCache::CommitResult(const FRHIHardwareProbeResult& Result, const FString& OverrideFilePath)
{
	if (Result.Fingerprint.IsEmpty())
	{
		return false;
	}

	const FString CachePath = ResolveCachePath(Result.Fingerprint, OverrideFilePath);
	const bool bSaved = WriteAtomicallyDurable(CachePath, SerializeResult(Result));

	{
		FScopeLock Lock(&GActiveProbeResultCS);
		// Only remove the live sentinel key when persistence actually succeeded (if saving failed,
		// any on-disk InProgress sentinel remains owned by this live process until explicit cleanup).
		if (bSaved)
		{
			GActiveProcessSentinelKeys.Remove(MakeSentinelKey(CachePath, Result.Fingerprint));
			// Never pollute the live process's active session result when writing to an explicit override file (e.g. unit tests).
			if (OverrideFilePath.IsEmpty())
			{
				GActiveProbeResult = Result;
			}
		}
	}

	if (!bSaved)
	{
		UE_LOG(LogRHIHardwareProbeCache, Warning,
			TEXT("HardwareProbeCache: Failed to persist completed probe result to [%s]; keeping session conservative."),
			*CachePath);
	}
	return bSaved;
}

void FRHIHardwareProbeCache::ResetCache(const FString& OverrideFilePath)
{
	if (!OverrideFilePath.IsEmpty())
	{
		DeleteFileBestEffort(OverrideFilePath);
		FScopeLock Lock(&GActiveProbeResultCS);
		const FString Prefix = ResolveNativeWritablePath(OverrideFilePath) + TEXT("|");
		for (auto It = GActiveProcessSentinelKeys.CreateIterator(); It; ++It)
		{
			if (It->StartsWith(Prefix))
			{
				It.RemoveCurrent();
			}
		}
		return;
	}

	const FString ConfigDir = GetDefaultCacheDirectory();
	TArray<FString> CacheFiles;
	IFileManager::Get().FindFiles(CacheFiles, *FPaths::Combine(ConfigDir, TEXT("HardwareProbeCache*.ini")), true, false);
	TSet<FString> DeletedNativePaths;
	for (const FString& FileName : CacheFiles)
	{
		const FString FullPath = FPaths::Combine(ConfigDir, FileName);
		DeletedNativePaths.Add(ResolveNativeWritablePath(FullPath));
		DeleteFileBestEffort(FullPath);
	}

	// Only clear sentinel keys belonging to default HardwareProbeCache*.ini files directly inside ConfigDir
	// (never clearing live override-file sentinels stored in subdirectories beneath ConfigDir).
	FString NativeConfigDirPrefix = ResolveNativeWritablePath(ConfigDir);
	if (!NativeConfigDirPrefix.EndsWith(TEXT("/")))
	{
		NativeConfigDirPrefix += TEXT("/");
	}

	FScopeLock Lock(&GActiveProbeResultCS);
	GActiveProbeResult = FRHIHardwareProbeResult();
	for (auto It = GActiveProcessSentinelKeys.CreateIterator(); It; ++It)
	{
		FString KeyPath;
		FString KeyFingerprint;
		if (It->Split(TEXT("|"), &KeyPath, &KeyFingerprint))
		{
			const bool bWasDeletedFile = DeletedNativePaths.Contains(KeyPath);
			bool bIsDirectDefaultCacheFile = false;
			if (!bWasDeletedFile && KeyPath.StartsWith(NativeConfigDirPrefix))
			{
				const FString Rel = KeyPath.Mid(NativeConfigDirPrefix.Len());
				bIsDirectDefaultCacheFile = !Rel.Contains(TEXT("/"))
					&& Rel.StartsWith(TEXT("HardwareProbeCache"))
					&& Rel.EndsWith(TEXT(".ini"));
			}
			if (bWasDeletedFile || bIsDirectDefaultCacheFile)
			{
				It.RemoveCurrent();
			}
		}
	}
	GHostImageCopyDeviceVerified = false;
}

FRHIHardwareProbeCache::FScopedTestIsolation::FScopedTestIsolation(const FString& InIsolatedCacheDir)
{
	FScopeLock Lock(&GActiveProbeResultCS);
	SavedActiveResult = GActiveProbeResult;
	SavedCanonicalFingerprint = GCanonicalFingerprint;
	SavedCacheDirOverride = GCacheDirectoryOverride;
	SavedSentinelKeys = GActiveProcessSentinelKeys;
	bSavedHostImageCopyVerified = GHostImageCopyDeviceVerified;

	GCacheDirectoryOverride = InIsolatedCacheDir;
	GActiveProbeResult = FRHIHardwareProbeResult();
	GCanonicalFingerprint.Reset();
	GActiveProcessSentinelKeys.Reset();
	GHostImageCopyDeviceVerified = false;
}

FRHIHardwareProbeCache::FScopedTestIsolation::~FScopedTestIsolation()
{
	FScopeLock Lock(&GActiveProbeResultCS);
	GActiveProbeResult = MoveTemp(SavedActiveResult);
	GCanonicalFingerprint = MoveTemp(SavedCanonicalFingerprint);
	GCacheDirectoryOverride = MoveTemp(SavedCacheDirOverride);
	GActiveProcessSentinelKeys = MoveTemp(SavedSentinelKeys);
	GHostImageCopyDeviceVerified = bSavedHostImageCopyVerified;
}

void FRHIHardwareProbeCache::SetCanonicalFingerprint(const FString& Fingerprint)
{
	FScopeLock Lock(&GActiveProbeResultCS);
	if (GCanonicalFingerprint != Fingerprint)
	{
		GCanonicalFingerprint = Fingerprint;
		GActiveProbeResult = FRHIHardwareProbeResult();
		GHostImageCopyDeviceVerified = false;
	}
}

FString FRHIHardwareProbeCache::GetCanonicalFingerprint()
{
	FScopeLock Lock(&GActiveProbeResultCS);
	return GCanonicalFingerprint;
}

void FRHIHardwareProbeCache::SetActiveSessionResult(const FRHIHardwareProbeResult& Result)
{
	FScopeLock Lock(&GActiveProbeResultCS);
	GActiveProbeResult = Result;
}

FRHIHardwareProbeResult FRHIHardwareProbeCache::GetActiveSessionResult()
{
	FScopeLock Lock(&GActiveProbeResultCS);
	return GActiveProbeResult;
}

void FRHIHardwareProbeCache::SetHostImageCopyDeviceVerified(bool bVerified)
{
	FScopeLock Lock(&GActiveProbeResultCS);
	GHostImageCopyDeviceVerified = bVerified;
}

bool FRHIHardwareProbeCache::IsHostImageCopyDeviceVerified()
{
	FScopeLock Lock(&GActiveProbeResultCS);
	return GHostImageCopyDeviceVerified;
}

const TCHAR* FRHIHardwareProbeCache::LexToString(ERHIHardwareProbeStatus Status)
{
	switch (Status)
	{
	case ERHIHardwareProbeStatus::InProgress:        return TEXT("InProgress");
	case ERHIHardwareProbeStatus::Passed:            return TEXT("Passed");
	case ERHIHardwareProbeStatus::FailedDriverCrash: return TEXT("FailedDriverCrash");
	case ERHIHardwareProbeStatus::Unsupported:       return TEXT("Unsupported");
	case ERHIHardwareProbeStatus::NotRun:
	default:                                         return TEXT("NotRun");
	}
}
