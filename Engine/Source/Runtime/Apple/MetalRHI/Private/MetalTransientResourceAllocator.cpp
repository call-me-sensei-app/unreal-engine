// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetalTransientResourceAllocator.h"
#include "MetalDevice.h"
#include "MetalDynamicRHI.h"
#include "MetalRHIPrivate.h"
#include "MetalLLM.h"

extern int32 GMetalResourcePurgeOnDelete;

FMetalTransientHeap::FMetalTransientHeap(const FInitializer& Initializer, FMetalDevice& InDevice)
	: FRHITransientHeap(Initializer)
	, Device(InDevice)
{
	MTL_SCOPED_AUTORELEASE_POOL;

	MTL::HeapDescriptor* HeapDesc = MTL::HeapDescriptor::alloc()->init();
	check(HeapDesc);
	HeapDesc->setType(MTL::HeapTypePlacement);
	HeapDesc->setSize(Initializer.Size);
	HeapDesc->setStorageMode(MTL::StorageModePrivate);
	HeapDesc->setCpuCacheMode(MTL::CPUCacheModeDefaultCache);
	HeapDesc->setHazardTrackingMode(MTL::HazardTrackingModeTracked);

	Heap = NS::TransferPtr(Device.GetDevice()->newHeap(HeapDesc));
	HeapDesc->release();

	if (Heap)
	{
		Heap->setLabel(NS::String::string("MetalTransientHeap", NS::UTF8StringEncoding));
		Device.RegisterHeapResidency(Heap.get());
	}
}

FMetalTransientHeap::~FMetalTransientHeap()
{
	if (Heap)
	{
		if (GIsMetalInitialized && GDynamicRHI)
		{
			// Defer releasing the MTL::Heap until all in-flight GPU command buffers complete
			// (critical when command buffers use retainedReferences = 0 on iOS).
			// Do NOT call setPurgeableState(PurgeableStateEmpty) here: derived ~FMetalTransientHeap()
			// runs before base ~FRHITransientHeap() releases child placed textures/buffers, so purging
			// the heap early can decommit backing pages while child textures/bindless slots are still live
			// (triggering kIOGPUCommandBufferCallbackErrorHang on iOS 26 / A19 Pro). ARC frees the heap
			// cleanly as soon as the deferred release and all child references drop.
			FMetalDevice* DevicePtr = &Device;
			FMetalDynamicRHI::Get().DeferredDelete([DevicePtr, OldHeap = MoveTemp(Heap)]() mutable
			{
				if (OldHeap && GIsMetalInitialized && GDynamicRHI)
				{
					DevicePtr->UnregisterHeapResidency(OldHeap.get());
				}
				OldHeap.reset();
			});
		}
		else
		{
			// When GIsMetalInitialized is false, FMetalDevice::ShutdownResidencySet() has already
			// detached and released the residency set (and Device may already be torn down).
			Heap.reset();
		}
	}
}

FMetalTransientHeapCache* FMetalTransientHeapCache::Create(FMetalDevice& InDevice)
{
	FRHITransientHeapCache::FInitializer Initializer = FRHITransientHeapCache::FInitializer::CreateDefault();

#if PLATFORM_IOS
	// Keep individual mobile heaps compact (16 MiB) with 8-frame GC latency so alternating-frame
	// Lumen passes never thrash while reclaiming old-resolution heaps within ~0.15-0.25s after DRS/tier shifts.
	// Isolate buffer heaps from texture/RT heaps to avoid whole-heap HazardTrackingModeTracked GPU serialization.
	Initializer.MinimumHeapSize = 16 * 1024 * 1024;
	Initializer.GarbageCollectLatency = FMath::Min(Initializer.GarbageCollectLatency, 8u);
	Initializer.bSupportsAllHeapFlags = false;
#else
	Initializer.MinimumHeapSize = 32 * 1024 * 1024;
	Initializer.bSupportsAllHeapFlags = true;
#endif
	Initializer.HeapAlignment = 64 * 1024;

	return new FMetalTransientHeapCache(Initializer, InDevice);
}

FMetalTransientHeapCache::FMetalTransientHeapCache(const FInitializer& Initializer, FMetalDevice& InDevice)
	: FRHITransientHeapCache(Initializer)
	, Device(InDevice)
{
}

