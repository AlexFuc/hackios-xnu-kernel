/*
 * The panel's own brightness, DCS 0x51 over DSI0, for the brightness iOS asks for
 * (MiniAppleARMBacklight.cpp turns IOMFBBrightnessLevel into a panel value of 5 to 0x1a5e).
 *
 * Boot-arg fb_dcs, DCS_DEFAULT without it:
 *   1  read only: DSI0's registers as the loader left them, and INTF1's frame count over 100 ms
 *   2  1, then two DCS reads, 0x0A (power mode) and 0x52 (brightness); the panel's state is not changed
 *   3  2, then one write 51 03 5A, read back after 100 ms; when the panel already read 0x35a, also
 *      0x200 and 0x35a again, so that the read-back tells a write that took effect from one that did not
 *   4  2, then every value iOS asks for: at most one write per refresh (120 Hz), the last value always
 *      written; the first DCS_CHECKS times the requests stop for 300 ms the panel is read back
 * The first thing that is not as expected (DSI0 laid out otherwise, the controller busy or erroring,
 * no DMA_DONE, INTF1's frames stopped) ends the commands for the rest of the boot: a panel driver chip
 * that hangs comes back only with a restart. A read that gets no answer only ends the reads. Only
 * these packets are sent: 51 with two bytes, and for the reads Set Maximum Return Packet Size (0x37)
 * and a DCS read (0x06) of 0x52 or 0x0A.
 *
 * Packets go through the command FIFO of DSI's test pattern generator, so the command DMA reads no
 * memory and needs no display SMMU mapping; DMA_CMD_OFFSET (the boot loader's buffer) is only printed.
 * The sequence is the one of ShueiTsuki/data-a-live 0139-0141 (SM8850, Xiaomi command mode panel:
 * 0x51 took effect at the next frame, and 0x52 read it back, 1370 written, 0x055a read 100 ms later)
 * and of Shad0w23333/UniXNU-OnePlus13T's PeripheralIO.h (SM8750, DSI0 at the same address, its
 * offsets from Qualcomm's dsi_ctrl_hw_cmn.c), which also gives the interrupt enables and error masks.
 * Offsets marked "unchecked" have no other source here; fb_dcs=1 prints them before anything is sent.
 *   0x000 HW_VERSION       0x2009xxxx expected (dsi-ctrl-hw-v2.9; PeripheralIO.h's check)
 *   0x004 CTRL             bit 0 DSI_EN, bit 2 CMD_MODE_EN
 *   0x008 STATUS           bit 1 command DMA busy, bit 2 MDP stream busy (PeripheralIO.h)
 *   0x00c FIFO_STATUS      error bits 0xcccc0480
 *   0x03c COMMAND_MODE_DMA_CTRL  bit 28 embedded, bit 26 low power, bits 31:30 broadcast
 *   0x048 DMA_CMD_OFFSET   unchecked (downstream dsi_ctrl_reg.h, from memory); read only
 *   0x04c DMA_CMD_LENGTH   bytes of the packet, padding not counted
 *   0x068 ACK_ERR_STATUS   0x06c RDBK_DATA0 (DI, data0, data1, ECC from bit 31 down; data-a-live)
 *   0x07c RDBK_DATATYPE0, 0x1d4 RDBK_DATA_CTRL: unchecked names, printed only (data-a-live prints them)
 *   0x084 TRIG_CTRL        bits 3:0 DMA trigger, 4 = software; bit 12 BLOCK_DMA_WITHIN_FRAME unchecked
 *                          (mainline msm dsi.xml.h, from memory: mainline counts 6G offsets 4 lower)
 *   0x090 CMD_MODE_DMA_SW_TRIGGER
 *   0x0c0 TIMEOUT_STATUS   bit 0 HS TX, bit 4 LP RX, bit 8 BTA
 *   0x110 INT_CTRL         bit 0 DMA_DONE (write 1 to clear), bit 24 DSI_ERROR; enables 0xa222aa02
 *   0x15c TEST_PATTERN_GEN_CTRL 0x30006 while the FIFO holds a packet; 0x17c the FIFO; 0x1ec its reset
 *   0x390 name unknown: both ports clear bit 1 for a FIFO packet; put back afterwards
 * INTF1's INTF_FRAME_COUNT (0xac) is MiniFramebufferFlip.inc's; it went up 25 in 200 ms (bo53).
 * Included by MiniFramebufferFlip.inc, after MiniFramebufferDim.inc.
 */

#define DCS_DEFAULT             4u              /* fb_dcs without the boot-arg */

static TUNABLE(uint32_t, gDcs, "fb_dcs", DCS_DEFAULT);
static TUNABLE(uint32_t, gDcsPwm, "fb_pwm", 1u); /* waffle: BOE X1 3-pulse (<1100) / 1-pulse (>=1100) PWM switch */
static TUNABLE(uint32_t, gPanelSleep, "fb_panel_sleep", 0u); /* waffle: DCS 0x28 Display Off / 0x29 Display On on screen off */

/* MiniAppleARMBacklight.cpp's: bl_trace=1 traces every request there and every write the panel gets here. */
extern "C" {
extern uint32_t annibale_bl_trace;
void annibale_tl(const char * format, ...) __printflike(1, 2);
}

#define DCS_DSI0_PHYS           0x0ae94000UL
#define DCS_DSI_SIZE            0x1000UL

