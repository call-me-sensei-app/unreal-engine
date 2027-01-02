// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	VulkanTexture.cpp: Vulkan texture RHI implementation.
=============================================================================*/

#include "VulkanRHIPrivate.h"
#include "VulkanMemory.h"
#include "VulkanContext.h"
#include "VulkanPendingState.h"
#include "Containers/ResourceArray.h"
#include "VulkanLLM.h"
#include "VulkanBarriers.h"
#include "VulkanTransientResourceAllocator.h"
#include "RHICoreStats.h"
#include "RHILockTracker.h"
#include "HAL/LowLevelMemStats.h"
#include "ProfilingDebugging/AssetMetadataTrace.h"
#include "RHICoreTexture.h"
#include "RHICoreTextureInitializer.h"
#include "Math/Float16.h"

// This is a workaround for issues with AFBC on Mali GPUs before the G710
int32 GVulkanDepthStencilForceStorageBit = 0;
static FAutoConsoleVariableRef CVarVulkanDepthStencilForceStorageBit(
	TEXT("r.Vulkan.DepthStencilForceStorageBit"),
	GVulkanDepthStencilForceStorageBit,
	TEXT("Whether to force Image Usage Storage on Depth (can disable framebuffer compression).\n")
	TEXT(" 0: Not enabled\n")
	TEXT(" 1: Enables override for IMAGE_USAGE_STORAGE"),
	ECVF_Default
);

int32 GVulkanAllowConcurrentImage = 0;
static TAutoConsoleVariable<int32> GCVarAllowConcurrentImage(
	TEXT("r.Vulkan.AllowConcurrentImage"),
	GVulkanAllowConcurrentImage,
	TEXT("When async compute is supported: \n")
	TEXT(" 0 to use queue family ownership transfers with images (default)\n")
	TEXT(" 1 to use sharing mode concurrent with images"),
	ECVF_ReadOnly
);

static TAutoConsoleVariable<int32> CVarVulkanSparseImageAllocSizeMB(
	TEXT("r.Vulkan.SparseImageAllocSizeMB"),
	16,
	TEXT("Size of the backing memory blocks for sparse images in megabytes (default 16MB)."),
	ECVF_ReadOnly
);

static TAutoConsoleVariable<int32> CVarVulkanSparseImageMergeBindings(
	TEXT("r.Vulkan.SparseImageMergeBindings"),
	1,
	TEXT("Merge consecutive bindings of sparse images."),
	ECVF_ReadOnly
);

extern int32 GVulkanLogDefrag;

#if ENABLE_LOW_LEVEL_MEM_TRACKER
inline ELLMTagVulkan GetMemoryTagForTextureFlags(ETextureCreateFlags UEFlags)
{
	bool bRenderTarget = EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable | TexCreate_ResolveTargetable | TexCreate_DepthStencilTargetable);
	return bRenderTarget ? ELLMTagVulkan::VulkanRenderTargets : ELLMTagVulkan::VulkanTextures;
}
#endif // ENABLE_LOW_LEVEL_MEM_TRACKER

static const VkImageTiling GVulkanViewTypeTilingMode[VK_IMAGE_VIEW_TYPE_RANGE_SIZE] =
{
	VK_IMAGE_TILING_LINEAR,		// VK_IMAGE_VIEW_TYPE_1D
	VK_IMAGE_TILING_OPTIMAL,	// VK_IMAGE_VIEW_TYPE_2D
	VK_IMAGE_TILING_OPTIMAL,	// VK_IMAGE_VIEW_TYPE_3D
	VK_IMAGE_TILING_OPTIMAL,	// VK_IMAGE_VIEW_TYPE_CUBE
	VK_IMAGE_TILING_LINEAR,		// VK_IMAGE_VIEW_TYPE_1D_ARRAY
	VK_IMAGE_TILING_OPTIMAL,	// VK_IMAGE_VIEW_TYPE_2D_ARRAY
	VK_IMAGE_TILING_OPTIMAL,	// VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
};

static TStatId GetVulkanStatEnum(bool bIsCube, bool bIs3D, bool bIsRT)
{
#if STATS
	if (bIsRT == false)
	{
		// normal texture
		if (bIsCube)
		{
			return GET_STATID(STAT_TextureMemoryCube);
		}
		else if (bIs3D)
		{
			return GET_STATID(STAT_TextureMemory3D);
		}
		else
		{
			return GET_STATID(STAT_TextureMemory2D);
		}
	}
	else
	{
		// render target
		if (bIsCube)
		{
			return GET_STATID(STAT_RenderTargetMemoryCube);
		}
		else if (bIs3D)
		{
			return GET_STATID(STAT_RenderTargetMemory3D);
		}
		else
		{
			return GET_STATID(STAT_RenderTargetMemory2D);
		}
	}
#else
	return TStatId();
#endif
}

static void UpdateVulkanTextureStats(const FRHITextureDesc& TextureDesc, uint64 TextureSize, bool bAllocating)
{
	const bool bOnlyStreamableTexturesInTexturePool = false;
	UE::RHICore::UpdateGlobalTextureStats(TextureDesc, TextureSize, bOnlyStreamableTexturesInTexturePool, bAllocating);
}

static void VulkanTextureAllocated(const FRHITextureDesc& TextureDesc, uint64 Size)
{
	UpdateVulkanTextureStats(TextureDesc, Size, true);
}

static void VulkanTextureDestroyed(const FRHITextureDesc& TextureDesc, uint64 Size)
{
	UpdateVulkanTextureStats(TextureDesc, Size, false);
}

