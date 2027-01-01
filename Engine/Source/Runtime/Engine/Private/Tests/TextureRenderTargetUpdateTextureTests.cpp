// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace TextureRenderTargetUpdateTextureTests
{

// ConstructTexture must fail with an error, not assert, when the render target's resource is smaller than its surface (e.g. right after a resize).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FConstructTextureStaleResourceTest, "System.Engine.Rendering.TextureRenderTarget.ConstructTexture.StaleResourceSize", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FConstructTextureStaleResourceTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Render target readback requires a real RHI; skipped with rendering disabled."));
		return true;
	}

	UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient);
	RenderTarget->InitCustomFormat(8, 8, PF_B8G8R8A8, false);
	FlushRenderingCommands();
	ON_SCOPE_EXIT
	{
		RenderTarget->ReleaseResource();
		FlushRenderingCommands();
		RenderTarget->MarkAsGarbage();
	};

	// Resize the surface without rebuilding the resource, so the read returns 64 of the 256 pixels the surface needs.
	RenderTarget->SizeX = 16;
	RenderTarget->SizeY = 16;

	FText ErrorMessage;
	UTexture* Texture = RenderTarget->ConstructTexture(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UTexture2D::StaticClass(), TEXT("StaleResourceSizeTexture")).ToString(), RF_Transient, CTF_Default, nullptr, &ErrorMessage);
	TestNull(TEXT("ConstructTexture returns null when the read returns the wrong number of pixels"), Texture);
	TestFalse(TEXT("ConstructTexture reports why it failed"), ErrorMessage.IsEmpty());
	return true;
}

}

#endif
