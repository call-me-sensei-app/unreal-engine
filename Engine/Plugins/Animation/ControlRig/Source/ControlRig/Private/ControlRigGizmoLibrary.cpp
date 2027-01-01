// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ControlRigGizmoLibrary.h"
#include "ControlRig.h"

#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Materials/Material.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ControlRigGizmoLibrary)

#define LOCTEXT_NAMESPACE "ControlRigGizmoLibrary"

UControlRigShapeLibrary::UControlRigShapeLibrary()
{
#if WITH_EDITOR
	XRayMaterial = LoadObject<UMaterial>(nullptr, TEXT("/ControlRig/Controls/ControlRigXRayMaterial.ControlRigXRayMaterial"));
#endif
}

void UControlRigShapeLibrary::PostLoad()
{
	Super::PostLoad();
	
	if (!DefaultShape.StaticMesh_DEPRECATED.IsNull())
	{
		DefaultShape.ShapeProxy = DefaultShape.StaticMesh_DEPRECATED;
		DefaultShape.StaticMesh_DEPRECATED.Reset();		
	}
	
	for (FControlRigShapeDefinition& Shape : Shapes)
	{
		if (!Shape.StaticMesh_DEPRECATED.IsNull())
		{
			Shape.ShapeProxy = Shape.StaticMesh_DEPRECATED;
			Shape.StaticMesh_DEPRECATED.Reset();
		}
	}
}

#if WITH_EDITOR

// UObject interface
void UControlRigShapeLibrary::PostEditChangeChainProperty(struct FPropertyChangedChainEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.Property->GetName() == TEXT("ShapeName"))
	{
		FProperty* MemberProperty = PropertyChangedEvent.PropertyChain.GetHead()->GetValue();
		if (MemberProperty->GetName() == TEXT("DefaultShape"))
		{
			DefaultShape.ShapeName = FControlRigShapeDefinition().ShapeName;
			GetUpdatedNameList(true);
		}
		else if(MemberProperty->GetName() == TEXT("Shapes"))
		{
			if (Shapes.Num() == 0)
			{
				return;
			}

			int32 ShapeIndexEdited = PropertyChangedEvent.GetArrayIndex(MemberProperty);
			if (Shapes.IsValidIndex(ShapeIndexEdited))
			{
				TArray<FName> Names;
				Names.Add(DefaultShape.ShapeName);
				for (int32 ShapeIndex = 0; ShapeIndex < Shapes.Num(); ShapeIndex++)
				{
					if (ShapeIndex != ShapeIndexEdited)
					{
						Names.Add(Shapes[ShapeIndex].ShapeName);
					}
				}

				FName DesiredName = Shapes[ShapeIndexEdited].ShapeName;
				FString Name = DesiredName.ToString();
				int32 Suffix = 0;
				while (Names.Contains(*Name))
				{
					Suffix++;
					Name = FString::Printf(TEXT("%s_%d"), *DesiredName.ToString(), Suffix);
				}
				Shapes[ShapeIndexEdited].ShapeName = *Name;
			}
			GetUpdatedNameList(true);
		}
	}
	else if (PropertyChangedEvent.Property->GetName() == TEXT("Shapes"))
	{
		TArray<FName> Names;
		Names.Add(DefaultShape.ShapeName);
		for (int32 ShapeIndex = 0; ShapeIndex < Shapes.Num(); ShapeIndex++)
		{
			FName DesiredName = Shapes[ShapeIndex].ShapeName;
			FString Name = DesiredName.ToString();
			int32 Suffix = 0;
			while (Names.Contains(*Name))
			{
				Suffix++;
				Name = FString::Printf(TEXT("%s_%d"), *DesiredName.ToString(), Suffix);
			}
			Shapes[ShapeIndex].ShapeName = *Name;

			Names.Add(Shapes[ShapeIndex].ShapeName);
		}
		GetUpdatedNameList(true);
	}
}

#endif

