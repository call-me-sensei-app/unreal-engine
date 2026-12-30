// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Draw submission counters (WebGPUStats.h).

#include "WebGPUStats.h"
#include "WebGPUQueries.h"
#include "Misc/CommandLine.h"

namespace UE::WebGPU
{
	std::atomic<uint64> FSubmitStats::Counters[uint8(EStat::Num)];

	namespace
	{
		// Submit-to-callback latency: the callback runs on the executor (WebGPUExecutorCallbackMode); atomic, as the report reads
		// them at frame end
		std::atomic<uint64> DoneCount{0}, DoneSumUs{0}, DoneMaxUs{0};
		uint32 LastReportFrame = 0;
		bool bStarted = false;
		struct FUploadSource { uint64 Calls = 0, Bytes = 0; };
		TMap<FString, FUploadSource> GUploads;   // executor
	}

	TSet<const void*> GSubmitResources;   // executor
	struct FViewWeight { uint32 View = 0, Texture = 0; };
	TMap<const void*, FViewWeight> GViewWeights;   // executor
	TSet<const void*> GScopeViews;                 // executor
	bool bInScope = false;

	void FSubmitStats::AddResource(const void* Handle)
	{
		GSubmitResources.Add(Handle);
		if (bInScope)
		{
			GScopeViews.Add(Handle);
		}
	}

	void FSubmitStats::RegisterView(const void* View, uint32 ViewSubresources, uint32 TextureSubresources)
	{
		if (Enabled())
		{
			GViewWeights.Add(View, { ViewSubresources, TextureSubresources });
		}
	}

	TSet<const void*> GPassArgBuffers;   // executor

	void FSubmitStats::NoteIndirectDraw(const void* ArgsBuffer)
	{
		if (Enabled())
		{
			GPassArgBuffers.Add(ArgsBuffer);   // DrawsIndirect is counted at the draw
		}
	}

	void FSubmitStats::EndIndirectPass()
	{
		if (GPassArgBuffers.Num())
		{
			Add(EStat::IndirectPasses);
			Add(EStat::IndirectPassArgBuffers, uint64(GPassArgBuffers.Num()));
			GPassArgBuffers.Reset();
		}
	}

	void FSubmitStats::BeginScope()
	{
		if (Enabled())
		{
			GScopeViews.Reset();
			bInScope = true;
		}
	}

	void FSubmitStats::EndScope()
	{
		if (!Enabled() || !bInScope)
		{
			return;
		}
		uint64 Weight = 0;
		for (const void* Handle : GScopeViews)
		{
			if (const FViewWeight* Found = GViewWeights.Find(Handle)) { Weight += Found->View; }
		}
		Add(EStat::Scopes);
		Add(EStat::ScopeViewSubresources, Weight);
		GScopeViews.Reset();
		bInScope = false;
	}

	void FSubmitStats::AddUpload(const FString& Name, uint64 Bytes)
	{
		FUploadSource& Source = GUploads.FindOrAdd(Name);
		++Source.Calls;
		Source.Bytes += Bytes;
	}

	int32 FSubmitStats::Interval()
	{
		static const int32 N = []() { int32 Value = 0; FParse::Value(FCommandLine::Get(), TEXT("WebGPUStats="), Value); return FMath::Max(Value, 0); }();
		return N;
	}

	const FSubmitLevers& SubmitLevers()
	{
		static const FSubmitLevers Levers = []()
		{
			FSubmitLevers Out;
			FString List;
			if (FParse::Value(FCommandLine::Get(), TEXT("WebGPUSubmit="), List, false) && List != TEXT("all"))
			{
				TArray<FString> Names;
				List.ParseIntoArray(Names, TEXT(","));
				Out.bRingBatch = Names.Contains(TEXT("ring"));
				Out.bStateFilter = Names.Contains(TEXT("state"));
				Out.bBindGroupCache = Names.Contains(TEXT("bgcache"));
				Out.bUniformRing = Names.Contains(TEXT("ubring"));
				Out.bUniformInPlace = Names.Contains(TEXT("ubinplace"));
				Out.bDirectTables = Names.Contains(TEXT("srt"));
				Out.bFoldState = Names.Contains(TEXT("fold"));
				Out.bMergePasses = Names.Contains(TEXT("merge"));
				Out.bSkipSameUniforms = Names.Contains(TEXT("ubsame"));
				Out.bBatchUniformRing = Names.Contains(TEXT("ubbatch"));
				Out.bVolatileArena = Names.Contains(TEXT("vbarena"));
				Out.bPipelineKeyMemo = Names.Contains(TEXT("pipekey"));
				Out.bClosureLog = Names.Contains(TEXT("qarena"));
				Out.bStageSkip = Names.Contains(TEXT("stageskip"));
				Out.bLazyClears = Names.Contains(TEXT("lazyclear"));
				Out.bMergeComputePasses = Names.Contains(TEXT("cpmerge"));
			}
			UE_LOGF(LogWebGPU, Display, "WebGPU submission levers: ring %d, state %d, bgcache %d, ubring %d, ubinplace %d, srt %d, fold %d, merge %d, ubsame %d, ubbatch %d, vbarena %d, pipekey %d, qarena %d, stageskip %d, lazyclear %d, cpmerge %d", int32(Out.bRingBatch), int32(Out.bStateFilter), int32(Out.bBindGroupCache), int32(Out.bUniformRing), int32(Out.bUniformInPlace), int32(Out.bDirectTables), int32(Out.bFoldState), int32(Out.bMergePasses), int32(Out.bSkipSameUniforms), int32(Out.bBatchUniformRing), int32(Out.bVolatileArena), int32(Out.bPipelineKeyMemo), int32(Out.bClosureLog), int32(Out.bStageSkip), int32(Out.bLazyClears), int32(Out.bMergeComputePasses));
			return Out;
		}();
		return Levers;
	}

