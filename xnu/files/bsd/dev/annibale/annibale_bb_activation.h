/*
 * Baseband activation as CommCenter reads it from Apple's modem (BSP service 0xe2, iOS 26.6.2 23G90), answered for a modem that has
 * no activation lock and no SIM lock. Portable: no kernel headers. iokit/Kernel/AnnibaleBaseband.cpp and
 * tools/tests/test-annibale-bb-activation.py include it, after annibale_bb_qmux.h.
 *
 * The layouts follow the Coachz bridge (Trogdor-ipadOS, BSD-2-Clause, baseband/coachz_bb_data.h, iPadOS 17.7.11). The bridge
 * sends those by default. The 23G90 additions below (TLV 0x52, the card's ICCID and IMSI, the 64-bit serial) are sent with
 * boot-arg bb_sim_activation=1 only: with them CommCenter sets up the carrier bundle, and the early rounds of 2026-12-08 lost
 * registration (P13 9.22.4). Round k36d, after the shared-port fixes, kept registration with them, and only with them does
 * CommCenter's SMS controller count the baseband as activated and send SMS (P13 9.22.5). The 23G90 dyld shared cache is the
 * source for them:
 *   - ActivationRegister 0xb00c is answered with no TLV; the state follows in an indication of the same id.
 *   - TLV 0x01: one byte of bsp::ActivationState, 0 kActivated. Any value but kActivated or kReady makes CommCenter drop the whole
 *     indication ("Activation state is not ready").
 *   - TLV 0x4f: service provisioned state; 2 is kProvisioned, as on iPadOS 17.
 *   - TLV 0x50: slot one's card provisioned state; 2 is kCardProvisionedStateProvisioned, as on iPadOS 17 (CommCenter logs
 *     "Received card provisioning status: kCardProvisionedStateProvisioned" for it).
 *   - TLV 0x52: the activation result, one byte (0x23e29d960); CommCenter takes 0 or 2 and logs "Baseband activation result is
 *     unexpected!" for anything else. 0 is sent.
 *   - TLV 0x56, 0x57: slot one and two accepted by the SIM lock, one byte, nonzero true.
 *   - TLV 0x42, 0x43: slot one's ICCID (10 bytes) and IMSI (8 bytes), BCD in reading order padded with F. Without the ICCID every
 *     activation query ends in "BB activated, but there is no SIM", and without both carrier bundle matching has no SIM to match:
 *     no bundle, no APN, no data context. They are read from the card by CommCenter itself (UIM Read Transparent, below) and sent
 *     once known. Never logged.
 *   - ChipInfo 0xb001: TLV 0x01 {u32 chip id, u32 serial} as before; on MAV25 (capabilities::radio::mav25Plus) TLV 0x10, a 64-bit
 *     serial number, too (0x23e350c84; "Missing 64-bit serial number" without it).
 */
#ifndef ANNIBALE_BB_ACTIVATION_H
#define ANNIBALE_BB_ACTIVATION_H

#include <stdint.h>

#define BBA_SVC_BSP                     0xe2u
#define BBA_SVC_UIM                     0x0bu
#define BBA_CHIP_INFO                   0xb001u
#define BBA_ACTIVATION_REGISTER         0xb00cu
#define BBA_UIM_READ_TRANSPARENT        0x0020u
#define BBA_UIM_GET_CARD_STATUS         0x002fu
#define BBA_UIM_STATUS_CHANGE_IND       0x0032u
#define BBA_EF_ICCID                    0x2fe2u
#define BBA_EF_IMSI                     0x6f07u
#define BBA_SLOTS                       2u
#define BBA_ICCID_BYTES                 10u
#define BBA_IMSI_BYTES                  8u
#define BBA_ACTIVATION_MAX              (6u * 4u + 3u + BBA_ICCID_BYTES + 3u + BBA_IMSI_BYTES)
#define BBA_ACTIVATION_DSDS_MAX         (13u * 4u + 2u * (3u + BBA_ICCID_BYTES) + 2u * (3u + BBA_IMSI_BYTES))
#define BBA_CHIP_INFO_MAX               (3u + 8u + 3u + 8u)

