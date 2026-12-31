#!/usr/bin/env python3
"""Host test of the activation answers (annibale_bb_activation.h): the 0xb00c indication's TLVs (default and bb_sim_activation=1), ChipInfo with the 64-bit serial,
and slot one's ICCID and IMSI taken from CommCenter's UIM Read Transparent exchange. The card values are made up."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"

PROGRAM = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "annibale_bb_qmux.h"
#include "annibale_bb_activation.h"

/* The value of TLV `type` in `tlvs`, checked to be `len` bytes. */
static const uint8_t *value(const uint8_t *tlvs, uint32_t n, uint32_t type, uint32_t len) {
    uint32_t got = 0;
    const uint8_t *v = bbq_tlv(tlvs, n, type, &got);
    assert(v != NULL && got == len);
    return v;
}

static uint32_t sdu(uint8_t *out, uint8_t type, uint16_t txn, uint16_t message, const uint8_t *tlvs, uint32_t len) {
    out[0] = type; bbq_wr16(out + 1, txn); bbq_wr16(out + 3, message); bbq_wr16(out + 5, len);
    memcpy(out + BBQ_SDU_HDR, tlvs, len);
    return BBQ_SDU_HDR + len;
}

int main(void) {
    uint8_t t[BBA_ACTIVATION_MAX], small[BBA_ACTIVATION_MAX - 1], m[256], ef[16], out[16];
    uint32_t n;

    /* the default: the five iPadOS 17 TLVs, no result, never the card even when known */
    n = bba_activation(t, sizeof(t), 0, NULL, NULL);
    assert(n == 20 && bbq_tlv(t, n, 0x52, &(uint32_t){0}) == NULL);
    assert(value(t, n, 0x01, 1)[0] == 0 && value(t, n, 0x50, 1)[0] == 2 && value(t, n, 0x57, 1)[0] == 1);

    /* extended, without the card: activated, provisioned, result 0, both slots accepted */
    n = bba_activation(t, sizeof(t), 1, NULL, NULL);
    assert(n == 24);
    assert(value(t, n, 0x01, 1)[0] == 0 && value(t, n, 0x4f, 1)[0] == 2 && value(t, n, 0x50, 1)[0] == 2);
    assert(value(t, n, 0x52, 1)[0] == 0 && value(t, n, 0x56, 1)[0] == 1 && value(t, n, 0x57, 1)[0] == 1);
    assert(bbq_tlv(t, n, 0x42, &(uint32_t){0}) == NULL);
    assert(bba_activation(small, sizeof(small), 1, NULL, NULL) == 0);

    /* EF_ICCID 98 10 32 54 76 98 10 32 54 f6 is 8901234567890123456 (padded with F) */
    const uint8_t ef_iccid[10] = { 0x98, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10, 0x32, 0x54, 0xf6 };
    const uint8_t iccid[10] = { 0x89, 0x01, 0x23, 0x45, 0x67, 0x89, 0x01, 0x23, 0x45, 0x6f };
    assert(bba_iccid_from_ef(ef_iccid, 10, out) && memcmp(out, iccid, 10) == 0);
    assert(!bba_iccid_from_ef(ef_iccid, 9, out));

    /* EF_IMSI 08 09 10 10 32 54 76 98 is 001012345678 9 (odd parity, digit 1 above it): 0010123456789 */
    const uint8_t ef_imsi[9] = { 0x08, 0x09, 0x10, 0x10, 0x32, 0x54, 0x76, 0x98, 0xff };
    const uint8_t imsi[8] = { 0x00, 0x10, 0x12, 0x34, 0x56, 0x78, 0x9f, 0xff };
    assert(bba_imsi_from_ef(ef_imsi, 9, out) && memcmp(out, imsi, 8) == 0);
    const uint8_t ef_short[3] = { 0x02, 0x09, 0x10 };
    assert(!bba_imsi_from_ef(ef_short, 3, out));
    const uint8_t ef_empty[2] = { 0x00, 0xff };
    assert(!bba_imsi_from_ef(ef_empty, 2, out));

    /* with the card: ICCID and IMSI after the one-byte TLVs; the IMSI never alone */
    n = bba_activation(t, sizeof(t), 0, iccid, imsi);
    assert(n == 20 && bbq_tlv(t, n, 0x42, &(uint32_t){0}) == NULL);
    n = bba_activation(t, sizeof(t), 1, iccid, imsi);
    assert(n == BBA_ACTIVATION_MAX);
    assert(memcmp(value(t, n, 0x42, 10), iccid, 10) == 0 && memcmp(value(t, n, 0x43, 8), imsi, 8) == 0);
    n = bba_activation(t, sizeof(t), 1, NULL, imsi);
    assert(n == 24 && bbq_tlv(t, n, 0x43, &(uint32_t){0}) == NULL);

    /* Waffle DSDS+NR 0xb00c indication: two-stage provisioning (0x4f/0x50/0x51 gated on known ICCID) */
    {
        uint8_t d[BBA_ACTIVATION_DSDS_MAX];
        /* Stage 1 (no SIM identity yet): base + DSDS/NR only, NO 0x4f/0x50/0x51 */
        n = bba_activation_dsds(d, sizeof(d), NULL, NULL, NULL, NULL);
        assert(n == 40);
        assert(value(d, n, 0x01, 1)[0] == 0 && value(d, n, 0x52, 1)[0] == 0);
        assert(value(d, n, 0x53, 1)[0] == 1 && value(d, n, 0x54, 1)[0] == 1);
        assert(value(d, n, 0x56, 1)[0] == 1 && value(d, n, 0x57, 1)[0] == 1);
        assert(bbq_tlv(d, n, 0x4f, &(uint32_t){0}) == NULL);
        assert(bbq_tlv(d, n, 0x50, &(uint32_t){0}) == NULL);
        assert(bbq_tlv(d, n, 0x51, &(uint32_t){0}) == NULL);
        /* Slot 1 only: 0x4f + 0x50 + 0x42 + 0x43, NO 0x51/0x46/0x47 */
        n = bba_activation_dsds(d, sizeof(d), iccid, imsi, NULL, NULL);
        assert(value(d, n, 0x4f, 1)[0] == 2 && value(d, n, 0x50, 1)[0] == 3);
        assert(bbq_tlv(d, n, 0x51, &(uint32_t){0}) == NULL && bbq_tlv(d, n, 0x46, &(uint32_t){0}) == NULL);
        assert(memcmp(value(d, n, 0x42, 10), iccid, 10) == 0 && memcmp(value(d, n, 0x43, 8), imsi, 8) == 0);
        /* Slot 2 only: 0x4f + 0x51 + 0x46 + 0x47, NO 0x50/0x42/0x43 */
        n = bba_activation_dsds(d, sizeof(d), NULL, NULL, iccid, imsi);
        assert(value(d, n, 0x4f, 1)[0] == 2 && value(d, n, 0x51, 1)[0] == 3);
        assert(bbq_tlv(d, n, 0x50, &(uint32_t){0}) == NULL && bbq_tlv(d, n, 0x42, &(uint32_t){0}) == NULL);
        assert(memcmp(value(d, n, 0x46, 10), iccid, 10) == 0 && memcmp(value(d, n, 0x47, 8), imsi, 8) == 0);
        /* Both slots: full DSDS+NR */
        n = bba_activation_dsds(d, sizeof(d), iccid, imsi, iccid, imsi);
        assert(n == BBA_ACTIVATION_DSDS_MAX);
        assert(value(d, n, 0x01, 1)[0] == 0 && value(d, n, 0x4f, 1)[0] == 2);
        assert(value(d, n, 0x50, 1)[0] == 3 && value(d, n, 0x51, 1)[0] == 3);
        assert(value(d, n, 0x52, 1)[0] == 0 && value(d, n, 0x53, 1)[0] == 1 && value(d, n, 0x54, 1)[0] == 1);
        assert(value(d, n, 0x56, 1)[0] == 1 && value(d, n, 0x57, 1)[0] == 1);
        assert(memcmp(value(d, n, 0x42, 10), iccid, 10) == 0 && memcmp(value(d, n, 0x43, 8), imsi, 8) == 0);
        assert(memcmp(value(d, n, 0x46, 10), iccid, 10) == 0 && memcmp(value(d, n, 0x47, 8), imsi, 8) == 0);
        /* Non-PII 5-digit PLMN prefix extraction from packed BCD IMSI */
        const uint8_t imsi_cmcc[8] = { 0x46, 0x00, 0x01, 0x23, 0x45, 0x67, 0x89, 0x0f };
        const uint8_t imsi_ct[8]   = { 0x46, 0x01, 0x19, 0x87, 0x65, 0x43, 0x21, 0x0f };
        const uint8_t imsi_bad[8]  = { 0x46, 0x0f, 0x19, 0x87, 0x65, 0x43, 0x21, 0x0f };
        assert(bba_imsi_plmn5(imsi_cmcc) == 46000u);
        assert(bba_imsi_plmn5(imsi_ct) == 46011u);
        assert(bba_imsi_plmn5(imsi_bad) == 0u);
    }

    /* ChipInfo: {chip id, serial} and the serial again as 64 bits */
    n = bba_chip_info(t, sizeof(t), 1, 0x001f30e1u, 0x4b393030u);
    const uint8_t chip[8] = { 0xe1, 0x30, 0x1f, 0x00, 0x30, 0x30, 0x39, 0x4b };
    const uint8_t serial64[8] = { 0x30, 0x30, 0x39, 0x4b, 0, 0, 0, 0 };
    assert(n == BBA_CHIP_INFO_MAX && memcmp(value(t, n, 0x01, 8), chip, 8) == 0 && memcmp(value(t, n, 0x10, 8), serial64, 8) == 0);
    assert(bba_chip_info(t, BBA_CHIP_INFO_MAX - 1, 1, 1, 2) == 0);
    n = bba_chip_info(t, sizeof(t), 0, 0x001f30e1u, 0x4b393030u);
    assert(n == 11 && memcmp(value(t, n, 0x01, 8), chip, 8) == 0);

    /* the request names the file; other messages and types name none */
    const uint8_t read_iccid[] = { 0x01, 0x03, 0x00, 0x00, 0x01, 0x00, 0x02, 0x05, 0x00, 0xe2, 0x2f, 0x02, 0x00, 0x3f };
    n = sdu(m, BBQ_REQUEST, 7, BBA_UIM_READ_TRANSPARENT, read_iccid, sizeof(read_iccid));
    assert(bba_uim_read_file(m, n) == BBA_EF_ICCID);
    assert(bba_uim_read_file(m, n - 1) == 0);
    m[0] = BBQ_RESPONSE;
    assert(bba_uim_read_file(m, n) == 0);
    n = sdu(m, BBQ_REQUEST, 7, 0x0021, read_iccid, sizeof(read_iccid));
    assert(bba_uim_read_file(m, n) == 0);

    /* the answer's content, only from a successful read */
    uint8_t answer[7 + 3 + 2 + 10];
    const uint8_t ok[] = { 0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
    memcpy(answer, ok, sizeof(ok));
    answer[7] = 0x11; answer[8] = 12; answer[9] = 0; answer[10] = 10; answer[11] = 0;
    memcpy(answer + 12, ef_iccid, 10);
    n = sdu(m, BBQ_RESPONSE, 7, BBA_UIM_READ_TRANSPARENT, answer, sizeof(answer));
    assert(bba_uim_read_content(m, n, ef, sizeof(ef)) == 10 && memcmp(ef, ef_iccid, 10) == 0);
    assert(bba_uim_read_content(m, n, ef, 9) == 0);
    answer[10] = 9;
    n = sdu(m, BBQ_RESPONSE, 7, BBA_UIM_READ_TRANSPARENT, answer, sizeof(answer));
    assert(bba_uim_read_content(m, n, ef, sizeof(ef)) == 0);
    answer[10] = 10; answer[3] = 1; answer[5] = 0x10;
    n = sdu(m, BBQ_RESPONSE, 7, BBA_UIM_READ_TRANSPARENT, answer, sizeof(answer));
    assert(bba_uim_read_content(m, n, ef, sizeof(ef)) == 0);

    /* Dual-SIM UIM Read Transparent session types (42c4e94): 0/1/4/6/8 -> slot 0, 2/3/5/7/9 -> slot 1 */
    {
        uint8_t slot = 99u;
        const uint8_t s0[] = { 0, 1, 4, 6, 8 };
        const uint8_t s1[] = { 2, 3, 5, 7, 9 };
        uint8_t req[sizeof(read_iccid)];
        memcpy(req, read_iccid, sizeof(req));
        for (unsigned i = 0; i < sizeof(s0); i++) {
            req[3] = s0[i];
            n = sdu(m, BBQ_REQUEST, 8, BBA_UIM_READ_TRANSPARENT, req, sizeof(req));
            slot = 99u;
            assert(bba_uim_read_file_slot(m, n, &slot) == BBA_EF_ICCID && slot == 0u);
        }
        for (unsigned i = 0; i < sizeof(s1); i++) {
            req[3] = s1[i];
            n = sdu(m, BBQ_REQUEST, 9, BBA_UIM_READ_TRANSPARENT, req, sizeof(req));
            slot = 99u;
            assert(bba_uim_read_file_slot(m, n, &slot) == BBA_EF_ICCID && slot == 1u);
        }
        req[3] = 10u;
        n = sdu(m, BBQ_REQUEST, 10, BBA_UIM_READ_TRANSPARENT, req, sizeof(req));
        assert(bba_uim_read_file_slot(m, n, &slot) == 0u);
        assert(bba_uim_read_session_type(m, n) == 10);
        /* Missing TLV 0x01 must fail closed (never default to slot 0) */
        const uint8_t no_sess[] = { 0x02, 0x05, 0x00, 0xe2, 0x2f, 0x02, 0x00, 0x3f };
        n = sdu(m, BBQ_REQUEST, 11, BBA_UIM_READ_TRANSPARENT, no_sess, sizeof(no_sess));
        assert(bba_uim_read_file_slot(m, n, &slot) == 0u);
        assert(bba_uim_read_session_type(m, n) == -1);
    }

    /* UIM STATUS_CHANGE_IND (0x0032: TLV 0x10 or 0x12, never 0x11) and GET_CARD_STATUS (0x002f: TLV 0x02==0 + 0x10/0x13) */
    {
        /* Standard TLV 0x10: 8B header + ncards=2 + 2 * 6B card entries (slot 0 present=1, slot 1 absent=0) */
        uint8_t t10[3 + 9 + 12] = { 0x10, 21, 0,  0,0,0,0,0,0,0,0, 2,
            1, 0, 0, 0, 0, 0,   /* slot 0: present, 0 apps */
            0, 0, 0, 0, 0, 0 }; /* slot 1: absent, 0 apps */
        n = sdu(m, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t10, sizeof(t10));
        assert(bba_uim_absent_slots(m, n) == 2u);
        t10[3 + 9] = 0u; /* both absent */
        n = sdu(m, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t10, sizeof(t10));
        assert(bba_uim_absent_slots(m, n) == 3u);
        t10[3 + 9] = 1u; t10[3 + 9 + 6] = 1u; /* both present */
        n = sdu(m, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t10, sizeof(t10));
        assert(bba_uim_absent_slots(m, n) == 0u);
        /* Truncated TLV fails closed to 0 */
        t10[3 + 9] = 0u;
        n = sdu(m, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t10, sizeof(t10) - 1u);
        assert(bba_uim_absent_slots(m, n) == 0u);

        /* TLV 0x11 on 0x0032 is card_status_validity, NOT extended_card_status: must be ignored */
        uint8_t t11_spoof[3 + 1 + 2 + 1 + 1 + 6 + 6 + 16] = {
            0x11, 33, 0,
            1, 0, 0,
            0,
            2,
            0, 0, 0, 0, 0, 0,
            1, 0, 0, 0, 0, 1,
            0, 0, 0, 0, 0, 0, 2, 0xaa, 0xbb, 0, 0, 0, 0, 0, 0, 0,
        };
        n = sdu(m, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t11_spoof, sizeof(t11_spoof));
        assert(bba_uim_absent_slots(m, n) == 0u);

        /* Extended TLV 0x12 on 0x0032 (coexisting with TLV 0x11 validity) */
        uint8_t t12[6 + 3 + 1 + 2 + 1 + 1 + 6 + 6 + 16] = {
            0x11, 3, 0, 2, 1, 1,
            0x12, 33, 0,
            1, 0, 0,            /* ngw=1, idx */
            0,                  /* n1x=0 */
            2,                  /* ncards=2 */
            0, 0, 0, 0, 0, 0,   /* slot 0: absent, 0 apps */
            1, 0, 0, 0, 0, 1,   /* slot 1: present, 1 app */
            0, 0, 0, 0, 0, 0, 2, 0xaa, 0xbb, 0, 0, 0, 0, 0, 0, 0, /* 14 + 2 bytes */
        };
        n = sdu(m, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t12, sizeof(t12));
        assert(bba_uim_absent_slots(m, n) == 1u);

        /* GET_CARD_STATUS (0x002f) response: requires TLV 0x02 == 0 and reads TLV 0x10 or 0x13 */
        uint8_t r2f[7 + 3 + 1 + 2 + 1 + 1 + 6 + 6] = {
            0x02, 4, 0, 0, 0, 0, 0,
            0x13, 17, 0,
            1, 0, 0,
            0,
            2,
            1, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0,
        };
        n = sdu(m, BBQ_RESPONSE, 11, BBA_UIM_GET_CARD_STATUS, r2f, sizeof(r2f));
        assert(bba_uim_absent_slots(m, n) == 2u);
        r2f[3] = 1u; /* non-zero QMI result rejected */
        n = sdu(m, BBQ_RESPONSE, 11, BBA_UIM_GET_CARD_STATUS, r2f, sizeof(r2f));
        assert(bba_uim_absent_slots(m, n) == 0u);
    }
    puts("bb activation answers: PASS");
    return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory() as tmp:
        for compiler, std, name in (("cc", "-std=c11", "test.c"), ("c++", "-std=c++17", "test.cpp")):
            src = Path(tmp) / name
            program = PROGRAM if compiler == "cc" else PROGRAM.replace("&(uint32_t){0}", "&unused")
            if compiler == "c++":
                program = program.replace("int main(void) {", "int main(void) {\n    uint32_t unused = 0;")
            src.write_text(program)
            exe = Path(tmp) / (name + ".out")
            subprocess.run([compiler, std, "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                            "-fsanitize=address,undefined", "-I", str(DEV), str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
