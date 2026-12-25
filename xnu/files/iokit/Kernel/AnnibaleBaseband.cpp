/*
 * AnnibaleBaseband: the IOKit services of Apple's PCIe baseband (AppleBaseband, AppleBasebandPCIControl, one
 * AppleBasebandPCIInterface per channel, the PDP manager and AppleIPAppender) for CommCenter's baseband manager and BBUpdater,
 * over the MPSS that annibale_modem.c starts in this SoC.
 *
 * What each part answers, with its source in iOS 26.6.2 (23G90): bsd/dev/annibale/annibale_bb_board.h (channels, selectors,
 * BHI registers, the board lines) and bsd/dev/annibale/annibale_bb_qmux.h (QMUX on qmux1/qmux2 to QMI over QRTR). The design
 * and its open questions: docs/analysis/2026-11-29-baseband-commcenter.md in the top-level repository.
 *
 * bb=1 publishes the bridge. modem=3 also starts the physical MPSS worker.
 *
 * Threads. User threads (ABM's) only copy data and queue: answers to the host go to a channel's frame queue, requests for the
 * modem to the transmit queue. The modem's worker thread (annibale_modem.c) owns QRTR: it calls annibale_bb_poll() each cycle,
 * which opens and closes the clients' QRTR ports and the shared ports of bbq_mux_service(), puts the bridge's transaction into
 * a request for a shared port and sends what is queued, and the router hands it the modem's messages through bb_qrtr_receive()
 * and bb_qrtr_mux_receive(). One IOLock covers the bridge, the queues and the counters; user memory is copied outside it, and
 * asynchronous reads complete on a thread call.
 *
 * The general QMI trace reports headers and selected protocol fields. Radio diagnostics report only signal values and call state.
 */
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

extern "C" {
#include "../../bsd/sys/annibale_qrtr.h"
void annibale_bb_start(void);
void annibale_bb_poll(void);
int annibale_bb_pending(void);
void annibale_modem_kick(void);         /* bsd/dev/annibale/annibale_modem.c: wake worker when requests queue */
void annibale_bb_modem_reset(void);
void annibale_bb_report(void);
int annibale_bb_sahara_status(char *text, unsigned size);
int annibale_bb_ims_status(char *text, unsigned size);
int annibale_bb_tel_status(char *text, unsigned size);
bool annibale_bb_pdp_is_blocked(uint32_t pdp_idx);
bool annibale_ipa_data_ready(void);
}

#include "../../bsd/dev/annibale/annibale_bb_board.h"
#include "../../bsd/dev/annibale/annibale_bb_qmux.h"
#include "../../bsd/dev/annibale/annibale_bb_imsa_observe.h"
#include "../../bsd/dev/annibale/annibale_bb_activation.h"
#include "../../bsd/dev/annibale/annibale_bb_sahara.h"

#define BB_FRAME_MAX            65536u  /* one read or write: a QMUX frame is at most 65536 bytes */
/* Frames waiting for ABM on one channel. At start-up some fifty clients register and their indications arrive faster than
 * ABM reads; a dropped frame is a lost answer, so the queue is deep. */
#define BB_QUEUE                1024u
#define BB_READS                8u      /* asynchronous reads waiting, per channel */
#define BB_TX                   128u    /* QMI requests waiting for the worker thread */
#define BB_TX_TRIES             40u     /* worker cycles a request may wait for a GLINK intent (25 ms each) */
#define BB_SYNC_READ_SECONDS    30u

namespace {
struct bb_frame {
	uint32_t len;
	uint8_t *data;
	int modem_slot;
	uint64_t generation;
	void *owner;                       /* non-NULL: readable only by this user client */
};
struct bb_read {
	OSAsyncReference64 reference;
	IOMemoryDescriptor *memory;
	uint32_t len;
	void *owner;                       /* the user client that posted it, for cancel on its close */
};
struct bb_channel {
	bb_frame frames[BB_QUEUE];
	uint32_t head, count;
	bb_read reads[BB_READS];
	uint32_t reads_waiting;
	uint64_t read_epoch;
	uint32_t openers;                  /* clients holding the channel open; stock shares it across pci_client and pci_bh */
	uint32_t peak_openers, sync_reads, reads_completed, start_errors;
	uint32_t opens, frames_in, frames_out, dropped, bytes_in, bytes_out;
	uint32_t reads_posted, rd_notopen, rd_badarg, rd_nores, rd_vm, rd_aborted, start_calls;
};
struct bb_tx {
	uint32_t slot, node, port, len, tries;
	uint8_t cid, service;
	int8_t mux;
	uint64_t generation;
	uint8_t *data;
};
}

static IOLock *bb_lock;
static thread_call_t bb_complete_call;
static int bb_published;
static struct bbq_bridge bb_qmux;
static struct bbb_control bb_board;
static struct bbs_dev bb_sahara;                             /* the sahara device side, one channel */
static void bb_sahara_stage_complete(void);                  /* SBL->AMSS when the image transfer completes */
static void bb_enter_sbl(void);                              /* PBL->SBL on the first BHI image push, publish sahara */
static bb_channel bb_ch[BBB_CHANNEL_COUNT];
static bb_tx bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped, bb_polls;
static struct annibale_qrtr_port *bb_port[BBQ_MAX_CLIENTS];    /* the worker thread's alone */
static struct annibale_qrtr_port *bb_mux_port[BBQ_MUX_SERVICES]; /* shared ports, the worker thread's too */
static uint8_t bb_out[BB_FRAME_MAX];                           /* answers built under bb_lock */
static uint32_t bb_bsp_answers, bb_bsp_last, bb_private_unsupported;
static uint32_t bb_mux_kept;                                    /* NAS Register Indications rewritten, for the log */
static uint32_t bb_private_seen[64], bb_private_count, bb_trace_lines, bb_images, bb_registers_seen;
/* Last observations by message class, not a per-SIM registration claim.
 * State is under bb_lock; observations never influence radio policy. */
struct bb_imsa_witness {
	struct bb_imsa_observation value;
	uint64_t generation, at;
	int slot;
};
static struct bb_imsa_witness bb_imsa_last[2];
static uint32_t bb_imsa_observed, bb_imsa_errors, bb_imsa_invalid;

/* appender-state-begin */
/*
 * AppleIPAppender state (AnnibaleBasebandClients.inc). Plain storage for the setters; the only field with a
 * consumer is pdp_blocked_mask, read by the BSD IPA path through annibale_bb_pdp_is_blocked().
 */
#define BB_APPENDER_MAX_FLOWS       16u
#define BB_APPENDER_MAX_PDP_UNITS   8u

struct bb_appender_state {
	bool enabled;
	bool lp_throttle_en;
	bool lp_throttle_act;
	int32_t link_quality;
	uint32_t dormancy_interval;
	uint32_t dormancy_param;
	uint32_t flow_ids[BB_APPENDER_MAX_FLOWS];
	uint32_t pdp_blocked_mask;
	bool filter_cb_set;
	OSAsyncReference64 filter_cb_ref;
};

static struct bb_appender_state bb_appender;
/* appender-state-end */

#define BB_TRACE_BUDGET         4000u

/* ------------------------------------------------------------------ logging (bb_lock held) */

/*
 * The last BB_RECENT messages whatever the trace budget, printed when the MPSS stops: what the modem was asked and told in the
 * seconds before an assert, long after the budget is spent (P13 9.22.4).
 */
#define BB_RECENT               128u
static struct bb_recent {
	uint64_t at;
	char dir;
	uint8_t service, type, cid;
	uint16_t message, txn, len;
} bb_recent[BB_RECENT];
static uint32_t bb_recent_next;
/* For the status: modem stops seen, and the last DMS operating mode CommCenter asked for (4 resets the modem) and how often. */
static uint32_t bb_mpss_stops, bb_dms_sets, bb_refused;
static int bb_dms_mode = -1;
static int bb_dms_pending_mode = -1;
static uint32_t bb_radio_diag_arg;

static void
bb_recent_dump(void)
{
	uint64_t now = mach_absolute_time(), ns = 0;

	for (uint32_t i = 0; i < BB_RECENT; i++) {
		const struct bb_recent *e = &bb_recent[(bb_recent_next + i) % BB_RECENT];
		if (e->at == 0) {
			continue;
		}
		absolutetime_to_nanoseconds(now - e->at, &ns);
		IOLog("annibale-bb: before the stop: -%llu ms %c svc 0x%x cid %u type %u msg 0x%x txn %u len %u\n",
		    (unsigned long long)(ns / 1000000u), e->dir, e->service, e->cid, e->type, e->message, e->txn, e->len);
	}
	memset(bb_recent, 0, sizeof(bb_recent));
}

extern "C" bool annibale_platform_is_waffle(void);

#include "AnnibaleBasebandRadio.inc"

/* The header of one QMI message: service, type, message, transaction, length, and the QMI error of a response. */
static void
bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
	uint32_t error = 0, vlen = 0;
	const uint8_t *v;

	if (service == 0 || n < BBQ_SDU_HDR) {
		return;
	}
	bb_recent[bb_recent_next] = { mach_absolute_time(), dir[0] == 'h' ? 'h' : dir[5] == '-' ? 't' : 'm', (uint8_t)service, sdu[0],
		                      (uint8_t)cid, (uint16_t)bbq_rd16(sdu + 3), (uint16_t)bbq_rd16(sdu + 1), (uint16_t)n };
	bb_recent_next = (bb_recent_next + 1) % BB_RECENT;
	if (bb_radio_diag_arg == 1u && strcmp(dir, "modem") == 0) {
		bb_radio_diag(channel, service, cid, sdu, n);
	}
	/*
	 * Whole, whatever the budget: CommCenter's NAS Set System Selection Preference (0x33) and UIM Change Provisioning Session
	 * (0x38) with the modem's answers, the requests that decide registration after a card refresh (P13 9.22.5).
	 */
	static uint32_t dumps;
	uint32_t msg = bbq_rd16(sdu + 3);
	if (((service == 0x03u && msg == 0x33u) || (service == 0x0bu && msg == 0x38u)) && strcmp(dir, "modem-tx") != 0 && dumps++ < 48u) {
		char hex[3 * 40 + 1];
		uint32_t k;
		for (k = 0; k < n - BBQ_SDU_HDR && k < 40u; k++) {
			snprintf(hex + 3 * k, 4, " %02x", sdu[BBQ_SDU_HDR + k]);
		}
		hex[3 * k] = 0;
		IOLog("annibale-bb: %s svc 0x%x msg 0x%x cid %u type %u txn %u:%s\n", dir, service, msg, cid, sdu[0], bbq_rd16(sdu + 1), hex);
	}
	if (service == 0x02u && dir[0] == 'h' && sdu[0] == BBQ_REQUEST && bbq_rd16(sdu + 3) == 0x2eu &&
	    (v = bbq_tlv(sdu + BBQ_SDU_HDR, n - BBQ_SDU_HDR, 0x01, &vlen)) != NULL && vlen >= 1u) {
		if (!annibale_platform_is_waffle() || v[0] < 2u) {
			bb_dms_pending_mode = v[0];
		}
		if (!annibale_platform_is_waffle()) {
			bb_dms_mode = v[0];
		}
		bb_dms_sets++;
	}
	if (annibale_platform_is_waffle() && service == 0x02u && strcmp(dir, "modem") == 0 && n >= BBQ_SDU_HDR &&
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) <= n) {
		uint16_t dmsg = bbq_rd16(sdu + 3);
		uint32_t tlen = bbq_rd16(sdu + 5);
		const uint8_t *tlvs = sdu + BBQ_SDU_HDR;
		if ((dmsg == 0x2du && sdu[0] == BBQ_RESPONSE) || (dmsg == 0x01u && sdu[0] == BBQ_INDICATION)) {
			const uint8_t *mv = bbq_tlv(tlvs, tlen, 0x01u, &vlen);
			if (mv != NULL && vlen >= 1u) {
				bb_dms_mode = mv[0];
			}
		} else if (dmsg == 0x2eu && sdu[0] == BBQ_RESPONSE && bb_dms_pending_mode >= 0) {
			const uint8_t *rv = bbq_tlv(tlvs, tlen, 0x02u, &vlen);
			if (rv != NULL && vlen == 4u && bbq_rd16(rv) == 0u && bbq_rd16(rv + 2u) == 0u) {
				bb_dms_mode = bb_dms_pending_mode;
			}
			bb_dms_pending_mode = -1;
		}
	}
	/* Privacy-safe DMS 0x0025 (GetDeviceSerialNumbers) TLV shape log: types and lengths only, never serial digits. */
	if (annibale_platform_is_waffle() && service == 0x02u && msg == 0x25u && sdu[0] == BBQ_RESPONSE && strcmp(dir, "modem") == 0) {
		static uint32_t dms25_logs;
		if (dms25_logs++ < 8u && n >= BBQ_SDU_HDR) {
			char shape[128];
			uint32_t w = 0, off = BBQ_SDU_HDR;
			uint32_t tlen = bbq_rd16(sdu + 5);
			uint32_t end = BBQ_SDU_HDR + tlen <= n ? BBQ_SDU_HDR + tlen : n;
			shape[0] = 0;
			while (off + 3u <= end && w + 12u < sizeof(shape)) {
				uint32_t tl = bbq_rd16(sdu + off + 1);
				if (off + 3u + tl > end) {
					break;
				}
				w += (uint32_t)snprintf(shape + w, sizeof(shape) - w, " %02x:%u", sdu[off], tl);
				off += 3u + tl;
			}
			IOLog("annibale-bb: waffle DMS 0x25 resp cid=%u len=%u tlvs:%s\n", cid, n, shape);
		}
	}
	/* Preserve the PDN transitions after general QMI tracing rolls off.
	 * Never log the APN, addresses, SIM identifiers or authentication TLVs. */
	if (service == BBQ_SERVICE_WDS && (msg == BBQ_WDS_START_NETWORK ||
	    msg == BBQ_WDS_STOP_NETWORK || msg == BBQ_WDS_GET_STATUS || msg == BBQ_WDS_GET_SETTINGS)) {
		static uint32_t pdn_lines;
		if (pdn_lines++ < 256) {
			uint32_t result = 0, code = 0, len = 0;
			int valid = sdu[0] == BBQ_RESPONSE && bbq_wds_result(sdu, n, &result, &code);
			const uint8_t *st = msg == BBQ_WDS_GET_STATUS ?
			    bbq_tlv(sdu + BBQ_SDU_HDR, n - BBQ_SDU_HDR, 1, &len) : NULL;
			IOLog("annibale-bb: PDN %s cid=%u txn=%u type=%u msg=%#x valid=%d result=%u err=%#x status=%u\n",
			    dir, cid, bbq_rd16(sdu + 1), sdu[0], msg, valid, result, code, st && len ? st[0] : 0u);
		}
	}
	if (bb_trace_lines >= BB_TRACE_BUDGET) {
		return;
	}
	bb_trace_lines++;
	if (sdu[0] == BBQ_RESPONSE && (v = bbq_tlv(sdu + BBQ_SDU_HDR, n - BBQ_SDU_HDR, 0x02, &vlen)) != NULL && vlen == 4u) {
		error = bbq_rd16(v + 2);
	}
	/* `mode`: the DMS operating mode, set (0x2e) and get (0x2d) in TLV 0x01, the event report (0x01) in TLV 0x14. */
	int mode = -1;
	uint32_t message = bbq_rd16(sdu + 3);
	if (service == 0x02u && (message == 0x2eu || message == 0x2du || (message == 0x01u && sdu[0] == BBQ_INDICATION)) &&
	    (v = bbq_tlv(sdu + BBQ_SDU_HDR, n - BBQ_SDU_HDR, message == 0x01u ? 0x14 : 0x01, &vlen)) != NULL && vlen >= 1u) {
		mode = v[0];
	}
	/* NAS Set System Selection Preference (0x33): the RAT mask of TLV 0x11 (bit 4 LTE, bit 6 NR5G). */
	if (service == 0x03u && message == 0x33u && sdu[0] == BBQ_REQUEST &&
	    (v = bbq_tlv(sdu + BBQ_SDU_HDR, n - BBQ_SDU_HDR, 0x11, &vlen)) != NULL && vlen >= 2u) {
		mode = (int)bbq_rd16(v);
	}
	IOLog("annibale-bb: qmi %s ch %u svc 0x%x cid %u type %u msg 0x%x txn %u len %u err 0x%x mode %d\n", dir, channel, service,
	    cid, sdu[0], message, bbq_rd16(sdu + 1), n, error, mode);
}

