// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "WasmFetchBackend.h"
#if !UE_WASM_MINIMAL_FS
#include "WasmIoWorker.h"
#include <errno.h>
#include <atomic>
#include <memory>
#include <string>

// WasmFS's backend classes (emscripten system/lib, on Core's include path for Wasm: UEBuildWasm.cs); written against 6.0.10
THIRD_PARTY_INCLUDES_START
#include "wasmfs/backend.h"
#include "wasmfs/memory_backend.h"
#include "wasmfs/wasmfs.h"
THIRD_PARTY_INCLUDES_END

namespace UE::WasmFetchBackend
{
	namespace
	{
		class FBackend : public wasmfs::Backend
		{
		public:
			FBackend(const char* InBaseUrl, uint32 InChunkSize) : BaseUrl(InBaseUrl), ChunkSize(InChunkSize) {}

			std::shared_ptr<wasmfs::DataFile> createFile(mode_t Mode) override;
			std::shared_ptr<wasmfs::Directory> createDirectory(mode_t Mode) override;
			std::shared_ptr<wasmfs::Symlink> createSymlink(std::string Target) override
			{
				return std::make_shared<wasmfs::MemorySymlink>(Target, this);
			}

			const std::string BaseUrl;
			const uint32 ChunkSize;
		};

		class FFile : public wasmfs::DataFile
		{
		public:
			FFile(mode_t Mode, FBackend* Backend, std::string InUrl) : DataFile(Mode, Backend), Url(std::move(InUrl)), ChunkSize(Backend->ChunkSize) {}

		private:
			int open(wasmfs::oflags_t) override { return 0; }
			int close() override { return 0; }
			ssize_t read(uint8_t* Buffer, size_t Length, off_t Offset) override
			{
				return (Offset < 0 || Length == 0) ? 0 : ssize_t(UE::WasmIoWorker::ReadFile(Url.c_str(), ChunkSize, uint64(Offset), uint64(Length), Buffer));
			}
			// Read-only: a write fails like any failed write (WasmFS's fetch backend ended the calling thread)
			ssize_t write(const uint8_t*, size_t, off_t) override { return -EROFS; }
			int setSize(off_t) override { return -EROFS; }
			int flush() override { return 0; }
			off_t getSize() override
			{
				// The files do not change, so one answer serves every stat after it
				if (Size.load() < 0)
				{
					const int64 Fetched = UE::WasmIoWorker::FileSize(Url.c_str(), ChunkSize);
					// (a failed size is a negative errno, which stat passes on, and is asked again; 0 is an empty file)
					if (Fetched >= 0)
					{
						Size.store(Fetched);
					}
					return off_t(Fetched);
				}
				return off_t(Size.load());
			}

			const std::string Url;
			const uint32 ChunkSize;
			std::atomic<int64> Size{-1};
		};

		/** A memory directory whose new files and directories are fetched from its URL */
		class FDirectory : public wasmfs::MemoryDirectory
		{
		public:
			FDirectory(mode_t Mode, FBackend* Backend, std::string InUrl) : MemoryDirectory(Mode, Backend), Url(std::move(InUrl)) {}

		private:
			std::shared_ptr<wasmfs::DataFile> insertDataFile(const std::string& Name, mode_t Mode) override
			{
				auto Child = std::make_shared<FFile>(Mode, static_cast<FBackend*>(getBackend()), Url + "/" + Name);
				insertChild(Name, Child);
				return Child;
			}
			std::shared_ptr<wasmfs::Directory> insertDirectory(const std::string& Name, mode_t Mode) override
			{
				auto Child = std::make_shared<FDirectory>(Mode, static_cast<FBackend*>(getBackend()), Url + "/" + Name);
				insertChild(Name, Child);
				return Child;
			}

			const std::string Url;
		};

		std::shared_ptr<wasmfs::DataFile> FBackend::createFile(mode_t Mode)
		{
			return std::make_shared<FFile>(Mode, this, BaseUrl);
		}

		std::shared_ptr<wasmfs::Directory> FBackend::createDirectory(mode_t Mode)
		{
			return std::make_shared<FDirectory>(Mode, this, BaseUrl);
		}
	}

	backend_t Create(const char* BaseUrl, uint32 ChunkSize)
	{
		if (!UE::WasmIoWorker::Start())
		{
			return nullptr;
		}
		return reinterpret_cast<backend_t>(wasmfs::wasmFS.addBackend(std::make_unique<FBackend>(BaseUrl ? BaseUrl : "", ChunkSize)));
	}
}
#else
namespace UE::WasmFetchBackend
{
	backend_t Create(const char*, uint32)
	{
		return nullptr;
	}
}
#endif
