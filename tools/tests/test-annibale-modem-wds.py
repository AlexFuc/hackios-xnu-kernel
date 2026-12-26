#!/usr/bin/env python3
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANN = ROOT / "xnu/files/bsd/dev/annibale"
QMI = (ANN / "annibale_qmi.c").read_text()
get16 = QMI[QMI.index("static inline uint16_t get_16("):QMI.index("static inline uint32_t get_32(")]
get32 = QMI[QMI.index("static inline uint32_t get_32("):].splitlines()[0] + "\n"
runtime = QMI[QMI.index("bool\nannibale_qmi_wds_parse_runtime("):]
nas_codec = QMI[QMI.index("bool\nannibale_qmi_nas_parse_serving("):QMI.index("/* WDS")]
modem = (ANN / "annibale_modem.c").read_text()
state_enum = modem[modem.index("enum annibale_modem_state_enum {"):modem.index("struct annibale_modem_status {")]
wds_constants = "\n".join(line for line in modem.splitlines() if line.startswith("#define QMI_WDS_"))
dms_start = modem.index("\tcase SLOT_DMS: {")
dms_case = modem[dms_start:modem.index("\tcase SLOT_NAS:", dms_start)]
wds_start = modem.index("\tcase SLOT_WDS: {")
wds_case = modem[wds_start:modem.index("\tcase SLOT_VOICE:", wds_start)]
uim_start = modem.index("\tcase SLOT_UIM: {")
uim_case = modem[uim_start:modem.index("\tcase SLOT_DMS:", uim_start)]
rx = modem[modem.index("static void modem_qmi_rx_cb("):modem.index("static void modem_qmi_server_cb(")]
wds_uim_rx = rx[:rx.index("\tcase SLOT_UIM:")] + uim_case + wds_case + rx[rx.rindex("\t}\n\tbool clear_wds_ipv4"):]
server_cb = modem[modem.index("static void modem_qmi_server_cb("):modem.index("static void modem_open_qmi_clients(")]
find_tlv = QMI[QMI.index("const uint8_t *\nannibale_qmi_find_tlv("):QMI.index("bool\nannibale_qmi_check_result(")]
SVC = (ANN / "annibale_modem_svc.inc").read_text()
VOICE = (ANN / "annibale_modem_voice.inc").read_text()
result_check = SVC[SVC.index("static bool\nsvc_qmi_read_result("):SVC.index("static bool\nmodem_dms_handle_rx(")]
dms_decoder = SVC[SVC.index("static bool\nmodem_dms_handle_rx("):SVC.index('#include "annibale_modem_uim.inc"')]
voice_call_decl = VOICE[VOICE.index("static int modem_voice_call_id"):VOICE.index("static void\nmodem_voice_handle_rx(")]

