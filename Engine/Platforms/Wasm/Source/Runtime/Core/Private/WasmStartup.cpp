// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// WasmFS mounts for the Wasm build.

#include "WasmStartup.h"
#include "WasmFetchBackend.h"
#include "Containers/StringConv.h"
#include "Containers/UnrealString.h"
#include <emscripten/emscripten.h>
#if !UE_WASM_MINIMAL_FS
#include <emscripten/wasmfs.h>
#endif
#if !UE_WASM_NO_PTHREAD
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#endif
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <map>
#include <set>
#include <vector>
#include <atomic>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>

EM_JS(int, WasmStartup_IsNode, (), {
	return (typeof process === "object" && typeof process.versions === "object" && typeof process.versions.node === "string") ? 1 : 0;
});

EM_JS(void, WasmStartup_ExitNode, (int Code), {
	process.exit(Code);
});

// UE 5.9: the end of a browser run, on the main thread. _Exit (or emscripten_force_exit) on a pthread ends in
// exitRuntime there, which runs every C++ static destructor while the engine's other threads still run (use-after-free:
// table index out of bounds in the log thread, unaligned accesses in WebGPU releases, emmalloc asserts, "Re-entrant call
// to exitRuntime()"). Stop every pthread first, then tell the page (onExit), as proc_exit does, and leave the runtime up.
// The exit line is printed here, on the main thread, before ABORT: printed on a pthread it reaches this thread as a
// message, and once ABORT is set the runtime drops it ("user callback triggered after runtime exited"), so the page
// never saw HARNESS EXIT
EM_JS(void, WasmStartup_ExitWeb, (int Code), {
	out("HARNESS EXIT " + Code);
	if (typeof EXITSTATUS !== "undefined") EXITSTATUS = Code;
	if (typeof PThread !== "undefined") PThread.terminateAllThreads();
	ABORT = true;
	if (typeof Module !== "undefined" && Module["onExit"]) Module["onExit"](Code);
});

// The manifest as "path\turl\n" lines (an empty string when the page passed none). The caller frees the result.
// Returns the address as a double (a Number holds any heap address below 2^53): on wasm64 an EM_JS pointer result would have to
// be a BigInt
EM_JS(double, WasmStartup_GetManifestAddress, (), {
	var Entries = (typeof Module !== "undefined" && Module["wasmManifest"]) ? Module["wasmManifest"] : [];
	var Text = "";
	for (var Index = 0; Index < Entries.length; ++Index) {
		var Entry = Entries[Index];
		if (Entry && Entry.path && Entry.url) {
			Text += Entry.path + "\t" + new URL(Entry.url, (typeof location !== "undefined") ? location.href : "http://localhost/").href + (Entry.late ? "\tlate" : "") + "\n";
		}
	}
	return stringToNewUTF8(Text);
});

// Where Saved lives: 0 OPFS, 1 memory (?saved=memory), 2 memory (iOS), 3 memory (the browser refused OPFS: the page's check,
// wasm-compat.js opfs(), set ueSavedInMemory, e.g. in a private window). OPFS needs a proxy pthread, and WebKit copies the
// module's data and table into each pthread, which iOS's tab memory limit cannot afford. ?saved=opfs keeps OPFS on iOS
// ?saved= is a diagnostic switch of the link, read only where the page lets a link pass any argument (<meta name="ue-query-args"
// content="all">, which UAT writes in Development) or on the web harness's own run (window.__ueHarnessRun, set by run_page.py
// before the page's scripts). That is the page's own rule (index.html ueDiagnostics) in every build configuration, so the page's
// OPFS check (wasm-compat.js) and the engine agree on where Saved lives, and a link cannot move a player's saves to memory
// (ISEC-11867)
EM_JS(int, WasmStartup_SavedMode, (), {
	var Meta = (typeof document !== "undefined") ? document.querySelector("meta[name=ue-query-args]") : null;
	var bLinkCounts = (Meta !== null && Meta.content === "all") || (typeof globalThis !== "undefined" && globalThis["__ueHarnessRun"] === true);
	var Query = (bLinkCounts && typeof location !== "undefined") ? new URLSearchParams(location.search).get("saved") : null;
	if (Query === "memory") { return 1; }
	if (typeof globalThis !== "undefined" && globalThis["ueSavedInMemory"] === true) { return 3; }
	if (Query === "opfs") { return 0; }
	if (typeof navigator === "undefined") { return 0; }
	var Agent = navigator.userAgent || "";
	// iPadOS asks for desktop pages as a Mac with touch
	return (/iPhone|iPad|iPod/.test(Agent) || (/Macintosh/.test(Agent) && navigator.maxTouchPoints > 1)) ? 2 : 0;
});