/* ------------------------------------------------------------------ frame queues (bb_lock held) */

static bool
bb_push(uint32_t channel, const uint8_t *data, uint32_t len, int modem_slot = -1, void *owner = NULL)
{
	bb_channel *c = &bb_ch[channel];
	uint8_t *copy = len != 0 && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : NULL;

	if (copy == NULL || c->count == BB_QUEUE) {
		if (copy != NULL) {
			IOFreeData(copy, len);
		}
		if (c->dropped++ < 32u) {
			IOLog("annibale-bb: %s: frame for the host dropped (%s, %u queued, %u bytes)\n", bbb_channels[channel].name,
			    copy != NULL ? "queue full" : "no memory", c->count, len);
		}
		return false;
	}
	memcpy(copy, data, len);
	uint64_t generation = modem_slot >= 0 ? bb_qmux.client[modem_slot].generation : 0;
	c->frames[(c->head + c->count++) % BB_QUEUE] = { len, copy, modem_slot, generation, owner };
	c->frames_out++;
	c->bytes_out += len;
	IOLockWakeup(bb_lock, c, false);
	if (c->reads_waiting != 0) {
		thread_call_enter(bb_complete_call);
	}
	return true;
}

static bb_frame
bb_pop(uint32_t channel)
{
	bb_channel *c = &bb_ch[channel];
	bb_frame f{};

	if (c->count != 0) {
		f = c->frames[c->head];
		c->head = (c->head + 1) % BB_QUEUE;
		c->count--;
	}
	return f;
}

static bool
bb_frame_current(const bb_frame &f)
{
	return f.modem_slot < 0 || bbq_queued_client_current(&bb_qmux, (unsigned)f.modem_slot, f.generation);
}

static bool
bb_frame_matches(const bb_frame &f, void *owner)
{
	if (f.owner != NULL) {
		return f.owner == owner;
	}
	if (owner == NULL) {
		return true;
	}
	uint64_t tag = (uint64_t)(uintptr_t)owner;
	bool has_pds = false;
	for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
		const struct bbq_client *c = &bb_qmux.client[i];
		if (c->state == BBQ_OPEN && c->owner == tag) {
			if (!c->pds_proxy) {
				return true;
			}
			has_pds = true;
		}
	}
	return !has_pds;
}

static bool
bb_frame_ready(uint32_t channel, void *owner = NULL)
{
	bb_channel *c = &bb_ch[channel];

	for (uint32_t i = 0; i < c->count;) {
		bb_frame &f = c->frames[(c->head + i) % BB_QUEUE];
		if (!bb_frame_current(f)) {
			IOFreeData(f.data, f.len);
			for (uint32_t j = i + 1; j < c->count; j++) {
				c->frames[(c->head + j - 1u) % BB_QUEUE] = c->frames[(c->head + j) % BB_QUEUE];
			}
			c->count--;
			c->frames[(c->head + c->count) % BB_QUEUE] = {};
			c->dropped++;
			continue;
		}
		if (bb_frame_matches(f, owner)) {
			return true;
		}
		i++;
	}
	return false;
}

static bb_frame
bb_take_frame(uint32_t channel, void *owner)
{
	bb_channel *c = &bb_ch[channel];
	bb_frame f{};

	for (uint32_t i = 0; i < c->count;) {
		uint32_t at = (c->head + i) % BB_QUEUE;
		if (!bb_frame_current(c->frames[at])) {
			IOFreeData(c->frames[at].data, c->frames[at].len);
			for (uint32_t j = i + 1; j < c->count; j++) {
				c->frames[(c->head + j - 1u) % BB_QUEUE] = c->frames[(c->head + j) % BB_QUEUE];
			}
			c->count--;
			c->frames[(c->head + c->count) % BB_QUEUE] = {};
			c->dropped++;
			continue;
		}
		if (!bb_frame_matches(c->frames[at], owner)) {
			i++;
			continue;
		}
		f = c->frames[at];
		for (uint32_t j = i + 1; j < c->count; j++) {
			c->frames[(c->head + j - 1u) % BB_QUEUE] = c->frames[(c->head + j) % BB_QUEUE];
		}
		c->count--;
		c->frames[(c->head + c->count) % BB_QUEUE] = {};
		return f;
	}
	return f;
}

static uint32_t
bb_qmux_channel(uint32_t qmux)
{
	return qmux == 0 ? BBB_QMUX1 : BBB_QMUX2;
}

/* ------------------------------------------------------------------ QMUX from the host (bb_lock held) */

static uint64_t
bb_find_server(void *context, uint32_t service, uint32_t *node, uint32_t *port)
{
	(void)context;
	return annibale_qrtr_mpss_server_find(service, node, port);
}

static uint64_t
bb_find_loc(void *context, uint32_t service, uint32_t *node, uint32_t *port)
{
	(void)context;
	return service == BBQ_SERVICE_LOC ? annibale_qrtr_mpss_server_find(service, node, port) : 0u;
}

/* Per-boot aggregate route evidence. Under bb_lock; no subscriber/slot/CID,
 * payload, number, address or message content is retained or exposed. */
static const uint8_t bb_tel_services[] = { 0x05u, 0x09u, 0x12u, 0x14u, 0x21u, 0x28u };
static struct bb_tel_route {
	uint32_t alloc_req, alloc_ack, alloc_refused, alloc_drop;
	uint32_t req_queued, send_try, send_ok;
	uint32_t rx_resp, rx_ind, resp_queued, ind_queued;
	uint32_t timeout_ack, timeout_drop, late_queued, reuse_block, late_suppressed;
} bb_tel_routes[sizeof(bb_tel_services)];
static uint32_t bb_imsa_requests[4]; /* Existing 0x20, 0x21, 0x22, 0x33 requests queued. */
static uint32_t bb_ctl_version_requests;

static struct bb_tel_route *
bb_tel_stats(uint8_t service)
{
	if (!annibale_platform_is_waffle()) return NULL;
	for (unsigned i = 0; i < sizeof(bb_tel_services); i++) {
		if (service == bb_tel_services[i]) return &bb_tel_routes[i];
	}
	return NULL;
}

/*
 * These per-client standard QMI services do not rewrite message or transaction IDs
 * or update local WDS/NAS/UIM state on admission. A local failure BEFORE sending
 * must not be mistaken for modem silence or a real unsupported-service reply.
 * Do not use this for a request which may already have reached the modem.
 */
static bool
bb_telephony_unsent_error(unsigned slot, uint64_t generation, uint8_t service, uint8_t cid,
    const uint8_t *sdu, uint32_t len, void *owner = NULL)
{
	if (bb_tel_stats(service) == NULL) return false;
	if (!bbq_queued_client_current(&bb_qmux, slot, generation) ||
	    bb_qmux.client[slot].service != service || bb_qmux.client[slot].cid != cid ||
	    len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST || BBQ_SDU_HDR + bbq_rd16(sdu + 5) != len) {
		return false;
	}
	uint32_t n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), bbq_rd16(sdu + 3),
	    service, cid, BBQ_ERR_INTERNAL, NULL, 0, bb_out, sizeof(bb_out));
	return n != 0 && bb_push(bb_qmux_channel(bb_qmux.client[slot].channel), bb_out, n, (int)slot, owner);
}

static bool
bb_queue_tx(const struct bbq_result &r, const uint8_t *sdu)
{
	uint8_t *copy = static_cast<uint8_t *>(IOMallocData(r.len));

	if (copy == NULL || bb_tx_count == BB_TX) {
		if (copy != NULL) {
			IOFreeData(copy, r.len);
		}
		bb_tx_dropped++;
		return false;
	}
	memcpy(copy, sdu, r.len);
	bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = {
		(uint32_t)r.slot, r.node, r.port, r.len, 0, r.cid, r.service,
		(int8_t)bbq_client_mux_index(&bb_qmux.client[r.slot]), bb_qmux.client[r.slot].generation, copy,
	};
	annibale_modem_kick();
	return true;
}

/*
 * BSP (0xe2) requests that make CommCenter reset the baseband when refused, answered the way the Coachz bridge does
 * (Trogdor-ipadOS, BSD-2-Clause, baseband/coachz_bb_data.h), with 23G90's activation layout (annibale_bb_activation.h): ChipInfo
 * 0xb001 gives the chip id and serial the BHI registers report; ActivationRegister 0xb00c is acknowledged and followed by an
 * activation indication, sent again when CommCenter's own reads of slot one's ICCID and IMSI come back; SetConfig 0xe00d is taken;
 * SendFile 0xa000 segments are acknowledged with the next segment number (TLV 0x40), and FileTransferStatus 0xa001 follows the
 * last one. The carrier files are Apple's; this modem keeps its own configuration, so they are dropped.
 */
static uint32_t
bb_tlv(uint8_t *out, uint8_t type, const uint8_t *value, uint32_t len)
{
	out[0] = type;
	bbq_wr16(out + 1, len);
	memcpy(out + 3, value, len);
	return 3u + len;
}

/* The client that registered for the activation indication, and slot one's ICCID and IMSI as the card gave them (bb_lock held). */

static struct {
	bool extended;                          /* bb_sim_activation=1: the 23G90 additions (annibale_bb_activation.h) */
	bool registered, iccid_known, imsi_known;
	bool iccid2_known, imsi2_known;
	uint8_t channel, cid;
	uint8_t iccid[BBA_ICCID_BYTES], imsi[BBA_IMSI_BYTES];
	uint8_t iccid2[BBA_ICCID_BYTES], imsi2[BBA_IMSI_BYTES];
	uint32_t sent;
} bb_act;

/* CommCenter's EF_ICCID and EF_IMSI reads in flight: the asking client and transaction, so the answer can be told apart. */
static struct {
	uint8_t used, qmux, cid, sim_slot;
	uint16_t txn, file;
} bb_sim_reads[16];
static uint32_t bb_sim_next;
static bool bb_usage_arm_sub1(const char *reason);
static void bb_usage_clear_sub1_ok(void);

static void
bb_activation_indicate(void)
{
	uint8_t status[128];
	uint32_t st, n;

	if (!bb_act.registered) {
		return;
	}
	if (annibale_platform_is_waffle() && bb_act.extended) {
		st = bba_activation_dsds(status, sizeof(status),
		    bb_act.iccid_known ? bb_act.iccid : BBQ_NULL,
		    bb_act.imsi_known ? bb_act.imsi : BBQ_NULL,
		    bb_act.iccid2_known ? bb_act.iccid2 : BBQ_NULL,
		    bb_act.imsi2_known ? bb_act.imsi2 : BBQ_NULL);
	} else {
		st = bba_activation(status, sizeof(status), bb_act.extended, bb_act.iccid_known ? bb_act.iccid : BBQ_NULL,
		    bb_act.imsi_known ? bb_act.imsi : BBQ_NULL);
	}
	n = bbq_service_message(BBQ_INDICATION, 0, BBA_ACTIVATION_REGISTER, BBA_SVC_BSP, bb_act.cid, 0, status, st, bb_out,
	    sizeof(bb_out));
	if (st != 0 && n != 0) {
		bb_push(bb_act.channel, bb_out, n);
		if (bb_act.sent++ < 12u) {
			if (annibale_platform_is_waffle() && bb_act.extended) {
				IOLog("annibale-bb: activation indication sent: DSDS+NR, slot1 iccid=%d imsi=%d, slot2 iccid=%d imsi=%d\n",
				    bb_act.iccid_known, bb_act.imsi_known, bb_act.iccid2_known, bb_act.imsi2_known);
			} else {
				IOLog("annibale-bb: activation indication sent: activated%s, slot one ICCID %s, IMSI %s\n",
				    bb_act.extended ? " with the 23G90 additions" : "", bb_act.iccid_known ? "included" : "not read yet",
				    bb_act.imsi_known ? "included" : "not read yet");
			}
		}
	}
}

/* A request the bridge forwards: an EF_ICCID or EF_IMSI read is remembered. */
static void
bb_sim_request(uint32_t qmux, const struct bbq_result &r, const uint8_t *sdu)
{
	uint8_t sim_slot = 0u;
	uint32_t file = 0u;

	if (bb_act.extended && r.service == BBA_SVC_UIM) {
		if (annibale_platform_is_waffle()) {
			file = bba_uim_read_file_slot(sdu, r.len, &sim_slot);
		} else {
			file = bba_uim_read_file(sdu, r.len);
		}
	}
	if (file == BBA_EF_ICCID || file == BBA_EF_IMSI) {
		bb_sim_reads[bb_sim_next++ % 16u] = { 1, (uint8_t)qmux, (uint8_t)r.cid, sim_slot,
		    (uint16_t)bbq_rd16(sdu + 1), (uint16_t)file };
	}
}

