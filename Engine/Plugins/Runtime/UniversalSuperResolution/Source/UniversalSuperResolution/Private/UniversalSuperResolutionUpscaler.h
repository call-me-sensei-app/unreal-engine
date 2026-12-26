// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "PostProcess/PostProcessUpscale.h"
#include "SceneViewExtension.h"
#include "TemporalUpscaler.h"

DECLARE_LOG_CATEGORY_EXTERN(LogUniversalSuperResolution, Log, All);

namespace UniversalSuperResolution
{
	enum class EUSRQualityPath : uint8
	{
		None = 0,
		Temporal = 1,
		SpatialTwoPass = 2,
		SpatialFastSinglePass = 3
	};

	bool IsUSREnabled();
	bool ShouldDeferToMetalFX();

	/** Pure deterministic mode selector (unit-tested without requiring a live GPU). */
	EUSRQualityPath SelectEffectivePath(
		int32 RequestedMode,
		bool bViewsEligibleForTemporal,
		bool bPrimaryViewTemporal,
		bool bPrimaryViewSpatial,
		bool bPreferFastMobileSinglePass);

	/** Validates input/output rects and scale ratios for safe compute dispatch. */
	bool ValidateUpscaleExtents(
		const FIntRect& InputRect,
		const FIntPoint& InputExtent,
		const FIntRect& OutputRect,
		float MinScale,
		float MaxScale);

	class FUSRTemporalUpscaler final : public UE::Renderer::Private::ITemporalUpscaler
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
		virtual ITemporalUpscaler* Fork_GameThread(const class FSceneViewFamily& ViewFamily) const override;
	};

	class FUSRSpatialUpscaler final : public ISpatialUpscaler
	{
	public:
		explicit FUSRSpatialUpscaler(bool bInFastSinglePass);

		virtual const TCHAR* GetDebugName() const override;
		virtual ISpatialUpscaler* Fork_GameThread(const class FSceneViewFamily& ViewFamily) const override;
		virtual FScreenPassTexture AddPasses(
			FRDGBuilder& GraphBuilder,
			const FViewInfo& View,
			const FInputs& PassInputs) const override;

	private:
		bool bFastSinglePass = false;
	};

	class FUSRSceneViewExtension final : public FSceneViewExtensionBase
	{
	public:
		explicit FUSRSceneViewExtension(const FAutoRegister& AutoRegister);

		virtual int32 GetPriority() const override { return -10; }
		virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {}
		virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override;
		virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override;
		virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override;
	};
}
