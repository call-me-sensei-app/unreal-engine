// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// WebGL2 RHI module, main-thread FIFO executor, WebGL2 context initialization, and pixel format setup.

#include "WebGL2Private.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GPUProfiler.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"
#include "RenderResource.h"
#include "RHIStaticStates.h"

DEFINE_LOG_CATEGORY(LogWebGL2);

WEBGL2RHI_API std::atomic<int32> GWebGL2ErrorCount{ 0 };
WEBGL2RHI_API std::atomic<uint64> GWebGL2RejectedDrawCount{ 0 };
FWebGL2Executor GWebGL2Executor;
FWebGL2DeviceState GWebGL2;
FWebGL2DynamicRHI* GWebGL2RHI = nullptr;

static FWebGL2FormatInfo GWebGL2Formats[PF_MAX];
static FAnsiString GWebGL2CanvasSelector("#canvas");
bool GWebGL2CanvasAlpha = false;
static bool GWebGL2ContextReady = false;

void WebGL2SetCanvasSelector(const ANSICHAR* Selector)
{
	GWebGL2CanvasSelector = (Selector && Selector[0]) ? FAnsiString(Selector) : FAnsiString("#canvas");
}

void WebGL2SetCanvasAlpha(bool bAlpha)
{
	GWebGL2CanvasAlpha = bAlpha;
}

bool WebGL2IsContextReady()
{
	return GWebGL2ContextReady;
}

const ANSICHAR* WebGL2GetCanvasSelector()
{
	return *GWebGL2CanvasSelector;
}

#if PLATFORM_WASM
EM_JS(void, WebGL2TellPageTier, (), {
	if (typeof window !== 'undefined' && window.dispatchEvent) {
		window.dispatchEvent(new CustomEvent('ue-webgpu-tier', { detail: { tier: 'webgl2' } }));
	}
});

EM_JS(int, WebGL2HasContextSupport, (), {
	try {
		var c = document.createElement('canvas');
		var gl = c.getContext('webgl2');
		if (!gl) return 0;
		var lose = gl.getExtension('WEBGL_lose_context');
		if (lose) lose.loseContext();
		return 1;
	} catch (e) {
		return 0;
	}
});
#endif

// ----------------------------------------------------------------------------------------------------------------------
// Main-thread FIFO executor

void FWebGL2Executor::Start()
{
	bStop.store(false);
}

void FWebGL2Executor::Stop()
{
	bStop.store(true);
}

bool FWebGL2Executor::IsExecutorThread() const
{
#if PLATFORM_WASM
#if UE_WASM_NO_PTHREAD
	return true;
#else
	return emscripten_is_main_runtime_thread();
#endif
#else
	return true;
#endif
}

void FWebGL2Executor::WakeUp()
{
#if PLATFORM_WASM && !UE_WASM_NO_PTHREAD
	if (bStop.load(std::memory_order_acquire))
	{
		return;
	}
	if (!bDrainScheduled.exchange(true))
	{
		const int Ok = emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void*)
			{
				emscripten_set_timeout([](void*) { GWebGL2Executor.DrainFromEventLoop(); }, 0.0, nullptr);
			}, nullptr);
		if (!Ok)
		{
			bDrainScheduled.store(false);
		}
	}
#endif
}

void FWebGL2Executor::DrainFromEventLoop()
{
	bDrainScheduled.store(false);
	if (bWaitingForFrame || bStop.load(std::memory_order_acquire))
	{
		return;
	}
	const double BudgetEnd = FPlatformTime::Seconds() + 0.014; // keep main thread responsive
	TUniqueFunction<void()> Work;
	while (Queue.Dequeue(Work))
	{
		Work();
		if (bStop.load(std::memory_order_acquire))
		{
			return;
		}
		if (bYieldAfterCurrent)
		{
			bYieldAfterCurrent = false;
			bWaitingForFrame = true;
			const uint64 Gen = ++YieldGeneration;
#if PLATFORM_WASM
			// Yield to browser compositor so the presented WebGL2 canvas frame displays cleanly.
			// Generation token guarantees stale 100ms timeouts never resume a later frame early.
			void* GenCookie = reinterpret_cast<void*>(UPTRINT(Gen));
			emscripten_request_animation_frame([](double, void* UserData) -> EM_BOOL
			{
				GWebGL2Executor.OnFrameResume(uint64(UPTRINT(UserData)));
				return EM_FALSE;
			}, GenCookie);
			emscripten_set_timeout([](void* UserData)
			{
				GWebGL2Executor.OnFrameResume(uint64(UPTRINT(UserData)));
			}, 100.0, GenCookie);
#endif
			return;
		}
		if (FPlatformTime::Seconds() >= BudgetEnd)
		{
			WakeUp();
			return;
		}
	}
}

