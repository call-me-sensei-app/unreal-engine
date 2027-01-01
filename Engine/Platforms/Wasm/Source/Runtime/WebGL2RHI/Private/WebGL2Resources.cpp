// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// WebGL2 RHI resources: buffers (with 2D buffer-texture shadow for Buffer<T>), textures, samplers, shaders, uniform buffers, and viewport.

#include "WebGL2Private.h"
#include "Containers/ResourceArray.h"
#include "Math/Float16.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "RHIBufferInitializer.h"
#include "RHICommandList.h"
#include "RHICoreShader.h"
#include "RHICoreStats.h"
#include "RHITextureInitializer.h"
#include "RHITextureUtils.h"
#include "RHIUtilities.h"
#include "Serialization/MemoryReader.h"
#include "ShaderParameterStruct.h"

namespace
{
	struct FWebGL2BufferInitializer : public FRHIBufferInitializer
	{
		template <typename TFinalize>
		FWebGL2BufferInitializer(FRHICommandListBase& RHICmdList, FRHIBuffer* Buffer, void* Data, uint64 Size, TFinalize&& Finalize)
			: FRHIBufferInitializer(RHICmdList, Buffer, Data, Size, Forward<TFinalize>(Finalize))
		{
		}
	};

	struct FWebGL2TextureInitializer : public FRHITextureInitializer
	{
		template <typename TFinalize, typename TGetSubresource>
		FWebGL2TextureInitializer(FRHICommandListBase& RHICmdList, FRHITexture* Texture, void* Data, uint64 Size, TFinalize&& Finalize, TGetSubresource&& GetSubresource)
			: FRHITextureInitializer(RHICmdList, Texture, Data, Size, Forward<TFinalize>(Finalize), Forward<TGetSubresource>(GetSubresource))
		{
		}
	};

	uint64 WebGL2TextureSize(const FRHITextureDesc& Desc)
	{
		const uint64 FaceCount = Desc.IsTextureCube() ? 6 : 1;
		return UE::RHITextureUtils::CalculateTexturePlaneSize(Desc) * Desc.ArraySize * FaceCount;
	}

	GLenum WebGL2AddressMode(ESamplerAddressMode Mode)
	{
#if PLATFORM_WASM
		switch (Mode)
		{
		case AM_Clamp: return GL_CLAMP_TO_EDGE;
		case AM_Mirror: return GL_MIRRORED_REPEAT;
		case AM_Border: return GL_CLAMP_TO_EDGE;
		default: return GL_REPEAT;
		}
#else
		return 0;
#endif
	}
}

GLenum WebGL2TextureTarget(const FRHITextureDesc& Desc)
{
#if PLATFORM_WASM
	if (Desc.IsTexture3D()) return GL_TEXTURE_3D;
	if (Desc.IsTextureCube()) return GL_TEXTURE_CUBE_MAP;
	if (Desc.IsTextureArray()) return GL_TEXTURE_2D_ARRAY;
	return GL_TEXTURE_2D;
#else
	return 0;
#endif
}

// ----------------------------------------------------------------------------------------------------------------------
// Buffers & 2D buffer-texture emulation (Buffer<T> -> 1024-wide GL_TEXTURE_2D)

FWebGL2Buffer::~FWebGL2Buffer()
{
	if (StatsSize)
	{
		UE::RHICore::UpdateGlobalBufferStats(GetDesc(), StatsSize, false);
	}
#if PLATFORM_WASM
	if (!GIsRHIInitialized || GWebGL2Executor.IsStopped())
	{
		return;
	}
	const GLuint Buf = Buffer;
	TArray<GLuint, TInlineAllocator<2>> TexHandles;
	for (const FCachedBufferTexture& Entry : BufferTextures)
	{
		if (Entry.Texture)
		{
			TexHandles.Add(Entry.Texture);
		}
	}
	if (Buf || TexHandles.Num() > 0)
	{
		GWebGL2Executor.Enqueue([Buf, TexHandles = MoveTemp(TexHandles)]()
		{
			if (GWebGL2.Context <= 0) return;
			if (Buf) { glDeleteBuffers(1, &Buf); }
			for (GLuint Tex : TexHandles)
			{
				if (Tex) { glDeleteTextures(1, &Tex); }
			}
		});
	}
#endif
}

void FWebGL2Buffer::EnsureGLBuffer()
{
#if PLATFORM_WASM
	if (Buffer)
	{
		return;
	}
	const EBufferUsageFlags Usage = GetDesc().Usage;
	if (EnumHasAnyFlags(Usage, BUF_IndexBuffer)) { Target = GL_ELEMENT_ARRAY_BUFFER; }
	else if (EnumHasAnyFlags(Usage, BUF_UniformBuffer)) { Target = GL_UNIFORM_BUFFER; }
	else { Target = GL_ARRAY_BUFFER; }

	glGenBuffers(1, &Buffer);
	glBindBuffer(Target, Buffer);
	const GLenum Hint = EnumHasAnyFlags(Usage, BUF_Dynamic | BUF_Volatile) ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW;
	glBufferData(Target, GLsizeiptr(AllocatedSize), nullptr, Hint);
	glBindBuffer(Target, 0);
#endif
}

GLuint FWebGL2Buffer::EnsureBufferTexture(EPixelFormat ViewFormat, uint32 OffsetBytes, uint32 SizeBytes)
{
#if PLATFORM_WASM
	GLenum InternalFmt = GL_RGBA32F;
	GLenum UploadFmt = GL_RGBA;
	GLenum UploadType = GL_FLOAT;
	uint32 ElemBytes = 16;

	switch (ViewFormat)
	{
	case PF_A32B32G32R32F:
		InternalFmt = GL_RGBA32F; UploadFmt = GL_RGBA; UploadType = GL_FLOAT; ElemBytes = 16; break;
	case PF_R32_FLOAT:
		InternalFmt = GL_R32F; UploadFmt = GL_RED; UploadType = GL_FLOAT; ElemBytes = 4; break;
	case PF_G32R32F:
		InternalFmt = GL_RG32F; UploadFmt = GL_RG; UploadType = GL_FLOAT; ElemBytes = 8; break;
	case PF_R32_UINT:
		InternalFmt = GL_R32UI; UploadFmt = GL_RED_INTEGER; UploadType = GL_UNSIGNED_INT; ElemBytes = 4; break;
	case PF_R32_SINT:
		InternalFmt = GL_R32I; UploadFmt = GL_RED_INTEGER; UploadType = GL_INT; ElemBytes = 4; break;
	case PF_R32G32_UINT:
		InternalFmt = GL_RG32UI; UploadFmt = GL_RG_INTEGER; UploadType = GL_UNSIGNED_INT; ElemBytes = 8; break;
	case PF_R32G32B32A32_UINT:
		InternalFmt = GL_RGBA32UI; UploadFmt = GL_RGBA_INTEGER; UploadType = GL_UNSIGNED_INT; ElemBytes = 16; break;
	case PF_FloatRGBA:
		InternalFmt = GL_RGBA16F; UploadFmt = GL_RGBA; UploadType = GL_HALF_FLOAT; ElemBytes = 8; break;
	case PF_R16_UINT:
		InternalFmt = GL_R16UI; UploadFmt = GL_RED_INTEGER; UploadType = GL_UNSIGNED_SHORT; ElemBytes = 2; break;
	case PF_R8G8B8A8:
		InternalFmt = GL_RGBA8; UploadFmt = GL_RGBA; UploadType = GL_UNSIGNED_BYTE; ElemBytes = 4; break;
	default:
		// Default matches BoneMatrices (Buffer<float4>)
		InternalFmt = GL_RGBA32F; UploadFmt = GL_RGBA; UploadType = GL_FLOAT; ElemBytes = 16; break;
	}

	const uint32 Remaining = (uint64(OffsetBytes) < AllocatedSize) ? uint32(AllocatedSize - OffsetBytes) : 0u;
	const uint32 EffectiveSize = (SizeBytes > 0) ? FMath::Min(SizeBytes, Remaining) : Remaining;
	const uint32 NumElems = FMath::Max<uint32>(1u, EffectiveSize / ElemBytes);
	// Must match ShaderFormatWebGL2.cpp: ivec2((int(idx)) & 1023, (int(idx)) >> 10)
	const uint32 TexW = (NumElems <= 1024u) ? NumElems : 1024u;
	const uint32 MaxH = uint32(FMath::Max(1, GWebGL2.MaxTextureSize));
	const uint32 TexH = FMath::Min<uint32>((NumElems + 1023u) / 1024u, MaxH);

	FCachedBufferTexture* Slot = nullptr;
	for (FCachedBufferTexture& Entry : BufferTextures)
	{
		if (Entry.Format == ViewFormat && Entry.Offset == OffsetBytes && Entry.Size == EffectiveSize)
		{
			Slot = &Entry;
			break;
		}
	}
	if (Slot && Slot->Texture && Slot->Width == TexW && Slot->Height == TexH && Slot->Version == ShadowVersion)
	{
		return Slot->Texture;
	}
	if (!Slot)
	{
		// Bound cache growth per buffer (evict oldest entry if a buffer spawns many transient views)
		if (BufferTextures.Num() >= 8)
		{
			if (BufferTextures[0].Texture)
			{
				glDeleteTextures(1, &BufferTextures[0].Texture);
			}
			BufferTextures.RemoveAt(0);
		}
		Slot = &BufferTextures.AddDefaulted_GetRef();
		Slot->Format = ViewFormat;
		Slot->Offset = OffsetBytes;
		Slot->Size = EffectiveSize;
	}

	const uint32 PaddedBytes = TexW * TexH * ElemBytes;
	TArray<uint8> Upload;
	Upload.SetNumZeroed(int32(PaddedBytes));
	if (EffectiveSize > 0 && CpuShadow.Num() > int32(OffsetBytes))
	{
		const uint32 CopyBytes = FMath::Min<uint32>(FMath::Min(PaddedBytes, EffectiveSize), uint32(CpuShadow.Num()) - OffsetBytes);
		FMemory::Memcpy(Upload.GetData(), CpuShadow.GetData() + OffsetBytes, CopyBytes);
	}

	const bool bRealloc = (!Slot->Texture || Slot->Width != TexW || Slot->Height != TexH);
	if (!Slot->Texture)
	{
		glGenTextures(1, &Slot->Texture);
	}
	glBindTexture(GL_TEXTURE_2D, Slot->Texture);
	if (bRealloc)
	{
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		glTexImage2D(GL_TEXTURE_2D, 0, InternalFmt, GLsizei(TexW), GLsizei(TexH), 0, UploadFmt, UploadType, Upload.GetData());
		Slot->Width = TexW;
		Slot->Height = TexH;
	}
	else
	{
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(TexW), GLsizei(TexH), UploadFmt, UploadType, Upload.GetData());
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	Slot->Version = ShadowVersion;
	return Slot->Texture;
#else
	return 0;
#endif
}

