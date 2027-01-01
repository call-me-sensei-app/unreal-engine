// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MetalViewport.cpp: Metal viewport RHI implementation.
=============================================================================*/

#include "MetalViewport.h"
#include "Apple/ScopeAutoreleasePool.h"
#include "RHIUtilities.h"
#include "MetalDynamicRHI.h"
#include "MetalRHIPrivate.h"
#include "MetalCommandBuffer.h"
#include "MetalProfiler.h"
#include "MetalRHIVisionOSBridge.h"
#include "MetalDevice.h"

#import <QuartzCore/CAMetalLayer.h>

#if PLATFORM_MAC
#include "Mac/MacSystemIncludes.h"
#include "Mac/CocoaWindow.h"
#include "Mac/CocoaThread.h"
#include "Mac/MacApplication.h"
#else
#include "IOS/IOSSystemIncludes.h"
#include "IOS/IOSApplication.h"
#include "IOS/IOSAppDelegate.h"
#endif
#include "RenderCommandFence.h"
#include "Containers/Set.h"
#include "CoreGlobals.h"
#include "RenderUtils.h"
#if WITH_ENGINE
#include "Engine/RendererSettings.h"

#include "Input/HittestGrid.h"
#include "Framework/Application/SlateApplication.h"
#endif // WITH_ENGINE

extern int32 GMetalSupportsIntermediateBackBuffer;
extern float GMetalPresentFramePacing;

#if PLATFORM_IOS
static int32 GEnablePresentPacing = 0;
static FAutoConsoleVariableRef CVarMetalEnablePresentPacing(
	   TEXT("ios.PresentPacing"),
	   GEnablePresentPacing,
	   TEXT(""),
		ECVF_Default);
#endif


int32 GMetalNonBlockingPresent = 0;
static FAutoConsoleVariableRef CVarMetalNonBlockingPresent(
	TEXT("rhi.Metal.NonBlockingPresent"),
	GMetalNonBlockingPresent,
	TEXT("When enabled (> 0) this will force MetalRHI to query if a back-buffer is available to present and if not will skip the frame. Only functions on macOS, it is ignored on iOS/tvOS.\n")
	TEXT("(Off by default (0))"));

#if PLATFORM_MAC

// Quick way to disable availability warnings is to duplicate the definitions into a new type - gotta love ObjC dynamic-dispatch!
@interface FCAMetalLayer : CALayer
@property BOOL displaySyncEnabled;
@property BOOL allowsNextDrawableTimeout;
@end

@implementation FMetalView

@synthesize LayerRange;

- (id)initWithFrame:(NSRect)frameRect LayerRange:(TInterval<int32>)layerRange MetalViewport:(FMetalViewport*)metalViewport
{
	self = [super initWithFrame:frameRect];
	if (self)
	{
		LayerRange = layerRange;
		MetalViewport = metalViewport;
		bSlateWidgetHit = false;
	}
	return self;
}

- (void)setAllowMouseActions: (BOOL)allowMouseActions
{
	bAllowMouseActionsPastLayerRange = allowMouseActions;
}

- (NSView *) hitTest:(NSPoint) point
{
	// we unconditionally allow the bottommost layer to go through:
	// there's no way that a WKWebView/native view could incorrectly
	// preempt its input, and we need to have it go through due to the
	// parent child relationship with the lowest layer being the parent
	// of all the subsequent higher layers/native views

#if WITH_ENGINE
	if(LayerRange.Min != std::numeric_limits<int32>::min())
	{
		// want to convert to screen coords as that's what 
		// FMacApplication::ConvertCocoaPositionToSlate bases its calculations on
		NSPoint ConvertedPoint = [[self superview] convertPoint: point toView: nil];
		ConvertedPoint = [[self window] convertPointToScreen: ConvertedPoint];
		
		GameThreadCall(^
	    {
			// The run loop can drain this block during FEngineLoop::Exit, by which point the
			// widgets it would hit test against have already been destroyed.
			if(IsEngineExitRequested())
			{
				return;
			}

			FScopeLock ViewportsLock(&FMetalViewport::ViewportsMutex);
			if (!FMetalViewport::Viewports.Contains(MetalViewport))
			{
				return;
			}

			TSharedPtr<SWindow> Window = MetalViewport->GetBackingSlateWindow();
			
			if(Window.IsValid())
			{
				FHittestGrid& HittestGrid = Window->GetHittestGrid();
				FVector2D SlatePoint = FMacApplication::ConvertCocoaPositionToSlate(ConvertedPoint.x, ConvertedPoint.y);
				
				// we want to test [LayerRange.Min + 1, LayerRange.Max) so as to NOT include the widgets that represent the 
				// native layer (e.g. SAppleWebBrowser)
				TArray<FWidgetAndPointer> BubblePath = HittestGrid.GetBubblePath(SlatePoint, 1.0f, true, INDEX_NONE, 
																				 TInterval<int32>(LayerRange.Min + 1, LayerRange.Max));
				
				bSlateWidgetHit = BubblePath.Num() > 1;
			}
		}, false);
		
		return bSlateWidgetHit ? [super hitTest: point] : nil;
	}
	else
#endif // WITH_ENGINE
	{
		return [super hitTest: point];
	}
}

- (BOOL)isOpaque
{
	return !bAllowMouseActionsPastLayerRange;
}

- (BOOL)mouseDownCanMoveWindow
{
	return YES;
}

@end

#endif

FCriticalSection FMetalViewport::ViewportsMutex;
TSet<FMetalViewport*> FMetalViewport::Viewports;

FMetalViewport::FMetalViewport(FMetalDevice& InDevice, void* WindowHandle, uint32 InSizeX, uint32 InSizeY, bool bInIsFullscreen, EPixelFormat InFormat)
	: Device(InDevice)
	, Mutex{}
	, DisplayID{0}
	, Block{nullptr}
	, FrameAvailable{0}
	, bIsFullScreen{bInIsFullscreen}
#if !PLATFORM_TVOS && !PLATFORM_VISIONOS
	, SizeX(InSizeX)
	, SizeY(InSizeY)
	, Format(InFormat)
#endif
	, DefaultNativeLayer{std::numeric_limits<int32>::min()}
#if PLATFORM_MAC
	, WindowHandle{(FCocoaWindow*)WindowHandle}
#endif
#if !WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	, Drawable{nullptr}
	, BackBuffer{nullptr, nullptr}
#if PLATFORM_MAC
	, View{nullptr}
#endif
#endif
	, DrawableTextures{}
#if PLATFORM_MAC || PLATFORM_VISIONOS
	, CustomPresent{nullptr}
#endif
{
#if PLATFORM_VISIONOS
	// look to see if we need to hook up to a Swift compositor renderer
	SwiftLayer = [IOSAppDelegate GetDelegate].SwiftLayer;
#endif

#if !WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	// if we are using the multi view slate window rendering path, the equivalent code
	// gets called from FSlateRHIRenderer::CreateViewport() upon viewport
	// creation, except initializing the base draw layer of std::numeric_limits<int32>::min() 
	// instead of a view variable
#if PLATFORM_MAC
	MainThreadCall(^{
		View = CreateNewMetalView(true, NSWindowAbove, nil, TInterval<int32>(std::numeric_limits<int32>::min(), std::numeric_limits<int32>::max()));
	});
#endif
	
	Resize(InSizeX, InSizeY, bInIsFullscreen, InFormat);
#endif

#if PLATFORM_IOS && !PLATFORM_TVOS && !PLATFORM_VISIONOS
	// An orientation change from LandscapeLeft to LandscapeRight won't trigger a SetRes, so we need to react to an orientation change here
	OrientationChangedHandle = FCoreDelegates::ApplicationReceivedScreenOrientationChangedNotificationDelegate.AddLambda([this](int32 ScreenOrientation)
	{
		if ([IOSAppDelegate GetMaskFromEDeviceScreenOrientation:((EDeviceScreenOrientation)ScreenOrientation)] != OrientationMask)
		{
			Resize(SizeX, SizeY, bIsFullScreen, Format);
		}
	});
#endif
	
	{
		FScopeLock Lock(&ViewportsMutex);
		Viewports.Add(this);
	}
}

