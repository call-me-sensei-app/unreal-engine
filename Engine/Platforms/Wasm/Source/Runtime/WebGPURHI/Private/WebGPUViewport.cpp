// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Viewports, the back buffer and present.

#include "WebGPUViewport.h"
#include "RHICommandList.h"
#include "Misc/CommandLine.h"
#include "WebGPUQueries.h"
#include "WebGPUBindGroups.h"
#include "Misc/ScopeExit.h"
#if PLATFORM_WASM
#include <emscripten/em_asm.h>
#endif
#if PLATFORM_WINDOWS
// GetModuleHandleW (the surface's HINSTANCE); the adaptive unity build no longer brings it from WebGPUCommands.cpp
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

using namespace UE::WebGPU;

namespace
{
	FAnsiString GWebGPUCanvasSelector("#canvas");
	bool GWebGPUCanvasAlpha = false;
}

void WebGPUSetCanvasSelector(const ANSICHAR* Selector)
{
	GWebGPUCanvasSelector = (Selector && Selector[0]) ? FAnsiString(Selector) : FAnsiString("#canvas");
}

void WebGPUSetCanvasAlpha(bool bPremultipliedAlpha)
{
	GWebGPUCanvasAlpha = bPremultipliedAlpha;
}

#if PLATFORM_WASM
EM_JS(int, WebGPUQueryPreferredCanvasRGBA, (), {
	try {
		return (typeof navigator !== 'undefined' && navigator.gpu && navigator.gpu.getPreferredCanvasFormat && navigator.gpu.getPreferredCanvasFormat() === 'rgba8unorm') ? 1 : 0;
	} catch (e) {
		return 0;
	}
});
#endif

namespace
{
	/**
	 * The back buffer's format. Wasm: the canvas's preferred format (navigator.gpu.getPreferredCanvasFormat(); the first of
	 * emdawnwebgpu's surface formats), rgba8unorm on some systems (Chrome on Linux and Android), where a bgra8unorm canvas costs
	 * the compositor a conversion and Chrome warns. The back buffer takes the same format, so the canvas copy cannot swap red
	 * and blue; the back-buffer readbacks (RHIReadSurfaceData, RHICopyTexture into a readback texture) read either order. Paired
	 * runs of a Lyra map in Chrome on Linux: mobile tier frame rate +6.5 % and 95th-percentile frame interval -8.6 %, desktop
	 * tier +1.9 % and -5.9 %, same colours. -WebGPUCanvasBGRA keeps bgra8unorm. Natively: bgra8unorm.
	 */
	EPixelFormat BackBufferPixelFormat()
	{
		static const EPixelFormat Format = []()
		{
			EPixelFormat Out = PF_B8G8R8A8;
#if PLATFORM_WASM
			if (!FParse::Param(FCommandLine::Get(), TEXT("WebGPUCanvasBGRA")))
			{
				if (GWebGPU.Adapter)
				{
					GWebGPUExecutor.EnqueueAndWait([&Out]()
					{
						WGPUSurfaceCapabilities Capabilities = WGPU_SURFACE_CAPABILITIES_INIT;
						// emdawnwebgpu reads only the preferred format (the surface and adapter are not used)
						if (wgpuSurfaceGetCapabilities(nullptr, GWebGPU.Adapter, &Capabilities) == WGPUStatus_Success && Capabilities.formatCount > 0)
						{
							Out = Capabilities.formats[0] == WGPUTextureFormat_RGBA8Unorm ? PF_R8G8B8A8 : PF_B8G8R8A8;
							wgpuSurfaceCapabilitiesFreeMembers(Capabilities);
						}
					});
				}
				else
				{
					Out = WebGPUQueryPreferredCanvasRGBA() ? PF_R8G8B8A8 : PF_B8G8R8A8;
				}
			}
#endif
			UE_LOG(LogWebGPU, Display, TEXT("WebGPU back buffer format: %s"), GPixelFormats[Out].Name);
			return Out;
		}();
		return Format;
	}
}

// ----------------------------------------------------------------------------------------------------------------------
// Viewports and present

#if PLATFORM_WASM
/**
 * Executor, at a command boundary only (a viewport's resize or destruction): the offscreen back buffer goes, as a released
 * texture does. A pass held open for merging ends first, and the cached bind groups that bind its view are forgotten, so a new
 * view that reuses the handle never matches them.
 */
