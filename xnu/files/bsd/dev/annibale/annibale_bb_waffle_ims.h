/*
 * Waffle SM8650 Dual-SIM / NR SA host-bound UIM & NAS helpers.
 * Portable C11/C++17 (zero kernel headers, zero PII): included by
 * iokit/Kernel/AnnibaleBaseband.cpp and tested directly under ASan/UBSan by
 * tools/tests/test-annibale-bb-waffle-ims.py.
 *
 * 1) Host-bound UIM 0x002f (GetCardStatus) / 0x0032 (CardStatusInd) CSIM strip:
 *    On 5G-only iOS (no CDMA 1x), strip legacy RUIM/CSIM (app_type 3/4) apps
 *    and clear 1x provisioning indices ONLY on slots that already have a READY
 *    GW/USIM (app_type 2, app_state 7), re-indexing remaining GW indices.
 *    Prevents CommCenter from classifying China Telecom USIM+CSIM cards as
 *    CDMA-core (which blocks 5wi.ctr.2.2 [SimFiles] / [MSISDNPresent]).
 *    Adapted from UniXNU/QcomSdx70Baseband XiguaNasImsPref.h (BSD-2-Clause-Patent).
 *
 * 2) Truthful 3GPP NR VoPS wire translation (NAS 0x004d resp / 0x004e ind):
 *    Qualcomm SM8650 MPSS reports real 3GPP 5GS Registration Accept VoPS in
 *    TLV 0x59 (0x4d) / 0x5b (0x4e) while leaving Qualcomm internal-IMSA TLV
 *    0x58 (0x4d) / 0x5a (0x4e) at 0 when AP-side IMS (iOS) owns registration.
 *    Promote 0x58/0x5a from 0 to 1 on the host-bound copy ONLY when the real
 *    modem SDU reports NR full service (0x4a/0x4c byte 0 == 2) AND real 3GPP
 *    VoPS (0x59/0x5b != 0). Never fabricates VoPS when 0x59/0x5b is 0/absent.
 */
#ifndef ANNIBALE_BB_WAFFLE_IMS_H
#define ANNIBALE_BB_WAFFLE_IMS_H

#include "annibale_bb_qmux.h"

#define BB_WIMS_UIM_GET_CARD_STATUS     0x002fu
#define BB_WIMS_UIM_STATUS_CHANGE_IND   0x0032u
#define BB_WIMS_NAS_GET_SYS_INFO        0x004du
#define BB_WIMS_NAS_SYS_INFO_IND        0x004eu

#define BB_WIMS_TLV_NR_STATUS_RESP      0x4au
#define BB_WIMS_TLV_NR_STATUS_IND       0x4cu
#define BB_WIMS_TLV_NR_VOPS_RESP        0x58u
#define BB_WIMS_TLV_NR_VOPS_3GPP_RESP   0x59u
#define BB_WIMS_TLV_NR_VOPS_IND         0x5au
#define BB_WIMS_TLV_NR_VOPS_3GPP_IND    0x5bu

struct bb_waffle_nr_vops_obs {
	int32_t nr_service;       /* -1 if absent, else 0..4 */
	int32_t nr_vops_ims_raw;  /* 0x58/0x5a: -1 if absent, else 0/1 */
	int32_t nr_vops_3gpp_raw; /* 0x59/0x5b: -1 if absent, else 0/1 */
	uint32_t nr_tlv_mask;     /* bit (tag - 0x48) for tags 0x48..0x67 */
	int valid;
};

static inline int
bb_wims_sdu_ok(const uint8_t *sdu, uint32_t bytes)
{
	if (!sdu || bytes < BBQ_SDU_HDR || bbq_rd16(sdu + 5u) != bytes - BBQ_SDU_HDR) {
		return 0;
	}
	uint32_t at = BBQ_SDU_HDR;
	while (at < bytes) {
		if (bytes - at < 3u) {
			return 0;
		}
		uint32_t z = bbq_rd16(sdu + at + 1u);
		at += 3u;
		if (z > bytes - at) {
			return 0;
		}
		at += z;
	}
	return at == bytes;
}

