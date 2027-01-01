#!/usr/bin/env python3
"""Static contract tests for the AppleJPEG bridge (Live Photo / Iris) port.

Covers the pieces that cannot be exercised without an iOS device:
  - kernel / userland ABI header parity (xnu/files/bsd/sys/annibale_jpeg.h vs
    tools/waffle/userland/src/annibale_jpeg.h)
  - kernel wiring: /dev/annibale-jpeg (annibale_jpeg_dev.inc) included from
    annibale_iris.c, MiniAppleJPEG.cpp registered through GenericARMPE and the
    iokit/conf/files patch, MiniDrivers.h prototype
  - userland wiring: waffle_jpegd installed by waffle_root.py with a
    LaunchDaemon that exits when apple_jpeg=0, build script and CI steps
The dynamic host tests live in test-annibale-jpeg-dev.py (kernel bridge) and
test-applejpeg-contract.py (baseline JPEG encoder / AppleJPEG decode contract).
"""
from pathlib import Path
import importlib.util
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
KERNEL_HDR = ROOT / "xnu/files/bsd/sys/annibale_jpeg.h"
USER_HDR = ROOT / "tools/waffle/userland/src/annibale_jpeg.h"
JPEGD_SRC = ROOT / "tools/waffle/userland/src/annibale_jpegd.c"
CODEC_INC = ROOT / "tools/waffle/userland/src/annibale_jpeg_codec.inc"
DECODE_INC = ROOT / "tools/waffle/userland/src/annibale_jpeg_decode.inc"
IRIS_SRC = ROOT / "xnu/files/bsd/dev/annibale/annibale_iris.c"
JPEG_DEV = ROOT / "xnu/files/bsd/dev/annibale/annibale_jpeg_dev.inc"
MINI_JPEG = ROOT / "xnu/files/iokit/Kernel/MiniAppleJPEG.cpp"
GENERIC_PE = ROOT / "xnu/files/iokit/Kernel/GenericARMPE.cpp"
MINI_DRIVERS_H = ROOT / "xnu/files/iokit/Kernel/MiniDrivers.h"
IOKIT_FILES_PATCH = ROOT / "xnu26/patches/30-iokit%conf%files.patch"
BUILD_SH = ROOT / "tools/waffle/build_waffle_jpegd.sh"
WAFFLE_ROOT = ROOT / "tools/waffle/waffle_root.py"
CI_YML = ROOT / ".github/workflows/waffle-input26.yml"


def norm(s: str) -> str:
    return re.sub(r"\s+", " ", s).strip()


def test_abi_parity():
    assert KERNEL_HDR.read_bytes() == USER_HDR.read_bytes(), (
        "kernel and userland annibale_jpeg.h differ")
    hdr = KERNEL_HDR.read_text(encoding="utf-8")
    for tok in (
        "#define ANNIBALE_JPEG_DEVICE            \"/dev/annibale-jpeg\"",
        "APPLEJPEG_SEL_ENCODE_V2",
        "APPLEJPEG_SEL_DECODE_V2",
        "struct annibale_jpeg_job",
        "ANNIBALE_JPEG_IOC_WAIT_JOB",
        "ANNIBALE_JPEG_IOC_COMPLETE_JOB",
        "ANNIBALE_JPEG_IOC_GET_STATS",
    ):
        assert tok in hdr, tok


def test_kernel_wiring():
    jdev = norm(JPEG_DEV.read_text(encoding="utf-8"))
    for tok in (
        "static LCK_MTX_DECLARE(jpeg_lock",
        "annibale_jpeg_is_enabled(void)",
        "annibale_jpeg_submit_job(",
        "annibale_jpeg_init(void)",
        "devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, \"annibale-jpeg\")",
        "suser(cred, NULL)",
    ):
        assert tok in jdev, tok

    iris = IRIS_SRC.read_text(encoding="utf-8")
    assert '#include "annibale_jpeg_dev.inc"' in iris
    assert "annibale_jpeg_init();" in iris
    # The include and init call stay outside ANNIBALE_IRIS_HOST_TEST.
    assert "#ifndef ANNIBALE_IRIS_HOST_TEST\n#include \"annibale_jpeg_dev.inc\"" in iris

    mini = MINI_JPEG.read_text(encoding="utf-8")
    for tok in (
        'setName("AppleJPEGDriver")',
        'setProperty(kIOUserClientClassKey, "AppleJPEGDriverUserClient")',
        "annibale_jpeg_submit_job(selector, req, expectedSize,",
        "applejpeg_validate_encode_req(selector, req, expectedSize)",
        "applejpeg_validate_decode_req(selector, &req->base, expectedSize)",
        "MiniIOSurfaceCopy(req->base.src_surface_id)",
        "MiniAppleJPEGStart(IOService * provider)",
        "if (!annibale_jpeg_is_enabled())",
    ):
        assert tok in mini, tok

    pe = GENERIC_PE.read_text(encoding="utf-8")
    assert "MiniM2ScalerStart(this);\n\tMiniAppleJPEGStart(this);" in pe
    assert "void MiniAppleJPEGStart(IOService * provider);" in MINI_DRIVERS_H.read_text(encoding="utf-8")

    patch = IOKIT_FILES_PATCH.read_text(encoding="utf-8")
    assert "+iokit/Kernel/MiniAppleJPEG.cpp\t\t\toptional iokitcpp" in patch


