// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "WorldPartition/HLOD/HLODActor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Engine/StaticMesh.h"
#include "EngineUtils.h"
#include "WorldPartition/HLOD/HLODRuntimeSubsystem.h"
#include "Components/PrimitiveComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Misc/PackageName.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5SpecialProjectStreamObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/FortniteReleaseBranchCustomObjectVersion.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(HLODActor)

#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionHelpers.h"

#if WITH_EDITOR
#include "AssetCompilingManager.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/StaticMeshComponent.h"
#include "CoreGlobals.h"
#include "Editor.h"
#include "Engine/StaticMeshSocket.h"
#include "Engine/Texture.h"
#include "HAL/FileManager.h"
#include "MeshDescription.h"
#include "Misc/ArchiveMD5.h"
#include "Misc/CoreDelegates.h"
#include "Misc/NotNull.h"
#include "Modules/ModuleManager.h"
#include "PhysicsEngine/BodySetup.h"
#include "Serialization/ArchiveReplaceObjectRef.h"
#include "StaticMeshCompiler.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "WorldPartition/HLOD/HLODActorDesc.h"
#include "WorldPartition/HLOD/HLODLayer.h"
#include "WorldPartition/HLOD/HLODStats.h"
#include "WorldPartition/HLOD/HLODUtils.h"
#include "WorldPartition/HLOD/IWorldPartitionHLODUtilities.h"
#include "WorldPartition/HLOD/IWorldPartitionHLODUtilitiesModule.h"
#include "WorldPartition/HLOD/HLODSourceActorsFromCell.h"
#endif

DEFINE_LOG_CATEGORY(LogHLODHash);

static int32 GWorldPartitionHLODForceDisableShadows = 0;
static FAutoConsoleVariableRef CVarWorldPartitionHLODForceDisableShadows(
	TEXT("wp.Runtime.HLOD.ForceDisableShadows"),
	GWorldPartitionHLODForceDisableShadows,
	TEXT("Force disable CastShadow flag on World Partition HLOD actors"),
	ECVF_Scalability);

#if WITH_EDITOR
static bool GWorldPartitionHLODDeferEditorCollisionForCompilingMeshes = false;
static FAutoConsoleVariableRef CVarWorldPartitionHLODDeferEditorCollisionForCompilingMeshes(
	TEXT("wp.Editor.HLOD.DeferEditorCollisionForCompilingMeshes"),
	GWorldPartitionHLODDeferEditorCollisionForCompilingMeshes,
	TEXT("When on, HLOD actors register without waiting for their static meshes to finish compiling, and editor collision is applied to those meshes once they finish.\n")
	TEXT("When off, setting up an HLOD actor's editor collision waits for its meshes to finish compiling."));

const FName AWorldPartitionHLOD::NAME_HLODHash_AssetTag(TEXT("HLODActor_HLODHash"));
FWorldPartitionHLODBuildEventDelegate AWorldPartitionHLOD::HLODBuildEventDelegate;
FWorldPartitionHLODActorEditorRegisteredDelegate AWorldPartitionHLOD::HLODActorEditorRegisteredDelegate;
FWorldPartitionHLODActorEditorUnregisteredDelegate AWorldPartitionHLOD::HLODActorEditorUnregisteredDelegate;
#endif

AWorldPartitionHLOD::AWorldPartitionHLOD(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bRequireWarmup(false)
{
	SetCanBeDamaged(false);
	SetActorEnableCollision(false);

	// Set HLOD actors to replicate by default, since the CDO's GetIsReplicated() is used to tell if a class type might replicate or not.
	// The real need for replication will be adjusted depending on the presence of owned components that
	// needs to be replicated.
	bReplicates = true;

	NetDormancy = DORM_Initial;
	SetNetUpdateFrequency(1.f);

#if WITH_EDITORONLY_DATA
	HLODBounds = FBox(EForceInit::ForceInit);
#endif

#if WITH_EDITOR
	if (!IsInAsyncLoadingThread())
	{
		FWorldDelegates::OnWorldCleanup.AddUObject(this, &AWorldPartitionHLOD::OnWorldCleanup);
	}
#endif
}

ULevel* AWorldPartitionHLOD::GetHLODLevel() const
{
	return GetLevel();
}

FString AWorldPartitionHLOD::GetHLODNameOrLabel() const
{
	return GetActorNameOrLabel();
}

const FGuid& AWorldPartitionHLOD::GetSourceCellGuid() const
{
	// When no source cell guid was set, try resolving it through its associated world partition runtime cell
	// This is necessary for any HLOD actor part of a level that is instanced multiple times (shared amongst multiple cells)
	if (!SourceCellGuid.IsValid())
	{
		const UWorldPartitionRuntimeCell* Cell = Cast<UWorldPartitionRuntimeCell>(GetLevel()->GetWorldPartitionRuntimeCell());
		if (Cell && Cell->GetIsHLOD())
		{
			const_cast<AWorldPartitionHLOD*>(this)->SourceCellGuid = Cell->GetSourceCellGuid();
		}
	}
	return SourceCellGuid;
}

bool AWorldPartitionHLOD::IsStandalone() const
{
	return StandaloneHLODGuid.IsValid();
}

const FGuid& AWorldPartitionHLOD::GetStandaloneHLODGuid() const
{
#if WITH_EDITOR
	if (IsStandalone())
	{
		return GetActorInstanceGuid();
	}
#endif
	return StandaloneHLODGuid;
}

bool AWorldPartitionHLOD::IsCustomHLOD() const
{
	return false;
}

const FGuid& AWorldPartitionHLOD::GetCustomHLODGuid() const
{
	static const FGuid InvalidGuid;
	return InvalidGuid;
}

void AWorldPartitionHLOD::SetVisibility(bool bInVisible)
{
	ForEachComponent<USceneComponent>(false, [bInVisible](USceneComponent* SceneComponent)
	{
		if (SceneComponent && (SceneComponent->GetVisibleFlag() != bInVisible))
		{
			SceneComponent->SetVisibility(bInVisible, false);
		}
	});
}

bool AWorldPartitionHLOD::IsVisible() const
{
	bool bIsVisible = false;
	ForEachComponent<USceneComponent>(false, [&bIsVisible](const USceneComponent* SceneComponent)
	{
		bIsVisible |= SceneComponent && SceneComponent->GetVisibleFlag();
	});
	return bIsVisible;
}

TSet<UObject*> AWorldPartitionHLOD::GetAssetsToWarmup() const
{
	TSet<UObject*> AssetsToWarmup;
	
	ForEachComponent<UStaticMeshComponent>(false, [&](UStaticMeshComponent* SMC)
	{
		// Assume ISM HLOD don't need warmup, as they are actually found in the source level
		if (SMC->IsA<UInstancedStaticMeshComponent>())
		{
			return;
		}

		for (int32 iMaterialIndex = 0; iMaterialIndex < SMC->GetNumMaterials(); ++iMaterialIndex)
		{
			if (UMaterialInterface* Material = SMC->GetMaterial(iMaterialIndex))
			{
				AssetsToWarmup.Add(Material);
			}
		}

		if (UStaticMesh* StaticMesh = SMC->GetStaticMesh())
		{
			AssetsToWarmup.Add(StaticMesh);
		}
	});

	return AssetsToWarmup;
}

void AWorldPartitionHLOD::BeginPlay()
{
	Super::BeginPlay();
	GetWorld()->GetSubsystem<UWorldPartitionHLODRuntimeSubsystem>()->RegisterHLODObject(this);
}

void AWorldPartitionHLOD::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	GetWorld()->GetSubsystem<UWorldPartitionHLODRuntimeSubsystem>()->UnregisterHLODObject(this);
	Super::EndPlay(EndPlayReason);
}

