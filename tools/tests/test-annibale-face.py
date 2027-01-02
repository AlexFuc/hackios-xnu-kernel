#!/usr/bin/env python3
"""Host tests for the OnePlus 12 software Face ID kernel gate (annibale_face)."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HDR = ROOT / "xnu/files/bsd/sys/annibale_face.h"
SRC = ROOT / "xnu/files/bsd/dev/annibale/annibale_face.c"
P04 = ROOT / "xnu26/patches/04-bsd%conf%files.patch"
P08 = ROOT / "xnu26/patches/08-bsd%kern%bsd_init.c.patch"

HARNESS = r"""
#include "annibale_face.h"
#include <assert.h>
#include <string.h>

int main(void) {
    struct annibale_face_match_req r;
    memset(&r, 0, sizeof(r));
    /* uid policy */
    assert(annibale_face_uid_valid(501u));
    assert(annibale_face_uid_valid(ANNIBALE_FACE_ANY_UID));
    assert(!annibale_face_uid_valid(0u));
    assert(!annibale_face_uid_valid(1u));
    assert(!annibale_face_uid_valid(20000u));
    /* request sanity */
    assert(!annibale_face_req_sane(NULL));
    r.uid = 501u;
    assert(!annibale_face_req_sane(&r)); /* neither unlock nor credential */
    r.for_unlock = 1u;
    assert(annibale_face_req_sane(&r));
    r.for_credential_set = 1u;
    assert(!annibale_face_req_sane(&r)); /* ctx len 0 */
    r.acm_context_len = 16u;
    assert(annibale_face_req_sane(&r));
    r.acm_context_len = ANNIBALE_FACE_MAX_ACM_CTX + 1u;
    assert(!annibale_face_req_sane(&r));
    r.acm_context_len = 64u;
    assert(annibale_face_req_sane(&r));
    r.uid = 0u;
    assert(!annibale_face_req_sane(&r));
    /* ABI constants */
    assert(strcmp(ANNIBALE_FACE_DEVICE, "/dev/annibale-face") == 0);
    assert(strcmp(ANNIBALE_FACE_DAEMON_PATH, "/annibale/bin/waffle_faced") == 0);
    assert(strcmp(ANNIBALE_FACE_BIOMETRICKITD_PATH, "/usr/libexec/biometrickitd") == 0);
    assert(strcmp(ANNIBALE_FACE_PEARLD_PATH, "/annibale/bin/waffle_pearld") == 0);
    assert(ANNIBALE_FACE_BIO_UNLOCK_TTL == 30u);
    assert(ANNIBALE_FACE_ABI_VERSION == 1u);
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
                        "-I", str(ROOT / "xnu/files/bsd/sys"),
                        str(c), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def test_driver_static():
    s = SRC.read_text()
    for tok in (
        "annibale_platform_is_waffle()",
        "ANNIBALE_FACE_DAEMON_PATH",
        "suser(kauth_cred_get(), NULL) != 0",
        "proc_getexecutablevnode(current_proc())",
        "ANNIBALE_FACE_BIOMETRICKITD_PATH",
        "ANNIBALE_FACE_PEARLD_PATH",
        "face_trusted_paths[]",
        "vnode_lookup(face_trusted_paths[i], VNODE_LOOKUP_NOFOLLOW_ANY",
        "MiniAppleKeyStoreArmBioUnlock(ANNIBALE_FACE_BIO_UNLOCK_TTL)",
        "MiniAppleCredentialManagerGrantBiometry(req.acm_context",
        "MiniAppleKeyStoreDropBioUnlock()",
        "MiniAppleCredentialManagerClearAllBiometry()",
        "devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600,",
        '"annibale-face"',
        "case ANNIBALE_FACE_IOC_GET_STATUS:",
        "case ANNIBALE_FACE_IOC_MATCH:",
        "case ANNIBALE_FACE_IOC_DROP_UNLOCK:",
    ):
        assert tok in s, tok


def test_build_wiring():
    p04 = P04.read_text()
    assert "+bsd/dev/annibale/annibale_face.c\t\tstandard" in p04
    p08 = P08.read_text()
    assert "+#include <sys/annibale_face.h>" in p08
    assert "+		annibale_face_init();" in p08


def main():
    run_harness()
    test_driver_static()
    test_build_wiring()
    print("annibale_face host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
