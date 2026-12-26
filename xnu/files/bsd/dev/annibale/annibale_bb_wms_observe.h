/*
 * Privacy-preserving passive WMS route observations. Definitions follow
 * libqmi data/qmi-service-wms.json and qmi-enums-wms.h (1.38). This
 * classifies existing wire frames; it never emits, modifies or retries an
 * SMS, never decodes its body, and never claims registration is current.
 */
#ifndef ANNIBALE_BB_WMS_OBSERVE_H
#define ANNIBALE_BB_WMS_OBSERVE_H
#include "annibale_bb_qmux.h"

#define BB_WMS_SERVICE 0x05u
enum bb_wms_event {
	BB_WMS_REQ_IMS, BB_WMS_REQ_NONIMS, BB_WMS_REQ_MISSING, BB_WMS_REQ_INVALID,
	BB_WMS_RSP_OK, BB_WMS_RSP_NETWORK_NOT_READY, BB_WMS_RSP_ERROR, BB_WMS_RSP_INVALID,
	BB_WMS_REG_NO_SERVICE, BB_WMS_REG_IN_PROGRESS, BB_WMS_REG_FAILURE,
	BB_WMS_REG_LIMITED, BB_WMS_REG_FULL, BB_WMS_REG_UNKNOWN, BB_WMS_REG_ERROR,
	BB_WMS_REG_INVALID, BB_WMS_COUNT
};

/* Return a single category for a recognized existing message.
 * BB_WMS_COUNT is ignored. A malformed recognized message remains an
 * observation failure, not an invented modem result. */
static inline enum bb_wms_event
bb_wms_observe(const uint8_t *sdu, uint32_t len)
{
	if (!sdu || len < BBQ_SDU_HDR) return BB_WMS_COUNT;
	const uint8_t type = sdu[0];
	const uint16_t msg = (uint16_t)bbq_rd16(sdu + 3);
	const bool raw_req = type == BBQ_REQUEST && msg == 0x0020u;
	const bool raw_rsp = type == BBQ_RESPONSE && msg == 0x0020u;
	const bool reg_rsp = type == BBQ_RESPONSE && msg == 0x004au;
	const bool reg_ind = type == BBQ_INDICATION && msg == 0x004bu;
	if (!raw_req && !raw_rsp && !reg_rsp && !reg_ind) return BB_WMS_COUNT;
	const enum bb_wms_event invalid = raw_req ? BB_WMS_REQ_INVALID :
	    raw_rsp ? BB_WMS_RSP_INVALID : BB_WMS_REG_INVALID;
	if (bbq_rd16(sdu + 5) != len - BBQ_SDU_HDR) return invalid;
	bool result_seen = false, route_seen = false, data_seen = false, reg_seen = false;
	uint16_t result = 0, error = 0;
	uint8_t route = 0, network = 0xffu;
	for (uint32_t at = BBQ_SDU_HDR; at < len;) {
		if (len - at < 3u) return invalid;
		const uint8_t tag = sdu[at];
		const uint32_t width = bbq_rd16(sdu + at + 1u);
		at += 3u;
		if (width > len - at) return invalid;
		if (raw_req && tag == 0x13u) {
			if (route_seen || width != 1u || sdu[at] > 1u) return invalid;
			route_seen = true;
			route = sdu[at];
		} else if (raw_req && tag == 0x01u) {
			/* Verify the length envelope only. Do not read or retain the body. */
			if (data_seen || width < 3u || bbq_rd16(sdu + at + 1u) != width - 3u)
				return invalid;
			data_seen = true;
		} else if ((raw_rsp || reg_rsp) && tag == 0x02u) {
			if (result_seen || width != 4u) return invalid;
			result_seen = true;
			result = (uint16_t)bbq_rd16(sdu + at);
			error = (uint16_t)bbq_rd16(sdu + at + 2u);
			if (result > 1u || ((result == 0u) != (error == 0u))) return invalid;
		} else if ((reg_rsp && tag == 0x10u) || (reg_ind && tag == 0x01u)) {
			if (reg_seen || width != 1u) return invalid;
			reg_seen = true;
			network = sdu[at];
		}
		at += width;
	}
	if (raw_req) {
		if (!data_seen) return invalid;
		if (!route_seen) return BB_WMS_REQ_MISSING;
		return route ? BB_WMS_REQ_IMS : BB_WMS_REQ_NONIMS;
	}
	if ((raw_rsp || reg_rsp) && !result_seen) return invalid;
	if (raw_rsp) return !result ? BB_WMS_RSP_OK :
	    error == 0x0035u ? BB_WMS_RSP_NETWORK_NOT_READY : BB_WMS_RSP_ERROR;
	if (reg_rsp && result != 0u) return BB_WMS_REG_ERROR;
	return reg_seen && network <= 4u ?
	    (enum bb_wms_event)(BB_WMS_REG_NO_SERVICE + network) : BB_WMS_REG_UNKNOWN;
}
/* Independent control observation; stays separate from historical schema=1.
 * 0x47 request only observes the actual 0x11 status-report option and its
 * response result, not a claim that the modem registered or subscribed. */
