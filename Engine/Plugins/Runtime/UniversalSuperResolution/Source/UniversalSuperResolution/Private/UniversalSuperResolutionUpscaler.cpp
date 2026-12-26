// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UniversalSuperResolutionUpscaler.h"

#include "CommonRenderResources.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "PixelFormat.h"
#include "PixelShaderUtils.h"
#include "RHIStaticStates.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "SceneRendering.h"
#include "ScreenPass.h"
#include "StereoRendering.h"
#include "SystemTextures.h"
#include "UniversalSuperResolutionShaders.h"

DEFINE_LOG_CATEGORY(LogUniversalSuperResolution);

namespace UniversalSuperResolution
{
	static TAutoConsoleVariable<int32> CVarUSREnable(
		TEXT("r.USR.Enable"),
		0,
		TEXT("Enable cross-platform Universal Super Resolution upscaling on Android, Linux, Windows, macOS, iOS, and consoles.\n")
		TEXT("  0: Off (default, stock UE upscaler)\n")
		TEXT("  1: On (automatically defers to AppleMetalFX or other higher-priority upscalers when active)"),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<int32> CVarUSRMode(
		TEXT("r.USR.Mode"),
		0,
		TEXT("Universal Super Resolution mode when r.USR.Enable=1.\n")
		TEXT("  0: Auto (Temporal for temporal-AA views, Spatial 2-pass EASU+RCAS or mobile fast 1-pass for spatial views)\n")
		TEXT("  1: Temporal (motion-guided YCoCg variance-clipped temporal upscaling + optional RCAS)\n")
		TEXT("  2: Spatial 2-pass (12-tap edge-directed EASU + 5-tap RCAS sharpening)\n")
		TEXT("  3: Spatial Fast 1-pass (SGSR-class single-pass edge-directed + inline sharpening for TBDR mobile)"),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<int32> CVarUSRFastSinglePassOnMobile(
		TEXT("r.USR.FastSinglePassOnMobile"),
		1,
		TEXT("When r.USR.Mode=0 (Auto) selects spatial upscaling on mobile TBDR platforms, use the low-bandwidth 1-pass SGSR-class path (default 1)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarUSRSharpness(
		TEXT("r.USR.Sharpness"),
		0.65f,
		TEXT("Contrast-adaptive sharpening strength in [0.0, 1.0] (default 0.65)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarUSRTemporalBlendWeight(
		TEXT("r.USR.TemporalBlendWeight"),
		0.12f,
		TEXT("Base current-frame blend weight in [0.04, 0.50] for USR temporal accumulation (default 0.12)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarUSRMinScreenPercentage(
		TEXT("r.USR.MinScreenPercentage"),
		50.0f,
		TEXT("Minimum screen percentage advertised to dynamic resolution for USR temporal upscaling (default 50)."),
		ECVF_RenderThreadSafe);

	static TAutoConsoleVariable<float> CVarUSRMaxScreenPercentage(
		TEXT("r.USR.MaxScreenPercentage"),
		100.0f,
		TEXT("Maximum screen percentage advertised to dynamic resolution for USR temporal upscaling (default 100)."),
		ECVF_RenderThreadSafe);

	namespace
	{
		static const TCHAR* const GUSRTemporalDebugName = TEXT("UniversalSuperResolutionTemporal");
		static const TCHAR* const GUSRSpatialTwoPassDebugName = TEXT("UniversalSuperResolutionSpatial");
		static const TCHAR* const GUSRSpatialFastDebugName = TEXT("UniversalSuperResolutionSpatialFast");

		static bool IsMobileSpatialFastPreferred()
		{
			if (CVarUSRFastSinglePassOnMobile.GetValueOnAnyThread() == 0)
			{
				return false;
			}
			return FDataDrivenShaderPlatformInfo::IsValid(GMaxRHIShaderPlatform)
				&& (RHIHasTiledGPU(GMaxRHIShaderPlatform) || IsMobilePlatform(GMaxRHIShaderPlatform));
		}

		class FUSRTemporalHistory final : public FRefCountedObject, public UE::Renderer::Private::ITemporalUpscaler::IHistory
		{
		public:
			virtual void AddRef() const override { FRefCountedObject::AddRef(); }
			virtual FReturnedRefCountValue Release() const override { return FRefCountedObject::Release(); }
			virtual FReturnedRefCountValue GetRefCount() const override { return FRefCountedObject::GetRefCount(); }

			virtual const TCHAR* GetDebugName() const override
			{
				return GUSRTemporalDebugName;
			}

			virtual uint64 GetGPUSizeBytes() const override
			{
				if (!HistoryRT.IsValid())
				{
					return 0;
				}
				return HistoryRT->ComputeMemorySize();
			}

			TRefCountPtr<IPooledRenderTarget> HistoryRT;
			FIntPoint HistorySize = FIntPoint::ZeroValue;
			EPixelFormat HistoryFormat = PF_Unknown;
			float PrevPreExposure = 1.0f;
		};

		static EUSRStorageFormat SelectStorageFormatPermutation(EPixelFormat OutputFormat, EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel)
		{
			if (IsVulkanPlatform(ShaderPlatform)
				&& FeatureLevel >= ERHIFeatureLevel::SM5
				&& OutputFormat == PF_A32B32G32R32F)
			{
				return EUSRStorageFormat::RGBA32F;
			}
			return EUSRStorageFormat::RGBA16F;
		}

		static bool IsFormatLinearFilterable(EPixelFormat Fmt, EShaderPlatform ShaderPlatform)
		{
			if (Fmt == PF_Unknown || !UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::TextureSample))
			{
				return false;
			}
			// Vulkan and OpenGL/GLES explicitly populate EPixelFormatCapabilities::TextureFilterable per format.
			if (IsVulkanPlatform(ShaderPlatform) || IsOpenGLPlatform(ShaderPlatform))
			{
				return UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::TextureFilterable);
			}
			// MetalRHI does not set EPixelFormatCapabilities::TextureFilterable on standard hardware-filterable
			// color formats (PF_FloatRGBA, PF_R8G8B8A8, PF_B8G8R8A8, PF_FloatR11G11B10, PF_A2B10G10R10),
			// while 32-bit float filtering is device-dependent (requires explicit TextureFilterable).
			if (IsMetalPlatform(ShaderPlatform))
			{
				switch (Fmt)
				{
				case PF_FloatRGBA:
				case PF_FloatRGB:
				case PF_FloatR11G11B10:
				case PF_B8G8R8A8:
				case PF_R8G8B8A8:
				case PF_A2B10G10R10:
					return true;
				case PF_A32B32G32R32F:
					return UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::TextureFilterable);
				default:
					return UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::TextureFilterable);
				}
			}
			// D3D11/D3D12/Console: standard uncompressed color formats support bilinear filtering when TextureSample is set.
			return true;
		}

		static EPixelFormat SelectComputeSafeOutputFormat(
			EPixelFormat InputFormat,
			EShaderPlatform ShaderPlatform,
			ERHIFeatureLevel::Type FeatureLevel,
			bool bRequiresLinearFiltering)
		{
			auto IsSupportedUAVFormat = [ShaderPlatform, bRequiresLinearFiltering](EPixelFormat Fmt) -> bool
			{
				constexpr EPixelFormatCapabilities RequiredBaseCaps =
					EPixelFormatCapabilities::UAV
					| EPixelFormatCapabilities::TextureStore
					| EPixelFormatCapabilities::TextureSample
					| EPixelFormatCapabilities::RenderTarget;
				if (Fmt == PF_Unknown || !UE::PixelFormat::HasCapabilities(Fmt, RequiredBaseCaps))
				{
					return false;
				}
				return !bRequiresLinearFiltering || IsFormatLinearFilterable(Fmt, ShaderPlatform);
			};

			// Vulkan SPIR-V and OpenGL/GLES 3.1 emit explicit storage image formats (Rgba16f / Rgba32f);
			// strictly select formats whose runtime VkFormat / GL internalformat matches the shader's declared format.
			if (IsVulkanPlatform(ShaderPlatform))
			{
				if (InputFormat == PF_A32B32G32R32F && FeatureLevel >= ERHIFeatureLevel::SM5 && IsSupportedUAVFormat(PF_A32B32G32R32F))
				{
					return PF_A32B32G32R32F;
				}
				return IsSupportedUAVFormat(PF_FloatRGBA) ? PF_FloatRGBA : PF_Unknown;
			}

			if (IsOpenGLPlatform(ShaderPlatform))
			{
				return GSupportsRenderTargetFormat_PF_FloatRGBA && IsSupportedUAVFormat(PF_FloatRGBA) ? PF_FloatRGBA : PF_Unknown;
			}

			switch (InputFormat)
			{
			case PF_FloatRGBA:
			case PF_FloatRGB:
			case PF_FloatR11G11B10:
			case PF_B8G8R8A8:
			case PF_R8G8B8A8:
			case PF_A2B10G10R10:
			case PF_A32B32G32R32F:
				if (IsSupportedUAVFormat(InputFormat))
				{
					return InputFormat;
				}
				break;
			default:
				break;
			}

			if (IsSupportedUAVFormat(PF_FloatRGBA))
			{
				return PF_FloatRGBA;
			}
			if (IsSupportedUAVFormat(PF_R8G8B8A8))
			{
				return PF_R8G8B8A8;
			}
			return PF_Unknown;
		}

		static bool IsFallbackRenderTargetFormatSupported(EPixelFormat Fmt, EShaderPlatform ShaderPlatform, bool bRequiresComputeUAV = false)
		{
			if (Fmt == PF_Unknown || !UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::RenderTarget | EPixelFormatCapabilities::TextureSample))
			{
				return false;
			}
			if (bRequiresComputeUAV && !UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::UAV | EPixelFormatCapabilities::TextureStore))
			{
				return false;
			}
			if (IsOpenGLPlatform(ShaderPlatform))
			{
				if (Fmt == PF_FloatRGBA && !GSupportsRenderTargetFormat_PF_FloatRGBA)
				{
					return false;
				}
				// OpenGLDevice advertises GL_RGBA32F/GL_R32F renderability unconditionally even on GLES devices
				// lacking GL_EXT_color_buffer_float (GSupportsRenderTargetFormat_PF_FloatRGBA only proves half-float).
				if (!IsFeatureLevelSupported(ShaderPlatform, ERHIFeatureLevel::SM5)
					&& (Fmt == PF_A32B32G32R32F || Fmt == PF_R32_FLOAT || Fmt == PF_G32R32F))
				{
					return false;
				}
			}
			return true;
		}

