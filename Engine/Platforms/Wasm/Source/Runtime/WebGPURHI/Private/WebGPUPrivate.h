// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// WebGPU RHI internals.
//
// Threading: every wgpu* call runs on one executor thread: natively a dedicated thread, in the browser the main thread
// (WebGPU objects belong to the JavaScript realm that created them). RHI objects are created on any thread with empty handles
// that the executor fills when it runs their creation work; work runs in FIFO order, so a handle is set before any later work
// uses it. Context commands are queued as closures that keep their resources alive (first version: one closure per command;
// P9 replaces them with recorded POD streams).

#pragma once

#include "CoreMinimal.h"
#include "RHI.h"
#include "RHIResources.h"
#include "RHIContext.h"
#include "DynamicRHI.h"
#include "RHITextureReference.h"
#include "Containers/Queue.h"
#include <atomic>
#include <type_traits>
#include "HAL/Event.h"
#include "HAL/Runnable.h"
#include "WebGPUShaderCode.h"
#include "WebGPURHI.h"

THIRD_PARTY_INCLUDES_START
#include <webgpu/webgpu.h>
THIRD_PARTY_INCLUDES_END

DECLARE_LOG_CATEGORY_EXTERN(LogWebGPU, Log, All);

inline WGPUStringView WebGPUString(const ANSICHAR* Text)
{
	return WGPUStringView{ Text, Text ? strlen(Text) : 0 };
}

inline FString WebGPUToString(WGPUStringView View)
{
	if (!View.data)
	{
		return FString();
	}
	const size_t Length = View.length == WGPU_STRLEN ? strlen(View.data) : View.length;
	return FString(int32(Length), View.data);
}

// ----------------------------------------------------------------------------------------------------------------------
// Executor

/**
 * The executor's closures, stored in place in chunks: a closure was two heap allocations
 * (TUniqueFunction has no inline storage on this platform, and the queue's node) and two frees on the main thread, the largest
 * single submission cost on both threads. Producers (any thread) append under a short lock; the executor runs and destroys each
 * record where it lies, and returns a chunk to the free list once it has passed it.
 */
class FWebGPUClosureLog
{
public:
	static constexpr uint32 ChunkBytes = 256 * 1024;

	struct FRecord
	{
		void (*Run)(FRecord*);   // runs the closure after the header, then destroys it
		uint32 Bytes;            // header and closure, 16-byte aligned
	};

	/** Any thread: room for a closure of this size (the lock is held until Commit); nullptr when it cannot fit a chunk */
	void* Begin(uint32 ClosureBytes, void (*Run)(FRecord*));
	void Commit();

	/** Executor: runs the next closure; false when none is committed */
	bool RunNext();

	static constexpr uint32 HeaderBytes = (sizeof(FRecord) + 15) & ~15u;

private:
	struct FChunk
	{
		std::atomic<uint32> Committed { 0 };   // bytes of whole records, published by the producer
		std::atomic<bool> bSealed { false };   // the producer moved on to Next (set after Next and the last Committed)
		FChunk* Next = nullptr;
		alignas(16) uint8 Data[ChunkBytes];
	};
	FChunk* NewChunk();

	std::atomic_flag Lock = ATOMIC_FLAG_INIT;
	FChunk* Write = nullptr;   // producers, under the lock
	uint32 WriteOffset = 0;
	FChunk* Read = nullptr;    // executor
	uint32 ReadOffset = 0;
	TArray<FChunk*> Free;      // under the lock
	std::atomic<FChunk*> First { nullptr };   // the first chunk, for the executor's first read
};

class FWebGPUExecutor
{
public:
	void Start();
	void Stop();

	/** Queues work for the executor (never blocks); A closure is stored in place in the closure log (qarena) */
	template <typename TWork>
	void Enqueue(TWork&& Work)
	{
		if (IsExecutorThread())
		{
			Work();
			return;
		}
		using TClosure = std::decay_t<TWork>;
		if (UseClosureLog() && (alignof(TClosure) > 16 || sizeof(TClosure) + FWebGPUClosureLog::HeaderBytes > FWebGPUClosureLog::ChunkBytes))
		{
			// too large or too aligned for a chunk: in the log as a heap-allocated function, so the order stays FIFO
			Enqueue(TUniqueFunction<void()>(Forward<TWork>(Work)));
			return;
		}
		if (UseClosureLog())
		{
			if (void* Memory = Closures.Begin(uint32(sizeof(TClosure)), [](FWebGPUClosureLog::FRecord* Record)
				{
					TClosure* Closure = reinterpret_cast<TClosure*>(reinterpret_cast<uint8*>(Record) + FWebGPUClosureLog::HeaderBytes);
					(*Closure)();
					Closure->~TClosure();
				}))
			{
				new (Memory) TClosure(Forward<TWork>(Work));
				Closures.Commit();
				WakeUp();
				return;
			}
		}
		EnqueueFunction(TUniqueFunction<void()>(Forward<TWork>(Work)));
	}

	/** The heap-allocated path (-WebGPUSubmit without qarena, and closures too large for a chunk) */
	void EnqueueFunction(TUniqueFunction<void()>&& Work);

	/** Queues work and waits until it ran (not on the executor) */
	void EnqueueAndWait(TUniqueFunction<void()>&& Work);

	/** Marks async WebGPU work outstanding (native: the executor polls ProcessEvents while any is) */
	void BeginAsync() { PendingAsync.fetch_add(1); WakeUp(); }
	void EndAsync() { PendingAsync.fetch_sub(1); }

	/**
	 * Native, executor only, outside any closure: while async work is outstanding, runs the callbacks Dawn has ready
	 * (wgpuInstanceProcessEvents; every map and work-done callback is AllowProcessEvents natively, WebGPUExecutorCallbackMode).
	 * Called in the executor loop after each Drain and, inside Drain, between closures right after a closure that called
	 * YieldAfterCurrent (a present), or whenever at least 1 ms has passed since the last pump (the clock is read after each
	 * closure while async work is outstanding). A callback so waits about 1 ms plus the closure that is running for the
	 * executor, or the loop's 1 ms idle wait, never a whole drain; no native blocking wait pumps events itself, each is
	 * released by this pump. No-op on the web, where callbacks run on the browser main thread between tasks
	 */
	bool PumpEvents();   // true when it called wgpuInstanceProcessEvents
#if !UE_BUILD_SHIPPING
	/** Native executor: when the pump before the one running now started (0 before the second pump). A callback the running
	 *  pump delivers was not ready when that earlier pump ran, so the time since then bounds how long it waited for the pump */
	double GetPreviousPumpStart() const { return PreviousPumpStart; }
#endif

	bool IsExecutorThread() const;

	/** Runs queued work; native: the thread's loop, Wasm: the main thread's proxied drain */
	void Drain();

	/** Wasm: ends the current drain after this work item, so the browser composites the canvas (it presents the current
	 *  texture only when the main thread's task returns); the rest of the queue runs on the next animation frame.
	 *  Native: Drain pumps events right after this work item (PumpEvents) and continues */
	void YieldAfterCurrent() { bYieldAfterCurrent = true; }

	/** Wasm: a drain from the event loop (a producer's wake-up or the time budget); held while a present waits for its frame.
	 *  Runs inside the main-thread guard (WebGPUGuardedMainThreadEntry, WebGPUDevice.cpp), as EndFrameWait does */
	void DrainFromEventLoop();

	/** Wasm, main thread, inside the guard only: the bodies of DrainFromEventLoop (Kind 0) and EndFrameWait (Kind 1, Serial) */
	void RunGuardedMainThreadEntry(int32 Kind, uint32 Serial);

	/** Wasm, main thread: the page was hidden or shown (document visibilitychange, and the state when the executor starts) */
	void SetPageHidden(bool bHidden);

	WGPUInstance Instance = nullptr;

private:
	void WakeUp();

	static bool UseClosureLog();
	bool RunNext();
	/** Wasm, main thread: the frame callback (or a hidden page's timer) of the present's frame wait Serial drains */
	void EndFrameWait(uint32 Serial);
	/** Wasm, main thread: the unguarded bodies (RunGuardedMainThreadEntry) */
	void DrainFromEventLoopBody();
	void EndFrameWaitBody(uint32 Serial);

	TQueue<TUniqueFunction<void()>, EQueueMode::Mpsc> Queue;
	FWebGPUClosureLog Closures;
	std::atomic<int32> PendingAsync{0};
	std::atomic<bool> bStop{false};
	std::atomic<bool> bDrainScheduled{false};
	bool bYieldAfterCurrent = false;
	double LastPumpSeconds = 0.0;   // native executor: when PumpEvents last called wgpuInstanceProcessEvents
#if !UE_BUILD_SHIPPING
	double PreviousPumpStart = 0.0, CurrentPumpStart = 0.0;   // native executor: the frame loop's pacing counters, read by a paired base-against-change comparison; nothing gates on them (callback wait)
#endif
	/** Wasm, main thread: set by a present's yield until the drain after the next browser frame. The browser shows one canvas
	 *  texture per frame, so a present that ran before that frame's rendering update replaced the previous one unseen */
	bool bAwaitingFrame = false;
	/** Wasm, main thread: the frame wait a present's yield started, ended by the first of its callbacks (a page hidden while it
	 *  waits adds a timer, and the animation frame may come too once the page is shown) */
	uint32 FrameWaitSerial = 0;
	bool bFrameWaitPending = false;
	/** Wasm, main thread: the document is hidden. A hidden page gets no animation frames, so the frame wait is a timer, and the
	 *  render-fence timeout is suspended (the browser runs a hidden page's timers about once a second, or once a minute) */
	bool bPageHidden = false;
	double PageHiddenAt = 0.0;
	uint32 PresentsWhileHidden = 0;
	FEvent* WorkEvent = nullptr;
	class FRunnableThread* Thread = nullptr;
	class FRunnable* Runnable = nullptr;
	uint32 ExecutorThreadId = 0;
	friend class FWebGPUExecutorRunnable;
};

extern FWebGPUExecutor GWebGPUExecutor;

