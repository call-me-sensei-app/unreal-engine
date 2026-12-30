// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Wasm-specific target settings (TargetRules.WasmPlatform).

using EpicGames.Core;

namespace UnrealBuildTool
{
	/// <summary>
	/// Wasm-specific target settings
	/// </summary>
	public class WasmTargetRules
	{
		/// <summary>Keep the wasm64 code but lower it to 32-bit memory at link (-sMEMORY64=2), so browsers without Memory64
		/// (Safari, iOS) run the build. The heap is capped at 4 GB. On by default; -NoWasmLowerMemory64 on the UBT command line
		/// links real Memory64 (Chrome and Firefox only)</summary>
		[CommandLine("-WasmLowerMemory64", Value = "true")]
		[CommandLine("-NoWasmLowerMemory64", Value = "false")]
		public bool bLowerMemory64 = true;

		/// <summary>Initial wasm heap in MB. The heap grows past it as needed (up to MaximumMemoryMB), so this is a starting size,
		/// not a limit. 512 rather than 1024: on an iPhone, where the tab gets one ~1.95 GB budget for CPU and GPU memory together,
		/// Lyra died in the menu with 1024 and played a match with 512 (Lyra's heap tops out at about 500 MB on the mobile tier).
		/// 256 made the heap grow during the first map load, and a shader read then failed</summary>
		[CommandLine("-WasmInitialMemoryMB=")]
		public int InitialMemoryMB = 512;

		/// <summary>Maximum wasm heap in MB</summary>
		[CommandLine("-WasmMaximumMemoryMB=")]
		public int MaximumMemoryMB = 4096;

		/// <summary>Main (game) thread stack in KB</summary>
		public int StackSizeKB = 4096;

		/// <summary>Default stack of other pthreads in KB</summary>
		public int DefaultPthreadStackKB = 1024;

		/// <summary>The pthread pool size expression (JavaScript, evaluated at start-up). A large game starts about 51 pthreads
		/// (2x the task-graph workers, which Wasm creates up front, plus about 28 fixed threads); each one past the pool waits
		/// serially for a new Worker to load. Lyra's threads peaked at W+21 with sound (W+18 without) at 4-16 cores, all started
		/// before READY (measured, with two of them WasmFS fetch threads, which now run on the page's IO worker:
		/// WasmIoWorker.h), and the task graph's standby workers (-oversubscriptionratio above 1) add 2-3 later, so W+27 covers them;
		/// each idle pool Worker costs about 20 MiB of renderer memory in Chrome (and a pool below the peak costs 0.4-1 s of READY).
		/// iOS gets 1 (the engine's pthread): the pool loads before main, every Worker holds its own instance of the module there
		/// (WebKit: a copy of its function table each), the page runs the engine with -nothreading (wasm-loader.js), and its file
		/// reads run on the page's IO worker, a plain Worker with no instance. With ?threads=1 iOS gets 3 and starts more on demand.
		/// The page's audio thread (wasm-profile.js audioThread: -WebAudioThread, one pthread rendering sound) adds one to iOS's 1.
		/// Android gets 24: the page runs both mobile tiers there with 2 task-graph workers (wasm-compat.js: -WebWorkerThreads=2),
		/// and Lyra peaked at 22 pthreads with sound on the deferred tier (21 on forward), all started by ready, so 24 is the peak
		/// plus 2. Each idle pool Worker holds about 30 MB of renderer memory (its own instance of the module), and W+33 made 37 at
		/// 8 cores and 45 at 16. A project that starts more pthreads on Android sets its own pool (AndroidPthreadPoolSize).
		/// An Android device on the desktop tier starts its threads past the pool one Worker load at a time. The page's choice comes
		/// first, window.ueProfile.poolSize: a device profile's (Build/Template/wasm-profile.js, the page's ue-profile-[class] meta,
		/// content "pool=N"), else the threading settings' (wasm-compat.js threading(): the class's ue-pool-[class] override, 1 on a
		/// class set single-threaded off iOS (plus 1 for the audio thread and 1 for the OPFS proxy thread where Saved is on OPFS),
		/// 3 on an iOS set threaded); without one the rules above apply (bracket names: the
		/// closure pass keeps them). The page's value is used only when it is a whole number from 1 to 128 (the pool is made by
		/// counting it down, so a negative or fractional size would make Workers until the tab dies), and a value that cannot be
		/// read or converted counts as none; otherwise the rules apply</summary>
		[CommandLine("-WasmPthreadPoolSize=")]
		public string PthreadPoolSize = "((()=>{try{return((n)=>Number.isInteger(n)&&n>=1&&n<=128?n:0)(Number((globalThis['ueProfile']||{})['poolSize']))}catch(e){return 0}})()||((/iPhone|iPad|iPod/.test(navigator.userAgent)||(/Macintosh/.test(navigator.userAgent)&&navigator.maxTouchPoints>1))?(/[?&]threads=1(?![^&])/.test(location.search)?3:1+((globalThis['ueProfile']||{})['audioThread']?1:0)):/Android/.test(navigator.userAgent)?24:Math.max(2,Math.min(navigator.hardwareConcurrency-4,12))+27))";