/* An answer or card-status indication from UIM: update slot ICCID/IMSI (or clear on removal) and re-indicate on change. */
static void
bb_sim_answer(const struct bbq_result &r, const uint8_t *sdu, uint32_t n)
{
	if (r.service != BBA_SVC_UIM || n < BBQ_SDU_HDR) {
		return;
	}
	if (annibale_platform_is_waffle() && sdu[0] == BBQ_INDICATION) {
		uint32_t absent = bb_act.extended ? bba_uim_absent_slots(sdu, n) : 0u;
		if (!absent) {
			return;
		}
		for (auto &pending : bb_sim_reads) {
			if (pending.used && (absent & (1u << pending.sim_slot))) {
				pending.used = 0;
			}
		}
		bool changed = false;
		if ((absent & 1u) != 0 && (bb_act.iccid_known || bb_act.imsi_known)) {
			bb_act.iccid_known = false;
			bb_act.imsi_known = false;
			memset(bb_act.iccid, 0, sizeof(bb_act.iccid));
			memset(bb_act.imsi, 0, sizeof(bb_act.imsi));
			changed = true;
		}
		if ((absent & 2u) != 0 && (bb_act.iccid2_known || bb_act.imsi2_known)) {
			bb_act.iccid2_known = false;
			bb_act.imsi2_known = false;
			memset(bb_act.iccid2, 0, sizeof(bb_act.iccid2));
			memset(bb_act.imsi2, 0, sizeof(bb_act.imsi2));
			bb_usage_clear_sub1_ok();
			changed = true;
		}
		if (changed) {
			bb_activation_indicate();
		}
		return;
	}
	if (sdu[0] != BBQ_RESPONSE) {
		return;
	}
	for (auto &q : bb_sim_reads) {
		uint8_t ef[16], value[BBA_ICCID_BYTES];
		bool iccid = q.file == BBA_EF_ICCID;

		if (!q.used || q.qmux != r.channel || q.cid != r.cid || q.txn != bbq_rd16(sdu + 1)) {
			continue;
		}
		q.used = 0;
		uint32_t len = bba_uim_read_content(sdu, n, ef, sizeof(ef));
		if (iccid ? !bba_iccid_from_ef(ef, len, value) : !bba_imsi_from_ef(ef, len, value)) {
			return;
		}
		uint8_t *have = (q.sim_slot == 1u)
		    ? (iccid ? bb_act.iccid2 : bb_act.imsi2)
		    : (iccid ? bb_act.iccid : bb_act.imsi);
		bool *known = (q.sim_slot == 1u)
		    ? (iccid ? &bb_act.iccid2_known : &bb_act.imsi2_known)
		    : (iccid ? &bb_act.iccid_known : &bb_act.imsi_known);
		uint32_t size = iccid ? BBA_ICCID_BYTES : BBA_IMSI_BYTES;
		if (*known && memcmp(value, have, size) == 0) {
			return;
		}
		memcpy(have, value, size);
		*known = true;
		bb_activation_indicate();
		if (annibale_platform_is_waffle() && q.sim_slot == 1u) {
			bb_usage_arm_sub1(iccid ? "Slot 2 ICCID" : "Slot 2 IMSI");
		}
		return;
	}
}

static bool
bb_bsp(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	uint8_t tlvs[32], status[32];
	uint32_t t = 0, st = 0, indication = 0, n;
	const uint8_t *v = BBQ_NULL;

	if (r.service != BBA_SVC_BSP || r.len < BBQ_SDU_HDR) {
		return false;
	}
	switch (r.message) {
	case BBA_CHIP_INFO:
		t = bba_chip_info(tlvs, sizeof(tlvs), bb_act.extended, BBB_MAV25_CHIP_ID, BBB_SERIAL);
		break;
	case BBA_ACTIVATION_REGISTER:
		/* Answered below with no TLV; the indication goes after the answer. */
		break;
	case 0xe00du:
		break;
	case 0xe009u:
	case 0xe014u:
	case 0xe018u:
	case 0x8801u:
	case 0x8802u:
	case 0xe00fu:
	case 0xe029u:
		if (!annibale_platform_is_waffle()) {
			return false;
		}
		break;
	case 0xa000u: {
		uint32_t len = bbq_rd16(sdu + 5), off = BBQ_SDU_HDR;
		uint8_t subscription = 1;
		while (off + 3u <= BBQ_SDU_HDR + len && off + 3u <= r.len) {
			uint32_t size = bbq_rd16(sdu + off + 1);
			if (sdu[off] == 0x01 && size >= 6u && off + 3u + size <= r.len) {
				v = sdu + off + 3u;
			} else if (annibale_platform_is_waffle() && sdu[off] == 0x10 && size == 1u && off + 3u + size <= r.len) {
				subscription = sdu[off + 3u];
			}
			off += 3u + size;
		}
		if (v == BBQ_NULL || bbq_rd16(v + 4) == 0 || bbq_rd16(v + 2) >= bbq_rd16(v + 4)) {
			return false;
		}
		const uint8_t next[2] = { (uint8_t)(bbq_rd16(v + 2) + 1u), (uint8_t)((bbq_rd16(v + 2) + 1u) >> 8) };
		t = bb_tlv(tlvs, 0x40, next, 2);
		if (bbq_rd16(v + 2) + 1u == bbq_rd16(v + 4)) {
			const uint8_t done[2] = { v[0], 0 };
			st = bb_tlv(status, 0x01, done, 2);
			st += bb_tlv(status + st, 0x10, &subscription, 1);
			indication = 0xa001u;
		}
		break;
	}
	default:
		return false;
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), r.message, r.service, r.cid, 0, tlvs, t, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (indication != 0) {
		n = bbq_service_message(BBQ_INDICATION, 0, indication, r.service, r.cid, 0, status, st, bb_out, sizeof(bb_out));
		if (n != 0) {
			bb_push(channel, bb_out, n);
		}
	}
	if (r.message == BBA_ACTIVATION_REGISTER) {
		bb_act.registered = true;
		bb_act.channel = (uint8_t)channel;
		bb_act.cid = (uint8_t)r.cid;
		bb_activation_indicate();
	}
	bb_bsp_answers++;
	bb_bsp_last = r.message;
	IOLog("annibale-bb: BSP message 0x%x answered\n", r.message);
	return true;
}

#include "AnnibaleBasebandPolicy.inc"
#include "AnnibaleBasebandPds.inc"

/* Waffle WDS Start consecutive-error IOLog rate-limiting state (bb_lock held). */
static struct {
	uint32_t consec_err;
	uint32_t cer_logged;
	uint32_t last_err;
	uint8_t last_req_mux, last_req_profile, last_req_reg, last_req_rat;
	bool last_req_valid;
	uint32_t reconcile_fail_consec;
	uint8_t last_rec_mux, last_rec_ip_ver;
	bool last_rec_valid;
} bb_wds_start_log;

/*
 * Waffle host-side virtual baseband reset (BBB_SEL_RESET / BBB_SEL_POWERCYCLE / BBQ_CTL_SYNC on qmux1):
 * CommCenter tears down its QMI session without restarting physical SM8650 MPSS. Release all open
 * QMUX clients across both channels, force both shared NAS QRTR ports closed & reopened on the next
 * poll, clear per-sub registration/IMS/usage caches, and arm a one-shot DMS SetOperatingMode(0=ONLINE)
 * recovery on the worker thread if MPSS may be in LPM. Caller holds bb_lock.
 */
static void
bb_waffle_host_reset_locked(bool arm_dms_online, const char *reason)
{
	if (!annibale_platform_is_waffle()) {
		return;
	}
	bb_recent_dump();
	for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
		if (bb_qmux.client[i].state == BBQ_OPEN) {
			bbq_release(&bb_qmux, i);
		}
	}
	for (unsigned m = 0; m < BBQ_MUX_SERVICES; m++) {
		if (bb_mpss_stops != 0u || bb_mux_port[m] == NULL) {
			bb_qmux.mux[m].reopen = 1u;
		}
		bb_nas_port_state_reset(m);
	}
	memset(bb_serving, 0, sizeof(bb_serving));
	bb_waffle_ims_ind_mask[0] = 0u;
	bb_waffle_ims_ind_mask[1] = 0u;
	memset(bb_imsa_last, 0, sizeof(bb_imsa_last));
	bb_act.registered = false;
	memset(bb_sim_reads, 0, sizeof(bb_sim_reads));
	memset(bb_pending, 0, sizeof(bb_pending));
	memset(bb_waffle_primary_cdma, 0, sizeof(bb_waffle_primary_cdma));
	memset(bb_waffle_dms_sub, 0, sizeof(bb_waffle_dms_sub));
	memset(bb_nas_cell_trans, 0, sizeof(bb_nas_cell_trans));
	bb_nas_cell_trans_order = 0u;
	memset(bb_cell_trans_last, 0, sizeof(bb_cell_trans_last));
	memset(&bb_wds_start_log, 0, sizeof(bb_wds_start_log));
	for (unsigned i = 0; i < 2u; i++) {
		bb_usage[i].want = false;
		bb_usage[i].close = true;
		bb_usage[i].node = 0u;
		bb_usage[i].port = 0u;
		bb_usage[i].send_tries = 0u;
		bb_usage[i].qmi_retries = 0u;
		bb_usage[i].retry_after = 0u;
	}
	bb_usage_sub1_rearm_next = 0u;
	bb_waffle_sub1_usage_ok = false;
	bb_waffle_dms_online_req = false;
	bb_pds_reconcile_reset();
	(void)arm_dms_online;
	bool recover = bb_dms_mode != 0;
	if (recover) {
		bb_waffle_dms_recover.want = true;
		bb_waffle_dms_recover.tries = 0u;
		bb_waffle_dms_recover.retry_after = 0u;
	}
	annibale_modem_kick();
	IOLog("annibale-bb: waffle host reset (%s): clients released, dms_mode=%d recover_online=%d\n",
	    reason, bb_dms_mode, recover ? 1 : 0);
}

/* Apple's other private messages: each (service, message) is logged once and answered unsupported. */
static void
bb_private(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	uint32_t key = (uint32_t)r.service << 16 | r.message, n;
	bool seen = false;

	if (bb_bsp(channel, r, sdu)) {
		return;
	}
	/* Apple private AUDIO (0xe1) NotifyIpVersion (0x0038): AVCRTPStackController treats non-zero as RTPManager::stackError. */
	if (r.service == 0xe1u && r.message == 0x0038u) {
		n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), r.message, r.service, r.cid, 0u, NULL, 0, bb_out, sizeof(bb_out));
		if (n != 0) {
			bb_push(channel, bb_out, n);
		}
		return;
	}
	bb_private_unsupported++;
	for (uint32_t i = 0; i < bb_private_count && !seen; i++) {
		seen = bb_private_seen[i] == key;
	}
	if (!seen) {
		if (bb_private_count < 64u) {
			bb_private_seen[bb_private_count++] = key;
		}
		IOLog("annibale-bb: private service 0x%x message 0x%x (%u bytes) answered not supported\n", r.service, r.message, r.len);
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), r.message, r.service, r.cid, BBQ_ERR_NOT_SUPPORTED, NULL, 0,
	    bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
}