/** Where render-side threads block on the executor or the GPU */
// InFlightGpu and InFlightPresent split FramesInFlight by the bound that held it (GPU-complete or presented)
enum class EWebGPUWait : uint8 { AndWait, GpuIdle, BufferLock, StagingLock, ReadSurface, FramesInFlight, InFlightGpu, InFlightPresent, FenceWait, Num };
struct FWebGPUWaitStats
{
	std::atomic<uint64> Count[uint8(EWebGPUWait::Num)] = {};
	std::atomic<uint64> Micros[uint8(EWebGPUWait::Num)] = {};
	/** main-thread time in executor drains, and from a post-present yield to its animation frame */
	std::atomic<uint64> ExecutorBusyMicros{0}, ExecutorYieldMicros{0};
	/** Wasm: event-loop drains held back because a present was waiting for its frame */
	std::atomic<uint64> HeldDrains{0};
	/** presented minus GPU-completed frames at the last end of drawing */
	std::atomic<uint64> GpuLag{0};
	/** Per end of drawing, submitted minus presented and presented minus completed (sums and count); per frame, the
	 *  time from its present to its queue work-done callback (sum, max, count) */
	std::atomic<uint64> LagFrames{0}, LagUnpresented{0}, LagIncomplete{0};
	std::atomic<uint64> DoneCount{0}, DoneSumMicros{0}, DoneMaxMicros{0};
#if !UE_BUILD_SHIPPING
	/** The frame loop's pacing counters, read by a paired base-against-change comparison; nothing gates on them (not in Shipping), since start, never reset (WebGPUHello's frame loop reads them per frame):
	 *  present to work-done (count, sum); the staging-buffer and CPU-readback-texture maps' submit-to-callback time (count,
	 *  sum, max); native wgpuInstanceProcessEvents calls by the executor (count, time); staging buffers created because the
	 *  previous one was still mapping; native, each readback map callback's wait for its pump, bounded by the time since the
	 *  previous pump started (count, sum, max); and the staging buffers' map-read buffers created and destroyed, with the
	 *  bytes they hold and the maxima of both */
	std::atomic<uint64> DoneTotalCount{0}, DoneTotalMicros{0};
	std::atomic<uint64> MapCount{0}, MapSumMicros{0}, MapMaxMicros{0};
	std::atomic<uint64> PumpCount{0}, PumpMicros{0}, PumpInDrainCount{0};   // PumpInDrainCount: the pumps Drain ran between closures
	std::atomic<uint64> StagingBuffersWhileMapping{0};
	std::atomic<uint64> CallbackWaitCount{0}, CallbackWaitSumMicros{0}, CallbackWaitMaxMicros{0};
	std::atomic<uint64> StagingBuffersCreated{0}, StagingBuffersDestroyed{0}, StagingLiveMax{0};
	std::atomic<int64> StagingLiveBytes{0}, StagingLiveBytesMax{0};
	/** A readback map callback (executor, natively inside PumpEvents): the time since the previous pump started */
	void AddCallbackWait(double PreviousPumpStart)
	{
		if (PreviousPumpStart > 0.0)
		{
			const uint64 Us = uint64((FPlatformTime::Seconds() - PreviousPumpStart) * 1.0e6);
			CallbackWaitCount.fetch_add(1, std::memory_order_relaxed);
			CallbackWaitSumMicros.fetch_add(Us, std::memory_order_relaxed);
			uint64 Max = CallbackWaitMaxMicros.load(std::memory_order_relaxed);
			while (Us > Max && !CallbackWaitMaxMicros.compare_exchange_weak(Max, Us, std::memory_order_relaxed)) {}
		}
	}
	/** A staging buffer's map-read buffer of Bytes created or handed to WebGPUDeferDestroy (executor) */
	void NoteStagingBuffer(bool bCreated, uint64 Bytes)
	{
		if (bCreated)
		{
			const uint64 Live = StagingBuffersCreated.fetch_add(1, std::memory_order_relaxed) + 1 - StagingBuffersDestroyed.load(std::memory_order_relaxed);
			uint64 Max = StagingLiveMax.load(std::memory_order_relaxed);
			while (Live > Max && !StagingLiveMax.compare_exchange_weak(Max, Live, std::memory_order_relaxed)) {}
			const int64 LiveBytes = StagingLiveBytes.fetch_add(int64(Bytes), std::memory_order_relaxed) + int64(Bytes);
			int64 MaxBytes = StagingLiveBytesMax.load(std::memory_order_relaxed);
			while (LiveBytes > MaxBytes && !StagingLiveBytesMax.compare_exchange_weak(MaxBytes, LiveBytes, std::memory_order_relaxed)) {}
		}
		else
		{
			StagingBuffersDestroyed.fetch_add(1, std::memory_order_relaxed);
			StagingLiveBytes.fetch_sub(int64(Bytes), std::memory_order_relaxed);
		}
	}
	/** A readback map callback (executor): the time since its copy was submitted (FPlatformTime::Seconds) */
	void AddMapLatency(double SubmittedAt)
	{
		const uint64 Us = uint64((FPlatformTime::Seconds() - SubmittedAt) * 1.0e6);
		MapCount.fetch_add(1, std::memory_order_relaxed);
		MapSumMicros.fetch_add(Us, std::memory_order_relaxed);
		uint64 Max = MapMaxMicros.load(std::memory_order_relaxed);
		while (Us > Max && !MapMaxMicros.compare_exchange_weak(Max, Us, std::memory_order_relaxed)) {}
	}
#endif
	/** Executor drain time since start (never reset), and its value at the last frame end */
	std::atomic<uint64> ExecutorBusyTotalMicros{0};
	uint64 ExecutorBusyAtLastPresent = 0;   // executor
	double OuterDrainStart = 0.0;           // executor: the outermost open drain's start (or the last frame end inside it)
	int32 DrainDepth = 0;                   // executor: Wasm drains can nest (a closure that waits drains the queue)
	void AddExecutorBusy(uint64 BusyMicros)
	{
		ExecutorBusyMicros.fetch_add(BusyMicros, std::memory_order_relaxed);
		ExecutorBusyTotalMicros.fetch_add(BusyMicros, std::memory_order_relaxed);
	}
	/** Executor, at each RHI frame end (also offscreen, which presents nothing): busy time since the last into GRHIThreadTime */
	void MarkFrame();
	/** "andwait 12/3.4 ms, gpuidle 0/0 ms, ..." since the last call, then reset */
	FString TakeSummary();
};
extern FWebGPUWaitStats GWebGPUWaitStats;
struct FWebGPUScopedWait
{
	EWebGPUWait Kind;
	double Start;
	explicit FWebGPUScopedWait(EWebGPUWait InKind) : Kind(InKind), Start(FPlatformTime::Seconds()) {}
	~FWebGPUScopedWait()
	{
		GWebGPUWaitStats.Count[uint8(Kind)].fetch_add(1);
		GWebGPUWaitStats.Micros[uint8(Kind)].fetch_add(uint64((FPlatformTime::Seconds() - Start) * 1.0e6));
	}
};

/** Executor-only device state */
struct FWebGPUDeviceState
{
	WGPUAdapter Adapter = nullptr;
	WGPUDevice Device = nullptr;
	WGPUQueue Queue = nullptr;
	WGPULimits Limits = {};
	bool bBC = false;
	bool bBCSliced3D = false;   // BC formats in 3D textures
	bool bASTC = false;   // texture-compression-astc: requested on an adapter without BC, or with -WebGPUASTC
	bool bDepth32Stencil8 = false;
	bool bRG11B10Renderable = false;
	bool bFloat32Filterable = false;
	bool bFloat32Blendable = false;   // float32-blendable: blending into r32float/rg32float/rgba32float targets
	bool bUnorm16Formats = false;   // r16/rg16/rgba16 unorm and snorm (texture-formats-tier1, or Dawn's unorm16 feature)
	bool bDepthClipControl = false;
	bool bTier1Formats = false;   // texture-formats-tier1: storage for rg11b10ufloat, rg16float, r8/rg8/r16/rg16 (Firefox 158 lacks it)
	bool bBGRA8Storage = false;   // Bgra8unorm-storage, so PF_B8G8R8A8 reports typed UAV stores (a game's masks)
	// The desktop tier (SP_WEBGPU_SM5), asked for with -WebGPUSM5 and used only when the device has what it needs
	bool bSM5 = false;
	// The mobile deferred tier (SP_WEBGPU_ES3_1_DEFERRED), wanted by the project or -WebGPUMobileDeferred and used only when the
	// device and the build have what it needs
	bool bMobileDeferred = false;
	// the implementation tracks texture usage per aspect (Dawn: Chrome, Edge, native), so a pass that writes only
	// stencil may sample its depth aspect; false for Firefox's wgpu, which keeps the whole-texture rule
	bool bPerAspectUsage = true;
	// WebKit (iOS 26.2): a render bundle that draws with a pipeline without a fragment stage breaks the passes after it, so
	// pipelines without a pixel shader get an empty fragment stage there (WebGPUPipelines.cpp)
	bool bFragmentStageAlways = false;
	// The page's browser engine (WebGPUDevice.cpp): -1 not WebKit; else WebKit's major version where the user agent names one,
	// 0 where it does not. Safari's Version/ is the WebKit release (on iOS every browser runs the system's WebKit). From iOS 26
	// the OS token is frozen at an 18_x value (18_6 on 26, 18_7 on 27) and the Mac's at 10_15_7, so those name no version (Version/
	// counts only as its own token, after a space), and other iOS browsers and app web
	// views, which send no Version/, give 0. A unified browser identity for the RHI and the page is a follow-up
	int32 WebKitMajor = -1;
	// WebKit before 27 (Safari 26.x on iOS, iPadOS and macOS; measured on iOS 26.5 and macOS Safari 26.6.2, fixed in 27.0) fails
	// every depth test against a read-only depth attachment, so there a pass that attaches depth read-only attaches it writable
	// instead (loaded and stored; no pipeline of such a pass writes depth), and its draws sample a copy of the depth target made
	// before the pass (WebGPUDepthAspectCopy.h). A WebKit that names no version counts as before 27. r.WebGPU.WritableDepth
	// (-1 auto, 0 off, 1 on) overrides it. Remove when the minimum supported Safari and iOS is 27
	bool bWritableDepthAttachments = false;
	bool bSubgroups = false;
	bool bClipDistances = false;
	bool bTier2Formats = false;   // texture-formats-tier2: read-write storage in the tier-1 formats and rgba16float/rgba8...
	bool bShaderF16 = false;      // shader-f16: 16-bit half-float arithmetic on mobile GPUs
	bool bCompatibilityMode = false; // WebGPU Compatibility Mode (GLES 3.1 Android 11/12 fallback via featureLevel:compatibility)
	uint32 SubgroupMinSize = 0;
	uint32 SubgroupMaxSize = 0;
	/** Uniform bindings of one stage that take dynamic offsets (WebGPUBindGroups.cpp): half the count the RHI requests
	 *  (WebGPUDevice.cpp DynamicUniformBuffersToRequest: 4 where the adapter offers 8 or 9, 5 where it offers 10 or more;
	 *  the adapter's half under -WebGPUAdapterDynamicUniforms), never the granted device's limit, which a page-made device
	 *  sets to the adapter's whole count. The count in use is WebGPUDynamicUniformsPerStageInUse (0 without the bind group
	 *  cache) */
	int32 DynamicUniformsPerStage = 4;
	FString AdapterName;
	uint32 VendorId = 0;
	WGPUBackendType Backend = WGPUBackendType_Undefined;
};