FMetalViewport::~FMetalViewport()
{
	FScopeLock Lock(&ViewportsMutex);
	Viewports.Remove(this);
	
#if PLATFORM_IOS && !PLATFORM_TVOS && !PLATFORM_VISIONOS
	FCoreDelegates::ApplicationReceivedScreenOrientationChangedNotificationDelegate.Remove(OrientationChangedHandle);
#endif

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	for(TPair<int32, DrawLayer>& DrawLayer : DrawLayers)
	{
		DrawLayer.Value.BackBuffer[0].SafeRelease();	// when the rest of the engine releases it, its framebuffers will be released too (those the engine knows about)
		DrawLayer.Value.BackBuffer[1].SafeRelease();
		check(!IsValidRef(DrawLayer.Value.BackBuffer[0]));
		check(!IsValidRef(DrawLayer.Value.BackBuffer[1]));
	}
#else
	BackBuffer[0].SafeRelease();	// when the rest of the engine releases it, its framebuffers will be released too (those the engine knows about)
	BackBuffer[1].SafeRelease();
	check(!IsValidRef(BackBuffer[0]));
	check(!IsValidRef(BackBuffer[1]));
#endif
}

#if PLATFORM_MAC
FMetalView* FMetalViewport::CreateNewMetalView(bool bIsContentView, NSWindowOrderingMode ViewOrder, NSView* ViewRelativeTo,
											   TInterval<int32> LayerRange)
{	
	const NSRect ContentRect = NSMakeRect(0, 0, WindowHandle.openGLFrame.size.width, WindowHandle.openGLFrame.size.height);
	
	FMetalView* MetalView = [[FMetalView alloc] initWithFrame:ContentRect LayerRange:LayerRange MetalViewport:this];
	[MetalView setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
	[MetalView setWantsLayer:YES];
	[MetalView setAllowMouseActions: bIsContentView];

	CAMetalLayer* Layer = [CAMetalLayer new];

	CGFloat bgColor[] = { 0.0, 0.0, 0.0, 0.0 };
	Layer.edgeAntialiasingMask = 0;
	Layer.masksToBounds = YES;
	Layer.backgroundColor = CGColorCreate(CGColorSpaceCreateDeviceRGB(), bgColor);
	Layer.presentsWithTransaction = NO;
	Layer.anchorPoint = CGPointMake(0.5, 0.5);
	Layer.frame = ContentRect;
	Layer.magnificationFilter = kCAFilterNearest;
	Layer.minificationFilter = kCAFilterNearest;
	Layer.opaque = bIsContentView;

	[Layer setDevice:(__bridge id<MTLDevice>)Device.GetDevice()];
	
	[Layer setFramebufferOnly:NO];
	[Layer removeAllAnimations];
	
	[MetalView setLayer:Layer];
	
	if(bIsContentView)
	{		
		[WindowHandle setContentView: MetalView];
		[[WindowHandle standardWindowButton:NSWindowCloseButton] setAction:@selector(performClose:)];
	}
	else
	{
		// we are adding a new metal view to expose slate drawing layers to a native widget
		// (e.g. ApplePlatformWebBrowser) so that slate drawing layers above the native widget
		// draw over the native widget
		// For now, relativeTo is nil but we will need it to not be nil with multiple native layers
		NSView* ContentView = [WindowHandle contentView];
		
		[ContentView addSubview: MetalView positioned: ViewOrder relativeTo: ViewRelativeTo];
		
		MetalView.frame = ContentView.frame;
	}
	
	return MetalView;
}
#endif

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
void FMetalViewport::DeleteNativeLayer(int32 OldNativeLayer)
{
	UE_LOGF(LogMetal, Display, "Deleting NativeLayer %d from Metal Viewport %p", OldNativeLayer, this);
	
	ENQUEUE_RENDER_COMMAND(FlushPendingRHICommands)(
		[Viewport = this, OldNativeLayer](FRHICommandListImmediate& RHICmdList)
		{
			GRHICommandList.GetImmediateCommandList().SubmitAndBlockUntilGPUIdle();
			dispatch_sync(dispatch_get_main_queue(), ^
		    {
				FScopeLock Lock(&Viewport->Mutex);
				
				[Viewport->DrawLayers[OldNativeLayer].View removeFromSuperview];
				
				Viewport->DrawLayers[OldNativeLayer].BackBuffer[0].SafeRelease();
				Viewport->DrawLayers[OldNativeLayer].BackBuffer[1].SafeRelease();
				
				Viewport->DrawLayers.Remove(OldNativeLayer);
			});
		});
}

void FMetalViewport::CreateNativeLayer(int32 NewNativeLayer, void* NativeViewHandle, const TArray<TInterval<int32>>& LayerRanges)
{
	if(DrawLayers.Contains(NewNativeLayer))
	{
		// the native layer already exists!
		return;
	}
	
	if (WindowHandle)
	{
		TSharedPtr<FMacWindow> MacWindow = MacApplication->FindWindowByNSWindow(WindowHandle);
		if (MacWindow.IsValid())
		{
#if WITH_ENGINE
			const float ContentScaleFactor = FSlateApplication::Get().GetApplicationScale() * MacWindow->GetDPIScaleFactor();
#else // WITH_ENGINE
			const float ContentScaleFactor = MacWindow->GetDPIScaleFactor();
#endif // WITH_ENGINE
			const NSRect ContentRect = WindowHandle.openGLFrame;
			const uint32 NewSizeX = ContentScaleFactor * ContentRect.size.width;
			const uint32 NewSizeY = ContentScaleFactor * ContentRect.size.height;

			// The window can still be zero-sized here (mid-creation or animating from zero, e.g. a slow-task
			// dialog during startup). Keep the Slate-clamped size rather than creating a degenerate back buffer.
			if (NewSizeX > 0 && NewSizeY > 0)
			{
				SizeX = NewSizeX;
				SizeY = NewSizeY;
			}
		}
	}
	
	bool bWaitForRenderingThread = true;
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	bWaitForRenderingThread = false;
	
	MainThreadCall(^{
		UE_LOGF(LogMetal, Display, "Creating NativeLayer %d in Metal Viewport %p", NewNativeLayer, this);
		
		TOptional<int32> LayerRightBeforeNewLayer;
		TInterval<int32> LayerRange(NewNativeLayer, std::numeric_limits<int32>::max());
		FScopeLock Lock(&Mutex);
		
		if(NewNativeLayer != std::numeric_limits<int32>::min())
		{
			for(const TPair<int32, DrawLayer>& DrawLayer : DrawLayers)
			{
				// this is reverse sorted, so once we find a DrawLayer lower
				// than the NewNativeLayer, we know that it should be directly
				// above that layer
				if(DrawLayer.Key < NewNativeLayer)
				{
					LayerRightBeforeNewLayer = DrawLayer.Key;
					break;
				}
				LayerRange.Max = DrawLayer.Key;
			}
		}
		
		FMetalView* View;
		
		if(NativeViewHandle != nil)
		{
			// we can't have a view we want to insert relative to if we are the
			// base layer, because the base layer is the only native layer
			// which exists when created.
			check(NewNativeLayer != std::numeric_limits<int32>::min());
			
			NSView* ContentView = [WindowHandle contentView];
			NSView* NativeView = (NSView*)NativeViewHandle;
			
			if(LayerRightBeforeNewLayer.IsSet()) 
			{
				UE_LOGF(LogMetal, Display, "Adding NativeLayer %d right below %d", NewNativeLayer, LayerRightBeforeNewLayer.GetValue());
			}
			
			bool bPlaceBelowNativeView = 
				LayerRightBeforeNewLayer.IsSet() && LayerRightBeforeNewLayer.GetValue() == std::numeric_limits<int32>::min();
			bool bPlaceRelToSpecificView = LayerRightBeforeNewLayer.IsSet() && LayerRightBeforeNewLayer.GetValue() != std::numeric_limits<int32>::min();
			
			[ContentView addSubview: NativeView positioned: bPlaceBelowNativeView ? NSWindowBelow : NSWindowAbove 
						 relativeTo: bPlaceRelToSpecificView ? DrawLayers[LayerRightBeforeNewLayer.GetValue()].View : nil];
			View = CreateNewMetalView(false, NSWindowAbove, NativeView, LayerRange);
		}
		else
		{
			View = CreateNewMetalView(NewNativeLayer == std::numeric_limits<int32>::min(), NSWindowAbove, LayerRightBeforeNewLayer.IsSet() ? 					  DrawLayers[LayerRightBeforeNewLayer.GetValue()].View : nil, LayerRange);
		}
		
		DrawLayers.Add(NewNativeLayer, DrawLayer
	    {
			.BackBuffer = {nullptr, nullptr},
			.Drawable = nullptr,
			.View = View
		});
		
		DrawLayers.KeySort([](int32 A, int32 B)
		{
			return A > B;
		});
		
		for(size_t i = 0; LayerRanges.Num() > i; ++i)
		{
			if(DrawLayers.Contains(LayerRanges[i].Min))
			{
				DrawLayers[LayerRanges[i].Min].View.LayerRange = LayerRanges[i];
			}
		}
	});
#endif
	
	Resize(SizeX, SizeY, bIsFullScreen, Format, bWaitForRenderingThread);
}
#endif

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
void FMetalViewport::SetDefaultNativeLayer(int32 NativeLayer)
{
	DefaultNativeLayer = NativeLayer;
}
#endif

uint32 FMetalViewport::GetViewportIndex(EMetalViewportAccessFlag Accessor) const
{
	switch(Accessor)
	{
		case EMetalViewportAccessRHI:
			check(IsInParallelRenderingThread());
			// Deliberate fall-through
		case EMetalViewportAccessDisplayLink: // Displaylink is not an index, merely an alias that avoids the check...
			return (GRHISupportsRHIThread && IsRunningRHIInSeparateThread()) ? EMetalViewportAccessRHI : EMetalViewportAccessRenderer;
		case EMetalViewportAccessRenderer:
			check(IsInRenderingThread());
			return Accessor;
		case EMetalViewportAccessGame:
			check(IsInGameThread());
			return EMetalViewportAccessRenderer;
		default:
			check(false);
			return EMetalViewportAccessRenderer;
	}
}

#if PLATFORM_MAC && WITH_ENGINE
TSharedPtr<SWindow> FMetalViewport::GetBackingSlateWindow()
{
	TSharedPtr<SWindow> BackingSlateWindowStrong = BackingSlateWindow.Pin();
	
	if (!BackingSlateWindowStrong.IsValid() && MacApplication)
	{
		TSharedPtr<FMacWindow> Window = MacApplication->FindWindowByNSWindow(WindowHandle);
		
		if (Window.IsValid())
		{
			for(TSharedRef<SWindow>& SlateWindow : FSlateApplication::Get().GetInteractiveTopLevelWindows())
			{
				if(Window == SlateWindow->GetNativeWindow())
				{
					BackingSlateWindow = SlateWindow;
					return SlateWindow;
				}
			}
		}
	}
	
	return BackingSlateWindowStrong;
}
#endif // PLATFORM_MAC && WITH_ENGINE

void FMetalViewport::ResizeBackBuffer(int32 DrawLayerKey, uint32 Index, uint32 InSizeX, uint32 InSizeY,
									  EPixelFormat InFormat)
{
	TRefCountPtr<FMetalSurface> NewBackBuffer;

	FString BackBufferName = FString::Printf(TEXT("BackBuffer-%d"), DrawLayerKey);
	
	FRHITextureCreateDesc CreateDesc =
		FRHITextureCreateDesc::Create2D(*BackBufferName, InSizeX, InSizeY, InFormat)
		.SetClearValue(FClearValueBinding::Transparent)
		.SetFlags(ETextureCreateFlags::RenderTargetable);
	
	if (!GMetalSupportsIntermediateBackBuffer)
	{
		CreateDesc.AddFlags(ETextureCreateFlags::Presentable);
	}
	
	CreateDesc.SetInitialState(RHIGetDefaultResourceState(CreateDesc.Flags, false));

	NewBackBuffer = new FMetalSurface(Device, FMetalTextureCreateDesc(Device, CreateDesc));
	NewBackBuffer->Viewport = this;

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	DrawLayers[DrawLayerKey].BackBuffer[Index] = NewBackBuffer;
	DrawLayers[DrawLayerKey].BackBuffer[EMetalViewportAccessRHI] = DrawLayers[DrawLayerKey].BackBuffer[Index];
#else
	BackBuffer[Index] = NewBackBuffer;
	BackBuffer[EMetalViewportAccessRHI] = BackBuffer[Index];
#endif
}

#if PLATFORM_MAC
void ResizeMetalLayer(CAMetalLayer* MetalLayer, MTL::PixelFormat MetalFormat, bool bUseHDR,
					  uint32 InSizeX, uint32 InSizeY)
{	
	MetalLayer.drawableSize = CGSizeMake(InSizeX, InSizeY);
	
	if (MetalFormat != (MTL::PixelFormat)MetalLayer.pixelFormat)
	{
		MetalLayer.pixelFormat = (MTLPixelFormat)MetalFormat;
	}
	
	if (bUseHDR != MetalLayer.wantsExtendedDynamicRangeContent)
	{
		MetalLayer.wantsExtendedDynamicRangeContent = bUseHDR;
	}
}
#endif

void FMetalViewport::Resize(uint32 InSizeX, uint32 InSizeY, bool bInIsFullscreen, EPixelFormat InFormat, bool bWaitForRenderingThread)
{
	bIsFullScreen = bInIsFullscreen;
	uint32 Index = GetViewportIndex(EMetalViewportAccessGame);
	
	bool bUseHDR = GRHISupportsHDROutput && InFormat == GRHIHDRDisplayOutputFormat;
	
    MTL::PixelFormat MetalFormat = (MTL::PixelFormat)GPixelFormats[InFormat].PlatformFormat;
	
    ENQUEUE_RENDER_COMMAND(FlushPendingRHICommands)(
        [Viewport = this](FRHICommandListImmediate& RHICmdList)
        {
            GRHICommandList.GetImmediateCommandList().SubmitAndBlockUntilGPUIdle();
        });
	
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	bool bNeedToReleaseBackBuffer = true;
#else
	bool bNeedToReleaseBackBuffer = IsValidRef(BackBuffer[Index]) && InFormat != BackBuffer[Index]->GetFormat();
#endif
    
	if (bNeedToReleaseBackBuffer)
	{
		// Really need to flush the RHI thread & GPU here...
		AddRef();
		ENQUEUE_RENDER_COMMAND(FlushPendingRHICommands)(
			[Viewport = this](FRHICommandListImmediate& RHICmdList)
			{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
				for(auto& DrawLayer : Viewport->DrawLayers)
				{
					Viewport->ReleaseDrawable(DrawLayer.Key);
				}
#else
				Viewport->ReleaseDrawable(std::numeric_limits<int32>::min());
#endif

				Viewport->Release();			
			});
	}
    
	if(bWaitForRenderingThread)
	{
		// Issue a fence command to the rendering thread and wait for it to complete.
		FRenderCommandFence Fence;
		Fence.BeginFence();
		Fence.Wait();
	}
    
#if PLATFORM_MAC
	float WindowScaleDPIFactor = 1.0f;
	if (WindowHandle && MacApplication)
	{
		const TSharedPtr<FMacWindow> MacWindow = MacApplication->FindWindowByNSWindow(WindowHandle);
		if (MacWindow.IsValid())
		{
			WindowScaleDPIFactor = MacWindow->GetDPIScaleFactor();
		}
		else
		{
			UE_LOGF(LogMetal, Warning, "FMetalViewport::Resize: no FMacWindow registered for the viewport's NSWindow, using a DPI scale of 1.0");
		}
	}
	
#if WITH_ENGINE
	float ContentScaleFactor = FSlateApplication::Get().GetApplicationScale() * WindowScaleDPIFactor;
#else // WITH_ENGINE
	float ContentScaleFactor = WindowScaleDPIFactor;
#endif // WITH_ENGINE

	SizeX = ContentScaleFactor * InSizeX;
	SizeY = ContentScaleFactor * InSizeY;
	
	MainThreadCall(^
	{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
		for(TPair<int32, DrawLayer>& DrawLayer : DrawLayers)
		{
			ResizeMetalLayer((CAMetalLayer*)DrawLayer.Value.View.layer, MetalFormat, 
							 bUseHDR, InSizeX, InSizeY);
		}
#else
		ResizeMetalLayer((CAMetalLayer*)[View layer], MetalFormat, bUseHDR, InSizeX, InSizeY);
#endif		
	});
#else
	// A note on HDR in iOS
	// Setting the pixel format to one of the Apple XR formats is all you need.
	// iOS expects the app to output in sRGB regadless of the display
	// (even though Apple's HDR displays are P3)
	// and its compositor will do the conversion.
	{
#if PLATFORM_IOS && !PLATFORM_TVOS && !PLATFORM_VISIONOS
		__block UIInterfaceOrientationMask CachedOrientationMask;
#endif

#if PLATFORM_IOS
		static const auto* CVarIOSFramebufferOnly = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("ios.Metal.FramebufferOnly"));
		const bool bUseFramebufferOnly =
			(CVarIOSFramebufferOnly != nullptr && CVarIOSFramebufferOnly->GetValueOnAnyThread() != 0)
			&& !bUseHDR
			&& !GMetalSupportsIntermediateBackBuffer
			&& !IsMetalBindlessEnabled()
			&& !FParse::Param(FCommandLine::Get(), TEXT("MetalOffscreenOnly"));
#endif

		dispatch_sync(dispatch_get_main_queue(), ^{
			IOSAppDelegate* AppDelegate = [IOSAppDelegate GetDelegate];
			FIOSView* IOSView = AppDelegate.IOSView;
			
			CAMetalLayer* MetalLayer = (CAMetalLayer*) IOSView.layer;
			
			if (MetalFormat != (MTL::PixelFormat) MetalLayer.pixelFormat)
			{
				MetalLayer.pixelFormat = (MTLPixelFormat) MetalFormat;
			}
#if PLATFORM_IOS
			if (MetalLayer.framebufferOnly != (bUseFramebufferOnly ? YES : NO))
			{
				MetalLayer.framebufferOnly = bUseFramebufferOnly ? YES : NO;
			}
#endif
			
			[IOSView UpdateRenderWidth:InSizeX andHeight:InSizeY];
			
#if PLATFORM_IOS && !PLATFORM_TVOS && !PLATFORM_VISIONOS
			CachedOrientationMask = [IOSAppDelegate GetMaskFromUIInterfaceOrientation:(FIOSApplication::CachedOrientation)];
#endif
	});

		// Cache new size and orientation
#if !PLATFORM_TVOS && !PLATFORM_VISIONOS
		SizeX = InSizeX;
		SizeY = InSizeY;
#if PLATFORM_IOS
		Format = InFormat;
		OrientationMask = CachedOrientationMask;
#if IOS_ROTATION_DEBUG_LOGGING
		FPlatformMisc::LowLevelOutputDebugStringf(TEXT("[rotation] FMetalViewport::Resize: OrientationMask %d"), OrientationMask);
#endif
#endif
#endif
	}
#endif

    {
        FScopeLock Lock(&Mutex);

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
		for(TPair<int32, DrawLayer>& DrawLayer : DrawLayers)
		{
			ResizeBackBuffer(DrawLayer.Key, Index, InSizeX, InSizeY, InFormat);
		}
#else
		ResizeBackBuffer(std::numeric_limits<int32>::min(), Index, InSizeX, InSizeY, InFormat);
#endif
	}
}