FRHIBufferInitializer FWebGL2DynamicRHI::RHICreateBufferInitializer(FRHICommandListBase& RHICmdList, const FRHIBufferCreateDesc& CreateDesc)
{
	TRefCountPtr<FWebGL2Buffer> Buffer = new FWebGL2Buffer(CreateDesc);
	Buffer->AllocatedSize = FMath::Max<uint64>(Align(CreateDesc.Size, 16ull), 16ull);
	Buffer->StatsSize = Buffer->AllocatedSize;
	Buffer->bNeedsCpuShadow = EnumHasAnyFlags(CreateDesc.Usage, EBufferUsageFlags::ShaderResource | EBufferUsageFlags::ByteAddressBuffer | EBufferUsageFlags::StructuredBuffer);
	UE::RHICore::UpdateGlobalBufferStats(CreateDesc, Buffer->StatsSize, true);

	FWebGL2Buffer* Raw = Buffer.GetReference();
	GWebGL2Executor.Enqueue([Raw, Keep = Buffer]()
	{
		Raw->EnsureGLBuffer();
		if (Raw->bNeedsCpuShadow && Raw->CpuShadow.Num() < int32(Raw->AllocatedSize))
		{
			Raw->CpuShadow.SetNumZeroed(int32(Raw->AllocatedSize));
		}
	});

	auto UploadInitData = [](TRefCountPtr<FWebGL2Buffer> Target, TArray<uint8>&& Data)
	{
		GWebGL2Executor.Enqueue([Target, Data = MoveTemp(Data)]()
		{
#if PLATFORM_WASM
			Target->EnsureGLBuffer();
			glBindBuffer(Target->Target, Target->Buffer);
			if (Data.Num() > 0)
			{
				glBufferSubData(Target->Target, 0, GLsizeiptr(FMath::Min<uint64>(Data.Num(), Target->AllocatedSize)), Data.GetData());
			}
			glBindBuffer(Target->Target, 0);
			if (Target->bNeedsCpuShadow)
			{
				if (Target->CpuShadow.Num() < int32(Target->AllocatedSize))
				{
					Target->CpuShadow.SetNumZeroed(int32(Target->AllocatedSize));
				}
				if (Data.Num() > 0)
				{
					FMemory::Memcpy(Target->CpuShadow.GetData(), Data.GetData(), FMath::Min<int32>(Data.Num(), Target->CpuShadow.Num()));
				}
				Target->ShadowVersion++;
			}
#endif
		});
	};

	if (CreateDesc.InitAction == ERHIBufferInitAction::ResourceArray && CreateDesc.InitialData)
	{
		TArray<uint8> Data(static_cast<const uint8*>(CreateDesc.InitialData->GetResourceData()), CreateDesc.InitialData->GetResourceDataSize());
		CreateDesc.InitialData->Discard();
		UploadInitData(Buffer, MoveTemp(Data));
	}

	void* WritableData = nullptr;
	uint64 WritableSize = 0;
	if (CreateDesc.InitAction == ERHIBufferInitAction::Initializer)
	{
		Buffer->LockMemory.SetNumUninitialized(int32(CreateDesc.Size));
		WritableData = Buffer->LockMemory.GetData();
		WritableSize = CreateDesc.Size;
	}

	return FWebGL2BufferInitializer(RHICmdList, Buffer, WritableData, WritableSize,
		[Buffer, UploadInitData](FRHICommandListBase&) mutable
		{
			if (Buffer->LockMemory.Num() > 0)
			{
				TArray<uint8> Data = MoveTemp(Buffer->LockMemory);
				UploadInitData(Buffer, MoveTemp(Data));
			}
			return TRefCountPtr<FRHIBuffer>(MoveTemp(Buffer));
		});
}

void* FWebGL2DynamicRHI::LockBuffer_BottomOfPipe(FRHICommandListBase& RHICmdList, FRHIBuffer* BufferRHI, uint32 Offset, uint32 Size, EResourceLockMode LockMode)
{
	FWebGL2Buffer* Buffer = static_cast<FWebGL2Buffer*>(BufferRHI);
	Buffer->LockOffset = Offset;
	Buffer->LockSize = Size;
	Buffer->LockMode = LockMode;
	Buffer->LockMemory.SetNumZeroed(int32(Size));
	if (LockMode == RLM_ReadOnly)
	{
		GWebGL2Executor.EnqueueAndWait([Buffer, Offset, Size]()
		{
			if (Buffer->CpuShadow.Num() >= int32(Offset + Size))
			{
				FMemory::Memcpy(Buffer->LockMemory.GetData(), Buffer->CpuShadow.GetData() + Offset, Size);
			}
		});
	}
	return Buffer->LockMemory.GetData();
}

void FWebGL2DynamicRHI::UnlockBuffer_BottomOfPipe(FRHICommandListBase& RHICmdList, FRHIBuffer* BufferRHI)
{
	TRefCountPtr<FWebGL2Buffer> Buffer = static_cast<FWebGL2Buffer*>(BufferRHI);
	TArray<uint8> Data = MoveTemp(Buffer->LockMemory);
	const uint32 Offset = Buffer->LockOffset;
	const EResourceLockMode Mode = Buffer->LockMode;
	if (Mode == RLM_ReadOnly || Data.Num() == 0)
	{
		return;
	}
	GWebGL2Executor.Enqueue([Buffer, Offset, Data = MoveTemp(Data)]()
	{
#if PLATFORM_WASM
		Buffer->EnsureGLBuffer();
		glBindBuffer(Buffer->Target, Buffer->Buffer);
		if (Offset == 0 && uint64(Data.Num()) >= Buffer->GetDesc().Size)
		{
			// Orphan dynamic buffer on full overwrite to prevent GPU pipeline stalls
			const GLenum Hint = EnumHasAnyFlags(Buffer->GetDesc().Usage, BUF_Dynamic | BUF_Volatile) ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW;
			glBufferData(Buffer->Target, GLsizeiptr(Buffer->AllocatedSize), nullptr, Hint);
		}
		if (Offset < Buffer->AllocatedSize)
		{
			glBufferSubData(Buffer->Target, GLintptr(Offset), GLsizeiptr(FMath::Min<uint64>(Data.Num(), Buffer->AllocatedSize - Offset)), Data.GetData());
		}
		glBindBuffer(Buffer->Target, 0);
		if (Buffer->bNeedsCpuShadow)
		{
			if (Buffer->CpuShadow.Num() < int32(Buffer->AllocatedSize))
			{
				Buffer->CpuShadow.SetNumZeroed(int32(Buffer->AllocatedSize));
			}
			if (Offset < uint32(Buffer->CpuShadow.Num()))
			{
				const uint32 CopyBytes = FMath::Min<uint32>(uint32(Data.Num()), uint32(Buffer->CpuShadow.Num()) - Offset);
				FMemory::Memcpy(Buffer->CpuShadow.GetData() + Offset, Data.GetData(), CopyBytes);
			}
			Buffer->ShadowVersion++;
		}
#endif
	});
}

void FWebGL2DynamicRHI::RHIReplaceResources(FRHICommandListBase& RHICmdList, TArray<FRHIResourceReplaceInfo>&& ReplaceInfos)
{
	struct FHeldBufferReplace
	{
		TRefCountPtr<FWebGL2Buffer> Dst;
		TRefCountPtr<FWebGL2Buffer> Src;
	};
	TArray<FHeldBufferReplace> Held;
	Held.Reserve(ReplaceInfos.Num());
	for (const FRHIResourceReplaceInfo& Info : ReplaceInfos)
	{
		if (Info.GetType() == FRHIResourceReplaceInfo::EType::Buffer && Info.GetBuffer().Dst)
		{
			FWebGL2Buffer* Dst = static_cast<FWebGL2Buffer*>(Info.GetBuffer().Dst);
			FWebGL2Buffer* Src = static_cast<FWebGL2Buffer*>(Info.GetBuffer().Src);
			// Subtract Dst's old stats BEFORE replacing Desc, then transfer Src's ownership and stats
			if (Dst->StatsSize)
			{
				UE::RHICore::UpdateGlobalBufferStats(Dst->GetDesc(), Dst->StatsSize, false);
				Dst->StatsSize = 0;
			}
			if (Src)
			{
				Dst->TakeOwnershipFrom(*Src);
				Dst->StatsSize = Src->StatsSize;
				Src->StatsSize = 0; // Src's stats were already accounted on creation and now belong to Dst
			}
			else
			{
				Dst->ReleaseOwnershipOfDesc();
			}
			Held.Add({ Dst, Src });
		}
	}
	if (Held.Num() == 0)
	{
		return;
	}
	RHICmdList.EnqueueLambda(TEXT("WebGL2 ReplaceResources"), [Held = MoveTemp(Held)](FRHICommandListBase&) mutable
	{
		GWebGL2Executor.Enqueue([Held = MoveTemp(Held)]() mutable
		{
#if PLATFORM_WASM
			if (GWebGL2.Context <= 0) return;
			for (FHeldBufferReplace& Pair : Held)
			{
				FWebGL2Buffer* Dst = Pair.Dst.GetReference();
				FWebGL2Buffer* Src = Pair.Src.GetReference();
				if (Src)
				{
					Src->EnsureGLBuffer();
					Swap(Dst->Buffer, Src->Buffer);
					Swap(Dst->Target, Src->Target);
					Swap(Dst->AllocatedSize, Src->AllocatedSize);
					Swap(Dst->CpuShadow, Src->CpuShadow);
					Swap(Dst->bNeedsCpuShadow, Src->bNeedsCpuShadow);
					Swap(Dst->BufferTextures, Src->BufferTextures);
					Dst->ShadowVersion++;
					Src->ShadowVersion++;
				}
				else
				{
					// Stream-out null replacement: release underlying GL storage and CPU shadow
					if (Dst->Buffer)
					{
						glDeleteBuffers(1, &Dst->Buffer);
						Dst->Buffer = 0;
					}
					for (FWebGL2Buffer::FCachedBufferTexture& Entry : Dst->BufferTextures)
					{
						if (Entry.Texture)
						{
							glDeleteTextures(1, &Entry.Texture);
						}
					}
					Dst->BufferTextures.Reset();
					Dst->CpuShadow.Empty();
					Dst->AllocatedSize = 0;
					Dst->ShadowVersion++;
				}
			}
#endif
		});
	});
}