static void
bb_host_qmux(uint32_t channel, const uint8_t *data, uint32_t len, void *owner = NULL)
{
	uint32_t qmux = channel == BBB_QMUX1 ? 0u : 1u;
	struct bbq_result r;

	if (len >= BBQ_HDR && data[4] == 0 && data[0] == BBQ_IF_TYPE && bbq_rd16(data + 1) + 1u == len &&
	    len >= BBQ_HDR + BBQ_CTL_HDR && data[BBQ_HDR] == BBQ_REQUEST && bbq_rd16(data + BBQ_HDR + 2) == BBQ_CTL_RELEASE_CLIENT_ID) {
		uint32_t ctlen = bbq_rd16(data + BBQ_HDR + 4);
		if (ctlen <= len - (BBQ_HDR + BBQ_CTL_HDR)) {
			uint32_t vl = 0;
			const uint8_t *v = bbq_tlv(data + BBQ_HDR + BBQ_CTL_HDR, ctlen, 0x01, &vl);
			if (v != NULL && vl >= 2u) {
				int slot = bbq_find_client(&bb_qmux, qmux, v[0], v[1]);
				if (slot >= 0 && bb_qmux.client[slot].pds_proxy && bb_qmux.client[slot].owner != (uint64_t)(uintptr_t)owner) {
					bb_qmux.dropped++;
					return;
				}
			}
		}
	}
	bool waffle_sync_active = false;
	if (annibale_platform_is_waffle() && qmux == 0u && len >= BBQ_HDR + BBQ_CTL_HDR &&
	    data[0] == BBQ_IF_TYPE && data[4] == 0 && data[BBQ_HDR] == BBQ_REQUEST &&
	    bbq_rd16(data + BBQ_HDR + 2) == BBQ_CTL_SYNC) {
		for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
			if (bb_qmux.client[i].state == BBQ_OPEN) {
				waffle_sync_active = true;
				break;
			}
		}
		if (!waffle_sync_active && (bb_nas_port_bound[0] != 0u || bb_nas_port_bound[1] != 0u ||
		    bb_serving[0].known || bb_serving[1].known || bb_act.registered ||
		    (bb_mux_port[0] != NULL && bb_qmux.mux[0].reopen == 0u) ||
		    (bb_mux_port[1] != NULL && bb_qmux.mux[1].reopen == 0u))) {
			waffle_sync_active = true;
		}
	}
	r = bbq_host(&bb_qmux, qmux, data, len, bb_out, sizeof(bb_out));

	if (len >= BBQ_HDR) {
		bb_trace("host", qmux + 1u, data[4], data[5], data + BBQ_HDR, len - BBQ_HDR);
	}
	switch (r.action) {
	case BBQ_REPLY: {
		const bool allocate = data[4] == 0 && r.message == BBQ_CTL_GET_CLIENT_ID;
		const bool new_client = allocate && r.slot >= 0 && r.slot < (int)BBQ_MAX_CLIENTS;
		struct bb_tel_route *route = allocate ? bb_tel_stats(r.service) : NULL;
		if (data[4] == 0 && r.message == 0x0021u && annibale_platform_is_waffle()) {
			bb_ctl_version_requests++; /* observe, do not change the existing CTL policy */
		}
		if (new_client) {
			bb_qmux.client[r.slot].owner = (uint64_t)(uintptr_t)owner;
			if (bb_qmux.client[r.slot].pds_proxy) {
				bb_qmux.client[r.slot].pds_service = 1;
			}
		}
		if (data[4] == 0 && bb_trace_lines < BB_TRACE_BUDGET) {
			bb_trace_lines++;
			IOLog("annibale-bb: ctl ch %u msg 0x%x service 0x%x cid %u slot %d\n", qmux + 1u, r.message, r.service, r.cid, r.slot);
		}
		if (data[4] != 0 && bb_refused++ < 64u) {
			if (r.service == BBQ_SERVICE_WDS && r.message == 0x5566u && len >= BBQ_HDR + BBQ_SDU_HDR) {
				uint32_t tlen = len - (BBQ_HDR + BBQ_SDU_HDR);
				const uint8_t *tv = data + BBQ_HDR + BBQ_SDU_HDR;
				IOLog("annibale-bb: WDS 0x5566 CellularDataStatus cid=%u tlen=%u b=%02x %02x %02x %02x\n",
				    r.cid, tlen,
				    tlen > 0 ? tv[0] : 0, tlen > 1 ? tv[1] : 0,
				    tlen > 2 ? tv[2] : 0, tlen > 3 ? tv[3] : 0);
			}
			IOLog("annibale-bb: svc 0x%x msg 0x%x from cid %u answered locally\n", r.service, r.message, r.cid);
		}
		const bool queued = bb_push(channel, bb_out, r.len, -1, owner);
		if (route != NULL) {
			route->alloc_req++;
			if (!new_client) route->alloc_refused++;
			else if (queued) route->alloc_ack++;
			else route->alloc_drop++;
		}
		if (!queued && new_client && annibale_platform_is_waffle()) {
			/* Allocation and enqueue held the same lock. This new ID has
			 * never entered a host frame and cannot yet have a modem port.
			 * Existing allocations, including already-queued ACKs, are untouched. */
			bbq_slot_free(&bb_qmux, (unsigned)r.slot);
		}
		if (annibale_platform_is_waffle() && data[4] == 0 && r.message == BBQ_CTL_SYNC && qmux == 0u &&
		    waffle_sync_active) {
			bb_waffle_host_reset_locked(false, "BBQ_CTL_SYNC");
		}
		break;
	}
	case BBQ_FORWARD: {
		int8_t nas_bind_sub = -1;
		bool nas_cell_added = false;
		if (bb_pdc_local(channel, r, data + BBQ_HDR) || bb_coex_local(channel, r, data + BBQ_HDR) ||
		    bb_nas_sub_local(channel, r, data + BBQ_HDR, &nas_bind_sub, &nas_cell_added) ||
		    bb_waffle_std_local(channel, r, data + BBQ_HDR)) {
			break;
		}
		bb_sim_request(qmux, r, data + BBQ_HDR);
		const uint8_t *tx_sdu = (r.rewritten ? bb_out : data) + BBQ_HDR;
		if (r.slot >= 0 && !r.rewritten &&
		    bb_telephony_reuse_blocked((unsigned)r.slot, bb_qmux.client[r.slot].generation,
		    r.service, r.cid, tx_sdu, r.len, owner)) break;
		if (bb_queue_tx(r, tx_sdu)) {
			struct bb_tel_route *route = bb_tel_stats(r.service);
			if (route != NULL) {
				route->req_queued++;
				if (r.service == BB_IMSA_SERVICE) {
					if (r.message >= 0x0020u && r.message <= 0x0022u) bb_imsa_requests[r.message - 0x0020u]++;
					if (r.message == 0x0033u) bb_imsa_requests[3]++;
				}
			}
			bb_waffle_dms_track_sub(r, data + BBQ_HDR);
		} else if (annibale_platform_is_waffle() && r.service == 0x03u) {
			if (nas_bind_sub >= 0) {
				bb_nas_port_bind_failed((uint8_t)nas_bind_sub);
			}
			if (nas_cell_added && r.slot >= 0) {
				bb_nas_cell_trans_clear((uint32_t)r.slot, bb_qmux.client[r.slot].generation,
				    (uint16_t)bbq_rd16(tx_sdu + 1));
			}
		} else if (r.slot >= 0 && !r.rewritten) {
			bb_telephony_unsent_error((unsigned)r.slot, bb_qmux.client[r.slot].generation,
			    r.service, r.cid, data + BBQ_HDR, len - BBQ_HDR, owner);
		}
		break;
	}
	case BBQ_PRIVATE:
		bb_private(channel, r, data + BBQ_HDR);
		break;
	case BBQ_PDS:
		if (bb_pds_request(channel, r, data + BBQ_HDR, (uint64_t)(uintptr_t)owner) == BB_PDS_REJECT) {
			bb_qmux.dropped++;
		}
		break;
	case BBQ_DROP:
		break;
	}
}

/* The sahara device side: on the first open of an exchange, reset and queue Hello; the host's first posted read completes with it (bb_lock held). */
static void
bb_sahara_open(uint32_t channel)
{
	if (channel != BBB_SAHARA) {
		return;
	}
	/* BBUpdater can reopen after abandoning a transfer with a reply still queued. */
	while (bb_ch[channel].count != 0) {
		bb_frame stale = bb_pop(channel);
		IOFreeData(stale.data, stale.len);
	}
	bbs_init(&bb_sahara);
	uint32_t n = bbs_hello(bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
		bb_sahara.state = BBS_WAIT_HELLO_RESP;
	}
}

/* One write from the host on a channel, after its bytes were copied in. */
static bool
bb_host_write(uint32_t channel, const uint8_t *data, uint32_t len, void *owner)
{
	bb_channel *c = &bb_ch[channel];
	bool completed = false;

	c->frames_in++;
	c->bytes_in += len;
	if (channel == BBB_QMUX1 || channel == BBB_QMUX2) {
		bb_host_qmux(channel, data, len, owner);
		return false;
	}
	if (channel == BBB_SAHARA) {
		enum bbs_state previous = bb_sahara.state;
		struct bbs_result r = bbs_host_write(&bb_sahara, data, len, bb_out, sizeof(bb_out));
		if (r.action == BBS_SEND) {
			bb_push(channel, bb_out, r.len);
		}
		completed = previous != BBS_COMPLETE && bb_sahara.state == BBS_COMPLETE;
	}
	/* The other channels have no device side yet. SAHARA packets start with command and length words; their first writes are logged. */
	if (c->frames_in <= 16u) {
		IOLog("annibale-bb: %s write %u: %u bytes, words 0x%x 0x%x\n", bbb_channels[channel].name, c->frames_in, len,
		    len >= 4 ? (uint32_t)(data[0] | data[1] << 8 | data[2] << 16 | (uint32_t)data[3] << 24) : 0u,
		    len >= 8 ? (uint32_t)(data[4] | data[5] << 8 | data[6] << 16 | (uint32_t)data[7] << 24) : 0u);
	}
	return completed;
}

/* The user client that owns a local service is going away (bb_lock held). */
static void
bb_owner_closed(uint32_t channel, void *owner)
{
	bb_channel *c = &bb_ch[channel];

	for (uint32_t i = 0; i < c->count;) {
		uint32_t at = (c->head + i) % BB_QUEUE;
		if (c->frames[at].owner != owner) {
			i++;
			continue;
		}
		IOFreeData(c->frames[at].data, c->frames[at].len);
		for (uint32_t j = i + 1; j < c->count; j++) {
			c->frames[(c->head + j - 1u) % BB_QUEUE] = c->frames[(c->head + j) % BB_QUEUE];
		}
		c->count--;
		c->frames[(c->head + c->count) % BB_QUEUE] = {};
	}
	if (channel == BBB_QMUX1 || channel == BBB_QMUX2) {
		uint32_t qmux = channel == BBB_QMUX1 ? 0u : 1u;
		for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
			struct bbq_client *client = &bb_qmux.client[i];
			if (client->state == BBQ_OPEN && client->pds_proxy && client->channel == qmux &&
			    client->owner == (uint64_t)(uintptr_t)owner) {
				bbq_release(&bb_qmux, i);
			}
		}
	}
}

static int bb_wds_format_status(void);
static void bb_wds_reconcile(const struct bbq_result *r, const uint8_t *sdu, uint32_t n);
static void bb_wds_modem_reset(void);

/* ------------------------------------------------------------------ the modem side (the worker thread) */

static void bb_wds_format_step(void);

/* Called only for a successfully routed message under bb_lock.
 * The observer accepts statuses already received by existing IMSA clients;
 * it never sends new QMI requests or alters the original message. */
static void
bb_imsa_record(const struct bbq_result &r, const uint8_t *sdu, uint32_t len)
{
	if (!annibale_platform_is_waffle() || r.service != BB_IMSA_SERVICE ||
	    r.slot < 0 || (unsigned)r.slot >= BBQ_MAX_CLIENTS) return;
	struct bb_imsa_observation o;
	enum bb_imsa_outcome outcome = bb_imsa_observe(sdu, len, &o);
	if (outcome == BB_IMSA_INVALID) {
		bb_imsa_invalid++;
		return;
	}
	if (outcome == BB_IMSA_IGNORED) return;
	if (outcome == BB_IMSA_ERROR) bb_imsa_errors++;
	else bb_imsa_observed++;
	struct bb_imsa_witness *w = &bb_imsa_last[o.kind];
	w->value = o;
	w->slot = r.slot;
	w->generation = bb_qmux.client[r.slot].generation;
	w->at = mach_absolute_time();
}

static void
bb_qrtr_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	unsigned slot = (unsigned)((uintptr_t)context - 1u);
	const uint8_t *sdu = static_cast<const uint8_t *>(data);
	struct bbq_result r;

	if (length > BB_FRAME_MAX - BBQ_HDR || bb_lock == NULL) {
		return;
	}
	IOLockLock(bb_lock);
	r = bbq_modem(&bb_qmux, slot, node, port, sdu, (uint32_t)length, bb_out, sizeof(bb_out));
	struct bb_tel_route *route = r.action == BBQ_REPLY ? bb_tel_stats(r.service) : NULL;
	struct bb_pending *late_delivery = NULL;
	if (route != NULL) {
		if (sdu[0] == BBQ_RESPONSE) route->rx_resp++;
		else if (sdu[0] == BBQ_INDICATION) route->rx_ind++;
	}
	if (r.action == BBQ_REPLY && length >= BBQ_SDU_HDR && sdu[0] == BBQ_RESPONSE &&
	    bb_pending_answered(r.slot, bbq_rd16(sdu + 1), r.message, r.service, -1, 0, &late_delivery)) {
		r.action = BBQ_DROP;
	}
	if (r.action == BBQ_REPLY) {
		bb_imsa_record(r, sdu, (uint32_t)length);
		bb_waffle_dms_filter_ids(&r, bb_out, sizeof(bb_out));
		bb_waffle_dms_online_reply(r, sdu, (uint32_t)length);
		if (r.service == BBQ_SERVICE_WDS && sdu[0] == BBQ_RESPONSE &&
		    bbq_rd16(sdu + 3) == BBQ_WDS_START_NETWORK) {
			uint32_t result = 0, error = 0;
			int valid = bbq_wds_result(sdu, (uint32_t)length, &result, &error);
			if (annibale_platform_is_waffle()) {
				bool is_err = !valid || result != 0u || error != 0u;
				if (!is_err) {
					uint32_t prev_err = bb_wds_start_log.consec_err;
					bb_wds_start_log.consec_err = 0u;
					bb_wds_start_log.last_err = 0u;
					bb_wds_start_log.reconcile_fail_consec = 0u;
					if (prev_err > 0u) {
						IOLog("annibale-bb: WDS Start reply cid=%u txn=%u valid=%d result=%u error=%u events=%#x (recovered after %u errs)\n",
						    r.cid, bbq_rd16(sdu + 1), valid, result, error, r.wds_event, prev_err);
					} else {
						IOLog("annibale-bb: WDS Start reply cid=%u txn=%u valid=%d result=%u error=%u events=%#x\n",
						    r.cid, bbq_rd16(sdu + 1), valid, result, error, r.wds_event);
					}
				} else {
					uint32_t nerr = ++bb_wds_start_log.consec_err;
					bool err_changed = (nerr == 1u) || (error != bb_wds_start_log.last_err);
					bb_wds_start_log.last_err = error;
					if (nerr <= 32u || (nerr % 128u) == 0u || err_changed) {
						if (bb_wds_start_log.cer_logged < 8u && length >= BBQ_SDU_HDR) {
							uint32_t tlen = bbq_rd16(sdu + 5);
							uint32_t avail = (BBQ_SDU_HDR + tlen <= (uint32_t)length) ? tlen : ((uint32_t)length - BBQ_SDU_HDR);
							uint32_t cer_len = 0u, vcer_len = 0u;
							const uint8_t *cer = bbq_tlv(sdu + BBQ_SDU_HDR, avail, 0x10u, &cer_len);
							const uint8_t *vcer = bbq_tlv(sdu + BBQ_SDU_HDR, avail, 0x11u, &vcer_len);
							uint32_t cer_code = (cer != NULL && cer_len == 2u) ? bbq_rd16(cer) : 0u;
							uint32_t vtype = (vcer != NULL && vcer_len == 4u) ? bbq_rd16(vcer) : 0u;
							uint32_t vreason = (vcer != NULL && vcer_len == 4u) ? bbq_rd16(vcer + 2u) : 0u;
							bb_wds_start_log.cer_logged++;
							IOLog("annibale-bb: WDS Start reply cid=%u txn=%u valid=%d result=%u error=%u events=%#x cer=%u vcer=%u:%u (err#%u)\n",
							    r.cid, bbq_rd16(sdu + 1), valid, result, error, r.wds_event, cer_code, vtype, vreason, nerr);
						} else {
							IOLog("annibale-bb: WDS Start reply cid=%u txn=%u valid=%d result=%u error=%u events=%#x (err#%u)\n",
							    r.cid, bbq_rd16(sdu + 1), valid, result, error, r.wds_event, nerr);
						}
					}
				}
			} else {
				IOLog("annibale-bb: WDS Start reply cid=%u txn=%u valid=%d result=%u error=%u events=%#x\n",
				    r.cid, bbq_rd16(sdu + 1), valid, result, error, r.wds_event);
			}
		}
		bb_trace("modem", r.channel + 1u, r.service, r.cid, bb_out + BBQ_HDR, r.len - BBQ_HDR);
		const bool queued = bb_push(bb_qmux_channel(r.channel), bb_out, r.len, r.slot);
		if (route != NULL && queued) {
			if (sdu[0] == BBQ_RESPONSE) route->resp_queued++;
			else if (sdu[0] == BBQ_INDICATION) route->ind_queued++;
			if (late_delivery != NULL) {
				late_delivery->late_state = BB_LATE_RESOLVED;
				route->late_queued++;
			}
		}
		bb_sim_answer(r, sdu, (uint32_t)length);
		if (annibale_platform_is_waffle() &&
		    (r.wds_event & (BBQ_WDS_EVT_START_OK | BBQ_WDS_EVT_DOWN)) != 0u) {
			bb_waffle_refresh_ims_ind();
		}
	}
	IOLockUnlock(bb_lock);
	if (r.action == BBQ_REPLY && r.wds_event != 0) {
		bb_wds_reconcile(&r, sdu, (uint32_t)length);
	}
}