void AWorldPartitionHLOD::Serialize(FArchive& Ar)
{
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5SpecialProjectStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteReleaseBranchCustomObjectVersion::GUID);

	Super::Serialize(Ar);

#if WITH_EDITOR
	if (Ar.IsLoading())
	{
		if (Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) < FUE5MainStreamObjectVersion::WorldPartitionStreamingCellsNamingShortened)
		{
			SourceCell_DEPRECATED = SourceCell_DEPRECATED.ToString().Replace(TEXT("WPRT_"), TEXT(""), ESearchCase::CaseSensitive).Replace(TEXT("Cell_"), TEXT(""), ESearchCase::CaseSensitive);
		}

		if (Ar.CustomVer(FUE5SpecialProjectStreamObjectVersion::GUID) < FUE5SpecialProjectStreamObjectVersion::ConvertWorldPartitionHLODsCellsToName)
		{
			FString CellName;
			FString CellContext;
			const FString CellPath = FPackageName::GetShortName(SourceCell_DEPRECATED.ToSoftObjectPath().GetSubPathString());
			if (!CellPath.Split(TEXT("."), &CellContext, &CellName, ESearchCase::CaseSensitive, ESearchDir::FromEnd))
			{
				CellName = CellPath;
			}
			SourceCellName_DEPRECATED = *CellName;
		}

		if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::WorldPartitionHLODSourceActorsRefactor)
		{
			check(!SourceActors)
			UWorldPartitionHLODSourceActorsFromCell* SourceActorsFromCell = NewObject<UWorldPartitionHLODSourceActorsFromCell>(this);
			SourceActorsFromCell->SetActors(MoveTemp(HLODSubActors_DEPRECATED));
			SourceActorsFromCell->SetHLODLayer(SubActorsHLODLayer_DEPRECATED);
			SourceActors = SourceActorsFromCell;
		}
	}
#endif
}

bool AWorldPartitionHLOD::IsEditorOnly() const
{
	// Treat HLOD actors which were never built (or failed to build components for various reasons) as editor only.
	if (!IsTemplate() && GetRootComponent() == nullptr)
	{
		return true;
	}

	return Super::IsEditorOnly();
}

bool AWorldPartitionHLOD::NeedsLoadForServer() const
{
	// Only needed on server if this HLOD actor has anything to replicate to clients
	return GetIsReplicated();
}

void AWorldPartitionHLOD::PostLoad()
{
	Super::PostLoad();

#if WITH_EDITOR
	if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::WorldPartitionStreamingCellsNamingShortened)
	{
		if (!HLODSubActors_DEPRECATED.IsEmpty())
		{
			// As we may be dealing with an unsaved world created from a template map, get
			// the source package name of this HLOD actor and figure out the world name from there
			FName ExternalActorsPath = HLODSubActors_DEPRECATED[0].ContainerPackage;
			FString WorldName = FPackageName::GetShortName(ExternalActorsPath);

			// Strip "WorldName_" from the cell name
			FString CellName = SourceCellName_DEPRECATED.ToString();
			bool bRemoved = CellName.RemoveFromStart(WorldName + TEXT("_"), ESearchCase::CaseSensitive);
			if (bRemoved)
			{
				SourceCellName_DEPRECATED = *CellName;
			}
		}
	}

	if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::WorldPartitionHLODActorUseSourceCellGuid)
	{
		check(!SourceCellName_DEPRECATED.IsNone());
		check(!SourceCellGuid.IsValid());

		FString GridName;
		int64 CellGlobalCoord[3];
		uint32 DataLayerID;
		uint32 ContentBundleID;

		// Input format should be GridName_Lx_Xx_Yx_DLx[_CBx]
		TArray<FString> Tokens;
		if (SourceCellName_DEPRECATED.ToString().ParseIntoArray(Tokens, TEXT("_")) >= 4)
		{
			int32 CurrentIndex = 0;
			GridName = Tokens[CurrentIndex++];

			// Since GridName can contain underscores, we do our best to extract it
			while(Tokens.IsValidIndex(CurrentIndex))
			{
				if ((Tokens[CurrentIndex][0] == TEXT('L')) && (Tokens[CurrentIndex].Len() > 1))
				{
					if (FCString::IsNumeric(*Tokens[CurrentIndex] + 1))
					{
						break;
					}
				}

				GridName += TEXT("_");
				GridName += Tokens[CurrentIndex++];
			}

			GridName = GridName.ToLower();

			CellGlobalCoord[2] = Tokens.IsValidIndex(CurrentIndex) ? FCString::Strtoui64(*Tokens[CurrentIndex++] + 1, nullptr, 10) : 0;
			CellGlobalCoord[0] = Tokens.IsValidIndex(CurrentIndex) ? FCString::Strtoui64(*Tokens[CurrentIndex++] + 1, nullptr, 10) : 0;
			CellGlobalCoord[1] = Tokens.IsValidIndex(CurrentIndex) ? FCString::Strtoui64(*Tokens[CurrentIndex++] + 1, nullptr, 10) : 0;
			DataLayerID = Tokens.IsValidIndex(CurrentIndex) ? FCString::Strtoui64(*Tokens[CurrentIndex++] + 2, nullptr, 16) : 0;
			ContentBundleID = Tokens.IsValidIndex(CurrentIndex) ? FCString::Strtoui64(*Tokens[CurrentIndex++] + 2, nullptr, 16) : 0;
		}

		FArchiveMD5 ArMD5;
		ArMD5 << GridName << CellGlobalCoord[0] << CellGlobalCoord[1] << CellGlobalCoord[2] << DataLayerID << ContentBundleID;

		SourceCellGuid = ArMD5.GetGuidFromHash();
		check(SourceCellGuid.IsValid());
	}

	// CellGuid taking the cell size into account
	if (GetLinkerCustomVersion(FFortniteReleaseBranchCustomObjectVersion::GUID) < FFortniteReleaseBranchCustomObjectVersion::WorldPartitionRuntimeCellGuidWithCellSize)
	{
		if (SourceCellGuid.IsValid())
		{
			int32 CellSize = (int32)FMath::RoundToInt(HLODBounds.GetSize().X);

			FArchiveMD5 ArMD5;
			ArMD5 << SourceCellGuid << CellSize;

			SourceCellGuid = ArMD5.GetGuidFromHash();
			check(SourceCellGuid.IsValid());
		}
	}

	FWorldDelegates::OnWorldCleanup.AddUObject(this, &AWorldPartitionHLOD::OnWorldCleanup);
