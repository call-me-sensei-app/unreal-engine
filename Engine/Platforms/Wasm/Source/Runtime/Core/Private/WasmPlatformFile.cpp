// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The physical file layer on Wasm is Unix's POSIX implementation, compiled here:
// WasmFS provides open, pread, pwrite, fstat, mkdir, opendir and a copying mmap. Case-insensitive lookups are done by WasmFS's
// icase backend (WasmStartup.cpp), not by the Unix layer's mapper, so the Unix mapper stays off.

#include "WasmPlatformFile.h"

// The Unix file layer's tunables (defined in UnixPlatformMemory.cpp on Unix): no exclusive locks (one process per page) and
// no file-mapping cache (WasmFS copies on mmap)
bool GAllowExclusiveLockOnWrite = false;
int32 CORE_API GMaxNumberFileMappingCache = 0;

#if defined(UE_WASM_MINIMAL_FS) && UE_WASM_MINIMAL_FS

namespace UE::Wasm::Private
{
	/**
	 * Minimal-FS physical platform file for -sFILESYSTEM=0 builds.
	 * Emscripten's no-filesystem stubs return 0/ENOSYS for POSIX open(), which UnixPlatformFile mistakes for fd 0 (stdin),
	 * crashing inside fd_write(0). Returning clean negative/null results avoids POSIX syscalls altogether.
	 */
	class FWasmNullPlatformFile final : public IPhysicalPlatformFile
	{
	public:
		using IPhysicalPlatformFile::OpenRead;
		using IPhysicalPlatformFile::OpenWrite;
		virtual bool Initialize(IPlatformFile* Inner, const TCHAR* CmdLine) override { return true; }
		virtual IPlatformFile* GetLowerLevel() override { return nullptr; }
		virtual void SetLowerLevel(IPlatformFile* NewLowerLevel) override {}
		virtual const TCHAR* GetName() const override { return TEXT("PhysicalFile"); }
		virtual bool FileExists(const TCHAR* Filename) override { return false; }
		virtual int64 FileSize(const TCHAR* Filename) override { return -1; }
		virtual bool DeleteFile(const TCHAR* Filename) override { return false; }
		virtual bool IsReadOnly(const TCHAR* Filename) override { return true; }
		virtual bool MoveFile(const TCHAR* To, const TCHAR* From) override { return false; }
		virtual bool SetReadOnly(const TCHAR* Filename, bool bNewReadOnlyValue) override { return false; }
		virtual FDateTime GetTimeStamp(const TCHAR* Filename) override { return FDateTime::MinValue(); }
		virtual void SetTimeStamp(const TCHAR* Filename, FDateTime DateTime) override {}
		virtual FDateTime GetAccessTimeStamp(const TCHAR* Filename) override { return FDateTime::MinValue(); }
		virtual FString GetFilenameOnDisk(const TCHAR* Filename) override { return Filename ? FString(Filename) : FString(); }
		virtual IFileHandle* OpenRead(const TCHAR* Filename, bool bAllowWrite = false) override { return nullptr; }
		virtual IFileHandle* OpenWrite(const TCHAR* Filename, bool bAppend = false, bool bAllowRead = false) override { return nullptr; }
		virtual bool DirectoryExists(const TCHAR* Directory) override { return false; }
		virtual bool CreateDirectory(const TCHAR* Directory) override { return false; }
		virtual bool DeleteDirectory(const TCHAR* Directory) override { return false; }
		virtual FFileStatData GetStatData(const TCHAR* FilenameOrDirectory) override { return FFileStatData(); }
		virtual bool IterateDirectory(const TCHAR* Directory, FDirectoryVisitor& Visitor) override { return false; }
		virtual bool IterateDirectoryStat(const TCHAR* Directory, FDirectoryStatVisitor& Visitor) override { return false; }
	};
}

IPlatformFile& IPlatformFile::GetPlatformPhysical()
{
	static UE::Wasm::Private::FWasmNullPlatformFile Singleton;
	return Singleton;
}

#else

#define UNIX_PLATFORM_FILE_SPEEDUP_FILE_OPERATIONS 1
#include <atomic>
#include <time.h>
typedef time_t __time_t; // the Unix file uses glibc's name for time_t (musl has none)
#include "Unix/UnixPlatformFile.cpp"

namespace UE::Wasm::Private
{
	/**
	 * The physical file layer of the web: Unix's, except that <Project>/Saved/Paks reads as an empty folder (ISEC-11867). The
	 * engine's start-up scan mounts every pak in that folder in every configuration (FPakPlatformFile::GetPakFolders), and on the
	 * web Saved is the origin's browser storage (OPFS, or memory), which any script on the origin can write: a pak put there would
	 * override the game's content on every later visit. The scan lists the folder through IterateDirectory(Stat), so it finds
	 * nothing there; a pak the game itself mounts by its path (FCoreDelegates::MountPak) still mounts, and no file is changed
	 */
	class FWasmPlatformFile final : public FUnixPlatformFile
	{
	public:
		using FUnixPlatformFile::IterateDirectory;
		using FUnixPlatformFile::IterateDirectoryStat;

		virtual bool IterateDirectory(const TCHAR* Directory, FDirectoryVisitor& Visitor) override
		{
			return IsSavedPaks(Directory) || FUnixPlatformFile::IterateDirectory(Directory, Visitor);
		}

		virtual bool IterateDirectoryStat(const TCHAR* Directory, FDirectoryStatVisitor& Visitor) override
		{
			return IsSavedPaks(Directory) || FUnixPlatformFile::IterateDirectoryStat(Directory, Visitor);
		}

	private:
		/** A folder at or below <Project>/Saved/Paks (full paths, '..' collapsed, case folded as WasmFS's icase backend folds it) */
		static bool IsSavedPaks(const TCHAR* Directory)
		{
			// a folder without "Paks" in its path is never below Saved/Paks; checked first, so the directory walks before the
			// command line is final (a -CmdLineFile search) never fix FPaths::ProjectSavedDir's cached path early
			if (Directory == nullptr || FCString::Stristr(Directory, TEXT("Paks")) == nullptr)
			{
				return false;
			}
			const FString Folder = Canonical(Directory);
			const FString SavedPaks = Canonical(*(FPaths::ProjectSavedDir() / TEXT("Paks")));
			const bool bHidden = Folder.Equals(SavedPaks, ESearchCase::IgnoreCase) || Folder.StartsWith(SavedPaks + TEXT("/"), ESearchCase::IgnoreCase);
			if (bHidden)
			{
				static std::atomic<bool> bSaid = false;
				if (!bSaid.exchange(true))
				{
					printf("LogWasm: Display: %s is not scanned for paks on the web (browser storage any script of the origin can write)\n", TCHAR_TO_UTF8(*SavedPaks));
				}
			}
			return bHidden;
		}

		static FString Canonical(const TCHAR* Path)
		{
			FString Full = FPaths::ConvertRelativePathToFull(FString(Path));
			FPaths::RemoveDuplicateSlashes(Full);
			while (Full.Len() > 1 && Full.EndsWith(TEXT("/")))
			{
				Full.LeftChopInline(1);
			}
			return Full;
		}
	};
}

IPlatformFile& IPlatformFile::GetPlatformPhysical()
{
	static UE::Wasm::Private::FWasmPlatformFile Singleton;
	return Singleton;
}

#endif
