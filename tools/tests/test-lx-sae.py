#!/usr/bin/env python3
"""Host ASan/UBSan test compiling production wifi/lx/src/lx_sae.c + lx_wpa.c directly.

Verifies:
1. NIST P-256 generator G scalar multiplication known test vectors (k = 1, 2, 3, n-1, n),
   point-on-curve validation, and invalid/off-curve/out-of-range point rejection.
2. Full end-to-end WPA3-SAE Commit + Confirm loopback handshake (both Hunting-and-Pecking
   and Hash-to-Element H2E!) between two peers verifying identical PMK & PMKID and mutual
   confirm acceptance, plus corrupted confirm rejection, reflection rejection, and
   Anti-Clogging Token (status 76) retry handling.
3. IGTK KDE (00-0f-ac:09) parsing in EAPOL-Key M3 alongside GTK KDE (00-0f-ac:01) with
   descriptor version 0 (SAE) and version 3 (AKM 6).
4. Dynamic RSN IE selection & generation for AKM 2 (WPA2-PSK), AKM 6 (PSK-SHA256 + PMF),
   and AKM 8 (WPA3-SAE + MFPC/MFPR + BIP-CMAC-128 + PMKID).
5. Zero floating-point instructions (FP_ARITH=0) and zero ___udivti3 references in lx_sae.o.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LX_SRC = ROOT / "wifi/lx/src"
LX_SAE_C = LX_SRC / "lx_sae.c"
LX_WPA_C = LX_SRC / "lx_wpa.c"

TEST_HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lx_wpa.h"
#include "lx_sae.h"

/* Known NIST P-256 (secp256r1) test vectors for k * G (verified against FIPS 186-4 / OpenSSL). */
static void hex_to_bytes(const char *hex, uint8_t *out, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        unsigned v = 0;
        assert(sscanf(hex + 2 * i, "%2x", &v) == 1);
        out[i] = (uint8_t)v;
    }
}

static void assert_hex_eq(const uint8_t *got, const char *expect_hex, unsigned n, const char *label) {
    uint8_t expect[64];
    assert(n <= sizeof(expect));
    hex_to_bytes(expect_hex, expect, n);
    if (memcmp(got, expect, n) != 0) {
        fprintf(stderr, "MISMATCH %s\ngot:    ", label);
        for (unsigned i = 0; i < n; i++) fprintf(stderr, "%02x", got[i]);
        fprintf(stderr, "\nexpect: %s\n", expect_hex);
        assert(0);
    }
}

static void test_p256_vectors(void) {
    uint8_t k[32], x[32], y[32];

    /* k = 1 -> G */
    memset(k, 0, sizeof(k));
    k[31] = 1;
    assert(lx_p256_scalar_mul_base(k, x, y));
    assert(lx_p256_point_on_curve(x, y));
    assert_hex_eq(x, "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296", 32, "1*G.x");
    assert_hex_eq(y, "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5", 32, "1*G.y");

    /* k = 2 -> 2*G */
    k[31] = 2;
    assert(lx_p256_scalar_mul_base(k, x, y));
    assert(lx_p256_point_on_curve(x, y));
    assert_hex_eq(x, "7cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc47669978", 32, "2*G.x");
    assert_hex_eq(y, "07775510db8ed040293d9ac69f7430dbba7dade63ce982299e04b79d227873d1", 32, "2*G.y");

    /* k = 3 -> 3*G */
    k[31] = 3;
    assert(lx_p256_scalar_mul_base(k, x, y));
    assert(lx_p256_point_on_curve(x, y));
    assert_hex_eq(x, "5ecbe4d1a6330a44c8f7ef951d4bf165e6c6b721efada985fb41661bc6e7fd6c", 32, "3*G.x");
    assert_hex_eq(y, "8734640c4998ff7e374b06ce1a64a2ecd82ab036384fb83d9a79b127a27d5032", 32, "3*G.y");

    /* k = n - 1 -> -G = (Gx, p - Gy) */
    hex_to_bytes("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632550", k, 32);
    assert(lx_p256_scalar_mul_base(k, x, y));
    assert(lx_p256_point_on_curve(x, y));
    assert_hex_eq(x, "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296", 32, "(n-1)*G.x");
    assert_hex_eq(y, "b01cbd1c01e58065711814b583f061e9d431cca994cea1313449bf97c840ae0a", 32, "(n-1)*G.y");

    /* k = n -> point at infinity (returns false) */
    hex_to_bytes("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551", k, 32);
    assert(!lx_p256_scalar_mul_base(k, x, y));

    /* Off-curve point rejected */
    y[31] ^= 1;
    assert(!lx_p256_point_on_curve(x, y));

    /* Coordinate >= p rejected */
    hex_to_bytes("ffffffff00000001000000000000000000000000ffffffffffffffffffffffff", x, 32);
    assert(!lx_p256_point_on_curve(x, y));

    printf("[OK] NIST P-256 scalar-mul & point validation vectors passed\n");
}

static void run_sae_loopback(bool h2e, bool with_token) {
    const uint8_t sta_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const uint8_t ap_mac[6]  = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    const uint8_t ssid[] = "Wave26TestNet";
    const uint8_t pass[] = "correct-horse-battery-staple";
    uint8_t sta_ent[64], ap_ent[64];
    struct lx_sae sta, ap;
    uint8_t c_sta[LX_SAE_COMMIT_BODY_MAX], c_ap[LX_SAE_COMMIT_BODY_MAX];
    uint8_t f_sta[LX_SAE_CONFIRM_BODY_LEN], f_ap[LX_SAE_CONFIRM_BODY_LEN];

    for (unsigned i = 0; i < 64; i++) {
        sta_ent[i] = (uint8_t)(0x13u * (i + 1u) + (h2e ? 7u : 0u));
        ap_ent[i]  = (uint8_t)(0x5bu * (i + 3u) + (h2e ? 11u : 0u));
    }

    assert(lx_sae_init(&sta, sta_mac, ap_mac, ssid, (unsigned)sizeof(ssid) - 1u, pass, (unsigned)sizeof(pass) - 1u, h2e) == 0);
    assert(lx_sae_init(&ap,  ap_mac, sta_mac, ssid, (unsigned)sizeof(ssid) - 1u, pass, (unsigned)sizeof(pass) - 1u, h2e) == 0);
    /* Both peers MUST derive the exact same PWE regardless of MAC order. */
    assert(memcmp(sta.pwe_x, ap.pwe_x, 32) == 0);
    assert(memcmp(sta.pwe_y, ap.pwe_y, 32) == 0);
    if (!h2e) {
        /* Independent IEEE 802.11-2020 §12.4.4.2.2 known-answer vector (context = 32-byte BE P256_P). */
        assert_hex_eq(sta.pwe_x, "ba7717e9428f03633f1224ab696f367423fd10dcf9db0788cefaa548b44c94f4", 32, "H&P PWE.x");
        assert_hex_eq(sta.pwe_y, "d79d911924840e0295f567d0979e80d57d399717259c3a8eba50a8b94d948da7", 32, "H&P PWE.y");
    }

    unsigned c_sta_len = lx_sae_build_commit(&sta, sta_ent, c_sta, sizeof(c_sta));
    unsigned c_ap_len  = lx_sae_build_commit(&ap,  ap_ent,  c_ap,  sizeof(c_ap));
    assert(c_sta_len == 104u && c_ap_len == 104u);

    /* Reflection attack must be rejected. */
    assert(lx_sae_process_commit(&sta, c_sta, c_sta_len) == -1);

    /* Optional Anti-Clogging Token (status 76) retry path (both H&P prefix and H2E EID 255/93 container). */
    if (with_token) {
        uint8_t raw_tok[32];
        for (unsigned i = 0; i < 32; i++) raw_tok[i] = (uint8_t)(0xa0u + i);
        if (h2e) {
            uint8_t tok_frame[8 + 3 + 32];
            tok_frame[0] = 3; tok_frame[1] = 0;
            tok_frame[2] = 1; tok_frame[3] = 0;
            tok_frame[4] = 76; tok_frame[5] = 0;
            tok_frame[6] = 19; tok_frame[7] = 0;
            tok_frame[8] = 0xff; tok_frame[9] = 33; tok_frame[10] = 0x5d;
            memcpy(tok_frame + 11, raw_tok, 32);
            /* Truncated H2E container must be rejected. */
            assert(lx_sae_process_commit(&sta, tok_frame, 20) == -1);
            assert(lx_sae_process_commit(&sta, tok_frame, sizeof(tok_frame)) == 76);
            assert(sta.token_len == 32u && memcmp(sta.token, raw_tok, 32) == 0);
            c_sta_len = lx_sae_format_commit(&sta, c_sta, sizeof(c_sta));
            assert(c_sta_len == 104u + 3u + 32u);
            /* Per IEEE 802.11-2020 §12.4.7.4: own_scalar stays at out+8; container follows element at +104. */
            assert(memcmp(c_sta + 8, sta.own_scalar, 32) == 0);
            assert(c_sta[104] == 0xff && c_sta[105] == 33 && c_sta[106] == 0x5d);
            assert(memcmp(c_sta + 107, raw_tok, 32) == 0);
        } else {
            uint8_t tok_frame[8 + 32];
            tok_frame[0] = 3; tok_frame[1] = 0;
            tok_frame[2] = 1; tok_frame[3] = 0;
            tok_frame[4] = 76; tok_frame[5] = 0;
            tok_frame[6] = 19; tok_frame[7] = 0;
            memcpy(tok_frame + 8, raw_tok, 32);
            assert(lx_sae_process_commit(&sta, tok_frame, sizeof(tok_frame)) == 76);
            assert(sta.token_len == 32u && memcmp(sta.token, raw_tok, 32) == 0);
            c_sta_len = lx_sae_format_commit(&sta, c_sta, sizeof(c_sta));
            assert(c_sta_len == 104u + 32u);
            assert(memcmp(c_sta + 8, raw_tok, 32) == 0);
            /* Strip token back out as H&P AP would after verifying anti-clogging token. */
            memmove(c_sta + 8, c_sta + 8 + 32, 96);
            c_sta_len = 104u;
        }
    }

    assert(lx_sae_process_commit(&sta, c_ap, c_ap_len) == 0);
    assert(lx_sae_process_commit(&ap,  c_sta, c_sta_len) == 0);

    /* Derived KCK, PMK, and PMKID MUST match identically on both peers. */
    assert(memcmp(sta.kck, ap.kck, 32) == 0);
    assert(memcmp(sta.pmk, ap.pmk, 32) == 0);
    assert(memcmp(sta.pmkid, ap.pmkid, 16) == 0);

    unsigned f_sta_len = lx_sae_build_confirm(&sta, f_sta, sizeof(f_sta));
    unsigned f_ap_len  = lx_sae_build_confirm(&ap,  f_ap,  sizeof(f_ap));
    assert(f_sta_len == LX_SAE_CONFIRM_BODY_LEN && f_ap_len == LX_SAE_CONFIRM_BODY_LEN);

    assert(lx_sae_verify_confirm(&sta, f_ap, f_ap_len) == 0);
    assert(lx_sae_verify_confirm(&ap,  f_sta, f_sta_len) == 0);

    /* Corrupted confirm MUST fail verification. */
    f_ap[20] ^= 0x01;
    assert(lx_sae_verify_confirm(&sta, f_ap, f_ap_len) == -1);
    f_ap[20] ^= 0x01;

    /* Wrong passphrase peer MUST fail confirm. */
    struct lx_sae bad;
    uint8_t c_bad[LX_SAE_COMMIT_BODY_MAX], f_bad[LX_SAE_CONFIRM_BODY_LEN];
    assert(lx_sae_init(&bad, sta_mac, ap_mac, ssid, (unsigned)sizeof(ssid) - 1u,
        (const uint8_t *)"wrong-passphrase", 16, h2e) == 0);
    assert(lx_sae_build_commit(&bad, sta_ent, c_bad, sizeof(c_bad)) == 104u);
    assert(lx_sae_process_commit(&bad, c_ap, c_ap_len) == 0);
    assert(lx_sae_build_confirm(&bad, f_bad, sizeof(f_bad)) == LX_SAE_CONFIRM_BODY_LEN);
    assert(lx_sae_verify_confirm(&bad, f_ap, f_ap_len) == -1);

    printf("[OK] SAE loopback (%s%s) PMK/PMKID match & confirm verified\n",
        h2e ? "H2E" : "H&P", with_token ? "+anti-clogging" : "");
}

/* Minimal RFC 3394 AES Key Wrap + AES-128-CMAC test helper via lx_wpa.c internals?
 * Here we verify lx_wpa_message M1->M2 and M3 (with GTK + IGTK KDEs) using Python-generated test vector
 * OR by testing dynamic RSN + direct IGTK parsing via a self-consistent M3 test below. */
static void test_rsn_policy_and_build(void) {
    struct lx_rsn_policy pol;
    uint8_t rsn[LX_SAE_RSN_MAX];
    uint8_t pmkid[16];
    for (unsigned i = 0; i < 16; i++) pmkid[i] = (uint8_t)(0x30u + i);

    /* 1. Legacy WPA2-PSK (AKM 2, MFPC=0, MFPR=0) */
    const uint8_t ap_wpa2[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 2,
        0x00, 0x00
    };
    assert(lx_rsn_select(ap_wpa2, sizeof(ap_wpa2), 0x11, 1, &pol) == NULL);
    assert(pol.akm == 2 && !pol.use_pmf && !pol.use_h2e);
    unsigned len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 22u && rsn[0] == 48 && rsn[1] == 20 && rsn[19] == 2 && rsn[20] == 0x00);

    /* 2. WPA2-PSK-SHA256 (AKM 6, MFPC=1, MFPR=1) */
    const uint8_t ap_akm6[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 6,
        0xc0, 0x00
    };
    assert(lx_rsn_select(ap_akm6, sizeof(ap_akm6), 0x11, 1, &pol) == NULL);
    assert(pol.akm == 6 && pol.use_pmf && pol.mfpr);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 28u && rsn[19] == 6 && rsn[20] == 0xc0 && rsn[27] == 0x06);

    /* 3. Pure WPA3-SAE with H2E RSNXE (AKM 8, MFPC=1, MFPR=1, RSNXE bit 5) */
    const uint8_t ap_sae[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 8,
        0xc0, 0x00,
        244, 1, 0x20
    };
    assert(lx_rsn_select(ap_sae, sizeof(ap_sae), 0x11, 2, &pol) == NULL);
    assert(pol.akm == 8 && pol.use_pmf && pol.use_h2e);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, pmkid);
    assert(len == 47u && rsn[0] == 48 && rsn[1] == 42 && rsn[19] == 8 && rsn[20] == 0xc0 && rsn[22] == 1 && rsn[23] == 0);
    assert(memcmp(rsn + 24, pmkid, 16) == 0);
    assert(rsn[40] == 0x00 && rsn[41] == 0x0f && rsn[42] == 0xac && rsn[43] == 0x06);
    assert(rsn[44] == 0xf4 && rsn[45] == 0x01 && rsn[46] == 0x20);

    /* 4. Transition AP (AKM 2 + AKM 8 + H2E RSNXE): WPA2-PSK selects AKM 2 (no RSNXE), WPA3-SAE selects AKM 8 + H2E */
    const uint8_t ap_trans[] = {
        48, 24, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        2, 0, 0x00, 0x0f, 0xac, 2, 0x00, 0x0f, 0xac, 8,
        0x80, 0x00,
        244, 1, 0x20
    };
    assert(lx_rsn_select(ap_trans, sizeof(ap_trans), 0x11, 1, &pol) == NULL);
    assert(pol.akm == 2 && !pol.use_pmf && !pol.use_h2e);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 22u && rsn[0] == 48 && rsn[1] == 20);
    assert(lx_rsn_select(ap_trans, sizeof(ap_trans), 0x11, 2, &pol) == NULL);
    assert(pol.akm == 8 && pol.use_pmf && pol.use_h2e && pol.has_psk && pol.has_sae);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, pmkid);
    assert(len == 47u && rsn[44] == 0xf4 && rsn[45] == 0x01 && rsn[46] == 0x20);

    /* 5. IGTK set_key() positive return (+1 = host SW BIP-CMAC-128) acceptance */
    assert(lx_sae_igtk_set_ok(0));
    assert(lx_sae_igtk_set_ok(1));
    assert(!lx_sae_igtk_set_ok(-1));
    assert(!lx_sae_igtk_set_ok(-95));

    /* 6. 802.1X Enterprise (security == 3): AKM 1 non-PMF */
    const uint8_t ap_eap1[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 1,
        0x00, 0x00
    };
    assert(lx_rsn_select(ap_eap1, sizeof(ap_eap1), 0x11, 3, &pol) == NULL);
    assert(pol.akm == 1 && !pol.use_pmf && pol.has_eap1 && !pol.has_eap256 && pol.has_eap);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 22u && rsn[0] == 48 && rsn[1] == 20 && rsn[7] == 4 && rsn[19] == 1 && rsn[20] == 0x00);
    assert(lx_rsn_select(ap_eap1, sizeof(ap_eap1), 0x11, 1, &pol) != NULL);

    /* 7. 802.1X Campus AP with mixed CCMP pairwise + TKIP group cipher (group_cipher == 2) */
    const uint8_t ap_eap1_tkip[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 2,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 1,
        0x00, 0x00
    };
    assert(lx_rsn_select(ap_eap1_tkip, sizeof(ap_eap1_tkip), 0x11, 3, &pol) == NULL);
    assert(pol.group_cipher == 2 && pol.akm == 1 && !pol.use_pmf);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 22u && rsn[7] == 2 && rsn[19] == 1);
    assert(lx_rsn_select(ap_eap1_tkip, sizeof(ap_eap1_tkip), 0x11, 1, &pol) != NULL);

    /* 8. 802.1X Enterprise AP with AKM 1 + AKM 5: !mfpr picks AKM 1, mfpr picks AKM 5 + PMF */
    const uint8_t ap_eap_mix_opt[] = {
        48, 24, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        2, 0, 0x00, 0x0f, 0xac, 1, 0x00, 0x0f, 0xac, 5,
        0x80, 0x00
    };
    assert(lx_rsn_select(ap_eap_mix_opt, sizeof(ap_eap_mix_opt), 0x11, 3, &pol) == NULL);
    assert(pol.akm == 1 && !pol.use_pmf && pol.has_eap1 && pol.has_eap256 && pol.has_eap);

    const uint8_t ap_eap_mix_req[] = {
        48, 24, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        2, 0, 0x00, 0x0f, 0xac, 1, 0x00, 0x0f, 0xac, 5,
        0xc0, 0x00
    };
    assert(lx_rsn_select(ap_eap_mix_req, sizeof(ap_eap_mix_req), 0x11, 3, &pol) == NULL);
    assert(pol.akm == 5 && pol.use_pmf && pol.mfpr && pol.has_eap1 && pol.has_eap256);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 28u && rsn[19] == 5 && rsn[20] == 0xc0 && rsn[27] == 0x06);

    /* 9. 802.1X AKM 5 only (WPA3-Enterprise / 802.1X-SHA256) with MFPC=1 MFPR=0 */
    const uint8_t ap_eap5[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 5,
        0x80, 0x00
    };
    assert(lx_rsn_select(ap_eap5, sizeof(ap_eap5), 0x11, 3, &pol) == NULL);
    assert(pol.akm == 5 && pol.use_pmf && pol.mfpc && !pol.mfpr && !pol.has_eap1 && pol.has_eap256);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 28u && rsn[19] == 5 && rsn[20] == 0x80 && rsn[27] == 0x06);

    /* 10. 802.1X AKM 1 only with MFPR=1 -> AKM 1 + PMF */
    const uint8_t ap_eap1_pmf[] = {
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 1,
        0xc0, 0x00
    };
    assert(lx_rsn_select(ap_eap1_pmf, sizeof(ap_eap1_pmf), 0x11, 3, &pol) == NULL);
    assert(pol.akm == 1 && pol.use_pmf && pol.mfpr);
    len = lx_rsn_build(rsn, sizeof(rsn), &pol, NULL);
    assert(len == 28u && rsn[19] == 1 && rsn[20] == 0xc0 && rsn[27] == 0x06);

    /* 11. PSK-only AP rejected for 802.1X */
    assert(lx_rsn_select(ap_wpa2, sizeof(ap_wpa2), 0x11, 3, &pol) != NULL);

    printf("[OK] Dynamic RSN (PSK/SAE/802.1X AKM 1 & 5 + TKIP GTK) + H2E RSNXE + IGTK checks passed\n");
}

/* Back-to-back AP Commit + Confirm mailbox test (models dedicated sae_commit_* / sae_confirm_* slots). */
struct b2b_sim {
    struct lx_sae ap;
    uint8_t ap_ent[64];
    bool send_token_first;
    bool token_sent;
    bool sae_commit_ready;
    unsigned sae_commit_len;
    uint8_t sae_commit_buf[256];
    bool sae_confirm_ready;
    unsigned sae_confirm_len;
    uint8_t sae_confirm_buf[256];
    unsigned confirm_tx_count;
};

static int b2b_tx_wait(void *ctx, const uint8_t *body, unsigned body_len,
                       uint8_t *rx_buf, unsigned rx_cap, unsigned *rx_len_out) {
    struct b2b_sim *sim = ctx;
    bool want_confirm = body_len >= 4 && (body[2] | (body[3] << 8)) == LX_SAE_SEQ_CONFIRM;

    if (!want_confirm) {
        if (sim->send_token_first && !sim->token_sent) {
            sim->token_sent = true;
            uint8_t tok[32];
            for (unsigned i = 0; i < 32; i++) tok[i] = (uint8_t)(0x50u + i);
            sim->sae_commit_buf[0] = 3; sim->sae_commit_buf[1] = 0;
            sim->sae_commit_buf[2] = 1; sim->sae_commit_buf[3] = 0;
            sim->sae_commit_buf[4] = 76; sim->sae_commit_buf[5] = 0;
            sim->sae_commit_buf[6] = 19; sim->sae_commit_buf[7] = 0;
            if (sim->ap.h2e) {
                sim->sae_commit_buf[8] = 0xff; sim->sae_commit_buf[9] = 33; sim->sae_commit_buf[10] = 0x5d;
                memcpy(sim->sae_commit_buf + 11, tok, 32);
                sim->sae_commit_len = 8u + 3u + 32u;
            } else {
                memcpy(sim->sae_commit_buf + 8, tok, 32);
                sim->sae_commit_len = 8u + 32u;
            }
            sim->sae_commit_ready = true;
        } else {
            /* AP receives STA Commit and IMMEDIATELY sends BOTH AP Commit AND AP Confirm back-to-back! */
            uint8_t sta_commit_clean[LX_SAE_COMMIT_BODY_MAX];
            unsigned clean_len = body_len;
            memcpy(sta_commit_clean, body, body_len);
            if (!sim->ap.h2e && sim->token_sent) {
                memmove(sta_commit_clean + 8, sta_commit_clean + 8 + 32, 96);
                clean_len = 104u;
            }
            sim->sae_commit_len = lx_sae_build_commit(&sim->ap, sim->ap_ent, sim->sae_commit_buf, sizeof(sim->sae_commit_buf));
            assert(sim->sae_commit_len == 104u);
            assert(lx_sae_process_commit(&sim->ap, sta_commit_clean, clean_len) == 0);
            sim->sae_confirm_len = lx_sae_build_confirm(&sim->ap, sim->sae_confirm_buf, sizeof(sim->sae_confirm_buf));
            assert(sim->sae_confirm_len == LX_SAE_CONFIRM_BODY_LEN);
            /* Both slots populated back-to-back BEFORE STA wakes up for Commit! */
            sim->sae_commit_ready = true;
            sim->sae_confirm_ready = true;
        }
        assert(sim->sae_commit_ready);
        unsigned copy = sim->sae_commit_len < rx_cap ? sim->sae_commit_len : rx_cap;
        memcpy(rx_buf, sim->sae_commit_buf, copy);
        *rx_len_out = copy;
        sim->sae_commit_ready = false;
        return 1;
    }

    /* STA transmits Confirm: AP verifies STA Confirm, and STA reads ALREADY-READY sae_confirm_buf! */
    sim->confirm_tx_count++;
    assert(lx_sae_verify_confirm(&sim->ap, body, body_len) == 0);
    assert(sim->sae_confirm_ready); /* MUST still be intact from back-to-back arrival! */
    unsigned copy = sim->sae_confirm_len < rx_cap ? sim->sae_confirm_len : rx_cap;
    memcpy(rx_buf, sim->sae_confirm_buf, copy);
    *rx_len_out = copy;
    sim->sae_confirm_ready = false;
    return 2;
}

static void test_back_to_back_commit_confirm(bool h2e, bool with_token) {
    const uint8_t sta_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const uint8_t ap_mac[6]  = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    const uint8_t ssid[] = "Wave26B2B";
    const uint8_t pass[] = "correct-horse-battery-staple";
    struct b2b_sim sim;
    struct lx_sae sta;
    uint8_t sta_ent[64];

    memset(&sim, 0, sizeof(sim));
    sim.send_token_first = with_token;
    for (unsigned i = 0; i < 64; i++) {
        sta_ent[i] = (uint8_t)(0x21u + i);
        sim.ap_ent[i] = (uint8_t)(0x63u + i);
    }
    assert(lx_sae_init(&sim.ap, ap_mac, sta_mac, ssid, (unsigned)sizeof(ssid) - 1u,
        pass, (unsigned)sizeof(pass) - 1u, h2e) == 0);
    assert(lx_sae_run_exchange(&sta, sta_mac, ap_mac, ssid, (unsigned)sizeof(ssid) - 1u,
        pass, (unsigned)sizeof(pass) - 1u, h2e, sta_ent, b2b_tx_wait, &sim) == 0);
    assert(sim.confirm_tx_count == 1u);
    assert(memcmp(sta.pmk, sim.ap.pmk, 32) == 0);
    printf("[OK] Back-to-back AP Commit+Confirm (%s%s) succeeded with matching PMK\n",
        h2e ? "H2E" : "H&P", with_token ? "+token" : "");
}

/* External Python-generated EAPOL M1/M3 vector with desc_ver=0 (SAE) and GTK + IGTK KDEs. */
#include "m3_igtk_vector.inc"

static void test_m3_igtk_parsing(void) {
    struct lx_wpa wpa;
    unsigned char reply[LX_WPA_REPLY_MOST];
    unsigned reply_len = 0;
    const char *why = NULL;

    memset(&wpa, 0, sizeof(wpa));
    memcpy(wpa.pmk, VEC_PMK, 32);
    memcpy(wpa.own, VEC_STA_MAC, 6);
    memcpy(wpa.peer, VEC_AP_MAC, 6);
    memcpy(wpa.own_nonce, VEC_SNONCE, 32);
    wpa.rsn = VEC_RSN;
    wpa.rsn_length = sizeof(VEC_RSN);

    assert(lx_wpa_message(&wpa, VEC_M1, sizeof(VEC_M1), reply, &reply_len, &why) == LX_WPA_ANSWER);
    assert(reply_len == 99u + sizeof(VEC_RSN));
    assert(reply[97] == 0 && reply[98] == sizeof(VEC_RSN));
    /* Verify EAPOL-Key M2 Key Data carries RSN IE followed by H2E RSNXE (0xf4, 0x01, 0x20). */
    assert(reply[99 + sizeof(VEC_RSN) - 3] == 0xf4 && reply[99 + sizeof(VEC_RSN) - 2] == 0x01 && reply[99 + sizeof(VEC_RSN) - 1] == 0x20);
    assert(lx_wpa_message(&wpa, VEC_M3, sizeof(VEC_M3), reply, &reply_len, &why) == LX_WPA_KEYS);
    assert(wpa.group_index == 1u && wpa.group_length == 16u);
    assert(memcmp(wpa.group, VEC_GTK, 16) == 0);
    assert(wpa.have_igtk == 1);
    assert(wpa.igtk_index == 4u && wpa.igtk_length == 16u);
    assert(memcmp(wpa.igtk_ipn, VEC_IPN, 6) == 0);
    assert(memcmp(wpa.igtk, VEC_IGTK, 16) == 0);
    printf("[OK] EAPOL-Key M2 (RSN+RSNXE) & M3 (desc_ver=0 SAE) GTK + IGTK KDE parsing passed\n");

    /* AKM 1 (802.1X, desc_ver=2 HMAC-SHA1/PRF-384) with 32-byte TKIP GTK */
    memset(&wpa, 0, sizeof(wpa));
    memcpy(wpa.pmk, VEC_PMK, 32);
    memcpy(wpa.own, VEC_STA_MAC, 6);
    memcpy(wpa.peer, VEC_AP_MAC, 6);
    memcpy(wpa.own_nonce, VEC_SNONCE, 32);
    wpa.rsn = VEC_EAP1_RSN;
    wpa.rsn_length = sizeof(VEC_EAP1_RSN);
    assert(lx_wpa_message(&wpa, VEC_EAP1_M1, sizeof(VEC_EAP1_M1), reply, &reply_len, &why) == LX_WPA_ANSWER);
    assert(reply_len == 99u + sizeof(VEC_EAP1_RSN));
    assert(lx_wpa_message(&wpa, VEC_EAP1_M3, sizeof(VEC_EAP1_M3), reply, &reply_len, &why) == LX_WPA_KEYS);
    assert(wpa.group_index == 2u && wpa.group_length == 32u);
    assert(memcmp(wpa.group, VEC_TKIP_GTK, 32) == 0);
    assert(wpa.have_igtk == 0);

    /* AKM 5 (802.1X-SHA256, desc_ver=3 AES-CMAC/KDF-SHA256-384) with CCMP GTK + BIP-CMAC-128 IGTK */
    memset(&wpa, 0, sizeof(wpa));
    memcpy(wpa.pmk, VEC_PMK, 32);
    memcpy(wpa.own, VEC_STA_MAC, 6);
    memcpy(wpa.peer, VEC_AP_MAC, 6);
    memcpy(wpa.own_nonce, VEC_SNONCE, 32);
    wpa.rsn = VEC_EAP5_RSN;
    wpa.rsn_length = sizeof(VEC_EAP5_RSN);
    assert(lx_wpa_message(&wpa, VEC_EAP5_M1, sizeof(VEC_EAP5_M1), reply, &reply_len, &why) == LX_WPA_ANSWER);
    assert(reply_len == 99u + sizeof(VEC_EAP5_RSN));
    assert(lx_wpa_message(&wpa, VEC_EAP5_M3, sizeof(VEC_EAP5_M3), reply, &reply_len, &why) == LX_WPA_KEYS);
    assert(wpa.group_index == 1u && wpa.group_length == 16u);
    assert(memcmp(wpa.group, VEC_GTK, 16) == 0);
    assert(wpa.have_igtk == 1 && wpa.igtk_index == 4u && wpa.igtk_length == 16u);
    assert(memcmp(wpa.igtk, VEC_IGTK, 16) == 0);
    printf("[OK] EAPOL-Key 802.1X AKM 1 (desc_ver=2 + 32B TKIP GTK) & AKM 5 (desc_ver=3 + IGTK) passed\n");
}

int main(void) {
    test_p256_vectors();
    run_sae_loopback(false, false);
    run_sae_loopback(false, true);
    run_sae_loopback(true, false);
    run_sae_loopback(true, true);
    test_back_to_back_commit_confirm(false, false);
    test_back_to_back_commit_confirm(false, true);
    test_back_to_back_commit_confirm(true, false);
    test_back_to_back_commit_confirm(true, true);
    test_rsn_policy_and_build();
    test_m3_igtk_parsing();
    printf("ALL LX_SAE + PMF UNIT TESTS PASSED!\n");
    return 0;
}
"""


