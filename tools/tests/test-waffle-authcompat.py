#!/usr/bin/env python3
"""Host tests for the OnePlus 12 waffle_authcompat (Apple ID / FairPlay client) tweak.

Covers:
  * waffle_authcompat_compat.h compiled and exercised natively (path remap,
    fixed daemon ports)
  * static contracts tying waffle_authcompat.mm / waffle_authcompat_hooks.mm ->
    waffle_anisetted (/v1/anisette + X-Idroid-GSA aliases) -> waffle_nacd
    (shared identity.json with store_guid) -> waffle_root.py -> CI build step
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "tools/waffle/userland/src"
AUTHCOMPAT = SRC / "waffle_authcompat.mm"
HOOKS = SRC / "waffle_authcompat_hooks.mm"
HOOKS_H = SRC / "waffle_authcompat_hooks.h"
COMPAT = SRC / "waffle_authcompat_compat.h"
ANISETTED = SRC / "waffle_anisetted.mm"
NACD = SRC / "waffle_nacd.mm"
WAFFLE_ROOT = ROOT / "tools/waffle/waffle_root.py"
WORKFLOW = ROOT / ".github/workflows/waffle-input26.yml"

HARNESS = r"""
#include "waffle_authcompat_compat.h"
#include <cassert>
#include <cstring>
#include <string>

