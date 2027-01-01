#!/usr/bin/env python3
"""Host ASan/UBSan test compiling production annibale_apple80211.c directly.

Verifies waffle-gated Wi-Fi scan IOCTLs (Part B of Problem 1) and K90 preservation:
1. CARD_CAPABILITIES (12) bits 22 & 46 on waffle vs K90.
2. SCAN_REQ_MULTIPLE (86) parsing (channels, single named SSID, wildcard SSID,
   multiple SSIDs, invalid ssid_count > 10, ssid_len > 32, short req_len,
   truncated channel array, oversized req_len > 0x14e8, K90 EOPNOTSUPP).
3. scan_type == 3 (SCAN_TYPE_CACHED) on waffle (no OTA scan queued, readers reset,
   no EVENT_SCAN_DONE) vs K90 (queues OTA scan).
4. 6 GHz-only channel list on waffle (completes with EVENT_SCAN_DONE, resets readers,
   returns 0, lock-safe) vs K90 (returns EINVAL).
5. BACKGROUND_SCAN (47) on waffle (req_len >= 4 returns 0, < 4 returns EINVAL) vs K90 (EOPNOTSUPP).
6. give_network() (SCAN_RESULT 11) caller_tag preservation at 0x88c on waffle vs K90.
"""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BSD_DIR = ROOT / "xnu/files/bsd"
APPLE80211_C = BSD_DIR / "dev/annibale/annibale_apple80211.c"

STUB_HEADERS = {
    "kern/clock.h": r"""
#ifndef _STUB_KERN_CLOCK_H_
#define _STUB_KERN_CLOCK_H_
#include <stdint.h>
typedef uint64_t clock_sec_t;
typedef uint32_t clock_usec_t;
#define NSEC_PER_MSEC 1000000ULL
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
void clock_get_system_microtime(clock_sec_t *secs, clock_usec_t *microsecs);
void delay_for_interval(uint32_t interval, uint64_t scale_factor);
#endif
""",
    "kern/kalloc.h": r"""
#ifndef _STUB_KERN_KALLOC_H_
#define _STUB_KERN_KALLOC_H_
#include <stddef.h>
#define Z_WAITOK 1
#define Z_ZERO   2
void *kalloc_data(size_t size, int flags);
void kfree_data(void *ptr, size_t size);
#endif
""",
    "kern/locks.h": r"""
#ifndef _STUB_KERN_LOCKS_H_
#define _STUB_KERN_LOCKS_H_
typedef struct { const char *name; } lck_grp_t;
typedef struct { int held; const lck_grp_t *grp; } lck_mtx_t;
#define LCK_GRP_DECLARE(var, name) lck_grp_t var = { (name) }
#define LCK_MTX_DECLARE(var, grp)  lck_mtx_t var = { 0, (grp) }
void lck_mtx_lock(lck_mtx_t *mtx);
void lck_mtx_unlock(lck_mtx_t *mtx);
#endif
""",
    "libkern/libkern.h": r"""
#ifndef _STUB_LIBKERN_LIBKERN_H_
#define _STUB_LIBKERN_LIBKERN_H_
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef __printflike
#define __printflike(a, b) __attribute__((format(printf, a, b)))
#endif
#ifndef __DECONST
#define __DECONST(type, var) ((type)(uintptr_t)(var))
#endif
typedef uint64_t user_addr_t;
#ifndef USER_ADDR_NULL
#define USER_ADDR_NULL ((user_addr_t)0)
#endif
typedef int errno_t;
size_t strlcpy(char *dst, const char *src, size_t size);
int memset_s(void *s, size_t smax, int c, size_t n);
#endif
""",
    "sys/errno.h": r"""
#ifndef _STUB_SYS_ERRNO_H_
#define _STUB_SYS_ERRNO_H_
#undef KERNEL
#include_next <sys/errno.h>
#define KERNEL 1
#ifndef EAUTH
#define EAUTH 80
#endif
#endif
""",
    "sys/kern_event.h": r"""
#ifndef _STUB_SYS_KERN_EVENT_H_
#define _STUB_SYS_KERN_EVENT_H_
#include <stdint.h>
#define KEV_VENDOR_APPLE    1
#define KEV_IEEE80211_CLASS 6
struct kev_d_vectors {
    uint32_t data_length;
    void *data_ptr;
};
struct kev_msg {
    uint32_t vendor_code;
    uint32_t kev_class;
    uint32_t kev_subclass;
    uint32_t event_code;
    struct kev_d_vectors dv[5];
};
int kev_post_msg(struct kev_msg *msg);
#endif
""",
    "sys/kernel.h": r"""
#ifndef _STUB_SYS_KERNEL_H_
#define _STUB_SYS_KERNEL_H_
#endif
""",
    "sys/kpi_mbuf.h": r"""
#ifndef _STUB_SYS_KPI_MBUF_H_
#define _STUB_SYS_KPI_MBUF_H_
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <libkern/libkern.h>
typedef void *mbuf_t;
#endif
""",
    "sys/proc.h": r"""
#ifndef _STUB_SYS_PROC_H_
#define _STUB_SYS_PROC_H_
void proc_selfname(char *buf, int size);
#endif
""",
    "sys/sockio.h": r"""
#ifndef _STUB_SYS_SOCKIO_H_
#define _STUB_SYS_SOCKIO_H_
#endif
""",
    "sys/systm.h": r"""
#ifndef _STUB_SYS_SYSTM_H_
#define _STUB_SYS_SYSTM_H_
#include <stddef.h>
#include <libkern/libkern.h>
int copyin(user_addr_t uaddr, void *kaddr, size_t len);
int copyout(const void *kaddr, user_addr_t uaddr, size_t len);
#endif
""",
}

HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/kern_event.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/annibale_input.h>
#include <sys/annibale_lx.h>
#include <sys/annibale_net.h>
#include <sys/annibale_sta.h>

#define SIOCSA80211 0x802869c8u
#define SIOCGA80211 0xc02869c9u

struct apple80211req {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    user_addr_t req_data __attribute__((aligned(8)));
};

#include "annibale_apple80211_defs.inc"

/* ---- Fake platform & kernel hooks ---- */
static bool fake_waffle;
static bool fake_sta_present = true;
static bool fake_awdl;
static int active_lock_depth;
static unsigned ask_scan_calls;
static struct annibale_sta_scan last_scan;
static unsigned ask_join_calls;
static struct annibale_sta_join last_join;
static unsigned set_key_calls;
static struct annibale_sta_key last_key;
static struct annibale_sta_state fake_state;
static unsigned posted_events;
static uint32_t last_event_code;
static struct annibale_sta_bss fake_heard[2];
static unsigned fake_heard_count;
static unsigned clear_heard_calls;
static unsigned awdl_wake_calls;
static struct annibale_sta_channel fake_channels[8];
static unsigned fake_channel_count;

bool annibale_platform_is_waffle(void) { return fake_waffle; }
bool annibale_sta_present(void) { return fake_sta_present; }
bool annibale_sta_powered(void) { return true; }
bool annibale_sta_is_powersave(void) { return false; }
int annibale_sta_ask_powersave(bool on) { (void)on; return 0; }
int annibale_sta_ask_power(bool on) { (void)on; return 0; }
int annibale_sta_ask_join(const struct annibale_sta_join *what) {
    ask_join_calls++;
    last_join = *what;
    return 0;
}
int annibale_sta_set_key(const struct annibale_sta_key *key) {
    set_key_calls++;
    last_key = *key;
    return 0;
}
int annibale_sta_ask_leave(void) { return 0; }
void annibale_sta_clear_heard(void) { clear_heard_calls++; fake_heard_count = 0; }
void annibale_sta_awdl_wake(void) { awdl_wake_calls++; }
unsigned annibale_sta_channels(struct annibale_sta_channel *ch, unsigned most) {
    unsigned n = fake_channel_count < most ? fake_channel_count : most;
    if (n != 0) memcpy(ch, fake_channels, n * sizeof(*ch));
    return n;
}
void annibale_sta_state(struct annibale_sta_state *state) { *state = fake_state; }
const unsigned char *lx_os_awdl_address(void) {
    static const unsigned char mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    return fake_awdl ? mac : NULL;
}
unsigned AnnibaleAWDLRole(void) { return 0; }
errno_t annibale_awdl_services(user_addr_t data, unsigned length) { (void)data; (void)length; return 0; }
errno_t annibale_awdl_presence(user_addr_t data, unsigned length) { (void)data; (void)length; return 0; }

int annibale_sta_ask_scan(const struct annibale_sta_scan *what) {
    ask_scan_calls++;
    last_scan = *what;
    return 0;
}

bool annibale_sta_heard(unsigned index, struct annibale_sta_bss *bss) {
    if (index >= fake_heard_count) {
        return false;
    }
    *bss = fake_heard[index];
    return true;
}

void *kalloc_data(size_t size, int flags) {
    void *p = (flags & Z_ZERO) ? calloc(1, size) : malloc(size);
    return p;
}

void kfree_data(void *ptr, size_t size) {
    (void)size;
    free(ptr);
}

void lck_mtx_lock(lck_mtx_t *mtx) {
    /* Strict non-reentrancy check catches any deadlock inside set_scan / event(). */
    assert(mtx->held == 0);
    mtx->held = 1;
    active_lock_depth++;
}

void lck_mtx_unlock(lck_mtx_t *mtx) {
    assert(mtx->held == 1);
    mtx->held = 0;
    assert(active_lock_depth > 0);
    active_lock_depth--;
}

int kev_post_msg(struct kev_msg *msg) {
    /* Never call kev_post_msg while holding apple80211_lock. */
    assert(active_lock_depth == 0);
    posted_events++;
    last_event_code = msg->event_code;
    return 0;
}

uint64_t mach_absolute_time(void) { return 5000000000ULL; }
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }
void clock_get_system_microtime(clock_sec_t *secs, clock_usec_t *microsecs) { *secs = 100; *microsecs = 0; }
void delay_for_interval(uint32_t interval, uint64_t scale_factor) { (void)interval; (void)scale_factor; }
void proc_selfname(char *buf, int size) { strlcpy(buf, "locationd", (size_t)size); }

size_t strlcpy(char *dst, const char *src, size_t size) {
    size_t n = strlen(src);
    if (size > 0) {
        size_t c = n < size - 1 ? n : size - 1;
        memcpy(dst, src, c);
        dst[c] = '\0';
    }
    return n;
}

int memset_s(void *s, size_t smax, int c, size_t n) {
    if (n > smax) n = smax;
    memset(s, c, n);
    return 0;
}

int copyin(user_addr_t uaddr, void *kaddr, size_t len) {
    if (uaddr == USER_ADDR_NULL) return EFAULT;
    memcpy(kaddr, (const void *)(uintptr_t)uaddr, len);
    return 0;
}

int copyout(const void *kaddr, user_addr_t uaddr, size_t len) {
    if (uaddr == USER_ADDR_NULL) return EFAULT;
    memcpy((void *)(uintptr_t)uaddr, kaddr, len);
    return 0;
}

static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }
static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, sizeof(v)); }

static void reset_counters(void) {
    ask_scan_calls = 0;
    memset(&last_scan, 0, sizeof(last_scan));
    ask_join_calls = 0;
    memset(&last_join, 0, sizeof(last_join));
    set_key_calls = 0;
    memset(&last_key, 0, sizeof(last_key));
    posted_events = 0;
    last_event_code = 0;
    assert(active_lock_depth == 0);
}

