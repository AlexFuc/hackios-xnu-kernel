#!/usr/bin/env python3
"""Host tests for the OnePlus 12 software Face ID userland (waffle_faced).

Covers:
  - ABI parity between the kernel gate header (xnu/files/bsd/sys/annibale_face.h)
    and the device-side mirror (tools/waffle/userland/src/waffle_faced_compat.h)
  - the pure-C consecutive-hit / cooldown / window state machine compiled on the host
  - static contract of the daemon, the SpringBoard bridge, the build script,
    the ramdisk wiring (waffle_root.py) and the CI workflow
"""
from pathlib import Path
import importlib.util
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
KERNEL_HDR = ROOT / "xnu/files/bsd/sys/annibale_face.h"
COMPAT_HDR = ROOT / "tools/waffle/userland/src/waffle_faced_compat.h"
DAEMON_SRC = ROOT / "tools/waffle/userland/src/waffle_faced.mm"
CORE_SRC = ROOT / "tools/waffle/userland/src/waffle_face_core.mm"
SB_SRC = ROOT / "tools/waffle/userland/src/waffle_face_sb.m"
BUILD_SH = ROOT / "tools/waffle/build_waffle_faced.sh"
WAFFLE_ROOT = ROOT / "tools/waffle/waffle_root.py"
CI_YML = ROOT / ".github/workflows/waffle-input26.yml"


def norm(s: str) -> str:
    return re.sub(r"\s+", " ", s).strip()


def preprocess(path: Path) -> str:
    """Strip C comments and collapse whitespace for robust text matching."""
    text = path.read_text(encoding="utf-8")
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return norm(text)


def struct_fields(src: str, name: str):
    m = re.search(r"struct\s+" + re.escape(name) + r"\s*\{(.*?)\};", src, re.S)
    assert m, f"struct {name} not found"
    fields = []
    for decl in m.group(1).split(";"):
        decl = norm(decl)
        if not decl:
            continue
        fm = re.match(r"^([A-Za-z_][A-Za-z0-9_\s]*?)\s+([A-Za-z_][A-Za-z0-9_]*)(\[[^\]]*\])?$", decl)
        assert fm, f"unparsed field in {name}: {decl!r}"
        typ = norm(fm.group(1))
        arr = (fm.group(3) or "").replace(" ", "")
        fields.append((typ, fm.group(2), arr))
    return fields


def test_abi_parity():
    k = preprocess(KERNEL_HDR)
    w = preprocess(COMPAT_HDR)
    pairs = [
        ("ANNIBALE_FACE_DEVICE", r'"([^"]+)"', "WFFACE_KDEV_PATH", r'"([^"]+)"'),
        ("ANNIBALE_FACE_DAEMON_PATH", r'"([^"]+)"', "WFFACE_DAEMON_PATH", r'"([^"]+)"'),
        ("ANNIBALE_FACE_ABI_VERSION", r"(\d+)u", "WFFACE_ABI_VERSION", r"(\d+)u"),
        ("ANNIBALE_FACE_BIO_UNLOCK_TTL", r"(\d+)u", "WFFACE_BIO_UNLOCK_TTL_S", r"(\d+)u"),
        ("ANNIBALE_FACE_MAX_ACM_CTX", r"(\d+)u", "WFFACE_MAX_ACM_CTX", r"(\d+)u"),
        ("ANNIBALE_FACE_ANY_UID", r"(0x[0-9a-fA-F]+)u?", "WFFACE_ANY_UID", r"(0x[0-9a-fA-F]+)u?"),
    ]
    for kname, kpat, wname, wpat in pairs:
        km = re.search(r"#define\s+" + kname + r"\s+" + kpat, k)
        wm = re.search(r"#define\s+" + wname + r"\s+" + wpat, w)
        assert km and wm, (kname, wname)
        assert km.group(1) == wm.group(1), (kname, km.group(1), wm.group(1))

    k_io = re.findall(r"#define\s+(ANNIBALE_FACE_IOC_\w+)\s+(_I\w+)\(([^)]*)\)", k)
    w_io = re.findall(r"#define\s+(WFFACE_IOC_\w+)\s+(_I\w+)\(([^)]*)\)", w)
    assert len(k_io) == len(w_io) == 3
    for (kn, kmac, karg), (wn, wmac, warg) in zip(k_io, w_io):
        assert kn.replace("ANNIBALE_FACE_IOC_", "") == wn.replace("WFFACE_IOC_", "")
        assert kmac == wmac, (kmac, wmac)
        # same group, number, and struct size (struct tag renamed)
        assert karg == warg.replace("struct wfface_", "struct annibale_face_"), (karg, warg)

    for ks, ws in (("annibale_face_status", "wfface_status"),
                   ("annibale_face_match_req", "wfface_match_req")):
        kf = struct_fields(k, ks)
        wf = struct_fields(w, ws)
        assert len(kf) == len(wf), (ks, kf, wf)
        for (kt, kn, ka), (wt, wn, wa) in zip(kf, wf):
            assert kt == wt and kn == wn, (ks, (kt, kn), (wt, wn))
            # array bound names are mapped through the constant pair
            assert ka.replace("ANNIBALE_FACE_MAX_ACM_CTX", "WFFACE_MAX_ACM_CTX") == wa, (ks, ka, wa)
    assert "static_assert(sizeof(struct wfface_template_header) == WFFACE_TEMPLATE_HEADER_SIZE" in (
        DAEMON_SRC.read_text())
    assert "static_assert(sizeof(struct wfface_status) == 32u" in DAEMON_SRC.read_text()
    assert "static_assert(sizeof(struct wfface_match_req) == 92u" in DAEMON_SRC.read_text()