static void ReleaseOffscreen(WGPUTexture Texture, WGPUTextureView View)
{
	if (View)
	{
		UE::WebGPU::EndPassIfHeld();
		UE::WebGPU::ForgetBindGroupsUsing(View);
		wgpuTextureViewRelease(View);
	}
	if (Texture)
	{
		WebGPUDeferDestroy(Texture);   // destroyed after the next submit, as every texture the RHI owns (not left to a JS GC)
	}
}
#endif

FWebGPUViewport::~FWebGPUViewport()
{
	// The executor's work for this viewport (its presents, the draws into its back buffer, the first surface configure) points
	// at it without a reference, so a resize after FlushRenderingCommands finds only the owner's reference (SlateRHIRenderer
	// checks it) although that work may still be queued: on the web a present waits on the browser main thread for the next
	// browser frame. The work queued before this point runs before the viewport goes away (the queue is FIFO).
	if (GIsRHIInitialized)
	{
		GWebGPUExecutor.EnqueueAndWait([]() {});
	}
	WGPUSurface Handle = Surface;
	if (Handle)
	{
		GWebGPUExecutor.Enqueue([Handle]() { wgpuSurfaceRelease(Handle); });
	}
#if PLATFORM_WASM
	if (Offscreen)
	{
		GWebGPUExecutor.Enqueue([Texture = Offscreen, View = OffscreenView]() { ReleaseOffscreen(Texture, View); });
	}
#endif
}

void FWebGPUViewport::ConfigureSurface()
{
	if (!Surface)
	{
		WGPUSurfaceDescriptor Desc = WGPU_SURFACE_DESCRIPTOR_INIT;
#if PLATFORM_WINDOWS
		WGPUSurfaceSourceWindowsHWND Source = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
		Source.hinstance = GetModuleHandleW(nullptr);
		Source.hwnd = WindowHandle;
		Desc.nextInChain = &Source.chain;
#elif PLATFORM_WASM
		WGPUEmscriptenSurfaceSourceCanvasHTMLSelector Source = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
		Source.selector = WebGPUString(*GWebGPUCanvasSelector);
		Desc.nextInChain = &Source.chain;
#endif
		Surface = wgpuInstanceCreateSurface(GWebGPUExecutor.Instance, &Desc);
#if PLATFORM_WASM
		// On an rgba8unorm system (the browser's preferred canvas format) the canvas takes the back buffer's format, so the
		// offscreen copy into it stays a same-format copy
		if (BackBufferPixelFormat() == PF_R8G8B8A8)
		{
			SurfaceFormat = WGPUTextureFormat_RGBA8Unorm;
		}
		else if (!GWebGPU.Adapter)
		{
			SurfaceFormat = WGPUTextureFormat_BGRA8Unorm;
		}
		else
#endif
		{
		WGPUSurfaceCapabilities Capabilities = WGPU_SURFACE_CAPABILITIES_INIT;
		if (wgpuSurfaceGetCapabilities(Surface, GWebGPU.Adapter, &Capabilities) == WGPUStatus_Success && Capabilities.formatCount > 0)
		{
			SurfaceFormat = Capabilities.formats[0];
			// bgra8unorm whenever it is offered, in the browser too (with the preferred format, rgba8unorm on Linux, every frame
			// showed red and blue swapped on Linux Chrome while Windows Chrome drew rgba8unorm right, 0 errors, so the swap is
			// past the RHI). -WebGPUSurfaceRGBA takes rgba8unorm when offered, to test that path.
			static const bool bForceRGBA = FParse::Param(FCommandLine::Get(), TEXT("WebGPUSurfaceRGBA"));
			const WGPUTextureFormat Wanted = bForceRGBA ? WGPUTextureFormat_RGBA8Unorm : WGPUTextureFormat_BGRA8Unorm;
			for (size_t Index = 0; Index < Capabilities.formatCount; ++Index)
			{
				if (Capabilities.formats[Index] == Wanted)
				{
					SurfaceFormat = Wanted;
				}
			}
			UE_LOGF(LogWebGPU, Display, "WebGPU surface format %d (%d offered)", int32(SurfaceFormat), int32(Capabilities.formatCount));
			wgpuSurfaceCapabilitiesFreeMembers(Capabilities);
		}
		}
	}
	WGPUSurfaceConfiguration Config = WGPU_SURFACE_CONFIGURATION_INIT;
	Config.device = GWebGPU.Device;
	Config.format = SurfaceFormat;
	Config.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
#if !PLATFORM_WASM
	// Natively the surface texture is the back buffer itself (the web build renders to an offscreen texture that has TextureBinding),
	// so passes that sample the back buffer (e.g. Lyra's front end) need TextureBinding or every frame's bind group is invalid.
	{
		WGPUSurfaceCapabilities Capabilities = WGPU_SURFACE_CAPABILITIES_INIT;
		if (wgpuSurfaceGetCapabilities(Surface, GWebGPU.Adapter, &Capabilities) == WGPUStatus_Success)
		{
			if (Capabilities.usages & WGPUTextureUsage_TextureBinding)
			{
				Config.usage |= WGPUTextureUsage_TextureBinding;
			}
			wgpuSurfaceCapabilitiesFreeMembers(Capabilities);
		}
	}
#endif
	Config.width = SizeX;
	Config.height = SizeY;
	Config.alphaMode = GWebGPUCanvasAlpha ? WGPUCompositeAlphaMode_Premultiplied : WGPUCompositeAlphaMode_Opaque;
	Config.presentMode = WGPUPresentMode_Fifo;
	wgpuSurfaceConfigure(Surface, &Config);
	bConfigured = true;
}

