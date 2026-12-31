// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The browser's audio device. The mixer's buffers go into a ring in wasm memory (float
// stereo, 8192 frames); an AudioWorklet on the browser's audio thread reads 128 frames per callback from the same shared
// memory. A feeder thread keeps the ring a few buffers ahead of the worklet (under -nothreading, a fake thread the game thread
// ticks once a frame, or with -WebAudioThread one real thread that both renders the mixer and feeds the ring, so sound goes on
// through the game thread's long frames). Counters in the ring's state words (frames read,
// frames written, underruns, and mixer underruns: buffers of silence written because the mixer had not rendered them) are shared
// with the worklet (and the page) and logged every ten seconds. Model: Linux/AudioMixerSDL.

#include "CoreMinimal.h"
#include "AudioMixer.h"
#include "AudioMixerDevice.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Parse.h"
#include "Misc/SingleThreadRunnable.h"
#include "Modules/ModuleManager.h"
#include <atomic>
#include <emscripten/emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>

DEFINE_LOG_CATEGORY_STATIC(LogAudioMixerWebAudio, Log, All);

/**
 * Main thread: an AudioContext, the worklet (from a Blob URL, so the page stages no extra file) and its node over the
 * shared ring. Returns the context's sample rate, or 0 without WebAudio. The context starts on the first pointer or key
 * press where the browser's autoplay policy holds it suspended.
 */
EM_JS(int, AudioMixerWebAudio_Create, (double RingOffset, double StateOffset, int RingFrames, int SampleRate), {
	if (typeof AudioContext === "undefined" || typeof AudioWorkletNode === "undefined") {
		console.log("WebAudio: not available");
		return 0;
	}
	// The worklet reads the ring straight from the wasm memory (HEAPF32.buffer below): a Wasm build always links with pthreads,
	// and the page runs it only cross-origin isolated (wasm-compat.js), so that memory is always a SharedArrayBuffer
	// iOS mutes WebAudio's default "ambient" session with the silent switch, as it does sound effects; a game is "playback"
	if (typeof navigator !== "undefined" && navigator.audioSession) {
		try { navigator.audioSession.type = "playback"; } catch (Error) { console.log("WebAudio: audio session type not set: " + Error); }
	}
	var Context;
	try {
		Context = new AudioContext({ sampleRate: SampleRate, latencyHint: "interactive" });
	} catch (Error) {
		console.log("WebAudio: no AudioContext: " + Error);
		return 0;
	}
	Module["ueAudioContext"] = Context;
	// One record per device, keyed by its state words' address, for AudioMixerWebAudio_Destroy
	var Device = { Context: Context, Node: null, Resume: null, Closed: false };
	(Module["ueAudioDevices"] = Module["ueAudioDevices"] || {})[StateOffset] = Device;
	var Source = [
		"class UEFeed extends AudioWorkletProcessor {",
		"  constructor(Options) {",
		"    super();",
		"    var O = Options.processorOptions;",
		"    this.Ring = new Float32Array(O.Buffer, O.Ring, O.Frames * 2);",
		"    this.State = new Int32Array(O.Buffer, O.State, 4);",
		"    this.Mask = O.Frames - 1;",
		"  }",
		"  process(Inputs, Outputs) {",
		"    var Out = Outputs[0], L = Out[0], R = Out.length > 1 ? Out[1] : null, N = L.length;",
		// State word 3 = 2 asks the worklet to stop before the ring is freed: it answers 3 and returns false, so the
		// browser calls it no more and it never reads the freed memory
		"    if (Atomics.load(this.State, 3) >= 2) {",
		"      Atomics.store(this.State, 3, 3); L.fill(0); if (R) { R.fill(0); }",
		"      return false;",
		"    }",
		"    var Read = Atomics.load(this.State, 0) >>> 0, Write = Atomics.load(this.State, 1) >>> 0;",
		"    if (((Write - Read) >>> 0) < N) {",
		"      L.fill(0); if (R) { R.fill(0); }",
		"      if (Atomics.load(this.State, 3) !== 0) { Atomics.add(this.State, 2, 1); }",
		"      return true;",
		"    }",
		"    for (var I = 0; I < N; ++I) {",
		"      var K = ((Read + I) & this.Mask) * 2;",
		"      L[I] = this.Ring[K]; if (R) { R[I] = this.Ring[K + 1]; }",
		"    }",
		"    Atomics.store(this.State, 0, (Read + N) | 0);",
		"    return true;",
		"  }",
		"}",
		"registerProcessor('ue-feed', UEFeed);"
	].join("\n");
	var Url = URL.createObjectURL(new Blob([Source], { type: "application/javascript" }));
	Context.audioWorklet.addModule(Url).then(function() {
		if (Device.Closed) {
			return;   // Torn down before the module loaded: no node over the freed ring
		}
		var Node = new AudioWorkletNode(Context, "ue-feed", {
			numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
			processorOptions: { Buffer: HEAPF32.buffer, Ring: RingOffset, State: StateOffset, Frames: RingFrames } });
		Node.connect(Context.destination);
		Module["ueAudioNode"] = Node;
		Device.Node = Node;
		console.log("WebAudio: worklet running at " + Context.sampleRate + " Hz, context " + Context.state);
	}).catch(function(Error) {
		console.log("WebAudio: worklet failed: " + Error);
	});
	var Resume = function() { if (Context.state !== "running" && !Device.Closed) { Context.resume(); } };
	Device.Resume = Resume;
	window.addEventListener("pointerdown", Resume);
	window.addEventListener("keydown", Resume);
	Context.resume();
	return Context.sampleRate | 0;
});

