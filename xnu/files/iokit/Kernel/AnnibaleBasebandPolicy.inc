/*
 * What the baseband bridge decides on its own, included by AnnibaleBaseband.cpp before the host side: the requests it answers
 * itself (PDC configuration, Apple's COEX extensions, NAS subscriptions on the shared port), the requests the modem leaves
 * unanswered, and the NAS usage preference after each registration. bb_lock is held
 * except in the *_poll functions. tools/tests/test-annibale-bb-mux.py runs them against a fake QRTR router.
 */

/*
 * PDC (0x24) requests that change the modem's active configuration: Set Selected Config 0x23, Delete Config 0x25 and Activate
 * Config 0x27. Once the carrier bundle is set up CommCenter sends Activate Config; on this modem it restarts the subscription,
 * the GW session is lost (UIM answers NOT_PROVISIONED) and the modem leaves the network. Apple's carrier configuration does not
 * apply to this modem (P13: its built-in configuration stays), so these are answered here: success, and the indication of the
 * same id with result 0 (TLV 0x02) and the request's token (TLV 0x10), as libqmi's qmi-service-pdc defines them.
 */
static bool
bb_pdc_local(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	static uint32_t logged;
	uint8_t status[3 + 2 + 3 + 4];
	uint32_t vlen = 0, st, n, message = r.len >= BBQ_SDU_HDR ? bbq_rd16(sdu + 3) : 0;
	const uint8_t *token;
	const uint8_t ok[2] = { 0, 0 };

	if (r.service != 0x24u || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > r.len ||
	    (message != 0x23u && message != 0x25u && message != 0x27u)) {
		return false;
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	st = bb_tlv(status, 0x02, ok, 2);
	token = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x10, &vlen);
	if (token != NULL && vlen == 4u) {
		st += bb_tlv(status + st, 0x10, token, 4);
	}
	n = bbq_service_message(BBQ_INDICATION, 0, message, r.service, r.cid, 0, status, st, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (logged++ < 16u) {
		IOLog("annibale-bb: PDC message 0x%x from cid %u answered here, not sent to the modem\n", message, r.cid);
	}
	return true;
}

/*
 * Apple's coexistence extensions of COEX (0x22): Set Tx Antenna Map 0x4b, Set CC1 0x4d, Set CC2 0x4e, the transparent message 0x55
 * and Set Client Antenna Blocking Extended 0x58. They configure the coexistence of Apple's modem with Apple's Wi-Fi and Bluetooth
 * chips; this MPSS answers them NOT_SUPPORTED (0x55 now and then not at all). CommCenter's coex module then fails its push and
 * resets the baseband with DMS Set Operating Mode 4, which this modem does not come back from without a restart (P13 9.22.5), so
 * they are answered here: success, no TLV beyond the result.
 */
static bool
bb_coex_local(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	static uint32_t logged;
	uint32_t n, message = r.len >= BBQ_SDU_HDR ? bbq_rd16(sdu + 3) : 0;

	if (r.service != 0x22u || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST ||
	    (message != 0x4bu && message != 0x4du && message != 0x4eu && message != 0x55u && message != 0x58u)) {
		return false;
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (logged++ < 16u) {
		IOLog("annibale-bb: COEX message 0x%x from cid %u answered here, not sent to the modem\n", message, r.cid);
	}
	return true;
}

/*
 * NAS subscriptions on the shared port. Each of CommCenter's NAS clients binds itself to a subscription (Bind Subscription 0x45, TLV
 * 0x01: 0 primary, 1 secondary) and sets that subscription's preferences (0x33). On the shared port they are one client of the modem,
 * so a secondary bind moved the primary card's clients to the empty slot two: the modem sent no serving system indications and the
 * card never registered, depending on which bind came last (rounds k27, k28, k30; P13 9.22.5). The bindings to another subscription
 * and the preferences of clients so bound are taken here and not sent; the shared client stays on the primary subscription.
 *
 * Preferences (0x33) that carry only Apple's TLVs (0xa0 and up) are taken here too. This modem does not know them and ignores
 * them, so such a request changes nothing; still it waits on the modem's call manager. In round k35 the first of them (TLVs 0xa5,
 * 0xa4, 0xa6) was never answered and no NAS request on the shared port was answered after it, again when CommCenter restarted on
 * a new port; in k34 the same request was answered.
 */
static struct {
	uint64_t generation;
	uint8_t subscription;
} bb_nas_sub[BBQ_MAX_CLIENTS];

/* Waffle DSDS shared NAS port hygiene: per-port BindSubscription cache and monotonic 0x0003 indication mask. */
static uint8_t bb_nas_port_bound[2];
static bool bb_nas_port_bind_dedup[2];
/* One pending follower per logical client. Preserve the original client
 * transaction and generation across the single shared-port bind. */
static struct bb_bind_waiter {
    uint64_t generation;
    uint16_t txn;
} bb_bind_wait[2][BBQ_MAX_CLIENTS];

static void
bb_bind_complete(unsigned sub, uint16_t error)
{
    for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
        auto &w = bb_bind_wait[sub][i];
        if (!w.generation) continue;
        const auto &c = bb_qmux.client[i];
        if (c.generation == w.generation && c.service == 3 && bbq_client_current(&bb_qmux, &c)) {
            uint8_t frame[BBQ_HDR + BBQ_SDU_HDR + 7];
            uint16_t status = bbq_client_mux_index(&c) == (int)sub ? error : BBQ_ERR_INTERNAL;
            uint32_t n = bbq_service_message(BBQ_RESPONSE, w.txn, 0x45, c.service, c.cid,
                status, NULL, 0, frame, sizeof(frame));
            if (n) bb_push(bb_qmux_channel(c.channel), frame, n, (int)i);
        }
        w = {};
    }
}
static bool bb_nas_port_rebind_want[2];
static uint8_t bb_nas_port_rebind_tries[2];
static bool bb_nas_port_rebind_inflight[2];
static uint64_t bb_nas_port_rebind_due[2];
static uint32_t bb_nas_ind_mask[2][4];
static bool bb_waffle_dms_online_req;
static void bb_usage_pre_request_sub1(int slot);
static void bb_waffle_nas33_rearm_sub1(void);

static void
bb_nas_port_state_reset(unsigned m)
{
	if (m < 2u) {
		memset(bb_bind_wait[m], 0, sizeof(bb_bind_wait[m]));
		bb_nas_port_bound[m] = 0u;
		memset(bb_nas_radio[m], 0, sizeof(bb_nas_radio[m]));
		memset(&bb_waffle_nr_vops[m], 0, sizeof(bb_waffle_nr_vops[m]));
		bb_nas_port_bind_dedup[m] = false;
		bb_nas_port_rebind_want[m] = false;
		bb_nas_port_rebind_tries[m] = 0u;
		bb_nas_port_rebind_inflight[m] = false;
		bb_nas_port_rebind_due[m] = 0u;
		memset(bb_nas_ind_mask[m], 0, sizeof(bb_nas_ind_mask[m]));
	}
}

static void
bb_nas_port_bind_failed(uint8_t sub)
{
	if (sub >= 2u) {
		return;
	}
	bb_bind_complete(sub, BBQ_ERR_INTERNAL);
	bb_nas_port_bound[sub] = 0u;
	if (bb_nas_port_bind_dedup[sub] && !bbq_mux_idle(&bb_qmux, sub) &&
	    bb_nas_port_rebind_tries[sub] < 4u) {
		bb_nas_port_rebind_want[sub] = true;
	}
}

/*
 * Waffle SM8650 Apple QMI NAS 0x5556 <-> Qualcomm standard QMI_NAS_GET_CELL_LOCATION_INFO (0x0043)
 * translation for CoreLocation / QMICellMonitorCommandDriver (strictly waffle-gated; K90 untouched).
 */
#define BB_CELL_TRANS_MAX       16u
static struct {
	bool used;
	uint8_t slot;
	uint16_t client_txn;
	uint32_t order;
	uint64_t generation;
} bb_nas_cell_trans[BB_CELL_TRANS_MAX];
static uint32_t bb_nas_cell_trans_order;
static struct {
	bool valid;
	bool lte_ok, nr_ok, nci_valid;
	uint8_t lte_band;
	uint16_t nr_band, qmi_err;
} bb_cell_trans_last[2];
static uint64_t bb_usage_sub1_rearm_next;
static bool bb_waffle_sub1_usage_ok;

static void
bb_usage_clear_sub1_ok(void)
{
	bb_waffle_sub1_usage_ok = false;
}

static uint64_t
bb_rd64(const uint8_t *p)
{
	return (uint64_t)bbq_rd32(p) | ((uint64_t)bbq_rd32(p + 4u) << 32);
}

static void
bb_wr64(uint8_t *p, uint64_t v)
{
	bbq_wr32(p, (uint32_t)v);
	bbq_wr32(p + 4u, (uint32_t)(v >> 32));
}

static bool
bb_decode_plmn_bcd(const uint8_t p[3], uint16_t *mcc_out, uint16_t *mnc_out)
{
	uint8_t d0 = p[0] & 0x0fu, d1 = p[0] >> 4;
	uint8_t d2 = p[1] & 0x0fu, d3 = p[1] >> 4;
	uint8_t d4 = p[2] & 0x0fu, d5 = p[2] >> 4;
	if (d0 > 9u || d1 > 9u || d2 > 9u || d4 > 9u || d5 > 9u || (d3 > 9u && d3 != 0x0fu)) {
		return false;
	}
	*mcc_out = (uint16_t)(d0 * 100u + d1 * 10u + d2);
	*mnc_out = (d3 == 0x0fu) ? (uint16_t)(d4 * 10u + d5)
	                         : (uint16_t)(d4 * 100u + d5 * 10u + d3);
	return true;
}

static uint8_t
bb_earfcn_to_lte_band(uint32_t earfcn)
{
	if (earfcn <= 599u) {
		return 1u;
	}
	if (earfcn <= 1199u) {
		return 2u;
	}
	if (earfcn <= 1949u) {
		return 3u;
	}
	if (earfcn <= 2399u) {
		return 4u;
	}
	if (earfcn <= 2649u) {
		return 5u;
	}
	if (earfcn >= 2750u && earfcn <= 3449u) {
		return 7u;
	}
	if (earfcn >= 3450u && earfcn <= 3799u) {
		return 8u;
	}
	if (earfcn >= 5010u && earfcn <= 5179u) {
		return 12u;
	}
	if (earfcn >= 5180u && earfcn <= 5279u) {
		return 13u;
	}
	if (earfcn >= 5730u && earfcn <= 5849u) {
		return 17u;
	}
	if (earfcn >= 5850u && earfcn <= 5999u) {
		return 18u;
	}
	if (earfcn >= 6000u && earfcn <= 6149u) {
		return 19u;
	}
	if (earfcn >= 6150u && earfcn <= 6449u) {
		return 20u;
	}
	if (earfcn >= 8040u && earfcn <= 8689u) {
		return 25u;
	}
	if (earfcn >= 8690u && earfcn <= 9039u) {
		return 26u;
	}
	if (earfcn >= 9210u && earfcn <= 9659u) {
		return 28u;
	}
	if (earfcn >= 36200u && earfcn <= 36349u) {
		return 34u;
	}
	if (earfcn >= 37750u && earfcn <= 38249u) {
		return 38u;
	}
	if (earfcn >= 38250u && earfcn <= 38649u) {
		return 39u;
	}
	if (earfcn >= 38650u && earfcn <= 39649u) {
		return 40u;
	}
	if (earfcn >= 39650u && earfcn <= 41589u) {
		return 41u;
	}
	if (earfcn >= 41590u && earfcn <= 43589u) {
		return 42u;
	}
	if (earfcn >= 43590u && earfcn <= 45589u) {
		return 43u;
	}
	if (earfcn >= 55240u && earfcn <= 56739u) {
		return 48u;
	}
	if (earfcn >= 66436u && earfcn <= 67335u) {
		return 66u;
	}
	if (earfcn >= 68586u && earfcn <= 68935u) {
		return 71u;
	}
	return 0u;
}

static uint16_t
bb_nrarfcn_to_nr_band(uint32_t arfcn, uint16_t mcc)
{
	if (arfcn >= 123400u && arfcn <= 130400u) {
		return 71u;
	}
	if (arfcn >= 151600u && arfcn <= 160600u) {
		return 28u;
	}
	if (arfcn >= 158200u && arfcn <= 164200u) {
		return 20u;
	}
	if (arfcn >= 173800u && arfcn <= 178800u) {
		return 5u;
	}
	if (arfcn >= 185000u && arfcn <= 192000u) {
		return 8u;
	}
	if (arfcn >= 361000u && arfcn <= 376000u) {
		return 3u;
	}
	if (arfcn >= 386000u && arfcn <= 398000u) {
		return 2u;
	}
	if (arfcn >= 422000u && arfcn <= 434000u) {
		return (mcc == 310u || mcc == 311u || mcc == 302u) ? 66u : 1u;
	}
	if (arfcn >= 434001u && arfcn <= 440000u) {
		return 66u;
	}
	if (arfcn >= 460000u && arfcn <= 480000u) {
		return 40u;
	}
	if (arfcn >= 499200u && arfcn <= 537999u) {
		/* China (MCC 460) and US (MCC 310/311) deploy n41 across 499200..537999 (incl. 504990..527999). */
		if (mcc == 460u || mcc == 310u || mcc == 311u) {
			return 41u;
		}
		if (arfcn >= 524000u) {
			return 7u;
		}
		if (arfcn >= 514000u) {
			return 38u;
		}
		return 41u;
	}
	if (arfcn == 538000u) {
		return 7u;
	}
	if (arfcn >= 620000u && arfcn <= 653333u) {
		return 78u;
	}
	if (arfcn >= 653334u && arfcn <= 680000u) {
		return 77u;
	}
	if (arfcn >= 693334u && arfcn <= 733333u) {
		return 79u;
	}
	return 0u;
}

static void
bb_nas_cell_trans_add(uint8_t slot, uint64_t generation, uint16_t client_txn)
{
	unsigned pick = 0u, oldest = 0u;
	bool found = false;

	for (unsigned i = 0u; i < BB_CELL_TRANS_MAX; i++) {
		if (bb_nas_cell_trans[i].used && bb_nas_cell_trans[i].slot == slot &&
		    bb_nas_cell_trans[i].generation == generation &&
		    bb_nas_cell_trans[i].client_txn == client_txn) {
			pick = i;
			found = true;
			break;
		}
		if (!found && (!bb_nas_cell_trans[i].used ||
		    !bbq_queued_client_current(&bb_qmux, bb_nas_cell_trans[i].slot, bb_nas_cell_trans[i].generation))) {
			pick = i;
			found = true;
		}
		if (bb_nas_cell_trans_order - bb_nas_cell_trans[i].order >
		    bb_nas_cell_trans_order - bb_nas_cell_trans[oldest].order) {
			oldest = i;
		}
	}
	if (!found) {
		pick = oldest;
	}
	bb_nas_cell_trans[pick].used = true;
	bb_nas_cell_trans[pick].slot = slot;
	bb_nas_cell_trans[pick].client_txn = client_txn;
	bb_nas_cell_trans[pick].generation = generation;
	bb_nas_cell_trans[pick].order = ++bb_nas_cell_trans_order;
}

static bool
bb_nas_cell_trans_take(uint32_t slot, uint64_t generation, uint16_t client_txn)
{
	for (unsigned i = 0u; i < BB_CELL_TRANS_MAX; i++) {
		if (bb_nas_cell_trans[i].used && bb_nas_cell_trans[i].slot == slot &&
		    bb_nas_cell_trans[i].generation == generation &&
		    bb_nas_cell_trans[i].client_txn == client_txn) {
			bb_nas_cell_trans[i].used = false;
			return true;
		}
	}
	return false;
}

static void
bb_nas_cell_trans_clear(uint32_t slot, uint64_t generation, uint16_t client_txn)
{
	(void)bb_nas_cell_trans_take(slot, generation, client_txn);
}

static void
bb_waffle_nas_translate_0043_to_5556(struct bbq_result *r, uint8_t *frame, uint32_t room)
{
	static uint32_t logged;
	uint8_t out_tlvs[640];
	uint32_t out_len = 0u, rlen = 0u, tlen, n;
	uint16_t client_txn, qmi_err = 0u, nr_band = 0u;
	uint8_t lte_band = 0u;
	uint32_t nb_count = 0u, nr_e5_count = 0u;
	bool lte_ok = false, nr_ok = false, nr_nci_valid = false;

	if (!annibale_platform_is_waffle() || r->service != 0x03u || r->slot < 0 ||
	    r->slot >= (int)BBQ_MAX_CLIENTS || r->len < BBQ_HDR + BBQ_SDU_HDR) {
		return;
	}
	uint8_t *sdu = frame + BBQ_HDR;
	if (sdu[0] != BBQ_RESPONSE || bbq_rd16(sdu + 3) != 0x0043u) {
		return;
	}
	tlen = bbq_rd16(sdu + 5);
	if (BBQ_HDR + BBQ_SDU_HDR + tlen != r->len) {
		return;
	}
	client_txn = (uint16_t)bbq_rd16(sdu + 1);
	if (!bb_nas_cell_trans_take((uint32_t)r->slot, bb_qmux.client[r->slot].generation, client_txn)) {
		return;
	}
	const uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	const uint8_t *res = bbq_tlv(tlvs, tlen, 0x02u, &rlen);
	if (res == NULL || rlen != 4u) {
		qmi_err = BBQ_ERR_INTERNAL;
	} else if (bbq_rd16(res) != 0u) {
		uint16_t raw_err = (uint16_t)bbq_rd16(res + 2u);
		qmi_err = (raw_err == 0x004au) ? 0u : raw_err;
	} else {
		const uint8_t *lte = NULL, *nr_info = NULL, *nr_nb = NULL;
		uint32_t ext_earfcn = 0u, nr_arfcn = 0u, nr_nb_len = 0u, off = 0u;
		bool has_ext_earfcn = false, has_nr_arfcn = false;

		while (tlen - off >= 3u) {
			uint8_t tag = tlvs[off];
			uint32_t len = bbq_rd16(tlvs + off + 1u);
			if (len > tlen - off - 3u) {
				break;
			}
			const uint8_t *v = tlvs + off + 3u;
			if (tag == 0x13u && lte == NULL && len >= 19u && len == 19u + 10u * (uint32_t)v[18]) {
				lte = v;
			} else if (tag == 0x1eu && len == 4u) {
				uint32_t a = bbq_rd32(v);
				if (a > 0u && a <= 262143u) {
					ext_earfcn = a;
					has_ext_earfcn = true;
				}
			} else if (tag == 0x2eu && len == 4u) {
				uint32_t a = bbq_rd32(v);
				if (a <= 3279165u) {
					nr_arfcn = a;
					has_nr_arfcn = true;
				}
			} else if (tag == 0x2fu && nr_info == NULL && len == 22u) {
				nr_info = v;
			} else if (tag == 0x30u && nr_nb == NULL && len >= 1u) {
				nr_nb = v;
				nr_nb_len = len;
			}
			off += 3u + len;
		}
		if (lte != NULL) {
			uint16_t mcc = 0u, mnc = 0u;
			if (bb_decode_plmn_bcd(lte + 1u, &mcc, &mnc)) {
				uint32_t tac = bbq_rd16(lte + 4u);
				uint32_t cell_id = bbq_rd32(lte + 6u);
				uint32_t earfcn = has_ext_earfcn ? ext_earfcn : bbq_rd16(lte + 10u);
				uint16_t pci = (uint16_t)bbq_rd16(lte + 12u);
				uint8_t d3[1u + 50u];

				lte_band = bb_earfcn_to_lte_band(earfcn);
				memset(d3, 0, sizeof(d3));
				d3[0] = 1u;
				uint8_t *rec = d3 + 1u;
				bbq_wr16(rec + 0x00u, 0u);
				bbq_wr16(rec + 0x02u, mcc);
				bbq_wr16(rec + 0x04u, mnc);
				rec[0x06u] = lte_band > 0u ? (uint8_t)(lte_band - 1u) : 0u;
				bbq_wr32(rec + 0x07u, tac);
				bbq_wr32(rec + 0x0bu, cell_id);
				bbq_wr32(rec + 0x0fu, earfcn);
				bbq_wr16(rec + 0x13u, pci);
				if (out_len + 3u + sizeof(d3) <= sizeof(out_tlvs)) {
					out_len += bb_tlv(out_tlvs + out_len, 0xd3u, d3, sizeof(d3));
					lte_ok = true;
				}
				uint8_t d4[1u + 8u * 27u];
				memset(d4, 0, sizeof(d4));
				uint32_t ncells = lte[18];
				for (uint32_t i = 0u; i < ncells && nb_count < 8u; i++) {
					const uint8_t *cell = lte + 19u + 10u * i;
					uint16_t npci = (uint16_t)bbq_rd16(cell);
					if (npci == pci) {
						continue;
					}
					int16_t nrsrq = (int16_t)bbq_rd16(cell + 2u);
					int16_t nrsrp = (int16_t)bbq_rd16(cell + 4u);
					uint8_t *nrec = d4 + 1u + nb_count * 27u;
					bbq_wr32(nrec + 0x00u, earfcn);
					bbq_wr16(nrec + 0x04u, npci);
					bbq_wr16(nrec + 0x06u, (uint16_t)(int16_t)(nrsrp / 10));
					bbq_wr16(nrec + 0x08u, (uint16_t)(int16_t)(nrsrq / 10));
					nb_count++;
				}
				if (nb_count > 0u) {
					uint32_t d4_len = 1u + nb_count * 27u;
					d4[0] = (uint8_t)nb_count;
					if (out_len + 3u + d4_len <= sizeof(out_tlvs)) {
						out_len += bb_tlv(out_tlvs + out_len, 0xd4u, d4, d4_len);
					}
				}
			}
		}
		if (nr_info != NULL) {
			uint16_t nr_mcc = 0u, nr_mnc = 0u;
			uint16_t nr_pci = (uint16_t)bbq_rd16(nr_info + 14u);
			uint64_t nr_nci = bb_rd64(nr_info + 6u);
			nr_nci_valid = (nr_nci > 0ULL && nr_nci < 0xfffffffffULL);
			if (bb_decode_plmn_bcd(nr_info, &nr_mcc, &nr_mnc) && nr_pci <= 1007u && nr_nci_valid) {
				uint32_t nr_tac = ((uint32_t)nr_info[3] << 16) | ((uint32_t)nr_info[4] << 8) |
				    (uint32_t)nr_info[5];
				if (nr_tac == 0xffffffu) {
					nr_tac = 0u;
				}
				int16_t nr_rsrq = (int16_t)bbq_rd16(nr_info + 16u);
				int16_t nr_rsrp = (int16_t)bbq_rd16(nr_info + 18u);
				uint8_t e4[1u + 56u];

				nr_band = has_nr_arfcn ? bb_nrarfcn_to_nr_band(nr_arfcn, nr_mcc) : 0u;
				memset(e4, 0, sizeof(e4));
				e4[0] = 1u;
				uint8_t *rec = e4 + 1u;
				bbq_wr16(rec + 0x00u, 0u);
				bbq_wr16(rec + 0x02u, nr_mcc);
				bbq_wr16(rec + 0x04u, nr_mnc);
				bbq_wr16(rec + 0x06u, nr_band);
				bbq_wr32(rec + 0x08u, nr_tac);
				bb_wr64(rec + 0x0cu, nr_nci);
				bbq_wr32(rec + 0x14u, nr_arfcn);
				bbq_wr16(rec + 0x18u, nr_pci);
				/* 0x1a/0x1e are latitude/longitude (left 0); RSRP/RSRQ go in TLV 0xe5. */
				bbq_wr32(rec + 0x30u, 1u);
				if (out_len + 3u + sizeof(e4) <= sizeof(out_tlvs)) {
					out_len += bb_tlv(out_tlvs + out_len, 0xe4u, e4, sizeof(e4));
					nr_ok = true;
				}
				/* TLV 0xe5 (NR5G Neighbor/Signal list, 1 + N*26B): serving signal + TLV 0x30 neighbors */
				uint8_t e5[1u + 8u * 26u];
				memset(e5, 0, sizeof(e5));
				uint8_t *srec = e5 + 1u;
				bbq_wr32(srec + 0x00u, nr_arfcn);
				bbq_wr16(srec + 0x04u, nr_pci);
				bbq_wr16(srec + 0x06u, (uint16_t)(int16_t)(nr_rsrp / 10));
				bbq_wr16(srec + 0x08u, (uint16_t)(int16_t)(nr_rsrq / 10));
				srec[0x0au] = 0u; /* scs */
				srec[0x0bu] = 1u; /* is_sa */
				nr_e5_count = 1u;
				if (nr_nb != NULL && nr_nb_len >= 1u) {
					uint32_t nb_n = nr_nb[0];
					uint32_t stride = 0u;
					bool has_nb_arfcn = false;
					if (nb_n > 0u) {
						if (nr_nb_len == 1u + 8u * nb_n) {
							stride = 8u;
						} else if (nr_nb_len == 1u + 6u * nb_n) {
							stride = 6u;
						} else if (nr_nb_len == 1u + 12u * nb_n) {
							stride = 12u;
							has_nb_arfcn = true;
						}
					}
					for (uint32_t i = 0u; stride != 0u && i < nb_n && nr_e5_count < 8u; i++) {
						const uint8_t *cell = nr_nb + 1u + stride * i;
						uint32_t carfcn = has_nb_arfcn ? bbq_rd32(cell) : nr_arfcn;
						const uint8_t *cf = has_nb_arfcn ? cell + 4u : cell;
						uint16_t cpci = (uint16_t)bbq_rd16(cf);
						int16_t crsrq = (int16_t)bbq_rd16(cf + 2u);
						int16_t crsrp = (int16_t)bbq_rd16(cf + 4u);
						if (cpci > 1007u || carfcn > 3279165u || (cpci == nr_pci && carfcn == nr_arfcn)) {
							continue;
						}
						uint8_t *nrec = e5 + 1u + nr_e5_count * 26u;
						bbq_wr32(nrec + 0x00u, carfcn);
						bbq_wr16(nrec + 0x04u, cpci);
						bbq_wr16(nrec + 0x06u, (uint16_t)(int16_t)(crsrp / 10));
						bbq_wr16(nrec + 0x08u, (uint16_t)(int16_t)(crsrq / 10));
						nrec[0x0au] = 0u;
						nrec[0x0bu] = 1u;
						nrec[0x11u] = (carfcn != nr_arfcn) ? 1u : 0u;
						nr_e5_count++;
					}
				}
				uint32_t e5_len = 1u + nr_e5_count * 26u;
				e5[0] = (uint8_t)nr_e5_count;
				if (out_len + 3u + e5_len <= sizeof(out_tlvs)) {
					out_len += bb_tlv(out_tlvs + out_len, 0xe5u, e5, e5_len);
				}
			}
		}
	}
	n = bbq_service_message(BBQ_RESPONSE, client_txn, 0x5556u, 0x03u, r->cid,
	    qmi_err, out_len != 0u ? out_tlvs : NULL, out_len, frame, room);
	if (n != 0u) {
		r->len = n;
		r->message = 0x5556u;
	}
	int mux_i = (r->slot >= 0 && (size_t)r->slot < sizeof(bb_qmux.client) / sizeof(bb_qmux.client[0])) ?
	    bbq_client_mux_index(&bb_qmux.client[r->slot]) : -1;
	uint8_t sub_idx = (mux_i >= 0 && mux_i < 2) ? (uint8_t)mux_i : 0u;
	bool state_changed = !bb_cell_trans_last[sub_idx].valid ||
	    bb_cell_trans_last[sub_idx].lte_ok != lte_ok ||
	    bb_cell_trans_last[sub_idx].nr_ok != nr_ok ||
	    bb_cell_trans_last[sub_idx].lte_band != lte_band ||
	    bb_cell_trans_last[sub_idx].nr_band != nr_band ||
	    bb_cell_trans_last[sub_idx].nci_valid != nr_nci_valid ||
	    bb_cell_trans_last[sub_idx].qmi_err != qmi_err;
	if (state_changed) {
		bb_cell_trans_last[sub_idx].valid = true;
		bb_cell_trans_last[sub_idx].lte_ok = lte_ok;
		bb_cell_trans_last[sub_idx].nr_ok = nr_ok;
		bb_cell_trans_last[sub_idx].lte_band = lte_band;
		bb_cell_trans_last[sub_idx].nr_band = nr_band;
		bb_cell_trans_last[sub_idx].nci_valid = nr_nci_valid;
		bb_cell_trans_last[sub_idx].qmi_err = qmi_err;
	}
	if (logged < 16u || (state_changed && logged < 256u)) {
		logged++;
		IOLog("annibale-bb: waffle NAS 0x0043->0x5556 sub=%u cid=%u err=0x%x lte=%u(band=%u,nb=%u) nr=%u(band=%u,nci=%u,e5=%u)\n",
		    sub_idx, r->cid, qmi_err, lte_ok ? 1u : 0u, lte_band, nb_count, nr_ok ? 1u : 0u, nr_band,
		    nr_nci_valid ? 1u : 0u, nr_e5_count);
	}
}

/* Strip TLVs with tag >= min_tag from a QMI SDU. Returns rewritten SDU length (including BBQ_SDU_HDR when kept==0
 * if allow_empty), or 0 if nothing needed stripping or the SDU was malformed. */
static uint32_t
bb_nas_strip_tlvs_ge(const uint8_t *sdu, uint32_t n, uint8_t min_tag, bool allow_empty,
    uint8_t *out, uint32_t room, uint32_t *stripped_out, uint32_t *kept_out)
{
	if (n < BBQ_SDU_HDR || room < BBQ_SDU_HDR) {
		return 0;
	}
	uint32_t tlen = bbq_rd16(sdu + 5);
	if (BBQ_SDU_HDR + tlen != n) {
		return 0;
	}
	const uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	uint32_t off = 0, kept = 0, stripped = 0;
	while (tlen - off >= 3u) {
		uint32_t len = bbq_rd16(tlvs + off + 1);
		if (len > tlen - off - 3u) {
			return 0;
		}
		if (tlvs[off] >= min_tag) {
			stripped++;
		} else {
			kept += 3u + len;
		}
		off += 3u + len;
	}
	if (off != tlen || stripped == 0 || (!allow_empty && kept == 0) || BBQ_SDU_HDR + kept > room) {
		return 0;
	}
	memcpy(out, sdu, BBQ_SDU_HDR);
	uint32_t w = BBQ_SDU_HDR;
	for (off = 0; off < tlen;) {
		uint32_t len = bbq_rd16(tlvs + off + 1);
		if (tlvs[off] < min_tag) {
			memcpy(out + w, tlvs + off, 3u + len);
			w += 3u + len;
		}
		off += 3u + len;
	}
	bbq_wr16(out + 5, kept);
	if (stripped_out != NULL) {
		*stripped_out = stripped;
	}
	if (kept_out != NULL) {
		*kept_out = kept;
	}
	return w;
}

static void
bb_nas_merge_ind_mask(unsigned sub, uint8_t *sdu, uint32_t n)
{
	if (sub >= 2u || n < BBQ_SDU_HDR) {
		return;
	}
	uint32_t tlen = bbq_rd16(sdu + 5);
	if (BBQ_SDU_HDR + tlen > n) {
		return;
	}
	uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	uint32_t off = 0;
	while (tlen - off >= 3u) {
		uint8_t t = tlvs[off];
		uint32_t len = bbq_rd16(tlvs + off + 1);
		if (len > tlen - off - 3u) {
			break;
		}
		if (t < 0x80u && len == 1u) {
			uint32_t wi = (uint32_t)t >> 5;
			uint32_t bit = 1u << ((uint32_t)t & 31u);
			if (tlvs[off + 3u] != 0u) {
				bb_nas_ind_mask[sub][wi] |= bit;
			} else if ((bb_nas_ind_mask[sub][wi] & bit) != 0u) {
				tlvs[off + 3u] = 1u;
			}
		}
		off += 3u + len;
	}
}

/* Whether a request has TLVs and all of them are Apple's. */
static bool
bb_apple_tlvs_only(const uint8_t *tlvs, uint32_t n)
{
	uint32_t i = 0;

	while (n - i >= 3u) {
		uint32_t len = (uint32_t)tlvs[i + 1] | (uint32_t)tlvs[i + 2] << 8;
		if (tlvs[i] < 0xa0u || len > n - i - 3u) {
			return false;
		}
		i += 3u + len;
	}
	return n != 0 && i == n;
}

/*
 * Copy a NAS 0x33 SDU into `out` without Apple's extension TLVs (0xa0 and up).
 * In round daily-k36b a mixed 0x33 (standard TLV 0x31 + Apple TLV 0xa0) stalled the shared NAS port.
 * Returns the rewritten SDU length when at least one Apple TLV was removed and at least one standard
 * TLV remains; returns 0 otherwise (nothing to strip, Apple-only, malformed, or out of room).
 */
static uint32_t
bb_nas_strip_apple_tlvs(const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room, uint32_t *stripped_out)
{
	if (n < BBQ_SDU_HDR || room < BBQ_SDU_HDR) {
		return 0;
	}
	uint32_t tlen = bbq_rd16(sdu + 5);
	if (BBQ_SDU_HDR + tlen != n) {
		return 0;
	}
	const uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	uint32_t off = 0, kept = 0, stripped = 0;
	while (tlen - off >= 3u) {
		uint32_t len = bbq_rd16(tlvs + off + 1);
		if (len > tlen - off - 3u) {
			return 0;
		}
		if (tlvs[off] >= 0xa0u) {
			stripped++;
		} else {
			kept += 3u + len;
		}
		off += 3u + len;
	}
	if (off != tlen || stripped == 0 || kept == 0 || BBQ_SDU_HDR + kept > room) {
		return 0;
	}
	memcpy(out, sdu, BBQ_SDU_HDR);
	uint32_t w = BBQ_SDU_HDR;
	for (off = 0; off < tlen;) {
		uint32_t len = bbq_rd16(tlvs + off + 1);
		if (tlvs[off] < 0xa0u) {
			memcpy(out + w, tlvs + off, 3u + len);
			w += 3u + len;
		}
		off += 3u + len;
	}
	bbq_wr16(out + 5, kept);
	if (stripped_out != NULL) {
		*stripped_out = stripped;
	}
	return w;
}

static bool
bb_nas_sub_local(uint32_t channel, struct bbq_result &r, const uint8_t *sdu,
    int8_t *nas_bind_sub = NULL, bool *nas_cell_added = NULL)
{
	static uint32_t logged, logged_apple, logged_strip;
	uint32_t n, vlen = 0, message = r.len >= BBQ_SDU_HDR ? bbq_rd16(sdu + 3) : 0;
	const uint8_t *v;
	bool apple = false;

	if (r.service != 0x03u || r.slot < 0 || bbq_mux_index(r.service) < 0 || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) > r.len) {
		return false;
	}
	/* Apple proprietary NAS 0x55xx NR5G/VoWifi queries (e.g. 0x5562): SM8650 MPSS returns NOT_SUPPORTED (0x5e).
	 * On Waffle, translate 0x5556 <-> standard 0x0043 (GetCellLocationInfo) and answer 0x5557 OK locally
	 * so QMICellMonitorCommandDriver stays enabled for CoreLocation cell positioning. */
	if ((message & 0xff00u) == 0x5500u) {
		if (annibale_platform_is_waffle()) {
			if (message == 0x5557u) {
				n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, 0u,
				    NULL, 0, bb_out, sizeof(bb_out));
				if (n != 0) {
					bb_push(channel, bb_out, n);
				}
				return true;
			}
			if (message == 0x5556u) {
				uint16_t client_txn = (uint16_t)bbq_rd16(sdu + 1);
				bb_nas_cell_trans_add((uint8_t)r.slot, bb_qmux.client[r.slot].generation, client_txn);
				if (nas_cell_added != NULL) {
					*nas_cell_added = true;
				}
				uint8_t *out_sdu = bb_out + BBQ_HDR;
				out_sdu[0] = BBQ_REQUEST;
				bbq_wr16(out_sdu + 1, client_txn);
				bbq_wr16(out_sdu + 3, 0x0043u);
				bbq_wr16(out_sdu + 5, 0u);
				r.len = BBQ_SDU_HDR;
				r.message = 0x0043u;
				r.rewritten = 1;
				return false;
			}
		}
		n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, BBQ_ERR_NOT_SUPPORTED,
		    NULL, 0, bb_out, sizeof(bb_out));
		if (n != 0) {
			bb_push(channel, bb_out, n);
		}
		return true;
	}
	uint64_t generation = bb_qmux.client[r.slot].generation;
	uint32_t local_err = 0u;
	if (message == 0x45u && (v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &vlen)) != NULL && vlen >= 1u) {
		bb_nas_sub[r.slot].generation = generation;
		bb_nas_sub[r.slot].subscription = v[0];
		if (v[0] >= 2u) {
			/* Keep unsupported subscriptions (>= 2) isolated from SIM 1 and SIM 2 shared ports. */
			bbq_mux_set_secondary(&bb_qmux, (unsigned)r.slot, 2u);
		} else if (annibale_platform_is_waffle()) {
			unsigned sub = v[0] == 1u ? 1u : 0u;
			bbq_mux_set_secondary(&bb_qmux, (unsigned)r.slot, sub);
			/* Cache BindSubscription per shared port so multiple CommCenter clients never
			 * repeatedly re-bind and stall svc 0x3[sub 1] on SM8650 MPSS. */
			if (bb_nas_port_bound[sub] >= 1u) {
				if (bb_nas_port_bound[sub] == 1u) {
					auto &w = bb_bind_wait[sub][r.slot];
					uint16_t txn = (uint16_t)bbq_rd16(sdu + 1);
					if (w.generation == generation && w.txn != txn) {
						n = bbq_service_message(BBQ_RESPONSE, txn, message, r.service, r.cid,
						    BBQ_ERR_INTERNAL, NULL, 0, bb_out, sizeof(bb_out));
						if (n) bb_push(channel, bb_out, n, r.slot);
						return true;
					}
					w = { generation, txn };
					bb_nas_port_bind_dedup[sub] = true;
					return true;
				}
				n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service,
				    r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
				if (n != 0) {
					bb_push(channel, bb_out, n);
				}
				return true;
			}
			bb_nas_port_bound[sub] = 1u;
			bb_nas_port_rebind_want[sub] = false;
			if (nas_bind_sub != NULL) {
				*nas_bind_sub = (int8_t)sub;
			}
			if (sub == 1u) {
				bb_usage_pre_request_sub1(r.slot);
			}
			return false;
		} else {
			bbq_mux_set_secondary(&bb_qmux, (unsigned)r.slot, 0u);
			if (v[0] == 0) {
				return false;
			}
		}
	} else if (bb_nas_sub[r.slot].generation == generation && bb_nas_sub[r.slot].subscription >= 2u) {
		/* Keep unsupported subscriptions (>= 2) off SIM 1's shared port. */
		if (message != 0x33u && message != 0x03u) {
			local_err = BBQ_ERR_NOT_SUPPORTED;
		}
	} else if (annibale_platform_is_waffle() && (message == 0x03u || message == 0x6cu)) {
		/* Strip Apple extension TLVs (>=0x80) from NAS RegisterIndications (0x0003) and ConfigSigInfo2 (0x006C).
		 * An emptied 0x0003 is answered OK locally (fixes MPSS err=0x11 on cid 18/19), and non-empty 0x0003
		 * requests OR-merge 1B boolean flags monotonically per subscription. */
		unsigned sub = (bb_nas_sub[r.slot].generation == generation && bb_nas_sub[r.slot].subscription == 1u) ? 1u : 0u;
		uint32_t stripped = 0, kept = 0;
		uint32_t new_len = bb_nas_strip_tlvs_ge(sdu, r.len, 0x80u, message == 0x03u,
		    bb_out + BBQ_HDR, (uint32_t)(sizeof(bb_out) - BBQ_HDR), &stripped, &kept);
		if (new_len != 0u) {
			if (message == 0x03u && kept == 0u) {
				n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service,
				    r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
				if (n != 0) {
					bb_push(channel, bb_out, n);
				}
				if (logged_apple++ < 16u) {
					IOLog("annibale-bb: NAS 0x03 cid=%u sub=%u Apple-only (%u TLVs) answered OK locally\n",
					    r.cid, sub, stripped);
				}
				return true;
			}
			r.len = new_len;
			r.rewritten = 1;
			if (message == 0x03u) {
				bb_nas_merge_ind_mask(sub, bb_out + BBQ_HDR, r.len);
			}
			if (logged_strip++ < 16u) {
				IOLog("annibale-bb: NAS 0x%x cid=%u sub=%u stripped %u Apple TLV(s)\n",
				    message, r.cid, sub, stripped);
			}
			return false;
		}
		if (message == 0x03u && r.len <= sizeof(bb_out) - BBQ_HDR) {
			memcpy(bb_out + BBQ_HDR, sdu, r.len);
			bb_nas_merge_ind_mask(sub, bb_out + BBQ_HDR, r.len);
			r.rewritten = 1;
		}
		return false;
	} else if (message != 0x33u) {
		return false;
	} else if (bb_nas_sub[r.slot].generation != generation || bb_nas_sub[r.slot].subscription == 0 ||
	    (annibale_platform_is_waffle() && bb_nas_sub[r.slot].subscription == 1u)) {
		apple = bb_apple_tlvs_only(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5));
		if (!apple) {
			uint32_t stripped = 0;
			uint32_t new_len = bb_nas_strip_apple_tlvs(sdu, r.len, bb_out + BBQ_HDR,
			    (uint32_t)(sizeof(bb_out) - BBQ_HDR), &stripped);
			if (new_len != 0) {
				r.len = new_len;
				r.rewritten = 1;
				if (logged_strip++ < 16u) {
					IOLog("annibale-bb: NAS preferences of cid %u: stripped %u Apple TLV(s)\n", r.cid, stripped);
				}
			}
			if (annibale_platform_is_waffle()) {
				unsigned sub = (bb_nas_sub[r.slot].generation == generation &&
				    bb_nas_sub[r.slot].subscription == 1u) ? 1u : 0u;
				const uint8_t *cur = r.rewritten ? (bb_out + BBQ_HDR) : sdu;
				uint32_t tlen = bbq_rd16(cur + 5);
				bool sub1_rearm = false;
				if (BBQ_SDU_HDR + tlen <= r.len) {
					const uint8_t *tlvs = cur + BBQ_SDU_HDR;
					uint32_t off = 0u;
					while (tlen - off >= 3u) {
						uint32_t l = bbq_rd16(tlvs + off + 1u);
						if (l > tlen - off - 3u) {
							break;
						}
						uint8_t tag = tlvs[off];
						if (tag == 0x33u && l == 1u && tlvs[off + 3u] != 0u) {
							static uint32_t logged_sa;
							uint8_t prev = tlvs[off + 3u];
							if (!r.rewritten) {
								if (r.len > sizeof(bb_out) - BBQ_HDR) {
									break;
								}
								memcpy(bb_out + BBQ_HDR, sdu, r.len);
								r.rewritten = 1;
								tlvs = bb_out + BBQ_HDR + BBQ_SDU_HDR;
							}
							(bb_out + BBQ_HDR + BBQ_SDU_HDR)[off + 3u] = 0u;
							if (logged_sa++ < 16u) {
								IOLog("annibale-bb: waffle NAS 0x33 cid=%u sub=%u rewrote TLV 0x33 (nr5g_disable_mode %u->0)\n",
								    r.cid, sub, prev);
							}
						} else if (sub == 1u) {
							if (tag == 0x21u && ((l >= 4u && bbq_rd32(tlvs + off + 3u) != 2u) ||
							    (l == 1u && tlvs[off + 3u] != 2u))) {
								sub1_rearm = true;
							} else if (tag == 0x31u && l >= 1u) {
								sub1_rearm = true;
							}
						}
						off += 3u + l;
					}
				}
				if (sub == 1u && sub1_rearm) {
					bb_waffle_nas33_rearm_sub1();
				}
			}
			return false;
		}
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, local_err, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (apple) {
		if (logged_apple++ < 16u) {
			IOLog("annibale-bb: NAS preferences of cid %u with Apple's TLVs only (first 0x%x) answered here\n", r.cid,
			    sdu[BBQ_SDU_HDR]);
		}
	} else if (logged++ < 16u) {
		IOLog("annibale-bb: NAS message 0x%x of cid %u (subscription %u) answered here, not sent to the shared port\n", message,
		    r.cid, bb_nas_sub[r.slot].subscription);
	}
	return true;
}