static VkAccessFlags2 GetDstAccessMaskForImageLayout(VkImageLayout Layout, bool bIsDepthOrStencil)
{
	switch (Layout)
	{
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		return VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
		return bIsDepthOrStencil
			? (VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
			: (VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
		return VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
			| VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
			| VK_ACCESS_2_SHADER_READ_BIT;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
		return bIsDepthOrStencil
			? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT)
			: VK_ACCESS_2_SHADER_READ_BIT;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		return VK_ACCESS_2_SHADER_READ_BIT;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		return VK_ACCESS_2_TRANSFER_READ_BIT;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		return VK_ACCESS_2_TRANSFER_WRITE_BIT;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
		return VK_ACCESS_2_NONE;
	case VK_IMAGE_LAYOUT_GENERAL:
		return VK_ACCESS_2_SHADER_READ_BIT
			| VK_ACCESS_2_SHADER_WRITE_BIT
			| VK_ACCESS_2_TRANSFER_READ_BIT
			| VK_ACCESS_2_TRANSFER_WRITE_BIT;
	default:
		return VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
	}
}

void FVulkanTexture::InternalLockWrite(FVulkanContextCommon& Context, FVulkanTexture* Surface, const VkBufferImageCopy& Region, VulkanRHI::FStagingBuffer* StagingBuffer, bool bNeedsTransitions)
{
	FVulkanCommandBuffer* CmdBuffer = Context.GetActiveCmdBuffer();
	ensure(CmdBuffer->IsOutsideRenderPass());
	VkCommandBuffer StagingCommandBuffer = CmdBuffer->GetHandle();

	const VkImageSubresourceLayers& ImageSubresource = Region.imageSubresource;
	const bool bIs3DTexture = (Surface->GetDesc().Dimension == ETextureDimension::Texture3D);
	const bool bIsDepthOrStencil = Surface->IsDepthOrStencilAspect();
	const bool bIsDepthStencilAttachment = bIsDepthOrStencil && VKHasAnyFlags(Surface->ImageUsageFlags, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	// Separate barrier subresource range from copy region:
	// 1. Match UE's active barrier mode (SupportsParallelRendering() requires HasSeparateDepthStencilLayouts +
	//    HasKHRSynchronization2 + HasKHRRenderPass2 + !RequiresMergedDepthStencilLayout):
	//    - When active, transition ONLY the copied depth/stencil aspect so the other plane's layout is untouched.
	//    - Otherwise (legacy merged depth-stencil mode, NeedsAllPlanes() == true), VUID-03320 requires the full
	//      physical aspect mask (including PF_D24 -> D24_UNORM_S8_UINT) and a merged layout from AllPlanesTrackedAccess.
	// 2. Maintenance9: 3D image barriers use baseArrayLayer=0, layerCount=VK_REMAINING_ARRAY_LAYERS to transition all depth slices,
	//    even when the copy descriptor uses layerCount=1 (required without Maintenance5).
	const bool bSeparateDepthStencil = bIsDepthOrStencil && Surface->Device->SupportsParallelRendering();
	const VkImageAspectFlags FullBarrierAspect = FVulkanPipelineBarrier::GetPhysicalBarrierAspectMask(*Surface);
	const VkImageAspectFlags BarrierAspectMask = bSeparateDepthStencil
		? ImageSubresource.aspectMask
		: ((FullBarrierAspect != 0) ? FullBarrierAspect : ImageSubresource.aspectMask);
	const uint32 BarrierBaseLayer = bIs3DTexture ? 0u : ImageSubresource.baseArrayLayer;
	const uint32 BarrierLayerCount = bIs3DTexture ? VK_REMAINING_ARRAY_LAYERS : ImageSubresource.layerCount;
	const VkImageSubresourceRange BarrierSubresourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(BarrierAspectMask, ImageSubresource.mipLevel, 1, BarrierBaseLayer, BarrierLayerCount);

	const ERHIAccess DefaultAccess = RHIGetDefaultResourceState(Surface->GetDesc().Flags, false);
	VkImageLayout ResolvedDefaultLayout = FVulkanPipelineBarrier::GetLayoutForRHIAccess(*Surface, DefaultAccess);
	if (bIsDepthStencilAttachment && !bSeparateDepthStencil && ResolvedDefaultLayout != VK_IMAGE_LAYOUT_UNDEFINED)
	{
		ResolvedDefaultLayout = VulkanRHI::GetMergedDepthStencilLayout(ResolvedDefaultLayout, ResolvedDefaultLayout);
	}
	const VkImageLayout DestLayout = (ResolvedDefaultLayout != VK_IMAGE_LAYOUT_UNDEFINED)
		? ResolvedDefaultLayout
		: (bIsDepthStencilAttachment
			? (bSeparateDepthStencil ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL)
			: (Surface->SupportsSampling() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL));

	VkImageLayout RestoreLayout = DestLayout;

	// We might skip transitions in passes where copies are batched
	if (bNeedsTransitions)
	{
		VkImageLayout OldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (bIsDepthStencilAttachment && Surface->Device->NeedsAllPlanes())
		{
			// Legacy merged depth-stencil mode: reconstruct the exact merged layout from AllPlanesTrackedAccess
			// identically to MergePlanes() in VulkanBarriers.cpp.
			const bool bLogicalHasBothPlanes = VKHasAllFlags(Surface->GetFullAspectMask(), VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
			if (bLogicalHasBothPlanes)
			{
				const ERHIAccess DepthAccess = Surface->AllPlanesTrackedAccess[0];
				const ERHIAccess StencilAccess = Surface->AllPlanesTrackedAccess[1];
				if (DepthAccess != ERHIAccess::Unknown && DepthAccess != ERHIAccess::Discard
					&& StencilAccess != ERHIAccess::Unknown && StencilAccess != ERHIAccess::Discard)
				{
					const VkImageLayout DepthLayout = FVulkanPipelineBarrier::GetDepthOrStencilLayout(DepthAccess);
					const VkImageLayout StencilLayout = FVulkanPipelineBarrier::GetDepthOrStencilLayout(StencilAccess);
					const VkImageLayout MergedLayout = VulkanRHI::GetMergedDepthStencilLayout(DepthLayout, StencilLayout);
					if (MergedLayout != VK_IMAGE_LAYOUT_UNDEFINED)
					{
						OldLayout = MergedLayout;
						RestoreLayout = MergedLayout;
					}
				}
			}
			else
			{
				const uint32 PlaneIdx = (Surface->GetFullAspectMask() == VK_IMAGE_ASPECT_STENCIL_BIT) ? 1u : 0u;
				const ERHIAccess PlaneAccess = Surface->AllPlanesTrackedAccess[PlaneIdx];
				if (PlaneAccess != ERHIAccess::Unknown && PlaneAccess != ERHIAccess::Discard)
				{
					const VkImageLayout PlaneLayout = FVulkanPipelineBarrier::GetDepthOrStencilLayout(PlaneAccess);
					const VkImageLayout MergedLayout = VulkanRHI::GetMergedDepthStencilLayout(PlaneLayout, PlaneLayout);
					if (MergedLayout != VK_IMAGE_LAYOUT_UNDEFINED)
					{
						OldLayout = MergedLayout;
						RestoreLayout = MergedLayout;
					}
				}
			}
		}
		else
		{
			// Reuse the normal Vulkan barrier transition layout resolver so combined access flags
			// (e.g. SRV|CopySrc -> GENERAL, ResolveSrc/ResolveDst, CPURead, Present) match tracked layouts identically.
			const ERHIAccess TrackedAccess = Surface->GetTrackedAccess_Unsafe();
			if (TrackedAccess != ERHIAccess::Unknown && TrackedAccess != ERHIAccess::Discard)
			{
				const VkImageLayout PriorLayout = FVulkanPipelineBarrier::GetLayoutForRHIAccess(*Surface, TrackedAccess);
				if (PriorLayout != VK_IMAGE_LAYOUT_UNDEFINED)
				{
					OldLayout = PriorLayout;
					RestoreLayout = PriorLayout;
				}
			}
		}

		FVulkanPipelineBarrier Barrier;
		VkImageMemoryBarrier2& PreBarrier = Barrier.ImageBarriers.AddZeroed_GetRef();
		PreBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
		PreBarrier.pNext = nullptr;
		PreBarrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		PreBarrier.srcAccessMask = (OldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_ACCESS_2_NONE : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
		PreBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
		PreBarrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		PreBarrier.oldLayout = OldLayout;
		PreBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		PreBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		PreBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		PreBarrier.image = Surface->Image;
		PreBarrier.subresourceRange = BarrierSubresourceRange;
		Barrier.Execute(CmdBuffer);
	}

	Surface->CopyBufferToImage(StagingCommandBuffer, StagingBuffer->GetHandle(), MakeArrayView(&Region, 1));

	if (bNeedsTransitions)
	{
		// Sync2 post-copy barrier covering ALL consumer stages (graphics, compute, ray-tracing) and restoring RestoreLayout.
		FVulkanPipelineBarrier Barrier;
		VkImageMemoryBarrier2& PostBarrier = Barrier.ImageBarriers.AddZeroed_GetRef();
		PostBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
		PostBarrier.pNext = nullptr;
		PostBarrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
		PostBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		PostBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		PostBarrier.dstAccessMask = GetDstAccessMaskForImageLayout(RestoreLayout, Surface->IsDepthOrStencilAspect());
		PostBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		PostBarrier.newLayout = RestoreLayout;
		PostBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		PostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		PostBarrier.image = Surface->Image;
		PostBarrier.subresourceRange = BarrierSubresourceRange;
		Barrier.Execute(CmdBuffer);
	}

	Surface->Device->GetStagingManager().ReleaseBuffer(&Context, StagingBuffer);
}

void FVulkanTexture::CopyBufferToImage(VkCommandBuffer CommandBuffer, VkBuffer Buffer, TConstArrayView<VkBufferImageCopy> Regions)
{
	if (!bDecodedVolume)
	{
		VulkanRHI::vkCmdCopyBufferToImage(CommandBuffer, Buffer, Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, Regions.Num(), Regions.GetData());
		return;
	}

	for (const VkBufferImageCopy& Region : Regions)
	{
		DecodeBufferToVolume(CommandBuffer, Buffer, Region);
	}
}

void FVulkanTexture::DecodeBufferToVolume(VkCommandBuffer CommandBuffer, VkBuffer Buffer, const VkBufferImageCopy& Region)
{
	const FRHITextureDesc& Desc = GetDesc();
	const FPixelFormatInfo& FormatInfo = GPixelFormats[Desc.Format];
	const uint32 Depth = Region.imageExtent.depth;
	if (Depth == 0)
	{
		return;
	}

	// Blits into a 3D image can't read array layers, so the slices are tiled across one compressed 2D image.
	const uint32 SliceWidth = FMath::DivideAndRoundUp<uint32>(Region.imageExtent.width, FormatInfo.BlockSizeX) * FormatInfo.BlockSizeX;
	const uint32 SliceHeight = FMath::DivideAndRoundUp<uint32>(Region.imageExtent.height, FormatInfo.BlockSizeY) * FormatInfo.BlockSizeY;
	const uint32 MaxDimension = Device->GetLimits().maxImageDimension2D;
	// Real devices don't allow 3D images wider than 2D ones, so this only guards against a broken limits report.
	if (!ensureMsgf(Region.imageExtent.width <= MaxDimension && Region.imageExtent.height <= MaxDimension,
		TEXT("Can't decode a %ux%u slice of volume texture '%s': it exceeds maxImageDimension2D (%u)."), Region.imageExtent.width, Region.imageExtent.height, *GetName().ToString(), MaxDimension))
	{
		return;
	}
	// Tiles are block aligned, but the last column and row end unrounded at the atlas edge, so a slice at the device limit still fits.
	const uint32 SlicesPerRow = FMath::Min<uint32>(1 + (MaxDimension - Region.imageExtent.width) / SliceWidth, Depth);
	const uint64 MaxSlicesPerAtlas = uint64(SlicesPerRow) * (1 + (MaxDimension - Region.imageExtent.height) / SliceHeight);

	// Deep volumes can overflow one atlas, so decode them in batches of slices.
	if (Depth > MaxSlicesPerAtlas)
	{
		const uint32 BufferRowLength = Region.bufferRowLength ? Region.bufferRowLength : Region.imageExtent.width;
		const uint32 BufferImageHeight = Region.bufferImageHeight ? Region.bufferImageHeight : Region.imageExtent.height;
		const uint64 BufferSlicePitch = uint64(FMath::DivideAndRoundUp<uint32>(BufferRowLength, FormatInfo.BlockSizeX))
			* FMath::DivideAndRoundUp<uint32>(BufferImageHeight, FormatInfo.BlockSizeY) * FormatInfo.BlockBytes;
		for (uint32 FirstSlice = 0; FirstSlice < Depth; FirstSlice += static_cast<uint32>(MaxSlicesPerAtlas))
		{
			VkBufferImageCopy BatchRegion = Region;
			BatchRegion.bufferOffset += FirstSlice * BufferSlicePitch;
			BatchRegion.imageOffset.z += static_cast<int32>(FirstSlice);
			BatchRegion.imageExtent.depth = FMath::Min<uint32>(static_cast<uint32>(MaxSlicesPerAtlas), Depth - FirstSlice);
			DecodeBufferToVolume(CommandBuffer, Buffer, BatchRegion);
		}
		return;
	}

	const uint32 NumRows = FMath::DivideAndRoundUp(Depth, SlicesPerRow);

	// Matching the volume's sRGB-ness makes the blit decode and re-encode with the same transfer function.
	const bool bSRGBImage = EnumHasAllFlags(Desc.Flags, TexCreate_SRGB) && !EnumHasAnyFlags(Desc.Flags, TexCreate_UAV);

	VkImageCreateInfo SourceCreateInfo;
	ZeroVulkanStruct(SourceCreateInfo, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
	SourceCreateInfo.imageType = VK_IMAGE_TYPE_2D;
	SourceCreateInfo.format = UEToVkTextureFormat(Desc.Format, bSRGBImage);
	SourceCreateInfo.extent = { (SlicesPerRow - 1) * SliceWidth + Region.imageExtent.width, (NumRows - 1) * SliceHeight + Region.imageExtent.height, 1 };
	SourceCreateInfo.mipLevels = 1;
	SourceCreateInfo.arrayLayers = 1;
	SourceCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	SourceCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	SourceCreateInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	SourceCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	SourceCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VkImage SourceImage = VK_NULL_HANDLE;
	VERIFYVULKANRESULT(VulkanRHI::vkCreateImage(Device->GetHandle(), &SourceCreateInfo, VULKAN_CPU_ALLOCATOR, &SourceImage));

	VkMemoryRequirements SourceMemoryRequirements;
	VulkanRHI::vkGetImageMemoryRequirements(Device->GetHandle(), SourceImage, &SourceMemoryRequirements);

	VulkanRHI::FVulkanAllocation SourceAllocation;
	if (!Device->GetMemoryManager().AllocateImageMemory(SourceAllocation, nullptr, SourceMemoryRequirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VulkanRHI::EVulkanAllocationMetaImageOther, false, __FILE__, __LINE__))
	{
		checkNoEntry();
	}
	SourceAllocation.BindImage(Device, SourceImage);

	// A zero row length or image height means the buffer is tightly packed to the region, which the rounded slice extent preserves.
	const uint32 BufferRowLength = Region.bufferRowLength ? Region.bufferRowLength : Region.imageExtent.width;
	const uint32 BufferImageHeight = Region.bufferImageHeight ? Region.bufferImageHeight : Region.imageExtent.height;
	const uint64 BufferSlicePitch = uint64(FMath::DivideAndRoundUp<uint32>(BufferRowLength, FormatInfo.BlockSizeX))
		* FMath::DivideAndRoundUp<uint32>(BufferImageHeight, FormatInfo.BlockSizeY) * FormatInfo.BlockBytes;

	TArray<VkBufferImageCopy, TInlineAllocator<16>> SliceCopies;
	TArray<VkImageBlit, TInlineAllocator<16>> SliceBlits;
	SliceCopies.Reserve(Depth);
	SliceBlits.Reserve(Depth);
	for (uint32 SliceIndex = 0; SliceIndex < Depth; ++SliceIndex)
	{
		const int32 TileX = static_cast<int32>((SliceIndex % SlicesPerRow) * SliceWidth);
		const int32 TileY = static_cast<int32>((SliceIndex / SlicesPerRow) * SliceHeight);
		const int32 DestZ = Region.imageOffset.z + static_cast<int32>(SliceIndex);

		VkBufferImageCopy& SliceCopy = SliceCopies.AddZeroed_GetRef();
		SliceCopy.bufferOffset = Region.bufferOffset + SliceIndex * BufferSlicePitch;
		SliceCopy.bufferRowLength = Region.bufferRowLength;
		SliceCopy.bufferImageHeight = Region.bufferImageHeight;
		SliceCopy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		SliceCopy.imageOffset = { TileX, TileY, 0 };
		// Partial blocks are only legal where the copy ends at the image edge.
		SliceCopy.imageExtent = { FMath::Min<uint32>(SliceWidth, SourceCreateInfo.extent.width - TileX), FMath::Min<uint32>(SliceHeight, SourceCreateInfo.extent.height - TileY), 1 };

		VkImageBlit& SliceBlit = SliceBlits.AddZeroed_GetRef();
		SliceBlit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		SliceBlit.srcOffsets[0] = { TileX, TileY, 0 };
		SliceBlit.srcOffsets[1] = { TileX + static_cast<int32>(Region.imageExtent.width), TileY + static_cast<int32>(Region.imageExtent.height), 1 };
		SliceBlit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, Region.imageSubresource.mipLevel, 0, 1 };
		SliceBlit.dstOffsets[0] = { Region.imageOffset.x, Region.imageOffset.y, DestZ };
		SliceBlit.dstOffsets[1] = { Region.imageOffset.x + static_cast<int32>(Region.imageExtent.width), Region.imageOffset.y + static_cast<int32>(Region.imageExtent.height), DestZ + 1 };
	}

	const VkImageSubresourceRange SourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
	{
		FVulkanPipelineBarrier Barrier;
		Barrier.AddImageLayoutTransition(SourceImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SourceRange);
		Barrier.Execute(CommandBuffer);
	}

	VulkanRHI::vkCmdCopyBufferToImage(CommandBuffer, Buffer, SourceImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SliceCopies.Num(), SliceCopies.GetData());

	{
		FVulkanPipelineBarrier Barrier;
		Barrier.AddImageLayoutTransition(SourceImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, SourceRange);
		Barrier.Execute(CommandBuffer);
	}

	// Same-size nearest blits are exact copies apart from the format conversion.
	VulkanRHI::vkCmdBlitImage(CommandBuffer, SourceImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SliceBlits.Num(), SliceBlits.GetData(), VK_FILTER_NEAREST);

	// Both are freed once the GPU is done with them.
	Device->GetDeferredDeletionQueue().EnqueueResource(FVulkanDeferredDeletionQueue::EType::Image, SourceImage);
	Device->GetMemoryManager().FreeVulkanAllocation(SourceAllocation);
}

void FVulkanTexture::ErrorInvalidViewType() const
{
	UE_LOGF(LogVulkanRHI, Error, "Invalid ViewType %ls", VK_TYPE_TO_STRING(VkImageViewType, GetViewType()));
}


struct FHostTransferFormatCacheKey
{
	VkPhysicalDevice PhysicalDevice;
	VkFormat Format;
	VkImageTiling Tiling;

	bool operator==(const FHostTransferFormatCacheKey& Other) const
	{
		return PhysicalDevice == Other.PhysicalDevice && Format == Other.Format && Tiling == Other.Tiling;
	}

	friend uint32 GetTypeHash(const FHostTransferFormatCacheKey& Key)
	{
		return HashCombine(HashCombine(GetTypeHash(Key.PhysicalDevice), GetTypeHash(static_cast<uint32>(Key.Format))), GetTypeHash(static_cast<uint32>(Key.Tiling)));
	}
};

static bool FormatSupportsHostImageTransfer(FVulkanDevice& InDevice, VkFormat Format, VkImageTiling Tiling)
{
	if (Format == VK_FORMAT_UNDEFINED || InDevice.GetDeviceProperties().apiVersion < VK_API_VERSION_1_3)
	{
		return false;
	}

	static FRWLock GHostTransferFormatCacheLock;
	static TMap<FHostTransferFormatCacheKey, bool> GHostTransferFormatCache;
	const FHostTransferFormatCacheKey CacheKey{ InDevice.GetPhysicalHandle(), Format, Tiling };

	{
		FRWScopeLock ReadLock(GHostTransferFormatCacheLock, SLT_ReadOnly);
		if (const bool* Cached = GHostTransferFormatCache.Find(CacheKey))
		{
			return *Cached;
		}
	}

	VkFormatProperties3 FormatProps3;
	ZeroVulkanStruct(FormatProps3, VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3);
	VkFormatProperties2 FormatProps2;
	ZeroVulkanStruct(FormatProps2, VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2);
	FormatProps2.pNext = &FormatProps3;
	VulkanRHI::vkGetPhysicalDeviceFormatProperties2(InDevice.GetPhysicalHandle(), Format, &FormatProps2);
	const VkFormatFeatureFlags2 Features = (Tiling == VK_IMAGE_TILING_LINEAR)
		? FormatProps3.linearTilingFeatures
		: FormatProps3.optimalTilingFeatures;
	// VkFormatFeatureFlags2 is 64-bit and VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT sits at bit 46;
	// never pass it through 32-bit VKHasAllFlags(VkFlags, ...), which truncates bits >= 32!
	static_assert(sizeof(VkFormatFeatureFlags2) == sizeof(uint64), "VkFormatFeatureFlags2 must be 64-bit");
	static_assert(VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT > 0xFFFFFFFFull, "Host image transfer bit requires 64-bit mask comparison");
	const bool bSupported = ((Features & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT) == VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT);

	{
		FRWScopeLock WriteLock(GHostTransferFormatCacheLock, SLT_Write);
		GHostTransferFormatCache.Add(CacheKey, bSupported);
	}
	return bSupported;
}

static VkImageUsageFlags GetUsageFlagsFromCreateFlags(FVulkanDevice& InDevice, const ETextureCreateFlags& UEFlags, VkFormat Format = VK_FORMAT_UNDEFINED, VkImageTiling Tiling = VK_IMAGE_TILING_OPTIMAL, uint8 NumSamples = 1)
{
	VkImageUsageFlags UsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

	if (EnumHasAnyFlags(UEFlags, TexCreate_Presentable))
	{
		UsageFlags |= VK_IMAGE_USAGE_STORAGE_BIT;
	}
	else if (EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable))
	{
		if (EnumHasAllFlags(UEFlags, TexCreate_InputAttachmentRead))
		{
			UsageFlags |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
		}
		UsageFlags |= (EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable) ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		if (EnumHasAllFlags(UEFlags, TexCreate_Memoryless) && InDevice.GetDeviceMemoryManager().SupportsMemoryless())
		{
			UsageFlags |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
			// Remove the transfer and sampled bits, as they are incompatible with the transient bit.
			UsageFlags &= ~(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
		}
	}
	else if (EnumHasAnyFlags(UEFlags, TexCreate_DepthStencilResolveTarget))
	{
		UsageFlags |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}
	else if (EnumHasAnyFlags(UEFlags, TexCreate_ResolveTargetable))
	{
		UsageFlags |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}
	else if (InDevice.GetOptionalExtensions().HasEXTHostImageCopy
		&& (NumSamples <= 1)
		&& !EnumHasAnyFlags(UEFlags, TexCreate_External | TexCreate_ReservedResource)
		&& FormatSupportsHostImageTransfer(InDevice, Format, Tiling))
	{
		// non-targets can be initialized using host transfers when the format advertises VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT
		UsageFlags |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
	}

	if (EnumHasAnyFlags(UEFlags, TexCreate_Foveation) && ValidateShadingRateDataType())
	{
		if (GRHIVariableRateShadingImageDataType == VRSImage_Palette)
		{
			UsageFlags |= VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
		}

		if (GRHIVariableRateShadingImageDataType == VRSImage_Fractional)
		{
			UsageFlags |= VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT;
		}
	}

	if (EnumHasAnyFlags(UEFlags, TexCreate_UAV))
	{
		//cannot have the storage bit on a memoryless texture
		ensure(!EnumHasAnyFlags(UEFlags, TexCreate_Memoryless));
		UsageFlags |= VK_IMAGE_USAGE_STORAGE_BIT;
	}

	return UsageFlags;
}



void FVulkanTexture::GenerateImageCreateInfo(
	FImageCreateInfo& OutImageCreateInfo,
	FVulkanDevice& InDevice,
	const FRHITextureDesc& InDesc,
	VkFormat* OutStorageFormat,
	VkFormat* OutViewFormat,
	bool bForceLinearTexture,
	bool bIsTransientResource)
{
	const VkPhysicalDeviceProperties& DeviceProperties = InDevice.GetDeviceProperties();
	// Volumes the device rejects are stored in the decoded format, so memory requirements and views follow it.
	const EPixelFormat StoredFormat = (InDesc.IsTexture3D() && InDevice.RequiresVolumeDecode(InDesc.Format)) ? FVulkanDevice::GetVolumeDecodedFormat(InDesc.Format) : InDesc.Format;
	const FPixelFormatInfo& FormatInfo = GPixelFormats[StoredFormat];
	VkFormat TextureFormat = (VkFormat)FormatInfo.PlatformFormat;

	const ETextureCreateFlags UEFlags = InDesc.Flags;
	if(EnumHasAnyFlags(UEFlags, TexCreate_CPUReadback))
	{
		bForceLinearTexture = true;
	}

	// Works arround an AMD driver bug where InterlockedMax() on a R32 Texture2D ends up with incorrect memory order swizzling
	if (IsRHIDeviceAMD() && (InDesc.Format == PF_R32_UINT && UEFlags == (TexCreate_ShaderResource | TexCreate_UAV | TexCreate_AtomicCompatible)))
	{
		bForceLinearTexture = true;
	}

	checkf(TextureFormat != VK_FORMAT_UNDEFINED, TEXT("PixelFormat %d, is not supported for images"), (int32)InDesc.Format);
	VkImageCreateInfo& ImageCreateInfo = OutImageCreateInfo.ImageCreateInfo;
	ZeroVulkanStruct(ImageCreateInfo, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
	if (bIsTransientResource)
	{
		ImageCreateInfo.flags |= VK_IMAGE_CREATE_ALIAS_BIT;
	}

	const VkImageViewType ResourceType = UETextureDimensionToVkImageViewType(InDesc.Dimension);
	switch(ResourceType)
	{
	case VK_IMAGE_VIEW_TYPE_1D:
		ImageCreateInfo.imageType = VK_IMAGE_TYPE_1D;
		check((uint32)InDesc.Extent.X <= DeviceProperties.limits.maxImageDimension1D);
		break;
	case VK_IMAGE_VIEW_TYPE_CUBE:
	case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
		check(InDesc.Extent.X == InDesc.Extent.Y);
		check((uint32)InDesc.Extent.X <= DeviceProperties.limits.maxImageDimensionCube);
		check((uint32)InDesc.Extent.Y <= DeviceProperties.limits.maxImageDimensionCube);
		ImageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
		break;
	case VK_IMAGE_VIEW_TYPE_2D:
	case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
		check((uint32)InDesc.Extent.X <= DeviceProperties.limits.maxImageDimension2D);
		check((uint32)InDesc.Extent.Y <= DeviceProperties.limits.maxImageDimension2D);
		ImageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
		break;
	case VK_IMAGE_VIEW_TYPE_3D:
		check((uint32)InDesc.Extent.Y <= DeviceProperties.limits.maxImageDimension3D);
		ImageCreateInfo.imageType = VK_IMAGE_TYPE_3D;
		break;
	default:
		checkf(false, TEXT("Unhandled image type %d"), (int32)ResourceType);
		break;
	}

	// A decoded volume is sRGB only if its source format has an sRGB variant (EAC doesn't).
	const bool bSRGBStorage = EnumHasAllFlags(UEFlags, TexCreate_SRGB) && (StoredFormat == InDesc.Format || UEToVkTextureFormat(InDesc.Format, true) != UEToVkTextureFormat(InDesc.Format, false));
	VkFormat srgbFormat = UEToVkTextureFormat(StoredFormat, bSRGBStorage);
	VkFormat nonSrgbFormat = UEToVkTextureFormat(StoredFormat, false);

	ImageCreateInfo.format = EnumHasAnyFlags(UEFlags, TexCreate_UAV) ? nonSrgbFormat : srgbFormat;

	checkf(ImageCreateInfo.format != VK_FORMAT_UNDEFINED, TEXT("Pixel Format %d not defined!"), (int32)InDesc.Format);
	if (OutViewFormat)
	{
		*OutViewFormat = srgbFormat;
	}
	if (OutStorageFormat)
	{
		*OutStorageFormat = nonSrgbFormat;
	}

	ImageCreateInfo.extent.width = InDesc.Extent.X;
	ImageCreateInfo.extent.height = InDesc.Extent.Y;
	ImageCreateInfo.extent.depth = ResourceType == VK_IMAGE_VIEW_TYPE_3D ? InDesc.Depth : 1;
	ImageCreateInfo.mipLevels = InDesc.NumMips;
	const uint32 LayerCount = (ResourceType == VK_IMAGE_VIEW_TYPE_CUBE || ResourceType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) ? 6 : 1;
	ImageCreateInfo.arrayLayers = InDesc.ArraySize * LayerCount;
	check(ImageCreateInfo.arrayLayers <= DeviceProperties.limits.maxImageArrayLayers);

	if (ResourceType == VK_IMAGE_VIEW_TYPE_CUBE || ResourceType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
	{
		ImageCreateInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	}

	if (EnumHasAnyFlags(UEFlags, TexCreate_ReservedResource))
	{
		ImageCreateInfo.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT; // no VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT yet since only TexCreate_ImmediateCommit is supported
	}

	const bool bHasUAVFormat = (InDesc.UAVFormat != PF_Unknown && InDesc.UAVFormat != InDesc.Format);
	const bool bNeedsMutableFormat = (EnumHasAllFlags(UEFlags, TexCreate_SRGB) || (InDesc.Format == PF_R64_UINT) || bHasUAVFormat || !InDesc.AliasableFormats.IsEmpty());
	if (bNeedsMutableFormat)
	{
		if (InDevice.GetOptionalExtensions().HasKHRImageFormatList)
		{
			VkImageFormatListCreateInfoKHR& ImageFormatListCreateInfo = OutImageCreateInfo.ImageFormatListCreateInfo;
			ZeroVulkanStruct(ImageFormatListCreateInfo, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR);
			ImageFormatListCreateInfo.pNext = ImageCreateInfo.pNext;
			ImageCreateInfo.pNext = &ImageFormatListCreateInfo;

			// Allow non-SRGB views to be created for SRGB textures
			if (EnumHasAllFlags(UEFlags, TexCreate_SRGB) && (nonSrgbFormat != srgbFormat))
			{
				OutImageCreateInfo.FormatsUsed.Add(nonSrgbFormat);
				OutImageCreateInfo.FormatsUsed.Add(srgbFormat);
			}

			// Make it possible to create R32G32 views of R64 images for utilities like clears
			if (InDesc.Format == PF_R64_UINT)
			{
				OutImageCreateInfo.FormatsUsed.AddUnique(nonSrgbFormat);
				OutImageCreateInfo.FormatsUsed.AddUnique(UEToVkTextureFormat(PF_R32G32_UINT, false));
			}

			if (bHasUAVFormat)
			{
				OutImageCreateInfo.FormatsUsed.AddUnique(nonSrgbFormat);
				OutImageCreateInfo.FormatsUsed.AddUnique(UEToVkTextureFormat(InDesc.UAVFormat, false));
			}

			for (EPixelFormat AliasPixelFormat : InDesc.AliasableFormats)
			{
				const VkFormat AliasFormat = UEToVkTextureFormat(AliasPixelFormat, false);
				if (ImageCreateInfo.format != AliasFormat)
				{
					OutImageCreateInfo.FormatsUsed.AddUnique(AliasFormat);
				}
			}

			ImageFormatListCreateInfo.pViewFormats = OutImageCreateInfo.FormatsUsed.GetData();
			ImageFormatListCreateInfo.viewFormatCount = OutImageCreateInfo.FormatsUsed.Num();
		}

		ImageCreateInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
		if (bHasUAVFormat && IsAnyBlockCompressedPixelFormat(StoredFormat) && !IsAnyBlockCompressedPixelFormat(InDesc.UAVFormat))
		{
			ImageCreateInfo.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
		}
	}

	if ((ImageCreateInfo.imageType == VK_IMAGE_TYPE_3D) && !EnumHasAnyFlags(UEFlags, TexCreate_ReservedResource))
	{
		ImageCreateInfo.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
	}

	if (InDevice.GetOptionalExtensions().HasEXTFragmentDensityMapOffset && GRHISupportsVariableRateShadingImageOffsets)
	{
		ImageCreateInfo.flags |= VK_IMAGE_CREATE_FRAGMENT_DENSITY_MAP_OFFSET_BIT_EXT;
	}

	ImageCreateInfo.tiling = bForceLinearTexture ? VK_IMAGE_TILING_LINEAR : GVulkanViewTypeTilingMode[ResourceType];
	if (EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable | TexCreate_DepthStencilResolveTarget))
	{
		ImageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	}

	ImageCreateInfo.usage = GetUsageFlagsFromCreateFlags(InDevice, UEFlags, ImageCreateInfo.format, ImageCreateInfo.tiling, InDesc.NumSamples);

	if (EnumHasAnyFlags(UEFlags, TexCreate_External))
	{
		VkExternalMemoryImageCreateInfoKHR& ExternalMemImageCreateInfo = OutImageCreateInfo.ExternalMemImageCreateInfo;
		ZeroVulkanStruct(ExternalMemImageCreateInfo, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO_KHR);
#if PLATFORM_WINDOWS
		ExternalMemImageCreateInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT_KHR;
#else
	    ExternalMemImageCreateInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR;
#endif
		ExternalMemImageCreateInfo.pNext = ImageCreateInfo.pNext;
    	ImageCreateInfo.pNext = &ExternalMemImageCreateInfo;
	}

	//#todo-rco: If using CONCURRENT, make sure to NOT do so on render targets as that kills DCC compression
	ImageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ImageCreateInfo.queueFamilyIndexCount = 0;
	ImageCreateInfo.pQueueFamilyIndices = nullptr;

	uint8 NumSamples = InDesc.NumSamples;
	if (ImageCreateInfo.tiling == VK_IMAGE_TILING_LINEAR && NumSamples > 1)
	{
		UE_LOGF(LogVulkanRHI, Warning, "Not allowed to create Linear textures with %d samples, reverting to 1 sample", NumSamples);
		NumSamples = 1;
	}

	switch (NumSamples)
	{
	case 1:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		break;
	case 2:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_2_BIT;
		break;
	case 4:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_4_BIT;
		break;
	case 8:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_8_BIT;
		break;
	case 16:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_16_BIT;
		break;
	case 32:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_32_BIT;
		break;
	case 64:
		ImageCreateInfo.samples = VK_SAMPLE_COUNT_64_BIT;
		break;
	default:
		checkf(0, TEXT("Unsupported number of samples %d"), NumSamples);
		break;
	}

	FVulkanPlatform::SetImageMemoryRequirementWorkaround(ImageCreateInfo);

	const VkFormatProperties& FormatProperties = InDevice.GetFormatProperties(ImageCreateInfo.format);
	const VkFormatFeatureFlags FormatFlags = ImageCreateInfo.tiling == VK_IMAGE_TILING_LINEAR ? 
		FormatProperties.linearTilingFeatures : 
		FormatProperties.optimalTilingFeatures;

	if (!VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
	{
		// Some formats don't support sampling and that's ok, we'll use a STORAGE_IMAGE
		check(EnumHasAnyFlags(UEFlags, TexCreate_UAV | TexCreate_CPUReadback));
		ImageCreateInfo.usage &= ~VK_IMAGE_USAGE_SAMPLED_BIT;
	}

	if (bHasUAVFormat)
	{
		const VkFormat UAVFormat = UEToVkTextureFormat(InDesc.UAVFormat, false);
		const VkFormatProperties& UAVFormatProperties = InDevice.GetFormatProperties(UAVFormat);
		const VkFormatFeatureFlags UAVFormatFlags = ImageCreateInfo.tiling == VK_IMAGE_TILING_LINEAR ?
			UAVFormatProperties.linearTilingFeatures :
			UAVFormatProperties.optimalTilingFeatures;

		ensure((UAVFormatFlags & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0);
	}

	if (!VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
	{
		ensureMsgf((ImageCreateInfo.usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0 || bHasUAVFormat,
			TEXT("VulkanTexture: Format %s (VkFormat %d, %dx%d) lacks VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT for UAV texture"),
			GPixelFormats[InDesc.Format].Name, (int32)ImageCreateInfo.format, InDesc.Extent.X, InDesc.Extent.Y);
		if (bHasUAVFormat)
		{
			ImageCreateInfo.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
		}
		else
		{
			ImageCreateInfo.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
		}
	}

	if (!VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
	{
		ensure((ImageCreateInfo.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0);
		ImageCreateInfo.usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}

	if (!VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
	{
		ensure((ImageCreateInfo.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0);
		ImageCreateInfo.usage &= ~VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}

	if (!VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_TRANSFER_SRC_BIT))
	{
		// this flag is used unconditionally, strip it without warnings 
		ImageCreateInfo.usage &= ~VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	}
		
	if (!VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
	{
		// this flag is used unconditionally, strip it without warnings 
		ImageCreateInfo.usage &= ~VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}

	ZeroVulkanStruct(OutImageCreateInfo.CompressionControl, VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT);
	OutImageCreateInfo.CompressionFixedRateFlags = 0;

	const bool bDisableCombinedDepthStencilCompression =
		(GVulkanDepthStencilForceStorageBit != 0 || FVulkanPlatform::RequiresDisableDepthStencilCompression())
		&& EnumHasAnyFlags(UEFlags, TexCreate_DepthStencilTargetable)
		&& (TextureFormat != VK_FORMAT_D16_UNORM && TextureFormat != VK_FORMAT_D32_SFLOAT)
		&& !EnumHasAnyFlags(UEFlags, TexCreate_Memoryless)
		&& !VKHasAnyFlags(ImageCreateInfo.usage, VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);

	bool bAppliedDepthStencilCompressionOptOut = false;
	if (bDisableCombinedDepthStencilCompression && InDevice.GetOptionalExtensions().HasEXTImageCompressionControl)
	{
		VkImageCompressionControlEXT& CompressionControl = OutImageCreateInfo.CompressionControl;
		CompressionControl = VkImageCompressionControlEXT{ VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT };
		CompressionControl.flags = VK_IMAGE_COMPRESSION_DISABLED_EXT;

		VkImageCompressionPropertiesEXT ImageCompressionProperties{ VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT };
		VkImageFormatProperties2 ImageFormatProperties{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
		ImageFormatProperties.pNext = &ImageCompressionProperties;

		VkPhysicalDeviceImageFormatInfo2 ImageFormatInfo{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2 };
		ImageFormatInfo.pNext = &CompressionControl;
		ImageFormatInfo.format = ImageCreateInfo.format;
		ImageFormatInfo.type = ImageCreateInfo.imageType;
		ImageFormatInfo.tiling = ImageCreateInfo.tiling;
		ImageFormatInfo.usage = ImageCreateInfo.usage;
		ImageFormatInfo.flags = ImageCreateInfo.flags;

		if (VulkanRHI::vkGetPhysicalDeviceImageFormatProperties2(InDevice.GetPhysicalHandle(), &ImageFormatInfo, &ImageFormatProperties) == VK_SUCCESS)
		{
			CompressionControl.pNext = ImageCreateInfo.pNext;
			ImageCreateInfo.pNext = &CompressionControl;
			bAppliedDepthStencilCompressionOptOut = true;
		}
	}

	if (bDisableCombinedDepthStencilCompression && !bAppliedDepthStencilCompressionOptOut)
	{
		const bool bMultisampleStorageValid = (ImageCreateInfo.samples == VK_SAMPLE_COUNT_1_BIT)
			|| (InDevice.GetPhysicalDeviceFeatures().Core_1_0.shaderStorageImageMultisample != VK_FALSE);
		if (bMultisampleStorageValid && VKHasAnyFlags(FormatFlags, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
		{
			VkImageFormatProperties StorageImageFormatProperties{};
			if (VulkanRHI::vkGetPhysicalDeviceImageFormatProperties(
					InDevice.GetPhysicalHandle(),
					ImageCreateInfo.format,
					ImageCreateInfo.imageType,
					ImageCreateInfo.tiling,
					ImageCreateInfo.usage | VK_IMAGE_USAGE_STORAGE_BIT,
					ImageCreateInfo.flags,
					&StorageImageFormatProperties) == VK_SUCCESS)
			{
				ImageCreateInfo.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
				bAppliedDepthStencilCompressionOptOut = true;
			}
		}
	}

	// Avoid ARM Mali SM5 AFRC explicit fixed-rate compression faults on deferred/post-process targets (e.g. Mali-G710/G715 CSF).
	const bool bAllowLossyCompression = (InDevice.GetVendorId() != EGpuVendorId::Arm) || (GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5);
	if (!bAppliedDepthStencilCompressionOptOut && bAllowLossyCompression && EnumHasAnyFlags(InDesc.Flags, TexCreate_LossyCompression | TexCreate_LossyCompressionLowBitrate) && InDevice.GetOptionalExtensions().HasEXTImageCompressionControl)
	{
		VkImageCompressionControlEXT& CompressionControl = OutImageCreateInfo.CompressionControl;
		CompressionControl = VkImageCompressionControlEXT{ VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT };
		CompressionControl.flags = VK_IMAGE_COMPRESSION_FIXED_RATE_DEFAULT_EXT;

		VkImageCompressionPropertiesEXT ImageCompressionProperties{ VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT };
		VkImageFormatProperties2 ImageFormatProperties{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
		ImageFormatProperties.pNext = &ImageCompressionProperties;

		VkPhysicalDeviceImageFormatInfo2 ImageFormatInfo{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2 };
		ImageFormatInfo.pNext = &CompressionControl;
		ImageFormatInfo.format = ImageCreateInfo.format;
		ImageFormatInfo.type = ImageCreateInfo.imageType;
		ImageFormatInfo.tiling = ImageCreateInfo.tiling;
		ImageFormatInfo.usage = ImageCreateInfo.usage;
		ImageFormatInfo.flags = ImageCreateInfo.flags;

		if (VulkanRHI::vkGetPhysicalDeviceImageFormatProperties2(InDevice.GetPhysicalHandle(), &ImageFormatInfo, &ImageFormatProperties) == VK_SUCCESS)
		{
			if (ImageCompressionProperties.imageCompressionFlags == VK_IMAGE_COMPRESSION_FIXED_RATE_EXPLICIT_EXT)
			{
				CompressionControl.pNext = ImageCreateInfo.pNext;
				ImageCreateInfo.pNext = &CompressionControl;

				if (EnumHasAllFlags(InDesc.Flags, TexCreate_LossyCompressionLowBitrate) && ImageCompressionProperties.imageCompressionFixedRateFlags)
				{
					CompressionControl.flags = VK_IMAGE_COMPRESSION_FIXED_RATE_EXPLICIT_EXT;
					OutImageCreateInfo.CompressionFixedRateFlags = 1 << FMath::CountTrailingZeros(ImageCompressionProperties.imageCompressionFixedRateFlags);
					CompressionControl.compressionControlPlaneCount = 1;
					CompressionControl.pFixedRateFlags = &OutImageCreateInfo.CompressionFixedRateFlags;
				}
			}
		}
	}

	if (InDevice.HasMultipleQueues() && (GVulkanAllowConcurrentImage != 0))
	{
		ImageCreateInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
		ImageCreateInfo.queueFamilyIndexCount = InDevice.GetActiveQueueFamilies().Num();
		ImageCreateInfo.pQueueFamilyIndices = (uint32_t*)InDevice.GetActiveQueueFamilies().GetData();
	}
	else
	{
		ImageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	}
}

void FVulkanTexture::InternalMoveSurface(FVulkanDevice& InDevice, FVulkanCommandListContext& Context, VulkanRHI::FVulkanAllocation& DestAllocation)
{
	FImageCreateInfo ImageCreateInfo;
	const FRHITextureDesc& Desc = GetDesc();
	FVulkanTexture::GenerateImageCreateInfo(ImageCreateInfo, InDevice, Desc, &StorageFormat, &ViewFormat);

	VkImage MovedImage;
	VERIFYVULKANRESULT(VulkanRHI::vkCreateImage(InDevice.GetHandle(), &ImageCreateInfo.ImageCreateInfo, VULKAN_CPU_ALLOCATOR, &MovedImage));
	checkf(Tiling == ImageCreateInfo.ImageCreateInfo.tiling, TEXT("Move has changed image tiling:  before [%s] != after [%s]"), VK_TYPE_TO_STRING(VkImageTiling, Tiling), VK_TYPE_TO_STRING(VkImageTiling, ImageCreateInfo.ImageCreateInfo.tiling));

	const ETextureCreateFlags UEFlags = Desc.Flags;
	const bool bRenderTarget = EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable);
	const bool bCPUReadback = EnumHasAnyFlags(UEFlags, TexCreate_CPUReadback);
	const bool bMemoryless = EnumHasAnyFlags(UEFlags, TexCreate_Memoryless);
	const bool bExternal = EnumHasAnyFlags(UEFlags, TexCreate_External);
	checkf(!bCPUReadback, TEXT("Move of CPUReadback surfaces not currently supported.   UEFlags=0x%x"), (int32)UEFlags);
	checkf(!bMemoryless || !InDevice.GetDeviceMemoryManager().SupportsMemoryless(), TEXT("Move of Memoryless surfaces not currently supported.   UEFlags=0x%x"), (int32)UEFlags);
	checkf(!bExternal, TEXT("Move of external memory not supported. UEFlags=0x%x"), (int32)UEFlags);

#if UE_BUILD_DEBUG || UE_BUILD_DEVELOPMENT
	// This shouldn't change
	VkMemoryRequirements MovedMemReqs;
	VulkanRHI::vkGetImageMemoryRequirements(InDevice.GetHandle(), MovedImage, &MovedMemReqs);
	checkf((MemoryRequirements.alignment == MovedMemReqs.alignment), TEXT("Memory requirements changed: alignment %d -> %d"), (int32)MemoryRequirements.alignment, (int32)MovedMemReqs.alignment);
	checkf((MemoryRequirements.size == MovedMemReqs.size), TEXT("Memory requirements changed: size %d -> %d"), (int32)MemoryRequirements.size, (int32)MovedMemReqs.size);
	checkf((MemoryRequirements.memoryTypeBits == MovedMemReqs.memoryTypeBits), TEXT("Memory requirements changed: memoryTypeBits %d -> %d"), (int32)MemoryRequirements.memoryTypeBits, (int32)MovedMemReqs.memoryTypeBits);
#endif // UE_BUILD_DEBUG || UE_BUILD_DEVELOPMENT

	DestAllocation.BindImage(&InDevice, MovedImage);

	// Copy Original -> Moved
	FVulkanCommandBuffer& CommandBuffer = Context.GetCommandBuffer();
	VkCommandBuffer CommandBufferHandle = CommandBuffer.GetHandle();
	ensure(CommandBuffer.IsOutsideRenderPass());

	{
		const uint32 NumberOfArrayLevels = GetNumberOfArrayLevels();
		const VkImageSubresourceRange FullSubresourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(FVulkanPipelineBarrier::GetPhysicalBarrierAspectMask(*this));

		const ERHIAccess OriginalAccess = GetTrackedAccess_Unsafe();
		const VkImageLayout OriginalLayout = FVulkanPipelineBarrier::GetLayoutForRHIAccess(*this, OriginalAccess);

		// Transition to copying layouts
		{
			FVulkanPipelineBarrier Barrier;
			Barrier.AddImageLayoutTransition(Image, OriginalLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, FullSubresourceRange);
			Barrier.AddImageLayoutTransition(MovedImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, FullSubresourceRange);
			Barrier.Execute(&CommandBuffer);
		}
		{
			VkImageCopy Regions[MAX_TEXTURE_MIP_COUNT];
			check(Desc.NumMips <= MAX_TEXTURE_MIP_COUNT);
			FMemory::Memzero(Regions);
			for (uint32 i = 0; i < Desc.NumMips; ++i)
			{
				VkImageCopy& Region = Regions[i];
				Region.extent.width = FMath::Max(1, Desc.Extent.X >> i);
				Region.extent.height = FMath::Max(1, Desc.Extent.Y >> i);
				Region.extent.depth = FMath::Max(1, Desc.Depth >> i);
				Region.srcSubresource.aspectMask = FullAspectMask;
				Region.dstSubresource.aspectMask = FullAspectMask;
				Region.srcSubresource.baseArrayLayer = 0;
				Region.dstSubresource.baseArrayLayer = 0;
				Region.srcSubresource.layerCount = NumberOfArrayLevels;
				Region.dstSubresource.layerCount = NumberOfArrayLevels;
				Region.srcSubresource.mipLevel = i;
				Region.dstSubresource.mipLevel = i;
			}

			VulkanRHI::vkCmdCopyImage(CommandBufferHandle,
				Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				MovedImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				Desc.NumMips, &Regions[0]);
		}

		// Put the destination image in exactly the same layout the original image was
		{
			FVulkanPipelineBarrier Barrier;
			Barrier.AddImageLayoutTransition(Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, OriginalLayout, FullSubresourceRange);
			Barrier.AddImageLayoutTransition(MovedImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, OriginalLayout, FullSubresourceRange);
			Barrier.Execute(&CommandBuffer);
		}
	}

	{
		check(Image != VK_NULL_HANDLE);
		InDevice.NotifyDeletedImage(Image, bRenderTarget);
		InDevice.GetDeferredDeletionQueue().EnqueueResource(FVulkanDeferredDeletionQueue::EType::Image, Image);

		if (GVulkanLogDefrag)
		{
			FGenericPlatformMisc::LowLevelOutputDebugStringf(TEXT("** MOVE IMAGE %p -> %p\n"), Image, MovedImage);
		}
	}

	Image = MovedImage;
}

void FVulkanTexture::DestroySurface()
{
	const bool bIsLocalOwner = (ImageOwnerType == EImageOwnerType::LocalOwner);
	const bool bHasExternalOwner = (ImageOwnerType == EImageOwnerType::ExternalOwner);

	if (CpuReadbackBuffer)
	{
		Device->GetDeferredDeletionQueue().EnqueueResource(FVulkanDeferredDeletionQueue::EType::Buffer, CpuReadbackBuffer->Buffer);
		Device->GetMemoryManager().FreeVulkanAllocation(Allocation);
		delete CpuReadbackBuffer;

	}
	else if (bIsLocalOwner || bHasExternalOwner)
	{
		const bool bRenderTarget = EnumHasAnyFlags(GetDesc().Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable | TexCreate_Foveation);
		Device->NotifyDeletedImage(Image, bRenderTarget);

		if (bIsLocalOwner)
		{
			// If we don't own the allocation, it's transient memory not included in stats
			if (Allocation.HasAllocation())
			{
				VulkanTextureDestroyed(GetDesc(), Allocation.Size);
			}

			if (Image != VK_NULL_HANDLE)
			{
				Device->GetDeferredDeletionQueue().EnqueueResource(FVulkanDeferredDeletionQueue::EType::Image, Image);

				if (ReservedResourceData)
				{
					check(!Allocation.HasAllocation());
					CommitReservedResource(0);
					VulkanTextureDestroyed(GetDesc(), MemoryRequirements.size);
				}
				else if (Allocation.HasAllocation())
				{
					Device->GetMemoryManager().FreeVulkanAllocation(Allocation);
				}

				Image = VK_NULL_HANDLE;
			}
		}
		else
		{
			Image = VK_NULL_HANDLE;
			if (ExternalImageDeleteCallbackInfo.Function)
			{
				ExternalImageDeleteCallbackInfo.Function(ExternalImageDeleteCallbackInfo.UserData);
			}
		}

		ImageOwnerType = EImageOwnerType::None;
	}
}


void FVulkanTexture::InvalidateMappedMemory()
{
	Allocation.InvalidateMappedMemory(Device);

}
void* FVulkanTexture::GetMappedPointer()
{
	return Allocation.GetMappedPointer(Device);
}

#if RHI_ENABLE_RESOURCE_INFO
bool FVulkanTexture::GetResourceInfo(FRHIResourceInfo& OutResourceInfo) const
{
	OutResourceInfo = FRHIResourceInfo{};
	OutResourceInfo.Name = GetName();
	OutResourceInfo.Type = GetType();
	OutResourceInfo.VRamAllocation.AllocationSize = GetMemorySize();
	OutResourceInfo.IsTransient = Allocation.bTransient;

	return true;
}
#endif

VkDeviceMemory FVulkanTexture::GetAllocationHandle() const
{
	if (Allocation.IsValid())
	{
		return Allocation.GetDeviceMemoryHandle(Device);
	}
	else
	{
		return VK_NULL_HANDLE;
	}
}

uint64 FVulkanTexture::GetAllocationOffset() const
{
	if (Allocation.IsValid())
	{
		return Allocation.Offset;
	}
	else
	{
		return 0;
	}
}

void FVulkanTexture::GetMipStride(uint32 MipIndex, uint32& Stride)
{
	// Calculate the width of the MipMap.
	const FRHITextureDesc& Desc = GetDesc();
	const EPixelFormat PixelFormat = Desc.Format;
	const uint32 BlockSizeX = GPixelFormats[PixelFormat].BlockSizeX;
	const uint32 MipSizeX = FMath::Max<uint32>(Desc.Extent.X >> MipIndex, BlockSizeX);
	uint32 NumBlocksX = (MipSizeX + BlockSizeX - 1) / BlockSizeX;

	if (PixelFormat == PF_PVRTC2 || PixelFormat == PF_PVRTC4)
	{
		// PVRTC has minimum 2 blocks width
		NumBlocksX = FMath::Max<uint32>(NumBlocksX, 2);
	}

	const uint32 BlockBytes = GPixelFormats[PixelFormat].BlockBytes;

	Stride = NumBlocksX * BlockBytes;
}


void FVulkanTexture::GetMipSize(uint32 MipIndex, uint64& MipBytes)
{
	// Calculate the dimensions of mip-map level.
	const FRHITextureDesc& Desc = GetDesc();
	const EPixelFormat PixelFormat = Desc.Format;
	const uint32 BlockSizeX = GPixelFormats[PixelFormat].BlockSizeX;
	const uint32 BlockSizeY = GPixelFormats[PixelFormat].BlockSizeY;
	const uint32 BlockBytes = GPixelFormats[PixelFormat].BlockBytes;
	const uint32 MipSizeX = FMath::Max<uint32>(Desc.Extent.X >> MipIndex, BlockSizeX);
	const uint32 MipSizeY = FMath::Max<uint32>(Desc.Extent.Y >> MipIndex, BlockSizeY);
	uint32 NumBlocksX = (MipSizeX + BlockSizeX - 1) / BlockSizeX;
	uint32 NumBlocksY = (MipSizeY + BlockSizeY - 1) / BlockSizeY;

	if (PixelFormat == PF_PVRTC2 || PixelFormat == PF_PVRTC4)
	{
		// PVRTC has minimum 2 blocks width and height
		NumBlocksX = FMath::Max<uint32>(NumBlocksX, 2);
		NumBlocksY = FMath::Max<uint32>(NumBlocksY, 2);
	}

	// Size in bytes
	MipBytes = NumBlocksX * NumBlocksY * BlockBytes * Desc.Depth;
}

void FVulkanTexture::SetInitialImageState(FRHICommandListBase& RHICmdList, VkImageLayout InitialLayout, bool bClear, const FClearValueBinding& ClearValueBinding, bool bIsTransientResource)
{
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::SetInitialImageState"),
		[VulkanTexture = this, InitialLayout, bClear, bIsTransientResource, ClearValueBinding](FRHICommandListBase& ExecutingCmdList)
		{
			// Can't use TransferQueue as Vulkan requires that queue to also have Gfx or Compute capabilities...
			// NOTE: Transient resources' memory might have belonged to another resource earlier in the ActiveCmdBuffer, so we can't use UploadCmdBuffer
			FVulkanCommandBuffer& CommandBuffer = bIsTransientResource ?
				FVulkanCommandListContext::Get(ExecutingCmdList).GetCommandBuffer() :
				FVulkanUploadContext::Get(ExecutingCmdList).GetCommandBuffer();
			ensure(CommandBuffer.IsOutsideRenderPass());

			VkImageSubresourceRange SubresourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(FVulkanPipelineBarrier::GetPhysicalBarrierAspectMask(*VulkanTexture));

			VkImageLayout CurrentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			if (bClear && !bIsTransientResource)
			{
				{
					FVulkanPipelineBarrier Barrier;
					Barrier.AddImageLayoutTransition(VulkanTexture->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
					Barrier.Execute(&CommandBuffer);
				}

				if (VulkanTexture->GetFullAspectMask() == VK_IMAGE_ASPECT_COLOR_BIT)
				{
					VkClearColorValue Color;
					FMemory::Memzero(Color);
					Color.float32[0] = ClearValueBinding.Value.Color[0];
					Color.float32[1] = ClearValueBinding.Value.Color[1];
					Color.float32[2] = ClearValueBinding.Value.Color[2];
					Color.float32[3] = ClearValueBinding.Value.Color[3];

					VulkanRHI::vkCmdClearColorImage(CommandBuffer.GetHandle(), VulkanTexture->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Color, 1, &SubresourceRange);
				}
				else
				{
					check(VulkanTexture->IsDepthOrStencilAspect());
					VkClearDepthStencilValue Value;
					FMemory::Memzero(Value);
					Value.depth = ClearValueBinding.Value.DSValue.Depth;
					Value.stencil = ClearValueBinding.Value.DSValue.Stencil;

					VulkanRHI::vkCmdClearDepthStencilImage(CommandBuffer.GetHandle(), VulkanTexture->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Value, 1, &SubresourceRange);
				}

				CurrentLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			}

			// Use Sync2-aware post-upload/post-clear barrier so ALL consumer stages (graphics, compute, ray-tracing)
			// and access masks (including GENERAL, SHADER_READ_ONLY_OPTIMAL, and TRANSFER_DST_OPTIMAL after a clear)
			// have complete memory dependencies even when InitialLayout == TRANSFER_DST_OPTIMAL.
			const bool bClearedToTransferDst = (CurrentLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			if (InitialLayout != VK_IMAGE_LAYOUT_UNDEFINED && (InitialLayout != CurrentLayout || bClearedToTransferDst))
			{
				FVulkanPipelineBarrier Barrier;
				VkImageMemoryBarrier2& ImgBarrier = Barrier.ImageBarriers.AddZeroed_GetRef();
				ImgBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
				ImgBarrier.pNext = nullptr;
				if (bClearedToTransferDst)
				{
					ImgBarrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
					ImgBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
				}
				else
				{
					ImgBarrier.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
					ImgBarrier.srcAccessMask = VK_ACCESS_2_NONE;
				}
				const bool bIsDepthStencilAttachment = VulkanTexture->IsDepthOrStencilAspect()
					&& VKHasAnyFlags(VulkanTexture->ImageUsageFlags, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
				VkImageLayout ResolvedDstLayout = InitialLayout;
				if (bIsDepthStencilAttachment && !VulkanTexture->Device->SupportsParallelRendering())
				{
					ResolvedDstLayout = VulkanRHI::GetMergedDepthStencilLayout(ResolvedDstLayout, ResolvedDstLayout);
				}
				ImgBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
				ImgBarrier.dstAccessMask = GetDstAccessMaskForImageLayout(ResolvedDstLayout, bIsDepthStencilAttachment);
				ImgBarrier.oldLayout = CurrentLayout;
				ImgBarrier.newLayout = ResolvedDstLayout;
				ImgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				ImgBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				ImgBarrier.image = VulkanTexture->Image;
				ImgBarrier.subresourceRange = SubresourceRange;
				Barrier.Execute(&CommandBuffer);
			}
		});
}

TArray<VkSparseMemoryBind> FVulkanTexture::CommitReservedResource(uint64 RequiredCommitSizeInBytes)
{
	checkf((RequiredCommitSizeInBytes == UINT64_MAX) || (RequiredCommitSizeInBytes == 0), TEXT("Only full resource commits are supported for images."));
	checkf(ReservedResourceData, TEXT("CommitReservedResource called on a resource without any ReservedResourceData.  Resource needs to be created with the ReservedResource flag."));

	const bool bMergeConsecutiveBindings = CVarVulkanSparseImageMergeBindings.GetValueOnAnyThread() != 0;

	const uint64 SparseBlockSize = (uint64)CVarVulkanSparseImageAllocSizeMB.GetValueOnAnyThread() * 1024 * 1024;
	const uint64 TileSize = GRHIGlobals.ReservedResources.TileSizeInBytes;
	RequiredCommitSizeInBytes = Align(FMath::Min<uint64>(RequiredCommitSizeInBytes, ReservedResourceData->MemoryRequirements.size), TileSize);

	// Figure out the allocation needs
	const uint64 RequiredBlockCount = Align(RequiredCommitSizeInBytes, SparseBlockSize) / SparseBlockSize;
	const uint64 CurrentBlockCount = ReservedResourceData->Allocations.Num();

	// Figure out the tile needs
	const uint64 RequiredTileCount = Align(RequiredCommitSizeInBytes, TileSize) / TileSize;
	const uint64 CurrentTileCount = ReservedResourceData->NumCommittedTiles;

	TArray<VkSparseMemoryBind> Binds;
	if (RequiredTileCount > CurrentTileCount)
	{
		VkMemoryRequirements BlockMemoryRequirements = ReservedResourceData->MemoryRequirements;
		BlockMemoryRequirements.size = SparseBlockSize;

		// Make sure we will have all the memory we need
		ReservedResourceData->Allocations.Reserve(RequiredBlockCount);
		for (uint64 BlockCount = CurrentBlockCount; BlockCount < RequiredBlockCount; BlockCount++)
		{
			const uint32 BlockSize = (BlockCount == ReservedResourceData->BlockCount - 1) ? ReservedResourceData->LastBlockSize : SparseBlockSize;
			FVulkanReservedResourceData::FSparseAllocation& NewBlockAlloc = ReservedResourceData->Allocations.AddDefaulted_GetRef();
			if (!Device->GetMemoryManager().AllocateImageMemory(
				NewBlockAlloc.Allocation, nullptr, BlockMemoryRequirements,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VulkanRHI::EVulkanAllocationMetaImageOther,
				false, __FILE__, __LINE__))
			{
				Device->GetMemoryManager().HandleOOM();
			}
			NewBlockAlloc.ResourceOffset = BlockCount * SparseBlockSize;
		}

		// Bind all the individual tiles
		Binds.Reserve(RequiredTileCount - CurrentTileCount);
		uint32 LastAllocIndex = MAX_uint32;
		for (uint64 TileCount = CurrentTileCount; TileCount < RequiredTileCount; TileCount++)
		{
			const uint32 TileOffset = (TileCount * TileSize);

			const uint32 AllocIndex = TileOffset / SparseBlockSize;
			const FVulkanReservedResourceData::FSparseAllocation& SparseAlloc = ReservedResourceData->Allocations[AllocIndex];

			if (bMergeConsecutiveBindings && !Binds.IsEmpty() && (LastAllocIndex == AllocIndex))
			{
				Binds.Last().size += TileSize;
			}
			else
			{
				VkSparseMemoryBind& NewBind = Binds.AddZeroed_GetRef();
				NewBind.size = TileSize;
				NewBind.memory = SparseAlloc.Allocation.GetDeviceMemoryHandle(Device);
				NewBind.memoryOffset = SparseAlloc.Allocation.Offset + TileOffset - SparseAlloc.ResourceOffset;
				NewBind.resourceOffset = TileOffset;
			}

			LastAllocIndex = AllocIndex;
		}

		const int64 CommitDeltaInBytes = TileSize * (RequiredTileCount - CurrentTileCount);
		UE::RHICore::UpdateReservedResourceStatsOnCommit(CommitDeltaInBytes, false /* bBuffer */, true /* bCommitting */);
	}
	else if (RequiredTileCount < CurrentTileCount)
	{
		if (bMergeConsecutiveBindings)
		{
			VkSparseMemoryBind& NewBind = Binds.AddZeroed_GetRef();
			NewBind.size = (CurrentTileCount - RequiredTileCount) * TileSize;
			NewBind.memory = VK_NULL_HANDLE;
			NewBind.memoryOffset = 0;
			NewBind.resourceOffset = (RequiredTileCount * TileSize);
		}
		else
		{
			for (int64 TileIndex = CurrentTileCount - 1; TileIndex >= (int64)RequiredTileCount; TileIndex--)
			{
				VkSparseMemoryBind& NewBind = Binds.AddZeroed_GetRef();
				NewBind.size = TileSize;
				NewBind.memory = VK_NULL_HANDLE;
				NewBind.memoryOffset = 0;
				NewBind.resourceOffset = (TileIndex * TileSize);
			}
		}

		// Free up unused blocks (deletion is deferred, don't have to wait for binds to be submitted)
		while (ReservedResourceData->Allocations.Num() > RequiredBlockCount)
		{
			ReservedResourceData->Allocations.Last().Allocation.Free(*Device);
			ReservedResourceData->Allocations.Pop();
		}

		const int64 CommitDeltaInBytes = TileSize * (CurrentTileCount - RequiredTileCount);
		UE::RHICore::UpdateReservedResourceStatsOnCommit(CommitDeltaInBytes, false /* bBuffer */, false /* bCommitting */);
	}

	ReservedResourceData->NumCommittedTiles = RequiredTileCount;
	return Binds;
}


/*-----------------------------------------------------------------------------
	Texture allocator support.
-----------------------------------------------------------------------------*/

void FVulkanDynamicRHI::RHIGetTextureMemoryStats(FTextureMemoryStats& OutStats)
{
	UE::RHICore::FillBaselineTextureMemoryStats(OutStats);

	check(Device);
	const uint64 TotalGPUMemory = Device->GetDeviceMemoryManager().GetTotalMemory(true);
	const uint64 TotalCPUMemory = Device->GetDeviceMemoryManager().GetTotalMemory(false);

	OutStats.DedicatedVideoMemory = TotalGPUMemory;
	OutStats.DedicatedSystemMemory = TotalCPUMemory;
	OutStats.SharedSystemMemory = -1;
	OutStats.TotalGraphicsMemory = TotalGPUMemory ? TotalGPUMemory : -1;

	OutStats.LargestContiguousAllocation = OutStats.StreamingMemorySize;
}

bool FVulkanDynamicRHI::RHIGetTextureMemoryVisualizeData( FColor* /*TextureData*/, int32 /*SizeX*/, int32 /*SizeY*/, int32 /*Pitch*/, int32 /*PixelSize*/ )
{
	VULKAN_SIGNAL_UNIMPLEMENTED();

	return false;
}

uint32 FVulkanDynamicRHI::RHIComputeMemorySize(FRHITexture* TextureRHI)
{
	if(!TextureRHI)
	{
		return 0;
	}

	return ResourceCast(TextureRHI)->GetMemorySize();
}

class FVulkanTextureReference : public FRHITextureReference
{
public:
	FVulkanTextureReference(FRHITexture* InReferencedTexture)
		: FRHITextureReference(InReferencedTexture)
	{
	}

#if PLATFORM_SUPPORTS_BINDLESS_RENDERING
	FVulkanTextureReference(FRHITexture* InReferencedTexture, FVulkanShaderResourceView* InBindlessView)
		: FRHITextureReference(InReferencedTexture, InBindlessView->GetBindlessHandle())
		, BindlessView(InBindlessView)
	{
	}

	TRefCountPtr<FVulkanShaderResourceView> BindlessView;
#endif
};

template<>
struct TVulkanResourceTraits<FRHITextureReference>
{
	using TConcreteType = FVulkanTextureReference;
};

FTextureReferenceRHIRef FVulkanDynamicRHI::RHICreateTextureReference(FRHICommandListBase& RHICmdList, FRHITexture* InReferencedTexture)
{
	FRHITexture* ReferencedTexture = InReferencedTexture ? InReferencedTexture : FRHITextureReference::GetDefaultTexture();

#if PLATFORM_SUPPORTS_BINDLESS_RENDERING
	// If the referenced texture is configured for bindless, make sure we also create an SRV to use for bindless.
	if (ReferencedTexture && ReferencedTexture->GetDefaultBindlessHandle().IsValid())
	{
		FShaderResourceViewRHIRef BindlessView = RHICmdList.CreateShaderResourceView(
			ReferencedTexture,
			FRHIViewDesc::CreateTextureSRV()
				.SetDimensionFromTexture(ReferencedTexture)
				.SetMipRange(0, 1));
		return new FVulkanTextureReference(ReferencedTexture, ResourceCast(BindlessView.GetReference()));
	}
#endif

	return new FVulkanTextureReference(ReferencedTexture);
}

void FVulkanDynamicRHI::RHIUpdateTextureReference(FRHICommandListBase& RHICmdList, FRHITextureReference* TextureRef, FRHITexture* InNewTexture)
{
#if PLATFORM_SUPPORTS_BINDLESS_RENDERING
	if (Device->SupportsBindless() && TextureRef && TextureRef->IsBindless())
	{
		// Workaround for a crash bug where FRHITextureReferences are deleted before this command is executed on the RHI thread.
		// Take a reference on the FRHITextureReference object to keep it alive.
		// @todo dev-pr - This should be refactored out when we eventually remove FRHITextureReference.
		TRefCountPtr<FVulkanTextureReference> Ref = ResourceCast(TextureRef);

		RHICmdList.EnqueueLambdaMultiPipe(GetEnabledRHIPipelines(), FRHICommandListBase::EThreadFence::Enabled, TEXT("FVulkanDynamicRHI::RHIUpdateTextureReference"),
			[TextureRef = MoveTemp(Ref), NewTexture = ResourceCast(InNewTexture ? InNewTexture : FRHITextureReference::GetDefaultTexture())](const FVulkanContextArray& Contexts)
			{
				FVulkanShaderResourceView* VulkanTextureRefSRV = TextureRef->BindlessView;
				FRHIDescriptorHandle DestHandle = VulkanTextureRefSRV->GetBindlessHandle();

				if (DestHandle.IsValid())
				{
					checkf(VulkanTextureRefSRV->IsInitialized(), TEXT("TextureReference should always be created with a view of the default texture at least"));

					const FRHITextureDesc& Desc = NewTexture->GetDesc();

					VulkanTextureRefSRV->Invalidate();

					FVulkanTextureViewDesc VulkanViewDesc;
					VulkanViewDesc.ViewType = NewTexture->GetViewType();
					VulkanViewDesc.AspectFlags = NewTexture->GetPartialAspectMask();
					VulkanViewDesc.UEFormat = Desc.Format;
					VulkanViewDesc.Format = NewTexture->ViewFormat;
					VulkanViewDesc.FirstMip = 0u;
					VulkanViewDesc.NumMips = FMath::Max(Desc.NumMips, (uint8)1u);
					VulkanViewDesc.ArraySliceIndex = 0u;
					VulkanViewDesc.NumArraySlices = NewTexture->GetNumberOfArrayLevels();
					VulkanViewDesc.bUseIdentitySwizzle = !NewTexture->SupportsSampling();
					VulkanViewDesc.bIsDepthStencilAttachment = NewTexture->IsDepthOrStencilAspect()
						&& VKHasAnyFlags(NewTexture->ImageUsageFlags, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
					VulkanTextureRefSRV->UpdateTextureView(Contexts, NewTexture->Image, VulkanViewDesc);
				}
			});
	}
#endif // PLATFORM_SUPPORTS_BINDLESS_RENDERING

	FDynamicRHI::RHIUpdateTextureReference(RHICmdList, TextureRef, InNewTexture);
}

/*-----------------------------------------------------------------------------
	2D texture support.
-----------------------------------------------------------------------------*/

FVulkanDynamicRHI::FCreateTextureResult FVulkanDynamicRHI::BeginCreateTextureInternal(const FRHITextureCreateDesc& CreateDesc, const FRHITransientHeapAllocation* InTransientHeapAllocation)
{
	LLM_SCOPE_VULKAN(GetMemoryTagForTextureFlags(CreateDesc.Flags));
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(CreateDesc.OwnerName, ELLMTagSet::Assets);
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(CreateDesc.GetTraceClassName(), ELLMTagSet::AssetClasses);
	UE_TRACE_METADATA_SCOPE_ASSET_FNAME(CreateDesc.DebugName, CreateDesc.GetTraceClassName(), CreateDesc.OwnerName);

	FVulkanTexture* Texture = new FVulkanTexture(*Device, CreateDesc, InTransientHeapAllocation);

	const bool bNeedsAllPlanes = Device->NeedsAllPlanes();

	if (bNeedsAllPlanes)
	{
		Texture->AllPlanesTrackedAccess[0] = CreateDesc.InitialState;
		Texture->AllPlanesTrackedAccess[1] = CreateDesc.InitialState;
	}

	const bool bIsTransientResource = (InTransientHeapAllocation != nullptr);
	const bool bIsTargetable = EnumHasAnyFlags(CreateDesc.Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable);
	const bool bDoInitialClear = VKHasAnyFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_SAMPLED_BIT) && bIsTargetable && !bIsTransientResource;

	FCreateTextureResult Result{};
	Result.Texture = Texture;
	// Use the same transition layout resolver as FVulkanPipelineBarrier and InternalLockWrite so
	// combined initial states (e.g. SRVMask | CopySrc -> GENERAL) match all subsequent barriers identically.
	Result.DefaultLayout = FVulkanPipelineBarrier::GetLayoutForRHIAccess(*Texture, CreateDesc.InitialState);
	Result.bTransientResource = bIsTransientResource;
	Result.bClear = bDoInitialClear;

	return Result;
}

FVulkanTexture* FVulkanDynamicRHI::FinalizeCreateTextureInternal(FRHICommandListBase& RHICmdList, FCreateTextureResult CreateResult)
{
	FVulkanTexture* Texture = CreateResult.Texture;
	const FRHITextureDesc& Desc = Texture->GetDesc();

	if (EnumHasAnyFlags(Desc.Flags, TexCreate_ImmediateCommit))
	{
		checkf(EnumHasAnyFlags(Desc.Flags, TexCreate_ReservedResource), TEXT("The ImmediateCommit flag can only be used on textures created with the ReservedResource flag."));

		RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::ImmediateCommit"),
			[Texture](FRHICommandListBase& ExecutingCmdList)
			{
				FVulkanCommandListContext& Context = FVulkanCommandListContext::Get(ExecutingCmdList);

				FVulkanCommitReservedResourceDesc CommitDesc;
				CommitDesc.Resource = Texture;
				CommitDesc.CommitSizeInBytes = UINT64_MAX;
				Context.GetPayload(FVulkanCommandListContext::EPhase::UpdateReservedResources).ReservedResourcesToCommit.Add(CommitDesc);
			});
	}

	if (!EnumHasAnyFlags(Desc.Flags, TexCreate_CPUReadback))
	{
		if (CreateResult.DefaultLayout != VK_IMAGE_LAYOUT_UNDEFINED || CreateResult.bClear)
		{
			Texture->SetInitialImageState(RHICmdList, CreateResult.DefaultLayout, CreateResult.bClear, Desc.ClearValue, CreateResult.bTransientResource);
		}
	}

	return Texture;
}

size_t VulkanCalculateTextureSize(FVulkanTexture* Texture)
{
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const FPixelFormatInfo& FormatInfo = GPixelFormats[Desc.Format];

	const uint32 WidthInBlocks = FMath::DivideAndRoundUp<uint32>(Desc.Extent.X, FormatInfo.BlockSizeX);
	const uint32 HeightInBlocks = FMath::DivideAndRoundUp<uint32>(Desc.Extent.Y, FormatInfo.BlockSizeY);

	const VkPhysicalDeviceLimits& Limits = Texture->Device->GetLimits();

	const size_t StagingPitch = static_cast<size_t>(WidthInBlocks) * FormatInfo.BlockBytes;
	const size_t StagingBufferSize = Align(StagingPitch * HeightInBlocks, Limits.minMemoryMapAlignment);
	return StagingBufferSize;
}

namespace UE::VulkanTexture
{
	static bool AlignUpChecked(uint64 Value, uint64 Alignment, uint64& OutAligned)
	{
		if (Alignment <= 1ull)
		{
			OutAligned = Value;
			return true;
		}
		const uint64 Rem = Value % Alignment;
		if (Rem == 0ull)
		{
			OutAligned = Value;
			return true;
		}
		const uint64 Pad = Alignment - Rem;
		if (Pad > (MAX_uint64 - Value))
		{
			return false;
		}
		OutAligned = Value + Pad;
		return true;
	}

	// Vulkan stores subresources by layer first:
	// Layer0.Mip0 -> Layer1.Mip0 -> [optional mip offset alignment] -> Layer0.Mip1 -> Layer1.Mip1
	static bool CalculateCheckedSubresourceOffset(
		const FRHITextureDesc& Desc,
		FRHITextureInitializer::FSubresourceIndex SubresourceIndex,
		uint64& OutOffset,
		uint64& OutStride,
		uint64& OutSize,
		uint64 MipOffsetAlignment = 1ull)
	{
		OutOffset = 0;
		OutStride = 0;
		OutSize = 0;

		const int32 FaceCount = Desc.IsTextureCube() ? 6 : 1;
		if (SubresourceIndex.FaceIndex < 0 || SubresourceIndex.FaceIndex >= FaceCount
			|| SubresourceIndex.ArrayIndex < 0 || SubresourceIndex.ArrayIndex >= static_cast<int32>(Desc.ArraySize)
			|| SubresourceIndex.MipIndex < 0 || SubresourceIndex.MipIndex >= static_cast<int32>(Desc.NumMips))
		{
			return false;
		}

		const uint64 LayerCount = static_cast<uint64>(FaceCount) * static_cast<uint64>(Desc.ArraySize);
		const uint64 LayerIndex = static_cast<uint64>(SubresourceIndex.FaceIndex) + static_cast<uint64>(SubresourceIndex.ArrayIndex) * static_cast<uint64>(FaceCount);

		uint64 LayerOffset = 0;
		for (int32 Index = 0; Index <= SubresourceIndex.MipIndex; Index++)
		{
			if (!AlignUpChecked(LayerOffset, MipOffsetAlignment, LayerOffset))
			{
				return false;
			}

			uint64 MipStride = 0;
			uint64 MipSize = 0;
			if (!UE::RHITextureUtils::CalculateCheckedTextureMipSize(Desc, static_cast<uint32>(Index), MipStride, MipSize))
			{
				return false;
			}

			if (Index == SubresourceIndex.MipIndex)
			{
				if (LayerIndex > 0 && MipSize > (MAX_uint64 / LayerIndex))
				{
					return false;
				}
				const uint64 AddOffset = MipSize * LayerIndex;
				if (AddOffset > (MAX_uint64 - LayerOffset))
				{
					return false;
				}
				LayerOffset += AddOffset;
				OutOffset = LayerOffset;
				OutSize = MipSize;
				OutStride = MipStride;
			}
			else
			{
				if (LayerCount > 0 && MipSize > (MAX_uint64 / LayerCount))
				{
					return false;
				}
				const uint64 AddOffset = MipSize * LayerCount;
				if (AddOffset > (MAX_uint64 - LayerOffset))
				{
					return false;
				}
				LayerOffset += AddOffset;
			}
		}

		return true;
	}

	static bool IsMultiPlanarVulkanFormat(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		if (UEFormat == PF_NV12 || UEFormat == PF_P010)
		{
			return true;
		}
		switch (PhysicalFormat)
		{
		case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
		case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
		case VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM:
		case VK_FORMAT_G8_B8R8_2PLANE_422_UNORM:
		case VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM:
		case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16:
		case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16:
		case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16:
		case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16:
		case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16:
		case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16:
		case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
		case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16:
		case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16:
		case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16:
		case VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM:
		case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM:
		case VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM:
		case VK_FORMAT_G16_B16R16_2PLANE_422_UNORM:
		case VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM:
			return true;
		default:
			return false;
		}
	}

	// Returns exact bytes per texel block transferred by vkCmdCopyBufferToImage for CopyAspect.
	// Per Vulkan spec (Depth/Stencil Copy Formats), depth-only copies of D32_SFLOAT_S8_UINT transfer 4 bytes/texel
	// (float32 depth), D16_UNORM_S8_UINT depth transfers 2 bytes/texel, and stencil-only copies transfer 1 byte/texel.
	static uint32 GetPhysicalFormatBlockBytes(EPixelFormat UEFormat, VkFormat PhysicalFormat, VkImageAspectFlags CopyAspect = VK_IMAGE_ASPECT_COLOR_BIT)
	{
		if (CopyAspect == VK_IMAGE_ASPECT_STENCIL_BIT)
		{
			switch (PhysicalFormat)
			{
			case VK_FORMAT_S8_UINT:
			case VK_FORMAT_D16_UNORM_S8_UINT:
			case VK_FORMAT_D24_UNORM_S8_UINT:
			case VK_FORMAT_D32_SFLOAT_S8_UINT:
				return 1;
			default:
				break;
			}
		}
		else if (CopyAspect == VK_IMAGE_ASPECT_DEPTH_BIT)
		{
			switch (PhysicalFormat)
			{
			case VK_FORMAT_D16_UNORM:
			case VK_FORMAT_D16_UNORM_S8_UINT:
				return 2;
			case VK_FORMAT_X8_D24_UNORM_PACK32:
			case VK_FORMAT_D24_UNORM_S8_UINT:
			case VK_FORMAT_D32_SFLOAT:
			case VK_FORMAT_D32_SFLOAT_S8_UINT:
				return 4;
			default:
				break;
			}
		}

		switch (PhysicalFormat)
		{
		case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
			return 4;
		case VK_FORMAT_R16G16B16_SFLOAT:
			return 6;
		case VK_FORMAT_R16G16B16A16_SFLOAT:
		case VK_FORMAT_R16G16B16A16_UNORM:
		case VK_FORMAT_R16G16B16A16_SNORM:
			return 8;
		case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
		case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
		case VK_FORMAT_D16_UNORM:
		case VK_FORMAT_R16_UNORM:
		case VK_FORMAT_R16_SFLOAT:
			return 2;
		case VK_FORMAT_B8G8R8A8_UNORM:
		case VK_FORMAT_B8G8R8A8_SRGB:
		case VK_FORMAT_R16G16_UNORM:
		case VK_FORMAT_R16G16_SFLOAT:
		case VK_FORMAT_X8_D24_UNORM_PACK32:
		case VK_FORMAT_D24_UNORM_S8_UINT:
		case VK_FORMAT_D32_SFLOAT:
			return 4;
		case VK_FORMAT_R64_UINT:
		case VK_FORMAT_R32G32_UINT:
		case VK_FORMAT_D32_SFLOAT_S8_UINT:
			return 8;
		case VK_FORMAT_D16_UNORM_S8_UINT:
			return 3;
		default:
			return (UEFormat != PF_Unknown && static_cast<int32>(UEFormat) < PF_MAX)
				? static_cast<uint32>(GPixelFormats[UEFormat].BlockBytes)
				: 0u;
		}
	}

	// Computes minimum spec-required bufferOffset alignment for vkCmdCopyBufferToImage:
	// - Depth/stencil aspects require 4-byte alignment (VUID-vkCmdCopyBufferToImage-pRegions-07978)
	//   as well as texel block size alignment -> LCM(BlockBytes, 4).
	// - Color aspects require texel block size alignment (VUID-vkCmdCopyBufferToImage-pRegions-07931).
	static uint64 GetStagingMipOffsetAlignment(EPixelFormat UEFormat, VkFormat PhysicalFormat, VkImageAspectFlags AspectMask)
	{
		const uint64 BlockBytes = FMath::Max<uint64>(1ull, static_cast<uint64>(GetPhysicalFormatBlockBytes(UEFormat, PhysicalFormat, AspectMask)));
		if ((AspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0)
		{
			if ((BlockBytes % 4ull) == 0ull)
			{
				return BlockBytes;
			}
			if ((BlockBytes % 2ull) == 0ull)
			{
				return BlockBytes * 2ull;
			}
			return BlockBytes * 4ull;
		}
		return BlockBytes;
	}

	static bool IsPackedFloatRGBToHalfFallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return (UEFormat == PF_FloatRGB || UEFormat == PF_FloatR11G11B10)
			&& (PhysicalFormat == VK_FORMAT_R16G16B16A16_SFLOAT || PhysicalFormat == VK_FORMAT_R16G16B16_SFLOAT);
	}

	static bool IsB5G5R5A1ToBGRA8Fallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return (UEFormat == PF_B5G5R5A1_UNORM)
			&& (PhysicalFormat == VK_FORMAT_B8G8R8A8_UNORM || PhysicalFormat == VK_FORMAT_B8G8R8A8_SRGB);
	}

	static bool IsB5G5R5A1ToR5G5B5A1Fallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return (UEFormat == PF_B5G5R5A1_UNORM) && (PhysicalFormat == VK_FORMAT_R5G5B5A1_UNORM_PACK16);
	}

	static bool IsShadowDepthD16Fallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return (UEFormat == PF_ShadowDepth) && (PhysicalFormat == VK_FORMAT_D16_UNORM);
	}

	static bool IsUnorm16ToHalfFallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return ((UEFormat == PF_G16) && (PhysicalFormat == VK_FORMAT_R16_SFLOAT))
			|| ((UEFormat == PF_G16R16) && (PhysicalFormat == VK_FORMAT_R16G16_SFLOAT))
			|| (((UEFormat == PF_A16B16G16R16) || (UEFormat == PF_R16G16B16A16_UNORM)) && (PhysicalFormat == VK_FORMAT_R16G16B16A16_SFLOAT));
	}

	static bool IsSnorm16ToHalfFallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return (UEFormat == PF_R16G16B16A16_SNORM) && (PhysicalFormat == VK_FORMAT_R16G16B16A16_SFLOAT);
	}

	static bool IsDepthEncodingMismatch(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		if (UEFormat == PF_D24)
		{
			return (PhysicalFormat != VK_FORMAT_X8_D24_UNORM_PACK32) && (PhysicalFormat != VK_FORMAT_D24_UNORM_S8_UINT);
		}
		if (UEFormat == PF_DepthStencil)
		{
			return (PhysicalFormat != VK_FORMAT_D24_UNORM_S8_UINT) && (PhysicalFormat != VK_FORMAT_D32_SFLOAT_S8_UINT);
		}
		return false;
	}

	static bool DoesPhysicalLayoutMatchLogical(EPixelFormat UEFormat, VkFormat PhysicalFormat, VkImageAspectFlags CopyAspect = VK_IMAGE_ASPECT_COLOR_BIT)
	{
		if (UEFormat == PF_Unknown || static_cast<int32>(UEFormat) >= PF_MAX || IsMultiPlanarVulkanFormat(UEFormat, PhysicalFormat))
		{
			return false;
		}
		if (IsB5G5R5A1ToR5G5B5A1Fallback(UEFormat, PhysicalFormat)
			|| IsUnorm16ToHalfFallback(UEFormat, PhysicalFormat)
			|| IsSnorm16ToHalfFallback(UEFormat, PhysicalFormat)
			|| IsDepthEncodingMismatch(UEFormat, PhysicalFormat))
		{
			return false;
		}
		const uint32 LogicalBlockBytes = static_cast<uint32>(GPixelFormats[UEFormat].BlockBytes);
		const uint32 PhysicalBlockBytes = GetPhysicalFormatBlockBytes(UEFormat, PhysicalFormat, CopyAspect);
		return (LogicalBlockBytes > 0u) && (PhysicalBlockBytes == LogicalBlockBytes);
	}

	static bool HasConvertiblePhysicalFallback(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		return IsPackedFloatRGBToHalfFallback(UEFormat, PhysicalFormat)
			|| IsB5G5R5A1ToBGRA8Fallback(UEFormat, PhysicalFormat)
			|| IsB5G5R5A1ToR5G5B5A1Fallback(UEFormat, PhysicalFormat)
			|| IsShadowDepthD16Fallback(UEFormat, PhysicalFormat)
			|| IsUnorm16ToHalfFallback(UEFormat, PhysicalFormat)
			|| IsSnorm16ToHalfFallback(UEFormat, PhysicalFormat);
	}

	static bool CanClearVulkanColorImage(EPixelFormat UEFormat, VkFormat PhysicalFormat)
	{
		if (UEFormat == PF_Unknown || static_cast<int32>(UEFormat) >= PF_MAX)
		{
			return false;
		}
		const FPixelFormatInfo& Info = GPixelFormats[UEFormat];
		if (Info.BlockSizeX != 1 || Info.BlockSizeY != 1 || Info.BlockSizeZ != 1)
		{
			return false;
		}
		if (IsBlockCompressedFormat(UEFormat)
			|| UEFormat == PF_UYVY
			|| IsMultiPlanarVulkanFormat(UEFormat, PhysicalFormat))
		{
			return false;
		}
		if (PhysicalFormat == VK_FORMAT_G8B8G8R8_422_UNORM
			|| PhysicalFormat == VK_FORMAT_B8G8R8G8_422_UNORM)
		{
			return false;
		}
		return true;
	}

	static bool CalculateCheckedPhysicalMipSize(const FRHITextureDesc& Desc, VkFormat PhysicalFormat, uint32 MipIndex, uint64& OutSize, VkImageAspectFlags CopyAspect = VK_IMAGE_ASPECT_COLOR_BIT)
	{
		OutSize = 0;
		if (Desc.Format == PF_Unknown || static_cast<int32>(Desc.Format) >= PF_MAX)
		{
			return false;
		}
		const FPixelFormatInfo& PixelFormat = GPixelFormats[Desc.Format];
		const uint32 PhysicalBlockBytes = GetPhysicalFormatBlockBytes(Desc.Format, PhysicalFormat, CopyAspect);
		if (PixelFormat.BlockSizeX <= 0 || PixelFormat.BlockSizeY <= 0 || PixelFormat.BlockSizeZ <= 0 || PhysicalBlockBytes == 0)
		{
			return false;
		}
		if (Desc.Extent.X <= 0 || Desc.Extent.Y <= 0 || Desc.Depth == 0 || Desc.NumMips == 0 || Desc.NumMips > 32u || MipIndex >= Desc.NumMips)
		{
			return false;
		}

		const FUintVector3 BlockCounts = UE::RHITextureUtils::CalculateMipBlockCounts(Desc, MipIndex, PixelFormat);
		const uint64 BlocksX = static_cast<uint64>(BlockCounts.X);
		const uint64 BlocksY = static_cast<uint64>(BlockCounts.Y);
		const uint64 BlocksZ = static_cast<uint64>(BlockCounts.Z);
		const uint64 BlockBytes64 = static_cast<uint64>(PhysicalBlockBytes);
		if (BlocksX > (MAX_uint64 / BlockBytes64))
		{
			return false;
		}
		const uint64 RowBytes = BlocksX * BlockBytes64;
		if (BlocksY > 0 && RowBytes > (MAX_uint64 / BlocksY))
		{
			return false;
		}
		const uint64 SliceBytes = RowBytes * BlocksY;
		if (BlocksZ > 0 && SliceBytes > (MAX_uint64 / BlocksZ))
		{
			return false;
		}
		OutSize = SliceBytes * BlocksZ;
		return true;
	}

	static bool CalculateCheckedPhysicalTextureSize(const FRHITextureDesc& Desc, VkFormat PhysicalFormat, uint32 LayerCount, uint64& OutTotalSize, uint64 MipOffsetAlignment = 1ull, VkImageAspectFlags CopyAspect = VK_IMAGE_ASPECT_COLOR_BIT)
	{
		OutTotalSize = 0;
		if (Desc.NumMips == 0 || Desc.NumMips > 32u || LayerCount == 0)
		{
			return false;
		}
		uint64 Total = 0;
		for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; ++MipIndex)
		{
			if (!AlignUpChecked(Total, MipOffsetAlignment, Total))
			{
				return false;
			}
			uint64 MipSize = 0;
			if (!CalculateCheckedPhysicalMipSize(Desc, PhysicalFormat, MipIndex, MipSize, CopyAspect))
			{
				return false;
			}
			if (MipSize > (MAX_uint64 / LayerCount))
			{
				return false;
			}
			const uint64 SubresourceSize = MipSize * LayerCount;
			if (SubresourceSize > (MAX_uint64 - Total))
			{
				return false;
			}
			Total += SubresourceSize;
		}
		OutTotalSize = Total;
		return true;
	}

	// Bit-exact IEEE-754 R11G11B10 (VK_FORMAT_B10G11R11_UFLOAT_PACK32 / FFloat3Packed) -> RGB16F / RGBA16F conversion
	// Supports both separate buffers and in-place expansion (SrcData == DstData) via descending iteration.
	static void ConvertPackedFloatRGBToHalf(const uint8* SrcData, uint64 SrcSize, uint8* DstData, uint64 DstCapacity, VkFormat PhysicalFormat)
	{
		const uint64 DstStrideBytes = (PhysicalFormat == VK_FORMAT_R16G16B16A16_SFLOAT) ? 8ull : 6ull;
		const uint64 DstTexelCount = DstCapacity / DstStrideBytes;
		const uint64 SrcTexelCount = (SrcData != nullptr) ? (SrcSize / 4ull) : 0ull;
		const uint64 CopyTexels = FMath::Min(SrcTexelCount, DstTexelCount);
		const bool bWriteAlpha = (PhysicalFormat == VK_FORMAT_R16G16B16A16_SFLOAT);

		const uint64 WrittenBytes = CopyTexels * DstStrideBytes;
		if (WrittenBytes < DstCapacity)
		{
			FMemory::Memzero(DstData + WrittenBytes, DstCapacity - WrittenBytes);
		}

		for (uint64 RevIdx = CopyTexels; RevIdx > 0; --RevIdx)
		{
			const uint64 Idx = RevIdx - 1;
			uint32 Packed = 0;
			FMemory::Memcpy(&Packed, SrcData + Idx * 4ull, sizeof(uint32));
			const uint16 R16 = static_cast<uint16>((Packed & 0x7FFu) << 4);
			const uint16 G16 = static_cast<uint16>(((Packed >> 11) & 0x7FFu) << 4);
			const uint16 B16 = static_cast<uint16>(((Packed >> 22) & 0x3FFu) << 5);
			uint16* Out = reinterpret_cast<uint16*>(DstData + Idx * DstStrideBytes);
			Out[0] = R16;
			Out[1] = G16;
			Out[2] = B16;
			if (bWriteAlpha)
			{
				Out[3] = 0x3C00u; // 1.0h
			}
		}
	}

	// Bit-exact A1R5G5B5 (PF_B5G5R5A1_UNORM) -> BGRA8_UNORM expansion (supports in-place descending).
	static void ConvertB5G5R5A1ToBGRA8(const uint8* SrcData, uint64 SrcSize, uint8* DstData, uint64 DstCapacity)
	{
		const uint64 DstTexelCount = DstCapacity / 4ull;
		const uint64 SrcTexelCount = (SrcData != nullptr) ? (SrcSize / 2ull) : 0ull;
		const uint64 CopyTexels = FMath::Min(SrcTexelCount, DstTexelCount);

		const uint64 WrittenBytes = CopyTexels * 4ull;
		if (WrittenBytes < DstCapacity)
		{
			FMemory::Memzero(DstData + WrittenBytes, DstCapacity - WrittenBytes);
		}

		for (uint64 RevIdx = CopyTexels; RevIdx > 0; --RevIdx)
		{
			const uint64 Idx = RevIdx - 1;
			uint16 Packed = 0;
			FMemory::Memcpy(&Packed, SrcData + Idx * 2ull, sizeof(uint16));
			const uint32 B5 = (Packed & 0x1Fu);
			const uint32 G5 = ((Packed >> 5) & 0x1Fu);
			const uint32 R5 = ((Packed >> 10) & 0x1Fu);
			const uint32 A1 = ((Packed >> 15) & 0x1u);
			uint8* Out = DstData + Idx * 4ull;
			Out[0] = static_cast<uint8>((B5 << 3) | (B5 >> 2));
			Out[1] = static_cast<uint8>((G5 << 3) | (G5 >> 2));
			Out[2] = static_cast<uint8>((R5 << 3) | (R5 >> 2));
			Out[3] = A1 ? 0xFFu : 0x00u;
		}
	}

	// Bit-exact A1R5G5B5 (PF_B5G5R5A1_UNORM) -> R5G5B5A1_UNORM_PACK16 bit repack (supports in-place).
	static void ConvertB5G5R5A1ToR5G5B5A1(const uint8* SrcData, uint64 SrcSize, uint8* DstData, uint64 DstCapacity)
	{
		const uint64 DstTexelCount = DstCapacity / 2ull;
		const uint64 SrcTexelCount = (SrcData != nullptr) ? (SrcSize / 2ull) : 0ull;
		const uint64 CopyTexels = FMath::Min(SrcTexelCount, DstTexelCount);

		for (uint64 Idx = 0; Idx < CopyTexels; ++Idx)
		{
			uint16 Packed = 0;
			FMemory::Memcpy(&Packed, SrcData + Idx * 2ull, sizeof(uint16));
			const uint16 B5 = (Packed & 0x1Fu);
			const uint16 G5 = ((Packed >> 5) & 0x1Fu);
			const uint16 R5 = ((Packed >> 10) & 0x1Fu);
			const uint16 A1 = ((Packed >> 15) & 0x1u);
			const uint16 Repacked = static_cast<uint16>((R5 << 11) | (G5 << 6) | (B5 << 1) | A1);
			FMemory::Memcpy(DstData + Idx * 2ull, &Repacked, sizeof(uint16));
		}

		const uint64 WrittenBytes = CopyTexels * 2ull;
		if (WrittenBytes < DstCapacity)
		{
			FMemory::Memzero(DstData + WrittenBytes, DstCapacity - WrittenBytes);
		}
	}

	// Logical PF_ShadowDepth (4 B/texel) -> physical VK_FORMAT_D16_UNORM (2 B/texel) packing (supports in-place ascending).
	static void ConvertShadowDepthToD16(const uint8* SrcData, uint64 SrcSize, uint8* DstData, uint64 DstCapacity)
	{
		const uint64 DstTexelCount = DstCapacity / 2ull;
		const uint64 SrcTexelCount = (SrcData != nullptr) ? (SrcSize / 4ull) : 0ull;
		const uint64 CopyTexels = FMath::Min(SrcTexelCount, DstTexelCount);

		for (uint64 Idx = 0; Idx < CopyTexels; ++Idx)
		{
			uint16 Depth16 = 0;
			FMemory::Memcpy(&Depth16, SrcData + Idx * 4ull, sizeof(uint16));
			FMemory::Memcpy(DstData + Idx * 2ull, &Depth16, sizeof(uint16));
		}

		const uint64 WrittenBytes = CopyTexels * 2ull;
		if (WrittenBytes < DstCapacity)
		{
			FMemory::Memzero(DstData + WrittenBytes, DstCapacity - WrittenBytes);
		}
	}

	// In-place-safe UNORM16 -> IEEE-754 SFLOAT16 conversion (handles PF_G16 -> R16_SFLOAT, PF_G16R16 -> R16G16_SFLOAT, PF_A16B16G16R16/PF_R16G16B16A16_UNORM -> R16G16B16A16_SFLOAT).
	static void ConvertUnorm16ToHalf(const uint8* SrcData, uint64 SrcSize, uint8* DstData, uint64 DstCapacity)
	{
		const uint64 DstElems = DstCapacity / 2ull;
		const uint64 SrcElems = (SrcData != nullptr) ? (SrcSize / 2ull) : 0ull;
		const uint64 CopyElems = FMath::Min(SrcElems, DstElems);
		for (uint64 Idx = 0; Idx < CopyElems; ++Idx)
		{
			uint16 Unorm16 = 0;
			FMemory::Memcpy(&Unorm16, SrcData + Idx * 2ull, sizeof(uint16));
			const uint16 HalfBits = FFloat16(static_cast<float>(Unorm16) * (1.0f / 65535.0f)).Encoded;
			FMemory::Memcpy(DstData + Idx * 2ull, &HalfBits, sizeof(uint16));
		}
		const uint64 WrittenBytes = CopyElems * 2ull;
		if (WrittenBytes < DstCapacity)
		{
			FMemory::Memzero(DstData + WrittenBytes, DstCapacity - WrittenBytes);
		}
	}

	// In-place-safe SNORM16 -> IEEE-754 SFLOAT16 conversion (handles PF_R16G16B16A16_SNORM -> R16G16B16A16_SFLOAT).
	static void ConvertSnorm16ToHalf(const uint8* SrcData, uint64 SrcSize, uint8* DstData, uint64 DstCapacity)
	{
		const uint64 DstElems = DstCapacity / 2ull;
		const uint64 SrcElems = (SrcData != nullptr) ? (SrcSize / 2ull) : 0ull;
		const uint64 CopyElems = FMath::Min(SrcElems, DstElems);
		for (uint64 Idx = 0; Idx < CopyElems; ++Idx)
		{
			int16 Snorm16 = 0;
			FMemory::Memcpy(&Snorm16, SrcData + Idx * 2ull, sizeof(int16));
			const float Normalized = FMath::Max(-1.0f, static_cast<float>(Snorm16) * (1.0f / 32767.0f));
			const uint16 HalfBits = FFloat16(Normalized).Encoded;
			FMemory::Memcpy(DstData + Idx * 2ull, &HalfBits, sizeof(uint16));
		}
		const uint64 WrittenBytes = CopyElems * 2ull;
		if (WrittenBytes < DstCapacity)
		{
			FMemory::Memzero(DstData + WrittenBytes, DstCapacity - WrittenBytes);
		}
	}

	static void ConvertLogicalFallbackToPhysical(
		EPixelFormat UEFormat,
		VkFormat PhysicalFormat,
		const uint8* SrcData,
		uint64 SrcSize,
		uint8* DstData,
		uint64 DstCapacity)
	{
		if (IsPackedFloatRGBToHalfFallback(UEFormat, PhysicalFormat))
		{
			ConvertPackedFloatRGBToHalf(SrcData, SrcSize, DstData, DstCapacity, PhysicalFormat);
		}
		else if (IsB5G5R5A1ToBGRA8Fallback(UEFormat, PhysicalFormat))
		{
			ConvertB5G5R5A1ToBGRA8(SrcData, SrcSize, DstData, DstCapacity);
		}
		else if (IsB5G5R5A1ToR5G5B5A1Fallback(UEFormat, PhysicalFormat))
		{
			ConvertB5G5R5A1ToR5G5B5A1(SrcData, SrcSize, DstData, DstCapacity);
		}
		else if (IsShadowDepthD16Fallback(UEFormat, PhysicalFormat))
		{
			ConvertShadowDepthToD16(SrcData, SrcSize, DstData, DstCapacity);
		}
		else if (IsUnorm16ToHalfFallback(UEFormat, PhysicalFormat))
		{
			ConvertUnorm16ToHalf(SrcData, SrcSize, DstData, DstCapacity);
		}
		else if (IsSnorm16ToHalfFallback(UEFormat, PhysicalFormat))
		{
			ConvertSnorm16ToHalf(SrcData, SrcSize, DstData, DstCapacity);
		}
		else if (DstData && DstCapacity > 0)
		{
			FMemory::Memzero(DstData, DstCapacity);
		}
	}

	// Copies/converts tightly-packed logical mip-major payload into aligned physical staging offsets.
	static void CopyOrConvertLogicalToAlignedPhysicalStaging(
		const FRHITextureDesc& Desc,
		VkFormat PhysicalFormat,
		uint32 LayerCount,
		uint64 MipOffsetAlignment,
		bool bConvertFallback,
		const uint8* SrcData,
		uint64 SrcSize,
		uint8* DstData,
		uint64 DstCapacity,
		VkImageAspectFlags CopyAspect = VK_IMAGE_ASPECT_COLOR_BIT)
	{
		if (!DstData || DstCapacity == 0)
		{
			return;
		}
		FMemory::Memzero(DstData, DstCapacity);
		if (!SrcData || SrcSize == 0 || LayerCount == 0)
		{
			return;
		}

		uint64 LogicalOffset = 0;
		uint64 PhysicalOffset = 0;
		for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; ++MipIndex)
		{
			if (!AlignUpChecked(PhysicalOffset, MipOffsetAlignment, PhysicalOffset))
			{
				return;
			}
			uint64 LogicalStride = 0;
			uint64 LogicalMipSize = 0;
			uint64 PhysicalMipSize = 0;
			if (!UE::RHITextureUtils::CalculateCheckedTextureMipSize(Desc, MipIndex, LogicalStride, LogicalMipSize)
				|| !CalculateCheckedPhysicalMipSize(Desc, PhysicalFormat, MipIndex, PhysicalMipSize, CopyAspect)
				|| LogicalMipSize > (MAX_uint64 / LayerCount)
				|| PhysicalMipSize > (MAX_uint64 / LayerCount))
			{
				return;
			}
			const uint64 LogicalSubSize = LogicalMipSize * LayerCount;
			const uint64 PhysicalSubSize = PhysicalMipSize * LayerCount;
			if (PhysicalSubSize > DstCapacity || PhysicalOffset > (DstCapacity - PhysicalSubSize))
			{
				return;
			}

			const uint64 SrcAvail = (LogicalOffset < SrcSize) ? FMath::Min<uint64>(LogicalSubSize, SrcSize - LogicalOffset) : 0ull;
			if (bConvertFallback)
			{
				ConvertLogicalFallbackToPhysical(
					Desc.Format,
					PhysicalFormat,
					(SrcAvail > 0) ? (SrcData + LogicalOffset) : nullptr,
					SrcAvail,
					DstData + PhysicalOffset,
					PhysicalSubSize);
			}
			else if (SrcAvail > 0)
			{
				FMemory::Memcpy(DstData + PhysicalOffset, SrcData + LogicalOffset, FMath::Min<uint64>(SrcAvail, PhysicalSubSize));
			}

			if (LogicalSubSize > (MAX_uint64 - LogicalOffset))
			{
				return;
			}
			LogicalOffset += LogicalSubSize;
			PhysicalOffset += PhysicalSubSize;
		}
	}

	static VkImageLayout GetValidPostUploadLayout(const FVulkanTexture& Texture)
	{
		if (Texture.IsDepthOrStencilAspect() && VKHasAnyFlags(Texture.ImageUsageFlags, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
		{
			if (VKHasAnyFlags(Texture.ImageUsageFlags, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))
			{
				return Texture.Device->SupportsParallelRendering()
					? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL
					: VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
			}
			return VK_IMAGE_LAYOUT_GENERAL;
		}
		return VKHasAnyFlags(Texture.ImageUsageFlags, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)
			? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			: VK_IMAGE_LAYOUT_GENERAL;
	}

	// Emits a Sync2-aware post-upload/post-clear barrier covering ALL consuming stages (graphics, compute, ray-tracing)
	// and matching the destination layout's access contract (SRV, UAV/GENERAL, RTV, DSV, Present, Transfer).
	static void EmitPostUploadImageBarrier(
		FVulkanCommandBuffer* CmdBuffer,
		const FVulkanTexture& Texture,
		VkImageLayout OldLayout,
		VkImageLayout NewLayout,
		const VkImageSubresourceRange& SubresourceRange)
	{
		FVulkanPipelineBarrier Barrier;
		VkImageMemoryBarrier2& ImgBarrier = Barrier.ImageBarriers.AddZeroed_GetRef();
		ImgBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
		ImgBarrier.pNext = nullptr;
		if (OldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
		{
			ImgBarrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
			ImgBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		}
		else if (OldLayout == VK_IMAGE_LAYOUT_GENERAL)
		{
			ImgBarrier.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
			ImgBarrier.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
		}
		else
		{
			ImgBarrier.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
			ImgBarrier.srcAccessMask = VK_ACCESS_2_NONE;
		}

		ImgBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		ImgBarrier.dstAccessMask = GetDstAccessMaskForImageLayout(NewLayout, Texture.IsDepthOrStencilAspect());
		ImgBarrier.oldLayout = OldLayout;
		ImgBarrier.newLayout = NewLayout;
		ImgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		ImgBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		ImgBarrier.image = Texture.Image;
		ImgBarrier.subresourceRange = SubresourceRange;
		Barrier.Execute(CmdBuffer);
	}

	// RAII owner for VulkanRHI::FStagingBuffer so unfinalized FRHITextureInitializer instances never leak staging memory.
	struct FVulkanScopedStagingBuffer
	{
		FVulkanDevice* Device = nullptr;
		VulkanRHI::FStagingBuffer* Buffer = nullptr;

		FVulkanScopedStagingBuffer() = default;
		FVulkanScopedStagingBuffer(FVulkanDevice* InDevice, VulkanRHI::FStagingBuffer* InBuffer)
			: Device(InDevice)
			, Buffer(InBuffer)
		{
		}
		FVulkanScopedStagingBuffer(const FVulkanScopedStagingBuffer&) = delete;
		FVulkanScopedStagingBuffer& operator=(const FVulkanScopedStagingBuffer&) = delete;
		FVulkanScopedStagingBuffer(FVulkanScopedStagingBuffer&& Other) noexcept
			: Device(Other.Device)
			, Buffer(Other.Buffer)
		{
			Other.Device = nullptr;
			Other.Buffer = nullptr;
		}
		FVulkanScopedStagingBuffer& operator=(FVulkanScopedStagingBuffer&& Other) noexcept
		{
			if (this != &Other)
			{
				Reset();
				Device = Other.Device;
				Buffer = Other.Buffer;
				Other.Device = nullptr;
				Other.Buffer = nullptr;
			}
			return *this;
		}
		~FVulkanScopedStagingBuffer()
		{
			Reset();
		}
		void Reset()
		{
			if (Device && Buffer)
			{
				Device->GetStagingManager().ReleaseBuffer(nullptr, Buffer);
				Buffer = nullptr;
			}
		}
		VulkanRHI::FStagingBuffer* Relinquish()
		{
			VulkanRHI::FStagingBuffer* Out = Buffer;
			Buffer = nullptr;
			return Out;
		}
	};
}

void FVulkanTexture::InitializeZeroAndTransition(FRHICommandListBase& RHICmdList, VkImageLayout TargetLayout)
{
	// CPUReadback textures are backed by a pre-zeroed VkBuffer with Image == VK_NULL_HANDLE; never issue image barriers.
	if (Image == VK_NULL_HANDLE || CpuReadbackBuffer != nullptr || EnumHasAnyFlags(GetDesc().Flags, TexCreate_CPUReadback))
	{
		return;
	}

	TRefCountPtr<FVulkanTexture> KeepAlive(this);
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::InitializeZeroAndTransition"),
		[KeepAlive = MoveTemp(KeepAlive), TargetLayout](FRHICommandListBase& ExecutingCmdList)
		{
			FVulkanTexture* Self = KeepAlive.GetReference();
			if (Self->Image == VK_NULL_HANDLE || Self->CpuReadbackBuffer != nullptr)
			{
				return;
			}

			FVulkanUploadContext& Context = FVulkanUploadContext::Get(ExecutingCmdList);
			FVulkanCommandBuffer& CommandBuffer = Context.GetCommandBuffer();
			ensure(CommandBuffer.IsOutsideRenderPass());

			const FRHITextureDesc& Desc = Self->GetDesc();
			const uint32 LayerCount = Self->GetNumberOfArrayLevels();
			const bool bIs3DTexture = (Desc.Dimension == ETextureDimension::Texture3D);
			const VkImageAspectFlags BarrierAspectMask = FVulkanPipelineBarrier::GetPhysicalBarrierAspectMask(*Self);
			const VkImageSubresourceRange SubresourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(
				BarrierAspectMask,
				0,
				Desc.NumMips,
				0,
				bIs3DTexture ? VK_REMAINING_ARRAY_LAYERS : LayerCount);

			const VkImageLayout SafeTargetLayout = (TargetLayout == VK_IMAGE_LAYOUT_UNDEFINED)
				? UE::VulkanTexture::GetValidPostUploadLayout(*Self)
				: TargetLayout;
			const bool bHasTransferDst = VKHasAllFlags(Self->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
			const bool bIsColor = (Self->GetFullAspectMask() == VK_IMAGE_ASPECT_COLOR_BIT);
			const bool bCanClearColor = bIsColor && UE::VulkanTexture::CanClearVulkanColorImage(Desc.Format, Self->StorageFormat);

			VkImageLayout CurrentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			if (bHasTransferDst && bCanClearColor)
			{
				{
					FVulkanPipelineBarrier Barrier;
					Barrier.AddImageLayoutTransition(Self->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
					Barrier.Execute(&CommandBuffer);
				}

				VkClearColorValue Color{};
				VulkanRHI::vkCmdClearColorImage(CommandBuffer.GetHandle(), Self->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Color, 1, &SubresourceRange);
				CurrentLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			}
			else if (bHasTransferDst && Self->IsDepthOrStencilAspect())
			{
				{
					FVulkanPipelineBarrier Barrier;
					Barrier.AddImageLayoutTransition(Self->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
					Barrier.Execute(&CommandBuffer);
				}

				VkClearDepthStencilValue Value{};
				VulkanRHI::vkCmdClearDepthStencilImage(CommandBuffer.GetHandle(), Self->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Value, 1, &SubresourceRange);
				CurrentLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			}
			else if (bHasTransferDst && bIsColor && !UE::VulkanTexture::IsMultiPlanarVulkanFormat(Desc.Format, Self->StorageFormat) && Desc.NumSamples <= 1 && Desc.NumMips > 0 && LayerCount > 0)
			{
				// Block-compressed / non-clearable single-plane color formats cannot use vkCmdClearColorImage (VUID-00007 / VUID-01545).
				// Initialize with legal zero-filled block data via aligned staging copy when representable.
				const uint64 ZeroMipAlign = UE::VulkanTexture::GetStagingMipOffsetAlignment(Desc.Format, Self->StorageFormat, Self->FullAspectMask);
				uint64 ZeroStagingSize = 0;
				if (UE::VulkanTexture::CalculateCheckedPhysicalTextureSize(Desc, Self->StorageFormat, LayerCount, ZeroStagingSize, ZeroMipAlign)
					&& ZeroStagingSize > 0
					&& ZeroStagingSize <= static_cast<uint64>(MAX_uint32))
				{
					VulkanRHI::FStagingBuffer* ZeroBuffer = Self->Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(ZeroStagingSize));
					if (ZeroBuffer && ZeroBuffer->GetMappedPointer() && static_cast<uint64>(ZeroBuffer->GetSize()) >= ZeroStagingSize)
					{
						FMemory::Memzero(ZeroBuffer->GetMappedPointer(), ZeroStagingSize);
						TArray<VkBufferImageCopy, TInlineAllocator<12>> Regions;
						Regions.AddZeroed(Desc.NumMips);
						uint64 MipOffset = 0;
						bool bRegionsValid = true;
						for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; ++MipIndex)
						{
							if (!UE::VulkanTexture::AlignUpChecked(MipOffset, ZeroMipAlign, MipOffset))
							{
								bRegionsValid = false;
								break;
							}
							uint64 MipSize = 0;
							if (!UE::VulkanTexture::CalculateCheckedPhysicalMipSize(Desc, Self->StorageFormat, MipIndex, MipSize)
								|| MipSize > (MAX_uint64 / LayerCount))
							{
								bRegionsValid = false;
								break;
							}
							const uint64 SubSize = MipSize * LayerCount;
							if (SubSize > ZeroStagingSize || MipOffset > (ZeroStagingSize - SubSize))
							{
								bRegionsValid = false;
								break;
							}
							const FUintVector3 MipExtents = UE::RHITextureUtils::CalculateMipExtents(Desc, MipIndex);
							Regions[MipIndex].bufferOffset = MipOffset;
							Regions[MipIndex].imageExtent = { MipExtents.X, MipExtents.Y, MipExtents.Z };
							Regions[MipIndex].imageSubresource = { Self->FullAspectMask, MipIndex, 0, LayerCount };
							MipOffset += SubSize;
						}
						if (bRegionsValid)
						{
							{
								FVulkanPipelineBarrier Barrier;
								Barrier.AddImageLayoutTransition(Self->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
								Barrier.Execute(&CommandBuffer);
							}
							VulkanRHI::vkCmdCopyBufferToImage(CommandBuffer.GetHandle(), ZeroBuffer->GetHandle(), Self->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, Regions.Num(), Regions.GetData());
							CurrentLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
						}
						Self->Device->GetStagingManager().ReleaseBuffer(&Context, ZeroBuffer);
					}
					else if (ZeroBuffer)
					{
						Self->Device->GetStagingManager().ReleaseBuffer(nullptr, ZeroBuffer);
					}
				}
			}

			if (CurrentLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL || SafeTargetLayout != CurrentLayout)
			{
				UE::VulkanTexture::EmitPostUploadImageBarrier(&CommandBuffer, *Self, CurrentLayout, SafeTargetLayout, SubresourceRange);
			}
		});
}

void FVulkanTexture::UploadInitialData(FRHICommandListBase& RHICmdList, VulkanRHI::FStagingBuffer* UploadBuffer, VkImageLayout TargetLayout)
{
	TRefCountPtr<FVulkanTexture> KeepAlive(this);
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::UploadInitialData"),
		[KeepAlive = MoveTemp(KeepAlive), UploadBuffer, TargetLayout](FRHICommandListBase& ExecutingCmdList) mutable
		{
			FVulkanTexture* Self = KeepAlive.GetReference();
			FVulkanUploadContext& Context = FVulkanUploadContext::Get(ExecutingCmdList);

			if (Self->Image == VK_NULL_HANDLE || Self->CpuReadbackBuffer != nullptr || EnumHasAnyFlags(Self->GetDesc().Flags, TexCreate_CPUReadback))
			{
				if (UploadBuffer)
				{
					Self->Device->GetStagingManager().ReleaseBuffer(&Context, UploadBuffer);
				}
				return;
			}

			const FRHITextureDesc& Desc = Self->GetDesc();
			const uint32 LayerCount = Self->GetNumberOfArrayLevels();

			FVulkanCommandBuffer* CmdBuffer = Context.GetActiveCmdBuffer();
			ensure(CmdBuffer->IsOutsideRenderPass());
			VkCommandBuffer StagingCommandBuffer = CmdBuffer->GetHandle();

			const bool bIs3DTexture = (Desc.Dimension == ETextureDimension::Texture3D);
			const VkImageAspectFlags BarrierAspectMask = FVulkanPipelineBarrier::GetPhysicalBarrierAspectMask(*Self);
			const VkImageSubresourceRange SubresourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(
				BarrierAspectMask, 0, Desc.NumMips, 0, bIs3DTexture ? VK_REMAINING_ARRAY_LAYERS : LayerCount);
			const VkImageLayout FinalLayout = (TargetLayout != VK_IMAGE_LAYOUT_UNDEFINED)
				? TargetLayout
				: UE::VulkanTexture::GetValidPostUploadLayout(*Self);

			const VkImageAspectFlags CopyAspect = Self->FullAspectMask;
			const bool bSingleAspect = (FMath::CountBits(static_cast<uint32>(CopyAspect)) == 1);
			const bool bHasTransferDst = VKHasAllFlags(Self->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
			const bool bSingleSample = (Desc.NumSamples <= 1);
			const bool bMultiPlanar = UE::VulkanTexture::IsMultiPlanarVulkanFormat(Desc.Format, Self->StorageFormat);
			const uint64 BufferCapacity = UploadBuffer ? static_cast<uint64>(UploadBuffer->GetSize()) : 0ull;
			const VkFormat StagingFormat = Self->IsDecodedVolume() ? UEToVkTextureFormat(Desc.Format, false) : Self->StorageFormat;
			const uint64 MipOffsetAlign = UE::VulkanTexture::GetStagingMipOffsetAlignment(Desc.Format, StagingFormat, CopyAspect);

			TArray<VkBufferImageCopy, TInlineAllocator<12>> Regions;
			bool bCanCopy = (UploadBuffer != nullptr) && bSingleAspect && !bMultiPlanar && bHasTransferDst && bSingleSample && (Desc.NumMips > 0) && (Desc.NumMips <= 32u) && (LayerCount > 0);
			if (bCanCopy)
			{
				Regions.AddZeroed(Desc.NumMips);
				uint64 MipOffset = 0;
				for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; MipIndex++)
				{
					if (!UE::VulkanTexture::AlignUpChecked(MipOffset, MipOffsetAlign, MipOffset))
					{
						bCanCopy = false;
						break;
					}
					uint64 MipSize = 0;
					if (!UE::VulkanTexture::CalculateCheckedPhysicalMipSize(Desc, StagingFormat, MipIndex, MipSize, CopyAspect)
						|| MipSize > (MAX_uint64 / LayerCount))
					{
						UE_LOG(LogVulkanRHI, Error, TEXT("UploadInitialData physical mip size overflow on mip %u; skipping copy and clearing."), MipIndex);
						bCanCopy = false;
						break;
					}
					const uint64 SubresourceSize = MipSize * LayerCount;
					if (SubresourceSize > BufferCapacity || MipOffset > (BufferCapacity - SubresourceSize))
					{
						UE_LOG(LogVulkanRHI, Error, TEXT("UploadInitialData staging out-of-bounds on mip %u: Offset=%llu + Size=%llu > BufferCapacity=%llu; skipping copy and clearing."),
							MipIndex, MipOffset, SubresourceSize, BufferCapacity);
						bCanCopy = false;
						break;
					}

					const FUintVector3 MipExtents = UE::RHITextureUtils::CalculateMipExtents(Desc, MipIndex);
					VkBufferImageCopy& Region = Regions[MipIndex];
					Region.bufferOffset = MipOffset;
					Region.imageExtent.width = MipExtents.X;
					Region.imageExtent.height = MipExtents.Y;
					Region.imageExtent.depth = MipExtents.Z;
					Region.imageSubresource.aspectMask = Self->FullAspectMask;
					Region.imageSubresource.layerCount = LayerCount;
					Region.imageSubresource.mipLevel = MipIndex;

					MipOffset += SubresourceSize;
				}
			}
			else
			{
				UE_LOG(LogVulkanRHI, Error, TEXT("UploadInitialData rejected invalid staging upload (UploadBuffer=%p, AspectMask=0x%x, Usage=0x%x, Samples=%u, MultiPlanar=%d); transitioning deterministically."),
					UploadBuffer, static_cast<uint32>(Self->FullAspectMask), static_cast<uint32>(Self->ImageUsageFlags), static_cast<uint32>(Desc.NumSamples), bMultiPlanar ? 1 : 0);
			}

			if (bCanCopy)
			{
				{
					FVulkanPipelineBarrier Barrier;
					Barrier.AddImageLayoutTransition(Self->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
					Barrier.Execute(CmdBuffer);
				}

				Self->CopyBufferToImage(StagingCommandBuffer, UploadBuffer->GetHandle(), Regions);
				// Unconditional Sync2 post-upload barrier (even when FinalLayout == TRANSFER_DST_OPTIMAL) prevents TRANSFER_WRITE -> TRANSFER_WRITE WAW hazards.
				UE::VulkanTexture::EmitPostUploadImageBarrier(CmdBuffer, *Self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, FinalLayout, SubresourceRange);
			}
			else if (bHasTransferDst && Self->FullAspectMask == VK_IMAGE_ASPECT_COLOR_BIT && UE::VulkanTexture::CanClearVulkanColorImage(Desc.Format, Self->StorageFormat))
			{
				{
					FVulkanPipelineBarrier Barrier;
					Barrier.AddImageLayoutTransition(Self->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
					Barrier.Execute(CmdBuffer);
				}
				VkClearColorValue Color{};
				VulkanRHI::vkCmdClearColorImage(StagingCommandBuffer, Self->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Color, 1, &SubresourceRange);
				UE::VulkanTexture::EmitPostUploadImageBarrier(CmdBuffer, *Self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, FinalLayout, SubresourceRange);
			}
			else if (bHasTransferDst && Self->IsDepthOrStencilAspect())
			{
				{
					FVulkanPipelineBarrier Barrier;
					Barrier.AddImageLayoutTransition(Self->Image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, SubresourceRange);
					Barrier.Execute(CmdBuffer);
				}
				VkClearDepthStencilValue Value{};
				VulkanRHI::vkCmdClearDepthStencilImage(StagingCommandBuffer, Self->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &Value, 1, &SubresourceRange);
				UE::VulkanTexture::EmitPostUploadImageBarrier(CmdBuffer, *Self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, FinalLayout, SubresourceRange);
			}
			else
			{
				// Compressed/YCbCr or non-transfer-dst image on rejected staging path: transition cleanly without illegal clear.
				UE::VulkanTexture::EmitPostUploadImageBarrier(CmdBuffer, *Self, VK_IMAGE_LAYOUT_UNDEFINED, FinalLayout, SubresourceRange);
			}

			if (UploadBuffer)
			{
				Self->Device->GetStagingManager().ReleaseBuffer(&Context, UploadBuffer);
			}
		});
}

bool FVulkanTexture::HostUploadInitialData(FRHICommandListBase& RHICmdList, const uint8* BulkData, uint64 BulkDataSize, VkImageLayout TargetLayout)
{
	if (!Device->GetOptionalExtensions().HasEXTHostImageCopy
		|| bDecodedVolume
		|| !BulkData
		|| Image == VK_NULL_HANDLE
		|| CpuReadbackBuffer != nullptr
		|| EnumHasAnyFlags(GetDesc().Flags, TexCreate_CPUReadback)
		|| GetDesc().NumSamples > 1
		|| GetFullAspectMask() != VK_IMAGE_ASPECT_COLOR_BIT
		|| UE::VulkanTexture::IsMultiPlanarVulkanFormat(GetDesc().Format, StorageFormat)
		|| !VKHasAllFlags(ImageUsageFlags, VK_IMAGE_USAGE_HOST_TRANSFER_BIT))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("HostUploadInitialData called with invalid state (HasEXTHostImageCopy=%d, BulkData=%p, Image=%p, Aspect=0x%x, Usage=0x%x); aborting host upload."),
			Device->GetOptionalExtensions().HasEXTHostImageCopy ? 1 : 0, BulkData, Image, static_cast<uint32>(GetFullAspectMask()), static_cast<uint32>(ImageUsageFlags));
		return false;
	}

	const FRHITextureDesc& Desc = GetDesc();
	if (!UE::VulkanTexture::DoesPhysicalLayoutMatchLogical(Desc.Format, StorageFormat))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("HostUploadInitialData physical/logical format mismatch (UEFormat=%d, VkFormat=%d); aborting host upload."),
			static_cast<int32>(Desc.Format), static_cast<int32>(StorageFormat));
		return false;
	}

	const uint32 LayerCount = GetNumberOfArrayLevels();
	if (Desc.NumMips == 0 || Desc.NumMips > 32u || LayerCount == 0)
	{
		return false;
	}

	// Mirror UploadInitialData: 3D images created with VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT
	// under Maintenance9 treat subresourceRange.layerCount as depth slices (VUID-10799).
	const bool bUseSlices =
		(Desc.Dimension == ETextureDimension::Texture3D) &&
		Device->GetOptionalExtensions().HasKHRMaintenance9 &&
		!EnumHasAnyFlags(Desc.Flags, TexCreate_ReservedResource);

	const VkImageSubresourceRange FullSubresourceRange = FVulkanPipelineBarrier::MakeSubresourceRange(
		GetFullAspectMask(),
		0,
		Desc.NumMips,
		0,
		bUseSlices ? VK_REMAINING_ARRAY_LAYERS : LayerCount);

	// Unconditional runtime bounds validation (active in Shipping even when DO_CHECK=0) BEFORE any Vulkan host calls,
	// preventing VUID-VkMemoryToImageCopy-pHostPointer-09061 out-of-bounds host reads on truncated payloads.
	TArray<VkMemoryToImageCopy, TInlineAllocator<12>> Regions;
	Regions.AddZeroed(Desc.NumMips);
	{
		uint64 MipOffset = 0;
		for (uint32 MipIndex = 0; MipIndex < Desc.NumMips; MipIndex++)
		{
			VkMemoryToImageCopy& Region = Regions[MipIndex];
			Region.sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY;
			Region.pNext = nullptr;

			const FUintVector3 MipExtents = UE::RHITextureUtils::CalculateMipExtents(Desc, MipIndex);

			uint64 MipSize = 0;
			if (!UE::VulkanTexture::CalculateCheckedPhysicalMipSize(Desc, StorageFormat, MipIndex, MipSize)
				|| MipSize > (MAX_uint64 / LayerCount))
			{
				UE_LOG(LogVulkanRHI, Error, TEXT("HostUploadInitialData subresource size overflow on mip %u (MipSize=%llu, LayerCount=%u); aborting host upload."),
					MipIndex, MipSize, LayerCount);
				return false;
			}
			const uint64 SubresourceSize = MipSize * LayerCount;
			if (SubresourceSize > BulkDataSize || MipOffset > (BulkDataSize - SubresourceSize))
			{
				UE_LOG(LogVulkanRHI, Error, TEXT("HostUploadInitialData out-of-bounds on mip %u: Offset=%llu + SubresourceSize=%llu > BulkDataSize=%llu; aborting host upload."),
					MipIndex, MipOffset, SubresourceSize, BulkDataSize);
				return false;
			}

			Region.pHostPointer = BulkData + MipOffset;

			Region.imageExtent.width = MipExtents.X;
			Region.imageExtent.height = MipExtents.Y;
			Region.imageExtent.depth = MipExtents.Z;

			Region.imageSubresource.aspectMask = FullAspectMask;
			Region.imageSubresource.layerCount = LayerCount;
			Region.imageSubresource.mipLevel = MipIndex;

			MipOffset += SubresourceSize;
		}
	}

	// Transition the entire texture to GENERAL on the host
	VkHostImageLayoutTransitionInfo TransitionInfo = {
		.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
		.pNext = nullptr,
		.image = Image,
		.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		.newLayout = VK_IMAGE_LAYOUT_GENERAL,
		.subresourceRange = FullSubresourceRange
	};
	const VkResult TransitionResult = VulkanRHI::vkTransitionImageLayoutEXT(Device->GetHandle(), 1, &TransitionInfo);
	if (TransitionResult != VK_SUCCESS)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("HostUploadInitialData vkTransitionImageLayoutEXT failed (%d); falling back to deterministic zero clear."), static_cast<int32>(TransitionResult));
		return false;
	}

	VkCopyMemoryToImageInfo CopyMemoryToImageInfo = {
		.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
		.pNext = nullptr,
		.flags = 0,
		.dstImage = Image,
		.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
		.regionCount = (uint32)Regions.Num(),
		.pRegions = Regions.GetData()
	};
	const VkResult CopyResult = VulkanRHI::vkCopyMemoryToImageEXT(Device->GetHandle(), &CopyMemoryToImageInfo);
	if (CopyResult != VK_SUCCESS)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("HostUploadInitialData vkCopyMemoryToImageEXT failed (%d); falling back to deterministic zero clear."), static_cast<int32>(CopyResult));
		return false;
	}

	const VkImageLayout FinalLayout = (TargetLayout != VK_IMAGE_LAYOUT_UNDEFINED)
		? TargetLayout
		: UE::VulkanTexture::GetValidPostUploadLayout(*this);

	// Queue up a Sync2 barrier on the RHI execution thread transitioning from host-written GENERAL
	// to the texture's actual requested initial layout (SRV, UAV/GENERAL, RTV, etc.) across all stages.
	TRefCountPtr<FVulkanTexture> KeepAlive(this);
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::HostUploadInitialDataBarrier"),
		[KeepAlive = MoveTemp(KeepAlive), FullSubresourceRange, FinalLayout](FRHICommandListBase& ExecutingCmdList)
		{
			FVulkanUploadContext& Context = FVulkanUploadContext::Get(ExecutingCmdList);
			FVulkanCommandBuffer& CommandBuffer = Context.GetCommandBuffer();
			ensure(CommandBuffer.IsOutsideRenderPass());
			UE::VulkanTexture::EmitPostUploadImageBarrier(&CommandBuffer, *KeepAlive, VK_IMAGE_LAYOUT_GENERAL, FinalLayout, FullSubresourceRange);
		});
	return true;
}


FVulkanTexture* FVulkanDynamicRHI::CreateTextureInternal(FRHICommandListBase& RHICmdList, const FRHITextureCreateDesc& CreateDesc)
{
	FCreateTextureResult CreateResult = BeginCreateTextureInternal(CreateDesc, nullptr);
	return FinalizeCreateTextureInternal(RHICmdList, CreateResult);
}

FVulkanTexture* FVulkanDynamicRHI::CreateTextureInternal(const FRHITextureCreateDesc& CreateDesc, const FRHITransientHeapAllocation& InTransientHeapAllocation)
{
	checkf(!EnumHasAnyFlags(CreateDesc.Flags, TexCreate_ReservedResource), TEXT("Can't use reserved resources with transient allocation."));
	FCreateTextureResult CreateResult = BeginCreateTextureInternal(CreateDesc, &InTransientHeapAllocation);
	return CreateResult.Texture;
}

FRHITextureInitializer FVulkanDynamicRHI::RHICreateTextureInitializer(FRHICommandListBase& RHICmdList, const FRHITextureCreateDesc& CreateDesc)
{
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(CreateDesc.OwnerName, ELLMTagSet::Assets);
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(CreateDesc.GetTraceClassName(), ELLMTagSet::AssetClasses);
	UE_TRACE_METADATA_SCOPE_ASSET_FNAME(CreateDesc.DebugName, CreateDesc.GetTraceClassName(), CreateDesc.OwnerName);

	if (CreateDesc.InitAction == ERHITextureInitAction::Default)
	{
		return UE::RHICore::FDefaultTextureInitializer(RHICmdList, CreateTextureInternal(RHICmdList, CreateDesc));
	}

	// Validate InitAction up-front before allocating any texture or staging buffer.
	if (CreateDesc.InitAction != ERHITextureInitAction::BulkData && CreateDesc.InitAction != ERHITextureInitAction::Initializer)
	{
		return UE::RHICore::HandleUnknownTextureInitializerInitAction(RHICmdList, CreateDesc);
	}

	FCreateTextureResult CreateResult = BeginCreateTextureInternal(CreateDesc, nullptr);
	const bool bHasImage = (CreateResult.Texture != nullptr)
		&& (CreateResult.Texture->Image != VK_NULL_HANDLE)
		&& (CreateResult.Texture->GetCpuReadbackBuffer() == nullptr)
		&& !EnumHasAnyFlags(CreateDesc.Flags, TexCreate_CPUReadback);

	const bool bDecodedVolume = CreateResult.Texture && CreateResult.Texture->IsDecodedVolume();
	const VkFormat PhysicalFormat = bDecodedVolume
		? UEToVkTextureFormat(CreateDesc.Format, false)
		: (CreateResult.Texture ? CreateResult.Texture->StorageFormat : VK_FORMAT_UNDEFINED);
	const VkImageAspectFlags InitCopyAspect = CreateResult.Texture ? CreateResult.Texture->GetFullAspectMask() : VK_IMAGE_ASPECT_COLOR_BIT;
	const bool bMultiPlanar = UE::VulkanTexture::IsMultiPlanarVulkanFormat(CreateDesc.Format, PhysicalFormat);
	const bool bPhysicalMatchesLogical = UE::VulkanTexture::DoesPhysicalLayoutMatchLogical(CreateDesc.Format, PhysicalFormat, InitCopyAspect);
	const bool bConvertibleFallback = !bMultiPlanar && !bPhysicalMatchesLogical && UE::VulkanTexture::HasConvertiblePhysicalFallback(CreateDesc.Format, PhysicalFormat);

	// Restrict host image copies to single-aspect single-sample single-plane color images with HOST_TRANSFER usage
	// and matching physical/logical texel layout. Host copies can't decode volumes.
	const bool bUseHostImageCopies = bHasImage
		&& !bDecodedVolume
		&& Device->GetOptionalExtensions().HasEXTHostImageCopy
		&& !CreateResult.bClear
		&& !bMultiPlanar
		&& (CreateDesc.NumSamples <= 1)
		&& bPhysicalMatchesLogical
		&& VKHasAllFlags(CreateResult.Texture->ImageUsageFlags, VK_IMAGE_USAGE_HOST_TRANSFER_BIT)
		&& (CreateResult.Texture->GetFullAspectMask() == VK_IMAGE_ASPECT_COLOR_BIT);

	// Defer initial layout transition and clear for ALL BulkData/Initializer paths (both host-copy and staging)
	// so we never issue a redundant initial transition/clear before uploading from VK_IMAGE_LAYOUT_UNDEFINED,
	// and transition once at completion to the caller's actual requested InitialState (SRV, UAV/GENERAL, RTV, DSV, etc.).
	const VkImageLayout OriginalDefaultLayout = CreateResult.DefaultLayout;
	CreateResult.DefaultLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	CreateResult.bClear = false;
	FVulkanTexture* Texture = FinalizeCreateTextureInternal(RHICmdList, CreateResult);
	const VkImageLayout SafeFinalLayout = (OriginalDefaultLayout != VK_IMAGE_LAYOUT_UNDEFINED)
		? OriginalDefaultLayout
		: (bHasImage ? UE::VulkanTexture::GetValidPostUploadLayout(*Texture) : VK_IMAGE_LAYOUT_UNDEFINED);

	uint64 LogicalUploadSize = 0;
	const bool bValidLogicalSize = UE::RHITextureUtils::CalculateCheckedTextureSize(CreateDesc, LogicalUploadSize) && LogicalUploadSize > 0;

	// For rejected/unsupported Initializer paths, supply owned zero-initialized logical scratch memory
	// (upfront up to 256 MiB, or per-subresource on-demand for larger textures) so direct Subresource.Data
	// writers (e.g. SystemTextures, GlobalRenderResources) never dereference nullptr prior to Finalize().
	auto MakeRejectedSafeInitializer = [&RHICmdList, Texture, SafeFinalLayout, bHasImage, bValidLogicalSize, LogicalUploadSize, InitAction = CreateDesc.InitAction]() -> FRHITextureInitializer
	{
		TRefCountPtr<FVulkanTexture> TextureRef(Texture);
		if (InitAction == ERHITextureInitAction::BulkData)
		{
			if (bHasImage)
			{
				Texture->InitializeZeroAndTransition(RHICmdList, SafeFinalLayout);
			}
			return UE::RHICore::FDefaultTextureInitializer(RHICmdList, Texture);
		}

		// Use the shared 64 MiB aggregate-capped discard scratch pool so rejected multi-GiB GPU textures
		// cannot reproduce unbounded CPU allocations while still protecting small direct Subresource.Data writers.
		TSharedPtr<UE::RHICore::FDiscardScratchPool> ScratchPool = MakeShared<UE::RHICore::FDiscardScratchPool>();

		return UE::RHICore::FBaseTextureInitializerImplementation(RHICmdList, Texture, nullptr, 0,
			[Texture = MoveTemp(TextureRef), ScratchPool, bHasImage, SafeFinalLayout](FRHICommandListBase& InRHICmdList) mutable
			{
				if (bHasImage)
				{
					Texture->InitializeZeroAndTransition(InRHICmdList, SafeFinalLayout);
				}
				ScratchPool->ReleaseAll();
				return TRefCountPtr<FRHITexture>(MoveTemp(Texture));
			},
			[Texture = TRefCountPtr<FVulkanTexture>(Texture), ScratchPool](FRHITextureInitializer::FSubresourceIndex SubresourceIndex) -> FRHITextureSubresourceInitializer
			{
				FRHITextureSubresourceInitializer Result{};
				uint64 Offset = 0;
				uint64 SubresourceStride = 0;
				uint64 SubresourceSize = 0;
				if (!UE::VulkanTexture::CalculateCheckedSubresourceOffset(Texture->GetDesc(), SubresourceIndex, Offset, SubresourceStride, SubresourceSize)
					|| SubresourceSize == 0)
				{
					return Result;
				}
				const uint64 SubKey = (static_cast<uint64>(SubresourceIndex.FaceIndex) << 40)
					| (static_cast<uint64>(SubresourceIndex.ArrayIndex) << 16)
					| static_cast<uint64>(SubresourceIndex.MipIndex);
				if (void* SubScratch = ScratchPool->GetOrAllocate(SubKey, SubresourceSize))
				{
					Result.Data = SubScratch;
					Result.Stride = SubresourceStride;
					Result.Size = SubresourceSize;
				}
				return Result;
			});
	};

	if (bUseHostImageCopies)
	{
		if (CreateDesc.InitAction == ERHITextureInitAction::BulkData)
		{
			// Hold an owning ref across HostUploadInitialData so the RHI barrier lambda's KeepAlive
			// (including synchronous RHICmdList.Bypass() execution) never drops refcount 1 -> 0 before
			// FDefaultTextureInitializer takes ownership.
			TRefCountPtr<FVulkanTexture> TextureRef(Texture);
			const uint8* BulkPtr = CreateDesc.BulkData ? reinterpret_cast<const uint8*>(CreateDesc.BulkData->GetResourceBulkData()) : nullptr;
			const uint64 BulkSize = CreateDesc.BulkData ? static_cast<uint64>(CreateDesc.BulkData->GetResourceBulkDataSize()) : 0ull;
			const bool bUploaded = Texture->HostUploadInitialData(RHICmdList, BulkPtr, BulkSize, SafeFinalLayout);
			if (CreateDesc.BulkData)
			{
				CreateDesc.BulkData->Discard();
			}
			if (!bUploaded)
			{
				Texture->InitializeZeroAndTransition(RHICmdList, SafeFinalLayout);
			}

			return UE::RHICore::FDefaultTextureInitializer(RHICmdList, Texture);
		}
		else
		{
			if (!bValidLogicalSize)
			{
				UE_LOG(LogVulkanRHI, Error, TEXT("RHICreateTextureInitializer: Invalid/overflowing texture size for host upload; zero-initializing deterministically."));
				return MakeRejectedSafeInitializer();
			}
			uint8* UploadMemory = reinterpret_cast<uint8*>(FMemory::Malloc(LogicalUploadSize));
			if (!UploadMemory)
			{
				UE_LOG(LogVulkanRHI, Error, TEXT("RHICreateTextureInitializer: Failed to allocate %llu B host upload memory; zero-initializing deterministically."), LogicalUploadSize);
				return MakeRejectedSafeInitializer();
			}
			FMemory::Memzero(UploadMemory, LogicalUploadSize);

			return UE::RHICore::FBaseTextureInitializerImplementation(RHICmdList, Texture, UploadMemory, LogicalUploadSize,
				[Texture = TRefCountPtr<FVulkanTexture>(Texture), UploadMemory = UE::RHICore::FInitializerScopedMemory(UploadMemory), LogicalUploadSize, SafeFinalLayout](FRHICommandListBase& InRHICmdList) mutable
				{
					const bool bUploaded = UploadMemory.Pointer
						&& Texture->HostUploadInitialData(InRHICmdList, reinterpret_cast<const uint8*>(UploadMemory.Pointer), LogicalUploadSize, SafeFinalLayout);
					if (!bUploaded)
					{
						Texture->InitializeZeroAndTransition(InRHICmdList, SafeFinalLayout);
					}
					return TRefCountPtr<FRHITexture>(MoveTemp(Texture));
				},
				[Texture = TRefCountPtr<FVulkanTexture>(Texture), UploadMemory, LogicalUploadSize](FRHITextureInitializer::FSubresourceIndex SubresourceIndex) mutable
				{
					FRHITextureSubresourceInitializer Result{};
					const FRHITextureDesc& TextureDesc = Texture->GetDesc();

					uint64 Offset = 0;
					uint64 SubresourceStride = 0;
					uint64 SubresourceSize = 0;
					if (!UE::VulkanTexture::CalculateCheckedSubresourceOffset(TextureDesc, SubresourceIndex, Offset, SubresourceStride, SubresourceSize)
						|| SubresourceSize > LogicalUploadSize
						|| Offset > (LogicalUploadSize - SubresourceSize))
					{
						UE_LOG(LogVulkanRHI, Error, TEXT("VulkanRHI Host Initializer: Subresource(Face=%d,Array=%d,Mip=%d) out of bounds (Offset=%llu, Size=%llu, Capacity=%llu)."),
							SubresourceIndex.FaceIndex, SubresourceIndex.ArrayIndex, SubresourceIndex.MipIndex,
							Offset, SubresourceSize, LogicalUploadSize);
						return Result;
					}

					Result.Data = UploadMemory + Offset;
					Result.Stride = SubresourceStride;
					Result.Size = SubresourceSize;
					return Result;
				}
			);
		}
	}
	else
	{
		const uint32 LayerCount = Texture->GetNumberOfArrayLevels();
		const VkImageAspectFlags CopyAspect = Texture->GetFullAspectMask();
		const uint64 MipOffsetAlign = UE::VulkanTexture::GetStagingMipOffsetAlignment(CreateDesc.Format, PhysicalFormat, CopyAspect);
		uint64 PhysicalUploadSize = 0;
		const bool bValidPhysicalSize = UE::VulkanTexture::CalculateCheckedPhysicalTextureSize(CreateDesc, PhysicalFormat, LayerCount, PhysicalUploadSize, MipOffsetAlign, CopyAspect)
			&& PhysicalUploadSize > 0
			&& PhysicalUploadSize <= static_cast<uint64>(MAX_uint32);
		const bool bFormatUploadable = bPhysicalMatchesLogical || bConvertibleFallback;
		const bool bSingleAspect = (FMath::CountBits(static_cast<uint32>(Texture->GetFullAspectMask())) == 1);
		const bool bHasTransferDst = bHasImage && VKHasAllFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		const bool bSingleSample = (CreateDesc.NumSamples <= 1);

		if (!bHasImage || bMultiPlanar || !bValidLogicalSize || !bValidPhysicalSize || !bFormatUploadable || !bSingleAspect || !bHasTransferDst || !bSingleSample)
		{
			UE_LOG(LogVulkanRHI, Error, TEXT("VulkanRHI RHICreateTextureInitializer: Rejecting incompatible/unrepresentable staging upload (HasImage=%d, MultiPlanar=%d, LogicalValid=%d, PhysicalSize=%llu, FormatCompat=%d, Aspect=0x%x, Usage=0x%x, Samples=%u); handling deterministically."),
				bHasImage ? 1 : 0, bMultiPlanar ? 1 : 0, bValidLogicalSize ? 1 : 0, PhysicalUploadSize, bFormatUploadable ? 1 : 0, static_cast<uint32>(Texture->GetFullAspectMask()), static_cast<uint32>(Texture->ImageUsageFlags), static_cast<uint32>(CreateDesc.NumSamples));
			if (CreateDesc.InitAction == ERHITextureInitAction::BulkData && CreateDesc.BulkData)
			{
				CreateDesc.BulkData->Discard();
			}
			return MakeRejectedSafeInitializer();
		}

		// Convertible physical-format fallback path (R11G11B10 -> RGB16F/RGBA16F, B5G5R5A1 -> BGRA8/R5G5B5A1, ShadowDepth -> D16):
		// keeps CPU subresource layout at logical BlockBytes while uploading properly converted, offset-aligned physical texels.
		if (bConvertibleFallback)
		{
			if (CreateDesc.InitAction == ERHITextureInitAction::BulkData)
			{
				UE::VulkanTexture::FVulkanScopedStagingBuffer ScopedUpload(Device, Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(PhysicalUploadSize)));
				void* const UploadData = ScopedUpload.Buffer ? ScopedUpload.Buffer->GetMappedPointer() : nullptr;
				if (!ScopedUpload.Buffer || !UploadData || static_cast<uint64>(ScopedUpload.Buffer->GetSize()) < PhysicalUploadSize)
				{
					UE_LOG(LogVulkanRHI, Error, TEXT("VulkanRHI RHICreateTextureInitializer: Staging allocation failed for fallback format (%llu B); zero-initializing."), PhysicalUploadSize);
					ScopedUpload.Reset();
					if (CreateDesc.BulkData)
					{
						CreateDesc.BulkData->Discard();
					}
					return MakeRejectedSafeInitializer();
				}

				const uint8* SrcPtr = CreateDesc.BulkData ? reinterpret_cast<const uint8*>(CreateDesc.BulkData->GetResourceBulkData()) : nullptr;
				const uint64 SrcSize = CreateDesc.BulkData ? static_cast<uint64>(CreateDesc.BulkData->GetResourceBulkDataSize()) : 0ull;
				UE::VulkanTexture::CopyOrConvertLogicalToAlignedPhysicalStaging(
					CreateDesc, PhysicalFormat, LayerCount, MipOffsetAlign, /*bConvertFallback=*/true,
					SrcPtr, SrcSize, static_cast<uint8*>(UploadData), PhysicalUploadSize, CopyAspect);
				if (CreateDesc.BulkData)
				{
					CreateDesc.BulkData->Discard();
				}

				return UE::RHICore::FBaseTextureInitializerImplementation(RHICmdList, Texture, UploadData, PhysicalUploadSize,
					[Texture = TRefCountPtr<FVulkanTexture>(Texture), ScopedUpload = MoveTemp(ScopedUpload), SafeFinalLayout](FRHICommandListBase& InRHICmdList) mutable
					{
						Texture->UploadInitialData(InRHICmdList, ScopedUpload.Relinquish(), SafeFinalLayout);
						return TRefCountPtr<FRHITexture>(MoveTemp(Texture));
					},
					[](FRHITextureInitializer::FSubresourceIndex) -> FRHITextureSubresourceInitializer
					{
						return FRHITextureSubresourceInitializer{};
					});
			}
			else
			{
				uint8* LogicalScratch = reinterpret_cast<uint8*>(FMemory::Malloc(LogicalUploadSize));
				if (!LogicalScratch)
				{
					return MakeRejectedSafeInitializer();
				}
				FMemory::Memzero(LogicalScratch, LogicalUploadSize);

				return UE::RHICore::FBaseTextureInitializerImplementation(RHICmdList, Texture, LogicalScratch, LogicalUploadSize,
					[Device = this->Device, Texture = TRefCountPtr<FVulkanTexture>(Texture), LogicalScratch = UE::RHICore::FInitializerScopedMemory(LogicalScratch), LogicalUploadSize, PhysicalUploadSize, PhysicalFormat, LayerCount, MipOffsetAlign, CopyAspect, SafeFinalLayout](FRHICommandListBase& InRHICmdList) mutable
					{
						UE::VulkanTexture::FVulkanScopedStagingBuffer ScopedUpload(Device, Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(PhysicalUploadSize)));
						void* const UploadData = ScopedUpload.Buffer ? ScopedUpload.Buffer->GetMappedPointer() : nullptr;
						if (LogicalScratch.Pointer && ScopedUpload.Buffer && UploadData && static_cast<uint64>(ScopedUpload.Buffer->GetSize()) >= PhysicalUploadSize)
						{
							UE::VulkanTexture::CopyOrConvertLogicalToAlignedPhysicalStaging(
								Texture->GetDesc(), PhysicalFormat, LayerCount, MipOffsetAlign, /*bConvertFallback=*/true,
								reinterpret_cast<const uint8*>(LogicalScratch.Pointer), LogicalUploadSize, static_cast<uint8*>(UploadData), PhysicalUploadSize, CopyAspect);
							Texture->UploadInitialData(InRHICmdList, ScopedUpload.Relinquish(), SafeFinalLayout);
						}
						else
						{
							ScopedUpload.Reset();
							Texture->InitializeZeroAndTransition(InRHICmdList, SafeFinalLayout);
						}
						return TRefCountPtr<FRHITexture>(MoveTemp(Texture));
					},
					[Texture = TRefCountPtr<FVulkanTexture>(Texture), LogicalScratch, LogicalUploadSize](FRHITextureInitializer::FSubresourceIndex SubresourceIndex) mutable
					{
						FRHITextureSubresourceInitializer Result{};
						uint64 Offset = 0;
						uint64 SubresourceStride = 0;
						uint64 SubresourceSize = 0;
						if (!UE::VulkanTexture::CalculateCheckedSubresourceOffset(Texture->GetDesc(), SubresourceIndex, Offset, SubresourceStride, SubresourceSize)
							|| SubresourceSize > LogicalUploadSize
							|| Offset > (LogicalUploadSize - SubresourceSize))
						{
							return Result;
						}
						Result.Data = LogicalScratch + Offset;
						Result.Stride = SubresourceStride;
						Result.Size = SubresourceSize;
						return Result;
					});
			}
		}

		// Standard matching-format staging buffer transfer with RAII cleanup on abandoned initializers.
		UE::VulkanTexture::FVulkanScopedStagingBuffer ScopedUpload(Device, Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(PhysicalUploadSize)));
		VulkanRHI::FStagingBuffer* const RawUploadBuffer = ScopedUpload.Buffer;
		void* const UploadData = RawUploadBuffer ? RawUploadBuffer->GetMappedPointer() : nullptr;
		const uint64 StagingCapacity = RawUploadBuffer ? static_cast<uint64>(RawUploadBuffer->GetSize()) : 0ull;
		if (!RawUploadBuffer || !UploadData || StagingCapacity < PhysicalUploadSize)
		{
			UE_LOG(LogVulkanRHI, Error, TEXT("VulkanRHI RHICreateTextureInitializer: Staging buffer acquisition failed or undersized (Need=%llu, Got=%llu); zero-initializing."),
				PhysicalUploadSize, StagingCapacity);
			ScopedUpload.Reset();
			if (CreateDesc.InitAction == ERHITextureInitAction::BulkData && CreateDesc.BulkData)
			{
				CreateDesc.BulkData->Discard();
			}
			return MakeRejectedSafeInitializer();
		}

		UE::RHICore::FBaseTextureInitializerImplementation Initializer(RHICmdList, Texture, UploadData, PhysicalUploadSize,
			[Texture = TRefCountPtr<FVulkanTexture>(Texture), ScopedUpload = MoveTemp(ScopedUpload), SafeFinalLayout](FRHICommandListBase& InRHICmdList) mutable
			{
				Texture->UploadInitialData(InRHICmdList, ScopedUpload.Relinquish(), SafeFinalLayout);
				return TRefCountPtr<FRHITexture>(MoveTemp(Texture));
			},
			[Texture = TRefCountPtr<FVulkanTexture>(Texture), RawUploadBuffer, PhysicalUploadSize, MipOffsetAlign](FRHITextureInitializer::FSubresourceIndex SubresourceIndex) mutable
			{
				FRHITextureSubresourceInitializer Result{};
				const uint64 Capacity = FMath::Min<uint64>(PhysicalUploadSize, static_cast<uint64>(RawUploadBuffer->GetSize()));
				void* const MappedPtr = RawUploadBuffer->GetMappedPointer();
				if (!MappedPtr || Capacity == 0)
				{
					return Result;
				}

				const FRHITextureDesc& TextureDesc = Texture->GetDesc();
				uint64 Offset = 0;
				uint64 SubresourceStride = 0;
				uint64 SubresourceSize = 0;
				if (!UE::VulkanTexture::CalculateCheckedSubresourceOffset(TextureDesc, SubresourceIndex, Offset, SubresourceStride, SubresourceSize, MipOffsetAlign)
					|| SubresourceSize > Capacity
					|| Offset > (Capacity - SubresourceSize))
				{
					UE_LOG(LogVulkanRHI, Error, TEXT("VulkanRHI Staging Initializer: Subresource(Face=%d,Array=%d,Mip=%d) out of bounds (Offset=%llu, Size=%llu, Capacity=%llu)."),
						SubresourceIndex.FaceIndex, SubresourceIndex.ArrayIndex, SubresourceIndex.MipIndex,
						Offset, SubresourceSize, Capacity);
					return Result;
				}

				Result.Data = reinterpret_cast<uint8*>(MappedPtr) + Offset;
				Result.Stride = SubresourceStride;
				Result.Size = SubresourceSize;

				return Result;
			}
		);

		if (CreateDesc.InitAction == ERHITextureInitAction::BulkData)
		{
			if (PhysicalUploadSize != LogicalUploadSize)
			{
				// Inter-mip alignment padding required (e.g. odd-sized D16 depth mips needing 4-byte bufferOffset alignment):
				// unpack tightly-packed BulkData mips into their aligned physical staging offsets.
				const uint8* SrcPtr = CreateDesc.BulkData ? reinterpret_cast<const uint8*>(CreateDesc.BulkData->GetResourceBulkData()) : nullptr;
				const uint64 SrcSize = CreateDesc.BulkData ? static_cast<uint64>(CreateDesc.BulkData->GetResourceBulkDataSize()) : 0ull;
				UE::VulkanTexture::CopyOrConvertLogicalToAlignedPhysicalStaging(
					CreateDesc, PhysicalFormat, LayerCount, MipOffsetAlign, /*bConvertFallback=*/false,
					SrcPtr, SrcSize, static_cast<uint8*>(UploadData), PhysicalUploadSize, CopyAspect);
			}
			else
			{
				UE::RHICore::CopyBulkDataToWritableMemoryChecked(
					UploadData,
					PhysicalUploadSize,
					CreateDesc.BulkData,
					TEXT("VulkanRHI::RHICreateTextureInitializer"));
			}
			if (CreateDesc.BulkData)
			{
				CreateDesc.BulkData->Discard();
			}

			return MoveTemp(Initializer);
		}
		else
		{
			// Zero-initialize recycled staging memory so partial subresource writes can never upload stale data.
			FMemory::Memzero(UploadData, PhysicalUploadSize);
			return MoveTemp(Initializer);
		}
	}
}

FTextureRHIRef FVulkanDynamicRHI::RHIAsyncCreateTexture2D(uint32 SizeX,uint32 SizeY,uint8 Format,uint32 NumMips,ETextureCreateFlags Flags, ERHIAccess InResourceState,void** InitialMipData,uint32 NumInitialMips, const TCHAR* DebugName, FGraphEventRef& OutCompletionEvent)
{
	UE_LOGF(LogVulkan, Fatal, "RHIAsyncCreateTexture2D is not supported");
	VULKAN_SIGNAL_UNIMPLEMENTED();
	return FTextureRHIRef();
}

static FCriticalSection GTextureMapLock;

FRHILockTextureResult FVulkanDynamicRHI::RHILockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments)
{
	LLM_SCOPE_VULKAN(ELLMTagVulkan::VulkanTextures);

	FRHILockTextureResult Result{};
	FVulkanTexture* Texture = ResourceCast(Arguments.Texture);
	if (!Texture)
	{
		return Result;
	}

	if (Arguments.LockMode == RLM_ReadOnly)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("RHILockTexture: RLM_ReadOnly is not supported on Vulkan textures; use a CPUReadback staging texture or ReadSurfaceData."));
		return Result;
	}

	const FRHITextureDesc& Desc = Texture->GetDesc();
	const uint32 FaceCount = Desc.IsTextureCube() ? 6u : 1u;
	const uint32 ArrayIndex = UE::RHICore::GetLockArrayIndex(Desc, Arguments);
	const uint32 LayerCount = Texture->GetNumberOfArrayLevels();
	const VkImageAspectFlags CopyAspect = Texture->GetPartialAspectMask();
	const bool bPhysicalMatchesLogical = UE::VulkanTexture::DoesPhysicalLayoutMatchLogical(Desc.Format, Texture->StorageFormat, CopyAspect);
	const bool bConvertibleFallback = !bPhysicalMatchesLogical && UE::VulkanTexture::HasConvertiblePhysicalFallback(Desc.Format, Texture->StorageFormat);

	if (Texture->Image == VK_NULL_HANDLE
		|| Texture->GetCpuReadbackBuffer() != nullptr
		|| EnumHasAnyFlags(Desc.Flags, TexCreate_CPUReadback)
		|| Desc.NumSamples > 1
		|| !VKHasAllFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT)
		|| FMath::CountBits(static_cast<uint32>(CopyAspect)) != 1
		|| UE::VulkanTexture::IsMultiPlanarVulkanFormat(Desc.Format, Texture->StorageFormat)
		|| (!bPhysicalMatchesLogical && !bConvertibleFallback)
		|| Arguments.MipIndex >= Desc.NumMips
		|| Arguments.FaceIndex >= FaceCount
		|| Arguments.ArrayIndex >= Desc.ArraySize
		|| ArrayIndex >= LayerCount)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("RHILockTexture: Rejected invalid lock (Image=%p, Samples=%u, Usage=0x%x, Aspect=0x%x, Mip=%u/%u, Array=%u/%u)."),
			Texture->Image, static_cast<uint32>(Desc.NumSamples), static_cast<uint32>(Texture->ImageUsageFlags), static_cast<uint32>(CopyAspect),
			Arguments.MipIndex, Desc.NumMips, ArrayIndex, LayerCount);
		return Result;
	}

	uint64 LogicalStride64 = 0;
	uint64 LogicalMipBytes = 0;
	uint64 PhysicalMipBytes = 0;
	if (!UE::RHITextureUtils::CalculateCheckedTextureMipSize(Desc, Arguments.MipIndex, LogicalStride64, LogicalMipBytes)
		|| !UE::VulkanTexture::CalculateCheckedPhysicalMipSize(Desc, Texture->StorageFormat, Arguments.MipIndex, PhysicalMipBytes, CopyAspect)
		|| LogicalStride64 > static_cast<uint64>(MAX_uint32))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("RHILockTexture: Checked mip size failed on mip %u."), Arguments.MipIndex);
		return Result;
	}

	const uint64 AllocBytes = FMath::Max<uint64>(LogicalMipBytes, PhysicalMipBytes);
	if (AllocBytes == 0 || AllocBytes > static_cast<uint64>(MAX_uint32))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("RHILockTexture: Unrepresentable staging size (%llu B) on mip %u."), AllocBytes, Arguments.MipIndex);
		return Result;
	}

	VulkanRHI::FStagingBuffer* StagingBuffer = Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(AllocBytes));
	void* MappedPtr = StagingBuffer ? StagingBuffer->GetMappedPointer() : nullptr;
	if (!StagingBuffer || !MappedPtr || static_cast<uint64>(StagingBuffer->GetSize()) < AllocBytes)
	{
		if (StagingBuffer)
		{
			Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
		}
		return Result;
	}

	{
		FScopeLock Lock(&GTextureMapLock);
		GRHILockTracker.Lock(Arguments, reinterpret_cast<void*>(StagingBuffer), false);
	}

	Result.Data = MappedPtr;
	Result.Stride = static_cast<uint32>(LogicalStride64);
	Result.ByteCount = LogicalMipBytes;
	return Result;
}