static inline int
bb_wims_rsp_ok(const uint8_t *sdu, uint32_t bytes)
{
	uint32_t len = 0u;
	const uint8_t *res = bbq_tlv(sdu + BBQ_SDU_HDR, bytes - BBQ_SDU_HDR, 0x02u, &len);
	return res != BBQ_NULL && len == 4u && bbq_rd16(res) == 0u && bbq_rd16(res + 2u) == 0u;
}

/* Passively inspect real modem NAS 0x4d/0x4e for NR status, 0x58/0x5a, 0x59/0x5b, and 0x48..0x67 tag mask. */
static inline int
bb_waffle_nas_observe_nr_vops(const uint8_t *sdu, uint32_t bytes, struct bb_waffle_nr_vops_obs *out)
{
	if (!out) {
		return 0;
	}
	out->nr_service = -1;
	out->nr_vops_ims_raw = -1;
	out->nr_vops_3gpp_raw = -1;
	out->nr_tlv_mask = 0u;
	out->valid = 0;

	if (!bb_wims_sdu_ok(sdu, bytes)) {
		return 0;
	}
	const uint16_t msg = (uint16_t)bbq_rd16(sdu + 3u);
	const uint8_t type = sdu[0];
	uint8_t nr_st_tlv = 0u, nr_ims_tlv = 0u, nr_3gpp_tlv = 0u;
	if (type == BBQ_RESPONSE && msg == BB_WIMS_NAS_GET_SYS_INFO) {
		if (!bb_wims_rsp_ok(sdu, bytes)) {
			return 0;
		}
		nr_st_tlv = BB_WIMS_TLV_NR_STATUS_RESP;
		nr_ims_tlv = BB_WIMS_TLV_NR_VOPS_RESP;
		nr_3gpp_tlv = BB_WIMS_TLV_NR_VOPS_3GPP_RESP;
	} else if (type == BBQ_INDICATION && msg == BB_WIMS_NAS_SYS_INFO_IND) {
		nr_st_tlv = BB_WIMS_TLV_NR_STATUS_IND;
		nr_ims_tlv = BB_WIMS_TLV_NR_VOPS_IND;
		nr_3gpp_tlv = BB_WIMS_TLV_NR_VOPS_3GPP_IND;
	} else {
		return 0;
	}

	for (uint32_t at = BBQ_SDU_HDR; at + 3u <= bytes;) {
		const uint8_t t = sdu[at];
		const uint32_t z = bbq_rd16(sdu + at + 1u);
		at += 3u;
		if (t >= 0x48u && t <= 0x67u) {
			out->nr_tlv_mask |= 1u << (t - 0x48u);
		}
		if (t == nr_st_tlv && z >= 1u && sdu[at] <= 4u) {
			out->nr_service = (int32_t)sdu[at];
		} else if (t == nr_ims_tlv && z == 1u) {
			out->nr_vops_ims_raw = sdu[at] <= 1u ? (int32_t)sdu[at] : -1;
		} else if (t == nr_3gpp_tlv && z == 1u) {
			out->nr_vops_3gpp_raw = sdu[at] <= 1u ? (int32_t)sdu[at] : -1;
		}
		at += z;
	}
	out->valid = 1;
	return 1;
}

/*
 * Truthfully translate real 3GPP NR VoPS (0x59/0x5b != 0) into 0x58/0x5a on a host-bound
 * copy of NAS 0x4d/0x4e when NR service is full (2) and 0x58/0x5a is present and 0.
 * Returns 1 if promoted, 0 if left untouched.
 */