FRHITransientHeap* FMetalTransientHeapCache::CreateHeap(const FRHITransientHeap::FInitializer& HeapInitializer)
{
	FRHITransientHeap::FInitializer AdjustedInit = HeapInitializer;
	// Keep all texture types (render targets + UAV/sampled textures) unified in texture-only heaps
	// when buffers are isolated into separate heaps, preventing extra heap fragmentation (mirrors VulkanRHI).
	if (!EnumHasAnyFlags(AdjustedInit.Flags, ERHITransientHeapFlags::AllowBuffers)
		&& EnumHasAnyFlags(AdjustedInit.Flags, ERHITransientHeapFlags::AllowTextures | ERHITransientHeapFlags::AllowRenderTargets))
	{
		AdjustedInit.Flags |= (ERHITransientHeapFlags::AllowTextures | ERHITransientHeapFlags::AllowRenderTargets);
	}
	return new FMetalTransientHeap(AdjustedInit, Device);
}

FMetalTransientResourceAllocator::FMetalTransientResourceAllocator(TSharedRef<FMetalTransientHeapCache, ESPMode::ThreadSafe> InHeapCache)
	: FRHITransientResourceHeapAllocator(InHeapCache.Get())
	, Device(InHeapCache->Device)
	, HeapCacheOwner(MoveTemp(InHeapCache))
{
}

FRHITransientTexture* FMetalTransientResourceAllocator::CreateTexture(const FRHITextureCreateInfo& InCreateInfo, const TCHAR* InDebugName, const FRHITransientAllocationFences& Fences)
{
	MTL_SCOPED_AUTORELEASE_POOL;

	const FDynamicRHI::FRHICalcTextureSizeResult MemReq = FMetalDynamicRHI::Get().CalcTransientTexturePlatformSize(InCreateInfo);
	const bool bCanPlaceInHeap = (MemReq.Align > 0 && MemReq.Size > 0);
	const uint64 Alignment = FMath::Max<uint64>(MemReq.Align, 256u);
	// Avoid reserving multi-MB dummy space inside a 16 MiB MTL::Heap when texture falls back to standalone allocation.
	// Pass the same HeapAllocSize to both CreateTextureInternal and FRHITransientTexture so Stats.Allocate/Deallocate match.
	const uint64 HeapAllocSize = bCanPlaceInHeap ? Align(MemReq.Size, Alignment) : Alignment;

	return CreateTextureInternal(InCreateInfo, InDebugName, Fences, HeapAllocSize, (uint32)Alignment,
		[this, InCreateInfo, InDebugName, HeapAllocSize, bCanPlaceInHeap](const FRHITransientHeap::FResourceInitializer& Initializer) -> FRHITransientTexture*
		{
			FMetalTransientHeap* MetalHeap = static_cast<FMetalTransientHeap*>(Initializer.Allocation.Heap);
			check(MetalHeap);

			FRHITextureCreateDesc CreateDesc(InCreateInfo, ERHIAccess::Discard, InDebugName);
			FMetalTextureCreateDesc MetalCreateDesc(Device, CreateDesc);

			MTL::Heap* PlacementHeap = bCanPlaceInHeap ? MetalHeap->GetMTLHeap() : nullptr;
			FMetalSurface* Surface = new FMetalSurface(Device, MetalCreateDesc, PlacementHeap, Initializer.Allocation.Offset, /*bInTransient*/ true);
			return new FRHITransientTexture(Surface, 0/*GpuVirtualAddress*/, Initializer.Hash, HeapAllocSize, ERHITransientAllocationType::Heap, InCreateInfo);
		});
}

