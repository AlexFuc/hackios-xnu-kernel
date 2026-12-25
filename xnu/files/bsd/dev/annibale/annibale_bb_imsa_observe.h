/*
 * Read-only IMSA wire observations. Do not infer network registration
 * from NAS or WDS, and never expose strings/identifiers. Public libqmi
 * data/qmi-service-imsa.json and qmi-enums-imsa.h define these messages
 * and enums. No IMS requests, control operations or state synthesis.
 */
#ifndef ANNIBALE_BB_IMSA_OBSERVE_H
#define ANNIBALE_BB_IMSA_OBSERVE_H
#include <stdbool.h>
#include "annibale_bb_qmux.h"

#define BB_IMSA_SERVICE 0x21u
enum bb_imsa_outcome { BB_IMSA_IGNORED, BB_IMSA_INVALID, BB_IMSA_OBSERVED, BB_IMSA_ERROR };
enum bb_imsa_kind { BB_IMSA_REGISTRATION, BB_IMSA_SERVICES };
struct bb_imsa_observation {
	uint32_t kind;
	int32_t registration, sms, voice; /* -1 absent or unrecognized, never success */
	int32_t registration_error; /* optional numeric IMS error, -1 absent */
	uint16_t qmi_error;
};

static inline enum bb_imsa_outcome
bb_imsa_observe(const uint8_t *sdu, uint32_t len, struct bb_imsa_observation *out)
{
	if (!sdu || !out || len < BBQ_SDU_HDR) return BB_IMSA_INVALID;
	const uint8_t type = sdu[0];
	const uint32_t msg = bbq_rd16(sdu + 3);
	const bool response = type == BBQ_RESPONSE;
	const bool indication = type == BBQ_INDICATION;
	const bool reg = (response && msg == 0x0020u) || (indication && msg == 0x0023u);
	const bool svc = (response && msg == 0x0021u) || (indication && msg == 0x0024u);
	if (!reg && !svc) return BB_IMSA_IGNORED;
	if (bbq_rd16(sdu + 5) != len - BBQ_SDU_HDR) return BB_IMSA_INVALID;
	struct bb_imsa_observation next = { reg ? (uint32_t)BB_IMSA_REGISTRATION : (uint32_t)BB_IMSA_SERVICES,
	    -1, -1, -1, -1, 0 };
	const uint8_t reg_tag = response ? 0x12u : 0x11u;
	const uint8_t reg_error_tag = response ? 0x11u : 0x10u;
	uint32_t result_seen = 0, status_seen = 0, result = 0;
	for (uint32_t at = BBQ_SDU_HDR; at < len;) {
		if (len - at < 3u) return BB_IMSA_INVALID;
		const uint8_t tag = sdu[at];
		const uint32_t width = bbq_rd16(sdu + at + 1);
		at += 3u;
		if (width > len - at) return BB_IMSA_INVALID;
		if (response && tag == 0x02u) {
			if (result_seen || width != 4u) return BB_IMSA_INVALID;
			result_seen = 1;
			result = bbq_rd16(sdu + at);
			next.qmi_error = (uint16_t)bbq_rd16(sdu + at + 2);
			if (result > 1u || ((result == 0u) != (next.qmi_error == 0u))) return BB_IMSA_INVALID;
		} else if (reg && tag == reg_tag) {
			if ((status_seen & 1u) || width != 4u) return BB_IMSA_INVALID;
			status_seen |= 1u;
			uint32_t v = bbq_rd32(sdu + at);
			if (v <= 3u) next.registration = (int32_t)v;
		} else if (reg && tag == reg_error_tag) {
			if ((status_seen & 8u) || width != 2u) return BB_IMSA_INVALID;
			status_seen |= 8u;
			next.registration_error = (int32_t)bbq_rd16(sdu + at);
		} else if (svc && (tag == 0x10u || tag == 0x11u)) {
			uint32_t bit = tag == 0x10u ? 2u : 4u;
			if ((status_seen & bit) || width != 4u) return BB_IMSA_INVALID;
			status_seen |= bit;
			uint32_t v = bbq_rd32(sdu + at);
			if (v <= 2u) {
				if (tag == 0x10u) next.sms = (int32_t)v;
				else next.voice = (int32_t)v;
			}
		}
		/* Ignore other fully framed TLVs (including free-form error
		 * text). Their bytes never enter the kernel diagnostic state. */
		at += width;
	}
	if (response && !result_seen) return BB_IMSA_INVALID;
	if (response && result != 0u) {
		next.registration = next.sms = next.voice = next.registration_error = -1;
		*out = next;
		return BB_IMSA_ERROR;
	}
	*out = next;
	return BB_IMSA_OBSERVED;
}
#endif
