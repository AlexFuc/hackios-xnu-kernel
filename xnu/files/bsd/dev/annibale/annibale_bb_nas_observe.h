/*
 * Passive NAS radio evidence on an already admitted modem reply/indication.
 * Source: libqmi data/qmi-service-nas.json (0x4f/0x51 and 0x4d/0x4e).
 * Vendor-only preference (0x73/0x74) and NR raw bit are deliberately
 * labeled raw, not asserted as carrier registration. No location, operator,
 * subscriber identifiers, arbitrary strings, requests or data mutation.
 */
#ifndef ANNIBALE_BB_NAS_OBSERVE_H
#define ANNIBALE_BB_NAS_OBSERVE_H
#include "annibale_bb_qmux.h"

#define BB_NAS_RSRP_UNKNOWN (-999)
enum bb_nas_obs_kind { BB_NAS_SIGNAL, BB_NAS_SYSTEM, BB_NAS_PREF, BB_NAS_KIND_COUNT };
enum bb_nas_obs_result { BB_NAS_OBS_IGNORED, BB_NAS_OBS_INVALID, BB_NAS_OBS_ERROR, BB_NAS_OBS_OK };
struct bb_nas_observation {
    int32_t lte_rsrp, nr_rsrp;
    int32_t lte_service, nr_service, lte_domain, nr_domain;
    int32_t lte_voice_raw, ims_voice_raw, nr_vendor_bit_raw;
    int32_t pref_mode_raw, pref_low2_raw;
    int32_t qmi_error, type;
};
static inline enum bb_nas_obs_kind
bb_nas_obs_kind_for(const uint8_t *sdu, uint32_t len)
{
    if (!sdu || len < BBQ_SDU_HDR) return BB_NAS_KIND_COUNT;
    const uint32_t msg = bbq_rd16(sdu + 3);
    const bool rsp = sdu[0] == BBQ_RESPONSE, ind = sdu[0] == BBQ_INDICATION;
    if ((rsp && msg == 0x4fu) || (ind && msg == 0x51u)) return BB_NAS_SIGNAL;
    if ((rsp && msg == 0x4du) || (ind && msg == 0x4eu)) return BB_NAS_SYSTEM;
    if ((rsp && msg == 0x73u) || (ind && msg == 0x74u)) return BB_NAS_PREF;
    return BB_NAS_KIND_COUNT;
}
static inline struct bb_nas_observation
bb_nas_observation_unknown(void)
{
    struct bb_nas_observation o = {BB_NAS_RSRP_UNKNOWN, BB_NAS_RSRP_UNKNOWN,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    return o;
}
static inline int32_t
bb_nas_rsrp_value(const uint8_t *p)
{
    /* Exact signed dBm from the wire. Reserved/out-of-range encodings
     * never become valid measurements or zero-strength claims. */
    const int32_t v = (int16_t)bbq_rd16(p);
    return v >= -160 && v <= -20 ? v : BB_NAS_RSRP_UNKNOWN;
}
static inline enum bb_nas_obs_result
bb_nas_observe(const uint8_t *sdu, uint32_t len, struct bb_nas_observation *out)
{
    const enum bb_nas_obs_kind kind = bb_nas_obs_kind_for(sdu, len);
    if (kind == BB_NAS_KIND_COUNT) return BB_NAS_OBS_IGNORED;
    if (!out || bbq_rd16(sdu + 5) != len - BBQ_SDU_HDR) return BB_NAS_OBS_INVALID;
    const bool rsp = sdu[0] == BBQ_RESPONSE;
    struct bb_nas_observation next = bb_nas_observation_unknown();
    next.type = sdu[0];
    unsigned seen = 0;
    uint16_t result = 0;
    for (uint32_t at = BBQ_SDU_HDR; at < len;) {
        if (len - at < 3u) return BB_NAS_OBS_INVALID;
        const uint8_t tag = sdu[at];
        const uint32_t n = bbq_rd16(sdu + at + 1u);
        at += 3u;
        if (n > len - at) return BB_NAS_OBS_INVALID;
        const uint8_t *v = sdu + at;
        unsigned bit = 0;
        if (rsp && tag == 0x02u) {
            bit = 1u;
            if (n != 4u) return BB_NAS_OBS_INVALID;
            result = (uint16_t)bbq_rd16(v);
            next.qmi_error = (int32_t)bbq_rd16(v + 2u);
            if (result > 1u || ((result == 0u) != (next.qmi_error == 0))) return BB_NAS_OBS_INVALID;
        } else if (kind == BB_NAS_SIGNAL) {
            if (tag == 0x14u) {
                bit = 2u;
                if (n != 6u) return BB_NAS_OBS_INVALID;
                next.lte_rsrp = bb_nas_rsrp_value(v + 2u);
            } else if (tag == 0x17u) {
                bit = 4u;
                if (n != 4u) return BB_NAS_OBS_INVALID;
                next.nr_rsrp = bb_nas_rsrp_value(v);
            }
        } else if (kind == BB_NAS_SYSTEM) {
            const uint8_t nr_status = rsp ? 0x4au : 0x4cu, nr_domain = rsp ? 0x4bu : 0x4du;
            const uint8_t nr_vendor = rsp ? 0x58u : 0x5au;
            if (tag == 0x14u || tag == nr_status) {
                bit = tag == 0x14u ? 2u : 4u;
                if (n != 3u) return BB_NAS_OBS_INVALID;
                int32_t value = v[0] <= 4u ? v[0] : -1;
                if (tag == 0x14u) next.lte_service = value;
                else next.nr_service = value;
            } else if (tag == 0x18u || tag == nr_domain) {
                bit = tag == 0x18u ? 8u : 16u;
                /* Only documented prefix/domain; ignore every later byte
                 * including location and operator information. */
                if (n < 2u || v[0] > 1u) return BB_NAS_OBS_INVALID;
                int32_t value = v[0] && v[1] <= 4u ? v[1] : -1;
                if (tag == 0x18u) next.lte_domain = value;
                else next.nr_domain = value;
            } else if (tag == 0x21u || (rsp && tag == 0x29u) || tag == nr_vendor) {
                bit = tag == 0x21u ? 32u : tag == 0x29u ? 64u : 128u;
                if (n != 1u) return BB_NAS_OBS_INVALID;
                int32_t value = v[0] <= 1u ? v[0] : -1;
                if (tag == 0x21u) next.lte_voice_raw = value;
                else if (tag == 0x29u) next.ims_voice_raw = value;
                else next.nr_vendor_bit_raw = value;
            }
        } else if (tag == (rsp ? 0x10u : 0x01u)) {
            bit = 2u;
            if (n != 9u) return BB_NAS_OBS_INVALID;
            next.pref_mode_raw = v[0];
            next.pref_low2_raw = v[1] & 3u;
        }
        if (bit && (seen & bit)) return BB_NAS_OBS_INVALID;
        seen |= bit;
        at += n;
    }
    if (rsp && !(seen & 1u)) return BB_NAS_OBS_INVALID;
    if (rsp && result != 0u) {
        int32_t error = next.qmi_error;
        next = bb_nas_observation_unknown();
        next.type = sdu[0];
        next.qmi_error = error;
        *out = next;
        return BB_NAS_OBS_ERROR;
    }
    *out = next;
    return BB_NAS_OBS_OK;
}
#endif
