// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The Wasm project settings (Project Settings > Platforms > Wasm). One section for every web option
// [/Script/WasmTargetPlatform.WasmTargetSettings] in the Wasm platform's Engine config: the page reads the Wasm hierarchy
// (BaseWasmEngine.ini and the project's Platforms/Wasm/Config/WasmEngine.ini on top of DefaultEngine.ini) and saves to the
// project's Platforms/Wasm/Config/WasmEngine.ini (GetConfigOverridePlatform). UBT, UAT, the cooker
// and the page read the keys from config, so nothing at run time loads this class. UAT writes the page fields into the staged
// index.html's <meta> tags (Engine/Platforms/Wasm/Docs/PageContract.md lists them); the defaults here are the template's.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "UObject/SoftObjectPath.h"
#include "WasmTargetSettings.generated.h"

UENUM(BlueprintType)
enum class EWasmStartMode : uint8
{
	/** The cover lifts as soon as the game is ready (sound starts on the first click or key) */
	Auto,
	/** The cover waits for a click once the game is ready (that click starts sound and takes the pointer) */
	Click,
};

UENUM(BlueprintType)
enum class EWasmMobilePolicy : uint8
{
	/** Phones and tablets get a warning, the game still loads */
	Warn,
	/** Phones and tablets get a message instead of the game (nothing is downloaded) */
	Block,
	/** No message for phones and tablets */
	Allow,
};

UENUM(BlueprintType)
enum class EWasmCrashReportFormat : uint8
{
	/** CrashReportClient's upload (the Data Router format: a zlib-compressed CR1 container of CrashContext.runtime-xml and
	 *  WasmCrashInfo.json, with its AppID/AppVersion/AppEnvironment/UploadType/UserID query), which the engine's crash
	 *  pipeline accepts */
	CrashReportClient,
	/** One JSON POST: kind, the binaries' sha1s, the crash context's type, GUID, error location and call stack, and the
	 *  context itself (its listed fields only) */
	Json,
};

UENUM(BlueprintType)
enum class EWasmCrashReportDetail : uint8
{
	/** The allowlisted report: the error's location, the call stacks, the build, memory figures, the web graphics tier and the
	 *  browser's name; no ID of the player or the browser, no command line, log, game data or free text */
	Minimal,
	/** What CrashReportClient sends from a desktop game: the engine's crash context with its IDs (LoginId; EpicAccountId only
	 *  when the player allows contact in the page's send dialog) and the game's log (the project's [CrashReportClient]
	 *  bSendLogFile) */
	Standard,
};

UENUM(BlueprintType)
enum class EWasmPersistentStorage : uint8
{
	/** Ask the browser to keep the game's files at page load */
	Load,
	/** Ask once the game is ready (some browsers show a prompt) */
	Ready,
	/** Never ask */
	Never,
};

/** How an installed game opens (the web app manifest's display; a browser without a mode falls back to the next one down) */
UENUM(BlueprintType)
enum class EWasmAppDisplayMode : uint8
{
	/** The whole screen, without the system's status and navigation bars (Android); iPhone, iPad and desktop browsers open it as
	 *  Standalone */
	Fullscreen,
	/** A window of its own without the browser's bars (iPhone and iPad keep the status bar over the game) */
	Standalone,
	/** As Standalone, with a few browser controls (back, reload) */
	MinimalUi,
};

/** The orientation an installed game opens in (the web app manifest's orientation: Android holds it, Safari on iPhone and iPad
 *  ignores it) */
UENUM(BlueprintType)
enum class EWasmAppOrientation : uint8
{
	/** As the device is held */
	Any,
	/** Landscape only */
	Landscape,
	/** Portrait only */
	Portrait,
};

/** How the engine runs on one class of device (the page passes -nothreading for SingleThreaded) */
UENUM(BlueprintType)
enum class EWasmThreadingMode : uint8
{
	/** One thread: no task-graph workers, render or audio threads (the fewest Workers and the least memory) */
	SingleThreaded,
	/** The engine's threads, each a Web Worker with its own instance of the module */
	Threaded,
};

/** What a link's ?args= may pass to the engine (the arguments go first on the command line) */
UENUM(BlueprintType)
enum class EWasmQueryArgs : uint8
{
	/** By configuration: All in Debug and Development, Safe in Test and Shipping */
	Default,
	/** Every argument (a shared link can pass -ExecCmds, -ini: overrides, another map) */
	All,
	/** Only the page's allow-list (a map under /Game/, -culture=, -WebQualityPreset=, -WebScreenPercentage=, -tier switches);
	 *  the rest are dropped with a PAGE ARGS line */
	Safe,
	/** None */
	Off,
};