		static EPixelFormat SelectFallbackRenderTargetFormat(EPixelFormat PreferredFormat, EShaderPlatform ShaderPlatform, bool bRequiresComputeUAV = false)
		{
			const EPixelFormat Candidates[] = { PreferredFormat, PF_FloatRGBA, PF_B8G8R8A8, PF_R8G8B8A8 };
			for (EPixelFormat Candidate : Candidates)
			{
				if (IsFallbackRenderTargetFormatSupported(Candidate, ShaderPlatform, bRequiresComputeUAV))
				{
					return Candidate;
				}
			}
			return PF_Unknown;
		}

		// Stock PostProcessUpscale.usf declares `RWTexture2D<float4> RWOutputTexture`, which DXC emits on Vulkan
		// as SPIR-V `OpTypeImage %float 2D ... Rgba32f`. Require PF_A32B32G32R32F on Vulkan so storage-image
		// format compatibility is strictly satisfied (VUID-vkCmdDispatch-OpTypeImage-07027).
		static bool IsStockComputeUpscaleFormatCompatible(EPixelFormat Fmt, EShaderPlatform ShaderPlatform)
		{
			if (!IsFallbackRenderTargetFormatSupported(Fmt, ShaderPlatform, /*bRequiresComputeUAV=*/true))
			{
				return false;
			}
			if (IsVulkanPlatform(ShaderPlatform))
			{
				return Fmt == PF_A32B32G32R32F;
			}
			return true;
		}

		static EPixelFormat SelectStockComputeUpscaleFormat(EPixelFormat PreferredFormat, EShaderPlatform ShaderPlatform)
		{
			if (IsVulkanPlatform(ShaderPlatform))
			{
				return IsStockComputeUpscaleFormatCompatible(PF_A32B32G32R32F, ShaderPlatform) ? PF_A32B32G32R32F : PF_Unknown;
			}
			return SelectFallbackRenderTargetFormat(PreferredFormat, ShaderPlatform, /*bRequiresComputeUAV=*/true);
		}

		static UE::Renderer::Private::ITemporalUpscaler::FOutputs AddTemporalFallbackPass(
			FRDGBuilder& GraphBuilder,
			const FSceneView& View,
			const UE::Renderer::Private::ITemporalUpscaler::FInputs& Inputs)
		{
			const FIntRect OutputViewRect = Inputs.OutputViewRect;
			const FIntPoint OutputExtent(
				FMath::Max(1, OutputViewRect.Max.X),
				FMath::Max(1, OutputViewRect.Max.Y));

			const EShaderPlatform ShaderPlatform = View.GetShaderPlatform();
			const EPixelFormat PreferredFormat = Inputs.SceneColor.IsValid()
				? Inputs.SceneColor.Texture->Desc.Format
				: PF_FloatRGBA;
			const EPixelFormat FallbackFormat = SelectFallbackRenderTargetFormat(PreferredFormat, ShaderPlatform);
			if (FallbackFormat == PF_Unknown)
			{
				UE::Renderer::Private::ITemporalUpscaler::FOutputs Out;
				Out.FullRes = Inputs.SceneColor;
				Out.NewHistory = new FUSRTemporalHistory();
				return Out;
			}

			FRDGTextureRef FallbackOutput = GraphBuilder.CreateTexture(
				FRDGTextureDesc::Create2D(
					OutputExtent,
					FallbackFormat,
					FClearValueBinding::Black,
					TexCreate_ShaderResource | TexCreate_RenderTargetable),
				TEXT("USR.TemporalFallbackOutput"));

			if (Inputs.SceneColor.IsValid()
				&& Inputs.SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D
				&& Inputs.SceneColor.Texture->Desc.NumSamples == 1
				&& Inputs.SceneColor.ViewRect.Size().X > 0
				&& Inputs.SceneColor.ViewRect.Size().Y > 0
				&& OutputViewRect.Size().X > 0
				&& OutputViewRect.Size().Y > 0)
			{
				// Respect format linear-filterability even on fallback upscaling so Vulkan never
				// binds SF_Bilinear to an unfilterable format (e.g. RGBA32F without float32 filtering, VUID-04553).
				// Use explicit FCopyRectPS raster draw (never AddCopyTexturePass) so sRGB/format semantics stay exact.
				FRHISamplerState* FallbackSampler = IsFormatLinearFilterable(Inputs.SceneColor.Texture->Desc.Format, ShaderPlatform)
					? TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI()
					: TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
				const FScreenPassTextureViewport InputViewport(Inputs.SceneColor.Texture->Desc.Extent, Inputs.SceneColor.ViewRect);
				const FScreenPassTextureViewport OutputViewport(FallbackOutput->Desc.Extent, OutputViewRect);
				TShaderMapRef<FCopyRectPS> PixelShader(GetGlobalShaderMap(ShaderPlatform));
				FCopyRectPS::FParameters* Parameters = GraphBuilder.AllocParameters<FCopyRectPS::FParameters>();
				Parameters->InputTexture = Inputs.SceneColor.Texture;
				Parameters->InputSampler = FallbackSampler;
				Parameters->RenderTargets[0] = FRenderTargetBinding(FallbackOutput, ERenderTargetLoadAction::EClear);
				AddDrawScreenPass(GraphBuilder, RDG_EVENT_NAME("USR.TemporalFallbackBlit"), FScreenPassViewInfo(View), OutputViewport, InputViewport, PixelShader, Parameters);
			}
			else
			{
				AddClearRenderTargetPass(GraphBuilder, FallbackOutput, FLinearColor::Black);
			}

			UE::Renderer::Private::ITemporalUpscaler::FOutputs Out;
			Out.FullRes = FScreenPassTexture(FallbackOutput, OutputViewRect);
			// Always return a valid non-null history matching GetDebugName() so PostProcessing check(NewHistory) succeeds.
			Out.NewHistory = new FUSRTemporalHistory();
			return Out;
		}

		static FRDGTextureRef AddSpatialUpscaleComputePasses(
			FRDGBuilder& GraphBuilder,
			const FSceneView& View,
			FRDGTextureRef InputTexture,
			const FIntRect& InputViewRect,
			const FIntPoint& OutputViewSize,
			EPixelFormat OutputFormat,
			bool bFastSinglePass,
			float Sharpness)
		{
			const FIntPoint InputViewSize = InputViewRect.Size();
			const FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
			const EUSRStorageFormat StorageFormat = SelectStorageFormatPermutation(OutputFormat, View.GetShaderPlatform(), View.GetFeatureLevel());

			FRDGTextureDesc OutDesc = FRDGTextureDesc::Create2D(
				OutputViewSize,
				OutputFormat,
				FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable);

			const float ClampedSharpness = FMath::Clamp(Sharpness, 0.0f, 1.0f);

			if (bFastSinglePass)
			{
				FRDGTextureRef FastOutput = GraphBuilder.CreateTexture(OutDesc, TEXT("USR.FastSpatialOutput"));

				auto* PassParams = GraphBuilder.AllocParameters<FUSRFastSpatialCS::FParameters>();
				PassParams->InputTexture = InputTexture;
				PassParams->InputViewRectMin = InputViewRect.Min;
				PassParams->InputViewRectMax = InputViewRect.Max;
				PassParams->OutputViewRectMin = FIntPoint::ZeroValue;
				PassParams->OutputViewSize = OutputViewSize;
				PassParams->InputViewSize = FVector2f(float(InputViewSize.X), float(InputViewSize.Y));
				PassParams->InvOutputViewSize = FVector2f(1.0f / float(OutputViewSize.X), 1.0f / float(OutputViewSize.Y));
				PassParams->Sharpness = ClampedSharpness;
				PassParams->OutColorTexture = GraphBuilder.CreateUAV(FastOutput);

				FUSRFastSpatialCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FUSRStorageFormatDim>(StorageFormat);
				TShaderMapRef<FUSRFastSpatialCS> ComputeShader(GlobalShaderMap, PermutationVector);
				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("USR.FastSpatial %dx%d -> %dx%d", InputViewSize.X, InputViewSize.Y, OutputViewSize.X, OutputViewSize.Y),
					ComputeShader,
					PassParams,
					FComputeShaderUtils::GetGroupCount(OutputViewSize, FUSRFastSpatialCS::ThreadGroupSize));

				return FastOutput;
			}

