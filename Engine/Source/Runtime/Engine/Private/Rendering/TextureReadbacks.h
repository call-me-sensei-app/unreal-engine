// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Async/Future.h"
#include "ImageUtils.h"
#include "RHIGPUReadback.h"
#include "RenderResource.h"
#include "TickableObjectRenderThread.h"

namespace UE::TextureReadbacks
{
	// What a source format is read as, as FRenderTarget would read it; Invalid when there is no conversion.
	ERawImageFormat::Type GetImageFormat(EPixelFormat Format);

	// Fills OutImage from staging rows RowPitchInPixels apart; false when Format has no conversion.
	bool ConvertRows(FImage& OutImage, const void* Data, int32 RowPitchInPixels, FIntPoint Size, EPixelFormat Format, EGammaSpace GammaSpace);

	// Takes Bytes of the share readbacks and the images they return may hold, until the lease is destroyed. Null when that would
	// exceed MaxBytes, unless nothing is held: one over the limit by itself still runs.
	TSharedPtr<void, ESPMode::ThreadSafe> TryTakeLease(int64 Bytes, int64 MaxBytes);

	int64 GetLeasedBytes();
}

// Copies textures to staging buffers and fulfills their promises once the GPU copy has landed. Everything here is on the rendering
// thread. The heartbeat ticks it, so readbacks finish even when the game thread is stuck.
class FTextureReadbacks : public FRenderResource, public FTickableObjectRenderThread
{
public:
	FTextureReadbacks();

	// Reads Rect of Texture (all of it when empty) and leaves the texture in FinalAccess.
	void Start(FRHICommandListImmediate& RHICmdList, FRHITexture* Texture, EGammaSpace GammaSpace, const FIntRect& Rect, ERHIAccess FinalAccess, TPromise<FImageUtils::FReadbackResult>&& Promise);

	virtual void InitRHI(FRHICommandListBase&) override;
	virtual void ReleaseRHI() override;
	virtual void Tick(FRHICommandListImmediate& RHICmdList, float) override;
	virtual TStatId GetStatId() const override;
	virtual bool IsTickable() const override;

private:
	struct FEntry
	{
		FEntry(TPromise<FImageUtils::FReadbackResult>&& InPromise, TSharedPtr<void, ESPMode::ThreadSafe>&& InLease, FIntPoint InSize, EPixelFormat InFormat, EGammaSpace InGammaSpace);

		FRHIGPUTextureReadback Readback{TEXT("TextureReadback")};
		TPromise<FImageUtils::FReadbackResult> Promise;
		TSharedPtr<void, ESPMode::ThreadSafe> Lease;
		FIntPoint Size;
		EPixelFormat Format;
		EGammaSpace GammaSpace;
		double StartSeconds;
	};

	static FImageUtils::FReadbackResult Read(FEntry& Entry);

	TArray<FEntry> Pending;
	bool bReleased = false;
};

extern TGlobalResource<FTextureReadbacks> GTextureReadbacks;
