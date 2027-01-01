// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/TextureReadbacks.h"

#include "Engine/TextureRenderTarget.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "RHICommandList.h"
#include "RHISurfaceDataConversion.h"

#include <atomic>

namespace UE::TextureReadbacks
{
	static TAutoConsoleVariable<int32> CVarMaxMemoryMB(
		TEXT("r.RenderTargetReadback.MaxMemoryMB"), 512,
		TEXT("Most memory, in MB, that render target readbacks in flight and the images they returned that are still held may take at once. A start over the limit fails."),
		ECVF_Default | ECVF_RenderThreadSafe);

	// A readback is given up on if its copy has not landed by then.
	static constexpr double MaxSeconds = 10.0;

	static std::atomic<int64> GLeasedBytes = 0;

	struct FLease
	{
		int64 Bytes;
	};

	ERawImageFormat::Type GetImageFormat(const EPixelFormat Format)
	{
		switch (Format)
		{
		case PF_B8G8R8A8: case PF_G8: case PF_R8G8: case PF_FloatRGBA: case PF_A32B32G32R32F: case PF_G16: case PF_G16R16: case PF_A16B16G16R16:
		case PF_R16F: case PF_G16R16F: case PF_R32_FLOAT: case PF_G32R32F: case PF_A2B10G10R10: case PF_R8G8B8A8: case PF_FloatRGB: case PF_FloatR11G11B10: case PF_A2R10G10B10:
			return UTextureRenderTarget::GetReadPixelsFormat(Format, /*bIsVolume=*/false);
		default:
			return ERawImageFormat::Invalid;
		}
	}

	static void CopyPitchedRows(uint8* Dest, const SIZE_T DestRowBytes, const uint8* Src, const SIZE_T SrcRowBytes, const int32 NumRows)
	{
		if (DestRowBytes == SrcRowBytes)
		{
			FMemory::Memcpy(Dest, Src, DestRowBytes * NumRows);
		}
		else
		{
			for (int32 Row = 0; Row < NumRows; ++Row)
			{
				FMemory::Memcpy(Dest + Row * DestRowBytes, Src + Row * SrcRowBytes, DestRowBytes);
			}
		}
	}

	bool ConvertRows(FImage& OutImage, const void* Data, const int32 RowPitchInPixels, const FIntPoint Size, const EPixelFormat Format, const EGammaSpace GammaSpace)
	{
		const ERawImageFormat::Type ImageFormat = GetImageFormat(Format);
		if (ImageFormat == ERawImageFormat::Invalid)
		{
			return false;
		}
		const uint32 BytesPerPixel = GPixelFormats[Format].BlockBytes;
		OutImage.Init(Size.X, Size.Y, ImageFormat, ERawImageFormat::GetFormatNeedsGammaSpace(ImageFormat) ? GammaSpace : EGammaSpace::Linear);
		if (Format == PF_B8G8R8A8 || Format == PF_FloatRGBA || Format == PF_A32B32G32R32F)
		{
			CopyPitchedRows(OutImage.RawData.GetData(), SIZE_T(Size.X) * BytesPerPixel, static_cast<const uint8*>(Data), SIZE_T(RowPitchInPixels) * BytesPerPixel, Size.Y);
			return true;
		}
		uint8* const In = const_cast<uint8*>(static_cast<const uint8*>(Data));
		const uint32 SrcPitch = RowPitchInPixels * BytesPerPixel;
		// RCM_MinMax: as GetRenderTargetImage reads it, with no normalizing.
		const FReadSurfaceDataFlags Flags(RCM_MinMax);
		if (ImageFormat == ERawImageFormat::BGRA8)
		{
			return ConvertRAWSurfaceDataToFColor(Format, Size.X, Size.Y, In, SrcPitch, reinterpret_cast<FColor*>(OutImage.RawData.GetData()), Flags);
		}
		if (ImageFormat == ERawImageFormat::RGBA32F)
		{
			return ConvertRAWSurfaceDataToFLinearColor(Format, Size.X, Size.Y, In, SrcPitch, reinterpret_cast<FLinearColor*>(OutImage.RawData.GetData()), Flags);
		}
		return false;
	}

	TSharedPtr<void, ESPMode::ThreadSafe> TryTakeLease(const int64 Bytes, const int64 MaxBytes)
	{
		int64 Leased = GLeasedBytes.load();
		do
		{
			if (Leased > 0 && Leased + Bytes > MaxBytes)
			{
				return nullptr;
			}
		}
		while (!GLeasedBytes.compare_exchange_weak(Leased, Leased + Bytes));

		return TSharedPtr<void, ESPMode::ThreadSafe>(new FLease{Bytes}, [](FLease* Lease)
		{
			GLeasedBytes -= Lease->Bytes;
			delete Lease;
		});
	}

	int64 GetLeasedBytes()
	{
		return GLeasedBytes.load();
	}
}

using namespace UE::TextureReadbacks;

TGlobalResource<FTextureReadbacks> GTextureReadbacks;

FTextureReadbacks::FTextureReadbacks()
	: FTickableObjectRenderThread(/*bRegisterImmediately=*/false, /*bInHighFrequency=*/true)
{
}

FTextureReadbacks::FEntry::FEntry(TPromise<FImageUtils::FReadbackResult>&& InPromise, TSharedPtr<void, ESPMode::ThreadSafe>&& InLease, const FIntPoint InSize, const EPixelFormat InFormat, const EGammaSpace InGammaSpace)
	: Promise(MoveTemp(InPromise)), Lease(MoveTemp(InLease)), Size(InSize), Format(InFormat), GammaSpace(InGammaSpace), StartSeconds(FPlatformTime::Seconds())
{
}

