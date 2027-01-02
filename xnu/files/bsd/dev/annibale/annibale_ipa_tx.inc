#ifndef _ANNIBALE_IPA_TX_INC_
#define _ANNIBALE_IPA_TX_INC_

/*
 * GSI WAN transmit transport. The QMAP tx callback borrows the caller's frame only until it
 * returns, so submit copies the frame into a transport-owned DMA buffer, posts a data TRE on the
 * AP transmit channel (APPS_WAN_PROD, ep 2 / ch 11) and rings the doorbell. Hardware owns the
 * buffer until its GPI completion event arrives; the shared event-ring poll calls ipa_tx_complete()
 * to recycle it. Stop forbids new submit and reports the outstanding DMA count so the caller can
 * wait for completion before tearing the transport down. TRE layout is the vendor gsi_tre
 * (buffer_ptr@0, buf_len@8, flags@12 EOB|EOT, re_type@14 = GSI_RE_XFER).
 */

#define IPA_TX_ELEM             16u
#define IPA_TX_TRE_FLAGS        0x300u  /* EOT | EOB: one completion event per transmitted buffer */
#define IPA_TX_RE_XFER          0x2u

struct ipa_tx_ring {
	uint8_t *xfer_va;               /* transmit transfer ring storage */
	uint64_t xfer_pa;
	uint32_t xfer_len;
	unsigned ch_id;
	uint64_t xfer_wp;               /* software post position (absolute ring address) */
	uint8_t *pool_va;               /* transport-owned DMA buffer pool */
	uint64_t pool_pa;
	uint32_t buf_stride;
	uint32_t buf_cap;
	unsigned buf_count;
	uint16_t *slot_buf;             /* [xfer_len / 16] TRE slot -> pool buffer index */
	bool *buf_busy;                 /* [buf_count] buffer owned by hardware */
	unsigned next_buf;              /* O(1) circular cursor into buf_busy[] */
	unsigned inflight;              /* buffers posted but not yet completed */
	bool stopped;                   /* set on teardown: refuse new submit */
};

static int
ipa_tx_ring_reset(struct ipa_tx_ring *t)
{
	if (t->xfer_va == NULL || t->pool_va == NULL || t->slot_buf == NULL ||
	    t->buf_busy == NULL || t->xfer_len == 0 || (t->xfer_len & 15u) != 0 ||
	    t->buf_count == 0 || t->buf_count > UINT16_MAX || t->buf_count >= t->xfer_len / IPA_TX_ELEM ||
	    t->buf_stride < t->buf_cap || t->buf_cap == 0 || t->buf_cap > UINT16_MAX) {
		return EINVAL;
	}
	t->xfer_wp = t->xfer_pa;
	t->next_buf = 0u;
	__atomic_store_n(&t->inflight, 0u, __ATOMIC_RELAXED);
	t->stopped = false;
	for (uint32_t i = 0; i < t->xfer_len / IPA_TX_ELEM; i++) {
		t->slot_buf[i] = UINT16_MAX;
	}
	for (unsigned i = 0; i < t->buf_count; i++) {
		t->buf_busy[i] = false;
	}
	return 0;
}

static inline void
ipa_tx_clean(uintptr_t start, size_t len)
{
#ifndef IPA_GSI_HOST_TEST
	__builtin_arm_dsb(0xf);
	for (uintptr_t line = start & ~(uintptr_t)63; line < start + len; line += 64) {
		__asm__ volatile("dc cvac, %0" :: "r"(line) : "memory");
	}
	__builtin_arm_dsb(0xf);
#else
	(void)start; (void)len;
#endif
}

/*
 * Reserve one free transport DMA buffer using the O(1) circular cursor. Caller holds ipa_lock,
 * fills *dst_out[0..len-1] + ipa_tx_clean() (may run outside ipa_lock), then calls
 * ipa_tx_commit_buf() or ipa_tx_abort_buf() under ipa_lock.
 */
static int
ipa_tx_reserve_buf(struct ipa_tx_ring *t, size_t len, unsigned *buf_out, uint8_t **dst_out)
{
	if (t->stopped) {
		return EPIPE;
	}
	if (len == 0 || len > t->buf_cap || buf_out == NULL || dst_out == NULL) {
		return EMSGSIZE;
	}
	uint32_t slot = (uint32_t)((t->xfer_wp - t->xfer_pa) / IPA_TX_ELEM);
	if (t->slot_buf[slot] != UINT16_MAX) {
		return EBUSY;
	}
	unsigned start = t->next_buf < t->buf_count ? t->next_buf : 0u;
	unsigned buf = t->buf_count;
	for (unsigned i = 0; i < t->buf_count; i++) {
		unsigned cand = start + i;
		if (cand >= t->buf_count) {
			cand -= t->buf_count;
		}
		if (!t->buf_busy[cand]) {
			buf = cand;
			break;
		}
	}
	if (buf == t->buf_count) {
		return EBUSY;
	}
	t->buf_busy[buf] = true;
	t->next_buf = (buf + 1u) < t->buf_count ? (buf + 1u) : 0u;
	*buf_out = buf;
	*dst_out = t->pool_va + (size_t)buf * t->buf_stride;
	return 0;
}