TRefCountPtr<FMetalSurface> FMetalViewport::GetBackBuffer(EMetalViewportAccessFlag Accessor,
														  TOptional<int32> DrawLayerIndex) const
{
	FScopeLock Lock(&Mutex);
	uint32 Index = GetViewportIndex(Accessor);
	
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	int32 DrawLayerIndexValue = DrawLayerIndex.IsSet() ? DrawLayerIndex.GetValue() : DefaultNativeLayer;
	
	check(DrawLayers.Contains(DrawLayerIndexValue));
	check(IsValidRef(DrawLayers[DrawLayerIndexValue].BackBuffer[Index]));
	return DrawLayers[DrawLayerIndexValue].BackBuffer[Index];
#else
	check(IsValidRef(BackBuffer[Index]));
	return BackBuffer[Index];
#endif
}

#if PLATFORM_MAC
@protocol CAMetalLayerSPI <NSObject>
- (BOOL)isDrawableAvailable;
@end
#endif

CA::MetalDrawable* FMetalViewport::GetDrawableInternal(EMetalViewportAccessFlag Accessor, TOptional<int32> DrawLayerIndex,
													   bool bLockAlreadyAcquired)
{
	int32 DrawLayerIndexValue = DrawLayerIndex.IsSet() ? DrawLayerIndex.GetValue() : DefaultNativeLayer;
	
	TUniquePtr<FScopeLock> Lock;
	
	if(!bLockAlreadyAcquired)
	{
		Lock = MakeUnique<FScopeLock>(&Mutex);
	}
	
#if PLATFORM_VISIONOS
	// no CAMetalDrawable in Swift mode
	if (SwiftLayer != nullptr)
	{
		return nullptr;
	}
#endif
	
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	if(!DrawLayers.Contains(DrawLayerIndexValue))
	{
		UE_LOGF(LogMetal, Warning, "Couldn't find DrawLayer with index %d in Metal Viewport %p", DrawLayerIndexValue, this);
		return nullptr;
	}
	
	TRefCountPtr<FMetalSurface> BackBufferPtr = DrawLayers[DrawLayerIndexValue].BackBuffer[GetViewportIndex(Accessor)];
	CA::MetalDrawable* Drawable = DrawLayers[DrawLayerIndexValue].Drawable;
#else
	TRefCountPtr<FMetalSurface> BackBufferPtr = BackBuffer[GetViewportIndex(Accessor)];
#endif
	
	if(BackBufferPtr == nullptr)
	{
		UE_LOGF(LogMetal, Warning, "BackBufferPtr is null with layer %d in Metal Viewport %p", DrawLayerIndexValue, this);
		return nullptr;
	}
	
	
	SCOPE_CYCLE_COUNTER(STAT_MetalMakeDrawableTime);
#if !PLATFORM_MAC && defined(UE_BUILD_IOS_LIBRARY) && UE_BUILD_IOS_LIBRARY
	{
		IOSAppDelegate* LibraryAppDelegate = [IOSAppDelegate GetDelegate];
		if (LibraryAppDelegate == nil || LibraryAppDelegate.bIsSuspended || LibraryAppDelegate.IOSView == nil || !LibraryAppDelegate.bEmbedViewAttached)
		{
			if (Drawable != nullptr)
			{
				Drawable->release();
				Drawable = nullptr;
			}
			DrawableTextures[0] = nullptr;
			DrawableTextures[1] = nullptr;
			return nullptr;
		}
	}
#endif
	if (!Drawable || (Drawable->texture()->width() != BackBufferPtr->GetSizeX() ||
					  Drawable->texture()->height() != BackBufferPtr->GetSizeY()))
	{
		// Drawable changed, release the previously retained object.
		if (Drawable != nullptr)
		{
			Drawable->release();
			Drawable = nullptr;
		}
		DrawableTextures[0] = nullptr;
		DrawableTextures[1] = nullptr;

		{
			FRenderThreadIdleScope IdleScope(ERenderThreadIdleTypes::WaitingForGPUPresent);

#if PLATFORM_MAC
			MTL_SCOPED_AUTORELEASE_POOL;
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
			CA::MetalLayer* CurrentLayer = (__bridge CA::MetalLayer*)[DrawLayers[DrawLayerIndexValue].View layer];
#else
			CA::MetalLayer* CurrentLayer = (__bridge CA::MetalLayer*)[View layer];
#endif
			
			if (GMetalNonBlockingPresent == 0 || [((id<CAMetalLayerSPI>)CurrentLayer) isDrawableAvailable])
			{
				Drawable = CurrentLayer ? CurrentLayer->nextDrawable() : nullptr;
			}
			if (Drawable != nullptr)
			{
				Drawable->retain();
			}

#if METAL_DEBUG_OPTIONS
			if (Drawable)
			{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
				TRefCountPtr<FMetalSurface> CurrentBackBuffer = DrawLayers[DrawLayerIndexValue].BackBuffer[GetViewportIndex(Accessor)];
#else
				TRefCountPtr<FMetalSurface> CurrentBackBuffer = BackBuffer[GetViewportIndex(Accessor)];
#endif
				
				CGSize Size = Drawable->layer()->drawableSize();
				if ((Size.width != CurrentBackBuffer->GetSizeX() || Size.height != CurrentBackBuffer->GetSizeY()))
				{
					UE_LOGF(LogMetal, Display, "Viewport Size Mismatch: Drawable W:%f H:%f, Viewport W:%u H:%u", Size.width, Size.height, 
						   CurrentBackBuffer->GetSizeX(), CurrentBackBuffer->GetSizeY());
				}
			}
#endif // METAL_DEBUG_OPTIONS

#else // PLATFORM_MAC
			CGSize Size = CGSizeZero;
			IOSAppDelegate* AppDelegate = [IOSAppDelegate GetDelegate];
			const uint32 ExpectedWidth = BackBufferPtr->GetSizeX();
			const uint32 ExpectedHeight = BackBufferPtr->GetSizeY();
#if defined(UE_BUILD_IOS_LIBRARY) && UE_BUILD_IOS_LIBRARY
			constexpr int32 MaxLibraryDrawableRetries = 60;
			constexpr double MaxLibraryDrawableWaitSeconds = 0.25;
			const double LibraryRetryStartSeconds = FPlatformTime::Seconds();
			int32 LibraryDrawableRetries = 0;
#endif
			do
			{
				// Scope the autorelease pool per iteration so rejected mismatched drawables
				// are immediately returned to CAMetalLayer's finite drawable pool.
				MTL_SCOPED_AUTORELEASE_POOL;
				Drawable = nullptr;
				Size = CGSizeZero;

#if defined(UE_BUILD_IOS_LIBRARY) && UE_BUILD_IOS_LIBRARY
				if (AppDelegate == nil || AppDelegate.bIsSuspended || AppDelegate.IOSView == nil || !AppDelegate.bEmbedViewAttached)
				{
					break;
				}
#endif
				CA::MetalDrawable* Candidate = (__bridge CA::MetalDrawable*)[AppDelegate.IOSView MakeDrawable];
				if (Candidate != nullptr && Candidate->texture() != nullptr)
				{
					Size.width = Candidate->texture()->width();
					Size.height = Candidate->texture()->height();
					if (Size.width == ExpectedWidth && Size.height == ExpectedHeight)
					{
						// Retain before the per-iteration autorelease pool drains.
						Candidate->retain();
						Drawable = Candidate;
						break;
					}
				}

#if defined(UE_BUILD_IOS_LIBRARY) && UE_BUILD_IOS_LIBRARY
				if (++LibraryDrawableRetries >= MaxLibraryDrawableRetries
					|| (FPlatformTime::Seconds() - LibraryRetryStartSeconds) >= MaxLibraryDrawableWaitSeconds)
				{
					break;
				}
#endif
				FPlatformProcess::SleepNoStats(0.001f);
			}
			while (Drawable == nullptr);

#endif // PLATFORM_MAC
		}
	}
	
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	DrawLayers[DrawLayerIndexValue].Drawable = Drawable;
#endif
	
	return Drawable;
}

