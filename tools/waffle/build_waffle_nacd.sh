#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build waffle_nacd (OnePlus 12 on-device Absinthe/NAC signer) and its two
# pinned third-party dependencies:
#   - unicorn-engine/unicorn 2.1.1 (arm64 non-PAC iOS, strict W^X)
#   - WindySha/iOSStore (MIT core/emu/assets/sap subset only)
# Run from CI (waffle-input26.yml) or locally on macOS with Xcode 26.6:
#   sh tools/waffle/build_waffle_nacd.sh [out-dir]
# The waffle_nacd source is derived from tiann/iauth (GPL-3.0-or-later,
# commit 52fdb793); see tools/waffle/userland/src/waffle_nacd.mm.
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

WORK="${WAFFLE_NACD_BUILD_DIR:-${RUNNER_TEMP:-/tmp}/waffle-nacd-build}"
DEPS="$WORK/deps"
BUILD="$WORK/build"
mkdir -p "$DEPS" "$BUILD/lib" "$BUILD/include" "$OUT"

# qemu/configure hard-fails without pkg-config; a failing stub keeps every
# optional library probe negative (Unicorn uses its bundled glib_compat and
# needs none of the probed system libraries on iOS).
if ! command -v pkg-config >/dev/null 2>&1; then
  mkdir -p "$WORK/tools/bin"
  printf '#!/bin/sh\nexit 1\n' > "$WORK/tools/bin/pkg-config"
  chmod +x "$WORK/tools/bin/pkg-config"
  PATH="$WORK/tools/bin:$PATH"
  export PATH
fi

UNICORN_REPO="https://github.com/unicorn-engine/unicorn.git"
UNICORN_COMMIT="d568885d64c89db5b9a722f0c1bef05aa92f84ca"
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

fetch_git_sha "$DEPS/unicorn-2.1.1" "$UNICORN_REPO" "$UNICORN_COMMIT" "unicorn-2.1.1"
fetch_git_sha "$DEPS/iOSStore" "$IOSSTORE_REPO" "$IOSSTORE_COMMIT" "iOSStore"

# 4. Build Unicorn 2.1.1 (aarch64 target only, pure arm64 non-PAC iOS strict W^X)
if [ ! -f "$BUILD/lib/libunicorn_arm64.a" ] || [ ! -f "$BUILD/include/unicorn/unicorn.h" ]; then
  echo "==> Building Unicorn 2.1.1 aarch64 (arm64 iOS W^X)..."
  python3 - "$DEPS/unicorn-2.1.1" "$BUILD" "$SDK" "$JOBS" "$IOS_MIN_VER" <<'PY'
import os, shutil, stat, subprocess, sys, tempfile
from pathlib import Path

src_orig = Path(sys.argv[1])
build_root = Path(sys.argv[2])
sdk = sys.argv[3]
jobs = sys.argv[4]
ios_min_ver = sys.argv[5]