/*
 * A message on the shared port of table entry `context` - 1: a response for the client that asked, an indication for all.
 * An indication is traced once, under its first client: one line per copy would spend the trace budget some 19 times faster.
 */
/*
 * Waffle SM8650 NAS 0x0074 IND (TLV 0x01) and NAS 0x0073 RESP (TLV 0x10) SMS restoration:
 * Keep SMS bit (0x02) enabled on registered LTE/NR5G subscriptions without spoofing IMS Voice
 * (0x01) when no IMS PDN / SIP stack exists, so CommCenter keeps signal bars up and still routes
 * outgoing voice calls through QMI VOICE Dial (0x0020) CS/EPS fallback.
 */
static void
bb_nas_patch_ims_voice_pref(unsigned sub, struct bbq_result *r, uint8_t *frame, uint32_t room, bool log_once)
{
	static uint32_t logged_patch, logged_synth;
	static uint32_t logged_74_ind[2];

	if (!annibale_platform_is_waffle() || r->len < BBQ_HDR + BBQ_SDU_HDR) {
		return;
	}
	uint8_t *sdu = frame + BBQ_HDR;
	uint32_t len = r->len - BBQ_HDR;
	uint8_t type = sdu[0];
	uint16_t txn = bbq_rd16(sdu + 1);
	uint16_t msg = bbq_rd16(sdu + 3);
	uint16_t tlen = bbq_rd16(sdu + 5);
	uint8_t target_tlv = 0;

	if (type == BBQ_INDICATION && msg == 0x0074u) {
		target_tlv = 0x01u;
	} else if (type == BBQ_RESPONSE && msg == 0x0073u) {
		target_tlv = 0x10u;
	} else {
		return;
	}
	if (BBQ_SDU_HDR + (uint32_t)tlen > len) {
		return;
	}
	uint8_t want_mask = bb_waffle_wds_pdn_up() ? 0x03u : 0x02u;
	uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	if (type == BBQ_RESPONSE && msg == 0x0073u) {
		uint32_t rlen = 0;
		const uint8_t *res = bbq_tlv(tlvs, tlen, 0x02u, &rlen);
		if (res != NULL && rlen == 4u && bbq_rd16(res) != 0u) {
			uint16_t qerr = bbq_rd16(res + 2u);
			if (sub < 2u) {
				uint8_t rat = 0u;
				if ((qerr == 0x0003u || qerr == 0x004au) &&
				    (bb_serving[sub].rat == 0x08u || bb_serving[sub].rat == 0x0cu)) {
					rat = bb_serving[sub].rat;
				} else if (qerr == 0x004au && bb_serving[sub].rat == 0u) {
					rat = 0x0cu;
				}
				if (rat != 0u) {
					uint8_t pref9[9] = { rat, want_mask, 0, 0, 0, 0, 0, 0, 0 };
					uint8_t extra[12];
					uint32_t elen = bb_tlv(extra, 0x10u, pref9, sizeof(pref9));
					uint32_t n = bbq_service_message(BBQ_RESPONSE, txn, msg, 0x03u, r->cid,
					    0, extra, elen, frame, room);
					if (n != 0) {
						r->len = n;
						if (log_once && logged_synth++ < 16u) {
							IOLog("annibale-bb: NAS 0x73 sub=%u err=0x%x synthesized IpPrefInfo (rat=0x%x, mask=0x%02x)\n",
							    sub, qerr, rat, want_mask);
						}
					}
				}
			}
			return;
		}
	}
	uint32_t pos = 0;
	while (pos + 3u <= tlen) {
		uint8_t t = tlvs[pos];
		uint16_t l = bbq_rd16(tlvs + pos + 1u);
		if (pos + 3u + (uint32_t)l > tlen) {
			break;
		}
		if (t == target_tlv && l == 9u) {
			uint8_t *v = tlvs + pos + 3u;
			uint8_t sm = v[0];
			uint32_t m64_lo = bbq_rd32(v + 1u);
			uint64_t m64 = (uint64_t)m64_lo | ((uint64_t)bbq_rd32(v + 5u) << 32);
			if (type == BBQ_INDICATION && msg == 0x0074u && log_once && sub < 2u &&
			    logged_74_ind[sub] < 8u) {
				logged_74_ind[sub]++;
				IOLog("annibale-bb: NAS 0x0074 sub=%u ind tag=0x%02x sm=0x%02x m64_lo=0x%x\n",
				    sub, t, sm, m64_lo);
			}
			if (type == BBQ_INDICATION && msg == 0x0074u && sm == 0x00u && sub < 2u &&
			    bb_serving[sub].reg == 1u &&
			    (bb_serving[sub].rat == 0x08u || bb_serving[sub].rat == 0x0cu)) {
				v[0] = bb_serving[sub].rat;
				v[1] |= want_mask;
				if (log_once && logged_patch < 32u) {
					logged_patch++;
					IOLog("annibale-bb: NAS 0x0074 sub=%u IpPrefInfo NO_SRV->0x%x patched IMS sms (m64=0x%llx -> 0x%02x)\n",
					    sub, v[0], (unsigned long long)m64, v[1]);
				}
			} else if ((sm == 0x08u || sm == 0x0cu) && (m64 & (uint64_t)want_mask) != (uint64_t)want_mask) {
				v[1] |= want_mask;
				if (log_once && logged_patch < 32u) {
					logged_patch++;
					IOLog("annibale-bb: NAS 0x%x sub=%u IpPrefInfo sys_mode=0x%x patched IMS %s (m64=0x%llx -> 0x%02x)\n",
					    msg, sub, sm, (want_mask & 0x01u) ? "Voice|SMS" : "SMS", (unsigned long long)m64, v[1]);
				}
			}
			return;
		}
		pos += 3u + (uint32_t)l;
	}
	if (type == BBQ_INDICATION && msg == 0x0074u && log_once && sub < 2u && logged_74_ind[sub] < 8u) {
		uint8_t first_tag = (tlen >= 3u) ? tlvs[0] : 0u;
		logged_74_ind[sub]++;
		IOLog("annibale-bb: NAS 0x0074 sub=%u ind unmatched first_tag=0x%02x tlen=%u\n",
		    sub, first_tag, tlen);
	}
}

/*
 * Waffle SM8650 NAS GetSysInfo (0x004d) / SysInfoInd (0x004e) VoPS & domain restoration:
 * Upgrade PS_ONLY (2) -> CS_PS (3) and VoPS 0 -> 1 on full-service LTE/NR5G for BOTH
 * sub 0 and sub 1 so CommCenter keeps both signal bars active and permits CS/EPS-fallback
 * outgoing voice dial (QMI VOICE 0x0020).
 */
static uint32_t bb_vops_patched[2];

static void
bb_nas_patch_sys_info_vops(unsigned sub, struct bbq_result *r, uint8_t *frame, uint32_t room, bool log_once,
    uint8_t *full_rat_out)
{
	static uint32_t logged_vops;
	static bool seen_4e_lte_ok[2], seen_4e_nr_ok[2];

	if (full_rat_out != NULL) {
		*full_rat_out = 0u;
	}
	if (!annibale_platform_is_waffle() || r->len < BBQ_HDR + BBQ_SDU_HDR) {
		return;
	}
	uint8_t *sdu = frame + BBQ_HDR;
	uint32_t len = r->len - BBQ_HDR;
	uint8_t type = sdu[0];
	uint16_t msg = bbq_rd16(sdu + 3);
	uint16_t tlen = bbq_rd16(sdu + 5);

	if (!((type == BBQ_RESPONSE && msg == 0x004du) || (type == BBQ_INDICATION && msg == 0x004eu))) {
		return;
	}
	if (BBQ_SDU_HDR + (uint32_t)tlen != len) {
		return;
	}
	uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	if (type == BBQ_RESPONSE) {
		uint32_t rlen = 0u;
		const uint8_t *res = bbq_tlv(tlvs, tlen, 0x02u, &rlen);
		if (res == NULL || rlen != 4u || bbq_rd16(res) != 0u || bbq_rd16(res + 2u) != 0u) {
			return;
		}
	}
	uint8_t nr_srv_tag = (msg == 0x004du) ? 0x4au : 0x4cu;
	uint8_t nr_dom_tag = (msg == 0x004du) ? 0x4bu : 0x4du;
	uint8_t nr_vops_tag = (msg == 0x004du) ? 0x58u : 0x5au;
	bool lte_full = false, nr_full = false;
	uint8_t *vops_lte = NULL, *vops_nr = NULL;
	uint8_t *dom_lte = NULL, *dom_nr = NULL;
	uint32_t pos = 0u;
	while (pos + 3u <= tlen) {
		uint8_t t = tlvs[pos];
		uint16_t l = bbq_rd16(tlvs + pos + 1u);
		if ((uint32_t)l > (uint32_t)tlen - pos - 3u) {
			return;
		}
		uint8_t *v = tlvs + pos + 3u;
		if (t == 0x14u && l >= 1u && v[0] == 2u) {
			lte_full = true;
		} else if (t == nr_srv_tag && l >= 1u && v[0] == 2u) {
			nr_full = true;
		} else if (t == 0x18u && l >= 2u && v[0] != 0u) {
			dom_lte = v + 1u;
		} else if (t == nr_dom_tag && l >= 2u && v[0] != 0u) {
			dom_nr = v + 1u;
		} else if (t == 0x21u && l == 1u) {
			vops_lte = v;
		} else if (t == nr_vops_tag && l == 1u) {
			vops_nr = v;
		}
		pos += 3u + (uint32_t)l;
	}
	if (pos != tlen) {
		return;
	}
	if (lte_full && dom_lte != NULL && *dom_lte == 2u) {
		*dom_lte = 3u;
	}
	if (nr_full && dom_nr != NULL && *dom_nr == 2u) {
		*dom_nr = 3u;
	}
	if (lte_full) {
		if (vops_lte != NULL && *vops_lte == 0u) {
			*vops_lte = 1u;
			if (log_once && sub < 2u) {
				bb_vops_patched[sub]++;
			}
			if (log_once && logged_vops < 32u) {
				logged_vops++;
				IOLog("annibale-bb: waffle NAS 0x%x sub=%u patched LTE VoPS TLV 0x21 0->1\n", msg, sub);
			}
		} else if (vops_lte == NULL && frame[0] == BBQ_IF_TYPE &&
		    r->len + 4u <= room && r->len + 4u <= 0xffffu && (uint32_t)tlen + 4u <= 0xffffu) {
			uint8_t *dst = tlvs + tlen;
			dst[0] = 0x21u;
			dst[1] = 1u;
			dst[2] = 0u;
			dst[3] = 1u;
			tlen = (uint16_t)(tlen + 4u);
			bbq_wr16(sdu + 5, tlen);
			r->len += 4u;
			bbq_wr16(frame + 1, (uint16_t)(r->len - 1u));
			if (log_once && sub < 2u) {
				bb_vops_patched[sub]++;
			}
			if (log_once && logged_vops < 32u) {
				logged_vops++;
				IOLog("annibale-bb: waffle NAS 0x%x sub=%u appended LTE VoPS TLV 0x21=1 (len=%u)\n",
				    msg, sub, r->len);
			}
		} else if (vops_lte != NULL && *vops_lte == 1u && msg == 0x004eu &&
		    log_once && sub < 2u && !seen_4e_lte_ok[sub]) {
			seen_4e_lte_ok[sub] = true;
			if (logged_vops < 32u) {
				logged_vops++;
				IOLog("annibale-bb: waffle NAS 0x004e sub=%u LTE full service VoPS TLV 0x21 already 1\n",
				    sub);
			}
		}
	}
	if (nr_full) {
		if (vops_nr != NULL && *vops_nr == 0u) {
			*vops_nr = 1u;
			if (log_once && sub < 2u) {
				bb_vops_patched[sub]++;
			}
			if (log_once && logged_vops < 32u) {
				logged_vops++;
				IOLog("annibale-bb: waffle NAS 0x%x sub=%u patched NR5G VoPS TLV 0x%x 0->1\n",
				    msg, sub, nr_vops_tag);
			}
		} else if (vops_nr == NULL && frame[0] == BBQ_IF_TYPE &&
		    r->len + 4u <= room && r->len + 4u <= 0xffffu && (uint32_t)tlen + 4u <= 0xffffu) {
			uint8_t *dst = tlvs + tlen;
			dst[0] = nr_vops_tag;
			dst[1] = 1u;
			dst[2] = 0u;
			dst[3] = 1u;
			tlen = (uint16_t)(tlen + 4u);
			bbq_wr16(sdu + 5, tlen);
			r->len += 4u;
			bbq_wr16(frame + 1, (uint16_t)(r->len - 1u));
			if (log_once && sub < 2u) {
				bb_vops_patched[sub]++;
			}
			if (log_once && logged_vops < 32u) {
				logged_vops++;
				IOLog("annibale-bb: waffle NAS 0x%x sub=%u appended NR5G VoPS TLV 0x%x=1 (len=%u)\n",
				    msg, sub, nr_vops_tag, r->len);
			}
		} else if (vops_nr != NULL && *vops_nr == 1u && msg == 0x004eu &&
		    log_once && sub < 2u && !seen_4e_nr_ok[sub]) {
			seen_4e_nr_ok[sub] = true;
			if (logged_vops < 32u) {
				logged_vops++;
				IOLog("annibale-bb: waffle NAS 0x004e sub=%u NR5G full service VoPS TLV 0x%x already 1\n",
				    sub, nr_vops_tag);
			}
		}
	}
	if (full_rat_out != NULL) {
		*full_rat_out = nr_full ? 0x0cu : (lte_full ? 0x08u : 0u);
	}
}

/*
 * Waffle SM8650 NAS 0x0024 Serving System CS-attach normalization (sub 0 & sub 1):
 * On 5G SA / LTE-only subscriptions (e.g. CMCC/CTCC), MPSS reports reg=1, CS=2 (detached), PS=1.
 * iOS 26 CommCenter SignalStrengthController zeros display bars when !fCsAttached && !fImsRegStarted.
 * Normalize TLV 0x01 cs_attach_state 2->1 in bb_out while leaving raw sdu telemetry untouched.
 */