void FWebGL2Executor::OnFrameResume(uint64 Gen)
{
	if (!bWaitingForFrame || Gen != YieldGeneration || bStop.load(std::memory_order_acquire))
	{
		return;
	}
	bWaitingForFrame = false;
	if (!Queue.IsEmpty())
	{
		DrainFromEventLoop();
	}
}

void FWebGL2Executor::EnqueueAndWait(TUniqueFunction<void()>&& Work)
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
	FEvent* Done = FPlatformProcess::GetSynchEventFromPool(true);
	Enqueue([Work = MoveTemp(Work), Done]() mutable
	{
		Work();
		Done->Trigger();
	});
	Done->Wait();
	FPlatformProcess::ReturnSynchEventToPool(Done);
}

// ----------------------------------------------------------------------------------------------------------------------
// GL error helper & pixel formats

void WebGL2PrintConsoleLine(const FString& Line)
{
#if PLATFORM_WASM
#if UE_ALLOW_ENGINE_STDIO_OUTPUT
	if (!UE_LOG_ACTIVE(LogWebGL2, Display))
#endif
	{
		FPlatformMisc::LocalPrint(*(TEXT("LogWebGL2: Display: ") + Line + TEXT("\n")));
	}
#endif
	UE_LOG(LogWebGL2, Display, TEXT("%s"), *Line);
}

void WebGL2PrintErrorLine(const FString& Line)
{
#if PLATFORM_WASM
#if UE_ALLOW_ENGINE_STDIO_OUTPUT
	if (!UE_LOG_ACTIVE(LogWebGL2, Error))
#endif
	{
		FPlatformMisc::LocalPrint(*(TEXT("LogWebGL2: Error: ") + Line + TEXT("\n")));
	}
#endif
	UE_LOG(LogWebGL2, Error, TEXT("%s"), *Line);
}

void WebGL2CheckGLErrors(const TCHAR* Where)
{
#if PLATFORM_WASM
	GLenum Err = glGetError();
	if (Err != GL_NO_ERROR)
	{
		int32 Count = GWebGL2ErrorCount.fetch_add(1) + 1;
		if (Count <= 32)
		{
			WebGL2PrintErrorLine(FString::Printf(TEXT("WebGL2 GL error 0x%04x at %s (total %d)"), uint32(Err), Where, Count));
		}
	}
#endif
}

const FWebGL2FormatInfo& WebGL2GetFormat(EPixelFormat Format)
{
	return GWebGL2Formats[FMath::Clamp<int32>(Format, 0, PF_MAX - 1)];
}