CA::MetalDrawable* FMetalViewport::GetDrawable(EMetalViewportAccessFlag Accessor,
											   TOptional<int32> DrawLayerIndex)
{
	return GetDrawableInternal(Accessor, DrawLayerIndex, false);
}

MTL::Texture* FMetalViewport::GetDrawableTexture(EMetalViewportAccessFlag Accessor, TOptional<int32> DrawLayerIndex)
{
	FScopeLock Lock(&Mutex);
	int32 DrawLayerIndexValue = DrawLayerIndex.IsSet() ? DrawLayerIndex.GetValue() : DefaultNativeLayer;
	CA::MetalDrawable* CurrentDrawable = GetDrawableInternal(Accessor, DrawLayerIndexValue, true);
	
	if(CurrentDrawable == nullptr)
	{
		UE_LOGF(LogMetal, Warning, "CurrentDrawable is null with layer %d in Metal Viewport %p", DrawLayerIndexValue, this);
		return nullptr;
	}
	
    uint32 Index = GetViewportIndex(Accessor);
    
#if METAL_DEBUG_OPTIONS
    MTL_SCOPED_AUTORELEASE_POOL;

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
    CAMetalLayer* CurrentLayer = (CAMetalLayer*)[DrawLayers[DrawLayerIndexValue].View layer];
	TRefCountPtr<FMetalSurface> BackBufferPtr = DrawLayers[DrawLayerIndexValue].BackBuffer[Index];
#else
#if PLATFORM_MAC
	CAMetalLayer* CurrentLayer = (CAMetalLayer*)[View layer];
#else
    CAMetalLayer* CurrentLayer = (CAMetalLayer*)[[IOSAppDelegate GetDelegate].IOSView layer];
#endif
	TRefCountPtr<FMetalSurface> BackBufferPtr = BackBuffer[Index];
#endif
	
	if(BackBufferPtr == nullptr)
	{
		UE_LOGF(LogMetal, Warning, "BackBufferPtr is null with layer %d in Metal Viewport %p", DrawLayerIndexValue, this);
		return nullptr;
	}
	
    CGSize Size = CurrentLayer.drawableSize;
	CGSize ViewportSize = CGSizeMake(BackBufferPtr->GetSizeX(), BackBufferPtr->GetSizeY());
    if (CurrentDrawable->texture()->width() != ViewportSize.width || 
		CurrentDrawable->texture()->height() != ViewportSize.height)
    {		
        UE_LOGF(LogMetal, Display, "Viewport Size Mismatch: Drawable W:%f H:%f, Texture W:%llu H:%llu, Viewport W:%f H:%f, layer frame W:%f, H:%f", 
		    Size.width, Size.height, 
		    CurrentDrawable->texture()->height(), CurrentDrawable->texture()->height(), 
		    ViewportSize.width, ViewportSize.height, CurrentLayer.frame.size.width, CurrentLayer.frame.size.height);
		
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
		DrawLayers[DrawLayerIndexValue].View.frame.size = ViewportSize;
#endif
    }
#endif
    
	MTL::Texture* ReturnValue = CurrentDrawable->texture();
	if (ReturnValue == nullptr)
	{
		UE_LOGF(LogMetal, Warning, "Drawable has no backing texture in Metal Viewport %p", this);
	}

	DrawableTextures[Index] = ReturnValue;

	return ReturnValue;
}