const FControlRigShapeDefinition* UControlRigShapeLibrary::GetShapeByName(const FName& InName, bool bUseDefaultIfNotFound) const
{
	UControlRigShapeLibrary* MutableThis = (UControlRigShapeLibrary*)this;
	if (InName == MutableThis->DefaultShape.ShapeName)
	{
		MutableThis->DefaultShape.Library = MutableThis;
		return &MutableThis->DefaultShape;
	}

	for (int32 ShapeIndex = 0; ShapeIndex < MutableThis->Shapes.Num(); ShapeIndex++)
	{
		if (MutableThis->Shapes[ShapeIndex].ShapeName == InName)
		{
			MutableThis->Shapes[ShapeIndex].Library = MutableThis;
			return &MutableThis->Shapes[ShapeIndex];
		}
	}

	if (bUseDefaultIfNotFound)
	{
		MutableThis->DefaultShape.Library = MutableThis;
		return &DefaultShape;
	}

	return nullptr;
}

const FControlRigShapeDefinition* UControlRigShapeLibrary::GetShapeByName(const FName& InName, const TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& InShapeLibraries, const TMap<FString, FString>& InLibraryNameMap, bool bUseDefaultIfNotFound)
{
	const FString InString = InName.ToString();
	FString Left, Right;
	FName RightName;
	if(!InString.Split(TEXT("."), &Left, &Right))
	{
		Left = FString();
		Right = InString;
		RightName = InName;
	}
	else
	{
		RightName = *Right;
	}

	// we'll do this in two passes - first with the whole namespace
	// and then without - to allow to find a shape also if it has been specified
	// without a namespace all-together.
	for(int32 Pass = 0; Pass < 2; Pass++)
	{
		// we need to walk backwards since shape libraries added later need to take precedence
		for(int32 Index = InShapeLibraries.Num() - 1; Index >= 0; Index--)
		{
			const TSoftObjectPtr<UControlRigShapeLibrary>& ShapeLibrary = InShapeLibraries[Index];
			if(!ShapeLibrary.IsValid())
			{
				continue;
			}

			FString ShapeLibraryName = ShapeLibrary->GetName();
			if(const FString* RemappedName = InLibraryNameMap.Find(ShapeLibraryName))
			{
				ShapeLibraryName = *RemappedName;
			}

			if(ShapeLibraryName.Equals(Left) || Left.IsEmpty())
			{
				// only fall back on the default shape for the very last shape library
				const bool bFallBackToDefaultShape = (Pass > 0) && (Index == 0) && bUseDefaultIfNotFound;
				if(const FControlRigShapeDefinition* Shape = ShapeLibrary->GetShapeByName(RightName, bFallBackToDefaultShape))
				{
					return Shape;
				}
			}
		}

		// remove the namespace for the next pass
		Left.Reset();
	}

	return nullptr;
}

const FString UControlRigShapeLibrary::GetShapeName(const UControlRigShapeLibrary* InShapeLibrary, bool bUseNameSpace, const TMap<FString, FString>& InLibraryNameMap, const FControlRigShapeDefinition& InShape)
{
	FString LibraryName = InShapeLibrary->GetName();
	if(const FString* RemappedName = InLibraryNameMap.Find(LibraryName))
	{
		LibraryName = *RemappedName;
	}
		
	const FString NameSpace = bUseNameSpace ? LibraryName + TEXT(".") : FString();
	return NameSpace + InShape.ShapeName.ToString();
}