static struct apple80211req make_req(int32_t type, void *buf, uint32_t len) {
    struct apple80211req r;
    memset(&r, 0, sizeof(r));
    strlcpy(r.req_if_name, "en0", sizeof(r.req_if_name));
    r.req_type = type;
    r.req_len = len;
    r.req_data = (user_addr_t)(uintptr_t)buf;
    return r;
}

static void init_heard_cache(void) {
    memset(fake_heard, 0, sizeof(fake_heard));
    fake_heard_count = 2;

    memcpy(fake_heard[0].bssid, "\xaa\xbb\xcc\x11\x22\x01", 6);
    memcpy(fake_heard[0].ssid, "AlphaNet", 8);
    fake_heard[0].ssid_length = 8;
    fake_heard[0].frequency = 2437;
    fake_heard[0].rssi = -52;
    fake_heard[0].noise = -94;
    fake_heard[0].age_ms = 250;
    fake_heard[0].elements[0] = 1;
    fake_heard[0].elements[1] = 2;
    fake_heard[0].elements[2] = 0x82;
    fake_heard[0].elements[3] = 0x96;
    fake_heard[0].elements_length = 4;

    memcpy(fake_heard[1].bssid, "\xaa\xbb\xcc\x11\x22\x02", 6);
    memcpy(fake_heard[1].ssid, "Beta5G", 6);
    fake_heard[1].ssid_length = 6;
    fake_heard[1].frequency = 5180;
    fake_heard[1].rssi = -64;
    fake_heard[1].noise = -95;
    fake_heard[1].age_ms = 500;
}

static void test_capabilities(void) {
    uint8_t bits[21];
    struct apple80211req req;

    /* K90: bits 22 and 46 must NOT be set */
    fake_waffle = false;
    fake_awdl = false;
    memset(bits, 0xff, sizeof(bits));
    req = make_req(12, bits, sizeof(bits));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert((bits[22 / 8] & (1u << (22 % 8))) == 0);
    assert((bits[46 / 8] & (1u << (46 % 8))) == 0);
    assert((bits[2 / 8] & (1u << (2 % 8))) != 0);

    /* Waffle: bits 22 and 46 MUST be set */
    fake_waffle = true;
    memset(bits, 0, sizeof(bits));
    req = make_req(12, bits, sizeof(bits));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert((bits[22 / 8] & (1u << (22 % 8))) != 0);
    assert((bits[46 / 8] & (1u << (46 % 8))) != 0);
    assert((bits[19 / 8] & (1u << (19 % 8))) != 0);
    assert((bits[32 / 8] & 1u) == 0);

    fake_awdl = true;
    memset(bits, 0, sizeof(bits));
    req = make_req(12, bits, sizeof(bits));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert((bits[32 / 8] & 1u) != 0);
    fake_awdl = false;
}

static void test_scan_req_multiple(void) {
    uint8_t *buf = calloc(1, 0x1600);
    assert(buf != NULL);
    struct apple80211req req;

    /* K90 must refuse case 86 with EOPNOTSUPP */
    fake_waffle = false;
    reset_counters();
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EOPNOTSUPP);
    assert(ask_scan_calls == 0);

    fake_waffle = true;

    /* Short req_len < SCAN_MULT_MIN_LEN -> EINVAL */
    reset_counters();
    req = make_req(86, buf, SCAN_MULT_MIN_LEN - 1);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    /* ssid_count > 10 -> EINVAL */
    memset(buf, 0, SCAN_MULT_MAX_LEN);
    wr32(buf + SCAN_MULT_SSID_COUNT, 11);
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    /* ssid entry length > 32 -> EINVAL */
    memset(buf, 0, SCAN_MULT_MAX_LEN);
    wr32(buf + SCAN_MULT_SSID_COUNT, 1);
    wr32(buf + SCAN_MULT_SSIDS + 4, 33);
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    /* Truncated channel list (req_len == SCAN_MULT_MIN_LEN, channel_count == 2) -> EINVAL, no OOB read */
    memset(buf, 0, SCAN_MULT_MIN_LEN);
    wr32(buf + SCAN_MULT_SCAN_TYPE, 1);
    wr32(buf + SCAN_MULT_CHAN_COUNT, 2);
    req = make_req(86, buf, SCAN_MULT_MIN_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    /* channel_count > 400 -> EINVAL */
    memset(buf, 0, SCAN_MULT_MAX_LEN);
    wr32(buf + SCAN_MULT_CHAN_COUNT, 401);
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    /* Valid single named SSID + channels (2.4G + 5G + 6G skipped) + passive + dwell_ms */
    reset_counters();
    memset(buf, 0, SCAN_MULT_MAX_LEN);
    wr32(buf + 0x000, 1);
    wr32(buf + SCAN_MULT_SSID_COUNT, 1);
    wr32(buf + SCAN_MULT_SSIDS + 0, 1);
    wr32(buf + SCAN_MULT_SSIDS + 4, 7);
    memcpy(buf + SCAN_MULT_SSIDS + 8, "CorpNet", 7);
    wr32(buf + SCAN_MULT_SCAN_TYPE, 2);
    wr16(buf + SCAN_MULT_DWELL_MS, 110);
    wr32(buf + SCAN_MULT_CHAN_COUNT, 3);
    struct apple80211_channel chs[3] = {
        { 1, 6, CHANNEL_20MHZ | CHANNEL_2GHZ },
        { 1, 36, CHANNEL_20MHZ | CHANNEL_5GHZ },
        { 1, 5, CHANNEL_20MHZ | 0x2000u },
    };
    memcpy(buf + SCAN_MULT_CHANNELS, chs, sizeof(chs));
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1);
    assert(last_scan.passive == true);
    assert(last_scan.dwell_ms == 110);
    assert(last_scan.ssid_length == 7 && memcmp(last_scan.ssid, "CorpNet", 7) == 0);
    assert(last_scan.frequency_count == 2);
    assert(last_scan.frequencies[0] == 2437 && last_scan.frequencies[1] == 5180);

    /* Wildcard + named SSID -> broadcast probe (ssid_length == 0) */
    reset_counters();
    wr32(buf + SCAN_MULT_SSID_COUNT, 2);
    wr32(buf + SCAN_MULT_SSIDS + SCAN_MULT_SSID_ENTRY + 4, 0); /* wildcard */
    wr32(buf + SCAN_MULT_SCAN_TYPE, 1);
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1);
    assert(last_scan.passive == false);
    assert(last_scan.ssid_length == 0);

    /* Two distinct named SSIDs -> broadcast probe (ssid_length == 0) */
    reset_counters();
    wr32(buf + SCAN_MULT_SSIDS + SCAN_MULT_SSID_ENTRY + 4, 5);
    memcpy(buf + SCAN_MULT_SSIDS + SCAN_MULT_SSID_ENTRY + 8, "Guest", 5);
    req = make_req(86, buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1);
    assert(last_scan.ssid_length == 0);

    /* Oversized req_len > 0x14e8 safely clamped, no overflow */
    reset_counters();
    memset(buf, 0, 0x1600);
    wr32(buf + SCAN_MULT_SCAN_TYPE, 1);
    wr32(buf + SCAN_MULT_CHAN_COUNT, 0);
    req = make_req(86, buf, 0x1600);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1 && last_scan.frequency_count == 0);

    free(buf);
}

