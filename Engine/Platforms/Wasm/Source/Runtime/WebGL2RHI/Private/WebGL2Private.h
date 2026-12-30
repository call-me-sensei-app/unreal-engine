// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// WebGL2 (OpenGL ES 3.0) RHI internals.
//
// Threading: every gl* call runs on the browser main thread (the executor) via Emscripten's proxying queue,
// preserving strict FIFO order with RHI commands. RHI resource wrappers are created on any calling thread and
// lazily allocate / mutate their GLuint handles on the executor thread.

#pragma once

#include "CoreMinimal.h"
#include "RHI.h"
#include "RHIResources.h"
#include "RHIContext.h"
#include "DynamicRHI.h"
#include "RHITextureReference.h"
#include "Containers/Queue.h"
#include "HAL/Event.h"
#include "WebGL2ShaderCode.h"
#include "WebGL2RHI.h"
#include <atomic>

#if PLATFORM_WASM
#include <GLES3/gl3.h>
#include <emscripten/html5.h>
#include <emscripten/html5_webgl.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <emscripten/eventloop.h>
#include <emscripten/em_js.h>
#include <emscripten/em_asm.h>
#else
typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;
#endif

// Standard Khronos WebGL2 compressed texture & anisotropy extension enums
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
#ifndef GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT 0x8C4D
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT 0x8C4E
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT 0x8C4F
#endif
#ifndef GL_COMPRESSED_RED_RGTC1_EXT
#define GL_COMPRESSED_RED_RGTC1_EXT 0x8DBB
#define GL_COMPRESSED_RED_GREEN_RGTC2_EXT 0x8DBD
#endif
#ifndef GL_COMPRESSED_RGBA_BPTC_UNORM_EXT
#define GL_COMPRESSED_RGBA_BPTC_UNORM_EXT 0x8E8C
#define GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM_EXT 0x8E8D
#define GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_EXT 0x8E8F
#endif
#ifndef GL_COMPRESSED_RGBA_ASTC_4x4_KHR
#define GL_COMPRESSED_RGBA_ASTC_4x4_KHR 0x93B0
#define GL_COMPRESSED_RGBA_ASTC_6x6_KHR 0x93B4
#define GL_COMPRESSED_RGBA_ASTC_8x8_KHR 0x93B7
#define GL_COMPRESSED_RGBA_ASTC_10x10_KHR 0x93BB
#define GL_COMPRESSED_RGBA_ASTC_12x12_KHR 0x93BD
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR 0x93D0
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x6_KHR 0x93D4
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR 0x93D7
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x10_KHR 0x93DB
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x12_KHR 0x93DD
#endif
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

DECLARE_LOG_CATEGORY_EXTERN(LogWebGL2, Log, All);

void WebGL2PrintConsoleLine(const FString& Line);
void WebGL2PrintErrorLine(const FString& Line);

// ----------------------------------------------------------------------------------------------------------------------
// Main-thread FIFO executor

class FWebGL2Executor
{
public:
	void Start();
	void Stop();

	template <typename TWork>
	void Enqueue(TWork&& Work)
	{
		if (bStop.load(std::memory_order_acquire))
		{
			return;
		}
		if (IsExecutorThread())
		{
			Work();
			return;
		}
		Queue.Enqueue(TUniqueFunction<void()>(Forward<TWork>(Work)));
		WakeUp();
	}

	void EnqueueAndWait(TUniqueFunction<void()>&& Work);
	bool IsExecutorThread() const;
	bool IsStopped() const { return bStop.load(std::memory_order_acquire); }
	void YieldAfterCurrent() { bYieldAfterCurrent = true; }
	void DrainFromEventLoop();
	void OnFrameResume(uint64 Gen);

private:
	void WakeUp();
	TQueue<TUniqueFunction<void()>, EQueueMode::Mpsc> Queue;
	std::atomic<bool> bDrainScheduled{ false };
	std::atomic<bool> bStop{ false };
	bool bYieldAfterCurrent = false;
	bool bWaitingForFrame = false;
	uint64 YieldGeneration = 0;
};

extern FWebGL2Executor GWebGL2Executor;

// ----------------------------------------------------------------------------------------------------------------------
// Device state & format table

