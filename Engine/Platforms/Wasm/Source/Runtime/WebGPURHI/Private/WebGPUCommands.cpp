// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The command context. Each RHI command becomes a closure for the
// executor, which keeps one command encoder per submission, opens and closes passes, and builds pipelines and bind groups
// from the state at each draw or dispatch.

#include "WebGPUPipelines.h"
#include <atomic>
extern std::atomic<int32> GWantedRenderPipelines;   // WebGPUPipelines.cpp
extern std::atomic<int32> GDrawsSkippedPending;
#include "WebGPUStats.h"
#include "WebGPUQueries.h"
#include "WebGPUDebugDump.h"
#include "WebGPUDepthAspectCopy.h"
#include "WebGPURenderBundles.h"
#include "RHICommandList.h"
#include "RHIStaticStates.h"
#include "PipelineStateCache.h"
#include "Misc/Crc.h"
#include "Misc/CommandLine.h"
#include "Math/PackedVector.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

#if PLATFORM_WASM
#include <emscripten/em_asm.h>
#endif

namespace
{
	// Lazy clear, defined with the draw helpers below
	void BeginLazyPass();
	bool ResumeEndedPass();
	void EmitPendingClears();
	// defined with the dispatches below
	WGPUComputePassEncoder ComputePassForDispatch();
}

namespace UE::WebGPU
{
	FExecState& Exec()
	{
		static FExecState State;
		return State;
	}

	void EnsureEncoder()
	{
		FExecState& S = Exec();
		if (!S.Encoder)
		{
			S.Encoder = wgpuDeviceCreateCommandEncoder(GWebGPU.Device, nullptr);
		}
	}

	// The open pass's end, asked for and held back while the next command may continue it
	bool GPassEndPending = false;
	// The open pass's attachments as bound (views, resolve targets, depth slices, the depth view and its read-only aspects, the
	// sample count), compared exactly: a hash of them could let a pass continue one whose attachments only hashed alike
	using FPassIdentity = TArray<uint64, TInlineAllocator<28>>;
	FPassIdentity GOpenPassIdentity;
	bool bOpenPassContinuable = false;   // every attachment of the open pass stores and none resolves
	TAutoConsoleVariable<int32> CVarMergeForcedDepthPasses(
		TEXT("r.WebGPU.MergeForcedDepthPasses"), 1,
		TEXT("1 (default): a render pass whose depth target is attached writable only because read-only depth fails")
		TEXT(" (r.WebGPU.WritableDepth) continues an open pass forced the same way on the same target, when its own begin would not")
		TEXT(" refresh the copy its draws sample. 0: each such pass begins a pass of its own. Read at every such pass;")
		TEXT(" -WebGPUMergeForcedDepthPasses=0|1 (or true/false, on/off, yes/no) wins in every configuration; Shipping drops")
		TEXT(" -dpcvars, so there it is the only override. On Test stages the switch and -dpcvars, and on Shipping stages the")
		TEXT(" switch, come only from the page's own arguments, not from a link's ?args="),
		ECVF_Default);

	/** Whether passes forced writable continue each other: the pass merge lever (-WebGPUSubmit) and r.WebGPU.MergeForcedDepthPasses,
	 *  or -WebGPUMergeForcedDepthPasses=<bool> when given with a value it recognizes. The decision and what decided it are printed
	 *  as a console line (PrintConsoleLine, WebGPURenderBundles.h), at the first forced pass and again whenever they change.
	 *  Executor */
	bool MergeForcedDepthPasses()
	{
		static FString Ignored;   // a switch value it does not recognize
		static const TOptional<bool> CommandLine = []()
		{
			FString Value;
			if (!FParse::Value(FCommandLine::Get(), TEXT("WebGPUMergeForcedDepthPasses="), Value))
			{
				if (FParse::Param(FCommandLine::Get(), TEXT("WebGPUMergeForcedDepthPasses")))
				{
					Ignored = TEXT("(no value: use =0 or =1)");
				}
				return TOptional<bool>();
			}
			const bool bOn = Value == TEXT("1") || Value == TEXT("true") || Value == TEXT("on") || Value == TEXT("yes");
			const bool bOff = Value == TEXT("0") || Value == TEXT("false") || Value == TEXT("off") || Value == TEXT("no");
			if (!bOn && !bOff)
			{
				Ignored = Value.IsEmpty() ? FString(TEXT("(empty)")) : Value;
				return TOptional<bool>();
			}
			return TOptional<bool>(bOn);
		}();
		const bool bLever = SubmitLevers().bMergePasses;
		const bool bMerge = bLever && (CommandLine.IsSet() ? CommandLine.GetValue() : CVarMergeForcedDepthPasses.GetValueOnAnyThread() != 0);
		const TCHAR* Source = !bLever ? TEXT("-WebGPUSubmit without merge") : CommandLine.IsSet() ? TEXT("-WebGPUMergeForcedDepthPasses") : TEXT("r.WebGPU.MergeForcedDepthPasses");
		static int8 Printed = -1;   // the decision last printed
		if (Printed != int8(bMerge))
		{
			Printed = int8(bMerge);
			const FString Line = FString::Printf(TEXT("WebGPU forced depth pass merge: %ls (%ls)%ls"), bMerge ? TEXT("on") : TEXT("off"), Source,
				Ignored.IsEmpty() ? TEXT("") : *FString::Printf(TEXT("; -WebGPUMergeForcedDepthPasses %ls ignored: not 0/1, true/false, on/off or yes/no"), *Ignored));
			UE::WebGPU::PrintConsoleLine(Line);
		}
		return bMerge;
	}

	// A render pass begins at its first draw. One that ends without a draw only clears (UE's clear passes,
	// RDG's first use of a target): its clears wait for the next pass that loads the same view and become that pass's load op,
	// and what no pass takes is cleared before the next drawing pass or any other command. Each pass is a usage scope Dawn
	// validates, and the SM5 frame has many clear-only passes.
	struct FLazyPass
	{
		bool bActive = false;
		TArray<WGPURenderPassColorAttachment, TInlineAllocator<8>> Colors;
		WGPURenderPassDepthStencilAttachment Depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		bool bDepth = false;
		bool bDepthHasStencil = false;
		FString Name;
		FString TimingName;   // the GPU-time label: Name, or the attachments where the build passes no name (RHIBeginRenderPass)
		TArray<TRefCountPtr<FRHIResource>, TInlineAllocator<9>> Textures;   // the views stay valid until the pass is encoded
		// the depth target the pass writes (held in Textures), the open pass's S.PassDepthWritten once it begins
		FRHITexture* DepthWritten = nullptr;
		FRHITexture* StencilWritten = nullptr;   // S.PassStencilWritten, the same way
	};
	FLazyPass GLazyPass;

	// A command that cannot run inside a render pass (a copy, a UAV clear, a buffer upload that cannot take a fresh handle:
	// WebGPURenameForUploadInPass, WebGPUResources.cpp) ends the open pass even when it comes between two draws of one RHI
	// render pass. WebGPU cannot reopen an ended pass, so the next draw of the same RHI pass begins a new one
	// on the same attachments, loading what the first one stored. Without this such draws found no pass and were dropped (the
	// volumetric cloud tracing and cloud shadow passes drew nothing, and their render target composed as opaque black).
	struct FResumePass
	{
		bool bValid = false;   // set when a pass begins, cleared when another RHI render pass replaces it
		bool bInRhiPass = false;   // between RHIBeginRenderPass and RHIEndRenderPass (a merged pass continues the same one)
		TArray<WGPURenderPassColorAttachment, TInlineAllocator<8>> Colors;
		WGPURenderPassDepthStencilAttachment Depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		bool bDepth = false;
		bool bDepthHasStencil = false;
		FString Name;
		FString TimingName;
		FRHITexture* DepthWritten = nullptr;
		FRHITexture* StencilWritten = nullptr;
	};
	FResumePass GResumePass;

	// A resumed segment loads what the segment before it stored, so a segment that may be resumed must not discard an
	// attachment whose contents still matter: the samples of an MSAA colour target that resolves (WebGPU reads a discarded
	// attachment back as zeros, so the final resolve would lose everything drawn before the end), or a written depth/stencil
	// target the later draws test against. WebGPU fixes the store op when a pass begins, so it is chosen then: a segment that
	// a command begins only to end it at once, and every resumed segment, store; a pass that draws first stores only once it
	// has been seen ended after draws (WEBGPU_RESUME_DISCARD, logged once per pass), so the common case keeps its discards.
	enum class EPassSegmentBegin : uint8 { Draw, EndingCommand, Resume };
	EPassSegmentBegin GNextSegmentBegin = EPassSegmentBegin::Draw;
	int32 GSegmentDraws = 0;   // draws in the open segment
	bool GSegmentDiscards = false;   // the open segment discards contents a resumed segment would load
	TSet<FString> GPassesEndedAfterDraws;   // passes (by name) seen ended mid-pass after draws while discarding

	// A render pass into every slice of a volume texture (a 3D render target bound without a slice). WebGPU has no layer
	// output, and a colour attachment of a 3D view writes one depth slice, so each non-indexed draw in the pass runs once per
	// depth slice, in a pass of its own whose volume attachments target that slice. The draw's instance index carries the
	// slice plus one in its upper 16 bits; the volume vertex shader (WriteToSliceMainVS) keeps only that slice's instance.
	// Clears of the volume run when the pass begins, so every slice pass loads.
	// A 2D texture array bound without a slice on the desktop tier (bLayersOnDemand) clears every layer the same way, but
	// otherwise runs as an ordinary pass on layer 0: only a non-indexed draw of the volume vertex shader runs once per
	// layer (each layer through a 2D view of it), and the pass then goes back to layer 0. Other draws, indexed and indirect
	// draws, queries and resumed passes keep layer 0, as on an RHI without a layer output.
	struct FVolumePass
	{
		bool bActive = false;
		bool bLayersOnDemand = false;
		uint32 NumSlices = 0;   // slices of the volume attachments at their mip (the smallest)
		TArray<WGPURenderPassColorAttachment, TInlineAllocator<8>> Colors;
		TArray<int32, TInlineAllocator<8>> VolumeColors;   // indices in Colors of the attachments that take the slice
		// per entry of VolumeColors: a 2D array's view of each layer; empty for a 3D target (its slice is the depthSlice)
		TArray<TArray<WGPUTextureView, TInlineAllocator<8>>, TInlineAllocator<8>> LayerViews;
		WGPURenderPassDepthStencilAttachment Depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		bool bDepth = false;
		bool bDepthHasStencil = false;
		FRHITexture* DepthWritten = nullptr;
		FRHITexture* StencilWritten = nullptr;
		FString Name;
		FString TimingName;
	};
	FVolumePass GVolumePass;

	// -WebGPUTraceFrame's lines name the RDG event path (the RHI breadcrumbs) they run under
	TArray<FString> GBreadcrumbs;   // executor

	FString BreadcrumbPath()
	{
		return GBreadcrumbs.Num() ? FString::Join(GBreadcrumbs, TEXT("/")) : FString(TEXT("-"));
	}

	/** A draw-less pass's clears, as that pass's attachments; one a later pass takes leaves the group */
	struct FPendingClears
	{
		TArray<WGPURenderPassColorAttachment, TInlineAllocator<8>> Colors;
		WGPURenderPassDepthStencilAttachment Depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		bool bClearDepth = false;
		bool bClearStencil = false;
	};
	TArray<FPendingClears> GPendingClears;

	void EndOpenPass();

	void EndPassIfHeld()
	{
		if (GPassEndPending)
		{
			EndPassIfOpen();
		}
	}

	// Consecutive dispatches share one compute pass (each dispatch is still its own usage scope); any other
	// command ends it, since every encoder user calls EndPassIfOpen first
	WGPUComputePassEncoder GComputePass = nullptr;

	void EndComputePass()
	{
		if (GComputePass)
		{
			wgpuComputePassEncoderEnd(GComputePass);
			wgpuComputePassEncoderRelease(GComputePass);
			GComputePass = nullptr;
		}
	}

	/** what a dispatch ends: the render pass and the pending clears, not an open compute pass */
	void EndRenderWork()
	{
		if (GLazyPass.bActive)
		{
			GNextSegmentBegin = EPassSegmentBegin::EndingCommand;
			BeginLazyPass();   // a command that runs outside a pass ends it (UE ends its passes first; kept for safety)
		}
		else if (Exec().Pass && GResumePass.bValid && GResumePass.bInRhiPass && GSegmentDraws > 0 && GSegmentDiscards)
		{
			// ended between draws of one RHI pass while it discards contents its next segment loads: this instance loses them
			// (the next segment reads zeros); later instances of the pass store them (BeginLazyPass)
			bool bAlreadyKnown = false;
			GPassesEndedAfterDraws.Add(GResumePass.Name, &bAlreadyKnown);
			UE_CLOG(!bAlreadyKnown, LogWebGPU, Warning, TEXT("WEBGPU_RESUME_DISCARD: render pass '%s' was ended after %d draws while it discards an MSAA, depth or stencil attachment; from now on it stores them so its resumed segments load them"),
				*GResumePass.Name, GSegmentDraws);
		}
		EndOpenPass();
		EmitPendingClears();
	}

	void EndPassIfOpen()
	{
		EndComputePass();
		EndRenderWork();
	}

	void EndOpenPass()
	{
		FExecState& S = Exec();
		GPassEndPending = false;
		if (S.Pass)
		{
			BundlePassEnding();   // the open segment is encoded before the pass ends
			OnRenderPassEnded();   // occlusion
			FSubmitStats::EndScope();   // The render pass's usage scope
			FSubmitStats::EndIndirectPass();
			wgpuRenderPassEncoderEnd(S.Pass);
			wgpuRenderPassEncoderRelease(S.Pass);
			S.Pass = nullptr;
			S.BoundPipeline = nullptr;
			// a stage memo built under this pass's depth stand-ins must not outlive it
			if (S.PassDepthWritten || S.PassStencilWritten) { BumpBindings(); }
			S.PassDepthWritten = nullptr;
			S.PassStencilWritten = nullptr;
			RecordWindowDumps(S.Encoder);   // A traced draw's windows as its pass left them (-WebGPUTraceDump)
			OnRenderPassClosed(S.Encoder);   // the timestamps of the engine's queries ended inside the pass
		}
	}

	bool InsideRenderPass()
	{
		// a pass ended by the engine but held open for merging (GPassEndPending) is not the engine's open pass
		return GLazyPass.bActive || (Exec().Pass && !GPassEndPending);
	}

	EUploadPassState UploadPassState()
	{
		if (Exec().Pass && !GPassEndPending)
		{
			return EUploadPassState::Open;
		}
		return GLazyPass.bActive ? EUploadPassState::NotBegun : EUploadPassState::None;
	}

	FWebGPUTexture* AsTexture(FRHIResource* Resource)
	{
		if (!Resource)
		{
			return nullptr;
		}
		switch (Resource->GetType())
		{
		case RRT_Texture: // the 2D/2DArray/3D/Cube types are deprecated and unused: every texture is RRT_Texture
			return static_cast<FWebGPUTexture*>(static_cast<FRHITexture*>(Resource)->GetTextureBaseRHI());
		case RRT_TextureReference: // the executor's view; every reference is an FWebGPUTextureReference (RHICreateTextureReference)
			return AsTexture(static_cast<FWebGPUTextureReference*>(Resource)->ExecutorTexture.GetReference());
		default:
			return nullptr;
		}
	}

	/** -WebGPUTraceFrame=N: logs the passes, draws, dispatches and their bindings of render frames N and N+1 (debugging) */
	bool Tracing()
	{
		// Several windows, comma-separated (-WebGPUTraceFrame=2000,3300: a steady frame and a collapse frame in one run)
		static const TArray<int32> TraceFrames = []()
		{
			TArray<int32> Frames;
			FString List;
			if (FParse::Value(FCommandLine::Get(), TEXT("WebGPUTraceFrame="), List, false))
			{
				TArray<FString> Parts;
				List.ParseIntoArray(Parts, TEXT(","));
				for (const FString& Part : Parts) { Frames.Add(FCString::Atoi(*Part)); }
			}
			return Frames;
		}();
		// A window of render-thread frames: the executor runs up to a few frames behind, so a two-frame window traced few
		// of the draws it named
		for (int32 TraceFrame : TraceFrames)
		{
			if (TraceFrame >= 0 && int32(GFrameNumberRenderThread) >= TraceFrame && int32(GFrameNumberRenderThread) <= TraceFrame + 4)
			{
				return true;
			}
		}
		return false;
	}

	FString TraceName(FRHIResource* Resource)
	{
		if (!Resource)
		{
			return TEXT("<none>");
		}
		if (Resource->GetType() == RRT_ShaderResourceView)
		{
			FRHIShaderResourceView* View = static_cast<FRHIShaderResourceView*>(Resource);
			return View->IsBuffer() ? FString::Printf(TEXT("srv-buffer(%s)"), *View->GetBuffer()->GetName().ToString())
				: FString::Printf(TEXT("srv(%s)"), *View->GetTexture()->GetName().ToString());
		}
		if (FRHITexture* Texture = Resource->GetType() >= RRT_Texture && Resource->GetType() <= RRT_TextureReference ? static_cast<FRHITexture*>(Resource) : nullptr)
		{
			if (Resource->GetType() == RRT_TextureReference)
			{
				FWebGPUTexture* Web = AsTexture(Resource);
				FRHITexture* Referenced = Web;
				return FString::Printf(TEXT("ref -> %s (%s, %d mips, %dx%d)"), Referenced ? *Referenced->GetName().ToString() : TEXT("null"),
					Referenced ? GPixelFormats[Referenced->GetDesc().Format].Name : TEXT("-"), Referenced ? int32(Referenced->GetDesc().NumMips) : 0,
					Referenced ? Referenced->GetDesc().Extent.X : 0, Referenced ? Referenced->GetDesc().Extent.Y : 0) + (Web && !Web->Texture && !Web->bIsBackBuffer ? TEXT(" NO GPU TEXTURE") : TEXT(""));
			}
			return Texture->GetName().ToString();
		}
		return FString::Printf(TEXT("type %d"), int32(Resource->GetType()));
	}

	WGPUTextureViewDimension ViewDimension(EWebGPUTextureDim Dim)
	{
		switch (Dim)
		{
		case EWebGPUTextureDim::D1: return WGPUTextureViewDimension_1D;
		case EWebGPUTextureDim::D2Array: return WGPUTextureViewDimension_2DArray;
		case EWebGPUTextureDim::Cube: return WGPUTextureViewDimension_Cube;
		case EWebGPUTextureDim::CubeArray: return WGPUTextureViewDimension_CubeArray;
		case EWebGPUTextureDim::D3: return WGPUTextureViewDimension_3D;
		default: return WGPUTextureViewDimension_2D;
		}
	}
}