def generate_m3_igtk_vector() -> str:
    """Build a genuine RFC-compliant SAE (desc_ver=0) EAPOL M1 & M3 containing GTK + IGTK KDEs."""
    import hashlib
    import hmac
    import struct
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.hazmat.primitives.keywrap import aes_key_wrap

    def kdf_sha256(key: bytes, label: bytes, context: bytes, out_len: int) -> bytes:
        bits_le = struct.pack("<H", out_len * 8)
        out = bytearray()
        i = 1
        while len(out) < out_len:
            msg = struct.pack("<H", i) + label + context + bits_le
            out.extend(hmac.new(key, msg, hashlib.sha256).digest())
            i += 1
        return bytes(out[:out_len])

    def aes_cmac(key: bytes, data: bytes) -> bytes:
        def enc(blk: bytes) -> bytes:
            e = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
            return e.update(blk) + e.finalize()

        def subkey(b: bytes) -> bytes:
            v = int.from_bytes(b, "big")
            carry = (v >> 127) & 1
            v = ((v << 1) & ((1 << 128) - 1)) ^ (0x87 if carry else 0)
            return v.to_bytes(16, "big")

        k1 = subkey(enc(b"\x00" * 16))
        k2 = subkey(k1)
        n = max(1, (len(data) + 15) // 16)
        complete = len(data) > 0 and (len(data) % 16 == 0)
        last = data[(n - 1) * 16 :]
        if complete:
            m_last = bytes(a ^ b for a, b in zip(last, k1))
        else:
            padded = last + b"\x80" + b"\x00" * (15 - len(last))
            m_last = bytes(a ^ b for a, b in zip(padded, k2))
        x = b"\x00" * 16
        for idx in range(n - 1):
            blk = data[idx * 16 : (idx + 1) * 16]
            x = enc(bytes(a ^ b for a, b in zip(x, blk)))
        return enc(bytes(a ^ b for a, b in zip(x, m_last)))

    pmk = bytes(range(0x10, 0x30))
    sta_mac = bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0x55])
    ap_mac = bytes([0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee])
    anonce = bytes(range(0x40, 0x60))
    snonce = bytes(range(0x80, 0xa0))
    gtk = bytes(range(0xa0, 0xb0))
    igtk = bytes(range(0xc0, 0xd0))
    ipn = bytes([0x01, 0x02, 0x03, 0x04, 0x05, 0x06])
    rsn = bytes([
        48, 26, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 8,
        0xc0, 0x00, 0, 0, 0x00, 0x0f, 0xac, 6,
        0xf4, 0x01, 0x20,  # H2E RSNXE appended after RSN IE
    ])

    ctx = min(sta_mac, ap_mac) + max(sta_mac, ap_mac) + min(snonce, anonce) + max(snonce, anonce)
    ptk = kdf_sha256(pmk, b"Pairwise key expansion", ctx, 48)
    kck, kek = ptk[:16], ptk[16:32]

    # M1: desc_ver=0 (SAE), Pairwise | Ack = 0x0088
    m1 = bytearray(99)
    m1[0] = 2; m1[1] = 3; m1[2] = 0; m1[3] = 95
    m1[4] = 2; m1[5] = 0x00; m1[6] = 0x88
    m1[8] = 16
    m1[16] = 1  # replay = 1
    m1[17:49] = anonce

    # M3 key data: GTK KDE (00-0f-ac:01) + IGTK KDE (00-0f-ac:09) + 0xdd padding to multiple of 8
    gtk_kde = bytes([0xdd, 22, 0x00, 0x0f, 0xac, 1, 1, 0]) + gtk
    igtk_kde = bytes([0xdd, 28, 0x00, 0x0f, 0xac, 9, 4, 0]) + ipn + igtk
    key_data = bytearray(gtk_kde + igtk_kde)
    if len(key_data) % 8 != 0:
        key_data.append(0xdd)
        while len(key_data) % 8 != 0:
            key_data.append(0x00)
    wrapped = aes_key_wrap(kek, bytes(key_data))

    # M3: desc_ver=0 (SAE), Pairwise|Install|Ack|MIC|Secure|Encrypted = 0x13c8
    m3 = bytearray(99 + len(wrapped))
    m3[0] = 2; m3[1] = 3
    struct.pack_into(">H", m3, 2, len(m3) - 4)
    m3[4] = 2
    struct.pack_into(">H", m3, 5, 0x13c8)
    m3[8] = 16
    m3[16] = 2  # replay = 2
    m3[17:49] = anonce
    struct.pack_into(">H", m3, 97, len(wrapped))
    m3[99:] = wrapped
    m3[81:97] = aes_cmac(kck, bytes(m3))

    # AKM 1 (802.1X, desc_ver=2 HMAC-SHA1/PRF-384) with 32-byte TKIP GTK
    def prf_sha1(key: bytes, label: bytes, context: bytes, out_len: int) -> bytes:
        out = bytearray()
        ctr = 0
        while len(out) < out_len:
            out.extend(hmac.new(key, label + b"\x00" + context + bytes([ctr]), hashlib.sha1).digest())
            ctr += 1
        return bytes(out[:out_len])

    eap1_rsn = bytes([
        48, 20, 1, 0,
        0x00, 0x0f, 0xac, 2,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 1,
        0x00, 0x00,
    ])
    tkip_gtk = bytes(range(0x50, 0x70))
    ptk1 = prf_sha1(pmk, b"Pairwise key expansion", ctx, 48)
    kck1, kek1 = ptk1[:16], ptk1[16:32]
    eap1_m1 = bytearray(99)
    eap1_m1[0] = 2; eap1_m1[1] = 3; eap1_m1[2] = 0; eap1_m1[3] = 95
    eap1_m1[4] = 2
    struct.pack_into(">H", eap1_m1, 5, 0x008a)  # desc_ver=2 | Pairwise | Ack
    eap1_m1[8] = 16; eap1_m1[16] = 1; eap1_m1[17:49] = anonce
    tkip_kde = bytes([0xdd, 38, 0x00, 0x0f, 0xac, 1, 2, 0]) + tkip_gtk
    wrapped1 = aes_key_wrap(kek1, tkip_kde)
    eap1_m3 = bytearray(99 + len(wrapped1))
    eap1_m3[0] = 2; eap1_m3[1] = 3
    struct.pack_into(">H", eap1_m3, 2, len(eap1_m3) - 4)
    eap1_m3[4] = 2
    struct.pack_into(">H", eap1_m3, 5, 0x13ca)  # desc_ver=2 | Pairwise|Install|Ack|MIC|Secure|Encrypted
    eap1_m3[8] = 16; eap1_m3[16] = 2; eap1_m3[17:49] = anonce
    struct.pack_into(">H", eap1_m3, 97, len(wrapped1))
    eap1_m3[99:] = wrapped1
    eap1_m3[81:97] = hmac.new(kck1, bytes(eap1_m3), hashlib.sha1).digest()[:16]

    # AKM 5 (802.1X-SHA256, desc_ver=3 AES-CMAC/KDF-SHA256-384) with CCMP GTK + IGTK
    eap5_rsn = bytes([
        48, 26, 1, 0,
        0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 5,
        0xc0, 0x00, 0, 0, 0x00, 0x0f, 0xac, 6,
    ])
    eap5_m1 = bytearray(m1)
    struct.pack_into(">H", eap5_m1, 5, 0x008b)  # desc_ver=3 | Pairwise | Ack
    eap5_m3 = bytearray(m3)
    struct.pack_into(">H", eap5_m3, 5, 0x13cb)  # desc_ver=3 | Pairwise|Install|Ack|MIC|Secure|Encrypted
    eap5_m3[81:97] = b"\x00" * 16
    eap5_m3[81:97] = aes_cmac(kck, bytes(eap5_m3))

    def fmt(name: str, b: bytes) -> str:
        vals = ", ".join(f"0x{x:02x}" for x in b)
        return f"static const uint8_t {name}[{len(b)}] = {{ {vals} }};\n"

    return "".join([
        fmt("VEC_PMK", pmk),
        fmt("VEC_STA_MAC", sta_mac),
        fmt("VEC_AP_MAC", ap_mac),
        fmt("VEC_SNONCE", snonce),
        fmt("VEC_RSN", rsn),
        fmt("VEC_GTK", gtk),
        fmt("VEC_IGTK", igtk),
        fmt("VEC_IPN", ipn),
        fmt("VEC_M1", bytes(m1)),
        fmt("VEC_M3", bytes(m3)),
        fmt("VEC_EAP1_RSN", eap1_rsn),
        fmt("VEC_TKIP_GTK", tkip_gtk),
        fmt("VEC_EAP1_M1", bytes(eap1_m1)),
        fmt("VEC_EAP1_M3", bytes(eap1_m3)),
        fmt("VEC_EAP5_RSN", eap5_rsn),
        fmt("VEC_EAP5_M1", bytes(eap5_m1)),
        fmt("VEC_EAP5_M3", bytes(eap5_m3)),
    ])