void WebGL2SetupPixelFormats()
{
	FMemory::Memzero(GWebGL2Formats, sizeof(GWebGL2Formats));

#if PLATFORM_WASM
	auto Set = [](EPixelFormat PF, GLenum Internal, GLenum Srgb, GLenum UploadFmt, GLenum UploadType,
		bool bRenderable, bool bCompressed = false, bool bDepth = false, bool bStencil = false, bool bInt = false, bool bF32 = false, bool bSignedInt = false)
	{
		FWebGL2FormatInfo& F = GWebGL2Formats[PF];
		F.InternalFormat = Internal;
		F.SrgbInternalFormat = Srgb;
		F.UploadFormat = UploadFmt;
		F.UploadType = UploadType;
		F.bRenderable = bRenderable;
		F.bCompressed = bCompressed;
		F.bDepth = bDepth;
		F.bStencil = bStencil;
		F.bInteger = bInt;
		F.bSignedInteger = bSignedInt;
		F.bFloat32 = bF32;
	};

	const bool bHalfRender = GWebGL2.bColorBufferFloat || GWebGL2.bColorBufferHalfFloat;
	const bool bFloatRender = GWebGL2.bColorBufferFloat;

	// Standard 8-bit formats (PF_B8G8R8A8 stored as GL_RGBA8 with CPU upload swizzle)
	Set(PF_R8G8B8A8, GL_RGBA8, GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, true);
	Set(PF_B8G8R8A8, GL_RGBA8, GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, true);
	GWebGL2Formats[PF_B8G8R8A8].bBGRA8Swizzle = true;
	Set(PF_R8G8B8A8_UINT, GL_RGBA8UI, 0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, true, false, false, false, true);
	Set(PF_R8G8B8A8_SNORM, GL_RGBA8_SNORM, 0, GL_RGBA, GL_BYTE, false);

	Set(PF_G8, GL_R8, 0, GL_RED, GL_UNSIGNED_BYTE, true);
	Set(PF_L8, GL_R8, 0, GL_RED, GL_UNSIGNED_BYTE, true);
	Set(PF_R8, GL_R8, 0, GL_RED, GL_UNSIGNED_BYTE, true);
	Set(PF_R8G8, GL_RG8, 0, GL_RG, GL_UNSIGNED_BYTE, true);
	Set(PF_A8, GL_RGBA8, 0, GL_RGBA, GL_UNSIGNED_BYTE, true);
	GWebGL2Formats[PF_A8].bA8Expand = true;

	// Floating-point & HDR formats
	Set(PF_FloatRGBA, GL_RGBA16F, 0, GL_RGBA, GL_HALF_FLOAT, bHalfRender);
	Set(PF_FloatR11G11B10, GL_R11F_G11F_B10F, 0, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, bFloatRender);
	Set(PF_FloatRGB, GL_R11F_G11F_B10F, 0, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, bFloatRender);
	Set(PF_A2B10G10R10, GL_RGB10_A2, 0, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, true);
	Set(PF_A32B32G32R32F, GL_RGBA32F, 0, GL_RGBA, GL_FLOAT, bFloatRender, false, false, false, false, true);
	Set(PF_R32_FLOAT, GL_R32F, 0, GL_RED, GL_FLOAT, bFloatRender, false, false, false, false, true);
	Set(PF_G32R32F, GL_RG32F, 0, GL_RG, GL_FLOAT, bFloatRender, false, false, false, false, true);
	Set(PF_G16R16F, GL_RG16F, 0, GL_RG, GL_HALF_FLOAT, bHalfRender);
	Set(PF_G16R16F_FILTER, GL_RG16F, 0, GL_RG, GL_HALF_FLOAT, bHalfRender);
	Set(PF_R16F, GL_R16F, 0, GL_RED, GL_HALF_FLOAT, bHalfRender);
	Set(PF_R16F_FILTER, GL_R16F, 0, GL_RED, GL_HALF_FLOAT, bHalfRender);

	// 16-bit normalized emulated via 16-bit half-float (WebGL2 lacks GL_RGBA16)
	Set(PF_A16B16G16R16, GL_RGBA16F, 0, GL_RGBA, GL_HALF_FLOAT, bHalfRender);
	GWebGL2Formats[PF_A16B16G16R16].bUnorm16ToHalf = true;
	Set(PF_G16R16, GL_RG16F, 0, GL_RG, GL_HALF_FLOAT, bHalfRender);
	GWebGL2Formats[PF_G16R16].bUnorm16ToHalf = true;
	Set(PF_G16, GL_R16F, 0, GL_RED, GL_HALF_FLOAT, bHalfRender);
	GWebGL2Formats[PF_G16].bUnorm16ToHalf = true;
	Set(PF_R16G16B16A16_UNORM, GL_RGBA16F, 0, GL_RGBA, GL_HALF_FLOAT, bHalfRender);
	GWebGL2Formats[PF_R16G16B16A16_UNORM].bUnorm16ToHalf = true;
	Set(PF_R16G16B16A16_SNORM, GL_RGBA16F, 0, GL_RGBA, GL_HALF_FLOAT, bHalfRender);
	GWebGL2Formats[PF_R16G16B16A16_SNORM].bSnorm16ToHalf = true;

	// Integer formats
	Set(PF_R8_UINT, GL_R8UI, 0, GL_RED_INTEGER, GL_UNSIGNED_BYTE, true, false, false, false, true);
	Set(PF_R8G8_UINT, GL_RG8UI, 0, GL_RG_INTEGER, GL_UNSIGNED_BYTE, true, false, false, false, true);
	Set(PF_R8_SINT, GL_R8I, 0, GL_RED_INTEGER, GL_BYTE, true, false, false, false, true, false, true);
	Set(PF_R16_UINT, GL_R16UI, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, true, false, false, false, true);
	Set(PF_R16_SINT, GL_R16I, 0, GL_RED_INTEGER, GL_SHORT, true, false, false, false, true, false, true);
	Set(PF_R16G16_UINT, GL_RG16UI, 0, GL_RG_INTEGER, GL_UNSIGNED_SHORT, true, false, false, false, true);
	Set(PF_R16G16_SINT, GL_RG16I, 0, GL_RG_INTEGER, GL_SHORT, true, false, false, false, true, false, true);
	Set(PF_R16G16B16A16_UINT, GL_RGBA16UI, 0, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, true, false, false, false, true);
	Set(PF_R16G16B16A16_SINT, GL_RGBA16I, 0, GL_RGBA_INTEGER, GL_SHORT, true, false, false, false, true, false, true);
	Set(PF_R32_UINT, GL_R32UI, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, true, false, false, false, true);
	Set(PF_R32_SINT, GL_R32I, 0, GL_RED_INTEGER, GL_INT, true, false, false, false, true, false, true);
	Set(PF_R32G32_UINT, GL_RG32UI, 0, GL_RG_INTEGER, GL_UNSIGNED_INT, true, false, false, false, true);
	Set(PF_R32G32B32A32_UINT, GL_RGBA32UI, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, true, false, false, false, true);

	// Depth / stencil formats
	Set(PF_DepthStencil, GL_DEPTH24_STENCIL8, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, true, false, true, true);
	Set(PF_ShadowDepth, GL_DEPTH_COMPONENT32F, 0, GL_DEPTH_COMPONENT, GL_FLOAT, true, false, true, false);
	Set(PF_D24, GL_DEPTH_COMPONENT24, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, true, false, true, false);
	Set(PF_X24_G8, GL_DEPTH24_STENCIL8, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, false, false, false, true);

	// Compressed texture formats (desktop BC / S3TC / RGTC / BPTC, mobile ASTC / ETC2)
	if (GWebGL2.bS3TC)
	{
		Set(PF_DXT1, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, GWebGL2.bS3TCSrgb ? GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT : 0, 0, 0, false, true);
		Set(PF_DXT3, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, GWebGL2.bS3TCSrgb ? GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT : 0, 0, 0, false, true);
		Set(PF_DXT5, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GWebGL2.bS3TCSrgb ? GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT : 0, 0, 0, false, true);
	}
	if (GWebGL2.bRGTC)
	{
		Set(PF_BC4, GL_COMPRESSED_RED_RGTC1_EXT, 0, 0, 0, false, true);
		Set(PF_BC5, GL_COMPRESSED_RED_GREEN_RGTC2_EXT, 0, 0, 0, false, true);
	}
	if (GWebGL2.bBPTC)
	{
		Set(PF_BC6H, GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_EXT, 0, 0, 0, false, true);
		Set(PF_BC7, GL_COMPRESSED_RGBA_BPTC_UNORM_EXT, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM_EXT, 0, 0, false, true);
	}
	if (GWebGL2.bASTC)
	{
		Set(PF_ASTC_4x4, GL_COMPRESSED_RGBA_ASTC_4x4_KHR, GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR, 0, 0, false, true);
		Set(PF_ASTC_6x6, GL_COMPRESSED_RGBA_ASTC_6x6_KHR, GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x6_KHR, 0, 0, false, true);
		Set(PF_ASTC_8x8, GL_COMPRESSED_RGBA_ASTC_8x8_KHR, GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR, 0, 0, false, true);
		Set(PF_ASTC_10x10, GL_COMPRESSED_RGBA_ASTC_10x10_KHR, GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x10_KHR, 0, 0, false, true);
		Set(PF_ASTC_12x12, GL_COMPRESSED_RGBA_ASTC_12x12_KHR, GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x12_KHR, 0, 0, false, true);
	}
	if (GWebGL2.bETC)
	{
		Set(PF_ETC2_RGB, GL_COMPRESSED_RGB8_ETC2, GL_COMPRESSED_SRGB8_ETC2, 0, 0, false, true);
		Set(PF_ETC2_RGBA, GL_COMPRESSED_RGBA8_ETC2_EAC, GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC, 0, 0, false, true);
	}

	for (int32 i = 0; i < PF_MAX; ++i)
	{
		FPixelFormatInfo& Info = GPixelFormats[i];
		const FWebGL2FormatInfo& GL = GWebGL2Formats[i];
		Info.Supported = (GL.InternalFormat != 0);
		const bool bConverted16 = GL.bUnorm16ToHalf || GL.bSnorm16ToHalf;
		Info.PlatformFormat = uint32(GL.InternalFormat) | (bConverted16 ? 0x80000000u : 0u);
		if (Info.Supported)
		{
			EPixelFormatCapabilities Caps = EPixelFormatCapabilities::Texture2D | EPixelFormatCapabilities::Texture3D
				| EPixelFormatCapabilities::TextureCube | EPixelFormatCapabilities::TextureMipmaps
				| EPixelFormatCapabilities::TextureLoad | EPixelFormatCapabilities::TextureSample;
			if (!GL.bInteger && (!GL.bFloat32 || GWebGL2.bFloatLinear))
			{
				Caps |= EPixelFormatCapabilities::TextureFilterable;
			}
			if (GL.bRenderable && !GL.bDepth)
			{
				Caps |= EPixelFormatCapabilities::RenderTarget;
				if (!GL.bInteger && (!GL.bFloat32 || GWebGL2.bFloatBlend))
				{
					Caps |= EPixelFormatCapabilities::TextureBlendable;
				}
			}
			if (GL.bDepth || GL.bStencil)
			{
				Caps |= EPixelFormatCapabilities::DepthStencil;
			}
			if (!GL.bCompressed)
			{
				Caps |= EPixelFormatCapabilities::Buffer | EPixelFormatCapabilities::VertexBuffer
					| EPixelFormatCapabilities::IndexBuffer | EPixelFormatCapabilities::BufferLoad;
			}
			Info.Capabilities = Caps;
		}
		else
		{
			Info.Capabilities = EPixelFormatCapabilities::None;
		}
	}
#endif
}

