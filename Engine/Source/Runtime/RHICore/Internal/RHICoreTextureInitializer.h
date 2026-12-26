// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ResourceArray.h"
#include "RHITextureInitializer.h"
#include "RHICore.h"
#include "RHICommandList.h"
#include "RHICoreInitializerCommon.h"
#include "RHITextureUtils.h"

namespace UE::RHICore
{
	struct FBaseTextureInitializerImplementation : public FRHITextureInitializer
	{
		FBaseTextureInitializerImplementation(FRHICommandListBase& RHICmdList, FRHITexture* InTexture, void* InWritableData, uint64 InWritableSize, FFinalizeCallback&& InFinalizeCallback, FGetSubresourceCallback&& InGetSubresourceCallback)
			: FRHITextureInitializer(RHICmdList, InTexture, InWritableData, InWritableSize, Forward<FFinalizeCallback>(InFinalizeCallback), Forward<FGetSubresourceCallback>(InGetSubresourceCallback))
		{
		}
		FBaseTextureInitializerImplementation(FRHICommandListBase& RHICmdList, FRHITexture* Texture, FFinalizeCallback&& InFinalizeCallback)
			: FRHITextureInitializer(RHICmdList, Texture, nullptr, 0, Forward<FFinalizeCallback>(InFinalizeCallback), nullptr)
		{
		}

		void* GetWritableData() const
		{
			return WritableData;
		}

		uint64 GetWritableSize() const
		{
			return WritableSize;
		}
	};

	// Reusable owned per-subresource CPU scratch pool for rejected/oversized texture initializers so direct
	// Subresource.Data writers (FMipColorTexture, SlateTextures, SystemTextures, etc.) never dereference nullptr
	// in Development or Shipping when GPU upload allocation is unavailable, while enforcing a hard aggregate
	// CPU memory cap (64 MiB) so rejected multi-GiB GPU textures cannot reproduce unbounded CPU allocations.
	struct FDiscardScratchPool
	{
		static constexpr uint64 MaxAggregateBytes = 64ull * 1024ull * 1024ull;

		TMap<uint64, TPair<void*, uint64>> CachedSubresourceBuffers;
		uint64 TotalAllocatedBytes = 0;
		bool bLoggedBudgetExceeded = false;

		~FDiscardScratchPool()
		{
			ReleaseAll();
		}

		void* GetOrAllocate(uint64 SubresourceKey, uint64 ByteSize)
		{
			if (ByteSize == 0)
			{
				return nullptr;
			}
			uint64 ExistingBytes = 0;
			if (TPair<void*, uint64>* Existing = CachedSubresourceBuffers.Find(SubresourceKey))
			{
				if (Existing->Key && Existing->Value >= ByteSize)
				{
					return Existing->Key;
				}
				ExistingBytes = Existing->Key ? Existing->Value : 0ull;
			}
			const uint64 BaseBytes = (TotalAllocatedBytes >= ExistingBytes) ? (TotalAllocatedBytes - ExistingBytes) : 0ull;
			if (ByteSize > MaxAggregateBytes || BaseBytes > (MaxAggregateBytes - ByteSize))
			{
				if (!bLoggedBudgetExceeded)
				{
					bLoggedBudgetExceeded = true;
					UE_LOG(LogRHICore, Error, TEXT("FDiscardScratchPool: Requested subresource scratch (%llu B) exceeds %llu B aggregate cap (current %llu B); returning empty subresource."),
						ByteSize, MaxAggregateBytes, TotalAllocatedBytes);
				}
				return nullptr;
			}
			void* Scratch = FMemory::Malloc(ByteSize, 16);
			if (!Scratch)
			{
				return nullptr;
			}
			FMemory::Memzero(Scratch, ByteSize);
			if (TPair<void*, uint64>* Existing = CachedSubresourceBuffers.Find(SubresourceKey))
			{
				if (Existing->Key)
				{
					FMemory::Free(Existing->Key);
				}
			}
			TotalAllocatedBytes = BaseBytes + ByteSize;
			CachedSubresourceBuffers.Add(SubresourceKey, TPair<void*, uint64>(Scratch, ByteSize));
			return Scratch;
		}