#if PLATFORM_WASM
WGPUTextureView FWebGPUViewport::AcquireOffscreenView()
{
	AcquireCurrentTexture();
	return OffscreenView;
}

void FWebGPUViewport::PresentOffscreen()
{
	if (!Offscreen)
	{
		return;
	}
	if (!bConfigured)
	{
		ConfigureSurface();
	}
	WGPUSurfaceTexture SurfaceTexture = WGPU_SURFACE_TEXTURE_INIT;
	wgpuSurfaceGetCurrentTexture(Surface, &SurfaceTexture);
	if (!SurfaceTexture.texture || (SurfaceTexture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal
		&& SurfaceTexture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal))
	{
		UE_LOG(LogWebGPU, Warning, TEXT("getCurrentTexture: status %d, texture %p"), int32(SurfaceTexture.status), SurfaceTexture.texture);
	}
	else if (wgpuTextureGetWidth(SurfaceTexture.texture) == OffscreenX && wgpuTextureGetHeight(SurfaceTexture.texture) == OffscreenY)
	{
		WGPUCommandEncoder Encoder = wgpuDeviceCreateCommandEncoder(GWebGPU.Device, nullptr);
		WGPUTexelCopyTextureInfo From = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		From.texture = Offscreen;
		WGPUTexelCopyTextureInfo To = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
		To.texture = SurfaceTexture.texture;
		const WGPUExtent3D Size = { OffscreenX, OffscreenY, 1 };
		wgpuCommandEncoderCopyTextureToTexture(Encoder, &From, &To, &Size);
		WGPUCommandBuffer Commands = wgpuCommandEncoderFinish(Encoder, nullptr);
		wgpuQueueSubmit(GWebGPU.Queue, 1, &Commands);
		wgpuCommandBufferRelease(Commands);
		wgpuCommandEncoderRelease(Encoder);
#if PLATFORM_WASM
		// frame 1 presents before
		// anything drew into the back buffer (no Offscreen yet, so no canvas texture), so the page's cover waits for this, the
		// first frame copied to the canvas
		static bool bFirstCanvasFrame = false;
		if (!bFirstCanvasFrame)
		{
			bFirstCanvasFrame = true;
			UE_LOG(LogWebGPU, Display, TEXT("FIRST_CANVAS_FRAME %ux%u"), OffscreenX, OffscreenY);
			MAIN_THREAD_ASYNC_EM_ASM({ if (typeof window !== 'undefined') window.dispatchEvent(new Event('ue-first-canvas-frame')); });
		}
#endif
	}
	if (SurfaceTexture.texture)
	{
		wgpuTextureRelease(SurfaceTexture.texture);
	}
}
#endif

