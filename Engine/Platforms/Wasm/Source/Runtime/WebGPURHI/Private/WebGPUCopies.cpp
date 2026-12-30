// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Texture copies and uploads.

#include "WebGPUCopies.h"
#include "RHICommandList.h"
#include "RHITextureUtils.h"
#include "WebGPUBindGroups.h"
#include "WebGPUDepthAspectCopy.h"
#include "Misc/ScopeExit.h"

using namespace UE::WebGPU;

namespace UE::WebGPU
{
	/** Executor: uploads one subresource of tightly packed rows */
	void UploadSubresource(FWebGPUTexture* Texture, uint32 MipIndex, uint32 Layer, FIntVector Offset, FIntVector Size, const uint8* Data, uint32 RowPitch, uint32 RowsPerImage)
	{
		const FRHITextureDesc& Desc = Texture->GetDesc();
		const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
		// WebGPU cannot write depth or stencil aspects from the queue; such textures start cleared by their first pass
		if (WebGPUGetFormat(Desc.Format).bDepth || WebGPUGetFormat(Desc.Format).bStencil)
		{
			return;
		}
		WGPUTexelCopyTextureInfo Destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		Destination.texture = Texture->Texture;
		Destination.mipLevel = MipIndex;
		Destination.origin = { uint32(Offset.X), uint32(Offset.Y), uint32(Desc.IsTexture3D() ? Offset.Z : Layer) };
		Destination.aspect = WGPUTextureAspect_All;
		WGPUTexelCopyBufferLayout Layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
		Layout.offset = 0;
		Layout.bytesPerRow = RowPitch;
		Layout.rowsPerImage = RowsPerImage;
		// Copies of block-compressed formats cover whole blocks
		const uint32 BlockX = Info.BlockSizeX, BlockY = Info.BlockSizeY;
		// (AlignArbitrary: Align needs a power of two, and ASTC has 6x6, 10x10 and 12x12 blocks)
		WGPUExtent3D Extent = { uint32(AlignArbitrary(Size.X, BlockX)), uint32(AlignArbitrary(Size.Y, BlockY)), uint32(FMath::Max(Size.Z, 1)) };
		const uint64 Bytes = uint64(RowPitch) * RowsPerImage * Extent.depthOrArrayLayers;
		if (WebGPUGetFormat(Desc.Format).bA8AsRGBA)
		{
			// PF_A8 into RGBA8 (WebGPU has no alpha-only format): (0, 0, 0, a), as D3D samples A8
			TArray<uint8> Expanded;
			Expanded.SetNumZeroed(int32(Bytes * 4));
			for (int64 Index = 0; Index < int64(Bytes); ++Index)
			{
				Expanded[Index * 4 + 3] = Data[Index];
			}
			Layout.bytesPerRow = RowPitch * 4;
			wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Expanded.GetData(), size_t(Expanded.Num()), &Layout, &Extent);
			return;
		}
		if (WebGPUGetFormat(Desc.Format).bUnorm16AsFloat)
		{
			// 16-bit unorm data into a 32-bit float texture: twice the size, converted per component
			TArray<float> Converted;
			Converted.SetNumUninitialized(int32(Bytes / 2));
			const uint16* Source = reinterpret_cast<const uint16*>(Data);
			for (int32 Index = 0; Index < Converted.Num(); ++Index)
			{
				Converted[Index] = float(Source[Index]) / 65535.0f;
			}
			Layout.bytesPerRow = RowPitch * 2;
			wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Converted.GetData(), size_t(Bytes * 2), &Layout, &Extent);
			return;
		}
		if (WebGPUGetFormat(Desc.Format).bSnorm16AsFloat)
		{
			// 16-bit snorm data into a 32-bit float texture, as D3D decodes snorm (-32768 and -32767 both -1)
			TArray<float> Converted;
			Converted.SetNumUninitialized(int32(Bytes / 2));
			const int16* Source = reinterpret_cast<const int16*>(Data);
			for (int32 Index = 0; Index < Converted.Num(); ++Index)
			{
				Converted[Index] = FMath::Max(float(Source[Index]) / 32767.0f, -1.0f);
			}
			Layout.bytesPerRow = RowPitch * 2;
			wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Converted.GetData(), size_t(Bytes * 2), &Layout, &Extent);
			return;
		}
		if (WebGPUGetFormat(Desc.Format).bUnorm16AsHalf)
		{
			// 16-bit unorm data into a 16-bit float texture (no unorm16 formats on this adapter): same size, converted per component
			TArray<uint16> Converted;
			Converted.SetNumUninitialized(int32(Bytes / 2));
			const uint16* Source = reinterpret_cast<const uint16*>(Data);
			for (int32 Index = 0; Index < Converted.Num(); ++Index)
			{
				Converted[Index] = FFloat16(float(Source[Index]) / 65535.0f).Encoded;
			}
			wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Converted.GetData(), size_t(Bytes), &Layout, &Extent);
			return;
		}
		if (WebGPUGetFormat(Desc.Format).bSnorm16AsHalf)
		{
			// 16-bit snorm data into a 16-bit float texture, as D3D decodes snorm (-32768 and -32767 both -1)
			TArray<uint16> Converted;
			Converted.SetNumUninitialized(int32(Bytes / 2));
			const int16* Source = reinterpret_cast<const int16*>(Data);
			for (int32 Index = 0; Index < Converted.Num(); ++Index)
			{
				Converted[Index] = FFloat16(FMath::Max(float(Source[Index]) / 32767.0f, -1.0f)).Encoded;
			}
			wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Converted.GetData(), size_t(Bytes), &Layout, &Extent);
			return;
		}
		wgpuQueueWriteTexture(GWebGPU.Queue, &Destination, Data, size_t(Bytes), &Layout, &Extent);
	}
}