void FVulkanDynamicRHI::RHIUnlockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments)
{
	LLM_SCOPE_VULKAN(ELLMTagVulkan::VulkanTextures);

	VulkanRHI::FStagingBuffer* StagingBuffer = nullptr;
	EResourceLockMode LockedMode = RLM_WriteOnly;
	{
		FScopeLock Lock(&GTextureMapLock);
		FRHILockTracker::FTextureLockParams Params;
		if (!GRHILockTracker.TryUnlock(Arguments, Params))
		{
			UE_LOG(LogVulkanRHI, Error, TEXT("RHIUnlockTexture: Unmatched unlock for texture %p (Mip=%u, Array=%u); ignoring."),
				Arguments.Texture, Arguments.MipIndex, Arguments.ArrayIndex);
			return;
		}
		StagingBuffer = reinterpret_cast<VulkanRHI::FStagingBuffer*>(Params.Data);
		LockedMode = Params.LockMode;
	}
	if (!StagingBuffer)
	{
		return;
	}
	if (LockedMode == RLM_ReadOnly)
	{
		Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
		return;
	}

	FVulkanTexture* Texture = ResourceCast(Arguments.Texture);
	if (!Texture)
	{
		Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
		return;
	}

	const FRHITextureDesc& Desc = Texture->GetDesc();
	const uint32 ArrayIndex = UE::RHICore::GetLockArrayIndex(Desc, Arguments);
	const VkImageAspectFlags CopyAspect = Texture->GetPartialAspectMask();
	if (Texture->Image == VK_NULL_HANDLE
		|| Texture->GetCpuReadbackBuffer() != nullptr
		|| EnumHasAnyFlags(Desc.Flags, TexCreate_CPUReadback)
		|| Desc.NumSamples > 1
		|| !VKHasAllFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT)
		|| FMath::CountBits(static_cast<uint32>(CopyAspect)) != 1
		|| UE::VulkanTexture::IsMultiPlanarVulkanFormat(Desc.Format, Texture->StorageFormat)
		|| Arguments.MipIndex >= Desc.NumMips
		|| ArrayIndex >= Texture->GetNumberOfArrayLevels())
	{
		Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
		return;
	}

	// Convert logical texels -> physical Vulkan fallback format in-place when physical/logical layouts differ.
	if (UE::VulkanTexture::HasConvertiblePhysicalFallback(Desc.Format, Texture->StorageFormat))
	{
		uint64 LogicalStride64 = 0;
		uint64 LogicalMipBytes = 0;
		uint64 PhysicalMipBytes = 0;
		if (UE::RHITextureUtils::CalculateCheckedTextureMipSize(Desc, Arguments.MipIndex, LogicalStride64, LogicalMipBytes)
			&& UE::VulkanTexture::CalculateCheckedPhysicalMipSize(Desc, Texture->StorageFormat, Arguments.MipIndex, PhysicalMipBytes, CopyAspect)
			&& StagingBuffer->GetMappedPointer()
			&& static_cast<uint64>(StagingBuffer->GetSize()) >= FMath::Max(LogicalMipBytes, PhysicalMipBytes))
		{
			uint8* Mapped = static_cast<uint8*>(StagingBuffer->GetMappedPointer());
			UE::VulkanTexture::ConvertLogicalFallbackToPhysical(Desc.Format, Texture->StorageFormat, Mapped, LogicalMipBytes, Mapped, PhysicalMipBytes);
		}
		else
		{
			Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
			return;
		}
	}

	const uint32 MipWidth  = FMath::Max<uint32>(UE::RHITextureUtils::CalculateMipExtent(Desc.Extent.X, Arguments.MipIndex), 1u);
	const uint32 MipHeight = FMath::Max<uint32>(UE::RHITextureUtils::CalculateMipExtent(Desc.Extent.Y, Arguments.MipIndex), 1u);

	VkBufferImageCopy Region{};
	Region.imageSubresource.aspectMask = CopyAspect;
	Region.imageSubresource.mipLevel = Arguments.MipIndex;
	Region.imageSubresource.baseArrayLayer = ArrayIndex;
	Region.imageSubresource.layerCount = 1;
	Region.imageExtent.width = MipWidth;
	Region.imageExtent.height = MipHeight;
	Region.imageExtent.depth = 1;

	const bool bNeedsTransition = RHICmdList.NeedsExtraTransitions();
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::InternalLockWrite"),
		[Texture, Region, StagingBuffer, bNeedsTransition](FRHICommandListBase& ExecutingCmdList)
		{
			FVulkanTexture::InternalLockWrite(FVulkanCommandListContext::Get(ExecutingCmdList), Texture, Region, StagingBuffer, bNeedsTransition);
		});
}