MTL::Texture* FMetalViewport::GetDrawableTexture(EMetalViewportAccessFlag Accessor, FMetalSurface* SurfaceWithDrawLayer)
{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	for(TPair<int32, DrawLayer> &DrawLayer : DrawLayers)
	{
		for(int i = 0; 2 > i; ++i)
		{
			if(SurfaceWithDrawLayer == DrawLayer.Value.BackBuffer[i])
			{
				return GetDrawableTexture(Accessor, DrawLayer.Key);
			}
		}
	}
	
	return nullptr;
#else
	return GetDrawableTexture(Accessor, TOptional<int32>(std::numeric_limits<int32>::min()));
#endif
}

MTL::Texture* FMetalViewport::GetCurrentTexture(EMetalViewportAccessFlag Accessor)
{
	FScopeLock Lock(&Mutex);
	uint32 Index = GetViewportIndex(Accessor);
	return DrawableTextures[Index];
}

void FMetalViewport::ReleaseDrawable(int32 DrawLayerKey)
{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	TRefCountPtr<FMetalSurface> BackBufferTexture = DrawLayers[DrawLayerKey].BackBuffer[GetViewportIndex(EMetalViewportAccessRHI)];
	CA::MetalDrawable* Drawable = DrawLayers[DrawLayerKey].Drawable;
#else
	TRefCountPtr<FMetalSurface> BackBufferTexture = BackBuffer[GetViewportIndex(EMetalViewportAccessRHI)];
#endif
	
	
	if (Drawable != nullptr)
	{
		Drawable->release();
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
		DrawLayers[DrawLayerKey].Drawable = nullptr;
#else
		Drawable = nullptr;
#endif
	}

	DrawableTextures[0] = nullptr;
	DrawableTextures[1] = nullptr;

	if(!GMetalSupportsIntermediateBackBuffer)
	{
		if (IsValidRef(BackBufferTexture))
		{
			BackBufferTexture->ReleaseDrawableTexture();
		}
	}
}

void FMetalViewport::ReleaseDrawable()
{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	for(TPair<int32, DrawLayer>& DrawLayer : DrawLayers)
	{
		ReleaseDrawable(DrawLayer.Key);
	}
#else
	ReleaseDrawable(std::numeric_limits<int32>::min());
#endif
}

#if PLATFORM_MAC
NSWindow* FMetalViewport::GetWindow() const
{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	return [DrawLayers[std::numeric_limits<int32>::min()].View window];
#else
	return [View window];
#endif
}
#endif

#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
FMetalViewport::CommittedDrawable FMetalViewport::GetCommittedDrawableToPresent(int32 DrawLayer, FMetalCommandBuffer* CommandBuffer,
																bool& bLayersToDraw, FMetalView** TheView)
#else
FMetalViewport::CommittedDrawable FMetalViewport::GetCommittedDrawableToPresent(int32 DrawLayer, FMetalCommandBuffer* CommandBuffer,
																				bool& bLayersToDraw)
