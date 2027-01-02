#!/usr/bin/env python3
"""Host tests for the OnePlus 12 waffle_nacd Absinthe/NAC signer bridge.

Covers:
  * waffle_nacd_compat.h compiled and exercised natively (loopback guard, nonce
    grammar, fixed OnePlus 12 paths)
  * static contracts tying waffle_nacd.mm -> waffle_store26.m -> waffle_root.py
    -> CI build step -> build_waffle_nacd.sh (iAuth-derived, GPL-3.0-or-later)
  * signer.conf grammar accepted by libannibale-store26's ws_nac_signer_parse_conf
  * the length-prefixed JSON frame handshake spoken by ws_nac_bridge_sign
"""
from pathlib import Path
import base64
import json
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "tools/waffle/userland/src"
NACD = SRC / "waffle_nacd.mm"
COMPAT = SRC / "waffle_nacd_compat.h"
STORE = SRC / "waffle_store26.m"
WAFFLE_ROOT = ROOT / "tools/waffle/waffle_root.py"
WORKFLOW = ROOT / ".github/workflows/waffle-input26.yml"
BUILD_SH = ROOT / "tools/waffle/build_waffle_nacd.sh"

HARNESS = r"""
#include "waffle_nacd_compat.h"
#include <cassert>
#include <cstring>
#include <string>

int main() {
  /* nonce grammar is exactly ws_nac_validate_nonce()'s set */
  assert(waffle_nac_nonce_valid("abcdefgh", 8));
  assert(waffle_nac_nonce_valid("A-Z.a_09-xy", 11));
  assert(!waffle_nac_nonce_valid("short", 5));
  assert(!waffle_nac_nonce_valid("has space", 9));
  assert(!waffle_nac_nonce_valid("slash/bad", 9));
  std::string too_long(129, 'a');
  assert(!waffle_nac_nonce_valid(too_long.c_str(), too_long.size()));

  /* loopback request guard */
  std::string ok = "POST /absinthe-sign HTTP/1.1\r\nHost: 127.0.0.1:19836\r\nContent-Length: 4\r\n\r\n";
  assert(waffle::is_local_client_request(ok));
  std::string lh = "GET /health HTTP/1.1\r\nHost: localhost:19836\r\n\r\n";
  assert(waffle::is_local_client_request(lh));
  std::string origin = "POST /absinthe-sign HTTP/1.1\r\nHost: 127.0.0.1:19836\r\nOrigin: http://evil.example\r\n\r\n";
  assert(!waffle::is_local_client_request(origin));
  std::string sfs = "GET /health HTTP/1.1\r\nHost: 127.0.0.1:19836\r\nSec-Fetch-Site: cross-site\r\n\r\n";
  assert(!waffle::is_local_client_request(sfs));
  std::string none_sfs = "GET /health HTTP/1.1\r\nHost: 127.0.0.1:19836\r\nSec-Fetch-Site: none\r\n\r\n";
  assert(waffle::is_local_client_request(none_sfs));
  std::string rebind = "GET /health HTTP/1.1\r\nHost: example.com\r\n\r\n";
  assert(!waffle::is_local_client_request(rebind));
  /* #60 strict IPv6 [::1], port validation, duplicate/missing Host rejection */
  std::string v6 = "GET /health HTTP/1.1\r\nHost: [::1]:19836\r\n\r\n";
  assert(waffle::is_local_client_request(v6));
  std::string v6np = "GET /health HTTP/1.1\r\nHost: [::1]\r\n\r\n";
  assert(waffle::is_local_client_request(v6np));
  std::string badport = "GET /health HTTP/1.1\r\nHost: 127.0.0.1:abc\r\n\r\n";
  assert(!waffle::is_local_client_request(badport));
  std::string zeroport = "GET /health HTTP/1.1\r\nHost: 127.0.0.1:0\r\n\r\n";
  assert(!waffle::is_local_client_request(zeroport));
  std::string bigport = "GET /health HTTP/1.1\r\nHost: 127.0.0.1:70000\r\n\r\n";
  assert(!waffle::is_local_client_request(bigport));
  std::string duphost = "GET /health HTTP/1.1\r\nHost: 127.0.0.1:19836\r\nHost: 127.0.0.1:19836\r\n\r\n";
  assert(!waffle::is_local_client_request(duphost));
  std::string nohost = "GET /health HTTP/1.1\r\nUser-Agent: test\r\n\r\n";
  assert(waffle::is_local_client_request(nohost));
  std::string emptyhost = "GET /health HTTP/1.1\r\nHost: \r\n\r\n";
  assert(!waffle::is_local_client_request(emptyhost));

  /* #68 ClientLimiter(16) + RAII ClientSlot */
  waffle::ClientLimiter lim;
  for (int i = 0; i < 16; ++i) assert(lim.try_acquire());
  assert(!lim.try_acquire());
  assert(lim.active() == 16);
  {
    waffle::ClientSlot slot(lim);
    assert(lim.active() == 16);
  }
  assert(lim.active() == 15);
  assert(lim.try_acquire());
  for (int i = 0; i < 16; ++i) lim.release();
  assert(lim.active() == 0);

  /* #65 open_safe_log_fp refuses symlinks */
  char td_tpl[] = "/tmp/waffle-log-test-XXXXXX";
  char *td = mkdtemp(td_tpl);
  assert(td != nullptr);
  std::string reg = std::string(td) + "/ok.log";
  std::string sym = std::string(td) + "/sym.log";
  FILE *fp = waffle::open_safe_log_fp(reg.c_str());
  assert(fp != nullptr);
  fputs("ok\n", fp);
  fclose(fp);
  assert(symlink(reg.c_str(), sym.c_str()) == 0);
  assert(waffle::open_safe_log_fp(sym.c_str()) == nullptr);
  unlink(sym.c_str());
  unlink(reg.c_str());
  rmdir(td);

  /* OnePlus 12 fixed paths (shared with waffle_anisetted / libannibale-store26) */
  assert(std::string(WAFFLE_NACD_DIR) == "/private/var/waffle_anisetted");
  assert(std::string(WAFFLE_NACD_STATE_DIR) == "/private/var/waffle_anisetted/nac");
  assert(std::string(WAFFLE_NACD_SIGNER_CONF) == "/private/var/waffle_anisetted/nac_signer.conf");
  assert(std::string(WAFFLE_NACD_LOG_PATH) == "/private/var/tmp/waffle_nacd.log");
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


def test_nacd_static():
    s = NACD.read_text()
    assert "SPDX-License-Identifier: GPL-3.0-or-later" in s
    assert "tiann/iauth" in s and "52fdb7939d72b99c5a1fb01c8a909cb271d3f33d" in s
    assert "constexpr uint16_t kDefaultPort = 19836;" in s
    assert "3ce4f8abcfadbd1728983b7f55b23098ef2ac14a3ea6f821d43e47dd79bbd145" in s
    assert "setup.icloud.com/setup/qualify/cert" in s
    assert "setup.icloud.com/setup/qualify/session" in s
    for tok in ("/absinthe-sign", "/absinthe", "/health", "/absinthe-healthz",
                "waffle::is_local_client_request(head)",
                "waffle::ClientLimiter", "waffle::ClientSlot",
                "waffle::reject_busy_client_json", "waffle::open_safe_log_fp"):
        assert tok in s, tok
    assert "handle_nac_frame" in s
    assert 'waffle_nac_sync_identity' in s and 'waffle_nac_ensure_signer_conf' in s
    assert 'WAFFLE_NACD_SIGNER_CONF' in s and 'WAFFLE_NACD_STATE_DIR' in s
    assert 'state_dir + "/identity.json"' in s
    assert 'WAFFLE_NACD_DIR) + "/adi/state.json"' in s
    # no iDroid bootstrap paths remain in the daemon
    assert 'idroid_jbpath' not in s
    assert '"/var/db/idroid-auth"' not in s
    assert '@"idroid-nacd' not in s
    assert '@"waffle-nacd' in s


def test_store26_bridge_matches():
    s = STORE.read_text()
    assert '#define WS_NAC_SIGNER_CONF_PATH          "/private/var/waffle_anisetted/nac_signer.conf"' in s
    assert '#define WS_NAC_SIGNER_CONF_FALLBACK_PATH "/private/var/waffle_nacd/nac_signer.conf"' in s
    assert '@"op": @"nac-sign"' in s
    assert '@"nonce": nonceStr' in s
    assert '@"request": @(req_id)' in s
    assert '@"body": bodyEnc' in s
    assert 'rep[@"signature"]' in s
    assert 'uint32_t reqLenNet = htonl' in s and 'ntohl(repLenNet)' in s
    # conf reader requires root-owned, not group/world writable, 1..512 B
    assert '(st_mode & (S_IWGRP | S_IWOTH))' in s
    assert 'st_uid != 0u' in s
    assert 'WS_NAC_SIGNER_CONF_MAX_BYTES     512LL' in s
    assert 'WS_NAC_SIGNER_MAX_REPLY_BYTES    65536u' in s


def test_conf_roundtrip():
    """Render the daemon's conf and accept it with store26's parser rules."""
    nonce = "0123456789abcdef0123456789abcdef"
    body = ("# OnePlus 12 (waffle) Absinthe/NAC signer for libannibale-store26\n"
            "endpoint=127.0.0.1:%u\n"
            "nonce=%s\n"
            "diag=0\n" % (19836, nonce))
    assert 0 < len(body.encode()) <= 512
    # every line of the daemon's template is a comment or key=value store26 knows
    allowed = {"endpoint", "nonce", "diag", "enabled"}
    parsed = {}
    for line in body.splitlines():
        if not line or line.startswith("#"):
            continue
        k, v = line.split("=", 1)
        assert k in allowed, k
        parsed[k] = v
    assert parsed["endpoint"] == "127.0.0.1:19836"
    assert 8 <= len(parsed["nonce"]) <= 128
    assert all(c.isalnum() or c in "._-" for c in parsed["nonce"])
    assert parsed["diag"] in ("0", "1", "on", "off", "true", "false")
    # the conf template inside the daemon matches the rendered body above
    s = NACD.read_text()
    assert '"# OnePlus 12 (waffle) Absinthe/NAC signer for libannibale-store26\\n"' in s
    assert '"endpoint=127.0.0.1:%u\\n"' in s
    assert '"nonce=%s\\n"' in s
    assert 'fchmod(fd, 0644)' in s


def test_frame_roundtrip():
    """Reproduce the store26 request frame and validate the daemon reply shape."""
    nonce = "deadbeefcafebabe"
    body = b"<plist><dict><key>x</key><string>y</string></dict></plist>"
    req = {"op": "nac-sign", "nonce": nonce, "request": 42,
           "body": base64.b64encode(body).decode()}
    wire = json.dumps(req, separators=(",", ":")).encode()
    frame = struct.pack(">I", len(wire)) + wire
    # daemon-side decode
    ln = struct.unpack(">I", frame[:4])[0]
    assert 0 < ln <= 1500000
    got = json.loads(frame[4:4 + ln])
    assert got["op"] == "nac-sign" and got["nonce"] == nonce
    assert struct.unpack(">Q", struct.pack(">Q", got["request"]))[0] == 42
    payload = base64.b64decode(got["body"])
    assert payload == body
    sig = bytes(range(64))
    rep = {"nonce": got["nonce"], "request": got["request"],
           "signature": base64.b64encode(sig).decode()}
    rw = json.dumps(rep, separators=(",", ":")).encode()
    rframe = struct.pack(">I", len(rw)) + rw
    rl = struct.unpack(">I", rframe[:4])[0]
    assert 0 < rl <= 65536
    rgot = json.loads(rframe[4:4 + rl])
    assert rgot["nonce"] == nonce and rgot["request"] == 42
    out = base64.b64decode(rgot["signature"])
    assert out == sig and len(out) <= 16384
    # constant names present in the daemon enforce the same limits
    s = NACD.read_text()
    assert "kBridgeMaxFrameBytes = 1500000u" in s
    assert "kBridgeMaxBodyBytes = 1024u * 1024u" in s
    for key in ('req[@"op"]', 'isEqualToString:@"nac-sign"', 'req[@"nonce"]',
                'req[@"request"]', 'req[@"body"]', 'rep[@"signature"]'):
        assert key in s, key


def test_root_and_workflow():
    r = WAFFLE_ROOT.read_text()
    assert '"waffle_nacd"' in r
    assert "NACD_LAUNCH_DAEMON_KEY" in r
    assert '"/annibale/bin/waffle_nacd"' in r
    assert '"--port", "19836"' in r
    assert "if 'waffle_nacd' in installed_bins:" in r
    w = WORKFLOW.read_text()
    assert "name: waffle auth daemons (nacd + fairplayd)" in w
    assert "tools/waffle/build_waffle_nacd.sh out" in w
    b = BUILD_SH.read_text()
    assert "d568885d64c89db5b9a722f0c1bef05aa92f84ca" in b
    assert "9883225cbacb7af257477d009eaa2ef1dda2abba" in b
    assert "waffle_nacd.mm" in b
    assert "libunicorn_arm64.a" in b and "libipa_nac_ios.a" in b
    assert "osdep mman" in b and "oslib memalign" in b


def main():
    run_harness()
    test_nacd_static()
    test_store26_bridge_matches()
    test_conf_roundtrip()
    test_frame_roundtrip()
    test_root_and_workflow()
    print("waffle_nacd host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