void FVulkanDynamicRHI::InternalUpdateTexture2D(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, uint32 MipIndex, const FUpdateTextureRegion2D& UpdateRegion, uint32 SourcePitch, const uint8* SourceData)
{
	LLM_SCOPE_VULKAN(ELLMTagVulkan::VulkanTextures);
	if (!TextureRHI || !SourceData || UpdateRegion.Width == 0 || UpdateRegion.Height == 0)
	{
		return;
	}
	if (UpdateRegion.SrcX < 0 || UpdateRegion.SrcY < 0)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture2D: Negative source offset (SrcX=%d, SrcY=%d); skipping update."), UpdateRegion.SrcX, UpdateRegion.SrcY);
		return;
	}

	FVulkanTexture* Texture = ResourceCast(TextureRHI);
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const VkImageAspectFlags CopyAspect = Texture->GetPartialAspectMask();
	if (Texture->Image == VK_NULL_HANDLE
		|| Texture->GetCpuReadbackBuffer() != nullptr
		|| EnumHasAnyFlags(Desc.Flags, TexCreate_CPUReadback)
		|| Desc.NumSamples > 1
		|| !VKHasAllFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT)
		|| FMath::CountBits(static_cast<uint32>(CopyAspect)) != 1
		|| UE::VulkanTexture::IsMultiPlanarVulkanFormat(Desc.Format, Texture->StorageFormat)
		|| MipIndex >= Desc.NumMips)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture2D: Rejected invalid texture/mip state (Image=%p, Samples=%u, Usage=0x%x, Aspect=0x%x, Mip=%u/%u)."),
			Texture->Image, static_cast<uint32>(Desc.NumSamples), static_cast<uint32>(Texture->ImageUsageFlags), static_cast<uint32>(CopyAspect), MipIndex, Desc.NumMips);
		return;
	}

	const EPixelFormat UEFormat = TextureRHI->GetFormat();
	if (UEFormat == PF_Unknown || static_cast<int32>(UEFormat) >= PF_MAX)
	{
		return;
	}
	const FPixelFormatInfo& FormatInfo = GPixelFormats[UEFormat];
	if (FormatInfo.BlockSizeX <= 0 || FormatInfo.BlockSizeY <= 0 || FormatInfo.BlockSizeZ != 1 || FormatInfo.BlockBytes <= 0)
	{
		return;
	}
	const uint32 LogicalBlockBytes = static_cast<uint32>(FormatInfo.BlockBytes);
	const uint32 PhysicalBlockBytes = UE::VulkanTexture::GetPhysicalFormatBlockBytes(UEFormat, Texture->StorageFormat, CopyAspect);
	const bool bPhysicalMatchesLogical = UE::VulkanTexture::DoesPhysicalLayoutMatchLogical(UEFormat, Texture->StorageFormat, CopyAspect);
	const bool bConvertibleFallback = !bPhysicalMatchesLogical && UE::VulkanTexture::HasConvertiblePhysicalFallback(UEFormat, Texture->StorageFormat);
	if (PhysicalBlockBytes == 0 || (!bPhysicalMatchesLogical && !bConvertibleFallback))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture2D: Unsupported physical/logical format mismatch (UEFormat=%d, VkFormat=%d); skipping update."),
			static_cast<int32>(UEFormat), static_cast<int32>(Texture->StorageFormat));
		return;
	}

	const FUintVector3 MipExtents = UE::RHITextureUtils::CalculateMipExtents(Desc, MipIndex);
	if (UpdateRegion.DestX >= MipExtents.X || UpdateRegion.DestY >= MipExtents.Y)
	{
		return;
	}

	const uint32 ClampedWidth = FMath::Min(UpdateRegion.Width, MipExtents.X - UpdateRegion.DestX);
	const uint32 ClampedHeight = FMath::Min(UpdateRegion.Height, MipExtents.Y - UpdateRegion.DestY);
	const uint32 BlockSizeX = static_cast<uint32>(FormatInfo.BlockSizeX);
	const uint32 BlockSizeY = static_cast<uint32>(FormatInfo.BlockSizeY);
	const bool bWidthAlignedOrEdge = ((ClampedWidth % BlockSizeX) == 0) || ((UpdateRegion.DestX + ClampedWidth) == MipExtents.X);
	const bool bHeightAlignedOrEdge = ((ClampedHeight % BlockSizeY) == 0) || ((UpdateRegion.DestY + ClampedHeight) == MipExtents.Y);
	if (ClampedWidth == 0 || ClampedHeight == 0
		|| !bWidthAlignedOrEdge
		|| !bHeightAlignedOrEdge
		|| (UpdateRegion.DestX % BlockSizeX) != 0
		|| (UpdateRegion.DestY % BlockSizeY) != 0
		|| (static_cast<uint32>(UpdateRegion.SrcX) % BlockSizeX) != 0
		|| (static_cast<uint32>(UpdateRegion.SrcY) % BlockSizeY) != 0)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture2D: Unaligned block update region (Dest=%u,%u Size=%ux%u Mip=%ux%u Src=%d,%d Block=%ux%u); skipping update."),
			UpdateRegion.DestX, UpdateRegion.DestY, ClampedWidth, ClampedHeight, MipExtents.X, MipExtents.Y, UpdateRegion.SrcX, UpdateRegion.SrcY, BlockSizeX, BlockSizeY);
		return;
	}

	const uint32 SrcXInBlocks   = static_cast<uint32>(UpdateRegion.SrcX) / BlockSizeX;
	const uint32 SrcYInBlocks   = static_cast<uint32>(UpdateRegion.SrcY) / BlockSizeY;
	const uint32 WidthInBlocks  = FMath::DivideAndRoundUp<uint32>(ClampedWidth,  BlockSizeX);
	const uint32 HeightInBlocks = FMath::DivideAndRoundUp<uint32>(ClampedHeight, BlockSizeY);

	const uint64 LogicalRowBytes = static_cast<uint64>(WidthInBlocks) * static_cast<uint64>(LogicalBlockBytes);
	const uint64 SrcXByteOffset = static_cast<uint64>(SrcXInBlocks) * static_cast<uint64>(LogicalBlockBytes);
	if (LogicalRowBytes > static_cast<uint64>(SourcePitch) || SrcXByteOffset > (static_cast<uint64>(SourcePitch) - LogicalRowBytes))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture2D: SourcePitch %u insufficient for SrcX offset %llu + row width %llu; skipping update."),
			SourcePitch, SrcXByteOffset, LogicalRowBytes);
		return;
	}

	const VkPhysicalDeviceLimits& Limits = Device->GetLimits();

	const uint64 StagingPitch = static_cast<uint64>(WidthInBlocks) * static_cast<uint64>(PhysicalBlockBytes);
	if (HeightInBlocks > 0 && StagingPitch > (MAX_uint64 / HeightInBlocks))
	{
		return;
	}
	const uint64 UnalignedBytes = StagingPitch * static_cast<uint64>(HeightInBlocks);
	const uint64 Alignment = FMath::Max<uint64>(1ull, static_cast<uint64>(Limits.minMemoryMapAlignment));
	const uint64 StagingBufferSize = Align(UnalignedBytes, Alignment);
	if (StagingBufferSize == 0 || StagingBufferSize > static_cast<uint64>(MAX_uint32))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture2D: Unrepresentable staging size (%llu B)."), StagingBufferSize);
		return;
	}

	VulkanRHI::FStagingBuffer* StagingBuffer = Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(StagingBufferSize));
	void* RESTRICT StagingMemory = StagingBuffer ? StagingBuffer->GetMappedPointer() : nullptr;
	if (!StagingBuffer || !StagingMemory || static_cast<uint64>(StagingBuffer->GetSize()) < UnalignedBytes)
	{
		if (StagingBuffer)
		{
			Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
		}
		return;
	}

	const uint8* CopySrc = SourceData + SrcXByteOffset + static_cast<uint64>(SourcePitch) * static_cast<uint64>(SrcYInBlocks);
	uint8* CopyDst = static_cast<uint8*>(StagingMemory);
	for (uint32 BlockRow = 0; BlockRow < HeightInBlocks; BlockRow++)
	{
		if (bConvertibleFallback)
		{
			UE::VulkanTexture::ConvertLogicalFallbackToPhysical(UEFormat, Texture->StorageFormat, CopySrc, LogicalRowBytes, CopyDst, StagingPitch);
		}
		else
		{
			FMemory::Memcpy(CopyDst, CopySrc, LogicalRowBytes);
		}
		CopySrc += SourcePitch;
		CopyDst += StagingPitch;
	}

	VkBufferImageCopy Region{};
	Region.imageSubresource.aspectMask = CopyAspect;
	Region.imageSubresource.mipLevel = MipIndex;
	Region.imageSubresource.layerCount = 1;
	Region.imageOffset.x = static_cast<int32>(UpdateRegion.DestX);
	Region.imageOffset.y = static_cast<int32>(UpdateRegion.DestY);
	Region.imageExtent.width = ClampedWidth;
	Region.imageExtent.height = ClampedHeight;
	Region.imageExtent.depth = 1;

	const bool bNeedsTransition = RHICmdList.NeedsExtraTransitions();
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::InternalLockWrite"),
		[Texture, Region, StagingBuffer, bNeedsTransition](FRHICommandListBase& ExecutingCmdList)
		{
			FVulkanTexture::InternalLockWrite(FVulkanCommandListContext::Get(ExecutingCmdList), Texture, Region, StagingBuffer, bNeedsTransition);
		});
}