static inline int
bb_waffle_nas_promote_nr_vops_3gpp(uint8_t *sdu, uint32_t bytes)
{
	if (!bb_wims_sdu_ok(sdu, bytes)) {
		return 0;
	}
	const uint16_t msg = (uint16_t)bbq_rd16(sdu + 3u);
	const uint8_t type = sdu[0];
	uint8_t nr_st_tlv = 0u, nr_ims_tlv = 0u, nr_3gpp_tlv = 0u;
	if (type == BBQ_RESPONSE && msg == BB_WIMS_NAS_GET_SYS_INFO) {
		if (!bb_wims_rsp_ok(sdu, bytes)) {
			return 0;
		}
		nr_st_tlv = BB_WIMS_TLV_NR_STATUS_RESP;
		nr_ims_tlv = BB_WIMS_TLV_NR_VOPS_RESP;
		nr_3gpp_tlv = BB_WIMS_TLV_NR_VOPS_3GPP_RESP;
	} else if (type == BBQ_INDICATION && msg == BB_WIMS_NAS_SYS_INFO_IND) {
		nr_st_tlv = BB_WIMS_TLV_NR_STATUS_IND;
		nr_ims_tlv = BB_WIMS_TLV_NR_VOPS_IND;
		nr_3gpp_tlv = BB_WIMS_TLV_NR_VOPS_3GPP_IND;
	} else {
		return 0;
	}

	int nr_full = 0, vops_3gpp = 0;
	uint8_t *nr_ims_val = BBQ_NULL;
	for (uint32_t at = BBQ_SDU_HDR; at + 3u <= bytes;) {
		const uint8_t t = sdu[at];
		const uint32_t z = bbq_rd16(sdu + at + 1u);
		at += 3u;
		if (t == nr_st_tlv && z >= 1u && sdu[at] == 2u) {
			nr_full = 1;
		} else if (t == nr_3gpp_tlv && z == 1u && sdu[at] == 1u) {
			vops_3gpp = 1;
		} else if (t == nr_ims_tlv && z == 1u) {
			nr_ims_val = sdu + at;
		}
		at += z;
	}
	if (!nr_full || !vops_3gpp || nr_ims_val == BBQ_NULL || *nr_ims_val != 0u) {
		return 0;
	}
	*nr_ims_val = 1u;
	return 1;
}