WGPUTexture FWebGPUViewport::AcquireCurrentTexture()
{
#if PLATFORM_WASM
	// Made at the viewport's size when first used; a resize releases it (RHIResizeViewport), so this never ends passes or
	// forgets groups in the middle of another command
	if (!Offscreen)
	{
		WGPUTextureDescriptor Desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
		Desc.label = WebGPUString("BackBuffer");
		Desc.size = { SizeX, SizeY, 1 };
		Desc.format = SurfaceFormat;
		Desc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst | WGPUTextureUsage_TextureBinding;
		Offscreen = wgpuDeviceCreateTexture(GWebGPU.Device, &Desc);
		OffscreenView = wgpuTextureCreateView(Offscreen, nullptr);
		OffscreenX = SizeX;
		OffscreenY = SizeY;
	}
	return Offscreen;
#else
	if (!CurrentTexture)
	{
		if (!bConfigured)
		{
			ConfigureSurface();
		}
		WGPUSurfaceTexture SurfaceTexture = WGPU_SURFACE_TEXTURE_INIT;
		wgpuSurfaceGetCurrentTexture(Surface, &SurfaceTexture);
		CurrentTexture = SurfaceTexture.texture;
		if (!CurrentTexture || (SurfaceTexture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal
			&& SurfaceTexture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal))
		{
			UE_LOG(LogWebGPU, Warning, TEXT("getCurrentTexture: status %d, texture %p"), int32(SurfaceTexture.status), CurrentTexture);
		}
	}
	return CurrentTexture;
#endif
}

uint32 WebGPUBackBufferFormat()
{
	return uint32(BackBufferPixelFormat() == PF_R8G8B8A8 ? WGPUTextureFormat_RGBA8Unorm : WGPUTextureFormat_BGRA8Unorm);
}

FViewportRHIRef FWebGPUDynamicRHI::RHICreateViewport(void* WindowHandle, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat)
{
	FWebGPUViewport* Viewport = new FWebGPUViewport();
	Viewport->WindowHandle = WindowHandle;
	Viewport->SizeX = SizeX;
	Viewport->SizeY = SizeY;
	const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("BackBuffer"), SizeX, SizeY, BackBufferPixelFormat())
		.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::Presentable)
		.SetClearValue(GWebGPUCanvasAlpha ? FClearValueBinding::Transparent : FClearValueBinding::Black)
		.SetInitialState(ERHIAccess::Present);
	Viewport->BackBuffer = new FWebGPUTexture(Desc);
	Viewport->BackBuffer->bIsBackBuffer = true;
	Viewport->BackBuffer->Viewport = Viewport;
	GWebGPUExecutor.Enqueue([Viewport]() { Viewport->ConfigureSurface(); });   // no reference: see ~FWebGPUViewport
	return Viewport;
}

void FWebGPUDynamicRHI::RHIResizeViewport(FRHIViewport* ViewportRHI, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat)
{
	FWebGPUViewport* Viewport = static_cast<FWebGPUViewport*>(ViewportRHI);
	if (Viewport->bConfigured && Viewport->SizeX == SizeX && Viewport->SizeY == SizeY)
	{
		return;
	}
	GWebGPUExecutor.EnqueueAndWait([Viewport, SizeX, SizeY]()
	{
#if PLATFORM_WASM
		if (Viewport->Offscreen && (Viewport->OffscreenX != SizeX || Viewport->OffscreenY != SizeY))
		{
			ReleaseOffscreen(Viewport->Offscreen, Viewport->OffscreenView);   // a command boundary: no RHI pass is open
			Viewport->Offscreen = nullptr;
			Viewport->OffscreenView = nullptr;
		}
#endif
		Viewport->SizeX = SizeX;
		Viewport->SizeY = SizeY;
		Viewport->ConfigureSurface();
	});
	const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("BackBuffer"), SizeX, SizeY, BackBufferPixelFormat())
		.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::Presentable)
		.SetClearValue(GWebGPUCanvasAlpha ? FClearValueBinding::Transparent : FClearValueBinding::Black)
		.SetInitialState(ERHIAccess::Present);
	Viewport->BackBuffer = new FWebGPUTexture(Desc);
	Viewport->BackBuffer->bIsBackBuffer = true;
	Viewport->BackBuffer->Viewport = Viewport;
}

FTextureRHIRef FWebGPUDynamicRHI::RHIGetViewportBackBuffer(FRHIViewport* ViewportRHI)
{
	return TRefCountPtr<FRHITexture>(static_cast<FWebGPUViewport*>(ViewportRHI)->BackBuffer.GetReference());
}