using namespace UE::WebGPU;

namespace
{
	uint32 VertexCount(EPrimitiveType Type, uint32 NumPrimitives)
	{
		switch (Type)
		{
		case PT_TriangleStrip: return NumPrimitives + 2;
		case PT_LineList: return NumPrimitives * 2;
		case PT_PointList: return NumPrimitives;
		default: return NumPrimitives * 3;
		}
	}

	/**
	 * What the open render pass has bound, so sets that change nothing are skipped (-WebGPUSubmit state). WebGPU keeps
	 * vertex buffers, the index buffer and bind groups across setPipeline; a new pass starts with nothing bound.
	 */
	struct FBoundState
	{
		WGPUBindGroup Groups[2] = {};
		bool bGroupCacheable[2] = { true, true };   // the group outlives the submission (render bundles, WebGPURenderBundles.h)
		TArray<uint32, TInlineAllocator<8>> Offsets[2];
		struct FVertex { WGPUBuffer Buffer = nullptr; uint64 Offset = 0; } Vertex[MaxStreams + 1];
		WGPUBuffer Index = nullptr;
		WGPUIndexFormat IndexFormat = WGPUIndexFormat_Undefined;
		uint64 IndexOffset = 0;

		void Reset() { *this = FBoundState(); }
	};
	FBoundState GBound;
}

void UE::WebGPU::ResetPassBindingState()
{
	GBound.Reset();
	Exec().BoundPipeline = nullptr;
}

void UE::WebGPU::GetPassBindingState(FPassBindingState& Out)
{
	Out.Pipeline = Exec().BoundPipeline;
	for (int32 Index = 0; Index < 2; ++Index)
	{
		Out.Groups[Index] = GBound.Groups[Index];
		Out.bGroupCacheable[Index] = GBound.bGroupCacheable[Index];
		Out.Offsets[Index] = GBound.Offsets[Index];
	}
	for (int32 Slot = 0; Slot < MaxStreams + 1; ++Slot)
	{
		Out.Vertex[Slot] = { GBound.Vertex[Slot].Buffer, GBound.Vertex[Slot].Offset };
	}
	Out.Index = GBound.Index;
	Out.IndexFormat = GBound.IndexFormat;
	Out.IndexOffset = GBound.IndexOffset;
}

namespace
{
	// The executor's releases go over in batches (one queue node and one array per batch, not a node per reference:
	// with emmalloc each allocation costs, batch 6)
	using FReleaseBatch = TArray<TRefCountPtr<FRHIResource>>;
	TQueue<FReleaseBatch*, EQueueMode::Mpsc> GDeferredReleases;
	FReleaseBatch GPendingReleases;   // executor
#if !UE_BUILD_SHIPPING
	std::atomic<int32> GDeferredReleasesQueued{0};   // references in GDeferredReleases (WebGPUHello T18)
#endif

	void FlushDeferredReleases()
	{
		if (GPendingReleases.Num())
		{
			FReleaseBatch* Batch = new FReleaseBatch(MoveTemp(GPendingReleases));
#if !UE_BUILD_SHIPPING
			GDeferredReleasesQueued.fetch_add(Batch->Num());
#endif
			GDeferredReleases.Enqueue(Batch);
			GPendingReleases.Reset(1024);
		}
	}
}

void UE::WebGPU::DeferReleaseResource(TRefCountPtr<FRHIResource>&& Resource)
{
	// executor only (closures and the callbacks, which run there: WebGPUExecutorCallbackMode); the list has no lock
	checkf(GWebGPUExecutor.IsExecutorThread(), TEXT("DeferReleaseResource called off the executor thread"));
	if (GPendingReleases.Max() == 0)
	{
		GPendingReleases.Reserve(1024);
	}
	GPendingReleases.Add(MoveTemp(Resource));
	if (GPendingReleases.Num() >= 4096)
	{
		FlushDeferredReleases();
	}
}

namespace
{
	uint64 GSubmitSerial = 0;
}

uint64 UE::WebGPU::SubmitSerial()
{
	return GSubmitSerial;
}

void UE::WebGPU::ReleaseDeferred()
{
	// The context's calls are serialized (one translate at a time): one consumer. Called at render-pass boundaries and at the
	// end of every translate chain (RHIFinalizeContexts), so a stream without render passes drains too. A batch holds only
	// references the executor gave up (DeferRelease clears its own; FlushDeferredReleases moves the batch out), so dropping
	// them here never takes a reference executor work still uses
	FReleaseBatch* Batch = nullptr;
	while (GDeferredReleases.Dequeue(Batch))
	{
#if !UE_BUILD_SHIPPING
		GDeferredReleasesQueued.fetch_sub(Batch->Num());
#endif
		delete Batch;
	}
}

#if !UE_BUILD_SHIPPING
int32 UE::WebGPU::WebGPUTestDeferredReleasesQueued()
{
	return GDeferredReleasesQueued.load();
}
#endif

void UE::WebGPU::ForgetBoundHandle(const void* Handle)
{
	for (FBoundState::FVertex& Vertex : GBound.Vertex)
	{
		if (Vertex.Buffer == Handle) { Vertex = FBoundState::FVertex(); }
	}
	if (GBound.Index == Handle) { GBound.Index = nullptr; }
}

namespace
{

	/** bCacheable: the group comes from the bind-group cache and outlives the submission (a render bundle may keep it) */
	void SetRenderBindGroup(uint32 GroupIndex, WGPUBindGroup BindGroup, const TArray<uint32, TInlineAllocator<8>>& Offsets, bool bCacheable)
	{
		if (SubmitLevers().bStateFilter && GBound.Groups[GroupIndex] == BindGroup && GBound.Offsets[GroupIndex] == Offsets)
		{
			FSubmitStats::Add(EStat::BindGroupSetsSkipped);
			return;
		}
		PassSetBindGroup(GroupIndex, BindGroup, Offsets.Num(), Offsets.GetData(), bCacheable);
		FSubmitStats::Add(EStat::BindGroupSets);
		GBound.Groups[GroupIndex] = BindGroup;
		GBound.bGroupCacheable[GroupIndex] = bCacheable;
		GBound.Offsets[GroupIndex] = Offsets;
	}

	/** The buffers and views a group binds, for the per-submission distinct-resource count */
	void NoteGroupResources(const FStageGroup& Group)
	{
		if (!FSubmitStats::Enabled())
		{
			return;
		}
		for (const WGPUBindGroupEntry& Entry : Group.Entries)
		{
			FSubmitStats::NoteResource(Entry.buffer);
			FSubmitStats::NoteResource(Entry.textureView);
		}
	}

	void SetVertexBuffer(int32 Slot, WGPUBuffer Buffer, uint64 Offset, uint64 Size)
	{
		FSubmitStats::NoteResource(Buffer);
		if (SubmitLevers().bStateFilter && Size == WGPU_WHOLE_SIZE && GBound.Vertex[Slot].Buffer == Buffer && GBound.Vertex[Slot].Offset == Offset)
		{
			FSubmitStats::Add(EStat::VertexBufferSetsSkipped);
			return;
		}
		PassSetVertexBuffer(Slot, Buffer, Offset, Size);
		FSubmitStats::Add(EStat::VertexBufferSets);
		GBound.Vertex[Slot] = { Size == WGPU_WHOLE_SIZE ? Buffer : nullptr, Offset };
	}

	void SetIndexBuffer(FWebGPUBuffer* Buffer)
	{
		const WGPUIndexFormat Format = Buffer->GetStride() == 2 ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32;
		FSubmitStats::NoteResource(Buffer->Buffer);
		if (SubmitLevers().bStateFilter && GBound.Index == Buffer->Buffer && GBound.IndexFormat == Format && GBound.IndexOffset == Buffer->ArenaOffset)
		{
			FSubmitStats::Add(EStat::IndexBufferSetsSkipped);
			return;
		}
		PassSetIndexBuffer(Buffer->Buffer, Format, Buffer->ArenaOffset, WGPU_WHOLE_SIZE);
		FSubmitStats::Add(EStat::IndexBufferSets);
		GBound.Index = Buffer->Buffer;
		GBound.IndexFormat = Format;
		GBound.IndexOffset = Buffer->ArenaOffset;
	}

	/**
	 * A draw dropped for good, not just while its
	 * pipeline compiles, logs WEBGPU_DRAW_DROPPED once per reason and shader pair, naming both shaders by name and hash (the
	 * hash finds them in the cook's shader list and in E3's stub lists)
	 */
	void NoteDroppedDraw(const TCHAR* Reason, const FGraphicsPipelineStateInitializer& Init)
	{
		auto Name = [](const FRHIShader* Shader) { return Shader ? FString::Printf(TEXT("%s %s"), Shader->GetShaderName(), *Shader->GetHash().ToString().Left(16)) : FString(TEXT("-")); };
		const FRHIShader* VS = Init.BoundShaderState.VertexShaderRHI;
		const FRHIShader* PS = Init.BoundShaderState.PixelShaderRHI;
		static TSet<uint32> Logged;
		const uint32 Key = HashCombineFast(HashCombineFast(FCrc::StrCrc32(Reason), VS ? GetTypeHash(VS->GetHash()) : 0u), PS ? GetTypeHash(PS->GetHash()) : 0u);
		if (!Logged.Contains(Key))
		{
			Logged.Add(Key);
			UE_LOGF(LogWebGPU, Warning, "WEBGPU_DRAW_DROPPED %ls: VS %ls, PS %ls (logged once; every draw with these shaders is skipped)", Reason, *Name(VS), *Name(PS));
		}
	}

	/**
	 * Whether a render bundle's draws test and write the stencil with the pass's stencil reference, as WebGPU specifies. Firefox's
	 * wgpu (Firefox 159 on D3D12) gives them the reference the pass last applied for a pipeline set on the pass itself: a reference
	 * set while no stencil pipeline is bound (after executeBundles, which leaves nothing bound) never reaches the bundle's
	 * pipelines. The mobile deferred base pass then wrote its static meshes' stencil bits with a stale reference, the lighting
	 * passes' stencil tests skipped them, and the level drew black (UE-411536). The engine runs on a Worker, whose
	 * WorkerNavigator has userAgent too
	 */
	bool BundlesKeepStencilReference()
	{
#if PLATFORM_WASM
		static const bool bKeep = EM_ASM_INT({
			var Agent = (typeof navigator !== "undefined" && navigator.userAgent) ? navigator.userAgent : "";
			return Agent.indexOf("Firefox") < 0 ? 1 : 0;
		}) != 0;
		return bKeep;
#else
		return true;
#endif
	}

	/** Executor: the draw's depth-stencil state tests or writes the stencil of the pass's depth target */
	bool DrawUsesStencil()
	{
		const FExecState& S = Exec();
		if (!S.GraphicsInit.DepthStencilState
			|| (S.DepthFormat != WGPUTextureFormat_Depth24PlusStencil8 && S.DepthFormat != WGPUTextureFormat_Depth32FloatStencil8))
		{
			return false;
		}
		const FDepthStencilStateInitializerRHI& D = static_cast<FWebGPUDepthStencilState*>(S.GraphicsInit.DepthStencilState)->Initializer;
		return D.bEnableFrontFaceStencil || D.bEnableBackFaceStencil;
	}

	/** Executor: where bundles do not keep the pass's stencil reference, a draw that uses the stencil goes straight into the
	 *  pass (its pipeline is set on the pass, which applies the reference) and the segment before it is encoded first */
	struct FStencilDrawScope
	{
		TOptional<FBundleDirectScope> Direct;
		FStencilDrawScope()
		{
			if (!BundlesKeepStencilReference() && DrawUsesStencil())   // before PrepareDraw, which may begin a lazy pass
			{
				Direct.Emplace();
			}
		}
	};

	/** Executor: sets the pipeline and bind groups for a draw; false when something is missing. an indexed
	 *  draw passes its index buffer, whose format a strip pipeline needs */
	bool PrepareDraw(bool bIndirect = false, FRHIBuffer* IndexBuffer = nullptr)
	{
		FExecState& S = Exec();
		if (GLazyPass.bActive)
		{
			BeginLazyPass();
		}
		else if (!S.Pass)
		{
			ResumeEndedPass();
		}
		if (!S.Pass || !S.bHasGraphicsInit)
		{
			static bool bLogged = false;
			UE_CLOG(!bLogged && !S.Pass, LogWebGPU, Warning, TEXT("WEBGPU_DRAW_DROPPED: a draw outside any render pass (logged once)"));
			bLogged |= !S.Pass;
			return false;
		}
		BundleDrawBegin();   // render bundles: the draw's stencil reference and blend constant
		++GSegmentDraws;
		const FGraphicsPipelineStateInitializer& Init = S.GraphicsInit;
		FWebGPUShaderData* VS = WebGPUGetShaderData(Init.BoundShaderState.VertexShaderRHI);
		FWebGPUShaderData* PS = WebGPUGetShaderData(Init.BoundShaderState.PixelShaderRHI);
		if (Tracing())
		{
			// The RHI shaders' names and hashes too (the entry points are all "Main"; the hash finds a material's
			// shader in the cook's shader list)
			auto Name = [](const FRHIShader* Shader) { return Shader ? FString::Printf(TEXT("%s %s"), Shader->GetShaderName(), *Shader->GetHash().ToString().Left(16)) : FString(TEXT("-")); };
			UE_LOGF(LogWebGPU, Display, "TRACE   draw%ls VS %hs (%ls) PS %hs (%ls) @ %ls", bIndirect ? TEXT(" indirect") : TEXT(""),
				VS ? *VS->EntryPoint : "-", *Name(Init.BoundShaderState.VertexShaderRHI), PS ? *PS->EntryPoint : "-",
				*Name(Init.BoundShaderState.PixelShaderRHI), *BreadcrumbPath());
			TraceDrawBegin();
		}
		if (!VS || !VS->ModuleNow())
		{
			NoteDroppedDraw(!VS ? TEXT("no vertex shader data") : TEXT("vertex shader has no WGSL module"), Init);
			return false;
		}
		if (Init.BoundShaderState.PixelShaderRHI && (!PS || !PS->ModuleNow()))
		{
			NoteDroppedDraw(!PS ? TEXT("no pixel shader data") : TEXT("pixel shader has no WGSL module"), Init);   // logged only; the draw goes on as before
		}
		FStageGroup Groups[2];
		WGPUBindGroup Memoized[2] = {};
		bool bBuilt[2] = { true, true };
		{
			FScopedStatMicros Timed(EStat::GroupMicros);
			FWebGPUShaderData* StageShaders[2] = { VS, PS };
			const WGPUShaderStage Visibility[2] = { WGPUShaderStage_Vertex, WGPUShaderStage_Fragment };
			for (int32 Stage = 0; Stage < 2; ++Stage)
			{
				// The last draw's group when nothing it read has changed
				if (StageShaders[Stage] && TryStageMemo(StageShaders[Stage], Stage, Groups[Stage], Memoized[Stage]))
				{
					bBuilt[Stage] = false;
					static const bool bCheck = FParse::Param(FCommandLine::Get(), TEXT("WebGPUStageCheck"));
					if (bCheck)
					{
						FStageGroup Check;
						BuildStageGroup(StageShaders[Stage], Stage, Visibility[Stage], Check);
						bool bSame = Check.Signature == Groups[Stage].Signature && Check.Entries.Num() == Groups[Stage].Entries.Num() && Check.Dynamic.Num() == Groups[Stage].Dynamic.Num();
						for (int32 Index = 0; bSame && Index < Check.Dynamic.Num(); ++Index)
						{
							bSame = Check.Dynamic[Index].Key == Groups[Stage].Dynamic[Index].Key;   // offsets: the globals took a new ring slot
						}
						for (int32 Index = 0; bSame && Index < Check.Entries.Num(); ++Index)
						{
							const WGPUBindGroupEntry& X = Check.Entries[Index];
							const WGPUBindGroupEntry& Y = Groups[Stage].Entries[Index];
							bSame = X.binding == Y.binding && X.buffer == Y.buffer && X.offset == Y.offset && X.size == Y.size && X.sampler == Y.sampler && X.textureView == Y.textureView;
						}
						static int32 Logged = 0;
						if (!bSame && Logged++ < 20)
						{
							UE_LOGF(LogWebGPU, Warning, "WEBGPU_STAGECHECK mismatch stage %d shader %hs (memo signature %08x entries %d dynamic %d, built %08x / %d / %d)", Stage,
								*StageShaders[Stage]->EntryPoint, Groups[Stage].Signature, Groups[Stage].Entries.Num(), Groups[Stage].Dynamic.Num(), Check.Signature, Check.Entries.Num(), Check.Dynamic.Num());
						}
					}
				}
				else
				{
					BuildStageGroup(StageShaders[Stage], Stage, Visibility[Stage], Groups[Stage]);
					if (Groups[Stage].bOverLimit)
					{
						return false;
					}
				}
			}
		}
		if (FSubmitStats::Enabled())
		{
			// How often a stage's group equals the last draw's for the same shader
			static FWebGPUShaderData* LastShader[2] = {};
			static FStageGroup LastGroup[2];
			FWebGPUShaderData* Shaders[2] = { VS, PS };
			for (int32 Stage = 0; Stage < 2; ++Stage)
			{
				if (!Shaders[Stage])
				{
					continue;
				}
				FSubmitStats::Add(EStat::StageBuilt);
				const FStageGroup& A = Groups[Stage];
				const FStageGroup& B = LastGroup[Stage];
				bool bEntries = LastShader[Stage] == Shaders[Stage] && A.Signature == B.Signature && A.Entries.Num() == B.Entries.Num();
				for (int32 Index = 0; bEntries && Index < A.Entries.Num(); ++Index)
				{
					const WGPUBindGroupEntry& X = A.Entries[Index];
					const WGPUBindGroupEntry& Y = B.Entries[Index];
					bEntries = X.binding == Y.binding && X.buffer == Y.buffer && X.offset == Y.offset && X.size == Y.size && X.sampler == Y.sampler && X.textureView == Y.textureView;
				}
				if (bEntries)
				{
					FSubmitStats::Add(A.Dynamic == B.Dynamic ? EStat::StageSame : EStat::StageSameButOffsets);
				}
				LastShader[Stage] = Shaders[Stage];
				LastGroup[Stage] = A;
			}
		}
		if (Tracing())
		{
			TraceDrawEnd(VS ? *VS->EntryPoint : "-", PS ? *PS->EntryPoint : "-");
		}
		const WGPUIndexFormat StripIndexFormat = IndexBuffer ? (IndexBuffer->GetStride() == 2 ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32) : WGPUIndexFormat_Undefined;
		FCachedPipeline* Cached = FindOrCreateRenderPipeline(Init, VS, PS, Groups, StripIndexFormat);

		if (Cached->bPending || !Cached->Render || Cached->bFailed)
		{
			if (!Cached->bPending)
			{
				NoteDroppedDraw(Cached->bFailed ? TEXT("render pipeline failed validation") : TEXT("render pipeline creation failed"), Init);
			}
			FSubmitStats::Add(EStat::DrawsSkipped);
			if (Cached->bPending)
			{
				GDrawsSkippedPending.fetch_add(1);
				if (!Cached->bWanted)
				{
					Cached->bWanted = true;
					GWantedRenderPipelines.fetch_add(1);
				}
			}
			return false;   // Still compiling (r.WebGPU.AsyncPipelines): skip the draw, create no bind groups
		}

		if (S.BoundPipeline != Cached->Render)
		{
			PassSetPipeline(Cached->Render);
			if (!BundlePassRecording())   // a recording pass applies them in BundleDrawBegin, only when they change
			{
				wgpuRenderPassEncoderSetStencilReference(S.Pass, S.StencilRef);
				const WGPUColor Constant = { S.BlendFactor.R, S.BlendFactor.G, S.BlendFactor.B, S.BlendFactor.A };
				wgpuRenderPassEncoderSetBlendConstant(S.Pass, &Constant);
			}
			S.BoundPipeline = Cached->Render;
			FSubmitStats::Add(EStat::PipelineSets);
		}
		TArray<uint32, TInlineAllocator<8>> Offsets;
		for (int32 GroupIndex = 0; GroupIndex < 2; ++GroupIndex)
		{
			NoteGroupResources(Groups[GroupIndex]);
			DynamicOffsets(Groups[GroupIndex], Offsets);
			WGPUBindGroup BindGroup = Memoized[GroupIndex];
			bool bGroupCached = false;
			if (bBuilt[GroupIndex])
			{
				BindGroup = MakeBindGroup(Groups[GroupIndex], &bGroupCached);
				if (bGroupCached)
				{
					RecordStageMemo(GroupIndex == 0 ? VS : PS, GroupIndex, Groups[GroupIndex], BindGroup);
				}
			}
			else
			{
				bGroupCached = IsBindGroupCached(BindGroup);
			}
			SetRenderBindGroup(GroupIndex, BindGroup, Offsets, bGroupCached);
		}

		int32 LastStream = -1;
		for (int32 Stream = 0; Stream < MaxStreams; ++Stream)
		{
			// Stream slots keep whatever an earlier draw set; binding a slot this pipeline does not read would add a vertex usage
			// of that buffer to the pass, and WebGPU rejects the pass when the same buffer is also written as storage in it
			if (S.Streams[Stream].Buffer && (Cached->UsedStreamMask & (1u << Stream)) != 0)
			{
				FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(S.Streams[Stream].Buffer.GetReference());
				SetVertexBuffer(Stream, Buffer->Buffer, S.Streams[Stream].Offset + Buffer->ArenaOffset, WGPU_WHOLE_SIZE);
				LastStream = Stream;
			}
		}
		if (Cached->bNeedsZeroStream)
		{
			if (!S.ZeroBuffer)
			{
				WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
				Desc.size = 64;
				Desc.usage = WGPUBufferUsage_Vertex;
				S.ZeroBuffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
			}
			// The zero stream sits right after the last declared stream
			int32 LastDeclared = -1;
			if (FWebGPUVertexDeclaration* Declaration = static_cast<FWebGPUVertexDeclaration*>(Init.BoundShaderState.VertexDeclarationRHI))
			{
				for (const FVertexElement& Element : Declaration->Elements)
				{
					for (const FWebGPUVertexInput& Input : VS->View.VertexInputs)
					{
						if (Input.Location == Element.AttributeIndex) { LastDeclared = FMath::Max<int32>(LastDeclared, Element.StreamIndex); }
					}
				}
			}
			SetVertexBuffer(LastDeclared + 1, S.ZeroBuffer, 0, 64);
		}
		(void)LastStream;
		return true;
	}

