// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// RHI resources. Created on the calling thread, their WebGPU objects on the
// executor; uploads copy into memory the queued work owns (one exception on Wasm:
// RHIAsyncCreateTexture2D from a background worker uploads from the caller's memory
// in a main-thread task before it returns, see WebGPUUploadInitialMipsNow).

#include "WebGPUCopies.h"
#include "WebGPUBindGroups.h"
#include "WebGPUStats.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "WebGPUDebugDump.h"
#include "RHITextureUtils.h"
#include "RHIBufferInitializer.h"
#include "RHITextureInitializer.h"
#include "RHICoreShader.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Crc.h"
#if PLATFORM_WASM
#include <emscripten/eventloop.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#endif
#include "HAL/IConsoleManager.h"
#include "RHICoreStats.h"
#include "RHIUtilities.h"
#include "Containers/ResourceArray.h"
#include "Serialization/MemoryReader.h"
#include "ShaderParameterStruct.h"
#include "Compression/OodleDataCompression.h"
#include "Misc/Compression.h"

using namespace UE::WebGPU;

/** A storage-capable stand-in for a UAV texture whose format needs texture-formats-tier1 for storage (Firefox 158
 *  plays a level but rejected rg11b10ufloat and rg16float storage textures); shaders follow the bound format through
 *  ModuleFor's storage-format variants. The stand-in keeps the format's component type. */
WGPUTextureFormat WebGPUCoreStorageFormat(WGPUTextureFormat Format)
{
	switch (Format)
	{
	case WGPUTextureFormat_RGBA8Unorm: case WGPUTextureFormat_RGBA8Snorm: case WGPUTextureFormat_RGBA8Uint: case WGPUTextureFormat_RGBA8Sint:
	case WGPUTextureFormat_RGBA16Uint: case WGPUTextureFormat_RGBA16Sint: case WGPUTextureFormat_RGBA16Float:
	case WGPUTextureFormat_R32Uint: case WGPUTextureFormat_R32Sint: case WGPUTextureFormat_R32Float:
	case WGPUTextureFormat_RG32Uint: case WGPUTextureFormat_RG32Sint: case WGPUTextureFormat_RG32Float:
	case WGPUTextureFormat_RGBA32Uint: case WGPUTextureFormat_RGBA32Sint: case WGPUTextureFormat_RGBA32Float:
		return Format;
	case WGPUTextureFormat_BGRA8Unorm:
		return GWebGPU.bBGRA8Storage ? Format : WGPUTextureFormat_RGBA8Unorm;
	case WGPUTextureFormat_R8Uint: case WGPUTextureFormat_RG8Uint: case WGPUTextureFormat_R16Uint: case WGPUTextureFormat_RG16Uint:
	case WGPUTextureFormat_RGB10A2Uint:
		return WGPUTextureFormat_RGBA16Uint;
	case WGPUTextureFormat_R8Sint: case WGPUTextureFormat_RG8Sint: case WGPUTextureFormat_R16Sint: case WGPUTextureFormat_RG16Sint:
		return WGPUTextureFormat_RGBA16Sint;
	default:
		return WGPUTextureFormat_RGBA16Float;   // rg11b10ufloat, r16/rg16 float and unorm, r8/rg8 unorm and snorm, rgb10a2unorm
	}
}

namespace
{
	struct FWebGPUBufferInitializer : public FRHIBufferInitializer
	{
		template <typename TFinalize>
		FWebGPUBufferInitializer(FRHICommandListBase& RHICmdList, FRHIBuffer* Buffer, void* Data, uint64 Size, TFinalize&& Finalize)
			: FRHIBufferInitializer(RHICmdList, Buffer, Data, Size, Forward<TFinalize>(Finalize))
		{
		}
	};

	struct FWebGPUTextureInitializer : public FRHITextureInitializer
	{
		template <typename TFinalize, typename TGetSubresource>
		FWebGPUTextureInitializer(FRHICommandListBase& RHICmdList, FRHITexture* Texture, void* Data, uint64 Size, TFinalize&& Finalize, TGetSubresource&& GetSubresource)
			: FRHITextureInitializer(RHICmdList, Texture, Data, Size, Forward<TFinalize>(Finalize), Forward<TGetSubresource>(GetSubresource))
		{
		}
	};

	uint64 Align4(uint64 Value) { return (Value + 3) & ~uint64(3); }

	/** A queue write of Size bytes of Data at Offset of Buffer. KeepEnd: the end of the buffer's own bytes, when the write may
	 *  share its first or last 4-byte word with bytes it does not cover (a lock's range); 0 for a write that covers them all
	 *  from offset 0 (creation, uniform buffers), whose partial last word is only padding */
	void WriteBufferPadded(WGPUBuffer Buffer, uint64 Offset, const void* Data, uint64 Size, uint64 KeepEnd = 0)
	{
		if (Size == 0)
		{
			return;
		}
		FSubmitStats::Add(EStat::BufferWrites);
		if ((Size & 3) == 0 && (Offset & 3) == 0)
		{
			wgpuQueueWriteBuffer(GWebGPU.Queue, Buffer, Offset, Data, size_t(Size));
			return;
		}
		if (WebGPUWriteSharesWords(Offset, Size, KeepEnd))
		{
			// UE-413119: the first or last word holds other elements' bytes, which the CPU does not have. They are merged on the
			// GPU (WebGPUCopyWordsInOrder) in a command buffer of its own, submitted now: where this queue write would land, after
			// every earlier queue write and submission and before the command buffer recorded next
			WGPUCommandEncoder Encoder = wgpuDeviceCreateCommandEncoder(GWebGPU.Device, nullptr);
			WebGPUCopyWordsInOrder(Buffer, Encoder, Offset, Data, Size, KeepEnd);
			WGPUCommandBuffer Commands = wgpuCommandEncoderFinish(Encoder, nullptr);
			wgpuQueueSubmit(GWebGPU.Queue, 1, &Commands);
			wgpuCommandBufferRelease(Commands);
			wgpuCommandEncoderRelease(Encoder);
			return;
		}
		// WebGPU writes whole 4-byte words: widen the write to the words it touches, the data at its own offset in them (it was
		// written at the aligned-down offset). The other bytes of the last word are written as zero: only the buffer's own padding
		const uint64 Start = Offset & ~uint64(3);
		TArray<uint8> Padded;
		Padded.SetNumZeroed(int32(Align4(Offset + Size) - Start));
		FMemory::Memcpy(Padded.GetData() + (Offset - Start), Data, Size);
		wgpuQueueWriteBuffer(GWebGPU.Queue, Buffer, Start, Padded.GetData(), Padded.Num());
	}

	WGPUBufferUsage BufferUsage(EBufferUsageFlags Usage)
	{
		WGPUBufferUsage Result = WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
		if (EnumHasAnyFlags(Usage, BUF_VertexBuffer)) { Result |= WGPUBufferUsage_Vertex; }
		if (EnumHasAnyFlags(Usage, BUF_IndexBuffer)) { Result |= WGPUBufferUsage_Index; }
		if (EnumHasAnyFlags(Usage, BUF_DrawIndirect)) { Result |= WGPUBufferUsage_Indirect; }
		if (EnumHasAnyFlags(Usage, BUF_StructuredBuffer | BUF_ByteAddressBuffer | BUF_UnorderedAccess | BUF_ShaderResource))
		{
			// Uniform as well: a uniform buffer view (mobile GPU Scene's BatchedPrimitive) binds a range of such a buffer
			Result |= WGPUBufferUsage_Storage | WGPUBufferUsage_Uniform;
		}
		if (EnumHasAnyFlags(Usage, BUF_UniformBuffer)) { Result |= WGPUBufferUsage_Uniform; }
		return Result;
	}

	WGPUTextureDimension TextureDimension(const FRHITextureDesc& Desc)
	{
		return Desc.IsTexture3D() ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
	}

	WGPUTextureViewDimension DefaultViewDimension(const FRHITextureDesc& Desc)
	{
		if (Desc.IsTexture3D()) { return WGPUTextureViewDimension_3D; }
		if (Desc.IsTextureCube()) { return Desc.IsTextureArray() ? WGPUTextureViewDimension_CubeArray : WGPUTextureViewDimension_Cube; }
		if (Desc.IsTextureArray()) { return WGPUTextureViewDimension_2DArray; }
		return WGPUTextureViewDimension_2D;
	}

	uint32 ArrayLayers(const FRHITextureDesc& Desc)
	{
		return Desc.IsTexture3D() ? 1u : uint32(Desc.ArraySize) * (Desc.IsTextureCube() ? 6u : 1u);
	}

	void CreateTextureObject(FWebGPUTexture* Texture)
	{
		// The first of the queued create and a use makes the object (GetTexture, GetView): a draw recorded on another command
		// list can reach the executor before the create task
		if (Texture->Texture)
		{
			return;
		}
		const FRHITextureDesc& Desc = Texture->GetDesc();
		const FWebGPUFormatInfo& Format = WebGPUGetFormat(Desc.Format);
		const bool bSRGB = EnumHasAnyFlags(Desc.Flags, TexCreate_SRGB) && Format.SrgbFormat != WGPUTextureFormat_Undefined;
		Texture->Format = bSRGB ? Format.SrgbFormat : Format.Format;
		Texture->SampleType = Format.SampleType;
		if (Texture->Format == WGPUTextureFormat_Undefined)
		{
			UE_LOGF(LogWebGPU, Error, "Unsupported pixel format %ls for texture %ls", GPixelFormats[Desc.Format].Name, *Texture->GetName().ToString());
			Texture->Format = WGPUTextureFormat_RGBA8Unorm;
		}
		WGPUTextureDescriptor TextureDesc = WGPU_TEXTURE_DESCRIPTOR_INIT;
		const FAnsiString Label(Texture->GetName().ToString());
		TextureDesc.label = WebGPUString(*Label);
		TextureDesc.dimension = TextureDimension(Desc);
		TextureDesc.size = { uint32(Desc.Extent.X), uint32(Desc.Extent.Y), Desc.IsTexture3D() ? uint32(Desc.Depth) : ArrayLayers(Desc) };
		TextureDesc.format = Texture->Format;
		TextureDesc.mipLevelCount = Desc.NumMips;
		TextureDesc.sampleCount = Desc.NumSamples;
		if (Desc.NumSamples > 1 && (Format.bUnorm16AsFloat || Format.bSnorm16AsFloat))
		{
			// WebGPU cannot multisample or resolve 32-bit float formats, and a stand-in would not match the resolve target, so name
			// the cause instead of leaving only the device's validation error
			UE_LOGF(LogWebGPU, Error, "Texture %ls: %ls is stored as a 32-bit float format, which WebGPU cannot multisample (%d samples requested)",
				*Texture->GetName().ToString(), GPixelFormats[Desc.Format].Name, int32(Desc.NumSamples));
		}
		TextureDesc.usage = WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
		if (!(Desc.NumSamples > 1 && !EnumHasAnyFlags(Desc.Flags, TexCreate_ShaderResource)))
		{
			TextureDesc.usage |= WGPUTextureUsage_TextureBinding;
		}
		if (EnumHasAnyFlags(Desc.Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable | TexCreate_ResolveTargetable | TexCreate_DepthStencilResolveTarget))
		{
			TextureDesc.usage |= WGPUTextureUsage_RenderAttachment;
		}
		bool bStorageStandIn = false;
		if (EnumHasAnyFlags(Desc.Flags, TexCreate_UAV) && !Format.bDepth && !Format.bCompressed)
		{
			if (!GWebGPU.bTier1Formats)
			{
				// The stand-in follows the linear format an sRGB UAV texture is made in (the
				// sRGB format has no storage form, so every sRGB UAV texture became RGBA16Float while the block below made it
				// linear RGBA8: Texture->Format and the created format differed)
				const WGPUTextureFormat Linear = bSRGB ? Format.Format : Texture->Format;
				const WGPUTextureFormat Storage = WebGPUCoreStorageFormat(Linear);
				if (Storage != Linear)
				{
					bStorageStandIn = true;
					static TSet<EPixelFormat> Logged;
					if (!Logged.Contains(Desc.Format))
					{
						Logged.Add(Desc.Format);
						UE_LOGF(LogWebGPU, Display, "%ls UAV textures are made as %d without texture-formats-tier1 (first: %ls)", GPixelFormats[Desc.Format].Name, int32(Storage), *Texture->GetName().ToString());
					}
					Texture->Format = Storage;
					TextureDesc.format = Storage;
					Texture->SampleType = Storage == WGPUTextureFormat_RGBA16Uint ? EWebGPUSampleType::Uint : (Storage == WGPUTextureFormat_RGBA16Sint ? EWebGPUSampleType::Sint : Texture->SampleType);
				}
			}
			TextureDesc.usage |= WGPUTextureUsage_StorageBinding;
		}
		Texture->StorageFormat = Texture->Format;
		if (bSRGB && !bStorageStandIn && (TextureDesc.usage & WGPUTextureUsage_StorageBinding))
		{
			// No sRGB storage in WebGPU (the desktop renderer's GBufferC is an sRGB UAV): the texture is linear, its
			// sampled and attachment views sRGB, its storage views linear
			TextureDesc.format = Format.Format;
			TextureDesc.viewFormatCount = 1;
			TextureDesc.viewFormats = &Format.SrgbFormat;
			Texture->StorageFormat = Format.Format;
		}
		Texture->Usage = TextureDesc.usage;
		WGPUTextureBindingViewDimension CompatViewDim = WGPU_TEXTURE_BINDING_VIEW_DIMENSION_INIT;
		if (GWebGPU.bCompatibilityMode)
		{
			if (Desc.IsTextureCube())
			{
				CompatViewDim.textureBindingViewDimension = Desc.IsTextureArray() ? WGPUTextureViewDimension_CubeArray : WGPUTextureViewDimension_Cube;
			}
			else if (Desc.IsTexture3D())
			{
				CompatViewDim.textureBindingViewDimension = WGPUTextureViewDimension_3D;
			}
			else if (Desc.IsTextureArray())
			{
				CompatViewDim.textureBindingViewDimension = WGPUTextureViewDimension_2DArray;
			}
			else
			{
				CompatViewDim.textureBindingViewDimension = WGPUTextureViewDimension_2D;
			}
			TextureDesc.nextInChain = &CompatViewDim.chain;
		}
		Texture->Texture = wgpuDeviceCreateTexture(GWebGPU.Device, &TextureDesc);
		FSubmitStats::Add(EStat::TexturesCreated);
		if (BufferDumpsEnabled())
		{
			TrackTexture(Texture->Texture, Texture->GetName().ToString(), Desc.Format, TextureDesc.format, TextureDesc.size.width, TextureDesc.size.height, TextureDesc.sampleCount);
		}
	}
}