/*
 * Waffle SM8650 DSDS & 23G90 QMI hygiene (strictly waffle-gated; K90 untouched):
 *  - DMS (0x02) 0x002e (SetOperatingMode): in QMI DMS, 0=ONLINE and 1=LOW_POWER are reversible,
 *    whereas 2=FTM, 3=OFFLINE, 4=RESET, 5=SHUTTING_DOWN, 6=PERSISTENT_LOW_POWER and
 *    7=MODE_ONLY_LOW_POWER kill SM8650 MPSS RF permanently without SSR. Forward ONLY mode 0 and
 *    mode 1; acknowledge mode >= 2 locally with err=0.
 *  - DMS (0x02) 0x555c: Apple proprietary DMS extension -> NOT_SUPPORTED locally.
 *  - PDC (0x24) 0x0020 (Reset): SM8650 MPSS drops it silently, causing a 20s timeout stall ->
 *    NOT_SUPPORTED locally.
 *  - UIM (0x0b) 0x006e (MapProvisioningSessionToSlot): Apple multi-slot session map; SM8650 MPSS
 *    already activates both USIMs to READY and rejects 0x006e, so acknowledge OK locally so
 *    DataSubscriptionController publishes /cc/props/subscription_configuration -> kSimStateReady.
 *  - UIM (0x0b) 0x5558..0x555f: Apple unmapped-card extensions -> NOT_SUPPORTED (0x5e) locally
 *    instead of MPSS 0x47 (INVALID_QMI_CMD).
 *  - WDS (0x01) 0x555b/0x5569/0x5570 -> OK; other 0x5556..0x5572 -> NOT_SUPPORTED.
 *  - NAS (0x03) 0x00eb/0x00ec (DisableIccid) & DSD (0x2a) 0x5550..0x5553 -> NOT_SUPPORTED.
 */