#define DSI_HW_VERSION          0x000
#define DSI_CTRL                0x004
#define DSI_STATUS              0x008
#define DSI_FIFO_STATUS         0x00c
#define DSI_DMA_CTRL            0x03c
#define DSI_DMA_CMD_OFFSET      0x048
#define DSI_DMA_CMD_LENGTH      0x04c
#define DSI_ACK_ERR_STATUS      0x068
#define DSI_RDBK_DATA0          0x06c
#define DSI_RDBK_DATATYPE0      0x07c
#define DSI_TRIG_CTRL           0x084
#define DSI_DMA_SW_TRIGGER      0x090
#define DSI_LANE_STATUS         0x0a8
#define DSI_TIMEOUT_STATUS      0x0c0
#define DSI_INT_CTRL            0x110
#define DSI_CLK_CTRL            0x11c
#define DSI_TPG_CTRL            0x15c
#define DSI_TPG_FIFO            0x17c
#define DSI_RDBK_DATA_CTRL      0x1d4
#define DSI_TPG_FIFO_RESET      0x1ec
#define DSI_REG_390             0x390

#define DSI_CTRL_ON             0x5u
#define DSI_STATUS_DMA_BUSY     0x2u
#define DSI_STATUS_MDP_BUSY     0x4u
#define DSI_FIFO_ERRORS         0xcccc0480u
#define DSI_DMA_CLEAR           0xc4000000u     /* broadcast, master, low power: off, so a single high speed packet */
#define DSI_DMA_EMBEDDED        (1u << 28)
#define DSI_TRIG_DMA_SW         0x4u
#define DSI_TRIG_BLOCK_IN_FRAME (1u << 12)
#define DSI_TIMEOUT_HS_TX       0x001u
#define DSI_TIMEOUT_READ        0x110u          /* LP RX, BTA */
#define DSI_INT_DMA_DONE        0x1u
#define DSI_INT_ERROR           (1u << 24)
#define DSI_INT_ENABLES         0xa222aa02u
#define DSI_TPG_CMD_FIFO        0x30006u
#define DSI_390_FIFO_CLEAR      0x2u
#define DSI_INTF_FRAME_COUNT    0xac

#define DCS_PANEL_MIN           5u              /* qcom,mdss-dsi-bl-min-level */
#define DCS_PANEL_MAX           0x1a5eu         /* mi,mdss-fac-brightness-max-level: above it taken as high brightness */
/*
 * waffle (OnePlus 12): DSI0 is v2.8 (dsi-ctrl-hw-v2.8, 0x20080000 read at boot), at the same address, and its
 * registers are those of the same dsi_ctrl_hw_cmn.c. Its panel, AA545 P 3 A0005 (the name ColorOS's log gives),
 * takes 51 hi lo from 1 (qcom,mdss-dsi-bl-min-level) to 3332 (oplus,dsi-brightness-normal-max-level); 3333 to
 * 4094 is its high brightness, never sent here. The Pixelworks iris7 between DSI0 and the panel is left by the
 * boot loader in analog bypass (ColorOS: "abypass_mode 1"), where the lanes reach the panel as they are.
 * iOS's values (5 to 0x1a5e, MiniAppleARMBacklight.cpp) are scaled to that range before they are sent.
 */
#define DCS_WAFFLE_MIN          1u
#define DCS_WAFFLE_MAX          3332u
#define DCS_MIN                 (annibale_platform_is_waffle() ? DCS_WAFFLE_MIN : DCS_PANEL_MIN)
#define DCS_MAX                 (annibale_platform_is_waffle() ? DCS_WAFFLE_MAX : DCS_PANEL_MAX)

/* iOS's value (5 to DCS_PANEL_MAX) as the panel's */
static uint32_t
dcs_panel_value(uint32_t value)
{
	if (!annibale_platform_is_waffle()) {
		return value;
	}
	value = value > DCS_PANEL_MAX ? DCS_PANEL_MAX : value;
	value = (uint32_t) (((uint64_t) value * DCS_WAFFLE_MAX + DCS_PANEL_MAX / 2) / DCS_PANEL_MAX);
	return value < DCS_WAFFLE_MIN ? DCS_WAFFLE_MIN : value;
}
#define DCS_TEST_LEVEL          0x35au          /* qcom,mdss-brightness-init-level */
#define DCS_TEST_OTHER          0x200u
#define DCS_PERIOD_US           8333u           /* one refresh at 120 Hz (qcom,mdss-dsi-panel-framerate) */
#define DCS_IDLE_POLLS          200u            /* x 100 us */
#define DCS_DONE_SPINS          40u             /* x 50 us, then 1 ms sleeps up to DCS_DONE_MS */
#define DCS_DONE_MS             50u
#define DCS_SETTLE_MS           300u
#define DCS_CHECKS              8u
#define DCS_LOGGED_WRITES       16u

enum { DCS_OFF, DCS_START, DCS_READY, DCS_FAILED };      /* OFF also once the tests of fb_dcs 1 to 3 are done */

