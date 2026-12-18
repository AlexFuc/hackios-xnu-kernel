#ifndef _ANNIBALE_IPA_QMI_INC_
#define _ANNIBALE_IPA_QMI_INC_

/*
 * IPA QMI service 0x31 (version 1) wire codec and state machine between AP (local instance 1)
 * and MPSS (remote node 0, instance 2).
 *
 * Satisfies the MPSS ipa_ipfltr.init_done contract before any WDS Start Network Interface runs
 * (resolving the ipa_sio.c:3461 assertion) and answers runtime modem filter/config requests.
 * Pure wire/state layer: no locks or QRTR globals, directly testable on the host.
 */

#define QMI_SVC_IPA                             0x31u
#define QMI_IPA_SVC_VERS                        1u
#define QMI_IPA_AP_INSTANCE                     1u
#define QMI_IPA_MODEM_INSTANCE                  2u
#define QMI_IPA_MODEM_NODE                      0u

#define QMI_IPA_INDICATION_REGISTER_V01         0x0020u
#define QMI_IPA_INIT_MODEM_DRIVER_V01           0x0021u
#define QMI_IPA_MASTER_DRIVER_INIT_COMPLETE_V01 0x0022u
#define QMI_IPA_INSTALL_FILTER_RULE_V01         0x0023u
#define QMI_IPA_FILTER_INSTALLED_NOTIF_V01      0x0024u
#define QMI_IPA_CONFIG_V01                      0x0027u
#define QMI_IPA_INIT_MODEM_DRIVER_CMPLT_V01     0x0035u

#define QMI_IPA_PLATFORM_MSM_ANDROID_V01        2
#define QMI_IPA_ERR_NOT_SUPPORTED_V01           25u
#define QMI_IPA_MAX_FILTERS_V01                 64u
#define QMI_IPA_TX_QUEUE_MAX                    16u
#define QMI_IPA_TX_BUF_MAX                      320u

struct ipa_qmi_out_msg {
	bool via_server;        /* true: send from AP server port; false: send from AP client port */
	uint32_t node;
	uint32_t port;
	size_t len;
	uint8_t buf[QMI_IPA_TX_BUF_MAX];
};

struct ipa_qmi_init_params {
	uint32_t smem_restr_bytes;
	uint32_t wan_cons_ep;
	uint32_t q6_smem_size;
	uint32_t per_stats_smem_pa;     /* 0 if unavailable */
	uint32_t per_stats_smem_size;
	bool is_ssr_bootup;
	const struct ipa_mem_part_cfg *mem_part; /* NULL -> K90 SM8750 default */
};

struct ipa_qmi_state {
	bool modem_srv_present;
	uint32_t modem_srv_node;
	uint32_t modem_srv_port;

	bool ind_client_present;
	uint32_t ind_client_node;
	uint32_t ind_client_port;
	bool want_master_init_ind;

	uint16_t next_txn;
	uint16_t pending_init_txn;
	bool init_req_sent;
	bool init_resp_ok;
	bool init_failed;
	bool modem_init_pending;
	bool modem_init_cmplt;
	bool is_ssr_bootup;
	bool master_ready;
	bool master_ind_sent;
	uint32_t install_flt_reqs;
	uint32_t flt_notif_reqs;

	unsigned out_head;
	unsigned out_count;
	struct ipa_qmi_out_msg out_q[QMI_IPA_TX_QUEUE_MAX];
};

static void
ipa_qmi_reset(struct ipa_qmi_state *s)
{
	*s = (struct ipa_qmi_state){ .next_txn = 1u };
}

static inline void
ipa_qmi_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)(v >> 8);
}

static inline void
ipa_qmi_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint16_t
ipa_qmi_get16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
ipa_qmi_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool
ipa_qmi_tlv_add(uint8_t *buf, size_t cap, size_t *off, uint8_t type, const void *val, uint16_t len)
{
	if (*off + 3u + len > cap) {
		return false;
	}
	buf[*off] = type;
	ipa_qmi_put16(buf + *off + 1u, len);
	if (len != 0 && val != NULL) {
		memcpy(buf + *off + 3u, val, len);
	}
	*off += 3u + len;
	return true;
}

