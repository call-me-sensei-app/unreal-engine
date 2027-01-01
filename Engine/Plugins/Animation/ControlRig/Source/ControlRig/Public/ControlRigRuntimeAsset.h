// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ControlRig.h"
#include "ModularRigModel.h"
#include "RigVMRuntimeAsset.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/RigModuleDefines.h"

#include "ControlRigRuntimeAsset.generated.h"

#define UE_API CONTROLRIG_API


UINTERFACE(MinimalAPI, BlueprintType)
class UControlRigRuntimeAssetInterface : public UInterface
{
	GENERATED_BODY()
};

class IControlRigRuntimeAssetInterface
{
	GENERATED_BODY()
	
public:
	UE_API static TScriptInterface<IControlRigRuntimeAssetInterface> GetInterfaceOuter(const UObject* InObject);
	
	virtual FControlRigAssetStrongReference GetControlRigAssetReference() = 0;
	virtual URigHierarchy* GetHierarchy() = 0;
	virtual void SetHierarchy(TObjectPtr<URigHierarchy> InHierarchy) = 0;
	virtual FModularRigSettings& GetModularRigSettings() = 0;
	virtual FRigHierarchySettings& GetHierarchySettings() = 0;
	virtual FRigModuleSettings& GetRigModuleSettings() = 0;
	virtual TArray<FModuleReferenceData>& GetModuleReferenceData() = 0;
	virtual TMap<FRigElementKey, FRigElementKeyCollection>& GetArrayConnectionMap() = 0;
	const TMap<FRigElementKey, FRigElementKeyCollection>& GetArrayConnectionMap() const { return const_cast<IControlRigRuntimeAssetInterface*>(this)->GetArrayConnectionMap(); }
	virtual FRigInfluenceMapPerEvent& GetInfluences() = 0;
	virtual FModularRigModel& GetModularRigModel() = 0;
	const FModularRigModel& GetModularRigModel() const { return const_cast<IControlRigRuntimeAssetInterface*>(this)->GetModularRigModel(); }
	virtual void SetControlRigType(EControlRigType& InType) = 0;
	virtual EControlRigType GetControlRigType() const = 0;
	virtual void SetItemTypeDisplayName(FName& InName) = 0;
	virtual FName GetItemTypeDisplayName() const = 0;
	virtual bool GetSupportsInversion() const = 0;
	virtual void SetSupportsInversion(bool bInSupportsInversion) = 0;
	virtual bool GetSupportsControls() const = 0;
	virtual void SetSupportsControls(bool bInSupportsControls) = 0;
	virtual TSoftObjectPtr<UObject>& GetSourceHierarchyImport() = 0;
	virtual TSoftObjectPtr<UObject>& GetSourceCurveImport() = 0;
	virtual bool GetExposesAnimatableControls() const = 0;
	virtual void SetExposesAnimatableControls(bool bInExposesAnimatableControls) = 0;
	virtual bool& GetAllowMultipleInstances() = 0;
	virtual FRigElementKeyRedirector& GetElementKeyRedirector() = 0;
	virtual TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& GetShapeLibraries() = 0;
	/** Returns the cached shape names per shape library, populated at save/cook time for runtime Shape Exists queries. */
	virtual const TArray<FControlRigCachedShapeLibraryNames>& GetCachedShapeLibraryNames() const
	{
		static const TArray<FControlRigCachedShapeLibraryNames> Empty;
		return Empty;
	}
	/** Returns true if CachedShapeLibraryNames was populated during save/cook (false on legacy cooked data). */
	virtual bool HasCachedShapeLibraryNames() const { return false; }
	/** Updates the cached shape names stored on the runtime asset. */
	virtual void SetCachedShapeLibraryNames(const TArray<FControlRigCachedShapeLibraryNames>& InCachedNames) {}
	virtual TSoftObjectPtr<USkeletalMesh> GetPreviewSkeletalMesh() const = 0;
	virtual void SetPreviewSkeletalMesh(TSoftObjectPtr<USkeletalMesh> InMesh) = 0;
};

UCLASS(MinimalAPI, BlueprintType, meta=(IgnoreClassThumbnail))
class UControlRigRuntimeAsset : public URigVMRuntimeAsset, public IControlRigRuntimeAssetInterface
{
	GENERATED_BODY()
	
	
public:
	