static struct {
	vm_offset_t     dsi;
	IOLock *        lock;           /* one sender; around everything below but want and sentAt */
	thread_call_t   call;           /* the start's checks, then the writes */
	thread_call_t   check;          /* the read-back after a burst */
	uint64_t        period;
	int             state;
	bool            canRead;
	uint32_t        sent;           /* the last value written, 0 none */
	uint32_t        want;           /* the last value asked for, 0 none (atomic) */
	uint64_t        sentAt;         /* (atomic) */
	uint32_t        writes, checks;
	unsigned        adfr;           /* fb_vrr=2: the panel's minimum rate, an index into dcsAdfrHz (0: 120, as at boot) */
	uint32_t        adfrSends;
	bool            onepulse;       /* waffle: true in One-Pulse DC-like mode (>=1100, reg 0x60=0x06, ADFR reg 0x89) */
	uint32_t        pwmSends;
	bool            display_off_sent; /* waffle fb_panel_sleep>=1: DCS 0x28 Display Off sent */
	uint32_t        panelSleepCount;
} dcs;

struct dcs_regs {
	uint32_t ctrl, status, fifo, dma, trig, ints, timeout, ack, tpg;
};

static inline uint32_t
dcs_rd(uint32_t off)
{
	return *(volatile uint32_t *) (dcs.dsi + off);
}

static inline void
dcs_wr(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *) (dcs.dsi + off) = value;
	__builtin_arm_dsb(0xf);
}

static void
dcs_snap(struct dcs_regs * r)
{
	r->ctrl = dcs_rd(DSI_CTRL);
	r->status = dcs_rd(DSI_STATUS);
	r->fifo = dcs_rd(DSI_FIFO_STATUS);
	r->dma = dcs_rd(DSI_DMA_CTRL);
	r->trig = dcs_rd(DSI_TRIG_CTRL);
	r->ints = dcs_rd(DSI_INT_CTRL);
	r->timeout = dcs_rd(DSI_TIMEOUT_STATUS);
	r->ack = dcs_rd(DSI_ACK_ERR_STATUS);
	r->tpg = dcs_rd(DSI_TPG_CTRL);
}

/* What one packet left wrong, or NULL; the error bits count when new, as the loader may have left some. */
static const char *
dcs_problem(const struct dcs_regs * b, const struct dcs_regs * a)
{
	if (a->ctrl != b->ctrl || a->trig != b->trig || a->dma != b->dma) {
		return "CTRL, TRIG_CTRL or DMA_CTRL changed";
	}
	if (a->tpg != 0) {
		return "the test pattern generator left on";
	}
	if (a->status & DSI_STATUS_DMA_BUSY) {
		return "command DMA still busy";
	}
	if (a->timeout & ~b->timeout & DSI_TIMEOUT_HS_TX) {
		return "a new HS TX timeout";
	}
	if (a->fifo & ~b->fifo & DSI_FIFO_ERRORS) {
		return "a new FIFO error";
	}
	if (a->ints & ~b->ints & DSI_INT_ERROR) {
		return "a new DSI_ERROR";
	}
	return NULL;
}

static uint32_t
dcs_frames(void)
{
	return flip_rd(FLIP_INTF(1) + DSI_INTF_FRAME_COUNT);
}

/*
 * One packet of N words (1 or 2) through the FIFO, LENGTH bytes of it, with dcs.lock held: NULL once
 * DMA_DONE, else why not. The MDP's frames go on meanwhile; the controller puts the packet between
 * them (data-a-live sent the same way at every step of a fade). Without DMA_DONE nothing is put back:
 * the engine may still own the packet.
 */
static const char *
dcs_send_mode(const uint32_t * words, unsigned n, uint32_t length, bool may_sleep)
{
	uint32_t dma, reg390, saved, enables;
	unsigned polls;

	if ((dcs_rd(DSI_CTRL) & DSI_CTRL_ON) != DSI_CTRL_ON) {
		return "DSI_EN or CMD_MODE_EN clear";
	}
	if (dcs_rd(DSI_TPG_CTRL) != 0) {
		return "the test pattern generator in use";
	}
	for (polls = 0; dcs_rd(DSI_STATUS) & DSI_STATUS_DMA_BUSY; polls++) {
		if (polls == DCS_IDLE_POLLS) {
			return "command DMA busy for 20 ms before the packet";
		}
		IODelay(100);
	}
	dma = dcs_rd(DSI_DMA_CTRL);
	reg390 = dcs_rd(DSI_REG_390);
	saved = dcs_rd(DSI_DMA_CMD_LENGTH);
	enables = dcs_rd(DSI_INT_CTRL) & DSI_INT_ENABLES;
	dcs_wr(DSI_INT_CTRL, enables | DSI_INT_DMA_DONE);
	dcs_wr(DSI_TPG_CTRL, DSI_TPG_CMD_FIFO);
	for (unsigned i = 0; i < n; i++) {
		dcs_wr(DSI_TPG_FIFO, words[i]);
	}
	if (n & 1) {
		dcs_wr(DSI_TPG_FIFO, 0);        /* the FIFO takes words in pairs */
	}
	dcs_wr(DSI_DMA_CTRL, (dma & ~DSI_DMA_CLEAR) | DSI_DMA_EMBEDDED);
	dcs_wr(DSI_REG_390, reg390 & ~DSI_390_FIFO_CLEAR);
	dcs_wr(DSI_DMA_CMD_LENGTH, length);
	dcs_wr(DSI_DMA_SW_TRIGGER, 1);
	/* up to a frame's transfer (7.3 ms, qcom,mdss-mdp-transfer-time-us) before the gap the packet goes in */
	for (polls = 0; !(dcs_rd(DSI_INT_CTRL) & DSI_INT_DMA_DONE); polls++) {
		if (polls >= DCS_DONE_SPINS + DCS_DONE_MS) {
			return "no DMA_DONE in 50 ms";
		}
		if (polls < DCS_DONE_SPINS) {
			IODelay(50);
		} else if (may_sleep) {
			IOSleep(1);
		} else {
			IODelay(1000);
		}
	}
	dcs_wr(DSI_INT_CTRL, enables | DSI_INT_DMA_DONE);
	dcs_wr(DSI_TPG_CTRL, 0);
	dcs_wr(DSI_TPG_FIFO_RESET, 1);
	IODelay(1);
	dcs_wr(DSI_TPG_FIFO_RESET, 0);
	dcs_wr(DSI_DMA_CTRL, dma);
	dcs_wr(DSI_REG_390, reg390);
	dcs_wr(DSI_DMA_CMD_LENGTH, saved);
	return NULL;
}

