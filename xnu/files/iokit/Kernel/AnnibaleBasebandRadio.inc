/* Radio diagnostics under bb_lock. Inspect only selected fields; other TLVs may contain subscriber data. */
static void
bb_radio_diag(uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
	static unsigned signal_reports, call_reports, dial_reports, wms_reports;
	uint32_t len = n - BBQ_SDU_HDR, message = bbq_rd16(sdu + 3), txn = bbq_rd16(sdu + 1);
	const uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	bool signal = service == 0x03u && sdu[0] == BBQ_RESPONSE && message == 0x4fu && signal_reports < 32u;
	bool voice = service == 0x09u && sdu[0] == BBQ_INDICATION && message == 0x2eu && call_reports < 64u;
	bool voice_dial = service == 0x09u && sdu[0] == BBQ_RESPONSE && message == 0x20u && dial_reports < 32u;
	bool wms_send = service == 0x05u && sdu[0] == BBQ_RESPONSE && message == 0x20u && wms_reports < 32u;
	if ((!signal && !voice && !voice_dial && !wms_send) || bbq_rd16(sdu + 5) != len) {
		return;
	}
	for (uint32_t off = 0; off < len;) {
		if (len - off < 3u || bbq_rd16(tlvs + off + 1) > len - off - 3u) {
			return;
		}
		off += 3u + bbq_rd16(tlvs + off + 1);
	}
	uint32_t vlen = 0;
	if (signal) {
		const uint8_t *result = bbq_tlv(tlvs, len, 0x02u, &vlen);
		if (result == NULL || vlen != 4u || bbq_rd16(result) != 0u || bbq_rd16(result + 2) != 0u) {
			return;
		}
		const uint8_t *lte = bbq_tlv(tlvs, len, 0x14u, &vlen);
		bool has_lte = lte != NULL && vlen == 6u;
		const uint8_t *nr = bbq_tlv(tlvs, len, 0x17u, &vlen);
		bool has_nr = nr != NULL && vlen == 4u;
		signal_reports++;
		IOLog("annibale-bb: NAS signal ch=%u cid=%u txn=%u lte=%d lte_rsrp=%d nr=%d nr_rsrp=%d\n",
		    channel, cid, txn, has_lte, has_lte ? (int16_t)bbq_rd16(lte + 2) : 0,
		    has_nr, has_nr ? (int16_t)bbq_rd16(nr) : 0);
	} else if (voice_dial) {
		const uint8_t *result = bbq_tlv(tlvs, len, 0x02u, &vlen);
		uint16_t rcode = result != NULL && vlen == 4u ? bbq_rd16(result) : 0xffffu;
		uint16_t err = result != NULL && vlen == 4u ? bbq_rd16(result + 2u) : 0xffffu;
		dial_reports++;
		IOLog("annibale-bb: VOICE dial resp ch=%u cid=%u txn=%u result=%u err=0x%x\n",
		    channel, cid, txn, rcode, err);
	} else if (wms_send) {
		const uint8_t *result = bbq_tlv(tlvs, len, 0x02u, &vlen);
		uint16_t rcode = result != NULL && vlen == 4u ? bbq_rd16(result) : 0xffffu;
		uint16_t err = result != NULL && vlen == 4u ? bbq_rd16(result + 2u) : 0xffffu;
		const uint8_t *c10 = bbq_tlv(tlvs, len, 0x10u, &vlen);
		uint32_t cause10 = (c10 != NULL && vlen == 2u) ? bbq_rd16(c10) : (c10 != NULL && vlen == 1u ? c10[0] : 0u);
		const uint8_t *c11 = bbq_tlv(tlvs, len, 0x11u, &vlen);
		uint32_t cause11 = (c11 != NULL && vlen == 4u) ? (uint32_t)bbq_rd16(c11) | ((uint32_t)bbq_rd16(c11 + 2u) << 16) : 0u;
		wms_reports++;
		IOLog("annibale-bb: WMS raw_send resp ch=%u cid=%u txn=%u result=%u err=0x%x c10=0x%x c11=0x%x\n",
		    channel, cid, txn, rcode, err, cause10, cause11);
	} else {
		const uint8_t *calls = bbq_tlv(tlvs, len, 0x01u, &vlen);
		if (calls == NULL || vlen == 0 || vlen != 1u + calls[0] * 7u) {
			return;
		}
		const uint8_t *end_tlv = bbq_tlv(tlvs, len, 0x10u, &vlen);
		int end_cause = -1;
		if (end_tlv != NULL && vlen >= 3u && end_tlv[0] >= 1u) {
			end_cause = (int)bbq_rd16(end_tlv + 2u);
		}
		if (calls[0] == 0) {
			call_reports++;
			IOLog("annibale-bb: VOICE status ch=%u cid=%u txn=%u calls=0 end_cause=%d\n", channel, cid, txn, end_cause);
		}
		for (unsigned i = 0; i < calls[0] && call_reports < 64u; i++, call_reports++) {
			const uint8_t *call = calls + 1u + i * 7u;
			IOLog("annibale-bb: VOICE status ch=%u cid=%u txn=%u call=%u state=%u type=%u direction=%u mode=%u end_cause=%d\n",
			    channel, cid, txn, call[0], call[1], call[2], call[3], call[4], end_cause);
		}
	}
}
