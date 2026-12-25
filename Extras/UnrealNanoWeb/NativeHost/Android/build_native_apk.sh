#!/usr/bin/env bash
# Packages a pure-native Tier 1 Android ARM64 APK OR drop-in .aar (ZERO WebView, ZERO libc++_shared.so, 16 KB page aligned!)
# using Angelo Clang 24 + ld.lld.
# Usage:
#   build_native_apk.sh <native_dist_dir> <out.apk|out.aar> [manifest_xml] [extra_assets_dir]
set -euo pipefail

DIST_DIR="${1:?Usage: $0 <native_dist_dir> <out.apk|out.aar> [manifest_xml] [extra_assets_dir]}"
OUT_PATH="${2:?Usage: $0 <native_dist_dir> <out.apk|out.aar> [manifest_xml] [extra_assets_dir]}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MANIFEST="${3:-$DIST_DIR/AndroidManifest.xml}"
EXTRA_ASSETS="${4:-}"
[ -f "$MANIFEST" ] || { echo "Missing AndroidManifest.xml at $MANIFEST" >&2; exit 1; }
[ -f "$DIST_DIR/libue59_core.so" ] || { echo "Missing $DIST_DIR/libue59_core.so (run ue59_auto_trim.py --target android first)" >&2; exit 1; }
if command -v file >/dev/null 2>&1; then
  FILE_DESC="$(file "$DIST_DIR/libue59_core.so")"
  echo "$FILE_DESC" | grep -qiE 'aarch64|arm64' || { echo "Expected ARM64/AArch64 ELF at $DIST_DIR/libue59_core.so, got: $FILE_DESC" >&2; exit 1; }
fi

SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
# Auto-detect highest installed Android SDK build-tools & compileSdk platform (no hardcoded 35!)
BUILD_TOOLS="$(ls -d "$SDK"/build-tools/* 2>/dev/null | sort -V | tail -n 1 || true)"
ANDROID_JAR="$(ls "$SDK"/platforms/android-*/android.jar 2>/dev/null | sort -V | tail -n 1 || true)"
[ -d "$BUILD_TOOLS" ] && [ -f "$ANDROID_JAR" ] || { echo "Android SDK build-tools or platform android.jar not found under $SDK" >&2; exit 1; }

# Resolve Angelo Clang 24 + ld.lld Android NDK overlay (numeric version sort!)
NDK_ROOT="${ANGELO_ANDROID_NDK_ROOT:-${NDKROOT:-${ANDROID_NDK_ROOT:-}}}"
if [ -z "$NDK_ROOT" ]; then
  NDK_ROOT="$(ls -d "$HOME"/android-ndk-angelo/* 2>/dev/null | sort -V | tail -n 1 || true)"
fi
CLANGXX="$(ls "$NDK_ROOT"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android26-clang++ 2>/dev/null | head -n 1 || true)"
[ -x "$CLANGXX" ] || { echo "Angelo Android NDK overlay not found (set ANGELO_ANDROID_NDK_ROOT)" >&2; exit 1; }

if ! javac -version >/dev/null 2>&1; then
  export JAVA_HOME="${JAVA_HOME:-/Applications/Android Studio.app/Contents/jbr/Contents/Home}"
  export PATH="$JAVA_HOME/bin:$PATH"
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/lib/arm64-v8a" "$WORK/assets" "$(dirname "$OUT_PATH")"
OUT_ABS="$(cd "$(dirname "$OUT_PATH")" && pwd)/$(basename "$OUT_PATH")"