void FWebGPUCommandContext::RHICopyTexture(FRHITexture* SourceTexture, FRHITexture* DestTexture, const FRHICopyTextureInfo& CopyInfo)
{
	FWebGPUTexture* ReadbackDest = static_cast<FWebGPUTexture*>(DestTexture->GetTextureBaseRHI());
	// The CPU path holds what RHIMapStagingSurface returns: the destination's mip 0, slice 0 (as D3D12 maps subresource 0). A
	// copy into another mip or slice (or of several mips) goes to the texture as any copy, and leaves the mapped contents as
	// they are (UE-413060: it used to land at (0,0) of slice 0). A 3D destination always goes to the texture: its map reads
	// every depth slice back from it
	if (EnumHasAnyFlags(ReadbackDest->GetDesc().Flags, TexCreate_CPUReadback) && CopyInfo.NumMips <= 1 && !ReadbackDest->GetDesc().IsTexture3D()
		&& CopyInfo.DestMipIndex == 0 && CopyInfo.DestSliceIndex == 0)
	{
		// A copy into a readback texture goes to a mapped buffer, submitted and mapped at once, so the readback's fence and
		// RHIMapStagingSurface find the bytes on the CPU (FRHIGPUTextureReadback was a synchronous read at Lock)
		FWebGPUTexture* SourceBase = static_cast<FWebGPUTexture*>(SourceTexture->GetTextureBaseRHI());
		const uint32 Generation = ReadbackDest->Readback->Issued.fetch_add(1) + 1;
		// The memory this copy's map reads into (UE's tight layout of the copied region), taken and sized here on the issuing
		// thread: the map callback allocates no readback memory and never writes what RHIMapStagingSurface reads. Its
		// placement (UE-413060): where those rows go in the destination's contents, in the destination's block layout at its
		// extent's pitch, at DestPosition and clipped to the extent. A copy at (0,0) of the whole extent is whole: its bytes
		// already are the contents' layout and replace them with no copy. Any other is a part: the reader copies its rows into
		// the contents, the bytes around it kept (WebGPUWaitAndTakeNewest). With NumSlices > 1, slice 0 (the mapped one) gets
		// the first source slice
		TArray<uint8> Landing;
		FWebGPUReadbackPlacement Placement;
		{
			const FRHITextureDesc& SourceDesc = SourceBase->GetDesc();
			const FPixelFormatInfo& Info = GPixelFormats[SourceDesc.Format];
			const uint32 Width = CopyInfo.Size.X > 0 ? uint32(CopyInfo.Size.X) : uint32(FMath::Max(SourceDesc.Extent.X >> CopyInfo.SourceMipIndex, 1));
			const uint32 Height = CopyInfo.Size.Y > 0 ? uint32(CopyInfo.Size.Y) : uint32(FMath::Max(SourceDesc.Extent.Y >> CopyInfo.SourceMipIndex, 1));
			const uint32 TightPitch = FMath::DivideAndRoundUp<uint32>(Width, Info.BlockSizeX) * Info.BlockBytes;
			const uint32 Rows = FMath::DivideAndRoundUp<uint32>(Height, Info.BlockSizeY);
			Landing = ReadbackDest->Readback->TakeLanding(TightPitch * Rows);
			const FRHITextureDesc& DestDesc = ReadbackDest->GetDesc();
			const FPixelFormatInfo& DestInfo = GPixelFormats[DestDesc.Format];
			const uint32 DestPitch = FMath::DivideAndRoundUp<uint32>(uint32(DestDesc.Extent.X), DestInfo.BlockSizeX) * DestInfo.BlockBytes;
			const uint32 DestRows = FMath::DivideAndRoundUp<uint32>(uint32(DestDesc.Extent.Y), DestInfo.BlockSizeY);
			// DestPosition in whole blocks of the destination (a block-compressed copy's position is a multiple of the block)
			const uint32 DestByte = uint32(FMath::Max(CopyInfo.DestPosition.X, 0)) / DestInfo.BlockSizeX * DestInfo.BlockBytes;
			const uint32 DestRow = uint32(FMath::Max(CopyInfo.DestPosition.Y, 0)) / DestInfo.BlockSizeY;
			Placement.bWhole = DestByte == 0 && DestRow == 0 && TightPitch == DestPitch && Rows == DestRows;
			Placement.DestOffset = uint64(DestRow) * DestPitch + DestByte;
			Placement.DestPitch = DestPitch;
			Placement.TightPitch = TightPitch;
			Placement.RowBytes = DestByte < DestPitch ? FMath::Min(TightPitch, DestPitch - DestByte) : 0;
			Placement.Rows = DestRow < DestRows ? FMath::Min(Rows, DestRows - DestRow) : 0;
			Placement.ContentsBytes = uint64(DestPitch) * DestRows;
		}
		GWebGPUExecutor.Enqueue([Source = TRefCountPtr<FWebGPUTexture>(SourceBase), Dest = TRefCountPtr<FWebGPUTexture>(ReadbackDest), CopyInfo, Generation, this,
			Landing = MoveTemp(Landing), Placement]() mutable
		{
			ON_SCOPE_EXIT { DeferRelease(Source); DeferRelease(Dest); };   // released once the GPU work that uses it is done
			const FRHITextureDesc& SourceDesc = Source->GetDesc();
			const FPixelFormatInfo& Info = GPixelFormats[SourceDesc.Format];
			const uint32 SourceMip = CopyInfo.SourceMipIndex;
			const uint32 Width = CopyInfo.Size.X > 0 ? uint32(CopyInfo.Size.X) : uint32(FMath::Max(SourceDesc.Extent.X >> SourceMip, 1));
			const uint32 Height = CopyInfo.Size.Y > 0 ? uint32(CopyInfo.Size.Y) : uint32(FMath::Max(SourceDesc.Extent.Y >> SourceMip, 1));
			const uint32 Columns = FMath::DivideAndRoundUp<uint32>(Width, Info.BlockSizeX), Rows = FMath::DivideAndRoundUp<uint32>(Height, Info.BlockSizeY);
			// rows as the WebGPU texture stores them (A8 as RGBA8, unorm16 as 32-bit floats: wider than UE's), handed out in UE's
			const uint32 TightPitch = Columns * Info.BlockBytes, Pitch = Align(Columns * WebGPUStoredBlockBytes(SourceDesc.Format), 256u);
			check(uint64(Landing.Num()) == uint64(TightPitch) * Rows);   // the same size as on the issuing thread
			WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
			Desc.size = uint64(Pitch) * Rows;
			Desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
			WGPUBuffer Staging = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
			EndPassIfOpen();
			EnsureEncoder();
			WGPUTexelCopyTextureInfo From = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			From.texture = Source->GetTexture();
			From.mipLevel = SourceMip;
			// a 3D source's depth slice is SourcePosition.Z (VerifyTextureContents reads each slice so); an array's is the slice index
			From.origin = { uint32(CopyInfo.SourcePosition.X), uint32(CopyInfo.SourcePosition.Y), SourceDesc.IsTexture3D() ? uint32(CopyInfo.SourcePosition.Z) : CopyInfo.SourceSliceIndex };
			WGPUTexelCopyBufferInfo To = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
			To.buffer = Staging;
			To.layout.bytesPerRow = Pitch;
			To.layout.rowsPerImage = Rows;
			const WGPUExtent3D Extent = { uint32(AlignArbitrary(Width, Info.BlockSizeX)), uint32(AlignArbitrary(Height, Info.BlockSizeY)), 1 };
			wgpuCommandEncoderCopyTextureToBuffer(Exec().Encoder, &From, &To, &Extent);
			SubmitPending();
			// The back buffer is PF_B8G8R8A8 to UE; on an rgba8unorm surface its bytes come out RGBA, so the copy's
			// readers (staging surfaces: engine screenshots) would see red and blue swapped
			const bool bSwapRB = Source->bIsBackBuffer && Source->Viewport && Source->Viewport->SurfaceFormat == WGPUTextureFormat_RGBA8Unorm
				&& SourceDesc.Format == PF_B8G8R8A8;
			struct FMapRequest
			{
				TRefCountPtr<FWebGPUTexture> Keep; WGPUBuffer Staging; uint32 Rows, TightPitch, Pitch, Generation, Columns; EPixelFormat Format; bool bSwapRB;
				TArray<uint8> Bytes;
				FWebGPUReadbackPlacement Placement;   // where the reader puts Bytes in the texture's contents (UE-413060)
#if !UE_BUILD_SHIPPING
				double SubmittedAt = FPlatformTime::Seconds();   // the frame loop's pacing counters, read by a paired base-against-change comparison; nothing gates on them (submit to callback)
#endif
			};
			FMapRequest* Request = new FMapRequest{ Dest, Staging, Rows, TightPitch, Pitch, Generation, Columns, SourceDesc.Format, bSwapRB, MoveTemp(Landing), Placement };
			GWebGPUExecutor.BeginAsync();
			WGPUBufferMapCallbackInfo Callback = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
			Callback.mode = WebGPUExecutorCallbackMode();   // runs on the executor (WebGPUPrivate.h)
			Callback.userdata1 = Request;
			Callback.callback = [](WGPUMapAsyncStatus Status, WGPUStringView, void* User1, void*)
			{
				FMapRequest* Map = static_cast<FMapRequest*>(User1);
#if !UE_BUILD_SHIPPING
				GWebGPUWaitStats.AddMapLatency(Map->SubmittedAt);
				GWebGPUWaitStats.AddCallbackWait(GWebGPUExecutor.GetPreviousPumpStart());
#endif
				// Read without the bindings' wasm-heap copy of the mapping (WebGPUReadStoredRows), into the request's own memory,
				// never into what a reader holds. Only a successful map whose read succeeded hands bytes over: a failed read counts
				// as a failed map (the map logs it), never zeros over a good copy
				const bool bWasMapped = Status == WGPUMapAsyncStatus_Success;
				bool bMapped = bWasMapped;
#if !UE_BUILD_SHIPPING
				if (WebGPUTestFailsMap(Map->Generation))
				{
					bMapped = false;
					FMemory::Memset(Map->Bytes.GetData(), 0xDB, Map->Bytes.Num());   // poison: a failed map must never be read
				}
#endif
				bool bRead = false;
				if (bMapped)
				{
					bRead = WebGPUReadStoredRows(Map->Staging, Map->Format, Map->Rows, Map->Columns, Map->Pitch, Map->Bytes.GetData(), Map->TightPitch);
#if !UE_BUILD_SHIPPING
					if (bRead && WebGPUTestFailsMapRead(Map->Generation))
					{
						bRead = false;
						FMemory::Memset(Map->Bytes.GetData(), 0xDB, Map->Bytes.Num());   // poison: a failed read must never be published
					}
#endif
					bMapped = bRead;
				}
				if (bRead && Map->bSwapRB)
				{
					uint8* Bytes = Map->Bytes.GetData();
					for (int32 At = 0; At + 3 < Map->Bytes.Num(); At += 4)
					{
						Swap(Bytes[At], Bytes[At + 2]);
					}
				}
				if (bWasMapped)
				{
					wgpuBufferUnmap(Map->Staging);
				}
				// destroyed, not only released: a released map-read buffer keeps its mapping memory until a garbage collection
				WebGPUDeferDestroy(Map->Staging);
				WebGPUFinishMapHandOver(Map->Generation, [Map, bMapped]()
				{
					Map->Keep->Readback->HandOver(Map->Generation, bMapped, Map->Bytes, Map->Placement);
					DeferRelease(Map->Keep);
					delete Map;   // frees any memory the hand-over left (the spare was full), on the executor
				});
				GWebGPUExecutor.EndAsync();
			};
			wgpuBufferMapAsync(Staging, WGPUMapMode_Read, 0, uint64(Pitch) * Rows, Callback);
		});
		return;
	}
	GWebGPUExecutor.Enqueue([Source = TRefCountPtr<FWebGPUTexture>(static_cast<FWebGPUTexture*>(SourceTexture->GetTextureBaseRHI())),
		Dest = TRefCountPtr<FWebGPUTexture>(static_cast<FWebGPUTexture*>(DestTexture->GetTextureBaseRHI())), CopyInfo]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Source); DeferRelease(Dest); };   // released once the GPU work that uses it is done
		FExecState& S = Exec();
		EndPassIfOpen();
		EnsureEncoder();
		NoteDepthStencilWrites(Dest.GetReference(), Dest.GetReference());   // a depth-stencil destination's aspect copies are stale
		const FRHITextureDesc& SourceDesc = Source->GetDesc();
		for (uint32 Mip = 0; Mip < FMath::Max(CopyInfo.NumMips, 1u); ++Mip)
		{
			const uint32 SourceMip = CopyInfo.SourceMipIndex + Mip;
			// The given size is mip 0's: each further mip is half as large (UE's FRHICopyTextureInfo with NumMips > 1)
			FIntVector Size(FMath::Max(CopyInfo.Size.X >> Mip, 1), FMath::Max(CopyInfo.Size.Y >> Mip, 1), FMath::Max(CopyInfo.Size.Z >> Mip, 1));
			if (CopyInfo.Size == FIntVector::ZeroValue)
			{
				Size = FIntVector(FMath::Max(SourceDesc.Extent.X >> SourceMip, 1), FMath::Max(SourceDesc.Extent.Y >> SourceMip, 1), SourceDesc.IsTexture3D() ? FMath::Max(SourceDesc.Depth >> SourceMip, 1) : 1);
			}
			WGPUTexelCopyTextureInfo From = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			From.texture = Source->GetTexture();
			From.mipLevel = SourceMip;
			// with NumMips > 1 the positions are mip 0's too, halved for each further mip (as the size; as D3D12)
			From.origin = { uint32(CopyInfo.SourcePosition.X >> Mip), uint32(CopyInfo.SourcePosition.Y >> Mip), SourceDesc.IsTexture3D() ? uint32(CopyInfo.SourcePosition.Z >> Mip) : CopyInfo.SourceSliceIndex };
			WGPUTexelCopyTextureInfo To = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
			To.texture = Dest->GetTexture();
			To.mipLevel = CopyInfo.DestMipIndex + Mip;
			To.origin = { uint32(CopyInfo.DestPosition.X >> Mip), uint32(CopyInfo.DestPosition.Y >> Mip), Dest->GetDesc().IsTexture3D() ? uint32(CopyInfo.DestPosition.Z >> Mip) : CopyInfo.DestSliceIndex };
			// Compressed formats copy whole blocks: a mip smaller than a block copies its one (physical) block
			const FPixelFormatInfo& Block = GPixelFormats[SourceDesc.Format];
			const FPixelFormatInfo& DestBlock = GPixelFormats[Dest->GetDesc().Format];
			WGPUExtent3D Extent = { uint32(AlignArbitrary(Size.X, Block.BlockSizeX)), uint32(AlignArbitrary(Size.Y, Block.BlockSizeY)), SourceDesc.IsTexture3D() ? uint32(Size.Z) : FMath::Max(CopyInfo.NumSlices, 1u) };
			const bool bSameBlockSize = Block.BlockSizeX == DestBlock.BlockSizeX && Block.BlockSizeY == DestBlock.BlockSizeY;
			if (!bSameBlockSize && Block.BlockBytes == DestBlock.BlockBytes && Block.BlockSizeX == 1 && Block.BlockSizeY == 1 && !SourceDesc.IsTexture3D())
			{
				// Uncompressed texels into compressed blocks of the same size (the procedural bake and Lumen SurfaceCache
				// Compress=2 write BC7/BC5/BC6H blocks as RGBA32/RG32 texels): WebGPU copies only between formats of one
				// family, so the blocks go through a reusable scratch buffer (rows aligned to 256 bytes) instead of
				// creating and destroying a WGPUBuffer per page update.
				const uint32 BytesPerRow = uint32(Align(uint64(Extent.width) * Block.BlockBytes, uint64(256)));
				const uint64 NeededSize = uint64(BytesPerRow) * Extent.height * Extent.depthOrArrayLayers;
				static WGPUBuffer GBlockCopyScratch = nullptr;
				static uint64 GBlockCopyScratchSize = 0;
				static WGPUDevice GBlockCopyScratchDevice = nullptr;
				if (GBlockCopyScratchDevice != GWebGPU.Device || !GBlockCopyScratch || GBlockCopyScratchSize < NeededSize)
				{
					if (GBlockCopyScratch && GBlockCopyScratchDevice == GWebGPU.Device)
					{
						wgpuBufferRelease(GBlockCopyScratch);
					}
					WGPUBufferDescriptor BufferDesc = WGPU_BUFFER_DESCRIPTOR_INIT;
					BufferDesc.size = Align(FMath::Max<uint64>(NeededSize, 65536), uint64(4096));
					BufferDesc.usage = WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
					GBlockCopyScratch = wgpuDeviceCreateBuffer(GWebGPU.Device, &BufferDesc);
					GBlockCopyScratchSize = BufferDesc.size;
					GBlockCopyScratchDevice = GWebGPU.Device;
				}
				WGPUTexelCopyBufferInfo Through = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
				Through.buffer = GBlockCopyScratch;
				Through.layout.offset = 0;
				Through.layout.bytesPerRow = BytesPerRow;
				Through.layout.rowsPerImage = Extent.height;
				wgpuCommandEncoderCopyTextureToBuffer(S.Encoder, &From, &Through, &Extent);
				const WGPUExtent3D BlockExtent = { Extent.width * DestBlock.BlockSizeX, Extent.height * DestBlock.BlockSizeY, Extent.depthOrArrayLayers };
				wgpuCommandEncoderCopyBufferToTexture(S.Encoder, &Through, &To, &BlockExtent);
				continue;
			}
			wgpuCommandEncoderCopyTextureToTexture(S.Encoder, &From, &To, &Extent);
		}
	});
}

