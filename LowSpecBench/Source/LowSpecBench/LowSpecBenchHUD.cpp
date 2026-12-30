// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LowSpecBenchHUD.h"
#include "Engine/Canvas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/GameInstance.h"
#include "UnrealEmbedModule.h"
#include "UnrealEmbedSubsystem.h"
#include "DeviceProfiles/DeviceProfileManager.h"
#include "DeviceProfiles/DeviceProfile.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "RHI.h"
#include "UObject/UObjectArray.h"
#if PLATFORM_ANDROID
#include <android/log.h>
#endif

void ALowSpecBenchHUD::BeginPlay()
{
	Super::BeginPlay();

	if (FUnrealEmbedBridge::IsEmbeddedMode())
	{
		bShowDebugOverlay = false;
	}

	if (UGameInstance* GI = GetGameInstance())
	{
		if (UUnrealEmbedSubsystem* EmbedSub = GI->GetSubsystem<UUnrealEmbedSubsystem>())
		{
			EmbedSub->OnHostMessage.AddDynamic(this, &ALowSpecBenchHUD::HandleEmbedHostMessage);
			EmbedSub->FlushPendingHostMessages();
		}
	}
}

void ALowSpecBenchHUD::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UGameInstance* GI = GetGameInstance())
	{
		if (UUnrealEmbedSubsystem* EmbedSub = GI->GetSubsystem<UUnrealEmbedSubsystem>())
		{
			EmbedSub->OnHostMessage.RemoveDynamic(this, &ALowSpecBenchHUD::HandleEmbedHostMessage);
		}
	}
	Super::EndPlay(EndPlayReason);
}

void ALowSpecBenchHUD::HandleEmbedHostMessage(const FString& Target, const FString& Method, const FString& Payload)
{
	if (Target.Equals(TEXT("LowSpecBench"), ESearchCase::IgnoreCase)
		&& Method.Equals(TEXT("setHudVisible"), ESearchCase::IgnoreCase))
	{
		bShowDebugOverlay = Payload.Equals(TEXT("true"), ESearchCase::IgnoreCase) || Payload.Equals(TEXT("1"));
	}
}