			// Pass 1: 12-tap directional edge-adaptive EASU upscale
			FRDGTextureRef EasuOutput = GraphBuilder.CreateTexture(OutDesc, TEXT("USR.SpatialEASU"));
			{
				auto* PassParams = GraphBuilder.AllocParameters<FUSRSpatialEASUCS::FParameters>();
				PassParams->InputTexture = InputTexture;
				PassParams->InputViewRectMin = InputViewRect.Min;
				PassParams->InputViewRectMax = InputViewRect.Max;
				PassParams->OutputViewRectMin = FIntPoint::ZeroValue;
				PassParams->OutputViewSize = OutputViewSize;
				PassParams->InputViewSize = FVector2f(float(InputViewSize.X), float(InputViewSize.Y));
				PassParams->InvOutputViewSize = FVector2f(1.0f / float(OutputViewSize.X), 1.0f / float(OutputViewSize.Y));
				PassParams->OutColorTexture = GraphBuilder.CreateUAV(EasuOutput);

				FUSRSpatialEASUCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FUSRStorageFormatDim>(StorageFormat);
				TShaderMapRef<FUSRSpatialEASUCS> ComputeShader(GlobalShaderMap, PermutationVector);
				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("USR.SpatialEASU %dx%d -> %dx%d", InputViewSize.X, InputViewSize.Y, OutputViewSize.X, OutputViewSize.Y),
					ComputeShader,
					PassParams,
					FComputeShaderUtils::GetGroupCount(OutputViewSize, FUSRSpatialEASUCS::ThreadGroupSize));
			}

			if (ClampedSharpness <= 1e-3f)
			{
				return EasuOutput;
			}

			// Pass 2: 5-tap noise-attenuated RCAS sharpening
			FRDGTextureRef RcasOutput = GraphBuilder.CreateTexture(OutDesc, TEXT("USR.SpatialRCAS"));
			{
				auto* PassParams = GraphBuilder.AllocParameters<FUSRSpatialRCASCS::FParameters>();
				PassParams->InputTexture = EasuOutput;
				PassParams->InputViewRectMin = FIntPoint::ZeroValue;
				PassParams->InputViewRectMax = OutputViewSize;
				PassParams->OutputViewRectMin = FIntPoint::ZeroValue;
				PassParams->OutputViewSize = OutputViewSize;
				PassParams->Sharpness = ClampedSharpness;
				PassParams->OutColorTexture = GraphBuilder.CreateUAV(RcasOutput);

				FUSRSpatialRCASCS::FPermutationDomain PermutationVector;
				PermutationVector.Set<FUSRStorageFormatDim>(StorageFormat);
				TShaderMapRef<FUSRSpatialRCASCS> ComputeShader(GlobalShaderMap, PermutationVector);
				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("USR.SpatialRCAS %dx%d", OutputViewSize.X, OutputViewSize.Y),
					ComputeShader,
					PassParams,
					FComputeShaderUtils::GetGroupCount(OutputViewSize, FUSRSpatialRCASCS::ThreadGroupSize));
			}

			return RcasOutput;
		}
	} // namespace

	bool IsUSREnabled()
	{
		return CVarUSREnable.GetValueOnAnyThread() != 0;
	}

	bool ShouldDeferToMetalFX()
	{
		// FMetalFXSceneViewExtension runs at priority 0 vs FUSRSceneViewExtension at priority -10;
		// BeginRenderViewFamily() checks GetTemporalUpscalerInterface()/GetPrimarySpatialUpscalerInterface()
		// so MetalFX automatically wins when active & supported, while USR can serve as fallback otherwise.
		return false;
	}

	EUSRQualityPath SelectEffectivePath(
		int32 RequestedMode,
		bool bViewsEligibleForTemporal,
		bool bPrimaryViewTemporal,
		bool bPrimaryViewSpatial,
		bool bPreferFastMobileSinglePass)
	{
		if (RequestedMode == 1)
		{
			return bViewsEligibleForTemporal ? EUSRQualityPath::Temporal : EUSRQualityPath::None;
		}
		if (RequestedMode == 2)
		{
			return EUSRQualityPath::SpatialTwoPass;
		}
		if (RequestedMode == 3)
		{
			return EUSRQualityPath::SpatialFastSinglePass;
		}
		// Auto (Mode == 0)
		if (bViewsEligibleForTemporal && bPrimaryViewTemporal)
		{
			return EUSRQualityPath::Temporal;
		}
		if (bPrimaryViewSpatial)
		{
			return bPreferFastMobileSinglePass
				? EUSRQualityPath::SpatialFastSinglePass
				: EUSRQualityPath::SpatialTwoPass;
		}
		return EUSRQualityPath::None;
	}

	bool ValidateUpscaleExtents(
		const FIntRect& InputRect,
		const FIntPoint& InputExtent,
		const FIntRect& OutputRect,
		float MinScale,
		float MaxScale)
	{
		const FIntPoint InputSize = InputRect.Size();
		const FIntPoint OutputSize = OutputRect.Size();
		if (InputSize.X <= 0 || InputSize.Y <= 0 || OutputSize.X <= 0 || OutputSize.Y <= 0)
		{
			return false;
		}
		if (InputRect.Min.X < 0 || InputRect.Min.Y < 0 || OutputRect.Min.X < 0 || OutputRect.Min.Y < 0)
		{
			return false;
		}
		if (InputExtent.X < InputRect.Max.X || InputExtent.Y < InputRect.Max.Y)
		{
			return false;
		}
		const float ScaleX = float(OutputSize.X) / float(InputSize.X);
		const float ScaleY = float(OutputSize.Y) / float(InputSize.Y);
		return ScaleX >= MinScale && ScaleX <= MaxScale && ScaleY >= MinScale && ScaleY <= MaxScale;
	}

	// ========================================================================
	// FUSRTemporalUpscaler
	// ========================================================================

	const TCHAR* FUSRTemporalUpscaler::GetStaticDebugName()
	{
		return GUSRTemporalDebugName;
	}

	const TCHAR* FUSRTemporalUpscaler::GetDebugName() const
	{
		return GUSRTemporalDebugName;
	}

	float FUSRTemporalUpscaler::GetMinUpsampleResolutionFraction() const
	{
		return FMath::Clamp(CVarUSRMinScreenPercentage.GetValueOnAnyThread() * 0.01f, 0.50f, 1.0f);
	}

	float FUSRTemporalUpscaler::GetMaxUpsampleResolutionFraction() const
	{
		return FMath::Clamp(CVarUSRMaxScreenPercentage.GetValueOnAnyThread() * 0.01f, GetMinUpsampleResolutionFraction(), 1.0f);
	}

	UE::Renderer::Private::ITemporalUpscaler* FUSRTemporalUpscaler::Fork_GameThread(const FSceneViewFamily& ViewFamily) const
	{
		return new FUSRTemporalUpscaler();
	}

	UE::Renderer::Private::ITemporalUpscaler::FOutputs FUSRTemporalUpscaler::AddPasses(
		FRDGBuilder& GraphBuilder,
		const FSceneView& View,
		const FInputs& Inputs) const
	{
		const FIntRect InputViewRect = Inputs.SceneColor.ViewRect;
		const FIntPoint InputViewSize = InputViewRect.Size();
		const FIntRect OutputViewRect = Inputs.OutputViewRect;
		const FIntPoint OutputViewSize = OutputViewRect.Size();

		const EPixelFormat OutputFormat = Inputs.SceneColor.IsValid()
			? SelectComputeSafeOutputFormat(Inputs.SceneColor.Texture->Desc.Format, View.GetShaderPlatform(), View.GetFeatureLevel(), /*bRequiresLinearFiltering=*/true)
			: PF_Unknown;

		const bool bValidInputs =
			Inputs.SceneColor.IsValid()
			&& Inputs.SceneDepth.IsValid()
			&& OutputFormat != PF_Unknown
			&& IsFormatLinearFilterable(Inputs.SceneColor.Texture->Desc.Format, View.GetShaderPlatform())
			&& Inputs.SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D
			&& Inputs.SceneColor.Texture->Desc.NumSamples == 1
			&& Inputs.SceneDepth.Texture->Desc.Dimension == ETextureDimension::Texture2D
			&& Inputs.SceneDepth.Texture->Desc.NumSamples == 1
			&& Inputs.SceneDepth.ViewRect.Size() == InputViewSize
			&& ValidateUpscaleExtents(InputViewRect, Inputs.SceneColor.Texture->Desc.Extent, OutputViewRect, 1.0f, 4.0f)
			&& Inputs.SceneDepth.Texture->Desc.Extent.X >= Inputs.SceneDepth.ViewRect.Max.X
			&& Inputs.SceneDepth.Texture->Desc.Extent.Y >= Inputs.SceneDepth.ViewRect.Max.Y;

		if (!bValidInputs)
		{
			return AddTemporalFallbackPass(GraphBuilder, View, Inputs);
		}

		const FIntPoint FullResExtent(OutputViewRect.Max.X, OutputViewRect.Max.Y);

		TRefCountPtr<FUSRTemporalHistory> PrevHistory;
		if (Inputs.PrevHistory && Inputs.PrevHistory->GetDebugName() == GUSRTemporalDebugName)
		{
			PrevHistory = static_cast<FUSRTemporalHistory*>(Inputs.PrevHistory.GetReference());
		}

		const bool bHasMatchingPrevHistory =
			!View.bCameraCut
			&& PrevHistory.IsValid()
			&& PrevHistory->HistoryRT.IsValid()
			&& PrevHistory->HistorySize == OutputViewSize
			&& PrevHistory->HistoryFormat == OutputFormat;

		FRDGTextureRef BlackDummy = GSystemTextures.GetBlackDummy(GraphBuilder);
		const bool bUsesUIntEncodedVelocity = IsOpenGLPlatform(View.GetShaderPlatform());
		FRDGTextureRef VelocityDummy = bUsesUIntEncodedVelocity
			? GSystemTextures.GetZeroUIntDummy(GraphBuilder)
			: BlackDummy;
		FRDGTextureRef PrevHistoryRDG = bHasMatchingPrevHistory
			? GraphBuilder.RegisterExternalTexture(PrevHistory->HistoryRT, TEXT("USR.PrevHistory"))
			: BlackDummy;

		const float CurrPreExposure = (Inputs.PreExposure > 1e-4f) ? Inputs.PreExposure : 1.0f;
		const float PrevPreExposure = (bHasMatchingPrevHistory && PrevHistory->PrevPreExposure > 1e-4f) ? PrevHistory->PrevPreExposure : CurrPreExposure;
		const float ExposureScale = FMath::Clamp(CurrPreExposure / PrevPreExposure, 0.0625f, 16.0f);

		const bool bVelocityFormatCompatible = !bUsesUIntEncodedVelocity
			|| (Inputs.SceneVelocity.Texture != nullptr
				&& (Inputs.SceneVelocity.Texture->Desc.Format == PF_R16G16_UINT
					|| Inputs.SceneVelocity.Texture->Desc.Format == PF_R16G16B16A16_UINT
					|| Inputs.SceneVelocity.Texture->Desc.Format == PF_R32_UINT));

		const bool bHasVelocity = Inputs.SceneVelocity.IsValid()
			&& Inputs.SceneVelocity.Texture != nullptr
			&& Inputs.SceneVelocity.Texture != BlackDummy
			&& Inputs.SceneVelocity.Texture != VelocityDummy
			&& bVelocityFormatCompatible
			&& Inputs.SceneVelocity.Texture->Desc.Dimension == ETextureDimension::Texture2D
			&& Inputs.SceneVelocity.Texture->Desc.NumSamples == 1
			&& Inputs.SceneVelocity.ViewRect.Size() == InputViewSize
			&& Inputs.SceneVelocity.Texture->Desc.Extent.X >= Inputs.SceneVelocity.ViewRect.Max.X
			&& Inputs.SceneVelocity.Texture->Desc.Extent.Y >= Inputs.SceneVelocity.ViewRect.Max.Y;

		FRDGTextureDesc HistoryDesc = FRDGTextureDesc::Create2D(
			OutputViewSize,
			OutputFormat,
			FClearValueBinding::Black,
			TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable);
		FRDGTextureRef NewHistoryTexture = GraphBuilder.CreateTexture(HistoryDesc, TEXT("USR.NewHistory"));

		FRDGTextureDesc FullResDesc = FRDGTextureDesc::Create2D(
			FullResExtent,
			OutputFormat,
			FClearValueBinding::Black,
			TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable);
		FRDGTextureRef TemporalRawOutput = GraphBuilder.CreateTexture(FullResDesc, TEXT("USR.TemporalRawOutput"));

		const FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
		const EUSRStorageFormat StorageFormat = SelectStorageFormatPermutation(OutputFormat, View.GetShaderPlatform(), View.GetFeatureLevel());
		const FIntPoint InputExtent = Inputs.SceneColor.Texture->Desc.Extent;
		{
			auto* PassParams = GraphBuilder.AllocParameters<FUSRTemporalAccumCS::FParameters>();
			PassParams->View = View.ViewUniformBuffer;
			PassParams->SceneColorTexture = Inputs.SceneColor.Texture;
			PassParams->SceneDepthTexture = Inputs.SceneDepth.Texture;
			PassParams->SceneVelocityTexture = bHasVelocity ? Inputs.SceneVelocity.Texture : VelocityDummy;
			PassParams->HistoryColorTexture = PrevHistoryRDG;
			PassParams->LinearClampSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			PassParams->InputViewRectMin = InputViewRect.Min;
			PassParams->InputViewRectMax = InputViewRect.Max;
			PassParams->DepthViewRectMin = Inputs.SceneDepth.ViewRect.Min;
			PassParams->VelocityViewRectMin = bHasVelocity ? Inputs.SceneVelocity.ViewRect.Min : FIntPoint::ZeroValue;
			PassParams->OutputViewRectMin = OutputViewRect.Min;
			PassParams->OutputViewSize = OutputViewSize;
			PassParams->InputViewSize = FVector2f(float(InputViewSize.X), float(InputViewSize.Y));
			PassParams->InvInputViewSize = FVector2f(1.0f / float(InputViewSize.X), 1.0f / float(InputViewSize.Y));
			PassParams->InvOutputViewSize = FVector2f(1.0f / float(OutputViewSize.X), 1.0f / float(OutputViewSize.Y));
			PassParams->InputTextureInvExtent = FVector2f(1.0f / float(FMath::Max(1, InputExtent.X)), 1.0f / float(FMath::Max(1, InputExtent.Y)));
			PassParams->TemporalJitterPixels = Inputs.TemporalJitterPixels;
			PassParams->HistoryInvSize = FVector2f(1.0f / float(OutputViewSize.X), 1.0f / float(OutputViewSize.Y));
			PassParams->ExposureScale = ExposureScale;
			PassParams->BaseBlendWeight = FMath::Clamp(CVarUSRTemporalBlendWeight.GetValueOnRenderThread(), 0.04f, 0.50f);
			PassParams->bHasVelocityTexture = bHasVelocity ? 1u : 0u;
			PassParams->bResetHistory = bHasMatchingPrevHistory ? 0u : 1u;
			PassParams->OutHistoryTexture = GraphBuilder.CreateUAV(NewHistoryTexture);
			PassParams->OutColorTexture = GraphBuilder.CreateUAV(TemporalRawOutput);

			FUSRTemporalAccumCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FUSRStorageFormatDim>(StorageFormat);
			TShaderMapRef<FUSRTemporalAccumCS> ComputeShader(GlobalShaderMap, PermutationVector);
			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("USR.TemporalAccum %dx%d -> %dx%d", InputViewSize.X, InputViewSize.Y, OutputViewSize.X, OutputViewSize.Y),
				ComputeShader,
				PassParams,
				FComputeShaderUtils::GetGroupCount(OutputViewSize, FUSRTemporalAccumCS::ThreadGroupSize));
		}

		// Optional RCAS finishing pass (applied ONLY to display output, never fed back into temporal history!)
		FRDGTextureRef FinalDisplayOutput = TemporalRawOutput;
		const float Sharpness = FMath::Clamp(CVarUSRSharpness.GetValueOnRenderThread(), 0.0f, 1.0f);
		if (Sharpness > 1e-3f)
		{
			FRDGTextureRef SharpenedOutput = GraphBuilder.CreateTexture(FullResDesc, TEXT("USR.TemporalRCAS"));

			auto* RcasParams = GraphBuilder.AllocParameters<FUSRSpatialRCASCS::FParameters>();
			RcasParams->InputTexture = TemporalRawOutput;
			RcasParams->InputViewRectMin = OutputViewRect.Min;
			RcasParams->InputViewRectMax = OutputViewRect.Max;
			RcasParams->OutputViewRectMin = OutputViewRect.Min;
			RcasParams->OutputViewSize = OutputViewSize;
			RcasParams->Sharpness = Sharpness * 0.75f; // Slightly softer RCAS after temporal accumulation
			RcasParams->OutColorTexture = GraphBuilder.CreateUAV(SharpenedOutput);

			FUSRSpatialRCASCS::FPermutationDomain PermutationVector;
			PermutationVector.Set<FUSRStorageFormatDim>(StorageFormat);
			TShaderMapRef<FUSRSpatialRCASCS> ComputeShader(GlobalShaderMap, PermutationVector);
			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("USR.TemporalRCAS %dx%d", OutputViewSize.X, OutputViewSize.Y),
				ComputeShader,
				RcasParams,
				FComputeShaderUtils::GetGroupCount(OutputViewSize, FUSRSpatialRCASCS::ThreadGroupSize));

			FinalDisplayOutput = SharpenedOutput;
		}

		FOutputs Outputs;
		Outputs.FullRes = FScreenPassTexture(FinalDisplayOutput, OutputViewRect);
		// Only persist temporal history when the view is a writable FViewInfo (not paused, frozen, or hit-proxy).
		// ConvertToExternalTexture() returns a const TRefCountPtr<IPooledRenderTarget>& whose assignment
		// immediately acquires an owning reference rather than queuing a raw pointer into NextHistory,
		// making dangling extraction writes structurally impossible.
		const FViewInfo* ViewInfo = View.bIsViewInfo ? static_cast<const FViewInfo*>(&View) : nullptr;
		const bool bPersistHistory = (ViewInfo != nullptr) && !ViewInfo->bStatePrevViewInfoIsReadOnly;
		if (bPersistHistory)
		{
			TRefCountPtr<FUSRTemporalHistory> NextHistory = new FUSRTemporalHistory();
			NextHistory->HistorySize = OutputViewSize;
			NextHistory->HistoryFormat = OutputFormat;
			NextHistory->PrevPreExposure = CurrPreExposure;
			NextHistory->HistoryRT = GraphBuilder.ConvertToExternalTexture(NewHistoryTexture);
			Outputs.NewHistory = NextHistory;
		}
		else
		{
			Outputs.NewHistory = PrevHistory.IsValid()
				? PrevHistory
				: TRefCountPtr<FUSRTemporalHistory>(new FUSRTemporalHistory());
		}
		return Outputs;
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FUSRResolveInputParameters, )
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	// ========================================================================
	// FUSRSpatialUpscaler
	// ========================================================================

	FUSRSpatialUpscaler::FUSRSpatialUpscaler(bool bInFastSinglePass)
		: bFastSinglePass(bInFastSinglePass)
	{
	}

	const TCHAR* FUSRSpatialUpscaler::GetDebugName() const
	{
		return bFastSinglePass ? GUSRSpatialFastDebugName : GUSRSpatialTwoPassDebugName;
	}

	ISpatialUpscaler* FUSRSpatialUpscaler::Fork_GameThread(const FSceneViewFamily& ViewFamily) const
	{
		return new FUSRSpatialUpscaler(bFastSinglePass);
	}

	FScreenPassTexture FUSRSpatialUpscaler::AddPasses(
		FRDGBuilder& GraphBuilder,
		const FViewInfo& View,
		const FInputs& PassInputs) const
	{
		if (!PassInputs.SceneColor.IsValid())
		{
			return PassInputs.OverrideOutput.IsValid() ? FScreenPassTexture(PassInputs.OverrideOutput) : FScreenPassTexture();
		}

		// Respect format linear-filterability on spatial fallback so unfilterable SceneColor
		// (e.g. RGBA32F without float32 filtering) uses Nearest (SF_Point) rather than CatmullRom/Bilinear (VUID-04553).
		// ES3.1/Mobile only cooks Nearest, Bilinear, and Area for FUpscalePS (CatmullRom is SM5+ only).
		const bool bSceneColorFilterable = IsFormatLinearFilterable(PassInputs.SceneColor.Texture->Desc.Format, View.GetShaderPlatform());
		const EUpscaleMethod SafeFallbackMethod = !bSceneColorFilterable
			? EUpscaleMethod::Nearest
			: ((View.GetFeatureLevel() >= ERHIFeatureLevel::SM5) ? EUpscaleMethod::CatmullRom : EUpscaleMethod::Bilinear);
		const FLensDistortionLUT LensDistortionLUT =
			(PassInputs.Stage == EUpscaleStage::PrimaryToSecondary || PassInputs.Stage == EUpscaleStage::PrimaryToOutput)
			? View.LensDistortionLUT
			: FLensDistortionLUT();

		auto InvokeSafeSpatialFallback = [&GraphBuilder, &View, &PassInputs, SafeFallbackMethod, &LensDistortionLUT]() -> FScreenPassTexture
		{
			const EShaderPlatform ShaderPlatform = View.GetShaderPlatform();
			const bool bAlphaInvert = (View.Family && View.Family->EngineShowFlags.AlphaInvert);

			// Normalize non-2D-single-sample SceneColor inputs (MSAA or Texture2DArray) into a single-sample
			// Texture2D BEFORE entering either the raster fallback or ISpatialUpscaler::AddDefaultUpscalePass,
			// since PostProcessUpscale binds SceneColor directly as Texture2D.
			FInputs NormalizedInputs = PassInputs;
			bool bSceneColorIs2DSingleSample = NormalizedInputs.SceneColor.IsValid()
				&& NormalizedInputs.SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D
				&& NormalizedInputs.SceneColor.Texture->Desc.NumSamples == 1;
			if (NormalizedInputs.SceneColor.IsValid() && !bSceneColorIs2DSingleSample)
			{
				FRDGTextureRef SrcTex = NormalizedInputs.SceneColor.Texture;
				// Restrict standalone MSAA resolve passes to preserved non-memoryless attachments on backends
				// with explicit render-pass resolve semantics (OpenGL/GLES tile-memory MSAA substitutes ResolveTarget
				// for ColorRenderTarget and ignores standalone resolves; memoryless attachments discard contents
				// after their producing pass so a subsequent ELoad yields undefined memory).
				if (SrcTex->Desc.NumSamples > 1
					&& !IsOpenGLPlatform(ShaderPlatform)
					&& (SrcTex->Desc.Dimension == ETextureDimension::Texture2D || SrcTex->Desc.Dimension == ETextureDimension::Texture2DArray)
					&& EnumHasAnyFlags(SrcTex->Desc.Flags, TexCreate_RenderTargetable)
					&& !EnumHasAnyFlags(SrcTex->Desc.Flags, TexCreate_Memoryless))
				{
					const FRDGTextureDesc& SrcDesc = SrcTex->Desc;
					// Do NOT combine TexCreate_RenderTargetable with TexCreate_ResolveTargetable:
					// D3D11 and D3D12 explicitly assert mutual exclusion between those flags.
					const ETextureCreateFlags ResolveFlags = TexCreate_ShaderResource | TexCreate_ResolveTargetable
						| (SrcDesc.Flags & TexCreate_SRGB);
					// Match source dimensionality/array-size when resolving MSAA Texture2DArray (ArraySlice = -1)
					// so we never require TexCreate_TargetArraySlicesIndependently on D3D11/D3D12/Vulkan;
					// the Texture2DArray branch below then copies slice 0 into a single-sample Texture2D.
					const FRDGTextureDesc ResolvedDesc = SrcDesc.IsTextureArray()
						? FRDGTextureDesc::Create2DArray(SrcDesc.Extent, SrcDesc.Format, FClearValueBinding::None, ResolveFlags, SrcDesc.ArraySize)
						: FRDGTextureDesc::Create2D(SrcDesc.Extent, SrcDesc.Format, FClearValueBinding::None, ResolveFlags);
					FRDGTextureRef ResolvedTex = GraphBuilder.CreateTexture(ResolvedDesc, TEXT("USR.ResolvedSceneColor"));
					FUSRResolveInputParameters* ResolveParams = GraphBuilder.AllocParameters<FUSRResolveInputParameters>();
					ResolveParams->RenderTargets[0] = FRenderTargetBinding(
						SrcTex,
						ResolvedTex,
						ERenderTargetLoadAction::ELoad,
						0,
						-1);
					GraphBuilder.AddPass(
						RDG_EVENT_NAME("USR.ResolveSceneColorInput"),
						ResolveParams,
						ERDGPassFlags::Raster,
						[](FRHICommandList&) {});
					SrcTex = ResolvedTex;
					NormalizedInputs.SceneColor = FScreenPassTexture(SrcTex, NormalizedInputs.SceneColor.ViewRect);
					bSceneColorIs2DSingleSample = (SrcTex->Desc.Dimension == ETextureDimension::Texture2D && SrcTex->Desc.NumSamples == 1);
				}
				if (SrcTex->Desc.NumSamples == 1 && SrcTex->Desc.Dimension == ETextureDimension::Texture2DArray)
				{
					const FRDGTextureDesc& SrcDesc = SrcTex->Desc;
					const ETextureCreateFlags SliceFlags = TexCreate_ShaderResource | (SrcDesc.Flags & TexCreate_SRGB);
					FRDGTextureRef Slice2DTex = GraphBuilder.CreateTexture(
						FRDGTextureDesc::Create2D(SrcDesc.Extent, SrcDesc.Format, FClearValueBinding::None, SliceFlags),
						TEXT("USR.SceneColorSlice0"));
					FRHICopyTextureInfo CopyInfo;
					CopyInfo.Size = FIntVector(SrcDesc.Extent.X, SrcDesc.Extent.Y, 1);
					CopyInfo.SourceSliceIndex = 0;
					CopyInfo.NumSlices = 1;
					AddCopyTexturePass(GraphBuilder, SrcTex, Slice2DTex, CopyInfo);
					NormalizedInputs.SceneColor = FScreenPassTexture(Slice2DTex, NormalizedInputs.SceneColor.ViewRect);
					bSceneColorIs2DSingleSample = true;
				}
			}

			auto AddGuaranteedRasterDrawPass = [&GraphBuilder, &View](
				FRDGTextureRef InputTexture,
				const FIntRect& InputRect,
				FRDGTextureRef OutputTexture,
				const FIntRect& OutputRect,
				ERenderTargetLoadAction LoadAction,
				FRHISamplerState* Sampler)
			{
				// Always execute an explicit FCopyRectPS raster draw pass (never AddCopyTexturePass),
				// guaranteeing proper sRGB conversion and sample-count safety even when formats and sizes match.
				const FScreenPassTextureViewport InputViewport(InputTexture->Desc.Extent, InputRect);
				const FScreenPassTextureViewport OutputViewport(OutputTexture->Desc.Extent, OutputRect);
				TShaderMapRef<FCopyRectPS> PixelShader(GetGlobalShaderMap(View.GetShaderPlatform()));
				FCopyRectPS::FParameters* Parameters = GraphBuilder.AllocParameters<FCopyRectPS::FParameters>();
				Parameters->InputTexture = InputTexture;
				Parameters->InputSampler = Sampler ? Sampler : TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
				Parameters->RenderTargets[0] = FRenderTargetBinding(OutputTexture, LoadAction);
				AddDrawScreenPass(GraphBuilder, RDG_EVENT_NAME("USR.RasterBlit"), FScreenPassViewInfo(View), OutputViewport, InputViewport, PixelShader, Parameters);
			};

			// If the input texture could not be normalized to a single-sample Texture2D (e.g. OpenGL/GLES MSAA,
			// memoryless MSAA, non-RT MSAA, or 3D/Cube), never pass an incompatible binding to FCopyRectPS or
			// PostProcessUpscale; always produce a compatible cleared 2D output respecting the requested viewport.
			if (!bSceneColorIs2DSingleSample)
			{
				if (NormalizedInputs.OverrideOutput.IsValid())
				{
					if (NormalizedInputs.OverrideOutput.LoadAction != ERenderTargetLoadAction::ELoad
						&& EnumHasAnyFlags(NormalizedInputs.OverrideOutput.Texture->Desc.Flags, TexCreate_RenderTargetable))
					{
						AddClearRenderTargetPass(GraphBuilder, NormalizedInputs.OverrideOutput.Texture, FLinearColor::Black);
					}
					return NormalizedInputs.OverrideOutput;
				}
				const EPixelFormat SafeFormat = SelectFallbackRenderTargetFormat(
					NormalizedInputs.SceneColor.IsValid() ? NormalizedInputs.SceneColor.Texture->Desc.Format : PF_FloatRGBA,
					ShaderPlatform,
					/*bRequiresComputeUAV=*/false);
				if (SafeFormat != PF_Unknown)
				{
					FIntPoint FallbackExtent = (NormalizedInputs.Stage == EUpscaleStage::PrimaryToSecondary)
						? View.GetSecondaryViewRectSize()
						: View.UnscaledViewRect.Max;
					FallbackExtent.X = FMath::Max(1, FallbackExtent.X);
					FallbackExtent.Y = FMath::Max(1, FallbackExtent.Y);
					const FIntRect FallbackRect = (NormalizedInputs.Stage == EUpscaleStage::PrimaryToSecondary)
						? FIntRect(FIntPoint::ZeroValue, FallbackExtent)
						: View.UnscaledViewRect;
					FRDGTextureRef Cleared2D = GraphBuilder.CreateTexture(
						FRDGTextureDesc::Create2D(
							FallbackExtent,
							SafeFormat,
							FClearValueBinding::Black,
							TexCreate_ShaderResource | TexCreate_RenderTargetable),
						TEXT("USR.ClearedFallbackOutput"));
					AddClearRenderTargetPass(GraphBuilder, Cleared2D, FLinearColor::Black);
					return FScreenPassTexture(Cleared2D, FallbackRect);
				}
				return NormalizedInputs.SceneColor;
			}

			static IConsoleVariable* const UpscaleComputeVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Upscale.ComputeEnabled"));
			const bool bDefaultUpscaleMayUseCompute =
				(NormalizedInputs.Stage != EUpscaleStage::PrimaryToSecondary)
				&& View.bUseComputePasses
				&& (UpscaleComputeVar == nullptr || UpscaleComputeVar->GetInt() > 0);

			// Pure raster DrawTexture fallback avoids PostProcessUpscale's compute UAV allocation entirely
			// whenever LensDistortion / AlphaInvert are not active, guaranteeing safety for sRGB and non-UAV targets.
			if (!LensDistortionLUT.IsEnabled() && !bAlphaInvert)
			{
				FRDGTextureRef TargetTexture = nullptr;
				FIntRect FallbackRect;
				bool bShouldClearFull = false;

				if (NormalizedInputs.OverrideOutput.IsValid())
				{
					TargetTexture = NormalizedInputs.OverrideOutput.Texture;
					FallbackRect = NormalizedInputs.OverrideOutput.ViewRect;
					bShouldClearFull = (NormalizedInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear);
				}
				else
				{
					const EPixelFormat SafeFormat = SelectFallbackRenderTargetFormat(NormalizedInputs.SceneColor.Texture->Desc.Format, ShaderPlatform, /*bRequiresComputeUAV=*/false);
					if (SafeFormat == PF_Unknown)
					{
						return NormalizedInputs.SceneColor;
					}
					FIntPoint FallbackExtent = (NormalizedInputs.Stage == EUpscaleStage::PrimaryToSecondary)
						? View.GetSecondaryViewRectSize()
						: View.UnscaledViewRect.Max;
					FallbackExtent.X = FMath::Max(1, FallbackExtent.X);
					FallbackExtent.Y = FMath::Max(1, FallbackExtent.Y);
					FallbackRect = (NormalizedInputs.Stage == EUpscaleStage::PrimaryToSecondary)
						? FIntRect(FIntPoint::ZeroValue, FallbackExtent)
						: View.UnscaledViewRect;
					TargetTexture = GraphBuilder.CreateTexture(
						FRDGTextureDesc::Create2D(
							FallbackExtent,
							SafeFormat,
							FClearValueBinding::Black,
							TexCreate_ShaderResource | TexCreate_RenderTargetable),
						TEXT("USR.SpatialFallbackOutput"));
					bShouldClearFull = true;
				}

				if (bShouldClearFull)
				{
					AddClearRenderTargetPass(GraphBuilder, TargetTexture, FLinearColor::Black);
				}
				if (NormalizedInputs.SceneColor.ViewRect.Size().X > 0 && NormalizedInputs.SceneColor.ViewRect.Size().Y > 0
					&& FallbackRect.Size().X > 0 && FallbackRect.Size().Y > 0)
				{
					FRHISamplerState* FallbackSampler = IsFormatLinearFilterable(NormalizedInputs.SceneColor.Texture->Desc.Format, ShaderPlatform)
						? TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI()
						: TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
					AddGuaranteedRasterDrawPass(
						NormalizedInputs.SceneColor.Texture,
						NormalizedInputs.SceneColor.ViewRect,
						TargetTexture,
						FallbackRect,
						ERenderTargetLoadAction::ELoad,
						FallbackSampler);
				}
				return FScreenPassTexture(TargetTexture, FallbackRect);
			}

			// When LensDistortion / AlphaInvert require ISpatialUpscaler::AddDefaultUpscalePass, ensure BOTH:
			// 1. Input SceneColor is linear-filterable (stock PostProcessUpscale.usf high-quality compute sharpening
			//    performs a bilinear boundary sample even when Method == Nearest, violating VUID-04553 on unfilterable
			//    formats such as RGBA32F without float32 filtering). Point-blit unfilterable inputs into a filterable
			//    2D intermediate before entering AddDefaultUpscalePass.
			// 2. Destination format satisfies both render-target AND (when compute upscale can run) SPIR-V-compatible UAV
			//    + single-sample requirements so PostProcessUpscale never allocates an unsupported UAV or copies into MSAA.
			FInputs SafeInputs = NormalizedInputs;
			EUpscaleMethod EffectiveFallbackMethod = SafeFallbackMethod;
			if (!IsFormatLinearFilterable(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform))
			{
				EPixelFormat FilterableInputFmt = PF_Unknown;
				const EPixelFormat FilterableCandidates[] = { PF_FloatRGBA, PF_B8G8R8A8, PF_R8G8B8A8 };
				for (EPixelFormat Candidate : FilterableCandidates)
				{
					if (IsFallbackRenderTargetFormatSupported(Candidate, ShaderPlatform, /*bRequiresComputeUAV=*/false)
						&& IsFormatLinearFilterable(Candidate, ShaderPlatform))
					{
						FilterableInputFmt = Candidate;
						break;
					}
				}
				const FIntRect SrcRect = SafeInputs.SceneColor.ViewRect;
				if (FilterableInputFmt != PF_Unknown && SrcRect.Size().X > 0 && SrcRect.Size().Y > 0)
				{
					const FIntPoint FilterableExtent(FMath::Max(1, SrcRect.Size().X), FMath::Max(1, SrcRect.Size().Y));
					const FIntRect FilterableRect(FIntPoint::ZeroValue, FilterableExtent);
					FRDGTextureRef FilterableTex = GraphBuilder.CreateTexture(
						FRDGTextureDesc::Create2D(
							FilterableExtent,
							FilterableInputFmt,
							FClearValueBinding::Black,
							TexCreate_ShaderResource | TexCreate_RenderTargetable),
						TEXT("USR.FilterableSceneColor"));
					AddGuaranteedRasterDrawPass(
						SafeInputs.SceneColor.Texture,
						SrcRect,
						FilterableTex,
						FilterableRect,
						ERenderTargetLoadAction::EClear,
						TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI());
					SafeInputs.SceneColor = FScreenPassTexture(FilterableTex, FilterableRect);
					EffectiveFallbackMethod = (View.GetFeatureLevel() >= ERHIFeatureLevel::SM5) ? EUpscaleMethod::CatmullRom : EUpscaleMethod::Bilinear;
				}
				else
				{
					// No linear-filterable RT format exists on this device: stay on guaranteed SF_Point raster draw
					// so PostProcessUpscale never binds SF_Bilinear to an unfilterable texture.
					FRDGTextureRef TargetTexture = nullptr;
					FIntRect FallbackRect;
					bool bShouldClearFull = false;
					if (SafeInputs.OverrideOutput.IsValid())
					{
						TargetTexture = SafeInputs.OverrideOutput.Texture;
						FallbackRect = SafeInputs.OverrideOutput.ViewRect;
						bShouldClearFull = (SafeInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear);
					}
					else
					{
						const EPixelFormat SafeFormat = SelectFallbackRenderTargetFormat(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform, /*bRequiresComputeUAV=*/false);
						if (SafeFormat == PF_Unknown)
						{
							return SafeInputs.SceneColor;
						}
						FIntPoint FallbackExtent = (SafeInputs.Stage == EUpscaleStage::PrimaryToSecondary)
							? View.GetSecondaryViewRectSize()
							: View.UnscaledViewRect.Max;
						FallbackExtent.X = FMath::Max(1, FallbackExtent.X);
						FallbackExtent.Y = FMath::Max(1, FallbackExtent.Y);
						FallbackRect = (SafeInputs.Stage == EUpscaleStage::PrimaryToSecondary)
							? FIntRect(FIntPoint::ZeroValue, FallbackExtent)
							: View.UnscaledViewRect;
						TargetTexture = GraphBuilder.CreateTexture(
							FRDGTextureDesc::Create2D(FallbackExtent, SafeFormat, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_RenderTargetable),
							TEXT("USR.PointFallbackOutput"));
						bShouldClearFull = true;
					}
					if (bShouldClearFull)
					{
						AddClearRenderTargetPass(GraphBuilder, TargetTexture, FLinearColor::Black);
					}
					if (SrcRect.Size().X > 0 && SrcRect.Size().Y > 0 && FallbackRect.Size().X > 0 && FallbackRect.Size().Y > 0)
					{
						AddGuaranteedRasterDrawPass(
							SafeInputs.SceneColor.Texture,
							SrcRect,
							TargetTexture,
							FallbackRect,
							ERenderTargetLoadAction::ELoad,
							TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI());
					}
					return FScreenPassTexture(TargetTexture, FallbackRect);
				}
			}
			if (!SafeInputs.OverrideOutput.IsValid())
			{
				const bool bSceneColorCompatibleForDefault = bDefaultUpscaleMayUseCompute
					? (!EnumHasAnyFlags(SafeInputs.SceneColor.Texture->Desc.Flags, TexCreate_SRGB)
						&& SafeInputs.SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D
						&& SafeInputs.SceneColor.Texture->Desc.NumSamples == 1
						&& IsStockComputeUpscaleFormatCompatible(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform))
					: IsFallbackRenderTargetFormatSupported(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform, /*bRequiresComputeUAV=*/false);
				if (!bSceneColorCompatibleForDefault)
				{
					const EPixelFormat SafeFormat = bDefaultUpscaleMayUseCompute
						? SelectStockComputeUpscaleFormat(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform)
						: SelectFallbackRenderTargetFormat(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform, /*bRequiresComputeUAV=*/false);
					FIntPoint FallbackExtent = (SafeInputs.Stage == EUpscaleStage::PrimaryToSecondary)
						? View.GetSecondaryViewRectSize()
						: View.UnscaledViewRect.Max;
					FallbackExtent.X = FMath::Max(1, FallbackExtent.X);
					FallbackExtent.Y = FMath::Max(1, FallbackExtent.Y);
					const FIntRect FallbackRect = (SafeInputs.Stage == EUpscaleStage::PrimaryToSecondary)
						? FIntRect(FIntPoint::ZeroValue, FallbackExtent)
						: View.UnscaledViewRect;
					if (SafeFormat == PF_Unknown)
					{
						// No compute-UAV format is compatible with stock PostProcessUpscale: stay on guaranteed raster blit
						// at the requested output viewport so downstream output-extent invariants always hold.
						const EPixelFormat RasterFormat = SelectFallbackRenderTargetFormat(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform, /*bRequiresComputeUAV=*/false);
						if (RasterFormat == PF_Unknown)
						{
							return SafeInputs.SceneColor;
						}
						FRDGTextureRef RasterRT = GraphBuilder.CreateTexture(
							FRDGTextureDesc::Create2D(
								FallbackExtent,
								RasterFormat,
								FClearValueBinding::Black,
								TexCreate_ShaderResource | TexCreate_RenderTargetable),
							TEXT("USR.SpatialRasterFallbackOutput"));
						AddClearRenderTargetPass(GraphBuilder, RasterRT, FLinearColor::Black);
						if (SafeInputs.SceneColor.ViewRect.Size().X > 0 && SafeInputs.SceneColor.ViewRect.Size().Y > 0
							&& FallbackRect.Size().X > 0 && FallbackRect.Size().Y > 0)
						{
							FRHISamplerState* FallbackSampler = IsFormatLinearFilterable(SafeInputs.SceneColor.Texture->Desc.Format, ShaderPlatform)
								? TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI()
								: TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
							AddGuaranteedRasterDrawPass(
								SafeInputs.SceneColor.Texture,
								SafeInputs.SceneColor.ViewRect,
								RasterRT,
								FallbackRect,
								ERenderTargetLoadAction::ELoad,
								FallbackSampler);
						}
						return FScreenPassTexture(RasterRT, FallbackRect);
					}
					const ETextureCreateFlags SafeFlags = TexCreate_ShaderResource | TexCreate_RenderTargetable
						| (bDefaultUpscaleMayUseCompute ? TexCreate_UAV : TexCreate_None);
					FRDGTextureRef SafeRT = GraphBuilder.CreateTexture(
						FRDGTextureDesc::Create2D(
							FallbackExtent,
							SafeFormat,
							FClearValueBinding::Black,
							SafeFlags),
						TEXT("USR.SpatialFallbackOutput"));
					SafeInputs.OverrideOutput = FScreenPassRenderTarget(SafeRT, FallbackRect, ERenderTargetLoadAction::EClear);
				}
			}
			else if (bDefaultUpscaleMayUseCompute)
			{
				const FRDGTextureDesc& OverrideDesc = SafeInputs.OverrideOutput.Texture->Desc;
				const bool bOverrideSupportsComputeUAV = !EnumHasAnyFlags(OverrideDesc.Flags, TexCreate_SRGB)
					&& OverrideDesc.Dimension == ETextureDimension::Texture2D
					&& OverrideDesc.NumSamples == 1
					&& IsStockComputeUpscaleFormatCompatible(OverrideDesc.Format, ShaderPlatform);
				if (!bOverrideSupportsComputeUAV)
				{
					// Route through a single-sample SPIR-V-compatible compute-safe intermediate RT, then raster-blit
					// to OverrideOutput so AddDefaultUpscalePass never allocates an invalid UAV or copies single-sample
					// output into an MSAA target (VUID-vkCmdCopyImage-srcImage-00136 / VUID-OpTypeImage-07027).
					const EPixelFormat SafeIntermediateFmt = SelectStockComputeUpscaleFormat(OverrideDesc.Format, ShaderPlatform);
					const FIntRect OrigRect = SafeInputs.OverrideOutput.ViewRect;
					if (SafeIntermediateFmt != PF_Unknown)
					{
						const FIntPoint IntermExtent(FMath::Max(1, OrigRect.Size().X), FMath::Max(1, OrigRect.Size().Y));
						FRDGTextureRef IntermRT = GraphBuilder.CreateTexture(
							FRDGTextureDesc::Create2D(IntermExtent, SafeIntermediateFmt, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_RenderTargetable | TexCreate_UAV),
							TEXT("USR.SpatialFallbackIntermediate"));
						SafeInputs.OverrideOutput = FScreenPassRenderTarget(IntermRT, FIntRect(FIntPoint::ZeroValue, IntermExtent), ERenderTargetLoadAction::EClear);
						FScreenPassTexture IntermResult = ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, SafeInputs, EffectiveFallbackMethod, LensDistortionLUT);
						if (PassInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear)
						{
							AddClearRenderTargetPass(GraphBuilder, PassInputs.OverrideOutput.Texture, FLinearColor::Black);
						}
						if (IntermResult.IsValid()
							&& IntermResult.ViewRect.Size().X > 0 && IntermResult.ViewRect.Size().Y > 0
							&& OrigRect.Size().X > 0 && OrigRect.Size().Y > 0)
						{
							AddGuaranteedRasterDrawPass(
								IntermResult.Texture,
								IntermResult.ViewRect,
								PassInputs.OverrideOutput.Texture,
								OrigRect,
								ERenderTargetLoadAction::ELoad,
								TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI());
						}
						return PassInputs.OverrideOutput;
					}
					else
					{
						// No compute-safe intermediate format exists: never fall through to AddDefaultUpscalePass with an incompatible OverrideOutput.
						if (PassInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear)
						{
							AddClearRenderTargetPass(GraphBuilder, PassInputs.OverrideOutput.Texture, FLinearColor::Black);
						}
						if (bSceneColorIs2DSingleSample
							&& NormalizedInputs.SceneColor.ViewRect.Size().X > 0 && NormalizedInputs.SceneColor.ViewRect.Size().Y > 0
							&& OrigRect.Size().X > 0 && OrigRect.Size().Y > 0)
						{
							FRHISamplerState* FallbackSampler = IsFormatLinearFilterable(NormalizedInputs.SceneColor.Texture->Desc.Format, ShaderPlatform)
								? TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI()
								: TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
							AddGuaranteedRasterDrawPass(
								NormalizedInputs.SceneColor.Texture,
								NormalizedInputs.SceneColor.ViewRect,
								PassInputs.OverrideOutput.Texture,
								OrigRect,
								ERenderTargetLoadAction::ELoad,
								FallbackSampler);
						}
						return PassInputs.OverrideOutput;
					}
				}
			}
			return ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, SafeInputs, EffectiveFallbackMethod, LensDistortionLUT);
		};

		if (PassInputs.SceneColor.Texture->Desc.Dimension != ETextureDimension::Texture2D
			|| PassInputs.SceneColor.Texture->Desc.NumSamples != 1
			|| EnumHasAnyFlags(PassInputs.SceneColor.Texture->Desc.Flags, TexCreate_SRGB)
			|| (PassInputs.OverrideOutput.IsValid() && EnumHasAnyFlags(PassInputs.OverrideOutput.Texture->Desc.Flags, TexCreate_SRGB))
			|| (View.Family && View.Family->EngineShowFlags.AlphaInvert)
			|| LensDistortionLUT.IsEnabled())
		{
			return InvokeSafeSpatialFallback();
		}

		const FIntRect InputViewRect = PassInputs.SceneColor.ViewRect;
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
		const EPixelFormat OutputFormat = SelectComputeSafeOutputFormat(
			PassInputs.OverrideOutput.IsValid() ? PassInputs.OverrideOutput.Texture->Desc.Format : PassInputs.SceneColor.Texture->Desc.Format,
			View.GetShaderPlatform(),
			View.GetFeatureLevel(),
			/*bRequiresLinearFiltering=*/false);

		if (OutputFormat == PF_Unknown
			|| !ValidateUpscaleExtents(InputViewRect, PassInputs.SceneColor.Texture->Desc.Extent, TargetRect, 1.0f, 4.0f))
		{
			return InvokeSafeSpatialFallback();
		}

		const float Sharpness = FMath::Clamp(CVarUSRSharpness.GetValueOnRenderThread(), 0.0f, 1.0f);

		FRDGTextureRef Upscaled = AddSpatialUpscaleComputePasses(
			GraphBuilder,
			View,
			PassInputs.SceneColor.Texture,
			InputViewRect,
			OutputViewSize,
			OutputFormat,
			bFastSinglePass,
			Sharpness);

		if (PassInputs.OverrideOutput.IsValid())
		{
			const FRDGTextureDesc& OverrideDesc = PassInputs.OverrideOutput.Texture->Desc;
			const bool bNeedsFullClear = (PassInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear)
				&& (TargetRect.Min != FIntPoint::ZeroValue || TargetRect.Max != OverrideDesc.Extent);
			const bool bCanDirectCopy =
				(OverrideDesc.Dimension == ETextureDimension::Texture2D)
				&& (OverrideDesc.NumSamples == 1)
				&& (TargetRect.Min.X >= 0 && TargetRect.Min.Y >= 0)
				&& (TargetRect.Max.X <= OverrideDesc.Extent.X && TargetRect.Max.Y <= OverrideDesc.Extent.Y)
				&& (OverrideDesc.Format == Upscaled->Desc.Format)
				&& (EnumHasAnyFlags(OverrideDesc.Flags, TexCreate_SRGB) == EnumHasAnyFlags(Upscaled->Desc.Flags, TexCreate_SRGB));
			if (bCanDirectCopy && !bNeedsFullClear)
			{
				FRHICopyTextureInfo CopyInfo;
				CopyInfo.Size = FIntVector(OutputViewSize.X, OutputViewSize.Y, 1);
				CopyInfo.SourcePosition = FIntVector::ZeroValue;
				CopyInfo.DestPosition = FIntVector(TargetRect.Min.X, TargetRect.Min.Y, 0);
				AddCopyTexturePass(GraphBuilder, Upscaled, PassInputs.OverrideOutput.Texture, CopyInfo);
				return PassInputs.OverrideOutput;
			}
			else
			{
				// Guaranteed FCopyRectPS raster blit to OverrideOutput (safe for sRGB, MSAA, and non-UAV targets, never hitting AddCopyTexturePass).
				if (PassInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear)
				{
					AddClearRenderTargetPass(GraphBuilder, PassInputs.OverrideOutput.Texture, FLinearColor::Black);
				}
				const FScreenPassTextureViewport BlitInputViewport(Upscaled->Desc.Extent, FIntRect(FIntPoint::ZeroValue, OutputViewSize));
				const FScreenPassTextureViewport BlitOutputViewport(PassInputs.OverrideOutput.Texture->Desc.Extent, TargetRect);
				TShaderMapRef<FCopyRectPS> BlitPixelShader(GetGlobalShaderMap(View.GetShaderPlatform()));
				FCopyRectPS::FParameters* BlitParameters = GraphBuilder.AllocParameters<FCopyRectPS::FParameters>();
				BlitParameters->InputTexture = Upscaled;
				BlitParameters->InputSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
				BlitParameters->RenderTargets[0] = FRenderTargetBinding(PassInputs.OverrideOutput.Texture, ERenderTargetLoadAction::ELoad);
				AddDrawScreenPass(GraphBuilder, RDG_EVENT_NAME("USR.OverrideOutputBlit"), FScreenPassViewInfo(View), BlitOutputViewport, BlitInputViewport, BlitPixelShader, BlitParameters);
				return PassInputs.OverrideOutput;
			}
		}

		return FScreenPassTexture(Upscaled, FIntRect(FIntPoint::ZeroValue, OutputViewSize));
	}

	// ========================================================================
	// FUSRSceneViewExtension
	// ========================================================================

	FUSRSceneViewExtension::FUSRSceneViewExtension(const FAutoRegister& AutoRegister)
		: FSceneViewExtensionBase(AutoRegister)
	{
	}

	bool FUSRSceneViewExtension::IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const
	{
		return IsUSREnabled() && !ShouldDeferToMetalFX();
	}

	namespace
	{
		static bool IsHigherPriorityUpscalerConfiguredForSetupView()
		{
			static const TCHAR* HigherPriorityUpscalerCVars[] = {
				TEXT("r.MetalFX.Enable"),
				TEXT("r.NGX.DLSS.Enable"),
				TEXT("r.FidelityFX.FSR3.Enabled"),
				TEXT("r.FidelityFX.FSR4.Enabled"),
				TEXT("r.XeSS.Enabled"),
			};
			for (const TCHAR* CVarName : HigherPriorityUpscalerCVars)
			{
				if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(CVarName))
				{
					if (Var->GetInt() > 0)
					{
						return true;
					}
				}
			}
			return false;
		}
	}

	void FUSRSceneViewExtension::SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView)
	{
		if (!IsUSREnabled() || ShouldDeferToMetalFX() || InView.bIsSceneCapture || !InViewFamily.bRealtimeUpdate)
		{
			return;
		}
		if (InViewFamily.GetTemporalUpscalerInterface() != nullptr || InViewFamily.GetPrimarySpatialUpscalerInterface() != nullptr)
		{
			return;
		}
		if (IStereoRendering::IsStereoEyeView(InView))
		{
			return;
		}
		// Never clobber PrimaryScreenPercentageMethod during SetupView when a higher-priority
		// vendor/platform upscaler (MetalFX/DLSS/FSR/XeSS) is configured — BeginRenderViewFamily
		// at priority -10 still cleanly falls back to USR if that upscaler declines the view.
		if (IsHigherPriorityUpscalerConfiguredForSetupView())
		{
			return;
		}

		const int32 Mode = CVarUSRMode.GetValueOnGameThread();
		if (Mode == 1)
		{
			if (InView.State != nullptr && IsTemporalAccumulationBasedMethod(InView.AntiAliasingMethod))
			{
				InView.PrimaryScreenPercentageMethod = EPrimaryScreenPercentageMethod::TemporalUpscale;
			}
		}
		else if (Mode == 2 || Mode == 3)
		{
			InView.PrimaryScreenPercentageMethod = EPrimaryScreenPercentageMethod::SpatialUpscale;
		}
	}

	void FUSRSceneViewExtension::BeginRenderViewFamily(FSceneViewFamily& InViewFamily)
	{
		if (!IsUSREnabled() || ShouldDeferToMetalFX() || !InViewFamily.bRealtimeUpdate || InViewFamily.Views.IsEmpty())
		{
			return;
		}

		// Always respect AppleMetalFX, DLSS, FSR, XeSS, or any higher-priority custom upscaler already installed
		if (InViewFamily.GetTemporalUpscalerInterface() != nullptr || InViewFamily.GetPrimarySpatialUpscalerInterface() != nullptr)
		{
			return;
		}

		bool bAllViewsEligibleForTemporal = true;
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
		const int32 Mode = CVarUSRMode.GetValueOnGameThread();
		EUSRQualityPath Path = SelectEffectivePath(
			Mode,
			bAllViewsEligibleForTemporal,
			PrimaryView->PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::TemporalUpscale,
			PrimaryView->PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::SpatialUpscale,
			IsMobileSpatialFastPreferred());

		// If a higher-priority upscaler CVar prevented SetupView from setting PrimaryScreenPercentageMethod
		// and that upscaler declined the view, never install an unexecuted upscaler or silently switch an explicit mode.
		if ((Path == EUSRQualityPath::SpatialTwoPass || Path == EUSRQualityPath::SpatialFastSinglePass)
			&& PrimaryView->PrimaryScreenPercentageMethod != EPrimaryScreenPercentageMethod::SpatialUpscale)
		{
			Path = EUSRQualityPath::None;
		}
		else if (Path == EUSRQualityPath::Temporal
			&& (PrimaryView->PrimaryScreenPercentageMethod != EPrimaryScreenPercentageMethod::TemporalUpscale
				|| SelectFallbackRenderTargetFormat(PF_FloatRGBA, PrimaryView->GetShaderPlatform()) == PF_Unknown))
		{
			Path = EUSRQualityPath::None;
		}

		switch (Path)
		{
		case EUSRQualityPath::Temporal:
			InViewFamily.SetTemporalUpscalerInterface(new FUSRTemporalUpscaler());
			break;
		case EUSRQualityPath::SpatialTwoPass:
			InViewFamily.SetPrimarySpatialUpscalerInterface(new FUSRSpatialUpscaler(/*bInFastSinglePass=*/false));
			break;
		case EUSRQualityPath::SpatialFastSinglePass:
			InViewFamily.SetPrimarySpatialUpscalerInterface(new FUSRSpatialUpscaler(/*bInFastSinglePass=*/true));
			break;
		case EUSRQualityPath::None:
		default:
			break;
		}
	}
}