namespace
{
	/**
	 * Executor: a copy into a volatile buffer, which is a range of the shared volatile arena. The arena uploads its CPU copy
	 * once per submission, before it, so a GPU copy written into the buffer's range was overwritten by a later upload that
	 * covered the range. As a write-lock does, the destination takes a fresh range (draws already encoded keep the old one).
	 * When every byte involved is in the CPU copy, the copy is made there; otherwise the GPU fills the new range in encoder
	 * order and the batched upload leaves that range alone.
	 */
	void CopyIntoVolatileBuffer(WGPUCommandEncoder Encoder, FWebGPUBuffer* From, uint64 SrcOffset, FWebGPUBuffer* To, uint64 DstOffset, uint64 Size)
	{
		if (DstOffset >= To->AllocatedSize)
		{
			return;
		}
		Size = FMath::Min(Size, To->AllocatedSize - DstOffset);
		WGPUBuffer PreviousBuffer = To->Buffer;
		const uint64 PreviousOffset = To->ArenaOffset;
		WGPUBuffer SourceBuffer = From->Buffer;
		const uint64 SourceOffset = SrcOffset + From->ArenaOffset;   // read before the move: the source can be the destination
		const bool bPartial = DstOffset != 0 || Size < To->AllocatedSize;
		const bool bOnCpu = From->bArena && !VolatileArenaHasGpuWrites(SourceBuffer, SourceOffset, Size)
			&& !(bPartial && VolatileArenaHasGpuWrites(PreviousBuffer, PreviousOffset, To->AllocatedSize));
		VolatileArenaAllocate(To->AllocatedSize, To->Buffer, To->ArenaOffset);
		if (bOnCpu)
		{
			if (bPartial)
			{
				VolatileArenaCopy(PreviousBuffer, PreviousOffset, To->Buffer, To->ArenaOffset, To->AllocatedSize);
			}
			VolatileArenaCopy(SourceBuffer, SourceOffset, To->Buffer, To->ArenaOffset + DstOffset, Size);
			return;
		}
		if (bPartial)
		{
			VolatileArenaCopyInOrder(Encoder, PreviousBuffer, PreviousOffset, To->Buffer, To->ArenaOffset, To->AllocatedSize);
		}
		if (From->bArena)
		{
			VolatileArenaCopyInOrder(Encoder, SourceBuffer, SourceOffset, To->Buffer, To->ArenaOffset + DstOffset, Size);
		}
		else
		{
			wgpuCommandEncoderCopyBufferToBuffer(Encoder, SourceBuffer, SourceOffset, To->Buffer, To->ArenaOffset + DstOffset, Size);
		}
		VolatileArenaNoteGpuWrite(To->Buffer, To->ArenaOffset, To->AllocatedSize);
	}
}

