#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build libBKDM1.dylib, the OnePlus 12 (waffle) Face ID (Pearl) biometrickitd
# plugin loaded by /usr/libexec/biometrickitd via dlopen("/usr/lib/libBKDM1.dylib")
# and BKDMInitialize/BKDMTerminate.  It subclasses BiometricSupport's
# BiometricKitXPCServer and drives the shared waffle_face_core Vision pipeline
# plus /dev/annibale-face.
#
# Run locally on macOS with Xcode 26.x or from CI (waffle-input26.yml):
#   sh tools/waffle/build_waffle_bkdm.sh [out-dir]
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-out}"
SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
SDK_VER="$(xcrun --sdk iphoneos --show-sdk-version)"
SDK_MAJOR="${SDK_VER%%.*}"
if [ -z "${IOS_MIN_VER:-}" ]; then
  if [ "$SDK_MAJOR" -ge 27 ] 2>/dev/null; then
    IOS_MIN_VER="27.0"
  else
    IOS_MIN_VER="${SDK_MAJOR}.0"
  fi
fi
IOS_MIN_VER="${IOS_MIN_VER:-26.0}"
SRC="$DIR/userland/src"
mkdir -p "$OUT"

echo "==> Compiling waffle_pearld (arm64e standalone Face ID daemon, ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang++ \
  -arch arm64e -miphoneos-version-min="${IOS_MIN_VER}" -isysroot "$SDK" \
  -std=c++17 -O2 -fobjc-arc -fblocks -Wall -Wextra -Werror \
  -I"$SRC" -F"$SRC/stubs" \
  -framework Foundation -framework IOKit -framework CoreFoundation \
  -framework CoreMedia -framework CoreVideo -framework CoreGraphics \
  -framework CoreImage -framework ImageIO -framework AVFoundation -framework Vision \
  -framework BiometricSupport -framework BiometricKit \
  "$SRC/waffle_face_core.mm" "$SRC/waffle_bkdm_pearl.mm" "$SRC/waffle_pearld_main.mm" \
  -o "$OUT/waffle_pearld"
codesign --force --sign - --entitlements "$SRC/waffle_pearld.entitlements" "$OUT/waffle_pearld"
codesign --verify --strict "$OUT/waffle_pearld"
otool -hv "$OUT/waffle_pearld"
otool -L "$OUT/waffle_pearld"
otool -L "$OUT/waffle_pearld" | grep -q 'BiometricSupport.framework/BiometricSupport'
otool -L "$OUT/waffle_pearld" | grep -q 'BiometricKit.framework/BiometricKit'
! otool -L "$OUT/waffle_pearld" | grep 'PrivateFrameworks' | grep -v -E 'Biometric(Support|Kit)\.framework' | grep -q .
strings "$OUT/waffle_pearld" | grep -q '/dev/annibale-face'
strings "$OUT/waffle_pearld" | grep -q '/private/var/waffle_anisetted'
strings "$OUT/waffle_pearld" | grep -q 'com.apple.pearld'
strings "$OUT/waffle_pearld" | grep -q 'com.apple.BiometricKit.serverStarted'
shasum -a 256 "$OUT/waffle_pearld" | tee "$OUT/waffle_pearld.sha256"

echo "==> Compiling libBKDM1.dylib (arm64e, ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang++ \
  -arch arm64e -miphoneos-version-min="${IOS_MIN_VER}" -isysroot "$SDK" \
  -std=c++17 -O2 -fobjc-arc -fblocks -Wall -Wextra -Werror \
  -dynamiclib -install_name /usr/lib/libBKDM1.dylib \
  -I"$SRC" -F"$SRC/stubs" \
  -framework Foundation -framework IOKit -framework CoreFoundation \
  -framework CoreMedia -framework CoreVideo -framework CoreGraphics \
  -framework CoreImage -framework ImageIO -framework AVFoundation -framework Vision \
  -framework BiometricSupport -framework BiometricKit \
  "$SRC/waffle_face_core.mm" "$SRC/waffle_bkdm_pearl.mm" \
  -Wl,-adhoc_codesign -o "$OUT/libBKDM1.dylib"
codesign --verify --strict "$OUT/libBKDM1.dylib"
otool -hv "$OUT/libBKDM1.dylib"
otool -L "$OUT/libBKDM1.dylib"
otool -L "$OUT/libBKDM1.dylib" | grep -q 'BiometricSupport.framework/BiometricSupport'
otool -L "$OUT/libBKDM1.dylib" | grep -q 'BiometricKit.framework/BiometricKit'
! otool -L "$OUT/libBKDM1.dylib" | grep 'PrivateFrameworks' | grep -v -E 'Biometric(Support|Kit)\.framework' | grep -q .
nm -gU "$OUT/libBKDM1.dylib" | grep -q '_BKDMInitialize'
nm -gU "$OUT/libBKDM1.dylib" | grep -q '_BKDMTerminate'
strings "$OUT/libBKDM1.dylib" | grep -q '/dev/annibale-face'
strings "$OUT/libBKDM1.dylib" | grep -q '/private/var/waffle_anisetted'
strings "$OUT/libBKDM1.dylib" | grep -q 'com.apple.pearld'
shasum -a 256 "$OUT/libBKDM1.dylib" | tee "$OUT/libBKDM1.dylib.sha256"

echo "Built waffle_pearld + libBKDM1.dylib in $OUT"