HARNESS = r"""
#include "waffle_faced_compat.h"
#include <assert.h>
#include <string.h>

int main(void) {
    wfface_policy p;
    wfface_policy_default(&p);
    assert(p.threshold >= WFFACE_MIN_THRESHOLD && p.threshold <= WFFACE_MAX_THRESHOLD);
    assert(p.required_hits == 2u);
    assert(wfface_threshold_valid(0.36f));
    assert(!wfface_threshold_valid(0.01f));
    assert(!wfface_threshold_valid(1.5f));
    assert(wfface_uid_valid(501u));
    assert(wfface_uid_valid(WFFACE_ANY_UID));
    assert(!wfface_uid_valid(0u));

    wfface_sm sm;
    wfface_sm_init(&sm);
    int64_t t = 1000;

    /* no face -> reject, streak stays 0 */
    assert(wfface_sm_feed(&sm, &p, false, false, 0.0f, t) == WFFACE_FEED_REJECT);
    assert(sm.hit_streak == 0u);

    /* face present but too far -> reject */
    assert(wfface_sm_feed(&sm, &p, true, true, p.threshold + 0.05f, t) == WFFACE_FEED_REJECT);

    /* first accepted frame: hit (streak 1), second: match */
    assert(wfface_sm_feed(&sm, &p, true, true, 0.20f, t) == WFFACE_FEED_HIT);
    assert(sm.hit_streak == 1u);
    assert(wfface_sm_feed(&sm, &p, true, true, 0.25f, t + 10) == WFFACE_FEED_MATCH);
    assert(sm.unlocks_total == 1u);
    assert(sm.guard_until_ms == t + 10 + (int64_t)p.unlock_guard_ms);
    /* during the guard the state machine ignores frames */
    assert(wfface_sm_feed(&sm, &p, true, true, 0.10f, t + 20) == WFFACE_FEED_IGNORED);
    /* after the guard an out-of-threshold frame rejects again */
    int64_t g = t + 10 + (int64_t)p.unlock_guard_ms + 1;
    assert(wfface_sm_feed(&sm, &p, true, true, p.threshold + 0.01f, g) == WFFACE_FEED_REJECT);

    /* unusable face never contributes to the streak */
    assert(wfface_sm_feed(&sm, &p, true, true, 0.1f, g) == WFFACE_FEED_HIT);
    assert(wfface_sm_feed(&sm, &p, true, false, 0.1f, g) == WFFACE_FEED_REJECT);
    assert(sm.hit_streak == 0u);

    /* frame budget -> WINDOW_DONE on the last allowed frame */
    wfface_policy q = p;
    q.max_frames_per_window = 3u;
    wfface_sm sm2;
    wfface_sm_init(&sm2);
    assert(wfface_sm_feed(&sm2, &q, false, false, 0.0f, 1) == WFFACE_FEED_REJECT);
    assert(wfface_sm_feed(&sm2, &q, false, false, 0.0f, 2) == WFFACE_FEED_REJECT);
    assert(wfface_sm_feed(&sm2, &q, false, false, 0.0f, 3) == WFFACE_FEED_WINDOW_DONE);
    assert(sm2.frames_this_window == 3u);

    /* window end -> cooldown -> sessions pause after max_windows_per_lock */
    wfface_policy r = p;
    r.max_windows_per_lock = 2u;
    r.cooldown_ms = 100u;
    r.session_pause_ms = 5000u;
    wfface_sm sm3;
    wfface_sm_init(&sm3);
    wfface_sm_end_window(&sm3, &r, 1000);
    assert(sm3.windows_this_lock == 1u);
    assert(sm3.cooldown_until_ms == 1100);
    assert(wfface_sm_feed(&sm3, &r, true, true, 0.1f, 1050) == WFFACE_FEED_IGNORED);
    wfface_sm_end_window(&sm3, &r, 2000);
    assert(sm3.windows_this_lock == 0u);
    assert(sm3.session_pauses == 1u);
    assert(sm3.cooldown_until_ms == 7000);
    assert(wfface_sm_feed(&sm3, &r, true, true, 0.1f, 6500) == WFFACE_FEED_IGNORED);
    assert(wfface_sm_feed(&sm3, &r, true, true, 0.1f, 7000) == WFFACE_FEED_HIT);

    /* lock transition clears the per-lock session counters */
    wfface_sm_end_window(&sm3, &r, 8000);
    assert(sm3.windows_this_lock >= 1u);
    wfface_sm_on_lock(&sm3);
    assert(sm3.windows_this_lock == 0u);
    assert(sm3.cooldown_until_ms == 0);
    wfface_sm_clear_guard(&sm3);
    assert(sm3.guard_until_ms == 0);
    return 0;
}
"""