	/**
	 * OutPass: the dispatch's compute pass, begun after the stage's gathered arrays are copied in (copies run outside any pass),
	 * so a gathered dispatch never begins a pass only to end it empty. Set only when this returns true.
	 */
	bool PrepareDispatch(WGPUComputePassEncoder& OutPass, bool bIndirect = false)
	{
		FExecState& S = Exec();
		FWebGPUShaderData* CS = WebGPUGetShaderData(S.ComputeShader.GetReference());
		if (!CS || !CS->HasCode())
		{
			return false;
		}
		EndRenderWork();
		EnsureEncoder();
		FStageGroup Group;
		ON_SCOPE_EXIT
		{
			for (FWebGPUTypedWindow& Window : Group.TypedWindows)
			{
				WebGPUReleaseTypedWindow(Window);   // the bind group and the encoder keep it until the dispatch ran
			}
		};
		BuildStageGroup(CS, 2, WGPUShaderStage_Compute, Group);
		if (Group.bOverLimit)
		{
			return false;
		}
		if (Group.TypedWindows.Num())
		{
			// typed-view windows this dispatch reads, filled after the work already in the encoder (before the gather copies)
			EndComputePass();
			for (const FWebGPUTypedWindow& Window : Group.TypedWindows)
			{
				WebGPUFillTypedWindow(Window, S.Encoder);
			}
		}
		if (Group.GatherCopies.Num())
		{
			EndComputePass();
			for (const FStageGroup::FGatherCopy& Copy : Group.GatherCopies)
			{
				wgpuCommandEncoderCopyBufferToBuffer(S.Encoder, Copy.Source, Copy.SourceOffset, Copy.Destination, Copy.DestinationOffset, Copy.Size);
				FSubmitStats::Add(EStat::GatherBytes, Copy.Size);
			}
			FSubmitStats::Add(EStat::GatherCopies, Group.GatherCopies.Num());
		}
		WGPUComputePassEncoder Pass = ComputePassForDispatch();
		OutPass = Pass;
		if (Tracing())
		{
			UE_LOGF(LogWebGPU, Display, "TRACE   dispatch%ls CS %hs entries %d @ %ls", bIndirect ? TEXT(" indirect") : TEXT(""), *CS->EntryPoint, Group.Entries.Num(), *BreadcrumbPath());
		}
		FCachedPipeline* Cached = FindOrCreateComputePipeline(CS, Group);
		if (!Cached || !Cached->Compute || Cached->bFailed)
		{
			return false;   // a pipeline that failed validation (WebGPUPipelines.cpp MarkFailed): its dispatch is skipped
		}
		FSubmitStats::BeginScope();   // a dispatch is its own usage scope
		NoteGroupResources(Group);
		FSubmitStats::EndScope();
		wgpuComputePassEncoderSetPipeline(Pass, Cached->Compute);
		TArray<uint32, TInlineAllocator<8>> Offsets;
		DynamicOffsets(Group, Offsets);
		wgpuComputePassEncoderSetBindGroup(Pass, 0, MakeBindGroup(Group), Offsets.Num(), Offsets.GetData());
		FSubmitStats::Add(EStat::Dispatches);
		return true;
	}

	void ApplyViewportAndScissor()
	{
		FExecState& S = Exec();
		if (!S.Pass)
		{
			return;
		}
		BundleBreak();   // pass-level state: the open segment is encoded first
		if (S.bViewportSet)
		{
			const float X = FMath::Clamp(S.Viewport[0], 0.0f, float(S.PassWidth));
			const float Y = FMath::Clamp(S.Viewport[1], 0.0f, float(S.PassHeight));
			const float W = FMath::Clamp(S.Viewport[3] - S.Viewport[0], 0.0f, float(S.PassWidth) - X);
			const float H = FMath::Clamp(S.Viewport[4] - S.Viewport[1], 0.0f, float(S.PassHeight) - Y);
			wgpuRenderPassEncoderSetViewport(S.Pass, X, Y, W, H, FMath::Clamp(S.Viewport[2], 0.0f, 1.0f), FMath::Clamp(S.Viewport[5], 0.0f, 1.0f));
		}
		if (S.bScissor)
		{
			const uint32 X = FMath::Min(S.Scissor[0], S.PassWidth), Y = FMath::Min(S.Scissor[1], S.PassHeight);
			const uint32 W = FMath::Min(S.Scissor[2], S.PassWidth) - X, H = FMath::Min(S.Scissor[3], S.PassHeight) - Y;
			wgpuRenderPassEncoderSetScissorRect(S.Pass, X, Y, W, H);
		}
		else
		{
			wgpuRenderPassEncoderSetScissorRect(S.Pass, 0, 0, S.PassWidth, S.PassHeight);
		}
	}

	/** A pending clear of a view this pass attaches becomes its load op (or yields to its own clear) */
	void TakePendingClears(TArrayView<WGPURenderPassColorAttachment> Colors, WGPURenderPassDepthStencilAttachment* Depth, bool bHasStencil)
	{
		for (FPendingClears& Group : GPendingClears)
		{
			for (int32 Index = Group.Colors.Num() - 1; Index >= 0; --Index)
			{
				for (WGPURenderPassColorAttachment& Attachment : Colors)
				{
					// a volume's 3D view is the same for every slice: the depth slice tells the slices apart
					if (Attachment.view == Group.Colors[Index].view && Attachment.depthSlice == Group.Colors[Index].depthSlice)
					{
						if (Attachment.loadOp == WGPULoadOp_Load)
						{
							Attachment.loadOp = WGPULoadOp_Clear;
							Attachment.clearValue = Group.Colors[Index].clearValue;
						}
						FSubmitStats::Add(EStat::ClearsFolded);
						Group.Colors.RemoveAt(Index);
						break;
					}
				}
			}
			if (Depth && (Group.bClearDepth || Group.bClearStencil) && Depth->view == Group.Depth.view)
			{
				// a read-only aspect cannot clear: that clear stays pending and runs before this pass
				if (Group.bClearDepth && !Depth->depthReadOnly)
				{
					if (Depth->depthLoadOp == WGPULoadOp_Load)
					{
						Depth->depthLoadOp = WGPULoadOp_Clear;
						Depth->depthClearValue = Group.Depth.depthClearValue;
					}
					Group.bClearDepth = false;
					Group.Depth.depthReadOnly = true;
					Group.Depth.depthLoadOp = WGPULoadOp_Undefined;
					Group.Depth.depthStoreOp = WGPUStoreOp_Undefined;
					FSubmitStats::Add(EStat::ClearsFolded);
				}
				if (Group.bClearStencil && bHasStencil && !Depth->stencilReadOnly)
				{
					if (Depth->stencilLoadOp == WGPULoadOp_Load)
					{
						Depth->stencilLoadOp = WGPULoadOp_Clear;
						Depth->stencilClearValue = Group.Depth.stencilClearValue;
					}
					Group.bClearStencil = false;
					Group.Depth.stencilReadOnly = true;
					Group.Depth.stencilLoadOp = WGPULoadOp_Undefined;
					Group.Depth.stencilStoreOp = WGPUStoreOp_Undefined;
					FSubmitStats::Add(EStat::ClearsFolded);
				}
			}
		}
	}

	/** The clears no pass took, each group as one pass */
	void EmitPendingClears()
	{
		if (GPendingClears.Num() == 0)
		{
			return;
		}
		FExecState& S = Exec();
		EndComputePass();
		EnsureEncoder();
		for (const FPendingClears& Group : GPendingClears)
		{
			const bool bDepth = Group.bClearDepth || Group.bClearStencil;
			if (Group.Colors.Num() == 0 && !bDepth)
			{
				continue;
			}
			WGPURenderPassDescriptor PassDesc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
			PassDesc.colorAttachmentCount = Group.Colors.Num();
			PassDesc.colorAttachments = Group.Colors.GetData();
			PassDesc.depthStencilAttachment = bDepth ? &Group.Depth : nullptr;
			WGPURenderPassEncoder Pass = wgpuCommandEncoderBeginRenderPass(S.Encoder, &PassDesc);
			wgpuRenderPassEncoderEnd(Pass);
			wgpuRenderPassEncoderRelease(Pass);
			FSubmitStats::Add(EStat::Passes);
			FSubmitStats::Add(EStat::ClearPasses);
		}
		GPendingClears.Reset();
	}

	/** The pass's first draw (or a command that ends it) begins it, with the pending clears it takes */
	void BeginLazyPass()
	{
		FExecState& S = Exec();
		FLazyPass& Lazy = GLazyPass;
		Lazy.bActive = false;
		GResumePass.bValid = !GVolumePass.bActive;
		if (GResumePass.bValid)
		{
			FResumePass& Resume = GResumePass;
			Resume.Colors = Lazy.Colors;
			for (WGPURenderPassColorAttachment& Color : Resume.Colors)
			{
				Color.loadOp = WGPULoadOp_Load;
			}
			Resume.Depth = Lazy.Depth;
			if (Lazy.bDepth && !Resume.Depth.depthReadOnly)
			{
				Resume.Depth.depthLoadOp = WGPULoadOp_Load;
			}
			if (Lazy.bDepth && Lazy.bDepthHasStencil && !Resume.Depth.stencilReadOnly)
			{
				Resume.Depth.stencilLoadOp = WGPULoadOp_Load;
			}
			Resume.bDepth = Lazy.bDepth;
			Resume.bDepthHasStencil = Lazy.bDepthHasStencil;
			Resume.Name = Lazy.Name;
			Resume.TimingName = Lazy.TimingName;
			Resume.DepthWritten = Lazy.DepthWritten;
			Resume.StencilWritten = Lazy.StencilWritten;
		}
		const EPassSegmentBegin SegmentBegin = GNextSegmentBegin;
		GNextSegmentBegin = EPassSegmentBegin::Draw;
		GSegmentDraws = 0;
		GSegmentDiscards = false;
		if (GResumePass.bValid)
		{
			const bool bKeep = SegmentBegin != EPassSegmentBegin::Draw || GPassesEndedAfterDraws.Contains(Lazy.Name);
			for (WGPURenderPassColorAttachment& Color : Lazy.Colors)
			{
				if (Color.storeOp == WGPUStoreOp_Discard)
				{
					if (bKeep)
					{
						Color.storeOp = WGPUStoreOp_Store;   // the resolve target (if any) still resolves at every segment's end
					}
					else
					{
						GSegmentDiscards |= Color.resolveTarget != nullptr;   // a plain discarded target is not read after the pass
					}
				}
			}
			if (Lazy.bDepth && !Lazy.Depth.depthReadOnly && Lazy.Depth.depthStoreOp == WGPUStoreOp_Discard)
			{
				if (bKeep) { Lazy.Depth.depthStoreOp = WGPUStoreOp_Store; } else { GSegmentDiscards = true; }
			}
			if (Lazy.bDepth && Lazy.bDepthHasStencil && !Lazy.Depth.stencilReadOnly && Lazy.Depth.stencilStoreOp == WGPUStoreOp_Discard)
			{
				if (bKeep) { Lazy.Depth.stencilStoreOp = WGPUStoreOp_Store; } else { GSegmentDiscards = true; }
			}
		}
		// A pass forced writable takes no pending depth-stencil clear into its load op: the clear runs first, as its own pass,
		// so the copy made below holds the cleared contents
		const bool bForcedDepth = Lazy.DepthWritten && static_cast<FWebGPUTexture*>(Lazy.DepthWritten)->bForcedWritableDepth;
		TakePendingClears(Lazy.Colors, Lazy.bDepth && !bForcedDepth ? &Lazy.Depth : nullptr, Lazy.bDepthHasStencil);
		EmitPendingClears();
		EndComputePass();
		EnsureEncoder();
		// The copy of the depth target that this pass's draws sample is made before the pass, for both of its users: a pass
		// that writes one aspect where usage is tracked for the whole texture, and a target forced writable on any
		// implementation (WebGPUDepthAspectCopy.h)
		CopyDepthAspectForPass(Lazy.DepthWritten, Lazy.StencilWritten);
		WGPURenderPassDescriptor PassDesc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
		PassDesc.colorAttachmentCount = Lazy.Colors.Num();
		PassDesc.colorAttachments = Lazy.Colors.GetData();
		PassDesc.depthStencilAttachment = Lazy.bDepth ? &Lazy.Depth : nullptr;
		PassDesc.timestampWrites = NextPassTimestamps(*Lazy.TimingName);
		// The pass carries the frame's occlusion query set
		PassDesc.occlusionQuerySet = NextPassOcclusionSet();
		TracePassBegin(Lazy.Name);
		S.Pass = wgpuCommandEncoderBeginRenderPass(S.Encoder, &PassDesc);
		if (FSubmitStats::Enabled())
		{
			FSubmitStats::BeginScope();   // The render pass's usage scope, its attachments and every draw's bindings
			for (const WGPURenderPassColorAttachment& Color : Lazy.Colors) { FSubmitStats::NoteResource(Color.view); FSubmitStats::NoteResource(Color.resolveTarget); }
			if (Lazy.bDepth) { FSubmitStats::NoteResource(Lazy.Depth.view); }
		}
		GBound.Reset();
		FSubmitStats::Add(EStat::Passes);
		S.BoundPipeline = nullptr;
		// Eligible for render bundles when its attachments are those the pipelines are made for (a volume pass draws per
		// slice into passes of its own and stays direct); BundlePassBegan decides whether it records
		BundlePassBegan(RenderBundlesEnabled() && !GVolumePass.bActive && !GVolumePass.bLayersOnDemand && S.ColorFormats.Num() == Lazy.Colors.Num()
			&& Lazy.bDepth == (S.DepthFormat != WGPUTextureFormat_Undefined), Lazy.bDepth && Lazy.Depth.depthReadOnly, Lazy.bDepth && Lazy.Depth.stencilReadOnly, Lazy.Name);
		// Set once this pass is open; EndOpenPass, which ended the previous pass and the pending clears' passes
		// above, cleared it. The first draw's bind groups are built after this (PrepareDraw)
		if (S.PassDepthWritten != Lazy.DepthWritten || S.PassStencilWritten != Lazy.StencilWritten) { BumpBindings(); }   // R-2
		S.PassDepthWritten = Lazy.DepthWritten;
		S.PassStencilWritten = Lazy.StencilWritten;
		Lazy.DepthWritten = nullptr;
		Lazy.StencilWritten = nullptr;
		wgpuRenderPassEncoderSetViewport(S.Pass, 0, 0, float(S.PassWidth), float(S.PassHeight), 0.0f, 1.0f);
		ApplyViewportAndScissor();   // what was set between the pass's begin and its first draw
		for (TRefCountPtr<FRHIResource>& Texture : Lazy.Textures) { S.FrameResources.Add(MoveTemp(Texture)); }
		Lazy.Textures.Reset();
		Lazy.Colors.Reset();
	}

