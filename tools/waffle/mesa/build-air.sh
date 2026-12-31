#!/bin/bash
set -euo pipefail
export LC_ALL=C PYTHONHASHSEED=0 HOMEBREW_NO_AUTO_UPDATE=1
REPO_ROOT="${REPO_ROOT:-$PWD}"
if command -v brew >/dev/null 2>&1; then
    brew install bison gpatch ninja
    export PATH="$(brew --prefix bison)/bin:$PATH"
fi
if command -v gpatch >/dev/null 2>&1; then
    apply_patch() { gpatch -N --fuzz=0 --batch -d "$1" -p1 < "$2"; }
    apply_patch_s() { gpatch -N -s --fuzz=0 --batch -d "$1" -p1 < "$2"; }
else
    apply_patch() { patch -N -F 0 -f -d "$1" -p1 < "$2"; }
    apply_patch_s() { patch -N -s -F 0 -f -d "$1" -p1 < "$2"; }
fi
if [ -n "${PHASE4_VENV:-}" ] && [ -x "${PHASE4_VENV}/bin/meson" ]; then
    export PATH="${PHASE4_VENV}/bin:$PATH"
else
    python3 -m venv venv
    source venv/bin/activate
    pip install mako pyyaml packaging meson==1.12.1
fi
if [ -n "${AIR_UPSTREAM_DIR:-}" ] && [ -d "${AIR_UPSTREAM_DIR}/tools/mesa" ]; then
    rm -rf upstream
    cp -R "${AIR_UPSTREAM_DIR}" upstream
else
    rm -rf upstream
    git init -q upstream
    git -C upstream fetch --depth 1 https://github.com/iola1999/hackios-xnu-userland.git 244fa89a4d30276fde0fdf285762d20eb5b4b221
    git -C upstream checkout -q FETCH_HEAD
fi
src=mesa-26.2.5
if [ -n "${MESA_TARBALL:-}" ] && [ -f "${MESA_TARBALL}" ]; then
    cp "${MESA_TARBALL}" "$src.tar.xz"
else
    curl -fSL --retry 3 "https://archive.mesa3d.org/$src.tar.xz" -o "$src.tar.xz"
fi
echo "794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5  $src.tar.xz" | shasum -a 256 -c -
rm -rf "$src" build out
tar xf "$src.tar.xz"
for p in upstream/tools/mesa/*.patch upstream/tools/mesa/rebase-26/*.patch; do
    case "$p" in */0038-a830-*) continue ;; esac
    apply_patch_s "$src" "$p"