void UControlRigShapeLibrary::BuildCachedShapeLibraryNames(
	const TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& InShapeLibraries,
	TArray<FControlRigCachedShapeLibraryNames>& InOutCachedNames,
	bool bAllowLoad,
	const TCHAR* InOwnerContext)
{
	TArray<FControlRigCachedShapeLibraryNames> PreviousCachedNames = MoveTemp(InOutCachedNames);
	InOutCachedNames.Reset();
	InOutCachedNames.Reserve(InShapeLibraries.Num());

	for (const TSoftObjectPtr<UControlRigShapeLibrary>& ShapeLibrary : InShapeLibraries)
	{
		if (ShapeLibrary.IsNull())
		{
			continue;
		}

		const FSoftObjectPath LibraryPath = ShapeLibrary.ToSoftObjectPath();
		const UControlRigShapeLibrary* LoadedLibrary = ShapeLibrary.Get();
#if WITH_EDITOR
		if (!LoadedLibrary && bAllowLoad && IsInGameThread() && !IsInAsyncLoadingThread())
		{
			LoadedLibrary = ShapeLibrary.LoadSynchronous();
		}
#endif
		if (!LoadedLibrary)
		{
			if (const FControlRigCachedShapeLibraryNames* PreviousEntry = PreviousCachedNames.FindByPredicate(
				[&LibraryPath](const FControlRigCachedShapeLibraryNames& Entry)
				{
					return Entry.LibraryPath == LibraryPath;
				}))
			{
				InOutCachedNames.Add(*PreviousEntry);
			}

			if (bAllowLoad)
			{
				UE_LOGF(LogControlRig, Warning, "BuildCachedShapeLibraryNames (%ls): failed to load shape library '%ls' while caching shape names.",
					InOwnerContext ? InOwnerContext : TEXT("Unknown"),
					*LibraryPath.ToString());
			}
			continue;
		}

		FControlRigCachedShapeLibraryNames& Entry = InOutCachedNames.AddDefaulted_GetRef();
		Entry.LibraryPath = LibraryPath;
		Entry.ShapeNames.Reserve(1 + LoadedLibrary->Shapes.Num());
		Entry.ShapeNames.AddUnique(LoadedLibrary->DefaultShape.ShapeName);
		for (const FControlRigShapeDefinition& Shape : LoadedLibrary->Shapes)
		{
			Entry.ShapeNames.AddUnique(Shape.ShapeName);
		}
	}
}

bool UControlRigShapeLibrary::DoesShapeExist(
	const FName& InName,
	const TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& InShapeLibraries,
	const TMap<FString, FString>& InLibraryNameMap,
	const TArray<FControlRigCachedShapeLibraryNames>& InCachedLibraryNames)
{
	const FString InString = InName.ToString();
	FString Left, Right;
	FName RightName;
	if (!InString.Split(TEXT("."), &Left, &Right))
	{
		Left = FString();
		Right = InString;
		RightName = InName;
	}
	else
	{
		RightName = *Right;
	}

	// Match GetShapeByName's two-pass namespace lookup without loading unloaded shape library assets.
	for (int32 Pass = 0; Pass < 2; Pass++)
	{
		for (int32 Index = InShapeLibraries.Num() - 1; Index >= 0; Index--)
		{
			const TSoftObjectPtr<UControlRigShapeLibrary>& ShapeLibrary = InShapeLibraries[Index];
			if (ShapeLibrary.IsNull())
			{
				continue;
			}

			if (ShapeLibrary.IsLoaded())
			{
				FString ShapeLibraryName = ShapeLibrary->GetName();
				if (const FString* RemappedName = InLibraryNameMap.Find(ShapeLibraryName))
				{
					ShapeLibraryName = *RemappedName;
				}

				if (ShapeLibraryName.Equals(Left) || Left.IsEmpty())
				{
					if (ShapeLibrary->GetShapeByName(RightName, false) != nullptr)
					{
						return true;
					}
				}
			}
			else
			{
				const FSoftObjectPath LibraryPath = ShapeLibrary.ToSoftObjectPath();
				const FString RawLibraryName = LibraryPath.GetAssetName();
				FString EffectiveLibraryName = RawLibraryName;
				if (const FString* RemappedName = InLibraryNameMap.Find(RawLibraryName))
				{
					EffectiveLibraryName = *RemappedName;
				}

				if (EffectiveLibraryName.Equals(Left) || Left.IsEmpty())
				{
					const FControlRigCachedShapeLibraryNames* CachedEntry = InCachedLibraryNames.FindByPredicate(
						[&LibraryPath](const FControlRigCachedShapeLibraryNames& Entry)
						{
							return Entry.LibraryPath == LibraryPath;
						});

					if (CachedEntry && CachedEntry->ShapeNames.Contains(RightName))
					{
						return true;
					}
				}
			}
		}

		Left.Reset();
	}

	return false;
}