// ----------------------------------------------------------------------------------------------------------------------
// Textures

FWebGL2Texture::~FWebGL2Texture()
{
	if (StatsSize)
	{
		UE::RHICore::UpdateGlobalTextureStats(GetDesc(), StatsSize, false, false);
	}
#if PLATFORM_WASM
	if (!GIsRHIInitialized || GWebGL2Executor.IsStopped())
	{
		return;
	}
	const GLuint Handle = Texture;
	if (Handle)
	{
		GWebGL2Executor.Enqueue([Handle]()
		{
			if (GWebGL2.Context <= 0) return;
			WebGL2ForgetTextureInFboCache(Handle);
			glDeleteTextures(1, &Handle);
		});
	}
#endif
}

GLuint FWebGL2Texture::EnsureGLTexture()
{
#if PLATFORM_WASM
	if (bIsBackBuffer && Viewport)
	{
		Viewport->EnsureOffscreen();
		return Texture;
	}
	if (Texture)
	{
		return Texture;
	}
	const FRHITextureDesc& Desc = GetDesc();
	const FWebGL2FormatInfo& Fmt = WebGL2GetFormat(Desc.Format);
	const bool bSRGB = EnumHasAnyFlags(Desc.Flags, TexCreate_SRGB) && Fmt.SrgbInternalFormat != 0;
	InternalFormat = bSRGB ? Fmt.SrgbInternalFormat : Fmt.InternalFormat;
	if (InternalFormat == 0)
	{
		UE_LOG(LogWebGL2, Warning, TEXT("WebGL2: unsupported pixel format %s for texture %s, falling back to RGBA8"),
			GPixelFormats[Desc.Format].Name, *GetName().ToString());
		InternalFormat = GL_RGBA8;
	}
	Target = WebGL2TextureTarget(Desc);

	glGenTextures(1, &Texture);
	glBindTexture(Target, Texture);

	const GLsizei Mips = FMath::Max<GLsizei>(1, Desc.NumMips);
	const GLsizei W = FMath::Max<GLsizei>(1, Desc.Extent.X);
	const GLsizei H = FMath::Max<GLsizei>(1, Desc.Extent.Y);
	if (Target == GL_TEXTURE_3D)
	{
		glTexStorage3D(GL_TEXTURE_3D, Mips, InternalFormat, W, H, FMath::Max<GLsizei>(1, Desc.Depth));
	}
	else if (Target == GL_TEXTURE_2D_ARRAY)
	{
		glTexStorage3D(GL_TEXTURE_2D_ARRAY, Mips, InternalFormat, W, H, FMath::Max<GLsizei>(1, Desc.ArraySize));
	}
	else
	{
		// GL_TEXTURE_2D or GL_TEXTURE_CUBE_MAP
		glTexStorage2D(Target, Mips, InternalFormat, W, H);
	}
	glTexParameteri(Target, GL_TEXTURE_BASE_LEVEL, 0);
	glTexParameteri(Target, GL_TEXTURE_MAX_LEVEL, Mips - 1);
	glTexParameteri(Target, GL_TEXTURE_MIN_FILTER, (Fmt.bInteger || Fmt.bDepth) ? GL_NEAREST : (Mips > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR));
	glTexParameteri(Target, GL_TEXTURE_MAG_FILTER, (Fmt.bInteger || Fmt.bDepth) ? GL_NEAREST : GL_LINEAR);
	glTexParameteri(Target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(Target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(Target, 0);
	return Texture;
#else
	return 0;
#endif
}

void WebGL2UploadSubresource(FWebGL2Texture* Texture, uint32 MipIndex, uint32 ArraySlice, FIntVector Origin, FIntVector Size, const uint8* Data, uint32 RowPitch, uint32 NumRows)
{
#if PLATFORM_WASM
	if (!Texture || !Data || Size.X <= 0 || Size.Y <= 0 || Size.Z <= 0)
	{
		return;
	}
	Texture->EnsureGLTexture();
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const FPixelFormatInfo& PFInfo = GPixelFormats[Desc.Format];
	const FWebGL2FormatInfo& Fmt = WebGL2GetFormat(Desc.Format);
	if (Fmt.InternalFormat == 0 || Fmt.bDepth)
	{
		return;
	}

	glBindTexture(Texture->Target, Texture->Texture);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	const uint32 BlocksX = uint32(FMath::DivideAndRoundUp<int32>(Size.X, PFInfo.BlockSizeX));
	const uint32 BlocksY = uint32(FMath::DivideAndRoundUp<int32>(Size.Y, PFInfo.BlockSizeY));
	const uint32 TightRowBytes = BlocksX * PFInfo.BlockBytes;

	if (Fmt.bCompressed)
	{
		const uint32 SliceBytes = TightRowBytes * BlocksY;
		const uint32 NumSlices = uint32(Size.Z);
		const uint32 SrcSliceBytes = RowPitch * FMath::Max(NumRows, BlocksY);
		TArray<uint8> Scratch;
		const uint8* SrcPtr = Data;
		if (RowPitch != TightRowBytes || (NumSlices > 1 && SrcSliceBytes != SliceBytes))
		{
			Scratch.SetNumUninitialized(int32(SliceBytes * NumSlices));
			for (uint32 z = 0; z < NumSlices; ++z)
			{
				for (uint32 y = 0; y < BlocksY; ++y)
				{
					FMemory::Memcpy(
						Scratch.GetData() + z * SliceBytes + y * TightRowBytes,
						Data + z * SrcSliceBytes + y * RowPitch,
						TightRowBytes);
				}
			}
			SrcPtr = Scratch.GetData();
		}
		if (Texture->Target == GL_TEXTURE_CUBE_MAP)
		{
			glCompressedTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (ArraySlice % 6), GLint(MipIndex),
				Origin.X, Origin.Y, Size.X, Size.Y, Texture->InternalFormat, GLsizei(SliceBytes), SrcPtr);
		}
		else if (Texture->Target == GL_TEXTURE_2D_ARRAY)
		{
			glCompressedTexSubImage3D(GL_TEXTURE_2D_ARRAY, GLint(MipIndex),
				Origin.X, Origin.Y, GLint(ArraySlice), Size.X, Size.Y, 1, Texture->InternalFormat, GLsizei(SliceBytes), SrcPtr);
		}
		else if (Texture->Target == GL_TEXTURE_3D)
		{
			glCompressedTexSubImage3D(GL_TEXTURE_3D, GLint(MipIndex),
				Origin.X, Origin.Y, Origin.Z, Size.X, Size.Y, Size.Z, Texture->InternalFormat, GLsizei(SliceBytes * Size.Z), SrcPtr);
		}
		else
		{
			glCompressedTexSubImage2D(GL_TEXTURE_2D, GLint(MipIndex),
				Origin.X, Origin.Y, Size.X, Size.Y, Texture->InternalFormat, GLsizei(SliceBytes), SrcPtr);
		}
		glBindTexture(Texture->Target, 0);
		return;
	}

	// Uncompressed upload (with format conversion when needed: BGRA8->RGBA8, A8->RGBA8, unorm16/snorm16->float16)
	TArray<uint8> Converted;
	const uint8* UploadPtr = Data;
	const uint32 NumSlices = uint32(Size.Z);
	const uint32 SrcSliceBytes = RowPitch * NumRows;

	if (Fmt.bBGRA8Swizzle)
	{
		Converted.SetNumUninitialized(Size.X * Size.Y * Size.Z * 4);
		for (uint32 z = 0; z < NumSlices; ++z)
		{
			for (int32 y = 0; y < Size.Y; ++y)
			{
				const uint8* Src = Data + z * SrcSliceBytes + y * RowPitch;
				uint8* Dst = Converted.GetData() + (z * Size.Y + y) * Size.X * 4;
				for (int32 x = 0; x < Size.X; ++x)
				{
					Dst[x * 4 + 0] = Src[x * 4 + 2];
					Dst[x * 4 + 1] = Src[x * 4 + 1];
					Dst[x * 4 + 2] = Src[x * 4 + 0];
					Dst[x * 4 + 3] = Src[x * 4 + 3];
				}
			}
		}
		UploadPtr = Converted.GetData();
	}
	else if (Fmt.bA8Expand)
	{
		Converted.SetNumUninitialized(Size.X * Size.Y * Size.Z * 4);
		for (uint32 z = 0; z < NumSlices; ++z)
		{
			for (int32 y = 0; y < Size.Y; ++y)
			{
				const uint8* Src = Data + z * SrcSliceBytes + y * RowPitch;
				uint8* Dst = Converted.GetData() + (z * Size.Y + y) * Size.X * 4;
				for (int32 x = 0; x < Size.X; ++x)
				{
					Dst[x * 4 + 0] = 0;
					Dst[x * 4 + 1] = 0;
					Dst[x * 4 + 2] = 0;
					Dst[x * 4 + 3] = Src[x];
				}
			}
		}
		UploadPtr = Converted.GetData();
	}
	else if (Fmt.bUnorm16ToHalf || Fmt.bSnorm16ToHalf)
	{
		const int32 Comps = PFInfo.BlockBytes / 2;
		Converted.SetNumUninitialized(Size.X * Size.Y * Size.Z * PFInfo.BlockBytes);
		for (uint32 z = 0; z < NumSlices; ++z)
		{
			for (int32 y = 0; y < Size.Y; ++y)
			{
				const uint8* SrcRow = Data + z * SrcSliceBytes + y * RowPitch;
				FFloat16* DstRow = reinterpret_cast<FFloat16*>(Converted.GetData() + (z * Size.Y + y) * Size.X * PFInfo.BlockBytes);
				const int32 Count = Size.X * Comps;
				if (Fmt.bUnorm16ToHalf)
				{
					const uint16* S = reinterpret_cast<const uint16*>(SrcRow);
					for (int32 i = 0; i < Count; ++i) { DstRow[i] = FFloat16(float(S[i]) * (1.0f / 65535.0f)); }
				}
				else
				{
					const int16* S = reinterpret_cast<const int16*>(SrcRow);
					for (int32 i = 0; i < Count; ++i) { DstRow[i] = FFloat16(FMath::Clamp(float(S[i]) * (1.0f / 32767.0f), -1.0f, 1.0f)); }
				}
			}
		}
		UploadPtr = Converted.GetData();
	}
	else if (RowPitch != TightRowBytes)
	{
		Converted.SetNumUninitialized(int32(TightRowBytes * Size.Y * Size.Z));
		for (uint32 z = 0; z < NumSlices; ++z)
		{
			for (int32 y = 0; y < Size.Y; ++y)
			{
				FMemory::Memcpy(Converted.GetData() + (z * Size.Y + y) * TightRowBytes, Data + z * SrcSliceBytes + y * RowPitch, TightRowBytes);
			}
		}
		UploadPtr = Converted.GetData();
	}

	if (Texture->Target == GL_TEXTURE_CUBE_MAP)
	{
		glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (ArraySlice % 6), GLint(MipIndex),
			Origin.X, Origin.Y, Size.X, Size.Y, Fmt.UploadFormat, Fmt.UploadType, UploadPtr);
	}
	else if (Texture->Target == GL_TEXTURE_2D_ARRAY)
	{
		glTexSubImage3D(GL_TEXTURE_2D_ARRAY, GLint(MipIndex),
			Origin.X, Origin.Y, GLint(ArraySlice), Size.X, Size.Y, 1, Fmt.UploadFormat, Fmt.UploadType, UploadPtr);
	}
	else if (Texture->Target == GL_TEXTURE_3D)
	{
		glTexSubImage3D(GL_TEXTURE_3D, GLint(MipIndex),
			Origin.X, Origin.Y, Origin.Z, Size.X, Size.Y, Size.Z, Fmt.UploadFormat, Fmt.UploadType, UploadPtr);
	}
	else
	{
		glTexSubImage2D(GL_TEXTURE_2D, GLint(MipIndex),
			Origin.X, Origin.Y, Size.X, Size.Y, Fmt.UploadFormat, Fmt.UploadType, UploadPtr);
	}
	glBindTexture(Texture->Target, 0);
#endif
}

