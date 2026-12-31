# Unreal-as-a-Library (UEAL) — Embed Unreal Engine 5.9 inside Android, iOS, & React Native / Expo Apps

> [!IMPORTANT]
> All Unreal Engine source code and modifications are governed by the **Unreal Engine End User License Agreement (EULA)** in [LICENSE.txt](../LICENSE.txt) (https://www.unrealengine.com/eula). This feature is part of the independently maintained fork `call-me-sensei-app/unreal-engine` and is not affiliated with or endorsed by Epic Games, Inc.

This fork adds a **100% generic, opt-in Unreal-as-a-Library (UEAL)** embedding layer to Unreal Engine 5.9 so any native Android (Kotlin/Java), native iOS (Swift/Objective-C), React Native, or Expo application can embed a live 3D Unreal Engine 5.9 viewport directly inside a normal 2D view hierarchy — while preserving standard standalone APK/IPA packaging and rendering behavior whenever `bBuildAsLibrary` is not enabled.

---

## Verified Real-Device Results (`Samples/UnrealEmbedExpo`)

Both Android and iOS were built from the exact same `LowSpecBench` UE 5.9 project and tested live on physical hardware on BrowserStack (full-bleed 3D UE 5.9 scene with 6 animated skeletal characters + real-time CSM shadows rendered natively behind a translucent 2D React Native HUD):

| Platform & Physical Device | GPU / RHI | Library Artifact Size | Full Expo App Size | Live FPS (Frame Time) | Process RAM | JS ↔ UE Ping RTT | Pause / Unmount / Remount |
|---|---|---|---|---|---|---|---|
| **Android** — Motorola Moto G71 5G (Android 11) | Adreno 619 / GLES 3.2 | **`46.92 MiB`** `.aar` (`libUnreal.so` + `main.obb.png`) | **`96.28 MiB`** Release `.apk` | **59.2–60.6 FPS** (`16.5–16.9 ms`) | **357–365 MB** (auto-trimmed on detach) | **11–39 ms** | Pause→Unmount→Mount→Resume verified; automatic warm-remount `onReady` |
| **iOS** — iPhone 15 (iOS 17) | Apple A16 GPU / Metal ES3.1 | **`122.26 MiB`** uncompressed `.xcframework` (incl. `PrivacyInfo.xcprivacy`) | **`61.85 MiB`** unsigned Release `.ipa` | **29.9–30.2 FPS** (`33.1–33.4 ms`, default iOS 30 fps cap) | **166–204 MB** (`-26 MB` auto-trimmed on detach) | **11–33 ms** | Pause→Unmount→Mount→Resume verified; automatic warm-remount `onReady` |

### Visual Proof on Physical Devices

| Android (Moto G71 5G — Boot, 60.6 FPS, 39 ms RTT) | Android (Moto G71 5G — Controls: Jog + Cam Close, 14 ms RTT) | Android (Moto G71 5G — Remounted, 60.4 FPS, 11 ms RTT) |
|---|---|---|
| ![Moto G71 Boot](images/expo_ue59_motog71_boot.png) | ![Moto G71 Controls](images/expo_ue59_motog71_controls.png) | ![Moto G71 Remounted](images/expo_ue59_motog71_remounted.png) |

| iOS (iPhone 15 — Boot, 29.9 FPS, 182 MB RAM, 11 ms RTT) | iOS (iPhone 15 — Controls: Jog + Cam Close, 30.2 FPS) | iOS (iPhone 15 — Remounted, 30.0 FPS, 166 MB RAM) |
|---|---|---|
| ![iPhone 15 Boot](images/expo_ue59_iphone15_boot.png) | ![iPhone 15 Controls](images/expo_ue59_iphone15_controls.png) | ![iPhone 15 Remounted](images/expo_ue59_iphone15_remounted.png) |

---

## Architecture Overview

1. **Cross-Platform C++ Bridge (`Engine/Source/Runtime/UnrealEmbed/`)**
   - `FUnrealEmbedBridge`: Lock-protected bidirectional message queue (`Target`, `Method`, `Payload`), startup message buffering (messages sent before `UGameInstance` init are flushed cleanly once ready), and built-in `__embed` system commands (`ping`, `getMetrics`, `trimMemory`, `setPause`).
   - `UUnrealEmbedSubsystem` (`UGameInstanceSubsystem`): Exposes `OnHostMessage` (BlueprintAssignable), `SendMessageToHost(Target, Method, Payload)` (BlueprintCallable), and `FlushPendingHostMessages()` to any Unreal Actor, GameInstance, or Blueprint.
2. **Android Library Packaging & Host (`bBuildAsLibrary` / `-BuildAsLibrary`)**
   - Emits a self-contained `<Project>-Android-<Config>-arm64.aar` + `.dependencies.gradle` sidecar bundling `libUnreal.so`, `assets/main.obb.png` (cooked assets), stripped library `AndroidManifest.xml`, `proguard.txt`, and `UnrealEmbedHost` / `UnrealEmbedView` Java classes.
   - `UnrealEmbedView` (`FrameLayout` wrapping a `SurfaceView`) feeds native surface, touch, lifecycle, pause, and trim events directly over a real Unix pipe into `AndroidEventThreadWorker`, so the host `Activity` does **not** need to subclass `GameActivity`.
   - Runtime-gated (`FAndroidMisc::IsEmbeddedMode()`): standalone APK packaging and rendering paths remain unchanged when `bBuildAsLibrary` is off.
3. **iOS Library Packaging & Host (`bBuildAsLibrary` / `-BuildAsLibrary`)**
   - Compiles Unreal Engine as a monolithic `@rpath/<FrameworkName>.framework/<FrameworkName>` Mach-O dynamic library (`UE_BUILD_IOS_LIBRARY=1`, `BUILD_EMBEDDED_APP=1`) and packages `UnrealEngine.xcframework` + `UnrealEngine.podspec` with bundled `cookeddata/`, `uecommandline.txt`, `mute.caf`, `PrivacyInfo.xcprivacy`, pure Objective-C/Swift headers (`UnrealEngineHost.h`, `UnrealEmbedView.h`), and `Modules/module.modulemap`.
   - `FIOSPlatformMisc::GetUnrealBundlePath()` resolves cooked assets from `[NSBundle bundleForClass:[FUECoreBundleAnchor class]]` inside the dynamic framework rather than `mainBundle`.
   - `UnrealEngineHost` observes `UIApplication` lifecycle & memory-warning notifications automatically and owns a persistent `FIOSView` that reparents cleanly across `UnrealEmbedView` mount/unmount cycles — host apps do **not** need to subclass `IOSAppDelegate` or touch `AppDelegate.mm` / `AppDelegate.swift`.
4. **Generic Expo / React Native Module (`Extras/UnrealEmbed/expo-unreal-embed/`)**
   - Cross-platform `<UnrealView />` + `UnrealEmbed` JS/TS API + `withUnrealEngine` Expo Config Plugin that copies the Android `.aar` + applies its generated `.dependencies.gradle` sidecar and wires the iOS `UnrealEngine.xcframework` / `.podspec` automatically during `expo prebuild`.
5. **Runnable Sample App (`Samples/UnrealEmbedExpo/`)**
   - Complete Expo SDK 52 TypeScript demo showing translucent 2D React Native HUD controls composited natively above the 3D Unreal viewport, live telemetry, ping RTT, animation/camera switching, pause, memory trim, and mount/unmount stress testing.

---

## Building Library Artifacts from Your UE 5.9 Project

> [!IMPORTANT]
> **Required Toolchain:** Always build this fork using [`call-me-sensei-app/compiler-toolchain`](https://github.com/call-me-sensei-app/compiler-toolchain) (Angelo Clang 24 + `ld.lld` NDK overlay for Android, Angelo `ld64.lld` for macOS dev links, and `libAngeloSpirvOpt` for Android/iOS mobile shaders). See [docs/COMPILER_TOOLCHAIN.md](COMPILER_TOOLCHAIN.md).

> [!NOTE]
> **Clean-Clone Content Prerequisite for `LowSpecBench`:** Following Unreal Engine's root `.gitignore`, binary `Content/` assets are not tracked in Git. To reproduce the 6-character `LowSpecBench` demo scene from a fresh clone, copy or import Epic's Third Person Mannequin assets (`/Game/Characters/Mannequins/...`) into `LowSpecBench/Content/` first — or pass `-project=/path/to/YourProject.uproject` to package your own UE 5.9 project directly.

### 1. Android Self-Contained `.aar`

Enable via CLI `-BuildAsLibrary` (UAT forwards `-BuildAsLibrary` to UBT automatically; you can also set `bBuildAsLibrary=True` under `[/Script/AndroidRuntimeSettings.AndroidRuntimeSettings]` in `DefaultEngine.ini`):

```bash
./Engine/Build/BatchFiles/RunUAT.sh BuildCookRun \
  -project="$PWD/LowSpecBench/LowSpecBench.uproject" \
  -noP4 -platform=Android -cookflavor=ASTC -clientconfig=Shipping \
  -build -cook -stage -pak -package -archive \
  -archivedirectory="$PWD/LowSpecBench/Saved/LibraryAAR" \
  -BuildAsLibrary -ubtargs="-NoUBA" \
  -nocompileeditor -skipbuildeditor -utf8output
```

Output:
- `LowSpecBench/Saved/LibraryAAR/Android_ASTC/LowSpecBench-Android-Shipping-arm64.aar`
- `LowSpecBench/Saved/LibraryAAR/Android_ASTC/LowSpecBench-Android-Shipping-arm64.dependencies.gradle`

### 2. iOS Self-Contained `.xcframework` + `.podspec`

Enable via CLI `-BuildAsLibrary` (UAT forwards `-BuildAsLibrary` to UBT automatically; you can also set `bBuildAsLibrary=True` under `[/Script/IOSRuntimeSettings.IOSRuntimeSettings]` in `DefaultEngine.ini`; optional `-LibraryFrameworkName=UnrealEngine` — keep `UnrealEngine` when using `expo-unreal-embed`):

```bash
./Engine/Build/BatchFiles/RunUAT.sh BuildCookRun \
  -project="$PWD/LowSpecBench/LowSpecBench.uproject" \
  -noP4 -platform=IOS -clientconfig=Shipping \
  -build -cook -stage -pak -package -archive \
  -archivedirectory="$PWD/LowSpecBench/Saved/LibraryXCFramework" \
  -BuildAsLibrary -ubtargs="-NoUBA" \
  -nocompileeditor -skipbuildeditor -utf8output
```

Output:
- `LowSpecBench/Saved/LibraryXCFramework/IOS/UnrealEngine.xcframework`
- `LowSpecBench/Saved/LibraryXCFramework/IOS/UnrealEngine.podspec`

---

## Auto-Trim & Modular Opt-In Trimming for Unreal-as-a-Library

Cross-platform Auto-Trim ([docs/WEB_AUTO_TREE_SHAKING.md](WEB_AUTO_TREE_SHAKING.md)) applies directly to Unreal-as-a-Library builds (`100%` real `Engine/Source/` UE 5.9) and produces self-contained Android `.aar` + `.dependencies.gradle` and iOS `UnrealEngine.xcframework` + `UnrealEngine.podspec` artifacts:

Add `ApplyAutoTrimProfile();` to your game's `Source/<Game>.Target.cs` and build with `RunUAT.sh BuildCookRun ... -BuildAsLibrary`:
- **Automatic library-aware UBT profile (`AutoAndroidMinimal.json` / `AutoIOSMinimal.json`):** `BuildCookRun` and `TargetRules.ApplyAutoTrimProfile()` detect `-BuildAsLibrary` (or INI `bBuildAsLibrary=True`), pass `--build-as-library` to `Engine/Extras/AgentTools/ue59_auto_trim.py`, strip unused C++ subsystems (`bCompileNetworking`, `bCompileAudio`, `bCompileAudioMixer`, `bCompileSequencer`, `bCompileVR`, `bCompileMedia`, `bCompileRecast`, `bCompileIris`, `bCompileLandscape`, `bCompileNanite`, `bCompileChaosCollision`, `bStripOodleData`, etc.) and unused plugins (`Niagara`, `OnlineSubsystem`, `AndroidMedia`, `AvfMedia`, `AndroidFileServer`), keep the core `UnrealEmbed` runtime module intact, and clear `bNoStaticDestructors` on DLL/framework library targets automatically.
- **Permission & resource trimming in Shipping libraries:** When `bCompileNetworking=false` in Shipping, `UEDeployAndroid` omits `INTERNET`, `ACCESS_NETWORK_STATE`, and `ACCESS_WIFI_STATE` from the library `AndroidManifest.xml` (with `SecurityException` fallbacks in `NetworkChangedManager.java` & `GameActivity.java.template`). When `bCompileAudio=false`, Android library AARs omit `MODIFY_AUDIO_SETTINGS` and iOS `IOSLibraryPackager` skips bundling `mute.caf`.
- **Automatic soundness gate:** `BuildCookRun` runs `--verify-cooked` and `--verify-staged` against `AutoTrim.LinkedModules` + `AutoTrim.bCompile*` + `AutoTrim.bBuildAsLibrary` in the Shipping `.target` receipt before packaging. Disable all trimming at any time with `-NoAutoTrim` or `UE_DISABLE_AUTO_TRIM=1`.

---

## Using in React Native / Expo (`expo-unreal-embed`)

### 1. Configure `app.json`

```json
{
  "expo": {
    "plugins": [
      [
        "expo-unreal-embed",
        {
          "androidAarPath": "../../LowSpecBench/Saved/LibraryAAR/Android_ASTC/LowSpecBench-Android-Shipping-arm64.aar",
          "iosXcframeworkPath": "../../LowSpecBench/Saved/LibraryXCFramework/IOS/UnrealEngine.xcframework",
          "iosPodspecPath": "../../LowSpecBench/Saved/LibraryXCFramework/IOS/UnrealEngine.podspec",
          "iosFrameworkName": "UnrealEngine"
        }
      ]
    ]
  }
}
```

> [!TIP]
> The Config Plugin automatically applies the matching `.dependencies.gradle` sidecar alongside `androidAarPath` (or a custom `androidDependenciesPath`), never downgrades a host project's higher `androidMinSdkVersion` or `iosDeploymentTarget`, and requires `iosFrameworkName` to be `"UnrealEngine"` to match `ExpoUnrealEmbed`'s Swift module import.

### 2. Render 3D Behind 2D React Native UI

```tsx
import { StyleSheet, View } from 'react-native';
import { UnrealEmbed, UnrealView } from 'expo-unreal-embed';

export function My3DScreen() {
  return (
    <View style={StyleSheet.absoluteFill}>
      <UnrealView
        style={StyleSheet.absoluteFill}
        autoTrimOnDetach
        onReady={() => UnrealEmbed.ping()}
        onMessage={({ nativeEvent: { target, method, payload } }) => {
          console.log('From UE:', target, method, payload);
        }}
      />
      {/* Standard React Native 2D UI composites directly on top */}
    </View>
  );
}
```

### 3. Prebuild & Build the Included Demo (`Samples/UnrealEmbedExpo`)

```bash
cd Samples/UnrealEmbedExpo
npm install

# Android Release APK
npx expo prebuild --platform android --clean
(cd android && ./gradlew assembleRelease)

# iOS Release (Xcode)
npx expo prebuild --platform ios --clean --no-install
(cd ios && pod install)
open ios/UnrealEmbedDemo.xcworkspace
```

---

## Using from Native Android / iOS / Unreal C++

### Unreal C++ / Blueprints

```cpp
if (UUnrealEmbedSubsystem* Embed = GetGameInstance()->GetSubsystem<UUnrealEmbedSubsystem>())
{
    Embed->OnHostMessage.AddDynamic(this, &AMyActor::HandleHostMessage);
    Embed->FlushPendingHostMessages();
    Embed->SendMessageToHost(TEXT("MyScene"), TEXT("stateChanged"), TEXT("{\"ready\":true}"));
}
```

### Native Android (Kotlin)

```kotlin
val view = com.epicgames.unreal.UnrealEmbedView(activity)
view.setHostActivity(activity)
view.setReadyListener {
    com.epicgames.unreal.UnrealEmbedHost.sendMessage("MyScene", "setPose", "wave")
}
container.addView(view)
```

### Native iOS (Swift)

```swift
import UnrealEngine

let view = UnrealEmbedView(frame: container.bounds)
view.onReady = {
    UnrealEngineHost.shared().sendMessage(toUnreal: "MyScene", method: "setPose", payload: "wave")
}
container.addSubview(view)
```