FTransform UControlRigShapeLibrary::ComposeShapeTransform(const FTransform& InShapeTransform, const FTransform& InParentTransform)
{
	// FTransform multiplication already gets the rotation and translation right - only the scale is
	// wrong, since it multiplies the two scales component wise and so applies the parent's scale along
	// the shape's own axes. Scale each shape axis by what the parent does to it instead: take the axis
	// in the parent's space, stretch it by the parent's scale, and use its length. That is exact for an
	// axis aligned shape rotation. A shape rotated off the parent's axes would need a shear, which a
	// transform cannot hold, so it keeps the length of each of its axes instead - it does not flatten
	// when the parent scales an axis to zero.
	FTransform Result = InShapeTransform * InParentTransform;
	const FVector ParentScale = InParentTransform.GetScale3D();
	if (ParentScale.AllComponentsEqual() || InShapeTransform.GetRotation().IsIdentity())
	{
		return Result;
	}

	// negated parent axes have to flip the shape in the parent's space too, not along the shape's own
	// axes. Two negated axes are a half turn, which goes into the rotation. An odd number of them is a
	// mirror, which a rotation cannot hold - negate all of the shape's axes and half turn the rest.
	const FVector ParentSigns = ParentScale.GetSignVector();
	const double Mirror = ParentSigns.X * ParentSigns.Y * ParentSigns.Z;
	const FQuat HalfTurn = FScaleMatrix(ParentSigns * Mirror).ToQuat();

	const FQuat ShapeRotation = InShapeTransform.GetRotation();
	const FVector ShapeAxes[] = { ShapeRotation.GetAxisX(), ShapeRotation.GetAxisY(), ShapeRotation.GetAxisZ() };

	FVector Scale = InShapeTransform.GetScale3D();
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		Scale[Axis] *= (ShapeAxes[Axis] * ParentScale).Size() * Mirror;
	}

	Result.SetRotation(InParentTransform.GetRotation() * HalfTurn * ShapeRotation);
	Result.SetScale3D(Scale);
	return Result;
}

const TArray<FName> UControlRigShapeLibrary::GetUpdatedNameList(bool bReset)
{
	if (bReset)
	{
		NameList.Reset();
	}

	if (NameList.Num() != Shapes.Num())
	{
		NameList.Reset();
		for (const FControlRigShapeDefinition& Shape : Shapes)
		{
			NameList.Add(Shape.ShapeName);
		}
		NameList.Sort(FNameLexicalLess());
	}

	return NameList;
}

UObject* FControlRigShapeDefinition::GetShapeProxyObject(const bool bLoadPending) const
{
	if (bLoadPending)
	{
		(void)ShapeProxy.LoadSynchronous();
	}
	return ShapeProxy.Get();	
}

FShapeProxyComponentProviderRegistry& FShapeProxyComponentProviderRegistry::Get()
{
	static FShapeProxyComponentProviderRegistry Singleton;
	return Singleton;
}