		/// <summary>Emscripten's allocator (-sMALLOC=): mimalloc, or dlmalloc (mimalloc grew wasm memory from
		/// 1.07 to 2.89 GB during the load and kept it, dlmalloc stayed at 1 GiB at equal speed; emmalloc by default
		/// (a three-cycle soak peaked at 1.19 GB against mimalloc's 3.48 GB)). Read by the link and by Core's memory statistics (WASM_MALLOC_NAME); the engine's precompiled Core (installed, or -UsePrecompiled in a shared build environment) is compiled for the default, so UBT refuses dlmalloc, none and names Emscripten lacks there (with bOverrideBuildEnvironment it only warns about dlmalloc and none), and with an installed engine a target may set only the default unless it sets bOverrideBuildEnvironment (Engine/Platforms/Wasm/Docs/README.md, section 2). Set from a target, or -WasmMalloc=dlmalloc on the UBT command line</summary>
		[CommandLine("-WasmMalloc=")]
		[RequiresUniqueBuildEnvironment]
		public string Malloc = "emmalloc";

		/// <summary>Compile with WebAssembly SIMD (-msimd128)</summary>
		[RequiresUniqueBuildEnvironment]
		public bool bSimd128 = true;

		/// <summary>Emulate SSE through Emscripten's headers (-msse4.1, needs bSimd128): UE's SSE vector math
		/// (WASM_SSE_EMULATION, PLATFORM_ENABLE_VECTORINTRINSICS); its scalar fallback lacks functions Chaos and VectorVM use</summary>
		[RequiresUniqueBuildEnvironment]
		public bool bSseEmulation = true;

		/// <summary>Link for Node as well as the browser, and exit the runtime when main returns (smoke programs)</summary>
		public bool bNodeSmoke = false;

		/// <summary>Write DWARF to a separate file (-gseparate-dwarf)</summary>
		[CommandLine("-WasmSeparateDwarf")]
		public bool bSeparateDwarf = false;

		/// <summary>UE 5.9: write the crash backend's Breakpad symbols at build time: &lt;Game&gt;.wasm.psym beside the .js, from the
		/// linked .wasm (the file that ships: staging copies it unchanged) and its symbol map (Build/Tools/deploy/wasm_psym.py,
		/// Docs/CrashReporting.md). A build product (a symbol file), so an installed engine's UnrealGame carries its .psym, and UAT
		/// stages it into the debug folder. Function records only (bPsymLines adds lines): a post-build step of seconds (Lyra
		/// Development: 7 to 14 s). Default: on build machines only (IsBuildMachine=1, Unreal.IsBuildMachine), so local links stay
		/// as fast as without it. -WasmPsym or -NoWasmPsym on the UBT command line, bWritePsym in the Wasm engine ini's
		/// [WasmCrashSymbols] section (its own: saving Project Settings rewrites the settings' section; a project's Platforms/Wasm/Config/WasmEngine.ini, or the engine's for an
		/// installed engine's UnrealGame), or WasmPlatform.bWritePsym in the Target.cs</summary>
		[CommandLine("-WasmPsym", Value = "true")]
		[CommandLine("-NoWasmPsym", Value = "false")]
		[ConfigFile(ConfigHierarchyType.Engine, "WasmCrashSymbols", "bWritePsym")]
		public bool bWritePsym = UnrealBuildBase.Unreal.IsBuildMachine();

