// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ControlRigBlueprintGeneratedClass.h"
#include "Units/Control/RigUnit_Control.h"
#include "ControlRigObjectVersion.h"
#include "ControlRig.h"
#include "ModularRig.h"
#include "UObject/Package.h"
#if WITH_EDITORONLY_DATA
#include "UObject/LinkerLoad.h"
#include "UObject/ObjectResource.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(ControlRigBlueprintGeneratedClass)

UControlRigBlueprintGeneratedClass::UControlRigBlueprintGeneratedClass(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

#if WITH_EDITORONLY_DATA
void UControlRigBlueprintGeneratedClass::InjectDynamicImportsFor(const FLinkerLoad& Linker, const FObjectExport& Export, TArray<FDynamicImport>& OutDynamicImports)
{
	UControlRigRuntimeAsset::InjectDynamicImportsFor(Linker, Export, OutDynamicImports);
}
#endif

void UControlRigBlueprintGeneratedClass::Serialize(FArchive& Ar)
{
	UE_RIGVM_ARCHIVETRACE_SCOPE(Ar, FString::Printf(TEXT("UControlRigBlueprintGeneratedClass(%s)"), *GetName()));

	DECLARE_SCOPE_HIERARCHICAL_COUNTER_FUNC()
	UE_RIGVM_ARCHIVETRACE_ENTRY(Ar, TEXT("Super::Serialize"));

	// don't use URigVMBlueprintGeneratedClass
	// to avoid backwards compat issues.
	UBlueprintGeneratedClass::Serialize(Ar);

	Ar.UsingCustomVersion(FControlRigObjectVersion::GUID);

	if (Ar.CustomVer(FControlRigObjectVersion::GUID) < FControlRigObjectVersion::SwitchedToRigVM)
	{
		return;
	}

	// for debugging purposes we'll give this VM a name that's useful.
	static TAtomic<uint32> NumVMs{ 0 };
	static constexpr TCHAR Format[] = TEXT("%s_VM_%u");
	const FString VMDebugName = FString::Printf(Format, *GetName(), uint32(++NumVMs));

	URigVM* VM = nullptr;
	{
		// Support serialize to be called from a worker thread
		FGCScopeGuard GCScopeGuard;
		VM = NewObject<URigVM>(GetTransientPackage(), *VMDebugName);
	}
	ON_SCOPE_EXIT
	{
		// Avoid leaking temporary VM object if it is created from a worker thread
		VM->ClearInternalFlags(EInternalObjectFlags::Async);
	};

	if (UControlRig* CDO = Cast<UControlRig>(GetDefaultObject(true)))
	{
		const bool bIsSerializingToDisk = URigVM::IsSerializingToDisk(Ar);
		if (Ar.IsSaving() && bIsSerializingToDisk && CDO->VM)
		{
			VM->CopyDataForSerialization(CDO->VM);
			VM->CreateLocalizedRegistryIfRequired();
		}
	}
	
	VM->Serialize(Ar);
	UE_RIGVM_ARCHIVETRACE_ENTRY(Ar, TEXT("VM"));

	if (UControlRig* CDO = Cast<UControlRig>(GetDefaultObject(false)))
	{
		if (Ar.IsLoading() && CDO->VM)
		{
			CDO->VM->CopyDataForSerialization(VM);
		}
	}

	if (Ar.CustomVer(FControlRigObjectVersion::GUID) < FControlRigObjectVersion::StoreFunctionsInGeneratedClass)
	{
		return;
	}
	
	Ar << GraphFunctionStore;
	UE_RIGVM_ARCHIVETRACE_ENTRY(Ar, TEXT("GraphFunctionStore"));
}

bool UControlRigBlueprintGeneratedClass::IsControlRigModule() const
{
	return RigModuleSettings.IsValidModule();
}

FControlRigAssetStrongReference UControlRigBlueprintGeneratedClass::GetControlRigAssetReference()
{
	FControlRigAssetStrongReference AssetReference;
	AssetReference.Set(TSubclassOf<UControlRig>(this));
	return AssetReference;
}

UClass* UControlRigBlueprintGeneratedClass::GetRigVMHostClass() const
{
	if (UControlRig* CDO = GetCDO())
	{
		return CDO->GetClass();
	}
	return UControlRig::StaticClass();
}

FRigElementKeyRedirector& UControlRigBlueprintGeneratedClass::GetElementKeyRedirector()
{
	if (UControlRig* CDO = GetCDO())
	{
		return CDO->ElementKeyRedirector;
	}
	static FRigElementKeyRedirector EmptyRedirector;
	return EmptyRedirector;
}

TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& UControlRigBlueprintGeneratedClass::GetShapeLibraries()
{
	if (UControlRig* CDO = GetCDO())
	{
		return CDO->ShapeLibraries;
	}
	static TArray<TSoftObjectPtr<UControlRigShapeLibrary>> Empty;
	return Empty;
}

const TArray<FControlRigCachedShapeLibraryNames>& UControlRigBlueprintGeneratedClass::GetCachedShapeLibraryNames() const
{
	if (const UControlRig* CDO = GetCDO())
	{
		return CDO->CachedShapeLibraryNames;
	}
	static const TArray<FControlRigCachedShapeLibraryNames> Empty;
	return Empty;
}

bool UControlRigBlueprintGeneratedClass::HasCachedShapeLibraryNames() const
{
	if (const UControlRig* CDO = GetCDO())
	{
		return CDO->bHasCachedShapeLibraryNames;
	}
	return false;
}

void UControlRigBlueprintGeneratedClass::SetCachedShapeLibraryNames(const TArray<FControlRigCachedShapeLibraryNames>& InCachedNames)
{
	if (UControlRig* CDO = GetCDO())
	{
		CDO->CachedShapeLibraryNames = InCachedNames;
		CDO->bHasCachedShapeLibraryNames = true;
	}
}

TMap<FRigElementKey, FRigElementKeyCollection>& UControlRigBlueprintGeneratedClass::GetArrayConnectionMap()
{
	static TMap<FRigElementKey, FRigElementKeyCollection> Empty;
	return Empty;
}

TSoftObjectPtr<UObject>& UControlRigBlueprintGeneratedClass::GetSourceCurveImport()
{
	static TSoftObjectPtr<UObject> Empty;
	return Empty;
}

TSoftObjectPtr<UObject>& UControlRigBlueprintGeneratedClass::GetSourceHierarchyImport()
{
	static TSoftObjectPtr<UObject> Empty;
	return Empty;
}

UControlRig* UControlRigBlueprintGeneratedClass::GetCDO() const
{
	return Cast<UControlRig>(GetDefaultObject(false));
}

URigHierarchy* UControlRigBlueprintGeneratedClass::GetHierarchy()
{
	if (UControlRig* CDO = GetCDO())
	{
		return CDO->GetHierarchy();
	}
	return nullptr;
}

void UControlRigBlueprintGeneratedClass::SetHierarchy(TObjectPtr<URigHierarchy> InHierarchy)
{
	if (UControlRig* CDO = GetCDO())
	{
		CDO->SetDynamicHierarchy(InHierarchy);
	}
}

FModularRigSettings& UControlRigBlueprintGeneratedClass::GetModularRigSettings()
{
	if (UModularRig* ModularRigCDO = Cast<UModularRig>(GetCDO()))
	{
		// ModularRigSettings is public in UModularRig
		return ModularRigCDO->ModularRigSettings;
	}
	// Return a static default if CDO is not a ModularRig (shouldn't happen for modular rigs)
	static FModularRigSettings DefaultSettings;
	return DefaultSettings;
}

FRigHierarchySettings& UControlRigBlueprintGeneratedClass::GetHierarchySettings()
{
	if (UControlRig* CDO = GetCDO())
	{
		return CDO->HierarchySettings;
	}
	// Return a static default if CDO is not available (shouldn't happen in practice)
	static FRigHierarchySettings DefaultSettings;
	return DefaultSettings;
}

FRigInfluenceMapPerEvent& UControlRigBlueprintGeneratedClass::GetInfluences()
{
	if (UControlRig* CDO = GetCDO())
	{
		// Access the Influences member from CDO (friend class can access protected members)
		return CDO->Influences;
	}
	// Return a static default if CDO is not available
	static FRigInfluenceMapPerEvent DefaultInfluences;
	return DefaultInfluences;
}

FModularRigModel& UControlRigBlueprintGeneratedClass::GetModularRigModel()
{
	if (UModularRig* ModularRigCDO = Cast<UModularRig>(GetCDO()))
	{
		// GetModularRigModel() returns const, but interface requires non-const reference
		// This is safe because we're accessing the CDO's member
		return const_cast<FModularRigModel&>(ModularRigCDO->GetModularRigModel());
	}
	// Return a static default if CDO is not a ModularRig (shouldn't happen for modular rigs)
	static FModularRigModel DefaultModel;
	return DefaultModel;
}

