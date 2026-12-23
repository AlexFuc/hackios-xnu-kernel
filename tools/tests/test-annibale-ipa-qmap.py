#!/usr/bin/env python3
"""Exercise the production pdp_ip0 QMAP path with in-memory mbuf/ifnet stubs."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
src = (source_dir / "annibale_ipa.c").read_text()
def part(start, end):
    a = src.index(start)
    return src[a:src.index(end, a)]

HARNESS = r'''
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MBUF_DONTWAIT 0
#define Z_NOWAIT 0
#define Z_WAITOK 0
#define DLT_RAW 12
#define EJUSTRETURN (-2)
#define bzero(p, n) memset(p, 0, n)
typedef int errno_t;
typedef void *ifnet_t;
typedef uint32_t protocol_family_t;
typedef uint32_t u_int32_t;
typedef const void *IFNET_LLADDR_T;
typedef const void *IFNET_FRAME_TYPE_T;
struct mbuf { size_t length; uint8_t bytes[2048]; uint8_t *data, *header; struct mbuf *next; };
typedef struct mbuf *mbuf_t;
struct ifnet_demux_desc { uint32_t type; };
struct ifnet_attach_proto_param {
    errno_t (*input)(ifnet_t, protocol_family_t, mbuf_t, char *);
    errno_t (*pre_output)(ifnet_t, protocol_family_t, mbuf_t *, const struct sockaddr *, void *, char *, char *);
};
struct ifnet_stat_increment_param { uint32_t packets_in, bytes_in; };
static errno_t proto_input(protocol_family_t protocol, mbuf_t packet) { (void)protocol; (void)packet; return 0; }
static errno_t ifnet_attach_protocol(ifnet_t ifp, protocol_family_t protocol, const struct ifnet_attach_proto_param *p)
{ (void)ifp; (void)protocol; (void)p; return 0; }
static mbuf_t mbuf_next(mbuf_t p) { return p->next; }
static size_t mbuf_len(mbuf_t p) { return p->length; }
static mbuf_t pending_tx_mbuf;
static errno_t ifnet_dequeue(ifnet_t ifp, mbuf_t *out)
{
    (void)ifp;
    if (pending_tx_mbuf == NULL) return EAGAIN;
    *out = pending_tx_mbuf;
    pending_tx_mbuf = NULL;
    return 0;
}
static unsigned dad_notifies;
static uint8_t dad_last_mux, dad_last_prefix, dad_last_ip6[16];
void annibale_bb_notify_ipv6_dad(uint8_t mux_id, const uint8_t ipv6[16], uint8_t prefix_len) __attribute__((weak));
void annibale_bb_notify_ipv6_dad(uint8_t mux_id, const uint8_t ipv6[16], uint8_t prefix_len)
{
    dad_notifies++;
    dad_last_mux = mux_id;
    dad_last_prefix = prefix_len;
    memcpy(dad_last_ip6, ipv6, 16);
}
static pthread_mutex_t ipa_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ipa_wait = PTHREAD_COND_INITIALIZER;
static _Thread_local bool ipa_lock_held;
static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_wait = PTHREAD_COND_INITIALIZER;
static bool callback_entered, callback_released, detach_waiting;
typedef void *event_t;
#define LCK_SLEEP_DEFAULT 0
#define THREAD_UNINT 0
static void lck_mtx_lock(pthread_mutex_t *lock)
{
    assert(!ipa_lock_held && pthread_mutex_lock(lock) == 0);
    ipa_lock_held = true;
}
static void lck_mtx_unlock(pthread_mutex_t *lock)
{
    assert(ipa_lock_held && pthread_mutex_unlock(lock) == 0);
    ipa_lock_held = false;
}
static void lck_mtx_sleep(pthread_mutex_t *lock, int action, event_t event, int mode)
{
    assert(ipa_lock_held && action == LCK_SLEEP_DEFAULT && event && mode == THREAD_UNINT);
    assert(pthread_mutex_lock(&test_lock) == 0);
    detach_waiting = true;
    assert(pthread_cond_broadcast(&test_wait) == 0);
    assert(pthread_mutex_unlock(&test_lock) == 0);
    assert(pthread_cond_wait(&ipa_wait, lock) == 0);
}
static void thread_wakeup(event_t event)
{ assert(event && ipa_lock_held && pthread_cond_broadcast(&ipa_wait) == 0); }
static void *kalloc_data(size_t size, int flags) { (void)flags; return malloc(size); }
static void kfree_data(void *p, size_t size) { (void)size; free(p); }
static int mbuf_allocpacket(int flags, size_t size, unsigned *chunks, mbuf_t *out)
{
    (void)flags; (void)chunks;
    assert(size <= sizeof((*out)->bytes));
    *out = calloc(1, sizeof(**out));
    assert(*out);
    (*out)->data = (*out)->bytes;
    (*out)->length = size;
    return 0;
}
static void mbuf_freem(mbuf_t p) { free(p); }
static void *mbuf_data(mbuf_t p) { return p->data; }
static size_t mbuf_pkthdr_len(mbuf_t p) { return p->length; }
static void mbuf_pkthdr_setrcvif(mbuf_t p, ifnet_t ifp) { (void)p; assert(ifp); }
static void mbuf_pkthdr_setheader(mbuf_t p, void *h) { p->header = h; }
static int mbuf_copyback(mbuf_t p, size_t off, size_t size, const void *d, int flags)
{ (void)flags; assert(off + size <= p->length); memcpy(p->data + off, d, size); return 0; }
static int mbuf_copydata(mbuf_t p, size_t off, size_t size, void *d)
{ assert(off + size <= p->length); memcpy(d, p->data + off, size); return 0; }
static void bpf_tap_in(ifnet_t i, int t, mbuf_t p, void *h, size_t n)
{ assert(i && t == DLT_RAW && p && !h && !n); }
static void bpf_tap_out(ifnet_t i, int t, mbuf_t p, void *h, size_t n)
{ assert(i && t == DLT_RAW && p && !h && !n); }
static void ifnet_stat_increment_out(ifnet_t i, int p, uint32_t n, int err)
{ assert(i && (err ? !p && !n : p == 1 && n)); }
/* RFC 5737 addresses, UDP length 9, IPv4 header checksum 0x4e99 and UDP checksum 0xa1a4. */
static const uint8_t ip[] = {
    0x45, 0, 0, 29, 0, 0, 0x40, 0, 64, 17, 0x4e, 0x99, 192, 0, 2, 1, 198, 51, 100, 2,
    0x10, 0, 0x20, 0, 0, 9, 0xa1, 0xa4, 0x42,
};
static unsigned received, received_v6;
static uint8_t last_v6_frame[256];
static size_t last_v6_len;
static ifnet_t last_rx_ifp;
static void (*after_receive)(void);
static void ifnet_input(ifnet_t ifp, mbuf_t p, struct ifnet_stat_increment_param *stats)
{
    assert(ifp && !ipa_lock_held && p->header == p->data);
    last_rx_ifp = ifp;
    if ((p->data[0] >> 4) == 6u) {
        assert(p->length <= sizeof(last_v6_frame));
        memcpy(last_v6_frame, p->data, p->length);
        last_v6_len = p->length;
        assert(stats->packets_in == 1 && stats->bytes_in == p->length);
        received_v6++;
        mbuf_freem(p);
        return;
    }
    assert((p->data[0] >> 4) == 4u && p->length == sizeof(ip));
    assert(!memcmp(p->data, ip, sizeof(ip)));
    assert(stats->packets_in == 1 && stats->bytes_in == sizeof(ip));
    received++;
    mbuf_freem(p);
    if (after_receive) {
        after_receive();
    }
}
''' + part('#define IPA_DEFAULT_MTU', 'static LCK_GRP_DECLARE') + part('static ifnet_t ipa_ifp;', 'SYSCTL_DECL') + r'''
#define IF_MINMTU 72
#define IFF_UP 1
#define IFF_RUNNING 2
#define IFM_ETHER 0x20
#define IFM_AUTO 0
#define IFM_AVALID 1
#define IFM_ACTIVE 2
#define SIOCSIFADDR 1
#define SIOCSIFFLAGS 2
#define SIOCGIFMEDIA32 3
#define SIOCGIFMEDIA64 4
#define SIOCGIFDEVMTU 5
#define SIOCSIFMTU 6
#define SIOCADDMULTI 7
#define SIOCDELMULTI 8
#define SIOCSIFCONGESTEDLINK 9
static bool pdp_blocked_stub[8];
bool annibale_bb_pdp_is_blocked(uint32_t idx) { return idx < 8 && pdp_blocked_stub[idx]; }
#ifndef USER_ADDR_NULL
typedef uintptr_t user_addr_t;
#define USER_ADDR_NULL 0
#define CAST_USER_ADDR_T(v) ((user_addr_t)(v))
#endif
struct ifmediareq {
    int ifm_active, ifm_current, ifm_mask, ifm_status, ifm_count;
};
struct ifmediareq32 { struct ifmediareq request; uint32_t ifmu_ulist; };
struct ifmediareq64 { struct ifmediareq request; uint64_t ifmu_ulist; };
struct ifreq {
    int ifr_mtu;
    struct { unsigned ifdm_current, ifdm_max, ifdm_min; } ifr_devmtu;
};
static errno_t copyout(const void *data, user_addr_t result, size_t length)
{
    memcpy((void *)result, data, length);
    return 0;
}
#ifndef KEV_DL_LINK_ON
#define KEV_DL_LINK_ON 1
#define KEV_DL_LINK_OFF 2
#endif
static unsigned mtu_now = IPA_DEFAULT_MTU, flags_now, links_on, links_off;
static void (*before_set_mtu)(void), (*during_link_event)(void);
static unsigned mtu_writes, last_link_on_mtu;
static errno_t mtu_error;
static bool event_in_progress;
static errno_t ifnet_set_mtu(ifnet_t ifp, unsigned mtu)
{
    assert(ifp && !ipa_lock_held);
    mtu_writes++;
    if (mtu_error) return mtu_error;
    if (before_set_mtu) before_set_mtu();
    mtu_now = mtu;
    return 0;
}
static unsigned ifnet_mtu(ifnet_t ifp) { assert(ifp && !ipa_lock_held); return mtu_now; }
static unsigned ifnet_flags(ifnet_t ifp) { assert(ifp); return flags_now; }
static void ifnet_set_flags(ifnet_t ifp, unsigned flags, unsigned mask)
{
    assert(ifp && !ipa_lock_held && (flags & ~mask) == 0);
    flags_now = (flags_now & ~mask) | flags;
}
static bool active_media(void);
static void ipa_link_event(ifnet_t ifp, unsigned code)
{
    assert(ifp && !ipa_lock_held && !event_in_progress);
    event_in_progress = true;
    if (code == KEV_DL_LINK_ON) {
        assert(active_media() && !!(flags_now & IFF_RUNNING) == !!(flags_now & IFF_UP));
        last_link_on_mtu = mtu_now;
        links_on++;
    } else {
        assert(code == KEV_DL_LINK_OFF && !(flags_now & IFF_RUNNING) && !active_media());
        links_off++;
    }
    if (during_link_event) during_link_event();
    event_in_progress = false;
}
''' + "\n".join(line for line in src.splitlines() if line.startswith("static char sysctl_cellular_")) + "\n" + part('static void\nipa_format_ip(', 'static void\nipa_link_event(') + part('/* Inject an Ethernet-framed', 'void\nannibale_ipa_init(') + r'''
#include "annibale_ipa_rx_status.inc"
static uint8_t wire[36];
static unsigned transmitted;
static int capture(const uint8_t *frame, size_t size)
{
    assert(!ipa_lock_held && size == sizeof(wire));
    memcpy(wire, frame, size);
    transmitted++;
    return 0;
}
static void change_mux(void)
{
    after_receive = NULL;
    annibale_ipa_set_tx_handler(capture, 8);
}
static int output_ip(void)
{
    mbuf_t m;
    unsigned chunks = 1;
    mbuf_allocpacket(0, sizeof(ip), &chunks, &m);
    memcpy(m->data, ip, sizeof(ip));
    ipa_send_mbuf(ipa_ifp, m);
    return 0;
}
static void test_rx_v5(void)
{
    enum { header = 8, pad = 3, padded_size = header + sizeof(ip) + pad };
    uint8_t frames[padded_size + sizeof(wire)] = { 0x40, wire[1], 0, sizeof(ip), 0x04 };
    memcpy(frames + header, ip, sizeof(ip));
    const unsigned before = received;

    /* One packet, with the checksum extension excluded from the length. */
    annibale_ipa_rx_qmap(frames, header + sizeof(ip));
    assert(received == before + 1 && "complete v5 checksum frame must deliver the IP packet");

    for (size_t n = 1; n < header + sizeof(ip); n++) {
        uint8_t *truncated = malloc(n);
        assert(truncated);
        memcpy(truncated, frames, n);
        annibale_ipa_rx_qmap(truncated, n);
        free(truncated);
        assert(received == before + 1);
    }

    /* The hardware-valid flag does not change what reaches the BSD stack. */
    frames[5] = 0x80;
    frames[0] |= pad;
    frames[3] += pad;
    memset(frames + header + sizeof(ip), 0xff, pad);
    memcpy(frames + padded_size, wire, sizeof(wire));
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 3);
    annibale_ipa_rx_qmap(frames, padded_size - 1);
    assert(received == before + 3);

    frames[1] ^= 1; /* Different MUX with a known frame boundary. */
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
    frames[1] ^= 1;

    /* Stop at any extension whose boundary is not supported. */
    const uint8_t unsupported[] = { 0x02, 0x05, 0x06, 0xfe };
    for (size_t i = 0; i < sizeof(unsupported); i++) {
        frames[4] = unsupported[i];
        annibale_ipa_rx_qmap(frames, sizeof(frames));
        assert(received == before + 4);
    }
    frames[4] = 0x04;
    frames[0] |= 0x80; /* The extension is defined for data, not control. */
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
    frames[0] = 0x40 | 0x3f; /* Padding exceeds the declared extent. */
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
    frames[0] = 0x40;
    frames[3] = 0;
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
}
static bool active_media(void)
{
    struct ifmediareq32 media32 = {0};
    struct ifmediareq64 media64 = {0};
    assert(ipa_ioctl(ipa_ifp, SIOCGIFMEDIA32, &media32) == 0);
    assert(ipa_ioctl(ipa_ifp, SIOCGIFMEDIA64, &media64) == 0);
    assert(media32.request.ifm_status == media64.request.ifm_status);
    assert(media64.request.ifm_status & IFM_AVALID);
    return (media64.request.ifm_status & IFM_ACTIVE) != 0;
}
static void assert_offline(void)
{
    assert(!active_media() && !(flags_now & IFF_RUNNING));
}
static void register_before_runtime_mtu_commit(void)
{
    before_set_mtu = NULL;
    annibale_ipa_set_tx_handler(capture, 8);
    assert_offline();
    assert(!strcmp(sysctl_cellular_ipv4, "0.0.0.0") && mtu_now == 1500 && links_on == 1);
}
static void withdraw_provider_during_link_event(void)
{
    during_link_event = NULL;
    annibale_ipa_set_tx_handler(NULL, 0);
}
static void test_wan_rx_status(void)
{
    uint8_t scratch[64];
    struct ipa_wan_rx rx = { 0 };
    unsigned before = received;
    uint8_t buf[32 + sizeof(wire)];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x01;                 /* IPA_STATUS_PACKET opcode */
    buf[4] = sizeof(wire) - QMAP_HDR_LEN;
    buf[6] = 24;                   /* source endpoint */
    buf[30] = 24;                  /* destination endpoint */
    memcpy(buf + 32, wire, sizeof(wire));

    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf)) == EPROTONOSUPPORT);
    assert(ipa_wan_rx_init(&rx, 0, scratch, sizeof(scratch), 24, 36) == EPROTONOSUPPORT);
    assert(ipa_wan_rx_init(&rx, IPA_WAN_RX_STATUS_55_QMAP, scratch, sizeof(scratch), 24, 36) == 0);
    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf)) == 0);
    assert(received == before + 1 && ipa_wan_rx_finish(&rx) == 0);

    /* A frame split across two feeds is reassembled before delivery. */
    before = received;
    assert(ipa_wan_rx_feed(&rx, buf, 41) == 0 && received == before);
    assert(ipa_wan_rx_feed(&rx, buf + 41, sizeof(buf) - 41) == 0);
    assert(received == before + 1 && ipa_wan_rx_finish(&rx) == 0);

    /* Short status and short frame header are rejected; a retained fragment fails finish. */
    before = received;
    assert(ipa_wan_rx_feed(&rx, buf, 31) == EMSGSIZE);
    assert(ipa_wan_rx_feed(&rx, buf, 35) == EMSGSIZE);
    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf) - 1) == 0 && received == before);
    assert(ipa_wan_rx_finish(&rx) == EMSGSIZE);

    /* A status for another endpoint is rejected, not delivered. */
    before = received;
    buf[30] = 23;
    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf)) == EPROTO);
    buf[30] = 24;

    /* An empty packet status terminates an aggregate without delivering. */
    before = received;
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x01; buf[6] = 24; buf[30] = 24;
    assert(ipa_wan_rx_feed(&rx, buf, 32) == 0 && received == before);

    /* v5 checksum frame: base header with next-header bit plus the 4-byte extension. */
    before = received;
    uint8_t v5[32 + 8 + sizeof(ip) + 3];
    memset(v5, 0, sizeof(v5));
    v5[0] = 0x01; v5[4] = sizeof(ip) + 3; v5[6] = 24; v5[30] = 24;
    v5[32] = 0x40 | 3; v5[33] = wire[1]; v5[35] = sizeof(ip) + 3;
    v5[36] = 0x04; v5[37] = 0x80;
    memcpy(v5 + 40, ip, sizeof(ip));
    assert(ipa_wan_rx_feed(&rx, v5, sizeof(v5)) == 0);
    assert(received == before + 1 && ipa_wan_rx_finish(&rx) == 0);

    /* Multi-QMAP aggregate under one IPA 5.5 status header: 2-frame and 3-frame aggregates. */
    {
        uint8_t agg_scratch[256];
        struct ipa_wan_rx agg_rx = { 0 };
        assert(ipa_wan_rx_init(&agg_rx, IPA_WAN_RX_STATUS_55_QMAP, agg_scratch,
            sizeof(agg_scratch), 24, 36) == 0);

        uint8_t agg2[32 + 2 * sizeof(wire)];
        memset(agg2, 0, sizeof(agg2));
        agg2[0] = 0x01;
        agg2[4] = (uint8_t)(2 * sizeof(wire));
        agg2[6] = 24; agg2[30] = 24;
        memcpy(agg2 + 32, wire, sizeof(wire));
        memcpy(agg2 + 32 + sizeof(wire), wire, sizeof(wire));
        before = received;
        assert(ipa_wan_rx_feed(&agg_rx, agg2, sizeof(agg2)) == 0);
        assert(received == before + 2 && ipa_wan_rx_finish(&agg_rx) == 0);

        uint8_t agg3[32 + 3 * sizeof(wire)];
        memset(agg3, 0, sizeof(agg3));
        agg3[0] = 0x01;
        agg3[4] = (uint8_t)(3 * sizeof(wire));
        agg3[6] = 24; agg3[30] = 24;
        for (unsigned k = 0; k < 3u; k++) {
            memcpy(agg3 + 32 + k * sizeof(wire), wire, sizeof(wire));
        }
        before = received;
        assert(ipa_wan_rx_feed(&agg_rx, agg3, sizeof(agg3)) == 0);
        assert(received == before + 3 && ipa_wan_rx_finish(&agg_rx) == 0);

        /* Sub-frame with qlen == 0 must fail aggregate validation and not consume as a valid aggregate. */
        uint8_t bad_agg[32 + sizeof(wire) + QMAP_HDR_LEN];
        memset(bad_agg, 0, sizeof(bad_agg));
        bad_agg[0] = 0x01;
        bad_agg[4] = (uint8_t)(sizeof(wire) + QMAP_HDR_LEN);
        bad_agg[6] = 24; bad_agg[30] = 24;
        memcpy(bad_agg + 32, wire, sizeof(wire));
        /* Trailing QMAP header has pkt_len == 0 (bytes 2..3 are 0): validator must reject aggregate. */
        bad_agg[32 + sizeof(wire) + 1] = wire[1];
        before = received;
        int bad_rc = ipa_wan_rx_feed(&agg_rx, bad_agg, sizeof(bad_agg));
        assert(bad_rc == EMSGSIZE && received == before + 1);
        assert(ipa_wan_rx_finish(&agg_rx) == 0);
    }
}
static uint8_t var_wire[256];
static size_t var_wire_len;
static unsigned var_transmitted;
static int capture_var(const uint8_t *frame, size_t size)
{
    assert(!ipa_lock_held && size <= sizeof(var_wire));
    memcpy(var_wire, frame, size);
    var_wire_len = size;
    var_transmitted++;
    return 0;
}
static void build_icmp6_pkt(uint8_t *ip6, const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
    uint8_t icmp_type, const uint8_t *body, size_t body_len)
{
    size_t icmp_len = 4u + body_len;
    memset(ip6, 0, 40u + icmp_len);
    ip6[0] = 0x60;
    ip6[4] = (uint8_t)(icmp_len >> 8);
    ip6[5] = (uint8_t)(icmp_len & 0xff);
    ip6[6] = 58u;
    ip6[7] = 255u;
    memcpy(ip6 + 8, src_ip6, 16);
    memcpy(ip6 + 24, dst_ip6, 16);
    uint8_t *icmp = ip6 + 40u;
    icmp[0] = icmp_type;
    if (body_len != 0) memcpy(icmp + 4, body, body_len);
}
static void test_ipv6_and_multi_pdp_raw(void)
{
    /* 1. Pure-IPv6 pdp_ip0 brings carrier/running up without an IPv4 address. */
    annibale_ipa_configure_v4(0, 0, 0, 0, 0, IPA_DEFAULT_MTU);
    assert(!ipa_link_up && !active_media());
    annibale_ipa_set_pdp_family_up(1, 6, true, 1280);
    assert(ipa_pdp[0].v6_up && ipa_pdp[0].link_up && ipa_link_up && active_media());
    assert(mtu_now == 1280 && (flags_now & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING));
    annibale_ipa_set_pdp_family_up(3, 6, true, 1400);
    assert(ipa_pdp[2].v6_up && ipa_pdp[2].link_up);

    annibale_ipa_set_tx_handler(capture_var, 1);
    var_transmitted = 0;
    received_v6 = 0;
    dad_notifies = 0;

    /* 2. Global ICMPv6 DAD NS (src == ::) transmits via QMAP and triggers WDS 0x5561 DAD notify. */
    static const uint8_t unspec[16] = {0};
    static const uint8_t sn_mcast[16] = {0xff, 0x02, 0,0,0,0,0,0,0,0,0,1, 0xff, 0, 0, 1};
    static const uint8_t global_v6[16] = {0x20, 0x01, 0x0d, 0xb8, 0,0,0,0,0,0,0,0,0,0,0,1};
    static const uint8_t ll_v6[16] = {0xfe, 0x80, 0,0,0,0,0,0,0,0,0,0,0,0,0,0x10};
    uint8_t ns_body[20] = {0};
    mbuf_t m;
    unsigned chunks = 1;

    memcpy(ns_body + 4, global_v6, 16);
    mbuf_allocpacket(0, 40 + 24, &chunks, &m);
    build_icmp6_pkt(m->data, unspec, sn_mcast, 135, ns_body, sizeof(ns_body));
    pending_tx_mbuf = m;
    ipa_start(ipa_pdp[2].ifp);
    assert(var_transmitted == 1 && var_wire[1] == 3 && dad_notifies == 1);
    assert(dad_last_mux == 3 && dad_last_prefix == 64 && !memcmp(dad_last_ip6, global_v6, 16));

    /* 3. Link-local DAD NS does not trigger WDS 0x5561. */
    memcpy(ns_body + 4, ll_v6, 16);
    mbuf_allocpacket(0, 40 + 24, &chunks, &m);
    build_icmp6_pkt(m->data, unspec, sn_mcast, 135, ns_body, sizeof(ns_body));
    ipa_send_mbuf(ipa_pdp[2].ifp, m);
    assert(var_transmitted == 2 && dad_notifies == 1);

    /* 4. ICMPv6 Router Solicitation (type 133) transmits raw IPv6 over QMAP. */
    static const uint8_t all_rtrs[16] = {0xff, 0x02, 0,0,0,0,0,0,0,0,0,0,0,0,0,2};
    uint8_t rs_body[4] = {0};
    mbuf_allocpacket(0, 40 + 8, &chunks, &m);
    build_icmp6_pkt(m->data, ll_v6, all_rtrs, 133, rs_body, sizeof(rs_body));
    ipa_send_mbuf(ipa_pdp[0].ifp, m);
    assert(var_transmitted == 3 && var_wire[1] == 1 && var_wire_len == 4 + 48 && (var_wire[4] >> 4) == 6);

    /* 5. Inbound IPv6 over QMAP delivers raw IPv6 to the matching pdp_ip interface and ipa_demux classifies it. */
    var_wire[1] = 3;
    annibale_ipa_rx_qmap(var_wire, var_wire_len);
    assert(received_v6 == 1 && last_rx_ifp == ipa_pdp[2].ifp && last_v6_len == 48);
    protocol_family_t pf = 0;
    mbuf_allocpacket(0, 48, &chunks, &m);
    memcpy(m->data, last_v6_frame, 48);
    assert(ipa_demux(ipa_pdp[2].ifp, m, NULL, &pf) == 0 && pf == PF_INET6);
    m->data[0] = 0x45;
    assert(ipa_demux(ipa_pdp[2].ifp, m, NULL, &pf) == 0 && pf == PF_INET);
    m->data[0] = 0x00;
    assert(ipa_demux(ipa_pdp[2].ifp, m, NULL, &pf) == EJUSTRETURN);
    u_int32_t pre = 99, post = 99;
    assert(ipa_framer(ipa_pdp[2].ifp, &m, NULL, NULL, NULL, &pre, &post) == 0 && pre == 0 && post == 0);
    assert(ipa_add_proto(ipa_pdp[2].ifp, PF_INET, NULL, 0) == 0 && ipa_add_proto(ipa_pdp[2].ifp, PF_INET6, NULL, 0) == 0);
    assert(ipa_del_proto(ipa_pdp[2].ifp, PF_INET) == 0 && ipa_attach_proto(ipa_pdp[2].ifp, PF_INET6) == 0);
    mbuf_freem(m);
}
static unsigned direct_mbuf_tx_calls;
static uint8_t direct_mbuf_tx_mux;
static size_t direct_mbuf_tx_len;
static int capture_mbuf(mbuf_t packet, size_t ip_len, uint8_t mux_id, uint8_t dad_out[16], bool *dad_valid_out)
{
    assert(!ipa_lock_held && packet != NULL && ip_len >= 20u);
    direct_mbuf_tx_calls++;
    direct_mbuf_tx_mux = mux_id;
    direct_mbuf_tx_len = ip_len;
    uint8_t tmp[256];
    assert(ip_len <= sizeof(tmp) && mbuf_copydata(packet, 0, ip_len, tmp) == 0);
    *dad_valid_out = ipa_extract_ipv6_dad(tmp, ip_len, dad_out);
    return 0;
}
static void test_direct_mbuf_tx_fastpath(void)
{
    annibale_ipa_set_tx_handler(capture, 7);
    annibale_ipa_set_tx_mbuf_handler(capture_mbuf);
    unsigned legacy_before = transmitted, dad_before = dad_notifies;
    direct_mbuf_tx_calls = 0;
    assert(output_ip() == 0);
    assert(direct_mbuf_tx_calls == 1 && direct_mbuf_tx_mux == 7 && direct_mbuf_tx_len == sizeof(ip));
    assert(transmitted == legacy_before); /* legacy tx_fn bypassed */

    /* IPv6 DAD NS over direct mbuf fast path triggers DAD notify. */
    mbuf_t m = NULL;
    unsigned chunks = 1;
    mbuf_allocpacket(0, 64u, &chunks, &m);
    memset(m->data, 0, 64u);
    m->data[0] = 0x60u; m->data[6] = 58u; m->data[40] = 135u;
    m->data[48] = 0x24u; m->data[49] = 0x09u; m->data[63] = 0x77u;
    ipa_send_mbuf(ipa_ifp, m);
    assert(direct_mbuf_tx_calls == 2 && dad_notifies == dad_before + 1);
    assert(dad_last_mux == 7 && dad_last_prefix == 64 && dad_last_ip6[0] == 0x24u && dad_last_ip6[15] == 0x77u);

    /* annibale_ipa_set_tx_handler() clears ipa_modem_tx_mbuf_fn cleanly. */
    annibale_ipa_set_tx_handler(capture, 7);
    assert(output_ip() == 0);
    assert(direct_mbuf_tx_calls == 2 && transmitted == legacy_before + 1);
}
static int blocking_capture(const uint8_t *frame, size_t size)
{
    assert(!ipa_lock_held && frame && size == sizeof(wire));
    assert(pthread_mutex_lock(&test_lock) == 0);
    assert(!callback_entered);
    callback_entered = true;
    assert(pthread_cond_broadcast(&test_wait) == 0);
    while (!callback_released) {
        assert(pthread_cond_wait(&test_wait, &test_lock) == 0);
    }
    assert(pthread_mutex_unlock(&test_lock) == 0);
    return 0;
}
static void *send_packet(void *unused)
{
    (void)unused;
    assert(output_ip() == 0);
    return NULL;
}
static void *change_handler(void *arg)
{
    bool replace = *(bool *)arg;
    annibale_ipa_set_tx_handler(replace ? capture : NULL, replace ? 9 : 0);
    return NULL;
}
static void test_tx_handler_change(bool replace)
{
    pthread_t sender, changer;
    uint64_t drops = ipa_state.tx_drops;
    unsigned submitted = transmitted;

    callback_entered = callback_released = detach_waiting = false;
    annibale_ipa_set_tx_handler(blocking_capture, 0);
    assert(pthread_create(&sender, NULL, send_packet, NULL) == 0);
    assert(pthread_mutex_lock(&test_lock) == 0);
    while (!callback_entered) {
        assert(pthread_cond_wait(&test_wait, &test_lock) == 0);
    }
    assert(pthread_create(&changer, NULL, change_handler, &replace) == 0);
    while (!detach_waiting) {
        assert(pthread_cond_wait(&test_wait, &test_lock) == 0);
    }
    assert(pthread_mutex_unlock(&test_lock) == 0);

    assert(output_ip() == 0 && ipa_state.tx_drops == drops + 1);

    assert(pthread_mutex_lock(&test_lock) == 0);
    callback_released = true;
    assert(pthread_cond_broadcast(&test_wait) == 0);
    assert(pthread_mutex_unlock(&test_lock) == 0);
    assert(pthread_join(sender, NULL) == 0);
    assert(pthread_join(changer, NULL) == 0);
    assert(output_ip() == 0);
    if (replace) {
        assert(ipa_state.tx_drops == drops + 1 && transmitted == submitted + 1 && wire[1] == 9);
        assert(!memcmp(wire + 4, ip, sizeof(ip)));
    } else {
        assert(ipa_state.tx_drops == drops + 2 && transmitted == submitted);
    }
}
int main(void)
{
    uint8_t aggregate[4 * sizeof(wire)];
    ipa_ifp = &ipa_lock;
    ipa_pdp[0].ifp = ipa_ifp;
    ipa_pdp[0].mux_id = 1;
    ipa_pdp[0].mtu = IPA_DEFAULT_MTU;
    (void)ipa_inited;
    annibale_ipa_configure_v4(0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1400);
    assert_offline();
    assert((flags_now & IFF_UP) && mtu_now == 1400 && !links_on && !links_off);
    flags_now &= ~IFF_UP;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFADDR, NULL) == 0);
    assert(flags_now & IFF_UP);
    assert_offline();
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert_offline();
    assert(!strcmp(sysctl_cellular_ipv4, "192.0.2.1"));
    assert(!strcmp(sysctl_cellular_gw, "192.0.2.2"));
    assert(!strcmp(sysctl_cellular_dns, "198.51.100.3,203.0.113.4"));
    annibale_ipa_set_tx_handler(capture, 7);
    assert(active_media() && (flags_now & IFF_RUNNING) && last_link_on_mtu == 1400 && links_on == 1);
    flags_now &= ~IFF_UP; /* The BSD ioctl changes administrative flags before calling ipa_ioctl. */
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert(active_media() && !(flags_now & IFF_RUNNING) && links_on == 1 && !links_off);
    flags_now |= IFF_UP;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert((flags_now & IFF_RUNNING) && links_on == 1 && !links_off);
    assert(output_ip() == 0 && transmitted == 1);
    assert(wire[0] == 3 && wire[1] == 7 && wire[2] == 0 && wire[3] == 32);
    assert(!memcmp(wire + 4, ip, sizeof(ip)) && !wire[33] && !wire[34] && !wire[35]);
    for (size_t i = 0; i < 4; i++) {
        memcpy(aggregate + i * sizeof(wire), wire, sizeof(wire));
    }
    aggregate[sizeof(wire) + 1] = 8;        /* Valid IPv4 data, different mux. */
    aggregate[2 * sizeof(wire)] |= 0x80;    /* Control bit: never deliver as IP. */
    after_receive = change_mux;
    annibale_ipa_rx_qmap(aggregate, sizeof(aggregate));
    assert(received == 2 && ipa_state.rx_pkts == 2); /* Both MUX 7 frames use the batch snapshot. */
    annibale_ipa_rx_qmap(wire, sizeof(wire)); /* New batch follows MUX 8. */
    assert(received == 2);
    annibale_ipa_set_tx_handler(capture, 0); /* Zero preserves the configured MUX. */
    assert(output_ip() == 0 && transmitted == 2 && wire[1] == 8);
    annibale_ipa_rx_qmap(wire, sizeof(wire) - 1);
    assert(received == 2);
    annibale_ipa_rx_qmap(wire, sizeof(wire));
    assert(received == 3);
    test_rx_v5();
    test_wan_rx_status();
    assert(output_ip() == 0 && transmitted == 3);
    assert(!memcmp(wire + 4, ip, sizeof(ip)));
    test_tx_handler_change(true);
    test_tx_handler_change(false);
    assert_offline();
    assert(links_off == 1 && links_on == 1 && (flags_now & IFF_UP));
    assert(!strcmp(sysctl_cellular_ipv4, "192.0.2.1") && mtu_now == 1400);
    assert(ipa_ioctl(ipa_ifp, SIOCSIFADDR, NULL) == 0);
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert_offline();
    assert(output_ip() == 0 && transmitted == 4 && ipa_state.tx_drops == 4);
    annibale_ipa_configure_v4(0, 0, 0, 0, 0, IPA_DEFAULT_MTU);
    assert(!ipa_link_up && mtu_now == 1500 && links_off == 1);
    assert(!strcmp(sysctl_cellular_ipv4, "0.0.0.0"));
    assert(!strcmp(sysctl_cellular_gw, "0.0.0.0"));
    assert(!strcmp(sysctl_cellular_dns, "0.0.0.0"));
    before_set_mtu = register_before_runtime_mtu_commit;
    annibale_ipa_configure_v4(0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1300);
    assert(active_media() && last_link_on_mtu == 1300 && links_on == 2 && links_off == 1);

    flags_now &= ~IFF_UP;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    annibale_ipa_set_tx_handler(capture, 8);
    assert(active_media() && !(flags_now & (IFF_UP | IFF_RUNNING)) && links_on == 2);
    annibale_ipa_configure_v4(0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1250);
    assert(active_media() && (flags_now & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING));
    assert(mtu_now == 1250 && links_on == 2);
    annibale_ipa_set_tx_handler(NULL, 0);
    assert_offline();
    assert((flags_now & IFF_UP) && links_off == 2);

    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    during_link_event = withdraw_provider_during_link_event;
    annibale_ipa_set_tx_handler(capture, 8);
    assert_offline();
    assert(last_link_on_mtu == 1250 && links_on == 3 && links_off == 3);

    struct ifreq set_mtu = { .ifr_mtu = 1320 };
    unsigned writes_before = mtu_writes;
    mtu_error = EIO;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFMTU, &set_mtu) == EIO);
    assert(mtu_writes == writes_before + 1 && mtu_now == 1250 && ipa_state.mtu == 1250);
    mtu_error = 0;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFMTU, &set_mtu) == 0 && mtu_now == 1320);
    assert(mtu_writes == writes_before + 2 && ipa_state.mtu == 1250);
    set_mtu.ifr_mtu = 1501;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFMTU, &set_mtu) == EINVAL && mtu_writes == writes_before + 2);
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0 && mtu_now == 1320);
    assert_offline();
    annibale_ipa_configure_v4(0, 0, 0, 0, 0, IPA_DEFAULT_MTU);
    assert_offline();
    assert((flags_now & IFF_UP) && mtu_now == 1500 && links_on == 3 && links_off == 3);

    /* ---- multi-PDP: pdp_ip1..3 ctx, mux demux, per-ctx TX stamp, block mask, mux1 compat ---- */
    annibale_ipa_set_tx_handler(capture, 1);
    for (unsigned i = 1; i < 4; i++) {
        ipa_pdp[i].mux_id = (uint8_t)(i + 1);
        ipa_pdp[i].ifp = (ifnet_t)(uintptr_t)(0x2000u + i);
        ipa_pdp[i].mtu = IPA_DEFAULT_MTU;
    }
    {
        uint8_t frame[sizeof(wire)];
        unsigned rx_before = received;
        memcpy(frame, wire, sizeof(wire));
        frame[1] = 3;
        annibale_ipa_rx_qmap(frame, sizeof(frame));
        assert(received == rx_before + 1 && last_rx_ifp == ipa_pdp[2].ifp);
        pdp_blocked_stub[2] = true;
        annibale_ipa_rx_qmap(frame, sizeof(frame));
        assert(received == rx_before + 1);
        pdp_blocked_stub[2] = false;
        frame[1] = 9;
        annibale_ipa_rx_qmap(frame, sizeof(frame));
        assert(received == rx_before + 1);
    }
    annibale_ipa_configure_pdp(1, 0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1300);
    assert(!strcmp(sysctl_cellular_ipv4, "192.0.2.1") && ipa_pdp[0].v4_up);
    annibale_ipa_configure_pdp(2, 0xc0000201, 0xc0000202, 0xffffff00, 0, 0, 1400);
    assert(ipa_pdp[1].v4_up && ipa_pdp[1].link_up);
    {
        mbuf_t m;
        unsigned chunks = 1;
        unsigned tx_before = transmitted;
        mbuf_allocpacket(0, sizeof(ip), &chunks, &m);
        memcpy(m->data, ip, sizeof(ip));
        ipa_send_mbuf(ipa_pdp[1].ifp, m);
        assert(transmitted == tx_before + 1 && wire[1] == 2 && !memcmp(wire + 4, ip, sizeof(ip)));
        pdp_blocked_stub[1] = true;
        mbuf_allocpacket(0, sizeof(ip), &chunks, &m);
        memcpy(m->data, ip, sizeof(ip));
        ipa_send_mbuf(ipa_pdp[1].ifp, m);
        assert(transmitted == tx_before + 1);
        pdp_blocked_stub[1] = false;
    }
    assert(ipa_ioctl(ipa_ifp, SIOCSIFCONGESTEDLINK, NULL) == 0);
    annibale_ipa_set_tx_handler(NULL, 0);
    assert(!ipa_pdp[0].link_up && !ipa_pdp[1].link_up);
    annibale_ipa_set_tx_handler(capture, 1);
    assert(ipa_pdp[0].link_up && ipa_pdp[1].link_up);
    test_ipv6_and_multi_pdp_raw();
    test_direct_mbuf_tx_fastpath();
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", "-pthread", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=20)
    if result.returncode:
        print(result.stderr, end="")
        result.check_returncode()
    output = result.stdout
    assert output.splitlines() == [
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1400 link=down",
        "annibale-ipa: pdp_ip0 runtime configured=no mtu=1500 link=down",
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1300 link=up",
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1250 link=up",
        "annibale-ipa: pdp_ip0 runtime configured=no mtu=1500 link=down",
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1300 link=up",
        "annibale-ipa: pdp_ip1 runtime configured=yes mtu=1400 link=up",
        "annibale-ipa: pdp_ip0 runtime configured=no mtu=1500 link=down",
    ], output
    print("PASS: pdp_ip0 carrier ordering, administrative flags and original MTU ioctl")
    print("PASS: MAP v5 ordinary checksum receive and safe rejection of unsupported frames")
    print("PASS: multi-PDP mux demux, IPv6-only carrier, raw-IP TXSTART and WDS 0x5561 DAD notify")

# ---- AppleIPAppender selector dispatch: extracted production code, stub-compiled (Q5) ----

root = Path(__file__).resolve().parents[2]
cpp_text = (root / "xnu/files/iokit/Kernel/AnnibaleBaseband.cpp").read_text()
clients_text = (root / "xnu/files/iokit/Kernel/AnnibaleBasebandClients.inc").read_text()

def between(text, begin, end):
    a = text.index(begin) + len(begin)
    return text[a:text.index(end, a)]

state_block = between(cpp_text, "/* appender-state-begin */", "/* appender-state-end */")
impl_block = between(clients_text, "/* appender-impl-begin */", "/* libPCITransport's PDP listener")
method_at = impl_block.index("AppleIPAppenderUserClient::externalMethod")
brace_at = impl_block.index("{\n", method_at)
impl_block = (
    impl_block[:method_at]
    + "static IOReturn bb_appender_dispatch(uint32_t selector, IOExternalMethodArguments *args)\n"
    + impl_block[brace_at:]
)
impl_block = impl_block.replace("\nIOReturn\nstatic IOReturn bb_appender_dispatch", "\nstatic IOReturn bb_appender_dispatch", 1)
for dropped in ("\t(void)dispatch;\n", "\t(void)target;\n", "\t(void)reference;\n"):
    impl_block = impl_block.replace(dropped, "")

APPENDER_HARNESS = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef int IOReturn;
#define kIOReturnSuccess 0
#define kIOReturnBadArgument 1
#define kIOReturnUnsupported 2
#define kIOReturnNoMemory 3
typedef uint64_t io_user_reference_t;
typedef io_user_reference_t OSAsyncReference64[4];
#define kOSAsyncRef64Count 4
#define MACH_PORT_NULL 0
#define BB_FRAME_MAX 65536u
struct IOMemoryDescriptor {
    uint64_t len;
    uint8_t *buf;
    uint64_t getLength() const { return len; }
};
struct IOExternalMethodArguments {
    uint32_t scalarInputCount = 0, scalarOutputCount = 0;
    uint32_t structureInputSize = 0, structureOutputSize = 0, structureOutputDescriptorSize = 0;
    uint64_t scalarInput[4] = {};
    uint64_t scalarOutput[4] = {};
    void *structureInput = nullptr;
    void *structureOutput = nullptr;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr;
    uint32_t asyncWakePort = 0;
    io_user_reference_t *asyncReference = nullptr;
    uint32_t asyncReferenceCount = 0;
};
static int bb_lock_stub;
static int *bb_lock = &bb_lock_stub;
#define IOLockLock(l) ((void)(l))
#define IOLockUnlock(l) ((void)(l))
#define IOLog(...) ((void)0)
static void *IOMallocData(size_t n) { return malloc(n); }
static void IOFreeData(void *p, size_t) { free(p); }
static IOReturn bb_copy_out(IOExternalMethodArguments *args, const uint8_t *data, uint32_t len)
{
    if (args->structureOutputDescriptor != nullptr) {
        IOMemoryDescriptor *m = args->structureOutputDescriptor;
        uint32_t n = len < m->len ? len : (uint32_t)m->len;
        memset(m->buf, 0, (size_t)m->len);
        if (data != nullptr && n != 0) memcpy(m->buf, data, n);
        args->structureOutputDescriptorSize = n;
        return kIOReturnSuccess;
    }
    if (args->structureOutput != nullptr) {
        uint32_t n = len < args->structureOutputSize ? len : args->structureOutputSize;
        if (data != nullptr && n != 0) memcpy(args->structureOutput, data, n);
        args->structureOutputSize = n;
    }
    return kIOReturnSuccess;
}
''' + state_block + impl_block + r'''
static void reset_state(void) { memset(&bb_appender, 0, sizeof(bb_appender)); }
int main(void)
{
    IOExternalMethodArguments a;
    uint32_t in2[2];
    uint8_t outbuf[64];
    uint8_t descbuf[16];
    IOMemoryDescriptor desc{sizeof(descbuf), descbuf};
    io_user_reference_t refs[4] = {11, 22, 33, 44};

    reset_state();
    in2[0] = 3; in2[1] = 0x11223344u;
    a.structureInput = in2; a.structureInputSize = sizeof(in2);
    assert(bb_appender_dispatch(0, &a) == kIOReturnSuccess && bb_appender.flow_ids[3] == 0x11223344u);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 2; a.scalarInput[0] = 1; a.scalarInput[1] = 77;
    assert(bb_appender_dispatch(0, &a) == kIOReturnSuccess && bb_appender.flow_ids[1] == 77);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 1; a.scalarInput[0] = 3; a.scalarOutputCount = 4;
    assert(bb_appender_dispatch(1, &a) == kIOReturnSuccess && bb_appender.flow_ids[3] == 0);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 1; a.scalarInput[0] = 1; a.scalarOutputCount = 4;
    assert(bb_appender_dispatch(2, &a) == kIOReturnSuccess && a.scalarOutput[0] == 77 && a.scalarOutputCount == 1);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 1; a.scalarInput[0] = 1; a.scalarOutputCount = 4;
    assert(bb_appender_dispatch(3, &a) == kIOReturnSuccess && bb_appender.enabled && a.scalarOutput[0] == 1);
    in2[0] = 100; in2[1] = 200;
    a = IOExternalMethodArguments{};
    a.structureInput = in2; a.structureInputSize = sizeof(in2);
    assert(bb_appender_dispatch(4, &a) == kIOReturnSuccess && bb_appender.dormancy_interval == 100 && bb_appender.dormancy_param == 200);
    a = IOExternalMethodArguments{};
    a.scalarOutputCount = 4; a.scalarOutput[0] = 9;
    assert(bb_appender_dispatch(5, &a) == kIOReturnSuccess && a.scalarOutput[0] == 0);
    memset(outbuf, 0xff, sizeof(outbuf));
    a = IOExternalMethodArguments{};
    a.structureOutput = outbuf; a.structureOutputSize = sizeof(outbuf);
    assert(bb_appender_dispatch(6, &a) == kIOReturnSuccess && outbuf[0] == 0 && outbuf[63] == 0);
    memset(outbuf, 0xff, sizeof(outbuf));
    a = IOExternalMethodArguments{};
    a.structureOutput = outbuf; a.structureOutputSize = sizeof(outbuf);
    assert(bb_appender_dispatch(7, &a) == kIOReturnSuccess && outbuf[0] == 1 && outbuf[1] == 0 && outbuf[63] == 0);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 1; a.scalarInput[0] = 0xffffffffffffffffULL;
    assert(bb_appender_dispatch(8, &a) == kIOReturnSuccess && bb_appender.link_quality == -1);
    assert(bb_appender_dispatch(9, &a) == kIOReturnSuccess);
    assert(bb_appender_dispatch(11, &a) == kIOReturnSuccess);
    memset(descbuf, 0xff, sizeof(descbuf));
    a = IOExternalMethodArguments{};
    a.scalarOutputCount = 2; a.scalarOutput[0] = 9; a.scalarOutput[1] = 9;
    a.structureOutputDescriptor = &desc;
    assert(bb_appender_dispatch(10, &a) == kIOReturnSuccess && a.scalarOutput[0] == 0 && a.scalarOutput[1] == 0);
    assert(descbuf[0] == 0 && descbuf[15] == 0 && a.structureOutputDescriptorSize == 0);
    a.structureOutputDescriptor = &desc;
    assert(bb_appender_dispatch(12, &a) == kIOReturnSuccess);
    assert(bb_appender_dispatch(18, &a) == kIOReturnSuccess);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 1; a.scalarInput[0] = 1;
    assert(bb_appender_dispatch(13, &a) == kIOReturnSuccess && bb_appender.lp_throttle_en);
    assert(bb_appender_dispatch(14, &a) == kIOReturnSuccess && bb_appender.lp_throttle_act);
    memset(outbuf, 0xff, sizeof(outbuf));
    a = IOExternalMethodArguments{};
    a.structureOutput = outbuf; a.structureOutputSize = sizeof(outbuf);
    assert(bb_appender_dispatch(15, &a) == kIOReturnSuccess && outbuf[0] == 0 && outbuf[63] == 0);
    assert(bb_appender_dispatch(19, &a) == kIOReturnSuccess && outbuf[0] == 0);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 2; a.scalarInput[0] = 1; a.scalarInput[1] = 1;
    assert(bb_appender_dispatch(16, &a) == kIOReturnSuccess && bb_appender.pdp_blocked_mask == 2u);
    assert(annibale_bb_pdp_is_blocked(1) && !annibale_bb_pdp_is_blocked(0) && !annibale_bb_pdp_is_blocked(8));
    a.scalarInput[0] = 9;
    assert(bb_appender_dispatch(16, &a) == kIOReturnBadArgument);
    a.scalarInputCount = 1;
    assert(bb_appender_dispatch(16, &a) == kIOReturnBadArgument);
    a.scalarInputCount = 2; a.scalarInput[0] = 1; a.scalarInput[1] = 0;
    assert(bb_appender_dispatch(16, &a) == kIOReturnSuccess && bb_appender.pdp_blocked_mask == 0);
    a = IOExternalMethodArguments{};
    a.scalarInputCount = 1; a.scalarInput[0] = 1; a.scalarOutputCount = 1; a.scalarOutput[0] = 9;
    assert(bb_appender_dispatch(17, &a) == kIOReturnSuccess && a.scalarOutput[0] == 0);
    a.scalarInput[0] = 0;
    assert(bb_appender_dispatch(3, &a) == kIOReturnSuccess && !bb_appender.enabled && a.scalarOutput[0] == 0);
    a = IOExternalMethodArguments{};
    assert(bb_appender_dispatch(20, &a) == kIOReturnSuccess && !bb_appender.filter_cb_set);
    a.asyncWakePort = 0x1234; a.asyncReference = refs; a.asyncReferenceCount = 2;
    assert(bb_appender_dispatch(20, &a) == kIOReturnSuccess && bb_appender.filter_cb_set);
    assert(bb_appender.filter_cb_ref[0] == 11 && bb_appender.filter_cb_ref[1] == 22 && bb_appender.filter_cb_ref[2] == 0);
    assert(bb_appender_dispatch(21, &a) == kIOReturnUnsupported);
    assert(bb_appender_dispatch(999, &a) == kIOReturnUnsupported);
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "appender_test.cpp"
    exe = source.with_suffix("")
    source.write_text(APPENDER_HARNESS)
    subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    str(source), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=20)
    if result.returncode:
        print(result.stderr, end="")
        result.check_returncode()
    print("PASS: AppleIPAppender 21-selector dispatch (extracted, stub-compiled)")
