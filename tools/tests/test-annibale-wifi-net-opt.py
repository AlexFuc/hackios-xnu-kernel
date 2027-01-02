#!/usr/bin/env python3
"""Host unit tests for Wi-Fi 6 HE, 5 GHz band steering, WCN7850 RX/TX datapath,
lock-free word_lock, Apple80211 channel width, IPA 5.5 DL aggregation & TX batching,
and China Mobile hex ICCID validation."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LX_SRC = ROOT / "wifi/lx/src"
ANN = ROOT / "xnu/files/bsd/dev/annibale"

lx_80211 = (LX_SRC / "lx_80211.c").read_text()
lx_heard = (LX_SRC / "lx_80211_heard.inc").read_text()
lx_join = (LX_SRC / "lx_join.c").read_text()
lx_width = (LX_SRC / "lx_join_width.inc").read_text()
lx_base = (LX_SRC / "lx_base.c").read_text()


def extract_fn(source: str, sig: str) -> str:
    pos = source.index(sig)
    return source[pos : source.index("\n}", pos) + 2] + "\n"


c_src = (
    r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "annibale_net_csum.h"
#include "annibale_bb_qmux.h"
#include "annibale_bb_activation.h"

#define IPA_GSI_HOST_TEST 1
#define QMAP_HDR_LEN 4u
#define QMAP_V5_CSUM_LEN 4u
#define QMAP_NEXT_HEADER 0x40u
static unsigned gsi_db_calls;
static uint64_t gsi_db_last_wp;
static void annibale_gsi_ch_doorbell(unsigned ch, uint64_t wp) {
    (void)ch;
    gsi_db_calls++;
    gsi_db_last_wp = wp;
}
static unsigned qmap_rx_pkts;
static size_t qmap_rx_bytes;
static void annibale_ipa_rx_qmap(const uint8_t *data, size_t len) {
    (void)data;
    qmap_rx_pkts++;
    qmap_rx_bytes += len;
}
#include "annibale_ipa_ep.inc"
#include "annibale_ipa_tx.inc"
#include "annibale_ipa_rx_status.inc"

/* Apple80211 channel width helper */
#define CHANNEL_20MHZ 0x2u
#define CHANNEL_40MHZ 0x4u
#define CHANNEL_80MHZ 0x400u
#define CHANNEL_160MHZ 0x800u
"""
    + extract_fn((ANN / "annibale_apple80211_defs.inc").read_text(), "static inline uint32_t\nchannel_width_flag_from_ies(")
    + r"""
/* word_lock / word_unlock multithreaded stress harness */
#define SLICE_NS 1000000ull
static pthread_mutex_t g_lx_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_lx_cv = PTHREAD_COND_INITIALIZER;
static bool g_odd_tid_mode;
static void *lx_os_thread_self(void) {
    return g_odd_tid_mode ? (void *)1 : (void *)pthread_self();
}
static void lx_os_lock(void) { pthread_mutex_lock(&g_lx_mtx); }
static void lx_os_unlock(void) { pthread_mutex_unlock(&g_lx_mtx); }
static int lx_os_sleep(const void *addr, unsigned long long ns) {
    (void)addr; (void)ns;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 1000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&g_lx_cv, &g_lx_mtx, &ts);
    return 0;
}
static void lx_os_wakeup(const void *addr) { (void)addr; pthread_cond_broadcast(&g_lx_cv); }
static void lx_os_panic(const char *msg) { fprintf(stderr, "PANIC: %s\n", msg); abort(); }
"""
    + lx_base[lx_base.index("#define LX_WORD_WAITERS"):lx_base.index("\nvoid\nsx_init_flags(")]
    + r"""
/* Wi-Fi HE + band steering + A-MSDU + TX sizing harness */
#define ETH_ALEN 6
#define nitems(a) (sizeof(a) / sizeof((a)[0]))
#define bzero(p, n) memset((p), 0, (n))
#define le16_to_cpu(x) (x)
#define cpu_to_le16(x) (x)
#define is_zero_ether_addr(a) (((a)[0]|(a)[1]|(a)[2]|(a)[3]|(a)[4]|(a)[5]) == 0)
enum {
    NL80211_BAND_2GHZ = 0, NL80211_BAND_5GHZ = 1,
    NL80211_IFTYPE_STATION = 2,
    IEEE80211_CHAN_DISABLED = 1,
    IEEE80211_OFFLOAD_ENCAP_ENABLED = 1,
    IEEE80211_TX_CTL_HW_80211_ENCAP = 1,
    IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G = 1 << 1,
    IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G = 1 << 2,
    IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G = 1 << 3,
    IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G = 1 << 4,
    IEEE80211_HE_CAP_PPE_THRES_MAX = 25,
};
static unsigned g_opt_no_he, g_opt_no_5g;
static unsigned lx_os_option(const char *name) {
    if (strcmp(name, "wifi_no_he") == 0) return g_opt_no_he;
    if (strcmp(name, "wifi_no_prefer_5g") == 0) return g_opt_no_5g;
    return 0;
}
static void lx_tell(const char *fmt, ...) { (void)fmt; }
struct ieee80211_he_cap_elem { uint8_t mac_cap_info[6], phy_cap_info[11]; };
struct ieee80211_he_mcs_nss_supp {
    uint16_t rx_mcs_80, tx_mcs_80, rx_mcs_160, tx_mcs_160, rx_mcs_80p80, tx_mcs_80p80;
};
struct ieee80211_sta_he_cap {
    bool has_he;
    struct ieee80211_he_cap_elem he_cap_elem;
    struct ieee80211_he_mcs_nss_supp he_mcs_nss_supp;
    uint8_t ppe_thres[25];
};
struct linuxkpi_ieee80211_channel { unsigned center_freq, band, flags; };
struct ieee80211_supported_band {
    unsigned band;
    struct ieee80211_sta_he_cap he_cap;
};
struct wiphy { struct ieee80211_supported_band *bands[2]; };
struct ieee80211_hw { struct wiphy *wiphy; };
struct ieee80211_bss_conf {
    bool he_support;
    struct { uint32_t params; } he_oper;
    struct { int color, enabled; } he_bss_color;
};
struct ieee80211_vif {
    uint8_t addr[6];
    unsigned offload_flags;
    struct ieee80211_bss_conf bss_conf;
};
struct ieee80211_key_conf { int dummy; };
struct ieee80211_tx_info {
    unsigned flags;
    struct { struct ieee80211_key_conf *hw_key; } control;
};
struct sk_buff {
    uint8_t buf[2048];
    uint8_t *data;
    unsigned len, priority, align_off;
    struct ieee80211_tx_info cb;
};
#define IEEE80211_SKB_CB(s) (&(s)->cb)
struct ieee80211_sta {
    bool wme;
    struct {
        uint8_t rx_nss;
        struct ieee80211_sta_he_cap he_cap;
    } deflink;
};
struct lx_heard {
    uint8_t sender[6], name[32], name_length;
    uint16_t frequency, capability, interval, elements_length;
    int8_t signal;
    uint8_t elements[256];
};
struct lx_target {
    bool found;
    uint8_t address[6];
    uint16_t frequency, capability, interval;
    int8_t signal;
    unsigned elements_length;
    uint8_t elements[256];
};
struct annibale_sta_join {
    uint8_t ssid[32], ssid_length, bssid[6];
    int security;
};
struct lx_rsn_policy { int akm; };
struct lx_radio {
    struct ieee80211_hw hw;
    struct wiphy *wiphy;
    struct ieee80211_vif *vif;
    struct ieee80211_sta *sta;
    struct { struct { struct linuxkpi_ieee80211_channel *chan; } def; } *channel;
    struct ieee80211_key_conf *pairwise_key;
    struct lx_target target;
    struct lx_heard heard[8];
    unsigned heard_count, width, sent, sent_lost, tx_inflight, others;
};
static const struct ieee80211_sta_he_cap *ieee80211_get_he_iftype_cap(
    const struct ieee80211_supported_band *band, int iftype) {
    (void)iftype;
    return band->he_cap.has_he ? &band->he_cap : NULL;
}
static struct linuxkpi_ieee80211_channel g_ch2g = { 2412, NL80211_BAND_2GHZ, 0 };
static struct linuxkpi_ieee80211_channel g_ch5g = { 5180, NL80211_BAND_5GHZ, 0 };
static struct linuxkpi_ieee80211_channel *linuxkpi_ieee80211_get_channel(struct wiphy *w, unsigned f) {
    (void)w;
    if (f < 4000) return &g_ch2g;
    if (f >= 5000) return &g_ch5g;
    return NULL;
}
static unsigned linuxkpi_ieee80211_channel_to_frequency(unsigned ch, unsigned band) {
    return band == NL80211_BAND_2GHZ ? 2407 + 5 * ch : 5000 + 5 * ch;
}
static const char *lx_rsn_select(const uint8_t *e, unsigned l, uint16_t cap, int sec, struct lx_rsn_policy *p) {
    (void)e; (void)l; (void)cap; (void)sec; p->akm = 2; return NULL;
}
static struct sk_buff g_last_tx;
static unsigned g_tx_calls, g_wake_calls;
static bool g_lpi_trusted;
static struct sk_buff *lx_frame_new_aligned(struct lx_radio *r, unsigned len, unsigned align_off, uint8_t **bytes) {
    (void)r;
    memset(&g_last_tx, 0, sizeof(g_last_tx));
    g_last_tx.len = len;
    g_last_tx.align_off = align_off;
    g_last_tx.data = g_last_tx.buf + 128 + align_off;
    *bytes = g_last_tx.data;
    return &g_last_tx;
}
static void lx_frame_send(struct lx_radio *r, struct sk_buff *skb) { (void)r; (void)skb; g_tx_calls++; }
static bool lx_pci_lpi_trusted(void) { return g_lpi_trusted; }
static void lx_pci_wake_rings(void) { g_wake_calls++; }
static unsigned g_eth_rx_calls;
static unsigned g_eth_rx_lens[8];
static void ethernet_frame_received(struct lx_radio *r, const uint8_t *d, unsigned l, bool csum_ok) {
    (void)r; (void)d; assert(!csum_ok);
    if (g_eth_rx_calls < 8) g_eth_rx_lens[g_eth_rx_calls] = l;
    g_eth_rx_calls++;
}
"""
    + extract_fn(lx_80211, "const uint8_t *\nlx_element(")
    + extract_fn(lx_80211, "const uint8_t *\nlx_ext_element(")
    + extract_fn(lx_80211, "bool\nlx_ethernet_send(")
    + extract_fn(lx_heard, "static __attribute__((__noinline__)) bool\nlx_rx_amsdu_deliver(")
    + lx_width[lx_width.index("#ifndef IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT"):]
    + r"""
static volatile uintptr_t g_stress_lock;
static unsigned long g_stress_counter;
static void *stress_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        word_lock(&g_stress_lock);
        g_stress_counter++;
        word_unlock(&g_stress_lock);
    }
    return NULL;
}

static void test_tx_sizing_and_lpi_wake(void) {
    struct ieee80211_vif vif = { .addr = {0x02,1,2,3,4,5}, .offload_flags = 0 };
    struct ieee80211_sta sta = { .wme = true };
    struct lx_radio radio = { .vif = &vif, .sta = &sta };
    uint8_t eth[1514];
    memset(eth, 0x5a, sizeof(eth));
    eth[12] = 0x08; eth[13] = 0x00;

    /* 1514B MTU frame -> 26B QoS + 6B LLC/SNAP + 1502B (etype+payload) = 1534B (NOT 1536B!) */
    g_lpi_trusted = true; g_wake_calls = g_tx_calls = 0;
    assert(lx_ethernet_send(&radio, eth, 1514));
    assert(g_tx_calls == 1 && g_last_tx.len == 1534 && g_last_tx.align_off == 2);
    assert(g_wake_calls == 0); /* suppressed when LPI trusted */

    /* EAPOL still wakes rings even when LPI trusted */
    eth[12] = 0x88; eth[13] = 0x8e;
    assert(lx_ethernet_send(&radio, eth, 113));
    assert(g_last_tx.len == 26 + 6 + 113 - 12 && g_wake_calls == 1);

    /* Non-trusted LPI wakes on data TX */
    eth[12] = 0x08; eth[13] = 0x00;
    g_lpi_trusted = false; g_wake_calls = 0;
    assert(lx_ethernet_send(&radio, eth, 1448));
    assert(g_last_tx.len == 26 + 6 + 1448 - 12 && g_wake_calls == 1);
}

static void test_amsdu_and_csum(void) {
    struct lx_radio radio = { 0 };
    uint8_t mpdu[256];
    memset(mpdu, 0, sizeof(mpdu));
    /* QoS Data with A-MSDU present (qos_ctl bit 7 = 0x80) */
    mpdu[0] = 0x88; mpdu[1] = 0x02; mpdu[24] = 0x80;
    /* Subframe 1: 14B hdr + 12B (8B LLC/SNAP + 4B payload) = 26B, padded to 28B */
    uint8_t *s1 = mpdu + 26;
    s1[0] = 0x02; s1[6] = 0x06; s1[12] = 0x00; s1[13] = 12;
    uint8_t llc[8] = { 0xaa, 0xaa, 0x03, 0, 0, 0, 0x08, 0x00 };
    memcpy(s1 + 14, llc, 8);
    /* Subframe 2 at +28: 14B hdr + 16B (8B LLC + 8B payload) */
    uint8_t *s2 = s1 + 28;
    s2[0] = 0x02; s2[6] = 0x06; s2[12] = 0x00; s2[13] = 16;
    memcpy(s2 + 14, llc, 8);
    g_eth_rx_calls = 0;
    assert(lx_rx_amsdu_deliver(&radio, mpdu, 26 + 28 + 30, true));
    assert(g_eth_rx_calls == 2 && g_eth_rx_lens[0] == 18 && g_eth_rx_lens[1] == 22);

    /* CVE-2020-24588 spoofed DA == rfc1042_hdr rejected */
    memcpy(s1, llc, 6);
    g_eth_rx_calls = 0;
    assert(lx_rx_amsdu_deliver(&radio, mpdu, 26 + 28, true));
    assert(g_eth_rx_calls == 0 && radio.others == 1);

    /* RX checksum classifier: valid IPv4 TCP vs fragmented vs zero UDP csum */
    uint8_t pkt[64];
    memset(pkt, 0, sizeof(pkt));
    pkt[12] = 0x08; pkt[13] = 0x00;
    pkt[14] = 0x45; pkt[16] = 0x00; pkt[17] = 40; pkt[23] = 6;
    uint32_t cval = 0;
    uint32_t fl = annibale_net_rx_csum_flags(pkt, 54, true, &cval);
    assert(fl == (MBUF_CSUM_DID_IP | MBUF_CSUM_IP_GOOD | MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR));
    assert(cval == 0xffffu);
    assert(annibale_net_rx_csum_flags(pkt, 54, false, &cval) == 0);
    pkt[20] = 0x20; /* MF fragment bit */
    assert(annibale_net_rx_csum_flags(pkt, 54, true, &cval) == 0);
    pkt[20] = 0x00; pkt[23] = 17; pkt[17] = 28; /* UDP with csum==0 rejected */
    assert(annibale_net_rx_csum_flags(pkt, 42, true, &cval) == 0);
    pkt[14 + 20 + 6] = 0x12; /* non-zero UDP csum accepted */
    assert(annibale_net_rx_csum_flags(pkt, 42, true, &cval) != 0);
}

static void test_he_and_band_steering(void) {
    struct ieee80211_supported_band b5 = { .band = NL80211_BAND_5GHZ };
    b5.he_cap.has_he = true;
    b5.he_cap.he_cap_elem.phy_cap_info[0] =
        IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G |
        IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
    /* 2x2 MCS 0-11 = 0xfffa */
    b5.he_cap.he_mcs_nss_supp.rx_mcs_80 = 0xfffa;
    b5.he_cap.he_mcs_nss_supp.tx_mcs_80 = 0xfffa;
    b5.he_cap.he_mcs_nss_supp.rx_mcs_160 = 0xfffa;
    b5.he_cap.he_mcs_nss_supp.tx_mcs_160 = 0xfffa;
    struct wiphy phy = { .bands = { NULL, &b5 } };
    struct ieee80211_vif vif = { 0 };
    struct ieee80211_sta sta = { 0 };
    struct lx_radio radio = { .hw = { &phy }, .wiphy = &phy, .vif = &vif, .sta = &sta, .width = 80 };
    __typeof__(*radio.channel) ch = { .def = { &g_ch5g } };
    radio.channel = &ch;

    /* AP advertises HE Cap (Ext 35: 160 MHz capable, 2x2 MCS0-9=0xfff5) + HE Oper (Ext 36: color=7) */
    uint8_t ies[64];
    unsigned n = 0;
    ies[n++] = 255; ies[n++] = 26; ies[n++] = 35;
    memset(ies + n, 0, 17);
    ies[n + 6] = IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G |
                 IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
    n += 17;
    ies[n++] = 0xf5; ies[n++] = 0xff; /* ap rx_mcs_80: 2x2 MCS0-9 */
    ies[n++] = 0xfa; ies[n++] = 0xff; /* ap tx_mcs_80: 2x2 MCS0-11 */
    ies[n++] = 0xf5; ies[n++] = 0xff; /* ap rx_mcs_160 */
    ies[n++] = 0xfa; ies[n++] = 0xff; /* ap tx_mcs_160 */
    ies[n++] = 255; ies[n++] = 7; ies[n++] = 36;
    ies[n++] = 0x01; ies[n++] = 0x02; ies[n++] = 0x03; ies[n++] = 0x07; /* color=7, enabled */
    ies[n++] = 0xfc; ies[n++] = 0xff;

    he_station_abilities(&radio, ies, n);
    assert(sta.deflink.he_cap.has_he);
    assert(vif.bss_conf.he_support);
    assert(sta.deflink.rx_nss == 2);
    assert(sta.deflink.he_cap.he_mcs_nss_supp.rx_mcs_80 == 0xfff5);
    assert(sta.deflink.he_cap.he_mcs_nss_supp.tx_mcs_80 == 0xfffa);
    /* width=80 -> 160 MHz masked off */
    assert((sta.deflink.he_cap.he_cap_elem.phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G) == 0);
    assert(vif.bss_conf.he_bss_color.color == 7 && vif.bss_conf.he_bss_color.enabled == 1);

    /* Association request HE Cap IE at 80 MHz omits 160 MHz MCS set (22B payload), at 160 MHz includes it (26B) */
    memcpy(radio.target.elements, ies, n);
    radio.target.elements_length = n;
    uint8_t req[64];
    unsigned rlen80 = he_request_element(&radio, req);
    assert(rlen80 == 24 && req[0] == 255 && req[1] == 22 && req[2] == 35);
    radio.width = 160;
    unsigned rlen160 = he_request_element(&radio, req);
    assert(rlen160 == 28 && req[0] == 255 && req[1] == 26 && req[2] == 35);

    /* Band steering: 2.4 GHz at -52 dBm vs 5 GHz HE at -62 dBm -> picks 5 GHz even when 2.4 GHz BSSID requested */
    radio.heard_count = 2;
    struct lx_heard *h2 = &radio.heard[0], *h5 = &radio.heard[1];
    memset(radio.heard, 0, sizeof(radio.heard));
    uint8_t bssid2[6] = {0xaa,0,0,0,0,2}, bssid5[6] = {0xaa,0,0,0,0,5};
    memcpy(h2->sender, bssid2, 6); memcpy(h2->name, "Campus", 6); h2->name_length = 6;
    h2->frequency = 2412; h2->signal = -52; h2->elements_length = 2;
    memcpy(h5->sender, bssid5, 6); memcpy(h5->name, "Campus", 6); h5->name_length = 6;
    h5->frequency = 5180; h5->signal = -62; memcpy(h5->elements, ies, n); h5->elements_length = (uint16_t)n;
    struct annibale_sta_join want = { .ssid = "Campus", .ssid_length = 6 };
    memcpy(want.bssid, bssid2, 6);
    bool fb = false;
    assert(select_heard_target(&radio, &want, false, &fb));
    assert(memcmp(radio.target.address, bssid5, 6) == 0 && radio.target.frequency == 5180 && !fb);

    /* Weak 5 GHz (-78 dBm) stays on requested 2.4 GHz (-52 dBm) */
    h5->signal = -78;
    assert(select_heard_target(&radio, &want, false, &fb));
    assert(memcmp(radio.target.address, bssid2, 6) == 0);

    /* SSID-only join (zero BSSID): 2.4 GHz -40 dBm vs 5 GHz HE -45 dBm MUST pick 5 GHz */
    struct annibale_sta_join want_ssid = { .ssid = "Campus", .ssid_length = 6 };
    h2->signal = -40; h5->signal = -45;
    assert(select_heard_target(&radio, &want_ssid, false, &fb));
    assert(memcmp(radio.target.address, bssid5, 6) == 0 && radio.target.frequency == 5180 && !fb);

    /* SSID-only join with wifi_no_prefer_5g=1 reverts to raw strongest RSSI (2.4 GHz -40 dBm) */
    g_opt_no_5g = 1;
    assert(select_heard_target(&radio, &want_ssid, false, &fb));
    assert(memcmp(radio.target.address, bssid2, 6) == 0 && radio.target.frequency == 2412);
    g_opt_no_5g = 0;

    /* SSID-only join with very weak 5 GHz (-78 dBm) picks strong 2.4 GHz (-40 dBm) */
    h5->signal = -78;
    assert(select_heard_target(&radio, &want_ssid, false, &fb));
    assert(memcmp(radio.target.address, bssid2, 6) == 0 && radio.target.frequency == 2412);

    /* Apple80211 channel width decoding from HT/VHT Operation IEs */
    uint8_t w_ies[32];
    memset(w_ies, 0, sizeof(w_ies));
    w_ies[0] = 61; w_ies[1] = 22; w_ies[3] = 5; /* HT40+ */
    assert(channel_width_flag_from_ies(2412, w_ies, 24) == CHANNEL_40MHZ);
    w_ies[24] = 192; w_ies[25] = 5; w_ies[26] = 1; w_ies[27] = 42; w_ies[28] = 0; /* VHT80 */
    assert(channel_width_flag_from_ies(5180, w_ies, 31) == CHANNEL_80MHZ);
    w_ies[28] = 50; /* VHT160 revised encoding */
    assert(channel_width_flag_from_ies(5180, w_ies, 31) == CHANNEL_160MHZ);
}

static void test_ipa_and_iccid(void) {
    /* IPA 5.5 6 KiB DL aggregation config: time_limit=5 (500 us), sw_eof_active=true */
    struct ipa_ep_cfg cfgs[2];
    assert(ipa_ep_build_wan_cfgs(cfgs, 4, 4, false, 6, 0) == 0);
    assert(cfgs[1].aggr.aggr_en == IPA_EP_AGGR_ENABLE);
    assert(cfgs[1].aggr.aggr_type == IPA_EP_AGGR_TYPE_GENERIC);
    assert(cfgs[1].aggr.byte_limit == 6 && cfgs[1].aggr.time_limit == 5 && cfgs[1].aggr.sw_eof_active);
    assert(ipa_ep_build_wan_cfgs(cfgs, 4, 4, false, 0, 0) == 0);
    assert(cfgs[1].aggr.aggr_en == IPA_EP_AGGR_DISABLED && cfgs[1].aggr.time_limit == 0);

    /* Multi-packet IPA 5.5 status + QMAP aggregate + empty EOF status */
    uint8_t reasm[256], aggr_buf[256];
    struct ipa_wan_rx rx;
    assert(ipa_wan_rx_init(&rx, IPA_WAN_RX_STATUS_55_QMAP, reasm, sizeof(reasm), IPA_EP_WAN_RX, 31) == 0);
    memset(aggr_buf, 0, sizeof(aggr_buf));
    size_t pos = 0;
    for (int p = 0; p < 3; p++) {
        aggr_buf[pos + 0] = 0x01;
        aggr_buf[pos + 4] = 24; /* 4B QMAP + 20B IP */
        aggr_buf[pos + 6] = 2;
        aggr_buf[pos + 30] = IPA_EP_WAN_RX;
        pos += 32;
        aggr_buf[pos + 0] = 0; aggr_buf[pos + 1] = 1; aggr_buf[pos + 2] = 0; aggr_buf[pos + 3] = 20;
        pos += 24;
    }
    /* Trailing empty EOF status (pkt_len == 0) */
    aggr_buf[pos + 0] = 0x01; aggr_buf[pos + 6] = 2; aggr_buf[pos + 30] = IPA_EP_WAN_RX;
    pos += 32;
    qmap_rx_pkts = 0; qmap_rx_bytes = 0;
    assert(ipa_wan_rx_feed(&rx, aggr_buf, pos) == 0);
    assert(qmap_rx_pkts == 3 && qmap_rx_bytes == 72);

    /* Batched TX commit: 8 packets -> 1 doorbell */
    uint8_t xfer[512], pool[16 * 64];
    uint16_t slot_buf[32];
    bool buf_busy[16];
    struct ipa_tx_ring tx = {
        .xfer_va = xfer, .xfer_pa = 0x1000, .xfer_len = sizeof(xfer), .ch_id = 11,
        .pool_va = pool, .pool_pa = 0x2000, .buf_stride = 64, .buf_cap = 64, .buf_count = 16,
        .slot_buf = slot_buf, .buf_busy = buf_busy,
    };
    assert(ipa_tx_ring_reset(&tx) == 0);
    gsi_db_calls = 0;
    for (int i = 0; i < 8; i++) {
        unsigned buf = 0; uint8_t *dst = NULL;
        assert(ipa_tx_reserve_buf(&tx, 24, &buf, &dst) == 0);
        assert(ipa_tx_commit_buf_nodbell(&tx, buf, 24) == 0);
    }
    assert(gsi_db_calls == 0 && tx.inflight == 8);
    ipa_tx_ring_doorbell(&tx);
    assert(gsi_db_calls == 1 && gsi_db_last_wp == 0x1000 + 8 * 16);

    /* China Mobile hex ICCID acceptance + blank/invalid rejection */
    uint8_t out[10];
    const uint8_t cmcc_hex[10] = { 0x98, 0x68, 0x00, 0xab, 0xcd, 0x12, 0x34, 0x56, 0x78, 0xf9 };
    assert(bba_iccid_from_ef(cmcc_hex, 10, out) == 1 && out[0] == 0x89 && out[3] == 0xba);
    const uint8_t blank_ff[10] = { 0x98, 0x68, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    assert(bba_iccid_from_ef(blank_ff, 10, out) == 0);
    const uint8_t bad_mii[10] = { 0x12, 0x68, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    assert(bba_iccid_from_ef(bad_mii, 10, out) == 0);
}

static void test_word_lock_stress(void) {
    /* Synthetic odd thread ID (void *)1 uncontended lock/unlock */
    volatile uintptr_t w = 0;
    g_odd_tid_mode = true;
    word_lock(&w);
    assert((w & LX_WORD_WAITERS) == 0 && w != 0);
    word_unlock(&w);
    assert(w == 0);
    g_odd_tid_mode = false;

    /* 4-thread concurrent stress */
    pthread_t th[4];
    g_stress_lock = 0; g_stress_counter = 0;
    for (int i = 0; i < 4; i++) assert(pthread_create(&th[i], NULL, stress_worker, NULL) == 0);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    assert(g_stress_counter == 80000 && g_stress_lock == 0);
}

int main(void) {
    test_tx_sizing_and_lpi_wake();
    test_amsdu_and_csum();
    test_he_and_band_steering();
    test_ipa_and_iccid();
    test_word_lock_stress();
    printf("wifi+ipa+bb optimization tests: ALL PASSED\n");
    return 0;
}
"""
)

with tempfile.TemporaryDirectory() as td:
    src = Path(td) / "test.c"
    exe = Path(td) / "test"
    src.write_text(c_src)
    subprocess.run(
        [
            "clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
            "-pthread", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I", str(ANN), str(src), "-o", str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
