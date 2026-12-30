// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE
#undef UE_DISABLE_SHADER_REGISTRATION
#define UE_DISABLE_SHADER_REGISTRATION 1
#undef UE_DISABLE_SCENE_EXTENSION_REGISTRATION
#define UE_DISABLE_SCENE_EXTENSION_REGISTRATION 1
#endif
#include "NaniteRayTracingSceneExtension.h"

#if RHI_RAYTRACING

#include "GPUScene.h"
#include "RenderGraphBuilder.h"
#include "RenderUtils.h"
#include "ScenePrivate.h"
#include "SceneRendering.h"
#include "SystemTextures.h"

IMPLEMENT_SCENE_EXTENSION(FNaniteRayTracingSceneExtension);

namespace Nanite
{
	TRDGUniformBufferRef<FNaniteRayTracingUniformParameters> GetRayTracingUniformBuffer(FRDGBuilder& GraphBuilder)
	{
		if (FSceneRendererBase* SceneRenderer = FSceneRendererBase::GetActiveInstance(GraphBuilder))
		{
			if (const FNaniteRayTracingSceneExtensionRenderer* NaniteRayTracingRenderer = SceneRenderer->GetSceneExtensionRendererPtr<FNaniteRayTracingSceneExtensionRenderer>())
			{
				if (TRDGUniformBufferRef<FNaniteRayTracingUniformParameters> UniformBuffer = NaniteRayTracingRenderer->GetUniformBuffer())
				{
					return UniformBuffer;
				}
			}
		}

		FNaniteRayTracingUniformParameters* Parameters = GraphBuilder.AllocParameters<FNaniteRayTracingUniformParameters>();
		GRayTracingManager.SetUniformParameters(GraphBuilder, false, *Parameters);

		return GraphBuilder.CreateUniformBuffer(Parameters);
	}

	FRHIUniformBuffer* GetRayTracingUniformBufferRHI(FRDGBuilder& GraphBuilder)
	{
		return GraphBuilder.ConvertToExternalUniformBuffer(GetRayTracingUniformBuffer(GraphBuilder));
	}
} // namespace Nanite

FNaniteRayTracingSceneExtension::FNaniteRayTracingSceneExtension(FScene& InScene)
	: ISceneExtension(InScene)
{
}

FNaniteRayTracingSceneExtension::~FNaniteRayTracingSceneExtension()
{
}

bool FNaniteRayTracingSceneExtension::ShouldCreateExtension(FScene& InScene)
{
	return IsRayTracingAllowed();
}

ISceneExtensionRenderer* FNaniteRayTracingSceneExtension::CreateRenderer(FSceneRendererBase& InSceneRenderer, const FEngineShowFlags& EngineShowFlags)
{
	return new FNaniteRayTracingSceneExtensionRenderer(InSceneRenderer, *this);
}

FNaniteRayTracingSceneExtensionRenderer::FNaniteRayTracingSceneExtensionRenderer(FSceneRendererBase& InSceneRenderer, FNaniteRayTracingSceneExtension& InSceneExtension)
	: ISceneExtensionRenderer(InSceneRenderer)
	, SceneExtension(InSceneExtension)
{
}

void FNaniteRayTracingSceneExtensionRenderer::UpdateUniformBuffer(FRDGBuilder& GraphBuilder, bool bShouldRenderNanite)
{
	FNaniteRayTracingUniformParameters* Parameters = GraphBuilder.AllocParameters<FNaniteRayTracingUniformParameters>();

	Nanite::GRayTracingManager.SetUniformParameters(GraphBuilder, bShouldRenderNanite, *Parameters);

	UniformBuffer = GraphBuilder.CreateUniformBuffer(Parameters);

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Nanite::GRayTracingManager.SetLastUniformBuffer(UniformBuffer);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

#endif // RHI_RAYTRACING

#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE
#undef UE_DISABLE_SHADER_REGISTRATION
#define UE_DISABLE_SHADER_REGISTRATION 0
#undef UE_DISABLE_SCENE_EXTENSION_REGISTRATION
#define UE_DISABLE_SCENE_EXTENSION_REGISTRATION 0
#endif