FRHITextureInitializer FWebGL2DynamicRHI::RHICreateTextureInitializer(FRHICommandListBase& RHICmdList, const FRHITextureCreateDesc& CreateDesc)
{
	TRefCountPtr<FWebGL2Texture> Texture = new FWebGL2Texture(CreateDesc);
	FWebGL2Texture* Raw = Texture.GetReference();
	Texture->StatsSize = WebGL2TextureSize(CreateDesc);
	UE::RHICore::UpdateGlobalTextureStats(CreateDesc, Texture->StatsSize, false, true);

	GWebGL2Executor.Enqueue([Raw, Keep = Texture]() { Raw->EnsureGLTexture(); });

	auto UploadAll = [](TRefCountPtr<FWebGL2Texture> Target, TArray<uint8>&& Data)
	{
		GWebGL2Executor.Enqueue([Target, Data = MoveTemp(Data)]()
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
						const int32 W = FMath::Max(Desc.Extent.X >> Mip, 1);
						const int32 H = FMath::Max(Desc.Extent.Y >> Mip, 1);
						const int32 D = Desc.IsTexture3D() ? FMath::Max(Desc.Depth >> Mip, 1) : 1;
						const uint32 Rows = uint32(FMath::DivideAndRoundUp<int32>(H, Info.BlockSizeY));
						WebGL2UploadSubresource(Target.GetReference(), uint32(Mip), uint32(Array * Faces + Face),
							FIntVector::ZeroValue, FIntVector(W, H, D), Data.GetData() + Offset, uint32(Stride), Rows);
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
		Staging->SetNumZeroed(int32(WebGL2TextureSize(CreateDesc)));
		WritableData = Staging->GetData();
		WritableSize = Staging->Num();
	}

	return FWebGL2TextureInitializer(RHICmdList, Texture, WritableData, WritableSize,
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

FTextureRHIRef FWebGL2DynamicRHI::RHIAsyncCreateTexture2D(uint32 SizeX, uint32 SizeY, uint8 Format, uint32 NumMips, ETextureCreateFlags Flags, ERHIAccess InResourceState, void** InitialMipData, uint32 NumInitialMips, const TCHAR* DebugName, FGraphEventRef& OutCompletionEvent)
{
	const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(DebugName, SizeX, SizeY, EPixelFormat(Format))
		.SetNumMips(uint8(NumMips))
		.SetFlags(Flags)
		.SetInitialState(InResourceState);
	TRefCountPtr<FWebGL2Texture> Texture = new FWebGL2Texture(Desc);
	Texture->StatsSize = WebGL2TextureSize(Desc);
	UE::RHICore::UpdateGlobalTextureStats(Desc, Texture->StatsSize, false, true);

	TArray<TArray<uint8>> Mips;
	const FPixelFormatInfo& Info = GPixelFormats[Format];
	for (uint32 Mip = 0; Mip < NumInitialMips; ++Mip)
	{
		const uint32 W = FMath::Max(SizeX >> Mip, 1u), H = FMath::Max(SizeY >> Mip, 1u);
		const uint64 Bytes = uint64(FMath::DivideAndRoundUp<uint32>(W, Info.BlockSizeX)) * FMath::DivideAndRoundUp<uint32>(H, Info.BlockSizeY) * Info.BlockBytes;
		Mips.Emplace(static_cast<const uint8*>(InitialMipData[Mip]), int32(Bytes));
	}
	GWebGL2Executor.Enqueue([Texture, Mips = MoveTemp(Mips), SizeX, SizeY, Format]()
	{
		Texture->EnsureGLTexture();
		const FPixelFormatInfo& PF = GPixelFormats[Format];
		for (int32 Mip = 0; Mip < Mips.Num(); ++Mip)
		{
			const int32 W = FMath::Max(int32(SizeX >> Mip), 1);
			const int32 H = FMath::Max(int32(SizeY >> Mip), 1);
			const uint32 RowPitch = uint32(FMath::DivideAndRoundUp<int32>(W, PF.BlockSizeX) * PF.BlockBytes);
			const uint32 Rows = uint32(FMath::DivideAndRoundUp<int32>(H, PF.BlockSizeY));
			WebGL2UploadSubresource(Texture.GetReference(), uint32(Mip), 0, FIntVector::ZeroValue, FIntVector(W, H, 1), Mips[Mip].GetData(), RowPitch, Rows);
		}
	});
	return TRefCountPtr<FRHITexture>(Texture.GetReference());
}

FRHICalcTextureSizeResult FWebGL2DynamicRHI::RHICalcTexturePlatformSize(FRHITextureDesc const& Desc, uint32 FirstMipIndex)
{
	FRHICalcTextureSizeResult Result;
	Result.Size = WebGL2TextureSize(Desc);
	Result.Align = 256;
	return Result;
}

void FWebGL2DynamicRHI::RHIGetTextureMemoryStats(FTextureMemoryStats& OutStats)
{
	OutStats.DedicatedVideoMemory = 512ull * 1024 * 1024;
	OutStats.DedicatedSystemMemory = 0;
	OutStats.SharedSystemMemory = 512ull * 1024 * 1024;
	OutStats.TotalGraphicsMemory = 512ull * 1024 * 1024;
	OutStats.StreamingMemorySize = 192ull * 1024 * 1024;
	OutStats.LargestContiguousAllocation = OutStats.StreamingMemorySize;
	OutStats.TexturePoolSize = OutStats.StreamingMemorySize;
}

uint32 FWebGL2DynamicRHI::RHIComputeMemorySize(FRHITexture* TextureRHI)
{
	return TextureRHI ? uint32(WebGL2TextureSize(TextureRHI->GetDesc())) : 0;
}

FShaderResourceViewRHIRef FWebGL2DynamicRHI::RHICreateShaderResourceView(FRHICommandListBase& RHICmdList, FRHIViewableResource* Resource, FRHIViewDesc const& ViewDesc)
{
	return new FWebGL2ShaderResourceView(Resource, ViewDesc);
}

FUnorderedAccessViewRHIRef FWebGL2DynamicRHI::RHICreateUnorderedAccessView(FRHICommandListBase& RHICmdList, FRHIViewableResource* Resource, FRHIViewDesc const& ViewDesc)
{
	return new FWebGL2UnorderedAccessView(Resource, ViewDesc);
}

FRHILockTextureResult FWebGL2DynamicRHI::RHILockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments)
{
	FWebGL2Texture* Texture = static_cast<FWebGL2Texture*>(Arguments.Texture->GetTextureBaseRHI());
	if (!Texture) return {};
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
	const int32 W = FMath::Max(Desc.Extent.X >> Arguments.MipIndex, 1);
	const int32 H = FMath::Max(Desc.Extent.Y >> Arguments.MipIndex, 1);
	const int32 D = Desc.IsTexture3D() ? FMath::Max(int32(Desc.Depth) >> Arguments.MipIndex, 1) : 1;
	const uint32 Stride = uint32(FMath::DivideAndRoundUp<int32>(W, Info.BlockSizeX) * Info.BlockBytes);
	const uint32 Rows = uint32(FMath::DivideAndRoundUp<int32>(H, Info.BlockSizeY));
	const uint32 Slice = Arguments.ArrayIndex * (Desc.IsTextureCube() ? 6 : 1) + uint32(Arguments.FaceIndex);
	FRHILockTextureResult Result{};
	FScopeLock Lock(&LocksSection);
	TArray<uint8>& Memory = TextureLocks.Add(MakeTuple(Arguments.Texture, Arguments.MipIndex, Slice));
	Memory.SetNumZeroed(int32(uint64(Stride) * Rows * uint64(D)));
	Result.Data = Memory.GetData();
	Result.Stride = Stride;
	Result.ByteCount = Memory.Num();
	return Result;
}

void FWebGL2DynamicRHI::RHIUnlockTexture(FRHICommandListImmediate& RHICmdList, const FRHILockTextureArgs& Arguments)
{
	TRefCountPtr<FWebGL2Texture> Texture = static_cast<FWebGL2Texture*>(Arguments.Texture->GetTextureBaseRHI());
	if (!Texture) return;
	const FRHITextureDesc& Desc = Texture->GetDesc();
	const FPixelFormatInfo& Info = GPixelFormats[Desc.Format];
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
	const int32 W = FMath::Max(Desc.Extent.X >> Arguments.MipIndex, 1);
	const int32 H = FMath::Max(Desc.Extent.Y >> Arguments.MipIndex, 1);
	const int32 D = Desc.IsTexture3D() ? FMath::Max(int32(Desc.Depth) >> Arguments.MipIndex, 1) : 1;
	const uint32 Stride = uint32(FMath::DivideAndRoundUp<int32>(W, Info.BlockSizeX) * Info.BlockBytes);
	const uint32 Rows = uint32(FMath::DivideAndRoundUp<int32>(H, Info.BlockSizeY));
	const uint32 MipIndex = Arguments.MipIndex;
	GWebGL2Executor.Enqueue([Texture, MipIndex, Slice, W, H, D, Stride, Rows, Memory = MoveTemp(Memory)]()
	{
		WebGL2UploadSubresource(Texture.GetReference(), MipIndex, Slice, FIntVector::ZeroValue, FIntVector(W, H, D), Memory.GetData(), Stride, Rows);
	});
}

void FWebGL2DynamicRHI::RHIUpdateTexture2D(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, uint32 MipIndex, const FUpdateTextureRegion2D& UpdateRegion, uint32 SourcePitch, const uint8* SourceData)
{
	if (!TextureRHI || !SourceData || UpdateRegion.Width == 0 || UpdateRegion.Height == 0)
	{
		return;
	}
	TRefCountPtr<FWebGL2Texture> Texture = static_cast<FWebGL2Texture*>(TextureRHI->GetTextureBaseRHI());
	if (!Texture) return;
	const FPixelFormatInfo& Info = GPixelFormats[Texture->GetDesc().Format];
	const uint32 BlocksX = uint32(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Width, Info.BlockSizeX));
	const uint32 Rows = uint32(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Height, Info.BlockSizeY));
	const uint32 TightRowBytes = BlocksX * Info.BlockBytes;
	if (TightRowBytes == 0 || Rows == 0)
	{
		return;
	}
	const uint32 EffectivePitch = (SourcePitch >= TightRowBytes) ? SourcePitch : TightRowBytes;
	// Copy row-by-row using TightRowBytes so the final row never reads beyond caller's allocation
	TArray<uint8> Data;
	Data.SetNumUninitialized(int32(uint64(TightRowBytes) * Rows));
	for (uint32 y = 0; y < Rows; ++y)
	{
		FMemory::Memcpy(Data.GetData() + uint64(y) * TightRowBytes, SourceData + uint64(y) * EffectivePitch, TightRowBytes);
	}
	const FIntVector Origin(int32(UpdateRegion.DestX), int32(UpdateRegion.DestY), 0);
	const FIntVector Size(int32(UpdateRegion.Width), int32(UpdateRegion.Height), 1);
	GWebGL2Executor.Enqueue([Texture, MipIndex, Origin, Size, TightRowBytes, Rows, Data = MoveTemp(Data)]()
	{
		WebGL2UploadSubresource(Texture.GetReference(), MipIndex, 0, Origin, Size, Data.GetData(), TightRowBytes, Rows);
	});
}