	/** A draw (or query) of an RHI render pass whose WebGPU pass a mid-pass command ended: a new pass on the same attachments */
	bool ResumeEndedPass()
	{
		FExecState& S = Exec();
		if (S.Pass || GLazyPass.bActive || !GResumePass.bValid || !GResumePass.bInRhiPass)
		{
			return false;
		}
		const FResumePass& Resume = GResumePass;
		FLazyPass& Lazy = GLazyPass;
		Lazy.Colors = Resume.Colors;
		Lazy.Depth = Resume.Depth;
		Lazy.bDepth = Resume.bDepth;
		Lazy.bDepthHasStencil = Resume.bDepthHasStencil;
		Lazy.Name = Resume.Name;
		Lazy.TimingName = Resume.TimingName;
		Lazy.DepthWritten = Resume.DepthWritten;
		Lazy.StencilWritten = Resume.StencilWritten;
		if (Tracing())
		{
			UE_LOGF(LogWebGPU, Display, "TRACE pass resumed after a command that ended it (%ls)", *Resume.Name);
		}
		GNextSegmentBegin = EPassSegmentBegin::Resume;
		BeginLazyPass();
		return S.Pass != nullptr;
	}

	/** Lazy clear: a pass ended without a draw: its clears wait; a load, or a clear it discards, does nothing */
	void EndLazyPassWithoutDraws()
	{
		FExecState& S = Exec();
		FLazyPass& Lazy = GLazyPass;
		Lazy.bActive = false;
		Lazy.DepthWritten = nullptr;   // no draw sampled anything in it
		Lazy.StencilWritten = nullptr;
		FPendingClears Group;
		auto DropColor = [](WGPUTextureView View, uint32 DepthSlice)
		{
			for (FPendingClears& Older : GPendingClears) { Older.Colors.RemoveAll([View, DepthSlice](const WGPURenderPassColorAttachment& A) { return A.view == View && A.depthSlice == DepthSlice; }); }
		};
		for (const WGPURenderPassColorAttachment& Attachment : Lazy.Colors)
		{
			if (Attachment.loadOp == WGPULoadOp_Clear && Attachment.storeOp == WGPUStoreOp_Store)
			{
				DropColor(Attachment.view, Attachment.depthSlice);   // this clear replaces an earlier one of the view (and slice)
				Group.Colors.Add(Attachment);
			}
		}
		if (Lazy.bDepth)
		{
			const WGPURenderPassDepthStencilAttachment& Depth = Lazy.Depth;
			Group.bClearDepth = !Depth.depthReadOnly && Depth.depthLoadOp == WGPULoadOp_Clear && Depth.depthStoreOp == WGPUStoreOp_Store;
			Group.bClearStencil = Lazy.bDepthHasStencil && !Depth.stencilReadOnly && Depth.stencilLoadOp == WGPULoadOp_Clear && Depth.stencilStoreOp == WGPUStoreOp_Store;
			if (Group.bClearDepth || Group.bClearStencil)
			{
				Group.Depth = Depth;
				if (!Group.bClearDepth)
				{
					Group.Depth.depthReadOnly = true;
					Group.Depth.depthLoadOp = WGPULoadOp_Undefined;
					Group.Depth.depthStoreOp = WGPUStoreOp_Undefined;
				}
				if (Lazy.bDepthHasStencil && !Group.bClearStencil)
				{
					Group.Depth.stencilReadOnly = true;
					Group.Depth.stencilLoadOp = WGPULoadOp_Undefined;
					Group.Depth.stencilStoreOp = WGPUStoreOp_Undefined;
				}
				for (FPendingClears& Older : GPendingClears)
				{
					if ((Older.bClearDepth || Older.bClearStencil) && Older.Depth.view == Depth.view)
					{
						// an aspect this pass clears replaces the earlier clear; one it does not clear stays with the earlier group
						if (Group.bClearDepth && Older.bClearDepth)
						{
							Older.bClearDepth = false;
							Older.Depth.depthReadOnly = true;
							Older.Depth.depthLoadOp = WGPULoadOp_Undefined;
							Older.Depth.depthStoreOp = WGPUStoreOp_Undefined;
						}
						if (Group.bClearStencil && Older.bClearStencil)
						{
							Older.bClearStencil = false;
							Older.Depth.stencilReadOnly = true;
							Older.Depth.stencilLoadOp = WGPULoadOp_Undefined;
							Older.Depth.stencilStoreOp = WGPUStoreOp_Undefined;
						}
					}
				}
			}
		}
		FSubmitStats::Add(EStat::PassesDrawless);
		if (Tracing())
		{
			UE_LOGF(LogWebGPU, Display, "TRACE pass without draws (%ls): %d colour clears%ls pending", *Lazy.Name, Group.Colors.Num(),
				Group.bClearDepth || Group.bClearStencil ? TEXT(" and a depth clear") : TEXT(""));
		}
		if (Group.Colors.Num() > 0 || Group.bClearDepth || Group.bClearStencil)
		{
			GPendingClears.Add(MoveTemp(Group));
		}
		for (TRefCountPtr<FRHIResource>& Texture : Lazy.Textures) { S.FrameResources.Add(MoveTemp(Texture)); }   // released after the submit, by then flushed
		Lazy.Textures.Reset();
		Lazy.Colors.Reset();
	}

	/** Points a volume attachment at one slice: a 3D target's depth slice, or a 2D array's view of that layer */
	void SetVolumeSlice(WGPURenderPassColorAttachment& Attachment, int32 VolumeIndex, uint32 Slice)
	{
		const TArray<WGPUTextureView, TInlineAllocator<8>>& Views = GVolumePass.LayerViews[VolumeIndex];
		if (Views.Num() > 0)
		{
			Attachment.view = Views[Slice];
		}
		else
		{
			Attachment.depthSlice = Slice;
		}
	}

	/** A volume pass's attachments for one slice: the volume attachments at that slice, the others as they are */
	void VolumeSliceColors(TArray<WGPURenderPassColorAttachment, TInlineAllocator<8>>& OutColors, uint32 Slice)
	{
		OutColors = GVolumePass.Colors;
		for (int32 VolumeIndex = 0; VolumeIndex < GVolumePass.VolumeColors.Num(); ++VolumeIndex)
		{
			SetVolumeSlice(OutColors[GVolumePass.VolumeColors[VolumeIndex]], VolumeIndex, Slice);
		}
	}

	/**
	 * A volume pass runs as several passes (FVolumePass), and any of them can be followed by another that loads the same
	 * attachments: the next slice, or slice 0 again for the pass's next draw. Which one is the last is known only after it
	 * was encoded, so every one of them stores every writable aspect (a discard store is only a hint). Read-only depth or
	 * stencil keeps its undefined ops, and a depth format without stencil gets no stencil op. Resolve targets are unaffected.
	 */
	void StoreAcrossSlicePasses(FVolumePass& Volume)
	{
		for (WGPURenderPassColorAttachment& Attachment : Volume.Colors)
		{
			Attachment.storeOp = WGPUStoreOp_Store;
		}
		if (Volume.bDepth && !Volume.Depth.depthReadOnly)
		{
			Volume.Depth.depthStoreOp = WGPUStoreOp_Store;
		}
		if (Volume.bDepth && Volume.bDepthHasStencil && !Volume.Depth.stencilReadOnly)
		{
			Volume.Depth.stencilStoreOp = WGPUStoreOp_Store;
		}
	}

	/**
	 * A volume pass that clears: every slice of its volume attachments is cleared now, its other attachments and its depth in
	 * the first slice's pass, and the pass then loads them all (its draws run in several passes, FVolumePass)
	 */
	void ClearVolumeSlices()
	{
		FVolumePass& Volume = GVolumePass;
		bool bColorClears = false;
		for (const WGPURenderPassColorAttachment& Attachment : Volume.Colors)
		{
			bColorClears |= Attachment.loadOp == WGPULoadOp_Clear;
		}
		const bool bClearDepth = Volume.bDepth && !Volume.Depth.depthReadOnly && Volume.Depth.depthLoadOp == WGPULoadOp_Clear;
		const bool bClearStencil = Volume.bDepth && Volume.bDepthHasStencil && !Volume.Depth.stencilReadOnly && Volume.Depth.stencilLoadOp == WGPULoadOp_Clear;
		if (!bColorClears && !bClearDepth && !bClearStencil)
		{
			return;
		}
		for (uint32 Slice = 0; Slice < Volume.NumSlices; ++Slice)
		{
			FPendingClears Group;
			for (int32 Index = 0; Index < Volume.Colors.Num(); ++Index)
			{
				const int32 VolumeIndex = Volume.VolumeColors.Find(Index);
				if (Volume.Colors[Index].loadOp == WGPULoadOp_Clear && (VolumeIndex != INDEX_NONE || Slice == 0))
				{
					WGPURenderPassColorAttachment Attachment = Volume.Colors[Index];
					if (VolumeIndex != INDEX_NONE)
					{
						SetVolumeSlice(Attachment, VolumeIndex, Slice);
					}
					Group.Colors.Add(Attachment);
				}
			}
			if (Slice == 0 && (bClearDepth || bClearStencil))
			{
				Group.Depth = Volume.Depth;
				Group.bClearDepth = bClearDepth;
				Group.bClearStencil = bClearStencil;
			}
			GPendingClears.Add(MoveTemp(Group));
		}
		EmitPendingClears();
		for (WGPURenderPassColorAttachment& Attachment : Volume.Colors)
		{
			Attachment.loadOp = WGPULoadOp_Load;
		}
		if (bClearDepth)
		{
			Volume.Depth.depthLoadOp = WGPULoadOp_Load;
		}
		if (bClearStencil)
		{
			Volume.Depth.stencilLoadOp = WGPULoadOp_Load;
		}
	}

	/** Opens a volume pass's pass for one depth slice; the pass open before it (an earlier slice's) ends */
	void BeginVolumeSlicePass(uint32 Slice)
	{
		FVolumePass& Volume = GVolumePass;
		FLazyPass& Lazy = GLazyPass;
		if (!Lazy.bActive)
		{
			EndOpenPass();
		}
		Lazy.bActive = true;
		VolumeSliceColors(Lazy.Colors, Slice);
		Lazy.bDepth = Volume.bDepth;
		Lazy.Depth = Volume.Depth;
		Lazy.bDepthHasStencil = Volume.bDepthHasStencil;
		Lazy.DepthWritten = Volume.DepthWritten;
		Lazy.StencilWritten = Volume.StencilWritten;
		Lazy.Name = Volume.Name;
		Lazy.TimingName = Volume.TimingName;
		BeginLazyPass();
	}

	/** A non-indexed draw in a volume pass: once per depth slice, the slice plus one in the instance index's upper 16 bits */
	void DrawVolumeSlices(uint32 BaseVertexIndex, uint32 NumPrimitives, uint32 NumInstances)
	{
		FExecState& S = Exec();
		for (uint32 Slice = 0; Slice < GVolumePass.NumSlices; ++Slice)
		{
			BeginVolumeSlicePass(Slice);
			if (!PrepareDraw())
			{
				break;   // the same pipeline and bindings for every slice: none of them would draw
			}
			FSubmitStats::Add(EStat::Draws);
			wgpuRenderPassEncoderDraw(S.Pass, VertexCount(S.GraphicsInit.PrimitiveType, NumPrimitives), FMath::Max(NumInstances, 1u), BaseVertexIndex, (Slice + 1) << 16);
		}
		if (GVolumePass.bLayersOnDemand)
		{
			BeginVolumeSlicePass(0);   // the rest of a 2D array pass draws into layer 0 again
		}
	}

	/** A draw of the volume vertex shader, the only one that reads the slice from its instance index (FVolumePass) */
	bool IsVolumeSliceDraw()
	{
		const FRHIVertexShader* VertexShader = Exec().GraphicsInit.BoundShaderState.VertexShaderRHI;
		return VertexShader && FCStringAnsi::Strcmp(*static_cast<const FWebGPUVertexShader*>(VertexShader)->EntryPoint, "WriteToSliceMainVS") == 0;
	}
}

// ----------------------------------------------------------------------------------------------------------------------
// The ring (A.7)

void FWebGPURing::Allocate(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
{
	const uint64 Aligned = Align(uint64(Size), uint64(256));
	if (Offset + Aligned > ChunkSize)
	{
		++ChunkIndex;
		Offset = 0;
	}
	while (ChunkIndex >= Chunks.Num())
	{
		WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
		Desc.size = ChunkSize;
		Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst | WGPUBufferUsage_Storage;
		Chunks.Add(wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc));
	}
	OutBuffer = Chunks[ChunkIndex];
	OutOffset = Offset;
	const uint32 WriteSize = Align(Size, 4u);
	if (WriteSize == Size)
	{
		wgpuQueueWriteBuffer(GWebGPU.Queue, OutBuffer, Offset, Data, Size);
	}
	else
	{
		TArray<uint8> Padded; Padded.SetNumZeroed(WriteSize);
		FMemory::Memcpy(Padded.GetData(), Data, Size);
		wgpuQueueWriteBuffer(GWebGPU.Queue, OutBuffer, Offset, Padded.GetData(), WriteSize);
	}
	Offset += Aligned;
}

// ----------------------------------------------------------------------------------------------------------------------
// The context

FWebGPUCommandContext::FWebGPUCommandContext()
{
}

void FWebGPUCommandContext::SubmitPending()
{
	FExecState& S = Exec();
	EndPassIfOpen();
	// The ring's batched uploads are queue writes, ordered before the submit that reads them
	RingFlushAndReset();
	if (S.Encoder)
	{
		ResolveTimestamps(S.Encoder);
		ResolveOcclusion(S.Encoder);
		RecordBufferDumps(S.Encoder);
		WGPUCommandBuffer Commands = wgpuCommandEncoderFinish(S.Encoder, nullptr);
		wgpuQueueSubmit(GWebGPU.Queue, 1, &Commands);
		BundlesAfterSubmit();   // render bundles dropped before this submit
		++GSubmitSerial;
		FSubmitStats::OnSubmitted();
		OnTimestampsSubmitted();
		OnOcclusionSubmitted();
		StartBufferDumps();
		wgpuCommandBufferRelease(Commands);
		wgpuCommandEncoderRelease(S.Encoder);
		S.Encoder = nullptr;
	}
	// What was released before this submit is no longer referenced by unsubmitted commands
	WebGPUFlushDeferredDestroys();
	// Bind groups and per-frame references live until their commands were submitted
	for (WGPUBindGroup BindGroup : S.FrameBindGroups)
	{
		wgpuBindGroupRelease(BindGroup);
	}
	S.FrameBindGroups.Reset();
	for (TRefCountPtr<FRHIResource>& Resource : S.FrameResources) { DeferRelease(Resource); }
	S.FrameResources.Reset();
	FlushDeferredReleases();
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
	WebGPUXRayDumpIfRequested();
#endif
	FSubmitStats::MaybeReport();
}

void FWebGPUCommandContext::Flush()
{
	GWebGPUExecutor.Enqueue([this]() { SubmitPending(); });
}

