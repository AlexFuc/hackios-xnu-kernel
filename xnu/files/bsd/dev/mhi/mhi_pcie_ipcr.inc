/* ---- step 8 (pcie=8): IPCR channels 20/21 under QRTR (included by mhi_pcie_fw.c) ---------------------------- */
#define IPCR_ELEMENTS           16u
#define IPCR_BUFFER             0x8000u
#define PKT_TRANSFER            0x02u
#define PKT_START_CHAN          0x12u
#define EV_CMD_COMPLETION       0x21u
#define EV_TRANSFER             0x22u
#define EV_STATE_CHANGE         0x20u
#define MHI_SYS_ERR             0xffu
#define TRE_IEOT                (1u << 9)

struct ring {
	uint8_t *va;
	uint64_t pa, wp;
	uint32_t elements;
};

static LCK_GRP_DECLARE(ipcr_lock_group, "mhi-ipcr");
static LCK_MTX_DECLARE(ul_lock, &ipcr_lock_group);      /* channel 20's ring and buffers, written by any sender */
static struct ring cmd, ul, dl;
static uint64_t ev_local[EVENT_RINGS];
static uint8_t *dl_buffer[IPCR_ELEMENTS], *ul_buffer[IPCR_ELEMENTS];
static uint64_t dl_buffer_pa[IPCR_ELEMENTS], ul_buffer_pa[IPCR_ELEMENTS];
static uint8_t dl_at[IPCR_ELEMENTS];            /* which buffer each element of channel 21's ring holds */
static unsigned commands_done, ul_pending;
static bool ipcr_online;                        /* protected by ul_lock */

static void put64(uint8_t *at, uint64_t v) { memcpy(at, &v, 8); }
static uint64_t get64(const uint8_t *at) { uint64_t v; memcpy(&v, at, 8); return v; }

#include "mhi_pcie_sleep.inc"

/* one element at the ring's write pointer; the pointer moves on, in the context too */
static void
ring_put(struct ring *r, uint8_t *context_wp, uint64_t pointer, uint32_t dword0, uint32_t dword1)
{
	uint8_t *el = r->va + (r->wp - r->pa);

	put64(el, pointer);
	memcpy(el + 8, &dword0, 4);
	memcpy(el + 12, &dword1, 4);
	r->wp += ELEMENT;
	if (r->wp == r->pa + (uint64_t)r->elements * ELEMENT) {
		r->wp = r->pa;
	}
	__builtin_arm_dsb(0xf);  /* publish the descriptor before the new write pointer */
	put64(context_wp, r->wp);
}

static void
dl_queue(uint8_t buffer)
{
	dl_at[(dl.wp - dl.pa) / ELEMENT] = buffer;
	ring_put(&dl, ctx_va + IPCR_DL * CTX + 36, dl_buffer_pa[buffer], IPCR_BUFFER, PKT_TRANSFER << 16 | TRE_IEOT);
}

/* the router's link: one datagram onto channel 20, in the buffer of the ring element it goes into */
static int
ipcr_send(const void *data, uint32_t length)
{
	uint32_t slot;

	if (length > IPCR_BUFFER) {
		return EMSGSIZE;
	}
	lck_mtx_lock(&ul_lock);
	if (!ipcr_online || !mhi_pcie_radio_ready()) {
		lck_mtx_unlock(&ul_lock);
		return ENOTCONN;
	}
	if (ul_pending >= IPCR_ELEMENTS - 1) {
		lck_mtx_unlock(&ul_lock);
		return ENOBUFS;
	}
	slot = (uint32_t)((ul.wp - ul.pa) / ELEMENT);
	memcpy(ul_buffer[slot], data, length);
	ring_put(&ul, ctx_va + IPCR_UL * CTX + 36, ul_buffer_pa[slot], length, PKT_TRANSFER << 16 | TRE_IEOT);
	ul_pending++;
	card_vote();                            /* (until it is reported sent: event()) */
	card_notify(DB_UL, ul.wp);
	lck_mtx_unlock(&ul_lock);
	thread_wakeup((event_t)&dl);
	return 0;
}

