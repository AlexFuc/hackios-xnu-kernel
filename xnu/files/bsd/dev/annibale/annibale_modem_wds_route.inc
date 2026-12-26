/*
 * QRTR events and control ioctls update the request under modem_lock.
 * The modem worker owns the installed address. Ifnet calls may invoke callbacks.
 */
struct in_ifaddr;
extern int annibale_ipa_add_test_route(uint32_t, uint32_t, struct in_ifaddr **);
extern void annibale_ipa_remove_test_route(struct in_ifaddr *);

static struct {
	uint64_t generation;
	uint32_t destination, source;
} wds_route_request;

static struct in_ifaddr *wds_test_address;
static uint64_t wds_test_generation;

static bool
modem_wds_route_clear(void)
{
	if (wds_route_request.destination == 0) {
		return false;
	}
	wds_route_request.destination = wds_route_request.source = 0;
	wds_route_request.generation++;
	return true;
}

static void
modem_wds_route_set_source(uint32_t source)
{
	if (wds_route_request.destination != 0 && wds_route_request.source != source) {
		wds_route_request.source = source;
		wds_route_request.generation++;
	}
}

static void
modem_wds_route_remove(void)
{
	if (wds_test_address != NULL) {
		annibale_ipa_remove_test_route(wds_test_address);
		wds_test_address = NULL;
		printf("annibale-modem: WDS test route released generation=%llu\n",
		    (unsigned long long)wds_test_generation);
	}
}

static void
modem_wds_route_reconcile(void)
{
	lck_mtx_lock(&modem_lock);
	const typeof(wds_route_request) request = wds_route_request;
	const uint32_t handle = wds_pdp[0].pkt_handle;
	const uint32_t port = qmi_slots[SLOT_WDS].port;
	lck_mtx_unlock(&modem_lock);

	if (request.generation == wds_test_generation) {
		return;
	}
	modem_wds_route_remove();
	wds_test_generation = request.generation;
	if (request.source == 0 || handle == 0) {
		return;
	}

	int error = annibale_ipa_add_test_route(request.source, request.destination, &wds_test_address);
	lck_mtx_lock(&modem_lock);
	bool current = request.generation == wds_route_request.generation && handle == wds_pdp[0].pkt_handle &&
	    qmi_slots[SLOT_WDS].online && qmi_slots[SLOT_WDS].node == QRTR_NODE_MPSS &&
	    qmi_slots[SLOT_WDS].port == port;
	if (current) {
		printf("annibale-modem: WDS test route generation=%llu error=%d\n",
		    (unsigned long long)request.generation, error);
	}
	lck_mtx_unlock(&modem_lock);
	if (!current) {
		modem_wds_route_remove();
	}
}

static int modem_wds_request(bool);
static uint16_t modem_wds_receive(uint8_t flags, uint16_t txn, uint16_t message, const uint8_t *tlvs, uint16_t size);

/* Runs with modem_lock held. Returns true when it released the lock for an IPA configure call. */
static bool
modem_wds_rx_dispatch(uint8_t qmi_flags, uint16_t txn_id, uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
	/* Zero means no optional MTU in this update, not a new default. */
	uint32_t ip = 0, gw = 0, mask = 0, d1 = 0, d2 = 0, mtu = 0;
	bool stopped, configured;
	uint16_t reply;

	modem_wds_diag_receive(qmi_flags, txn_id, msg_id, tlvs, tlv_len);
	reply = modem_wds_receive(qmi_flags, txn_id, msg_id, tlvs, tlv_len);
	if (reply == 0) {
		return false;
	}
	stopped = reply == QMI_WDS_STOP_NET_IF;
	configured = !stopped && annibale_qmi_wds_parse_runtime(tlvs, tlv_len, &ip, &gw, &mask, &d1, &d2, &mtu);
	if (wds_last_rx_mux != 0) {
		const uint8_t mux_id = (uint8_t)(wds_last_rx_mux + 1);

		if (!stopped && !configured) {
			return false;
		}
		lck_mtx_unlock(&modem_lock);
		if (stopped) {
			annibale_ipa_configure_pdp(mux_id, 0, 0, 0, 0, 0, 1500);
			annibale_ipa_set_pdp_family_up(mux_id, 4, false, 0);
			annibale_ipa_set_pdp_family_up(mux_id, 6, false, 0);
		} else {
			annibale_ipa_configure_pdp(mux_id, ip, gw, mask, d1, d2, mtu);
		}
		return true;
	}
	if (stopped) {
		modem_wds_route_clear();
	} else if (configured) {
		modem_wds_route_set_source(ip);
	}
	if (!stopped && !configured) {
		return false;
	}
	bool continuing_v4 = modem_status.ipv4_addr != 0;
	modem_status.ipv4_addr = ip;
	modem_status.ipv4_gw = gw;
	modem_status.ipv4_dns1 = d1;
	modem_status.ipv4_dns2 = d2;
	/* Last configured IPv4 value, not the applied dual-stack ifnet MTU. */
	if (!stopped && mtu >= IF_MINMTU && mtu <= 1500u) {
		modem_status.mtu = mtu;
	} else if (stopped || !continuing_v4) {
		/* The prior address can be withdrawn without an explicit Stop. */
		modem_status.mtu = 1500;
	}
	modem_status.state = !stopped ? MODEM_STATE_DATA_CONNECTED :
	    modem_status.reg_state == 1 ? MODEM_STATE_REGISTERED : MODEM_STATE_QMI_READY;
	modem_sync_sysctls();
	lck_mtx_unlock(&modem_lock);
	annibale_ipa_configure_v4(ip, gw, mask, d1, d2, mtu);
	return true;
}

static int
modem_wds_route_start(uint32_t destination)
{
	const uint32_t host = ntohl(destination);
	if (modem_wds_manual_arg != 1 || modem_no_wds_arg == 1 || modem_bb_arg != 0) {
		return ENOTSUP;
	}
	if (host >> 24 == 0 || host >> 24 == 127 || host >> 28 >= 14 || host >> 16 == 0xa9feu) {
		return EINVAL;
	}
	if (wds_pdp[0].pkt_handle != 0 || wds_pending_txn != 0 || wds_pdp[0].wanted) {
		return EBUSY;
	}
	int error = modem_wds_request(true);
	if (error == 0) {
		wds_route_request.destination = destination;
		wds_route_request.source = 0;
		wds_route_request.generation++;
	}
	return error;
}