#endif
}

#if WITH_EDITOR
void AWorldPartitionHLOD::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	Super::PreSave(ObjectSaveContext);

	if (ObjectSaveContext.IsFromAutoSave())
	{
		return;
	}

	// Always disable collisions on HLODs
	SetActorEnableCollision(false);

	ForEachComponent<UPrimitiveComponent>(false, [this, &ObjectSaveContext](UPrimitiveComponent* PrimitiveComponent)
	{
		// Disable collision on HLOD components
		PrimitiveComponent->SetCollisionEnabled(ECollisionEnabled::NoCollision);

		// When cooking, get rid of collision data
		if (ObjectSaveContext.IsCooking())
		{
			if (UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(PrimitiveComponent))
			{
				if (UStaticMesh* StaticMesh = StaticMeshComponent->GetStaticMesh())
				{
					// If the HLOD process did create this static mesh
					if (StaticMesh->GetPackage() == GetPackage())
					{
						UE::Private::HLOD::RemoveCollisionData(StaticMesh);
					}
				}
			}
		}
	});

	if (ObjectSaveContext.IsCooking() && IsStandalone())
	{
		StandaloneHLODGuid = GetActorInstanceGuid();
	}
}
#endif

void AWorldPartitionHLOD::PostInitProperties()
{
	Super::PostInitProperties();

	if (HasAnyFlags(RF_ClassDefaultObject) && ExactCast<AWorldPartitionHLOD>(this))
	{
		CVarWorldPartitionHLODForceDisableShadows->OnChangedDelegate().RemoveAll(this);
		CVarWorldPartitionHLODForceDisableShadows->OnChangedDelegate().AddUObject(this, &AWorldPartitionHLOD::OnForceDisableShadowsCVarChanged);
	}
}

void AWorldPartitionHLOD::BeginDestroy()
{
	if (HasAnyFlags(RF_ClassDefaultObject) && ExactCast<AWorldPartitionHLOD>(this))
	{
		CVarWorldPartitionHLODForceDisableShadows->OnChangedDelegate().RemoveAll(this);
	}

	Super::BeginDestroy();
}

void AWorldPartitionHLOD::OnForceDisableShadowsCVarChanged(IConsoleVariable* CVar)
{
	const bool bShouldCastShadows = (CVar != nullptr) ? !CVar->GetBool() : true;

	for (const FWorldContext& WorldContext : GEngine->GetWorldContexts())
	{
		UWorld* World = WorldContext.World();
		if (!World || !World->IsGameWorld())
		{
			continue;
		}

		for (TActorIterator<AWorldPartitionHLOD> It(World); It; ++It)
		{
			AWorldPartitionHLOD * HLODActor = *It;
			if (IsValid(HLODActor))
			{
				HLODActor->ApplyCastShadowToComponents(bShouldCastShadows);
			}
		}
	}
}

void AWorldPartitionHLOD::ApplyCastShadowToComponents(bool bInShouldCastShadows)
{
	ForEachComponent<UPrimitiveComponent>(false, [bInShouldCastShadows](UPrimitiveComponent* PrimitiveComponent)
	{
		PrimitiveComponent->SetCastShadow(bInShouldCastShadows);
	});
}

// Editor collision for HLOD meshes that are still compiling is applied when they finish, instead of blocking registration.
#if WITH_EDITOR
namespace UE::WorldPartitionHLOD::Private
{
	/** Editor-only collision state applied to HLOD primitive components. */
	enum class EEditorCollision : uint8
	{
		Disabled,
		Enabled,
	};

	/**
	 * Sets PrimitiveComponent to query-only collision blocking only Visibility and Camera when Enabled, or to no collision when Disabled.
	 * Enabling a static mesh component whose mesh has no collision disables it instead. Waits for a compiling static mesh to finish.
	 */
	static void SetComponentEditorCollision(TNotNull<UPrimitiveComponent*> PrimitiveComponent, EEditorCollision Collision)
	{
		bool bEnableForComponent = Collision == EEditorCollision::Enabled;
		if (bEnableForComponent)
		{
			if (const UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(PrimitiveComponent))
			{
				const UStaticMesh* StaticMesh = StaticMeshComponent->GetStaticMesh();
				int32 SectionWithCollisionCount = 0;
				int32 CollisionPrimitiveCount = 0;
				if (StaticMesh != nullptr)
				{
					SectionWithCollisionCount = StaticMesh->GetNumSectionsWithCollision();
					if (const UBodySetup* BodySetup = StaticMesh->GetBodySetup())
					{
						CollisionPrimitiveCount = BodySetup->AggGeom.GetElementCount();
					}
				}
				bEnableForComponent = SectionWithCollisionCount != 0 || CollisionPrimitiveCount != 0;
			}
		}

		ECollisionEnabled::Type CollisionEnabled = ECollisionEnabled::NoCollision;
		ECollisionResponse EditorChannelResponse = ECR_Ignore;
		if (bEnableForComponent)
		{
			CollisionEnabled = ECollisionEnabled::QueryOnly;
			EditorChannelResponse = ECR_Block;
		}

		// Responses first: enabling collision on a registered instanced component copies responses into its instance bodies only then.
		PrimitiveComponent->SetCollisionResponseToAllChannels(ECollisionResponse::ECR_Ignore);
		PrimitiveComponent->SetCollisionResponseToChannel(ECC_Visibility, EditorChannelResponse);
		PrimitiveComponent->SetCollisionResponseToChannel(ECC_Camera, EditorChannelResponse);
		PrimitiveComponent->SetCollisionEnabled(CollisionEnabled);
	}

	/** Enables editor collision on HLOD static mesh components once their compiling meshes finish. */
	class FDeferredEditorCollision
	{
	public:
		/** Returns the process-wide deferred editor collision tracker. */
		static FDeferredEditorCollision& Get()
		{
			static FDeferredEditorCollision Instance;
			return Instance;
		}

