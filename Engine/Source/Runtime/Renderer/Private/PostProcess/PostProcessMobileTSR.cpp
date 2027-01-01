// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PostProcess/TemporalAA.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "PostProcess/PostProcessing.h"
#include "RenderGraphBuilder.h"
#include "RenderUtils.h"
#include "RHIStaticStates.h"
#include "SceneRendering.h"
#include "SceneViewState.h"
#include "ScreenPass.h"
#include "ShaderParameterStruct.h"
#include "SystemTextures.h"

static TAutoConsoleVariable<float> CVarMobileTSRKernelScale(
	TEXT("r.Mobile.TSR.KernelScale"),
	1.0f,
	TEXT("Scale of the mobile TSR reconstruction kernel, clamped to [0.25, 1.35]. Higher is sharper but aliases more"),
	ECVF_RenderThreadSafe);

namespace
{
	// Not R11G11B10: some mobile GPUs round its stores toward zero, stalling a low-alpha history
	constexpr EPixelFormat MobileTSRHistoryFormat = PF_FloatRGBA;

	// Per unit of closest depth, tuned on device at 1050x486. Scales with field of view and input resolution, like the depth step on slanted surfaces
	constexpr float MobileTSRDepthSeparation = 1.37e-05f;
	constexpr float MobileTSRDepthSeparationDiagonal = 1157.0f;
}

DECLARE_GPU_STAT(MobileTSR);

class FMobileTSRPS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMobileTSRPS);
	SHADER_USE_PARAMETER_STRUCT(FMobileTSRPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_STRUCT(FScreenPassTextureViewportParameters, InputInfo)
		SHADER_PARAMETER_STRUCT(FScreenPassTextureViewportParameters, OutputInfo)
		SHADER_PARAMETER_STRUCT(FScreenPassTextureViewportParameters, HistoryInfo)
		SHADER_PARAMETER(FVector2f, InputJitter)
		SHADER_PARAMETER(float, HistoryPreExposureCorrection)
		SHADER_PARAMETER(float, HistoryValid)
		SHADER_PARAMETER(float, KernelScale)
		SHADER_PARAMETER(float, DepthSeparation)
		SHADER_PARAMETER(float, VelocityValid)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColorTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneVelocityTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, HistoryTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, OscillationStateTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, SceneDepthSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, HistorySampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, OscillationStateSampler)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return SupportsMobileTSR(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		// Keeps half as mediump under r.Mobile.FloatPrecisionMode=2. UVs and depth are float, so stay full precision
		OutEnvironment.FullPrecisionInPS = false;
	}
};

IMPLEMENT_GLOBAL_SHADER(FMobileTSRPS, "/Engine/Private/MobileTSR.usf", "MainPS", SF_Pixel);

bool ShouldUseMobileTSR(const FViewInfo& View)
{
	// Upscaling only, depth in output alpha, 2D textures, and depth tests scaled by the field of view
	const FIntPoint OutputSize = View.GetSecondaryViewRectSize();
	const bool bSupersampling = View.ViewRect.Width() > OutputSize.X || View.ViewRect.Height() > OutputSize.Y;
	const bool bPropagateAlpha = IsMobilePropagateAlphaEnabled(View.GetShaderPlatform()) || IsPostProcessingWithAlphaChannelSupported();
	// The 2x2 closest-depth gather needs a view at least 2 texels wide and tall
	const bool bTooSmallForGather = View.ViewRect.Width() < 2 || View.ViewRect.Height() < 2;
	// The history needs a renderable half float target, same check as scene color
	static_assert(MobileTSRHistoryFormat == PF_FloatRGBA);
	return View.PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::TemporalUpscale
		&& GSupportsRenderTargetFormat_PF_FloatRGBA
		&& !bSupersampling
		&& !bTooSmallForGather
		&& !bPropagateAlpha
		&& !View.bIsMobileMultiViewEnabled
		&& View.IsPerspectiveProjection();
}

