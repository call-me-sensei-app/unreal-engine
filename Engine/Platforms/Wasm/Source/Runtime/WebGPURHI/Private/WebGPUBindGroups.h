// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Bind groups and resource tables.

#pragma once

#include <type_traits>

#include "WebGPUContext.h"

namespace UE::WebGPU
{
	/** One stage's bind group: the layout signature, the layout and the entries for the current bindings */
	struct FStageGroup
	{
		uint32 Signature = 0;
		WGPUBindGroupLayout Layout = nullptr;
		TArray<WGPUBindGroupEntry, TInlineAllocator<16>> Entries;
		bool bEmpty = true;
		TArray<TPair<uint32, WGPUTextureFormat>, TInlineAllocator<4>> StorageFormats;   // (binding, bound texture's format)
		TArray<TPair<uint32, uint32>, TInlineAllocator<4>> Dynamic;   // (binding, dynamic offset), in binding order
		bool bNoCache = false;   // Binds an object whose handle can be reused within a frame (the native back buffer)
		bool bOverLimit = false; // skip this draw or dispatch: over the storage limit, a gathered array too large for one binding, or a writable storage alias (the setter logs which)
		/** A compute stage's gathered read-only arrays (EWebGPUBindingKind::StorageBufferGathered): the copies into its gather
		 *  binding, which the dispatch records outside its compute pass before it sets the bind group */
		struct FGatherCopy
		{
			WGPUBuffer Source = nullptr;
			uint64 SourceOffset = 0;
			WGPUBuffer Destination = nullptr;
			uint64 DestinationOffset = 0;
			uint64 Size = 0;
		};
		TArray<FGatherCopy, TInlineAllocator<8>> GatherCopies;
		/** A compute stage's typed-view windows (WebGPUTypedBuffers.cpp): the dispatch fills them outside its compute pass before
		 *  it sets the bind group, and releases them after */
		TArray<FWebGPUTypedWindow, TInlineAllocator<1>> TypedWindows;
	};

	/**
	 * The shader module for the storage texture formats actually bound (A.5): the WGSL names a texel format per storage
	 * texture, DXC guesses it from the HLSL type (float4 -> rgba32float); a different bound format gets a variant module with
	 * the declarations rewritten, cached per format set.
	 */
	WGPUShaderModule ModuleFor(FWebGPUShaderData* Shader, const FStageGroup& Group);

	/** Static uniform buffers into the shader's buffer indices, then the resources inside its bound uniform buffers (A.4) */
	void ApplyResourceTables(FWebGPUShaderData* Shader, FStageBindings& Bindings);

	/** OutLayoutEntries (the pipeline prewarm): the layout's entries are returned and no layout is created; Out.Layout is
	 *  set only when one of that signature exists */
	void BuildStageGroup(FWebGPUShaderData* Shader, int32 Stage, WGPUShaderStage Visibility, FStageGroup& Out,
		TArray<WGPUBindGroupLayoutEntry>* OutLayoutEntries = nullptr);

	/**
	 * Stage skip, executor, draws: the stage's last group when its shader, the bindings version and every uniform
	 * buffer's backing match, with the dynamic offsets re-read (OutBindGroup its bind group); false to build it. Record saves
	 * the group BuildStageGroup just made, when it may be reused.
	 */
	bool TryStageMemo(FWebGPUShaderData* Shader, int32 Stage, FStageGroup& Out, WGPUBindGroup& OutBindGroup);
	void RecordStageMemo(FWebGPUShaderData* Shader, int32 Stage, const FStageGroup& Group, WGPUBindGroup BindGroup);

	WGPUBindGroupLayout EmptyLayout();

	/** The entries a bind-group layout was created with, by its signature (as
	 *  passed to wgpuDeviceCreateBindGroupLayout, dynamic-offset flags included); null for a signature not created yet */
	const TArray<WGPUBindGroupLayoutEntry>* LayoutEntriesFor(uint32 Signature);

	/** The layout for a signature, created from recorded entries when no draw has made it yet, and registered under
	 *  that signature so the draw that later needs it finds the same layout (and so the prewarmed pipeline's key). Label: the
	 *  shader's entry point, which names it in validation errors as BuildStageGroup's layouts do */
	WGPUBindGroupLayout LayoutFromEntries(uint32 Signature, TConstArrayView<WGPUBindGroupLayoutEntry> Entries, FAnsiStringView Label = FAnsiStringView());