void FWebGL2DynamicRHI::RHIUpdateTexture3D(FRHICommandListBase& RHICmdList, FRHITexture* TextureRHI, uint32 MipIndex, const FUpdateTextureRegion3D& UpdateRegion, uint32 SourceRowPitch, uint32 SourceDepthPitch, const uint8* SourceData)
{
	if (!TextureRHI || !SourceData || UpdateRegion.Width == 0 || UpdateRegion.Height == 0 || UpdateRegion.Depth == 0)
	{
		return;
	}
	TRefCountPtr<FWebGL2Texture> Texture = static_cast<FWebGL2Texture*>(TextureRHI->GetTextureBaseRHI());
	if (!Texture) return;
	const FPixelFormatInfo& Info = GPixelFormats[Texture->GetDesc().Format];
	const uint32 BlocksX = uint32(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Width, Info.BlockSizeX));
	const uint32 Rows = uint32(FMath::DivideAndRoundUp<uint32>(UpdateRegion.Height, Info.BlockSizeY));
	const uint32 TightRowBytes = BlocksX * Info.BlockBytes;
	if (TightRowBytes == 0 || Rows == 0)
	{
		return;
	}
	const uint32 EffectiveRowPitch = (SourceRowPitch >= TightRowBytes) ? SourceRowPitch : TightRowBytes;
	const uint32 TightSliceBytes = TightRowBytes * Rows;
	const uint32 EffectiveDepthPitch = (SourceDepthPitch >= EffectiveRowPitch * Rows) ? SourceDepthPitch : (EffectiveRowPitch * Rows);
	// Copy slice-by-slice and row-by-row tightly (no over-read on final row/slice, honors SourceDepthPitch)
	TArray<uint8> Data;
	Data.SetNumUninitialized(int32(uint64(TightSliceBytes) * UpdateRegion.Depth));
	for (uint32 z = 0; z < UpdateRegion.Depth; ++z)
	{
		const uint8* SrcSlice = SourceData + uint64(z) * EffectiveDepthPitch;
		uint8* DstSlice = Data.GetData() + uint64(z) * TightSliceBytes;
		for (uint32 y = 0; y < Rows; ++y)
		{
			FMemory::Memcpy(DstSlice + uint64(y) * TightRowBytes, SrcSlice + uint64(y) * EffectiveRowPitch, TightRowBytes);
		}
	}
	const FIntVector Origin(int32(UpdateRegion.DestX), int32(UpdateRegion.DestY), int32(UpdateRegion.DestZ));
	const FIntVector Size(int32(UpdateRegion.Width), int32(UpdateRegion.Height), int32(UpdateRegion.Depth));
	GWebGL2Executor.Enqueue([Texture, MipIndex, Origin, Size, TightRowBytes, Rows, Data = MoveTemp(Data)]()
	{
		WebGL2UploadSubresource(Texture.GetReference(), MipIndex, 0, Origin, Size, Data.GetData(), TightRowBytes, Rows);
	});
}

void FWebGL2DynamicRHI::RHIReadSurfaceData(FRHITexture* TextureRHI, FIntRect Rect, TArray<FColor>& OutData, FReadSurfaceDataFlags InFlags)
{
	const int32 W = Rect.Width(), H = Rect.Height();
	OutData.SetNumZeroed(FMath::Max(0, W * H));
#if PLATFORM_WASM
	if (!TextureRHI || W <= 0 || H <= 0 || !GIsRHIInitialized || GWebGL2Executor.IsStopped()) return;
	TRefCountPtr<FWebGL2Texture> Tex = static_cast<FWebGL2Texture*>(TextureRHI->GetTextureBaseRHI());
	if (!Tex) return;
	const FRHITextureDesc& Desc = Tex->GetDesc();
	const FWebGL2FormatInfo& Fmt = WebGL2GetFormat(Desc.Format);
	if (!Desc.IsTexture2D() || Fmt.bCompressed || Fmt.bInteger || Fmt.bDepth || (Desc.Format != PF_R8G8B8A8 && Desc.Format != PF_B8G8R8A8))
	{
		return;
	}
	TArray<uint8> Pixels;
	Pixels.SetNumZeroed(W * H * 4);
	GWebGL2Executor.EnqueueAndWait([Tex, Rect, W, H, &Pixels]()
	{
		if (GWebGL2.Context <= 0) return;
		GLuint Fbo = 0;
		glGenFramebuffers(1, &Fbo);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, Fbo);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, Tex->EnsureGLTexture(), 0);
		if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
		{
			glReadPixels(Rect.Min.X, Rect.Min.Y, W, H, GL_RGBA, GL_UNSIGNED_BYTE, Pixels.GetData());
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &Fbo);
		WebGL2RestoreActiveFbo();
	});
	for (int32 i = 0; i < W * H; ++i)
	{
		OutData[i] = FColor(Pixels[i * 4 + 0], Pixels[i * 4 + 1], Pixels[i * 4 + 2], Pixels[i * 4 + 3]);
	}
#endif
}

FTextureReferenceRHIRef FWebGL2DynamicRHI::RHICreateTextureReference(FRHICommandListBase& RHICmdList, FRHITexture* InReferencedTexture)
{
	return new FWebGL2TextureReference(InReferencedTexture ? InReferencedTexture : FRHITextureReference::GetDefaultTexture());
}

void FWebGL2DynamicRHI::RHIUpdateTextureReference(FRHICommandListBase& RHICmdList, FRHITextureReference* TextureRef, FRHITexture* NewTexture)
{
	RHICmdList.EnqueueLambda(TEXT("WebGL2 UpdateTextureReference"),
		[Ref = TRefCountPtr<FWebGL2TextureReference>(static_cast<FWebGL2TextureReference*>(TextureRef)),
		 New = TRefCountPtr<FRHITexture>(NewTexture)](FRHICommandListBase&) mutable
	{
		if (!New.IsValid())
		{
			New = FRHITextureReference::GetDefaultTexture();
		}
		Ref->SetEngineTexture(New.GetReference());
		GWebGL2Executor.Enqueue([Ref = MoveTemp(Ref), New = MoveTemp(New)]() mutable
		{
			Ref->ExecutorTexture = MoveTemp(New);
		});
	});
	RHICmdList.RHIThreadFence(true);
}

// ----------------------------------------------------------------------------------------------------------------------
// Samplers & pipeline states