FUpdateTexture3DData FVulkanDynamicRHI::RHIBeginUpdateTexture3D(FRHICommandListBase& RHICmdList, FRHITexture* Texture, uint32 MipIndex, const struct FUpdateTextureRegion3D& UpdateRegion)
{
	uint64 RowPitch64 = 0;
	uint64 DepthPitch64 = 0;
	uint64 MemorySize = 0;
	// The Begin-owned scratch buffer starts at offset (0, 0, 0) for UpdateRegion.Width x Height x Depth,
	// so normalize SrcX/SrcY/SrcZ to 0 to guarantee RHIEndUpdateTexture3D never indexes beyond DataSizeBytes.
	FUpdateTextureRegion3D NormalizedRegion = UpdateRegion;
	NormalizedRegion.SrcX = 0;
	NormalizedRegion.SrcY = 0;
	NormalizedRegion.SrcZ = 0;

	bool bValid = (Texture != nullptr)
		&& (Texture->GetFormat() != PF_Unknown)
		&& (static_cast<int32>(Texture->GetFormat()) < PF_MAX)
		&& (UpdateRegion.Width > 0)
		&& (UpdateRegion.Height > 0)
		&& (UpdateRegion.Depth > 0);
	if (bValid)
	{
		const FPixelFormatInfo& FormatInfo = GPixelFormats[Texture->GetFormat()];
		const uint64 FormatSize = static_cast<uint64>(PixelFormatBlockBytes[Texture->GetFormat()]);
		if (FormatInfo.BlockSizeX <= 0 || FormatInfo.BlockSizeY <= 0 || FormatInfo.BlockSizeZ != 1 || FormatSize == 0)
		{
			bValid = false;
		}
		else
		{
			const uint64 WidthBlocks64 = static_cast<uint64>(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Width, static_cast<uint32>(FormatInfo.BlockSizeX)));
			const uint64 HeightBlocks64 = static_cast<uint64>(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Height, static_cast<uint32>(FormatInfo.BlockSizeY)));
			const uint64 Depth64 = static_cast<uint64>(UpdateRegion.Depth);
			if (WidthBlocks64 == 0 || HeightBlocks64 == 0 || WidthBlocks64 > (MAX_uint64 / FormatSize))
			{
				bValid = false;
			}
			else
			{
				RowPitch64 = WidthBlocks64 * FormatSize;
				if (RowPitch64 > static_cast<uint64>(MAX_int32) || RowPitch64 > (MAX_uint64 / HeightBlocks64))
				{
					bValid = false;
				}
				else
				{
					DepthPitch64 = RowPitch64 * HeightBlocks64;
					if (DepthPitch64 > static_cast<uint64>(MAX_int32) || DepthPitch64 > (MAX_uint64 / Depth64))
					{
						bValid = false;
					}
					else
					{
						MemorySize = DepthPitch64 * Depth64;
						// FUpdateTexture3DData::DataSizeBytes is uint32; reject sizes > MAX_uint32 before allocating.
						if (MemorySize == 0 || MemorySize > static_cast<uint64>(MAX_uint32))
						{
							bValid = false;
						}
					}
				}
			}
		}
	}

	uint8* Data = bValid ? reinterpret_cast<uint8*>(FMemory::Malloc(MemorySize)) : nullptr;
	if (!Data)
	{
		RowPitch64 = 0;
		DepthPitch64 = 0;
		MemorySize = 0;
	}

	return FUpdateTexture3DData(Texture, MipIndex, NormalizedRegion, static_cast<uint32>(RowPitch64), static_cast<uint32>(DepthPitch64), Data, static_cast<uint32>(MemorySize), GFrameNumberRenderThread);
}