static bool
ipa_qmi_tlv_u32(uint8_t *buf, size_t cap, size_t *off, uint8_t type, uint32_t v)
{
	uint8_t raw[4];
	ipa_qmi_put32(raw, v);
	return ipa_qmi_tlv_add(buf, cap, off, type, raw, 4u);
}

static bool
ipa_qmi_tlv_u32x2(uint8_t *buf, size_t cap, size_t *off, uint8_t type, uint32_t a, uint32_t b)
{
	uint8_t raw[8];
	ipa_qmi_put32(raw + 0, a);
	ipa_qmi_put32(raw + 4, b);
	return ipa_qmi_tlv_add(buf, cap, off, type, raw, 8u);
}

static bool
ipa_qmi_enqueue(struct ipa_qmi_state *s, bool via_server, uint32_t node, uint32_t port,
    const uint8_t *data, size_t len)
{
	if (len == 0 || len > QMI_IPA_TX_BUF_MAX || s->out_count >= QMI_IPA_TX_QUEUE_MAX) {
		return false;
	}
	unsigned slot = (s->out_head + s->out_count) % QMI_IPA_TX_QUEUE_MAX;
	struct ipa_qmi_out_msg *m = &s->out_q[slot];
	m->via_server = via_server;
	m->node = node;
	m->port = port;
	m->len = len;
	memcpy(m->buf, data, len);
	s->out_count++;
	return true;
}

static bool
ipa_qmi_pop_out(struct ipa_qmi_state *s, struct ipa_qmi_out_msg *out)
{
	if (s->out_count == 0) {
		return false;
	}
	*out = s->out_q[s->out_head];
	s->out_head = (s->out_head + 1u) % QMI_IPA_TX_QUEUE_MAX;
	s->out_count--;
	return true;
}

/*
 * Encode QMI_IPA_INIT_MODEM_DRIVER_REQ_V01 (0x0021) matching vendor ipa3_qmi_init_modem_send_sync_msg
 * and K90 ipam.ko ipa_5_5_mem_part.
 */
static size_t
ipa_qmi_encode_init_modem_req(uint16_t txn, const struct ipa_qmi_init_params *p,
    uint8_t *buf, size_t cap)
{
	if (p == NULL || buf == NULL || cap < 240u || txn == 0) {
		return 0;
	}
	const struct ipa_mem_part_cfg *mp = p->mem_part != NULL ? p->mem_part : &ipa_mem_part_k90;
	uint32_t r = p->smem_restr_bytes;
	size_t off = 7u;
	uint8_t fnr[10];
	ipa_qmi_put32(fnr + 0, IPA_MEM55_STATS_FNR_OFST);
	ipa_qmi_put32(fnr + 4, mp->fnr_q6_size);
	fnr[8] = (uint8_t)IPA_MEM55_STATS_FNR_Q6_START;
	fnr[9] = (uint8_t)mp->fnr_q6_end;

	bool ok = ipa_qmi_tlv_u32(buf, cap, &off, 0x10u, (uint32_t)QMI_IPA_PLATFORM_MSM_ANDROID_V01) &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x11u, r + IPA_MEM55_MODEM_HDR_OFST,
		r + IPA_MEM55_MODEM_HDR_OFST + IPA_MEM55_MODEM_HDR_SIZE - 1u) &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x12u, r + IPA_MEM55_V4_RT_NHASH_OFST,
		IPA_MEM55_MODEM_RT_INDEX_HI) &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x13u, r + IPA_MEM55_V6_RT_NHASH_OFST,
		IPA_MEM55_MODEM_RT_INDEX_HI) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x14u, r + IPA_MEM55_V4_FLT_NHASH_OFST) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x15u, r + IPA_MEM55_V6_FLT_NHASH_OFST) &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x16u, r + mp->modem_mem_ofst,
		mp->modem_mem_size) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x17u, p->wan_cons_ep);
	if (ok && p->is_ssr_bootup) {
		uint8_t ssr = 1u;
		ok = ipa_qmi_tlv_add(buf, cap, &off, 0x18u, &ssr, 1u);
	}
	ok = ok &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x19u, r + IPA_MEM55_MODEM_PROC_CTX_OFST,
		r + IPA_MEM55_MODEM_PROC_CTX_OFST + IPA_MEM55_MODEM_PROC_CTX_SIZE - 1u) &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x1bu, r + IPA_MEM55_V4_RT_HASH_OFST,
		IPA_MEM55_MODEM_RT_INDEX_HI) &&
	    ipa_qmi_tlv_u32x2(buf, cap, &off, 0x1cu, r + IPA_MEM55_V6_RT_HASH_OFST,
		IPA_MEM55_MODEM_RT_INDEX_HI) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x1du, r + IPA_MEM55_V4_FLT_HASH_OFST) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x1eu, r + IPA_MEM55_V6_FLT_HASH_OFST) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x1fu, r + IPA_MEM55_STATS_QUOTA_Q6_OFST) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x20u, IPA_MEM55_STATS_QUOTA_Q6_SIZE) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x21u, r + mp->stats_drop_ofst) &&
	    ipa_qmi_tlv_u32(buf, cap, &off, 0x22u, mp->stats_drop_size) &&
	    ipa_qmi_tlv_add(buf, cap, &off, 0x23u, fnr, sizeof(fnr));
	if (ok && p->q6_smem_size != 0) {
		ok = ipa_qmi_tlv_u32x2(buf, cap, &off, 0x24u, 0u, p->q6_smem_size);
	}
	if (ok && p->per_stats_smem_pa != 0 && p->per_stats_smem_size != 0) {
		ok = ipa_qmi_tlv_u32x2(buf, cap, &off, 0x25u,
		    p->per_stats_smem_pa, p->per_stats_smem_size);
	}
	if (!ok || off - 7u > UINT16_MAX) {
		return 0;
	}
	buf[0] = 0x00u; /* QMI request */
	ipa_qmi_put16(buf + 1u, txn);
	ipa_qmi_put16(buf + 3u, QMI_IPA_INIT_MODEM_DRIVER_V01);
	ipa_qmi_put16(buf + 5u, (uint16_t)(off - 7u));
	return off;
}

