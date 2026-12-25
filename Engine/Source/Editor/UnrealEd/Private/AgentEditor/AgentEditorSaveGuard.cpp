// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AgentEditor/AgentEditorSaveGuard.h"

#include "Engine/Level.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/OutputDevice.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#if PLATFORM_UNIX
#include <sys/stat.h>
#endif

DEFINE_LOG_CATEGORY_STATIC(LogAgentEditorSaveGuard, Log, All);

namespace UE::AgentEditor
{
	namespace SaveGuard
	{
		static bool bEnabled = true;
		static FAutoConsoleVariableRef CVarSaveGuard(
			TEXT("AgentEditor.SaveGuard"),
			bEnabled,
			TEXT("Refuse to save over a package file that another process changed since this editor loaded or saved it."));

		struct FFileVersion
		{
			int64 Time = 0;
			int64 Size = -1;
			uint64 Inode = 0;

			bool operator==(const FFileVersion&) const = default;
		};

		static FFileVersion GetVersion(const FString& Path)
		{
			FFileVersion Version;
#if PLATFORM_UNIX
			struct stat Info;
			if (stat(TCHAR_TO_UTF8(*Path), &Info) == 0)
			{
				Version.Time = FDateTime::FromUnixTimestamp(Info.st_mtim.tv_sec).GetTicks() + Info.st_mtim.tv_nsec / 100;
				Version.Size = Info.st_size;
				Version.Inode = Info.st_ino;
			}
#else
			const FFileStatData Info = IFileManager::Get().GetStatData(*Path);
			if (Info.bIsValid)
			{
				Version.Time = Info.ModificationTime.GetTicks();
				Version.Size = Info.FileSize;
			}
#endif
			return Version;
		}

		static int64 StartTime = 0;
		static TMap<FString, FFileVersion> KnownFiles;
		static FString Conflict;
		static FCoreUObjectDelegates::FIsPackageOKToSaveDelegate EditorCheck;

		static void Remember(const FString& Filename)
		{
			const FString Path = FPaths::ConvertRelativePathToFull(Filename);
			KnownFiles.Add(Path, GetVersion(Path));
		}

		static bool HasConflict(const FString& Filename)
		{
			const FString Path = FPaths::ConvertRelativePathToFull(Filename);
			const FFileVersion OnDisk = GetVersion(Path);
			const FFileVersion* Known = KnownFiles.Find(Path);
			if (bEnabled && OnDisk.Size >= 0 && (Known ? OnDisk != *Known : OnDisk.Time > StartTime))
			{
				Conflict = FString::Printf(TEXT("%s was changed by another process after this editor loaded it. Reload it and redo the change, or save under another path. AgentEditor.SaveGuard 0 overwrites it."), *Path);
				UE_LOG(LogAgentEditorSaveGuard, Error, TEXT("%s"), *Conflict);
				return true;
			}
			return false;
		}

		static bool IsOKToSave(UPackage* Package, const FString& Filename, FOutputDevice* Error)
		{
			return !HasConflict(Filename) && (!EditorCheck.IsBound() || EditorCheck.Execute(Package, Filename, Error));
		}
	}

	void StartSaveGuard()
	{
		using namespace SaveGuard;
		StartTime = FDateTime::UtcNow().GetTicks();
		FCoreUObjectDelegates::OnEndLoadPackage.AddLambda([](const FEndLoadPackageContext& Context)
		{
			for (const UPackage* Package : Context.LoadedPackages)
			{
				if (Package && !Package->GetName().StartsWith(TEXT("/Engine/")) && !Package->HasAnyPackageFlags(PKG_CompiledIn))
				{
					const FString Filename = Package->GetLoadedPath().GetLocalFullPath();
					if (!Filename.IsEmpty())
					{
						Remember(Filename);
					}
				}
			}
		});
		UPackage::PackageSavedWithContextEvent.AddLambda([](const FString& Filename, UPackage*, FObjectPostSaveContext)
		{
			Remember(Filename);
		});
		EditorCheck = FCoreUObjectDelegates::IsPackageOKToSaveDelegate;
		FCoreUObjectDelegates::IsPackageOKToSaveDelegate.BindStatic(&IsOKToSave);
	}

	bool CanSaveLevel(const ULevel& Level, const FString& PackageName)
	{
		TArray<FString> Filenames;
		auto AddPackage = [&Filenames](const FString& Name, const FString& Extension)
		{
			FString Filename;
			if (FPackageName::TryConvertLongPackageNameToFilename(Name, Filename, Extension))
			{
				Filenames.Add(MoveTemp(Filename));
			}
		};

		AddPackage(PackageName, FPackageName::GetMapPackageExtension());
		if (PackageName == Level.GetPackage()->GetName())
		{
			for (UPackage* Package : Level.GetLoadedExternalObjectPackages())
			{
				if (Package->IsDirty() || Package->HasAnyPackageFlags(PKG_NewlyCreated) || UPackage::IsEmptyPackage(Package))
				{
					AddPackage(Package->GetName(), FPackageName::GetAssetPackageExtension());
				}
			}
		}
		else
		{
			for (const FString& Path : ULevel::GetExternalObjectsPaths(PackageName))
			{
				IFileManager::Get().FindFilesRecursive(Filenames, *FPackageName::LongPackageNameToFilename(Path), *(TEXT("*") + FPackageName::GetAssetPackageExtension()), true, false, false);
			}
		}
		return !Filenames.ContainsByPredicate(&SaveGuard::HasConflict);
	}

	FString ConsumeSaveConflict()
	{
		return MoveTemp(SaveGuard::Conflict);
	}
}