UCLASS(config = Engine, defaultconfig, BlueprintType)
class WASMTARGETPLATFORM_API UWasmTargetSettings : public UObject
{
	GENERATED_BODY()

public:
	/** Writes these settings to the project's Platforms/Wasm/Config/WasmEngine.ini (for scripts and agents: Python, MCP; the
	 *  editor's Project Settings page saves on its own). True when the file was written */
	UFUNCTION(BlueprintCallable, Category = "Wasm")
	bool SaveToProjectConfig()
	{
		return TryUpdateDefaultConfigFile();
	}

	/** The Wasm platform's config hierarchy, as UBT, UAT, the cooker and the web build read these keys: without it the page showed
	 *  the editor's Engine hierarchy (no BaseWasmEngine.ini, no Platforms/Wasm/Config/WasmEngine.ini) and saved to
	 *  DefaultEngine.ini, where a project's Wasm platform ini overrides it */
	virtual const TCHAR* GetConfigOverridePlatform() const override
	{
		return TEXT("Wasm");
	}

	// ---- Page ---------------------------------------------------------------------------------------------------------

	/** The page title and the cover's heading; empty: the project name */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString PageTitle;

	/** When the loading cover lifts */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	EWasmStartMode StartMode = EWasmStartMode::Auto;

	/** Device pixels per CSS pixel for the render target (1: the canvas renders at CSS resolution) */
	UPROPERTY(EditAnywhere, config, Category = "Page", meta = (ClampMin = "0.5", ClampMax = "4"))
	float MaxDevicePixelRatio = 1.0f;

	/** UE command-line switches every load gets (after the page's ?args=). The default (the template's ue-args) keeps the task
	 *  graph inside Chrome's Worker limit with a few standby workers */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString PageArgs = TEXT("-TaskGraphUseDynamicThreadCreation=1 -oversubscriptionratio=1.25 -NoLogThread");

	/** What a link's ?args= may pass (meta ue-query-args). Default: everything in Development, an allow-list in Test and
	 *  Shipping */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	EWasmQueryArgs QueryArgs = EWasmQueryArgs::Default;

	/** Extra switches for Firefox only (for example a cheaper auto exposure, where pipelines compile one at a time) */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString FirefoxArgs;

	/** The key hint shown while playing, as Key=Text pairs: "Esc=Menu;Tab=Controls". Empty: no hint */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString KeyHint;

	/** An https link the end card offers when the game ends, and its text */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString EndLinkUrl;

	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString EndLinkText;

	/** An intro shell: the page path of a script the project stages through Build/Wasm/Template (for example
	 *  "shell/intro.js"); it registers with ue.shell and plays while the engine boots. Empty: none */
	UPROPERTY(EditAnywhere, config, Category = "Page")
	FString IntroShellScript;

	// ---- Branding ------------------------------------------------------------------------------------------------

	/** The accent colour (#rrggbb): browser theme colour, loading bar and key caps. Empty: the template's */
	UPROPERTY(EditAnywhere, config, Category = "Branding")
	FString ThemeColor;

	/** The loading cover's background colour (#rrggbb). Empty: the template's dark gradient */
	UPROPERTY(EditAnywhere, config, Category = "Branding")
	FString CoverBackgroundColor;

	/** An image shown on the loading cover (png, jpg or webp), staged as splash.<ext> */
	UPROPERTY(EditAnywhere, config, Category = "Branding", meta = (FilePathFilter = "Image files (*.png;*.jpg;*.webp)|*.png;*.jpg;*.jpeg;*.webp", RelativeToGameDir))
	FFilePath SplashImage;

	/** The page icon (png or ico), staged as favicon.<ext>. Empty: none (no favicon request either) */
	UPROPERTY(EditAnywhere, config, Category = "Branding", meta = (FilePathFilter = "Icons (*.png;*.ico)|*.png;*.ico", RelativeToGameDir))
	FFilePath FaviconFile;

	// ---- Install ------------------------------------------------------------------------------------------------------
	// A progressive web app, opt-in: with bInstallable UAT stages the web app manifest (manifest.webmanifest, from the template)
	// and the icons, and links them from the page (Engine/Platforms/Wasm/Docs/PageContract.md, "Installing the game"). The theme
	// and cover colours above are the manifest's theme and background colours