static const char *
dcs_send(const uint32_t * words, unsigned n, uint32_t length)
{
	return dcs_send_mode(words, n, length, true);
}

static void
dcs_fail(const char * why)
{
	struct dcs_regs r;

	dcs_snap(&r);
	dcs.state = DCS_FAILED;
	IOLog("MiniIOMobileFramebuffer: dcs: %s: no DCS for the rest of the boot (ctrl %08x status %08x fifo %08x dma %08x "
	    "trig %08x int %08x timeout %08x ack %08x tpg %08x)\n", why, r.ctrl, r.status, r.fifo, r.dma, r.trig, r.ints,
	    r.timeout, r.ack, r.tpg);
}

/*
 * DCS read of CMD (0x0A or 0x52): Set Maximum Return Packet Size 2, then the read with a bus turnaround.
 * The panel's answer, a short read response, is in RDBK_DATA0. The value read, or -1: no answer ends the
 * reads, anything else wrong ends the commands.
 */
static int32_t
dcs_read(uint8_t cmd)
{
	static const uint32_t maxret = 0x80370002u;     /* last packet; 0x37; 2, 0 */
	uint32_t read = 0xa0060000u | cmd;              /* last packet, BTA; 0x06; CMD, 0 */
	uint32_t old = dcs_rd(DSI_RDBK_DATA0), d0, type;
	struct dcs_regs b, a;
	const char * why;
	int32_t value = -1;

	dcs_snap(&b);
	why = dcs_send(&maxret, 1, 4);
	if (why == NULL) {
		why = dcs_send(&read, 1, 4);
	}
	if (why != NULL) {
		dcs_fail(why);
		return -1;
	}
	IODelay(200);
	dcs_snap(&a);
	d0 = dcs_rd(DSI_RDBK_DATA0);
	type = d0 >> 24;
	if (type == 0x22) {
		value = (int32_t) (d0 >> 8 & 0xffff);
	} else if (type == 0x21) {
		value = (int32_t) (d0 >> 16 & 0xff);
	}
	IOLog("MiniIOMobileFramebuffer: dcs: read %02x: data0 %08x (was %08x) -> %d; datatype0 %08x rdbk ctrl %08x ack %08x->%08x "
	    "timeout %08x->%08x int %08x\n", cmd, d0, old, value, dcs_rd(DSI_RDBK_DATATYPE0), dcs_rd(DSI_RDBK_DATA_CTRL), b.ack,
	    a.ack, b.timeout, a.timeout, a.ints);
	why = dcs_problem(&b, &a);
	if (why != NULL) {
		dcs_fail(why);
		return -1;
	}
	if (value < 0 || (a.timeout & ~b.timeout & DSI_TIMEOUT_READ)) {
		dcs.canRead = false;
		IOLog("MiniIOMobileFramebuffer: dcs: read %02x got no short read response: no more reads this boot\n", cmd);
		return -1;
	}
	return value;
}

/* 51 hi lo (qcom,mdss-dsi-bl-inverted-dbv: high byte first), VALUE clamped to the panel's range. */
static bool
dcs_write(uint32_t value, bool log)
{
	uint32_t words[2];
	struct dcs_regs b, a;
	uint64_t began, us;
	const char * why;

	value = value < DCS_MIN ? DCS_MIN : value > DCS_MAX ? DCS_MAX : value;
	words[0] = 0xc0390003u;                         /* last, long packet; 0x39; 3 bytes */
	words[1] = 0xff000000u | (value & 0xff) << 16 | (value >> 8 & 0xff) << 8 | 0x51u;
	dcs_snap(&b);
	began = mach_absolute_time();
	why = dcs_send(words, 2, 8);
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &us);
	us /= NSEC_PER_USEC;
	dcs_snap(&a);
	if (why == NULL) {
		why = dcs_problem(&b, &a);
	}
	dcs.writes++;
	if (why != NULL || log) {
		IOLog("MiniIOMobileFramebuffer: dcs: write #%u 51 %02x %02x %s in %llu us; status %08x fifo %08x timeout %08x int %08x "
		    "ack %08x\n", dcs.writes, value >> 8 & 0xff, value & 0xff, why != NULL ? "FAILED" : "done", us, a.status, a.fifo,
		    a.timeout, a.ints, a.ack);
	}
	if (why != NULL) {
		dcs_fail(why);
		return false;
	}
	bool trace_power = gFBIdleProbe != 0 && (dcs.sent == DCS_MIN || value == DCS_MIN);
	__atomic_store_n(&dcs.sent, value, __ATOMIC_RELAXED);
	uint64_t sent_now = mach_absolute_time();
	__atomic_store_n(&dcs.sentAt, sent_now, __ATOMIC_RELEASE);
	if (trace_power) {
		annibale_tl("fb power: dbv=%u at=%llu us\n", value, micros(sent_now));
	}
	if (annibale_bl_trace != 0) {
		annibale_tl("tl: B dcs #%u dbv %u at %llu\n", dcs.writes, value, micros(sent_now));
	}
	return true;
}