static void
event(unsigned r, const uint8_t *el)
{
	uint64_t pointer = get64(el);
	uint32_t d0, d1, type, code;

	memcpy(&d0, el + 8, 4);
	memcpy(&d1, el + 12, 4);
	type = (d1 >> 16) & 0xff;
	code = d0 >> 24;
	if (type == EV_CMD_COMPLETION) {
		commands_done += code == 1;
		printf("pcie: step 8: command at %#llx completed with code %u\n", pointer, code);
	} else if (type == EV_TRANSFER && (d1 >> 24) == IPCR_DL && pointer >= dl.pa &&
	    pointer < dl.pa + IPCR_ELEMENTS * ELEMENT) {
		uint8_t i = dl_at[(pointer - dl.pa) / ELEMENT];

		annibale_qrtr_input(dl_buffer[i], MIN(d0 & 0xffff, IPCR_BUFFER));
		dl_queue(i);
		card_notify(DB_DL, dl.wp);
	} else if (type == EV_TRANSFER && (d1 >> 24) == IPCR_UL) {
		lck_mtx_lock(&ul_lock);
		if (ul_pending != 0) {
			ul_pending--;
			card_unvote();
		}
		lck_mtx_unlock(&ul_lock);
	} else if (type == EV_STATE_CHANGE && (code == MHI_M0 || code == MHI_M1)) {
		card_state(code);
	} else {
		printf("pcie: step 8: at %llu ms, event ring %u: type %#x code %u pointer %#llx (%#x %#x)\n", uptime_ms(), r, type,
		    code, pointer, d0, d1);
	}
	if (type == EV_STATE_CHANGE && code == MHI_SYS_ERR) {
		uint32_t bhi = db.bhi;

		lck_spin_lock(&sleep_lock);
		card_sleep.failed = card_sleep.sys_err = true;
		lck_spin_unlock(&sleep_lock);
		if (!mhi_pcie_endpoint_ready()) {
			return;
		}
		bool ok = bhi_offset_valid(bhi);
		uint32_t ee = ok ? rd(bar + bhi + 0x28) : UINT32_MAX;
		uint32_t d[4] = { ok ? rd(bar + bhi + 0x30) : UINT32_MAX, ok ? rd(bar + bhi + 0x34) : UINT32_MAX,
			          ok ? rd(bar + bhi + 0x38) : UINT32_MAX, ok ? rd(bar + bhi + 0x3c) : UINT32_MAX };

		printf("pcie: step 8: SYS_ERR: MHI status %#x, execution environment %#x; BHI ERRCODE %#x ERRDBG1 %#x ERRDBG2 %#x "
		    "ERRDBG3 %#x\n", rd(bar + 0x48), ee, d[0], d[1], d[2], d[3]);
		if (!syserr_seen) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
			syserr_seen = true;
			syserr_ms = ns / NSEC_PER_MSEC;
			memcpy(syserr_dbg, d, sizeof(d));
		}
		rddm_collect();
	}
}

/* what the card posted since the last look, handled, and the ring given back */
static unsigned
events(unsigned r)
{
	uint8_t *c = ctx_va + CHANNELS * CTX + r * CTX;
	uint64_t device = get64(c + 28), end = ev_pa[r] + ev_len[r];
	uint8_t *ring = ctx_va + (ev_pa[r] - ctx_pa);
	unsigned moved = 0;

	if (device < ev_pa[r] || device >= end || (device - ev_pa[r]) % ELEMENT != 0) {
		return 0;
	}
	while (ev_local[r] != device && moved < ev_len[r] / ELEMENT) {
		event(r, ring + (ev_local[r] - ev_pa[r]));
		ev_local[r] += ELEMENT;
		if (ev_local[r] == end) {
			ev_local[r] = ev_pa[r];
		}
		moved++;
	}
	if (moved != 0) {
		uint64_t wp = ev_local[r] == ev_pa[r] ? end - ELEMENT : ev_local[r] - ELEMENT;

		put64(c + 36, wp);
		card_notify(DB_ER0 + r, wp);
	}
	return moved;
}

