// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "ControlRigRuntimeAsset.h"
#include "UObject/ObjectMacros.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "RigVMBlueprintGeneratedClass.h"
#include "Engine/SkeletalMesh.h"
#include "Rigs/RigModuleDefines.h"
#include "ControlRigBlueprintGeneratedClass.generated.h"

#define UE_API CONTROLRIG_API

UCLASS(MinimalAPI)
class UControlRigBlueprintGeneratedClass : public URigVMBlueprintGeneratedClass, public IControlRigRuntimeAssetInterface
{
	GENERATED_UCLASS_BODY()

public:

	// UObject interface
	UE_API virtual void Serialize(FArchive& Ar) override;

#if WITH_EDITORONLY_DATA
	// Dynamic-import hook (ARO-style static, registered automatically via CppClassStaticFunctions).
	// Invoked by FLinkerLoad::AddDynamicImports during ProcessPackageSummary for exports of this class
	// that carry RF_HasDynamicImports - i.e. before the export's Serialize and before dependency loads.
	// We use it to inject the override owner-struct package(s) as hard imports so the override's
	// FSoftObjectPath resolves eagerly during Serialize (no defer / no FlushAsyncLoading needed).
	static UE_API void InjectDynamicImportsFor(const class FLinkerLoad& Linker, const struct FObjectExport& Export, TArray<struct FDynamicImport>& OutDynamicImports);
#endif

	UPROPERTY(AssetRegistrySearchable)
	FSoftObjectPath PreviewSkeletalMesh;

	UPROPERTY(AssetRegistrySearchable)
	bool bExposesAnimatableControls;

	UPROPERTY()
	bool bAllowMultipleInstances;

	UPROPERTY(AssetRegistrySearchable)
	EControlRigType ControlRigType;

	UPROPERTY(AssetRegistrySearchable)
	FName ItemTypeDisplayName = TEXT("Control Rig");

	UPROPERTY(AssetRegistrySearchable)
	FRigModuleSettings RigModuleSettings;

	/** Asset searchable information module references in this rig */
	UPROPERTY(AssetRegistrySearchable)
	TArray<FModuleReferenceData> ModuleReferenceData;

	// This relates to FAssetThumbnailPool::CustomThumbnailTagName and allows
	// the thumbnail pool to show the thumbnail of the icon rather than the
	// rig itself to avoid deploying the 3D renderer.
	UPROPERTY(AssetRegistrySearchable)
	FString CustomThumbnail;

	/** Whether or not this rig has an Inversion Event */
	UPROPERTY(AssetRegistrySearchable)
	bool bSupportsInversion;

	/** Whether or not this rig has Controls on It */
	UPROPERTY(AssetRegistrySearchable)
	bool bSupportsControls;

	UE_API bool IsControlRigModule() const;
	
	// IControlRigRuntimeAssetInterface implementation
	UE_API virtual FControlRigAssetStrongReference GetControlRigAssetReference() override;
	UE_API virtual UClass* GetRigVMHostClass() const override;
	UE_API virtual URigHierarchy* GetHierarchy() override;
	UE_API virtual void SetHierarchy(TObjectPtr<URigHierarchy> InHierarchy) override;
	UE_API virtual FModularRigSettings& GetModularRigSettings() override;
	UE_API virtual FRigHierarchySettings& GetHierarchySettings() override;
	virtual FRigModuleSettings& GetRigModuleSettings() override { return RigModuleSettings; }
	virtual TArray<FModuleReferenceData>& GetModuleReferenceData() override { return ModuleReferenceData; }
	UE_API virtual FRigInfluenceMapPerEvent& GetInfluences() override;
	UE_API virtual FModularRigModel& GetModularRigModel() override;
	virtual void SetControlRigType(EControlRigType& InType) override { ControlRigType = InType;}
	virtual EControlRigType GetControlRigType() const override { return ControlRigType; }
	virtual void SetItemTypeDisplayName(FName& InName) override { ItemTypeDisplayName = InName; }
	virtual FName GetItemTypeDisplayName() const override { return ItemTypeDisplayName; }
	virtual bool GetSupportsInversion() const override { return bSupportsInversion; }
	virtual void SetSupportsInversion(bool bInSupportsInversion) override { bSupportsInversion = bInSupportsInversion; }
	virtual bool GetSupportsControls() const override { return bSupportsControls; }
	virtual void SetSupportsControls(bool bInSupportsControls) override { bSupportsControls = bInSupportsControls; }
	virtual bool GetExposesAnimatableControls() const override { return bExposesAnimatableControls; }
	virtual void SetExposesAnimatableControls(bool bInExposesAnimatableControls) override { bExposesAnimatableControls = bInExposesAnimatableControls; }
	virtual bool& GetAllowMultipleInstances() override { return bAllowMultipleInstances; }
	UE_API virtual FRigElementKeyRedirector& GetElementKeyRedirector() override;
	UE_API virtual TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& GetShapeLibraries() override;
	UE_API virtual const TArray<FControlRigCachedShapeLibraryNames>& GetCachedShapeLibraryNames() const override;
	UE_API virtual bool HasCachedShapeLibraryNames() const override;
	UE_API virtual void SetCachedShapeLibraryNames(const TArray<FControlRigCachedShapeLibraryNames>& InCachedNames) override;
	UE_API virtual TMap<FRigElementKey, FRigElementKeyCollection>& GetArrayConnectionMap() override;
	UE_API virtual TSoftObjectPtr<UObject>& GetSourceCurveImport() override;
	UE_API virtual TSoftObjectPtr<UObject>& GetSourceHierarchyImport() override;
	virtual TSoftObjectPtr<USkeletalMesh> GetPreviewSkeletalMesh() const override { return Cast<USkeletalMesh>(PreviewSkeletalMesh.ResolveObject()); }
	virtual void SetPreviewSkeletalMesh(TSoftObjectPtr<USkeletalMesh> InMesh) override { PreviewSkeletalMesh = InMesh.Get();}

private:
	// Helper to get CDO
	UControlRig* GetCDO() const;
};

#undef UE_API