	/** Players can install the game (Add to Home Screen on iPhone and iPad, Install in Chrome and Edge), which then opens from its
	 *  own icon without the browser's bars. Off by default: no manifest, and browsers do not offer to install it */
	UPROPERTY(EditAnywhere, config, Category = "Install")
	bool bInstallable = false;

	/** The name under the home-screen icon (about 12 characters show in full). Empty: the page title */
	UPROPERTY(EditAnywhere, config, Category = "Install", meta = (EditCondition = "bInstallable"))
	FString AppShortName;

	/** The installed game's icon: a square png, 512x512 or larger (browsers scale it to each size), staged as app-icon.png. Empty:
	 *  the template's Unreal Engine icon */
	UPROPERTY(EditAnywhere, config, Category = "Install", meta = (FilePathFilter = "PNG files (*.png)|*.png", RelativeToGameDir, EditCondition = "bInstallable"))
	FFilePath AppIcon;

	/** Android's adaptive icon: a square png, 512x512 or larger, whose art fits in the middle 80% (the launcher cuts the rest to
	 *  its own shape), staged as app-icon-maskable.png. Empty: Android shrinks the icon onto a plain background */
	UPROPERTY(EditAnywhere, config, Category = "Install", meta = (FilePathFilter = "PNG files (*.png)|*.png", RelativeToGameDir, EditCondition = "bInstallable"))
	FFilePath AppMaskableIcon;

	/** How the installed game opens */
	UPROPERTY(EditAnywhere, config, Category = "Install", meta = (EditCondition = "bInstallable"))
	EWasmAppDisplayMode AppDisplayMode = EWasmAppDisplayMode::Fullscreen;

	/** The orientation the installed game opens in (Android; Safari on iPhone and iPad ignores it) */
	UPROPERTY(EditAnywhere, config, Category = "Install", meta = (EditCondition = "bInstallable"))
	EWasmAppOrientation AppOrientation = EWasmAppOrientation::Any;

	// ---- Compatibility ------------------------------------------------------------------------------------------------

	/** Below this many logical CPUs the player gets a warning */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility", meta = (ClampMin = "0"))
	int32 MinLogicalCpus = 4;

	/** Below this much device memory (GB, as the browser reports it) the player gets a warning */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility", meta = (ClampMin = "0"))
	int32 MinDeviceMemoryGB = 8;

	/** WebGPU features the cooked textures need, comma separated; a GPU without them gets a message */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility")
	FString RequiredTextureFeatures = TEXT("texture-compression-bc");

	/** Phones and tablets */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility")
	EWasmMobilePolicy MobileDevices = EWasmMobilePolicy::Warn;

	/** The line browsers other than Chrome read; empty: the built-in line; "none": no line */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility")
	FString OtherBrowserAdvice;

	/** A link offered to players whose browser, GPU or device cannot run the game (a native build, a store page): an absolute http or https URL, shown as a link on every card that says the game can't run in this browser, on this GPU or on this device; empty: no link */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility")
	FString NativeBuildUrl;

	/** The first-visit GPU timing check picks a starting resolution (its budget is a placeholder: measure before enabling) */
	UPROPERTY(EditAnywhere, config, Category = "Compatibility")
	bool bGpuCheckPicksResolution = false;

	// ---- Error reports ---------------------------------------------------------------------------------------

	/** An https endpoint that takes the crash report when the game stops with an error, in every build configuration
	 *  (Shipping too); CrashReportDetail says what the report holds (Docs/CrashReporting.md). Empty: nothing is ever uploaded */
	UPROPERTY(EditAnywhere, config, Category = "Error reports")
	FString CrashReportUrl;

	/** True: the error card offers "Send a report" and nothing leaves before the click. False: the report goes at once */
	UPROPERTY(EditAnywhere, config, Category = "Error reports")
	bool bCrashReportAsksFirst = true;

	/** What CrashReportUrl takes: one JSON POST (the default, the format the page sent before), or CrashReportClient's upload
	 *  (a crash backend such as the Data Router) */
	UPROPERTY(EditAnywhere, config, Category = "Error reports")
	EWasmCrashReportFormat CrashReportFormat = EWasmCrashReportFormat::Json;

