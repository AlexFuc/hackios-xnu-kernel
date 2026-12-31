#!/usr/bin/env python3
"""Host tests for annibale_bb_waffle_ims.h (C11, C++17, ASan+UBSan):
- UIM 0x002f / 0x0032 legacy CSIM/RUIM stripping on READY USIM slots (TLV 0x10 & 0x12/0x13)
- Truthful 3GPP NR VoPS (0x59/0x5b -> 0x58/0x5a) observation and promotion with zero fabrication
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"

SOURCE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "annibale_bb_waffle_ims.h"

static uint32_t build_sdu(uint8_t *out, uint8_t type, uint16_t msg, const uint8_t *tlvs, uint32_t len) {
    out[0] = type;
    bbq_wr16(out + 1, 7u);
    bbq_wr16(out + 3, msg);
    bbq_wr16(out + 5, len);
    if (len) memcpy(out + 7, tlvs, len);
    return 7u + len;
}

static uint32_t put_tlv(uint8_t *out, uint8_t tag, const uint8_t *val, uint32_t len) {
    out[0] = tag;
    bbq_wr16(out + 1, len);
    if (len) memcpy(out + 3, val, len);
    return 3u + len;
}

static uint32_t put_app(uint8_t *out, uint8_t type, uint8_t state, uint8_t aid_byte) {
    memset(out, 0, 16u);
    out[0] = type;
    out[1] = state;
    out[6] = 2u; /* aid_len */
    out[7] = 0xa0u;
    out[8] = aid_byte;
    return 16u; /* 14 + 2 */
}

static void test_nas_vops(void) {
    uint8_t sdu[128], tlvs[96];
    struct bb_waffle_nr_vops_obs o;

    /* Case 1: 0x4d response with NR full service (2), 0x58=0, 0x59=1 -> truthful promote 0x58 to 1 */
    uint32_t w = 0;
    const uint8_t ok_res[4] = {0, 0, 0, 0};
    const uint8_t nr_full[3] = {2, 2, 1};
    const uint8_t zero = 0, one = 1;
    w += put_tlv(tlvs + w, 0x02, ok_res, 4);
    w += put_tlv(tlvs + w, 0x4a, nr_full, 3);
    w += put_tlv(tlvs + w, 0x58, &zero, 1);
    w += put_tlv(tlvs + w, 0x59, &one, 1);
    uint32_t n = build_sdu(sdu, BBQ_RESPONSE, 0x004d, tlvs, w);

    assert(bb_waffle_nas_observe_nr_vops(sdu, n, &o) == 1);
    assert(o.valid && o.nr_service == 2 && o.nr_vops_ims_raw == 0 && o.nr_vops_3gpp_raw == 1);
    assert((o.nr_tlv_mask & (1u << (0x4a - 0x48))) != 0);
    assert((o.nr_tlv_mask & (1u << (0x58 - 0x48))) != 0);
    assert((o.nr_tlv_mask & (1u << (0x59 - 0x48))) != 0);

    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 1);
    uint32_t vlen = 0;
    const uint8_t *v58 = bbq_tlv(sdu + 7, n - 7, 0x58, &vlen);
    assert(v58 && vlen == 1 && *v58 == 1);
    /* Second call is idempotent (already 1 -> returns 0) */
    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 0);

    /* Case 2: 0x4e indication with NR full (0x4c=2), 0x5a=0, 0x5b=1 -> truthful promote 0x5a to 1 */
    w = 0;
    w += put_tlv(tlvs + w, 0x4c, nr_full, 3);
    w += put_tlv(tlvs + w, 0x5a, &zero, 1);
    w += put_tlv(tlvs + w, 0x5b, &one, 1);
    n = build_sdu(sdu, BBQ_INDICATION, 0x004e, tlvs, w);
    assert(bb_waffle_nas_observe_nr_vops(sdu, n, &o) == 1);
    assert(o.nr_service == 2 && o.nr_vops_ims_raw == 0 && o.nr_vops_3gpp_raw == 1);
    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 1);
    const uint8_t *v5a = bbq_tlv(sdu + 7, n - 7, 0x5a, &vlen);
    assert(v5a && vlen == 1 && *v5a == 1);

    /* Case 3: NEVER fabricate when 0x5b=0 */
    w = 0;
    w += put_tlv(tlvs + w, 0x4c, nr_full, 3);
    w += put_tlv(tlvs + w, 0x5a, &zero, 1);
    w += put_tlv(tlvs + w, 0x5b, &zero, 1);
    n = build_sdu(sdu, BBQ_INDICATION, 0x004e, tlvs, w);
    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 0);
    v5a = bbq_tlv(sdu + 7, n - 7, 0x5a, &vlen);
    assert(v5a && *v5a == 0);

    /* Case 4: NEVER fabricate when 0x5b is absent */
    w = 0;
    w += put_tlv(tlvs + w, 0x4c, nr_full, 3);
    w += put_tlv(tlvs + w, 0x5a, &zero, 1);
    n = build_sdu(sdu, BBQ_INDICATION, 0x004e, tlvs, w);
    assert(bb_waffle_nas_observe_nr_vops(sdu, n, &o) == 1 && o.nr_vops_3gpp_raw == -1);
    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 0);

    /* Case 5: NEVER fabricate when NR service != 2 (e.g. limited service = 1) */
    const uint8_t nr_lim[3] = {1, 2, 1};
    w = 0;
    w += put_tlv(tlvs + w, 0x4c, nr_lim, 3);
    w += put_tlv(tlvs + w, 0x5a, &zero, 1);
    w += put_tlv(tlvs + w, 0x5b, &one, 1);
    n = build_sdu(sdu, BBQ_INDICATION, 0x004e, tlvs, w);
    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 0);

    /* Case 6: NEVER touch QMI error response */
    const uint8_t err_res[4] = {1, 0, 74, 0};
    w = 0;
    w += put_tlv(tlvs + w, 0x02, err_res, 4);
    w += put_tlv(tlvs + w, 0x4a, nr_full, 3);
    w += put_tlv(tlvs + w, 0x58, &zero, 1);
    w += put_tlv(tlvs + w, 0x59, &one, 1);
    n = build_sdu(sdu, BBQ_RESPONSE, 0x004d, tlvs, w);
    assert(bb_waffle_nas_observe_nr_vops(sdu, n, &o) == 0);
    assert(bb_waffle_nas_promote_nr_vops_3gpp(sdu, n) == 0);
}

static void test_uim_csim_strip(void) {
    /* Build Dual-SIM extended card status (0x13 in 0x2f response, 0x12 in 0x32 ind):
     * Slot 0 (CMCC): 1 app: USIM (type=2, state=7), gw[0]=0x0000
     * Slot 1 (CTCC): 2 apps: app0=CSIM (type=4, state=7), app1=USIM (type=2, state=7)
     *   gw[1]=0x0101 (index 1 BEFORE strip -> must remap to 0x0100 AFTER CSIM app0 stripped!)
     *   c1x[1]=0x0100 (must clear to 0xffff!)
     */
    uint8_t card[256], tlvs[320], sdu[384], out[384];
    uint32_t c = 0;
    card[c++] = 2u; /* gw_cnt */
    bbq_wr16(card + c, 0x0000u); c += 2;
    bbq_wr16(card + c, 0x0101u); c += 2;
    card[c++] = 2u; /* c1x_cnt */
    bbq_wr16(card + c, 0xffffu); c += 2;
    bbq_wr16(card + c, 0x0100u); c += 2;
    card[c++] = 2u; /* num_slots */
    /* Slot 0: card_state=1, apps=1 */
    memset(card + c, 0, 6); card[c] = 1u; card[c + 5] = 1u; c += 6;
    c += put_app(card + c, 2u, 7u, 0x11u);
    /* Slot 1: card_state=1, apps=2 (CSIM first, USIM second) */
    memset(card + c, 0, 6); card[c] = 1u; card[c + 5] = 2u; c += 6;
    c += put_app(card + c, 4u, 7u, 0x22u);
    c += put_app(card + c, 2u, 7u, 0x33u);

    uint32_t w = 0;
    const uint8_t ok_res[4] = {0, 0, 0, 0};
    w += put_tlv(tlvs + w, 0x02, ok_res, 4);
    w += put_tlv(tlvs + w, 0x13, card, c);
    uint32_t n = build_sdu(sdu, BBQ_RESPONSE, 0x002f, tlvs, w);

    int stripped = 0;
    uint32_t new_n = bb_waffle_uim_strip_csim_when_usim_ready(BBQ_SERVICE_UIM, sdu, n, out, sizeof(out), &stripped);
    assert(new_n == n - 16u && stripped == 1);
    assert(bb_wims_sdu_ok(out, new_n));

    uint32_t vlen = 0;
    const uint8_t *v13 = bbq_tlv(out + 7, new_n - 7, 0x13, &vlen);
    assert(v13 && vlen == c - 16u);
    assert(v13[0] == 2u);
    assert(bbq_rd16(v13 + 1) == 0x0000u);
    assert(bbq_rd16(v13 + 3) == 0x0100u); /* remapped from 0x0101 -> 0x0100! */
    assert(v13[5] == 2u);
    assert(bbq_rd16(v13 + 6) == 0xffffu);
    assert(bbq_rd16(v13 + 8) == 0xffffu); /* 1x cleared! */
    assert(v13[10] == 2u);                /* 2 slots */
    /* Slot 0 untouched (1 app, USIM 0x11) */
    assert(v13[11 + 5] == 1u && v13[11 + 6] == 2u && v13[11 + 6 + 8] == 0x11u);
    /* Slot 1 now has 1 app, USIM 0x33 */
    uint32_t s1_off = 11u + 6u + 16u;
    assert(v13[s1_off + 5] == 1u && v13[s1_off + 6] == 2u && v13[s1_off + 6 + 8] == 0x33u);

    /* Second pass on already-stripped SDU is a no-op */
    uint8_t out2[384];
    assert(bb_waffle_uim_strip_csim_when_usim_ready(BBQ_SERVICE_UIM, out, new_n, out2, sizeof(out2), &stripped) == 0u);
    assert(stripped == 0);

    /* Same on 0x0032 indication with TLV 0x12 */
    w = put_tlv(tlvs, 0x12, card, c);
    n = build_sdu(sdu, BBQ_INDICATION, 0x0032, tlvs, w);
    new_n = bb_waffle_uim_strip_csim_when_usim_ready(BBQ_SERVICE_UIM, sdu, n, out, sizeof(out), &stripped);
    assert(new_n == n - 16u && stripped == 1);

    /* Legacy TLV 0x10 test */
    uint8_t leg[256];
    uint32_t l = 0;
    bbq_wr16(leg + 0, 0x0000u); bbq_wr16(leg + 2, 0xffffu);
    bbq_wr16(leg + 4, 0x0101u); bbq_wr16(leg + 6, 0x0100u);
    l = 8;
    leg[l++] = 2u;
    memset(leg + l, 0, 6); leg[l] = 1u; leg[l + 5] = 1u; l += 6;
    l += put_app(leg + l, 2u, 7u, 0x11u);
    memset(leg + l, 0, 6); leg[l] = 1u; leg[l + 5] = 2u; l += 6;
    l += put_app(leg + l, 3u, 7u, 0x44u); /* RUIM type 3 */
    l += put_app(leg + l, 2u, 7u, 0x55u);
    w = put_tlv(tlvs, 0x10, leg, l);
    n = build_sdu(sdu, BBQ_INDICATION, 0x0032, tlvs, w);
    new_n = bb_waffle_uim_strip_csim_when_usim_ready(BBQ_SERVICE_UIM, sdu, n, out, sizeof(out), &stripped);
    assert(new_n == n - 16u && stripped == 1);
    const uint8_t *v10 = bbq_tlv(out + 7, new_n - 7, 0x10, &vlen);
    assert(v10 && bbq_rd16(v10 + 4) == 0x0100u && bbq_rd16(v10 + 6) == 0xffffu);

    /* Negative test: do NOT strip CSIM if USIM is NOT READY (state=2 PIN1_REQUIRED) */
    card[11u + 6u + 16u + 6u + 16u + 1u] = 2u; /* Slot 1 USIM state = 2 */
    w = put_tlv(tlvs, 0x12, card, c);
    n = build_sdu(sdu, BBQ_INDICATION, 0x0032, tlvs, w);
    assert(bb_waffle_uim_strip_csim_when_usim_ready(BBQ_SERVICE_UIM, sdu, n, out, sizeof(out), &stripped) == 0u);
    assert(stripped == 0);
}

int main(void) {
    test_nas_vops();
    test_uim_csim_strip();
    puts("Waffle IMS 3GPP NR VoPS + UIM CSIM strip tests: PASS");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    src = p / "test.c"
    src.write_text(SOURCE, encoding="utf-8")
    for cc, lang, std in (("clang", "c", "c11"), ("clang++", "c++", "c++17")):
        exe = p / f"test_{lang}"
        subprocess.run([
            cc, "-x", lang, f"-std={std}", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I", str(DEV), str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)
