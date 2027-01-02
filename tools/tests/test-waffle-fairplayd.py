#!/usr/bin/env python3
"""Host tests for the OnePlus 12 waffle_fairplayd offline FairPlay decryptor.

Covers:
  * waffle_fairplayd_compat.h compiled and exercised natively (fixed OnePlus 12
    paths, shared loopback request guard, no jbroot dependency)
  * static contracts tying waffle_fairplayd.mm -> waffle_root.py -> CI build
    step -> build_waffle_fairplayd.sh (iAuth-derived, GPL-3.0-or-later)
  * state layout under /private/var/waffle_anisetted/fairplay
  * HTTP route surface and CLI verbs preserved from upstream
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "tools/waffle/userland/src"
DAEMON = SRC / "waffle_fairplayd.mm"
COMPAT = SRC / "waffle_fairplayd_compat.h"
NACD_COMPAT = SRC / "waffle_nacd_compat.h"
WAFFLE_ROOT = ROOT / "tools/waffle/waffle_root.py"
WORKFLOW = ROOT / ".github/workflows/waffle-input26.yml"
BUILD_SH = ROOT / "tools/waffle/build_waffle_fairplayd.sh"

HARNESS = r"""
#include "waffle_fairplayd_compat.h"
#include <cassert>
#include <cstring>
#include <string>

int main() {
  /* fixed OnePlus 12 state root shared with anisetted / nacd */
  assert(std::string(WAFFLE_FAIRPLAY_STATE_DIR) == "/private/var/waffle_anisetted");
  assert(std::string(WAFFLE_FAIRPLAY_DIR) == "/private/var/waffle_anisetted/fairplay");
  assert(std::string(WAFFLE_FAIRPLAY_LOG_PATH) == "/private/var/tmp/waffle_fairplayd.log");
  assert(std::string(WAFFLE_FAIRPLAY_LOG_BACKUP_PATH) == "/private/var/tmp/waffle_fairplayd.log.1");

  /* shared loopback guard (same implementation store26 / nacd use) */
  std::string ok = "POST /v1/fairplay/import HTTP/1.1\r\nHost: 127.0.0.1:6968\r\nContent-Length: 16\r\n\r\n";
  assert(waffle::is_local_client_request(ok));
  std::string lh = "GET /health HTTP/1.1\r\nHost: localhost:6968\r\n\r\n";
  assert(waffle::is_local_client_request(lh));
  std::string origin = "POST /v1/fairplay/erase HTTP/1.1\r\nHost: 127.0.0.1:6968\r\nOrigin: http://evil.example\r\n\r\n";
  assert(!waffle::is_local_client_request(origin));
  std::string rebind = "GET /v1/fairplay/status HTTP/1.1\r\nHost: example.com\r\n\r\n";
  assert(!waffle::is_local_client_request(rebind));

  /* prepare hook exists and is callable */
  (void)&waffle_fairplayd_prepare_dirs;
  return 0;
}
"""


def run_harness():
    cc = None
    for cand in ("/usr/bin/clang++", "/usr/bin/g++"):
        if Path(cand).exists():
            cc = cand
            break
    assert cc, "no host C++ compiler"
    with tempfile.TemporaryDirectory() as td:
        cpp = Path(td) / "harness.cpp"
        exe = Path(td) / "harness"
        cpp.write_text(HARNESS)
        subprocess.run([cc, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(SRC),
                        str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def test_daemon_static():
    s = DAEMON.read_text()
    assert "SPDX-License-Identifier: GPL-3.0-or-later" in s
    assert "tiann/iauth" in s and "52fdb793" in s
    assert "#define WAFFLE_FAIRPLAYD_VERSION \"1.0.0\"" in s
    assert "constexpr uint16_t kDefaultPort = 6968;" in s
    # HTTP surface
    for route in ("/health", "/v1/fairplay/status", "/v1/fairplay/verified",
                  "/v1/fairplay/import", "/v1/fairplay/erase", "/v1/fairplay/asset",
                  "/v1/fairplay/asset/status", "/v1/fairplay/asset/remove"):
        assert route in s, route
    # CLI verbs
    for verb in ('pos[0] == "import"', 'pos[0] == "erase"', 'pos[0] == "decrypt"',
                 'pos[0] == "status"'):
        assert verb in s, verb
    # local guard + fixed state root + ClientLimiter (#68) + open_safe_log_fp (#65) wired in
    assert "waffle::is_local_client_request(hdrs)" in s
    assert "waffle::ClientLimiter" in s
    assert "waffle::ClientSlot" in s
    assert "waffle::reject_busy_client_json" in s
    assert "waffle::open_safe_log_fp" in s
    assert "waffle_fairplayd_prepare_dirs();" in s
    assert "WAFFLE_FAIRPLAY_STATE_DIR" in s
    assert "WAFFLE_FAIRPLAY_LOG_PATH" in s
    assert "WAFFLE_FAIRPLAY_LOG_BACKUP_PATH" in s
    # single shared state root, fairplay/ subdir required to be 0700
    assert 'return path_join(g_state_dir, "fairplay");' in s
    assert "ensure_private_dir(fairplay_dir())" in s
    # no iDroid bootstrap residue in code
    for bad in ("idroid_jbpath", "IDROID_JB_ROOT", "idroid_daemon_setup",
                "idroid::is_local_client_request", '"/var/db/idroid-auth"'):
        assert bad not in s, bad
    assert "waffle-fairplayd" in s


def test_compat_header():
    c = COMPAT.read_text()
    assert '#include "waffle_nacd_compat.h"' in c
    assert '#define WAFFLE_FAIRPLAY_STATE_DIR       WAFFLE_NACD_DIR' in c
    assert '#define WAFFLE_FAIRPLAY_DIR             WAFFLE_NACD_DIR "/fairplay"' in c
    assert '#define WAFFLE_FAIRPLAY_LOG_PATH        "/private/var/tmp/waffle_fairplayd.log"' in c
    assert "waffle_fairplayd_prepare_dirs" in c
    assert "mkdir(WAFFLE_FAIRPLAY_STATE_DIR, 0755);" in c
    n = NACD_COMPAT.read_text()
    assert '#define WAFFLE_NACD_DIR             "/private/var/waffle_anisetted"' in n
    assert "O_NOFOLLOW" in n and "S_ISREG" in n


def test_root_and_workflow():
    r = WAFFLE_ROOT.read_text()
    assert '"waffle_fairplayd"' in r
    assert "FAIRPLAYD_LAUNCH_DAEMON_KEY" in r
    assert '"/annibale/bin/waffle_fairplayd"' in r
    assert '"--port", "6968"' in r
    assert "if 'waffle_fairplayd' in installed_bins:" in r
    assert "/private/var/tmp/waffle_fairplayd.log" in r
    w = WORKFLOW.read_text()
    assert "build_waffle_fairplayd.sh out" in w
    b = BUILD_SH.read_text()
    assert "9883225cbacb7af257477d009eaa2ef1dda2abba" in b
    assert "waffle_fairplayd.mm" in b
    assert "libipa_fairplay_ios.a" in b and "libipa_fairplay_core_ios.a" in b
    for rel in ("fairplay/fairplay_ipa.cpp", "fairplay/current/class.cpp", "core/plist.cpp"):
        assert rel in b, rel


def main():
    run_harness()
    test_daemon_static()
    test_compat_header()
    test_root_and_workflow()
    print("waffle_fairplayd host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