		/** Enables StaticMeshComponent's editor collision once its static mesh finishes compiling, if its actor still has collision enabled then. */
		void Add(TNotNull<UStaticMeshComponent*> StaticMeshComponent)
		{
			UStaticMesh* StaticMesh = StaticMeshComponent->GetStaticMesh();
			TArray<TWeakObjectPtr<UStaticMeshComponent>>& MeshComponents = PendingComponentsByMesh.FindOrAdd(StaticMesh);
			MeshComponents.Add(StaticMeshComponent);

			if (!PostCompileHandle.IsValid())
			{
				FAssetCompilingManager& AssetCompilingManager = FAssetCompilingManager::Get();
				FAssetPostCompileEvent& PostCompileEvent = AssetCompilingManager.OnAssetPostCompileEvent();
				PostCompileHandle = PostCompileEvent.AddRaw(this, &FDeferredEditorCollision::HandleAssetPostCompile);
				EnginePreExitHandle = FCoreDelegates::OnEnginePreExit.AddRaw(this, &FDeferredEditorCollision::Reset);
			}
		}

	private:
		/** Enables editor collision on the components of each compiled static mesh, and on all pending components once no static mesh is left compiling. */
		void HandleAssetPostCompile(const TArray<FAssetCompileData>& CompiledAssets)
		{
			if (IsEngineExitRequested() || GExitPurge)
			{
				Reset();
			}
			else if (CompiledAssets.IsEmpty())
			{
				// Sent when no asset is left compiling. Canceled mesh compilations send no event, so their components are dropped here.
				FStaticMeshCompilingManager& StaticMeshCompilingManager = FStaticMeshCompilingManager::Get();
				const int32 RemainingMeshCount = StaticMeshCompilingManager.GetNumRemainingMeshes();
				if (RemainingMeshCount == 0)
				{
					TMap<TWeakObjectPtr<UStaticMesh>, TArray<TWeakObjectPtr<UStaticMeshComponent>>> AllPendingComponents = MoveTemp(PendingComponentsByMesh);
					for (const TPair<TWeakObjectPtr<UStaticMesh>, TArray<TWeakObjectPtr<UStaticMeshComponent>>>& MeshEntry : AllPendingComponents)
					{
						EnableEditorCollision(MeshEntry.Value);
					}
				}
			}
			else
			{
				for (const FAssetCompileData& CompiledAsset : CompiledAssets)
				{
					UStaticMesh* StaticMesh = Cast<UStaticMesh>(CompiledAsset.Asset.Get());
					TArray<TWeakObjectPtr<UStaticMeshComponent>> MeshComponents;
					if (StaticMesh != nullptr && PendingComponentsByMesh.RemoveAndCopyValue(StaticMesh, MeshComponents))
					{
						EnableEditorCollision(MeshComponents);
					}
				}
			}

			if (PendingComponentsByMesh.IsEmpty())
			{
				Unbind();
			}
		}

		/** Enables editor collision on each live component whose actor still has collision enabled; re-adds a component whose mesh is compiling again. */
		void EnableEditorCollision(TConstArrayView<TWeakObjectPtr<UStaticMeshComponent>> WeakComponents)
		{
			for (const TWeakObjectPtr<UStaticMeshComponent>& WeakComponent : WeakComponents)
			{
				UStaticMeshComponent* StaticMeshComponent = WeakComponent.Get();
				const AActor* Owner = nullptr;
				if (StaticMeshComponent != nullptr)
				{
					Owner = StaticMeshComponent->GetOwner();
				}

				// A save or a game world disables the actor's collision while its mesh compiles.
				const bool bOwnerHasCollision = Owner != nullptr && Owner->GetActorEnableCollision();
				if (bOwnerHasCollision)
				{
					if (StaticMeshComponent->IsCompiling())
					{
						// Its mesh was swapped for one that is still compiling.
						Add(StaticMeshComponent);
					}
					else
					{
						EnableCompiledEditorCollision(StaticMeshComponent);
					}
				}
			}
		}

		/** Enables editor collision on StaticMeshComponent, whose mesh finished compiling, including on instance bodies it already has. */
		static void EnableCompiledEditorCollision(TNotNull<UStaticMeshComponent*> StaticMeshComponent)
		{
			// The mesh's post-compile recreates physics state before the post-compile event, and instance bodies keep the settings copied then.
			const bool bHadPhysicsState = StaticMeshComponent->IsPhysicsStateCreated();
			SetComponentEditorCollision(StaticMeshComponent, EEditorCollision::Enabled);

			const bool bIsInstanced = StaticMeshComponent->IsA<UInstancedStaticMeshComponent>();
			if (bIsInstanced && bHadPhysicsState)
			{
				StaticMeshComponent->RecreatePhysicsState();
			}
		}

		/** Drops all pending components and unbinds from the engine events. */
		void Reset()
		{
			PendingComponentsByMesh.Reset();
			Unbind();
		}

		/** Unbinds from the asset post-compile and engine pre-exit events. */
		void Unbind()
		{
			if (PostCompileHandle.IsValid())
			{
				FAssetCompilingManager& AssetCompilingManager = FAssetCompilingManager::Get();
				FAssetPostCompileEvent& PostCompileEvent = AssetCompilingManager.OnAssetPostCompileEvent();
				PostCompileEvent.Remove(PostCompileHandle);
				PostCompileHandle.Reset();
			}

			if (EnginePreExitHandle.IsValid())
			{
				FCoreDelegates::OnEnginePreExit.Remove(EnginePreExitHandle);
				EnginePreExitHandle.Reset();
			}
		}

		// HLOD static mesh components waiting for a mesh to finish compiling, keyed by that mesh. Weak, since either can be destroyed first.
		TMap<TWeakObjectPtr<UStaticMesh>, TArray<TWeakObjectPtr<UStaticMeshComponent>>> PendingComponentsByMesh;

		// Subscription to the asset post-compile event; only bound while PendingComponentsByMesh is not empty.
		FDelegateHandle PostCompileHandle;

		// Subscription to engine pre-exit, which unbinds this tracker before the engine's compiling managers shut down. Bound with PostCompileHandle.
		FDelegateHandle EnginePreExitHandle;
	};
}
#endif

