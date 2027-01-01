#!/usr/bin/env python3
"""Run the Wi-Fi card's sleep (mhi_pcie_sleep.inc) against a model of the card, its link and its wake doorbell."""
from pathlib import Path
import subprocess
import tempfile

BSD = Path(__file__).resolve().parents[2] / "xnu/files/bsd"
SOURCE = BSD / "dev/mhi"
FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define LCK_GRP_DECLARE(name, text) int name __unused
#define LCK_SPIN_DECLARE(name, group) int name
#define LCK_MTX_DECLARE(name, group) int name
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define SYSCTL_DECL(x) extern int x
#define SYSCTL_PROC(tree, n, name, kind, a, b, handler, c, d) int (*const name##_node)(struct sysctl_oid *, void *, int, struct sysctl_req *) = handler
#define SYSCTL_OUT(r, p, n) (memcpy((r)->text, p, n), 0)
#define scnprintf snprintf
typedef uintptr_t vm_offset_t;
struct sysctl_oid;
struct sysctl_req { int write, value; char text[200]; };
static int sysctl_io_number(struct sysctl_req *r, int v, size_t n, int *out, int *changed)
{ (void)v; (void)n; *changed = r->write; if (r->write) *out = r->value; return 0; }

/* ---- the card, and the config space of both ends */
#define BAR 0x100000u
#define ROOT 0x200000u
#define CARD 0x300000u
static uint32_t root[0x400], card[0x400], option = 1, state = 2;
static unsigned locked, bells, said, m2_given;
static uint64_t now, wakes_after = 200000;      /* ns */
static bool bell, dead, link = true, inaccessible;
static uint32_t channel_base = 0x300, event_base = 0x700, last_db;
static unsigned db_reads, transfers, restarts, detaches;
static bool mhi_pcie_link_active(void) { return link; }
static bool mhi_pcie_endpoint_ready(void) { return link; }
static uint64_t ctx_pa = 0x180000;
static uint32_t pending_high;
static uint64_t bell_at;
static vm_offset_t bar = BAR, conf = CARD, root_port = ROOT;