		void ReleaseAll()
		{
			for (auto& Entry : CachedSubresourceBuffers)
			{
				if (Entry.Value.Key)
				{
					FMemory::Free(Entry.Value.Key);
				}
			}
			CachedSubresourceBuffers.Reset();
			TotalAllocatedBytes = 0;
		}
	};

	// Texture initializer that just returns the texture on finalize.
	struct FDefaultTextureInitializer : public FBaseTextureInitializerImplementation
	{
		FDefaultTextureInitializer(FRHICommandListBase& RHICmdList, FRHITexture* Texture)
			: FBaseTextureInitializerImplementation(RHICmdList, Texture,
				[Texture = TRefCountPtr<FRHITexture>(Texture)](FRHICommandListBase&) mutable
				{
					return MoveTemp(Texture);
				}
			)
		{
		}
	};

	// Safely copies caller-supplied bulk data into a texture initializer staging buffer with unconditional
	// Shipping bounds validation: clamps oversized payloads and zero-fills missing/short tails so stale memory is never uploaded.
	static bool CopyBulkDataToWritableMemoryChecked(void* DstData, uint64 DstCapacity, FResourceBulkDataInterface* BulkData, const TCHAR* ContextName)
	{
		if (!DstData || DstCapacity == 0)
		{
			UE_LOG(LogRHICore, Error, TEXT("%s: Invalid destination buffer (Data=%p, Capacity=%llu)."),
				ContextName ? ContextName : TEXT("RHICreateTextureInitializer"), DstData, DstCapacity);
			return false;
		}

		const void* SrcData = BulkData ? BulkData->GetResourceBulkData() : nullptr;
		const uint64 SrcSize = BulkData ? static_cast<uint64>(BulkData->GetResourceBulkDataSize()) : 0;
		if (!SrcData)
		{
			UE_LOG(LogRHICore, Error, TEXT("%s: Null BulkData payload; zero-filling %llu bytes."),
				ContextName ? ContextName : TEXT("RHICreateTextureInitializer"), DstCapacity);
			FMemory::Memzero(DstData, DstCapacity);
			return false;
		}

		const uint64 CopySize = FMath::Min<uint64>(SrcSize, DstCapacity);
		if (CopySize > 0)
		{
			FMemory::Memcpy(DstData, SrcData, CopySize);
		}
		if (SrcSize < DstCapacity)
		{
			UE_LOG(LogRHICore, Error, TEXT("%s: Short BulkData payload (%llu B < required %llu B); zero-filling %llu trailing bytes."),
				ContextName ? ContextName : TEXT("RHICreateTextureInitializer"), SrcSize, DstCapacity, DstCapacity - SrcSize);
			FMemory::Memzero(static_cast<uint8*>(DstData) + CopySize, DstCapacity - CopySize);
			return false;
		}
		if (SrcSize > DstCapacity)
		{
			UE_LOG(LogRHICore, Error, TEXT("%s: Oversized BulkData payload (%llu B > capacity %llu B); clamping copy to %llu bytes."),
				ContextName ? ContextName : TEXT("RHICreateTextureInitializer"), SrcSize, DstCapacity, DstCapacity);
			return false;
		}
		return true;
	}

