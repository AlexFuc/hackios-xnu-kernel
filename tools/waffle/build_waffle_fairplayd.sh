#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build waffle_fairplayd (OnePlus 12 on-device offline FairPlay IPA decryptor)
# and its pinned third-party dependencies:
#   - WindySha/iOSStore core/*.cpp + fairplay/*.cpp + core/plist.cpp (MIT)
# The Unicorn JIT is not needed here; state/key handling is pure software and
# works on the user's own imported authorization or 16-byte credential.
# Run from CI (waffle-input26.yml) or locally on macOS with Xcode 26.6:
#   sh tools/waffle/build_waffle_fairplayd.sh [out-dir]
# The waffle_fairplayd source is derived from tiann/iauth (GPL-3.0-or-later,
# commit 52fdb793); see tools/waffle/userland/src/waffle_fairplayd.mm.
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
CC="$(xcrun --sdk iphoneos -f clang)"
CXX="$(xcrun --sdk iphoneos -f clang++)"
AR="$(xcrun --sdk iphoneos -f ar)"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"

# Shares the nacd build workspace so an iOSStore checkout / shared objects are
# reused when both daemons are built in the same job.
WORK="${WAFFLE_NACD_BUILD_DIR:-${WAFFLE_FAIRPLAYD_BUILD_DIR:-${RUNNER_TEMP:-/tmp}/waffle-nacd-build}}"
DEPS="$WORK/deps"
BUILD="$WORK/build"
mkdir -p "$DEPS" "$BUILD/lib" "$BUILD/include" "$OUT"

IOSSTORE_REPO="https://github.com/WindySha/iOSStore.git"
IOSSTORE_COMMIT="9883225cbacb7af257477d009eaa2ef1dda2abba"

fetch_git_sha() {
  dst="$1"; url="$2"; sha="$3"; label="$4"
  if [ -d "$dst/.git" ] && [ "$(git -C "$dst" rev-parse HEAD 2>/dev/null || true)" = "$sha" ]; then
    echo "==> $label already at $(echo "$sha" | cut -c1-12)"
    return 0
  fi
  echo "==> Fetching $label ($sha)..."
  rm -rf "$dst"
  mkdir -p "$dst"
  git -C "$dst" init -q
  git -C "$dst" remote add origin "$url"
  git -C "$dst" fetch -q --depth 1 origin "$sha"
  git -C "$dst" checkout -q FETCH_HEAD
}

fetch_git_sha "$DEPS/iOSStore" "$IOSSTORE_REPO" "$IOSSTORE_COMMIT" "iOSStore"

IPA_CPP="$DEPS/iOSStore/app/src/main/cpp"
IPA_CXXFLAGS="-target arm64-apple-ios${IOS_MIN_VER} -isysroot $SDK -std=c++20 -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I$IPA_CPP -isystem $BUILD/include"

# 1. Build the iOSStore FairPlay subset (fairplay/* + core/plist.cpp) and the
#    remaining core/*.cpp translation units it links against.
build_archive() {
  archive="$1"; objdir="$2"; shift 2
  mkdir -p "$objdir"
  list="$BUILD/$(basename "$archive" .a).list"
  : > "$list"
  for rel in "$@"; do
    flat="$(echo "$rel" | tr '/' '_')"
    obj="$objdir/${flat%.cpp}.o"
    if [ ! -f "$obj" ]; then
      printf '%s\n' "$IPA_CPP/$rel|$obj" >> "$list"
    fi
  done
  if [ -s "$list" ]; then
    IPA_CXX="$CXX" IPA_CXXFLAGS="$IPA_CXXFLAGS" xargs -P "$JOBS" -n 1 sh -c '
      src="${1%|*}"; obj="${1#*|}"
      # shellcheck disable=SC2086
      "$IPA_CXX" $IPA_CXXFLAGS -c "$src" -o "$obj"
    ' _ < "$list"
  fi
  rm -f "$archive"
  objs=""
  for rel in "$@"; do
    flat="$(echo "$rel" | tr '/' '_')"
    objs="$objs $objdir/${flat%.cpp}.o"
  done
  "$AR" rcs "$archive" $objs
  lipo -info "$archive"
}

FPCORE_SRCS="core/bytes.cpp core/compress.cpp core/config.cpp core/crypto.cpp core/crypto_aes.cpp
  core/crypto_p256.cpp core/crypto_rsa.cpp core/der.cpp core/error.cpp core/fmt.cpp core/fs.cpp
  core/http.cpp core/io.cpp core/json.cpp core/log.cpp core/operation.cpp core/strings.cpp
  core/timeutil.cpp core/url.cpp core/zip.cpp"
FPFAIRPLAY_SRCS="fairplay/current/class.cpp fairplay/current/current.cpp fairplay/current/outer.cpp
  fairplay/current/state.cpp fairplay/current/tags.cpp fairplay/current/tree.cpp fairplay/fairplay.cpp
  fairplay/fairplay_authorization.cpp fairplay/fairplay_codesign.cpp fairplay/fairplay_common.cpp
  fairplay/fairplay_credential.cpp fairplay/fairplay_decrypt.cpp fairplay/fairplay_ipa.cpp
  fairplay/fairplay_key.cpp fairplay/fairplay_key_tables.cpp fairplay/fairplay_licenses.cpp
  fairplay/fairplay_macho.cpp fairplay/fairplay_page.cpp fairplay/fairplay_recovery_diagnostics.cpp
  fairplay/fairplay_recovery_output.cpp fairplay/fairplay_scinfo.cpp fairplay/fairplay_supf.cpp
  core/plist.cpp"

if [ ! -f "$BUILD/lib/libipa_fairplay_core_ios.a" ]; then
  echo "==> Building iOSStore core subset (arm64 iOS)..."
  # shellcheck disable=SC2086
  build_archive "$BUILD/lib/libipa_fairplay_core_ios.a" "$BUILD/obj/ipa_fp_core" $FPCORE_SRCS
fi
if [ ! -f "$BUILD/lib/libipa_fairplay_ios.a" ]; then
  echo "==> Building iOSStore FairPlay decrypt subset (arm64 iOS)..."
  # shellcheck disable=SC2086
  build_archive "$BUILD/lib/libipa_fairplay_ios.a" "$BUILD/obj/ipa_fairplay" $FPFAIRPLAY_SRCS
fi

# 2. Build waffle_fairplayd itself (pure arm64 non-PAC, iOS 26)
echo "==> Compiling waffle_fairplayd (arm64 non-PAC ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang++ \
  -target "arm64-apple-ios${IOS_MIN_VER}" -isysroot "$SDK" \
  -std=c++20 -O2 -fobjc-arc -Wall -Wextra \
  -DWAFFLE_FAIRPLAYD_VERSION='"1.0.0"' \
  -I"$DIR/userland/src" \
  -I"$IPA_CPP" \
  -isystem "$BUILD/include" \
  -framework Foundation -lz -lpthread \
  "$DIR/userland/src/waffle_fairplayd.mm" \
  "$BUILD/lib/libipa_fairplay_ios.a" \
  "$BUILD/lib/libipa_fairplay_core_ios.a" \
  -o "$OUT/waffle_fairplayd"
codesign --force --sign - "$OUT/waffle_fairplayd"
codesign --verify --strict "$OUT/waffle_fairplayd"
otool -hv "$OUT/waffle_fairplayd"
otool -L "$OUT/waffle_fairplayd"
! otool -L "$OUT/waffle_fairplayd" | grep -q PrivateFrameworks
shasum -a 256 "$OUT/waffle_fairplayd" | tee "$OUT/waffle_fairplayd.sha256"