// ----------------------------------------------------------------------------------------------------------------------
// Live buffers and textures by size, for the GPU memory target. webgpu.DumpResources [N] logs
// the totals per kind and the N largest (default 40) with their names; rhi.DumpMemory has the totals per stat.

#if !UE_BUILD_SHIPPING || PLATFORM_WASM
namespace
{
	bool WebGPUXRayActive()
	{
#if !UE_BUILD_SHIPPING
		return true;
#else
		static const bool bOn = FParse::Param(FCommandLine::Get(), TEXT("WebGPUXRay"));
		return bOn;
#endif
	}
	FCriticalSection GLiveResourcesLock;
	TSet<FWebGPUBuffer*> GLiveBuffers;
	TSet<FWebGPUTexture*> GLiveTextures;

	void DumpResourcesImpl(int32 Top, bool bUsePrintf)
	{
		struct FRow { uint64 Bytes; FString Kind; FString Name; };
		TArray<FRow> Rows;
		TMap<FString, TPair<uint64, int32>> Kinds;
		{
			FScopeLock Lock(&GLiveResourcesLock);
			for (FWebGPUBuffer* Buffer : GLiveBuffers)
			{
				const EBufferUsageFlags Usage = Buffer->GetUsage();
				const TCHAR* Kind = EnumHasAnyFlags(Usage, BUF_VertexBuffer) ? TEXT("buffer:vertex") : EnumHasAnyFlags(Usage, BUF_IndexBuffer) ? TEXT("buffer:index")
					: EnumHasAnyFlags(Usage, BUF_StructuredBuffer) ? TEXT("buffer:structured") : EnumHasAnyFlags(Usage, BUF_ByteAddressBuffer) ? TEXT("buffer:byteaddress")
					: TEXT("buffer:other");
				Rows.Add({Buffer->StatsSize, Kind, Buffer->GetName().ToString()});
			}
			for (FWebGPUTexture* Texture : GLiveTextures)
			{
				const FRHITextureDesc& D = Texture->GetDesc();
				const ETextureCreateFlags Flags = D.Flags;
				const TCHAR* Kind = EnumHasAnyFlags(Flags, TexCreate_RenderTargetable | TexCreate_DepthStencilTargetable) ? TEXT("texture:target")
					: EnumHasAnyFlags(Flags, TexCreate_UAV) ? TEXT("texture:uav") : TEXT("texture");
				const FString Detail = FString::Printf(TEXT("%s [%dx%dx%d m%d fmt=%d]"), *Texture->GetName().ToString(), D.Extent.X, D.Extent.Y, D.IsTexture3D() ? D.Depth : D.ArraySize, D.NumMips, int32(D.Format));
				Rows.Add({Texture->StatsSize, Kind, Detail});
			}
		}
		uint64 Total = 0;
		for (const FRow& Row : Rows)
		{
			TPair<uint64, int32>& K = Kinds.FindOrAdd(Row.Kind);
			K.Key += Row.Bytes;
			++K.Value;
			Total += Row.Bytes;
		}
		Rows.Sort([](const FRow& A, const FRow& B) { return A.Bytes > B.Bytes; });
		if (bUsePrintf)
		{
			printf("WEBGPU_XRAY_RESOURCES total=%.2f MB in %d resources\n", double(Total) / (1024.0 * 1024.0), Rows.Num());
			for (const TPair<FString, TPair<uint64, int32>>& K : Kinds)
			{
				printf("WEBGPU_XRAY_KIND %s %.2f MB (%d)\n", TCHAR_TO_UTF8(*K.Key), double(K.Value.Key) / (1024.0 * 1024.0), K.Value.Value);
			}
			for (int32 Index = 0; Index < FMath::Min(Top, Rows.Num()); ++Index)
			{
				printf("WEBGPU_XRAY_TOP %2d: %7.2f MB %-18s %s\n", Index + 1, double(Rows[Index].Bytes) / (1024.0 * 1024.0), TCHAR_TO_UTF8(*Rows[Index].Kind), TCHAR_TO_UTF8(*Rows[Index].Name));
			}
			static const TCHAR* CVarNames[] = {
				TEXT("r.Lumen.FinalGatherMethod"),
				TEXT("r.LumenScene.GlobalSDF.Resolution"),
				TEXT("r.AOGlobalDistanceFieldCacheMostlyStaticSeparately"),
				TEXT("r.LumenScene.SurfaceCache.Compress"),
				TEXT("r.LumenScene.SurfaceCache.AtlasSize"),
				TEXT("r.LumenScene.SurfaceCache.InitialAtlasSize"),
				TEXT("r.DistanceFields.BrickAtlasSizeXYInBricks"),
				TEXT("r.Lumen.TranslucencyVolume.Enable"),
				TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ProbeResolution"),
				TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ProbeAtlasResolutionInProbes"),
				TEXT("r.Lumen.IrradianceFieldGather.ProbeAtlasResolutionInProbes"),
				TEXT("r.Lumen.IrradianceFieldGather.NumClipmaps"),
				TEXT("r.LumenScene.Lighting.UpdateInterval"),
				TEXT("r.Lumen.RadianceCache.TraceInterval"),
				TEXT("r.LumenScene.Radiosity.ProbeSpacing"),
				TEXT("r.RenderTargetPoolMin"),
				TEXT("r.RenderTargetPool.MaxUnusedFrames"),
				TEXT("r.Shadow.MaxCSMResolution"),
				TEXT("r.WebGPU.StableUniformSlots"),
				TEXT("r.WebGPU.MergeComputePasses"),
			};
			for (const TCHAR* Name : CVarNames)
			{
				if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name))
				{
					printf("WEBGPU_XRAY_CVAR %s=%s\n", TCHAR_TO_UTF8(Name), TCHAR_TO_UTF8(*Var->GetString()));
				}
			}
			fflush(stdout);
			return;
		}
		UE_LOGF(LogWebGPU, Display, "WEBGPU_RESOURCES %.1f MB in %d resources", double(Total) / (1024.0 * 1024.0), Rows.Num());
		for (const TPair<FString, TPair<uint64, int32>>& K : Kinds)
		{
			UE_LOGF(LogWebGPU, Display, "WEBGPU_RESOURCES kind %ls %.1f MB in %d", *K.Key, double(K.Value.Key) / (1024.0 * 1024.0), K.Value.Value);
		}
		for (int32 Index = 0; Index < FMath::Min(Top, Rows.Num()); ++Index)
		{
			UE_LOGF(LogWebGPU, Display, "WEBGPU_RESOURCES %8.2f MB %ls %ls", double(Rows[Index].Bytes) / (1024.0 * 1024.0), *Rows[Index].Kind, *Rows[Index].Name);
		}
	}

	void DumpResources(const TArray<FString>& Args)
	{
		const int32 Top = Args.Num() ? FMath::Max(1, FCString::Atoi(*Args[0])) : 40;
		DumpResourcesImpl(Top, false);
	}

	FAutoConsoleCommand GDumpResourcesCommand(TEXT("webgpu.DumpResources"),
		TEXT("log the WebGPU RHI's live buffers and textures by kind and the N largest (default 40)"),
		FConsoleCommandWithArgsDelegate::CreateStatic(&DumpResources));
}

void WebGPUXRayDumpIfRequested()
{
	if (!WebGPUXRayActive()) { return; }
	static bool bDumped = false;
	if (!bDumped && GFrameNumberRenderThread >= 60)
	{
		bDumped = true;
		DumpResourcesImpl(30, true);
	}
}
#endif

// ----------------------------------------------------------------------------------------------------------------------
// Destroy on release (WebGPUPrivate.h). Executor thread only.

static TAutoConsoleVariable<int32> CVarWebGPUDestroyOnRelease(TEXT("webgpu.DestroyOnRelease"), 1,
	TEXT("1 destroys a released texture or buffer after the next submit, freeing its GPU memory at once; 0 only releases "
		"the handle (the browser frees the memory at a later garbage collection)"));

namespace
{
	TArray<WGPUBuffer> GDeferredBufferDestroys;
	TArray<WGPUTexture> GDeferredTextureDestroys;
}

// Executor only, like every caller (closures and the callbacks, which run there: WebGPUExecutorCallbackMode); the lists have
// no lock. The checks cost one thread-id read per call where checks are on
void WebGPUDeferDestroy(WGPUBuffer Buffer)
{
	checkf(GWebGPUExecutor.IsExecutorThread(), TEXT("WebGPUDeferDestroy called off the executor thread"));
	if (CVarWebGPUDestroyOnRelease.GetValueOnAnyThread()) { GDeferredBufferDestroys.Add(Buffer); }
	else { wgpuBufferRelease(Buffer); }
}

void WebGPUDeferDestroy(WGPUTexture Texture)
{
	checkf(GWebGPUExecutor.IsExecutorThread(), TEXT("WebGPUDeferDestroy called off the executor thread"));
	if (CVarWebGPUDestroyOnRelease.GetValueOnAnyThread()) { GDeferredTextureDestroys.Add(Texture); }
	else { wgpuTextureRelease(Texture); }
}

void WebGPUFlushDeferredDestroys()
{
	checkf(GWebGPUExecutor.IsExecutorThread(), TEXT("WebGPUFlushDeferredDestroys called off the executor thread"));
	for (WGPUBuffer Buffer : GDeferredBufferDestroys) { wgpuBufferDestroy(Buffer); wgpuBufferRelease(Buffer); }
	for (WGPUTexture Texture : GDeferredTextureDestroys) { wgpuTextureDestroy(Texture); wgpuTextureRelease(Texture); }
	GDeferredBufferDestroys.Reset();
	GDeferredTextureDestroys.Reset();
}

// ----------------------------------------------------------------------------------------------------------------------
// Buffers

FWebGPUBuffer::~FWebGPUBuffer()
{
	if (StatsSize)
	{
		UE::RHICore::UpdateGlobalBufferStats(GetDesc(), StatsSize, false);
	}
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
	if (WebGPUXRayActive())
	{
		FScopeLock Lock(&GLiveResourcesLock);
		GLiveBuffers.Remove(this);
	}
#endif
	if (WGPUBuffer Twin = Expanded)
	{
		GWebGPUExecutor.Enqueue([Twin]() { WebGPUReleaseExpanded(Twin); });   // the expanded twin goes with the buffer
	}
	if (bArena)
	{
		// The arena keeps its buffer; the range is reused once the arena wraps
	}
	else if (WGPUBuffer Handle = Buffer)
	{
		// Cached bind groups go with the handle (a new buffer can reuse it)
		// The owner destroys it
		const bool bOwns = bOwnsHandle;
		GWebGPUExecutor.Enqueue([Handle, bOwns]() { ForgetBindGroupsUsing(Handle); UntrackBuffer(Handle); if (bOwns) { WebGPUDeferDestroy(Handle); } else { wgpuBufferRelease(Handle); } });
	}
}