	struct FDefaultLayoutTextureInitializer : public FBaseTextureInitializerImplementation
	{
		FDefaultLayoutTextureInitializer(FRHICommandListBase& RHICmdList, FRHITexture* InTexture, void* InMemory, uint64 InMemorySize, FFinalizeCallback&& FinalizeFunc)
			: FBaseTextureInitializerImplementation(RHICmdList, InTexture, InMemory, InMemorySize, Forward<FFinalizeCallback>(FinalizeFunc),
				[Texture = TRefCountPtr<FRHITexture>(InTexture), WritableData = InMemory, WritableCapacity = InMemorySize](FRHITextureInitializer::FSubresourceIndex SubresourceIndex)
				{
					FRHITextureSubresourceInitializer Result{};
					if (!WritableData || WritableCapacity == 0)
					{
						return Result;
					}

					const FRHITextureDesc& TextureDesc = Texture->GetDesc();
					const int32 FaceCount = TextureDesc.IsTextureCube() ? 6 : 1;
					if (SubresourceIndex.FaceIndex < 0 || SubresourceIndex.FaceIndex >= FaceCount
						|| SubresourceIndex.ArrayIndex < 0 || SubresourceIndex.ArrayIndex >= static_cast<int32>(TextureDesc.ArraySize)
						|| SubresourceIndex.MipIndex < 0 || SubresourceIndex.MipIndex >= static_cast<int32>(TextureDesc.NumMips))
					{
						UE_LOG(LogRHICore, Error, TEXT("FDefaultLayoutTextureInitializer: Out-of-range subresource index (Face=%d/%d, Array=%d/%u, Mip=%d/%u)."),
							SubresourceIndex.FaceIndex, FaceCount, SubresourceIndex.ArrayIndex, TextureDesc.ArraySize, SubresourceIndex.MipIndex, TextureDesc.NumMips);
						return Result;
					}

					uint64 Offset = 0;
					uint64 SubresourceStride = 0;
					uint64 SubresourceSize = 0;
					if (!UE::RHITextureUtils::CalculateCheckedSubresourceOffset(TextureDesc, SubresourceIndex.FaceIndex, SubresourceIndex.ArrayIndex, SubresourceIndex.MipIndex, Offset, SubresourceStride, SubresourceSize)
						|| SubresourceSize > WritableCapacity
						|| Offset > (WritableCapacity - SubresourceSize))
					{
						UE_LOG(LogRHICore, Error, TEXT("FDefaultLayoutTextureInitializer: Subresource(Face=%d,Array=%d,Mip=%d) out of bounds: Offset=%llu + Size=%llu > Capacity=%llu."),
							SubresourceIndex.FaceIndex, SubresourceIndex.ArrayIndex, SubresourceIndex.MipIndex, Offset, SubresourceSize, WritableCapacity);
						return Result;
					}

					Result.Data = reinterpret_cast<uint8*>(WritableData) + Offset;
					Result.Stride = SubresourceStride;
					Result.Size = SubresourceSize;

					return Result;
				}
			)
		{
		}
	};