// Where a pthread's log lines must go to reach the page's console (FWasmStartup::IsWorkerLogOnMainThread): 1 the browser main
// thread, 0 the Worker's own console. A Worker's console output is not in the page's console on WebKit (Safari, every iOS browser,
// WKWebView: Web Inspector lists each Worker's console apart, and a WKWebView's console hook runs in the page only, UE-411515),
// while Chromium and Firefox show it there. No feature test can see where a Worker's console goes, so this asks for the engine
// that does not show it by its constant navigator.vendor ("Apple Computer, Inc." in every WebKit browser, also with another
// browser's User-Agent; "Google Inc." in Chromium, also emulating an iPhone's User-Agent; "" in Firefox), not by the User-Agent,
// which a desktop browser's device emulation and an iPad asking for desktop pages change. ?workerlog=page|worker (or the page's
// Module.ueWorkerLog) decides instead. The choice is left on the page as globalThis.ueWorkerLog ('page' or 'worker')
EM_JS(int, WasmStartup_WorkerLogRoute, (), {
	var Asked = (typeof Module !== "undefined" && Module["ueWorkerLog"]) ? String(Module["ueWorkerLog"])
		: ((typeof location !== "undefined") ? new URLSearchParams(location.search).get("workerlog") : null);
	var Page = Asked === "page" ? true : Asked === "worker" ? false
		: (typeof navigator !== "undefined" && navigator.vendor === "Apple Computer, Inc.");
	if (typeof globalThis !== "undefined") { globalThis["ueWorkerLog"] = Page ? "page" : "worker"; }
	return Page ? 1 : 0;
});

namespace
{
	/** Set once by MountFileSystems, before the engine starts */
	bool GSavedOnOpfs = false;

	/** Set once by MountFileSystems, before the engine logs; read by LocalPrint on every thread */
	std::atomic<bool> GWorkerLogOnMainThread{false};

	/** WasmStartup_WorkerLogRoute on the browser main thread (a pthread has neither the page's navigator nor its Module) */
	int32 WorkerLogRouteFromMainThread()
	{
#if UE_WASM_NO_PTHREAD
		return 0;
#else
		if (emscripten_is_main_runtime_thread())
		{
			return WasmStartup_WorkerLogRoute();
		}
		int Result = 0;
		emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Arg) { *static_cast<int*>(Arg) = WasmStartup_WorkerLogRoute(); }, &Result);
		return Result;
#endif
	}

	char* WasmStartup_GetManifest()
	{
		return reinterpret_cast<char*>(static_cast<UPTRINT>(WasmStartup_GetManifestAddress()));
	}

	/** Runs WasmStartup_GetManifest on the browser main thread, where the page's Module object lives (main() runs on a worker) */
	char* GetManifestFromMainThread()
	{
#if UE_WASM_NO_PTHREAD
		return WasmStartup_GetManifest();
#else
		if (emscripten_is_main_runtime_thread())
		{
			return WasmStartup_GetManifest();
		}
		char* Result = nullptr;
		emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Arg) { *static_cast<char**>(Arg) = WasmStartup_GetManifest(); }, &Result);
		return Result;
#endif
	}

	/** WasmStartup_SavedMode on the browser main thread (a pthread's location is its Worker script) */
	int32 SavedModeFromMainThread()
	{
#if UE_WASM_NO_PTHREAD
		return WasmStartup_SavedMode();
#else
		if (emscripten_is_main_runtime_thread())
		{
			return WasmStartup_SavedMode();
		}
		int Result = 0;
		emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Arg) { *static_cast<int*>(Arg) = WasmStartup_SavedMode(); }, &Result);
		return Result;