extern FWebGPUDeviceState GWebGPU;

/** The uniform bindings of one stage that take dynamic offsets in this run: GWebGPU.DynamicUniformsPerStage, or 0 without
 *  the bind group cache (a -WebGPUSubmit list that leaves bgcache out binds every uniform buffer at a fixed offset; its
 *  records name that lever set "nobgcache"). The one count the stage groups' layouts (WebGPUBindGroups.cpp), the replay's
 *  check of recorded layouts (WebGPUPipelines.cpp StaleRecordedLayout) and the lines that print it (the adapter limits
 *  line, the prewarm summary) use */
int32 WebGPUDynamicUniformsPerStageInUse();

// ----------------------------------------------------------------------------------------------------------------------
// Formats

struct FWebGPUFormatInfo
{
	WGPUTextureFormat Format = WGPUTextureFormat_Undefined;
	WGPUTextureFormat SrgbFormat = WGPUTextureFormat_Undefined;
	EWebGPUSampleType SampleType = EWebGPUSampleType::Float;
	bool bRenderable = false;
	bool bDepth = false;
	bool bStencil = false;
	bool bCompressed = false;
	bool bUnorm16AsHalf = false;
	/** 16-bit unorm data stored as 32-bit floats (PF_G16R16 without unorm16 formats but with float32-filterable: the
	 *  velocity target, whose half-float storage put zero velocity 0.6 px off at 1280 px and made TAA drop its history) */
	bool bUnorm16AsFloat = false;
	bool bSnorm16AsHalf = false;   // 16-bit snorm data stored as 16-bit float (no unorm16 formats): uploads convert
	bool bSnorm16AsFloat = false;  // 16-bit snorm data stored as 32-bit floats (as bUnorm16AsFloat, for snorm): uploads convert
	bool bA8AsRGBA = false;        // PF_A8 stored as RGBA8 with the value in alpha: uploads expand (WebGPUFormats.cpp)   // a 16-bit unorm UE format stored as 16-bit float: uploads convert (WebGPUFormats.cpp)
};

const FWebGPUFormatInfo& WebGPUGetFormat(EPixelFormat Format);
void WebGPUSetupPixelFormats();
WGPUVertexFormat WebGPUVertexFormat(EVertexElementType Type);
/** The storage-capable stand-in for a format without texture-formats-tier1 (WebGPUResources.cpp) */
WGPUTextureFormat WebGPUCoreStorageFormat(WGPUTextureFormat Format);
WGPUCompareFunction WebGPUCompare(ECompareFunction Function);
WGPUBlendFactor WebGPUBlendFactor(EBlendFactor Factor);
WGPUBlendOperation WebGPUBlendOp(EBlendOperation Op);
WGPUStencilOperation WebGPUStencilOp(EStencilOp Op);
WGPUAddressMode WebGPUAddressMode(ESamplerAddressMode Mode);

// ----------------------------------------------------------------------------------------------------------------------
// Resources

class FWebGPUBuffer : public FRHIBuffer
{
public:
	FWebGPUBuffer(const FRHIBufferCreateDesc& Desc) : FRHIBuffer(Desc) {}
	virtual ~FWebGPUBuffer() override;

	WGPUBuffer Buffer = nullptr;   // executor
	uint64 AllocatedSize = 0;
	/** The bytes counted in the RHI memory stats (rhi.DumpMemory, stat RHI); moves with RHIReplaceResources */
	uint64 StatsSize = 0;
	/** This buffer created Buffer and destroys it when done; false after RHIReplaceResources gave it to another */
	bool bOwnsHandle = true;
	/**
	 * A range of the volatile arena (Buffer is the arena's, from ArenaOffset). Set at creation and moved by
	 * RHIReplaceResources (render thread); every write-lock moves ArenaOffset to a fresh range (executor).
	 */
	bool bArena = false;
	uint64 ArenaOffset = 0;   // executor
	/** Write-locked memory, uploaded on unlock */
	TArray<uint8> LockMemory;
	uint32 LockOffset = 0;
	uint32 LockSize = 0;
	EResourceLockMode LockMode = RLM_WriteOnly;
	/** (WebGPUTypedBuffers.cpp) the twin typed views of a sub-32-bit format bind (a 32-bit word per component),
	 *  refilled from Buffer when the CPU wrote Buffer since (WriteGeneration); executor */
	WGPUBuffer Expanded = nullptr;
	uint64 ExpandedSize = 0;
	uint8 ExpandedFormat = 0;
	uint32 WriteGeneration = 1;
	uint32 ExpandedGeneration = 0;
	/** the narrow format of a typed view made of this buffer (set when the view is created): an in-order write makes the twin */
	uint8 TwinFormatHint = 0;

	void TakeOwnershipFrom(FWebGPUBuffer& Other) { TakeOwnership(Other); }
	void ReleaseOwnershipOfDesc() { ReleaseOwnership(); }   // RHIReplaceResources with a null source
};

/**
 * The hand-over between a readback destination's map callbacks and its reader (WebGPUReadback.cpp), one per staging buffer
 * and per CPU-readback texture. Each copy into the destination is a generation (1, 2, ...), and its map starts when the copy
 * is submitted:
 * - the issuing thread takes the memory the copy's map reads into (TakeLanding: the spare a reader gave back, else new), so
 *   a map callback allocates no readback memory and never writes memory a reader holds;
 * - the map callback runs on the executor (WebGPUExecutorCallbackMode) and hands its bytes over (HandOver) with their
 *   placement: only a successful map goes into Landed, in generation order, and only when it is not covered (a reader took
 *   a newer generation, or a newer whole copy landed), so a stale map or a failed one never replaces a newer or an older good
 *   result. Landed or failed, the callback resolves its generation, then places the parts no older copy can still land under
 *   (up to ResolvedThrough) at their place: into the whole copy before them, else into Contents (UE-413060);
 * - ResolvedThrough is the highest generation G such that every copy up to G has resolved (landed or failed); a newer copy
 *   that resolves first never makes an older pending one look resolved;
 * - a reader waits until ResolvedThrough reaches the copies issued so far, then, under Lock (WebGPUWaitAndTakeNewest), a
 *   whole copy that landed becomes Contents (moved, not copied). Contents is the destination's persistent CPU contents: a
 *   part of a CPU-readback texture (a copy narrower than the extent or not at (0,0)) is copied into its rows at its place,
 *   keeping the bytes around it. A staging buffer's Contents is written only by its reader (a lock returns a pointer into
 *   it); a texture's map takes its own copy of Contents under Lock, so a callback never writes memory a reader holds. When no
 *   copy has landed, Contents reads as zeros.
 * Lock is held only for moves, row copies (a part's, a texture map's copy of Contents) and counters, never across a WebGPU call (on the web a callback can
 * also run inside an executor call, on emdawnwebgpu's error path). HandOver changes Landed, ResolvedEarly and ResolvedThrough
 * together under it, so a reader's snapshot under Lock sees a resolved generation's bytes whenever it sees it resolved.
 */
/** Defined where CPU-readback copies land at their DestPosition (UE-413060); WebGPUHello T21 builds against RHIs without it */
#define WEBGPU_READBACK_PLACEMENT 1
/** Where a copy's landed bytes go in its destination's contents (UE-413060). bWhole: they are the destination's contents in
 *  its own layout (every staging-buffer copy; a texture copy at (0,0) of the whole extent at the extent's pitch) and replace
 *  them as they are. Else Rows rows of RowBytes bytes, TightPitch apart in the landed bytes, go DestPitch apart from byte
 *  DestOffset of the contents (clipped to the extent when the copy was made), the bytes around them kept */
struct FWebGPUReadbackPlacement
{
	uint64 DestOffset = 0;
	uint32 DestPitch = 0;
	uint32 TightPitch = 0;
	uint32 RowBytes = 0;
	uint32 Rows = 0;
	uint64 ContentsBytes = 0;   // a part's: the size of the destination's contents (the extent at DestPitch)
	bool bWhole = true;
};

struct FWebGPUReadbackLanding
{
	struct FLandedCopy
	{
		uint32 Generation = 0;
		FWebGPUReadbackPlacement Placement;
		TArray<uint8> Bytes;
	};
	std::atomic<uint32> Issued{0};            // copies recorded (the issuing thread)
	std::atomic<uint32> ResolvedThrough{0};   // stored under Lock (HandOver); read without it by waits
	FCriticalSection Lock;
	/** Lock: successful maps not yet taken, oldest first: at most a whole copy (with the parts after it placed in it), then
	 *  the parts that landed while an older copy was still unresolved, at most one per copy in flight behind it (a whole copy
	 *  drops the older ones). One entry in steady state (inline: no allocation) */
	TArray<FLandedCopy, TInlineAllocator<2>> Landed;
	TArray<uint8> Spare;                      // Lock: memory for the next copy's map
	TSet<uint32> ResolvedEarly;               // Lock: generations above ResolvedThrough that resolved first (empty in steady state)
	/** What the reader reads, and the generation that is (0: nothing landed yet). A staging buffer's: only its reader writes it.
	 *  A texture's: HandOver places parts in it and a map copies it, both under Lock */
	TArray<uint8> Contents;
	uint32 ContentsGeneration = 0;            // Lock: the newest copy in Contents (a stale map is older)
	/** The reader's: each message is logged once per destination (a wait that ran out; every copy resolved and none landed;
	 *  every copy resolved and the newest ones failed) */
	bool bWarnedTimeout = false;
	bool bWarnedEmpty = false;
	bool bWarnedNewestFailed = false;

