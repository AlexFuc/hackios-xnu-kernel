/*
 * The card's sleep (part of mhi_pcie_fw.c), after Linux drivers/bus/mhi/host/pm.c and the vendor's pci-msm.c.
 *
 * With nobody voting for it to be awake (the doorbell of channel 127, MHI_DEV_WAKE_DB) and the link in L1.2, the
 * card asks to sleep by a state change to M1; it is given M2, turns its clocks and most of its supplies down, and
 * still receives. In M2 only its registers below 0xfe0 (MHI's own and the shadows of the rings' pointers) can be
 * reached; whoever wants another one votes, and waits until the card says M0.
 *
 * The driver holds a vote from the firmware's start on and gives it up once it is up (mhi_pcie_may_sleep()).
 * wifi_card_sleep=0, or kern.annibale.wifi_card_sleep in a run, keeps the card awake as before.
 * The IPCR thread owns recovery after a failed wake. No sender waits for M0 with the UL mutex held.
 */

#ifndef MHI_CTRL
#define MHI_CTRL                0x38u
#endif
#ifndef MHI_STATUS
#define MHI_STATUS              0x48u
#endif
#define MHI_STATUS_SYSERR       (1u << 2)
#define MHI_STATE(v)            (((v) >> 8) & 0xff)
#define MHI_M0                  2u
#define MHI_M1                  3u
#define MHI_M2                  4u
#define WAKE_LIMIT_US           500000u

#define CAP_EXPRESS             0x10u               /* ... and in the extended list: */
#define CAP_L1SS                0x1eu
#define EXP_LNKCAP              0x0c
#define EXP_LNKCTL              0x10
#define EXP_DEVCTL2             0x28
#define DEVCTL2_LTR             (1u << 10)
#define ASPM_L0S_L1             3u                  /* LNKCTL [1:0]; LNKCAP has them at [11:10] */
#define L1SS_CAP                0x4
#define L1SS_CTL1               0x8
#define L1SS_ALL                0xfu                /* L1.2 and L1.1, by PCI-PM and by ASPM */
#define L1SS_THRESHOLD          (2u << 29 | 0x96u << 16)        /* qcom,l1-2-th-scale and -value: 153.6 us */

static LCK_GRP_DECLARE(sleep_lock_group, "mhi-sleep");
static LCK_SPIN_DECLARE(sleep_lock, &sleep_lock_group);
static struct {
	unsigned votes;
	bool wanted, off;                       /* the driver is up; the option says no */
	bool link;                              /* ASPM and the substates are on */
	bool given;                             /* M2 was given, and M0 not seen since */
	bool failed, sys_err;
	uint64_t pending[DB_COUNT];             /* latest nonzero DMA write pointer for each deferred doorbell */
	uint64_t waiting_since;
	uint32_t last_status, deferred, failures, resumptions;
	uint32_t sleeps, wakes, late, slowest_us;
} card_sleep;

/* the offset of capability ID in the config space at BASE, 0: none */
static uint32_t
capability(vm_offset_t base, uint32_t id, bool extended)
{
	uint32_t at = extended ? 0x100 : rd(base + 0x34) & 0xfc;

	for (unsigned guard = 0; at >= 0x40 && guard < 48; guard++) {
		uint32_t w = rd(base + at);

		if (w == 0 || w == UINT32_MAX) {
			break;
		}
		if ((w & (extended ? 0xffffu : 0xffu)) == id) {
			return at;
		}
		at = extended ? (w >> 20) & 0xffc : (w >> 8) & 0xfc;
	}
	return 0;
}

/* L0s, L1 and its substates on both ends of the link, the root port first when on and last when off */
static bool
link_sleep(bool on)
{
	const vm_offset_t ends[2] = { on ? root_port : conf, on ? conf : root_port };
	uint32_t express[2], l1ss[2];

	for (unsigned i = 0; i < 2; i++) {
		if (ends[i] == 0 || (express[i] = capability(ends[i], CAP_EXPRESS, false)) == 0 ||
		    (l1ss[i] = capability(ends[i], CAP_L1SS, true)) == 0 ||
		    ((rd(ends[i] + express[i] + EXP_LNKCAP) >> 10) & ASPM_L0S_L1) != ASPM_L0S_L1 ||
		    (rd(ends[i] + l1ss[i] + L1SS_CAP) & L1SS_ALL) != L1SS_ALL) {
			return false;
		}
	}
	for (unsigned i = 0; i < 2; i++) {      /* (the status half of the register is write-one-to-clear) */
		vm_offset_t control = ends[i] + express[i] + EXP_LNKCTL;

		wr(control, rd(control) & 0xffffu & ~ASPM_L0S_L1);
	}
	for (unsigned i = 0; i < 2; i++) {
		vm_offset_t ltr = ends[i] + express[i] + EXP_DEVCTL2, control = ends[i] + l1ss[i] + L1SS_CTL1;
		uint32_t kept = rd(control) & ~(0xe3ff0000u | L1SS_ALL);

		wr(ltr, on ? (rd(ltr) & 0xffffu) | DEVCTL2_LTR : rd(ltr) & 0xffffu & ~DEVCTL2_LTR);
		wr(control, on ? kept | L1SS_THRESHOLD : kept);
		if (on) {
			wr(control, kept | L1SS_THRESHOLD | L1SS_ALL);
		}
	}
	for (unsigned i = 0; on && i < 2; i++) {
		vm_offset_t control = ends[i] + express[i] + EXP_LNKCTL;

		wr(control, (rd(control) & 0xffffu) | ASPM_L0S_L1);
	}
	return true;
}