#endif
{
	// Acquire the drawable and its texture atomically in one step so we never pair
	// a retained drawable from one acquisition with a texture from a second acquisition.
	CA::MetalDrawable* LocalDrawable = nullptr;
	MTL::Texture* DrawableTexture = nullptr;
	{
		FScopeLock Lock(&Mutex);
		LocalDrawable = GetDrawableInternal(EMetalViewportAccessDisplayLink, DrawLayer, true);
		if (LocalDrawable != nullptr)
		{
			DrawableTexture = LocalDrawable->texture();
			if (DrawableTexture != nullptr)
			{
				LocalDrawable->retain();
				DrawableTextures[GetViewportIndex(EMetalViewportAccessDisplayLink)] = DrawableTexture;
			}
			else
			{
				LocalDrawable = nullptr;
			}
		}
	}
	
	if (DrawableTexture && LocalDrawable)
	{
		check(CommandBuffer);
		bool bReadyToPresent = true;
		
		if (GMetalSupportsIntermediateBackBuffer)
		{
			TRefCountPtr<FMetalSurface> Texture = GetBackBuffer(EMetalViewportAccessRHI, DrawLayer);
			check(IsValidRef(Texture));
			
			MTLTexturePtr Src = Texture->Texture;
			if (Src)
			{
				MTLTexturePtr Dst = NS::RetainPtr(DrawableTexture);

				NS::UInteger Width = FMath::Min(Src->width(), Dst->width());
				NS::UInteger Height = FMath::Min(Src->height(), Dst->height());

				MTLBlitCommandEncoderPtr Encoder = NS::RetainPtr(CommandBuffer->GetMTLCmdBuffer()->blitCommandEncoder());
				check(Encoder);

				Encoder->copyFromTexture(Src.get(), 0, 0, MTL::Origin(0, 0, 0), MTL::Size(Width, Height, 1), Dst.get(), 0, 0, MTL::Origin(0, 0, 0));
				Encoder->endEncoding();
			}
			else
			{
				bReadyToPresent = false;
			}
		}
		else
		{
			// If rendering fell back to a transient substitute texture (e.g. during UEAL attach/resize),
			// do not present a newly acquired unrendered drawable whose texture differs from what was drawn.
			TRefCountPtr<FMetalSurface> BackBufferSurface = GetBackBuffer(EMetalViewportAccessRHI, DrawLayer);
			if (IsValidRef(BackBufferSurface) && BackBufferSurface->Texture && BackBufferSurface->Texture.get() != DrawableTexture)
			{
				bReadyToPresent = false;
			}
		}

		if (bReadyToPresent)
		{
			if(!bLayersToDraw)
			{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
				check(*TheView == nullptr);
				*TheView = DrawLayers[DrawLayer].View;
#endif
			}

			bLayersToDraw = true;
		}
		else
		{
			LocalDrawable->release();
			LocalDrawable = nullptr;
			DrawableTexture = nullptr;
		}
	}
	
	return CommittedDrawable
	{
		.Drawable = LocalDrawable,
		.Texture = DrawableTexture,
		.Key = DrawLayer
	};
}

bool FMetalViewport::PresentDrawLayers(FMetalCommandBuffer* CommandBuffer)
{
	FPlatformAtomics::InterlockedDecrement(&FrameAvailable);
	bool bLayersToDraw = false;
	
	TArray<CommittedDrawable> CommittedDrawables;
	
#if PLATFORM_MAC
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	FMetalView* TheView = nullptr;
#else
	FMetalView* TheView = View;
#endif
#endif
	
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	for(TPair<int32, DrawLayer> &DrawLayer : DrawLayers)
	{
		CommittedDrawables.Add(GetCommittedDrawableToPresent(DrawLayer.Key, CommandBuffer, 
															 bLayersToDraw, &TheView));
	}
#else
	// Single-layer present acquires and retains the drawable once inside GetCommittedDrawableToPresent
	// (avoiding the unbalanced extra retain that leaked a CAMetalDrawable reference every frame on iOS).
	CommittedDrawables.Add(GetCommittedDrawableToPresent(std::numeric_limits<int32>::min(), CommandBuffer, bLayersToDraw));
#endif
	
	if(!bLayersToDraw)
	{
		return false;
	}

	dispatch_semaphore_t& FrameSemaphore = Device.GetFrameSemaphore();
	dispatch_retain(FrameSemaphore);
	
#if PLATFORM_MAC
	MTL::HandlerFunction CommandBufferHandler = [TheView, CommittedDrawables, FrameSemaphore](MTL::CommandBuffer* cmd_buf)
#else
	MTL::HandlerFunction CommandBufferHandler = [CommittedDrawables, FrameSemaphore](MTL::CommandBuffer* cmd_buf)
#endif
	{
		dispatch_semaphore_signal(FrameSemaphore);
		dispatch_release(FrameSemaphore);

		for(CommittedDrawable CommittedDrawableInstance : CommittedDrawables)
		{
			if(CommittedDrawableInstance.Texture && CommittedDrawableInstance.Drawable)
			{
				CommittedDrawableInstance.Drawable->release();
			}
		}
#if PLATFORM_MAC
		MainThreadCall(^{
			FCocoaWindow* Window = (FCocoaWindow*)[TheView window];
			[Window startRendering];
		}, false);
#endif
	};
	
#if PLATFORM_MAC		// Mac needs the older way to present otherwise we end up with bad behaviour of the completion handlers that causes GPU timeouts.
	MTL::HandlerFunction ScheduledHandler = [CommittedDrawables](MTL::CommandBuffer*)
	{
		int DrawablesPresented = 0;
		for(CommittedDrawable CommittedDrawableInstance : CommittedDrawables)
		{
			if(CommittedDrawableInstance.Texture && CommittedDrawableInstance.Drawable)
			{
				CommittedDrawableInstance.Drawable->present();
				++DrawablesPresented;
			}
		}
	};
			
	CommandBuffer->GetMTLCmdBuffer()->addCompletedHandler(CommandBufferHandler);
	CommandBuffer->GetMTLCmdBuffer()->addScheduledHandler(ScheduledHandler);

#else // PLATFORM_MAC
	CommandBuffer->GetMTLCmdBuffer()->addCompletedHandler(CommandBufferHandler);

	CA::MetalDrawable* DrawableToPresent = CommittedDrawables.Num() > 0 ? CommittedDrawables[0].Drawable : nullptr;
	if (DrawableToPresent != nullptr)
	{
		uint32 FramePace = FPlatformRHIFramePacer::GetFramePace();
		float MinPresentDuration = FramePace ? (1.0f / (float)FramePace) : 0.0f;
		
		// Queue this on the current command buffer to ensure that all work is committed prior to the present, present only knows about dependencies on committed work.
		if (MinPresentDuration && GEnablePresentPacing)
		{
			CommandBuffer->GetMTLCmdBuffer()->presentDrawableAfterMinimumDuration(DrawableToPresent, 1.0f/(float)FramePace);
		}
		else
		{
			CommandBuffer->GetMTLCmdBuffer()->presentDrawable(DrawableToPresent);
		}
	}
#endif // PLATFORM_MAC
	
#if !PLATFORM_IOS
	// Wait for the frame semaphore (on iOS, wait happens in EndDrawingViewportPace AFTER CB_present_N is committed).
	dispatch_semaphore_wait(Device.GetFrameSemaphore(), DISPATCH_TIME_FOREVER);
#endif
	return true;
}

bool FMetalViewport::Present(FMetalCommandBuffer* CommandBuffer, bool bLockToVsync)
{
	FScopeLock Lock(&Mutex);
	
#if PLATFORM_MAC
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
	NSNumber* ScreenId = [DrawLayers[std::numeric_limits<int32>::min()].View.window.screen.deviceDescription objectForKey:@"NSScreenNumber"];
#else
	NSNumber* ScreenId = [View.window.screen.deviceDescription objectForKey:@"NSScreenNumber"];
#endif
	DisplayID = ScreenId.unsignedIntValue;
	{
#if WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT
		for(TPair<int32, DrawLayer>& DrawLayer : DrawLayers)
		{
			FCAMetalLayer* CurrentLayer = (FCAMetalLayer*)[DrawLayer.Value.View layer];
			CurrentLayer.displaySyncEnabled = bLockToVsync || (!(IsRunningGame() && bIsFullScreen));
		}
#else
		FCAMetalLayer* CurrentLayer = (FCAMetalLayer*)[View layer];
		CurrentLayer.displaySyncEnabled = bLockToVsync || (!(IsRunningGame() && bIsFullScreen));
#endif
	}
#endif

#if PLATFORM_IOS && !PLATFORM_TVOS && !PLATFORM_VISIONOS
	extern bool GIOSDelayRotationUntilPresent;
	if (GIOSDelayRotationUntilPresent)
	{
		// If this frame is at a new orientation or size, let the view controller know the new geometry is on screen
		if (OrientationMask != OldOrientationMask || SizeX != NotifiedSizeX || SizeY != NotifiedSizeY)
		{
			OldOrientationMask = OrientationMask;
			NotifiedSizeX = SizeX;
			NotifiedSizeY = SizeY;

			IOSAppDelegate* AppDelegate = [IOSAppDelegate GetDelegate];
			uint32 ViewportSizeX = SizeX;
			uint32 ViewportSizeY = SizeY;
			UIInterfaceOrientationMask ViewportOrientationMask = OrientationMask;

			// the view controller lifts its picture of the previous frame once a present at the size the view has now reaches it
			if (AppDelegate.IOSController != nil)
			{
				dispatch_sync(dispatch_get_main_queue(), ^{
					[AppDelegate.IOSController notifyPresentAfterRotateOrientationMask:ViewportOrientationMask withSizeX:ViewportSizeX withSizeY:ViewportSizeY];
				});
			}
		}
	}
#endif

	FPlatformAtomics::InterlockedExchange(&FrameAvailable, 1);
	
#if !PLATFORM_MAC
	uint32 FramePace = FPlatformRHIFramePacer::GetFramePace();
	float MinPresentDuration = FramePace ? (1.0f / (float)FramePace) : 0.0f;
#endif
	bool bIsInLiveResize = false;

	if (FrameAvailable > 0)
	{
		return PresentDrawLayers(CommandBuffer);
	}
	return false;
}