static bool
bb_waffle_std_local(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	static uint32_t logged_uim6e, logged_dms_reset, logged_dms_fwd, logged_other;
	uint16_t message, err;
	uint32_t n;

	if (!annibale_platform_is_waffle() || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST) {
		return false;
	}
	message = (uint16_t)bbq_rd16(sdu + 3);
	if (r.service == 0x02u) {
		if (message == 0x002eu && BBQ_SDU_HDR + bbq_rd16(sdu + 5) <= r.len) {
			uint32_t vlen = 0;
			const uint8_t *v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &vlen);
			if (v != NULL && vlen >= 1u) {
				if (v[0] >= 2u) {
					err = 0u;
					if (logged_dms_reset++ < 64u) {
						IOLog("annibale-bb: waffle DMS 0x002e mode=%u cid=%u intercepted locally (err=0, MPSS kept alive)\n",
						    v[0], r.cid);
					}
				} else {
					if (v[0] == 0u) {
						bb_waffle_dms_online_req = true;
					} else if (v[0] == 1u) {
						bb_waffle_sub1_usage_ok = false;
					}
					if (logged_dms_fwd++ < 64u) {
						IOLog("annibale-bb: waffle DMS 0x002e mode=%u cid=%u forwarded to MPSS\n",
						    v[0], r.cid);
					}
					return false;
				}
			} else {
				return false;
			}
		} else if (message == 0x555cu) {
			err = BBQ_ERR_NOT_SUPPORTED;
		} else {
			return false;
		}
	} else if (r.service == 0x24u && message == 0x0020u) {
		err = BBQ_ERR_NOT_SUPPORTED;
	} else if (r.service == BBQ_SERVICE_UIM) {
		if (message == 0x006eu) {
			err = 0u;
			if (logged_uim6e++ < 16u) {
				IOLog("annibale-bb: waffle UIM 0x006e MapProvisioningSessionToSlot cid=%u answered OK\n", r.cid);
			}
		} else if (message >= 0x5558u && message <= 0x555fu) {
			err = BBQ_ERR_NOT_SUPPORTED;
		} else {
			return false;
		}
	} else if (r.service == BBQ_SERVICE_WDS) {
		if (message == 0x555bu || message == 0x5569u || message == 0x5570u) {
			err = 0u;
		} else if (message >= 0x5556u && message <= 0x5572u) {
			err = BBQ_ERR_NOT_SUPPORTED;
		} else {
			return false;
		}
	} else if (r.service == 0x03u && (message == 0x00ebu || message == 0x00ecu)) {
		err = BBQ_ERR_NOT_SUPPORTED;
	} else if (r.service == 0x03u && message == 0x010bu) {
		err = 0u;
	} else if (r.service == BBQ_SERVICE_DSD && message >= 0x5550u && message <= 0x5553u) {
		err = BBQ_ERR_NOT_SUPPORTED;
	} else {
		return false;
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, err, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (logged_other++ < 24u && !(r.service == BBQ_SERVICE_UIM && message == 0x006eu) &&
	    !(r.service == 0x02u && message == 0x002eu)) {
		IOLog("annibale-bb: waffle svc 0x%x msg 0x%x cid=%u answered locally (err=0x%x)\n", r.service, message, r.cid, err);
	}
	return true;
}