def test_daemon_static():
    src = JPEGD_SRC.read_text(encoding="utf-8")
    for tok in (
        "annibale_jpeg.h",
        "annibale_jpeg_codec.inc",
        "annibale_jpeg_decode.inc",
        "ANNIBALE_JPEG_IOC_WAIT_JOB",
        "ANNIBALE_JPEG_IOC_COMPLETE_JOB",
        "IOSurfaceLookup",
        "annibale_jpeg_decode_applejpeg",
        'if (errno == ENOENT) {',
        "return 0;",
    ):
        assert tok in src, tok
    # The worker is a thin bridge: it must not parse JPEG itself on encode.
    assert "annibale_jpeg_encode_baseline" in src
    assert "annibale_jpeg_decode_applejpeg" in src
    assert DECODE_INC.read_text(encoding="utf-8").count(
        "/System/Library/PrivateFrameworks/AppleJPEG.framework/AppleJPEG") >= 1
    assert CODEC_INC.read_text(encoding="utf-8").strip()


def test_build_script():
    s = BUILD_SH.read_text(encoding="utf-8")
    for tok in (
        "-arch arm64e",
        "-framework CoreFoundation -framework IOSurface",
        "$SRC/annibale_jpegd.c",
        "-o \"$OUT/waffle_jpegd\"",
        "/dev/annibale-jpeg",
        "/System/Library/PrivateFrameworks/AppleJPEG.framework/AppleJPEG",
        "codesign --force --sign - \"$OUT/waffle_jpegd\"",
        "shasum -a 256 \"$OUT/waffle_jpegd\"",
        "PrivateFrameworks",
    ):
        assert tok in s, tok


def load_waffle_root():
    if "camera_profiles" not in sys.modules:
        spec = importlib.util.spec_from_file_location(
            "camera_profiles", ROOT / "tools/waffle/camera_profiles.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        sys.modules["camera_profiles"] = mod
    spec = importlib.util.spec_from_file_location("waffle_root", WAFFLE_ROOT)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def test_root_wiring():
    wr = load_waffle_root()
    assert "waffle_jpegd" in wr.INPUT26_OPTIONAL_BINS
    d = wr.JPEGD_LAUNCH_DAEMON
    assert wr.JPEGD_LAUNCH_DAEMON_KEY == (
        "/System/Library/LaunchDaemons/com.annibale.waffle-jpegd.plist")
    assert d["Label"] == "com.annibale.waffle-jpegd"
    assert d["ProgramArguments"] == ["/annibale/bin/waffle_jpegd", "--daemon"]
    assert d["UserName"] == "root"
    assert d["RunAtLoad"] is True
    assert d["KeepAlive"] is False
    assert d["StandardOutPath"] == "/private/var/tmp/waffle_jpegd.log"
    assert d["StandardErrorPath"] == "/private/var/tmp/waffle_jpegd.log"
    src = WAFFLE_ROOT.read_text(encoding="utf-8")
    assert "if 'waffle_jpegd' in installed_bins:" in src
    assert "ld[JPEGD_LAUNCH_DAEMON_KEY] = dict(JPEGD_LAUNCH_DAEMON)" in src


def test_ci_wiring():
    s = CI_YML.read_text(encoding="utf-8")
    assert "bash tools/waffle/build_waffle_jpegd.sh out" in s
    assert "python3 tools/tests/test-waffle-jpegd.py" in s
    assert "python3 tools/tests/test-annibale-jpeg-dev.py" in s
    assert "python3 tools/tests/test-applejpeg-contract.py" in s


def main():
    test_abi_parity()
    test_kernel_wiring()
    test_daemon_static()
    test_build_script()
    test_root_wiring()
    test_ci_wiring()
    print("waffle_jpegd static contract tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