def run_harness():
    cc = None
    for cand in ("/usr/bin/clang", "/usr/bin/cc"):
        if Path(cand).exists():
            cc = cand
            break
    assert cc
    with tempfile.TemporaryDirectory() as td:
        c = Path(td) / "h.c"
        exe = Path(td) / "h"
        c.write_text(HARNESS)
        subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I", str(COMPAT_HDR.parent),
                        str(c), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def test_daemon_static():
    s = DAEMON_SRC.read_text() + "\n" + CORE_SRC.read_text()
    for tok in (
        "WFFACE_KDEV_PATH",
        "WFFACE_IOC_MATCH",
        "WFFACE_IOC_GET_STATUS",
        "WFFACE_IOC_DROP_UNLOCK",
        "return wf_face_match_ext(uid, for_unlock, false, NULL, 0u, out);",
        "WFFACE_NOTIFY_UNLOCK",
        "WFFACE_NOTIFY_LOCKSTATE",
        "WFFACE_NOTIFY_BLANKED",
        "notify_post(WFFACE_NOTIFY_UNLOCK)",
        "AVCaptureDevicePositionFront",
        "AVCaptureDeviceTypeBuiltInWideAngleCamera",
        "AVCaptureVideoDataOutput",
        "VNDetectFaceRectanglesRequest",
        "VNGenerateImageFeaturePrintRequest",
        "computeDistance:&d toFeaturePrintObservation:t error:&err",
        "archivedDataWithRootObject:fp",
        "unarchivedObjectOfClass:[VNFeaturePrintObservation class]",
        "O_NOFOLLOW",
        "O_EXCL",
        "fchmod(fd, 0600)",
        "fchown(fd, 0, 0)",
        "renameat(dirfd",
        "fsync(",
        "flock(lockFd, LOCK_EX | LOCK_NB)",
        "geteuid() != 0",
        "wfface_sm_feed",
        "wfface_sm_end_window",
        "wfface_sm_on_lock",
        "WFFACE_FACE_DIR",
        "WFFACE_TEMPLATE_MAGIC",
        "wf_crc32",
        "wf_face_print_from_image",
        "wf_face_print_from_handlers",
        "wf_enroll_from_images",
        "wf_match_once_image",
        "wf_cmd_selftest",
        "wf_post_unlock_notify",
        "WAFFLE_FACED_HOST_TEST",
        "--input-image",
        "selftest",
    ):
        assert tok in s, tok
    # Privacy: no image / frame persistence APIs.
    for forbidden in ("CGImageDestination", "UIImageWriteToSavedPhotosAlbum",
                      "NSData dataWithBytes:&pb", "writeToFile:"):
        assert forbidden not in s, forbidden
    # Only ever asks for the unlock grant: wf_face_match() passes for_credential_set=false.
    assert "wf_face_match_ext(uid, for_unlock, false, NULL, 0u, out)" in s
    assert "wf_face_match(_uid, true, &mreq)" in s