	/** The issuing thread: memory of Bytes bytes for the next copy's map (the spare, grown if it is too small) */
	TArray<uint8> TakeLanding(uint32 Bytes);
	/** Executor, in the map callback of Generation: hands Bytes over with their placement when bMapped and not covered,
	 *  resolves the generation, places the parts it can (UE-413060), and keeps the memory left over as the spare when there is
	 *  none (else it stays in Bytes and is freed with it) */
	void HandOver(uint32 Generation, bool bMapped, TArray<uint8>& Bytes, const FWebGPUReadbackPlacement& Placement = FWebGPUReadbackPlacement());
	/** Under Lock: keeps the larger of Memory and the spare as the spare (so a part's small memory never pushes out a whole
	 *  copy's). True when Memory is left holding memory to free (counted as a free); the caller frees it */
	bool KeepAsSpare(TArray<uint8>& Memory);
};

class FWebGPUTexture : public FRHITexture
{
public:
	FWebGPUTexture(const FRHITextureCreateDesc& Desc) : FRHITexture(Desc)
	{
		if (EnumHasAnyFlags(Desc.Flags, TexCreate_CPUReadback))
		{
			Readback = MakeUnique<FWebGPUReadbackLanding>();
			if (!Desc.IsTexture3D())
			{
				// Its CPU contents (mip 0, slice 0, in UE's block layout, as RHIMapStagingSurface returns them), made here with the
				// texture, so the executor places a part into them with no allocation there (UE-413060). A whole copy's memory
				// replaces them, and they become the next copy's landing memory (the spare)
				const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
				const uint64 Bytes = uint64(FMath::DivideAndRoundUp<uint32>(uint32(Desc.Extent.X), Info.BlockSizeX)) * Info.BlockBytes
					* FMath::DivideAndRoundUp<uint32>(uint32(Desc.Extent.Y), Info.BlockSizeY);
				if (Bytes <= uint64(MAX_int32))
				{
					Readback->Contents.SetNumZeroed(int32(Bytes));
				}
			}
		}
	}
	virtual ~FWebGPUTexture() override;

	virtual void* GetTextureBaseRHI() override { return this; }

	/** A CPUReadback texture's copies (RHICopyTexture maps each as soon as it is submitted; RHIMapStagingSurface waits until
	 *  every one issued has resolved). Only CPUReadback textures have one */
	TUniquePtr<FWebGPUReadbackLanding> Readback;

	WGPUTexture Texture = nullptr;      // executor
	WGPUTextureView DefaultView = nullptr;
	WGPUTextureFormat Format = WGPUTextureFormat_Undefined;
	/** The format of its storage (UAV) views: Format, except for an sRGB texture with UAVs, which is made in the
	 *  linear format with the sRGB one as a view format (WebGPU has no sRGB storage; D3D does the same with a typeless resource) */
	WGPUTextureFormat StorageFormat = WGPUTextureFormat_Undefined;
	WGPUTextureUsage Usage = WGPUTextureUsage_None;   // The texture's usage (an sRGB view of a storage texture drops StorageBinding)
	EWebGPUSampleType SampleType = EWebGPUSampleType::Float;
	/** Back buffers resolve to the surface's current texture at replay */
	bool bIsBackBuffer = false;
	class FWebGPUViewport* Viewport = nullptr;
	/** The bytes counted in the RHI memory stats */
	uint64 StatsSize = 0;
	/** Depth-stencil textures (WebGPUDepthAspectCopy.cpp): the writes of each aspect by passes and copies, and the copy that
	 *  draws sample where the implementation tracks usage for the whole texture, or on every implementation for a target
	 *  attached writable only because read-only depth fails (bForcedWritableDepth), with the writes it holds; executor */
	uint32 DepthWrites = 1;
	uint32 StencilWrites = 1;
	WGPUTexture AspectCopy = nullptr;
	uint32 AspectCopyDepthWrites = 0;
	uint32 AspectCopyStencilWrites = 0;
	uint8 AspectCopiesWanted = 0;
	/** The current RHI render pass attaches this depth target writable only because read-only depth fails here
	 *  (GWebGPU.bWritableDepthAttachments): it writes no depth (and no stencil unless bForcedPassWritesStencil), and its draws
	 *  sample the copy; executor */
	bool bForcedWritableDepth = false;
	/** That pass also writes the stencil aspect (a DepthRead_StencilWrite pass): its copy holds only depth as current */
	bool bForcedPassWritesStencil = false;
	TMap<uint64, WGPUTextureView> AspectCopyViews;

	WGPUTextureView GetView(uint32 MipIndex, uint32 NumMips, uint32 ArraySlice, uint32 NumSlices, WGPUTextureViewDimension Dimension, WGPUTextureAspect Aspect = WGPUTextureAspect_All, bool bStorage = false);
	WGPUTexture GetTexture();

private:
	TMap<uint64, WGPUTextureView> Views;
};

/**
 * The RHI's texture references (RHICreateTextureReference), with a second view of the target for the executor. The engine's
 * view (ReferencedTexture) is retargeted when the command list holding the update is translated, as FDynamicRHI does: the RHI's
 * translate-time calls see the update at its place in the list, and render-thread readers see it once that list is translated.
 * Draws resolve ExecutorTexture when the executor builds their bind groups: a closure queued at the same point retargets it, so
 * draws queued before an update still bind the old texture, and the new one is bound only after the copies and uploads queued
 * ahead of the update.
 */
class FWebGPUTextureReference final : public FRHITextureReference
{
public:
	explicit FWebGPUTextureReference(FRHITexture* InTexture) : FRHITextureReference(InTexture), ExecutorTexture(GetReferencedTexture()) {}

	/** The engine's view, on the thread that translates the command list */
	void SetEngineTexture(FRHITexture* InTexture) { SetReferencedTexture(InTexture); }

	/** The executor's view: set at creation, then only on the executor (AsTexture reads it) */
	TRefCountPtr<FRHITexture> ExecutorTexture;
};

class FWebGPUSamplerState : public FRHISamplerState
{
public:
	FSamplerStateInitializerRHI Initializer;
	WGPUSampler Sampler = nullptr;            // executor
	WGPUSampler NonFilteringSampler = nullptr; // for unfilterable textures
	bool bSharedSampler = false;               // the handle is shared by descriptor (WebGPUResources.cpp), never released here
	bool bSharedNonFilteringSampler = false;
	virtual ~FWebGPUSamplerState() override;
	WGPUSampler GetSampler(bool bFiltering);
};

class FWebGPURasterizerState : public FRHIRasterizerState
{
public:
	FRasterizerStateInitializerRHI Initializer;
	uint32 Hash = 0; // the content hash the pipeline key uses: callers may create an equal state anew each frame
	virtual bool GetInitializer(FRasterizerStateInitializerRHI& Init) override { Init = Initializer; return true; }
};

class FWebGPUDepthStencilState : public FRHIDepthStencilState
{
public:
	FDepthStencilStateInitializerRHI Initializer;
	uint32 Hash = 0; // the content hash the pipeline key uses: callers may create an equal state anew each frame
	virtual bool GetInitializer(FDepthStencilStateInitializerRHI& Init) override { Init = Initializer; return true; }
};

class FWebGPUBlendState : public FRHIBlendState
{
public:
	FBlendStateInitializerRHI Initializer;
	uint32 Hash = 0; // the content hash the pipeline key uses: callers may create an equal state anew each frame
	virtual bool GetInitializer(FBlendStateInitializerRHI& Init) override { Init = Initializer; return true; }
};

class FWebGPUVertexDeclaration : public FRHIVertexDeclaration
{
public:
	FVertexDeclarationElementList Elements;
	uint32 Hash = 0; // the content hash the pipeline key uses: callers may create an equal state anew each frame
	virtual bool GetInitializer(FVertexDeclarationElementList& Init) override { Init = Elements; return true; }
};

struct FWebGPUShaderData
{
	// What r.WebGPU.ShaderText keeps: 2 (default) the one container this device uses (a compute shader's low-limit variant
	// or its own) without its WGSL text, which stays Oodle-packed in PackedWgsl; 1, or text that did not pack, that container
	// with its text; 0 all the code received. Wgsl() gives the text to each reader (the module, storage-format and
	// interpolation variants, the bind-time reads below), any of which can come at any time in the shader's life
	TArray<uint8> Code;
	FWebGPUShaderCodeView View;
	TArray<uint8> PackedWgsl;   // empty: the text is plain in Code and View.Code (r.WebGPU.ShaderText 0 or 1, or it did not pack)
	int32 WgslLength = 0;
	bool bPackedZlib = false;
	WGPUShaderModule Module = nullptr; // executor
	TMap<uint32, WGPUShaderModule> Variants; // executor: storage-format (WebGPUBindGroups.cpp ModuleFor) and interpolation variants
	FAnsiString EntryPoint;
	FRHIShader* RHIShader = nullptr; // the owning shader (its resource table and static slots)
	// The resource table's bindings, decoded once (executor; WebGPUBindGroups.cpp)
	TArray<uint64> ResourceSlots;
	bool bResourceSlotsBuilt = false;
	// The stale-cook guard (WebGPUBindGroups.cpp CheckCookedLayouts): the resource table's uniform buffers, one bit per buffer
	// index, whose compiled layout hash has been compared with the bound buffer's (executor)
	uint32 LayoutsCheckedBits = 0;
	// (sampler binding << 8) | texture binding for each texture a sampler samples, read from the WGSL at the first
	// draw that binds an unfilterable texture (WebGPUBindGroups.cpp SamplerPairs); PairsState 0 unread, 1 read, -1 unreadable
	TArray<uint16> SamplerPairs;
	int8 PairsState = 0;
	// (group << 24) | (binding << 8) | components of each storage buffer's array element (1-4 for a 32-bit scalar or vector),
	// read from the WGSL at the first compute bind of a narrow typed view (WebGPUTypedBuffers.cpp
	// WebGPUShaderElementComponents); ElementCompsState 0 unread, 1 read
	TArray<uint32> ElementComps;
	int8 ElementCompsState = 0;
	bool Init(TConstArrayView<uint8> InCode, const TCHAR* StageName);
	void ReleaseModule();
	/** Executor: the WGSL module, created at its first use by a pipeline or dispatch (creating one for every RHI shader
	 *  made the browser parse and validate every global shader at start-up, 26 s for one on Firefox; -WebGPUEagerShaderModules
	 *  creates them at the shader's creation as before) */
	WGPUShaderModule ModuleNow();
	/** The shader has WGSL to make modules from (ModuleNow or a storage-format variant); no module is created by asking */
	bool HasCode() const { return WgslLength > 0; }
	/** The WGSL text: View.Code when it is kept plain, else unpacked into Scratch. A failed unpack is fatal (the bytes are this
	 *  process's own). Reader names the caller in the -WebGPUPipelineTimes line of each unpack */
	FAnsiStringView Wgsl(TArray<ANSICHAR>& Scratch, const TCHAR* Reader) const;
	/** A module's label (its entry point, so a Dawn trace names it) and, with -WebGPUPipelineTimes, one line per module
	 *  created: which, how big, when (33 creates landed in the first frames; which ones?) */
	WGPUShaderModule CreateModule(FAnsiStringView Wgsl, const TCHAR* Kind);
	bool bModuleTried = false;   // executor
};

