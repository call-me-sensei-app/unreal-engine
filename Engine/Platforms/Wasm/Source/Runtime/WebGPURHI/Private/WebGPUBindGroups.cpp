// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Bind groups and resource tables: the stage's bindings resolved into a layout signature, a layout
// and entries; storage-format shader variants. Split out of WebGPUCommands.cpp unchanged.

#include "WebGPUBindGroups.h"
#include "ShaderParameterMacros.h"
#include "ShaderParameterMetadata.h"
#include "WebGPUStats.h"
#include "WebGPUDebugDump.h"
#include "WebGPUDepthAspectCopy.h"
#include "WebGPURenderBundles.h"
#include "RHIStaticStates.h"
#include "HAL/IConsoleManager.h"
#include "Misc/Crc.h"
#include "Hash/CityHash.h"
#include "Misc/CommandLine.h"

using namespace UE::WebGPU;

int32 WebGPUDynamicUniformsPerStageInUse()
{
	return SubmitLevers().bBindGroupCache ? GWebGPU.DynamicUniformsPerStage : 0;
}

namespace
{
	/** The texture and view a texture or SRV binding resolves to */
	bool ResolveTextureBinding(FRHIResource* Resource, const FWebGPUShaderBinding& Binding, WGPUTextureView& OutView, EWebGPUSampleType& OutType, WGPUBuffer& OutBuffer, uint64& OutOffset, uint64& OutSize,
		FWebGPUShaderData* ComputeShader = nullptr, FStageGroup* ComputeGroup = nullptr)
	{
		OutView = nullptr;
		OutBuffer = nullptr;
		if (!Resource)
		{
			return false;
		}
		if (Resource->GetType() == RRT_ShaderResourceView)
		{
			FRHIShaderResourceView* SRV = static_cast<FRHIShaderResourceView*>(Resource);
			const FRHIViewDesc& Desc = SRV->GetDesc();
			if (Desc.IsBuffer())
			{
				FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(SRV->GetBuffer());
				const FRHIViewDesc::FBufferSRV::FViewInfo Info = Desc.Buffer.SRV.GetViewInfo(Buffer);
				// a compute stage reading a narrow typed view with another element width than the format's (a Buffer<float4> of an R8
				// view) reads a window at its own stride; draws and every other view keep the twin below
				if (ComputeGroup && Info.BufferType == FRHIViewDesc::EBufferType::Typed && Info.Format != PF_Unknown
					&& GPixelFormats[Info.Format].BlockBytes != 4 * GPixelFormats[Info.Format].NumComponents)
				{
					FWebGPUTypedWindow Window;
					if (WebGPUComputeTypedWindow(Buffer, Info.Format, Info.OffsetInBytes, Info.SizeInBytes,
						WebGPUShaderElementComponents(ComputeShader, Binding.Group, Binding.Binding), Window, OutBuffer, OutOffset, OutSize))
					{
						ComputeGroup->TypedWindows.Add(MoveTemp(Window));
						return true;
					}
				}
				// Typed views read as structured buffers of their shader type (ShaderFormatWGSL): exact only for 32-bit components.
				// a narrower format binds the buffer's expanded twin (WebGPUTypedBuffers.cpp)
				if (Info.BufferType == FRHIViewDesc::EBufferType::Typed && Info.Format != PF_Unknown
					&& GPixelFormats[Info.Format].BlockBytes != 4 * GPixelFormats[Info.Format].NumComponents
					&& WebGPUExpandedTypedView(Buffer, Info.Format, Info.OffsetInBytes, Info.SizeInBytes, OutBuffer, OutOffset, OutSize))
				{
					return true;
				}
				if (Info.BufferType == FRHIViewDesc::EBufferType::Typed && Info.Format != PF_Unknown
					&& GPixelFormats[Info.Format].BlockBytes != 4 * GPixelFormats[Info.Format].NumComponents)
				{
					static TSet<FName> Warned;   // By buffer, with its name (which buffer the shader misreads)
					if (!Warned.Contains(Buffer->GetName()))
					{
						Warned.Add(Buffer->GetName());
						UE_LOGF(LogWebGPU, Warning, "Typed buffer view of format %ls (buffer %ls, %u bytes) is read as 32-bit components (WebGPU has no typed buffers)",
							GPixelFormats[Info.Format].Name, *Buffer->GetName().ToString(), uint32(Buffer->GetSize()));
					}
				}
				OutBuffer = Buffer->Buffer;
				OutOffset = Info.OffsetInBytes;
				// Storage bindings cover whole 4-byte words (a 16-bit typed view of one element is 2 bytes); buffers are allocated
				// in words, so the rounded range stays inside. They also cover one 16-byte element at least: a typed view is a
				// runtime array of vec4 in WGSL, whose minimum binding size is 16; FNullVertexBuffer's R8G8B8A8 view of a float3 was
				// 12 bytes and failed validation ("bound with size 12 ... is too small", the DebugViewModes tests)
				OutSize = FMath::Min<uint64>(FMath::Max<uint64>(Align(uint64(Info.SizeInBytes), 4), 16), Buffer->AllocatedSize > OutOffset ? Buffer->AllocatedSize - OutOffset : 0);
				return true;
			}
			FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(SRV->GetTexture()->GetTextureBaseRHI());
			const FRHIViewDesc::FTextureSRV::FViewInfo Info = Desc.Texture.SRV.GetViewInfo(Texture);
			const bool bDepth = WebGPUGetFormat(Texture->GetDesc().Format).bDepth;
			// A stencil-plane view of a depth-stencil texture (SceneStencil, CustomDepth's stencil,
			// PF_X24_G8, the mobile stencil reads) reads the stencil aspect as uint; its depth aspect would not match the shader's
			// texture_2d<u32> ("supported sample types ... (Uint)")
			const bool bStencil = WebGPUGetFormat(Texture->GetDesc().Format).bStencil && Info.Plane == ERHITexturePlane::Stencil;
			OutView = Texture->GetView(Info.MipRange.First, Info.MipRange.Num, Info.ArrayRange.First * (Texture->GetDesc().IsTextureCube() ? 6 : 1),
				Info.ArrayRange.Num * (Texture->GetDesc().IsTextureCube() ? 6 : 1), ViewDimension(Binding.Dimension),
				bStencil ? WGPUTextureAspect_StencilOnly : (bDepth ? WGPUTextureAspect_DepthOnly : WGPUTextureAspect_All));
			OutType = bStencil ? EWebGPUSampleType::Uint : Texture->SampleType;
			return true;
		}
		if (FWebGPUTexture* Texture = AsTexture(Resource))
		{
			if (!Texture->bIsBackBuffer)
			{
				Texture->GetTexture(); // creates the object when the use reaches the executor before the queued create
			}
			if (!Texture->Texture && !Texture->bIsBackBuffer)
			{
				// A texture with no GPU object (seen after sg.ShadowQuality changed mid-run): the stand-in binds instead of
				// the access violation in Dawn, and the name says which one
				static TSet<FName> Warned;
				if (!Warned.Contains(Texture->GetName()))
				{
					Warned.Add(Texture->GetName());
					UE_LOGF(LogWebGPU, Error, "Texture %p %ls (type %d, %ls %dx%d, %d mips) is bound with no GPU texture", Texture, *Texture->GetName().ToString(),
						int32(Resource->GetType()), GPixelFormats[Texture->GetDesc().Format].Name, Texture->GetDesc().Extent.X, Texture->GetDesc().Extent.Y,
						int32(Texture->GetDesc().NumMips));
				}
				return false;
			}
			const bool bDepth = WebGPUGetFormat(Texture->GetDesc().Format).bDepth;
			OutView = Texture->GetView(0, Texture->GetDesc().NumMips, 0, 0xFFFF, ViewDimension(Binding.Dimension), bDepth ? WGPUTextureAspect_DepthOnly : WGPUTextureAspect_All);
			OutType = Texture->SampleType;
			return true;
		}
		return false;
	}

	/** A 1x1 black texture view of the given shape, for a binding the engine left unbound (WebGPU rejects missing entries) */
	WGPUTextureView DummyView(EWebGPUTextureDim Dim, EWebGPUSampleType Type, bool bMultisampled)
	{
		FExecState& S = Exec();
		const uint32 Key = uint32(Dim) | (uint32(Type) << 8) | (uint32(bMultisampled) << 16);
		if (WGPUTextureView* Found = S.DummyViews.Find(Key))
		{
			return *Found;
		}
		WGPUTextureFormat Format = WGPUTextureFormat_RGBA8Unorm;
		uint32 Bytes = 4;
		switch (Type)
		{
		case EWebGPUSampleType::Depth: Format = WGPUTextureFormat_Depth32Float; break;
		case EWebGPUSampleType::Sint: Format = WGPUTextureFormat_R32Sint; break;
		case EWebGPUSampleType::Uint: Format = WGPUTextureFormat_R32Uint; break;
		// An unfilterable-float slot keeps RGBA8Unorm: an unfilterable-float binding accepts it, and it reads transparent black
		// (0,0,0,0) as the float slots' stand-in and a D3D12 null view do; R32Float would read alpha 1
		case EWebGPUSampleType::UnfilterableFloat: Format = WGPUTextureFormat_RGBA8Unorm; break;
		default: break;
		}
		const bool bCube = Dim == EWebGPUTextureDim::Cube || Dim == EWebGPUTextureDim::CubeArray;
		WGPUTextureDescriptor Desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
		Desc.dimension = Dim == EWebGPUTextureDim::D3 ? WGPUTextureDimension_3D : (Dim == EWebGPUTextureDim::D1 ? WGPUTextureDimension_1D : WGPUTextureDimension_2D);
		Desc.size = { 1, 1, bCube ? 6u : 1u };
		Desc.format = Format;
		Desc.mipLevelCount = 1;
		Desc.sampleCount = bMultisampled ? 4 : 1;
		Desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst | (bMultisampled || Type == EWebGPUSampleType::Depth ? WGPUTextureUsage_RenderAttachment : 0);
		WGPUTexture Texture = wgpuDeviceCreateTexture(GWebGPU.Device, &Desc);
		if (!bMultisampled && Type != EWebGPUSampleType::Depth)
		{
			static const uint8 Zero[256 * 6] = {};
			WGPUTexelCopyTextureInfo Destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			Destination.texture = Texture;
			WGPUTexelCopyBufferLayout Layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
			Layout.bytesPerRow = 256;
			Layout.rowsPerImage = 1;
			WGPUExtent3D Extent = { 1, 1, bCube ? 6u : 1u };
			wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Zero, Bytes + 256 * ((bCube ? 6 : 1) - 1), &Layout, &Extent);
		}
		WGPUTextureViewDescriptor ViewDesc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		ViewDesc.dimension = ViewDimension(Dim);
		ViewDesc.arrayLayerCount = bCube ? 6 : 1;
		ViewDesc.mipLevelCount = 1;
		WGPUTextureView View = wgpuTextureCreateView(Texture, &ViewDesc);
		S.DummyViews.Add(Key, View);
		return View;
	}

	WGPUTextureSampleType LayoutSampleType(EWebGPUSampleType Declared, EWebGPUSampleType Actual, bool bMultisampled)
	{
		if (Declared == EWebGPUSampleType::Depth) { return WGPUTextureSampleType_Depth; }
		if (Declared == EWebGPUSampleType::Sint) { return WGPUTextureSampleType_Sint; }
		if (Declared == EWebGPUSampleType::Uint) { return WGPUTextureSampleType_Uint; }
		// A depth or unfilterable texture behind a float declaration: unfilterable-float (A.5). So is every multisampled float
		// texture: WebGPU rejects a multisampled binding of sample type float (multisampled textures are only read with
		// textureLoad), which invalidated the layout of the mobile MSAA HDR custom resolve and dropped its draws
		if (bMultisampled || Actual == EWebGPUSampleType::Depth || Actual == EWebGPUSampleType::UnfilterableFloat || Declared == EWebGPUSampleType::UnfilterableFloat)
		{
			return WGPUTextureSampleType_UnfilterableFloat;
		}
		return WGPUTextureSampleType_Float;
	}

	/** The WGSL texel format name of a storage texture format (WebGPU's storage-capable formats) */
	const TCHAR* WgslTexelName(WGPUTextureFormat Format)
	{
		switch (Format)
		{
		case WGPUTextureFormat_RGBA8Unorm: return TEXT("rgba8unorm");
		case WGPUTextureFormat_RGBA8Snorm: return TEXT("rgba8snorm");
		case WGPUTextureFormat_RGBA8Uint: return TEXT("rgba8uint");
		case WGPUTextureFormat_RGBA8Sint: return TEXT("rgba8sint");
		case WGPUTextureFormat_BGRA8Unorm: return TEXT("bgra8unorm");
		case WGPUTextureFormat_RGBA16Uint: return TEXT("rgba16uint");
		case WGPUTextureFormat_RGBA16Sint: return TEXT("rgba16sint");
		case WGPUTextureFormat_RGBA16Float: return TEXT("rgba16float");
		case WGPUTextureFormat_R32Uint: return TEXT("r32uint");
		case WGPUTextureFormat_R32Sint: return TEXT("r32sint");
		case WGPUTextureFormat_R32Float: return TEXT("r32float");
		case WGPUTextureFormat_RG32Uint: return TEXT("rg32uint");
		case WGPUTextureFormat_RG32Sint: return TEXT("rg32sint");
		case WGPUTextureFormat_RG32Float: return TEXT("rg32float");
		case WGPUTextureFormat_RGBA32Uint: return TEXT("rgba32uint");
		case WGPUTextureFormat_RGBA32Sint: return TEXT("rgba32sint");
		case WGPUTextureFormat_RGBA32Float: return TEXT("rgba32float");
		// texture-formats-tier1 storage formats
		case WGPUTextureFormat_R8Unorm: return TEXT("r8unorm");
		case WGPUTextureFormat_R8Snorm: return TEXT("r8snorm");
		case WGPUTextureFormat_R8Uint: return TEXT("r8uint");
		case WGPUTextureFormat_R8Sint: return TEXT("r8sint");
		case WGPUTextureFormat_RG8Unorm: return TEXT("rg8unorm");
		case WGPUTextureFormat_RG8Snorm: return TEXT("rg8snorm");
		case WGPUTextureFormat_RG8Uint: return TEXT("rg8uint");
		case WGPUTextureFormat_RG8Sint: return TEXT("rg8sint");
		case WGPUTextureFormat_R16Uint: return TEXT("r16uint");
		case WGPUTextureFormat_R16Sint: return TEXT("r16sint");
		case WGPUTextureFormat_R16Float: return TEXT("r16float");
		case WGPUTextureFormat_RG16Uint: return TEXT("rg16uint");
		case WGPUTextureFormat_RG16Sint: return TEXT("rg16sint");
		case WGPUTextureFormat_RG16Float: return TEXT("rg16float");
		case WGPUTextureFormat_R16Unorm: return TEXT("r16unorm");
		case WGPUTextureFormat_RG16Unorm: return TEXT("rg16unorm");
		case WGPUTextureFormat_RGBA16Unorm: return TEXT("rgba16unorm");
		case WGPUTextureFormat_RGB10A2Uint: return TEXT("rgb10a2uint");
		case WGPUTextureFormat_RGB10A2Unorm: return TEXT("rgb10a2unorm");
		case WGPUTextureFormat_RG11B10Ufloat: return TEXT("rg11b10ufloat");
		default: return nullptr;
		}
	}

	/** A zeroed uniform block for bindings the engine left without data (created zeroed, never written) */
	constexpr uint32 ZeroUniformSize = 65536;
	WGPUBuffer ZeroUniform()
	{
		static WGPUBuffer Buffer = nullptr;
		if (!Buffer)
		{
			WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
			Desc.size = ZeroUniformSize;
			Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage;
			Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
		}
		return Buffer;
	}

	/**
	 * The upload ring with its writes batched: allocations copy into a CPU shadow of the chunk, and one queue write per
	 * chunk goes out before the context's submit (the old ring wrote each allocation: one JS call and one IPC message each)
	 */
	class FBatchedRing
	{
	public:
		void Allocate(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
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
				FChunk& Chunk = Chunks.AddDefaulted_GetRef();
				Chunk.Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
				Chunk.Shadow.SetNumZeroed(int32(ChunkSize));
			}
			FChunk& Chunk = Chunks[ChunkIndex];
			FMemory::Memcpy(Chunk.Shadow.GetData() + Offset, Data, Size);
			OutBuffer = Chunk.Buffer;
			OutOffset = Offset;
			Offset += Aligned;
			Chunk.Used = Offset;
		}

		void FlushAndReset()
		{
			int32 UsedChunks = 0;
			for (FChunk& Chunk : Chunks)
			{
				if (Chunk.Used)
				{
					wgpuQueueWriteBuffer(GWebGPU.Queue, Chunk.Buffer, 0, Chunk.Shadow.GetData(), size_t(Chunk.Used));
					FSubmitStats::NoteUpload([]() { return FString(TEXT("ring:batched")); }, Chunk.Used);
					FSubmitStats::Add(EStat::RingWrites);
					Chunk.Used = 0;
					++UsedChunks;
				}
			}
			// Reclaim excess spike chunks after sustained low usage to avoid pinning transient upload peaks.
			if (Chunks.Num() > 1 && UsedChunks <= 1)
			{
				if (++IdleExcessFlushes >= 120)
				{
					for (int32 Index = 1; Index < Chunks.Num(); ++Index)
					{
						if (Chunks[Index].Buffer)
						{
							UE::WebGPU::ForgetBindGroupsUsing(Chunks[Index].Buffer);
							WebGPUDeferDestroy(Chunks[Index].Buffer);
						}
					}
					Chunks.SetNum(1, EAllowShrinking::Yes);
					IdleExcessFlushes = 0;
				}
			}
			else
			{
				IdleExcessFlushes = 0;
			}
			ChunkIndex = 0;
			Offset = 0;
		}

	private:
#if PLATFORM_WASM
		static constexpr uint64 ChunkSize = 512 * 1024;
#else
		static constexpr uint64 ChunkSize = 4 * 1024 * 1024;
#endif
		struct FChunk { WGPUBuffer Buffer = nullptr; TArray<uint8> Shadow; uint64 Used = 0; };
		TArray<FChunk> Chunks;
		int32 ChunkIndex = 0;
		uint64 Offset = 0;
		int32 IdleExcessFlushes = 0;
	};
	FBatchedRing GBatchedRing;

	/**
	 * Single-frame and single-draw uniform buffers in one ring instead of a buffer each. A
	 * queue write is ordered after every submit before it, so a slot can be reused once the ring wraps: about 100 KB a frame
	 * at the site leaves dozens to over a hundred frames between a slot's write and its reuse, against at most a few frames
	 * between a write and the submit that reads it.
	 */
#if PLATFORM_WASM
	constexpr uint64 UniformRingSize = 4 * 1024 * 1024;
#else
	constexpr uint64 UniformRingSize = 16 * 1024 * 1024;
#endif
	WGPUBuffer GUniformRing = nullptr;
	uint64 GUniformRingOffset = 0;
	uint64 GUniformRingSinceFrame = 0;
	// Slots written since the last flush, one contiguous run of the ring from GUniformPendingBase
	TArray<uint8> GUniformPending;
	uint64 GUniformPendingBase = 0;

	void FlushUniformPending()
	{
		if (GUniformPending.Num())
		{
			wgpuQueueWriteBuffer(GWebGPU.Queue, GUniformRing, GUniformPendingBase, GUniformPending.GetData(), size_t(GUniformPending.Num()));
			FSubmitStats::Add(EStat::BufferWrites);
			FSubmitStats::NoteUpload([]() { return FString(TEXT("ubring:batched")); }, GUniformPending.Num());
			GUniformPending.Reset();
		}
	}   // bytes written since the context's last submit: past the ring's size, a slot was reused unread

	/**
	 * Stable uniform slots (r.WebGPU.StableUniformSlots). A single-frame uniform buffer takes the n-th slot of its layout for
	 * the frame, and the packed globals the n-th slot of their shader stage, in a buffer of their own: the same draw sequence
	 * then binds the same offsets every frame, which render bundles need (a bundle fixes its dynamic offsets) and which lets
	 * bind groups with fixed offsets be cached. The ring hands out new offsets every frame instead.
	 * Slots are written into a CPU copy and go up at the submit in coalesced runs; a slot whose bytes did not change is not
	 * written. The ordinals restart at the first submit after the frame's end: every slot handed out before went up with that
	 * submit, and queue writes are ordered with submits, so the next frame may write them again. A buffer filled before that
	 * restart and bound after it is placed again from its constants (RefreshUniformSlot). When the slots are full, the ring.
	 */
	TAutoConsoleVariable<int32> CVarStableUniformSlots(
		TEXT("r.WebGPU.StableUniformSlots"), -1,
		TEXT("1: bindings that repeat from frame to frame: single-frame uniform buffers and packed shader globals take per-layout")
		TEXT(" slots (the uniform ring gives new offsets every frame), samplers are shared by descriptor, and a multi-frame uniform")
		TEXT(" buffer updated while bound alternates with a spare; render bundles (r.WebGPU.RenderBundles) need it to repeat.")
		TEXT(" 0: off. -1 (default): on for the mobile feature level (forward and deferred), off on the desktop tier, where it")
		TEXT(" measured no gain yet"),
		ECVF_Default);
#if PLATFORM_WASM
	constexpr uint64 SlotBufferSize = 2 * 1024 * 1024;
#else
	constexpr uint64 SlotBufferSize = 8 * 1024 * 1024;