		/// <summary>UE 5.9: line records in the crash backend's Breakpad symbols (&lt;Game&gt;.wasm.psym, which it also writes:
		/// Docs/CrashReporting.md). Default: on build machines only (IsBuildMachine=1, Unreal.IsBuildMachine), as bWritePsym, so a
		/// build machine's crash symbols name lines; off for local builds. Without it the .psym names the functions
		/// only, from the symbol map, and the build is as without crash symbols. With it, the compiles add -gline-tables-only
		/// (DWARF 4, no code change), the link writes the DWARF to &lt;Game&gt;.wasm.debug.wasm (em++ -gseparate-dwarf) and then gives
		/// the shipped .wasm the code bytes the link without DWARF writes (Build/Link/dwarf_post_link.py); Lyra Development's link
		/// goes from 29 s to 199 s. Only in a link that runs
		/// no Binaryen optimizer (-O1, with or without -WasmDFE: Development, DebugGame and Debug by default), where Binaryen keeps
		/// the DWARF valid at no cost to the code; an optimizing link (Shipping and Test, -O3) ignores it, since Binaryen would
		/// then optimize less. -WasmPsymLines or -NoWasmPsymLines on the UBT command line, bPsymLines in [WasmCrashSymbols], or
		/// WasmPlatform.bPsymLines in the Target.cs, each over the default</summary>
		[CommandLine("-WasmPsymLines", Value = "true")]
		[CommandLine("-NoWasmPsymLines", Value = "false")]
		[ConfigFile(ConfigHierarchyType.Engine, "WasmCrashSymbols", "bPsymLines")]
		[RequiresUniqueBuildEnvironment]
		public bool bPsymLines = UnrealBuildBase.Unreal.IsBuildMachine();

		/// <summary>UE 5.9: keep the wasm name section (em++ --profiling-funcs), so a trap's or an abort's stack in the browser
		/// and in Node names its functions in every configuration. Code is unchanged; the wasm grows by the names (WasmRuntimeTest
		/// Development: a 3.47 MB name section in a 16.15 MB wasm, before Brotli). Default false; -WasmKeepNames on the UBT command line</summary>
		[CommandLine("-WasmKeepNames")]
		public bool bKeepNames = false;

		/// <summary>UE 5.9: keep the build machine's source paths in __FILE__ and debug info. By default every configuration
		/// maps the engine, project and emsdk folders to /Engine, /Project and /emsdk (-ffile-prefix-map), so no stage carries an
		/// absolute path (the release scan); -WasmSeparateDwarf keeps them too outside Shipping and Test, so a debugger finds the sources. Default
		/// false; -WasmKeepSourcePaths on the UBT command line</summary>
		[CommandLine("-WasmKeepSourcePaths")]
		public bool bKeepSourcePaths = false;

		/// <summary>Keep automation tests (WITH_DEV_AUTOMATION_TESTS) in the build, for EngineTest's functional tests in the
		/// browser. Off by default: the browser build has no automation tests otherwise. ResetTarget runs
		/// before a target's constructor, so a target that sets this also clears bForceDisableAutomationTests itself</summary>
		[CommandLine("-WasmAutomationTests")]
		public bool bAutomationTests = false;

		/// <summary>Build ICU into the web target (UE_ENABLE_ICU): named cultures, so -culture=, the browser language and a game's
		/// language setting apply with their translations; locale-aware number, date and plural rules; ICU's line breaking (CJK) and
		/// bidirectional text; ICU's regular expressions. About 0.8 MB more wasm to download (Brotli), plus the ICU data its stage
		/// carries (Engine/Content/Internationalization, the project's InternationalizationPreset). Off by default: the invariant culture,
		/// the engine's own formatting and the browser's RegExp, with no ICU code or data in the download. On the web this decides
		/// bCompileICU, whatever a target or a BuildSettings config sets it to; programs never get ICU. Needs an engine built from
		/// source (without -UsePrecompiled): UBT refuses a game whose ICU choice differs from the precompiled Core it links, whatever
		/// bOverrideBuildEnvironment says (every installed engine so far has no ICU). Pass -WasmICU on the UBT command line, or set
		/// it in a target's constructor inside a Wasm platform check (unguarded, other platforms' shared builds see a changed
		/// setting; with an installed engine built with -WasmICU, a Target.cs value also needs bOverrideBuildEnvironment). A
		/// UniqueIfNeeded target that changes it in its constructor gets a unique build environment. On the web, a target's own
		/// bCompileICU is ignored, with a warning when its constructor sets one the decision overrides</summary>
		[CommandLine("-WasmICU")]
		[RequiresUniqueBuildEnvironment]
		public bool bICU = false;

		/// <summary>The bCompileICU value the platform's ResetTarget wrote before the target's constructor, so ValidateTarget can tell
		/// a constructor's own bCompileICU from it (UEBuildWasm.cs). Not a setting</summary>
		internal bool bCompileICUAtReset = false;

