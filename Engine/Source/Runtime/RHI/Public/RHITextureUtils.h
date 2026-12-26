// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RHIResources.h"

namespace UE::RHITextureUtils
{
	static uint32 CalculateMipExtent(uint32 Extent, uint32 MipIndex)
	{
		return (MipIndex >= 32u) ? 1u : FMath::Max<uint32>(Extent >> MipIndex, 1u);
	}

	static uint32 CalculateMipBlockCount(uint32 Extent, uint32 MipIndex, uint32 BlockSize)
	{
		return FMath::Max<uint32>(1, FMath::DivideAndRoundUp(CalculateMipExtent(Extent, MipIndex), BlockSize));
	}

	static FUintVector3 CalculateMipBlockCounts(const FRHITextureDesc& Desc, uint32 MipIndex, const FPixelFormatInfo& PixelFormat)
	{
		const uint32 NumBlocksX = UE::RHITextureUtils::CalculateMipBlockCount(Desc.Extent.X, MipIndex, PixelFormat.BlockSizeX);
		const uint32 NumBlocksY = UE::RHITextureUtils::CalculateMipBlockCount(Desc.Extent.Y, MipIndex, PixelFormat.BlockSizeY);
		const uint32 NumBlocksZ = UE::RHITextureUtils::CalculateMipBlockCount(Desc.Depth,    MipIndex, PixelFormat.BlockSizeZ);

		return FUintVector3(NumBlocksX, NumBlocksY, NumBlocksZ);
	}

	static FUintVector3 CalculateMipBlockCounts(const FRHITextureDesc& Desc, uint32 MipIndex)
	{
		const FPixelFormatInfo& PixelFormat = GPixelFormats[Desc.Format];
		return CalculateMipBlockCounts(Desc, MipIndex, PixelFormat);
	}

	static FUintVector3 CalculateMipExtents(const FRHITextureDesc& Desc, uint32 MipIndex)
	{
		return FUintVector3(
			CalculateMipExtent(Desc.Extent.X, MipIndex),
			CalculateMipExtent(Desc.Extent.Y, MipIndex),
			CalculateMipExtent(Desc.Depth,    MipIndex)
		);
	}

	static uint64 CalculateTextureMipSize(const FRHITextureDesc& Desc, uint32 MipIndex, uint64& OutStride)
	{
		const FPixelFormatInfo& PixelFormat = GPixelFormats[Desc.Format];

		const FUintVector3 BlockCounts = CalculateMipBlockCounts(Desc, MipIndex, PixelFormat);
		const uint64 MipStride = static_cast<uint64>(BlockCounts.X) * static_cast<uint64>(PixelFormat.BlockBytes);
		const uint64 SubresourceSize = MipStride * static_cast<uint64>(BlockCounts.Y) * static_cast<uint64>(BlockCounts.Z);

		OutStride = MipStride;
		return SubresourceSize;
	}

	static uint64 CalculateTextureMipSize(const FRHITextureDesc& Desc, uint32 MipIndex)
	{
		uint64 TempStride{};
		return CalculateTextureMipSize(Desc, MipIndex, TempStride);
	}

