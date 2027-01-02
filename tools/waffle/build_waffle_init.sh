#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build static freestanding arm64 /sbin/init from pinned K90 userland commit
# plus tools/waffle/userland/*.patch (including waffle-auth-init.patch for
# persistent /private/var/waffle_auth/ runtime staging).
#
# Usage:
#   sh tools/waffle/build_waffle_init.sh [out-dir] [k90-userland-git-mirror]
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-out}"
MIRROR="${2:-}"
USERLAND_COMMIT="3b33f37545ece83102a58a774d26643a8dde10ba"
USERLAND_REPO="https://github.com/iola1999/hackios-xnu-userland.git"
mkdir -p "$OUT"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/waffle-init-build.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/userland"
if [ -n "$MIRROR" ] && [ -d "$MIRROR/.git" ]; then
  git -C "$MIRROR" archive "$USERLAND_COMMIT" | tar -x -C "$WORK/userland"
  git -C "$WORK/userland" init -q
else
  git init -q "$WORK/userland"
  git -C "$WORK/userland" fetch -q --depth 1 "$USERLAND_REPO" "$USERLAND_COMMIT"
  git -C "$WORK/userland" checkout -q FETCH_HEAD
fi

for p in "$DIR/userland/"*.patch; do
  git -C "$WORK/userland" apply "$p"
done

UL="$WORK/userland/userland"
CC="xcrun --sdk iphoneos clang"
CFLAGS="-arch arm64 -miphoneos-version-min=26.0 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra -Werror"
LDFLAGS="-Wl,-e,_start -Wl,-pagezero_size,0x100000000"

$CC $CFLAGS -I"$UL/libmini" -c "$UL/libmini/mini.c" -o "$WORK/mini.o"
$CC $CFLAGS -c "$UL/libmini/start.S" -o "$WORK/start.o"
$CC $CFLAGS -I"$UL/libmini" $LDFLAGS "$UL/src/boot/init.c" "$WORK/mini.o" "$WORK/start.o" -o "$OUT/init"
strip -x "$OUT/init"
codesign --force --sign - "$OUT/init"
codesign --verify --strict "$OUT/init"
otool -hv "$OUT/init"
strings "$OUT/init" | grep -q '/private/var/waffle_auth/etc/inject.conf'
strings "$OUT/init" | grep -q -- '--exec-if-present'
strings "$OUT/init" | grep -q -- '--exec-prefer'
shasum -a 256 "$OUT/init" | tee "$OUT/init.sha256"
echo "Built static arm64 init in $OUT/init"