// ----------------------------------------------------------------------------------------------------------------------
// FWebGL2DynamicRHI lifecycle

FWebGL2DynamicRHI::FWebGL2DynamicRHI()
{
	GWebGL2RHI = this;
}

void FWebGL2DynamicRHI::Init()
{
	GWebGL2Executor.Start();

#if PLATFORM_WASM
	bool bContextOk = false;
	GWebGL2Executor.EnqueueAndWait([&bContextOk]()
	{
		EmscriptenWebGLContextAttributes Attrs;
		emscripten_webgl_init_context_attributes(&Attrs);
		Attrs.majorVersion = 2;
		Attrs.minorVersion = 0;
		Attrs.alpha = GWebGL2CanvasAlpha;
		Attrs.premultipliedAlpha = true;
		Attrs.depth = false;
		Attrs.stencil = false;
		Attrs.antialias = false;
		Attrs.preserveDrawingBuffer = false;
		Attrs.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
		Attrs.failIfMajorPerformanceCaveat = false;
		Attrs.enableExtensionsByDefault = false;

		GWebGL2.Context = emscripten_webgl_create_context(WebGL2GetCanvasSelector(), &Attrs);
		if (GWebGL2.Context <= 0)
		{
			UE_LOG(LogWebGL2, Error, TEXT("WebGL2: emscripten_webgl_create_context(%hs) failed (%d)"), WebGL2GetCanvasSelector(), int32(GWebGL2.Context));
			return;
		}
		emscripten_webgl_make_context_current(GWebGL2.Context);

		// Enable extensions
		GWebGL2.bColorBufferFloat = emscripten_webgl_enable_extension(GWebGL2.Context, "EXT_color_buffer_float") != 0;
		GWebGL2.bColorBufferHalfFloat = emscripten_webgl_enable_extension(GWebGL2.Context, "EXT_color_buffer_half_float") != 0;
		GWebGL2.bFloatLinear = emscripten_webgl_enable_extension(GWebGL2.Context, "OES_texture_float_linear") != 0;
		GWebGL2.bFloatBlend = emscripten_webgl_enable_extension(GWebGL2.Context, "EXT_float_blend") != 0;
		GWebGL2.bS3TC = emscripten_webgl_enable_extension(GWebGL2.Context, "WEBGL_compressed_texture_s3tc") != 0;
		GWebGL2.bS3TCSrgb = emscripten_webgl_enable_extension(GWebGL2.Context, "WEBGL_compressed_texture_s3tc_srgb") != 0;
		GWebGL2.bRGTC = emscripten_webgl_enable_extension(GWebGL2.Context, "EXT_texture_compression_rgtc") != 0;
		GWebGL2.bBPTC = emscripten_webgl_enable_extension(GWebGL2.Context, "EXT_texture_compression_bptc") != 0;
		GWebGL2.bASTC = emscripten_webgl_enable_extension(GWebGL2.Context, "WEBGL_compressed_texture_astc") != 0;
		GWebGL2.bETC = emscripten_webgl_enable_extension(GWebGL2.Context, "WEBGL_compressed_texture_etc") != 0;
		GWebGL2.bAniso = emscripten_webgl_enable_extension(GWebGL2.Context, "EXT_texture_filter_anisotropic") != 0;

		const char* RendererCStr = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
		const char* VendorCStr = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
		GWebGL2.RendererName = RendererCStr ? UTF8_TO_TCHAR(RendererCStr) : TEXT("WebGL2");
		GWebGL2.VendorName = VendorCStr ? UTF8_TO_TCHAR(VendorCStr) : TEXT("WebGL2");

		glGetIntegerv(GL_MAX_TEXTURE_SIZE, &GWebGL2.MaxTextureSize);
		glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &GWebGL2.Max3DTextureSize);
		glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &GWebGL2.MaxArrayLayers);
		glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &GWebGL2.MaxColorAttachments);
		glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &GWebGL2.MaxCombinedTextureUnits);
		glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &GWebGL2.MaxUniformBufferBindings);
		glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &GWebGL2.MaxVertexAttribs);
		glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &GWebGL2.UniformBufferOffsetAlignment);
		if (GWebGL2.bAniso)
		{
			glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &GWebGL2.MaxAniso);
		}
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		WebGL2CheckGLErrors(TEXT("Init"));
		bContextOk = true;
	});

	if (!bContextOk)
	{
		GWebGL2ContextReady = false;
#if UE_WASM_NO_PTHREAD
		UE_LOG(LogWebGL2, Error, TEXT("WebGL2RHI: failed to initialize WebGL2 context on %hs"), WebGL2GetCanvasSelector());
		return;
#else
		UE_LOG(LogWebGL2, Fatal, TEXT("WebGL2RHI: failed to initialize WebGL2 context on %hs"), WebGL2GetCanvasSelector());
		return;
#endif
	}
	GWebGL2ContextReady = true;