done
cp -R upstream/tools/mesa/annibale-drm "$src/src/"
cp -R upstream/tools/mesa/air "$src/src/compiler/"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/a750-quirks.patch"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/fast-pow.patch"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/barriers.patch"
# Localized upstream Bilibili compatibility fixes; no Mesa or draw-ABI bump.
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/video-compat.patch"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/copy-layer.patch"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/yuv-422.patch"
# Phase 4 Adreno 750 graphics decoupling fixes (shennong A7XX fb_read barrier + K90 early-return & heap rollback).
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/a750-fb-read-barrier.patch"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/air-early-return.patch"
apply_patch "$src" "$REPO_ROOT/tools/waffle/mesa/fd-heap-rollback.patch"
ANNIBALE_AIR_DIR="$PWD/$src/src/compiler/air" python3 "$REPO_ROOT/tools/waffle/mesa/tests/test-air-copy-layer.py"
ANNIBALE_AIR_DIR="$PWD/$src/src/compiler/air" python3 "$REPO_ROOT/tools/waffle/mesa/tests/test-air-metal-primitive.py"
ANNIBALE_AIR_DIR="$PWD/$src/src/compiler/air" python3 "$REPO_ROOT/tools/waffle/mesa/tests/test-air-sampler-phi.py"
ANNIBALE_MESA_DIR="$PWD/$src" python3 "$REPO_ROOT/tools/waffle/mesa/tests/test-a750-graphics-patches.py"
grep -F 'sizeof(struct rwa_draw) == 344' "$src/src/compiler/air/air_metal_render_create.inc"
test -f "$src/src/compiler/air/air_metal_texture_shape.inc"
grep -Fq 'case nir_op_uclz:' "$src/src/freedreno/ir3/ir3_compiler_nir.c"
grep -Fq 'CHIP >= A7XX || !ctx->batch->prev_draw_read_fb' "$src/src/gallium/drivers/freedreno/a6xx/fd6_draw.cc"
grep -Fq 'store_stage_output(' "$src/src/compiler/air/air_cfg.inc"
grep -Fq 'util_vma_heap_free(&heap->heap, offset, size);' "$src/src/freedreno/drm/freedreno_bo_heap.c"
python3 - "$src/src/freedreno/common/freedreno_devices.py" <<'PY'
import sys
lines = open(sys.argv[1]).read().splitlines()
hits = [i for i, l in enumerate(lines) if "0x43051401" in l]
assert hits, "FD750 entry not found"
block = "\n".join(lines[hits[0]:hits[0] + 10])
assert "has_early_preamble = False" in block and "has_fs_tex_prefetch = False" in block, block
print("Verified FD750 quirks patched")
PY
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
cat > cross.ini <<EOF
[binaries]
c = ['$(xcrun -f clang)', '-arch', 'arm64e', '-isysroot', '$sdk', '-miphoneos-version-min=26.0']
cpp = ['$(xcrun -f clang++)', '-arch', 'arm64e', '-isysroot', '$sdk', '-miphoneos-version-min=26.0', '-fuse-cxa-atexit']
objc = ['$(xcrun -f clang)', '-arch', 'arm64e', '-isysroot', '$sdk', '-miphoneos-version-min=26.0']
ar = '$(xcrun -f ar)'
ranlib = '$(xcrun -f ranlib)'
strip = '$(xcrun -f strip)'
pkg-config = '/usr/bin/false'
[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
[properties]
needs_exe_wrapper = true
EOF
meson setup build "$src" --cross-file cross.ini --wrap-mode=nofallback \
    --prefix=/annibale --libdir=lib --buildtype=plain -Doptimization=2 -Db_ndebug=true \
    -Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm \
    -Dvulkan-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dosmesa=true \
    -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
    -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled \
    -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= \
    -Dgallium-va=disabled -Dlmsensors=disabled -Dbuild-tests=false
lib=libannibaleair.dylib
target=src/gallium/drivers/freedreno/$lib
ninja -C build "$target"
mkdir -p out
xcrun strip -x -o "out/$lib" "build/$target"
cd out
install_name_tool -id "/annibale/lib/$lib" "$lib"
codesign --force --sign - "$lib"
codesign --verify --strict "$lib"
otool -L "$lib"
nm -gU "$lib" | grep ' _rwa_' > exports.txt
shasum -a 256 "$lib" > "$lib.sha256"

REPO_ROOT="$REPO_ROOT" python3 - <<'CHECK'
import os, re
from pathlib import Path
driver = (Path(os.environ['REPO_ROOT']) / 'tools/userland-driver/annibalemetal_mesa.inc').read_text()
required = set(re.findall('"([r]wa_[a-z0-9_]+)"', driver))
exports = {line.split()[-1][1:] for line in Path('exports.txt').read_text().splitlines()}
if not required or required - exports:
    raise SystemExit(f'Missing driver entry points: {sorted(required-exports)}')
lib_bytes = Path('libannibaleair.dylib').read_bytes()
for forbidden in (b'MESA_DISK_CACHE_DATABASE\x00', b'mesa_shader_cache\x00'):
    if forbidden in lib_bytes:
        raise SystemExit(f'Unexpected shader-cache symbol/string in AIR dylib: {forbidden!r}')
if b'RWA_NIR_CACHE\x00' not in lib_bytes:
    raise SystemExit('Missing RWA_NIR_CACHE in AIR dylib')
print(f'All {len(required)} AIR entry points present (shader-cache=disabled, RWA_NIR_CACHE=enabled)')
CHECK