#if PLATFORM_VISIONOS
void FMetalViewport::GetDrawableImmersiveTextures(EMetalViewportAccessFlag Accessor, cp_drawable_t SwiftDrawable, MTL::Texture*& OutColorTexture, MTL::Texture*& OutDepthTexture)
{
	check(SwiftDrawable != nullptr);
	
	// get the color texture out and use that with the RHI
	uint32 Index = GetViewportIndex(Accessor);
	uint32 TextureCount = cp_drawable_get_texture_count(SwiftDrawable);
	check(TextureCount = 1);
	OutColorTexture = (__bridge MTL::Texture*)cp_drawable_get_color_texture(SwiftDrawable, 0);
	OutDepthTexture = (__bridge MTL::Texture*)cp_drawable_get_depth_texture(SwiftDrawable, 0);
	DrawableTextures[Index] = OutColorTexture;
}

// This is the present for Immersive visionOS, through the OXRVisionOS plugin.
void FMetalViewport::PresentImmersive(const MetalRHIVisionOS::PresentImmersiveParams& VisionOSParams)
{
	
	// This case means that we are not really submitting a frame to the compositor.
	if (VisionOSParams.PresentChoice == MetalRHIVisionOS::EPresentChoice::DoNotPresent)
	{
		FScopeLock Lock(&Mutex);
		
		dispatch_semaphore_t& FrameSemaphore = Device.GetFrameSemaphore();
		dispatch_semaphore_signal(FrameSemaphore);
		return;
	}
	
	check(SwiftLayer);  // If no SwiftLayer we should not be trying to be immersive.
	check(VisionOSParams.SwiftFrame);

	check(VisionOSParams.RHICommandContext);
	FMetalRHICommandContext& Context = *static_cast<FMetalRHICommandContext*>(VisionOSParams.RHICommandContext);
	
	FScopeLock Lock(&Mutex);
	
	TRefCountPtr<FMetalSurface> MyLastCompleteFrame = GetMetalSurfaceFromRHITexture(VisionOSParams.Texture);
	TRefCountPtr<FMetalSurface> MyLastCompleteDepth = GetMetalSurfaceFromRHITexture(VisionOSParams.Depth);
	{
		if (VisionOSParams.SwiftDrawable)
		{
			MTL::Texture* DrawableTextureParam = nullptr;
			MTL::Texture* DrawableDepthTextureParam = nullptr;
			GetDrawableImmersiveTextures(EMetalViewportAccessDisplayLink, VisionOSParams.SwiftDrawable, DrawableTextureParam, DrawableDepthTextureParam);
			MTLTexturePtr DrawableTexture = NS::RetainPtr(DrawableTextureParam);
			MTLTexturePtr DrawableDepthTexture = NS::RetainPtr(DrawableDepthTextureParam);
			if (DrawableTexture)
			{
				// TODO Currently we are using intermediate back buffer to connect the OXRVisionOS Swapchain to the drawable.
				// I think we could use the drawable directly and avoid this copy.
				check(GMetalSupportsIntermediateBackBuffer);
				if (GMetalSupportsIntermediateBackBuffer)
				{
					{
						TRefCountPtr<FMetalSurface> Texture = MyLastCompleteFrame;
						check(IsValidRef(Texture));
						MTLTexturePtr Src = Texture->Texture;
						MTLTexturePtr& Dst = DrawableTexture;
						
						NSUInteger Width = FMath::Min(Src->width(), Dst->width());
						NSUInteger Height = FMath::Min(Src->height(), Dst->height());
						
						Context.CopyFromTextureToTexture(Src.get(), 0, 0, MTL::Origin(0, 0, 0), MTL::Size(Width, Height, 1), Dst.get(), 0, 0, MTL::Origin(0, 0, 0));
					}
					
					{
						TRefCountPtr<FMetalSurface> Texture = MyLastCompleteDepth;
						check(IsValidRef(Texture));
						MTLTexturePtr Src = Texture->Texture;
						MTLTexturePtr& Dst = DrawableDepthTexture;
						
						NS::UInteger Width = FMath::Min(Src->width(), Dst->width());
						NS::UInteger Height = FMath::Min(Src->height(), Dst->height());
						
						Context.CopyFromTextureToTexture(Src.get(), 0, 0, MTL::Origin(0, 0, 0), MTL::Size(Width, Height, 1), Dst.get(), 0, 0, MTL::Origin(0, 0, 0));
					}
				}
			}
			
			// We need to make sure that any outstanding encoders have been completed before
			// We add our completion handler and encode_present.
			Context.EndCommandBuffer();
			Context.StartCommandBuffer();
			
			// We need to attach the completion handler and the present signal to the final
			// command buffer
			FMetalCommandBuffer* FinalCommandBuffer = Context.GetCurrentCommandBuffer();
			cp_drawable_encode_present(VisionOSParams.SwiftDrawable, (__bridge id<MTLCommandBuffer>)FinalCommandBuffer->GetMTLCmdBuffer());
		}
				
		FMetalCommandBuffer* FinalCommandBuffer = Context.GetCurrentCommandBuffer();;
		
		{
			dispatch_semaphore_t& FrameSemaphore = Device.GetFrameSemaphore();
			dispatch_retain(FrameSemaphore);
			MTL::HandlerFunction CommandBufferHandler = [FrameSemaphore](MTL::CommandBuffer* cmd_buf)
			{
				dispatch_semaphore_signal(FrameSemaphore);
				dispatch_release(FrameSemaphore);
			};
			FinalCommandBuffer->GetMTLCmdBuffer()->addCompletedHandler(CommandBufferHandler);
		}
		
		if (VisionOSParams.SwiftDrawable)
		{
			cp_frame_end_submission(VisionOSParams.SwiftFrame);
		}
		
		// Wait for the frame semaphore
		dispatch_semaphore_wait(Device.GetFrameSemaphore(), DISPATCH_TIME_FOREVER);
	}
}
#endif //PLATFORM_VISIONOS


/*=============================================================================
 *	The following RHI functions must be called from the main thread.
 *=============================================================================*/
FViewportRHIRef FMetalDynamicRHI::RHICreateViewport(void* WindowHandle, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat)
{
    MTL_SCOPED_AUTORELEASE_POOL;
	check(IsInGameThread());
	return new FMetalViewport(*Device, WindowHandle, SizeX, SizeY, bIsFullscreen, PixelFormat);
}

void FMetalDynamicRHI::RHIResizeViewport(FRHIViewport* ViewportRHI, uint32 SizeX, uint32 SizeY, bool bIsFullscreen, EPixelFormat PixelFormat)
{
    MTL_SCOPED_AUTORELEASE_POOL;
	check(IsInGameThread());
	ResourceCast(ViewportRHI)->Resize(SizeX, SizeY, bIsFullscreen, PixelFormat);
}

void FMetalDynamicRHI::RHITick( float DeltaTime )
{
	check( IsInGameThread() );
}

/*=============================================================================
 *	Viewport functions.
 *=============================================================================*/

void FMetalRHICommandContext::EndDrawingViewport(FMetalViewport* Viewport, const FRHIPresentArgs& InPresentArgs)
{
    MTL_SCOPED_AUTORELEASE_POOL;

	// enqueue a present if desired
	static bool const bOffscreenOnly = FParse::Param(FCommandLine::Get(), TEXT("MetalOffscreenOnly"));
	if (InPresentArgs.bPresent && !bOffscreenOnly)
	{
		bool bNeedNativePresent = true;
#if PLATFORM_MAC || PLATFORM_VISIONOS
		// Handle custom present
		FRHICustomPresent* const CustomPresent = Viewport->GetCustomPresent();
		if (CustomPresent != nullptr)
		{
			int32 SyncInterval = 0;
			{
				SCOPE_CYCLE_COUNTER(STAT_MetalCustomPresentTime);
                SetCustomPresentViewport(Viewport);
                bNeedNativePresent = CustomPresent->Present(Viewport, *this, SyncInterval);
                SetCustomPresentViewport(nullptr);
			}
			
			if (!CurrentEncoder.GetCommandBuffer())
			{
				StartCommandBuffer();
			}
			FMetalCommandBuffer* CurrentCommandBuffer = CurrentEncoder.GetCommandBuffer();
			check(CurrentCommandBuffer && CurrentCommandBuffer->GetMTLCmdBuffer());
			
			MTL::HandlerFunction Handler = [CustomPresent](MTL::CommandBuffer*) {
				CustomPresent->PostPresent();
			};
			
			CurrentCommandBuffer->GetMTLCmdBuffer()->addScheduledHandler(Handler);
		}
#endif
		
		if (bNeedNativePresent)
		{
			FMetalCommandBuffer* CommandBuffer = CurrentEncoder.GetCommandBuffer();
			if(!CommandBuffer)
			{
				StartCommandBuffer();
				CommandBuffer = CurrentEncoder.GetCommandBuffer();
			}
			Viewport->Present(CommandBuffer, InPresentArgs.bLockToVsync);
		}
	}
	
	Device.EndDrawingViewport(InPresentArgs);
	
	Viewport->ReleaseDrawable();
}