/* One TLV at `out`, or 0 if it does not fit in `room`. */
static inline uint32_t
bba_tlv(uint8_t *out, uint32_t room, uint8_t type, const uint8_t *value, uint32_t len)
{
	if (room < 3u || len > room - 3u) {
		return 0;
	}
	out[0] = type;
	out[1] = (uint8_t)len;
	out[2] = (uint8_t)(len >> 8);
	for (uint32_t i = 0; i < len; i++) {
		out[3 + i] = value[i];
	}
	return 3u + len;
}

/*
 * The TLVs of the activation indication. Without `extended`, the five iPadOS 17 ones (TLV 0x01, 0x4f, 0x50, 0x56, 0x57); with
 * it, the activation result (0x52) too, and slot one's ICCID and IMSI when known (the IMSI only with the ICCID). 0 if `room`
 * is short.
 */
static inline uint32_t
bba_activation(uint8_t *tlvs, uint32_t room, int extended, const uint8_t *iccid, const uint8_t *imsi)
{
	static const uint8_t one[][2] = { { 0x01, 0 }, { 0x4f, 2 }, { 0x50, 2 }, { 0x56, 1 }, { 0x57, 1 }, { 0x52, 0 } };
	uint32_t w = 0;

	if (room < BBA_ACTIVATION_MAX) {
		return 0;
	}
	for (uint32_t i = 0; i < (extended ? 6u : 5u); i++) {
		w += bba_tlv(tlvs + w, room - w, one[i][0], &one[i][1], 1);
	}
	if (extended && iccid != BBQ_NULL) {
		w += bba_tlv(tlvs + w, room - w, 0x42, iccid, BBA_ICCID_BYTES);
		if (imsi != BBQ_NULL) {
			w += bba_tlv(tlvs + w, room - w, 0x43, imsi, BBA_IMSI_BYTES);
		}
	}
	return w;
}

/*
 * Waffle DSDS + 5G NR activation indication (23G90): two-stage provisioning (following
 * UniXNU/QcomSdx70Baseband coachz_bb_data.h). Always emits base activation + DSDS/NR
 * capabilities (0x01=0, 0x52=0, 0x53=1, 0x54=1, 0x56/0x57=1, 0x58/0x59/0x63/0x64=0).
 * Emits ServiceProvisionedState (0x4f=2) only once at least one slot ICCID is known,
 * Slot 1 CardProvisionedState (0x50=3) only once iccid1 is known, and Slot 2 (0x51=3)
 * only once iccid2 is known, so CommCenter transitions isBasebandActivated() to true
 * first before receiving 0 -> kProvisioned per-slot transitions and never drops
 * subsequent ICCID/IMSI updates.
 */
static inline uint32_t
bba_activation_dsds(uint8_t *tlvs, uint32_t room, const uint8_t *iccid1, const uint8_t *imsi1,
    const uint8_t *iccid2, const uint8_t *imsi2)
{
	static const uint8_t base[][2] = {
		{ 0x01, 0 }, /* ActivationState = kActivated */
		{ 0x52, 0 }, /* ActivationResult = 0 */
		{ 0x53, 1 }, /* DsdsAllowed = true */
		{ 0x54, 1 }, /* NrAllowed = true */
		{ 0x56, 1 }, /* Slot1 IsAccepted = true */
		{ 0x57, 1 }, /* Slot2 IsAccepted = true */
		{ 0x58, 0 }, /* Slot1 IsEmbedded = false */
		{ 0x59, 0 }, /* Slot2 IsEmbedded = false */
		{ 0x63, 0 }, /* Slot1 IsBootstrap = false */
		{ 0x64, 0 }, /* Slot2 IsBootstrap = false */
	};
	const uint8_t svc_prov = 2u;  /* ServiceProvisionedState = kProvisioned */
	const uint8_t card_prov = 3u; /* CardProvisionedState: wire 3 -> internal 2 -> Provisioned */
	uint32_t w = 0;

	if (room < BBA_ACTIVATION_DSDS_MAX) {
		return 0;
	}
	for (uint32_t i = 0; i < sizeof(base) / sizeof(base[0]); i++) {
		w += bba_tlv(tlvs + w, room - w, base[i][0], &base[i][1], 1);
	}
	if (iccid1 != BBQ_NULL || iccid2 != BBQ_NULL) {
		w += bba_tlv(tlvs + w, room - w, 0x4f, &svc_prov, 1);
	}
	if (iccid1 != BBQ_NULL) {
		w += bba_tlv(tlvs + w, room - w, 0x50, &card_prov, 1);
		w += bba_tlv(tlvs + w, room - w, 0x42, iccid1, BBA_ICCID_BYTES);
		if (imsi1 != BBQ_NULL) {
			w += bba_tlv(tlvs + w, room - w, 0x43, imsi1, BBA_IMSI_BYTES);
		}
	}
	if (iccid2 != BBQ_NULL) {
		w += bba_tlv(tlvs + w, room - w, 0x51, &card_prov, 1);
		w += bba_tlv(tlvs + w, room - w, 0x46, iccid2, BBA_ICCID_BYTES);
		if (imsi2 != BBQ_NULL) {
			w += bba_tlv(tlvs + w, room - w, 0x47, imsi2, BBA_IMSI_BYTES);
		}
	}
	return w;
}