#endif
	WGPUBuffer GSlotBuffer = nullptr;
	TArray<uint8> GSlotShadow;
	uint64 GSlotTop = 0;
	struct FSlotList
	{
		TArray<uint64> Offsets;
		int32 Next = 0;
	};
	TMap<TPair<uint64, uint64>, FSlotList> GSlots;   // by (key, aligned slot size): exact, so slots of another size never mix
	TArray<TPair<uint64, uint64>> GSlotDirty;   // (offset, size) written since the last flush
	uint32 GSlotEpoch = 1;
	bool GSlotRestartPending = false;

	void FlushUniformSlots()
	{
		if (GSlotDirty.Num())
		{
			GSlotDirty.Sort([](const TPair<uint64, uint64>& A, const TPair<uint64, uint64>& B) { return A.Key < B.Key; });
			uint64 RunStart = GSlotDirty[0].Key;
			uint64 RunEnd = RunStart + GSlotDirty[0].Value;
			auto WriteRun = [](uint64 Start, uint64 End)
			{
				wgpuQueueWriteBuffer(GWebGPU.Queue, GSlotBuffer, Start, GSlotShadow.GetData() + Start, size_t(End - Start));
				FSubmitStats::Add(EStat::BufferWrites);
				FSubmitStats::Add(EStat::SlotWrites);
				FSubmitStats::Add(EStat::SlotBytes, End - Start);
				FSubmitStats::NoteUpload([]() { return FString(TEXT("ubslots:batched")); }, End - Start);
			};
			for (int32 Index = 1; Index < GSlotDirty.Num(); ++Index)
			{
				const TPair<uint64, uint64>& Dirty = GSlotDirty[Index];
				if (Dirty.Key <= RunEnd + 1024)   // short gaps go up with the run: fewer queue writes
				{
					RunEnd = FMath::Max(RunEnd, Dirty.Key + Dirty.Value);
					continue;
				}
				WriteRun(RunStart, RunEnd);
				RunStart = Dirty.Key;
				RunEnd = Dirty.Key + Dirty.Value;
			}
			WriteRun(RunStart, RunEnd);
			GSlotDirty.Reset();
		}
		if (GSlotRestartPending)
		{
			GSlotRestartPending = false;
			++GSlotEpoch;
			for (TPair<TPair<uint64, uint64>, FSlotList>& Pair : GSlots) { Pair.Value.Next = 0; }
		}
	}

	bool UniformSlotWrite(uint64 Key, const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
	{
		if (!StableBindingsEnabled())
		{
			return false;
		}
		if (!GSlotBuffer)
		{
			WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
			Desc.size = SlotBufferSize;
			Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst | (BufferDumpsEnabled() ? WGPUBufferUsage_CopySrc : WGPUBufferUsage_None);   // Trace dumps copy from it
			GSlotBuffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
#if !PLATFORM_WASM
			GSlotShadow.SetNumZeroed(int32(SlotBufferSize));
#endif
		}
		const uint64 Aligned = Align(uint64(FMath::Max<uint32>(Size, 16)), uint64(256));
		FSlotList& List = GSlots.FindOrAdd(TPair<uint64, uint64>(Key, Aligned));
		if (List.Next >= List.Offsets.Num())
		{
			// each slot keeps room for a whole 64 KB block past it, as the ring's do
			if (GSlotTop + Aligned + 65536 > SlotBufferSize)
			{
				FSubmitStats::Add(EStat::SlotFallbacks);
				return false;
			}
			List.Offsets.Add(GSlotTop);
			GSlotTop += Aligned;
#if PLATFORM_WASM
			if (uint64(GSlotShadow.Num()) < GSlotTop)
			{
				const uint64 NewShadowSize = FMath::Min<uint64>(SlotBufferSize, Align(GSlotTop, uint64(128 * 1024)));
				GSlotShadow.SetNumZeroed(int32(NewShadowSize));
			}
#endif
		}
		const uint64 Offset = List.Offsets[List.Next++];
		FSubmitStats::Add(EStat::SlotAllocs);
		const uint64 Written = Align(uint64(Size), uint64(16));
		uint8* Slot = GSlotShadow.GetData() + Offset;
		if (FMemory::Memcmp(Slot, Data, Size) == 0)
		{
			FSubmitStats::Add(EStat::SlotWritesSkipped);   // the buffer already holds these bytes
		}
		else
		{
			FMemory::Memcpy(Slot, Data, Size);
			FMemory::Memzero(Slot + Size, size_t(Written - Size));
			GSlotDirty.Add({ Offset, Written });
		}
		OutBuffer = GSlotBuffer;
		OutOffset = Offset;
		return true;
	}

	uint64 UniformSlotKey(const FWebGPUUniformBuffer* UniformBuffer)
	{
		return uint64(UniformBuffer->GetLayout().GetHash()) | (uint64(UniformBuffer->GetLayout().ConstantBufferSize) << 32);
	}

	/** The packed globals: a ring slot, or the n-th stable slot of the shader stage */
	void GlobalsAllocate(const FWebGPUShaderData* Shader, int32 Stage, const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
	{
		const uint64 Key = HashCombineFast(uint64(uintptr_t(Shader)), uint64(Stage) | (1ull << 63));
		if (!UniformSlotWrite(Key, Data, Size, OutBuffer, OutOffset))
		{
			RingAllocate(Data, Size, OutBuffer, OutOffset);
		}
	}

	bool IsSlotBuffer(WGPUBuffer Buffer)
	{
		return Buffer && Buffer == GSlotBuffer;
	}

	/** Bind groups kept across draws and frames, keyed by their layout and entries */
	struct FCachedGroup
	{
		WGPUBindGroup BindGroup = nullptr;
		TArray<uint64, TInlineAllocator<128>> Words;   // the layout, then six words per entry (binding, buffer, offset, size, sampler, view)
		uint32 LastUsedFrame = 0;
	};
	TMap<uint64, FCachedGroup> GGroupCache;
	TMap<WGPUBindGroup, uint64> GGroupKeys;   // cached group -> its key (render bundles' miss reasons, DescribeGroupChange)
	TMap<const void*, TSet<uint64>> GGroupUsers;   // handle -> cache keys of the groups that bind it
	uint32 GLastEviction = 0;

	/** What the draw being traced binds (-WebGPUTraceDump) */
	struct FTraceWindow { WGPUBuffer Buffer; FString Name; uint64 Offset; uint32 Size; };
	TArray<FTraceWindow> GTraceWindows;
	TArray<FString> GTraceTextures;
	int32 GTraceDrawIndex = 0;
	FString GTracePass;

	/** Groups unused for this many render frames are released */
#if PLATFORM_WASM
	constexpr uint32 GroupMaxAgeFrames = 30;
	constexpr uint32 GroupEvictInterval = 15;
	constexpr int32 GroupCacheHardCap = 4096;
#else
	constexpr uint32 GroupMaxAgeFrames = 300;
	constexpr uint32 GroupEvictInterval = 120;
	constexpr int32 GroupCacheHardCap = 65536;
#endif

	template <typename TFunc>
	void ForEachGroupHandle(const TArray<uint64, TInlineAllocator<128>>& Words, TFunc&& Func)
	{
		for (int32 Index = 1; Index + 6 <= Words.Num(); Index += 6)
		{
			for (int32 Field : { 1, 4, 5 })
			{
				if (Words[Index + Field])
				{
					Func(reinterpret_cast<const void*>(uintptr_t(Words[Index + Field])));
				}
			}
		}
	}

	/** Drops a cached group and its key from every handle's set; the group is released after the next submit */
	void RemoveGroup(uint64 Key)
	{
		UE::WebGPU::BumpBindings();
		FCachedGroup Removed;
		if (!GGroupCache.RemoveAndCopyValue(Key, Removed))
		{
			return;
		}
		ForEachGroupHandle(Removed.Words, [Key](const void* Handle)
		{
			if (TSet<uint64>* Users = GGroupUsers.Find(Handle))
			{
				Users->Remove(Key);
				if (Users->IsEmpty()) { GGroupUsers.Remove(Handle); }
			}
		});
		UE::WebGPU::ForgetBundlesUsing(Removed.BindGroup);   // its handle may come back as another group
		GGroupKeys.Remove(Removed.BindGroup);
		Exec().FrameBindGroups.Add(Removed.BindGroup);
	}

	void EvictOldGroups()
	{
		const uint32 Frame = GFrameNumberRenderThread;
		if (Frame - GLastEviction < GroupEvictInterval)
		{
			return;
		}
		GLastEviction = Frame;
		TArray<uint64> Old;
		for (const TPair<uint64, FCachedGroup>& Pair : GGroupCache)
		{
			if (Frame - Pair.Value.LastUsedFrame > GroupMaxAgeFrames) { Old.Add(Pair.Key); }
		}
		for (uint64 Key : Old) { RemoveGroup(Key); }
	}
}

namespace
{
	/**
	 * The resources a shader takes through its uniform buffers' tables, decoded once per shader from its
	 * resource table (ApplyResourceTables decoded the token streams and copied every resource into the stage's maps on every
	 * draw, 14 % of the executor's time). A slot packs kind (4 bits), bind index, buffer index and resource index (16 each).
	 */
	enum class ESlotKind : uint64 { Texture = 0, Sampler = 1, UAV = 2 };

	void BuildResourceSlots(FWebGPUShaderData* Shader)
	{
		Shader->bResourceSlotsBuilt = true;
		Shader->ResourceSlots.Reset();
		const FRHIShader* RHIShader = Shader->RHIShader;
		if (!RHIShader)
		{
			return;
		}
		const FShaderResourceTable& SRT = RHIShader->GetShaderResourceTable();
		uint32 Bits = SRT.ResourceTableBits;
		while (Bits)
		{
			const int32 BufferIndex = FMath::CountTrailingZeros(Bits);
			Bits &= Bits - 1;
			auto Add = [&](const TArray<uint32>& Map, ESlotKind Kind)
			{
				if (!Map.IsValidIndex(BufferIndex) || Map[BufferIndex] == 0)
				{
					return;
				}
				for (int32 Offset = Map[BufferIndex]; Map.IsValidIndex(Offset) && int32(FRHIResourceTableEntry::GetUniformBufferIndex(Map[Offset])) == BufferIndex; ++Offset)
				{
					Shader->ResourceSlots.Add((uint64(Kind) << 60) | (uint64(FRHIResourceTableEntry::GetBindIndex(Map[Offset]) & 0xFFFF) << 32)
						| (uint64(BufferIndex & 0xFFFF) << 16) | uint64(FRHIResourceTableEntry::GetResourceIndex(Map[Offset]) & 0xFFFF));
				}
			};
			Add(SRT.TextureMap, ESlotKind::Texture);
			Add(SRT.ShaderResourceViewMap, ESlotKind::Texture);
			Add(SRT.SamplerMap, ESlotKind::Sampler);
			Add(SRT.UnorderedAccessViewMap, ESlotKind::UAV);
		}
	}

	/** The uniform buffer at a shader buffer index: its static slot's buffer when set, else the one bound there */
	FRHIUniformBuffer* StageUniformBuffer(FWebGPUShaderData* Shader, FStageBindings& Bindings, uint16 BufferIndex)
	{
		FExecState& S = Exec();
		if (Shader->RHIShader)
		{
			const TArray<FUniformBufferStaticSlot>& Slots = Shader->RHIShader->GetStaticSlots();
			if (Slots.IsValidIndex(BufferIndex))
			{
				const FUniformBufferStaticSlot Slot = Slots[BufferIndex];
				if (IsUniformBufferStaticSlotValid(Slot) && S.StaticUniformBuffers.IsValidIndex(Slot) && S.StaticUniformBuffers[Slot])
				{
					return S.StaticUniformBuffers[Slot].GetReference();
				}
			}
		}
		const TRefCountPtr<FRHIUniformBuffer>* Found = Bindings.UniformBuffers.Find(BufferIndex);
		return Found ? Found->GetReference() : nullptr;
	}

	/** The resource a binding takes from a uniform buffer's table (as ApplyResourceTables put it), else what the stage has bound */
	template <typename T>
	T* StageResource(FWebGPUShaderData* Shader, FStageBindings& Bindings, ESlotKind Kind, uint16 BindIndex, TMap<uint16, TRefCountPtr<T>>& Map)
	{
		if (SubmitLevers().bDirectTables)
		{
			for (const uint64 SlotWord : Shader->ResourceSlots)
			{
				if (ESlotKind(SlotWord >> 60) != Kind || uint16(SlotWord >> 32) != BindIndex)
				{
					continue;
				}
				if (FRHIUniformBuffer* UB = StageUniformBuffer(Shader, Bindings, uint16(SlotWord >> 16)))
				{
					const TArray<TRefCountPtr<FRHIResource>>& Table = UB->GetResourceTable();
					const int32 ResourceIndex = int32(SlotWord & 0xFFFF);
					if (Table.IsValidIndex(ResourceIndex) && Table[ResourceIndex])
					{
						return static_cast<T*>(Table[ResourceIndex].GetReference());
					}
				}
			}
		}
		const TRefCountPtr<T>* Found = Map.Find(BindIndex);
		return Found ? Found->GetReference() : nullptr;
	}
}

namespace UE::WebGPU
{
	/** Each created layout's entries, by signature (LayoutEntriesFor, LayoutFromEntries) */
	static TMap<uint32, TArray<WGPUBindGroupLayoutEntry>>& LayoutEntriesBySignature()
	{
		static TMap<uint32, TArray<WGPUBindGroupLayoutEntry>> Entries;
		return Entries;
	}

	/**
	 * The shader module for the storage texture formats actually bound (A.5): the WGSL names a texel format per storage
	 * texture, DXC guesses it from the HLSL type (float4 -> rgba32float); a different bound format gets a variant module with
	 * the declarations rewritten, cached per format set.
	 */
	WGPUShaderModule ModuleFor(FWebGPUShaderData* Shader, const FStageGroup& Group)
	{
		if (Group.StorageFormats.Num() == 0)
		{
			return Shader->ModuleNow();
		}
		uint32 Key = 0x57A6E;
		bool bChanged = false;
		for (const TPair<uint32, WGPUTextureFormat>& Pair : Group.StorageFormats)
		{
			Key = HashCombine(Key, HashCombine(Pair.Key, uint32(Pair.Value)));
		}
		if (WGPUShaderModule* Found = Shader->Variants.Find(Key))
		{
			return *Found;
		}
		// The source is split only for a format set not seen yet (it was split on every dispatch: 125 KB for each of the
		// proctex bake's GenerateCS)
		TArray<ANSICHAR> Scratch;
		const FString Source(Shader->Wgsl(Scratch, TEXT("storage formats")));
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines, false);
		for (FString& Line : Lines)
		{
			const int32 At = Line.Find(TEXT("texture_storage_"));
			if (At == INDEX_NONE)
			{
				continue;
			}
			for (const TPair<uint32, WGPUTextureFormat>& Pair : Group.StorageFormats)
			{
				if (!Line.Contains(FString::Printf(TEXT("@binding(%uu)"), Pair.Key)) && !Line.Contains(FString::Printf(TEXT("@binding(%u)"), Pair.Key)))
				{
					continue;
				}
				const TCHAR* Texel = WgslTexelName(Pair.Value);
				const int32 Open = Line.Find(TEXT("<"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At);
				const int32 Comma = Line.Find(TEXT(","), ESearchCase::CaseSensitive, ESearchDir::FromStart, Open);
				if (Texel && Open != INDEX_NONE && Comma != INDEX_NONE && Line.Mid(Open + 1, Comma - Open - 1).TrimStartAndEnd() != Texel)
				{
					Line = Line.Left(Open + 1) + Texel + Line.Mid(Comma);
					bChanged = true;
				}
			}
		}
		// The shader's own module only when no declaration changed: a shader whose bound formats always differ from DXC's
		// guess never needs it, and the browser parses and validates each module (Dawn trace: 185 modules, 2.3 s of the
		// GPU main thread before the compute drain)
		WGPUShaderModule Module = nullptr;
		if (!bChanged)
		{
			Module = Shader->ModuleNow();
		}
		else
		{
			const FTCHARToUTF8 Utf8(*FString::Join(Lines, TEXT("\n")));
			Module = Shader->CreateModule(FAnsiStringView(Utf8.Get(), Utf8.Length()), TEXT("storage-format variant"));
		}
		Shader->Variants.Add(Key, Module);
		return Module;
	}

	/** Static uniform buffers into the shader's buffer indices, then the resources inside its bound uniform buffers (A.4) */
	void ApplyResourceTables(FWebGPUShaderData* Shader, FStageBindings& Bindings)
	{
		FExecState& S = Exec();
		const FRHIShader* RHIShader = Shader->RHIShader;
		if (!RHIShader)
		{
			return;
		}
		const TArray<FUniformBufferStaticSlot>& Slots = RHIShader->GetStaticSlots();
		for (int32 BufferIndex = 0; BufferIndex < Slots.Num(); ++BufferIndex)
		{
			const FUniformBufferStaticSlot Slot = Slots[BufferIndex];
			if (IsUniformBufferStaticSlotValid(Slot) && S.StaticUniformBuffers.IsValidIndex(Slot) && S.StaticUniformBuffers[Slot])
			{
				SetBinding(Bindings.UniformBuffers, uint16(BufferIndex), S.StaticUniformBuffers[Slot]);
			}
		}

		const FShaderResourceTable& SRT = RHIShader->GetShaderResourceTable();
		uint32 Bits = SRT.ResourceTableBits;
		while (Bits)
		{
			const int32 BufferIndex = FMath::CountTrailingZeros(Bits);
			Bits &= Bits - 1;
			const TRefCountPtr<FRHIUniformBuffer>* Found = Bindings.UniformBuffers.Find(uint16(BufferIndex));
			if (Tracing())
			{
				UE_LOGF(LogWebGPU, Display, "TRACE     srt ub idx%d: %ls, %d resources, texture map %d", BufferIndex,
					(Found && Found->IsValid()) ? *(*Found)->GetLayout().GetDebugName() : TEXT("MISSING"),
					(Found && Found->IsValid()) ? (*Found)->GetResourceTable().Num() : -1,
					SRT.TextureMap.IsValidIndex(BufferIndex) ? int32(SRT.TextureMap[BufferIndex]) : -1);
			}
			if (!Found || !Found->IsValid())
			{
				continue;
			}
			const TArray<TRefCountPtr<FRHIResource>>& Resources = (*Found)->GetResourceTable();
			auto ForEach = [&](const TArray<uint32>& Map, auto&& Bind)
			{
				if (!Map.IsValidIndex(BufferIndex) || Map[BufferIndex] == 0)
				{
					return;
				}
				// The token stream of this buffer ends at the first token of another buffer (or the end-of-stream token)
				for (int32 Offset = Map[BufferIndex]; Map.IsValidIndex(Offset) && int32(FRHIResourceTableEntry::GetUniformBufferIndex(Map[Offset])) == BufferIndex; ++Offset)
				{
					const uint16 ResourceIndex = FRHIResourceTableEntry::GetResourceIndex(Map[Offset]);
					if (Resources.IsValidIndex(ResourceIndex) && Resources[ResourceIndex])
					{
						Bind(Resources[ResourceIndex].GetReference(), uint16(FRHIResourceTableEntry::GetBindIndex(Map[Offset])));
					}
				}
			};
			ForEach(SRT.TextureMap, [&](FRHIResource* Resource, uint16 Index) { SetBinding(Bindings.Textures, Index, Resource); });
			ForEach(SRT.ShaderResourceViewMap, [&](FRHIResource* Resource, uint16 Index) { SetBinding(Bindings.Textures, Index, Resource); });
			ForEach(SRT.SamplerMap, [&](FRHIResource* Resource, uint16 Index) { SetBinding(Bindings.Samplers, Index, static_cast<FRHISamplerState*>(Resource)); });
			ForEach(SRT.UnorderedAccessViewMap, [&](FRHIResource* Resource, uint16 Index) { SetBinding(Bindings.UAVs, Index, static_cast<FRHIUnorderedAccessView*>(Resource)); });
		}
	}

	// What BuildStageGroup read for each uniform binding, for the memo
	struct FUniformSource
	{
		uint16 BindingIndex;            // in Shader->View.Bindings
		int16 Dynamic;                  // its entry in Out.Dynamic
		uint8 Kind;                     // 0 a uniform buffer's own or ring storage, 1 a uniform view, 2 the packed globals
		const FRHIUniformBuffer* UB;    // kind 1, and a uniform buffer with resources: by identity
		WGPUBuffer Buffer;              // kind 0: the backing it must still have
		uint32 Size;
		bool bRing;
	};
	struct FStageRecord
	{
		TArray<FUniformSource, TInlineAllocator<8>> Sources;
		bool bEligible = false;
	};
	FStageRecord GStageRecord[2];
	FStageRecord* GRecording = nullptr;

	struct FStageMemo
	{
		FWebGPUShaderData* Shader = nullptr;
		uint64 Version = 0;
		FStageGroup Group;
		WGPUBindGroup BindGroup = nullptr;
		FStageRecord Record;
		bool bValid = false;
	};
	FStageMemo GStageMemo[2];

	/**
	 * (The roof's weathering streaks drew as hard-edged rectangles on the web and soft on PC, the same shot of the
	 * same material): one unfilterable texture in a stage (a depth view in a float slot, a 32-bit float format) made every sampler
	 * of that stage non-filtering, so the whole material sampled its textures point-filtered. WebGPU requires that only of the
	 * samplers that sample such a texture: which those are comes from the module's WGSL, the texture and sampler of each
	 * textureSample* / textureGather* call (Tint writes module-scope names; a call it cannot resolve keeps the old rule, all)
	 */
	const TArray<uint16>* SamplerPairs(FWebGPUShaderData* Shader)
	{
		if (Shader->PairsState != 0)
		{
			return Shader->PairsState > 0 ? &Shader->SamplerPairs : nullptr;
		}
		Shader->PairsState = -1;
		TArray<ANSICHAR> Scratch;
		const FAnsiString Source(Shader->Wgsl(Scratch, TEXT("sampler pairs")));
		const ANSICHAR* Code = *Source;
		// Leading comment lines (the cook's '// minify rejected: ...' note quotes WGSL) are not code
		while (Code[0] == '/' && Code[1] == '/')
		{
			const ANSICHAR* LineEnd = FCStringAnsi::Strchr(Code, '\n');
			Code = LineEnd ? LineEnd + 1 : Code + FCStringAnsi::Strlen(Code);
		}
		auto IsIdent = [](ANSICHAR C) { return FCharAnsi::IsAlnum(C) || C == '_'; };
		auto SkipSpace = [](const ANSICHAR* P) { while (*P == ' ' || *P == '\t' || *P == '\n' || *P == '\r') { ++P; } return P; };
		TMap<FAnsiString, uint8> Names;   // module-scope texture and sampler names: binding
		for (const ANSICHAR* At = FCStringAnsi::Strstr(Code, "@binding("); At; At = FCStringAnsi::Strstr(At, "@binding("))
		{
			At += 9;
			const int32 Number = FCStringAnsi::Atoi(At);
			const ANSICHAR* Var = FCStringAnsi::Strstr(At, "var");
			const ANSICHAR* End = FCStringAnsi::Strchr(At, ';');
			if (!Var || !End || Var > End || Var[3] == '<')
			{
				continue;   // a buffer (var<uniform> / var<storage>)
			}
			const ANSICHAR* Name = SkipSpace(Var + 3);
			const ANSICHAR* NameEnd = Name;
			while (IsIdent(*NameEnd)) { ++NameEnd; }
			Names.Add(FAnsiString::ConstructFromPtrSize(Name, int32(NameEnd - Name)), uint8(Number));
		}
		TArray<uint16> Pairs;
		for (const ANSICHAR* At = FCStringAnsi::Strstr(Code, "texture"); At; At = FCStringAnsi::Strstr(At + 1, "texture"))
		{
			if (At > Code && IsIdent(At[-1]))
			{
				continue;
			}
			const ANSICHAR* Fn = At + 7;
			const bool bSample = FCStringAnsi::Strncmp(Fn, "Sample", 6) == 0;
			const bool bGather = FCStringAnsi::Strncmp(Fn, "Gather", 6) == 0;
			if (!bSample && !bGather)
			{
				continue;
			}
			const ANSICHAR* P = Fn;
			while (IsIdent(*P)) { ++P; }
			if (FAnsiString::ConstructFromPtrSize(Fn, int32(P - Fn)).Contains("Compare"))
			{
				continue;   // a comparison sampler: never filtering-typed
			}
			P = SkipSpace(P);
			if (*P != '(')
			{
				continue;
			}
			// the first three arguments, as written (an identifier, or a gather's component)
			FAnsiString Args[3];
			int32 NumArgs = 0;
			int32 Depth = 0;
			const ANSICHAR* ArgStart = P + 1;
			for (++P; *P && NumArgs < 3; ++P)
			{
				if (*P == '(' || *P == '[') { ++Depth; }
				else if ((*P == ')' || *P == ']') && Depth > 0) { --Depth; }
				else if ((*P == ',' || *P == ')') && Depth == 0)
				{
					FAnsiString Arg = FAnsiString::ConstructFromPtrSize(ArgStart, int32(P - ArgStart));
					Arg.TrimStartAndEndInline();
					Args[NumArgs++] = MoveTemp(Arg);
					ArgStart = P + 1;
					if (*P == ')') { break; }
				}
			}
			const int32 First = bGather && NumArgs >= 3 && !Names.Contains(Args[0]) ? 1 : 0;
			const uint8* Texture = First + 1 < NumArgs ? Names.Find(Args[First]) : nullptr;
			const uint8* Sampler = First + 1 < NumArgs ? Names.Find(Args[First + 1]) : nullptr;
			if (!Texture || !Sampler)
			{
				return nullptr;   // a texture or sampler passed some other way: all samplers stay non-filtering
			}
			Pairs.AddUnique(uint16((uint32(*Sampler) << 8) | *Texture));
		}
		Shader->SamplerPairs = MoveTemp(Pairs);
		Shader->PairsState = 1;
		return &Shader->SamplerPairs;
	}

	/**
	 * The gathered binding of a compute stage (ShaderFormatWGSL's GatherReadOnlyStorageBuffers: more storage buffers than a
	 * stage may bind): a range of the gather buffer per dispatch, taken from its start again in each submission. The header,
	 * (word offset, word count) per gathered array, is a queue write, which lands before the submission that reads it; the
	 * arrays are copies the dispatch records outside its compute pass (FStageGroup::GatherCopies).
	 */
	WGPUBuffer GGatherBuffer = nullptr;
	uint64 GGatherSize = 0;
	uint64 GGatherUsed = 0;
	uint64 GGatherSerial = ~0ull;

	bool GatherAllocate(uint64 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
	{
		if (GGatherSerial != SubmitSerial())
		{
			GGatherSerial = SubmitSerial();
			GGatherUsed = 0;
		}
		const uint64 Aligned = Align(Size, uint64(256));   // minStorageBufferOffsetAlignment
		if (Aligned > GWebGPU.Limits.maxBufferSize)
		{
			return false;   // one dispatch's arrays need more than any buffer of the device holds
		}
		if (!GGatherBuffer || GGatherUsed + Aligned > GGatherSize)
		{
			// a fresh buffer, from its start: twice the old one (at least 1 MB, at least this dispatch), capped at the device's
			// largest buffer, which this dispatch fits
			const uint64 Wanted = FMath::Max<uint64>(FMath::RoundUpToPowerOfTwo64(FMath::Max<uint64>(Aligned, GGatherSize * 2)), 1ull << 20);
			const uint64 NewSize = FMath::Max<uint64>(FMath::Min<uint64>(Wanted, GWebGPU.Limits.maxBufferSize), Aligned);
			if (GGatherBuffer)
			{
				// commands already recorded keep the old buffer alive (released, not destroyed)
				ForgetBindGroupsUsing(GGatherBuffer);
				wgpuBufferRelease(GGatherBuffer);
			}
			WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
			Desc.label = WebGPUString("UEGatheredStorage");
			Desc.size = NewSize;
			Desc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
			GGatherBuffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
			GGatherSize = NewSize;
			GGatherUsed = 0;
		}
		OutBuffer = GGatherBuffer;
		OutOffset = GGatherUsed;
		GGatherUsed += Aligned;
		return true;
	}

	/** The WGSL variable a binding of the shader declares (`@binding(N) var<...> Name`), or "?" (for warnings only) */
	FString BindingVariableName(const FWebGPUShaderData* Shader, uint32 Binding)
	{
		TArray<ANSICHAR> Scratch;
		const FAnsiStringView Wgsl = Shader->Wgsl(Scratch, TEXT("binding names"));
		const FString Code(Wgsl.Len(), Wgsl.GetData());
		for (const FString& Key : { FString::Printf(TEXT("@binding(%u) var"), Binding), FString::Printf(TEXT("@binding(%uu) var"), Binding) })
		{
			int32 At = Code.Find(Key, ESearchCase::CaseSensitive);
			if (At == INDEX_NONE)
			{
				continue;
			}
			At += Key.Len();
			if (At < Code.Len() && Code[At] == TEXT('<'))
			{
				At = Code.Find(TEXT(">"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At) + 1;
			}
			while (At > 0 && At < Code.Len() && FChar::IsWhitespace(Code[At]))
			{
				++At;
			}
			int32 End = At;
			while (At > 0 && End < Code.Len() && (FChar::IsAlnum(Code[End]) || Code[End] == TEXT('_')))
			{
				++End;
			}
			if (End > At)
			{
				return Code.Mid(At, End - At);
			}
		}
		return TEXT("?");
	}

	/**
	 * WebGPU rejects a draw or dispatch whose read-write storage buffer binding shares its buffer with another binding of the
	 * same usage scope, which D3D, Vulkan and Metal allow: a read-only storage or uniform binding of the same buffer conflicts
	 * whatever the ranges (a buffer is one subresource of the scope), and another read-write binding where the byte ranges
	 * overlap ("writable storage buffer binding aliasing"). Such a draw or dispatch fails validation, its encoder becomes
	 * invalid, and the submit that holds it is dropped with every pass in it. Niagara binds one buffer to several read-write
	 * slots of a simulation dispatch: its global dummy UAVs to a data channel write DI's GPU and CPU buffers when it has
	 * nowhere to write, and to every side two write DIs of one script leave unused, and a channel's current-frame buffers to
	 * both of two write DIs that write that channel in one stage. True when the stage's group holds such a conflict: the
	 * caller skips that one draw or dispatch (for Niagara, the stage's whole simulation dispatch), so the submit survives,
	 * and an error names the shader and both bindings, once per shader and pair. Nothing is rebound, since the RHI cannot tell a don't-care dummy from real data. Within one
	 * stage's group: a conflict between a draw's vertex and pixel groups, or between draws of one render pass, is not caught
	 * here.
	 */
	struct FStorageAliasKey
	{
		FShaderHash Hash;         // the shader's compiled hash (stable, one per shader)
		UPTRINT Address = 0;      // the shader data's address, only for a shader without an RHI shader
		uint32 Binding = 0;
		uint32 Held = 0;
		bool operator==(const FStorageAliasKey& Other) const
		{
			return Hash == Other.Hash && Address == Other.Address && Binding == Other.Binding && Held == Other.Held;
		}
		friend uint32 GetTypeHash(const FStorageAliasKey& Key)
		{
			return HashCombine(HashCombine(GetTypeHash(Key.Hash), GetTypeHash(uint64(Key.Address))), HashCombine(Key.Binding, Key.Held));
		}
	};

	bool HasWritableStorageAlias(const FWebGPUShaderData* Shader, TConstArrayView<WGPUBindGroupLayoutEntry> Layouts, const FStageGroup& Group)
	{
		// The normal path: nothing to check without a read-write storage binding and a second buffer binding
		int32 NumWritable = 0, NumBuffers = 0;
		for (int32 Index = 0; Index < Group.Entries.Num(); ++Index)
		{
			NumBuffers += Group.Entries[Index].buffer ? 1 : 0;
			NumWritable += Group.Entries[Index].buffer && Layouts[Index].buffer.type == WGPUBufferBindingType_Storage ? 1 : 0;
		}
		if (NumWritable == 0 || NumBuffers < 2)
		{
			return false;
		}
		// The end of an entry's range; a whole-size binding reaches the end of its buffer
		auto End = [](const WGPUBindGroupEntry& Entry) { return Entry.size == WGPU_WHOLE_SIZE ? MAX_uint64 : Entry.offset + Entry.size; };
		bool bAlias = false;
		for (int32 Index = 0; Index < Group.Entries.Num(); ++Index)
		{
			const WGPUBindGroupEntry& Entry = Group.Entries[Index];
			if (Layouts[Index].buffer.type != WGPUBufferBindingType_Storage || !Entry.buffer)
			{
				continue;
			}
			for (int32 Other = 0; Other < Group.Entries.Num(); ++Other)
			{
				// The index tests come before Other indexes the arrays (PVS V781): a binding never conflicts with itself, and of two
				// read-write bindings only the later one reports their pair
				const bool bSelf = Other == Index;
				const bool bHeldEarlier = Other < Index;
				const WGPUBindGroupEntry& Held = Group.Entries[Other];
				const WGPUBufferBindingType HeldType = Layouts[Other].buffer.type;
				const bool bConflict = !bSelf && Held.buffer == Entry.buffer
					&& (HeldType == WGPUBufferBindingType_ReadOnlyStorage || HeldType == WGPUBufferBindingType_Uniform
						|| (HeldType == WGPUBufferBindingType_Storage && bHeldEarlier && Held.offset < End(Entry) && Entry.offset < End(Held)));
				if (!bConflict)
				{
					continue;
				}
				bAlias = true;
				// Once per shader and pair: the set grows only with distinct conflicts, so no shader's skip goes unreported
				static TSet<FStorageAliasKey> Logged;
				bool bLogged = false;
				Logged.Add({ Shader->RHIShader ? Shader->RHIShader->GetHash() : FShaderHash(), Shader->RHIShader ? UPTRINT(0) : UPTRINT(Shader),
					uint32(Entry.binding), uint32(Held.binding) }, &bLogged);
				if (!bLogged)
				{
					// The entry point, and the shader's name (where the build keeps shader names) and hash
					const FString EntryPoint(ANSI_TO_TCHAR(*Shader->EntryPoint));
					const FString Name = Shader->RHIShader ? FString::Printf(TEXT("%s (%s %s)"), *EntryPoint, Shader->RHIShader->GetShaderName(), *Shader->RHIShader->GetHash().ToString().Left(16)) : EntryPoint;
					UE_LOGF(LogWebGPU, Error, "WEBGPU_STORAGE_ALIAS shader %ls: read-write binding %u (%ls) shares its buffer with %ls binding %u (%ls)%ls, which WebGPU rejects in one draw or dispatch: the draw or dispatch is skipped",
						*Name, uint32(Entry.binding), *BindingVariableName(Shader, Entry.binding),
						HeldType == WGPUBufferBindingType_Storage ? TEXT("read-write") : (HeldType == WGPUBufferBindingType_Uniform ? TEXT("uniform") : TEXT("read-only")),
						uint32(Held.binding), *BindingVariableName(Shader, Held.binding), HeldType == WGPUBufferBindingType_Storage ? TEXT(" over the same bytes") : TEXT(""));
				}
			}
		}
		return bAlias;
	}

	/** The shader's own name for one of its uniform buffers: the prefix of the WGSL variable of the buffer's first texture or
	 *  sampler ("MobileBasePass_SceneColorTexture" -> "MobileBasePass"); empty when the buffer has neither */
	static FString CookedBufferName(const FWebGPUShaderData* Shader, int32 BufferIndex)
	{
		const FShaderResourceTable& SRT = Shader->RHIShader->GetShaderResourceTable();
		auto FirstBind = [BufferIndex](const TArray<uint32>& Map) -> int32
		{
			if (!Map.IsValidIndex(BufferIndex) || Map[BufferIndex] == 0 || !Map.IsValidIndex(int32(Map[BufferIndex])))
			{
				return -1;
			}
			const uint32 Entry = Map[Map[BufferIndex]];
			return int32(FRHIResourceTableEntry::GetUniformBufferIndex(Entry)) == BufferIndex ? int32(FRHIResourceTableEntry::GetBindIndex(Entry)) : -1;
		};
		const TPair<const TArray<uint32>*, EWebGPUBindingKind> Maps[] = {
			{ &SRT.TextureMap, EWebGPUBindingKind::SampledTexture }, { &SRT.SamplerMap, EWebGPUBindingKind::Sampler } };
		for (const TPair<const TArray<uint32>*, EWebGPUBindingKind>& Map : Maps)
		{
			const int32 Bind = FirstBind(*Map.Key);
			if (Bind < 0)
			{
				continue;
			}
			for (const FWebGPUShaderBinding& Binding : Shader->View.Bindings)
			{
				if (Binding.Kind != Map.Value || int32(Binding.UEIndex) != Bind)
				{
					continue;
				}
				// The variable's declaration as the WGSL writer emits it, with or without the integer suffix
				TArray<ANSICHAR> Scratch;
				const FAnsiStringView Wgsl = Shader->Wgsl(Scratch, TEXT("buffer names"));
				const FString Code(Wgsl.Len(), Wgsl.GetData());
				int32 Start = INDEX_NONE;
				for (const FString& Key : { FString::Printf(TEXT("@group(%u) @binding(%u) var "), uint32(Binding.Group), uint32(Binding.Binding)),
						FString::Printf(TEXT("@group(%uu) @binding(%uu) var "), uint32(Binding.Group), uint32(Binding.Binding)) })
				{
					const int32 At = Code.Find(Key, ESearchCase::CaseSensitive);
					if (At != INDEX_NONE)
					{
						Start = At + Key.Len();
						break;
					}
				}
				if (Start == INDEX_NONE)
				{
					return FString();
				}
				int32 End = Start;
				while (End < Code.Len() && Code[End] != TEXT('_') && Code[End] != TEXT(' ') && Code[End] != TEXT(':'))
				{
					++End;
				}
				return Code.Mid(Start, End - Start);
			}
		}
		return FString();
	}

	/**
	 * The stale-cook guard: at a draw's or dispatch's first bind of each uniform buffer in a shader's resource table, the layout
	 * hash the shader was compiled against (FShaderResourceTable::ResourceTableLayoutHashes) is compared with the bound buffer's.
	 * A shader compiled for another version of a uniform buffer struct indexes that buffer's resources by the other version's
	 * layout: a slot receives another member, and the draw reads the wrong resource or fails validation, with nothing naming
	 * the cause.
	 * - Equal hashes pass. A material's uniform buffer, which has no registered struct, matches here too.
	 * - The compiled layout is one this runtime registers and the draw binds another struct there: "uniform-buffer mismatch",
	 *   a binding bug (the shader matches this build but reads another buffer's resources).
	 * - The compiled layout is unknown to this runtime: "stale cook", the shader was compiled by a build whose struct differs.
	 *   A static buffer of such a layout gets no static slot (InitStaticUniformBufferSlots finds the struct by that hash), so
	 *   what is bound at the index is unrelated, and the line names the buffer from the shader's WGSL instead.
	 * One error per shader and buffer index; a buffer not bound yet is checked at a later bind, and a recorded hash of 0 is not
	 * compared. -WebGPULayoutHashDump=N logs the first N comparisons, matched or not (WEBGPU_LAYOUT_HASH).
	 */
	static void CheckCookedLayouts(FWebGPUShaderData* Shader, FStageBindings& Bindings)
	{
		const FRHIShader* RHIShader = Shader->RHIShader;
		if (!RHIShader)
		{
			return;
		}
		static int32 DumpLeft = []() { int32 Count = 0; FParse::Value(FCommandLine::Get(), TEXT("WebGPULayoutHashDump="), Count); return Count; }();
		const FShaderResourceTable& SRT = RHIShader->GetShaderResourceTable();
		uint32 Bits = SRT.ResourceTableBits & ~Shader->LayoutsCheckedBits;
		while (Bits)
		{
			const int32 BufferIndex = FMath::CountTrailingZeros(Bits);
			Bits &= Bits - 1;
			const uint32 Cooked = SRT.ResourceTableLayoutHashes.IsValidIndex(BufferIndex) ? SRT.ResourceTableLayoutHashes[BufferIndex] : 0u;
			if (Cooked == 0)
			{
				Shader->LayoutsCheckedBits |= 1u << BufferIndex;   // no recorded layout: nothing to compare
				continue;
			}
			FRHIUniformBuffer* Buffer = StageUniformBuffer(Shader, Bindings, uint16(BufferIndex));
			if (!Buffer)
			{
				// A layout this runtime does not register never gets a binding (a static buffer of it has no static slot), so a
				// later bind would never check it: it is a stale cook now. A known layout not bound yet is checked at a later bind.
				if (!FindUniformBufferStructByLayoutHash(Cooked))
				{
					Shader->LayoutsCheckedBits |= 1u << BufferIndex;
					const FString Name = CookedBufferName(Shader, BufferIndex);
					UE_LOGF(LogWebGPU, Error, "stale cook: shader %ls (%hs) buffer %d (%ls) was compiled with layout %08x, which this runtime does not have (nothing bound)",
						*RHIShader->GetHash().ToString(), *Shader->EntryPoint, BufferIndex, Name.IsEmpty() ? TEXT("unnamed") : *Name, Cooked);
				}
				continue;
			}
			Shader->LayoutsCheckedBits |= 1u << BufferIndex;
			const uint32 Runtime = Buffer->GetLayout().GetHash();
			if (DumpLeft > 0)
			{
				--DumpLeft;
				UE_LOGF(LogWebGPU, Display, "WEBGPU_LAYOUT_HASH shader %ls (%hs) buffer %d: compiled %08x, bound %ls %08x%ls", *RHIShader->GetHash().ToString(),
					*Shader->EntryPoint, BufferIndex, Cooked, *Buffer->GetLayout().GetDebugName(), Runtime, Cooked == Runtime ? TEXT("") : TEXT(" MISMATCH"));
			}
			if (Cooked == Runtime)
			{
				continue;
			}
			if (const FShaderParametersMetadata* Known = FindUniformBufferStructByLayoutHash(Cooked))
			{
				UE_LOGF(LogWebGPU, Error, "uniform-buffer mismatch: shader %ls (%hs) buffer %d wants %ls (%08x), the draw binds %ls (%08x)",
					*RHIShader->GetHash().ToString(), *Shader->EntryPoint, BufferIndex, *Known->GetLayout().GetDebugName(), Cooked,
					*Buffer->GetLayout().GetDebugName(), Runtime);
			}
			else
			{
				const FString Name = CookedBufferName(Shader, BufferIndex);
				UE_LOGF(LogWebGPU, Error, "stale cook: shader %ls (%hs) buffer %d (%ls) was compiled with layout %08x, which this runtime does not have (bound: %ls %08x)",
					*RHIShader->GetHash().ToString(), *Shader->EntryPoint, BufferIndex, Name.IsEmpty() ? TEXT("unnamed") : *Name, Cooked,
					*Buffer->GetLayout().GetDebugName(), Runtime);
			}
		}
	}

	void BuildStageGroup(FWebGPUShaderData* Shader, int32 Stage, WGPUShaderStage Visibility, FStageGroup& Out, TArray<WGPUBindGroupLayoutEntry>* OutLayoutEntries)
	{
		FExecState& S = Exec();
		Out = FStageGroup();
		GRecording = Stage >= 0 && Stage < 2 ? &GStageRecord[Stage] : nullptr;
		if (GRecording)
		{
			GRecording->Sources.Reset();
			GRecording->bEligible = SubmitLevers().bStageSkip && SubmitLevers().bDirectTables && !Tracing();
		}
		ON_SCOPE_EXIT { GRecording = nullptr; };
		if (!Shader || Stage < 0 || Stage >= int32(UE_ARRAY_COUNT(S.Stages)))
		{
			return;
		}
		FStageBindings& Bindings = S.Stages[Stage];
		// The stale-cook guard, at draws and dispatches only: the pipeline prewarm builds stage groups with nothing bound per stage
		// while the static slots hold whatever pass ran last, so a check there would compare against an unrelated buffer
		if (!OutLayoutEntries && Shader->RHIShader && Shader->LayoutsCheckedBits != Shader->RHIShader->GetShaderResourceTable().ResourceTableBits)
		{
			CheckCookedLayouts(Shader, Bindings);
		}
		if (!SubmitLevers().bDirectTables || Tracing())
		{
			ApplyResourceTables(Shader, Bindings);   // the old path, and the trace's listing
		}
		else if (!Shader->bResourceSlotsBuilt)
		{
			BuildResourceSlots(Shader);
		}
		TArray<WGPUBindGroupLayoutEntry, TInlineAllocator<16>> LayoutEntries;
		TArray<uint32, TInlineAllocator<32>> SignatureWords;
		TArray<uint8, TInlineAllocator<4>> UnfilterableBindings;   // The textures whose samplers must be non-filtering
		// Uniform bindings take dynamic offsets (the packed globals, uniform views and ring-backed uniform buffers move
		// every draw or frame), so a draw that changes only those reuses its bind group; the first DynamicPerStage of a stage
		// (WebGPUDynamicUniformsPerStageInUse: half the RHI's requested count, two stages: 4 where the adapter offers 8 or 9, 5 on
		// every device that offers 10 or more, the adapter's own half under -WebGPUAdapterDynamicUniforms, WebGPUDevice.cpp
		// DynamicUniformBuffersToRequest; 0 without the bind group cache)
		const bool bDynamicAllowed = SubmitLevers().bBindGroupCache;
		const int32 DynamicPerStage = WebGPUDynamicUniformsPerStageInUse();
		int32 NumDynamic = 0;
		auto UseDynamicOffset = [&](WGPUBindGroupLayoutEntry& Layout, WGPUBindGroupEntry& Entry, uint32& Word, uint64 DynamicOffset)
		{
			Layout.buffer.hasDynamicOffset = true;
			Word |= 1u << 16;
			Out.Dynamic.Add({ Entry.binding, uint32(DynamicOffset) });
			++NumDynamic;
		};

		struct FResolved { WGPUTextureView View = nullptr; EWebGPUSampleType Type = EWebGPUSampleType::Float; WGPUBuffer Buffer = nullptr; uint64 Offset = 0; uint64 Size = 0; };
		TArray<FResolved, TInlineAllocator<16>> Resolved;
		Resolved.SetNum(Shader->View.Bindings.Num());
		for (int32 Index = 0; Index < Shader->View.Bindings.Num(); ++Index)
		{
			const FWebGPUShaderBinding& Binding = Shader->View.Bindings[Index];
			if (Binding.Kind == EWebGPUBindingKind::SampledTexture || Binding.Kind == EWebGPUBindingKind::StorageBufferRead || Binding.Kind == EWebGPUBindingKind::StorageBufferGathered)
			{
				FResolved& R = Resolved[Index];
				FRHIResource* Bound = StageResource(Shader, Bindings, ESlotKind::Texture, Binding.UEIndex, Bindings.Textures);
				FWebGPUTexture* Texture = AsTexture(Bound);
				if (!Texture && Bound && Bound->GetType() == RRT_ShaderResourceView && static_cast<FRHIShaderResourceView*>(Bound)->IsTexture())
				{
					Texture = static_cast<FWebGPUTexture*>(static_cast<FRHIShaderResourceView*>(Bound)->GetTexture()->GetTextureBaseRHI());
				}
				if (Texture && Texture->bIsBackBuffer && !PLATFORM_WASM)
				{
					// The native surface texture and its view are replaced every frame. On the web the back buffer is an offscreen
					// texture whose one view lasts until a resize; RHIResizeViewport forgets the groups that bind it then
					Out.bNoCache = true;
				}
				// (Firefox: "Texture 'None' (mips 0..1) used as RESOURCE and DEPTH_STENCIL_WRITE" on the first site frame,
				// the sky capture's mobile base passes; the whole encoder was rejected and the view stayed black): a texture the open pass
				// writes as its depth target binds the stand-in, as when unbound (reading it there is undefined anyway; Dawn let it pass).
				// Per aspect: only a view of the aspect the pass writes conflicts (ResolveTextureBinding's choice: a stencil-plane SRV
				// reads the stencil aspect, everything else the depth aspect), so a DepthRead_StencilWrite pass samples SceneDepth
				const bool bStencilView = Texture && Bound && Bound->GetType() == RRT_ShaderResourceView && static_cast<FRHIShaderResourceView*>(Bound)->IsTexture()
					&& static_cast<FRHIShaderResourceView*>(Bound)->GetDesc().Texture.SRV.GetViewInfo(Texture).Plane == ERHITexturePlane::Stencil;
				// only where the implementation splits usage by aspect (GWebGPU.bPerAspectUsage); Firefox's wgpu treats a
				// write of either aspect as a write of the whole texture
				const bool bDepthConflict = S.PassDepthWritten && Texture == S.PassDepthWritten;
				const bool bStencilConflict = S.PassStencilWritten && Texture == S.PassStencilWritten;
				if (Texture && Binding.Kind == EWebGPUBindingKind::SampledTexture
					&& (GWebGPU.bPerAspectUsage ? (bStencilView ? bStencilConflict : bDepthConflict) : (bDepthConflict || bStencilConflict)))
				{
					// Where usage is tracked for the whole texture and the pass writes only the other aspect, the copy of this aspect
					// made before the pass binds (WebGPUDepthAspectCopy.h), as the texture itself does where usage is per aspect
					// A target attached writable only because read-only depth fails here writes no depth: the copy binds on every
					// implementation (its stencil only where the pass writes no stencil; DepthAspectCopyView checks)
					if ((Texture->bForcedWritableDepth || (!GWebGPU.bPerAspectUsage && !(bStencilView ? bStencilConflict : bDepthConflict)))
						&& DepthAspectCopyView(Texture, Bound, Binding, bStencilView, R.View, R.Type))
					{
						const WGPUTextureSampleType CopySampleType = LayoutSampleType(Binding.SampleType, R.Type, Binding.bMultisampled != 0);
						if (Binding.SampleType != EWebGPUSampleType::UnfilterableFloat && (CopySampleType == WGPUTextureSampleType_UnfilterableFloat || CopySampleType == WGPUTextureSampleType_Uint || CopySampleType == WGPUTextureSampleType_Sint))
						{
							UnfilterableBindings.Add(Binding.Binding);
						}
						continue;
					}
					FSubmitStats::Add(EStat::DepthStandIns);
					if (Texture->bForcedWritableDepth && !CanCopyDepthTarget(Texture))
					{
						// The limit named at CanCopyAspects (WebGPUDepthAspectCopy.cpp): the copy refuses this target (multisampled,
						// cube), so this sampling reads the stand-in on every frame; once per texture
						static TSet<FName> WarnedRefused;
						bool bAlreadyWarned = false;
						WarnedRefused.Add(Texture->GetName(), &bAlreadyWarned);
						if (!bAlreadyWarned)
						{
							UE_LOGF(LogWebGPU, Warning, "WEBGPU_DEPTH_SRV %ls is attached writable only because read-only depth fails here and has no copy (%ls); its draws that sample it bind the stand-in",
								*Texture->GetName().ToString(), Texture->GetDesc().NumSamples > 1 ? TEXT("multisampled") : TEXT("cube or other shape"));
						}
					}
					static int32 Logged = 0;
					if (Logged++ < 4)
					{
						UE_LOGF(LogWebGPU, Display, "WEBGPU_DEPTH_SRV binding %u samples the pass's own written depth target %ls: the stand-in binds",
							uint32(Binding.Binding), *Texture->GetName().ToString());
					}
					continue;
				}
				// A cube slot given a texture that is not a cube
				// binds the cube stand-in instead, and the first of each shader and slot names both
				const WGPUTextureViewDimension Want = ViewDimension(Binding.Dimension);
				if (Texture && Binding.Kind == EWebGPUBindingKind::SampledTexture && (Want == WGPUTextureViewDimension_Cube || Want == WGPUTextureViewDimension_CubeArray)
					&& !Texture->GetDesc().IsTextureCube())
				{
					static TSet<uint64> Warned;
					const uint64 Key = (uint64(UPTRINT(Shader)) << 8) ^ uint64(Binding.Binding);
					if (!Warned.Contains(Key))
					{
						Warned.Add(Key);
						const FString Entry = Shader->RHIShader ? FString::Printf(TEXT("%s %s"), Shader->RHIShader->GetShaderName(), *Shader->RHIShader->GetHash().ToString().Left(16)) : FString(ANSI_TO_TCHAR(*Shader->EntryPoint));   // the debug name is only in some builds; the hash names it in the cook's shader list
						UE_LOGF(LogWebGPU, Warning, "WEBGPU_CUBE_SLOT shader %ls binding %u (UE index %u) is a cube, bound to %ls (%ls %dx%d, %d slices): the cube stand-in binds instead",
							*Entry, uint32(Binding.Binding), uint32(Binding.UEIndex), *Texture->GetName().ToString(),
							GPixelFormats[Texture->GetDesc().Format].Name, Texture->GetDesc().Extent.X, Texture->GetDesc().Extent.Y, int32(Texture->GetDesc().ArraySize));
					}
					continue;
				}
				// (A 2D view of BlackVolumeTexture3D, the fallback for a missing texture, then
				// 7,439 cascading errors): a volume texture in a non-volume slot, or the reverse, binds the slot's stand-in too
				if (Texture && Binding.Kind == EWebGPUBindingKind::SampledTexture && Texture->GetDesc().IsTexture3D() != (Want == WGPUTextureViewDimension_3D))
				{
					static TSet<uint64> Warned;
					const uint64 Key = (uint64(UPTRINT(Shader)) << 8) ^ uint64(Binding.Binding);
					if (!Warned.Contains(Key))
					{
						Warned.Add(Key);
						const FString Entry = Shader->RHIShader ? FString::Printf(TEXT("%s %s"), Shader->RHIShader->GetShaderName(), *Shader->RHIShader->GetHash().ToString().Left(16)) : FString(ANSI_TO_TCHAR(*Shader->EntryPoint));
						UE_LOGF(LogWebGPU, Warning, "WEBGPU_DIM_SLOT shader %ls binding %u (UE index %u) wants view dimension %d, bound to %ls (%ls, %ls %dx%dx%d): the slot's stand-in binds instead",
							*Entry, uint32(Binding.Binding), uint32(Binding.UEIndex), int32(Want), *Texture->GetName().ToString(),
							Texture->GetDesc().IsTexture3D() ? TEXT("volume") : TEXT("not a volume"), GPixelFormats[Texture->GetDesc().Format].Name,
							Texture->GetDesc().Extent.X, Texture->GetDesc().Extent.Y, int32(Texture->GetDesc().Depth));
					}
					continue;
				}
				if (Bound && ResolveTextureBinding(Bound, Binding, R.View, R.Type, R.Buffer, R.Offset, R.Size,
					Stage == 2 && !OutLayoutEntries ? Shader : nullptr, Stage == 2 && !OutLayoutEntries ? &Out : nullptr))
				{
					// An integer texture as well: WebGPU allows only non-filtering samplers with it (Lumen's
					// ScreenProbeTemporalReprojectionCS gathers one through View.SharedPointClampedSampler)
					const WGPUTextureSampleType SampleType = Binding.Kind == EWebGPUBindingKind::SampledTexture ? LayoutSampleType(Binding.SampleType, R.Type, Binding.bMultisampled != 0) : WGPUTextureSampleType_Float;
					// (a texture the cook declared unfilterable-float: its samplers carry the cook's mark)
					if (Binding.SampleType != EWebGPUSampleType::UnfilterableFloat
						&& (SampleType == WGPUTextureSampleType_UnfilterableFloat || SampleType == WGPUTextureSampleType_Uint || SampleType == WGPUTextureSampleType_Sint))
					{
						UnfilterableBindings.Add(Binding.Binding);
					}
				}
			}
		}

		for (int32 Index = 0; Index < Shader->View.Bindings.Num(); ++Index)
		{
			const FWebGPUShaderBinding& Binding = Shader->View.Bindings[Index];
			if (Binding.Kind == EWebGPUBindingKind::StorageBufferGathered)
			{
				continue;   // read through the gather binding below, not a binding of the layout
			}
			WGPUBindGroupLayoutEntry Layout = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
			Layout.binding = Binding.Binding;
			Layout.visibility = Visibility;
			WGPUBindGroupEntry Entry = WGPU_BIND_GROUP_ENTRY_INIT;
			Entry.binding = Binding.Binding;
			uint32 Word = (uint32(Binding.Binding) << 8) | uint32(Binding.Kind);
			switch (Binding.Kind)
			{
			case EWebGPUBindingKind::UniformBuffer:
			{
				Layout.buffer.type = WGPUBufferBindingType_Uniform;
				Layout.buffer.hasDynamicOffset = false;
				const uint32 Size = FMath::Max<uint32>(Binding.UniformSize, 16);
				// The first DynamicPerStage uniform bindings of a stage take dynamic offsets whatever backs them this draw (the layout must
				// not depend on it): the entry binds the buffer at 0 and the draw passes the offset
				const bool bDynamic = NumDynamic < DynamicPerStage;
				auto Bind = [&](WGPUBuffer Buffer, uint64 Offset, uint64 BindSize, bool bFixedRingOffset)
				{
					Entry.buffer = Buffer;
					Entry.size = BindSize;
					if (bDynamic)
					{
						Entry.offset = 0;
						UseDynamicOffset(Layout, Entry, Word, Offset);
					}
					else
					{
						Entry.offset = Offset;
						Out.bNoCache |= bFixedRingOffset;   // a fixed ring offset: no other draw shares it
					}
				};
				auto BindZero = [&]()
				{
					FSubmitStats::Add(EStat::ZeroStandins);
					if (bDynamicAllowed && Size <= ZeroUniformSize)
					{
						Bind(ZeroUniform(), 0, Size, false);
						return;
					}
					TArray<uint8> Zero; Zero.SetNumZeroed(Size);
					WGPUBuffer Buffer = nullptr; uint64 Offset = 0;
					RingAllocate(Zero.GetData(), Size, Buffer, Offset);
					Bind(Buffer, Offset, Size, true);
				};
				if (Binding.bPackedGlobals)
				{
					TArray<uint8>& Globals = Bindings.Globals;
					if (uint32(Globals.Num()) < Size) { Globals.SetNumZeroed(Size); }
					WGPUBuffer Buffer = nullptr; uint64 Offset = 0;
					GlobalsAllocate(Shader, Stage, Globals.GetData(), Size, Buffer, Offset);
					Bind(Buffer, Offset, Size, !IsSlotBuffer(Buffer));   // a stable slot repeats: a group with it as a fixed offset may be cached
					if (GRecording)
					{
						GRecording->bEligible &= bDynamic;
						GRecording->Sources.Add({ uint16(Index), int16(Out.Dynamic.Num() - 1), 2, nullptr, Buffer, Size, true });
					}
					break;
				}
				FRHIUniformBuffer* UB = nullptr;
				if (Binding.bStaticSlot)
				{
					UB = S.StaticUniformBuffers.IsValidIndex(Binding.UEIndex) ? S.StaticUniformBuffers[Binding.UEIndex].GetReference() : nullptr;
				}
				else
				{
					UB = SubmitLevers().bDirectTables ? StageUniformBuffer(Shader, Bindings, Binding.UEIndex) : nullptr;
					if (!SubmitLevers().bDirectTables)
					{
						if (TRefCountPtr<FRHIUniformBuffer>* Found = Bindings.UniformBuffers.Find(Binding.UEIndex)) { UB = Found->GetReference(); }
					}
				}
				FWebGPUUniformBuffer* WebUB = static_cast<FWebGPUUniformBuffer*>(UB);
				if (WebUB)
				{
					RefreshUniformSlot(WebUB);   // a stable slot from an earlier frame may hold another buffer's constants now
				}
				if (Tracing())
				{
					const TArray<FUniformBufferStaticSlot>& StaticSlots = Shader->RHIShader ? Shader->RHIShader->GetStaticSlots() : TArray<FUniformBufferStaticSlot>();
					const int32 StaticSlot = StaticSlots.IsValidIndex(Binding.UEIndex) ? int32(StaticSlots[Binding.UEIndex]) : -1;
					const bool bStaticSet = StaticSlot >= 0 && IsUniformBufferStaticSlotValid(FUniformBufferStaticSlot(StaticSlot))
						&& S.StaticUniformBuffers.IsValidIndex(StaticSlot) && S.StaticUniformBuffers[StaticSlot];
					UE_LOGF(LogWebGPU, Display, "TRACE     ub b%u idx%u slot %d (%ls, %d static slots): %ls %u/%u bytes", uint32(Binding.Binding),
						uint32(Binding.UEIndex), StaticSlot, bStaticSet ? TEXT("set") : TEXT("unset"), StaticSlots.Num(),
						WebUB ? *WebUB->GetLayout().GetDebugName() : TEXT("MISSING"), WebUB ? uint32(WebUB->Size) : 0u, uint32(Binding.UniformSize));
				}
				FWebGPUBuffer* ViewBuffer = (WebUB && WebUB->UniformViewSRV) ? static_cast<FWebGPUBuffer*>(WebUB->UniformViewSRV->GetBuffer()) : nullptr;
				if (ViewBuffer && ViewBuffer->Buffer)
				{
					// A uniform view: the SRV's range of its buffer, stepped by the slot's dynamic offset
					uint64 Offset = WebUB->UniformViewSRV->GetDesc().Buffer.SRV.OffsetInBytes;
					const TArray<FUniformBufferStaticSlot>& StaticSlots = Shader->RHIShader ? Shader->RHIShader->GetStaticSlots() : TArray<FUniformBufferStaticSlot>();
					if (StaticSlots.IsValidIndex(Binding.UEIndex) && S.StaticUniformBufferOffsets.IsValidIndex(StaticSlots[Binding.UEIndex]))
					{
						Offset += S.StaticUniformBufferOffsets[StaticSlots[Binding.UEIndex]];
					}
					const uint64 BufferSize = ViewBuffer->AllocatedSize ? ViewBuffer->AllocatedSize : uint64(ViewBuffer->GetSize());
					if (Tracing())
					{
						UE_LOGF(LogWebGPU, Display, "TRACE     uview b%u idx%u: %ls %p offset %llu (srv %llu) size %u of %llu", uint32(Binding.Binding), uint32(Binding.UEIndex),
							*ViewBuffer->GetName().ToString(), ViewBuffer->Buffer, (unsigned long long)Offset,
							(unsigned long long)WebUB->UniformViewSRV->GetDesc().Buffer.SRV.OffsetInBytes, Size, (unsigned long long)BufferSize);
						if (Offset < BufferSize)
						{
							GTraceWindows.Add({ ViewBuffer->Buffer, ViewBuffer->GetName().ToString(), Offset, uint32(FMath::Min<uint64>(Size, (BufferSize - Offset) & ~uint64(15))) });
						}
					}
					if (BufferSize >= Offset + uint64(Size))
					{
						Bind(ViewBuffer->Buffer, Offset, Size, false);
						if (GRecording)
						{
							GRecording->bEligible &= bDynamic;
							GRecording->Sources.Add({ uint16(Index), int16(Out.Dynamic.Num() - 1), 1, WebUB, ViewBuffer->Buffer, Size, false });
						}
					}
					else
					{
						// The block must be bound whole: past the buffer's end, a zero-padded stand-in (the shader reads only the
						// primitives of this draw)
						BindZero();
						if (GRecording) { GRecording->bEligible = false; }
					}
				}
				else if (WebUB && WebUB->Buffer)
				{
					if (uint64(WebUB->Size) < uint64(Binding.UniformSize))
					{
						// The shader declares a larger block than the buffer (UE's batched primitive parameters size the buffer
						// to the batch, the shader to the maximum): WebGPU needs the whole block bound, so a zero-padded copy
						TArray<uint8> Padded;
						Padded.SetNumZeroed(Size);
						FMemory::Memcpy(Padded.GetData(), WebUB->Shadow.GetData(), FMath::Min<int32>(WebUB->Shadow.Num(), Padded.Num()));
						WGPUBuffer Buffer = nullptr; uint64 Offset = 0;
						RingAllocate(Padded.GetData(), Size, Buffer, Offset);
						FSubmitStats::Add(EStat::PaddedCopies);
						Bind(Buffer, Offset, Size, true);
						if (GRecording) { GRecording->bEligible = false; }
					}
					else
					{
						// A single-frame buffer lives in the uniform ring at its offset; its own buffer otherwise (offset 0)
						const uint64 BindSize = FMath::Min<uint64>(Align(uint64(WebUB->Size), 16), Align(uint64(Size), 16));
						Bind(WebUB->Buffer, WebUB->Offset, BindSize ? BindSize : uint64(WGPU_WHOLE_SIZE), WebUB->bRingBacked && !WebUB->bSlotBacked);
						WebUB->LastBoundSerial = SubmitSerial();
						if (GRecording)
						{
							GRecording->bEligible &= bDynamic && BindSize != 0;
							GRecording->Sources.Add({ uint16(Index), int16(Out.Dynamic.Num() - 1), 0, WebUB->GetResourceTable().Num() ? WebUB : nullptr,
								WebUB->Buffer, WebUB->Size, WebUB->bRingBacked });
						}
						if (Tracing() && BindSize >= 16)
						{
							// A traced draw's plain uniform buffers are dumped too (-WebGPUTraceDump), as ub:<layout>
							GTraceWindows.Add({ WebUB->Buffer, TEXT("ub:") + WebUB->GetLayout().GetDebugName(), WebUB->Offset, uint32(BindSize & ~uint64(15)) });
						}
					}
				}
				else
				{
					BindZero();
					if (GRecording) { GRecording->bEligible = false; }
				}
				break;
			}
			case EWebGPUBindingKind::Sampler:
			case EWebGPUBindingKind::ComparisonSampler:
			{
				const bool bComparison = Binding.Kind == EWebGPUBindingKind::ComparisonSampler;
				// A sampler of a texture the cook declared unfilterable-float (ShaderFormatWGSL's M1 rule) carries the cook's mark, so the
				// layout with nothing bound (the prewarm's and the PSO cache's) is the draw's; the textures the draw makes
				// unfilterable (a depth view or an unfilterable format in a float slot, an integer texture) pair here
				bool bUnfilterable = !bComparison && Binding.SampleType == EWebGPUSampleType::UnfilterableFloat;
				// Log the first 8 bindings of a marked sampler that a draw binds (whatever its filter; not the prewarm's unbound builds)
				static int32 LoggedMarked = 0;
				if (bUnfilterable && LoggedMarked < 8)
				{
					if (StageResource(Shader, Bindings, ESlotKind::Sampler, Binding.UEIndex, Bindings.Samplers))
					{
						++LoggedMarked;
						UE_LOGF(LogWebGPU, Display, "WEBGPU_NONFILTER %hs sampler b%u: non-filtering by the cook's mark (it samples a texture declared unfilterable-float or integer), whatever the bound sampler state filters", *Shader->EntryPoint, uint32(Binding.Binding));
					}
				}
				if (!bUnfilterable && UnfilterableBindings.Num() && !bComparison)
				{
					const TArray<uint16>* Pairs = SamplerPairs(Shader);
					bUnfilterable = !Pairs;
					for (int32 Pair = 0; Pairs && Pair < Pairs->Num() && !bUnfilterable; ++Pair)
					{
						bUnfilterable = ((*Pairs)[Pair] >> 8) == Binding.Binding && UnfilterableBindings.Contains(uint8((*Pairs)[Pair] & 0xFF));
					}
					static int32 Logged = 0;
					if (Logged < 24 && (bUnfilterable || Logged < 8))
					{
						++Logged;
						UE_LOGF(LogWebGPU, Display, "WEBGPU_NONFILTER %hs sampler b%u: %ls (unfilterable texture b%u%ls)", *Shader->EntryPoint, uint32(Binding.Binding),
							bUnfilterable ? TEXT("non-filtering") : TEXT("filtering"), uint32(UnfilterableBindings[0]), Pairs ? TEXT("") : TEXT(", the WGSL's pairs unread"));
					}
				}
				Layout.sampler.type = bComparison ? WGPUSamplerBindingType_Comparison : (bUnfilterable ? WGPUSamplerBindingType_NonFiltering : WGPUSamplerBindingType_Filtering);
				Word |= uint32(Layout.sampler.type) << 16;
				FRHISamplerState* Bound = StageResource(Shader, Bindings, ESlotKind::Sampler, Binding.UEIndex, Bindings.Samplers);
				FWebGPUSamplerState* Sampler = static_cast<FWebGPUSamplerState*>(Bound ? Bound : TStaticSamplerState<SF_Point>::GetRHI());
				Entry.sampler = Sampler->GetSampler(!bUnfilterable && !bComparison ? true : bComparison);
				break;
			}
			case EWebGPUBindingKind::SampledTexture:
			{
				FResolved& R = Resolved[Index];
				Layout.texture.sampleType = LayoutSampleType(Binding.SampleType, R.Type, Binding.bMultisampled != 0);
				Layout.texture.viewDimension = ViewDimension(Binding.Dimension);
				Layout.texture.multisampled = Binding.bMultisampled != 0;
				// The multisampled flag is part of the layout's cache key too (bit 23 is above every sample type); the
				// signatures of single-sampled bindings stay as they were
				Word |= (uint32(Layout.texture.sampleType) << 16) | (uint32(Layout.texture.viewDimension) << 24) | (Layout.texture.multisampled ? (1u << 23) : 0u);
				Entry.textureView = R.View;
				if (Tracing())
				{
					TRefCountPtr<FRHIResource>* Bound = Bindings.Textures.Find(Binding.UEIndex);
					UE_LOGF(LogWebGPU, Display, "TRACE     texture b%u idx%u: %ls", uint32(Binding.Binding), uint32(Binding.UEIndex), *TraceName(Bound ? Bound->GetReference() : nullptr));
					GTraceTextures.Add(TraceName(Bound ? Bound->GetReference() : nullptr));
				}
				if (!Entry.textureView)
				{
					// Unbound: a black stand-in of the declared shape (the layout above already follows the declaration)
					Entry.textureView = DummyView(Binding.Dimension, Binding.SampleType == EWebGPUSampleType::Depth ? EWebGPUSampleType::Depth
						: (Layout.texture.sampleType == WGPUTextureSampleType_UnfilterableFloat ? EWebGPUSampleType::UnfilterableFloat : Binding.SampleType),
						Binding.bMultisampled != 0);
				}
				break;
			}
			case EWebGPUBindingKind::StorageBufferGather:
			{
				// ShaderFormatWGSL's GatherReadOnlyStorageBuffers: the header, (word offset, word count) per slot, then each
				// gathered array's bound range at a 16-byte aligned offset, copied in before the dispatch
				Layout.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
				Out.bNoCache = true;   // a new range of the gather buffer per dispatch
				if (OutLayoutEntries)
				{
					break;   // the prewarm: the layout only
				}
				const uint32 NumSlots = FMath::Max<uint32>(Binding.UniformSize, 1);
				TArray<uint32, TInlineAllocator<16>> Header;
				Header.SetNumZeroed(2 * NumSlots);
				uint64 Cursor = Align(uint64(Header.Num()) * 4, uint64(16));
				TArray<FStageGroup::FGatherCopy, TInlineAllocator<8>> Copies;
				for (int32 Other = 0; Other < Shader->View.Bindings.Num(); ++Other)
				{
					const FWebGPUShaderBinding& Source = Shader->View.Bindings[Other];
					if (Source.Kind != EWebGPUBindingKind::StorageBufferGathered || Source.UniformSize >= NumSlots)
					{
						continue;
					}
					const FResolved& R = Resolved[Other];
					// an unbound or unaligned view reads as empty: count 0, and the shader's loads of an empty array return zero
					const uint64 Size = R.Buffer && (R.Offset & 3) == 0 ? (R.Size & ~uint64(3)) : 0;
					// Slots bound to the same range (Niagara binds many to one shared default buffer) read one copy of it
					const FStageGroup::FGatherCopy* Same = Size ? Copies.FindByPredicate([&R, Size](const FStageGroup::FGatherCopy& Copy)
						{ return Copy.Source == R.Buffer && Copy.SourceOffset == R.Offset && Copy.Size == Size; }) : nullptr;
					Header[2 * Source.UniformSize] = uint32((Same ? Same->DestinationOffset : Cursor) / 4);
					Header[2 * Source.UniformSize + 1] = uint32(Size / 4);
					if (Size && !Same)
					{
						Copies.Add({ R.Buffer, R.Offset, nullptr, Cursor, Size });
						Cursor = Align(Cursor + Size, uint64(16));
					}
				}
				WGPUBuffer GatherBuffer = nullptr;
				uint64 GatherOffset = 0;
				if (Cursor > GWebGPU.Limits.maxStorageBufferBindingSize || !GatherAllocate(Cursor, GatherBuffer, GatherOffset))
				{
					static TSet<FString> Logged;
					const FString Name(Shader->EntryPoint);
					if (!Logged.Contains(Name) && Logged.Num() < 64)
					{
						Logged.Add(Name);
						UE_LOGF(LogWebGPU, Warning, "Skipping %hs: its gathered read-only buffers need %llu bytes, more than one storage binding holds", *Shader->EntryPoint, (unsigned long long)Cursor);
					}
					Out.bOverLimit = true;
					return;
				}
				wgpuQueueWriteBuffer(GWebGPU.Queue, GatherBuffer, GatherOffset, Header.GetData(), size_t(Header.Num()) * 4);
				for (FStageGroup::FGatherCopy& Copy : Copies)
				{
					Copy.Destination = GatherBuffer;
					Copy.DestinationOffset += GatherOffset;
				}
				Out.GatherCopies.Append(Copies);
				Entry.buffer = GatherBuffer;
				Entry.offset = GatherOffset;
				Entry.size = Cursor;
				break;
			}
			case EWebGPUBindingKind::StorageBufferGathered:
				break;   // skipped above
			case EWebGPUBindingKind::StorageBufferRead:
			case EWebGPUBindingKind::StorageBuffer:
			{
				Layout.buffer.type = Binding.Kind == EWebGPUBindingKind::StorageBufferRead ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
				if (Binding.Kind == EWebGPUBindingKind::StorageBufferRead)
				{
					FResolved& R = Resolved[Index];
					Entry.buffer = R.Buffer; Entry.offset = R.Offset; Entry.size = R.Size ? R.Size : WGPU_WHOLE_SIZE;
				}
				else if (FRHIUnorderedAccessView* UAV = StageResource(Shader, Bindings, ESlotKind::UAV, Binding.UEIndex, Bindings.UAVs))
				{
					if (UAV->IsBuffer())
					{
						FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(UAV->GetBuffer());
						const FRHIViewDesc::FBufferUAV::FViewInfo Info = UAV->GetDesc().Buffer.UAV.GetViewInfo(Buffer);
						Entry.buffer = Buffer->Buffer; Entry.offset = Info.OffsetInBytes; Entry.size = Info.SizeInBytes;
						// a typed UAV of a sub-32-bit format writes the expanded twin its typed SRVs read
						if (Info.BufferType == FRHIViewDesc::EBufferType::Typed && Info.Format != PF_Unknown
							&& GPixelFormats[Info.Format].BlockBytes != 4 * GPixelFormats[Info.Format].NumComponents)
						{
							// never kept for the stage skip (a correctness exclusion from that optimization): a stage-skip hit skips this
							// build and with it the note below, so a draw after any pack of the pending twin writes would never have its
							// writes packed. Keyed on the format, so a group with a twin-format view is never kept even when the twin
							// cannot be made (it would exceed a storage binding); such a group writes the packed bytes and is merely
							// not skipped
							if (GRecording && WebGPUFormatUsesTwin(Info.Format)) { GRecording->bEligible = false; }
							WGPUBuffer Twin = nullptr; uint64 TwinOffset = 0, TwinSize = 0;
							if (WebGPUExpandedTypedView(Buffer, Info.Format, Info.OffsetInBytes, Info.SizeInBytes, Twin, TwinOffset, TwinSize))
							{
								Entry.buffer = Twin; Entry.offset = TwinOffset; Entry.size = TwinSize;
								WebGPUNoteTwinWrite(Buffer, Info.Format, Info.OffsetInBytes, Info.SizeInBytes);   // the view's elements are packed back after the dispatch
							}
						}
					}
				}
				break;
			}
			case EWebGPUBindingKind::StorageTexture:
			{
				Layout.storageTexture.access = Binding.bMultisampled == 2 ? WGPUStorageTextureAccess_ReadWrite : (Binding.bMultisampled == 1 ? WGPUStorageTextureAccess_ReadOnly : WGPUStorageTextureAccess_WriteOnly);
				Word |= uint32(Binding.bMultisampled) << 24;
				Layout.storageTexture.viewDimension = ViewDimension(Binding.Dimension);
				if (FRHIUnorderedAccessView* UAV = StageResource(Shader, Bindings, ESlotKind::UAV, Binding.UEIndex, Bindings.UAVs))
				{
					if (UAV->IsTexture())
					{
						FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(UAV->GetTexture()->GetTextureBaseRHI());
						const FRHIViewDesc::FTextureUAV::FViewInfo Info = UAV->GetDesc().Texture.UAV.GetViewInfo(Texture);
						// The storage format (linear for an sRGB texture with UAVs)
						const WGPUTextureFormat StorageFormat = Texture->StorageFormat != WGPUTextureFormat_Undefined ? Texture->StorageFormat : Texture->Format;
						Layout.storageTexture.format = StorageFormat;
						Out.StorageFormats.Add({ uint32(Binding.Binding), StorageFormat });
						Entry.textureView = Texture->GetView(Info.MipLevel, 1, Info.ArrayRange.First, Info.ArrayRange.Num, ViewDimension(Binding.Dimension), WGPUTextureAspect_All, true);
					}
				}
				Word |= uint32(Layout.storageTexture.format) << 16;
				SignatureWords.Add(0x5E000000u | uint32(Layout.storageTexture.viewDimension) | (uint32(Binding.Binding) << 8));
				break;
			}
			}
			LayoutEntries.Add(Layout);
			Out.Entries.Add(Entry);
			SignatureWords.Add(Word | (uint32(Visibility) << 28));
		}
		Out.bEmpty = LayoutEntries.Num() == 0;
		// A layout over the per-stage storage buffer limit is invalid, and a pipeline made from it invalidates the whole command
		// buffer it is set in (every other pass of that submit is dropped). Skip that one draw or dispatch instead, and say so.
		uint32 NumStorageBuffers = 0;
		for (const WGPUBindGroupLayoutEntry& Layout : LayoutEntries)
		{
			NumStorageBuffers += Layout.buffer.type == WGPUBufferBindingType_Storage || Layout.buffer.type == WGPUBufferBindingType_ReadOnlyStorage ? 1 : 0;
		}
		if (GWebGPU.Limits.maxStorageBuffersPerShaderStage != 0 && NumStorageBuffers > GWebGPU.Limits.maxStorageBuffersPerShaderStage)
		{
			Out.bOverLimit = true;
			static TSet<FString> Logged;
			const FString Name(Shader->EntryPoint);
			if (!Logged.Contains(Name) && Logged.Num() < 64)
			{
				Logged.Add(Name);
				UE_LOGF(LogWebGPU, Warning, "Skipping %hs: it binds %u storage buffers in one stage, the device allows %u", *Shader->EntryPoint,
					NumStorageBuffers, GWebGPU.Limits.maxStorageBuffersPerShaderStage);
			}
			return;
		}
		// A read-write storage binding that WebGPU rejects with another binding of this stage (HasWritableStorageAlias, which logs
		// it): that one draw or dispatch is skipped, as one over the storage-buffer limit is, so the submit survives
		if (!OutLayoutEntries && HasWritableStorageAlias(Shader, LayoutEntries, Out))
		{
			Out.bOverLimit = true;
			return;
		}
		Out.Signature = FCrc::MemCrc32(SignatureWords.GetData(), SignatureWords.Num() * sizeof(uint32), uint32(LayoutEntries.Num()) + 1);
		if (WGPUBindGroupLayout* Found = S.BindGroupLayouts.Find(Out.Signature))
		{
			Out.Layout = *Found;
		}
		else if (OutLayoutEntries)
		{
			// The prewarm's layout with nothing bound, for its signature only: a storage texture has no format unbound,
			// and the browser rejects such a layout (createBindGroupLayout throws); the prewarm makes the one it uses
			OutLayoutEntries->Append(LayoutEntries.GetData(), LayoutEntries.Num());
		}
		else
		{
			WGPUBindGroupLayoutDescriptor Desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
			Desc.label = WGPUStringView{ *Shader->EntryPoint, size_t(Shader->EntryPoint.Len()) };   // names the shader in validation errors
			Desc.entryCount = LayoutEntries.Num();
			Desc.entries = LayoutEntries.GetData();
			Out.Layout = wgpuDeviceCreateBindGroupLayout(GWebGPU.Device, &Desc);
			S.BindGroupLayouts.Add(Out.Signature, Out.Layout);
			LayoutEntriesBySignature().Add(Out.Signature, TArray<WGPUBindGroupLayoutEntry>(LayoutEntries));
		}
	}

	WGPUBindGroupLayout EmptyLayout()
	{
		FExecState& S = Exec();
		if (WGPUBindGroupLayout* Found = S.BindGroupLayouts.Find(0))
		{
			return *Found;
		}
		WGPUBindGroupLayoutDescriptor Desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
		WGPUBindGroupLayout Layout = wgpuDeviceCreateBindGroupLayout(GWebGPU.Device, &Desc);
		S.BindGroupLayouts.Add(0, Layout);
		LayoutEntriesBySignature().Add(0, TArray<WGPUBindGroupLayoutEntry>());
		return Layout;
	}

	const TArray<WGPUBindGroupLayoutEntry>* LayoutEntriesFor(uint32 Signature)
	{
		return LayoutEntriesBySignature().Find(Signature);
	}

	WGPUBindGroupLayout LayoutFromEntries(uint32 Signature, TConstArrayView<WGPUBindGroupLayoutEntry> Entries, FAnsiStringView Label)
	{
		if (Signature == 0 && Entries.Num() == 0)
		{
			return EmptyLayout();
		}
		FExecState& S = Exec();
		if (WGPUBindGroupLayout* Found = S.BindGroupLayouts.Find(Signature))
		{
			return *Found;
		}
		WGPUBindGroupLayoutDescriptor Desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
		Desc.label = WGPUStringView{ Label.GetData(), size_t(Label.Len()) };
		Desc.entryCount = Entries.Num();
		Desc.entries = Entries.GetData();
		WGPUBindGroupLayout Layout = wgpuDeviceCreateBindGroupLayout(GWebGPU.Device, &Desc);
		S.BindGroupLayouts.Add(Signature, Layout);
		LayoutEntriesBySignature().Add(Signature, TArray<WGPUBindGroupLayoutEntry>(Entries));
		return Layout;
	}

	uint64 GBindingsVersion = 1;

	/** The uniform buffer a binding of the shader reads, as BuildStageGroup resolves it */
	FWebGPUUniformBuffer* UniformAt(FWebGPUShaderData* Shader, FStageBindings& Bindings, const FWebGPUShaderBinding& Binding)
	{
		FExecState& S = Exec();
		FRHIUniformBuffer* UB = Binding.bStaticSlot
			? (S.StaticUniformBuffers.IsValidIndex(Binding.UEIndex) ? S.StaticUniformBuffers[Binding.UEIndex].GetReference() : nullptr)
			: StageUniformBuffer(Shader, Bindings, Binding.UEIndex);
		return static_cast<FWebGPUUniformBuffer*>(UB);
	}

	bool TryStageMemo(FWebGPUShaderData* Shader, int32 Stage, FStageGroup& Out, WGPUBindGroup& OutBindGroup)
	{
		FStageMemo& Memo = GStageMemo[Stage];
		if (!SubmitLevers().bStageSkip || !Memo.bValid || Memo.Shader != Shader || Memo.Version != GBindingsVersion || Tracing())
		{
			return false;
		}
		FExecState& S = Exec();
		FStageBindings& Bindings = S.Stages[Stage];
		TArray<uint32, TInlineAllocator<8>> Offsets;
		Offsets.SetNumUninitialized(Memo.Group.Dynamic.Num());
		TArray<FWebGPUUniformBuffer*, TInlineAllocator<8>> Bound;
		for (const FUniformSource& Source : Memo.Record.Sources)
		{
			const FWebGPUShaderBinding& Binding = Shader->View.Bindings[Source.BindingIndex];
			uint64 Offset = 0;
			if (Source.Kind == 2)
			{
				continue;   // the globals take a ring slot only once the rest matched
			}
			FWebGPUUniformBuffer* WebUB = UniformAt(Shader, Bindings, Binding);
			if (!WebUB)
			{
				return false;
			}
			RefreshUniformSlot(WebUB);   // as the build does
			if (Source.Kind == 1)
			{
				// a uniform view: the same buffer (its view is in its table) stepped by the slot's dynamic offset
				if (WebUB != Source.UB || !WebUB->UniformViewSRV)
				{
					return false;
				}
				Offset = WebUB->UniformViewSRV->GetDesc().Buffer.SRV.OffsetInBytes;
				const TArray<FUniformBufferStaticSlot>& StaticSlots = Shader->RHIShader ? Shader->RHIShader->GetStaticSlots() : TArray<FUniformBufferStaticSlot>();
				if (StaticSlots.IsValidIndex(Binding.UEIndex) && S.StaticUniformBufferOffsets.IsValidIndex(StaticSlots[Binding.UEIndex]))
				{
					Offset += S.StaticUniformBufferOffsets[StaticSlots[Binding.UEIndex]];
				}
				FWebGPUBuffer* ViewBuffer = static_cast<FWebGPUBuffer*>(WebUB->UniformViewSRV->GetBuffer());
				const uint64 BufferSize = ViewBuffer->AllocatedSize ? ViewBuffer->AllocatedSize : uint64(ViewBuffer->GetSize());
				if (ViewBuffer->Buffer != Source.Buffer || BufferSize < Offset + uint64(Source.Size))
				{
					return false;
				}
			}
			else
			{
				// its own or ring storage: the same backing and size, and a buffer with resources only by identity
				if (WebUB->UniformViewSRV || WebUB->Buffer != Source.Buffer || WebUB->Size != Source.Size || WebUB->bRingBacked != Source.bRing
					|| (Source.UB ? WebUB != Source.UB : WebUB->GetResourceTable().Num() != 0) || uint64(WebUB->Size) < uint64(Binding.UniformSize))
				{
					return false;
				}
				Offset = WebUB->Offset;
				Bound.Add(WebUB);
			}
			Offsets[Source.Dynamic] = uint32(Offset);
		}
		for (const FUniformSource& Source : Memo.Record.Sources)
		{
			if (Source.Kind == 2)
			{
				TArray<uint8>& Globals = Bindings.Globals;
				if (uint32(Globals.Num()) < Source.Size) { Globals.SetNumZeroed(Source.Size); }
				WGPUBuffer Buffer = nullptr; uint64 Offset = 0;
				GlobalsAllocate(Shader, Stage, Globals.GetData(), Source.Size, Buffer, Offset);
				if (Buffer != Source.Buffer)
				{
					return false;   // a new ring chunk: a different bind group (the slot is spent, the build takes another)
				}
				Offsets[Source.Dynamic] = uint32(Offset);
			}
		}
		for (FWebGPUUniformBuffer* WebUB : Bound)
		{
			WebUB->LastBoundSerial = SubmitSerial();   // as the build does: ubinplace must see it bound in this submission
		}
		Out = Memo.Group;
		for (int32 Index = 0; Index < Out.Dynamic.Num(); ++Index)
		{
			Out.Dynamic[Index].Value = Offsets[Index];
		}
		OutBindGroup = Memo.BindGroup;
		if (const uint64* CachedKey = GGroupKeys.Find(Memo.BindGroup))
		{
			if (FCachedGroup* Cached = GGroupCache.Find(*CachedKey))
			{
				Cached->LastUsedFrame = GFrameNumberRenderThread;
			}
		}
		FSubmitStats::Add(EStat::StageSkipped);
		return true;
	}

	void RecordStageMemo(FWebGPUShaderData* Shader, int32 Stage, const FStageGroup& Group, WGPUBindGroup BindGroup)
	{
		FStageMemo& Memo = GStageMemo[Stage];
		const FStageRecord& Record = GStageRecord[Stage];
		Memo.bValid = Record.bEligible && !Group.bNoCache && BindGroup && Group.Dynamic.Num() == Record.Sources.Num() && Shader;
		if (!Memo.bValid)
		{
			return;
		}
		Memo.Shader = Shader;
		Memo.Version = GBindingsVersion;
		Memo.Group = Group;
		Memo.BindGroup = BindGroup;
		Memo.Record = Record;
	}

	WGPUBindGroup MakeBindGroup(const FStageGroup& Group, bool* bOutCached)
	{
		if (bOutCached)
		{
			*bOutCached = false;
		}
		WGPUBindGroupDescriptor Desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
		Desc.layout = Group.Layout ? Group.Layout : EmptyLayout();
		Desc.entryCount = Group.Entries.Num();
		Desc.entries = Group.Entries.GetData();
		if (!SubmitLevers().bBindGroupCache || Group.bNoCache)
		{
			WGPUBindGroup BindGroup = wgpuDeviceCreateBindGroup(GWebGPU.Device, &Desc);
			FSubmitStats::Add(EStat::BindGroupsCreated);
			Exec().FrameBindGroups.Add(BindGroup);
			return BindGroup;
		}
		EvictOldGroups();
		TArray<uint64, TInlineAllocator<128>> Words;
		Words.Add(uint64(uintptr_t(Desc.layout)));
		for (const WGPUBindGroupEntry& Entry : Group.Entries)
		{
			Words.Add(Entry.binding);
			Words.Add(uint64(uintptr_t(Entry.buffer)));
			Words.Add(Entry.offset);
			Words.Add(Entry.size);
			Words.Add(uint64(uintptr_t(Entry.sampler)));
			Words.Add(uint64(uintptr_t(Entry.textureView)));
		}
		const uint64 Key = CityHash64(reinterpret_cast<const char*>(Words.GetData()), Words.Num() * sizeof(uint64));
		FCachedGroup* Found = GGroupCache.Find(Key);
		if (Found && Found->Words == Words)
		{
			Found->LastUsedFrame = GFrameNumberRenderThread;
			FSubmitStats::Add(EStat::BindGroupsReused);
			if (bOutCached)
			{
				*bOutCached = true;
			}
			return Found->BindGroup;
		}
		WGPUBindGroup BindGroup = wgpuDeviceCreateBindGroup(GWebGPU.Device, &Desc);
		FSubmitStats::Add(EStat::BindGroupsCreated);
		if (Found)
		{
			RemoveGroup(Key);   // a hash collision: the new group takes the slot
		}
		if (GGroupCache.Num() >= GroupCacheHardCap)
		{
			// Trim prior-frame entries first to make room without stalling at the cap.
			const uint32 Frame = GFrameNumberRenderThread;
			const int32 TargetEvictions = FMath::Max(1, GroupCacheHardCap / 4);
			TArray<uint64> Stale;
			Stale.Reserve(TargetEvictions);
			for (const TPair<uint64, FCachedGroup>& Pair : GGroupCache)
			{
				if (Pair.Value.LastUsedFrame != Frame)
				{
					Stale.Add(Pair.Key);
					if (Stale.Num() >= TargetEvictions)
					{
						break;
					}
				}
			}
			for (uint64 StaleKey : Stale)
			{
				RemoveGroup(StaleKey);
			}
		}
		if (GGroupCache.Num() >= GroupCacheHardCap)
		{
			// All cached entries were used in the current frame: keep this one per-submission only
			// (bOutCached remains false so callers do not memoize or bundle a temporary handle).
			Exec().FrameBindGroups.Add(BindGroup);
			return BindGroup;
		}
		FCachedGroup& Cached = GGroupCache.Add(Key);
		Cached.BindGroup = BindGroup;
		GGroupKeys.Add(BindGroup, Key);
		Cached.Words = MoveTemp(Words);
		Cached.LastUsedFrame = GFrameNumberRenderThread;
		ForEachGroupHandle(Cached.Words, [Key](const void* Handle) { GGroupUsers.FindOrAdd(Handle).Add(Key); });
		if (bOutCached)
		{
			*bOutCached = true;
		}
		return BindGroup;
	}

	bool IsBindGroupCached(WGPUBindGroup BindGroup)
	{
		return BindGroup != nullptr && GGroupKeys.Contains(BindGroup);
	}

	bool DescribeGroupChange(WGPUBindGroup Now, WGPUBindGroup Last, uint32& OutBinding, uint32& OutField, FString& OutBufferName)
	{
		OutBufferName.Reset();
		const uint64* NowKey = GGroupKeys.Find(Now);
		const uint64* LastKey = GGroupKeys.Find(Last);
		const FCachedGroup* A = NowKey ? GGroupCache.Find(*NowKey) : nullptr;
		const FCachedGroup* B = LastKey ? GGroupCache.Find(*LastKey) : nullptr;
		if (!A || !B)
		{
			return false;
		}
		OutBinding = 0;
		if (A->Words[0] != B->Words[0])
		{
			OutField = 0;
			return true;
		}
		for (int32 Index = 1; Index + 5 < A->Words.Num() && Index + 5 < B->Words.Num(); Index += 6)
		{
			for (int32 Field = 0; Field < 6; ++Field)
			{
				if (A->Words[Index + Field] != B->Words[Index + Field])
				{
					OutBinding = uint32(A->Words[Index]);
					OutField = Field == 0 ? 6 : uint32(Field);
					if (OutField == 1 || OutField == 2)
					{
						WGPUBuffer Buffer = reinterpret_cast<WGPUBuffer>(uintptr_t(A->Words[Index + 1]));
						OutBufferName = IsSlotBuffer(Buffer) ? FString(TEXT("uniform-slots")) : TrackedBufferName(Buffer);
					}
					return true;
				}
			}
		}
		OutField = 6;
		return true;
	}

	void ForgetBindGroupsUsing(const void* Handle)
	{
		BumpBindings();   // A memo's bind group may be one of them
		ForgetBoundHandle(Handle);
		ForgetBundlesUsing(Handle);   // render bundles that bind it directly (vertex and index buffers)
		const TSet<uint64>* Users = Handle ? GGroupUsers.Find(Handle) : nullptr;
		if (!Users)
		{
			return;
		}
		const TArray<uint64> Keys = Users->Array();
		for (uint64 Key : Keys)
		{
			RemoveGroup(Key);
		}
		GGroupUsers.Remove(Handle);
	}

	void TracePassBegin(const FString& PassName)
	{
		GTracePass = PassName;
	}

	void TraceDrawBegin()
	{
		GTraceWindows.Reset();
		GTraceTextures.Reset();
	}

	FTraceWindow GTraceIndirect = { nullptr, FString(), 0, 0 };

	void TraceIndirectArgs(WGPUBuffer Buffer, const FString& Name, uint64 Offset)
	{
		// the 20-byte argument block, from its 16-byte-aligned start
		GTraceIndirect = { Buffer, TEXT("args:") + Name, Offset & ~uint64(15), uint32(Align((Offset & 15) + 20, uint64(16))) };
	}

	void TraceDrawEnd(const char* VertexShader, const char* PixelShader)
	{
		static const FString Filter = []() { FString Value; FParse::Value(FCommandLine::Get(), TEXT("WebGPUTraceDump="), Value); return Value; }();
		const int32 Draw = GTraceDrawIndex++;
		const bool bIndirect = GTraceIndirect.Buffer != nullptr;
		if (bIndirect)
		{
			GTraceWindows.Add(GTraceIndirect);
			GTraceIndirect.Buffer = nullptr;
		}
		if (Filter.IsEmpty() || GTraceWindows.Num() == 0)
		{
			return;
		}
		// "pass:<name part>" matches the render pass's name (depth passes bind no textures), anything else a bound texture's
		bool bMatch = false;
		// "indirect" matches every indirect draw (the instanced meshes' counts live in their argument buffers)
		// "indirect:<pass part>" only those of matching render passes
		const bool bIndirectFilter = Filter == TEXT("indirect") || Filter.StartsWith(TEXT("indirect:"));
		const bool bByTexture = !Filter.StartsWith(TEXT("pass:")) && !bIndirectFilter;
		if (Filter.StartsWith(TEXT("pass:")))
		{
			bMatch = GTracePass.Contains(Filter.Mid(5));
		}
		bMatch |= bIndirectFilter && bIndirect && (Filter.Len() <= 9 || GTracePass.Contains(Filter.Mid(9)));
		for (const FString& Texture : GTraceTextures) { bMatch |= bByTexture && Texture.Contains(Filter); }
		if (!bMatch)
		{
			return;
		}
		// The indirect filter dumps one frame of instance data and arguments (the plain uniform buffers would flood the log)
		static uint32 GIndirectFrame = 0;
		if (bIndirectFilter)
		{
			if (GIndirectFrame == 0)
			{
				GIndirectFrame = GFrameNumberRenderThread;
			}
			if (GIndirectFrame != GFrameNumberRenderThread)
			{
				return;
			}
		}
		for (const FTraceWindow& Window : GTraceWindows)
		{
			if (bIndirectFilter && Window.Name.StartsWith(TEXT("ub:")))
			{
				continue;
			}
			const FString Label = FString::Printf(TEXT("%s@draw%d(%hs/%hs,%s)"), *Window.Name, Draw, VertexShader, PixelShader, *GTracePass.Replace(TEXT(" "), TEXT("_")));
			UE_LOGF(LogWebGPU, Display, "TRACE   dump %ls +%llu %u bytes (texture match *%ls*)", *Label, (unsigned long long)Window.Offset, Window.Size, *Filter);
			DumpBufferWindow(Window.Buffer, Label, Window.Offset, Window.Size);
		}
	}

	void RingAllocate(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
	{
		FSubmitStats::Add(EStat::RingAllocs);
		FSubmitStats::Add(EStat::RingBytes, Size);
		if (SubmitLevers().bRingBatch)
		{
			GBatchedRing.Allocate(Data, Size, OutBuffer, OutOffset);
		}
		else
		{
			FSubmitStats::Add(EStat::RingWrites);
			Exec().Ring.Allocate(Data, Size, OutBuffer, OutOffset);
		}
	}

	bool UniformRingWrite(const void* Data, uint32 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
	{
		// Each slot keeps room for a whole 64 KB block past it, so a shader's binding of this buffer stays inside the ring
		const uint64 Aligned = Align(uint64(FMath::Max<uint32>(Size, 16)), uint64(256));
		const bool bNeedsWrap = (GUniformRingOffset + Aligned + 65536 > UniformRingSize);
		const uint64 TailGap = bNeedsWrap ? (UniformRingSize - GUniformRingOffset) : 0;
		if (GUniformRingSinceFrame + TailGap + Aligned > UniformRingSize - 65536)
		{
			// Never wrap over single-frame uniform bytes allocated earlier in this frame (even across mid-frame submits);
			// caller spills to a standalone owned buffer.
			return false;
		}
		if (!GUniformRing)
		{
			WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
			Desc.size = UniformRingSize;
			Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst | (BufferDumpsEnabled() ? WGPUBufferUsage_CopySrc : WGPUBufferUsage_None);   // Trace dumps copy from it
			GUniformRing = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
		}
		if (bNeedsWrap)
		{
			FlushUniformPending();
			GUniformRingSinceFrame += TailGap;
			GUniformRingOffset = 0;
		}
		OutBuffer = GUniformRing;
		OutOffset = GUniformRingOffset;
		GUniformRingOffset += Aligned;
		GUniformRingSinceFrame += Aligned;
		if (SubmitLevers().bBatchUniformRing)
		{
			// The slot joins the run written at the submit (slots are allocated in order, so runs are contiguous
			// until the ring wraps, which flushes first); every draw that reads it runs after that write
			if (GUniformPending.Num() && GUniformPendingBase + uint64(GUniformPending.Num()) != OutOffset)
			{
				FlushUniformPending();
			}
			if (GUniformPending.Num() == 0)
			{
				GUniformPendingBase = OutOffset;
			}
			const int32 At = GUniformPending.Num();
			GUniformPending.AddZeroed(int32(Aligned));
			FMemory::Memcpy(GUniformPending.GetData() + At, Data, Size);
			return true;
		}
		const uint32 WriteSize = Align(Size, 4u);
		if (WriteSize == Size)
		{
			wgpuQueueWriteBuffer(GWebGPU.Queue, OutBuffer, OutOffset, Data, Size);
		}
		else
		{
			TArray<uint8> Padded; Padded.SetNumZeroed(WriteSize);
			FMemory::Memcpy(Padded.GetData(), Data, Size);
			wgpuQueueWriteBuffer(GWebGPU.Queue, OutBuffer, OutOffset, Padded.GetData(), WriteSize);
		}
		FSubmitStats::Add(EStat::BufferWrites);
		return true;
	}

	bool StableBindingsEnabled()
	{
		const int32 Value = CVarStableUniformSlots.GetValueOnAnyThread();
		return Value > 0 || (Value < 0 && GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5);
	}

	bool StableUniformSlotWrite(FWebGPUUniformBuffer* UniformBuffer, const void* Data, uint32 Size)
	{
		if (!UniformSlotWrite(UniformSlotKey(UniformBuffer), Data, Size, UniformBuffer->Buffer, UniformBuffer->Offset))
		{
			return false;
		}
		UniformBuffer->bSlotBacked = true;
		UniformBuffer->SlotEpoch = GSlotEpoch;
		return true;
	}

	void RefreshUniformSlot(FWebGPUUniformBuffer* UniformBuffer)
	{
		if (!UniformBuffer->bSlotBacked || UniformBuffer->SlotEpoch == GSlotEpoch)
		{
			return;
		}
		FSubmitStats::Add(EStat::SlotReplaced);
		if (UniformBuffer->Shadow.Num() && StableUniformSlotWrite(UniformBuffer, UniformBuffer->Shadow.GetData(), uint32(UniformBuffer->Shadow.Num())))
		{
			return;
		}
		UniformBuffer->bSlotBacked = false;
		if (UniformRingWrite(UniformBuffer->Shadow.GetData(), uint32(UniformBuffer->Shadow.Num()), UniformBuffer->Buffer, UniformBuffer->Offset))
		{
			return;
		}
		// Uniform ring full for this submission: spill to a standalone owned uniform buffer.
		UniformBuffer->bRingBacked = false;
		UniformBuffer->Offset = 0;
		const uint32 DataSize = uint32(UniformBuffer->Shadow.Num());
		WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
		Desc.size = Align(uint64(FMath::Max<uint32>(DataSize, 16u)), uint64(16));
		Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst | (BufferDumpsEnabled() ? WGPUBufferUsage_CopySrc : WGPUBufferUsage_None);
		UniformBuffer->Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
		FSubmitStats::Add(EStat::UniformBuffersCreated);
		if (DataSize > 0)
		{
			const uint32 WriteSize = Align(DataSize, 4u);
			if (WriteSize == DataSize)
			{
				wgpuQueueWriteBuffer(GWebGPU.Queue, UniformBuffer->Buffer, 0, UniformBuffer->Shadow.GetData(), size_t(WriteSize));
			}
			else
			{
				TArray<uint8> Padded; Padded.SetNumZeroed(WriteSize);
				FMemory::Memcpy(Padded.GetData(), UniformBuffer->Shadow.GetData(), DataSize);
				wgpuQueueWriteBuffer(GWebGPU.Queue, UniformBuffer->Buffer, 0, Padded.GetData(), size_t(WriteSize));
			}
			FSubmitStats::Add(EStat::BufferWrites);
		}
	}

	// volatile arena: chunked so normal frames pin only 2 MiB on Wasm while heavy single-frame spikes
	// spill into additional chunks instead of wrapping over live single-frame buffers (even across mid-frame submits).
#if PLATFORM_WASM
	constexpr uint64 VolatileArenaSize = 2 * 1024 * 1024;
#else
	constexpr uint64 VolatileArenaSize = 8 * 1024 * 1024;
#endif
	struct FVolatileChunk
	{
		WGPUBuffer Buffer = nullptr;
		TArray<uint8> Shadow;
		uint64 Offset = 0;
		uint64 SinceFrame = 0;
		uint64 DirtyLo = ~uint64(0);
		uint64 DirtyHi = 0;
		/** Arena ranges [Key, Value) the GPU wrote (copies into volatile buffers): the CPU copy does not hold their bytes */
		TArray<TPair<uint64, uint64>> GpuRanges;
	};
	TArray<FVolatileChunk> GVolatileChunks;
	int32 GVolatileChunkIndex = 0;

	void UniformSlotsFrameEnd()
	{
		GSlotRestartPending = true;
		// Single-frame uniform ring and volatile arena allocations may remain live across mid-frame submits;
		// only reset per-frame overwrite protection at frame end.
		GUniformRingSinceFrame = 0;
		for (FVolatileChunk& Chunk : GVolatileChunks)
		{
			Chunk.SinceFrame = 0;
		}
		GVolatileChunkIndex = 0;
	}

	FVolatileChunk* FindVolatileChunk(WGPUBuffer Buffer)
	{
		if (!Buffer)
		{
			return nullptr;
		}
		for (FVolatileChunk& Chunk : GVolatileChunks)
		{
			if (Chunk.Buffer == Buffer)
			{
				return &Chunk;
			}
		}
		return nullptr;
	}

	void FlushVolatileChunk(FVolatileChunk& Chunk)
	{
		if (Chunk.DirtyHi > Chunk.DirtyLo)
		{
			auto Upload = [&Chunk](uint64 Lo, uint64 Hi)
			{
				if (Hi > Lo)
				{
					wgpuQueueWriteBuffer(GWebGPU.Queue, Chunk.Buffer, Lo, Chunk.Shadow.GetData() + Lo, size_t(Hi - Lo));
					FSubmitStats::Add(EStat::BufferWrites);
				}
			};
			// The upload goes around ranges the GPU wrote: the CPU copy's bytes there are older than the GPU's
			TArray<TPair<uint64, uint64>, TInlineAllocator<8>> Skip;
			for (const TPair<uint64, uint64>& Range : Chunk.GpuRanges)
			{
				if (Range.Key < Chunk.DirtyHi && Range.Value > Chunk.DirtyLo)
				{
					Skip.Add(Range);
				}
			}
			Skip.Sort([](const TPair<uint64, uint64>& A, const TPair<uint64, uint64>& B) { return A.Key < B.Key; });
			uint64 At = Chunk.DirtyLo;
			for (const TPair<uint64, uint64>& Range : Skip)
			{
				Upload(At, FMath::Min(Range.Key, Chunk.DirtyHi));
				At = FMath::Max(At, Range.Value);
			}
			Upload(At, Chunk.DirtyHi);
			FSubmitStats::NoteUpload([]() { return FString(TEXT("vbarena:batched")); }, Chunk.DirtyHi - Chunk.DirtyLo);
		}
		Chunk.DirtyLo = ~uint64(0);
		Chunk.DirtyHi = 0;
	}

	void FlushVolatileArena()
	{
		for (FVolatileChunk& Chunk : GVolatileChunks)
		{
			FlushVolatileChunk(Chunk);
		}
	}

	bool UsesVolatileArena(EBufferUsageFlags Usage, uint32 Size)
	{
		// only what binds as vertex or index data (no views, copies or readbacks of it), and small
		const EBufferUsageFlags Allowed = BUF_Volatile | BUF_VertexBuffer | BUF_IndexBuffer;
		return SubmitLevers().bVolatileArena && EnumHasAnyFlags(Usage, BUF_Volatile) && EnumHasAnyFlags(Usage, BUF_VertexBuffer | BUF_IndexBuffer)
			&& !EnumHasAnyFlags(Usage, ~Allowed) && Size > 0 && Size <= 256 * 1024;
	}

	void VolatileArenaAllocate(uint64 Size, WGPUBuffer& OutBuffer, uint64& OutOffset)
	{
		const uint64 Aligned = Align(FMath::Max<uint64>(Size, 4), uint64(256));
		auto EnsureChunk = [](int32 Index) -> FVolatileChunk&
		{
			while (GVolatileChunks.Num() <= Index)
			{
				FVolatileChunk& Created = GVolatileChunks.AddDefaulted_GetRef();
				WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
				Desc.size = VolatileArenaSize;
				Desc.usage = WGPUBufferUsage_Vertex | WGPUBufferUsage_Index | WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
				Created.Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
				Created.Shadow.SetNumZeroed(int32(VolatileArenaSize));
			}
			return GVolatileChunks[Index];
		};

		FVolatileChunk* Chunk = &EnsureChunk(GVolatileChunkIndex);
		for (;;)
		{
			const bool bNeedsWrap = (Chunk->Offset + Aligned > VolatileArenaSize);
			const uint64 TailGap = bNeedsWrap ? (VolatileArenaSize - Chunk->Offset) : 0;
			if (Chunk->SinceFrame + TailGap + Aligned > VolatileArenaSize)
			{
				// Never overwrite live single-frame bytes allocated earlier this frame (even across mid-frame submits):
				// spill to the next chunk.
				++GVolatileChunkIndex;
				Chunk = &EnsureChunk(GVolatileChunkIndex);
				continue;
			}
			if (bNeedsWrap)
			{
				FlushVolatileChunk(*Chunk);   // the dirty range must not span the wrap
				Chunk->SinceFrame += TailGap;
				Chunk->Offset = 0;
			}
			break;
		}
		OutBuffer = Chunk->Buffer;
		OutOffset = Chunk->Offset;
		if (Chunk->GpuRanges.Num() > 0)
		{
			// the range is handed out again: what the GPU wrote there before is no longer anyone's
			const uint64 Start = Chunk->Offset, End = Chunk->Offset + Aligned;
			Chunk->GpuRanges.RemoveAllSwap([Start, End](const TPair<uint64, uint64>& Range) { return Range.Key < End && Range.Value > Start; });
		}
		Chunk->Offset += Aligned;
		Chunk->SinceFrame += Aligned;
	}

	void VolatileArenaWrite(WGPUBuffer Buffer, uint64 Offset, const void* Data, uint64 Size)
	{
		FVolatileChunk* Chunk = FindVolatileChunk(Buffer);
		if (!Chunk || Size == 0 || Offset + Size > VolatileArenaSize)
		{
			return;
		}
		FMemory::Memcpy(Chunk->Shadow.GetData() + Offset, Data, Size);
		Chunk->DirtyLo = FMath::Min(Chunk->DirtyLo, Offset & ~uint64(3));
		Chunk->DirtyHi = FMath::Max(Chunk->DirtyHi, Align(Offset + Size, uint64(4)));
	}

	void VolatileArenaCopy(WGPUBuffer SrcBuffer, uint64 SrcOffset, WGPUBuffer DstBuffer, uint64 DstOffset, uint64 Size)
	{
		FVolatileChunk* SrcChunk = FindVolatileChunk(SrcBuffer);
		FVolatileChunk* DstChunk = FindVolatileChunk(DstBuffer);
		if (!SrcChunk || !DstChunk || Size == 0 || SrcOffset + Size > VolatileArenaSize || DstOffset + Size > VolatileArenaSize)
		{
			return;
		}
		FMemory::Memmove(DstChunk->Shadow.GetData() + DstOffset, SrcChunk->Shadow.GetData() + SrcOffset, Size);
		DstChunk->DirtyLo = FMath::Min(DstChunk->DirtyLo, DstOffset & ~uint64(3));
		DstChunk->DirtyHi = FMath::Max(DstChunk->DirtyHi, Align(DstOffset + Size, uint64(4)));
	}

	void VolatileArenaNoteGpuWrite(WGPUBuffer Buffer, uint64 Offset, uint64 Size)
	{
		FVolatileChunk* Chunk = FindVolatileChunk(Buffer);
		if (Chunk && Size > 0)
		{
			Chunk->GpuRanges.Add(MakeTuple(Offset, Offset + Size));
		}
	}

	bool VolatileArenaHasGpuWrites(WGPUBuffer Buffer, uint64 Offset, uint64 Size)
	{
		FVolatileChunk* Chunk = FindVolatileChunk(Buffer);
		if (!Chunk)
		{
			return false;
		}
		for (const TPair<uint64, uint64>& Range : Chunk->GpuRanges)
		{
			if (Range.Key < Offset + Size && Range.Value > Offset)
			{
				return true;
			}
		}
		return false;
	}

	void VolatileArenaCopyInOrder(WGPUCommandEncoder Encoder, WGPUBuffer SrcBuffer, uint64 SrcOffset, WGPUBuffer DstBuffer, uint64 DstOffset, uint64 Size)
	{
		Size = Align(Size, uint64(4));
		if (!SrcBuffer || !DstBuffer || !Encoder || Size == 0 || SrcOffset + Size > VolatileArenaSize || DstOffset + Size > VolatileArenaSize)
		{
			return;
		}
		if (SrcBuffer != DstBuffer)
		{
			wgpuCommandEncoderCopyBufferToBuffer(Encoder, SrcBuffer, SrcOffset, DstBuffer, DstOffset, Size);
			return;
		}
		// a copy never has one buffer as both its source and its destination
		WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
		Desc.size = Size;
		Desc.usage = WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
		WGPUBuffer Through = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
		wgpuCommandEncoderCopyBufferToBuffer(Encoder, SrcBuffer, SrcOffset, Through, 0, Size);
		wgpuCommandEncoderCopyBufferToBuffer(Encoder, Through, 0, DstBuffer, DstOffset, Size);
		wgpuBufferRelease(Through);   // the encoder keeps it until the copies ran
	}

	void RingFlushAndReset()
	{
		FlushVolatileArena();
		FlushUniformPending();
		FlushUniformSlots();
		GBatchedRing.FlushAndReset();
		Exec().Ring.Reset();
	}
}
