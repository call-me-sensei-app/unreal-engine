// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "RequiredProgramMainCPPInclude.h"
#include "DynamicRHI.h"
#include "RHICommandList.h"
#include "RHIResources.h"
#include "ResourcePool.h"
#include "RenderCore.h"
#include "Misc/App.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#include "Engine/DepthFieldGlowInfo.h"
#include "Engine/SkeletalMeshBuildSettings.h"
#include "Engine/PostProcessSettingsTypes.h"
#include "RenderAssets/RenderAssetPartial.h"
#include "RenderScene/RenderSceneAssetPartial.h"

#if PLATFORM_MAC
#include <sys/resource.h>
#endif

static_assert(!WITH_ENGINE, "UE59Layer1Test must compile strictly without Engine (WITH_ENGINE == 0)");

namespace UE::Layer1Test
{
	// Compile-time type-safety checks for UE6 DECLARE_GET_PARTIAL() / CPartialExtendsClassOrItsBase (9bce7a5ea)
	template<typename ClassType, typename PartialType>
	concept CCanGetPartial = requires(ClassType& Object) { Object.template GetPartial<PartialType>(); };

	static_assert(CCanGetPartial<URenderAssetDescriptor, FRenderSceneAssetPartial>,
		"Owner class must be able to access its cross-module UPARTIAL");
	static_assert(CCanGetPartial<const URenderAssetDerivedDescriptor, FRenderSceneAssetPartial>,
		"Derived class must inherit access to base class UPARTIAL");
	static_assert(CCanGetPartial<URenderAssetDerivedDescriptor, FRenderSceneDerivedAssetPartial>,
		"Derived class without repeating Partial must access its own UPARTIAL");
	static_assert(CCanGetPartial<const URenderAssetDerivedDescriptor, FRenderSceneDerivedAssetPartial>,
		"Const derived class must access its own UPARTIAL");
	static_assert(!CCanGetPartial<URenderAssetDescriptor, FRenderSceneDerivedAssetPartial>,
		"Base class must NOT be allowed to call GetPartial for a derived-only UPARTIAL");
	static_assert(!CCanGetPartial<const URenderAssetDescriptor, FRenderSceneDerivedAssetPartial>,
		"Const base class must NOT be allowed to call GetPartial for a derived-only UPARTIAL");
	static_assert(!CCanGetPartial<URenderAssetUnrelatedObject, FRenderSceneAssetPartial>,
		"Unrelated Partial class must NOT be allowed to call GetPartial for another class's UPARTIAL");
	static_assert(!CCanGetPartial<const URenderAssetUnrelatedObject, FRenderSceneAssetPartial>,
		"Const unrelated Partial class must NOT be allowed to call GetPartial for another class's UPARTIAL");

	// Minimal TResourcePool policy proving RenderCore/Public/ResourcePool.h + MetalRHI work without Engine
	struct FLayer1BufferPoolPolicy
	{
		enum
		{
			NumSafeFrames = 2,
			NumPoolBuckets = 4,
			NumToDrainPerFrame = 8,
			CullAfterFramesNum = 10,
		};

		static uint32 GetPoolBucketIndex(uint32 Size)
		{
			if (Size <= 256) return 0;
			if (Size <= 1024) return 1;
			if (Size <= 4096) return 2;
			return 3;
		}

		static uint32 GetPoolBucketSize(uint32 Bucket)
		{
			static constexpr uint32 Sizes[NumPoolBuckets] = { 256, 1024, 4096, 16384 };
			return Sizes[FMath::Min<uint32>(Bucket, NumPoolBuckets - 1)];
		}

		static uint32 GetCreationArguments(const FBufferRHIRef& Resource)
		{
			return Resource.IsValid() ? Resource->GetSize() : 0u;
		}

		FBufferRHIRef CreateResource(FRHICommandListBase& RHICmdList, uint32 Size)
		{
			const uint32 BucketSize = GetPoolBucketSize(GetPoolBucketIndex(Size));
			const FRHIBufferCreateDesc Desc = FRHIBufferCreateDesc::CreateVertex(TEXT("Layer1PooledVertexBuffer"), BucketSize)
				.AddUsage(EBufferUsageFlags::Static | EBufferUsageFlags::VertexBuffer)
				.SetInitialState(ERHIAccess::VertexOrIndexBuffer);
			return RHICmdList.CreateBuffer(Desc);
		}

		void FreeResource(FBufferRHIRef& Resource)
		{
			Resource.SafeRelease();
		}
	};

	static bool Check(bool bCond, const TCHAR* Name, int32& Passed, int32& Failed)
	{
		if (bCond)
		{
			++Passed;
			return true;
		}
		++Failed;
		fprintf(stderr, "FAIL: %s\n", TCHAR_TO_UTF8(Name));
		return false;
	}
}

DEFINE_LOG_CATEGORY_STATIC(LogUE59Layer1Test, Log, All);