#if PLATFORM_IOS
bool FMetalRHICommandContext::EndDrawingViewportPresent(FMetalViewport* Viewport, const FRHIPresentArgs& InPresentArgs)
{
	MTL_SCOPED_AUTORELEASE_POOL;

	bool bScheduledFrameSemaphoreSignal = false;
	static bool const bOffscreenOnly = FParse::Param(FCommandLine::Get(), TEXT("MetalOffscreenOnly"));
	if (InPresentArgs.bPresent && !bOffscreenOnly)
	{
		bool bNeedNativePresent = true;
		FRHICustomPresent* CustomPresent = Viewport->GetCustomPresent();
		if (CustomPresent)
		{
			int32 SyncInterval = 0;
			{
				SCOPE_CYCLE_COUNTER(STAT_MetalCustomPresentTime);
				SetCustomPresentViewport(Viewport);
				bNeedNativePresent = CustomPresent->Present(Viewport, *this, SyncInterval);
				SetCustomPresentViewport(nullptr);
			}

			if (!CurrentEncoder.GetCommandBuffer())
			{
				StartCommandBuffer();
			}
			FMetalCommandBuffer* CurrentCommandBuffer = CurrentEncoder.GetCommandBuffer();
			check(CurrentCommandBuffer && CurrentCommandBuffer->GetMTLCmdBuffer());

			MTL::HandlerFunction Handler = [CustomPresent](MTL::CommandBuffer*) {
				CustomPresent->PostPresent();
			};
			CurrentCommandBuffer->GetMTLCmdBuffer()->addScheduledHandler(Handler);
		}

		if (bNeedNativePresent)
		{
			FMetalCommandBuffer* CommandBuffer = CurrentEncoder.GetCommandBuffer();
			if (!CommandBuffer)
			{
				StartCommandBuffer();
				CommandBuffer = CurrentEncoder.GetCommandBuffer();
			}
			bScheduledFrameSemaphoreSignal = Viewport->Present(CommandBuffer, InPresentArgs.bLockToVsync);
		}
	}

	// Release viewport's local drawable reference immediately (CommittedDrawables retains its own ref until completion handler).
	Viewport->ReleaseDrawable();
	return bScheduledFrameSemaphoreSignal;
}

void FMetalRHICommandContext::EndDrawingViewportPace(const FRHIPresentArgs& InPresentArgs, bool bWaitForFrameSemaphore)
{
	MTL_SCOPED_AUTORELEASE_POOL;

	if (!bWaitForFrameSemaphore)
	{
		Device.EndDrawingViewport(InPresentArgs);
		return;
	}

	// CB_present_N has already been flushed & committed to Metal / CoreAnimation; now pace against FrameSemaphore and CADisplayLink.
	const double WaitStart = FPlatformTime::Seconds();
	dispatch_semaphore_wait(Device.GetFrameSemaphore(), DISPATCH_TIME_FOREVER);
	const double SemaphoreWaitMs = (FPlatformTime::Seconds() - WaitStart) * 1000.0;

	// If GPU backpressure already blocked FrameSemaphore (> 8 ms) AND a display-link tick has ALREADY arrived,
	// consume that tick without blocking so we never double-wait into a 2x VSync sawtooth, while never bypassing
	// real display pacing when no tick has arrived yet (e.g. a 9 ms stall at 30 FPS).
	FEvent* FrameReady = Device.GetFrameReadyEvent();
	if (SemaphoreWaitMs > 8.0 && FrameReady != nullptr && !FPlatformRHIFramePacer::IsSuspended() && FrameReady->Wait(0, true))
	{
		Device.NotifyPresentFrame(InPresentArgs);
	}
	else
	{
		Device.EndDrawingViewport(InPresentArgs);
	}
}
#endif

void FMetalDynamicRHI::RHIEndDrawingViewport(FRHICommandListImmediate& RHICmdList, FRHIViewport* ViewportRHI, const FRHIPresentArgs& PresentArgs)
{
	//
	// Make sure all prior graphics and async compute work has been submitted. This is necessary because Metal RHI handles the present from inside the below lambda.
	// Since the present is not yet pipelined via payloads etc, we must ensure prior work has been handed to RHISubmitCommandLists before we translate the lambda.
	//
	// In future, Present() itself should be an enqueued command, and platform RHIs should never implicitly send commands to the GPU queues during RHI translation.
	// All GPU work should be submitted via RHISubmitCommandLists.
	//
	// This is also why there is a task dependency between RHI translate and RHI submission tasks in RHICommandList.cpp.
	// See GRHIGlobals.SupportsConcurrentTranslateAndSubmit
	//
	RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);

#if PLATFORM_IOS
	TSharedRef<bool, ESPMode::ThreadSafe> bWaitForFrameSemaphore = MakeShared<bool, ESPMode::ThreadSafe>(false);
	{
		FRHICommandListScopedPipeline PipelineScope(RHICmdList, ERHIPipeline::Graphics);
		RHICmdList.EnqueueLambda(TEXT("RHIEndDrawingViewportPresent"), [ViewportRHI, PresentArgs, bWaitForFrameSemaphore](FRHICommandListImmediate& ExecutingCmdList)
		{
			RHIFrameInfoSetPresentCounter(PresentArgs.FrameCounter, GRHIPresentCounter);

			FMetalRHICommandContext& Context = FMetalRHICommandContext::Get(ExecutingCmdList);
			*bWaitForFrameSemaphore = Context.EndDrawingViewportPresent(ResourceCast(ViewportRHI), PresentArgs);
		});
	}

	// Commit CB_present_N immediately so CoreAnimation receives this frame BEFORE RHIThread blocks on FrameSemaphore / CADisplayLink.
	RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);

	{
		FRHICommandListScopedPipeline PipelineScope(RHICmdList, ERHIPipeline::Graphics);
		RHICmdList.EnqueueLambda(TEXT("RHIEndDrawingViewportPace"), [PresentArgs, bWaitForFrameSemaphore](FRHICommandListImmediate& ExecutingCmdList)
		{
			FMetalRHICommandContext& Context = FMetalRHICommandContext::Get(ExecutingCmdList);
			Context.EndDrawingViewportPace(PresentArgs, *bWaitForFrameSemaphore);
		});
	}
#else
	{
		FRHICommandListScopedPipeline PipelineScope(RHICmdList, ERHIPipeline::Graphics);
	    RHICmdList.EnqueueLambda(TEXT("RHIEndDrawingViewport"), [ViewportRHI, PresentArgs](FRHICommandListImmediate& ExecutingCmdList)
	    {
			// Not all platforms have control on the Present Counter, correlate the information FrameCounter -> PresentCounter before Presenting the frame
			RHIFrameInfoSetPresentCounter(PresentArgs.FrameCounter, GRHIPresentCounter);

			FMetalRHICommandContext& Context = FMetalRHICommandContext::Get(ExecutingCmdList);
			Context.EndDrawingViewport(ResourceCast(ViewportRHI), PresentArgs);
	    });
	}
#endif
}

FTextureRHIRef FMetalDynamicRHI::RHIGetViewportBackBuffer(FRHIViewport* ViewportRHI)
{
    MTL_SCOPED_AUTORELEASE_POOL;
    
	FMetalViewport* Viewport = ResourceCast(ViewportRHI);
	return FTextureRHIRef(Viewport->GetBackBuffer(EMetalViewportAccessRenderer, TOptional<int32>()).GetReference());
}

FTextureRHIRef FMetalDynamicRHI::RHIGetViewportBackBufferAtLayerIndex(FRHIViewport* ViewportRHI, uint32 DrawLayerIndex)
{
	MTL_SCOPED_AUTORELEASE_POOL;
	
	FMetalViewport* Viewport = ResourceCast(ViewportRHI);
	return FTextureRHIRef(Viewport->GetBackBuffer(EMetalViewportAccessRenderer, DrawLayerIndex).GetReference());
}