struct FWebGL2DeviceState
{
#if PLATFORM_WASM
	EMSCRIPTEN_WEBGL_CONTEXT_HANDLE Context = 0;
#endif
	FString RendererName;
	FString VendorName;
	uint32 VendorId = 0;
	bool bColorBufferFloat = false;
	bool bColorBufferHalfFloat = false;
	bool bFloatLinear = false;
	bool bFloatBlend = false;
	bool bS3TC = false;
	bool bS3TCSrgb = false;
	bool bRGTC = false;
	bool bBPTC = false;
	bool bASTC = false;
	bool bETC = false;
	bool bAniso = false;
	float MaxAniso = 1.0f;
	int32 MaxTextureSize = 4096;
	int32 Max3DTextureSize = 256;
	int32 MaxArrayLayers = 256;
	int32 MaxColorAttachments = 4;
	int32 MaxCombinedTextureUnits = 32;
	int32 MaxUniformBufferBindings = 24;
	int32 MaxVertexAttribs = 16;
	int32 UniformBufferOffsetAlignment = 256;
};

extern FWebGL2DeviceState GWebGL2;

struct FWebGL2FormatInfo
{
	GLenum InternalFormat = 0;
	GLenum SrgbInternalFormat = 0;
	GLenum UploadFormat = 0;
	GLenum UploadType = 0;
	bool bCompressed = false;
	bool bDepth = false;
	bool bStencil = false;
	bool bRenderable = false;
	bool bInteger = false;
	bool bSignedInteger = false;
	bool bFloat32 = false;
	bool bBGRA8Swizzle = false;
	bool bA8Expand = false;
	bool bUnorm16ToHalf = false;
	bool bSnorm16ToHalf = false;
};

const FWebGL2FormatInfo& WebGL2GetFormat(EPixelFormat Format);
void WebGL2SetupPixelFormats();
void WebGL2CheckGLErrors(const TCHAR* Where);
GLenum WebGL2TextureTarget(const FRHITextureDesc& Desc);

// ----------------------------------------------------------------------------------------------------------------------
// RHI resources

class FWebGL2Viewport;

class FWebGL2Buffer : public FRHIBuffer
{
public:
	explicit FWebGL2Buffer(const FRHIBufferCreateDesc& InDesc) : FRHIBuffer(InDesc) {}
	virtual ~FWebGL2Buffer() override;

	GLuint Buffer = 0;
	GLenum Target = 0;
	uint64 AllocatedSize = 0;
	uint64 StatsSize = 0;
	bool bNeedsCpuShadow = false;
	TArray<uint8> CpuShadow; // kept only for BUF_ShaderResource buffers (e.g. BoneMatrices)
	uint64 ShadowVersion = 0;

	// Lock staging (calling thread)
	uint32 LockOffset = 0;
	uint32 LockSize = 0;
	EResourceLockMode LockMode = RLM_WriteOnly;
	TArray<uint8> LockMemory;

	// Cached 2D buffer textures per (ViewFormat, Offset, Size) so multiple SRVs on one buffer never alias
	struct FCachedBufferTexture
	{
		GLuint Texture = 0;
		EPixelFormat Format = PF_Unknown;
		uint32 Offset = 0;
		uint32 Size = 0;
		uint32 Width = 0;
		uint32 Height = 0;
		uint64 Version = ~0ull;
	};
	TArray<FCachedBufferTexture, TInlineAllocator<2>> BufferTextures;

	void EnsureGLBuffer();
	GLuint EnsureBufferTexture(EPixelFormat ViewFormat, uint32 OffsetBytes, uint32 SizeBytes);
	void TakeOwnershipFrom(FWebGL2Buffer& Other) { TakeOwnership(Other); }
	void ReleaseOwnershipOfDesc() { ReleaseOwnership(); }
};

class FWebGL2Texture : public FRHITexture
{
public:
	explicit FWebGL2Texture(const FRHITextureCreateDesc& InDesc) : FRHITexture(InDesc) {}
	virtual ~FWebGL2Texture() override;
	virtual void* GetNativeResource() const override { return reinterpret_cast<void*>(UPTRINT(Texture)); }
	virtual void* GetTextureBaseRHI() override { return this; }

	GLuint Texture = 0;
	GLenum Target = 0;
	GLenum InternalFormat = 0;
	bool bIsBackBuffer = false;
	FWebGL2Viewport* Viewport = nullptr;
	uint64 StatsSize = 0;

	GLuint EnsureGLTexture();
};

class FWebGL2TextureReference : public FRHITextureReference
{
public:
	explicit FWebGL2TextureReference(FRHITexture* InDefaultTexture)
		: FRHITextureReference(InDefaultTexture)
		, ExecutorTexture(InDefaultTexture)
	{
	}
	void SetEngineTexture(FRHITexture* NewTexture) { SetReferencedTexture(NewTexture); }
	TRefCountPtr<FRHITexture> ExecutorTexture;
};