	/** What a report holds. Minimal (the default): an allowlist of the context's fields, no ID of the player or the browser, no
	 *  command line, log or free text. Standard: what CrashReportClient sends from a desktop game (the crash context with its
	 *  IDs, the account ID only when the player allows contact in the send dialog, and the game's log as the project's
	 *  [CrashReportClient] bSendLogFile says). Either way the player's comment and the contact opt-in come only from the send
	 *  dialog (Docs/CrashReporting.md) */
	UPROPERTY(EditAnywhere, config, Category = "Error reports")
	EWasmCrashReportDetail CrashReportDetail = EWasmCrashReportDetail::Minimal;

	/** Also report the engine's first four distinct ensures, as non-fatal reports (only when bCrashReportAsksFirst is False:
	 *  the game goes on, so nobody is asked) */
	UPROPERTY(EditAnywhere, config, Category = "Error reports")
	bool bCrashReportEnsures = false;

	/** Also report a stop that ran out of memory (the page's out-of-memory card, or the engine's OutOfMemory crash context). Off
	 *  by default: on phones and tablets most of them are the browser's memory limit for the tab, not a bug */
	UPROPERTY(EditAnywhere, config, Category = "Error reports")
	bool bCrashReportOutOfMemory = false;

	// (no setting here sends the game's log: a minimal report never carries it, and a standard one sends it as
	// [CrashReportClient] bSendLogFile says, Docs/CrashReporting.md. An older ini's bCrashReportIncludeLog is skipped as an
	// unknown key)
	// (the crash symbols' bWritePsym and bPsymLines are UnrealBuildTool's, in the ini's own [WasmCrashSymbols] section: saving
	// these settings rewrites this section, and would drop keys that are not settings here; Docs/CrashReporting.md)

	// ---- Renderer -----------------------------------------------------------------------------------------------------

	/** Cook the mobile renderer's deferred shading path (SP_WEBGPU_ES3_1_DEFERRED) beside the mobile forward tier
	 *  (SP_WEBGPU_ES3_1, always cooked); the page picks deferred on a desktop-class GPU and forward elsewhere. On by default
	 *  (as in BaseWasmEngine.ini); False cooks the forward tier only */
	UPROPERTY(EditAnywhere, config, Category = "Renderer")
	bool bTargetMobileDeferredTier = true;

	/** Cook the desktop renderer tier (SP_WEBGPU_SM5) beside the mobile tier; the page picks one per GPU */
	UPROPERTY(EditAnywhere, config, Category = "Renderer")
	bool bTargetDesktopTier = false;

	/** Cook the WebGL2 mobile forward fallback tier (SP_WEBGL2 / SF_WEBGL2) beside the WebGPU tiers; staged loose so
	 *  WebGPU browsers download 0 bytes of WebGL2 shaders, while browsers without WebGPU automatically fall back to WebGL2 */
	UPROPERTY(EditAnywhere, config, Category = "Renderer")
	bool bTargetWebGL2Fallback = false;

	// ---- Input --------------------------------------------------------------------------------------------------------
	// The on-screen keyboard's text bar (FWasmPlatformTextField): on a phone or a tablet a text box's text shows in a bar above
	// the keyboard while the player types. Read by the game when a text box first asks for the keyboard

	/** How long the text bar waits before it shows, in milliseconds, counted from the moment the browser reports the
	 *  keyboard. A browser reports it when the keyboard starts to slide up and gives no word of when it has arrived, so this
	 *  is the wait that brings the bar in over the last stretch of the slide: 150 fits Android's slide (about 275 ms).
	 *  0 shows the bar at once, over the game until the keyboard reaches it */
	UPROPERTY(EditAnywhere, config, Category = "Input", meta = (ClampMin = "0", ClampMax = "1000", DisplayName = "Keyboard text bar reveal delay (ms)"))
	int32 KeyboardTextBarRevealDelayMs = 150;

	/** How long the text bar takes to fade in after that wait, in milliseconds (the Android setting's
	 *  VirtualKeyboardInputFadeInMs). 0 shows it without a fade */
	UPROPERTY(EditAnywhere, config, Category = "Input", meta = (ClampMin = "0", ClampMax = "1000", DisplayName = "Keyboard text bar fade-in (ms)"))
	int32 KeyboardTextBarFadeInMs = 100;

	// ---- Threading and sound ------------------------------------------------------------------------------------------
	// Per device class, read by the page (wasm-compat.js threading()) from the metas UAT writes: ue-threads-ios|android|desktop
	// (single, threaded), ue-sound-* (1, 0) and ue-pool-* (0: automatic). A link's ?threads=1|0 and ?sound=1|0 override them