static void
bb_waffle_nas_patch_sub1_cs_attach(unsigned sub, const struct bbq_result *r, uint8_t *frame, bool log_once)
{
	static uint32_t logged_cs;

	if (!annibale_platform_is_waffle() || sub >= 2u || r->len < BBQ_HDR + BBQ_SDU_HDR) {
		return;
	}
	uint8_t *sdu = frame + BBQ_HDR;
	uint32_t len = r->len - BBQ_HDR;
	uint8_t type = sdu[0];
	uint16_t msg = bbq_rd16(sdu + 3);
	uint16_t tlen = bbq_rd16(sdu + 5);

	if ((type != BBQ_RESPONSE && type != BBQ_INDICATION) || msg != 0x0024u || BBQ_SDU_HDR + (uint32_t)tlen != len) {
		return;
	}
	uint8_t *tlvs = sdu + BBQ_SDU_HDR;
	uint32_t pos = 0u;
	while (pos + 3u <= tlen) {
		uint8_t t = tlvs[pos];
		uint16_t l = bbq_rd16(tlvs + pos + 1u);
		if ((uint32_t)l > (uint32_t)tlen - pos - 3u) {
			return;
		}
		if (t == 0x01u && l >= 6u) {
			uint8_t *v = tlvs + pos + 3u;
			if (v[0] == 1u && v[1] == 2u && v[2] == 1u && v[4] >= 1u &&
			    (v[5] == 0x08u || v[5] == 0x0cu)) {
				v[1] = 1u;
				if (log_once && logged_cs < 12u) {
					logged_cs++;
					IOLog("annibale-bb: waffle NAS 0x0024 sub=%u normalized CS 2->1 (rat=0x%x)\n", sub, v[5]);
				}
			}
			return;
		}
		pos += 3u + l;
	}
}
static void
bb_qrtr_mux_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	unsigned m = (unsigned)((uintptr_t)context - 1u);
	const uint8_t *sdu = static_cast<const uint8_t *>(data);

	if (length > BB_FRAME_MAX - BBQ_HDR || bb_lock == NULL) {
		return;
	}
	IOLockLock(bb_lock);
	if (annibale_platform_is_waffle() && m < 2u && length >= BBQ_SDU_HDR &&
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) == length &&
	    sdu[0] == BBQ_RESPONSE && bbq_rd16(sdu + 3) == 0x0045u) {
		uint16_t rx_txn = (uint16_t)bbq_rd16(sdu + 1);
		bool bridge_rebind = bb_nas_port_rebind_inflight[m] && rx_txn == (uint16_t)(0xfff0u | m) &&
		    bbq_mux_find(&bb_qmux.mux[m], rx_txn) == BBQ_NULL;
		bool stale_rebind = !bridge_rebind && rx_txn == (uint16_t)(0xfff0u | m) &&
		    bbq_mux_find(&bb_qmux.mux[m], rx_txn) == BBQ_NULL;
		uint32_t rlen = 0;
		const uint8_t *res = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02u, &rlen);
		if (bridge_rebind) {
			bb_nas_port_rebind_inflight[m] = false;
			bb_nas_port_rebind_due[m] = 0u;
		}
		if (res != NULL && rlen == 4u &&
		    ((bbq_rd16(res) == 0u && bbq_rd16(res + 2u) == 0u) || bbq_rd16(res + 2u) == 0x001au)) {
			bb_nas_port_bound[m] = 2u;
			bb_nas_port_bind_dedup[m] = false;
			bb_nas_port_rebind_want[m] = false;
			bb_nas_port_rebind_tries[m] = 0u;
			bb_nas_port_rebind_inflight[m] = false;
			bb_nas_port_rebind_due[m] = 0u;
		} else if (bb_nas_port_bound[m] == 1u && !stale_rebind &&
		    (bridge_rebind || !bb_nas_port_rebind_inflight[m])) {
			bb_nas_port_bind_failed((uint8_t)m);
		}
		if (bridge_rebind || stale_rebind) {
			IOLockUnlock(bb_lock);
			return;
		}
	}
	int serving_slot = -1;
	uint8_t sysinfo_full_rat = 0u;
	for (unsigned next = 0, copies = 0;; copies++) {
		struct bbq_result r = bbq_mux_modem(&bb_qmux, m, node, port, sdu, (uint32_t)length, &next, bb_out, sizeof(bb_out));
		if (r.action != BBQ_REPLY) {
			break;
		}
		if (bb_out[BBQ_HDR] == BBQ_RESPONSE && bb_pending_answered(r.slot, bbq_rd16(bb_out + BBQ_HDR + 1), r.message, r.service, (int)m,
		    (uint16_t)bbq_rd16(sdu + 1))) {
			/* Expiration already retired this request's translation. Do not touch a newer one. */
			continue;
		}
		if (!annibale_platform_is_waffle() && r.service == 0x03u && bb_out[BBQ_HDR] == BBQ_INDICATION &&
		    bb_nas_sub[r.slot].generation == bb_qmux.client[r.slot].generation &&
		    bb_nas_sub[r.slot].subscription != 0) {
			/* Shared NAS QRTR port is bound to Sub 0; do not mirror Sub 0 indications to Sub 1 CIDs. */
			continue;
		}
		if (r.service == 0x03u && r.len > BBQ_HDR) {
			bb_waffle_nas_translate_0043_to_5556(&r, bb_out, sizeof(bb_out));
			bb_nas_patch_ims_voice_pref(m < 2u ? m : 0u, &r, bb_out, sizeof(bb_out), copies == 0);
			uint8_t rat_4e = 0u;
			bb_nas_patch_sys_info_vops(m < 2u ? m : 0u, &r, bb_out, sizeof(bb_out), copies == 0, &rat_4e);
			bb_waffle_nas_patch_sub1_cs_attach(m < 2u ? m : 0u, &r, bb_out, copies == 0);
			if (copies == 0 && bb_out[BBQ_HDR] == BBQ_INDICATION &&
			    bbq_rd16(bb_out + BBQ_HDR + 3) == 0x004eu) {
				sysinfo_full_rat = rat_4e;
			}
		}
		if (copies == 0) {
			bb_trace("modem", r.channel + 1u, r.service, r.cid, bb_out + BBQ_HDR, r.len - BBQ_HDR);
			if (annibale_platform_is_waffle()) {
				if (r.service == 0x03u && m < 2u) {
					serving_slot = r.slot;
				}
			} else if (r.service == 0x03u && m == BBQ_MUX_NAS_PRIMARY) {
				bb_nas_serving(0u, r.slot, sdu, (uint32_t)length);
			}
		}
		bb_push(bb_qmux_channel(r.channel), bb_out, r.len, r.slot);
	}
	if (annibale_platform_is_waffle() && serving_slot >= 0) {
		bb_nas_serving(m, serving_slot, sdu, (uint32_t)length);
		if (sysinfo_full_rat != 0u && m < 2u && !bb_serving[m].ims_ind_sent) {
			bb_waffle_send_ims_ind(m, sysinfo_full_rat);
		}
	}
	IOLockUnlock(bb_lock);
}

/* Clients whose server has gone are revoked (bb_lock held). */
static void
bb_check_servers(void)
{
	for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
		const struct bbq_client *c = &bb_qmux.client[i];
		struct bbq_result r = bbq_revoke_stale(&bb_qmux, i, bb_out, sizeof(bb_out));
		if (r.action == BBQ_REPLY) {
			IOLog("annibale-bb: client %u revoked after service 0x%x at %u:%u changed\n",
			    r.cid, c->service, c->node, c->port);
			bb_push(bb_qmux_channel(r.channel), bb_out, r.len);
		}
	}
}

int
annibale_bb_pending(void)
{
	int pending;

	if (!bb_published) {
		return 0;
	}
	IOLockLock(bb_lock);
	pending = bb_tx_count != 0 || bbq_next_closing(&bb_qmux) >= 0 ||
	    (annibale_platform_is_waffle() && (bb_nas_port_rebind_want[0] || bb_nas_port_rebind_want[1] ||
	     bb_qmux.mux[0].reopen != 0u || bb_qmux.mux[1].reopen != 0u ||
	     (bb_waffle_dms_recover.want && bb_waffle_dms_recover.retry_after == 0u)));
	IOLockUnlock(bb_lock);
	return pending;
}

static void
bb_nas_rebind_poll(void)
{
	if (!annibale_platform_is_waffle()) {
		return;
	}
	for (unsigned m = 0; m < 2u; m++) {
		struct annibale_qrtr_port *port = NULL;
		uint32_t node = 0u, to = 0u;
		uint16_t txn = (uint16_t)(0xfff0u | m);
		uint8_t try_num = 0u;
		bool send_now = false;

		IOLockLock(bb_lock);
		if (bb_nas_port_rebind_want[m] && bb_nas_port_bound[m] == 0u && !bbq_mux_idle(&bb_qmux, m)) {
			if (bbq_mux_find(&bb_qmux.mux[m], txn) == BBQ_NULL &&
			    annibale_qrtr_mpss_server_find(0x03u, &node, &to) != 0u && to != 0u) {
				port = bb_mux_port[m];
				bb_nas_port_bound[m] = 1u;
				try_num = ++bb_nas_port_rebind_tries[m];
				bb_nas_port_rebind_want[m] = false;
				bb_nas_port_rebind_inflight[m] = true;
				clock_interval_to_deadline(BB_ANSWER_SECONDS, kSecondScale, &bb_nas_port_rebind_due[m]);
				send_now = true;
			}
		} else {
			bb_nas_port_rebind_want[m] = false;
		}
		IOLockUnlock(bb_lock);
		if (!send_now) {
			continue;
		}
		if (port == NULL) {
			port = annibale_qrtr.open(bb_qrtr_mux_receive, NULL, (void *)(uintptr_t)(m + 1u));
			IOLockLock(bb_lock);
			bb_mux_port[m] = port;
			IOLockUnlock(bb_lock);
		}
		uint8_t sdu[BBQ_SDU_HDR + 4u] = {
			BBQ_REQUEST, (uint8_t)(txn & 0xffu), (uint8_t)(txn >> 8),
			0x45u, 0x00u, 0x04u, 0x00u,
			0x01u, 0x01u, 0x00u, (uint8_t)m,
		};
		int error = port == NULL ? ENOSPC : annibale_qrtr.send(port, node, to, sdu, sizeof(sdu));
		if (error != 0) {
			IOLockLock(bb_lock);
			bb_nas_port_rebind_inflight[m] = false;
			bb_nas_port_rebind_due[m] = 0u;
			if (bb_nas_port_bound[m] == 1u) {
				bb_nas_port_bind_failed((uint8_t)m);
			}
			IOLockUnlock(bb_lock);
			IOLog("annibale-bb: waffle NAS sub %u recovery bind send error %d\n", m, error);
		} else {
			IOLog("annibale-bb: waffle NAS sub %u recovery bind sent (try %u)\n", m, try_num);
		}
	}
}