FRHIBufferInitializer FWebGPUDynamicRHI::RHICreateBufferInitializer(FRHICommandListBase& RHICmdList, const FRHIBufferCreateDesc& CreateDesc)
{
	TRefCountPtr<FWebGPUBuffer> Buffer = new FWebGPUBuffer(CreateDesc);
	// shader-visible buffers hold at least one 16-byte element (a typed view reads vec4 elements, WebGPUBindGroups.cpp)
	Buffer->AllocatedSize = FMath::Max<uint64>(Align4(CreateDesc.Size),
		EnumHasAnyFlags(CreateDesc.Usage, EBufferUsageFlags::ShaderResource | EBufferUsageFlags::UnorderedAccess) ? 16 : 4);
	// The RHI memory stats, so rhi.DumpMemory and stat RHI show what the GPU memory holds
	Buffer->StatsSize = Buffer->AllocatedSize;
	UE::RHICore::UpdateGlobalBufferStats(CreateDesc, Buffer->StatsSize, true);
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
	if (WebGPUXRayActive())
	{
		FScopeLock Lock(&GLiveResourcesLock);
		GLiveBuffers.Add(Buffer.GetReference());
	}
#endif
	const WGPUBufferUsage Usage = BufferUsage(CreateDesc.Usage);
	FWebGPUBuffer* Raw = Buffer.GetReference();
	const FAnsiString Label(CreateDesc.DebugName ? CreateDesc.DebugName : TEXT("Buffer"));
	Raw->bArena = UsesVolatileArena(CreateDesc.Usage, CreateDesc.Size);
	if (Raw->bArena)
	{
		Raw->bOwnsHandle = false;
		GWebGPUExecutor.Enqueue([Raw, Keep = Buffer]() mutable { VolatileArenaAllocate(Raw->AllocatedSize, Raw->Buffer, Raw->ArenaOffset); DeferRelease(Keep); });
	}
	// Buffer is dropped on the executor, as before (not through DeferRelease): a copy of the creator's TRefCountPtr
	// (exception 1 of DeferReleaseResource's rule, WebGPUBindGroups.h)
	else GWebGPUExecutor.Enqueue([Raw, Buffer, Usage, Label]()
	{
		WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
		Desc.label = WebGPUString(*Label);
		Desc.size = Raw->AllocatedSize;
		Desc.usage = Usage;
		Raw->Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc); // created zeroed
		FSubmitStats::Add(EStat::BuffersCreated);
		TrackBuffer(Raw->Buffer, Label, Raw->AllocatedSize);   // -WebGPUDumpBuffers
	});

	if (CreateDesc.InitAction == ERHIBufferInitAction::ResourceArray && CreateDesc.InitialData)
	{
		TArray<uint8> Data(static_cast<const uint8*>(CreateDesc.InitialData->GetResourceData()), CreateDesc.InitialData->GetResourceDataSize());
		CreateDesc.InitialData->Discard();
		GWebGPUExecutor.Enqueue([Buffer, Data = MoveTemp(Data)]() mutable
		{
			ON_SCOPE_EXIT { DeferRelease(Buffer); };   // released once the GPU work that uses it is done
			if (Buffer->bArena)
			{
				VolatileArenaWrite(Buffer->Buffer, Buffer->ArenaOffset, Data.GetData(), Data.Num());
				WebGPUNoteBufferWrite(Buffer.GetReference());
				return;
			}
			FSubmitStats::NoteUpload([&]() { return TEXT("init:") + Buffer->GetName().ToString(); }, Data.Num());
			WriteBufferPadded(Buffer->Buffer, 0, Data.GetData(), Data.Num());
			WebGPUNoteBufferWrite(Buffer.GetReference());   // an expanded twin refills
		});
	}

	void* WritableData = nullptr;
	uint64 WritableSize = 0;
	if (CreateDesc.InitAction == ERHIBufferInitAction::Initializer)
	{
		Buffer->LockMemory.SetNumUninitialized(int32(CreateDesc.Size));
		WritableData = Buffer->LockMemory.GetData();
		WritableSize = CreateDesc.Size;
	}

	return FWebGPUBufferInitializer(RHICmdList, Buffer, WritableData, WritableSize,
		[Buffer](FRHICommandListBase&) mutable
		{
			if (Buffer->LockMemory.Num() > 0)
			{
				TArray<uint8> Data = MoveTemp(Buffer->LockMemory);
				FWebGPUBuffer* Raw = Buffer.GetReference();
				GWebGPUExecutor.Enqueue([Raw, Keep = Buffer, Data = MoveTemp(Data)]() mutable
				{
					ON_SCOPE_EXIT { DeferRelease(Keep); };   // released once the GPU work that uses it is done
					WebGPUNoteBufferWrite(Raw);   // an expanded twin refills
					if (Raw->bArena)
					{
						VolatileArenaWrite(Raw->Buffer, Raw->ArenaOffset, Data.GetData(), Data.Num());
						return;
					}
					FSubmitStats::NoteUpload([&]() { return TEXT("init:") + Raw->GetName().ToString(); }, Data.Num());
					WriteBufferPadded(Raw->Buffer, 0, Data.GetData(), Data.Num());
				});
			}
			return TRefCountPtr<FRHIBuffer>(MoveTemp(Buffer));
		});
}

void* FWebGPUDynamicRHI::LockBuffer_BottomOfPipe(FRHICommandListBase& RHICmdList, FRHIBuffer* BufferRHI, uint32 Offset, uint32 Size, EResourceLockMode LockMode)
{
	FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(BufferRHI);
	Buffer->LockOffset = Offset;
	Buffer->LockSize = Size;
	Buffer->LockMode = LockMode;
	// A read-only lock reads the whole 4-byte aligned range the copy maps (the map's reads start at offset 0) and hands out the
	// requested bytes inside it. Sized here, on the locking thread: the map's callback allocates nothing
	const uint64 AlignedOffset = Offset & ~uint64(3);
	const uint64 CopySize = Align4(uint64(Offset) + Size) - AlignedOffset;
	const uint64 Skip = Offset - AlignedOffset;
	Buffer->LockMemory.SetNumUninitialized(int32(LockMode == RLM_ReadOnly ? CopySize : Size));
	if (LockMode == RLM_ReadOnly)
	{
		// Submit what was recorded, copy into a mappable buffer, wait for the map
		Context->Flush();
		FEvent* Done = FPlatformProcess::GetSynchEventFromPool(true);
		uint8* Out = Buffer->LockMemory.GetData();
		GWebGPUExecutor.BeginAsync();
		GWebGPUExecutor.Enqueue([Buffer, AlignedOffset, CopySize, Out, Done]()
		{
			WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
			Desc.size = CopySize;
			Desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
			WGPUBuffer Staging = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
			WGPUCommandEncoder Encoder = wgpuDeviceCreateCommandEncoder(GWebGPU.Device, nullptr);
			// typed UAV writes of narrow formats not yet in the packed bytes (a pixel shader's) reach the read; a volatile buffer
			// is a range of the arena from ArenaOffset
			if (WebGPUHasTwinWrites())
			{
				WebGPUPackTwinWrites(Encoder);
			}
			wgpuCommandEncoderCopyBufferToBuffer(Encoder, Buffer->Buffer, AlignedOffset + Buffer->ArenaOffset, Staging, 0, CopySize);
			WGPUCommandBuffer Commands = wgpuCommandEncoderFinish(Encoder, nullptr);
			wgpuQueueSubmit(GWebGPU.Queue, 1, &Commands);
			wgpuCommandBufferRelease(Commands);
			wgpuCommandEncoderRelease(Encoder);
			struct FMapRequest { WGPUBuffer Staging; uint8* Out; uint64 Size; FEvent* Done; };
			FMapRequest* Request = new FMapRequest{ Staging, Out, CopySize, Done };
			WGPUBufferMapCallbackInfo Callback = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
			Callback.mode = WebGPUExecutorCallbackMode();   // runs on the executor (WebGPUPrivate.h); this waiter holds the async count
			Callback.userdata1 = Request;
			Callback.callback = [](WGPUMapAsyncStatus Status, WGPUStringView, void* User1, void*)
			{
				FMapRequest* Map = static_cast<FMapRequest*>(User1);
				// ReadMappedRange copies the mapping straight into the lock's memory (the web bindings' GetConstMappedRange would
				// first copy it into a second heap block). A failed map or read leaves zeros; no log line here
				const bool bRead = Status == WGPUMapAsyncStatus_Success
					&& wgpuBufferReadMappedRange(Map->Staging, 0, Map->Out, size_t(Map->Size)) == WGPUStatus_Success;
				if (!bRead)
				{
					FMemory::Memzero(Map->Out, Map->Size);
				}
				if (Status == WGPUMapAsyncStatus_Success)
				{
					wgpuBufferUnmap(Map->Staging);
				}
				wgpuBufferRelease(Map->Staging);
				Map->Done->Trigger();
				delete Map;
			};
			wgpuBufferMapAsync(Staging, WGPUMapMode_Read, 0, CopySize, Callback);
		});
		{
			check(!GWebGPUExecutor.IsExecutorThread());   // the executor delivers the callback this waits for: it would deadlock
			FWebGPUScopedWait Timed(EWebGPUWait::BufferLock);
			Done->Wait();
		}
		GWebGPUExecutor.EndAsync();
		FPlatformProcess::ReturnSynchEventToPool(Done);
		return Buffer->LockMemory.GetData() + Skip;
	}
	return Buffer->LockMemory.GetData();
}

/**
 * A write lock's upload recorded between two draws of an open render pass (an unlock the RHI records as a command, so it runs
 * in command order: the primitive-id upload of a dynamic mesh pass). Ending the pass for an encoder copy splits it: the next
 * draw begins a new pass that loads the attachments, so a discarded MSAA, depth or stencil attachment loses what was drawn
 * before (the first instance of the pass), an occlusion query open at the split counts none of the later draws, and every
 * split costs a pass end, a begin and a load. Instead the buffer gets a fresh handle, written by a queue write, which lands
 * before this command buffer and so before the pass: the draws already encoded keep the old handle and its contents, the later
 * ones bind the new one (vertex, index and bind group handles are resolved from Buffer->Buffer at each draw), and nothing
 * already encoded reads or writes the new handle. The old handle is destroyed after the submit. Only when the upload decides
 * every byte the later draws may read: a whole-buffer write, or a write lock of a Dynamic or Volatile buffer, whose other bytes
 * a write lock leaves undefined on the other RHIs too (they rename such buffers); RLM_WriteOnly_NoOverwrite keeps the contents.
 * A twin (typed views) is dropped with the handle and remade from the new one at its next bind. False: the caller ends the
 * pass and keeps the upload in the encoder's order, as before. Executor
 */
static bool WebGPURenameForUploadInPass(FWebGPUBuffer* Buffer, uint32 Offset, const TArray<uint8>& Data, EResourceLockMode LockMode, uint64 BufferSize,
	EBufferUsageFlags Usage)
{
	const bool bWhole = Offset == 0 && uint64(Data.Num()) >= BufferSize;
	const bool bUndefinedRest = EnumHasAnyFlags(Usage, BUF_Dynamic | BUF_Volatile);
	// a pending pack of typed UAV writes would write the old twin's elements into the new handle
	const bool bTwinWritesPending = Buffer->Expanded && WebGPUHasTwinWrites();
	if (LockMode != RLM_WriteOnly || !(bWhole || bUndefinedRest) || !Buffer->Buffer || !Buffer->bOwnsHandle || bTwinWritesPending)
	{
		return false;
	}
	const FAnsiString Label(Buffer->GetName().IsNone() ? TEXT("Buffer") : *Buffer->GetName().ToString());
	WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
	Desc.label = WebGPUString(*Label);
	Desc.size = Buffer->AllocatedSize;
	Desc.usage = BufferUsage(Usage);
	WGPUBuffer Fresh = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);   // created zeroed
	if (!Fresh)
	{
		return false;
	}
	FSubmitStats::Add(EStat::BuffersCreated);
	const WGPUBuffer Old = Buffer->Buffer;
	ForgetBindGroupsUsing(Old);   // cached bind groups, bound-state memos and render bundles that bind it
	UntrackBuffer(Old);
	WebGPUDeferDestroy(Old);   // after the submit that holds the draws encoded with it
	Buffer->Buffer = Fresh;
	TrackBuffer(Fresh, Label, Buffer->AllocatedSize);   // -WebGPUDumpBuffers
	if (Buffer->Expanded)
	{
		WebGPUReleaseExpanded(Buffer->Expanded);   // the draws encoded so far read the old twin
		Buffer->Expanded = nullptr;
		Buffer->ExpandedSize = 0;
	}
	WriteBufferPadded(Fresh, Offset, Data.GetData(), Data.Num(), BufferSize);
	return true;
}

void FWebGPUDynamicRHI::UnlockBuffer_BottomOfPipe(FRHICommandListBase& RHICmdList, FRHIBuffer* BufferRHI)
{
	FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(BufferRHI);
	if (Buffer->LockMode != RLM_ReadOnly)
	{
		TArray<uint8> Data = MoveTemp(Buffer->LockMemory);
		const uint32 Offset = Buffer->LockOffset;
		// read now: a later RHIReplaceResources sets the new size before its swap of the handle runs on the executor
		const uint64 BufferSize = Buffer->GetSize();
		const EBufferUsageFlags Usage = Buffer->GetUsage();   // likewise
		const EResourceLockMode LockMode = Buffer->LockMode;
		GWebGPUExecutor.Enqueue([Keep = TRefCountPtr<FWebGPUBuffer>(Buffer), Offset, BufferSize, Usage, LockMode, Data = MoveTemp(Data)]() mutable
		{
			ON_SCOPE_EXIT { DeferRelease(Keep); };   // released once the GPU work that uses it is done
			WebGPUNoteBufferWrite(Keep.GetReference());   // an expanded twin refills
			if (Keep->bArena)
			{
				// The arena uploads once per submit, before it, so draws already encoded this submission would read this write
				// too. A rewrite gets a fresh range instead (Volatile contents only last until the next lock), and a range
				// held by a pooled buffer is no longer aliased by newer buffers once the arena wraps.
				WGPUBuffer PreviousBuffer = Keep->Buffer;
				const uint64 PreviousOffset = Keep->ArenaOffset;
				const bool bPartial = Offset != 0 || uint64(Data.Num()) < Keep->AllocatedSize;
				VolatileArenaAllocate(Keep->AllocatedSize, Keep->Buffer, Keep->ArenaOffset);
				if (bPartial && VolatileArenaHasGpuWrites(PreviousBuffer, PreviousOffset, Keep->AllocatedSize))
				{
					// The kept contents came from a GPU copy, which the CPU copy does not hold: both the kept contents and this
					// write go on the encoder, in its order, and the new range stays out of the batched upload
					EndPassIfOpen();
					EnsureEncoder();
					VolatileArenaCopyInOrder(Exec().Encoder, PreviousBuffer, PreviousOffset, Keep->Buffer, Keep->ArenaOffset, Keep->AllocatedSize);
					WebGPUWriteBufferInOrder(Keep.GetReference(), Exec().Encoder, Keep->ArenaOffset + Offset, Data.GetData(), Data.Num(), BufferSize);
					VolatileArenaNoteGpuWrite(Keep->Buffer, Keep->ArenaOffset, Keep->AllocatedSize);
					return;
				}
				if (bPartial)
				{
					VolatileArenaCopy(PreviousBuffer, PreviousOffset, Keep->Buffer, Keep->ArenaOffset, Keep->AllocatedSize);
				}
				VolatileArenaWrite(Keep->Buffer, Keep->ArenaOffset + Offset, Data.GetData(), Data.Num());
				return;
			}
			FSubmitStats::NoteUpload([&]() { return TEXT("lock:") + Keep->GetName().ToString(); }, Data.Num());
			// (seen as an all-zero View.SkyIrradianceEnvironmentMap) a queue write lands before the whole command
			// buffer being recorded, so an earlier pass in it that wrote this buffer (a pooled RDG buffer's previous user) ran
			// after the upload and overwrote it. While that command buffer is open the write goes in its order
			if (Exec().Encoder)
			{
				// Not by ending an open render pass where that can be avoided (WebGPURenameForUploadInPass)
				const EUploadPassState PassState = UploadPassState();
				if (PassState == EUploadPassState::Open && WebGPURenameForUploadInPass(Keep.GetReference(), Offset, Data, LockMode, BufferSize, Usage))
				{
					return;
				}
				if (PassState == EUploadPassState::NotBegun)
				{
					// nothing of the RHI pass is encoded yet: the copy goes before its WebGPU pass, which still begins at its first
					// draw with its own load and store ops (ending it here began and ended an empty pass that stores everything)
					EndComputePass();
					WebGPUWriteBufferInOrder(Keep.GetReference(), Exec().Encoder, Offset, Data.GetData(), Data.Num(), BufferSize);
					return;
				}
				EndPassIfOpen();
				WebGPUWriteBufferInOrder(Keep.GetReference(), Exec().Encoder, Offset, Data.GetData(), Data.Num(), BufferSize);
				return;
			}
			WriteBufferPadded(Keep->Buffer, Offset, Data.GetData(), Data.Num(), BufferSize);
		});
	}
	Buffer->LockMemory.Empty();
}