void FShapeProxyComponentProviderRegistry::RegisterDefaultProviders()
{
	FShapeProxyComponentProviderRegistry& Registry = Get();
	
	// static mesh
	Registry.RegisterProvider<UStaticMesh, UStaticMeshComponent>(
		[](UObject* Proxy, UObject* Outer) -> UPrimitiveComponent*
		{
			if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Proxy))
			{
				const FName UniqueName = MakeUniqueObjectName(Outer, UStaticMeshComponent::StaticClass(), TEXT("StaticMeshComponent_CtrlProxy"));
				UStaticMeshComponent* StaticMeshComponent = NewObject<UStaticMeshComponent>(Outer, UniqueName);
				StaticMeshComponent->bUseDefaultCollision = false;
				StaticMeshComponent->SetStaticMesh(StaticMesh);
				return StaticMeshComponent;
			}
			return nullptr;
		},
		[](UObject* Proxy, UObject* Component)
		{
			UStaticMesh* StaticMesh = Cast<UStaticMesh>(Proxy);
			UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(Component);
			if (StaticMesh && StaticMeshComponent && StaticMeshComponent->GetStaticMesh() != StaticMesh)
			{
				StaticMeshComponent->SetStaticMesh(StaticMesh);
				return true;
			}
			return false;
		});
	
	// skeletal mesh
	Registry.RegisterProvider<USkeletalMesh, USkeletalMeshComponent>(
		[](UObject* Proxy, UObject* Outer) -> UPrimitiveComponent*
		{
			if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(Proxy))
			{
				const FName UniqueName = MakeUniqueObjectName(Outer, USkeletalMeshComponent::StaticClass(), TEXT("SkeletalMeshComponent_CtrlProxy"));
				USkeletalMeshComponent* SkeletalMeshComponent = NewObject<USkeletalMeshComponent>(Outer, UniqueName);
				SkeletalMeshComponent->SetSkeletalMesh(SkeletalMesh);
				return SkeletalMeshComponent;
			}
			return nullptr; 
		},
		[](UObject* Proxy, UObject* Component)
		{
			USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(Proxy);
			USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(Component);
			if (SkeletalMesh && SkeletalMeshComponent && SkeletalMeshComponent->GetSkeletalMeshAsset() != SkeletalMesh)
			{
				SkeletalMeshComponent->SetSkeletalMesh(SkeletalMesh);
				return true;
			}
			return false;
		});
}

bool FShapeProxyComponentProviderRegistry::IsShapeProxySupported(const UClass* InProxyClass) const
{
	if (!InProxyClass)
	{
		LogNull();
		return false;
	}
	
	const bool bSupported = ShapeProxyToComponent.Contains(InProxyClass) && ProxyComponentFunctions.Contains(InProxyClass);
	if (!bSupported)
	{
		LogOnce(InProxyClass);
		return false;
	}
	
	return true;
}

const UClass* FShapeProxyComponentProviderRegistry::GetProxyComponentClass(const UClass* InProxyClass) const
{
	if (!InProxyClass)
	{
		LogNull();
		return nullptr;
	}
	
	UClass* const* ComponentClass =ShapeProxyToComponent.Find(InProxyClass);
	if (!ComponentClass)
	{
		LogOnce(InProxyClass);
		return nullptr;
	}
	
	return *ComponentClass;
}

UPrimitiveComponent* FShapeProxyComponentProviderRegistry::GetNewProxyComponent(UObject* InProxy, UObject* InOuter) const
{
	if (!InProxy)
	{
		LogNull();
		return nullptr;
	}
	
	const FProxyFunctions* ProxyFunctions = ProxyComponentFunctions.Find(InProxy->GetClass());
	if (!(ProxyFunctions && ProxyFunctions->CreateFunction))
	{
		LogOnce(InProxy->GetClass());
		return nullptr;
	}
	
	return ProxyFunctions->CreateFunction(InProxy, InOuter);
}

bool FShapeProxyComponentProviderRegistry::UpdateProxyComponent(UObject* InProxy, UObject* InComponent) const
{
	if (!InProxy || !InComponent)
	{
		LogNull();
		return false;
	}
	
	const FProxyFunctions* ProxyFunctions = ProxyComponentFunctions.Find(InProxy->GetClass());
	if (!(ProxyFunctions && ProxyFunctions->UpdateFunction))
	{
		LogOnce(InProxy->GetClass());
		return false;
	}
	return ProxyFunctions->UpdateFunction(InProxy, InComponent);
}

void FShapeProxyComponentProviderRegistry::LogOnce(const UClass* InClass) const
{
	if (!InClass)
	{
		return LogNull();
	}
	
	if (!QueriedUnregisteredClass.Contains(InClass))
	{
		UE_LOGF(LogTemp, Warning, "No shape proxy provider found for class %ls. Did you call RegisterProvider for that class?", *InClass->GetName());
		QueriedUnregisteredClass.Add(InClass);
	}
}

void FShapeProxyComponentProviderRegistry::LogNull()
{
	UE_LOGF(LogTemp, Warning, "Null proxy provided.");
}

#undef LOCTEXT_NAMESPACE