	/** iPhone and iPad (iPadOS's desktop-class Safari too). SingleThreaded by default: WebKit copies the module's data and table
	 *  into every pthread's Worker and the tab's memory limit allows few. A link's ?threads=1 or ?threads=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|iOS", meta = (DisplayName = "Threading"))
	EWasmThreadingMode IOSThreadingMode = EWasmThreadingMode::SingleThreaded;

	/** Sound on iPhone and iPad. SingleThreaded, the mixer runs on its own audio thread where the page runs it
	 *  (bSingleThreadedAudioThread; on iOS 26 and earlier only with bUseAudioThreadOnIOS26AndBelow), else on the game thread,
	 *  where sound can stutter on shader compiles and long frames. A link's ?sound=1 or ?sound=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|iOS", meta = (DisplayName = "Enable Sound"))
	bool bIOSEnableSound = true;

	/** Single-threaded with sound: one pthread of its own renders the mixer and feeds the page's audio worklet, so sound plays on
	 *  through long game-thread frames (hitches, level loads), for one more Worker (WebKit: one more copy of the module's data).
	 *  UAT writes it to the page's ue-audio-thread meta (-WebAudioThread, one more pthread in the iOS pool); off, the mixer runs
	 *  on the game thread. On iOS 26 and earlier it is off unless bUseAudioThreadOnIOS26AndBelow is on. A link's ?audiothread=1
	 *  or ?audiothread=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|iOS", meta = (DisplayName = "Audio Thread (single-threaded)", EditCondition = "bIOSEnableSound"))
	bool bSingleThreadedAudioThread = true;

	/** The audio thread (bSingleThreadedAudioThread) on iPhones and iPads whose WebKit is 26 or earlier too (the page tells them
	 *  apart by WebAssembly.Suspending, which WebKit 27 has). Off by default: on WebKit 26 the audio thread's Worker holds its own
	 *  instance of the module, and with a template-size Development build that took the tab past the browser's memory cap during
	 *  engine start; there the mixer runs on the game thread. Every build configuration follows it: Test and Shipping start without
	 *  it on iOS 26 too, and on for them is on for Development as well. UAT writes it to the page's ue-audio-thread-ios26 meta. A
	 *  link's ?audiothread=1 or ?audiothread=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|iOS", meta = (DisplayName = "Audio Thread on iOS 26 and Earlier", EditCondition = "bIOSEnableSound && bSingleThreadedAudioThread"))
	bool bUseAudioThreadOnIOS26AndBelow = false;

	/** The pthread pool (Workers made before the engine starts) on iPhone and iPad. 0: automatic (1 single-threaded: the engine's
	 *  thread; 3 threaded, more starting on demand). A device profile's pool=N (ue-profile-ios) wins over it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|iOS", meta = (DisplayName = "Pthread Pool Size (0 = automatic)", ClampMin = "0", ClampMax = "128"))
	int32 IOSPthreadPoolSize = 0;

	/** Android phones and tablets. A link's ?threads=1 or ?threads=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|Android", meta = (DisplayName = "Threading"))
	EWasmThreadingMode AndroidThreadingMode = EWasmThreadingMode::Threaded;

	/** Sound on Android. SingleThreaded, the engine's single-threaded mixer runs on the game thread, so sound can stutter on
	 *  shader compiles and long frames. A link's ?sound=1 or ?sound=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|Android", meta = (DisplayName = "Enable Sound"))
	bool bAndroidEnableSound = true;

	/** The pthread pool on Android. 0: automatic (1 single-threaded; threaded, the build's PthreadPoolSize expression:
	 *  24, Lyra's peak of 22 plus 2; a project that starts more pthreads sets its own). A device profile's pool=N
	 *  (ue-profile-android) wins over it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|Android", meta = (DisplayName = "Pthread Pool Size (0 = automatic)", ClampMin = "0", ClampMax = "128"))
	int32 AndroidPthreadPoolSize = 0;

	/** Desktop browsers (Windows, macOS, Linux, ChromeOS). A link's ?threads=1 or ?threads=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|Desktop", meta = (DisplayName = "Threading"))
	EWasmThreadingMode DesktopThreadingMode = EWasmThreadingMode::Threaded;

	/** Sound on desktop browsers. SingleThreaded, the engine's single-threaded mixer runs on the game thread, so sound can
	 *  stutter on shader compiles and long frames. A link's ?sound=1 or ?sound=0 overrides it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|Desktop", meta = (DisplayName = "Enable Sound"))
	bool bDesktopEnableSound = true;

	/** The pthread pool on desktop browsers. 0: automatic (1 single-threaded; threaded, the build's PthreadPoolSize
	 *  expression: min(cores - 4, 12) + 27, at least 29). A device profile's pool=N (ue-profile-desktop) wins over it */
	UPROPERTY(EditAnywhere, config, Category = "Threading and sound|Desktop", meta = (DisplayName = "Pthread Pool Size (0 = automatic)", ClampMin = "0", ClampMax = "128"))
	int32 DesktopPthreadPoolSize = 0;