/* DMS identifiers belong to the modem; never substitute or generate an IMEI.
 * Remember only confirmed BindSubscription replies for this client generation.
 * Only suppress an identifier for secondary when primary returned the same bytes.
 * Without confirmed slot attribution, valid modem values pass through as-is. */
struct bb_waffle_dms_binding {
	uint64_t generation;
	uint16_t txn;
	uint8_t subscription, requested;
};
static bb_waffle_dms_binding bb_waffle_dms_sub[BBQ_MAX_CLIENTS];
/* Volatile primary reference only; cleared on modem restart. Never logged. */
static uint8_t bb_waffle_primary_cdma[2][14];


static void
bb_waffle_dms_track_sub(const struct bbq_result &r, const uint8_t *sdu)
{
	if (!annibale_platform_is_waffle() || r.service != 0x02u || r.slot < 0 || r.slot >= (int)BBQ_MAX_CLIENTS ||
	    r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST || bbq_rd16(sdu + 3) != 0x0054u ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) != r.len) return;
	uint32_t n = 0;
	const uint8_t *v = bbq_tlv(sdu + BBQ_SDU_HDR, r.len - BBQ_SDU_HDR, 1, &n);
	if (!v || (n != 1u && n != 4u) || (n == 4u && (v[1] || v[2] || v[3])) ||
	    (v[0] != 1u && v[0] != 2u)) return;
	bb_waffle_dms_binding &bind = bb_waffle_dms_sub[r.slot];
	if (bind.generation != bb_qmux.client[r.slot].generation) {
		bind = {};
		bind.generation = bb_qmux.client[r.slot].generation;
	}
	bind.requested = v[0];
	bind.txn = bbq_rd16(sdu + 1);
}