/* The TLVs of the ChipInfo answer: {chip id, serial}, and with `extended` the 64-bit serial (the same serial, zero-extended). */
static inline uint32_t
bba_chip_info(uint8_t *tlvs, uint32_t room, int extended, uint32_t chip, uint32_t serial)
{
	uint8_t v[8];
	uint32_t w;

	if (room < BBA_CHIP_INFO_MAX) {
		return 0;
	}
	for (uint32_t i = 0; i < 4u; i++) {
		v[i] = (uint8_t)(chip >> (8 * i));
		v[4 + i] = (uint8_t)(serial >> (8 * i));
	}
	w = bba_tlv(tlvs, room, 0x01, v, 8);
	if (!extended) {
		return w;
	}
	for (uint32_t i = 0; i < 8u; i++) {
		v[i] = i < 4u ? (uint8_t)(serial >> (8 * i)) : 0;
	}
	return w + bba_tlv(tlvs + w, room - w, 0x10, v, 8);
}

/*
 * CommCenter reads EF_ICCID and EF_IMSI with UIM Read Transparent: TLV 0x02 {u16 file id, u8 path length, path}. The answer carries
 * TLV 0x11 {u16 content length, content}, stored as on the card (TS 31.102). The file a request reads, or 0.
 */
static inline uint32_t
bba_uim_read_file(const uint8_t *sdu, uint32_t n)
{
	uint32_t len = 0, slen = 0;
	const uint8_t *file, *sess;

	if (n < BBQ_SDU_HDR || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n || sdu[0] != BBQ_REQUEST ||
	    bbq_rd16(sdu + 3) != BBA_UIM_READ_TRANSPARENT) {
		return 0;
	}
	/* TLV 0x01 Session Information: only capture Slot 1 (0=Primary GW, 6=Card Slot 1)
	 * so Dual-SIM Slot 2 reads (2=Secondary GW, 7=Card Slot 2) never overwrite Slot 1's BSP 0xb00c. */
	sess = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &slen);
	if (sess != BBQ_NULL && slen >= 1u && sess[0] != 0u && sess[0] != 6u) {
		return 0u;
	}
	file = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02, &len);
	return file != BBQ_NULL && len >= 3u ? bbq_rd16(file) : 0u;
}

/* Dual-SIM variant: returns file ID and writes logical slot (0=Slot 1, 1=Slot 2) to *slot_out. */
static inline uint32_t
bba_uim_read_file_slot(const uint8_t *sdu, uint32_t n, uint8_t *slot_out)
{
	uint32_t len = 0, slen = 0;
	const uint8_t *file, *sess;
	uint8_t slot = 0u;

	if (n < BBQ_SDU_HDR || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n || sdu[0] != BBQ_REQUEST ||
	    bbq_rd16(sdu + 3) != BBA_UIM_READ_TRANSPARENT) {
		return 0;
	}
	sess = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &slen);
	if (sess == BBQ_NULL || slen < 1u) {
		return 0u;
	}
	switch (sess[0]) {
	case 0u: case 1u: case 4u: case 6u: case 8u:
		slot = 0u;
		break;
	case 2u: case 3u: case 5u: case 7u: case 9u:
		slot = 1u;
		break;
	default:
		return 0u;
	}
	file = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02, &len);
	if (file == BBQ_NULL || len < 3u) {
		return 0u;
	}
	if (slot_out != BBQ_NULL) {
		*slot_out = slot;
	}
	return bbq_rd16(file);
}

