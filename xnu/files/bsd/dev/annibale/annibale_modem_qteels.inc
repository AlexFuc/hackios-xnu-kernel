/*
 * annibale_modem_qteels.inc - APPS-side QRTR QMI server for qteels_v01
 * (service 1059 / 0x423, version 1, instance 0).
 *
 * Bridges MPSS Smart Transmit (FID 1118) license verification requests to
 * QTEE CPFM (qwes TA, UID 119) via annibale_qtee_pfm_check().
 *
 * Wire contract (verified against SM8750 ssgtzd):
 *   REQ (msg 0x0020 / 0x0021):
 *     TLV 0x01: u32 client/req param
 *     TLV 0x02: u16 transactionID
 *     TLV 0x03: u8  is_secure (1=CPFM_CheckSecured op 4, 0=CPFM_CheckFeatureIds op 7)
 *     TLV 0x04: [u16 len (LE, <=1024)][u8 data[len]]
 *   RESP (flags 0x02, same txn_id & msg_id):
 *     TLV 0x02: qmi_response_type_v01 (result=0, error=0)
 *     TLV 0x10: u32 status (0=accepted, 1=OOM, 3=error)
 *   IND (flags 0x04, msg 0x0020, sent asynchronously from worker thread):
 *     TLV 0x01: u32 status (0=QTEE OK, 5=no CPFM, 6=QTEE check error)
 *     TLV 0x02: u16 transactionID
 *     TLV 0x03: u8  is_secure
 *     TLV 0x04: [u16 len (LE, <=1024)][u8 resp_data[len]]
 *
 * Included by bsd/dev/annibale/annibale_modem_svc.inc.
 */

#ifndef _ANNIBALE_MODEM_QTEELS_INC_
#define _ANNIBALE_MODEM_QTEELS_INC_

#include "annibale_qtee.h"

#define QMI_SVC_QTEELS                  0x0423u /* 1059 */
#define QMI_QTEELS_REQ_MSG_0            0x0020u
#define QMI_QTEELS_REQ_MSG_1            0x0021u
#define QMI_QTEELS_IND_MSG              0x0020u
#define QMI_QTEELS_MAX_DATA             1024u
#define QTEELS_QUEUE_DEPTH              8u

struct svc_qteels_item {
	bool used;
	uint32_t from_node;
	uint32_t from_port;
	uint16_t transaction_id;
	uint8_t is_secure;
	uint16_t req_len;
	uint8_t req_data[QMI_QTEELS_MAX_DATA];
};

static LCK_GRP_DECLARE(svc_qteels_lck_grp, "annibale-qteels");
static LCK_MTX_DECLARE(svc_qteels_lock, &svc_qteels_lck_grp);

static struct annibale_qrtr_port *svc_qteels_port;
static bool svc_qteels_worker_started;
static struct svc_qteels_item svc_qteels_queue[QTEELS_QUEUE_DEPTH];
static uint32_t svc_qteels_q_head;
static uint32_t svc_qteels_q_tail;
static uint32_t svc_qteels_q_count;
static uint16_t svc_qteels_ind_txn = 1u;

