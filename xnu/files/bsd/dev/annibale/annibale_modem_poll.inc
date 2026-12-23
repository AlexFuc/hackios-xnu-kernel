#ifndef _ANNIBALE_MODEM_POLL_INC_
#define _ANNIBALE_MODEM_POLL_INC_

/*
 * The kernel's own QMI clients of the modem: the first queries once each service is online, the LOC
 * registration and the bounded LOC probe. With bb=1 CommCenter's clients own UIM, DMS, NAS, WDS and WMS
 * through the baseband bridge: here only LOC is asked, and the operating mode is read (never set) once
 * DMS is online and on each "poll" written to /dev/annibale-modem.
 *
 * Included by bsd/dev/annibale/annibale_modem.c, which polls it every 20 ticks under modem_lock.
 */

#define UIM_EVENT_ATTEMPTS 3u
#define UIM_EVENT_TIMEOUT_SECONDS 5u
#define UIM_EVENT_RETRY_SECONDS 1u
#define UIM_EVENT_DEVICE_NOT_READY 52u
#define UIM_EVENT_MASK 0x11u

static struct {
	uint64_t deadline;
	uint16_t txn, card_txn;
	unsigned attempts_left, refresh_attempts_left;
	bool refresh_slots_sent;
} uim_events = { .attempts_left = UIM_EVENT_ATTEMPTS };

static void
modem_uim_events_reset(void)
{
	uim_events.deadline = 0;
	uim_events.txn = uim_events.card_txn = 0;
	uim_events.attempts_left = UIM_EVENT_ATTEMPTS;
	uim_events.refresh_attempts_left = 0;
	uim_events.refresh_slots_sent = false;
}

static bool
modem_uim_send_retryable(int error)
{
	return error == EAGAIN || error == EBUSY || error == ENOTCONN || error == ENOMEM || error == EIO;
}