enum bb_wms_ctl_event {
    BB_WMS_CTL_GET, BB_WMS_CTL_IND_ENABLE, BB_WMS_CTL_IND_DISABLE,
    BB_WMS_CTL_IND_ABSENT, BB_WMS_CTL_IND_ACK_OK, BB_WMS_CTL_IND_ACK_ERROR,
    BB_WMS_CTL_INVALID, BB_WMS_CTL_COUNT
};
static inline enum bb_wms_ctl_event
bb_wms_control_observe(const uint8_t *sdu, uint32_t len)
{
    if (!sdu || len < BBQ_SDU_HDR) return BB_WMS_CTL_COUNT;
    const uint16_t msg = (uint16_t)bbq_rd16(sdu + 3);
    const bool req = sdu[0] == BBQ_REQUEST, rsp = sdu[0] == BBQ_RESPONSE;
    if (!(req && (msg == 0x4au || msg == 0x47u)) && !(rsp && msg == 0x47u)) return BB_WMS_CTL_COUNT;
    if (bbq_rd16(sdu + 5) != len - BBQ_SDU_HDR) return BB_WMS_CTL_INVALID;
    if (req && msg == 0x4au) return len == BBQ_SDU_HDR ? BB_WMS_CTL_GET : BB_WMS_CTL_INVALID;
    bool report_seen = false, result_seen = false;
    uint8_t report = 0;
    uint16_t result = 0, error = 0;
    for (uint32_t at = BBQ_SDU_HDR; at < len;) {
        if (len - at < 3u) return BB_WMS_CTL_INVALID;
        const uint8_t tag = sdu[at];
        const uint32_t n = bbq_rd16(sdu + at + 1u);
        at += 3u;
        if (n > len - at) return BB_WMS_CTL_INVALID;
        if (req && tag == 0x11u) {
            if (report_seen || n != 1u || sdu[at] > 1u) return BB_WMS_CTL_INVALID;
            report_seen = true;
            report = sdu[at];
        } else if (rsp && tag == 0x02u) {
            if (result_seen || n != 4u) return BB_WMS_CTL_INVALID;
            result_seen = true;
            result = (uint16_t)bbq_rd16(sdu + at);
            error = (uint16_t)bbq_rd16(sdu + at + 2u);
            if (result > 1u || ((result == 0u) != (error == 0u))) return BB_WMS_CTL_INVALID;
        }
        at += n;
    }
    if (req) return !report_seen ? BB_WMS_CTL_IND_ABSENT :
        report ? BB_WMS_CTL_IND_ENABLE : BB_WMS_CTL_IND_DISABLE;
    if (!result_seen) return BB_WMS_CTL_INVALID;
    return result ? BB_WMS_CTL_IND_ACK_ERROR : BB_WMS_CTL_IND_ACK_OK;
}
#endif