void FWebGPUDynamicRHI::RHIReplaceResources(FRHICommandListBase& RHICmdList, TArray<FRHIResourceReplaceInfo>&& ReplaceInfos)
{
	for (FRHIResourceReplaceInfo& Info : ReplaceInfos)
	{
		if (Info.GetType() == FRHIResourceReplaceInfo::EType::Buffer)
		{
			FWebGPUBuffer* Dst = static_cast<FWebGPUBuffer*>(Info.GetBuffer().Dst);
			FWebGPUBuffer* Src = static_cast<FWebGPUBuffer*>(Info.GetBuffer().Src);
			// an arena range is the shared arena buffer's, never AddRef'd for it: neither
			// released nor referenced here; the arena flag moves with the contents (render thread, read by the destructor)
			const bool bSrcArena = Src && Src->bArena;
			GWebGPUExecutor.Enqueue([Dst = TRefCountPtr<FWebGPUBuffer>(Dst), Src = TRefCountPtr<FWebGPUBuffer>(Src), bDstArena = Dst->bArena, bSrcArena]() mutable
			{
				ON_SCOPE_EXIT { DeferRelease(Dst); DeferRelease(Src); };   // released once the GPU work that uses it is done
				if (Dst->Buffer && !bDstArena)
				{
					ForgetBindGroupsUsing(Dst->Buffer);
					UntrackBuffer(Dst->Buffer);
					if (Dst->bOwnsHandle) { WebGPUDeferDestroy(Dst->Buffer); } else { wgpuBufferRelease(Dst->Buffer); }
				}
				// the twin goes with the contents
				WebGPUReleaseExpanded(Dst->Expanded);
				Dst->Expanded = Src ? Src->Expanded : nullptr;
				Dst->ExpandedSize = Src ? Src->ExpandedSize : 0;
				Dst->ExpandedFormat = Src ? Src->ExpandedFormat : 0;
				Dst->ExpandedGeneration = Src ? Src->ExpandedGeneration : 0;
				Dst->WriteGeneration = Src ? Src->WriteGeneration : 1;
				if (Src) { Src->Expanded = nullptr; }
				Dst->Buffer = Src ? Src->Buffer : nullptr;
				Dst->ArenaOffset = Src ? Src->ArenaOffset : 0;
				if (Dst->Buffer && !bSrcArena) { wgpuBufferAddRef(Dst->Buffer); }
				Dst->AllocatedSize = Src ? Src->AllocatedSize : 0;
				// The destroy goes with the contents
				Dst->bOwnsHandle = Src ? Src->bOwnsHandle : false;
				if (Src) { Src->bOwnsHandle = false; }
			});
			Dst->bArena = bSrcArena;
			// a null source is UE's release path (as Metal and D3D12)
			if (Src) { Dst->TakeOwnershipFrom(*Src); } else { Dst->ReleaseOwnershipOfDesc(); }
			if (Dst->StatsSize)
			{
				UE::RHICore::UpdateGlobalBufferStats(Dst->GetDesc(), Dst->StatsSize, false);
			}
			Dst->StatsSize = Src ? Src->StatsSize : 0;
			if (Src)
			{
				Src->StatsSize = 0;
			}
		}
	}
}

// ----------------------------------------------------------------------------------------------------------------------
// Textures

// The bytes of a texture with every mip, face and slice: the size the RHI memory stats and the texture streamer count. Not
// UE::RHITextureUtils::CalculateTextureSize, which multiplies a volume texture's mip chain (whose sizes already hold every
// depth slice) by the depth again: a 128x128x128 BGRA8 volume (8 MB) counted as 1 GB of non-streaming texture memory and
// put the streaming pool over budget
static uint64 WebGPUTextureSize(const FRHITextureDesc& Desc)
{
	const uint64 FaceCount = Desc.IsTextureCube() ? 6 : 1;
	return UE::RHITextureUtils::CalculateTexturePlaneSize(Desc) * Desc.ArraySize * FaceCount;
}

#if !UE_BUILD_SHIPPING
bool UE::WebGPU::WebGPUTestTextureLive(const void* Texture)
{
	FScopeLock Lock(&GLiveResourcesLock);
	return GLiveTextures.Contains(static_cast<FWebGPUTexture*>(const_cast<void*>(Texture)));
}
#endif

FWebGPUTexture::~FWebGPUTexture()
{
	if (StatsSize)
	{
		UE::RHICore::UpdateGlobalTextureStats(GetDesc(), StatsSize, false, false);
	}
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
	if (WebGPUXRayActive())
	{
		FScopeLock Lock(&GLiveResourcesLock);
		GLiveTextures.Remove(this);
	}
#endif
	// A staging-surface map still open when the texture goes dies with it: a new texture at this address must not find it as
	// an open map (RHIMapStagingSurface). Only while the RHI lives (Shutdown clears GIsRHIInitialized and GWebGPURHI)
	if (GIsRHIInitialized && GWebGPURHI)
	{
		FScopeLock Lock(&GWebGPURHI->LocksSection);
		GWebGPURHI->StagingMaps.Remove(this);
	}

	WGPUTexture Handle = Texture;
	TArray<WGPUTextureView> AllViews;
	Views.GenerateValueArray(AllViews);
	if (DefaultView) { AllViews.Add(DefaultView); }
	for (const TPair<uint64, WGPUTextureView>& CopyView : AspectCopyViews) { AllViews.Add(CopyView.Value); }   // WebGPUDepthAspectCopy.cpp
	WGPUTexture CopyHandle = AspectCopy;
	if (Handle || CopyHandle || AllViews.Num())
	{
		const bool bBackBuffer = bIsBackBuffer;
		GWebGPUExecutor.Enqueue([Handle, CopyHandle, bBackBuffer, AllViews = MoveTemp(AllViews)]()
		{
			EndPassIfHeld();   // A held pass keyed by these views must not take a new texture whose view reuses the handle
			for (WGPUTextureView View : AllViews) { ForgetBindGroupsUsing(View); wgpuTextureViewRelease(View); }
			if (CopyHandle) { WebGPUDeferDestroy(CopyHandle); }
			if (Handle) { UntrackTexture(Handle); if (bBackBuffer) { wgpuTextureRelease(Handle); } else { WebGPUDeferDestroy(Handle); } }
		});
	}
}

WGPUTexture FWebGPUTexture::GetTexture()
{
	if (bIsBackBuffer && Viewport)
	{
		return Viewport->AcquireCurrentTexture();
	}
	if (!Texture)
	{
		CreateTextureObject(this);
	}
	return Texture;
}

WGPUTextureView FWebGPUTexture::GetView(uint32 MipIndex, uint32 NumMips, uint32 ArraySlice, uint32 NumSlices, WGPUTextureViewDimension Dimension, WGPUTextureAspect Aspect, bool bStorage)
{
#if PLATFORM_WASM
	if (bIsBackBuffer && Viewport)
	{
		return Viewport->AcquireOffscreenView();
	}
#endif
	if (bIsBackBuffer && Viewport)
	{
		// The surface texture changes every frame: a fresh view (released with the frame by the viewport)
		WGPUTexture Current = Viewport->AcquireCurrentTexture();
		WGPUTextureViewDescriptor Desc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
		Desc.format = Viewport->SurfaceFormat;
		Desc.dimension = WGPUTextureViewDimension_2D;
		Desc.mipLevelCount = 1;
		Desc.arrayLayerCount = 1;
		if (!DefaultView)
		{
			DefaultView = wgpuTextureCreateView(Current, &Desc);
		}
		return DefaultView;
	}
	if (!Texture)
	{
		CreateTextureObject(this);
	}
	const FRHITextureDesc& ViewTextureDesc = GetDesc();
	if (Dimension == WGPUTextureViewDimension_Undefined)
	{
		Dimension = DefaultViewDimension(ViewTextureDesc);
	}
	// A volume texture has only 3D views in WebGPU (no 2D view of one slice): render targets, storage and sampled views of it
	// were made 2D and rejected (GPU particles' volume render targets once the mobile tier reported storage formats). A render
	// pass picks the slice with the attachment's depth slice instead
	if (ViewTextureDesc.IsTexture3D())
	{
		Dimension = WGPUTextureViewDimension_3D;
		ArraySlice = 0;
	}
	const uint32 Layers = ArrayLayers(ViewTextureDesc);
	NumMips = FMath::Min<uint32>(NumMips, ViewTextureDesc.NumMips - MipIndex);
	NumSlices = FMath::Min<uint32>(NumSlices, Layers - ArraySlice);
	// A storage view differs only for an sRGB texture with UAVs
	bStorage = bStorage && StorageFormat != WGPUTextureFormat_Undefined && StorageFormat != Format;
	const uint64 Key = uint64(MipIndex) | (uint64(NumMips) << 8) | (uint64(ArraySlice) << 16) | (uint64(NumSlices) << 32) | (uint64(Dimension) << 48) | (uint64(Aspect) << 56)
		| (uint64(bStorage) << 63);
	if (WGPUTextureView* Found = Views.Find(Key))
	{
		return *Found;
	}
	WGPUTextureViewDescriptor Desc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
	Desc.format = bStorage ? StorageFormat : Format;
	if (!bStorage && StorageFormat != WGPUTextureFormat_Undefined && StorageFormat != Format)
	{
		// The sRGB view of a linear storage texture: every usage but storage (WebGPU has no sRGB storage)
		Desc.usage = Usage & ~WGPUTextureUsage_StorageBinding;
	}
	// A one-aspect view of a depth-stencil texture takes that aspect's format
	if (Aspect == WGPUTextureAspect_DepthOnly)
	{
		Desc.format = Format == WGPUTextureFormat_Depth32FloatStencil8 ? WGPUTextureFormat_Depth32Float
			: (Format == WGPUTextureFormat_Depth24PlusStencil8 ? WGPUTextureFormat_Depth24Plus : Format);
	}
	else if (Aspect == WGPUTextureAspect_StencilOnly)
	{
		Desc.format = WGPUTextureFormat_Stencil8;
	}
	Desc.dimension = Dimension;
	Desc.baseMipLevel = MipIndex;
	Desc.mipLevelCount = NumMips;
	Desc.baseArrayLayer = ArraySlice;
	Desc.arrayLayerCount = (Dimension == WGPUTextureViewDimension_2D || Dimension == WGPUTextureViewDimension_3D) ? 1 : NumSlices;
	Desc.aspect = Aspect;
	WGPUTextureView View = wgpuTextureCreateView(Texture, &Desc);
	FSubmitStats::Add(EStat::ViewsCreated);
	{
		const uint32 Aspects = (Aspect == WGPUTextureAspect_All && (WebGPUGetFormat(ViewTextureDesc.Format).bDepth && WebGPUGetFormat(ViewTextureDesc.Format).bStencil)) ? 2u : 1u;
		const uint32 ViewLayers = (Dimension == WGPUTextureViewDimension_2D || Dimension == WGPUTextureViewDimension_3D) ? 1u : NumSlices;
		const uint32 TextureLayers = ViewTextureDesc.IsTexture3D() ? 1u : Layers;
		FSubmitStats::RegisterView(View, NumMips * ViewLayers * Aspects, uint32(ViewTextureDesc.NumMips) * TextureLayers * Aspects);
	}
	Views.Add(Key, View);
	return View;
}