class FWebGL2ShaderResourceView : public FRHIShaderResourceView
{
public:
	FWebGL2ShaderResourceView(FRHIViewableResource* InResource, const FRHIViewDesc& InDesc)
		: FRHIShaderResourceView(InResource, InDesc)
	{
	}
	uint32 UniformBlockDynamicOffset = 0;
};

class FWebGL2UnorderedAccessView : public FRHIUnorderedAccessView
{
public:
	FWebGL2UnorderedAccessView(FRHIViewableResource* InResource, const FRHIViewDesc& InDesc)
		: FRHIUnorderedAccessView(InResource, InDesc)
	{
	}
};

class FWebGL2SamplerState : public FRHISamplerState
{
public:
	virtual ~FWebGL2SamplerState() override;
	FSamplerStateInitializerRHI Initializer;
	GLuint Sampler = 0;
	GLuint NonFilteringSampler = 0;
	GLuint ComparisonSampler = 0;

	GLuint GetSampler(bool bFiltering, bool bShadowCompare);
};

class FWebGL2RasterizerState : public FRHIRasterizerState
{
public:
	FRasterizerStateInitializerRHI Initializer;
	virtual bool GetInitializer(FRasterizerStateInitializerRHI& Out) override { Out = Initializer; return true; }
};

class FWebGL2DepthStencilState : public FRHIDepthStencilState
{
public:
	FDepthStencilStateInitializerRHI Initializer;
	virtual bool GetInitializer(FDepthStencilStateInitializerRHI& Out) override { Out = Initializer; return true; }
};

class FWebGL2BlendState : public FRHIBlendState
{
public:
	FBlendStateInitializerRHI Initializer;
	virtual bool GetInitializer(FBlendStateInitializerRHI& Out) override { Out = Initializer; return true; }
};

class FWebGL2VertexDeclaration : public FRHIVertexDeclaration
{
public:
	FVertexDeclarationElementList Elements;
	virtual bool GetInitializer(FVertexDeclarationElementList& Out) override { Out = Elements; return true; }
};

struct FWebGL2ShaderData
{
	uint64 ShaderId = 0;
	FRHIShader* RHIShader = nullptr;
	EWebGL2ShaderStage Stage = EWebGL2ShaderStage::Vertex;
	bool bIsStub = false;
	TArray<FWebGL2ShaderBinding> Bindings;
	TArray<FWebGL2VertexInput> VertexInputs;
	TArray<ANSICHAR> NamesBlob;
	FAnsiString SourceCode;
	uint8 InputComponentType[16] = {}; // per attribute location: 0=float, 1=sint, 2=uint
	GLuint GLShader = 0;
	bool bCompiled = false;
	bool bCompileFailed = false;

	bool bResourceSlotsBuilt = false;
	TArray<uint64> ResourceSlots; // packed (Kind<<60)|(BindIdx<<32)|(BufIdx<<16)|ResIdx

	bool InitFromCode(TConstArrayView<uint8> CodeBytes, const TCHAR* StageName);
	GLuint EnsureCompiled();
	void ReleaseGL();
	const ANSICHAR* BindingName(const FWebGL2ShaderBinding& B) const
	{
		return (B.NameOffset < NamesBlob.Num()) ? (NamesBlob.GetData() + B.NameOffset) : "";
	}
};

class FWebGL2VertexShader : public FRHIVertexShader, public FWebGL2ShaderData
{
public:
	virtual ~FWebGL2VertexShader() override { ReleaseGL(); }
};

class FWebGL2PixelShader : public FRHIPixelShader, public FWebGL2ShaderData
{
public:
	virtual ~FWebGL2PixelShader() override { ReleaseGL(); }
};

class FWebGL2ComputeShader : public FRHIComputeShader
{
public:
	virtual ~FWebGL2ComputeShader() override = default;
};

class FWebGL2UniformBuffer : public FRHIUniformBuffer
{
public:
	explicit FWebGL2UniformBuffer(const FRHIUniformBufferLayout* InLayout) : FRHIUniformBuffer(InLayout) {}
	virtual ~FWebGL2UniformBuffer() override;

