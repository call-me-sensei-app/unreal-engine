// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UniversalSuperResolutionUpscaler.h"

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

		static EPixelFormat SelectComputeSafeOutputFormat(EPixelFormat InputFormat)
		{
			auto IsSupportedUAVFormat = [](EPixelFormat Fmt) -> bool
			{
				return Fmt != PF_Unknown
					&& UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::UAV)
					&& UE::PixelFormat::HasCapabilities(Fmt, EPixelFormatCapabilities::TextureSample);
			};

			switch (InputFormat)
			{
			case PF_FloatRGBA:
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

		static UE::Renderer::Private::ITemporalUpscaler::FOutputs AddTemporalFallbackPass(
			FRDGBuilder& GraphBuilder,
			const FSceneView& View,
			const UE::Renderer::Private::ITemporalUpscaler::FInputs& Inputs)
		{
			const FIntRect OutputViewRect = Inputs.OutputViewRect;
			const FIntPoint OutputExtent(
				FMath::Max(1, OutputViewRect.Max.X),
				FMath::Max(1, OutputViewRect.Max.Y));

			const EPixelFormat FallbackFormat =
				(Inputs.SceneColor.IsValid() && Inputs.SceneColor.Texture->Desc.Format != PF_Unknown)
				? Inputs.SceneColor.Texture->Desc.Format
				: PF_FloatRGBA;

			FRDGTextureRef FallbackOutput = GraphBuilder.CreateTexture(
				FRDGTextureDesc::Create2D(
					OutputExtent,
					FallbackFormat,
					FClearValueBinding::Black,
					TexCreate_ShaderResource | TexCreate_RenderTargetable),
				TEXT("USR.TemporalFallbackOutput"));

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

				TShaderMapRef<FUSRFastSpatialCS> ComputeShader(GlobalShaderMap);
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

				TShaderMapRef<FUSRSpatialEASUCS> ComputeShader(GlobalShaderMap);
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

				TShaderMapRef<FUSRSpatialRCASCS> ComputeShader(GlobalShaderMap);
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
			? SelectComputeSafeOutputFormat(Inputs.SceneColor.Texture->Desc.Format)
			: PF_Unknown;

		const bool bValidInputs =
			Inputs.SceneColor.IsValid()
			&& Inputs.SceneDepth.IsValid()
			&& OutputFormat != PF_Unknown
			&& Inputs.SceneColor.Texture->Desc.Dimension == ETextureDimension::Texture2D
			&& Inputs.SceneDepth.Texture->Desc.Dimension == ETextureDimension::Texture2D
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

			TShaderMapRef<FUSRTemporalAccumCS> ComputeShader(GlobalShaderMap);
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

			TShaderMapRef<FUSRSpatialRCASCS> ComputeShader(GlobalShaderMap);
			FComputeShaderUtils::AddPass(
				GraphBuilder,
				RDG_EVENT_NAME("USR.TemporalRCAS %dx%d", OutputViewSize.X, OutputViewSize.Y),
				ComputeShader,
				RcasParams,
				FComputeShaderUtils::GetGroupCount(OutputViewSize, FUSRSpatialRCASCS::ThreadGroupSize));

			FinalDisplayOutput = SharpenedOutput;
		}

		TRefCountPtr<FUSRTemporalHistory> NextHistory = new FUSRTemporalHistory();
		NextHistory->HistorySize = OutputViewSize;
		NextHistory->HistoryFormat = OutputFormat;
		NextHistory->PrevPreExposure = CurrPreExposure;
		GraphBuilder.QueueTextureExtraction(NewHistoryTexture, &NextHistory->HistoryRT);

		FOutputs Outputs;
		Outputs.FullRes = FScreenPassTexture(FinalDisplayOutput, OutputViewRect);
		Outputs.NewHistory = NextHistory;
		return Outputs;
	}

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
		if (!PassInputs.SceneColor.IsValid()
			|| PassInputs.SceneColor.Texture->Desc.Dimension != ETextureDimension::Texture2D
			|| EnumHasAnyFlags(PassInputs.SceneColor.Texture->Desc.Flags, TexCreate_SRGB)
			|| (PassInputs.OverrideOutput.IsValid() && EnumHasAnyFlags(PassInputs.OverrideOutput.Texture->Desc.Flags, TexCreate_SRGB))
			|| (View.Family && View.Family->EngineShowFlags.AlphaInvert))
		{
			return ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, PassInputs, EUpscaleMethod::CatmullRom);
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
			PassInputs.OverrideOutput.IsValid() ? PassInputs.OverrideOutput.Texture->Desc.Format : PassInputs.SceneColor.Texture->Desc.Format);

		if (OutputFormat == PF_Unknown
			|| !ValidateUpscaleExtents(InputViewRect, PassInputs.SceneColor.Texture->Desc.Extent, TargetRect, 1.0f, 4.0f))
		{
			return ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, PassInputs, EUpscaleMethod::CatmullRom);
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
			const bool bNeedsFullClear = (PassInputs.OverrideOutput.LoadAction == ERenderTargetLoadAction::EClear)
				&& (TargetRect.Min != FIntPoint::ZeroValue || TargetRect.Max != PassInputs.OverrideOutput.Texture->Desc.Extent);
			const bool bFormatAndSrgbMatch =
				(PassInputs.OverrideOutput.Texture->Desc.Format == Upscaled->Desc.Format)
				&& (EnumHasAnyFlags(PassInputs.OverrideOutput.Texture->Desc.Flags, TexCreate_SRGB) == EnumHasAnyFlags(Upscaled->Desc.Flags, TexCreate_SRGB));
			if (bFormatAndSrgbMatch && !bNeedsFullClear)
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
				ISpatialUpscaler::FInputs BlitInputs;
				BlitInputs.OverrideOutput = PassInputs.OverrideOutput;
				BlitInputs.SceneColor = FScreenPassTexture(Upscaled, FIntRect(FIntPoint::ZeroValue, OutputViewSize));
				BlitInputs.Stage = PassInputs.Stage;
				return ISpatialUpscaler::AddDefaultUpscalePass(GraphBuilder, View, BlitInputs, EUpscaleMethod::Nearest);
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
		const EUSRQualityPath Path = SelectEffectivePath(
			Mode,
			bAllViewsEligibleForTemporal,
			PrimaryView->PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::TemporalUpscale,
			PrimaryView->PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::SpatialUpscale,
			IsMobileSpatialFastPreferred());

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