FRHITextureInitializer FWebGPUDynamicRHI::RHICreateTextureInitializer(FRHICommandListBase& RHICmdList, const FRHITextureCreateDesc& CreateDesc)
{
	TRefCountPtr<FWebGPUTexture> Texture = new FWebGPUTexture(CreateDesc);
	FWebGPUTexture* Raw = Texture.GetReference();
	// The RHI memory stats, by the size the RHI reports for the description (RHICalcTexturePlatformSize)
	Texture->StatsSize = WebGPUTextureSize(CreateDesc);
	UE::RHICore::UpdateGlobalTextureStats(CreateDesc, Texture->StatsSize, false, true);
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
	if (WebGPUXRayActive())
	{
		FScopeLock Lock(&GLiveResourcesLock);
		GLiveTextures.Add(Raw);
	}
#endif
	// Keep (and UploadAll's Target below) are dropped on the executor, as before (not through DeferRelease): copies of the
	// creator's TRefCountPtr (exception 1 of DeferReleaseResource's rule, WebGPUBindGroups.h)
	GWebGPUExecutor.Enqueue([Raw, Keep = Texture]() { CreateTextureObject(Raw); });

	auto UploadAll = [](TRefCountPtr<FWebGPUTexture> Target, TArray<uint8>&& Data)
	{
		GWebGPUExecutor.Enqueue([Target, Data = MoveTemp(Data)]()
		{
			const FRHITextureDesc& Desc = Target->GetDesc();
			const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
			const int32 Faces = Desc.IsTextureCube() ? 6 : 1;
			for (int32 Array = 0; Array < Desc.ArraySize; ++Array)
			{
				for (int32 Face = 0; Face < Faces; ++Face)
				{
					for (int32 Mip = 0; Mip < Desc.NumMips; ++Mip)
					{
						uint64 Stride = 0, Size = 0;
						const uint64 Offset = UE::RHITextureUtils::CalculateSubresourceOffset(Desc, Face, Array, Mip, Stride, Size);
						if (Offset + Size > uint64(Data.Num()) || Stride == 0)
						{
							continue;
						}
						const int32 Width = FMath::Max(Desc.Extent.X >> Mip, 1);
						const int32 Height = FMath::Max(Desc.Extent.Y >> Mip, 1);
						const int32 Depth = Desc.IsTexture3D() ? FMath::Max(Desc.Depth >> Mip, 1) : 1;
						const uint32 Rows = uint32(FMath::DivideAndRoundUp<int32>(Height, Info.BlockSizeY));
						UploadSubresource(Target.GetReference(), Mip, uint32(Array * Faces + Face), FIntVector::ZeroValue, FIntVector(Width, Height, Depth), Data.GetData() + Offset, uint32(Stride), Rows);
					}
				}
			}
		});
	};

	if (CreateDesc.InitAction == ERHITextureInitAction::BulkData && CreateDesc.BulkData)
	{
		TArray<uint8> Data(static_cast<const uint8*>(CreateDesc.BulkData->GetResourceBulkData()), CreateDesc.BulkData->GetResourceBulkDataSize());
		CreateDesc.BulkData->Discard();
		UploadAll(Texture, MoveTemp(Data));
	}

	void* WritableData = nullptr;
	uint64 WritableSize = 0;
	TSharedPtr<TArray<uint8>> Staging;
	if (CreateDesc.InitAction == ERHITextureInitAction::Initializer)
	{
		Staging = MakeShared<TArray<uint8>>();
		Staging->SetNumZeroed(int32(WebGPUTextureSize(CreateDesc)));
		WritableData = Staging->GetData();
		WritableSize = Staging->Num();
	}

	return FWebGPUTextureInitializer(RHICmdList, Texture, WritableData, WritableSize,
		[Texture, Staging, UploadAll](FRHICommandListBase&) mutable
		{
			if (Staging)
			{
				UploadAll(Texture, MoveTemp(*Staging));
			}
			return TRefCountPtr<FRHITexture>(Texture.GetReference());
		},
		[Raw, WritableData](FRHITextureInitializer::FSubresourceIndex SubresourceIndex)
		{
			const FRHITextureDesc& TextureDesc = Raw->GetDesc();
			uint64 Stride = 0, Size = 0;
			const uint64 Offset = UE::RHITextureUtils::CalculateSubresourceOffset(TextureDesc, SubresourceIndex.FaceIndex, SubresourceIndex.ArrayIndex, SubresourceIndex.MipIndex, Stride, Size);
			FRHITextureSubresourceInitializer Result{};
			Result.Data = static_cast<uint8*>(WritableData) + Offset;
			Result.Stride = Stride;
			Result.Size = Size;
			return Result;
		});
}

#if PLATFORM_WASM
// 1 restores the copy path of RHIAsyncCreateTexture2D on Wasm (a copy of the caller's mips and a queued upload), for A/B runs.
// Native builds always take that path: their heap gives the copy back once the executor ran the upload.
static TAutoConsoleVariable<int32> CVarWebGPUAsyncCreateCopy(
	TEXT("r.WebGPU.AsyncCreateCopy"), 0,
	TEXT("Wasm: 0: async texture creation (texture streaming) uploads the initial mips from the caller's memory before it ")
	TEXT("returns, so a stream-in holds its mip data once. 1: copy the mips and queue their upload on the executor, which holds ")
	TEXT("them twice until the executor runs it. Read at each async creation; logged when it changes."),
	ECVF_RenderThreadSafe);

static bool WebGPUAsyncCreateCopies()
{
	const int32 Value = CVarWebGPUAsyncCreateCopy.GetValueOnAnyThread();
	static std::atomic<int32> LastLogged = -1;
	if (LastLogged.exchange(Value) != Value)
	{
		UE_LOGF(LogWebGPU, Display, "WebGPU: async texture creation uploads from the caller's mip data (no copy): %d (r.WebGPU.AsyncCreateCopy=%d)", Value == 0 ? 1 : 0, Value);
	}
	return Value != 0;
}
#endif

/** Executor: makes an async-created texture's object and uploads its first NumMips mips (MipData(Mip): tightly packed rows) */
static void WebGPUUploadInitialMips(FWebGPUTexture* Texture, uint32 NumMips, TFunctionRef<const uint8*(uint32)> MipData)
{
	CreateTextureObject(Texture);
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const FPixelFormatInfo& Format = GPixelFormats[Desc.Format];
	for (uint32 Mip = 0; Mip < NumMips; ++Mip)
	{
		const int32 Width = FMath::Max(Desc.Extent.X >> Mip, 1), Height = FMath::Max(Desc.Extent.Y >> Mip, 1);
		const uint32 RowPitch = uint32(FMath::DivideAndRoundUp<int32>(Width, Format.BlockSizeX) * Format.BlockBytes);
		UploadSubresource(Texture, Mip, 0, FIntVector::ZeroValue, FIntVector(Width, Height, 1), MipData(Mip), RowPitch, uint32(FMath::DivideAndRoundUp<int32>(Height, Format.BlockSizeY)));
	}
}

#if PLATFORM_WASM
/**
 * Wasm: makes the texture's object and uploads InitialMipData before RHIAsyncCreateTexture2D returns. Its callers free the mip
 * data right after the call, in the same streaming step, so the copy that a queued upload needed was allocated while their
 * data was still live and outlived it until the executor ran the upload (a tier's whole stream-in, 33-45 MB in one burst),
 * and the wasm heap keeps such a peak for good. The upload is a main-thread task of its own, not a closure in the executor's
 * queue: once a present waits for the browser's frame, queued work runs after that frame (the frame gate), so waiting for a
 * queued upload would hold the calling worker for one or two frames per stream-in, and the mobile tier has a single
 * background worker. Only background workers wait here: a call on the game thread (under -nothreading the streaming steps
 * run there) keeps the queued copy, so the game thread never waits for the main thread's next task.
 * Running out of the queue's order cannot reorder any work on this texture: it was created by this call and is not returned
 * until the upload is done, so no closure in the queue (and no other thread) can name it yet, and every later use (the
 * render thread's copy of the shared mips, sampling, a stream-out of it, its release) is queued only after this returns.
 * Creation and upload happen in this one task, in that order, as in the queued closure. The task runs on the executor's
 * thread between tasks, never inside a closure (only the fallback, when the task cannot be proxied, is a closure, queued in
 * order and waited for); it can run between two drain chunks, while a render or compute pass is held
 * open, which is safe only because creating the texture and UploadSubresource (queue writeTexture) record nothing into a
 * command encoder: an upload that encodes a copy would have to go through the queue. Calls without initial mips (a
 * stream-out's smaller texture) keep the queued path: they have nothing to upload, and their creation is ordered with the
 * queued copy into them.
 */
static void WebGPUUploadInitialMipsNow(FWebGPUTexture* Texture, void** InitialMipData, uint32 NumInitialMips)
{
	auto Upload = [Texture, InitialMipData, NumInitialMips]()
	{
		WebGPUUploadInitialMips(Texture, NumInitialMips, [InitialMipData](uint32 Mip) { return static_cast<const uint8*>(InitialMipData[Mip]); });
	};
	if (GWebGPUExecutor.IsExecutorThread())
	{
		Upload();
		return;
	}
#if !(defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD)
	struct FTask
	{
		FWebGPUTexture* Texture;
		void** MipData;
		uint32 NumMips;
		FEvent* Done;
	};
	FTask Task{ Texture, InitialMipData, NumInitialMips, FPlatformProcess::GetSynchEventFromPool(true) };
	// The proxied call only schedules the task (Emscripten also runs the system queue inside the main thread's lock waits,
	// which can be inside a drain). An immediate (a posted message), not a zero-delay timeout: browsers throttle timers on a
	// hidden page to about one a second, which would hold the caller that long per stream-in
	const bool bProxied = emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void* Arg)
		{
			emscripten_set_immediate([](void* TaskArg)
			{
				const FTask& Run = *static_cast<const FTask*>(TaskArg);
				WebGPUUploadInitialMips(Run.Texture, Run.NumMips, [&Run](uint32 Mip) { return static_cast<const uint8*>(Run.MipData[Mip]); });
				Run.Done->Trigger();
			}, Arg);
		}, &Task);
	if (bProxied)
	{
		FWebGPUScopedWait Timed(EWebGPUWait::AndWait);
		Task.Done->Wait();
	}
	FPlatformProcess::ReturnSynchEventToPool(Task.Done);
	if (!bProxied)
	{
		GWebGPUExecutor.EnqueueAndWait(MoveTemp(Upload));
	}
#endif
}
#endif

FTextureRHIRef FWebGPUDynamicRHI::RHIAsyncCreateTexture2D(uint32 SizeX, uint32 SizeY, uint8 Format, uint32 NumMips, ETextureCreateFlags Flags, ERHIAccess InResourceState, void** InitialMipData, uint32 NumInitialMips, const TCHAR* DebugName, FGraphEventRef& OutCompletionEvent)
{
	const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(DebugName, SizeX, SizeY, (EPixelFormat)Format)
		.SetFlags(Flags).SetNumMips(NumMips).SetInitialState(InResourceState);
	TRefCountPtr<FWebGPUTexture> Texture = new FWebGPUTexture(Desc);
	FWebGPUTexture* Raw = Texture.GetReference();
	Texture->StatsSize = WebGPUTextureSize(Desc);
	UE::RHICore::UpdateGlobalTextureStats(Desc, Texture->StatsSize, false, true);
#if !UE_BUILD_SHIPPING || PLATFORM_WASM
	if (WebGPUXRayActive())
	{
		FScopeLock Lock(&GLiveResourcesLock);
		GLiveTextures.Add(Raw);
	}
#endif
	OutCompletionEvent = nullptr;
	check(InitialMipData || NumInitialMips == 0);
#if PLATFORM_WASM
	if (NumInitialMips > 0 && !IsInGameThread() && !WebGPUAsyncCreateCopies())
	{
		// Uploaded before returning, from the caller's memory: the caller frees it on return, and a copy for the executor's
		// queue doubled the wasm heap peak of every stream-in (WebGPUUploadInitialMipsNow; background workers only)
		WebGPUUploadInitialMipsNow(Raw, InitialMipData, NumInitialMips);
		return TRefCountPtr<FRHITexture>(Texture.GetReference());
	}
#endif
	TArray<TArray<uint8>> Mips;
	const FPixelFormatInfo& Info = GPixelFormats[Format];
	for (uint32 Mip = 0; Mip < NumInitialMips; ++Mip)
	{
		const uint32 Width = FMath::Max(SizeX >> Mip, 1u), Height = FMath::Max(SizeY >> Mip, 1u);
		const uint64 Bytes = uint64(FMath::DivideAndRoundUp<uint32>(Width, Info.BlockSizeX)) * FMath::DivideAndRoundUp<uint32>(Height, Info.BlockSizeY) * Info.BlockBytes;
		Mips.Emplace(static_cast<const uint8*>(InitialMipData[Mip]), int32(Bytes));
	}
	GWebGPUExecutor.Enqueue([Raw, Keep = Texture, Mips = MoveTemp(Mips)]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Keep); };
		WebGPUUploadInitialMips(Raw, uint32(Mips.Num()), [&Mips](uint32 Mip) { return Mips[Mip].GetData(); });
	});
	return TRefCountPtr<FRHITexture>(Texture.GetReference());
}

FRHICalcTextureSizeResult FWebGPUDynamicRHI::RHICalcTexturePlatformSize(FRHITextureDesc const& Desc, uint32 FirstMipIndex)
{
	FRHICalcTextureSizeResult Result;
	Result.Size = WebGPUTextureSize(Desc);
	Result.Align = 256;
	return Result;
}

uint32 FWebGPUDynamicRHI::RHIComputeMemorySize(FRHITexture* TextureRHI)
{
	return TextureRHI ? uint32(WebGPUTextureSize(TextureRHI->GetDesc())) : 0;
}

FTextureReferenceRHIRef FWebGPUDynamicRHI::RHICreateTextureReference(FRHICommandListBase& RHICmdList, FRHITexture* InReferencedTexture)
{
	return new FWebGPUTextureReference(InReferencedTexture ? InReferencedTexture : FRHITextureReference::GetDefaultTexture());
}

// FDynamicRHI retargets a reference when the render thread translates the command list, but the executor resolved references
// only when it built a draw's bind group, up to two frames later, so draws already queued sampled the new texture before the
// work queued ahead of the update (a stream-in's resident-mip copy, and its new mips on the paths that queue them) had written
// it. The engine's view still changes at translate time; the executor's view (FWebGPUTextureReference) changes in a closure
// queued at that point, in order with the draws.
void FWebGPUDynamicRHI::RHIUpdateTextureReference(FRHICommandListBase& RHICmdList, FRHITextureReference* TextureRef, FRHITexture* NewTexture)
{
	// Every reference this RHI sees was created by RHICreateTextureReference above
	RHICmdList.EnqueueLambda(TEXT("WebGPU UpdateTextureReference"), [Ref = TRefCountPtr<FWebGPUTextureReference>(static_cast<FWebGPUTextureReference*>(TextureRef)),
		New = TRefCountPtr<FRHITexture>(NewTexture)](FRHICommandListBase&) mutable
	{
		if (!New.IsValid())
		{
			New = FRHITextureReference::GetDefaultTexture();
		}
		Ref->SetEngineTexture(New.GetReference());
		GWebGPUExecutor.Enqueue([Reference = MoveTemp(Ref), Target = MoveTemp(New)]() mutable
		{
			if (Reference->ExecutorTexture.GetReference() != Target.GetReference())
			{
				BumpBindings();   // a memoized stage group resolved the old texture
			}
			TRefCountPtr<FRHITexture> Old = MoveTemp(Reference->ExecutorTexture);
			Reference->ExecutorTexture = MoveTemp(Target);
			// Old and Reference can be references built from raw pointers when updates were recorded: handed back
			// (DeferReleaseResource's rule, WebGPUBindGroups.h)
			DeferRelease(Old);
			DeferRelease(Reference);
		});
	});
	RHICmdList.RHIThreadFence(true);   // as FDynamicRHI: a list that retargets references is not translated in parallel
}

