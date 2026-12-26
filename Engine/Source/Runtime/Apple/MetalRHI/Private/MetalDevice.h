// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#pragma once

#include "MetalViewport.h"
#include "MetalCommandQueue.h"
#include "MetalBuffer.h"
#include "MetalCaptureManager.h"
#include "MetalTempAllocator.h"
#include "MetalStateCache.h"
#include "MetalCounterSampler.h"

#if PLATFORM_IOS
#include "IOS/IOSView.h"
#endif
#include "Containers/LockFreeList.h"

// EMetalQueueType is defined in MetalProfiler.h (Direct, AsyncCompute, Count).

/**
 * Enumeration of features which are present only on some OS/device combinations.
 * These have to be checked at runtime as well as compile time to ensure backward compatibility.
 */
typedef NS_OPTIONS(uint32, EMetalFeatures)
{
	/** Supports NSUInteger counting visibility queries */
	EMetalFeaturesCountingQueries = 1 << 1,
	/** Supports base vertex/instance for draw calls */
	EMetalFeaturesBaseVertexInstance = 1 << 2,
	/** Supports indirect buffers for draw calls */
	EMetalFeaturesIndirectBuffer = 1 << 3,
	/** Supports layered rendering */
	EMetalFeaturesLayeredRendering = 1 << 4,
	/** Supports framework-level validation */
	EMetalFeaturesValidation = 1 << 5,
	/** Supports the explicit MTLHeap APIs */
	EMetalFeaturesHeaps = 1 << 6,
	/** Supports the explicit MTLFence APIs */
	EMetalFeaturesFences = 1 << 7,
	/** Supports MSAA Depth Resolves */
	EMetalFeaturesMSAADepthResolve = 1 << 8,
	/** Supports Store & Resolve in a single store action */
	EMetalFeaturesMSAAStoreAndResolve = 1 << 9,
	/** Supports the use of cubemap arrays */
	EMetalFeaturesCubemapArrays = 1 << 10,
	/** Supports the specification of multiple viewports and scissor rects */
	EMetalFeaturesMultipleViewports = 1 << 11,
	/** Supports minimum on-glass duration for drawables */
	EMetalFeaturesPresentMinDuration = 1 << 12,
	/** Supports efficient buffer-blits */
	EMetalFeaturesEfficientBufferBlits = 1 << 13,
	/** Supports any kind of buffer sub-allocation */
	EMetalFeaturesBufferSubAllocation = 1 << 14,
	/** Supports private buffer sub-allocation */
	EMetalFeaturesPrivateBufferSubAllocation = 1 << 15,
	/** Supports tile shaders */
	EMetalFeaturesTileShaders = 1 << 16,
	/** Supports counter sampling on encoder stages */
	EMetalFeaturesStageCounterSampling = 1 << 17,
	/** Supports counter sampling on the stage boundary */
	EMetalFeaturesBoundaryCounterSampling = 1 << 18,
	/** Whether the device supports ray tracing */
	EMetalFeaturesRayTracing = 1 << 19,
};

/**
 * EMetalDebugLevel: Level of Metal debug features to be enabled.
 */
enum EMetalDebugLevel
{
	EMetalDebugLevelOff,
	EMetalDebugLevelFastValidation,
	EMetalDebugLevelResetOnBind,
	EMetalDebugLevelConditionalSubmit,
	EMetalDebugLevelValidation,
	EMetalDebugLevelWaitForComplete,
};

/**
 * EMetalShaderValidationType: Type of Metal Shader Validation to perform
 */
enum class EMetalShaderValidationType
{
	All,
	ComputeOnly,
	RenderPipelineOnly,
	ShaderName,
};

class FMetalBindlessDescriptorManager;
class FMetalStaticSamplers;
class FMetalRayTracingCompactionRequestHandler;
class FMetalRayTracingPipelineCache;

class FMetalDevice
{
public:
	static FMetalDevice* CreateDevice();
	virtual ~FMetalDevice();
	
	void PostInit();
	
	void EnumerateFeatureSupport();
	inline bool SupportsFeature(EMetalFeatures InFeature) { return ((Features & InFeature) != 0); }
	
	inline FMetalResourceHeap& GetResourceHeap(void) { return Heap; }
	
	void EndDrawingViewport(const FRHIPresentArgs& InPresentArgs);
#if PLATFORM_IOS
	FEvent* GetFrameReadyEvent() const { return FrameReadyEvent; }
	void NotifyPresentFrame(const FRHIPresentArgs& InPresentArgs);
#endif
	
	MTLTexturePtr CreateTexture(FMetalSurface* Surface, MTL::TextureDescriptor* Descriptor);
	FMetalBufferPtr CreatePooledBuffer(FMetalPooledBufferArgs const& Args);
	MTLEventPtr CreateEvent();
	MTLSharedEventPtr CreateSharedEvent();
	
	void DrainHeap();
	void DrainUnusedPools();
	void GarbageCollect();
	
	FMetalTempAllocator* GetTransferAllocator()
	{
		return TransferBufferAllocator;
	}
    
    FMetalTempAllocator* GetUniformAllocator()
    {
        return UniformBufferAllocator;
    }
    
    uint32 GetFrameNumberRHIThread()
    {
        return FrameNumberRHIThread;
    }
	
	FMetalCommandQueue& GetCommandQueue(EMetalQueueType QueueType)
	{
		check(QueueType < EMetalQueueType::Count);
		return *CommandQueues[(uint32_t)QueueType];
	}
	
#if PLATFORM_SUPPORTS_BINDLESS_RENDERING
    FMetalBindlessDescriptorManager* GetBindlessDescriptorManager()
    {
        return BindlessDescriptorManager;
    }
	
