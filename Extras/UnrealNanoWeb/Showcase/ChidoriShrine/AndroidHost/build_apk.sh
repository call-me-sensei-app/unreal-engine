#!/usr/bin/env bash
set -euo pipefail

DIST_DIR="${1:?Usage: $0 <dist_dir> <out_apk>}"
OUT_APK="${2:?Usage: $0 <dist_dir> <out_apk>}"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BUILD_TOOLS="$SDK/build-tools/35.0.0"
ANDROID_JAR="$SDK/platforms/android-35/android.jar"
export JAVA_HOME="${JAVA_HOME:-/Applications/Android Studio.app/Contents/jbr/Contents/Home}"
export PATH="$JAVA_HOME/bin:$PATH"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/assets/chidori" "$(dirname "$OUT_APK")"

for f in "$DIST_DIR"/*; do
  case "$f" in *.br) continue ;; *) cp "$f" "$WORK/assets/chidori/" ;; esac
done

javac --release 11 -classpath "$ANDROID_JAR" -d "$WORK/classes" \
  "$SCRIPT_DIR/src/com/callmesensei/chidorishrine/MainActivity.java"
"$BUILD_TOOLS/d8" --min-api 26 --lib "$ANDROID_JAR" --output "$WORK/dex" \
  "$WORK/classes"/com/callmesensei/chidorishrine/*.class
"$BUILD_TOOLS/aapt" package -f -M "$SCRIPT_DIR/AndroidManifest.xml" -I "$ANDROID_JAR" \
  -A "$WORK/assets" -F "$WORK/unaligned.apk"
(cd "$WORK/dex" && "$BUILD_TOOLS/aapt" add "$WORK/unaligned.apk" classes.dex >/dev/null)
"$BUILD_TOOLS/zipalign" -f 4 "$WORK/unaligned.apk" "$WORK/aligned.apk"
"$BUILD_TOOLS/apksigner" sign --ks "$HOME/.android/debug.keystore" --ks-pass pass:android \
  --key-pass pass:android --out "$OUT_APK" "$WORK/aligned.apk"
ls -lh "$OUT_APK"