static void test_cached_scan_and_readers_reset(void) {
    uint8_t *res_buf = calloc(1, 0x8e0);
    uint8_t *mult_buf = calloc(1, SCAN_MULT_MAX_LEN);
    struct apple80211_scan_request *req10 = calloc(1, sizeof(*req10));
    assert(res_buf != NULL && mult_buf != NULL && req10 != NULL);
    struct apple80211req req;

    init_heard_cache();
    fake_waffle = true;

    /* Advance result_readers for res_buf by reading slot 0 ("AlphaNet") */
    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    const struct apple80211_scan_result *sr = (const struct apple80211_scan_result *)res_buf;
    assert(sr->ssid_length == 8 && memcmp(sr->ssid, "AlphaNet", 8) == 0);

    /* Cached scan via SCAN_REQ_MULTIPLE (86): no OTA scan, no EVENT_SCAN_DONE, resets readers */
    reset_counters();
    wr32(mult_buf + SCAN_MULT_SCAN_TYPE, SCAN_TYPE_CACHED);
    wr32(mult_buf + SCAN_MULT_CHAN_COUNT, 0);
    req = make_req(86, mult_buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 0);
    assert(posted_events == 0);

    /* Immediate GET SCAN_RESULT (11) MUST restart at slot 0 ("AlphaNet"), NOT slot 1! */
    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(sr->ssid_length == 8 && memcmp(sr->ssid, "AlphaNet", 8) == 0);

    /* Next read returns slot 1 ("Beta5G") */
    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(sr->ssid_length == 6 && memcmp(sr->ssid, "Beta5G", 6) == 0);

    /* Cached scan via SCAN_REQ (10) on waffle also resets readers without OTA scan */
    reset_counters();
    req10->version = 1;
    req10->scan_type = SCAN_TYPE_CACHED;
    req10->channel_count = 0;
    req = make_req(10, req10, sizeof(*req10));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 0 && posted_events == 0);

    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(sr->ssid_length == 8 && memcmp(sr->ssid, "AlphaNet", 8) == 0);

    /* K90: scan_type == 3 still queues OTA scan (K90 behavior untouched) */
    fake_waffle = false;
    reset_counters();
    req = make_req(10, req10, sizeof(*req10));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1);

    free(res_buf);
    free(mult_buf);
    free(req10);
}

static void test_6ghz_only_channels(void) {
    struct apple80211_scan_request *req10 = calloc(1, sizeof(*req10));
    uint8_t *mult_buf = calloc(1, SCAN_MULT_MAX_LEN);
    uint8_t *res_buf = calloc(1, 0x8e0);
    assert(req10 != NULL && mult_buf != NULL && res_buf != NULL);
    struct apple80211req req;

    init_heard_cache();

    /* K90: 6 GHz-only channel list returns EINVAL and posts no event */
    fake_waffle = false;
    reset_counters();
    req10->version = 1;
    req10->scan_type = 1;
    req10->channel_count = 2;
    req10->channels[0] = (struct apple80211_channel){ 1, 5, CHANNEL_20MHZ | 0x2000u };
    req10->channels[1] = (struct apple80211_channel){ 1, 21, CHANNEL_20MHZ | 0x2000u };
    req = make_req(10, req10, sizeof(*req10));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);
    assert(ask_scan_calls == 0 && posted_events == 0);

    /* Waffle SCAN_REQ (10): 6 GHz-only completes cleanly with EVENT_SCAN_DONE (10) & returns 0 */
    fake_waffle = true;
    /* Advance reader first to confirm reset */
    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);

    reset_counters();
    req = make_req(10, req10, sizeof(*req10));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 0);
    assert(posted_events == 1 && last_event_code == 10u);
    assert(active_lock_depth == 0);

    /* Reader must have been reset to slot 0 */
    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(((const struct apple80211_scan_result *)res_buf)->ssid_length == 8);

    /* Waffle SCAN_REQ_MULTIPLE (86): 6 GHz-only also completes cleanly with EVENT_SCAN_DONE */
    reset_counters();
    wr32(mult_buf + SCAN_MULT_SCAN_TYPE, 1);
    wr32(mult_buf + SCAN_MULT_CHAN_COUNT, 2);
    memcpy(mult_buf + SCAN_MULT_CHANNELS, req10->channels, 2 * sizeof(struct apple80211_channel));
    req = make_req(86, mult_buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 0);
    assert(posted_events == 1 && last_event_code == 10u);

    free(req10);
    free(mult_buf);
    free(res_buf);
}