/* The first voter requests wake. IPCR queues its transfer without waiting for M0. */
static bool
card_vote(void)
{
	bool asleep;

	lck_spin_lock(&sleep_lock);
	card_sleep.votes++;
	if (db.wake != 0 && !card_sleep.failed) {
		/* An outstanding IPCR transfer can outlive the link. */
		if (!mhi_pcie_link_active()) {
			card_sleep.failed = true;
		} else if (card_sleep.votes == 1) {
			doorbell(db.wake, 1);
		}
	}
	asleep = card_sleep.given;
	lck_spin_unlock(&sleep_lock);
	return asleep;
}

static void
card_unvote(void)
{
	lck_spin_lock(&sleep_lock);
	if (card_sleep.votes != 0 && --card_sleep.votes == 0 && db.wake != 0 &&
	    !card_sleep.failed && mhi_pcie_link_active()) {
		doorbell(db.wake, 0);
	}
	lck_spin_unlock(&sleep_lock);
}

/* sleep_lock serializes M2 entry, the M0 check and the actual writes. */
static uint32_t
card_status_locked(void)
{
	uint32_t status = mhi_pcie_link_active() ? rd(bar + MHI_STATUS) : UINT32_MAX;
	card_sleep.last_status = status;
	if (status == UINT32_MAX || (status & MHI_STATUS_SYSERR) || MHI_STATE(status) == MHI_SYS_ERR) {
		card_sleep.failed = true;
		card_sleep.sys_err = status != UINT32_MAX;
		return MHI_SYS_ERR;
	}
	return MHI_STATE(status);
}

static bool
card_flush_locked(void)
{
	if (card_sleep.failed || card_status_locked() != MHI_M0) {
		return false;
	}
	card_sleep.wakes += card_sleep.given;
	card_sleep.given = false;
	for (unsigned i = 0; i < DB_COUNT; i++) {
		if (card_sleep.pending[i] != 0) {
			doorbell(db.offset[i], card_sleep.pending[i]);
			card_sleep.pending[i] = 0;
		}
	}
	card_sleep.waiting_since = 0;
	return true;
}

static void
card_notify(enum mhi_db ring, uint64_t wp)
{
	lck_spin_lock(&sleep_lock);
	card_sleep.pending[ring] = wp;
	/* Acknowledging the M1 event must not immediately wake the card we just put in M2. */
	if ((card_sleep.given && !card_sleep.votes) || !card_flush_locked()) {
		card_sleep.deferred++;
		if (card_sleep.votes && !card_sleep.waiting_since) {
			card_sleep.waiting_since = mach_absolute_time();
		}
	}
	lck_spin_unlock(&sleep_lock);
}

/* The event thread is also the timeout owner for asynchronous sends. */
static bool
card_poll(bool *waiting)
{
	lck_spin_lock(&sleep_lock);
	if (card_sleep.waiting_since && !card_flush_locked()) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - card_sleep.waiting_since, &ns);
		if (ns >= WAKE_LIMIT_US * NSEC_PER_USEC) {
			card_sleep.failed = true;
		}
	}
	*waiting = card_sleep.waiting_since != 0;
	bool good = !card_sleep.failed;
	lck_spin_unlock(&sleep_lock);
	return good;
}

/* A late M0 event and an awake MMIO client can both complete the same wake. */
bool
mhi_pcie_awake(void)
{
	uint64_t began = mach_absolute_time(), us = 0;
	bool asleep = card_vote();

	for (;;) {
		lck_spin_lock(&sleep_lock);
		if (!card_sleep.failed && (!asleep || card_flush_locked())) {
			card_sleep.slowest_us = MAX(card_sleep.slowest_us, (uint32_t)us);
			lck_spin_unlock(&sleep_lock);
			return true;
		}
		if (card_sleep.failed || us >= WAKE_LIMIT_US) {
			card_sleep.failed = true;
			card_sleep.votes--;
			lck_spin_unlock(&sleep_lock);
			return false;
		}
		lck_spin_unlock(&sleep_lock);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &us);
		us /= NSEC_PER_USEC;
	}
}

bool
mhi_pcie_radio_ready(void)
{
	lck_spin_lock(&sleep_lock);
	bool ready = !card_sleep.failed;
	lck_spin_unlock(&sleep_lock);
	return ready;
}

void
mhi_pcie_rest(void)
{
	card_unvote();
}