FWebGL2SamplerState::~FWebGL2SamplerState()
{
#if PLATFORM_WASM
	if (!GIsRHIInitialized || GWebGL2Executor.IsStopped())
	{
		return;
	}
	const GLuint S0 = Sampler, S1 = NonFilteringSampler, S2 = ComparisonSampler;
	if (S0 || S1 || S2)
	{
		GWebGL2Executor.Enqueue([S0, S1, S2]()
		{
			if (GWebGL2.Context <= 0) return;
			if (S0) glDeleteSamplers(1, &S0);
			if (S1) glDeleteSamplers(1, &S1);
			if (S2) glDeleteSamplers(1, &S2);
		});
	}
#endif
}

GLuint FWebGL2SamplerState::GetSampler(bool bFiltering, bool bShadowCompare)
{
#if PLATFORM_WASM
	GLuint& Slot = bShadowCompare ? ComparisonSampler : (bFiltering ? Sampler : NonFilteringSampler);
	if (Slot)
	{
		return Slot;
	}
	glGenSamplers(1, &Slot);
	glSamplerParameteri(Slot, GL_TEXTURE_WRAP_S, WebGL2AddressMode(Initializer.AddressU));
	glSamplerParameteri(Slot, GL_TEXTURE_WRAP_T, WebGL2AddressMode(Initializer.AddressV));
	glSamplerParameteri(Slot, GL_TEXTURE_WRAP_R, WebGL2AddressMode(Initializer.AddressW));

	const bool bLinear = bFiltering && (Initializer.Filter != SF_Point);
	const bool bAniso = (Initializer.Filter == SF_AnisotropicLinear || Initializer.Filter == SF_AnisotropicPoint);
	const bool bMipLinear = bFiltering && (Initializer.Filter == SF_Trilinear || bAniso);

	if (bShadowCompare)
	{
		glSamplerParameteri(Slot, GL_TEXTURE_MAG_FILTER, bLinear ? GL_LINEAR : GL_NEAREST);
		glSamplerParameteri(Slot, GL_TEXTURE_MIN_FILTER, bLinear ? GL_LINEAR : GL_NEAREST);
		glSamplerParameteri(Slot, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		glSamplerParameteri(Slot, GL_TEXTURE_COMPARE_FUNC, Initializer.SamplerComparisonFunction == SCF_Less ? GL_LESS : GL_LEQUAL);
	}
	else
	{
		glSamplerParameteri(Slot, GL_TEXTURE_MAG_FILTER, bLinear ? GL_LINEAR : GL_NEAREST);
		glSamplerParameteri(Slot, GL_TEXTURE_MIN_FILTER,
			bLinear ? (bMipLinear ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST)
			        : GL_NEAREST_MIPMAP_NEAREST);
		// OpenGL ES 3.0 requires GL_TEXTURE_COMPARE_MODE == GL_NONE for non-shadow samplers.
		glSamplerParameteri(Slot, GL_TEXTURE_COMPARE_MODE, GL_NONE);
		if (bLinear && bMipLinear && bAniso && GWebGL2.bAniso)
		{
			const float Aniso = FMath::Clamp(float(ComputeAnisotropyRT(Initializer.MaxAnisotropy)), 1.0f, GWebGL2.MaxAniso);
			glSamplerParameterf(Slot, GL_TEXTURE_MAX_ANISOTROPY_EXT, Aniso);
		}
	}
	const float MinLod = FMath::Max(Initializer.MinMipLevel, 0.0f);
	const float MaxLod = FMath::Max(MinLod, FMath::Min(Initializer.MaxMipLevel, 32.0f));
	glSamplerParameterf(Slot, GL_TEXTURE_MIN_LOD, MinLod);
	glSamplerParameterf(Slot, GL_TEXTURE_MAX_LOD, MaxLod);
	return Slot;
#else
	return 0;
#endif
}

FSamplerStateRHIRef FWebGL2DynamicRHI::RHICreateSamplerState(const FSamplerStateInitializerRHI& Initializer)
{
	FWebGL2SamplerState* S = new FWebGL2SamplerState();
	S->Initializer = Initializer;
	return S;
}

FRasterizerStateRHIRef FWebGL2DynamicRHI::RHICreateRasterizerState(const FRasterizerStateInitializerRHI& Initializer)
{
	FWebGL2RasterizerState* S = new FWebGL2RasterizerState();
	S->Initializer = Initializer;
	return S;
}

FDepthStencilStateRHIRef FWebGL2DynamicRHI::RHICreateDepthStencilState(const FDepthStencilStateInitializerRHI& Initializer)
{
	FWebGL2DepthStencilState* S = new FWebGL2DepthStencilState();
	S->Initializer = Initializer;
	return S;
}

FBlendStateRHIRef FWebGL2DynamicRHI::RHICreateBlendState(const FBlendStateInitializerRHI& Initializer)
{
	FWebGL2BlendState* S = new FWebGL2BlendState();
	S->Initializer = Initializer;
	return S;
}

FVertexDeclarationRHIRef FWebGL2DynamicRHI::RHICreateVertexDeclaration(const FVertexDeclarationElementList& Elements)
{
	FWebGL2VertexDeclaration* D = new FWebGL2VertexDeclaration();
	D->Elements = Elements;
	return D;
}

FGraphicsPipelineStateRHIRef FWebGL2DynamicRHI::RHICreateGraphicsPipelineState(const FGraphicsPipelineStateInitializer& Initializer)
{
	FWebGL2GraphicsPipelineState* PSO = new FWebGL2GraphicsPipelineState();
	PSO->VertexShader = static_cast<FWebGL2VertexShader*>(Initializer.BoundShaderState.VertexShaderRHI);
	PSO->PixelShader = static_cast<FWebGL2PixelShader*>(Initializer.BoundShaderState.PixelShaderRHI);
	PSO->VertexDeclaration = static_cast<FWebGL2VertexDeclaration*>(Initializer.BoundShaderState.VertexDeclarationRHI);
	PSO->BlendState = static_cast<FWebGL2BlendState*>(Initializer.BlendState);
	PSO->RasterizerState = static_cast<FWebGL2RasterizerState*>(Initializer.RasterizerState);
	PSO->DepthStencilState = static_cast<FWebGL2DepthStencilState*>(Initializer.DepthStencilState);
	PSO->PrimitiveType = Initializer.PrimitiveType;
	return PSO;
}

// ----------------------------------------------------------------------------------------------------------------------
// Shaders

bool FWebGL2ShaderData::InitFromCode(TConstArrayView<uint8> CodeBytes, const TCHAR* StageName)
{
	FWebGL2ShaderCodeView View;
	if (!View.Parse(CodeBytes))
	{
		UE_LOG(LogWebGL2, Error, TEXT("WebGL2: invalid %s shader container (%d bytes)"), StageName, CodeBytes.Num());
		bCompileFailed = true;
		return false;
	}
	Stage = View.Header->Stage;
	bIsStub = View.Header->bIsStub != 0;
	Bindings.Append(View.Bindings.GetData(), View.Bindings.Num());
	VertexInputs.Append(View.VertexInputs.GetData(), View.VertexInputs.Num());
	NamesBlob.Append(View.Names.GetData(), View.Names.Len());
	SourceCode = FAnsiString::ConstructFromPtrSize(View.Code.GetData(), View.Code.Len());

	FMemory::Memzero(InputComponentType, sizeof(InputComponentType));
	for (const FWebGL2VertexInput& In : VertexInputs)
	{
		if (In.Location < UE_ARRAY_COUNT(InputComponentType))
		{
			InputComponentType[In.Location] = In.ComponentType;
		}
	}

	if (RHIShader && View.ResourceTable.Num() > 0)
	{
		FMemoryReaderView Ar(View.ResourceTable);
		RHIShader->SerializeShaderResourceTable(Ar);
		UE::RHICore::InitStaticUniformBufferSlots(RHIShader);
	}
	return true;
}

GLuint FWebGL2ShaderData::EnsureCompiled()
{
#if PLATFORM_WASM
	if (bCompiled)
	{
		return GLShader;
	}
	bCompiled = true;
	const GLenum Type = (Stage == EWebGL2ShaderStage::Pixel) ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER;
	GLShader = glCreateShader(Type);
	// Polyfill ES 3.10 bitfieldReverse() for WebGL2 / ESSL 300 (used by UE CubeMapFilter Hammersley sequence)
	FAnsiString PatchedSource;
	const char* Src = *SourceCode;
	GLint Len = GLint(SourceCode.Len());
	if (FCStringAnsi::Strstr(Src, "bitfieldReverse(") != nullptr && FCStringAnsi::Strstr(Src, "uint bitfieldReverse(") == nullptr)
	{
		static const char* Polyfill =
			"\nuint bitfieldReverse(uint x) {\n"
			"  x = ((x & 0x55555555u) << 1u) | ((x & 0xAAAAAAAAu) >> 1u);\n"
			"  x = ((x & 0x33333333u) << 2u) | ((x & 0xCCCCCCCCu) >> 2u);\n"
			"  x = ((x & 0x0F0F0F0Fu) << 4u) | ((x & 0xF0F0F0F0u) >> 4u);\n"
			"  x = ((x & 0x00FF00FFu) << 8u) | ((x & 0xFF00FF00u) >> 8u);\n"
			"  return (x << 16u) | (x >> 16u);\n"
			"}\n"
			"int bitfieldReverse(int x) { return int(bitfieldReverse(uint(x))); }\n";
		const char* Anchor = FCStringAnsi::Strstr(Src, "precision highp int;\n");
		int32 InsertAt = Anchor ? int32((Anchor - Src) + 21) : 16;
		if (!Anchor)
		{
			const char* VerEnd = FCStringAnsi::Strchr(Src, '\n');
			InsertAt = VerEnd ? int32((VerEnd - Src) + 1) : 0;
		}
		PatchedSource.Reserve(SourceCode.Len() + 400);
		PatchedSource.AppendChars(Src, InsertAt);
		PatchedSource.Append(Polyfill);
		PatchedSource.AppendChars(Src + InsertAt, SourceCode.Len() - InsertAt);
		Src = *PatchedSource;
		Len = GLint(PatchedSource.Len());
	}
	glShaderSource(GLShader, 1, &Src, &Len);
	glCompileShader(GLShader);
	GLint Ok = GL_FALSE;
	glGetShaderiv(GLShader, GL_COMPILE_STATUS, &Ok);
	if (!Ok)
	{
		GLint LogLen = 0;
		glGetShaderiv(GLShader, GL_INFO_LOG_LENGTH, &LogLen);
		TArray<char> Log;
		Log.SetNumZeroed(FMath::Max(LogLen + 1, 256));
		glGetShaderInfoLog(GLShader, Log.Num(), nullptr, Log.GetData());
		const int32 ErrNum = GWebGL2ErrorCount.fetch_add(1) + 1;
		if (ErrNum <= 24)
		{
			WebGL2PrintErrorLine(FString::Printf(TEXT("WebGL2 %s shader compile failed (#%d): %s\n--- Source head ---\n%.*hs"),
				Stage == EWebGL2ShaderStage::Pixel ? TEXT("FS") : TEXT("VS"),
				ErrNum, UTF8_TO_TCHAR(Log.GetData()), FMath::Min(SourceCode.Len(), 600), *SourceCode));
		}
		glDeleteShader(GLShader);
		GLShader = 0;
		bCompileFailed = true;
	}
	// Release GLSL source text immediately after compilation to save Wasm linear memory.
	SourceCode.Empty();
	return GLShader;
#else
	return 0;
#endif
}

static std::atomic<uint64> GNextWebGL2ShaderId{ 0 };

void FWebGL2ShaderData::ReleaseGL()
{
#if PLATFORM_WASM
	const uint64 Id = ShaderId;
	const GLuint Handle = GLShader;
	GLShader = 0;
	if (GIsRHIInitialized && !GWebGL2Executor.IsStopped() && (Id != 0 || Handle != 0))
	{
		GWebGL2Executor.Enqueue([Id, Handle]()
		{
			if (GWebGL2.Context <= 0) return;
			if (Id != 0)
			{
				WebGL2ForgetShaderInProgramCache(Id);
			}
			if (Handle != 0)
			{
				glDeleteShader(Handle);
			}
		});
	}
#endif
}

template <typename TShader>
static TShader* CreateWebGL2Shader(const FRHICreateShaderDesc& Desc, const TCHAR* StageName)
{
	TShader* Shader = new TShader();
	Shader->ShaderId = GNextWebGL2ShaderId.fetch_add(1, std::memory_order_relaxed) + 1;
	TConstArrayView<uint8> Code = Desc.Code;
	FShaderCodeReader Reader(Code);
	const int32 ActualSize = Reader.GetActualShaderCodeSize();
	Shader->RHIShader = Shader;
	Shader->InitFromCode(TConstArrayView<uint8>(Code.GetData(), ActualSize > 0 ? ActualSize : Code.Num()), StageName);
	return Shader;
}

FVertexShaderRHIRef FWebGL2DynamicRHI::RHICreateVertexShader(const FRHICreateShaderDesc& Desc)
{
	return CreateWebGL2Shader<FWebGL2VertexShader>(Desc, TEXT("vertex"));
}

FPixelShaderRHIRef FWebGL2DynamicRHI::RHICreatePixelShader(const FRHICreateShaderDesc& Desc)
{
	return CreateWebGL2Shader<FWebGL2PixelShader>(Desc, TEXT("pixel"));
}

// ----------------------------------------------------------------------------------------------------------------------
// Uniform buffers

FWebGL2UniformBuffer::~FWebGL2UniformBuffer()
{
#if PLATFORM_WASM
	const GLuint Handle = Ubo;
	if (Handle && GIsRHIInitialized && !GWebGL2Executor.IsStopped())
	{
		GWebGL2Executor.Enqueue([Handle]()
		{
			if (GWebGL2.Context > 0)
			{
				glDeleteBuffers(1, &Handle);
			}
		});
	}
#endif
}

void FWebGL2UniformBuffer::Fill(const void* Contents, FRHICommandListBase* RHICmdList, bool bInitialCreate)
{
	const FRHIUniformBufferLayout& UBLayout = GetLayout();
	Size = Align(UBLayout.ConstantBufferSize, 16u);
	const int32 NumResources = UBLayout.Resources.Num();
	TArray<TRefCountPtr<FRHIResource>> Table;
	Table.SetNum(NumResources);
	for (int32 i = 0; i < NumResources; ++i)
	{
		Table[i] = Contents ? GetShaderParameterResourceRHI(Contents, UBLayout.Resources[i].MemberOffset, UBLayout.Resources[i].MemberType) : nullptr;
	}
	// Populate base FRHIUniformBuffer::ResourceTable immediately for RenderThread callers (e.g. GetMeshDrawCommandOverrideArgs)
	FRHIUniformBuffer::ResourceTable = Table;

	TArray<uint8> Data;
	if (UBLayout.ConstantBufferSize > 0 && Contents)
	{
		Data.SetNumZeroed(int32(Size));
		FMemory::Memcpy(Data.GetData(), Contents, UBLayout.ConstantBufferSize);
	}
	const bool bHasData = (Data.Num() > 0);

	if (bInitialCreate)
	{
		// Safe before UB is visible to any draw: publish initial resource table and constant upload atomically
		ExecutorResourceTable = Table;
	}

	auto PublishOnExecutor = [Keep = TRefCountPtr<FWebGL2UniformBuffer>(this), Table = MoveTemp(Table), Data = MoveTemp(Data), bInitialCreate]() mutable
	{
		if (!bInitialCreate)
		{
			Keep->ExecutorResourceTable = MoveTemp(Table);
		}
#if PLATFORM_WASM
		if (GWebGL2.Context <= 0 || Data.Num() == 0)
		{
			return;
		}
		if (!Keep->Ubo)
		{
			glGenBuffers(1, &Keep->Ubo);
		}
		const uint32 TargetSize = FMath::Max<uint32>(uint32(Data.Num()), Keep->AllocatedSize);
		glBindBuffer(GL_UNIFORM_BUFFER, Keep->Ubo);
		if (Keep->AllocatedSize != TargetSize)
		{
			if (TargetSize > uint32(Data.Num()))
			{
				TArray<uint8> Padded;
				Padded.SetNumZeroed(int32(TargetSize));
				FMemory::Memcpy(Padded.GetData(), Data.GetData(), Data.Num());
				glBufferData(GL_UNIFORM_BUFFER, GLsizeiptr(TargetSize), Padded.GetData(), GL_DYNAMIC_DRAW);
			}
			else
			{
				glBufferData(GL_UNIFORM_BUFFER, GLsizeiptr(TargetSize), Data.GetData(), GL_DYNAMIC_DRAW);
			}
			Keep->AllocatedSize = TargetSize;
		}
		else
		{
			glBufferSubData(GL_UNIFORM_BUFFER, 0, GLsizeiptr(Data.Num()), Data.GetData());
		}
		glBindBuffer(GL_UNIFORM_BUFFER, 0);
#endif
	};

	if (RHICmdList)
	{
		// Preserve ordering relative to recorded draws on the command list
		RHICmdList->EnqueueLambda(TEXT("WebGL2 UpdateUniformBuffer"), [PublishOnExecutor = MoveTemp(PublishOnExecutor)](FRHICommandListBase&) mutable
		{
			GWebGL2Executor.Enqueue(MoveTemp(PublishOnExecutor));
		});
	}
	else if (!bInitialCreate || bHasData)
	{
		GWebGL2Executor.Enqueue(MoveTemp(PublishOnExecutor));
	}
}

FUniformBufferRHIRef FWebGL2DynamicRHI::RHICreateUniformBuffer(const void* Contents, const FRHIUniformBufferLayout* Layout, EUniformBufferUsage Usage, EUniformBufferValidation Validation)
{
	// Hold an owning TRefCountPtr BEFORE Fill() so inline/fast executor completion can never drop refcount 1 -> 0
	TRefCountPtr<FWebGL2UniformBuffer> UB = new FWebGL2UniformBuffer(Layout);
	UB->Fill(Contents, nullptr, true);
	return FUniformBufferRHIRef(MoveTemp(UB));
}

void FWebGL2DynamicRHI::RHIUpdateUniformBuffer(FRHICommandListBase& RHICmdList, FRHIUniformBuffer* UniformBufferRHI, const void* Contents)
{
	if (UniformBufferRHI)
	{
		static_cast<FWebGL2UniformBuffer*>(UniformBufferRHI)->Fill(Contents, &RHICmdList, false);
	}
}

// ----------------------------------------------------------------------------------------------------------------------
// Viewport & offscreen backbuffer present (Y-flipped to HTML5 <canvas>)

FWebGL2Viewport::~FWebGL2Viewport()
{
	if (BackBuffer)
	{
		BackBuffer->Viewport = nullptr;
	}
	if (GIsRHIInitialized && !GWebGL2Executor.IsStopped())
	{
		GWebGL2Executor.EnqueueAndWait([]() {});
	}
#if PLATFORM_WASM
	const GLuint Fbo = OffscreenFbo;
	if (Fbo && GIsRHIInitialized && !GWebGL2Executor.IsStopped())
	{
		GWebGL2Executor.Enqueue([Fbo]()
		{
			if (GWebGL2.Context > 0)
			{
				glDeleteFramebuffers(1, &Fbo);
			}
		});
	}
#endif
}

void FWebGL2Viewport::EnsureOffscreen()
{
#if PLATFORM_WASM
	if (GWebGL2.Context <= 0 || !BackBuffer)
	{
		return;
	}
	if (!BackBuffer->Texture)
	{
		BackBuffer->Target = GL_TEXTURE_2D;
		BackBuffer->InternalFormat = GL_RGBA8;
		glGenTextures(1, &BackBuffer->Texture);
		glBindTexture(GL_TEXTURE_2D, BackBuffer->Texture);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, GLsizei(SizeX), GLsizei(SizeY));
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_2D, 0);
	}
	if (!OffscreenFbo)
	{
		glGenFramebuffers(1, &OffscreenFbo);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, OffscreenFbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, BackBuffer->Texture, 0);
	WebGL2RestoreActiveFbo();
