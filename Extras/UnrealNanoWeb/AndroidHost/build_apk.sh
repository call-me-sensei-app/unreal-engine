#!/usr/bin/env bash
set -euo pipefail

# Packages any compiled UnrealNanoWeb dist folder into a signed offline Android WebView APK
# ready for local Android install or BrowserStack App Live upload.
# Usage: ./build_apk.sh <dist_dir> <output_apk_path>

DIST_DIR="${1:?Usage: $0 <dist_dir> <output_apk_path>}"
OUT_APK="${2:?Usage: $0 <dist_dir> <output_apk_path>}"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BUILD_TOOLS="$SDK/build-tools/35.0.0"
ANDROID_JAR="$SDK/platforms/android-35/android.jar"
JAVA_HOME_DIR="${JAVA_HOME:-/Applications/Android Studio.app/Contents/jbr/Contents/Home}"
export JAVA_HOME="$JAVA_HOME_DIR"
export PATH="$JAVA_HOME/bin:$PATH"
JAVAC="$JAVA_HOME/bin/javac"
KEYTOOL="$JAVA_HOME/bin/keytool"

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

mkdir -p "$WORK_DIR/classes" "$WORK_DIR/dex" "$WORK_DIR/assets/nanoweb" "$(dirname "$OUT_APK")"

# Copy only raw runtime files (skip .br pre-compressed web CDN files inside APK; APK itself zip-compresses)
for f in "$DIST_DIR"/*; do
  case "$f" in
    *.br) continue ;;
    *) cp "$f" "$WORK_DIR/assets/nanoweb/" ;;
  esac
done

"$JAVAC" --release 11 -classpath "$ANDROID_JAR" -d "$WORK_DIR/classes" \
  "$SCRIPT_DIR/src/com/callmesensei/nanoweb/MainActivity.java"

"$BUILD_TOOLS/d8" --min-api 26 --lib "$ANDROID_JAR" --output "$WORK_DIR/dex" \
  "$WORK_DIR/classes"/com/callmesensei/nanoweb/*.class

"$BUILD_TOOLS/aapt" package -f -M "$SCRIPT_DIR/AndroidManifest.xml" -I "$ANDROID_JAR" \
  -A "$WORK_DIR/assets" -F "$WORK_DIR/unaligned.apk"

(cd "$WORK_DIR/dex" && "$BUILD_TOOLS/aapt" add "$WORK_DIR/unaligned.apk" classes.dex >/dev/null)

"$BUILD_TOOLS/zipalign" -f 4 "$WORK_DIR/unaligned.apk" "$WORK_DIR/aligned.apk"

KEYSTORE="$HOME/.android/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  mkdir -p "$HOME/.android"
  "$KEYTOOL" -genkey -v -keystore "$KEYSTORE" -storepass android -alias androiddebugkey \
    -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi

"$BUILD_TOOLS/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
  --out "$OUT_APK" "$WORK_DIR/aligned.apk"

ls -lh "$OUT_APK"
