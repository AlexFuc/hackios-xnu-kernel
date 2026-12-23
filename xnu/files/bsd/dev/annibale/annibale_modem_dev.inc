/* Character device operations serialized by modem_lock. */
static int
modem_dev_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
modem_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
modem_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct annibale_modem_status snap;
	char line[256];
	int len;

	if (uio_offset(uio) > 0) {
		return 0;
	}
	lck_mtx_lock(&modem_lock);
	snap = modem_status;
	lck_mtx_unlock(&modem_lock);

	if (uio_resid(uio) == (user_ssize_t)sizeof(snap)) {
		return uiomove((caddr_t)&snap, sizeof(snap), uio);
	}
	len = snprintf(line, sizeof(line),
	    "state=%u sim=%u reg=%u bars=%u rsrp=%d rat=%s operator=%s mcc=%u mnc=%u mtu=%u call=%u sms_tx=%u sms_rx=%u\n",
	    snap.state, snap.sim_state, snap.reg_state, snap.signal_bars, snap.rsrp_dbm,
	    snap.rat[0] ? snap.rat : "None", snap.operator_name[0] ? snap.operator_name : "None",
	    snap.mcc, snap.mnc, snap.mtu, snap.call_state, snap.sms_sent, snap.sms_received);
	return len > 0 ? uiomove(line, (int)min((user_ssize_t)len, uio_resid(uio)), uio) : 0;
}

static int
modem_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char cmd[128] = { 0 };
	int copy_len = (int)min((user_ssize_t)(sizeof(cmd) - 1), uio_resid(uio));
	int err;

	if (copy_len <= 0) {
		return 0;
	}
	err = suser(kauth_cred_get(), NULL);
	if (err != 0) {
		return err;
	}
	err = uiomove(cmd, copy_len, uio);
	if (err != 0) {
		return err;
	}
	lck_mtx_lock(&modem_lock);
	if (strncmp(cmd, "poll", 4) == 0) {
		for (unsigned i = 0; i < SLOT_COUNT; i++) {
			qmi_slots[i].queried = false;
		}
		for (unsigned i = 0; i < MODEM_WDS_PDP_COUNT; i++) {
			wds_pdp[i].queried = wds_pdp[i].failed = false;
		}
		modem_qmi_poll_services();
	} else if (strncmp(cmd, "data_up", 7) == 0) {
		err = modem_wds_request(true);
	} else if (strncmp(cmd, "data_down", 9) == 0) {
		err = modem_wds_request(false);
	} else if (strncmp(cmd, "hangup", 6) == 0) {
		err = modem_voice_text_action(QMI_VOICE_END_CALL);
	} else if (strncmp(cmd, "answer", 6) == 0) {
		err = modem_voice_text_action(QMI_VOICE_ANSWER_CALL);
	} else if (strncmp(cmd, "gps_start", 9) == 0) {
#if defined(KERNEL) || defined(ANNIBALE_MODEM_WAFFLE_TEST)
		modem_waffle_loc_init();
#endif
		const uint8_t *start_tlvs = modem_is_waffle() ? loc_start_tlvs_high : loc_start_tlvs;
		uint16_t start_len = (uint16_t)(modem_is_waffle() ? sizeof(loc_start_tlvs_high) : sizeof(loc_start_tlvs));
		modem_qmi_send(SLOT_LOC, QMI_LOC_START, start_tlvs, start_len);
	} else if (strncmp(cmd, "gps_stop", 8) == 0) {
		modem_qmi_send(SLOT_LOC, QMI_LOC_STOP, loc_stop_tlvs, sizeof(loc_stop_tlvs));
	}
	modem_sync_sysctls();
	lck_mtx_unlock(&modem_lock);
	return err;
}