static size_t
ipa_qmi_encode_std_reply(uint8_t flags, uint16_t txn, uint16_t msg_id,
    uint16_t result, uint16_t error, uint8_t *buf, size_t cap)
{
	uint8_t res_tlv[4];
	size_t off = 7u;

	if (cap < 14u) {
		return 0;
	}
	ipa_qmi_put16(res_tlv + 0, result);
	ipa_qmi_put16(res_tlv + 2, error);
	if (!ipa_qmi_tlv_add(buf, cap, &off, 0x02u, res_tlv, 4u)) {
		return 0;
	}
	buf[0] = flags;
	ipa_qmi_put16(buf + 1u, txn);
	ipa_qmi_put16(buf + 3u, msg_id);
	ipa_qmi_put16(buf + 5u, (uint16_t)(off - 7u));
	return off;
}

static void
ipa_qmi_maybe_send_master_ind(struct ipa_qmi_state *s)
{
	uint8_t pkt[16];

	if (!s->master_ready || !s->init_resp_ok || !s->ind_client_present ||
	    !s->want_master_init_ind || s->master_ind_sent) {
		return;
	}
	uint16_t txn = s->next_txn++;
	if (s->next_txn == 0) {
		s->next_txn = 1u;
	}
	size_t n = ipa_qmi_encode_std_reply(0x04u, txn,
	    QMI_IPA_MASTER_DRIVER_INIT_COMPLETE_V01, 0u, 0u, pkt, sizeof(pkt));
	if (n != 0 && ipa_qmi_enqueue(s, true, s->ind_client_node, s->ind_client_port, pkt, n)) {
		s->master_ind_sent = true;
	}
}

static void
ipa_qmi_modem_server_cb(struct ipa_qmi_state *s, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port)
{
	if (service != QMI_SVC_IPA || node != QMI_IPA_MODEM_NODE ||
	    (instance != 0u && instance != QMI_IPA_MODEM_INSTANCE)) {
		return;
	}
	if (arrived) {
		if (!s->modem_srv_present || s->modem_srv_port != port) {
			s->modem_srv_present = true;
			s->modem_srv_node = node;
			s->modem_srv_port = port;
			s->pending_init_txn = 0;
			s->init_req_sent = false;
			s->init_resp_ok = false;
			s->init_failed = false;
			s->modem_init_pending = false;
			s->modem_init_cmplt = false;
		}
		return;
	}
	if (s->modem_srv_present && s->modem_srv_port == port) {
		s->modem_srv_present = false;
		s->pending_init_txn = 0;
		s->init_req_sent = false;
		s->init_resp_ok = false;
		s->modem_init_cmplt = false;
	}
}