static bool
channel(struct ring *r, uint32_t number, uint32_t type)
{
	uint8_t *c = ctx_va + number * CTX;
	uint32_t chcfg = 1u | 2u << 8, erindex = 1, before = commands_done;
	uint64_t start;

	r->elements = IPCR_ELEMENTS;
	r->va = dma_alloc(IPCR_ELEMENTS * ELEMENT, &r->pa);
	if (r->va == NULL) {
		return false;
	}
	r->wp = r->pa;
	memcpy(c, &chcfg, 4);                           /* enabled, doorbell burst mode off */
	memcpy(c + 4, &type, 4);                        /* 1 to the card, 2 from it */
	memcpy(c + 8, &erindex, 4);
	put64(c + 12, r->pa);
	put64(c + 20, IPCR_ELEMENTS * ELEMENT);
	put64(c + 28, r->pa);
	put64(c + 36, r->pa);
	uint8_t *cmd_ctx = ctx_va + CHANNELS * CTX + EVENT_RINGS * CTX;
	uint8_t *er0_ctx = ctx_va + CHANNELS * CTX;
	printf("pcie: step 8: pre START_CHAN(%u): chcfg=%#x type=%u er=%u rbase=%#llx rlen=%#llx rp=%#llx wp=%#llx; "
	    "cmd rp=%#llx wp=%#llx; er0 rp=%#llx wp=%#llx\n", number, chcfg, type, erindex, r->pa,
	    (unsigned long long)(IPCR_ELEMENTS * ELEMENT), get64(c + 28), get64(c + 36),
	    get64(cmd_ctx + 28), get64(cmd_ctx + 36), get64(er0_ctx + 28), get64(er0_ctx + 36));
	ring_put(&cmd, cmd_ctx + 36, 0, 0, number << 24 | PKT_START_CHAN << 16);
	if (!mhi_pcie_link_active() || (rd(bar + MHI_STATUS) & 0xff04u) != (MHI_M0 << 8)) {
		return false;
	}
	doorbell(MHI_CRDB, cmd.wp);
	for (start = uptime_ms(); commands_done == before && uptime_ms() - start < 2000;) {
		events(0);
		ms(5);
	}
	printf("pcie: step 8: channel %u: %s, context state %#x; post cmd rp=%#llx wp=%#llx er0 rp=%#llx wp=%#llx\n",
	    number, commands_done != before ? "started" : "no answer", rd((vm_offset_t)c) & 0xff,
	    get64(cmd_ctx + 28), get64(cmd_ctx + 36), get64(er0_ctx + 28), get64(er0_ctx + 36));
	return commands_done != before;
}

/*
 * The link's thread. The event rings have no interrupt: they are looked at every 2 ms while datagrams move, every
 * 10 ms for IPCR_LIVELY looks after the last one or after one of ours (whose answer comes in milliseconds), and every
 * IPCR_QUIET_MS when nothing is going on (or IPCR_OFF_MS with the panel off).
 */
#define IPCR_LIVELY             200
#define IPCR_QUIET_MS           100
#define IPCR_OFF_MS             1000

#include "mhi_pcie_recovery.inc"