IMPLEMENT_APPLICATION(UE59Layer1Test, "UE59Layer1Test");

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	using namespace UE::Layer1Test;
	const double StartSec = FPlatformTime::Seconds();

	FTaskTagScope Scope(ETaskTag::EGameThread);
	int32 Passed = 0;
	int32 Failed = 0;
	FString RhiName = TEXT("None");
	FString AdapterName = TEXT("None");
	bool bPoolReused = false;
	uint32 AllocatedBytes = 0;

	ON_SCOPE_EXIT
	{
		RequestEngineExit(TEXT("UE59Layer1Test Done"));
		FEngineLoop::AppPreExit();
		FModuleManager::Get().UnloadModulesAtShutdown();
		FEngineLoop::AppExit();
	};

	if (int32 Ret = GEngineLoop.PreInit(ArgC, ArgV))
	{
		fprintf(stderr, "PreInit failed with code %d\n", Ret);
		return Ret;
	}

	const double BootMs = (FPlatformTime::Seconds() - StartSec) * 1000.0;

	// Ensure RenderAssets & RenderScene modules are loaded and their UObjects registered
	FModuleManager::Get().LoadModuleChecked(TEXT("RenderAssets"));
	FModuleManager::Get().LoadModuleChecked(TEXT("RenderScene"));
	ProcessNewlyLoadedUObjects();

	// 1. Verify ScriptPackage=Engine across RenderAssets and RenderScene WITHOUT Engine linked
	UScriptStruct* GlowStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.DepthFieldGlowInfo"));
	UScriptStruct* SkelBuildStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.SkeletalMeshBuildSettings"));
	UScriptStruct* ColorGradeStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.ColorGradePerRangeSettings"));

	Check(GlowStruct == FDepthFieldGlowInfo::StaticStruct() && GlowStruct != nullptr, TEXT("ScriptPackage: /Script/Engine.DepthFieldGlowInfo"), Passed, Failed);
	Check(SkelBuildStruct == FSkeletalMeshBuildSettings::StaticStruct() && SkelBuildStruct != nullptr, TEXT("ScriptPackage: /Script/Engine.SkeletalMeshBuildSettings"), Passed, Failed);
	Check(ColorGradeStruct == FColorGradePerRangeSettings::StaticStruct() && ColorGradeStruct != nullptr, TEXT("ScriptPackage: /Script/Engine.ColorGradePerRangeSettings"), Passed, Failed);

	Check(FindObject<UScriptStruct>(nullptr, TEXT("/Script/RenderAssets.DepthFieldGlowInfo")) == nullptr, TEXT("ScriptPackage: Not in /Script/RenderAssets"), Passed, Failed);
	Check(FindObject<UScriptStruct>(nullptr, TEXT("/Script/RenderScene.ColorGradePerRangeSettings")) == nullptr, TEXT("ScriptPackage: Not in /Script/RenderScene"), Passed, Failed);

	UPackage* EnginePkgFromAssets = GlowStruct ? GlowStruct->GetOutermost() : nullptr;
	UPackage* EnginePkgFromScene = ColorGradeStruct ? ColorGradeStruct->GetOutermost() : nullptr;
	Check(EnginePkgFromAssets != nullptr && EnginePkgFromAssets == EnginePkgFromScene && EnginePkgFromAssets->GetFName() == FName(TEXT("/Script/Engine")),
		TEXT("ScriptPackage: RenderAssets + RenderScene merged into single /Script/Engine UPackage"), Passed, Failed);
	Check(EnginePkgFromAssets && EnginePkgFromAssets->HasAnyPackageFlags(PKG_CompiledIn) && !EnginePkgFromAssets->HasAnyPackageFlags(PKG_EditorOnly | PKG_Developer | PKG_UncookedOnly),
		TEXT("ScriptPackage: Shared /Script/Engine keeps clean runtime flags"), Passed, Failed);

	Check(URenderAssetDescriptor::StaticClass()->GetOutermost()->GetFName() == FName(TEXT("/Script/RenderAssets")),
		TEXT("ScriptPackage: Module's own URenderAssetDescriptor stays in /Script/RenderAssets"), Passed, Failed);

	// 2. Verify cross-module UPARTIAL & UE6 type-safe GetPartial<T>()
	URenderAssetDerivedDescriptor* Obj = NewObject<URenderAssetDerivedDescriptor>(GetTransientPackage());
	Check(Obj != nullptr, TEXT("UPARTIAL: NewObject<URenderAssetDerivedDescriptor>"), Passed, Failed);
	if (Obj)
	{
		FRenderSceneAssetPartial& BasePartial = Obj->GetPartial<FRenderSceneAssetPartial>();
		FRenderSceneDerivedAssetPartial& DerivedPartial = Obj->GetPartial<FRenderSceneDerivedAssetPartial>();
		Check(BasePartial.SceneProxyVersion == 101, TEXT("UPARTIAL: Base partial default value == 101"), Passed, Failed);
		Check(DerivedPartial.DerivedViewMask == 777, TEXT("UPARTIAL: Derived partial default value == 777"), Passed, Failed);
		BasePartial.SceneProxyVersion = 202;
		DerivedPartial.DerivedViewMask = 888;
		const URenderAssetDerivedDescriptor* ConstObj = Obj;
		Check(ConstObj->GetPartial<FRenderSceneAssetPartial>().SceneProxyVersion == 202, TEXT("UPARTIAL: Const base GetPartial matches"), Passed, Failed);
		Check(ConstObj->GetPartial<FRenderSceneDerivedAssetPartial>().DerivedViewMask == 888, TEXT("UPARTIAL: Const derived GetPartial matches"), Passed, Failed);
		Check(&BasePartial.GetOwner() == static_cast<URenderAssetDescriptor*>(Obj), TEXT("UPARTIAL: Base GetOwner() roundtrips to object"), Passed, Failed);
		Check(&DerivedPartial.GetOwner() == Obj, TEXT("UPARTIAL: Derived GetOwner() roundtrips to object"), Passed, Failed);
		Check(Obj->GetClass()->FindPropertyByName(TEXT("SceneProxyVersion")) != nullptr, TEXT("UPARTIAL: Base partial property visible in UClass reflection"), Passed, Failed);
		Check(Obj->GetClass()->FindPropertyByName(TEXT("DerivedViewMask")) != nullptr, TEXT("UPARTIAL: Derived partial property visible in UClass reflection"), Passed, Failed);
	}

	// 3. Verify engine-free MetalRHI + RenderCore/Public/ResourcePool.h on real Apple Metal GPU
	if (IDynamicRHIModule* MetalModule = FModuleManager::Get().LoadModulePtr<IDynamicRHIModule>(TEXT("MetalRHI")))
	{
		if (MetalModule->IsSupported())
		{
			GDynamicRHI = MetalModule->CreateRHI(ERHIFeatureLevel::SM5);
			if (GDynamicRHI)
			{
				GDynamicRHI->Init();
				RhiName = GDynamicRHI->GetName();
				AdapterName = GRHIAdapterName;

				FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
				TResourcePool<FBufferRHIRef, FLayer1BufferPoolPolicy, uint32> Pool;
				FBufferRHIRef Buf1 = Pool.CreatePooledResource(RHICmdList, 512);
				FRHIBuffer* RawPtr1 = Buf1.GetReference();
				AllocatedBytes = Buf1.IsValid() ? Buf1->GetSize() : 0u;
				Check(Buf1.IsValid() && AllocatedBytes == 1024u, TEXT("MetalRHI + ResourcePool: Allocated 1024B Metal vertex buffer"), Passed, Failed);

				Pool.ReleasePooledResource(MoveTemp(Buf1));
				// Advance render-thread frame counter across NumSafeFrames and drain to make bucket reusable
				for (int32 i = 0; i < FLayer1BufferPoolPolicy::NumSafeFrames + 1; ++i)
				{
					++GFrameNumberRenderThread;
					Pool.DrainPool(false);
				}
				FBufferRHIRef Buf2 = Pool.CreatePooledResource(RHICmdList, 512);
				bPoolReused = (Buf2.IsValid() && Buf2.GetReference() == RawPtr1);
				Check(bPoolReused, TEXT("MetalRHI + ResourcePool: Reused pooled Metal vertex buffer"), Passed, Failed);
				Pool.ReleasePooledResource(MoveTemp(Buf2));
				Pool.DrainPool(true);

				RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThreadFlushResources);
				GDynamicRHI->Shutdown();
				delete GDynamicRHI;
				GDynamicRHI = nullptr;
			}
		}
	}
	Check(RhiName == TEXT("Metal"), TEXT("MetalRHI: Real Metal RHI initialized without Engine"), Passed, Failed);

	double PeakRssMb = 0.0;
#if PLATFORM_MAC
	struct rusage Usage {};
	if (getrusage(RUSAGE_SELF, &Usage) == 0)
	{
		PeakRssMb = static_cast<double>(Usage.ru_maxrss) / (1024.0 * 1024.0);
	}
#endif

	const double TotalMs = (FPlatformTime::Seconds() - StartSec) * 1000.0;
	printf("{\"status\":\"%s\",\"with_engine\":%d,\"passed\":%d,\"failed\":%d,\"rhi\":\"%s\",\"adapter\":\"%s\",\"pool_reused\":%s,\"gpu_buf_bytes\":%u,\"boot_ms\":%.2f,\"total_ms\":%.2f,\"peak_rss_mb\":%.2f}\n",
		Failed == 0 ? "PASS" : "FAIL",
		WITH_ENGINE,
		Passed,
		Failed,
		TCHAR_TO_UTF8(*RhiName),
		TCHAR_TO_UTF8(*AdapterName),
		bPoolReused ? "true" : "false",
		AllocatedBytes,
		BootMs,
		TotalMs,
		PeakRssMb);
	fflush(stdout);

	return Failed == 0 ? 0 : 1;
}