static bool
ipa_qmi_queue_init_modem(struct ipa_qmi_state *s, const struct ipa_qmi_init_params *p)
{
	uint8_t pkt[QMI_IPA_TX_BUF_MAX];

	if (!s->modem_srv_present || s->init_req_sent || s->pending_init_txn != 0) {
		return false;
	}
	uint16_t txn = s->next_txn++;
	if (s->next_txn == 0) {
		s->next_txn = 1u;
	}
	size_t n = ipa_qmi_encode_init_modem_req(txn, p, pkt, sizeof(pkt));
	if (n == 0 || !ipa_qmi_enqueue(s, false, s->modem_srv_node, s->modem_srv_port, pkt, n)) {
		return false;
	}
	s->pending_init_txn = txn;
	s->init_req_sent = true;
	return true;
}

/* Handle responses on the AP Q6 client port. */
static void
ipa_qmi_client_rx(struct ipa_qmi_state *s, uint32_t src_node, uint32_t src_port,
    const void *data, size_t len)
{
	const uint8_t *b = (const uint8_t *)data;

	if (!s->modem_srv_present || src_node != s->modem_srv_node || src_port != s->modem_srv_port ||
	    s->pending_init_txn == 0 || b == NULL || len < 7u || b[0] != 0x02u) {
		return;
	}
	uint16_t txn = ipa_qmi_get16(b + 1u);
	uint16_t msg = ipa_qmi_get16(b + 3u);
	uint16_t body = ipa_qmi_get16(b + 5u);
	if (txn != s->pending_init_txn || msg != QMI_IPA_INIT_MODEM_DRIVER_V01 || 7u + body != len) {
		return;
	}
	bool saw_res = false;
	uint16_t result = 1u;
	bool init_pending = false;
	size_t off = 7u;
	while (off < len) {
		if (len - off < 3u) {
			return;
		}
		uint8_t t = b[off];
		uint16_t tl = ipa_qmi_get16(b + off + 1u);
		off += 3u;
		if (tl > len - off) {
			return;
		}
		if (t == 0x02u) {
			if (tl != 4u) {
				return;
			}
			result = ipa_qmi_get16(b + off);
			saw_res = true;
		} else if (t == 0x12u && tl == 1u) {
			init_pending = b[off] != 0u;
		}
		off += tl;
	}
	if (!saw_res) {
		return;
	}
	s->pending_init_txn = 0;
	if (result == 0u) {
		s->init_resp_ok = true;
		s->modem_init_pending = init_pending;
		ipa_qmi_maybe_send_master_ind(s);
	} else {
		s->init_failed = true;
	}
}