#endif

	const EShaderPlatform ShaderPlatform = FDataDrivenShaderPlatformInfo::GetShaderPlatformFromName(FName(TEXT("SP_WEBGL2")));
	if (ShaderPlatform == SP_NumPlatforms)
	{
		UE_LOG(LogWebGL2, Fatal, TEXT("WebGL2RHI: SP_WEBGL2 shader platform is not registered in DataDrivenPlatformInfo.ini"));
		return;
	}

	GMaxRHIFeatureLevel = ERHIFeatureLevel::ES3_1;
	GMaxRHIShaderPlatform = ShaderPlatform;
	for (int32 Level = 0; Level < ERHIFeatureLevel::Num; ++Level)
	{
		GShaderPlatformForFeatureLevel[Level] = SP_NumPlatforms;
	}
	GShaderPlatformForFeatureLevel[ERHIFeatureLevel::ES3_1] = ShaderPlatform;

	WebGL2SetupPixelFormats();

	// Apply safe WebGL2 (no-compute) mobile forward CVars at device-profile priority so TAA/GPU particles/occlusion
	// never require compute shaders on OpenGL ES 3.0.
	auto SetCVarIfLower = [](const TCHAR* Name, int32 Value)
	{
		if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name))
		{
			if ((uint32(CVar->GetFlags()) & ECVF_SetByMask) <= uint32(ECVF_SetByDeviceProfile))
			{
				CVar->Set(Value, ECVF_SetByDeviceProfile);
			}
		}
	};
	SetCVarIfLower(TEXT("fx.NiagaraAllowGPUParticles"), 0);
	SetCVarIfLower(TEXT("r.AllowOcclusionQueries"), 0);
	SetCVarIfLower(TEXT("r.SkinCache.Mode"), 0); // Inline vertex-shader skinning (no compute SkinCache)
	SetCVarIfLower(TEXT("r.GPUSkin.BoneTransformAllocationMode"), 0); // Per-VF BoneMatrices (no compute SkinningSceneExtension)
	SetCVarIfLower(TEXT("r.Mobile.AntiAliasing"), 1); // FXAA (pure pixel shader, no compute TAA)
	SetCVarIfLower(TEXT("r.AntiAliasingMethod"), 1);
	SetCVarIfLower(TEXT("r.Mobile.ShadingPath"), 0);  // Forward
	SetCVarIfLower(TEXT("r.Mobile.LightFunctionAtlas"), 0);
	SetCVarIfLower(TEXT("r.EyeAdaptation.MethodOverride"), 2); // Manual fixed exposure (no compute histogram)
	SetCVarIfLower(TEXT("r.Streaming.PoolSize"), 192);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SetCVarIfLower(TEXT("r.pso.EnableAsyncCacheConsolidation"), 0);
	}

	// Engine RHI capabilities
	GRHIAdapterName = GWebGL2.RendererName;
	GRHIVendorId = GWebGL2.VendorId;
	GRHISupportsRHIThread = false;
	GRHINeedsExtraDeletionLatency = true;
	GRHISupportsParallelRHIExecute = false;
	GRHISupportsMultithreadedResources = true;
	GRHISupportsAsyncTextureCreation = false;
	GRHISupportsFirstInstance = true;
	GRHISupportsDynamicResolution = false;
	GSupportsShaderFramebufferFetch = false;
	GSupportsDepthBoundsTest = false;
	GSupportsTimestampRenderQueries = false;
	GSupportsVolumeTextureRendering = false;
	GRHISupportsExactOcclusionQueries = false;
	GRHISupportsTextureStreaming = false; // WebGL2 lacks GPU-to-GPU compressed mip copies for streaming reallocations
	GRHIRequiresWholeBlockTextureSizes = true;
	GRHISupportsMSAADepthSampleAccess = false;
	GSupportsRenderTargetFormat_PF_FloatRGBA = GWebGL2.bColorBufferFloat || GWebGL2.bColorBufferHalfFloat;
	GSupportsRenderTargetFormat_PF_G8 = true;
	GMaxTextureDimensions = FMath::Min(GWebGL2.MaxTextureSize, 8192);
	GMaxTextureMipCount = FMath::Min<int32>(MAX_TEXTURE_MIP_COUNT, FPlatformMath::CeilLogTwo(GMaxTextureDimensions) + 1);
	GMaxCubeTextureDimensions = FMath::Min(GWebGL2.MaxTextureSize, 4096);
	GMaxVolumeTextureDimensions = FMath::Min(GWebGL2.Max3DTextureSize, 2048);
	GMaxTextureArrayLayers = FMath::Min(GWebGL2.MaxArrayLayers, 256);
	GMaxComputeDispatchDimension = 0;
	GMaxWorkGroupInvocations = 0;
	GRHIGlobals.NeedsShaderUnbinds = false;

	Context = new FWebGL2CommandContext();
	FRenderResource::InitPreRHIResources();
	GIsRHIInitialized = true;

	static constexpr UE::RHI::GPUProfiler::FQueue Queue(UE::RHI::GPUProfiler::FQueue::EType::Graphics, 0, 0);
	UE::RHI::GPUProfiler::InitializeQueues(MakeConstArrayView(&Queue, 1));

	WebGL2PrintConsoleLine(FString::Printf(TEXT("WebGL2 tier: webgl2 (shader platform %s; renderer '%s'; floatRT=%d halfRT=%d floatLin=%d s3tc=%d rgtc=%d bptc=%d astc=%d etc=%d maxTex=%d maxUbo=%d maxTexUnits=%d)"),
		*LexToString(GMaxRHIShaderPlatform), *GWebGL2.RendererName,
		GWebGL2.bColorBufferFloat ? 1 : 0, GWebGL2.bColorBufferHalfFloat ? 1 : 0, GWebGL2.bFloatLinear ? 1 : 0,
		GWebGL2.bS3TC ? 1 : 0, GWebGL2.bRGTC ? 1 : 0, GWebGL2.bBPTC ? 1 : 0, GWebGL2.bASTC ? 1 : 0, GWebGL2.bETC ? 1 : 0,
		GWebGL2.MaxTextureSize, GWebGL2.MaxUniformBufferBindings, GWebGL2.MaxCombinedTextureUnits));