void FWebGPUCommandContext::RHIBeginRenderPass(const FRHIRenderPassInfo& InInfo, const TCHAR* InName)
{
	struct FColor { TRefCountPtr<FWebGPUTexture> Target, Resolve; uint32 Mip; int32 Slice; ERenderTargetActions Action; };
	TArray<FColor, TInlineAllocator<8>> Colors;
	for (int32 Index = 0; Index < MaxSimultaneousRenderTargets; ++Index)
	{
		const FRHIRenderPassInfo::FColorEntry& Entry = InInfo.ColorRenderTargets[Index];
		if (!Entry.RenderTarget)
		{
			break;
		}
		Colors.Add({ static_cast<FWebGPUTexture*>(Entry.RenderTarget->GetTextureBaseRHI()), Entry.ResolveTarget ? static_cast<FWebGPUTexture*>(Entry.ResolveTarget->GetTextureBaseRHI()) : nullptr,
			Entry.MipIndex, Entry.ArraySlice, Entry.Action });
	}
	TRefCountPtr<FWebGPUTexture> Depth = InInfo.DepthStencilRenderTarget.DepthStencilTarget ? static_cast<FWebGPUTexture*>(InInfo.DepthStencilRenderTarget.DepthStencilTarget->GetTextureBaseRHI()) : nullptr;
	const EDepthStencilTargetActions DepthAction = InInfo.DepthStencilRenderTarget.Action;
	const FExclusiveDepthStencil Exclusive = InInfo.DepthStencilRenderTarget.ExclusiveDepthStencil;
	ReleaseDeferred();
	static const bool bTraceRequested = FCString::Strifind(FCommandLine::Get(), TEXT("WebGPUTraceDump=")) != nullptr;
	const bool bTimestampLog = TimestampLogRequested();
	FString PassName = (bTimestampLog || bTraceRequested) && InName ? FString(InName) : FString();   // A name names the pass's GPU time and trace dumps; a pass without one is labelled below
	// Without RDG event names a pass arrives unnamed (Test) or as RDG's "[Compiled Out]" placeholder (Shipping), so the
	// GPU-time line labels such a pass by its attachments: colour formats, then the depth format after '|', then the size, e.g.
	// "|ShadowDepth@3072x1024". The attachment label is built only while that line is on; the pass's Name (which keys
	// GPassesEndedAfterDraws) is not changed. The size is the first colour target's at its bound mip, else the depth target's
	// at mip 0 (the only depth mip a pass binds); the slice and sample count are not in the label
	const bool bNoPassName = PassName.IsEmpty() || PassName.Equals(TEXT("[Compiled Out]"));
	FString TimingName = bNoPassName ? FString() : PassName;
	if (bNoPassName && bTimestampLog)
	{
		FIntVector Size(0, 0, 0);
		for (const FColor& Color : Colors)
		{
			const FRHITextureDesc& Desc = Color.Target->GetDesc();
			TimingName += TimingName.IsEmpty() ? TEXT("") : TEXT("+");
			TimingName += GetPixelFormatString(Desc.Format) + 3;   // the enum's name without "PF_": one name per format
			Size = Size.X ? Size : FIntVector(FMath::Max(Desc.Extent.X >> Color.Mip, 1), FMath::Max(Desc.Extent.Y >> Color.Mip, 1), 0);
		}
		if (Depth)
		{
			const FRHITextureDesc& Desc = Depth->GetDesc();
			TimingName += TEXT("|");
			TimingName += GetPixelFormatString(Desc.Format) + 3;   // the enum's name without "PF_": one name per format
			Size = Size.X ? Size : FIntVector(Desc.Extent.X, Desc.Extent.Y, 0);
		}
		TimingName = Size.X ? FString::Printf(TEXT("%s@%dx%d"), *TimingName, Size.X, Size.Y) : FString(TEXT("noattachments"));
	}
	// A raster pass without attachments (UE's UAV-only passes, Lumen's and distance fields' object scatter) is a D3D
	// pattern; WebGPU wants at least one attachment, so such a pass draws into a dummy R8 target of its ResolveRect's size
	FIntPoint EmptyPassSize(0, 0);
	if (Colors.Num() == 0 && !Depth)
	{
		EmptyPassSize = FIntPoint(InInfo.ResolveRect.X2, InInfo.ResolveRect.Y2);
		if (EmptyPassSize.X <= 0 || EmptyPassSize.Y <= 0)
		{
			static bool bWarned = false;
			// 4096 covers 1440p and 4K views (at 2048 their UAV writes past x/y 2048 were dropped by
			// the clamped viewport); the dummy is one R8 texture, discarded after the pass
			UE_CLOG(!bWarned, LogWebGPU, Warning, TEXT("Render pass '%s' has no attachments and no ResolveRect: its dummy target is at least 4096x4096"), InName ? InName : TEXT("-"));
			bWarned = true;
			EmptyPassSize = FIntPoint(4096, 4096);
		}
	}
	GWebGPUExecutor.Enqueue([Colors = MoveTemp(Colors), Depth, DepthAction, Exclusive, PassName = MoveTemp(PassName), TimingName = MoveTemp(TimingName), EmptyPassSize]()
	{
		FExecState& S = Exec();
		TArray<WGPURenderPassColorAttachment, TInlineAllocator<8>> Attachments;
		S.ColorFormats.Reset();
		S.BackBufferTargets = 0;
		S.SampleCount = 1;
		// a pass the engine times with its timestamp queries (the GPU benchmark) draws everything: a draw skipped while its
		// pipeline compiles would make the measured time near zero, and the benchmark would scale its work far up
		GPassMustDraw = TimestampMeasurementOpen();
		GPassKeptFrame = false;
		GVolumePass.bActive = false;
		GVolumePass.bLayersOnDemand = false;
		GResumePass.bInRhiPass = true;
		TArray<int32, TInlineAllocator<8>> VolumeColors;   // attachments into every slice of a volume (FVolumePass)
		TArray<TArray<WGPUTextureView, TInlineAllocator<8>>, TInlineAllocator<8>> LayerViews;   // FVolumePass::LayerViews
		uint32 VolumeSlices = 0;
		bool bVolumeTarget = false;   // a 3D target into every slice: every non-indexed draw runs per slice, not on demand
		for (const FColor& Color : Colors)
		{
			WGPURenderPassColorAttachment Attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
			const FRHITextureDesc& Desc = Color.Target->GetDesc();
			GPassKeptFrame |= Desc.IsTextureCube();   // a sky or reflection capture: its draws are never skipped
			GPassMustDraw |= GPassKeptFrame;
			const uint32 Slice = Color.Slice >= 0 ? uint32(Color.Slice) : 0;
			Attachment.view = Color.Target->GetView(Color.Mip, 1, Slice, 1, WGPUTextureViewDimension_2D);
			if (Desc.IsTexture3D())
			{
				Attachment.depthSlice = Slice;   // a volume target: its view is 3D (GetView), the pass draws into one slice
				const uint32 Slices = FMath::Max<uint32>(Desc.Depth >> Color.Mip, 1);
				if (Color.Slice < 0 && Slices > 1)
				{
					VolumeColors.Add(Attachments.Num());   // bound without a slice: the pass writes every slice
					LayerViews.AddDefaulted();
					bVolumeTarget = true;
					VolumeSlices = VolumeSlices ? FMath::Min(VolumeSlices, Slices) : Slices;
				}
			}
			else if (Color.Slice < 0 && Desc.Dimension == ETextureDimension::Texture2DArray && Desc.ArraySize > 1
				&& !EnumHasAnyFlags(Desc.Flags, TexCreate_TargetArraySlicesIndependently) && !Color.Resolve && GSupportsVolumeTextureRendering)
			{
				// A 2D array bound without a slice writes every layer (a layered target, as with a geometry shader on D3D):
				// its clears reach every layer, and draws of the volume vertex shader run per layer (FVolumePass)
				VolumeColors.Add(Attachments.Num());
				TArray<WGPUTextureView, TInlineAllocator<8>>& Views = LayerViews.AddDefaulted_GetRef();
				for (uint32 Layer = 0; Layer < Desc.ArraySize; ++Layer)
				{
					Views.Add(Color.Target->GetView(Color.Mip, 1, Layer, 1, WGPUTextureViewDimension_2D));
					FSubmitStats::NoteResource(Views.Last());
				}
				VolumeSlices = VolumeSlices ? FMath::Min<uint32>(VolumeSlices, Desc.ArraySize) : Desc.ArraySize;
			}
			FSubmitStats::NoteResource(Attachment.view);
			if (Color.Resolve)
			{
				Attachment.resolveTarget = Color.Resolve->GetView(Color.Mip, 1, Slice, 1, WGPUTextureViewDimension_2D);
			}
			const ERenderTargetLoadAction Load = GetLoadAction(Color.Action);
			Attachment.loadOp = Load == ERenderTargetLoadAction::ELoad ? WGPULoadOp_Load : WGPULoadOp_Clear;
			Attachment.storeOp = GetStoreAction(Color.Action) == ERenderTargetStoreAction::ENoAction ? WGPUStoreOp_Discard : WGPUStoreOp_Store;
			const FLinearColor Clear = Load == ERenderTargetLoadAction::EClear && Desc.ClearValue.ColorBinding == EClearBinding::EColorBound ? Desc.ClearValue.GetClearColor() : FLinearColor::Transparent;
			Attachment.clearValue = { Clear.R, Clear.G, Clear.B, Clear.A };
			Attachments.Add(Attachment);
			if (Color.Target->bIsBackBuffer)
			{
				S.BackBufferTargets |= 1u << S.ColorFormats.Num();
			}
			S.ColorFormats.Add(Color.Target->bIsBackBuffer ? Color.Target->Viewport->SurfaceFormat : Color.Target->Format);
			S.SampleCount = Desc.NumSamples;
			S.PassWidth = FMath::Max(Desc.Extent.X >> Color.Mip, 1);
			S.PassHeight = FMath::Max(Desc.Extent.Y >> Color.Mip, 1);
		}
		WGPURenderPassDepthStencilAttachment DepthAttachment = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
		S.DepthFormat = WGPUTextureFormat_Undefined;
		FRHITexture* DepthWritten = nullptr;   // S.PassDepthWritten once the pass is open (EndPassIfOpen below clears it)
		FRHITexture* StencilWritten = nullptr;   // S.PassStencilWritten, the same way
		if (Depth)
		{
			const FRHITextureDesc& Desc = Depth->GetDesc();
			const FWebGPUFormatInfo& Format = WebGPUGetFormat(Desc.Format);
			DepthAttachment.view = Depth->GetView(0, 1, 0, 1, WGPUTextureViewDimension_2D);
			FSubmitStats::NoteResource(DepthAttachment.view);
			float ClearDepth = 0.0f;
			uint32 ClearStencil = 0;
			if (Desc.ClearValue.ColorBinding == EClearBinding::EDepthStencilBound)
			{
				Desc.ClearValue.GetDepthStencil(ClearDepth, ClearStencil);
			}
			// The browser rejects the descriptor default (NaN) even when the value is unused
			DepthAttachment.depthClearValue = ClearDepth;
			const ERenderTargetActions DepthActions = GetDepthActions(DepthAction);
			const bool bDepthWrite = Exclusive.IsDepthWrite();
			if (bDepthWrite || GetLoadAction(DepthActions) == ERenderTargetLoadAction::EClear)
			{
				DepthAttachment.depthLoadOp = GetLoadAction(DepthActions) == ERenderTargetLoadAction::ELoad ? WGPULoadOp_Load : WGPULoadOp_Clear;
				DepthAttachment.depthStoreOp = GetStoreAction(DepthActions) == ERenderTargetStoreAction::ENoAction ? WGPUStoreOp_Discard : WGPUStoreOp_Store;
				DepthAttachment.depthClearValue = ClearDepth;
			}
			else
			{
				DepthAttachment.depthReadOnly = true;
			}
			if (Format.bStencil)
			{
				const ERenderTargetActions StencilActions = GetStencilActions(DepthAction);
				if (Exclusive.IsStencilWrite() || GetLoadAction(StencilActions) == ERenderTargetLoadAction::EClear)
				{
					DepthAttachment.stencilLoadOp = GetLoadAction(StencilActions) == ERenderTargetLoadAction::ELoad ? WGPULoadOp_Load : WGPULoadOp_Clear;
					DepthAttachment.stencilStoreOp = GetStoreAction(StencilActions) == ERenderTargetStoreAction::ENoAction ? WGPUStoreOp_Discard : WGPUStoreOp_Store;
					DepthAttachment.stencilClearValue = ClearStencil;
				}
				else
				{
					DepthAttachment.stencilReadOnly = true;
				}
			}
			S.DepthFormat = Depth->Format;
			// Where read-only depth fails (GWebGPU.bWritableDepthAttachments), the attachment is writable, loaded and stored. Both
			// aspects count as written for the draws' bindings, so a draw that samples the target binds its copy made before the pass
			// (WebGPUDepthAspectCopy.h, which lists when the stand-in binds instead). The forced depth is not a write (the copy
			// stays current); a DepthRead_StencilWrite pass still counts the stencil writes it makes
			const bool bForceWritable = GWebGPU.bWritableDepthAttachments && DepthAttachment.depthReadOnly;
			const bool bStencilWrittenAnyway = Format.bStencil && !DepthAttachment.stencilReadOnly;
			if (bForceWritable)
			{
				DepthAttachment.depthReadOnly = false;
				DepthAttachment.depthLoadOp = WGPULoadOp_Load;
				DepthAttachment.depthStoreOp = WGPUStoreOp_Store;
				if (Format.bStencil && DepthAttachment.stencilReadOnly)
				{
					DepthAttachment.stencilReadOnly = false;
					DepthAttachment.stencilLoadOp = WGPULoadOp_Load;
					DepthAttachment.stencilStoreOp = WGPUStoreOp_Store;
				}
			}
			Depth->bForcedWritableDepth = bForceWritable;
			Depth->bForcedPassWritesStencil = bForceWritable && bStencilWrittenAnyway;
			// per aspect; WebGPU checks a sampled depth-stencil view against the attachment aspect by aspect
			DepthWritten = !DepthAttachment.depthReadOnly ? Depth.GetReference() : nullptr;
			StencilWritten = (Format.bStencil && !DepthAttachment.stencilReadOnly) ? Depth.GetReference() : nullptr;
			// copies of the written aspects are stale from here on: a forced pass writes only the stencil it would have written
			NoteDepthStencilWrites(bForceWritable ? nullptr : DepthWritten, (!bForceWritable || bStencilWrittenAnyway) ? StencilWritten : nullptr);
			if (Colors.Num() == 0)
			{
				S.PassWidth = Desc.Extent.X;
				S.PassHeight = Desc.Extent.Y;
				S.SampleCount = Desc.NumSamples;
			}
		}
		if (Attachments.Num() == 0 && !Depth)
		{
			// One grow-only dummy (the largest size asked for so far), not one per size kept for
			// good (dynamic resolution and resizes grew GPU memory without bound). A larger dummy than the pass asked for is
			// harmless: its viewport and scissor come from the pass, and nothing is stored
			static WGPUTexture DummyTexture = nullptr;   // executor-only
			static WGPUTextureView DummyView = nullptr;
			static FIntPoint DummySize(0, 0);
			if (!DummyView || EmptyPassSize.X > DummySize.X || EmptyPassSize.Y > DummySize.Y)
			{
				const FIntPoint NewSize(FMath::Max(EmptyPassSize.X, DummySize.X), FMath::Max(EmptyPassSize.Y, DummySize.Y));
				if (DummyView) { wgpuTextureViewRelease(DummyView); DummyView = nullptr; }   // the encoders that use it keep it alive
				if (DummyTexture) { wgpuTextureRelease(DummyTexture); DummyTexture = nullptr; }
				WGPUTextureDescriptor Desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
				Desc.label = WebGPUString("EmptyPassTarget");
				Desc.size = { uint32(NewSize.X), uint32(NewSize.Y), 1 };
				Desc.format = WGPUTextureFormat_R8Unorm;
				Desc.usage = WGPUTextureUsage_RenderAttachment;
				DummyTexture = wgpuDeviceCreateTexture(GWebGPU.Device, &Desc);
				DummyView = wgpuTextureCreateView(DummyTexture, nullptr);
				DummySize = NewSize;
			}
			WGPURenderPassColorAttachment Attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
			Attachment.view = DummyView;
			Attachment.loadOp = WGPULoadOp_Clear;
			Attachment.storeOp = WGPUStoreOp_Discard;
			Attachment.clearValue = { 0.0, 0.0, 0.0, 0.0 };
			Attachments.Add(Attachment);
			S.ColorFormats.Add(WGPUTextureFormat_R8Unorm);
			S.SampleCount = 1;
			S.PassWidth = uint32(DummySize.X);   // The dummy's size (at least what the pass asked for)
			S.PassHeight = uint32(DummySize.Y);
		}
		// A pass that only loads what the open pass (ended by the last command) has bound continues it. Depth-only passes
		// merge too (a shadow atlas's cascades, each an RHI pass into one depth target): the key holds the depth view and its
		// read-only aspects, so a continued pass writes the same aspects and keeps the open pass's depth-written record. A pass
		// without attachments clears its dummy target above, so it never merges
		FPassIdentity Identity;
		bool bMergeable = SubmitLevers().bMergePasses;
		bool bContinuable = true;   // this pass, once open, could take a later one: it stores everything and resolves nothing
		bool bCopyRefreshKeepsApart = false;   // a forced pass whose own begin would refresh its depth target's copy
		for (const WGPURenderPassColorAttachment& Attachment : Attachments)
		{
			Identity.Add(uint64(uintptr_t(Attachment.view)));
			Identity.Add(uint64(uintptr_t(Attachment.resolveTarget)));
			Identity.Add(uint64(Attachment.depthSlice));   // a volume's slices share one 3D view
			bMergeable &= Attachment.loadOp == WGPULoadOp_Load && Attachment.resolveTarget == nullptr;
			bContinuable &= Attachment.storeOp == WGPUStoreOp_Store && Attachment.resolveTarget == nullptr;
		}
		// a volume pass (FVolumePass) opens one pass per slice: it neither continues the open pass nor is continued
		bMergeable &= VolumeColors.Num() == 0;
		bContinuable &= VolumeColors.Num() == 0;
		if (Depth)
		{
			Identity.Add(uint64(uintptr_t(DepthAttachment.view)));
			Identity.Add(uint64(DepthAttachment.depthReadOnly) | (uint64(DepthAttachment.stencilReadOnly) << 1));
			// A pass forced writable continues only an open pass forced writable on the same target with the same stencil writes
			// (the key word below), never a pass that really writes depth, and only when its own begin would not refresh the
			// target's copy: its draws then sample the copy made when the chain's first pass began (CopyDepthAspectForPass),
			// exactly as they would in a pass of their own. Nothing in the chain makes that copy stale: no pass in it writes
			// depth (the RHI asked each for read-only depth and no clear, and a forced pass takes no pending depth clear), and
			// stencil is written by none of them or by all of them (then only the copy's depth is current, and their stencil
			// draws bind the stand-in, as each pass alone would)
			Identity.Add(uint64(Depth->bForcedWritableDepth) | (uint64(Depth->bForcedPassWritesStencil) << 1));
			bCopyRefreshKeepsApart = Depth->bForcedWritableDepth && ForcedDepthCopyWouldRefresh(Depth.GetReference());
			const bool bForcedStandsAlone = Depth->bForcedWritableDepth && !MergeForcedDepthPasses();
			bMergeable &= !bForcedStandsAlone;
			bContinuable &= !bForcedStandsAlone;
			bMergeable &= DepthAttachment.depthReadOnly || DepthAttachment.depthLoadOp == WGPULoadOp_Load;
			bMergeable &= DepthAttachment.stencilReadOnly || DepthAttachment.stencilLoadOp != WGPULoadOp_Clear;
			bContinuable &= DepthAttachment.depthReadOnly || DepthAttachment.depthStoreOp == WGPUStoreOp_Store;
			bContinuable &= DepthAttachment.stencilReadOnly || DepthAttachment.stencilStoreOp != WGPUStoreOp_Discard;
		}
		Identity.Add(uint64(S.SampleCount) | (uint64(Attachments.Num()) << 8) | (uint64(Depth != nullptr) << 16));
		const bool bCouldContinue = bMergeable && GPassEndPending && bOpenPassContinuable && S.Pass && Identity == GOpenPassIdentity;
		if (bCouldContinue && bCopyRefreshKeepsApart)
		{
			FSubmitStats::Add(EStat::ForcedMergesRefused);
		}
		if (bCouldContinue && !bCopyRefreshKeepsApart)
		{
			GPassEndPending = false;
			FSubmitStats::Add(EStat::PassesMerged);
			if (Tracing())
			{
				UE_LOGF(LogWebGPU, Display, "TRACE pass merged into the open pass (%ls)", *PassName);
			}
			S.bViewportSet = false;
			S.bScissor = false;
			if (S.PassDepthWritten != DepthWritten || S.PassStencilWritten != StencilWritten) { BumpBindings(); }   // R-2
			S.PassDepthWritten = DepthWritten;
			S.PassStencilWritten = StencilWritten;
			BundleBreak();
			wgpuRenderPassEncoderSetViewport(S.Pass, 0, 0, float(S.PassWidth), float(S.PassHeight), 0.0f, 1.0f);
			wgpuRenderPassEncoderSetScissorRect(S.Pass, 0, 0, S.PassWidth, S.PassHeight);
			return;
		}
		GResumePass.bValid = false;   // not merged: this pass's own attachments, recorded when it begins
		EndComputePass();
		EndOpenPass();   // pending clears wait: this pass may take them
		GOpenPassIdentity = MoveTemp(Identity);
		bOpenPassContinuable = bContinuable;
		if (VolumeColors.Num() > 0)
		{
			FVolumePass& Volume = GVolumePass;
			Volume.bActive = bVolumeTarget;
			Volume.bLayersOnDemand = !bVolumeTarget;
			Volume.NumSlices = VolumeSlices;
			Volume.Colors = Attachments;
			Volume.VolumeColors = VolumeColors;
			Volume.LayerViews = MoveTemp(LayerViews);
			Volume.bDepth = Depth != nullptr;
			Volume.Depth = DepthAttachment;
			Volume.bDepthHasStencil = Depth && WebGPUGetFormat(Depth->GetDesc().Format).bStencil;
			Volume.DepthWritten = DepthWritten;
			Volume.StencilWritten = StencilWritten;
			Volume.Name = PassName;
			Volume.TimingName = TimingName;
			StoreAcrossSlicePasses(Volume);   // before the clears: the clear groups and every slice pass copy these ops
			ClearVolumeSlices();   // its clears now; its passes load
			Attachments = Volume.Colors;
			DepthAttachment = Volume.Depth;
			if (Tracing())
			{
				UE_LOGF(LogWebGPU, Display, "TRACE volume pass: %d attachments into all %u slices (%ls)", VolumeColors.Num(), VolumeSlices, *PassName);
			}
		}
		FLazyPass& Lazy = GLazyPass;
		Lazy.DepthWritten = DepthWritten;   // S.PassDepthWritten once the pass begins (BeginLazyPass)
		Lazy.StencilWritten = StencilWritten;
		Lazy.Colors = Attachments;
		Lazy.bDepth = Depth != nullptr;
		Lazy.Depth = DepthAttachment;
		Lazy.bDepthHasStencil = Depth && WebGPUGetFormat(Depth->GetDesc().Format).bStencil;
		Lazy.Name = PassName;
		Lazy.TimingName = TimingName;
		bool bResolves = false;
		for (const FColor& Color : Colors)
		{
			Lazy.Textures.Add(Color.Target.GetReference());
			bResolves |= Color.Resolve.IsValid();
		}
		if (Depth)
		{
			Lazy.Textures.Add(Depth.GetReference());
		}
		if (Tracing())
		{
			FString Names;
			for (const FColor& Color : Colors)
			{
				Names += FString::Printf(TEXT(" %s(%dx%d fmt %d %s)"), *Color.Target->GetName().ToString(), S.PassWidth, S.PassHeight, int32(Color.Target->Format),
					GetLoadAction(Color.Action) == ERenderTargetLoadAction::ELoad ? TEXT("load") : TEXT("clear"));
			}
			UE_LOGF(LogWebGPU, Display, "TRACE pass colors%ls depth %ls @ %ls", *Names, Depth ? *Depth->GetName().ToString() : TEXT("-"), *BreadcrumbPath());
		}
		S.BoundPipeline = nullptr;
		S.bViewportSet = false;
		S.bScissor = false;
		Lazy.bActive = true;
		if (!SubmitLevers().bLazyClears || bResolves)
		{
			BeginLazyPass();   // begun now: a resolve happens at the pass's end, draws or not
		}
	});
}