/* Handle requests from MPSS on the local AP service 0x31 instance 1 server port. */
static void
ipa_qmi_server_rx(struct ipa_qmi_state *s, uint32_t src_node, uint32_t src_port,
    const void *data, size_t len)
{
	const uint8_t *b = (const uint8_t *)data;
	uint8_t resp[QMI_IPA_TX_BUF_MAX];

	if (src_node != QMI_IPA_MODEM_NODE || b == NULL || len < 7u || b[0] != 0x00u) {
		return;
	}
	uint16_t txn = ipa_qmi_get16(b + 1u);
	uint16_t msg = ipa_qmi_get16(b + 3u);
	uint16_t body = ipa_qmi_get16(b + 5u);
	if (7u + body != len) {
		return;
	}

	/* Validate TLV framing on every incoming request before generating any response. */
	const uint8_t *tlv_10 = NULL, *tlv_15 = NULL;
	uint16_t len_10 = 0, len_15 = 0;
	size_t off = 7u;
	while (off < len) {
		if (len - off < 3u) {
			return;
		}
		uint8_t t = b[off];
		uint16_t tl = ipa_qmi_get16(b + off + 1u);
		off += 3u;
		if (tl > len - off) {
			return;
		}
		if (t == 0x10u) {
			tlv_10 = b + off;
			len_10 = tl;
		} else if (t == 0x15u) {
			tlv_15 = b + off;
			len_15 = tl;
		}
		off += tl;
	}

	if (msg == QMI_IPA_INDICATION_REGISTER_V01) {
		s->ind_client_present = true;
		s->ind_client_node = src_node;
		s->ind_client_port = src_port;
		if (tlv_10 != NULL && len_10 == 1u) {
			s->want_master_init_ind = tlv_10[0] != 0u;
		}
		size_t n = ipa_qmi_encode_std_reply(0x02u, txn, msg, 0u, 0u, resp, sizeof(resp));
		if (n != 0) {
			(void)ipa_qmi_enqueue(s, true, src_node, src_port, resp, n);
		}
		ipa_qmi_maybe_send_master_ind(s);
		return;
	}

	if (msg == QMI_IPA_INSTALL_FILTER_RULE_V01) {
		s->install_flt_reqs++;
		size_t n = ipa_qmi_encode_std_reply(0x02u, txn, msg, 0u, 0u, resp, sizeof(resp));
		if (n == 0) {
			return;
		}
		/* Echo rule_id list (TLV 0x11) when filter_spec_ex_list (TLV 0x15) is present. */
		if (tlv_15 != NULL && len_15 >= 1u) {
			uint8_t cnt = tlv_15[0];
			uint16_t rem = (uint16_t)(len_15 - 1u);
			if (cnt > 0u && cnt <= QMI_IPA_MAX_FILTERS_V01 &&
			    rem % cnt == 0u && (rem / cnt) >= 23u) {
				uint16_t stride = rem / cnt;
				uint8_t ids[1u + QMI_IPA_MAX_FILTERS_V01 * 4u];
				ids[0] = cnt;
				for (uint8_t i = 0; i < cnt; i++) {
					const uint8_t *elem_end = tlv_15 + 1u + (size_t)(i + 1u) * stride;
					memcpy(ids + 1u + (size_t)i * 4u, elem_end - 5u, 4u);
				}
				if (ipa_qmi_tlv_add(resp, sizeof(resp), &n, 0x11u,
				    ids, (uint16_t)(1u + (uint16_t)cnt * 4u))) {
					ipa_qmi_put16(resp + 5u, (uint16_t)(n - 7u));
				}
			}
		}
		(void)ipa_qmi_enqueue(s, true, src_node, src_port, resp, n);
		return;
	}

	if (msg == QMI_IPA_FILTER_INSTALLED_NOTIF_V01) {
		s->flt_notif_reqs++;
		size_t n = ipa_qmi_encode_std_reply(0x02u, txn, msg, 0u, 0u, resp, sizeof(resp));
		if (n != 0) {
			(void)ipa_qmi_enqueue(s, true, src_node, src_port, resp, n);
		}
		return;
	}

	if (msg == QMI_IPA_CONFIG_V01) {
		size_t n = ipa_qmi_encode_std_reply(0x02u, txn, msg, 0u, 0u, resp, sizeof(resp));
		if (n != 0) {
			(void)ipa_qmi_enqueue(s, true, src_node, src_port, resp, n);
		}
		return;
	}

	if (msg == QMI_IPA_INIT_MODEM_DRIVER_CMPLT_V01) {
		s->modem_init_cmplt = true;
		size_t n = ipa_qmi_encode_std_reply(0x02u, txn, msg, 0u, 0u, resp, sizeof(resp));
		if (n != 0) {
			(void)ipa_qmi_enqueue(s, true, src_node, src_port, resp, n);
		}
		return;
	}

	size_t n = ipa_qmi_encode_std_reply(0x02u, txn, msg, 1u, QMI_IPA_ERR_NOT_SUPPORTED_V01,
	    resp, sizeof(resp));
	if (n != 0) {
		(void)ipa_qmi_enqueue(s, true, src_node, src_port, resp, n);
	}
}

static inline bool
ipa_qmi_handshake_ready(const struct ipa_qmi_state *s)
{
	if (!s->init_resp_ok || s->init_failed) {
		return false;
	}
	if (s->modem_init_pending && !s->modem_init_cmplt && !s->is_ssr_bootup) {
		return false;
	}
	if (s->ind_client_present && s->want_master_init_ind && !s->master_ind_sent) {
		return false;
	}
	return true;
}

#endif /* _ANNIBALE_IPA_QMI_INC_ */
