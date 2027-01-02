#!/usr/bin/env python3
"""Exercise the GSI WAN receive transport: buffer posting, event-ring poll and parser hand-off."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define IPA_GSI_HOST_TEST 1
typedef uintptr_t vm_offset_t;
#define IPA_GSI_RING_MEM_SIZE        0x00020000u
#define IPA_WAFFLE_GSI_RING_MEM_SIZE 0x00080000u
#include "annibale_ipa_gsi.inc"
#include "annibale_ipa_rx_poll.inc"
/*__LOWDMA_PICK__*/

static uint32_t regs[0x30000 / 4];
static uint32_t wr_off[128]; static uint32_t wr_val[128]; static unsigned wr_n;
uint32_t ipa_gsi_host_rd(uint32_t off) { assert(off % 4 == 0 && off < sizeof(regs)); return regs[off / 4]; }
void ipa_gsi_host_wr(uint32_t off, uint32_t v)
{
    assert(off % 4 == 0 && off < sizeof(regs));
    assert(wr_n < 128); wr_off[wr_n] = off; wr_val[wr_n] = v; wr_n++;
    regs[off / 4] = v;
    if (off == GSI_REG_CH_CMD && (v >> 24) == GSI_CMD_ALLOCATE)
        regs[GSI_REG_CH_CNTXT_0(v & 0xff) / 4] |= GSI_STATE_ALLOCATED << GSI_CHSTATE_SHIFT;
    if (off == GSI_REG_EV_CH_CMD && (v >> 24) == GSI_CMD_ALLOCATE)
        regs[GSI_REG_EV_CNTXT_0(v & 0xff) / 4] |= GSI_STATE_ALLOCATED << GSI_CHSTATE_SHIFT;
    if (off == GSI_REG_CH_CMD && (v >> 24) == GSI_CMD_START) {
        uint32_t *r = &regs[GSI_REG_CH_CNTXT_0(v & 0xff) / 4];
        *r = (*r & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) |
            (GSI_STATE_STARTED << GSI_CHSTATE_SHIFT);
    }
}
static int find_wr(uint32_t off)
{ for (unsigned i = 0; i < wr_n; i++) if (wr_off[i] == off) return (int)i; return -1; }

#define EVT_PA 0x10000000ULL
#define XFER_PA 0x20000000ULL
#define POOL_PA 0x30000000ULL
#define EVT_LEN 0x1000u
#define XFER_LEN 0x4000u
#define BUF_CAP 2080u
#define BUF_STRIDE 0x840u
#define BUF_COUNT 8u
static uint8_t evt_mem[EVT_LEN];
static uint8_t xfer_mem[XFER_LEN];
static uint8_t pool_mem[BUF_COUNT * BUF_STRIDE];
static uint16_t slot_buf[XFER_LEN / IPA_RX_ELEM];
static bool buf_busy[BUF_COUNT];
static struct ipa_rx_ring ring;

static unsigned fed; static size_t fed_len; static uint8_t fed_buf[BUF_CAP];
static int feed(const uint8_t *d, size_t n)
{ fed++; fed_len = n; assert(n <= BUF_CAP); memcpy(fed_buf, d, n); return 0; }

static void reset_ring(void)
{
    memset(evt_mem, 0, sizeof(evt_mem));
    memset(xfer_mem, 0, sizeof(xfer_mem));
    memset(pool_mem, 0, sizeof(pool_mem));
    ring = (struct ipa_rx_ring){
        .evt_va = evt_mem, .evt_pa = EVT_PA, .evt_len = EVT_LEN, .evt_id = 0,
        .xfer_va = xfer_mem, .xfer_pa = XFER_PA, .xfer_len = XFER_LEN, .ch_id = IPA_GSI_WAN_RX_CH,
        .pool_va = pool_mem, .pool_pa = POOL_PA, .buf_stride = BUF_STRIDE, .buf_cap = BUF_CAP,
        .buf_count = BUF_COUNT, .slot_buf = slot_buf, .buf_busy = buf_busy,
    };
    assert(ipa_rx_ring_reset(&ring) == 0);
    fed = 0; fed_len = 0; wr_n = 0;
}

/* Write a 16-byte GPI completion event at an event-ring offset. */
static void put_evt(uint32_t off, uint64_t xfer_ptr, uint16_t len, uint8_t code,
    uint8_t type, uint8_t chid)
{
    uint8_t *e = evt_mem + off;
    memcpy(e + 0, &xfer_ptr, 8);
    memcpy(e + 8, &len, 2);
    e[11] = code; e[14] = type; e[15] = chid;
}
static void set_boundary(uint64_t rp)
{
    regs[GSI_REG_EV_CNTXT_4(0) / 4] = (uint32_t)rp;
    regs[GSI_REG_EV_CNTXT_5(0) / 4] = (uint32_t)(rp >> 32);
}

static void test_gsi_setup(void)
{
    /* Bring the rings up through the EE0 register transport; global <0x14000 stays untouched. */
    memset(regs, 0, sizeof(regs));
    assert(annibale_gsi_evt_ring_alloc(0, EVT_PA, EVT_LEN) == 0);
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_TX_CH, true, 0, XFER_PA + 0x10000, XFER_LEN) == 0);
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_RX_CH, false, 0, XFER_PA, XFER_LEN) == 0);
    assert(annibale_gsi_channel_start(IPA_GSI_WAN_RX_CH, XFER_PA) == 0);
}

static void test_reset_invalid(void)
{
    struct ipa_rx_ring bad = ring;
    bad.evt_va = NULL;
    assert(ipa_rx_ring_reset(&bad) == EINVAL);
    bad = ring; bad.buf_stride = BUF_CAP - 1;
    assert(ipa_rx_ring_reset(&bad) == EINVAL);
    bad = ring; bad.xfer_len = 0x4001;
    assert(ipa_rx_ring_reset(&bad) == EINVAL);
}

static void test_post_initial(void)
{
    reset_ring();
    assert(ipa_rx_post_initial(&ring) == BUF_COUNT);
    assert(ring.posted == BUF_COUNT);
    assert(ring.xfer_wp == XFER_PA + BUF_COUNT * IPA_RX_ELEM);
    for (unsigned i = 0; i < BUF_COUNT; i++) {
        uint8_t *tre = xfer_mem + i * IPA_RX_ELEM;
        uint64_t ptr; uint16_t cap, flags;
        memcpy(&ptr, tre + 0, 8); memcpy(&cap, tre + 8, 2); memcpy(&flags, tre + 12, 2);
        assert(ptr == POOL_PA + (uint64_t)i * BUF_STRIDE);
        assert(cap == BUF_CAP && flags == IPA_GSI_TRE_FLAGS_RX);
        assert(tre[14] == IPA_GSI_RE_XFER && tre[15] == 0);
        assert(slot_buf[i] == i && buf_busy[i]);
    }
    /* Channel doorbell rung once with the new write pointer, MSB before LSB. */
    int msb = find_wr(GSI_REG_CH_DOORBELL_1(IPA_GSI_WAN_RX_CH));
    int lsb = find_wr(GSI_REG_CH_DOORBELL_0(IPA_GSI_WAN_RX_CH));
    assert(msb >= 0 && lsb >= 0 && msb < lsb);
    assert(wr_val[lsb] == (uint32_t)ring.xfer_wp);
    /* A busy buffer and a full pool both refuse another post. */
    assert(ipa_rx_post(&ring, 0) == EBUSY);
    assert(ipa_rx_post(&ring, BUF_COUNT) == EBUSY);
}

static void test_poll_empty(void)
{
    reset_ring();
    ipa_rx_post_initial(&ring);
    wr_n = 0;
    set_boundary(EVT_PA);                 /* hardware has produced nothing */
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 0);
    assert(fed == 0 && wr_n == 0);
    /* An out-of-range or misaligned boundary is rejected without consuming. */
    set_boundary(EVT_PA + EVT_LEN);
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 0);
    set_boundary(EVT_PA + 3);
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 0);
}

static void test_poll_one(void)
{
    reset_ring();
    ipa_rx_post_initial(&ring);
    /* Hardware DMA'd a 64-byte status+QMAP frame into buffer 0 and completed TRE slot 0. */
    for (unsigned i = 0; i < 64; i++) pool_mem[i] = (uint8_t)(0xa0 + i);
    put_evt(0, XFER_PA, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH);
    set_boundary(EVT_PA + IPA_RX_ELEM);
    wr_n = 0;
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 1);
    assert(fed == 1 && fed_len == 64 && !memcmp(fed_buf, pool_mem, 64));
    assert(ring.evt_rp == EVT_PA + IPA_RX_ELEM);
    assert(ring.posted == BUF_COUNT);     /* buffer 0 re-posted */
    assert(buf_busy[0]);
    assert(ring.xfer_wp == XFER_PA + (BUF_COUNT + 1) * IPA_RX_ELEM);
    assert(slot_buf[BUF_COUNT] == 0);
    /* Both the event recycle and the replenish doorbell are rung. */
    assert(find_wr(GSI_REG_EV_DOORBELL_0(0)) >= 0);
    assert(find_wr(GSI_REG_CH_DOORBELL_0(IPA_GSI_WAN_RX_CH)) >= 0);
    /* A second poll with no new production delivers nothing. */
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 0 && fed == 1);
    put_evt(16, XFER_PA, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH);
    put_evt(32, XFER_PA + (BUF_COUNT + 1) * IPA_RX_ELEM, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH);
    set_boundary(EVT_PA + 3 * IPA_RX_ELEM);
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 0 && fed == 1);
    assert(ring.posted == BUF_COUNT && slot_buf[BUF_COUNT] == 0);
}

static void test_poll_multi_and_wrap(void)
{
    reset_ring();
    ipa_rx_post_initial(&ring);
    for (unsigned i = 0; i < 3; i++) {
        memset(pool_mem + (size_t)i * BUF_STRIDE, (int)(0x10 + i), 48);
        put_evt(i * IPA_RX_ELEM, XFER_PA + i * IPA_RX_ELEM, 48, IPA_GSI_EVT_EOB,
            0x2, IPA_GSI_WAN_RX_CH);
    }
    set_boundary(EVT_PA + 3 * IPA_RX_ELEM);
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 3);
    assert(fed == 3 && fed_len == 48);
    assert(ring.evt_rp == EVT_PA + 3 * IPA_RX_ELEM);
    assert(ring.posted == BUF_COUNT);
    /* Event-ring read/recycle pointers wrap at the ring end. */
    ring.evt_rp = EVT_PA + EVT_LEN - IPA_RX_ELEM;
    ring.evt_wp = EVT_PA + EVT_LEN - IPA_RX_ELEM;
    put_evt(EVT_LEN - IPA_RX_ELEM, XFER_PA + BUF_COUNT * IPA_RX_ELEM, 32, IPA_GSI_EVT_SUCCESS, 0x2, IPA_GSI_WAN_RX_CH);
    set_boundary(EVT_PA);                 /* boundary wrapped past the end to the base */
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 1);
    assert(ring.evt_rp == EVT_PA && ring.evt_wp == EVT_PA);
}

static void test_poll_rejects(void)
{
    reset_ring();
    ipa_rx_post_initial(&ring);
    buf_busy[1] = false;                  /* slot 1 no longer owns a buffer */
    struct { uint64_t ptr; uint16_t len; uint8_t code, type, chid; } cases[] = {
        { XFER_PA, 64, IPA_GSI_EVT_EOT, IPA_GSI_COMPL_TYPE_GCI, IPA_GSI_WAN_RX_CH }, /* GCI */
        { XFER_PA, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_TX_CH },                    /* other ch */
        { XFER_PA, 64, 0x3, 0x2, IPA_GSI_WAN_RX_CH },                                /* overflow */
        { XFER_PA + XFER_LEN, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH },         /* ptr OOB */
        { XFER_PA + 3, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH },                /* misaligned */
        { XFER_PA, 0, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH },                     /* zero len */
        { XFER_PA, BUF_CAP + 1, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH },           /* over cap */
        { XFER_PA + IPA_RX_ELEM, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH },      /* stale slot */
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        put_evt(i * IPA_RX_ELEM, cases[i].ptr, cases[i].len, cases[i].code,
            cases[i].type, cases[i].chid);
    set_boundary(EVT_PA + (sizeof(cases) / sizeof(cases[0])) * IPA_RX_ELEM);
    assert(ipa_gsi_evt_poll(&ring, feed, NULL) == 0);
    assert(fed == 0);
    /* Every element is still recycled even though none carried a usable WAN buffer. */
    assert(ring.evt_rp == EVT_PA + (sizeof(cases) / sizeof(cases[0])) * IPA_RX_ELEM);
    assert(find_wr(GSI_REG_EV_DOORBELL_0(0)) >= 0);
}

static unsigned tx_drained; static uint64_t last_tx_ptr;
static void drain_tx_cb(void *ctx, uint64_t ptr)
{ (void)ctx; tx_drained++; last_tx_ptr = ptr; }

static void test_drain_no_rx_replenish(void)
{
    reset_ring();
    assert(ipa_rx_post_initial(&ring) == BUF_COUNT);
    uint64_t wp_before = ring.xfer_wp;
    tx_drained = 0; last_tx_ptr = 0;

    /* 1 TX completion on WAN_TX_CH + 2 RX completions on WAN_RX_CH arrive during stop drain. */
    put_evt(0, 0x90000000ULL, 64, IPA_GSI_EVT_EOB, 0x2, IPA_GSI_WAN_TX_CH);
    put_evt(16, XFER_PA, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH);
    put_evt(32, XFER_PA + IPA_RX_ELEM, 64, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH);
    set_boundary(EVT_PA + 3 * IPA_RX_ELEM);
    wr_n = 0;

    const struct ipa_evt_dispatch disp = { IPA_GSI_WAN_TX_CH, drain_tx_cb, NULL };
    assert(ipa_gsi_evt_drain(&ring, &disp) == 3);
    assert(tx_drained == 1 && last_tx_ptr == 0x90000000ULL);
    assert(fed == 0);                     /* RX frames discarded during stop, never fed upstream */
    assert(ring.posted == BUF_COUNT - 2); /* completed RX buffers retired, never reposted */
    assert(!buf_busy[0] && !buf_busy[1]);
    assert(slot_buf[0] == UINT16_MAX && slot_buf[1] == UINT16_MAX);
    assert(ring.xfer_wp == wp_before);    /* RX transfer ring write pointer untouched */
    assert(find_wr(GSI_REG_CH_DOORBELL_0(IPA_GSI_WAN_RX_CH)) == -1);
    assert(find_wr(GSI_REG_CH_DOORBELL_1(IPA_GSI_WAN_RX_CH)) == -1);
    assert(find_wr(GSI_REG_EV_DOORBELL_0(0)) >= 0); /* event ring elements recycled */
}

static void test_dma_helpers(void)
{
    ipa_rx_dma_rmb();
    ipa_rx_invalidate((uintptr_t)pool_mem, 64);
}

static void test_lowdma_pick_512k(void)
{
    uint64_t pa = 0;

    /* Canonical OnePlus 12 (waffle) lowdma=0xbd1d1000, lowdma_mb=128 -> 512 KiB at 0xc5100000. */
    assert(ipa_gsi_lowdma_pick_sz(0xbd1d1000ULL, 128ULL, IPA_WAFFLE_GSI_RING_MEM_SIZE, &pa));
    assert(pa == 0xc5100000ULL);
    assert(ipa_gsi_ring_valid(pa, XFER_LEN));

    /* Non-canonical lowdma=0xbd100000 (aud_alt=0xc5000000..0xc5010000, tz_hdr_base=0xc50d0000):
     * 512 KiB alignment would hit aud_alt, so fallback to 128 KiB alignment must succeed without overlap. */
    pa = 0;
    assert(ipa_gsi_lowdma_pick_sz(0xbd100000ULL, 128ULL, IPA_WAFFLE_GSI_RING_MEM_SIZE, &pa));
    uint64_t aud_alt = 0xbd100000ULL + (127ULL << 20);
    uint64_t tz_hdr_base = 0xbd100000ULL + (128ULL << 20) - 0x30000ULL;
    assert(pa >= aud_alt + 0x10000ULL && pa + IPA_WAFFLE_GSI_RING_MEM_SIZE <= tz_hdr_base);
    assert((pa & (IPA_GSI_RING_MEM_SIZE - 1ULL)) == 0);
    /* Default K90 128 KiB pick remains unchanged. */
    pa = 0;
    assert(ipa_gsi_lowdma_pick(0xc7722000ULL, 128ULL, &pa) && pa == 0xcf6c0000ULL);
    assert(ipa_gsi_ring_valid(pa, XFER_LEN));

    /* Dedicated 768 KiB waffle RX DMA pool at 0xc5000000..0xc50c0000 (strictly below AudioReach 0xc50d1000). */
    pa = 0;
    assert(ipa_gsi_lowdma_pick_rx_pool(0xbd1d1000ULL, 128ULL, 0x000c0000u, &pa));
    assert(pa == 0xc5000000ULL);
    assert(pa + 0x000c0000ULL <= 0xbd1d1000ULL + (127ULL << 20));
    /* Reject if pool would collide with AudioReach (e.g. low=0xbd02c000 -> gap only 176 KiB). */
    assert(!ipa_gsi_lowdma_pick_rx_pool(0xbd02c000ULL, 128ULL, 0x000c0000u, &pa));
    /* Reject K90 audio overlap at 0xcf66f000..0xcf67f000 (low=0xc77d0000 -> arena_top=0xcf600000, aud_alt=0xcf6d0000). */
    assert(!ipa_gsi_lowdma_pick_rx_pool(0xc77d0000ULL, 128ULL, 0x000c0000u, &pa));
}

int main(void)
{
    test_gsi_setup();
    reset_ring();
    test_reset_invalid();
    test_post_initial();
    test_poll_empty();
    test_poll_one();
    test_poll_multi_and_wrap();
    test_poll_rejects();
    test_drain_no_rx_replenish();
    test_dma_helpers();
    test_lowdma_pick_512k();
    printf("PASS: GSI WAN receive buffer posting, event-ring poll, teardown drain without RX replenish, lowdma 512K pick and parser hand-off\n");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    smem = (source_dir / "annibale_ipa_smem_cmd.inc").read_text()
    pick = smem[smem.index("#ifndef IPA_TZ_HDR_SLOTS"):smem.index("static inline void\nipa_gsi_cache_flush_inv")]
    source.write_text(HARNESS.replace("/*__LOWDMA_PICK__*/", pick))
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

KERNEL_HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IPA_GSI_HOST_TEST 1
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define __builtin_arm_dsb(x) __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define bzero(p, n) memset((p), 0, (n))

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef uint32_t ppnum_t;
typedef int errno_t;
typedef uint32_t u_int32_t;
typedef uint32_t protocol_family_t;
typedef void *ifnet_t;
typedef void *event_t;
typedef uint64_t user_addr_t;
typedef struct stub_mbuf *mbuf_t;
typedef const char *lck_grp_t;
typedef struct { const char *name; int held; const lck_grp_t *grp; } lck_mtx_t;

#define LCK_GRP_DECLARE(var, nm) lck_grp_t var = (nm)
#define LCK_MTX_DECLARE(var, grp) lck_mtx_t var = { #var, 0, (grp) }

struct stub_mbuf {
    struct stub_mbuf *nextpkt;
    ifnet_t rcvif;
    size_t len;
    uint8_t data[2048];
};

struct ifnet_stat_increment_param {
    uint32_t packets_in;
    uint32_t bytes_in;
};

struct ifnet_init_eparams {
    uint32_t ver, len, flags;
    const char *name;
    uint32_t unit, family, subfamily, type;
    void (*start)(ifnet_t);
    errno_t (*demux)(ifnet_t, mbuf_t, char *, protocol_family_t *);
    errno_t (*add_proto)(ifnet_t, protocol_family_t, const void *, u_int32_t);
    errno_t (*del_proto)(ifnet_t, protocol_family_t);
    errno_t (*framer_extended)(ifnet_t, mbuf_t *, const void *, void *, uint32_t, u_int32_t *, u_int32_t *);
    errno_t (*ioctl)(ifnet_t, unsigned long, void *);
    uint32_t output_sched_model, sndq_maxlen;
    const char *uniqueid;
    uint32_t uniqueid_len;
};

struct sysctl_oid { int dummy; };
struct sysctl_req { int dummy; };
struct annibale_qrtr_port { int dummy; };

struct annibale_qrtr_ops {
    struct annibale_qrtr_port *(*open)(void (*rx)(void *, uint32_t, uint32_t, const void *, size_t),
        void (*srv)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), void *ctx);
    int (*lookup)(struct annibale_qrtr_port *, uint32_t, uint32_t, uint32_t);
    int (*send)(struct annibale_qrtr_port *, uint32_t, uint32_t, const void *, size_t);
    void (*close)(struct annibale_qrtr_port *);
};

#define SYSCTL_DECL(x) extern int stub_sysctl_decl_##x
#define SYSCTL_PROC(a, b, c, d, e, f, g, h, i) static int (*stub_sysctl_##c)(struct sysctl_oid *, void *, int, struct sysctl_req *) __unused = (g)
#define SYSCTL_OUT(req, p, l) ((void)(req), (void)(p), (void)(l), 0)
#define OID_AUTO 0
#define CTLTYPE_INT 0
#define CTLTYPE_STRING 0
#define CTLFLAG_RW 0
#define CTLFLAG_RD 0
#define CTLFLAG_LOCKED 0
#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_SEC  1000000000ULL
#define MBUF_DONTWAIT 0
#define DLT_RAW 12
#define VM_WIMG_IO 0
#define VM_WIMG_WCOMB 0
#define VM_WIMG_DEFAULT 0
#define KMA_KOBJECT 0
#define KMA_ZERO 0
#define KMA_DATA 0
#define VM_KERN_MEMORY_IOKIT 0
#define KERN_SUCCESS 0
#define PAGE_SIZE 4096u
#define PAGE_SHIFT 12u
#define PAGE_MASK 0xfffu
#define PF_INET 2
#define PF_INET6 30
#define IFNET_FAMILY_CELLULAR 0
#define IFNET_SUBFAMILY_ANY 0
#define IFNET_INIT_CURRENT_VERSION 1
#define IFNET_SCHED_MODEL_NORMAL 0
#define IFT_CELLULAR 0xff
#define IFF_POINTOPOINT 0x10
#define IFF_MULTICAST 0x8000
#define IFF_SIMPLEX 0x800
#define IPA_DEFAULT_MTU 1500u
#define IPA_FRAME_MAX 2048u
#define IPA_GSI_PHYS 0x03e04000ULL
#define IPA_GSI_MEM_PHYS 0x9b090000ULL
#define IPA_GSI_MEM_SIZE 0x0000a000ULL
#define IPA_PAS_ID 15u
#define QMAP_HDR_LEN 4u
#define QMAP_V5_CSUM_LEN 4u
#define QMAP_V5_CSUM_TYPE 2u
#define QMAP_NEXT_HEADER 0x40u
#define QMAP_CONTROL 0x80u
#define IPA_PDP_COUNT 4u
#define ANNIBALE_RPMH_IPA_ICC_COMPLETED 0
#define ANNIBALE_RPMH_CLIENT_MODEM 0

struct qmap_hdr {
    uint8_t pad_cd;
    uint8_t mux_id;
    uint16_t pkt_len_be;
} __attribute__((packed));

struct ipa_pdp_ctx {
    uint8_t mux_id;
    ifnet_t ifp;
    uint32_t mtu;
    uint32_t ipv4_addr, ipv4_gw, ipv4_mask, dns1, dns2;
    bool v4_up, v6_up, link_up, publishing;
};

static LCK_GRP_DECLARE(ipa_lck_grp, "annibale-ipa");
static LCK_MTX_DECLARE(ipa_lock, &ipa_lck_grp);
static lck_mtx_t annibale_smem_alloc_lock = { "smem_alloc", 0, NULL };
static struct ipa_pdp_ctx ipa_pdp[IPA_PDP_COUNT];
static ifnet_t ipa_ifp;
static bool ipa_inited;
static struct {
    uint64_t tx_pkts, tx_bytes, rx_pkts, rx_bytes, tx_drops, rx_drops;
    uint32_t ipv4_addr, ipv4_gw, ipv4_mask, ipv4_dns1, ipv4_dns2, mtu;
} ipa_state = { .mtu = IPA_DEFAULT_MTU };

/* Forward declarations for lock-order enforcement */
static lck_mtx_t ipa_bringup_lock;
static lck_mtx_t ipa_evt_lock;
static lck_mtx_t ipa_rx_q_lock;
static lck_mtx_t ipa_rx_flush_lock;

static bool fake_waffle = true;
static unsigned live_mbufs;
static uint8_t delivered_seq[32];
static unsigned delivered_n;
static bool inject_reentrant_tx;
static uint32_t gsi_regs[0x30000 / 4];
static uint8_t evt_mem[0x1000];
static uint8_t rx_xfer_mem[0x4000];
static uint8_t tx_xfer_mem[0x4000];
static uint8_t rx_pool_mem[64 * 0x840];
static uint8_t tx_pool_mem[128 * 0x840];
static uint8_t fake_ifp_obj[4];

static void lck_mtx_lock(lck_mtx_t *m)
{
    assert(m->held == 0);
    /* ipa_rx_q_lock is a strict leaf lock. */
    assert(ipa_rx_q_lock.held == 0);
    /* Never acquire ipa_rx_flush_lock while holding ipa_bringup_lock or ipa_evt_lock. */
    if (m == &ipa_rx_flush_lock) {
        assert(ipa_bringup_lock.held == 0);
        assert(ipa_evt_lock.held == 0);
    }
    m->held = 1;
}

static int lck_mtx_try_lock(lck_mtx_t *m)
{
    assert(ipa_rx_q_lock.held == 0);
    if (m == &ipa_rx_flush_lock) {
        assert(ipa_bringup_lock.held == 0);
        assert(ipa_evt_lock.held == 0);
    }
    if (m->held != 0) {
        return 0;
    }
    m->held = 1;
    return 1;
}

static void lck_mtx_unlock(lck_mtx_t *m)
{
    assert(m->held == 1);
    m->held = 0;
}

static int mbuf_allocpacket(int how, size_t maxpktsize, unsigned int *maxchunks, mbuf_t *mbuf)
{
    (void)how; (void)maxchunks;
    assert(maxpktsize <= sizeof(((struct stub_mbuf *)0)->data));
    struct stub_mbuf *m = calloc(1, sizeof(*m));
    assert(m != NULL);
    m->len = maxpktsize;
    live_mbufs++;
    *mbuf = m;
    return 0;
}

static int mbuf_copyback(mbuf_t m, size_t off, size_t len, const void *src, int how)
{
    (void)how;
    assert(off + len <= sizeof(m->data));
    memcpy(m->data + off, src, len);
    return 0;
}

static bool fail_next_copydata;
static int mbuf_copydata(mbuf_t m, size_t off, size_t len, void *dst)
{
    if (fail_next_copydata) {
        fail_next_copydata = false;
        return EIO;
    }
    assert(off + len <= m->len);
    memcpy(dst, m->data + off, len);
    return 0;
}

static void mbuf_freem(mbuf_t m)
{
    assert(m != NULL && live_mbufs > 0);
    live_mbufs--;
    free(m);
}

static void *mbuf_data(mbuf_t m) { return m->data; }
static size_t mbuf_pkthdr_len(mbuf_t m) { return m->len; }
static void mbuf_pkthdr_setrcvif(mbuf_t m, ifnet_t ifp) { m->rcvif = ifp; }
static void mbuf_pkthdr_setheader(mbuf_t m, void *h) { (void)m; (void)h; }
static mbuf_t mbuf_nextpkt(mbuf_t m) { return m->nextpkt; }
static void mbuf_setnextpkt(mbuf_t m, mbuf_t n) { m->nextpkt = n; }

static bool ipa_pdp_is_blocked(const struct ipa_pdp_ctx *ctx)
{
    (void)ctx;
    assert(ipa_evt_lock.held == 0 && ipa_bringup_lock.held == 0 && ipa_rx_q_lock.held == 0);
    return false;
}

static void bpf_tap_in(ifnet_t ifp, uint32_t dlt, mbuf_t m, void *hdr, size_t hlen)
{
    (void)ifp; (void)dlt; (void)m; (void)hdr; (void)hlen;
    assert(ipa_evt_lock.held == 0 && ipa_bringup_lock.held == 0 && ipa_rx_q_lock.held == 0);
    assert(ipa_rx_flush_lock.held == 1);
}

static void trigger_reentrant_tx(void);
static errno_t ifnet_input(ifnet_t ifp, mbuf_t m, const struct ifnet_stat_increment_param *stats)
{
    (void)ifp; (void)stats;
    assert(ipa_evt_lock.held == 0 && ipa_bringup_lock.held == 0 && ipa_rx_q_lock.held == 0);
    assert(ipa_rx_flush_lock.held == 1);
    assert(delivered_n < sizeof(delivered_seq));
    uint8_t seq = m->data[19];
    delivered_seq[delivered_n++] = seq;
    mbuf_freem(m);
    if (inject_reentrant_tx && seq == 10u) {
        inject_reentrant_tx = false;
        trigger_reentrant_tx();
    }
    return 0;
}

/* Stubs for kernel/platform symbols referenced by annibale_ipa_data.inc */
static int kernel_map_dummy;
#define kernel_map (&kernel_map_dummy)
static bool annibale_platform_is_waffle(void) { return fake_waffle; }
static bool annibale_platform_is_annibale(void) { return !fake_waffle; }
static uint64_t mach_absolute_time(void) { return 1000000ULL; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static void clock_interval_to_deadline(uint32_t i, uint64_t s, uint64_t *d) { *d = mach_absolute_time() + (uint64_t)i * s; }
static void delay_for_interval(uint32_t i, uint64_t s) { (void)i; (void)s; }
static uint32_t annibale_cmd_db_lookup(const char *n, const uint8_t **a, uint32_t *l) { (void)n; (void)a; (void)l; return 0; }
static int annibale_rpmh_ipa_icc_active(bool on) { (void)on; return 0; }
static bool annibale_rpmh_bcm_request(int c, const char *n, uint32_t x, uint32_t y, bool k) { (void)c;(void)n;(void)x;(void)y;(void)k; return true; }
static bool annibale_load_mdt_image(const char *n, uint32_t p, uint32_t f, uint64_t a, uint64_t s, uint32_t *i) { (void)n;(void)p;(void)f;(void)a;(void)s;(void)i; return true; }
static int64_t annibale_tz_pas_auth_reset_detail(uint32_t p, uint64_t *r, bool *t) { (void)p;(void)r;(void)t; return 0; }
static vm_offset_t ipa_gsi_vbase;
extern vm_offset_t ml_io_map(vm_offset_t p, vm_size_t s);
vm_offset_t ml_io_map(vm_offset_t p, vm_size_t s) { (void)p; (void)s; return 0; }
static vm_offset_t ml_io_map_unmappable(vm_offset_t p, vm_size_t s, unsigned f) { (void)p;(void)s;(void)f; return 0; }
static void ml_io_unmap(vm_offset_t a, vm_size_t s) { (void)a; (void)s; }
static uint64_t kvtophys(vm_offset_t va) { return (uint64_t)va; }
static int kmem_alloc_contig(void *m, vm_offset_t *v, vm_size_t s, vm_offset_t mask, int a, int b, int c, int d) { (void)m;(void)v;(void)s;(void)mask;(void)a;(void)b;(void)c;(void)d; return ENOMEM; }
static void kmem_free(void *m, vm_offset_t v, vm_size_t s) { (void)m;(void)v;(void)s; }
static bool PE_parse_boot_argn(const char *n, void *v, int l) { (void)n;(void)v;(void)l; return false; }
typedef int (*ipa_tx_mbuf_fn_t)(mbuf_t packet, size_t ip_len, uint8_t mux_id,
    uint8_t dad_out[16], bool *dad_valid_out);
static ipa_tx_mbuf_fn_t registered_tx_mbuf_fn;
static void annibale_ipa_set_tx_handler(int (*fn)(const uint8_t *, size_t), uint8_t mux)
{ (void)fn; (void)mux; registered_tx_mbuf_fn = NULL; }
static inline void annibale_ipa_set_tx_mbuf_handler(ipa_tx_mbuf_fn_t fn)
{ registered_tx_mbuf_fn = fn; }
extern void annibale_qrtr_fresh(void);
void annibale_qrtr_fresh(void) {}
extern int annibale_qrtr_publish(struct annibale_qrtr_port *p, uint32_t s, uint32_t v, uint32_t i);
int annibale_qrtr_publish(struct annibale_qrtr_port *p, uint32_t s, uint32_t v, uint32_t i) { (void)p;(void)s;(void)v;(void)i; return 0; }
extern void annibale_modem_smp2p_set_ipa_clk(bool v, bool e);
void annibale_modem_smp2p_set_ipa_clk(bool v, bool e) { (void)v; (void)e; }
static struct annibale_qrtr_ops annibale_qrtr;
extern void annibale_apps_smmu_lock(void);
void annibale_apps_smmu_lock(void) {}
extern void annibale_apps_smmu_unlock(void);
void annibale_apps_smmu_unlock(void) {}
extern bool annibale_camera_smmu_bank_retained(unsigned b);
bool annibale_camera_smmu_bank_retained(unsigned b) { (void)b; return false; }
static int sysctl_io_number(struct sysctl_req *r, int v, size_t s, void *o, int *c) { (void)r;(void)v;(void)s;(void)o;(void)c; return 0; }
static void ipa_start(ifnet_t i) { (void)i; }
static errno_t ipa_demux(ifnet_t i, mbuf_t m, char *h, protocol_family_t *p) { (void)i;(void)m;(void)h;(void)p; return 0; }
static errno_t ipa_add_proto(ifnet_t i, protocol_family_t p, const void *d, u_int32_t c) { (void)i;(void)p;(void)d;(void)c; return 0; }
static errno_t ipa_del_proto(ifnet_t i, protocol_family_t p) { (void)i;(void)p; return 0; }
static errno_t ipa_framer(ifnet_t i, mbuf_t *m, const void *d, void *l, uint32_t t, u_int32_t *p, u_int32_t *q) { (void)i;(void)m;(void)d;(void)l;(void)t;(void)p;(void)q; return 0; }
static errno_t ipa_ioctl(ifnet_t i, unsigned long c, void *d) { (void)i;(void)c;(void)d; return 0; }
static errno_t ipa_attach_proto(ifnet_t i, protocol_family_t p) { (void)i;(void)p; return 0; }
static errno_t proto_register_plumber(protocol_family_t p, uint32_t f, errno_t (*fn)(ifnet_t, protocol_family_t), void *u) { (void)p;(void)f;(void)fn;(void)u; return 0; }
static errno_t ifnet_allocate_extended(const struct ifnet_init_eparams *p, ifnet_t *o) { (void)p;(void)o; return ENOMEM; }
static void ifnet_set_capabilities_enabled(ifnet_t i, uint32_t a, int b) { (void)i;(void)a;(void)b; }
static void ifnet_set_addrlen(ifnet_t i, uint8_t l) { (void)i;(void)l; }
static void ifnet_set_baudrate(ifnet_t i, uint64_t b) { (void)i;(void)b; }
static void ifnet_set_mtu(ifnet_t i, uint32_t m) { (void)i;(void)m; }
static void ifnet_set_flags(ifnet_t i, uint16_t f, uint16_t m) { (void)i;(void)f;(void)m; }
static void ifnet_set_hdrlen(ifnet_t i, uint32_t h) { (void)i;(void)h; }
static void ifnet_set_offload(ifnet_t i, uint32_t o) { (void)i;(void)o; }
static errno_t ifnet_attach(ifnet_t i, const void *a) { (void)i;(void)a; return 0; }
static void ifnet_release(ifnet_t i) { (void)i; }
static void bpfattach(ifnet_t i, uint32_t d, uint32_t h) { (void)i;(void)d;(void)h; }

/* Public prototypes from annibale_ipa.c (checked by -Wmissing-prototypes) */
void annibale_ipa_rx_ip(const uint8_t *ip_pkt, size_t ip_len);
void annibale_ipa_rx_qmap(const uint8_t *data, size_t len);
void annibale_ipa_modem_step(void);
void annibale_ipa_modem_stop(void);
bool annibale_ipa_return_safe(void);
bool annibale_ipa_data_ready(void);
bool annibale_ipa_busy(void);
int annibale_ipa_set_wan_format(uint8_t ul_hdr_len, uint8_t dl_hdr_len,
    bool ul_deaggr, uint8_t dl_agg_byte_kb, uint8_t dl_agg_pkt_limit);
void annibale_ipa_init(void);
uint32_t ipa_gsi_host_rd(uint32_t off);
void ipa_gsi_host_wr(uint32_t off, uint32_t v);

uint32_t ipa_gsi_host_rd(uint32_t off)
{
    assert(off % 4 == 0 && off < sizeof(gsi_regs));
    return gsi_regs[off / 4];
}
void ipa_gsi_host_wr(uint32_t off, uint32_t v)
{
    assert(off % 4 == 0 && off < sizeof(gsi_regs));
    gsi_regs[off / 4] = v;
}

/*__IPA_RX_CODE__*/
#include "annibale_ipa_rx_status.inc"
#include "annibale_ipa_gsi.inc"
#include "annibale_ipa_ep.inc"
#include "annibale_ipa_hw.inc"
#include "annibale_ipa_tx.inc"
#include "annibale_ipa_dpm.inc"
#include "annibale_ipa_qmi.inc"
#include "annibale_ipa_rx_poll.inc"
#include "annibale_ipa_smmu.inc"
#include "annibale_ipa_bringup.inc"
#include "annibale_ipa_data.inc"

static bool fake_irq_active;
static unsigned fake_irq_starts, fake_irq_stops, fake_inline_reclaims;
static int waffle_ipa_power_acquire(void) { return 0; }
static void waffle_ipa_power_release(void) {}
static void waffle_ipa_init(void) {}
static void waffle_ipa_irq_start(void) { fake_irq_starts++; }
static void waffle_ipa_irq_stop(void) { fake_irq_stops++; fake_irq_active = false; }
static bool waffle_ipa_irq_active(void) { return fake_irq_active; }
static void waffle_ipa_note_inline_reclaim(void) { fake_inline_reclaims++; }
static void waffle_ipa_irq_mod_cfg(uint16_t *modt_out, uint8_t *modc_out)
{ if (modt_out) *modt_out = 0u; if (modc_out) *modc_out = 1u; }

#define TEST_EVT_PA   0x10000000ULL
#define TEST_RX_PA    0x20000000ULL
#define TEST_TX_PA    0x21000000ULL
#define TEST_RX_POOL  0x30000000ULL
#define TEST_TX_POOL  0x31000000ULL

static uint32_t evt_prod_off;

static void set_evt_boundary(uint64_t rp)
{
    gsi_regs[GSI_REG_EV_CNTXT_4(0) / 4] = (uint32_t)rp;
    gsi_regs[GSI_REG_EV_CNTXT_5(0) / 4] = (uint32_t)(rp >> 32);
}

static void push_evt(uint64_t xfer_ptr, uint16_t len, uint8_t code, uint8_t chid)
{
    uint8_t *e = evt_mem + evt_prod_off;
    memcpy(e + 0, &xfer_ptr, 8);
    memcpy(e + 8, &len, 2);
    e[11] = code;
    e[14] = 0x2u;
    e[15] = chid;
    evt_prod_off = (evt_prod_off + IPA_RX_ELEM) % sizeof(evt_mem);
    set_evt_boundary(TEST_EVT_PA + evt_prod_off);
}

static void write_rx_status_qmap_ip(uint8_t *dst, size_t *out_len, uint8_t seq)
{
    /* 32-byte IPA 5.5 WAN status header + 4-byte QMAP header + 20-byte IPv4 packet (seq at byte 19). */
    memset(dst, 0, IPA_WAN_STATUS_55_LEN + QMAP_HDR_LEN + 20u);
    dst[0] = 0x01u;
    uint16_t pkt_len = 24u;
    memcpy(dst + 4, &pkt_len, 2);
    dst[6] = 1u;
    dst[30] = IPA_EP_WAN_RX;
    uint8_t *q = dst + IPA_WAN_STATUS_55_LEN;
    q[0] = 0; q[1] = 1; q[2] = 0; q[3] = 20;
    uint8_t *ip = q + QMAP_HDR_LEN;
    ip[0] = 0x45; ip[2] = 0; ip[3] = 20; ip[19] = seq;
    *out_len = IPA_WAN_STATUS_55_LEN + QMAP_HDR_LEN + 20u;
}

static void setup_ready_rings(void)
{
    memset(gsi_regs, 0, sizeof(gsi_regs));
    memset(evt_mem, 0, sizeof(evt_mem));
    memset(rx_xfer_mem, 0, sizeof(rx_xfer_mem));
    memset(tx_xfer_mem, 0, sizeof(tx_xfer_mem));
    memset(rx_pool_mem, 0, sizeof(rx_pool_mem));
    memset(tx_pool_mem, 0, sizeof(tx_pool_mem));
    evt_prod_off = 0;
    delivered_n = 0;
    ipa_state.rx_pkts = 0;
    ipa_state.rx_bytes = 0;
    ipa_state.rx_drops = 0;
    ipa_pdp[0].mux_id = 1;
    ipa_pdp[0].ifp = &fake_ifp_obj[0];
    assert(ipa_wan_rx_init(&ipa_wan_rx, IPA_WAN_RX_STATUS_55_QMAP,
        ipa_wan_rx_frame, sizeof(ipa_wan_rx_frame), IPA_EP_WAN_RX, IPA_EP_MAX) == 0);
    ipa_rx_ring = (struct ipa_rx_ring){
        .evt_va = evt_mem, .evt_pa = TEST_EVT_PA, .evt_len = sizeof(evt_mem), .evt_id = 0,
        .xfer_va = rx_xfer_mem, .xfer_pa = TEST_RX_PA, .xfer_len = sizeof(rx_xfer_mem),
        .ch_id = IPA_GSI_WAN_RX_CH, .pool_va = rx_pool_mem, .pool_pa = TEST_RX_POOL,
        .buf_stride = IPA_RX_BUF_STRIDE, .buf_cap = IPA_RX_BUF_CAP,
        .buf_count = 4u, .slot_buf = ipa_rx_slot_buf, .buf_busy = ipa_rx_buf_busy,
    };
    assert(ipa_rx_ring_reset(&ipa_rx_ring) == 0);
    assert(ipa_rx_post_initial(&ipa_rx_ring) == 4u);
    ipa_tx_ring = (struct ipa_tx_ring){
        .xfer_va = tx_xfer_mem, .xfer_pa = TEST_TX_PA, .xfer_len = sizeof(tx_xfer_mem),
        .ch_id = IPA_GSI_WAN_TX_CH, .pool_va = tx_pool_mem, .pool_pa = TEST_TX_POOL,
        .buf_stride = IPA_TX_BUF_STRIDE, .buf_cap = IPA_TX_BUF_CAP,
        .buf_count = 2u, .slot_buf = ipa_tx_slot_buf, .buf_busy = ipa_tx_buf_busy,
    };
    assert(ipa_tx_ring_reset(&ipa_tx_ring) == 0);
    set_evt_boundary(TEST_EVT_PA);
    ipa_gsi_vbase = 1;
    ipa_data_requested = true;
    ipa_hold_active = false;
    ipa_bringup_state.stage = IPA_BRINGUP_READY;
    ipa_dpm_client.opened = true;
    ipa_qmi_ctx.modem_srv_present = true;
    __atomic_store_n(&ipa_data_is_ready, true, __ATOMIC_RELEASE);
}

static void trigger_reentrant_tx(void)
{
    uint8_t tx_frame[24] = { 0, 1, 0, 20, 0x45 };
    /* Fill the 2-slot TX ring so the next submit hits EBUSY and polls GSI. */
    assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);
    assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);
    /* Complete TX slot 0 and deliver RX seq=11 on RX slot 1. */
    size_t rlen = 0;
    write_rx_status_qmap_ip(rx_pool_mem + 1u * IPA_RX_BUF_STRIDE, &rlen, 11u);
    push_evt(TEST_TX_PA + 0u * IPA_TX_ELEM, (uint16_t)sizeof(tx_frame), IPA_GSI_EVT_EOT, IPA_GSI_WAN_TX_CH);
    push_evt(TEST_RX_PA + 1u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);
    /* Must NOT deadlock (ipa_rx_flush_lock is already held by outer flush!), must splice seq=11. */
    assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);
}

int main(void)
{
    /* 1. Pre-enqueued seq=1 + TX EBUSY reclaim producing seq=2 -> strict FIFO [1, 2]. */
    setup_ready_rings();
    {
        uint8_t ip1[20] = { 0x45, 0, 0, 20 };
        ip1[19] = 1u;
        struct ipa_rx_batch b = { 0 };
        lck_mtx_lock(&ipa_evt_lock);
        ipa_rx_active_batch = &b;
        ipa_rx_ip_to(&ipa_pdp[0], ip1, sizeof(ip1));
        ipa_rx_active_batch = NULL;
        assert(ipa_rx_pending_enqueue(&b));
        lck_mtx_unlock(&ipa_evt_lock);

        uint8_t tx_frame[24] = { 0, 1, 0, 20, 0x45 };
        assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);
        assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);

        size_t rlen = 0;
        write_rx_status_qmap_ip(rx_pool_mem + 0u * IPA_RX_BUF_STRIDE, &rlen, 2u);
        push_evt(TEST_TX_PA + 0u * IPA_TX_ELEM, (uint16_t)sizeof(tx_frame), IPA_GSI_EVT_EOT, IPA_GSI_WAN_TX_CH);
        push_evt(TEST_RX_PA + 0u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);

        assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);
        assert(delivered_n == 2 && delivered_seq[0] == 1u && delivered_seq[1] == 2u);
        assert(ipa_state.rx_pkts == 2 && live_mbufs == 0);
    }

    /* 2. Re-entrant ifnet_input(seq=10) -> ipa_gsi_tx_submit -> splice seq=11 -> FIFO [10, 11]. */
    setup_ready_rings();
    {
        size_t rlen = 0;
        write_rx_status_qmap_ip(rx_pool_mem + 0u * IPA_RX_BUF_STRIDE, &rlen, 10u);
        push_evt(TEST_RX_PA + 0u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);
        inject_reentrant_tx = true;
        annibale_ipa_modem_step();
        assert(delivered_n == 2 && delivered_seq[0] == 10u && delivered_seq[1] == 11u);
        assert(ipa_state.rx_pkts == 2 && live_mbufs == 0);
    }

    /* 3. Teardown under ipa_bringup_lock discards leftover ipa_rx_pending without touching ipa_rx_flush_lock. */
    setup_ready_rings();
    {
        uint8_t ip[20] = { 0x45, 0, 0, 20 };
        struct ipa_rx_batch b = { 0 };
        lck_mtx_lock(&ipa_evt_lock);
        ipa_rx_active_batch = &b;
        ip[19] = 20u; ipa_rx_ip_to(&ipa_pdp[0], ip, sizeof(ip));
        ip[19] = 21u; ipa_rx_ip_to(&ipa_pdp[0], ip, sizeof(ip));
        ipa_rx_active_batch = NULL;
        assert(ipa_rx_pending_enqueue(&b));
        lck_mtx_unlock(&ipa_evt_lock);
        assert(live_mbufs == 2);

        lck_mtx_lock(&ipa_bringup_lock);
        ipa_data_gsi_teardown(false);
        lck_mtx_unlock(&ipa_bringup_lock);
        assert(live_mbufs == 0 && ipa_state.rx_drops == 2 && ipa_rx_batch_empty(&ipa_rx_pending));
        assert(fake_irq_stops >= 1);
    }

    /* 4. Zero-bounce RX: complete frame bypasses ipa_wan_rx_frame entirely. */
    setup_ready_rings();
    {
        memset(ipa_wan_rx_frame, 0xee, sizeof(ipa_wan_rx_frame));
        size_t rlen = 0;
        write_rx_status_qmap_ip(rx_pool_mem + 0u * IPA_RX_BUF_STRIDE, &rlen, 42u);
        push_evt(TEST_RX_PA + 0u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);
        fake_irq_active = false;
        annibale_ipa_modem_step();
        assert(delivered_n == 1 && delivered_seq[0] == 42u && live_mbufs == 0);
        for (size_t i = 0; i < 64u; i++) {
            assert(ipa_wan_rx_frame[i] == 0xee);
        }
    }

    /* 5. Direct-into-DMA mbuf TX fast path: QMAP + pad + DAD + inline reclaim + abort on copy error. */
    setup_ready_rings();
    {
        mbuf_t m = NULL;
        unsigned chunks = 1;
        assert(mbuf_allocpacket(MBUF_DONTWAIT, 65u, &chunks, &m) == 0);
        memset(m->data, 0, 65u);
        m->data[0] = 0x60u; /* IPv6 */
        m->data[6] = 58u;   /* ICMPv6 */
        m->data[40] = 135u; /* NS */
        m->data[48] = 0x20u; m->data[49] = 0x01u; m->data[63] = 0x99u; /* global target */
        uint8_t dad[16] = { 0 };
        bool dad_ok = false;
        assert(ipa_gsi_tx_submit_mbuf(m, 65u, 3u, dad, &dad_ok) == 0);
        assert(dad_ok && dad[0] == 0x20u && dad[1] == 0x01u && dad[15] == 0x99u);
        /* Verify QMAP header + 3 pad bytes directly in tx_pool_mem[0]. */
        assert(tx_pool_mem[0] == 3u && tx_pool_mem[1] == 3u &&
            tx_pool_mem[2] == 0u && tx_pool_mem[3] == 68u);
        assert(tx_pool_mem[4 + 65] == 0u && tx_pool_mem[4 + 66] == 0u && tx_pool_mem[4 + 67] == 0u);
        /* Copy error aborts buffer cleanly without incrementing inflight. */
        fail_next_copydata = true;
        assert(ipa_gsi_tx_submit_mbuf(m, 65u, 3u, dad, &dad_ok) == EIO);
        assert(ipa_tx_ring.inflight == 1u);
        /* Fill slot 1, then hit EBUSY and trigger inline reclaim -> bumps fake_inline_reclaims. */
        assert(ipa_gsi_tx_submit_mbuf(m, 65u, 3u, dad, &dad_ok) == 0);
        assert(ipa_tx_ring.inflight == 2u);
        fake_inline_reclaims = 0;
        push_evt(TEST_TX_PA + 0u * IPA_TX_ELEM, 72u, IPA_GSI_EVT_EOT, IPA_GSI_WAN_TX_CH);
        assert(ipa_gsi_tx_submit_mbuf(m, 65u, 3u, dad, &dad_ok) == 0);
        assert(fake_inline_reclaims == 1u && ipa_tx_ring.inflight == 2u);
        mbuf_freem(m);
        assert(live_mbufs == 0);
        (void)registered_tx_mbuf_fn;
    }

    /* 6. annibale_ipa_busy() & annibale_ipa_modem_step() honor waffle_ipa_irq_active() (K90 untouched). */
    setup_ready_rings();
    {
        size_t rlen = 0;
        write_rx_status_qmap_ip(rx_pool_mem + 0u * IPA_RX_BUF_STRIDE, &rlen, 77u);
        push_evt(TEST_RX_PA + 0u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);
        fake_waffle = true;
        fake_irq_active = true;
        assert(!annibale_ipa_busy());
        annibale_ipa_modem_step();
        assert(delivered_n == 0); /* IRQ worker owns draining when IRQ mode is active */
        /* Fallback to polling (storm_fallback or waffle_ipa_irq=0) immediately resumes draining. */
        fake_irq_active = false;
        annibale_ipa_modem_step();
        assert(delivered_n == 1 && delivered_seq[0] == 77u && live_mbufs == 0);
        /* On K90 (!waffle), busy() is unaffected even if fake_irq_active were true. */
        fake_waffle = false;
        fake_irq_active = true;
        ipa_tx_ring.inflight = 1u;
        assert(annibale_ipa_busy());
        ipa_tx_ring.inflight = 0u;
        fake_waffle = true;
        fake_irq_active = false;
    }

    printf("PASS: -DKERNEL annibale_ipa_data.inc compile, FIFO RX pending splice/flush, re-entrant TX reclaim, direct-mbuf TX, zero-bounce RX, IRQ gating and teardown discard\n");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test_kernel_rx.c"
    exe = source.with_suffix("")
    ipa_c = (source_dir / "annibale_ipa.c").read_text()
    rx_start = ipa_c.index("#ifdef KERNEL\n/*\n * Shared per-PDP FIFO RX queue")
    rx_end = ipa_c.index("/* Encapsulate an outgoing raw IPv4/IPv6 packet")
    source.write_text(KERNEL_HARNESS.replace("/*__IPA_RX_CODE__*/", ipa_c[rx_start:rx_end]))
    subprocess.run(["clang", "-std=gnu11", "-DKERNEL", "-Wall", "-Wextra", "-Werror",
                    "-Wmissing-prototypes", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", str(source_dir),
                    str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
