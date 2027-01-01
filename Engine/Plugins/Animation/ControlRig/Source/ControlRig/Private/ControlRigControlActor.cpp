// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ControlRigControlActor.h"
#include "Components/StaticMeshComponent.h"
#include "ControlRigGizmoLibrary.h"
#include "Engine/AssetManager.h"
#include "Engine/StreamableManager.h"
#include "IControlRigObjectBinding.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "ControlRig.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ControlRigControlActor)

#define LOCTEXT_NAMESPACE "ControlRigControlActor"

AControlRigControlActor::AControlRigControlActor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bRefreshOnTick(true)
	, bIsSelectable(true)
	, ColorParameter(TEXT("Color"))
	, bCastShadows(false)
{
	ActorRootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("SceneComponent0"));
	SetRootComponent(ActorRootComponent);

	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bTickEvenWhenPaused = true;
	PrimaryActorTick.TickGroup = TG_PostUpdateWork;

	PrimaryActorTick.bStartWithTickEnabled = true;
	bAllowTickBeforeBeginPlay = true;
	
	SetActorEnableCollision(false);
	

	Refresh();
}

AControlRigControlActor::~AControlRigControlActor()
{
	RemoveUnbindDelegate();
}

void AControlRigControlActor::RemoveUnbindDelegate() const
{
	if (ControlRig)
	{
		if (TSharedPtr<IControlRigObjectBinding> Binding = ControlRig->GetObjectBinding())
		{
			Binding->OnControlRigUnbind().RemoveAll(this);
		}
	}
}

void AControlRigControlActor::HandleControlRigUnbind()
{
	CancelPendingAssetLoads();
	FailedAssetLoadPaths.Reset();
	Clear();
	Refresh();
}

void AControlRigControlActor::CancelPendingAssetLoads()
{
	++AsyncLoadRequestId;

	if (PendingAssetLoadHandle.IsValid())
	{
		PendingAssetLoadHandle->CancelHandle();
		PendingAssetLoadHandle.Reset();
	}
	if (ShapeLibrariesLoadHandle.IsValid())
	{
		ShapeLibrariesLoadHandle->CancelHandle();
		ShapeLibrariesLoadHandle.Reset();
	}
}

bool AControlRigControlActor::RequestAsyncAssetLoad(TArray<FSoftObjectPath>&& InAssetsToLoad, bool bIsShapeLibraryStage)
{
	if (InAssetsToLoad.IsEmpty() || !UAssetManager::IsInitialized())
	{
		return false;
	}

	const uint64 RequestId = ++AsyncLoadRequestId;
	TArray<FSoftObjectPath> RequestedPaths = InAssetsToLoad;
	TSharedRef<bool> bIsInRequestCall = MakeShared<bool>(true);
	TSharedRef<bool> bCompletedSynchronously = MakeShared<bool>(false);

	TSharedPtr<FStreamableHandle> Handle = UAssetManager::GetStreamableManager().RequestAsyncLoad(
		MoveTemp(InAssetsToLoad),
		FStreamableDelegate::CreateWeakLambda(this, [this, RequestId, RequestedPaths = MoveTemp(RequestedPaths), bIsInRequestCall, bCompletedSynchronously]()
		{
			for (const FSoftObjectPath& Path : RequestedPaths)
			{
				if (Path.ResolveObject() == nullptr)
				{
					FailedAssetLoadPaths.Add(Path);
				}
			}

			if (RequestId != AsyncLoadRequestId)
			{
				return;
			}

			if (*bIsInRequestCall)
			{
				*bCompletedSynchronously = true;
				return;
			}

			PendingAssetLoadHandle.Reset();
			Refresh();
		}),
		FStreamableManager::AsyncLoadHighPriority);

	*bIsInRequestCall = false;

	if (*bCompletedSynchronously || !Handle.IsValid() || Handle->HasLoadCompleted())
	{
		if (bIsShapeLibraryStage && Handle.IsValid())
		{
			ShapeLibrariesLoadHandle = MoveTemp(Handle);
		}
		return false;
	}

	PendingAssetLoadHandle = Handle;
	if (bIsShapeLibraryStage)
	{
		ShapeLibrariesLoadHandle = MoveTemp(Handle);
	}
	return true;
}