void FWebGPUCommandContext::RHICopyBufferRegion(FRHIBuffer* DestBuffer, uint64 DstOffset, FRHIBuffer* SourceBuffer, uint64 SrcOffset, uint64 NumBytes)
{
	GWebGPUExecutor.Enqueue([Dest = TRefCountPtr<FRHIBuffer>(DestBuffer), Source = TRefCountPtr<FRHIBuffer>(SourceBuffer), DstOffset, SrcOffset, NumBytes]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Dest); DeferRelease(Source); };   // released once the GPU work that uses it is done
		EndPassIfOpen();
		EnsureEncoder();
		FWebGPUBuffer* From = static_cast<FWebGPUBuffer*>(Source.GetReference());
		FWebGPUBuffer* To = static_cast<FWebGPUBuffer*>(Dest.GetReference());
		// typed UAV writes of narrow formats not yet in the packed bytes (a pixel shader's) reach the copy
		if (WebGPUHasTwinWrites())
		{
			WebGPUPackTwinWrites(Exec().Encoder);
		}
		if (To->bArena)
		{
			CopyIntoVolatileBuffer(Exec().Encoder, From, SrcOffset, To, DstOffset, Align(NumBytes, uint64(4)));
		}
		else
		{
			wgpuCommandEncoderCopyBufferToBuffer(Exec().Encoder, From->Buffer, SrcOffset + From->ArenaOffset, To->Buffer, DstOffset + To->ArenaOffset, Align(NumBytes, uint64(4)));
		}
		// and a narrow typed view of the destination reads what was copied (WebGPUTypedBuffers.cpp)
		WebGPURefillTwinInOrder(To, Exec().Encoder);
	});
}