		/// <summary>Non-Shipping links merge identical functions (Binaryen
		/// --duplicate-function-elimination), so a large game stays under the browser's 1,000,000-function limit at -O1, and its
		/// code is smaller: Lyra Development 258.6 -> 209.8 MB of wasm, and in Chrome 170-190 MB less renderer memory on the mobile
		/// tier (Shipping's -O3 link runs the pass already). On by default; -NoWASMDFE turns it off (-WASMDFE still accepted)</summary>
		[CommandLine("-WASMDFE")]
		[CommandLine("-NoWASMDFE", Value = "false")]
		public bool bDuplicateFunctionElimination = true;

		/// <summary>Compile modules at -Oz/-Os when their OptimizationLevel asks for size
		/// (OptimizeForSizeModules, -OptimizationLevel=Size). Opt-in (default false: the default -O3/-O2 everywhere); -WasmSizeOpt</summary>
		[CommandLine("-WasmSizeOpt")]
		[RequiresUniqueBuildEnvironment]
		public bool bHonorSizeOptimization = false;

		/// <summary>em++'s optimization level at link, which sets Binaryen's wasm-opt passes. Empty
		/// keeps the default (-O3 when the C++ configuration is Shipping, which Test also is; -O1 otherwise); -O1, -O2, -O3, -Os or
		/// -Oz override it. -WasmLinkOpt=-Oz on the UBT command line</summary>
		[CommandLine("-WasmLinkOpt=")]
		public string LinkOptimization = "";

		/// <summary>Link-time optimization, empty for none (default), "thin" or "full". Links of a
		/// large game take far longer; measure frame time before keeping it. -WASMLTO=thin on the UBT command line</summary>
		[CommandLine("-WASMLTO=")]
		[RequiresUniqueBuildEnvironment]
		public string LTO = "";

		/// <summary>Extra compiler arguments (for size: -fc++-static-destructors=thread-local drops the exit-time destructor
		/// registrations of globals; measure first)</summary>
		[RequiresUniqueBuildEnvironment]
		public string ExtraCompileArgs = "";

		/// <summary>Extra linker (em++) arguments</summary>
		public string ExtraLinkArgs = "";

		/// <summary>Swap libOodleData.a (~817 KB) for libOodleStub.a (~5 KB) when containers are served uncompressed with HTTP Brotli</summary>
		[CommandLine("-WasmStripOodle")]
		public bool bStripOodleData = false;

		/// <summary>Enable modern Wasm ISA extensions supported by Chrome Android 114+: -mextended-const -mtail-call -mrelaxed-simd -mmultivalue</summary>
		[CommandLine("-WasmModernISA")]
		[RequiresUniqueBuildEnvironment]
		public bool bModernWasmISA = false;

		/// <summary>Enable whole-program devirtualization and virtual function elimination (-fwhole-program-vtables -fvirtual-function-elimination) when LTO is enabled</summary>
		[CommandLine("-WasmWPVTables")]
		[RequiresUniqueBuildEnvironment]
		public bool bWholeProgramVTables = false;

		/// <summary>Pass -fvisibility-inlines-hidden at compile time and aggressive Binaryen size-reduction passes (--merge-similar-functions, --duplicate-function-elimination, --low-memory-unused, --strip-producers, --strip-target-features) at link time</summary>
		[CommandLine("-WasmAggressiveSize")]
		[RequiresUniqueBuildEnvironment]
		public bool bAggressiveBinaryenSize = false;

		/// <summary>Run Closure Compiler (--closure 1) on Shipping JS glue</summary>
		[CommandLine("-WasmClosure")]
		public bool bClosureCompiler = false;

		/// <summary>Partially evaluate static constructors at link time (-sEVAL_CTORS)</summary>
		[CommandLine("-WasmEvalCtors")]
		public bool bEvalCtors = false;

		/// <summary>Disable Emscripten setjmp/longjmp support (-sSUPPORT_LONGJMP=0) to drop SjLj codegen overhead</summary>
		[CommandLine("-WasmNoLongjmp")]
		[RequiresUniqueBuildEnvironment]
		public bool bNoLongjmp = false;

		/// <summary>Use -fc++-static-destructors=none (even stronger than thread-local) for non-exiting browser tabs</summary>
		[CommandLine("-WasmNoStaticDtorsNone")]
		[RequiresUniqueBuildEnvironment]
		public bool bNoStaticDestructorsNone = false;

		/// <summary>Build a zero-pthread, single-instance Wasm module (no -pthread, no PROXY_TO_PTHREAD, no SharedArrayBuffer/COOP/COEP)</summary>
		[CommandLine("-WasmNoPthread")]
		[RequiresUniqueBuildEnvironment]
		public bool bNoPthread = false;