	void FSubmitStats::OnSubmitted()
	{
		Add(EStat::Submits);
		// Distinct buffers and views this submission used (Dawn tracks and validates each at submit)
		const uint64 Distinct = uint64(GSubmitResources.Num());
		uint64 ViewWeight = 0, TextureWeight = 0;
		for (const void* Handle : GSubmitResources)
		{
			if (const FViewWeight* Found = GViewWeights.Find(Handle)) { ViewWeight += Found->View; TextureWeight += Found->Texture; }
		}
		Add(EStat::SubmitViewSubresources, ViewWeight);
		Add(EStat::SubmitTextureSubresources, TextureWeight);
		Add(EStat::SubmitResources, Distinct);
		if (Counters[uint8(EStat::SubmitResourcesMax)].load(std::memory_order_relaxed) < Distinct)
		{
			Counters[uint8(EStat::SubmitResourcesMax)].store(Distinct, std::memory_order_relaxed);
		}
		GSubmitResources.Reset();
		if (!Enabled())
		{
			return;
		}
		// native Dawn delivers it only while the executor pumps events: this async count keeps it pumping until it ran
		GWebGPUExecutor.BeginAsync();
		WGPUQueueWorkDoneCallbackInfo Callback = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
		Callback.mode = WebGPUExecutorCallbackMode();   // runs on the executor (WebGPUPrivate.h)
		Callback.userdata1 = new double(FPlatformTime::Seconds());
		Callback.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void* User1, void*)
		{
			double* Start = static_cast<double*>(User1);
			const uint64 Us = uint64((FPlatformTime::Seconds() - *Start) * 1.0e6);
			delete Start;
			DoneCount.fetch_add(1);
			DoneSumUs.fetch_add(Us);
			uint64 Max = DoneMaxUs.load();
			while (Us > Max && !DoneMaxUs.compare_exchange_weak(Max, Us)) {}
			GWebGPUExecutor.EndAsync();
		};
		wgpuQueueOnSubmittedWorkDone(GWebGPU.Queue, Callback);
	}

	void ReportUploads(uint32 Frame, uint32 Frames)
	{
		if (GUploads.Num() == 0)
		{
			return;
		}
		uint64 Calls = 0, Bytes = 0;
		for (const TPair<FString, FUploadSource>& Pair : GUploads) { Calls += Pair.Value.Calls; Bytes += Pair.Value.Bytes; }
		GUploads.ValueSort([](const FUploadSource& A, const FUploadSource& B) { return A.Bytes > B.Bytes; });
		FString Top;
		int32 Count = 0;
		for (const TPair<FString, FUploadSource>& Pair : GUploads)
		{
			if (Count++ == 12) { break; }
			Top += FString::Printf(TEXT(" %s=%.1f/%.1fKB"), *Pair.Key.Replace(TEXT(" "), TEXT("_")), double(Pair.Value.Calls) / Frames, double(Pair.Value.Bytes) / 1024.0 / Frames);
		}
		UE_LOGF(LogWebGPU, Display, "WEBGPU_UPLOADS frame=%u frames=%u writes=%.1f kb=%.1f sources=%d top (per frame, calls/KB):%ls", Frame, Frames,
			double(Calls) / Frames, double(Bytes) / 1024.0 / Frames, GUploads.Num(), *Top);
		GUploads.Reset();
	}

	void FSubmitStats::MaybeReport()
	{
		if (!Enabled())
		{
			return;
		}
		const uint32 Frame = GFrameNumberRenderThread;
		if (!bStarted)
		{
			bStarted = true;
			LastReportFrame = Frame;
			for (std::atomic<uint64>& Counter : Counters) { Counter.store(0); }
			return;
		}
		if (Frame < LastReportFrame || Frame - LastReportFrame > 1000000)
		{
			LastReportFrame = Frame;   // The frame counter restarts (shutdown sets it to ~0)
			return;
		}
		const uint32 Frames = Frame - LastReportFrame;
		if (Frames < uint32(Interval()))
		{
			return;
		}
		LastReportFrame = Frame;
		ReportUploads(Frame, Frames);
		ReportOcclusion(Frame, Frames);
		uint64 V[uint8(EStat::Num)];
		for (int32 Index = 0; Index < int32(EStat::Num); ++Index)
		{
			V[Index] = Counters[Index].exchange(0);
		}
		const uint64 Done = DoneCount.exchange(0);
		const uint64 DoneSum = DoneSumUs.exchange(0);
		const uint64 DoneMax = DoneMaxUs.exchange(0);
		auto PerFrame = [&](EStat Stat) { return double(V[uint8(Stat)]) / Frames; };
#if PLATFORM_WASM
		static const bool bXRay = FParse::Param(FCommandLine::Get(), TEXT("WebGPUXRay"));
		if (bXRay)
		{
			printf("WEBGPU_XRAY_FRAME frame=%u draws=%.1f dispatches=%.1f passes=%.1f submits=%.1f bg_created=%.1f bg_reused=%.1f compute_passes=%.1f dispatches_merged=%.1f dispatches_indirect=%.1f gather_copies=%.1f gather_kb=%.1f draw_ms=%.2f group_ms=%.2f buffers_created=%.1f textures_created=%.1f views_created=%.1f submit_res=%.1f done_ms=%.1f slot_allocs=%.1f slot_fallbacks=%.1f slot_same=%.1f\n",
				Frame, PerFrame(EStat::Draws), PerFrame(EStat::Dispatches), PerFrame(EStat::Passes), PerFrame(EStat::Submits),
				PerFrame(EStat::BindGroupsCreated), PerFrame(EStat::BindGroupsReused), PerFrame(EStat::ComputePasses),
				PerFrame(EStat::DispatchesMerged), PerFrame(EStat::DispatchesIndirect), PerFrame(EStat::GatherCopies), PerFrame(EStat::GatherBytes) / 1024.0,
				PerFrame(EStat::DrawMicros) / 1000.0, PerFrame(EStat::GroupMicros) / 1000.0,
				PerFrame(EStat::BuffersCreated), PerFrame(EStat::TexturesCreated), PerFrame(EStat::ViewsCreated), PerFrame(EStat::SubmitResources),
				Done ? double(DoneSum) / 1000.0 / Done : 0.0,
				PerFrame(EStat::SlotAllocs), PerFrame(EStat::SlotFallbacks), PerFrame(EStat::SlotWritesSkipped));
			fflush(stdout);
		}
#endif
		UE_LOGF(LogWebGPU, Display,
			"WEBGPU_FRAME frame=%u frames=%u draws=%.1f skipped=%.1f dispatches=%.1f passes=%.1f submits=%.1f"
			" bg_created=%.1f bg_reused=%.1f bg_sets=%.1f bg_sets_skipped=%.1f pipeline_sets=%.1f"
			" vb_sets=%.1f vb_skipped=%.1f ib_sets=%.1f ib_skipped=%.1f"
			" ring_allocs=%.1f ring_kb=%.1f ring_writes=%.1f ub_created=%.1f ub_inplace=%.1f ub_same=%.1f ub_kb=%.1f buffer_writes=%.1f zero_standins=%.1f padded_copies=%.1f"
			" draw_ms=%.2f group_ms=%.2f commands=%.1f shader_params=%.1f ub_fills=%.1f passes_merged=%.1f stage_built=%.1f stage_same=%.1f stage_same_but_offsets=%.1f stage_skipped=%.1f"
			" passes_drawless=%.1f clears_folded=%.1f clear_passes=%.1f compute_passes=%.1f dispatches_merged=%.1f dispatches_indirect=%.1f draws_indirect=%.1f gather_copies=%.1f gather_kb=%.1f buffers_created=%.1f textures_created=%.1f views_created=%.1f submit_resources=%.1f submit_resources_max=%llu submit_view_subres=%.1f submit_texture_subres=%.1f scopes=%.1f scope_view_subres=%.1f staging_copies=%.1f indirect_passes=%.1f indirect_pass_args=%.1f"
			" done_n=%llu done_mean_ms=%.1f done_max_ms=%.1f",
			Frame, Frames, PerFrame(EStat::Draws), PerFrame(EStat::DrawsSkipped), PerFrame(EStat::Dispatches), PerFrame(EStat::Passes), PerFrame(EStat::Submits),
			PerFrame(EStat::BindGroupsCreated), PerFrame(EStat::BindGroupsReused), PerFrame(EStat::BindGroupSets), PerFrame(EStat::BindGroupSetsSkipped), PerFrame(EStat::PipelineSets),
			PerFrame(EStat::VertexBufferSets), PerFrame(EStat::VertexBufferSetsSkipped), PerFrame(EStat::IndexBufferSets), PerFrame(EStat::IndexBufferSetsSkipped),
			PerFrame(EStat::RingAllocs), PerFrame(EStat::RingBytes) / 1024.0, PerFrame(EStat::RingWrites), PerFrame(EStat::UniformBuffersCreated), PerFrame(EStat::UniformBuffersInPlace), PerFrame(EStat::UniformBuffersSame),
			PerFrame(EStat::UniformBufferBytes) / 1024.0, PerFrame(EStat::BufferWrites), PerFrame(EStat::ZeroStandins), PerFrame(EStat::PaddedCopies),
			PerFrame(EStat::DrawMicros) / 1000.0, PerFrame(EStat::GroupMicros) / 1000.0, PerFrame(EStat::Commands), PerFrame(EStat::ShaderParameterCalls), PerFrame(EStat::UniformBufferFills), PerFrame(EStat::PassesMerged), PerFrame(EStat::StageBuilt), PerFrame(EStat::StageSame), PerFrame(EStat::StageSameButOffsets), PerFrame(EStat::StageSkipped),
			PerFrame(EStat::PassesDrawless), PerFrame(EStat::ClearsFolded), PerFrame(EStat::ClearPasses), PerFrame(EStat::ComputePasses), PerFrame(EStat::DispatchesMerged), PerFrame(EStat::DispatchesIndirect), PerFrame(EStat::DrawsIndirect),
			PerFrame(EStat::GatherCopies), PerFrame(EStat::GatherBytes) / 1024.0,
			PerFrame(EStat::BuffersCreated), PerFrame(EStat::TexturesCreated), PerFrame(EStat::ViewsCreated), PerFrame(EStat::SubmitResources), (unsigned long long)V[uint8(EStat::SubmitResourcesMax)],
			PerFrame(EStat::SubmitViewSubresources), PerFrame(EStat::SubmitTextureSubresources), PerFrame(EStat::Scopes), PerFrame(EStat::ScopeViewSubresources), PerFrame(EStat::StagingCopies), PerFrame(EStat::IndirectPasses), PerFrame(EStat::IndirectPassArgBuffers),
			(unsigned long long)Done, Done ? double(DoneSum) / 1000.0 / Done : 0.0, double(DoneMax) / 1000.0);
		// Render bundles (r.WebGPU.RenderBundles) and stable uniform slots (r.WebGPU.StableUniformSlots)
		UE_LOGF(LogWebGPU, Display,
			"WEBGPU_BUNDLE frame=%u frames=%u segments=%.1f direct_draws=%.1f bundle_draws=%.1f executes=%.1f created=%.1f dropped=%.1f"
			" slot_allocs=%.1f slot_fallbacks=%.1f slot_replaced=%.1f slot_same=%.1f slot_kb=%.1f slot_writes=%.1f",
			Frame, Frames, PerFrame(EStat::BundleSegments), PerFrame(EStat::BundleDirectDraws), PerFrame(EStat::BundleDraws), PerFrame(EStat::BundleExecutes),
			PerFrame(EStat::BundlesCreated), PerFrame(EStat::BundlesDropped), PerFrame(EStat::SlotAllocs), PerFrame(EStat::SlotFallbacks), PerFrame(EStat::SlotReplaced),
			PerFrame(EStat::SlotWritesSkipped), PerFrame(EStat::SlotBytes) / 1024.0, PerFrame(EStat::SlotWrites));
		// Depth-stencil copies (WebGPUDepthAspectCopy.h): the whole-texture aspect copy and the copy for depth attached writable
		// because read-only depth fails (r.WebGPU.WritableDepth)
		UE_LOGF(LogWebGPU, Display, "WEBGPU_DEPTH_COPIES frame=%u frames=%u copies=%.1f kb=%.1f stand_in_bindings=%.1f forced_merges_refused=%.1f",
			Frame, Frames, PerFrame(EStat::DepthCopies), PerFrame(EStat::DepthCopyBytes) / 1024.0, PerFrame(EStat::DepthStandIns),
			PerFrame(EStat::ForcedMergesRefused));
	}
}