void FWebGPUCommandContext::RHIEndRenderPass()
{
	ReleaseDeferred();
	GWebGPUExecutor.Enqueue([]()
	{
		BundleBreak();   // segments end with the engine's pass, also when the next pass continues this one
		GVolumePass.bActive = false;
		GVolumePass.bLayersOnDemand = false;
		GResumePass.bInRhiPass = false;
		if (GLazyPass.bActive)
		{
			EndLazyPassWithoutDraws();
			if (TimestampsPendingInPass())
			{
				// a timestamp query ended in this pass, which drew nothing: its timestamp is written here, at the pass's end
				EndComputePass();
				EnsureEncoder();
				OnRenderPassClosed(Exec().Encoder);
			}
			return;
		}
		// a pass a timestamp query was ended in is not held open for merging: its timestamp is written as it ends
		if (SubmitLevers().bMergePasses && Exec().Pass && !TimestampsPendingInPass())
		{
			GPassEndPending = true;   // Ended by the next command unless a matching pass continues it
			return;
		}
		EndPassIfOpen();
	});
}

void FWebGPUDynamicRHI::RHICreateTransition(FRHITransition* Transition, const FRHITransitionCreateInfo& CreateInfo)
{
	bool bUnorderedAccess = false;
	for (const FRHITransitionInfo& Info : CreateInfo.TransitionInfos)
	{
		bUnorderedAccess |= EnumHasAnyFlags(Info.AccessBefore | Info.AccessAfter, ERHIAccess::UAVMask);
	}
	new (Transition->GetPrivateData<FWebGPUTransitionData>()) FWebGPUTransitionData{ bUnorderedAccess };
}

void FWebGPUCommandContext::RHIBeginTransitions(TArrayView<const FRHITransition*> Transitions)
{
	// WebGPU orders work on its own, so transitions need no barrier here. But RDG puts a transition with UAV access between a
	// pass that writes a resource as storage and a later pass that reads it (or the reverse), begun outside render passes:
	// a render pass held open for merging (RHIEndRenderPass) ends before such a transition, so the two passes never share one
	// WebGPU usage scope. Other conflicts cannot arise from a merge, because a continued pass has the open pass's attachments
	// exactly. Consecutive passes whose resources keep their access get no transition and still merge (a shadow atlas's
	// cascades, one RDG pass each, when nothing changes UAV access between them)
	for (const FRHITransition* Transition : Transitions)
	{
		if (Transition->GetPrivateData<FWebGPUTransitionData>()->bUnorderedAccess)
		{
			GWebGPUExecutor.Enqueue([]()
			{
				if (GPassEndPending && Tracing())
				{
					UE_LOGF(LogWebGPU, Display, "TRACE held pass ended by a UAV transition @ %ls", *BreadcrumbPath());
				}
				EndPassIfHeld();
			});
			return;
		}
	}
}

namespace
{
	/**
	 * References to what a pipeline initializer names by raw pointer (shaders, vertex declaration, states). The
	 * executor runs up to a few frames behind the render thread, whose deferred deletes do not wait for it: after a garbage
	 * collection freed a shader map, queued draws read freed shaders ("OldPacked & DeletingBit" on the main thread).
	 */
	struct FPipelineRefs
	{
		TArray<TRefCountPtr<FRHIResource>, TInlineAllocator<8>> Held;

		explicit FPipelineRefs(const FGraphicsPipelineStateInitializer& Init)
		{
			for (FRHIResource* Resource : { static_cast<FRHIResource*>(Init.BoundShaderState.VertexShaderRHI), static_cast<FRHIResource*>(Init.BoundShaderState.PixelShaderRHI),
				static_cast<FRHIResource*>(Init.BoundShaderState.VertexDeclarationRHI), static_cast<FRHIResource*>(Init.BlendState),
				static_cast<FRHIResource*>(Init.RasterizerState), static_cast<FRHIResource*>(Init.DepthStencilState) })
			{
				if (Resource) { Held.Add(Resource); }
			}
		}
	};
	/** Executor: the references of the pipeline initializer in use (Exec().GraphicsInit) */
	TOptional<FPipelineRefs> GPipelineRefs;
}

void FWebGPUCommandContext::RHISetGraphicsPipelineState(FRHIGraphicsPipelineState* GraphicsState, uint32 StencilRef, bool bApplyAdditionalState)
{
	FRHIGraphicsPipelineStateFallBack* Fallback = static_cast<FRHIGraphicsPipelineStateFallBack*>(GraphicsState);
	FSubmitStats::Add(EStat::Commands);
	GWebGPUExecutor.Enqueue([PSO = TRefCountPtr<FRHIGraphicsPipelineState>(GraphicsState), Init = Fallback->Initializer, Refs = FPipelineRefs(Fallback->Initializer), StencilRef]() mutable
	{
		FExecState& S = Exec();
		if (GPipelineRefs.IsSet()) { for (TRefCountPtr<FRHIResource>& Held : GPipelineRefs->Held) { DeferRelease(Held); } }
		GPipelineRefs.Emplace(MoveTemp(Refs));
		DeferRelease(S.GraphicsPSO);
		S.GraphicsPSO = MoveTemp(PSO);
		S.GraphicsInit = Init;
		S.bHasGraphicsInit = true;
		S.StencilRef = StencilRef;
		if (S.Pass && !BundlePassRecording())   // a recording pass applies it at the next draw
		{
			wgpuRenderPassEncoderSetStencilReference(S.Pass, StencilRef);
		}
	});
}

#if PLATFORM_USE_FALLBACK_PSO
void FWebGPUCommandContext::RHISetGraphicsPipelineState(const FGraphicsPipelineStateInitializer& PsoInit, uint32 StencilRef, bool bApplyAdditionalState)
{
	GWebGPUExecutor.Enqueue([Init = PsoInit, Refs = FPipelineRefs(PsoInit), StencilRef]() mutable
	{
		FExecState& S = Exec();
		if (GPipelineRefs.IsSet()) { for (TRefCountPtr<FRHIResource>& Held : GPipelineRefs->Held) { DeferRelease(Held); } }
		GPipelineRefs.Emplace(MoveTemp(Refs));
		S.GraphicsInit = Init;
		S.bHasGraphicsInit = true;
		S.StencilRef = StencilRef;
	});
}
#endif

void FWebGPUCommandContext::RHISetComputePipelineState(FRHIComputePipelineState* ComputePipelineState)
{
	FRHIComputePipelineStateFallback* Fallback = static_cast<FRHIComputePipelineStateFallback*>(ComputePipelineState);
	GWebGPUExecutor.Enqueue([Shader = TRefCountPtr<FRHIComputeShader>(Fallback ? Fallback->GetComputeShader() : nullptr)]() mutable { DeferRelease(Exec().ComputeShader); Exec().ComputeShader = MoveTemp(Shader); });
}

namespace
{
	/**
	 * Stream sources and shader parameters wait on the render side and travel inside the next draw's or
	 * dispatch's closure, which applies them first; they only matter to draws and dispatches, and each command was its own
	 * closure and queue node
	 */
	struct FParamResource { FRHIShaderParameterResource::EType Type; uint16 Index; TRefCountPtr<FRHIResource> Resource; };
	struct FPendingParams
	{
		int32 Stage = 0;
		TArray<uint8, TInlineAllocator<128>> Data;
		TArray<FRHIShaderParameter, TInlineAllocator<8>> Parameters;
		TArray<FParamResource, TInlineAllocator<8>> Resources;
	};
	struct FPendingStream { uint32 Index; TRefCountPtr<FRHIBuffer> Buffer; uint32 Offset; };

	/** Executor: one shader-parameter call into the stage's bindings */
	void ApplyParams(FPendingParams& Params)
	{
		FStageBindings& Bindings = Exec().Stages[Params.Stage];
		for (const FRHIShaderParameter& Parameter : Params.Parameters)
		{
			if (Parameter.BufferIndex != 0)
			{
				continue; // loose parameters live in the packed globals (buffer 0)
			}
			const int32 End = int32(Parameter.BaseIndex) + Parameter.ByteSize;
			if (Bindings.Globals.Num() < End)
			{
				Bindings.Globals.SetNumZeroed(Align(End, 16));
			}
			FMemory::Memcpy(Bindings.Globals.GetData() + Parameter.BaseIndex, Params.Data.GetData() + Parameter.ByteOffset, Parameter.ByteSize);
		}
		for (FParamResource& Resource : Params.Resources)
		{
			switch (Resource.Type)
			{
			case FRHIShaderParameterResource::EType::Texture:
			case FRHIShaderParameterResource::EType::ResourceView:
				SetBinding(Bindings.Textures, Resource.Index, Resource.Resource);
				break;
			case FRHIShaderParameterResource::EType::UnorderedAccessView:
				SetBinding(Bindings.UAVs, Resource.Index, static_cast<FRHIUnorderedAccessView*>(Resource.Resource.GetReference()));
				break;
			case FRHIShaderParameterResource::EType::Sampler:
				SetBinding(Bindings.Samplers, Resource.Index, static_cast<FRHISamplerState*>(Resource.Resource.GetReference()));
				break;
			case FRHIShaderParameterResource::EType::UniformBuffer:
				SetBinding(Bindings.UniformBuffers, Resource.Index, static_cast<FRHIUniformBuffer*>(Resource.Resource.GetReference()));
				break;
			default:
				break;
			}
		}
		for (FParamResource& Resource : Params.Resources) { DeferRelease(Resource.Resource); }
	}

	/** Executor: one stream source into the stream state */
	void ApplyStream(FPendingStream& Stream)
	{
		if (Stream.Index < uint32(MaxStreams))
		{
			DeferRelease(Exec().Streams[Stream.Index].Buffer);
			Exec().Streams[Stream.Index] = { MoveTemp(Stream.Buffer), Stream.Offset };
		}
		DeferRelease(Stream.Buffer);
	}

	/** Render side: what the next draw or dispatch applies, in call order */
	struct FPendingState
	{
		TArray<FPendingStream, TInlineAllocator<8>> Streams;
		TArray<FPendingParams, TInlineAllocator<2>> Params;

		void Apply()
		{
			for (FPendingStream& Stream : Streams) { ApplyStream(Stream); }
			for (FPendingParams& Call : Params) { ApplyParams(Call); }
		}
	};
	FPendingState GPending;   // render side (the context's calls are serialized)

	FPendingState TakePending()
	{
		FPendingState Out = MoveTemp(GPending);
		GPending = FPendingState();
		return Out;
	}
}

static void RecordShaderParameters(int32 Stage, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters)
{
	FSubmitStats::Add(EStat::Commands);
	FSubmitStats::Add(EStat::ShaderParameterCalls);
	FPendingParams Params;
	Params.Stage = Stage;
	Params.Data.Append(InParametersData.GetData(), InParametersData.Num());
	Params.Parameters.Append(InParameters.GetData(), InParameters.Num());
	for (const FRHIShaderParameterResource& Parameter : InResourceParameters)
	{
		Params.Resources.Add({ Parameter.Type, Parameter.Index, Parameter.Resource });
	}
	if (SubmitLevers().bFoldState)
	{
		GPending.Params.Add(MoveTemp(Params));
		return;
	}
	GWebGPUExecutor.Enqueue([Params = MoveTemp(Params)]() mutable { ApplyParams(Params); });
}

void FWebGPUCommandContext::RHISetShaderParameters(FRHIGraphicsShader* Shader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters)
{
	RecordShaderParameters(StageIndex(Shader->GetFrequency()), InParametersData, InParameters, InResourceParameters);
}

void FWebGPUCommandContext::RHISetShaderParameters(FRHIComputeShader* Shader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters)
{
	RecordShaderParameters(2, InParametersData, InParameters, InResourceParameters);
}

void FWebGPUCommandContext::RHISetStaticUniformBuffers(const FUniformBufferStaticBindings& InUniformBuffers)
{
	TArray<TPair<int32, TRefCountPtr<FRHIUniformBuffer>>> Slots;
	for (int32 Index = 0; Index < InUniformBuffers.GetUniformBufferCount(); ++Index)
	{
		Slots.Add({ int32(InUniformBuffers.GetSlot(Index)), InUniformBuffers.GetUniformBuffer(Index) });
	}
	GWebGPUExecutor.Enqueue([Slots = MoveTemp(Slots)]() mutable
	{
		FExecState& S = Exec();
		BumpBindings();   // stage skip
		// A new set replaces the whole table, as in D3D12 and Vulkan (the end of a static-binding scope sets an empty one):
		// a slot left from an earlier pass (another view's View UB) would win over the buffer a later draw binds there
		for (TRefCountPtr<FRHIUniformBuffer>& Old : S.StaticUniformBuffers)
		{
			DeferRelease(Old);
		}
		FMemory::Memzero(S.StaticUniformBufferOffsets.GetData(), S.StaticUniformBufferOffsets.Num() * sizeof(uint32));
		for (auto& Slot : Slots)
		{
			if (S.StaticUniformBuffers.Num() <= Slot.Key) { S.StaticUniformBuffers.SetNum(Slot.Key + 1); S.StaticUniformBufferOffsets.SetNumZeroed(Slot.Key + 1); }
			DeferRelease(S.StaticUniformBuffers[Slot.Key]);
			S.StaticUniformBuffers[Slot.Key] = MoveTemp(Slot.Value);
			S.StaticUniformBufferOffsets[Slot.Key] = 0;
		}
	});
}

void FWebGPUCommandContext::RHISetStaticUniformBuffer(FUniformBufferStaticSlot Slot, FRHIUniformBuffer* UniformBuffer)
{
	GWebGPUExecutor.Enqueue([Slot = int32(Slot), UB = TRefCountPtr<FRHIUniformBuffer>(UniformBuffer)]() mutable
	{
		FExecState& S = Exec();
		BumpBindings();   // stage skip
		if (S.StaticUniformBuffers.Num() <= Slot) { S.StaticUniformBuffers.SetNum(Slot + 1); S.StaticUniformBufferOffsets.SetNumZeroed(Slot + 1); }
		DeferRelease(S.StaticUniformBuffers[Slot]);
		S.StaticUniformBuffers[Slot] = MoveTemp(UB);
		S.StaticUniformBufferOffsets[Slot] = 0;
	});
}

void FWebGPUCommandContext::RHISetUniformBufferDynamicOffset(FUniformBufferStaticSlot Slot, uint32 Offset)
{
	// Mobile GPU Scene steps BatchedPrimitive through its buffer per draw (256-byte multiples: BATCHED_*_DATA_STRIDE)
	GWebGPUExecutor.Enqueue([Slot = int32(Slot), Offset]()
	{
		FExecState& S = Exec();
		if (S.StaticUniformBufferOffsets.Num() <= Slot) { S.StaticUniformBufferOffsets.SetNumZeroed(Slot + 1); }
		S.StaticUniformBufferOffsets[Slot] = Offset;
	});
}

namespace
{
	/**
	 * The "OldPacked & DeletingBit" abort (the index buffer of a queued draw was already deleted when
	 * the draw's closure released it): logs a buffer that reaches the RHI with no references or marked for delete, which the
	 * closure's reference then resurrects while UE's delete pass may be freeing it
	 */
	void CheckLive(FRHIBuffer* Buffer, const TCHAR* Use)
	{
		// Only with -WebGPUStats: unreferenced volatile buffers are normal (UE releases them right after recording), harmless since
		// the executor hands its references back (DeferRelease)
		if (FSubmitStats::Enabled() && Buffer && !Buffer->IsValid())
		{
			// Once per buffer (the context's calls are serialized), at most 200
			static TSet<const FRHIBuffer*> Logged;
			if (Logged.Num() < 200 && !Logged.Contains(Buffer))
			{
				Logged.Add(Buffer);
				UE_LOGF(LogWebGPU, Display, "WEBGPU_DEAD_REF %ls %ls %p: %u references, marked for delete or unreferenced (frame %u)", Use, *Buffer->GetName().ToString(),
					Buffer, Buffer->GetRefCount(), GFrameNumberRenderThread);
			}
		}
	}
}

void FWebGPUCommandContext::RHISetStreamSource(uint32 StreamIndex, FRHIBuffer* VertexBuffer, uint32 Offset)
{
	FSubmitStats::Add(EStat::Commands);
	CheckLive(VertexBuffer, TEXT("stream source"));
	FPendingStream Stream{ StreamIndex, VertexBuffer, Offset };
	if (SubmitLevers().bFoldState)
	{
		GPending.Streams.Add(MoveTemp(Stream));
		return;
	}
	GWebGPUExecutor.Enqueue([Stream = MoveTemp(Stream)]() mutable { ApplyStream(Stream); });
}