static void test_background_scan(void) {
    uint8_t *bg = calloc(1, 0x2030);
    assert(bg != NULL);
    wr32(bg, 1);
    struct apple80211req req;

    /* K90 returns EOPNOTSUPP */
    fake_waffle = false;
    req = make_req(47, bg, 0x2030);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EOPNOTSUPP);

    /* Waffle validates req_len >= 4 and accepts */
    fake_waffle = true;
    req = make_req(47, bg, 3);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    req = make_req(47, NULL, 0x2030);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);

    req = make_req(47, bg, 0x2030);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);

    free(bg);
}

static void test_caller_tag_preservation(void) {
    uint8_t *res_buf = calloc(1, 0x8e0);
    uint8_t expected_tag[64];
    uint8_t zeros[64];
    assert(res_buf != NULL);
    memset(zeros, 0, sizeof(zeros));
    for (unsigned i = 0; i < sizeof(expected_tag); i++) {
        expected_tag[i] = (uint8_t)(0x40u + i);
    }

    /* Reset reader via SCANCACHE_CLEAR (90), then repopulate heard cache for next scan */
    struct apple80211req clr = make_req(90, NULL, 0);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &clr, false) == 0);
    init_heard_cache();

    /* Waffle 0x8e0 request: caller_tag at 0x88c preserved AND timestamp at 0x8d0 set */
    fake_waffle = true;
    memset(res_buf, 0, 0x8e0);
    memcpy(res_buf + 0x88c, expected_tag, 64);
    struct apple80211req req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(memcmp(res_buf + 0x88c, expected_tag, 64) == 0);
    uint64_t ts = 0;
    memcpy(&ts, res_buf + 0x8d0, sizeof(ts));
    assert(ts == 5000000000ULL - 250ULL * NSEC_PER_MSEC);

    /* Waffle 0x8cc request: caller_tag preserved cleanly */
    memset(res_buf, 0, 0x8e0);
    memcpy(res_buf + 0x88c, expected_tag, 64);
    req = make_req(11, res_buf, 0x8cc);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(memcmp(res_buf + 0x88c, expected_tag, 64) == 0);

    /* K90 0x8e0 request: caller_tag NOT copied back (zeroed, K90 behavior preserved) */
    assert(annibale_apple80211_ioctl(SIOCSA80211, &clr, false) == 0);
    init_heard_cache();
    fake_waffle = false;
    memset(res_buf, 0, 0x8e0);
    memcpy(res_buf + 0x88c, expected_tag, 64);
    req = make_req(11, res_buf, 0x8e0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(memcmp(res_buf + 0x88c, zeros, 64) == 0);

    free(res_buf);
}

static void test_channel_dedup_and_overflow(void) {
    uint8_t *mult_buf = calloc(1, SCAN_MULT_MAX_LEN);
    struct apple80211_scan_request *req10 = calloc(1, sizeof(*req10));
    assert(mult_buf != NULL && req10 != NULL);
    struct apple80211req req;

    fake_waffle = true;

    /* (a) 90 entries across 20/40/80 MHz flags collapsing to 30 unique frequencies (including upper 5 GHz) */
    reset_counters();
    memset(mult_buf, 0, SCAN_MULT_MAX_LEN);
    wr32(mult_buf + SCAN_MULT_SCAN_TYPE, 1);
    const uint32_t chans30[30] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
        36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 149, 153, 157, 161, 165,
    };
    const uint32_t widths[3] = { CHANNEL_20MHZ, 0x4u, 0x400u };
    struct apple80211_channel ch90[90];
    for (unsigned i = 0; i < 30; i++) {
        uint32_t band = chans30[i] <= 14 ? CHANNEL_2GHZ : CHANNEL_5GHZ;
        for (unsigned w = 0; w < 3; w++) {
            ch90[i * 3 + w] = (struct apple80211_channel){ 1, chans30[i], widths[w] | band };
        }
    }
    wr32(mult_buf + SCAN_MULT_CHAN_COUNT, 90);
    memcpy(mult_buf + SCAN_MULT_CHANNELS, ch90, sizeof(ch90));
    req = make_req(86, mult_buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1 && posted_events == 0);
    assert(last_scan.frequency_count == 30);
    assert(last_scan.frequencies[0] == 2412);
    assert(last_scan.frequencies[29] == 5825);

    /* (b) >64 unique supported frequencies -> frequency_count == 0 (full scan, never truncated or fast-done) */
    reset_counters();
    memset(mult_buf, 0, SCAN_MULT_MAX_LEN);
    wr32(mult_buf + SCAN_MULT_SCAN_TYPE, 1);
    struct apple80211_channel ch70[70];
    for (unsigned i = 0; i < 14; i++) {
        ch70[i] = (struct apple80211_channel){ 1, i + 1, CHANNEL_20MHZ | CHANNEL_2GHZ };
    }
    for (unsigned i = 0; i < 56; i++) {
        ch70[14 + i] = (struct apple80211_channel){ 1, 36 + i, CHANNEL_20MHZ | CHANNEL_5GHZ };
    }
    wr32(mult_buf + SCAN_MULT_CHAN_COUNT, 70);
    memcpy(mult_buf + SCAN_MULT_CHANNELS, ch70, sizeof(ch70));
    req = make_req(86, mult_buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1 && posted_events == 0);
    assert(last_scan.frequency_count == 0);

    /* Same overflow check on SCAN_REQ (10) */
    reset_counters();
    memset(req10, 0, sizeof(*req10));
    req10->version = 1;
    req10->scan_type = 1;
    req10->channel_count = 70;
    memcpy(req10->channels, ch70, sizeof(ch70));
    req = make_req(10, req10, sizeof(*req10));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1 && posted_events == 0);
    assert(last_scan.frequency_count == 0);

    /* (c) >64 6 GHz-only entries still take the EVENT_SCAN_DONE fast path */
    reset_counters();
    memset(mult_buf, 0, SCAN_MULT_MAX_LEN);
    wr32(mult_buf + SCAN_MULT_SCAN_TYPE, 1);
    struct apple80211_channel ch6g[70];
    for (unsigned i = 0; i < 70; i++) {
        ch6g[i] = (struct apple80211_channel){ 1, 1 + i, CHANNEL_20MHZ | 0x2000u };
    }
    wr32(mult_buf + SCAN_MULT_CHAN_COUNT, 70);
    memcpy(mult_buf + SCAN_MULT_CHANNELS, ch6g, sizeof(ch6g));
    req = make_req(86, mult_buf, SCAN_MULT_MAX_LEN);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 0);
    assert(posted_events == 1 && last_event_code == 10u);

    free(mult_buf);
    free(req10);
}