#endif
	}

	/** The manifest's fetch-backed files: lower-case path -> absolute URL (written once, before the engine starts) */
	std::map<std::string, std::string>& FetchUrls()
	{
		static std::map<std::string, std::string> Urls;
		return Urls;
	}

	std::string Lower(std::string Text)
	{
		for (char& Char : Text)
		{
			Char = (Char >= 'A' && Char <= 'Z') ? char(Char - 'A' + 'a') : Char;
		}
		return Text;
	}

	/** %XX -> byte. The manifest's URLs come from URL.href, which percent-encodes a path's spaces and other characters */
	std::string PercentDecode(const std::string& Text)
	{
		auto Hex = [](char Char) -> int
		{
			return (Char >= '0' && Char <= '9') ? Char - '0' : (Char >= 'a' && Char <= 'f') ? Char - 'a' + 10 : (Char >= 'A' && Char <= 'F') ? Char - 'A' + 10 : -1;
		};
		std::string Result;
		Result.reserve(Text.size());
		for (size_t Index = 0; Index < Text.size(); ++Index)
		{
			if (Text[Index] == '%' && Index + 2 < Text.size() && Hex(Text[Index + 1]) >= 0 && Hex(Text[Index + 2]) >= 0)
			{
				Result += char(Hex(Text[Index + 1]) * 16 + Hex(Text[Index + 2]));
				Index += 2;
			}
			else
			{
				Result += Text[Index];
			}
		}
		return Result;
	}

	/** Url without its last Count '/'-separated components ('/' is never percent-encoded, so this works on the encoded URL) */
	std::string DropUrlComponents(const std::string& Url, size_t Count)
	{
		size_t End = Url.size();
		for (; Count > 0 && End != std::string::npos && End > 0; --Count)
		{
			End = Url.rfind('/', End - 1);
		}
		return (End == std::string::npos) ? std::string() : Url.substr(0, End);
	}

	/** mkdir -p over the default (memory) backend, for every component below Path's last one */
	bool MakeParents(const std::string& Path)
	{
		for (size_t Slash = Path.find('/', 1); Slash != std::string::npos; Slash = Path.find('/', Slash + 1))
		{
			const std::string Parent = Path.substr(0, Slash);
			if (mkdir(Parent.c_str(), 0777) != 0 && errno != EEXIST)
			{
				printf("LogWasm: Error: mkdir %s failed (errno %d)\n", Parent.c_str(), errno);
				return false;
			}
		}
		return true;
	}

#if !UE_WASM_MINIMAL_FS
	/** A fetch backend read on the page's IO worker (no pthread), or WasmFS's own (a pthread each) when the worker did not start */
	backend_t CreateFetchBackend(const std::string& Url, uint32 ChunkSize)
	{
		backend_t Backend = UE::WasmFetchBackend::Create(Url.c_str(), ChunkSize);
		return Backend ? Backend : wasmfs_create_fetch_backend(Url.c_str(), ChunkSize);
	}
#endif
}

bool FWasmStartup::IsNode()
{
	return WasmStartup_IsNode() != 0;
}

bool FWasmStartup::IsSavedOnOpfs()
{
	return GSavedOnOpfs;
}

bool FWasmStartup::IsWorkerLogOnMainThread()
{
	return GWorkerLogOnMainThread.load(std::memory_order_relaxed);
}

bool FWasmStartup::GetFetchUrl(const TCHAR* Path, FString& OutUrl)
{
	const auto Found = FetchUrls().find(Lower(std::string(TCHAR_TO_UTF8(Path))));
	if (Found == FetchUrls().end())
	{
		return false;
	}
	OutUrl = UTF8_TO_TCHAR(Found->second.c_str());
	return true;
}