/* Return QMI UIM Read Transparent TLV 0x01 session_type (0..255), or -1 if absent/invalid. */
static inline int
bba_uim_read_session_type(const uint8_t *sdu, uint32_t n)
{
	uint32_t slen = 0;
	const uint8_t *sess;

	if (n < BBQ_SDU_HDR || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n || sdu[0] != BBQ_REQUEST ||
	    bbq_rd16(sdu + 3) != BBA_UIM_READ_TRANSPARENT) {
		return -1;
	}
	sess = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &slen);
	return (sess != BBQ_NULL && slen >= 1u) ? (int)sess[0] : -1;
}

/* Extract only the 5-digit public MCC+MNC operator code from packed BCD IMSI (zero subscriber digits). */
static inline uint32_t
bba_imsi_plmn5(const uint8_t imsi[BBA_IMSI_BYTES])
{
	const uint32_t d0 = (uint32_t)(imsi[0] >> 4);
	const uint32_t d1 = (uint32_t)(imsi[0] & 0xfu);
	const uint32_t d2 = (uint32_t)(imsi[1] >> 4);
	const uint32_t d3 = (uint32_t)(imsi[1] & 0xfu);
	const uint32_t d4 = (uint32_t)(imsi[2] >> 4);

	if (d0 > 9u || d1 > 9u || d2 > 9u || d3 > 9u || d4 > 9u) {
		return 0u;
	}
	return d0 * 10000u + d1 * 1000u + d2 * 100u + d3 * 10u + d4;
}

/*
 * Bitmask of logical slots (bit 0 = slot 1, bit 1 = slot 2) reported ABSENT (card_state == 0) in
 * UIM STATUS_CHANGE_IND (0x0032: legacy TLV 0x10 or extended TLV 0x12; 0x11 is card_status_validity)
 * or UIM GET_CARD_STATUS response (0x002f: TLV 0x02 == 0, legacy TLV 0x10 or extended TLV 0x13).
 */
static inline uint32_t
bba_uim_absent_slots(const uint8_t *sdu, uint32_t n)
{
	uint32_t len = 0, off = 0, absent = 0, tlv_len, msg;
	const uint8_t *tlvs, *v;
	uint8_t ext_tlv;
	int extended = 0;

	if (n < BBQ_SDU_HDR || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n) {
		return 0u;
	}
	tlvs = sdu + BBQ_SDU_HDR;
	tlv_len = bbq_rd16(sdu + 5);
	msg = bbq_rd16(sdu + 3);
	if (sdu[0] == BBQ_INDICATION && msg == BBA_UIM_STATUS_CHANGE_IND) {
		ext_tlv = 0x12u;
	} else if (sdu[0] == BBQ_RESPONSE && msg == BBA_UIM_GET_CARD_STATUS) {
		v = bbq_tlv(tlvs, tlv_len, 0x02u, &len);
		if (v == BBQ_NULL || len != 4u || bbq_rd16(v) != 0u) {
			return 0u;
		}
		ext_tlv = 0x13u;
	} else {
		return 0u;
	}
	v = bbq_tlv(tlvs, tlv_len, 0x10u, &len);
	if (v == BBQ_NULL) {
		v = bbq_tlv(tlvs, tlv_len, ext_tlv, &len);
		extended = 1;
	}
	if (v == BBQ_NULL) {
		return 0u;
	}
	if (extended) {
		if (len < 3u) {
			return 0u;
		}
		uint32_t ngw = v[off++];
		if (ngw > 5u || 2u * ngw >= len - off) {
			return 0u;
		}
		off += 2u * ngw;
		uint32_t n1x = v[off++];
		if (n1x > 5u || 2u * n1x >= len - off) {
			return 0u;
		}
		off += 2u * n1x;
	} else {
		if (len < 9u) {
			return 0u;
		}
		off = 8u;
	}
	uint32_t ncards = v[off++];
	if (ncards > (extended ? 5u : 2u)) {
		return 0u;
	}
	for (uint32_t s = 0; s < ncards; s++) {
		if (len - off < 6u) {
			return 0u;
		}
		uint8_t card_state = v[off];
		uint32_t apps = v[off + 5u];
		if (apps > (extended ? 20u : 8u)) {
			return 0u;
		}
		off += 6u;
		for (uint32_t a = 0; a < apps; a++) {
			if (len - off < 14u) {
				return 0u;
			}
			uint32_t aid_len = v[off + 6u];
			if (aid_len > 32u || len - off < 14u + aid_len) {
				return 0u;
			}
			off += 14u + aid_len;
		}
		if (s < BBA_SLOTS && card_state == 0u) {
			absent |= 1u << s;
		}
	}
	return off == len ? absent : 0u;
}