static inline uint32_t
bb_waffle_uim_strip_csim_tlv(const uint8_t *p, uint32_t z, int is_ext,
    uint8_t *out, uint32_t cap, int *stripped_out)
{
	uint32_t pos = 0u, gw_cnt = 0u, c1x_cnt = 0u;
	uint16_t gw[5] = { 0xffffu, 0xffffu, 0xffffu, 0xffffu, 0xffffu };
	uint16_t c1x[5] = { 0xffffu, 0xffffu, 0xffffu, 0xffffu, 0xffffu };

	if (is_ext) {
		if (z < 3u) {
			return 0u;
		}
		gw_cnt = p[pos++];
		if (gw_cnt > 5u || z - pos < 2u * gw_cnt + 2u) {
			return 0u;
		}
		for (uint32_t i = 0u; i < gw_cnt; ++i, pos += 2u) {
			gw[i] = (uint16_t)bbq_rd16(p + pos);
		}
		c1x_cnt = p[pos++];
		if (c1x_cnt > 5u || z - pos < 2u * c1x_cnt + 1u) {
			return 0u;
		}
		for (uint32_t i = 0u; i < c1x_cnt; ++i, pos += 2u) {
			c1x[i] = (uint16_t)bbq_rd16(p + pos);
		}
	} else {
		if (z < 9u) {
			return 0u;
		}
		gw_cnt = 2u;
		c1x_cnt = 2u;
		gw[0] = (uint16_t)bbq_rd16(p + 0u);
		c1x[0] = (uint16_t)bbq_rd16(p + 2u);
		gw[1] = (uint16_t)bbq_rd16(p + 4u);
		c1x[1] = (uint16_t)bbq_rd16(p + 6u);
		pos = 8u;
	}

	const uint32_t num_slots = p[pos++];
	if (num_slots == 0u || num_slots > 5u) {
		return 0u;
	}

	/* Pass 1: validate slots/apps and locate slots with BOTH READY GW USIM and legacy RUIM/CSIM. */
	uint32_t slot_off[5] = { 0u, 0u, 0u, 0u, 0u };
	uint8_t strip_slot[5] = { 0u, 0u, 0u, 0u, 0u };
	uint8_t new_idx[5][20];
	uint8_t new_apps[5] = { 0u, 0u, 0u, 0u, 0u };
	int any_strip = 0;
	uint32_t scan = pos;

	for (uint32_t s = 0u; s < num_slots; ++s) {
		if (z - scan < 6u) {
			return 0u;
		}
		slot_off[s] = scan;
		const uint8_t card_state = p[scan];
		const uint32_t apps = p[scan + 5u];
		scan += 6u;
		if (apps > 20u) {
			return 0u;
		}
		int has_ready_usim = 0, has_1x_app = 0;
		for (uint32_t a = 0u; a < apps; ++a) {
			if (z - scan < 14u) {
				return 0u;
			}
			const uint8_t app_type = p[scan];
			const uint8_t app_state = p[scan + 1u];
			const uint32_t aid_len = p[scan + 6u];
			if (aid_len > 32u || z - scan < 14u + aid_len) {
				return 0u;
			}
			if (card_state == 1u && app_type == 2u && app_state == 7u) {
				for (uint32_t k = 0u; k < gw_cnt; ++k) {
					if (gw[k] == (uint16_t)((s << 8u) | a)) {
						has_ready_usim = 1;
					}
				}
			}
			if (card_state == 1u && (app_type == 3u || app_type == 4u)) {
				has_1x_app = 1;
			}
			scan += 14u + aid_len;
		}
		if (has_ready_usim && has_1x_app) {
			strip_slot[s] = 1u;
			any_strip = 1;
		}
	}
	const uint32_t tail_off = scan;
	if (!any_strip) {
		return 0u;
	}

	/* Pass 2: build per-slot app index remap and compute remaining counts. */
	int stripped = 0;
	for (uint32_t s = 0u; s < num_slots; ++s) {
		uint32_t at = slot_off[s];
		const uint32_t apps = p[at + 5u];
		at += 6u;
		uint8_t kept = 0u;
		for (uint32_t a = 0u; a < apps; ++a) {
			const uint8_t app_type = p[at];
			const uint32_t aid_len = p[at + 6u];
			if (strip_slot[s] && (app_type == 3u || app_type == 4u)) {
				new_idx[s][a] = 0xffu;
				++stripped;
			} else {
				new_idx[s][a] = kept++;
			}
			at += 14u + aid_len;
		}
		new_apps[s] = kept;
	}
	for (uint32_t k = 0u; k < gw_cnt; ++k) {
		if (gw[k] == 0xffffu) {
			continue;
		}
		const uint32_t s = gw[k] >> 8u, a = gw[k] & 0xffu;
		if (s < num_slots && a < 20u && strip_slot[s]) {
			gw[k] = new_idx[s][a] == 0xffu ? 0xffffu : (uint16_t)((s << 8u) | new_idx[s][a]);
		}
	}
	for (uint32_t k = 0u; k < c1x_cnt; ++k) {
		if (c1x[k] == 0xffffu) {
			continue;
		}
		const uint32_t s = c1x[k] >> 8u;
		if (s < num_slots && strip_slot[s]) {
			c1x[k] = 0xffffu;
		}
	}

	/* Pass 3: serialize rewritten TLV value into out[]. */
	if (cap < z) {
		return 0u;
	}
	uint32_t w = 0u;
	if (is_ext) {
		out[w++] = (uint8_t)gw_cnt;
		for (uint32_t i = 0u; i < gw_cnt; ++i, w += 2u) {
			bbq_wr16(out + w, gw[i]);
		}
		out[w++] = (uint8_t)c1x_cnt;
		for (uint32_t i = 0u; i < c1x_cnt; ++i, w += 2u) {
			bbq_wr16(out + w, c1x[i]);
		}
	} else {
		bbq_wr16(out + 0u, gw[0]);
		bbq_wr16(out + 2u, c1x[0]);
		bbq_wr16(out + 4u, gw[1]);
		bbq_wr16(out + 6u, c1x[1]);
		w = 8u;
	}
	out[w++] = (uint8_t)num_slots;
	for (uint32_t s = 0u; s < num_slots; ++s) {
		uint32_t at = slot_off[s];
		for (uint32_t b = 0u; b < 5u; ++b) {
			out[w + b] = p[at + b];
		}
		out[w + 5u] = new_apps[s];
		const uint32_t apps = p[at + 5u];
		w += 6u;
		at += 6u;
		for (uint32_t a = 0u; a < apps; ++a) {
			const uint32_t alen = 14u + p[at + 6u];
			if (new_idx[s][a] != 0xffu) {
				for (uint32_t b = 0u; b < alen; ++b) {
					out[w + b] = p[at + b];
				}
				w += alen;
			}
			at += alen;
		}
	}
	if (tail_off < z) {
		const uint32_t rem = z - tail_off;
		if (w + rem > cap) {
			return 0u;
		}
		for (uint32_t b = 0u; b < rem; ++b) {
			out[w + b] = p[tail_off + b];
		}
		w += rem;
	}
	if (stripped_out != BBQ_NULL) {
		*stripped_out += stripped;
	}
	return w;
}