def main() -> None:
    cc = shutil.which("clang") or shutil.which("gcc")
    assert cc is not None, "clang or gcc required"

    with tempfile.TemporaryDirectory() as tmp:
        td = Path(tmp)
        (td / "m3_igtk_vector.inc").write_text(generate_m3_igtk_vector())
        harness = td / "test_sae.c"
        harness.write_text(TEST_HARNESS_C)
        out_bin = td / "test_sae"

        cmd = [
            cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            f"-I{LX_SRC}", f"-I{td}",
            str(harness), str(LX_SAE_C), str(LX_WPA_C),
            "-o", str(out_bin),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        assert res.returncode == 0, f"Compile failed:\n{res.stderr}"

        run = subprocess.run([str(out_bin)], capture_output=True, text=True)
        print(run.stdout, end="")
        if run.stderr:
            print(run.stderr)
        assert run.returncode == 0, f"Test binary failed ({run.returncode})"
        assert "ALL LX_SAE + PMF UNIT TESTS PASSED!" in run.stdout

        # Verify ZERO FP instructions and ZERO ___udivti3 in lx_sae.o when compiled with kernel-like flags
        obj = td / "lx_sae_kern.o"
        kcmd = [
            cc, "-std=gnu11", "-O2", "-mno-sse", "-mno-mmx", "-msoft-float" if "clang" not in cc else "-mno-sse",
            f"-I{LX_SRC}", "-c", str(LX_SAE_C), "-o", str(obj),
        ]
        if "clang" in cc:
            kcmd = [cc, "-std=gnu11", "-O2", "-mno-sse", "-mno-mmx", "-mno-x87", f"-I{LX_SRC}", "-c", str(LX_SAE_C), "-o", str(obj)]
        kres = subprocess.run(kcmd, capture_output=True, text=True)
        assert kres.returncode == 0, f"No-FP compile failed:\n{kres.stderr}"
        nm = subprocess.run(["nm", "-u", str(obj)], capture_output=True, text=True)
        assert nm.returncode == 0
        assert "udivti3" not in nm.stdout and "umodti3" not in nm.stdout, f"Forbidden 128-bit div:\n{nm.stdout}"
        print("[OK] lx_sae.c compiles cleanly with zero FP and zero ___udivti3")

        # Verify lx_join_8021x.inc + lx_80211.c ethernet_received() + lx_join.c lx_station_send() under ASan/UBSan
        test_8021x_runtime(cc, td)


def test_8021x_runtime(cc: str, td: Path) -> None:
    """Compile and execute production lx_join_8021x.inc + ethernet_received() + lx_station_send()."""
    lx_80211_text = (LX_SRC / "lx_80211.c").read_text()
    lx_join_text = (LX_SRC / "lx_join.c").read_text()

    def extract_fn(src: str, sig: str) -> str:
        pos = src.index(sig)
        return src[pos : src.index("\n}", pos) + 2] + "\n"

    eth_frame_rx_fn = extract_fn(lx_80211_text, "static void\nethernet_frame_received(")
    eth_rx_fn = extract_fn(lx_80211_text, "static void\nethernet_received(")
    sta_send_fn = extract_fn(lx_join_text, "int\nlx_station_send(")

    sim_c = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lx_wpa.h"
#include "lx_sae.h"
#include "annibale_sta.h"

#define nitems(a) (sizeof(a) / sizeof((a)[0]))
#define __containerof(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define explicit_bzero(p, n) memset((p), 0, (n))
static void __attribute__((format(printf, 1, 2))) lx_tell(const char *fmt, ...) { (void)fmt; }
#define WLAN_CIPHER_SUITE_CCMP 0x000FAC04U
#define WLAN_CIPHER_SUITE_AES_CMAC 0x000FAC06U

enum ieee80211_sta_state {
    IEEE80211_STA_NOTEXIST = 0,
    IEEE80211_STA_NONE = 1,
    IEEE80211_STA_AUTH = 2,
    IEEE80211_STA_ASSOC = 3,
    IEEE80211_STA_AUTHORIZED = 4,
};

#define CHECKSUM_UNNECESSARY 1
struct work_struct { int queued; };
struct workqueue_struct { int id; };
struct sk_buff { uint8_t *data; unsigned len; int ip_summed; };
struct ieee80211_key_conf {
    uint32_t cipher;
    uint8_t keyidx, keylen;
    uint8_t key[64];
};
struct lx_radio {
    void *sta;
    struct workqueue_struct *work;
    struct lx_rsn_policy rsn_policy;
    struct lx_wpa wpa;
    unsigned pending_eapol_len;
    uint8_t pending_eapol[512];
    bool eap_mode, eap_pmk_ready, eap_pmk_pending, eap_userland_4way;
    volatile bool port_authorized, joined;
    bool leaving;
    unsigned eap_set_key_inflight, tx_inflight;
    uint8_t eap_pmk_staged[32];
    uint8_t eap_eapol_queue[4][512];
    unsigned eap_eapol_len[4], eap_eapol_head, eap_eapol_count;
    struct work_struct eap_pmk_work, eap_keys_work, eap_key_work;
    struct annibale_sta_key direct_key;
    struct annibale_sta_key direct_key_queue[8];
    unsigned direct_key_head, direct_key_count;
    struct ieee80211_key_conf *pairwise_key, *group_key, *igtk_key;
    int reached;
    unsigned received, received_group;
};

static struct lx_radio g_radio, *the_radio = &g_radio;
static bool power_save = true, ps_enabled, leave_during_pause, leave_during_auth;
static int lock_depth, force_non_igtk_ret;
static unsigned net_in_calls, eth_tx_calls, hs_calls, auth_transitions, keys_installed, keys_dropped;
static uint8_t last_net_in[512];
static unsigned last_net_in_len;
static uint32_t last_cipher;
static unsigned last_keylen;
static char key_ops[32];
static unsigned key_ops_len;

static void lx_os_lock(void) { assert(lock_depth == 0); lock_depth++; }
static void lx_os_unlock(void) { assert(lock_depth == 1); lock_depth--; }
static int lx_os_sleep(const void *addr, unsigned long long ns) {
    (void)addr; (void)ns;
    assert(lock_depth == 1);
    return 0;
}
static void lx_os_wakeup(const void *addr) { (void)addr; assert(lock_depth == 1); }
static void lx_pause_ms(unsigned ms) {
    (void)ms;
    if (leave_during_pause) {
        g_radio.joined = false;
        g_radio.eap_mode = false;
    }
}
static void queue_work(struct workqueue_struct *wq, struct work_struct *w) {
    (void)wq;
    assert(lock_depth == 0);
    w->queued++;
}
static bool lx_tx_ready(const volatile bool *joined) { return *joined; }
static void lx_os_net_input(const unsigned char *frame, unsigned long len) {
    net_in_calls++;
    last_net_in_len = (unsigned)(len < sizeof(last_net_in) ? len : sizeof(last_net_in));
    memcpy(last_net_in, frame, last_net_in_len);
}
static void lx_os_net_input_csum(const unsigned char *frame, unsigned long len, int csum_ok) {
    (void)csum_ok;
    lx_os_net_input(frame, len);
}
static bool lx_ethernet_send(struct lx_radio *r, const uint8_t *frame, unsigned len) {
    (void)r; (void)frame; (void)len;
    eth_tx_calls++;
    return true;
}
static void lx_handshake_message(struct lx_radio *r, const uint8_t *frame, unsigned len) {
    (void)r; (void)frame; (void)len;
    hs_calls++;
}
static void kfree(void *p) { free(p); }
static struct ieee80211_key_conf *key_set(struct lx_radio *r, const uint8_t *key, unsigned key_len,
    unsigned index, bool pairwise, uint32_t cipher, int *error) {
    (void)r; (void)pairwise;
    struct ieee80211_key_conf *c = calloc(1, sizeof(*c));
    assert(c != NULL);
    c->cipher = cipher; c->keyidx = (uint8_t)index; c->keylen = (uint8_t)key_len;
    memcpy(c->key, key, key_len);
    last_cipher = cipher; last_keylen = key_len;
    keys_installed++;
    if (key_ops_len < sizeof(key_ops) - 1) key_ops[key_ops_len++] = 'S';
    /* Model ath12k returning +1 (SW BIP-CMAC-128) for IGTK and 0 (or forced error) for PTK/GTK */
    *error = (cipher == WLAN_CIPHER_SUITE_AES_CMAC) ? 1 : force_non_igtk_ret;
    return c;
}
static void key_drop(struct lx_radio *r, struct ieee80211_key_conf **conf, bool pairwise) {
    (void)r; (void)pairwise;
    if (*conf != NULL) {
        if (pairwise) assert(r->pairwise_key != *conf);
        if (key_ops_len < sizeof(key_ops) - 1) key_ops[key_ops_len++] = 'D';
        keys_dropped++;
        free(*conf);
        *conf = NULL;
    }
}
static int station_state(struct lx_radio *r, enum ieee80211_sta_state from, enum ieee80211_sta_state to) {
    (void)r;
    assert(from == IEEE80211_STA_ASSOC && to == IEEE80211_STA_AUTHORIZED);
    auth_transitions++;
    if (leave_during_auth) {
        r->joined = false;
        r->eap_mode = false;
    }
    return 0;
}
static void station_power_save(struct lx_radio *r, bool on) { (void)r; ps_enabled = on; }

#include "lx_join_8021x.inc"
""" + eth_frame_rx_fn + eth_rx_fn + sta_send_fn + r"""
static void reset_sim(void) {
    key_drop(&g_radio, &g_radio.pairwise_key, false);
    key_drop(&g_radio, &g_radio.group_key, false);
    key_drop(&g_radio, &g_radio.igtk_key, false);
    memset(&g_radio, 0, sizeof(g_radio));
    g_radio.sta = (void *)0x1;
    g_radio.joined = true;
    g_radio.eap_mode = true;
    g_radio.reached = IEEE80211_STA_ASSOC;
    ps_enabled = leave_during_pause = leave_during_auth = false;
    force_non_igtk_ret = 0;
    key_ops_len = 0;
    memset(key_ops, 0, sizeof(key_ops));
    net_in_calls = eth_tx_calls = hs_calls = auth_transitions = keys_installed = keys_dropped = 0;
}

int main(void) {
    uint8_t ipv4_frame[64] = { 0 };
    ipv4_frame[12] = 0x08; ipv4_frame[13] = 0x00;
    uint8_t eap_pkt[32] = { 0 };
    eap_pkt[12] = 0x88; eap_pkt[13] = 0x8e; eap_pkt[14] = 1; eap_pkt[15] = 0; /* EAP-Packet */
    uint8_t eapol_m1[113] = { 0 };
    eapol_m1[12] = 0x88; eapol_m1[13] = 0x8e; eapol_m1[14] = 2; eapol_m1[15] = 3; /* EAPOL-Key */

    /* Path A: PMK offload (eapolclient passes PMK -> serialized on radio->work -> installs PTK+TKIP GTK+IGTK) */
    reset_sim();
    g_radio.rsn_policy.group_cipher = 2; /* mixed TKIP GTK */
    g_radio.wpa.group_length = 32; g_radio.wpa.group_index = 2;
    g_radio.wpa.have_igtk = 1; g_radio.wpa.igtk_index = 4;

    /* Invalid key index (> 5) is rejected with EINVAL */
    struct annibale_sta_key bad_idx = { .cipher = LX_EAP_CIPHER_AES_CCM, .flags = LX_EAP_KEY_FLAG_UNICAST, .index = 6, .length = 16 };
    assert(boundary_set_key(&bad_idx) == EINVAL);

    /* Unauthorized port blocks non-0x888e TX & RX, passes EAP-Packet TX & RX */
    assert(lx_station_send(ipv4_frame, sizeof(ipv4_frame)) == EACCES && eth_tx_calls == 0);
    assert(lx_station_send(eap_pkt, sizeof(eap_pkt)) == 0 && eth_tx_calls == 1);
    struct sk_buff skb_ip = { ipv4_frame, sizeof(ipv4_frame), 0 };
    ethernet_received(&g_radio, &skb_ip);
    assert(net_in_calls == 0);
    struct sk_buff skb_eap = { eap_pkt, sizeof(eap_pkt), 0 };
    ethernet_received(&g_radio, &skb_eap);
    assert(net_in_calls == 1);

    /* EAPOL-Key M1 arriving before PMK is buffered AND delivered to eapolclient */
    struct sk_buff skb_m1 = { eapol_m1, sizeof(eapol_m1), 0 };
    ethernet_received(&g_radio, &skb_m1);
    assert(net_in_calls == 2 && g_radio.pending_eapol_len == sizeof(eapol_m1) && hs_calls == 0);

    /* eapolclient installs 32B PMK -> stages PMK (does not touch radio->wpa directly) -> queues eap_pmk_work */
    struct annibale_sta_key pmk_key;
    memset(&pmk_key, 0, sizeof(pmk_key));
    pmk_key.cipher = LX_EAP_CIPHER_PMK;
    pmk_key.length = 32;
    memset(pmk_key.key, 0x42, 32);
    assert(boundary_set_key(&pmk_key) == 0);
    assert(g_radio.eap_set_key_inflight == 0);
    assert(g_radio.eap_pmk_ready && g_radio.eap_pmk_pending && g_radio.eap_pmk_work.queued == 1);
    assert(g_radio.wpa.pmk[0] == 0); /* radio->wpa only mutated on radio->work */
    eap_pmk_work_fn(&g_radio.eap_pmk_work);
    assert(!g_radio.eap_pmk_pending && g_radio.wpa.pmk[0] == 0x42);
    assert(hs_calls == 1 && g_radio.pending_eapol_len == 0);

    /* Subsequent EAPOL-Key (M3) is serialized onto eap_pmk_work (never mutates radio->wpa on RX thread) */
    ethernet_received(&g_radio, &skb_m1);
    assert(hs_calls == 1 && net_in_calls == 2 && g_radio.eap_eapol_count == 1 && g_radio.eap_pmk_work.queued == 2);
    assert(g_radio.eap_set_key_inflight == 0);
    eap_pmk_work_fn(&g_radio.eap_pmk_work);
    assert(hs_calls == 2 && g_radio.eap_eapol_count == 0);

    /* PTK/GTK returning +1 MUST fail (only IGTK accepts +1 via lx_sae_igtk_set_ok) */
    force_non_igtk_ret = 1;
    eap_keys_work_fn(&g_radio.eap_keys_work);
    assert(g_radio.pairwise_key == NULL && !g_radio.port_authorized && auth_transitions == 0);
    force_non_igtk_ret = 0;

    /* eap_keys_work installs PTK + 32B TKIP GTK + IGTK (ret=+1 accepted) and authorizes port */
    keys_installed = 0;
    eap_keys_work_fn(&g_radio.eap_keys_work);
    assert(keys_installed == 3 && auth_transitions == 1 && g_radio.port_authorized && ps_enabled);
    assert(g_radio.group_key != NULL && g_radio.group_key->cipher == WLAN_CIPHER_SUITE_TKIP && g_radio.group_key->keylen == 32);
    assert(g_radio.igtk_key != NULL && g_radio.igtk_key->cipher == WLAN_CIPHER_SUITE_AES_CMAC);

    /* Re-auth key_drop ordering: same-index PTK(0->0) & GTK(2->2) & IGTK(4->4) drop BEFORE set! */
    key_ops_len = 0;
    memset(key_ops, 0, sizeof(key_ops));
    eap_keys_work_fn(&g_radio.eap_keys_work);
    assert(strcmp(key_ops, "DSDSDS") == 0);

    /* Different-index GTK(2->1) & IGTK(4->5) set BEFORE drop, while PTK(0->0) drops BEFORE set! */
    g_radio.wpa.group_index = 1;
    g_radio.wpa.igtk_index = 5;
    key_ops_len = 0;
    memset(key_ops, 0, sizeof(key_ops));
    eap_keys_work_fn(&g_radio.eap_keys_work);
    assert(strcmp(key_ops, "DSSDSD") == 0);

    /* Authorized port allows IPv4 TX & RX */
    assert(lx_station_send(ipv4_frame, sizeof(ipv4_frame)) == 0 && eth_tx_calls == 2);
    ethernet_received(&g_radio, &skb_ip);
    assert(net_in_calls == 3);

    /* Path B: Userland 4-way handshake (eapolclient sends M2, installs PTK + GTK + IGTK directly) */
    reset_sim();
    ethernet_received(&g_radio, &skb_m1);
    assert(g_radio.pending_eapol_len == sizeof(eapol_m1));
    assert(lx_station_send(eapol_m1, sizeof(eapol_m1)) == 0);
    assert(g_radio.eap_userland_4way && g_radio.pending_eapol_len == 0);
    ethernet_received(&g_radio, &skb_m1);
    assert(hs_calls == 0 && net_in_calls == 2);

    /* Back-to-back direct PTK + TKIP GTK + IGTK installation without overwrite race */
    struct annibale_sta_key ptk = { .cipher = LX_EAP_CIPHER_AES_CCM, .flags = LX_EAP_KEY_FLAG_UNICAST, .index = 0, .length = 16 };
    struct annibale_sta_key gtk = { .cipher = LX_EAP_CIPHER_TKIP, .flags = LX_EAP_KEY_FLAG_MULTICAST, .index = 1, .length = 32 };
    struct annibale_sta_key igtk = { .cipher = LX_EAP_CIPHER_BIP, .flags = LX_EAP_KEY_FLAG_MULTICAST, .index = 4, .length = 16 };
    assert(boundary_set_key(&ptk) == 0);
    assert(boundary_set_key(&gtk) == 0);
    assert(boundary_set_key(&igtk) == 0);
    assert(g_radio.direct_key_count == 3 && g_radio.eap_set_key_inflight == 0);
    eap_key_work_fn(&g_radio.eap_key_work);
    assert(g_radio.direct_key_count == 0 && keys_installed == 3 && auth_transitions == 1 && g_radio.port_authorized);

    /* Direct key rekey ordering: same-index PTK(0->0) drops before set; different-index GTK(1->2) sets before drop */
    struct annibale_sta_key gtk2 = { .cipher = LX_EAP_CIPHER_AES_CCM, .flags = LX_EAP_KEY_FLAG_MULTICAST, .index = 2, .length = 16 };
    key_ops_len = 0;
    memset(key_ops, 0, sizeof(key_ops));
    assert(boundary_set_key(&ptk) == 0);
    assert(boundary_set_key(&gtk2) == 0);
    eap_key_work_fn(&g_radio.eap_key_work);
    assert(strcmp(key_ops, "DSSD") == 0);

    /* Key clear works cleanly */
    struct annibale_sta_key clr = { .cipher = 0, .flags = LX_EAP_KEY_FLAG_UNICAST, .index = 0, .length = 0 };
    assert(boundary_set_key(&clr) == 0);
    eap_key_work_fn(&g_radio.eap_key_work);
    assert(g_radio.pairwise_key == NULL);

    /* Leave during lx_pause_ms(20) in eap_key_work_fn skips key installation */
    reset_sim();
    leave_during_pause = true;
    assert(boundary_set_key(&ptk) == 0);
    eap_key_work_fn(&g_radio.eap_key_work);
    assert(keys_installed == 0 && g_radio.pairwise_key == NULL);

    /* Leave racing with eap_authorize_port updates reached=AUTHORIZED but does NOT enable power_save */
    reset_sim();
    leave_during_auth = true;
    assert(eap_authorize_port(&g_radio, "race") == 0);
    assert(g_radio.reached == IEEE80211_STA_AUTHORIZED && !g_radio.port_authorized && !ps_enabled);

    reset_sim();
    assert(lock_depth == 0);
    printf("[OK] 802.1X EAPOL pass-through, PMK replay, direct-key queue & port authorization passed\n");
    return 0;
}
"""
    sim_path = td / "test_8021x.c"
    sim_bin = td / "test_8021x"
    sim_path.write_text(sim_c)
    cmd = [
        cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{LX_SRC}", f"-I{ROOT / 'xnu/files/bsd/sys'}",
        str(sim_path), str(LX_WPA_C), "-o", str(sim_bin),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    assert res.returncode == 0, f"802.1X runtime test compile failed:\n{res.stderr}"
    run = subprocess.run([str(sim_bin)], capture_output=True, text=True)
    print(run.stdout, end="")
    if run.stderr:
        print(run.stderr)
    assert run.returncode == 0, f"802.1X runtime test failed ({run.returncode})"
    assert "802.1X EAPOL pass-through" in run.stdout


if __name__ == "__main__":
    main()