static bool
bb_valid_hex_id(const uint8_t *v, uint32_t n, uint32_t size)
{
	if (n != size) return false;
	bool nonzero = false;
	for (uint32_t i = 0; i < n; ++i) {
		uint8_t c = v[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
		nonzero |= c != '0';
	}
	return nonzero;
}

static void
bb_waffle_dms_filter_ids(struct bbq_result *r, uint8_t *frame, uint32_t room)
{
	const uint32_t hdr = BBQ_HDR + BBQ_SDU_HDR;
	if (!annibale_platform_is_waffle() || r->service != 2u || r->len < hdr || r->len > room ||
	    bbq_rd16(frame + 1) != r->len - 1u || frame[BBQ_HDR] != BBQ_RESPONSE) return;
	const uint16_t msg = bbq_rd16(frame + BBQ_HDR + 3);
	const uint32_t tlen = bbq_rd16(frame + BBQ_HDR + 5);
	if ((msg != 0x25u && msg != 0x54u) || hdr + tlen != r->len) return;
	uint8_t *tlvs = frame + hdr;
	/* Validate the entire envelope before moving any payload. */
	for (uint32_t off = 0; off < tlen;) {
		if (tlen - off < 3u) return;
		uint32_t n = bbq_rd16(tlvs + off + 1u);
		if (n > tlen - off - 3u) return;
		off += n + 3u;
	}
	uint32_t nres = 0;
	const uint8_t *res = bbq_tlv(tlvs, tlen, 2u, &nres);
	if (!res || nres != 4u) return;
	bool ok = !bbq_rd16(res) && !bbq_rd16(res + 2);
	bb_waffle_dms_binding *bind = NULL;
	if (r->slot >= 0 && r->slot < (int)BBQ_MAX_CLIENTS &&
	    bb_waffle_dms_sub[r->slot].generation == bb_qmux.client[r->slot].generation)
		bind = &bb_waffle_dms_sub[r->slot];
	if (msg == 0x54u) {
		if (bind && bind->requested && bind->txn == bbq_rd16(frame + BBQ_HDR + 1)) {
			if (ok) bind->subscription = bind->requested;
			bind->requested = 0;
		}
		return;
	}
	if (!ok) return;
	if (bind && bind->subscription == 1u) memset(bb_waffle_primary_cdma, 0, sizeof(bb_waffle_primary_cdma));
	uint32_t dst = 0;
	for (uint32_t off = 0; off < tlen;) {
		uint8_t tag = tlvs[off]; uint32_t n = bbq_rd16(tlvs + off + 1u);
		bool cdma = tag == 0x10u || tag == 0x12u;
		bool omit = false;
		if (cdma) {
			uint8_t *primary = bb_waffle_primary_cdma[tag == 0x12u];
			const uint8_t *val = tlvs + off + 3u;
			omit = !bb_valid_hex_id(val, n, tag == 0x10u ? 8u : 14u);
			if (bind && !omit) {
				bool same = true;
				for (uint32_t i = 0; i < n; ++i) {
					uint8_t c = val[i];
					if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
					if (bind->subscription == 1u) primary[i] = c;
					if (primary[i] != c) same = false;
				}
				if (bind->subscription == 2u && same) omit = true;
			}
		}
		if (!omit) {
			if (dst != off) memmove(tlvs + dst, tlvs + off, n + 3u);
			dst += n + 3u;
		}
		off += n + 3u;
	}
	if (dst != tlen) {
		memset(tlvs + dst, 0, tlen - dst);
		r->len = hdr + dst;
		bbq_wr16(frame + BBQ_HDR + 5, dst);
		bbq_wr16(frame + 1, r->len - 1u);
	}
}

/*
 * Requests the modem has not answered. CommCenter gives a QMI request 25 seconds and then resets the baseband ("Reset requested
 * ...: ATCS_TIMEOUT on message for svc=34 client=1 (txid=9 msgid=0x55)"). The MPSS answers most of COEX's Apple message 0x55
 * NOT_SUPPORTED but leaves some unanswered, and on 2026-12-08 that reset the baseband about every 20 seconds (P13 9.22.4). A
 * request still unanswered after BB_ANSWER_SECONDS is answered here NOT_SUPPORTED; its answer, if it comes later, is dropped.
 * Indications and the requests answered here (CTL, Apple's private services, PDC) are not tracked. Under bb_lock.
 */
#define BB_PENDING              128u
#define BB_ANSWER_SECONDS       20u
#define BB_LATE_SECONDS         120u    /* how long an answered-here entry waits for the late answer it drops */

enum bb_late_state { BB_LATE_NORMAL, BB_LATE_UNDELIVERED, BB_LATE_CLOSED_WAIT, BB_LATE_RESOLVED };
static struct bb_pending {
	uint64_t generation;                    /* the client's when the request left; 0: the entry is free */
	uint64_t due;                           /* answer it here (or, once answered here, forget it) at this time */
	uint32_t slot;
	uint16_t txn, message, mux_txn;
	uint8_t service, cid, nas_sub;
	int8_t mux;
	bool answered;
	enum bb_late_state late_state;
} bb_pending[BB_PENDING];
static uint32_t bb_answered_here;

static bool
bb_pending_late_key(const struct bb_pending &e, unsigned slot, uint64_t generation, uint8_t service,
    uint16_t txn, uint16_t message)
{
	return e.generation == generation && generation != 0 && e.slot == slot && e.service == service &&
	    e.txn == txn && e.message == message && e.mux < 0 && e.late_state != BB_LATE_NORMAL;
}

/* An old direct-port request is still in flight and its local timeout was
 * never queued. A second identical wire key could not distinguish the two
 * responses; refuse only this definitely unsent operation, never resend it.
 * Distinct message/txn or generation is unaffected. The old record is held
 * until a genuine response or the existing bounded late window. */
static bool
bb_telephony_reuse_blocked(unsigned slot, uint64_t generation, uint8_t service, uint8_t cid,
    const uint8_t *sdu, uint32_t len, void *owner = NULL)
{
	struct bb_tel_route *route = bb_tel_stats(service);
	if (route == NULL || len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) != len ||
	    !bbq_queued_client_current(&bb_qmux, slot, generation)) return false;
	for (unsigned i = 0; i < BB_PENDING; i++) {
		struct bb_pending &e = bb_pending[i];
		if (!bb_pending_late_key(e, slot, generation, service, (uint16_t)bbq_rd16(sdu + 1),
		    (uint16_t)bbq_rd16(sdu + 3)) || e.late_state == BB_LATE_RESOLVED) continue;
		route->reuse_block++;
		/* Only a successfully queued error closes the wire key at the
		 * host, not the old modem operation. Its real outcome remains unknown. */
		if (bb_telephony_unsent_error(slot, generation, service, cid, sdu, len, owner)) {
			e.late_state = BB_LATE_CLOSED_WAIT;
		}
		return true;
	}
	return false;
}