void FVulkanDynamicRHI::RHIEndUpdateTexture3D(FRHICommandListBase& RHICmdList, FUpdateTexture3DData& UpdateData)
{
	check(IsInParallelRenderingThread());
	check(GFrameNumberRenderThread == UpdateData.FrameNumber);

	if (UpdateData.Data)
	{
		InternalUpdateTexture3D(RHICmdList, UpdateData.Texture, UpdateData.MipIndex, UpdateData.UpdateRegion, UpdateData.RowPitch, UpdateData.DepthPitch, UpdateData.Data, static_cast<uint64>(UpdateData.DataSizeBytes));
		FMemory::Free(UpdateData.Data);
		UpdateData.Data = nullptr;
	}
}

void FVulkanDynamicRHI::InternalUpdateTexture3D(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, uint32 MipIndex, const FUpdateTextureRegion3D& UpdateRegion, uint32 SourceRowPitch, uint32 SourceDepthPitch, const uint8* SourceData, uint64 SourceDataSizeBytes)
{
	LLM_SCOPE_VULKAN(ELLMTagVulkan::VulkanTextures);
	if (!TextureRHI || !SourceData || UpdateRegion.Width == 0 || UpdateRegion.Height == 0 || UpdateRegion.Depth == 0)
	{
		return;
	}
	if (UpdateRegion.SrcX < 0 || UpdateRegion.SrcY < 0 || UpdateRegion.SrcZ < 0)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: Negative source offset (Src=%d,%d,%d); skipping update."), UpdateRegion.SrcX, UpdateRegion.SrcY, UpdateRegion.SrcZ);
		return;
	}

	FVulkanTexture* Texture = ResourceCast(TextureRHI);
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const VkImageAspectFlags CopyAspect = Texture->GetPartialAspectMask();
	if (Texture->Image == VK_NULL_HANDLE
		|| Texture->GetCpuReadbackBuffer() != nullptr
		|| EnumHasAnyFlags(Desc.Flags, TexCreate_CPUReadback)
		|| Desc.NumSamples > 1
		|| !VKHasAllFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_TRANSFER_DST_BIT)
		|| FMath::CountBits(static_cast<uint32>(CopyAspect)) != 1
		|| UE::VulkanTexture::IsMultiPlanarVulkanFormat(Desc.Format, Texture->StorageFormat)
		|| MipIndex >= Desc.NumMips)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: Rejected invalid texture/mip state (Image=%p, Samples=%u, Usage=0x%x, Aspect=0x%x, Mip=%u/%u)."),
			Texture->Image, static_cast<uint32>(Desc.NumSamples), static_cast<uint32>(Texture->ImageUsageFlags), static_cast<uint32>(CopyAspect), MipIndex, Desc.NumMips);
		return;
	}

	const EPixelFormat PixelFormat = Desc.Format;
	if (PixelFormat == PF_Unknown || static_cast<int32>(PixelFormat) >= PF_MAX)
	{
		return;
	}
	const int32 BlockSizeX = GPixelFormats[PixelFormat].BlockSizeX;
	const int32 BlockSizeY = GPixelFormats[PixelFormat].BlockSizeY;
	const int32 BlockSizeZ = GPixelFormats[PixelFormat].BlockSizeZ;
	const uint32 LogicalBlockBytes = static_cast<uint32>(GPixelFormats[PixelFormat].BlockBytes);
	const uint32 PhysicalBlockBytes = UE::VulkanTexture::GetPhysicalFormatBlockBytes(PixelFormat, Texture->StorageFormat, CopyAspect);
	const bool bPhysicalMatchesLogical = UE::VulkanTexture::DoesPhysicalLayoutMatchLogical(PixelFormat, Texture->StorageFormat, CopyAspect);
	const bool bConvertibleFallback = !bPhysicalMatchesLogical && UE::VulkanTexture::HasConvertiblePhysicalFallback(PixelFormat, Texture->StorageFormat);
	if (BlockSizeX <= 0 || BlockSizeY <= 0 || BlockSizeZ != 1 || LogicalBlockBytes == 0 || PhysicalBlockBytes == 0 || (!bPhysicalMatchesLogical && !bConvertibleFallback))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: Unsupported format/block geometry (UEFormat=%d, VkFormat=%d, Block=%dx%dx%d); skipping update."),
			static_cast<int32>(PixelFormat), static_cast<int32>(Texture->StorageFormat), BlockSizeX, BlockSizeY, BlockSizeZ);
		return;
	}

	const uint32 TextureSizeX = UE::RHITextureUtils::CalculateMipExtent(Desc.Extent.X, MipIndex);
	const uint32 TextureSizeY = UE::RHITextureUtils::CalculateMipExtent(Desc.Extent.Y, MipIndex);
	const uint32 TextureSizeZ = UE::RHITextureUtils::CalculateMipExtent(Desc.Depth, MipIndex);
	if (UpdateRegion.DestX >= TextureSizeX || UpdateRegion.DestY >= TextureSizeY || UpdateRegion.DestZ >= TextureSizeZ)
	{
		return;
	}

	const uint32 ClampedWidth = FMath::Min(TextureSizeX - UpdateRegion.DestX, UpdateRegion.Width);
	const uint32 ClampedHeight = FMath::Min(TextureSizeY - UpdateRegion.DestY, UpdateRegion.Height);
	const uint32 ClampedDepth = FMath::Min(TextureSizeZ - UpdateRegion.DestZ, UpdateRegion.Depth);

	const uint32 BlockX = static_cast<uint32>(BlockSizeX);
	const uint32 BlockY = static_cast<uint32>(BlockSizeY);
	const bool bWidthAlignedOrEdge = ((ClampedWidth % BlockX) == 0) || ((UpdateRegion.DestX + ClampedWidth) == TextureSizeX);
	const bool bHeightAlignedOrEdge = ((ClampedHeight % BlockY) == 0) || ((UpdateRegion.DestY + ClampedHeight) == TextureSizeY);
	if (ClampedWidth == 0 || ClampedHeight == 0 || ClampedDepth == 0
		|| !bWidthAlignedOrEdge
		|| !bHeightAlignedOrEdge
		|| (UpdateRegion.DestX % BlockX) != 0
		|| (UpdateRegion.DestY % BlockY) != 0
		|| (static_cast<uint32>(UpdateRegion.SrcX) % BlockX) != 0
		|| (static_cast<uint32>(UpdateRegion.SrcY) % BlockY) != 0)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: Unaligned block update region (Dest=%u,%u,%u Size=%ux%ux%u Mip=%ux%ux%u Src=%d,%d,%d Block=%ux%u); skipping update."),
			UpdateRegion.DestX, UpdateRegion.DestY, UpdateRegion.DestZ, ClampedWidth, ClampedHeight, ClampedDepth,
			TextureSizeX, TextureSizeY, TextureSizeZ, UpdateRegion.SrcX, UpdateRegion.SrcY, UpdateRegion.SrcZ, BlockX, BlockY);
		return;
	}

	const VkPhysicalDeviceLimits& Limits = Device->GetLimits();

	const uint32 SrcXBlocks = static_cast<uint32>(UpdateRegion.SrcX) / BlockX;
	const uint32 SrcYBlocks = static_cast<uint32>(UpdateRegion.SrcY) / BlockY;
	const uint32 NumBlocksX = FMath::DivideAndRoundUp<uint32>(ClampedWidth, BlockX);
	const uint32 NumBlocksY = FMath::DivideAndRoundUp<uint32>(ClampedHeight, BlockY);
	const uint64 LogicalRowBytes = static_cast<uint64>(NumBlocksX) * static_cast<uint64>(LogicalBlockBytes);
	const uint64 SrcXByteOffset = static_cast<uint64>(SrcXBlocks) * static_cast<uint64>(LogicalBlockBytes);

	// Validate actual pitched row and slice spans (including SrcX/SrcY offsets and padded SourceRowPitch).
	if (LogicalRowBytes > static_cast<uint64>(SourceRowPitch)
		|| SrcXByteOffset > (static_cast<uint64>(SourceRowPitch) - LogicalRowBytes))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: SourceRowPitch %u insufficient for SrcX offset %llu + row bytes %llu; skipping update."),
			SourceRowPitch, SrcXByteOffset, LogicalRowBytes);
		return;
	}
	const uint64 TotalRowsAccessedInSlice = static_cast<uint64>(SrcYBlocks) + static_cast<uint64>(NumBlocksY);
	if (TotalRowsAccessedInSlice == 0)
	{
		return;
	}
	const uint64 RowPitch64 = static_cast<uint64>(SourceRowPitch);
	if ((TotalRowsAccessedInSlice - 1ull) > 0 && RowPitch64 > (MAX_uint64 / (TotalRowsAccessedInSlice - 1ull)))
	{
		return;
	}
	const uint64 LastRowOffsetInSlice = (TotalRowsAccessedInSlice - 1ull) * RowPitch64;
	const uint64 RowEndOffset = SrcXByteOffset + LogicalRowBytes;
	if (RowEndOffset > (MAX_uint64 - LastRowOffsetInSlice))
	{
		return;
	}
	const uint64 RequiredPitchedSliceBytes = LastRowOffsetInSlice + RowEndOffset;
	if (RequiredPitchedSliceBytes > static_cast<uint64>(SourceDepthPitch))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: SourceDepthPitch %u smaller than pitched slice span %llu; skipping update."),
			SourceDepthPitch, RequiredPitchedSliceBytes);
		return;
	}
	// Validate full 3D source span (including SrcZ and ClampedDepth) against SourceDataSizeBytes when known (e.g. RHIEndUpdateTexture3D).
	const uint64 LastSliceIndex = static_cast<uint64>(UpdateRegion.SrcZ) + static_cast<uint64>(ClampedDepth - 1u);
	const uint64 DepthPitch64 = static_cast<uint64>(SourceDepthPitch);
	if (LastSliceIndex > 0 && DepthPitch64 > (MAX_uint64 / LastSliceIndex))
	{
		return;
	}
	const uint64 LastSliceOffset = LastSliceIndex * DepthPitch64;
	if (RequiredPitchedSliceBytes > (MAX_uint64 - LastSliceOffset))
	{
		return;
	}
	const uint64 RequiredTotalSourceBytes = LastSliceOffset + RequiredPitchedSliceBytes;
	if (RequiredTotalSourceBytes > SourceDataSizeBytes)
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: Total source span %llu exceeds SourceDataSizeBytes %llu (SrcZ=%d, Depth=%u); skipping update."),
			RequiredTotalSourceBytes, SourceDataSizeBytes, UpdateRegion.SrcZ, ClampedDepth);
		return;
	}

	const uint64 DestRowPitch = static_cast<uint64>(NumBlocksX) * static_cast<uint64>(PhysicalBlockBytes);
	if (NumBlocksY > 0 && DestRowPitch > (MAX_uint64 / NumBlocksY))
	{
		return;
	}
	const uint64 DestSlicePitch = DestRowPitch * static_cast<uint64>(NumBlocksY);
	if (ClampedDepth > 0 && DestSlicePitch > (MAX_uint64 / ClampedDepth))
	{
		return;
	}
	const uint64 UnalignedVolumeBytes = DestSlicePitch * static_cast<uint64>(ClampedDepth);
	const uint64 Alignment = FMath::Max<uint64>(1ull, static_cast<uint64>(Limits.minMemoryMapAlignment));
	const uint64 BufferSize = Align(UnalignedVolumeBytes, Alignment);
	if (BufferSize == 0 || BufferSize > static_cast<uint64>(MAX_uint32))
	{
		UE_LOG(LogVulkanRHI, Error, TEXT("InternalUpdateTexture3D: Unrepresentable staging size (%llu B); skipping update."), BufferSize);
		return;
	}

	VulkanRHI::FStagingBuffer* StagingBuffer = Device->GetStagingManager().AcquireBuffer(static_cast<uint32>(BufferSize));
	void* RESTRICT Memory = StagingBuffer ? StagingBuffer->GetMappedPointer() : nullptr;
	if (!StagingBuffer || !Memory || static_cast<uint64>(StagingBuffer->GetSize()) < UnalignedVolumeBytes)
	{
		if (StagingBuffer)
		{
			Device->GetStagingManager().ReleaseBuffer(nullptr, StagingBuffer);
		}
		return;
	}

	const uint64 SrcSliceStartOffset = static_cast<uint64>(SrcYBlocks) * RowPitch64 + SrcXByteOffset;
	uint8* RESTRICT DestData = static_cast<uint8*>(Memory);
	for (uint32 Depth = 0; Depth < ClampedDepth; Depth++)
	{
		const uint64 SliceIndex = static_cast<uint64>(UpdateRegion.SrcZ) + static_cast<uint64>(Depth);
		const uint8* RESTRICT SourceRowData = SourceData + static_cast<uint64>(SourceDepthPitch) * SliceIndex + SrcSliceStartOffset;
		for (uint32 Height = 0; Height < NumBlocksY; ++Height)
		{
			if (bConvertibleFallback)
			{
				UE::VulkanTexture::ConvertLogicalFallbackToPhysical(PixelFormat, Texture->StorageFormat, SourceRowData, LogicalRowBytes, DestData, DestRowPitch);
			}
			else
			{
				FMemory::Memcpy(DestData, SourceRowData, LogicalRowBytes);
			}
			DestData += DestRowPitch;
			SourceRowData += SourceRowPitch;
		}
	}

	// For 3D vkCmdCopyBufferToImage, baseArrayLayer must be 0 and layerCount must be 1 (always valid with or
	// without Maintenance5/Maintenance9); InternalLockWrite separately transitions all 3D slices via VK_REMAINING_ARRAY_LAYERS.
	const VkBufferImageCopy Region = {
		.bufferOffset = 0,
		.bufferRowLength = 0,   // zero assumes tightly packed buffer
		.bufferImageHeight = 0, // zero assumes tightly packed buffer
		.imageSubresource = {
			.aspectMask = CopyAspect,
			.mipLevel = MipIndex,
			.baseArrayLayer = 0,
			.layerCount = 1
		},
		.imageOffset = {
			.x = static_cast<int32>(UpdateRegion.DestX),
			.y = static_cast<int32>(UpdateRegion.DestY),
			.z = static_cast<int32>(UpdateRegion.DestZ)
		},
		.imageExtent = {
			.width = ClampedWidth,
			.height = ClampedHeight,
			.depth = ClampedDepth
		}
	};

	const bool bNeedsTransition = RHICmdList.NeedsExtraTransitions();
	RHICmdList.EnqueueLambda(TEXT("FVulkanTexture::InternalLockWrite"),
		[Texture, Region, StagingBuffer, bNeedsTransition](FRHICommandListBase& ExecutingCmdList)
		{
			FVulkanTexture::InternalLockWrite(FVulkanCommandListContext::Get(ExecutingCmdList), Texture, Region, StagingBuffer, bNeedsTransition);
		});
}