void AWorldPartitionHLOD::PreRegisterAllComponents()
{
	Super::PreRegisterAllComponents();

	if (GWorldPartitionHLODForceDisableShadows && GetWorld() && GetWorld()->IsGameWorld())
	{
		ApplyCastShadowToComponents(false);
	}

#if WITH_EDITOR
	// In editor, turn on collision on HLODs in order to enable some useful editor features on HLODs (Actor placement, Play from here, Go Here, etc)
	// In PIE, collisions should be disabled
	if (GetWorld() && !IsRunningCommandlet() && !FApp::IsUnattended())
	{
		bool bShouldEnableCollision = !GetWorld()->IsGameWorld();
		if (GetActorEnableCollision() != bShouldEnableCollision)
		{
			using namespace UE::WorldPartitionHLOD::Private;

			SetActorEnableCollision(bShouldEnableCollision);
			EEditorCollision Collision = EEditorCollision::Disabled;
			if (bShouldEnableCollision)
			{
				Collision = EEditorCollision::Enabled;
			}
			ForEachComponent<UPrimitiveComponent>(false, [Collision](UPrimitiveComponent* PrimitiveComponent) -> void
			{
				UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(PrimitiveComponent);

				// Reading a compiling mesh's collision waits for its build to finish.
				const bool bShouldDeferCollision = GWorldPartitionHLODDeferEditorCollisionForCompilingMeshes && Collision == EEditorCollision::Enabled && StaticMeshComponent != nullptr && StaticMeshComponent->IsCompiling();
				if (bShouldDeferCollision)
				{
					FDeferredEditorCollision& DeferredEditorCollision = FDeferredEditorCollision::Get();
					DeferredEditorCollision.Add(StaticMeshComponent);
				}
				else
				{
					SetComponentEditorCollision(PrimitiveComponent, Collision);
				}
			});
		}
	}	
#endif

	// If world is instanced, we need to recompute our bounds since they are in the instanced-world space
	if (UWorldPartition* WorldPartition = FWorldPartitionHelpers::GetWorldPartition(this))
	{
		const bool bIsInstancedLevel = WorldPartition->GetTypedOuter<ULevel>()->IsInstancedLevel();
		if (bIsInstancedLevel)
		{
			ForEachComponent<USceneComponent>(false, [](USceneComponent* SceneComponent)
			{
				// Clear bComputedBoundsOnceForGame so that the bounds are recomputed once
				SceneComponent->bComputedBoundsOnceForGame = false;
			});
		}
	}
}

void AWorldPartitionHLOD::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
#if WITH_EDITOR
	if (UWorld* World = GetWorld())
	{
		if (World->IsEditorWorld())
		{
			HLODActorEditorRegisteredDelegate.Broadcast(this);
		}
	}
#endif
}

void AWorldPartitionHLOD::PostUnregisterAllComponents()
{
#if WITH_EDITOR
	if (UWorld* World = GetWorld())
	{
		if (World->IsEditorWorld())
		{
			HLODActorEditorUnregisteredDelegate.Broadcast(this);
		}
	}
#endif
	Super::PostUnregisterAllComponents();
}

#if WITH_EDITOR
void AWorldPartitionHLOD::RerunConstructionScripts()
{}

void AWorldPartitionHLOD::OnWorldCleanup(UWorld* InWorld, bool bSessionEnded, bool bCleanupResources)
{
	// Close all asset editors associated with this HLOD actor
	const UWorld* World = GetWorld();
	if (World == InWorld)
	{
		if (!World->IsGameWorld())
		{
			UPackage* HLODResourcesPackage = GetHLODResourcesPackage();

			// Find all assets being edited
			UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			TArray<UObject*> AllAssets = AssetEditorSubsystem->GetAllEditedAssets();

			for (UObject* Asset : AllAssets)
			{
				if (Asset->GetPackage() == HLODResourcesPackage)
				{
					AssetEditorSubsystem->CloseAllEditorsForAsset(Asset);
				}
			}
		}
	}
}

TUniquePtr<FWorldPartitionActorDesc> AWorldPartitionHLOD::CreateClassActorDesc() const
{
	return TUniquePtr<FWorldPartitionActorDesc>(new FHLODActorDesc());
}

void AWorldPartitionHLOD::SetHLODComponents(const TArray<UActorComponent*>& InHLODComponents)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(AWorldPartitionHLOD::SetHLODComponents);

	Modify();

	TArray<UActorComponent*> ComponentsToRemove = GetInstanceComponents();
	for (UActorComponent* ComponentToRemove : ComponentsToRemove)
	{
		if (ComponentToRemove)
		{
			ComponentToRemove->DestroyComponent();
		}
	}

	// We'll turn on replication for this actor only if it contains a replicated component
	check(!IsActorInitialized());
	bReplicates = false;

	for(UActorComponent* Component : InHLODComponents)
	{
		Component->Rename(nullptr, this);
		AddInstanceComponent(Component);

		const bool ComponentReplicates = Component->GetIsReplicated();
		bReplicates |= ComponentReplicates;

		// Avoid using a dummy scene root component (for efficiency), choose one component as the root
		if (USceneComponent* SceneComponent = Cast<USceneComponent>(Component))
		{
			// If we have one, prefer a replicated component as our root.
			// This is required, otherwise the actor won't even be considered for replication
			if (!RootComponent || (!RootComponent->GetIsReplicated() && ComponentReplicates))
			{
				RootComponent = SceneComponent;
			}
		}
	
		Component->RegisterComponent();
	}

	// Attach all scene components to our root.
	const bool bIncludeFromChildActors = false;
	ForEachComponent<USceneComponent>(bIncludeFromChildActors, [&](USceneComponent* Component)
	{
		// Skip the root component
		if (Component != GetRootComponent())
		{
			// Keep world transform intact while attaching to root component
			Component->AttachToComponent(GetRootComponent(), FAttachmentTransformRules::KeepWorldTransform);
		}
	});
}

void AWorldPartitionHLOD::SetSourceActors(UWorldPartitionHLODSourceActors* InHLODSourceActors)
{
	SourceActors = InHLODSourceActors;
	InputStats.BuildersReferencedAssets.Reset();
}

const UWorldPartitionHLODSourceActors* AWorldPartitionHLOD::GetSourceActors() const
{
	return SourceActors;
}

UWorldPartitionHLODSourceActors* AWorldPartitionHLOD::GetSourceActors()
{
	return SourceActors;
}

void AWorldPartitionHLOD::SetInputStats(const FHLODBuildInputStats& InInputStats)
{
	InputStats = InInputStats;
}

const FHLODBuildInputStats& AWorldPartitionHLOD::GetInputStats() const
{
	return InputStats;
}

void AWorldPartitionHLOD::SetSourceCellGuid(const FGuid& InSourceCellGuid)
{
	SourceCellGuid = InSourceCellGuid;
}

void AWorldPartitionHLOD::SetIsStandalone(bool bInIsStandalone)
{
	StandaloneHLODGuid = bInIsStandalone ? GetActorGuid() : FGuid();
}

const FBox& AWorldPartitionHLOD::GetHLODBounds() const
{
	return HLODBounds;
}

void AWorldPartitionHLOD::SetHLODBounds(const FBox& InBounds)
{
	HLODBounds = InBounds;
}

UPackage* AWorldPartitionHLOD::GetHLODResourcesPackage() const
{
	if (!HLODResourcesPackagePath.IsNone())
	{
		// If HLODResourcesPackagePath is set, HLOD resources are in that package
		return FindPackage(nullptr, *HLODResourcesPackagePath.ToString());
	}
	// If HLODResourcesPackagePath is not set, HLOD resources are in the actor's package
	return GetPackage();
}

void AWorldPartitionHLOD::GetStreamingBounds(FBox& OutRuntimeBounds, FBox& OutEditorBounds) const
{
	OutRuntimeBounds = OutEditorBounds = HLODBounds;
}