class FWebGPUVertexShader : public FRHIVertexShader, public FWebGPUShaderData { public: virtual ~FWebGPUVertexShader() override { ReleaseModule(); } };
class FWebGPUPixelShader : public FRHIPixelShader, public FWebGPUShaderData { public: virtual ~FWebGPUPixelShader() override { ReleaseModule(); } };
class FWebGPUComputeShader : public FRHIComputeShader, public FWebGPUShaderData { public: virtual ~FWebGPUComputeShader() override { ReleaseModule(); } };

FWebGPUShaderData* WebGPUGetShaderData(FRHIShader* Shader);

/** A CPU-readable copy of a buffer range (RHICopyToStagingBuffer, then RHILockStagingBuffer): map-read memory, executor-owned */
class FWebGPUStagingBuffer : public FRHIStagingBuffer
{
public:
	virtual ~FWebGPUStagingBuffer() override;
	virtual void* Lock(uint32 Offset, uint32 NumBytes) override;
	/** Ends one lock; the last of nested locks ends the lock (an unlock while not locked: a check, else ignored) */
	virtual void Unlock() override;
	virtual uint64 GetGPUSizeBytes() const override { return Size; }
	/**
	 * RHILockStagingBuffer, the locking thread: counts a lock; false when the buffer is locked already. A second lock before
	 * Unlock is a caller error (a check, unless the test cvar r.WebGPU.Test.AllowDoubleLock allows it); otherwise it is warned
	 * about once and returns the first lock's memory unchanged: nothing is handed over, grown or moved to the spare. A larger
	 * second lock gets a copy of the locked bytes, then zeros, in LockScratch. Only the last Unlock ends the lock, so a caller
	 * that locks twice and unlocks once keeps the buffer locked, and every later lock returns the same old bytes
	 */
	bool BeginLock();
	int32 GetLockDepth() const { return LockDepth; }

	WGPUBuffer Buffer = nullptr; // executor
	uint64 Size = 0;             // executor
	/** The copies' hand-over: the locking thread reads Landing.Contents from RHILockStagingBuffer to the last Unlock. A copy
	 *  may land while the buffer is locked (other RHIs ensure on a copy into a locked staging buffer): it waits in Landed for
	 *  the next lock, and the locked bytes stay intact. The map starts as soon as the copy is submitted, so a lock after UE's
	 *  fence finds the data (locks that started the map themselves cost a main-thread round trip each, about 38 ms of
	 *  render-thread wait per frame in a level) */
	FWebGPUReadbackLanding Landing;
	/** The locking thread: for each nested lock larger than Contents, a copy of the locked bytes, then zeros (an array each, so
	 *  none moves), freed at the last Unlock */
	TArray<TArray<uint8>> LockScratch;
	bool bMapPending = false;    // executor

private:
	int32 LockDepth = 0;         // the locking thread: locks not yet unlocked, never negative
};

class FWebGPUUniformBuffer : public FRHIUniformBuffer
{
public:
	FWebGPUUniformBuffer(const FRHIUniformBufferLayout* InLayout) : FRHIUniformBuffer(InLayout) {}
	virtual ~FWebGPUUniformBuffer() override;
	WGPUBuffer Buffer = nullptr; // executor
	uint32 Size = 0;
	TArray<uint8> Shadow;        // executor: the constants as last filled
	/** A uniform view (ERHIUniformBufferFlags::UniformView): the buffer range this SRV names is the uniform buffer */
	TRefCountPtr<FRHIShaderResourceView> UniformViewSRV;
	// A single-frame or single-draw buffer's constants sit in the uniform ring at Offset of
	// Buffer, which the ring owns (executor)
	uint64 Offset = 0;
	bool bSingleFrame = false;
	bool bRingBacked = false;
	/** In a stable uniform slot (r.WebGPU.StableUniformSlots; bRingBacked too), placed in slot frame SlotEpoch (executor) */
	bool bSlotBacked = false;
	uint32 SlotEpoch = 0;
	/** With stable bindings: the buffer an update that could not write in place swapped out, kept for the next such update
	 *  (the two alternate, so bind groups and render bundles naming them stay valid), and the last submission binding it */
	WGPUBuffer Spare = nullptr;   // executor
	uint64 SpareBoundSerial = ~0ull;
	uint64 LastBoundSerial = ~0ull;   // The last context submission whose draws bind Buffer (executor)
	/** Copies the constants into a new buffer or ring slot (in place only under ubinplace, WebGPUResources.cpp) and records the layout's resources */
	void Fill(const void* Contents);
};

class FWebGPUViewport : public FRHIViewport
{
public:
	virtual ~FWebGPUViewport() override;
	virtual void* GetNativeWindow(void** AddParam = nullptr) const override { return WindowHandle; }

	void* WindowHandle = nullptr;
	uint32 SizeX = 0;
	uint32 SizeY = 0;
	WGPUSurface Surface = nullptr;       // executor
	WGPUTextureFormat SurfaceFormat = WGPUTextureFormat_BGRA8Unorm;
	WGPUTexture CurrentTexture = nullptr; // executor, for the frame being recorded
	TRefCountPtr<FWebGPUTexture> BackBuffer;
	bool bConfigured = false;
	std::atomic<uint64> FramesSubmitted{0};
	std::atomic<uint64> FramesPresented{0};
	/**
	 * the last frame whose GPU work is done (queue work-done after its present); the render thread paces on it. Shared:
	 * the work-done callback holds this counter, not the viewport, so a callback still pending (the browser fires it tens of
	 * milliseconds after the present) does not keep a reference that a viewport resize asserts against
	 */
	TSharedRef<std::atomic<uint64>, ESPMode::ThreadSafe> FramesCompleted = MakeShared<std::atomic<uint64>, ESPMode::ThreadSafe>(0);
	void ConfigureSurface();
	WGPUTexture AcquireCurrentTexture();
#if PLATFORM_WASM
	// The browser expires the canvas texture whenever it composites, which can fall inside a frame the render thread is
	// still recording. Frames draw into this texture instead; the present task copies it to the canvas in one task.
	WGPUTexture Offscreen = nullptr;       // executor
	WGPUTextureView OffscreenView = nullptr;
	uint32 OffscreenX = 0;
	uint32 OffscreenY = 0;
	WGPUTextureView AcquireOffscreenView();
	void PresentOffscreen();
#endif
};

class FWebGPUGPUFence : public FRHIGPUFence
{
public:
	FWebGPUGPUFence(FName Name) : FRHIGPUFence(Name) {}
	virtual void Clear() override { ++Issued; }
	virtual bool Poll() const override { return Done.load() >= Issued.load(); }
	virtual void Wait(FRHICommandListImmediate& RHICmdList, FRHIGPUMask GPUMask) const override;
	/** Each write (and Clear) takes the next serial; a write's work-done callback raises Done to its own serial, so an older write's
	 *  callback cannot signal a newer write */
	std::atomic<uint64> Issued{1};
	std::atomic<uint64> Done{0};
	/** The serial of the latest translated write: below Issued, only Clears came since it. Read once no write is pending
	 *  (Wait flushes recorded writes first) */
	std::atomic<uint64> Written{0};
};

class FWebGPURenderQuery : public FRHIRenderQuery
{
public:
	ERenderQueryType Type = RQT_Undefined;
	/** Occlusion: the samples that passed (Dawn: binary), valid while bReady; Generation counts its begins */
	std::atomic<uint64> Result{1};
	std::atomic<bool> bReady{true};
	std::atomic<uint32> Generation{0};
};

// ----------------------------------------------------------------------------------------------------------------------
// The upload/uniform ring: queue writes are ordered with submits, so a per-submission ring can restart after each submit

class FWebGPURing
{
public:
	/** Executor: copies Data into the ring; returns the buffer and offset (256-byte aligned) */
	void Allocate(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset);
	void Reset() { Offset = 0; ChunkIndex = 0; }
private:
	static constexpr uint64 ChunkSize = 4 * 1024 * 1024;
	TArray<WGPUBuffer> Chunks;
	int32 ChunkIndex = 0;
	uint64 Offset = 0;
};

// ----------------------------------------------------------------------------------------------------------------------
// The RHI

class FWebGPUCommandContext;

/** An RHI transition's private data: whether it changes UAV access (RHICreateTransition, RHIBeginTransitions) */
struct FWebGPUTransitionData
{
	bool bUnorderedAccess = false;
};

class FWebGPUDynamicRHI : public FDynamicRHIPSOFallback
{
public:
	FWebGPUDynamicRHI();

	virtual void Init() override;
	virtual void PostInit() override;
	virtual void RHICreateTransition(FRHITransition* Transition, const FRHITransitionCreateInfo& CreateInfo) override;
	virtual void Shutdown() override;
	virtual const TCHAR* GetName() override { return TEXT("WebGPU"); }
	virtual ERHIInterfaceType GetInterfaceType() const override { return ERHIInterfaceType::Null; }

	virtual FSamplerStateRHIRef RHICreateSamplerState(const FSamplerStateInitializerRHI& Initializer) final override;
	virtual FRasterizerStateRHIRef RHICreateRasterizerState(const FRasterizerStateInitializerRHI& Initializer) final override;
	virtual FDepthStencilStateRHIRef RHICreateDepthStencilState(const FDepthStencilStateInitializerRHI& Initializer) final override;
	virtual FBlendStateRHIRef RHICreateBlendState(const FBlendStateInitializerRHI& Initializer) final override;
	virtual FVertexDeclarationRHIRef RHICreateVertexDeclaration(const FVertexDeclarationElementList& Elements) final override;
	virtual FPixelShaderRHIRef RHICreatePixelShader(const FRHICreateShaderDesc& Desc) final override;
	virtual FVertexShaderRHIRef RHICreateVertexShader(const FRHICreateShaderDesc& Desc) final override;
	virtual FGeometryShaderRHIRef RHICreateGeometryShader(const FRHICreateShaderDesc& Desc) final override { return nullptr; }
	virtual FComputeShaderRHIRef RHICreateComputeShader(const FRHICreateShaderDesc& Desc) final override;
	virtual FBoundShaderStateRHIRef RHICreateBoundShaderState(FRHIVertexDeclaration*, FRHIVertexShader*, FRHIPixelShader*, FRHIGeometryShader*) final override { return new FRHIBoundShaderState(); }