	GLuint Ubo = 0;
	uint32 Size = 0;
	uint32 AllocatedSize = 0;
	// Executor-ordered copy of FRHIUniformBuffer::ResourceTable so RHIUpdateUniformBuffer never races with in-flight draws
	TArray<TRefCountPtr<FRHIResource>> ExecutorResourceTable;

	void Fill(const void* Contents, FRHICommandListBase* RHICmdList = nullptr, bool bInitialCreate = false);
};

class FWebGL2GraphicsPipelineState : public FRHIGraphicsPipelineState
{
public:
	TRefCountPtr<FWebGL2VertexShader> VertexShader;
	TRefCountPtr<FWebGL2PixelShader> PixelShader;
	TRefCountPtr<FWebGL2VertexDeclaration> VertexDeclaration;
	TRefCountPtr<FWebGL2BlendState> BlendState;
	TRefCountPtr<FWebGL2RasterizerState> RasterizerState;
	TRefCountPtr<FWebGL2DepthStencilState> DepthStencilState;
	EPrimitiveType PrimitiveType = PT_TriangleList;

	virtual FRHIGraphicsShader* GetShader(EShaderFrequency Frequency) const override
	{
		if (Frequency == SF_Vertex) return VertexShader.GetReference();
		if (Frequency == SF_Pixel) return PixelShader.GetReference();
		return nullptr;
	}
};

class FWebGL2RenderQuery : public FRHIRenderQuery
{
public:
	explicit FWebGL2RenderQuery(ERenderQueryType InType) : Type(InType) {}
	ERenderQueryType Type;
};

class FWebGL2StagingBuffer : public FRHIStagingBuffer
{
public:
	TArray<uint8> Data;
	virtual void* Lock(uint32 Offset, uint32 NumBytes) override
	{
		if (Data.Num() < int32(Offset + NumBytes)) { Data.SetNumZeroed(int32(Offset + NumBytes)); }
		return Data.GetData() + Offset;
	}
	virtual void Unlock() override {}
};

class FWebGL2GPUFence : public FRHIGPUFence
{
public:
	explicit FWebGL2GPUFence(const FName& InName) : FRHIGPUFence(InName) {}
	std::atomic<bool> bSignaled{ false };
	virtual void Clear() override { bSignaled.store(false, std::memory_order_release); }
	virtual bool Poll() const override { return bSignaled.load(std::memory_order_acquire); }
	virtual void Wait(FRHICommandListImmediate& RHICmdList, FRHIGPUMask GPUMask) const override
	{
		if (!Poll())
		{
			GWebGL2Executor.EnqueueAndWait([]() {});
		}
	}
};

class FWebGL2Viewport : public FRHIViewport
{
public:
	virtual ~FWebGL2Viewport() override;
	uint32 SizeX = 1280;
	uint32 SizeY = 720;
	TRefCountPtr<FWebGL2Texture> BackBuffer;
	GLuint OffscreenFbo = 0;
	std::atomic<uint64> FramesSubmitted{ 0 };
	std::atomic<uint64> FramesPresented{ 0 };

	void EnsureOffscreen();
	void PresentOffscreen();
};

// ----------------------------------------------------------------------------------------------------------------------
// Command context & Dynamic RHI

class FWebGL2CommandContext : public IRHICommandContext
{
public:
	FWebGL2CommandContext() = default;

	// IRHIComputeContext (WebGL2 has no compute shaders; safe no-ops)
	virtual void RHISetComputePipelineState(FRHIComputePipelineState*) override {}
	virtual void RHIDispatchComputeShader(uint32, uint32, uint32) override {}
	virtual void RHIDispatchIndirectComputeShader(FRHIBuffer*, uint32) override {}
	virtual void RHIBeginTransitions(TArrayView<const FRHITransition*>) override {}
	virtual void RHIEndTransitions(TArrayView<const FRHITransition*>) override {}
	virtual void RHIClearUAVFloat(FRHIUnorderedAccessView*, const FVector4f&) override {}
	virtual void RHIClearUAVUint(FRHIUnorderedAccessView*, const FUintVector4&) override {}
	virtual void RHISetShaderParameters(FRHIComputeShader*, TConstArrayView<uint8>, TConstArrayView<FRHIShaderParameter>, TConstArrayView<FRHIShaderParameterResource>, TConstArrayView<FRHIShaderParameterResource>) override {}
	virtual void RHISetStaticUniformBuffers(const FUniformBufferStaticBindings& InUniformBuffers) override;
	virtual void RHISetStaticUniformBuffer(FUniformBufferStaticSlot Slot, FRHIUniformBuffer* UniformBuffer) override;
	virtual void RHISetUniformBlockOffset(FRHIShaderResourceView* SRV, uint32 Offset) override;
#if WITH_RHI_BREADCRUMBS
	virtual void RHIBeginBreadcrumbGPU(FRHIBreadcrumbNode*) override {}
	virtual void RHIEndBreadcrumbGPU(FRHIBreadcrumbNode*) override {}
#endif