	FMetalStaticSamplers* GetStaticSamplers()
	{
		return StaticSamplers;
	}
#endif
	
#if METAL_DEBUG_OPTIONS
    void AddActiveBuffer(MTL::Buffer* Buffer, const NS::Range& Range);
    void RemoveActiveBuffer(MTL::Buffer* Buffer, const NS::Range& Range);
	bool ValidateIsInactiveBuffer(MTL::Buffer* Buffer, const NS::Range& Range);
#endif
	
	MTL::Device* GetDevice()
	{
		return Device;
	}
	
	inline int32 GetRuntimeDebuggingLevel(void) const
	{
		return RuntimeDebuggingLevel;
	}
	
	void IncrementFrameRHIThread()
	{
		FrameNumberRHIThread++;
	}
	
	dispatch_semaphore_t& GetFrameSemaphore()
	{
		return FrameSemaphore;
	}
	
	FMetalCounterSampler* GetCounterSampler()
	{
		return CounterSampler;
	}
	
	bool IsShaderValidationEnabled()
	{
		return bShaderValidationEnabled;
	}
	
	void ForceHeapSupport()
	{
		Features |= EMetalFeaturesHeaps;
	}

	/** Queue-level MTLResidencySet management (macOS 15+ / iOS 18+). */
	inline bool IsResidencySetEnabled() const { return bUseResidencySet.load(std::memory_order_acquire); }
	void RegisterHeapResidency(MTL::Heap* InHeap);
	void UnregisterHeapResidency(MTL::Heap* InHeap);
	void FilterNonResidentHeaps(TArray<MTL::Heap*> const& InHeaps, TArray<MTL::Heap*, TInlineAllocator<32>>& OutNonResidentHeaps);
	void ShutdownResidencySet();
private:
	FMetalDevice(MTL::Device* MetalDevices);
	
	void InitResidencySet();
	void AttachResidencySetToQueue(MTL::CommandQueue* Queue);
	void FlushFreeList(bool const bFlushFences = true);
	
private:
	MTL::Device* Device;
	
	TArray<FMetalCommandQueue*, TInlineAllocator<(uint32)EMetalQueueType::Count>> CommandQueues;

	/**
	 * Queue-level MTLResidencySet (retained id<MTLResidencySet> on macOS 15+ / iOS 18+).
	 * Declared BEFORE Heap so ResidencySetLock & ResidentHeaps strictly outlive FMetalResourceHeap teardown.
	 */
	void* QueueResidencySet = nullptr;
	FRWLock ResidencySetLock;
	TSet<MTL::Heap*> ResidentHeaps;
	std::atomic<bool> bUseResidencySet{ false };
	
	/** A sempahore used to ensure that wait for previous frames to complete if more are in flight than we permit */
	dispatch_semaphore_t FrameSemaphore;
	
	/** Dynamic memory heap */
	FMetalResourceHeap Heap;
	
	/** GPU Frame Capture Manager */
	FMetalCaptureManager* CaptureManager;
	
    FMetalTempAllocator* UniformBufferAllocator;
	FMetalTempAllocator* TransferBufferAllocator;
	
#if METAL_DEBUG_OPTIONS
	/** The list of fences for the current frame */
	TArray<FMetalFence*> FrameFences;
    
    FCriticalSection ActiveBuffersMutex;
    
    /** These are the active buffers that cannot be CPU modified */
    TMap<MTL::Buffer*, TArray<NS::Range>> ActiveBuffers;
#endif
	
	/** Critical section for FreeList */
	FCriticalSection FreeListMutex;
	
	/** Event for coordinating pausing of render thread to keep inline with the ios display link. */
	FEvent* FrameReadyEvent;
	
	/** Internal frame counter, used to ensure that we only drain the buffer pool one after each frame within RHIEndFrame. */
	uint32 FrameCounter = 0;
	
	/** Bitfield of supported Metal features with varying availability depending on OS/device */
	uint64 Features = 0;
	
	/** PSO cache manager */
	FMetalPipelineStateCacheManager* PSOManager;

    /** Thread index owned by the RHI Thread. Monotonically increases every call to EndFrame() */
    uint32 FrameNumberRHIThread = 0;

	int32 RuntimeDebuggingLevel = 0;
	
	FMetalCounterSampler* CounterSampler = nullptr;
	
	bool bShaderValidationEnabled = false;
	
#if PLATFORM_SUPPORTS_BINDLESS_RENDERING
    /** Bindless Descriptor Heaps manager. */
    FMetalBindlessDescriptorManager* BindlessDescriptorManager;
	FMetalStaticSamplers* StaticSamplers;
#endif

#if METAL_RHI_RAYTRACING
	FMetalRayTracingCompactionRequestHandler* RayTracingCompactionRequestHandler;
	FMetalRayTracingPipelineCache* RayTracingPipelineCache;
	
	void InitializeRayTracing();
	void CleanUpRayTracing();
	
public:
	void UpdateRayTracing(FMetalRHICommandContext& Context);

	inline FMetalRayTracingCompactionRequestHandler* GetRayTracingCompactionRequestHandler() const { return RayTracingCompactionRequestHandler; }
	inline FMetalRayTracingPipelineCache* GetRayTracingPipelineCache() const { return RayTracingPipelineCache; }
	
	// Dummy Index buffer used when creating descriptors
	FMetalBufferPtr DummyIndexBuffer;
#endif // METAL_RHI_RAYTRACING
};