// ----------------------------------------------------------------------------------------------------------------------
// Samplers, states, declarations

namespace
{
	/**
	 * Samplers shared by their WebGPU descriptor (with r.WebGPU.StableUniformSlots, which makes bindings repeat from frame
	 * to frame). The engine makes a new sampler state whenever an input changes that WebGPU has no field for (the material mip
	 * bias follows the screen percentage; WebGPU samplers have no LOD bias), so each such state got a new handle, and every
	 * bind group and render bundle naming it changed every frame. Equal descriptors now share one handle, kept for the
	 * device's life (descriptors are few); past MaxSharedSamplers a state makes its own handle as before. Executor only.
	 */
	struct FSamplerKey
	{
		uint32 Words[8] = {};
		bool operator==(const FSamplerKey& Other) const { return FMemory::Memcmp(Words, Other.Words, sizeof(Words)) == 0; }
		friend uint32 GetTypeHash(const FSamplerKey& Key) { return FCrc::MemCrc32(Key.Words, sizeof(Key.Words)); }
	};
	TMap<FSamplerKey, WGPUSampler> GSharedSamplers;
	constexpr int32 MaxSharedSamplers = 4096;

}

/** r.WebGPU.StableUniformSlots: bindings that repeat from frame to frame (slots, shared samplers, uniform buffer spares) */
static bool StableBindings()
{
	return StableBindingsEnabled();
}

namespace
{
	bool ShareSamplers()
	{
		return StableBindings();
	}
}

FWebGPUSamplerState::~FWebGPUSamplerState()
{
	WGPUSampler A = bSharedSampler ? nullptr : Sampler, B = bSharedNonFilteringSampler ? nullptr : NonFilteringSampler;   // shared handles stay
	if (A || B)
	{
		GWebGPUExecutor.Enqueue([A, B]() { if (A) { ForgetBindGroupsUsing(A); wgpuSamplerRelease(A); } if (B) { ForgetBindGroupsUsing(B); wgpuSamplerRelease(B); } });
	}
}

WGPUSampler FWebGPUSamplerState::GetSampler(bool bFiltering)
{
	WGPUSampler& Target = bFiltering ? Sampler : NonFilteringSampler;
	if (!Target)
	{
		WGPUSamplerDescriptor Desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
		Desc.addressModeU = WebGPUAddressMode(Initializer.AddressU);
		Desc.addressModeV = WebGPUAddressMode(Initializer.AddressV);
		Desc.addressModeW = WebGPUAddressMode(Initializer.AddressW);
		const bool bLinear = bFiltering && Initializer.Filter != SF_Point;
		// SF_AnisotropicPoint (the World texture groups' default) filters like SF_AnisotropicLinear, as on D3D11/D3D12: WebGPU
		// only allows anisotropy with linear mips, and point mips without anisotropy blurred every oblique world texture
		const bool bAnisotropic = Initializer.Filter == SF_AnisotropicLinear || Initializer.Filter == SF_AnisotropicPoint;
		Desc.magFilter = bLinear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
		Desc.minFilter = bLinear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
		Desc.mipmapFilter = (bFiltering && (Initializer.Filter == SF_Trilinear || bAnisotropic)) ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
		Desc.lodMinClamp = FMath::Max(Initializer.MinMipLevel, 0.0f);
		Desc.lodMaxClamp = FMath::Min(Initializer.MaxMipLevel, 32.0f);
		// An
		// initializer whose max is below its min by a hair, or NaN, becomes a sampler clamped at the min level instead of a
		// validation error (and the invalid bind groups that follow)
		if (!(Desc.lodMaxClamp >= Desc.lodMinClamp))
		{
			Desc.lodMaxClamp = Desc.lodMinClamp;
		}
		if (Initializer.SamplerComparisonFunction != SCF_Never)
		{
			Desc.compare = WebGPUCompare(ECompareFunction(Initializer.SamplerComparisonFunction == SCF_Less ? CF_Less : CF_LessEqual));
		}
		if (bLinear && Desc.mipmapFilter == WGPUMipmapFilterMode_Linear && bAnisotropic)
		{
			// 0 means r.MaxAnisotropy (the shared World group samplers pass 0), as in the other RHIs
			Desc.maxAnisotropy = uint16(ComputeAnisotropyRT(Initializer.MaxAnisotropy));
		}
		if (ShareSamplers())
		{
			FSamplerKey Key;
			Key.Words[0] = uint32(Desc.addressModeU) | (uint32(Desc.addressModeV) << 8) | (uint32(Desc.addressModeW) << 16);
			Key.Words[1] = uint32(Desc.magFilter) | (uint32(Desc.minFilter) << 8) | (uint32(Desc.mipmapFilter) << 16);
			FMemory::Memcpy(&Key.Words[2], &Desc.lodMinClamp, sizeof(float));
			FMemory::Memcpy(&Key.Words[3], &Desc.lodMaxClamp, sizeof(float));
			Key.Words[4] = uint32(Desc.compare);
			Key.Words[5] = uint32(Desc.maxAnisotropy);
			if (WGPUSampler* Shared = GSharedSamplers.Find(Key))
			{
				Target = *Shared;
			}
			else if (GSharedSamplers.Num() < MaxSharedSamplers)
			{
				Target = wgpuDeviceCreateSampler(GWebGPU.Device, &Desc);
				GSharedSamplers.Add(Key, Target);
			}
			(bFiltering ? bSharedSampler : bSharedNonFilteringSampler) = Target != nullptr;
		}
		if (!Target)
		{
			Target = wgpuDeviceCreateSampler(GWebGPU.Device, &Desc);
		}
	}
	return Target;
}

FSamplerStateRHIRef FWebGPUDynamicRHI::RHICreateSamplerState(const FSamplerStateInitializerRHI& Initializer)
{
	FWebGPUSamplerState* State = new FWebGPUSamplerState();
	State->Initializer = Initializer;
	return State;
}

FRasterizerStateRHIRef FWebGPUDynamicRHI::RHICreateRasterizerState(const FRasterizerStateInitializerRHI& Initializer)
{
	FWebGPURasterizerState* State = new FWebGPURasterizerState();
	State->Initializer = Initializer;
	State->Hash = GetTypeHash(Initializer);
	return State;
}

FDepthStencilStateRHIRef FWebGPUDynamicRHI::RHICreateDepthStencilState(const FDepthStencilStateInitializerRHI& Initializer)
{
	FWebGPUDepthStencilState* State = new FWebGPUDepthStencilState();
	State->Initializer = Initializer;
	State->Hash = GetTypeHash(Initializer);
	return State;
}

FBlendStateRHIRef FWebGPUDynamicRHI::RHICreateBlendState(const FBlendStateInitializerRHI& Initializer)
{
	FWebGPUBlendState* State = new FWebGPUBlendState();
	State->Initializer = Initializer;
	State->Hash = GetTypeHash(Initializer);
	return State;
}

FVertexDeclarationRHIRef FWebGPUDynamicRHI::RHICreateVertexDeclaration(const FVertexDeclarationElementList& Elements)
{
	FWebGPUVertexDeclaration* Declaration = new FWebGPUVertexDeclaration();
	Declaration->Elements = Elements;
	static_assert(sizeof(FVertexElement) == 8, "FVertexElement is hashed as bytes");
	// Hashed in a fixed order (stream, offset, attribute), so declarations with the same elements in another order share a
	// hash and so pipelines: the vertex state built from them is the same (each attribute names its buffer, offset and
	// location). The engine's PSO cache stores the elements in this order, so its entries meet the draws they were recorded from
	FVertexDeclarationElementList Sorted = Elements;
	Sorted.Sort([](const FVertexElement& A, const FVertexElement& B)
	{
		if (A.StreamIndex != B.StreamIndex) { return A.StreamIndex < B.StreamIndex; }
		if (A.Offset != B.Offset) { return A.Offset < B.Offset; }
		return A.AttributeIndex < B.AttributeIndex;
	});
	Declaration->Hash = FCrc::MemCrc32(Sorted.GetData(), Sorted.Num() * sizeof(FVertexElement));
	return Declaration;
}

// ----------------------------------------------------------------------------------------------------------------------
// Shaders

/** -WebGPUPipelineTimes: running totals over every shader and module created since start (released ones are not subtracted),
 *  in the lines of each shader, module and unpack */
struct FWebGPUShaderBytes
{
	std::atomic<int64> Shaders{0}, Received{0}, Kept{0}, Text{0}, PackedText{0}, Packed{0}, WithSecond{0}, SecondDropped{0}, Modules{0}, ModuleText{0};
	std::atomic<int64> PackMicros{0}, MaxPackMicros{0}, Unpacks{0}, UnpackMicros{0}, MaxUnpackMicros{0};
	static void Max(std::atomic<int64>& Into, int64 Value)
	{
		for (int64 Old = Into.load(); Value > Old && !Into.compare_exchange_weak(Old, Value);) {}
	}
};
static FWebGPUShaderBytes GWebGPUShaderBytes;

static TAutoConsoleVariable<int32> CVarWebGPUShaderText(
	TEXT("r.WebGPU.ShaderText"), 2,
	TEXT("What the RHI keeps of each shader's code, read once when the first shader is created: 2 (default) only the container")
	TEXT(" this device uses, its WGSL Oodle-packed and unpacked for each read; 1 that container with plain WGSL; 0 all the code")
	TEXT(" received, plain (the previous behaviour, for A/B runs). Set it in an ini or a device profile; -WebGPUShaderText=N on")
	TEXT(" the command line wins, also in Shipping, which ignores -ini: and -dpcvars (Test and Shipping pages filter link")
	TEXT(" arguments: put it in UECommandLine.txt or the ue-args meta)"),
	ECVF_ReadOnly);

static int32 WebGPUShaderTextMode()
{
	int32 Mode = CVarWebGPUShaderText.GetValueOnAnyThread();
	FParse::Value(FCommandLine::Get(), TEXT("WebGPUShaderText="), Mode);
	UE_LOGF(LogWebGPU, Display, "WebGPU shader text: mode %d (r.WebGPU.ShaderText / -WebGPUShaderText)", Mode);
	return Mode;
}