static void test_colocated_network_scope_id(void) {
    uint8_t buf[96];
    struct apple80211req req;

    /* K90: GET 387 (COLOCATED_NETWORK_SCOPE_ID) must return EOPNOTSUPP */
    fake_waffle = false;
    memset(buf, 0xaa, sizeof(buf));
    req = make_req(387, buf, 37);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == EOPNOTSUPP);

    /* Waffle: 37-byte configd query returns 0, req_val==0, version=1 at +0, rest zeroed, tail untouched */
    fake_waffle = true;
    memset(buf, 0xaa, sizeof(buf));
    req = make_req(387, buf, 37);
    req.req_val = 99;
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(req.req_val == 0);
    uint32_t ver = 0;
    memcpy(&ver, buf, sizeof(ver));
    assert(ver == 1u);
    for (unsigned i = 4; i < 37; i++) {
        assert(buf[i] == 0);
    }
    assert(buf[37] == 0xaa);

    /* Waffle: >64-byte query copies 64 bytes max (version=1 + 60 zero bytes), bytes >=64 untouched */
    memset(buf, 0xbb, sizeof(buf));
    req = make_req(387, buf, 96);
    req.req_val = 7;
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(req.req_val == 0);
    memcpy(&ver, buf, sizeof(ver));
    assert(ver == 1u);
    for (unsigned i = 4; i < 64; i++) {
        assert(buf[i] == 0);
    }
    assert(buf[64] == 0xbb);

    /* Waffle: NULL req_data succeeds with req_val==0 */
    req = make_req(387, NULL, 0);
    req.req_val = 5;
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(req.req_val == 0);
}

static void test_sae_k90_gating(void) {
    struct apple80211_assoc asked;
    struct annibale_sta_join what;
    struct annibale_sta_state st;

    memset(&asked, 0, sizeof(asked));
    memset(&what, 0, sizeof(what));
    memset(&st, 0, sizeof(st));
    asked.auth_upper = AUTH_UPPER_SAE;
    what.security = ANNIBALE_STA_WPA2_PSK;
    what.passphrase_length = 12;
    st.sae = true;

    /* K90: join_apply_sae MUST NOT upgrade to SAE; auth_type_upper MUST stay 8 (WPA2-PSK) */
    fake_waffle = false;
    join_apply_sae(&asked, &what);
    assert(what.security == ANNIBALE_STA_WPA2_PSK);
    assert(auth_type_upper(&st) == 8u);

    /* Waffle: join_apply_sae upgrades to WPA3-SAE; auth_type_upper reports AUTH_UPPER_SAE */
    fake_waffle = true;
    join_apply_sae(&asked, &what);
    assert(what.security == ANNIBALE_STA_WPA3_SAE);
    assert(auth_type_upper(&st) == AUTH_UPPER_SAE);
}