/** Main thread: 1 when the device's worklet node exists (it may still call process and read the ring), else 0 */
EM_JS(int, AudioMixerWebAudio_HasNode, (double StateOffset), {
	var Devices = Module["ueAudioDevices"];
	var Device = Devices && Devices[StateOffset];
	return (Device && Device.Node && Device.Context.state !== "closed") ? 1 : 0;
});

/**
 * (Teardown never closed the AudioContext, so the worklet kept reading the freed ring and each new device
 * added a context and window listeners): main thread: disconnects the node, removes the listeners and closes the context.
 */
EM_JS(void, AudioMixerWebAudio_Destroy, (double StateOffset), {
	var Devices = Module["ueAudioDevices"];
	var Device = Devices && Devices[StateOffset];
	if (!Device) {
		return;
	}
	Device.Closed = true;
	window.removeEventListener("pointerdown", Device.Resume);
	window.removeEventListener("keydown", Device.Resume);
	if (Device.Node) {
		try { Device.Node.disconnect(); } catch (Error) {}
		if (Module["ueAudioNode"] === Device.Node) { delete Module["ueAudioNode"]; }
	}
	if (Module["ueAudioContext"] === Device.Context) { delete Module["ueAudioContext"]; }
	Device.Context.close().catch(function() {});
	delete Devices[StateOffset];
	console.log("WebAudio: context closed");
});

namespace Audio
{
	class FMixerPlatformWebAudio : public IAudioMixerPlatformInterface
	{
	public:
		static constexpr uint32 RingFrames = 8192; // a power of two: the counters wrap with the index
		static constexpr int32 NumChannels = 2;

		virtual ~FMixerPlatformWebAudio() override
		{
			if (bInitialized)
			{
				TeardownHardware();
			}
		}

		virtual FString GetPlatformApi() const override { return TEXT("WebAudio"); }