void FTextureReadbacks::Start(FRHICommandListImmediate& RHICmdList, FRHITexture* Texture, const EGammaSpace GammaSpace, const FIntRect& Rect, const ERHIAccess FinalAccess, TPromise<FImageUtils::FReadbackResult>&& Promise)
{
	if (bReleased)
	{
		Promise.SetValue(MakeError(FString(TEXT("the renderer shut down before the readback finished"))));
		return;
	}
	if (Texture == nullptr || Texture->IsMultisampled() || GetImageFormat(Texture->GetFormat()) == ERawImageFormat::Invalid || Texture->GetDesc().Dimension != ETextureDimension::Texture2D)
	{
		Promise.SetValue(MakeError(FString(TEXT("the render target has no plain 2D texture to read"))));
		return;
	}
	const FIntRect TextureRect(FIntPoint::ZeroValue, Texture->GetSizeXY());
	const FIntRect Region = Rect.IsEmpty() ? TextureRect : FIntRect(FIntPoint(FMath::Max(Rect.Min.X, 0), FMath::Max(Rect.Min.Y, 0)), FIntPoint(FMath::Min(Rect.Max.X, TextureRect.Max.X), FMath::Min(Rect.Max.Y, TextureRect.Max.Y)));
	if (Region.Width() <= 0 || Region.Height() <= 0)
	{
		Promise.SetValue(MakeError(FString(TEXT("the requested region is outside the texture"))));
		return;
	}
	// A staging copy per GPU, with rows padded to 256 bytes as the widest alignment, and the image converted from it exist at once.
	const int64 Pixels = int64(Region.Width()) * Region.Height();
	const int64 StagingRowBytes = Align<int64>(int64(Region.Width()) * GPixelFormats[Texture->GetFormat()].BlockBytes, 256);
	const int64 Bytes = int64(RHICmdList.GetGPUMask().GetNumActive()) * StagingRowBytes * Region.Height() + Pixels * ERawImageFormat::GetBytesPerPixel(GetImageFormat(Texture->GetFormat()));
	const int64 MaxBytes = int64(FMath::Max(1, CVarMaxMemoryMB.GetValueOnRenderThread())) * 1024 * 1024;
	TSharedPtr<void, ESPMode::ThreadSafe> Lease = TryTakeLease(Bytes, MaxBytes);
	if (!Lease)
	{
		Promise.SetValue(MakeError(FString::Printf(TEXT("readbacks and the images still held would take more than the %d MB allowed by r.RenderTargetReadback.MaxMemoryMB"), int32(MaxBytes >> 20))));
		return;
	}
	Pending.Emplace(MoveTemp(Promise), MoveTemp(Lease), FIntPoint(Region.Width(), Region.Height()), Texture->GetFormat(), GammaSpace);
	// EnqueueCopy transitions only its staging texture.
	RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
	Pending.Last().Readback.EnqueueCopy(RHICmdList, Texture, Region == TextureRect ? FResolveRect() : FResolveRect(Region.Min.X, Region.Min.Y, Region.Max.X, Region.Max.Y));
	RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, FinalAccess));
}

void FTextureReadbacks::InitRHI(FRHICommandListBase&)
{
	bReleased = false;
	Register();
}

void FTextureReadbacks::ReleaseRHI()
{
	bReleased = true;
	Unregister();
	// A continuation may start another readback; Start fails those, and the list is fulfilled from a copy.
	TArray<FEntry> Abandoned = MoveTemp(Pending);
	for (FEntry& Entry : Abandoned)
	{
		Entry.Promise.SetValue(MakeError(FString(TEXT("the renderer shut down before the readback finished"))));
	}
}

void FTextureReadbacks::Tick(FRHICommandListImmediate& RHICmdList, float)
{
	// A fence only signals once the RHI has been given the copy.
	RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);
	if (RHIGetInterfaceType() == ERHIInterfaceType::D3D11)
	{
		// D3D11 signals a fence only while submitting or waiting on it, and an idle renderer does neither.
		for (FEntry& Entry : Pending)
		{
			Entry.Readback.Wait(RHICmdList, FRHIGPUMask::All());
		}
	}
	const double Now = FPlatformTime::Seconds();
	for (int32 Index = Pending.Num() - 1; Index >= 0; --Index)
	{
		FEntry& Entry = Pending[Index];
		if (Entry.Readback.IsReady())
		{
			Entry.Promise.SetValue(Read(Entry));
		}
		else if (Now - Entry.StartSeconds > MaxSeconds)
		{
			Entry.Promise.SetValue(MakeError(FString(TEXT("the GPU copy did not complete in time"))));
		}
		else
		{
			continue;
		}
		Pending.RemoveAtSwap(Index);
	}
}

TStatId FTextureReadbacks::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(FTextureReadbacks, STATGROUP_Tickables);
}

bool FTextureReadbacks::IsTickable() const
{
	return !Pending.IsEmpty();
}

FImageUtils::FReadbackResult FTextureReadbacks::Read(FEntry& Entry)
{
	int32 RowPitchInPixels = 0;
	const void* const Data = Entry.Readback.Lock(RowPitchInPixels);
	FImage Image;
	const bool bConverted = Data != nullptr && RowPitchInPixels >= Entry.Size.X && ConvertRows(Image, Data, RowPitchInPixels, Entry.Size, Entry.Format, Entry.GammaSpace);
	if (Data != nullptr)
	{
		Entry.Readback.Unlock();
	}
	if (!bConverted)
	{
		return MakeError(FString(TEXT("the staging copy could not be read")));
	}
	return MakeValue(FImageUtils::FLeasedImage{MoveTemp(Image), MoveTemp(Entry.Lease)});
}