/*
 * fb_vrr=2 (waffle): the panel's frame skipping, OnePlus's ADFR. With no new frame from the MDP the
 * AA545 repeats its memory at no less than the minimum rate set here; frames that come faster are
 * shown as they come. The packets are those of qcom,mdss-dsi-adfr-min-fps-N-command in the timing
 * wqhd_sdc_120 of live.dtb (the one whose 85 register the panel's on-command sets, the loader's),
 * the PWM mode the loader leaves (85, not the high-frequency PWM's 89): on the panel's page 2d,
 * 98 (0, 1 or 3), 85 (frames skipped: 120 / (1 + n) Hz), eb 15 (skipping by itself), page 0 again,
 * and 2c 00 for the panel to take it. The brightness (51) is on page 0: the whole sequence is sent
 * under dcs.lock, and any packet that fails ends the commands for the boot.
 */
static const uint8_t dcsAdfrHz[] = { 120, 60, 30, 24, 20, 10, 5 };
static const uint8_t dcsAdfrSkip[] = { 0x00, 0x01, 0x03, 0x04, 0x05, 0x0b, 0x17 };
#define DCS_ADFR_RATES          (sizeof(dcsAdfrHz) / sizeof(dcsAdfrHz[0]))
#define DCS_WAFFLE_PWM_SWITCH   1100u           /* oplus,pwm-switch-backlight-threshold */
#define DCS_ADFR_LOGGED         16u

/* DCS short write (0x05) of CMD with zero parameters */
static const char *
dcs_cmd0_mode(uint8_t cmd, bool may_sleep)
{
	uint32_t word = 0x80050000u | (uint32_t) cmd;                  /* last packet; 0x05; CMD, 0 */

	return dcs_send_mode(&word, 1, 4, may_sleep);
}

/*
 * Best-effort cleanup of the DSI0 TPG command FIFO and sticky error bits before an emergency
 * DCS 0x29 (Display On) wake when dcs.state != DCS_READY or a prior packet left errors behind.
 */
static void
dcs_wake_reset_cmd_path(void)
{
	uint32_t enables = dcs_rd(DSI_INT_CTRL) & DSI_INT_ENABLES;
	uint32_t timeout = dcs_rd(DSI_TIMEOUT_STATUS);
	uint32_t ack = dcs_rd(DSI_ACK_ERR_STATUS);

	if (dcs_rd(DSI_TPG_CTRL) != 0) {
		dcs_wr(DSI_TPG_CTRL, 0);
	}
	dcs_wr(DSI_TPG_FIFO_RESET, 1);
	IODelay(1);
	dcs_wr(DSI_TPG_FIFO_RESET, 0);
	dcs_wr(DSI_INT_CTRL, enables | DSI_INT_DMA_DONE | DSI_INT_ERROR);
	if (timeout != 0) {
		dcs_wr(DSI_TIMEOUT_STATUS, timeout);
	}
	if (ack != 0) {
		dcs_wr(DSI_ACK_ERR_STATUS, ack);
	}
}

/*
 * waffle (OnePlus 12): Real Display-Off Stage 1 (fb_panel_sleep>=1):
 *   off -> DCS 0x28 (Display Off): cuts OLED emission while leaving DDIC DC-DC, DSC and TE intact.
 *   on  -> DCS 0x29 (Display On):  restores emission synchronously before resuming flips or returning to loader.
 * Caller holds dcs.lock unless may_sleep == false (MiniIOMobileFramebufferQuiesce, single-CPU non-sleeping).
 */
static bool
dcs_panel_sleep_set_locked(bool off, bool may_sleep)
{
	struct dcs_regs b, a;
	const char * why;
	bool forced_wake = false;

	if (!annibale_platform_is_waffle() || dcs.dsi == 0) {
		return true;
	}
	if (off) {
		if (gPanelSleep < 1 || dcs.state != DCS_READY ||
		    __atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE)) {
			return true;
		}
	} else {
		if (!__atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE)) {
			return true;
		}
		forced_wake = dcs.state != DCS_READY;
		if (forced_wake || dcs_rd(DSI_TPG_CTRL) != 0 ||
		    (dcs_rd(DSI_FIFO_STATUS) & DSI_FIFO_ERRORS) != 0 ||
		    (dcs_rd(DSI_INT_CTRL) & DSI_INT_ERROR) != 0 ||
		    (dcs_rd(DSI_TIMEOUT_STATUS) & DSI_TIMEOUT_HS_TX) != 0) {
			dcs_wake_reset_cmd_path();
		}
	}
	dcs_snap(&b);
	why = dcs_cmd0_mode(off ? 0x28u : 0x29u, may_sleep);
	dcs_snap(&a);
	if (why == NULL) {
		why = dcs_problem(&b, &a);
	}
	if (why != NULL) {
		if (may_sleep) {
			dcs_fail(why);
		} else {
			annibale_tl("fb return: dcs %02x failed: %s\n", off ? 0x28u : 0x29u, why);
		}
		return false;
	}
	__atomic_store_n(&dcs.display_off_sent, off, __ATOMIC_RELEASE);
	if (off) {
		dcs.panelSleepCount++;
	} else if (may_sleep && dcs.state == DCS_READY && dcs.call != NULL) {
		uint32_t want = __atomic_load_n(&dcs.want, __ATOMIC_ACQUIRE);
		if (want != 0 && want != dcs.sent) {
			thread_call_enter(dcs.call);
		}
	}
	if (may_sleep && (dcs.panelSleepCount <= DCS_ADFR_LOGGED || forced_wake)) {
		IOLog("MiniIOMobileFramebuffer: panel sleep: DCS %s (#%u%s)\n",
		    off ? "0x28 Display Off" : "0x29 Display On", dcs.panelSleepCount,
		    forced_wake ? ", best-effort recovery" : "");
	}
	return true;
}

