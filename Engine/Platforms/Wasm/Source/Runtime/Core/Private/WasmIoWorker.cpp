// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "WasmIoWorker.h"
#include <cerrno>
#if (defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD) || (defined(UE_WASM_MINIMAL_FS) && UE_WASM_MINIMAL_FS)
namespace UE::WasmIoWorker
{
	bool Start() { return false; }
	bool FetchRanges(const void*, int32, const void*, int32*, int32*, double, double) { return false; }
	bool CheckWorkerAlive() { return true; }
	int64 ReadFile(const char*, uint32, uint64, uint64, uint8*) { return -EBADF; }
	int64 FileSize(const char*, uint32) { return -EIO; }
}
#else
#include <emscripten/emscripten.h>
#include <emscripten/em_asm.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <atomic>
#include <cstddef>
#include <cstdio>

// Runs on the browser main thread: makes the IO worker from its own source and hands it the memory and a channel name of this
// page's (a BroadcastChannel reaches every same-origin page). The worker sets *Ready to 1 once it listens. Returns the
// channel's number, 0 if the worker could not be made
EM_JS(int, WasmIoWorker_Create, (double Ready, double Lost, double Beat), {
	function IoWorkerMain() {
		var Memory = null;
		// A file read's fetch. Network failures are tagged where they happen: the browser's fetch() and body reads fail with a
		// TypeError for a network error (any browser's wording), so such an error is marked Network, and NoResponse when no
		// response came. The stall rule is the worker's, not a fetch's: while a fetch is open and counting, no byte (headers or
		// body) on ANY open fetch for IoStallMs aborts the counting ones, which then fail the same way. One clock
		// (performance.now) that every arriving byte resets, so a read that only waits (queued behind the host's other connections,
		// or held by the data cache worker) while other reads bring bytes is never stalled, and a slow read that keeps bringing
		// bytes never fails. On a page the data cache worker (sw.js) controls, a fetch counts only once its headers came: sw.js
		// answers with headers once it has the data, or holds the read for its own whole-file load, so a wait before them is
		// that load's, not the network's. (Range reads keep their own per-batch rules, StallMs and MaxBatchMs in FetchRanges; their bytes count here too.)
		var IoStallMs = 20000;
		// whether the page's data cache worker answers this worker's fetches: the page says so (a 'controlled' message, at the start
		// and on each controllerchange: Start()); a dedicated worker in Chromium has no navigator.serviceWorker to ask
		var bControlled = false;
		var OpenFetches = [];      // the open file fetches: {Counting, Stall}
		var LastByte = 0, StallTimer = 0;
		var Progress = function() { LastByte = performance.now(); };
		var Counting = function() { return OpenFetches.filter(function(F) { return F.Counting; }); };
		var WatchStall = function() {
			StallTimer = 0;
			var Watched = Counting();
			if (!Watched.length) return;
			var Quiet = performance.now() - LastByte;
			if (Quiet < IoStallMs) { StallTimer = setTimeout(WatchStall, IoStallMs - Quiet); return; }
			for (var Index = 0; Index < Watched.length; ++Index) Watched[Index].Stall();
		};
		var StartCounting = function(Open) {
			if (Open.Counting) return;
			if (!Counting().length) LastByte = performance.now();   // the clock starts with the first counting fetch
			Open.Counting = true;
			if (!StallTimer) StallTimer = setTimeout(WatchStall, Math.max(0, IoStallMs - (performance.now() - LastByte)));
		};
		var Fetch = function(Url, Init) {
			var Abort = typeof AbortController !== "undefined" ? new AbortController() : null;
			var bStalled = false, bAnswered = false, BodyFailure = null;
			var Open = { Counting: false, Stall: function() { bStalled = true; if (Abort) Abort.abort(); } };
			OpenFetches.push(Open);
			if (!bControlled) StartCounting(Open);
			var Done = function() {
				var At = OpenFetches.indexOf(Open);
				if (At >= 0) OpenFetches.splice(At, 1);
			};
			var Tag = function(Failure) {
				if (bStalled) Failure = new TypeError("Failed to fetch (no bytes for " + IoStallMs / 1000 + " s)");
				if (Failure instanceof TypeError) {
					Failure.Network = true;
					Failure.NoResponse = !bAnswered;
				}
				return Failure;
			};
			return fetch(Url, Abort ? Object.assign({}, Init || {}, { signal: Abort.signal }) : Init).then(function(Response) {
				bAnswered = true;
				Progress();
				StartCounting(Open);
				// (an HTTP error answer is whole once it came: its body, left unread, is no open fetch for the stall clock)
				if (!Response.body || !Response.ok) { Done(); return Response; }
				// the body as it arrives: each chunk is progress, and its failure is tagged as the fetch's
				var Source = Response.body.getReader();
				var Body = new ReadableStream({
					pull: async function(Controller) {
						var Part;
						try { Part = await Source.read(); } catch (Failure) { Done(); BodyFailure = Tag(Failure); throw BodyFailure; }
						if (Part.done) { Done(); Controller.close(); return; }
						Progress();
						Controller.enqueue(Part.value);
					},
					cancel: function(Reason) { Done(); return Source.cancel(Reason); }
				});
				return { ok: Response.ok, status: Response.status, type: Response.type, url: Response.url, headers: Response.headers, body: Body,
					// (the worker's own Response class; its rejection is the body's tagged failure: Chromium rejects it with a new
					// "TypeError: Failed to fetch" that has lost the cut or stall it came from)
					arrayBuffer: function() { return new self.Response(Body).arrayBuffer().catch(function(Failure) { throw BodyFailure || Tag(Failure); }); } };
			}, function(Failure) {
				Done();
				throw Tag(Failure);
			});
		};
		var Utf8 = function(Address) {
			var Bytes = new Uint8Array(Memory.buffer);
			var End = Address;
			while (Bytes[End]) ++End;
			// TextDecoder takes no view of shared memory
			return new TextDecoder().decode(Bytes.slice(Address, End));
		};
		// A whole number from a header, NaN for anything else (no regex escapes: EM_JS bodies are C string literals)
		var Whole = function(Text) { return /^[0-9]+$/.test(Text) ? parseInt(Text, 10) : NaN; };
		// Whether a Content-Range is "bytes <First>-<Last>/<total>" with the file's size as total when this worker knows it
		// (RFC 9110: the unit is case-insensitive, the positions are decimal numbers, leading zeroes allowed)
		var RangeMatches = function(Value, Url, First, Last) {
			var Parts = /^bytes +([0-9]+)-([0-9]+)[/]([0-9]+|[*])$/i.exec(Value.trim());
			if (!Parts || Whole(Parts[1]) !== First || Whole(Parts[2]) !== Last) return false;
			var Known = Files[Url] ? Files[Url].Size : undefined;
			return Parts[3] === "*" || (Whole(Parts[3]) > Last && (Known === undefined || Whole(Parts[3]) === Known));
		};
		// An un-ranged answer's first Keep bytes and the length of its whole (decoded) body, read as a stream: the rest is counted,
		// not held, so a large file's whole answer never sits in memory (a host that refuses a file's first range)
		var ReadHead = async function(Response, Keep) {
			var Head = new Uint8Array(Keep), Have = 0, Total = 0;
			if (!Response.body) return { Head: Head.subarray(0, 0), Total: 0 };
			var Reader = Response.body.getReader();
			for (;;) {
				var Part = await Reader.read();
				if (Part.done) break;
				if (Have < Keep) {
					var Take = Math.min(Keep - Have, Part.value.byteLength);
					Head.set(Part.value.subarray(0, Take), Have);
					Have += Take;
				}
				Total += Part.value.byteLength;
			}
			return { Head: Head.slice(0, Have), Total: Total };
		};
		// An un-ranged answer's bytes [Begin, End) and the length of its whole (decoded) body, read as a stream like ReadHead
		var ReadSpan = async function(Response, Begin, End) {
			var Span = new Uint8Array(Math.max(0, End - Begin)), At = 0;
			if (!Response.body) return { Span: Span.subarray(0, 0), Total: 0 };
			var Reader = Response.body.getReader();
			for (;;) {
				var Part = await Reader.read();
				if (Part.done) break;
				var From = Math.max(Begin, At), To = Math.min(End, At + Part.value.byteLength);
				if (To > From) Span.set(Part.value.subarray(From - At, To - At), From - Begin);
				At += Part.value.byteLength;
			}
			return { Span: Span, Total: At };
		};
		// A file read whole from a host that refuses ranges is kept whole up to this size, else only the chunks asked for
		var NoRangesKeepAll = 64 * 1024 * 1024;
		// A batch of range reads (WasmPlatformIoDispatcher.cpp's FRange {Url, Offset, Size, FirstDest, NumDests} and FDest
		// {Address, Size}, as doubles).
		// Ownership: the batch's memory (those arrays, the URL texts, Results, State and the read buffers) is the IoStore reader's,
		// lent to this worker from the post until State is 1; the reader frees or reuses all of it right after. So the arrays and
		// the URLs are copied here at once; a range writes its read buffers and its Results entry only while it is not settled,
		// and settles once; State is written once, by the last range to settle; and nothing of the batch is touched after that.
		// Stall limit (StallMs, the reader's Wasm.IoRangeReadStallSeconds, 20 s): when none of the batch's open ranges has had a
		// byte (headers or body) for StallMs, those ranges are settled as failed at once (they are read from their files) and their
		// fetches aborted. Settling does not wait for the abort, so every range settles even when a fetch ignores its signal, and
		// an answer that comes for a settled range is dropped before it touches anything. The clock is the batch's (monotonic), so a
		// range waiting for a connection behind the batch's other fetches while they deliver is not counted as stalled; ranges that
		// delivered keep their bytes; and the next batch has range reads as before (nothing is turned off for the session).
		// Time cap (MaxBatchMs, the reader's Wasm.IoRangeReadMaxBatchSeconds, 120 s): a batch still open that long after its start,
		// however its ranges deliver, settles its open ranges the same way. It bounds how long the reader thread (which serves every
		// container) waits on a slow link that keeps delivering; those blocks are then read from the files, over the same link.
		var DefaultRangeStallMs = 20000;
		var DefaultRangeMaxBatchMs = 120000;
		var FetchRanges = function(Request) {
			var Count = Request.NumRanges, Left = Count, bDone = false;
			var StallMs = Request.StallMs > 0 ? Request.StallMs : DefaultRangeStallMs;
			var MaxBatchMs = Request.MaxBatchMs > 0 ? Request.MaxBatchMs : DefaultRangeMaxBatchMs;
			var Done = function() {
				if (bDone) return;
				bDone = true;
				try {
					var Flag = new Int32Array(Memory.buffer, Request.State, 1);
					Atomics.store(Flag, 0, 1);
					Atomics.notify(Flag, 0);
				} catch (Failure) {
					console.error("LogIoDispatcher: Error: a range batch's state could not be written (" + Failure + "): its reader is not woken");
				}
			};
			if (!(Left > 0)) return Done();
			// The batch's own set-up (copying the ranges and the destinations) settles every range as failed if it throws, so the
			// reader is woken whatever happens before the per-range handlers exist
			var Spec, Targets, Settled;
			try {
				Spec = new Float64Array(Memory.buffer, Request.Ranges, Count * 5).slice();
				// ranges list their dests in order, so the last range's FirstDest + NumDests is the count
				var LastRange = (Count - 1) * 5;
				Targets = new Float64Array(Memory.buffer, Request.Dests, (Spec[LastRange + 3] + Spec[LastRange + 4]) * 2).slice();
				Settled = new Uint8Array(Count);
			} catch (Failure) {
				console.warn("LogIoDispatcher: a range batch could not start (" + Failure + "); its reads come from the file");
				// (Results that cannot be written either, a bad address, still end the batch: the reader reads every range whose entry
				// is not 1 from the file)
				try { new Int32Array(Memory.buffer, Request.Results, Count).fill(-1); } catch (Ignored) {}
				return Done();
			}
			var BatchStart = performance.now(), LastProgress = BatchStart, Watch = 0;
			var Aborts = [];   // each open range's AbortController (none without AbortController)
			var Readers = [];  // each range's body reader once it reads: cancelled with the stall, which needs no AbortController
			var Settle = function(Index, bOk) {
				if (Settled[Index]) return;
				Settled[Index] = 1;
				// A Results entry that cannot be written (a bad address) still counts the range as settled, so the batch always ends and
				// its reader is woken; the reader reads a range whose entry is not 1 from the file
				try {
					new Int32Array(Memory.buffer, Request.Results, Count)[Index] = bOk ? 1 : -1;
				} catch (Failure) {
					console.warn("LogIoDispatcher: range read " + Index + "'s result could not be written (" + Failure + "); its reader reads it from the file");
				}
				if (--Left === 0) {
					clearTimeout(Watch);
					Done();
				}
			};
			// Each range's own last byte (headers or body), from the batch's start. A range quiet on its own for RangeQuietMs settles as
			// failed even while its siblings deliver, so the reader thread, which waits for the whole batch and serves every container,
			// is never held longer than that by one stalled range. A range that keeps delivering, however slowly, is never cut.
			// 3 x StallMs: a range waiting for a connection behind its siblings (a browser's per-host limit, a cache lock on the same
			// file) is not counted as stalled while the batch moves, up to that bound
			var RangeQuietMs = StallMs * 3;
			var LastOwn = new Float64Array(Count).fill(LastProgress);
			// (a byte that comes before an overdue stall watch runs, when the worker's event loop ran late, counts: the range is
			// still open, and its bytes are good)
			var RangeProgress = function(Index) { LastOwn[Index] = LastProgress = performance.now(); Progress(); };
			var StallOut = function(Index, Why) {
				console.warn("LogIoDispatcher: range read " + Utf8Copy[Index] + " " + Spec[Index * 5 + 1] + "+" + Spec[Index * 5 + 2] + " ended (" + Why + "); read from the file");
				Settle(Index, false);
				// (a fetch that has no headers yet can only be cancelled through its AbortController, which every browser with WebGPU
				// has; without one the request stays open until the browser ends it, but the range is settled and nothing is written)
				if (Aborts[Index]) Aborts[Index].abort(new Error(Why));
				// the pending read ends with the cancel even where the fetch ignores its signal, so its buffer is let go
				if (Readers[Index]) { try { Readers[Index].cancel(new Error(Why)).catch(function() {}); } catch (Ignored) {} }
			};
			// One watch per batch: every open range fails once the batch was quiet for StallMs or open for MaxBatchMs, and one range
			// fails once it was quiet on its own for RangeQuietMs
			var WatchStall = function() {
				Watch = 0;
				if (Left === 0) return;
				var Now = performance.now();
				var Quiet = Now - LastProgress, Took = Now - BatchStart;
				if (Quiet >= StallMs || Took >= MaxBatchMs) {
					var Why = Quiet >= StallMs ? "no bytes in this batch for " + (StallMs / 1000) + " s" : "the batch was open for " + (MaxBatchMs / 1000) + " s";
					for (var Index = 0; Index < Count; ++Index) {
						if (!Settled[Index]) StallOut(Index, Why);
					}
					return;
				}
				var Next = Math.min(StallMs - Quiet, MaxBatchMs - Took);
				for (var Index = 0; Index < Count && Left > 0; ++Index) {
					if (Settled[Index]) continue;
					var Own = Now - LastOwn[Index];
					if (Own >= RangeQuietMs) StallOut(Index, "no bytes of its own for " + (RangeQuietMs / 1000) + " s while the batch's other ranges delivered");
					else Next = Math.min(Next, RangeQuietMs - Own);
				}
				if (Left > 0) Watch = setTimeout(WatchStall, Next);
			};
			var Utf8Copy = [];
			var Start = function(Index) {
				var Url = Utf8Copy[Index] = Utf8(Spec[Index * 5]);
				var Offset = Spec[Index * 5 + 1], Size = Spec[Index * 5 + 2], First = Spec[Index * 5 + 3], NumDests = Spec[Index * 5 + 4];
				var Abort = typeof AbortController !== "undefined" ? new AbortController() : null;
				Aborts[Index] = Abort;
				// (an open fetch of the worker's stall clock, as a file read's: its bytes keep that clock from running out for the file
				// reads that wait behind it; it is not aborted by that clock, the batch's own StallMs bounds it)
				var Close = function() { var At = OpenFetches.indexOf(Open); if (At >= 0) OpenFetches.splice(At, 1); };
				// (a range that the worker's clock finds stalled leaves that clock: the file reads after it get their own 20 s)
				var Open = { Counting: false, Stall: function() { Close(); } };
				OpenFetches.push(Open);
				if (!bControlled) StartCounting(Open);
				var Init = { headers: { "Range": "bytes=" + Offset + "-" + (Offset + Size - 1) } };
				if (Abort) Init.signal = Abort.signal;
				fetch(Url, Init).then(async function(Response) {
					Progress();
					StartCounting(Open);
					// (the stall limit settled this range while its headers came: its answer is not read)
					if (Settled[Index]) { if (Response.body) Response.body.cancel(); return null; }
					RangeProgress(Index);
					if (Response.status !== 206 || !Response.body) {
						if (Response.body) Response.body.cancel();
						throw new Error("status " + Response.status);
					}
					// A host answering another range of the same length would feed IoStore the wrong bytes: a readable Content-Range
					// must be the range asked for. An unreadable one (another origin without Access-Control-Expose-Headers) passes
					var Answered = Response.headers.get("Content-Range");
					if (Answered !== null && !RangeMatches(Answered, Url, Offset, Offset + Size - 1)) {
						Response.body.cancel();
						console.error("LogIoDispatcher: Error: range read " + Url + " asked bytes " + Offset + "-" + (Offset + Size - 1) + ", the host answered " + Answered);
						throw new Error("Content-Range " + Answered);
					}
					// Read as it arrives into a buffer of the worker's own, so each chunk counts as progress
					var Data = new Uint8Array(Size);
					var Received = 0;
					var Reader = Readers[Index] = Response.body.getReader();
					for (;;) {
						var Part = await Reader.read();
						if (Settled[Index]) { Reader.cancel(); return null; }
						if (Part.done) break;
						if (Part.value.byteLength > 0) RangeProgress(Index);
						if (Received + Part.value.byteLength > Size) throw new Error("got more than " + Size + " bytes");
						Data.set(Part.value, Received);
						Received += Part.value.byteLength;
					}
					if (Received !== Size) throw new Error("got " + Received + " of " + Size + " bytes");
					return Data;
				}).finally(Close).then(function(Data) {
					// A range already settled (by the stall limit) is the reader's again, and may be read from the file or freed: its
					// late answer writes nothing (the check and the copy run in one go, so the stall limit cannot come between them)
					if (Data === null || Settled[Index]) {
						console.warn("LogIoDispatcher: range read " + Url + " " + Offset + "+" + Size + " answered after it was read from the file: dropped, nothing written");
						return;
					}
					// the cap holds whichever runs first when the event loop ran late: this answer or the overdue watch
					if (performance.now() - BatchStart >= MaxBatchMs) {
						StallOut(Index, "the batch was open for " + (MaxBatchMs / 1000) + " s");
						return;
					}
					var Heap = new Uint8Array(Memory.buffer);
					var At = 0;
					for (var Dest = First; Dest < First + NumDests; ++Dest) {
						var DestSize = Targets[Dest * 2 + 1];
						Heap.set(Data.subarray(At, At + DestSize), Targets[Dest * 2]);
						At += DestSize;
					}
					Settle(Index, true);
				}).catch(function(Failure) {
					if (Settled[Index]) return;   // (its abort, after the stall limit settled it)
					console.warn("LogIoDispatcher: range read " + Url + " " + Offset + "+" + Size + " failed (" + Failure + "); read from the file");
					Settle(Index, false);
				}).finally(function() {
					Aborts[Index] = null;
					if (Abort) Abort.abort();   // releases the connection of a body that failed part way (no-op once it is read)
					// the body's reader is cancelled too, which needs no AbortController (a body that sent too much, a read that threw)
					if (Readers[Index]) { try { Readers[Index].cancel().catch(function() {}); } catch (Ignored) {} Readers[Index] = null; }
				});
			};
			Watch = setTimeout(WatchStall, Math.min(StallMs, MaxBatchMs));
			for (var Index = 0; Index < Count; ++Index) {
				try {
					Start(Index);
				} catch (Failure) {
					console.warn("LogIoDispatcher: range read " + Index + " could not start (" + Failure + "); read from the file");
					Settle(Index, false);
					if (Aborts[Index]) Aborts[Index].abort();
				}
			}
		};

		// WasmFetchBackend.cpp's files: each URL's chunks, bounded by an 8 MiB global LRU cache so large loose files
		// (e.g. 108 MB SM5 shader archives) do not stay pinned in the IO worker's JS heap forever.
		var Files = {};   // URL -> {Size, Chunks, ChunkSize}, or the promise of it while its first fetch runs
		var Sizes = {};   // URL -> the file's size in the page's file list (wasm-manifest.json "size"), sent with the memory
		var MaxCachedChunkBytes = 8 * 1024 * 1024;
		var TotalCachedBytes = 0;
		var ChunkLru = new Map();    // Key ("Url#Chunk") -> {Info, Chunk, Size}
		var ChunkPins = new Map();   // Key ("Url#Chunk") -> active ReadFile refcount
		var TouchChunk = function(Url, Info, ChunkIdx) {
			if (Info.KeepWhole || (Info.NoRanges && Info.Size <= NoRangesKeepAll)) return;
			var Buf = Info.Chunks[ChunkIdx];
			if (!Buf) return;
			var Key = Url + "#" + ChunkIdx;
			var Old = ChunkLru.get(Key);
			if (Old) {
				TotalCachedBytes -= Old.Size;
				ChunkLru.delete(Key);
			}
			var Bytes = Buf.byteLength || 0;
			TotalCachedBytes += Bytes;
			ChunkLru.set(Key, { Info: Info, Chunk: ChunkIdx, Size: Bytes });
		};
		var UntrackUrlChunks = function(Url) {
			var Prefix = Url + "#";
			var Iter = ChunkLru.entries();
			var Step = Iter.next();
			while (!Step.done) {
				var Key = Step.value[0];
				var Entry = Step.value[1];
				Step = Iter.next();
				if (Key.indexOf(Prefix) === 0) {
					TotalCachedBytes -= Entry.Size;
					ChunkLru.delete(Key);
				}
			}
		};
		var EvictChunks = function() {
			if (TotalCachedBytes <= MaxCachedChunkBytes) return;
			var Iter = ChunkLru.entries();
			var Step = Iter.next();
			while (!Step.done && TotalCachedBytes > MaxCachedChunkBytes) {
				var Key = Step.value[0];
				var Entry = Step.value[1];
				Step = Iter.next();
				if ((ChunkPins.get(Key) || 0) > 0) continue;
				if (Entry.Info.KeepWhole || (Entry.Info.NoRanges && Entry.Info.Size <= NoRangesKeepAll)) continue;
				delete Entry.Info.Chunks[Entry.Chunk];
				TotalCachedBytes -= Entry.Size;
				ChunkLru.delete(Key);
			}
		};
		var Fail = function(Status) { return { Status: Status }; };
		// The listed size of a file, NaN when the list has none. WasmFS joins raw names to its base URL, the list holds URL.href
		var ListedSize = function(Url) {
			var Size = Sizes[Url];
			if (Size === undefined) {
				try { Size = Sizes[new URL(Url).href]; } catch (Failure) {}
			}
			return Size >= 0 ? Size : NaN;
		};
		// The total size of a 206's "bytes <Start>-<end>/<total>", NaN when it does not start at Start or gives no total (the
		// unit is case-insensitive and the positions may have leading zeroes, as in RangeMatches)
		var ContentRange = function(Response, Start) {
			var Parts = /^bytes +([0-9]+)-([0-9]+)[/]([0-9]+)$/i.exec((Response.headers.get("Content-Range") || "").trim());
			return (Parts && Whole(Parts[1]) === Start) ? Whole(Parts[3]) : NaN;
		};
		// The first access: one ranged GET of the first two chunks; of an IoStore container only its first byte, for its size
		var FirstFetch = async function(Url, ChunkSize) {
			var SizeOnly = Url.split(/[?#]/)[0].toLowerCase().endsWith(".ucas");
			var Asked = "bytes=0-" + (SizeOnly ? 0 : ChunkSize * 2 - 1);
			var First = await Fetch(Url, { headers: { "Range": Asked } });
			var Size = NaN, Data, Total, bNoRanges = false, Passing = 0;
			if (First.status === 416) {
				// A range past the end gets the bytes up to it (RFC 9110); a host that refuses it instead still says the size
				// ("bytes */<size>"): the file is empty only when that is 0, else its bytes are fetched again with a range inside
				// it. A 416 without a readable size (or one the range fitted in) is fetched once more without the range
				var Refused = First.headers.get("Content-Range");
				// The size counts the representation's bytes, so it is the file's only without a content coding
				var Coded = First.headers.get("Content-Encoding");
				var bIdentity = Coded === null || Coded.trim().toLowerCase() === "identity";
				if (bIdentity && Refused !== null && Refused.trim().toLowerCase().indexOf("bytes */") === 0) Size = Whole(Refused.trim().slice(8));
				if (First.body) First.body.cancel();
				if (Size === 0) return { Size: 0, Chunks: [new Uint8Array(0)], ChunkSize: 1 };
				// bytes=0-0 lies inside any file that isn't empty, so a host refusing it refuses ranges: read the container whole
				if (Size > 0 && SizeOnly) return { Size: Size, Chunks: [], ChunkSize: ChunkSize, NoRanges: true };
				var Again = Size > 0 && Size < ChunkSize * 2 ? "bytes=0-" + (Size - 1) : "";
				First = await Fetch(Url, Again ? { headers: { "Range": Again } } : {});
				if (Again && First.status === 200) {
					// the host ignored the range inside the file: that is the whole file
					Again = "";
				} else if (Again && First.status !== 206) {
					// the host refuses even a range inside the file: fetch the whole file. A passing error on the range (5xx, 429,
					// 408) is kept, so if the whole file fails too a size request still sees it and tries again (FileSize)
					if (First.status >= 500 || First.status === 429 || First.status === 408) Passing = First.status;
					if (First.body) First.body.cancel();
					console.warn("WasmFS fetch: " + Url + " refused bytes=0-" + (Size - 1) + " (status " + First.status + "); reading the whole file");
					Again = "";
					First = await Fetch(Url, {});
				}
				// the ranged refetch must be a 206, the whole-file one a 200 (not a cached partial answer)
				if (Again ? First.status !== 206 : First.status !== 200) {
					if (First.body) First.body.cancel();
					console.error("WasmFS fetch: " + Url + " asked " + Asked + ", got status 416 (Content-Range " + Refused + "), then status " + First.status + " for " + (Again || "the whole file"));
					// (the HTTP status, so a size request tries a passing error again: FileSize; a read answers it as before)
					throw Fail(Passing || (First.status >= 400 ? First.status : 0));
				}
				// The whole-file answer is read as a stream: its first two chunks kept (none for an IoStore container, which only
				// needs its size), the rest counted, so its size is the decoded body's whatever its encoding
				if (!Again) {
					// An IoStore container needs only its size: a same-origin answer (every header readable) without a
					// Content-Encoding says it in Content-Length, so its body is not downloaded
					var Length = Whole(First.headers.get("Content-Length") || "");
					if (SizeOnly && First.type === "basic" && First.headers.get("Content-Encoding") === null && !isNaN(Length)) {
						if (First.body) First.body.cancel();
						return { Size: Length, Chunks: Length === 0 ? [new Uint8Array(0)] : [], ChunkSize: Length === 0 ? 1 : ChunkSize, NoRanges: true };
					}
					var Counted = await ReadHead(First, SizeOnly ? 0 : ChunkSize * 2);
					if (SizeOnly) return { Size: Counted.Total, Chunks: Counted.Total === 0 ? [new Uint8Array(0)] : [], ChunkSize: Counted.Total === 0 ? 1 : ChunkSize, NoRanges: true };
					Data = Counted.Head;
					Total = Counted.Total;
					// The host refused the file's first range, so later reads of it ask for the whole file (FetchChunks)
					bNoRanges = true;
				}
			}
			if (!First.ok) throw Fail(First.status);
			if (Data === undefined) {
				Data = new Uint8Array(await First.arrayBuffer());
				Total = First.status === 206 ? ContentRange(First, 0) : Data.byteLength;
				if (First.status === 200 && Data.byteLength > (SizeOnly ? 1 : ChunkSize * 2)) {
					bNoRanges = true;
				}
			}
			// A 206 from another origin that does not expose Content-Range (Access-Control-Expose-Headers) has none to read: the
			// size is the page's file list's (every file the engine mounts is listed). A file the list lacks fails the read, as
			// before: a short body cannot tell the file's end from a range a host or proxy cut short
			if (First.status === 206 && First.headers.get("Content-Range") === null && !(Size > 0)) {
				var Listed = ListedSize(Url);
				Total = Listed >= Data.byteLength ? Listed : NaN;
				if (isNaN(Total)) {
					console.error("WasmFS fetch: " + Url + " asked " + Asked + ", got " + Data.byteLength + " bytes, no readable Content-Range and " + (isNaN(Listed) ? "no listed size" : "listed size " + Listed));
					throw Fail(0);
				}
			}
			// after a 416 that gave the size, the answer must be that file: its total, and no more bytes than it
			if (isNaN(Total) || (Size > 0 && (Total !== Size || Data.byteLength > Size))) {
				console.error("WasmFS fetch: " + Url + " asked bytes 0-" + (ChunkSize * 2 - 1) + ", got " + First.headers.get("Content-Range") + (Size > 0 ? " after a 416 giving size " + Size : ""));
				throw Fail(0);
			}
			if (Total <= Data.byteLength) {
				if (Data.byteLength <= NoRangesKeepAll) {
					return { Size: Data.byteLength, Chunks: [Data], ChunkSize: Math.max(1, Data.byteLength), NoRanges: bNoRanges, KeepWhole: true };
				}
				if (SizeOnly) return { Size: Data.byteLength, Chunks: [], ChunkSize: ChunkSize, NoRanges: true };
				var HeadChunks = [Data.slice(0, ChunkSize)];
				if (Data.byteLength > ChunkSize) HeadChunks.push(Data.slice(ChunkSize, Math.min(ChunkSize * 2, Data.byteLength)));
				var LargeInfo = { Size: Data.byteLength, Chunks: HeadChunks, ChunkSize: ChunkSize, NoRanges: true };
				for (var Hi = 0; Hi < HeadChunks.length; ++Hi) TouchChunk(Url, LargeInfo, Hi);
				EvictChunks();
				return LargeInfo;
			}
			if (SizeOnly) return { Size: Total, Chunks: [], ChunkSize: ChunkSize, NoRanges: bNoRanges };
			// A short 206 keeps only the whole chunks it carries: a partial chunk marked present would read as the file's bytes
			var Expected = Math.min(ChunkSize * 2, Total);
			if (Data.byteLength < Expected && Data.byteLength < ChunkSize) {
				console.error("WasmFS fetch: " + Url + " asked bytes 0-" + (Expected - 1) + ", got " + Data.byteLength + " bytes");
				throw Fail(0);
			}
			var Chunks = [Data.slice(0, ChunkSize)];
			if (Data.byteLength >= Expected) Chunks.push(Data.slice(ChunkSize, Expected));
			var RangedInfo = { Size: Total, Chunks: Chunks, ChunkSize: ChunkSize, NoRanges: bNoRanges };
			for (var Ri = 0; Ri < Chunks.length; ++Ri) TouchChunk(Url, RangedInfo, Ri);
			EvictChunks();
			return RangedInfo;
		};
		var FileInfo = function(Url, ChunkSize) {
			if (!Files[Url]) {
				Files[Url] = FirstFetch(Url, ChunkSize).then(function(Info) { Files[Url] = Info; return Info; },
					function(Failure) { delete Files[Url]; throw Failure; });
			}
			return Promise.resolve(Files[Url]);
		};
		// Fetches the chunks covering [Offset, Offset + Length) that are not cached yet, in one request
		var FetchChunks = async function(Url, Info, Offset, Length) {
			Length = Math.min(Length, Info.Size - Offset);
			if (Length <= 0) return;
			var ChunkSize = Info.ChunkSize;
			var FirstChunk = Math.floor(Offset / ChunkSize), LastChunk = Math.floor((Offset + Length - 1) / ChunkSize);
			var Missing = false;
			for (var Chunk = FirstChunk; Chunk <= LastChunk && !Missing; ++Chunk) Missing = !Info.Chunks[Chunk];
			if (!Missing) return;
			var Start = FirstChunk * ChunkSize, End = Math.min((LastChunk + 1) * ChunkSize, Info.Size);
			if (Info.NoRanges) {
				// A host that refuses ranges sends the whole file each time, read as a stream. A small file is kept whole, so it is
				// fetched once (one fetch shared by the reads that wait for it); a large one (an IoStore container) keeps only the
				// chunks asked for, so the whole file never sits in memory
				var bKeepAll = Info.Size <= NoRangesKeepAll;
				if (bKeepAll && Info.WholeFetch) {
					await Info.WholeFetch;
					return FetchChunks(Url, Info, Offset, Length);
				}
				var Work = (async function() {
					var Whole200 = await Fetch(Url);
					if (Whole200.status !== 200) {
						if (Whole200.body) Whole200.body.cancel();
						console.error("WasmFS fetch: " + Url + " (a host that refuses ranges) got status " + Whole200.status + " for the whole file");
						throw Fail(Whole200.status === 404 ? 404 : 0);
					}
					var Keep = bKeepAll ? [0, Info.Size] : [Start, End];
					var Got = await ReadSpan(Whole200, Keep[0], Keep[1]);
					if (Got.Total !== Info.Size) {
						console.error("WasmFS fetch: " + Url + " whole file is " + Got.Total + " bytes, expected " + Info.Size);
						throw Fail(0);
					}
					for (var Each = Math.floor(Keep[0] / ChunkSize); Each * ChunkSize < Keep[1]; ++Each) {
						if (!Info.Chunks[Each]) {
							Info.Chunks[Each] = Got.Span.slice(Each * ChunkSize - Keep[0], Math.min((Each + 1) * ChunkSize, Info.Size) - Keep[0]);
							TouchChunk(Url, Info, Each);
						}
					}
				})();
				if (bKeepAll) {
					Info.WholeFetch = Work;
					try { await Work; } finally { Info.WholeFetch = null; }
				} else {
					await Work;
				}
				return;
			}
			var Response = await Fetch(Url, { headers: { "Range": "bytes=" + Start + "-" + (End - 1) } });
			if (!Response.ok) throw Fail(Response.status);
			var Bytes = new Uint8Array(await Response.arrayBuffer());
			// Only a 206 starting at Start and covering the range is sliced; a 200 of the whole file is cut to it; else an error.
			// A 206 whose Content-Range another origin hides passes with exactly the range's length, as IoStore's range reads take it
			var bPartial = Response.status === 206;
			var bHidden = bPartial && Response.headers.get("Content-Range") === null;
			if (bPartial ? (bHidden ? Bytes.byteLength !== End - Start : (isNaN(ContentRange(Response, Start)) || Bytes.byteLength < End - Start)) : !(Response.status === 200 && Bytes.byteLength === Info.Size)) {
				console.error("WasmFS fetch: " + Url + " asked bytes " + Start + "-" + (End - 1) + ", got status " + Response.status + " " + Response.headers.get("Content-Range") + " (" + Bytes.byteLength + " bytes)");
				throw Fail(0);
			}
			if (!bPartial) {
				Info.NoRanges = true;
				if (Info.Size <= NoRangesKeepAll) {
					Info.KeepWhole = true;
					UntrackUrlChunks(Url);
					for (var All = 0; All * ChunkSize < Info.Size; ++All) {
						if (!Info.Chunks[All]) {
							Info.Chunks[All] = Bytes.slice(All * ChunkSize, Math.min((All + 1) * ChunkSize, Info.Size));
						}
					}
					return;
				}
				Bytes = Bytes.subarray(Start, End);
			}
			for (Chunk = FirstChunk; Chunk <= LastChunk; ++Chunk) {
				Info.Chunks[Chunk] = Bytes.slice(Chunk * ChunkSize - Start, (Chunk + 1) * ChunkSize - Start);
				TouchChunk(Url, Info, Chunk);
			}
		};
		// A file request's answer: Result (a double) at Reply, then the flag after it set to 1 and woken
		var Answer = function(Reply, Result) {
			new Float64Array(Memory.buffer, Reply, 1)[0] = Result;
			var Flag = new Int32Array(Memory.buffer, Reply + 8, 1);
			Atomics.store(Flag, 0, 1);
			Atomics.notify(Flag, 0);
		};
		// UE-413185: a fetch the network broke (the browser's fetch rejected, or the body stopped with a read error, each a TypeError
		// that Fetch tags) is not a file problem. Answered as one (-2, EBADF), the engine retried it at once, failed the
		// package load and went on without it: Lyra's game mode then used the null experience class and the worker trapped ("null
		// function", "memory access out of bounds") behind "The game stopped". Such a read is tried again after 0.25, 0.5, 1 and 2 s;
		// one that still fails tells the page the connection is gone (its lost-connection card, 'ue-error' kind 'network', once)
		// and is not answered: its thread waits, so the engine never runs on without the data. A file the host refuses (an HTTP
		// status, a wrong range) still fails as before
		var NetworkRetryMs = [250, 500, 1000, 2000];
		var bNetworkLost = false;
		var LostFlag = 0;   // the engine's flag (WasmIoWorker.cpp GNetworkLost): set to 1 when the connection is lost
		var ProbeUrl = "";      // the page's own URL, from the page ('controlled' message): never the starting thread's script
		var ProbeWaiters = [];  // decisions waiting for it
		// A fetch another origin refuses (CORS) rejects with the same TypeError as a cut connection, before any response. So once
		// the retries are spent, a fetch that got no response counts as a lost connection only when the browser is offline or a
		// HEAD of the page's own URL fails too (no answer within 5 s counts as failed); while the page's host answers, the read is a
		// file problem and fails as before. A body cut off after its response came is always the network
		var Reachable = async function() {
			if (typeof navigator !== "undefined" && navigator.onLine === false) return false;
			if (!ProbeUrl) {
				// a failure before the page's URL came: its decision waits for it, up to 5 s; still none, the probe is not made and
				// the connection counts as lost (the behaviour without a probe)
				var Waited = 0;
				await Promise.race([new Promise(function(Resolve) { ProbeWaiters.push(Resolve); }),
					new Promise(function(Resolve) { Waited = setTimeout(Resolve, 5000); })]);
				clearTimeout(Waited);
				if (!ProbeUrl) return false;
			}
			var Timer = 0;
			var Abort = typeof AbortController !== "undefined" ? new AbortController() : null;
			var Late = new Promise(function(Resolve) { Timer = setTimeout(function() { if (Abort) Abort.abort(); Resolve(false); }, 5000); });
			var Asked = fetch(ProbeUrl, Abort ? { method: "HEAD", cache: "no-store", signal: Abort.signal } : { method: "HEAD", cache: "no-store" })
				.then(function() { return true; }, function() { return false; });
			var Reached = await Promise.race([Asked, Late]);
			clearTimeout(Timer);
			return Reached;
		};
		var NetworkLost = function(Failure) { return !!(Failure && Failure.Network); };   // tagged by Fetch
		// (Final: no try is left; a request whose earlier try failed on the network ends here whatever its last try failed with)
		var OnNetworkLost = async function(Request, Failure, Attempt, Again, Final) {
			Request.NetworkFailure = Failure;
			Request.bBodyCut = Request.bBodyCut || !Failure.NoResponse;   // (a body cut on any try is the network's, whatever came after)
			if (!Final && !bNetworkLost && Attempt < NetworkRetryMs.length) {
				await new Promise(function(Resolve) { setTimeout(Resolve, NetworkRetryMs[Attempt]); });
				return Again(Request, Attempt + 1);
			}
			// (checked again after the probe: another request may have found the connection lost meanwhile, and then this one waits)
			if (!bNetworkLost && Failure && Failure.NoResponse && !Request.bBodyCut && await Reachable() && !bNetworkLost) {
				var Which = Request.Url.split(/[?#]/)[0];
				console.error("WasmFS fetch: " + Which + " failed (" + Failure + ") while the page's host answers: a file problem (another origin's CORS?), not a lost connection");
				Answer(Request.Reply, -2);
				return;
			}
			if (!bNetworkLost) {
				bNetworkLost = true;
				var What = Request.Url.split(/[?#]/)[0] + (Request.Kind === "read" ? " at " + Request.Offset + "+" + Request.Length : " (size)");
				console.error("LogWasm: Error: the connection to the game server was lost (" + Failure + ", reading " + What + " after " + (Attempt + 1) + " tries): file reads wait from now on");
				// the engine's thread that waits for a file tells the page (WasmIoWorker.cpp TellNetworkLost): the thread that made this
				// worker can be a pthread with no window and no free event loop
				if (LostFlag) {
					var Lost = new Int32Array(Memory.buffer, LostFlag, 1);
					Atomics.store(Lost, 0, 1);
					Atomics.notify(Lost, 0);
				}
			}
		};
		// Bytes read, or -1 (the file is missing) or -2 (any other failure); no answer once the connection is lost (OnNetworkLost)
		var ReadFile = async function(Request, Attempt) {
			var PinKeys = null;
			try {
				var Info = await FileInfo(Request.Url, Request.ChunkSize);
				var Length = Math.min(Request.Length, Info.Size - Request.Offset);
				if (Length > 0) {
					var ChunkSize = Info.ChunkSize;
					var FirstChunk = Math.floor(Request.Offset / ChunkSize);
					var LastChunk = Math.floor((Request.Offset + Length - 1) / ChunkSize);
					PinKeys = [];
					for (var Pin = FirstChunk; Pin <= LastChunk; ++Pin) {
						var PinKey = Request.Url + "#" + Pin;
						PinKeys.push(PinKey);
						ChunkPins.set(PinKey, (ChunkPins.get(PinKey) || 0) + 1);
					}
					await FetchChunks(Request.Url, Info, Request.Offset, Length);
					var Heap = new Uint8Array(Memory.buffer);
					for (var Chunk = FirstChunk; Chunk <= LastChunk; ++Chunk) {
						var ChunkStart = Chunk * ChunkSize;
						var Start = Math.max(ChunkStart, Request.Offset), End = Math.min(ChunkStart + ChunkSize, Request.Offset + Length);
						Heap.set(Info.Chunks[Chunk].subarray(Start - ChunkStart, End - ChunkStart), Request.Dest + (Start - Request.Offset));
						TouchChunk(Request.Url, Info, Chunk);
					}
				}
				Answer(Request.Reply, Math.max(0, Length));
			} catch (Failure) {
				if (NetworkLost(Failure)) return OnNetworkLost(Request, Failure, Attempt || 0, ReadFile);
				// a retry of a read the network broke that then fails otherwise (a body cut short, then a plain error): still the network's
				if (Request.NetworkFailure) return OnNetworkLost(Request, Request.NetworkFailure, Attempt || 0, ReadFile, true);
				Answer(Request.Reply, Failure && Failure.Status === 404 ? -1 : -2);
			} finally {
				if (PinKeys) {
					for (var Idx = 0; Idx < PinKeys.length; ++Idx) {
						var Left = (ChunkPins.get(PinKeys[Idx]) || 1) - 1;
						if (Left <= 0) ChunkPins.delete(PinKeys[Idx]);
						else ChunkPins.set(PinKeys[Idx], Left);
					}
					EvictChunks();
				}
			}
		};
		// UE-414756: a size request the host answers with a passing error (5xx, 429, 408) is tried again after the same waits as a
		// read the network broke (NetworkRetryMs). Once one answered -2 and the engine mounted the .ucas as 0 bytes: its reads asked
		// for negative sizes and the game aborted (GDefaultMaterials). A size that still fails is answered -1 (404) or -2, which
		// the engine takes as a file it cannot open (never as 0 bytes), and the page is told the file's status (its file card)
		var TransientStatus = function(Status) { return Status >= 500 || Status === 429 || Status === 408; };
		var FileSize = async function(Request, Attempt) {
			try {
				Answer(Request.Reply, (await FileInfo(Request.Url, Request.ChunkSize)).Size);
			} catch (Failure) {
				// (a size the network failed is no empty file: answered 0, the engine read a mounted .pak as invalid)
				if (NetworkLost(Failure)) return OnNetworkLost(Request, Failure, Attempt || 0, FileSize);
				if (Request.NetworkFailure) return OnNetworkLost(Request, Request.NetworkFailure, Attempt || 0, FileSize, true);
				var Status = (Failure && Failure.Status) || 0;
				Request.HttpTries = Request.HttpTries || 0;
				if (TransientStatus(Status) && Request.HttpTries < NetworkRetryMs.length) {
					console.warn("WasmFS fetch: " + Request.Url.split(/[?#]/)[0] + " (size) got HTTP " + Status + "; trying again in " + NetworkRetryMs[Request.HttpTries] + " ms");
					await new Promise(function(Resolve) { setTimeout(Resolve, NetworkRetryMs[Request.HttpTries++]); });
					return FileSize(Request, Attempt);
				}
				if (Status >= 400) {
					console.error("WasmFS fetch: " + Request.Url.split(/[?#]/)[0] + " (size) got HTTP " + Status + (Request.HttpTries ? " after " + (Request.HttpTries + 1) + " tries" : "") + ": the file cannot be opened");
					// to the thread that made this worker (the browser main thread: WasmIoWorker_Create), before the engine hears of it
					if (typeof postMessage === "function") postMessage({ Kind: "file-problem", Url: Request.Url, Status: Status });
				}
				Answer(Request.Reply, Status === 404 ? -1 : -2);
			}
		};

		// The heartbeat: a counter in the engine's memory (WasmIoWorker.cpp GHeartbeat) that this worker bumps every HeartbeatMs
		// while its event loop runs. An engine thread that waits on this worker reads it to tell a stopped worker (killed, or stuck
		// in a loop) from a slow answer (CheckWorkerAlive)
		var HeartbeatMs = 1000;
		onmessage = function(Init) {
			Memory = Init.data.Memory;
			Sizes = Init.data.Sizes || {};
			LostFlag = Init.data.Lost || 0;
			var Beat = Init.data.Beat || 0;
			if (Beat) setInterval(function() { Atomics.add(new Int32Array(Memory.buffer, Beat, 1), 0, 1); }, HeartbeatMs);
			// (Controlled: given by a test; else whether this worker's fetches go to the page's data cache worker)
			bControlled = Init.data.Controlled !== undefined ? !!Init.data.Controlled
				: !!(typeof navigator !== "undefined" && navigator.serviceWorker && navigator.serviceWorker.controller);
			var Channel = new BroadcastChannel(Init.data.Channel);
			Channel.onmessage = function(Event) {
				if (Event.data.Kind === "ranges") FetchRanges(Event.data);
				else if (Event.data.Kind === "read") ReadFile(Event.data);
				else if (Event.data.Kind === "size") FileSize(Event.data);
				else if (Event.data.Kind === "controlled") {
					bControlled = !!Event.data.Controlled;
					if (typeof Event.data.Probe === "string" && Event.data.Probe) {
						ProbeUrl = Event.data.Probe;   // the page's own URL
						var Waiting = ProbeWaiters;
						ProbeWaiters = [];
						for (var Each = 0; Each < Waiting.length; ++Each) Waiting[Each]();
					}
				}
			};
			var Flag = new Int32Array(Memory.buffer, Init.data.Ready, 1);
			Atomics.store(Flag, 0, 1);
			Atomics.notify(Flag, 0);
		};
	}
	if (typeof wasmMemory === "undefined" || typeof Worker === "undefined" || typeof BroadcastChannel === "undefined") {
		return 0;
	}
	try {
		var ChannelNumber = 1 + Math.floor(Math.random() * 0x7ffffffe);
		var Source = "(" + IoWorkerMain.toString() + ")();";
		var IoWorker = new Worker(URL.createObjectURL(new Blob([Source], { type: "text/javascript" })), { name: "ue-io" });
		// Each listed file's size by its URL (as WasmStartup.cpp mounts it), for a host whose ranges hide their total size
		var Sizes = {};
		var Entries = (typeof Module !== "undefined" && Module["wasmManifest"]) ? Module["wasmManifest"] : [];
		for (var Index = 0; Index < Entries.length; ++Index) {
			var Entry = Entries[Index];
			if (Entry && Entry.url && typeof Entry.size === "number" && Entry.size >= 0) {
				try { Sizes[new URL(Entry.url, location.href).href] = Entry.size; } catch (Failure) {}
			}
		}
		// A game file the host refused (the worker's 'file-problem': a size request's HTTP error) leads the page's stop card
		// (wasm-play.js window.ueFileProblem), as the data cache worker's report does; with no data cache worker (?sw=0) only this says it
		IoWorker.onmessage = function(Event) {
			var Problem = Event.data;
			if (!Problem || Problem.Kind !== "file-problem" || typeof window === "undefined" || typeof window.ueFileProblem !== "function") return;
			try {
				var Base = new URL(".", location.href).href;
				var Url = new URL(String(Problem.Url), location.href).href.split(/[?#]/)[0];
				window.ueFileProblem({ path: Url.indexOf(Base) === 0 ? Url.slice(Base.length) : Url, status: Problem.Status });
			} catch (Failure) {}
		};
		IoWorker.postMessage({ Memory: wasmMemory, Channel: "ue-io-" + ChannelNumber, Ready: Ready, Sizes: Sizes, Lost: Lost, Beat: Beat });
		Module["ueIoWorker"] = IoWorker;
		return ChannelNumber;
	} catch (Failure) {
		console.warn("LogWasm: the IO worker could not start (" + Failure + ")");
		return 0;
	}
});

// Posts a request to the IO worker from the calling thread, through its own BroadcastChannel to the worker's; 0 if it could not
// be posted (the batch then never reaches the worker, and the reader reads it from the files)
EM_JS(int, WasmIoWorker_PostRanges, (int Channel, double Ranges, int NumRanges, double Dests, double Results, double State, double StallMs, double MaxBatchMs), {
	try {
		var Name = "ue-io-" + Channel;
		if (!globalThis.ueIoChannel || globalThis.ueIoChannel.name !== Name) {
			globalThis.ueIoChannel = new BroadcastChannel(Name);
		}
		globalThis.ueIoChannel.postMessage({ Kind: "ranges", Ranges: Ranges, NumRanges: NumRanges, Dests: Dests, Results: Results,
			State: State, StallMs: StallMs, MaxBatchMs: MaxBatchMs });
		return 1;
	} catch (Failure) {
		console.warn("LogIoDispatcher: a range batch could not be posted to the IO worker (" + Failure + "); its reads come from the file");
		return 0;
	}
});

// A waiting engine thread's look at the IO worker's heartbeat (Beat: the counter the worker bumps every second; Hidden: 1 while the
// page is hidden, set by the browser main thread): 1 once the counter has not moved for SilentMs, else 0. Each thread keeps its own
// view (the beat it last saw move, when, and when it last looked). The clock starts again while the page is hidden (a hidden tab's
// timers can be throttled: WebKit throttles and suspends hidden pages) and after a gap of more than MaxLookGapMs between this
// thread's looks (it looks every second while it waits, so a longer gap is this thread not running either: a suspended page)
EM_JS(int, WasmIoWorker_WorkerSilent, (double Beat, double Hidden), {
	var SilentMs = 10000, MaxLookGapMs = 3000;
	var Now = performance.now();
	var Watch = globalThis.ueIoHeartbeatWatch || (globalThis.ueIoHeartbeatWatch = { Beat: NaN, Since: Now, Look: Now });
	var Count = Atomics.load(new Int32Array(wasmMemory.buffer, Beat, 1), 0);
	var bHidden = Atomics.load(new Int32Array(wasmMemory.buffer, Hidden, 1), 0) !== 0;
	if (Count !== Watch.Beat || bHidden || Now - Watch.Look > MaxLookGapMs) {
		Watch.Beat = Count;
		Watch.Since = Now;
	}
	Watch.Look = Now;
	return Now - Watch.Since >= SilentMs ? 1 : 0;
});

// A file request ("read" with Dest and Length, or "size"), answered at Reply. Addresses are doubles, not wasm64 BigInt pointers
EM_JS(void, WasmIoWorker_PostFile, (int Channel, int bRead, double Url, int ChunkSize, double Offset, double Length, double Dest, double Reply), {
	var Name = "ue-io-" + Channel;
	if (!globalThis.ueIoChannel || globalThis.ueIoChannel.name !== Name) {
		globalThis.ueIoChannel = new BroadcastChannel(Name);
	}
	globalThis.ueIoChannel.postMessage({ Kind: bRead ? "read" : "size", Url: UTF8ToString(Url), ChunkSize: ChunkSize, Offset: Offset,
		Length: Length, Dest: Dest, Reply: Reply });
});

namespace UE::WasmIoWorker
{
	namespace
	{
		std::atomic<int32> GReady{0};
		int32 GChannel = 0;
		/** 1 once the IO worker found the connection lost, 2 once the page was told (TellNetworkLost) */
		std::atomic<int32> GNetworkLost{0};
		/** The IO worker's heartbeat: it adds 1 every second while its event loop runs */
		std::atomic<int32> GHeartbeat{0};
		/** 1 while the page is hidden (the browser main thread's visibilitychange), when the worker's timers may be throttled */
		std::atomic<int32> GPageHidden{0};
		/** 1 once a waiting thread found the worker stopped and told the page (CheckWorkerAlive) */
		std::atomic<int32> GWorkerStopped{0};

		void CreateOnMainThread(void* Arg)
		{
			*static_cast<int32*>(Arg) = WasmIoWorker_Create(double(UPTRINT(&GReady)), double(UPTRINT(&GNetworkLost)), double(UPTRINT(&GHeartbeat)));
		}

		/** The page's lost-connection card ('ue-error' kind network, wasm-play.js), once, from the browser main thread */
		void TellNetworkLost()
		{
			int32 Found = 1;
			if (GNetworkLost.compare_exchange_strong(Found, 2))
			{
				MAIN_THREAD_ASYNC_EM_ASM({
					if (typeof window !== "undefined" && window.dispatchEvent) {
						window.dispatchEvent(new CustomEvent("ue-error", { detail: { kind: "network", message: "TypeError: Failed to fetch (a game file read after the start)" } }));
					}
				});
			}
		}
	}

	bool Start()
	{
		static const bool bStarted = []()
		{
			int32 Channel = 0;
			if (emscripten_is_main_browser_thread()
				|| !emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), &CreateOnMainThread, &Channel)
				|| Channel == 0)
			{
				return false;
			}
			// The worker loads its script and opens its channel asynchronously; a post before that would be lost
			for (int32 Waited = 0; GReady.load() == 0; ++Waited)
			{
				if (Waited >= 10)
				{
					printf("LogWasm: Warning: the IO worker had not started after 10 s\n");
					return false;
				}
				emscripten_futex_wait(&GReady, 0, 1000.0);
			}
			GChannel = Channel;
			// From the page (the browser main thread), on the IO worker's channel: the page's own URL, which the worker asks with a HEAD
			// to tell a lost connection from a refused file (this thread's location can be a pthread's script); and whether the game's
			// data cache worker (sw.js beside the page, as wasm-loader.js registers it) answers its fetches, now and on each change of
			// the page's controller (a dedicated worker in Chromium has no navigator.serviceWorker; another service worker on the
			// origin does not count)
			MAIN_THREAD_ASYNC_EM_ASM({
				if (typeof BroadcastChannel === "undefined" || typeof location === "undefined") return;
				var Name = "ue-io-" + $0;
				var Page = String(location.href).split("#")[0];
				var Container = typeof navigator !== "undefined" ? navigator.serviceWorker : null;
				var Ours = function() {
					var Controller = Container && Container.controller;
					if (!Controller) return false;
					try { return String(Controller.scriptURL).split("?")[0] === new URL("sw.js", Page).href.split("?")[0]; } catch (Failure) { return false; }
				};
				var Tell = function() {
					try { new BroadcastChannel(Name).postMessage({ Kind: "controlled", Controlled: Ours(), Probe: Page }); } catch (Failure) {}
				};
				Tell();
				if (Container) Container.addEventListener("controllerchange", Tell);
			}, Channel);
			// From the page: whether it is hidden, for the heartbeat watch (WasmIoWorker_WorkerSilent)
			MAIN_THREAD_ASYNC_EM_ASM({
				if (typeof document === "undefined" || typeof wasmMemory === "undefined") return;
				var Hidden = $0;
				var Tell = function() { Atomics.store(new Int32Array(wasmMemory.buffer, Hidden, 1), 0, document.hidden ? 1 : 0); };
				Tell();
				document.addEventListener("visibilitychange", Tell);
			}, double(UPTRINT(&GPageHidden)));
			return true;
		}();
		return bStarted;
	}

	bool FetchRanges(const void* Ranges, int32 NumRanges, const void* Dests, int32* Results, int32* State, double StallMs, double MaxBatchMs)
	{
		if (NumRanges <= 0 || !Start())
		{
			return false;
		}
		return WasmIoWorker_PostRanges(GChannel, double(UPTRINT(Ranges)), NumRanges, double(UPTRINT(Dests)), double(UPTRINT(Results)),
			double(UPTRINT(State)), StallMs, MaxBatchMs) != 0;
	}

	bool CheckWorkerAlive()
	{
		if (GWorkerStopped.load() != 0)
		{
			return false;
		}
		if (GChannel == 0 || !WasmIoWorker_WorkerSilent(double(UPTRINT(&GHeartbeat)), double(UPTRINT(&GPageHidden))))
		{
			return true;
		}
		int32 Running = 0;
		if (GWorkerStopped.compare_exchange_strong(Running, 1))
		{
			// No fallback is possible: every game file read goes through this worker. The page shows its stop card (wasm-play.js
			// 'ue-error' kind abort) instead of a load that never ends
			printf("LogWasm: Error: the IO worker stopped (its heartbeat has not moved for 10 s while the page was visible): game file reads cannot complete\n");
			MAIN_THREAD_ASYNC_EM_ASM({
				if (typeof window !== "undefined" && window.dispatchEvent) {
					window.dispatchEvent(new CustomEvent("ue-error", { detail: { kind: "abort", message: "The game's file reader stopped (the IO worker has not answered for 10 s)." } }));
				}
			});
		}
		return false;
	}

	namespace
	{
		/** A file request's answer, written by the worker: Result, then Flag (at byte 8) set to 1 */
		struct alignas(8) FReply
		{
			double Result = 0.0;
			std::atomic<int32> Flag{0};
		};
		static_assert(offsetof(FReply, Flag) == 8, "the IO worker writes the flag at Reply + 8");

		double RequestFile(bool bRead, const char* Url, uint32 ChunkSize, uint64 Offset, uint64 Length, uint8* Dest)
		{
			FReply Reply;
			WasmIoWorker_PostFile(GChannel, bRead, double(UPTRINT(Url)), int32(ChunkSize), double(Offset), double(Length), double(UPTRINT(Dest)), double(UPTRINT(&Reply)));
			// No time limit, like the WasmFS proxy thread this replaces: a read has nowhere else to come from
			while (Reply.Flag.load() == 0)
			{
				// a read the worker holds because the connection is lost: the page is told from here (TellNetworkLost)
				if (GNetworkLost.load() == 1)
				{
					TellNetworkLost();
				}
				emscripten_futex_wait(&Reply.Flag, 0, 1000.0);
				// a worker that stopped answers nothing: the page is told from here too (CheckWorkerAlive)
				if (Reply.Flag.load() == 0)
				{
					CheckWorkerAlive();
				}
			}
			return Reply.Result;
		}
	}

	int64 ReadFile(const char* Url, uint32 ChunkSize, uint64 Offset, uint64 Length, uint8* Dest)
	{
		if (!Start())
		{
			return -EBADF;
		}
		const double Result = RequestFile(true, Url, ChunkSize, Offset, Length, Dest);
		return Result == -1.0 ? -ENOENT : Result < 0.0 ? -EBADF : int64(Result);
	}

	int64 FileSize(const char* Url, uint32 ChunkSize)
	{
		if (!Start())
		{
			return -EIO;
		}
		// A failed size is a file that cannot be opened (WasmFS's getSize answers a negative errno, so stat fails and the
		// container is not mounted), never 0 bytes: a .ucas mounted as 0 bytes read negative sizes and the game aborted (UE-414756)
		const double Result = RequestFile(false, Url, ChunkSize, 0, 0, nullptr);
		return Result == -1.0 ? -ENOENT : Result < 0.0 ? -EIO : int64(Result);
	}
}
#endif