	virtual FUniformBufferRHIRef RHICreateUniformBuffer(const void* Contents, const FRHIUniformBufferLayout* Layout, EUniformBufferUsage Usage, EUniformBufferValidation Validation) final override;
	virtual void RHIUpdateUniformBuffer(FRHICommandListBase& RHICmdList, FRHIUniformBuffer* UniformBufferRHI, const void* Contents) final override;

	[[nodiscard]] virtual FRHIBufferInitializer RHICreateBufferInitializer(FRHICommandListBase& RHICmdList, const FRHIBufferCreateDesc& CreateDesc) final override;
	virtual void* LockBuffer_BottomOfPipe(FRHICommandListBase& RHICmdList, FRHIBuffer* Buffer, uint32 Offset, uint32 Size, EResourceLockMode LockMode) final override;
	virtual void UnlockBuffer_BottomOfPipe(FRHICommandListBase& RHICmdList, FRHIBuffer* Buffer) final override;
	virtual void RHIReplaceResources(FRHICommandListBase& RHICmdList, TArray<FRHIResourceReplaceInfo>&& ReplaceInfos) final override;
	virtual FTextureReferenceRHIRef RHICreateTextureReference(FRHICommandListBase& RHICmdList, FRHITexture* InReferencedTexture) final override;
	virtual void RHIUpdateTextureReference(FRHICommandListBase& RHICmdList, FRHITextureReference* TextureRef, FRHITexture* NewTexture) final override;

	virtual FRHICalcTextureSizeResult RHICalcTexturePlatformSize(FRHITextureDesc const& Desc, uint32 FirstMipIndex) final override;
	virtual void RHIGetTextureMemoryStats(FTextureMemoryStats& OutStats) final override;
	/** WebGPU's minStorageBufferOffsetAlignment: UE's dynamic read buffers place their views on it */
	virtual uint64 RHIGetMinimumAlignmentForBufferBackedSRV(EPixelFormat Format) final override { return 256; }
	virtual bool RHIGetTextureMemoryVisualizeData(FColor*, int32, int32, int32, int32) final override { return false; }
	[[nodiscard]] virtual FRHITextureInitializer RHICreateTextureInitializer(FRHICommandListBase& RHICmdList, const FRHITextureCreateDesc& CreateDesc) final override;
	virtual FTextureRHIRef RHIAsyncCreateTexture2D(uint32 SizeX, uint32 SizeY, uint8 Format, uint32 NumMips, ETextureCreateFlags Flags, ERHIAccess InResourceState, void** InitialMipData, uint32 NumInitialMips, const TCHAR* DebugName, FGraphEventRef& OutCompletionEvent) final override;
	virtual FShaderResourceViewRHIRef RHICreateShaderResourceView(FRHICommandListBase& RHICmdList, FRHIViewableResource* Resource, FRHIViewDesc const& ViewDesc) final override;
	virtual FUnorderedAccessViewRHIRef RHICreateUnorderedAccessView(FRHICommandListBase& RHICmdList, FRHIViewableResource* Resource, FRHIViewDesc const& ViewDesc) final override;
	virtual uint32 RHIComputeMemorySize(FRHITexture* TextureRHI) final override;
	virtual FRHILockTextureResult RHILockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments) final override;
	virtual void RHIUnlockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments) final override;
	virtual void RHIUpdateTexture2D(FRHICommandListBase& RHICmdList, FRHITexture* Texture, uint32 MipIndex, const FUpdateTextureRegion2D& UpdateRegion, uint32 SourcePitch, const uint8* SourceData) final override;
	virtual void RHIUpdateTexture3D(FRHICommandListBase& RHICmdList, FRHITexture* Texture, uint32 MipIndex, const FUpdateTextureRegion3D& UpdateRegion, uint32 SourceRowPitch, uint32 SourceDepthPitch, const uint8* SourceData) final override;
	virtual void RHIBindDebugLabelName(FRHICommandListBase& RHICmdList, FRHITexture* Texture, const TCHAR* Name) final override {}
	virtual void RHIReadSurfaceData(FRHITexture* Texture, FIntRect Rect, TArray<FColor>& OutData, FReadSurfaceDataFlags InFlags) final override;
	virtual void RHIReadSurfaceFloatData(FRHITexture* Texture, FIntRect Rect, TArray<FFloat16Color>& OutData, ECubeFace CubeFace, int32 ArrayIndex, int32 MipIndex) final override;
	virtual void RHIRead3DSurfaceFloatData(FRHITexture* Texture, FIntRect Rect, FIntPoint ZMinMax, TArray<FFloat16Color>& OutData) final override {}
	virtual FGPUFenceRHIRef RHICreateGPUFence(const FName& Name) final override;
	virtual FStagingBufferRHIRef RHICreateStagingBuffer() final override { return new FWebGPUStagingBuffer(); }
	virtual void* RHILockStagingBuffer(FRHIStagingBuffer* StagingBuffer, FRHIGPUFence* Fence, uint32 Offset, uint32 SizeRHI) final override;
	virtual void RHIUnlockStagingBuffer(FRHIStagingBuffer* StagingBuffer) final override { StagingBuffer->Unlock(); }
	virtual void RHIMapStagingSurface(FRHITexture* Texture, FRHIGPUFence* Fence, void*& OutData, int32& OutWidth, int32& OutHeight, uint32 GPUIndex) final override;
	virtual void RHIUnmapStagingSurface(FRHITexture* Texture, uint32 GPUIndex) final override;

	virtual FRenderQueryRHIRef RHICreateRenderQuery(ERenderQueryType QueryType) final override;
	virtual bool RHIGetRenderQueryResult(FRHIRenderQuery* RenderQuery, uint64& OutResult, bool bWait, uint32 GPUIndex = INDEX_NONE) final override;

	virtual void RHIEndDrawingViewport(FRHICommandListImmediate& RHICmdList, FRHIViewport* Viewport, const FRHIPresentArgs& PresentArgs) final override;
	virtual FTextureRHIRef RHIGetViewportBackBuffer(FRHIViewport* Viewport) final override;
	virtual void RHIEndFrame(const FRHIEndFrameArgs& Args) final override;
	virtual void RHIAliasTextureResources(FTextureRHIRef& DestTexture, FTextureRHIRef& SrcTexture) final override {}
	virtual FViewportRHIRef RHICreateViewport(void* WindowHandle, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat) final override;
	virtual void RHIResizeViewport(FRHIViewport* Viewport, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat) final override;
	virtual void RHITick(float DeltaTime) final override {}
	virtual void RHIBlockUntilGPUIdle() final override;
	virtual bool RHIGetAvailableResolutions(FScreenResolutionArray& Resolutions, bool bIgnoreRefreshRate) final override { return false; }
	virtual void RHIGetSupportedResolution(uint32& Width, uint32& Height) final override {}
	virtual void* RHIGetNativeDevice() final override { return GWebGPU.Device; }
#if ENABLE_LOW_LEVEL_MEM_TRACKER || UE_MEMORY_TRACE_ENABLED
	virtual void RHIUpdateAllocationTags(FRHICommandListBase& RHICmdList, FRHIBuffer* Buffer) final override {}
#endif
	virtual class IRHICommandContext* RHIGetDefaultContext() final override;
	virtual IRHIComputeContext* RHIGetCommandContext(ERHIPipeline Pipeline) final override { return nullptr; }
	virtual FRHIFinalizeContextsResult RHIFinalizeContexts(FRHIFinalizeContextsArgs&& Args) final override;
	virtual void RHISubmitCommandLists(FRHISubmitCommandListsArgs&& Args) final override {}

	FWebGPUCommandContext* Context = nullptr;

	/** Texture lock memory, by texture, mip and array slice (uploaded on unlock) */
	TMap<TTuple<FRHITexture*, uint32, uint32>, TArray<uint8>> TextureLocks;
	/** Mapped staging surfaces: each map's own copy of the texels, freed at the last unmap. A second map before Unmap is a
	 *  caller error (a check, unless r.WebGPU.Test.AllowDoubleLock allows it); otherwise it returns the first map's bytes
	 *  unchanged and counts in Depth, so Unmap stays balanced */
	struct FStagingMap
	{
		TArray<uint8> Bytes;
		int32 Depth = 1;
	};
	TMap<FRHITexture*, FStagingMap> StagingMaps;
	FCriticalSection LocksSection;

	/** Not on the executor (the executor delivers the map callback this waits for): reads a texture region into RGBA8/BGRA8
	 *  or float16 rows; blocks the calling thread until mapped */
	void ReadTextureRegion(FWebGPUTexture* Texture, FIntRect Rect, uint32 MipIndex, uint32 ArraySlice, TArray<uint8>& OutBytes, uint32& OutBytesPerPixel, uint32 Depth = 1);
	/** UE-415364. Not on the executor: decodes Rect of a block-compressed texture's mip and slice on the GPU into Out, zeroed by
	 *  the caller, Width x Height FColors (bHalf: FFloat16Colors), blocking until read. False, leaving the zeros, with a warning
	 *  naming Function and the reason when it cannot (3D textures, a rect, mip or slice outside the texture, a rect larger than
	 *  one buffer) */
	bool ReadCompressedRegion(FWebGPUTexture* Texture, FIntRect Rect, uint32 MipIndex, uint32 ArraySlice, bool bHalf, uint8* Out, const TCHAR* Function);
};

extern FWebGPUDynamicRHI* GWebGPURHI;

/** What the executor is creating, named in the WebGPU error it causes (WebGPUDevice.cpp) */
extern const TCHAR* GWebGPUErrorContext;

// ----------------------------------------------------------------------------------------------------------------------
// The command context: records closures for the executor

class FWebGPUCommandContext : public IRHICommandContext
{
public:
	FWebGPUCommandContext();