void AControlRigControlActor::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	if (Ar.IsLoading())
	{
PRAGMA_DISABLE_DEPRECATION_WARNINGS
		if (ControlRigClass)
		{
			ControlRigAssetReference.Set(ControlRigClass);
			ControlRigClass = nullptr;
		}
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
}

#if WITH_EDITOR

void AControlRigControlActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberPropertyName == GET_MEMBER_NAME_CHECKED(AControlRigControlActor, ActorToTrack) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(AControlRigControlActor, ControlRigAssetReference) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(AControlRigControlActor, MaterialOverride) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(AControlRigControlActor, ColorParameter) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(AControlRigControlActor, bCastShadows))
	{
		FailedAssetLoadPaths.Reset();
		ResetControlActor();
		Refresh();
	}
}

#endif

void AControlRigControlActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	if (bRefreshOnTick)
	{
		Refresh();
	}
}

void AControlRigControlActor::Clear()
{
	if (ActorRootComponent)
	{
		TArray<USceneComponent*> ChildComponents;
		ActorRootComponent->GetChildrenComponents(true, ChildComponents);
		for (USceneComponent* Child : ChildComponents)
		{
			if (UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(Child))
			{
				if (IsValid(StaticMeshComponent))
				{
					Components.AddUnique(StaticMeshComponent);	
				}
			}
		}

		for (USceneComponent* Component : Components)
		{
			if (IsValid(Component))
			{
				Component->DetachFromComponent(FDetachmentTransformRules::KeepRelativeTransform);
				Component->UnregisterComponent();
				Component->DestroyComponent();	
			}
		}
	}

	ControlNames.Reset();
	ShapeTransforms.Reset();
	Components.Reset();
	Materials.Reset();
}

void AControlRigControlActor::ResetControlActor()
{
	CancelPendingAssetLoads();
	RemoveUnbindDelegate();
	ControlRig = nullptr;
	Clear();
}

void AControlRigControlActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	FailedAssetLoadPaths.Reset();
	ResetControlActor();
	Super::EndPlay(EndPlayReason);
}

void AControlRigControlActor::BeginDestroy()
{
	// since end play is not always called, we have to clear the delegate here
	// clearing it at destructor might be too late as in some cases, the control rig was already GCed
	FailedAssetLoadPaths.Reset();
	ResetControlActor();
	Super::BeginDestroy();
}

