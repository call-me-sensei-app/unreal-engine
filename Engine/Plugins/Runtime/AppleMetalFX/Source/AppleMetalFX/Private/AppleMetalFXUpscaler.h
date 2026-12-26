// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "PostProcess/PostProcessUpscale.h"
#include "SceneViewExtension.h"
#include "TemporalUpscaler.h"

DECLARE_LOG_CATEGORY_EXTERN(LogAppleMetalFX, Log, All);

namespace AppleMetalFX
{
	bool IsMetalFXEnabled();
	bool IsTemporalScalerSupported();
	bool IsSpatialScalerSupported();
	void ShutdownCaches();

	class FMetalFXTemporalUpscaler final : public UE::Renderer::Private::ITemporalUpscaler
	{
	public:
		static const TCHAR* GetStaticDebugName();

		virtual const TCHAR* GetDebugName() const override;
		virtual FOutputs AddPasses(
			FRDGBuilder& GraphBuilder,
			const FSceneView& View,
			const FInputs& Inputs) const override;
		virtual float GetMinUpsampleResolutionFraction() const override;
		virtual float GetMaxUpsampleResolutionFraction() const override;
		virtual ITemporalUpscaler* Fork_GameThread(const FSceneViewFamily& ViewFamily) const override;
	};

	class FMetalFXSpatialUpscaler final : public ISpatialUpscaler
	{
	public:
		virtual const TCHAR* GetDebugName() const override;
		virtual ISpatialUpscaler* Fork_GameThread(const FSceneViewFamily& ViewFamily) const override;
		virtual FScreenPassTexture AddPasses(
			FRDGBuilder& GraphBuilder,
			const FViewInfo& View,
			const FInputs& PassInputs) const override;
	};

	class FMetalFXSceneViewExtension final : public FSceneViewExtensionBase
	{
	public:
		explicit FMetalFXSceneViewExtension(const FAutoRegister& AutoRegister);

		virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {}
		virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override;
		virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override;
		virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override;
	};
}
