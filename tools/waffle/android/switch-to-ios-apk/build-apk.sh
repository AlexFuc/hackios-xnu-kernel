#!/usr/bin/env bash
# Build and sign SwitchToiOS.apk using only JDK + Android SDK command-line build-tools
# (aapt2, javac, d8, zipalign, apksigner) — zero Gradle / network downloads required.
#
# Usage:
#   ANDROID_SDK_ROOT=/path/to/android-sdk ./build-apk.sh
#
# Output:
#   ./build/SwitchToiOS.apk
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}"
if [ -z "$SDK_ROOT" ] || [ ! -d "$SDK_ROOT" ]; then
    echo "ERROR: Set ANDROID_SDK_ROOT (or ANDROID_HOME) to your Android SDK directory." >&2
    exit 1
fi

BUILD_TOOLS_DIR="$(ls -d "$SDK_ROOT"/build-tools/* 2>/dev/null | sort -V | tail -n 1 || true)"
PLATFORM_DIR="$(ls -d "$SDK_ROOT"/platforms/android-* 2>/dev/null | sort -V | tail -n 1 || true)"
if [ -z "$BUILD_TOOLS_DIR" ] || [ -z "$PLATFORM_DIR" ]; then
    echo "ERROR: Android SDK must contain build-tools/* and platforms/android-*/android.jar." >&2
    exit 1
fi

AAPT2="$BUILD_TOOLS_DIR/aapt2"
D8="$BUILD_TOOLS_DIR/d8"
ZIPALIGN="$BUILD_TOOLS_DIR/zipalign"
APKSIGNER="$BUILD_TOOLS_DIR/apksigner"
ANDROID_JAR="$PLATFORM_DIR/android.jar"

OUT_DIR="$ROOT_DIR/build"
APP_PACKAGE="com.annibale.waffle.switchios"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/res_flat" "$OUT_DIR/gen" "$OUT_DIR/classes" "$OUT_DIR/dex"

# 1. Compile resources with aapt2
"$AAPT2" compile --dir "$ROOT_DIR/app/src/main/res" -o "$OUT_DIR/res_flat/resources.zip"

# 1b. Generate standalone manifest with package attribute (AGP 8.7+ forbids package in source manifest)
sed "s|<manifest |<manifest package=\"${APP_PACKAGE}\" |" \
    "$ROOT_DIR/app/src/main/AndroidManifest.xml" > "$OUT_DIR/AndroidManifest.xml"
if ! grep -q "package=\"${APP_PACKAGE}\"" "$OUT_DIR/AndroidManifest.xml"; then
    echo "ERROR: Failed to inject package attribute into generated AndroidManifest.xml." >&2
    exit 1
fi

# 2. Link resources & generate R.java + base APK
"$AAPT2" link \
    -o "$OUT_DIR/unaligned.apk" \
    -I "$ANDROID_JAR" \
    --manifest "$OUT_DIR/AndroidManifest.xml" \
    --java "$OUT_DIR/gen" \
    --min-sdk-version 31 \
    --target-sdk-version 35 \
    --version-code 1 \
    --version-name 1.0 \
    --auto-add-overlay \
    "$OUT_DIR/res_flat/resources.zip"

# 3. Compile Java sources
javac \
    --release 11 \
    -classpath "$ANDROID_JAR" \
    -d "$OUT_DIR/classes" \
    "$OUT_DIR/gen/com/annibale/waffle/switchios/R.java" \
    "$ROOT_DIR/app/src/main/java/com/annibale/waffle/switchios/MainActivity.java"

# 4. Convert .class -> classes.dex
"$D8" \
    --min-api 31 \
    --lib "$ANDROID_JAR" \
    --output "$OUT_DIR/dex" \
    "$OUT_DIR"/classes/com/annibale/waffle/switchios/*.class

# 5. Add classes.dex into APK
(cd "$OUT_DIR/dex" && zip -q -u "$OUT_DIR/unaligned.apk" classes.dex)

# 6. Zipalign
"$ZIPALIGN" -f -p 4 "$OUT_DIR/unaligned.apk" "$OUT_DIR/aligned.apk"

# 7. Sign with debug keystore (creates one automatically if absent)
KEYSTORE="$OUT_DIR/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
    keytool -genkeypair -v \
        -keystore "$KEYSTORE" \
        -storepass android \
        -alias androiddebugkey \
        -keypass android \
        -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=Annibale Waffle DualBoot,O=Annibale,C=CN" >/dev/null 2>&1
fi

"$APKSIGNER" sign \
    --ks "$KEYSTORE" \
    --ks-pass pass:android \
    --key-pass pass:android \
    --ks-key-alias androiddebugkey \
    --out "$OUT_DIR/SwitchToiOS.apk" \
    "$OUT_DIR/aligned.apk"

"$APKSIGNER" verify "$OUT_DIR/SwitchToiOS.apk"
echo "OK: Built and signed $OUT_DIR/SwitchToiOS.apk"