void FWebGPUDynamicRHI::RHIEndDrawingViewport(FRHICommandListImmediate& RHICmdList, FRHIViewport* ViewportRHI, const FRHIPresentArgs& PresentArgs)
{
	FWebGPUViewport* Viewport = static_cast<FWebGPUViewport*>(ViewportRHI);
	const uint64 Frame = Viewport->FramesSubmitted.fetch_add(1) + 1;
	if (Frame <= 3 || Frame % 120 == 0)
	{
		UE_LOG(LogWebGPU, Display, TEXT("end drawing viewport: frame %llu submitted, %llu presented; waits since the last line: %s"), Frame,
			Viewport->FramesPresented.load(), *GWebGPUWaitStats.TakeSummary());
	}
	// UE calls this on the render thread while the frame's last commands may still be recorded in RHICmdList, not yet
	// executed into the context. The submit and the present run as a command of the list, after them: enqueued straight to the
	// executor, the present could copy the back buffer to the canvas before them (Chrome, the SM5 tier without a script: the HUD
	// pass came after the present, so the canvas never showed the HUD, and the next frame's tonemap cleared it).
	// The back buffer is captured here: RHIResizeViewport replaces Viewport->BackBuffer on the calling thread
	RHICmdList.EnqueueLambda(TEXT("WebGPU present"), [this, Keep = TRefCountPtr<FWebGPUViewport>(Viewport), BackBuffer = Viewport->BackBuffer, Frame](FRHICommandListBase&)
	{
		Context->Flush();
		GWebGPUExecutor.Enqueue([Target = Keep.GetReference(), BackBuffer, Frame]() mutable   // no reference: see ~FWebGPUViewport
		{
			// the back buffer can be the last reference (RHIResizeViewport replaces Viewport->BackBuffer): handed back although
			// exception 1 of DeferReleaseResource's rule (WebGPUBindGroups.h) would allow dropping it
			ON_SCOPE_EXIT { DeferRelease(BackBuffer); };
			if (Frame <= 3 || Frame % 120 == 0)
			{
				UE_LOG(LogWebGPU, Display, TEXT("present frame %llu (%ux%u)"), Frame, Target->SizeX, Target->SizeY);
			}
#if PLATFORM_WASM
			Target->PresentOffscreen(); // the browser presents the canvas texture when this main-thread task returns
#endif
			if (Target->CurrentTexture)
			{
				wgpuSurfacePresent(Target->Surface);
				if (BackBuffer && BackBuffer->DefaultView)
				{
					wgpuTextureViewRelease(BackBuffer->DefaultView);
					BackBuffer->DefaultView = nullptr;
				}
				wgpuTextureRelease(Target->CurrentTexture);
				Target->CurrentTexture = nullptr;
			}
			Target->FramesPresented.store(Frame);
			UE::WebGPU::OnFramePresented(Frame);   // timestamp sets carry the executor's frame
			// the frame is complete when the queue has done its work; the render thread paces on that, so the CPU cannot run
			// ahead of the GPU while Dawn holds every queued frame's uploads and descriptor heaps (c3-2/c3-3's device losses)
			GWebGPUExecutor.BeginAsync();
			WGPUQueueWorkDoneCallbackInfo Callback = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
			Callback.mode = WebGPUExecutorCallbackMode();   // runs on the executor (WebGPUPrivate.h)
			struct FDone { TSharedRef<std::atomic<uint64>, ESPMode::ThreadSafe> Completed; uint64 Frame; double PresentedAt; };
			Callback.userdata1 = new FDone{ Target->FramesCompleted, Frame, FPlatformTime::Seconds() };
			Callback.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void* User1, void*)
			{
				FDone* Held = static_cast<FDone*>(User1);
				const uint64 Done = Held->Frame;
				std::atomic<uint64>& Completed = *Held->Completed;
				uint64 Seen = Completed.load();
				while (Seen < Done && !Completed.compare_exchange_weak(Seen, Done)) {}
				// Present to work-done latency
				const uint64 Us = uint64((FPlatformTime::Seconds() - Held->PresentedAt) * 1.0e6);
				GWebGPUWaitStats.DoneCount.fetch_add(1);
				GWebGPUWaitStats.DoneSumMicros.fetch_add(Us);
				uint64 Max = GWebGPUWaitStats.DoneMaxMicros.load();
				while (Us > Max && !GWebGPUWaitStats.DoneMaxMicros.compare_exchange_weak(Max, Us)) {}
#if !UE_BUILD_SHIPPING
				GWebGPUWaitStats.DoneTotalCount.fetch_add(1, std::memory_order_relaxed);
				GWebGPUWaitStats.DoneTotalMicros.fetch_add(Us, std::memory_order_relaxed);
#endif
				delete Held;
				GWebGPUExecutor.EndAsync();
			};
			wgpuQueueOnSubmittedWorkDone(GWebGPU.Queue, Callback);
#if !(defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD)
			GWebGPUExecutor.YieldAfterCurrent();
#endif
		});
	});