void ALowSpecBenchHUD::DrawHUD()
{
	Super::DrawHUD();

	const double Now = FPlatformTime::Seconds();
	const float FrameMs = FMath::Max(0.01f, RenderDelta * 1000.0f);
	if (WindowStartTime <= 0.0)
	{
		WindowStartTime = Now;
		LastLogTime = Now;
		LastEmbedTelemetryTime = Now;
	}

	WindowFrames++;
	TotalFrames += 1.0f;
	WindowMinMs = FMath::Min(WindowMinMs, FrameMs);
	WindowMaxMs = FMath::Max(WindowMaxMs, FrameMs);

	const double WindowDuration = Now - WindowStartTime;
	if (WindowDuration >= 0.5)
	{
		WindowAvgMs = static_cast<float>((WindowDuration * 1000.0) / FMath::Max(1, WindowFrames));
		SmoothedFPS = 1000.0f / FMath::Max(0.01f, WindowAvgMs);
		WindowStartTime = Now;
		WindowFrames = 0;
	}

	// Refresh memory stats every 0.5s rather than walking allocator free lists on every frame.
	if (LastMemSampleTime < 0.0 || (Now - LastMemSampleTime) >= 0.5)
	{
		LastMemSampleTime = Now;
		const FPlatformMemoryStats MemStats = FPlatformMemory::GetStats();
		CachedUsedMB = static_cast<double>(MemStats.UsedPhysical) / (1024.0 * 1024.0);
		CachedFreeMB = static_cast<double>(MemStats.AvailablePhysical) / (1024.0 * 1024.0);
		CachedTotalMB = static_cast<double>(MemStats.TotalPhysical) / (1024.0 * 1024.0);
	}
	const double UsedMB = CachedUsedMB;
	const double FreeMB = CachedFreeMB;
	const double TotalMB = CachedTotalMB;
	const double TexPoolMB = static_cast<double>(GTexturePoolSize) / (1024.0 * 1024.0);
	const int32 NumUObjects = GUObjectArray.GetObjectArrayNum();

	UDeviceProfile* ActiveProfile = UDeviceProfileManager::Get().GetActiveProfile();
	const FString ProfileName = ActiveProfile ? ActiveProfile->GetName() : TEXT("Unknown");
	const FString RHIName = FApp::GetGraphicsRHI();
	const FString GPUName = GRHIAdapterName;

	static const auto CVarMCSF = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.MobileContentScaleFactor"));
	const float ScaleFactor = CVarMCSF ? CVarMCSF->GetValueOnGameThread() : 1.0f;

	static const auto CVarMobileHDR = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.MobileHDR"));
	const int32 MobileHDR = CVarMobileHDR ? CVarMobileHDR->GetValueOnGameThread() : -1;

	static const auto CVarTonemapSubpass = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.Mobile.TonemapSubpass"));
	const int32 TonemapSubpass = CVarTonemapSubpass ? CVarTonemapSubpass->GetValueOnGameThread() : -1;

	static const auto CVarShadowQuality = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.ShadowQuality"));
	const int32 ShadowQuality = CVarShadowQuality ? CVarShadowQuality->GetValueOnGameThread() : -1;

	const int32 ResX = Canvas ? Canvas->SizeX : 0;
	const int32 ResY = Canvas ? Canvas->SizeY : 0;

	if ((Now - LastLogTime) >= 2.0)
	{
		LastLogTime = Now;
		const FString TelemetryLine = FString::Printf(
			TEXT("UE_LOWSPEC_BENCH: Frame=%.0f FPS=%.1f AvgMs=%.2f MinMs=%.2f MaxMs=%.2f Profile=%s RHI=%s GPU=%s Res=%dx%d Scale=%.2f HDR=%d Subpass=%d ShadowQ=%d UsedMB=%.1f FreeMB=%.1f TotalMB=%.1f TexPoolMB=%.1f UObjects=%d\n"),
			TotalFrames,
			SmoothedFPS,
			WindowAvgMs,
			WindowMinMs,
			WindowMaxMs,
			*ProfileName,
			*RHIName,
			*GPUName,
			ResX,
			ResY,
			ScaleFactor,
			MobileHDR,
			TonemapSubpass,
			ShadowQuality,
			UsedMB,
			FreeMB,
			TotalMB,
			TexPoolMB,
			NumUObjects);

		// Emits directly to Android logcat even in Shipping builds
#if PLATFORM_ANDROID
		__android_log_print(ANDROID_LOG_INFO, "UE_LOWSPEC_BENCH", "%s", TCHAR_TO_UTF8(*TelemetryLine));
#else
		FPlatformMisc::LowLevelOutputDebugString(*TelemetryLine);
#endif
		UE_LOG(LogTemp, Warning, TEXT("%s"), *TelemetryLine);

		WindowMinMs = 999.0f;
		WindowMaxMs = 0.0f;
	}

	if (FUnrealEmbedBridge::IsEmbeddedMode() && (Now - LastEmbedTelemetryTime) >= 1.0)
	{
		LastEmbedTelemetryTime = Now;
		const FString TelemetryJson = FString::Printf(
			TEXT("{\"fps\":%s,\"avgMs\":%s,\"usedMB\":%s,\"freeMB\":%s,\"totalMB\":%s,\"resX\":%d,\"resY\":%d,\"rhi\":\"%s\",\"gpu\":\"%s\",\"uObjects\":%d}"),
			*FUnrealEmbedBridge::FormatJsonNumber(SmoothedFPS, 1),
			*FUnrealEmbedBridge::FormatJsonNumber(WindowAvgMs, 2),
			*FUnrealEmbedBridge::FormatJsonNumber(UsedMB, 1),
			*FUnrealEmbedBridge::FormatJsonNumber(FreeMB, 1),
			*FUnrealEmbedBridge::FormatJsonNumber(TotalMB, 1),
			ResX,
			ResY,
			*FUnrealEmbedBridge::EscapeJsonString(RHIName),
			*FUnrealEmbedBridge::EscapeJsonString(GPUName),
			NumUObjects);
		FUnrealEmbedBridge::SendMessageToHost(TEXT("LowSpecBench"), TEXT("telemetry"), TelemetryJson);
	}

	if (Canvas && bShowDebugOverlay)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		const float Scale = 1.6f;
		DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.65f), 20.0f, 20.0f, FMath::Max(760.0f, Canvas->SizeX * 0.72f), 195.0f);

		DrawText(
			TEXT("UE 5.9 Low-Spec 2021 Android Bench (Forward GLES 3.2 + Lean HDR + TrimProfile)"),
			FLinearColor(0.4f, 0.95f, 1.0f),
			34.0f, 32.0f, Font, Scale);

		DrawText(
			FString::Printf(TEXT("FPS: %.1f   |   Avg: %.2f ms   (Min: %.2f / Max: %.2f)"), SmoothedFPS, WindowAvgMs, WindowMinMs, WindowMaxMs),
			FLinearColor(0.45f, 1.0f, 0.45f),
			34.0f, 72.0f, Font, Scale);

		DrawText(
			FString::Printf(TEXT("Profile: %s   |   RHI: %s   |   GPU: %s"), *ProfileName, *RHIName, *GPUName),
			FLinearColor(1.0f, 0.95f, 0.65f),
			34.0f, 112.0f, Font, Scale);

		DrawText(
			FString::Printf(TEXT("Res: %dx%d (MCSF %.2f) | RAM: %.0f / %.0f MB (Free %.0f) | TexPool: %.0f MB | UObj: %d"),
				ResX, ResY, ScaleFactor, UsedMB, TotalMB, FreeMB, TexPoolMB, NumUObjects),
			FLinearColor::White,
			34.0f, 152.0f, Font, Scale);
	}
}
