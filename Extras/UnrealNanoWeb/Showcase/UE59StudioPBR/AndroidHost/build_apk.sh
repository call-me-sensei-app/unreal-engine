#!/usr/bin/env bash
set -euo pipefail
DIST_DIR="${1:?Usage: $0 <dist_dir> <out_apk> [manifest_xml]}"
OUT_APK="${2:?Usage: $0 <dist_dir> <out_apk> [manifest_xml]}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MANIFEST="${3:-}"
if [ -z "$MANIFEST" ]; then
  if [ -f "$DIST_DIR/AndroidManifest.xml" ]; then
    MANIFEST="$DIST_DIR/AndroidManifest.xml"
  else
    MANIFEST="$SCRIPT_DIR/AndroidManifest.xml"
  fi
fi
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BUILD_TOOLS="$SDK/build-tools/35.0.0"
ANDROID_JAR="$SDK/platforms/android-35/android.jar"
if ! javac -version >/dev/null 2>&1; then
  export JAVA_HOME="${JAVA_HOME:-/Applications/Android Studio.app/Contents/jbr/Contents/Home}"
  export PATH="$JAVA_HOME/bin:$PATH"
fi
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/assets/ue59pbr/assets" "$(dirname "$OUT_APK")"
for f in "$DIST_DIR"/*; do
  [ -f "$f" ] || continue
  base="$(basename "$f")"
  case "$base" in
    *.br|AndroidManifest.xml|tree_shake_report.json|AutoWebMinimal.json) continue ;;
    *) cp "$f" "$WORK/assets/ue59pbr/" ;;
  esac
done
if [ -d "$DIST_DIR/assets" ]; then
  for f in "$DIST_DIR"/assets/*; do
    [ -f "$f" ] || continue
    case "$f" in *.br) continue ;; *) cp "$f" "$WORK/assets/ue59pbr/assets/" ;; esac
  done
fi
KEYSTORE="$HOME/.android/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  mkdir -p "$HOME/.android"
  keytool -genkey -v -keystore "$KEYSTORE" -storepass android -alias androiddebugkey -keypass android \
    -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi
javac --release 11 -classpath "$ANDROID_JAR" -d "$WORK/classes" "$SCRIPT_DIR/src/com/callmesensei/ue59pbr/MainActivity.java"
"$BUILD_TOOLS/d8" --min-api 26 --lib "$ANDROID_JAR" --output "$WORK/dex" "$WORK/classes"/com/callmesensei/ue59pbr/*.class
"$BUILD_TOOLS/aapt" package -f -M "$MANIFEST" -I "$ANDROID_JAR" -A "$WORK/assets" -F "$WORK/unaligned.apk"
(cd "$WORK/dex" && "$BUILD_TOOLS/aapt" add "$WORK/unaligned.apk" classes.dex >/dev/null)
"$BUILD_TOOLS/zipalign" -f 4 "$WORK/unaligned.apk" "$WORK/aligned.apk"
"$BUILD_TOOLS/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android --out "$OUT_APK" "$WORK/aligned.apk"
ls -lh "$OUT_APK"