HARNESS = r'''
#include <assert.h>
#include <arpa/inet.h>
#ifndef IF_MINMTU
#define IF_MINMTU 72u /* XNU net/if_var.h; host is not necessarily Darwin. */
#endif
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

''' + state_enum + wds_constants + "\n" + voice_call_decl + r'''

enum { SLOT_UIM, SLOT_DMS, SLOT_NAS, SLOT_WDS, SLOT_VOICE, SLOT_WMS, SLOT_LOC, SLOT_COUNT };
enum {
    QMI_UIM_EVENT_REG = 1, QMI_UIM_GET_SLOTS_STATUS, QMI_UIM_GET_CARD_STATUS = 0x002f,
    QMI_NAS_GET_SERVING_SYSTEM, QMI_NAS_GET_SIG_INFO,
    QMI_WMS_EVENT_REPORT, QMI_LOC_GET_SUPPORTED_MSGS, QMI_LOC_GET_SUPPORTED_FIELDS,
    QMI_LOC_INFORM_CLIENT_REV, QMI_LOC_START, QMI_LOC_STOP, QMI_NAS_SIG_INFO_IND, QMI_NAS_GET_SIGNAL_STRENGTH, QMI_NAS_GET_SYSTEM_INFO
};
#define QMI_DMS_GET_OPERATING_MODE 0x2du
#define QMI_DMS_SET_OPERATING_MODE 0x2eu
static struct qmi_svc_slot { bool online, queried; uint16_t next_txn; uint32_t node, port; void *qrtr_port; } qmi_slots[SLOT_COUNT];
static struct {
    uint32_t reg_state, ipv4_addr, ipv4_gw, ipv4_dns1, ipv4_dns2, mtu, state, sim_state, call_state, signal_bars;
    uint16_t mcc, mnc;
    int16_t rsrp_dbm;
    char operator_name[32], rat[16];
}
    modem_status = { .reg_state = 1, .state = MODEM_STATE_REGISTERED, .mtu = 1500 };
static uint16_t dms_pending_txn, dms_pending_message;
static uint8_t dms_retry_count;
static unsigned ipa_count, modem_lock;
static uint32_t ipa_ip, ipa_mask;
static void modem_sync_sysctls(void) { assert(modem_lock == 1); }
static void lck_mtx_lock(unsigned *lock) { assert(*lock == 0); *lock = 1; }
static void lck_mtx_unlock(unsigned *lock) { assert(*lock == 1); *lock = 0; }
static void modem_wms_poll_events(void) { assert(!qmi_slots[SLOT_WMS].online); }
static void modem_wms_forget_endpoint(void) { assert(0); }
static uint32_t modem_nas_system_info_arg;
static struct {
    unsigned role;
    uint64_t ready, serving_ready, system_info_deadline;
    uint16_t system_info_txn, slots_txn;
    bool system_info_attempted, refresh_card_after_mapping, card_after_dms_online;
} nas_trace;
static struct { enum { ENROLL_UNUSED, ENROLL_REREAD } phase; } modem_enroll;
static bool nas_trace_enabled;
static bool modem_nas_trace_enabled(void) { return nas_trace_enabled; }
static void modem_nas_trace_log(const char *event, unsigned port, unsigned txn, unsigned value)
{
    (void)event; (void)port; (void)txn; (void)value;
    assert(0);
}
static void modem_observation_forget_nas(void) {}
static bool modem_observation_nas(uint32_t node, bool response, uint8_t reg)
{ (void)node; (void)response; (void)reg; return false; }
static void modem_nas_trace_rx(uint32_t node, uint32_t port, uint16_t txn, const char *event, uint8_t reg, uint8_t ps_attach)
{
    (void)node; (void)port; (void)txn; (void)event; (void)reg; (void)ps_attach;
}
static uint16_t modem_uim_config_txn;
static void modem_pin_invalidate(bool session) { assert(session); }
static void modem_nas_trace_dms_lost(void) { assert(modem_lock); }
static bool modem_pin_wds_ready(void) { return true; }
static void modem_nas_trace_service(unsigned slot, bool arrived, uint32_t node, uint32_t port)
{
    (void)slot; (void)arrived; (void)node; (void)port;
    assert(modem_lock);
}
#define QRTR_NODE_MPSS 0u
static bool rmtfs_diag_waiting_for_card(void) { return false; }
static void rmtfs_diag_first_card(uint16_t message) { (void)message; }
static void modem_nas_subscription_invalidate(const char *reason) { (void)reason; }
static void modem_pdc_invalidate(const char *reason) { (void)reason; }
static void annibale_ipa_configure_v4(uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
    static uint32_t configured_v4_mtu = 1500;
    assert(modem_lock == 0);
    if (ip == 0) configured_v4_mtu = 1500;
    else if (mtu >= IF_MINMTU && mtu <= 1500u) configured_v4_mtu = mtu;
    assert(gw == modem_status.ipv4_gw && dns1 == modem_status.ipv4_dns1 &&
           dns2 == modem_status.ipv4_dns2 && configured_v4_mtu == modem_status.mtu);
    ipa_count++;
    ipa_ip = ip;
    ipa_mask = mask;
}
static unsigned ipa_pdp_count_cfg, famup_count;
static uint8_t ipa_last_mux, famup_mux, famup_ver;
static uint32_t ipa_pdp_ip;
static bool famup_up;
static void annibale_ipa_configure_pdp(uint8_t mux_id, uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
    (void)gw; (void)mask; (void)dns1; (void)dns2; (void)mtu;
    assert(modem_lock == 0);
    ipa_pdp_count_cfg++;
    ipa_last_mux = mux_id;
    ipa_pdp_ip = ip;
}
static void annibale_ipa_set_pdp_family_up(uint8_t mux_id, uint8_t ver, bool up, uint32_t mtu)
{
    (void)mtu;
    assert(modem_lock == 0);
    famup_count++;
    famup_mux = mux_id;
    famup_ver = ver;
    famup_up = up;
}
static struct { uint8_t uim_card, uim_err, dms_mode, dms_err; } modem_loc_diag;
static uint32_t modem_no_wds_arg, modem_wds_manual_arg, modem_uim_config_arg, modem_boot_arg;
static uint32_t modem_bb_arg, modem_tick, dms_retry_at_tick, loc_stop_tick;
#define MODEM_WDS_PDP_COUNT 4u
struct modem_wds_pdp { uint32_t pkt_handle; uint8_t profile; bool wanted; bool queried; bool bound; bool failed; };
/* Harness preset keeps legacy scenarios single-PDP; check_multi_pdp enables the rest. */
static struct modem_wds_pdp wds_pdp[MODEM_WDS_PDP_COUNT] = {
    [0] = { .wanted = true },
};
static uint16_t wds_pending_txn, wds_pending_message, nas_serving_txn;
static uint8_t wds_pending_mux, wds_last_rx_mux;
static uint64_t wds_pending_deadline, now;
static bool loc_reg_ok, loc_probe_started, loc_probe_stopped, loc_demand_started;
static unsigned loc_demand_until_tick;
static const uint8_t loc_stop_tlvs[] = { 0 };
static int modem_is_waffle(void) { return 0; }
static const uint8_t loc_start_tlvs_high[] = { 1 };
static const uint8_t loc_start_tlvs[] = { 0 };
static uint16_t sent[16];
static uint8_t sent_tlvs[16];
static uint16_t sent_tlv_len;
static uint32_t sent_handle;
static unsigned sent_count, nas_count, loc_starts, modem_loc_probe_arg;

#define NSEC_PER_SEC 1000000000u
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(unsigned interval, unsigned scale, uint64_t *deadline)
{
    *deadline = now + (uint64_t)interval * scale;
}

static void modem_wds_diag_sent(unsigned, uint16_t);
static int modem_qmi_send(unsigned slot, uint16_t message, const void *tlvs, uint16_t len)
{
    if (message == QMI_WDS_START_NET_IF) {
        const uint8_t *t = tlvs;
        if (len == 4) {
            static const uint8_t expected[] = { 0x19, 1, 0, 4 };
            assert(memcmp(tlvs, expected, len) == 0);
        } else {
            assert(len == 8 && t[0] == 0x31 && t[1] == 1 && t[2] == 0 && t[3] != 0 &&
                   t[4] == 0x19 && t[5] == 1 && t[6] == 0 && t[7] == 4);
        }
    } else if (message == 0x00b0u) {
        assert(tlvs == NULL && len == 0);
    } else if (message == 0x0049u) {
        static const uint8_t expected[] = { 1, 2, 0, 0, 0 };
        assert(len == sizeof(expected) && memcmp(tlvs, expected, len) == 0);
    } else if (slot == SLOT_WDS && message == QMI_WDS_GET_RUNTIME_SETTINGS) {
        /* DNS, IPv4 address, gateway and MTU: QmiWdsRequestedSettings bits 4, 8, 9, 13. */
        const uint8_t *t = tlvs;
        static const uint8_t mask[] = { 0x10, 4, 0, 0x10, 0x23, 0, 0 };
        if (len == sizeof(mask)) {
            assert(memcmp(tlvs, mask, len) == 0);
        } else {
            assert(len == 14 && t[0] == 1 && t[1] == 4 && t[2] == 0 &&
                   memcmp(tlvs + 7, mask, sizeof(mask)) == 0);
        }
    } else if (message == QMI_WDS_STOP_NET_IF) {
        const uint8_t *t = tlvs;
        assert(len == 7 && t[0] == 1 && t[1] == 4 && t[2] == 0);
    } else if (message == QMI_WDS_BIND_MUX_DATA_PORT) {
        const uint8_t *t = tlvs;
        static const uint8_t ep[] = { 0x10, 8, 0, 4, 0, 0, 0, 1, 0, 0, 0, 0x11, 1, 0 };
        assert(len == 15 && memcmp(tlvs, ep, sizeof(ep)) == 0 && t[14] >= 2 && t[14] <= 4);
    }
    if (slot == SLOT_NAS) {
        assert(message == QMI_NAS_GET_SERVING_SYSTEM || message == QMI_NAS_GET_SIG_INFO);
        nas_count++;
        if (++qmi_slots[slot].next_txn == 0) qmi_slots[slot].next_txn = 1;
        if (message == QMI_NAS_GET_SERVING_SYSTEM) nas_serving_txn = qmi_slots[slot].next_txn;
        return 0;
    }
    if (slot == SLOT_DMS) {
        assert(message == QMI_DMS_GET_OPERATING_MODE);
        dms_pending_txn = ++qmi_slots[slot].next_txn;
        dms_pending_message = message;
        return 0;
    }
    if (slot == SLOT_UIM) {
        qmi_slots[slot].next_txn++;
        return 0;
    }
    if (slot == SLOT_LOC) {
        assert(message == QMI_LOC_START);
        loc_starts++;
        return 0;
    }
    assert(slot == SLOT_WDS && sent_count < sizeof(sent) / sizeof(sent[0]));
    assert(len <= sizeof(sent_tlvs));
    if (tlvs != NULL && len != 0) {
        memcpy(sent_tlvs, tlvs, len);
    }
    sent_tlv_len = (uint16_t)len;
    if (message == QMI_WDS_STOP_NET_IF) {
        memcpy(&sent_handle, tlvs + 3, sizeof(sent_handle));
    }
    qmi_slots[slot].next_txn++;
    sent[sent_count++] = message;
    modem_wds_diag_sent(slot, message);
    return 0;
}

''' + get16 + get32 + find_tlv + result_check + dms_decoder + nas_codec + runtime + r'''
#include "annibale_modem_uim.inc"
#include "annibale_modem_wds_diag.inc"
#include "annibale_modem_nas.inc"
#include "annibale_modem_wds_route.inc"
#include "annibale_modem_poll.inc"

static void receive_dms(uint32_t from_node, uint32_t from_port, uint8_t qmi_flags, uint16_t txn_id,
    const uint8_t *tlvs, uint16_t tlv_len)
{
    const uint16_t msg_id = QMI_DMS_GET_OPERATING_MODE;
    const size_t size = 7u + tlv_len;
    lck_mtx_lock(&modem_lock);
    switch (SLOT_DMS) {
''' + dms_case + r'''
    }
    lck_mtx_unlock(&modem_lock);
}

#define QMI_UIM_VERIFY_PIN 0x0026u
#define QMI_UIM_GET_CONFIGURATION 0x003au
static void modem_uim_config_receive(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t size)
{
    (void)current; (void)flags; (void)txn; (void)tlvs; (void)size;
    assert(0);
}
static void modem_pin_receive(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t size)
{
    (void)current; (void)flags; (void)txn; (void)tlvs; (void)size;
    assert(0);
}
static void modem_nas_trace_uim_rx(bool current, uint8_t flags, uint16_t message,
    uint16_t txn, const uint8_t *tlvs, uint16_t size)
{
    (void)current; (void)flags; (void)message; (void)txn; (void)tlvs; (void)size;
}

''' + wds_uim_rx + r'''

static void receive_frame(unsigned slot, uint32_t node, uint32_t port, uint8_t flags, uint16_t txn,
    uint16_t message, const uint8_t *tlvs, uint16_t len, bool trailing)
{
    uint8_t frame[128] = { flags, (uint8_t)txn, (uint8_t)(txn >> 8), (uint8_t)message,
        (uint8_t)(message >> 8), (uint8_t)len, (uint8_t)(len >> 8) };
    assert(7u + len + trailing <= sizeof(frame));
    memcpy(frame + 7, tlvs, len);
    modem_qmi_rx_cb((void *)(uintptr_t)slot, node, port, frame, 7u + len + trailing);
}

static void receive_wds_frame(uint32_t node, uint32_t port, uint8_t flags, uint16_t txn,
    uint16_t message, const uint8_t *tlvs, uint16_t len, bool trailing)
{
    receive_frame(SLOT_WDS, node, port, flags, txn, message, tlvs, len, trailing);
}

static void receive_wds(uint32_t node, uint32_t port, uint16_t txn, uint16_t message,
    const uint8_t *tlvs, uint16_t len)
{
    receive_wds_frame(node, port, 2, txn, message, tlvs, len, false);
}

''' + server_cb + r'''

static void check_endpoint(void)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t settings[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 8, 2, 0, 192 };
    void *ctx = (void *)(uintptr_t)SLOT_WDS;
    struct qmi_svc_slot *slot = &qmi_slots[SLOT_WDS];
    /* Cover a new port before DEL_SERVER, and DEL_SERVER with subsequent same-port readvertisement. */
    for (unsigned remove = 0; remove < 2; remove++) {
        unsigned first = 7 + 2 * remove, next = remove ? first : first + 1;
        modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, first);
        unsigned previous = ipa_count;
        modem_wds_poll();
        assert(sent_count != 0 && sent[sent_count - 1] == QMI_WDS_START_NET_IF);
        uint16_t start_txn = wds_pending_txn;
        uint64_t deadline = wds_pending_deadline;
        receive_wds_frame(0, first, 2, start_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok), true);
        assert(wds_pending_txn == start_txn && wds_pending_deadline == deadline && !wds_pdp[0].pkt_handle);
        receive_wds(0, first, start_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
        modem_wds_poll();
        assert(sent[sent_count - 1] == QMI_WDS_GET_RUNTIME_SETTINGS);
        uint16_t settings_txn = wds_pending_txn;
        deadline = wds_pending_deadline;
        receive_wds_frame(0, first, 2, settings_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings), true);
        assert(wds_pending_txn == settings_txn && wds_pending_deadline == deadline && ipa_count == previous);
        receive_wds(0, first, settings_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_count == previous + 1 && ipa_ip == 0xc0000208 && wds_pdp[0].pkt_handle == 42);
        unsigned before_repeat = sent_count;
        modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, first);
        modem_wds_poll();
        assert(ipa_count == previous + 1 && wds_pdp[0].pkt_handle == 42 && sent_count == before_repeat);
        wds_pdp[0].queried = false;
        modem_wds_poll();
        uint16_t stale_txn = wds_pending_txn;
        assert(stale_txn != 0 && wds_pending_deadline != 0);
        modem_qmi_server_cb(ctx, !remove, 1, 1, 1, QRTR_NODE_MPSS, next);
        assert(wds_pdp[0].pkt_handle == 0 && wds_pending_txn == 0);
        assert(ipa_ip == 0 && ipa_count == previous + 2 && modem_status.ipv4_addr == 0);
        assert(modem_status.state == MODEM_STATE_REGISTERED && wds_pending_deadline == 0);
        if (remove) {
            assert(!slot->online);
            modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, next);
        } else {
            modem_qmi_server_cb(ctx, false, 1, 1, 1, QRTR_NODE_MPSS, first);
        }
        assert(slot->online && slot->port == next && ipa_count == previous + 2);
        wds_pdp[0].wanted = false;
        unsigned count = sent_count;
        modem_wds_poll();
        assert(sent_count == count); /* No Stop with the old endpoint's handle. */
        wds_pdp[0].wanted = true;
        modem_wds_poll();
        assert(sent_count == count + 1 && sent[count] == QMI_WDS_START_NET_IF);
        receive_wds(0, first, stale_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_ip == 0 && ipa_count == previous + 2);
        receive_wds(0, next, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
        modem_wds_poll();
        uint16_t new_txn = wds_pending_txn;
        assert(new_txn != 0 && new_txn != stale_txn);
        receive_wds(0, first, stale_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(wds_pending_txn == new_txn && ipa_ip == 0);
        receive_wds(0, next, new_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_ip == 0xc0000208 && ipa_count == previous + 3);
    }
}

static void check_uim_loss(bool runtime_in_flight)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t settings[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 8, 2, 0, 192 };
    static const uint8_t registered[] = { 2, 4, 0, 0, 0, 0, 0, 1, 6, 0, 1, 0, 0, 0, 1, 8 };
    uint8_t card[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x10, 29, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1,
        1, 0, 0, 0, 0, 1,
        2, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    };
    void *uim = (void *)(uintptr_t)SLOT_UIM;
    void *nas = (void *)(uintptr_t)SLOT_NAS;
    void *wds = (void *)(uintptr_t)SLOT_WDS;

    modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    modem_qmi_server_cb(nas, true, 0x03, 1, 0, QRTR_NODE_MPSS, 5);
    modem_qmi_server_cb(wds, true, 0x01, 1, 0, QRTR_NODE_MPSS, 7);
    modem_status.sim_state = 2;
    modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
    modem_nas_receive(0, 5, 2, nas_serving_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
    qmi_slots[SLOT_NAS].queried = true;
    uint16_t old_nas_txn = nas_serving_txn;
    if (runtime_in_flight) {
        modem_wds_poll();
        receive_wds(0, 7, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
        modem_wds_poll();
        assert(sent_count == 2 && sent[1] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn != 0);
    }
    uint16_t stale_txn = wds_pending_txn;
    modem_qmi_server_cb(uim, false, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    assert(modem_status.sim_state == 0 && modem_status.reg_state == 1 &&
        !qmi_slots[SLOT_NAS].queried && nas_serving_txn == 0);
    if (runtime_in_flight) {
        receive_wds(0, 7, stale_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_count == 0 && modem_status.ipv4_addr == 0);
    } else {
        modem_wds_poll();
        assert(sent_count == 0);
    }
    unsigned previous = sent_count;
    modem_qmi_poll_services();
    uint16_t offline_txn = nas_serving_txn;
    modem_nas_receive(0, 5, 2, offline_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_wds_poll();
    assert(sent_count == previous && qmi_slots[SLOT_NAS].queried);

    modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 6);
    assert(!qmi_slots[SLOT_NAS].queried);
    modem_qmi_poll_services();
    uint16_t before_card_txn = nas_serving_txn;
    uint16_t card_txn = modem_uim_status_txn;
    assert(before_card_txn != 0 && card_txn != 0);
    modem_nas_receive(0, 5, 2, old_nas_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_nas_receive(0, 5, 2, offline_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_nas_receive(0, 5, 2, before_card_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_uim_apply_status(modem_uim_handle_rx(2, 0x2f, card, sizeof(card),
        &modem_status.sim_state, card_txn - 1, true));
    modem_wds_poll();
    assert(wds_refresh == WDS_REFRESH_UIM && sent_count == previous);
    modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
    before_card_txn = nas_serving_txn;
    modem_uim_apply_status(modem_uim_handle_rx(2, 0x2f, card, sizeof(card),
        &modem_status.sim_state, card_txn, true));
    assert(wds_refresh == WDS_REFRESH_NAS && !qmi_slots[SLOT_NAS].queried && nas_serving_txn == 0);
    modem_qmi_poll_services();
    uint16_t fresh_txn = nas_serving_txn;
    assert(fresh_txn != 0 && fresh_txn != before_card_txn);
    modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 6);
    modem_nas_receive(0, 5, 2, before_card_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_wds_poll();
    assert(nas_serving_txn == fresh_txn && sent_count == previous);

    const uint8_t *indication = registered + 7;
    uint16_t indication_size = sizeof(registered) - 7;
    modem_nas_receive(0, 99, 4, 0, QMI_NAS_GET_SERVING_SYSTEM, indication, indication_size);
    modem_nas_receive(0, 5, 4, 0, QMI_NAS_GET_SERVING_SYSTEM, indication, indication_size - 1);
    assert(nas_serving_txn == fresh_txn && qmi_slots[SLOT_NAS].queried);
    modem_nas_receive(0, 5, 4, 0, QMI_NAS_GET_SERVING_SYSTEM, indication, indication_size);
    assert(nas_serving_txn == 0 && wds_refresh == WDS_REFRESH_NAS && modem_status.reg_state == 1);
    modem_nas_receive(0, 5, 2, fresh_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    unsigned queries = nas_count;
    modem_qmi_poll_services();
    uint16_t replacement_txn = nas_serving_txn;
    assert(nas_count == queries + 2 && replacement_txn != 0 && replacement_txn != fresh_txn);
    assert(wds_refresh == WDS_REFRESH_NAS && sent_count == previous);
    modem_nas_receive(0, 5, 2, fresh_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    assert(nas_serving_txn == replacement_txn && wds_refresh == WDS_REFRESH_NAS);
    modem_nas_receive(0, 5, 2, replacement_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_wds_poll();
    assert(sent_count == previous + 1);
    assert(sent[previous] == (runtime_in_flight ? QMI_WDS_GET_RUNTIME_SETTINGS : QMI_WDS_START_NET_IF));
    assert(wds_refresh == WDS_REFRESH_NONE && qmi_slots[SLOT_NAS].queried);
    modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
    modem_nas_receive(0, 5, 4, 0, QMI_NAS_GET_SERVING_SYSTEM, indication, indication_size);
    assert(nas_serving_txn == 0 && qmi_slots[SLOT_NAS].queried);
    if (runtime_in_flight) {
        uint16_t fresh_wds_txn = wds_pending_txn;
        assert(fresh_wds_txn != stale_txn);
        receive_wds(0, 7, stale_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_count == 0 && wds_pending_txn == fresh_wds_txn);
        receive_wds(0, 7, fresh_wds_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_count == 1 && ipa_ip == 0xc0000208);
        modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 8);
        assert(ipa_count == 1 && ipa_ip == 0xc0000208 && wds_pdp[0].pkt_handle == 42);
    }
    puts("PASS: UIM withdrawal and fresh NAS confirmation");
}

static void check_uim_late_start(void)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t stop_ok[] = { 2, 4, 0, 0, 0, 0, 0 };
    void *uim = (void *)(uintptr_t)SLOT_UIM;
    void *wds = (void *)(uintptr_t)SLOT_WDS;
    modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    modem_qmi_server_cb(wds, true, 0x01, 1, 0, QRTR_NODE_MPSS, 7);
    modem_wds_poll();
    uint16_t start_txn = wds_pending_txn;
    assert(sent_count == 1 && start_txn != 0);
    modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 6);
    receive_wds(0, 7, start_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    modem_wds_poll();
    assert(wds_pdp[0].pkt_handle == 42 && sent_count == 1 && ipa_count == 0);
    wds_pdp[0].wanted = false;
    wds_pdp[0].queried = false;
    modem_wds_poll();
    assert(sent_count == 2 && sent[1] == QMI_WDS_STOP_NET_IF);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_STOP_NET_IF, stop_ok, sizeof(stop_ok));
    assert(wds_pdp[0].pkt_handle == 0 && ipa_ip == 0);
    puts("PASS: UIM replacement retains late Start handle for Stop");
}

static void check_uim_not_ready(void)
{
    static const uint8_t card_absent[] = {0x10, 15, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 1, 0, 0, 0, 0, 0, 0};
    static const uint8_t card_ready[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x10, 29, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1,
        1, 0, 0, 0, 0, 1,
        2, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    };
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_UIM, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_WDS, true, 0x01, 1, 0, QRTR_NODE_MPSS, 7);
    modem_status.sim_state = 2;
    modem_uim_apply_status(modem_uim_handle_rx(4, 0x32, card_absent, sizeof(card_absent),
        &modem_status.sim_state, 0, true));
    assert(modem_status.sim_state == 0 && modem_status.reg_state == 1);
    modem_wds_poll();
    assert(sent_count == 0);
    assert(modem_uim_query_status() == 0);
    uint16_t prior_txn = modem_uim_status_txn;
    modem_uim_apply_status(modem_uim_handle_rx(4, 0x32, card_absent, sizeof(card_absent),
        &modem_status.sim_state, 0, true));
    assert(prior_txn != 0 && modem_uim_status_txn == 0);
    modem_uim_apply_status(modem_uim_handle_rx(2, 0x2f, card_ready, sizeof(card_ready),
        &modem_status.sim_state, prior_txn, true));
    assert(wds_refresh == WDS_REFRESH_UIM);
    modem_uim_apply_status(modem_uim_handle_rx(4, 0x32, card_ready + 7, sizeof(card_ready) - 7,
        &modem_status.sim_state, 0, true));
    assert(wds_refresh == WDS_REFRESH_UIM && modem_uim_status_txn != 0 &&
        modem_uim_status_txn != prior_txn);
    modem_wds_poll();
    assert(sent_count == 0);
    puts("PASS: same UIM endpoint discards registration after a confirmed non-ready state");
}

static void check_runtime(void)
{
    static const uint8_t result_only[] = { 2, 4, 0, 0, 0, 0, 0 };
    static const uint8_t zero_ip[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 0, 0, 0, 0 };
    static const uint8_t wide_ip[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 5, 0, 8, 2, 0, 192, 0 };
    static const uint8_t valid[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x1e, 4, 0, 8, 2, 0, 192,
        0x20, 4, 0, 1, 2, 0, 192,
        0x21, 4, 0, 0, 255, 255, 255,
        0x15, 4, 0, 53, 100, 51, 198,
        0x29, 4, 0, 0x78, 5, 0, 0,
    };
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    const struct { const uint8_t *tlvs; uint16_t size; } invalid[] = {
        { result_only, sizeof(result_only) }, { zero_ip, sizeof(zero_ip) }, { wide_ip, sizeof(wide_ip) },
    };
    struct qmi_svc_slot *slot = &qmi_slots[SLOT_WDS];
    *slot = (struct qmi_svc_slot){ .online = true, .port = 7 };
    modem_no_wds_arg = 0;
    wds_pdp[0].wanted = true;
    wds_pdp[0].pkt_handle = 0;
    sent_count = 0;
    modem_wds_poll();
    assert(sent[0] == QMI_WDS_START_NET_IF && wds_pending_txn == 1);
    receive_wds(0, 7, 1, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    assert(ipa_count == 0 && wds_pdp[0].pkt_handle == 42);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        wds_pdp[0].queried = false; /* Explicit poll/data_up re-arms the runtime query. */
        modem_wds_poll();
        assert(sent[i + 1] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == i + 2);
        receive_wds(0, 7, wds_pending_txn, QMI_WDS_GET_RUNTIME_SETTINGS, invalid[i].tlvs, invalid[i].size);
        assert(ipa_count == 0 && modem_status.state == MODEM_STATE_REGISTERED);
        assert(wds_pdp[0].pkt_handle == 42 && wds_pending_txn == 0);
    }

    wds_pdp[0].queried = false;
    modem_wds_poll();
    assert(sent[4] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == 5);
    receive_wds(0, 8, 5, QMI_WDS_GET_RUNTIME_SETTINGS, valid, sizeof(valid));
    assert(wds_pending_txn == 5 && ipa_count == 0);
    receive_wds(0, 7, 5, QMI_WDS_GET_RUNTIME_SETTINGS, valid, sizeof(valid));
    assert(ipa_count == 1 && modem_status.state == MODEM_STATE_DATA_CONNECTED);
    assert(modem_status.ipv4_addr == 0xc0000208 && ipa_ip == 0xc0000208 && ipa_mask == 0xffffff00);
    assert(modem_status.ipv4_gw == 0xc0000201 && modem_status.ipv4_dns1 == 0xc6336435);
    assert(modem_status.ipv4_dns2 == 0 && modem_status.mtu == 1400);

    wds_pdp[0].wanted = false;
    wds_pdp[0].queried = false; /* data_down retains and uses the Start handle. */
    modem_wds_poll();
    assert(sent[5] == QMI_WDS_STOP_NET_IF && wds_pending_txn == 6);
    receive_wds(0, 7, 6, QMI_WDS_STOP_NET_IF, result_only, sizeof(result_only));
    assert(wds_pdp[0].pkt_handle == 0 && ipa_count == 2 && ipa_ip == 0);
    assert(modem_status.ipv4_addr == 0 && modem_status.ipv4_gw == 0 && modem_status.ipv4_dns1 == 0);
    assert(modem_status.state == MODEM_STATE_REGISTERED);

    wds_pdp[0].wanted = true;
    modem_wds_poll();
    assert(sent[6] == QMI_WDS_START_NET_IF && wds_pending_txn == 7);
    receive_wds(0, 7, 7, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    modem_wds_poll();
    assert(sent[7] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == 8);
    receive_wds(0, 7, 8, QMI_WDS_GET_RUNTIME_SETTINGS, zero_ip, sizeof(zero_ip));
    assert(ipa_count == 2 && wds_pdp[0].pkt_handle == 42 && wds_pending_txn == 0);
    modem_status.reg_state = 0;
    wds_pdp[0].wanted = false;
    wds_pdp[0].queried = false;
    modem_wds_poll();
    assert(sent[8] == QMI_WDS_STOP_NET_IF && wds_pending_txn == 9);
    receive_wds(0, 7, 9, QMI_WDS_STOP_NET_IF, result_only, sizeof(result_only));
    assert(wds_pdp[0].pkt_handle == 0 && ipa_count == 3 && ipa_ip == 0);
    assert(modem_status.state == MODEM_STATE_QMI_READY);
}

static void check_manual(void)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t registered[] = { 2, 4, 0, 0, 0, 0, 0, 1, 6, 0, 1, 0, 0, 0, 1, 8 };
    void *wds = (void *)(uintptr_t)SLOT_WDS;
    modem_wds_manual_arg = 1;
    wds_pdp[0].wanted = false;
    wds_refresh = WDS_REFRESH_UIM;
    qmi_slots[SLOT_UIM].online = true;
    qmi_slots[SLOT_UIM].queried = true;
    qmi_slots[SLOT_NAS].online = true;
    qmi_slots[SLOT_NAS].port = 9;
    modem_qmi_server_cb(wds, true, 0x01, 1, 0, QRTR_NODE_MPSS, 7);
    assert(modem_wds_request(true) == EAGAIN && !wds_pdp[0].wanted);
    modem_status.sim_state = 2;
    modem_uim_apply_status(UIM_RX_READY_REPLY);
    assert(modem_wds_request(true) == EAGAIN && !wds_pdp[0].wanted);
    modem_qmi_poll_services();
    assert(sent_count == 0 && nas_serving_txn != 0);
    modem_nas_receive(QRTR_NODE_MPSS, 9, 2, nas_serving_txn,
        QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    modem_qmi_poll_services();
    assert(sent_count == 0 && wds_refresh == WDS_REFRESH_NONE);
    modem_no_wds_arg = 1;
    assert(modem_wds_request(true) == ENOTSUP && !wds_pdp[0].wanted);
    modem_wds_manual_arg = 0;
    assert(modem_wds_request(true) == ENOTSUP && !wds_pdp[0].wanted && sent_count == 0);
    modem_no_wds_arg = 0;
    modem_bb_arg = 1;
    assert(modem_wds_request(true) == ENOTSUP && !wds_pdp[0].wanted && sent_count == 0);
    modem_bb_arg = 0;
    modem_wds_manual_arg = 1;
    assert(modem_wds_request(true) == 0 && wds_pdp[0].wanted);
    assert(sent_count == 1 && sent[0] == QMI_WDS_START_NET_IF);
    const uint8_t start_rejected[] = { 2, 4, 0, 1, 0, 70, 0 };
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_START_NET_IF, start_rejected, sizeof(start_rejected));
    assert(!wds_pending_txn && !wds_pdp[0].pkt_handle);
    modem_qmi_server_cb(wds, true, 0x01, 1, 0, QRTR_NODE_MPSS, 7);
    modem_qmi_poll_services();
    assert(sent_count == 1 && !wds_pdp[0].wanted);
    assert(modem_wds_request(true) == 0 && wds_pdp[0].wanted);
    assert(sent_count == 2 && sent[1] == QMI_WDS_START_NET_IF);
    uint16_t start_txn = wds_pending_txn;
    modem_qmi_server_cb(wds, true, 0x01, 1, 0, QRTR_NODE_MPSS, 8);
    receive_wds(0, 7, start_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    modem_qmi_poll_services();
    assert(!wds_pdp[0].pkt_handle && !wds_pdp[0].wanted && sent_count == 2);
    assert(modem_wds_request(true) == 0 && sent_count == 3);
    assert(modem_wds_request(false) == 0 && !wds_pdp[0].wanted && sent_count == 3);
    receive_wds(0, 8, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    modem_qmi_poll_services();
    assert(sent_count == 4 && sent[3] == QMI_WDS_STOP_NET_IF);
    puts("PASS: WDS manual mode requires an eligible explicit request per endpoint");
}

static void check_stop_log(void)
{
    static const uint8_t success[] = {2, 4, 0, 0, 0, 0, 0};
    static const uint8_t failure[] = {2, 4, 0, 1, 0, 14, 0};
    void *wds = (void *)(uintptr_t)SLOT_WDS;

    modem_wds_manual_arg = 1;
    modem_qmi_server_cb(wds, true, 1, 1, 0, QRTR_NODE_MPSS, 7);
    wds_pdp[0].pkt_handle = 42;
    modem_wds_poll();
    assert(wds_pending_txn == 1);
    receive_wds(0, 8, 1, QMI_WDS_STOP_NET_IF, success, sizeof(success));
    receive_wds(0, 7, 2, QMI_WDS_STOP_NET_IF, success, sizeof(success));
    assert(wds_pending_txn == 1 && wds_pdp[0].pkt_handle == 42);
    uint64_t deadline = wds_pending_deadline;
    receive_wds_frame(0, 7, 2, 1, QMI_WDS_STOP_NET_IF, success, sizeof(success), true);
    assert(wds_pending_txn == 1 && wds_pending_deadline == deadline && wds_pdp[0].pkt_handle == 42 && !ipa_count);
    now = deadline;
    modem_wds_poll();
    receive_wds(0, 7, 1, QMI_WDS_STOP_NET_IF, success, sizeof(success));
    receive_wds(0, 7, 1, QMI_WDS_STOP_NET_IF, success, sizeof(success));
    assert(!wds_pending_txn && !wds_pdp[0].pkt_handle);

    wds_pdp[0].pkt_handle = 42;
    modem_wds_poll();
    assert(wds_pending_txn == 2);
    receive_wds(0, 7, 2, QMI_WDS_STOP_NET_IF, failure, sizeof(failure));
    assert(!wds_pending_txn && wds_pdp[0].pkt_handle == 42);
    wds_pdp[0].queried = false;
    modem_wds_poll();
    assert(wds_pending_txn == 3);
    modem_qmi_server_cb(wds, false, 1, 1, 0, QRTR_NODE_MPSS, 7);
    receive_wds(0, 7, 3, QMI_WDS_STOP_NET_IF, success, sizeof(success));
    assert(!wds_pending_txn && !wds_pdp[0].pkt_handle);
}

struct in_ifaddr { uint32_t source, destination; };
static struct in_ifaddr address;
static bool route_live, drop_during_install;
static int route_error;
static unsigned route_installs, route_removals;

int annibale_ipa_add_test_route(uint32_t ip, uint32_t destination, struct in_ifaddr **out)
{
    assert(!modem_lock && !route_live && *out == NULL);
    ++route_installs;
    if (route_error) {
        return route_error;
    }
    address = (struct in_ifaddr){ip, destination};
    route_live = true;
    *out = &address;
    if (drop_during_install) {
        modem_qmi_server_cb((void *)(uintptr_t)SLOT_WDS, false, 1, 1, 0, 0, 7);
    }
    return 0;
}

void annibale_ipa_remove_test_route(struct in_ifaddr *ia)
{
    assert(!modem_lock && ia == &address && route_live);
    route_live = false;
    ++route_removals;
}

static int route_start(uint32_t target)
{
    lck_mtx_lock(&modem_lock);
    int error = modem_wds_route_start(target);
    lck_mtx_unlock(&modem_lock);
    return error;
}

static void route_reply(uint16_t message, const uint8_t *tlvs, size_t size)
{
    receive_wds(0, 7, wds_pending_txn, message, tlvs, size);
}

static void check_route_lifecycle(void)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    uint8_t settings[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 8, 2, 0, 192 };
    uint32_t target = htonl(0xc6336401u);
    void *wds = (void *)(uintptr_t)SLOT_WDS;
    modem_wds_manual_arg = 1;
    qmi_slots[SLOT_UIM].online = qmi_slots[SLOT_UIM].queried = true;
    qmi_slots[SLOT_NAS].online = qmi_slots[SLOT_NAS].queried = true;
    modem_status.sim_state = 2;
    modem_status.reg_state = 1;

    for (unsigned i = 0; i < 3; i++) {
        modem_qmi_server_cb(wds, true, 1, 1, 0, 0, 7);
        assert(route_start(htonl(0x7f000001)) == EINVAL);
        assert(route_start(target) == 0);
        assert(route_start(target) == EBUSY);
        modem_wds_route_reconcile();
        assert(!route_live);
        route_reply(QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
        modem_wds_poll();
        if (i == 0) {
            uint8_t invalid_result[sizeof(settings)];
            memcpy(invalid_result, settings, sizeof(settings));
            invalid_result[5] = 70; /* Contradictory success and INVALID_OPERATION. */
            uint16_t runtime_txn = wds_pending_txn;
            route_reply(QMI_WDS_GET_RUNTIME_SETTINGS, invalid_result, sizeof(invalid_result));
            modem_wds_route_reconcile();
            assert(wds_pending_txn == runtime_txn && wds_pdp[0].pkt_handle == 42);
            assert(!route_live && !ipa_count && !modem_status.ipv4_addr);
        }
        route_reply(QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        drop_during_install = i == 2;
        route_error = i == 1 ? EEXIST : 0;
        modem_wds_route_reconcile();
        unsigned attempts = route_installs;
        modem_wds_route_reconcile();
        assert(route_installs == attempts);
        if (i == 0) {
            assert(route_live && address.source == 0xc0000208u && address.destination == target);
            wds_pdp[0].queried = false;
            modem_wds_poll();
            route_reply(QMI_WDS_GET_RUNTIME_SETTINGS, start_ok, 7); /* Success, required IPv4 TLV omitted. */
            modem_wds_route_reconcile();
            assert(route_live && modem_status.state == MODEM_STATE_DATA_CONNECTED);
            assert(modem_status.ipv4_addr == 0xc0000208u && route_installs == attempts && !route_removals);
            wds_pdp[0].queried = false;
            modem_wds_poll();
            settings[10] = 9;
            route_reply(QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
            modem_wds_route_reconcile();
            assert(route_live && address.source == 0xc0000209u && route_removals == 1);
            lck_mtx_lock(&modem_lock);
            assert(modem_wds_request(false) == 0);
            lck_mtx_unlock(&modem_lock);
            modem_wds_route_reconcile();
            assert(!route_live && route_removals == 2);
            unsigned ipa_updates = ipa_count;
            uint16_t stop_txn = wds_pending_txn;
            static const uint8_t conflicting_stop[] = { 2,4,0,0,0,0,0, 2,4,0,1,0,70,0 };
            route_reply(QMI_WDS_STOP_NET_IF, conflicting_stop, sizeof(conflicting_stop));
            assert(wds_pending_txn == stop_txn && wds_pdp[0].pkt_handle == 42 && ipa_count == ipa_updates);
            route_reply(QMI_WDS_STOP_NET_IF, start_ok, 7);
            receive_wds(QRTR_NODE_MPSS, 7, stop_txn, QMI_WDS_STOP_NET_IF, start_ok, 7);
            assert(ipa_count == ipa_updates + 1 && !ipa_ip);
            puts("PASS: matched WDS Stop publishes one withdrawal despite a duplicate reply");
        } else {
            assert(!route_live);
            if (i == 1) {
                modem_qmi_server_cb(wds, false, 1, 1, 0, 0, 7);
                modem_wds_route_reconcile();
            }
        }
        assert(!wds_route_request.destination && !wds_pdp[0].pkt_handle);
    }
    assert(route_installs == 4 && route_removals == 3);
    puts("PASS: explicit WDS route, runtime update, Stop, rollback and stale endpoint");
}

#include "annibale-modem-wds-uim.fixture.c"

#include "annibale-modem-wds-read.fixture.c"

static void check_multi_pdp(void)
{
    static const uint8_t start_ok_42[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t start_ok_43[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 43, 0, 0, 0 };
    static const uint8_t start_ok_44[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 44, 0, 0, 0 };
    static const uint8_t bind_ok[] = { 2, 4, 0, 0, 0, 0, 0 };
    static const uint8_t bind_err[] = { 2, 4, 0, 1, 0, 14, 0 };
    static const uint8_t settings_8[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 8, 2, 0, 192 };
    static const uint8_t settings_9[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 9, 2, 0, 192 };
    static const uint8_t stop_ok[] = { 2, 4, 0, 0, 0, 0, 0 };
    static const uint8_t start_err[] = { 2, 4, 0, 1, 0, 70, 0 };
    void *ctx = (void *)(uintptr_t)SLOT_WDS;
    unsigned before;

    wds_pdp[1].profile = 6;
    wds_pdp[2].profile = 3;
    wds_pdp[1].wanted = wds_pdp[2].wanted = true;
    modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, 7);
    /* pdp_ip0: start then runtime, legacy request bytes retained by the send stub. */
    modem_wds_poll();
    assert(sent_count == 1 && sent[0] == QMI_WDS_START_NET_IF && wds_pending_mux == 0);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok_42, sizeof(start_ok_42));
    assert(wds_pdp[0].pkt_handle == 42 && !wds_pending_txn);
    modem_wds_poll();
    assert(sent_count == 2 && sent[1] == QMI_WDS_GET_RUNTIME_SETTINGS);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings_8, sizeof(settings_8));
    assert(ipa_count == 1 && ipa_ip == 0xc0000208u && ipa_pdp_count_cfg == 0);
    /* pdp_ip1: profile start, bind mux 2, runtime with handle. */
    modem_wds_poll();
    assert(sent_count == 3 && sent[2] == QMI_WDS_START_NET_IF && wds_pending_mux == 1);
    assert(sent_tlv_len == 8 && sent_tlvs[0] == 0x31 && sent_tlvs[3] == 6 && sent_tlvs[7] == 4);
    before = sent_count;
    modem_wds_poll();
    assert(sent_count == before); /* single outstanding request */
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok_43, sizeof(start_ok_43));
    assert(wds_pdp[1].pkt_handle == 43 && wds_pdp[0].pkt_handle == 42);
    modem_wds_poll();
    assert(sent[sent_count - 1] == QMI_WDS_BIND_MUX_DATA_PORT && wds_pending_mux == 1);
    assert(sent_tlv_len == 15 && sent_tlvs[11] == 0x11 && sent_tlvs[14] == 2);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_BIND_MUX_DATA_PORT, bind_ok, sizeof(bind_ok));
    assert(wds_pdp[1].bound && !wds_pending_txn);
    modem_wds_poll();
    assert(sent[sent_count - 1] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_mux == 1);
    assert(sent_tlv_len == 14 && sent_tlvs[0] == 1 && sent_tlvs[3] == 43);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings_9, sizeof(settings_9));
    assert(ipa_pdp_count_cfg == 1 && ipa_last_mux == 2 && ipa_pdp_ip == 0xc0000209u && ipa_count == 1);
    assert(modem_status.ipv4_addr == 0xc0000208u); /* pdp_ip0 publication untouched */
    /* A rejected Bind must not publish settings on another mux. */
    modem_wds_poll();
    assert(sent[sent_count - 1] == QMI_WDS_START_NET_IF && wds_pending_mux == 2);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok_44, sizeof(start_ok_44));
    modem_wds_poll();
    assert(sent[sent_count - 1] == QMI_WDS_BIND_MUX_DATA_PORT && sent_tlvs[14] == 3);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_BIND_MUX_DATA_PORT, bind_err, sizeof(bind_err));
    assert(!wds_pdp[2].bound && wds_pdp[2].failed && wds_pdp[2].queried);
    before = sent_count;
    modem_wds_poll();
    assert(sent_count == before);
    assert(!wds_pending_txn && ipa_pdp_count_cfg == 1);
    /* Stop pdp_ip1 while the pdp_ip2 handle stays held. */
    wds_pdp[1].wanted = false;
    wds_pdp[1].queried = false;
    before = sent_count;
    modem_wds_poll();
    assert(sent_count == before + 1 && sent[sent_count - 1] == QMI_WDS_STOP_NET_IF && sent_handle == 43);
    assert(wds_pending_mux == 1);
    receive_wds(0, 7, wds_pending_txn, QMI_WDS_STOP_NET_IF, stop_ok, sizeof(stop_ok));
    assert(wds_pdp[1].pkt_handle == 0 && !wds_pdp[1].bound);
    assert(ipa_pdp_count_cfg == 2 && ipa_last_mux == 2 && ipa_pdp_ip == 0);
    assert(famup_count == 2 && famup_mux == 2 && famup_ver == 6 && !famup_up);
    assert(wds_pdp[2].pkt_handle == 44 && wds_pdp[0].pkt_handle == 42);
    /* Endpoint replacement re-arms healthy PDPs but not START-failed ones. */
    wds_pdp[0].wanted = false;
    wds_pdp[3].wanted = false;
    modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, 8);
    assert(wds_pdp[2].pkt_handle == 0 && wds_pdp[0].pkt_handle == 0);
    wds_pdp[2].queried = wds_pdp[2].failed = false;
    modem_wds_poll();
    assert(sent[sent_count - 1] == QMI_WDS_START_NET_IF && wds_pending_mux == 2 && sent_tlvs[3] == 3);
    receive_wds(0, 8, wds_pending_txn, QMI_WDS_START_NET_IF, start_err, sizeof(start_err));
    assert(wds_pdp[2].failed && wds_pdp[2].queried && !wds_pending_txn);
    before = sent_count;
    modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, 9);
    modem_wds_poll();
    assert(sent_count == before);
    wds_pdp[2].queried = wds_pdp[2].failed = false; /* explicit re-arm, as IOC_POLL does */
    modem_wds_poll();
    assert(sent[sent_count - 1] == QMI_WDS_START_NET_IF && wds_pending_mux == 2);
    receive_wds(0, 9, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok_44, sizeof(start_ok_44));
    assert(wds_pdp[2].pkt_handle == 44 && !wds_pdp[2].failed);
    puts("PASS: per-mux WDS handles, bind mux routing and concurrent PDP state");
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "short-registration") == 0) {
        check_short_registration_window();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "start-reason") == 0) {
        check_start_reasons();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "route") == 0) {
        check_route_lifecycle();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "stop-log") == 0) {
        check_stop_log();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "manual") == 0) {
        check_manual();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "uim-start") == 0) {
        check_uim_loss(false);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "uim-runtime") == 0) {
        check_uim_loss(true);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "uim-late-start") == 0) {
        check_uim_late_start();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "uim-not-ready") == 0) {
        check_uim_not_ready();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "uim-active-loss") == 0) {
        check_active_uim_loss(false);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "uim-active-no-card") == 0) {
        check_active_uim_loss(true);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "endpoint") == 0) {
        check_endpoint();
        puts("PASS: WDS endpoint replacement and withdrawal");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "multi-pdp") == 0) {
        check_multi_pdp();
        return 0;
    }
    static const uint8_t start_success[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t start_failure[] = { 2, 4, 0, 1, 0, 14, 0 };
    static const uint8_t settings_success[] = { 2, 4, 0, 0, 0, 0, 0 };

    qmi_slots[SLOT_WDS].online = true;
    modem_qmi_poll_services();
    assert(sent_count == 1 && sent[0] == QMI_WDS_START_NET_IF);
    assert(wds_pending_txn == 1 && wds_pdp[0].pkt_handle == 0);
    modem_wds_receive(0x04, 1, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    modem_wds_receive(0x02, 2, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    modem_wds_receive(0x02, 1, QMI_WDS_START_NET_IF, settings_success, sizeof(settings_success));
    assert(!modem_wds_receive(0x02, 1, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)));
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 1 && wds_pending_txn == 1 && wds_pdp[0].pkt_handle == 0);

    modem_wds_receive(0x02, 1, QMI_WDS_START_NET_IF, start_failure, sizeof(start_failure));
    assert(wds_pending_txn == 0 && wds_pdp[0].pkt_handle == 0);
    modem_qmi_poll_services();
    assert(sent_count == 2 && sent[1] == QMI_WDS_START_NET_IF);

    modem_wds_receive(0x02, 2, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    assert(wds_pdp[0].pkt_handle == 42 && wds_pending_txn == 0);
    modem_qmi_poll_services();
    assert(sent_count == 3 && sent[2] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == 3);
    now = wds_pending_deadline;
    modem_qmi_poll_services();
    assert(wds_pdp[0].pkt_handle == 42 && wds_pending_txn == 0 && sent_count == 3);
    modem_qmi_poll_services();
    assert(sent_count == 3);
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 4 && sent[3] == QMI_WDS_GET_RUNTIME_SETTINGS);
    assert(!modem_wds_receive(0x02, 3, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)));
    assert(modem_wds_receive(0x02, 4, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)) ==
           QMI_WDS_GET_RUNTIME_SETTINGS);
    assert(!modem_wds_receive(0x02, 4, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)));

    wds_pdp[0].wanted = false;
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 5 && sent[4] == QMI_WDS_STOP_NET_IF && wds_pdp[0].pkt_handle == 42);
    now = wds_pending_deadline;
    modem_qmi_poll_services();
    assert(wds_pending_txn == 5 && wds_pdp[0].pkt_handle == 42 && sent_count == 5);
    wds_pdp[0].wanted = true;
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 5);
    assert(modem_wds_receive(0x02, 5, QMI_WDS_STOP_NET_IF, settings_success, sizeof(settings_success)) ==
           QMI_WDS_STOP_NET_IF);
    assert(wds_pdp[0].pkt_handle == 0);

    wds_pdp[0].wanted = true;
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 6 && sent[5] == QMI_WDS_START_NET_IF);
    now = wds_pending_deadline;
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(wds_pending_txn == 6 && sent_count == 6);
    wds_pdp[0].wanted = false;
    modem_wds_receive(0x02, 6, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    modem_qmi_poll_services();
    assert(sent_count == 7 && sent[6] == QMI_WDS_STOP_NET_IF && wds_pdp[0].pkt_handle == 42);
    assert(modem_wds_receive(0x02, 7, QMI_WDS_STOP_NET_IF, settings_success, sizeof(settings_success)) ==
           QMI_WDS_STOP_NET_IF && wds_pdp[0].pkt_handle == 0);

    modem_bb_arg = 1;
    wds_pdp[0].wanted = true;
    wds_pdp[0].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 7);

    /* Boot-selected WDS suppression survives generic polls and data preference changes. */
    modem_bb_arg = 0;
    modem_no_wds_arg = 1;
    qmi_slots[SLOT_NAS].online = true;
    modem_qmi_poll_services();
    assert(nas_count == 2 && sent_count == 7 && !wds_pending_txn);
    wds_pdp[0].pkt_handle = 42;
    modem_qmi_poll_services();
    assert(sent_count == 7); /* Runtime settings. */
    wds_pdp[0].wanted = false;
    wds_pdp[0].queried = false;
    qmi_slots[SLOT_NAS].queried = false;
    modem_qmi_poll_services();
    assert(nas_count == 4 && sent_count == 7); /* Stop. */
    check_runtime();
    puts("PASS: standalone WDS lifecycle, IPv4 publication and boot suppression");
    check_read_only_wds();
    check_wds_registration_phases();
    modem_no_wds_arg = 1;
    qmi_slots[SLOT_LOC] = (struct qmi_svc_slot){ .online = true, .queried = true };
    loc_reg_ok = true;
    modem_qmi_poll_services();
    assert(loc_starts == 0 && !loc_probe_started);
    modem_loc_probe_arg = 1;
    modem_qmi_poll_services();
    modem_qmi_poll_services();
    assert(loc_starts == 1 && loc_probe_started && loc_stop_tick == modem_tick + 600u);
    puts("PASS: automatic LOC start is opt-in and bounded");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", str(ANN), "-I", str(Path(__file__).parent),
                    str(source), "-o", str(exe)], check=True)
    modes = [sys.argv[1:]] if len(sys.argv) > 1 else [
        [], ["endpoint"], ["multi-pdp"], ["uim-start"], ["uim-runtime"], ["uim-late-start"], ["uim-not-ready"], ["uim-active-loss"], ["uim-active-no-card"], ["manual"], ["stop-log"], ["route"],
    ]
    for mode in modes:
        if mode == ["stop-log"]:
            output = subprocess.check_output([str(exe), *mode], text=True)
            wds_log = [line for line in output.splitlines() if line.startswith("annibale-modem: WDS ")]
            assert wds_log == [
                "annibale-modem: WDS response timeout msg=0x21 txn=1 node=0 port=7",
                "annibale-modem: WDS Stop reply node=0 port=7 txn=1 result=0 error=0",
                "annibale-modem: WDS Stop reply node=0 port=7 txn=2 result=1 error=14",
                "annibale-modem: WDS endpoint lost node=0 port=7 txn=3",
            ], wds_log
            print("PASS: WDS Stop result, timeout, and endpoint loss logs")
        else:
            subprocess.run([str(exe), *mode], check=True)
    reasons = subprocess.run([str(exe), "start-reason"], check=True, capture_output=True, text=True).stdout
    expected = [
        "absent verbose=absent", "4660 verbose=6/-2", "malformed verbose=absent",
        "absent verbose=malformed", "absent verbose=absent",
    ]
    actual = [line.split("call_end=", 1)[1] for line in reasons.splitlines() if "WDS Start reason" in line]
    assert actual == expected, actual
    print(reasons, end="")
    subprocess.run([str(exe), "short-registration"], check=True)