/*
 * A request is about to leave for the modem: tracked until answered, from before the send so that an answer cannot overtake it.
 * With every entry in use, the one due first is given up. NULL for what is not a request.
 */
static struct bb_pending *
bb_pending_add(const bb_tx &tx)
{
	struct bb_pending *e = &bb_pending[0];

	if (tx.len < BBQ_SDU_HDR || tx.data[0] != BBQ_REQUEST) {
		return NULL;
	}
	/* A previously resolved late record only suppresses duplicates until
	 * a new request using that key actually enters the send path. */
	if (tx.mux < 0 && bb_tel_stats(tx.service) != NULL) {
		for (unsigned i = 0; i < BB_PENDING; i++) {
			struct bb_pending &q = bb_pending[i];
			if (q.late_state == BB_LATE_RESOLVED &&
			    bb_pending_late_key(q, tx.slot, tx.generation, tx.service,
			    (uint16_t)bbq_rd16(tx.data + 1), (uint16_t)bbq_rd16(tx.data + 3))) q.generation = 0;
		}
	}
	for (unsigned i = 0; i < BB_PENDING; i++) {
		if (bb_pending[i].generation == 0) {
			e = &bb_pending[i];
			break;
		}
		if (bb_pending[i].due < e->due) {
			e = &bb_pending[i];
		}
	}
    if (e->generation && !e->answered && e->late_state == BB_LATE_NORMAL) {
        bb_wms_assoc_retire(e->slot, e->generation, e->service, e->message, (uint16_t)e->txn, true);
        /* A bind whose timeout/correlation record is evicted cannot leave
         * an unconfirmable pending cache forever. Only retire the exact
         * current shared-wire request; a newer port/client is unaffected. */
        if (annibale_platform_is_waffle() && e->service == 0x03u && e->message == 0x0045u &&
            e->nas_sub < 2u && e->mux == (int)e->nas_sub && bb_nas_port_bound[e->nas_sub] == 1u &&
            !bb_nas_port_rebind_inflight[e->nas_sub]) {
            const struct bbq_mux_request *bind = bbq_mux_find(&bb_qmux.mux[e->nas_sub], e->mux_txn);
            if (bind && bind->slot == e->slot && bind->generation == e->generation &&
                bind->message == e->message && bind->client_txn == e->txn) bb_nas_port_bind_failed(e->nas_sub);
        }
    }
	clock_interval_to_deadline(BB_ANSWER_SECONDS, kSecondScale, &e->due);
	e->generation = tx.generation;
	e->slot = tx.slot;
	e->txn = (uint16_t)bbq_rd16(tx.data + 1);
	e->message = (uint16_t)bbq_rd16(tx.data + 3);
	e->mux = tx.mux;
	e->mux_txn = 0;
	e->service = tx.service;
	e->cid = tx.cid;
	e->nas_sub = 0u;
	if (annibale_platform_is_waffle() && tx.service == 0x03u && e->message == 0x0045u &&
	    BBQ_SDU_HDR + bbq_rd16(tx.data + 5) <= tx.len) {
		uint32_t vlen = 0u;
		const uint8_t *v = bbq_tlv(tx.data + BBQ_SDU_HDR, bbq_rd16(tx.data + 5), 0x01u, &vlen);
		if (v != NULL && vlen >= 1u && v[0] == 1u) {
			e->nas_sub = 1u;
		}
	}
	e->answered = false;
	e->late_state = BB_LATE_NORMAL;
	return e;
}

/* Match the actual modem message before any host-side translation. A reused transaction may identify a different request. */
static bool
bb_pending_answered(int slot, uint32_t txn, uint16_t message, uint8_t service, int mux = -1, uint16_t mux_txn = 0, struct bb_pending **late_delivery = NULL)
{
	for (unsigned i = 0; slot >= 0 && slot < (int)BBQ_MAX_CLIENTS && i < BB_PENDING; i++) {
		struct bb_pending *e = &bb_pending[i];
		if (e->generation != 0 && e->slot == (uint32_t)slot && e->txn == txn &&
		    e->message == message && e->service == service && e->mux == mux && e->mux_txn == mux_txn &&
		    e->generation == bb_qmux.client[slot].generation) {
			if (e->late_state == BB_LATE_UNDELIVERED && late_delivery != NULL) {
				/* Preserve the record until the true reply is queued. */
				*late_delivery = e;
				return false;
			}
			if (e->late_state == BB_LATE_CLOSED_WAIT || e->late_state == BB_LATE_RESOLVED) {
				e->late_state = BB_LATE_RESOLVED;
				struct bb_tel_route *route = bb_tel_stats(e->service);
				if (route != NULL) route->late_suppressed++;
				return true;
			}
			bool late = e->answered;
			e->generation = 0;
			return late;
		}
	}
	return false;
}