void
annibale_bb_poll(void)
{
	if (!bb_published) {
		return;
	}
	/* Released clients: their ports are closed (the router sends DEL_CLIENT), then the slot is free. */
	for (;;) {
		struct annibale_qrtr_port *port;
		int slot;

		IOLockLock(bb_lock);
		slot = bbq_next_closing(&bb_qmux);
		port = slot >= 0 ? bb_port[slot] : NULL;
		if (slot >= 0) {
			bb_port[slot] = NULL;
		}
		IOLockUnlock(bb_lock);
		if (slot < 0) {
			break;
		}
		if (port != NULL) {
			annibale_qrtr.close(port);
		}
		IOLockLock(bb_lock);
		bbq_slot_free(&bb_qmux, (unsigned)slot);
		IOLockUnlock(bb_lock);
	}
	/* Shared ports: closed once their service has no open client, or after the MPSS restarted; the next request opens one. */
	for (unsigned m = 0; m < BBQ_MUX_SERVICES; m++) {
		struct annibale_qrtr_port *port = NULL;

		IOLockLock(bb_lock);
		if (bb_mux_port[m] == NULL || bbq_mux_idle(&bb_qmux, m)) {
			port = bb_mux_port[m];
			bb_mux_port[m] = NULL;
			bbq_mux_closed(&bb_qmux, m);
			if (annibale_platform_is_waffle() && (port != NULL || bbq_mux_idle(&bb_qmux, m))) {
				bb_nas_port_state_reset(m);
			}
		}
		IOLockUnlock(bb_lock);
		if (port != NULL) {
			annibale_qrtr.close(port);
		}
	}
	/* Requests for the modem, in order; one that the link cannot take now waits at the head for the next cycle. */
	for (;;) {
		struct annibale_qrtr_port *port = NULL;
		struct bb_pending *pending = NULL;
		uint32_t txn = 0, mux_txn = 0;
		int error, mux;
		bool live;
		bb_tx tx;

		IOLockLock(bb_lock);
		if (bb_tx_count == 0) {
			IOLockUnlock(bb_lock);
			break;
		}
		tx = bb_txq[bb_tx_head];
		live = bbq_queued_client_current(&bb_qmux, tx.slot, tx.generation);
		/* Recheck never-sent queued work in case the older timeout was
		 * lost while this sat in the queue. Do not classify attempted
		 * sends as definitely unsent. */
		if (live && tx.tries == 0 && bb_telephony_reuse_blocked(tx.slot, tx.generation,
		    tx.service, tx.cid, tx.data, tx.len)) live = false;
		mux = tx.mux;
		port = !live ? NULL : mux >= 0 ? bb_mux_port[mux] : bb_port[tx.slot];
		IOLockUnlock(bb_lock);
		if (live && port == NULL) {
			port = mux >= 0 ? annibale_qrtr.open(bb_qrtr_mux_receive, NULL, (void *)(uintptr_t)(mux + 1)) :
			    annibale_qrtr.open(bb_qrtr_receive, NULL, (void *)(uintptr_t)(tx.slot + 1u));
			IOLockLock(bb_lock);
			if (mux >= 0) {
				bb_mux_port[mux] = port;
			} else {
				bb_port[tx.slot] = port;
			}
			IOLockUnlock(bb_lock);
		}
		if (live && port != NULL && tx.service == BBQ_SERVICE_WDS &&
		    bbq_rd16(tx.data + 3) == BBQ_WDS_BIND_MUX) {
			IOLockLock(bb_lock);
			int status = bb_wds_format_status();
			if (status == EINPROGRESS) {
				IOLockUnlock(bb_lock);
				break;
			}
			if (status != 0 && bbq_queued_client_current(&bb_qmux, tx.slot, tx.generation)) {
				struct bbq_client *c = &bb_qmux.client[tx.slot];
				uint32_t txn = bbq_rd16(tx.data + 1);
				if (c->wds_bind_txn == txn) {
					c->wds_bind_pending = 0;
				}
				uint32_t n = bbq_service_message(BBQ_RESPONSE, txn, BBQ_WDS_BIND_MUX, tx.service,
				    tx.cid, BBQ_ERR_INTERNAL, NULL, 0, bb_out, sizeof(bb_out));
				if (n) {
					bb_push(bb_qmux_channel(c->channel), bb_out, n, tx.slot);
				}
				IOLog("annibale-bb: local Bind failure cid=%u txn=%u: format not verified\n", tx.cid, txn);
			}
			live = status == 0 && bbq_queued_client_current(&bb_qmux, tx.slot, tx.generation);
			IOLockUnlock(bb_lock);
		}
		if (live && port != NULL && tx.service == BBQ_SERVICE_WDS &&
		    bbq_rd16(tx.data + 3) == BBQ_WDS_START_NETWORK && !annibale_ipa_data_ready()) {
			IOLockLock(bb_lock);
			if (bbq_queued_client_current(&bb_qmux, tx.slot, tx.generation)) {
				struct bbq_client *c = &bb_qmux.client[tx.slot];
				uint32_t start_txn = bbq_rd16(tx.data + 1);
				if (c->wds_start_txn == start_txn) {
					c->wds_start_pending = 0;
				}
				uint32_t n = bbq_service_message(BBQ_RESPONSE, start_txn, BBQ_WDS_START_NETWORK, tx.service,
				    tx.cid, BBQ_ERR_INTERNAL, NULL, 0, bb_out, sizeof(bb_out));
				if (n) {
					bb_push(bb_qmux_channel(c->channel), bb_out, n, tx.slot);
				}
				IOLog("annibale-bb: local Start failure cid=%u txn=%u: IPA not ready\n", tx.cid, start_txn);
			}
			live = false;
			IOLockUnlock(bb_lock);
		}
		if (live && port != NULL) {
			IOLockLock(bb_lock);
			if (tx.service == BBQ_SERVICE_WDS && bbq_rd16(tx.data + 3) == BBQ_WDS_START_NETWORK) {
				uint32_t len = 0;
				const uint8_t *profile = bbq_tlv(tx.data + BBQ_SDU_HDR, tx.len - BBQ_SDU_HDR, 0x31, &len);
				uint8_t mux_id = bb_qmux.client[tx.slot].wds_mux_id;
				uint8_t prof = (profile != NULL && len == 1u) ? profile[0] : 0u;
				bool do_log = true;
				if (annibale_platform_is_waffle()) {
					bool changed = !bb_wds_start_log.last_req_valid ||
					    mux_id != bb_wds_start_log.last_req_mux ||
					    prof != bb_wds_start_log.last_req_profile ||
					    bb_serving[0].reg != bb_wds_start_log.last_req_reg ||
					    bb_serving[0].rat != bb_wds_start_log.last_req_rat;
					bb_wds_start_log.last_req_valid = true;
					bb_wds_start_log.last_req_mux = mux_id;
					bb_wds_start_log.last_req_profile = prof;
					bb_wds_start_log.last_req_reg = bb_serving[0].reg;
					bb_wds_start_log.last_req_rat = bb_serving[0].rat;
					if (bb_wds_start_log.consec_err >= 32u &&
					    (bb_wds_start_log.consec_err % 128u) != 0u && !changed) {
						do_log = false;
					}
				}
				if (do_log) {
					IOLog("annibale-bb: WDS Start request cid=%u txn=%u mux=%u profile=%u known=%u reg=%u ps=%u rat=%u\n",
					    tx.cid, bbq_rd16(tx.data + 1), mux_id, prof,
					    bb_serving[0].known, bb_serving[0].reg, bb_serving[0].ps, bb_serving[0].rat);
				}
			}
			pending = bb_pending_add(tx);
			IOLockUnlock(bb_lock);
		}
		if (live && port != NULL && mux >= 0) {
			/* The bridge's transaction goes out in place of the client's, which is put back after the send. */
			txn = bbq_rd16(tx.data + 1);
			IOLockLock(bb_lock);
			mux_txn = bbq_mux_track_on(&bb_qmux, (unsigned)mux, tx.slot, tx.generation, txn,
			    (uint16_t)bbq_rd16(tx.data + 3));
			if (pending != NULL) {
				pending->mux_txn = (uint16_t)mux_txn;
			}
			IOLockUnlock(bb_lock);
			live = mux_txn != 0;
			if (live) {
				bbq_wr16(tx.data + 1, mux_txn);
				uint32_t kept = bbq_mux_keep_indications(tx.service, tx.data, tx.len);
				if (kept != 0 && bb_mux_kept++ < 16u) {
					IOLog("annibale-bb: NAS Register Indications from cid %u: %u kept on for the shared port\n", tx.cid, kept);
				}
			}
		}
		const bool attempted = live && port != NULL;
		error = !live ? 0 : port == NULL ? ENOSPC : annibale_qrtr.send(port, tx.node, tx.port, tx.data, tx.len);
		IOLockLock(bb_lock);
		struct bb_tel_route *route = attempted ? bb_tel_stats(tx.service) : NULL;
		if (route != NULL) {
			route->send_try++;
			if (error == 0) route->send_ok++;
		}
		if (mux_txn != 0) {
			bbq_wr16(tx.data + 1, txn);
			if (error != 0) {
				bbq_mux_untrack(&bb_qmux, (unsigned)mux, mux_txn);
			}
		}
		if (pending != NULL && (error != 0 || !live)) {
			pending->generation = 0;
		}
		if (error != 0 && error != ENOSPC && ++bb_txq[bb_tx_head].tries < BB_TX_TRIES) {
			IOLockUnlock(bb_lock);
			break;
		}
		if (annibale_platform_is_waffle() && (error != 0 || !live) && tx.service == 0x03u &&
		    tx.len >= BBQ_SDU_HDR && tx.data[0] == BBQ_REQUEST) {
			uint16_t tx_msg = (uint16_t)bbq_rd16(tx.data + 3);
			if (tx_msg == 0x0045u && BBQ_SDU_HDR + bbq_rd16(tx.data + 5) <= tx.len) {
				uint32_t vlen = 0;
				const uint8_t *v = bbq_tlv(tx.data + BBQ_SDU_HDR, bbq_rd16(tx.data + 5), 0x01u, &vlen);
				if (v != NULL && vlen >= 1u && v[0] <= 1u) {
					uint8_t sub = v[0];
					if (bb_nas_port_bound[sub] == 1u) {
						bb_nas_port_bind_failed(sub);
					}
				}
			} else if (tx_msg == 0x0043u) {
				bb_nas_cell_trans_clear(tx.slot, tx.generation, (uint16_t)bbq_rd16(tx.data + 1));
			}
		}
		if (error != 0) {
			/* No QRTR port was allocated: the send branch was never called. */
			if (live && port == NULL) {
				bb_telephony_unsent_error(tx.slot, tx.generation, tx.service, tx.cid, tx.data, tx.len);
			}
			bb_tx_dropped++;
			IOLog("annibale-bb: request svc 0x%x for %u:%u not sent (error %d)\n", tx.service, tx.node, tx.port, error);
		} else if (live) {
			bb_trace("modem-tx", bb_qmux.client[tx.slot].channel + 1u, tx.service, tx.cid, tx.data, tx.len);
		}
		bb_tx_head = (bb_tx_head + 1) % BB_TX;
		bb_tx_count--;
		IOLockUnlock(bb_lock);
		IOFreeData(tx.data, tx.len);
	}
	bb_usage_poll();
	IOLockLock(bb_lock);
	if ((++bb_polls & 7u) == 0) {
		bb_check_servers();
	}
	bb_pending_expire();
	IOLockUnlock(bb_lock);
	bb_nas_rebind_poll();
	bb_waffle_dms_recover_poll();
	bb_wds_format_step();
	bb_pds_reconcile_modem();
}

/* The MPSS has stopped or restarted: every client is released and ABM is told with CTL Sync on both channels. */
void
annibale_bb_modem_reset(void)
{
	uint32_t n;

	if (!bb_published) {
		return;
	}
	IOLockLock(bb_lock);
	/* CommCenter registers again after the Sync; the card's ICCID and IMSI are kept. */
	bb_act.registered = false;
	memset(bb_sim_reads, 0, sizeof(bb_sim_reads));
	memset(bb_pending, 0, sizeof(bb_pending));
	memset(bb_waffle_primary_cdma, 0, sizeof(bb_waffle_primary_cdma));
	memset(bb_waffle_dms_sub, 0, sizeof(bb_waffle_dms_sub));
	memset(bb_serving, 0, sizeof(bb_serving));
	bb_waffle_ims_ind_mask[0] = 0u;
	bb_waffle_ims_ind_mask[1] = 0u;
	memset(bb_imsa_last, 0, sizeof(bb_imsa_last));
	memset(&bb_wds_start_log, 0, sizeof(bb_wds_start_log));
	bb_appender.pdp_blocked_mask = 0;
	for (unsigned sub = 0; sub < 2u; sub++) {
		bb_usage[sub].want = false;
		bb_usage[sub].close = true;
		bb_usage[sub].node = 0u;
		bb_usage[sub].port = 0u;
		bb_usage[sub].send_tries = 0u;
		bb_usage[sub].qmi_retries = 0u;
		bb_usage[sub].retry_after = 0u;
		bb_nas_port_state_reset(sub);
	}
	bb_waffle_dms_online_req = false;
	bb_waffle_dms_recover.want = false;
	bb_waffle_dms_recover.close = true;
	bb_waffle_dms_recover.tries = 0u;
	bb_waffle_dms_recover.retry_after = 0u;
	bb_pds_reconcile_reset();
	memset(bb_nas_cell_trans, 0, sizeof(bb_nas_cell_trans));
	bb_nas_cell_trans_order = 0u;
	memset(&bb_cell_trans_last, 0, sizeof(bb_cell_trans_last));
	bb_usage_sub1_rearm_next = 0u;
	bb_waffle_sub1_usage_ok = false;
	bb_mpss_stops++;
	bb_recent_dump();
	n = bbq_restart(&bb_qmux, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(BBB_QMUX1, bb_out, n);
		bb_push(BBB_QMUX2, bb_out, n);
	}
	IOLockUnlock(bb_lock);
	bb_wds_modem_reset();
	IOLog("annibale-bb: modem restarted, QMUX clients released\n");
}

void
annibale_bb_report(void)
{
	uint32_t clients = 0;

	if (!bb_published) {
		return;
	}
	IOLockLock(bb_lock);
	for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
		clients += bb_qmux.client[i].state == BBQ_OPEN;
	}
	IOLog("annibale-bb: %u clients, dropped %u/%u, ctl accepted %u (last 0x%x), private %u, board calls %u (%u unsupported, last %u, "
	    "selectors 0x%llx), images %u\n", clients, bb_qmux.dropped, bb_tx_dropped, bb_qmux.ctl_accepted, bb_qmux.last_ctl,
	    bb_qmux.private_requests, bb_board.calls, bb_board.unsupported, bb_board.last_unsupported,
	    (unsigned long long)bb_board.unsupported_seen, bb_images);
	for (unsigned c = 0; c < BBB_CHANNEL_COUNT; c++) {
		const bb_channel *ch = &bb_ch[c];
		if (ch->opens != 0) {
			IOLog("annibale-bb: %s: opens %u, openers %u, in %u/%u B, out %u/%u B, dropped %u, queued %u, reads %u\n", bbb_channels[c].name,
			    ch->opens, ch->openers, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->dropped, ch->count, ch->reads_waiting);
			IOLog("annibale-bb: %s: read posted %u, rej notopen %u badarg %u nores %u vm %u aborted %u, start %u\n", bbb_channels[c].name,
			    ch->reads_posted, ch->rd_notopen, ch->rd_badarg, ch->rd_nores, ch->rd_vm, ch->rd_aborted, ch->start_calls);
		}
	}
	for (unsigned m = 0; m < BBQ_MUX_SERVICES; m++) {
		const struct bbq_mux *x = &bb_qmux.mux[m];
		clients = 0;
		for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
			clients += bb_qmux.client[i].state == BBQ_OPEN && bbq_client_mux_index(&bb_qmux.client[i]) == (int)m;
		}
		if (m == 0) {
			IOLog("annibale-bb: shared port svc 0x%x %s: %u clients, in flight %u, answered %u, indications %u, dropped %u, "
			    "given up %u\n", bbq_mux_service(m), bb_mux_port[m] != NULL ? "open" : "closed", clients, x->waiting, x->answered,
			    x->indications, x->dropped, x->evicted);
		} else if (clients != 0 || bb_mux_port[m] != NULL || x->answered != 0 || x->indications != 0) {
			IOLog("annibale-bb: shared port svc 0x%x[sub %u] %s: %u clients, in flight %u, answered %u, indications %u, dropped %u, "
			    "given up %u\n", bbq_mux_service(m), m, bb_mux_port[m] != NULL ? "open" : "closed", clients, x->waiting, x->answered,
			    x->indications, x->dropped, x->evicted);
		}
	}
	if (annibale_platform_is_waffle()) {
		IOLog("annibale-bb: radio nas_reg=%d nas2_reg=%d nas2_bound=%u dms_mode=%d resets=%u mpss_stops=%u\n",
		    bb_serving[0].known ? (int)bb_serving[0].reg : -1,
		    bb_serving[1].known ? (int)bb_serving[1].reg : -1,
		    bb_nas_port_bound[1], bb_dms_mode, bb_board.resets, bb_mpss_stops);
	}
	IOLockUnlock(bb_lock);
}

/* ------------------------------------------------------------------ asynchronous completions */

/* IOUserClient::sendAsyncResult64 is a protected static; the user client classes forward to it through this one. */
class AnnibaleBBAsync : public IOUserClient
{
	OSDeclareDefaultStructors(AnnibaleBBAsync);
public:
	static IOReturn
	send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
	{
		return sendAsyncResult64(reference, result, args, count);
	}
};
OSDefineMetaClassAndStructors(AnnibaleBBAsync, IOUserClient);

static void
bb_copy_reference(OSAsyncReference64 to, const IOExternalMethodArguments *args)
{
	uint32_t n = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;

	memset(to, 0, sizeof(OSAsyncReference64));
	memcpy(to, args->asyncReference, n * sizeof(io_user_reference_t));
}

