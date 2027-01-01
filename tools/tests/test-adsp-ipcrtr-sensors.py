#!/usr/bin/env python3
"""Host ASan+UBSan tests for annibale_adsp_ipcrtr.inc, annibale_sensors_scan.inc, and annibale_sensors_ssc.inc."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INTENTS_INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_adsp_intents.inc"
IPCRTR_INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_adsp_ipcrtr.inc"
SCAN_INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_sensors_scan.inc"
SSC_INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_sensors_ssc.inc"
TIMEBASE_H = ROOT / "xnu/files/osfmk/arm/annibale_mach_timebase.h"
SENSORS_H = ROOT / "xnu/files/bsd/sys/annibale_sensors.h"
SENSORS_C = ROOT / "xnu/files/bsd/dev/annibale/annibale_sensors.c"
SPU_CPP = ROOT / "xnu/files/iokit/Kernel/AnnibaleSPU.cpp"

HARNESS = r"""
#include <assert.h>
#include <pthread.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLINK_INTENT        5u
#define GLINK_RX_INTENT_REQ 7u
#define GLINK_TX_DATA       9u
#define GLINK_TX_DATA_CONT  12u
#define Z_WAITOK            0
#define Z_ZERO              1
#define kalloc_type(T, fl)  ((T *)calloc(1, sizeof(T)))
#define kfree_type(T, p)    free(p)
#define bzero(p, n)         memset((p), 0, (n))
#ifndef __unused
#define __unused            __attribute__((unused))
#endif

static void *kalloc_data(size_t n, int flags) { (void)flags; return malloc(n); }
static void kfree_data(void *p, size_t n) { (void)n; free(p); }
static uint64_t clock_ticks = 12345678ULL;
static uint64_t mach_absolute_time(void) { return clock_ticks; }
/* Inject the production ARM64E timebase helper, using the actual PE
 * field values from the platform patch rather than a second algorithm. */
#ifndef SSC_CLOCK_NATIVE_ONLY
#define ANNIBALE_ARM64E_USERLAND 1
#endif
static struct { uint32_t dec_clock_rate_hz, timebase_frequency_hz; }
    gPEClockFrequencyInfo = {19200000, 19200000};
__TIMEBASE_H__

typedef int lck_mtx_t;
static lck_mtx_t sensors_lck;
/* Most hardware mocks are single-threaded. For the observation snapshot
 * concurrency fixture, use a real pthread mutex for the production lock. */
static pthread_mutex_t sensors_host_lock = PTHREAD_MUTEX_INITIALIZER;
static bool sensors_host_lock_enabled;
static void lck_mtx_lock(lck_mtx_t *l) {
    if(l==&sensors_lck&&sensors_host_lock_enabled)assert(!pthread_mutex_lock(&sensors_host_lock));
}
static void lck_mtx_unlock(lck_mtx_t *l) {
    if(l==&sensors_lck&&sensors_host_lock_enabled)assert(!pthread_mutex_unlock(&sensors_host_lock));
}
static void say(const char *fmt, ...) { (void)fmt; }

__SENSORS_H__
_Static_assert(sizeof(struct annibale_sensor_sample) == 32, "original ALS/prox sample ABI");
_Static_assert(sizeof(struct annibale_sensors_state) == 64, "original state ABI");
_Static_assert(sizeof(struct annibale_accel_snapshot_v1) == 32, "accelerometer snapshot ABI");
_Static_assert(sizeof(struct annibale_motion_snapshot_v2) == 48, "timed snapshot ABI");
_Static_assert(ANNIBALE_SENSORS_GET_ACCEL_V2 != ANNIBALE_SENSORS_GET_ACCEL_V1, "distinct ioctl");
_Static_assert(ANNIBALE_SENSORS_GET_MAG_V2 != ANNIBALE_SENSORS_GET_MAG_V1, "distinct mag ioctl");
static struct annibale_sensors_state sensor_state;
static bool waffle;
static uint32_t waffle_sensors_ext = 1u;

/* ---- annibale_qrtr mock for annibale_sensors_ssc.inc ---- */
struct annibale_qrtr_port { int id; };
typedef void (*annibale_qrtr_receive_t)(void *, uint32_t, uint32_t, const void *, size_t);
typedef void (*annibale_qrtr_server_t)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
struct annibale_qrtr_ops {
    struct annibale_qrtr_port *(*open)(annibale_qrtr_receive_t, annibale_qrtr_server_t, void *);
    int (*send)(struct annibale_qrtr_port *, uint32_t, uint32_t, const void *, size_t);
    int (*lookup)(struct annibale_qrtr_port *, uint32_t, uint32_t, uint32_t);
    void (*close)(struct annibale_qrtr_port *);
};

static struct annibale_qrtr_port g_mock_port = { 1 };
static uint32_t g_qrtr_tx_count = 0;
static uint8_t g_qrtr_tx_pkts[32][256];
static size_t g_qrtr_tx_lens[32];
static uint32_t g_qrtr_tx_nodes[32], g_qrtr_tx_ports[32];
static uint32_t g_qrtr_lookup_svc = 0, g_qrtr_fresh_calls = 0;
void annibale_qrtr_fresh(void) { g_qrtr_fresh_calls++; }

static struct annibale_qrtr_port *mock_open(annibale_qrtr_receive_t rx, annibale_qrtr_server_t srv, void *ctx) {
    (void)rx; (void)srv; (void)ctx;
    return &g_mock_port;
}
static unsigned send_attempts, fail_attempt;
static int send_failure;
static void (*on_send_failure)(void);

static int mock_send(struct annibale_qrtr_port *p, uint32_t node, uint32_t port, const void *data, size_t len) {
    (void)p;
    if (++send_attempts == fail_attempt) {
        if (on_send_failure) {
            on_send_failure();
        }
        return send_failure;
    }
    assert(g_qrtr_tx_count < 32 && len <= 256);
    memcpy(g_qrtr_tx_pkts[g_qrtr_tx_count], data, len);
    g_qrtr_tx_lens[g_qrtr_tx_count] = len;
    g_qrtr_tx_nodes[g_qrtr_tx_count] = node;
    g_qrtr_tx_ports[g_qrtr_tx_count] = port;
    g_qrtr_tx_count++;
    return 0;
}
static int mock_lookup(struct annibale_qrtr_port *p, uint32_t svc, uint32_t ver, uint32_t inst) {
    (void)p; (void)ver; (void)inst;
    g_qrtr_lookup_svc = svc;
    return 0;
}
static void mock_close(struct annibale_qrtr_port *p) { (void)p; }
static const struct annibale_qrtr_ops annibale_qrtr = { mock_open, mock_send, mock_lookup, mock_close };

/* ---- annibale_adsp_intents.inc + annibale_adsp_ipcrtr.inc mocks ---- */
static lck_mtx_t glink_intent_lock;
struct glink_remote_intent {
    struct glink_remote_intent *next;
    uint32_t id, size;
    bool free;
};
struct glink_intent_pool {
    struct glink_remote_intent *head;
};
static bool adsp_hw_up = true;
static uint32_t glink_our_q = 0x1000u;
static uint32_t glink_our_q_size = 0x4000u;
static uint32_t glink_tx_write_pos = 0;
static uint32_t g_open_calls = 0, g_poll_rx_calls = 0, g_intent_req_calls = 0;
static uint32_t g_intent_sizes[16], g_intent_count = 0;
static uint8_t g_last_tx[256];
static uint32_t g_last_tx_len = 0;
static bool g_q_write_ok = true;

static bool glink_q_write(uint32_t q_off, uint32_t q_sz, uint32_t *write_at, const void *buf, uint32_t len) {
    (void)q_off; (void)q_sz; (void)write_at;
    if (!g_q_write_ok) return false;
    if (len == 16) {
        const uint32_t *w = (const uint32_t *)buf;
        if ((w[0] & 0xffffu) == GLINK_INTENT && g_intent_count < 16) g_intent_sizes[g_intent_count++] = w[2];
    }
    if (len <= sizeof(g_last_tx)) { memcpy(g_last_tx, buf, len); g_last_tx_len = len; }
    return true;
}
static void glink_send_cmd2(uint16_t cmd, uint16_t p1, uint32_t p2) {
    (void)p1; (void)p2;
    if (cmd == GLINK_RX_INTENT_REQ) g_intent_req_calls++;
}
static void glink_send_open(uint16_t cid, const char *name) {
    assert(cid == 4u && strcmp(name, "IPCRTR") == 0);
    g_open_calls++;
}
static uint64_t now_us(void) { return 0; }
static void sleep_us(uint32_t us) { (void)us; }
static void glink_poll_rx(void) { g_poll_rx_calls++; }
static uint8_t g_smem[0x4000];
#define SMEM_SIZE sizeof(g_smem)
static volatile uint8_t *smem_base = g_smem;
static bool __unused smem_peek(uint32_t off, void *dst, uint32_t len) {
    assert(off + len <= sizeof(g_smem));
    memcpy(dst, g_smem + off, len);
    return true;
}
static bool mock_display_off;
bool annibale_display_is_off(void) { return mock_display_off; }
void annibale_qrtr_attach_node(uint32_t peer_node, int (*send)(const void *, uint32_t)) {
    (void)peer_node; (void)send;
}
void annibale_qrtr_input(const void *data, uint32_t length) { (void)data; (void)length; }

__INTENTS_INC__
__IPCRTR_INC__
__SCAN_FORBIDDEN__
__ENV_CHANNELS__
static uintptr_t tlmm_base;
static int hw_i2c_mode;
static bool hw_refused, front_online, back_online;
static bool front_ok, back_ok;
#define TLMM_GPIO_IN_OUT(pin) (pin)
#define rd(addr) ((void)(addr), 1u)
#define sns_bring_up(...) false
#define sns_read_regs(sda, scl, addr, reg16, reg, raw, len) env_read_regs(addr, raw, len)
static bool env_read_regs(unsigned addr, uint8_t *raw, size_t len) {
    memset(raw, 0, len);
    if (addr == ANNIBALE_GLS6151_I2C_ADDR) {
        assert(len == 6);
        raw[0] = 7;
        raw[2] = 64;
        return front_ok;
    }
    assert(addr == ANNIBALE_STK6A2X_I2C_ADDR && len == 2);
    raw[1] = 100;
    return back_ok;
}
__ENV_POLL__
struct sysctl_oid;
struct sysctl_req { int *newptr; };
static int sysctl_io_number(struct sysctl_req *req, int old, size_t size, int *out, void *changed) {
    (void)changed;
    assert(size == sizeof(int));
    *out = req->newptr ? *req->newptr : old;
    return 0;
}
static uint32_t gyro_diag_enabled;
static uint32_t mag_diag_enabled;
__SSC_INC__
__SYSCTL_ALS__

static void replace_service_during_send(void)
{
    ssc_qrtr_server(NULL, false, QMI_SVC_SNS_CLIENT, 1, 0, 5, 20);
    ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1, 0, 5, 20);
}

static uint32_t accel_diag_enabled;
static int mock_euid;
static int kauth_cred_get(void) { return mock_euid; }
static int suser(int uid, void *ignored) { (void)ignored; return uid != 0 ? EPERM : 0; }
static uint64_t g_mock_spu_id;
static uint64_t g_mock_spu_ev_id;
static uint32_t g_mock_spu_ev_len;
static int annibale_spu_set_virtual_id(uint64_t value) { g_mock_spu_id = value; return 0; }
static int annibale_spu_post_event(uint64_t registry_id, const void *data, uint32_t length)
{
    (void)data;
    g_mock_spu_ev_id = registry_id;
    g_mock_spu_ev_len = length;
    return 0;
}

static int accel_ioctl(unsigned long cmd, void *data)
{
    switch (cmd) {
__ACCEL_IOCTL_CASE__
    default: return ENOTTY;
    }
}

static size_t build_qmi_ind(uint8_t *out, const uint8_t *pb, size_t pb_len) {
    uint16_t txn = 1, msg = QMI_SNS_CLIENT_REPORT_IND;
    uint16_t tlv2_len = (uint16_t)(2u + pb_len);
    uint16_t body_len = (uint16_t)(3u + tlv2_len);
    uint16_t plen16 = (uint16_t)pb_len;
    out[0] = QMI_HDR_TYPE_IND;
    memcpy(out + 1, &txn, 2);
    memcpy(out + 3, &msg, 2);
    memcpy(out + 5, &body_len, 2);
    out[7] = 0x02u;
    memcpy(out + 8, &tlv2_len, 2);
    memcpy(out + 10, &plen16, 2);
    memcpy(out + 12, pb, pb_len);
    return 12u + pb_len;
}

static size_t build_event_msg(uint8_t *out, size_t cap, uint64_t lo, uint64_t hi,
                              uint32_t msg_id, const uint8_t *ep, size_t ep_len) {
    uint8_t suid_b[24], ev_b[160];
    struct pb_writer sw = { suid_b, sizeof(suid_b), 0, false };
    pb_put_fixed64(&sw, 1u, lo);
    pb_put_fixed64(&sw, 2u, hi);
    struct pb_writer ew = { ev_b, sizeof(ev_b), 0, false };
    pb_put_fixed32(&ew, 1u, msg_id);
    pb_put_fixed64(&ew, 2u, 999999ULL);
    pb_put_len_delim(&ew, 3u, ep, ep_len);
    struct pb_writer mw = { out, cap, 0, false };
    pb_put_len_delim(&mw, 1u, suid_b, sw.pos);
    pb_put_len_delim(&mw, 2u, ev_b, ew.pos);
    assert(!sw.overflow && !ew.overflow && !mw.overflow);
    return mw.pos;
}