/* The card changed its state by itself; from step 8's thread, up to IPCR_QUIET_MS after it did. */
static void
card_state(uint32_t state)
{
	lck_spin_lock(&sleep_lock);
	if (state == MHI_M1 && !card_sleep.failed && !card_sleep.votes && !card_sleep.waiting_since &&
	    card_status_locked() == MHI_M1) {
		uint32_t ctrl = rd(bar + MHI_CTRL);
		if (ctrl == UINT32_MAX) {
			card_sleep.failed = true;
		} else {
			card_sleep.given = true;
			card_sleep.sleeps++;
			wr(bar + MHI_CTRL, (ctrl & ~0xff00u) | MHI_M2 << 8);
		}
	} else if (state == MHI_M1) {
		card_sleep.late++;              /* (awake again meanwhile, or about to be: it will ask anew) */
	} else if (state == MHI_M0) {
		(void)card_flush_locked();
	}
	lck_spin_unlock(&sleep_lock);
}

static LCK_MTX_DECLARE(sleep_change, &sleep_lock_group);

/* The firmware has just started: awake, whatever was the case with the one before it. */
void
mhi_pcie_wake(void)
{
	lck_spin_lock(&sleep_lock);
	card_sleep.votes = 1;
	card_sleep.given = card_sleep.failed = card_sleep.sys_err = card_sleep.link = false;
	card_sleep.waiting_since = 0;
	memset(card_sleep.pending, 0, sizeof(card_sleep.pending));
	if (db.wake != 0) {
		doorbell(db.wake, 1);
	}
	lck_spin_unlock(&sleep_lock);
	printf("pcie: the card is asked to stay awake (the wake doorbell)\n");
}

/* The driver's own vote, given up (the card sleeps when it has nothing to do) or taken again. */
static void
sleep_apply(void)
{
	bool yes = card_sleep.wanted && !card_sleep.off;

	if (!mhi_pcie_radio_ready() || db.wake == 0 || !mhi_pcie_endpoint_ready()) {
		return;
	}
	if (yes && !card_sleep.link) {
		if (link_sleep(true)) {
			card_sleep.link = true;
			printf("pcie: the link's L1.2 is on, and the card may sleep\n");
			mhi_pcie_rest();
		} else {
			printf("pcie: the link has no L1.2: the card is kept awake\n");
		}
	} else if (!yes && card_sleep.link) {
		if (!mhi_pcie_awake()) {
			return;
		}
		(void)link_sleep(false);
		card_sleep.link = false;
	}
}

void
mhi_pcie_may_sleep(bool yes)
{
	uint32_t option = 1;

	(void)PE_parse_boot_argn("wifi_card_sleep", &option, sizeof(option));
	lck_mtx_lock(&sleep_change);
	card_sleep.off = option == 0;
	card_sleep.wanted = yes;
	sleep_apply();
	lck_mtx_unlock(&sleep_change);
}

/* The run ends, on the last processor (no lock may be waited for): the next one finds the card awake and its link plain. */
void
mhi_pcie_sleep_end(void)
{
	uint64_t began = mach_absolute_time(), ns = 0;

	if (!card_sleep.link || card_sleep.failed || !mhi_pcie_endpoint_ready()) {
		return;
	}
	if (db.wake != 0 && bar != 0) {
		doorbell(db.wake, 1);
		while (card_sleep.given && MHI_STATE(rd(bar + MHI_STATUS)) != MHI_M0 && ns < 50 * NSEC_PER_MSEC) {
			absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		}
		if (ns >= 50 * NSEC_PER_MSEC || !mhi_pcie_endpoint_ready()) {
			return;
		}
		card_sleep.given = false;
	}
	(void)link_sleep(false);
	card_sleep.link = false;
}

static int
card_sleep_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char text[256];
	int length = scnprintf(text, sizeof(text),
	    "link=%u asleep=%u votes=%u sleeps=%u wakes=%u late=%u slowest_us=%u failed=%u deferred=%u faults=%u resumed=%u status=%#x",
	    card_sleep.link, card_sleep.given, card_sleep.votes, card_sleep.sleeps, card_sleep.wakes, card_sleep.late,
	    card_sleep.slowest_us, card_sleep.failed, card_sleep.deferred, card_sleep.failures, card_sleep.resumptions,
	    card_sleep.last_status);

	return SYSCTL_OUT(req, text, (size_t)length + 1);
}

static int
card_may_sleep_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int on = !card_sleep.off, changed = 0, error = sysctl_io_number(req, on, sizeof(on), &on, &changed);

	if (error == 0 && changed) {
		lck_mtx_lock(&sleep_change);
		card_sleep.off = on == 0;
		sleep_apply();
		lck_mtx_unlock(&sleep_change);
	}
	return error;
}

SYSCTL_DECL(_kern_annibale);
SYSCTL_PROC(_kern_annibale, OID_AUTO, wifi_card_sleep, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, card_may_sleep_sysctl,
    "I", "The Wi-Fi card and its link sleep while they have nothing to do");
SYSCTL_PROC(_kern_annibale, OID_AUTO, wifi_card, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, card_sleep_sysctl, "A",
    "The Wi-Fi card's sleep: how often it slept and was woken, and who wants it awake");