static void test_8021x_ioctls_and_k90_gating(void) {
    struct apple80211_assoc_26 *a26 = calloc(1, sizeof(*a26));
    struct apple80211_key k;
    struct apple80211_rsn_ie_data rsn_out;
    uint8_t ie_buf[128];
    struct apple80211req req;
    assert(a26 != NULL);

    /* Ensure struct annibale_sta_join size stays unchanged for wifi.standing binary compatibility. */
    _Static_assert(sizeof(struct annibale_sta_join) == 144, "annibale_sta_join ABI size");

    /* 1. SET ASSOCIATE (20) 908B iOS 26 layout: 802.1X enterprise + full 32-bit auth_upper preservation */
    a26->version = 1;
    a26->ssid_length = 7;
    memcpy(a26->ssid, "eduroam", 7);
    a26->key_length = 0;

    /* K90 refuses 802.1X enterprise with ENOTSUP */
    fake_waffle = false;
    reset_counters();
    a26->auth_upper = 0x4u;
    req = make_req(20, a26, sizeof(*a26));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == ENOTSUP);
    assert(ask_join_calls == 0);

    /* K90 open network (auth_upper == 0) still succeeds as ANNIBALE_STA_OPEN */
    reset_counters();
    a26->auth_upper = 0u;
    req = make_req(20, a26, sizeof(*a26));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_join_calls == 1 && last_join.security == ANNIBALE_STA_OPEN);

    /* Waffle: WPA2-Enterprise (0x4), Enterprise-SHA256 (0x80), and 32-bit upper bit (0x20000) -> ANNIBALE_STA_8021X */
    fake_waffle = true;
    const uint32_t eap_auths[] = { 0x4u, 0x80u, 0x4000u, 0x20000u };
    for (unsigned i = 0; i < sizeof(eap_auths) / sizeof(eap_auths[0]); i++) {
        reset_counters();
        a26->auth_upper = eap_auths[i];
        req = make_req(20, a26, sizeof(*a26));
        assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
        assert(ask_join_calls == 1 && last_join.security == ANNIBALE_STA_8021X);
    }

    /* Waffle: auth_upper == 0 stays ANNIBALE_STA_OPEN */
    reset_counters();
    a26->auth_upper = 0u;
    req = make_req(20, a26, sizeof(*a26));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_join_calls == 1 && last_join.security == ANNIBALE_STA_OPEN);

    /* 2. GET AUTH_TYPE (2): waffle returns 4 (AKM 1) or 0x80 (AKM 5); K90 returns 8 */
    memset(&fake_state, 0, sizeof(fake_state));
    fake_state.phase = ANNIBALE_STA_JOINED;
    fake_state.eap = true;
    fake_state.akm = 1;
    struct { uint32_t version, lower, upper, extended; } auth_ans;

    fake_waffle = true;
    memset(&auth_ans, 0, sizeof(auth_ans));
    req = make_req(2, &auth_ans, sizeof(auth_ans));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(auth_ans.upper == 4u);

    fake_state.akm = 5;
    memset(&auth_ans, 0, sizeof(auth_ans));
    req = make_req(2, &auth_ans, sizeof(auth_ans));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(auth_ans.upper == 0x80u);

    fake_waffle = false;
    memset(&auth_ans, 0, sizeof(auth_ans));
    req = make_req(2, &auth_ans, sizeof(auth_ans));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(auth_ans.upper == 8u);

    /* 3. SET CIPHER_KEY (3): waffle forwards parsed key to annibale_sta_set_key; K90 keeps stub */
    memset(&k, 0, sizeof(k));
    k.version = 1;
    k.key_cipher_type = CIPHER_PMK;
    k.key_flags = 0x1u;
    k.key_index = 0;
    k.key_len = 32;
    for (unsigned i = 0; i < 32; i++) k.key[i] = (uint8_t)(0x20u + i);

    fake_waffle = false;
    reset_counters();
    req = make_req(3, &k, sizeof(k));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(set_key_calls == 0);

    fake_waffle = true;
    reset_counters();
    req = make_req(3, &k, sizeof(k));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(set_key_calls == 1 && last_key.cipher == CIPHER_PMK && last_key.length == 32u);
    assert(memcmp(last_key.key, k.key, 32) == 0);

    /* Truncated key buffer (declares 32B key in 20B req_len) -> EINVAL */
    reset_counters();
    req = make_req(3, &k, 20);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == EINVAL);
    assert(set_key_calls == 0);

    /* Key clear (cipher=0, len=0) with 16B header succeeds */
    reset_counters();
    memset(&k, 0, sizeof(k));
    req = make_req(3, &k, 16);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(set_key_calls == 1 && last_key.cipher == 0 && last_key.length == 0);

    /* 4. GET RSN_IE (46) & GET AP_IE_LIST (48): waffle-gated when joined */
    const uint8_t sample_rsn[] = {
        48, 20, 1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 4,
        1, 0, 0x00, 0x0f, 0xac, 1, 0x00, 0x00
    };
    const uint8_t sample_ap_ies[] = { 0, 4, 'T', 'E', 'S', 'T', 1, 2, 0x82, 0x84 };
    memcpy(fake_state.rsn, sample_rsn, sizeof(sample_rsn));
    fake_state.rsn_length = sizeof(sample_rsn);
    memcpy(fake_state.bss.elements, sample_ap_ies, sizeof(sample_ap_ies));
    fake_state.bss.elements_length = sizeof(sample_ap_ies);

    /* K90 returns EOPNOTSUPP for both GET 46 and GET 48 */
    fake_waffle = false;
    req = make_req(46, &rsn_out, sizeof(rsn_out));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == EOPNOTSUPP);
    req = make_req(48, ie_buf, sizeof(ie_buf));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == EOPNOTSUPP);

    /* Waffle when joined: GET 46 returns apple80211_rsn_ie_data; GET 48 returns AP IEs + size probe */
    fake_waffle = true;
    memset(&rsn_out, 0, sizeof(rsn_out));
    req = make_req(46, &rsn_out, sizeof(rsn_out));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(rsn_out.version == 1u && rsn_out.len == sizeof(sample_rsn));
    assert(memcmp(rsn_out.ie, sample_rsn, sizeof(sample_rsn)) == 0);

    req = make_req(48, NULL, 0);
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(req.req_len == sizeof(sample_ap_ies));

    memset(ie_buf, 0, sizeof(ie_buf));
    req = make_req(48, ie_buf, sizeof(ie_buf));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(req.req_len == sizeof(sample_ap_ies));
    assert(memcmp(ie_buf, sample_ap_ies, sizeof(sample_ap_ies)) == 0);

    /* Waffle when not joined -> ENXIO */
    fake_state.phase = ANNIBALE_STA_IDLE;
    req = make_req(46, &rsn_out, sizeof(rsn_out));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == ENXIO);
    req = make_req(48, ie_buf, sizeof(ie_buf));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == ENXIO);

    memset(&fake_state, 0, sizeof(fake_state));
    free(a26);
}