static int
modem_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, int fflag, __unused struct proc *p)
{
	int err = 0;

	if (cmd == ANNIBALE_MODEM_IOC_OBSERVATION) {
		err = suser(kauth_cred_get(), NULL);
		if (err != 0 || !(fflag & FREAD)) {
			return err != 0 ? err : EBADF;
		}
		if (!modem_nas_trace_enabled()) {
			return ENOTSUP;
		}
		lck_mtx_lock(&modem_lock);
		modem_observation_read((struct annibale_modem_observation *)data);
		lck_mtx_unlock(&modem_lock);
		return 0;
	}

	/* The node also serves status readers. Authorize control using the current thread's credential. */
	switch (cmd) {
	case ANNIBALE_MODEM_IOC_GET_STATUS:
	case ANNIBALE_MODEM_IOC_GET_LOCATION:
		break;
	case ANNIBALE_MODEM_IOC_PIN_STATUS:
	case ANNIBALE_MODEM_IOC_VERIFY_PIN:
	case ANNIBALE_MODEM_IOC_POLL:
	case ANNIBALE_MODEM_IOC_DATA_CALL:
	case ANNIBALE_MODEM_IOC_ROUTE_TEST_START:
	case ANNIBALE_MODEM_IOC_VOICE_CMD:
	case ANNIBALE_MODEM_IOC_SMS_SEND:
		err = suser(kauth_cred_get(), NULL);
		if (err != 0 || (cmd == ANNIBALE_MODEM_IOC_VERIFY_PIN &&
		    (fflag & (FREAD | FWRITE)) != (FREAD | FWRITE))) {
			if (cmd == ANNIBALE_MODEM_IOC_VERIFY_PIN) {
				(void)memset_s(data, sizeof(struct annibale_modem_verify_pin), 0, sizeof(struct annibale_modem_verify_pin));
			}
			return err != 0 ? err : EBADF;
		}
		break;
	default:
		return ENOTTY;
	}
	lck_mtx_lock(&modem_lock);
	switch (cmd) {
	case ANNIBALE_MODEM_IOC_PIN_STATUS:
		err = modem_pin_read_status((struct annibale_modem_pin_status *)data,
		    nas_trace.have_mapping, nas_trace.card_txn != 0);
		break;
	case ANNIBALE_MODEM_IOC_VERIFY_PIN:
		err = modem_pin_verify((struct annibale_modem_verify_pin *)data);
		(void)memset_s(data, sizeof(struct annibale_modem_verify_pin), 0, sizeof(struct annibale_modem_verify_pin));
		break;
	case ANNIBALE_MODEM_IOC_GET_STATUS:
		*(struct annibale_modem_status *)data = modem_status;
		break;
	case ANNIBALE_MODEM_IOC_GET_LOCATION: {
		struct annibale_modem_location *out = (struct annibale_modem_location *)data;
		bzero(out, sizeof(*out));
		out->magic = ANNIBALE_MODEM_MAGIC;
		out->valid = modem_loc_fix.valid;
		out->seq = modem_loc_fix.seq;
		out->status = modem_loc_fix.status;
		out->sv_used = modem_loc_fix.sv_used;
		out->fix_count = modem_loc_fix.fix_count;
		out->loc_online = qmi_slots[SLOT_LOC].online ? 1u : 0u;
		out->loc_reg_ok = loc_reg_ok ? 1u : 0u;
#ifdef PDS_LOC_SESSION_ID
		out->session_active = (pds_started || loc_demand_started || (loc_probe_started && !loc_probe_stopped)) ? 1u : 0u;
#else
		out->session_active = (loc_demand_started || (loc_probe_started && !loc_probe_stopped)) ? 1u : 0u;
#endif
		out->tech_mask = modem_loc_fix.tech_mask;
		out->lat_bits = modem_loc_fix.lat_bits;
		out->lon_bits = modem_loc_fix.lon_bits;
		out->alt_bits = modem_loc_fix.alt_bits;
		out->h_acc_bits = modem_loc_fix.h_acc_bits;
		out->v_acc_bits = modem_loc_fix.v_acc_bits;
		out->speed_bits = modem_loc_fix.speed_bits;
		out->heading_bits = modem_loc_fix.heading_bits;
		out->timestamp_utc_ms = modem_loc_fix.timestamp_utc_ms;
		if (modem_is_waffle()) {
			bool probe_active = (loc_probe_started && !loc_probe_stopped);
#ifdef PDS_LOC_SESSION_ID
			bool pds_owns_loc = annibale_pds_owns_loc();
#else
			bool pds_owns_loc = false;
#endif
			loc_demand_until_tick = modem_tick + 1200u;
#if defined(KERNEL) || defined(ANNIBALE_MODEM_WAFFLE_TEST)
			modem_waffle_loc_init();
#endif
			if (qmi_slots[SLOT_LOC].online && loc_reg_ok && !loc_demand_started && !probe_active && !pds_owns_loc) {
				if (modem_qmi_send(SLOT_LOC, QMI_LOC_START, loc_start_tlvs_high, sizeof(loc_start_tlvs_high)) == 0) {
					loc_demand_started = true;
					out->session_active = 1u;
					printf("annibale-modem: QMI LOC on-demand START (waffle high-accuracy)\n");
				}
			}
		}
		break;
	}
	case ANNIBALE_MODEM_IOC_POLL:
		for (unsigned i = 0; i < SLOT_COUNT; i++) {
			qmi_slots[i].queried = false;
		}
		for (unsigned i = 0; i < MODEM_WDS_PDP_COUNT; i++) {
			wds_pdp[i].queried = wds_pdp[i].failed = false;
		}
		modem_qmi_poll_services();
		break;
	case ANNIBALE_MODEM_IOC_DATA_CALL:
		err = modem_wds_request(*(uint32_t *)data != 0);
		break;
	case ANNIBALE_MODEM_IOC_ROUTE_TEST_START:
		err = modem_wds_route_start(*(uint32_t *)data);
		break;
	case ANNIBALE_MODEM_IOC_VOICE_CMD:
		err = modem_voice_action((const struct annibale_modem_voice_cmd *)data);
		break;
	case ANNIBALE_MODEM_IOC_SMS_SEND:
		err = modem_sms_send((const struct annibale_modem_sms_cmd *)data);
		break;
	default:
		err = ENOTTY;
		break;
	}
	modem_sync_sysctls();
	lck_mtx_unlock(&modem_lock);
	return err;
}

static const struct cdevsw modem_cdevsw = {
	.d_open = modem_dev_open,
	.d_close = modem_dev_close,
	.d_read = modem_dev_read,
	.d_write = modem_dev_write,
	.d_ioctl = modem_dev_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};