/* Source-faithful QMI indication, input to the actual parser. */
static size_t batch_pb(uint8_t *pkt,size_t cap,const struct ssc_suid *uid,
    const uint64_t *ts,unsigned n,bool nan,bool missing) {
    uint8_t id[24];
    struct pb_writer uw={id,sizeof(id),0,false},ow={pkt,cap,0,false};
    pb_put_fixed64(&uw,1,uid->low);pb_put_fixed64(&uw,2,uid->high);
    pb_put_len_delim(&ow,1,id,uw.pos);
    for(unsigned i=0;i<n;i++){
        uint8_t ev[64],pl[32];uint32_t v[3]={nan?0x7fc00000u:0x3f800000u,0,0};
        struct pb_writer pw={pl,sizeof(pl),0,false},ew={ev,sizeof(ev),0,false};
        pb_put_len_delim(&pw,1,v,sizeof(v));pb_put_tag(&pw,2,0);pb_put_varint(&pw,3);
        pb_put_fixed32(&ew,1,SNS_STD_SENSOR_MSGID_EVENT);
        if(!missing) pb_put_fixed64(&ew,2,ts[i]);
        pb_put_len_delim(&ew,3,pl,pw.pos);pb_put_len_delim(&ow,2,ev,ew.pos);
        assert(!ew.overflow&&!pw.overflow);
    }
    assert(!ow.overflow);return ow.pos;
}
static void batch_rx(unsigned sensor,const uint64_t *ts,unsigned n,uint64_t arrival,
    bool nan,bool missing,bool trunc) {
    uint8_t pkt[512],q[560];
    const struct ssc_suid *uid=sensor==2?&ssc_mag.suid:sensor?&ssc_gyro.suid:&ssc_accel.suid;
    size_t len=batch_pb(pkt,sizeof(pkt),uid,ts,n,nan,missing);
    if(trunc) pkt[len++]=0x80u;
    clock_ticks=arrival;
    ssc_qrtr_rx(NULL,5,30,q,build_qmi_ind(q,pkt,len));
}
static void clock_restart(void) {
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    waffle=true;gyro_diag_enabled=1;
    ssc_qrtr_server(NULL,true,QMI_SVC_SNS_CLIENT,1,0,5,30);
    ssc_accel.suid=(struct ssc_suid){0x71001,0x72001,true};
    ssc_gyro.suid=(struct ssc_suid){0x71004,0x72004,true};
    ssc_mag.suid=(struct ssc_suid){0x71003,0x72003,true};
    if(!ssc_mag.sample.sequence)ssc_mag.sample.sequence=1;
    if(!ssc_accel.sample.sequence)ssc_accel.sample.sequence=1;
    if(!ssc_gyro.sample.sequence)ssc_gyro.sample.sequence=1;
}
static struct annibale_motion_drain_v2 clock_drain(unsigned sensor,uint32_t cur,unsigned count,unsigned dropped){
    struct annibale_motion_drain_v2 d={.sensor=sensor,.since_sequence=cur};
    mock_euid=501;
    assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V2,&d)==0&&d.count==count&&d.dropped==dropped);
    mock_euid=0;
    return d;
}
static void test_clock_batch(void){
    _Static_assert(sizeof(struct annibale_motion_record_v2)==64,"S/14 record");
    _Static_assert(sizeof(struct annibale_motion_drain_v2)==2064,"S/14 wire");
    _Static_assert(ANNIBALE_SENSORS_DRAIN_MOTION_V2!=ANNIBALE_SENSORS_DRAIN_MOTION_V1,"commands distinct");
    uint64_t ts[5],epoch;uint32_t cur,acur,gcur;
    struct annibale_motion_drain_v2 d,a,g;
    clock_restart();cur=ssc_accel.sample.sequence;epoch=ssc_service_generation;
    for(unsigned i=0;i<5;i++)ts[i]=100000000ULL+i*96000ULL;
    uint64_t anchors=ssc_clock_anchors;
    batch_rx(0,ts,5,100576000ULL,false,false,false);
    d=clock_drain(0,cur,5,0);
    assert(ssc_clock_anchors==anchors+1);
    for(unsigned i=0;i<5;i++){
        assert(d.samples[i].ssc_ticks==ts[i]&&d.samples[i].ap_received_at==100576000ULL&&d.samples[i].generation==epoch);
        assert((d.samples[i].flags&3)==3&&d.samples[i].sample.received_at==100192000ULL+i*96000ULL);
        assert(!!(d.samples[i].flags&ANNIBALE_MOTION_DISCONTINUITY)==(i==0));
    }
    struct annibale_motion_drain_v1 old={.sensor=0,.since_sequence=cur};
    assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1,&old)==0&&old.count==5);
    for(unsigned i=0;i<5;i++)assert(!memcmp(&old.samples[i],&d.samples[i].sample,sizeof(old.samples[i])));
    cur=d.samples[4].sample.sequence;
    for(unsigned i=0;i<5;i++)ts[i]=100000000ULL+(i+5)*96000ULL;
    batch_rx(0,ts,5,101056000ULL,false,false,false);
    d=clock_drain(0,cur,5,0);
    assert(d.samples[1].sample.received_at-d.samples[0].sample.received_at==96000&&ssc_clock_anchors==anchors+1);
    /* Two QMI TLVs, one indication, one arrival anchor. */
    clock_restart();acur=ssc_accel.sample.sequence;gcur=ssc_gyro.sample.sequence;
    uint8_t pkt[512],qa[560],qg[560];
    ts[0]=110000000ULL;ts[1]=110096000ULL;ts[2]=110192000ULL;
    size_t len=batch_pb(pkt,sizeof(pkt),&ssc_accel.suid,ts,2,false,false);
    size_t alen=build_qmi_ind(qa,pkt,len);
    len=batch_pb(pkt,sizeof(pkt),&ssc_gyro.suid,ts,3,false,false);
    size_t glen=build_qmi_ind(qg,pkt,len);
    assert(alen+glen-QMI_HDR_LEN<=sizeof(qa));
    memcpy(qa+alen,qg+QMI_HDR_LEN,glen-QMI_HDR_LEN);
    uint16_t combined=(uint16_t)(alen+glen-2*QMI_HDR_LEN);memcpy(qa+5,&combined,2);
    clock_ticks=110384000ULL;anchors=ssc_clock_anchors;
    ssc_qrtr_rx(NULL,5,30,qa,QMI_HDR_LEN+combined);
    a=clock_drain(0,acur,2,0);g=clock_drain(1,gcur,3,0);
    assert(ssc_clock_anchors==anchors+1&&a.samples[0].sample.received_at==g.samples[0].sample.received_at);
    assert(a.samples[1].sample.received_at==g.samples[1].sample.received_at);
    /* Cross-stream delay change: preserve source delta even if estimates shift. */
    clock_restart();acur=ssc_accel.sample.sequence;gcur=ssc_gyro.sample.sequence;
    ts[0]=120000000ULL;batch_rx(0,ts,1,120384000ULL,false,false,false);
    a=clock_drain(0,acur,1,0);acur=a.samples[0].sample.sequence;
    ts[0]=120384000ULL;batch_rx(1,ts,1,120480000ULL,false,false,false);
    g=clock_drain(1,gcur,1,0);
    assert(g.samples[0].ssc_ticks-a.samples[0].ssc_ticks==384000&&g.samples[0].sample.received_at-a.samples[0].sample.received_at==96000);
    assert(g.samples[0].flags&ANNIBALE_MOTION_ANCHOR_CHANGED);
    ts[0]=120192000ULL;batch_rx(0,ts,1,120480000ULL,false,false,false);
    d=clock_drain(0,acur,1,0);acur=d.samples[0].sample.sequence;
    assert(d.samples[0].ssc_ticks==ts[0]&&d.samples[0].flags&ANNIBALE_MOTION_RAW_VALID);
    assert(!d.samples[0].sample.received_at&&!(d.samples[0].flags&ANNIBALE_MOTION_AP_MAPPED));
    ts[0]=120480000ULL;batch_rx(0,ts,1,120576000ULL,false,false,false);
    d=clock_drain(0,acur,1,0);acur=d.samples[0].sample.sequence;
    assert(d.samples[0].sample.received_at==120576000ULL);
    uint64_t dup=ssc_clock_duplicates,late=ssc_clock_late,reject=ssc_clock_rejected;
    batch_rx(0,ts,1,120600000ULL,false,false,false);ts[0]-=96000;
    batch_rx(0,ts,1,120600000ULL,false,false,false);
    d=clock_drain(0,acur,0,0);
    assert(ssc_clock_duplicates==dup+1&&ssc_clock_late==late+1);
    uint64_t ar=ssc_qtimer_anchor.raw,ap=ssc_qtimer_anchor.ap;
    ts[0]=UINT64_MAX;
    batch_rx(0,ts,1,120650000ULL,false,false,false);
    batch_rx(0,ts,1,120650000ULL,true,false,false);
    ts[0]=120576000ULL;
    batch_rx(0,ts,1,120650000ULL,false,false,true);
    d=clock_drain(0,acur,0,0);
    assert(ssc_clock_rejected==reject+1&&ssc_qtimer_anchor.raw==ar&&ssc_qtimer_anchor.ap==ap);
    batch_rx(0,ts,1,120700000ULL,false,false,false);
    d=clock_drain(0,acur,1,0);acur=d.samples[0].sample.sequence;
    assert(d.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY);
    batch_rx(0,ts,2,120800000ULL,false,true,false);
    d=clock_drain(0,acur,2,0);acur=d.samples[1].sample.sequence;
    assert(!d.samples[0].ssc_ticks&&!d.samples[1].ssc_ticks&&!(d.samples[0].flags&ANNIBALE_MOTION_RAW_VALID));
    assert(d.samples[0].sample.received_at==120800000ULL&&!d.samples[1].sample.received_at);
    ts[0]=120864000ULL;batch_rx(0,ts,1,120980000ULL,false,false,false);
    d=clock_drain(0,acur,1,0);assert(d.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY);
    /* Synthetic narrow-counter backward jump is NOT a confirmed wrap. */
    clock_restart();cur=ssc_accel.sample.sequence;epoch=ssc_service_generation;
    ts[0]=(uint64_t)UINT32_MAX+1-192000;ts[1]=ts[0]+96000;
    batch_rx(0,ts,2,5000000000ULL,false,false,false);
    d=clock_drain(0,cur,2,0);cur=d.samples[1].sample.sequence;
    assert(d.samples[1].sample.received_at-d.samples[0].sample.received_at==96000);
    ts[0]=96000;ts[1]=192000;batch_rx(0,ts,2,5000288000ULL,false,false,false);
    d=clock_drain(0,cur,0,0);
    clock_restart();assert(ssc_service_generation!=epoch&&!ssc_qtimer_anchor.valid);
    assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V2,&d)==EAGAIN);
    batch_rx(0,ts,2,6000000000ULL,false,false,false);
    d=clock_drain(0,cur,2,0);
    assert(d.samples[1].sample.received_at-d.samples[0].sample.received_at==96000);
    assert(d.samples[0].generation!=epoch&&d.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY);
    uint64_t mapped;struct ssc_time_anchor anchor={.raw=UINT64_MAX-4,.ap=100,.valid=true};
    assert(ssc_time_map(&anchor,UINT64_MAX,&mapped)&&mapped==104);
    assert(!ssc_time_map(&anchor,1,&mapped));
    anchor=(struct ssc_time_anchor){.raw=10,.ap=UINT64_MAX-1,.valid=true};assert(!ssc_time_map(&anchor,12,&mapped));
    clock_restart();cur=ssc_accel.sample.sequence;
    ts[0]=100000000ULL;ts[1]=UINT64_MAX;batch_rx(0,ts,2,6100000000ULL,false,false,false);
    assert(!ssc_qtimer_anchor.valid&&!ssc_accel.used);
    /* Full history plus 8: exactly 8 dropped; all fixed ABI pages preserve raw order. */
    for(unsigned i=0;i<SSC_MOTION_HISTORY+8u;i+=4){
        for(unsigned j=0;j<4;++j)ts[j]=200000000ULL+(i+j)*96000ULL;
        batch_rx(0,ts,4,6200000000ULL+i*96000ULL,false,false,false);
    }
    uint32_t overflow_cursor=cur;
    for(unsigned i=0;i<SSC_MOTION_HISTORY;i+=32) {
        d=clock_drain(0,overflow_cursor,32,i==0?8:0);
        for(unsigned j=0;j<32;++j)
            assert(d.samples[j].ssc_ticks==200000000ULL+(8+i+j)*96000ULL);
        overflow_cursor=d.samples[31].sample.sequence;
    }
    d=clock_drain(0,overflow_cursor,0,0);
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);waffle=false;
    puts("PASS: report-clock batches, cross-stream, wrap/reset, invalid/overflow, S/12 and S/14");
}


/* Regression: the former near()/collect() double gate permanently rejected
 * every subsequent report after a >1s offset change, even coherent forward
 * samples. Exercise genuine QMI ingress and exactly the 3 legacy snapshots
 * used by waffle_probe as well as S/12 and S/14. */
static annibale_motion_snapshot_v1 legacy_motion(unsigned k) {
    const unsigned long io[]={ANNIBALE_SENSORS_GET_ACCEL_V1,ANNIBALE_SENSORS_GET_GYRO_V1,ANNIBALE_SENSORS_GET_MAG_V1};
    annibale_motion_snapshot_v1 s={0};
    mock_euid=501;assert(accel_ioctl(io[k],&s)==0);mock_euid=0;
    return s;
}