int64 AWorldPartitionHLOD::GetStat(FName InStatName) const
{
	if (InStatName == FWorldPartitionHLODStats::MemoryDiskSizeBytes)
	{
		const FString PackageFileName = GetPackage()->GetLoadedPath().GetLocalFullPath();
		return IFileManager::Get().FileSize(*PackageFileName);
	}
	return HLODStats.FindRef(InStatName);
}

bool AWorldPartitionHLOD::BuildHLOD(bool bForceBuild)
{
	bool bBuiltHLOD = false;

	GetHLODBuildEventDelegate().Broadcast({ FWorldPartitionHLODBuildEvent::EEventType::BeginBuild, this });

	IWorldPartitionHLODUtilitiesModule* WPHLODUtilitiesModule = FModuleManager::Get().LoadModulePtr<IWorldPartitionHLODUtilitiesModule>("WorldPartitionHLODUtilities");
	if (IWorldPartitionHLODUtilities* WPHLODUtilities = WPHLODUtilitiesModule != nullptr ? WPHLODUtilitiesModule->GetUtilities() : nullptr)
	{
		FHLODBuildParams BuildParams;
		BuildParams.HLODActor = this;
		BuildParams.bForceBuild = bForceBuild;
		bBuiltHLOD = WPHLODUtilities->BuildHLOD(BuildParams);
	}

	// When generating WorldPartition HLODs, we have the renderer initialized.
	// Take advantage of this and generate texture streaming built data (local to the actor).
	// This built data will be used by the cooking (it will convert it to level texture streaming built data).
	// Use same quality level and feature level as FEditorBuildUtils::EditorBuildTextureStreaming
	BuildActorTextureStreamingData(this, EMaterialQualityLevel::High, GMaxRHIFeatureLevel);

	GetHLODBuildEventDelegate().Broadcast({ FWorldPartitionHLODBuildEvent::EEventType::EndBuild, this });

	return bBuiltHLOD;
}

namespace UE::WorldPartitionHLOD::Private
{
	// What both a build and its dirty test need to load the source actors
	static bool CanLoadSourceActors(const AWorldPartitionHLOD& InHLODActor, FText& OutReason)
	{
		if (InHLODActor.IsTemplate())
		{
			OutReason = FText::Format(NSLOCTEXT("WorldPartitionHLOD", "BuildHLODTemplate", "HLOD actor '{0}' is a template, not an actor of a world."), FText::FromString(InHLODActor.GetActorNameOrLabel()));
			return false;
		}

		if (!InHLODActor.GetWorld())
		{
			OutReason = FText::Format(NSLOCTEXT("WorldPartitionHLOD", "BuildHLODWithoutWorld", "HLOD actor '{0}' isn't in a world."), FText::FromString(InHLODActor.GetActorNameOrLabel()));
			return false;
		}

		if (!InHLODActor.GetSourceActors())
		{
			OutReason = FText::Format(NSLOCTEXT("WorldPartitionHLOD", "BuildHLODWithoutSourceActors", "HLOD actor '{0}' has no source actors to build from."), FText::FromString(InHLODActor.GetActorNameOrLabel()));
			return false;
		}

		return true;
	}
}

bool AWorldPartitionHLOD::CanBuildHLOD(FText& OutReason) const
{
	if (!UE::WorldPartitionHLOD::Private::CanLoadSourceActors(*this, OutReason))
	{
		return false;
	}

	// A Play In Editor world holds duplicates of the editor world's HLOD actors
	if (GetWorld()->WorldType != EWorldType::Editor)
	{
		OutReason = FText::Format(NSLOCTEXT("WorldPartitionHLOD", "BuildHLODNotEditorWorld", "HLOD actor '{0}' isn't in an editor world; only an editor world's HLOD actors can be built."), FText::FromString(GetActorNameOrLabel()));
		return false;
	}

	return true;
}

bool AWorldPartitionHLOD::ShouldBuildHLOD() const
{
	// Unlike a build, the dirty test also runs outside editor worlds, for example on a level HLOD whose LOD level was loaded as an inactive asset
	FText Reason;
	if (!UE::WorldPartitionHLOD::Private::CanLoadSourceActors(*this, Reason))
	{
		FWorldPartitionHelpers::ReportScriptError(Reason);
		return false;
	}

	bool bDirty = false;

	IWorldPartitionHLODUtilitiesModule* WPHLODUtilitiesModule = FModuleManager::Get().LoadModulePtr<IWorldPartitionHLODUtilitiesModule>("WorldPartitionHLODUtilities");
	if (IWorldPartitionHLODUtilities* WPHLODUtilities = WPHLODUtilitiesModule != nullptr ? WPHLODUtilitiesModule->GetUtilities() : nullptr)
	{
		FHLODBuildParams BuildParams;
		BuildParams.HLODActor = const_cast<AWorldPartitionHLOD*>(this);
		BuildParams.bForceBuild = false;
		BuildParams.bTestOnly = true;
		bDirty = WPHLODUtilities->BuildHLOD(BuildParams);
	}

	return bDirty;
}

FWorldPartitionHLODBuildEventDelegate& AWorldPartitionHLOD::GetHLODBuildEventDelegate()
{
	return HLODBuildEventDelegate;
}

FWorldPartitionHLODActorEditorRegisteredDelegate& AWorldPartitionHLOD::GetHLODActorEditorRegisteredDelegate()
{
	return HLODActorEditorRegisteredDelegate;
}

FWorldPartitionHLODActorEditorUnregisteredDelegate& AWorldPartitionHLOD::GetHLODActorEditorUnregisteredDelegate()
{
	return HLODActorEditorUnregisteredDelegate;
}

const TCHAR* HLOD_REPORT_BEGIN = TEXT("### HLOD_REPORT_BEGIN ###");
const TCHAR* HLODLastBuildInfoSectionHeader = TEXT("### Last Build Info ###");
const TCHAR* HLODActorDetailsSectionHeader = TEXT("### HLOD Actor Details ###");
const TCHAR* HLODBuildDetailsSectionHeader = TEXT("### HLOD Build Details ###");
const TCHAR* HLOD_REPORT_END = TEXT("### HLOD_REPORT_END ###");