		/// <summary>Link with -sFILESYSTEM=0 and direct in-memory/fetch platform file (drops Emscripten WasmFS + OPFS proxy worker + POSIX VFS)</summary>
		[CommandLine("-WasmMinimalFS")]
		[RequiresUniqueBuildEnvironment]
		public bool bMinimalFileSystem = false;

		/// <summary>Enable WebGPU Compatibility Mode (featureLevel:'compatibility') and lowered Android 11/12 GPU limits</summary>
		[CommandLine("-WasmWebGPUCompat")]
		[RequiresUniqueBuildEnvironment]
		public bool bWebGPUCompatMode = false;

		/// <summary>Compile and link the real UE 5.9 WebGL2RHI fallback alongside WebGPURHI so browsers without WebGPU automatically run the mobile forward tier on WebGL2</summary>
		[CommandLine("-WasmWebGL2Fallback", Value = "true")]
		[CommandLine("-NoWasmWebGL2Fallback", Value = "false")]
		[RequiresUniqueBuildEnvironment]
		public bool bCompileWebGL2Fallback = true;
	}

	/// <summary>
	/// Read-only wrapper for Wasm-specific target settings
	/// </summary>
	public class ReadOnlyWasmTargetRules
	{
		readonly WasmTargetRules Inner;

		/// <summary>Constructor</summary>
		public ReadOnlyWasmTargetRules(WasmTargetRules Inner)
		{
			this.Inner = Inner;
		}

#pragma warning disable CS1591
		public bool bLowerMemory64 => Inner.bLowerMemory64;
		public int InitialMemoryMB => Inner.InitialMemoryMB;
		public int MaximumMemoryMB => Inner.MaximumMemoryMB;
		public int StackSizeKB => Inner.StackSizeKB;
		public int DefaultPthreadStackKB => Inner.DefaultPthreadStackKB;
		public string PthreadPoolSize => Inner.PthreadPoolSize;
		public string Malloc => Inner.Malloc;
		public bool bSimd128 => Inner.bSimd128;
		public bool bSseEmulation => Inner.bSseEmulation;
		public bool bNodeSmoke => Inner.bNodeSmoke;
		public bool bSeparateDwarf => Inner.bSeparateDwarf;
		public bool bWritePsym => Inner.bWritePsym;
		public bool bPsymLines => Inner.bPsymLines;
		public bool bKeepNames => Inner.bKeepNames;
		public bool bKeepSourcePaths => Inner.bKeepSourcePaths;
		public bool bAutomationTests => Inner.bAutomationTests;
		public bool bICU => Inner.bICU;
		public bool bDuplicateFunctionElimination => Inner.bDuplicateFunctionElimination;
		public bool bHonorSizeOptimization => Inner.bHonorSizeOptimization;
		public string LinkOptimization => Inner.LinkOptimization;
		public string LTO => Inner.LTO;
		public string ExtraCompileArgs => Inner.ExtraCompileArgs;
		public string ExtraLinkArgs => Inner.ExtraLinkArgs;
		public bool bStripOodleData => Inner.bStripOodleData;
		public bool bModernWasmISA => Inner.bModernWasmISA;
		public bool bWholeProgramVTables => Inner.bWholeProgramVTables;
		public bool bAggressiveBinaryenSize => Inner.bAggressiveBinaryenSize;
		public bool bClosureCompiler => Inner.bClosureCompiler;
		public bool bEvalCtors => Inner.bEvalCtors;
		public bool bNoLongjmp => Inner.bNoLongjmp;
		public bool bNoStaticDestructorsNone => Inner.bNoStaticDestructorsNone;
		public bool bNoPthread => Inner.bNoPthread;
		public bool bMinimalFileSystem => Inner.bMinimalFileSystem;
		public bool bWebGPUCompatMode => Inner.bWebGPUCompatMode;
		public bool bCompileWebGL2Fallback => Inner.bCompileWebGL2Fallback;
#pragma warning restore CS1591
	}

	public abstract partial class TargetRules
	{
		/// <summary>
		/// Wasm-specific target settings.
		/// </summary>
		[ConfigSubObject]
		public WasmTargetRules WasmPlatform { get; init; } = new();
	}

	public partial class ReadOnlyTargetRules
	{
		/// <summary>
		/// Wasm-specific target settings.
		/// </summary>
		public ReadOnlyWasmTargetRules WasmPlatform => new(Inner.WasmPlatform);
	}
}