FRHILockTextureResult FWebGPUDynamicRHI::RHILockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments)
{
	FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(Arguments.Texture);
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
	const int32 Width = FMath::Max(Desc.Extent.X >> Arguments.MipIndex, 1), Height = FMath::Max(Desc.Extent.Y >> Arguments.MipIndex, 1);
	const uint32 Stride = uint32(FMath::DivideAndRoundUp<int32>(Width, Info.BlockSizeX) * Info.BlockBytes);
	const uint32 Rows = uint32(FMath::DivideAndRoundUp<int32>(Height, Info.BlockSizeY));
	const uint32 Slice = Arguments.ArrayIndex * (Desc.IsTextureCube() ? 6 : 1) + uint32(Arguments.FaceIndex);
	FRHILockTextureResult Result{};
	FScopeLock Lock(&LocksSection);
	TArray<uint8>& Memory = TextureLocks.Add(MakeTuple(Arguments.Texture, Arguments.MipIndex, Slice));
	if (Arguments.LockMode == RLM_ReadOnly)
	{
		uint32 BytesPerPixel = 0;
		ReadTextureRegion(Texture, FIntRect(0, 0, Width, Height), Arguments.MipIndex, Slice, Memory, BytesPerPixel);
	}
	else
	{
		Memory.SetNumZeroed(int32(uint64(Stride) * Rows));
	}
	Result.Data = Memory.GetData();
	Result.Stride = Stride;
	Result.ByteCount = Memory.Num();
	return Result;
}