static void test_clock_recovery(void) {
    clock_restart();
    uint64_t raw=100000000ULL,arr=100096000ULL;
    for(unsigned k=0;k<3;k++)batch_rx(k,&raw,1,arr,false,false,false);
    annibale_motion_snapshot_v1 before[3];
    for(unsigned k=0;k<3;k++)before[k]=legacy_motion(k);
    uint64_t epoch=ssc_motion_generation,service=ssc_service_generation,rebases=ssc_clock_rebases;
    uint64_t considered=ssc_clock_recovery_reports;
    /* One outlier from gyro while accel still demonstrates the old clock
     * is live may not influence the shared anchor. */
    raw=1000000000ULL;batch_rx(1,&raw,1,arr+1000ULL,false,false,false);
    raw=100192000ULL;batch_rx(0,&raw,1,arr+192000ULL,false,false,false);
    assert(ssc_clock_rebases==rebases&&ssc_clock_recovery_reports==considered);
    before[0]=legacy_motion(0);
    /* Delay step: source remains monotone and same-rate, but the old
     * estimate is now over 10s from report arrival. */
    raw=104000000ULL;arr=335000000ULL;
    uint64_t ts[5]={raw,raw+96000ULL,raw+192000ULL,raw+288000ULL,raw+384000ULL};
    batch_rx(1,ts,5,arr,false,false,false);
    assert(ssc_clock_rebases==rebases&&ssc_clock_recovery_reports==considered+1);
    assert(ssc_clock_probes[1].reports==1); /* 5 events, 1 indication */
    raw=ts[4];batch_rx(1,&raw,1,arr+1000ULL,false,false,false);
    raw+=96000ULL;batch_rx(1,&raw,1,arr+96000ULL,false,false,true);
    assert(ssc_clock_rebases==rebases&&ssc_clock_recovery_reports==considered+1);
    /* All three legacy snapshots still expose the last actually accepted
     * record rather than inventing sequence or arrival time. */
    for(unsigned k=0;k<3;k++){
        annibale_motion_snapshot_v1 s=legacy_motion(k);
        assert(s.sequence==before[k].sequence&&s.received_at==before[k].received_at);
    }
    raw=ts[4]+1920000ULL;arr+=1920000ULL;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_rebases==rebases&&ssc_clock_probes[1].reports==2);
    raw+=1920000ULL;arr+=1920000ULL;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_rebases==rebases+1&&ssc_service_generation==service);
    assert(ssc_motion_generation==epoch+1&&ssc_qtimer_anchor.raw==raw&&ssc_qtimer_anchor.ap==arr);
    struct annibale_motion_drain_v2 g=clock_drain(1,before[1].sequence,1,0);
    assert(g.samples[0].generation==epoch+1&&g.samples[0].ssc_ticks==raw&&
        g.samples[0].sample.received_at==arr&&(g.samples[0].flags&15)==15);
    struct annibale_motion_drain_v1 old={.sensor=1,.since_sequence=before[1].sequence};
    assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1,&old)==0&&old.count==1);
    assert(!memcmp(&old.samples[0],&g.samples[0].sample,sizeof(old.samples[0])));
    annibale_motion_snapshot_v1 fresh=legacy_motion(1);
    assert(fresh.sequence>before[1].sequence&&fresh.received_at>before[1].received_at);
    /* Other streams' old records were invalidated on the new common
     * clock epoch. Real fresh measurements restore their legacy API. */
    struct annibale_motion_drain_v2 a={.sensor=0,.since_sequence=before[0].sequence};
    assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V2,&a)==EAGAIN);
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V1,&fresh)==EAGAIN);
    uint64_t next=raw+96000ULL,arr2=arr+96000ULL;
    for(unsigned k=0;k<3;k++)batch_rx(k,&next,1,arr2,false,false,false);
    for(unsigned k=0;k<3;k++){
        fresh=legacy_motion(k);
        assert(fresh.sequence>before[k].sequence&&fresh.received_at>before[k].received_at);
        assert(fresh.received_at==arr2);
    }
    g=clock_drain(1,g.samples[0].sample.sequence,1,0);
    assert(g.samples[0].ssc_ticks==next&&g.samples[0].sample.received_at==arr2&&
        g.samples[0].generation==epoch+1&&!(g.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY));
    a=clock_drain(0,before[0].sequence,1,0);
    assert(a.samples[0].generation==epoch+1&&(a.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY));
    /* A wildly increasing timestamp must not accidentally pass as
     * a coherent clock. Explicit backward resets are still not inferred. */
    rebases=ssc_clock_rebases;
    for(unsigned i=0;i<4;i++){
        uint64_t bogus=next+1000000000ULL*(i+1);
        batch_rx(1,&bogus,1,arr2+50000000ULL+(uint64_t)i*1920000ULL,false,false,false);
    }
    assert(ssc_clock_rebases==rebases);
    uint64_t prev=next-96000ULL;
    batch_rx(1,&prev,1,arr2+70000000ULL,false,false,false);
    assert(ssc_clock_rebases==rebases);
    /* Normal timestamp after the rejected anomalies still works. */
    uint64_t good=next+72000000ULL;
    batch_rx(1,&good,1,arr2+72000000ULL,false,false,false);
    fresh=legacy_motion(1);assert(fresh.received_at==arr2+72000000ULL);
    /* Two coherent distant reports alone cannot establish a new clock,
     * and an intervening trustworthy report from another stream revokes
     * the quiet-clock evidence. */
    uint64_t healthy_ap=arr2+72000000ULL, far=good+1000000ULL, far_ap=healthy_ap+250000000ULL;
    batch_rx(1,&far,1,far_ap,false,false,false);
    far+=1920000ULL;far_ap+=1920000ULL;
    batch_rx(1,&far,1,far_ap,false,false,false);
    assert(ssc_clock_probes[1].reports==2&&ssc_clock_rebases==rebases);
    uint64_t alive=good+252016000ULL, alive_ap=healthy_ap+252016000ULL;
    batch_rx(0,&alive,1,alive_ap,false,false,false);
    assert(legacy_motion(0).received_at==alive_ap&&!ssc_clock_probes[1].reports);
    far+=1920000ULL;far_ap+=1920000ULL;
    batch_rx(1,&far,1,far_ap,false,false,false);
    assert(ssc_clock_rebases==rebases&&!ssc_clock_probes[1].reports);
    /* Very different rates on a short observation cannot satisfy the
     * drift bound, even if each absolute error is under 250ms. */
    struct ssc_clock_probe probe={0};
    assert(!ssc_clock_probe_observe(&probe,10000000ULL,10000000ULL));
    assert(!ssc_clock_probe_observe(&probe,10960000ULL,12880000ULL));
    assert(!ssc_clock_probe_observe(&probe,11920000ULL,15760000ULL));
    assert(probe.reports==1);
    /* A subsequent actual reconnect still creates a strictly newer
     * public S/14 epoch even after in-service clock recovery. */
    epoch=ssc_motion_generation;service=ssc_service_generation;
    clock_restart();
    assert(ssc_motion_generation>epoch&&ssc_service_generation>service&&!ssc_clock_probes[1].reports);
    raw=96000ULL;arr=alive_ap+100000000ULL;
    uint32_t cur=ssc_gyro.sample.sequence;
    batch_rx(1,&raw,1,arr,false,false,false);
    g=clock_drain(1,cur,1,0);
    assert(g.samples[0].generation>epoch&&(g.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY));
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    assert(!ssc_clock_probes[1].reports);
    waffle=false;
    puts("PASS: stalled shared clock, coherent forward recovery, all three legacy probes, S/12+S/14 epoch and rejection gates");
}


/* One huge, unconfirmed forward outlier must not poison a recovery
 * probe permanently. Keep the established published raw watermark,
 * expire candidate observations using monotonically advancing AP time,
 * and demand three new reports before any epoch change. */
static void test_clock_recovery_expiry(void) {
    clock_restart();
    uint64_t raw=100000000ULL,arr=100096000ULL;
    for(unsigned k=0;k<3;k++)batch_rx(k,&raw,1,arr,false,false,false);
    annibale_motion_snapshot_v1 initial=legacy_motion(1);
    uint64_t epoch=ssc_motion_generation,rebases=ssc_clock_rebases;
    uint64_t considered=ssc_clock_recovery_reports;
    uint64_t first_ap=335000000ULL,poison=UINT64_MAX-64ULL;
    batch_rx(1,&poison,1,first_ap,false,false,false);
    assert(ssc_clock_probes[1].reports==1&&ssc_clock_probes[1].raw==poison);
    assert(ssc_clock_recovery_reports==considered+1&&ssc_clock_rebases==rebases);
    raw=104000000ULL+SSC_CLOCK_RECOVERY_MAX_TICKS;
    arr=first_ap+SSC_CLOCK_RECOVERY_MAX_TICKS;
    batch_rx(1,&raw,1,arr,false,false,false);
    /* Still inside the inclusive evidence window; this lower raw
     * value alone can't replace the unconfirmed forward candidate. */
    assert(ssc_clock_probes[1].raw==poison&&ssc_clock_recovery_reports==considered+1);
    /* A callback preflighted before the probe was established can
     * finish out of order. Never expire on a backward AP observation. */
    struct ssc_report_time stale={
        .arrival=first_ap-1,.generation=ssc_service_generation,
        .motion_generation=ssc_motion_generation,.anchor=ssc_qtimer_anchor,
        .far_raw={0,raw,0}
    };
    assert(ssc_finish_motion_time(&stale));
    assert(ssc_clock_probes[1].raw==poison&&ssc_clock_rebases==rebases);
    raw++;arr++;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_probes[1].reports==1&&ssc_clock_probes[1].raw==raw&&
        ssc_clock_probes[1].first_ap==arr&&ssc_clock_recovery_reports==considered+2);
    /* Expiry reopens observation, not publication. Genuine duplicate
     * candidate timestamps do not count toward recovery. */
    assert(legacy_motion(1).sequence==initial.sequence);
    batch_rx(1,&raw,1,arr+384000ULL,false,false,false);
    assert(ssc_clock_probes[1].reports==1&&ssc_clock_recovery_reports==considered+2);
    raw+=1920000ULL;arr+=1920000ULL;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_probes[1].reports==2&&ssc_clock_rebases==rebases);
    raw+=1920000ULL;arr+=1920000ULL;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_rebases==rebases+1&&ssc_motion_generation==epoch+1);
    struct annibale_motion_drain_v2 d=clock_drain(1,initial.sequence,1,0);
    assert(d.samples[0].ssc_ticks==raw&&d.samples[0].sample.received_at==arr&&
        d.samples[0].generation==epoch+1&&(d.samples[0].flags&ANNIBALE_MOTION_DISCONTINUITY));
    assert(legacy_motion(1).sequence==initial.sequence+1);
    /* Pre-confirmation outlier was never admitted; an ordinary duplicate
     * after recovery still cannot be promoted into a fresh sample. */
    batch_rx(1,&raw,1,arr+96000ULL,false,false,false);
    assert(ssc_clock_rebases==rebases+1&&legacy_motion(1).sequence==initial.sequence+1);
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    waffle=false;
    puts("PASS: expired poisoned recovery candidate, AP reorder, no duplicate evidence, real fresh epoch");
}

static void test_waffle_oscillating_lag(void) {
    /* (a) Oscillating 0.05s -> 4.95s -> 0.05s delivery lag produces 0 reject, 0 unmapped, 0 spurious rebases. */
    clock_restart();
    uint64_t raw = 100000000ULL, arr = raw + 960000ULL; /* 0.05s lag */
    uint64_t rej0 = ssc_clock_rejected, unm0 = ssc_clock_unmapped, reb0 = ssc_clock_rebases;
    batch_rx(0, &raw, 1, arr, false, false, false);
    for (unsigned i = 1; i <= 20; i++) {
        raw += 384000ULL; /* 20 ms */
        uint64_t lag = (i % 2u) ? (95040000ULL) : (960000ULL); /* 4.95s vs 0.05s */
        batch_rx(0, &raw, 1, raw + lag, false, false, false);
    }
    assert(ssc_clock_rejected == rej0 && ssc_clock_unmapped == unm0 && ssc_clock_rebases == reb0);
    /* (b) Future >1.0s outlier is rejected without disturbing anchor. */
    uint64_t fut = raw + 38400000ULL; /* +2.0s ahead */
    batch_rx(0, &fut, 1, raw + 1000000ULL, false, false, false);
    assert(ssc_clock_rejected == rej0 + 1 && ssc_clock_rebases == reb0);
    /* (c) A >1.0s-future (3.0s stale) jump recovers cleanly via 3 coherent reports. */
    clock_restart();
    raw = 200000000ULL; arr = 200960000ULL;
    batch_rx(1, &raw, 1, arr, false, false, false);
    reb0 = ssc_clock_rebases;
    uint64_t jump_raw = raw + 60000000ULL; /* ~3.125s jump */
    uint64_t jump_arr = arr + 20000000ULL; /* only ~1.04s elapsed -> >1.0s future relative to old anchor */
    for (unsigned i = 0; i < 3; i++) {
        uint64_t r = jump_raw + (uint64_t)i * 1920000ULL;
        uint64_t a = jump_arr + (uint64_t)i * 1920000ULL;
        batch_rx(1, &r, 1, a, false, false, false);
    }
    assert(ssc_clock_rebases == reb0 + 1);
    ssc_qrtr_server(NULL, false, QMI_SVC_SNS_CLIENT, 1, 0, 5, 30);
    waffle = false;
    puts("PASS: Waffle oscillating 0.05..4.95s lag, future >1s reject, and 3-report stale recovery");
}


#ifndef SSC_CLOCK_NATIVE_ONLY
/* Real-parser 60s replay: SSC emits 19.2MHz raw ticks; AP Mach advances
 * 24MHz under the existing iOS26 timebase scaling. At 200/200/50Hz this
 * reproduces the otherwise periodic no-progress/rebase failure. */
static void test_clock_scaled_mach_replay(void) {
    gPEClockFrequencyInfo.timebase_frequency_hz=24000000;
    assert(annibale_mach_timebase_scaled());
    assert(annibale_hw_ticks_to_mach(96000)==120000&&annibale_mach_interval_to_hw(120000)==96000);
    clock_restart();
    uint64_t reject=ssc_clock_rejected, unmapped=ssc_clock_unmapped;
    uint64_t considered=ssc_clock_recovery_reports, rebases=ssc_clock_rebases, anchors=ssc_clock_anchors;
    uint64_t epoch=ssc_motion_generation;
    uint32_t before[3]={ssc_accel.sample.sequence,ssc_gyro.sample.sequence,ssc_mag.sample.sequence};
    const unsigned long io[3]={ANNIBALE_SENSORS_GET_ACCEL_V1,ANNIBALE_SENSORS_GET_GYRO_V1,ANNIBALE_SENSORS_GET_MAG_V1};
    struct ssc_motion_stream *const ss[3]={&ssc_accel,&ssc_gyro,&ssc_mag};
    annibale_motion_snapshot_v1 prior[3]={{0}};
    unsigned stalled=0, all_stalled_700ms=0, missing=0, stuck=0;
    uint64_t raw0=100000000ULL, ap0=200000000ULL, first_dt=0;
    for(unsigned b=0;b<3000;b++) {
        uint64_t ts[4],cur=raw0+(uint64_t)b*384000ULL;
        for(unsigned i=0;i<4;i++)ts[i]=cur+(uint64_t)i*96000ULL;
        uint64_t arr=ap0+(ts[3]-raw0)*5/4;
        batch_rx(0,ts,4,arr,false,false,false);
        batch_rx(1,ts,4,arr,false,false,false);
        batch_rx(2,&ts[3],1,arr,false,false,false);
        if(b==0){
            struct annibale_motion_drain_v2 d=clock_drain(0,before[0],4,0);
            first_dt=d.samples[1].sample.received_at-d.samples[0].sample.received_at;
        }
        bool same_all=b!=0, ordered_all=true;
        for(unsigned k=0;k<3;k++){
            annibale_motion_snapshot_v1 v={0};
            mock_euid=501;int rc=accel_ioctl(io[k],&v);mock_euid=0;
            if(rc){missing++;same_all=false;ordered_all=false;}
            else{
                if(b&&v.sequence==prior[k].sequence){stalled++;}
                else same_all=false;
                if(b&&(!v.received_at||v.received_at<=prior[k].received_at))ordered_all=false;
                prior[k]=v;
            }
#ifndef SSC_CLOCK_SCALE_BASELINE
            assert(rc==0&&v.received_at==arr&&v.sequence==before[k]+(b+1)*(k==2?1u:4u));
            assert(ss[k]->ssc_ticks==ts[3]&&ss[k]->has_ssc_ticks);
            struct annibale_motion_record_v2 *last=&ss[k]->history[(ss[k]->head+SSC_MOTION_HISTORY-1)%SSC_MOTION_HISTORY];
            assert(last->generation==epoch&&last->ap_received_at==arr&&last->ssc_ticks==ts[3]);
            assert((last->flags&(ANNIBALE_MOTION_AP_MAPPED|ANNIBALE_MOTION_RAW_VALID))==
                (ANNIBALE_MOTION_AP_MAPPED|ANNIBALE_MOTION_RAW_VALID));
#else
            (void)ss;(void)epoch;
#endif
        }
        if(same_all) stuck++; else stuck=0;
        if(stuck>=35u)all_stalled_700ms++;
#ifndef SSC_CLOCK_SCALE_BASELINE
        assert(ordered_all);
#else
        (void)ordered_all;
#endif
    }
    printf("CLOCK_SCALE 60s accepted=%u/%u/%u rejected=%llu unmapped=%llu recovery_reports=%llu rebases=%llu anchors=%llu first_ap_dt=%llu stale_samples=%u all_stale_700ms_windows=%u missing=%u\n",
        ss[0]->sample.sequence-before[0],ss[1]->sample.sequence-before[1],ss[2]->sample.sequence-before[2],
        (unsigned long long)(ssc_clock_rejected-reject),(unsigned long long)(ssc_clock_unmapped-unmapped),
        (unsigned long long)(ssc_clock_recovery_reports-considered),(unsigned long long)(ssc_clock_rebases-rebases),
        (unsigned long long)(ssc_clock_anchors-anchors),(unsigned long long)first_dt,
        stalled,all_stalled_700ms,missing);
#ifndef SSC_CLOCK_SCALE_BASELINE
    assert(first_dt==120000ULL);
    assert(!stalled&&!all_stalled_700ms&&!missing);
    assert(ssc_clock_rejected==reject&&ssc_clock_unmapped==unmapped&&
        ssc_clock_recovery_reports==considered&&ssc_clock_rebases==rebases&&ssc_clock_anchors==anchors+1);
#else
    assert(first_dt==96000ULL&&ssc_clock_rejected>reject&&ssc_clock_rebases>rebases&&all_stalled_700ms>0);
#endif
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    gPEClockFrequencyInfo.timebase_frequency_hz=19200000;
    waffle=false;
}