	// IRHIComputeContext
	virtual void RHISetComputePipelineState(FRHIComputePipelineState* ComputePipelineState) override;
	virtual void RHIDispatchComputeShader(uint32 ThreadGroupCountX, uint32 ThreadGroupCountY, uint32 ThreadGroupCountZ) override;
	virtual void RHIDispatchIndirectComputeShader(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset) override;
	virtual void RHIBeginTransitions(TArrayView<const FRHITransition*> Transitions) override;
	virtual void RHIEndTransitions(TArrayView<const FRHITransition*> Transitions) override {}
	virtual void RHIClearUAVFloat(FRHIUnorderedAccessView* UnorderedAccessViewRHI, const FVector4f& Values) override;
	virtual void RHIClearUAVUint(FRHIUnorderedAccessView* UnorderedAccessViewRHI, const FUintVector4& Values) override;
	virtual void RHISetShaderParameters(FRHIComputeShader* Shader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters) override;
	virtual void RHISetStaticUniformBuffers(const FUniformBufferStaticBindings& InUniformBuffers) override;
	virtual void RHISetStaticUniformBuffer(FUniformBufferStaticSlot Slot, FRHIUniformBuffer* UniformBuffer) override;
	// UE 5.9's IRHICommandContext has no RHISetUniformBufferDynamicOffset (the 5.9 renderer never sets one), so this is not an override
	void RHISetUniformBufferDynamicOffset(FUniformBufferStaticSlot Slot, uint32 Offset);
#if WITH_RHI_BREADCRUMBS
	virtual void RHIBeginBreadcrumbGPU(FRHIBreadcrumbNode* Breadcrumb) override;
	virtual void RHIEndBreadcrumbGPU(FRHIBreadcrumbNode* Breadcrumb) override;
#endif

	// IRHICommandContext
	virtual void RHISetMultipleViewports(uint32 Count, const FViewportBounds* Data) override;
	virtual void RHIBeginRenderQuery(FRHIRenderQuery* RenderQuery) override;
	virtual void RHIEndRenderQuery(FRHIRenderQuery* RenderQuery) override;
	virtual void RHISetStreamSource(uint32 StreamIndex, FRHIBuffer* VertexBuffer, uint32 Offset) override;
	virtual void RHISetViewport(float MinX, float MinY, float MinZ, float MaxX, float MaxY, float MaxZ) override;
	virtual void RHISetScissorRect(bool bEnable, uint32 MinX, uint32 MinY, uint32 MaxX, uint32 MaxY) override;
	virtual void RHISetGraphicsPipelineState(FRHIGraphicsPipelineState* GraphicsState, uint32 StencilRef, bool bApplyAdditionalState) override;
#if PLATFORM_USE_FALLBACK_PSO
	virtual void RHISetGraphicsPipelineState(const FGraphicsPipelineStateInitializer& PsoInit, uint32 StencilRef, bool bApplyAdditionalState) override;
#endif
	virtual void RHISetShaderParameters(FRHIGraphicsShader* Shader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters) override;
	virtual void RHISetStencilRef(uint32 StencilRef) override;
	virtual void RHISetBlendFactor(const FLinearColor& BlendFactor) override;
	virtual void RHIDrawPrimitive(uint32 BaseVertexIndex, uint32 NumPrimitives, uint32 NumInstances) override;
	virtual void RHIDrawPrimitiveIndirect(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset) override;
	virtual void RHIDrawIndexedPrimitive(FRHIBuffer* IndexBuffer, int32 BaseVertexIndex, uint32 FirstInstance, uint32 NumVertices, uint32 StartIndex, uint32 NumPrimitives, uint32 NumInstances) override;
	virtual void RHIDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset) override;
	virtual void RHIMultiDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset, FRHIBuffer* CountBuffer, uint32 CountBufferOffset, uint32 MaxDrawArguments) override;
	virtual void RHISetDepthBounds(float MinDepth, float MaxDepth) override {}
	virtual void RHISetShadingRate(EVRSShadingRate ShadingRate, EVRSRateCombiner Combiner) override {}
	virtual void RHIBeginRenderPass(const FRHIRenderPassInfo& InInfo, const TCHAR* InName) override;
	virtual void RHIEndRenderPass() override;
	virtual void RHICopyTexture(FRHITexture* SourceTexture, FRHITexture* DestTexture, const FRHICopyTextureInfo& CopyInfo) override;
	virtual void RHICopyBufferRegion(FRHIBuffer* DestBuffer, uint64 DstOffset, FRHIBuffer* SourceBuffer, uint64 SrcOffset, uint64 NumBytes) override;
	virtual void RHICopyToStagingBuffer(FRHIBuffer* SourceBuffer, FRHIStagingBuffer* DestinationStagingBuffer, uint32 Offset, uint32 NumBytes) override;
	virtual void RHIWriteGPUFence(FRHIGPUFence* Fence) override;

	/** Executor side: ends any pass, finishes and submits the encoder */
	void SubmitPending();
	/** Queue the submit of everything recorded so far */
	void Flush();
};