void AControlRigControlActor::Refresh()
{
	if (ActorToTrack == nullptr)
	{
		return;
	}

	// If an async asset load is already in flight for the currently bound ControlRig, wait for its callback
	// instead of resetting and restarting the request on every Tick.
	if (ControlRig.IsLoaded() && PendingAssetLoadHandle.IsValid() && PendingAssetLoadHandle->IsLoadingInProgress())
	{
		return;
	}

	// workaround to make sure we get a clean reset when the object was initialized from an existing template instance but some arrays didn't get populated somehow...
	if (ControlNames.IsEmpty() || ControlNames.Num() != Components.Num() || ControlNames.Num() != Materials.Num() || ControlNames.Num() != ShapeTransforms.Num())
	{
		// Preserve ShapeLibrariesLoadHandle across Stage 1 -> Stage 2 so GC cannot evict freshly loaded libraries
		// while Stage 2 is loading their materials and shape proxies.
		TSharedPtr<FStreamableHandle> PreservedLibrariesHandle = MoveTemp(ShapeLibrariesLoadHandle);
		ResetControlActor();
		ShapeLibrariesLoadHandle = MoveTemp(PreservedLibrariesHandle);
	}

	if (ControlRig == nullptr)
	{
		TArray<UControlRig*> Rigs = UControlRig::FindControlRigsFromReference(ActorToTrack, ControlRigAssetReference);
		if(Rigs.Num() > 0)
		{
			ControlRig = Rigs[0];
		}
		
		if (ControlRig == nullptr)
		{
			ShapeLibrariesLoadHandle.Reset();
			return;
		}

		RemoveUnbindDelegate();
		if (const TSharedPtr<IControlRigObjectBinding> Binding = ControlRig->GetObjectBinding())
		{
			Binding->OnControlRigUnbind().AddUObject(this, &AControlRigControlActor::HandleControlRigUnbind);
		}

		const TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& ShapeLibraries = ControlRig->GetShapeLibrariesNoLoad();
		if(ShapeLibraries.IsEmpty())
		{
			ShapeLibrariesLoadHandle.Reset();
			return;
		}
		
		// disable collision again
		SetActorEnableCollision(false);

		// Stage 1: ensure any unloaded shape libraries are loaded asynchronously before inspecting their shapes/materials.
		{
			TArray<FSoftObjectPath> LibrariesToLoad;
			for (const TSoftObjectPtr<UControlRigShapeLibrary>& ShapeLibrary : ShapeLibraries)
			{
				if (!ShapeLibrary.IsLoaded() && !ShapeLibrary.IsNull())
				{
					const FSoftObjectPath LibraryPath = ShapeLibrary.ToSoftObjectPath();
					if (!FailedAssetLoadPaths.Contains(LibraryPath))
					{
						LibrariesToLoad.AddUnique(LibraryPath);
					}
				}
			}

			if (RequestAsyncAssetLoad(MoveTemp(LibrariesToLoad), /*bIsShapeLibraryStage=*/true))
			{
				return;
			}
		}

		auto IsSupportedControlType = [](ERigControlType ControlType) -> bool
		{
			switch (ControlType)
			{
				case ERigControlType::Float:
				case ERigControlType::ScaleFloat:
				case ERigControlType::Integer:
				case ERigControlType::Vector2D:
				case ERigControlType::Position:
				case ERigControlType::Scale:
				case ERigControlType::Rotator:
				case ERigControlType::Transform:
				case ERigControlType::TransformNoScale:
				case ERigControlType::EulerTransform:
					return true;
				default:
					return false;
			}
		};

		const bool bUseMaterialOverride = (MaterialOverride != nullptr && !ColorParameter.IsEmpty());
		URigHierarchy* Hierarchy = ControlRig->GetHierarchy();

		// Stage 2: collect any unloaded materials and shape proxies referenced by controls and load them asynchronously in one batch.
		{
			TArray<FSoftObjectPath> AssetsToLoad;
			Hierarchy->ForEach<FRigControlElement>([this, &ShapeLibraries, Hierarchy, bUseMaterialOverride, &IsSupportedControlType, &AssetsToLoad](FRigControlElement* ControlElement) -> bool
			{
				const FControlSettingsTopology& TopologyControlSettings = Hierarchy->GetControlSettingsTopology(ControlElement);
				if (!TopologyControlSettings.SupportsShape() || !IsSupportedControlType(TopologyControlSettings.ControlType))
				{
					return true;
				}

				const FRigControlShapeData& ControlShapeData = Hierarchy->GetControlSettingsShapeData(ControlElement);
				if (const FControlRigShapeDefinition* ShapeDef = UControlRigShapeLibrary::GetShapeByName(ControlShapeData.ShapeName, ShapeLibraries, ControlRig->ShapeLibraryNameMap))
				{
					if (!bUseMaterialOverride && ShapeDef->Library.IsValid())
					{
						const TSoftObjectPtr<UMaterial>& DefaultMaterial = ShapeDef->Library->DefaultMaterial;
						if (!DefaultMaterial.IsLoaded() && !DefaultMaterial.IsNull())
						{
							const FSoftObjectPath MaterialPath = DefaultMaterial.ToSoftObjectPath();
							if (!FailedAssetLoadPaths.Contains(MaterialPath))
							{
								AssetsToLoad.AddUnique(MaterialPath);
							}
						}
					}

					if (!ShapeDef->ShapeProxy.IsLoaded() && !ShapeDef->ShapeProxy.IsNull())
					{
						const FSoftObjectPath ProxyPath = ShapeDef->ShapeProxy.ToSoftObjectPath();
						if (!FailedAssetLoadPaths.Contains(ProxyPath))
						{
							AssetsToLoad.AddUnique(ProxyPath);
						}
					}
				}
				return true;
			});

			if (RequestAsyncAssetLoad(MoveTemp(AssetsToLoad), /*bIsShapeLibraryStage=*/false))
			{
				return;
			}
		}

		const FShapeProxyComponentProviderRegistry& ProviderRegistry = FShapeProxyComponentProviderRegistry::Get();
		Hierarchy->ForEach<FRigControlElement>([this, &ShapeLibraries, Hierarchy, bUseMaterialOverride, &IsSupportedControlType, &ProviderRegistry](FRigControlElement* ControlElement) -> bool
        {
			const FControlSettingsTopology& TopologyControlSettings = Hierarchy->GetControlSettingsTopology(ControlElement);
			if (!TopologyControlSettings.SupportsShape() || !IsSupportedControlType(TopologyControlSettings.ControlType))
			{
				return true;
			}

			const FRigControlShapeData& ControlShapeData = Hierarchy->GetControlSettingsShapeData(ControlElement);
			if (const FControlRigShapeDefinition* ShapeDef = UControlRigShapeLibrary::GetShapeByName(ControlShapeData.ShapeName, ShapeLibraries, ControlRig->ShapeLibraryNameMap))
			{
				UMaterialInterface* BaseMaterial = nullptr;
				if (bUseMaterialOverride)
				{
					BaseMaterial = MaterialOverride;
					ColorParameterName = *ColorParameter;
				}
				else
				{
					if (!ShapeDef->Library.IsValid())
					{
						return true;
					}

					BaseMaterial = ShapeDef->Library->DefaultMaterial.Get();
					ColorParameterName = ShapeDef->Library->MaterialColorParameter;
				}

				UPrimitiveComponent* Component = [ShapeDef, Outer = ActorRootComponent, &ProviderRegistry]() -> UPrimitiveComponent*
				{
					constexpr bool bLoadPending = false;
					if (UObject* Proxy = ShapeDef->GetShapeProxy(bLoadPending))
					{
						return ProviderRegistry.GetNewProxyComponent(Proxy, Outer);
					}
					return nullptr;
				}();

				if (Component)
				{
					Component->SetupAttachment(ActorRootComponent);
					Component->RegisterComponent();
					Component->bCastStaticShadow = bCastShadows;
					Component->bCastDynamicShadow = bCastShadows;

					UMaterialInstanceDynamic* MaterialInstance = UMaterialInstanceDynamic::Create(BaseMaterial, Component);
					for (int32 Index = 0; Index < Component->GetNumMaterials(); ++Index)
					{
						Component->SetMaterial(Index, MaterialInstance);
					}

					ControlNames.Add(ControlElement->GetFName());
					ShapeTransforms.Add(UControlRigShapeLibrary::ComposeShapeTransform(ShapeDef->Transform, Hierarchy->GetControlShapeTransform(ControlElement, ERigTransformType::CurrentLocal)));
					Components.Add(Component);
					Materials.Add(MaterialInstance);
				}
			}
			return true;
		});

		// Components and MaterialInstances now hold strong references to the loaded proxies and materials.
		ShapeLibrariesLoadHandle.Reset();
	}

	for (int32 GizmoIndex = 0; GizmoIndex < ControlNames.Num(); GizmoIndex++)
	{
		URigHierarchy* Hierarchy = ControlRig->GetHierarchy();

		USceneComponent* Component = Components[GizmoIndex];
		const FRigElementKey ControlKey(ControlNames[GizmoIndex], ERigElementType::Control);
		const FRigControlElement* ControlElement = Hierarchy->Find<FRigControlElement>(ControlKey);
		if (ControlElement == nullptr)
		{
			if (Component && Component->IsVisible())
			{
				Component->SetVisibility(false);
			}
			continue;
		}
		const FControlSettingsTopology& ControlSettings = Hierarchy->GetControlSettingsTopology(ControlElement);
		const FRigControlShapeData& ControlShapeData = Hierarchy->GetControlSettingsShapeData(ControlElement);
		const bool bVisible = ControlShapeData.IsVisible(ControlSettings);

		if (Component && Component->IsVisible() != bVisible)
		{
			Component->SetVisibility(bVisible);
		}
		if (Component == nullptr)
		{
			continue;
		}

		FTransform ControlTransform = ControlRig->GetControlGlobalTransform(ControlNames[GizmoIndex]);
		Component->SetRelativeTransform(UControlRigShapeLibrary::ComposeShapeTransform(ShapeTransforms[GizmoIndex], ControlTransform));
		Materials[GizmoIndex]->SetVectorParameterValue(ColorParameterName, FVector(ControlShapeData.ShapeColor));
	}
}


#undef LOCTEXT_NAMESPACE