int main() {
  /* /var/db/idroid-auth -> /private/var/waffle_anisetted */
  assert(std::string(waffle_jbpath("/var/db/idroid-auth/identity.json")) ==
         "/private/var/waffle_anisetted/identity.json");
  assert(std::string(waffle_jbpath("/var/db/idroid-auth/storefront.txt")) ==
         "/private/var/waffle_anisetted/storefront.txt");
  assert(std::string(waffle_jbpath("/var/db/idroid-auth/auth_native_mode.txt")) ==
         "/private/var/waffle_anisetted/auth_native_mode.txt");
  /* /tmp -> /private/var/tmp for both the dir and files below it */
  assert(std::string(waffle_jbpath("/tmp")) == "/private/var/tmp");
  assert(std::string(waffle_jbpath("/tmp/auth-compat.log")) ==
         "/private/var/tmp/auth-compat.log");
  assert(std::string(waffle_jbpath("/tmp/auth-compat.log.1")) ==
         "/private/var/tmp/auth-compat.log.1");
  /* anything else lives under the waffle auth state root */
  assert(std::string(waffle_jbpath("/Applications/AppleAuthImporter.app")) ==
         "/private/var/waffle_anisetted/Applications/AppleAuthImporter.app");
  assert(std::string(waffle_jbpath("")) == "/private/var/waffle_anisetted");
  /* fixed daemon ports shared with waffle_anisetted / nacd / fairplayd */
  assert(WAFFLE_AUTHCOMPAT_ANISETTE_PORT == 6969u);
  assert(WAFFLE_AUTHCOMPAT_NAC_PORT == 19836u);
  assert(WAFFLE_AUTHCOMPAT_FAIRPLAY_PORT == 6968u);
  assert(std::string(WAFFLE_AUTHCOMPAT_STATE_ROOT) == "/private/var/waffle_anisetted");
  assert(std::string(WAFFLE_AUTHCOMPAT_TMP_ROOT) == "/private/var/tmp");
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


def test_authcompat_static():
    s = AUTHCOMPAT.read_text()
    assert "SPDX-License-Identifier: GPL-3.0-or-later" in s
    assert "tiann/iauth" in s and "52fdb7939d72b99c5a1fb01c8a909cb271d3f33d" in s
    assert '#include "waffle_authcompat_compat.h"' in s
    assert '#include "waffle_authcompat_hooks.h"' in s
    assert "constexpr uint16_t kDaemonPort = 6969;" in s
    assert "constexpr uint16_t kNacRelayPort = 19836;" in s
    assert "constexpr uint16_t kFairplayPort = 6968;" in s
    assert "idroid_jbpath" not in s
    assert "waffle_jbpath(" in s
    assert "__attribute__((constructor))" in s
    assert "WAFFLE_AUTHCOMPAT_VERSION" in s
    assert "waffle::" not in s
    # the process gates the tweak hooks must cover
    for name in ("akd", "accountsd", "appleaccountd", "appstored", "AppStore", "installd"):
        assert ('"%s"' % name) in s, name
    # loopback daemon call sites
    for tok in ('"/v1/anisette"', '"/reprovision"', '"/health"', '"/v1/fairplay/asset/',
                'ak_addDeviceSerialNumberHeader', 'libannibale-mad', 'ActivationState',
                'ECONNREFUSED', 'fmflocator', '_keychainLock_updateItem:', 'O_NOFOLLOW'):
        assert tok in s, tok
    assert "X-Idroid-GSA-Client-Info" in s and "X-Idroid-GSA-Device-Id" in s


def test_hooks_and_header():
    h = HOOKS.read_text()
    assert "SPDX-License-Identifier: GPL-3.0-or-later" in h
    assert "tiann/iauth" in h
    assert '#include "waffle_authcompat_compat.h"' in h
    assert '#include "waffle_authcompat_hooks.h"' in h
    assert "install_function_hooks" in h
    assert "MSHookFunction" in h
    assert "DYLD_INTERPOSE" in h or "__interpose" in h
    assert "waffle_authcompat_active" in h
    assert "is_fairplay_service_name" in h
    assert "waffle_jbpath(" in h and "idroid_jbpath" not in h
    hh = HOOKS_H.read_text()
    assert "install_function_hooks" in hh
    assert "waffle_authcompat_active" in hh


def test_anisette_compat():
    s = ANISETTED.read_text()
    assert 'path_is_endpoint(path, "/v1/anisette")' in s
    assert 'path_is_endpoint(path, "/v1/kbsync")' in s
    assert 'path_is_endpoint(path, "/v1/mescal-sign")' in s
    assert 'path_is_endpoint(path, "/v1/configurator/acquire")' in s
    assert 'path_is_endpoint(path, "/v1/configurator/auth")' in s
    assert 'path_is_endpoint(path, "/v1/configurator/status")' in s
    assert 'path_is_endpoint(path, "/v1/configurator/erase")' in s
    assert '"com.apple.dt.Xcode"' in s and '"com.apple.gs.xcode.auth"' in s
    assert "WF_ANI_GSA_HEADER_VER" in s
    assert "identity.json" in s
    assert "waffle::ClientLimiter" in s
    assert '@"X-Idroid-GSA-Client-Info": @WF_ANI_PROV_CLIENT_INFO' in s
    assert '@"X-Idroid-GSA-Device-Id": wf_safe_nsstr(device_id.c_str()' in s
    assert '\\"store_guid\\":\\"' in s
    assert "X-Waffle-GSA-Client-Info" in s

    st = (SRC / "waffle_store26.m").read_text()
    assert "waffle_authcompat_active" in st
    assert "WS_SCOPE_PREFS_BATTERY" in st
    assert "g_authcompat_active" in st

    init_patch = (ROOT / "tools/waffle/userland/waffle-auth-init.patch").read_text()
    for tok in ("WAFFLE_AUTH_INJECT_CONF", "waffle_validate_inject_conf",
                "--exec-if-present", "--exec-prefer"):
        assert tok in init_patch, tok


def test_nacd_shared_identity():
    s = NACD.read_text()
    assert 'WAFFLE_NACD_DIR) + "/identity.json"' in s
    assert 'idObj[@"store_guid"]' in s
    assert "store_guid.size() == 12" in s
    assert "shared" in s


def test_root_and_workflow():
    r = WAFFLE_ROOT.read_text()
    assert '("lib/libannibale-authcompat.dylib", "/annibale/lib/libannibale-authcompat.dylib ' in r
    for proc in ("akd", "accountsd", "appstored", "AppStore", "installd", "identityservicesd"):
        assert proc in r
    w = WORKFLOW.read_text()
    assert "libannibale-authcompat.dylib" in w
    assert "waffle_authcompat.mm" in w and "waffle_authcompat_hooks.mm" in w
    assert "-arch arm64e" in w
    assert "codesign --force --sign - out/libannibale-authcompat.dylib" in w
    assert "! otool -L out/libannibale-authcompat.dylib | grep -q PrivateFrameworks" in w


def main():
    run_harness()
    test_authcompat_static()
    test_hooks_and_header()
    test_anisette_compat()
    test_nacd_shared_identity()
    test_root_and_workflow()
    print("waffle_authcompat host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