static int
svc_qteels_send_ind(uint32_t to_node, uint32_t to_port, uint32_t status,
    uint16_t transaction_id, uint8_t is_secure, const uint8_t *data, size_t data_len)
{
	uint8_t *tlvs;
	uint8_t *pkt;
	size_t pos = 0;
	size_t pkt_len;
	uint16_t txn;
	int err = ENOMEM;

	if (svc_qteels_port == NULL || data_len > QMI_QTEELS_MAX_DATA) {
		return EINVAL;
	}
	tlvs = kalloc_data(1200u, Z_WAITOK);
	pkt = kalloc_data(1280u, Z_WAITOK);
	if (tlvs == NULL || pkt == NULL) {
		if (tlvs != NULL) {
			kfree_data(tlvs, 1200u);
		}
		if (pkt != NULL) {
			kfree_data(pkt, 1280u);
		}
		return ENOMEM;
	}

	(void)svc_tlv_put_u32(tlvs, 1200u, &pos, 0x01u, status);
	(void)svc_tlv_put_u16(tlvs, 1200u, &pos, 0x02u, transaction_id);
	(void)svc_tlv_put_u8(tlvs, 1200u, &pos, 0x03u, is_secure);
	/* TLV 0x04: QMI_IDL var-len u8 array [u16 len LE][u8 data[len]]. */
	if (pos + 3u + 2u + data_len <= 1200u) {
		uint16_t tlv_len = (uint16_t)(2u + data_len);
		tlvs[pos + 0] = 0x04u;
		tlvs[pos + 1] = (uint8_t)(tlv_len & 0xffu);
		tlvs[pos + 2] = (uint8_t)(tlv_len >> 8);
		tlvs[pos + 3] = (uint8_t)(data_len & 0xffu);
		tlvs[pos + 4] = (uint8_t)(data_len >> 8);
		if (data_len > 0 && data != NULL) {
			memcpy(tlvs + pos + 5u, data, data_len);
		}
		pos += 5u + data_len;
	}

	lck_mtx_lock(&svc_qteels_lock);
	txn = svc_qteels_ind_txn++;
	if (svc_qteels_ind_txn == 0) {
		svc_qteels_ind_txn = 1u;
	}
	lck_mtx_unlock(&svc_qteels_lock);

	pkt_len = annibale_qmi_encode_msg(pkt, 1280u, 0x04u, txn, QMI_QTEELS_IND_MSG, tlvs, (uint16_t)pos);
	if (pkt_len > 0) {
		err = annibale_qrtr.send(svc_qteels_port, to_node, to_port, pkt, pkt_len);
	} else {
		err = EINVAL;
	}

	kfree_data(tlvs, 1200u);
	kfree_data(pkt, 1280u);
	return err;
}

static void
svc_qteels_worker(__unused void *arg, __unused wait_result_t wr)
{
	/* Warm up QTEE listeners and qwes TA proactively once modem services start. */
	(void)annibale_qtee_init();

	uint8_t *resp_buf = kalloc_data(QMI_QTEELS_MAX_DATA, Z_WAITOK);
	if (resp_buf == NULL) {
		printf("annibale-modem: qteels worker OOM\n");
		return;
	}

	for (;;) {
		struct svc_qteels_item item;
		bool have = false;

		lck_mtx_lock(&svc_qteels_lock);
		while (svc_qteels_q_count == 0) {
			(void)msleep(&svc_qteels_q_count, &svc_qteels_lock, PZERO, "qteels-w", NULL);
		}
		item = svc_qteels_queue[svc_qteels_q_head];
		svc_qteels_queue[svc_qteels_q_head].used = false;
		svc_qteels_q_head = (svc_qteels_q_head + 1u) % QTEELS_QUEUE_DEPTH;
		svc_qteels_q_count--;
		have = item.used;
		lck_mtx_unlock(&svc_qteels_lock);

		if (!have) {
			continue;
		}

		size_t resp_len = 0;
		bzero(resp_buf, QMI_QTEELS_MAX_DATA);
		int rc = annibale_qtee_pfm_check(item.is_secure != 0, item.req_data, item.req_len,
		    resp_buf, QMI_QTEELS_MAX_DATA, &resp_len);

		uint32_t ind_status;
		if (rc == 0) {
			ind_status = 0u;
		} else if (!annibale_qtee_ready()) {
			ind_status = 5u; /* no LicenseManager */
		} else {
			ind_status = 6u; /* QTEE check error */
		}

		int send_err = svc_qteels_send_ind(item.from_node, item.from_port, ind_status,
		    item.transaction_id, item.is_secure, resp_buf, resp_len);
		printf("annibale-modem: qteels txn=%u sec=%u req=%uB -> rc=%d status=%u resp=%zuB send_err=%d\n",
		    item.transaction_id, item.is_secure, item.req_len, rc, ind_status, resp_len, send_err);
	}
}