void FWebGPUCommandContext::RHISetViewport(float MinX, float MinY, float MinZ, float MaxX, float MaxY, float MaxZ)
{
	GWebGPUExecutor.Enqueue([MinX, MinY, MinZ, MaxX, MaxY, MaxZ]()
	{
		FExecState& S = Exec();
		S.bViewportSet = true;
		S.Viewport[0] = MinX; S.Viewport[1] = MinY; S.Viewport[2] = MinZ; S.Viewport[3] = MaxX; S.Viewport[4] = MaxY; S.Viewport[5] = MaxZ;
		ApplyViewportAndScissor();
	});
}

void FWebGPUCommandContext::RHISetMultipleViewports(uint32 Count, const FViewportBounds* Data)
{
	if (Count > 0)
	{
		RHISetViewport(Data[0].TopLeftX, Data[0].TopLeftY, Data[0].MinDepth, Data[0].TopLeftX + Data[0].Width, Data[0].TopLeftY + Data[0].Height, Data[0].MaxDepth);
	}
}

void FWebGPUCommandContext::RHISetScissorRect(bool bEnable, uint32 MinX, uint32 MinY, uint32 MaxX, uint32 MaxY)
{
	GWebGPUExecutor.Enqueue([bEnable, MinX, MinY, MaxX, MaxY]()
	{
		FExecState& S = Exec();
		S.bScissor = bEnable;
		S.Scissor[0] = MinX; S.Scissor[1] = MinY; S.Scissor[2] = MaxX; S.Scissor[3] = MaxY;
		ApplyViewportAndScissor();
	});
}

void FWebGPUCommandContext::RHISetStencilRef(uint32 StencilRef)
{
	GWebGPUExecutor.Enqueue([StencilRef]()
	{
		FExecState& S = Exec();
		S.StencilRef = StencilRef;
		if (S.Pass && !BundlePassRecording()) { wgpuRenderPassEncoderSetStencilReference(S.Pass, StencilRef); }   // recording: at the next draw
	});
}

void FWebGPUCommandContext::RHISetBlendFactor(const FLinearColor& BlendFactor)
{
	GWebGPUExecutor.Enqueue([BlendFactor]()
	{
		FExecState& S = Exec();
		S.BlendFactor = BlendFactor;
		if (S.Pass && !BundlePassRecording())   // recording: at the next draw
		{
			const WGPUColor Constant = { BlendFactor.R, BlendFactor.G, BlendFactor.B, BlendFactor.A };
			wgpuRenderPassEncoderSetBlendConstant(S.Pass, &Constant);
		}
	});
}

void FWebGPUCommandContext::RHIDrawPrimitive(uint32 BaseVertexIndex, uint32 NumPrimitives, uint32 NumInstances)
{
	FSubmitStats::Add(EStat::Commands);
	GWebGPUExecutor.Enqueue([BaseVertexIndex, NumPrimitives, NumInstances, Pending = TakePending()]() mutable
	{
		Pending.Apply();   // folded state
		FScopedStatMicros Timed(EStat::DrawMicros);
		FExecState& S = Exec();
		if ((GVolumePass.bActive || (GVolumePass.bLayersOnDemand && IsVolumeSliceDraw())) && NumInstances < (1u << 16))
		{
			DrawVolumeSlices(BaseVertexIndex, NumPrimitives, NumInstances);   // a pass into every slice of a volume
			return;
		}
		FStencilDrawScope StencilScope;
		if (PrepareDraw())
		{
			FSubmitStats::Add(EStat::Draws);
			PassDraw(VertexCount(S.GraphicsInit.PrimitiveType, NumPrimitives), FMath::Max(NumInstances, 1u), BaseVertexIndex, 0);
		}
	});
}

void FWebGPUCommandContext::RHIDrawPrimitiveIndirect(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset)
{
	FSubmitStats::Add(EStat::Commands);
	GWebGPUExecutor.Enqueue([Args = TRefCountPtr<FRHIBuffer>(ArgumentBuffer), ArgumentOffset, Pending = TakePending()]() mutable
	{
		Pending.Apply();   // folded state
		FScopedStatMicros Timed(EStat::DrawMicros);
		FBundleDirectScope Direct;   // indirect draws stay outside render bundles
		FExecState& S = Exec();
		if (PrepareDraw(true))
		{
			FSubmitStats::Add(EStat::DrawsIndirect);
			FSubmitStats::Add(EStat::Draws);
			FSubmitStats::NoteIndirectDraw(static_cast<FWebGPUBuffer*>(Args.GetReference())->Buffer);
			wgpuRenderPassEncoderDrawIndirect(S.Pass, static_cast<FWebGPUBuffer*>(Args.GetReference())->Buffer, ArgumentOffset);
		}
		DeferRelease(Args);
	});
}

void FWebGPUCommandContext::RHIDrawIndexedPrimitive(FRHIBuffer* IndexBuffer, int32 BaseVertexIndex, uint32 FirstInstance, uint32 NumVertices, uint32 StartIndex, uint32 NumPrimitives, uint32 NumInstances)
{
	FSubmitStats::Add(EStat::Commands);
	CheckLive(IndexBuffer, TEXT("index buffer"));
	GWebGPUExecutor.Enqueue([Index = TRefCountPtr<FRHIBuffer>(IndexBuffer), BaseVertexIndex, FirstInstance, StartIndex, NumPrimitives, NumInstances, Pending = TakePending()]() mutable
	{
		Pending.Apply();   // folded state
		FScopedStatMicros Timed(EStat::DrawMicros);
		FExecState& S = Exec();
		FStencilDrawScope StencilScope;
		if (PrepareDraw(false, Index.GetReference()))
		{
			FSubmitStats::Add(EStat::Draws);
			FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(Index.GetReference());
			SetIndexBuffer(Buffer);
			if (Tracing())
			{
				UE_LOGF(LogWebGPU, Display, "TRACE   drawindexed first instance %u instances %u base vertex %d start index %u primitives %u", FirstInstance, NumInstances, BaseVertexIndex, StartIndex, NumPrimitives);
			}
			PassDrawIndexed(VertexCount(S.GraphicsInit.PrimitiveType, NumPrimitives), FMath::Max(NumInstances, 1u), StartIndex, BaseVertexIndex, FirstInstance);
		}
		DeferRelease(Index);
	});
}

void FWebGPUCommandContext::RHIDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset)
{
	FSubmitStats::Add(EStat::Commands);
	GWebGPUExecutor.Enqueue([Index = TRefCountPtr<FRHIBuffer>(IndexBuffer), Args = TRefCountPtr<FRHIBuffer>(ArgumentBuffer), ArgumentOffset, Pending = TakePending()]() mutable
	{
		Pending.Apply();   // folded state
		FScopedStatMicros Timed(EStat::DrawMicros);
		FBundleDirectScope Direct;   // indirect draws stay outside render bundles
		FExecState& S = Exec();
		FWebGPUBuffer* ArgsBuffer = static_cast<FWebGPUBuffer*>(Args.GetReference());
		if (Tracing())
		{
			UE_LOGF(LogWebGPU, Display, "TRACE   drawindexedindirect args %ls %p offset %u", *ArgsBuffer->GetName().ToString(), ArgsBuffer->Buffer, ArgumentOffset);
			TraceIndirectArgs(ArgsBuffer->Buffer, ArgsBuffer->GetName().ToString(), ArgumentOffset);
		}
		if (PrepareDraw(true, Index.GetReference()))
		{
			FSubmitStats::Add(EStat::DrawsIndirect);
			FSubmitStats::Add(EStat::Draws);
			FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(Index.GetReference());
			SetIndexBuffer(Buffer);
			FSubmitStats::NoteIndirectDraw(static_cast<FWebGPUBuffer*>(Args.GetReference())->Buffer);
			wgpuRenderPassEncoderDrawIndexedIndirect(S.Pass, static_cast<FWebGPUBuffer*>(Args.GetReference())->Buffer, ArgumentOffset);
		}
		if (Tracing())
		{
			TraceIndirectArgs(nullptr, FString(), 0);   // a draw PrepareDraw dropped leaves nothing for the next one
		}
		DeferRelease(Index);
		DeferRelease(Args);
	});
}

void FWebGPUCommandContext::RHIMultiDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset, FRHIBuffer* CountBuffer, uint32 CountBufferOffset, uint32 MaxDrawArguments)
{
	// No count buffer in WebGPU: draw every argument slot (the engine's mobile path does not use this)
	for (uint32 Index = 0; Index < MaxDrawArguments; ++Index)
	{
		RHIDrawIndexedPrimitiveIndirect(IndexBuffer, ArgumentBuffer, ArgumentOffset + Index * 20);
	}
}

#if WITH_RHI_BREADCRUMBS
// The RDG event path for -WebGPUTraceFrame's lines (pushed on the executor, in order with the commands)
static bool TraceBreadcrumbs()
{
	static const bool bTrace = FCString::Strifind(FCommandLine::Get(), TEXT("WebGPUTraceFrame=")) != nullptr;
	return bTrace;
}

void FWebGPUCommandContext::RHIBeginBreadcrumbGPU(FRHIBreadcrumbNode* Breadcrumb)
{
	if (TraceBreadcrumbs())
	{
		FRHIBreadcrumbNode::FBuffer Buffer;
		GWebGPUExecutor.Enqueue([Name = FString(Breadcrumb->GetTCHAR(Buffer))]() { GBreadcrumbs.Add(Name); });
	}
}

void FWebGPUCommandContext::RHIEndBreadcrumbGPU(FRHIBreadcrumbNode* Breadcrumb)
{
	if (TraceBreadcrumbs())
	{
		GWebGPUExecutor.Enqueue([]() { if (GBreadcrumbs.Num()) { GBreadcrumbs.Pop(); } });
	}
}
#endif

namespace
{
	static TAutoConsoleVariable<int32> CVarWebGPUMergeComputePasses(
		TEXT("r.WebGPU.MergeComputePasses"),
#if PLATFORM_WASM
		1,
#else
		0,
#endif
		TEXT("Merge consecutive WebGPU compute dispatches into a single compute pass encoder to reduce pass/barrier overhead."),
		ECVF_RenderThreadSafe);

	/** Off with -WebGPUSubmit without it, and when GPU times are logged per pass */
	bool MergeComputePasses()
	{
		return (SubmitLevers().bMergeComputePasses || CVarWebGPUMergeComputePasses.GetValueOnAnyThread() != 0) && !TimestampLogRequested();
	}

	/** the compute pass a dispatch records into: the open one, or a new one */
	WGPUComputePassEncoder ComputePassForDispatch()
	{
		FExecState& S = Exec();
		EndRenderWork();
		if (GComputePass && MergeComputePasses())
		{
			FSubmitStats::Add(EStat::DispatchesMerged);
			return GComputePass;
		}
		EndComputePass();
		EnsureEncoder();
		WGPUComputePassDescriptor ComputeDesc = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
		// Named by the compute shader
		FWebGPUShaderData* TimedShader = TimestampsEnabled() && TimestampLogRequested() ? WebGPUGetShaderData(S.ComputeShader.GetReference()) : nullptr;
		const FString TimedName = !TimedShader ? FString(TEXT("compute")) : (FCString::Strcmp(S.ComputeShader->GetShaderName(), TEXT("<unknown>")) != 0
			? FString(S.ComputeShader->GetShaderName()) : FString(TimedShader->EntryPoint));   // the debug name is only in some builds
		ComputeDesc.timestampWrites = NextPassTimestamps(*TimedName);
		GComputePass = wgpuCommandEncoderBeginComputePass(S.Encoder, &ComputeDesc);
		FSubmitStats::Add(EStat::ComputePasses);
		return GComputePass;
	}

	void AfterDispatch()
	{
		// typed UAV writes of sub-32-bit formats went to twins; the packed buffers get them back right after the
		// dispatch, before anything reads the packed bytes (the skin cache's tangents as the passthrough factory's vertex stream)
		if (WebGPUHasTwinWrites())
		{
			EndComputePass();
			WebGPUPackTwinWrites(Exec().Encoder);
			return;
		}
		if (!MergeComputePasses())
		{
			EndComputePass();
		}
	}
}