FDefaultTemporalUpscaler::FOutputs AddMobileTSRPasses(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	const FDefaultTemporalUpscaler::FInputs& PassInputs)
{
	const FIntRect InputRect = PassInputs.SceneColor.ViewRect;
	const FIntRect OutputRect(FIntPoint::ZeroValue, View.GetSecondaryViewRectSize());

	RDG_EVENT_SCOPE_STAT(GraphBuilder, MobileTSR, "MobileTSR %dx%d -> %dx%d", InputRect.Width(), InputRect.Height(), OutputRect.Width(), OutputRect.Height());

	FIntPoint OutputExtent;
	QuantizeSceneBufferSize(OutputRect.Size(), OutputExtent);

	// PrepareViewStatePrevFrameViewInfo already resets PrevViewInfo on camera cuts
	const FTemporalAAHistory& PrevHistory = View.PrevViewInfo.MobileTSRHistory;
	const bool bHistoryValid = PrevHistory.IsValid() && PrevHistory.ViewportRect.Size() == OutputRect.Size();
	FRDGTextureRef HistoryTexture = bHistoryValid ? GraphBuilder.RegisterExternalTexture(PrevHistory.RT[0]) : GSystemTextures.GetBlackDummy(GraphBuilder);
	FRDGTextureRef PrevOscillationTexture = bHistoryValid ? GraphBuilder.RegisterExternalTexture(PrevHistory.RT[1]) : GSystemTextures.GetBlackDummy(GraphBuilder);
	const FIntRect HistoryRect = bHistoryValid ? PrevHistory.ViewportRect : FIntRect(0, 0, 1, 1);

	// No UAV flag, so the outputs keep framebuffer compression on tilers
	FRDGTextureRef OutputTexture = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(OutputExtent, MobileTSRHistoryFormat, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_RenderTargetable),
		TEXT("MobileTSR.History"));
	FRDGTextureRef OscillationTexture = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(OutputExtent, PF_R8, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_RenderTargetable),
		TEXT("MobileTSR.OscillationState"));

	const float TanHalfFOVX = FMath::Tan(View.ViewMatrices.ComputeHalfFieldOfViewPerAxis().X);
	const float DiagonalLength = FVector2f(InputRect.Size()).Size();

	// 1x1 dummy without a velocity pass; the shader then reprojects from the camera only
	const FIntPoint VelocityExtent = PassInputs.SceneVelocity.Texture->Desc.Extent;
	const bool bVelocityValid = VelocityExtent.X >= InputRect.Max.X && VelocityExtent.Y >= InputRect.Max.Y;

	FMobileTSRPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FMobileTSRPS::FParameters>();
	PassParameters->View = View.ViewUniformBuffer;
	PassParameters->InputInfo = GetScreenPassTextureViewportParameters(FScreenPassTextureViewport(PassInputs.SceneColor));
	PassParameters->OutputInfo = GetScreenPassTextureViewportParameters(FScreenPassTextureViewport(OutputExtent, OutputRect));
	PassParameters->HistoryInfo = GetScreenPassTextureViewportParameters(FScreenPassTextureViewport(HistoryTexture->Desc.Extent, HistoryRect));
	PassParameters->InputJitter = FVector2f(View.TemporalJitterPixels);
	PassParameters->HistoryPreExposureCorrection = bHistoryValid ? View.PreExposure / View.PrevViewInfo.SceneColorPreExposure : 1.0f;
	PassParameters->HistoryValid = bHistoryValid ? 1.0f : 0.0f;
	PassParameters->KernelScale = FMath::Clamp(CVarMobileTSRKernelScale.GetValueOnRenderThread(), 0.25f, 1.35f);
	PassParameters->DepthSeparation = MobileTSRDepthSeparation * TanHalfFOVX * FMath::Square(MobileTSRDepthSeparationDiagonal) / FMath::Max(DiagonalLength, 1.0f);
	PassParameters->VelocityValid = bVelocityValid ? 1.0f : 0.0f;
	PassParameters->SceneColorTexture = PassInputs.SceneColor.Texture;
	PassParameters->SceneDepthTexture = PassInputs.SceneDepth.Texture;
	PassParameters->SceneVelocityTexture = PassInputs.SceneVelocity.Texture;
	PassParameters->HistoryTexture = HistoryTexture;
	PassParameters->OscillationStateTexture = PrevOscillationTexture;
	PassParameters->SceneDepthSampler = TStaticSamplerState<SF_Point>::GetRHI();
	PassParameters->HistorySampler = TStaticSamplerState<SF_Bilinear>::GetRHI();
	PassParameters->OscillationStateSampler = TStaticSamplerState<SF_Point>::GetRHI();
	PassParameters->RenderTargets[0] = FRenderTargetBinding(OutputTexture, ERenderTargetLoadAction::ENoAction);
	PassParameters->RenderTargets[1] = FRenderTargetBinding(OscillationTexture, ERenderTargetLoadAction::ENoAction);

	const FScreenPassTextureViewport OutputViewport(OutputExtent, OutputRect);
	TShaderMapRef<FMobileTSRPS> PixelShader(View.ShaderMap);
	AddDrawScreenPass(GraphBuilder, RDG_EVENT_NAME("MobileTSR Update (PS)"), View, OutputViewport, OutputViewport, PixelShader, PassParameters);

	if (!View.bStatePrevViewInfoIsReadOnly)
	{
		FTemporalAAHistory& NewHistory = View.ViewState->PrevFrameViewInfo.MobileTSRHistory;
		NewHistory.ViewportRect = OutputRect;
		NewHistory.ReferenceBufferSize = OutputExtent;
		GraphBuilder.QueueTextureExtraction(OutputTexture, &NewHistory.RT[0]);
		GraphBuilder.QueueTextureExtraction(OscillationTexture, &NewHistory.RT[1]);

		// Mobile SSR reads last frame's colour here, and TAA resumes from it. Anti-ghosting TAA reads the alpha depth as its mask
		// and drops that first frame on static pixels
		FTemporalAAHistory& SceneColorHistory = View.ViewState->PrevFrameViewInfo.TemporalAAHistory;
		SceneColorHistory.ViewportRect = OutputRect;
		SceneColorHistory.ReferenceBufferSize = OutputExtent;
		GraphBuilder.QueueTextureExtraction(OutputTexture, &SceneColorHistory.RT[0]);
	}

	FDefaultTemporalUpscaler::FOutputs Outputs;
	Outputs.FullRes = FScreenPassTextureSlice::CreateFromScreenPassTexture(GraphBuilder, FScreenPassTexture(OutputTexture, OutputRect));
	return Outputs;
}