FString AWorldPartitionHLOD::GenerateHLODBuildReportHeaderString() const
{
	TStringBuilder<1024> BuildReportHeader;

	// add constant metadata
	FString BuildVersion = FApp::GetBuildVersion();
	FString EngineVersion = FEngineVersion::Current().ToString();
	FString ExecutingJobURL = FApp::GetExecutingJobURL();
	FString Platform = ANSI_TO_TCHAR(FPlatformProperties::IniPlatformName());
	FString BuildConfiguration = LexToString(FApp::GetBuildConfiguration());
	FString CommandLine = FCommandLine::Get();
	CommandLine.TrimStartAndEndInline();
	CommandLine.ReplaceInline(TEXT("\n"), TEXT(""));
	CommandLine.ReplaceInline(TEXT("\r"), TEXT(""));
	FString EngineMode = FGenericPlatformMisc::GetEngineMode();
	FString GraphicsRHI = !FApp::GetGraphicsRHI().IsEmpty() ? FApp::GetGraphicsRHI() : TEXT("NullRHI");
	FString DateTimeUTC = FDateTime::UtcNow().ToString(TEXT("%Y-%m-%d %H:%M:%S"));

	BuildReportHeader << HLODLastBuildInfoSectionHeader << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * BuildVersion:       ") << BuildVersion       << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * EngineVersion:      ") << EngineVersion      << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * ExecutingJobURL:    ") << ExecutingJobURL    << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * Platform:           ") << Platform           << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * BuildConfiguration: ") << BuildConfiguration << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * CommandLine:        ") << CommandLine        << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * EngineMode:         ") << EngineMode         << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * GraphicsRHI:        ") << GraphicsRHI        << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * DateTimeUTC:        ") << DateTimeUTC        << LINE_TERMINATOR;
	BuildReportHeader << LINE_TERMINATOR;
	// Actor Details
	FString ActorDesc = CreateActorDesc()->ToString(FWorldPartitionActorDesc::EToStringMode::ForDiff).TrimEnd();

	BuildReportHeader << HLODActorDetailsSectionHeader << LINE_TERMINATOR;
	BuildReportHeader << TEXT(" * HLOD Actor Descriptor:   ") << LINE_TERMINATOR << TEXT("\t") << ActorDesc << LINE_TERMINATOR; // Will log on multiple lines
	BuildReportHeader << TEXT(" * HLOD Actor IsStandalone: ") << (IsStandalone() ? TEXT("1") : TEXT("0")) << LINE_TERMINATOR;

	return FString(BuildReportHeader);
}

void AWorldPartitionHLOD::UpdateHLODBuildReportHeader()
{
	// The HLOD report is formatted as such:
	//
	// ### HLOD_REPORT_BEGIN ###
	// ### Last Build Info ###
	// * Info1:
	// * Info2:
	// * Info3:
	// * ...
	// 
	// ### HLOD Actor Details ###
	// * Detail1:
	// * Detail2:
	// 
	// ### HLOD Build Details ###
	// >> HLODBuildReportContent <<
	// ### HLOD_REPORT_END ###

	// Extract existing content section
	FString BuildReportContent;
	int32 Pos = HLODBuildReport.Find(HLODBuildDetailsSectionHeader);
	if (Pos != INDEX_NONE)
	{
		HLODBuildReport.RightChopInline(Pos, EAllowShrinking::No);
		BuildReportContent = MoveTemp(HLODBuildReport);
	}
	else
	{
		// No report content was ever written, so create an empty one
		BuildReportContent = LINE_TERMINATOR;
		BuildReportContent += HLODBuildDetailsSectionHeader;
		BuildReportContent += LINE_TERMINATOR;
		BuildReportContent += HLOD_REPORT_END;
		BuildReportContent += LINE_TERMINATOR;
	}

	HLODBuildReport.Reset();

	HLODBuildReport += LINE_TERMINATOR;
	HLODBuildReport += HLOD_REPORT_BEGIN;
	HLODBuildReport += LINE_TERMINATOR;
	HLODBuildReport += GenerateHLODBuildReportHeaderString();
	HLODBuildReport += LINE_TERMINATOR;
	HLODBuildReport += BuildReportContent;
}

void AWorldPartitionHLOD::UpdateHLODBuildReportContent()
{
	HLODBuildReport.Reset();

	HLODBuildReport += LINE_TERMINATOR;
	HLODBuildReport += HLOD_REPORT_BEGIN;
	HLODBuildReport += LINE_TERMINATOR;
	HLODBuildReport += GenerateHLODBuildReportHeaderString();
	HLODBuildReport += LINE_TERMINATOR;
	HLODBuildReport += HLODBuildDetailsSectionHeader;
	HLODBuildReport += LINE_TERMINATOR;

	for (const TObjectPtr<UHLODRebuildPolicyData>& HLODRebuildPolicyData : HLODRebuildPolicyDataSet)
	{
		FString HLODPolicyDataString = HLODRebuildPolicyData->ToString();
		if (!HLODPolicyDataString.IsEmpty())
		{
			HLODBuildReport += HLODPolicyDataString.TrimEnd();
			HLODBuildReport += LINE_TERMINATOR;
		}
	}

	HLODBuildReport += HLOD_REPORT_END;
	HLODBuildReport += LINE_TERMINATOR;
}