static bool
dcs_panel_wake(bool may_sleep)
{
	if (!__atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE)) {
		return true;
	}
	if (!may_sleep) {
		return dcs_panel_sleep_set_locked(false, false);
	}
	if (dcs.lock == NULL) {
		return false;
	}
	IOLockLock(dcs.lock);
	bool ok = dcs_panel_sleep_set_locked(false, true);
	IOLockUnlock(dcs.lock);
	return ok;
}

/* DCS short write (0x15) of REG with one parameter */
static const char *
dcs_short(uint8_t reg, uint8_t value)
{
	uint32_t word = 0x80150000u | (uint32_t) value << 8 | reg;     /* last packet; 0x15; REG, VALUE */

	return dcs_send(&word, 1, 4);
}

/* ff 08 58 PAGE: the panel's register page (a long write, 0x39, of four bytes) */
static const char *
dcs_page(uint8_t page)
{
	uint32_t words[2] = { 0xc0390004u, (uint32_t) page << 24 | 0x005808ffu };

	return dcs_send(words, 2, 8);
}

/* The lowest rate of the table not below HZ. */
static unsigned
dcs_adfr_index(uint32_t hz)
{
	unsigned i = 0;

	while (i + 1 < DCS_ADFR_RATES && dcsAdfrHz[i + 1] >= hz) {
		i++;
	}
	return i;
}

static bool
dcs_adfr(unsigned index)
{
	struct dcs_regs b, a;
	const char * why;

	dcs_snap(&b);
	why = dcs_page(0x2d);
	if (why == NULL) {
		why = dcs_short(0x98, index == 0 ? 0x00 : index == 1 ? 0x01 : 0x03);
	}
	if (why == NULL) {
		why = dcs_short(dcs.onepulse ? 0x89 : 0x85, dcsAdfrSkip[index]);
	}
	if (why == NULL) {
		why = dcs_short(0xeb, 0x15);
	}
	if (why == NULL) {
		why = dcs_page(0x00);
	}
	if (why == NULL) {
		why = dcs_short(0x2c, 0x00);
	}
	dcs_snap(&a);
	if (why == NULL) {
		why = dcs_problem(&b, &a);
	}
	dcs.adfrSends++;
	if (why != NULL || dcs.adfrSends <= DCS_ADFR_LOGGED) {
		IOLog("MiniIOMobileFramebuffer: vrr: panel minimum %u Hz -> %u Hz (85 %02x) at dbv %u: %s; status %08x fifo %08x "
		    "int %08x ack %08x\n", dcsAdfrHz[dcs.adfr], dcsAdfrHz[index], dcsAdfrSkip[index], dcs.sent,
		    why != NULL ? why : "done", a.status, a.fifo, a.ints, a.ack);
	}
	if (why != NULL) {
		dcs_fail(why);
		return false;
	}
	dcs.adfr = index;
	return true;
}

/*
 * waffle (BOE X1 AA545_P_3_A0005, timing@wqhd_sdc_120 in live-dts.txt:15772,15774):
 * Switch between 3-pulse high-frequency PWM (< 1100 DBV: page 0 reg 0x60=0x02, page 0x2d reg 0x85)
 * and One-Pulse DC-like mode (>= 1100 DBV: page 0 reg 0x60=0x06, page 0x2d reg 0x89). Called with dcs.lock held.
 */
static void
dcs_waffle_pwm_update(uint32_t value)
{
	struct dcs_regs b, a;
	const char * why;
	bool want_onepulse;

	if (!annibale_platform_is_waffle() || gDcsPwm == 0 || dcs.state != DCS_READY || value == 0 ||
	    __atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE)) {
		return;
	}
	want_onepulse = value >= DCS_WAFFLE_PWM_SWITCH;
	if (want_onepulse == dcs.onepulse) {
		return;
	}
	dcs_snap(&b);
	why = dcs_page(0x00);
	if (why == NULL) {
		why = dcs_short(0x60, want_onepulse ? 0x06 : 0x02);
	}
	if (why == NULL) {
		why = dcs_page(0x2d);
	}
	if (why == NULL) {
		why = dcs_short(want_onepulse ? 0x89 : 0x85, dcsAdfrSkip[dcs.adfr]);
	}
	if (why == NULL) {
		why = dcs_page(0x00);
	}
	dcs_snap(&a);
	if (why == NULL) {
		why = dcs_problem(&b, &a);
	}
	dcs.pwmSends++;
	if (why != NULL || dcs.pwmSends <= DCS_ADFR_LOGGED) {
		IOLog("MiniIOMobileFramebuffer: pwm: %s at dbv %u: %s; status %08x fifo %08x int %08x ack %08x\n",
		    want_onepulse ? "one-pulse (0x60=06, 0x89)" : "three-pulse (0x60=02, 0x85)", value,
		    why != NULL ? why : "done", a.status, a.fifo, a.ints, a.ack);
	}
	if (why != NULL) {
		dcs_fail(why);
		return;
	}
	dcs.onepulse = want_onepulse;
}