def replace_once(path: Path, old: str, new: str, label: str) -> None:
    text = path.read_text(encoding="utf-8")
    n = text.count(old)
    if n != 1:
        raise SystemExit(f"Unicorn patch mismatch ({label}) in {path}: found {n}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="unicorn-ios-arm64-", dir=build_root) as td:
    work = Path(td)
    src = work / "src"
    bld = work / "bld"
    shutil.copytree(src_orig, src, ignore=shutil.ignore_patterns(".git"))

    # OnePlus 12: Apple clang 21 / iOS 26.5 SDK build fixes (upstream assumed older headers)
    def _override(path: Path, old: str, new: str, label: str) -> None:
        text = path.read_text(encoding="utf-8")
        if old not in text:
            raise SystemExit(f"Unicorn override mismatch ({label}) in {path}")
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    _override(
        src / "qemu/include/qemu/osdep.h",
        '#ifdef CONFIG_POSIX\n#include "sys/mman.h"\n#endif',
        '#if defined(CONFIG_POSIX) || defined(__APPLE__)\n#include <sys/mman.h>\n#endif',
        "osdep mman",
    )
    _override(
        src / "qemu/include/qemu/int128.h",
        "#ifdef CONFIG_INT128\n",
        "#if defined(CONFIG_INT128) || (defined(__SIZEOF_INT128__) && !defined(_MSC_VER))\n",
        "int128",
    )
    _override(
        src / "qemu/util/oslib-posix.c",
        '#include <uc_priv.h>\n#include "qemu/osdep.h"\n',
        '#include <uc_priv.h>\n#include "qemu/osdep.h"\n#if defined(__APPLE__)\n#include <malloc/malloc.h>\nextern void *memalign(size_t alignment, size_t size);\n#endif\n',
        "oslib memalign",
    )

    # Strict W^X mprotect(RW <-> RX) patches for iOS arm64 (no MAP_JIT / SPRR)
    replace_once(
        src / "qemu/include/qemu/osdep.h",
        "#if defined(__APPLE__) && defined(HAVE_PTHREAD_JIT_PROTECT) && (defined(__arm__) || defined(__aarch64__))\n"
        "#define USE_MAP_JIT\n"
        "#endif",
        "#if 0 /* iOS arm64 strict W^X */\n"
        "#define USE_MAP_JIT\n"
        "#endif",
        "osdep.h USE_MAP_JIT",
    )
    ta = src / "qemu/accel/tcg/translate-all.c"
    replace_once(ta, "#define DEFAULT_CODE_GEN_BUFFER_SIZE_1 (1 * GiB)",
                 "#define DEFAULT_CODE_GEN_BUFFER_SIZE_1 (32 * MiB)", "code_gen_buf_size")
    replace_once(ta,
                 "    int prot = PROT_WRITE | PROT_READ | PROT_EXEC;\n"
                 "    int flags = MAP_PRIVATE | MAP_ANONYMOUS;",
                 "    int prot = PROT_WRITE | PROT_READ;\n"
                 "    int flags = MAP_PRIVATE | MAP_ANONYMOUS;", "alloc prot")
    replace_once(ta,
                 "#ifdef HAVE_PTHREAD_JIT_PROTECT\n"
                 "    tb_exec_unlock(cpu->uc);\n"
                 "#endif",
                 "    tb_exec_unlock(cpu->uc);", "tb_gen_code unlock")
    replace_once(ta,
                 "#if defined(__APPLE__) && defined(HAVE_PTHREAD_JIT_PROTECT) && defined(HAVE_SPRR) && (defined(__arm__) || defined(__aarch64__))\n"
                 "static bool tb_exec_is_locked(struct uc_struct *uc)\n"
                 "{\n"
                 "    return uc->current_executable;\n"
                 "}\n"
                 "\n"
                 "static void tb_exec_change(struct uc_struct *uc, bool executable)\n"
                 "{\n"
                 "    assert(uc->current_executable == thread_executable());\n"
                 "    if (uc->current_executable != executable) {\n"
                 "        jit_write_protect(executable);\n"
                 "        uc->current_executable = executable;\n"
                 "        assert(\n"
                 "            executable == thread_executable()\n"
                 "        );\n"
                 "    }\n"
                 "}\n"
                 "#else /* not needed on non-Darwin platforms */",
                 "#if defined(__APPLE__) && (defined(__arm__) || defined(__aarch64__))\n"
                 "static bool tb_exec_is_locked(struct uc_struct *uc)\n"
                 "{\n"
                 "    return uc->current_executable;\n"
                 "}\n"
                 "\n"
                 "static void tb_exec_change(struct uc_struct *uc, bool executable)\n"
                 "{\n"
                 "    if (!uc || !uc->tcg_ctx || !uc->tcg_ctx->initial_buffer || !uc->tcg_ctx->initial_buffer_size) {\n"
                 "        return;\n"
                 "    }\n"
                 "    if (uc->current_executable != executable) {\n"
                 "        int prot = executable ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE);\n"
                 "        if (mprotect(uc->tcg_ctx->initial_buffer, uc->tcg_ctx->initial_buffer_size, prot) == 0) {\n"
                 "            uc->current_executable = executable;\n"
                 "        }\n"
                 "    }\n"
                 "}\n"
                 "#else /* not needed on non-Darwin platforms */",
                 "tb_exec_change")
    replace_once(
        src / "qemu/accel/tcg/cpu-exec.c",
        "    /* See if we can patch the calling TB. */\n"
        "    if (last_tb) {\n"
        "        tb_add_jump(last_tb, tb_exit, tb);\n"
        "    }",
        "    /* See if we can patch the calling TB. */\n"
        "    if (last_tb) {\n"
        "        tb_exec_unlock(cpu->uc);\n"
        "        tb_add_jump(last_tb, tb_exit, tb);\n"
        "    }",
        "cpu-exec.c tb_add_jump unlock",
    )

    wrapper = work / "ios-arm64-clang"
    wrapper.write_text(
        "#!/bin/sh\nset -e\nout=\"\"\nskip=0\n"
        "for a in \"$@\"; do\n"
        "  if [ \"$skip\" = 1 ]; then skip=0; continue; fi\n"
        "  case \"$a\" in -m64|-mcx16) continue;; -arch) skip=1; continue;; esac\n"
        "  esc=$(printf \"%s\" \"$a\" | sed \"s/'/'\\\\\\\\''/g\")\n"
        "  out=\"$out '$esc'\"\n"
        "done\n"
        "eval \"exec xcrun clang -target arm64-apple-ios${IOS_MIN_VER} -isysroot \\\"$IOS_SDK\\\" $out\"\n",
        encoding="utf-8",
    )
    wrapper.chmod(wrapper.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    env = dict(os.environ, IOS_SDK=sdk, IOS_MIN_VER=ios_min_ver)
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []
    subprocess.run([
        "cmake", "-S", str(src), "-B", str(bld), *gen,
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_SYSTEM_NAME=Darwin",
        f"-DCMAKE_C_COMPILER={wrapper}",
        # Otherwise CMake takes the macOS SDK from SDKROOT, which Xcode's own python3 sets.
        f"-DCMAKE_OSX_SYSROOT={sdk}",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DUNICORN_BUILD_TESTS=OFF",
        "-DUNICORN_INSTALL=OFF",
        "-DUNICORN_ARCH=aarch64",
    ], env=env, check=True)

    cfg_h = bld / "config-host.h"
    cfg_txt = cfg_h.read_text(encoding="utf-8")
    if "HOST_AARCH64" not in cfg_txt:
        cfg_h.write_text(cfg_txt + "\n#define HOST_AARCH64 1\n", encoding="utf-8")

    subprocess.run(["cmake", "--build", str(bld), "--parallel", jobs], env=env, check=True)

    archives = [
        bld / "libunicorn-static.a",
        bld / "libunicorn-common.a",
        bld / "libaarch64-softmmu.a",
    ]
    out_lib = build_root / "lib/libunicorn_arm64.a"
    subprocess.run(["libtool", "-static", "-o", str(out_lib), *[str(a) for a in archives]], check=True)
    lipo = subprocess.check_output(["lipo", "-info", str(out_lib)], text=True).strip()
    print("Built libunicorn_arm64.a:", lipo)
    if "arm64e" in lipo or "arm64" not in lipo:
        raise SystemExit(f"Expected pure arm64 archive, got: {lipo}")

    inc_dst = build_root / "include/unicorn"
    if inc_dst.exists():
        shutil.rmtree(inc_dst)
    shutil.copytree(src / "include/unicorn", inc_dst)
PY
fi

# 5. Build iOSStore MIT NAC subset (core + emu + assets + sap, pure arm64 non-PAC iOS)
if [ ! -f "$BUILD/lib/libipa_nac_ios.a" ]; then
  echo "==> Building iOSStore NAC subset (arm64 iOS)..."
  IPA_CPP="$DEPS/iOSStore/app/src/main/cpp"
  mkdir -p "$BUILD/obj/ipa_nac"
  IPA_CXXFLAGS="-target arm64-apple-ios${IOS_MIN_VER} -isysroot $SDK -std=c++20 -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I$IPA_CPP -isystem $BUILD/include"

  IPA_SRCS="
    core/bytes.cpp
    core/compress.cpp
    core/crypto.cpp
    core/crypto_aes.cpp
    core/crypto_p256.cpp
    core/crypto_rsa.cpp
    core/der.cpp
    core/error.cpp
    core/fmt.cpp
    core/fs.cpp
    core/http.cpp
    core/io.cpp
    core/json.cpp
    core/log.cpp
    core/operation.cpp
    core/strings.cpp
    core/timeutil.cpp
    core/url.cpp
    core/zip.cpp
    emu/unicorn_engine.cpp
    assets/apfs.cpp
    assets/decmpfs.cpp
    assets/dyld_cache.cpp
    assets/dyld_export.cpp
    assets/lzbitmap.cpp
    assets/lzfse.cpp
    assets/sap_aea.cpp
    assets/sap_archive.cpp
    assets/sap_remote.cpp
    assets/sap_system_os.cpp
    sap/arm64_compat.cpp
    sap/machfixups.cpp
    sap/machimage.cpp
    sap/sap_images.cpp
    sap/sap_machine.cpp
    sap/sap_prelinked.cpp
    sap/sap_shims.cpp
    sap/sap_util.cpp
  "

  IPA_OBJS=""
  ILIST="$BUILD/ipa_nac.list"
  : > "$ILIST"
  for rel in $IPA_SRCS; do
    flat="$(echo "$rel" | tr '/' '_')"
    obj="$BUILD/obj/ipa_nac/${flat%.cpp}.o"
    IPA_OBJS="$IPA_OBJS $obj"
    if [ ! -f "$obj" ]; then
      printf '%s\n' "$IPA_CPP/$rel|$obj" >> "$ILIST"
    fi
  done
  if [ -s "$ILIST" ]; then
    IPA_CXX="$CXX" IPA_CXXFLAGS="$IPA_CXXFLAGS" xargs -P "$JOBS" -n 1 sh -c '
      src="${1%|*}"; obj="${1#*|}"
      # shellcheck disable=SC2086
      "$IPA_CXX" $IPA_CXXFLAGS -c "$src" -o "$obj"
    ' _ < "$ILIST"
  fi

  rm -f "$BUILD/lib/libipa_nac_ios.a"
  "$AR" rcs "$BUILD/lib/libipa_nac_ios.a" $IPA_OBJS
  lipo -info "$BUILD/lib/libipa_nac_ios.a"
  echo "Built libipa_nac_ios.a"
fi

# 7. Build waffle_nacd itself (pure arm64 non-PAC, iOS 26; Unicorn JIT W^X)
echo "==> Compiling waffle_nacd (arm64 non-PAC ios${IOS_MIN_VER})..."
xcrun --sdk iphoneos clang++ \
  -target "arm64-apple-ios${IOS_MIN_VER}" -isysroot "$SDK" \
  -std=c++20 -O2 -fobjc-arc -Wall -Wextra \
  -DWAFFLE_NACD_VERSION='"1.0.0"' \
  -I"$DEPS/iOSStore/app/src/main/cpp" \
  -isystem "$BUILD/include" \
  -framework Foundation -lz -lpthread \
  "$DIR/userland/src/waffle_nacd.mm" \
  "$BUILD/lib/libipa_nac_ios.a" \
  "$BUILD/lib/libunicorn_arm64.a" \
  -o "$OUT/waffle_nacd"
codesign --force --sign - "$OUT/waffle_nacd"
codesign --verify --strict "$OUT/waffle_nacd"
otool -hv "$OUT/waffle_nacd"
otool -L "$OUT/waffle_nacd"
! otool -L "$OUT/waffle_nacd" | grep -q PrivateFrameworks
shasum -a 256 "$OUT/waffle_nacd" | tee "$OUT/waffle_nacd.sha256"