#endif
}

#if PLATFORM_WASM
extern const ANSICHAR* WebGL2GetCanvasSelector();

EM_JS(int, WebGL2JsTexSubImage2DDom, (int TexId, int FlipY, int ExpectW, int ExpectH), {
	var src = globalThis['__ue59TexSource'];
	if (!src) return 0;
	var tex = GL.textures[TexId];
	if (!tex) { globalThis['__ue59TexSource'] = null; return 0; }
	try {
		GLctx.bindTexture(0x0DE1 /* GL_TEXTURE_2D */, tex);
		GLctx.pixelStorei(0x0CF5 /* GL_UNPACK_ALIGNMENT */, 1);
		if (FlipY) GLctx.pixelStorei(0x9240 /* UNPACK_FLIP_Y_WEBGL */, 1);
		var sw = src.videoWidth || src.naturalWidth || src.width || 0;
		var sh = src.videoHeight || src.naturalHeight || src.height || 0;
		var uploadSrc = src;
		if (sw !== ExpectW || sh !== ExpectH) {
			var cv = globalThis['__ue59UploadCanvas'];
			if (!cv) { cv = document.createElement('canvas'); globalThis['__ue59UploadCanvas'] = cv; }
			if (cv.width !== ExpectW || cv.height !== ExpectH) { cv.width = ExpectW; cv.height = ExpectH; }
			var ctx = cv.getContext('2d');
			if (!ctx) return 0;
			ctx.clearRect(0, 0, ExpectW, ExpectH);
			ctx.drawImage(src, 0, 0, ExpectW, ExpectH);
			uploadSrc = cv;
		}
		GLctx.texSubImage2D(0x0DE1, 0, 0, 0, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, uploadSrc);
		if (FlipY) GLctx.pixelStorei(0x9240 /* UNPACK_FLIP_Y_WEBGL */, 0);
		return 1;
	} catch (e) {
		if (FlipY) GLctx.pixelStorei(0x9240 /* UNPACK_FLIP_Y_WEBGL */, 0);
		return 0;
	} finally {
		globalThis['__ue59TexSource'] = null;
	}
});
#endif

