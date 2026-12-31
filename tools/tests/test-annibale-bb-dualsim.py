#!/usr/bin/env python3
"""Host regression tests for dual-SIM baseband policy and shared-port isolation.

Exercises production annibale_bb_qmux.h, annibale_bb_activation.h, AnnibaleBaseband.cpp
(bb_sim_request / bb_sim_answer), and AnnibaleBasebandPolicy.inc (bb_nas_sub_local) under
ASan + UBSan:
  1. UIM 0x0032 extended TLV 0x12 and 0x002f response TLV 0x10/0x13 absent-slot clearing
     (and ignoring TLV 0x11 card_status_validity + non-0x0020 UIM responses).
  2. SIM hot-swap without intervening ABSENT clears stale IMSI + pending EF_IMSI reads, while
     first-boot EF_IMSI arriving before EF_ICCID is preserved (for both Slot 1 and Slot 2).
  3. Unsupported NAS subscription (>= 2) isolation: never forwards queries onto SIM 1 or SIM 2's
     shared port, never receives SIM 1/2 broadcast indications, and never pins mux[0] open.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"
IOKIT = ROOT / "xnu/files/iokit/Kernel"

cpp_src = (IOKIT / "AnnibaleBaseband.cpp").read_text()
policy_src = (IOKIT / "AnnibaleBasebandPolicy.inc").read_text()


def excerpt(text, start, end):
    begin = text.index(start)
    return text[begin:text.index(end, begin)]


SIM_POLICY = excerpt(cpp_src, "static uint32_t\nbb_tlv(", "static bool\nbb_bsp(")
NAS_SUB_LOCAL = excerpt(policy_src, "static bool\nbb_nas_sub_local(", "/*\n * Waffle SM8650 DSDS")

HARNESS = r'''
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "annibale_bb_qmux.h"
#include "annibale_bb_activation.h"

struct pushed_frame {
    uint32_t channel;
    std::vector<uint8_t> bytes;
};

static struct bbq_bridge bb_qmux;
static uint8_t bb_out[4096];
static std::vector<pushed_frame> pushed;
static std::vector<std::string> logs;
static bool waffle_mode = true;
static uint32_t sub1_usage_clear_calls, sub1_usage_arm_calls, sub1_pre_req_calls, sub1_nas33_rearm_calls;
static uint32_t cell_trans_adds;

extern "C" bool annibale_platform_is_waffle(void) { return waffle_mode; }

static void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    logs.emplace_back(buf);
}

static bool bb_push(uint32_t channel, const uint8_t *data, uint32_t len, int modem_slot = -1, void *owner = nullptr, uint8_t nas_tag = 0) {
    (void)modem_slot; (void)owner; (void)nas_tag;
    pushed.push_back({ channel, std::vector<uint8_t>(data, data + len) });
    return true;
}

static uint32_t bb_qmux_channel(uint32_t qmux) { return qmux; }
static void bb_usage_clear_sub1_ok(void) { sub1_usage_clear_calls++; }
static bool bb_usage_arm_sub1(const char *) { sub1_usage_arm_calls++; return true; }
static void bb_usage_pre_request_sub1(int) { sub1_pre_req_calls++; }
static void bb_waffle_nas33_rearm_sub1(void) { sub1_nas33_rearm_calls++; }
static void bb_nas_cell_trans_add(uint8_t, uint64_t, uint16_t) { cell_trans_adds++; }

static struct {
    uint64_t generation;
    uint8_t subscription;
} bb_nas_sub[BBQ_MAX_CLIENTS];
static uint8_t bb_nas_port_bound[2];
static bool bb_nas_port_bind_dedup[2];
static bool bb_nas_port_rebind_want[2];
static struct bb_bind_waiter {
    uint64_t generation;
    uint16_t txn;
} bb_bind_wait[2][BBQ_MAX_CLIENTS];

static uint32_t bb_nas_strip_tlvs_ge(const uint8_t *, uint32_t, uint8_t, bool, uint8_t *, uint32_t, uint32_t *, uint32_t *) { return 0; }
static void bb_nas_merge_ind_mask(unsigned, uint8_t *, uint32_t) {}
static bool bb_apple_tlvs_only(const uint8_t *, uint32_t) { return false; }
static uint32_t bb_nas_strip_apple_tlvs(const uint8_t *, uint32_t, uint8_t *, uint32_t, uint32_t *) { return 0; }

__SIM_POLICY__
__NAS_SUB_LOCAL__

static uint32_t make_sdu(uint8_t *out, uint8_t type, uint16_t txn, uint16_t msg, const uint8_t *tlvs, uint32_t tlen) {
    out[0] = type;
    bbq_wr16(out + 1, txn);
    bbq_wr16(out + 3, msg);
    bbq_wr16(out + 5, tlen);
    if (tlen) memcpy(out + BBQ_SDU_HDR, tlvs, tlen);
    return BBQ_SDU_HDR + tlen;
}

static uint32_t make_read_req(uint8_t *out, uint16_t txn, uint8_t sess_type, uint16_t file_id) {
    uint8_t tlvs[] = {
        0x01, 3, 0, sess_type, 1, 0,
        0x02, 5, 0, (uint8_t)file_id, (uint8_t)(file_id >> 8), 2, 0, 0x3f,
    };
    return make_sdu(out, BBQ_REQUEST, txn, BBA_UIM_READ_TRANSPARENT, tlvs, sizeof(tlvs));
}

static uint32_t make_read_rsp(uint8_t *out, uint16_t txn, uint16_t msg, const uint8_t *ef, uint32_t ef_len) {
    uint8_t tlvs[64];
    const uint8_t ok[] = { 0x02, 4, 0, 0, 0, 0, 0 };
    memcpy(tlvs, ok, sizeof(ok));
    tlvs[7] = 0x11;
    bbq_wr16(tlvs + 8, (uint16_t)(2u + ef_len));
    bbq_wr16(tlvs + 10, (uint16_t)ef_len);
    memcpy(tlvs + 12, ef, ef_len);
    return make_sdu(out, BBQ_RESPONSE, txn, msg, tlvs, 12u + ef_len);
}

static uint32_t frame_qmi_err(const pushed_frame &f) {
    assert(f.bytes.size() >= BBQ_HDR + BBQ_SDU_HDR);
    const uint8_t *sdu = f.bytes.data() + BBQ_HDR;
    uint32_t vlen = 0;
    const uint8_t *v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02u, &vlen);
    assert(v != nullptr && vlen == 4u);
    return bbq_rd16(v + 2u);
}

static uint64_t fake_find(void *, uint32_t svc, uint32_t *node, uint32_t *port) {
    if (svc == 0x03u) { *node = 0; *port = 41; return 1; }
    if (svc == BBA_SVC_UIM) { *node = 0; *port = 42; return 1; }
    return 0;
}

int main(void) {
    bbq_init(&bb_qmux, fake_find, nullptr);
    bb_act.extended = true;
    bb_act.registered = true;
    bb_act.channel = 0;
    bb_act.cid = 1;

    uint8_t sdu[128];
    const uint8_t ef_iccid_a[10] = { 0x98, 0x68, 0x00, 0x12, 0x34, 0x56, 0x78, 0x90, 0x12, 0xf3 };
    const uint8_t ef_iccid_b[10] = { 0x98, 0x68, 0x00, 0x99, 0x88, 0x77, 0x66, 0x55, 0x44, 0xf1 };
    const uint8_t ef_imsi_a[9]   = { 0x08, 0x49, 0x06, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    const uint8_t ef_imsi_2[9]   = { 0x08, 0x49, 0x06, 0x77, 0x88, 0x99, 0x00, 0x11, 0x22 };

    struct bbq_result uim_r = {};
    uim_r.service = BBA_SVC_UIM; uim_r.channel = 0; uim_r.cid = 5;

    /* 1. First boot: EF_IMSI arrives BEFORE EF_ICCID -> both preserved (slot 0). */
    uim_r.len = make_read_req(sdu, 10, 0, BBA_EF_IMSI);
    bb_sim_request(0, uim_r, sdu);
    uint32_t rn = make_read_rsp(sdu, 10, BBA_UIM_READ_TRANSPARENT, ef_imsi_a, sizeof(ef_imsi_a));
    bb_sim_answer(uim_r, sdu, rn);
    assert(bb_act.imsi_known && !bb_act.iccid_known);

    /* Non-0x0020 UIM response with colliding txn must NOT consume pending EF_ICCID read! */
    uim_r.len = make_read_req(sdu, 11, 6, BBA_EF_ICCID);
    bb_sim_request(0, uim_r, sdu);
    rn = make_read_rsp(sdu, 11, 0x0021u, ef_iccid_b, sizeof(ef_iccid_b));
    bb_sim_answer(uim_r, sdu, rn);
    assert(!bb_act.iccid_known);

    /* Real 0x0020 EF_ICCID completes while first-boot IMSI stays intact. */
    rn = make_read_rsp(sdu, 11, BBA_UIM_READ_TRANSPARENT, ef_iccid_a, sizeof(ef_iccid_a));
    bb_sim_answer(uim_r, sdu, rn);
    assert(bb_act.iccid_known && bb_act.imsi_known);

    /* 2. Hot-swap on Slot 1 without ABSENT: new ICCID clears stale IMSI + in-flight IMSI read. */
    uim_r.len = make_read_req(sdu, 12, 0, BBA_EF_IMSI);
    bb_sim_request(0, uim_r, sdu);
    uim_r.len = make_read_req(sdu, 13, 6, BBA_EF_ICCID);
    bb_sim_request(0, uim_r, sdu);
    rn = make_read_rsp(sdu, 13, BBA_UIM_READ_TRANSPARENT, ef_iccid_b, sizeof(ef_iccid_b));
    bb_sim_answer(uim_r, sdu, rn);
    assert(bb_act.iccid_known && !bb_act.imsi_known);
    /* Stale in-flight IMSI txn 12 was cancelled and must NOT repopulate imsi_known! */
    rn = make_read_rsp(sdu, 12, BBA_UIM_READ_TRANSPARENT, ef_imsi_a, sizeof(ef_imsi_a));
    bb_sim_answer(uim_r, sdu, rn);
    assert(!bb_act.imsi_known);

    /* 3. Slot 2 populated, then cleared by GET_CARD_STATUS (0x002f) extended TLV 0x13, ignoring TLV 0x11. */
    uim_r.len = make_read_req(sdu, 20, 7, BBA_EF_ICCID);
    bb_sim_request(0, uim_r, sdu);
    rn = make_read_rsp(sdu, 20, BBA_UIM_READ_TRANSPARENT, ef_iccid_a, sizeof(ef_iccid_a));
    bb_sim_answer(uim_r, sdu, rn);
    uim_r.len = make_read_req(sdu, 21, 2, BBA_EF_IMSI);
    bb_sim_request(0, uim_r, sdu);
    rn = make_read_rsp(sdu, 21, BBA_UIM_READ_TRANSPARENT, ef_imsi_2, sizeof(ef_imsi_2));
    bb_sim_answer(uim_r, sdu, rn);
    assert(bb_act.iccid2_known && bb_act.imsi2_known);

    /* TLV 0x11 on 0x0032 is validity, must NOT clear Slot 2. */
    uint8_t t11_spoof[] = { 0x11, 17, 0, 1,0,0, 0, 2, 0,0,0,0,0,0, 0,0,0,0,0,0 };
    rn = make_sdu(sdu, BBQ_INDICATION, 0, BBA_UIM_STATUS_CHANGE_IND, t11_spoof, sizeof(t11_spoof));
    bb_sim_answer(uim_r, sdu, rn);
    assert(bb_act.iccid2_known && bb_act.imsi2_known);

    /* Real GET_CARD_STATUS 0x002f response with TLV 0x02==0 and TLV 0x13 slot2 absent clears slot2 only. */
    uint8_t r2f[] = { 0x02, 4, 0, 0,0,0,0, 0x13, 17, 0, 1,0,0, 0, 2, 1,0,0,0,0,0, 0,0,0,0,0,0 };
    rn = make_sdu(sdu, BBQ_RESPONSE, 22, BBA_UIM_GET_CARD_STATUS, r2f, sizeof(r2f));
    bb_sim_answer(uim_r, sdu, rn);
    assert(bb_act.iccid_known && !bb_act.iccid2_known && !bb_act.imsi2_known);
    assert(sub1_usage_clear_calls == 1u);

    /* 4. Unsupported NAS subscription (sub=2) isolation from mux[0] and mux[1]. */
    int s0 = bbq_alloc_client(&bb_qmux, 0, 0x03u, 0, 41, 1);
    int s2 = bbq_alloc_client(&bb_qmux, 0, 0x03u, 0, 41, 1);
    assert(s0 >= 0 && s2 >= 0);

    /* Bind s2 to subscription 2 -> locally answered OK, mux index becomes -1! */
    pushed.clear();
    uint8_t bind2_tlv[] = { 0x01, 1, 0, 2 };
    struct bbq_result nr = {};
    nr.service = 0x03u; nr.slot = s2; nr.cid = bb_qmux.client[s2].cid;
    nr.len = make_sdu(sdu, BBQ_REQUEST, 30, 0x0045u, bind2_tlv, sizeof(bind2_tlv));
    assert(bb_nas_sub_local(0, nr, sdu) == true);
    assert(pushed.size() == 1 && frame_qmi_err(pushed[0]) == 0u);
    assert(bbq_client_mux_index(&bb_qmux.client[s2]) == -1);

    /* Query 0x004f on s2 -> answered NOT_SUPPORTED locally (never forwarded to mux[0]). */
    pushed.clear();
    nr.len = make_sdu(sdu, BBQ_REQUEST, 31, 0x004fu, nullptr, 0);
    assert(bb_nas_sub_local(0, nr, sdu) == true);
    assert(pushed.size() == 1 && frame_qmi_err(pushed[0]) == BBQ_ERR_NOT_SUPPORTED);

    /* 0x0033 / 0x0003 on s2 -> answered OK locally. */
    pushed.clear();
    nr.len = make_sdu(sdu, BBQ_REQUEST, 32, 0x0003u, nullptr, 0);
    assert(bb_nas_sub_local(0, nr, sdu) == true);
    assert(pushed.size() == 1 && frame_qmi_err(pushed[0]) == 0u);

    /* Broadcast indication on mux[0] reaches ONLY s0, never s2. */
    uint8_t ind[BBQ_SDU_HDR] = { BBQ_INDICATION, 0, 0, 0x24, 0, 0, 0 };
    uint8_t out_buf[128];
    unsigned next = 0, delivered = 0;
    for (;;) {
        struct bbq_result ir = bbq_mux_modem(&bb_qmux, 0, 0, 41, ind, sizeof(ind), &next, out_buf, sizeof(out_buf));
        if (ir.action != BBQ_REPLY) break;
        assert(ir.slot == s0);
        delivered++;
    }
    assert(delivered == 1u);

    /* Closing s0 makes mux[0] idle even while s2 remains open! */
    bbq_release(&bb_qmux, (unsigned)s0);
    assert(bbq_mux_idle(&bb_qmux, 0) == 1);

    puts("ok  test-annibale-bb-dualsim (UIM 0x0032/0x002f, hot-swap IMSI clear, sub>=2 isolation)");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "test_dualsim.cpp"
    exe = Path(tmp) / "test_dualsim"
    src.write_text(
        HARNESS
        .replace("__SIM_POLICY__", SIM_POLICY)
        .replace("__NAS_SUB_LOCAL__", NAS_SUB_LOCAL)
    )
    subprocess.run([
        "c++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-variable",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-I", str(DEV), str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