static void
ipcr_thread(__unused void *parameter, __unused wait_result_t result)
{
	unsigned quiet = 0;

	for (;;) {
		bool waiting;
		if (!card_poll(&waiting)) {
			if (ipcr_recover()) {
				continue;
			}
			thread_terminate(current_thread());
			return;
		}
		unsigned moved = events(0);
		moved += events(1);
		uint32_t to_ms;

		annibale_qrtr_fresh();
		quiet = moved != 0 ? 0 : quiet + 1;
		to_ms = waiting || moved != 0 ? 2 : quiet < IPCR_LIVELY ? 10 :
		    annibale_display_is_off() ? IPCR_OFF_MS : IPCR_QUIET_MS;
		assert_wait_timeout((event_t)&dl, THREAD_UNINT, to_ms, NSEC_PER_MSEC);
		/* A sender can finish between the poll and assert_wait_timeout. */
		lck_spin_lock(&sleep_lock);
		bool retry = card_sleep.failed || (!waiting && card_sleep.waiting_since != 0);
		lck_spin_unlock(&sleep_lock);
		if (retry) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		if (thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED) {
			quiet = 0;
		}
	}
}

bool
mhi_pcie_ipcr(void)
{
	thread_t thread;

	if (!mhi_pcie_endpoint_ready() || (rd(bar + MHI_STATUS) & 0xff04u) != (MHI_M0 << 8)) {
		return false;
	}
	commands_done = ul_pending = 0;
	mhi_pcie_wake();
	cmd.va = ctx_va + (cmd_pa - ctx_pa);
	cmd.pa = cmd_pa;
	cmd.elements = CMD_ELEMENTS;
	cmd.wp = get64(ctx_va + CHANNELS * CTX + EVENT_RINGS * CTX + 36);
	for (unsigned r = 0; r < EVENT_RINGS; r++) {
		uint64_t device = get64(ctx_va + CHANNELS * CTX + r * CTX + 28);

		if (device < ev_pa[r] || device >= ev_pa[r] + ev_len[r] || (device - ev_pa[r]) % ELEMENT) {
			return false;
		}
		ev_local[r] = device;
		put64(ctx_va + CHANNELS * CTX + r * CTX + 36, device == ev_pa[r] ? ev_pa[r] + ev_len[r] - ELEMENT :
		    device - ELEMENT);
		doorbell(db.offset[DB_ER0 + r], get64(ctx_va + CHANNELS * CTX + r * CTX + 36));
	}
	uint32_t bhi = db.bhi;
	printf("pcie: step 8: MHI state %u, execution environment %#x; event rings at %#llx %#llx, command ring %#llx\n",
	    (rd(bar + 0x48) >> 8) & 0xff, bhi_offset_valid(bhi) ? rd(bar + bhi + 0x28) : UINT32_MAX, ev_local[0], ev_local[1], cmd.wp);
	for (unsigned i = 0; i < IPCR_ELEMENTS; i++) {
		dl_buffer[i] = dma_alloc(IPCR_BUFFER, &dl_buffer_pa[i]);
		ul_buffer[i] = dma_alloc(IPCR_BUFFER, &ul_buffer_pa[i]);
		if (dl_buffer[i] == NULL || ul_buffer[i] == NULL) {
			printf("pcie: step 8: no DMA memory for the IPCR buffers\n");
			return false;
		}
	}
	if (!channel(&ul, IPCR_UL, 1) || !channel(&dl, IPCR_DL, 2)) {
		printf("pcie: step 8: the IPCR channels did not start\n");
		return false;
	}
	for (uint8_t i = 0; i < IPCR_ELEMENTS - 1; i++) dl_queue(i);
	card_notify(DB_DL, dl.wp);
	if (!mhi_pcie_radio_ready()) {
		return false;
	}
	lck_mtx_lock(&ul_lock);
	ipcr_online = true;
	lck_mtx_unlock(&ul_lock);
	annibale_qrtr_attach(ipcr_send);
	annibale_qmi_set_transport(&annibale_qrtr);
	if (kernel_thread_start(ipcr_thread, NULL, &thread) != KERN_SUCCESS) {
		annibale_qrtr_attach(NULL);
		lck_mtx_lock(&ul_lock);
		ipcr_online = false;
		lck_mtx_unlock(&ul_lock);
		return false;
	}
	thread_set_thread_name(thread, "wifi-ipcr");
	thread_deallocate(thread);
	return true;
}