for so in "$DIST_DIR"/*.so; do
  [ -f "$so" ] && cp "$so" "$WORK/lib/arm64-v8a/"
done

# Compile tiny (~12 KB) JNI bridge with Angelo Clang 24 + ld.lld (-nostdlib++ -> zero libc++_shared.so!)
"$CLANGXX" -shared -fPIC -nostdlib++ -std=c++20 -Oz -flto=thin -fno-exceptions -fno-rtti \
  -fno-unwind-tables -fno-asynchronous-unwind-tables -fvisibility=hidden \
  -ffunction-sections -fdata-sections -fuse-ld=lld \
  -Wl,--gc-sections -Wl,--icf=all -Wl,-s -Wl,-z,max-page-size=16384 \
  -Wl,-soname,libue59_nano_jni.so \
  "$SCRIPT_DIR/ue59_android_jni.cpp" -L"$WORK/lib/arm64-v8a" -lue59_core -landroid -llog -ldl \
  -o "$WORK/lib/arm64-v8a/libue59_nano_jni.so"

# Copy optional streamed game assets (from DIST_DIR/assets or optional 4th arg extra_assets_dir)
ASSETS_SRC=""
if [ -n "$EXTRA_ASSETS" ] && [ -d "$EXTRA_ASSETS" ]; then
  ASSETS_SRC="$EXTRA_ASSETS"
elif [ -d "$DIST_DIR/assets" ]; then
  ASSETS_SRC="$DIST_DIR/assets"
fi
if [ -n "$ASSETS_SRC" ]; then
  mkdir -p "$WORK/assets/assets"
  for f in "$ASSETS_SRC"/*; do
    [ -f "$f" ] || continue
    case "$f" in *.br) continue ;; *) cp "$f" "$WORK/assets/assets/" ;; esac
  done
fi

javac --release 11 -classpath "$ANDROID_JAR" -d "$WORK/classes" \
  "$SCRIPT_DIR/src/com/callmesensei/ue59nano/NanoBridge.java" \
  "$SCRIPT_DIR/src/com/callmesensei/ue59nano/MainActivity.java"

case "$OUT_PATH" in
  *.aar)
    # Build clean drop-in native UnrealNano.aar library (minimal library manifest — ZERO launcher activity or host conflicts!)
    mkdir -p "$WORK/aar/jni/arm64-v8a" "$WORK/aar/assets"
    cp "$WORK/lib/arm64-v8a/"*.so "$WORK/aar/jni/arm64-v8a/"
    [ -d "$WORK/assets/assets" ] && cp -R "$WORK/assets/assets" "$WORK/aar/assets/"
    (cd "$WORK/classes" && jar cf "$WORK/aar/classes.jar" com/callmesensei/ue59nano/NanoBridge*.class)
    # Emit clean library-only AndroidManifest.xml (strip XML comments first; carry ONLY proven <uses-permission> and glEsVersion, NO <activity>!)
    PERMS_XML="$(perl -0777 -pe 's/<!--.*?-->//gs' "$MANIFEST" | grep -E '<uses-permission ' || true)"
    cat > "$WORK/aar/AndroidManifest.xml" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="com.callmesensei.ue59nano">
    <uses-feature android:glEsVersion="0x00030000" android:required="true" />
${PERMS_XML}
</manifest>
EOF
    cat > "$WORK/aar/proguard.txt" <<'EOF'
-keep class com.callmesensei.ue59nano.NanoBridge { *; }
-keep interface com.callmesensei.ue59nano.NanoBridge$EmbedListener { *; }
-keep class * implements com.callmesensei.ue59nano.NanoBridge$EmbedListener {
    public void onEmbedMessage(java.lang.String, java.lang.String, java.lang.String);
}
EOF
    touch "$WORK/aar/R.txt"
    rm -f "$OUT_ABS"
    (cd "$WORK/aar" && zip -qr "$OUT_ABS" .)
    ls -lh "$OUT_ABS"
    ;;
  *)
    KEYSTORE="$HOME/.android/debug.keystore"
    if [ ! -f "$KEYSTORE" ]; then
      mkdir -p "$HOME/.android"
      keytool -genkey -v -keystore "$KEYSTORE" -storepass android -alias androiddebugkey -keypass android \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
    fi
    "$BUILD_TOOLS/d8" --min-api 26 --lib "$ANDROID_JAR" --output "$WORK/dex" "$WORK/classes"/com/callmesensei/ue59nano/*.class
    "$BUILD_TOOLS/aapt" package -f -M "$MANIFEST" -I "$ANDROID_JAR" -A "$WORK/assets" -F "$WORK/unaligned.apk"
    (cd "$WORK/dex" && "$BUILD_TOOLS/aapt" add "$WORK/unaligned.apk" classes.dex >/dev/null)
    # Store native .so UNCOMPRESSED (-0) so Android 15+ 16 KB page alignment (-P 16) succeeds cleanly!
    (cd "$WORK" && zip -0 -q "$WORK/unaligned.apk" lib/arm64-v8a/*.so)
    "$BUILD_TOOLS/zipalign" -P 16 -f 4 "$WORK/unaligned.apk" "$WORK/aligned.apk"
    "$BUILD_TOOLS/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android --out "$OUT_PATH" "$WORK/aligned.apk"
    ls -lh "$OUT_PATH"
    ;;
esac