#ifndef SSC_CLOCK_SCALE_BASELINE
static void test_clock_scaled_boundaries(void) {
    gPEClockFrequencyInfo.timebase_frequency_hz=24000000;
    assert(annibale_mach_timebase_scaled()&&ssc_ap_interval(19200000)==24000000);
    uint64_t d=0,v=0;
    assert(ssc_raw_delta_mach(1,4,&d)&&d==4);
    assert(ssc_raw_delta_mach(UINT64_MAX-6,UINT64_MAX,&d)&&d==7);
    assert(!ssc_raw_delta_mach(4,1,&d)&&!ssc_raw_delta_mach(1,UINT64_MAX,&d));
    struct ssc_time_anchor a={.raw=UINT64_MAX-3,.ap=7,.valid=true};
    assert(ssc_time_map(&a,UINT64_MAX,&v)&&v==10);
    assert(ssc_time_map(&a,UINT64_MAX-5,&v)&&v==4);
    a.ap=UINT64_MAX-2;assert(!ssc_time_map(&a,UINT64_MAX,&v));
    a.ap=2;assert(!ssc_time_map(&a,UINT64_MAX-5,&v));
    a=(struct ssc_time_anchor){.raw=100000000ULL,.ap=200000000ULL,.valid=true};
    assert(ssc_time_near(&a,a.raw,a.ap+239999999ULL));
    assert(!ssc_time_near(&a,a.raw,a.ap+240000000ULL));
    assert(ssc_time_near(&a,a.raw,a.ap-23999999ULL));
    assert(!ssc_time_near(&a,a.raw,a.ap-24000000ULL));
    /* A real offset step remains recoverable, but three corroborated
     * reports must now compare durations in the correct Mach domain. */
    clock_restart();
    uint64_t raw=100000000ULL,arr=200000000ULL;
    for(unsigned k=0;k<3;k++)batch_rx(k,&raw,1,arr,false,false,false);
    annibale_motion_snapshot_v1 before=legacy_motion(1);
    uint64_t epoch=ssc_motion_generation,rebases=ssc_clock_rebases;
    uint64_t poison=UINT64_MAX-64ULL, quiet=arr+288000000ULL;
    batch_rx(1,&poison,1,quiet,false,false,false);
    assert(ssc_clock_probes[1].raw==poison);
    /* Exactly ten physical seconds (240M Mach ticks) is inclusive. */
    raw+=19200000ULL*10;arr=quiet+240000000ULL;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_probes[1].raw==poison&&ssc_clock_rebases==rebases);
    raw++;arr++;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_probes[1].raw==raw&&ssc_clock_probes[1].reports==1);
    /* A duplicated, malformed or backwards input does not corroborate. */
    batch_rx(1,&raw,1,arr+1,false,false,false);
    raw+=1920000ULL;arr+=2400000ULL;
    batch_rx(1,&raw,1,arr,false,false,true);
    assert(ssc_clock_probes[1].reports==1&&legacy_motion(1).sequence==before.sequence);
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_probes[1].reports==2&&ssc_clock_rebases==rebases);
    raw+=1920000ULL;arr+=2400000ULL;
    batch_rx(1,&raw,1,arr,false,false,false);
    assert(ssc_clock_rebases==rebases+1&&ssc_motion_generation==epoch+1);
    struct annibale_motion_drain_v2 g=clock_drain(1,before.sequence,1,0);
    assert(g.samples[0].ssc_ticks==raw&&g.samples[0].sample.received_at==arr&&
        (g.samples[0].flags&15u)==15u);
    uint64_t next=raw+96000ULL;
    for(unsigned k=0;k<3;k++)batch_rx(k,&next,1,arr+120000ULL,false,false,false);
    assert(legacy_motion(0).received_at==arr+120000ULL&&legacy_motion(2).received_at==arr+120000ULL);
    g=clock_drain(1,g.samples[0].sample.sequence,1,0);
    assert(g.samples[0].ssc_ticks==next&&g.samples[0].sample.received_at==arr+120000ULL);
    /* A new CCT value expires at 2s of AP time, not 1.6s. */
    struct annibale_color_snapshot_v1 c;
    ssc_color.received_at=arr;ssc_color.cct_kelvin=6500;ssc_color.flags=ANNIBALE_COLOR_HAS_CCT;
    clock_ticks=arr+48000000ULL;
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_COLOR_V1,&c)==0&&c.cct_kelvin==6500);
    clock_ticks++;
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_COLOR_V1,&c)==EAGAIN);
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    gPEClockFrequencyInfo.timebase_frequency_hz=19200000;
    assert(!annibale_mach_timebase_scaled()&&ssc_raw_delta_mach(1,4,&d)&&d==3);
    /* Sustained 4.0 s AP/SSC lag (< 10 s SSC_MOTION_PAST_TICKS) must re-anchor
     * after 3 un-batched reports without bumping ssc_motion_generation or
     * moving published timestamps backwards. */
    waffle=true;
    gPEClockFrequencyInfo.timebase_frequency_hz=24000000;
    clock_restart();
    uint64_t lraw=500000000ULL, larr=1000000000ULL;
    for(unsigned k=0;k<3;k++)batch_rx(k,&lraw,1,larr,false,false,false);
    uint64_t lag_epoch=ssc_motion_generation;
    annibale_motion_snapshot_v1 before_lag=legacy_motion(2);
    /* Simulate a 4.0 s AP pause relative to SSC ticks (still within 10 s). */
    lraw+=19200000ULL; larr+=120000000ULL; /* +1.0s raw, +5.0s AP => +4.0s lag */
    batch_rx(2,&lraw,1,larr,false,false,false);
    assert(legacy_motion(2).received_at < larr);
    lraw+=192000ULL; larr+=240000ULL;
    batch_rx(2,&lraw,1,larr,false,false,false);
    assert(legacy_motion(2).received_at < larr);
    lraw+=192000ULL; larr+=240000ULL;
    batch_rx(2,&lraw,1,larr,false,false,false);
    assert(ssc_motion_generation==lag_epoch);
    assert(legacy_motion(2).received_at==larr);
    assert(legacy_motion(2).received_at>before_lag.received_at);
    waffle=false;
    gPEClockFrequencyInfo.timebase_frequency_hz=19200000;
    puts("PASS: 24MHz mapping fractional phase, overflow, 1s/10s/2s gates, 4s sustained lag recovery and reconnect");
}
#endif /* !SSC_CLOCK_SCALE_BASELINE */
#endif /* !SSC_CLOCK_NATIVE_ONLY */



#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_OBSERVE_BASELINE)
/* Snapshot uses the same sensors_lck as sample/report writers. Exercise
 * it against a concurrent, coherent writer; formatting must never emit
 * a mixed-generation tuple even though it runs after releasing the lock. */
static void *diag_tuple_writer(void *arg) {
    struct ssc_motion_stream *st=arg;
    for(uint64_t i=1;i<=20000;i++){
        lck_mtx_lock(&sensors_lck);
        st->diag.reports=i;st->diag.report_samples=i*4;
        st->diag.first_raw=1;st->diag.last_raw=1+i*384000ULL;
        st->diag.first_ap=1;st->diag.last_ap=1+i*480000ULL;
        st->sample.received_at=st->diag.last_ap;
        lck_mtx_unlock(&sensors_lck);
    }
    return NULL;
}
static uint64_t diag_field(const char *row,const char *name) {
    const char *p=strstr(row,name);
    assert(p);return strtoull(p+strlen(name),NULL,10);
}
static void test_clock_diag_snapshot_concurrent(void) {
    struct ssc_motion_stream fixture={0};
    clock_restart();fixture.suid.valid=true;clock_ticks=100000000000ULL;
    pthread_t writer;
    sensors_host_lock_enabled=true;
    assert(!pthread_create(&writer,NULL,diag_tuple_writer,&fixture));
    for(unsigned i=0;i<5000;i++){
        char row[1152];
        int n=ssc_motion_diag_format(&fixture,row,sizeof(row));
        assert(n>0&&(size_t)n<sizeof(row));
        uint64_t r=diag_field(row,"reports=");
        assert(diag_field(row,"report_samples=")==r*4);
        assert(diag_field(row,"raw_span=")==r*384000ULL);
        assert(diag_field(row,"ap_span=")==r*480000ULL);
        if(r)assert(diag_field(row,"report_age=")==diag_field(row," sample_age="));
    }
    assert(!pthread_join(writer,NULL));
    sensors_host_lock_enabled=false;
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    waffle=false;
    puts("PASS: 20K concurrent writer updates / 5K locked diagnostic snapshots remain coherent");
}
#endif

/* The W44 snapshot series proves gyro can stall while another source
 * advances, and aggregate rejection grows. It does not contain raw SSC
 * ticks or ingress arrival times. These are deliberately two synthetic
 * negative controls using the real parser, not reconstructed phone data:
 * opposite reject directions can create the same external stale result. */
static void test_clock_reject_observations(void) {
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_NATIVE_ONLY)
    gPEClockFrequencyInfo.timebase_frequency_hz=24000000;
#endif
    const uint64_t raw0=100000000ULL, ap0=200000000ULL;
    const uint64_t step_raw=384000ULL, step_ap=annibale_hw_ticks_to_mach(step_raw);
    const uint64_t two_raw=211200000ULL, two_ap=annibale_hw_ticks_to_mach(two_raw);
    for(unsigned future=0;future<2u;future++){
        clock_restart();
        uint64_t raw=raw0;
        for(unsigned k=0;k<3;k++)batch_rx(k,&raw,1,ap0,false,false,false);
        annibale_motion_snapshot_v1 start=legacy_motion(1);
        uint64_t rejected=ssc_clock_rejected, rebased=ssc_clock_rebases, anchors=ssc_clock_anchors;
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_OBSERVE_BASELINE)
        struct ssc_motion_diag init=ssc_gyro.diag;
#endif
        for(unsigned i=0;i<4;i++){
            uint64_t healthy=raw0+two_raw+(uint64_t)i*step_raw;
            uint64_t arr=ap0+two_ap+(uint64_t)i*step_ap;
            batch_rx(0,&healthy,1,arr,false,false,false);
            uint64_t bad = future ? healthy+two_raw : raw0+(i+1)*96000ULL;
            batch_rx(1,&bad,1,arr,false,false,false);
            batch_rx(2,&healthy,1,arr,false,false,false);
            assert(legacy_motion(0).received_at==arr&&legacy_motion(2).received_at==arr);
            annibale_motion_snapshot_v1 stuck=legacy_motion(1);
            assert(stuck.sequence==start.sequence&&stuck.received_at==start.received_at);
        }
        assert(ssc_clock_rejected==rejected+4&&ssc_clock_rebases==rebased&&ssc_clock_anchors==anchors);
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_OBSERVE_BASELINE)
        assert(ssc_gyro.diag.reject_past-init.reject_past==(future?0u:4u));
        assert(ssc_gyro.diag.reject_future-init.reject_future==(future?4u:0u));
        assert((future?ssc_gyro.diag.max_future:ssc_gyro.diag.max_past)>=annibale_hw_ticks_to_mach(19200000));
        assert(ssc_gyro.diag.reports-init.reports==4&&ssc_gyro.diag.report_samples-init.report_samples==4);
        assert(ssc_gyro.diag.max_ap_gap>=two_ap);
        char row[1152];
        int z=ssc_motion_diag_format(&ssc_gyro,row,sizeof(row));
        assert(z>0&&(size_t)z<sizeof(row)&&strstr(row,"raw_hz_assumed=19200000"));
        assert(strstr(row,gPEClockFrequencyInfo.timebase_frequency_hz==24000000?"ap_hz=24000000":"ap_hz=19200000"));
        assert(strstr(row,"report_age_valid=1")&&strstr(row,"report_age=0 sample_age_valid=1")&&
            strstr(row,"reject_past=")&&strstr(row,"reject_future="));
        struct ssc_motion_diag nochange=ssc_gyro.diag;
        uint64_t truncated=raw0+two_raw+4*step_raw;
        batch_rx(1,&truncated,1,ap0+two_ap+4*step_ap,false,false,true);
        assert(!memcmp(&ssc_gyro.diag,&nochange,sizeof(nochange)));
#endif
        uint64_t good[2]={raw0+two_raw+4*step_raw,raw0+two_raw+4*step_raw+96000};
        uint64_t goodat=ap0+two_ap+4*step_ap+annibale_hw_ticks_to_mach(96000);
        batch_rx(1,good,2,goodat,false,false,false);
        struct annibale_motion_drain_v2 g=clock_drain(1,start.sequence,2,0);
        assert(g.samples[0].ssc_ticks==good[0]&&g.samples[1].ssc_ticks==good[1]&&
            g.samples[1].sample.received_at==goodat&&g.samples[1].sample.sequence==start.sequence+2);
        assert(ssc_clock_rejected==rejected+4&&ssc_clock_rebases==rebased&&ssc_clock_anchors==anchors);
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_OBSERVE_BASELINE)
        assert(ssc_gyro.diag.max_batch_raw_span>=96000&&ssc_gyro.diag.max_batch_samples>=2);
        assert(ssc_gyro.diag.mapped==init.mapped+2);
        if(future)assert(ssc_gyro.diag.report_span_restarts==init.report_span_restarts+1);