	static uint64 CalculateTexturePlaneSize(const FRHITextureDesc& Desc)
	{
		uint64 PlaneSize = 0;
		uint64 MipStride = 0;
		for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; MipIndex++)
		{
			PlaneSize += CalculateTextureMipSize(Desc, MipIndex, MipStride);
		}
		return PlaneSize;
	}

	static uint64 CalculateTextureSize(const FRHITextureDesc& Desc)
	{
		// CalculateTexturePlaneSize already incorporates Desc.Depth via CalculateTextureMipSize (BlockCounts.Z).
		const uint64 PlaneSize = CalculateTexturePlaneSize(Desc);
		const uint64 FaceCount = Desc.IsTextureCube() ? 6 : 1;
		return PlaneSize * Desc.ArraySize * FaceCount;
	}

	static bool CalculateCheckedTextureMipSize(const FRHITextureDesc& Desc, uint32 MipIndex, uint64& OutStride, uint64& OutSize)
	{
		OutStride = 0;
		OutSize = 0;
		if (Desc.Format == PF_Unknown || static_cast<int32>(Desc.Format) >= PF_MAX)
		{
			return false;
		}
		const FPixelFormatInfo& PixelFormat = GPixelFormats[Desc.Format];
		if (PixelFormat.BlockSizeX <= 0 || PixelFormat.BlockSizeY <= 0 || PixelFormat.BlockSizeZ <= 0 || PixelFormat.BlockBytes <= 0)
		{
			return false;
		}
		if (Desc.Extent.X <= 0 || Desc.Extent.Y <= 0 || Desc.Depth == 0 || Desc.NumMips == 0 || Desc.NumMips > 32u || MipIndex >= Desc.NumMips)
		{
			return false;
		}

		const FUintVector3 BlockCounts = CalculateMipBlockCounts(Desc, MipIndex, PixelFormat);
		const uint64 BlockBytes = static_cast<uint64>(PixelFormat.BlockBytes);
		const uint64 BlocksX = static_cast<uint64>(BlockCounts.X);
		const uint64 BlocksY = static_cast<uint64>(BlockCounts.Y);
		const uint64 BlocksZ = static_cast<uint64>(BlockCounts.Z);
		if (BlocksX > (MAX_uint64 / BlockBytes))
		{
			return false;
		}
		const uint64 MipStride = BlocksX * BlockBytes;
		if (BlocksY > 0 && MipStride > (MAX_uint64 / BlocksY))
		{
			return false;
		}
		const uint64 SliceSize = MipStride * BlocksY;
		if (BlocksZ > 0 && SliceSize > (MAX_uint64 / BlocksZ))
		{
			return false;
		}
		OutStride = MipStride;
		OutSize = SliceSize * BlocksZ;
		return true;
	}

	static bool CalculateCheckedTextureSize(const FRHITextureDesc& Desc, uint64& OutSize)
	{
		OutSize = 0;
		if (Desc.NumMips == 0 || Desc.NumMips > 32u || Desc.ArraySize == 0)
		{
			return false;
		}
		uint64 PlaneSize = 0;
		for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; ++MipIndex)
		{
			uint64 MipStride = 0;
			uint64 MipSize = 0;
			if (!CalculateCheckedTextureMipSize(Desc, MipIndex, MipStride, MipSize) || MipSize > (MAX_uint64 - PlaneSize))
			{
				return false;
			}
			PlaneSize += MipSize;
		}
		const uint64 FaceCount = Desc.IsTextureCube() ? 6 : 1;
		const uint64 PlaneCount = static_cast<uint64>(Desc.ArraySize) * FaceCount;
		if (PlaneCount > 0 && PlaneSize > (MAX_uint64 / PlaneCount))
		{
			return false;
		}
		OutSize = PlaneSize * PlaneCount;
		return true;
	}

	inline void SubresourceIndexToIndices(uint32 SubresourceIndex, uint32 NumMips, uint32 NumSlices, uint32& OutFaceIndex, uint32& OutArrayIndex, uint32& OutMipIndex)
	{
		OutMipIndex = (SubresourceIndex % NumMips);
		OutArrayIndex = (SubresourceIndex / NumMips) % NumSlices;
		OutFaceIndex = (SubresourceIndex / (NumMips % NumSlices));
	}

	static bool CalculateCheckedSubresourceOffset(const FRHITextureDesc& Desc, int32 FaceIndex, int32 ArrayIndex, int32 MipIndex, uint64& OutOffset, uint64& OutStride, uint64& OutSize)
	{
		OutOffset = 0;
		OutStride = 0;
		OutSize = 0;

		const int32 FaceCount = Desc.IsTextureCube() ? 6 : 1;
		if (FaceIndex < 0 || FaceIndex >= FaceCount
			|| ArrayIndex < 0 || ArrayIndex >= static_cast<int32>(Desc.ArraySize)
			|| MipIndex < 0 || MipIndex >= static_cast<int32>(Desc.NumMips)
			|| Desc.NumMips == 0 || Desc.NumMips > 32u)
		{
			return false;
		}

		const uint64 PlaneIndex = static_cast<uint64>(FaceIndex) + static_cast<uint64>(ArrayIndex) * static_cast<uint64>(FaceCount);
		uint64 PlaneOffset = 0;
		if (PlaneIndex > 0)
		{
			uint64 PlaneSize = 0;
			for (uint32 Idx = 0; Idx < Desc.NumMips; ++Idx)
			{
				uint64 TempStride = 0;
				uint64 TempSize = 0;
				if (!CalculateCheckedTextureMipSize(Desc, Idx, TempStride, TempSize) || TempSize > (MAX_uint64 - PlaneSize))
				{
					return false;
				}
				PlaneSize += TempSize;
			}
			if (PlaneSize > (MAX_uint64 / PlaneIndex))
			{
				return false;
			}
			PlaneOffset = PlaneIndex * PlaneSize;
		}

		uint64 MipOffset = 0;
		for (int32 Index = 0; Index <= MipIndex; ++Index)
		{
			uint64 MipStride = 0;
			uint64 MipSize = 0;
			if (!CalculateCheckedTextureMipSize(Desc, static_cast<uint32>(Index), MipStride, MipSize))
			{
				return false;
			}

			if (Index == MipIndex)
			{
				if (MipOffset > (MAX_uint64 - PlaneOffset))
				{
					return false;
				}
				OutOffset = PlaneOffset + MipOffset;
				OutStride = MipStride;
				OutSize = MipSize;
				return true;
			}
			else
			{
				if (MipSize > (MAX_uint64 - MipOffset))
				{
					return false;
				}
				MipOffset += MipSize;
			}
		}

		return false;
	}

	static uint64 CalculateSubresourceOffset(const FRHITextureDesc& Desc, int32 FaceIndex, int32 ArrayIndex, int32 MipIndex, uint64& OutStride, uint64& OutSize)
	{
		uint64 Offset = 0;
		if (!CalculateCheckedSubresourceOffset(Desc, FaceIndex, ArrayIndex, MipIndex, Offset, OutStride, OutSize))
		{
			OutStride = 0;
			OutSize = 0;
			return 0;
		}
		return Offset;
	}
}