	/** The stage's bind group: from the cache (-WebGPUSubmit bgcache) or created for this submission; bOutCached reports whether it lives in the cross-submit cache */
	WGPUBindGroup MakeBindGroup(const FStageGroup& Group, bool* bOutCached = nullptr);
	/** Executor: whether BindGroup currently lives in the cross-submit cache (not retired or per-submission temporary) */
	bool IsBindGroupCached(WGPUBindGroup BindGroup);

	/** The dynamic offsets of a group, in the order setBindGroup takes them */
	inline void DynamicOffsets(const FStageGroup& Group, TArray<uint32, TInlineAllocator<8>>& Out)
	{
		Out.Reset();
		for (const TPair<uint32, uint32>& Pair : Group.Dynamic) { Out.Add(Pair.Value); }
	}

	/** Copies Data into the per-submission upload ring (256-byte aligned) */
	void RingAllocate(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset);

	/** Copies a single-frame uniform buffer's constants into the uniform ring (queue write now, 256-byte aligned); false when full for this submission */
	bool UniformRingWrite(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset);

	/**
	 * Stable uniform slots (r.WebGPU.StableUniformSlots), executor: places a single-frame uniform buffer's constants in the
	 * frame's next slot of its layout (Buffer and Offset set, bSlotBacked); false when off or full (the ring then)
	 */
	bool StableUniformSlotWrite(FWebGPUUniformBuffer* UniformBuffer, const void* Data, uint32 Size);
	/** r.WebGPU.StableUniformSlots, with its default (-1) resolved by the feature level */
	bool StableBindingsEnabled();
	/** Before a slot-backed buffer is bound: placed again from its constants when its slot's frame has passed */
	void RefreshUniformSlot(FWebGPUUniformBuffer* UniformBuffer);
	/** Executor, at each RHI frame end: the slots' ordinals restart after the next submit */
	void UniformSlotsFrameEnd();

	/**
	 * Volatile arena, executor: a range of the volatile arena for a small volatile vertex or index buffer, and writes into
	 * it (kept in a CPU copy; the range written since the last submit goes up in one queue write at the submit)
	 */
	void VolatileArenaAllocate(uint64 Size, WGPUBuffer& OutBuffer, uint64& OutOffset);
	void VolatileArenaWrite(WGPUBuffer Buffer, uint64 Offset, const void* Data, uint64 Size);
	/** Executor: copies one arena range to another in the CPU copy (a rewritten buffer's new range keeps what the lock did not cover) */
	void VolatileArenaCopy(WGPUBuffer SrcBuffer, uint64 SrcOffset, WGPUBuffer DstBuffer, uint64 DstOffset, uint64 Size);
	/**
	 * Executor: arena ranges the GPU writes (a copy into a volatile buffer). Their bytes are not in the CPU copy, so the
	 * submit's upload leaves them alone until the arena hands the range out again.
	 */
	void VolatileArenaNoteGpuWrite(WGPUBuffer Buffer, uint64 Offset, uint64 Size);
	bool VolatileArenaHasGpuWrites(WGPUBuffer Buffer, uint64 Offset, uint64 Size);
	/** Executor: copies one arena range to another on the encoder, in its order (through a temporary buffer when SrcBuffer == DstBuffer) */
	void VolatileArenaCopyInOrder(WGPUCommandEncoder Encoder, WGPUBuffer SrcBuffer, uint64 SrcOffset, WGPUBuffer DstBuffer, uint64 DstOffset, uint64 Size);

	/** Any thread: whether a buffer of this usage and size is a range of the volatile arena */
	bool UsesVolatileArena(EBufferUsageFlags Usage, uint32 Size);

	/** Before the context's submit: writes the ring's batched uploads, then restarts it */
	void RingFlushAndReset();

	/**
	 * -WebGPUStats (render bundles' miss reasons): the first difference between two cached bind groups, as the binding and
	 * the field (0 layout, 1 buffer, 2 offset, 3 size, 4 sampler, 5 texture view, 6 entry count); false when either is not cached
	 */
	bool DescribeGroupChange(WGPUBindGroup Now, WGPUBindGroup Last, uint32& OutBinding, uint32& OutField, FString& OutBufferName);

	/** Executor, before a buffer, texture view or sampler handle is released: drops the cached bind groups using it */
	void ForgetBindGroupsUsing(const void* Handle);

	/** Forgets a released buffer in the open pass's bound state, so a new buffer reusing the handle is set */
	void ForgetBoundHandle(const void* Handle);