#endif
        printf("CLOCK_REJECT_CONTROL direction=%s rejected=4 stale_gyro=4 healthy_other=8 recovered=2\n",
            future ? "future" : "past");
        ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    }
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_OBSERVE_BASELINE)
    clock_restart();
    /* An initial malformed time span cannot establish an anchor. */
    struct ssc_motion_diag init=ssc_accel.diag;
    uint64_t far[2]={raw0,raw0+19200000};
    batch_rx(0,far,2,ap0,false,false,false);
    assert(!ssc_qtimer_anchor.valid&&ssc_accel.diag.reject_no_anchor==init.reject_no_anchor+2);
    uint64_t good=raw0+38400000ULL;
    batch_rx(0,&good,1,ap0+two_ap,false,false,false);
    assert(ssc_qtimer_anchor.valid);
    uint64_t poison=UINT64_MAX;
    batch_rx(0,&poison,1,ap0+two_ap+step_ap,false,false,false);
    /* No map is representable: keep anchor and distinguish from age. */
    assert(ssc_accel.diag.reject_arithmetic==init.reject_arithmetic+1);
    uint64_t dup=good,late=good-1;
    batch_rx(0,&dup,1,ap0+two_ap+2*step_ap,false,false,false);
    batch_rx(0,&late,1,ap0+two_ap+2*step_ap,false,false,false);
    assert(ssc_accel.diag.duplicates==init.duplicates+1&&ssc_accel.diag.late==init.late+1);
    const uint32_t xyz[3]={0x3f800000u,0,0};
    uint64_t next=good+96000;
    ssc_handle_motion_sample(&ssc_accel,&ssc_accel.suid,xyz,3,3,&next,NULL);
    assert(ssc_accel.diag.reject_no_report==init.reject_no_report+1);
    uint64_t rejected=ssc_accel.diag.reject_no_anchor+ssc_accel.diag.reject_arithmetic+
        ssc_accel.diag.reject_no_report+ssc_accel.diag.reject_past+ssc_accel.diag.reject_future;
    assert(rejected==init.reject_no_anchor+init.reject_arithmetic+init.reject_no_report+
        init.reject_past+init.reject_future+4);
    ssc_qrtr_server(NULL,false,QMI_SVC_SNS_CLIENT,1,0,5,30);
    assert(!ssc_accel.diag.first_raw&&!ssc_accel.diag.last_ap&&ssc_accel.diag.reports>init.reports);
    char row[1152];
    assert(ssc_motion_diag_format(&ssc_accel,row,sizeof(row))>0&&strstr(row,"available=0")&&
        strstr(row,"raw_span=0 ap_span=0 report_age_valid=0"));
    /* Worst decimal-field widths cannot exceed the actual sysctl buffer. */
    struct ssc_motion_stream wide={0};
    memset(&wide.diag,0xff,sizeof(wide.diag));
    int n=ssc_motion_diag_format(&wide,row,sizeof(row));
    assert(n>0&&(size_t)n<sizeof(row));
    struct ssc_motion_stream *const streams[]={&ssc_accel,&ssc_gyro,&ssc_mag};
    uint64_t sum=0,mapped_only=0,untimed=0,late_count=0,duplicates=0;
    for(unsigned k=0;k<3;k++){
        const struct ssc_motion_diag *d=&streams[k]->diag;
        sum+=d->reject_past+d->reject_future+d->reject_no_anchor+d->reject_arithmetic+d->reject_no_report;
        mapped_only+=d->unmapped;untimed+=d->untimed;late_count+=d->late;duplicates+=d->duplicates;
    }
    assert(sum==ssc_clock_rejected&&mapped_only==ssc_clock_unmapped&&untimed==ssc_clock_untimed&&
        late_count==ssc_clock_late&&duplicates==ssc_clock_duplicates);
    puts("PASS: reject partition, actual complete-report stats, readonly formatting, service lifetime");
#endif
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_NATIVE_ONLY)
    gPEClockFrequencyInfo.timebase_frequency_hz=19200000;
#endif
    waffle=false;
}