// GPU memory is freed when a texture or buffer is destroyed; a release alone drops the browser's
// handle, which frees the memory only at a later JavaScript garbage collection (GPU process memory climbed to 3-4 GB at the
// site load against about 0.26 GB of live RHI resources). The executor queues the handle and destroys it right after the
// next queue submit, which carries every command recorded before the release (webgpu.DestroyOnRelease, default 1).
void WebGPUDeferDestroy(WGPUBuffer Buffer);
namespace UE::WebGPU
{
	/** the expanded twin a typed view of a sub-32-bit format binds (false: bind the packed buffer); executor. With
	 *  InOrder (no pass open), a fill it needs is recorded there instead of in a submission of its own */
	bool WebGPUExpandedTypedView(FWebGPUBuffer* Buffer, EPixelFormat Format, uint64 OffsetInBytes, uint64 SizeInBytes,
		WGPUBuffer& OutBuffer, uint64& OutOffset, uint64& OutSize, WGPUCommandEncoder InOrder = nullptr);
	void WebGPUReleaseExpanded(WGPUBuffer Expanded);
	/** The component count of the array element a storage buffer binding of Shader declares (its WGSL declaration of that group
	 *  and binding, then its struct's runtime array; 1-4 for 32-bit scalars and vectors), read once per shader; 0 when it cannot
	 *  be told (a gathered binding, a struct or 16-bit element) */
	uint32 WebGPUShaderElementComponents(FWebGPUShaderData* Shader, uint32 Group, uint32 Binding);
	/** A compute dispatch's typed SRV of a sub-32-bit format whose shader element has another word count than the twin
	 *  (a Buffer<float4> of an R8 or G16R16F view, the sparse volume texture tile upload): a window of the view's elements at
	 *  the shader's stride, bound at offset 0, which the dispatch fills in its encoder's order before its compute pass */
	struct FWebGPUTypedWindow
	{
		TRefCountPtr<FWebGPUBuffer> Source;
		EPixelFormat Format = PF_Unknown;
		uint32 FirstElem = 0;
		uint32 NumElems = 0;
		uint32 Words = 0;
		WGPUBuffer Window = nullptr;
	};
	/** At a compute bind: the window for a view of Format read as ShaderComponents (true, OutBuffer/Offset/Size its binding),
	 *  or false when the twin path (the format's stride) is right or the window would not fit a storage binding */
	bool WebGPUComputeTypedWindow(FWebGPUBuffer* Buffer, EPixelFormat Format, uint64 OffsetInBytes, uint64 SizeInBytes,
		uint32 ShaderComponents, FWebGPUTypedWindow& OutWindow, WGPUBuffer& OutBuffer, uint64& OutOffset, uint64& OutSize);
	/** Fills the window in Encoder's order (no pass open) from the buffer's twin, made current there first; and its release */
	void WebGPUFillTypedWindow(const FWebGPUTypedWindow& Window, WGPUCommandEncoder Encoder);
	void WebGPUReleaseTypedWindow(FWebGPUTypedWindow& Window);
	/** Bytes per block of Format as its WebGPU texture stores it (A8 as RGBA8, unorm16 as 32-bit floats differ from UE's) */
	uint32 WebGPUStoredBlockBytes(EPixelFormat Format);
	/** NumBlocks blocks of Format from the WebGPU texture's layout (a copy's row) to UE's, the converted formats converted back */
	void WebGPUStoredToTexels(EPixelFormat Format, const uint8* Stored, uint8* Out, uint32 NumBlocks);
	/**
	 * Reads a mapped copy's rows (Rows of Columns blocks of Format, Pitch bytes apart, a multiple of 256, as the texture stores
	 * them) into OutTight (TightPitch bytes per row, UE's layout), with wgpuBufferReadMappedRange and no allocation: rows stored
	 * as UE stores them and a multiple of 4 bytes long go straight into OutTight, all others through a 4 KiB stack buffer in
	 * chunks. False when a read fails
	 */
	bool WebGPUReadStoredRows(WGPUBuffer Mapped, EPixelFormat Format, uint32 Rows, uint32 Columns, uint32 Pitch, uint8* OutTight, uint32 TightPitch);
	/**
	 * The callback mode of every map, work-done, error-scope and async-pipeline callback registered after start-up, so every
	 * such callback runs on the executor and may do executor work directly (releases, deferred destroys, hand-overs):
	 * - web: AllowSpontaneous; emdawnwebgpu runs callbacks on the browser main thread, which is the executor, between tasks;
	 *   on its error and abort paths it may also run one synchronously inside the executor call that failed, so a callback
	 *   body takes no lock that a closure holds across a WebGPU call;
	 * - native: AllowProcessEvents; Dawn runs them only inside wgpuInstanceProcessEvents, which only the executor calls
	 *   (FWebGPUExecutor::PumpEvents), outside any closure, while an async count is held (each site holds one until its
	 *   callback ran, or its waiter does).
	 * The start-up callbacks (adapter, device, device lost) keep their own mode: the adapter and device callbacks write the
	 * device globals (GWebGPU) before the RHI serves any command, while Init waits for them; device lost only logs
	 */
	inline WGPUCallbackMode WebGPUExecutorCallbackMode()
	{
#if PLATFORM_WASM
		return WGPUCallbackMode_AllowSpontaneous;
#else
		return WGPUCallbackMode_AllowProcessEvents;
#endif
	}
#if !UE_BUILD_SHIPPING
	/** Readback arrays a hand-over freed (the spare had one already) or an issuing thread grew (T18's no_alloc leg) */
	void WebGPUCountReadbackFree();
	void WebGPUCountReadbackAlloc();
	/**
	 * Test hooks (WebGPUReadback.cpp, not in Shipping), for WebGPUHello's T18:
	 * - r.WebGPU.Test.DelayMapCallback=<generation>: that map's hand-over is held until any later map's hand-over ran, or with
	 *   r.WebGPU.Test.HoldMapUntilReleased=1 until the test releases it (WebGPUTestReleaseHeldMaps(true), from an executor
	 *   closure: a held hand-over releases references, so it runs on the executor only);
	 * - r.WebGPU.Test.FailMap=<generation>: that map is handled as a failed map, its landing memory filled with a poison pattern;
	 * - r.WebGPU.Test.FailMapRead=<generation>: that map succeeds and its read is handled as failed (landing poisoned);
	 * - counters of the held hand-overs that ran, of the hand-overs that ran unheld, and of the readback messages logged (each
	 *   once per destination) with the number each reported last.
	 */
	bool WebGPUTestHoldsMap(uint32 Generation);
	void WebGPUTestHoldMap(TUniqueFunction<void()>&& HandOver);
	void WebGPUTestReleaseHeldMaps(bool bForce = false);
	int32 WebGPUTestHeldMapsRun();
	int32 WebGPUTestHeldMapsWaiting();   // held hand-overs not yet run
	bool WebGPUTestFailsMap(uint32 Generation);
	bool WebGPUTestFailsMapRead(uint32 Generation);
	void WebGPUTestNoteHandOver();
	int32 WebGPUTestHandOversRun();   // hand-overs that ran when their map resolved (not held)
	bool WebGPUTestTextureLive(const void* Texture);   // the texture has not been destroyed (WebGPUResources.cpp)
	int32 WebGPUTestNestedLocks(bool bSurfaceMap);     // nested staging-buffer locks or staging-surface maps since start
	int32 WebGPUTestDeferredReleasesQueued();          // references handed back by the executor and not yet dropped (WebGPUCommands.cpp)
	int32 WebGPUTestReadbackFrees();
	int32 WebGPUTestReadbackAllocs();
	/** Bytes the readers copied into CPU-readback textures' contents for copies that were a part of the destination (UE-413060;
	 *  a whole copy is moved, not copied: WebGPUHello T21 checks the full-size path places none) */
	int64 WebGPUTestReadbackPlacedBytes();
	void WebGPUCountReadbackPlaced(uint64 Bytes);
	/** The readback messages a lock or map logged (each once per destination), by kind */
	enum class EWebGPUReadbackWarning : uint8 { Timeout, AllFailed, NewestFailed };
	int32 WebGPUTestReadbackWarnings(EWebGPUReadbackWarning Kind);
	/** The number the last message of that kind reported: unresolved copies (Timeout), copies (AllFailed), newest failed
	 *  copies (NewestFailed) */
	int32 WebGPUTestReadbackWarningCount(EWebGPUReadbackWarning Kind);
#else
	inline void WebGPUCountReadbackFree() {}
	inline void WebGPUCountReadbackAlloc() {}
	inline void WebGPUCountReadbackPlaced(uint64) {}
#endif
	/** r.WebGPU.Test.AllowDoubleLock (not in Shipping): a second staging-buffer lock or staging-surface map before its unlock
	 *  takes the path of builds without checks (warned once; the first one's memory returned, or for a larger staging lock a
	 *  copy of the locked bytes, then zeros) instead of failing a check */
	bool WebGPUTestAllowsDoubleLock();
	/** The end of a readback map callback (WebGPUReadback.cpp, WebGPUCopies.cpp): runs HandOver now, with no allocation; only
	 *  the test cvar r.WebGPU.Test.DelayMapCallback (not in Shipping) boxes it, to hold that generation */
	template <typename FHandOver>
	void WebGPUFinishMapHandOver(uint32 Generation, FHandOver&& HandOver)
	{
#if !UE_BUILD_SHIPPING
		if (WebGPUTestHoldsMap(Generation))
		{
			WebGPUTestHoldMap(TUniqueFunction<void()>(Forward<FHandOver>(HandOver)));
			return;
		}
#endif
		HandOver();
#if !UE_BUILD_SHIPPING
		WebGPUTestNoteHandOver();
		WebGPUTestReleaseHeldMaps();
#endif
	}
	/**
	 * A buffer of Size bytes (a multiple of 4) created mapped at creation, so zero-filled, with DataSize bytes of Data at
	 * DataOffset (at most 8, and Data reaching to within 8 bytes of the end), written with wgpuBufferWriteMappedRange from
	 * Data and small stack images: on the web the bindings make no wasm-heap copy of the mapping. Unmapped; never nullptr: when
	 * the mapping cannot be allocated (wgpuDeviceCreateBuffer returns no buffer, or the browser maps fewer bytes than a write
	 * needs, as WebKit can under memory pressure: UE-416157) the program stops (WebGPUBufferOutOfMemory), before any write.
	 * A GPU allocation that fails is not seen here: the buffer comes back invalid and the device reports an out-of-memory
	 * error. Size must be a non-zero multiple of 4, which is checked in every configuration
	 */
	WGPUBuffer WebGPUCreateBufferWithData(WGPUBufferUsage Usage, uint64 Size, uint64 DataOffset, const void* Data, uint64 DataSize);
	/**
	 * A buffer of Size bytes (a multiple of 4) created mapped at creation and filled with Pattern (PatternBytes, 1 to 16,
	 * dividing 4 or a multiple of 4) repeated from its start; with RowPitch (a multiple of 256), each RowPitch-byte row holds
	 * RowBytes of the pattern from the row's start, rounded up to 4 bytes. When the pattern's period divides 256 the buffer is
	 * filled in one run and the rows' padding holds pattern bytes too; otherwise the padding stays zero. Written with
	 * wgpuBufferWriteMappedRange from a static image (executor only), no wasm-heap copy of the mapping. Unmapped; never
	 * nullptr, as WebGPUCreateBufferWithData
	 */
	WGPUBuffer WebGPUCreateBufferWithPattern(WGPUBufferUsage Usage, uint64 Size, const void* Pattern, uint32 PatternBytes, uint32 RowBytes = 0, uint32 RowPitch = 0);
	/**
	 * wgpuDeviceCreateBuffer returned no buffer for a buffer of Size bytes mapped at creation, or its mapping is shorter than a
	 * write into it needs: the mapping could not be allocated (the only reason once the size is a non-zero multiple of 4). Stops
	 * the program as out of memory through FPlatformMemory::OnOutOfMemory on every thread (on the web the platform's stop does
	 * not wait on the browser main thread),
	 * after a line naming the buffer (web: "... buffer mapped at creation (<Size> bytes)")
	 */
	[[noreturn]] void WebGPUBufferOutOfMemory(uint64 Size);
	/** The CPU wrote Buffer (initial data, unlock, arena write): its twin refills at the next typed bind, and while
	 *  it has one the stage memos are invalidated (a memo reuses a bind group without resolving its views) */
	void WebGPUNoteBufferWrite(FWebGPUBuffer* Buffer);
	/** writes Buffer through a staging copy recorded in Encoder (no pass open), in order with its other commands; the bytes
	 *  sharing a 4-byte word with the write keep their values (WebGPUCopyWordsInOrder, to the end of Buffer's own bytes).
	 *  BufferSize is Buffer's size when the write was recorded: a later RHIReplaceResources changes GetSize() before its swap runs */
	void WebGPUWriteBufferInOrder(FWebGPUBuffer* Buffer, WGPUCommandEncoder Encoder, uint64 Offset, const void* Data, uint64 Size, uint64 BufferSize);
	/** Whether a CPU write of Size bytes at Offset shares a 4-byte word with bytes below KeepEnd that it does not write (UE-413119):
	 *  an unaligned start, or an unaligned end before KeepEnd. Bytes from KeepEnd on are the buffer's own padding */
	inline bool WebGPUWriteSharesWords(uint64 Offset, uint64 Size, uint64 KeepEnd)
	{
		return Size != 0 && ((Offset & 3) != 0 || (((Offset + Size) & 3) != 0 && Offset + Size < KeepEnd));
	}
	/**
	 * Records in Encoder (no pass open) a write of Size bytes of Data at Offset of Buffer, widened to the whole 4-byte words it
	 * touches (WebGPU writes and copies buffers in words). When the first or last word holds bytes below KeepEnd that the write
	 * does not cover (WebGPUWriteSharesWords), those bytes keep their values: the encoder copies the edge words from Buffer into
	 * a small buffer, merges the written bytes into them by byte mask (a one-thread compute pass) and copies them back after the
	 * words between them, so the merge reads what the commands before it left there (the CPU has no copy of the buffer). Any
	 * other write is the one staging copy it always was, the words' other bytes written as zero. Buffer needs CopySrc to merge
	 */
	void WebGPUCopyWordsInOrder(WGPUBuffer Buffer, WGPUCommandEncoder Encoder, uint64 Offset, const void* Data, uint64 Size, uint64 KeepEnd);
	/** Buffer's packed bytes changed in Encoder (no pass open; an in-order write, a GPU copy): its twin, made from the typed
	 *  view's format if it has none yet, refills there, in the same order */
	void WebGPURefillTwinInOrder(FWebGPUBuffer* Buffer, WGPUCommandEncoder Encoder);
	/** Whether a typed view of Format can use an expanded twin (a narrow format the twin shader packs; a buffer whose twin would
	 *  exceed a storage binding still gets none): a property of the format alone, never of whether the buffer has a twin yet */
	bool WebGPUFormatUsesTwin(EPixelFormat Format);
	/** RHIClearUAV on a typed view of a sub-32-bit format (the view's byte range): writes the clear value into the twin's
	 *  elements and packs the words they cover, in Encoder (no pass open); false when the buffer has no twin (too large for a
	 *  storage binding) */
	bool WebGPUClearTypedTwin(FWebGPUBuffer* Buffer, EPixelFormat Format, uint64 OffsetInBytes, uint64 SizeInBytes, const uint32 (&Values)[4],
		bool bFloat, WGPUCommandEncoder Encoder);
	/** a typed UAV (the view's byte range) wrote Buffer's twin in this dispatch; WebGPUPackTwinWrites copies the
	 *  view's elements of the twins back into the packed bytes (a vertex stream reads those) after the dispatch, in a compute
	 *  pass of its own on Encoder */
	void WebGPUNoteTwinWrite(FWebGPUBuffer* Buffer, EPixelFormat Format, uint64 OffsetInBytes = 0, uint64 SizeInBytes = ~uint64(0));
	bool WebGPUHasTwinWrites();
	void WebGPUPackTwinWrites(WGPUCommandEncoder Encoder);
}
void WebGPUDeferDestroy(WGPUTexture Texture);
void WebGPUFlushDeferredDestroys();
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
void WebGPUXRayDumpIfRequested();
#endif