/* With dcs.lock held, frames on demand (flip.vrr): the minimum rate for the brightness last sent. */
static void
dcs_adfr_update(bool first)
{
	uint32_t hz;
	unsigned want;

	if (gVrr < 2 || !flip.vrr || dcs.state != DCS_READY ||
	    __atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE)) {
		return;
	}
	hz = dcs.sent != 0 && dcs.sent < DCS_WAFFLE_PWM_SWITCH ? vrr_dim_hz() : gVrrMinHz;
	want = dcs_adfr_index(hz < 5 ? 5 : hz);
	if (want != dcs.adfr || first) {
		dcs_adfr(want);
	}
}

/* VALUE written, then after 100 ms of frames: did INTF1 count on, and does the panel read VALUE? */
static bool
dcs_write_checked(uint32_t value)
{
	uint32_t frames;
	int32_t read;

	if (!dcs_write(value, true)) {
		return false;
	}
	frames = dcs_frames();
	IOSleep(100);
	frames = dcs_frames() - frames;
	read = dcs.canRead ? dcs_read(0x52) : -1;
	IOLog("MiniIOMobileFramebuffer: dcs: after 51 %04x: intf1 frames +%u in 100 ms, panel reads %d (%s)\n", value, frames, read,
	    read < 0 ? "no read-back" : (uint32_t) read == value ? "the value written" : "NOT the value written");
	if (frames == 0) {
		dcs_fail("INTF1's frames stopped");
		return false;
	}
	return dcs.state != DCS_FAILED;
}

/* fb_dcs 1 and up, once: the controller as the loader left it; NULL when it is the one these packets are for. */
static const char *
dcs_look(void)
{
	uint32_t version = dcs_rd(DSI_HW_VERSION), ctrl = dcs_rd(DSI_CTRL), trig = dcs_rd(DSI_TRIG_CTRL);
	uint32_t tpg = dcs_rd(DSI_TPG_CTRL), frames = dcs_frames();

	IOLog("MiniIOMobileFramebuffer: dcs: DSI0 version %08x ctrl %08x status %08x fifo %08x lanes %08x clk %08x\n", version, ctrl,
	    dcs_rd(DSI_STATUS), dcs_rd(DSI_FIFO_STATUS), dcs_rd(DSI_LANE_STATUS), dcs_rd(DSI_CLK_CTRL));
	IOLog("MiniIOMobileFramebuffer: dcs: dma ctrl %08x offset %08x length %08x; trig %08x (dma trigger %u, block dma within "
	    "frame %u); reg390 %08x tpg %08x\n", dcs_rd(DSI_DMA_CTRL), dcs_rd(DSI_DMA_CMD_OFFSET), dcs_rd(DSI_DMA_CMD_LENGTH), trig,
	    trig & 0xf, (trig & DSI_TRIG_BLOCK_IN_FRAME) != 0, dcs_rd(DSI_REG_390), tpg);
	IOSleep(100);
	frames = dcs_frames() - frames;
	IOLog("MiniIOMobileFramebuffer: dcs: int %08x timeout %08x ack %08x rdbk ctrl %08x data0 %08x datatype0 %08x; intf1 "
	    "frames +%u in 100 ms\n", dcs_rd(DSI_INT_CTRL), dcs_rd(DSI_TIMEOUT_STATUS), dcs_rd(DSI_ACK_ERR_STATUS),
	    dcs_rd(DSI_RDBK_DATA_CTRL), dcs_rd(DSI_RDBK_DATA0), dcs_rd(DSI_RDBK_DATATYPE0), frames);
	if (version >> 16 != (annibale_platform_is_waffle() ? 0x2008u : 0x2009u)) {
		return annibale_platform_is_waffle() ? "DSI0 is not version 2.8" : "DSI0 is not version 2.9";
	}
	if ((ctrl & DSI_CTRL_ON) != DSI_CTRL_ON) {
		return "DSI0 is not on in command mode";
	}
	if ((trig & 0xf) != DSI_TRIG_DMA_SW) {
		return "the command DMA trigger is not software";
	}
	if (tpg != 0) {
		return "the test pattern generator is in use";
	}
	if (frames == 0) {
		return "INTF1 counts no frames";
	}
	return NULL;
}

extern "C" bool annibale_backlight_load(uint32_t *panel_v_out, uint32_t *millinits_out);