static bool l1(const uint32_t *c) { return (c[0x80 / 4] & 3) == 3; }
static void card_runs(void)
{
    if (bell && state != 2 && !dead && now - bell_at >= wakes_after) state = 2;
}
static uint32_t rd(vm_offset_t at)
{
    now += 1000;
    card_runs();
    if (at >= CARD) return card[(at - CARD) / 4];
    if (at >= ROOT) return root[(at - ROOT) / 4];
    assert(link);
    if (at == BAR + 0x18) { db_reads++; return channel_base; }
    if (at == BAR + 0x20) { db_reads++; return event_base; }
    if (at == BAR + 0x58) return (uint32_t)ctx_pa;
    if (at == BAR + 0x5c) return 0;
    if (at == BAR + 0x48) return inaccessible ? UINT32_MAX : state << 8 | 1;
    if (at == BAR + 0x38) return 0x200;
    assert(!"register");
    return 0;
}
static void wr(vm_offset_t at, uint32_t v)
{
    if (at >= ROOT) {
        uint32_t *c = at >= CARD ? card : root, off = (at & 0xfffff) / 4;
        if (off == 0x80 / 4) assert(v >> 16 == 0);              /* no status bit is cleared */
        /* a substate is only changed with ASPM off on both ends, and its threshold comes first */
        if (off == 0x188 / 4) {
            assert(!l1(root) && !l1(card));
            if ((v & 0xf) != 0) assert((c[off] & 0xe3ff0000u) == 0x40960000u);
        }
        if (off == 0x80 / 4 && (v & 3) != 0) assert((c[0x188 / 4] & 0xf) == 0xf && (c == root || l1(root)));
        c[off] = v;
        return;
    }
    assert(link && !(at & 3));
    if (at >= BAR + 0x100) {
        if (at & 4) { pending_high = v; return; }
        assert(pending_high == 0);
        if (at == BAR + 0x6f8) {
            bells++;
            if (v && !bell) bell_at = now;
            bell = v != 0;
        } else {
            assert(locked && state == 2 && !inaccessible);
            assert(at == BAR + 0x3a0 || at == BAR + 0x3a8 || at == BAR + 0x700 || at == BAR + 0x708);
            last_db = v; transfers++;
        }
        return;
    }
    assert(at == BAR + 0x38 && v == 0x400);
    assert(state == 3 && !bell && locked == 1);     /* M2 is given to a card that asks for it and that nobody wants */
    state = 4;
    m2_given++;
}
#define __builtin_arm_dsb(x) ((void)(x))
#define EVENT_RINGS 2u
#define CHANNELS 128u
#define BAR_MAP 0x100000u
#define MHI_SYS_ERR 0xffu
#include "mhi_boot.h"
#include "mhi_pcie_db.inc"
static void lck_spin_lock(int *l) { (void)l; assert(!locked); locked = 1; }
static void lck_spin_unlock(int *l) { (void)l; assert(locked); locked = 0; }
static void lck_mtx_lock(int *l) { assert(!*l && !locked); *l = 1; }
static void lck_mtx_unlock(int *l) { assert(*l && !locked); *l = 0; }
static uint64_t mach_absolute_time(void) { return now; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static bool PE_parse_boot_argn(const char *n, void *v, int s) { assert(!strcmp(n, "wifi_card_sleep") && s == 4); *(uint32_t *)v = option; return true; }
static void counted(const char *format, ...) { (void)format; said++; }
#define printf counted
#include "mhi_pcie_sleep.inc"
static bool firmware_restart;
#define CTX 44u
#define ELEMENT 16u
#include <errno.h>
static uint8_t storage[128 * CTX], *ctx_va = storage;
#define thread_wakeup(e) ((void)0)
#define event_t void *
#define MIN(a,b) ((a)<(b)?(a):(b))
static uint64_t uptime_ms(void);
static void rddm_collect(void) { assert(0); }
static void annibale_qrtr_input(void *p, unsigned len) { (void)p; (void)len; assert(0); }
static bool syserr_seen;
static uint64_t syserr_ms;
static uint32_t syserr_dbg[6];
static bool bhi_offset_valid(uint32_t off) { return off != 0 && off != UINT32_MAX && off <= BAR_MAP - 0x200u; }
/* IPCR_SEND */
static struct { uint64_t used; } dma;
static uint64_t firmware_dma_start;
static bool mhi_pcie_retrain(void) { return link; }
static void annibale_qrtr_attach(void *fn) { assert(!fn && !locked); detaches++; }
static int annibale_lx_recover(void) { assert(!ipcr_online && !locked); restarts++; return 0; }
static bool mhi_pcie_radio(void) { return true; }
static uint64_t uptime_ms(void) { return now / NSEC_PER_MSEC; }
static void ms(unsigned n) { assert(!locked); now += n * NSEC_PER_MSEC; }
#include "mhi_pcie_recovery.inc"
#undef printf

static void space(uint32_t *c, uint32_t express_next)
{
    memset(c, 0, 0x1000);
    c[0x34 / 4] = 0x50;
    c[0x50 / 4] = 0x00007005;                       /* MSI, then express */
    c[0x70 / 4] = 0x10 | express_next << 8;
    c[0x7c / 4] = 0x00424c23;
    c[0x80 / 4] = 0xb0110040;                       /* status half, common clock */
    c[0x100 / 4] = 0x18010001;                      /* AER, then L1SS at 0x180 */
    c[0x180 / 4] = 0x0001001e;
    c[0x184 / 4] = 0x0000461f;
    c[0x188 / 4] = 0x00004600;
}
static void fresh(void)
{
    space(root, 0); space(card, 0);
    memset(&card_sleep, 0, sizeof(card_sleep));
    state = 2; bell = dead = false; said = bells = m2_given = 0; option = 1;
    link = true; inaccessible = false; transfers = db_reads = 0;
    channel_base = 0x300; event_base = 0x700;
    assert(mhi_doorbells_init(0x120));
    mhi_pcie_wake();
    assert(bell && card_sleep.votes == 1);
}
int main(void)
{
    (void)cmd; (void)ev_local;
    struct sysctl_req req = { 0 };

    /* the driver reads the chip's version before the firmware is started, and before BAR0 is mapped here */
    bar = 0; mhi_pcie_awake(); mhi_pcie_rest(); mhi_pcie_may_sleep(true); assert(!bells && !said && !card_sleep.link); bar = BAR;

    /* up: the link's substates go on, the vote is given up, M1 is answered with M2 */
    fresh();
    card_state(3); assert(!m2_given);
    mhi_pcie_may_sleep(true);
    assert(l1(root) && l1(card) && (root[0x98 / 4] & card[0x98 / 4] & 0x400) && (card[0x188 / 4] & 0xff00) == 0x4600);
    assert(!bell && card_sleep.votes == 0);
    state = 3; card_state(3);
    assert(m2_given == 1 && state == 4 && card_sleep.given);
    /* a register: the card is awake first, and may sleep again after */
    mhi_pcie_awake(); assert(state == 2 && bell && !card_sleep.given && card_sleep.slowest_us >= 190);
    mhi_pcie_awake(); mhi_pcie_rest(); assert(bell);
    mhi_pcie_rest(); assert(!bell && card_sleep.wakes == 1);
    /* a request that is seen late: somebody votes, or the card is awake again */
    state = 3; card_vote(); card_state(3); assert(m2_given == 1); card_unvote();
    state = 2; card_state(3); assert(m2_given == 1 && card_sleep.late == 3);
    /* a card that wakes by itself */
    state = 3; card_state(3); assert(state == 4); state = 2; card_state(2); assert(!card_sleep.given);
    /* switched off and on in a run; the driver goes down */
    req.write = 1; req.value = 0; assert(card_may_sleep_sysctl(NULL, NULL, 0, &req) == 0);
    assert(bell && !l1(root) && !l1(card) && (root[0x188 / 4] & 0xf) == 0 && !(card[0x98 / 4] & 0x400));
    req.value = 1; assert(card_may_sleep_sysctl(NULL, NULL, 0, &req) == 0); assert(!bell && l1(card));
    state = 3; card_state(3); assert(state == 4);
    mhi_pcie_may_sleep(false); assert(bell && state == 2 && !l1(card) && card_sleep.votes == 1);
    req.write = 0; assert(card_sleep_sysctl(NULL, NULL, 0, &req) == 0 && strstr(req.text, "failed=0"));

    /* the end of a run, from sleep, with the lock held by a processor that was stopped */
    fresh(); mhi_pcie_may_sleep(true); state = 3; card_state(3); locked = 1;
    mhi_pcie_sleep_end(); assert(state == 2 && !card_sleep.given && !l1(root) && !l1(card)); locked = 0;

    /* The old code used CHDBOFF == UINT32_MAX to compute BAR + 0xa3. */
    fresh();
    channel_base = UINT32_MAX; assert(!mhi_doorbells_init(0x120));
    channel_base = 0x300; event_base = UINT32_MAX; assert(!mhi_doorbells_init(0x120));
    event_base = 0x704; assert(!mhi_doorbells_init(0x120));
    event_base = BAR_MAP - 8; assert(!mhi_doorbells_init(0x120));
    event_base = 0x300; assert(!mhi_doorbells_init(0x120));
    channel_base = BAR_MAP - 8 * CHANNELS; event_base = 0x700;
    assert(mhi_doorbells_init(0x120) && db.wake == BAR_MAP - 8);

    /* Nothing except WAKE may be written in M2. A pending ER ack alone must not wake the card. */
    fresh(); mhi_pcie_may_sleep(true); state = 3; card_state(3);
    channel_base = event_base = UINT32_MAX;
    card_notify(DB_ER0, 0x4000);
    bool waiting;
    assert(card_poll(&waiting) && !waiting && !bell && !transfers);
    uint8_t ring[IPCR_ELEMENTS * ELEMENT] = {0}, data[2][32] = {0};
    uint32_t packet = 6; /* QRTR_DEL_CLIENT */
    ul = (struct ring){ .va = ring, .pa = 0x1000, .wp = 0x1000, .elements = IPCR_ELEMENTS };
    for (unsigned i = 0; i < 2; i++) {
        ul_buffer[i] = data[i];
        ul_buffer_pa[i] = 0x4000 + 32 * i;
    }
    assert(ipcr_send(&packet, sizeof(packet)) == ENOTCONN);
    ipcr_online = true;
    assert(ipcr_send(&packet, sizeof(packet)) == 0 && ipcr_send(&packet, sizeof(packet)) == 0);
    assert(!memcmp(data[1], &packet, sizeof(packet)) && ul_pending == 2 && !ul_lock);
    assert(ul.wp == 0x1020 && get64(ctx_va + IPCR_UL * CTX + 36) == ul.wp);
    card_notify(DB_DL, 0x2000); card_notify(DB_ER0 + 1, 0x3000);
    assert(card_poll(&waiting) && waiting && bell && !transfers);
    assert(card_sleep.pending[DB_UL] == 0x1020 && card_sleep.votes == 2);
    now += wakes_after; assert(card_poll(&waiting) && !waiting);
    assert(transfers == 4 && last_db == 0x3000 && db_reads == 2);
    card_state(2); assert(transfers == 4);
    uint32_t completed[] = { 0, 0, 0, (IPCR_UL << 24) | (EV_TRANSFER << 16) };
    event(1, (uint8_t *)completed); assert(bell && ul_pending == 1);
    event(1, (uint8_t *)completed); assert(!bell && !ul_pending && !card_sleep.votes);

    fresh(); mhi_pcie_may_sleep(true); state = 3; card_state(3); dead = true;
    uint64_t t = now; assert(!mhi_pcie_awake() && card_sleep.failed && now - t >= 500000000ull);
    assert(!mhi_pcie_radio_ready() && card_sleep.votes == 0);
    dead = false; assert(ipcr_recover() && !bell && state == 2);
    assert(mhi_pcie_awake()); mhi_pcie_rest(); assert(!bell);

    /* Losing the link between overlapping users must block the next MMIO access. */
    fresh(); mhi_pcie_may_sleep(true);
    assert(mhi_pcie_awake() && card_sleep.votes == 1 && !card_sleep.given);
    link = false;
    assert(!mhi_pcie_awake() && !mhi_pcie_radio_ready() && card_sleep.votes == 1);
    mhi_pcie_rest(); assert(!card_sleep.votes);
    link = true;

    fresh(); inaccessible = true; card_notify(DB_UL, 0x9010);
    assert(!card_poll(&waiting) && !transfers);
    assert(ipcr_send(&packet, sizeof(packet)) == ENOTCONN && ul_pending == 0);
    inaccessible = false; assert(ipcr_recover() && transfers == 1 && last_db == 0x9010);
    assert(!detaches && !restarts);
    fresh(); mhi_pcie_may_sleep(true); state = 3; card_state(3); dead = true;
    card_vote(); card_notify(DB_UL, 0x1000); now += 500000000;
    assert(!card_poll(&waiting) && !transfers);
    link = false; ipcr_online = true;
    assert(!ipcr_recover() && restarts == 1 && detaches == 1);
    assert(!mhi_pcie_restart() && !firmware_restart);
    link = true; dma.used = 4096; firmware_dma_start = 128;
    assert(mhi_pcie_restart() && firmware_restart && dma.used == 128 && !db.wake);
    fresh(); card_state(2); assert(!transfers && !card_sleep.failed);
    uint32_t sys_err[] = { 0, 0, MHI_SYS_ERR << 24, EV_STATE_CHANGE << 16 };
    link = false; event(0, (uint8_t *)sys_err);
    assert(!card_poll(&waiting) && card_sleep.sys_err);
    link = true; assert(!ipcr_recover() && detaches == 2 && restarts == 2);

    /* wifi_card_sleep=0, and a link without L1.2: nothing is touched */
    fresh(); option = 0; mhi_pcie_may_sleep(true); assert(bell && !l1(root) && root[0x80 / 4] == 0xb0110040);
    fresh(); card[0x184 / 4] = 0; mhi_pcie_may_sleep(true); assert(bell && !l1(root) && root[0x188 / 4] == 0x4600 && said == 2);
    return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory(prefix="mhi-card-sleep-") as directory:
        source, binary = Path(directory) / "sleep.c", Path(directory) / "sleep"
        ipcr_src = (SOURCE / "mhi_pcie_ipcr.inc").read_text()
        ipcr = ipcr_src[ipcr_src.index("#define IPCR_ELEMENTS"):ipcr_src.index('#include "mhi_pcie_sleep.inc"')]
        ipcr += ipcr_src[ipcr_src.index("static void\nring_put("):ipcr_src.index("/* what the card posted")]
        source.write_text(FIXTURE.replace("/* IPCR_SEND */", ipcr))
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", str(SOURCE), "-I", str(BSD),
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print("the card's sleep: link set-up, M1/M2/M0, votes, late requests, the chip's sleep, a card that does not wake: PASS")


if __name__ == "__main__":
    main()