FRHITransientBuffer* FMetalTransientResourceAllocator::CreateBuffer(const FRHIBufferCreateInfo& InCreateInfo, const TCHAR* InDebugName, const FRHITransientAllocationFences& Fences)
{
	MTL_SCOPED_AUTORELEASE_POOL;

	FRHIBufferCreateDesc CreateDesc =
		FRHIBufferCreateDesc::Create(InDebugName, InCreateInfo)
		.SetInitialState(ERHIAccess::Discard);

	if (!EnumHasAnyFlags(CreateDesc.Usage, EBufferUsageFlags::Static | EBufferUsageFlags::Dynamic | EBufferUsageFlags::Volatile | EBufferUsageFlags::NullResource))
	{
		CreateDesc.AddUsage(EBufferUsageFlags::Dynamic);
	}

	uint32 AllocSize = CreateDesc.Size;
#if PLATFORM_MAC
	if (AllocSize > 0)
	{
		AllocSize = Align(AllocSize, 4);
	}
#endif

	const bool bWantsView = EnumHasAnyFlags(CreateDesc.Usage, BUF_ShaderResource | BUF_UnorderedAccess);
	uint32 RequestedBufferOffsetAlignment = BufferOffsetAlignment;
	if (bWantsView)
	{
		RequestedBufferOffsetAlignment = BufferBackedLinearTextureOffsetAlignment;
	}

	if (EnumHasAnyFlags(CreateDesc.Usage, BUF_VertexBuffer | BUF_IndexBuffer))
	{
		if (EnumHasAnyFlags(CreateDesc.Usage, BUF_UnorderedAccess))
		{
			AllocSize = Align(AllocSize + 512, 1024);
		}

		if (bWantsView && AllocSize > 0)
		{
			uint32 NumElements = AllocSize;
			uint32 SizeX = NumElements;
			uint32 Dimension = GMaxTextureDimensions;
			while (SizeX > GMaxTextureDimensions)
			{
				while ((NumElements % Dimension) != 0)
				{
					check(Dimension >= 1);
					Dimension = (Dimension >> 1);
				}
				SizeX = Dimension;
				const uint32 SizeY = NumElements / Dimension;
				if (SizeY > GMaxTextureDimensions)
				{
					Dimension <<= 1;
					if (Dimension <= GMaxTextureDimensions)
					{
						AllocSize = Align(CreateDesc.Size, Dimension);
						NumElements = AllocSize;
						SizeX = NumElements;
					}
					else
					{
						AllocSize = Align(CreateDesc.Size, GMaxTextureDimensions);
						break;
					}
				}
			}

			AllocSize = Align(AllocSize, 1024);
		}
	}

	AllocSize = Align(AllocSize, RequestedBufferOffsetAlignment);

	const MTL::ResourceOptions HeapBufferOptions = (MTL::ResourceOptions)(MTL::ResourceStorageModePrivate | MTL::ResourceCPUCacheModeDefaultCache | MTL::ResourceHazardTrackingModeTracked);
	const bool bCanAttemptPlacement =
		AllocSize > 0
		&& !EnumHasAnyFlags(CreateDesc.Usage, BUF_KeepCPUAccessible | BUF_AccelerationStructure | BUF_NullResource);

	MTL::SizeAndAlign MemReq = { 0, 0 };
	if (bCanAttemptPlacement)
	{
		MemReq = Device.GetDevice()->heapBufferSizeAndAlign(AllocSize, HeapBufferOptions);
	}

	const bool bCanPlaceInHeap = bCanAttemptPlacement && MemReq.size > 0 && MemReq.align > 0;
	const uint64 Alignment = FMath::Max<uint64>(FMath::Max<uint64>(MemReq.align, RequestedBufferOffsetAlignment), 256u);
	const uint64 Size = bCanPlaceInHeap
		? Align(FMath::Max<uint64>(MemReq.size, AllocSize), Alignment)
		: Alignment;

	return CreateBufferInternal(CreateDesc, InDebugName, Fences, static_cast<uint32>(Size), static_cast<uint32>(Alignment),
		[this, CreateDesc, InDebugName, AllocSize, Size, HeapBufferOptions, bCanPlaceInHeap](const FRHITransientHeap::FResourceInitializer& Initializer) -> FRHITransientBuffer*
		{
			FMetalTransientHeap* MetalHeap = static_cast<FMetalTransientHeap*>(Initializer.Allocation.Heap);
			check(MetalHeap);

			FMetalRHIBuffer* Buffer = nullptr;
			if (bCanPlaceInHeap && MetalHeap->GetMTLHeap() != nullptr)
			{
				MTL::Buffer* PlacedMTLBuffer = MetalHeap->GetMTLHeap()->newBuffer(AllocSize, HeapBufferOptions, Initializer.Allocation.Offset);
				if (PlacedMTLBuffer)
				{
#if RHI_USE_RESOURCE_DEBUG_NAME
					if (InDebugName && InDebugName[0] != TEXT('\0'))
					{
						PlacedMTLBuffer->setLabel(FStringToNSString(InDebugName));
					}
#endif
					FMetalBufferPtr TransientMetalBuffer = FMetalBufferPtr(new FMetalBuffer(PlacedMTLBuffer, FMetalBuffer::FreePolicy::TransientHeap));
					Buffer = new FMetalRHIBuffer(Device, CreateDesc, MoveTemp(TransientMetalBuffer));
				}
			}

			if (!Buffer)
			{
				// Fall back to standard buffer allocation for CPU-accessible/null/zero-size or placement failure.
				Buffer = new FMetalRHIBuffer(FRHICommandListExecutor::GetImmediateCommandList(), Device, CreateDesc, nullptr);
			}

			return new FRHITransientBuffer(Buffer, 0/*GpuVirtualAddress*/, Initializer.Hash, Size, ERHITransientAllocationType::Heap, CreateDesc);
		});
}
