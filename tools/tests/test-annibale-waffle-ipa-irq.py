#!/usr/bin/env python3
"""Exercise SM8650 (waffle) native GSI hardware IRQ (INTID 464) state machine, storm guard & quiesce."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"

HARNESS = r'''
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
typedef int kern_return_t;
typedef int wait_result_t;
typedef uint32_t u_int32_t;
typedef uint32_t protocol_family_t;
typedef void *ifnet_t;
typedef void *event_t;
typedef void *thread_t;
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
struct sysctl_req { char out[512]; size_t out_len; };
struct annibale_qrtr_port { int dummy; };
struct annibale_qrtr_ops {
    struct annibale_qrtr_port *(*open)(void (*rx)(void *, uint32_t, uint32_t, const void *, size_t),
        void (*srv)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), void *ctx);
    int (*lookup)(struct annibale_qrtr_port *, uint32_t, uint32_t, uint32_t);
    int (*send)(struct annibale_qrtr_port *, uint32_t, uint32_t, const void *, size_t);
    void (*close)(struct annibale_qrtr_port *);
};

struct ipa_elf32_phdr {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

#define SYSCTL_DECL(x) extern int stub_sysctl_decl_##x
#define SYSCTL_PROC(a, b, c, d, e, f, g, h, i) \
    static int (*stub_sysctl_##c)(struct sysctl_oid *, void *, int, struct sysctl_req *) __unused = (g)
static int stub_sysctl_out(struct sysctl_req *req, const void *p, size_t l)
{
    if (req != NULL && p != NULL) {
        size_t n = l < sizeof(req->out) ? l : sizeof(req->out) - 1u;
        memcpy(req->out, p, n);
        req->out[n] = '\0';
        req->out_len = l;
    }
    return 0;
}
#define SYSCTL_OUT(req, p, l) stub_sysctl_out((req), (p), (l))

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
#define KERN_INVALID_ARGUMENT 4
#define THREAD_NULL NULL
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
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

static lck_mtx_t ipa_bringup_lock;
static lck_mtx_t ipa_evt_lock;
static lck_mtx_t ipa_rx_q_lock;
static lck_mtx_t ipa_rx_flush_lock;

static bool fake_waffle = true;
static bool in_hard_isr = false;
static bool forbid_gsi_mmio = false;
static bool forbid_bringup_lock = false;
static uint64_t fake_now_ns = 1000000000ULL;
static unsigned live_mbufs;
static uint8_t delivered_seq[64];
static unsigned delivered_n;
static uint32_t gsi_regs[0x30000 / 4];
static unsigned gsi_mmio_accesses;
static uint8_t evt_mem[0x1000];
static uint8_t rx_xfer_mem[0x4000];
static uint8_t tx_xfer_mem[0x4000];
static uint8_t rx_pool_mem[64 * 0x840];
static uint8_t tx_pool_mem[128 * 0x840];
static uint8_t fake_ifp_obj[4];

/* Simulated GICv3 SPI controller */
static struct {
    bool attached;
    bool masked;
    bool pending;
    bool edge;
    uint32_t intid;
    void (*handler)(void *, uint32_t);
    void *ctx;
    uint64_t count;
    unsigned attach_calls;
    unsigned detach_calls;
    unsigned mask_calls;
    unsigned unmask_calls;
    bool fail_attach;
} sim_gic;

static unsigned thread_starts, wakeup_calls;

/* Lock-order + ISR-safety enforcement */
static void lck_mtx_lock(lck_mtx_t *m)
{
    assert(!in_hard_isr && "ISR must acquire ZERO locks");
    if (m == &ipa_bringup_lock) {
        assert(!forbid_bringup_lock && "IRQ worker must NEVER acquire ipa_bringup_lock");
    }
    assert(m->held == 0);
    assert(ipa_rx_q_lock.held == 0);
    if (m == &ipa_rx_flush_lock) {
        assert(ipa_bringup_lock.held == 0 && ipa_evt_lock.held == 0);
    }
    m->held = 1;
}
static int lck_mtx_try_lock(lck_mtx_t *m)
{
    assert(!in_hard_isr);
    if (m->held != 0) return 0;
    m->held = 1;
    return 1;
}
static void lck_mtx_unlock(lck_mtx_t *m)
{
    assert(!in_hard_isr);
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
{ (void)how; assert(off + len <= sizeof(m->data)); memcpy(m->data + off, src, len); return 0; }
static int mbuf_copydata(mbuf_t m, size_t off, size_t len, void *dst)
{ assert(off + len <= m->len); memcpy(dst, m->data + off, len); return 0; }
static void mbuf_freem(mbuf_t m) { assert(m != NULL && live_mbufs > 0); live_mbufs--; free(m); }
static void *mbuf_data(mbuf_t m) { return m->data; }
static size_t mbuf_pkthdr_len(mbuf_t m) { return m->len; }
static void mbuf_pkthdr_setrcvif(mbuf_t m, ifnet_t ifp) { m->rcvif = ifp; }
static void mbuf_pkthdr_setheader(mbuf_t m, void *h) { (void)m; (void)h; }
static mbuf_t mbuf_nextpkt(mbuf_t m) { return m->nextpkt; }
static void mbuf_setnextpkt(mbuf_t m, mbuf_t n) { m->nextpkt = n; }
static bool ipa_pdp_is_blocked(const struct ipa_pdp_ctx *ctx) { (void)ctx; return false; }
static void bpf_tap_in(ifnet_t ifp, uint32_t dlt, mbuf_t m, void *hdr, size_t hlen)
{ (void)ifp;(void)dlt;(void)m;(void)hdr;(void)hlen; assert(ipa_rx_flush_lock.held == 1); }
static errno_t ifnet_input(ifnet_t ifp, mbuf_t m, const struct ifnet_stat_increment_param *stats)
{
    (void)ifp; (void)stats;
    assert(ipa_evt_lock.held == 0 && ipa_bringup_lock.held == 0 && ipa_rx_q_lock.held == 0);
    assert(ipa_rx_flush_lock.held == 1);
    assert(delivered_n < sizeof(delivered_seq));
    delivered_seq[delivered_n++] = m->data[19];
    mbuf_freem(m);
    return 0;
}

static int kernel_map_dummy;
#define kernel_map (&kernel_map_dummy)
static bool annibale_platform_is_waffle(void) { return fake_waffle; }
static bool annibale_platform_is_annibale(void) { return !fake_waffle; }
static uint64_t mach_absolute_time(void) { return fake_now_ns; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static void clock_interval_to_deadline(uint32_t i, uint64_t s, uint64_t *d) { *d = fake_now_ns + (uint64_t)i * s; }
static void delay_for_interval(uint32_t i, uint64_t s) { fake_now_ns += (uint64_t)i * s; }
static uint32_t annibale_cmd_db_lookup(const char *n, const uint8_t **a, uint32_t *l) { (void)n;(void)a;(void)l; return 0; }
static uint32_t annibale_rpmh_bcm_kbps(const char *n, uint64_t k, uint32_t d) { (void)n;(void)k;(void)d; return 1; }
static int annibale_rpmh_ipa_icc_active(bool on) { (void)on; return 0; }
static bool annibale_rpmh_bcm_request(uint32_t c, const char *n, uint32_t x, uint32_t y, bool k)
{ (void)c;(void)n;(void)x;(void)y;(void)k; return true; }
static bool annibale_load_mdt_image(const char *n, uint32_t p, uint32_t f, uint64_t a, uint64_t s, uint32_t *i)
{ (void)n;(void)p;(void)f;(void)a;(void)s;(void)i; return true; }
static int64_t annibale_tz_pas_auth_reset_detail(uint32_t p, uint64_t *r, bool *t) { (void)p;(void)r;(void)t; return 0; }
static int64_t annibale_tz_pas_is_supported(uint32_t p, uint64_t *r) { (void)p; if (r) *r = 1; return 0; }
static uint8_t *annibale_read_fw_file(const char *n, uint64_t *s, uint64_t *a) { (void)n;(void)s;(void)a; return NULL; }
static bool annibale_fw_exists(const char *n) { (void)n; return false; }
static void kfree_data(void *p, size_t s) { (void)p;(void)s; }
static vm_offset_t ipa_gsi_vbase;
extern vm_offset_t ml_io_map(vm_offset_t p, vm_size_t s);
vm_offset_t ml_io_map(vm_offset_t p, vm_size_t s) { (void)p;(void)s; return 0; }
static vm_offset_t ml_io_map_unmappable(vm_offset_t p, vm_size_t s, unsigned f) { (void)p;(void)s;(void)f; return 0; }
static void ml_io_unmap(vm_offset_t a, vm_size_t s) { (void)a;(void)s; }
static uint64_t kvtophys(vm_offset_t va) { return (uint64_t)va; }
static int kmem_alloc_contig(void *m, vm_offset_t *v, vm_size_t s, vm_offset_t mask, int a, int b, int c, int d)
{ (void)m;(void)v;(void)s;(void)mask;(void)a;(void)b;(void)c;(void)d; return ENOMEM; }
static void kmem_free(void *m, vm_offset_t v, vm_size_t s) { (void)m;(void)v;(void)s; }

static bool boot_arg_waffle_ipa_set;
static uint32_t boot_arg_waffle_ipa_val;
static bool boot_arg_irq_set;
static uint32_t boot_arg_irq_val;
static bool boot_arg_modt_set;
static uint32_t boot_arg_modt_val;
static bool boot_arg_modc_set;
static uint32_t boot_arg_modc_val;
static bool PE_parse_boot_argn(const char *n, void *v, int l)
{
    if (l < (int)sizeof(uint32_t)) return false;
    if (!strcmp(n, "waffle_ipa") && boot_arg_waffle_ipa_set) { *(uint32_t *)v = boot_arg_waffle_ipa_val; return true; }
    if (!strcmp(n, "waffle_ipa_irq") && boot_arg_irq_set) { *(uint32_t *)v = boot_arg_irq_val; return true; }
    if (!strcmp(n, "waffle_ipa_modt") && boot_arg_modt_set) { *(uint32_t *)v = boot_arg_modt_val; return true; }
    if (!strcmp(n, "waffle_ipa_modc") && boot_arg_modc_set) { *(uint32_t *)v = boot_arg_modc_val; return true; }
    return false;
}

typedef int (*ipa_tx_mbuf_fn_t)(mbuf_t packet, size_t ip_len, uint8_t mux_id,
    uint8_t dad_out[16], bool *dad_valid_out);
static ipa_tx_mbuf_fn_t registered_tx_mbuf_fn;
static void annibale_ipa_set_tx_handler(int (*fn)(const uint8_t *, size_t), uint8_t mux)
{ (void)fn;(void)mux; registered_tx_mbuf_fn = NULL; }
static inline void annibale_ipa_set_tx_mbuf_handler(ipa_tx_mbuf_fn_t fn) { registered_tx_mbuf_fn = fn; }

extern void annibale_qrtr_fresh(void);
void annibale_qrtr_fresh(void) {}
extern int annibale_qrtr_publish(struct annibale_qrtr_port *p, uint32_t s, uint32_t v, uint32_t i);
int annibale_qrtr_publish(struct annibale_qrtr_port *p, uint32_t s, uint32_t v, uint32_t i)
{ (void)p;(void)s;(void)v;(void)i; return 0; }
extern void annibale_modem_smp2p_set_ipa_clk(bool v, bool e);
void annibale_modem_smp2p_set_ipa_clk(bool v, bool e) { (void)v;(void)e; }
static struct annibale_qrtr_ops annibale_qrtr;
extern void annibale_apps_smmu_lock(void);
void annibale_apps_smmu_lock(void) {}
extern void annibale_apps_smmu_unlock(void);
void annibale_apps_smmu_unlock(void) {}
extern bool annibale_camera_smmu_bank_retained(unsigned b);
bool annibale_camera_smmu_bank_retained(unsigned b) { (void)b; return false; }
static int sysctl_io_number(struct sysctl_req *r, int v, size_t s, void *o, int *c)
{ (void)r;(void)v;(void)s;(void)o;(void)c; return 0; }
static void ipa_start(ifnet_t i) { (void)i; }
static errno_t ipa_demux(ifnet_t i, mbuf_t m, char *h, protocol_family_t *p) { (void)i;(void)m;(void)h;(void)p; return 0; }
static errno_t ipa_add_proto(ifnet_t i, protocol_family_t p, const void *d, u_int32_t c) { (void)i;(void)p;(void)d;(void)c; return 0; }
static errno_t ipa_del_proto(ifnet_t i, protocol_family_t p) { (void)i;(void)p; return 0; }
static errno_t ipa_framer(ifnet_t i, mbuf_t *m, const void *d, void *l, uint32_t t, u_int32_t *p, u_int32_t *q)
{ (void)i;(void)m;(void)d;(void)l;(void)t;(void)p;(void)q; return 0; }
static errno_t ipa_ioctl(ifnet_t i, unsigned long c, void *d) { (void)i;(void)c;(void)d; return 0; }
static errno_t ipa_attach_proto(ifnet_t i, protocol_family_t p) { (void)i;(void)p; return 0; }
static errno_t proto_register_plumber(protocol_family_t p, uint32_t f, errno_t (*fn)(ifnet_t, protocol_family_t), void *u)
{ (void)p;(void)f;(void)fn;(void)u; return 0; }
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

static thread_t current_thread(void) { return (thread_t)(uintptr_t)0x1; }
static void thread_wakeup(event_t ev) { (void)ev; wakeup_calls++; }
static void assert_wait_timeout(event_t ev, int mode, uint32_t iv, uint64_t scale)
{ (void)ev;(void)mode;(void)iv;(void)scale; }
static void clear_wait(thread_t th, int res) { (void)th;(void)res; }
static void thread_block(void *cont) { (void)cont; }
static kern_return_t kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *out)
{ (void)fn;(void)arg; thread_starts++; *out = (thread_t)(uintptr_t)0x2; return KERN_SUCCESS; }
static void thread_deallocate(thread_t th) { (void)th; }
static void thread_terminate(thread_t th) { (void)th; }

/* Simulated GICv3 SPI APIs matching osfmk/arm64/gic_v3_irq.c */
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern uint64_t gic_v3_spi_count(uint32_t intid);
extern bool gic_v3_spi_state(uint32_t intid, unsigned *enabled, unsigned *pending);
extern int gic_v3_spi_route_report(uint32_t intid, const char *label, char *text, unsigned size);
extern void thread_set_thread_name(thread_t thread, const char *name);

void thread_set_thread_name(thread_t thread, const char *name) { (void)thread;(void)name; }
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context)
{
    sim_gic.attach_calls++;
    if (sim_gic.fail_attach) return KERN_INVALID_ARGUMENT;
    assert(intid == 464u && !edge && handler != NULL);
    assert(!sim_gic.attached);
    sim_gic.attached = true;
    sim_gic.intid = intid;
    sim_gic.edge = edge;
    sim_gic.handler = handler;
    sim_gic.ctx = context;
    sim_gic.masked = false; /* mirrors gic_v3_spi_attach() unmask at end */
    return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid)
{
    assert(intid == 464u);
    sim_gic.mask_calls++;
    sim_gic.masked = true;
}
void gic_v3_spi_unmask(uint32_t intid)
{
    assert(intid == 464u && sim_gic.attached);
    sim_gic.unmask_calls++;
    sim_gic.masked = false;
}
void gic_v3_spi_detach(uint32_t intid)
{
    assert(intid == 464u);
    sim_gic.detach_calls++;
    sim_gic.masked = true;
    sim_gic.pending = false;
    sim_gic.attached = false;
    sim_gic.handler = NULL;
}
uint64_t gic_v3_spi_count(uint32_t intid) { return (sim_gic.attached && sim_gic.intid == intid) ? sim_gic.count : 0u; }
bool gic_v3_spi_state(uint32_t intid, unsigned *enabled, unsigned *pending)
{
    if (intid != 464u) return false;
    *enabled = (sim_gic.attached && !sim_gic.masked) ? 1u : 0u;
    *pending = sim_gic.pending ? 1u : 0u;
    return true;
}
int gic_v3_spi_route_report(uint32_t intid, const char *label, char *text, unsigned size)
{
    return snprintf(text, size, "%s(intid=%u,cpu0)", label, intid);
}

/* Public prototypes from annibale_ipa.c */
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
#include "annibale_waffle_ipa.inc"

static void gsi_recompute_type_irq(void)
{
    uint32_t ieob_eff = gsi_regs[GSI_REG_SRC_IEOB_IRQ / 4] & gsi_regs[GSI_REG_SRC_IEOB_IRQ_MSK / 4];
    if (ieob_eff != 0u) {
        gsi_regs[GSI_REG_CNTXT_TYPE_IRQ / 4] |= GSI_TYPE_IRQ_IEOB;
    } else {
        gsi_regs[GSI_REG_CNTXT_TYPE_IRQ / 4] &= ~GSI_TYPE_IRQ_IEOB;
    }
    sim_gic.pending = (gsi_regs[GSI_REG_CNTXT_TYPE_IRQ / 4] & gsi_regs[GSI_REG_CNTXT_TYPE_IRQ_MSK / 4]) != 0u;
}

uint32_t ipa_gsi_host_rd(uint32_t off)
{
    assert(!in_hard_isr && "ISR must perform ZERO GSI MMIO");
    assert(!forbid_gsi_mmio && "Must not touch unclocked GSI MMIO");
    assert(off >= GSI_EE0_MIN_OFF && (off & 3u) == 0 && off < sizeof(gsi_regs));
    gsi_mmio_accesses++;
    return gsi_regs[off / 4];
}

void ipa_gsi_host_wr(uint32_t off, uint32_t v)
{
    assert(!in_hard_isr && "ISR must perform ZERO GSI MMIO");
    assert(!forbid_gsi_mmio && "Must not touch unclocked GSI MMIO");
    assert(off >= GSI_EE0_MIN_OFF && (off & 3u) == 0 && off < sizeof(gsi_regs));
    gsi_mmio_accesses++;
    if (off == GSI_REG_SRC_IEOB_IRQ_CLR) {
        gsi_regs[GSI_REG_SRC_IEOB_IRQ / 4] &= ~v;
        gsi_recompute_type_irq();
        return;
    }
    if (off == GSI_REG_CH_CMD) {
        uint8_t op = (uint8_t)(v >> 24), ch = (uint8_t)(v & 0xff);
        uint32_t *c0 = &gsi_regs[GSI_REG_CH_CNTXT_0(ch) / 4];
        uint32_t st = op == GSI_CMD_STOP ? GSI_STATE_STOPPED :
                      op == GSI_CMD_RESET ? GSI_STATE_ALLOCATED :
                      op == GSI_CMD_DE_ALLOC ? GSI_STATE_NOT_ALLOCATED :
                      ((*c0 >> GSI_CHSTATE_SHIFT) & GSI_CHSTATE_MASK);
        *c0 = (*c0 & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) | (st << GSI_CHSTATE_SHIFT);
    } else if (off == GSI_REG_EV_CH_CMD) {
        uint8_t op = (uint8_t)(v >> 24), ev = (uint8_t)(v & 0xff);
        uint32_t *e0 = &gsi_regs[GSI_REG_EV_CNTXT_0(ev) / 4];
        uint32_t st = op == GSI_CMD_RESET ? GSI_STATE_ALLOCATED :
                      op == GSI_CMD_DE_ALLOC ? GSI_STATE_NOT_ALLOCATED :
                      ((*e0 >> GSI_CHSTATE_SHIFT) & GSI_CHSTATE_MASK);
        *e0 = (*e0 & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) | (st << GSI_CHSTATE_SHIFT);
    }
    gsi_regs[off / 4] = v;
    if (off == GSI_REG_SRC_IEOB_IRQ_MSK || off == GSI_REG_CNTXT_TYPE_IRQ_MSK) {
        gsi_recompute_type_irq();
    }
}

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

static void assert_ieob_ev0(void)
{
    gsi_regs[GSI_REG_SRC_IEOB_IRQ / 4] |= (1u << IPA_GSI_WAN_EVT_RING);
    gsi_recompute_type_irq();
}

static void fire_spi464(void)
{
    assert(sim_gic.attached && sim_gic.handler != NULL);
    sim_gic.count++;
    in_hard_isr = true;
    sim_gic.handler(sim_gic.ctx, sim_gic.intid);
    in_hard_isr = false;
}

static void push_evt(uint64_t xfer_ptr, uint16_t len, uint8_t code, uint8_t chid)
{
    uint8_t *e = evt_mem + evt_prod_off;
    memcpy(e + 0, &xfer_ptr, 8);
    memcpy(e + 8, &len, 2);
    e[11] = code; e[14] = 0x2u; e[15] = chid;
    evt_prod_off = (evt_prod_off + IPA_RX_ELEM) % sizeof(evt_mem);
    set_evt_boundary(TEST_EVT_PA + evt_prod_off);
    assert_ieob_ev0();
}

static void write_rx_pkt(uint8_t *dst, size_t *out_len, uint8_t seq)
{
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

static void reset_all(void)
{
    memset(gsi_regs, 0, sizeof(gsi_regs));
    memset(evt_mem, 0, sizeof(evt_mem));
    memset(rx_xfer_mem, 0, sizeof(rx_xfer_mem));
    memset(tx_xfer_mem, 0, sizeof(tx_xfer_mem));
    memset(rx_pool_mem, 0, sizeof(rx_pool_mem));
    memset(tx_pool_mem, 0, sizeof(tx_pool_mem));
    memset(&sim_gic, 0, sizeof(sim_gic));
    memset(&waffle_ipa_irq, 0, sizeof(waffle_ipa_irq));
    waffle_ipa_irq.cfg_enabled = true;
    waffle_ipa_irq.modt = 0u;
    waffle_ipa_irq.modc = 1u;
    evt_prod_off = 0;
    delivered_n = 0;
    thread_starts = 0;
    wakeup_calls = 0;
    gsi_mmio_accesses = 0;
    forbid_gsi_mmio = false;
    forbid_bringup_lock = false;
    in_hard_isr = false;
    fake_now_ns = 1000000000ULL;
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
    __atomic_store_n(&ipa_power_started, true, __ATOMIC_RELEASE);
    __atomic_store_n(&ipa_gsi_dma_active, true, __ATOMIC_RELEASE);
    __atomic_store_n(&ipa_data_is_ready, true, __ATOMIC_RELEASE);
    ipa_data_requested = true;
    ipa_hold_active = false;
    ipa_bringup_state.stage = IPA_BRINGUP_READY;
    ipa_dpm_client.opened = true;
    ipa_qmi_ctx.modem_srv_present = true;
}

static void test_napi_rx_cycle_and_ieob_clr(void)
{
    reset_all();
    waffle_ipa_irq_start();
    assert(waffle_ipa_irq_active());
    assert(sim_gic.attached && sim_gic.intid == 464u && !sim_gic.edge && sim_gic.masked);
    assert(thread_starts == 1u);
    assert(gsi_regs[GSI_REG_EV_CNTXT_8(0) / 4] == 0x00010000u);
    assert(gsi_regs[GSI_REG_SRC_IEOB_IRQ_MSK / 4] == 1u);
    assert(gsi_regs[GSI_REG_CNTXT_TYPE_IRQ_MSK / 4] == GSI_TYPE_IRQ_IEOB);

    /* Worker never touches ipa_bringup_lock! */
    forbid_bringup_lock = true;
    uint64_t gen0 = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
    assert(waffle_ipa_irq_arm());
    assert(!sim_gic.masked && waffle_ipa_irq.state == WAFFLE_IPA_IRQ_ARMED);

    /* Deliver an RX completion, assert IEOB, fire SPI 464 ISR. */
    size_t rlen = 0;
    write_rx_pkt(rx_pool_mem + 0u * IPA_RX_BUF_STRIDE, &rlen, 55u);
    push_evt(TEST_RX_PA + 0u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);
    unsigned mmio_before_isr = gsi_mmio_accesses;
    fire_spi464();
    assert(gsi_mmio_accesses == mmio_before_isr && "ISR must touch ZERO GSI MMIO");
    assert(sim_gic.masked && waffle_ipa_irq.state == WAFFLE_IPA_IRQ_DISARMED);
    assert(waffle_ipa_irq.hard_cnt == 1u && waffle_ipa_irq.fired == 1u);

    bool was_irq = waffle_ipa_irq_disarm();
    assert(was_irq);
    assert(waffle_ipa_irq_drain_once(was_irq, gen0));
    assert(delivered_n == 1u && delivered_seq[0] == 55u && live_mbufs == 0u);
    assert(waffle_ipa_irq.spurious_cnt == 0u && waffle_ipa_irq.unarmed_cnt == 0u);

    /* First re-arm sees SRC_IEOB_IRQ still latched -> W1C clears it and returns false for re-drain check. */
    assert(!waffle_ipa_irq_arm());
    assert((gsi_regs[GSI_REG_SRC_IEOB_IRQ / 4] & 1u) == 0u && !sim_gic.pending);
    /* Second re-arm sees clear line and unmasks SPI 464. */
    assert(waffle_ipa_irq_arm());
    assert(!sim_gic.masked && waffle_ipa_irq.state == WAFFLE_IPA_IRQ_ARMED);
    forbid_bringup_lock = false;
}

static void test_disarming_race_no_unarmed_count(void)
{
    reset_all();
    waffle_ipa_irq_start();
    assert(waffle_ipa_irq_arm());
    /* Simulate worker CAS ARMED -> DISARMING racing with ISR on another CPU. */
    __atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMING, __ATOMIC_RELEASE);
    fire_spi464();
    assert(sim_gic.masked);
    assert(waffle_ipa_irq.unarmed_cnt == 0u);
    assert(waffle_ipa_irq.unarmed_streak == 0u);
    assert(!waffle_ipa_irq.storm_fallback);
}

static void test_tx_only_and_inline_reclaim_not_spurious(void)
{
    reset_all();
    waffle_ipa_irq_start();
    forbid_bringup_lock = true;

    /* Submit one TX packet, arm IRQ, complete TX ONLY (no RX events!). */
    uint8_t tx_frame[24] = { 0, 1, 0, 20, 0x45 };
    assert(ipa_gsi_tx_submit(tx_frame, sizeof(tx_frame)) == 0);
    assert(ipa_tx_ring.inflight == 1u);

    uint64_t gen0 = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
    assert(waffle_ipa_irq_arm());
    push_evt(TEST_TX_PA + 0u * IPA_TX_ELEM, 24u, IPA_GSI_EVT_EOT, IPA_GSI_WAN_TX_CH);
    fire_spi464();
    bool was_irq = waffle_ipa_irq_disarm();
    assert(was_irq);
    assert(waffle_ipa_irq_drain_once(was_irq, gen0));
    assert(ipa_tx_ring.inflight == 0u);
    assert(waffle_ipa_irq.spurious_cnt == 0u && waffle_ipa_irq.spurious_streak == 0u);

    /* Clear IEOB and re-arm. */
    assert(!waffle_ipa_irq_arm());
    assert(waffle_ipa_irq_arm());

    /* Now fill TX ring (2 slots), assert TX completion + fire ISR, then let inline TX reclaim steal the event BEFORE worker drains! */
    mbuf_t m = NULL;
    unsigned chunks = 1;
    assert(mbuf_allocpacket(MBUF_DONTWAIT, 20u, &chunks, &m) == 0);
    m->data[0] = 0x45;
    assert(ipa_gsi_tx_submit_mbuf(m, 20u, 1u, NULL, NULL) == 0);
    assert(ipa_gsi_tx_submit_mbuf(m, 20u, 1u, NULL, NULL) == 0);
    assert(ipa_tx_ring.inflight == 2u);

    uint64_t gen_before = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
    push_evt(TEST_TX_PA + 1u * IPA_TX_ELEM, 24u, IPA_GSI_EVT_EOT, IPA_GSI_WAN_TX_CH);
    fire_spi464();
    /* Inline TX reclaim runs while worker is waking up, stealing the TX completion event. */
    assert(ipa_gsi_tx_submit_mbuf(m, 20u, 1u, NULL, NULL) == 0);
    assert(__atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE) == gen_before + 1u);
    /* Worker drains empty ring -> must NOT count as spurious because inline_reclaim_gen changed! */
    was_irq = waffle_ipa_irq_disarm();
    assert(was_irq);
    assert(!waffle_ipa_irq_drain_once(was_irq, gen_before));
    assert(waffle_ipa_irq.spurious_cnt == 0u && waffle_ipa_irq.spurious_streak == 0u);
    assert(!waffle_ipa_irq.storm_fallback);
    mbuf_freem(m);
    forbid_bringup_lock = false;
}

static void test_storm_guard_and_polling_fallback(void)
{
    reset_all();
    waffle_ipa_irq_start();
    forbid_bringup_lock = true;

    /* 31 empty IRQs within 50 ms must NOT trip storm fallback. */
    for (unsigned i = 0; i < 31u; i++) {
        uint64_t gen = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
        assert(waffle_ipa_irq_arm());
        fire_spi464();
        assert(waffle_ipa_irq_disarm());
        assert(!waffle_ipa_irq_drain_once(true, gen));
        fake_now_ns += 1ULL * NSEC_PER_MSEC;
    }
    assert(!waffle_ipa_irq.storm_fallback && waffle_ipa_irq_active());
    assert(waffle_ipa_irq.spurious_streak == 31u);

    /* Advancing past the 100 ms window resets the streak. */
    fake_now_ns += 120ULL * NSEC_PER_MSEC;
    {
        uint64_t gen = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
        assert(waffle_ipa_irq_arm());
        fire_spi464();
        assert(waffle_ipa_irq_disarm());
        assert(!waffle_ipa_irq_drain_once(true, gen));
        assert(waffle_ipa_irq.spurious_streak == 1u && !waffle_ipa_irq.storm_fallback);
    }

    /* 31 more empty IRQs within the new 100 ms window (total 32) MUST trip storm fallback. */
    for (unsigned i = 0; i < 31u; i++) {
        fake_now_ns += 1ULL * NSEC_PER_MSEC;
        uint64_t gen = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
        assert(waffle_ipa_irq_arm());
        fire_spi464();
        assert(waffle_ipa_irq_disarm());
        assert(!waffle_ipa_irq_drain_once(true, gen));
    }
    assert(waffle_ipa_irq.storm_fallback && !waffle_ipa_irq_active());
    assert(!sim_gic.attached && sim_gic.detach_calls == 1u);
    assert(gsi_regs[GSI_REG_CNTXT_TYPE_IRQ_MSK / 4] == 0u);
    assert(gsi_regs[GSI_REG_SRC_IEOB_IRQ_MSK / 4] == 0u);
    assert(!waffle_ipa_irq.hw_enabled);
    forbid_bringup_lock = false;

    /* annibale_ipa_modem_step() seamlessly resumes polling after storm fallback! */
    size_t rlen = 0;
    write_rx_pkt(rx_pool_mem + 0u * IPA_RX_BUF_STRIDE, &rlen, 88u);
    push_evt(TEST_RX_PA + 0u * IPA_RX_ELEM, (uint16_t)rlen, IPA_GSI_EVT_EOT, IPA_GSI_WAN_RX_CH);
    annibale_ipa_modem_step();
    assert(delivered_n == 1u && delivered_seq[0] == 88u && live_mbufs == 0u);

    /* Unarmed ISR storm (32 DISARMED firings) also latches storm_fallback -> detaches SPI 464. */
    reset_all();
    waffle_ipa_irq_start();
    assert(waffle_ipa_irq.state == WAFFLE_IPA_IRQ_DISARMED);
    for (unsigned i = 0; i < 32u; i++) {
        fire_spi464();
    }
    assert(waffle_ipa_irq.unarmed_cnt == 32u && waffle_ipa_irq.storm_fallback);
    assert(!waffle_ipa_irq_active());
    forbid_bringup_lock = true;
    (void)waffle_ipa_irq_drain_once(false, 0u);
    forbid_bringup_lock = false;
    assert(!sim_gic.attached && sim_gic.detach_calls == 1u);
}

static void test_teardown_ssr_and_return_quiesce(void)
{
    reset_all();
    waffle_ipa_irq_start();
    assert(waffle_ipa_irq_active() && thread_starts == 1u && sim_gic.attach_calls == 1u);

    /* SSR teardown stops IRQ, detaches SPI 464, silences GSI masks. */
    lck_mtx_lock(&ipa_bringup_lock);
    ipa_data_gsi_teardown(false);
    lck_mtx_unlock(&ipa_bringup_lock);
    assert(!waffle_ipa_irq_active() && !sim_gic.attached && sim_gic.detach_calls == 1u);
    assert(!waffle_ipa_irq.hw_enabled);
    assert(gsi_regs[GSI_REG_CNTXT_TYPE_IRQ_MSK / 4] == 0u);
    assert(gsi_regs[GSI_REG_SRC_IEOB_IRQ_MSK / 4] == 0u);

    /* Re-start across SSR reuses the single worker thread (zero thread leaks!). */
    __atomic_store_n(&ipa_data_is_ready, true, __ATOMIC_RELEASE);
    waffle_ipa_irq_start();
    assert(waffle_ipa_irq_active() && thread_starts == 1u && sim_gic.attach_calls == 2u);

    /* Panic/loader_return quiesce with ipa_power_started=true silences GSI & masks SPI 464. */
    assert(waffle_ipa_irq.hw_enabled);
    bool safe1 = annibale_ipa_return_quiesce();
    assert(!safe1 && sim_gic.masked && !waffle_ipa_irq.hw_enabled);
    assert(gsi_regs[GSI_REG_CNTXT_TYPE_IRQ_MSK / 4] == 0u);
    assert(gsi_regs[GSI_REG_SRC_IEOB_IRQ_MSK / 4] == 0u);

    /* Panic/loader_return quiesce with ipa_power_started=false MUST NOT touch GSI MMIO. */
    __atomic_store_n(&ipa_power_started, false, __ATOMIC_RELEASE);
    __atomic_store_n(&ipa_gsi_dma_active, false, __ATOMIC_RELEASE);
    __atomic_store_n(&waffle_ipa_irq.hw_enabled, true, __ATOMIC_RELEASE); /* even if stale */
    forbid_gsi_mmio = true;
    unsigned mmio_before = gsi_mmio_accesses;
    bool safe2 = annibale_ipa_return_quiesce();
    forbid_gsi_mmio = false;
    assert(safe2 && gsi_mmio_accesses == mmio_before);
}

static void test_boot_args_and_sysctls(void)
{
    /* Default moderation on waffle when boot-args are absent: modt=4 (125 us), modc=16. */
    reset_all();
    boot_arg_waffle_ipa_set = true; boot_arg_waffle_ipa_val = 0u;
    waffle_ipa_init();
    assert(waffle_ipa_irq.cfg_enabled && waffle_ipa_irq.modt == 4u && waffle_ipa_irq.modc == 16u);

    reset_all();
    boot_arg_waffle_ipa_set = true; boot_arg_waffle_ipa_val = 0u;
    boot_arg_irq_set = true; boot_arg_irq_val = 0u;
    boot_arg_modt_set = true; boot_arg_modt_val = 4u;
    boot_arg_modc_set = true; boot_arg_modc_val = 8u;
    waffle_ipa_init();
    assert(!waffle_ipa_irq.cfg_enabled && waffle_ipa_irq.modt == 4u && waffle_ipa_irq.modc == 8u);
    waffle_ipa_irq_start();
    assert(!waffle_ipa_irq_active() && sim_gic.attach_calls == 0u);

    /* Verify both status and irq_stats sysctls format cleanly. */
    struct sysctl_req req = { 0 };
    assert(annibale_waffle_ipa_status_sysctl(NULL, NULL, 0, &req) == 0);
    assert(strstr(req.out, "intid=464") != NULL);
    memset(&req, 0, sizeof(req));
    assert(annibale_waffle_ipa_irq_stats_sysctl(NULL, NULL, 0, &req) == 0);
    assert(strstr(req.out, "intid=464") != NULL && strstr(req.out, "mod=4/8") != NULL);
    (void)registered_tx_mbuf_fn;
}

int main(void)
{
    test_napi_rx_cycle_and_ieob_clr();
    test_disarming_race_no_unarmed_count();
    test_tx_only_and_inline_reclaim_not_spurious();
    test_storm_guard_and_polling_fallback();
    test_teardown_ssr_and_return_quiesce();
    test_boot_args_and_sysctls();
    printf("PASS: waffle GSI IRQ (INTID 464) NAPI cycle, DISARMING race, TX-only/inline-reclaim accounting, storm fallback, SSR reuse, return_quiesce & sysctls\n");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test_waffle_ipa_irq.c"
    exe = source.with_suffix("")
    ipa_c = (source_dir / "annibale_ipa.c").read_text()
    rx_start = ipa_c.index("#ifdef KERNEL\n/*\n * Shared per-PDP FIFO RX queue")
    rx_end = ipa_c.index("/* Encapsulate an outgoing raw IPv4/IPv6 packet")
    source.write_text(HARNESS.replace("/*__IPA_RX_CODE__*/", ipa_c[rx_start:rx_end]))
    subprocess.run(["clang", "-std=gnu11", "-DKERNEL", "-Wall", "-Wextra", "-Werror",
                    "-Wmissing-prototypes", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", str(source_dir),
                    str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