static void
ipa_tx_abort_buf(struct ipa_tx_ring *t, unsigned buf)
{
	if (buf < t->buf_count) {
		t->buf_busy[buf] = false;
	}
}

/* Commit a reserved, already cache-cleaned DMA buffer into the next TRE slot without ringing doorbell. */
static int
ipa_tx_commit_buf_nodbell(struct ipa_tx_ring *t, unsigned buf, size_t len)
{
	if (t->stopped) {
		return EPIPE;
	}
	if (buf >= t->buf_count || !t->buf_busy[buf]) {
		return EINVAL;
	}
	if (len == 0 || len > t->buf_cap) {
		return EMSGSIZE;
	}
	uint32_t slot = (uint32_t)((t->xfer_wp - t->xfer_pa) / IPA_TX_ELEM);
	if (t->slot_buf[slot] != UINT16_MAX) {
		return EBUSY;
	}
	uint8_t *tre = t->xfer_va + (size_t)slot * IPA_TX_ELEM;
	uint64_t buf_pa = t->pool_pa + (uint64_t)buf * t->buf_stride;
	uint16_t tlen = (uint16_t)len;
	uint16_t flags = IPA_TX_TRE_FLAGS;

	memset(tre, 0, IPA_TX_ELEM);
	memcpy(tre + 0, &buf_pa, 8);
	memcpy(tre + 8, &tlen, 2);
	memcpy(tre + 12, &flags, 2);
	tre[14] = IPA_TX_RE_XFER;
	ipa_tx_clean((uintptr_t)tre, IPA_TX_ELEM);
	t->slot_buf[slot] = (uint16_t)buf;
	__atomic_store_n(&t->inflight, __atomic_load_n(&t->inflight, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
	t->xfer_wp += IPA_TX_ELEM;
	if (t->xfer_wp == t->xfer_pa + t->xfer_len) {
		t->xfer_wp = t->xfer_pa;
	}
	return 0;
}

static inline void
ipa_tx_ring_doorbell(struct ipa_tx_ring *t)
{
	if (!t->stopped && t->xfer_va != NULL) {
		annibale_gsi_ch_doorbell(t->ch_id, t->xfer_wp);
	}
}

/* Commit a reserved, already cache-cleaned DMA buffer into the next TRE slot and ring doorbell. */
static int
ipa_tx_commit_buf(struct ipa_tx_ring *t, unsigned buf, size_t len)
{
	int rc = ipa_tx_commit_buf_nodbell(t, buf, len);
	if (rc == 0) {
		ipa_tx_ring_doorbell(t);
	}
	return rc;
}

/*
 * Copy one QMAP frame into a free transport buffer and post it. Returns 0 once hardware owns the
 * copy (the caller may free its frame), EPIPE after stop, EMSGSIZE when over capacity, EBUSY when
 * every buffer is still in flight. The doorbell is rung once per submit.
 */
static int
ipa_tx_submit(struct ipa_tx_ring *t, const uint8_t *frame, size_t len)
{
	if (t->stopped) {
		return EPIPE;
	}
	if (frame == NULL || len == 0 || len > t->buf_cap) {
		return EMSGSIZE;
	}
	unsigned buf = 0;
	uint8_t *dst = NULL;
	int rc = ipa_tx_reserve_buf(t, len, &buf, &dst);
	if (rc != 0) {
		return rc;
	}
	memcpy(dst, frame, len);
	ipa_tx_clean((uintptr_t)dst, len);
	rc = ipa_tx_commit_buf(t, buf, len);
	if (rc != 0) {
		ipa_tx_abort_buf(t, buf);
	}
	return rc;
}

/* Recycle the buffer whose TRE completed at xfer_ptr (a ring address). Returns 1 if one freed. */
static unsigned
ipa_tx_complete(struct ipa_tx_ring *t, uint64_t xfer_ptr)
{
	if (xfer_ptr < t->xfer_pa || xfer_ptr >= t->xfer_pa + t->xfer_len ||
	    (xfer_ptr & 15u) != 0) {
		return 0;
	}
	uint32_t slot = (uint32_t)((xfer_ptr - t->xfer_pa) / IPA_TX_ELEM);
	unsigned buf = t->slot_buf[slot];
	if (buf >= t->buf_count || !t->buf_busy[buf]) {
		return 0;
	}
	/* After reuse the buffer can be busy again under a different TRE. */
	t->slot_buf[slot] = UINT16_MAX;
	t->buf_busy[buf] = false;
	unsigned cur = __atomic_load_n(&t->inflight, __ATOMIC_RELAXED);
	if (cur != 0u) {
		__atomic_store_n(&t->inflight, cur - 1u, __ATOMIC_RELAXED);
	}
	return 1;
}

/* Forbid new submit; returns the DMA count still outstanding so the caller can wait it out. */
static unsigned
ipa_tx_stop(struct ipa_tx_ring *t)
{
	t->stopped = true;
	return __atomic_load_n(&t->inflight, __ATOMIC_RELAXED);
}

#endif /* _ANNIBALE_IPA_TX_INC_ */
