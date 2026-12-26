"""Offline test of production cellular PDP MTU updates (no packets or devices)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale/annibale_ipa.c"
MODEL = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#define IPA_DEFAULT_MTU 1500u
#define IF_MINMTU 72u
#define IFF_UP 1u
#define IFF_RUNNING 2u
#define IPA_PDP_COUNT 4u
typedef struct fixture_ifnet { uint32_t mtu, flags; unsigned sets; } *ifnet_t;
typedef int errno_t;
static struct fixture_ifnet interfaces[IPA_PDP_COUNT];
static int ipa_lock, locked;
static bool reject_mtu, update_during_set;
static bool ipa_link_up;
static char sysctl_cellular_ipv4[32], sysctl_cellular_gw[32], sysctl_cellular_dns[64];
static struct {
    uint32_t ipv4_addr, ipv4_gw, ipv4_mask, ipv4_dns1, ipv4_dns2, mtu;
} ipa_state;
static ifnet_t ipa_ifp;

"""
# The actual structure and any MTU helper inserted immediately before configure_v4
# are extracted directly from production; fixtures do not reimplement the policy.
STUBS = r"""
static struct ipa_pdp_ctx ipa_pdp[IPA_PDP_COUNT];
static void lck_mtx_lock(int *l) { assert(l == &ipa_lock && !locked); locked = 1; }
static void lck_mtx_unlock(int *l) { assert(l == &ipa_lock && locked); locked = 0; }
void annibale_ipa_set_pdp_family_up(uint8_t, uint8_t, bool, uint32_t);
static int ifnet_set_mtu(ifnet_t iface, uint32_t mtu) {
    assert(!locked && iface && mtu >= IF_MINMTU && mtu <= IPA_DEFAULT_MTU);
    if (reject_mtu) return EINVAL;
    if (update_during_set) {
        /* Model a later family update while the earlier set_mtu is unlocked. */
        assert(iface == &interfaces[0]);
        update_during_set = false;
        annibale_ipa_set_pdp_family_up(1, 6, true, 1280);
    }
    iface->mtu = mtu; iface->sets++; return 0;
}
static uint32_t ifnet_mtu(ifnet_t iface) { return iface->mtu; }
static uint16_t ifnet_flags(ifnet_t iface) { return iface->flags; }
static int ifnet_set_flags(ifnet_t iface, uint32_t flags, uint32_t mask) {
    assert(!locked && iface); iface->flags = (iface->flags & ~mask) | (flags & mask); return 0;
}
static void ipa_pdp_publish(struct ipa_pdp_ctx *ctx) {
    assert(locked);
    ctx->link_up = ctx->v4_up || ctx->v6_up;
    if (ctx == &ipa_pdp[0]) ipa_link_up = ctx->link_up;
}
static void ipa_publish_link(void) { ipa_pdp_publish(&ipa_pdp[0]); }
static struct ipa_pdp_ctx *ipa_pdp_from_mux(uint8_t mux) {
    for (unsigned i = 0; i < IPA_PDP_COUNT; i++)
        if (ipa_pdp[i].ifp && ipa_pdp[i].mux_id == mux) return &ipa_pdp[i];
    return NULL;
}
static void ipa_format_ip(uint32_t ip, char *buf, size_t cap) { snprintf(buf, cap, "%u", ip); }
static size_t strlcpy(char *dst, const char *src, size_t cap) {
    size_t n = strlen(src);
    if (cap) { size_t len = n < cap - 1 ? n : cap - 1; memcpy(dst, src, len); dst[len] = 0; }
    return n;
}
"""
CASES = r"""
static void reset(void) {
    memset(ipa_pdp, 0, sizeof ipa_pdp);
    memset(interfaces, 0, sizeof interfaces);
    memset(&ipa_state, 0, sizeof ipa_state);
    locked = ipa_link_up = reject_mtu = update_during_set = 0;
    ipa_state.mtu = IPA_DEFAULT_MTU;
    for (unsigned i = 0; i < IPA_PDP_COUNT; i++) {
        ipa_pdp[i].ifp = &interfaces[i];
        ipa_pdp[i].mux_id = (uint8_t)(i + 1);
        ipa_pdp[i].mtu = interfaces[i].mtu = IPA_DEFAULT_MTU;
    }
    ipa_ifp = ipa_pdp[0].ifp;
}
static void expect(uint8_t mux, uint32_t mtu, bool v4, bool v6) {
    struct ipa_pdp_ctx *ctx = &ipa_pdp[mux - 1];
    assert(!locked && ctx->mtu == mtu && ctx->ifp->mtu == mtu);
    assert(ctx->v4_up == v4 && ctx->v6_up == v6 && ctx->link_up == (v4 || v6));
    if (mux == 1) assert(ipa_link_up == ctx->link_up);
}
static void v4(uint8_t mux, uint32_t mtu, bool up) {
    annibale_ipa_configure_pdp(mux, up ? 1u : 0u, 0, 0, 0, 0, mtu);
}
static void v6(uint8_t mux, uint32_t mtu, bool up) {
    annibale_ipa_set_pdp_family_up(mux, 6, up, mtu);
}
int main(void) {
    for (uint8_t mux = 1; mux <= 2; mux++) {
        reset();
        v6(mux, 1400, true); expect(mux, 1400, false, true);
        v4(mux, 1500, true); expect(mux, 1400, true, true);
        v4(mux, 1500, false); expect(mux, 1400, false, true);
        v6(mux, 0, false); expect(mux, 1500, false, false);
        reset();
        v4(mux, 1380, true); expect(mux, 1380, true, false);
        v6(mux, 1500, true); expect(mux, 1380, true, true);
        v6(mux, 1280, true); expect(mux, 1280, true, true);
        v6(mux, 0, true); expect(mux, 1280, true, true);
        v6(mux, 2000, true); expect(mux, 1280, true, true);
        v6(mux, 0, false); expect(mux, 1380, true, false);
        v4(mux, 1450, true); expect(mux, 1450, true, false);
        v4(mux, 1500, false); expect(mux, 1500, false, false);
    }
    /* The legacy aggregate state used by diagnostics must stay current. */
    reset();
    v6(1, 1400, true); assert(ipa_state.mtu == 1400);
    v4(1, 1300, true); assert(ipa_state.mtu == 1300);
    v4(1, 1500, false); assert(ipa_state.mtu == 1400);
    v6(1, 0, false); assert(ipa_state.mtu == 1500);
    /* An ifnet rejection must never turn a desired value into reported actual. */
    reset(); reject_mtu = true;
    v6(1, 1400, true);
    assert(ipa_pdp[0].mtu == 1400 && ipa_state.mtu == 1500 && interfaces[0].mtu == 1500);
    reject_mtu = false; v6(1, 1400, true); expect(1, 1400, false, true);
    assert(ipa_state.mtu == 1400);
    /* A stale in-flight setter must reconcile to the latest family constraint. */
    reset(); update_during_set = true;
    v4(1, 1420, true); expect(1, 1280, true, true);
    assert(ipa_state.mtu == 1280 && !update_during_set);
    return 0;
}
"""


class CellularMTUTest(unittest.TestCase):
    def test_actual_runtime_updates(self):
        source = SRC.read_text(encoding="utf-8")
        start = source.index("struct ipa_pdp_ctx {")
        end = source.index("\n};", start) + len("\n};")
        begin = source.index("void\nannibale_ipa_configure_v4(")
        helper = source.find("/* Shared per-family MTU policy;")
        if helper >= 0:
            begin = helper
        finish = source.index("\nvoid\nannibale_ipa_init(void);", begin)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "cellular-mtu.exe"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", str(exe)],
                input=MODEL + source[start:end] + STUBS + source[begin:finish] + CASES,
                text=True, check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