static void
bb_pending_expire(void)
{
	uint64_t now = mach_absolute_time();

	for (unsigned i = 0; i < BB_PENDING; i++) {
		struct bb_pending *e = &bb_pending[i];
		uint32_t n;

		if (e->generation == 0 || now < e->due) {
			continue;
		}
		/* All failed-delivery states retain their full key only for
		 * BB_LATE_SECONDS, never reissue a local timeout or modem request. */
		if (e->late_state != BB_LATE_NORMAL) {
			e->generation = 0;
			continue;
		}
		if (e->answered || !bbq_queued_client_current(&bb_qmux, e->slot, e->generation)) {
			if (annibale_platform_is_waffle() && !e->answered && e->service == 0x03u) {
				if (e->message == 0x0045u) {
					if (e->nas_sub < 2u && bb_nas_port_bound[e->nas_sub] == 1u &&
					    !bb_nas_port_rebind_inflight[e->nas_sub]) {
						bb_nas_port_bind_failed(e->nas_sub);
					}
				} else if (e->message == 0x0043u) {
					bb_nas_cell_trans_clear(e->slot, e->generation, e->txn);
				}
			}
			e->generation = 0;
			continue;
		}
        bb_wms_assoc_retire(e->slot, e->generation, e->service, e->message, (uint16_t)e->txn, true);
		uint16_t resp_msg = e->message;
		if (annibale_platform_is_waffle() && e->service == 0x03u) {
			if (e->message == 0x0045u) {
				if (e->nas_sub < 2u && bb_nas_port_bound[e->nas_sub] == 1u &&
				    !bb_nas_port_rebind_inflight[e->nas_sub]) {
					bb_nas_port_bind_failed(e->nas_sub);
				}
			} else if (e->message == 0x0043u && bb_nas_cell_trans_take(e->slot, e->generation, e->txn)) {
				resp_msg = 0x5556u;
			}
		}
		n = bbq_service_message(BBQ_RESPONSE, e->txn, resp_msg, e->service, e->cid, BBQ_ERR_NOT_SUPPORTED, NULL, 0, bb_out,
		    sizeof(bb_out));
		bool queued = n != 0 && bb_push(bb_qmux_channel(bb_qmux.client[e->slot].channel),
		    bb_out, n, (int)e->slot);
		struct bb_tel_route *route = bb_tel_stats(e->service);
		if (route != NULL) {
			if (!queued) {
				route->timeout_drop++;
				e->late_state = BB_LATE_UNDELIVERED;
				clock_interval_to_deadline(BB_LATE_SECONDS, kSecondScale, &e->due);
				continue;
			}
			route->timeout_ack++;
		}
		if (bb_answered_here++ < 32u) {
			IOLog("annibale-bb: svc 0x%x msg 0x%x txn %u of cid %u unanswered by the modem for %u s; answered not supported\n",
			    e->service, e->message, e->txn, e->cid, BB_ANSWER_SECONDS);
		}
		e->answered = true;
		clock_interval_to_deadline(BB_LATE_SECONDS, kSecondScale, &e->due);
	}
	if (annibale_platform_is_waffle()) {
		for (unsigned m = 0; m < 2u; m++) {
			if (bb_nas_port_rebind_inflight[m] && bb_nas_port_rebind_due[m] != 0u &&
			    now >= bb_nas_port_rebind_due[m]) {
				bb_nas_port_rebind_inflight[m] = false;
				bb_nas_port_rebind_due[m] = 0u;
				if (bb_nas_port_bound[m] == 1u) {
					bb_nas_port_bind_failed((uint8_t)m);
				}
			}
		}
	}
}

/*
 * NAS serving system (indication 0x24, TLV 0x01: registration state, CS and PS attach, selected network, radio interfaces), logged
 * when it changes. With modem_nas_usage=2 each registration is followed by NAS Set System Selection Preference: usage preference 2
 * (data centric) until the modem power cycles, as the standalone driver does (P13 开机自动激活). A voice-centric modem without IMS
 * voice leaves 5G about 90 seconds after registering; with CommCenter attached that move ends in the MPSS assert of P13 9.22.4.
 * Activating the subscription loads the voice-centric setting again, hence after every registration.
 *
 * The request leaves on a QRTR port of its own, a NAS client the modem sees apart from CommCenter's shared one, like the standalone
 * driver's: sent on the shared port, the modem stopped answering CommCenter's NAS requests after it (round k24, P13 9.22.5).
 */
#define BB_USAGE_SEND_TRIES     16u
#define BB_USAGE_QMI_RETRIES    6u
static uint32_t bb_usage_arg, bb_serving_changes, bb_usage_requests, bb_wds_selftest_arg;
static struct {
	bool known, usage_sent, pre_usage_sent;
	uint8_t reg, cs, ps, rat;
} bb_serving[2];
static struct {
	bool want, close, bound;                /* bb_lock: a request to send, the port to close (the MPSS stopped), sub bound */
	uint8_t send_tries, qmi_retries;
	uint32_t node, port;                    /* the NAS server */
	uint64_t retry_after;                   /* mach_absolute_time deadline for QMI error retry */
} bb_usage[2];
static struct annibale_qrtr_port *bb_usage_port[2];    /* the worker thread's only */

static bool
bb_usage_arm_sub1(const char *reason)
{
	if (!annibale_platform_is_waffle() || bb_usage_arg != 2u ||
	    bb_waffle_sub1_usage_ok || bb_usage[1].want) {
		return false;
	}
	if (bb_usage[1].port == 0u) {
		uint32_t node = 0u, port = 0u;
		if (annibale_qrtr_mpss_server_find(0x03u, &node, &port) == 0u || port == 0u) {
			return false;
		}
		bb_usage[1].node = node;
		bb_usage[1].port = port;
	}
	bb_serving[1].pre_usage_sent = true;
	bb_usage[1].want = true;
	bb_usage[1].send_tries = 0u;
	bb_usage[1].qmi_retries = 0u;
	bb_usage[1].retry_after = 0u;
	IOLog("annibale-bb: waffle %s — re-arming sub 1 data-centric usage preference (%u:%u)\n",
	    reason, bb_usage[1].node, bb_usage[1].port);
	return true;
}

static void
bb_waffle_nas33_rearm_sub1(void)
{
	if (!annibale_platform_is_waffle() || bb_usage_arg != 2u) {
		return;
	}
	uint64_t now = mach_absolute_time();
	if (bb_usage_sub1_rearm_next != 0u && now < bb_usage_sub1_rearm_next) {
		return;
	}
	bb_waffle_sub1_usage_ok = false;
	if (bb_usage_arm_sub1("NAS 0x33 sub 1")) {
		clock_interval_to_deadline(5u, kSecondScale, &bb_usage_sub1_rearm_next);
	}
}

/* NAS/WDS data attachment remains independent of real IMS service state. */
static void
bb_usage_pre_request_sub1(int slot)
{
	if (!annibale_platform_is_waffle() || slot < 0 || bb_usage_arg != 2u ||
	    bb_serving[1].pre_usage_sent || bb_waffle_sub1_usage_ok || bb_usage[1].want) {
		return;
	}
	bb_serving[1].pre_usage_sent = true;
	bb_usage[1].want = true;
	bb_usage[1].node = bb_qmux.client[slot].node;
	bb_usage[1].port = bb_qmux.client[slot].port;
	bb_usage[1].send_tries = 0u;
	bb_usage[1].qmi_retries = 0u;
	bb_usage[1].retry_after = 0u;
}

static void
bb_waffle_dms_online_reply(const struct bbq_result &r, const uint8_t *sdu, uint32_t n)
{
	uint32_t vlen = 0;
	const uint8_t *res;

	if (!annibale_platform_is_waffle() || !bb_waffle_dms_online_req || r.service != 0x02u ||
	    n < BBQ_SDU_HDR || sdu[0] != BBQ_RESPONSE || bbq_rd16(sdu + 3) != 0x002eu ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n) {
		return;
	}
	res = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02u, &vlen);
	if (res == NULL || vlen != 4u || bbq_rd16(res) != 0u || bbq_rd16(res + 2) != 0u) {
		return;
	}
	bb_waffle_dms_online_req = false;
	bb_waffle_sub1_usage_ok = false;
	bb_serving[1].pre_usage_sent = false;
	bb_usage_arm_sub1("DMS ONLINE");
}

/*
 * Waffle one-shot DMS SetOperatingMode(0=ONLINE) recovery on the worker thread after a host
 * baseband reset/powercycle when bb_dms_mode != 0, so SM8650 MPSS cannot remain stuck in LPM.
 */
#define BB_DMS_RECOVER_MAX_TRIES 8u
static struct {
	bool want, close;
	uint8_t tries;
	uint16_t txn;
	uint64_t retry_after;
} bb_waffle_dms_recover;
static struct annibale_qrtr_port *bb_waffle_dms_recover_port;   /* worker thread only */

static void
bb_waffle_dms_recover_receive(void *, uint32_t, uint32_t, const void *data, size_t length)
{
	const uint8_t *sdu = static_cast<const uint8_t *>(data);
	uint32_t vlen = 0;
	const uint8_t *v;
	uint16_t err;

	if (!annibale_platform_is_waffle() || length < BBQ_SDU_HDR || sdu[0] != BBQ_RESPONSE ||
	    bbq_rd16(sdu + 3) != 0x002eu || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > length) {
		return;
	}
	v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02u, &vlen);
	err = v != NULL && vlen == 4u ? (uint16_t)bbq_rd16(v + 2u) : 0xffffu;
	IOLog("annibale-bb: waffle DMS recovery SetOperatingMode(ONLINE) reply err=0x%x\n", err);
	if (bb_lock == NULL) {
		return;
	}
	IOLockLock(bb_lock);
	if (err == 0u || err == 0x001au) {
		bb_dms_mode = 0;
		bb_waffle_dms_recover.want = false;
		bb_waffle_dms_recover.close = true;
		bb_waffle_dms_recover.tries = 0u;
		bb_waffle_dms_recover.retry_after = 0u;
		bb_waffle_sub1_usage_ok = false;
		bb_serving[1].pre_usage_sent = false;
		bb_usage_arm_sub1("DMS recovery ONLINE");
	} else if (!bb_waffle_dms_recover.close && bb_waffle_dms_recover.tries < BB_DMS_RECOVER_MAX_TRIES) {
		bb_waffle_dms_recover.want = true;
		clock_interval_to_deadline(1u, kSecondScale, &bb_waffle_dms_recover.retry_after);
	} else {
		bb_waffle_dms_recover.want = false;
		bb_waffle_dms_recover.close = true;
	}
	IOLockUnlock(bb_lock);
}

static void
bb_waffle_dms_recover_poll(void)
{
	bool want, close;
	uint32_t node = 0u, to = 0u;
	uint16_t txn = 0u;
	uint8_t try_num = 0u;

	if (!annibale_platform_is_waffle()) {
		return;
	}
	IOLockLock(bb_lock);
	close = bb_waffle_dms_recover.close;
	want = bb_waffle_dms_recover.want;
	if (close) {
		bb_waffle_dms_recover.close = false;
	}
	if (want) {
		if (bb_waffle_dms_recover.retry_after != 0u && mach_absolute_time() < bb_waffle_dms_recover.retry_after) {
			want = false;
		} else if (annibale_qrtr_mpss_server_find(0x02u, &node, &to) == 0u || to == 0u) {
			if (++bb_waffle_dms_recover.tries < BB_DMS_RECOVER_MAX_TRIES) {
				clock_interval_to_deadline(1u, kSecondScale, &bb_waffle_dms_recover.retry_after);
			} else {
				bb_waffle_dms_recover.want = false;
				bb_waffle_dms_recover.retry_after = 0u;
			}
			want = false;
		} else {
			bb_waffle_dms_recover.want = false;
			bb_waffle_dms_recover.retry_after = 0u;
			try_num = ++bb_waffle_dms_recover.tries;
			txn = ++bb_waffle_dms_recover.txn;
			if (txn == 0u) {
				txn = ++bb_waffle_dms_recover.txn;
			}
		}
	}
	IOLockUnlock(bb_lock);
	if (close && bb_waffle_dms_recover_port != NULL) {
		annibale_qrtr.close(bb_waffle_dms_recover_port);
		bb_waffle_dms_recover_port = NULL;
	}
	if (!want) {
		return;
	}
	if (bb_waffle_dms_recover_port == NULL) {
		bb_waffle_dms_recover_port = annibale_qrtr.open(bb_waffle_dms_recover_receive, NULL, NULL);
	}
	uint8_t sdu[BBQ_SDU_HDR + 4u] = {
		BBQ_REQUEST, (uint8_t)(txn & 0xffu), (uint8_t)(txn >> 8),
		0x2eu, 0x00u, 0x04u, 0x00u,
		0x01u, 0x01u, 0x00u, 0x00u,
	};
	int error = bb_waffle_dms_recover_port == NULL ? ENOSPC :
	    annibale_qrtr.send(bb_waffle_dms_recover_port, node, to, sdu, sizeof(sdu));
	IOLog("annibale-bb: waffle DMS recovery SetOperatingMode(ONLINE) sent (try %u, err=%d)\n", try_num, error);
	if (error != 0) {
		IOLockLock(bb_lock);
		if (!bb_waffle_dms_recover.close && error != ENOSPC && bb_waffle_dms_recover.tries < BB_DMS_RECOVER_MAX_TRIES) {
			bb_waffle_dms_recover.want = true;
			clock_interval_to_deadline(1u, kSecondScale, &bb_waffle_dms_recover.retry_after);
		}
		IOLockUnlock(bb_lock);
	}
}