int main(void) {
    /* 1. ADSP IPCRTR node 5 + bidirectional open + DTB intents */
    assert(QRTR_NODE_ADSP == 5u);
    adsp_ipcrtr_reset();
    adsp_ipcrtr_request_open();
    adsp_ipcrtr_their_cid = 9u;
    adsp_ipcrtr_our_ack = true;
    assert(adsp_ipcrtr_note_ready() && !adsp_ipcrtr_note_ready());
    assert(g_intent_count == 10u && g_intent_sizes[0] == 0x800u && g_intent_sizes[9] == 0x4400u);

    /* 2. TX framing & error paths (non-blocking intent path: never re-enters glink_poll_rx) */
    (void)glink_take_their_intent;
    uint8_t payload[20];
    for (uint32_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(0xa0u + i);
    g_poll_rx_calls = 0; g_intent_req_calls = 0;
    assert(adsp_qrtr_send(payload, 20u) == EAGAIN);
    assert(g_intent_req_calls == 1u && g_poll_rx_calls == 0u);
    glink_add_their_intent(&adsp_ipcrtr_intents, 77u, 256u);
    assert(adsp_qrtr_send(payload, sizeof(payload)) == 0 && g_last_tx_len == 36u && g_poll_rx_calls == 0u);
    assert(adsp_qrtr_send(payload, glink_our_q_size) == EMSGSIZE);
    /* Intent 77 is now busy -> next send returns EAGAIN without calling glink_poll_rx() */
    assert(adsp_qrtr_send(payload, 20u) == EAGAIN && g_intent_req_calls == 2u && g_poll_rx_calls == 0u);
    /* Complete intent 77 with reuse=true -> EIO on glink_q_write returns intent to free */
    glink_complete_their_intent(&adsp_ipcrtr_intents, 77u, true);
    g_q_write_ok = false; assert(adsp_qrtr_send(payload, 20u) == EIO && g_poll_rx_calls == 0u); g_q_write_ok = true;
    assert(adsp_qrtr_send(payload, 20u) == 0 && g_poll_rx_calls == 0u);
    glink_complete_their_intent(&adsp_ipcrtr_intents, 77u, false);

    /* 3. Fragmented RX reassembly across ring wrap + oversize recovery */
    uint8_t expect[120];
    for (uint32_t i = 0; i < sizeof(expect); i++) expect[i] = (uint8_t)(i * 3u + 7u);
    uint32_t q_sz = sizeof(g_smem), r0 = q_sz - 32u;
    for (uint32_t i = 0; i < 64u; i++) g_smem[(r0 + 16u + i) % q_sz] = expect[i];
    uint8_t *out_buf = NULL; uint32_t out_len = 0;
    adsp_ipcrtr_rx_chunk(GLINK_TX_DATA, 9u, 0u, q_sz, r0, 64u, 56u, &out_buf, &out_len);
    assert(out_buf == NULL);
    for (uint32_t i = 0; i < 56u; i++) g_smem[(128u + 16u + i) % q_sz] = expect[64u + i];
    adsp_ipcrtr_rx_chunk(GLINK_TX_DATA_CONT, 9u, 0u, q_sz, 128u, 56u, 0u, &out_buf, &out_len);
    assert(out_buf != NULL && out_len == 120u && memcmp(out_buf, expect, 120u) == 0);
    free(out_buf); out_buf = NULL; out_len = 0;
    adsp_ipcrtr_rx_chunk(GLINK_TX_DATA, 9u, 0u, q_sz, 0u, 100u, ADSP_IPCRTR_REASM_MAX, &out_buf, &out_len);
    adsp_ipcrtr_rx_chunk(GLINK_TX_DATA_CONT, 9u, 0u, q_sz, 0u, 100u, 0u, &out_buf, &out_len);
    assert(out_buf == NULL);

    /* 4. XPU reserved + connectivity pin hard-deny guard */
    const uint32_t blocked[] = { 16, 17, 18, 19, 36, 37, 38, 39, 48, 49, 50, 51, 74 };
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) assert(scan_pin_forbidden(blocked[i]));
    const uint32_t allowed[] = { 8, 9, 12, 13, 20, 21, 70, 71, 72, 73, 76, 77, 80, 81, 82, 83, 206, 207 };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) assert(!scan_pin_forbidden(allowed[i]));

    /* 5. Integer-only IEEE-754 float32 -> u32 */
    assert(ssc_f32_bits_to_u32(0x00000000u, 100000u) == 0u);      /* 0.0 */
    assert(ssc_f32_bits_to_u32(0xc0a00000u, 100000u) == 0u);      /* -5.0 */
    assert(ssc_f32_bits_to_u32(0x3f000000u, 100000u) == 0u);      /* 0.5 */
    assert(ssc_f32_bits_to_u32(0x3f800000u, 100000u) == 1u);      /* 1.0 */
    assert(ssc_f32_bits_to_u32(0x43af2000u, 100000u) == 350u);    /* 350.25 */
    assert(ssc_f32_bits_to_u32(0x7f800000u, 100000u) == 100000u); /* +Inf */
    assert(ssc_f32_bits_to_u32(0x7fc00000u, 100000u) == 0u);      /* NaN */

    _Static_assert(sizeof(struct annibale_environment_snapshot_v1) == 48, "environment snapshot ABI");
    _Static_assert(sizeof(struct annibale_environment_snapshot_v2) == 144, "environment v2 ABI");
    _Static_assert(sizeof(struct annibale_environment_edge_v1) == 16, "environment edge ABI");
    struct annibale_environment_snapshot_v1 env = {0};
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(env.als_received_at == 0 && env.prox_received_at == 0);
    struct annibale_environment_snapshot_v2 env2 = {0};
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V2, &env2) == 0);
    assert(env2.front.als_received_at == 0 && env2.front.prox_received_at == 0);
    assert(env2.valid == 0 && env2.edge_count == 0 && env2.back_received_at == 0);
    struct annibale_sensors_state cal = { .prox_near_thresh = 1041 };
    assert(accel_ioctl(ANNIBALE_SENSORS_CALIBRATE, &cal) == 0);
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(env.als_received_at == 0 && env.prox_received_at == 0);

    /* 6. QMI SNS_CLIENT discovery -> deferred send in sensors_ssc_tick() (zero send inside QRTR callbacks) */
    sensors_ssc_init();
    assert(g_qrtr_lookup_svc == QMI_SVC_SNS_CLIENT && g_qrtr_fresh_calls == 1u && g_qrtr_tx_count == 0u);
    ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 18u);
    assert(g_qrtr_tx_count == 0u); /* no QRTR send inside qrtr_calling callback */
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == 4u && g_qrtr_tx_nodes[0] == 5u && g_qrtr_tx_ports[0] == 18u);

    /* Deliver SUID_EVENT for ambient_light and proximity */
    const uint64_t als_lo = 0x1122334455667788ULL, als_hi = 0x99aabbccddeeff00ULL;
    const uint64_t prox_lo = 0x0102030405060708ULL, prox_hi = 0x090a0b0c0d0e0f10ULL;
    uint8_t ep[80], pb[220], qmi[256];
    {
        uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
        pb_put_fixed64(&sw, 1u, als_lo); pb_put_fixed64(&sw, 2u, als_hi);
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&ew, 1u, "ambient_light", 13u);
        pb_put_len_delim(&ew, 2u, sb, sw.pos);
        size_t plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(ssc_als_suid.valid && ssc_als_suid.low == als_lo && ssc_als_suid.high == als_hi);
        assert(g_qrtr_tx_count == 4u); /* deferred until tick */
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == 5u);
    }
    {
        uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
        pb_put_fixed64(&sw, 1u, prox_lo); pb_put_fixed64(&sw, 2u, prox_hi);
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&ew, 1u, "proximity", 9u);
        pb_put_len_delim(&ew, 2u, sb, sw.pos);
        size_t plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(ssc_prox_suid.valid && ssc_prox_suid.low == prox_lo && g_qrtr_tx_count == 5u);
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == 6u);
    }

    /* Deliver ambient_light SNS_STD_SENSOR_EVENT (packed float32: 350.25f, 1401.0f) */
    {
        uint32_t vals[2] = { 0x43af2000u, 0x44af2000u };
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&ew, 1u, vals, sizeof(vals));
        pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 3u);
        size_t plen = build_event_msg(pb, sizeof(pb), als_lo, als_hi, SNS_STD_SENSOR_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(sensor_state.sample.als_lux == 350u && sensor_state.sample.clear_raw == 1401u);
        assert((sensor_state.sample.source_flags & ANNIBALE_SENSOR_SRC_ADSP_SSC) != 0);
    }

    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(env.als_received_at == clock_ticks && env.prox_received_at == 0);
    uint64_t als_time = clock_ticks++;
    /* Deliver proximity SNS_PROXIMITY_EVENT (NEAR=1, raw_adc=1200 -> FAR=0) */
    {
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_tag(&ew, 1u, 0u); pb_put_varint(&ew, 1u);
        pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 1200u);
        pb_put_tag(&ew, 3u, 0u); pb_put_varint(&ew, 3u);
        size_t plen = build_event_msg(pb, sizeof(pb), prox_lo, prox_hi, SNS_PROXIMITY_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, plen);
        uint32_t previous_raw = sensor_state.sample.prox_raw;
        ssc_qrtr_rx(NULL, 5u, 19u, qmi, qlen);
        assert(sensor_state.sample.prox_raw == previous_raw);
        plen = build_event_msg(pb, sizeof(pb), als_lo, als_hi, SNS_PROXIMITY_MSGID_EVENT, ep, ew.pos);
        qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(sensor_state.sample.prox_raw == previous_raw);
        plen = build_event_msg(pb, sizeof(pb), prox_lo, prox_hi, SNS_PROXIMITY_MSGID_EVENT, ep, ew.pos);
        qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(sensor_state.sample.prox_near == 1u && sensor_state.sample.prox_distance_mm == 0u && sensor_state.sample.prox_raw == 1200u);

        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
        assert(env.als_received_at == als_time && env.prox_received_at == clock_ticks);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V2, &env2) == 0);
        assert((env2.valid & ANNIBALE_ENV_VALID_FRONT_ALS) != 0);
        assert(env2.edge_count == 1 && env2.edges[0].near == 1 && env2.edges[0].sequence == 0);
        uint64_t near_time = clock_ticks++;
        struct pb_writer ew2 = { ep, sizeof(ep), 0, false };
        pb_put_tag(&ew2, 1u, 0u); pb_put_varint(&ew2, 0u);
        pb_put_tag(&ew2, 3u, 0u); pb_put_varint(&ew2, 3u);
        plen = build_event_msg(pb, sizeof(pb), prox_lo, prox_hi, SNS_PROXIMITY_MSGID_EVENT, ep, ew2.pos);
        qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(sensor_state.sample.prox_near == 1u && sensor_state.sample.prox_raw == 1200u);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
        assert(env.prox_received_at == near_time);
        pb_put_tag(&ew2, 2u, 0u); pb_put_varint(&ew2, 0u);
        plen = build_event_msg(pb, sizeof(pb), prox_lo, prox_hi, SNS_PROXIMITY_MSGID_EVENT, ep, ew2.pos);
        qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(sensor_state.sample.prox_near == 0u && sensor_state.sample.prox_distance_mm == 50u && sensor_state.sample.prox_raw == 0u);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V2, &env2) == 0);
        assert(env2.edge_count == 2 && env2.edges[0].near == 1 && env2.edges[1].near == 0);
        assert(env2.edges[1].sequence == 1 && env2.edges[1].received_at == clock_ticks);
    }

    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(env.als_received_at == als_time && env.prox_received_at == clock_ticks && env.sample.prox_raw == 0);
    /* A missing type/status or an unknown near/far value does not advance the snapshot. */
    {
        uint64_t previous = prox_received_at;
        clock_ticks++;
        for (unsigned variant = 0; variant < 3; variant++) {
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            if (variant != 0) {
                pb_put_tag(&ew, 1, 0);
                pb_put_varint(&ew, variant == 2 ? 2u : 1u);
            }
            pb_put_tag(&ew, 2, 0);
            pb_put_varint(&ew, 470);
            if (variant != 1) {
                pb_put_tag(&ew, 3, 0);
                pb_put_varint(&ew, 3);
            }
            size_t len = build_event_msg(pb, sizeof(pb), prox_lo, prox_hi, SNS_PROXIMITY_MSGID_EVENT, ep, ew.pos);
            size_t qlen = build_qmi_ind(qmi, pb, len);
            ssc_qrtr_rx(NULL, 5, 18, qmi, qlen);
            assert(prox_received_at == previous && sensor_state.sample.prox_raw == 0);
        }
    }
    /* Verify QMI_SNS_CLIENT_REPORT_IND is 0x0021 and client_proc_type=1 (APSS) */
    assert(QMI_SNS_CLIENT_REPORT_IND == 0x0021u && QMI_SNS_CLIENT_JUMBO_IND == 0x0022u);
    assert(g_qrtr_tx_lens[0] >= 12u);
    {
        uint8_t want_susp[6] = { 0x1au, 0x04u, 0x08u, 0x01u, 0x10u, 0x00u };
        bool found_susp = false;
        for (size_t i = 0; i + sizeof(want_susp) <= g_qrtr_tx_lens[0]; i++) {
            if (memcmp(g_qrtr_tx_pkts[0] + i, want_susp, sizeof(want_susp)) == 0) found_susp = true;
        }
        assert(found_susp);
    }

    /* 7. accel: integer float -> milli, SUID events routed by source SUID, SNS_STD_SENSOR_CONFIG
     * subscription after the SUID sensor reports accel, samples, and a fresh start after SSC restart. */
    assert(ssc_f32_bits_to_milli(0x411ce80au) == 9806 && ssc_f32_bits_to_milli(0xc11ce80au) == -9806);
    assert(ssc_f32_bits_to_milli(0x3f000000u) == 500 && ssc_f32_bits_to_milli(0u) == 0);
    assert(ssc_f32_bits_to_milli(0x501502f9u) == INT32_MAX && ssc_f32_bits_to_milli(0xd01502f9u) == -INT32_MAX);
    assert(ssc_f32_bits_to_milli(0x7fc00000u) == 0);
    const uint64_t acc_lo = 0x2122232425262728ULL, acc_hi = 0x3132333435363738ULL;
    {
        /* msg 768 from the ambient_light SUID is its physical config event, never a SUID answer. */
        uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
        pb_put_fixed64(&sw, 1u, acc_lo); pb_put_fixed64(&sw, 2u, acc_hi);
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&ew, 1u, "accel", 5u);
        pb_put_len_delim(&ew, 2u, sb, sw.pos);
        uint32_t cfg_before = ssc_cfg_logs;
        size_t plen = build_event_msg(pb, sizeof(pb), als_lo, als_hi, SNS_STD_SENSOR_MSGID_PHYS_CFG, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(!ssc_accel.suid.valid && ssc_cfg_logs == cfg_before + 1u);
        /* The SUID sensor's own update for "accel" (register_updates) starts the stream. */
        plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_EVENT, ep, ew.pos);
        qlen = build_qmi_ind(qmi, pb, plen);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(ssc_accel.suid.valid && ssc_accel.suid.low == acc_lo && ssc_accel.suid.high == acc_hi);
        uint32_t tx_before = g_qrtr_tx_count;
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == tx_before + 1u);
        const uint8_t want_msgid[5] = { 0x15u, 0x01u, 0x02u, 0x00u, 0x00u };       /* msg_id 513 */
        const uint8_t want_rate[5] = { 0x0du, 0x00u, 0x00u, 0xa0u, 0x41u };        /* sample_rate 20.0 (K90) */
        bool has_id = false, has_rate = false;
        for (size_t i = 0; i + 5u <= g_qrtr_tx_lens[tx_before]; i++) {
            has_id |= memcmp(g_qrtr_tx_pkts[tx_before] + i, want_msgid, 5u) == 0;
            has_rate |= memcmp(g_qrtr_tx_pkts[tx_before] + i, want_rate, 5u) == 0;
        }
        assert(has_id && has_rate);
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == tx_before + 1u); /* subscribed once */
    }
    {
        struct annibale_accel_snapshot_v1 before = {0}, after = {0};
        assert(ssc_motion_snapshot(&ssc_accel, &before, false) == EAGAIN);
        uint32_t vals[3] = { 0u, 0xc11ce80au, 0x3f000000u };
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&ew, 1u, vals, sizeof(vals));
        pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 3u);
        size_t plen = build_event_msg(pb, sizeof(pb), acc_lo, acc_hi, SNS_STD_SENSOR_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, plen);
        uint32_t lux_before = sensor_state.sample.als_lux;
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(ssc_accel.sample.sequence == 1u && ssc_accel.sample.sensor_xyz_milli[0] == 0 && ssc_accel.sample.sensor_xyz_milli[1] == -9806 && ssc_accel.sample.sensor_xyz_milli[2] == 500);
        assert(sensor_state.sample.als_lux == lux_before);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V1, &before) == ENOTTY);
        accel_diag_enabled = 2;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V1, &before) == ENOTTY);
        accel_diag_enabled = 1;
        mock_euid = 501;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V1, &before) == EPERM);
        assert(before.sequence == 0);
        mock_euid = 0;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V1, &before) == 0);
        struct annibale_motion_snapshot_v2 timed_acc;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V2, &timed_acc) == 0);
        assert(!memcmp(&timed_acc.sample, &before, sizeof(before)) &&
               timed_acc.flags == ANNIBALE_MOTION_HAS_SSC_TICKS && timed_acc.ssc_ticks == 999999);
        assert(before.sequence == 1 && before.received_at == mach_absolute_time() && before.ssc_status == 3);
        const uint32_t nan_xyz[3] = { 0x7fc00000u, 0u, 0u };
        const uint32_t inf_xyz[3] = { 0u, 0xff800000u, 0u };
        ssc_handle_motion_sample(&ssc_accel, &ssc_accel.suid, nan_xyz, 3u, 1u, NULL, NULL);
        ssc_handle_motion_sample(&ssc_accel, &ssc_accel.suid, inf_xyz, 3u, 1u, NULL, NULL);
        assert(ssc_accel.sample.sequence == 1);
        assert(before.sensor_xyz_milli[0] == 0 && before.sensor_xyz_milli[1] == -9806 && before.sensor_xyz_milli[2] == 500);
        assert(ssc_motion_snapshot(&ssc_accel, &after, false) == 0 && memcmp(&before, &after, sizeof(before)) == 0);
    }
    {
        /* mag + SPU virtual ID / event ioctls */
        const uint64_t mag_lo = 0x4142434445464748ULL, mag_hi = 0x5152535455565758ULL;
        uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
        pb_put_fixed64(&sw, 1u, mag_lo); pb_put_fixed64(&sw, 2u, mag_hi);
        struct pb_writer ew = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&ew, 1u, "mag", 3u);
        pb_put_len_delim(&ew, 2u, sb, sw.pos);
        uint32_t tx_before = g_qrtr_tx_count;
        mag_diag_enabled = 1;
        size_t plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH,
            SNS_SUID_MSGID_EVENT, ep, ew.pos);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, build_qmi_ind(qmi, pb, plen));
        assert(ssc_mag.suid.valid && ssc_mag.suid.low == mag_lo && ssc_mag.suid.high == mag_hi);
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == tx_before + 1u);
        uint32_t vals[3] = { 0x41200000u, 0xc1200000u, 0x00000000u };
        struct pb_writer sample_writer = { ep, sizeof(ep), 0, false };
        pb_put_len_delim(&sample_writer, 1u, vals, sizeof(vals));
        pb_put_tag(&sample_writer, 2u, 0u); pb_put_varint(&sample_writer, 3u);
        plen = build_event_msg(pb, sizeof(pb), mag_lo, mag_hi, SNS_STD_SENSOR_MSGID_EVENT,
            ep, sample_writer.pos);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, build_qmi_ind(qmi, pb, plen));
        assert(ssc_mag.sample.sequence == 1u && ssc_mag.sample.sensor_xyz_milli[0] == 10000 &&
            ssc_mag.sample.sensor_xyz_milli[1] == -10000 && ssc_mag.sample.sensor_xyz_milli[2] == 0);
        struct annibale_motion_snapshot_v2 mag_snapshot;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_MAG_V2, &mag_snapshot) == 0);
        assert(mag_snapshot.sample.sequence == 1u);
        mag_diag_enabled = 0;

        /* SPU virtual ID + FastPath event ioctl gate and dispatch */
        uint64_t spu_id = 0x100000420ULL;
        mock_euid = 501;
        assert(accel_ioctl(ANNIBALE_SENSORS_SET_SPU_ID, &spu_id) == EPERM);
        struct annibale_spu_event sev = { .registry_id = spu_id, .length = 52 };
        assert(accel_ioctl(ANNIBALE_SENSORS_SPU_EVENT, &sev) == EPERM);
        mock_euid = 0;
        assert(accel_ioctl(ANNIBALE_SENSORS_SET_SPU_ID, &spu_id) == 0 && g_mock_spu_id == spu_id);
        sev.length = 0;
        assert(accel_ioctl(ANNIBALE_SENSORS_SPU_EVENT, &sev) == EINVAL);
        sev.length = sizeof(sev.data) + 1u;
        assert(accel_ioctl(ANNIBALE_SENSORS_SPU_EVENT, &sev) == EINVAL);
        sev.length = 52u;
        assert(accel_ioctl(ANNIBALE_SENSORS_SPU_EVENT, &sev) == 0);
        assert(g_mock_spu_ev_id == spu_id && g_mock_spu_ev_len == 52u);
    }
    {
        ssc_qrtr_server(NULL, false, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 19u);
        assert(ssc_srv_up && ssc_als_suid.valid && ssc_prox_suid.valid && ssc_accel.suid.valid);
        clock_ticks++;
        int injected_lux = 220;
        struct sysctl_req request = { .newptr = &injected_lux };
        assert(sysctl_als_lux(NULL, NULL, 0, &request) == 0);
        /* SSC restart: SUIDs are dropped, the next arrival looks everything up again. */
        ssc_qrtr_server(NULL, false, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 18u);
        assert(!ssc_als_suid.valid && !ssc_prox_suid.valid && !ssc_accel.suid.valid);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
        assert(env.als_received_at == clock_ticks && env.prox_received_at == 0 && env.sample.als_lux == 220);
        struct annibale_accel_snapshot_v1 snap = {0};
        assert(ssc_motion_snapshot(&ssc_accel, &snap, false) == EAGAIN && snap.sequence == 0);
        ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 18u);
        uint32_t tx_before = g_qrtr_tx_count;
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == tx_before + 4u);
        struct ssc_suid accel = { .low = acc_lo, .high = acc_hi, .valid = true };
        uint32_t xyz[3] = { 0x3f000000u, 0u, 0xc11ce80au };
        ssc_handle_motion_sample(&ssc_accel, &accel, xyz, 3u, 3u, NULL, NULL);
        assert(ssc_motion_snapshot(&ssc_accel, &snap, false) == EAGAIN && ssc_accel.sample.sequence == 1);
        ssc_accel.suid = accel;
        assert(ssc_motion_snapshot(&ssc_accel, &snap, false) == EAGAIN);
        ssc_handle_motion_sample(&ssc_accel, &accel, xyz, 3u, 3u, NULL, NULL);
        assert(ssc_motion_snapshot(&ssc_accel, &snap, false) == 0 && snap.sequence == 2);
        assert(snap.sensor_xyz_milli[0] == 500 && snap.sensor_xyz_milli[2] == -9806);
    }

    gyro_diag_enabled = 1;
    ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 19u);
    uint32_t gyro_lookup_start = g_qrtr_tx_count;
    fail_attempt = send_attempts + 5;
    send_failure = EAGAIN;
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == gyro_lookup_start + 4u);
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == gyro_lookup_start + 5u);

    const uint8_t want_gyro[] = {0x0a, 4, 'g', 'y', 'r', 'o', 0x10, 1};
    bool asked_gyro = false;
    unsigned last_lookup = g_qrtr_tx_count - 1;
    for (size_t i = 0; i + sizeof(want_gyro) <= g_qrtr_tx_lens[last_lookup]; i++) {
        asked_gyro |= memcmp(&g_qrtr_tx_pkts[last_lookup][i], want_gyro, sizeof(want_gyro)) == 0;
    }
    assert(asked_gyro);
    const uint64_t gyro_lo = 0x125u, gyro_hi = 0x569u;
    {
        uint8_t suid[24];
        struct pb_writer sw = {suid, sizeof(suid), 0, false};
        pb_put_fixed64(&sw, 1, gyro_lo);
        pb_put_fixed64(&sw, 2, gyro_hi);
        struct pb_writer ew = {ep, sizeof(ep), 0, false};
        pb_put_len_delim(&ew, 1, "gyro", 4);
        pb_put_len_delim(&ew, 2, suid, sw.pos);
        size_t len = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH,
            SNS_SUID_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, len);
        ssc_qrtr_rx(NULL, 5u, 19u, qmi, qlen);
        assert(ssc_gyro.suid.valid && ssc_gyro.suid.low == gyro_lo);
        assert(g_qrtr_tx_count == gyro_lookup_start + 5);
        fail_attempt = send_attempts + 1;
        send_failure = ENOMEM;
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == gyro_lookup_start + 5);
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == gyro_lookup_start + 6);
        const uint8_t cfg_id[] = {0x15, 1, 2, 0, 0};
        const uint8_t rate[] = {0x0d, 0, 0, 0xa0, 0x41};
        unsigned packet = g_qrtr_tx_count - 1;
        bool has_id = false, has_rate = false;
        for (size_t i = 0; i + 5 <= g_qrtr_tx_lens[packet]; i++) {
            has_id |= memcmp(&g_qrtr_tx_pkts[packet][i], cfg_id, sizeof(cfg_id)) == 0;
            has_rate |= memcmp(&g_qrtr_tx_pkts[packet][i], rate, sizeof(rate)) == 0;
        }
        assert(g_qrtr_tx_nodes[packet] == 5 && g_qrtr_tx_ports[packet] == 19 && has_id && has_rate);
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == gyro_lookup_start + 6);
    }
    {
        annibale_motion_snapshot_v1 snap = {0};
        gyro_diag_enabled = 0;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == ENOTTY);
        gyro_diag_enabled = 1;
        mock_euid = 501;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == EPERM);
        mock_euid = 0;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == EAGAIN);
        uint32_t xyz[3] = {0x3f000000u, 0xbf800000u, 0};
        struct pb_writer ew = {ep, sizeof(ep), 0, false};
        pb_put_len_delim(&ew, 1, xyz, sizeof(xyz));
        pb_put_tag(&ew, 2, 0);
        pb_put_varint(&ew, 3);
        size_t len = build_event_msg(pb, sizeof(pb), gyro_lo, gyro_hi, SNS_STD_SENSOR_MSGID_EVENT, ep, ew.pos);
        size_t qlen = build_qmi_ind(qmi, pb, len);
        ssc_qrtr_rx(NULL, 5u, 18u, qmi, qlen);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == EAGAIN);
        ssc_qrtr_rx(NULL, 5u, 19u, qmi, qlen);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == 0);
        assert(snap.sequence == 1 && snap.received_at == mach_absolute_time() && snap.ssc_status == 3);
        assert(snap.sensor_xyz_milli[0] == 500 && snap.sensor_xyz_milli[1] == -1000 && snap.sensor_xyz_milli[2] == 0);
        assert(ssc_accel.sample.sequence == 2);
        struct annibale_motion_snapshot_v2 timed;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V2, &timed) == 0);
        assert(!memcmp(&snap, &timed.sample, sizeof(snap)) && timed.ssc_ticks == 999999 &&
               timed.flags == ANNIBALE_MOTION_HAS_SSC_TICKS);
        uint32_t seq = snap.sequence;
        uint8_t timed_event[128];
        struct pb_writer outer = {pb, sizeof(pb), len, false};
        struct pb_writer inner = {timed_event, sizeof(timed_event), 0, false};
        pb_put_fixed32(&inner, 1, SNS_STD_SENSOR_MSGID_EVENT);
        pb_put_len_delim(&inner, 3, ep, ew.pos);
        size_t without_time = inner.pos;
        pb_put_fixed64(&inner, 2, 0);
        pb_put_len_delim(&outer, 2, timed_event, inner.pos);
        assert(!inner.overflow && !outer.overflow);
        qlen = build_qmi_ind(qmi, pb, outer.pos);
        ssc_qrtr_rx(NULL, 5, 19, qmi, qlen);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V2, &timed) == 0);
        assert(timed.sample.sequence == seq + 2 && timed.ssc_ticks == 0 &&
               timed.flags == ANNIBALE_MOTION_HAS_SSC_TICKS);
        outer.pos = len;
        pb_put_len_delim(&outer, 2, timed_event, without_time);
        qlen = build_qmi_ind(qmi, pb, outer.pos);
        ssc_qrtr_rx(NULL, 5, 19, qmi, qlen);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V2, &timed) == 0);
        assert(timed.sample.sequence == seq + 4 && timed.ssc_ticks == 0 && timed.flags == 0);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == 0 &&
               !memcmp(&snap, &timed.sample, sizeof(snap)));
        mock_euid = 501;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V2, &timed) == EPERM);
        mock_euid = 0;
        gyro_diag_enabled = 0;
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V2, &timed) == ENOTTY);
        gyro_diag_enabled = 1;
        ssc_qrtr_server(NULL, false, QMI_SVC_SNS_CLIENT, 1, 0, 5, 19);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V2, &timed) == EAGAIN);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == EAGAIN);
    }

    /* Completion from the old service must not clear work for a new service at the same port. */
    ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1, 0, 5, 20);
    uint32_t delivered = g_qrtr_tx_count;
    fail_attempt = send_attempts + 1;
    send_failure = EMSGSIZE;
    on_send_failure = replace_service_during_send;
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == delivered);
    on_send_failure = NULL;
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == delivered + 5);
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == delivered + 5);

    /* A rejected local request does not keep the other lookups pending. */
    ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1, 0, 5, 21);
    delivered = g_qrtr_tx_count;
    fail_attempt = send_attempts + 2;
    send_failure = EMSGSIZE;
    sensors_ssc_tick();
    assert(g_qrtr_tx_count == delivered + 4);
    unsigned attempts_after_error = send_attempts;
    sensors_ssc_tick();
    assert(send_attempts == attempts_after_error);

    /* Polling with no front sample must not publish the last SSC or calibration values. */
    uint64_t prev_als = als_received_at, prev_prox = prox_received_at;
    hw_i2c_mode = 1;
    sensor_state.als_scale_milli = 1000;
    front_online = back_online = true;
    back_ok = true;
    clock_ticks++;
    poll_hardware_sensors();
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(sensor_state.back_als_lux > 0 && env.als_received_at == prev_als && env.prox_received_at == prev_prox);
    front_ok = true;
    poll_hardware_sensors();
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(env.als_received_at == clock_ticks && env.prox_received_at == clock_ticks);
    assert(env.sample.als_lux == 16 && env.sample.prox_raw == 7);

    struct annibale_sensor_sample injected = {.timestamp = 42, .als_lux = 40};
    clock_ticks++;
    assert(accel_ioctl(ANNIBALE_SENSORS_SET_STATE, &injected) == 0);
    assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, &env) == 0);
    assert(env.als_received_at == clock_ticks && env.prox_received_at == clock_ticks);
    assert(env.sample.timestamp == 42 && env.sample.als_lux == 40);
    /* Truncated / malformed QMI & protobuf fuzzing */
    uint8_t bad[16] = { QMI_HDR_TYPE_IND, 1, 0, 0x21, 0, 9, 0, 0x02, 6, 0, 4, 0, 0xff, 0xff, 0xff, 0xff };
    for (size_t n = 0; n <= sizeof(bad); n++) {
        ssc_qrtr_rx(NULL, 5u, 18u, bad, n);
    }

    /* 8. OnePlus 12 (waffle): 200 Hz IMU, proto3 zero-omitted prox FAR, rear ALS V2, uid 501 reads */
    {
        waffle = true;
        waffle_sensors_ext = 1u;
        accel_diag_enabled = 0;
        gyro_diag_enabled = 1;
        mag_diag_enabled = 0;
        g_qrtr_tx_count = 0;
        ssc_qrtr_server(NULL, true, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 30u);
        sensors_ssc_tick();
        assert(g_qrtr_tx_count == SSC_SENSOR_COUNT); /* all waffle sensors enabled */
        g_qrtr_tx_count = 0;

        /* Accel on waffle subscribes at 200.0 Hz (0x43480000) and is readable by uid 501 */
        const uint64_t w_acc_lo = 0x71001ULL, w_acc_hi = 0x72001ULL;
        const uint64_t w_prx_lo = 0x71002ULL, w_prx_hi = 0x72002ULL;
        const uint64_t w_bak_lo = 0x71003ULL, w_bak_hi = 0x72003ULL;
        {
            uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
            pb_put_fixed64(&sw, 1u, w_acc_lo); pb_put_fixed64(&sw, 2u, w_acc_hi);
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            pb_put_len_delim(&ew, 1u, "accel", 5u);
            pb_put_len_delim(&ew, 2u, sb, sw.pos);
            size_t plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_EVENT, ep, ew.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            sensors_ssc_tick();
            assert(g_qrtr_tx_count == 1u);
            const uint8_t want_200hz[5] = { 0x0du, 0x00u, 0x00u, 0x48u, 0x43u };
            bool has_200hz = false;
            for (size_t i = 0; i + 5u <= g_qrtr_tx_lens[0]; i++) {
                has_200hz |= memcmp(g_qrtr_tx_pkts[0] + i, want_200hz, 5u) == 0;
            }
            assert(has_200hz);
        }
        {
            uint32_t vals[3] = { 0x3f800000u, 0x00000000u, 0x411ce80au };
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            pb_put_len_delim(&ew, 1u, vals, sizeof(vals));
            pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 3u);
            size_t plen = build_event_msg(pb, sizeof(pb), w_acc_lo, w_acc_hi, SNS_STD_SENSOR_MSGID_EVENT, ep, ew.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            mock_euid = 501;
            annibale_motion_snapshot_v1 wsnap = {0};
            assert(accel_ioctl(ANNIBALE_SENSORS_GET_ACCEL_V1, &wsnap) == 0);
            assert(wsnap.sensor_xyz_milli[0] == 1000 && wsnap.sensor_xyz_milli[2] == 9806);
            mock_euid = 0;
        }
        /* Independent readers: backlog exceeds retained history, 32-sample ABI pages, cursor wrap. */
        {
            struct annibale_motion_drain_v1 d = { .sensor = ANNIBALE_MOTION_SENSOR_ACCEL };
            assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &d) == 0 && d.count == 1);
            uint32_t start = d.samples[0].sequence;
            const uint32_t xyz[3] = { 0, 0, 0x411ce80a };
            for (unsigned i = 0; i < SSC_MOTION_HISTORY+8u; i++) {
                clock_ticks++;
                ssc_handle_motion_sample(&ssc_accel, &ssc_accel.suid, xyz, 3u, 3u, NULL, NULL);
            }
            d.since_sequence = start;
            for(unsigned i=0;i<SSC_MOTION_HISTORY;i+=32u) {
                assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &d) == 0 &&
                    d.dropped == (i==0?8u:0u) && d.count == 32u);
                for(unsigned j=0;j<32u;j++)
                    assert(d.samples[j].sequence==start+9u+i+j);
                d.since_sequence=d.samples[31].sequence;
            }
            assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &d) == 0 && !d.count);
            d.since_sequence = ssc_accel.sample.sequence = UINT32_MAX-1u;
            ssc_accel.used = 0;
            for (unsigned i = 0; i < 3; i++) ssc_handle_motion_sample(&ssc_accel, &ssc_accel.suid, xyz, 3, 3, NULL, NULL);
            assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &d) == 0 && !d.dropped && d.count == 3);
            assert(d.samples[0].sequence == UINT32_MAX && d.samples[1].sequence == 1u && d.samples[2].sequence == 2u);
            d.sensor = 3; assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &d) == EINVAL);
            waffle = false; assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &d) == ENOTTY); waffle = true;
        }
        /* Color requires meaningful data on the distinct explicit CCT SUID, not three floats of lux. */
        {
            struct annibale_color_snapshot_v1 color;
            assert(accel_ioctl(ANNIBALE_SENSORS_GET_COLOR_V1, &color) == EAGAIN);
            ssc_color_suids[0] = (struct ssc_suid){ 61, 62, true };
            uint32_t val = 0x45cb2000u; /* 6500.0 */
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            pb_put_fixed32(&ew, 1u, val);
            pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 3u);
            size_t plen = build_event_msg(pb,sizeof(pb),61,62,1025,ep,ew.pos);
            ssc_qrtr_rx(NULL,5,30,qmi,build_qmi_ind(qmi,pb,plen));
            assert(accel_ioctl(ANNIBALE_SENSORS_GET_COLOR_V1,&color)==0);
            assert(color.cct_kelvin==6500 && color.flags==ANNIBALE_COLOR_HAS_CCT && color.sequence==1);
            clock_ticks+=38400001ULL;
            assert(accel_ioctl(ANNIBALE_SENSORS_GET_COLOR_V1,&color)==EAGAIN);

        }
        /* Waffle mag_cal shares message 1022 with other SUIDs. */
        {
            ssc_mag.suid = (struct ssc_suid){ 51, 52, true };
            ssc_mag_cal_suid = (struct ssc_suid){ 53, 54, true };
            assert(ssc_motion_rate(SSC_MAG) == 0x42480000u);
            uint32_t vals[3] = { 0x42a80000u, 0, 0 }; /* 84 uT */
            ssc_handle_motion_sample(&ssc_mag, &ssc_mag.suid, vals, 3, 3, NULL, NULL);
            int32_t x = ssc_mag.sample.sensor_xyz_milli[0];
            vals[0] = 0x42ac0000u; /* 86 uT */
            ssc_handle_motion_sample(&ssc_mag, &ssc_mag.suid, vals, 3, 3, NULL, NULL);
            assert(ssc_mag.sample.sensor_xyz_milli[0] - x == 2000);
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            pb_put_len_delim(&ew, 1u, vals, sizeof(vals));
            pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 3u);
            size_t plen = build_event_msg(pb, sizeof(pb), 51, 52, 1022, ep, ew.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            assert(!ssc_mag_cal_seen);
            plen = build_event_msg(pb, sizeof(pb), 53, 54, 1022, ep, ew.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            assert(ssc_mag_cal_seen && ssc_mag_bias_milli[0] == 86000);
            const uint32_t zeros[3] = {0};
            ew.pos = 0;
            pb_put_len_delim(&ew, 1u, zeros, sizeof(zeros));
            pb_put_tag(&ew, 2u, 0u); pb_put_varint(&ew, 3u); /* not cal status */
            plen=build_event_msg(pb,sizeof(pb),53,54,1022,ep,ew.pos);
            ssc_qrtr_rx(NULL,5,30,qmi,build_qmi_ind(qmi,pb,plen));
            assert(ssc_mag_bias_milli[0] == 86000);
            pb_put_tag(&ew, 4u, 0u); pb_put_varint(&ew, 3u);
            plen=build_event_msg(pb,sizeof(pb),53,54,1022,ep,ew.pos);
            ssc_qrtr_rx(NULL,5,30,qmi,build_qmi_ind(qmi,pb,plen));
            assert(ssc_mag_cal_seen && ssc_mag_bias_milli[0] == 0);
        }
        /* Waffle proto3 proximity FAR with omitted zero fields must still transition NEAR -> FAR */
        {
            uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
            pb_put_fixed64(&sw, 1u, w_prx_lo); pb_put_fixed64(&sw, 2u, w_prx_hi);
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            pb_put_len_delim(&ew, 1u, "proximity", 9u);
            pb_put_len_delim(&ew, 2u, sb, sw.pos);
            size_t plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_EVENT, ep, ew.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            /* NEAR */
            struct pb_writer near_w = { ep, sizeof(ep), 0, false };
            pb_put_tag(&near_w, 1u, 0u); pb_put_varint(&near_w, 1u);
            plen = build_event_msg(pb, sizeof(pb), w_prx_lo, w_prx_hi, SNS_PROXIMITY_MSGID_EVENT, ep, near_w.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            assert(sensor_state.sample.prox_near == 1u);
            /* FAR with all default-zero fields omitted (empty payload) */
            plen = build_event_msg(pb, sizeof(pb), w_prx_lo, w_prx_hi, SNS_PROXIMITY_MSGID_EVENT, ep, 0u);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            assert(sensor_state.sample.prox_near == 0u && sensor_state.sample.prox_distance_mm == 50u);
        }
        /* Waffle rear ALS updates back_received_at & back_als_lux in GET_ENVIRONMENT_V2 */
        {
            uint8_t sb[24]; struct pb_writer sw = { sb, sizeof(sb), 0, false };
            pb_put_fixed64(&sw, 1u, w_bak_lo); pb_put_fixed64(&sw, 2u, w_bak_hi);
            struct pb_writer ew = { ep, sizeof(ep), 0, false };
            pb_put_len_delim(&ew, 1u, "ambient_light_rear", 18u);
            pb_put_len_delim(&ew, 2u, sb, sw.pos);
            size_t plen = build_event_msg(pb, sizeof(pb), SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_EVENT, ep, ew.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            clock_ticks++;
            uint32_t vals[2] = { 0x43480000u, 0x44480000u }; /* 200.0 lux, 800.0 raw */
            struct pb_writer bw = { ep, sizeof(ep), 0, false };
            pb_put_len_delim(&bw, 1u, vals, sizeof(vals));
            pb_put_tag(&bw, 2u, 0u); pb_put_varint(&bw, 3u);
            plen = build_event_msg(pb, sizeof(pb), w_bak_lo, w_bak_hi, SNS_STD_SENSOR_MSGID_EVENT, ep, bw.pos);
            ssc_qrtr_rx(NULL, 5u, 30u, qmi, build_qmi_ind(qmi, pb, plen));
            assert(accel_ioctl(ANNIBALE_SENSORS_GET_ENVIRONMENT_V2, &env2) == 0);
            assert(env2.back_received_at == clock_ticks && env2.back_als_lux == 200u && env2.back_raw == 800u);
            assert((env2.valid & ANNIBALE_ENV_VALID_BACK_RAW) != 0);
        }
        /* Phase 5C: dark-screen pause stops display-dependent streams (accel/ALS/mag) via
         * SNS_CLIENT_MSGID_DISABLE (10), keeps proximity running, and cleanly resumes on wake. */
        {
            sensors_ssc_tick(); /* subscribe proximity & rear ALS discovered above */
            assert((ssc_streaming & (1u << SSC_ACCEL)) != 0u);
            assert((ssc_streaming & (1u << SSC_PROX)) != 0u);
            g_qrtr_tx_count = 0;
            uint32_t stops0 = ssc_sleep_stops, resumes0 = ssc_sleep_resumes;
            mock_display_off = true;
            sensors_ssc_tick();
            assert(g_qrtr_tx_count > 0u);
            assert((ssc_streaming & (1u << SSC_ACCEL)) == 0u);
            assert((ssc_streaming & (1u << SSC_PROX)) != 0u); /* prox stays active for calls */
            assert(ssc_sleep_stops > stops0);
            /* Verify at least one outbound QMI packet carries fixed32 msg_id = 10 (DISABLE) */
            const uint8_t dis_tag[5] = { 0x15u, 0x0au, 0x00u, 0x00u, 0x00u };
            bool saw_disable = false;
            for (uint32_t t = 0; t < g_qrtr_tx_count; t++) {
                for (size_t i = 0; i + 5u <= g_qrtr_tx_lens[t]; i++) {
                    if (memcmp(g_qrtr_tx_pkts[t] + i, dis_tag, 5u) == 0) saw_disable = true;
                }
            }
            assert(saw_disable);

            /* Wake display -> stopped streams re-subscribe and pending_gap is armed */
            g_qrtr_tx_count = 0;
            mock_display_off = false;
            sensors_ssc_tick();
            assert((ssc_streaming & (1u << SSC_ACCEL)) != 0u);
            assert((ssc_streaming & (1u << SSC_PROX)) != 0u);
            assert(ssc_sleep_resumes == resumes0 + 1u);
            assert(ssc_accel.pending_gap);
        }
        /* Bounds guard on adsp_ipcrtr_rx_chunk (Phase 5C aligned 64-bit SMEM copy) */
        {
            uint8_t *bad_buf = NULL;
            uint32_t bad_len = 0;
            adsp_ipcrtr_rx_chunk(GLINK_TX_DATA, 9u, 0u, 0u, 0u, 16u, 0u, &bad_buf, &bad_len);
            assert(bad_buf == NULL && bad_len == 0u);
            adsp_ipcrtr_rx_chunk(GLINK_TX_DATA, 9u, SMEM_SIZE, 64u, 0u, 16u, 0u, &bad_buf, &bad_len);
            assert(bad_buf == NULL && bad_len == 0u);
        }
        struct annibale_motion_drain_v1 reset_d = {.sensor = 0};
        struct annibale_color_snapshot_v1 reset_c;
        _Static_assert(sizeof(struct annibale_motion_drain_v1) == 1040, "motion ABI");
        _Static_assert(sizeof(struct annibale_color_snapshot_v1) == 56, "color ABI");
        ssc_qrtr_server(NULL, false, QMI_SVC_SNS_CLIENT, 1u, 0u, 5u, 30u);
        assert(accel_ioctl(ANNIBALE_SENSORS_DRAIN_MOTION_V1, &reset_d) == EAGAIN);
        assert(accel_ioctl(ANNIBALE_SENSORS_GET_COLOR_V1, &reset_c) == EAGAIN);
        waffle = false;
    }

    test_clock_batch();
    test_clock_recovery();
    test_clock_recovery_expiry();
    test_waffle_oscillating_lag();
    test_clock_reject_observations();
#if !defined(SSC_CLOCK_SCALE_BASELINE) && !defined(SSC_CLOCK_OBSERVE_BASELINE)
    test_clock_diag_snapshot_concurrent();
#endif
#ifndef SSC_CLOCK_NATIVE_ONLY
    test_clock_scaled_mach_replay();
#ifndef SSC_CLOCK_SCALE_BASELINE
    test_clock_scaled_boundaries();
#endif
#else
    assert(!annibale_mach_timebase_scaled()&&
        annibale_hw_ticks_to_mach(96000)==96000&&annibale_mach_interval_to_hw(96000)==96000);
    puts("PASS: non-ARM64E compile uses native 19.2MHz Mach units");
#endif
    printf("PASS: annibale_adsp_ipcrtr + sensors XPU guard + SNS_CLIENT SSC + SPU/V2 (ASan+UBSan)\n");
    return 0;
}
"""


def extract_scan_forbidden(text: str) -> str:
    start = text.index("static bool\nscan_pin_forbidden(")
    end = text.index("\nstatic void\nparse_scan_boot_arg(", start)
    return text[start:end]


def verify_spu_timesync(td: Path) -> None:
    """Regression check for SpringBoard wake crash: AppleSPUTimesync must expose all 4 64-bit keys statically and dynamically."""
    spu_text = SPU_CPP.read_text()
    for required in (
        '"ap"',
        '"ap-cont"',
        '"spu"',
        '"calendar"',
        "buildTimesyncDict",
        "mach_continuous_time",
        "clock_get_calendar_nanotime",
        "using IOService::copyProperty;",
        "copyProperty(const char *aKey) const",
        "copyProperty(const OSSymbol *aKey) const",
        "copyProperty(const OSString *aKey) const",
    ):
        assert required in spu_text, f"AnnibaleSPU.cpp missing required timesync symbol/key: {required}"

    cls_start = spu_text.index("class AppleSPUTimesync : public IOService")
    cls_end = spu_text.index("class AppleSPU : public IOService", cls_start)
    impl_start = spu_text.index("static OSDictionary *\nbuildTimesyncDict(")
    impl_end = spu_text.index("bool\nAppleSPU::start(", impl_start)

    cpp_harness = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, sup)
#define kIOServiceSynchronous 0
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)

typedef unsigned long clock_sec_t;
typedef uint32_t clock_nsec_t;
static uint64_t fake_abs = 1000000ULL;
static uint64_t fake_cont = 2000000ULL;
static clock_sec_t fake_cal_sec = 1766534400UL;
static clock_nsec_t fake_cal_nsec = 123456789U;
static uint64_t mach_absolute_time(void) { return fake_abs; }
static uint64_t mach_continuous_time(void) { return fake_cont; }
static void clock_get_calendar_nanotime(clock_sec_t *s, clock_nsec_t *ns) { *s = fake_cal_sec; *ns = fake_cal_nsec; }

struct OSObject {
    mutable int refcount = 1;
    virtual ~OSObject() = default;
    void retain() const { refcount++; }
    void release() const { if (--refcount == 0) delete this; }
};
struct OSNumber : OSObject {
    uint64_t value = 0;
    unsigned bits = 0;
    static OSNumber *withNumber(unsigned long long v, unsigned b) {
        auto *n = new OSNumber;
        n->value = (uint64_t)v;
        n->bits = b;
        return n;
    }
};
struct OSString : OSObject {
    std::string s;
    static OSString *withCString(const char *c) { auto *o = new OSString; o->s = c; return o; }
    bool isEqualTo(const char *c) const { return c != nullptr && s == c; }
};
struct OSSymbol : OSString {
    static const OSSymbol *withCString(const char *c) { auto *o = new OSSymbol; o->s = c; return o; }
};
struct OSDictionary : OSObject {
    std::map<std::string, OSObject *> entries;
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    ~OSDictionary() override {
        for (auto &kv : entries) kv.second->release();
    }
    bool setObject(const char *k, OSObject *v) {
        if (!k || !v) return false;
        v->retain();
        if (auto it = entries.find(k); it != entries.end()) it->second->release();
        entries[k] = v;
        return true;
    }
    OSObject *getObject(const char *k) const {
        auto it = entries.find(k);
        return it == entries.end() ? nullptr : it->second;
    }
};
struct IORegistryPlane {};
typedef uint32_t IOOptionBits;

class IOService : public OSObject {
    std::map<std::string, OSObject *> props;
public:
    ~IOService() override {
        for (auto &kv : props) kv.second->release();
    }
    virtual bool start(IOService *) { return true; }
    void registerService(uint32_t = 0) {}
    bool setProperty(const char *k, OSObject *v) {
        if (!k || !v) return false;
        v->retain();
        if (auto it = props.find(k); it != props.end()) it->second->release();
        props[k] = v;
        return true;
    }
    virtual OSObject *copyProperty(const char *aKey) const {
        if (!aKey) return nullptr;
        auto it = props.find(aKey);
        if (it == props.end()) return nullptr;
        it->second->retain();
        return it->second;
    }
    virtual OSObject *copyProperty(const OSSymbol *aKey) const {
        return aKey ? copyProperty(aKey->s.c_str()) : nullptr;
    }
    virtual OSObject *copyProperty(const OSString *aKey) const {
        return aKey ? copyProperty(aKey->s.c_str()) : nullptr;
    }
    virtual OSObject *copyProperty(const char *aKey, const IORegistryPlane *, IOOptionBits = 0) const {
        return copyProperty(aKey);
    }
};
""" + spu_text[cls_start:cls_end] + "\n" + spu_text[impl_start:impl_end] + r"""

static void check_timesync_dict(OSObject *obj, uint64_t exp_abs, uint64_t exp_cont, uint64_t exp_cal) {
    assert(obj != nullptr);
    auto *d = dynamic_cast<OSDictionary *>(obj);
    assert(d != nullptr && d->entries.size() == 4);
    auto check_key = [&](const char *k, uint64_t exp) {
        auto *n = dynamic_cast<OSNumber *>(d->getObject(k));
        assert(n != nullptr && n->bits == 64 && n->value == exp);
    };
    check_key("ap", exp_abs);
    check_key("ap-cont", exp_cont);
    check_key("spu", exp_abs);
    check_key("calendar", exp_cal);
    obj->release();
}

int main(void) {
    AppleSPUTimesync *ts = new AppleSPUTimesync;
    IOService provider;
    assert(ts->start(&provider));

    /* Verify static property set by start() */
    OSObject *static_obj = ts->IOService::copyProperty("timesync");
    check_timesync_dict(static_obj, 1000000ULL, 2000000ULL, 1766534400ULL * 1000000000ULL + 123456789ULL);

    /* Advance clocks and verify dynamic copyProperty for all 3 overloads */
    fake_abs = 5555555ULL;
    fake_cont = 7777777ULL;
    fake_cal_sec = 1766534500UL;
    fake_cal_nsec = 987654321U;
    uint64_t exp_cal = (uint64_t)fake_cal_sec * 1000000000ULL + (uint64_t)fake_cal_nsec;

    check_timesync_dict(ts->copyProperty("timesync"), fake_abs, fake_cont, exp_cal);

    const OSSymbol *sym = OSSymbol::withCString("timesync");
    check_timesync_dict(ts->copyProperty(sym), fake_abs, fake_cont, exp_cal);
    sym->release();

    OSString *str = OSString::withCString("timesync");
    check_timesync_dict(ts->copyProperty(str), fake_abs, fake_cont, exp_cal);
    str->release();

    /* Non-timesync keys and NULL keys fall back cleanly to IOService::copyProperty */
    OSNumber *marker = OSNumber::withNumber(42ULL, 32);
    ts->setProperty("other", marker);
    marker->release();
    OSObject *other = ts->copyProperty("other");
    assert(dynamic_cast<OSNumber *>(other) != nullptr && dynamic_cast<OSNumber *>(other)->value == 42ULL);
    other->release();
    assert(ts->copyProperty((const char *)nullptr) == nullptr);
    assert(ts->copyProperty((const OSSymbol *)nullptr) == nullptr);
    assert(ts->copyProperty((const OSString *)nullptr) == nullptr);

    /* 3-arg overload remains unhidden via using IOService::copyProperty */
    IORegistryPlane plane;
    check_timesync_dict(ts->copyProperty("timesync", &plane, 0), fake_abs, fake_cont, exp_cal);

    ts->release();
    printf("PASS: AppleSPUTimesync 4-key timesync static + dynamic copyProperty (ASan+UBSan)\n");
    return 0;
}
"""
    ts_src = td / "test_spu_timesync.cpp"
    ts_exe = td / "test_spu_timesync"
    ts_src.write_text(cpp_harness)
    subprocess.run(
        [
            "clang++",
            "-std=c++20",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Woverloaded-virtual",
            "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer",
            str(ts_src),
            "-o",
            str(ts_exe),
        ],
        check=True,
    )
    subprocess.run([str(ts_exe)], check=True)


def main() -> None:
    # Optional source-faithful negative control: identical test input and
    # platform helper against the actual Wave37 source. Default remains
    # current checkout, including the complete prior regression suite.
    baseline = sys.argv[1:] == ["--clock-scale-baseline"]
    native_only = sys.argv[1:] == ["--clock-native-only"]
    observe_baseline = sys.argv[1:] == ["--clock-observe-baseline"]
    if sys.argv[1:] and not (baseline or native_only or observe_baseline):
        raise SystemExit("usage: test-adsp-ipcrtr-sensors.py [--clock-scale-baseline|--clock-native-only|--clock-observe-baseline]")
    def source(p: Path) -> str:
        if baseline or observe_baseline:
            ref = "14bae8efbd3c6d693e67f92f4c63a540821bc94a" if baseline else "0d6515c79b1c3972a6590b319d13bc6aa54f1e82"
            return subprocess.check_output(
                ["git", "show", ref + ":" + p.relative_to(ROOT).as_posix()],
                cwd=ROOT, text=True)
        return p.read_text()
    ssc_text = source(SSC_INC).replace("#include <sys/annibale_qrtr.h>", "").replace("#include <arm/annibale_mach_timebase.h>", "")
    timebase = source(TIMEBASE_H).replace("#include <machine/config.h>", "").replace("#include <pexpert/pexpert.h>", "")
    sensor_abi = source(SENSORS_H).replace("#include <sys/ioccom.h>", "#include <sys/ioctl.h>")
    sensor_c = source(SENSORS_C)
    begin = sensor_c.index("\tcase ANNIBALE_SENSORS_GET_ACCEL_V1:")
    end = sensor_c.index("\tdefault:", begin)
    env_begin = sensor_c.index("enum environment_channel {")
    env_state = sensor_c[env_begin:sensor_c.index("static int say(", env_begin)]
    code = (
        HARNESS.replace("__TIMEBASE_H__", timebase).replace("__ENV_CHANNELS__", env_state).replace("__ENV_POLL__", sensor_c[sensor_c.index("static void\nupdate_proximity_from_raw_locked("):sensor_c.index("void\nannibale_sensors_report(")]).replace("__SYSCTL_ALS__", sensor_c[sensor_c.index("static int\nsysctl_als_lux("):sensor_c.index("static int\nsysctl_prox_near(")]).replace("__SENSORS_H__", sensor_abi).replace("__INTENTS_INC__", source(INTENTS_INC))
        .replace("__IPCRTR_INC__", source(IPCRTR_INC))
        .replace("__SCAN_FORBIDDEN__", extract_scan_forbidden(source(SCAN_INC)))
        .replace("__SSC_INC__", ssc_text)
        .replace("__ACCEL_IOCTL_CASE__", sensor_c[begin:end])
    )
    with tempfile.TemporaryDirectory() as tmp:
        td = Path(tmp)
        src = td / "test_adsp_ipcrtr_ssc.c"
        exe = td / "test_adsp_ipcrtr_ssc"
        src.write_text(code)
        subprocess.run(
            [
                "clang",
                "-std=c11",
                "-pthread",
                *(["-DSSC_CLOCK_SCALE_BASELINE"] if baseline else []),
                *(["-DSSC_CLOCK_NATIVE_ONLY"] if native_only else []),
                *(["-DSSC_CLOCK_OBSERVE_BASELINE"] if observe_baseline else []),
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
        verify_spu_timesync(td)


if __name__ == "__main__":
    main()