FVulkanTexture::FVulkanTexture(FVulkanDevice& InDevice, const FRHITextureCreateDesc& InCreateDesc, const FRHITransientHeapAllocation* InTransientHeapAllocation)
	: FRHITexture(InCreateDesc)
	, Device(&InDevice)
	, ImageOwnerType(EImageOwnerType::LocalOwner)
{
	VULKAN_TRACK_OBJECT_CREATE(FVulkanTexture, this);
	FMemory::Memzero(MemoryRequirements);

	if (EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_CPUReadback))
	{
		check(InCreateDesc.NumSamples == 1); //not implemented
		check(InCreateDesc.ArraySize == 1);  //not implemented

		CpuReadbackBuffer = new FVulkanCpuReadbackBuffer;
		uint64 Size = 0;
		for (uint32 Mip = 0; Mip < InCreateDesc.NumMips; ++Mip)
		{
			uint64 LocalSize = 0;
			GetMipSize(Mip, LocalSize);
			CpuReadbackBuffer->MipOffsets[Mip] = Size;
			Size += LocalSize;
		}

		CpuReadbackBuffer->Buffer = InDevice.CreateBuffer(Size, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

		// Set minimum alignment to 16 bytes, as some buffers are used with CPU SIMD instructions
		const uint32 ForcedMinAlignment = 16u;
		const VulkanRHI::EVulkanAllocationFlags AllocFlags = VulkanRHI::EVulkanAllocationFlags::HostCached | VulkanRHI::EVulkanAllocationFlags::AutoBind;
		InDevice.GetMemoryManager().AllocateBufferMemory(Allocation, CpuReadbackBuffer->Buffer, AllocFlags, InCreateDesc.DebugName, ForcedMinAlignment);

		void* Memory = Allocation.GetMappedPointer(Device);
		FMemory::Memzero(Memory, Size);
		Allocation.FlushMappedMemory(Device);

		ImageOwnerType = EImageOwnerType::None;
		ViewFormat = StorageFormat = UEToVkTextureFormat(InCreateDesc.Format, false);

		// :todo-jn: Kept around temporarily for legacy defrag/eviction/stats
		VulkanRHI::vkGetBufferMemoryRequirements(InDevice.GetHandle(), CpuReadbackBuffer->Buffer, &MemoryRequirements);

		return;
	}

	const bool bIsTransientImage = (InTransientHeapAllocation != nullptr && InTransientHeapAllocation->IsValid());
	FImageCreateInfo ImageCreateInfo;
	FVulkanTexture::GenerateImageCreateInfo(ImageCreateInfo, InDevice, InCreateDesc, &StorageFormat, &ViewFormat, false, bIsTransientImage);
	bDecodedVolume = InCreateDesc.IsTexture3D() && InDevice.RequiresVolumeDecode(InCreateDesc.Format);

	VERIFYVULKANRESULT(VulkanRHI::vkCreateImage(InDevice.GetHandle(), &ImageCreateInfo.ImageCreateInfo, VULKAN_CPU_ALLOCATOR, &Image));

	// Fetch image size (and dedicated allocation requirements when transient aliasing is active)
	bool bRequiresDedicatedAllocation = false;
#if VULKAN_SUPPORTS_DEDICATED_ALLOCATION
	if (InTransientHeapAllocation != nullptr && InTransientHeapAllocation->IsValid())
	{
		VkImageMemoryRequirementsInfo2KHR ImageMemReqsInfo;
		ZeroVulkanStruct(ImageMemReqsInfo, VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2_KHR);
		ImageMemReqsInfo.image = Image;

		VkMemoryDedicatedRequirementsKHR DedicatedReqs;
		ZeroVulkanStruct(DedicatedReqs, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS_KHR);

		VkMemoryRequirements2 ImageMemReqs2;
		ZeroVulkanStruct(ImageMemReqs2, VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2_KHR);
		ImageMemReqs2.pNext = &DedicatedReqs;

		VulkanRHI::vkGetImageMemoryRequirements2(InDevice.GetHandle(), &ImageMemReqsInfo, &ImageMemReqs2);
		MemoryRequirements = ImageMemReqs2.memoryRequirements;
		bRequiresDedicatedAllocation = (DedicatedReqs.requiresDedicatedAllocation != VK_FALSE);
	}
	else
#endif
	{
		VulkanRHI::vkGetImageMemoryRequirements(InDevice.GetHandle(), Image, &MemoryRequirements);
	}

	VULKAN_SET_DEBUG_NAME(InDevice, VK_OBJECT_TYPE_IMAGE, Image, TEXT("%s:(FVulkanTexture*)0x%p"), InCreateDesc.DebugName ? InCreateDesc.DebugName : TEXT("?"), this);

	FullAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, true, true);
	PartialAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, false, true);

	// If VK_IMAGE_TILING_OPTIMAL is specified,
	// memoryTypeBits in vkGetImageMemoryRequirements will become 1
	// which does not support VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT.
	if (ImageCreateInfo.ImageCreateInfo.tiling != VK_IMAGE_TILING_OPTIMAL)
	{
		MemProps |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
	}

	const bool bRenderTarget = EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable);
	const bool bUAV = EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_UAV);
	const bool bExternal = EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_External);
	const bool bIsTransientResource = (InTransientHeapAllocation != nullptr) && InTransientHeapAllocation->IsValid();

	VkMemoryPropertyFlags MemoryFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

	bool bMemoryless = EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_Memoryless) && InDevice.GetDeviceMemoryManager().SupportsMemoryless();
	if (bMemoryless)
	{
		if (ensureMsgf(bRenderTarget, TEXT("Memoryless surfaces can only be used for render targets")))
		{
			MemoryFlags |= VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
		}
		else
		{
			bMemoryless = false;
		}
	}

	if (EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_ReservedResource))
	{
		check(!bIsTransientResource);
		ReservedResourceData = MakeUnique<FVulkanReservedResourceData>();
		ReservedResourceData->MemoryRequirements = MemoryRequirements;

		const uint64 SparseBlockSize = (uint64)CVarVulkanSparseImageAllocSizeMB.GetValueOnAnyThread() * 1024 * 1024;
		ReservedResourceData->LastBlockSize = Align(MemoryRequirements.size % SparseBlockSize, GRHIGlobals.ReservedResources.TileSizeInBytes);
		ReservedResourceData->BlockCount = MemoryRequirements.size / SparseBlockSize;
		if (ReservedResourceData->LastBlockSize == 0)
		{
			ReservedResourceData->LastBlockSize = SparseBlockSize;
		}
		else
		{
			ReservedResourceData->BlockCount++;
		}

		checkf(SparseBlockSize % ReservedResourceData->MemoryRequirements.alignment == 0,
			TEXT("The value of r.Vulkan.SparseImageAllocSizeMB (%dMB) is not compatible with this resource's tile size requirements (%lld)."),
			CVarVulkanSparseImageAllocSizeMB.GetValueOnAnyThread(), ReservedResourceData->MemoryRequirements.alignment);
		checkf(ReservedResourceData->LastBlockSize % ReservedResourceData->MemoryRequirements.alignment == 0,
			TEXT("The value of GRHIGlobals.ReservedResources.TileSizeInBytes (%d) is not compatible with this resource's tile size requirements (%lld)."),
			GRHIGlobals.ReservedResources.TileSizeInBytes, ReservedResourceData->MemoryRequirements.alignment);

		VulkanTextureAllocated(GetDesc(), MemoryRequirements.size);
	}
	else
	{
		bool bUseTransientAllocation = false;
		if (bIsTransientResource && !bMemoryless)
		{
			const FVulkanTransientHeap* TransientHeap = static_cast<const FVulkanTransientHeap*>(InTransientHeapAllocation->Heap);
			const uint32 HeapMemoryTypeIndex = TransientHeap ? TransientHeap->GetMemoryTypeIndex() : UINT32_MAX;
			const bool bMemoryTypeCompatible = (HeapMemoryTypeIndex < 32u) && ((MemoryRequirements.memoryTypeBits & (1u << HeapMemoryTypeIndex)) != 0);
			const bool bAlignmentOk = (MemoryRequirements.alignment == 0) || ((InTransientHeapAllocation->Offset % MemoryRequirements.alignment) == 0);
			const bool bSizeOk = (InTransientHeapAllocation->Size >= MemoryRequirements.size);
			bUseTransientAllocation = bMemoryTypeCompatible && !bRequiresDedicatedAllocation && bAlignmentOk && bSizeOk;
		}

		if (bUseTransientAllocation)
		{
			Allocation = FVulkanTransientHeap::GetVulkanAllocation(*InTransientHeapAllocation);
		}
		else
		{
			VulkanRHI::EVulkanAllocationMetaType MetaType = (bRenderTarget || bUAV) ? VulkanRHI::EVulkanAllocationMetaImageRenderTarget : VulkanRHI::EVulkanAllocationMetaImageOther;
	#if VULKAN_SUPPORTS_DEDICATED_ALLOCATION
			extern int32 GVulkanEnableDedicatedImageMemory;
			// Per https://developer.nvidia.com/what%E2%80%99s-your-vulkan-memory-type
			VkDeviceSize SizeToBeConsideredForDedicated = 12 * 1024 * 1024;
			const bool bAllowDedicatedHeuristic = (GVulkanEnableDedicatedImageMemory != 0) && (InDevice.GetVendorId() != EGpuVendorId::Arm);
			if ((bRequiresDedicatedAllocation || ((bRenderTarget || MemoryRequirements.size >= SizeToBeConsideredForDedicated) && bAllowDedicatedHeuristic)) && !bMemoryless)
			{
				const bool bForceDedicated = bRequiresDedicatedAllocation;
				if (!InDevice.GetMemoryManager().AllocateDedicatedImageMemory(Allocation, this, Image, MemoryFlags, MetaType, bExternal, bForceDedicated, __FILE__, __LINE__))
				{
					checkNoEntry();
				}
			}
			else
	#endif
			{
				if (!InDevice.GetMemoryManager().AllocateImageMemory(Allocation, this, MemoryRequirements, MemoryFlags, MetaType, bExternal, __FILE__, __LINE__))
				{
					checkNoEntry();
				}
			}

			// update rhi stats
			VulkanTextureAllocated(GetDesc(), Allocation.Size);
		}
		Allocation.BindImage(Device, Image);
	}

	Tiling = ImageCreateInfo.ImageCreateInfo.tiling;
	check(Tiling == VK_IMAGE_TILING_LINEAR || Tiling == VK_IMAGE_TILING_OPTIMAL);
	ImageUsageFlags = ImageCreateInfo.ImageCreateInfo.usage;

	LLM_SCOPE_VULKAN(ELLMTagVulkan::VulkanTextures);
	const VkImageViewType ViewType = GetViewType();
	const bool bIsSRGB = EnumHasAllFlags(InCreateDesc.Flags, TexCreate_SRGB);
	if (ViewFormat == VK_FORMAT_UNDEFINED)
	{
		StorageFormat = UEToVkTextureFormat(InCreateDesc.Format, false);
		ViewFormat = UEToVkTextureFormat(InCreateDesc.Format, bIsSRGB);
		checkf(StorageFormat != VK_FORMAT_UNDEFINED, TEXT("Pixel Format %d not defined!"), (int32)InCreateDesc.Format);
	}

	InitViews(ImageUsageFlags);
}

FVulkanTexture::FVulkanTexture(FVulkanDevice& InDevice, const FRHITextureCreateDesc& InCreateDesc, VkImage InImage, const FVulkanRHIExternalImageDeleteCallbackInfo& InExternalImageDeleteCallbackInfo)
	: FRHITexture(InCreateDesc)
	, Device(&InDevice)
	, Image(InImage)
	, ExternalImageDeleteCallbackInfo(InExternalImageDeleteCallbackInfo)
	, ImageOwnerType(EImageOwnerType::ExternalOwner)
{
	VULKAN_TRACK_OBJECT_CREATE(FVulkanTexture, this);
	FMemory::Memzero(MemoryRequirements);

	{
		StorageFormat = UEToVkTextureFormat(InCreateDesc.Format, false);

		checkf(InCreateDesc.Format == PF_Unknown || StorageFormat != VK_FORMAT_UNDEFINED, TEXT("PixelFormat %d, is not supported for images"), (int32)InCreateDesc.Format);

		ViewFormat = UEToVkTextureFormat(InCreateDesc.Format, EnumHasAllFlags(InCreateDesc.Flags, TexCreate_SRGB));
		FullAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, true, true);
		PartialAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, false, true);

		// Purely informative patching, we know that "TexCreate_Presentable" uses optimal tiling
		if (EnumHasAllFlags(InCreateDesc.Flags, TexCreate_Presentable) && GetTiling() == VK_IMAGE_TILING_MAX_ENUM)
		{
			Tiling = VK_IMAGE_TILING_OPTIMAL;
		}

		if (Image != VK_NULL_HANDLE)
		{
			ImageUsageFlags = GetUsageFlagsFromCreateFlags(InDevice, InCreateDesc.Flags);
#if VULKAN_ENABLE_WRAP_LAYER
			FWrapLayer::CreateImage(VK_SUCCESS, InDevice.GetHandle(), nullptr, &Image);
#endif
			VULKAN_SET_DEBUG_NAME(InDevice, VK_OBJECT_TYPE_IMAGE, Image, TEXT("%s:(FVulkanTexture*)0x%p"), InCreateDesc.DebugName ? InCreateDesc.DebugName : TEXT("?"), this);

			const bool bRenderTarget = EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable);
			const bool bDoInitialClear = bRenderTarget;
			const VkImageLayout InitialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // use undefinied to avoid transitioning the texture when aliasing

			if (!EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_Presentable))
			{
				FRHICommandList& RHICmdList = FRHICommandListExecutor::GetImmediateCommandList();
				SetInitialImageState(RHICmdList, InitialLayout, bDoInitialClear, InCreateDesc.ClearValue, false);
			}
		}
	}

	InitViews(DefaultImageUsageFlags);
}

#if PLATFORM_ANDROID

struct FVulkanAndroidTextureResources
{
	FVulkanDevice* Device;
	VkImage Image;
	VkDeviceMemory DeviceMemory;
	VkSamplerYcbcrConversion SamplerYcbcrConversion;
	AHardwareBuffer* HardwareBuffer;
};

static void CleanupVulkanAndroidTextureResources(void* UserData)
{
	check(UserData);
	FVulkanAndroidTextureResources* VulkanResources = static_cast<FVulkanAndroidTextureResources*>(UserData);

	if (VulkanResources->Device)
	{
		VulkanResources->Device->GetDeferredDeletionQueue().EnqueueFunc([VulkanResources](FVulkanDevice& Device)
		{
			if (VulkanResources->SamplerYcbcrConversion != VK_NULL_HANDLE)
			{
				VulkanRHI::vkDestroySamplerYcbcrConversion(Device.GetHandle(), VulkanResources->SamplerYcbcrConversion, VULKAN_CPU_ALLOCATOR);
			}

			if (VulkanResources->DeviceMemory != VK_NULL_HANDLE)
			{
				VulkanRHI::vkFreeMemory(Device.GetHandle(), VulkanResources->DeviceMemory, VULKAN_CPU_ALLOCATOR);
			}

			if (VulkanResources->Image != VK_NULL_HANDLE)
			{
				VulkanRHI::vkDestroyImage(Device.GetHandle(), VulkanResources->Image, VULKAN_CPU_ALLOCATOR);
			}

			if (VulkanResources->HardwareBuffer)
			{
				AHardwareBuffer_release(VulkanResources->HardwareBuffer);
			}

			delete VulkanResources;
		});
	}

}