static void
bb_nas_serving(unsigned sub, int slot, const uint8_t *sdu, uint32_t n)
{
	uint32_t vlen = 0;
	const uint8_t *v;

	if (sub >= 2u || slot < 0 || n < BBQ_SDU_HDR || sdu[0] != BBQ_INDICATION || bbq_rd16(sdu + 3) != 0x24u ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n || (v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &vlen)) == NULL || vlen < 5u) {
		return;
	}
	uint8_t rat = vlen > 5u && v[4] != 0 ? v[5] : 0;
	bool changed = !bb_serving[sub].known || v[0] != bb_serving[sub].reg ||
	    v[1] != bb_serving[sub].cs || v[2] != bb_serving[sub].ps || rat != bb_serving[sub].rat;
	if (changed) {
		IOLog("annibale-bb: NAS serving system%s: registration %u, CS %u, PS %u, radio %u\n",
		    sub == 0u ? "" : " (sub 1)", v[0], v[1], v[2], rat);
		bb_serving_changes++;
		bb_serving[sub].known = true;
		bb_serving[sub].reg = v[0];
		bb_serving[sub].cs = v[1];
		bb_serving[sub].ps = v[2];
		bb_serving[sub].rat = rat;
	}
	if (v[0] != 1u) {
		bb_serving[sub].usage_sent = false;
		if (annibale_platform_is_waffle() && sub == 1u && bb_usage_arg == 2u &&
		    !bb_serving[1].pre_usage_sent && !bb_waffle_sub1_usage_ok && !bb_usage[1].want &&
		    (v[0] == 0u || v[0] == 2u)) {
			/* Proactively switch secondary subscription (e.g. VoNR-only CTCC SIM 2)
			 * to data-centric BEFORE initial registration so MPSS does not reject
			 * 5G SA/LTE attach in voice-centric mode while searching. */
			bb_serving[1].pre_usage_sent = true;
			bb_usage[1].want = true;
			bb_usage[1].node = bb_qmux.client[slot].node;
			bb_usage[1].port = bb_qmux.client[slot].port;
			bb_usage[1].send_tries = 0u;
			bb_usage[1].qmi_retries = 0u;
			bb_usage[1].retry_after = 0u;
		}
		return;
	}
	if (bb_usage_arg != 2u || bb_serving[sub].usage_sent) {
		return;
	}
	if (annibale_platform_is_waffle() && sub == 1u && (bb_waffle_sub1_usage_ok || bb_usage[1].want)) {
		bb_serving[1].usage_sent = true;
		return;
	}
	bb_serving[sub].usage_sent = true;
	bb_usage[sub].want = true;
	bb_usage[sub].node = bb_qmux.client[slot].node;
	bb_usage[sub].port = bb_qmux.client[slot].port;
	bb_usage[sub].send_tries = 0u;
	bb_usage[sub].qmi_retries = 0u;
	bb_usage[sub].retry_after = 0u;
}

static void
bb_qrtr_usage_receive(void *context, uint32_t, uint32_t, const void *data, size_t length)
{
	const uint8_t *sdu = static_cast<const uint8_t *>(data);
	unsigned sub = (unsigned)(uintptr_t)context;
	uint32_t vlen = 0;
	const uint8_t *v;
	uint16_t msg;

	if (sub >= 2u || length < BBQ_SDU_HDR || sdu[0] != BBQ_RESPONSE || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > length) {
		return;
	}
	msg = bbq_rd16(sdu + 3);
	v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02, &vlen);
	uint16_t err = v != NULL && vlen == 4u ? bbq_rd16(v + 2) : 0xffffu;
	bool ok = (err == 0u || (annibale_platform_is_waffle() && err == 0x001au));
	if (msg == 0x45u) {
		IOLog("annibale-bb: NAS usage bind subscription %u answer: error %u\n", sub, err);
		if (bb_lock == NULL) {
			return;
		}
		IOLockLock(bb_lock);
		if (ok) {
			bb_usage[sub].bound = true;
			bb_usage[sub].want = true;
			bb_usage[sub].send_tries = 0u;
			bb_usage[sub].qmi_retries = 0u;
			bb_usage[sub].retry_after = 0u;
		} else if (annibale_platform_is_waffle() && !bb_usage[sub].close &&
		    bb_usage[sub].port != 0u && bb_usage[sub].qmi_retries < BB_USAGE_QMI_RETRIES) {
			bb_usage[sub].qmi_retries++;
			bb_usage[sub].send_tries = 0u;
			bb_usage[sub].want = true;
			if (err == 5u) {
				bb_usage[sub].close = true;
				bb_usage[sub].bound = false;
			}
			clock_interval_to_deadline(1u, kSecondScale, &bb_usage[sub].retry_after);
		} else if (annibale_platform_is_waffle()) {
			bb_usage[sub].close = true;
		}
		IOLockUnlock(bb_lock);
		return;
	}
	if (msg == 0x33u) {
		IOLog("annibale-bb: NAS usage preference answer%s: error %u\n", sub == 0u ? "" : " (sub 1)", err);
		if (annibale_platform_is_waffle() && bb_lock != NULL) {
			IOLockLock(bb_lock);
			if (ok) {
				bb_usage[sub].send_tries = 0u;
				bb_usage[sub].qmi_retries = 0u;
				bb_usage[sub].retry_after = 0u;
				bb_usage[sub].close = true;
				if (sub == 1u) {
					bb_waffle_sub1_usage_ok = true;
				}
			} else if (!bb_usage[sub].close && bb_usage[sub].port != 0u &&
			    bb_usage[sub].qmi_retries < BB_USAGE_QMI_RETRIES) {
				bb_usage[sub].qmi_retries++;
				bb_usage[sub].send_tries = 0u;
				bb_usage[sub].want = true;
				if (err == 5u) {
					bb_usage[sub].close = true;
					bb_usage[sub].bound = false;
				}
				clock_interval_to_deadline(1u, kSecondScale, &bb_usage[sub].retry_after);
			} else {
				bb_usage[sub].close = true;
			}
			IOLockUnlock(bb_lock);
		}
	}
}

/* The worker thread, bb_lock not held: the usage request out, on a dedicated port per subscription. */
static void
bb_usage_poll(void)
{
	/* Bind Subscription 0x45: TLV 0x01 = 1 (secondary subscription) */
	static const uint8_t bind_sub1[] = { BBQ_REQUEST, 1, 0, 0x45, 0, 4, 0, 0x01, 1, 0, 1 };
	/* Change Duration 0 (until power cycle), Usage Preference 2 (data centric) */
	static const uint8_t req[] = { BBQ_REQUEST, 2, 0, 0x33, 0, 11, 0, 0x17, 1, 0, 0, 0x21, 4, 0, 2, 0, 0, 0 };
	unsigned max_sub = annibale_platform_is_waffle() ? 2u : 1u;

	for (unsigned sub = 0; sub < max_sub; sub++) {
		bool want, close, bound;
		uint32_t node, to;
		int error;

		IOLockLock(bb_lock);
		want = bb_usage[sub].want;
		close = bb_usage[sub].close;
		if (annibale_platform_is_waffle() && want && !close &&
		    bb_usage[sub].retry_after != 0u && mach_absolute_time() < bb_usage[sub].retry_after) {
			IOLockUnlock(bb_lock);
			continue;
		}
		bound = bb_usage[sub].bound;
		node = bb_usage[sub].node;
		to = bb_usage[sub].port;
		bb_usage[sub].want = bb_usage[sub].close = false;
		bb_usage[sub].retry_after = 0u;
		if (close) {
			bb_usage[sub].bound = false;
			if (!want) {
				bb_usage[sub].send_tries = 0u;
				bb_usage[sub].qmi_retries = 0u;
			}
		}
		IOLockUnlock(bb_lock);
		if (close && bb_usage_port[sub] != NULL) {
			annibale_qrtr.close(bb_usage_port[sub]);
			bb_usage_port[sub] = NULL;
		}
		if (!want) {
			continue;
		}
		if (bb_usage_port[sub] == NULL) {
			bb_usage_port[sub] = annibale_qrtr.open(bb_qrtr_usage_receive, NULL, (void *)(uintptr_t)sub);
			bound = false;
		}
		bool is_bind = (sub == 1u && !bound);
		if (is_bind) {
			error = bb_usage_port[sub] == NULL ? ENOSPC :
			    annibale_qrtr.send(bb_usage_port[sub], node, to, bind_sub1, sizeof(bind_sub1));
			IOLog("annibale-bb: NAS usage bind subscription 1: sent to %u:%u, error %d\n", node, to, error);
		} else {
			error = bb_usage_port[sub] == NULL ? ENOSPC :
			    annibale_qrtr.send(bb_usage_port[sub], node, to, req, sizeof(req));
			IOLog("annibale-bb: NAS usage preference data centric%s until the modem power cycles: sent to %u:%u, error %d\n",
			    sub == 0u ? "" : " (sub 1)", node, to, error);
		}
		if (error == 0) {
			IOLockLock(bb_lock);
			bb_usage[sub].send_tries = 0u;
			if (!is_bind) {
				bb_usage_requests++;
			}
			IOLockUnlock(bb_lock);
		} else if (annibale_platform_is_waffle() && error != ENOSPC) {
			IOLockLock(bb_lock);
			if (!bb_usage[sub].close && bb_usage[sub].port != 0u && bb_usage[sub].send_tries < BB_USAGE_SEND_TRIES) {
				bb_usage[sub].send_tries++;
				bb_usage[sub].want = true;
			} else {
				bb_usage[sub].send_tries = 0u;
				IOLog("annibale-bb: NAS usage %s (sub %u) gave up after send error %d\n",
				    is_bind ? "bind" : "preference", sub, error);
			}
			IOLockUnlock(bb_lock);
		}
	}
}