#if defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD
	RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);
#else
	// At most two frames in flight: presented and, unless -WebGPUNoGpuPacing (the old bound, for A/B runs), GPU-complete.
	// (A measured run on an NVIDIA L4: Chrome on Linux fires onSubmittedWorkDone 50-67 ms after a
	// present with 3 ms of GPU work, so the GPU bound held frames at 40 ms p95; without it frame p95 was 8.35 ms but the lag
	// grew to 14 frames): the GPU-complete bound allows -WebGPUGpuPacingSlack=<n> frames past completion (Wasm 4, native 0:
	// natively the executor runs a work-done callback within about 1 ms plus the longest closure (or the executor loop's 1 ms
	// idle wait) of the GPU finishing, as it pumps events between closures and right after each present,
	// FWebGPUExecutor::PumpEvents), so frames pace on presents and
	// the GPU lag stays bounded. 4 won a sweep of the values
	// (a measured run: p50 11.8, p95 31.6, p99 45.3 ms, 9.2 frames over 100 ms a minute; 6 was 12.9, 35.9, 47.7, 14.5)
	static const bool bNoGpuPacing = FParse::Param(FCommandLine::Get(), TEXT("WebGPUNoGpuPacing"));
	static const uint64 GpuSlack = []()
	{
		int32 Slack = PLATFORM_WASM ? 4 : 0;
		FParse::Value(FCommandLine::Get(), TEXT("WebGPUGpuPacingSlack="), Slack);
		UE_LOG(LogWebGPU, Display, TEXT("WebGPU frame pacing: %s"), bNoGpuPacing ? TEXT("presents only (-WebGPUNoGpuPacing)") : *FString::Printf(TEXT("presents, and GPU completion plus %d frames"), FMath::Max(Slack, 0)));
		return uint64(FMath::Max(Slack, 0));
	}();
	auto Retired = [Viewport]()
	{
		const uint64 Presented = Viewport->FramesPresented.load();
		return bNoGpuPacing ? Presented : FMath::Min(Presented, Viewport->FramesCompleted->load() + GpuSlack);
	};
	{
		const uint64 Presented = Viewport->FramesPresented.load(), Completed = Viewport->FramesCompleted->load();
		GWebGPUWaitStats.GpuLag.store(Presented > Completed ? Presented - Completed : 0);
		const uint64 Submitted = Viewport->FramesSubmitted.load();
		GWebGPUWaitStats.LagFrames.fetch_add(1);
		GWebGPUWaitStats.LagUnpresented.fetch_add(Submitted > Presented ? Submitted - Presented : 0);
		GWebGPUWaitStats.LagIncomplete.fetch_add(Presented > Completed ? Presented - Completed : 0);
	}
	if (Viewport->FramesSubmitted.load() > Retired() + 2)
	{
		check(!GWebGPUExecutor.IsExecutorThread());   // the executor delivers the work-done callbacks this waits for: it would deadlock
		FWebGPUScopedWait Timed(EWebGPUWait::FramesInFlight);
		while (Viewport->FramesSubmitted.load() > Retired() + 2)
		{
			// Each sleep is charged to the bound that holds it: GPU-complete when it is the lower one, else presented
			const double Start = FPlatformTime::Seconds();
			const bool bGpuBound = !bNoGpuPacing && Viewport->FramesCompleted->load() + GpuSlack < Viewport->FramesPresented.load();
			FPlatformProcess::SleepNoStats(0.0005f);
			const EWebGPUWait Kind = bGpuBound ? EWebGPUWait::InFlightGpu : EWebGPUWait::InFlightPresent;
			GWebGPUWaitStats.Micros[uint8(Kind)].fetch_add(uint64((FPlatformTime::Seconds() - Start) * 1.0e6));
		}
		GWebGPUWaitStats.Count[uint8(bNoGpuPacing || Viewport->FramesCompleted->load() + GpuSlack >= Viewport->FramesPresented.load()
			? EWebGPUWait::InFlightPresent : EWebGPUWait::InFlightGpu)].fetch_add(1);
	}
#endif
}