#if PLATFORM_WASM
#if UE_WASM_NO_PTHREAD
	WebGL2TellPageTier();
#else
	emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
		[](void*) { WebGL2TellPageTier(); }, nullptr);
#endif
#endif
}

void FWebGL2DynamicRHI::Shutdown()
{
	GWebGL2ContextReady = false;
	GWebGL2Executor.EnqueueAndWait([]()
	{
		WebGL2ShutdownExecState();
#if PLATFORM_WASM
		if (GWebGL2.Context > 0)
		{
			emscripten_webgl_destroy_context(GWebGL2.Context);
			GWebGL2.Context = 0;
		}
#endif
	});
	GIsRHIInitialized = false;
	GWebGL2Executor.Stop();
	delete Context;
	Context = nullptr;
	GWebGL2RHI = nullptr;
}

void FWebGL2DynamicRHI::RHIBlockUntilGPUIdle()
{
	if (!GIsRHIInitialized || GWebGL2Executor.IsStopped())
	{
		return;
	}
	GWebGL2Executor.EnqueueAndWait([]()
	{
#if PLATFORM_WASM
		if (GWebGL2.Context > 0)
		{
			glFinish();
		}
#endif
	});
}

FDynamicRHI::FRHIFinalizeContextsResult FWebGL2DynamicRHI::RHIFinalizeContexts(FRHIFinalizeContextsArgs&& Args)
{
	return {};
}