bool FWasmStartup::MountFileSystems(const ANSICHAR* ProjectName)
{
#if UE_WASM_MINIMAL_FS
	(void)ProjectName;
	return true;
#else
	// First, before anything logs: the route of the pthreads' log lines (main() runs on a pthread, so the browser main thread is
	// free to answer). Node keeps emscripten_out on every thread (FWasmPlatformMisc::LocalPrint)
	if (!IsNode())
	{
		GWorkerLogOnMainThread.store(WorkerLogRouteFromMainThread() != 0, std::memory_order_relaxed);
	}

	bool bOk = true;
	const std::string Project = std::string("/") + ProjectName;
	const std::string Saved = Project + "/Saved";

	// The manifest first. A directory holding manifest files is a fetch directory, and a fetch directory
	// must exist before anything is created below it. Before, /<Project> became a memory directory for Saved, so a file directly
	// in /<Project> (<Game>.uproject) could not mount, and a directory's files had to come before its subdirectories.
	// Now: fetch directories first (roots, then fallback directories shallowest first), then Saved, then the files.
	char* Manifest = IsNode() ? nullptr : GetManifestFromMainThread();
	struct FEntry
	{
		std::string Path;
		std::string Directory;
		bool bRooted = false;
		// A manifest entry with "late": true (containers read mostly after interactive, pakchunk1+)
		// gets its own fetch backend with small chunks: with the root's 1 MiB chunks, boot reads of 0.46 MB in pakchunk1 fetched
		// about 3 MB. One backend (one proxy Worker) per late file, so keep the late files few.
		bool bLate = false;
		std::string Url;
	};
	// Each fetch backend starts its own ProxyWorker pthread, and one backend per manifest
	// directory meant 2,672 Workers for a loose stage: Chrome stalled after about 76 and main() hung in ProxyWorker's
	// constructor. A fetch directory gives its children <base URL>/<relative path> (emscripten's fetch_backend.cpp,
	// FetchDirectory::insertDirectory/insertDataFile), so one backend per top-level directory (/Engine, /<Project>) serves
	// every file whose URL is <base>/<path below it>; only files that break that rule get a backend per directory.
	// Note: the backend requests <base>//<path> (it joins with '/' and child paths start with '/'); hosts must accept it.
	std::vector<FEntry> Entries;
	std::map<std::string, std::string> RootUrls;      // "/Engine" -> "<origin>/<stage>/Engine"
	std::map<std::string, std::string> DirectoryUrls; // fallback: one backend per directory
	for (char* Line = Manifest; Line && *Line;)
	{
		char* End = strchr(Line, '\n');
		if (End)
		{
			*End = 0;
		}
		char* Tab = strchr(Line, '\t');
		if (Tab)
		{
			*Tab = 0;
			const std::string Path = Line;
			char* Flags = strchr(Tab + 1, '\t');
			const bool bLate = Flags && strcmp(Flags + 1, "late") == 0;
			if (Flags)
			{
				*Flags = 0;
			}
			const std::string Url = Tab + 1;
			// URL.href percent-encodes the path (a space is %20), so compare file and directory names
			// against the decoded URL; the URLs themselves stay encoded (the fetch backend joins raw child names to its base).
			// A raw '#', '?' or '%' would change the meaning of that joined URL, so paths with them are still not mounted
			const std::string DecodedUrl = PercentDecode(Url);
			const size_t PathSlash = Path.rfind('/');
			const size_t UrlSlash = Url.rfind('/');
			bool bValid = PathSlash != std::string::npos && PathSlash > 0 && UrlSlash != std::string::npos
				&& Path.find_first_of("#?%") == std::string::npos
				&& PercentDecode(Url.substr(UrlSlash + 1)) == Path.substr(PathSlash + 1);
			if (bValid)
			{
				FEntry Entry{ Path, Path.substr(0, PathSlash), false, bLate, Url };
				// Under a root: the URL ends with "/<path below the root>", and the root's base URL is what comes before
				const size_t RootSlash = Path.find('/', 1);
				const std::string Below = Path.substr(RootSlash + 1);
				if (RootSlash != std::string::npos && DecodedUrl.size() > Below.size() + 1
					&& DecodedUrl.compare(DecodedUrl.size() - Below.size() - 1, std::string::npos, "/" + Below) == 0)
				{
					const std::string Root = Path.substr(0, RootSlash);
					const std::string Base = DropUrlComponents(Url, std::count(Below.begin(), Below.end(), '/') + 1);
					Entry.bRooted = RootUrls.emplace(Root, Base).first->second == Base;
				}
				if (!Entry.bRooted)
				{
					const std::string UrlDirectory = Url.substr(0, UrlSlash);
					bValid = DirectoryUrls.emplace(Entry.Directory, UrlDirectory).first->second == UrlDirectory;
				}
				if (bValid)
				{
					Entries.push_back(std::move(Entry));
				}
			}
			if (!bValid)
			{
				printf("LogWasm: Error: could not mount %s from %s (a manifest directory maps to one URL directory and keeps file names)\n", Path.c_str(), Url.c_str());
				bOk = false;
			}
		}
		Line = End ? End + 1 : nullptr;
	}
	free(Manifest);

	std::set<std::string> Created;
	auto CreateFetchDirectory = [&bOk, &Created](const std::string& Directory, const std::string& Url)
	{
		backend_t Fetch = MakeParents(Directory) ? CreateFetchBackend(Url, 1024 * 1024) : nullptr;
		if (Fetch && wasmfs_create_directory(Directory.c_str(), 0777, Fetch) == 0)
		{
			Created.insert(Directory);
		}
		else
		{
			printf("LogWasm: Error: could not create the fetch directory %s for %s (errno %d)\n", Directory.c_str(), Url.c_str(), errno);
			bOk = false;
		}
	};
	for (const auto& [Root, Base] : RootUrls)
	{
		CreateFetchDirectory(Root, Base);
	}
	// Every directory below a fetch root is a fetch directory, and writing a file there fails (EROFS; WasmFS's own fetch backend,
	// the fallback, aborts: "ProxiedAsyncJSImplFile setSize" is unreachable in emscripten 6.0.10). The engine writes below /Engine
	// for programs (Engine/Programs/<Name>/Saved: logs) and may write <Root>/Saved and <Root>/Intermediate: those are memory
	// directories unless the manifest has files there. /<Project>/Saved is OPFS (below). Writes anywhere else below a root fail.
	for (const auto& [Root, Base] : RootUrls)
	{
		for (const std::string& Writable : { Root + "/Saved", Root + "/Intermediate", Root + "/Programs" })
		{
			const bool bInManifest = std::any_of(Entries.begin(), Entries.end(),
				[&Writable](const FEntry& Entry) { return Entry.Path.compare(0, Writable.size() + 1, Writable + "/") == 0; });
			if (Writable == Saved || bInManifest || (Writable == Root + "/Programs" && Root != "/Engine"))
			{
				continue;
			}
			if (wasmfs_create_directory(Writable.c_str(), 0777, wasmfs_create_memory_backend()) != 0)
			{
				printf("LogWasm: Error: could not create the memory directory %s (errno %d)\n", Writable.c_str(), errno);
				bOk = false;
			}
		}
	}
	// Fallback directories shallowest first (a directory's backend must exist before anything below it)
	std::vector<std::pair<std::string, std::string>> Directories(DirectoryUrls.begin(), DirectoryUrls.end());
	std::stable_sort(Directories.begin(), Directories.end(), [](const auto& A, const auto& B)
		{ return std::count(A.first.begin(), A.first.end(), '/') < std::count(B.first.begin(), B.first.end(), '/'); });
	for (const auto& [Directory, UrlDirectory] : Directories)
	{
		CreateFetchDirectory(Directory, UrlDirectory);
	}

	if (!MakeParents(Saved))
	{
		return false;
	}
	const int32 SavedMode = IsNode() ? 0 : SavedModeFromMainThread();
	const bool bSavedInMemory = SavedMode != 0;
	if (IsNode())
	{
		if (mkdir(Saved.c_str(), 0777) != 0 && errno != EEXIST)
		{
			printf("LogWasm: Error: mkdir %s failed (errno %d)\n", Saved.c_str(), errno);
			bOk = false;
		}
	}
	else if (bSavedInMemory)
	{
		// Case-insensitive like the OPFS mount
		if (wasmfs_create_directory(Saved.c_str(), 0777, wasmfs_create_icase_backend(wasmfs_create_memory_backend())) != 0)
		{
			printf("LogWasm: Error: could not create the memory directory %s (errno %d)\n", Saved.c_str(), errno);
			bOk = false;
		}
	}
	else
	{
		backend_t Opfs = wasmfs_create_opfs_backend();
		backend_t Backend = Opfs ? wasmfs_create_icase_backend(Opfs) : nullptr;
		const int Result = Backend ? wasmfs_create_directory(Saved.c_str(), 0777, Backend) : -1;
		if (Result != 0)
		{
			printf("LogWasm: Error: could not mount OPFS at %s (backend %p, result %d, errno %d); saving to memory\n", Saved.c_str(), (void*)Backend, Result, errno);
			mkdir(Saved.c_str(), 0777);
			bOk = false;
		}
		GSavedOnOpfs = Result == 0;
	}

	int Mounted = 0;
	for (const FEntry& Entry : Entries)
	{
		const std::string Root = Entry.Path.substr(0, Entry.Path.find('/', 1));
		if (!Created.count(Entry.bRooted ? Root : Entry.Directory))
		{
			continue;
		}
		int Fd = -1;
		const bool bShaderArchive = Entry.Path.size() > 16 && Entry.Path.compare(Entry.Path.size() - 16, 16, ".ushaderbytecode") == 0;
		if (Entry.bLate || bShaderArchive)
		{
			// A file of its own backend: the backend's base URL is the file's URL (a fetch file at the backend's root reads
			// <base>). Loose shader archives use 128 KiB chunks so on-demand shader misses pull minimal bytes into JS memory.
			const uint32 ChunkBytes = bShaderArchive ? (128 * 1024) : (256 * 1024);
			backend_t Late = MakeParents(Entry.Path) ? CreateFetchBackend(Entry.Url, ChunkBytes) : nullptr;
			Fd = Late ? wasmfs_create_file(Entry.Path.c_str(), 0444, Late) : -1;
		}
		else
		{
			// Below a root, mkdir -p creates fetch subdirectories that share the root's backend
			Fd = (!Entry.bRooted || MakeParents(Entry.Path)) ? open(Entry.Path.c_str(), O_CREAT | O_RDONLY, 0444) : -1;
		}
		if (Fd >= 0)
		{
			close(Fd);
			++Mounted;
			// The URL of each fetch-backed file, for IoStore range reads (GetFetchUrl)
			FetchUrls()[Lower(Entry.Path)] = Entry.Url;
		}
		else
		{
			printf("LogWasm: Error: could not mount %s (errno %d)\n", Entry.Path.c_str(), errno);
			bOk = false;
		}
	}
	printf("LogWasm: Display: file systems: %s on %s, %d fetch-backed files\n", Saved.c_str(), IsNode() ? "memory (node)" : SavedMode == 1 ? "memory (?saved=memory)" : SavedMode == 2 ? "memory (iOS; ?saved=opfs for OPFS)" : SavedMode == 3 ? "memory (the browser refused OPFS)" : "OPFS", Mounted);
	return bOk;
#endif
}

void FWasmStartup::ExitProcess(int32 ExitCode)
{
	fflush(stdout);
	fflush(stderr);
	if (IsNode())
	{
		printf("HARNESS EXIT %d\n", ExitCode);
		fflush(stdout);
#if UE_WASM_NO_PTHREAD
		WasmStartup_ExitNode(ExitCode);
#else
		// _Exit on a worker ends only that worker in Node: end the process from the main thread
		static int32 Code;
		Code = ExitCode;
		emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Arg) { WasmStartup_ExitNode(*static_cast<int32*>(Arg)); }, &Code);
#endif
	}
#if UE_WASM_NO_PTHREAD
	else
	{
		WasmStartup_ExitWeb(ExitCode);
	}
#else
	else if (emscripten_is_main_runtime_thread())
	{
		WasmStartup_ExitWeb(ExitCode);
	}
	else
	{
		// the main thread ends this pthread too (terminateAllThreads), so the call does not return
		static int32 WebCode;
		WebCode = ExitCode;
		emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
			[](void* Arg) { WasmStartup_ExitWeb(*static_cast<int32*>(Arg)); }, &WebCode);
	}
#endif
	_Exit(ExitCode);
}
