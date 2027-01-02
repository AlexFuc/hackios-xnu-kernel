#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build the OnePlus 12 (waffle, iOS 26) software Face ID pieces:
#   - waffle_faced            arm64 daemon + enrollment tool (AVFoundation + Vision)
#   - libannibale-face-sb.dylib  arm64e SpringBoard bridge (Darwin notification ->
#                             SBLockScreenManager unlock / AppleKeyStore unlock)
#
# Run locally on macOS with Xcode 26.x or from CI (waffle-input26.yml):
#   sh tools/waffle/build_waffle_faced.sh [out-dir]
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

echo "==> Compiling waffle_faced (arm64, ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang++ \
  -target "arm64-apple-ios${IOS_MIN_VER}" -isysroot "$SDK" \
  -std=c++17 -O2 -fobjc-arc -fblocks -Wall -Wextra \
  -DWAFFLE_FACED_VERSION='"1.0.0"' \
  -I"$SRC" \
  -framework Foundation -framework AVFoundation -framework Vision \
  -framework CoreMedia -framework CoreVideo -framework CoreFoundation \
  -framework CoreGraphics -framework CoreImage -framework ImageIO \
  "$SRC/waffle_face_core.mm" \
  "$SRC/waffle_faced.mm" \
  -o "$OUT/waffle_faced"
codesign --force --sign - "$OUT/waffle_faced"
codesign --verify --strict "$OUT/waffle_faced"
otool -hv "$OUT/waffle_faced"
otool -L "$OUT/waffle_faced"
! otool -L "$OUT/waffle_faced" | grep -q PrivateFrameworks
strings "$OUT/waffle_faced" | grep -q "com.annibale.face.unlock"
strings "$OUT/waffle_faced" | grep -q "/dev/annibale-face"
shasum -a 256 "$OUT/waffle_faced" | tee "$OUT/waffle_faced.sha256"

echo "==> Compiling libannibale-face-sb.dylib (arm64e, ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang \
  -arch arm64e -miphoneos-version-min="${IOS_MIN_VER}" -isysroot "$SDK" \
  -dynamiclib -install_name /annibale/lib/libannibale-face-sb.dylib \
  -O2 -fblocks -Wall -Wextra \
  -framework Foundation -framework IOKit \
  "$SRC/waffle_face_sb.m" \
  -o "$OUT/libannibale-face-sb.dylib"
codesign --force --sign - "$OUT/libannibale-face-sb.dylib"
codesign --verify --strict "$OUT/libannibale-face-sb.dylib"
otool -hv "$OUT/libannibale-face-sb.dylib"
otool -L "$OUT/libannibale-face-sb.dylib"
! otool -L "$OUT/libannibale-face-sb.dylib" | grep -q PrivateFrameworks
strings "$OUT/libannibale-face-sb.dylib" | grep -q "com.annibale.face.unlock"
shasum -a 256 "$OUT/libannibale-face-sb.dylib" | tee "$OUT/libannibale-face-sb.dylib.sha256"

echo "Built waffle_faced + libannibale-face-sb.dylib in $OUT"