void FWebGL2DynamicRHI::RHIEndFrame(const FRHIEndFrameArgs& Args)
{
	// Nothing extra required; WebGL2 presents inside RHIEndDrawingViewport.
}

// ----------------------------------------------------------------------------------------------------------------------
// Module registration

bool FWebGL2DynamicRHIModule::IsSupported()
{
	return IsSupported(ERHIFeatureLevel::ES3_1);
}

bool FWebGL2DynamicRHIModule::IsSupported(ERHIFeatureLevel::Type RequestedFeatureLevel)
{
	if (RequestedFeatureLevel > ERHIFeatureLevel::ES3_1)
	{
		return false;
	}
#if PLATFORM_WASM
#if UE_WASM_NO_PTHREAD
	return WebGL2HasContextSupport() != 0;
#else
	bool bSupported = false;
	if (emscripten_is_main_runtime_thread())
	{
		bSupported = WebGL2HasContextSupport() != 0;
	}
	else
	{
		FEvent* Done = FPlatformProcess::GetSynchEventFromPool(true);
		struct FProbe { bool* Out; FEvent* Done; } Probe{ &bSupported, Done };
		emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Arg)
			{
				FProbe* P = static_cast<FProbe*>(Arg);
				*P->Out = WebGL2HasContextSupport() != 0;
				P->Done->Trigger();
			}, &Probe);
		Done->Wait();
		FPlatformProcess::ReturnSynchEventToPool(Done);
	}
	return bSupported;
#endif
#else
	return false;
#endif
}

FDynamicRHI* FWebGL2DynamicRHIModule::CreateRHI(ERHIFeatureLevel::Type RequestedFeatureLevel)
{
	return new FWebGL2DynamicRHI();
}

IMPLEMENT_MODULE(FWebGL2DynamicRHIModule, WebGL2RHI);