bool FWebGPUShaderData::Init(TConstArrayView<uint8> InCode, const TCHAR* StageName)
{
	// UE wraps the platform code with optional data at the end (UE::ShaderCode); the container's sizes ignore it. InCode is
	// the library's decoded group, freed when the create returns: what is kept is copied out of it
	FWebGPUShaderCodeView Own;
	if (!Own.Parse(InCode))
	{
		UE_LOGF(LogWebGPU, Error, "Invalid %ls shader container (%d bytes)", StageName, InCode.Num());
		return false;
	}
	EntryPoint = FAnsiString(Own.EntryPoint);
	const auto ContainerEnd = [](const FWebGPUShaderCodeView& Container, const uint8* Start)
	{
		return int32(Container.ResourceTable.GetData() + Container.ResourceTable.Num() - Start);
	};
	const int32 OwnSize = ContainerEnd(Own, InCode.GetData());
	TConstArrayView<uint8> Use(InCode.GetData(), OwnSize);
	FWebGPUShaderCodeView UseView = Own;
	// ShaderFormatWGSL's low-limit variant (Pad[2] == 2): a compute shader over the device's per-stage storage buffer limit (10
	// on Chrome with an Apple GPU) takes the container after this one, which gathers down to Pad[1] storage buffers. Only the
	// container this device uses is kept: the limit is the device's and is fixed for its life
	const uint32 Limit = GWebGPU.Limits.maxStorageBuffersPerShaderStage;
	uint32 NumStorage = 0;
	for (const FWebGPUShaderBinding& Binding : Own.Bindings)
	{
		NumStorage += Binding.Kind == EWebGPUBindingKind::StorageBuffer || Binding.Kind == EWebGPUBindingKind::StorageBufferRead
			|| Binding.Kind == EWebGPUBindingKind::StorageBufferGather ? 1 : 0;
	}
	if (Limit != 0 && NumStorage > Limit)
	{
		const uint32 Budget = Own.Header->Stage == EWebGPUShaderStage::Compute && Own.Header->Pad[2] == 2 ? Own.Header->Pad[1] : 0;
		FWebGPUShaderCodeView Low;
		if (Budget != 0 && Limit >= Budget && Low.Parse(InCode.Mid(OwnSize)) && Low.Header->Stage == EWebGPUShaderStage::Compute)
		{
			UseView = Low;
			Use = InCode.Mid(OwnSize, ContainerEnd(Low, InCode.GetData() + OwnSize));
			UE_LOGF(LogWebGPU, Display, "%hs: %u storage buffers, the device allows %u: using its variant gathered down to %u", *EntryPoint,
				NumStorage, Limit, Budget);
		}
		else
		{
			// its draws or dispatches are skipped (WebGPUBindGroups.cpp BuildStageGroup); said here once, when it is created
			UE_LOGF(LogWebGPU, Warning, "%ls shader %hs binds %u storage buffers, the device allows %u%ls: it will be skipped", StageName, *EntryPoint,
				NumStorage, Limit, Budget != 0 ? *FString::Printf(TEXT(" (its variant needs %u)"), Budget) : TEXT(""));
		}
	}
	// The text is packed once here and unpacked for each reader (Wgsl): a reader can come at any time, a new pipeline of the
	// shader, a storage-format set or a bind-time read, so it cannot be freed when the module is made
	static const int32 KeepMode = WebGPUShaderTextMode();
	const bool bKeepText = KeepMode == 0;
	const bool bPlainText = KeepMode == 1;
	const FAnsiStringView Text = UseView.Code;
	WgslLength = Text.Len();
	const double PackStartS = FPlatformTime::Seconds();
	if (!bKeepText && !bPlainText && Text.Len() > 0)
	{
#if defined(UE_WASM_OODLE_STUB) && UE_WASM_OODLE_STUB
		// When Oodle is stripped on Wasm, pack retained WGSL with Zlib instead of hitting the Oodle stub error path.
		int32 CompressedSize = FCompression::CompressMemoryBound(NAME_Zlib, Text.Len(), COMPRESS_BiasSpeed);
		if (CompressedSize > 0)
		{
			TArray<uint8> Scratch;
			Scratch.SetNumUninitialized(CompressedSize);
			if (FCompression::CompressMemory(NAME_Zlib, Scratch.GetData(), CompressedSize, Text.GetData(), Text.Len(), COMPRESS_BiasSpeed)
				&& CompressedSize > 0 && CompressedSize < Text.Len())
			{
				PackedWgsl = TArray<uint8>(Scratch.GetData(), CompressedSize);
				bPackedZlib = true;
			}
		}
#else
		const int64 Bound = FOodleDataCompression::CompressedBufferSizeNeeded(Text.Len());
		TArray<uint8> Scratch;
		Scratch.SetNumUninitialized(int32(Bound));
		const int64 Size = FOodleDataCompression::Compress(Scratch.GetData(), Bound, Text.GetData(), Text.Len(),
			FOodleDataCompression::ECompressor::Mermaid, FOodleDataCompression::ECompressionLevel::SuperFast);
		if (Size > 0 && Size < Text.Len())
		{
			PackedWgsl = TArray<uint8>(Scratch.GetData(), int32(Size));
		}
#endif
	}
	const int64 PackMicros = int64((FPlatformTime::Seconds() - PackStartS) * 1e6);
	if (PackedWgsl.Num() > 0)
	{
		// The container without its text: header, bindings, vertex inputs and entry point, then the resource table
		const int32 TextAt = int32(reinterpret_cast<const uint8*>(Text.GetData()) - Use.GetData());
		Code.Reserve(Use.Num() - Text.Len());
		Code.Append(Use.GetData(), TextAt);
		Code.Append(Use.GetData() + TextAt + Text.Len(), Use.Num() - TextAt - Text.Len());
		reinterpret_cast<FWebGPUShaderHeader*>(Code.GetData())->CodeLength = 0;
	}
	else
	{
		const TConstArrayView<uint8> Keep = bKeepText ? InCode : Use;
		Code = TArray<uint8>(Keep.GetData(), Keep.Num());
	}
	verify(View.Parse(Code));
	if (bKeepText && UseView.Header != Own.Header)
	{
		View.Parse(TConstArrayView<uint8>(Code).Mid(OwnSize));
	}
	static const bool bTimes = FParse::Param(FCommandLine::Get(), TEXT("WebGPUPipelineTimes"));
	if (bTimes)
	{
		FWebGPUShaderBytes& Bytes = GWebGPUShaderBytes;
		const int64 Kept = Code.Num() + PackedWgsl.Num();
		const int64 Second = bKeepText ? 0 : InCode.Num() - Use.Num();
		Bytes.Shaders += 1;
		Bytes.Received += InCode.Num();
		Bytes.Kept += Kept;
		Bytes.Text += Text.Len();
		Bytes.PackedText += PackedWgsl.Num() > 0 ? Text.Len() : 0;
		Bytes.Packed += PackedWgsl.Num();
		Bytes.WithSecond += InCode.Num() > OwnSize ? 1 : 0;
		Bytes.SecondDropped += Second;
		Bytes.PackMicros += PackMicros;
		FWebGPUShaderBytes::Max(Bytes.MaxPackMicros, PackMicros);
		UE_LOGF(LogWebGPU, Display, "WebGPU shader: %hs (%ls) %d B in, %lld B kept (a copy; text %d B, packed %d B in %.3f ms, other container %lld B dropped);"
			" totals: %lld shaders, %.1f KB in, %.1f KB kept, %.1f KB text (%.1f KB of it packed to %.1f KB) in %.1f ms (slowest %.3f ms), %lld with a second container (%.1f KB dropped)",
			*EntryPoint, StageName, InCode.Num(), Kept, Text.Len(), PackedWgsl.Num(), double(PackMicros) / 1000.0, Second, Bytes.Shaders.load(),
			double(Bytes.Received.load()) / 1024.0, double(Bytes.Kept.load()) / 1024.0, double(Bytes.Text.load()) / 1024.0,
			double(Bytes.PackedText.load()) / 1024.0, double(Bytes.Packed.load()) / 1024.0,
			double(Bytes.PackMicros.load()) / 1000.0, double(Bytes.MaxPackMicros.load()) / 1000.0, Bytes.WithSecond.load(), double(Bytes.SecondDropped.load()) / 1024.0);
	}
	if (View.Header->Pad[0] == 1)
	{
		// ShaderFormatWGSL could not translate this shader and compiled an empty stub
		FAnsiString FirstLine(Text);
		int32 End = INDEX_NONE;
		if (FirstLine.FindChar('\n', End)) { FirstLine.LeftInline(End); }
		UE_LOGF(LogWebGPU, Warning, "Using a stub %ls shader (entry %hs): its WGSL translation failed at cook time; %hs", StageName, *EntryPoint, *FirstLine);
	}
	static const bool bEager = FParse::Param(FCommandLine::Get(), TEXT("WebGPUEagerShaderModules"));
	if (bEager)
	{
		FWebGPUShaderData* Self = this;
		GWebGPUExecutor.Enqueue([Self]() { Self->ModuleNow(); });
	}
	return true;
}

WGPUShaderModule FWebGPUShaderData::ModuleNow()
{
	if (!Module && !bModuleTried)
	{
		bModuleTried = true;
		TArray<ANSICHAR> Scratch;
		Module = CreateModule(Wgsl(Scratch, TEXT("own module")), TEXT("own"));
	}
	return Module;
}

FAnsiStringView FWebGPUShaderData::Wgsl(TArray<ANSICHAR>& Scratch, const TCHAR* Reader) const
{
	if (PackedWgsl.Num() == 0)
	{
		return View.Code;
	}
	// Unpacked per call into the caller's temporary: nothing shared between threads, nothing kept
	const double StartS = FPlatformTime::Seconds();
	Scratch.SetNumUninitialized(WgslLength);
	const bool bUnpackedOk = bPackedZlib
		? FCompression::UncompressMemory(NAME_Zlib, Scratch.GetData(), WgslLength, PackedWgsl.GetData(), PackedWgsl.Num())
		: FOodleDataCompression::Decompress(Scratch.GetData(), WgslLength, PackedWgsl.GetData(), PackedWgsl.Num());
	if (!bUnpackedOk)
	{
		// Bytes this process packed and still owns: only memory corruption makes them fail, and every reader relies on HasCode()
		UE_LOGF(LogWebGPU, Fatal, "%hs: its packed WGSL (%d bytes, %d unpacked) does not unpack", *EntryPoint, PackedWgsl.Num(), WgslLength);
		return FAnsiStringView();
	}
	static const bool bTimes = FParse::Param(FCommandLine::Get(), TEXT("WebGPUPipelineTimes"));
	if (bTimes)
	{
		FWebGPUShaderBytes& Bytes = GWebGPUShaderBytes;
		const int64 Micros = int64((FPlatformTime::Seconds() - StartS) * 1e6);
		Bytes.Unpacks += 1;
		Bytes.UnpackMicros += Micros;
		FWebGPUShaderBytes::Max(Bytes.MaxUnpackMicros, Micros);
		UE_LOGF(LogWebGPU, Display, "WebGPU unpack: %hs (%ls) %.1f KB in %.3f ms; totals: %lld unpacks, %.1f ms (slowest %.3f ms)", *EntryPoint, Reader,
			double(WgslLength) / 1024.0, double(Micros) / 1000.0, Bytes.Unpacks.load(), double(Bytes.UnpackMicros.load()) / 1000.0,
			double(Bytes.MaxUnpackMicros.load()) / 1000.0);
	}
	return FAnsiStringView(Scratch.GetData(), WgslLength);
}

WGPUShaderModule FWebGPUShaderData::CreateModule(FAnsiStringView Wgsl, const TCHAR* Kind)
{
	const FAnsiString Source(Wgsl);
	WGPUShaderSourceWGSL WgslSource = WGPU_SHADER_SOURCE_WGSL_INIT;
	WgslSource.code = WGPUStringView{ *Source, size_t(Source.Len()) };
	WGPUShaderModuleDescriptor Desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
	Desc.nextInChain = &WgslSource.chain;
	Desc.label = WGPUStringView{ *EntryPoint, size_t(EntryPoint.Len()) };
	const double StartS = FPlatformTime::Seconds();
	WGPUShaderModule Created = wgpuDeviceCreateShaderModule(GWebGPU.Device, &Desc);
	static const bool bTimes = FParse::Param(FCommandLine::Get(), TEXT("WebGPUPipelineTimes"));
	if (bTimes)
	{
		FWebGPUShaderBytes& Bytes = GWebGPUShaderBytes;
		Bytes.Modules += 1;
		Bytes.ModuleText += Source.Len();
		UE_LOGF(LogWebGPU, Display, "WebGPU module: %hs (%ls) %.1f KB at %.3f s, %.2f ms to queue; totals: %lld modules, %.1f KB of WGSL",
			*EntryPoint, Kind, double(Source.Len()) / 1024.0, StartS - GStartTime, (FPlatformTime::Seconds() - StartS) * 1000.0,
			Bytes.Modules.load(), double(Bytes.ModuleText.load()) / 1024.0);
	}
	return Created;
}

void FWebGPUShaderData::ReleaseModule()
{
	// The storage-format and interpolation variants go too when Module was never made
	// (ModuleFor can create a variant without ModuleNow)
	const WGPUShaderModule Handle = Module;
	Module = nullptr;
	TArray<WGPUShaderModule> Others;
	for (const TPair<uint32, WGPUShaderModule>& Pair : Variants)
	{
		if (Pair.Value && Pair.Value != Handle)
		{
			Others.Add(Pair.Value);
		}
	}
	Variants.Reset();
	if (Others.Num() > 0)
	{
		GWebGPUExecutor.Enqueue([Others]() { for (WGPUShaderModule Other : Others) { wgpuShaderModuleRelease(Other); } });
	}
	if (Handle)
	{
		GWebGPUExecutor.Enqueue([Handle]() { wgpuShaderModuleRelease(Handle); });
	}
}

FWebGPUShaderData* WebGPUGetShaderData(FRHIShader* Shader)
{
	if (!Shader)
	{
		return nullptr;
	}
	switch (Shader->GetFrequency())
	{
	case SF_Vertex: return static_cast<FWebGPUVertexShader*>(Shader);
	case SF_Pixel: return static_cast<FWebGPUPixelShader*>(Shader);
	case SF_Compute: return static_cast<FWebGPUComputeShader*>(Shader);
	default: return nullptr;
	}
}

/**
 * Names a shader whose device-scope barriers the WGSL translation wrote at workgroup scope (ShaderFormatWGSL's
 * WebGPUNarrowedBarriersOptionalDataKey), once per shader and run. The cook's note on it is a compile message, which a
 * cook from the shader cache or the DDC does not print; this report comes with the code.
 */
static void LogNarrowedBarriersOnce(const FShaderCodeReader& Reader)
{
	int32 Size = -1;
	const uint8* Value = Reader.FindOptionalDataAndSize(EShaderOptionalDataKey(WebGPUNarrowedBarriersOptionalDataKey), Size);
	FString Shader;
	int32 Count = 0;
	if (!Value || Size < 2 || !WebGPUParseNarrowedBarriers(FAnsiStringView(reinterpret_cast<const ANSICHAR*>(Value), Size - 1), Shader, Count))
	{
		return;
	}
	static FCriticalSection Lock;
	static TSet<FString> Named;
	int32 NumNamed = 0;
	{
		FScopeLock ScopeLock(&Lock);
		bool bAlreadyNamed = false;
		Named.Add(Shader, &bAlreadyNamed);
		if (bAlreadyNamed)
		{
			return;
		}
		NumNamed = Named.Num();
	}
	// Shaders whose compiled code is identical share one compiled output (the shader cache, and shader maps by output hash),
	// so the name is the first of them to compile; the barriers are in the code, so the count holds for each
	UE_LOGF(LogWebGPU, Display, "WebGPU: shader %ls (or another shader with the same code) has %d device-scope barrier(s) written at workgroup scope (WGSL has no barrier across workgroups); %d such shader(s) created so far", *Shader, Count, NumNamed);
}

template <typename TShader>
static TShader* CreateWebGPUShader(const FRHICreateShaderDesc& Desc, const TCHAR* StageName)
{
	TShader* Shader = new TShader();
	// Strip UE's optional data trailer (shader code wrappers): the RHI gets [code][optional data][size]
	TConstArrayView<uint8> Code = Desc.Code;
	FShaderCodeReader Reader(Code);
	const int32 ActualSize = Reader.GetActualShaderCodeSize();
	if (ActualSize > 0 && ActualSize < Code.Num())
	{
		LogNarrowedBarriersOnce(Reader);
	}
	Shader->RHIShader = Shader;
	if (Shader->Init(TConstArrayView<uint8>(Code.GetData(), ActualSize > 0 ? ActualSize : Code.Num()), StageName) && Shader->View.ResourceTable.Num() > 0)
	{
		// The uniform buffer resource table (resources inside uniform buffers, and the static slots of the shader's buffers)
		FMemoryReaderView Ar(Shader->View.ResourceTable);
		Shader->SerializeShaderResourceTable(Ar);
		UE::RHICore::InitStaticUniformBufferSlots(Shader);
	}
	return Shader;
}

