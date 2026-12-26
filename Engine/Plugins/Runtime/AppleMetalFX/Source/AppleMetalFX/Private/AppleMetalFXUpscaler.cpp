// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AppleMetalFXUpscaler.h"

#include "AppleMetalFXShaders.h"
#include "HAL/CriticalSection.h"
#include "HAL/IConsoleManager.h"
#include "IMetalDynamicRHI.h"
#include "RHIStaticStates.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "SceneRendering.h"
#include "ScreenPass.h"
#include "StereoRendering.h"
#include "SystemTextures.h"

#include <atomic>

#if PLATFORM_MAC || PLATFORM_IOS
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#endif

DEFINE_LOG_CATEGORY(LogAppleMetalFX);

namespace AppleMetalFX
{
	static TAutoConsoleVariable<int32> CVarMetalFXEnable(
		TEXT("r.MetalFX.Enable"),
		0,
		TEXT("Enable native Apple MetalFX upscaling on Metal (macOS 13+ / iOS 16+). 0: Off (default, stock UE upscaler), 1: On."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<int32> CVarMetalFXMode(
		TEXT("r.MetalFX.Mode"),
		0,
		TEXT("MetalFX upscaling mode when r.MetalFX.Enable=1.\n")
		TEXT("  0: Auto (Temporal for temporal AA/TSR views, Spatial for spatial-upscale views)\n")
		TEXT("  1: Temporal only (MTLFXTemporalScaler)\n")
		TEXT("  2: Spatial only (MTLFXSpatialScaler)"),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<int32> CVarMetalFXSpatialColorMode(
		TEXT("r.MetalFX.SpatialColorMode"),
		-1,
		TEXT("Color processing mode for MTLFXSpatialScaler (-1: auto from pixel format, 0: Perceptual, 1: Linear, 2: HDR)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<int32> CVarMetalFXAutoExposure(
		TEXT("r.MetalFX.AutoExposure"),
		1,
		TEXT("Enable MTLFXTemporalScaler automatic exposure estimation (default 1)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarMetalFXJitterSign(
		TEXT("r.MetalFX.JitterSign"),
		-1.0f,
		TEXT("Sign multiplier applied to UE TemporalJitterPixels when passed to MTLFXTemporalScaler (default -1.0)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarMetalFXMinScreenPercentage(
		TEXT("r.MetalFX.MinScreenPercentage"),
		50.0f,
		TEXT("Minimum screen percentage advertised to dynamic resolution for MetalFX temporal upscaling (default 50)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarMetalFXMaxScreenPercentage(
		TEXT("r.MetalFX.MaxScreenPercentage"),
		100.0f,
		TEXT("Maximum screen percentage advertised to dynamic resolution for MetalFX temporal upscaling (default 100)."),
		ECVF_RenderThreadSafe);

	namespace
	{
		static const TCHAR* const GMetalFXTemporalDebugName = TEXT("AppleMetalFXTemporal");
		static const TCHAR* const GMetalFXSpatialDebugName = TEXT("AppleMetalFXSpatial");

		static void ReleaseObjCPtrImmediate(void* Ptr)
		{
			if (!Ptr)
			{
				return;
			}
#if PLATFORM_MAC || PLATFORM_IOS
			@autoreleasepool
			{
#if __has_feature(objc_arc)
				id Owned = (__bridge_transfer id)Ptr;
				(void)Owned;
#else
				id Obj = (id)Ptr;
				[Obj release];
#endif
			}
#endif
		}

		/**
		 * GPU-completion-safe release for MetalFX scalers under MetalRHI's default unretained command buffers.
		 * Routes through FMetalDynamicRHI::DeferredDelete whenever MetalRHI is live so internal scaler
		 * history textures and pipelines are never freed while referenced by in-flight GPU work.
		 */
		static void DeferredReleaseObjCPtr(void*& Ptr)
		{
			if (!Ptr)
			{
				return;
			}
			void* RawPtr = Ptr;
			Ptr = nullptr;

#if PLATFORM_MAC || PLATFORM_IOS
			if (IsRHIMetal() && GIsRHIInitialized && GDynamicRHI != nullptr)
			{
				GetIMetalDynamicRHI()->RHIDeferredDelete([RawPtr]()
				{
					ReleaseObjCPtrImmediate(RawPtr);
				});
				return;
			}
#endif
			ReleaseObjCPtrImmediate(RawPtr);
		}

		static void* AdoptOwnedObjC(id Obj)
		{
			if (!Obj)
			{
				return nullptr;
			}
#if __has_feature(objc_arc)
			return (__bridge_retained void*)Obj;
#else
			// Caller passes a +1 owned object returned from new*WithDevice:
			return (void*)Obj;
#endif
		}

		static void GetDeviceTemporalScaleLimits(float& OutMinScale, float& OutMaxScale)
		{
			OutMinScale = 1.0f;
			OutMaxScale = 2.0f;
#if PLATFORM_MAC || PLATFORM_IOS
			if (IsRHIMetal() && GDynamicRHI != nullptr)
			{
				if (@available(macOS 14.0, iOS 17.0, *))
				{
					if (NSClassFromString(@"MTLFXTemporalScalerDescriptor") != Nil)
					{
						if (MTL::Device* RawDevice = GetIMetalDynamicRHI()->RHIGetDevice())
						{
							id<MTLDevice> ObjCDevice = (__bridge id<MTLDevice>)RawDevice;
							const float MinS = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:ObjCDevice];
							const float MaxS = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:ObjCDevice];
							if (MinS >= 1.0f && MaxS >= MinS)
							{
								OutMinScale = MinS;
								OutMaxScale = MaxS;
							}
						}
					}
				}
			}
#endif
		}

		struct FTemporalScalerKey
		{
			uint32 InputWidth = 0;
			uint32 InputHeight = 0;
			uint32 OutputWidth = 0;
			uint32 OutputHeight = 0;
			uint32 ColorFormat = 0;
			uint32 DepthFormat = 0;
			uint32 MotionFormat = 0;
			uint32 OutputFormat = 0;
			bool bAutoExposure = true;

			bool operator==(const FTemporalScalerKey& Other) const
			{
				return InputWidth == Other.InputWidth
					&& InputHeight == Other.InputHeight
					&& OutputWidth == Other.OutputWidth
					&& OutputHeight == Other.OutputHeight
					&& ColorFormat == Other.ColorFormat
					&& DepthFormat == Other.DepthFormat
					&& MotionFormat == Other.MotionFormat
					&& OutputFormat == Other.OutputFormat
					&& bAutoExposure == Other.bAutoExposure;
			}
		};

		class FMetalFXTemporalHistory final : public UE::Renderer::Private::ITemporalUpscaler::IHistory, public FRefCountedObject
		{
		public:
			FMetalFXTemporalHistory() = default;

			virtual ~FMetalFXTemporalHistory() override
			{
				DeferredReleaseObjCPtr(ScalerPtr);
			}

			virtual void AddRef() const override final { FRefCountedObject::AddRef(); }
			virtual FReturnedRefCountValue Release() const override final { return FRefCountedObject::Release(); }
			virtual FReturnedRefCountValue GetRefCount() const override final { return FRefCountedObject::GetRefCount(); }

			virtual const TCHAR* GetDebugName() const override { return GMetalFXTemporalDebugName; }
			virtual uint64 GetGPUSizeBytes() const override { return EstimatedGpuBytes.load(std::memory_order_relaxed); }

			// Only mutated in-order on the RHI thread inside RHIEncodeToCurrentCommandBuffer
			void* ScalerPtr = nullptr;
			FTemporalScalerKey CachedKey;
			std::atomic<uint64> EstimatedGpuBytes{ 0 };
		};

		struct FSpatialScalerKey
		{
			uint32 InputWidth = 0;
			uint32 InputHeight = 0;
			uint32 OutputWidth = 0;
			uint32 OutputHeight = 0;
			uint32 ColorFormat = 0;
			uint32 OutputFormat = 0;
			int32 ColorMode = 0;

			bool operator==(const FSpatialScalerKey& Other) const
			{
				return InputWidth == Other.InputWidth
					&& InputHeight == Other.InputHeight
					&& OutputWidth == Other.OutputWidth
					&& OutputHeight == Other.OutputHeight
					&& ColorFormat == Other.ColorFormat
					&& OutputFormat == Other.OutputFormat
					&& ColorMode == Other.ColorMode;
			}
		};

		struct FSpatialScalerPoolEntry
		{
			FSpatialScalerKey Key;
			void* ScalerPtr = nullptr;
		};

		static FCriticalSection GSpatialPoolCS;
		static TArray<FSpatialScalerPoolEntry> GSpatialScalerPool;
		static constexpr int32 GMaxPooledSpatialScalers = 6;

		/**
		 * Exclusive lease check-out: removes an idle scaler from the pool (or creates a new one)
		 * and hands +1 ownership to the caller so parallel encoders never alias or race on the same scaler.
		 */
		static void* AcquireSpatialScalerLease(
			id<MTLDevice> Device,
			const FSpatialScalerKey& Key) API_AVAILABLE(macos(13.0), ios(16.0))
		{
			{
				FScopeLock Lock(&GSpatialPoolCS);
				for (int32 Index = 0; Index < GSpatialScalerPool.Num(); ++Index)
				{
					if (GSpatialScalerPool[Index].Key == Key && GSpatialScalerPool[Index].ScalerPtr != nullptr)
					{
						void* Leased = GSpatialScalerPool[Index].ScalerPtr;
						GSpatialScalerPool.RemoveAt(Index);
						return Leased;
					}
				}
			}

			MTLFXSpatialScalerDescriptor* Desc = [[MTLFXSpatialScalerDescriptor alloc] init];
			Desc.colorTextureFormat = static_cast<MTLPixelFormat>(Key.ColorFormat);
			Desc.outputTextureFormat = static_cast<MTLPixelFormat>(Key.OutputFormat);
			Desc.inputWidth = Key.InputWidth;
			Desc.inputHeight = Key.InputHeight;
			Desc.outputWidth = Key.OutputWidth;
			Desc.outputHeight = Key.OutputHeight;
			Desc.colorProcessingMode = static_cast<MTLFXSpatialScalerColorProcessingMode>(Key.ColorMode);

			id<MTLFXSpatialScaler> NewScaler = [Desc newSpatialScalerWithDevice:Device];
#if !__has_feature(objc_arc)
			[Desc release];
#endif
			return NewScaler ? AdoptOwnedObjC(NewScaler) : nullptr;
		}

		/** Returns an exclusively leased spatial scaler back to the idle pool (or retires it GPU-safely on overflow). */
		static void ReturnSpatialScalerLease(const FSpatialScalerKey& Key, void*& LeasedPtr)
		{
			if (!LeasedPtr)
			{
				return;
			}

			void* EvictedPtr = nullptr;
			{
				FScopeLock Lock(&GSpatialPoolCS);
				if (GSpatialScalerPool.Num() >= GMaxPooledSpatialScalers)
				{
					EvictedPtr = GSpatialScalerPool.Last().ScalerPtr;
					GSpatialScalerPool.Pop();
				}
				FSpatialScalerPoolEntry Entry;
				Entry.Key = Key;
				Entry.ScalerPtr = LeasedPtr;
				GSpatialScalerPool.Insert(Entry, 0);
				LeasedPtr = nullptr;
			}

			if (EvictedPtr)
			{
				DeferredReleaseObjCPtr(EvictedPtr);
			}
		}

		static bool IsFloatHDRPixelFormat(EPixelFormat Format)
		{
			switch (Format)
			{
			case PF_FloatRGBA:
			case PF_FloatRGB:
			case PF_FloatR11G11B10:
			case PF_A32B32G32R32F:
			case PF_R32_FLOAT:
			case PF_G16R16F:
			case PF_G32R32F:
				return true;
			default:
				return false;
			}
		}

		static bool IsSupportedMetalFXColorFormat(EPixelFormat Format, ETextureCreateFlags Flags)
		{
			// Reject sRGB textures for UAV-backed MetalFX outputs to avoid linear/sRGB mismatch on blit/copy
			if (EnumHasAnyFlags(Flags, TexCreate_SRGB))
			{
				return false;
			}
			switch (Format)
			{
			case PF_FloatRGBA:
			case PF_FloatR11G11B10:
			case PF_B8G8R8A8:
			case PF_R8G8B8A8:
			case PF_A2B10G10R10:
				return true;
			default:
				return false;
			}
		}

		/** Guaranteed-valid full-resolution fallback preserving PostProcessing.cpp OutputViewRect invariants. */
		static UE::Renderer::Private::ITemporalUpscaler::FOutputs AddTemporalFallbackPass(
			FRDGBuilder& GraphBuilder,
			const FSceneView& View,
			const UE::Renderer::Private::ITemporalUpscaler::FInputs& Inputs)
		{
			const FIntRect OutputViewRect = Inputs.OutputViewRect;
			const FIntPoint OutputExtent(
				FMath::Max(1, OutputViewRect.Max.X),
				FMath::Max(1, OutputViewRect.Max.Y));

			FRDGTextureRef FallbackOutput = GraphBuilder.CreateTexture(
				FRDGTextureDesc::Create2D(
					OutputExtent,
					Inputs.SceneColor.IsValid() ? Inputs.SceneColor.Texture->Desc.Format : PF_FloatRGBA,
					FClearValueBinding::Black,
					TexCreate_ShaderResource | TexCreate_RenderTargetable | TexCreate_UAV),
				TEXT("MetalFX.TemporalFallbackOutput"));

			if (Inputs.SceneColor.IsValid()
				&& Inputs.SceneColor.ViewRect.Size().X > 0
				&& Inputs.SceneColor.ViewRect.Size().Y > 0
				&& OutputViewRect.Size().X > 0
				&& OutputViewRect.Size().Y > 0)
			{
				AddDrawTexturePass(
					GraphBuilder,
					FScreenPassViewInfo(View),
					Inputs.SceneColor.Texture,
					FallbackOutput,
					Inputs.SceneColor.ViewRect.Min,
					Inputs.SceneColor.ViewRect.Size(),
					OutputViewRect.Min,
					OutputViewRect.Size(),
					TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI());
			}
			else
			{
				AddClearRenderTargetPass(GraphBuilder, FallbackOutput, FLinearColor::Black);
			}

			UE::Renderer::Private::ITemporalUpscaler::FOutputs Out;
			Out.FullRes = FScreenPassTexture(FallbackOutput, OutputViewRect);
			// Reset history after a fallback frame so the next valid frame starts cleanly
			Out.NewHistory = new FMetalFXTemporalHistory();
			return Out;
		}
	} // namespace

	bool IsMetalFXEnabled()
	{
		return CVarMetalFXEnable.GetValueOnAnyThread() != 0;
	}

	bool IsTemporalScalerSupported()
	{
		if (!IsRHIMetal())
		{
			return false;
		}

		static std::atomic<int32> CachedSupport{ -1 };
		const int32 Cached = CachedSupport.load(std::memory_order_acquire);
		if (Cached >= 0)
		{
			return Cached != 0;
		}

		bool bSupported = false;
#if PLATFORM_MAC || PLATFORM_IOS
		if (@available(macOS 13.0, iOS 16.0, *))
		{
			if (NSClassFromString(@"MTLFXTemporalScalerDescriptor") != Nil)
			{
				MTL::Device* RawDevice = GetIMetalDynamicRHI()->RHIGetDevice();
				if (RawDevice)
				{
					id<MTLDevice> ObjCDevice = (__bridge id<MTLDevice>)RawDevice;
					bSupported = ([MTLFXTemporalScalerDescriptor supportsDevice:ObjCDevice] == YES);
				}
			}
		}
#endif
		CachedSupport.store(bSupported ? 1 : 0, std::memory_order_release);
		UE_LOG(LogAppleMetalFX, Log, TEXT("MetalFX Temporal Scaler support: %s"), bSupported ? TEXT("Available") : TEXT("Unavailable"));
		return bSupported;
	}

	bool IsSpatialScalerSupported()
	{
		if (!IsRHIMetal())
		{
			return false;
		}

		static std::atomic<int32> CachedSupport{ -1 };
		const int32 Cached = CachedSupport.load(std::memory_order_acquire);
		if (Cached >= 0)
		{
			return Cached != 0;
		}

		bool bSupported = false;
#if PLATFORM_MAC || PLATFORM_IOS
		if (@available(macOS 13.0, iOS 16.0, *))
		{
			if (NSClassFromString(@"MTLFXSpatialScalerDescriptor") != Nil)
			{
				MTL::Device* RawDevice = GetIMetalDynamicRHI()->RHIGetDevice();
				if (RawDevice)
				{
					id<MTLDevice> ObjCDevice = (__bridge id<MTLDevice>)RawDevice;
					bSupported = ([MTLFXSpatialScalerDescriptor supportsDevice:ObjCDevice] == YES);
				}
			}
		}
#endif
		CachedSupport.store(bSupported ? 1 : 0, std::memory_order_release);
		UE_LOG(LogAppleMetalFX, Log, TEXT("MetalFX Spatial Scaler support: %s"), bSupported ? TEXT("Available") : TEXT("Unavailable"));
		return bSupported;
	}

	void ShutdownCaches()
	{
		TArray<void*> ToRelease;
		{
			FScopeLock Lock(&GSpatialPoolCS);
			ToRelease.Reserve(GSpatialScalerPool.Num());
			for (FSpatialScalerPoolEntry& Entry : GSpatialScalerPool)
			{
				if (Entry.ScalerPtr)
				{
					ToRelease.Add(Entry.ScalerPtr);
					Entry.ScalerPtr = nullptr;
				}
			}
			GSpatialScalerPool.Empty();
		}

		for (void*& Ptr : ToRelease)
		{
			DeferredReleaseObjCPtr(Ptr);
		}
	}

	// ========================================================================
	// FMetalFXTemporalUpscaler
	// ========================================================================

	BEGIN_SHADER_PARAMETER_STRUCT(FMetalFXTemporalPassParameters, )
		RDG_TEXTURE_ACCESS(ColorTexture, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(DepthTexture, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(MotionTexture, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(OutputTexture, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	const TCHAR* FMetalFXTemporalUpscaler::GetStaticDebugName()
	{
		return GMetalFXTemporalDebugName;
	}

	const TCHAR* FMetalFXTemporalUpscaler::GetDebugName() const
	{
		return GMetalFXTemporalDebugName;
	}

	float FMetalFXTemporalUpscaler::GetMinUpsampleResolutionFraction() const
	{
		float DeviceMinScale = 1.0f;
		float DeviceMaxScale = 2.0f;
		GetDeviceTemporalScaleLimits(DeviceMinScale, DeviceMaxScale);
		const float DeviceMinFraction = (DeviceMaxScale > 0.0f) ? (1.0f / DeviceMaxScale) : 0.5f;
		const float ConfiguredFraction = FMath::Clamp(CVarMetalFXMinScreenPercentage.GetValueOnAnyThread(), 33.33f, 100.0f) * 0.01f;
		return FMath::Clamp(ConfiguredFraction, DeviceMinFraction, 1.0f);
	}

	float FMetalFXTemporalUpscaler::GetMaxUpsampleResolutionFraction() const
	{
		float DeviceMinScale = 1.0f;
		float DeviceMaxScale = 2.0f;
		GetDeviceTemporalScaleLimits(DeviceMinScale, DeviceMaxScale);
		const float DeviceMaxFraction = (DeviceMinScale > 0.0f) ? FMath::Min(1.0f, 1.0f / DeviceMinScale) : 1.0f;
		const float ConfiguredFraction = FMath::Clamp(CVarMetalFXMaxScreenPercentage.GetValueOnAnyThread(), 50.0f, 100.0f) * 0.01f;
		return FMath::Clamp(FMath::Max(GetMinUpsampleResolutionFraction(), ConfiguredFraction), GetMinUpsampleResolutionFraction(), DeviceMaxFraction);
	}

	UE::Renderer::Private::ITemporalUpscaler* FMetalFXTemporalUpscaler::Fork_GameThread(const FSceneViewFamily& ViewFamily) const
	{
		return new FMetalFXTemporalUpscaler();
	}

	UE::Renderer::Private::ITemporalUpscaler::FOutputs FMetalFXTemporalUpscaler::AddPasses(
		FRDGBuilder& GraphBuilder,
		const FSceneView& View,
		const FInputs& Inputs) const
	{
		const FIntRect InputViewRect = Inputs.SceneColor.ViewRect;
		const FIntPoint InputViewSize = InputViewRect.Size();
		const FIntRect OutputViewRect = Inputs.OutputViewRect;
		const FIntPoint OutputViewSize = OutputViewRect.Size();

		float DeviceMinScale = 1.0f;
		float DeviceMaxScale = 2.0f;
		GetDeviceTemporalScaleLimits(DeviceMinScale, DeviceMaxScale);

		const bool bValidInputs =
			Inputs.SceneColor.IsValid() &&
			Inputs.SceneDepth.IsValid() &&
			Inputs.SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D &&
			Inputs.SceneDepth.Texture->Desc.Dimension == ETextureDimension::Texture2D &&
			IsSupportedMetalFXColorFormat(Inputs.SceneColor.Texture->Desc.Format, Inputs.SceneColor.Texture->Desc.Flags) &&
			InputViewSize.X > 0 && InputViewSize.Y > 0 &&
			OutputViewSize.X > 0 && OutputViewSize.Y > 0 &&
			InputViewSize.X <= OutputViewSize.X && InputViewSize.Y <= OutputViewSize.Y &&
			Inputs.SceneDepth.ViewRect.Size() == InputViewSize &&
			Inputs.SceneColor.Texture->Desc.Extent.X >= InputViewRect.Max.X &&
			Inputs.SceneColor.Texture->Desc.Extent.Y >= InputViewRect.Max.Y &&
			Inputs.SceneDepth.Texture->Desc.Extent.X >= Inputs.SceneDepth.ViewRect.Max.X &&
			Inputs.SceneDepth.Texture->Desc.Extent.Y >= Inputs.SceneDepth.ViewRect.Max.Y;

		const float ScaleX = bValidInputs ? (float(OutputViewSize.X) / float(InputViewSize.X)) : 0.0f;
		const float ScaleY = bValidInputs ? (float(OutputViewSize.Y) / float(InputViewSize.Y)) : 0.0f;
		const bool bScaleSupported = bValidInputs
			&& ScaleX >= DeviceMinScale && ScaleX <= DeviceMaxScale
			&& ScaleY >= DeviceMinScale && ScaleY <= DeviceMaxScale;

		if (!bValidInputs || !bScaleSupported || !IsTemporalScalerSupported())
		{
			return AddTemporalFallbackPass(GraphBuilder, View, Inputs);
		}

		TRefCountPtr<FMetalFXTemporalHistory> History;
		if (Inputs.PrevHistory && Inputs.PrevHistory->GetDebugName() == GMetalFXTemporalDebugName)
		{
			History = static_cast<FMetalFXTemporalHistory*>(Inputs.PrevHistory.GetReference());
		}
		else
		{
			History = new FMetalFXTemporalHistory();
		}

		// MetalFX requires inputTexture.width <= outputTexture.width && inputTexture.height <= outputTexture.height
		// and input content starting at (0,0). QuantizeSceneBufferSize commonly pads SceneColor (e.g. 1920x1088 for
		// 1920x1080 output), so copy into a tight InputViewSize (or clamped <= OutputViewSize) texture whenever needed.
		FRDGTextureRef ColorTexture = Inputs.SceneColor.Texture;
		const FIntPoint SceneColorExtent = Inputs.SceneColor.Texture->Desc.Extent;
		const bool bNeedsTightColorCopy =
			(InputViewRect.Min != FIntPoint::ZeroValue)
			|| (SceneColorExtent.X > OutputViewSize.X)
			|| (SceneColorExtent.Y > OutputViewSize.Y);
		if (bNeedsTightColorCopy)
		{
			FRDGTextureDesc TightColorDesc = FRDGTextureDesc::Create2D(
				InputViewSize,
				Inputs.SceneColor.Texture->Desc.Format,
				FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable);
			ColorTexture = GraphBuilder.CreateTexture(TightColorDesc, TEXT("MetalFX.ColorInput"));

			FRHICopyTextureInfo CopyInfo;
			CopyInfo.Size = FIntVector(InputViewSize.X, InputViewSize.Y, 1);
			CopyInfo.SourcePosition = FIntVector(InputViewRect.Min.X, InputViewRect.Min.Y, 0);
			CopyInfo.DestPosition = FIntVector::ZeroValue;
			AddCopyTexturePass(GraphBuilder, Inputs.SceneColor.Texture, ColorTexture, CopyInfo);
		}

		// Match Depth & Motion extents to ColorTexture extent (guaranteed <= OutputViewSize)
		const FIntPoint InputTextureExtent = ColorTexture->Desc.Extent;

		FRDGTextureRef PreparedDepth = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(
				InputTextureExtent,
				PF_R32_FLOAT,
				FClearValueBinding::None,
				TexCreate_ShaderResource | TexCreate_UAV),
			TEXT("MetalFX.PreparedDepth"));

		FRDGTextureRef PreparedMotion = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(
				InputTextureExtent,
				PF_G16R16F,
				FClearValueBinding::None,
				TexCreate_ShaderResource | TexCreate_UAV),
			TEXT("MetalFX.PreparedMotion"));

		// Pass 1: Convert UE depth + encoded velocity into MetalFX R32F depth + RG16F pixel motion vectors
		{
			FRDGTextureRef BlackDummy = GSystemTextures.GetBlackDummy(GraphBuilder);
			const bool bHasVelocity = Inputs.SceneVelocity.IsValid()
				&& Inputs.SceneVelocity.Texture != nullptr
				&& Inputs.SceneVelocity.Texture != BlackDummy
				&& Inputs.SceneVelocity.Texture->Desc.Dimension == ETextureDimension::Texture2D
				&& Inputs.SceneVelocity.ViewRect.Size() == InputViewSize
				&& Inputs.SceneVelocity.Texture->Desc.Extent.X >= Inputs.SceneVelocity.ViewRect.Max.X
				&& Inputs.SceneVelocity.Texture->Desc.Extent.Y >= Inputs.SceneVelocity.ViewRect.Max.Y;

			auto* PrepParams = GraphBuilder.AllocParameters<FMetalFXPrepareInputsCS::FParameters>();
			PrepParams->View = View.ViewUniformBuffer;
			PrepParams->SceneDepthTexture = Inputs.SceneDepth.Texture;
			PrepParams->SceneVelocityTexture = bHasVelocity ? Inputs.SceneVelocity.Texture : BlackDummy;
			PrepParams->InputViewRectMin = Inputs.SceneDepth.ViewRect.Min;
			PrepParams->VelocityViewRectMin = bHasVelocity ? Inputs.SceneVelocity.ViewRect.Min : FIntPoint::ZeroValue;
			PrepParams->InputViewSize = InputViewSize;
			PrepParams->InvInputViewSize = FVector2f(1.0f / float(InputViewSize.X), 1.0f / float(InputViewSize.Y));
			PrepParams->bHasVelocityTexture = bHasVelocity ? 1u : 0u;
			PrepParams->OutDepthTexture = GraphBuilder.CreateUAV(PreparedDepth);
			PrepParams->OutMotionTexture = GraphBuilder.CreateUAV(PreparedMotion);

			const FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
			TShaderMapRef<FMetalFXPrepareInputsCS> ComputeShader(GlobalShaderMap);

			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("MetalFX.PrepareInputs %dx%d", InputViewSize.X, InputViewSize.Y),
				ComputeShader,
				PrepParams,
				FComputeShaderUtils::GetGroupCount(InputViewSize, FMetalFXPrepareInputsCS::ThreadGroupSize));
		}

		// Allocate tight MetalFX output texture (private storage, ShaderRead + ShaderWrite + RenderTarget)
		FRDGTextureRef MetalFXOutput = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(
				OutputViewSize,
				Inputs.SceneColor.Texture->Desc.Format,
				FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable),
			TEXT("MetalFX.TemporalOutput"));

		const bool bResetHistory = View.bCameraCut || !Inputs.PrevHistory.IsValid();
		const float JitterSign = CVarMetalFXJitterSign.GetValueOnRenderThread();
		const FVector2f JitterOffset = Inputs.TemporalJitterPixels * JitterSign;
		const float PreExposure = (Inputs.PreExposure > 0.0f) ? Inputs.PreExposure : 1.0f;
		const bool bAutoExposure = (CVarMetalFXAutoExposure.GetValueOnRenderThread() != 0);

		// Pass 2: Encode MTLFXTemporalScaler directly into MetalRHI's current command buffer
		auto* PassParams = GraphBuilder.AllocParameters<FMetalFXTemporalPassParameters>();
		PassParams->ColorTexture = ColorTexture;
		PassParams->DepthTexture = PreparedDepth;
		PassParams->MotionTexture = PreparedMotion;
		PassParams->OutputTexture = MetalFXOutput;

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("MetalFX.TemporalUpscale %dx%d -> %dx%d",
				InputViewSize.X, InputViewSize.Y, OutputViewSize.X, OutputViewSize.Y),
			PassParams,
			ERDGPassFlags::Compute | ERDGPassFlags::NeverCull,
			[PassParams, History, InputViewSize, OutputViewSize, JitterOffset, PreExposure, bResetHistory, bAutoExposure](FRHICommandList& RHICmdList)
			{
				FRHITexture* ColorRHI = PassParams->ColorTexture->GetRHI();
				FRHITexture* DepthRHI = PassParams->DepthTexture->GetRHI();
				FRHITexture* MotionRHI = PassParams->MotionTexture->GetRHI();
				FRHITexture* OutputRHI = PassParams->OutputTexture->GetRHI();

				RHICmdList.EnqueueLambda(
					[ColorRHI, DepthRHI, MotionRHI, OutputRHI, History, InputViewSize, OutputViewSize, JitterOffset, PreExposure, bResetHistory, bAutoExposure](FRHICommandList& RHIThreadCmdList)
					{
#if PLATFORM_MAC || PLATFORM_IOS
						if (@available(macOS 13.0, iOS 16.0, *))
						{
							GetIMetalDynamicRHI()->RHIEncodeToCurrentCommandBuffer(RHIThreadCmdList, [&](MTL::CommandBuffer* MTLCmdBuf, MTL::Fence* ActiveFence)
							{
								if (!MTLCmdBuf || !ColorRHI || !DepthRHI || !MotionRHI || !OutputRHI)
								{
									return;
								}

								id<MTLCommandBuffer> ObjCCmdBuf = (__bridge id<MTLCommandBuffer>)MTLCmdBuf;
								id<MTLTexture> ColorTex = (__bridge id<MTLTexture>)static_cast<MTL::Texture*>(ColorRHI->GetNativeResource());
								id<MTLTexture> DepthTex = (__bridge id<MTLTexture>)static_cast<MTL::Texture*>(DepthRHI->GetNativeResource());
								id<MTLTexture> MotionTex = (__bridge id<MTLTexture>)static_cast<MTL::Texture*>(MotionRHI->GetNativeResource());
								id<MTLTexture> OutputTex = (__bridge id<MTLTexture>)static_cast<MTL::Texture*>(OutputRHI->GetNativeResource());
								if (!ColorTex || !DepthTex || !MotionTex || !OutputTex)
								{
									return;
								}

								FTemporalScalerKey Key;
								Key.InputWidth = static_cast<uint32>(ColorTex.width);
								Key.InputHeight = static_cast<uint32>(ColorTex.height);
								Key.OutputWidth = static_cast<uint32>(OutputTex.width);
								Key.OutputHeight = static_cast<uint32>(OutputTex.height);
								Key.ColorFormat = static_cast<uint32>(ColorTex.pixelFormat);
								Key.DepthFormat = static_cast<uint32>(DepthTex.pixelFormat);
								Key.MotionFormat = static_cast<uint32>(MotionTex.pixelFormat);
								Key.OutputFormat = static_cast<uint32>(OutputTex.pixelFormat);
								Key.bAutoExposure = bAutoExposure;

								bool bRecreated = false;
								if (History->ScalerPtr == nullptr || !(History->CachedKey == Key))
								{
									// GPU-safe deferred release of previous scaler before replacing it
									DeferredReleaseObjCPtr(History->ScalerPtr);

									id<MTLDevice> ObjCDevice = (__bridge id<MTLDevice>)GetIMetalDynamicRHI()->RHIGetDevice();
									MTLFXTemporalScalerDescriptor* Desc = [[MTLFXTemporalScalerDescriptor alloc] init];
									Desc.colorTextureFormat = ColorTex.pixelFormat;
									Desc.depthTextureFormat = DepthTex.pixelFormat;
									Desc.motionTextureFormat = MotionTex.pixelFormat;
									Desc.outputTextureFormat = OutputTex.pixelFormat;
									Desc.inputWidth = Key.InputWidth;
									Desc.inputHeight = Key.InputHeight;
									Desc.outputWidth = Key.OutputWidth;
									Desc.outputHeight = Key.OutputHeight;
									Desc.autoExposureEnabled = bAutoExposure ? YES : NO;
									Desc.inputContentPropertiesEnabled = YES;

									if (@available(macOS 14.0, iOS 17.0, *))
									{
										Desc.inputContentMinScale = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:ObjCDevice];
										Desc.inputContentMaxScale = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:ObjCDevice];
									}
									else
									{
										Desc.inputContentMinScale = 1.0f;
										Desc.inputContentMaxScale = 2.0f;
									}

									id<MTLFXTemporalScaler> NewScaler = [Desc newTemporalScalerWithDevice:ObjCDevice];
#if !__has_feature(objc_arc)
									[Desc release];
#endif
									if (NewScaler)
									{
										History->ScalerPtr = AdoptOwnedObjC(NewScaler);
										History->CachedKey = Key;
										History->EstimatedGpuBytes.store(
											static_cast<uint64>(Key.OutputWidth) * static_cast<uint64>(Key.OutputHeight) * 16ULL,
											std::memory_order_relaxed);
										bRecreated = true;
									}
									else
									{
										UE_LOG(LogAppleMetalFX, Warning, TEXT("Failed to create MTLFXTemporalScaler (%ux%u -> %ux%u, fmt=%u)."),
											Key.InputWidth, Key.InputHeight, Key.OutputWidth, Key.OutputHeight, Key.ColorFormat);
									}
								}

								id<MTLFXTemporalScaler> Scaler = (__bridge id<MTLFXTemporalScaler>)History->ScalerPtr;
								if (!Scaler)
								{
									return;
								}

								Scaler.colorTexture = ColorTex;
								Scaler.depthTexture = DepthTex;
								Scaler.motionTexture = MotionTex;
								Scaler.outputTexture = OutputTex;
								Scaler.inputContentWidth = static_cast<NSUInteger>(InputViewSize.X);
								Scaler.inputContentHeight = static_cast<NSUInteger>(InputViewSize.Y);
								Scaler.jitterOffsetX = JitterOffset.X;
								Scaler.jitterOffsetY = JitterOffset.Y;
								Scaler.motionVectorScaleX = 1.0f;
								Scaler.motionVectorScaleY = 1.0f;
								Scaler.preExposure = PreExposure;
								Scaler.depthReversed = YES;
								Scaler.reset = (bResetHistory || bRecreated) ? YES : NO;
								Scaler.fence = ActiveFence ? (__bridge id<MTLFence>)ActiveFence : nil;

								[Scaler encodeToCommandBuffer:ObjCCmdBuf];
							});
						}
#endif
					});
			});

		// Handle non-zero OutputViewRect.Min (split-screen / stereo / sub-rect views) so OutputViewRect is always in-bounds
		FRDGTextureRef FinalOutput = MetalFXOutput;
		if (OutputViewRect.Min != FIntPoint::ZeroValue)
		{
			FinalOutput = GraphBuilder.CreateTexture(
				FRDGTextureDesc::Create2D(
					OutputViewRect.Max,
					Inputs.SceneColor.Texture->Desc.Format,
					FClearValueBinding::Black,
					TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable),
				TEXT("MetalFX.TemporalOutputOffset"));

			FRHICopyTextureInfo CopyInfo;
			CopyInfo.Size = FIntVector(OutputViewSize.X, OutputViewSize.Y, 1);
			CopyInfo.SourcePosition = FIntVector::ZeroValue;
			CopyInfo.DestPosition = FIntVector(OutputViewRect.Min.X, OutputViewRect.Min.Y, 0);
			AddCopyTexturePass(GraphBuilder, MetalFXOutput, FinalOutput, CopyInfo);
		}

		FOutputs Outputs;
		Outputs.FullRes = FScreenPassTexture(FinalOutput, OutputViewRect);
		Outputs.NewHistory = History;
		return Outputs;
	}

	// ========================================================================
	// FMetalFXSpatialUpscaler
	// ========================================================================

	BEGIN_SHADER_PARAMETER_STRUCT(FMetalFXSpatialPassParameters, )
		RDG_TEXTURE_ACCESS(ColorTexture, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(OutputTexture, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	const TCHAR* FMetalFXSpatialUpscaler::GetDebugName() const
	{
		return GMetalFXSpatialDebugName;
	}

	ISpatialUpscaler* FMetalFXSpatialUpscaler::Fork_GameThread(const FSceneViewFamily& ViewFamily) const
	{
		return new FMetalFXSpatialUpscaler();
	}

	FScreenPassTexture FMetalFXSpatialUpscaler::AddPasses(
		FRDGBuilder& GraphBuilder,
		const FViewInfo& View,
		const FInputs& PassInputs) const
	{
		const FScreenPassTexture& SceneColor = PassInputs.SceneColor;
		const FIntRect InputViewRect = SceneColor.ViewRect;
		const FIntPoint InputViewSize = InputViewRect.Size();

		FIntRect TargetRect;
		if (PassInputs.OverrideOutput.IsValid())
		{
			TargetRect = PassInputs.OverrideOutput.ViewRect;
		}
		else if (PassInputs.Stage == EUpscaleStage::PrimaryToSecondary)
		{
			TargetRect = FIntRect(FIntPoint::ZeroValue, View.GetSecondaryViewRectSize());
		}
		else
		{
			TargetRect = FIntRect(FIntPoint::ZeroValue, View.UnscaledViewRect.Size());
		}

		const FIntPoint OutputViewSize = TargetRect.Size();
		const bool bValidSpatial =
			SceneColor.IsValid()
			&& SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D
			&& IsSupportedMetalFXColorFormat(SceneColor.Texture->Desc.Format, SceneColor.Texture->Desc.Flags)
			&& (!PassInputs.OverrideOutput.IsValid() || !EnumHasAnyFlags(PassInputs.OverrideOutput.Texture->Desc.Flags, TexCreate_SRGB))
			&& InputViewSize.X > 0 && InputViewSize.Y > 0
			&& OutputViewSize.X > 0 && OutputViewSize.Y > 0
			&& InputViewSize.X <= OutputViewSize.X && InputViewSize.Y <= OutputViewSize.Y
			&& SceneColor.Texture->Desc.Extent.X >= InputViewRect.Max.X
			&& SceneColor.Texture->Desc.Extent.Y >= InputViewRect.Max.Y
			&& IsSpatialScalerSupported();

		if (!bValidSpatial)
		{
			return ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, PassInputs, EUpscaleMethod::CatmullRom);
		}

		// Copy into a tight InputViewSize texture whenever origin != (0,0) OR SceneColor has quantized padding > OutputViewSize
		FRDGTextureRef ColorTexture = SceneColor.Texture;
		const FIntPoint SceneColorExtent = SceneColor.Texture->Desc.Extent;
		if (InputViewRect.Min != FIntPoint::ZeroValue || SceneColorExtent.X > OutputViewSize.X || SceneColorExtent.Y > OutputViewSize.Y)
		{
			FRDGTextureDesc TightColorDesc = FRDGTextureDesc::Create2D(
				InputViewSize,
				SceneColor.Texture->Desc.Format,
				FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable);
			ColorTexture = GraphBuilder.CreateTexture(TightColorDesc, TEXT("MetalFX.SpatialInput"));

			FRHICopyTextureInfo CopyInfo;
			CopyInfo.Size = FIntVector(InputViewSize.X, InputViewSize.Y, 1);
			CopyInfo.SourcePosition = FIntVector(InputViewRect.Min.X, InputViewRect.Min.Y, 0);
			CopyInfo.DestPosition = FIntVector::ZeroValue;
			AddCopyTexturePass(GraphBuilder, SceneColor.Texture, ColorTexture, CopyInfo);
		}

		const EPixelFormat UpscaleFormat = ColorTexture->Desc.Format;
		FRDGTextureRef MetalFXOutput = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(
				OutputViewSize,
				UpscaleFormat,
				FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable),
			TEXT("MetalFX.SpatialOutput"));

		int32 SpatialColorMode = CVarMetalFXSpatialColorMode.GetValueOnRenderThread();
		if (SpatialColorMode < 0 || SpatialColorMode > 2)
		{
			SpatialColorMode = IsFloatHDRPixelFormat(UpscaleFormat) ? 2 /*HDR*/ : 0 /*Perceptual*/;
		}

		auto* PassParams = GraphBuilder.AllocParameters<FMetalFXSpatialPassParameters>();
		PassParams->ColorTexture = ColorTexture;
		PassParams->OutputTexture = MetalFXOutput;

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("MetalFX.SpatialUpscale %dx%d -> %dx%d",
				InputViewSize.X, InputViewSize.Y, OutputViewSize.X, OutputViewSize.Y),
			PassParams,
			ERDGPassFlags::Compute | ERDGPassFlags::NeverCull,
			[PassParams, InputViewSize, OutputViewSize, SpatialColorMode](FRHICommandList& RHICmdList)
			{
				FRHITexture* ColorRHI = PassParams->ColorTexture->GetRHI();
				FRHITexture* OutputRHI = PassParams->OutputTexture->GetRHI();

				RHICmdList.EnqueueLambda(
					[ColorRHI, OutputRHI, InputViewSize, OutputViewSize, SpatialColorMode](FRHICommandList& RHIThreadCmdList)
					{
#if PLATFORM_MAC || PLATFORM_IOS
						if (@available(macOS 13.0, iOS 16.0, *))
						{
							GetIMetalDynamicRHI()->RHIEncodeToCurrentCommandBuffer(RHIThreadCmdList, [&](MTL::CommandBuffer* MTLCmdBuf, MTL::Fence* ActiveFence)
							{
								if (!MTLCmdBuf || !ColorRHI || !OutputRHI)
								{
									return;
								}

								id<MTLCommandBuffer> ObjCCmdBuf = (__bridge id<MTLCommandBuffer>)MTLCmdBuf;
								id<MTLTexture> ColorTex = (__bridge id<MTLTexture>)static_cast<MTL::Texture*>(ColorRHI->GetNativeResource());
								id<MTLTexture> OutputTex = (__bridge id<MTLTexture>)static_cast<MTL::Texture*>(OutputRHI->GetNativeResource());
								if (!ColorTex || !OutputTex)
								{
									return;
								}

								FSpatialScalerKey Key;
								Key.InputWidth = static_cast<uint32>(ColorTex.width);
								Key.InputHeight = static_cast<uint32>(ColorTex.height);
								Key.OutputWidth = static_cast<uint32>(OutputTex.width);
								Key.OutputHeight = static_cast<uint32>(OutputTex.height);
								Key.ColorFormat = static_cast<uint32>(ColorTex.pixelFormat);
								Key.OutputFormat = static_cast<uint32>(OutputTex.pixelFormat);
								Key.ColorMode = SpatialColorMode;

								id<MTLDevice> ObjCDevice = (__bridge id<MTLDevice>)GetIMetalDynamicRHI()->RHIGetDevice();
								void* LeasedScaler = AcquireSpatialScalerLease(ObjCDevice, Key);
								if (!LeasedScaler)
								{
									UE_LOG(LogAppleMetalFX, Warning, TEXT("Failed to create MTLFXSpatialScaler (%ux%u -> %ux%u, fmt=%u)."),
										Key.InputWidth, Key.InputHeight, Key.OutputWidth, Key.OutputHeight, Key.ColorFormat);
									return;
								}

								id<MTLFXSpatialScaler> Scaler = (__bridge id<MTLFXSpatialScaler>)LeasedScaler;
								Scaler.colorTexture = ColorTex;
								Scaler.outputTexture = OutputTex;
								Scaler.inputContentWidth = static_cast<NSUInteger>(InputViewSize.X);
								Scaler.inputContentHeight = static_cast<NSUInteger>(InputViewSize.Y);
								Scaler.fence = ActiveFence ? (__bridge id<MTLFence>)ActiveFence : nil;
								[Scaler encodeToCommandBuffer:ObjCCmdBuf];

								ReturnSpatialScalerLease(Key, LeasedScaler);
							});
						}
#endif
					});
			});

		if (PassInputs.OverrideOutput.IsValid())
		{
			const bool bFormatAndSrgbMatch =
				(PassInputs.OverrideOutput.Texture->Desc.Format == MetalFXOutput->Desc.Format)
				&& (EnumHasAnyFlags(PassInputs.OverrideOutput.Texture->Desc.Flags, TexCreate_SRGB) == EnumHasAnyFlags(MetalFXOutput->Desc.Flags, TexCreate_SRGB));
			if (bFormatAndSrgbMatch)
			{
				FRHICopyTextureInfo CopyInfo;
				CopyInfo.Size = FIntVector(OutputViewSize.X, OutputViewSize.Y, 1);
				CopyInfo.SourcePosition = FIntVector::ZeroValue;
				CopyInfo.DestPosition = FIntVector(TargetRect.Min.X, TargetRect.Min.Y, 0);
				AddCopyTexturePass(GraphBuilder, MetalFXOutput, PassInputs.OverrideOutput.Texture, CopyInfo);
				return PassInputs.OverrideOutput;
			}
			else
			{
				ISpatialUpscaler::FInputs BlitInputs;
				BlitInputs.OverrideOutput = PassInputs.OverrideOutput;
				BlitInputs.SceneColor = FScreenPassTexture(MetalFXOutput, FIntRect(FIntPoint::ZeroValue, OutputViewSize));
				BlitInputs.Stage = PassInputs.Stage;
				return ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, BlitInputs, EUpscaleMethod::Nearest);
			}
		}

		return FScreenPassTexture(MetalFXOutput, FIntRect(FIntPoint::ZeroValue, OutputViewSize));
	}