void FWebGPUCommandContext::RHIDispatchComputeShader(uint32 ThreadGroupCountX, uint32 ThreadGroupCountY, uint32 ThreadGroupCountZ)
{
	GWebGPUExecutor.Enqueue([ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ, Pending = TakePending()]() mutable
	{
		Pending.Apply();   // folded state
		WGPUComputePassEncoder Pass = nullptr;
		if (PrepareDispatch(Pass))
		{
			wgpuComputePassEncoderDispatchWorkgroups(Pass, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		}
		AfterDispatch();
	});
}

void FWebGPUCommandContext::RHIDispatchIndirectComputeShader(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset)
{
	GWebGPUExecutor.Enqueue([Args = TRefCountPtr<FRHIBuffer>(ArgumentBuffer), ArgumentOffset, Pending = TakePending()]() mutable
	{
		Pending.Apply();   // folded state
		WGPUComputePassEncoder Pass = nullptr;
		if (PrepareDispatch(Pass, true))
		{
			FSubmitStats::Add(EStat::DispatchesIndirect);
			if (Tracing() && uint64(ArgumentOffset) + 16 <= Args->GetSize())
			{
				// The group counts the GPU wrote, as the submission left them (WEBGPU_DUMP "dispatchargs ...@submitend")
				DumpBufferWindow(static_cast<FWebGPUBuffer*>(Args.GetReference())->Buffer, TEXT("dispatchargs ") + BreadcrumbPath(), ArgumentOffset, 16);
			}
			wgpuComputePassEncoderDispatchWorkgroupsIndirect(Pass, static_cast<FWebGPUBuffer*>(Args.GetReference())->Buffer, ArgumentOffset);
		}
		AfterDispatch();
		DeferRelease(Args);
	});
}

namespace
{
	/**
	 * Clears a buffer UAV's own range (the view's offset and size; it cleared the whole buffer) to a repeating 32-bit
	 * pattern. Zero is a clearBuffer; anything else copies from a temporary buffer filled at creation, so the clear stays in
	 * order with the encoder's other commands (a queue write would land before all of them). Non-zero clears were skipped
	 * before (logged at Verbose only), leaving whatever the buffer held.
	 *
	 * The clear writes the packed bytes (a raw, structured or 32-bit typed view). When the buffer already has a typed twin
	 * (WebGPUTypedBuffers.cpp), both sides stay equal in the encoder's order: the twin refills from the cleared bytes right
	 * after the clear, and because that refill rewrites the whole twin from the packed bytes, twin writes not packed yet are
	 * packed first (else the refill would drop them). A buffer without a twin gets none here: its first narrow bind makes it
	 * from the bytes as they are then. Not covered here: raw or 32-bit writes after a twin exists, and a twin first made at a
	 * bind in the same command buffer as the clear (filled outside the encoder's order).
	 */
	void ClearBufferUAV(FRHIUnorderedAccessView* UAV, const uint32 (&Pattern)[4], int32 PatternWords)
	{
		FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(UAV->GetBuffer());
		const FRHIViewDesc::FBufferUAV::FViewInfo Info = UAV->GetDesc().Buffer.UAV.GetViewInfo(Buffer);
		const uint64 Start = uint64(Info.OffsetInBytes) & ~uint64(3);
		const uint64 End = FMath::Min<uint64>(Align(uint64(Info.OffsetInBytes) + uint64(Info.SizeInBytes), 4), Buffer->AllocatedSize);
		if (!Buffer->Buffer || End <= Start)
		{
			return;
		}
		EndPassIfOpen();
		EnsureEncoder();
		FExecState& S = Exec();
		// typed UAV writes of narrow formats not yet in the packed bytes (a pixel shader's) land before the clear: the refill
		// below rewrites the twin from the packed bytes
		if (WebGPUHasTwinWrites())
		{
			WebGPUPackTwinWrites(S.Encoder);
		}
		bool bZero = true;
		for (int32 Word = 0; Word < PatternWords; ++Word) { bZero &= Pattern[Word] == 0; }
		if (bZero)
		{
			wgpuCommandEncoderClearBuffer(S.Encoder, Buffer->Buffer, Start, End - Start);
		}
		else
		{
			// the pattern from the view's start, written without the web bindings' wasm-heap copy of the mapping
			WGPUBuffer Source = WebGPUCreateBufferWithPattern(WGPUBufferUsage_CopySrc, End - Start, Pattern, uint32(PatternWords) * 4);
			wgpuCommandEncoderCopyBufferToBuffer(S.Encoder, Source, 0, Buffer->Buffer, Start, End - Start);
			wgpuBufferRelease(Source);   // the encoder keeps it until the copy ran
		}
		// and a narrow typed view reads the cleared bytes: an existing twin refills in this order. Left alone it would hold the
		// bytes before the clear, and its next pack would write them back over the clear. No twin is made here: one made from
		// the cleared bytes would miss every later raw write, which no refill follows, for as long as it lived
		if (Buffer->Expanded)
		{
			WebGPURefillTwinInOrder(Buffer, S.Encoder);
		}
	}

	/**
	 * A buffer UAV of a 16- or 8-bit typed format: its elements do not fill whole words of the clear pattern, so the clear
	 * writes the view's elements of the buffer's expanded twin and packs the words they cover (WebGPUTypedBuffers.cpp)
	 */
	void ClearNarrowBufferUAV(FRHIUnorderedAccessView* UAV, const uint32 (&Values)[4], bool bFloat)
	{
		FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(UAV->GetBuffer());
		const FRHIViewDesc::FBufferUAV::FViewInfo Info = UAV->GetDesc().Buffer.UAV.GetViewInfo(Buffer);
		if (!Buffer->Buffer)
		{
			return;
		}
		EndPassIfOpen();
		EnsureEncoder();
		if (!WebGPUClearTypedTwin(Buffer, Info.Format, Info.OffsetInBytes, Info.SizeInBytes, Values, bFloat, Exec().Encoder))
		{
			static TSet<FName> Warned;
			const FName Name = Buffer->GetName();
			if (!Warned.Contains(Name))
			{
				Warned.Add(Name);
				UE_LOGF(LogWebGPU, Warning, "RHIClearUAV on a buffer view of %ls (%ls): the buffer has no expanded copy (larger than a storage binding): left as it was",
					GPixelFormats[Info.Format].Name, *Name.ToString());
			}
		}
	}

	/** The pattern of a clear value for the view's format: one word per 32-bit component; 0 for 16- and 8-bit formats */
	int32 ClearPattern(FRHIUnorderedAccessView* UAV, const uint32 (&Values)[4], uint32 (&Out)[4])
	{
		const FRHIViewDesc::FBufferUAV::FViewInfo Info = UAV->GetDesc().Buffer.UAV.GetViewInfo(static_cast<FRHIBuffer*>(UAV->GetBuffer()));
		int32 Words = 1;
		if (Info.BufferType == FRHIViewDesc::EBufferType::Typed && Info.Format != PF_Unknown)
		{
			const FPixelFormatInfo& Format = GPixelFormats[Info.Format];
			if (Format.BlockBytes != 4 * Format.NumComponents)
			{
				return 0;
			}
			Words = FMath::Clamp<int32>(Format.NumComponents, 1, 4);
		}
		for (int32 Word = 0; Word < 4; ++Word) { Out[Word] = Values[Word]; }
		return Words;
	}

	/**
	 * One texel of a clear value in a WebGPU texture format (bFloat: the values are float bits, else integers). Returns
	 * the texel's bytes, 0 for a format this does not encode.
	 */
	int32 ClearTexel(WGPUTextureFormat Format, const uint32 (&V)[4], bool bFloat, uint8 (&Out)[16])
	{
		// RHIClearUAVFloat/RHIClearUAVUint semantics (as D3D): a float clear of an integer
		// format converts each float to the integer (truncated, then cut to the format's bits); a uint clear of a float, unorm
		// or packed format writes each integer's low bits as they are
		auto F = [&V](int32 I) { return FMath::AsFloat(V[I]); };
		auto Int = [&V, bFloat](int32 I) -> uint32 { return bFloat ? uint32(FMath::TruncToInt64(FMath::Clamp(FMath::AsFloat(V[I]), -2147483648.0f, 4294967040.0f))) : V[I]; };
		// a float clear of a normalized format: clamped to the format's range in float (so the conversion to an integer cannot
		// overflow; a NaN clamps to the top of the range), then rounded to the nearest step, as D3D's UAV clears
		auto Norm = [&F](int32 I, float Lo, float Steps) { return FMath::RoundToInt(FMath::Clamp(F(I), Lo, 1.0f) * Steps); };
		auto Unorm8 = [&V, &Norm, bFloat](int32 I) { return bFloat ? uint8(Norm(I, 0.0f, 255.0f)) : uint8(V[I]); };
		// a float clear of a 16-bit float format rounds toward zero, as D3D's UAV clears (0.8499 is 0x3acc there, 0x3acd rounded
		// to nearest): the RHI clear tests compare the bytes. Subnormal halves truncate too; beyond the half range the largest
		// finite half; infinities stay infinite and NaNs stay NaNs (as the typed-buffer twin clears, WebGPUTypedBuffers.cpp)
		auto HalfTowardZero = [](float Value) -> uint16
		{
			const uint32 Bits = FMath::AsUInt(Value);
			const uint32 Sign = (Bits >> 16) & 0x8000;
			const uint32 Exponent = (Bits >> 23) & 0xff;
			const uint32 Mantissa = Bits & 0x7fffff;
			if (Exponent == 0xff)
			{
				return uint16(Sign | 0x7c00 | (Mantissa ? 0x200 | (Mantissa >> 13) : 0));
			}
			const int32 HalfExponent = int32(Exponent) - 127 + 15;
			if (HalfExponent >= 31)
			{
				return uint16(Sign | 0x7bff);
			}
			if (HalfExponent <= 0)
			{
				return HalfExponent < -10 || Exponent == 0 ? uint16(Sign) : uint16(Sign | ((Mantissa | 0x800000) >> (14 - HalfExponent)));
			}
			return uint16(Sign | (uint32(HalfExponent) << 10) | (Mantissa >> 13));
		};
		auto Half = [&V, &F, &HalfTowardZero, bFloat](int32 I) { return bFloat ? HalfTowardZero(F(I)) : uint16(V[I]); };
		auto Snorm8 = [&V, &Norm, bFloat](int32 I) { return bFloat ? uint8(int8(Norm(I, -1.0f, 127.0f))) : uint8(V[I]); };
		auto Unorm16 = [&V, &Norm, bFloat](int32 I) { return bFloat ? uint16(Norm(I, 0.0f, 65535.0f)) : uint16(V[I]); };
		auto Snorm16 = [&V, &Norm, bFloat](int32 I) { return bFloat ? uint16(int16(Norm(I, -1.0f, 32767.0f))) : uint16(V[I]); };
		auto Put32 = [&Out](int32 At, uint32 Value) { FMemory::Memcpy(Out + At, &Value, 4); };
		auto Put16 = [&Out](int32 At, uint16 Value) { FMemory::Memcpy(Out + At, &Value, 2); };
		switch (Format)
		{
		case WGPUTextureFormat_R32Float: Put32(0, V[0]); return 4;   // float bits for a float clear, the integer's bits for a uint one
		case WGPUTextureFormat_R32Uint: case WGPUTextureFormat_R32Sint: Put32(0, Int(0)); return 4;
		case WGPUTextureFormat_RG32Float: Put32(0, V[0]); Put32(4, V[1]); return 8;
		case WGPUTextureFormat_RG32Uint: case WGPUTextureFormat_RG32Sint: Put32(0, Int(0)); Put32(4, Int(1)); return 8;
		case WGPUTextureFormat_RGBA32Float: for (int32 I = 0; I < 4; ++I) { Put32(I * 4, V[I]); } return 16;
		case WGPUTextureFormat_RGBA32Uint: case WGPUTextureFormat_RGBA32Sint: for (int32 I = 0; I < 4; ++I) { Put32(I * 4, Int(I)); } return 16;
		case WGPUTextureFormat_R16Float: Put16(0, Half(0)); return 2;
		case WGPUTextureFormat_RG16Float: Put16(0, Half(0)); Put16(2, Half(1)); return 4;
		case WGPUTextureFormat_RGBA16Float: for (int32 I = 0; I < 4; ++I) { Put16(I * 2, Half(I)); } return 8;
		case WGPUTextureFormat_R16Uint: case WGPUTextureFormat_R16Sint: Put16(0, uint16(Int(0))); return 2;
		case WGPUTextureFormat_RG16Uint: case WGPUTextureFormat_RG16Sint: Put16(0, uint16(Int(0))); Put16(2, uint16(Int(1))); return 4;
		case WGPUTextureFormat_RGBA16Uint: case WGPUTextureFormat_RGBA16Sint: for (int32 I = 0; I < 4; ++I) { Put16(I * 2, uint16(Int(I))); } return 8;
		case WGPUTextureFormat_R8Unorm: Out[0] = Unorm8(0); return 1;
		case WGPUTextureFormat_RG8Unorm: Out[0] = Unorm8(0); Out[1] = Unorm8(1); return 2;
		case WGPUTextureFormat_RGBA8Unorm: for (int32 I = 0; I < 4; ++I) { Out[I] = Unorm8(I); } return 4;
		case WGPUTextureFormat_BGRA8Unorm: Out[0] = Unorm8(2); Out[1] = Unorm8(1); Out[2] = Unorm8(0); Out[3] = Unorm8(3); return 4;
		case WGPUTextureFormat_R8Uint: case WGPUTextureFormat_R8Sint: Out[0] = uint8(Int(0)); return 1;
		case WGPUTextureFormat_RG8Uint: case WGPUTextureFormat_RG8Sint: Out[0] = uint8(Int(0)); Out[1] = uint8(Int(1)); return 2;
		case WGPUTextureFormat_RGBA8Uint: case WGPUTextureFormat_RGBA8Sint: for (int32 I = 0; I < 4; ++I) { Out[I] = uint8(Int(I)); } return 4;
		case WGPUTextureFormat_R8Snorm: Out[0] = Snorm8(0); return 1;
		case WGPUTextureFormat_RG8Snorm: Out[0] = Snorm8(0); Out[1] = Snorm8(1); return 2;
		case WGPUTextureFormat_RGBA8Snorm: for (int32 I = 0; I < 4; ++I) { Out[I] = Snorm8(I); } return 4;
		// the 16-bit normalized formats where the device has them (texture-formats-tier1); without them these pixel formats are
		// stored as float textures and clear through the float cases above
		case WGPUTextureFormat_R16Unorm: Put16(0, Unorm16(0)); return 2;
		case WGPUTextureFormat_RG16Unorm: Put16(0, Unorm16(0)); Put16(2, Unorm16(1)); return 4;
		case WGPUTextureFormat_RGBA16Unorm: for (int32 I = 0; I < 4; ++I) { Put16(I * 2, Unorm16(I)); } return 8;
		case WGPUTextureFormat_R16Snorm: Put16(0, Snorm16(0)); return 2;
		case WGPUTextureFormat_RG16Snorm: Put16(0, Snorm16(0)); Put16(2, Snorm16(1)); return 4;
		case WGPUTextureFormat_RGBA16Snorm: for (int32 I = 0; I < 4; ++I) { Put16(I * 2, Snorm16(I)); } return 8;
		case WGPUTextureFormat_RGB10A2Uint:
			Put32(0, (Int(0) & 0x3FFu) | ((Int(1) & 0x3FFu) << 10) | ((Int(2) & 0x3FFu) << 20) | ((Int(3) & 0x3u) << 30));
			return 4;
		case WGPUTextureFormat_RG11B10Ufloat:
			Put32(0, bFloat ? FFloat3Packed(FLinearColor(F(0), F(1), F(2))).v : ((V[0] & 0x7FFu) | ((V[1] & 0x7FFu) << 11) | ((V[2] & 0x3FFu) << 22)));
			return 4;
		case WGPUTextureFormat_RGB10A2Unorm:
		{
			auto Unorm = [&Norm](int32 I, int32 Max) { return uint32(Norm(I, 0.0f, float(Max))); };
			Put32(0, bFloat ? (Unorm(0, 1023) | (Unorm(1, 1023) << 10) | (Unorm(2, 1023) << 20) | (Unorm(3, 3) << 30))
				: ((V[0] & 0x3FFu) | ((V[1] & 0x3FFu) << 10) | ((V[2] & 0x3FFu) << 20) | ((V[3] & 0x3u) << 30)));
			return 4;
		}
		default:
			return 0;
		}
	}

	/** A texture UAV's mip (its slices, or its depth for a 3D texture) set to the clear value with a buffer-to-texture copy */
	bool ClearTextureUAV(FRHIUnorderedAccessView* UAVRHI, const uint32 (&Values)[4], bool bFloat)
	{
		FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(UAVRHI->GetTexture()->GetTextureBaseRHI());
		const FRHITextureDesc& Desc = Texture->GetDesc();
		const FRHIViewDesc::FTextureUAV::FViewInfo Info = UAVRHI->GetDesc().Texture.UAV.GetViewInfo(Texture);
		WGPUTexture Object = Texture->GetTexture();
		const WGPUTextureFormat Format = Texture->StorageFormat != WGPUTextureFormat_Undefined ? Texture->StorageFormat : Texture->Format;
		uint8 Texel[16] = {};
		const int32 TexelBytes = Object ? ClearTexel(Format, Values, bFloat, Texel) : 0;
		if (TexelBytes == 0)
		{
			return false;
		}
		const uint32 Width = FMath::Max<uint32>(uint32(Desc.Extent.X) >> Info.MipLevel, 1u);
		const uint32 Height = FMath::Max<uint32>(uint32(Desc.Extent.Y) >> Info.MipLevel, 1u);
		// ArrayRange counts whole cubes only for a cube or cube-array view; a 2DArray view of a
		// cube texture counts faces already
		const bool bCubeView = Info.Dimension == FRHIViewDesc::EDimension::TextureCube || Info.Dimension == FRHIViewDesc::EDimension::TextureCubeArray;
		const uint32 Depth = Desc.IsTexture3D() ? FMath::Max<uint32>(uint32(Desc.Depth) >> Info.MipLevel, 1u)
			: uint32(Info.ArrayRange.Num) * (bCubeView ? 6u : 1u);
		const uint32 FirstLayer = Desc.IsTexture3D() ? 0u : uint32(Info.ArrayRange.First) * (bCubeView ? 6u : 1u);
		const uint32 RowPitch = Align(Width * uint32(TexelBytes), 256u);
		bool bZero = true;
		for (int32 I = 0; I < TexelBytes; ++I) { bZero &= Texel[I] == 0; }
		// The copy goes in chunks of rows of at most 32 MiB (and the device's buffer limit), not
		// one staging buffer of the whole mip range; a zero clear's buffer is not mapped at all (WebGPU zero-fills buffers)
		const uint64 MaxChunk = FMath::Min<uint64>(32ull << 20, GWebGPU.Limits.maxBufferSize ? GWebGPU.Limits.maxBufferSize : (256ull << 20));
		const uint32 RowsPerChunk = uint32(FMath::Clamp<uint64>(MaxChunk / RowPitch, 1ull, uint64(Height)));
		EndPassIfOpen();
		EnsureEncoder();
		WGPUBuffer ZeroSource = nullptr;
		for (uint32 Layer = 0; Layer < Depth; ++Layer)
		{
			for (uint32 Row = 0; Row < Height; Row += RowsPerChunk)
			{
				const uint32 Rows = FMath::Min(RowsPerChunk, Height - Row);
				WGPUBuffer Source = ZeroSource;
				if (!Source)
				{
					WGPUBufferDescriptor BufferDesc = WGPU_BUFFER_DESCRIPTOR_INIT;
					BufferDesc.size = uint64(RowPitch) * RowsPerChunk;
					BufferDesc.usage = WGPUBufferUsage_CopySrc;
					// the texel's rows, written without the web bindings' wasm-heap copy of the mapping
					Source = bZero ? wgpuDeviceCreateBuffer(GWebGPU.Device, &BufferDesc)
						: WebGPUCreateBufferWithPattern(WGPUBufferUsage_CopySrc, BufferDesc.size, Texel, uint32(TexelBytes), Width * uint32(TexelBytes), RowPitch);
					if (!Source)
					{
						// only the zero clear's plain buffer (the pattern helper never returns without one); not expected, as
						// WebGPU returns no buffer only for a buffer mapped at creation
						LowLevelFatalError(TEXT("WebGPU: no buffer for a plain copy source of %llu bytes (a texture UAV clear)"), uint64(BufferDesc.size));
					}
					ZeroSource = Source;   // every chunk copies the same rows of texels: one buffer serves them all
				}
				WGPUTexelCopyBufferInfo From = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
				From.buffer = Source;
				From.layout.bytesPerRow = RowPitch;
				From.layout.rowsPerImage = Rows;
				WGPUTexelCopyTextureInfo To = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
				To.texture = Object;
				To.mipLevel = Info.MipLevel;
				To.origin = { 0, Row, FirstLayer + Layer };
				const WGPUExtent3D Extent = { Width, Rows, 1 };
				wgpuCommandEncoderCopyBufferToTexture(Exec().Encoder, &From, &To, &Extent);
			}
		}
		if (ZeroSource)
		{
			wgpuBufferRelease(ZeroSource);   // the encoder keeps it until the copies ran
		}
		return true;
	}

	void ClearUAV(FRHIUnorderedAccessView* UAVRHI, const uint32 (&Values)[4], const TCHAR* Kind)
	{
		if (!UAVRHI->IsBuffer() && UAVRHI->GetTexture())
		{
			// Texture UAV clears (the global distance field's page tables, DFAO history, Lumen, GPU particles' grids and render
			// targets, the mobile tier's profile textures). The clear copies the texel from a buffer, so it needs no storage support
			const bool bFloat = FCString::Strcmp(Kind, TEXT("Float")) == 0;
			GWebGPUExecutor.Enqueue([UAV = TRefCountPtr<FRHIUnorderedAccessView>(UAVRHI), P0 = Values[0], P1 = Values[1], P2 = Values[2], P3 = Values[3], bFloat]() mutable
			{
				const uint32 P[4] = { P0, P1, P2, P3 };
				if (!ClearTextureUAV(UAV, P, bFloat))
				{
					static TSet<FName> Warned;
					const FName Name = UAV->GetTexture()->GetName();
					if (!Warned.Contains(Name))
					{
						Warned.Add(Name);
						UE_LOGF(LogWebGPU, Warning, "RHIClearUAV on a texture (%ls) of a format the clear does not encode: left as it was", *Name.ToString());
					}
				}
				DeferRelease(UAV);
			});
			return;
		}
		if (!UAVRHI->IsBuffer())
		{
			static TSet<FName> Warned;
			const FName Name = UAVRHI->GetTexture() ? UAVRHI->GetTexture()->GetName() : NAME_None;
			if (!Warned.Contains(Name))
			{
				Warned.Add(Name);
				UE_LOGF(LogWebGPU, Warning, "RHIClearUAV%ls on a texture (%ls) is not implemented: left as it was", Kind, *Name.ToString());
			}
			return;
		}
		uint32 Pattern[4];
		const int32 Words = ClearPattern(UAVRHI, Values, Pattern);
		if (Words == 0)
		{
			const bool bFloat = FCString::Strcmp(Kind, TEXT("Float")) == 0;
			GWebGPUExecutor.Enqueue([UAV = TRefCountPtr<FRHIUnorderedAccessView>(UAVRHI), P0 = Values[0], P1 = Values[1], P2 = Values[2], P3 = Values[3], bFloat]() mutable
			{
				const uint32 P[4] = { P0, P1, P2, P3 };
				ClearNarrowBufferUAV(UAV, P, bFloat);
				DeferRelease(UAV);
			});
			return;
		}
		GWebGPUExecutor.Enqueue([UAV = TRefCountPtr<FRHIUnorderedAccessView>(UAVRHI), P0 = Pattern[0], P1 = Pattern[1], P2 = Pattern[2], P3 = Pattern[3], Words]() mutable
		{
			const uint32 P[4] = { P0, P1, P2, P3 };
			ClearBufferUAV(UAV, P, Words);
			DeferRelease(UAV);
		});
	}
}

void FWebGPUCommandContext::RHIClearUAVFloat(FRHIUnorderedAccessView* UnorderedAccessViewRHI, const FVector4f& Values)
{
	const uint32 Bits[4] = { FMath::AsUInt(Values.X), FMath::AsUInt(Values.Y), FMath::AsUInt(Values.Z), FMath::AsUInt(Values.W) };
	ClearUAV(UnorderedAccessViewRHI, Bits, TEXT("Float"));
}

void FWebGPUCommandContext::RHIClearUAVUint(FRHIUnorderedAccessView* UnorderedAccessViewRHI, const FUintVector4& Values)
{
	const uint32 Words[4] = { Values.X, Values.Y, Values.Z, Values.W };
	ClearUAV(UnorderedAccessViewRHI, Words, TEXT("Uint"));
}

// An occlusion query needs the pass begun (the engine begins a query before the
// draw it measures, and a lazy pass begins at its first draw)
void UE::WebGPU::BeginPendingLazyPass()
{
	if (GLazyPass.bActive)
	{
		BeginLazyPass();
	}
	else
	{
		ResumeEndedPass();
	}
}