static void
modem_uim_events_poll(void)
{
	const struct qmi_svc_slot *uim = &qmi_slots[SLOT_UIM];

	if (!uim->online || uim->qrtr_port == NULL ||
	    (uim_events.attempts_left == 0 && uim_events.txn == 0) ||
	    mach_absolute_time() < uim_events.deadline) {
		return;
	}
	uim_events.txn = 0;
	if (uim_events.attempts_left == 0) {
		return;
	}

	static const uint8_t mask[] = { 0x01, 0x04, 0x00, UIM_EVENT_MASK, 0x00, 0x00, 0x00 };
	uim_events.attempts_left--;
	int error = modem_qmi_send(SLOT_UIM, QMI_UIM_EVENT_REG, mask, sizeof(mask));
	if (error == 0) {
		uim_events.txn = uim->next_txn;
		clock_interval_to_deadline(UIM_EVENT_TIMEOUT_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
	} else if (modem_uim_send_retryable(error)) {
		clock_interval_to_deadline(UIM_EVENT_RETRY_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
	} else {
		uim_events.attempts_left = 0;
	}
}

static void
modem_uim_events_reply(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	uint16_t result, error, mask_len;

	if (!current || flags != 0x02u || uim_events.txn == 0 || uim_events.txn != txn ||
	    mach_absolute_time() >= uim_events.deadline ||
	    !svc_qmi_read_exact_result(tlvs, len, &result, &error)) {
		return;
	}
	const uint8_t *mask = annibale_qmi_find_tlv(tlvs, len, 0x10u, &mask_len);
	if (mask != NULL && mask_len != sizeof(uint32_t)) {
		return;
	}

	uim_events.txn = 0;
	uim_events.deadline = 0;
	if (result != 0 && error == UIM_EVENT_DEVICE_NOT_READY) {
		clock_interval_to_deadline(UIM_EVENT_RETRY_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
	} else {
		const bool recovered = result == 0 && uim_events.attempts_left < UIM_EVENT_ATTEMPTS - 1;
		uim_events.attempts_left = 0;
		if (result == 0 && mask != NULL && (mask[0] & UIM_EVENT_MASK) != UIM_EVENT_MASK) {
			printf("annibale-modem: QMI UIM EVENT_REG notification mask incomplete\n");
			return;
		}
		if (recovered) {
			uim_events.refresh_attempts_left = UIM_EVENT_ATTEMPTS;
			clock_interval_to_deadline(UIM_EVENT_TIMEOUT_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
		}
	}
	printf("annibale-modem: QMI UIM EVENT_REG res=%u err=%u\n", result, error);
}

static int
modem_uim_query_status(void)
{
	static const uint8_t request[] = {0x10, 1, 0, 1};
	bool diagnostic = modem_uim_extended_arg == 1;
	int error = modem_qmi_send(SLOT_UIM, QMI_UIM_GET_CARD_STATUS, diagnostic ? request : NULL,
	    diagnostic ? sizeof(request) : 0);
	bool track_reply = diagnostic || modem_wds_manual_arg == 1 || wds_refresh != WDS_REFRESH_NONE;
	if (error == 0) {
		uim_events.card_txn = qmi_slots[SLOT_UIM].next_txn;
	}
	modem_uim_status_txn = track_reply && error == 0 ? qmi_slots[SLOT_UIM].next_txn : 0;
	return error;
}

static void
modem_uim_events_card_reply(bool current, uint8_t flags, uint16_t txn)
{
	if (current && flags == 0x02u && uim_events.card_txn == txn) {
		uim_events.card_txn = 0;
	}
}

static void
modem_uim_poll_status(void)
{
	struct qmi_svc_slot *uim = &qmi_slots[SLOT_UIM];

	/* Enrollment owns the tracked card-status request until confirmation ends. */
	if (!uim->online || modem_enroll.phase == ENROLL_REREAD) {
		return;
	}
	if (uim_events.refresh_attempts_left == 0) {
		if (uim->queried && nas_trace.refresh_card_after_mapping) {
			nas_trace.refresh_card_after_mapping = false;
			(void)modem_uim_query_status();
			return;
		}
		if (!uim->queried) {
			(void)modem_qmi_send(SLOT_UIM, QMI_UIM_GET_SLOTS_STATUS, NULL, 0);
			uim->queried = modem_uim_query_status() == 0;
		}
		return;
	}
	if (!uim_events.refresh_slots_sent && (uim_events.card_txn != 0 || nas_trace.slots_txn != 0) &&
	    mach_absolute_time() < uim_events.deadline) {
		return;
	}

	uim_events.refresh_attempts_left--;
	int error = 0;
	if (!uim_events.refresh_slots_sent) {
		error = modem_qmi_send(SLOT_UIM, QMI_UIM_GET_SLOTS_STATUS, NULL, 0);
		uim_events.refresh_slots_sent = error == 0;
	}
	if (error == 0) {
		error = modem_uim_query_status();
	}
	if (error == 0) {
		uim->queried = true;
	}
	if (!modem_uim_send_retryable(error)) {
		uim_events.refresh_attempts_left = 0;
	}
}

#define WDS_RESPONSE_SECONDS 45u

static void
modem_wds_clear_ipv4(void)
{
	if (modem_status.ipv4_addr == 0) {
		return;
	}
	modem_status.ipv4_addr = modem_status.ipv4_gw = 0;
	modem_status.ipv4_dns1 = modem_status.ipv4_dns2 = 0;
	modem_status.mtu = 1500;
	if (modem_status.state == MODEM_STATE_DATA_CONNECTED) {
		modem_status.state = modem_status.reg_state == 1 ?
		    MODEM_STATE_REGISTERED : MODEM_STATE_QMI_READY;
	}
}

static void
modem_wds_refresh_uim(void)
{
	if (modem_bb_arg != 0 || modem_no_wds_arg == 1) {
		return;
	}

	/* The WDS endpoint still owns its handles. Reconfirm registration before using them. */
	wds_refresh = WDS_REFRESH_UIM;
	if (modem_wds_manual_arg == 1) {
		unsigned i;

		modem_wds_route_clear();
		modem_wds_clear_ipv4();
		for (i = 0; i < MODEM_WDS_PDP_COUNT; i++) {
			wds_pdp[i].wanted = false;
			wds_pdp[i].queried = false;
			wds_pdp[i].failed = false;
		}
	}
	nas_serving_txn = 0;
	qmi_slots[SLOT_NAS].queried = false;
	if (wds_pending_txn != 0 && wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS) {
		wds_pdp[wds_pending_mux].queried = false;
		wds_pending_txn = 0;
		wds_pending_deadline = 0;
	}
}

static void
modem_uim_change_endpoint(bool was_online)
{
	modem_status.sim_state = 0;
	if (was_online || wds_refresh != WDS_REFRESH_NONE) {
		modem_wds_refresh_uim();
	}
}

static void
modem_uim_apply_status(enum modem_uim_rx_result result)
{
	if (result == UIM_RX_READY_REPLY && wds_refresh == WDS_REFRESH_UIM &&
	    (modem_wds_manual_arg != 1 || modem_pin_wds_ready())) {
		wds_refresh = WDS_REFRESH_NAS;
		nas_serving_txn = 0;
		qmi_slots[SLOT_NAS].queried = false;
	} else if (result == UIM_RX_NOT_READY && wds_refresh != WDS_REFRESH_UIM) {
		modem_wds_refresh_uim();
		if (wds_refresh == WDS_REFRESH_UIM) {
			qmi_slots[SLOT_UIM].queried = false;
		}
	} else if (result == UIM_RX_REQUERY && wds_refresh == WDS_REFRESH_NAS) {
		modem_wds_refresh_uim();
	}
	if (result == UIM_RX_REQUERY && modem_bb_arg == 0 && modem_uim_query_status() != 0) {
		qmi_slots[SLOT_UIM].queried = false;
	}
}

static void
modem_wds_log_start_failure(uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	int call_end = -1, verbose_type = -1, verbose_reason = 0;
	bool have_result = false;
	while (len >= 3u) {
		uint8_t tag = tlvs[0];
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		const uint8_t *value = tlvs + 3;
		if (size > len - 3u) {
			break;
		}
		if (tag == 2u) {
			if (have_result || size != 4u || value[0] != 1u || value[1] != 0u) {
				break;
			}
			have_result = true;
		} else if (tag == 0x10u) {
			call_end = call_end == -1 && size == 2u ? value[0] | ((uint16_t)value[1] << 8) : -2;
		} else if (tag == 0x11u) {
			if (verbose_type == -1 && size == 4u) {
				verbose_type = value[0] | ((uint16_t)value[1] << 8);
				verbose_reason = (int16_t)(value[2] | ((uint16_t)value[3] << 8));
			} else {
				verbose_type = -2;
			}
		}
		tlvs += 3u + size;
		len -= 3u + size;
	}
	if (len != 0 || !have_result) {
		call_end = verbose_type = -2;
	}
	char basic[10], verbose[16];
	if (call_end >= 0) {
		snprintf(basic, sizeof(basic), "%d", call_end);
	}
	if (verbose_type >= 0) {
		snprintf(verbose, sizeof(verbose), "%d/%d", verbose_type, verbose_reason);
	}
	const struct qmi_svc_slot *wds = &qmi_slots[SLOT_WDS];
	printf("annibale-modem: WDS Start reason node=%u port=%u txn=%u call_end=%s verbose=%s\n",
	    wds->node, wds->port, txn, call_end >= 0 ? basic : call_end == -1 ? "absent" : "malformed",
	    verbose_type >= 0 ? verbose : verbose_type == -1 ? "absent" : "malformed");
}

static uint16_t
modem_wds_receive(uint8_t flags, uint16_t txn, uint16_t message, const uint8_t *tlvs, uint16_t size)
{
	uint16_t result, error;
	uint32_t handle = 0;

	if (modem_bb_arg != 0 || flags != 0x02u || wds_pending_txn == 0 || txn != wds_pending_txn ||
	    message != wds_pending_message || !svc_qmi_read_exact_result(tlvs, size, &result, &error)) {
		return 0;
	}
	if (result == 0 && message == QMI_WDS_START_NET_IF) {
		uint16_t len = 0;
		const uint8_t *value = annibale_qmi_find_tlv(tlvs, size, 0x01, &len);

		if (value == NULL || len != sizeof(handle)) {
			return 0;
		}
		memcpy(&handle, value, sizeof(handle));
		if (handle == 0) {
			return 0;
		}
	}
	wds_last_rx_mux = wds_pending_mux;
	wds_pending_txn = 0;
	wds_pending_deadline = 0;
	if (modem_wds_manual_arg == 1 && message == QMI_WDS_STOP_NET_IF) {
		printf("annibale-modem: WDS Stop reply node=%u port=%u txn=%u result=%u error=%u\n",
		    qmi_slots[SLOT_WDS].node, qmi_slots[SLOT_WDS].port, txn, result, error);
	} else if (result != 0) {
		printf("annibale-modem: WDS response error msg=%#x txn=%u error=%u\n", message, txn, error);
		if (message == QMI_WDS_START_NET_IF) {
			modem_wds_log_start_failure(txn, tlvs, size);
		}
	}
	if (result != 0) {
		if (message == QMI_WDS_START_NET_IF) {
			wds_pdp[wds_last_rx_mux].failed = true;
			if (modem_wds_route_clear() || modem_wds_manual_arg == 1) {
				/* A rejected manual Start needs a new explicit request. */
				wds_pdp[wds_last_rx_mux].wanted = false;
			}
		}
		if (message == QMI_WDS_BIND_MUX_DATA_PORT) {
			wds_pdp[wds_last_rx_mux].failed = true;
		}
		return 0;
	}
	if (message == QMI_WDS_STOP_NET_IF) {
		wds_pdp[wds_last_rx_mux].pkt_handle = 0;
		wds_pdp[wds_last_rx_mux].bound = false;
		wds_pdp[wds_last_rx_mux].queried = false;
		return message;
	}
	if (message == QMI_WDS_BIND_MUX_DATA_PORT) {
		wds_pdp[wds_last_rx_mux].bound = true;
		wds_pdp[wds_last_rx_mux].queried = false;
		return 0;
	}
	if (message == QMI_WDS_GET_RUNTIME_SETTINGS) {
		return wds_pdp[wds_last_rx_mux].wanted ? message : 0;
	}
	wds_pdp[wds_last_rx_mux].pkt_handle = handle;
	wds_pdp[wds_last_rx_mux].queried = false;
	wds_pdp[wds_last_rx_mux].failed = false;
	return 0;
}

static void
modem_wds_poll(void)
{
	static const uint8_t start_tlvs[] = { 0x19, 0x01, 0x00, 0x04 };
	static const uint8_t rt_mask_tlv[] = { 0x10, 0x04, 0x00, 0x10, 0x23, 0x00, 0x00 };
	struct qmi_svc_slot *slot = &qmi_slots[SLOT_WDS];
	unsigned idx;

	/* The standalone WDS client stays silent in the boot-selected diagnostic. */
	if (modem_no_wds_arg == 1) {
		return;
	}
	if (wds_pending_txn != 0 && wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS &&
	    !wds_pdp[wds_pending_mux].wanted) {
		wds_pdp[wds_pending_mux].queried = false;
		wds_pending_txn = 0;
	}
	if (wds_pending_txn != 0) {
		if (wds_pending_deadline != 0 && mach_absolute_time() >= wds_pending_deadline) {
			printf("annibale-modem: WDS response timeout msg=%#x txn=%u node=%u port=%u\n",
			    wds_pending_message, wds_pending_txn, slot->node, slot->port);
			wds_pending_deadline = 0;
			if (wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS) {
				wds_pdp[wds_pending_mux].queried = true;
				wds_pending_txn = 0;
			}
		}
		return;
	}
	if (!slot->online) {
		return;
	}
	for (idx = 0; idx < MODEM_WDS_PDP_COUNT; idx++) {
		struct modem_wds_pdp *pdp = &wds_pdp[idx];
		uint16_t message = 0;
		const uint8_t *tlvs = NULL;
		uint16_t tlv_len = 0;
		uint8_t buf[16];
		int error;

		if (!pdp->wanted) {
			if (pdp->pkt_handle == 0 || pdp->queried) {
				continue;
			}
			buf[0] = 0x01; buf[1] = 0x04; buf[2] = 0x00;
			memcpy(buf + 3, &pdp->pkt_handle, sizeof(pdp->pkt_handle));
			message = QMI_WDS_STOP_NET_IF;
			tlvs = buf;
			tlv_len = 7;
		} else if (wds_refresh != WDS_REFRESH_NONE || modem_status.reg_state != 1 || pdp->queried) {
			continue;
		} else if (pdp->pkt_handle == 0) {
			if (pdp->profile == 0) {
				tlvs = start_tlvs;
				tlv_len = sizeof(start_tlvs);
			} else {
				buf[0] = 0x31; buf[1] = 0x01; buf[2] = 0x00; buf[3] = pdp->profile;
				memcpy(buf + 4, start_tlvs, sizeof(start_tlvs));
				tlvs = buf;
				tlv_len = (uint16_t)(4 + sizeof(start_tlvs));
			}
			message = QMI_WDS_START_NET_IF;
		} else if (idx > 0 && !pdp->bound) {
			/* BindMuxDataPort: embedded endpoint (type 4, iface 1) to this mux. */
			static const uint8_t ep_tlv[] = { 0x10, 0x08, 0x00,
			    0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 };

			memcpy(buf, ep_tlv, sizeof(ep_tlv));
			buf[sizeof(ep_tlv)] = 0x11;
			buf[sizeof(ep_tlv) + 1] = 0x01;
			buf[sizeof(ep_tlv) + 2] = 0x00;
			buf[sizeof(ep_tlv) + 3] = (uint8_t)(idx + 1);
			tlvs = buf;
			tlv_len = (uint16_t)(sizeof(ep_tlv) + 4);
			message = QMI_WDS_BIND_MUX_DATA_PORT;
		} else {
			if (idx == 0) {
				tlvs = rt_mask_tlv;
				tlv_len = sizeof(rt_mask_tlv);
			} else {
				buf[0] = 0x01; buf[1] = 0x04; buf[2] = 0x00;
				memcpy(buf + 3, &pdp->pkt_handle, sizeof(pdp->pkt_handle));
				memcpy(buf + 7, rt_mask_tlv, sizeof(rt_mask_tlv));
				tlvs = buf;
				tlv_len = (uint16_t)(7 + sizeof(rt_mask_tlv));
			}
			message = QMI_WDS_GET_RUNTIME_SETTINGS;
		}
		error = modem_qmi_send(SLOT_WDS, message, tlvs, tlv_len);
		if (error == 0) {
			pdp->queried = true;
			wds_pending_mux = (uint8_t)idx;
			wds_pending_message = message;
			wds_pending_txn = slot->next_txn;
			clock_interval_to_deadline(WDS_RESPONSE_SECONDS, NSEC_PER_SEC, &wds_pending_deadline);
		}
		break;
	}
}

/*
 * OnePlus 12 (waffle / SM8650) GNSS engine initialization once QMI_LOC REG_EVENTS succeeds:
 *   - QMI_LOC_SET_ENGINE_LOCK (0x003a): TLV 0x01 = 1 (eQMI_LOC_LOCK_NONE_V02)
 *   - QMI_LOC_SET_OPERATION_MODE (0x004a): TLV 0x01 = 4 (eQMI_LOC_OPER_MODE_STANDALONE_V02)
 *   - QMI_LOC_INJECT_UTC_TIME (0x0038): TLV 0x01 = UTC ms (uint64), TLV 0x02 = timeUnc 2000 ms (uint32)
 * Strictly integer arithmetic (FP_ARITH=0); never logs coordinates.
 */
#if defined(KERNEL) || defined(ANNIBALE_MODEM_WAFFLE_TEST)
static int
modem_waffle_loc_inject_utc(bool *sent_out)
{
	clock_sec_t sec = 0;
	clock_usec_t usec = 0;

	clock_get_calendar_microtime(&sec, &usec);
	if ((uint64_t)sec <= 1700000000ULL) {
		return -1;
	}
	uint64_t utc_ms = (uint64_t)sec * 1000ULL + (uint64_t)(usec / 1000u);
	uint32_t unc_ms = 2000u;
	uint8_t utc_tlvs[18];
	utc_tlvs[0] = 0x01u; utc_tlvs[1] = 0x08u; utc_tlvs[2] = 0x00u;
	memcpy(utc_tlvs + 3, &utc_ms, 8u);
	utc_tlvs[11] = 0x02u; utc_tlvs[12] = 0x04u; utc_tlvs[13] = 0x00u;
	memcpy(utc_tlvs + 14, &unc_ms, 4u);
	int err = modem_qmi_send(SLOT_LOC, QMI_LOC_INJECT_UTC_TIME, utc_tlvs, sizeof(utc_tlvs));
	if (err == 0 && sent_out != NULL) {
		*sent_out = true;
	}
	return err;
}

static void
modem_waffle_loc_init(void)
{
	static bool loc_waffle_utc_sent;

	if (!modem_is_waffle() || !qmi_slots[SLOT_LOC].online || !loc_reg_ok) {
		return;
	}
	if (!loc_waffle_inited) {
		static const uint8_t lock_none_tlv[] = { 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 };
		static const uint8_t mode_standalone_tlv[] = { 0x01, 0x04, 0x00, 0x04, 0x00, 0x00, 0x00 };
		loc_waffle_utc_sent = false;
		int e_lock = modem_qmi_send(SLOT_LOC, QMI_LOC_SET_ENGINE_LOCK, lock_none_tlv, sizeof(lock_none_tlv));
#ifdef PDS_LOC_SESSION_ID
		int e_mode = (pds_mode_confirmed || pds_mode_txn != 0) ? 0 :
		    modem_qmi_send(SLOT_LOC, QMI_LOC_SET_OPERATION_MODE, mode_standalone_tlv, sizeof(mode_standalone_tlv));
#else
		int e_mode = modem_qmi_send(SLOT_LOC, QMI_LOC_SET_OPERATION_MODE, mode_standalone_tlv, sizeof(mode_standalone_tlv));
#endif
		int e_utc = modem_waffle_loc_inject_utc(&loc_waffle_utc_sent);
		loc_waffle_inited = true;
		printf("annibale-modem: QMI LOC waffle init sent (lock_none=%d standalone=%d utc=%d)\n", e_lock, e_mode, e_utc);
		return;
	}
	if (!loc_waffle_utc_sent) {
		int e_utc = modem_waffle_loc_inject_utc(&loc_waffle_utc_sent);
		if (e_utc == 0) {
			printf("annibale-modem: QMI LOC waffle deferred UTC injected\n");
		}
	}
}
#endif

static void
modem_qmi_poll_services(void)
{
	if (modem_bb_arg != 0) {
		if (qmi_slots[SLOT_DMS].online && !qmi_slots[SLOT_DMS].queried &&
		    modem_qmi_send(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0) == 0) {
			qmi_slots[SLOT_DMS].queried = true;
		}
		goto loc;       /* the bridge's clients own these services */
	}
	modem_uim_events_poll();
	modem_uim_poll_status();
	if (qmi_slots[SLOT_DMS].online && !qmi_slots[SLOT_DMS].queried &&
	    modem_tick >= dms_retry_at_tick &&
	    modem_qmi_send(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0) == 0) {
		qmi_slots[SLOT_DMS].queried = true;
	}
	if (qmi_slots[SLOT_NAS].online && !qmi_slots[SLOT_NAS].queried &&
	    modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0) == 0) {
		qmi_slots[SLOT_NAS].queried = true;
		modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SIG_INFO, NULL, 0);
	}
	modem_nas_usage_poll();
	modem_wds_poll();
	modem_wms_poll_events();
loc:
	if (qmi_slots[SLOT_LOC].online && !qmi_slots[SLOT_LOC].queried) {
		static const uint8_t loc_fields_tlvs[] = { 0x01, 0x02, 0x00, 0x21, 0x00 };
		static const uint8_t loc_rev_tlvs[] = { 0x01, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00 };
		(void)modem_qmi_send(SLOT_LOC, QMI_LOC_GET_SUPPORTED_MSGS, NULL, 0);
		(void)modem_qmi_send(SLOT_LOC, QMI_LOC_GET_SUPPORTED_FIELDS, loc_fields_tlvs, sizeof(loc_fields_tlvs));
		if (modem_qmi_send(SLOT_LOC, QMI_LOC_INFORM_CLIENT_REV, loc_rev_tlvs, sizeof(loc_rev_tlvs)) == 0) {
			qmi_slots[SLOT_LOC].queried = true;
			printf("annibale-modem: QMI LOC querying msgs/fields(0x21) + INFORM_CLIENT_REV=2\n");
		}
	}
#if defined(KERNEL) || defined(ANNIBALE_MODEM_WAFFLE_TEST)
	modem_waffle_loc_init();
#endif
	if (modem_loc_probe_arg == 1 && qmi_slots[SLOT_LOC].online && loc_reg_ok && !loc_probe_started) {
		const uint8_t *start_tlvs = modem_is_waffle() ? loc_start_tlvs_high : loc_start_tlvs;
		uint16_t start_len = (uint16_t)(modem_is_waffle() ? sizeof(loc_start_tlvs_high) : sizeof(loc_start_tlvs));
		if (modem_qmi_send(SLOT_LOC, QMI_LOC_START, start_tlvs, start_len) == 0) {
			loc_probe_started = true;
			loc_stop_tick = modem_tick + 600u;
			printf("annibale-modem: QMI LOC probe START (15s bounded)\n");
		}
	}
	if (modem_is_waffle() && qmi_slots[SLOT_LOC].online && loc_reg_ok) {
		bool probe_active = (loc_probe_started && !loc_probe_stopped);
#ifdef PDS_LOC_SESSION_ID
		bool pds_owns_loc = annibale_pds_owns_loc();
#else
		bool pds_owns_loc = false;
#endif
		bool wanted = (loc_demand_until_tick != 0u && modem_tick < loc_demand_until_tick);
		if (wanted && !loc_demand_started && !probe_active && !pds_owns_loc) {
			if (modem_qmi_send(SLOT_LOC, QMI_LOC_START, loc_start_tlvs_high, sizeof(loc_start_tlvs_high)) == 0) {
				loc_demand_started = true;
				printf("annibale-modem: QMI LOC on-demand START (waffle high-accuracy)\n");
			}
		} else if (!wanted && loc_demand_started && !probe_active) {
			if (pds_owns_loc) {
				loc_demand_started = false;
			} else if (modem_qmi_send(SLOT_LOC, QMI_LOC_STOP, loc_stop_tlvs, sizeof(loc_stop_tlvs)) == 0) {
				loc_demand_started = false;
				printf("annibale-modem: QMI LOC on-demand auto-STOP (waffle)\n");
			}
		}
	}
}

/* Explicit start/stop control for pdp_ip0 only (sysctl and the diagnostic test route). */
static int
modem_wds_request(bool wanted)
{
	if (wanted && (modem_no_wds_arg == 1 || modem_bb_arg != 0)) {
		return ENOTSUP;
	}
	if (modem_wds_manual_arg == 1 && wanted) {
		/* An early request must be retried after confirming UIM and NAS. */
		if (wds_refresh != WDS_REFRESH_NONE || modem_status.sim_state != 2 || !modem_pin_wds_ready() ||
		    modem_status.reg_state != 1 || !qmi_slots[SLOT_WDS].online || !qmi_slots[SLOT_UIM].online ||
		    !qmi_slots[SLOT_NAS].online || qmi_slots[SLOT_NAS].node != QRTR_NODE_MPSS) {
			return EAGAIN;
		}
		if (!wds_pdp[0].wanted && (wds_pdp[0].pkt_handle != 0 || wds_pending_txn != 0)) {
			return EBUSY;
		}
	}
	if (!wanted) {
		modem_wds_route_clear();
	}
	wds_pdp[0].wanted = wanted;
	wds_pdp[0].queried = false;
	wds_pdp[0].failed = false;
	modem_qmi_poll_services();
	return 0;
}

#endif /* _ANNIBALE_MODEM_POLL_INC_ */