FVulkanTexture::FVulkanTexture(FVulkanDevice& InDevice, const FRHITextureCreateDesc& InCreateDesc, const AHardwareBuffer_Desc& HardwareBufferDesc, AHardwareBuffer* HardwareBuffer)
	: FRHITexture(InCreateDesc)
	, Device(&InDevice)
	, ImageOwnerType(EImageOwnerType::ExternalOwner)
{
	VULKAN_TRACK_OBJECT_CREATE(FVulkanTexture, this);
	FMemory::Memzero(MemoryRequirements);

	check(HardwareBuffer);
	AHardwareBuffer_acquire(HardwareBuffer);

	VkDevice VulkanDevice = InDevice.GetHandle();

	VkAndroidHardwareBufferFormatPropertiesANDROID HardwareBufferFormatProperties;
	ZeroVulkanStruct(HardwareBufferFormatProperties, VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID);

	VkAndroidHardwareBufferPropertiesANDROID HardwareBufferProperties;
	ZeroVulkanStruct(HardwareBufferProperties, VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID);
	HardwareBufferProperties.pNext = &HardwareBufferFormatProperties;

	VERIFYVULKANRESULT(VulkanRHI::vkGetAndroidHardwareBufferPropertiesANDROID(VulkanDevice, HardwareBuffer, &HardwareBufferProperties));

	VkExternalFormatANDROID ExternalFormat;
	ZeroVulkanStruct(ExternalFormat, VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID);
	ExternalFormat.externalFormat = HardwareBufferFormatProperties.externalFormat;

	VkExternalMemoryImageCreateInfo ExternalMemoryImageCreateInfo;
	ZeroVulkanStruct(ExternalMemoryImageCreateInfo, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
	ExternalMemoryImageCreateInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
	ExternalMemoryImageCreateInfo.pNext = &ExternalFormat;

	VkImageCreateInfo ImageCreateInfo;
	ZeroVulkanStruct(ImageCreateInfo, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
	ImageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
	ImageCreateInfo.format = VK_FORMAT_UNDEFINED;
	ImageCreateInfo.extent.width = HardwareBufferDesc.width;
	ImageCreateInfo.extent.height = HardwareBufferDesc.height;
	ImageCreateInfo.extent.depth = 1;
	ImageCreateInfo.mipLevels = 1;
	ImageCreateInfo.arrayLayers = HardwareBufferDesc.layers;

	ImageCreateInfo.flags = 0;
	ImageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;

	ImageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	ImageCreateInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
	ImageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ImageCreateInfo.queueFamilyIndexCount = 0;
	ImageCreateInfo.pQueueFamilyIndices = nullptr;
	ImageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	ImageCreateInfo.pNext = &ExternalMemoryImageCreateInfo;

	VkImage VulkanImage;
	VERIFYVULKANRESULT(VulkanRHI::vkCreateImage(VulkanDevice, &ImageCreateInfo, VULKAN_CPU_ALLOCATOR, &VulkanImage));

	VkMemoryDedicatedAllocateInfo MemoryDedicatedAllocateInfo;
	ZeroVulkanStruct(MemoryDedicatedAllocateInfo, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
	MemoryDedicatedAllocateInfo.image = VulkanImage;
	MemoryDedicatedAllocateInfo.buffer = VK_NULL_HANDLE;

	VkImportAndroidHardwareBufferInfoANDROID ImportAndroidHardwareBufferInfo;
	ZeroVulkanStruct(ImportAndroidHardwareBufferInfo, VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID);
	ImportAndroidHardwareBufferInfo.buffer = HardwareBuffer;
	ImportAndroidHardwareBufferInfo.pNext = &MemoryDedicatedAllocateInfo;

	uint32 MemoryTypeBits = HardwareBufferProperties.memoryTypeBits;
	check(MemoryTypeBits > 0); // No index available, this should never happen
	uint32 MemoryTypeIndex = 0;
	for (;(MemoryTypeBits & 1) != 1; ++MemoryTypeIndex)
	{
		MemoryTypeBits >>= 1;
	}

	VkMemoryAllocateInfo MemoryAllocateInfo;
	ZeroVulkanStruct(MemoryAllocateInfo, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
	MemoryAllocateInfo.allocationSize = HardwareBufferProperties.allocationSize;
	MemoryAllocateInfo.memoryTypeIndex = MemoryTypeIndex;
	MemoryAllocateInfo.pNext = &ImportAndroidHardwareBufferInfo;

	VkDeviceMemory VulkanDeviceMemory;
	VERIFYVULKANRESULT(VulkanRHI::vkAllocateMemory(VulkanDevice, &MemoryAllocateInfo, VULKAN_CPU_ALLOCATOR, &VulkanDeviceMemory));
	VERIFYVULKANRESULT(VulkanRHI::vkBindImageMemory(VulkanDevice, VulkanImage, VulkanDeviceMemory, 0));

	VkSamplerYcbcrConversionCreateInfo SamplerYcbcrConversionCreateInfo;
	ZeroVulkanStruct(SamplerYcbcrConversionCreateInfo, VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO);
	SamplerYcbcrConversionCreateInfo.format = VK_FORMAT_UNDEFINED;
	SamplerYcbcrConversionCreateInfo.ycbcrModel = HardwareBufferFormatProperties.suggestedYcbcrModel;
	SamplerYcbcrConversionCreateInfo.ycbcrRange = HardwareBufferFormatProperties.suggestedYcbcrRange;
	SamplerYcbcrConversionCreateInfo.components = HardwareBufferFormatProperties.samplerYcbcrConversionComponents;
	SamplerYcbcrConversionCreateInfo.xChromaOffset = HardwareBufferFormatProperties.suggestedXChromaOffset;
	SamplerYcbcrConversionCreateInfo.yChromaOffset = HardwareBufferFormatProperties.suggestedYChromaOffset;
	SamplerYcbcrConversionCreateInfo.chromaFilter = VK_FILTER_LINEAR;
	SamplerYcbcrConversionCreateInfo.forceExplicitReconstruction = VK_FALSE;
	SamplerYcbcrConversionCreateInfo.pNext = &ExternalFormat;

	VkSamplerYcbcrConversion SamplerYcbcrConversion;
	VERIFYVULKANRESULT(VulkanRHI::vkCreateSamplerYcbcrConversion(VulkanDevice, &SamplerYcbcrConversionCreateInfo, VULKAN_CPU_ALLOCATOR, &SamplerYcbcrConversion));

	FVulkanAndroidTextureResources* VulkanAndroidTextureResources = new FVulkanAndroidTextureResources
	{
		&InDevice,
		VulkanImage,
		VulkanDeviceMemory,
		SamplerYcbcrConversion,
		HardwareBuffer
	};

	ExternalImageDeleteCallbackInfo =
	{
		VulkanAndroidTextureResources,
		CleanupVulkanAndroidTextureResources
	};

	Image = VulkanImage;

	// From here this is the same as the ctor that takes an VkImage, excepct for passing the SamplerYcbcrConversion to the view, 
	// possibly some code could be shared.
	{
		StorageFormat = UEToVkTextureFormat(InCreateDesc.Format, false);

		checkf(InCreateDesc.Format == PF_Unknown || StorageFormat != VK_FORMAT_UNDEFINED, TEXT("PixelFormat %d, is not supported for images"), (int32)InCreateDesc.Format);

		ViewFormat = UEToVkTextureFormat(InCreateDesc.Format, EnumHasAllFlags(InCreateDesc.Flags, TexCreate_SRGB));
		FullAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, true, true);
		PartialAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, false, true);

		// Purely informative patching, we know that "TexCreate_Presentable" uses optimal tiling
		if (EnumHasAllFlags(InCreateDesc.Flags, TexCreate_Presentable) && GetTiling() == VK_IMAGE_TILING_MAX_ENUM)
		{
			Tiling = VK_IMAGE_TILING_OPTIMAL;
		}

		if (Image != VK_NULL_HANDLE)
		{
			ImageUsageFlags = GetUsageFlagsFromCreateFlags(InDevice, InCreateDesc.Flags);
#if VULKAN_ENABLE_WRAP_LAYER
			FWrapLayer::CreateImage(VK_SUCCESS, InDevice.GetHandle(), nullptr, &Image);
#endif
			VULKAN_SET_DEBUG_NAME(InDevice, VK_OBJECT_TYPE_IMAGE, Image, TEXT("%s:(FVulkanTexture*)0x%p"), InCreateDesc.DebugName ? InCreateDesc.DebugName : TEXT("?"), this);

			const bool bRenderTarget = EnumHasAnyFlags(InCreateDesc.Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable);
			const bool bDoInitialClear = bRenderTarget;
			const VkImageLayout InitialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // use undefinied to avoid transitioning the texture when aliasing

			FRHICommandList& RHICmdList = FRHICommandListImmediate::Get();
			SetInitialImageState(RHICmdList, InitialLayout, bDoInitialClear, InCreateDesc.ClearValue, false);
		}
	}

	InitViews(DefaultImageUsageFlags, SamplerYcbcrConversion);
}

#endif // PLATFORM_ANDROID


static FVulkanTextureViewDesc CreateTextureViewDesc(FVulkanTexture* Texture, VkImageUsageFlags ViewUsageFlags, VkSamplerYcbcrConversion SamplerYcbcrConversion)
{
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const bool bHasUAVFormat = (Desc.UAVFormat != PF_Unknown) && (Desc.UAVFormat != Desc.Format);

	if (EnumHasAllFlags(Desc.Flags, ETextureCreateFlags::SRGB) || (bHasUAVFormat && !UE::PixelFormat::HasCapabilities(Desc.Format, EPixelFormatCapabilities::UAV)))
	{
		ViewUsageFlags = (ViewUsageFlags & ~VK_IMAGE_USAGE_STORAGE_BIT);
	}

	const bool bUseIdentitySwizzle =
		!Texture->SupportsSampling() ||
		(Texture->ViewFormat == VK_FORMAT_UNDEFINED); // External buffer textures also require identity swizzle

	FVulkanTextureViewDesc ViewDesc;
	ViewDesc.ViewType = Texture->GetViewType();
	ViewDesc.AspectFlags = Texture->GetFullAspectMask();
	ViewDesc.UEFormat = Desc.Format;
	ViewDesc.Format = Texture->ViewFormat;
	ViewDesc.FirstMip = 0;
	ViewDesc.NumMips = FMath::Max(Desc.NumMips, (uint8)1u);
	ViewDesc.ArraySliceIndex = 0;
	ViewDesc.NumArraySlices = Texture->GetNumberOfArrayLevels();
	ViewDesc.bUseIdentitySwizzle = bUseIdentitySwizzle;
	ViewDesc.bIsDepthStencilAttachment = Texture->IsDepthOrStencilAspect()
		&& VKHasAnyFlags(Texture->ImageUsageFlags, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	ViewDesc.ImageUsageFlags = ViewUsageFlags;
	ViewDesc.SamplerYcbcrConversion = SamplerYcbcrConversion;

	return ViewDesc;
}

void FVulkanTexture::InitViews(VkImageUsageFlags ViewUsageFlags, VkSamplerYcbcrConversion SamplerYcbcrConversion)
{
	if (Image != VK_NULL_HANDLE && GetViewType() != VK_IMAGE_VIEW_TYPE_MAX_ENUM)
	{
		const FVulkanTextureViewDesc ViewDesc = CreateTextureViewDesc(this, ViewUsageFlags, SamplerYcbcrConversion);

		if (DefaultView)
		{
			DefaultView->Invalidate();
			DefaultView->CreateTextureView(Image, ViewDesc);
		}
		else
		{
			const ERHIDescriptorType DescriptorType =
				(FullAspectMask != PartialAspectMask) ? ERHIDescriptorType::Invalid :
				SupportsSampling() ? ERHIDescriptorType::TextureSRV : ERHIDescriptorType::TextureUAV;

			DefaultView = new FVulkanView(*Device, DescriptorType);
			DefaultView->CreateTextureView(Image, ViewDesc);
		}

		if (FullAspectMask == PartialAspectMask)
		{
			PartialView = DefaultView;
		}
		else
		{
			FVulkanTextureViewDesc PartialViewDesc = ViewDesc;

			PartialViewDesc.AspectFlags = PartialAspectMask;
			PartialViewDesc.bUseIdentitySwizzle = false;
			PartialViewDesc.SamplerYcbcrConversion = VK_NULL_HANDLE;

			if (PartialView)
			{
				PartialView->Invalidate();
				PartialView->CreateTextureView(Image, PartialViewDesc);
			}
			else
			{
				const ERHIDescriptorType DescriptorType =
					SupportsSampling() ? ERHIDescriptorType::TextureSRV : ERHIDescriptorType::TextureUAV;

				PartialView = new FVulkanView(*Device, DescriptorType);
				PartialView->CreateTextureView(Image, PartialViewDesc);
			}
		}
	}
}

void FVulkanTexture::UpdateViews(const FVulkanContextArray& Contexts, VkImageUsageFlags ViewUsageFlags, VkSamplerYcbcrConversion SamplerYcbcrConversion)
{
	if (Image != VK_NULL_HANDLE && GetViewType() != VK_IMAGE_VIEW_TYPE_MAX_ENUM)
	{
		const FVulkanTextureViewDesc ViewDesc = CreateTextureViewDesc(this, ViewUsageFlags, SamplerYcbcrConversion);
		const ERHIDescriptorType DescriptorType = SupportsSampling() ? ERHIDescriptorType::TextureSRV : ERHIDescriptorType::TextureUAV;

		if (DefaultView)
		{
			DefaultView->Invalidate();
			DefaultView->UpdateTextureView(Contexts, Image, ViewDesc);
		}
		else
		{
			DefaultView = new FVulkanView(*Device, DescriptorType);
			DefaultView->CreateTextureView(Image, ViewDesc);
		}

		if (FullAspectMask == PartialAspectMask)
		{
			PartialView = DefaultView;
		}
		else
		{
			FVulkanTextureViewDesc PartialViewDesc = ViewDesc;

			PartialViewDesc.AspectFlags = PartialAspectMask;
			PartialViewDesc.bUseIdentitySwizzle = false;
			PartialViewDesc.SamplerYcbcrConversion = VK_NULL_HANDLE;

			if (PartialView)
			{
				PartialView->Invalidate();
				PartialView->UpdateTextureView(Contexts, Image, PartialViewDesc);
			}
			else
			{
				PartialView = new FVulkanView(*Device, DescriptorType);
				PartialView->CreateTextureView(Image, PartialViewDesc);
			}
		}
	}
}

static FRWLock GInternalViewRWLock; // Use single global lock for now
FVulkanView* FVulkanTexture::FindOrAddInternalView(const FVulkanTextureViewDesc& ViewDesc)
{
	if ((ImageOwnerType == EImageOwnerType::Aliased) && AliasedTexture.IsValid())
	{
		return ResourceCast(AliasedTexture)->FindOrAddInternalView(ViewDesc);
	}

	{
		FRWScopeLock ScopedLock(GInternalViewRWLock, SLT_ReadOnly);
		if (FVulkanView** VulkanView = InternalViews.Find(ViewDesc.GetHash()))
		{
			return *VulkanView;
		}
	}

	FRWScopeLock ScopedLock(GInternalViewRWLock, SLT_Write);
	FVulkanView*& VulkanView = InternalViews.FindOrAdd(ViewDesc.GetHash(), nullptr);
	if (!VulkanView)
	{
		// When creating a view for a framebuffer, only VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT will be set
		const ERHIDescriptorType DescriptorType = VKHasAnyFlags(ViewDesc.ImageUsageFlags, VK_IMAGE_USAGE_SAMPLED_BIT) ? ERHIDescriptorType::TextureSRV : ERHIDescriptorType::Invalid;
		VulkanView = new FVulkanView(*Device, DescriptorType);
		VulkanView->CreateTextureView(Image, ViewDesc);
	}
	return VulkanView;
}

FVulkanTexture::FVulkanTexture(FVulkanDevice& InDevice, const FRHITextureCreateDesc& InCreateDesc, FTextureRHIRef& SrcTextureRHI)
	: FRHITexture(InCreateDesc)
	, Device(&InDevice)
	, ImageOwnerType(EImageOwnerType::Aliased)
{
	VULKAN_TRACK_OBJECT_CREATE(FVulkanTexture, this);
	FMemory::Memzero(MemoryRequirements);

	{
		StorageFormat = UEToVkTextureFormat(InCreateDesc.Format, false);

		checkf(InCreateDesc.Format == PF_Unknown || StorageFormat != VK_FORMAT_UNDEFINED, TEXT("PixelFormat %d, is not supported for images"), (int32)InCreateDesc.Format);

		ViewFormat = UEToVkTextureFormat(InCreateDesc.Format, EnumHasAllFlags(InCreateDesc.Flags, TexCreate_SRGB));
		FullAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, true, true);
		PartialAspectMask = VulkanRHI::GetAspectMaskFromUEFormat(InCreateDesc.Format, false, true);

		// Purely informative patching, we know that "TexCreate_Presentable" uses optimal tiling
		if (EnumHasAllFlags(InCreateDesc.Flags, TexCreate_Presentable) && GetTiling() == VK_IMAGE_TILING_MAX_ENUM)
		{
			Tiling = VK_IMAGE_TILING_OPTIMAL;
		}

		FImageCreateInfo ImageCreateInfo;
		FVulkanTexture::GenerateImageCreateInfo(ImageCreateInfo, InDevice, InCreateDesc, &StorageFormat, &ViewFormat);

		ImageUsageFlags = ImageCreateInfo.ImageCreateInfo.usage;
	}

	AliasTextureResources(SrcTextureRHI);
}

FVulkanTexture::~FVulkanTexture()
{
	VULKAN_TRACK_OBJECT_DELETE(FVulkanTexture, this);
	if (ImageOwnerType != EImageOwnerType::Aliased)
	{
		if (PartialView != DefaultView)
		{
			delete PartialView;
		}

		delete DefaultView;

		for (auto& Pair : InternalViews)
		{
			delete Pair.Value;
		}
		InternalViews.Reset();
		
		DestroySurface();
	}
}

void FVulkanTexture::AliasTextureResources(FTextureRHIRef& SrcTextureRHI)
{
	FVulkanTexture* SrcTexture = ResourceCast(SrcTextureRHI);

	Image = SrcTexture->Image;
	DefaultView = SrcTexture->DefaultView;
	PartialView = SrcTexture->PartialView;
	AliasedTexture = SrcTexture;
	bDecodedVolume = SrcTexture->bDecodedVolume;
}

void FVulkanTexture::UpdateLinkedViews(const FVulkanContextArray& Contexts)
{
	UpdateViews(Contexts, ImageUsageFlags);

	const bool bRenderTarget = EnumHasAnyFlags(GetDesc().Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable);
	if (bRenderTarget)
	{
		Device->NotifyDeletedImage(Image, true);
	}

	for (TPair<uint32, FVulkanView*>& Pair : InternalViews)
	{
		delete Pair.Value;
	}
	InternalViews.Reset();

	FVulkanViewableResource::UpdateLinkedViews(Contexts);
}

void FVulkanTexture::Move(FVulkanDevice& InDevice, const FVulkanContextArray& Contexts, VulkanRHI::FVulkanAllocation& NewAllocation)
{
	const uint64 Size = GetMemorySize();
	static uint64 TotalSize = 0;
	TotalSize += Size;
	if (GVulkanLogDefrag)
	{
		UE_LOGF(LogVulkanRHI, Display, "Moving Surface, %d <<-- %d    :::: %ls\n", NewAllocation.Offset, 42, *GetName().ToString());
		UE_LOGF(LogVulkanRHI, Display, "Moved %8.4fkb %8.4fkb   TB %p  :: IMG %p   %-40ls\n", Size / (1024.f), TotalSize / (1024.f), this, reinterpret_cast<const void*>(Image), *GetName().ToString());
	}

	const ETextureCreateFlags UEFlags = GetDesc().Flags;
	const bool bRenderTarget = EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable);
	const bool bUAV = EnumHasAnyFlags(UEFlags, TexCreate_UAV);
	checkf(bRenderTarget || bUAV, TEXT("Surface must be a RenderTarget or a UAV in order to be moved.  UEFlags=0x%x"), (int32)UEFlags);
	checkf(Tiling == VK_IMAGE_TILING_OPTIMAL, TEXT("Tiling [%s] is not supported for move, only VK_IMAGE_TILING_OPTIMAL"), VK_TYPE_TO_STRING(VkImageTiling, Tiling));

	InternalMoveSurface(InDevice, *Contexts[ERHIPipeline::Graphics], NewAllocation);
	
	// Swap in the new allocation for this surface
	Allocation.Swap(NewAllocation);

	UpdateLinkedViews(Contexts);
}

void FVulkanTexture::Evict(FVulkanDevice& InDevice, const FVulkanContextArray& Contexts)
{
	check(AliasedTexture == nullptr); //can't evict textures we don't own
	const uint64 Size = GetMemorySize();
	static uint64 TotalSize = 0;
	TotalSize += Size;
	if (GVulkanLogDefrag)
	{
		FGenericPlatformMisc::LowLevelOutputDebugStringf(TEXT("Evicted %8.4fkb %8.4fkb   TB %p  :: IMG %p   %-40s\n"), Size / (1024.f), TotalSize / (1024.f), this, Image, *GetName().ToString());
	}

	{
		check(0 == CpuReadbackBuffer);
		checkf(MemProps == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, TEXT("Can't evict surface that isn't device local.  MemoryProperties=%s"), VK_FLAGS_TO_STRING(VkMemoryPropertyFlags, MemProps));
		checkf(VulkanRHI::GetAspectMaskFromUEFormat(GetDesc().Format, true, true) == FullAspectMask, TEXT("FullAspectMask (%s) does not match with PixelFormat (%d)"), VK_FLAGS_TO_STRING(VkImageAspectFlags, FullAspectMask), (int32)GetDesc().Format);
		checkf(VulkanRHI::GetAspectMaskFromUEFormat(GetDesc().Format, false, true) == PartialAspectMask, TEXT("PartialAspectMask (%s) does not match with PixelFormat (%d)"), VK_FLAGS_TO_STRING(VkImageAspectFlags, PartialAspectMask), (int32)GetDesc().Format);

		const ETextureCreateFlags UEFlags = GetDesc().Flags;
		const bool bRenderTarget = EnumHasAnyFlags(UEFlags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable);
		const bool bUAV = EnumHasAnyFlags(UEFlags, TexCreate_UAV);
		//none of this is supported for eviction
		checkf(!bRenderTarget, TEXT("RenderTargets do not support evict."));
		checkf(!bUAV, TEXT("UAV do not support evict."));

		MemProps = InDevice.GetDeviceMemoryManager().GetEvictedMemoryProperties();

		// Create a new host allocation to move the surface to
		VulkanRHI::FVulkanAllocation HostAllocation;
		const VulkanRHI::EVulkanAllocationMetaType MetaType = VulkanRHI::EVulkanAllocationMetaImageOther;
		if (!InDevice.GetMemoryManager().AllocateImageMemory(HostAllocation, this, MemoryRequirements, MemProps, MetaType, false, __FILE__, __LINE__))
		{
			InDevice.GetMemoryManager().HandleOOM();
			checkNoEntry();
		}

		InternalMoveSurface(InDevice, *Contexts[ERHIPipeline::Graphics], HostAllocation);

		// Delete the original allocation and swap in the new host allocation
		Device->GetMemoryManager().FreeVulkanAllocation(Allocation);
		Allocation.Swap(HostAllocation);

		VULKAN_SET_DEBUG_NAME(InDevice, VK_OBJECT_TYPE_IMAGE, Image, TEXT("(FVulkanTexture*)0x%p [hostimage]"), this);

		UpdateLinkedViews(Contexts);
	}
}

bool FVulkanTexture::GetTextureResourceInfo(FRHIResourceInfo& OutResourceInfo) const
{
	OutResourceInfo = FRHIResourceInfo();
	OutResourceInfo.VRamAllocation.AllocationSize = GetMemorySize();
	return true;
}

void FVulkanDynamicRHI::RHIBindDebugLabelName(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, const TCHAR* Name)
{
#if RHI_USE_RESOURCE_DEBUG_NAME
	TextureRHI->SetName(Name);

	SetVulkanResourceName(Device, ResourceCast(TextureRHI), Name);
#endif
}

static FDynamicRHI::FRHICalcTextureSizeResult CalcVulkanTexturePlatformSizeInternal(FVulkanDevice& Device, FRHITextureDesc const& Desc, bool bIsTransientResource)
{
	// Zero out the members which don't affect the size since we'll use this as a key in the map of already computed sizes.
	FRHITextureDesc CleanDesc = Desc;
	CleanDesc.UAVFormat = PF_Unknown;
	CleanDesc.ClearValue = FClearValueBinding::None;
	CleanDesc.ExtData = bIsTransientResource ? 1u : 0u;

	// Adjust number of mips as UTexture can request non-valid # of mips
	CleanDesc.NumMips = (uint8)FMath::Min(FMath::FloorLog2(FMath::Max(CleanDesc.Extent.X, FMath::Max(CleanDesc.Extent.Y, (int32)CleanDesc.Depth))) + 1, (uint32)CleanDesc.NumMips);

	static TMap<FRHITextureDesc, VkMemoryRequirements> TextureSizes;
	static FCriticalSection TextureSizesLock;

	VkMemoryRequirements* Found = nullptr;
	{
		FScopeLock Lock(&TextureSizesLock);
		Found = TextureSizes.Find(CleanDesc);
		if (Found)
		{
			return { (uint64)Found->size, (uint32)Found->alignment };
		}
	}

	// Create temporary image to measure the memory requirements.
	FVulkanTexture::FImageCreateInfo TmpCreateInfo;
	FVulkanTexture::GenerateImageCreateInfo(TmpCreateInfo, Device, CleanDesc, nullptr, nullptr, false, bIsTransientResource);

	VkMemoryRequirements OutMemReq;

	if (Device.GetOptionalExtensions().HasKHRMaintenance4)
	{
		VkDeviceImageMemoryRequirements ImageMemReq;
		ZeroVulkanStruct(ImageMemReq, VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS);
		ImageMemReq.pCreateInfo = &TmpCreateInfo.ImageCreateInfo;
		ImageMemReq.planeAspect = (VulkanRHI::GetAspectMaskFromUEFormat(CleanDesc.Format, true, true) == VK_IMAGE_ASPECT_COLOR_BIT) ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;  // should be ignored

		VkMemoryRequirements2 MemReq2;
		ZeroVulkanStruct(MemReq2, VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);

		VulkanRHI::vkGetDeviceImageMemoryRequirementsKHR(Device.GetHandle(), &ImageMemReq, &MemReq2);
		OutMemReq = MemReq2.memoryRequirements;
	}
	else
	{
		VkImage TmpImage;
		VERIFYVULKANRESULT(VulkanRHI::vkCreateImage(Device.GetHandle(), &TmpCreateInfo.ImageCreateInfo, VULKAN_CPU_ALLOCATOR, &TmpImage));
		VulkanRHI::vkGetImageMemoryRequirements(Device.GetHandle(), TmpImage, &OutMemReq);
		VulkanRHI::vkDestroyImage(Device.GetHandle(), TmpImage, VULKAN_CPU_ALLOCATOR);
	}

	{
		FScopeLock Lock(&TextureSizesLock);
		TextureSizes.Add(CleanDesc, OutMemReq);
	}

	return { (uint64)OutMemReq.size, (uint32)OutMemReq.alignment };
}

FDynamicRHI::FRHICalcTextureSizeResult FVulkanDynamicRHI::RHICalcTexturePlatformSize(FRHITextureDesc const& Desc, uint32 FirstMipIndex)
{
	// FIXME: this function ignores FirstMipIndex!
	return CalcVulkanTexturePlatformSizeInternal(*Device, Desc, false);
}

FDynamicRHI::FRHICalcTextureSizeResult FVulkanDynamicRHI::CalcTransientTexturePlatformSize(FRHITextureDesc const& Desc)
{
	return CalcVulkanTexturePlatformSizeInternal(*Device, Desc, true);
}

void FVulkanCommandListContext::RHICopyTexture(FRHITexture* SourceTexture, FRHITexture* DestTexture, const FRHICopyTextureInfo& CopyInfo)
{
	LLM_SCOPE_VULKAN(ELLMTagVulkan::VulkanTextures);
	check(SourceTexture && DestTexture);

	FVulkanTexture* Source = ResourceCast(SourceTexture);
	FVulkanTexture* Dest = ResourceCast(DestTexture);

	FVulkanCommandBuffer& CommandBuffer = GetCommandBuffer();
	check(CommandBuffer.IsOutsideRenderPass());

	const FPixelFormatInfo& PixelFormatInfo = GPixelFormats[DestTexture->GetDesc().Format];
	const FRHITextureDesc& SourceDesc = SourceTexture->GetDesc();
	const FRHITextureDesc& DestDesc = DestTexture->GetDesc();
	const FIntVector SourceXYZ = SourceDesc.GetSize();
	const FIntVector DestXYZ = DestDesc.GetSize();

	check(!EnumHasAnyFlags(Source->GetDesc().Flags, TexCreate_CPUReadback));
	if (EnumHasAllFlags(Dest->GetDesc().Flags, TexCreate_CPUReadback))
	{
		checkf(CopyInfo.DestSliceIndex == 0, TEXT("Slices not supported in TexCreate_CPUReadback textures"));
		checkf(CopyInfo.DestPosition.IsZero(), TEXT("Destination position not supported in TexCreate_CPUReadback textures"));
		// The readback buffer is sized for the compressed format, so copying the decoded texels would overrun it.
		if (!ensureMsgf(!Source->IsDecodedVolume(), TEXT("Readback of decoded volume textures is not supported.")))
		{
			return;
		}
		FIntVector Size = CopyInfo.Size;
		if (Size == FIntVector::ZeroValue)
		{
			Size.X = FMath::Max<uint32>(1u, SourceXYZ.X >> CopyInfo.SourceMipIndex);
			Size.Y = FMath::Max<uint32>(1u, SourceXYZ.Y >> CopyInfo.SourceMipIndex);
			Size.Z = FMath::Max<uint32>(1u, SourceXYZ.Z >> CopyInfo.SourceMipIndex);
			ensure(Size.X <= DestXYZ.X && Size.Y <= DestXYZ.Y);
		}
		VkBufferImageCopy CopyRegion[MAX_TEXTURE_MIP_COUNT];
		FMemory::Memzero(CopyRegion);

		const FVulkanCpuReadbackBuffer* CpuReadbackBuffer = Dest->GetCpuReadbackBuffer();
		const uint32 SourceSliceIndex = CopyInfo.SourceSliceIndex;
		const uint32 SourceMipIndex = CopyInfo.SourceMipIndex;
		const uint32 DestMipIndex = CopyInfo.DestMipIndex;
		for (uint32 Index = 0; Index < CopyInfo.NumMips; ++Index)
		{
			CopyRegion[Index].bufferOffset = CpuReadbackBuffer->MipOffsets[DestMipIndex + Index];
			CopyRegion[Index].bufferRowLength = Size.X;
			CopyRegion[Index].bufferImageHeight = Size.Y;
			CopyRegion[Index].imageSubresource.aspectMask = Source->GetFullAspectMask();
			CopyRegion[Index].imageSubresource.mipLevel = SourceMipIndex + Index;
			CopyRegion[Index].imageSubresource.baseArrayLayer = SourceSliceIndex;
			CopyRegion[Index].imageSubresource.layerCount = 1;
			CopyRegion[Index].imageOffset.x = CopyInfo.SourcePosition.X;
			CopyRegion[Index].imageOffset.y = CopyInfo.SourcePosition.Y;
			CopyRegion[Index].imageOffset.z = CopyInfo.SourcePosition.Z;
			CopyRegion[Index].imageExtent.width = Size.X;
			CopyRegion[Index].imageExtent.height = Size.Y;
			CopyRegion[Index].imageExtent.depth = Size.Z;

			Size.X = FMath::Max(1, Size.X / 2);
			Size.Y = FMath::Max(1, Size.Y / 2);
			Size.Z = FMath::Max(1, Size.Z / 2);
		}

		VulkanRHI::vkCmdCopyImageToBuffer(CommandBuffer.GetHandle(), Source->Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, CpuReadbackBuffer->Buffer, CopyInfo.NumMips, &CopyRegion[0]);

		FVulkanPipelineBarrier BarrierMemory;
		BarrierMemory.AddMemoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT);
		BarrierMemory.Execute(&CommandBuffer);
	}
	else
	{
		VkImageCopy Region;
		FMemory::Memzero(Region);
		if (CopyInfo.Size == FIntVector::ZeroValue)
		{
			// Copy whole texture when zero vector is specified for region size
			Region.extent.width  = FMath::Max<uint32>(1u, SourceXYZ.X >> CopyInfo.SourceMipIndex);
			Region.extent.height = FMath::Max<uint32>(1u, SourceXYZ.Y >> CopyInfo.SourceMipIndex);
			Region.extent.depth  = FMath::Max<uint32>(1u, SourceXYZ.Z >> CopyInfo.SourceMipIndex);
			ensure(Region.extent.width <= (uint32)DestXYZ.X && Region.extent.height <= (uint32)DestXYZ.Y);
		}
		else
		{
			ensure(CopyInfo.Size.X > 0 && CopyInfo.Size.X <= DestXYZ.X && CopyInfo.Size.Y > 0 && CopyInfo.Size.Y <= DestXYZ.Y);
			Region.extent.width  = FMath::Max(1, CopyInfo.Size.X);
			Region.extent.height = FMath::Max(1, CopyInfo.Size.Y);
			Region.extent.depth  = FMath::Max(1, CopyInfo.Size.Z);
		}
		Region.srcSubresource.aspectMask = Source->GetFullAspectMask();
		Region.srcSubresource.baseArrayLayer = CopyInfo.SourceSliceIndex;
		Region.srcSubresource.layerCount = CopyInfo.NumSlices;
		Region.srcSubresource.mipLevel = CopyInfo.SourceMipIndex;
		Region.srcOffset.x = CopyInfo.SourcePosition.X;
		Region.srcOffset.y = CopyInfo.SourcePosition.Y;
		Region.srcOffset.z = CopyInfo.SourcePosition.Z;
		Region.dstSubresource.aspectMask = Dest->GetFullAspectMask();
		Region.dstSubresource.baseArrayLayer = CopyInfo.DestSliceIndex;
		Region.dstSubresource.layerCount = CopyInfo.NumSlices;
		Region.dstSubresource.mipLevel = CopyInfo.DestMipIndex;
		Region.dstOffset.x = CopyInfo.DestPosition.X;
		Region.dstOffset.y = CopyInfo.DestPosition.Y;
		Region.dstOffset.z = CopyInfo.DestPosition.Z;

		for (uint32 Index = 0; Index < CopyInfo.NumMips; ++Index)
		{
			VulkanRHI::vkCmdCopyImage(CommandBuffer.GetHandle(),
				Source->Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				Dest->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				1, &Region);

			++Region.srcSubresource.mipLevel;
			++Region.dstSubresource.mipLevel;

			// Scale down the copy region if there is another mip to proceed.
			if (Index != CopyInfo.NumMips - 1)
			{
				Region.srcOffset.x /= 2;
				Region.srcOffset.y /= 2;
				Region.srcOffset.z /= 2;

				Region.dstOffset.x /= 2;
				Region.dstOffset.y /= 2;
				Region.dstOffset.z /= 2;

				Region.extent.width  = FMath::Max<uint32>(Region.extent.width  / 2, 1u);
				Region.extent.height = FMath::Max<uint32>(Region.extent.height / 2, 1u);
				Region.extent.depth  = FMath::Max<uint32>(Region.extent.depth  / 2, 1u);

				// RHICopyTexture is allowed to copy mip regions only if are aligned on the block size to prevent unexpected / inconsistent results.
				ensure(Region.srcOffset.x % PixelFormatInfo.BlockSizeX == 0 && Region.srcOffset.y % PixelFormatInfo.BlockSizeY == 0 && Region.srcOffset.z % PixelFormatInfo.BlockSizeZ == 0);
				ensure(Region.dstOffset.x % PixelFormatInfo.BlockSizeX == 0 && Region.dstOffset.y % PixelFormatInfo.BlockSizeY == 0 && Region.dstOffset.z % PixelFormatInfo.BlockSizeZ == 0);
				// For extent, the condition is harder to verify since on Vulkan, the extent must not be aligned on block size if it would exceed the surface limit.
			}
		}
	}
}

void FVulkanCommandListContext::RHICopyBufferRegion(FRHIBuffer* DstBuffer, uint64 DstOffset, FRHIBuffer* SrcBuffer, uint64 SrcOffset, uint64 NumBytes)
{
	if (!DstBuffer || !SrcBuffer || DstBuffer == SrcBuffer || !NumBytes)
	{
		return;
	}

	FVulkanBuffer* DstBufferVk = ResourceCast(DstBuffer);
	FVulkanBuffer* SrcBufferVk = ResourceCast(SrcBuffer);

	check(DstBufferVk && SrcBufferVk);
	check(DstOffset + NumBytes <= DstBuffer->GetSize() && SrcOffset + NumBytes <= SrcBuffer->GetSize());

	uint64 DstOffsetVk = DstBufferVk->GetOffset() + DstOffset;
	uint64 SrcOffsetVk = SrcBufferVk->GetOffset() + SrcOffset;

	FVulkanCommandBuffer& CommandBuffer = GetCommandBuffer();
	check(CommandBuffer.IsOutsideRenderPass());
	VkCommandBuffer CommandBufferHandle = CommandBuffer.GetHandle();

	VkMemoryBarrier BarrierBefore = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT| VK_ACCESS_TRANSFER_WRITE_BIT };
	VulkanRHI::vkCmdPipelineBarrier(CommandBufferHandle, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &BarrierBefore, 0, nullptr, 0, nullptr);

	VkBufferCopy Region = {};
	Region.srcOffset = SrcOffsetVk;
	Region.dstOffset = DstOffsetVk;
	Region.size = NumBytes;
	VulkanRHI::vkCmdCopyBuffer(CommandBufferHandle, SrcBufferVk->GetHandle(), DstBufferVk->GetHandle(), 1, &Region);

	VkMemoryBarrier BarrierAfter = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
	VulkanRHI::vkCmdPipelineBarrier(CommandBufferHandle, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &BarrierAfter, 0, nullptr, 0, nullptr);
}