bool WebGL2UploadExternalTexture2D(FRHITexture* TextureRHI, uint32 Width, uint32 Height, bool bFlipY, bool bGenMips)
{
#if PLATFORM_WASM
	if (!TextureRHI || Width == 0 || Height == 0 || GWebGL2.Context <= 0)
	{
		return false;
	}
	FWebGL2Texture* Tex = static_cast<FWebGL2Texture*>(TextureRHI->GetTextureBaseRHI());
	if (!Tex)
	{
		return false;
	}
	bool bOk = false;
	GWebGL2Executor.EnqueueAndWait([Tex, Width, Height, bFlipY, bGenMips, &bOk]()
	{
		GLuint Handle = Tex->EnsureGLTexture();
		if (!Handle)
		{
			return;
		}
		bOk = WebGL2JsTexSubImage2DDom(int(Handle), bFlipY ? 1 : 0, int(Width), int(Height)) != 0;
		if (bOk && bGenMips && Tex->GetDesc().NumMips > 1)
		{
			glBindTexture(GL_TEXTURE_2D, Handle);
			glGenerateMipmap(GL_TEXTURE_2D);
		}
		glBindTexture(GL_TEXTURE_2D, 0);
	});
	return bOk;
#else
	return false;
#endif
}

void WebGL2GenerateMips(FRHITexture* TextureRHI)
{
#if PLATFORM_WASM
	if (!TextureRHI || GWebGL2.Context <= 0)
	{
		return;
	}
	FWebGL2Texture* Tex = static_cast<FWebGL2Texture*>(TextureRHI->GetTextureBaseRHI());
	if (!Tex || Tex->GetDesc().NumMips <= 1)
	{
		return;
	}
	GWebGL2Executor.Enqueue([Tex = TRefCountPtr<FWebGL2Texture>(Tex)]()
	{
		GLuint Handle = Tex->EnsureGLTexture();
		if (Handle)
		{
			glBindTexture(GL_TEXTURE_2D, Handle);
			glGenerateMipmap(GL_TEXTURE_2D);
			glBindTexture(GL_TEXTURE_2D, 0);
		}
	});
#endif
}

void FWebGL2Viewport::PresentOffscreen()
{
#if PLATFORM_WASM
	if (GWebGL2.Context <= 0 || !BackBuffer || !BackBuffer->Texture || !OffscreenFbo)
	{
		return;
	}
	int CanvasW = 0, CanvasH = 0;
	const ANSICHAR* Selector = WebGL2GetCanvasSelector();
	emscripten_get_canvas_element_size(Selector, &CanvasW, &CanvasH);
	if (CanvasW != int(SizeX) || CanvasH != int(SizeY))
	{
		emscripten_set_canvas_element_size(Selector, int(SizeX), int(SizeY));
	}
	glBindFramebuffer(GL_READ_FRAMEBUFFER, OffscreenFbo);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	glDisable(GL_SCISSOR_TEST);
	// Single Y-flip from UE top-down offscreen FBO (row 0 = top) to WebGL2 canvas FBO 0 (row 0 = bottom)
	glBlitFramebuffer(0, 0, GLint(SizeX), GLint(SizeY), 0, GLint(SizeY), GLint(SizeX), 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	glFlush();

	static bool bFirstCanvasFrame = false;
	if (!bFirstCanvasFrame)
	{
		bFirstCanvasFrame = true;
		WebGL2PrintConsoleLine(FString::Printf(TEXT("FIRST_CANVAS_FRAME %ux%u (WebGL2)"), SizeX, SizeY));
		EM_ASM({ if (typeof window !== 'undefined') window.dispatchEvent(new Event('ue-first-canvas-frame')); });
	}
	WebGL2CheckGLErrors(TEXT("PresentOffscreen"));
#endif
}

extern bool GWebGL2CanvasAlpha;

FViewportRHIRef FWebGL2DynamicRHI::RHICreateViewport(void* WindowHandle, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat)
{
	TRefCountPtr<FWebGL2Viewport> Viewport = new FWebGL2Viewport();
	Viewport->SizeX = FMath::Max(1u, SizeX);
	Viewport->SizeY = FMath::Max(1u, SizeY);
	const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("BackBuffer"), Viewport->SizeX, Viewport->SizeY, PF_R8G8B8A8)
		.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::Presentable | ETextureCreateFlags::ShaderResource)
		.SetClearValue(GWebGL2CanvasAlpha ? FClearValueBinding::Transparent : FClearValueBinding::Black)
		.SetInitialState(ERHIAccess::Present);
	Viewport->BackBuffer = new FWebGL2Texture(Desc);
	Viewport->BackBuffer->bIsBackBuffer = true;
	Viewport->BackBuffer->Viewport = Viewport.GetReference();
	GWebGL2Executor.Enqueue([Viewport]() { Viewport->EnsureOffscreen(); });
	return FViewportRHIRef(MoveTemp(Viewport));
}

void FWebGL2DynamicRHI::RHIResizeViewport(FRHIViewport* ViewportRHI, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat)
{
	TRefCountPtr<FWebGL2Viewport> Viewport = static_cast<FWebGL2Viewport*>(ViewportRHI);
	const uint32 NewW = FMath::Max(1u, SizeX);
	const uint32 NewH = FMath::Max(1u, SizeY);
	if (Viewport->SizeX == NewW && Viewport->SizeY == NewH)
	{
		return;
	}
	TRefCountPtr<FWebGL2Texture> OldBackBuffer = Viewport->BackBuffer;
	const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("BackBuffer"), NewW, NewH, PF_R8G8B8A8)
		.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::Presentable | ETextureCreateFlags::ShaderResource)
		.SetClearValue(GWebGL2CanvasAlpha ? FClearValueBinding::Transparent : FClearValueBinding::Black)
		.SetInitialState(ERHIAccess::Present);
	TRefCountPtr<FWebGL2Texture> NewBackBuffer = new FWebGL2Texture(Desc);
	NewBackBuffer->bIsBackBuffer = true;
	NewBackBuffer->Viewport = Viewport.GetReference();
	GWebGL2Executor.EnqueueAndWait([Viewport, OldBackBuffer, NewBackBuffer, NewW, NewH]()
	{
		if (OldBackBuffer)
		{
			OldBackBuffer->Viewport = nullptr;
		}
		Viewport->SizeX = NewW;
		Viewport->SizeY = NewH;
		Viewport->BackBuffer = NewBackBuffer;
		Viewport->EnsureOffscreen();
	});
}

FTextureRHIRef FWebGL2DynamicRHI::RHIGetViewportBackBuffer(FRHIViewport* ViewportRHI)
{
	return TRefCountPtr<FRHITexture>(static_cast<FWebGL2Viewport*>(ViewportRHI)->BackBuffer.GetReference());
}

void FWebGL2DynamicRHI::RHIEndDrawingViewport(FRHICommandListImmediate& RHICmdList, FRHIViewport* ViewportRHI, const FRHIPresentArgs& PresentArgs)
{
	FWebGL2Viewport* Viewport = static_cast<FWebGL2Viewport*>(ViewportRHI);
	const uint64 Frame = Viewport->FramesSubmitted.fetch_add(1) + 1;
	RHICmdList.EnqueueLambda(TEXT("WebGL2 Present"), [Keep = TRefCountPtr<FWebGL2Viewport>(Viewport), BackBuffer = Viewport->BackBuffer, Frame](FRHICommandListBase&)
	{
		GWebGL2Executor.Enqueue([Keep, BackBuffer, Frame]()
		{
			FWebGL2Viewport* Target = Keep.GetReference();
			Target->PresentOffscreen();
#if !UE_BUILD_SHIPPING
			if (Frame <= 3 || Frame % 120 == 0)
#else
			if (Frame <= 3)
#endif
			{
				WebGL2PrintConsoleLine(FString::Printf(TEXT("WebGL2 present frame %llu (%ux%u, gl_errors=%d, rejected_draws=%llu)"),
					Frame, Target->SizeX, Target->SizeY, GWebGL2ErrorCount.load(), GWebGL2RejectedDrawCount.load()));
			}
			Target->FramesPresented.store(Frame);
#if !(defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD)
			GWebGL2Executor.YieldAfterCurrent();
#endif
		});
	});
	RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);

	// Pace at most 2 frames in flight (never wait on executor thread or after stop)
	if (!GWebGL2Executor.IsExecutorThread())
	{
		while (!GWebGL2Executor.IsStopped() && Viewport->FramesSubmitted.load() > Viewport->FramesPresented.load() + 2)
		{
			FPlatformProcess::SleepNoStats(0.001f);
		}
	}
}