	UE_API virtual FControlRigAssetStrongReference GetControlRigAssetReference() override;
	virtual UClass* GetRigVMHostClass() const override;
	bool IsRigModule() const { return ControlRigType == EControlRigType::RigModule; }
	bool IsModularRig() const { return ControlRigType == EControlRigType::ModularRig; }
	virtual FRigModuleSettings& GetRigModuleSettings() override { return RigModuleSettings; }
	virtual URigHierarchy* GetHierarchy() override { return Hierarchy; }
	virtual void SetHierarchy(TObjectPtr<URigHierarchy> InHierarchy) override { Hierarchy = InHierarchy; }
	virtual FModularRigSettings& GetModularRigSettings() override { return ModularRigSettings; }
	virtual FRigHierarchySettings& GetHierarchySettings() override { return HierarchySettings; }
	virtual TArray<FModuleReferenceData>& GetModuleReferenceData() override { return ModuleReferenceData; }
	virtual TMap<FRigElementKey, FRigElementKeyCollection>& GetArrayConnectionMap() override { return ArrayConnectionMap; }
	virtual FRigInfluenceMapPerEvent& GetInfluences() override { return Influences; }
	virtual FModularRigModel& GetModularRigModel() override { return ModularRigModel; }
	virtual void SetControlRigType(EControlRigType& InType) override { ControlRigType = InType; }
	virtual EControlRigType GetControlRigType() const override { return ControlRigType; }
	virtual void SetItemTypeDisplayName(FName& InName) override { ItemTypeDisplayName = InName; }
	virtual FName GetItemTypeDisplayName() const override { return ItemTypeDisplayName; }
	virtual bool GetSupportsControls() const override { return bSupportsControls; }
	virtual void SetSupportsControls(bool bInSupportsControls) override { bSupportsControls = bInSupportsControls; }
	virtual bool GetSupportsInversion() const override { return bSupportsInversion; }
	virtual void SetSupportsInversion(bool bInSupportsInversion) override { bSupportsInversion = bInSupportsInversion; }
	virtual TSoftObjectPtr<UObject>& GetSourceCurveImport() override { return SourceCurveImport; }
	virtual TSoftObjectPtr<UObject>& GetSourceHierarchyImport() override { return SourceHierarchyImport; }
	virtual bool GetExposesAnimatableControls() const override { return bExposesAnimatableControls; }
	virtual void SetExposesAnimatableControls(bool bInExposesAnimatableControls) override { bExposesAnimatableControls = bInExposesAnimatableControls; }
	virtual bool& GetAllowMultipleInstances() override { return bAllowMultipleInstances; }
	virtual FRigElementKeyRedirector& GetElementKeyRedirector() override { return ElementKeyRedirector; }
	virtual TArray<TSoftObjectPtr<UControlRigShapeLibrary>>& GetShapeLibraries() override { return ShapeLibraries; }
	virtual const TArray<FControlRigCachedShapeLibraryNames>& GetCachedShapeLibraryNames() const override { return CachedShapeLibraryNames; }
	virtual bool HasCachedShapeLibraryNames() const override { return bHasCachedShapeLibraryNames; }
	virtual void SetCachedShapeLibraryNames(const TArray<FControlRigCachedShapeLibraryNames>& InCachedNames) override
	{
		CachedShapeLibraryNames = InCachedNames;
		bHasCachedShapeLibraryNames = true;
	}
	virtual TSoftObjectPtr<USkeletalMesh> GetPreviewSkeletalMesh() const override { return PreviewSkeletalMesh; }
	virtual void SetPreviewSkeletalMesh(TSoftObjectPtr<USkeletalMesh> InMesh) override { PreviewSkeletalMesh = InMesh; }
	UE_API virtual void UpdateSupportedEventNames() override;
	
	virtual void SetCustomThumbnail(FString InThumbnail) { CustomThumbnail = InThumbnail; }
	virtual FString GetCustomThumbnail() const { return CustomThumbnail; }
	
	UE_API virtual void PostLoad() override;
	UE_API virtual void Serialize(FArchive& Ar) override;
	
#if WITH_EDITORONLY_DATA
	// Dynamic-import hook (ARO-style static, registered automatically via CppClassStaticFunctions).
	// Invoked by FLinkerLoad::AddDynamicImports during ProcessPackageSummary for exports of this class
	// that carry RF_HasDynamicImports - i.e. before the export's Serialize and before dependency loads.
	// We use it to inject the override owner-struct package(s) as hard imports so the override's
	// FSoftObjectPath resolves eagerly during Serialize (no defer / no FlushAsyncLoading needed).
	static UE_API void InjectDynamicImportsFor(const class FLinkerLoad& Linker, const struct FObjectExport& Export, TArray<struct FDynamicImport>& OutDynamicImports);
#endif
	
