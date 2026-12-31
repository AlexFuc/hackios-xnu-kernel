#!/usr/bin/env python3
"""Host test of the bridge's shared QRTR ports (annibale_bb_qmux.h, "Shared ports").

Part one drives the portable core in C11 and C++17: transaction rewrite, response routing, indication fan-out, release,
eviction and MPSS restart. Part two compiles the worker-thread side of iokit/Kernel/AnnibaleBaseband.cpp (bb_host_qmux,
annibale_bb_poll, the two QRTR receive callbacks, annibale_bb_modem_reset, the report and status, and AnnibaleBasebandPolicy.inc)
against a fake QRTR router and checks which ports open, close and carry each request, the answers given for requests the modem
leaves unanswered, the NAS usage preference after registration and the messages printed when the MPSS stops. Both run with ASan
and UBSan.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"
SYS = ROOT / "xnu/files/bsd/sys"
IOKIT = ROOT / "xnu/files/iokit/Kernel"

COMMON = r'''
static uint32_t ctl_request(uint8_t *f, uint32_t txn, uint32_t id, const uint8_t *tlvs, uint32_t tlen) {
    uint32_t n = BBQ_HDR + BBQ_CTL_HDR + tlen;
    f[0] = 1; bbq_wr16(f + 1, n - 1); f[3] = 0; f[4] = 0; f[5] = 0;
    f[6] = 0; f[7] = (uint8_t)txn; bbq_wr16(f + 8, id); bbq_wr16(f + 10, tlen);
    memcpy(f + 12, tlvs, tlen);
    return n;
}
static uint32_t get_client(uint8_t *f, uint8_t service) {
    uint8_t t[4] = { 0x01, 1, 0, service };
    return ctl_request(f, 1, BBQ_CTL_GET_CLIENT_ID, t, 4);
}
static uint32_t release_client(uint8_t *f, uint8_t service, uint8_t cid) {
    uint8_t t[5] = { 0x01, 2, 0, service, cid };
    return ctl_request(f, 2, BBQ_CTL_RELEASE_CLIENT_ID, t, 5);
}
static uint32_t qmi_request(uint8_t *f, uint8_t service, uint8_t cid, uint32_t txn, uint32_t msg) {
    const uint8_t tlv[4] = { 0x10, 1, 0, 0x55 };
    uint32_t n = BBQ_HDR + BBQ_SDU_HDR + sizeof(tlv);
    f[0] = 1; bbq_wr16(f + 1, n - 1); f[3] = 0; f[4] = service; f[5] = cid;
    f[6] = BBQ_REQUEST; bbq_wr16(f + 7, txn); bbq_wr16(f + 9, msg); bbq_wr16(f + 11, sizeof(tlv));
    memcpy(f + 13, tlv, sizeof(tlv));
    return n;
}
/* A modem message: a response carries the success result TLV, an indication one TLV of its own. */
static uint32_t modem_sdu(uint8_t *s, uint8_t type, uint32_t txn, uint32_t msg) {
    s[0] = type; bbq_wr16(s + 1, txn); bbq_wr16(s + 3, msg); bbq_wr16(s + 5, 7);
    const uint8_t result[7] = { 0x02, 4, 0, 0, 0, 0, 0 }, ind[7] = { 0x11, 4, 0, 1, 2, 3, 4 };
    memcpy(s + 7, type == BBQ_RESPONSE ? result : ind, 7);
    return 14;
}
'''

CORE = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "annibale_bb_qmux.h"
''' + COMMON + r'''
/* WDS, NAS and UIM at node 0 */
static uint64_t nas_generation = 1;
static uint64_t find_server(void *ctx, uint32_t service, uint32_t *node, uint32_t *port) {
    (void)ctx;
    switch (service) {
    case 0x01: *node = 0; *port = 40; return 1;
    case 0x03: *node = 0; *port = 41; return nas_generation;
    case 0x04: *node = 0; *port = 43; return 1;
    case 0x0b: *node = 0; *port = 42; return 1;
    default: return 0;
    }
}

static uint8_t out[4096];
#define NAS_CLIENTS 19u

struct client { int slot; unsigned channel; uint8_t cid; uint64_t generation; };

static struct client open_client(struct bbq_bridge *b, unsigned channel, uint8_t service) {
    uint8_t f[32];
    struct bbq_result r = bbq_host(b, channel, f, get_client(f, service), out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot >= 0 && bbq_rd16(out + 17) == 0);
    struct client c = { r.slot, channel, r.cid, b->client[r.slot].generation };
    return c;
}
static void close_client(struct bbq_bridge *b, const struct client *c, uint8_t service) {
    uint8_t f[32];
    struct bbq_result r = bbq_host(b, c->channel, f, release_client(f, service, c->cid), out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot == c->slot && bbq_rd16(out + 17) == 0);
}
/* The request the client queues, then what the worker thread does before sending it on the shared port. */
static uint32_t send_request(struct bbq_bridge *b, const struct client *c, uint32_t txn) {
    uint8_t f[64];
    struct bbq_result r = bbq_host(b, c->channel, f, qmi_request(f, 0x03, c->cid, txn, 0x4d), out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == c->slot && r.node == 0 && r.port == 41);
    return bbq_mux_track(b, (unsigned)c->slot, c->generation, txn, 0x4d);
}
/* Frames for one modem message on the shared port; *got receives the slots in order. */
static unsigned receive(struct bbq_bridge *b, uint32_t port, const uint8_t *sdu, uint32_t n, int *got, uint8_t *txns) {
    unsigned count = 0, next = 0;
    for (;;) {
        struct bbq_result r = bbq_mux_modem(b, 0, 0, port, sdu, n, &next, out, sizeof out);
        if (r.action != BBQ_REPLY) break;
        assert(r.len == BBQ_HDR + n && out[0] == 1 && bbq_rd16(out + 1) + 1u == r.len && out[3] == 0x80);
        assert(out[4] == 0x03 && out[5] == r.cid && b->client[r.slot].cid == r.cid && b->client[r.slot].channel == r.channel);
        assert(memcmp(out + BBQ_HDR + 3, sdu + 3, n - 3) == 0 && out[BBQ_HDR] == sdu[0]);
        got[count] = r.slot;
        txns[count++] = (uint8_t)bbq_rd16(out + BBQ_HDR + 1);
    }
    return count;
}

static void test_table(void) {
    assert(bbq_mux_index(0x03) == 0 && bbq_mux_service(0) == 0x03);
    /* WDS and QOS own a PDP or QoS context per client; UIM stays per client too */
    assert(bbq_mux_index(0x01) < 0 && bbq_mux_index(0x04) < 0 && bbq_mux_index(0x0b) < 0 && bbq_mux_index(0) < 0);
    assert(bbq_mux_index(0xe2) < 0 && bbq_mux_service(BBQ_MUX_SERVICES) == 0);
}

static void test_shared_nas(void) {
    struct bbq_bridge b;
    struct client nas[NAS_CLIENTS];
    uint32_t bridge_txn[NAS_CLIENTS];
    uint8_t s[64], txns[BBQ_MAX_CLIENTS];
    int got[BBQ_MAX_CLIENTS];

    bbq_init(&b, find_server, (void *)0);
    for (unsigned i = 0; i < NAS_CLIENTS; i++) nas[i] = open_client(&b, i < 10 ? 0 : 1, 0x03);
    struct client wds = open_client(&b, 0, 0x01), uim = open_client(&b, 1, 0x0b);
    assert(bbq_mux_idle(&b, 0) == 0);

    /* every client uses one of three transactions; on the shared port each request gets its own */
    for (unsigned i = 0; i < NAS_CLIENTS; i++) {
        bridge_txn[i] = send_request(&b, &nas[i], i % 3 + 1);
        assert(bridge_txn[i] != 0);
        for (unsigned j = 0; j < i; j++) assert(bridge_txn[j] != bridge_txn[i]);
    }
    assert(b.mux[0].waiting == NAS_CLIENTS);
    /* WDS and UIM forward on their own ports and are not tracked */
    { uint8_t f[64];
      struct bbq_result r = bbq_host(&b, 0, f, qmi_request(f, 0x01, wds.cid, 9, 0x22), out, sizeof out);
      assert(r.action == BBQ_FORWARD && r.slot == wds.slot && r.port == 40);
      assert(bbq_mux_track(&b, (unsigned)wds.slot, wds.generation, 9, 0x22) == 0);
      r = bbq_host(&b, 1, f, qmi_request(f, 0x0b, uim.cid, 11, 0x2f), out, sizeof out);
      assert(r.action == BBQ_FORWARD && r.slot == uim.slot && r.port == 42);
      assert(bbq_mux_track(&b, (unsigned)uim.slot, uim.generation, 11, 0x2f) == 0);
      assert(b.mux[0].waiting == NAS_CLIENTS);
      uint32_t n = modem_sdu(s, BBQ_RESPONSE, 9, 0x22);
      r = bbq_modem(&b, (unsigned)wds.slot, 0, 40, s, n, out, sizeof out);
      assert(r.action == BBQ_REPLY && out[4] == 0x01 && out[5] == wds.cid && bbq_rd16(out + 7) == 9); }

    /* the responses, last first: each reaches its own client with the client's transaction and nothing else */
    for (unsigned k = NAS_CLIENTS; k-- > 0;) {
        uint32_t n = modem_sdu(s, BBQ_RESPONSE, bridge_txn[k], 0x4d);
        assert(receive(&b, 41, s, n, got, txns) == 1 && got[0] == nas[k].slot && txns[0] == k % 3 + 1);
    }
    assert(b.mux[0].waiting == 0 && b.mux[0].answered == NAS_CLIENTS && b.mux[0].dropped == 0);
    /* the same response again, and one nobody asked for: dropped and counted */
    { uint32_t n = modem_sdu(s, BBQ_RESPONSE, bridge_txn[0], 0x4d);
      assert(receive(&b, 41, s, n, got, txns) == 0);
      n = modem_sdu(s, BBQ_RESPONSE, 0x7777, 0x4d);
      assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 2); }

    /* an indication reaches every open NAS client once, on its channel under its cid, and no WDS or UIM client */
    { uint32_t n = modem_sdu(s, BBQ_INDICATION, 0, 0x51);
      unsigned count = receive(&b, 41, s, n, got, txns);
      assert(count == NAS_CLIENTS && b.mux[0].indications == 1);
      for (unsigned i = 0; i < NAS_CLIENTS; i++) {
          unsigned seen = 0;
          for (unsigned j = 0; j < count; j++) seen += got[j] == nas[i].slot;
          assert(seen == 1 && txns[i] == 0);
      }
      for (unsigned j = 0; j < count; j++) assert(got[j] != wds.slot && got[j] != uim.slot);
      /* from anywhere but the NAS server: nobody takes it */
      uint32_t dropped = b.dropped;
      assert(receive(&b, 40, s, n, got, txns) == 0 && b.dropped == dropped + 1);
      /* malformed: a bad TLV length or a request */
      s[5]++; assert(receive(&b, 41, s, n, got, txns) == 0); s[5]--;
      s[0] = BBQ_REQUEST; assert(receive(&b, 41, s, n, got, txns) == 0); s[0] = BBQ_INDICATION;
      assert(b.dropped == dropped + 3); }

    /* a client released with a request in flight: its entry goes, the late response is dropped, the others still answer */
    { uint32_t mine = send_request(&b, &nas[12], 5), other = send_request(&b, &nas[3], 5);
      assert(b.mux[0].waiting == 2);
      close_client(&b, &nas[12], 0x03);
      assert(b.client[nas[12].slot].state == BBQ_CLOSING && b.mux[0].waiting == 1);
      uint32_t n = modem_sdu(s, BBQ_RESPONSE, mine, 0x4d);
      assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 3);
      n = modem_sdu(s, BBQ_INDICATION, 0, 0x51);
      assert(receive(&b, 41, s, n, got, txns) == NAS_CLIENTS - 1);
      for (unsigned j = 0; j < NAS_CLIENTS - 1; j++) assert(got[j] != nas[12].slot);
      /* the freed slot goes to a new NAS client: the old transaction still finds nothing */
      bbq_slot_free(&b, (unsigned)nas[12].slot);
      nas[12] = open_client(&b, 1, 0x03);
      n = modem_sdu(s, BBQ_RESPONSE, mine, 0x4d);
      assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 4);
      n = modem_sdu(s, BBQ_RESPONSE, other, 0x4d);
      assert(receive(&b, 41, s, n, got, txns) == 1 && got[0] == nas[3].slot && txns[0] == 5); }

    /* a request that did not leave frees its entry */
    { uint32_t t = send_request(&b, &nas[0], 6);
      bbq_mux_untrack(&b, 0, t);
      assert(b.mux[0].waiting == 0);
      uint32_t n = modem_sdu(s, BBQ_RESPONSE, t, 0x4d);
      assert(receive(&b, 41, s, n, got, txns) == 0); }

    /* a request queued by a client that has gone since is not tracked */
    { assert(bbq_mux_track(&b, (unsigned)nas[0].slot, nas[0].generation + 1000, 1, 0x4d) == 0); }

    /* the shared port stays while any NAS client is open; CLOSING ones do not hold it */
    for (unsigned i = 0; i + 1 < NAS_CLIENTS; i++) {
        close_client(&b, &nas[i], 0x03);
        assert(bbq_mux_idle(&b, 0) == 0);
    }
    close_client(&b, &nas[NAS_CLIENTS - 1], 0x03);
    assert(bbq_mux_idle(&b, 0) == 1);
    bbq_mux_closed(&b, 0);
    struct client again = open_client(&b, 0, 0x03);
    assert(bbq_mux_idle(&b, 0) == 0 && again.slot >= 0);
}

static void test_restart(void) {
    struct bbq_bridge b;
    uint8_t s[64], txns[BBQ_MAX_CLIENTS];
    int got[BBQ_MAX_CLIENTS];

    bbq_init(&b, find_server, (void *)0);
    struct client a = open_client(&b, 0, 0x03), c = open_client(&b, 1, 0x03);
    uint32_t ta = send_request(&b, &a, 1), tc = send_request(&b, &c, 2);
    assert(ta && tc && b.mux[0].waiting == 2);
    uint32_t n = bbq_restart(&b, out, sizeof out);
    assert(n == 12 && bbq_rd16(out + 8) == BBQ_CTL_SYNC);
    assert(b.mux[0].waiting == 0 && b.mux[0].reopen == 1);
    /* a client that registers again before the next poll does not keep the old port */
    struct client fresh = open_client(&b, 0, 0x03);
    assert(bbq_mux_idle(&b, 0) == 1);
    bbq_mux_closed(&b, 0);
    assert(b.mux[0].reopen == 0 && bbq_mux_idle(&b, 0) == 0);
    n = modem_sdu(s, BBQ_RESPONSE, ta, 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 1);
    uint32_t tf = send_request(&b, &fresh, 3);
    n = modem_sdu(s, BBQ_RESPONSE, tf, 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 1 && got[0] == fresh.slot && txns[0] == 3);

    /* the NAS server changes: the response from the old one is dropped, the client revoked */
    uint32_t tg = send_request(&b, &fresh, 4);
    nas_generation++;
    n = modem_sdu(s, BBQ_RESPONSE, tg, 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 2 && b.mux[0].waiting == 0);
    assert(bbq_revoke_stale(&b, (unsigned)fresh.slot, out, sizeof out).action == BBQ_REPLY);
    assert(bbq_mux_idle(&b, 0) == 1);
    nas_generation--;
}

static void test_table_full(void) {
    struct bbq_bridge b;
    uint32_t t[BBQ_MUX_PENDING + 1];
    uint8_t s[64], txns[BBQ_MAX_CLIENTS];
    int got[BBQ_MAX_CLIENTS];

    bbq_init(&b, find_server, (void *)0);
    struct client a = open_client(&b, 0, 0x03);
    for (unsigned i = 0; i < BBQ_MUX_PENDING; i++) {
        t[i] = bbq_mux_track(&b, (unsigned)a.slot, a.generation, i, 0x4d);
        assert(t[i] == i + 1);
    }
    assert(b.mux[0].waiting == BBQ_MUX_PENDING && b.mux[0].evicted == 0);
    /* one more gives up the oldest request */
    t[BBQ_MUX_PENDING] = bbq_mux_track(&b, (unsigned)a.slot, a.generation, 0x200, 0x4d);
    assert(t[BBQ_MUX_PENDING] == BBQ_MUX_PENDING + 1 && b.mux[0].evicted == 1 && b.mux[0].waiting == BBQ_MUX_PENDING);
    uint32_t n = modem_sdu(s, BBQ_RESPONSE, t[0], 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 1);
    n = modem_sdu(s, BBQ_RESPONSE, t[1], 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 1 && txns[0] == 1);
    /* the answered entry is taken first; when the table is full again the oldest in flight (sent third) is given up */
    assert(bbq_mux_track(&b, (unsigned)a.slot, a.generation, 0x201, 0x4d) == BBQ_MUX_PENDING + 2 && b.mux[0].evicted == 1);
    assert(bbq_mux_track(&b, (unsigned)a.slot, a.generation, 0x202, 0x4d) == BBQ_MUX_PENDING + 3 && b.mux[0].evicted == 2);
    n = modem_sdu(s, BBQ_RESPONSE, 3, 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 0 && b.mux[0].dropped == 2);
    n = modem_sdu(s, BBQ_RESPONSE, 4, 0x4d);
    assert(receive(&b, 41, s, n, got, txns) == 1 && txns[0] == 3);
    /* a closed port gives up what was in flight on it */
    uint32_t waiting = b.mux[0].waiting;
    bbq_mux_closed(&b, 0);
    assert(b.mux[0].waiting == 0 && b.mux[0].evicted == 2 + waiting);

    /* transactions wrap past 65535 to 1, never 0, and skip one in flight */
    bbq_init(&b, find_server, (void *)0);
    a = open_client(&b, 0, 0x03);
    b.mux[0].next_txn = 1;
    assert(bbq_mux_track(&b, (unsigned)a.slot, a.generation, 7, 0x4d) == 2);
    b.mux[0].next_txn = 0xfffe;
    assert(bbq_mux_track(&b, (unsigned)a.slot, a.generation, 7, 0x4d) == 0xffff);
    assert(bbq_mux_track(&b, (unsigned)a.slot, a.generation, 7, 0x4d) == 1);
    assert(bbq_mux_track(&b, (unsigned)a.slot, a.generation, 7, 0x4d) == 3);
}

int main(void) {
    test_table();
    test_shared_nas();
    test_restart();
    test_table_full();
    /* NAS Register Indications: every 0 becomes 1, other messages, services and wider TLVs are left alone */
    {
        uint8_t reg[BBQ_SDU_HDR + 13] = { BBQ_REQUEST, 9, 0, 0x03, 0, 13, 0,
                                          0x13, 1, 0, 0, 0x18, 1, 0, 1, 0x50, 2, 0, 0, 0 };
        assert(bbq_mux_keep_indications(0x03, reg, sizeof(reg)) == 1);
        assert(reg[BBQ_SDU_HDR + 3] == 1 && reg[BBQ_SDU_HDR + 7] == 1 && reg[BBQ_SDU_HDR + 11] == 0 && reg[BBQ_SDU_HDR + 12] == 0);
        reg[BBQ_SDU_HDR + 3] = 0;
        assert(bbq_mux_keep_indications(0x02, reg, sizeof(reg)) == 0 && reg[BBQ_SDU_HDR + 3] == 0);
        reg[3] = 0x02;
        assert(bbq_mux_keep_indications(0x03, reg, sizeof(reg)) == 0 && reg[BBQ_SDU_HDR + 3] == 0);
        reg[3] = 0x03; reg[0] = BBQ_RESPONSE;
        assert(bbq_mux_keep_indications(0x03, reg, sizeof(reg)) == 0);
        reg[0] = BBQ_REQUEST; reg[5] = 14;
        assert(bbq_mux_keep_indications(0x03, reg, sizeof(reg)) == 0);
    }
    /* QOS BIND_DATA_PORT (0x04/0x002b): append TLV 0x10 ep_id={4,1} when TLV 0x11 mux_id is sent alone */
    {
        struct bbq_bridge b;
        bbq_init(&b, find_server, (void *)0);
        struct client qos = open_client(&b, 0, BBQ_SERVICE_QOS);
        uint8_t bind[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, BBQ_SERVICE_QOS, qos.cid,
            BBQ_REQUEST, 5, 0, 0x2b, 0, 4, 0,
            0x11, 1, 0, 2,
        };
        struct bbq_result r = bbq_host(&b, 0, bind, sizeof(bind), out, sizeof(out));
        assert(r.action == BBQ_FORWARD && r.rewritten == 1 && r.port == 43 && r.len == BBQ_SDU_HDR + 15u);
        const uint8_t *sdu = out + BBQ_HDR;
        assert(bbq_rd16(sdu + 3) == BBQ_QOS_BIND_DATA_PORT && bbq_rd16(sdu + 5) == 15u);
        uint32_t vlen = 0;
        const uint8_t *ep = bbq_tlv(sdu + BBQ_SDU_HDR, 15u, 0x10u, &vlen);
        assert(ep != NULL && vlen == 8u && bbq_rd32(ep) == 4u && bbq_rd32(ep + 4) == 1u);
        const uint8_t *mux = bbq_tlv(sdu + BBQ_SDU_HDR, 15u, 0x11u, &vlen);
        assert(mux != NULL && vlen == 1u && mux[0] == 2u);
    }
    puts("bb shared port core: PASS");
    return 0;
}
'''

KERNEL_STUBS = r'''
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
extern "C" {
#include "annibale_qrtr.h"
}
#include "annibale_bb_board.h"
#include "annibale_bb_qmux.h"
#include "annibale_bb_imsa_observe.h"
#include "annibale_bb_wms_observe.h"
#include "annibale_bb_nas_observe.h"
#include "annibale_bb_waffle_ims.h"
#include "annibale_bb_wms_binding.h"
#include "annibale_bb_activation.h"
#include "annibale_bb_sahara.h"
using IOReturn = int;
using io_user_reference_t = uint64_t;
using OSAsyncReference64 = io_user_reference_t[8];
using thread_call_t = void *;
struct IOMemoryDescriptor;
struct IOLock { int unused; };
static bool locked;
static void IOLockLock(IOLock *) { assert(!locked); locked = true; }
static void IOLockUnlock(IOLock *) { assert(locked); locked = false; }
static void IOLockWakeup(IOLock *, void *, bool) { assert(locked); }
static void thread_call_enter(thread_call_t) { assert(locked); }
static bool fail_alloc_once, fail_open_once;
static void *IOMallocData(size_t n) {
    if (fail_alloc_once) { fail_alloc_once = false; return NULL; }
    return malloc(n);
}
static void IOFreeData(void *p, size_t) { free(p); }
static std::string logged;
static void IOLog(const char *format, ...) {
    char line[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    logged += line;
}
static uint32_t bb_exec_stage;
#include "annibale-bb-startup.inc"
/* The clock: nanoseconds the test moves on by hand. */
constexpr uint32_t kSecondScale = 1000000000u;
static uint64_t now_abs = 1000000000u;     /* never 0, as on the device */
static uint64_t mach_absolute_time() { return now_abs; }
static void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs; }   /* the clock counts nanoseconds */
static void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline) { *deadline = now_abs + (uint64_t)interval * scale; }

/* The router: ports of node 1; the test hands the modem's messages to a port's receive callback. */
struct annibale_qrtr_port { annibale_qrtr_receive_t receive; void *context; bool open; };
static annibale_qrtr_port ports[256];
static unsigned opens, closes, sends, send_attempts;
static int send_error;
struct sent_t { annibale_qrtr_port *port; uint32_t node, to, len; uint8_t data[96]; };
static sent_t sent[1024];
static annibale_qrtr_port *fake_open(annibale_qrtr_receive_t receive, annibale_qrtr_server_t, void *context) {
    assert(!locked && opens < 256);
    if (fail_open_once) { fail_open_once = false; return NULL; }
    ports[opens] = { receive, context, true };
    return &ports[opens++];
}
static int fake_send(annibale_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length) {
    assert(!locked && port->open && length <= sizeof(sent[0].data) && sends < 1024);
    ++send_attempts;
    if (send_error != 0) return send_error;
    sent[sends].port = port; sent[sends].node = node; sent[sends].to = to; sent[sends].len = (uint32_t)length;
    memcpy(sent[sends++].data, data, length);
    return 0;
}
static int fake_lookup(annibale_qrtr_port *, uint32_t, uint32_t, uint32_t) { return 0; }
static void fake_close(annibale_qrtr_port *port) { assert(!locked && port->open); port->open = false; ++closes; }
extern "C" const struct annibale_qrtr_ops annibale_qrtr = { fake_open, fake_send, fake_lookup, fake_close };
/* WDS, DMS, NAS and UIM of the MPSS */
static uint64_t mpss_generation = 1;
static bool imsa_available, telephony_available;
extern "C" uint64_t annibale_qrtr_mpss_server_find(uint32_t service, uint32_t *node, uint32_t *port) {
    if (missing_service && service == missing_service) return 0;
    switch (service) {
    case 0x01: *node = 0; *port = 40; return mpss_generation;
    case 0x02: *node = 0; *port = 46; return mpss_generation;
    case 0x03: *node = 0; *port = 41; return mpss_generation;
    case 0x0b: *node = 0; *port = 42; return mpss_generation;
    case BBQ_SERVICE_DPM: *node = 0; *port = 43; return mpss_generation;
    case BBQ_SERVICE_WDA: *node = 0; *port = 44; return mpss_generation;
    case 0x22: *node = 0; *port = 45; return mpss_generation;
    // Keep the original observer fixture's endpoint, and the generic fixture's separate endpoint.
    case BB_IMSA_SERVICE:
        if (telephony_available) { *node = 0; *port = 60 + service; return mpss_generation; }
        if (imsa_available) { *node = 0; *port = 47; return mpss_generation; }
        return 0;
    // Public QMI service IDs, fake in-memory endpoints only; no real modem API.
    case 0x05: case 0x09: case 0x12: case 0x14: case 0x28:
        if (!telephony_available) return 0;
        *node = 0; *port = 60 + service; return mpss_generation;
    default: return 0;
    }
}
static unsigned modem_kicks;
extern "C" void annibale_modem_kick(void) { modem_kicks++; }
'''

KERNEL_CASES = COMMON + r'''
static IOLock lock_object;
static bool waffle_stub = false;
extern "C" bool annibale_platform_is_waffle(void) { return waffle_stub; }
static bool ipa_ready_stub = true;
extern "C" bool annibale_ipa_data_ready(void) { return ipa_ready_stub; }
static unsigned pds_wanted_calls;
static int pds_wanted_last_active = -1;
static uint32_t pds_wanted_last_interval;
extern "C" void annibale_pds_set_wanted(int active, uint32_t interval_ms) {
    pds_wanted_calls++;
    pds_wanted_last_active = active;
    pds_wanted_last_interval = interval_ms;
}
static struct {
    unsigned v4_calls, fam_calls;
    uint8_t last_mux, last_ver;
    uint32_t last_ip, last_mtu;
    bool last_up;
} ipa_stub;
extern "C" void annibale_ipa_configure_pdp(uint8_t mux, uint32_t ip, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t mtu) {
    ipa_stub.v4_calls++; ipa_stub.last_mux = mux; ipa_stub.last_ip = ip; ipa_stub.last_mtu = mtu;
}
extern "C" void annibale_ipa_set_pdp_family_up(uint8_t mux, uint8_t ver, bool up, uint32_t mtu) {
    ipa_stub.fam_calls++; ipa_stub.last_mux = mux; ipa_stub.last_ver = ver; ipa_stub.last_up = up; ipa_stub.last_mtu = mtu;
}
extern "C" bool annibale_qmi_wds_parse_runtime(const uint8_t *tlvs, size_t len, uint32_t *ip, uint32_t *, uint32_t *,
                                                uint32_t *, uint32_t *, uint32_t *mtu) {
    uint32_t vlen = 0;
    const uint8_t *v = bbq_tlv(tlvs, (uint32_t)len, 0x1eu, &vlen);
    if (!v || vlen != 4u || bbq_rd32(v) == 0) return false;
    if (ip) *ip = bbq_rd32(v);
    v = bbq_tlv(tlvs, (uint32_t)len, 0x29u, &vlen);
    if (mtu && v && vlen == 4u) *mtu = bbq_rd32(v);
    return true;
}

struct got_t { unsigned channel; uint8_t service, cid, type; uint16_t txn, message, err; };
/* Every frame queued for the host on both QMUX channels, oldest first. */
static unsigned drain(got_t *got) {
    unsigned n = 0;
    IOLockLock(bb_lock);
    for (unsigned q = 0; q < 2; q++) {
        uint32_t channel = q == 0 ? BBB_QMUX1 : BBB_QMUX2;
        while (bb_frame_ready(channel)) {
            bb_frame f = bb_pop(channel);
            assert(f.len >= BBQ_HDR + BBQ_CTL_HDR && n < 128);
            got[n].channel = q; got[n].service = f.data[4]; got[n].cid = f.data[5]; got[n].type = f.data[6];
            got[n].txn = (uint16_t)(f.data[4] == 0 ? f.data[7] : bbq_rd16(f.data + 7));
            got[n].message = (uint16_t)(f.data[4] == 0 ? bbq_rd16(f.data + 8) : bbq_rd16(f.data + 9));
            got[n].err = 0xffffu;
            if (f.data[4] != 0 && f.data[6] == BBQ_RESPONSE && f.len >= BBQ_HDR + BBQ_SDU_HDR + 7u) {
                uint32_t rlen = 0;
                const uint8_t *rv = bbq_tlv(f.data + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(f.data + 11), 0x02u, &rlen);
                if (rv && rlen == 4u) got[n].err = (uint16_t)bbq_rd16(rv + 2);
            }
            n++;
            IOFreeData(f.data, f.len);
        }
    }
    IOLockUnlock(bb_lock);
    return n;
}
static bool drain_one_raw(unsigned q, uint8_t *buf, uint32_t room, uint32_t *len_out) {
    bool ok = false;
    IOLockLock(bb_lock);
    uint32_t channel = q == 0 ? BBB_QMUX1 : BBB_QMUX2;
    if (bb_frame_ready(channel)) {
        bb_frame f = bb_pop(channel);
        assert(f.len <= room);
        memcpy(buf, f.data, f.len);
        *len_out = f.len;
        IOFreeData(f.data, f.len);
        ok = true;
    }
    IOLockUnlock(bb_lock);
    return ok;
}
static void host(unsigned q, const uint8_t *f, uint32_t n) {
    IOLockLock(bb_lock);
    bb_host_qmux(q == 0 ? BBB_QMUX1 : BBB_QMUX2, f, n);
    IOLockUnlock(bb_lock);
}
struct client { unsigned channel; uint8_t service, cid; };
static client open_client(unsigned q, uint8_t service) {
    uint8_t f[32]; got_t got[128];
    host(q, f, get_client(f, service));
    assert(drain(got) == 1 && got[0].service == 0 && got[0].message == BBQ_CTL_GET_CLIENT_ID && got[0].channel == q);
    IOLockLock(bb_lock);
    int slot = -1;
    for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
        const bbq_client &c = bb_qmux.client[i];
        if (c.state == BBQ_OPEN && c.channel == q && c.service == service && c.cid == bb_qmux.last_cid[q][service]) slot = (int)i;
    }
    IOLockUnlock(bb_lock);
    assert(slot >= 0);
    return { q, service, bb_qmux.client[slot].cid };
}
static void close_client(const client &c) {
    uint8_t f[32]; got_t got[128];
    host(c.channel, f, release_client(f, c.service, c.cid));
    assert(drain(got) == 1 && got[0].message == BBQ_CTL_RELEASE_CLIENT_ID);
}
static void request(const client &c, uint32_t txn) {
    uint8_t f[64];
    host(c.channel, f, qmi_request(f, c.service, c.cid, txn, 0x4d));
}
static void deliver(annibale_qrtr_port *port, uint32_t from, uint8_t type, uint32_t txn, uint16_t reply_msg = 0x4d) {
    uint8_t s[64];
    uint32_t n = modem_sdu(s, type, txn, type == BBQ_RESPONSE ? reply_msg : 0x51);
    port->receive(port->context, 0, from, s, n);
}
static std::string status() {
    char text[512];
    int n = annibale_bb_sahara_status(text, sizeof(text));
    assert(n > 0 && (size_t)n < sizeof(text));
    return text;
}

static void radio_diagnostics() {
    uint8_t signal[] = {BBQ_RESPONSE, 14,0, 0x4f,0, 23,0,
                        2,4,0,0,0,0,0, 0x14,6,0,0,0,0xa6,0xff,0,0, 0x17,4,0,0x9c,0xff,0,0};
    uint8_t voice[] = {BBQ_INDICATION, 2,0, 0x2e,0, 19,0,
                       1,8,0,1,7,9,0,1,4,0,0, 0x10,5,0,'P','H','O','N','E'};
    IOLockLock(bb_lock);
    size_t start = logged.size();
    bb_trace("modem", 1, 3, 7, signal, sizeof(signal));
    assert(logged.find("NAS signal", start) == std::string::npos);
    bb_radio_diag_arg = 1;
    bb_trace("modem-tx", 1, 3, 7, signal, sizeof(signal));
    signal[10] = 1;
    bb_trace("modem", 1, 3, 7, signal, sizeof(signal));
    signal[10] = 0;
    bb_trace("modem", 1, 3, 7, signal, sizeof(signal) - 1);
    assert(logged.find("NAS signal", start) == std::string::npos);
    bb_trace("modem", 1, 3, 7, signal, sizeof(signal));
    assert(logged.find("NAS signal ch=1 cid=7 txn=14 lte=1 lte_rsrp=-90 nr=1 nr_rsrp=-100", start) != std::string::npos);

    voice[19] = 6;  /* a truncated optional TLV after valid call info */
    bb_trace("modem", 1, 9, 1, voice, sizeof(voice));
    assert(logged.find("VOICE status", start) == std::string::npos);
    voice[19] = 5;
    bb_trace_lines = BB_TRACE_BUDGET;
    bb_trace("modem", 1, 9, 1, voice, sizeof(voice));
    assert(logged.find("VOICE status ch=1 cid=1 txn=2 call=7 state=9 type=0 direction=1 mode=4", start) != std::string::npos);
    assert(logged.find("PHONE", start) == std::string::npos);
    bb_radio_diag_arg = 0;
    IOLockUnlock(bb_lock);
}

/* Existing WMS messages only: fake endpoint and inert zero-body frame.
 * No call/message recipient, content, phone, or network is used. */
static void wms_observation() {
    got_t got[128];
    uint8_t f[80], raw[80]; uint32_t raw_len=0;
    annibale_bb_modem_reset(); (void)drain(got); annibale_bb_poll(); (void)drain(got);
    waffle_stub=true; telephony_available=true;
    client a=open_client(0,BB_WMS_SERVICE), b=open_client(1,BB_WMS_SERVICE);
    struct bb_wms_assoc_totals assoc_before[4];memcpy(assoc_before,bb_wms_assoc_totals,sizeof(assoc_before));
    uint32_t before[2][BB_WMS_COUNT], ctl_before[2][BB_WMS_CTL_COUNT];
    memcpy(before,bb_wms_events,sizeof(before));
    memcpy(ctl_before,bb_wms_controls,sizeof(ctl_before));
    auto controls=[&](unsigned ch,enum bb_wms_ctl_event e) { return bb_wms_controls[ch][e]-ctl_before[ch][e]; };
    auto counts=[&](unsigned ch,enum bb_wms_event e) { return bb_wms_events[ch][e]-before[ch][e]; };
    auto request=[&](const client &c,uint16_t txn,uint16_t msg,const uint8_t *tlv,unsigned len) {
        f[0]=1; bbq_wr16(f+1,BBQ_HDR+BBQ_SDU_HDR+len-1u); f[3]=0;f[4]=c.service;f[5]=c.cid;
        f[BBQ_HDR]=BBQ_REQUEST; bbq_wr16(f+BBQ_HDR+1,txn); bbq_wr16(f+BBQ_HDR+3,msg);
        bbq_wr16(f+BBQ_HDR+5,len); if(len)memcpy(f+BBQ_HDR+BBQ_SDU_HDR,tlv,len);
        unsigned sb=sends;
        host(c.channel,f,BBQ_HDR+BBQ_SDU_HDR+len);annibale_bb_poll();
        assert(sends==sb+1&&sent[sb].to==60+BB_WMS_SERVICE);
        assert(sent[sb].len==BBQ_SDU_HDR+len&&memcmp(sent[sb].data,f+BBQ_HDR,sent[sb].len)==0);
        return sent[sb].port;
    };
    auto receive=[&](const client &c,annibale_qrtr_port *port,uint8_t type,uint16_t txn,uint16_t msg,
                     const uint8_t *tlv,unsigned len,bool good=true) {
        uint8_t sdu[80];sdu[0]=type;bbq_wr16(sdu+1,txn);bbq_wr16(sdu+3,msg);bbq_wr16(sdu+5,len);
        if(len)memcpy(sdu+BBQ_SDU_HDR,tlv,len);
        port->receive(port->context,0,60+BB_WMS_SERVICE,sdu,BBQ_SDU_HDR+len);
        if (good) {
            assert(drain_one_raw(c.channel,raw,sizeof(raw),&raw_len));
            assert(raw_len==BBQ_HDR+BBQ_SDU_HDR+len&&raw[4]==c.service&&raw[5]==c.cid);
            assert(memcmp(raw+BBQ_HDR,sdu,BBQ_SDU_HDR+len)==0);
        }
        assert(drain(got)==0);
    };
    const uint8_t on[]={0x01,3,0,0x06,0,0,0x13,1,0,1};
    const uint8_t off[]={0x01,3,0,0x06,0,0,0x13,1,0,0};
    const uint8_t unspecified[]={0x01,3,0,0x06,0,0};
    const uint8_t duplicate[]={0x01,3,0,0x06,0,0,0x13,1,0,1,0x13,1,0,0};
    const uint8_t network_err[]={0x02,4,0,1,0,0x35,0};
    const uint8_t ok[]={0x02,4,0,0,0,0,0};
    const uint8_t other_err[]={0x02,4,0,1,0,3,0};
    const uint8_t contradictory[]={0x02,4,0,0,0,0x35,0};
    // Narrow parser: byte preservation, full frame bounds, absent vs unknown.
    uint8_t frame[80]{}, orig[80]{};
    frame[0]=BBQ_REQUEST; bbq_wr16(frame+1,1); bbq_wr16(frame+3,0x20);
    bbq_wr16(frame+5,sizeof(on)); memcpy(frame+7,on,sizeof(on)); memcpy(orig,frame,7+sizeof(on));
    assert(bb_wms_observe(frame,7+sizeof(on))==BB_WMS_REQ_IMS);
    for (unsigned n=0;n<7+sizeof(on);n++)
        assert(bb_wms_observe(frame,n)==(n<7u?BB_WMS_COUNT:BB_WMS_REQ_INVALID));
    assert(memcmp(frame,orig,7+sizeof(on))==0);
    frame[7+sizeof(on)-1]=2; // unknown boolean is not either route
    assert(bb_wms_observe(frame,7+sizeof(on))==BB_WMS_REQ_INVALID);
    frame[7+sizeof(on)-1]=1; frame[7+1]=4; // malformed width
    assert(bb_wms_observe(frame,7+sizeof(on))==BB_WMS_REQ_INVALID);
    bbq_wr16(frame+3,0x21);
    assert(bb_wms_observe(frame,7+sizeof(on))==BB_WMS_COUNT);

    // Actual modem ACKs bind logical sub 1 to QMUX ch0, sub 0 to ch1.
    // This deliberately disproves any channel==SIM shortcut.
    const uint8_t bind0[]={1,1,0,0}, bind1[]={1,1,0,1};
    const uint8_t ready0[]={2,4,0,0,0,0,0,0x11,4,0,0,0,0,0};
    const uint8_t ready1[]={2,4,0,0,0,0,0,0x11,4,0,1,0,0,0};
    const uint8_t layer0[]={2,4,0,0,0,0,0,0x10,1,0,0};
    const uint8_t layer1[]={2,4,0,0,0,0,0,0x10,1,0,1};
    auto pa_bind=request(a,549,0x4c,bind1,sizeof(bind1));
    auto pb_bind=request(b,549,0x4c,bind0,sizeof(bind0));
    const int sa=bbq_find_client(&bb_qmux,a.channel,a.service,a.cid), sbind=bbq_find_client(&bb_qmux,b.channel,b.service,b.cid);
    assert(sa>=0&&sbind>=0&&bb_wms_assoc_group(&bb_wms_assoc_slots[sa])==BB_WMS_SUB_UNKNOWN);
    receive(b,pb_bind,BBQ_RESPONSE,549,0x4c,ok,sizeof(ok));
    receive(a,pa_bind,BBQ_RESPONSE,549,0x4c,ok,sizeof(ok));
    assert(bb_wms_assoc_group(&bb_wms_assoc_slots[sa])==1u&&bb_wms_assoc_group(&bb_wms_assoc_slots[sbind])==0u);
    request(a,550,0x5c,nullptr,0);request(b,550,0x5c,nullptr,0);
    receive(a,pa_bind,BBQ_RESPONSE,550,0x5c,ready0,sizeof(ready0));
    receive(b,pb_bind,BBQ_RESPONSE,550,0x5c,ready1,sizeof(ready1));
    request(a,551,0x48,nullptr,0);request(b,551,0x48,nullptr,0);
    receive(a,pa_bind,BBQ_RESPONSE,551,0x48,layer0,sizeof(layer0));
    receive(b,pb_bind,BBQ_RESPONSE,551,0x48,layer1,sizeof(layer1));
    const uint8_t get1[]={2,4,0,0,0,0,0,0x10,1,0,1};
    request(a,552,0x58,nullptr,0);receive(a,pa_bind,BBQ_RESPONSE,552,0x58,get1,sizeof(get1));
    assert(bb_wms_assoc_slots[sa].sub==1&&bb_wms_assoc_slots[sa].ready==0&&bb_wms_assoc_slots[sa].layer==0);
    assert(bb_wms_assoc_slots[sbind].sub==0&&bb_wms_assoc_slots[sbind].ready==1&&bb_wms_assoc_slots[sbind].layer==1);
    auto pa=request(a,560,0x20,on,sizeof(on));
    auto pb=request(b,560,0x20,off,sizeof(off));
    assert(pa!=pb&&counts(0,BB_WMS_REQ_IMS)==1u&&counts(1,BB_WMS_REQ_NONIMS)==1u);
    // Responses on different logical channels may arrive in either order.
    receive(b,pb,BBQ_RESPONSE,560,0x20,ok,sizeof(ok));
    receive(a,pa,BBQ_RESPONSE,560,0x20,network_err,sizeof(network_err));
    assert(counts(0,BB_WMS_RSP_NETWORK_NOT_READY)==1u&&counts(1,BB_WMS_RSP_OK)==1u);
    assert(!counts(1,BB_WMS_RSP_NETWORK_NOT_READY)&&!counts(0,BB_WMS_RSP_OK));
    assert(bb_wms_assoc_totals[1].rawr_notready-assoc_before[1].rawr_notready==1u&&bb_wms_assoc_totals[0].rawr_ok-assoc_before[0].rawr_ok==1u);
    assert(bb_wms_assoc_totals[1].at_ready[0]-assoc_before[1].at_ready[0]==1u&&bb_wms_assoc_totals[0].at_ready[1]-assoc_before[0].at_ready[1]==1u);
    assert(bb_wms_assoc_totals[1].at_layer[0]-assoc_before[1].at_layer[0]==1u&&bb_wms_assoc_totals[0].at_layer[1]-assoc_before[0].at_layer[1]==1u);
    request(a,561,0x20,unspecified,sizeof(unspecified));
    request(b,562,0x20,duplicate,sizeof(duplicate));
    assert(counts(0,BB_WMS_REQ_MISSING)==1u&&counts(1,BB_WMS_REQ_INVALID)==1u);
    // We record and forward, never decide or alter the host's route.
    receive(a,pa,BBQ_RESPONSE,561,0x20,other_err,sizeof(other_err));
    receive(b,pb,BBQ_RESPONSE,562,0x20,contradictory,sizeof(contradictory));
    assert(counts(0,BB_WMS_RSP_ERROR)==1u&&counts(1,BB_WMS_RSP_INVALID)==1u);
    // Status query and unsolicited indications are independent witnesses.
    const uint8_t full[]={0x02,4,0,0,0,0,0,0x10,1,0,4};
    request(a,563,0x4a,nullptr,0);
    receive(a,pa,BBQ_RESPONSE,563,0x4a,full,sizeof(full));
    for (uint8_t st=0;st<5;st++) {
        uint8_t tlv[]={0x01,1,0,st};
        receive(b,pb,BBQ_INDICATION,0,0x4b,tlv,sizeof(tlv));
    }
    assert(counts(0,BB_WMS_REG_FULL)==1u);
    for (unsigned i=BB_WMS_REG_NO_SERVICE;i<=BB_WMS_REG_FULL;i++)
        assert(counts(1,(enum bb_wms_event)i)==1u);
    request(a,564,0x4a,nullptr,0);
    receive(a,pa,BBQ_RESPONSE,564,0x4a,network_err,sizeof(network_err));
    request(a,565,0x4a,nullptr,0);
    receive(a,pa,BBQ_RESPONSE,565,0x4a,ok,sizeof(ok));  // absent status
    const uint8_t malformed_status[]={0x01,1,0,4,0x01,1,0,4};
    receive(b,pb,BBQ_INDICATION,0,0x4b,malformed_status,sizeof(malformed_status));
    const uint8_t unknown_status[]={0x01,1,0,0xff};
    receive(b,pb,BBQ_INDICATION,0,0x4b,unknown_status,sizeof(unknown_status));
    assert(counts(0,BB_WMS_REG_ERROR)==1u&&counts(0,BB_WMS_REG_UNKNOWN)==1u);
    assert(counts(1,BB_WMS_REG_INVALID)==1u&&counts(1,BB_WMS_REG_UNKNOWN)==1u);
    assert(controls(0,BB_WMS_CTL_GET)==3u&&controls(1,BB_WMS_CTL_GET)==0u);
    const uint8_t enable[]={0x11,1,0,1}, disable[]={0x11,1,0,0}, other[]={0x10,1,0,1};
    request(a,566,0x47,enable,sizeof(enable)); receive(a,pa,BBQ_RESPONSE,566,0x47,ok,sizeof(ok));
    request(b,567,0x47,disable,sizeof(disable)); receive(b,pb,BBQ_RESPONSE,567,0x47,network_err,sizeof(network_err));
    request(b,568,0x47,other,sizeof(other)); receive(b,pb,BBQ_RESPONSE,568,0x47,ok,sizeof(ok));
    assert(controls(0,BB_WMS_CTL_IND_ENABLE)==1u&&controls(0,BB_WMS_CTL_IND_ACK_OK)==1u);
    assert(controls(1,BB_WMS_CTL_IND_DISABLE)==1u&&controls(1,BB_WMS_CTL_IND_ABSENT)==1u&&controls(1,BB_WMS_CTL_IND_ACK_OK)==1u&&controls(1,BB_WMS_CTL_IND_ACK_ERROR)==1u);
    assert(controls(1,BB_WMS_CTL_IND_ENABLE)==0u&&controls(0,BB_WMS_CTL_IND_DISABLE)==0u);
    // An already-admitted RAW_SEND remains associated with its binding at
    // admission even if the client receives a new bind ACK before its reply.
    uint32_t prior_fail=bb_wms_assoc_totals[1].rawr_notready;
    request(a,569,0x20,unspecified,sizeof(unspecified));
    request(a,570,0x4c,bind0,sizeof(bind0));
    assert(bb_wms_assoc_slots[sa].sub==-1&&bb_wms_assoc_slots[sa].ready==-1&&bb_wms_assoc_slots[sa].layer==-1);
    receive(a,pa,BBQ_RESPONSE,570,0x4c,ok,sizeof(ok));
    assert(bb_wms_assoc_slots[sa].sub==0&&bb_wms_assoc_slots[sa].ready==-1);
    receive(a,pa,BBQ_RESPONSE,569,0x20,network_err,sizeof(network_err));
    assert(bb_wms_assoc_totals[1].rawr_notready==prior_fail+1u);
    request(a,571,0x5c,nullptr,0);receive(a,pa,BBQ_RESPONSE,571,0x5c,network_err,sizeof(network_err));
    assert(bb_wms_assoc_slots[sa].ready==-1);
    // Loss of the selected endpoint rejects old indication; not a registration observation.
    telephony_available=false;
    const uint8_t valid_ind[]={0x01,1,0,4};
    receive(b,pb,BBQ_INDICATION,0,0x4b,valid_ind,sizeof(valid_ind),false);
    assert(counts(1,BB_WMS_REG_FULL)==1u);
    telephony_available=true;
    char binding[2048]; unsigned before_binding_query=sends;
    assert(annibale_bb_wms_binding_status(binding,sizeof(binding))>0&&sends==before_binding_query);
    assert(std::string(binding).find(" sub0_clients=")!=std::string::npos&&std::string(binding).find(" sub1_raw=")!=std::string::npos);
    assert(std::string(binding).find(" cid=")==std::string::npos&&std::string(binding).find("txn=")==std::string::npos);
    char tiny[12]; assert(annibale_bb_wms_binding_status(tiny,sizeof(tiny))==-1);
    struct bb_wms_assoc_totals saved_assoc[4];memcpy(saved_assoc,bb_wms_assoc_totals,sizeof(saved_assoc));
    memset(bb_wms_assoc_totals,0xff,sizeof(bb_wms_assoc_totals));
    assert(annibale_bb_wms_binding_status(binding,sizeof(binding))>0&&sends==before_binding_query);
    memcpy(bb_wms_assoc_totals,saved_assoc,sizeof(saved_assoc));
    char diag[2048];
    const unsigned sb=sends;
    assert(annibale_bb_tel_status(diag,sizeof(diag))>0);
    assert(std::string(diag).find("wms_obs_schema=1 wms_obs_fields=rawq_ims,rawq_nonims,rawq_missing,rawq_invalid")!=std::string::npos);
    assert(std::string(diag).find(" wms_obs0=")!=std::string::npos&&std::string(diag).find(" wms_obs1=")!=std::string::npos);
    assert(sends==sb); // No status query by observation.
    char radio[1536]; assert(annibale_bb_radio_status(radio,sizeof(radio))>0);
    assert(std::string(radio).find(" wms_ctl0=")!=std::string::npos&&std::string(radio).find(" wms_ctl1=")!=std::string::npos);
    char small[10]; assert(annibale_bb_tel_status(small,sizeof(small))==-1);
    assert(annibale_bb_radio_status(small,sizeof(small))==-1&&sends==sb);
    // New fixed 1536-byte schema: ensure worst-case counter widths fit.
    struct bb_nas_radio_witness saved_radio[2][BB_NAS_KIND_COUNT];
    uint32_t saved_control[2][BB_WMS_CTL_COUNT];
    memcpy(saved_radio,bb_nas_radio,sizeof(saved_radio)); memcpy(saved_control,bb_wms_controls,sizeof(saved_control));
    for (unsigned m=0;m<2u;m++) for(unsigned k=0;k<BB_NAS_KIND_COUNT;k++) {
        bb_nas_radio[m][k].ok=bb_nas_radio[m][k].errors=bb_nas_radio[m][k].invalid=UINT32_MAX;
        bb_nas_radio[m][k].have_last=false;
    }
    memset(bb_wms_controls,0xff,sizeof(bb_wms_controls));
    assert(annibale_bb_radio_status(radio,sizeof(radio))>0&&sends==sb);
    memcpy(bb_nas_radio,saved_radio,sizeof(saved_radio)); memcpy(bb_wms_controls,saved_control,sizeof(saved_control));
    // Sysctl allocation is fixed at 2048: even saturated count widths must fit.
    struct bb_tel_route saved_routes[sizeof(bb_tel_routes)/sizeof(bb_tel_routes[0])];
    uint32_t saved_wms[2][BB_WMS_COUNT], saved_imsa[4];
    memcpy(saved_routes,bb_tel_routes,sizeof(saved_routes)); memcpy(saved_wms,bb_wms_events,sizeof(saved_wms));
    memcpy(saved_imsa,bb_imsa_requests,sizeof(saved_imsa)); const uint32_t saved_ctl=bb_ctl_version_requests;
    memset(bb_tel_routes,0xff,sizeof(bb_tel_routes)); memset(bb_wms_events,0xff,sizeof(bb_wms_events));
    memset(bb_imsa_requests,0xff,sizeof(bb_imsa_requests)); bb_ctl_version_requests=UINT32_MAX;
    assert(annibale_bb_tel_status(diag,sizeof(diag))>0);
    memcpy(bb_tel_routes,saved_routes,sizeof(saved_routes)); memcpy(bb_wms_events,saved_wms,sizeof(saved_wms));
    memcpy(bb_imsa_requests,saved_imsa,sizeof(saved_imsa)); bb_ctl_version_requests=saved_ctl;
    close_client(a);close_client(b);annibale_bb_poll();
    client reused=open_client(0,BB_WMS_SERVICE);
    const int slot=bbq_find_client(&bb_qmux,reused.channel,reused.service,reused.cid);assert(slot>=0);
    // New generation cannot inherit a previous client binding or readiness.
    auto reused_port=request(reused,590,0x20,unspecified,sizeof(unspecified));
    assert(bb_wms_assoc_slots[slot].generation==bb_qmux.client[slot].generation);
    assert(bb_wms_assoc_group(&bb_wms_assoc_slots[slot])==BB_WMS_SUB_UNKNOWN&&bb_wms_assoc_slots[slot].ready==-1);
    const uint32_t pre_unknown=bb_wms_assoc_totals[BB_WMS_SUB_UNKNOWN].rawr_notready;
    receive(reused,reused_port,BBQ_RESPONSE,590,0x20,network_err,sizeof(network_err));
    assert(bb_wms_assoc_totals[BB_WMS_SUB_UNKNOWN].rawr_notready==pre_unknown+1u);
    // Real worker timeout and dropped response retire only observer metadata;
    // a late result cannot later become a positive readiness/route association.
    request(reused,591,0x4c,bind1,sizeof(bind1));
    now_abs+=(uint64_t)(BB_ANSWER_SECONDS+1u)*kSecondScale; annibale_bb_poll();
    assert(drain(got)==1&&got[0].message==0x4cu&&got[0].txn==591u&&got[0].err==BBQ_ERR_NOT_SUPPORTED);
    assert(bb_wms_assoc_slots[slot].pending[BB_WMS_BIND_SET].conflict&&!bb_wms_assoc_slots[slot].pending[BB_WMS_BIND_SET].pending);
    receive(reused,reused_port,BBQ_RESPONSE,591,0x4c,ok,sizeof(ok),false);
    assert(bb_wms_assoc_group(&bb_wms_assoc_slots[slot])==BB_WMS_SUB_UNKNOWN);
    request(reused,592,0x20,unspecified,sizeof(unspecified));
    fail_alloc_once=true;receive(reused,reused_port,BBQ_RESPONSE,592,0x20,network_err,sizeof(network_err),false);
    for(unsigned i=0;i<BB_WMS_ASSOC_RAW_MAX;i++)assert(!bb_wms_assoc_slots[slot].raw[i].used);
    close_client(reused);annibale_bb_poll();
    assert(bb_wms_assoc_slots[slot].generation==0u);
    // Failed actual QRTR attempts keep the existing retry policy. Only when
    // finally abandoned is the observer retired; same txn reuse cannot revive
    // ambiguous registration or attribute a late RAW_SEND to a new request.
    client failed=open_client(0,BB_WMS_SERVICE);
    const int fs=bbq_find_client(&bb_qmux,failed.channel,failed.service,failed.cid);assert(fs>=0);
    auto fp=request(failed,593,0x4c,bind1,sizeof(bind1));
    receive(failed,fp,BBQ_RESPONSE,593,0x4c,ok,sizeof(ok));
    assert(bb_wms_assoc_group(&bb_wms_assoc_slots[fs])==1u);
    auto submit_raw=[&](uint16_t txn) {
        const unsigned len=sizeof(unspecified);
        f[0]=1;bbq_wr16(f+1,BBQ_HDR+BBQ_SDU_HDR+len-1u);f[3]=0;f[4]=failed.service;f[5]=failed.cid;
        f[BBQ_HDR]=BBQ_REQUEST;bbq_wr16(f+BBQ_HDR+1,txn);bbq_wr16(f+BBQ_HDR+3,0x20);
        bbq_wr16(f+BBQ_HDR+5,len);memcpy(f+BBQ_HDR+BBQ_SDU_HDR,unspecified,len);
        host(failed.channel,f,BBQ_HDR+BBQ_SDU_HDR+len);
    };
    const unsigned tries=send_attempts;
    submit_raw(594);send_error=EAGAIN;
    for(unsigned i=1;i<BB_TX_TRIES;i++){
        annibale_bb_poll();
        assert(send_attempts==tries+i&&bb_tx_count==1&&!bb_wms_assoc_slots[fs].raw_wire_uncertain);
    }
    annibale_bb_poll();send_error=0;
    assert(send_attempts==tries+BB_TX_TRIES&&bb_tx_count==0&&drain(got)==0);
    assert(bb_wms_assoc_slots[fs].raw_wire_uncertain);
    for(unsigned i=0;i<BB_WMS_ASSOC_RAW_MAX;i++)assert(!bb_wms_assoc_slots[fs].raw[i].used);
    const uint32_t raw_unknown=bb_wms_assoc_totals[BB_WMS_SUB_UNKNOWN].rawr_notready;
    const uint32_t raw_known=bb_wms_assoc_totals[1].rawr_notready;
    request(failed,594,0x20,unspecified,sizeof(unspecified));
    receive(failed,fp,BBQ_RESPONSE,594,0x20,network_err,sizeof(network_err));
    assert(bb_wms_assoc_totals[BB_WMS_SUB_UNKNOWN].rawr_notready==raw_unknown+1u&&bb_wms_assoc_totals[1].rawr_notready==raw_known);
    close_client(failed);annibale_bb_poll();
    telephony_available=false;waffle_stub=false;
    puts("WMS true route and registration observations, real replies and async channel isolation: PASS");
}

/* Transport regressions use only synthetic message IDs, inert TLVs and fake routing.
 * No handset, subscriber identity, call or SMS payload is represented. */
static void telephony_transport() {
    const uint8_t services[] = { 0x05, 0x09, 0x12, 0x14, 0x21, 0x28 };
    const uint16_t msg_a = 0x7f10, msg_b = 0x7f11, txn = 0x8101;
    got_t got[128]; uint8_t f[64], response[64], framed[64];
    auto expect = [&](const client &c, uint16_t t, uint16_t msg, uint16_t err) {
        assert(drain(got) == 1 && got[0].channel == c.channel && got[0].service == c.service &&
               got[0].cid == c.cid && got[0].type == BBQ_RESPONSE && got[0].txn == t &&
               got[0].message == msg && got[0].err == err);
    };
    auto send = [&](const client &c, uint16_t t, uint16_t msg) {
        host(c.channel, f, qmi_request(f, c.service, c.cid, t, msg));
    };
    auto recv = [&](annibale_qrtr_port *port, uint32_t node, uint32_t endpoint,
                    uint8_t type, uint16_t t, uint16_t msg) {
        uint32_t n = modem_sdu(response, type, t, msg);
        port->receive(port->context, node, endpoint, response, n);
    };
    auto reset = [&]() {
        annibale_bb_modem_reset(); (void)drain(got); annibale_bb_poll(); (void)drain(got);
        waffle_stub = true; telephony_available = false;
    };
    reset();
    {
        for (uint8_t service : services) {
            const uint32_t endpoint = 60 + service;
            host(0, f, get_client(f, service));
            uint32_t refused_len = 0;
            assert(drain_one_raw(0, framed, sizeof(framed), &refused_len));
            assert(refused_len >= BBQ_HDR + BBQ_CTL_HDR + 7u && framed[4] == 0 &&
                   bbq_rd16(framed+8) == BBQ_CTL_GET_CLIENT_ID && bbq_rd16(framed+17) == BBQ_ERR_INVALID_SERVICE_TYPE);
            assert(bbq_find_client(&bb_qmux, 0, service, bb_qmux.last_cid[0][service]) < 0);
            telephony_available = true;
            client a = open_client(0, service), b = open_client(1, service);
            unsigned before = sends;
            send(a, txn, msg_a); send(b, txn, msg_a); annibale_bb_poll();
            assert(sends == before + 2 && sent[before].port != sent[before+1].port);
            for (unsigned i = 0; i != 2; ++i) {
                const client &c = i == 0 ? a : b;
                uint32_t n = qmi_request(f, c.service, c.cid, txn, msg_a);
                assert(sent[before+i].node == 0 && sent[before+i].to == endpoint &&
                       sent[before+i].len == n-BBQ_HDR && !memcmp(sent[before+i].data, f+BBQ_HDR, n-BBQ_HDR));
            }
            recv(sent[before].port, 1, endpoint, BBQ_RESPONSE, txn, msg_a);
            recv(sent[before].port, 0, endpoint+1, BBQ_RESPONSE, txn, msg_a);
            assert(drain(got) == 0);
            for (unsigned i = 0; i != 2; ++i) {
                const client &c = i == 0 ? a : b; uint32_t n = 0;
                recv(sent[before+i].port, 0, endpoint, BBQ_RESPONSE, txn, msg_a);
                assert(drain_one_raw(c.channel, framed, sizeof(framed), &n));
                assert(n == BBQ_HDR + 14 && framed[4] == c.service && framed[5] == c.cid &&
                       !memcmp(framed+BBQ_HDR, response, 14));
            }
            // An indication is not a request completion. Preserve the exact body.
            send(a, txn, msg_b); annibale_bb_poll();
            recv(sent[before].port, 0, endpoint, BBQ_INDICATION, txn, msg_a);
            assert(drain(got) == 1 && got[0].type == BBQ_INDICATION && got[0].message == msg_a);
            recv(sent[before].port, 0, endpoint, BBQ_RESPONSE, txn, msg_b);
            expect(a, txn, msg_b, 0);
            // Losing real endpoint generation makes even valid-looking old messages stale.
            send(a, txn+1, msg_a); annibale_bb_poll(); telephony_available = false;
            recv(sent[before].port, 0, endpoint, BBQ_RESPONSE, txn+1, msg_a);
            assert(drain(got) == 0);
            telephony_available = true;
            close_client(a); close_client(b); annibale_bb_poll();
            reset();
        }
        puts("generic telephony service routing (six services, two channels): PASS");
    }
    {
        telephony_available = true;
        client a = open_client(0, 0x05);
        unsigned before = sends;
        send(a, txn, msg_a); annibale_bb_poll();
        assert(sends == before + 1);
        now_abs += (uint64_t)(BB_ANSWER_SECONDS+1) * kSecondScale;
        IOLockLock(bb_lock); bb_pending_expire(); IOLockUnlock(bb_lock);
        expect(a, txn, msg_a, BBQ_ERR_NOT_SUPPORTED);
        // Distinct operation reuses transaction after timeout. It must not consume A's tombstone.
        send(a, txn, msg_b); annibale_bb_poll();
        assert(sends == before + 2);
        recv(sent[before].port, 0, 60+0x05, BBQ_RESPONSE, txn, msg_b);
        expect(a, txn, msg_b, 0);
        recv(sent[before].port, 0, 60+0x05, BBQ_RESPONSE, txn, msg_a);
        assert(drain(got) == 0);
        // Conversely, A may return before B, and neither may consume the other's entry.
        send(a, txn, msg_a); annibale_bb_poll();
        now_abs += (uint64_t)(BB_ANSWER_SECONDS+1) * kSecondScale;
        IOLockLock(bb_lock); bb_pending_expire(); IOLockUnlock(bb_lock);
        expect(a, txn, msg_a, BBQ_ERR_NOT_SUPPORTED);
        send(a, txn, msg_b); annibale_bb_poll();
        recv(sent[before].port, 0, 60+0x05, BBQ_RESPONSE, txn, msg_a);
        assert(drain(got) == 0);
        recv(sent[before].port, 0, 60+0x05, BBQ_RESPONSE, txn, msg_b);
        expect(a, txn, msg_b, 0);
        close_client(a); annibale_bb_poll(); reset();
        puts("pending full identity and late-answer isolation: PASS");
    }
    {
        client a = open_client(0, 0x03);
        unsigned before = sends;
        send(a, txn, msg_a); annibale_bb_poll();
        assert(sends == before + 1);
        uint16_t bridge_txn = (uint16_t)bbq_rd16(sent[before].data+1);
        recv(sent[before].port, 0, 41, BBQ_RESPONSE, bridge_txn, msg_b);
        assert(drain(got) == 0 && bb_qmux.mux[0].waiting == 1);
        recv(sent[before].port, 1, 41, BBQ_RESPONSE, bridge_txn, msg_a);
        assert(drain(got) == 0 && bb_qmux.mux[0].waiting == 1);
        recv(sent[before].port, 0, 41, BBQ_RESPONSE, bridge_txn, msg_a);
        expect(a, txn, msg_a, 0);
        assert(bb_qmux.mux[0].waiting == 0);
        // Even an identical client txn+message is distinguishable on the shared
        // port by the bridge transaction. The new actual reply must win its own entry.
        before = sends;
        send(a, txn, msg_a); annibale_bb_poll();
        now_abs += (uint64_t)(BB_ANSWER_SECONDS+1)*kSecondScale;
        IOLockLock(bb_lock); bb_pending_expire(); IOLockUnlock(bb_lock);
        expect(a, txn, msg_a, BBQ_ERR_NOT_SUPPORTED);
        send(a, txn, msg_a); annibale_bb_poll();
        assert(sends == before+2);
        uint16_t old_bridge = (uint16_t)bbq_rd16(sent[before].data+1);
        uint16_t new_bridge = (uint16_t)bbq_rd16(sent[before+1].data+1);
        assert(old_bridge != new_bridge && bb_qmux.mux[0].waiting == 2);
        recv(sent[before].port, 0, 41, BBQ_RESPONSE, new_bridge, msg_a);
        expect(a, txn, msg_a, 0);
        recv(sent[before].port, 0, 41, BBQ_RESPONSE, old_bridge, msg_a);
        assert(drain(got) == 0 && bb_qmux.mux[0].waiting == 0);

        // A late unrelated NAS message must not remove the newer cell query's
        // existing message translation. Its real modem error also stays an error.
        before = sends;
        send(a, txn+1, msg_b); annibale_bb_poll();
        now_abs += (uint64_t)(BB_ANSWER_SECONDS+1)*kSecondScale;
        IOLockLock(bb_lock); bb_pending_expire(); IOLockUnlock(bb_lock);
        expect(a, txn+1, msg_b, BBQ_ERR_NOT_SUPPORTED);
        send(a, txn+1, 0x5556); annibale_bb_poll();
        assert(sends == before+2 && bbq_rd16(sent[before+1].data+3) == 0x0043);
        recv(sent[before].port, 0, 41, BBQ_RESPONSE, bbq_rd16(sent[before].data+1), msg_b);
        assert(drain(got) == 0);
        uint32_t rn = modem_sdu(response, BBQ_RESPONSE, bbq_rd16(sent[before+1].data+1), 0x0043);
        bbq_wr16(response+BBQ_SDU_HDR+3, 1); bbq_wr16(response+BBQ_SDU_HDR+5, BBQ_ERR_INTERNAL);
        sent[before+1].port->receive(sent[before+1].port->context, 0, 41, response, rn);
        expect(a, txn+1, 0x5556, BBQ_ERR_INTERNAL);
        close_client(a); annibale_bb_poll(); reset();
        puts("shared NAS correlation, reused bridge txn and translation isolation: PASS");
    }
    {
        telephony_available = true;
        for (uint8_t service : services) {
            client a = open_client(1, service);
            unsigned before = sends;
            fail_alloc_once = true; send(a, txn, msg_a);
            expect(a, txn, msg_a, BBQ_ERR_INTERNAL);
            assert(bb_tx_count == 0 && sends == before);
            // A port allocation failure proves this request did not enter the link.
            send(a, txn+1, msg_b); fail_open_once = true; annibale_bb_poll();
            expect(a, txn+1, msg_b, BBQ_ERR_INTERNAL);
            assert(bb_tx_count == 0 && sends == before);
            send(a, txn+2, msg_a); annibale_bb_poll();
            assert(sends == before + 1);
            recv(sent[before].port, 0, 60+service, BBQ_RESPONSE, txn+2, msg_a);
            expect(a, txn+2, msg_a, 0);
            // A client-specific direct failure must remain with the host that posted it.
            int posting_owner = 0, other_owner = 0;
            uint32_t n = qmi_request(f, a.service, a.cid, txn+3, msg_b);
            IOLockLock(bb_lock); fail_alloc_once = true;
            bb_host_qmux(BBB_QMUX2, f, n, &posting_owner);
            assert(!bb_frame_ready(BBB_QMUX2, &other_owner) && !bb_frame_ready(BBB_QMUX2));
            assert(bb_frame_ready(BBB_QMUX2, &posting_owner));
            bb_frame owned = bb_take_frame(BBB_QMUX2, &posting_owner);
            assert(owned.data && owned.owner == &posting_owner && owned.len >= BBQ_HDR+BBQ_SDU_HDR+7 &&
                   owned.data[4] == service && owned.data[5] == a.cid && owned.data[6] == BBQ_RESPONSE &&
                   bbq_rd16(owned.data+7) == txn+3 && bbq_rd16(owned.data+9) == msg_b &&
                   bbq_rd16(owned.data+BBQ_HDR+BBQ_SDU_HDR+5) == BBQ_ERR_INTERNAL);
            IOFreeData(owned.data, owned.len); IOLockUnlock(bb_lock);
            // After calling the link, delivery is not proven absent. Do not synthesize this error.
            unsigned attempts = send_attempts;
            send(a, txn+4, msg_b); send_error = ENOSPC; annibale_bb_poll(); send_error = 0;
            assert(send_attempts == attempts+1 && bb_tx_count == 0 && drain(got) == 0);
            close_client(a); annibale_bb_poll();
        }
        client a = open_client(0, 0x09), b = open_client(1, 0x05);
        unsigned before = sends;
        for (unsigned i = 0; i != BB_TX; ++i) send(a, (uint16_t)(0x100 + i), msg_a);
        assert(bb_tx_count == BB_TX);
        send(b, txn, msg_b);
        expect(b, txn, msg_b, BBQ_ERR_INTERNAL);
        assert(bb_tx_count == BB_TX && sends == before);
        reset();
        assert(bb_tx_count == 0 && sends == before);
        puts("generic admission and unopened-port failure ownership: PASS");
    }
    waffle_stub = false;
}

/* Host reply delivery fault injection, using only inert fake QMI payloads. */
static void telephony_delivery_reset() {
    got_t got[128];
    annibale_bb_modem_reset(); (void)drain(got);
    annibale_bb_poll(); (void)drain(got);
    waffle_stub = true; telephony_available = true;
}
static unsigned open_slots() {
    unsigned n = 0;
    for (unsigned i=0; i<BBQ_MAX_CLIENTS; ++i)
        n += bb_qmux.client[i].state == BBQ_OPEN;
    return n;
}
static void telephony_client_ack_delivery() {
    got_t got[128]; uint8_t f[64], reply[64];
    telephony_delivery_reset();
    client survivor = open_client(0, 0x09);
    const int ssize = bbq_find_client(&bb_qmux, survivor.channel, survivor.service, survivor.cid);
    assert(ssize >= 0);
    const uint64_t generation = bb_qmux.client[ssize].generation;
    const struct bb_tel_route stats_before = *bb_tel_stats(0x21);
    unsigned initial = open_slots(), before = sends;
    // Each GET_CLIENT_ID allocation succeeds internally but its host response cannot be copied.
    for (unsigned i=0; i<BBQ_MAX_CLIENTS+1; ++i) {
        fail_alloc_once = true;
        host(1, f, get_client(f, 0x21));
        assert(drain(got)==0);
    }
    unsigned n=0;
    host(1, f, get_client(f, 0x21));
    assert(drain_one_raw(1, reply, sizeof(reply), &n) && n>=19);
    unsigned error=bbq_rd16(reply+17);
    printf("CLIENT_ACK_RECOVERY open=%u initial=%u restored_ctl_error=%u\n",
           open_slots(), initial, error); fflush(stdout);
    assert(open_slots()==initial+1 && error==0 && sends==before);
    const struct bb_tel_route &allocated_stats=*bb_tel_stats(0x21);
    assert(allocated_stats.alloc_req==stats_before.alloc_req+BBQ_MAX_CLIENTS+2 &&
           allocated_stats.alloc_ack==stats_before.alloc_ack+1 &&
           allocated_stats.alloc_drop==stats_before.alloc_drop+BBQ_MAX_CLIENTS+1 &&
           allocated_stats.alloc_refused==stats_before.alloc_refused);
    assert(bb_qmux.client[ssize].generation==generation && bb_qmux.client[ssize].state==BBQ_OPEN);
    const uint8_t *allocated=bbq_tlv(reply+BBQ_HDR+BBQ_CTL_HDR,bbq_rd16(reply+10),1,&n);
    assert(allocated && n==2 && allocated[0]==0x21);
    client ready={1,0x21,allocated[1]};

    // A full output queue is the other way the allocation ACK can be lost.
    // Fill with actual host frames; never send a modem request.
    IOLockLock(bb_lock);
    n=bbq_ctl_message(f,sizeof(f),BBQ_CTL_RESPONSE,1,BBQ_CTL_SYNC,0,0,NULL,0);
    assert(n>0);
    for (unsigned i=0; i<BB_QUEUE; ++i) bb_push(BBB_QMUX1,f,n);
    assert(bb_ch[BBB_QMUX1].count==BB_QUEUE); IOLockUnlock(bb_lock);
    unsigned opened=open_slots();
    host(0,f,get_client(f,0x05));
    assert(open_slots()==opened && bb_ch[BBB_QMUX1].count==BB_QUEUE);
    IOLockLock(bb_lock);
    for (unsigned i=0; i<BB_QUEUE; ++i) { bb_frame q=bb_pop(BBB_QMUX1); assert(q.data); IOFreeData(q.data,q.len); }
    assert(!bb_ch[BBB_QMUX1].count); IOLockUnlock(bb_lock);

    client sms=open_client(0,0x05);
    assert(open_slots()==opened+1 && bb_qmux.client[ssize].generation==generation);
    // A restored valid allocation reaches the fake router using the unchanged generic path.
    host(ready.channel,f,qmi_request(f,ready.service,ready.cid,0x7101,0x7f31));
    annibale_bb_poll(); assert(sends==before+1);
    uint32_t len=modem_sdu(f,BBQ_RESPONSE,0x7101,0x7f31);
    sent[before].port->receive(sent[before].port->context,0,60+0x21,f,len);
    assert(drain(got)==1 && got[0].service==0x21 && got[0].cid==ready.cid && got[0].err==0);
    assert(allocated_stats.req_queued==stats_before.req_queued+1 &&
           allocated_stats.send_try==stats_before.send_try+1 && allocated_stats.send_ok==stats_before.send_ok+1 &&
           allocated_stats.rx_resp==stats_before.rx_resp+1 && allocated_stats.resp_queued==stats_before.resp_queued+1);
    // Snapshot is pure local aggregation. Even with a current real-shaped client
    // it neither opens a route nor performs any send; no peer details are returned.
    unsigned prior_sends=sends, prior_opens=opens, prior_attempts=send_attempts;
    char status[2048], tiny[8]; int size=annibale_bb_tel_status(status,sizeof(status));
    assert(size>0 && (unsigned)size==strlen(status) && annibale_bb_tel_status(tiny,sizeof(tiny))==-1);
    assert(sends==prior_sends && opens==prior_opens && send_attempts==prior_attempts);
    assert(strstr(status,"schema=1 fields=current,alloc_req,alloc_ack,alloc_refused,alloc_drop,") &&
           strstr(status,"ctl_version_req=") && strstr(status,"imsa_reg_req=") &&
           strstr(status," wms=") && strstr(status," voice=") && strstr(status," ims=") &&
           strstr(status," csd=") && strstr(status," imsa=1,") && strstr(status," imsrtp="));
    uint32_t ctl_before=bb_ctl_version_requests;
    const uint8_t empty=0;
    host(0,f,ctl_request(f,1,0x21,&empty,0)); // existing version-request metadata only; no version is fabricated here
    assert(drain(got)==1 && bb_ctl_version_requests==ctl_before+1 && sends==prior_sends);
    close_client(ready);close_client(sms);close_client(survivor);annibale_bb_poll();
    puts("undelivered allocation ACK rollback, existing client preservation and recovery: PASS");
    telephony_delivery_reset(); waffle_stub=false;
}
static void telephony_timeout_delivery() {
    got_t got[128]; uint8_t f[64];
    const uint16_t a_msg=0x7f31,b_msg=0x7f32,txn=0x7101;
    telephony_delivery_reset();
    client a=open_client(1,0x21);
    const struct bb_tel_route prior=*bb_tel_stats(0x21);
    auto send = [&](uint16_t t,uint16_t m) { host(a.channel,f,qmi_request(f,a.service,a.cid,t,m)); };
    auto expire = [&]() {
        now_abs+=(uint64_t)(BB_ANSWER_SECONDS+1)*kSecondScale;
        IOLockLock(bb_lock);fail_alloc_once=true;bb_pending_expire();IOLockUnlock(bb_lock);
        assert(drain(got)==0); // no local timeout reply got into the host queue
    };
    auto recv = [&](annibale_qrtr_port *p,uint16_t t,uint16_t m,uint32_t endpoint=60+0x21) {
        uint32_t n=modem_sdu(f,BBQ_RESPONSE,t,m);
        p->receive(p->context,0,endpoint,f,n);
    };
    auto expect = [&](uint16_t t,uint16_t m,uint16_t err) {
        const unsigned n=drain(got);
        if(n!=1) { printf("TIMEOUT_DELIVERY expected one reply but received %u\n",n); fflush(stdout); }
        assert(n==1&&got[0].channel==a.channel&&got[0].service==a.service&&got[0].cid==a.cid&&
               got[0].type==BBQ_RESPONSE&&got[0].txn==t&&got[0].message==m&&got[0].err==err);
    };
    unsigned before=sends;
    send(txn,a_msg);annibale_bb_poll();assert(sends==before+1);
    annibale_qrtr_port *port=sent[before].port;
    expire();
    recv(port,txn,a_msg,60+0x21+1);assert(drain(got)==0); // wrong endpoint remains rejected
    recv(port,txn,a_msg);expect(txn,a_msg,0);
    // A real late reply which was queued is not delivered again as a duplicate.
    recv(port,txn,a_msg);recv(port,txn,a_msg);assert(drain(got)==0);
    // Once the real reply was delivered, a new request using its wire key is valid.
    send(txn,a_msg);annibale_bb_poll();assert(sends==before+2);
    recv(port,txn,a_msg);expect(txn,a_msg,0);

    // A distinct message reusing the client txn can progress independently.
    send(txn+1,a_msg);annibale_bb_poll();expire();
    send(txn+1,b_msg);annibale_bb_poll();
    recv(port,txn+1,b_msg);expect(txn+1,b_msg,0);
    recv(port,txn+1,a_msg);expect(txn+1,a_msg,0);
    recv(port,txn+1,a_msg);assert(drain(got)==0);

    // If the old wire key still awaits its actual reply and no timeout was queued,
    // a second exact-key request must not reach the link. It is a separate unsent operation.
    send(txn+2,a_msg);annibale_bb_poll();expire();
    before=sends;
    send(txn+2,a_msg);annibale_bb_poll();expect(txn+2,a_msg,BBQ_ERR_INTERNAL);assert(sends==before);
    // The original still may be in flight; avoid a duplicate actual modem operation.
    send(txn+2,a_msg);annibale_bb_poll();expect(txn+2,a_msg,BBQ_ERR_INTERNAL);assert(sends==before);
    recv(port,txn+2,a_msg);recv(port,txn+2,a_msg);assert(drain(got)==0);
    // Old operation returned; a new request may now use this key.
    send(txn+2,a_msg);annibale_bb_poll();assert(sends==before+1);
    recv(port,txn+2,a_msg);expect(txn+2,a_msg,0);

    // If delivering the real late reply also fails locally, no reply was delivered.
    send(txn+3,a_msg);annibale_bb_poll();expire();
    fail_alloc_once=true;recv(port,txn+3,a_msg);assert(drain(got)==0);
    recv(port,txn+3,a_msg);expect(txn+3,a_msg,0);
    recv(port,txn+3,a_msg);assert(drain(got)==0);

    // An identical key may have been admitted to the local queue before
    // the earlier timeout was lost. Check again before its FIRST send.
    send(txn+4,a_msg);annibale_bb_poll();
    send(txn+4,a_msg);assert(bb_tx_count==1);
    expire();before=sends;annibale_bb_poll();
    expect(txn+4,a_msg,BBQ_ERR_INTERNAL);assert(sends==before && bb_tx_count==0);
    recv(port,txn+4,a_msg);assert(drain(got)==0);

    // If the new unsent error itself cannot be queued, the original
    // response remains eligible, rather than manufacturing an answered key.
    send(txn+5,a_msg);annibale_bb_poll();expire();before=sends;
    fail_alloc_once=true;send(txn+5,a_msg);annibale_bb_poll();
    assert(sends==before && drain(got)==0);
    recv(port,txn+5,a_msg);expect(txn+5,a_msg,0);
    recv(port,txn+5,a_msg);assert(drain(got)==0);

    // No indefinite wait or retry: a lost timeout expires after the existing
    // late grace even if no modem answer arrives.
    send(txn+6,a_msg);annibale_bb_poll();expire();before=sends;
    now_abs+=(uint64_t)(BB_LATE_SECONDS+1)*kSecondScale;
    IOLockLock(bb_lock);bb_pending_expire();IOLockUnlock(bb_lock);
    assert(drain(got)==0 && sends==before);
    send(txn+6,a_msg);annibale_bb_poll();assert(sends==before+1);
    recv(port,txn+6,a_msg);expect(txn+6,a_msg,0);

    // Full output queue has the same delivery semantics as OOM.
    send(txn+7,a_msg);annibale_bb_poll();
    IOLockLock(bb_lock);
    uint32_t fn=bbq_ctl_message(f,sizeof(f),BBQ_CTL_RESPONSE,1,BBQ_CTL_SYNC,0,0,NULL,0);
    for(unsigned i=0;i<BB_QUEUE;++i)bb_push(BBB_QMUX2,f,fn);
    now_abs+=(uint64_t)(BB_ANSWER_SECONDS+1)*kSecondScale;bb_pending_expire();
    assert(bb_ch[BBB_QMUX2].count==BB_QUEUE);
    for(unsigned i=0;i<BB_QUEUE;++i){bb_frame q=bb_pop(BBB_QMUX2);assert(q.data);IOFreeData(q.data,q.len);}
    IOLockUnlock(bb_lock);
    recv(port,txn+7,a_msg);expect(txn+7,a_msg,0);
    recv(port,txn+7,a_msg);assert(drain(got)==0);

    const struct bb_tel_route &after=*bb_tel_stats(0x21);
    assert(after.timeout_drop==prior.timeout_drop+8 &&
           after.timeout_ack==prior.timeout_ack &&
           after.late_queued==prior.late_queued+5 &&
           after.reuse_block==prior.reuse_block+4 &&
           after.late_suppressed==prior.late_suppressed+9);
    close_client(a);annibale_bb_poll();telephony_delivery_reset();waffle_stub=false;
    puts("undelivered timeout, accurate late reply admission, duplicate and txn reuse isolation: PASS");
}

#include "annibale-bb-startup-cases.inc"
int main(int argc, char **argv) {
    got_t got[128];
    if (argc == 2) return check_startup(argv[1]);
    bb_lock = &lock_object;
    bb_published = 1;
    bbq_init(&bb_qmux, bb_find_server, NULL);

    /* No manufactured identifiers: invalid modem placeholders are absent;
     * malformed envelopes are unchanged, including their reported length. */
    {
        uint8_t f[96] = {}, saved[96] = {};
        uint8_t v[14]; memset(v, '0', sizeof(v)); /* invalid placeholder */
        uint8_t t[32]; uint32_t nt = bb_tlv(t, 0x12, v, sizeof(v));
        struct bbq_result r = {};
        r.service = 2; r.slot = 0;
        r.len = bbq_service_message(BBQ_RESPONSE, 1, 0x25, 2, 1, 0, t, nt, f, sizeof(f));
        uint32_t old = r.len;
        assert(old && r.len <= sizeof(f));
        waffle_stub = false; memcpy(saved,f,sizeof(f));
        bb_waffle_dms_filter_ids(&r,f,sizeof(f)); assert(r.len==old && !memcmp(f,saved,sizeof(f)));
        waffle_stub = true;
        f[r.len-16] = 0xff; memcpy(saved,f,sizeof(f)); /* malformed length */
        bb_waffle_dms_filter_ids(&r,f,sizeof(f)); assert(r.len==old && !memcmp(f,saved,sizeof(f)));
        r.len=bbq_service_message(BBQ_RESPONSE,1,0x25,2,1,0,t,nt,f,sizeof(f));
        bb_waffle_dms_filter_ids(&r,f,sizeof(f));
        uint32_t l=0;
        assert(r.len==old-nt && bbq_rd16(f+1)==r.len-1 && bbq_rd16(f+BBQ_HDR+5)==7);
        assert(bbq_tlv(f+BBQ_HDR+BBQ_SDU_HDR,7,0x11,&l)==NULL);
        assert(bbq_tlv(f+BBQ_HDR+BBQ_SDU_HDR,7,2,&l)!=NULL);
        /* Fake modem-only byte fixtures never leave this process. The bind
         * acknowledgement must succeed before the primary/secondary filter acts. */
        auto bind = [&](uint8_t sub, uint16_t err) {
            uint8_t req[BBQ_SDU_HDR+7] = {BBQ_REQUEST};
            bbq_wr16(req+1,9); bbq_wr16(req+3,0x54); bbq_wr16(req+5,7);
            const uint8_t sub_enum[4] = {sub,0,0,0}; bb_tlv(req+BBQ_SDU_HDR,1,sub_enum,4);
            r.len=sizeof(req); bb_waffle_dms_track_sub(r,req);
            r.len=bbq_service_message(BBQ_RESPONSE,9,0x54,2,1,err,NULL,0,f,sizeof(f));
            bb_waffle_dms_filter_ids(&r,f,sizeof(f));
        };
        auto probe = [&](uint8_t marker) {
            memset(v,marker,sizeof(v));
            nt=bb_tlv(t,0x12,v,sizeof(v));
            r.len=bbq_service_message(BBQ_RESPONSE,2,0x25,2,1,0,t,nt,f,sizeof(f));
            bb_waffle_dms_filter_ids(&r,f,sizeof(f));
            return bbq_tlv(f+BBQ_HDR+BBQ_SDU_HDR,r.len-BBQ_HDR-BBQ_SDU_HDR,0x12,&l)!=NULL;
        };
        bind(1,0); assert(probe('A'));
        bind(2,1); assert(probe('A')); /* rejected switch is still primary */
        bind(2,0); assert(!probe('a')); assert(probe('B')); /* distinct real responses preserved */
        memset(bb_waffle_primary_cdma,0,sizeof(bb_waffle_primary_cdma));
        memset(bb_waffle_dms_sub,0,sizeof(bb_waffle_dms_sub));

        waffle_stub = false;
    }
    /* 19 NAS clients over both channels, one WDS and one UIM; each asks once, the NAS clients all with transaction 5 */
    client nas[19];
    for (unsigned i = 0; i < 19; i++) nas[i] = open_client(i < 10 ? 0 : 1, 0x03);
    client wds = open_client(0, 0x01), uim = open_client(1, 0x0b);
    for (unsigned i = 0; i < 19; i++) request(nas[i], 5);
    request(wds, 9);
    request(uim, 11);
    annibale_bb_poll();
    assert(opens == 3 && sends == 21 && bb_tx_count == 0 && closes == 0);
    annibale_qrtr_port *shared = sent[0].port;
    uint16_t bridge[19];
    for (unsigned i = 0; i < 19; i++) {
        assert(sent[i].port == shared && sent[i].node == 0 && sent[i].to == 41 && sent[i].data[0] == BBQ_REQUEST);
        bridge[i] = (uint16_t)bbq_rd16(sent[i].data + 1);
        assert(bridge[i] != 0);
        for (unsigned j = 0; j < i; j++) assert(bridge[j] != bridge[i]);
    }
    assert(sent[19].port != shared && sent[19].to == 40 && bbq_rd16(sent[19].data + 1) == 9);
    assert(sent[20].port != shared && sent[20].port != sent[19].port && sent[20].to == 42 && bbq_rd16(sent[20].data + 1) == 11);
    /* the trace shows the client's transaction, as on the host line */
    assert(logged.find("qmi modem-tx ch 2 svc 0x3 cid 9 type 0 msg 0x4d txn 5 ") != std::string::npos);

    /* the responses, last first, each to its own client with transaction 5; WDS answers on its own port */
    for (unsigned k = 19; k-- > 0;) deliver(shared, 41, BBQ_RESPONSE, bridge[k]);
    deliver(sent[19].port, 40, BBQ_RESPONSE, 9);
    unsigned n = drain(got);
    assert(n == 20);
    for (unsigned i = 0; i < 19; i++) {
        unsigned seen = 0;
        for (unsigned j = 0; j < n; j++) {
            seen += got[j].service == 0x03 && got[j].cid == nas[i].cid && got[j].channel == nas[i].channel;
        }
        assert(seen == 1);
    }
    for (unsigned j = 0; j < n; j++) {
        assert(got[j].type == BBQ_RESPONSE && got[j].txn == (got[j].service == 0x01 ? 9 : 5));
    }

    /* an indication on the shared port: one copy per NAS client, 10 on qmux1 and 9 on qmux2 */
    deliver(shared, 41, BBQ_INDICATION, 0);
    n = drain(got);
    assert(n == 19);
    unsigned on_qmux1 = 0;
    for (unsigned j = 0; j < n; j++) {
        assert(got[j].service == 0x03 && got[j].type == BBQ_INDICATION && got[j].message == 0x51 && got[j].txn == 0);
        on_qmux1 += got[j].channel == 0;
    }
    assert(on_qmux1 == 10);
    /* the trace: one line per response, one line for the whole indication */
    auto lines = [](const char *needle) {
        unsigned count = 0;
        for (size_t at = logged.find(needle); at != std::string::npos; at = logged.find(needle, at + 1)) count++;
        return count;
    };
    assert(lines("qmi modem ch 1 svc 0x3 ") + lines("qmi modem ch 2 svc 0x3 ") == 19 + 1);
    assert(lines(" type 4 msg 0x51 ") == 1);

    /* a client closes with a request in flight: the late response is dropped and counted */
    assert(status().find(" mux_dropped=0 mux_evicted=0") != std::string::npos);
    request(nas[15], 6);
    annibale_bb_poll();
    assert(sends == 22 && sent[21].port == shared);
    close_client(nas[15]);
    deliver(shared, 41, BBQ_RESPONSE, bbq_rd16(sent[21].data + 1));
    assert(drain(got) == 0 && bb_qmux.mux[0].dropped == 1);
    assert(status().find(" mux_dropped=1 mux_evicted=0") != std::string::npos);
    deliver(shared, 41, BBQ_INDICATION, 0);
    assert(drain(got) == 18);

    /* a send the link refuses: the client's transaction stays in the queue, nothing is in flight; it goes next cycle */
    request(nas[0], 7);
    send_error = EAGAIN;
    annibale_bb_poll();
    assert(bb_tx_count == 1 && bb_qmux.mux[0].waiting == 0 && bbq_rd16(bb_txq[bb_tx_head].data + 1) == 7);
    send_error = 0;
    annibale_bb_poll();
    assert(bb_tx_count == 0 && sends == 23 && sent[22].port == shared && bb_qmux.mux[0].waiting == 1);
    deliver(shared, 41, BBQ_RESPONSE, bbq_rd16(sent[22].data + 1));
    assert(drain(got) == 1 && got[0].cid == nas[0].cid && got[0].txn == 7);
    for (const struct bb_pending &e : bb_pending) assert(e.generation == 0 || e.txn != 7);

    /* the shared port closes only when the last NAS client has closed; WDS and UIM keep theirs */
    for (unsigned i = 0; i < 19; i++) {
        if (i == 15 || i == 4) continue;
        close_client(nas[i]);
    }
    annibale_bb_poll();
    assert(shared->open && closes == 0);
    close_client(nas[4]);
    annibale_bb_poll();
    assert(!shared->open && closes == 1 && sent[19].port->open && sent[20].port->open);
    annibale_bb_report();
    assert(logged.find("shared port svc 0x3 closed: 0 clients, in flight 0, answered 20, indications 2, dropped 1") != std::string::npos);

    /* the next NAS request opens a new shared port */
    client late = open_client(1, 0x03);
    request(late, 8);
    annibale_bb_poll();
    assert(opens == 4 && sends == 24 && sent[23].port != shared && sent[23].port->open);
    annibale_qrtr_port *second = sent[23].port;
    uint16_t before_restart = (uint16_t)bbq_rd16(sent[23].data + 1);

    /*
     * requests the modem leaves unanswered, on the shared port and on a client's own (UIM's 11 from the start, 13 now):
     * NOT_SUPPORTED after 20 s, late answers dropped
     */
    request(uim, 13);
    annibale_bb_poll();
    assert(sends == 25 && sent[24].port == sent[20].port && bbq_rd16(sent[24].data + 1) == 13);
    now_abs += 19ull * kSecondScale;
    annibale_bb_poll();
    assert(drain(got) == 0);
    now_abs += 2ull * kSecondScale;
    annibale_bb_poll();
    n = drain(got);
    assert(n == 3);
    for (unsigned j = 0; j < n; j++) {
        bool is_late = got[j].service == 0x03 && got[j].cid == late.cid && got[j].channel == 1 && got[j].txn == 8;
        bool is_uim = got[j].service == 0x0b && got[j].cid == uim.cid && got[j].channel == 1 && (got[j].txn == 11 || got[j].txn == 13);
        assert(got[j].type == BBQ_RESPONSE && got[j].message == 0x4d && (is_late || is_uim));
    }
    assert(lines("unanswered by the modem for 20 s; answered not supported") == 3);
    deliver(second, 41, BBQ_RESPONSE, before_restart);
    deliver(sent[20].port, 42, BBQ_RESPONSE, 13);
    deliver(sent[20].port, 42, BBQ_RESPONSE, 11);
    assert(drain(got) == 0 && bb_qmux.mux[0].dropped == 1);
    /* an answer in time still goes to the client, once */
    request(uim, 14);
    annibale_bb_poll();
    deliver(sent[25].port, 42, BBQ_RESPONSE, 14);
    now_abs += 30ull * kSecondScale;
    annibale_bb_poll();
    assert(drain(got) == 1 && got[0].txn == 14 && got[0].service == 0x0b);

    /*
     * modem_nas_usage=2: a registered serving system is followed by one data-centric usage request, on a port of its own; registered
     * again sends nothing, a new registration after a loss sends again on the same port
     */
    bb_usage_arg = 2;
    auto serving = [&](uint8_t reg) {
        uint8_t s[BBQ_SDU_HDR + 9] = { BBQ_INDICATION, 0, 0, 0x24, 0, 9, 0, 0x01, 6, 0, reg, 1, 1, 1, 1, 14 };
        second->receive(second->context, 0, 41, s, sizeof(s));
        annibale_bb_poll();
        return drain(got);
    };
    assert(serving(1) == 1 && got[0].message == 0x24 && got[0].type == BBQ_INDICATION);
    assert(opens == 5 && sends == 27 && sent[26].port == &ports[4] && sent[26].to == 41 && bbq_rd16(sent[26].data + 3) == 0x33);
    assert(sent[26].len == BBQ_SDU_HDR + 11 && sent[26].data[BBQ_SDU_HDR + 4] == 0x21 && sent[26].data[BBQ_SDU_HDR + 7] == 2);
    assert(sent[26].data[BBQ_SDU_HDR] == 0x17 && sent[26].data[BBQ_SDU_HDR + 3] == 0);
    assert(lines("NAS serving system: registration 1, CS 1, PS 1, radio 14") == 1);
    {
        uint8_t a[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 1, 0, 0x33, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
        ports[4].receive(ports[4].context, 0, 41, a, sizeof(a));
        assert(drain(got) == 0 && lines("NAS usage preference answer: error 0") == 1);
    }
    assert(serving(1) == 1 && sends == 27);
    assert(serving(2) == 1 && sends == 27 && lines("NAS serving system: registration 2") == 1);
    assert(serving(1) == 1 && opens == 5 && sends == 28 && sent[27].port == &ports[4]);
    bb_usage_arg = 0;


    /* the MPSS restarts: Sync on both channels, nothing in flight; a client that registers again gets a new port */
    annibale_bb_modem_reset();
    /* the messages before the stop, oldest first, the last request sent (UIM's 14, 30 s ago) among them */
    assert(lines("annibale-bb: before the stop: -") == 80 && lines("before the stop: -30000 ms t svc 0xb cid 1 type 0 msg 0x4d txn 14 ") == 1);
    n = drain(got);
    assert(n == 2 && got[0].message == BBQ_CTL_SYNC && got[1].message == BBQ_CTL_SYNC && got[0].channel != got[1].channel);
    assert(bb_qmux.mux[0].waiting == 0 && bb_qmux.mux[0].reopen == 1);
    client after = open_client(0, 0x03);
    request(after, 12);
    annibale_bb_poll();
    assert(!second->open && !sent[19].port->open && !sent[20].port->open && !ports[4].open && closes == 5);
    assert(opens == 6 && sends == 29 && sent[28].port != second && sent[28].port->open && bb_qmux.mux[0].reopen == 0);
    assert(bbq_rd16(sent[28].data + 1) != before_restart);
    deliver(sent[28].port, 41, BBQ_RESPONSE, before_restart);
    assert(drain(got) == 0 && bb_qmux.mux[0].dropped == 2);
    deliver(sent[28].port, 41, BBQ_RESPONSE, bbq_rd16(sent[28].data + 1));
    n = drain(got);
    assert(n == 1 && got[0].cid == after.cid && got[0].channel == 0 && got[0].txn == 12);

    /* Apple's COEX extensions are answered here with success; COEX's own messages go to the modem */
    client coex = open_client(0, 0x22);
    uint8_t f[64];
    for (uint16_t m : { 0x4b, 0x4d, 0x4e, 0x55, 0x58 }) {
        host(0, f, qmi_request(f, 0x22, coex.cid, 30, m));
        assert(drain(got) == 1 && got[0].type == BBQ_RESPONSE && got[0].message == m && got[0].txn == 30);
    }
    annibale_bb_poll();
    assert(sends == 29);
    host(0, f, qmi_request(f, 0x22, coex.cid, 31, 0x26));
    annibale_bb_poll();
    assert(drain(got) == 0 && sends == 30 && bbq_rd16(sent[29].data + 3) == 0x26 && sent[29].to == 45);

    /* NAS on the shared port: a bind to subscription two and that client's preferences are answered here; a primary bind goes out */
    auto bind = [&](const client &c, uint16_t txn, uint16_t msg, uint8_t value) {
        uint8_t q[BBQ_HDR + BBQ_SDU_HDR + 4];
        q[0] = 1; bbq_wr16(q + 1, sizeof(q) - 1); q[3] = 0; q[4] = 0x03; q[5] = c.cid;
        q[6] = BBQ_REQUEST; bbq_wr16(q + 7, txn); bbq_wr16(q + 9, msg); bbq_wr16(q + 11, 4);
        q[13] = 0x01; q[14] = 1; q[15] = 0; q[16] = value;
        host(c.channel, q, sizeof(q));
        annibale_bb_poll();
        return drain(got);
    };
    client second_sub = open_client(1, 0x03);
    unsigned before = sends;
    assert(bind(second_sub, 40, 0x45, 1) == 1 && got[0].message == 0x45 && got[0].txn == 40 && sends == before);
    assert(bind(second_sub, 41, 0x33, 0) == 1 && got[0].message == 0x33 && sends == before);
    assert(lines("NAS message 0x45 of cid") == 1 && lines("NAS message 0x33 of cid") == 1);
    assert(bind(after, 42, 0x45, 0) == 0 && sends == before + 1 && bbq_rd16(sent[before].data + 3) == 0x45);
    assert(bind(after, 43, 0x33, 0) == 0 && sends == before + 2);

    /* preferences with Apple's TLVs only are answered here, also for a primary client; one standard TLV sends them */
    auto prefs = [&](const client &c, uint16_t txn, uint8_t type) {
        uint8_t q[BBQ_HDR + BBQ_SDU_HDR + 8];
        q[0] = 1; bbq_wr16(q + 1, sizeof(q) - 1); q[3] = 0; q[4] = 0x03; q[5] = c.cid;
        q[6] = BBQ_REQUEST; bbq_wr16(q + 7, txn); bbq_wr16(q + 9, 0x33); bbq_wr16(q + 11, 8);
        q[13] = 0xa5; q[14] = 1; q[15] = 0; q[16] = 1;
        q[17] = type; q[18] = 1; q[19] = 0; q[20] = 0;
        host(c.channel, q, sizeof(q));
        annibale_bb_poll();
        return drain(got);
    };
    assert(prefs(after, 44, 0xa4) == 1 && got[0].message == 0x33 && got[0].txn == 44 && sends == before + 2);
    assert(lines("with Apple's TLVs only (first 0xa5) answered here") == 1);
    assert(prefs(after, 45, 0x31) == 0 && sends == before + 3 && bbq_rd16(sent[before + 2].data + 3) == 0x33);
    /* mixed 0x33 (0xa5 + 0x31) must strip the Apple TLV 0xa5 and forward only 0x31 */
    assert(sent[before + 2].len == BBQ_SDU_HDR + 4 && bbq_rd16(sent[before + 2].data + 5) == 4);
    assert(sent[before + 2].data[BBQ_SDU_HDR] == 0x31 && lines("stripped 1 Apple TLV(s)") == 1);
    /* A late first GET must not release a waiting Bind during verification. */
    auto queue_bind = [&]() {
        client data = open_client(0, BBQ_SERVICE_WDS);
        uint8_t q[] = {1,16,0,0,1,data.cid, BBQ_REQUEST,51,0,0xa2,0,4,0, 0x11,1,0,2};
        host(0, q, sizeof(q));
        annibale_bb_poll();
        assert(sent[sends-1].to == 43 && bb_tx_count == 1);
    };
    auto answer = [&](unsigned idx, bool format, bool fail) {
        const sent_t &s = sent[idx];
        uint8_t a[] = {BBQ_RESPONSE,0,0,0,0,7,0, 2,4,0,0,0,0,0,
                       0x11,4,0,2,0,0,0, 0x12,4,0,5,0,0,0, 0x13,4,0,5,0,0,0};
        memcpy(a + 1, s.data + 1, 4);
        if (format) a[5] = 28;
        if (fail) { a[10] = 1; a[12] = 3; }
        assert(s.port->open);
        s.port->receive(s.port->context, s.node, s.to, a, BBQ_SDU_HDR + a[5]);
    };
    before = sends;
    queue_bind();
    answer(before, false, false);
    answer(before+1, false, false);
    answer(before+2, false, false);
    assert(sends == before + 4 && sent[before+3].to == 44);
    answer(before+1, true, false);
    annibale_bb_poll();
    assert(sends == before + 4 && bb_tx_count == 1);
    answer(before+3, true, false);
    annibale_bb_poll();
    assert(sends == before + 5 && sent[before+4].to == 40 && bb_tx_count == 0);
    assert(sent[before+4].len == BBQ_SDU_HDR + 15 && bbq_rd16(sent[before+4].data + 1) == 51);
    annibale_bb_modem_reset();
    drain(got);
    annibale_bb_poll();
    before = sends;
    queue_bind();
    answer(before, false, true);
    annibale_bb_poll();
    assert(sends == before + 1 && !bb_tx_count && drain(got) == 1);
    assert(got[0].txn == 51 && got[0].message == BBQ_WDS_BIND_MUX);
    assert(lines("local Bind failure") == 1);
    radio_diagnostics();
    /* WDS reconcile: IPv6-only runtime, IPv4 runtime, per-family teardown, and invalid IPv6 rejection */
    {
        ipa_stub = {};
        struct bbq_result r = {};
        r.slot = 1; r.wds_mux = 2; r.wds_ip_ver = 6; r.wds_event = BBQ_WDS_EVT_RUNTIME_OK;
        uint8_t v6_sdu[BBQ_SDU_HDR + 20 + 7] = { BBQ_RESPONSE, 1,0, 0x2d,0, 27,0,
            0x25, 17,0, 0x24,0x09,0x8a,0x00,0,0,0,0,0,0,0,0,0,0,0,1, 64,
            0x29, 4,0, 0x04,0x05,0,0 }; /* MTU 1284 */
        bb_wds_reconcile(&r, v6_sdu, sizeof(v6_sdu));
        assert(ipa_stub.fam_calls == 1 && ipa_stub.v4_calls == 0 && ipa_stub.last_mux == 2 &&
               ipa_stub.last_ver == 6 && ipa_stub.last_up && ipa_stub.last_mtu == 1284);
        /* IPv6 teardown must not disturb IPv4 on the same mux */
        r.wds_event = BBQ_WDS_EVT_DOWN;
        bb_wds_reconcile(&r, v6_sdu, BBQ_SDU_HDR);
        assert(ipa_stub.fam_calls == 2 && ipa_stub.v4_calls == 0 && ipa_stub.last_ver == 6 && !ipa_stub.last_up);
        /* IPv4 runtime */
        r.wds_ip_ver = 4; r.wds_event = BBQ_WDS_EVT_RUNTIME_OK;
        uint8_t v4_sdu[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 2,0, 0x2d,0, 7,0, 0x1e, 4,0, 0x0a,0,0,2 };
        bb_wds_reconcile(&r, v4_sdu, sizeof(v4_sdu));
        assert(ipa_stub.v4_calls == 1 && ipa_stub.fam_calls == 2 && ipa_stub.last_ip == 0x0200000au);
        /* IPv4 teardown must not disturb IPv6 on the same mux */
        r.wds_event = BBQ_WDS_EVT_DOWN;
        bb_wds_reconcile(&r, v4_sdu, BBQ_SDU_HDR);
        assert(ipa_stub.v4_calls == 2 && ipa_stub.fam_calls == 3 && ipa_stub.last_ver == 4 && !ipa_stub.last_up);
        /* invalid IPv6 prefix length (> 128) is rejected */
        v6_sdu[BBQ_SDU_HDR + 19] = 129;
        r.wds_ip_ver = 6; r.wds_event = BBQ_WDS_EVT_RUNTIME_OK;
        bb_wds_reconcile(&r, v6_sdu, sizeof(v6_sdu));
        assert(ipa_stub.fam_calls == 3 && ipa_stub.v4_calls == 2);
        /* WDS 0x20 failure with 3GPP verbose call end reason synthesizes WDS 0x22 disconnected ind */
        client ims_v4 = open_client(0, BBQ_SERVICE_WDS);
        int ims_slot = -1;
        for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
            if (bb_qmux.client[i].state == BBQ_OPEN && bb_qmux.client[i].service == BBQ_SERVICE_WDS &&
                bb_qmux.client[i].cid == ims_v4.cid) ims_slot = (int)i;
        }
        assert(ims_slot >= 0);
        drain(got);
        struct bbq_result rf = {};
        rf.slot = ims_slot; rf.channel = 0; rf.service = BBQ_SERVICE_WDS; rf.cid = ims_v4.cid;
        rf.wds_mux = 2; rf.wds_ip_ver = 4; rf.wds_event = BBQ_WDS_EVT_START_FAIL;
        uint8_t fail_3gpp[] = {
            BBQ_RESPONSE, 7,0, 0x20,0, 19,0,
            0x02, 4,0, 1,0, 0x0e,0,        /* Result: failure, QMI_ERR_CALL_FAILED */
            0x10, 2,0, 1,0,                /* Call end reason: 1 */
            0x11, 4,0, 6,0, 51,0,          /* Verbose reason: type=6 (3GPP), reason=51 (IPv6 only) */
        };
        bb_wds_reconcile(&rf, fail_3gpp, sizeof(fail_3gpp));
        assert(drain(got) == 1 && got[0].type == BBQ_INDICATION && got[0].service == BBQ_SERVICE_WDS &&
               got[0].cid == ims_v4.cid && got[0].message == 0x0022u);
        /* Non-3GPP/MobileIP verbose reason (e.g. type=2 Internal) must not synthesize 0x22 */
        fail_3gpp[BBQ_SDU_HDR + 15] = 2;
        bb_wds_reconcile(&rf, fail_3gpp, sizeof(fail_3gpp));
        assert(drain(got) == 0);
    }
    /* WDS IPA readiness gate: Bind waits while IPA is not ready; Start is rejected locally if IPA is not ready */
    {
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client data2 = open_client(0, BBQ_SERVICE_WDS);
        ipa_ready_stub = false;
        before = sends;
        uint8_t bind_q[] = {1,16,0,0,1,data2.cid, BBQ_REQUEST,61,0,0xa2,0,4,0, 0x11,1,0,1};
        host(0, bind_q, sizeof(bind_q));
        annibale_bb_poll();
        assert(sends == before && bb_tx_count == 1 && drain(got) == 0);
        /* Once IPA becomes ready, DPM/WDA format negotiation begins */
        ipa_ready_stub = true;
        annibale_bb_poll();
        assert(sends == before + 1 && sent[before].to == 43 && bb_tx_count == 1);
        answer(before, false, false);
        answer(before + 1, false, false);
        answer(before + 2, false, false);
        answer(before + 3, true, false);
        annibale_bb_poll();
        assert(sends == before + 5 && sent[before + 4].to == 40 && bb_tx_count == 0);
        /* Now simulate IPA dropping before WDS Start: Start must be rejected locally, never sent to MPSS */
        ipa_ready_stub = false;
        unsigned sends_before_start = sends;
        uint8_t start_q[] = {1,16,0,0,1,data2.cid, BBQ_REQUEST,62,0,0x20,0,4,0, 0x19,1,0,4};
        host(0, start_q, sizeof(start_q));
        annibale_bb_poll();
        assert(sends == sends_before_start && bb_tx_count == 0 && drain(got) == 1);
        assert(got[0].txn == 62 && got[0].message == BBQ_WDS_START_NETWORK);
        assert(lines("local Start failure") == 1);
        ipa_ready_stub = true;
    }
    /* Apple private AUDIO (0xe1) NotifyIpVersion (0x0038) returns QMI success locally */
    {
        drain(got);
        uint8_t audio_open[32];
        host(0, audio_open, get_client(audio_open, 0xe1));
        assert(drain(got) == 1);
        uint8_t audio_req[32];
        uint32_t an = qmi_request(audio_req, 0xe1, 1, 77, 0x0038u);
        host(0, audio_req, an);
        assert(drain(got) == 1 && got[0].service == 0xe1 && got[0].txn == 77 &&
               got[0].message == 0x0038u && got[0].err == 0u);
        an = qmi_request(audio_req, 0xe1, 1, 78, 0x0099u);
        host(0, audio_req, an);
        assert(drain(got) == 1 && got[0].service == 0xe1 && got[0].txn == 78 &&
               got[0].message == 0x0099u && got[0].err == BBQ_ERR_NOT_SUPPORTED);
    }
    /* Waffle DSDS: secondary NAS clients (sub=1) get their own shared QRTR port (m=1) isolated from primary (m=0) */
    {
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client p1 = open_client(0, 0x03);
        client s1 = open_client(0, 0x03);
        client s2 = open_client(1, 0x03);
        unsigned b0 = sends;
        assert(bind(p1, 80, 0x45, 0) == 0 && sends == b0 + 1);
        annibale_qrtr_port *pri_port = sent[b0].port;
        assert(bind(s1, 81, 0x45, 1) == 0 && sends == b0 + 2);
        annibale_qrtr_port *sec_port = sent[b0 + 1].port;
        assert(sec_port != pri_port && sec_port->open && pri_port->open);
        /* Do not complete the follower before a real bind result. */
        assert(bind(s2, 82, 0x45, 1) == 0 && sends == b0 + 2);
        deliver(sec_port, 41, BBQ_RESPONSE, bbq_rd16(sent[b0+1].data + 1), 0x45);
        assert(drain(got)==2 && got[0].err==0 && got[1].err==0);
        assert((got[0].txn==81 && got[1].txn==82) || (got[1].txn==81 && got[0].txn==82));
        /* secondary mixed 0x33 strips Apple TLV 0xa5 and sends standard TLV 0x31 on sec_port; Apple-only stays local */
        assert(prefs(s1, 83, 0xa4) == 1 && got[0].message == 0x33 && got[0].txn == 83 && sends == b0 + 2);
        assert(prefs(s1, 84, 0x31) == 0 && sends == b0 + 3 && sent[b0 + 2].port == sec_port);
        assert(sent[b0 + 2].len == BBQ_SDU_HDR + 4 && sent[b0 + 2].data[BBQ_SDU_HDR] == 0x31);
        /* response on sec_port routes back to s1 with client txn 84 */
        deliver(sec_port, 41, BBQ_RESPONSE, bbq_rd16(sent[b0 + 2].data + 1), 0x33);
        assert(drain(got) == 1 && got[0].service == 0x03 && got[0].cid == s1.cid && got[0].txn == 84);
        /* indications on pri_port reach ONLY p1; indications on sec_port reach ONLY s1 and s2 */
        deliver(pri_port, 41, BBQ_INDICATION, 0);
        assert(drain(got) == 1 && got[0].cid == p1.cid && got[0].type == BBQ_INDICATION);
        auto before_ind = bb_nas_delivery[1];
        deliver(sec_port, 41, BBQ_INDICATION, 0);
        assert(bb_nas_delivery[1].frames==before_ind.frames+1 &&
               bb_nas_delivery[1].eligible==before_ind.eligible+2 &&
               bb_nas_delivery[1].queued==before_ind.queued+2);
        unsigned sn = drain(got);
        assert(sn == 2 && ((got[0].cid == s1.cid && got[1].cid == s2.cid) || (got[0].cid == s2.cid && got[1].cid == s1.cid)));
        fail_alloc_once = true;
        deliver(sec_port, 41, BBQ_INDICATION, 0);
        assert(drain(got)==1 && bb_nas_delivery[1].eligible==before_ind.eligible+4 &&
               bb_nas_delivery[1].queued==before_ind.queued+3);
        char report[512];
        assert(annibale_bb_nas_delivery_status(report,sizeof report)>0 && strstr(report," mux1="));
        assert(annibale_bb_nas_delivery_status(report,4)<0);
        /* closing all secondary clients closes sec_port while keeping pri_port open */
        close_client(s1);
        close_client(s2);
        annibale_bb_poll();
        assert(!sec_port->open && pri_port->open && bb_nas_port_bound[1] == 0u);
        close_client(p1);
        annibale_bb_poll();
        assert(!pri_port->open && bb_nas_port_bound[0] == 0u);
        waffle_stub = false;
    }

    /* Problem 4 Fix 1: DMS ONLINE lookup fallback + Slot 2 ICCID/IMSI re-arming sub 1 usage preference */
    {
        waffle_stub = true;
        bb_usage_arg = 2u;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        assert(bb_usage[1].port == 0u && !bb_waffle_dms_online_req);

        /* DMS SetOperatingMode(0=ONLINE): reply triggers NAS server lookup (0:41) even with bb_usage[1].port == 0 */
        client dms = open_client(0, 0x02);
        uint8_t dms_on[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x02, dms.cid,
            BBQ_REQUEST, 10, 0, 0x2e, 0, 4, 0,
            0x01, 1, 0, 0x00,
        };
        host(0, dms_on, sizeof(dms_on));
        assert(bb_waffle_dms_online_req);
        unsigned b0 = sends;
        annibale_bb_poll();
        /* Poll before pri_port opens must NOT wipe bb_waffle_dms_online_req (Fix 3) */
        assert(bb_waffle_dms_online_req && sends == b0 + 1 && sent[b0].to == 46);
        uint8_t dms_resp[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 10, 0, 0x2e, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
        sent[b0].port->receive(sent[b0].port->context, 0, 46, dms_resp, sizeof(dms_resp));
        assert(drain(got) == 1 && got[0].service == 0x02 && got[0].message == 0x2e);
        assert(!bb_waffle_dms_online_req && bb_usage[1].want && bb_usage[1].port == 41u);
        /* Next poll opens bb_usage_port[1] and sends 0x45 bind(sub=1); answer OK -> sends 0x33 */
        b0 = sends;
        annibale_bb_poll();
        assert(sends == b0 + 1 && sent[b0].to == 41 && bbq_rd16(sent[b0].data + 3) == 0x45);
        annibale_qrtr_port *uport1 = sent[b0].port;
        uint8_t bind_ok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 1, 0, 0x45, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
        uport1->receive(uport1->context, 0, 41, bind_ok, sizeof(bind_ok));
        annibale_bb_poll();
        assert(sends == b0 + 2 && sent[b0 + 1].port == uport1 && bbq_rd16(sent[b0 + 1].data + 3) == 0x33);
        uint8_t pref_ok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 2, 0, 0x33, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
        uport1->receive(uport1->context, 0, 41, pref_ok, sizeof(pref_ok));
        assert(!bb_usage[1].want && bb_serving[1].pre_usage_sent && bb_waffle_sub1_usage_ok);

        /* With bb_waffle_sub1_usage_ok already true, Slot 2 EF_ICCID does NOT redundantly re-arm 0x33;
         * after DMS LPM (mode=1) clears sub1_usage_ok, Slot 2 EF_IMSI arms 0x33 once and duplicate reads do not. */
        bb_act.extended = true;
        bb_act.iccid2_known = false;
        bb_act.imsi2_known = false;
        client uim2 = open_client(0, 0x0b);
        auto send_uim_read = [&](uint16_t txn, uint8_t sess, uint16_t fid, const uint8_t *ef, uint16_t ef_len) {
            uint8_t req[BBQ_HDR + BBQ_SDU_HDR + 13];
            uint32_t tlen = 5u + 8u;
            uint32_t n = BBQ_HDR + BBQ_SDU_HDR + tlen;
            req[0] = 1; bbq_wr16(req + 1, n - 1); req[3] = 0; req[4] = 0x0b; req[5] = uim2.cid;
            req[6] = BBQ_REQUEST; bbq_wr16(req + 7, txn); bbq_wr16(req + 9, 0x0020u); bbq_wr16(req + 11, tlen);
            req[13] = 0x01; bbq_wr16(req + 14, 2); req[16] = sess; req[17] = 0;
            req[18] = 0x02; bbq_wr16(req + 19, 5); bbq_wr16(req + 21, fid); req[23] = 2; req[24] = 0x3f; req[25] = 0x00;
            unsigned s0 = sends;
            host(0, req, n);
            annibale_bb_poll();
            assert(sends == s0 + 1 && sent[s0].to == 42);
            uint8_t resp[64];
            uint32_t rtlen = 7u + 3u + 2u + ef_len;
            resp[0] = BBQ_RESPONSE; bbq_wr16(resp + 1, txn); bbq_wr16(resp + 3, 0x0020u); bbq_wr16(resp + 5, rtlen);
            resp[7] = 0x02; bbq_wr16(resp + 8, 4); bbq_wr16(resp + 10, 0); bbq_wr16(resp + 12, 0);
            resp[14] = 0x11; bbq_wr16(resp + 15, 2u + ef_len); bbq_wr16(resp + 17, ef_len);
            memcpy(resp + 19, ef, ef_len);
            sent[s0].port->receive(sent[s0].port->context, 0, 42, resp, BBQ_SDU_HDR + rtlen);
            drain(got);
        };
        const uint8_t iccid_ef[10] = { 0x98, 0x68, 0x03, 0x12, 0x34, 0x56, 0x78, 0x90, 0x12, 0x34 };
        send_uim_read(11, 7u, 0x2fe2u, iccid_ef, sizeof(iccid_ef));
        assert(bb_act.iccid2_known && !bb_usage[1].want);
        /* DMS LPM (mode=1) clears bb_waffle_sub1_usage_ok so Slot 2 EF_IMSI arms sub 1 0x33 once */
        uint8_t dms_lpm[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x02, dms.cid,
            BBQ_REQUEST, 15, 0, 0x2e, 0, 4, 0,
            0x01, 1, 0, 0x01,
        };
        host(0, dms_lpm, sizeof(dms_lpm));
        annibale_bb_poll();
        assert(!bb_waffle_sub1_usage_ok);
        const uint8_t imsi_ef[9] = { 8, 0x49, 0x06, 0x11, 0x23, 0x45, 0x67, 0x89, 0x01 };
        send_uim_read(13, 2u, 0x6f07u, imsi_ef, sizeof(imsi_ef));
        assert(bb_act.imsi2_known && bb_usage[1].want);
        b0 = sends;
        annibale_bb_poll();
        /* Previous 0x33 completion closed uport1 to free MPSS NAS client slots; re-arming reopens and binds 0x45 first. */
        assert(sends == b0 + 1 && sent[b0].port != uport1 && bbq_rd16(sent[b0].data + 3) == 0x45);
        uport1 = sent[b0].port;
        uport1->receive(uport1->context, 0, 41, bind_ok, sizeof(bind_ok));
        b0 = sends;
        annibale_bb_poll();
        assert(sends == b0 + 1 && sent[b0].port == uport1 && bbq_rd16(sent[b0].data + 3) == 0x33);
        uport1->receive(uport1->context, 0, 41, pref_ok, sizeof(pref_ok));
        assert(bb_waffle_sub1_usage_ok && bb_usage[1].close);
        annibale_bb_poll();
        assert(bb_usage_port[1] == NULL);
        /* Duplicate EF_IMSI read must NOT re-arm */
        send_uim_read(14, 2u, 0x6f07u, imsi_ef, sizeof(imsi_ef));
        assert(!bb_usage[1].want);

        /* Problem 4 Fix 2: bounded EAGAIN retry in bb_usage_poll() and bounded QMI error retry in bb_qrtr_usage_receive() */
        IOLockLock(bb_lock);
        bb_waffle_sub1_usage_ok = false;
        assert(bb_usage_arm_sub1("test-eagain"));
        IOLockUnlock(bb_lock);
        send_error = EAGAIN;
        b0 = sends;
        annibale_bb_poll();
        assert(sends == b0 && bb_usage[1].want && bb_usage[1].send_tries == 1u);
        uport1 = bb_usage_port[1];
        send_error = 0;
        annibale_bb_poll();
        assert(sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x45);
        uport1->receive(uport1->context, 0, 41, bind_ok, sizeof(bind_ok));
        b0 = sends;
        annibale_bb_poll();
        assert(sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x33 && !bb_usage[1].want && bb_usage[1].send_tries == 0u);
        /* Sustained EAGAIN stops after BB_USAGE_SEND_TRIES */
        IOLockLock(bb_lock);
        bb_waffle_sub1_usage_ok = false;
        assert(bb_usage_arm_sub1("test-eagain-cap"));
        IOLockUnlock(bb_lock);
        send_error = EAGAIN;
        for (unsigned i = 0; i < BB_USAGE_SEND_TRIES; i++) {
            annibale_bb_poll();
            assert(bb_usage[1].want);
        }
        annibale_bb_poll();
        assert(!bb_usage[1].want && bb_usage[1].send_tries == 0u);
        send_error = 0;

        /* QMI error 0x0003 on 0x33 schedules bounded retry after 1s; skips before deadline; stops after BB_USAGE_QMI_RETRIES */
        uint8_t pref_err[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 2, 0, 0x33, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x03, 0 };
        for (unsigned r = 0; r < BB_USAGE_QMI_RETRIES; r++) {
            uport1->receive(uport1->context, 0, 41, pref_err, sizeof(pref_err));
            assert(bb_usage[1].want && bb_usage[1].qmi_retries == r + 1u);
            b0 = sends;
            /* Before 1s deadline: skipped */
            annibale_bb_poll();
            assert(sends == b0 && bb_usage[1].want);
            /* After 1s deadline: sent */
            now_abs += 2ull * kSecondScale;
            annibale_bb_poll();
            assert(sends == b0 + 1 && sent[b0].port == uport1 && bbq_rd16(sent[b0].data + 3) == 0x33);
        }
        /* Next error exceeds BB_USAGE_QMI_RETRIES: closes port and does not re-arm */
        uport1->receive(uport1->context, 0, 41, pref_err, sizeof(pref_err));
        assert(!bb_usage[1].want && bb_usage[1].qmi_retries == BB_USAGE_QMI_RETRIES && bb_usage[1].close);
        annibale_bb_poll();
        assert(bb_usage_port[1] == NULL);
        /* QMI err=5 (CLIENT_IDS_EXHAUSTED) closes & unbinds before retry */
        IOLockLock(bb_lock);
        bb_usage[1].qmi_retries = 0u;
        bb_waffle_sub1_usage_ok = false;
        assert(bb_usage_arm_sub1("test-exh"));
        IOLockUnlock(bb_lock);
        b0 = sends;
        annibale_bb_poll();
        assert(bb_usage_port[1] != NULL && sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x45);
        uport1 = bb_usage_port[1];
        uport1->receive(uport1->context, 0, 41, bind_ok, sizeof(bind_ok));
        b0 = sends;
        annibale_bb_poll();
        assert(sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x33);
        uint8_t pref_exh[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 2, 0, 0x33, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x05, 0 };
        uport1->receive(uport1->context, 0, 41, pref_exh, sizeof(pref_exh));
        assert(bb_usage[1].want && bb_usage[1].close && !bb_usage[1].bound && bb_usage[1].qmi_retries == 1u);
        b0 = sends;
        annibale_bb_poll();
        assert(bb_usage_port[1] != uport1 && sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x45);
        uport1 = bb_usage_port[1];
        /* NO_EFFECT (0x001a) on 0x33 resets retries, closes port, and does NOT retry */
        uint8_t pref_noeff[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 2, 0, 0x33, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x1a, 0 };
        uport1->receive(uport1->context, 0, 41, pref_noeff, sizeof(pref_noeff));
        assert(!bb_usage[1].want && bb_usage[1].qmi_retries == 0u && bb_usage[1].close);
        annibale_bb_poll();
        assert(bb_usage_port[1] == NULL);
        /* NO_EFFECT (0x001a) on 0x45 treats bind as success and queues 0x33 */
        IOLockLock(bb_lock);
        bb_usage[1].bound = false;
        IOLockUnlock(bb_lock);
        uint8_t bind_noeff[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 1, 0, 0x45, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x1a, 0 };
        uport1->receive(uport1->context, 0, 41, bind_noeff, sizeof(bind_noeff));
        assert(bb_usage[1].bound && bb_usage[1].want && bb_usage[1].qmi_retries == 0u);
        b0 = sends;
        annibale_bb_poll();
        /* Reopening closed port resets bound -> sends 0x45 first, then 0x33 after bind_ok */
        assert(sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x45);
        uport1 = bb_usage_port[1];
        uport1->receive(uport1->context, 0, 41, bind_ok, sizeof(bind_ok));
        b0 = sends;
        annibale_bb_poll();
        assert(sends == b0 + 1 && bbq_rd16(sent[b0].data + 3) == 0x33);
        bb_usage_arg = 0u;
        bb_act.extended = false;
        waffle_stub = false;
    }

    /* Problem 4 Fix 3 & Fix 4: 0x45 error/malformed/timeout reset + truthful 0x0024 fanout */
    {
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client s1 = open_client(0, 0x03);
        client s2 = open_client(0, 0x03);
        /* Queue first 0x45 (sub=1) without polling yet: bb_nas_port_bound[1] == 1u while bb_mux_port[1] == NULL */
        uint8_t bq[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 90, 0, 0x45, 0, 4, 0,
            0x01, 1, 0, 1,
        };
        host(0, bq, sizeof(bq));
        assert(bb_nas_port_bound[1] == 1u && bb_mux_port[1] == NULL);
        unsigned b0 = sends;
        annibale_bb_poll();
        /* Poll opened sec_port without wiping bb_nas_port_bound[1] and forwarded 0x45 */
        assert(sends == b0 + 1 && bb_nas_port_bound[1] == 1u);
        annibale_qrtr_port *sec_port = sent[b0].port;
        uint16_t bind_mtxn = (uint16_t)bbq_rd16(sent[b0].data + 1);
        /* Malformed short 0x45 response (tlen > length - 7) must not OOB read or change bound state */
        uint8_t bad45[BBQ_SDU_HDR + 2] = { BBQ_RESPONSE, (uint8_t)bind_mtxn, (uint8_t)(bind_mtxn >> 8), 0x45, 0, 99, 0, 0x02, 4 };
        sec_port->receive(sec_port->context, 0, 41, bad45, sizeof(bad45));
        assert(bb_nas_port_bound[1] == 1u && drain(got) == 0);
        /* A structurally valid but wrong-endpoint, unmatched, or stale
         * BindSubscription response must not advance the real mux cache.
         * Such a false transition would make later clients receive local OK
         * despite an unconfirmed modem subscription. */
        uint8_t unrelated45[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)bind_mtxn, (uint8_t)(bind_mtxn >> 8), 0x45, 0, 7, 0,
            0x02, 4, 0, 0, 0, 0, 0 };
        sec_port->receive(sec_port->context, 1, 41, unrelated45, sizeof(unrelated45));
        assert(bb_nas_port_bound[1] == 1u && bbq_mux_find(&bb_qmux.mux[1], bind_mtxn) != BBQ_NULL && drain(got) == 0);
        sec_port->receive(sec_port->context, 0, 42, unrelated45, sizeof(unrelated45));
        assert(bb_nas_port_bound[1] == 1u && bbq_mux_find(&bb_qmux.mux[1], bind_mtxn) != BBQ_NULL && drain(got) == 0);
        uint16_t stray = 0xc001u;
        assert(bbq_mux_find(&bb_qmux.mux[1], stray) == BBQ_NULL);
        bbq_wr16(unrelated45+1,stray);
        sec_port->receive(sec_port->context, 0, 41, unrelated45, sizeof(unrelated45));
        assert(bb_nas_port_bound[1] == 1u && drain(got)==0);
        bbq_wr16(unrelated45+1,0xfff1u);
        sec_port->receive(sec_port->context, 0, 41, unrelated45, sizeof(unrelated45));
        assert(bb_nas_port_bound[1] == 1u && !bb_nas_port_rebind_inflight[1] && drain(got)==0);
        /* Duplicate result TLVs are malformed and must not confirm or
         * consume the genuine pending request. */
        uint8_t duplicate45[BBQ_SDU_HDR+14] = { BBQ_RESPONSE,(uint8_t)bind_mtxn,(uint8_t)(bind_mtxn>>8),0x45,0,14,0,
            0x02,4,0,0,0,0,0,0x02,4,0,1,0,3,0 };
        sec_port->receive(sec_port->context,0,41,duplicate45,sizeof(duplicate45));
        assert(bb_nas_port_bound[1]==1u && bbq_mux_find(&bb_qmux.mux[1],bind_mtxn)!=BBQ_NULL && drain(got)==0);
        /* QMI error on first 0x45 resets bb_nas_port_bound[1] = 0u so next 0x45 forwards */
        uint8_t err45[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)bind_mtxn, (uint8_t)(bind_mtxn >> 8), 0x45, 0, 7, 0,
            0x02, 4, 0, 1, 0, 0x03, 0 };
        sec_port->receive(sec_port->context, 0, 41, err45, sizeof(err45));
        assert(bb_nas_port_bound[1] == 0u && drain(got) == 1 && got[0].err == 0x0003u);
        /* Retry 0x45 from s2 now forwards; OK response promotes bb_nas_port_bound[1] = 2u */
        assert(bind(s2, 91, 0x45, 1) == 0 && sends == b0 + 2 && bb_nas_port_bound[1] == 1u);
        uint16_t bind_mtxn2 = (uint16_t)bbq_rd16(sent[b0 + 1].data + 1);
        uint8_t ok45[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)bind_mtxn2, (uint8_t)(bind_mtxn2 >> 8), 0x45, 0, 7, 0,
            0x02, 4, 0, 0, 0, 0, 0 };
        sec_port->receive(sec_port->context, 0, 41, ok45, sizeof(ok45));
        assert(bb_nas_port_bound[1] == 2u && drain(got) == 1 && got[0].err == 0u);
        /* Subsequent 0x45 from s1 answers OK locally */
        assert(bind(s1, 92, 0x45, 1) == 1 && got[0].err == 0u && sends == b0 + 2);

        /* NAS 0x0024 (reg=1, rat=0x0c) on sec_port with 2 open sub 1 clients:
         * fan out exactly the actual indication, never synthesize 0x0074. */
        uint8_t ind24[BBQ_SDU_HDR + 9] = {
            BBQ_INDICATION, 0, 0, 0x24, 0, 9, 0,
            0x01, 6, 0, 1, 0, 1, 1, 1, 0x0c,
        };
        sec_port->receive(sec_port->context, 0, 41, ind24, sizeof(ind24));
        unsigned dn = drain(got);
        assert(dn == 2);
        assert(got[0].message == 0x0024u && got[1].message == 0x0024u);
        assert(got[0].cid == s1.cid && got[1].cid == s2.cid);

        /* Real NAS mux 1, two clients on the same QMUX channel 0:
         * count each modem signal frame once, not as two SIM reports. */
        uint8_t ind51[]={ BBQ_INDICATION,0,0,0x51,0,7,0,0x17,4,0,0xb7,0xff,0,0 };
        uint8_t original51[sizeof(ind51)];memcpy(original51,ind51,sizeof(ind51));
        sec_port->receive(sec_port->context,0,41,ind51,sizeof(ind51));
        assert(drain(got)==2&&memcmp(ind51,original51,sizeof(ind51))==0);
        assert(bb_nas_radio[1][BB_NAS_SIGNAL].ok==1u&&bb_nas_radio[1][BB_NAS_SIGNAL].value.nr_rsrp==-73);
        assert(bb_nas_radio[0][BB_NAS_SIGNAL].ok==0u);
        char radio[1536]; unsigned sent_before=sends;
        assert(annibale_bb_radio_status(radio,sizeof(radio))>0&&sends==sent_before);
        assert(std::string(radio).find(" nas1_sig=1,0,0,0,4,-1,-999,-73")!=std::string::npos);
        now_abs+=10000000u;
        assert(annibale_bb_radio_status(radio,sizeof(radio))>0&&std::string(radio).find(" nas1_sig=1,0,0,10,4,-1,-999,-73")!=std::string::npos);
        uint8_t dup51[]={ BBQ_INDICATION,0,0,0x51,0,14,0,0x17,4,0,0xb7,0xff,0,0,0x17,4,0,0xb7,0xff,0,0 };
        sec_port->receive(sec_port->context,0,41,dup51,sizeof(dup51));
        assert(drain(got)==2&&bb_nas_radio[1][BB_NAS_SIGNAL].invalid==1u&&!bb_nas_radio[1][BB_NAS_SIGNAL].have_last);
        assert(annibale_bb_radio_status(radio,sizeof(radio))>0&&std::string(radio).find(" nas1_sig=1,0,1,-1,-1,-1,-999,-999")!=std::string::npos);
        /* A rejected node/endpoint must not count as a signal witness. */
        sec_port->receive(sec_port->context,1,41,ind51,sizeof(ind51));
        assert(drain(got)==0&&bb_nas_radio[1][BB_NAS_SIGNAL].ok==1u);

        close_client(s1);
        close_client(s2);
        annibale_bb_poll();
        assert(!sec_port->open && bb_nas_port_bound[1] == 0u);
        assert(bb_nas_radio[1][BB_NAS_SIGNAL].ok==0u&&!bb_nas_radio[1][BB_NAS_SIGNAL].have_last);
        waffle_stub = false;
    }

    /* A selected-endpoint late bind result whose old host request already
     * received a timeout must not confirm a newer pending binding. */
    {
        waffle_stub=true;
        annibale_bb_modem_reset();drain(got);annibale_bb_poll();
        client oldc=open_client(0,0x03), fresh=open_client(0,0x03);
        unsigned before=sends;
        assert(bind(oldc,93,0x45,1)==0&&sends==before+1&&bb_nas_port_bound[1]==1u);
        annibale_qrtr_port *nasport=sent[before].port;
        const uint16_t oldwire=(uint16_t)bbq_rd16(sent[before].data+1);
        now_abs+=(BB_ANSWER_SECONDS+1ull)*kSecondScale;
        annibale_bb_poll();
        assert(bb_nas_port_bound[1]==0u&&drain(got)==1&&got[0].txn==93&&got[0].err==BBQ_ERR_NOT_SUPPORTED);
        assert(bind(fresh,94,0x45,1)==0&&sends==before+2&&bb_nas_port_bound[1]==1u);
        const uint16_t newwire=(uint16_t)bbq_rd16(sent[before+1].data+1);
        assert(oldwire!=newwire&&sent[before+1].port==nasport);
        uint8_t reply[]={BBQ_RESPONSE,(uint8_t)oldwire,(uint8_t)(oldwire>>8),0x45,0,7,0,
            0x02,4,0,0,0,0,0};
        nasport->receive(nasport->context,0,41,reply,sizeof(reply));
        assert(bb_nas_port_bound[1]==1u&&drain(got)==0&&bbq_mux_find(&bb_qmux.mux[1],newwire)!=BBQ_NULL);
        bbq_wr16(reply+1,newwire);
        nasport->receive(nasport->context,0,41,reply,sizeof(reply));
        assert(bb_nas_port_bound[1]==2u&&drain(got)==1&&got[0].txn==94&&got[0].err==0);
        close_client(oldc);close_client(fresh);annibale_bb_poll();
        assert(!nasport->open&&bb_nas_port_bound[1]==0u);
        waffle_stub=false;
    }

    /* Pending-record capacity: deliberately saturate the host fixture's
     * bounded table around one real worker bind, then let the production
     * worker allocate its next record. An evicted exact bind cannot leave
     * a permanent unconfirmable pending cache or promote on a late reply. */
    {
        waffle_stub=true;
        annibale_bb_modem_reset();drain(got);annibale_bb_poll();
        client sec=open_client(0,0x03), primary=open_client(1,0x03);
        unsigned sb=sends;
        assert(bind(sec,95,0x45,1)==0 && sends==sb+1 && bb_nas_port_bound[1]==1u);
        annibale_qrtr_port *port=sent[sb].port;
        const uint16_t wire=(uint16_t)bbq_rd16(sent[sb].data+1);
        const int ps=bbq_find_client(&bb_qmux,primary.channel,primary.service,primary.cid);assert(ps>=0);
        unsigned fill=0;
        IOLockLock(bb_lock);
        for (unsigned i=0;i<BB_PENDING;i++){
            struct bb_pending &e=bb_pending[i];
            if(e.generation)continue;
            e.generation=bb_qmux.client[ps].generation;e.due=now_abs+(BB_ANSWER_SECONDS+10ull)*kSecondScale;
            e.slot=(uint32_t)ps;e.txn=(uint16_t)(0x8000u+i);e.message=0x4du;e.mux_txn=0;e.service=0x03u;
            e.cid=primary.cid;e.nas_sub=0;e.mux=0;e.answered=false;e.late_state=BB_LATE_NORMAL;
            fill++;
        }
        IOLockUnlock(bb_lock);
        assert(fill==BB_PENDING-1u);
        request(primary,96);annibale_bb_poll();
        assert(bb_nas_port_bound[1]==0u&&sends==sb+2);
        uint8_t reply[]={BBQ_RESPONSE,(uint8_t)wire,(uint8_t)(wire>>8),0x45,0,7,0,
            0x02,4,0,0,0,0,0};
        port->receive(port->context,0,41,reply,sizeof(reply));
        assert(bb_nas_port_bound[1]==0u&&drain(got)==1&&got[0].err==0u);
        close_client(sec);close_client(primary);annibale_bb_poll();
        annibale_bb_modem_reset();drain(got);annibale_bb_poll();
        waffle_stub=false;
    }

    /* Problem 1 Part A: Apple QMI NAS 0x5556 <-> 0x0043 translation + 0x5557 OK (Waffle) vs NOT_SUPPORTED (K90) */
    {
        /* K90: 0x5556 and 0x5557 both return BBQ_ERR_NOT_SUPPORTED (0x5e) locally */
        waffle_stub = false;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client k90_nas = open_client(0, 0x03);
        unsigned b0 = sends;
        uint8_t q[32];
        host(0, q, qmi_request(q, 0x03, k90_nas.cid, 200, 0x5557u));
        assert(drain(got) == 1 && got[0].message == 0x5557u && got[0].txn == 200 && got[0].err == BBQ_ERR_NOT_SUPPORTED);
        host(0, q, qmi_request(q, 0x03, k90_nas.cid, 201, 0x5556u));
        assert(drain(got) == 1 && got[0].message == 0x5556u && got[0].txn == 201 && got[0].err == BBQ_ERR_NOT_SUPPORTED);
        annibale_bb_poll();
        assert(sends == b0);

        /* Waffle: 0x5557 OK locally; 0x5556 translates outbound -> 0x0043 and inbound -> 0x5556 (LTE, NR5G, both, errors) */
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client p0 = open_client(0, 0x03);
        client s1 = open_client(1, 0x03);
        b0 = sends;
        assert(bind(p0, 210, 0x45, 0) == 0 && sends == b0 + 1);
        annibale_qrtr_port *pri_port = sent[b0].port;
        assert(bind(s1, 211, 0x45, 1) == 0 && sends == b0 + 2);
        annibale_qrtr_port *sec_port = sent[b0 + 1].port;

        /* 0x5557 -> local OK (0) */
        host(0, q, qmi_request(q, 0x03, p0.cid, 212, 0x5557u));
        assert(drain(got) == 1 && got[0].message == 0x5557u && got[0].txn == 212 && got[0].err == 0u);
        annibale_bb_poll();
        assert(sends == b0 + 2);

        /* 1) LTE serving cell (TLV 0x13 + TLV 0x1e ext EARFCN=38400 -> Band 39 -> wire 38) + 1 neighbor (TLV 0xd4) */
        size_t log_start = logged.size();
        host(0, q, qmi_request(q, 0x03, p0.cid, 213, 0x5556u));
        annibale_bb_poll();
        assert(sends == b0 + 3 && sent[b0 + 2].port == pri_port && sent[b0 + 2].len == BBQ_SDU_HDR);
        assert(sent[b0 + 2].data[0] == BBQ_REQUEST && bbq_rd16(sent[b0 + 2].data + 3) == 0x0043u && bbq_rd16(sent[b0 + 2].data + 5) == 0u);
        uint16_t mtxn = (uint16_t)bbq_rd16(sent[b0 + 2].data + 1);
        uint8_t lte_sdu[128];
        uint32_t off = BBQ_SDU_HDR;
        /* TLV 0x02 Result OK */
        lte_sdu[off++] = 0x02; bbq_wr16(lte_sdu + off, 4); off += 2; bbq_wr16(lte_sdu + off, 0); off += 2; bbq_wr16(lte_sdu + off, 0); off += 2;
        /* TLV 0x13: 19 + 2*10 = 39 bytes: ue_idle=0, PLMN=460-00 (0x64,0xf0,0x00), TAC=0x1234, CID=0x01234567, earfcn=100, pci=200, 2 cells */
        uint8_t t13[39] = {};
        t13[0] = 0; t13[1] = 0x64; t13[2] = 0xf0; t13[3] = 0x00;
        bbq_wr16(t13 + 4, 0x1234u);
        bbq_wr32(t13 + 6, 0x01234567u);
        bbq_wr16(t13 + 10, 100u);
        bbq_wr16(t13 + 12, 200u);
        t13[18] = 2u;
        /* cell 0: serving pci=200 (skipped in 0xd4) */
        bbq_wr16(t13 + 19, 200u); bbq_wr16(t13 + 21, (uint16_t)(int16_t)-100); bbq_wr16(t13 + 23, (uint16_t)(int16_t)-850);
        /* cell 1: neighbor pci=201, rsrq=-125 (-12.5 dB -> -12), rsrp=-955 (-95.5 dBm -> -95) */
        bbq_wr16(t13 + 29, 201u); bbq_wr16(t13 + 31, (uint16_t)(int16_t)-125); bbq_wr16(t13 + 33, (uint16_t)(int16_t)-955);
        lte_sdu[off++] = 0x13; bbq_wr16(lte_sdu + off, sizeof(t13)); off += 2; memcpy(lte_sdu + off, t13, sizeof(t13)); off += sizeof(t13);
        /* TLV 0x1e: ext EARFCN = 38400 (Band 39) */
        lte_sdu[off++] = 0x1e; bbq_wr16(lte_sdu + off, 4); off += 2; bbq_wr32(lte_sdu + off, 38400u); off += 4;
        lte_sdu[0] = BBQ_RESPONSE; bbq_wr16(lte_sdu + 1, mtxn); bbq_wr16(lte_sdu + 3, 0x0043u); bbq_wr16(lte_sdu + 5, off - BBQ_SDU_HDR);
        pri_port->receive(pri_port->context, 0, 41, lte_sdu, off);

        uint8_t raw[512];
        uint32_t raw_len = 0;
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        assert(raw[4] == 0x03 && raw[5] == p0.cid && raw[6] == BBQ_RESPONSE);
        assert(bbq_rd16(raw + 7) == 213u && bbq_rd16(raw + 9) == 0x5556u);
        uint32_t r_tlen = bbq_rd16(raw + 11);
        assert(BBQ_HDR + BBQ_SDU_HDR + r_tlen == raw_len);
        const uint8_t *r_tlvs = raw + BBQ_HDR + BBQ_SDU_HDR;
        uint32_t vlen = 0;
        const uint8_t *res_v = bbq_tlv(r_tlvs, r_tlen, 0x02u, &vlen);
        assert(res_v != NULL && vlen == 4u && bbq_rd16(res_v) == 0u && bbq_rd16(res_v + 2) == 0u);
        const uint8_t *d3 = bbq_tlv(r_tlvs, r_tlen, 0xd3u, &vlen);
        assert(d3 != NULL && vlen == 51u);
        uint8_t expect_d3[51] = {};
        expect_d3[0] = 1u;
        bbq_wr16(expect_d3 + 1 + 0x00, 0u);
        bbq_wr16(expect_d3 + 1 + 0x02, 460u);
        bbq_wr16(expect_d3 + 1 + 0x04, 0u);
        expect_d3[1 + 0x06] = 38u; /* Band 39 - 1 */
        bbq_wr32(expect_d3 + 1 + 0x07, 0x1234u);
        bbq_wr32(expect_d3 + 1 + 0x0b, 0x01234567u);
        bbq_wr32(expect_d3 + 1 + 0x0f, 38400u);
        bbq_wr16(expect_d3 + 1 + 0x13, 200u);
        assert(memcmp(d3, expect_d3, sizeof(expect_d3)) == 0);
        const uint8_t *d4 = bbq_tlv(r_tlvs, r_tlen, 0xd4u, &vlen);
        assert(d4 != NULL && vlen == 28u);
        uint8_t expect_d4[28] = {};
        expect_d4[0] = 1u;
        bbq_wr32(expect_d4 + 1 + 0x00, 38400u);
        bbq_wr16(expect_d4 + 1 + 0x04, 201u);
        bbq_wr16(expect_d4 + 1 + 0x06, (uint16_t)(int16_t)-95);
        bbq_wr16(expect_d4 + 1 + 0x08, (uint16_t)(int16_t)-12);
        assert(memcmp(d4, expect_d4, sizeof(expect_d4)) == 0);
        /* Privacy check: no MCC/TAC/CellID in logs */
        assert(logged.find("460", log_start) == std::string::npos);
        assert(logged.find("1234567", log_start) == std::string::npos);

        /* 2) NR5G SA serving cell (TLV 0x2e NR-ARFCN=633984 -> n78 + TLV 0x2f 22B MCC=460 MNC=11) on sub 1 sec_port */
        host(1, q, qmi_request(q, 0x03, s1.cid, 214, 0x5556u));
        annibale_bb_poll();
        assert(sends == b0 + 4 && sent[b0 + 3].port == sec_port && bbq_rd16(sent[b0 + 3].data + 3) == 0x0043u);
        mtxn = (uint16_t)bbq_rd16(sent[b0 + 3].data + 1);
        uint8_t nr_sdu[128];
        off = BBQ_SDU_HDR;
        nr_sdu[off++] = 0x02; bbq_wr16(nr_sdu + off, 4); off += 2; bbq_wr16(nr_sdu + off, 0); off += 2; bbq_wr16(nr_sdu + off, 0); off += 2;
        nr_sdu[off++] = 0x2e; bbq_wr16(nr_sdu + off, 4); off += 2; bbq_wr32(nr_sdu + off, 633984u); off += 4;
        uint8_t t2f[22] = {
            0x64, 0xf0, 0x11,                   /* MCC=460, MNC=11 */
            0x00, 0x57, 0x2a,                   /* 3GPP big-endian 24-bit TAC = 0x00572a */
            0x11, 0x22, 0x33, 0x44, 0x05, 0, 0, 0, /* 64-bit NCI = 0x0544332211 */
            0x33, 0x02,                         /* PCI = 563 */
            0x5b, 0xff, 0x8a, 0xfb, 0x7b, 0x00,
        };
        nr_sdu[off++] = 0x2f; bbq_wr16(nr_sdu + off, sizeof(t2f)); off += 2; memcpy(nr_sdu + off, t2f, sizeof(t2f)); off += sizeof(t2f);
        nr_sdu[0] = BBQ_RESPONSE; bbq_wr16(nr_sdu + 1, mtxn); bbq_wr16(nr_sdu + 3, 0x0043u); bbq_wr16(nr_sdu + 5, off - BBQ_SDU_HDR);
        sec_port->receive(sec_port->context, 0, 41, nr_sdu, off);

        assert(drain_one_raw(1, raw, sizeof(raw), &raw_len));
        assert(raw[4] == 0x03 && raw[5] == s1.cid && raw[6] == BBQ_RESPONSE);
        assert(bbq_rd16(raw + 7) == 214u && bbq_rd16(raw + 9) == 0x5556u);
        r_tlen = bbq_rd16(raw + 11);
        r_tlvs = raw + BBQ_HDR + BBQ_SDU_HDR;
        const uint8_t *e4 = bbq_tlv(r_tlvs, r_tlen, 0xe4u, &vlen);
        assert(e4 != NULL && vlen == 57u);
        uint8_t expect_e4[57] = {};
        expect_e4[0] = 1u;
        bbq_wr16(expect_e4 + 1 + 0x00, 0u);
        bbq_wr16(expect_e4 + 1 + 0x02, 460u);
        bbq_wr16(expect_e4 + 1 + 0x04, 11u);
        bbq_wr16(expect_e4 + 1 + 0x06, 78u); /* direct n78, NO -1 */
        bbq_wr32(expect_e4 + 1 + 0x08, 0x00572au);
        bb_wr64(expect_e4 + 1 + 0x0c, 0x0000000544332211ULL);
        bbq_wr32(expect_e4 + 1 + 0x14, 633984u);
        bbq_wr16(expect_e4 + 1 + 0x18, 563u);
        bbq_wr32(expect_e4 + 1 + 0x30, 1u); /* nr_freq_type = 1 */
        assert(memcmp(e4, expect_e4, sizeof(expect_e4)) == 0);
        const uint8_t *e5 = bbq_tlv(r_tlvs, r_tlen, 0xe5u, &vlen);
        assert(e5 != NULL && vlen == 27u);
        uint8_t expect_e5[27] = {};
        expect_e5[0] = 1u;
        bbq_wr32(expect_e5 + 1 + 0x00, 633984u);
        bbq_wr16(expect_e5 + 1 + 0x04, 563u);
        bbq_wr16(expect_e5 + 1 + 0x06, (uint16_t)(int16_t)-114); /* -1142 / 10 */
        bbq_wr16(expect_e5 + 1 + 0x08, (uint16_t)(int16_t)-16);  /* -165 / 10 */
        expect_e5[1 + 0x0a] = 0u; /* scs */
        expect_e5[1 + 0x0b] = 1u; /* is_sa */
        assert(memcmp(e5, expect_e5, sizeof(expect_e5)) == 0);

        /* 3) Both LTE + NR5G together in one 0x0043 response (with invalid TLV 0x1e=0xffffffff & NR TAC 0xffffff->0) */
        host(0, q, qmi_request(q, 0x03, p0.cid, 215, 0x5556u));
        annibale_bb_poll();
        assert(sends == b0 + 5 && sent[b0 + 4].port == pri_port);
        mtxn = (uint16_t)bbq_rd16(sent[b0 + 4].data + 1);
        uint8_t both_sdu[160];
        off = BBQ_SDU_HDR;
        both_sdu[off++] = 0x02; bbq_wr16(both_sdu + off, 4); off += 2; bbq_wr16(both_sdu + off, 0); off += 2; bbq_wr16(both_sdu + off, 0); off += 2;
        both_sdu[off++] = 0x13; bbq_wr16(both_sdu + off, sizeof(t13)); off += 2; memcpy(both_sdu + off, t13, sizeof(t13)); off += sizeof(t13);
        both_sdu[off++] = 0x1e; bbq_wr16(both_sdu + off, 4); off += 2; bbq_wr32(both_sdu + off, 0xffffffffu); off += 4; /* invalid ext_earfcn ignored */
        both_sdu[off++] = 0x2e; bbq_wr16(both_sdu + off, 4); off += 2; bbq_wr32(both_sdu + off, 504990u); off += 4; /* n41 */
        uint8_t t2f_unk[22];
        memcpy(t2f_unk, t2f, sizeof(t2f_unk));
        t2f_unk[3] = 0xffu; t2f_unk[4] = 0xffu; t2f_unk[5] = 0xffu; /* unknown NR TAC -> 0 */
        both_sdu[off++] = 0x2f; bbq_wr16(both_sdu + off, sizeof(t2f_unk)); off += 2; memcpy(both_sdu + off, t2f_unk, sizeof(t2f_unk)); off += sizeof(t2f_unk);
        both_sdu[0] = BBQ_RESPONSE; bbq_wr16(both_sdu + 1, mtxn); bbq_wr16(both_sdu + 3, 0x0043u); bbq_wr16(both_sdu + 5, off - BBQ_SDU_HDR);
        pri_port->receive(pri_port->context, 0, 41, both_sdu, off);
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        r_tlen = bbq_rd16(raw + 11);
        r_tlvs = raw + BBQ_HDR + BBQ_SDU_HDR;
        d3 = bbq_tlv(r_tlvs, r_tlen, 0xd3u, &vlen);
        assert(d3 != NULL && vlen == 51u && d3[1 + 0x06] == 0u && bbq_rd32(d3 + 1 + 0x0f) == 100u); /* Band 1 - 1 = 0 */
        e4 = bbq_tlv(r_tlvs, r_tlen, 0xe4u, &vlen);
        assert(e4 != NULL && vlen == 57u && bbq_rd16(e4 + 1 + 0x06) == 41u && bbq_rd32(e4 + 1 + 0x08) == 0u); /* direct n41, TAC 0xffffff->0 */

        /* 4) INFO_UNAVAILABLE (0x004a) -> BBQ_ERR_NONE (0) with 0 cell TLVs */
        host(0, q, qmi_request(q, 0x03, p0.cid, 216, 0x5556u));
        annibale_bb_poll();
        assert(sends == b0 + 6);
        mtxn = (uint16_t)bbq_rd16(sent[b0 + 5].data + 1);
        uint8_t unavail[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)mtxn, (uint8_t)(mtxn >> 8), 0x43, 0, 7, 0,
            0x02, 4, 0, 1, 0, 0x4a, 0 };
        pri_port->receive(pri_port->context, 0, 41, unavail, sizeof(unavail));
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        assert(bbq_rd16(raw + 7) == 216u && bbq_rd16(raw + 9) == 0x5556u && bbq_rd16(raw + 11) == 7u);
        assert(bbq_rd16(raw + 16) == 0u && bbq_rd16(raw + 18) == 0u);

        /* 5) Other error (0x0003) -> preserved with message 0x5556 */
        host(0, q, qmi_request(q, 0x03, p0.cid, 217, 0x5556u));
        annibale_bb_poll();
        assert(sends == b0 + 7);
        mtxn = (uint16_t)bbq_rd16(sent[b0 + 6].data + 1);
        uint8_t err43[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)mtxn, (uint8_t)(mtxn >> 8), 0x43, 0, 7, 0,
            0x02, 4, 0, 1, 0, 0x03, 0 };
        pri_port->receive(pri_port->context, 0, 41, err43, sizeof(err43));
        assert(drain(got) == 1 && got[0].message == 0x5556u && got[0].txn == 217u && got[0].err == 0x0003u);

        /* 6) Direct standard 0x0043 passes through untouched as 0x0043 */
        host(0, q, qmi_request(q, 0x03, p0.cid, 218, 0x0043u));
        annibale_bb_poll();
        assert(sends == b0 + 8);
        mtxn = (uint16_t)bbq_rd16(sent[b0 + 7].data + 1);
        uint8_t direct43[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)mtxn, (uint8_t)(mtxn >> 8), 0x43, 0, 7, 0,
            0x02, 4, 0, 0, 0, 0, 0 };
        pri_port->receive(pri_port->context, 0, 41, direct43, sizeof(direct43));
        assert(drain(got) == 1 && got[0].message == 0x0043u && got[0].txn == 218u && got[0].err == 0u);

        close_client(p0);
        close_client(s1);
        annibale_bb_poll();
        waffle_stub = false;
    }

    /* Phase 3 Fix 1: bb_queue_tx() full-queue (BB_TX=128) rollback of bb_nas_port_bound[1] and bb_nas_cell_trans[] */
    {
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client s1 = open_client(0, 0x03);
        client filler = open_client(0, 0x0b);
        for (unsigned i = 0; i < BB_TX; i++) {
            request(filler, 1000u + i);
        }
        assert(bb_tx_count == BB_TX && bb_nas_port_bound[1] == 0u);
        uint32_t drop0 = bb_tx_dropped;
        /* 0x0045 (sub=1) dropped by full TX queue must roll back bb_nas_port_bound[1] to 0u */
        uint8_t bq[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 44, 1, 0x45, 0, 4, 0,
            0x01, 1, 0, 1,
        };
        host(0, bq, sizeof(bq));
        assert(bb_tx_count == BB_TX && bb_tx_dropped == drop0 + 1u);
        assert(bb_nas_port_bound[1] == 0u && drain(got) == 0);
        /* 0x5556->0x0043 dropped by full TX queue must roll back bb_nas_cell_trans[] */
        uint8_t q[32];
        host(0, q, qmi_request(q, 0x03, s1.cid, 305, 0x5556u));
        assert(bb_tx_count == BB_TX && bb_tx_dropped == drop0 + 2u);
        for (unsigned i = 0; i < BB_CELL_TRANS_MAX; i++) {
            assert(!bb_nas_cell_trans[i].used);
        }
        /* Modem reset + poll drains and frees all BB_TX queued buffers without leaking */
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        assert(bb_tx_count == 0u);
        waffle_stub = false;
    }

    /* Phase 3 Fix 2: deduplicated client C2 recovers via bridge-originated 0x0045 when C1's in-flight 0x0045 fails */
    {
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client c1 = open_client(0, 0x03);
        client c2 = open_client(1, 0x03);
        unsigned b0 = sends;
        assert(bind(c1, 310, 0x45, 1) == 0 && sends == b0 + 1);
        annibale_qrtr_port *sec_port = sent[b0].port;
        uint16_t c1_mtxn = (uint16_t)bbq_rd16(sent[b0].data + 1);
        assert(bb_nas_port_bound[1] == 1u && !bb_nas_port_bind_dedup[1]);
        /* C2 sends concurrent 0x0045 (sub=1): waits on the same wire operation */
        assert(bind(c2, 311, 0x45, 1) == 0);
        assert(sends == b0 + 1 && bb_nas_port_bind_dedup[1]);
        /* MPSS rejects C1's 0x0045 with QMI error 0x0003 */
        uint8_t err45[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)c1_mtxn, (uint8_t)(c1_mtxn >> 8), 0x45, 0, 7, 0,
            0x02, 4, 0, 1, 0, 0x03, 0 };
        sec_port->receive(sec_port->context, 0, 41, err45, sizeof(err45));
        assert(drain(got) == 2 && got[0].cid == c1.cid && got[0].txn == 310 && got[0].err == 0x0003u);
        assert(got[1].cid == c2.cid && got[1].txn == 311 && got[1].err == 0x0003u);
        assert(bb_nas_port_bound[1] == 0u && bb_nas_port_rebind_want[1] && annibale_bb_pending() != 0);
        /* Next poll sends bridge-originated recovery 0x0045 (txn 0xfff1) on sec_port */
        uint32_t mux_drops0 = bb_qmux.mux[1].dropped;
        annibale_bb_poll();
        assert(sends == b0 + 2 && sent[b0 + 1].port == sec_port && sent[b0 + 1].to == 41);
        assert(bbq_rd16(sent[b0 + 1].data + 1) == 0xfff1u && bbq_rd16(sent[b0 + 1].data + 3) == 0x0045u);
        assert(sent[b0 + 1].len == BBQ_SDU_HDR + 4u && sent[b0 + 1].data[10] == 1u);
        assert(bb_nas_port_bound[1] == 1u && bb_nas_port_rebind_tries[1] == 1u && !bb_nas_port_rebind_want[1]);
        /* First recovery error retries cleanly without spurious client frame or mux drop */
        uint8_t rerr[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 0xf1, 0xff, 0x45, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x03, 0 };
        sec_port->receive(sec_port->context, 0, 41, rerr, sizeof(rerr));
        assert(drain(got) == 0 && bb_qmux.mux[1].dropped == mux_drops0);
        assert(bb_nas_port_bound[1] == 0u && bb_nas_port_rebind_want[1]);
        annibale_bb_poll();
        assert(sends == b0 + 3 && sent[b0 + 2].port == sec_port && bbq_rd16(sent[b0 + 2].data + 1) == 0xfff1u);
        assert(bb_nas_port_bound[1] == 1u && bb_nas_port_rebind_tries[1] == 2u);
        /* MPSS answers OK to recovery 0x0045: promotes bound=2u, clears dedup/tries, zero client frames, zero drops */
        uint8_t rok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 0xf1, 0xff, 0x45, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
        sec_port->receive(sec_port->context, 1, 41, rok, sizeof(rok));
        assert(bb_nas_port_bound[1]==1u && bb_nas_port_rebind_inflight[1] && drain(got)==0);
        sec_port->receive(sec_port->context, 0, 42, rok, sizeof(rok));
        assert(bb_nas_port_bound[1]==1u && bb_nas_port_rebind_inflight[1] && drain(got)==0);
        sec_port->receive(sec_port->context, 0, 41, rok, sizeof(rok));
        assert(bb_nas_port_bound[1] == 2u && !bb_nas_port_bind_dedup[1] && !bb_nas_port_rebind_want[1] &&
               bb_nas_port_rebind_tries[1] == 0u);
        assert(drain(got) == 0 && bb_qmux.mux[1].dropped == mux_drops0);
        close_client(c1);
        close_client(c2);
        annibale_bb_poll();
        assert(!sec_port->open && bb_nas_port_bound[1] == 0u);
        waffle_stub = false;
    }

    /* Phase 3 Fix 3: bb_pending_expire() uses e->nas_sub across slot reuse and live subscription switch */
    {
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client c1 = open_client(0, 0x03);
        client c2 = open_client(1, 0x03);
        int c1_slot = bbq_find_client(&bb_qmux, c1.channel, c1.service, c1.cid);
        assert(c1_slot >= 0);
        unsigned b0 = sends;
        /* C1 sends 0x0045 (sub=1) at time T (due T + 20s); C2 deduplicates on sub=1 to keep sec_port open */
        assert(bind(c1, 320, 0x45, 1) == 0 && sends == b0 + 1);
        annibale_qrtr_port *sec_port = sent[b0].port;
        assert(bind(c2, 321, 0x45, 1) == 0 && bb_nas_port_bind_dedup[1]);
        /* Close C1 and poll: C1's slot is freed while its pending 0x0045 (nas_sub=1) remains due at T + 20s */
        close_client(c1);
        annibale_bb_poll();
        assert(sec_port->open && bb_nas_port_bound[1] == 1u);
        /* C3 reuses C1's exact slot and binds to sub=0 at T + 5s (due T + 25s) */
        now_abs += 5ull * kSecondScale;
        client c3 = open_client(0, 0x03);
        int c3_slot = bbq_find_client(&bb_qmux, c3.channel, c3.service, c3.cid);
        assert(c3_slot == c1_slot);
        assert(bind(c3, 322, 0x45, 0) == 0 && sends == b0 + 2);
        assert(bb_nas_port_bound[0] == 1u && bb_nas_port_bound[1] == 1u);
        /* Advance to T + 21s: C1's dead entry expires; must clear bound[1] (not bound[0]) via e->nas_sub */
        now_abs += 16ull * kSecondScale;
        IOLockLock(bb_lock);
        bb_pending_expire();
        IOLockUnlock(bb_lock);
        assert(bb_nas_port_bound[1] == 0u && bb_nas_port_bound[0] == 1u && bb_nas_port_rebind_want[1]);
        assert(drain(got)==1 && got[0].txn==321 && got[0].err==BBQ_ERR_INTERNAL);
        /* Poll triggers recovery 0x0045 on sec_port; complete it to bound[1] = 2u */
        annibale_bb_poll();
        assert(sends == b0 + 3 && sent[b0 + 2].port == sec_port && bbq_rd16(sent[b0 + 2].data + 1) == 0xfff1u);
        uint8_t rok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 0xf1, 0xff, 0x45, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
        sec_port->receive(sec_port->context, 0, 41, rok, sizeof(rok));
        assert(bb_nas_port_bound[1] == 2u && bb_nas_port_bound[0] == 1u && drain(got) == 0);
        /* Live subscription switch: C3 switches to sub=1 before its sub=0 0x0045 expires at T + 25s */
        assert(bind(c3, 323, 0x45, 1) == 1 && got[0].err == 0u);
        now_abs += 5ull * kSecondScale;
        annibale_bb_poll();
        assert(bb_nas_port_bound[0] == 0u && bb_nas_port_bound[1] == 2u);
        assert(drain(got) == 1 && got[0].cid == c3.cid && got[0].txn == 322 && got[0].err == BBQ_ERR_NOT_SUPPORTED);
        close_client(c2);
        close_client(c3);
        annibale_bb_poll();
        waffle_stub = false;
    }

    /* Waffle/K90 NAS readiness truth (0x33 SA rewrite + rate-limited usage re-arm stay intact,
     * no synthetic IMS/VoPS/CS readiness, bb_sahara nas2_*) & CellLoc 0x0043->0x5556 (placeholder NCI,
     * TLV 0xe5 + TLV 0x30 neighbors, NR band table, post-16 state-change logging) */
    {
        /* K90 preservation: 0x33 TLV 0x33=2 untouched, 0x0073 err=0x4a untouched, 0x004e VoPS untouched, no nas2_ */
        waffle_stub = false;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client k90_c = open_client(0, 0x03);
        unsigned b0 = sends;
        uint8_t k90_33[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x03, k90_c.cid,
            BBQ_REQUEST, 10, 0, 0x33, 0, 4, 0,
            0x33, 1, 0, 0x02,
        };
        host(0, k90_33, sizeof(k90_33));
        annibale_bb_poll();
        assert(sends == b0 + 1 && sent[b0].data[BBQ_SDU_HDR] == 0x33 && sent[b0].data[BBQ_SDU_HDR + 3] == 0x02u);
        annibale_qrtr_port *k90_port = sent[b0].port;
        /* K90 0x0073 err=0x4a passes through verbatim */
        uint8_t k90_73q[32];
        host(0, k90_73q, qmi_request(k90_73q, 0x03, k90_c.cid, 11, 0x0073u));
        annibale_bb_poll();
        assert(sends == b0 + 2);
        uint16_t k90_mtxn = (uint16_t)bbq_rd16(sent[b0 + 1].data + 1);
        uint8_t k90_73r[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)k90_mtxn, (uint8_t)(k90_mtxn >> 8), 0x73, 0, 7, 0,
            0x02, 4, 0, 1, 0, 0x4a, 0 };
        k90_port->receive(k90_port->context, 0, 41, k90_73r, sizeof(k90_73r));
        assert(drain(got) == 1 && got[0].message == 0x0073u && got[0].err == 0x004au);
        /* K90 0x004e VoPS=0 untouched, missing VoPS untouched, and no synthesized 0x0074 */
        uint8_t k90_4e[BBQ_SDU_HDR + 10] = { BBQ_INDICATION, 0, 0, 0x4e, 0, 10, 0,
            0x4c, 3, 0, 2, 2, 1,  0x5a, 1, 0, 0 };
        k90_port->receive(k90_port->context, 0, 41, k90_4e, sizeof(k90_4e));
        uint8_t raw[512];
        uint32_t raw_len = 0;
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        assert(raw_len == BBQ_HDR + sizeof(k90_4e) && bbq_rd16(raw + 1) == raw_len - 1u && bbq_rd16(raw + 11) == 10u);
        uint32_t vlen = 0;
        const uint8_t *v5a = bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0x5au, &vlen);
        assert(v5a != NULL && vlen == 1u && v5a[0] == 0u);
        assert(drain(got) == 0);
        uint8_t k90_4e_novops[BBQ_SDU_HDR + 6] = { BBQ_INDICATION, 0, 0, 0x4e, 0, 6, 0,
            0x4c, 3, 0, 2, 2, 1 };
        k90_port->receive(k90_port->context, 0, 41, k90_4e_novops, sizeof(k90_4e_novops));
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        assert(raw_len == BBQ_HDR + sizeof(k90_4e_novops) && bbq_rd16(raw + 1) == raw_len - 1u && bbq_rd16(raw + 11) == 6u);
        assert(bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0x5au, &vlen) == NULL);
        assert(drain(got) == 0);
        /* K90 0x0074 (both sm=0x00 while registered on NR5G and sm=0x0c mask=0) left completely untouched */
        uint8_t k90_24[BBQ_SDU_HDR + 9] = { BBQ_INDICATION, 0, 0, 0x24, 0, 9, 0,
            0x01, 6, 0, 1, 2, 1, 1, 1, 0x0c };
        k90_port->receive(k90_port->context, 0, 41, k90_24, sizeof(k90_24));
        assert(drain(got) == 1 && got[0].message == 0x0024u);
        assert(bb_serving[0].reg == 1u && bb_serving[0].rat == 0x0cu);
        uint8_t k90_74_nosrv[BBQ_SDU_HDR + 12] = { BBQ_INDICATION, 0, 0, 0x74, 0, 12, 0,
            0x01, 9, 0, 0x00, 0, 0, 0, 0, 0, 0, 0, 0 };
        k90_port->receive(k90_port->context, 0, 41, k90_74_nosrv, sizeof(k90_74_nosrv));
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        assert(raw_len == BBQ_HDR + sizeof(k90_74_nosrv));
        const uint8_t *k90_v01 = bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0x01u, &vlen);
        assert(k90_v01 != NULL && vlen == 9u && k90_v01[0] == 0x00u && k90_v01[1] == 0x00u);
        uint8_t k90_74_nr[BBQ_SDU_HDR + 12] = { BBQ_INDICATION, 0, 0, 0x74, 0, 12, 0,
            0x01, 9, 0, 0x0c, 0, 0, 0, 0, 0, 0, 0, 0 };
        k90_port->receive(k90_port->context, 0, 41, k90_74_nr, sizeof(k90_74_nr));
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        k90_v01 = bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0x01u, &vlen);
        assert(k90_v01 != NULL && vlen == 9u && k90_v01[0] == 0x0cu && k90_v01[1] == 0x00u);
        assert(status().find("nas2_reg=") == std::string::npos);
        assert(status().find("nas_vops=") == std::string::npos);
        close_client(k90_c);
        annibale_bb_poll();

        /* Waffle tests */
        waffle_stub = true;
        bb_usage_arg = 2u;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client p0 = open_client(0, 0x03);
        client s1 = open_client(1, 0x03);
        b0 = sends;
        assert(bind(p0, 400, 0x45, 0) == 0 && sends == b0 + 1);
        annibale_qrtr_port *pri_port = sent[b0].port;
        assert(bind(s1, 401, 0x45, 1) == 0 && sends >= b0 + 2);
        annibale_qrtr_port *sec_port = sent[b0 + 1].port;
        /* Consume initial pre-usage bind on usage port 1 if queued */
        for (unsigned i = b0 + 2; i < sends; i++) {
            if (bbq_rd16(sent[i].data + 3) == 0x45u && sent[i].port != pri_port && sent[i].port != sec_port) {
                uint8_t bok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, 1, 0, 0x45, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
                sent[i].port->receive(sent[i].port->context, 0, 41, bok, sizeof(bok));
                annibale_bb_poll();
                break;
            }
        }
        assert(!bb_usage[1].want);

        /* 1) NAS 0x33 TLV 0x33=2 (disable 5G SA) rewritten in place to 0 on both sub 0 and sub 1 (standalone + mixed);
         *    sub 1 usage re-arm triggers ONLY on TLV 0x21 (!=2) or TLV 0x31 (VoiceDomainPref), rate-limited to 5s */
        unsigned s_before = sends;
        uint8_t sa_dis_s1[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 0x92, 1, 0x33, 0, 4, 0,
            0x33, 1, 0, 0x02,
        };
        host(1, sa_dis_s1, sizeof(sa_dis_s1));
        /* TLV 0x33 alone must NOT re-arm bb_usage[1].want */
        assert(!bb_usage[1].want);
        annibale_bb_poll();
        assert(sends == s_before + 1);
        assert(sent[s_before].port == sec_port && bbq_rd16(sent[s_before].data + 3) == 0x33u);
        assert(sent[s_before].len == BBQ_SDU_HDR + 4u && sent[s_before].data[BBQ_SDU_HDR] == 0x33u &&
               sent[s_before].data[BBQ_SDU_HDR + 3] == 0x00u);

        /* Mixed 0xa0 + 0x33=2 stripped & zeroed, still does NOT re-arm bb_usage[1].want */
        s_before = sends;
        uint8_t mixed_sa[BBQ_HDR + BBQ_SDU_HDR + 8] = {
            1, 20, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 0x93, 1, 0x33, 0, 8, 0,
            0xa0, 1, 0, 0x01,  0x33, 1, 0, 0x02,
        };
        host(1, mixed_sa, sizeof(mixed_sa));
        assert(!bb_usage[1].want);
        annibale_bb_poll();
        assert(sends == s_before + 1 && sent[s_before].port == sec_port);
        assert(sent[s_before].len == BBQ_SDU_HDR + 4u && sent[s_before].data[BBQ_SDU_HDR] == 0x33u &&
               sent[s_before].data[BBQ_SDU_HDR + 3] == 0x00u);

        /* TLV 0x18 (domain pref) and TLV 0x21=2 (already data-centric) must NOT re-arm bb_usage[1].want */
        uint8_t dom_s1[BBQ_HDR + BBQ_SDU_HDR + 7] = {
            1, 19, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 0x94, 1, 0x33, 0, 7, 0,
            0x18, 4, 0, 2, 0, 0, 0,
        };
        host(1, dom_s1, sizeof(dom_s1));
        assert(!bb_usage[1].want);
        annibale_bb_poll();
        uint8_t data_s1[BBQ_HDR + BBQ_SDU_HDR + 7] = {
            1, 19, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 0x96, 1, 0x33, 0, 7, 0,
            0x21, 4, 0, 2, 0, 0, 0,
        };
        host(1, data_s1, sizeof(data_s1));
        assert(!bb_usage[1].want);
        annibale_bb_poll();

        /* TLV 0x21=1 (voice-centric) DOES clear sub1_usage_ok and re-arm bb_usage[1].want */
        bb_waffle_sub1_usage_ok = true;
        s_before = sends;
        uint8_t voice_s1[BBQ_HDR + BBQ_SDU_HDR + 7] = {
            1, 19, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 0x97, 1, 0x33, 0, 7, 0,
            0x21, 4, 0, 1, 0, 0, 0,
        };
        host(1, voice_s1, sizeof(voice_s1));
        assert(bb_usage[1].want && !bb_waffle_sub1_usage_ok);
        annibale_bb_poll();
        assert(sends == s_before + 2 && sent[s_before].port == sec_port);
        assert(bbq_rd16(sent[s_before + 1].data + 3) == 0x33u && sent[s_before + 1].port != sec_port);
        assert(!bb_usage[1].want);

        /* TLV 0x31 (VoiceDomainPref) within 5s is rate-limited; after 5s it DOES re-arm bb_usage[1].want */
        uint8_t vdom_s1[BBQ_HDR + BBQ_SDU_HDR + 7] = {
            1, 19, 0, 0, 0x03, s1.cid,
            BBQ_REQUEST, 0x98, 1, 0x33, 0, 7, 0,
            0x31, 4, 0, 3, 0, 0, 0,
        };
        host(1, vdom_s1, sizeof(vdom_s1));
        assert(!bb_usage[1].want);
        annibale_bb_poll();
        now_abs += 5ull * kSecondScale;
        host(1, vdom_s1, sizeof(vdom_s1));
        assert(bb_usage[1].want);
        annibale_bb_poll();
        assert(!bb_usage[1].want);

        /* Also verify TLV 0x33=2 rewrite on sub 0 */
        s_before = sends;
        uint8_t sa_dis_p0[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x03, p0.cid,
            BBQ_REQUEST, 0x95, 1, 0x33, 0, 4, 0,
            0x33, 1, 0, 0x02,
        };
        host(0, sa_dis_p0, sizeof(sa_dis_p0));
        annibale_bb_poll();
        assert(sends == s_before + 1 && sent[s_before].port == pri_port);
        assert(sent[s_before].data[BBQ_SDU_HDR] == 0x33u && sent[s_before].data[BBQ_SDU_HDR + 3] == 0x00u);


        /* Real NAS IMS preference failure must stay a failure, byte
         * for byte apart from the correct bridge transaction translation. */
        s_before=sends;
        uint8_t q73[32];
        host(1,q73,qmi_request(q73,0x03,s1.cid,410,0x0073u));
        annibale_bb_poll();
        assert(sends==s_before+1&&sent[s_before].port==sec_port);
        uint16_t mt73=(uint16_t)bbq_rd16(sent[s_before].data+1);
        uint8_t r73[BBQ_SDU_HDR+7]={BBQ_RESPONSE,(uint8_t)mt73,(uint8_t)(mt73>>8),0x73,0,7,0,
            0x02,4,0,1,0,0x4a,0};
        sec_port->receive(sec_port->context,0,41,r73,sizeof(r73));
        assert(drain_one_raw(1,raw,sizeof(raw),&raw_len));
        assert(raw_len==BBQ_HDR+sizeof(r73)&&bbq_rd16(raw+7)==410u);
        assert(memcmp(raw+BBQ_HDR+3,r73+3,sizeof(r73)-3)==0&&drain(got)==0);

        for (uint8_t mask : { 0u, 2u, 3u }) {
            uint8_t q[32];
            unsigned sb=sends;
            host(1,q,qmi_request(q,0x03,s1.cid,420+mask,0x0073u));
            annibale_bb_poll();
            assert(sends==sb+1&&sent[sb].port==sec_port);
            uint16_t mt=(uint16_t)bbq_rd16(sent[sb].data+1);
            uint8_t r[BBQ_SDU_HDR+19]={BBQ_RESPONSE,(uint8_t)mt,(uint8_t)(mt>>8),0x73,0,19,0,
                0x02,4,0,0,0,0,0,0x10,9,0,0x0c,mask,0,0,0,0,0,0,0};
            sec_port->receive(sec_port->context,0,41,r,sizeof(r));
            assert(drain_one_raw(1,raw,sizeof(raw),&raw_len));
            assert(raw_len==BBQ_HDR+sizeof(r)&&bbq_rd16(raw+7)==420u+mask);
            assert(memcmp(raw+BBQ_HDR+3,r+3,sizeof(r)-3)==0&&drain(got)==0);
        }

        /* Test actual mux ingress, such that positive/negative/absent
         * and partial VoPS/domain fields remain exactly as received. */
        auto ind_exact=[&](annibale_qrtr_port *port,unsigned ch,const uint8_t *sdu,uint32_t len) {
            port->receive(port->context,0,41,sdu,len);
            assert(drain_one_raw(ch,raw,sizeof(raw),&raw_len));
            assert(raw_len==BBQ_HDR+len&&bbq_rd16(raw+1)==raw_len-1u);
            assert(memcmp(raw+BBQ_HDR,sdu,len)==0);
            assert(drain(got)==0);
        };
        auto check_sys_resp=[&](uint16_t txn,uint8_t tag,uint8_t value) {
            uint8_t q[32];
            unsigned sb=sends;
            host(1,q,qmi_request(q,0x03,s1.cid,txn,0x004du));
            annibale_bb_poll();assert(sends==sb+1&&sent[sb].port==sec_port);
            uint16_t mt=(uint16_t)bbq_rd16(sent[sb].data+1);
            uint8_t r[BBQ_SDU_HDR+17]={BBQ_RESPONSE,(uint8_t)mt,(uint8_t)(mt>>8),0x4d,0,17,0,
                0x02,4,0,0,0,0,0,0x4a,3,0,2,2,1,tag,1,0,value};
            sec_port->receive(sec_port->context,0,41,r,sizeof(r));
            assert(drain_one_raw(1,raw,sizeof(raw),&raw_len));
            assert(raw_len==BBQ_HDR+sizeof(r)&&bbq_rd16(raw+7)==txn);
            assert(memcmp(raw+BBQ_HDR+3,r+3,sizeof(r)-3)==0&&drain(got)==0);
        };
        check_sys_resp(411,0x58u,0u);
        check_sys_resp(412,0x21u,0u);
        check_sys_resp(413,0x58u,1u);
        uint8_t ind4e[BBQ_SDU_HDR+10]={BBQ_INDICATION,0,0,0x4e,0,10,0,
            0x4c,3,0,2,2,1,0x5a,1,0,0};
        ind_exact(sec_port,1,ind4e,sizeof(ind4e));
        ind4e[sizeof(ind4e)-1]=1;
        ind_exact(sec_port,1,ind4e,sizeof(ind4e));
        uint8_t absent[BBQ_SDU_HDR+12]={BBQ_INDICATION,0,0,0x4e,0,12,0,
            0x14,3,0,2,2,1,0x4c,3,0,2,2,1};
        ind_exact(sec_port,1,absent,sizeof(absent));
        uint8_t lte_l1[BBQ_SDU_HDR+8]={BBQ_INDICATION,0,0,0x4e,0,8,0,
            0x14,1,0,2,0x21,1,0,0};
        ind_exact(pri_port,0,lte_l1,sizeof(lte_l1));
        lte_l1[BBQ_SDU_HDR+3]=1;
        ind_exact(pri_port,0,lte_l1,sizeof(lte_l1));
        uint8_t nr_l0[BBQ_SDU_HDR+7]={BBQ_INDICATION,0,0,0x4e,0,7,0,
            0x4c,0,0,0x5a,1,0,0};
        ind_exact(sec_port,1,nr_l0,sizeof(nr_l0));
        uint8_t ps_only[BBQ_SDU_HDR+16]={BBQ_INDICATION,0,0,0x4e,0,16,0,
            0x14,3,0,2,2,1,0x18,2,0,1,2,0x4d,2,0,1,2};
        ind_exact(sec_port,1,ps_only,sizeof(ps_only));

        /* No false IMS status before or after true PS-only attachment. */
        uint8_t ind74_nosrv[BBQ_SDU_HDR+12]={BBQ_INDICATION,0,0,0x74,0,12,0,
            0x01,9,0,0x00,0x04,0,0,0,0,0,0,0};
        ind_exact(sec_port,1,ind74_nosrv,sizeof(ind74_nosrv));
        uint8_t ind24_s1[BBQ_SDU_HDR+9]={BBQ_INDICATION,0,0,0x24,0,9,0,
            0x01,6,0,1,2,1,1,1,0x0c};
        ind_exact(sec_port,1,ind24_s1,sizeof(ind24_s1));
        annibale_bb_poll();
        std::string st=status();
        assert(st.find(" nas2_reg=1 nas2_cs=2 nas2_ps=1 nas2_radio=12 nas2_bound=1 nas_vops=0/0")!=std::string::npos);
        ind_exact(sec_port,1,ind74_nosrv,sizeof(ind74_nosrv));
        uint8_t ind74_nr0[BBQ_SDU_HDR+12]={BBQ_INDICATION,0,0,0x74,0,12,0,
            0x01,9,0,0x0c,0x00,0,0,0,0,0,0,0};
        ind_exact(sec_port,1,ind74_nr0,sizeof(ind74_nr0));
        /* Preserve the genuine reported bits (no inference from RAT). */
        ind74_nr0[BBQ_SDU_HDR+4]=3;
        ind_exact(sec_port,1,ind74_nr0,sizeof(ind74_nr0));

        /* A real WDS start/stop reply changes only data bearer state,
         * never another channel's voice, SMS or IMS readiness. */
        {
            client wds=open_client(0,BBQ_SERVICE_WDS);
            const int slot=bbq_find_client(&bb_qmux,wds.channel,wds.service,wds.cid);
            assert(slot>=0);
            unsigned sb=sends;
            uint8_t st_q[BBQ_HDR+BBQ_SDU_HDR+4]={
                1,16,0,0,BBQ_SERVICE_WDS,wds.cid,
                BBQ_REQUEST,0xaa,1,0x20,0,4,0,0x19,1,0,4};
            host(0,st_q,sizeof(st_q));annibale_bb_poll();
            assert(sends==sb+1&&sent[sb].to==40u);
            uint8_t st_ok[BBQ_SDU_HDR+14]={BBQ_RESPONSE,0xaa,1,0x20,0,14,0,
                0x02,4,0,0,0,0,0,0x01,4,0,0x11,0x22,0x33,0x44};
            sent[sb].port->receive(sent[sb].port->context,0,40,st_ok,sizeof(st_ok));
            assert(bb_qmux.client[slot].wds_up);
            assert(drain_one_raw(0,raw,sizeof(raw),&raw_len)&&bbq_rd16(raw+9)==0x0020u&&drain(got)==0);
            ind_exact(sec_port,1,ind74_nosrv,sizeof(ind74_nosrv));
            sb=sends;
            uint8_t sp_q[BBQ_HDR+BBQ_SDU_HDR+7]={
                1,19,0,0,BBQ_SERVICE_WDS,wds.cid,
                BBQ_REQUEST,0xab,1,0x21,0,7,0,0x01,4,0,0x11,0x22,0x33,0x44};
            host(0,sp_q,sizeof(sp_q));annibale_bb_poll();assert(sends==sb+1);
            uint8_t sp_ok[BBQ_SDU_HDR+7]={BBQ_RESPONSE,0xab,1,0x21,0,7,0,0x02,4,0,0,0,0,0};
            sent[sb].port->receive(sent[sb].port->context,0,40,sp_ok,sizeof(sp_ok));
            assert(!bb_qmux.client[slot].wds_up);
            assert(drain_one_raw(0,raw,sizeof(raw),&raw_len)&&bbq_rd16(raw+9)==0x0021u&&drain(got)==0);
            close_client(wds);annibale_bb_poll();
        }
        /* Read-only IMSA observation from a genuinely handed-through
         * modem status. Service discovery alone never means registered.
         * No added status queries are sent by the observer. */
        {
            char diag[512];
            auto obs=[&]() {
                int n=annibale_bb_ims_status(diag,sizeof(diag));
                assert(n>0&&(size_t)n<sizeof(diag));
                return std::string(diag);
            };
            assert(obs().find("imsa_service=0")!=std::string::npos);
            imsa_available=true;
            assert(obs().find("imsa_service=1")!=std::string::npos&&obs().find("reg_raw=-1")!=std::string::npos);
            client ic=open_client(1,BB_IMSA_SERVICE);
            uint8_t q[32];unsigned sb=sends;
            host(1,q,qmi_request(q,BB_IMSA_SERVICE,ic.cid,450,0x0020u));
            annibale_bb_poll();assert(sends==sb+1&&sent[sb].to==47u);
            annibale_qrtr_port *ip=sent[sb].port;
            uint8_t reg[BBQ_SDU_HDR+14]={BBQ_RESPONSE,194,1,0x20,0,14,0,
                0x02,4,0,0,0,0,0,0x12,4,0,2,0,0,0};
            ip->receive(ip->context,0,48,reg,sizeof(reg)); /* wrong service port */
            assert(obs().find("reg_raw=-1")!=std::string::npos&&drain(got)==0);
            ip->receive(ip->context,0,47,reg,sizeof(reg));
            assert(drain_one_raw(1,raw,sizeof(raw),&raw_len));
            assert(raw_len==BBQ_HDR+sizeof(reg)&&memcmp(raw+BBQ_HDR,reg,sizeof(reg))==0);
            assert(obs().find("reg_raw=2 reg_ch=1")!=std::string::npos&&obs().find("voice_raw=-1")!=std::string::npos);
            uint8_t services[BBQ_SDU_HDR+14]={BBQ_INDICATION,0,0,0x24,0,14,0,
                0x10,4,0,0,0,0,0,0x11,4,0,1,0,0,0};
            ip->receive(ip->context,0,47,services,sizeof(services));
            assert(drain_one_raw(1,raw,sizeof(raw),&raw_len)&&memcmp(raw+BBQ_HDR,services,sizeof(services))==0);
            assert(obs().find("sms_raw=0 voice_raw=1 svc_ch=1")!=std::string::npos);
            sb=sends;host(1,q,qmi_request(q,BB_IMSA_SERVICE,ic.cid,451,0x0020u));annibale_bb_poll();
            assert(sends==sb+1);
            uint8_t failed[BBQ_SDU_HDR+7]={BBQ_RESPONSE,195,1,0x20,0,7,0,
                0x02,4,0,1,0,0x4a,0};
            ip->receive(ip->context,0,47,failed,sizeof(failed));
            assert(drain_one_raw(1,raw,sizeof(raw),&raw_len)&&memcmp(raw+BBQ_HDR,failed,sizeof(failed))==0);
            assert(obs().find("reg_raw=-1 reg_ch=1")!=std::string::npos&&obs().find("reg_qmi_error=74")!=std::string::npos);
            close_client(ic);annibale_bb_poll();assert(obs().find("reg_raw=-1 reg_ch=-1")!=std::string::npos);
            imsa_available=false;
            assert(obs().find("imsa_service=0")!=std::string::npos&&obs().find("voice_raw=-1")!=std::string::npos);
        }

        /* 6) Placeholder nr_nci (0 and 0xfffffffff) rejected: NO 0xe4 and NO 0xe5 emitted */
        auto send_nr_43 = [&](uint16_t txn, uint32_t arfcn, const uint8_t plmn[3], uint64_t nci,
                              const uint8_t *t30, uint32_t t30_len) {
            uint8_t q43[32];
            unsigned sb = sends;
            host(0, q43, qmi_request(q43, 0x03, p0.cid, txn, 0x5556u));
            annibale_bb_poll();
            assert(sends == sb + 1 && sent[sb].port == pri_port);
            uint16_t mt = (uint16_t)bbq_rd16(sent[sb].data + 1);
            uint8_t resp[256];
            uint32_t off = BBQ_SDU_HDR;
            resp[off++] = 0x02; bbq_wr16(resp + off, 4); off += 2; bbq_wr16(resp + off, 0); off += 2; bbq_wr16(resp + off, 0); off += 2;
            resp[off++] = 0x2e; bbq_wr16(resp + off, 4); off += 2; bbq_wr32(resp + off, arfcn); off += 4;
            uint8_t t2f[22] = {};
            memcpy(t2f, plmn, 3);
            t2f[3] = 0x00; t2f[4] = 0x57; t2f[5] = 0x2a;
            bb_wr64(t2f + 6, nci);
            bbq_wr16(t2f + 14, 300u);
            bbq_wr16(t2f + 16, (uint16_t)(int16_t)-120); /* rsrq -12.0 dB -> -12 */
            bbq_wr16(t2f + 18, (uint16_t)(int16_t)-980); /* rsrp -98.0 dBm -> -98 */
            resp[off++] = 0x2f; bbq_wr16(resp + off, sizeof(t2f)); off += 2; memcpy(resp + off, t2f, sizeof(t2f)); off += sizeof(t2f);
            if (t30 != NULL && t30_len > 0u) {
                resp[off++] = 0x30; bbq_wr16(resp + off, t30_len); off += 2; memcpy(resp + off, t30, t30_len); off += t30_len;
            }
            resp[0] = BBQ_RESPONSE; bbq_wr16(resp + 1, mt); bbq_wr16(resp + 3, 0x0043u); bbq_wr16(resp + 5, off - BBQ_SDU_HDR);
            pri_port->receive(pri_port->context, 0, 41, resp, off);
            assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
            assert(bbq_rd16(raw + 7) == txn && bbq_rd16(raw + 9) == 0x5556u);
        };
        const uint8_t cn_plmn[3] = { 0x64, 0xf0, 0x00 }; /* MCC 460 MNC 00 */
        const uint8_t eu_plmn[3] = { 0x62, 0xf2, 0x10 }; /* MCC 262 MNC 01 */
        const uint8_t us_plmn[3] = { 0x13, 0x00, 0x14 }; /* MCC 310 MNC 410 */

        send_nr_43(420, 504990u, cn_plmn, 0ULL, NULL, 0u);
        assert(bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0xe4u, &vlen) == NULL);
        assert(bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0xe5u, &vlen) == NULL);

        send_nr_43(421, 504990u, cn_plmn, 0xfffffffffULL, NULL, 0u);
        assert(bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0xe4u, &vlen) == NULL);
        assert(bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0xe5u, &vlen) == NULL);

        /* 7) TLV 0xe5 with serving + TLV 0x30 intra-freq (8B) neighbors: serving dup skipped, invalid PCI skipped */
        uint8_t nb8[1 + 3 * 8] = {};
        nb8[0] = 3u;
        /* neighbor 0: dup serving PCI=300 -> skipped */
        bbq_wr16(nb8 + 1 + 0, 300u); bbq_wr16(nb8 + 1 + 2, (uint16_t)(int16_t)-110); bbq_wr16(nb8 + 1 + 4, (uint16_t)(int16_t)-950);
        /* neighbor 1: valid PCI=301, rsrq=-145 (-14), rsrp=-1055 (-105) */
        bbq_wr16(nb8 + 1 + 8, 301u); bbq_wr16(nb8 + 1 + 10, (uint16_t)(int16_t)-145); bbq_wr16(nb8 + 1 + 12, (uint16_t)(int16_t)-1055);
        /* neighbor 2: invalid PCI=1008 -> skipped */
        bbq_wr16(nb8 + 1 + 16, 1008u);
        send_nr_43(422, 525000u, cn_plmn, 0x123456789ULL, nb8, sizeof(nb8));
        const uint8_t *t_tlvs = raw + BBQ_HDR + BBQ_SDU_HDR;
        uint32_t t_tlen = bbq_rd16(raw + 11);
        const uint8_t *e4_cn = bbq_tlv(t_tlvs, t_tlen, 0xe4u, &vlen);
        assert(e4_cn != NULL && vlen == 57u && bbq_rd16(e4_cn + 1 + 0x06) == 41u && bbq_rd32(e4_cn + 1 + 0x08) == 0x00572au); /* China MCC 460 -> n41, BE TAC */
        assert(bbq_rd32(e4_cn + 1 + 0x1a) == 0u && bbq_rd32(e4_cn + 1 + 0x1e) == 0u); /* lat/lon untouched! */
        const uint8_t *e5_nb = bbq_tlv(t_tlvs, t_tlen, 0xe5u, &vlen);
        assert(e5_nb != NULL && vlen == 1u + 2u * 26u && e5_nb[0] == 2u);
        assert(bbq_rd32(e5_nb + 1 + 0x00) == 525000u && bbq_rd16(e5_nb + 1 + 0x04) == 300u &&
               (int16_t)bbq_rd16(e5_nb + 1 + 0x06) == -98 && (int16_t)bbq_rd16(e5_nb + 1 + 0x08) == -12 &&
               e5_nb[1 + 0x0b] == 1u);
        assert(bbq_rd32(e5_nb + 1 + 26 + 0x00) == 525000u && bbq_rd16(e5_nb + 1 + 26 + 0x04) == 301u &&
               (int16_t)bbq_rd16(e5_nb + 1 + 26 + 0x06) == -105 && (int16_t)bbq_rd16(e5_nb + 1 + 26 + 0x08) == -14 &&
               e5_nb[1 + 26 + 0x0b] == 1u && e5_nb[1 + 26 + 0x11] == 0u);

        /* 8) Complete NR band table checks + post-16 state-change logging */
        assert(bb_nrarfcn_to_nr_band(125000u, 310u) == 71u);
        assert(bb_nrarfcn_to_nr_band(155000u, 460u) == 28u);
        assert(bb_nrarfcn_to_nr_band(162000u, 262u) == 20u);
        assert(bb_nrarfcn_to_nr_band(175000u, 460u) == 5u);
        assert(bb_nrarfcn_to_nr_band(188000u, 460u) == 8u);
        assert(bb_nrarfcn_to_nr_band(365000u, 460u) == 3u);
        assert(bb_nrarfcn_to_nr_band(390000u, 310u) == 2u);
        assert(bb_nrarfcn_to_nr_band(425000u, 460u) == 1u);
        assert(bb_nrarfcn_to_nr_band(425000u, 310u) == 66u);
        assert(bb_nrarfcn_to_nr_band(436000u, 310u) == 66u);
        assert(bb_nrarfcn_to_nr_band(470000u, 460u) == 40u);
        assert(bb_nrarfcn_to_nr_band(504990u, 460u) == 41u);
        assert(bb_nrarfcn_to_nr_band(525000u, 460u) == 41u);
        assert(bb_nrarfcn_to_nr_band(518000u, 262u) == 38u);
        assert(bb_nrarfcn_to_nr_band(525000u, 262u) == 7u);
        assert(bb_nrarfcn_to_nr_band(633984u, 460u) == 78u);
        assert(bb_nrarfcn_to_nr_band(660000u, 310u) == 77u);
        assert(bb_nrarfcn_to_nr_band(700000u, 460u) == 79u);

        /* Trigger >16 translations and verify band change logs past call 16 without leaking PLMN/NCI */
        for (uint16_t i = 0; i < 18u; i++) {
            send_nr_43((uint16_t)(430u + i), 633984u, cn_plmn, 0x123456789ULL, NULL, 0u);
        }
        size_t log_mark = logged.size();
        send_nr_43(450u, 525000u, eu_plmn, 0x123456789ULL, NULL, 0u);
        assert(logged.find("nr=1(band=7,nci=1,e5=1)", log_mark) != std::string::npos);
        assert(logged.find("262", log_mark) == std::string::npos);
        assert(logged.find("123456789", log_mark) == std::string::npos);
        (void)us_plmn;

        close_client(p0);
        close_client(s1);
        annibale_bb_poll();
        bb_usage_arg = 0u;
        waffle_stub = false;
    }

    /* Track A fixes: PDS spin-loop cache, DMS 0x002e enum filter, Waffle host reset + DMS ONLINE recovery,
     * radio summary line, WDS 0x00c7 err=0x51 rewrite, and upstream 42c4e94 per-sub SIM/NAS hygiene */
    {
        uint8_t raw[512];
        uint32_t raw_len = 0, vlen = 0;

        /* 1) Wave 27 PDS reconcile change-detection: idle polls must NOT call annibale_pds_set_wanted() */
        annibale_bb_poll();
        unsigned pds_c0 = pds_wanted_calls;
        for (unsigned i = 0; i < 5u; i++) {
            annibale_bb_poll();
        }
        assert(pds_wanted_calls == pds_c0);
        /* Modem reset clears sentinel so next poll re-syncs exactly once */
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        assert(pds_wanted_calls == pds_c0 + 1u);
        annibale_bb_poll();
        assert(pds_wanted_calls == pds_c0 + 1u);

        /* 2) Waffle DMS 0x002e enum filter: forward ONLY 0 (ONLINE) and 1 (LOW_POWER); intercept >= 2 locally with err=0 */
        waffle_stub = true;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        client wdms = open_client(0, 0x02);
        auto send_dms_mode = [&](uint16_t txn, uint8_t mode) {
            uint8_t req[BBQ_HDR + BBQ_SDU_HDR + 4] = {
                1, 16, 0, 0, 0x02, wdms.cid,
                BBQ_REQUEST, (uint8_t)txn, (uint8_t)(txn >> 8), 0x2e, 0, 4, 0,
                0x01, 1, 0, mode,
            };
            host(0, req, sizeof(req));
            annibale_bb_poll();
            return drain(got);
        };
        unsigned b0 = sends;
        /* Mode 0 (ONLINE) forwarded */
        assert(send_dms_mode(500, 0u) == 0 && sends == b0 + 1u && bb_waffle_dms_online_req);
        /* Mode 1 (LOW_POWER) forwarded; bb_dms_mode tracks modem truth (pending until accepted 0x2e response). */
        assert(send_dms_mode(501, 1u) == 0 && sends == b0 + 2u && bb_dms_pending_mode == 1);
        {
            uint8_t dms_ok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, sent[b0 + 1u].data[1], sent[b0 + 1u].data[2], 0x2e, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
            sent[b0 + 1u].port->receive(sent[b0 + 1u].port->context, 0, sent[b0 + 1u].to, dms_ok, sizeof(dms_ok));
            drain(got);
            assert(bb_dms_mode == 1 && bb_dms_pending_mode == -1);
        }
        /* Modes 2..7 (FTM, OFFLINE, RESET, SHUTTING_DOWN, PERSISTENT_LPM, MODE_ONLY_LPM) intercepted locally with err=0 */
        for (uint8_t m = 2u; m <= 7u; m++) {
            assert(send_dms_mode((uint16_t)(500u + m), m) == 1);
            assert(got[0].service == 0x02u && got[0].message == 0x002eu && got[0].err == 0u);
            assert(sends == b0 + 2u && bb_dms_mode == 1 && bb_dms_pending_mode == -1);
        }
        /* K90 preservation: mode 5 is NOT intercepted on K90 */
        waffle_stub = false;
        assert(send_dms_mode(510, 5u) == 0 && sends == b0 + 3u);
        close_client(wdms);
        annibale_bb_poll();

        /* 3) WDS 0x00c7 err=0x51 is forwarded unmodified on BOTH Waffle and K90 (preserves CommCenter 0x0027 recovery),
         *    Waffle 0x22 failure ind fires ONLY on 3GPP causes 50/51/52, and WDS Start consecutive errors are rate-limited */
        waffle_stub = true;
        client wwds = open_client(0, BBQ_SERVICE_WDS);
        auto send_wds_c7_reply = [&](uint16_t txn, uint16_t qerr) {
            uint8_t q[32];
            unsigned sb = sends;
            host(0, q, qmi_request(q, BBQ_SERVICE_WDS, wwds.cid, txn, 0x00c7u));
            annibale_bb_poll();
            assert(sends == sb + 1u && sent[sb].to == 40u);
            uint8_t resp[BBQ_SDU_HDR + 12] = {
                BBQ_RESPONSE, (uint8_t)txn, (uint8_t)(txn >> 8), 0xc7, 0, 12, 0,
                0x02, 4, 0, 1, 0, (uint8_t)qerr, (uint8_t)(qerr >> 8),
                0xe0, 2, 0, 0x34, 0x12,
            };
            sent[sb].port->receive(sent[sb].port->context, 0, 40, resp, sizeof(resp));
        };
        send_wds_c7_reply(520, 0x0051u);
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len));
        assert(bbq_rd16(raw + 7) == 520u && bbq_rd16(raw + 9) == 0x00c7u && bbq_rd16(raw + 11) == 12u);
        const uint8_t *r_c7 = bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, 12u, 0x02u, &vlen);
        assert(r_c7 != NULL && vlen == 4u && bbq_rd16(r_c7) == 1u && bbq_rd16(r_c7 + 2) == 0x0051u);
        const uint8_t *e0_c7 = bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, 12u, 0xe0u, &vlen);
        assert(e0_c7 != NULL && vlen == 2u && bbq_rd16(e0_c7) == 0x1234u);
        /* Non-0x51 error preserved */
        send_wds_c7_reply(521, 0x0003u);
        assert(drain(got) == 1 && got[0].message == 0x00c7u && got[0].txn == 521u && got[0].err == 0x0003u);
        /* K90 preserves err=0x51 untouched */
        waffle_stub = false;
        send_wds_c7_reply(522, 0x0051u);
        assert(drain(got) == 1 && got[0].message == 0x00c7u && got[0].txn == 522u && got[0].err == 0x0051u);

        /* Waffle WDS 0x22 failure synthesis filter: ONLY 3GPP vtype=6 && vreason in {50, 51, 52}; K90 unchanged */
        {
            int wslot = bbq_find_client(&bb_qmux, 0, BBQ_SERVICE_WDS, wwds.cid);
            assert(wslot >= 0);
            struct bbq_result rf = {};
            rf.slot = wslot; rf.channel = 0; rf.service = BBQ_SERVICE_WDS; rf.cid = wwds.cid;
            rf.wds_mux = 2; rf.wds_ip_ver = 4; rf.wds_event = BBQ_WDS_EVT_START_FAIL;
            uint8_t fail_sdu[] = {
                BBQ_RESPONSE, 9,0, 0x20,0, 19,0,
                0x02, 4,0, 1,0, 0x0e,0,
                0x10, 2,0, 0xf6,3,      /* cer = 1014 */
                0x11, 4,0, 6,0, 51,0,   /* vtype=6 (3GPP), vreason=51 */
            };
            waffle_stub = true;
            for (uint8_t vr : { 50u, 51u, 52u }) {
                fail_sdu[BBQ_SDU_HDR + 17] = vr;
                bb_wds_reconcile(&rf, fail_sdu, sizeof(fail_sdu));
                assert(drain(got) == 1 && got[0].type == BBQ_INDICATION && got[0].message == 0x0022u);
            }
            /* Generic 3GPP error (vreason=33) and MobileIP (vtype=1) must NOT synthesize 0x22 on Waffle */
            fail_sdu[BBQ_SDU_HDR + 17] = 33u;
            bb_wds_reconcile(&rf, fail_sdu, sizeof(fail_sdu));
            assert(drain(got) == 0);
            fail_sdu[BBQ_SDU_HDR + 15] = 1u; fail_sdu[BBQ_SDU_HDR + 17] = 51u;
            bb_wds_reconcile(&rf, fail_sdu, sizeof(fail_sdu));
            assert(drain(got) == 0);
            /* K90 still synthesizes 0x22 for vtype=1 and generic vtype=6 */
            waffle_stub = false;
            bb_wds_reconcile(&rf, fail_sdu, sizeof(fail_sdu));
            assert(drain(got) == 1 && got[0].message == 0x0022u);
            fail_sdu[BBQ_SDU_HDR + 15] = 6u; fail_sdu[BBQ_SDU_HDR + 17] = 33u;
            bb_wds_reconcile(&rf, fail_sdu, sizeof(fail_sdu));
            assert(drain(got) == 1 && got[0].message == 0x0022u);
        }

        /* Waffle WDS Start consecutive-error IOLog rate-limiting (first 32 + every 128th, first 8 with cer/vcer, err=0 always) */
        {
            waffle_stub = true;
            IOLockLock(bb_lock);
            memset(&bb_wds_start_log, 0, sizeof(bb_wds_start_log));
            IOLockUnlock(bb_lock);
            size_t rl_mark = logged.size();
            auto count_since = [&](const char *needle) {
                unsigned c = 0;
                for (size_t at = logged.find(needle, rl_mark); at != std::string::npos; at = logged.find(needle, at + 1)) c++;
                return c;
            };
            for (uint16_t i = 0; i < 140u; i++) {
                uint16_t txid = (uint16_t)(600u + i);
                uint8_t sq[BBQ_HDR + BBQ_SDU_HDR + 4] = {
                    1, 16, 0, 0, BBQ_SERVICE_WDS, wwds.cid,
                    BBQ_REQUEST, (uint8_t)txid, (uint8_t)(txid >> 8), 0x20, 0, 4, 0,
                    0x31, 1, 0, 7,
                };
                unsigned sb = sends;
                host(0, sq, sizeof(sq));
                annibale_bb_poll();
                assert(sends == sb + 1u);
                uint8_t sr[BBQ_SDU_HDR + 19] = {
                    BBQ_RESPONSE, (uint8_t)txid, (uint8_t)(txid >> 8), 0x20, 0, 19, 0,
                    0x02, 4, 0, 1, 0, 14, 0,
                    0x10, 2, 0, 0xf6, 3,
                    0x11, 4, 0, 6, 0, 33, 0,
                };
                sent[sb].port->receive(sent[sb].port->context, 0, 40, sr, sizeof(sr));
                drain(got);
            }
            assert(count_since("WDS Start reply ") == 33u);      /* 1..32 + 128 */
            assert(count_since("cer=1014 vcer=6:33") == 8u);     /* first 8 errors */
            assert(count_since("WDS Start request ") == 33u);    /* 0..31 + 128 */
            assert(count_since("WDS reconcile ") == 33u);        /* 1..32 + 128 */
            /* Recovery reply with error=0 ALWAYS logs and resets consecutive error counter */
            uint8_t sq_ok[BBQ_HDR + BBQ_SDU_HDR + 4] = {
                1, 16, 0, 0, BBQ_SERVICE_WDS, wwds.cid,
                BBQ_REQUEST, 0x20, 3, 0x20, 0, 4, 0,  0x31, 1, 0, 7,
            };
            unsigned sb = sends;
            host(0, sq_ok, sizeof(sq_ok));
            annibale_bb_poll();
            uint8_t sr_ok[BBQ_SDU_HDR + 14] = {
                BBQ_RESPONSE, 0x20, 3, 0x20, 0, 14, 0,
                0x02, 4, 0, 0, 0, 0, 0,
                0x01, 4, 0, 0x55, 0x66, 0x77, 0x88,
            };
            sent[sb].port->receive(sent[sb].port->context, 0, 40, sr_ok, sizeof(sr_ok));
            drain(got);
            assert(count_since("recovered after 140 errs") == 1u);
            assert(bb_wds_start_log.consec_err == 0u);
        }
        close_client(wwds);
        annibale_bb_poll();

        /* 4) Waffle host reset (BBQ_CTL_SYNC on qmux1 + BBB_SEL_RESET/POWERCYCLE) + no redundant double reset + DMS ONLINE recovery */
        waffle_stub = true;
        bb_usage_arg = 2u;
        annibale_bb_modem_reset();
        drain(got);
        annibale_bb_poll();
        /* Cold-boot / already-reset BBQ_CTL_SYNC with 0 open clients and cleared NAS state must NOT trigger host reset */
        {
            uint8_t sync_f0[32], sync_e0 = 0;
            unsigned k_before = modem_kicks;
            size_t sync_log0 = logged.size();
            host(0, sync_f0, ctl_request(sync_f0, 76, BBQ_CTL_SYNC, &sync_e0, 0));
            assert(drain(got) == 1 && got[0].service == 0 && got[0].message == BBQ_CTL_SYNC);
            assert(modem_kicks == k_before && logged.find("waffle host reset (BBQ_CTL_SYNC)", sync_log0) == std::string::npos);
        }
        client rp1 = open_client(0, 0x03);
        client rs1 = open_client(1, 0x03);
        b0 = sends;
        assert(bind(rp1, 530, 0x45, 0) == 0 && sends == b0 + 1u);
        annibale_qrtr_port *r_pri = sent[b0].port;
        assert(bind(rs1, 531, 0x45, 1) == 0 && sends >= b0 + 2u);
        annibale_qrtr_port *r_sec = sent[b0 + 1u].port;
        /* Mark both subs registered + BSP registered + LPM dms_mode=1 */
        IOLockLock(bb_lock);
        bb_serving[0] = { true, true, false, 1, 1, 1, 0x0c };
        bb_serving[1] = { true, true, true, 1, 2, 1, 0x0c };
        bb_nas_port_bound[1] = 2u;
        bb_act.registered = true;
        bb_dms_mode = 1;
        bb_board.resets = 3u;
        IOLockUnlock(bb_lock);
        /* Radio summary line in annibale_bb_report() on Waffle */
        size_t rep_mark = logged.size();
        annibale_bb_report();
        assert(logged.find("annibale-bb: radio nas_reg=1 nas2_reg=1 nas2_bound=2 dms_mode=1 resets=3 mpss_stops=", rep_mark) != std::string::npos);
        waffle_stub = false;
        rep_mark = logged.size();
        annibale_bb_report();
        assert(logged.find("annibale-bb: radio ", rep_mark) == std::string::npos);
        waffle_stub = true;

        /* Send BBQ_CTL_SYNC on qmux1: releases BOTH qmux1 & qmux2 clients, clears state, arms DMS ONLINE recovery */
        unsigned kicks0 = modem_kicks;
        uint8_t sync_f[32], sync_empty = 0;
        host(0, sync_f, ctl_request(sync_f, 77, BBQ_CTL_SYNC, &sync_empty, 0));
        assert(drain(got) == 1 && got[0].service == 0 && got[0].message == BBQ_CTL_SYNC);
        assert(modem_kicks > kicks0);
        assert(!bb_act.registered && !bb_serving[0].known && !bb_serving[1].known);
        assert(!bb_serving[1].pre_usage_sent);
        assert(bb_nas_port_bound[0] == 0u && bb_nas_port_bound[1] == 0u);
        assert(bb_qmux.mux[0].reopen == 1u && bb_qmux.mux[1].reopen == 1u);
        assert(bb_waffle_dms_recover.want && annibale_bb_pending() != 0);
        /* Immediate second BBQ_CTL_SYNC before poll (while mux reopen=1, 0 open clients) must NOT double-reset */
        {
            unsigned k_dup = modem_kicks;
            size_t log_dup = logged.size();
            host(0, sync_f, ctl_request(sync_f, 78, BBQ_CTL_SYNC, &sync_empty, 0));
            assert(drain(got) == 1 && got[0].service == 0 && got[0].message == BBQ_CTL_SYNC);
            assert(modem_kicks == k_dup && logged.find("waffle host reset (BBQ_CTL_SYNC)", log_dup) == std::string::npos);
        }
        /* Next poll closes both shared NAS ports and sends one-shot DMS SetOperatingMode(0=ONLINE) */
        b0 = sends;
        annibale_bb_poll();
        assert(!r_pri->open && !r_sec->open);
        assert(sends == b0 + 1u && sent[b0].to == 46u && bbq_rd16(sent[b0].data + 3) == 0x002eu);
        assert(sent[b0].len == BBQ_SDU_HDR + 4u && sent[b0].data[BBQ_SDU_HDR + 3] == 0u);
        annibale_qrtr_port *rec_port = sent[b0].port;
        uint16_t rec_txn = (uint16_t)bbq_rd16(sent[b0].data + 1);
        uint8_t rec_ok[BBQ_SDU_HDR + 7] = { BBQ_RESPONSE, (uint8_t)rec_txn, (uint8_t)(rec_txn >> 8), 0x2e, 0, 7, 0,
            0x02, 4, 0, 0, 0, 0, 0 };
        rec_port->receive(rec_port->context, 0, 46, rec_ok, sizeof(rec_ok));
        assert(bb_dms_mode == 0 && !bb_waffle_dms_recover.want && bb_waffle_dms_recover.close);
        annibale_bb_poll();
        assert(!rec_port->open);
        /* Direct BBB_SEL_RESET followed immediately by BBQ_CTL_SYNC must NOT trigger a second host reset */
        IOLockLock(bb_lock);
        bb_waffle_host_reset_locked(true, "BBB_SEL_RESET");
        assert(!bb_waffle_dms_recover.want);
        IOLockUnlock(bb_lock);
        {
            unsigned k_post_rst = modem_kicks;
            size_t log_post_rst = logged.size();
            host(0, sync_f, ctl_request(sync_f, 79, BBQ_CTL_SYNC, &sync_empty, 0));
            assert(drain(got) == 1 && got[0].service == 0 && got[0].message == BBQ_CTL_SYNC);
            assert(modem_kicks == k_post_rst && logged.find("waffle host reset (BBQ_CTL_SYNC)", log_post_rst) == std::string::npos);
        }
        IOLockLock(bb_lock);
        bb_dms_mode = -1;
        bb_waffle_host_reset_locked(true, "BBB_SEL_POWERCYCLE");
        assert(bb_waffle_dms_recover.want);
        bb_waffle_dms_recover.want = false;
        IOLockUnlock(bb_lock);
        annibale_bb_poll();

        /* 5) Upstream 42c4e94: UIM 0x0032 absent slot clears cached SIM2 & forgets pending read + BSP 0xa000 echoes sub */
        bb_act.extended = true;
        client bsp_c = open_client(0, BBA_SVC_BSP);
        uint8_t reg_f[32];
        const size_t expected_reg = (bb_act.iccid_known || bb_act.iccid2_known) ? 3u : 2u;
        host(0, reg_f, qmi_request(reg_f, BBA_SVC_BSP, bsp_c.cid, 540, BBA_ACTIVATION_REGISTER));
        assert(drain(got) == expected_reg && bb_act.registered);
        /* BSP 0xa000 with TLV 0x10 = 2 echoes subscription = 2 in 0xa001 indication */
        uint8_t sf_tlv[13] = { 0x01, 6, 0, 0x05, 0, 0, 0, 1, 0,  0x10, 1, 0, 2 };
        uint8_t sf_f[BBQ_HDR + BBQ_SDU_HDR + sizeof(sf_tlv)];
        sf_f[0] = 1; bbq_wr16(sf_f + 1, sizeof(sf_f) - 1); sf_f[3] = 0; sf_f[4] = BBA_SVC_BSP; sf_f[5] = bsp_c.cid;
        sf_f[6] = BBQ_REQUEST; bbq_wr16(sf_f + 7, 541); bbq_wr16(sf_f + 9, 0xa000u); bbq_wr16(sf_f + 11, sizeof(sf_tlv));
        memcpy(sf_f + BBQ_HDR + BBQ_SDU_HDR, sf_tlv, sizeof(sf_tlv));
        host(0, sf_f, sizeof(sf_f));
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len) && bbq_rd16(raw + 9) == 0xa000u);
        assert(drain_one_raw(0, raw, sizeof(raw), &raw_len) && raw[6] == BBQ_INDICATION && bbq_rd16(raw + 9) == 0xa001u);
        const uint8_t *sub_v = bbq_tlv(raw + BBQ_HDR + BBQ_SDU_HDR, bbq_rd16(raw + 11), 0x10u, &vlen);
        assert(sub_v != NULL && vlen == 1u && sub_v[0] == 2u);

        /* UIM 0x0032 absent slot 2 clears iccid2_known and forgets pending slot 2 read */
        client uim_c = open_client(0, BBA_SVC_UIM);
        IOLockLock(bb_lock);
        bb_act.iccid_known = true;
        bb_act.iccid2_known = true;
        memset(bb_act.iccid, 0x11, BBA_ICCID_BYTES);
        memset(bb_act.iccid2, 0x22, BBA_ICCID_BYTES);
        IOLockUnlock(bb_lock);
        /* Queue a slot 2 ICCID read (session_type=3, 1X secondary) */
        uint8_t ureq[BBQ_HDR + BBQ_SDU_HDR + 13] = {
            1, BBQ_HDR + BBQ_SDU_HDR + 13 - 1, 0, 0, BBA_SVC_UIM, uim_c.cid,
            BBQ_REQUEST, 0x1e, 2, 0x20, 0, 13, 0,
            0x01, 2, 0, 3u, 0,
            0x02, 5, 0, 0xe2, 0x2f, 2, 0x3f, 0x00,
        };
        b0 = sends;
        host(0, ureq, sizeof(ureq));
        annibale_bb_poll();
        assert(sends == b0 + 1u);
        annibale_qrtr_port *uim_port = sent[b0].port;
        /* Deliver UIM STATUS_CHANGE_IND (0x0032) with slot 1 present, slot 2 absent */
        uint8_t ind32[BBQ_SDU_HDR + 24] = {
            BBQ_INDICATION, 0, 0, 0x32, 0, 24, 0,
            0x10, 21, 0, 0,0,0,0,0,0,0,0, 2,
            1, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0,
        };
        uim_port->receive(uim_port->context, 0, 42, ind32, sizeof(ind32));
        assert(bb_act.iccid_known && !bb_act.iccid2_known);
        /* Drain both the forwarded 0x0032 and the re-emitted 0xb00c activation indication */
        assert(drain(got) == 2 && got[1].service == BBA_SVC_BSP && got[1].message == BBA_ACTIVATION_REGISTER);
        /* Late response to the forgotten slot 2 read must NOT restore iccid2_known */
        uint8_t late_r[BBQ_SDU_HDR + 22] = {
            BBQ_RESPONSE, 0x1e, 2, 0x20, 0, 22, 0,
            0x02, 4, 0, 0, 0, 0, 0,
            0x11, 12, 0, 10, 0,  0x98, 0x68, 0x03, 0x12, 0x34, 0x56, 0x78, 0x90, 0x12, 0x34,
        };
        uim_port->receive(uim_port->context, 0, 42, late_r, sizeof(late_r));
        assert(!bb_act.iccid2_known && drain(got) == 1);

        /* 6) Upstream 42c4e94: bb_tx.mux snapshot + bbq_mux_idle waiting guard across mid-flight subscription switch */
        client sw = open_client(0, 0x03);
        b0 = sends;
        request(sw, 550); /* queued while sw is on sub 0 (mux 0) */
        uint8_t b1[BBQ_HDR + BBQ_SDU_HDR + 4] = {
            1, 16, 0, 0, 0x03, sw.cid,
            BBQ_REQUEST, 0x27, 2, 0x45, 0, 4, 0,
            0x01, 1, 0, 1,
        };
        host(0, b1, sizeof(b1)); /* switches sw to sub 1 (mux 1) BEFORE poll */
        annibale_bb_poll();
        assert(sends >= b0 + 2u);
        annibale_qrtr_port *sw_p0 = sent[b0].port;
        annibale_qrtr_port *sw_p1 = sent[b0 + 1u].port;
        assert(sw_p0 != sw_p1 && sw_p0->open && sw_p1->open);
        assert(bbq_rd16(sent[b0].data + 3) == 0x4du && bbq_rd16(sent[b0 + 1u].data + 3) == 0x45u);
        /* Next poll must keep sw_p0 open because request 550 is still in flight (bbq_mux_idle == 0) */
        annibale_bb_poll();
        assert(sw_p0->open);
        deliver(sw_p0, 41, BBQ_RESPONSE, bbq_rd16(sent[b0].data + 1));
        assert(drain(got) == 1 && got[0].cid == sw.cid && got[0].txn == 550u);
        /* Once answered, sw_p0 has no open clients and waiting == 0 -> next poll closes sw_p0 */
        annibale_bb_poll();
        assert(!sw_p0->open && sw_p1->open);

        close_client(sw);
        close_client(uim_c);
        close_client(bsp_c);
        annibale_bb_poll();
        bb_act.extended = false;
        bb_usage_arg = 0u;
        waffle_stub = false;
    }
    telephony_transport();
    wms_observation();
    telephony_client_ack_delivery();
    telephony_timeout_delivery();
    {
    /* No CC client ID, host frame or passive witness is consumed by the probe. */
    waffle_stub = true;
    telephony_available = false;
    imsa_available = true;
    annibale_bb_modem_reset(); drain(got); annibale_bb_poll();
    client cc = open_client(0,BB_IMSA_SERVICE);
    request(cc, 201); annibale_bb_poll();
    auto *cc_port = sent[sends-1].port;
    unsigned start = sends, observed = bb_imsa_observed;
    char probe[1024];
    auto report = [&]() {
        unsigned before = sends;
        assert(annibale_bb_imsa_probe_status(probe,sizeof probe)>0 && sends==before);
    };
    report(); assert(strstr(probe,"enabled=0"));
    bb_imsa_probe_arg = 1;
    annibale_bb_poll();
    assert(sends==start+2 && sent[start].port!=sent[start+1].port);
    auto answer = [](const sent_t &q, int value, bool bad=false) {
        uint8_t buf[40];
        unsigned msg=bbq_rd16(q.data+3);
        unsigned n=modem_sdu(buf,BBQ_RESPONSE,bbq_rd16(q.data+1),msg);
        if (value>=0) {
            buf[n++]=msg==0x20?0x12:0x10;
            bbq_wr16(buf+n,bad?1:4); n+=2;
            bbq_wr32(buf+n,value); n+=bad?1:4;
            bbq_wr16(buf+5,n-7);
        }
        q.port->receive(q.port->context,0,47,buf,n);
    };
    const unsigned messages[]={0x33,0x34,0x22,0x20,0x21};
    for (unsigned step=0;step<5;step++) {
        assert(sends==start+2*(step+1));
        for(unsigned sub=0;sub<2;sub++) {
            auto &q=sent[start+2*step+sub];
            assert(q.node==0 && q.to==47 && q.port==sent[start+sub].port && q.data[0]==BBQ_REQUEST);
            assert(bbq_rd16(q.data+3)==messages[step] && bbq_rd16(q.data+5)==q.len-7);
            if (!step) {
                assert(q.len==14 && q.data[7]==0x10 && bbq_rd16(q.data+8)==4 && bbq_rd32(q.data+10)==sub);
                deliver(q.port,48,BBQ_RESPONSE,bbq_rd16(q.data+1),0x33);
                deliver(q.port,47,BBQ_RESPONSE,bbq_rd16(q.data+1)+1,0x33);
                annibale_bb_poll(); assert(sends==start+2);
            } else if(step==2) {
                const uint8_t opt[]={16,1,0,1,17,1,0,1};
                assert(q.len==15 && !memcmp(q.data+7,opt,8));
            } else assert(q.len==7);
        }
        for(int sub=1;sub>=0;sub--) answer(sent[start+step*2+sub],step==1?sub:step>=3?2-sub:-1);
        annibale_bb_poll();
    }
    report();
    assert(strstr(probe,"sub0=1,2,2,-1,") && strstr(probe,"sub1=1,1,1,-1,"));
    assert(drain(got)==0 && bb_imsa_observed==observed && sends==start+10);
    uint8_t ind[14]; modem_sdu(ind,BBQ_INDICATION,0,0x23); bbq_wr32(ind+10,0);
    auto *old=sent[start].port;
    old->receive(old->context,0,47,ind,sizeof ind);
    report(); assert(strstr(probe,"sub0=1,0,2,-1,"));
    assert(cc_port->open && cc_port!=old && cc_port!=sent[start+1].port);
    deliver(cc_port,47,BBQ_RESPONSE,201);
    assert(drain(got)==1 && got[0].cid==cc.cid && got[0].txn==201);
    close_client(cc);
    imsa_available=false;
    report(); assert(strstr(probe,"sub0=0,-1,-1,-1,"));
    imsa_available=true;
    mpss_generation++;
    report(); assert(strstr(probe,"sub0=0,-1,-1,-1,"));
    annibale_bb_poll(); annibale_bb_poll();
    assert(!old->open);
    start=sends-2;
    answer(sent[start],-1); answer(sent[start+1],-1); annibale_bb_poll();
    answer(sent[start+2],1); answer(sent[start+3],1,true);
    annibale_bb_poll(); report();
    assert(sends==start+4 && strstr(probe,"sub0=0,-1,-1,-1,") && strstr(probe,"sub1=0,-1,-1,-1,"));
    imsa_available=false; annibale_bb_poll();
    imsa_available=true; ++mpss_generation; annibale_bb_poll();
    start=sends-2;
    answer(sent[start],-1); answer(sent[start+1],-1); annibale_bb_poll();
    answer(sent[start+2],0); answer(sent[start+3],1); annibale_bb_poll();
    report(); assert(strstr(probe,"sub1=1,"));
    answer(sent[start+4],-1); answer(sent[start+5],-1); annibale_bb_poll();
    answer(sent[start+6],2); answer(sent[start+7],2); annibale_bb_poll();
    answer(sent[start+8],2); answer(sent[start+9],2);
    report(); assert(strstr(probe,"sub0=1,2,2,-1,"));
    annibale_bb_modem_reset(); drain(got);
    report(); assert(strstr(probe,"sub0=0,-1,-1,-1,"));
    annibale_bb_poll();
    assert(!sent[start+8].port->open);
    auto *timed_port = sent[sends-1].port;
    now_abs+=30ull*kSecondScale; annibale_bb_poll();
    report(); assert(strstr(probe,"sub1=0,-1,-1,-1,"));
    annibale_bb_modem_reset(); drain(got);
    report(); assert(strstr(probe,"sub0=0,-1,-1,-1,"));
    annibale_bb_poll();
    assert(!timed_port->open);
    imsa_available=false; annibale_bb_poll();
    bb_imsa_probe_arg=0; annibale_bb_poll();
    puts("independent IMSA bind, status, negative paths and lifecycle: PASS");
    }
    puts("bb shared port worker path: PASS");
    return 0;
}
'''


def excerpt(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-type-limits", "-fsanitize=address,undefined"]

# Each of these breaks one part of the design; the tests must reject every one.
MUTATIONS = (
    ("AnnibaleBaseband.cpp", "bbq_rd32(s + at) != sub", "(bbq_rd32(s + at) != sub && false)"),
    ("AnnibaleBaseband.cpp", "bb_bind_complete(m, wire_error);", "bb_bind_complete(m, 0);"),
    ("AnnibaleBaseband.cpp", "if (queued) bb_nas_delivery[m].queued++;", "bb_nas_delivery[m].queued++;"),
    ("AnnibaleBaseband.cpp", "c.node != node || c.port != port) return false;", "(false && (c.node != node || c.port != port))) return false;"),
    ("AnnibaleBaseband.cpp", "bb_nas_port_bound[m] == 1u && bb_nas_rebind_endpoint_current(m, node, port);", "bb_nas_port_bound[m] == 1u && (true || bb_nas_rebind_endpoint_current(m, node, port));"),
    ("AnnibaleBaseband.cpp", "if (seen || n != 4u) return false;", "if (n != 4u) return false;"),
    ("AnnibaleBaseband.cpp", "e.mux_txn == rx_txn && e.txn == q->client_txn && !e.answered &&", "e.mux_txn == rx_txn && e.txn == q->client_txn &&"),
    ("AnnibaleBaseband.cpp", "bind->message == e->message && bind->client_txn == e->txn) bb_nas_port_bind_failed(e->nas_sub);", "bind->message == e->message && bind->client_txn == e->txn) (void)e;"),
    ("annibale_bb_qmux.h", "\tbbq_wr16(out + BBQ_HDR + 1, txn);\n\tr.action = BBQ_REPLY;", "\tr.action = BBQ_REPLY;"),
    ("annibale_bb_qmux.h", "\tbbq_mux_forget(b, slot);\n\tc->state =", "\tc->state ="),
    ("annibale_bb_qmux.h", "\t\tb->mux[m].reopen = 1;", "\t\t(void)b->mux[m].reopen;"),
    ("annibale_bb_qmux.h", "0x03u,  /* NAS */", "0x02u,  /* NAS */"),
    ("annibale_bb_qmux.h", "\t\t*next = i;\n", "\t\t*next = BBQ_MAX_CLIENTS;\n"),
    ("AnnibaleBaseband.cpp", "\t\t\tbbq_wr16(tx.data + 1, txn);\n", "\n"),
    ("AnnibaleBaseband.cpp", "\t\t\t\tbbq_mux_untrack(&bb_qmux, (unsigned)mux, mux_txn);", "\t\t\t\t;"),
    ("AnnibaleBaseband.cpp", "bb_mux_port[m] == NULL || bbq_mux_idle(&bb_qmux, m)", "bb_mux_port[m] == NULL"),
    ("AnnibaleBaseband.cpp", "\t\tif (copies == 0) {\n", "\t\tif (copies < BBQ_MAX_CLIENTS) {\n"),
    ("AnnibaleBaseband.cpp", "\t\t\tbool late = e->answered;", "\t\t\tbool late = false;"),
    ("AnnibaleBaseband.cpp", "\tbb_pending_expire();\n", "\n"),
    ("AnnibaleBaseband.cpp", "\t\tif (pending != NULL && (error != 0 || !live)) {", "\t\tif (pending != NULL && !live) {"),
    ("AnnibaleBaseband.cpp", "\tif (v[0] != 1u) {\n\t\tbb_serving[sub].usage_sent = false;", "\tif (v[0] != 1u) {\n\t\t;"),
    ("AnnibaleBaseband.cpp", "\n\t\t\t\tbb_usage[sub].close = true;\n\t\t\t\tif (sub == 1u) {",
     "\n\t\t\t\tif (sub == 1u) {"),
    ("AnnibaleBaseband.cpp", "message != 0x55u && message != 0x58u", "message != 0x58u"),
    ("AnnibaleBaseband.cpp", "\t\t\tif (v[0] == 0) {\n\t\t\t\treturn false;\n\t\t\t}\n", "\n"),
    ("AnnibaleBaseband.cpp", "if (tlvs[i] < 0xa0u ||", "if (tlvs[i] < 0x10u ||"),
    ("AnnibaleBaseband.cpp", "if (new_len != 0) {", "if (false && new_len != 0) {"),
    ("AnnibaleBaseband.cpp", "bbq_rd16(tx.data + 3) == BBQ_WDS_START_NETWORK && !annibale_ipa_data_ready()", "false"),
    ("AnnibaleBaseband.cpp", "e->message == message && e->service == service", "(void(message), true) && e->service == service"),
    ("annibale_bb_qmux.h", " || q->message != bbq_rd16(sdu + 3)", ""),
    ("annibale_bb_qmux.h", "c->node != node || c->port != port || q->message != bbq_rd16(sdu + 3)", "q->message != bbq_rd16(sdu + 3)"),
    ("AnnibaleBaseband.cpp", "return n != 0 && bb_push(bb_qmux_channel(bb_qmux.client[slot].channel), bb_out, n, (int)slot, owner);", "(void)owner; return false;"),
    ("AnnibaleBaseband.cpp", "bb_telephony_unsent_error(tx.slot, tx.generation, tx.service, tx.cid, tx.data, tx.len);", "(void)tx;"),
    ("AnnibaleBaseband.cpp", "e->mux_txn == mux_txn &&", "(void(mux_txn), true) &&"),
    ("AnnibaleBaseband.cpp", "/* Expiration already retired this request's translation. Do not touch a newer one. */",
     "bb_nas_cell_trans_clear((uint32_t)r.slot, bb_qmux.client[r.slot].generation, (uint16_t)bbq_rd16(bb_out + BBQ_HDR + 1));"),
    ("AnnibaleBaseband.cpp", "bbq_slot_free(&bb_qmux, (unsigned)r.slot);", "(void)r.slot;"),
    ("AnnibaleBaseband.cpp", "e->late_state = BB_LATE_UNDELIVERED;", "e->late_state = BB_LATE_RESOLVED;"),
    ("AnnibaleBaseband.cpp", "late_delivery->late_state = BB_LATE_RESOLVED;", "(void)late_delivery;"),
    ("AnnibaleBaseband.cpp", "if (route != NULL && queued) {", "if (route != NULL) {"),
    ("AnnibaleBaseband.cpp", "bb_waffle_nas_translate_0043_to_5556(&r, bb_out, sizeof(bb_out));",
     "bb_waffle_nas_translate_0043_to_5556(&r, bb_out, sizeof(bb_out));\n"
     "\t\t\tif (annibale_platform_is_waffle() && bbq_rd16(bb_out + BBQ_HDR + 3) == 0x0073u && r.len >= BBQ_HDR + BBQ_SDU_HDR + 7u)"
     " memset(bb_out + BBQ_HDR + BBQ_SDU_HDR + 3u, 0, 4u);"),
    ("AnnibaleBaseband.cpp", "bb_wms_assoc_retire(e->slot, e->generation, e->service, e->message, (uint16_t)e->txn, true);\n\t\tuint16_t resp_msg", "(void)e;\n\t\tuint16_t resp_msg"),
    ("AnnibaleBaseband.cpp", "bb_wms_assoc_retire(tx.slot, tx.generation, tx.service, (uint16_t)bbq_rd16(tx.data + 3), (uint16_t)bbq_rd16(tx.data + 1), true);", "(void)tx;"),
    ("annibale_bb_wms_binding.h", "if (s->raw_wire_uncertain) return BB_WMS_SUB_UNKNOWN;", "if (false && s->raw_wire_uncertain) return BB_WMS_SUB_UNKNOWN;"),
    ("AnnibaleBaseband.cpp", "unsigned group = valid ? bb_wms_assoc_group(&w) : BB_WMS_SUB_UNKNOWN;", "unsigned group = valid ? r.channel : BB_WMS_SUB_UNKNOWN;"),
    ("AnnibaleBaseband.cpp", "const unsigned group = bb_wms_assoc_raw_finish(&w, (uint16_t)bbq_rd16(sdu + 1), late, &matched);", "bb_wms_assoc_raw_finish(&w, (uint16_t)bbq_rd16(sdu + 1), late, &matched); const unsigned group = bb_wms_assoc_group(&w);"),
    ("AnnibaleBaseband.cpp", "bb_wms_assoc_generation(&w, c.generation);", "bb_wms_assoc_generation(&w, 1u);"),
    ("annibale_bb_wms_binding.h", "s->sub = -1;\n        s->bind_at = 0;\n        bb_wms_assoc_clear_ready(s);", "s->sub = -1;\n        s->bind_at = 0;"),
    ("annibale_bb_wms_binding.h", "if (raw <= max) e.value = (int32_t)raw;", "if (raw <= max) e.value = 0;"),
    ("AnnibaleBaseband.cpp", "bb_nas_radio_count(m, sdu, (uint32_t)length);", "bb_nas_radio_count(0, sdu, (uint32_t)length);"),
    ("AnnibaleBaseband.cpp", "if (queued && !radio_observed && annibale_platform_is_waffle()", "if (queued && (void(radio_observed), true) && annibale_platform_is_waffle()"),
    ("AnnibaleBaseband.cpp", "w.invalid++; w.have_last = false;", "w.invalid++; w.have_last = true;"),
    ("annibale_bb_wms_observe.h", "report ? BB_WMS_CTL_IND_ENABLE : BB_WMS_CTL_IND_DISABLE;", "report ? BB_WMS_CTL_IND_DISABLE : BB_WMS_CTL_IND_ENABLE;"),
    ("annibale_bb_wms_observe.h", "return route ? BB_WMS_REQ_IMS : BB_WMS_REQ_NONIMS;", "return route ? BB_WMS_REQ_NONIMS : BB_WMS_REQ_IMS;"),
    ("annibale_bb_wms_observe.h", "error == 0x0035u ? BB_WMS_RSP_NETWORK_NOT_READY", "error == 0x0003u ? BB_WMS_RSP_NETWORK_NOT_READY"),
    ("annibale_bb_wms_observe.h", "if (route_seen || width != 1u || sdu[at] > 1u)", "if (width != 1u || sdu[at] > 1u)"),
    ("AnnibaleBaseband.cpp", "if (r.slot >= 0 && !r.rewritten &&\n\t\t    bb_telephony_reuse_blocked", "if (false && r.slot >= 0 && !r.rewritten &&\n\t\t    bb_telephony_reuse_blocked"),
    ("AnnibaleBaseband.cpp", "if (live && tx.tries == 0 && bb_telephony_reuse_blocked", "if (false && live && tx.tries == 0 && bb_telephony_reuse_blocked"),
    ("AnnibaleBaseband.cpp", "if (bb_telephony_unsent_error(slot, generation, service, cid, sdu, len, owner)) {", "if ((bb_telephony_unsent_error(slot, generation, service, cid, sdu, len, owner), true)) {"),
    ("AnnibaleBaseband.cpp", "if (bb_held_qmux[0] == NULL && bb_held_qmux[1] == NULL) {\n\t\tn = bbq_restart", "if (true) {\n\t\tn = bbq_restart"),
    ("AnnibaleBaseband.cpp", "\tbb_qmux_poll();\n}", "\n}"),
)


def build(tmp, dev, bridge, quiet=False):
    """Compile and run both programs against the headers in `dev` and the bridge source text; True if all pass."""
    clients = (IOKIT / "AnnibaleBasebandClients.inc").read_text()
    kernel = "\n".join((
        KERNEL_STUBS,
        excerpt(bridge, "#define BB_FRAME_MAX", "namespace {"),
        excerpt(bridge, "namespace {", "static IOLock *bb_lock;"),
        excerpt(bridge, "static IOLock *bb_lock;", "#define BB_TRACE_BUDGET"),
        excerpt(bridge, "#define BB_TRACE_BUDGET", "/* The sahara device side"),
        (IOKIT / "AnnibaleBasebandWds.inc").read_text(),
        excerpt(bridge, "/* ------------------------------------------------------------------ the modem side",
                "/* ------------------------------------------------------------------ asynchronous completions"),
        bridge[bridge.index("int\nannibale_bb_sahara_status"):],
        clients[clients.index("static bool\nbb_boot_enabled(void)"):],
        KERNEL_CASES))
    src, exe = Path(tmp) / "core.c", Path(tmp) / "core"
    src.write_text(CORE)
    runs = [(["cc", *extra, f"-std={std}", *FLAGS, "-I", str(dev), str(src), "-o", str(exe)], exe)
            for std, extra in (("c11", []), ("c++17", ["-x", "c++"]))]
    wsrc, wexe = Path(tmp) / "worker.cpp", Path(tmp) / "worker"
    wsrc.write_text(kernel)
    runs.append((["c++", "-std=c++17", *FLAGS, "-Wno-unused-variable", "-Wno-unused-const-variable",
                  "-I", str(dev), "-I", str(SYS), "-I", str(ROOT / "tools/tests"), str(wsrc), "-o", str(wexe)], wexe))
    for cmd, binary in runs:
        subprocess.run(cmd, check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        if not quiet:
            sys.stdout.write(result.stdout)
            sys.stderr.write(result.stderr)
        if result.returncode != 0:
            return False
    for scenario in ("late", "early", "reset", "disabled", "waffle_late"):
        result = subprocess.run([str(wexe), scenario], capture_output=True, text=True)
        if not quiet:
            sys.stdout.write(result.stdout)
            sys.stderr.write(result.stderr)
        if result.returncode != 0:
            return False
    return True


def main():
    modem = (DEV / "annibale_modem.c").read_text()
    guard = excerpt(modem, "static int modem_tel_sysctl(", "extern int annibale_bb_radio_status")
    radio_guard = excerpt(modem, "static int modem_radio_sysctl(", "extern int annibale_qrtr_imsdcm_status")
    dcm_guard = excerpt(modem, "static int modem_imsdcm_sysctl(", "extern int annibale_bb_wms_binding_status")
    binding_guard = excerpt(modem, "static int modem_wms_binding_sysctl(", "static int sysctl_modem_state")
    for block,oid in ((radio_guard,"bb_radio_truth"),(dcm_guard,"qrtr_imsdcm"),(binding_guard,"bb_wms_binding")):
        assert f"SYSCTL_PROC(_kern_annibale, OID_AUTO, {oid}, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED," in block
        assert "CTLFLAG_WR" not in block and "send(" not in block
    assert "annibale_bb_tel_status(text, sizeof(text))" in guard
    assert "SYSCTL_PROC(_kern_annibale, OID_AUTO, bb_tel_route, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED," in guard
    assert "CTLFLAG_WR" not in guard and "annibale_qrtr" not in guard and "send(" not in guard
    # the bridge source with its policy include in place; the mutations below named AnnibaleBaseband.cpp apply to both
    bridge = (IOKIT / "AnnibaleBaseband.cpp").read_text().replace(
        '#include "AnnibaleBasebandPolicy.inc"\n', (IOKIT / "AnnibaleBasebandPolicy.inc").read_text())
    bridge = bridge.replace(
        '#include "AnnibaleBasebandPds.inc"\n', (IOKIT / "AnnibaleBasebandPds.inc").read_text())
    bridge = bridge.replace('#include "AnnibaleBasebandRadio.inc"\n', (IOKIT / "AnnibaleBasebandRadio.inc").read_text())
    bridge = bridge.replace('#include "AnnibaleBasebandImsa.inc"', (IOKIT / "AnnibaleBasebandImsa.inc").read_text())
    with tempfile.TemporaryDirectory() as tmp:
        if not build(tmp, DEV, bridge):
            sys.exit("bb shared port: FAILED")
        if "--mutations" in sys.argv:
            mutated = Path(tmp) / "dev"
            mutated.mkdir()
            for name, old, new in MUTATIONS:
                for header in DEV.glob("annibale_bb_*.h"):
                    (mutated / header.name).write_text(header.read_text())
                text = (mutated / name).read_text() if name.endswith(".h") else bridge
                assert text.count(old) == 1, f"{name}: mutation target not found once: {old!r}"
                if name.endswith(".h"):
                    (mutated / name).write_text(text.replace(old, new))
                    ok = build(tmp, mutated, bridge, quiet=True)
                else:
                    ok = build(tmp, DEV, text.replace(old, new), quiet=True)
                assert not ok, f"mutation not rejected: {name}: {old!r}"
            print(f"bb shared port: all {len(MUTATIONS)} mutations rejected")
    return 0


if __name__ == "__main__":
    sys.exit(main())