	// ========================================================================
	// FMetalFXSceneViewExtension
	// ========================================================================

	FMetalFXSceneViewExtension::FMetalFXSceneViewExtension(const FAutoRegister& AutoRegister)
		: FSceneViewExtensionBase(AutoRegister)
	{
	}

	bool FMetalFXSceneViewExtension::IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const
	{
		return IsMetalFXEnabled() && IsRHIMetal();
	}

	void FMetalFXSceneViewExtension::SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView)
	{
		if (!IsMetalFXEnabled() || !IsRHIMetal() || InView.bIsSceneCapture || !InViewFamily.bRealtimeUpdate)
		{
			return;
		}

		// Never mutate screen-percentage method if another custom upscaler is already installed
		if (InViewFamily.GetTemporalUpscalerInterface() != nullptr || InViewFamily.GetPrimarySpatialUpscalerInterface() != nullptr)
		{
			return;
		}

		// Exclude stereo/XR views from single-2D MetalFX upscaling
		if (IStereoRendering::IsStereoEyeView(InView))
		{
			return;
		}

		const int32 Mode = CVarMetalFXMode.GetValueOnGameThread();
		if (Mode == 1 && IsTemporalScalerSupported())
		{
			if (InView.State != nullptr && IsTemporalAccumulationBasedMethod(InView.AntiAliasingMethod))
			{
				InView.PrimaryScreenPercentageMethod = EPrimaryScreenPercentageMethod::TemporalUpscale;
			}
		}
		else if (Mode == 2 && IsSpatialScalerSupported())
		{
			InView.PrimaryScreenPercentageMethod = EPrimaryScreenPercentageMethod::SpatialUpscale;
		}
	}

	void FMetalFXSceneViewExtension::BeginRenderViewFamily(FSceneViewFamily& InViewFamily)
	{
		if (!IsMetalFXEnabled() || !IsRHIMetal() || !InViewFamily.bRealtimeUpdate || InViewFamily.Views.IsEmpty())
		{
			return;
		}

		// Respect any existing custom upscaler already installed on the view family
		if (InViewFamily.GetTemporalUpscalerInterface() != nullptr || InViewFamily.GetPrimarySpatialUpscalerInterface() != nullptr)
		{
			return;
		}

		// Validate ALL views in the family before installing a family-wide upscaler so stateless/capture/stereo views are never broken
		bool bAllViewsEligibleForTemporal = true;
		bool bAllViewsEligibleForSpatial = true;
		for (const FSceneView* View : InViewFamily.Views)
		{
			if (!View || View->bIsSceneCapture || IStereoRendering::IsStereoEyeView(*View))
			{
				return;
			}
			if (View->State == nullptr || !IsTemporalAccumulationBasedMethod(View->AntiAliasingMethod))
			{
				bAllViewsEligibleForTemporal = false;
			}
		}

		const FSceneView* PrimaryView = InViewFamily.Views[0];
		const int32 Mode = CVarMetalFXMode.GetValueOnGameThread();
		const bool bViewUsesTemporal =
			bAllViewsEligibleForTemporal
			&& (PrimaryView->PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::TemporalUpscale);
		const bool bViewUsesSpatial =
			bAllViewsEligibleForSpatial
			&& (PrimaryView->PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::SpatialUpscale);

		if (((Mode == 1 && bAllViewsEligibleForTemporal) || (Mode == 0 && bViewUsesTemporal)) && IsTemporalScalerSupported())
		{
			InViewFamily.SetTemporalUpscalerInterface(new FMetalFXTemporalUpscaler());
		}
		else if ((Mode == 2 || (Mode == 0 && bViewUsesSpatial)) && IsSpatialScalerSupported())
		{
			InViewFamily.SetPrimarySpatialUpscalerInterface(new FMetalFXSpatialUpscaler());
		}
	}
}