static void
svc_qteels_rx(__unused void *ctx, uint32_t from_node, uint32_t from_port, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint8_t rsp_tlvs[32];
	size_t rpos = 0;
	uint32_t q_status = 3u;

	if (len < 7u || p[0] != 0x00u) {
		return;
	}
	uint16_t txn_id = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
	uint16_t msg_id = (uint16_t)p[3] | ((uint16_t)p[4] << 8);
	uint16_t tlv_len = (uint16_t)p[5] | ((uint16_t)p[6] << 8);
	if (7u + tlv_len > len) {
		return;
	}
	const uint8_t *tlvs = p + 7u;

	if (msg_id == QMI_QTEELS_REQ_MSG_0 || msg_id == QMI_QTEELS_REQ_MSG_1) {
		uint16_t l_tid = 0, l_sec = 0, l_dat = 0;
		const uint8_t *v_tid = annibale_qmi_find_tlv(tlvs, tlv_len, 0x02u, &l_tid);
		const uint8_t *v_sec = annibale_qmi_find_tlv(tlvs, tlv_len, 0x03u, &l_sec);
		const uint8_t *v_dat = annibale_qmi_find_tlv(tlvs, tlv_len, 0x04u, &l_dat);

		if (v_tid != NULL && l_tid >= 2u && v_sec != NULL && l_sec >= 1u &&
		    v_dat != NULL && l_dat >= 2u) {
			uint16_t tid = (uint16_t)v_tid[0] | ((uint16_t)v_tid[1] << 8);
			uint16_t dlen = (uint16_t)v_dat[0] | ((uint16_t)v_dat[1] << 8);
			if (dlen <= QMI_QTEELS_MAX_DATA && (size_t)dlen + 2u <= l_dat) {
				lck_mtx_lock(&svc_qteels_lock);
				if (svc_qteels_q_count < QTEELS_QUEUE_DEPTH) {
					struct svc_qteels_item *it = &svc_qteels_queue[svc_qteels_q_tail];
					it->used = true;
					it->from_node = from_node;
					it->from_port = from_port;
					it->transaction_id = tid;
					it->is_secure = v_sec[0];
					it->req_len = dlen;
					if (dlen > 0) {
						memcpy(it->req_data, v_dat + 2u, dlen);
					}
					svc_qteels_q_tail = (svc_qteels_q_tail + 1u) % QTEELS_QUEUE_DEPTH;
					svc_qteels_q_count++;
					q_status = 0u;
					wakeup(&svc_qteels_q_count);
				} else {
					q_status = 1u; /* OOM / queue full */
				}
				lck_mtx_unlock(&svc_qteels_lock);
			}
		}
		if (q_status == 3u) {
			printf("annibale-modem: qteels bad req msg=%#x tlv_len=%u (tid=%u sec=%u dat=%u)\n",
			    msg_id, tlv_len, l_tid, l_sec, l_dat);
		}
	} else {
		printf("annibale-modem: qteels unexpected msg=%#x tlv_len=%u\n", msg_id, tlv_len);
	}

	(void)svc_tlv_put_result(rsp_tlvs, sizeof(rsp_tlvs), &rpos, 0u, 0u);
	(void)svc_tlv_put_u32(rsp_tlvs, sizeof(rsp_tlvs), &rpos, 0x10u, q_status);
	(void)svc_qmi_send_resp(svc_qteels_port, from_node, from_port, txn_id, msg_id, rsp_tlvs, rpos);
}

static void
svc_qteels_start(void)
{
	if (svc_qteels_port == NULL) {
		svc_qteels_port = annibale_qrtr.open(svc_qteels_rx, NULL, NULL);
		if (svc_qteels_port != NULL) {
			(void)annibale_qrtr_publish(svc_qteels_port, QMI_SVC_QTEELS, 1u, 0u);
		}
	}
	if (!svc_qteels_worker_started) {
		thread_t th = THREAD_NULL;
		if (kernel_thread_start(svc_qteels_worker, NULL, &th) == KERN_SUCCESS) {
			svc_qteels_worker_started = true;
			thread_deallocate(th);
		}
	}
}

#endif /* _ANNIBALE_MODEM_QTEELS_INC_ */