	/**
	 * RHI references the executor would drop go back to the render side instead (WebGPUCommands.cpp). UE's delete pass
	 * (FRHICommandListExecutor's Submit_Close) runs on the submitting thread and expects no other thread to drop the last
	 * reference while it runs: the executor (the browser main thread) dropping it there raced Deleting() ("OldPacked &
	 * DeletingBit" in MarkForDelete; MeshElements buffers that FBatchedElements releases right after recording a draw).
	 * The race needs a resource that was already marked for delete and then revived by a later AddRef, such as a reference
	 * built from a raw pointer at translate time. So executor work must not drop a reference that could be the last one,
	 * with two exceptions: it may drop (1) a copy of a TRefCountPtr that has held the resource since it was created and was
	 * never rebuilt from a raw pointer (while that copy exists the resource cannot be marked for delete, whenever the copy
	 * was taken); or (2) a reference built from a raw pointer in work whose closure is destroyed before its blocked caller
	 * is released, where that caller is the submitting render thread (with no RHI thread, which this RHI's device init
	 * fixes by setting GRHISupportsRHIThread = false in WebGPUDevice.cpp, the delete pass runs only in Submit_Close on that
	 * thread). Any other reference built from a raw pointer, such as one built at translate time, must be handed back
	 * through DeferRelease. Sites that drop one on the executor instead include the typed-buffer twin writes (WebGPUTypedBuffers.cpp,
	 * dropped when the writes are packed) and ReadTextureRegion's texture (WebGPUReadback.cpp, whose caller is not shown to
	 * be the submitting render thread); whether those drops can race the delete pass is not shown.
	 */
	void DeferReleaseResource(TRefCountPtr<FRHIResource>&& Resource);

	/** Executor: hands the reference to the render side and clears it */
	template <typename T>
	void DeferRelease(TRefCountPtr<T>& Ref)
	{
		if (Ref.IsValid())
		{
			DeferReleaseResource(TRefCountPtr<FRHIResource>(Ref.GetReference()));
			Ref = nullptr;
		}
	}

	/**
	 * Bumped by every change a stage group's entries can read besides the uniform buffers it re-checks
	 * itself: texture, view, sampler and UAV bindings, static slots, a uniform buffer's resource table, released handles
	 */
	extern uint64 GBindingsVersion;
	inline void BumpBindings() { ++GBindingsVersion; }

	/** Executor: sets a binding, the replaced reference released on the render side */
	template <typename TKey, typename T, typename TValue>
	void SetBinding(TMap<TKey, TRefCountPtr<T>>& Map, TKey Key, TValue&& Value)
	{
		if constexpr (std::is_same_v<T, FRHIUniformBuffer>)
		{
			// a uniform buffer with resources is checked by identity (its table): one coming or going counts as a change
			const TRefCountPtr<T>* Old = Map.Find(Key);
			const FRHIUniformBuffer* New = nullptr;
			if constexpr (std::is_pointer_v<std::decay_t<TValue>>) { New = Value; }
			else if constexpr (!std::is_same_v<std::decay_t<TValue>, std::nullptr_t>) { New = Value.GetReference(); }
			if ((Old && Old->GetReference() && (*Old)->GetResourceTable().Num()) || (New && New->GetResourceTable().Num()))
			{
				BumpBindings();
			}
		}
		else
		{
			BumpBindings();
		}
		if (TRefCountPtr<T>* Old = Map.Find(Key))
		{
			DeferRelease(*Old);
			*Old = Forward<TValue>(Value);
		}
		else
		{
			Map.Add(Key, Forward<TValue>(Value));
		}
	}

	/** Render side (the RHI context's calls): drops the references the executor handed back */
	void ReleaseDeferred();

	/** A traced draw's uniform-view windows and bound texture names (-WebGPUTraceFrame), for -WebGPUTraceDump */
	void TracePassBegin(const FString& PassName);
	void TraceDrawBegin();
	void TraceDrawEnd(const char* VertexShader, const char* PixelShader);
	/** The next traced draw is indirect with these arguments (-WebGPUTraceDump=indirect matches it and dumps them) */
	void TraceIndirectArgs(WGPUBuffer Buffer, const FString& Name, uint64 Offset);

	/** Ends a render pass whose end was held back for a possible continuation */
	void EndPassIfHeld();

	/** The serial of the context submission being recorded (executor) */
	uint64 SubmitSerial();
}