		virtual bool InitializeHardware() override
		{
			if (bInitialized)
			{
				return false;
			}
			if (IAudioMixer::ShouldRecycleThreads())
			{
				CreateNullDeviceThread([] {}, 1.0f, true);
			}
			// The ring and its state words live in one block that teardown frees only once the worklet has stopped
			Shared = new FShared;
			Ring = Shared->Ring;
			State = Shared->State;
			FMemory::Memzero(Shared->Ring, sizeof(Shared->Ring));
			for (std::atomic<int32>& Word : Shared->State)
			{
				Word.store(0);
			}
			struct FArgs { double Ring; double State; int32 Frames; int32 Rate; int32 Result; };
			FArgs Args{ double(UPTRINT(Ring)), StateKey(), int32(RingFrames), GetPlatformSettings().SampleRate, 0 };
			emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void* Arg)
			{
				FArgs* A = static_cast<FArgs*>(Arg);
				A->Result = AudioMixerWebAudio_Create(A->Ring, A->State, A->Frames, A->Rate);
			}, &Args);
			ContextSampleRate = Args.Result;
			UE_LOG(LogAudioMixerWebAudio, Display, TEXT("WebAudio: context at %d Hz%s"), ContextSampleRate,
				ContextSampleRate ? TEXT("") : TEXT(" (none: the null device renders)"));
			bInitialized = true;
			return true;
		}

		virtual bool TeardownHardware() override
		{
			if (!bInitialized)
			{
				return true;
			}
			StopAudioStream();
			CloseAudioStream();
			ReleaseShared();
			bInitialized = false;
			return true;
		}

		/** The key of this device's record in the page (Module.ueAudioDevices): its state words' address */
		double StateKey() const { return double(UPTRINT(State)); }

		/**
		 * Stop the worklet, close the context, then free the ring. The worklet reads the ring from the
		 * browser's audio thread: it is asked to stop through state word 3 (2 = stop, it answers 3 and returns false), and the
		 * block is freed only after that answer, or when no node exists. Without an answer in 250 ms the block is kept (64 KB):
		 * a leak is safer than a worklet reading freed memory.
		 */
		void ReleaseShared()
		{
			if (!Shared)
			{
				return;
			}
			bool bSafe = true;
			const TCHAR* How = TEXT("no context");
			if (ContextSampleRate > 0)
			{
				struct FArgs { double Key; int32 Result; };
				FArgs Args{ StateKey(), 0 };
				State[3].store(2);
				emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void* Arg)
				{
					FArgs* A = static_cast<FArgs*>(Arg);
					A->Result = AudioMixerWebAudio_HasNode(A->Key);
				}, &Args);
				How = TEXT("no worklet node");
				if (Args.Result)
				{
					const double Deadline = FPlatformTime::Seconds() + 0.25;
					while (State[3].load() != 3 && FPlatformTime::Seconds() < Deadline)
					{
						FPlatformProcess::SleepNoStats(0.002f);
					}
					bSafe = State[3].load() == 3;
					How = bSafe ? TEXT("worklet stopped") : TEXT("worklet did not answer");
				}
				emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void* Arg)
				{
					AudioMixerWebAudio_Destroy(static_cast<FArgs*>(Arg)->Key);
				}, &Args);
			}
			UE_LOG(LogAudioMixerWebAudio, Display, TEXT("WebAudio: closed (%s; ring %s)"), How, bSafe ? TEXT("freed") : TEXT("kept"));
			if (bSafe)
			{
				delete Shared;
			}
			Shared = nullptr;
			Ring = nullptr;
			State = nullptr;
		}

		virtual bool IsInitialized() const override { return bInitialized; }

		virtual bool GetNumOutputDevices(uint32& OutNumOutputDevices) override
		{
			OutNumOutputDevices = 1;
			return true;
		}

		virtual bool GetOutputDeviceInfo(const uint32 InDeviceIndex, FAudioPlatformDeviceInfo& OutInfo) override
		{
			OutInfo.DeviceId = TEXT("WebAudio");
			OutInfo.Name = TEXT("WebAudio");
			OutInfo.SampleRate = ContextSampleRate > 0 ? ContextSampleRate : GetPlatformSettings().SampleRate;
			OutInfo.Format = EAudioMixerStreamDataFormat::Float;
			OutInfo.NumChannels = NumChannels;
			OutInfo.OutputChannelArray = { EAudioMixerChannel::FrontLeft, EAudioMixerChannel::FrontRight };
			OutInfo.bIsSystemDefault = true;
			return true;
		}

		virtual bool GetDefaultOutputDeviceIndex(uint32& OutDefaultDeviceIndex) const override
		{
			OutDefaultDeviceIndex = AUDIO_MIXER_DEFAULT_DEVICE_INDEX;
			return true;
		}

		virtual bool OpenAudioStream(const FAudioMixerOpenStreamParams& Params) override
		{
			if (!bInitialized || AudioStreamInfo.StreamState != EAudioOutputStreamState::Closed)
			{
				return false;
			}
			OpenStreamParams = Params;
			AudioStreamInfo.Reset();
			AudioStreamInfo.OutputDeviceIndex = Params.OutputDeviceIndex;
			AudioStreamInfo.AudioMixer = Params.AudioMixer;
			AudioStreamInfo.NumOutputFrames = Params.NumFrames;
			AudioStreamInfo.NumBuffers = Params.NumBuffers;
			GetOutputDeviceInfo(0, AudioStreamInfo.DeviceInfo);
			AudioStreamInfo.DeviceInfo.SampleRate = Params.SampleRate;
			Staging.SetNumZeroed(Params.NumFrames * NumChannels);
			AudioStreamInfo.StreamState = EAudioOutputStreamState::Open;
			return true;
		}

		virtual bool CloseAudioStream() override
		{
			if (AudioStreamInfo.StreamState == EAudioOutputStreamState::Closed)
			{
				return false;
			}
			StopAudioStream();
			AudioStreamInfo.StreamState = EAudioOutputStreamState::Closed;
			return true;
		}

		virtual bool StartAudioStream() override
		{
			if (!bInitialized || (AudioStreamInfo.StreamState != EAudioOutputStreamState::Open && AudioStreamInfo.StreamState != EAudioOutputStreamState::Stopped))
			{
				return false;
			}
			BeginGeneratingAudio();
			if (ContextSampleRate > 0)
			{
				bStop.store(false);
				State[3].store(1);
				// A stream stopped while dropping starts over: not stalled until the worklet again reads nothing for half a second
				LastReadTime = 0.0;
				bDropping = false;
				if (!WantsAudioThread() || !StartAudioThread())
				{
					Feeder = FRunnableThread::Create(&FeederRunnable, TEXT("WebAudioFeeder"), 128 * 1024, TPri_AboveNormal);
				}
			}
			else
			{
				StartRunningNullDevice();
			}
			AudioStreamInfo.StreamState = EAudioOutputStreamState::Running;
			return true;
		}

		virtual bool StopAudioStream() override
		{
			if (!bInitialized || AudioStreamInfo.StreamState == EAudioOutputStreamState::Stopped || AudioStreamInfo.StreamState == EAudioOutputStreamState::Closed)
			{
				return true;
			}
			if (bAudioThreadRunning)
			{
				bStop.store(true);
				pthread_join(AudioThread, nullptr);
				bAudioThreadRunning = false;
				State[3].store(0);
				bAudioThread = false;   // the mixer's suspended fake render thread ends with StopGeneratingAudio
			}
			else if (Feeder)
			{
				bStop.store(true);
				Feeder->WaitForCompletion();
				delete Feeder;
				Feeder = nullptr;
				State[3].store(0);
			}
			else if (bIsUsingNullDevice)
			{
				StopRunningNullDevice();
			}
			if (AudioStreamInfo.StreamState == EAudioOutputStreamState::Running)
			{
				StopGeneratingAudio();
			}
			return true;
		}

		virtual FAudioPlatformDeviceInfo GetPlatformDeviceInfo() const override { return AudioStreamInfo.DeviceInfo; }

		/** ReadNextBuffer hands the mixer's next buffer here, on the feeder thread */
		virtual void SubmitBuffer(const uint8* Buffer) override
		{
			FMemory::Memcpy(Staging.GetData(), Buffer, Staging.Num() * sizeof(float));
		}

		virtual FString GetDefaultDeviceName() override { return TEXT("WebAudio"); }
		/** The project's Wasm target settings (AudioMaxChannels and the rest), as Wasapi and SDL read theirs: the engine
		 *  default of 32 voices culled the collapse's layers (the game sets 96 on Windows). Single-threaded (iOS, -nothreading)
		 *  SingleThreadedAudioSampleRate and SingleThreadedAudioMaxChannels in the same section, when set, replace
		 *  AudioSampleRate and AudioMaxChannels: the mixer then renders on the game thread inside the phone's tab budget (or on
		 *  the one audio thread, -WebAudioThread, which shares the phone's cores and memory) */
		virtual FAudioPlatformSettings GetPlatformSettings() const override
		{
			const TCHAR* Section = FPlatformProperties::GetRuntimeSettingsClassName();
			FAudioPlatformSettings Settings = FAudioPlatformSettings::GetPlatformSettings(Section);
			if (!FPlatformProcess::SupportsMultithreading())
			{
				int32 Value = 0;
				if (GConfig->GetInt(Section, TEXT("SingleThreadedAudioSampleRate"), Value, GEngineIni) && Value > 0)
				{
					Settings.SampleRate = FMath::Max(Value, 8000);
				}
				if (GConfig->GetInt(Section, TEXT("SingleThreadedAudioMaxChannels"), Value, GEngineIni) && Value > 0)
				{
					Settings.MaxChannels = Value;
				}
			}
			return Settings;
		}

		virtual void ResumeContext() override {}
		virtual void SuspendContext() override {}

		/** Writes the mixer's next buffer into the ring when the ring holds TargetFill frames or fewer; false when it is full enough */
		bool FeedOneBuffer(uint32 TargetFill)
		{
			const uint32 Frames = uint32(Staging.Num() / NumChannels);
			const uint32 Read = uint32(State[0].load());
			const uint32 Write = uint32(State[1].load());
			if (!bIsDeviceInitialized)
			{
				return false;
			}
			const bool bStalled = IsWorkletStalled(Read);
			if (Write - Read > TargetFill)
			{
				return bStalled && DropOneBuffer(Frames);
			}
			ReadNextBuffer();
			State[4].store(UnderrunCount);
			for (uint32 Frame = 0; Frame < Frames; ++Frame)
			{
				const uint32 Index = ((Write + Frame) & (RingFrames - 1)) * NumChannels;
				Ring[Index] = Staging[Frame * NumChannels];
				Ring[Index + 1] = Staging[Frame * NumChannels + 1];
			}
			State[1].store(int32(Write + Frames));
			return true;
		}

		/** Whether the worklet has read nothing for half a second: the browser holds the context suspended (no input yet) */
		bool IsWorkletStalled(uint32 Read)
		{
			const double Now = FPlatformTime::Seconds();
			if (Read != LastRead || LastReadTime == 0.0)
			{
				if (bDropping)
				{
					bDropping = false;
					UE_LOG(LogAudioMixerWebAudio, Log, TEXT("WebAudio: the browser plays again; the mixer's buffers go to it"));
				}
				LastRead = Read;
				LastReadTime = Now;
				return false;
			}
			return (Now - LastReadTime) > 0.5;
		}

		/**
		 * While the worklet is stalled, takes and drops one mixer buffer per buffer of real time. The mixer pumps its command
		 * queue only as it renders, so with nothing taking its buffers that queue grows without bound.
		 */
		bool DropOneBuffer(uint32 Frames)
		{
			const double Now = FPlatformTime::Seconds();
			if (!bDropping)
			{
				bDropping = true;
				NextDrop = Now;
				// What the ring still holds is from before the stall: silence, not stale sound, when the browser plays again
				const uint32 Read = uint32(State[0].load());
				const uint32 Write = uint32(State[1].load());
				for (uint32 Frame = Read; Frame != Write; ++Frame)
				{
					const uint32 Index = (Frame & (RingFrames - 1)) * NumChannels;
					Ring[Index] = 0.0f;
					Ring[Index + 1] = 0.0f;
				}
				UE_LOG(LogAudioMixerWebAudio, Log, TEXT("WebAudio: the browser plays nothing (audio suspended until the first input); the mixer runs on and its buffers are dropped"));
			}
			if (Now < NextDrop)
			{
				return false;
			}
			const double BufferSeconds = double(Frames) / double(FMath::Max(AudioStreamInfo.DeviceInfo.SampleRate, 8000));
			NextDrop = FMath::Max(NextDrop + BufferSeconds, Now - 0.1);
			ReadNextBuffer();
			State[4].store(UnderrunCount);
			return true;
		}

		/** The ring's fill target: three mixer buffers on a feeder thread; six when the game thread feeds it, once a frame */
		uint32 TargetFill() const
		{
			const uint32 Frames = uint32(Staging.Num() / NumChannels);
			const uint32 Buffers = (FPlatformProcess::SupportsMultithreading() || bAudioThread) ? 3 : 6;
			// at least one worklet render quantum (128 frames) beyond a buffer, or a small callback size (-AudioCallbackBufferFrameSize=16)
			// leaves the ring below what the worklet needs to play anything; and fed once a frame (single-threaded), at least 125 ms,
			// more than a game frame, whatever the buffer size (16 frames x 6 is 2 ms)
			constexpr uint32 RenderQuantum = 128;
			uint32 Floor = RenderQuantum + Frames;
			if (!FPlatformProcess::SupportsMultithreading())
			{
				Floor = FMath::Max<uint32>(Floor, uint32(FMath::Max(ContextSampleRate, 8000) / 8));
			}
			return FMath::Min<uint32>(FMath::Max<uint32>(Frames * Buffers, Floor), RingFrames - Frames);
		}

		void LogCounters(double& NextLog)
		{
			if (FPlatformTime::Seconds() >= NextLog)
			{
				NextLog = FPlatformTime::Seconds() + 10.0;
				// underruns: worklet callbacks that found the ring empty (a gap); mixer underruns: buffers the feeder took before
				// the mixer had rendered them (silence written into the ring)
				UE_LOG(LogAudioMixerWebAudio, Display, TEXT("WebAudio: %u frames played, %u written, %d underruns, %d mixer underruns (%s)"),
					uint32(State[0].load()), uint32(State[1].load()), State[2].load(), UnderrunCount, FeederName());
			}
		}

		/** The feeder thread: keeps the ring ahead of the worklet */
		uint32 Feed()
		{
			double NextLog = FPlatformTime::Seconds() + 10.0;
			while (!bStop.load())
			{
				if (!FeedOneBuffer(TargetFill()))
				{
					FPlatformProcess::SleepNoStats(0.002f);
				}
				LogCounters(NextLog);
			}
			return 0;
		}

		/** -nothreading: the fake feeder thread's tick, on the game thread once a frame; tops the ring up and returns */
		void FeedTick()
		{
			if (bStop.load())
			{
				return;
			}
			const uint32 Target = TargetFill();
			// The mixer renders in its own fake-thread tick, which fills its output queue once a frame, and the ring's deeper target
			// can take more buffers than that queue holds: a pop of a buffer the mixer has not rendered is zero-filled (silence after
			// start-up or a hitch). So each buffer the ring takes is rendered here first, when the queue has room for it. At most one
			// target's worth of buffers a tick: where mixing is slower than real time the worklet drains as fast as this fills, and an
			// open-ended loop would never hand the game thread back
			const uint32 Frames = uint32(Staging.Num() / NumChannels);
			const uint32 MaxBuffers = FMath::Max<uint32>(1, Target / FMath::Max<uint32>(Frames, 1) + 1);
			for (uint32 Fed = 0; Fed < MaxBuffers; ++Fed)
			{
				if (AudioStreamInfo.StreamState == EAudioOutputStreamState::Running && bIsDeviceInitialized)
				{
					OutputBuffer.MixNextBuffer();
				}
				if (!FeedOneBuffer(Target))
				{
					break;
				}
			}
			LogCounters(TickNextLog);
		}

		/**
		 * -nothreading with one audio thread (-WebAudioThread, or bSingleThreadedAudioThread in the project's Wasm target settings;
		 * -NoWebAudioThread turns the setting off): the rest of the engine stays single-threaded
		 */
		static bool WantsAudioThread()
		{
			if (FPlatformProcess::SupportsMultithreading() || FParse::Param(FCommandLine::Get(), TEXT("NoWebAudioThread")))
			{
				return false;
			}
			bool bSetting = false;
			GConfig->GetBool(FPlatformProperties::GetRuntimeSettingsClassName(), TEXT("bSingleThreadedAudioThread"), bSetting, GEngineIni);
			return bSetting || FParse::Param(FCommandLine::Get(), TEXT("WebAudioThread"));
		}

		/** With its own audio thread the mixer hands commands to it as to a render thread with threads (this device only) */
		virtual bool RendersOnOwnThread() const override { return bAudioThread || IAudioMixerPlatformInterface::RendersOnOwnThread(); }

		/**
		 * One real pthread renders the mixer and feeds the ring (RenderAndFeed) in place of the fake render and feeder threads the
		 * game thread ticks (FRunnableThread::Create makes only fake threads under -nothreading). The mixer hands it commands through
		 * RendersOnOwnThread, and renders sources in line (no task-graph workers). Nothing has rendered yet, so the handoff can still
		 * change here. False (and the game thread keeps rendering) when the thread does not start.
		 */
		bool StartAudioThread()
		{
			IConsoleVariable* Serial = IConsoleManager::Get().FindConsoleVariable(TEXT("au.DisableParallelSourceProcessing"));
			if (!Serial || !AudioRenderThread.IsValid())
			{
				UE_LOG(LogAudioMixerWebAudio, Warning, TEXT("WebAudio: no audio thread (the mixer has no render thread); the game thread renders"));
				return false;
			}
			const int32 SerialBefore = Serial->GetInt();
			Serial->Set(1, ECVF_SetByCode);
			AudioRenderThread->Suspend(true);
			bAudioThread = true;
			pthread_attr_t Attr;
			pthread_attr_init(&Attr);
			pthread_attr_setstacksize(&Attr, 1024 * 1024);   // what the mixer's render thread gets on threaded Wasm
			const int Result = pthread_create(&AudioThread, &Attr, [](void* Owner) -> void*
			{
				static_cast<FMixerPlatformWebAudio*>(Owner)->RenderAndFeed();
				return nullptr;
			}, this);
			pthread_attr_destroy(&Attr);
			if (Result != 0)
			{
				bAudioThread = false;
				AudioRenderThread->Suspend(false);
				Serial->Set(SerialBefore, ECVF_SetByCode);   // the game thread renders as without the audio thread
				UE_LOG(LogAudioMixerWebAudio, Warning, TEXT("WebAudio: the audio thread did not start (pthread_create %d); the game thread renders"), Result);
				return false;
			}
			bAudioThreadRunning = true;
			UE_LOG(LogAudioMixerWebAudio, Display, TEXT("WebAudio: one audio thread renders and feeds (the engine runs without threads)"));
			return true;
		}

		/** The audio thread: renders mixer buffers until the mixer's queue is full, as its render thread does, and keeps the ring ahead */
		uint32 RenderAndFeed()
		{
			emscripten_set_thread_name(pthread_self(), "WebAudioThread");
			FScopedFTZFloatMode FTZ;
			FMemory::SetupTLSCachesOnCurrentThread();
			double NextLog = FPlatformTime::Seconds() + 10.0;
			while (!bStop.load())
			{
				IAudioMixerPlatformInterface::Tick();
				if (!FeedOneBuffer(TargetFill()))
				{
					FPlatformProcess::SleepNoStats(0.002f);
				}
				LogCounters(NextLog);
			}
			// As the render thread does when it ends: the source manager's last commands
			OpenStreamParams.AudioMixer->OnAudioStreamShutdown();
			FMemory::ClearAndDisableTLSCachesOnCurrentThread();
			return 0;
		}

		const TCHAR* FeederName() const
		{
			return bAudioThread ? TEXT("audio thread") : FPlatformProcess::SupportsMultithreading() ? TEXT("feeder thread") : TEXT("game thread");
		}

	private:
		struct FFeederRunnable : public FRunnable, public FSingleThreadRunnable
		{
			explicit FFeederRunnable(FMixerPlatformWebAudio* InOwner) : Owner(InOwner) {}
			FMixerPlatformWebAudio* Owner;
			virtual uint32 Run() override { return Owner->Feed(); }
			// Without threads FRunnableThread::Create makes a fake thread only for a runnable with this interface
			virtual FSingleThreadRunnable* GetSingleThreadInterface() override { return this; }
			virtual void Tick() override { Owner->FeedTick(); }
		};
		FFeederRunnable FeederRunnable{ this };
		pthread_t AudioThread{};          // StartAudioThread's thread, while bAudioThreadRunning
		std::atomic<bool> bAudioThread{ false };   // this device renders and feeds on AudioThread (RendersOnOwnThread, read by the mixer on both threads)
		bool bAudioThreadRunning = false;
		double TickNextLog = 0.0;   // FeedTick's next counters line
		uint32 LastRead = 0;        // the worklet's read counter when last seen to move, and when (IsWorkletStalled)
		double LastReadTime = 0.0;
		double NextDrop = 0.0;      // DropOneBuffer's next buffer while bDropping
		bool bDropping = false;
		struct FShared
		{
			std::atomic<int32> State[5];              // frames read, frames written, underruns, running (2 stop, 3 stopped), mixer underruns
			float Ring[RingFrames * NumChannels];     // stereo frames
		};
		FShared* Shared = nullptr;    // shared with the worklet (Freed by ReleaseShared only)
		float* Ring = nullptr;
		std::atomic<int32>* State = nullptr;
		TArray<float> Staging;
		FRunnableThread* Feeder = nullptr;
		std::atomic<bool> bStop{ false };
		int32 ContextSampleRate = 0;
		bool bInitialized = false;
	};
}

class FAudioMixerModuleWebAudio : public IAudioDeviceModule
{
public:
	virtual bool IsAudioMixerModule() const override { return true; }

	virtual void StartupModule() override
	{
		IAudioDeviceModule::StartupModule();
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		FModuleManager::Get().LoadModuleChecked(TEXT("AudioMixerCore"));
#endif
	}

	virtual FAudioDevice* CreateAudioDevice() override
	{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		return new Audio::FMixerDevice(new Audio::FMixerPlatformWebAudio());
#else
		return nullptr;
#endif
	}
	virtual Audio::IAudioMixerPlatformInterface* CreateAudioMixerPlatformInterface() override
	{
#if !defined(UE_COMPILE_AUDIO_MIXER) || UE_COMPILE_AUDIO_MIXER
		return new Audio::FMixerPlatformWebAudio();
#else
		return nullptr;
#endif
	}
};

IMPLEMENT_MODULE(FAudioMixerModuleWebAudio, AudioMixerWebAudio);