	UE_API virtual void PostInitProperties() override;
	UE_API virtual void Initialize(UClass* InEditorOnlyDataClass) override;
	UE_API virtual URigVMHost* InstantiateObject(UObject* InOuter, FName InName, EObjectFlags InFlags) override;
	UE_API virtual bool InitializeInstance(URigVMHost* InInstance) override;
	
	UE_API virtual void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
	UE_API virtual void PostDuplicate(bool bDuplicateForPIE) override;
	UE_API virtual void PostRename(UObject* OldOuter, const FName OldName) override;
#if WITH_EDITOR
	UE_API virtual void PostTransacted(const FTransactionObjectEvent& TransactionEvent) override;
#endif
	
protected:
	UPROPERTY(BlueprintReadOnly, Category = "Hierarchy")
	TObjectPtr<URigHierarchy> Hierarchy;
	
	UPROPERTY(EditAnywhere, Category = "Hierarchy")
	FRigHierarchySettings HierarchySettings;
	
	UPROPERTY(BlueprintReadOnly, Category = "Modules")
	FModularRigModel ModularRigModel;
	
	UPROPERTY(EditAnywhere, Category = "Modules")
	FModularRigSettings ModularRigSettings;
	
	UPROPERTY(AssetRegistrySearchable, EditAnywhere, Category = "Modules")
	FRigModuleSettings RigModuleSettings;
	
	UPROPERTY(AssetRegistrySearchable)
	EControlRigType ControlRigType;
	
	UPROPERTY(AssetRegistrySearchable)
	FName ItemTypeDisplayName = TEXT("Control Rig");
	
	/** The skeleton from import into a hierarchy */
	UPROPERTY(DuplicateTransient, AssetRegistrySearchable, EditAnywhere, Category="Control Rig")
	TSoftObjectPtr<UObject> SourceHierarchyImport;

	/** The skeleton from import into a curve */
	UPROPERTY(DuplicateTransient, AssetRegistrySearchable, EditAnywhere, Category="Control Rig")
	TSoftObjectPtr<UObject> SourceCurveImport;
	
	UPROPERTY(AssetRegistrySearchable, EditAnywhere, Category="Control Rig")
	TSoftObjectPtr<USkeletalMesh> PreviewSkeletalMesh;
	
	/** Asset searchable information module references in this rig */
	UPROPERTY(AssetRegistrySearchable)
	TArray<FModuleReferenceData> ModuleReferenceData;
	
	UPROPERTY()
	TMap<FRigElementKey, FRigElementKeyCollection> ArrayConnectionMap;
	
	UPROPERTY(BlueprintReadOnly, Category = "Influence Map")
	FRigInfluenceMapPerEvent Influences;
	
	/** Whether or not this rig has an Inversion Event */
	UPROPERTY(AssetRegistrySearchable)
	bool bSupportsInversion;

	/** Whether or not this rig has Controls on It */
	UPROPERTY(AssetRegistrySearchable)
	bool bSupportsControls;
	
	/** If set to true, this control rig has animatable controls */
	UPROPERTY(AssetRegistrySearchable)
	bool bExposesAnimatableControls;
	
	/** If set to true, multiple control rig tracks can be created for the same rig in sequencer*/
	UPROPERTY(EditAnywhere, Category="Sequencer", AssetRegistrySearchable)
	bool bAllowMultipleInstances = false;
	
	// This relates to FAssetThumbnailPool::CustomThumbnailTagName and allows
	// the thumbnail pool to show the thumbnail of the icon rather than the
	// rig itself to avoid deploying the 3D renderer.
	UPROPERTY(EditAnywhere, Category = "Hierarchy", AssetRegistrySearchable)
	FString CustomThumbnail;
	
	UPROPERTY(EditAnywhere, Category = Shapes)
	TArray<TSoftObjectPtr<UControlRigShapeLibrary>> ShapeLibraries;

	UPROPERTY()
	TArray<FControlRigCachedShapeLibraryNames> CachedShapeLibraryNames;

	UPROPERTY()
	bool bHasCachedShapeLibraryNames = false;
	
	FRigElementKeyRedirector ElementKeyRedirector;
	
	friend class UControlRigAssetFactory;
	friend class UControlRigBlueprint;
	friend class FControlRigAssetActions;
	friend class FControlRigBasicsConvertToAssetTest;
};


#undef UE_API