static void test_phase5b_hardening(void) {
    /* 1. TKIP capability bit 1 advertised on both waffle and K90 */
    for (int w = 0; w <= 1; w++) {
        uint8_t caps[21] = { 0 };
        fake_waffle = (w != 0);
        struct apple80211req req = make_req(12, caps, sizeof(caps));
        assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
        assert((caps[1 / 8] & (1u << (1 % 8))) != 0);
    }

    /* 2. 6 GHz channels (>= 5925 MHz) filtered out of 27/254 and 207 */
    fake_waffle = true;
    fake_channel_count = 4;
    fake_channels[0] = (struct annibale_sta_channel){ .frequency = 2412, .flags = 0 };
    fake_channels[1] = (struct annibale_sta_channel){ .frequency = 5180, .flags = 0 };
    fake_channels[2] = (struct annibale_sta_channel){ .frequency = 5955, .flags = 0 };
    fake_channels[3] = (struct annibale_sta_channel){ .frequency = 6115, .flags = 0 };
    struct apple80211_channels *ch_out = calloc(1, sizeof(*ch_out));
    assert(ch_out != NULL);
    struct apple80211req req = make_req(254, ch_out, sizeof(*ch_out));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(ch_out->count == 2u && ch_out->channels[0].channel == 1u && ch_out->channels[1].channel == 36u);
    free(ch_out);

    struct apple80211_channels_info *ci_out = calloc(1, sizeof(*ci_out));
    assert(ci_out != NULL);
    req = make_req(207, ci_out, sizeof(*ci_out));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, false) == 0);
    assert(ci_out->count == 2u && ci_out->number[0] == 1u && ci_out->number[1] == 36u);
    free(ci_out);
    fake_channel_count = 0;

    /* 3. SCANCACHE_CLEAR (90) clears sta heard list and resets cursors */
    fake_heard_count = 2;
    clear_heard_calls = 0;
    req = make_req(90, NULL, 0);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(clear_heard_calls == 1 && fake_heard_count == 0);

    /* 4. Single-entry SCAN_SSID_LIST in SCAN_REQ (10) extracts hidden SSID */
    struct apple80211_scan_request *sr = calloc(1, sizeof(*sr));
    assert(sr != NULL);
    sr->version = 1;
    sr->scan_type = 1;
    sr->name_count = 1;
    uint32_t nlen = 6;
    memcpy(sr->names[0] + 4, &nlen, sizeof(nlen));
    memcpy(sr->names[0] + 8, "Hidden", 6);
    ask_scan_calls = 0;
    memset(&last_scan, 0, sizeof(last_scan));
    req = make_req(10, sr, sizeof(*sr));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, false) == 0);
    assert(ask_scan_calls == 1 && last_scan.ssid_length == 6 && memcmp(last_scan.ssid, "Hidden", 6) == 0);
    free(sr);

    /* 5. AWDL_PEER_TRAFFIC_REGISTRATION (164) on awdl0: bounds, wake, round-trip get */
    assert(strcmp(type_name(164), "AWDL_PEER_TRAFFIC_REGISTRATION") == 0);
    uint8_t pt[184] = { 0 };
    uint32_t ver = 1, uid_len = 7, active = 1;
    memcpy(pt + 0x00, &ver, 4);
    memcpy(pt + 0x0c, &uid_len, 4);
    memcpy(pt + 0x10, "airdrop", 7);
    memcpy(pt + 0xa8, &active, 4);

    /* Too short -> EINVAL */
    req = make_req(164, pt, 100);
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, true) == EINVAL);

    /* Valid active=1 -> 0 and wakes AWDL */
    awdl_wake_calls = 0;
    req = make_req(164, pt, sizeof(pt));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, true) == 0);
    assert(awdl_wake_calls == 1);

    /* GET 164 round-trips cached blob */
    uint8_t pt_out[184] = { 0 };
    req = make_req(164, pt_out, sizeof(pt_out));
    assert(annibale_apple80211_ioctl(SIOCGA80211, &req, true) == 0);
    assert(memcmp(pt, pt_out, sizeof(pt)) == 0);

    /* Invalid uid_len > 128 -> EINVAL */
    uid_len = 129;
    memcpy(pt + 0x0c, &uid_len, 4);
    req = make_req(164, pt, sizeof(pt));
    assert(annibale_apple80211_ioctl(SIOCSA80211, &req, true) == EINVAL);
}

int main(void) {
    assert(strcmp(type_name(86), "SCAN_REQ_MULTIPLE") == 0);
    assert(strcmp(type_name(47), "BACKGROUND_SCAN") == 0);
    assert(strcmp(type_name(387), "COLOCATED_NETWORK_SCOPE_ID") == 0);
    test_capabilities();
    test_scan_req_multiple();
    test_cached_scan_and_readers_reset();
    test_6ghz_only_channels();
    test_channel_dedup_and_overflow();
    test_background_scan();
    test_caller_tag_preservation();
    test_colocated_network_scope_id();
    test_sae_k90_gating();
    test_8021x_ioctls_and_k90_gating();
    test_phase5b_hardening();
    printf("All Annibale Apple80211 waffle/K90 scan, 802.1X & Phase 5B IOCTL tests passed.\n");
    return 0;
}
"""


def main() -> None:
    lines = len(APPLE80211_C.read_text().splitlines())
    assert lines < 1200, f"annibale_apple80211.c has {lines} lines (must be < 1200)"

    with tempfile.TemporaryDirectory(prefix="annibale-apple80211-scan-") as tmpdir:
        tmp = Path(tmpdir)
        inc = tmp / "stub_inc"
        for rel, body in STUB_HEADERS.items():
            target = inc / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(body)

        harness = tmp / "harness.c"
        harness.write_text(HARNESS_C)
        binary = tmp / "test_scan"

        cflags = [
            "-std=gnu11",
            "-DKERNEL",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wmissing-prototypes",
            "-fsanitize=address,undefined",
            f"-I{inc}",
            f"-I{BSD_DIR}",
            f"-I{BSD_DIR / 'dev/annibale'}",
        ]
        subprocess.run(
            ["cc", *cflags, str(APPLE80211_C), str(harness), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)

    print(f"Annibale Apple80211 scan IOCTLs ({lines} lines < 1200): PASS")


if __name__ == "__main__":
    main()