	// Texture Initializer that uses Lock/Unlock to upload initial data
	struct FLockTextureInitializer : public FDefaultLayoutTextureInitializer
	{
		FLockTextureInitializer(FRHICommandListBase& RHICmdList, FRHITexture* InTexture, void* InMemory, uint64 InMemorySize)
			: FDefaultLayoutTextureInitializer(RHICmdList, InTexture, InMemory, InMemorySize,
				[Texture = TRefCountPtr<FRHITexture>(InTexture), WritableMemory = FInitializerScopedMemory(InMemory), WritableCapacity = InMemorySize](FRHICommandListBase& InRHICmdList) mutable
				{
					if (!WritableMemory.Pointer || WritableCapacity == 0)
					{
						return MoveTemp(Texture);
					}

					FRHICommandListImmediate& RHICmdList = InRHICmdList.GetAsImmediate();

					const FRHITextureDesc& TextureDesc = Texture->GetDesc();
					const uint32 FaceCount = TextureDesc.IsTextureCube() ? 6 : 1;

					for (uint32 FaceIndex = 0; FaceIndex < FaceCount; FaceIndex++)
					{
						for (uint32 ArrayIndex = 0; ArrayIndex < TextureDesc.ArraySize; ArrayIndex++)
						{
							for (uint32 MipIndex = 0; MipIndex < TextureDesc.NumMips; MipIndex++)
							{
								uint64 Offset = 0;
								uint64 SubresourceStride = 0;
								uint64 SubresourceSize = 0;
								if (!UE::RHITextureUtils::CalculateCheckedSubresourceOffset(TextureDesc, FaceIndex, ArrayIndex, MipIndex, Offset, SubresourceStride, SubresourceSize)
									|| SubresourceSize > WritableCapacity
									|| Offset > (WritableCapacity - SubresourceSize))
								{
									UE_LOG(LogRHICore, Error, TEXT("FLockTextureInitializer: Subresource(Face=%u,Array=%u,Mip=%u) out of bounds (Offset=%llu, Size=%llu, Capacity=%llu); skipping."),
										FaceIndex, ArrayIndex, MipIndex, Offset, SubresourceSize, WritableCapacity);
									continue;
								}

								const FRHILockTextureArgs LockArgs = FRHILockTextureArgs::LockCubeFace(Texture, FaceIndex, ArrayIndex, MipIndex, RLM_WriteOnly, false);

								FRHILockTextureResult LockResult = RHICmdList.LockTexture(LockArgs);
								if (LockResult.Data)
								{
									if (LockResult.ByteCount > 0)
									{
										const uint8* SrcBase = reinterpret_cast<const uint8*>(WritableMemory.Pointer) + Offset;
										uint8* DstBase = reinterpret_cast<uint8*>(LockResult.Data);
										const uint64 DstStride = static_cast<uint64>(LockResult.Stride);
										if (DstStride == 0 || DstStride == SubresourceStride || SubresourceStride == 0)
										{
											const uint64 CopySize = FMath::Min<uint64>(SubresourceSize, LockResult.ByteCount);
											FMemory::Memcpy(DstBase, SrcBase, CopySize);
										}
										else
										{
											const uint64 RowCount = SubresourceSize / SubresourceStride;
											const uint64 CopyRowBytes = FMath::Min<uint64>(SubresourceStride, DstStride);
											for (uint64 Row = 0; Row < RowCount; ++Row)
											{
												const uint64 DstOffset = Row * DstStride;
												if (DstOffset >= LockResult.ByteCount)
												{
													break;
												}
												const uint64 ClampedRowBytes = FMath::Min<uint64>(CopyRowBytes, LockResult.ByteCount - DstOffset);
												FMemory::Memcpy(DstBase + DstOffset, SrcBase + Row * SubresourceStride, ClampedRowBytes);
											}
										}
									}
									else
									{
										UE_LOG(LogRHICore, Error, TEXT("FLockTextureInitializer: LockTexture returned zero ByteCount on (Face=%u,Array=%u,Mip=%u); skipping copy."),
											FaceIndex, ArrayIndex, MipIndex);
									}

									RHICmdList.UnlockTexture(LockArgs);
								}
								else
								{
									UE_LOG(LogRHICore, Error, TEXT("FLockTextureInitializer: LockTexture failed on (Face=%u,Array=%u,Mip=%u); skipping without unlocking."),
										FaceIndex, ArrayIndex, MipIndex);
								}
							}
						}
					}

					return MoveTemp(Texture);
				})
		{
		}
	};

	static FLockTextureInitializer CreateLockTextureInitializer(FRHICommandListBase& RHICmdList, FRHITexture* Texture, const FRHITextureCreateDesc& CreateDesc)
	{
		uint64 WritableMemorySize = 0;
		void* WritableMemory = nullptr;
		if (UE::RHITextureUtils::CalculateCheckedTextureSize(CreateDesc, WritableMemorySize) && WritableMemorySize > 0)
		{
			WritableMemory = FMemory::Malloc(WritableMemorySize, 16);
			if (WritableMemory)
			{
				FMemory::Memzero(WritableMemory, WritableMemorySize);
			}
			else
			{
				WritableMemorySize = 0;
			}
		}

		return FLockTextureInitializer(RHICmdList, Texture, WritableMemory, WritableMemorySize);
	}

	static FRHITextureInitializer HandleUnknownTextureInitializerInitAction(FRHICommandListBase& RHICmdList, const FRHITextureCreateDesc& CreateDesc)
	{
		UE_LOGF(LogRHICore, Fatal, "Unknown or unhandled ERHITextureInitAction: %d", static_cast<uint32>(CreateDesc.InitAction));

		FRHITexture* Texture = nullptr;
		return UE::RHICore::FDefaultTextureInitializer(RHICmdList, Texture);
	}
}
