#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build waffle_jpegd, the root userland worker daemon for /dev/annibale-jpeg
# (AppleJPEGDriver stand-in backend: baseline JPEG encode + AppleJPEG.framework
# decode round-trip). Upstream source:
#   tools/waffle/userland/src/annibale_jpeg{,d}.{h,c,_codec.inc,_decode.inc}
#
# Run locally on macOS with Xcode 26.x or from CI (waffle-input26.yml):
#   sh tools/waffle/build_waffle_jpegd.sh [out-dir]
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

echo "==> Compiling waffle_jpegd (arm64e, ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang \
  -arch arm64e -miphoneos-version-min="${IOS_MIN_VER}" -isysroot "$SDK" \
  -std=c11 -O2 -Wall -Wextra -Werror -Wno-four-char-constants \
  -I"$SRC" \
  -framework CoreFoundation -framework IOSurface \
  "$SRC/annibale_jpegd.c" \
  -o "$OUT/waffle_jpegd"
codesign --force --sign - "$OUT/waffle_jpegd"
codesign --verify --strict "$OUT/waffle_jpegd"
otool -hv "$OUT/waffle_jpegd"
otool -L "$OUT/waffle_jpegd"
! otool -L "$OUT/waffle_jpegd" | grep -q PrivateFrameworks
strings "$OUT/waffle_jpegd" | grep -q "/dev/annibale-jpeg"
strings "$OUT/waffle_jpegd" | grep -q "/System/Library/PrivateFrameworks/AppleJPEG.framework/AppleJPEG"
shasum -a 256 "$OUT/waffle_jpegd" | tee "$OUT/waffle_jpegd.sha256"

echo "Built waffle_jpegd in $OUT"
