#!/usr/bin/env bash
# Optional later local macOS build ONLY; no deployment, device, network, or production source modifications.
set -euo pipefail
if [[ $# != 1 ]] || [[ -e "$1" ]]; then
  echo 'Usage: build_ios.sh NEW_LOCAL_OUTPUT_DIRECTORY (Xcode26.6 / iOS SDK26.5)' >&2; exit 2
fi
root="$(cd "$(dirname "$0")" && pwd)"
[[ "$(uname -s)" == Darwin ]] || { echo 'Apple Xcode Metal compiler required' >&2; exit 77; }
[[ "$(xcodebuild -version | head -n1)" == 'Xcode 26.6' ]] || { echo 'Require pinned Xcode 26.6' >&2; exit 77; }
[[ "$(xcrun -sdk iphoneos --show-sdk-version)" == '26.5' ]] || { echo 'Require pinned iPhoneOS SDK 26.5' >&2; exit 77; }
mkdir -- "$1"; out="$(cd "$1" && pwd)"
xcrun -sdk iphoneos metal -c "$root/display_diag.metal" -o "$out/display_diag.air"
xcrun -sdk iphoneos metallib "$out/display_diag.air" -o "$out/display_diag.metallib"
python3 - "$out/display_diag.metallib" "$out/display_diag_metallib.inc" <<'PY'
from pathlib import Path
import sys
src,dst=map(Path,sys.argv[1:]);b=src.read_bytes()
assert 0 < len(b) <= 4*1024*1024
with dst.open('x') as f:
 f.write('static const unsigned char wdp_metallib[] = {\n')
 for i in range(0,len(b),16):f.write(','.join('0x%02x'%v for v in b[i:i+16])+',\n')
 f.write('};\nstatic const size_t wdp_metallib_size = sizeof(wdp_metallib);\n')
PY
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=26.0 -Os -fobjc-arc -fblocks -Wall -Wextra -Werror -I "$out" -framework Foundation -framework Metal -framework IOSurface "$root/display_diag_probe.m" -o "$out/waffle_display_diag"
codesign --force --sign - "$out/waffle_display_diag"
codesign --verify --strict "$out/waffle_display_diag"
shasum -a 256 "$out/waffle_display_diag" "$out/display_diag.metallib"
echo 'LOCAL TEST ARTIFACT ONLY; not deployed, not executed, not a hardware PASS.'