/* The start's checks, with dcs.lock held. */
static void
dcs_test(void)
{
	const char * why = dcs_look();
	int32_t level;
	uint32_t boot;

	if (why != NULL) {
		dcs_fail(why);
		return;
	}
	if (gDcs < 2) {
		IOLog("MiniIOMobileFramebuffer: dcs: DSI0 as expected; fb_dcs=1 sends nothing\n");
		dcs.state = DCS_OFF;
		return;
	}
	dcs.canRead = true;
	(void) dcs_read(0x0a);
	level = dcs.state != DCS_FAILED && dcs.canRead ? dcs_read(0x52) : -1;
	boot = level > 0 ? (uint32_t) level : 0;
	if (dcs.state == DCS_FAILED) {
		return;
	}
	IOLog("MiniIOMobileFramebuffer: dcs: the panel's brightness at the start %#x\n", boot);
	if (gDcs == 3) {
		if (dcs_write_checked(DCS_TEST_LEVEL) && boot == DCS_TEST_LEVEL && dcs_write_checked(DCS_TEST_OTHER)) {
			(void) dcs_write_checked(DCS_TEST_LEVEL);
		}
	}
	if (dcs.state == DCS_FAILED) {
		return;
	}
	dcs.state = gDcs >= 4 ? DCS_READY : DCS_OFF;
	if (gDcs >= 4) {
		uint32_t saved_v = DCS_PANEL_MAX;
		if (!annibale_backlight_load(&saved_v, NULL) || saved_v < 5 || saved_v > DCS_PANEL_MAX) {
			saved_v = DCS_PANEL_MAX;
		}
		if (dcs_write(dcs_panel_value(saved_v), true)) {
			dcs_waffle_pwm_update(dcs.sent);
		}
	}
	IOLog("MiniIOMobileFramebuffer: dcs: %s\n", gDcs >= 4 ? "brightness goes to the panel" : "tests done, nothing more sent");
}

static void
dcs_run(thread_call_param_t, thread_call_param_t)
{
	uint64_t now, next, settle;
	uint32_t want;

	IOLockLock(dcs.lock);
	if (dcs.state == DCS_START) {
		dcs_test();
	}
	if (__atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(dcs.lock);
		return;
	}
	want = __atomic_load_n(&dcs.want, __ATOMIC_ACQUIRE);
	now = mach_absolute_time();
	next = __atomic_load_n(&dcs.sentAt, __ATOMIC_ACQUIRE) + dcs.period;
	if (dcs.state == DCS_READY && want != 0 && want != dcs.sent) {
		if (now < next) {
			thread_call_enter_delayed(dcs.call, next);
		} else if (flip_resume_probe_locked("dcs-write", false)) {
			bool written = dcs_write(want, dcs.writes < DCS_LOGGED_WRITES || dcs.writes % 256 == 0);

			if (written && dcs.canRead && dcs.checks < DCS_CHECKS) {
				clock_interval_to_deadline(DCS_SETTLE_MS, kMillisecondScale, &settle);
				thread_call_enter_delayed(dcs.check, settle);
			}
			if (written) {
				dcs_waffle_pwm_update(dcs.sent);
				dcs_adfr_update(false);
			}
		}
	}
	IOLockUnlock(dcs.lock);
}

/* DCS_SETTLE_MS after the last write of a burst: does the panel read what was written? */
static void
dcs_check(thread_call_param_t, thread_call_param_t)
{
	int32_t read;

	IOLockLock(dcs.lock);
	if (!__atomic_load_n(&dcs.display_off_sent, __ATOMIC_ACQUIRE) &&
	    dcs.state == DCS_READY && dcs.canRead && dcs.checks < DCS_CHECKS &&
	    flip_resume_probe_locked("dcs-read", true)) {
		dcs.checks++;
		read = dcs_read(0x52);
		IOLog("MiniIOMobileFramebuffer: dcs: check %u of %u: panel reads %d, %#x written last (%s)\n", dcs.checks, DCS_CHECKS,
		    read, dcs.sent, read < 0 ? "no read-back" : (uint32_t) read == dcs.sent ? "same" : "DIFFERENT");
	}
	IOLockUnlock(dcs.lock);
}

/*
 * MiniAppleARMBacklight.cpp's bl_take, its lock held: VALUE (the panel's 5 to 0x1a5e) for the panel.
 * True when the panel takes the brightness (fb_dcs=4, the start's checks running or passed): then the
 * mixers leave the picture whole.
 */
bool
MiniIOMobileFramebufferDCS(uint32_t value)
{
	uint64_t now, next;

	if (gDcs < 4 || (dcs.state != DCS_START && dcs.state != DCS_READY)) {
		return false;
	}
	__atomic_store_n(&dcs.want, dcs_panel_value(value), __ATOMIC_RELEASE);
	now = mach_absolute_time();
	next = __atomic_load_n(&dcs.sentAt, __ATOMIC_ACQUIRE) + dcs.period;
	thread_call_enter_delayed(dcs.call, next > now ? next : now);
	return true;
}

/* The value last asked for, 0 none: the backlight's "tl: B" lines report it before and after a request. */
uint32_t
MiniIOMobileFramebufferDCSWanted(void)
{
	return __atomic_load_n(&dcs.want, __ATOMIC_ACQUIRE);
}

/* From flip_start, MDSS mapped and its register clocks on. The checks run on a thread call: boot goes on. */
static void
dcs_start(void)
{
	if (gDcs == 0) {
		return;
	}
	dcs.dsi = ml_io_map(DCS_DSI0_PHYS, DCS_DSI_SIZE);
	dcs.lock = IOLockAlloc();
	dcs.call = thread_call_allocate(dcs_run, NULL);
	dcs.check = thread_call_allocate(dcs_check, NULL);
	if (dcs.dsi == 0 || dcs.lock == NULL || dcs.call == NULL || dcs.check == NULL) {
		IOLog("MiniIOMobileFramebuffer: dcs: cannot map DSI0 or allocate: no DCS\n");
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) DCS_PERIOD_US * NSEC_PER_USEC, &dcs.period);
	dcs.state = DCS_START;
	IOLog("MiniIOMobileFramebuffer: dcs: fb_dcs=%u\n", gDcs);
	thread_call_enter(dcs.call);
}