	// IRHICommandContext
	virtual void RHISetMultipleViewports(uint32 Count, const FViewportBounds* Data) override;
	virtual void RHIBeginRenderQuery(FRHIRenderQuery*) override {}
	virtual void RHIEndRenderQuery(FRHIRenderQuery*) override {}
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
	virtual void RHIDrawPrimitiveIndirect(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset) override {}
	virtual void RHIDrawIndexedPrimitive(FRHIBuffer* IndexBuffer, int32 BaseVertexIndex, uint32 FirstInstance, uint32 NumVertices, uint32 StartIndex, uint32 NumPrimitives, uint32 NumInstances) override;
	virtual void RHIDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset) override {}
	virtual void RHIMultiDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset, FRHIBuffer* CountBuffer, uint32 CountBufferOffset, uint32 MaxDrawArguments) override {}
	virtual void RHISetDepthBounds(float, float) override {}
	virtual void RHISetShadingRate(EVRSShadingRate, EVRSRateCombiner) override {}
	virtual void RHIBeginRenderPass(const FRHIRenderPassInfo& InInfo, const TCHAR* InName) override;
	virtual void RHIEndRenderPass() override;
	virtual void RHICopyTexture(FRHITexture* SourceTexture, FRHITexture* DestTexture, const FRHICopyTextureInfo& CopyInfo) override;
	virtual void RHICopyBufferRegion(FRHIBuffer* DestBuffer, uint64 DstOffset, FRHIBuffer* SourceBuffer, uint64 SrcOffset, uint64 NumBytes) override;
	virtual void RHICopyToStagingBuffer(FRHIBuffer* SourceBuffer, FRHIStagingBuffer* DestinationStagingBuffer, uint32 Offset, uint32 NumBytes) override;
	virtual void RHIWriteGPUFence(FRHIGPUFence* Fence) override;
};

class FWebGL2DynamicRHI : public FDynamicRHIPSOFallback
{
public:
	FWebGL2DynamicRHI();

	virtual void Init() override;
	virtual void PostInit() override {}
	virtual void Shutdown() override;
	virtual const TCHAR* GetName() override { return TEXT("WebGL2"); }
	virtual ERHIInterfaceType GetInterfaceType() const override { return ERHIInterfaceType::Null; }

	virtual FSamplerStateRHIRef RHICreateSamplerState(const FSamplerStateInitializerRHI& Initializer) final override;
	virtual FRasterizerStateRHIRef RHICreateRasterizerState(const FRasterizerStateInitializerRHI& Initializer) final override;
	virtual FDepthStencilStateRHIRef RHICreateDepthStencilState(const FDepthStencilStateInitializerRHI& Initializer) final override;
	virtual FBlendStateRHIRef RHICreateBlendState(const FBlendStateInitializerRHI& Initializer) final override;
	virtual FVertexDeclarationRHIRef RHICreateVertexDeclaration(const FVertexDeclarationElementList& Elements) final override;
	virtual FPixelShaderRHIRef RHICreatePixelShader(const FRHICreateShaderDesc& Desc) final override;
	virtual FVertexShaderRHIRef RHICreateVertexShader(const FRHICreateShaderDesc& Desc) final override;
	virtual FGeometryShaderRHIRef RHICreateGeometryShader(const FRHICreateShaderDesc&) final override { return nullptr; }
	virtual FComputeShaderRHIRef RHICreateComputeShader(const FRHICreateShaderDesc&) final override { return new FWebGL2ComputeShader(); }
	virtual FBoundShaderStateRHIRef RHICreateBoundShaderState(FRHIVertexDeclaration*, FRHIVertexShader*, FRHIPixelShader*, FRHIGeometryShader*) final override { return new FRHIBoundShaderState(); }
	virtual FGraphicsPipelineStateRHIRef RHICreateGraphicsPipelineState(const FGraphicsPipelineStateInitializer& Initializer) final override;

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
	virtual uint64 RHIGetMinimumAlignmentForBufferBackedSRV(EPixelFormat Format) final override { return 16; }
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
	virtual void RHIBindDebugLabelName(FRHICommandListBase&, FRHITexture*, const TCHAR*) final override {}
	virtual void RHIReadSurfaceData(FRHITexture* Texture, FIntRect Rect, TArray<FColor>& OutData, FReadSurfaceDataFlags InFlags) final override;
	virtual void RHIReadSurfaceFloatData(FRHITexture*, FIntRect, TArray<FFloat16Color>&, ECubeFace, int32, int32) final override {}
	virtual void RHIRead3DSurfaceFloatData(FRHITexture*, FIntRect, FIntPoint, TArray<FFloat16Color>&) final override {}
	virtual FGPUFenceRHIRef RHICreateGPUFence(const FName& Name) final override { return new FWebGL2GPUFence(Name); }
	virtual FStagingBufferRHIRef RHICreateStagingBuffer() final override { return new FWebGL2StagingBuffer(); }
	virtual void* RHILockStagingBuffer(FRHIStagingBuffer* StagingBuffer, FRHIGPUFence*, uint32 Offset, uint32 SizeRHI) final override { return StagingBuffer->Lock(Offset, SizeRHI); }
	virtual void RHIUnlockStagingBuffer(FRHIStagingBuffer* StagingBuffer) final override { StagingBuffer->Unlock(); }
	virtual void RHIMapStagingSurface(FRHITexture*, FRHIGPUFence*, void*& OutData, int32& OutWidth, int32& OutHeight, uint32) final override { OutData = nullptr; OutWidth = 0; OutHeight = 0; }
	virtual void RHIUnmapStagingSurface(FRHITexture*, uint32) final override {}