	// ---- Data cache and packaging -------------------------------------------------------------------------------------

	/** For hosts that cannot send the isolation headers (COOP/COEP; a plain static host): the service worker adds them and
	 *  the page reloads once under it. Off for hosts that send them (templates/ in Build/Tools/deploy) */
	UPROPERTY(EditAnywhere, config, Category = "Data cache")
	bool bInjectIsolationHeaders = false;

	/** When the page asks the browser to keep the game's files */
	UPROPERTY(EditAnywhere, config, Category = "Data cache")
	EWasmPersistentStorage PersistentStorage = EWasmPersistentStorage::Load;

	/** Brotli quality of the staged files for Test and Shipping (11: smallest download, slowest packaging) */
	UPROPERTY(EditAnywhere, config, Category = "Packaging", meta = (ClampMin = "1", ClampMax = "11"))
	int32 BrotliQualityRelease = 11;

	/** Brotli quality for Development and Debug stages (fast restage) */
	UPROPERTY(EditAnywhere, config, Category = "Packaging", meta = (ClampMin = "1", ClampMax = "11"))
	int32 BrotliQualityDevelopment = 5;

	/** Compress the pak and IoStore containers with the packaging settings' format (Oodle). On by default: with
	 *  Oodle in wasm, Kraken containers start as soon as or sooner than raw ones with Brotli siblings and halve the browser
	 *  cache. Off stages them uncompressed */
	UPROPERTY(EditAnywhere, config, Category = "Packaging")
	bool bCompressContainers = true;

	/** A build without ICU (the default; -WasmICU builds it in) has only the invariant culture, so its stage keeps no ICU data and,
	 *  of each localization target staged from source, only the native culture's .locres; cooked culture data (chunked
	 *  localization targets, localized assets) follows the cook's cultures (-CookCultures). Off stages every culture the project
	 *  lists, for a game that makes its own cultures (FInternationalization::AddCustomCulture). Read by the web staging */
	UPROPERTY(EditAnywhere, config, Category = "Packaging")
	bool bStageOnlyNativeCultureWithoutICU = true;

	/** The folder, relative to the project, of the shader hot lists: ShaderHotList-<format>-<platform>.txt, one 16-digit hex
	 *  shader hash per line (the shaders the game's pipelines use). For each list, IoStore groups that format's library shaders
	 *  listed apart from unlisted, so start-up reads touch only the listed groups; in a chunked build a mobile tier's list also
	 *  moves the never-listed groups to that tier's cold shader container, loaded after start-up (see ShaderColdContainers).
	 *  Empty: Build/Wasm/ShaderHotLists. No list: the engine's grouping */
	UPROPERTY(EditAnywhere, config, Category = "Packaging")
	FString ShaderHotListDirectory;

	/** Where the code of a format's never-listed shader groups goes, as <format>-<platform>:<container> (for example
	 *  SF_WEBGPU_ES3_1-SP_WEBGPU_ES3_1:pakchunk5): a container of the project's chunk layout that the page loads after start-up.
	 *  Only a format with a hot list. Without an entry, a mobile tier's format (SF_WEBGPU_ES3_1, SF_WEBGPU_ES3_1_DEFERRED) in a
	 *  chunked build puts them in its tier's cold shader container (BaseWasmPakFileRules.ini [WasmForwardTierCold],
	 *  [WasmDeferredTierCold]; bDisabled=true there turns it off), which only that tier loads, after start-up; any other format's
	 *  groups stay in their library's container. An entry for a mobile format names a chunk every tier loads instead */
	UPROPERTY(EditAnywhere, config, Category = "Packaging")
	TArray<FString> ShaderColdContainers;
};