/* The content of a successful read answer, at most `room` bytes: its length, or 0. */
static inline uint32_t
bba_uim_read_content(const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
	uint32_t len = 0;
	const uint8_t *v;

	if (n < BBQ_SDU_HDR || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n || sdu[0] != BBQ_RESPONSE ||
	    bbq_rd16(sdu + 3) != BBA_UIM_READ_TRANSPARENT) {
		return 0;
	}
	v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02, &len);
	if (v == BBQ_NULL || len != 4u || bbq_rd16(v) != 0) {
		return 0;
	}
	v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x11, &len);
	if (v == BBQ_NULL || len < 2u || bbq_rd16(v) != len - 2u || len - 2u > room || len == 2u) {
		return 0;
	}
	for (uint32_t i = 0; i < len - 2u; i++) {
		out[i] = v[2 + i];
	}
	return len - 2u;
}

/*
 * EF_ICCID keeps each digit pair low nibble first: swapped into reading order.
 * ITU-T E.118 telecom ICCIDs begin with MII 0x89 followed by decimal BCD country/issuer
 * digits in bytes 1..2; bytes 3..9 allow hexadecimal nibbles (e.g. China Mobile) and F
 * padding while rejecting blank all-0x00 or all-0xff tails from uninitialized card reads.
 */
static inline int
bba_iccid_from_ef(const uint8_t *ef, uint32_t n, uint8_t out[BBA_ICCID_BYTES])
{
	uint8_t swapped[BBA_ICCID_BYTES];
	uint32_t non_zero = 0, non_ff = 0;

	if (n != BBA_ICCID_BYTES) {
		return 0;
	}
	for (uint32_t i = 0; i < BBA_ICCID_BYTES; i++) {
		swapped[i] = (uint8_t)(ef[i] << 4 | ef[i] >> 4);
	}
	if (swapped[0] != 0x89u) {
		return 0;
	}
	for (uint32_t i = 1u; i <= 2u; i++) {
		if ((swapped[i] >> 4) > 9u || (swapped[i] & 0xfu) > 9u) {
			return 0;
		}
	}
	for (uint32_t i = 3u; i < BBA_ICCID_BYTES; i++) {
		non_zero |= swapped[i] != 0x00u;
		non_ff |= swapped[i] != 0xffu;
	}
	if (!non_zero || !non_ff) {
		return 0;
	}
	for (uint32_t i = 0; i < BBA_ICCID_BYTES; i++) {
		out[i] = swapped[i];
	}
	return 1;
}

/*
 * EF_IMSI: a length byte (the digit bytes that follow), then digit 1 in the high nibble of the first byte above the parity nibble,
 * then pairs low nibble first, F filling. Repacked in reading order, padded with F.
 */
static inline int
bba_imsi_from_ef(const uint8_t *ef, uint32_t n, uint8_t out[BBA_IMSI_BYTES])
{
	uint8_t digits[16];
	uint32_t count = 0;

	if (n < 2u || ef[0] == 0 || ef[0] > 8u || n < 1u + ef[0]) {
		return 0;
	}
	for (uint32_t i = 1; i <= ef[0]; i++) {
		uint8_t lo = ef[i] & 0xfu, hi = ef[i] >> 4;
		if (i > 1u) {
			if (lo > 9u) {
				break;
			}
			digits[count++] = lo;
		}
		if (hi > 9u) {
			break;
		}
		digits[count++] = hi;
	}
	if (count < 6u || count > 15u) {
		return 0;
	}
	for (uint32_t i = 0; i < BBA_IMSI_BYTES; i++) {
		uint8_t a = 2u * i < count ? digits[2u * i] : 0xfu, b = 2u * i + 1u < count ? digits[2u * i + 1u] : 0xfu;
		out[i] = (uint8_t)(a << 4 | b);
	}
	return 1;
}

#endif /* ANNIBALE_BB_ACTIVATION_H */