void FWebGPUDynamicRHI::RHIUnlockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments)
{
	FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(Arguments.Texture);
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const uint32 Slice = Arguments.ArrayIndex * (Desc.IsTextureCube() ? 6 : 1) + uint32(Arguments.FaceIndex);
	TArray<uint8> Memory;
	{
		FScopeLock Lock(&LocksSection);
		TextureLocks.RemoveAndCopyValue(MakeTuple(Arguments.Texture, Arguments.MipIndex, Slice), Memory);
	}
	if (Arguments.LockMode == RLM_ReadOnly || Memory.Num() == 0)
	{
		return;
	}
	const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
	const uint32 Mip = Arguments.MipIndex;
	GWebGPUExecutor.Enqueue([Keep = TRefCountPtr<FWebGPUTexture>(Texture), Mip, Slice, Memory = MoveTemp(Memory)]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Keep); };   // released once the GPU work that uses it is done
		const FRHITextureDesc& D = Keep->GetDesc();
		const FPixelFormatInfo& F = GPixelFormats[D.Format];
		const int32 Width = FMath::Max(D.Extent.X >> Mip, 1), Height = FMath::Max(D.Extent.Y >> Mip, 1);
		const uint32 Stride = uint32(FMath::DivideAndRoundUp<int32>(Width, F.BlockSizeX) * F.BlockBytes);
		UploadSubresource(Keep.GetReference(), Mip, Slice, FIntVector::ZeroValue, FIntVector(Width, Height, 1), Memory.GetData(), Stride, uint32(FMath::DivideAndRoundUp<int32>(Height, F.BlockSizeY)));
	});
	(void)Info;
}