static inline uint32_t
bb_waffle_uim_strip_csim_when_usim_ready(uint32_t service, const uint8_t *sdu, uint32_t bytes,
    uint8_t *out, uint32_t cap, int *stripped_out)
{
	if (stripped_out != BBQ_NULL) {
		*stripped_out = 0;
	}
	if (service != BBQ_SERVICE_UIM || !sdu || !out || bytes < BBQ_SDU_HDR || cap < bytes ||
	    !bb_wims_sdu_ok(sdu, bytes)) {
		return 0u;
	}
	const uint16_t msg = (uint16_t)bbq_rd16(sdu + 3u);
	const int is_get = (sdu[0] == BBQ_RESPONSE && msg == BB_WIMS_UIM_GET_CARD_STATUS && bb_wims_rsp_ok(sdu, bytes));
	const int is_ind = (sdu[0] == BBQ_INDICATION && msg == BB_WIMS_UIM_STATUS_CHANGE_IND);
	if (!is_get && !is_ind) {
		return 0u;
	}

	const uint8_t ext_tlv = is_get ? 0x13u : 0x12u;
	int stripped = 0;
	uint32_t w = BBQ_SDU_HDR;
	for (uint32_t b = 0u; b < BBQ_SDU_HDR; ++b) {
		out[b] = sdu[b];
	}
	for (uint32_t at = BBQ_SDU_HDR; at + 3u <= bytes;) {
		const uint8_t t = sdu[at];
		const uint32_t z = bbq_rd16(sdu + at + 1u);
		at += 3u;
		if ((t == 0x10u || t == ext_tlv) && w + 3u + z <= cap) {
			const uint32_t nz = bb_waffle_uim_strip_csim_tlv(sdu + at, z, t == ext_tlv,
			    out + w + 3u, cap - w - 3u, &stripped);
			if (nz != 0u) {
				out[w] = t;
				bbq_wr16(out + w + 1u, nz);
				w += 3u + nz;
				at += z;
				continue;
			}
		}
		if (w + 3u + z > cap) {
			return 0u;
		}
		out[w] = t;
		bbq_wr16(out + w + 1u, z);
		for (uint32_t b = 0u; b < z; ++b) {
			out[w + 3u + b] = sdu[at + b];
		}
		w += 3u + z;
		at += z;
	}
	if (stripped == 0) {
		return 0u;
	}
	bbq_wr16(out + 5u, w - BBQ_SDU_HDR);
	if (stripped_out != BBQ_NULL) {
		*stripped_out = stripped;
	}
	return w;
}

#endif /* ANNIBALE_BB_WAFFLE_IMS_H */