def test_sb_static():
    s = SB_SRC.read_text()
    for tok in (
        "WFSB_NOTIFY_UNLOCK",
        '"com.annibale.face.unlock"',
        "SBLockScreenManager",
        "attemptUnlockWithPasscode:",
        "attemptUnlockWithPasscode:completion:",
        "attemptUnlockWithPasscode:finishUIUnlock:completion:",
        "unlockUIFromSource:withOptions:",
        "methodSignatureForSelector",
        "IOServiceMatching(\"AppleKeyStore\")",
        "IOConnectCallScalarMethod(conn, WFSB_AKS_SELECTOR_UNLOCK_DEVICE",
        "WFSB_AKS_SELECTOR_UNLOCK_DEVICE 0x09u",
        "UNLOCK_SOURCE_COVER_SHEET 25",
        "strcmp(prog, \"SpringBoard\")",
        "notify_register_dispatch",
        "/private/var/tmp/waffle_faced_sb.log",
    ):
        assert tok in s, tok


def test_build_script():
    s = BUILD_SH.read_text()
    for tok in (
        "waffle_faced.mm",
        "waffle_face_core.mm",
        "waffle_face_sb.m",
        "-framework Vision",
        "-framework AVFoundation",
        "-framework IOKit",
        "-framework CoreMedia",
        "-framework CoreGraphics",
        "-framework ImageIO",
        "-dynamiclib -install_name /annibale/lib/libannibale-face-sb.dylib",
        "arm64e",
        "codesign --force --sign -",
        "codesign --verify --strict",
        "PrivateFrameworks",
        "waffle_faced.sha256",
        "libannibale-face-sb.dylib.sha256",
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
    assert "waffle_faced" in wr.INPUT26_OPTIONAL_BINS
    dl = dict(wr.INPUT26_OPTIONAL_DYLIBS)
    assert "lib/libannibale-face-sb.dylib" in dl
    assert dl["lib/libannibale-face-sb.dylib"] == (
        "/annibale/lib/libannibale-face-sb.dylib SpringBoard")
    d = wr.FACED_LAUNCH_DAEMON
    assert wr.FACED_LAUNCH_DAEMON_KEY == (
        "/System/Library/LaunchDaemons/com.annibale.waffle-faced.plist")
    assert d["Label"] == "com.annibale.waffle-faced"
    assert d["ProgramArguments"][:2] == ["/annibale/bin/waffle_faced", "daemon"]
    assert d["UserName"] == "root"
    assert d["RunAtLoad"] is True and d["KeepAlive"] is True
    assert d["StandardOutPath"] == "/private/var/tmp/waffle_faced.log"
    assert d["Umask"] == 0o077
    src = WAFFLE_ROOT.read_text()
    assert "if 'waffle_faced' in installed_bins:" in src
    assert "ld[FACED_LAUNCH_DAEMON_KEY] = dict(FACED_LAUNCH_DAEMON)" in src


def test_ci_wiring():
    s = CI_YML.read_text()
    assert "bash tools/waffle/build_waffle_faced.sh out" in s


def main():
    test_abi_parity()
    run_harness()
    test_daemon_static()
    test_sb_static()
    test_build_script()
    test_root_wiring()
    test_ci_wiring()
    print("waffle_faced host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