void FWebGPUDynamicRHI::RHIUpdateTexture2D(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, uint32 MipIndex, const FUpdateTextureRegion2D& UpdateRegion, uint32 SourcePitch, const uint8* SourceData)
{
	FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(TextureRHI);
	const FPixelFormatInfo& Info = GPixelFormats[Texture->GetDesc().Format];
	const uint32 Rows = FMath::DivideAndRoundUp<uint32>(UpdateRegion.Height, Info.BlockSizeY);
	const uint8* Start = SourceData + uint64(UpdateRegion.SrcY / Info.BlockSizeY) * SourcePitch + uint64(UpdateRegion.SrcX / Info.BlockSizeX) * Info.BlockBytes;
	// The source ends at the region's last block of its last row; a whole last pitch from
	// Start (which sits SrcX into the row) read past it. The rest of the last row is zero (the upload writes whole rows)
	const uint64 Valid = Rows ? uint64(Rows - 1) * SourcePitch + uint64(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Width, Info.BlockSizeX)) * Info.BlockBytes : 0;
	TArray<uint8> Data;
	Data.SetNumZeroed(int32(uint64(SourcePitch) * Rows));
	FMemory::Memcpy(Data.GetData(), Start, FMath::Min<uint64>(Valid, uint64(Data.Num())));
	GWebGPUExecutor.Enqueue([Keep = TRefCountPtr<FWebGPUTexture>(Texture), MipIndex, UpdateRegion, SourcePitch, Rows, Data = MoveTemp(Data)]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Keep); };   // released once the GPU work that uses it is done
		UploadSubresource(Keep.GetReference(), MipIndex, 0, FIntVector(UpdateRegion.DestX, UpdateRegion.DestY, 0), FIntVector(UpdateRegion.Width, UpdateRegion.Height, 1), Data.GetData(), SourcePitch, Rows);
	});
}

void FWebGPUDynamicRHI::RHIUpdateTexture3D(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, uint32 MipIndex, const FUpdateTextureRegion3D& UpdateRegion, uint32 SourceRowPitch, uint32 SourceDepthPitch, const uint8* SourceData)
{
	FWebGPUTexture* Texture = static_cast<FWebGPUTexture*>(TextureRHI);
	TArray<uint8> Data(SourceData, int32(uint64(SourceDepthPitch) * UpdateRegion.Depth));
	const uint32 RowsPerImage = SourceRowPitch ? SourceDepthPitch / SourceRowPitch : 0;
	GWebGPUExecutor.Enqueue([Keep = TRefCountPtr<FWebGPUTexture>(Texture), MipIndex, UpdateRegion, SourceRowPitch, RowsPerImage, Data = MoveTemp(Data)]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Keep); };   // released once the GPU work that uses it is done
		UploadSubresource(Keep.GetReference(), MipIndex, 0, FIntVector(UpdateRegion.DestX, UpdateRegion.DestY, UpdateRegion.DestZ), FIntVector(UpdateRegion.Width, UpdateRegion.Height, UpdateRegion.Depth), Data.GetData(), SourceRowPitch, RowsPerImage);
	});
}