FVertexShaderRHIRef FWebGPUDynamicRHI::RHICreateVertexShader(const FRHICreateShaderDesc& Desc) { return CreateWebGPUShader<FWebGPUVertexShader>(Desc, TEXT("vertex")); }
FPixelShaderRHIRef FWebGPUDynamicRHI::RHICreatePixelShader(const FRHICreateShaderDesc& Desc) { return CreateWebGPUShader<FWebGPUPixelShader>(Desc, TEXT("pixel")); }
FComputeShaderRHIRef FWebGPUDynamicRHI::RHICreateComputeShader(const FRHICreateShaderDesc& Desc) { return CreateWebGPUShader<FWebGPUComputeShader>(Desc, TEXT("compute")); }

// ----------------------------------------------------------------------------------------------------------------------
// Uniform buffers (commands recorded earlier keep the old data: an update writes a new buffer or ring slot, or in place
// only when no draw of the submission being recorded binds the buffer, in-place uniform update)

FWebGPUUniformBuffer::~FWebGPUUniformBuffer()
{
	if (WGPUBuffer Handle = bRingBacked ? nullptr : Buffer)
	{
		GWebGPUExecutor.Enqueue([Handle]() { ForgetBindGroupsUsing(Handle); WebGPUDeferDestroy(Handle); });
	}
	if (WGPUBuffer Handle = Spare)
	{
		GWebGPUExecutor.Enqueue([Handle]() { ForgetBindGroupsUsing(Handle); WebGPUDeferDestroy(Handle); });
	}
}

void FWebGPUUniformBuffer::Fill(const void* Contents)
{
	FWebGPUUniformBuffer* UniformBuffer = this;
	const FRHIUniformBufferLayout& UBLayout = UniformBuffer->GetLayout();
	UniformBuffer->Size = UBLayout.ConstantBufferSize;
	// Resources referenced by the layout
	const int32 NumResources = UBLayout.Resources.Num();
	TArray<TRefCountPtr<FRHIResource>> Table;
	Table.SetNum(NumResources);
	for (int32 Index = 0; Index < NumResources; ++Index)
	{
		// RDG members hold FRDGResource pointers: GetShaderParameterResourceRHI resolves them to their RHI resources
		Table[Index] = Contents ? GetShaderParameterResourceRHI(Contents, UBLayout.Resources[Index].MemberOffset, UBLayout.Resources[Index].MemberType) : nullptr;
	}
	// UE 5.9's ERHIUniformBufferFlags has no UniformView, so no layout asks for a uniform view
	const bool bUniformView = false;
	if (UniformBuffer->ResourceTable.Num() == 0)
	{
		// The first fill: nothing queued uses this buffer yet
		UniformBuffer->ResourceTable = MoveTemp(Table);
		if (bUniformView) { UniformBuffer->UniformViewSRV = static_cast<FRHIShaderResourceView*>(UniformBuffer->ResourceTable[0].GetReference()); }
	}
	else
	{
		// An update replaces the resources on the executor, in order with the draws queued before it, which still read
		// the old table (it was swapped on the calling thread: a draw then read a released resource, "OldPacked & DeletingBit")
		GWebGPUExecutor.Enqueue([Keep = TRefCountPtr<FWebGPUUniformBuffer>(UniformBuffer), Table = MoveTemp(Table), bUniformView]() mutable
		{
			ON_SCOPE_EXIT { DeferRelease(Keep); };
			BumpBindings();   // A group read the old table
			for (TRefCountPtr<FRHIResource>& Old : Keep->ResourceTable) { DeferRelease(Old); }
			DeferRelease(Keep->UniformViewSRV);
			Keep->ResourceTable = MoveTemp(Table);
			if (bUniformView) { Keep->UniformViewSRV = static_cast<FRHIShaderResourceView*>(Keep->ResourceTable[0].GetReference()); }
		});
	}
	if (bUniformView)
	{
		return;
	}
	if (UBLayout.ConstantBufferSize == 0 || !Contents)
	{
		return;
	}
	TArray<uint8> Data(static_cast<const uint8*>(Contents), UBLayout.ConstantBufferSize);
	FSubmitStats::Add(EStat::UniformBufferFills);
	FSubmitStats::Add(EStat::Commands);
	GWebGPUExecutor.Enqueue([Keep = TRefCountPtr<FWebGPUUniformBuffer>(UniformBuffer), Data = MoveTemp(Data)]() mutable
	{
		ON_SCOPE_EXIT { DeferRelease(Keep); };   // built from a raw pointer (at creation or when the update is recorded): handed back (WebGPUBindGroups.h)
		if (SubmitLevers().bSkipSameUniforms && Keep->Buffer && !Keep->bRingBacked && Keep->Shadow.Num() == Data.Num()
			&& FMemory::Memcmp(Keep->Shadow.GetData(), Data.GetData(), Data.Num()) == 0)
		{
			// Its own buffer already holds these constants (a ring slot is reused, so a ring-backed buffer always writes)
			FSubmitStats::Add(EStat::UniformBuffersSame);
			return;
		}
		if (SubmitLevers().bUniformInPlace && Keep->Buffer && !Keep->bRingBacked && Keep->LastBoundSerial != SubmitSerial()
			&& Keep->Shadow.Num() == Data.Num())
		{
			// No draw of the submission being recorded binds the buffer, so a queue write in place is ordered
			// after every submission that read the old data: no new buffer, and the bind groups that bind it stay valid
			FSubmitStats::NoteUpload([&]() { return TEXT("ub:") + Keep->GetLayout().GetDebugName(); }, Data.Num());
			WriteBufferPadded(Keep->Buffer, 0, Data.GetData(), Data.Num());
			FSubmitStats::Add(EStat::UniformBufferBytes, Data.Num());
			FSubmitStats::Add(EStat::UniformBuffersInPlace);
			Keep->Shadow = Data;
			return;
		}
		if (StableBindings() && !Keep->bSingleFrame && Keep->Buffer && !Keep->bRingBacked && Keep->Shadow.Num() == Data.Num())
		{
			// Bound in the submission being recorded, so no write in place: the spare (bound only in earlier submissions, so a
			// queue write in place is ordered after them) takes the constants and the two swap. The handles alternate instead
			// of a new one each update, so the bind groups and render bundles naming them are reused (r.WebGPU.StableUniformSlots)
			WGPUBuffer Previous = Keep->Buffer;
			const uint64 PreviousSerial = Keep->LastBoundSerial;
			if (Keep->Spare && Keep->SpareBoundSerial != SubmitSerial())
			{
				Keep->Buffer = Keep->Spare;
				Keep->LastBoundSerial = Keep->SpareBoundSerial;
				FSubmitStats::Add(EStat::UniformBuffersInPlace);
			}
			else
			{
				if (Keep->Spare)
				{
					ForgetBindGroupsUsing(Keep->Spare);   // two updates bound in one submission: the older spare goes
					WebGPUDeferDestroy(Keep->Spare);
				}
				WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
				Desc.size = Align(uint64(Data.Num()), uint64(16));
				Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst | (BufferDumpsEnabled() ? WGPUBufferUsage_CopySrc : WGPUBufferUsage_None);
				Keep->Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
				Keep->LastBoundSerial = ~0ull;
				FSubmitStats::Add(EStat::UniformBuffersCreated);
			}
			Keep->Spare = Previous;
			Keep->SpareBoundSerial = PreviousSerial;
			FSubmitStats::NoteUpload([&]() { return TEXT("ubspare:") + Keep->GetLayout().GetDebugName(); }, Data.Num());
			WriteBufferPadded(Keep->Buffer, 0, Data.GetData(), Data.Num());
			FSubmitStats::Add(EStat::UniformBufferBytes, Data.Num());
			Keep->Shadow = Data;
			return;
		}
		if (Keep->Buffer && !Keep->bRingBacked)
		{
			ForgetBindGroupsUsing(Keep->Buffer);
			wgpuBufferRelease(Keep->Buffer);
		}
		Keep->Buffer = nullptr;
		Keep->Offset = 0;
		Keep->bRingBacked = false;
		Keep->bSlotBacked = false;
		FSubmitStats::Add(EStat::UniformBufferBytes, Data.Num());
		if (Keep->bSingleFrame && SubmitLevers().bUniformRing)
		{
			// No buffer of its own, a slot in the uniform ring (the bind groups that bind it stay valid across frames)
			if (!SubmitLevers().bBatchUniformRing)
			{
				FSubmitStats::NoteUpload([&]() { return TEXT("ubring:") + Keep->GetLayout().GetDebugName(); }, Data.Num());
			}
			// a stable slot when on (r.WebGPU.StableUniformSlots): the same offset every frame, for render bundles;
			// if both the stable slots and uniform ring are full for this submission, fall through to a standalone owned buffer.
			if (StableUniformSlotWrite(Keep.GetReference(), Data.GetData(), uint32(Data.Num()))
				|| UniformRingWrite(Data.GetData(), Data.Num(), Keep->Buffer, Keep->Offset))
			{
				Keep->bRingBacked = true;
				Keep->Shadow = Data;
				return;
			}
		}
		FSubmitStats::Add(EStat::UniformBuffersCreated);
		WGPUBufferDescriptor Desc = WGPU_BUFFER_DESCRIPTOR_INIT;
		Desc.size = Align(uint64(Data.Num()), uint64(16));
		Desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst | (BufferDumpsEnabled() ? WGPUBufferUsage_CopySrc : WGPUBufferUsage_None);   // Trace dumps copy from it
		Keep->Buffer = wgpuDeviceCreateBuffer(GWebGPU.Device, &Desc);
		FSubmitStats::NoteUpload([&]() { return TEXT("ubnew:") + Keep->GetLayout().GetDebugName(); }, Data.Num());
		WriteBufferPadded(Keep->Buffer, 0, Data.GetData(), Data.Num());
		// Kept for shaders that declare a larger block than the buffer (WebGPUCommands.cpp pads a copy)
		Keep->Shadow = Data;
	});
}

FUniformBufferRHIRef FWebGPUDynamicRHI::RHICreateUniformBuffer(const void* Contents, const FRHIUniformBufferLayout* Layout, EUniformBufferUsage Usage, EUniformBufferValidation Validation)
{
	// Referenced before Fill, whose closure (run inline on the executor thread) would otherwise give up the last reference
	TRefCountPtr<FWebGPUUniformBuffer> UniformBuffer = new FWebGPUUniformBuffer(Layout);
	UniformBuffer->bSingleFrame = Usage != UniformBuffer_MultiFrame;
	UniformBuffer->Fill(Contents);
	return UniformBuffer.GetReference();
}

void FWebGPUDynamicRHI::RHIUpdateUniformBuffer(FRHICommandListBase& RHICmdList, FRHIUniformBuffer* UniformBufferRHI, const void* Contents)
{
	static_cast<FWebGPUUniformBuffer*>(UniformBufferRHI)->Fill(Contents);
}

// ----------------------------------------------------------------------------------------------------------------------
// Views

namespace
{
	/** A typed view of a format narrower than 32 bits per component reads the buffer's expanded twin (WebGPUTypedBuffers.cpp):
	 *  the buffer remembers the format, so an in-order write can make the twin in the same order */
	void NoteTypedViewFormat(FRHIViewableResource* Resource, const FRHIViewDesc& ViewDesc)
	{
		if (!Resource || !ViewDesc.IsBuffer())
		{
			return;
		}
		FWebGPUBuffer* Buffer = static_cast<FWebGPUBuffer*>(static_cast<FRHIBuffer*>(Resource));
		const EPixelFormat Format = ViewDesc.IsSRV() ? ViewDesc.Buffer.SRV.Format : ViewDesc.Buffer.UAV.Format;
		const FRHIViewDesc::EBufferType Type = ViewDesc.IsSRV() ? ViewDesc.Buffer.SRV.BufferType : ViewDesc.Buffer.UAV.BufferType;
		if (Type == FRHIViewDesc::EBufferType::Typed && Format != PF_Unknown && GPixelFormats[Format].BlockBytes != 4 * GPixelFormats[Format].NumComponents)
		{
			Buffer->TwinFormatHint = uint8(Format);
		}
	}
}

FShaderResourceViewRHIRef FWebGPUDynamicRHI::RHICreateShaderResourceView(FRHICommandListBase& RHICmdList, FRHIViewableResource* Resource, FRHIViewDesc const& ViewDesc)
{
	NoteTypedViewFormat(Resource, ViewDesc);
	return new FRHIShaderResourceView(Resource, ViewDesc);
}

#if PLATFORM_WASM
extern "C" int emwgpuQueueCopyExternalImageToTexture(WGPUQueue Queue, WGPUTexture Texture, uint32 Width, uint32 Height, int FlipY);

bool WebGPUUploadExternalTexture2D(FRHITexture* TextureRHI, uint32 Width, uint32 Height, bool bFlipY)
{
	if (!TextureRHI || Width == 0 || Height == 0 || !GWebGPU.Queue)
	{
		return false;
	}
	FWebGPUTexture* Tex = static_cast<FWebGPUTexture*>(TextureRHI->GetTextureBaseRHI());
	if (!Tex)
	{
		return false;
	}
	bool bOk = false;
	GWebGPUExecutor.EnqueueAndWait([Tex, Width, Height, bFlipY, &bOk]()
	{
		WGPUTexture Handle = Tex->GetTexture();
		if (!Handle)
		{
			return;
		}
		bOk = emwgpuQueueCopyExternalImageToTexture(GWebGPU.Queue, Handle, Width, Height, bFlipY ? 1 : 0) != 0;
	});
	return bOk;
}
#else
bool WebGPUUploadExternalTexture2D(FRHITexture*, uint32, uint32, bool)
{
	return false;
}
#endif

FUnorderedAccessViewRHIRef FWebGPUDynamicRHI::RHICreateUnorderedAccessView(FRHICommandListBase& RHICmdList, FRHIViewableResource* Resource, FRHIViewDesc const& ViewDesc)
{
	NoteTypedViewFormat(Resource, ViewDesc);
	return new FRHIUnorderedAccessView(Resource, ViewDesc);
}