	virtual FRenderQueryRHIRef RHICreateRenderQuery(ERenderQueryType QueryType) final override { return new FWebGL2RenderQuery(QueryType); }
	virtual bool RHIGetRenderQueryResult(FRHIRenderQuery*, uint64& OutResult, bool, uint32) final override { OutResult = 1; return true; }

	virtual void RHIEndDrawingViewport(FRHICommandListImmediate& RHICmdList, FRHIViewport* Viewport, const FRHIPresentArgs& PresentArgs) final override;
	virtual FTextureRHIRef RHIGetViewportBackBuffer(FRHIViewport* Viewport) final override;
	virtual void RHIEndFrame(const FRHIEndFrameArgs& Args) final override;
	virtual void RHIAliasTextureResources(FTextureRHIRef&, FTextureRHIRef&) final override {}
	virtual FViewportRHIRef RHICreateViewport(void* WindowHandle, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat) final override;
	virtual void RHIResizeViewport(FRHIViewport* Viewport, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat) final override;
	virtual void RHITick(float) final override {}
	virtual void RHIBlockUntilGPUIdle() final override;
	virtual bool RHIGetAvailableResolutions(FScreenResolutionArray&, bool) final override { return false; }
	virtual void RHIGetSupportedResolution(uint32&, uint32&) final override {}
	virtual void* RHIGetNativeDevice() final override { return nullptr; }
#if ENABLE_LOW_LEVEL_MEM_TRACKER || UE_MEMORY_TRACE_ENABLED
	virtual void RHIUpdateAllocationTags(FRHICommandListBase&, FRHIBuffer*) final override {}
#endif
	virtual IRHICommandContext* RHIGetDefaultContext() final override { return Context; }
	virtual IRHIComputeContext* RHIGetCommandContext(ERHIPipeline) final override { return nullptr; }
	virtual FRHIFinalizeContextsResult RHIFinalizeContexts(FRHIFinalizeContextsArgs&& Args) final override;
	virtual void RHISubmitCommandLists(FRHISubmitCommandListsArgs&&) final override {}

	FWebGL2CommandContext* Context = nullptr;
	TMap<TTuple<FRHITexture*, uint32, uint32>, TArray<uint8>> TextureLocks;
	FCriticalSection LocksSection;
};

extern FWebGL2DynamicRHI* GWebGL2RHI;

// Helper functions shared between WebGL2Resources.cpp & WebGL2Commands.cpp
void WebGL2ForgetTextureInFboCache(GLuint Texture);
void WebGL2ForgetShaderInProgramCache(uint64 ShaderId);
void WebGL2ShutdownExecState();
void WebGL2RestoreActiveFbo();
void WebGL2UploadSubresource(FWebGL2Texture* Texture, uint32 MipIndex, uint32 ArraySlice, FIntVector Origin, FIntVector Size, const uint8* Data, uint32 RowPitch, uint32 NumRows);