static bool
bb_is_async(const IOExternalMethodArguments *args)
{
	return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference != NULL;
}

static IOReturn
bb_reply(const IOExternalMethodArguments *args, IOReturn result, uint32_t count, uint64_t a = 0, uint64_t b = 0)
{
	io_user_reference_t values[2] = { a, b };
	OSAsyncReference64 reference;

	bb_copy_reference(reference, args);
	return AnnibaleBBAsync::send(reference, result, values, count);
}

static bool
bb_finish_read(bb_read *read, IOReturn result, const uint8_t *data, uint32_t len)
{
	io_user_reference_t args[1] = { 0 };

	if (data != NULL && read->memory != NULL) {
		uint32_t n = len < read->len ? len : read->len;
		args[0] = read->memory->writeBytes(0, data, n);
		if (len > read->len) {
			result = kIOReturnOverrun;
		}
	}
	if (read->memory != NULL) {
		read->memory->complete();
		read->memory->release();
		read->memory = NULL;
	}
	IOReturn sent = AnnibaleBBAsync::send(read->reference, result, args, 1);
	/* The accepted read still owns the wake-port right after sending its completion. */
	IOUserClient::releaseAsyncReference64(read->reference);
	return sent == kIOReturnSuccess && result == kIOReturnSuccess && args[0] == len;
}

static void
bb_complete(thread_call_param_t, thread_call_param_t)
{
	for (;;) {
		bb_read read;
		bb_frame frame{};
		bb_channel *channel = NULL;

		IOLockLock(bb_lock);
		for (uint32_t c = 0; c < BBB_CHANNEL_COUNT; c++) {
			bb_channel *ch = &bb_ch[c];
			if (ch->reads_waiting == 0) {
				continue;
			}
			for (uint32_t r = 0; r < ch->reads_waiting; r++) {
				if (!bb_frame_ready(c, ch->reads[r].owner)) {
					continue;
				}
				read = ch->reads[r];
				memmove(&ch->reads[r], &ch->reads[r + 1], (ch->reads_waiting - r - 1) * sizeof(ch->reads[0]));
				ch->reads_waiting--;
				frame = bb_take_frame(c, read.owner);
				channel = ch;
				break;
			}
			if (channel != NULL) {
				break;
			}
		}
		IOLockUnlock(bb_lock);
		if (channel == NULL) {
			return;
		}
		if (bb_finish_read(&read, kIOReturnSuccess, frame.data, frame.len) && channel == &bb_ch[BBB_SAHARA]) {
			IOLockLock(bb_lock);
			channel->reads_completed++;
			IOLockUnlock(bb_lock);
		}
		IOFreeData(frame.data, frame.len);
	}
}

/* Detach the waiting reads owned by uc (every read when uc is NULL) into ended; bb_lock held. */
static uint32_t
bb_detach_reads(bb_channel *ch, void *uc, bb_read *ended)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < ch->reads_waiting;) {
		if (uc == NULL || ch->reads[i].owner == uc) {
			ended[n++] = ch->reads[i];
			memmove(&ch->reads[i], &ch->reads[i + 1], (ch->reads_waiting - i - 1) * sizeof(ch->reads[0]));
			ch->reads_waiting--;
		} else {
			i++;
		}
	}
	return n;
}

/* ------------------------------------------------------------------ user memory */

static uint8_t *
bb_copy_in(task_t task, mach_vm_address_t address, uint32_t len)
{
	IOMemoryDescriptor *memory;
	uint8_t *copy;
	bool ok;

	if (len == 0 || len > BB_FRAME_MAX) {
		return NULL;
	}
	memory = IOMemoryDescriptor::withAddressRange(address, len, kIODirectionOut, task);
	copy = static_cast<uint8_t *>(IOMallocData(len));
	ok = memory != NULL && copy != NULL && memory->prepare() == kIOReturnSuccess;
	if (ok) {
		ok = memory->readBytes(0, copy, len) == len;
		memory->complete();
	}
	OSSafeReleaseNULL(memory);
	if (!ok && copy != NULL) {
		IOFreeData(copy, len);
		copy = NULL;
	}
	return copy;
}

/* The bytes of a synchronous write: inline structure input, or a descriptor for a large one. */
static uint8_t *
bb_copy_struct(const IOExternalMethodArguments *args, uint32_t *len)
{
	uint8_t *copy = NULL;

	*len = 0;
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *memory = args->structureInputDescriptor;
		bool ok;

		*len = (uint32_t)memory->getLength();
		copy = *len != 0 && *len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(*len)) : NULL;
		ok = copy != NULL && memory->prepare() == kIOReturnSuccess;
		if (ok) {
			ok = memory->readBytes(0, copy, *len) == *len;
			memory->complete();
		}
		if (!ok && copy != NULL) {
			IOFreeData(copy, *len);
			copy = NULL;
		}
	} else if (args->structureInput != NULL && args->structureInputSize != 0 && args->structureInputSize <= BB_FRAME_MAX) {
		*len = args->structureInputSize;
		copy = static_cast<uint8_t *>(IOMallocData(*len));
		if (copy != NULL) {
			memcpy(copy, args->structureInput, *len);
		}
	}
	return copy;
}

/* `data` into the caller's structure output; kIOReturnOverrun when it held less. */
static IOReturn
bb_copy_out(IOExternalMethodArguments *args, const uint8_t *data, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor *memory = args->structureOutputDescriptor;
		uint32_t room = (uint32_t)memory->getLength(), n = len < room ? len : room;

		if (memory->prepare() != kIOReturnSuccess) {
			return kIOReturnVMError;
		}
		memory->writeBytes(0, data, n);
		memory->complete();
		args->structureOutputDescriptorSize = n;
		return len > room ? kIOReturnOverrun : kIOReturnSuccess;
	}
	if (args->structureOutput != NULL) {
		uint32_t n = len < args->structureOutputSize ? len : args->structureOutputSize;

		memcpy(args->structureOutput, data, n);
		args->structureOutputSize = n;
		return len > n ? kIOReturnOverrun : kIOReturnSuccess;
	}
	return kIOReturnBadArgument;
}

#include "AnnibaleBasebandClients.inc"
#include "AnnibaleBasebandWds.inc"

int
annibale_bb_sahara_status(char *text, unsigned size)
{
	if (!bb_published) {
		return -1;
	}
	IOLockLock(bb_lock);
	const bb_channel *ch = &bb_ch[BBB_SAHARA];
	uint32_t mux_dropped = 0, mux_evicted = 0;
	for (unsigned m = 0; m < BBQ_MUX_SERVICES; m++) {
		mux_dropped += bb_qmux.mux[m].dropped;
		mux_evicted += bb_qmux.mux[m].evicted;
	}
	int n = snprintf(text, size, "stage=%u state=%u opens=%u openers=%u peak_openers=%u "
	    "starts=%u start_errors=%u async_reads=%u sync_reads=%u completed=%u waiting=%u "
	    "queued=%u rx_frames=%u rx_bytes=%u tx_frames=%u tx_bytes=%u dropped=%u read_errors=%u "
	    "private=%u bsp_answers=%u bsp_last=0x%x unsupported=%u mux_dropped=%u mux_evicted=%u "
	    "nas_reg=%d nas_radio=%u nas_changes=%u usage_requests=%u answered_here=%u mpss_stops=%u dms_mode=%d dms_sets=%u",
	    bb_exec_stage, (unsigned)bb_sahara.state, ch->opens, ch->openers, ch->peak_openers,
	    ch->start_calls, ch->start_errors, ch->reads_posted, ch->sync_reads, ch->reads_completed, ch->reads_waiting,
	    ch->count, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->dropped,
	    ch->rd_notopen + ch->rd_badarg + ch->rd_nores + ch->rd_vm + ch->rd_aborted,
	    bb_qmux.private_requests, bb_bsp_answers, bb_bsp_last, bb_private_unsupported, mux_dropped, mux_evicted,
	    bb_serving[0].known ? (int)bb_serving[0].reg : -1, bb_serving[0].rat, bb_serving_changes, bb_usage_requests, bb_answered_here,
	    bb_mpss_stops, bb_dms_mode, bb_dms_sets);
	if (annibale_platform_is_waffle() && n > 0 && (unsigned)n < size) {
		int extra = snprintf(text + n, size - (unsigned)n,
		    " nas2_reg=%d nas2_cs=%u nas2_ps=%u nas2_radio=%u nas2_bound=%u nas_vops=%u/%u",
		    bb_serving[1].known ? (int)bb_serving[1].reg : -1, bb_serving[1].cs, bb_serving[1].ps,
		    bb_serving[1].rat, bb_nas_port_bound[1], bb_vops_patched[0], bb_vops_patched[1]);
		if (extra > 0) {
			n += extra;
		}
	}
	IOLockUnlock(bb_lock);
	return n;
}

/* Device service discovery is a local QRTR registry lookup, not a query
 * sent to the modem or carrier. Do not return endpoint addresses. */
static unsigned
bb_ims_service_present(uint32_t service)
{
	uint32_t node = 0, port = 0;
	return annibale_qrtr_mpss_server_find(service, &node, &port) != 0 && port != 0;
}

static bool
bb_imsa_witness_current(const struct bb_imsa_witness &w, uint64_t now, int *channel, uint64_t *age_ms)
{
	if (!w.generation || !w.at || now < w.at || w.slot < 0 ||
	    (unsigned)w.slot >= BBQ_MAX_CLIENTS) return false;
	const struct bbq_client *c = &bb_qmux.client[w.slot];
	if (c->state != BBQ_OPEN || c->generation != w.generation || c->service != BB_IMSA_SERVICE) return false;
	uint32_t node = 0, port = 0;
	uint64_t gen = annibale_qrtr_mpss_server_find(BB_IMSA_SERVICE, &node, &port);
	if (!gen || gen != c->server_generation || node != c->node || port != c->port) return false;
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(now - w.at, &ns);
	*age_ms = ns / 1000000ULL;
	*channel = c->channel; /* a transport channel, NOT a SIM binding */
	return true;
}

int
annibale_bb_ims_status(char *text, unsigned size)
{
	if (!bb_published || !annibale_platform_is_waffle()) return -1;
	IOLockLock(bb_lock);
	uint64_t now = mach_absolute_time(), reg_age = 0, svc_age = 0;
	int reg_ch = -1, svc_ch = -1;
	const struct bb_imsa_witness &reg = bb_imsa_last[BB_IMSA_REGISTRATION];
	const struct bb_imsa_witness &svc = bb_imsa_last[BB_IMSA_SERVICES];
	bool have_reg = bb_imsa_witness_current(reg, now, &reg_ch, &reg_age);
	bool have_svc = bb_imsa_witness_current(svc, now, &svc_ch, &svc_age);
	/* Each status is a raw event witness, not an authoritative present
	 * registration or a combined two-message/per-SIM readiness claim. */
	int n = snprintf(text, size, "ims_service=%u imsa_service=%u voice_service=%u wms_service=%u csd_service=%u "
	    "imsa_observed=%u imsa_errors=%u imsa_invalid=%u "
	    "reg_raw=%d reg_ch=%d reg_age_ms=%lld reg_qmi_error=%d reg_ims_error=%d "
	    "sms_raw=%d voice_raw=%d svc_ch=%d svc_age_ms=%lld svc_qmi_error=%d",
	    bb_ims_service_present(0x12u), bb_ims_service_present(BB_IMSA_SERVICE),
	    bb_ims_service_present(0x09u), bb_ims_service_present(0x05u), bb_ims_service_present(0x14u),
	    bb_imsa_observed, bb_imsa_errors, bb_imsa_invalid,
	    have_reg ? reg.value.registration : -1, reg_ch, have_reg ? (long long)reg_age : -1LL,
	    have_reg ? (int)reg.value.qmi_error : -1, have_reg ? reg.value.registration_error : -1,
	    have_svc ? svc.value.sms : -1, have_svc ? svc.value.voice : -1, svc_ch,
	    have_svc ? (long long)svc_age : -1LL, have_svc ? (int)svc.value.qmi_error : -1);
	IOLockUnlock(bb_lock);
	return n;
}

/* Status is an aggregate snapshot of local bridge traffic, never a
 * claim of network registration, bearer establishment, or SMS/voice readiness. */
int
annibale_bb_tel_status(char *text, unsigned size)
{
	if (!bb_published || !annibale_platform_is_waffle() || text == NULL || size == 0) return -1;
	static const char *const names[] = { "wms", "voice", "ims", "csd", "imsa", "imsrtp" };
	IOLockLock(bb_lock);
	unsigned current[sizeof(bb_tel_services)] = {};
	for (unsigned slot = 0; slot < BBQ_MAX_CLIENTS; slot++) {
		const struct bbq_client &c = bb_qmux.client[slot];
		if (c.state != BBQ_OPEN) continue;
		for (unsigned i = 0; i < sizeof(bb_tel_services); i++) {
			if (c.service == bb_tel_services[i] && bbq_queued_client_current(&bb_qmux, slot, c.generation)) current[i]++;
		}
	}
	int n = snprintf(text, size, "schema=1 fields=current,alloc_req,alloc_ack,alloc_refused,alloc_drop,req_queued,"
	    "send_try,send_ok,rx_resp,rx_ind,resp_queued,ind_queued,timeout_ack,timeout_drop,late_queued,reuse_block,late_suppressed "
	    "ctl_version_req=%u imsa_reg_req=%u imsa_svc_req=%u imsa_ind_req=%u imsa_bind_req=%u",
	    bb_ctl_version_requests, bb_imsa_requests[0], bb_imsa_requests[1], bb_imsa_requests[2], bb_imsa_requests[3]);
	for (unsigned i = 0; i < sizeof(bb_tel_services) && n >= 0 && (unsigned)n < size; i++) {
		const struct bb_tel_route &v = bb_tel_routes[i];
		const int part = snprintf(text + n, size - (unsigned)n,
		    " %s=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
		    names[i], current[i], v.alloc_req, v.alloc_ack, v.alloc_refused, v.alloc_drop,
		    v.req_queued, v.send_try, v.send_ok, v.rx_resp, v.rx_ind, v.resp_queued, v.ind_queued,
		    v.timeout_ack, v.timeout_drop, v.late_queued, v.reuse_block, v.late_suppressed);
		if (part < 0 || (unsigned)part >= size - (unsigned)n) n = -1;
		else n += part;
	}
	IOLockUnlock(bb_lock);
	return n >= 0 && (unsigned)n < size ? n : -1;
}