TArray<UObject*> AWorldPartitionHLOD::ExportHLODAssets(const FExportHLODAssetsParams& ExportHLODAssetsParams, FString& OutErrorMessage) const
{
	TArray<UObject*> ExportedAssets;
	OutErrorMessage = TEXT("");
		
	auto ShouldExportAsset = [ResourcesPackage = GetHLODResourcesPackage()](const UObject* InAsset)
	{
		// Skip null entries and assets that are not in the HLOD package (no need for export)
		return InAsset && InAsset->IsInPackage(ResourcesPackage);
	};

	// Unbuilt HLODs will have no static mesh components, we can ignore them
	UStaticMeshComponent* MeshComp = FindComponentByClass<UStaticMeshComponent>();
	if (!MeshComp)
	{
		return ExportedAssets;
	}

	UStaticMesh* StaticMesh = MeshComp->GetStaticMesh();
	if (!ShouldExportAsset(StaticMesh))
	{
		return ExportedAssets;
	}

	FString ExportRootPath = ExportHLODAssetsParams.ExportRootPath.Path;
	FPaths::NormalizeDirectoryName(ExportRootPath);

	if (ExportRootPath.IsEmpty() || !FPackageName::IsValidLongPackageName(ExportRootPath))
	{
		OutErrorMessage = FString::Printf(TEXT("Invalid export path: %s"), *ExportRootPath);
		return ExportedAssets;
	}	

	UEditorAssetSubsystem* EditorAssetSubsystem = GEditor->GetEditorSubsystem<UEditorAssetSubsystem>();

	FString MeshPackagePath = ExportRootPath / GetActorLabel();
	FString MeshAssetName = FPackageName::GetLongPackageAssetName(MeshPackagePath);
	FString AssetsRootPath = FPackageName::GetLongPackagePath(MeshPackagePath);

	if (EditorAssetSubsystem->DoesAssetExist(MeshPackagePath))
	{
		OutErrorMessage = FString::Printf(TEXT("Mesh asset already exists at %s"), *MeshPackagePath);
		return ExportedAssets;
	}


	for (int32 MatIndex = 0; MatIndex < StaticMesh->GetStaticMaterials().Num(); ++MatIndex)
	{
		UMaterialInterface* Mat = MeshComp->GetMaterial(MatIndex);

		// Skip null entries and materials that are not in the HLOD package (no need for export)
		if (!ShouldExportAsset(Mat))
		{
			continue;
		}

		FString MatPath = AssetsRootPath / Mat->GetName();
		if (EditorAssetSubsystem->DoesAssetExist(MatPath))
		{
			OutErrorMessage = FString::Printf(TEXT("Material asset already exists at %s"), *MatPath);
			return ExportedAssets;
		}

		TArray<UTexture*> UsedTextures;
		Mat->GetUsedTextures(UsedTextures);
		for (UTexture* Tex : UsedTextures)
		{
			// Skip null entries and textures that are not in the HLOD package (no need for export)
			if (!ShouldExportAsset(Tex))
			{
				continue;
			}

			FString TexPath = AssetsRootPath / Tex->GetName();
			if (EditorAssetSubsystem->DoesAssetExist(TexPath))
			{
				OutErrorMessage = FString::Printf(TEXT("Texture asset already exists at %s"), *TexPath);
				return ExportedAssets;
			}
		}
	}

	if (ExportHLODAssetsParams.bTestExportOnly)
	{
		OutErrorMessage = TEXT("");
		return ExportedAssets;
	}

	// Duplicate mesh
	UPackage* MeshPackage = CreatePackage(*MeshPackagePath);
	UStaticMesh* NewMesh = DuplicateObject<UStaticMesh>(StaticMesh, MeshPackage, *MeshAssetName);
	if (!NewMesh)
	{
		OutErrorMessage = TEXT("Failed to duplicate static mesh.");
		return ExportedAssets;
	}

	// Offset calculation	
	if (ExportHLODAssetsParams.MeshOrigin == EExportHLODMeshOrigin::Actor)
	{
		FVector Offset = -GetActorLocation();

		// Offset vertex positions
		if (NewMesh->IsMeshDescriptionValid(0))
		{
			FMeshDescription* MeshDesc = NewMesh->GetMeshDescription(0);
			if (MeshDesc)
			{
				TVertexAttributesRef<FVector3f> VertexPositions = MeshDesc->GetVertexPositions();
				for (const FVertexID VertexID : MeshDesc->Vertices().GetElementIDs())
				{
					VertexPositions[VertexID] += (FVector3f)Offset;
				}
				NewMesh->CommitMeshDescription(0);
			}
		}

		// Offset sockets
		for (UStaticMeshSocket* Socket : NewMesh->Sockets)
		{
			if (Socket)
			{
				Socket->RelativeLocation += Offset;
			}
		}

		// Offset collision data
		if (NewMesh->GetBodySetup())
		{
			UBodySetup* Body = NewMesh->GetBodySetup();

			for (FKConvexElem& Convex : Body->AggGeom.ConvexElems)
			{
				for (FVector& V : Convex.VertexData)
				{
					V += Offset;
				}
				Convex.UpdateElemBox();
			}
			for (FKBoxElem& Elem : Body->AggGeom.BoxElems)
			{
				Elem.Center += Offset;
			}

			for (FKSphereElem& Elem : Body->AggGeom.SphereElems)
			{
				Elem.Center += Offset;
			}

			for (FKSphylElem& Elem : Body->AggGeom.SphylElems)
			{
				Elem.Center += Offset;
			}

			Body->InvalidatePhysicsData();
			Body->CreatePhysicsMeshes();
		}
	}

	// Helper to finalize asset export
	auto OnAssetExported = [&ExportedAssets](UObject* InAsset)
	{
		InAsset->SetFlags(RF_Public | RF_Standalone);
		FAssetRegistryModule::AssetCreated(InAsset);
		InAsset->MarkPackageDirty();
		InAsset->PostEditChange();
		ExportedAssets.Add(InAsset);
	};

	// Duplicate materials and textures
	TMap<UMaterialInterface*, UMaterialInterface*> DuplicatedMaterials;
	TMap<UTexture*, UTexture*> DuplicatedTextures;
	for (int32 MatIndex = 0; MatIndex < StaticMesh->GetStaticMaterials().Num(); ++MatIndex)
	{
		UMaterialInterface* Mat = MeshComp->GetMaterial(MatIndex);

		// Skip null entries and materials that are not in the HLOD package (no need for export)
		if (!ShouldExportAsset(Mat))
		{
			continue;
		}

		// Skip materials that were already exported
		if (DuplicatedMaterials.Contains(Mat))
		{
			continue;
		}

		FString MatPath = AssetsRootPath / Mat->GetName();
		UPackage* MatPackage = CreatePackage(*MatPath);
		UMaterialInterface* NewMat = DuplicateObject<UMaterialInterface>(Mat, MatPackage, *Mat->GetName());

		if (NewMat)
		{
			DuplicatedMaterials.Emplace(Mat, NewMat);

			TArray<UTexture*> UsedTextures;
			NewMat->GetUsedTextures(UsedTextures);

			for (UTexture* Tex : UsedTextures)
			{
				// Skip null entries and textures that are not in the HLOD package (no need for export)
				if (!ShouldExportAsset(Tex))
				{
					continue;
				}

				// Skip textures that were already exported
				if (DuplicatedTextures.Contains(Tex))
				{
					continue;
				}

				FString TexPath = AssetsRootPath / Tex->GetName();
				UPackage* TexPackage = CreatePackage(*TexPath);
				UTexture* NewTex = DuplicateObject<UTexture>(Tex, TexPackage, *Tex->GetName());
				if (NewTex)
				{
					DuplicatedTextures.Emplace(Tex, NewTex);
					OnAssetExported(NewTex);
				}
			}

			// Replace all the original textures by their duplicate in the new material
			FArchiveReplaceObjectRef<UTexture> MeshReplacer(NewMat, DuplicatedTextures);

			OnAssetExported(NewMat);
		}
	}

	// Replace all the original materials by their duplicate in the new mesh
	FArchiveReplaceObjectRef<UMaterialInterface> MeshReplacer(NewMesh, DuplicatedMaterials);

	OnAssetExported(NewMesh);

	OutErrorMessage = TEXT("");

	return ExportedAssets;
}

const FHLODRebuildPolicyDataSet& AWorldPartitionHLOD::GetHLODRebuildPolicyDataSet() const
{
	return HLODRebuildPolicyDataSet;
}

void AWorldPartitionHLOD::SetHLODRebuildPolicyDataSet(const FHLODRebuildPolicyDataSet& InHLODRebuildPolicyDataSet)
{
	HLODRebuildPolicyDataSet = InHLODRebuildPolicyDataSet;

	for (TObjectPtr<UHLODRebuildPolicyData>& HLODRebuildPolicyData : HLODRebuildPolicyDataSet)
	{
		HLODRebuildPolicyData->Rename(nullptr, this, REN_None);
	}

	UpdateHLODBuildReportContent();
}

#endif // WITH_EDITOR